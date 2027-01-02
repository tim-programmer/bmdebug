#include "probe/core_debug.h"
#include "probe/log.h"
#include "probe/pause.h"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace probe {
namespace {

constexpr uint32_t DHCSR = 0xE000EDF0, DCRSR = 0xE000EDF4, DCRDR = 0xE000EDF8, DEMCR = 0xE000EDFC;
constexpr uint32_t DFSR = 0xE000ED30, AIRCR = 0xE000ED0C, CPUID = 0xE000ED00, MVFR0 = 0xE000EF40;
constexpr uint32_t FP_CTRL = 0xE0002000, FP_COMP0 = 0xE0002008;
constexpr uint32_t DWT_CTRL = 0xE0001000, DWT_COMP0 = 0xE0001020, DWT_MASK0 = 0xE0001024, DWT_FUNCTION0 = 0xE0001028;

constexpr uint32_t kKey = 0xA05F0000, kDebugEn = 1, kHalt = 2, kStep = 4, kMaskInts = 8;
constexpr uint32_t kRegReady = 1u << 16, kHalted = 1u << 17, kSleep = 1u << 18, kLockup = 1u << 19,
                   kWasReset = 1u << 25; // reading clears it
// Those with handlers of their own do not become hard faults, so each class counts.
constexpr uint32_t kCatchReset = 1, kCatchFaults = 0xFF0, kTrace = 1u << 24;
constexpr uint32_t kFree = 1; // odd, so never a real address

using Clock = std::chrono::steady_clock;

} // namespace

CoreDebug::CoreDebug(MemAp &mem) : m_mem(mem)
{
    const uint32_t s = m_mem.read32(DHCSR); // this also clears the flag of earlier resets
    noteHeld(isHeld());
    if (s & kDebugEn) {
        prepare();
        if (m_mem.core() > 0) // that outlives even a reset of the chip there
            m_mem.write32(DEMCR, m_mem.read32(DEMCR) & ~kCatchReset);
    }
}

CoreDebug::HaltFlag CoreDebug::haltFlag() const { return {DHCSR, kHalted, kWasReset}; }

void CoreDebug::control(uint32_t bits) { m_mem.write32(DHCSR, kKey | kDebugEn | bits); }

// Whether another core keeps this one in reset. Then the flag comes back at once. Only called after
// it was read. The first core resets itself, at times very often, but nothing keeps it there.
bool CoreDebug::isHeld() { return m_mem.core() > 0 && (m_mem.read32(DHCSR) & kWasReset); }

void CoreDebug::noteHeld(bool held)
{
    m_held = held;
    m_mem.setHeld(held);
}

void CoreDebug::noteRestart()
{
    const bool was = m_held;
    noteHeld(isHeld());
    if (!was) // or it was told when that began
        m_restarts++;
    if (!m_held)
        repair();
}

void CoreDebug::repair()
{
    if (!m_prepared)
        return;
    // Some resets clear what was set up, and some do not.
    const uint32_t demcr = m_mem.read32(DEMCR), wanted = kTrace | (m_catching ? kCatchFaults : 0) | (m_catchingResets || m_guardHold ? kCatchReset : 0);
    bool intact = (demcr & wanted) == wanted && (m_mem.read32(FP_CTRL) & 1);
    for (size_t i = 0; i < m_breakpoints.size() && intact; i++)
        intact = m_breakpoints[i] == kFree || m_mem.read32(FP_COMP0 + uint32_t(4 * i)) != 0;
    if (!intact) {
        m_mem.write32(DEMCR, demcr | wanted);
        restore();
    }
}

bool CoreDebug::unlock() { return m_mem.openMailbox() && recover(); }

bool CoreDebug::recover()
{
    try {
        m_mem.reconnect();
        m_mem.read32(CPUID);
        state();
        control(m_hold ? kHalt : 0); // a reset can have ended debugging
    } catch (const CoresChanged &) {
        throw;
    } catch (const std::exception &e) {
        logProblem(std::string("Reconnecting: ") + e.what());
        return false;
    }
    return true;
}

