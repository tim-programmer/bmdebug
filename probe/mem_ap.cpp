#include "probe/mem_ap.h"
#include "probe/debug_port.h"
#include "probe/log.h"
#include "probe/pause.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <deque>
#include <utility>
#include <optional>
#include <stdexcept>
#include <string>

namespace probe {
namespace {

using namespace swd;
constexpr uint32_t kNonSecure = 1u << 30; // in CSW

} // namespace

MemAp::MemAp(DapLink &dap, uint32_t clockHz, unsigned core) : m_swd(dap), m_dap(dap), m_clockHz(clockHz), m_core(core)
{
    reconnect();
}

void MemAp::reconnect()
{
    m_swd.connect(m_clockHz);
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
    m_swd.powerUp();
    if (m_rp2350 && runsRiscv())
        throw CoresChanged("the chip now runs its RISC-V cores");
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
    m_fixed = false;
}

// An RP2350 has two kinds of cores, and the port of an Arm one that is not in use is switched off. So it is while that is held in
// reset, and then the module for the RISC-V cores tells which it is.
bool MemAp::runsRiscv()
{
    constexpr uint32_t kArmPort = 0x2000, kModulePort = 0xA000, kRegisters = 0xD00, kEnabled = 1u << 6, kUnavailable = 1u << 12;
    if (m_core > 1)
        return false;
    writeReg(DP_SELECT, (kArmPort << m_core) | kRegisters);
    if (readReg(AP_CSW) & kEnabled)
        return false;
    writeReg(DP_SELECT, kModulePort | kRegisters);
    writeReg(AP_CSW, 0x23000042);
    writeReg(AP_TAR, 0x40); // DMCONTROL: switch it on, for this core
    writeReg(AP_DRW, 1);
    writeReg(AP_DRW, 1 | m_core << 16);
    writeReg(AP_TAR, 0x44); // DMSTATUS
    return !(readReg(AP_DRW) & kUnavailable);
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

void MemAp::clearErrors()
{
    writeReg(DP_ABORT, 0x1E);
    freeAddress();
}

void MemAp::fixAddress(uint32_t address)
{
    m_fixed = true;
    writeReg(AP_CSW, m_port.csw & ~0x30u);
    writeReg(AP_TAR, address);
}

void MemAp::freeAddress()
{
    if (!m_fixed)
        return;
    writeReg(AP_CSW, m_port.csw);
    m_fixed = false;
}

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
    const size_t transfers = 2 * addrs.size(); // at most, per sample
    repeatPlan(plan(addrs, prompt ? std::max<size_t>(1, 60 / transfers) : 0, true), 4 * addrs.size(), onSamples, prompt, errands);
}

void MemAp::repeatTimed(uint32_t clock, std::span<const uint32_t> addrs, const std::function<bool(std::span<const uint32_t>)> &onSamples, bool prompt,
                        Errands *errands)
{
    const auto most = [](bool brief) -> size_t { return brief ? 60 : 255; };
    TimedPlan p = timedPlan(clock, addrs, most(prompt));
    if (p.samples < 2) // then there is nothing to gain
        return Memory::repeatTimed(clock, addrs, onSamples, prompt, errands);
    // Both kinds now, as changing to the other one later should not leave a hole in the samples.
    if (TimedPlan other = timedPlan(clock, addrs, most(!prompt)); other.samples >= 2)
        measure(other, clock, addrs, most(!prompt), !prompt);
    measure(p, clock, addrs, most(prompt), prompt);
    std::vector<uint32_t> samples;
    repeatPlan(p.plan, 4 * (addrs.size() + 1), [&](std::span<const uint32_t> raw) {
        samples.clear();
        p.expand(raw, samples);
        return onSamples(samples);
    }, prompt, errands, p.fixed ? std::optional(clock) : std::nullopt);
}

void MemAp::measure(TimedPlan &p, uint32_t clock, std::span<const uint32_t> addrs, size_t maxTransfers, bool prompt)
{
    Bytes kinds; // the request without the values
    for (size_t i = 3; i < p.plan.request.size(); i += p.plan.request[i] & kRead ? 1 : 5)
        kinds.push_back(p.plan.request[i]);
    auto known = m_measured.find(kinds);
    if (known == m_measured.end()) {
        std::vector<uint32_t> same(addrs.size(), clock);
        for (size_t i = 1; i < addrs.size(); i++)
            if (addrs[i] == addrs[i - 1] + 4 && (addrs[i] & 0x3FF) != 0)
                same[i] = same[i - 1] + 4; // harmless to read, and not looked at
        const TimedPlan look = timedPlan(clock, same, maxTransfers);
        if (look.plan.request.size() != p.plan.request.size())
            return;
        constexpr uint32_t kOne = 1u << 16;
        constexpr size_t kTimes = 5; // one of them can be held up by something
        std::vector<std::vector<uint32_t>> shares(p.samples);
        bool runs = true, first = true;
        repeatPlan(look.plan, 0, [&](std::span<const uint32_t> raw) { // as it will be: the arrival of each packet holds up the one before it
            const uint32_t passed = raw.back() - raw.front();
            if (passed < p.end || passed > 1u << 30) // it stands still or is too slow
                return runs = false;
            if (std::exchange(first, false)) // others arrive during this one
                return true;
            if (shares[0].size() == kTimes) // and none during those that were on their way at the end
                return false;
            for (size_t s = 0; s < p.samples; s++)
                shares[s].push_back(uint32_t(uint64_t(std::min(raw[1 + s * p.words] - raw.front(), passed)) * kOne / passed));
            return shares[0].size() < kTimes;
        }, prompt, nullptr, p.fixed ? std::optional(clock) : std::nullopt);
        if (!runs)
            return;
        std::vector<uint32_t> at;
        for (auto &s : shares) {
            std::ranges::nth_element(s, s.begin() + kTimes / 2);
            at.push_back(s[kTimes / 2]);
        }
        known = m_measured.emplace(kinds, std::pair(std::move(at), kOne)).first;
    }
    std::tie(p.at, p.end) = known->second;
}

void MemAp::repeatPlan(const ReadPlan &p, size_t errandSize, const std::function<bool(std::span<const uint32_t>)> &onSamples, bool prompt, Errands *errands,
                       std::optional<uint32_t> fixedAt)
{
    constexpr int kEvery = 2; // packets per errand, at least
    const size_t room = (m_dap.packetSize() - 4) / 5 - (fixedAt ? 3 : 0), limit = std::min(std::max<size_t>(4, errandSize), room);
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
            const auto words = errands->next(limit, std::max(limit, room));
            if (words.empty())
                return false;
            sent.back() = plan(words, 1, true);
            request = sent.back()->request;
            if (fixedAt) {
                const auto write = [](Bytes &to, uint8_t reg, uint32_t value) {
                    to.push_back(reg);
                    put32(to, value);
                };
                Bytes with(request.begin(), request.begin() + 3);
                write(with, AP_CSW, m_port.csw);
                with.insert(with.end(), request.begin() + 3, request.end());
                write(with, AP_CSW, m_port.csw & ~0x30u);
                write(with, AP_TAR, *fixedAt);
                with[2] = uint8_t(with[2] + 3);
                request = sent.back()->request = std::move(with);
            }
            since = 0;
            return true;
        };
    if (fixedAt)
        fixAddress(*fixedAt);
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
    freeAddress();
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

MemAp::TimedPlan MemAp::timedPlan(uint32_t clock, std::span<const uint32_t> addrs, size_t maxTransfers) const
{
    for (const uint32_t a : addrs)
        if (a & 3)
            throw std::invalid_argument("addresses must be 32-bit aligned");
    TimedPlan p{{{kTransfer, 0, 0}, 0, 1}, addrs.size(), 0, true, {}, 0};
    Bytes &request = p.plan.request;
    size_t transfers = 0;
    uint32_t now = 0; // a probe collects the last word of a run of reads with one more transfer, before it writes
    bool reading = false;
    const auto write = [&](uint8_t reg, uint32_t value) {
        now += std::exchange(reading, false) ? 2 : 1;
        transfers++;
        request.push_back(reg);
        put32(request, value);
    };
    const auto read = [&] {
        now++;
        transfers++;
        reading = true;
        request.push_back(AP_DRW | kRead);
        p.plan.words++;
        return now;
    };
    const auto starts = [&](size_t i) { return i == 0 || addrs[i] != addrs[i - 1] + 4 || (addrs[i] & 0x3FF) == 0; };
    size_t runs = 0;
    for (size_t i = 0; i < addrs.size(); i++)
        runs += starts(i);
    p.fixed = runs == addrs.size();
    const bool once = addrs.size() == 1;

    const size_t room = m_dap.packetSize() - 1 - 3;
    const size_t writes = 1 + once + !p.fixed, extra = writes + 2, each = addrs.size() + (once ? 0 : runs); // transfers around the samples, and of each
    const size_t around = 5 * writes + 2, size = addrs.size() + (once ? 0 : 5 * runs);                      // in bytes
    if (room < around + size || room < 4 * (addrs.size() + 2) || 255 < extra + each)
        return p; // no samples
    p.samples = std::min({(room - around) / size, (room / 4 - 2) / addrs.size(), (std::clamp<size_t>(maxTransfers, extra + each, 255) - extra) / each});

    if (!p.fixed)
        write(AP_TAR, clock);
    const uint32_t from = read();
    if (once)
        write(AP_TAR, addrs[0]);
    for (size_t s = 0; s < p.samples; s++)
        for (size_t i = 0; i < addrs.size(); i++) {
            if (!once && starts(i))
                write(AP_TAR, addrs[i]);
            const uint32_t at = read();
            if (i == 0)
                p.at.push_back(at - from);
        }
    write(AP_TAR, clock);
    p.end = read() - from;
    request[2] = uint8_t(transfers);
    return p;
}

void MemAp::TimedPlan::expand(std::span<const uint32_t> raw, std::vector<uint32_t> &out) const
{
    const uint32_t first = raw.front(), passed = raw.back() - first;
    for (size_t s = 0; s < samples; s++) {
        out.push_back(first + uint32_t(uint64_t(passed) * at[s] / end));
        const auto values = raw.subspan(1 + s * words, words);
        out.insert(out.end(), values.begin(), values.end());
    }
}

void MemAp::decode(const ReadPlan &plan, std::span<const uint8_t> response, std::vector<uint32_t> &out)
{
    const size_t words = plan.words * plan.samples;
    checkTransfer(plan.request, response, words);
    for (size_t i = 0; i < words; i++)
        out.push_back(get32(&response[3 + 4 * i]));
}

} // namespace probe
