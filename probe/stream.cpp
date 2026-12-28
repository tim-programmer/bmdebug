#include "probe/stream.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace probe {

std::vector<StreamSource> findStreams(const Program &program)
{
    std::vector<StreamSource> result;
    uint32_t rttBuffers = 3; // SEGGER's default
    for (const Node &n : program.variables) {
        if (program.types[size_t(n.type)].name == "bmd_stream_t")
            result.push_back({StreamSource::Kind::Bmd, n.path, n.address, 0, {}});
        if (n.address == program.rttAddress && n.path == "_SEGGER_RTT")
            for (uint32_t i = 0; i < program.childCount(n); i++)
                if (const Node c = program.child(n, i); c.label == "aUp")
                    rttBuffers = program.childCount(c);
    }
    if (program.rttAddress)
        for (uint32_t i = 0; i < rttBuffers; i++)
            result.push_back({StreamSource::Kind::Rtt, "RTT" + std::to_string(i), program.rttAddress, i, {}});
    return result;
}

std::optional<std::vector<Type>> parseFormat(std::string_view text)
{
    for (std::string_view prefix : {"JScope_", "J-Scope_"})
        if (text.starts_with(prefix))
            text.remove_prefix(prefix.size());
    if (text.empty() || text.size() % 2 || text.size() > 16)
        return std::nullopt;
    std::vector<Type> channels;
    for (size_t i = 0; i < text.size(); i += 2) {
        const std::string_view item = text.substr(i, 2);
        static constexpr std::pair<std::string_view, Type> known[] = {
            {"b1", Type::U8}, {"u1", Type::U8}, {"i1", Type::I8}, {"u2", Type::U16}, {"i2", Type::I16},
            {"u4", Type::U32}, {"t4", Type::U32}, {"i4", Type::I32}, {"f4", Type::F32}};
        const auto it = std::find_if(std::begin(known), std::end(known), [&](const auto &k) { return k.first == item; });
        if (it == std::end(known))
            return std::nullopt;
        channels.push_back(it->second);
    }
    return channels;
}

void FrameClock::observe(double t, uint64_t frames, uint64_t next)
{
    if (!ready()) {
        if (!m_firstTime) {
            m_firstTime = t;
            m_firstFrame = frames;
        } else if (++m_seen >= 4 && t - *m_firstTime >= 0.5 && frames > m_firstFrame) {
            m_measured = m_period = (t - *m_firstTime) / double(frames - m_firstFrame);
            m_baseTime = m_windowStart = t;
            m_baseFrame = frames;
            m_earliest = std::numeric_limits<double>::infinity();
        }
        return;
    }
    m_earliest = std::min(m_earliest, t - time(frames));
    const double window = t - m_windowStart;
    if (window < 0.25)
        return;
    const double late = m_earliest;
    m_baseTime = time(next); // changes only affect frames from here on
    m_baseFrame = next;
    if (late > 0.005) { // far too late to be drift
        m_baseTime += late;
        m_jump += late / m_period;
    } else {
        // A slow proportional-integral loop. It settles within a few seconds, and never
        // moves enough to make time run backwards.
        const double error = std::clamp(late / window, -0.02, 0.02);
        m_trim += 0.1 * error;
        m_period = m_measured * (1 + m_trim + 0.4 * error);
    }
    m_windowStart = t;
    m_earliest = std::numeric_limits<double>::infinity();
}

bool StreamReader::open(Memory &mem)
{
    *this = StreamReader(m_source);
    if (m_source.kind == StreamSource::Kind::Bmd) {
        const Memory::Op read{m_source.address, 6};
        const auto h = mem.batch({&read, 1});
        if (h[0] != 0x31444D42)
            return false;
        const uint32_t format = h[1] & 0xFF, channels = h[1] >> 8 & 0xFF;
        m_maxBlock = h[1] >> 16;
        m_capacity = h[3];
        m_data = h[4];
        if (format < 1 || format > 3 || channels < 1 || channels > 8 || !std::has_single_bit(m_capacity) ||
            m_capacity > 1u << 24 || m_maxBlock == 0 || m_maxBlock > m_capacity / 2 || (m_data & 3))
            throw std::runtime_error(m_source.name + " has an invalid stream header");
        m_channels.assign(channels, format == 1 ? Type::I16 : format == 2 ? Type::I32 : Type::F32);
        m_frameSize = channels * typeSize(m_channels[0]);
        m_ringBytes = m_capacity * m_frameSize;
        m_nominal = h[2];
        m_lastStatus = h[5];
        m_offset = (h[5] & (m_capacity - 1)) * m_frameSize;
        return m_open = true;
    }

    const Memory::Op readBlock{m_source.address, 6};
    const auto block = mem.batch({&readBlock, 1});
    if (std::memcmp(block.data(), "SEGGER RTT\0\0\0\0\0", 16) != 0)
        return false;
    if (m_source.buffer >= block[4])
        throw std::runtime_error("RTT has only " + std::to_string(block[4]) + " up-buffers");
    m_descriptor = m_source.address + 24 + 24 * m_source.buffer;
    const Memory::Op readBuffer{m_descriptor, 6};
    const auto b = mem.batch({&readBuffer, 1});
    m_data = b[1];
    m_ringBytes = b[2];
    if (m_data == 0 || m_ringBytes < 2)
        return false;
    if (b[3] >= m_ringBytes || (b[5] >> 24) != 0)
        throw std::runtime_error(m_source.name + " has an invalid RTT buffer description");

    std::string name;
    if (b[0]) {
        const Memory::Op readName{b[0] & ~3u, 9};
        const auto text = mem.batch({&readName, 1});
        const char *start = reinterpret_cast<const char *>(text.data()) + (b[0] & 3);
        name.assign(start, strnlen(start, 32));
    }
    const auto channels = parseFormat(m_source.format.empty() ? name : m_source.format);
    if (!channels)
        throw std::runtime_error(m_source.format.empty()
                                     ? m_source.name + " (\"" + name + "\") does not describe its data; enter a format such as i2i2"
                                     : "\"" + m_source.format + "\" is not a format; use pairs such as i2, u4 or f4");
    m_channels = *channels;
    for (Type t : m_channels)
        m_frameSize += typeSize(t);
    // Whatever piled up while nobody was reading is old, so skip it. Firmware moves WrOff
    // after each whole write, so this is a frame boundary.
    m_lastStatus = m_offset = m_acknowledged = b[3];
    mem.write32(m_descriptor + 16, m_offset);
    return m_open = true;
}