CoreDebug::State CoreDebug::state()
{
    uint32_t s = m_mem.read32(DHCSR);
    if (s & kWasReset) {
        noteRestart();
        if (m_held) {
            if (m_hold)
                catchStart();
            return State::Held;
        }
        if (m_mem.core() > 0)
            s = m_mem.read32(DHCSR); // it may just have been started
        m_atReset = (m_catchingResets || m_guardHold) && (s & kHalted);
        if (m_hold && !(s & kHalted)) {
            control(kHalt);
            waitHalted("after a reset");
            s = kHalted;
            // A core that has locked up is reset again and again, also while it is halted. Stop
            // it at the start of the program instead, where it has not gone wrong yet.
            if (!m_catchingResets && !std::exchange(m_guardHold, true)) {
                prepare();
                guardReset(true);
                m_mem.write32(DEMCR, m_mem.read32(DEMCR) | kCatchReset);
            }
        }
    }
    if (m_held) { // someone else saw the flag first
        noteHeld(false);
        repair();
        m_atReset = (m_catchingResets || m_guardHold) && (s & kHalted);
    }
    m_hold = m_hold || (s & kHalted);
    return s & kHalted ? State::Halted : s & kLockup ? State::LockedUp : s & kSleep ? State::Sleeping : State::Running;
}

CoreDebug::Reason CoreDebug::reason(uint32_t *address)
{
    const uint32_t why = m_mem.read32(DFSR);
    if (why & 8)
        return m_atReset ? Reason::Reset : Reason::Fault;
    if (why & 4) {
        // Reading a comparator's match flag clears it, so note it for later calls.
        for (size_t i = 0; i < m_watchpoints.size(); i++)
            if (m_watchpoints[i].used && m_watchpoints[i].access != Access::Trace && (m_mem.read32(DWT_FUNCTION0 + uint32_t(16 * i)) & 1u << 24))
                m_hit = m_watchpoints[i].address;
        if (address)
            *address = m_hit;
        return Reason::Watchpoint;
    }
    if (why & 2)
        return m_guard && (readRegister(15) & ~1u) == m_guard ? Reason::Reset : Reason::Breakpoint;
    return !(why & 1) ? Reason::None : m_stepped ? Reason::Step : Reason::Request;
}

void CoreDebug::waitHalted(const char *what)
{
    const auto end = Clock::now() + std::chrono::milliseconds(500);
    while (!(m_mem.read32(DHCSR) & kHalted))
        if (Clock::now() > end)
            throw std::runtime_error(std::string("the core did not halt ") + what);
}

void CoreDebug::catchIt(const char *what)
{
    const auto end = Clock::now() + std::chrono::seconds(2);
    for (;;) {
        try {
            control(kHalt);
            waitHalted(what);
            return;
        } catch (const std::exception &) {
            if (Clock::now() > end)
                throw;
        }
        try {
            m_mem.reconnect();
        } catch (const std::exception &) { // not yet
        }
    }
}

// Halts it at its first instruction once it leaves reset.
void CoreDebug::catchStart()
{
    if (std::exchange(m_guardHold, true))
        return;
    prepare();
    m_mem.write32(DEMCR, m_mem.read32(DEMCR) | kCatchReset);
}

void CoreDebug::halt()
{
    m_stepped = false;
    m_hold = true;
    try {
        if (const State s = state(); s == State::Halted || s == State::Held)
            return;
        m_mem.write32(DFSR, 0x1F);
    } catch (const std::exception &) { // it may be resetting
        catchIt("on request");
    }
    m_hit = 0;
    catchIt("on request");
}

// A bkpt instruction in the program would halt the core again and again, so go past it.
bool CoreDebug::skipBkpt()
{
    if (!(m_mem.read32(DFSR) & 2))
        return false;
    const uint32_t pc = readRegister(15) & ~1u;
    try {
        if ((m_mem.read32(pc & ~3u) >> (pc & 2 ? 24 : 8) & 0xFF) != 0xBE)
            return false;
    } catch (const std::exception &) { // it does not point to memory
        m_mem.clearErrors();
        return false;
    }
    writeRegister(15, pc + 2);
    return true;
}

void CoreDebug::step()
{
    if (const State s = state(); s != State::Halted)
        throw std::runtime_error(s == State::Held ? "the core is held in reset" : "the core is running");
    const bool skipped = skipBkpt();
    m_atReset = false;
    m_mem.write32(DFSR, 0x1F);
    m_hit = 0;
    if (skipped) { // that was the step
        m_stepped = true;
        return;
    }
    // Interrupts can only be masked while the core stays halted, hence the two writes.
    control(kHalt | kMaskInts);
    control(kStep | kMaskInts);
    waitHalted("after a step");
    control(kHalt);
    m_stepped = true;
}

