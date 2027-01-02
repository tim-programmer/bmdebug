#include "probe/riscv_memory.h"
#include "probe/log.h"
#include "probe/pause.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <utility>
#include <stdexcept>

namespace probe {
namespace {

using namespace swd;

// On the RP2350: where its access ports are.
constexpr uint32_t kArmPort = 0x2000, kModulePort = 0xA000, kRescuePort = 0x80000, kRegisters = 0xD00;
constexpr uint32_t kArchsel = 0x40120158, kArchselStatus = 0x4012015C;
constexpr uint32_t kRamStart = 0x20000000, kRamEnd = 0x20082000;

// The ESP32-C6, from its technical reference manual.
constexpr uint32_t kC6 = 0x0000DC25, kC6RamStart = 0x40800000, kC6RamEnd = 0x40880000, kC6LowPowerRam = 0x50000000;
constexpr uint32_t kUnlock = 0x50D83AA1;
struct Watchdog {
    uint32_t setup, lock, feed;
    uint32_t off, on; // bits to clear and to set in `setup`, for it to wait
};
constexpr Watchdog kC6Watchdogs[] = {
    {0x60008048, 0x60008064, 0x60008060, 1u << 31 | 1u << 14, 0}, // of both timer groups. The other bit is for while the chip starts
    {0x60009048, 0x60009064, 0x60009060, 1u << 31 | 1u << 14, 0},
    {0x600B1C00, 0x600B1C18, 0x600B1C14, 1u << 31 | 1u << 12, 0}, // of the part that stays powered
    {0x600B1C1C, 0x600B1C20, 0, 0, 1u << 18}, // the super watchdog can be fed by the chip itself
};

// Timers that programs usually have running: the system timer, of which ESP-IDF uses this half for the time since the start and which is
// read by its "update" bit, and TIMER0 of the RP2350.
constexpr uint32_t kLatch = 1u << 30;

// Registers of the Debug Module.
constexpr uint32_t DMCONTROL = 0x10, DMSTATUS = 0x11, SBCS = 0x38, SBADDRESS0 = 0x39, SBDATA0 = 0x3C;
constexpr uint32_t kHalted = 1u << 9, kUnavailable = 1u << 12, kNonexistent = 1u << 14, kWasReset = 1u << 19; // in DMSTATUS
constexpr uint32_t kResetHalt = 1u << 3, kClearResetHalt = 1u << 2;  // in DMCONTROL
constexpr uint32_t kErrors = 1u << 22 | 7u << 12, kSize32 = 2u << 17, kBusy = 1u << 21; // in SBCS

// What writing an address, and reading or writing data, sets off.
constexpr uint32_t kOnAddress = 1u << 20 | kSize32; // the address reads
constexpr uint32_t kOnData = 1u << 15;              // reading data reads once more
constexpr uint32_t kNext = 1u << 16;                // each access goes on to the next address
constexpr uint32_t kRun = kOnAddress | kOnData | kNext, kAgain = kOnAddress | kOnData;
constexpr uint32_t kWrite = kSize32 | kNext;

constexpr uint32_t kModuleStart = RiscvMemory::moduleAddress(0);
bool isModule(uint32_t address) { return address >= kModuleStart; }

std::string busError(uint32_t sbcs)
{
    static const char *const names[] = {"", "the bus did not answer", "there is nothing at this address", "the address is not aligned", "the chip cannot access this size there",
                                        "error 5", "error 6", "the chip refused the access"};
    return sbcs >> 22 & 1 ? "the chip's bus was too slow for the SWD clock" : names[sbcs >> 12 & 7];
}

} // namespace

// Transfers in the making, in packets that the probe takes. Leaves out what would change nothing.
class RiscvMemory::Script {
public:
    Script(const Setting &setting, size_t packetSize) : m_setting(setting), m_limit(packetSize - 1) { }

    void mode(uint32_t value)
    {
        if (m_setting.mode == value)
            return;
        setModule(SBCS, value); // and leaves errors there to be seen
        m_setting.mode = value;
    }
    void setModule(uint32_t number, uint32_t value)
    {
        at(number);
        transfer(AP_DRW, value);
    }
    void module(uint32_t number)
    {
        at(number);
        transfer(AP_DRW | kRead);
    }
    // The mode goes on to the next address, or repeats this one.
    void address(uint32_t a) { setModule(SBADDRESS0, a); }
    void data() { module(SBDATA0); }
    void read(uint32_t a)
    {
        mode(kOnAddress);
        address(a);
        data();
    }
    // Words in a row. Never reads beyond the last one: that could be a register which reading changes, or nothing at all.
    void read(uint32_t a, uint32_t words)
    {
        if (words < 3) {
            for (uint32_t i = 0; i < words; i++)
                read(a + 4 * i);
            return;
        }
        mode(kRun);
        address(a);
        for (uint32_t i = 0; i + 1 < words; i++)
            data();
        mode(kOnAddress);
        data();
    }

