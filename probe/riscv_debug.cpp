#include "probe/riscv_debug.h"
#include "probe/log.h"
#include "probe/pause.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace probe {
namespace {

// Registers of the Debug Module, and bits in them.
constexpr uint32_t DATA0 = 0x04, DMSTATUS = 0x11, ABSTRACTCS = 0x16, COMMAND = 0x17, PROGBUF0 = 0x20, PROGBUF1 = 0x21;
constexpr uint32_t kHaltRequest = 1u << 31, kResumeRequest = 1u << 30, kSeenReset = 1u << 28, kResetHalt = 1u << 3, kNoResetHalt = 1u << 2;
constexpr uint32_t kHalted = 1u << 9, kUnavailable = 1u << 13, kResumed = 1u << 17, kWasReset = 1u << 19;
constexpr uint32_t kBusy = 1u << 12, kCommandError = 7u << 8;
constexpr uint32_t kRegister = 2u << 20 | 1u << 17 | 0x1000, kStore = 1u << 16, kExecute = 1u << 18;

// Registers of the core.
constexpr uint32_t TSELECT = 0x7A0, TDATA1 = 0x7A1, TDATA2 = 0x7A2, DCSR = 0x7B0, DPC = 0x7B1;
constexpr uint32_t kStepOne = 1u << 2, kEbreaks = 1u << 15 | 1u << 12; // in DCSR: EBREAK halts, in either mode
constexpr uint32_t kEbreak = 0x00100073, kShortEbreak = 0x9002;
// In TDATA1, for a comparator of addresses that halts the core, in either mode. Only the debugger can change it.
constexpr uint32_t kCompare = 2u << 28 | 1u << 27 | 1u << 12 | 1u << 6 | 1u << 3, kLoad = 1, kStoring = 2, kExecuting = 4;

constexpr unsigned kS0 = 8;
using Clock = std::chrono::steady_clock;
constexpr auto kSettled = std::chrono::milliseconds(300); // after a reset, for the program to have its handler in place

uint32_t csrOf(uint8_t number)
{
    using Csr = RunControl::Csr;
    if (number == RunControl::kRiscvPc)
        return DPC;
    switch (Csr(number)) {
    case Csr::Mstatus: return 0x300;
    case Csr::Mcause: return 0x342;
    case Csr::Mepc: return 0x341;
    case Csr::Mtval: return 0x343;
    case Csr::Mtvec: return 0x305;
    case Csr::Mie: return 0x304;
    case Csr::Mip: return 0x344;
    case Csr::Mscratch: return 0x340;
    }
    throw std::runtime_error("a RISC-V core has no register number " + std::to_string(number));
}

} // namespace

RiscvDebug::RiscvDebug(RiscvMemory &mem) : m_mem(mem)
{
    command(kSeenReset | kNoResetHalt); // earlier resets do not count
    command(0);
    m_mem.setModule(ABSTRACTCS, kCommandError); // nor do errors of an earlier connection
    m_unsure = m_mem.canBeOff() && (status() & kHalted);
}

RiscvDebug::HaltFlag RiscvDebug::haltFlag() const { return {RiscvMemory::moduleAddress(DMSTATUS), kHalted, kWasReset}; }

void RiscvDebug::waitFor(uint32_t bits, const char *what)
{
    const auto end = Clock::now() + std::chrono::milliseconds(500);
    while (!(status() & bits))
        if (Clock::now() > end)
            throw std::runtime_error(what);
}

// The low-power core of an ESP32-C6 is off until the program of the other core starts it, and looks as if it runs while it sleeps. It starts from its beginning
// when it wakes up, and has lost its breakpoints then. So leave it a request to halt, which it gets to as it starts, and state() gives them back. Only if there
// are any: a program that is only watched is not disturbed.
bool RiscvDebug::isOff()
{
    if (!m_mem.canBeOff())
        return false;
    const uint32_t s = status();
    m_off = s & kUnavailable || m_mem.nothingWakes();
    m_asleep = !m_off && m_mem.sleepsDeeply() && (m_unsure || !(s & kHalted));
    if (!m_off && !m_asleep)
        return false;
    m_wasOff = m_wasOff || m_off;
    if (m_triggers.empty())
        m_triggers.resize(2);
    bool wanted = m_hold || (m_off && m_catchingResets);
    for (Trigger &t : m_triggers)
        if (t.faults)
            t = {};
        else
            wanted = wanted || t.used;
    m_lookAt = Clock::now() + kSettled; // if it stays awake for that long
    if (wanted || m_pending)
        command(wanted ? kHaltRequest : 0);
    m_pending = wanted;
    return true;
}