void CoreDebug::resume()
{
    const bool halted = state() == State::Halted;
    m_hold = false;
    if (!halted) {
        if (std::exchange(m_guardHold, false) && !m_catchingResets)
            catchResets(false);
        return;
    }
    skipBkpt();
    // Otherwise a breakpoint right here would halt the core again at once.
    const uint32_t pc = readRegister(15) & ~1u;
    if (std::find(m_breakpoints.begin(), m_breakpoints.end(), pc) != m_breakpoints.end()) {
        remove(pc);
        step();
        setBreakpoint(pc);
    }
    m_stepped = m_atReset = false;
    m_mem.write32(DFSR, 0x1F);
    m_hit = 0;
    m_hold = false; // a step over a breakpoint sets it
    if (std::exchange(m_guardHold, false) && !m_catchingResets)
        catchResets(false);
    control(0);
}

void CoreDebug::restore()
{
    const auto breakpoints = m_breakpoints;
    const auto watchpoints = m_watchpoints;
    m_prepared = false;
    prepare();
    for (uint32_t b : breakpoints)
        if (b != kFree)
            setBreakpoint(b);
    for (size_t i = 0; i < std::min(watchpoints.size(), m_watchpoints.size()); i++) // in their old places, which traceWrites() told
        if (watchpoints[i].used)
            writeWatchpoint(i, watchpoints[i]);
}

void CoreDebug::reset(bool stop)
{
    m_resets++;
    m_hold = m_guardHold = false; // until it is through
    if (m_mem.restartChip())
        m_prepared = false;
    prepare();
    m_atReset = false;
    guardReset(stop && m_catchingResets);
    const bool guard = stop && m_entry && (m_v8 || m_entry < 0x20000000) && std::find(m_breakpoints.begin(), m_breakpoints.end(), m_entry) == m_breakpoints.end() &&
                       std::find(m_breakpoints.begin(), m_breakpoints.end(), kFree) != m_breakpoints.end();
    if (guard)
        setBreakpoint(m_entry);
    const uint32_t demcr = m_mem.read32(DEMCR);
    if (stop)
        control(0);
    m_mem.write32(DEMCR, stop ? demcr | kCatchReset : demcr & ~kCatchReset);
    m_mem.stopOthers();
    try {
        m_mem.write32(AIRCR, 0x05FA0004); // SYSRESETREQ
    } catch (const std::exception &) { // the connection may drop as the reset hits
    }
    pauseFor(std::chrono::milliseconds(50));
    const auto end = Clock::now() + std::chrono::seconds(2);
    for (;;) {
        try {
            m_mem.reconnect();
            m_mem.read32(CPUID);
            break;
        } catch (const CoresChanged &) { // the program is for those
            throw;
        } catch (const std::exception &) {
            if (Clock::now() > end)
                throw std::runtime_error("lost the target after resetting it");
            pauseFor(std::chrono::milliseconds(20));
        }
    }
    if (m_mem.core() > 0) { // the program of the first core has to start it again
        const auto until = Clock::now() + std::chrono::seconds(1);
        m_mem.read32(DHCSR);
        while (isHeld() && Clock::now() < until)
            pauseFor(std::chrono::milliseconds(1));
        noteHeld(isHeld());
        if (m_held) {
            m_stepped = false;
            m_hold = stop;
            m_mem.write32(DEMCR, (m_mem.read32(DEMCR) & ~kCatchReset) | (m_catchingResets ? kCatchReset : 0));
            if (stop)
                catchStart();
            return;
        }
    }
    if (stop) {
        try {
            waitHalted("after the reset");
        } catch (const std::exception &) { // it got away, for instance through a boot ROM that locks debug
            catchIt("after the reset");
        }
        m_hold = true;
    }
    m_mem.write32(DEMCR, (m_mem.read32(DEMCR) & ~(kCatchReset | kCatchFaults)) | kTrace |
                             (m_catching ? kCatchFaults : 0) | (m_catchingResets ? kCatchReset : 0));
    m_stepped = false;
    // Some resets clear the comparators too, so write them again.
    restore();
    m_mem.read32(DHCSR); // clears the flag, as this reset was ours
    if (guard) {
        remove(m_entry);
        m_mem.write32(DFSR, 2); // it was not one of the user's
    }
    guardReset(m_catchingResets);
    m_atReset = stop; // so not a fault
}

