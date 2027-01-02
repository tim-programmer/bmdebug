#include "probe/debug_port.h"
#include "probe/pause.h"

#include <chrono>
#include <cstdio>
#include <optional>
#include <stdexcept>

namespace probe::swd {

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

namespace {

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

} // namespace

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

void DebugPort::connect(uint32_t clockHz)
{
    const uint8_t connect[] = {0x02, 1}; // SWD
    if (m_link.command(connect)[1] != 1)
        throw std::runtime_error("probe could not switch to SWD");
    // Idle cycles change throughput by a few percent, and the best count depends on the clock.
    // 2 is what pyOCD uses, and on the MCU-Link was the fastest tried at 8 MHz.
    pace(clockHz, 2);
    const uint8_t swd[] = {0x13, 0}; // 1-cycle turnaround
    m_link.commandOk(swd);
}

void DebugPort::pace(uint32_t clockHz, uint8_t idle)
{
    m_link.setClock(clockHz);
    const uint8_t config[] = {0x04, idle, 100, 0, 0, 0}; // 100 WAIT retries
    m_link.commandOk(config);
}

uint32_t DebugPort::read(uint8_t reg)
{
    const uint8_t r[] = {kTransfer, 0, 1, uint8_t(reg | kRead)};
    const Bytes reply = m_link.command(r);
    checkTransfer(r, reply, 1);
    return get32(&reply[3]);
}

void DebugPort::write(uint8_t reg, uint32_t value)
{
    Bytes r{kTransfer, 0, 1, reg};
    put32(r, value);
    checkTransfer(r, m_link.command(r), 0);
}

void DebugPort::powerUp()
{
    write(DP_ABORT, 0x1E); // clear sticky errors
    write(DP_SELECT, 0);
    write(DP_CTRL_STAT, 0x50000000); // request debug and system power
    for (int i = 0; (read(DP_CTRL_STAT) & 0xA0000000) != 0xA0000000; i++) {
        if (i == 100)
            throw std::runtime_error("debug port did not power up");
        pauseFor(std::chrono::milliseconds(1));
    }
}

} // namespace probe::swd
