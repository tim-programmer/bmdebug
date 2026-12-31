#include "probe/swd_bits.h"

#include "probe/log.h"

#include <bit>
#include <algorithm>
#include <cstdio>
#include <utility>
#include <string>

namespace probe {
namespace {

constexpr uint8_t kAp = 1, kRead = 2; // as in DAP_Transfer
constexpr uint8_t ABORT = 0x0, CTRL_STAT = 0x4, RDBUFF = 0xC | kRead;
constexpr size_t kMaxBits = 16000; // a J-Link has room for 16384
constexpr unsigned kMaxExtra = 4096;
// About as many clock cycles as a WAIT costs, with its trips over USB.
constexpr size_t kWaitCost = 8000;

struct Bits {
    Bytes drive, out;
    size_t count = 0;

    void put(uint64_t value, size_t n, bool driven)
    {
        for (size_t i = 0; i < n; i++, count++) {
            if (count % 8 == 0) {
                drive.push_back(0);
                out.push_back(0);
            }
            drive.back() = uint8_t(drive.back() | unsigned(driven) << (count % 8));
            out.back() = uint8_t(out.back() | unsigned(driven && i < 64 && value >> i & 1) << (count % 8));
        }
    }
    // Every transfer has a data phase, whatever the target answers: CTRL/STAT.ORUNDETECT
    // makes the target play along.
    void transfer(uint8_t reg, uint32_t value, unsigned idle)
    {
        const unsigned head = reg & 0xF; // APnDP, RnW, A2, A3
        put(1 | head << 1 | unsigned(std::popcount(head) & 1) << 5 | 1u << 7, 8, true);
        if (reg & kRead) {
            put(0, 1 + 3 + 33 + 1, false); // turnaround, answer, data and parity, turnaround
        } else {
            put(0, 1 + 3 + 1, false);
            put(value | uint64_t(std::popcount(value) & 1) << 32, 33, true);
        }
        put(0, idle, true);
    }
};

uint64_t field(const Bytes &b, size_t at, size_t n)
{
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++, at++)
        v |= uint64_t(b.at(at / 8) >> (at % 8) & 1) << i;
    return v;
}

uint32_t get32(const uint8_t *p) { return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

// A transfer on the wire. AP reads return the result of the one before, so `result` names
// the DAP_Transfer entry whose data arrives here, or -1.
struct Step {
    uint8_t reg;
    uint32_t value;
    int result;
    uint8_t entry;
};

} // namespace

Bytes SwdBits::command(std::span<const uint8_t> r)
{
    switch (r[0]) {
    case 0x02: return {r[0], 1}; // connect: always SWD
    case 0x03: {                 // disconnect: back to the usual handling of WAIT
        Bits b;
        b.transfer(CTRL_STAT, 0x50000000, 8);
        shift(b.drive, b.out, b.count);
        return {r[0], 0};
    }
    case 0x04:
        m_idle = r[1];
        m_retries = r[2] | unsigned(r[3]) << 8;
        return {r[0], 0};
    case 0x05: return transfer(r);
    case 0x11: setSpeed(get32(&r[1])); return {r[0], 0};
    case 0x12: { // SWJ sequence
        Bits b;
        for (size_t left = r[1] ? r[1] : 256, i = 2; left > 0; i++) {
            const size_t n = std::min<size_t>(left, 8);
            b.put(r[i], n, true);
            left -= n;
        }
        shift(b.drive, b.out, b.count);
        return {r[0], 0};
    }
    case 0x13: return {r[0], uint8_t(r[1] & 3 ? 0xFF : 0)}; // only 1-cycle turnaround
    case 0x1D: { // SWD sequences, of up to 64 cycles that the host or the target drives
        struct Input {
            size_t at, n;
        };
        std::vector<Input> inputs;
        Bits b;
        size_t at = 2;
        for (int i = 0; i < r[1]; i++) {
            const uint8_t what = r[at++];
            const size_t n = what & 0x3F ? what & 0x3F : 64;
            if (what & 0x80) {
                inputs.push_back({b.count, n});
                b.put(0, n, false);
                continue;
            }
            for (size_t left = n; left > 0; left -= std::min<size_t>(left, 8))
                b.put(r[at++], std::min<size_t>(left, 8), true);
        }
        const Bytes in = shift(b.drive, b.out, b.count);
        Bytes reply{r[0], 0};
        for (const Input &i : inputs)
            for (size_t k = 0; k < i.n; k += 8)
                reply.push_back(uint8_t(field(in, i.at + k, std::min<size_t>(8, i.n - k))));
        return reply;
    }
    default: return {r[0], 0xFF};
    }
}

// A target answers a read of its debug port's ID with OK, whatever state it is in. If it seems
// not to, then the bits may only be in another place than they should. The parity and the ID's
// lowest bit, which is always set, tell whether they are.
bool SwdBits::align(const Bytes &in)
{
    for (const int skew : {0, -1, 1, -2, 2}) {
        const auto at = size_t(9 + skew);
        const uint64_t data = field(in, at + 3, 33);
        if (field(in, at, 3) != 1 || !(data & 1) || std::popcount(data) & 1 || uint32_t(data) == 0xFFFFFFFF)
            continue;
        if (skew != m_skew)
            log("The probe returns the SWD bits " + std::to_string(std::abs(skew)) + " clock cycle(s) " + (skew < 0 ? "early" : "late") + ", which is now allowed for");
        m_skew = skew;
        return true;
    }
    std::string text = "No valid answer with the debug port's ID. The line, first bit first: ";
    for (size_t i = 0; i < 48; i++)
        text += field(in, i, 1) ? '1' : '0';
    logProblem(text);
    return false;
}

Bytes SwdBits::transfer(std::span<const uint8_t> r)
{
    std::vector<Step> steps;
    const uint8_t entries = r[2];
    int pending = -1; // entry of an AP read whose data is still to come
    bool posted = false;
    size_t at = 3, reads = 0;
    for (uint8_t i = 0; i < entries; i++) {
        const uint8_t reg = r[at++] & 0xF;
        uint32_t value = 0;
        if (!(reg & kRead)) {
            value = get32(&r[at]);
            at += 4;
            if (reg == CTRL_STAT)
                value |= 1; // ORUNDETECT
        } else {
            reads++;
        }
        if ((reg & (kAp | kRead)) == (kAp | kRead)) {
            steps.push_back({reg, 0, pending, i});
            pending = i;
        } else {
            if (pending >= 0)
                steps.push_back({RDBUFF, 0, pending, i});
            pending = -1;
            steps.push_back({reg, value, reg & kRead ? i : -1, i});
        }
        posted = (reg & (kAp | kRead)) == kAp;
    }
    if (pending >= 0 || posted) // the second to learn how the last write went
        steps.push_back({RDBUFF, 0, pending, uint8_t(entries - 1)});

    std::vector<uint32_t> values(entries);
    uint8_t status = 1, done = entries;
    unsigned retries = m_retries; // of one transfer, as a slow chip can refuse each of them once
    size_t refused = steps.size();
    for (size_t next = 0; next < steps.size() && status == 1;) {
        Bits b;
        std::vector<size_t> starts;
        size_t end = next;
        for (; end < steps.size() && b.count + 64 + m_idle + m_extra < kMaxBits; end++) {
            starts.push_back(b.count);
            b.transfer(steps[end].reg, steps[end].value, m_idle + m_extra);
        }
        b.put(0, 8, true); // the target needs some clocks to finish
        const Bytes in = shift(b.drive, b.out, b.count);
        if (steps.size() == 1 && steps[0].reg == kRead)
            align(in);
        for (size_t k = 0; k < starts.size(); k++) {
            const size_t start = starts[k];
            const Step &s = steps[next];
            const auto ack = uint8_t(field(in, start + size_t(9 + m_skew), 3));
            if (ack == 2) { // WAIT: the rest was refused too, so go on from here
                if (refused != next) {
                    refused = next;
                    retries = m_retries;
                }
                const bool stuck = retries == 0;
                const unsigned again = m_retries - retries; // how often this one was refused before
                Bits clear;
                // The 1 ends the access that never does by itself. A long one gets more and more time.
                clear.transfer(ABORT, stuck ? 0x1F : 0x1E, again ? std::min(8u << std::min(again, 9u), kMaxExtra) : 8);
                shift(clear.drive, clear.out, clear.count);
                if (stuck) {
                    m_extra = 0;
                    status = ack;
                    done = s.entry;
                    break;
                }
                retries--;
                // Not for one that is refused repeatedly: that says nothing about the others.
                if (!again) {
                    if (m_spent < kWaitCost)
                        m_extra = std::min(std::max(8u, 2 * m_extra), kMaxExtra);
                    m_spent = 0;
                }
                // Or it should have been. If the chip has gone on, its address has too.
                bool wentOn = false, wrote = false;
                for (size_t j = k + 1; j < starts.size(); j++) {
                    const uint8_t reg = steps[next + j - k].reg;
                    if ((reg & kAp || reg == RDBUFF) && field(in, starts[j] + size_t(9 + m_skew), 3) == 1) {
                        wentOn = true;
                        wrote |= reg == (kAp | 0xC);
                    }
                }
                if (wentOn) {
                    if (!std::exchange(m_laxTold, true))
                        logProblem("The chip carried out transfers after it had answered WAIT to an earlier one, so they are repeated");
                    if (again) // it starts over each time, so it only gets through without any WAIT
                        m_extra = std::min(std::max(8u, 2 * m_extra), kMaxExtra);
                    size_t from = next;
                    while (from > 0 && steps[from].reg != (kAp | 0x4)) // back to where the address was set
                        from--;
                    if (steps[from].reg == (kAp | 0x4))
                        next = from;
                    if (wrote) { // perhaps to the wrong address
                        status = 8;
                        done = s.entry;
                    }
                }
                break;
            }
            if (ack == 1 && s.reg & kRead) {
                const uint64_t data = field(in, start + size_t(12 + m_skew), 33);
                if (std::popcount(data) & 1)
                    status = 8; // parity error
                else if (s.result >= 0)
                    values[size_t(s.result)] = uint32_t(data);
            } else if (ack != 1) {
                status = ack;
            }
            if (status != 1) {
                done = s.entry;
                break;
            }
            next++;
            m_spent += m_extra + 1;
            if (m_spent >= 8 * kWaitCost && m_extra) { // see whether less will do
                m_extra -= std::max(1u, m_extra / 8);
                m_spent = kWaitCost; // so that a WAIT now does not double it
            }
        }
    }

    Bytes reply{0x05, done, status};
    if (status != 1)
        return reply;
    reply.reserve(3 + 4 * reads);
    at = 3;
    for (uint8_t i = 0; i < entries; i++) {
        const uint8_t reg = r[at];
        at += reg & kRead ? 1 : 5;
        if (reg & kRead)
            for (int k = 0; k < 4; k++)
                reply.push_back(uint8_t(values[i] >> (8 * k)));
    }
    return reply;
}

} // namespace probe