uint32_t CoreDebug::readRegister(uint8_t number)
{
    m_mem.write32(DCRSR, number);
    for (int i = 0; !(m_mem.read32(DHCSR) & kRegReady); i++)
        if (i == 100)
            throw std::runtime_error(m_held ? "the core is held in reset" : "the core does not give access to its registers");
    return m_mem.read32(DCRDR);
}

std::vector<uint32_t> CoreDebug::readRegisters(std::span<const uint8_t> numbers)
{
    // The core takes a few cycles per register, much less than a transfer does. Should one
    // not be ready all the same, read it again with more patience.
    std::vector<Memory::Op> ops;
    for (const uint8_t n : numbers)
        ops.insert(ops.end(), {{DCRSR, 1, true, n}, {DHCSR}, {DCRDR}});
    const auto raw = m_mem.batch(ops);
    std::vector<uint32_t> values;
    for (size_t i = 0; i < numbers.size(); i++)
        values.push_back(raw[2 * i] & kRegReady ? raw[2 * i + 1] : readRegister(numbers[i]));
    return values;
}

void CoreDebug::writeRegister(uint8_t number, uint32_t value)
{
    m_mem.write32(DCRDR, value);
    m_mem.write32(DCRSR, number | 1u << 16);
    for (int i = 0; !(m_mem.read32(DHCSR) & kRegReady); i++)
        if (i == 100)
            throw std::runtime_error(m_held ? "the core is held in reset" : "the core does not give access to its registers");
}

bool CoreDebug::hasFpu()
{
    // The small cores (ARMv6-M, such as Cortex-M0+) have nothing at this address.
    return (m_mem.read32(CPUID) >> 16 & 0xF) != 0xC && (m_mem.read32(MVFR0) & 0xF0) != 0;
}

// Finds the comparators and empties them: another debugger may have left some set.
void CoreDebug::prepare()
{
    if (m_prepared)
        return;
    m_mem.write32(DEMCR, m_mem.read32(DEMCR) | kTrace);
    const uint32_t fp = m_mem.read32(FP_CTRL);
    m_v8 = (fp >> 28) == 1;
    m_breakpoints.assign((fp >> 4 & 0xF) | (fp >> 8 & 0x70), kFree);
    m_watchpoints.assign(m_mem.read32(DWT_CTRL) >> 28, {0, 0, Access::Any, false});
    for (size_t i = 0; i < m_breakpoints.size(); i++)
        m_mem.write32(FP_COMP0 + uint32_t(4 * i), 0);
    for (size_t i = 0; i < m_watchpoints.size(); i++)
        m_mem.write32(DWT_FUNCTION0 + uint32_t(16 * i), 0);
    m_mem.write32(FP_CTRL, 3);
    m_prepared = true;
}

void CoreDebug::setBreakpoint(uint32_t address)
{
    prepare();
    address &= ~1u;
    if (std::find(m_breakpoints.begin(), m_breakpoints.end(), address) != m_breakpoints.end())
        return;
    const auto slot = std::find(m_breakpoints.begin(), m_breakpoints.end(), kFree);
    if (slot == m_breakpoints.end())
        throw std::runtime_error("all " + std::to_string(m_breakpoints.size()) + " hardware breakpoints are in use");
    if (!m_v8 && address >= 0x20000000)
        throw std::runtime_error("this core only has breakpoints below 0x20000000");
    const uint32_t value = m_v8 ? address | 1 : (address & 0x1FFFFFFC) | (address & 2 ? 2u << 30 : 1u << 30) | 1;
    m_mem.write32(FP_COMP0 + uint32_t(4 * (slot - m_breakpoints.begin())), value);
    *slot = address;
}

void CoreDebug::clearBreakpoint(uint32_t address)
{
    if (!m_guard || (address & ~1u) != m_guard) // that one is still needed
        remove(address);
}

void CoreDebug::remove(uint32_t address)
{
    const auto slot = std::find(m_breakpoints.begin(), m_breakpoints.end(), address & ~1u);
    if (slot == m_breakpoints.end())
        return;
    m_mem.write32(FP_COMP0 + uint32_t(4 * (slot - m_breakpoints.begin())), 0);
    *slot = kFree;
}