// The request above got through: it is at its very first instruction. Returns whether it is to stay there.
bool RiscvDebug::wokeUp()
{
    m_pending = false;
    if (std::exchange(m_unsure, false))
        pauseFor(std::chrono::milliseconds(2));
    waitFor(kHalted, "the core did not halt as it woke up");
    command(kSeenReset);
    command(0);
    m_found = false;
    findTriggers();
    const bool stay = m_hold || (std::exchange(m_wasOff, false) && m_catchingResets);
    if (!stay)
        go(false);
    else
        setCsr(DCSR, csr(DCSR) | kEbreaks);
    return stay;
}

void RiscvDebug::noteRestart()
{
    command(kSeenReset);
    command(0);
    if (!m_mem.canBeOff()) // that one starts as often as it wakes up
        m_restarts++;
    m_crashAt = 0;
    m_atFault = false;
    m_notAt = 0;
    m_lookAt = Clock::now() + kSettled;
    // It took the triggers along.
    if (std::any_of(m_triggers.begin(), m_triggers.end(), [](const Trigger &t) { return t.used; }))
        halted([this] {
            m_found = false;
            findTriggers();
        });
}

bool RiscvDebug::recover()
{
    try {
        m_mem.reconnect();
        if (m_catchingResets) // the module may have forgotten
            catchResets(true);
        state();
        if (m_hold && !(status() & kHalted))
            stopNow();
    } catch (const CoresChanged &) {
        throw;
    } catch (const std::exception &e) {
        logProblem(std::string("Reconnecting: ") + e.what());
        return false;
    }
    return true;
}

// A reset frees a core that hangs in an access to its registers.
bool RiscvDebug::unlock()
{
    if (!m_mem.hasResetLine())
        return false;
    reset(true);
    return true;
}

void RiscvDebug::prepareFlash()
{
    if (!m_mem.isC6())
        return;
    constexpr uint32_t kFuses1 = 0x600B0834, kFuses2 = 0x600B0838; // as in ESP-IDF's headers
    const uint32_t crypt = m_mem.read32(kFuses1) >> 18 & 7;
    if (crypt == 1 || crypt == 2 || crypt == 4 || crypt == 7)
        throw std::runtime_error("this chip encrypts its flash, so a program has to be written with ESP-IDF's tools. Nothing was changed");
    if (m_mem.read32(kFuses2) >> 20 & 1)
        throw std::runtime_error("this chip only starts signed programs (secure boot), so they have to be written with ESP-IDF's tools. Nothing was changed");
    prepareRam();
}

// Functions in the ROM of an ESP32-C6 need its variables, and the program in flash must not run. So have it start as if to wait for a download.
void RiscvDebug::prepareRam()
{
    if (!m_mem.isC6())
        return;
    constexpr uint32_t kStartup = 0x600B1034, kDownload = 1u << 30;
    const uint32_t old = m_mem.read32(kStartup);
    m_mem.write32(kStartup, old | kDownload);
    try {
        resume();
        pauseFor(std::chrono::milliseconds(30));
        halt();
    } catch (...) {
        m_mem.write32(kStartup, old & ~kDownload);
        throw;
    }
    m_mem.write32(kStartup, old & ~kDownload);
    if (pc() - 0x40000000 >= 0x50000)
        throw std::runtime_error("the chip's boot ROM did not wait for a download");
}