std::vector<StreamReader::Range> StreamReader::reads(uint32_t maxBytes)
{
    const bool bmd = m_source.kind == StreamSource::Kind::Bmd;
    const uint64_t available = bmd ? m_total : m_total / m_frameSize;
    if (bmd && available - m_next > m_capacity - m_maxBlock) {
        // Too late for the oldest frames. Jump well ahead of the writer, not just out of
        // its way, or the next round would be too late again.
        const uint64_t resume = available - m_capacity / 4;
        m_lost += resume - m_next;
        m_offset = uint32_t((m_offset + (resume - m_next) * m_frameSize) % m_ringBytes);
        m_next = resume;
        m_break = true;
    }
    m_pending = uint32_t(std::min<uint64_t>(available - m_next, maxBytes / m_frameSize));
    const uint32_t bytes = m_pending * m_frameSize, first = std::min(bytes, m_ringBytes - m_offset);
    std::vector<Range> ranges;
    if (first)
        ranges.push_back({m_data + m_offset, first});
    if (bytes > first)
        ranges.push_back({m_data, bytes - first});
    return ranges;
}

std::optional<Memory::Op> StreamReader::acknowledge()
{
    if (m_source.kind != StreamSource::Kind::Rtt || m_acknowledged == m_offset)
        return std::nullopt;
    m_acknowledged = m_offset;
    return Memory::Op{m_descriptor + 16, 1, true, m_offset};
}

Memory::Op StreamReader::status() const
{
    if (m_source.kind == StreamSource::Kind::Bmd)
        return {m_source.address + 20, 1};
    return {m_descriptor + 12, 2}; // WrOff and RdOff
}

bool StreamReader::finish(const std::vector<uint8_t> &data, const uint32_t *status, double t,
                          std::vector<double> &rows)
{
    const bool bmd = m_source.kind == StreamSource::Kind::Bmd;
    const uint32_t now = status[0];
    uint32_t added;
    if (bmd) {
        added = now - m_lastStatus;
        if (added > 1u << 31) // went backwards
            return m_open = false;
    } else {
        if (now >= m_ringBytes || status[1] != m_acknowledged)
            return m_open = false;
        added = (now + m_ringBytes - m_lastStatus) % m_ringBytes;
        const uint32_t unread = (now + m_ringBytes - m_acknowledged) % m_ringBytes;
        m_overrun |= unread > m_ringBytes - m_ringBytes / 8;
    }
    m_lastStatus = now;
    m_total += added;

    // Our own format never waits for us, so the writer may have caught up with the frames
    // while they were being read.
    uint32_t skip = 0;
    if (bmd && m_total + m_maxBlock > m_next + m_capacity)
        skip = uint32_t(std::min<uint64_t>(m_pending, m_total + m_maxBlock - m_capacity - m_next));
    m_lost += skip;
    m_break |= skip > 0;

    const uint64_t first = m_next;
    m_next += m_pending;
    m_offset = uint32_t((m_offset + uint64_t(m_pending) * m_frameSize) % m_ringBytes);
    const uint32_t count = std::exchange(m_pending, 0);

    if (m_clock.ready()) {
        for (uint32_t f = skip; f < count; f++) {
            if (std::exchange(m_break, false)) {
                rows.push_back(m_clock.time(first + f) - 0.5 / m_clock.rate());
                rows.insert(rows.end(), m_channels.size(), std::numeric_limits<double>::quiet_NaN());
            }
            rows.push_back(m_clock.time(first + f));
            const uint8_t *p = &data[size_t(f) * m_frameSize];
            for (Type type : m_channels) {
                uint32_t word = 0;
                std::memcpy(&word, p, typeSize(type));
                rows.push_back(decodeWord({{}, 0, type}, word));
                p += typeSize(type);
            }
        }
    }
    if (added) {
        m_clock.observe(t, bmd ? m_total : m_total / m_frameSize, m_next);
        if (const double jump = m_clock.takeJump(); jump > 0) {
            m_break = true;
            if (!bmd) // our own format counts its losses exactly
                m_lost += uint64_t(jump);
        }
    }
    return true;
}

} // namespace probe