void CoreDebug::setWatchpoint(uint32_t address, uint32_t size, Access access)
{
    prepare();
    if ((size != 1 && size != 2 && size != 4) || address % size)
        throw std::runtime_error("watchpoints cover 1, 2 or 4 aligned bytes");
    const auto slot = std::find_if(m_watchpoints.begin(), m_watchpoints.end(), [](const Watch &w) { return !w.used; });
    if (slot == m_watchpoints.end())
        throw std::runtime_error("all " + std::to_string(m_watchpoints.size()) + " hardware watchpoints are in use");
    writeWatchpoint(size_t(slot - m_watchpoints.begin()), {address, size, access, true});
}

void CoreDebug::writeWatchpoint(size_t slot, const Watch &w)
{
    const auto [address, size, access, used] = w;
    const auto offset = uint32_t(16 * slot);
    const uint32_t log2 = size / 2; // 1, 2, 4 -> 0, 1, 2
    m_mem.write32(DWT_FUNCTION0 + offset, 0);
    m_mem.write32(DWT_COMP0 + offset, address);
    if (m_v8) {
        const uint32_t match = access == Access::Trace ? 13 : access == Access::Any ? 4 : access == Access::Write ? 5 : 6; // 13: a write, with its value
        const uint32_t action = access == Access::Trace ? 2 : 1; // send the value, or halt
        m_mem.write32(DWT_FUNCTION0 + offset, log2 << 10 | action << 4 | match);
    } else {
        m_mem.write32(DWT_MASK0 + offset, log2);
        m_mem.write32(DWT_FUNCTION0 + offset, access == Access::Trace ? 13 : access == Access::Any ? 7 : access == Access::Write ? 6 : 5);
    }
    m_watchpoints[slot] = w;
}

unsigned CoreDebug::traceWrites(uint32_t address, uint32_t size)
{
    setWatchpoint(address, size, Access::Trace);
    for (unsigned i = 0;; i++)
        if (const Watch &w = m_watchpoints.at(i); w.used && w.address == address && w.size == size && w.access == Access::Trace)
            return i;
}

void CoreDebug::clearWatchpoint(uint32_t address, uint32_t size, Access access)
{
    for (size_t i = 0; i < m_watchpoints.size(); i++) {
        Watch &w = m_watchpoints[i];
        if (w.used && w.address == address && w.size == size && w.access == access) {
            m_mem.write32(DWT_FUNCTION0 + uint32_t(16 * i), 0);
            w.used = false;
            return;
        }
    }
}

void CoreDebug::clearAll()
{
    for (const uint32_t b : std::vector(m_breakpoints))
        if (b != kFree)
            remove(b);
    for (const Watch &w : std::vector(m_watchpoints))
        if (w.used)
            clearWatchpoint(w.address, w.size, w.access);
}

void CoreDebug::catchFaults(bool on)
{
    m_catching = on;
    const uint32_t demcr = m_mem.read32(DEMCR);
    m_mem.write32(DEMCR, on ? demcr | kCatchFaults : demcr & ~kCatchFaults);
}

// A boot ROM can keep the debugger out right after a reset, and then the core cannot be caught
// before the program starts.
void CoreDebug::guardReset(bool on)
{
    if (m_guard)
        remove(std::exchange(m_guard, 0));
    const auto has = [this](uint32_t b) { return std::find(m_breakpoints.begin(), m_breakpoints.end(), b) != m_breakpoints.end(); };
    if (!on || !m_entry || (!m_v8 && m_entry >= 0x20000000) || (!has(m_entry) && !has(kFree)))
        return;
    setBreakpoint(m_entry);
    m_guard = m_entry;
}

bool CoreDebug::catchResets(bool on)
{
    prepare();
    m_catchingResets = on;
    guardReset(on);
    const uint32_t demcr = m_mem.read32(DEMCR);
    m_mem.write32(DEMCR, on ? demcr | kCatchReset : demcr & ~kCatchReset);
    return true;
}

void CoreDebug::leaveHalted()
{
    if (std::exchange(m_guardHold, false) || m_catchingResets)
        catchResets(false);
    clearAll();
    if (m_catching)
        catchFaults(false);
}

void CoreDebug::detach()
{
    leaveHalted();
    resume();
    if (m_mem.read32(DHCSR) & kDebugEn)
        m_mem.write32(DHCSR, kKey); // or a BKPT instruction would halt it with nobody there
}

} // namespace probe