RiscvDebug::State RiscvDebug::state()
{
    if (isOff())
        return m_off ? State::Held : State::Sleeping;
    if (!m_pending && std::exchange(m_unsure, false)) { // then the module said so, but it need not be true
        command(kHaltRequest);
        pauseFor(std::chrono::milliseconds(2));
        command(0);
        go(false);
    }
    if (m_pending) {
        if (!wokeUp())
            return State::Running;
        m_hold = m_atReset = true;
        return State::Halted;
    }
    uint32_t s = status();
    if (s & kUnavailable)
        m_mem.reconnect(); // throws if that is still so
    if (s & kWasReset) {
        noteRestart();
        s = status();
        m_atReset = m_catchingResets && (s & kHalted);
        if (m_hold && !(s & kHalted)) {
            stopNow();
            s = kHalted;
        }
    }
    if ((s & kHalted) && !m_hold && !m_atReset) {
        m_mem.holdWatchdogs(true);
        if (answer()) {
            go(false);
            return State::Running;
        }
        if (m_crashAt && pc() == m_crashAt) {
            m_crashAt = 0;
            writeTrigger(0);
        }
        if (atHandler() && !m_atFault) { // for something else, which is no business of ours
            m_hold = true;
            step();
            m_stepped = false;
            if (!m_atFault) {
                m_hold = false;
                go(false);
                return State::Running;
            }
        }
    }
    if (!(s & kHalted) && m_catching && m_lookAt && Clock::now() > *m_lookAt) {
        m_lookAt.reset();
        halted([] { }); // looks as it goes on
    }
    m_hold = m_hold || (s & kHalted);
    if (s & kHalted)
        m_mem.holdWatchdogs(true);
    return s & kHalted ? State::Halted : State::Running;
}

// Programs can ask the debugger for something by halting in a certain way ("semihosting"), and wait for the answer. Those of ESP-IDF do so as soon as they
// notice a debugger. Answers if the core halted for that, and has it go past.
bool RiscvDebug::answer()
{
    if ((csr(DCSR) >> 6 & 7) != 1)
        return false;
    const uint32_t at = pc();
    uint32_t code[3] = {};
    try {
        for (uint32_t i = 0; i < 6; i++)
            code[i / 2] |= m_mem.readUnit(at - 4 + 2 * i, 2) << 16 * (i % 2);
    } catch (const std::exception &) {
        m_mem.clearErrors();
        return false;
    }
    if (code[0] != 0x01F01013 || code[1] != kEbreak || code[2] != 0x40705013)
        return false;
    constexpr uint32_t kSetBreakpoint = 0x103, kSetWatchpoint = 0x104, kPanic = 0x116; // ESP-IDF's own
    const uint32_t what = general(10), with = general(11);
    uint32_t result = ~0u; // failed
    if (what == kSetBreakpoint) { // after a crash, to halt once more where that was. It would crash again and again otherwise
        findTriggers();
        if (m_triggers.empty())
            return false;
        m_crashAt = m_mem.read32(with + 8) & ~1u;
        const Trigger old = std::exchange(m_triggers[0], {m_crashAt, 0, Access::Any, true}); // borrowed until then
        writeTrigger(0);
        m_triggers[0] = old;
    } else if (what == kSetWatchpoint) {
        result = 0; // here, this is what that means
        if (!std::exchange(m_told, true))
            log("The program asked the debugger for a watchpoint of its own, such as to guard a stack. It goes on without");
    } else if (what == kPanic) {
        try {
            const uint32_t text = m_mem.read32(with), size = std::min(m_mem.read32(with + 4), 200u);
            const Bytes bytes = m_mem.readBytes(text, size);
            logProblem("The program reports a crash: " + std::string(bytes.begin(), std::find(bytes.begin(), bytes.end(), uint8_t(0))));
        } catch (const std::exception &) {
            m_mem.clearErrors();
        }
        result = 0;
    }
    setGeneral(10, result);
    setCsr(DPC, at + 4);
    return true;
}

// Exceptions have an address of their own if the handler is a table, as in programs of ESP-IDF and the Pico SDK. Otherwise interrupts get there too.
void RiscvDebug::placeCatch()
{
    if (m_off || m_asleep) {
        m_lookAt = Clock::now() + kSettled;
        return;
    }
    findTriggers();
    const uint32_t handler = csr(csrOf(uint8_t(Csr::Mtvec))) & ~3u;
    const auto old = std::find_if(m_triggers.begin(), m_triggers.end(), [](const Trigger &t) { return t.faults; });
    if (old != m_triggers.end() && (old->address == handler || m_lookAt)) // after a reset, most likely the program will use the same again
        return;
    dropCatch();
    if (!handler || handler == m_notAt)
        return;
    const auto slot = std::find_if(m_triggers.rbegin(), m_triggers.rend(), [](const Trigger &t) { return !t.used; });
    if (slot == m_triggers.rend())
        return;
    *slot = {handler, 0, Access::Any, true, true};
    writeTrigger(size_t(m_triggers.rend() - slot) - 1);
}

