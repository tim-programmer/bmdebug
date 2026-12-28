#include "probe/mem_ap.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace probe {
namespace {

// DAP_Transfer request bits: 0 = AP, 1 = read, 2-3 = register address bits A2-A3.
constexpr uint8_t kAp = 1, kRead = 2;
constexpr uint8_t DP_ABORT = 0x0, DP_DPIDR = 0x0, DP_CTRL_STAT = 0x4, DP_SELECT = 0x8;
constexpr uint8_t AP_CSW = kAp | 0x0, AP_TAR = kAp | 0x4, AP_DRW = kAp | 0xC, AP_IDR = kAp | 0xC;
constexpr uint8_t kTransfer = 0x05;
constexpr uint32_t kCsw = 0x23000052; // privileged data access, 32-bit, auto-increment

void put32(Bytes &b, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        b.push_back(uint8_t(v >> (8 * i)));
}

uint32_t get32(const uint8_t *p)
{
    return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

void checkTransfer(std::span<const uint8_t> r, size_t transfers, size_t words)
{
    if (r.size() < 3 || r[0] != kTransfer)
        throw std::runtime_error("malformed DAP_Transfer response");
    if (r[2] != 1) {
        const uint8_t ack = r[2] & 7;
        const bool wait = !(r[2] & 8) && ack == 2;
        const std::string text = "SWD transfer " + std::to_string(r[1]) + " of " + std::to_string(transfers) + " failed: " +
                                 (r[2] & 8 ? "protocol error" : wait ? "WAIT" : ack == 4 ? "FAULT" : "no answer from target");
        if (wait)
            throw BusStuck(text);
        throw std::runtime_error(text);
    }
    if (r[1] != transfers || r.size() < 3 + 4 * words)
        throw std::runtime_error("short DAP_Transfer response");
}

} // namespace

MemAp::MemAp(DapLink &dap, uint32_t clockHz, uint8_t ap) : m_dap(dap), m_clockHz(clockHz), m_ap(ap)
{
    reconnect();
}

void MemAp::reconnect()
{
    const uint8_t ap = m_ap;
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

    // Line reset, JTAG-to-SWD select, line reset, idle.
    const uint8_t sequence[] = {0x12, 136, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x9E, 0xE7,
                                0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    m_dap.commandOk(sequence);

    m_dpIdr = readReg(DP_DPIDR);
    writeReg(DP_ABORT, 0x1E); // clear sticky errors
    writeReg(DP_SELECT, 0);
    writeReg(DP_CTRL_STAT, 0x50000000); // request debug and system power
    for (int i = 0; (readReg(DP_CTRL_STAT) & 0xA0000000) != 0xA0000000; i++) {
        if (i == 100)
            throw std::runtime_error("debug port did not power up");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    writeReg(DP_SELECT, uint32_t(ap) << 24 | 0xF0);
    m_apIdr = readReg(AP_IDR);
    if (((m_apIdr >> 13) & 0xF) != 8) {
        char text[80];
        std::snprintf(text, sizeof text, "access port %u is not a memory port (IDR 0x%08x)", ap, m_apIdr);
        throw std::runtime_error(text);
    }
    writeReg(DP_SELECT, uint32_t(ap) << 24);
    writeReg(AP_CSW, kCsw);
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
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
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
    try {
        clearErrors();
        writeReg(DP_SELECT, uint32_t(m_ap) << 24);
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
        writeReg(DP_SELECT, uint32_t(m_ap) << 24);
        const bool open = ready && within(200, [&] { return readReg(AP_CSW) & kEnabled; });
        reconnect();
        return open;
    } catch (const std::exception &) {
        reconnect(); // back to the memory port
        return false;
    }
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
    if (size == 4)
        return read32(addr);
    writeReg(AP_CSW, (kCsw & ~7u) | (size - 1));
    uint32_t word = 0;
    try {
        writeReg(AP_TAR, addr);
        word = readReg(AP_DRW);
    } catch (...) {
        clearErrors();
        writeReg(AP_CSW, kCsw);
        throw;
    }
    writeReg(AP_CSW, kCsw);
    return word >> (8 * (addr & 3)) & (size == 1 ? 0xFF : 0xFFFF);
}

void MemAp::writeBytes(uint32_t addr, std::span<const uint8_t> data)
{
    // One or two bytes, which travel on the lanes that their address selects.
    const auto single = [&](uint32_t n) {
        writeReg(AP_CSW, (kCsw & ~7u) | (n - 1));
        try {
            Bytes request{kTransfer, 0, 3, AP_TAR};
            put32(request, addr);
            request.push_back(AP_DRW);
            put32(request, uint32_t(data[0] | (n > 1 ? data[1] << 8 : 0)) << (8 * (addr & 3)));
            request.push_back(DP_CTRL_STAT | kRead);
            checkTransfer(m_dap.command(request), 3, 1);
        } catch (...) {
            clearErrors();
            writeReg(AP_CSW, kCsw);
            throw;
        }
        writeReg(AP_CSW, kCsw);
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
    checkTransfer(reply, 1, 1);
    return get32(&reply[3]);
}

void MemAp::writeReg(uint8_t reg, uint32_t value)
{
    Bytes r{kTransfer, 0, 1, reg};
    put32(r, value);
    checkTransfer(m_dap.command(r), 1, 0);
}

uint32_t MemAp::read32(uint32_t addr)
{
    std::vector<uint32_t> out;
    const ReadPlan p = plan({&addr, 1}, 1, false);
    decode(p, m_dap.command(p.request), out);
    return out[0];
}

void MemAp::write32(uint32_t addr, uint32_t value)
{
    Bytes r{kTransfer, 0, 3, AP_TAR};
    put32(r, addr);
    r.push_back(AP_DRW);
    put32(r, value);
    r.push_back(DP_CTRL_STAT | kRead); // writes are posted: this read surfaces a fault
    checkTransfer(m_dap.command(r), 3, 1);
}

std::vector<uint32_t> MemAp::batch(std::span<const Op> ops)
{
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
        checkTransfer(replies[i], packets[i][2], expected[i]);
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
            const auto words = errands->next(limit);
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
    checkTransfer(response, plan.request[2], words);
    for (size_t i = 0; i < words; i++)
        out.push_back(get32(&response[3 + 4 * i]));
}

} // namespace probe