    std::vector<Bytes> packets;
    std::vector<size_t> expected; // words in each response
    size_t length = 0;            // so far, in transfers
    const Setting &setting() const { return m_setting; }

private:
    void at(uint32_t number)
    {
        if (m_setting.tar == 4 * number)
            return;
        transfer(AP_TAR, 4 * number);
        m_setting.tar = 4 * number;
    }
    void transfer(uint8_t reg, std::optional<uint32_t> value = {})
    {
        const size_t bytes_ = value ? 5 : 1;
        if (packets.empty() || packets.back().size() + bytes_ > m_limit || packets.back()[2] == 255 || (!value && 3 + 4 * (expected.back() + 1) > m_limit)) {
            packets.push_back({kTransfer, 0, 0});
            expected.push_back(0);
        }
        Bytes &p = packets.back();
        p.push_back(reg);
        p[2]++;
        length++;
        if (value)
            put32(p, *value);
        else
            expected.back()++;
    }

    Setting m_setting;
    size_t m_limit;
};

RiscvMemory::RiscvMemory(DapLink &dap, uint32_t clockHz, unsigned core) : m_swd(dap), m_dap(dap), m_clockHz(clockHz), m_core(core) { reconnect(); }

RiscvMemory::~RiscvMemory()
{
    try {
        // Programs can tell from this whether there is a debugger, and ask it for things. A halted core would go on, though.
        if (m_dap.jtag() && !(module(DMSTATUS) & kHalted))
            setModule(DMCONTROL, 0);
    } catch (...) {
    }
    try {
        const uint8_t disconnect[] = {0x03};
        m_dap.commandOk(disconnect);
    } catch (...) { // nothing useful to do while tearing down
    }
}

void RiscvMemory::reconnect()
{
    m_swd.connect(m_clockHz);
    try {
        if (!m_dap.jtag())
            m_dap.commandOk(kToSwd);
        m_dpIdr = m_swd.read(DP_DPIDR);
    } catch (const std::exception &e) {
        throw std::runtime_error(std::string("the chip does not answer the probe. Check its power, the wires and the clock (") + e.what() + ")");
    }
    openModule();
}

void RiscvMemory::openModule()
{
    m_setting = {};
    m_swd.powerUp();
    m_swd.write(DP_SELECT, kModulePort | 0xDF0);
    m_apIdr = m_swd.read(AP_IDR);
    m_swd.write(DP_SELECT, kModulePort | kRegisters);
    m_swd.write(AP_CSW, 0x23000042); // privileged data access, 32-bit, without auto-increment
    setModule(DMCONTROL, control());
    freeBus();
    setModule(SBCS, kOnAddress | kErrors); // it keeps an error, also from an earlier connection
    const uint32_t status = module(DMSTATUS);
    if (status & kNonexistent)
        throw std::runtime_error("there is no RISC-V core " + std::to_string(m_core));
    if (const uint32_t sizes = module(SBCS) & 31; !(sizes & 4))
        throw std::runtime_error("the chip's debug module cannot read memory by itself, which is the only way that this app knows");
    else
        m_sizes = sizes;
    if (status & kUnavailable && canBeOff())
        return;
    if (status & kUnavailable && m_dap.jtag())
        throw CoreOff("core " + std::to_string(m_core) + " is off now: another core has not started it, or it sleeps");
    if (status & kUnavailable)
        throw CoresChanged("core " + std::to_string(m_core) + " does not run as a RISC-V core now");
}

// An access waits forever if a reset came in between, or for a peripheral that has no clock. Starting the module again helps, which leaves the core as it is.
void RiscvMemory::freeBus()
{
    if (!m_dap.jtag() || !(module(SBCS) & kBusy))
        return;
    pauseFor(std::chrono::milliseconds(2));
    if (!(module(SBCS) & kBusy))
        return;
    setModule(DMCONTROL, 0);
    setModule(DMCONTROL, control());
}

bool RiscvMemory::isC6() const { return m_dpIdr == kC6; }

bool RiscvMemory::isRam(uint32_t address) const 
{
    return isC6() ? (address >= kC6RamStart && address < kC6RamEnd) || (address >= kC6LowPowerRam && address < kC6LowPowerRam + 0x4000) : Memory::isRam(address);
}

bool RiscvMemory::sleepsDeeply()
{
    // ESP-IDF has it start from the beginning when it wakes up, but not if there was a debugger, for the sake of breakpoints. Then it is stuck after the first time.
    constexpr uint32_t kStartsAnew = 1u << 30;
    const uint32_t v = read32(kLowPower);
    if (!(v & kStartsAnew))
        write32(kLowPower, v | kStartsAnew);
    return v & 1;
}

void RiscvMemory::holdWatchdogs(bool on)
{
    if (!isC6() || m_core > 0 || on != m_watchdogs.empty()) // the other core goes on, and sees to them
        return;
    if (!on) {
        batch(std::exchange(m_watchdogs, {}));
        return;
    }
    std::vector<Op> now;
    for (const Watchdog &w : kC6Watchdogs) {
        const uint32_t setup = read32(w.setup), wanted = (setup & ~w.off) | w.on;
        now.insert(now.end(), {{w.lock, 1, true, kUnlock}, {w.setup, 1, true, wanted}, {w.lock, 1, true, 0}});
        m_watchdogs.push_back({w.lock, 1, true, kUnlock});
        m_watchdogs.push_back({w.setup, 1, true, setup});
        if (w.feed)
            m_watchdogs.push_back({w.feed, 1, true, 1});
        m_watchdogs.push_back({w.lock, 1, true, 0});
    }
    batch(now);
}

// All of the chip, unlike a reset through the module, which leaves clocks and peripherals as they were.
void RiscvMemory::restartByPin(bool stop)
{
    m_watchdogs.clear(); // they start anew
    // Always halts it first. A core that was halted before would otherwise come back half halted, and hang at the first access to a register.
    // The reset leaves the low-power core as it is. It would go on while the main one writes its program anew, so end it first, as ESP-IDF does. And let it go if
    // it is halted: the debug module would say so forever, whatever it does.
    if (isC6())
        try {
            clearErrors();
            constexpr uint32_t kLowPowerCore = 1 | 1u << 16;
            setModule(DMCONTROL, kLowPowerCore); // the request is for the one that was chosen before
            if (module(DMSTATUS) & kHalted) {
                setModule(DMCONTROL, kLowPowerCore | 1u << 30);
                pauseFor(std::chrono::milliseconds(1));
            }
            setModule(DMCONTROL, control());
            write32(kLowPower + 4, 1u << 31);
            pauseFor(std::chrono::milliseconds(1));
        } catch (const std::exception &) { // a reset is often wanted because something is wrong
            clearErrors();
        }
    if (canBeOff()) { // the other one has to start it
        setModule(DMCONTROL, 1u | 1u << 28 | kClearResetHalt);
        setModule(DMCONTROL, control() | 1u << 28 | (stop ? kResetHalt : kClearResetHalt));
    } else {
        setModule(DMCONTROL, control() | 1u << 28 | kResetHalt); // has seen earlier resets
    }
    m_dap.holdReset(true);
    pauseFor(std::chrono::milliseconds(1));
    m_dap.holdReset(false);
    pauseFor(std::chrono::milliseconds(1));
    openModule();
    for (int i = 0; i < 100 && !canBeOff() && !(module(DMSTATUS) & 1u << 9); i++)
        pauseFor(std::chrono::milliseconds(1));
    // This reset leaves clocks as they were. Programs in RAM can turn off that of the flash, and the boot ROM would wait for it forever.
    constexpr uint32_t kFlashClock = 0x60096018;
    if (isC6())
        if (const uint32_t v = read32(kFlashClock); !(v & 1))
            write32(kFlashClock, v | 1);
    if (!stop)
        setModule(DMCONTROL, control() | kClearResetHalt);
}

void RiscvMemory::restartChip(bool stop)
{
    if (m_dap.jtag())
        return restartByPin(stop);
    uint32_t cores = 1u << m_core;
    try {
        clearErrors();
        cores |= read32(kArchselStatus) & 3;
    } catch (const std::exception &) { // at least this one
    }
    m_setting = {};
    restartAs(m_dap, m_clockHz, cores, stop ? 1u << m_core : 0);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (;;)
        try {
            openModule();
            return;
        } catch (const std::exception &) {
            if (std::chrono::steady_clock::now() > end)
                throw;
            pauseFor(std::chrono::milliseconds(5));
        }
}

void RiscvMemory::restartAs(DapLink &dap, uint32_t clockHz, uint32_t riscv, uint32_t stop)
{
    constexpr uint32_t kRestart = 1u << 31, kChipReset = 0x4010002C, kPassword = 0x5AFEu << 16, kRescued = 1u << 4, kAircr = 0xE000ED0C;
    DebugPort port(dap);
    port.connect(clockHz);
    dap.commandOk(kToSwd);
    port.read(DP_DPIDR);
    for (const uint32_t what : {0x1Fu, 0x1Eu}) // give up on whatever is under way, then clear the errors
        try {
            port.write(DP_ABORT, what);
        } catch (const std::exception &) {
        }
    port.powerUp();
    port.write(DP_SELECT, 2);
    const uint32_t chip = port.read(DP_CTRL_STAT) & 0x0FFFFFFF; // TARGETID, in this bank
    if (chip != 0x00040927)
        throw std::runtime_error("this is not an RP2350");
    // The port meant for rescue resets all of the chip, also DMA, USB and the watchdog. It has Arm cores then, which wait in the boot ROM.
    port.write(DP_SELECT, kRescuePort);
    port.write(AP_CSW, kRestart); // register 0, here the control
    pauseFor(std::chrono::milliseconds(2));
    port.write(AP_CSW, 0);
    const auto select = [&](uint32_t at, uint32_t csw) {
        port.write(DP_SELECT, at | kRegisters);
        port.write(AP_CSW, csw);
    };
    const auto poke = [&](uint32_t address, uint32_t value) {
        port.write(AP_TAR, address);
        port.write(AP_DRW, value);
        port.read(DP_CTRL_STAT); // surfaces a fault
    };
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (;;)
        try {
            pauseFor(std::chrono::milliseconds(5));
            port.powerUp();
            select(kArmPort, 0x23000052);
            poke(kArchsel, riscv);
            break;
        } catch (const std::exception &) {
            if (std::chrono::steady_clock::now() > end)
                throw;
        }
    if (!riscv && stop) // they wait already, and another reset would start the program, which can change the cores again
        return;
    poke(kChipReset, kPassword | kRescued); // or the boot ROM would go on waiting instead of starting the program
    select(kModulePort, 0x23000042);
    poke(4 * DMCONTROL, 1); // switches the module on
    for (const uint32_t core : {0u, 1u})
        poke(4 * DMCONTROL, 1 | core << 16 | (stop >> core & 1 ? kResetHalt : kClearResetHalt));
    // A core looks which kind it is to be as it leaves a reset.
    for (const unsigned core : {1u, 0u})
        try {
            select(kArmPort << core, 0x23000052); // 0x2000, 0x4000
            poke(kAircr, 0x05FA0004);
        } catch (const std::exception &) { // the port goes with the Arm core
            port.clearErrors();
        }
    pauseFor(std::chrono::milliseconds(5));
}

void RiscvMemory::clearErrors()
{
    m_setting = {};
    m_swd.clearErrors();
    freeBus();
    setModule(SBCS, kOnAddress | kErrors);
}

void RiscvMemory::check() { module(DMSTATUS); }

std::string RiscvMemory::condition()
{
    std::string text = ". Debug port ID " + hex(m_dpIdr);
    try {
        text += ", status " + hex(m_swd.read(DP_CTRL_STAT)) + ", DMSTATUS " + hex(module(DMSTATUS)) + ", SBCS " + hex(module(SBCS));
    } catch (const std::exception &) {
        text += ", status unreadable";
    }
    return text;
}

// Everything that was read.
std::vector<uint32_t> RiscvMemory::run(const Script &script)
{
    m_setting = {}; // until it went well
    const auto replies = m_dap.commands(script.packets);
    std::vector<uint32_t> out;
    for (size_t i = 0; i < replies.size(); i++) {
        checkTransfer(script.packets[i], replies[i], script.expected[i]);
        for (size_t w = 0; w < script.expected[i]; w++)
            out.push_back(get32(&replies[i][3 + 4 * w]));
    }
    m_setting = script.setting();
    return out;
}

// The module does not make the debugger wait for slow memory, such as flash before the program has set it up: it only says afterwards that
// it was asked too early.
struct TooSlow : std::runtime_error {
    using runtime_error::runtime_error;
};

std::vector<uint32_t> RiscvMemory::batch(std::span<const Op> ops)
{
    try {
        return runAll(ops);
    } catch (const TooSlow &) {
        if (std::any_of(ops.begin(), ops.end(), [](const Op &op) { return op.write; }))
            throw;
    }
    struct Restore {
        RiscvMemory &m;
        ~Restore()
        {
            try {
                m.m_swd.pace(m.m_clockHz, 2);
            } catch (const std::exception &) { // what comes next fails as well, and says so
            }
        }
    } restore{*this};
    for (const uint32_t slower : {1, 4}) {
        clearErrors();
        m_swd.pace(m_clockHz / slower, 255);
        try {
            return runAll(ops);
        } catch (const TooSlow &) {
            if (slower > 1) {
                clearErrors();
                throw;
            }
        }
    }
    return {};
}

std::vector<uint32_t> RiscvMemory::runAll(std::span<const Op> ops)
{
    Script script(m_setting, m_dap.packetSize());
    std::optional<uint32_t> next; // where the last write leaves off
    bool bus = false;
    for (const Op &op : ops) {
        if (op.address & 3)
            throw std::invalid_argument("addresses must be 32-bit aligned");
        const bool follows = op.write && next == op.address;
        next.reset();
        if (isModule(op.address)) {
            const uint32_t number = (op.address - kModuleStart) / 4;
            for (uint32_t i = 0; i < op.words && !op.write; i++)
                script.module(number + i);
            if (op.write)
                script.setModule(number, op.value);
            continue;
        }
        bus = true;
        if (!op.write) {
            script.read(op.address, op.words);
            continue;
        }
        script.mode(kWrite);
        if (!follows)
            script.address(op.address);
        script.setModule(SBDATA0, op.value);
        next = op.address + 4;
    }
    // A failed access has no other sign than this.
    if (bus)
        script.module(SBCS);
    auto out = run(script);
    if (bus) {
        const uint32_t status = out.back();
        out.pop_back();
        if (status & kErrors) {
            std::string where;
            if (ops.size() == 1)
                where = (ops[0].write ? "writing memory at " : "reading memory at ") + hex(ops[0].address) + " failed: ";
            const std::string text = (where.empty() ? "a memory access failed: " : where) + busError(status);
            if (status >> 22 & 1)
                throw TooSlow(m_dap.jtag() ? text.substr(0, text.size() - busError(status).size()) + "there was no answer in time, perhaps because the clock of that part of the chip is off" : text);
            throw std::runtime_error(text);
        }
    }
    return out;
}

Bytes RiscvMemory::readBytes(uint32_t addr, uint32_t size)
{
    if (size == 0)
        return {};
    const uint32_t skip = addr & 3;
    const Op op{addr & ~3u, (skip + size + 3) / 4};
    const auto words = batch({&op, 1});
    const auto *p = reinterpret_cast<const uint8_t *>(words.data()) + skip;
    return Bytes(p, p + size);
}

uint32_t RiscvMemory::readUnit(uint32_t addr, uint32_t size)
{
    if (size == 4)
        return read32(addr);
    if (!(m_sizes & size)) // all of the word then
        return read32(addr & ~3u) >> 8 * (addr & 3) & (size == 1 ? 0xFF : 0xFFFF);
    Script script(m_setting, m_dap.packetSize());
    script.mode(1u << 20 | (size == 2 ? 1u << 17 : 0));
    script.address(addr);
    script.data();
    script.module(SBCS);
    const auto raw = run(script);
    if (raw[1] & kErrors) {
        clearErrors();
        throw std::runtime_error("reading memory at " + hex(addr) + " failed: " + busError(raw[1]));
    }
    return raw[0] & (size == 1 ? 0xFF : 0xFFFF);
}

void RiscvMemory::writeUnit(uint32_t addr, uint32_t size, uint32_t value)
{
    if (!(m_sizes & size)) { // the core may change the rest of the word in between, which there is no way around
        const uint32_t shift = 8 * (addr & 3), mask = (size == 1 ? 0xFFu : 0xFFFFu) << shift;
        value = (read32(addr & ~3u) & ~mask) | (value << shift & mask);
        addr &= ~3u;
        size = 4;
    }
    Script script(m_setting, m_dap.packetSize());
    script.mode(size == 4 ? kSize32 : size == 2 ? 1u << 17 : 0);
    script.address(addr);
    script.setModule(SBDATA0, value);
    script.module(SBCS);
    if (const auto raw = run(script); raw[0] & kErrors) {
        clearErrors();
        throw std::runtime_error("writing memory at " + hex(addr) + " failed: " + busError(raw[0]));
    }
}

void RiscvMemory::writeBytes(uint32_t addr, std::span<const uint8_t> data)
{
    const auto edge = [&] {
        const uint32_t n = data.size() >= 2 && !(addr & 1) ? 2 : 1;
        writeUnit(addr, n, uint32_t(data[0] | (n > 1 ? data[1] << 8 : 0)));
        addr += n;
        data = data.subspan(n);
    };
    while (!data.empty() && ((addr & 3) || data.size() < 4))
        edge();
    std::vector<Op> ops;
    for (; data.size() >= 4; addr += 4, data = data.subspan(4))
        ops.push_back({addr, 1, true, get32(data.data())});
    if (!ops.empty())
        batch(ops);
    while (!data.empty())
        edge();
}

void RiscvMemory::write32(uint32_t addr, uint32_t value)
{
    if (isModule(addr)) {
        const Op op{addr, 1, true, value};
        batch({&op, 1});
    } else {
        writeUnit(addr, 4, value);
    }
}

const RiscvMemory::Timer &RiscvMemory::chipTimer() const
{
    static constexpr Timer c6{0x6000A044, 0x6000A004, 16e6}, rp2350{0x400B0028, 0, 1e6};
    return isC6() ? c6 : rp2350;
}

uint32_t RiscvMemory::readTimer()
{
    const Timer &t = chipTimer();
    if (t.latch)
        write32(t.latch, kLatch);
    return read32(t.address);
}

bool RiscvMemory::timerWorks()
{
    if (m_timer != TimerState::Unknown)
        return m_timer == TimerState::Good;
    using Clock = std::chrono::steady_clock;
    struct Mark { Clock::time_point at; double took; uint32_t ticks; };
    const auto mark = [&] { // the quickest of several
        Mark best{{}, 1e9, 0};
        for (int i = 0; i < 5; i++) {
            const auto from = Clock::now();
            const uint32_t ticks = readTimer();
            const auto took = Clock::now() - from;
            if (const double s = std::chrono::duration<double>(took).count(); s < best.took)
                best = {from + took / 2, s, ticks};
        }
        return best;
    };
    try {
        if (std::getenv("BMDEBUG_NO_CYCLE_COUNTER")) { // for testing
            m_timer = TimerState::Bad;
            return false;
        }
        const uint32_t before = readTimer();
        const Mark a = mark();
        if (a.ticks == before) // the program may start it later
            return false;
        pauseFor(std::chrono::milliseconds(40));
        const Mark b = mark();
        const double rate = double(b.ticks - a.ticks) / std::chrono::duration<double>(b.at - a.at).count(), hz = chipTimer().hz;
        m_timer = std::abs(rate / hz - 1) < 0.03 ? TimerState::Good : TimerState::Bad;
        char text[160];
        std::snprintf(text, sizeof text, m_timer == TimerState::Good ? "The times of samples come from a timer of the chip, at %.0f MHz" :
                      "A timer of the chip runs at %.3f MHz, which is not as expected. The times of samples come from this computer's clock instead", (m_timer == TimerState::Good ? hz : rate) / 1e6);
        log(text);
    } catch (const std::exception &) { // the program may have switched it off altogether
        clearErrors();
        m_timer = TimerState::Bad;
    }
    return m_timer == TimerState::Good;
}

void RiscvMemory::repeat(std::span<const uint32_t> addrs, const std::function<bool(std::span<const uint32_t>)> &onSamples, bool prompt, Errands *errands)
{
    // Reads that follow on from each other are much quicker, but that reads one word too many. So only in RAM, short of its end.
    struct Run { uint32_t address; size_t words; };
    std::vector<Run> runs;
    for (const uint32_t a : addrs) {
        if (a & 3)
            throw std::invalid_argument("addresses must be 32-bit aligned");
        if (!runs.empty() && a == runs.back().address + 4 * runs.back().words)
            runs.back().words++;
        else
            runs.push_back({a, 1});
    }
    const uint32_t ramStart = isC6() ? kC6RamStart : kRamStart, ramEnd = isC6() ? kC6RamEnd : kRamEnd;
    const bool safe = std::all_of(runs.begin(), runs.end(), [&](const Run &r) { return r.address >= ramStart && r.address + 4 * r.words < ramEnd; });
    const uint32_t mode = safe && runs.size() == 1 && runs[0].words == 1 ? kAgain : safe && runs.size() < addrs.size() ? kRun : kOnAddress;
    std::vector<Op> ops;
    for (const Run &r : runs)
        ops.push_back({r.address, uint32_t(r.words)});
    batch(ops); // throws at once if there is nothing

    const bool timed = timerWorks();
    const size_t size = m_dap.packetSize();
    const auto settle = [&](Script &s) {
        s.mode(mode);
        if (mode == kAgain)
            s.address(addrs[0]);
    };
    Script start(m_setting, size);
    settle(start);
    if (mode == kAgain)
        start.data();
    run(start);
    const Setting settled{mode == kAgain ? std::optional<uint32_t>(4 * SBDATA0) : std::nullopt, mode};
    const auto sample = [&](Script &s) {
        if (mode == kAgain) {
            s.data();
            return;
        }
        for (const Run &r : runs) {
            if (mode == kRun) {
                s.address(r.address);
                for (size_t i = 0; i < r.words; i++)
                    s.data();
            } else {
                for (size_t i = 0; i < r.words; i++) {
                    s.address(r.address + uint32_t(4 * i));
                    s.data();
                }
            }
        }
    };
    // One round is as many samples as fit into a packet, or one that takes several. It starts with a look at the timer, in the mode
    // that the samples need: at most, that reads the timer or its neighbour once more.
    Script round(settled, size);
    size_t samples = 0;
    const size_t together = timed && mode == kAgain && size < 256 && !prompt ? 3 : 1; // packets, as the timer takes a third of a small one
    std::vector<double> places; // of the samples in a round, as parts of it. The timer's is 0
    if (timed) {
        const Timer &t = chipTimer();
        if (t.latch) {
            round.address(mode == kRun ? t.latch - 4 : t.latch); // that reads, and then goes on to the next address
            round.setModule(SBDATA0, kLatch);
        }
        round.address(t.address);
        round.data();
        if (mode == kAgain)
            round.address(addrs[0]);
    }
    for (const size_t most = prompt ? std::max<size_t>(1, 60 / (4 * addrs.size())) : 1000; samples < most; samples++) {
        Script more = round;
        sample(more);
        if (samples && more.packets.size() > together)
            break;
        places.push_back(double(round.length + more.length) / 2);
        round = std::move(more);
    }
    for (double &p : places)
        p /= double(round.length);
    // Now and then a look whether all of that worked.
    const auto other = [&](std::span<const uint32_t> words) {
        Script s({}, size);
        for (const uint32_t a : words)
            isModule(a) ? s.module((a - kModuleStart) / 4) : s.read(a);
        s.module(SBCS);
        if (words.empty())
            s.module(DMSTATUS);
        settle(s);
        if (mode == kAgain)
            s.module(SBDATA0);
        return s;
    };
    const Script look = other({});
    const size_t limit = [&] { // in transfers, as Errands counts them: two for a word, and one if it follows on
        const size_t around = look.packets.back().size() + 10;
        return 2 * (size - 1 > around ? std::clamp<size_t>((size - 1 - around) / 16, 1, 12) : 1); // large packets would hold up the samples for long
    }();

    enum class Kind { Sample, Look, Errand };
    struct Sent {
        Kind kind;
        Bytes request;
        size_t words; // in the response
        size_t asked; // of those, the ones that the errand wanted. For samples, which packet of the round
        bool last = true;    // of several packets
    };
    constexpr int kEvery = 2, kLookEvery = 100; // rounds
    std::deque<Sent> sent;
    std::deque<Sent> queue; // packets of an errand that are to go next
    int since = 0, looked = 0;
    double usual = 0; // ticks that a round takes if nothing comes in between. Errands wait until that is known
    int still = 0;    // rounds in which the timer did not go on
    size_t part = 0;
    const auto next = [&](Bytes &request) {
        if (queue.empty() && part == 0) {
            const auto add = [&](const Script &s, Kind kind, size_t asked) {
                for (size_t i = 0; i < s.packets.size(); i++)
                    queue.push_back({kind, s.packets[i], s.expected[i], asked, i + 1 == s.packets.size()});
            };
            if (++looked >= kLookEvery) {
                looked = 0;
                add(look, Kind::Look, 0);
            } else if (errands && (!timed || usual > 0 || still > 0) && since++ * int(together) >= kEvery) {
                if (const auto words = errands->next(limit); !words.empty()) {
                    since = 0;
                    add(other(words), Kind::Errand, words.size());
                }
            }
        }
        if (!queue.empty()) {
            request = queue.front().request;
            sent.push_back(std::move(queue.front()));
            queue.pop_front();
            return true;
        }
        request = round.packets[part];
        sent.push_back({Kind::Sample, {}, round.expected[part], part, part + 1 == round.packets.size()});
        part = (part + 1) % round.packets.size();
        return true;
    };
    bool failed = false, stopped = false;
    std::string problem;
    std::vector<uint32_t> raw, got;
    // With the timer, the samples of a round wait for what it says at the start of the next one.
    std::vector<uint32_t> held;
    uint64_t heldFrom = 0;
    auto arrived = std::chrono::steady_clock::now();
    const auto pass = [&](std::optional<double> ticks) {
        if (held.empty())
            return true;
        // If it took much longer, there was a pause, most likely between the two.
        const bool smooth = ticks && (usual == 0 || *ticks < 1.5 * usual);
        if (smooth)
            usual = usual == 0 || *ticks < usual / 1.5 ? *ticks : usual + (*ticks - usual) / 16;
        else if (ticks)
            usual *= 1.01; // or it is always that slow now
        const double length = smooth ? *ticks : usual;
        m_times.clear();
        if (length > 0)
            for (const double p : places)
                m_times.push_back((double(heldFrom) + p * length) / chipTimer().hz);
        const bool on = length <= 0 || onSamples(held);
        m_times.clear();
        held.clear();
        return on;
    };
    const auto take = [&]() { // the samples in `raw`
        if (!timed)
            return onSamples(raw);
        const auto now = std::chrono::steady_clock::now();
        const uint32_t passed = raw[0] - std::exchange(m_lastTicks, raw[0]);
        const bool first = heldFrom == 0;
        m_ticks += passed;
        // After a reset it starts over, which would look like a long time.
        if (!first && passed / chipTimer().hz > std::chrono::duration<double>(now - arrived).count() + 0.05) {
            m_timer = TimerState::Unknown;
            return false;
        }
        arrived = now;
        if (!first && passed == 0) { // halted, most likely
            held.clear();
            still++;
            return true;
        }
        still = 0;
        const bool on = pass(double(passed));
        held.assign(raw.begin() + 1, raw.end());
        heldFrom = m_ticks;
        return on;
    };
    m_setting = {};
    m_dap.stream(round.packets[0], prompt ? 2 : m_dap.packetCount(), [&](std::span<const uint8_t> response) {
        const Sent s = std::move(sent.front());
        sent.pop_front();
        if (failed || stopped)
            return false;
        checkTransfer(s.kind == Kind::Sample ? round.packets[s.asked] : s.request, response, s.words);
        auto &to = s.kind == Kind::Sample ? raw : got;
        for (size_t i = 0; i < s.words; i++)
            to.push_back(get32(&response[3 + 4 * i]));
        if (!s.last)
            return true;
        if (s.kind == Kind::Sample) {
            stopped = !take();
            raw.clear();
            return !stopped;
        }
        const uint32_t status = got.at(s.asked);
        if (status & kErrors) {
            failed = true;
            problem = s.kind == Kind::Look ? busError(status) : std::string();
            return false;
        }
        if (!pass({}))
            stopped = true;
        if (s.kind == Kind::Look && (got.at(1) & (kHalted | kWasReset)))
            stopped = true;
        else if (s.kind == Kind::Look && still > 10) { // the program has stopped it
            m_timer = ++m_stops < 3 ? TimerState::Unknown : TimerState::Bad;
            stopped = true;
        }
        if (s.kind == Kind::Look && (got.at(1) & kWasReset))
            m_timer = TimerState::Unknown;
        if (s.kind == Kind::Errand)
            errands->done({got.data(), s.asked});
        got.clear();
        return !stopped;
    }, next);
    if (failed)
        clearErrors(); // throws if it is the connection that failed
    if (errands)
        failed && problem.empty() ? errands->failed() : errands->dropped(); // if any were left
    if (!problem.empty())
        throw std::runtime_error("reading the variables failed: " + problem);
}

} // namespace probe