void RiscvDebug::dropCatch()
{
    for (size_t i = 0; i < m_triggers.size(); i++)
        if (m_triggers[i].faults) {
            m_triggers[i] = {};
            writeTrigger(i);
        }
}

void RiscvDebug::catchFaults(bool on)
{
    if (on == m_catching)
        return;
    m_catching = on;
    m_notAt = 0;
    halted([this] { m_catching ? placeCatch() : dropCatch(); });
}

bool RiscvDebug::atHandler()
{
    const auto slot = std::find_if(m_triggers.begin(), m_triggers.end(), [](const Trigger &t) { return t.faults; });
    if (m_atFault || slot == m_triggers.end() || csr(DPC) != slot->address)
        return m_atFault;
    const uint32_t cause = csr(csrOf(uint8_t(Csr::Mcause)));
    if (!(cause >> 31) && ((cause & 0xFFF) < 8 || (cause & 0xFFF) > 11)) {
        m_faultPc = csr(csrOf(uint8_t(Csr::Mepc)));
        return m_atFault = true;
    }
    if (++m_otherTraps >= 3) { // it would take a millisecond each time
        m_otherTraps = 0;
        m_notAt = slot->address;
        dropCatch();
        log("Faults are not caught before their handler, as this program uses the same one for interrupts or calls of the system");
    }
    return true;
}

RiscvDebug::Reason RiscvDebug::reason(uint32_t *address)
{
    if (m_atFault)
        return Reason::Fault;
    if (m_atReset)
        return Reason::Reset;
    switch (csr(DCSR) >> 6 & 7) {
    case 1: return Reason::Breakpoint;
    case 2:
        // A watchpoint halts before the access, so the instruction is still to come. Which one it was is only known if there is just one.
        if (const uint32_t at = pc(); std::any_of(m_triggers.begin(), m_triggers.end(), [&](const Trigger &t) { return t.used && !t.size && t.address == at; }))
            return Reason::Breakpoint;
        for (const Trigger &t : m_triggers)
            if (t.used && t.size) {
                if (address)
                    *address = t.address;
                return Reason::Watchpoint;
            }
        return Reason::Breakpoint;
    case 3: return Reason::Request;
    case 4: return m_stepped ? Reason::Step : Reason::Request;
    case 5: return Reason::Reset;
    default: return Reason::None;
    }
}

void RiscvDebug::stopNow()
{
    command(kHaltRequest);
    try {
        waitFor(kHalted, "the core did not halt on request");
    } catch (const std::exception &) {
        command(0);
        throw;
    }
    command(0);
    m_mem.holdWatchdogs(true);
    m_ebreaks = true;
    if (const uint32_t d = csr(DCSR); (d & kEbreaks) != kEbreaks)
        setCsr(DCSR, d | kEbreaks);
}

void RiscvDebug::halted(const std::function<void()> &f)
{
    if (isOff() || status() & kHalted) {
        f();
        return;
    }
    stopNow();
    try {
        f();
    } catch (...) {
        go(false);
        throw;
    }
    go(false);
}

void RiscvDebug::halt()
{
    m_stepped = false;
    if (m_mem.canBeOff()) {
        m_hold = true;
        const auto end = Clock::now() + std::chrono::seconds(1);
        while (isOff()) { // it halts as soon as it starts
            if (m_off || Clock::now() > end)
                return;
            pauseFor(std::chrono::milliseconds(1));
        }
    }
    if (state() != State::Halted)
        stopNow();
    m_hold = true;
}

void RiscvDebug::go(bool single)
{
    if (m_catching && !single && !m_leaving)
        placeCatch();
    m_ebreaks = !m_leaving;
    const uint32_t d = csr(DCSR), wanted = (d & ~(kStepOne | kEbreaks)) | (m_leaving ? 0 : kEbreaks) | (single ? kStepOne : 0);
    if (d != wanted)
        setCsr(DCSR, wanted);
    if (!single)
        m_mem.holdWatchdogs(false);
    command(kResumeRequest);
    waitFor(kResumed, "the core did not go on");
    command(0);
    if (single)
        waitFor(kHalted, "the core did not halt after a step");
}

