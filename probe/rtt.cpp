#include "probe/rtt.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace probe {
namespace {

constexpr uint32_t kMostBuffers = 32, kMostBytes = 1 << 24;

struct Offsets {
    uint32_t written, read;
};

Offsets offsets(Memory &memory, const RttBuffer &b)
{
    const Memory::Op op{b.descriptor + 4, 4};
    const auto w = memory.batch({&op, 1});
    if (w[0] != b.data || w[1] != b.size || b.size < 2 || w[2] >= b.size || w[3] >= b.size)
        throw RttChanged();
    return {w[2], w[3]};
}

} // namespace

std::optional<RttChannels> readRtt(Memory &memory, uint32_t address)
{
    const Memory::Op head{address, 6};
    const auto h = memory.batch({&head, 1});
    if (std::memcmp(h.data(), "SEGGER RTT\0\0\0\0\0", 16) != 0 || h[4] > kMostBuffers || h[5] > kMostBuffers)
        return std::nullopt;
    RttChannels channels;
    const uint32_t count = h[4] + h[5];
    if (!count)
        return channels;
    const Memory::Op table{address + 24, 6 * count};
    const auto t = memory.batch({&table, 1});
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t *d = &t[6 * i];
        RttBuffer b{{}, address + 24 + 24 * i, d[1], d[1] && d[2] <= kMostBytes ? d[2] : 0};
        if (d[0] && b.size) {
            try {
                const Bytes text = memory.readBytes(d[0], 32);
                b.name.assign(text.begin(), std::find(text.begin(), text.end(), 0));
            } catch (const std::exception &) { // it works without
                memory.clearErrors();
            }
        }
        (i < h[4] ? channels.up : channels.down).push_back(std::move(b));
    }
    return channels;
}

Bytes rttTake(Memory &memory, const RttBuffer &b)
{
    const auto [written, read] = offsets(memory, b);
    if (written == read)
        return {};
    Bytes data;
    if (written > read) {
        data = memory.readBytes(b.data + read, written - read);
    } else {
        data = memory.readBytes(b.data + read, b.size - read);
        if (written) {
            const Bytes rest = memory.readBytes(b.data, written);
            data.insert(data.end(), rest.begin(), rest.end());
        }
    }
    memory.write32(b.descriptor + 16, written);
    return data;
}

Bytes rttKept(Memory &memory, const RttBuffer &b)
{
    const uint32_t written = offsets(memory, b).written;
    Bytes data = memory.readBytes(b.data, b.size);
    std::rotate(data.begin(), data.begin() + written, data.end()); // the oldest first
    std::erase(data, 0); // not used so far
    return data;
}

size_t rttPut(Memory &memory, const RttBuffer &b, std::span<const uint8_t> data)
{
    const auto [written, read] = offsets(memory, b);
    const uint32_t room = (read + b.size - written - 1) % b.size;
    const uint32_t count = uint32_t(std::min<size_t>(room, data.size())), first = std::min(count, b.size - written);
    if (!count)
        return 0;
    memory.writeBytes(b.data + written, data.first(first));
    if (count > first)
        memory.writeBytes(b.data, data.subspan(first, count - first));
    memory.write32(b.descriptor + 12, (written + count) % b.size); // only now does the firmware look
    return count;
}

RttFilter::Result RttFilter::feed(std::span<const uint8_t> data)
{
    Result r;
    for (const uint8_t c : data) {
        switch (m_state) {
        case State::Text:
            if (c == 0xFF)
                m_state = State::Terminal;
            else if (c == 0x1B)
                m_state = State::Escape;
            else if (c == '\n' || c == '\t' || c >= 32)
                r.text.push_back(c);
            break;
        case State::Terminal: m_state = State::Text; break; // its number
        case State::Escape:
            m_sequence.clear();
            m_state = c == '[' ? State::Sequence : State::Text;
            break;
        case State::Sequence:
            if (c < 0x40) { // more to come, but not without end
                if (m_sequence.size() > 32)
                    m_state = State::Text;
                m_sequence += char(c);
                break;
            }
            m_state = State::Text;
            if (c == 'J' && m_sequence == "2") {
                r.text.clear();
                r.cleared = true;
            }
            break;
        }
    }
    return r;
}

} // namespace probe
