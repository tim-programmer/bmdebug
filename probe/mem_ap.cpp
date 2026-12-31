#include "probe/mem_ap.h"
#include "probe/log.h"
#include "probe/pause.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <deque>
#include <optional>
#include <stdexcept>
#include <string>

namespace probe {
namespace {

// DAP_Transfer request bits: 0 = AP, 1 = read, 2-3 = register address bits A2-A3.
constexpr uint8_t kAp = 1, kRead = 2;
constexpr uint8_t DP_ABORT = 0x0, DP_DPIDR = 0x0, DP_CTRL_STAT = 0x4, DP_SELECT = 0x8;
constexpr uint8_t AP_CSW = kAp | 0x0, AP_TAR = kAp | 0x4, AP_DRW = kAp | 0xC, AP_IDR = kAp | 0xC;
constexpr uint8_t kTransfer = 0x05;
constexpr uint32_t kNonSecure = 1u << 30; // in CSW

// Line reset, JTAG-to-SWD select, line reset, idle.
constexpr uint8_t kToSwd[] = {0x12, 136, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x9E, 0xE7,
                              0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};

void put32(Bytes &b, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        b.push_back(uint8_t(v >> (8 * i)));
}

uint32_t get32(const uint8_t *p)
{
    return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

std::string hex(uint32_t v)
{
    char text[12];
    std::snprintf(text, sizeof text, "0x%08x", v);
    return text;
}

// What transfer number `n` of a request does, counted from 0.
std::string describe(std::span<const uint8_t> request, size_t n)
{
    std::optional<uint32_t> tar;
    size_t at = 3;
    for (size_t i = 0; at < request.size(); i++) {
        const uint8_t r = request[at++];
        const bool read = r & kRead;
        uint32_t value = 0;
        if (!read && at + 4 <= request.size()) {
            value = get32(&request[at]);
            at += 4;
        }
        const uint8_t reg = r & 0xD;
        if (i == n) {
            if (reg == AP_DRW && tar)
                return (read ? "reading memory at " : "writing memory at ") + hex(*tar);
            if (reg == AP_TAR && !read)
                return "accessing memory at " + hex(value);
            static const char *const names[] = {"DP ID", "AP CSW", "DP CTRL/STAT", "AP TAR", "DP SELECT", "AP BD", "DP RDBUFF", "AP DRW/IDR"};
            return (read ? "reading " : "writing ") + std::string(r == DP_ABORT ? "DP ABORT" : names[(r >> 2 & 3) << 1 | (r & kAp)]);
        }
        if (reg == AP_TAR && !read)
            tar = value;
        else if (reg == AP_DRW && tar)
            *tar += 4;
    }
    return "an SWD transfer";
}

bool isMemory(uint32_t id) { return (id >> 13 & 0xF) == 8; }

void checkTransfer(std::span<const uint8_t> request, std::span<const uint8_t> r, size_t words)
{
    const size_t transfers = request[2];
    if (r.size() < 3 || r[0] != kTransfer)
        throw std::runtime_error("malformed DAP_Transfer response");
    if (r[2] != 1) {
        const uint8_t ack = r[2] & 7;
        const bool wait = !(r[2] & 8) && ack == 2;
        const std::string text = describe(request, r[1]) + " failed: " +
                                 (r[2] & 8 ? "SWD protocol error" : wait ? "the chip only answers WAIT" : ack == 4 ? "the chip answered FAULT" : "no answer from the target");
        if (wait)
            throw BusStuck(text);
        throw std::runtime_error(text);
    }
    if (r[1] != transfers || r.size() < 3 + 4 * words)
        throw std::runtime_error("short DAP_Transfer response");
}

} // namespace

MemAp::MemAp(DapLink &dap, uint32_t clockHz, unsigned core) : m_dap(dap), m_clockHz(clockHz), m_core(core)
{
    reconnect();
}

void MemAp::reconnect()
{
    const uint8_t connect[] = {0x02, 1}; // SWD
    if (m_dap.command(connect)[1] != 1)
        throw std::runtime_error("probe could not switch to SWD");
    m_dap.setClock(m_clockHz);
    // Idle cycles change throughput by a few percent, and the best count depends on the clock.
    // 2 is what pyOCD uses, and on the MCU-Link was the fastest tried at 8 MHz.
    const uint8_t config[] = {0x04, 2, 100, 0, 0, 0}; // 2 idle cycles, 100 WAIT retries
    m_dap.commandOk(config);
    const uint8_t swd[] = {0x13, 0}; // 1-cycle turnaround
    m_dap.commandOk(swd);

    try {
        if (m_target) {
            wake(*m_target);
        } else {
            m_dap.commandOk(kToSwd);
        }
        m_dpIdr = readReg(DP_DPIDR);
    } catch (const std::exception &e) {
        // One that has answered before does not need another way.
        if (m_dpIdr || !findShared())
            throw std::runtime_error(std::string("the chip does not answer the probe. Check its power, the wires and the SWD clock (") + e.what() + ")");
    }
    // An RP2040 that is awake answers without being called, but with all of its debug ports at once.
    if (!m_target && !m_known && (m_dpIdr >> 12 & 0xF) == 2 && !callRp2040()) {
        m_dap.commandOk(kToSwd);
        m_dpIdr = readReg(DP_DPIDR);
    }
    m_v6 = (m_dpIdr >> 12 & 0xF) >= 3;
    if (m_v6 && !m_known) {
        constexpr uint32_t kRp2350 = 0x00040927;
        writeReg(DP_ABORT, 0x1E);
        writeReg(DP_SELECT, 2);
        m_rp2350 = (readReg(DP_CTRL_STAT) & 0x0FFFFFFF) == kRp2350; // TARGETID, in this bank
        writeReg(DP_SELECT, 0);
    }
    try {
        openPort();
    } catch (const BusStuck &e) {
        const std::string text = e.what() + condition();
        if (!m_rp2350)
            throw BusStuck(text);
        logProblem("The chip's bus is stuck, so it gets a complete reset: " + text);
        restartChip();
        write32(0xE000ED0C, 0x05FA0004); // AIRCR: now from the start, without waiting for a debugger
        pauseFor(std::chrono::milliseconds(50));
        openPort();
    } catch (const CoreOff &) {
        throw;
    } catch (const std::exception &e) {
        throw std::runtime_error(e.what() + condition());
    }
}

void MemAp::wake(uint32_t target)
{
    // The alert, the code for SWD, line reset, idle: see "dormant state" in ADIv5.2.
    const uint8_t sequence[] = {0x12, 216, 0xFF, 0x92, 0xF3, 0x09, 0x62, 0x95, 0x2D, 0x85, 0x86, 0xE9, 0xAF, 0xDD, 0xE3, 0xA2, 0x0E, 0xBC, 0x19,
                                0xA0, 0xF1, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    m_dap.commandOk(sequence);
    if (!target)
        return;
    // A write to TARGETSEL, bit by bit, as nothing answers it: request, 5 cycles for the answer, data and parity.
    Bytes pick{0x1D, 3, 8, 0x99, 0x80 | 5, 33};
    put32(pick, target);
    pick.push_back(uint8_t(std::popcount(target) & 1));
    m_dap.commandOk(pick);
}

// It has a debug port for each core and one for rescue, where a request for power holds the whole chip in reset.
// After a line reset all three listen, so one has to be picked before anything is written to them.
bool MemAp::callRp2040()
{
    constexpr uint32_t kRp2040 = 0x01002927;
    constexpr unsigned kCores = 2;
    const uint32_t target = kRp2040 | (m_core < kCores ? m_core : 0) << 28;
    try {
        wake(target);
        const uint32_t id = readReg(DP_DPIDR);
        // Another chip may not know about names, and answer anyway.
        writeReg(DP_ABORT, 0x1E);
        writeReg(DP_SELECT, 2);
        const uint32_t its = readReg(DP_CTRL_STAT); // TARGETID, in this bank
        writeReg(DP_SELECT, 0);
        if (its != kRp2040)
            return false;
        m_dpIdr = id;
    } catch (const std::exception &) {
        return false;
    }
    if (m_core >= kCores)
        throw std::runtime_error("there is no core " + std::to_string(m_core) + ": the RP2040 has 0 and 1");
    m_target = target;
    log("An RP2040. Core " + std::to_string(m_core) + " has a debug port of its own");
    return true;
}

// On an RP2040, a reset of core 0 does not reach core 1. A program that starts core 1 would wait forever, as that does not
// listen until it is back in the boot ROM. Switching it off and on gets it there, as the Pico SDK does it, too.
void MemAp::stopOthers()
{
    constexpr uint32_t kOff = 0x40010004, kSet = 0x2000, kClear = 0x3000, kCore1 = 1u << 16; // PSM: FRCE_OFF
    if (!m_target.value_or(0) || m_core)
        return;
    write32(kOff + kSet, kCore1);
    for (int i = 0; !(read32(kOff) & kCore1); i++)
        if (i == 100)
            throw std::runtime_error("core 1 could not be reset");
    write32(kOff + kClear, kCore1);
}

// On an RP2350 it is not only core 1 that goes on after a reset of core 0, but also DMA, USB and the watchdog. Then the program
// can fail as it starts, or the chip's bus gets stuck. The port meant for rescue resets all of it.
bool MemAp::restartChip()
{
    constexpr uint32_t kRescuePort = 0x80000, kRestart = 1u << 31, kChipReset = 0x4010002C, kPassword = 0x5AFEu << 16, kRescued = 1u << 4;
    if (!m_rp2350)
        return false;
    for (const uint32_t what : {0x1Fu, 0x1Eu}) // give up on whatever is under way, then clear the errors
        try {
            writeReg(DP_ABORT, what);
        } catch (const std::exception &) {
        }
    writeReg(DP_SELECT, kRescuePort);
    writeReg(AP_CSW, kRestart); // register 0, here the control
    pauseFor(std::chrono::milliseconds(2));
    writeReg(AP_CSW, 0);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (;;)
        try {
            pauseFor(std::chrono::milliseconds(5));
            openPort();
            break;
        } catch (const std::exception &) {
            if (std::chrono::steady_clock::now() > end)
                throw;
        }
    write32(kChipReset, kPassword | kRescued); // or the boot ROM would wait there instead of starting the program
    return true;
}

// The chip may sleep until it is woken.
bool MemAp::findShared()
{
    if (callRp2040())
        return true;
    try {
        wake(0);
        m_dpIdr = readReg(DP_DPIDR);
        m_target = 0;
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

std::string MemAp::condition()
{
    std::string text = ". Debug port ID " + hex(m_dpIdr);
    try {
        const uint32_t s = readReg(DP_CTRL_STAT);
        text += ", status " + hex(s);
        for (const auto &[bit, name] : {std::pair(5, "access error"), {7, "write error"}, {1, "overrun"}})
            if (s >> bit & 1)
                text += std::string(", ") + name;
        if (!(s >> 29 & 1))
            text += ", debug power is off";
        if (!(s >> 31 & 1))
            text += ", system power is off";
    } catch (const std::exception &) {
        text += ", status unreadable";
    }
    try {
        // NXP's Kinetis tell more on a port of their own, also while the memory cannot be reached.
        constexpr uint32_t kMdmAp = 1u << 24, kMdmApId = 0x001C0000;
        if (!m_v6) {
            writeReg(DP_ABORT, 0x1E);
            writeReg(DP_SELECT, kMdmAp | 0xF0);
            if ((readReg(AP_IDR) & ~0xFFu) == kMdmApId) {
                writeReg(DP_SELECT, kMdmAp);
                const uint32_t chip = readReg(AP_CSW); // register 0, here the status
                text += ", MDM-AP status " + hex(chip);
                for (const auto &[bit, name] : {std::pair(2, "secured"), {8, "very low power mode"}, {16, "core halted"}, {17, "deep sleep"}, {18, "sleeping"}})
                    if (chip >> bit & 1)
                        text += std::string(", ") + name;
            }
            writeReg(DP_SELECT, m_port.main);
        }
    } catch (const std::exception &) { // there is no such port
    }
    return text;
}

void MemAp::openPort()
{
    writeReg(DP_ABORT, 0x1E); // clear sticky errors
    writeReg(DP_SELECT, 0);
    writeReg(DP_CTRL_STAT, 0x50000000); // request debug and system power
    for (int i = 0; (readReg(DP_CTRL_STAT) & 0xA0000000) != 0xA0000000; i++) {
        if (i == 100)
            throw std::runtime_error("debug port did not power up");
        pauseFor(std::chrono::milliseconds(1));
    }

    if (!m_known) {
        m_port = findPort();
        m_known = true;
    }
    writeReg(DP_SELECT, m_port.id);
    m_apIdr = readReg(AP_IDR);
    if (!isMemory(m_apIdr))
        throw std::runtime_error(m_port.name + " is not a memory port (ID " + hex(m_apIdr) + ")");
    writeReg(DP_SELECT, m_port.main);
    writeReg(AP_CSW, m_port.csw);
}

// Whether there is a Cortex-M behind it. Finds out how to access it, too.
bool MemAp::hasCore(Port &port)
{
    // A core without secure access, such as the second one of NXP's MCX N, refuses secure accesses.
    for (const uint32_t csw : {kCsw, kCsw | kNonSecure}) {
        try {
            writeReg(DP_SELECT, port.main);
            writeReg(AP_CSW, csw);
            writeReg(AP_TAR, 0xE000ED00); // CPUID
            const uint32_t id = readReg(AP_DRW);
            port.csw = csw;
            return (id >> 24 == 0x41 || id >> 24 == 0x63) && (id >> 4 & 0xC00) == 0xC00;
        } catch (const BusStuck &) {
            throw;
        } catch (const std::exception &) {
            clearErrors();
        }
    }
    return false;
}

// The port to reach the memory through. Most chips have the core on port 0, but not all.
MemAp::Port MemAp::findPort()
{
    std::string seen;
    const std::string which = m_core ? "Core " + std::to_string(m_core) : "The core";
    std::optional<Port> any; // that is for memory
    unsigned cores = 0;
    const unsigned wanted = m_target.value_or(0) ? 0 : m_core; // each port has one core then
    std::optional<Port> off; // where the core should be, but does not answer
    const auto look = [&](Port &port, bool sure) -> bool {
        uint32_t id = 0;
        try {
            writeReg(DP_SELECT, port.id);
            id = readReg(AP_IDR);
        } catch (const BusStuck &) {
            throw;
        } catch (const std::exception &e) {
            seen += (seen.empty() ? "" : "; ") + port.name + ": " + e.what();
            clearErrors();
            return false;
        }
        if (!id)
            return false;
        seen += (seen.empty() ? "" : "; ") + port.name + ": ID " + hex(id);
        if (!isMemory(id))
            return false;
        // The bus for peripherals (APB) rarely leads to all of the memory.
        const uint32_t type = id & 0xF;
        const bool ahb = type == 1 || type == 5 || type == 8;
        if ((sure && type != 2 && type != 6) || hasCore(port))
            return cores++ == wanted;
        if (cores > 0 && ahb && cores++ == wanted && !off)
            off = port;
        if (!any)
            any = port;
        return false;
    };
    if (!m_v6) {
        for (uint32_t n = 0; n < 16; n++) {
            const uint32_t ap = n;
            Port port{ap << 24, ap << 24 | 0xF0, "access port " + std::to_string(ap)};
            // While the chip starts, the core behind port 0 may not answer yet, but it is there.
            if (look(port, n == 0)) {
                if (n > 0)
                    log(which + " is on " + port.name + ". Found " + seen);
                return port;
            }
        }
    } else {
        writeReg(DP_SELECT, 2);
        const uint32_t base = readReg(DP_DPIDR); // BASEPTR0, in this bank
        writeReg(DP_SELECT, 0);
        std::vector<uint32_t> ports;
        if (base & 1)
            listPorts(base & ~0xFFFu, 0, ports);
        for (const uint32_t at : ports)
            if (Port port{at | 0xD00, at | 0xDF0, "access port at " + hex(at)}; look(port, false)) {
                log("ADIv6 debug port. " + which + " is on the " + port.name + ". Found " + seen);
                return port;
            }
        if (ports.empty())
            seen = "no access ports in the ROM table at " + hex(base);
    }
    if (off)
        throw CoreOff("core " + std::to_string(m_core) + " is not running, as its " + off->name + " does not answer. The program of another core has to start it");
    if (m_core > 0 && cores > 0)
        throw std::runtime_error("there is no core " + std::to_string(m_core) + ": " + (cores == 1 ? "only core 0 was" : "only cores 0 to " + std::to_string(cores - 1) + " were") + " found (" + seen + ")");
    if (any)
        return *any;
    throw std::runtime_error("cannot reach the chip's memory, as no access port leads there (" + (seen.empty() ? "there are none" : seen) + ")");
}

// Follows the ROM table of an ADIv6 debug port, which names where its access ports are.
void MemAp::listPorts(uint32_t base, int depth, std::vector<uint32_t> &ports)
{
    const auto read = [&](uint32_t address) {
        writeReg(DP_SELECT, address & ~0xFu);
        return readReg(uint8_t(kAp | (address & 0xC)));
    };
    try {
        const uint32_t architecture = read(base + 0xFBC) & 0xFFFF, kind = read(base + 0xFF4) >> 4 & 0xF;
        if (architecture == 0x0A17) {
            ports.push_back(base);
            return;
        }
        if (depth >= 4 || (architecture != 0x0AF7 && kind != 1))
            return;
        for (uint32_t i = 0; i < 0xF00 / 4 && ports.size() < 64; i++) {
            const uint32_t entry = read(base + 4 * i);
            if (!entry)
                return;
            if ((entry & 3) == 3 && (entry & ~0xFFFu))
                listPorts(base + (entry & ~0xFFFu), depth + 1, ports);
        }
    } catch (const BusStuck &) {
        throw;
    } catch (const std::exception &) { // this part may be switched off
        clearErrors();
    }
}

void MemAp::clearErrors() { writeReg(DP_ABORT, 0x1E); }

bool MemAp::openMailbox()
{
    constexpr uint32_t kMailbox = 2, kMailboxIdr = 0x002A0000, kEnabled = 1u << 6;
    constexpr uint8_t kRequest = kAp | 0x4, kReturn = kAp | 0x8;
    // While the chip starts, the ports can answer WAIT or FAULT. That only means: not yet.
    const auto within = [this](int ms, auto done) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        for (;;) {
            pauseFor(std::chrono::milliseconds(10));
            try {
                if (done())
                    return true;
                if (std::chrono::steady_clock::now() > end)
                    return false;
            } catch (const std::exception &) {
                if (std::chrono::steady_clock::now() > end)
                    throw;
                try {
                    clearErrors();
                } catch (const std::exception &) { }
            }
        }
    };
    if (m_v6 || m_core > 0) // the others are out of reach for more reasons than that
        return false;
    try {
        clearErrors();
        writeReg(DP_SELECT, m_port.main);
        if (readReg(AP_CSW) & kEnabled)
            return false;
        writeReg(DP_SELECT, kMailbox << 24 | 0xF0);
        if (readReg(AP_IDR) != kMailboxIdr)
            throw std::runtime_error("no mailbox");
        // As in EnableDebugMailbox of the chip's CMSIS pack.
        writeReg(DP_SELECT, kMailbox << 24);
        writeReg(AP_CSW, 0x21); // start over, and reset the chip
        const bool ready = within(1500, [&] { return !(readReg(AP_CSW) & 0x21); });
        if (ready) {
            writeReg(kRequest, 7); // start a debug session
            within(500, [&] { return readReg(kReturn), true; });
        }
        writeReg(DP_SELECT, m_port.main);
        const bool open = ready && within(200, [&] { return readReg(AP_CSW) & kEnabled; });
        reconnect();
        return open;
    } catch (const std::exception &) {
        reconnect(); // back to the memory port
        return false;
    }
}

void MemAp::needMemory(uint32_t address) const
{
    if (m_held && address < 0xE0000000)
        throw std::runtime_error("memory is out of reach while the core is held in reset");
}

Bytes MemAp::readBytes(uint32_t addr, uint32_t size)
{
    if (size == 0)
        return {};
    const uint32_t skip = addr & 3;
    const Op op{addr & ~3u, (skip + size + 3) / 4};
    const auto words = batch({&op, 1});
    const auto *p = reinterpret_cast<const uint8_t *>(words.data()) + skip;
    return Bytes(p, p + size);
}

uint32_t MemAp::readUnit(uint32_t addr, uint32_t size)
{
    needMemory(addr);
    if (size == 4)
        return read32(addr);
    writeReg(AP_CSW, (m_port.csw & ~7u) | (size - 1));
    uint32_t word = 0;
    try {
        writeReg(AP_TAR, addr);
        word = readReg(AP_DRW);
    } catch (...) {
        clearErrors();
        writeReg(AP_CSW, m_port.csw);
        throw;
    }
    writeReg(AP_CSW, m_port.csw);
    return word >> (8 * (addr & 3)) & (size == 1 ? 0xFF : 0xFFFF);
}

void MemAp::writeBytes(uint32_t addr, std::span<const uint8_t> data)
{
    needMemory(addr);
    // One or two bytes, which travel on the lanes that their address selects.
    const auto single = [&](uint32_t n) {
        writeReg(AP_CSW, (m_port.csw & ~7u) | (n - 1));
        try {
            Bytes request{kTransfer, 0, 3, AP_TAR};
            put32(request, addr);
            request.push_back(AP_DRW);
            put32(request, uint32_t(data[0] | (n > 1 ? data[1] << 8 : 0)) << (8 * (addr & 3)));
            request.push_back(DP_CTRL_STAT | kRead);
            checkTransfer(request, m_dap.command(request), 1);
        } catch (...) {
            clearErrors();
            writeReg(AP_CSW, m_port.csw);
            throw;
        }
        writeReg(AP_CSW, m_port.csw);
        addr += n;
        data = data.subspan(n);
    };
    const auto edge = [&] { single(data.size() >= 2 && !(addr & 1) ? 2 : 1); };
    while (!data.empty() && ((addr & 3) || data.size() < 4))
        edge();
    std::vector<Op> ops;
    for (; data.size() >= 4; addr += 4, data = data.subspan(4))
        ops.push_back({addr, 1, true, get32(data.data())});
    if (!ops.empty()) {
        batch(ops);
        readReg(DP_CTRL_STAT); // surfaces a fault in the last write
    }
    while (!data.empty())
        edge();
}

MemAp::~MemAp()
{
    try {
        const uint8_t disconnect[] = {0x03};
        m_dap.commandOk(disconnect);
    } catch (...) { // nothing useful to do while tearing down
    }
}

uint32_t MemAp::readReg(uint8_t reg)
{
    const uint8_t r[] = {kTransfer, 0, 1, uint8_t(reg | kRead)};
    const Bytes reply = m_dap.command(r);
    checkTransfer(r, reply, 1);
    return get32(&reply[3]);
}

void MemAp::writeReg(uint8_t reg, uint32_t value)
{
    Bytes r{kTransfer, 0, 1, reg};
    put32(r, value);
    checkTransfer(r, m_dap.command(r), 0);
}

uint32_t MemAp::read32(uint32_t addr)
{
    needMemory(addr);
    std::vector<uint32_t> out;
    const ReadPlan p = plan({&addr, 1}, 1, false);
    decode(p, m_dap.command(p.request), out);
    return out[0];
}

void MemAp::write32(uint32_t addr, uint32_t value)
{
    needMemory(addr);
    Bytes r{kTransfer, 0, 3, AP_TAR};
    put32(r, addr);
    r.push_back(AP_DRW);
    put32(r, value);
    r.push_back(DP_CTRL_STAT | kRead); // writes are posted: this read surfaces a fault
    checkTransfer(r, m_dap.command(r), 1);
}

std::vector<uint32_t> MemAp::batch(std::span<const Op> ops)
{
    for (const Op &op : ops)
        needMemory(op.address);
    const size_t limit = m_dap.packetSize() - 1;
    std::vector<Bytes> packets;
    std::vector<size_t> expected; // words in each response
    // Makes room for `transfers` more, in a new packet if need be.
    const auto reserve = [&](size_t bytes, size_t words, size_t transfers) {
        if (packets.empty() || packets.back().size() + bytes > limit ||
            3 + 4 * (expected.back() + words) > limit || packets.back()[2] + transfers > 255) {
            packets.push_back({kTransfer, 0, 0});
            expected.push_back(0);
        }
    };
    const auto setAddress = [&](uint32_t address) {
        packets.back().push_back(AP_TAR);
        put32(packets.back(), address);
        packets.back()[2]++;
    };
    for (const Op &op : ops) {
        if (op.address & 3)
            throw std::invalid_argument("addresses must be 32-bit aligned");
        if (op.write) {
            reserve(10, 0, 2);
            setAddress(op.address);
            packets.back().push_back(AP_DRW);
            put32(packets.back(), op.value);
            packets.back()[2]++;
            continue;
        }
        uint32_t address = op.address;
        for (uint32_t left = op.words; left > 0;) {
            reserve(6, 1, 2);
            setAddress(address);
            // As many as fit here, but no further than the next 1 KB boundary, where
            // TAR auto-increment may wrap.
            const size_t n = std::min({size_t(left), size_t(0x400 - (address & 0x3FF)) / 4,
                                       limit - packets.back().size(), (limit - 3) / 4 - expected.back(),
                                       size_t(255) - packets.back()[2]});
            packets.back().insert(packets.back().end(), n, AP_DRW | kRead);
            packets.back()[2] = uint8_t(packets.back()[2] + n);
            expected.back() += n;
            address += uint32_t(4 * n);
            left -= uint32_t(n);
        }
    }

    const std::vector<Bytes> replies = m_dap.commands(packets);
    std::vector<uint32_t> out;
    for (size_t i = 0; i < replies.size(); i++) {
        checkTransfer(packets[i], replies[i], expected[i]);
        for (size_t w = 0; w < expected[i]; w++)
            out.push_back(get32(&replies[i][3 + 4 * w]));
    }
    return out;
}

void MemAp::repeat(std::span<const uint32_t> addrs,
                   const std::function<bool(std::span<const uint32_t>)> &onSamples, bool prompt, Errands *errands)
{
    constexpr int kEvery = 2; // packets per errand, at least
    const size_t transfers = 2 * addrs.size(); // at most, per sample
    const ReadPlan p = plan(addrs, prompt ? std::max<size_t>(1, 60 / transfers) : 0, true);
    const size_t limit = std::min(std::max<size_t>(4, 4 * addrs.size()), (m_dap.packetSize() - 4) / 5);
    std::vector<uint32_t> raw;
    std::deque<std::optional<ReadPlan>> sent; // for each packet on its way, the errand if it is one
    int since = 0;
    bool failed = false;
    std::function<bool(Bytes &)> replace;
    if (errands)
        replace = [&](Bytes &request) {
            sent.emplace_back();
            if (++since < kEvery)
                return false;
            const auto words = errands->next(limit, std::max(limit, (m_dap.packetSize() - 4) / 5));
            if (words.empty())
                return false;
            sent.back() = plan(words, 1, true);
            request = sent.back()->request;
            since = 0;
            return true;
        };
    m_dap.stream(p.request, prompt ? 2 : m_dap.packetCount(), [&](std::span<const uint8_t> response) {
        raw.clear();
        std::optional<ReadPlan> errand;
        if (!sent.empty()) {
            errand = std::move(sent.front());
            sent.pop_front();
        }
        if (failed) // so do all that follow, until the error is cleared
            return false;
        if (errand) {
            try {
                decode(*errand, response, raw);
            } catch (const std::exception &) {
                failed = true;
                return false;
            }
            errands->done(raw);
            return true;
        }
        decode(p, response, raw);
        return onSamples(raw);
    }, replace);
    if (failed) {
        clearErrors(); // throws if it is the connection that failed
        errands->failed();
    } else if (errands) {
        errands->dropped(); // if any were left
    }
}

MemAp::ReadPlan MemAp::plan(std::span<const uint32_t> addrs, size_t maxSamples, bool merge) const
{
    Bytes one;
    size_t transfers = 0;
    for (size_t i = 0; i < addrs.size(); i++) {
        if (addrs[i] & 3)
            throw std::invalid_argument("addresses must be 32-bit aligned");
        // TAR auto-increment is only guaranteed within a 1 KB block.
        if (!merge || i == 0 || addrs[i] != addrs[i - 1] + 4 || (addrs[i] & 0x3FF) == 0) {
            one.push_back(AP_TAR);
            put32(one, addrs[i]);
            transfers++;
        }
        one.push_back(AP_DRW | kRead);
        transfers++;
    }
    // Stay below a full packet, so a transfer never needs a zero-length packet to end it.
    const size_t room = m_dap.packetSize() - 1 - 3;
    size_t fit = std::min({room / one.size(), room / (4 * addrs.size()), 255 / transfers});
    if (maxSamples)
        fit = std::min(fit, maxSamples);
    if (fit == 0)
        throw std::invalid_argument("too many variables for one probe packet");

    ReadPlan p{{kTransfer, 0, uint8_t(fit * transfers)}, addrs.size(), fit};
    for (size_t i = 0; i < fit; i++)
        p.request.insert(p.request.end(), one.begin(), one.end());
    return p;
}

void MemAp::decode(const ReadPlan &plan, std::span<const uint8_t> response, std::vector<uint32_t> &out)
{
    const size_t words = plan.words * plan.samples;
    checkTransfer(plan.request, response, words);
    for (size_t i = 0; i < words; i++)
        out.push_back(get32(&response[3 + 4 * i]));
}

} // namespace probe