// An EBREAK in the program would halt the core again and again, so go past it.
bool RiscvDebug::skipEbreak()
{
    if (answer())
        return true;
    if ((csr(DCSR) >> 6 & 7) != 1)
        return false;
    const uint32_t at = pc();
    try {
        const uint32_t low = m_mem.readUnit(at, 2), high = m_mem.readUnit(at + 2, 2);
        const uint32_t size = low == kShortEbreak ? 2 : (low | high << 16) == kEbreak ? 4 : 0;
        if (size)
            setCsr(DPC, at + size);
        return size > 0;
    } catch (const std::exception &) { // it does not point to memory
        m_mem.clearErrors();
        return false;
    }
}

void RiscvDebug::step()
{
    if (state() != State::Halted)
        throw std::runtime_error("the core is running");
    m_atReset = false;
    m_stepped = true;
    m_atFault = false; // so into the handler
    if (skipEbreak()) {
        setCsr(DCSR, (csr(DCSR) & ~(7u << 6)) | 4u << 6); // that was the step
        return;
    }
    const uint32_t at = pc();
    const auto here = std::find_if(m_triggers.begin(), m_triggers.end(), [&](const Trigger &t) { return t.used && (t.size || t.address == at); });
    std::vector<size_t> off; // they would halt it again before it does anything
    for (size_t i = size_t(here - m_triggers.begin()); i < m_triggers.size(); i++)
        if (m_triggers[i].used && (m_triggers[i].size || m_triggers[i].address == at)) {
            m_triggers[i].used = false;
            writeTrigger(i);
            m_triggers[i].used = true;
            off.push_back(i);
        }
    go(true);
    for (const size_t i : off)
        writeTrigger(i);
    atHandler();
}

void RiscvDebug::resume()
{
    m_hold = false;
    if (state() != State::Halted)
        return;
    m_atFault = false;
    skipEbreak();
    const uint32_t at = pc();
    if ((csr(DCSR) >> 6 & 7) == 2 || std::any_of(m_triggers.begin(), m_triggers.end(), [&](const Trigger &t) { return t.used && !t.size && t.address == at; }))
        step();
    if (m_atFault) { // at the very next instruction
        m_hold = true;
        return;
    }
    m_stepped = m_atReset = false;
    m_hold = false; // state() sets it
    go(false);
}

void RiscvDebug::reset(bool stop)
{
    m_resets++;
    m_hold = false; // until it is through
    m_found = m_atReset = m_stepped = m_atFault = false;
    m_crashAt = 0;
    m_notAt = 0;
    m_lookAt = Clock::now() + kSettled;
    m_mem.restartChip(stop || m_catchingResets);
    if (m_mem.canBeOff()) { // and now the program of the other core has to start this one
        m_hold = stop;
        const auto end = Clock::now() + std::chrono::seconds(1);
        while (isOff() && Clock::now() < end)
            pauseFor(std::chrono::milliseconds(1));
        state();
        m_atReset = stop && !m_off;
        return;
    }
    if (stop || m_catchingResets)
        waitFor(kHalted, "the core did not halt after the reset");
    command(kSeenReset | (m_catchingResets ? 0 : kNoResetHalt)); // it was ours
    command(0);
    if (stop || std::any_of(m_triggers.begin(), m_triggers.end(), [](const Trigger &t) { return t.used; }))
        halted([this] {
            findTriggers();
            setCsr(DCSR, csr(DCSR) | kEbreaks);
        });
    if (stop) {
        m_hold = m_atReset = true;
    } else if (status() & kHalted) {
        go(false);
    }
}

void RiscvDebug::transfer(uint32_t what)
{
    m_mem.setModule(COMMAND, what);
    uint32_t s = 0;
    for (int i = 0; (s = m_mem.module(ABSTRACTCS)) & kBusy; i++)
        if (i == 100)
            throw std::runtime_error("the core does not give access to its registers");
    if (const uint32_t error = s & kCommandError) {
        m_mem.setModule(ABSTRACTCS, kCommandError);
        throw std::runtime_error(error >> 8 == 4 ? "the core is running" : error >> 8 == 3 ? "the core has no such register" : "the core refused access to a register (error " + std::to_string(error >> 8) + ")");
    }
}

uint32_t RiscvDebug::general(unsigned number)
{
    transfer(kRegister | number);
    return m_mem.module(DATA0);
}

void RiscvDebug::setGeneral(unsigned number, uint32_t value)
{
    m_mem.setModule(DATA0, value);
    transfer(kRegister | kStore | number);
}

// Control registers are only within reach of instructions, which the core executes while it is halted.
uint32_t RiscvDebug::csr(uint32_t number)
{
    const uint32_t old = general(kS0);
    m_mem.setModule(PROGBUF0, number << 20 | 2u << 12 | kS0 << 7 | 0x73); // csrr s0, number
    m_mem.setModule(PROGBUF1, kEbreak);
    uint32_t value = 0;
    try {
        transfer(kExecute);
        value = general(kS0);
    } catch (...) {
        setGeneral(kS0, old);
        throw;
    }
    setGeneral(kS0, old);
    return value;
}

void RiscvDebug::setCsr(uint32_t number, uint32_t value)
{
    const uint32_t old = general(kS0);
    m_mem.setModule(PROGBUF0, number << 20 | kS0 << 15 | 1u << 12 | 0x73); // csrw number, s0
    m_mem.setModule(PROGBUF1, kEbreak);
    m_mem.setModule(DATA0, value);
    try {
        transfer(kRegister | kStore | kExecute | kS0);
    } catch (...) {
        setGeneral(kS0, old);
        throw;
    }
    setGeneral(kS0, old);
}

uint32_t RiscvDebug::readRegister(uint8_t number)
{
    if (!(status() & kHalted))
        throw std::runtime_error("the core is running");
    if (number == kRiscvPc && m_atFault)
        return m_faultPc;
    return number == 0 ? 0 : number < 32 ? general(number) : csr(csrOf(number));
}

std::vector<uint32_t> RiscvDebug::readRegisters(std::span<const uint8_t> numbers)
{
    // A command takes the core a few cycles, much less than a transfer does. Should one not be ready, all are read again with more patience.
    std::vector<Memory::Op> ops;
    const auto at = [](uint32_t n) { return RiscvMemory::moduleAddress(n); };
    for (const uint8_t n : numbers)
        if (n > 0 && n < 32)
            ops.insert(ops.end(), {{at(COMMAND), 1, true, kRegister | n}, {at(DATA0)}});
    ops.push_back({at(ABSTRACTCS)});
    const auto raw = m_mem.batch(ops);
    const bool failed = raw.back() & kCommandError;
    if (failed)
        m_mem.setModule(ABSTRACTCS, kCommandError);
    std::vector<uint32_t> values;
    size_t next = 0;
    for (const uint8_t n : numbers)
        values.push_back(n == 0 ? 0 : n < 32 && !failed ? raw[next++] : readRegister(n));
    return values;
}

void RiscvDebug::writeRegister(uint8_t number, uint32_t value)
{
    if (number == 0)
        return;
    if (number == kRiscvPc && std::exchange(m_atFault, false)) { // it goes on somewhere else, as if there had been no fault
        const uint32_t mstatus = csrOf(uint8_t(Csr::Mstatus)), now = csr(mstatus);
        setCsr(mstatus, (now & ~8u) | (now >> 4 & 8u));
    }
    number < 32 ? setGeneral(number, value) : setCsr(csrOf(number), value);
}

// Empties them, except for those in use here: another debugger may have left some set. The core must be halted.
void RiscvDebug::findTriggers()
{
    if (m_off || m_asleep || std::exchange(m_found, true))
        return;
    size_t count = 0;
    for (; count < 16; count++) {
        setCsr(TSELECT, uint32_t(count));
        if (csr(TSELECT) != count || csr(TDATA1) >> 28 == 0)
            break;
    }
    if (m_triggers.empty() && count) {
        setCsr(TSELECT, 0);
        setCsr(TDATA1, kCompare | kStoring);
        m_watches = csr(TDATA1) & kStoring;
    }
    m_triggers.resize(count);
    for (size_t i = 0; i < count; i++)
        writeTrigger(i);
}

void RiscvDebug::writeTrigger(size_t slot)
{
    if (m_off || m_asleep) // once it starts
        return;
    const Trigger &t = m_triggers[slot];
    setCsr(TSELECT, uint32_t(slot));
    setCsr(TDATA1, 2u << 28 | 1u << 27);
    if (!t.used)
        return;
    const uint32_t what = !t.size ? kExecuting : t.access == Access::Any ? kLoad | kStoring : t.access == Access::Write ? kStoring : kLoad;
    setCsr(TDATA2, t.address);
    setCsr(TDATA1, kCompare | what);
    if ((csr(TDATA1) & 7) != what) {
        setCsr(TDATA1, 2u << 28 | 1u << 27);
        throw std::runtime_error("this core has no watchpoints for that, only breakpoints");
    }
}

unsigned RiscvDebug::breakpoints()
{
    halted([this] { findTriggers(); });
    return unsigned(m_triggers.size());
}

unsigned RiscvDebug::watchpoints()
{
    const unsigned all = breakpoints();
    return m_watches ? all : 0;
}

size_t RiscvDebug::freeTrigger()
{
    auto slot = std::find_if(m_triggers.begin(), m_triggers.end(), [](const Trigger &t) { return !t.used; });
    if (slot == m_triggers.end()) // what the user wants comes first
        slot = std::find_if(m_triggers.begin(), m_triggers.end(), [](const Trigger &t) { return t.faults; });
    if (slot == m_triggers.end())
        throw std::runtime_error("all " + std::to_string(m_triggers.size()) + " hardware breakpoints are in use");
    return size_t(slot - m_triggers.begin());
}

void RiscvDebug::setBreakpoint(uint32_t address)
{
    address &= ~1u;
    if (std::any_of(m_triggers.begin(), m_triggers.end(), [&](const Trigger &t) { return t.used && !t.faults && !t.size && t.address == address; }))
        return;
    halted([&] {
        findTriggers();
        const size_t slot = freeTrigger();
        m_triggers[slot] = {address, 0, Access::Any, true};
        writeTrigger(slot);
    });
}

void RiscvDebug::clearBreakpoint(uint32_t address) { clearWatchpoint(address & ~1u, 0, Access::Any); }

void RiscvDebug::setWatchpoint(uint32_t address, uint32_t size, Access access)
{
    if ((size != 1 && size != 2 && size != 4) || address % size)
        throw std::runtime_error("watchpoints cover 1, 2 or 4 aligned bytes");
    halted([&] {
        findTriggers();
        const size_t slot = freeTrigger();
        m_triggers[slot] = {address, size, access, true};
        try {
            writeTrigger(slot);
        } catch (...) {
            m_triggers[slot].used = false;
            throw;
        }
    });
}

void RiscvDebug::clearWatchpoint(uint32_t address, uint32_t size, Access access)
{
    for (size_t i = 0; i < m_triggers.size(); i++)
        if (Trigger &t = m_triggers[i]; t.used && !t.faults && t.address == address && t.size == size && t.access == access) {
            t.used = false;
            halted([&] { writeTrigger(i); });
            return;
        }
}

bool RiscvDebug::catchResets(bool on)
{
    m_catchingResets = on;
    if (m_mem.canBeOff()) // see isOff()
        return true;
    command(on ? kResetHalt : kNoResetHalt);
    command(0);
    return true;
}

void RiscvDebug::clearAll()
{
    for (const Trigger &t : std::vector(m_triggers))
        if (t.used)
            clearWatchpoint(t.address, t.size, t.access);
}

void RiscvDebug::leaveHalted()
{
    catchFaults(false);
    if (m_catchingResets)
        catchResets(false);
    clearAll();
}

void RiscvDebug::detach()
{
    leaveHalted();
    if (state() == State::Halted)
        resume();
    if (isOff())
        return;
    // Or a program with an EBREAK would wait for a debugger that is gone. Some also ask whether there is one.
    if (!m_ebreaks)
        return;
    // It may be asking for several things in a row just now.
    const auto end = Clock::now() + std::chrono::milliseconds(300);
    for (auto last = Clock::now(); Clock::now() < end && Clock::now() - last < std::chrono::milliseconds(20);)
        if (status() & kHalted) {
            if (state() == State::Halted)
                resume();
            last = Clock::now();
        }
    m_leaving = true;
    try {
        if (!(status() & kHalted))
            stopNow();
        answer();
        go(false);
    } catch (...) {
        m_leaving = false;
        throw;
    }
    m_leaving = false;
}

} // namespace probe
