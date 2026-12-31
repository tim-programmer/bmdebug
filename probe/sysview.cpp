#include "probe/sysview.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace probe {
namespace {

using Kind = TargetEvent::Kind;
constexpr uint8_t kStart = 1, kStop = 2; // commands
constexpr size_t kMostWaiting = 100'000;

// What is in the events without a length: u is a number, s a string.
constexpr const char *kLayout[24] = {"", "u", "u", "", "u", "", "u", "uu", "u", "uus", "", "",
                                     "u", "uu", "s", "u", "u", "", "", "u", "", "uuuu", "uus", "uu"};

struct CutOff { };

struct Input {
    std::span<const uint8_t> bytes;
    size_t at = 0;

    uint8_t byte()
    {
        if (at >= bytes.size())
            throw CutOff();
        return bytes[at++];
    }
    uint32_t number()
    {
        uint32_t value = 0;
        for (int i = 0; i < 5; i++) {
            const uint8_t b = byte();
            value |= uint32_t(b & 0x7F) << (7 * i);
            if (!(b & 0x80)) {
                if (i == 4 && b > 0x0F)
                    break;
                return value;
            }
        }
        throw std::runtime_error("a number is too long");
    }
    std::string text()
    {
        size_t count = byte();
        if (count == 255) {
            count = size_t(byte()) << 8;
            count |= byte();
        }
        if (bytes.size() - at < count)
            throw CutOff();
        std::string s(reinterpret_cast<const char *>(&bytes[at]), count);
        at += count;
        return s;
    }
};

// Such as "N=App,I#15=SysTick,I#40=Motor".
void addNames(std::string_view text, uint32_t clock, std::vector<TargetEvent> &out)
{
    while (!text.empty()) {
        const size_t comma = std::min(text.find(','), text.size());
        const std::string_view part = text.substr(0, comma);
        text.remove_prefix(std::min(comma + 1, text.size()));
        if (!part.starts_with("I#"))
            continue;
        uint32_t number = 0;
        size_t i = 2;
        for (; i < part.size() && part[i] >= '0' && part[i] <= '9' && number < 1000; i++)
            number = 10 * number + uint32_t(part[i] - '0');
        if (i > 2 && i + 1 < part.size() && part[i] == '=')
            out.push_back({.kind = Kind::InterruptNamed, .id = number, .cycles = clock, .text = std::string(part.substr(i + 1))});
    }
}

} // namespace

std::string formatMessage(std::string_view format, std::span<const uint32_t> values)
{
    std::string out;
    size_t next = 0;
    for (size_t i = 0; i < format.size();) {
        if (format[i] != '%') {
            out += format[i++];
            continue;
        }
        if (i + 1 < format.size() && format[i + 1] == '%') {
            // The firmware counts these as numbers too, but it is not clear which.
            out += '%';
            i += 2;
            continue;
        }
        const size_t from = i++;
        std::string spec = "%";
        while (i < format.size() && std::strchr("-+ #0", format[i]) && spec.size() < 6)
            spec += format[i++];
        unsigned width = 0;
        for (bool dot = false; i < format.size() && ((format[i] >= '0' && format[i] <= '9') || (format[i] == '.' && !dot)); i++) {
            dot = dot || format[i] == '.';
            width = format[i] == '.' ? 0 : 10 * width + unsigned(format[i] - '0');
            if (width > 60)
                break;
            spec += format[i];
        }
        while (i < format.size() && (format[i] == 'l' || format[i] == 'h')) // all are 32 bits
            i++;
        const char c = i < format.size() ? format[i] : 0;
        if (width > 60 || !c || !std::strchr("diuxXcp", c) || next >= values.size()) {
            if (c)
                i++;
            out += format.substr(from, i - from);
            continue;
        }
        i++;
        const uint32_t value = values[next++];
        char text[160];
        if (c == 'd' || c == 'i')
            std::snprintf(text, sizeof text, (spec + "d").c_str(), int(value));
        else if (c == 'c')
            std::snprintf(text, sizeof text, "%c", value >= 32 && value < 127 ? char(value) : '?');
        else if (c == 'p')
            std::snprintf(text, sizeof text, "0x%08X", value);
        else
            std::snprintf(text, sizeof text, (spec + c).c_str(), value);
        out += text;
    }
    return out;
}

// Where the time is made of SysTick and a count of ticks, as in SEGGER's example for the Cortex-M0+, an interrupt
// can come when the tick's handler has begun but not counted it yet. Its times are a tick too old then.
void SysviewDecoder::correct(bool tickBegins, bool anew)
{
    if (anew) // some may be missing
        m_lastTick.reset();
    // How long a tick is, is not known exactly, and the next event can come at once.
    const auto back = int32_t(m_when - m_clock), slack = int32_t(m_tick / 32);
    if (back > 0 && back <= slack && m_added) {
        // One that is right, after one that was put a little too late: at the same time then.
    } else if (back > 0 && back <= int32_t(m_tick) + slack) {
        m_when = std::max(m_when, m_clock + m_tick);
        m_added = true;
    } else {
        m_when = m_clock;
        m_added = false;
    }
    if (!tickBegins)
        return;
    const uint32_t apart = m_lastTick ? m_clock - *m_lastTick : 0;
    const auto like = [&](uint32_t t) { return apart > t - t / 8 && apart < t + t / 8 + 2; };
    if (apart > 0 && apart < 1u << 30 && like(m_tick) && m_ticks < 4096) {
        // Its handler does not always start at once, which matters less and less over many of them.
        m_ticks++;
        const uint32_t mean = (m_clock - m_firstTick + m_ticks / 2) / m_ticks;
        if (m_ticks >= 16 || !m_measured)
            m_tick = mean;
        m_measured |= m_ticks >= 16;
    } else {
        if (apart > 0 && apart < 1u << 30 && !like(m_tick) && like(m_newTick)) {
            m_tick = apart;
            m_measured = false;
        }
        m_firstTick = m_clock;
        m_ticks = 0;
    }
    m_newTick = apart;
    m_lastTick = m_clock;
}

void SysviewDecoder::feed(std::span<const uint8_t> bytes, std::vector<TargetEvent> &out)
{
    m_rest.insert(m_rest.end(), bytes.begin(), bytes.end());
    size_t done = 0;
    while (done < m_rest.size()) {
        Input in{m_rest, done};
        if (m_rest[done] == 0) { // ten of these come first, each by itself and without a time
            done++;
            continue;
        }
        uint32_t id = 0, delta = 0;
        std::vector<uint32_t> n; // its numbers
        std::string text;
        try {
            id = in.number();
            if (id < 24) {
                for (const char *c = kLayout[id]; *c; c++)
                    *c == 'u' ? n.push_back(in.number()) : void(text = in.text());
            } else {
                const uint32_t length = in.number();
                if (length > 0x4000)
                    throw std::runtime_error("an event is too long");
                if (m_rest.size() - in.at < length)
                    throw CutOff();
                Input inner{std::span<const uint8_t>(m_rest).subspan(in.at, length)};
                in.at += length;
                try {
                    if (id == 24 || id == 31) {
                        while (inner.at < length && n.size() < 4) {
                            n.push_back(inner.number());
                            if (id == 31 && n.size() == 2 && n[0] == 1) {
                                text = inner.text();
                                break;
                            }
                        }
                    } else if (id == 26) {
                        text = inner.text();
                        while (inner.at < length && n.size() < 34)
                            n.push_back(inner.number());
                    } else if (id == 29) {
                        n.push_back(inner.number());
                    }
                } catch (const CutOff &) {
                    throw std::runtime_error("an event is too short");
                }
            }
            delta = in.number();
        } catch (const CutOff &) {
            break;
        }
        done = in.at;
        m_clock += delta;
        correct(id == 2 && n[0] == 15, id == 1 || id == 10);

        const auto add = [&](Kind kind, uint32_t which = 0, uint32_t value = 0) {
            out.push_back({.kind = kind, .id = which, .value = value, .cycles = m_when, .text = text});
        };
        const auto address = [&] { return *m_ramBase + (n[0] << m_shift); };
        switch (id) {
        case 1: // The firmware counts on from its start, and leaves out the first one each time.
            add(Kind::Lost, 0, (n[0] >= m_dropped ? n[0] - m_dropped : n[0]) + 1);
            m_dropped = n[0];
            break;
        case 2: add(Kind::InterruptEnter, n[0]); break;
        case 3: add(Kind::InterruptExit); break;
        case 5: add(Kind::TaskStops); break;
        case 10: add(Kind::Started); break;
        case 14: addNames(text, m_clock, out); break;
        case 15: add(Kind::MarkStart, n[0]); break;
        case 16: add(Kind::MarkStop, n[0]); break;
        case 17: add(Kind::Idle); break;
        case 18: add(Kind::InterruptToScheduler); break;
        case 20: add(Kind::TimerExit); break;
        case 24:
            if (n.size() < 4 || n[3] > 8)
                throw std::runtime_error("the start makes no sense");
            m_frequency = n[0];
            m_ramBase = n[2];
            m_shift = n[3];
            break;
        case 26:
            if (n.size() < 2)
                throw std::runtime_error("a message is too short");
            text = formatMessage(text, std::span(n).subspan(2));
            add(Kind::Message, 0, n[0] & 3);
            break;
        case 31:
            if (n.size() >= 2 && n[0] <= 1)
                add(n[0] ? Kind::MarkNamed : Kind::Mark, n[1]);
            break;
        // Without the start there is no telling which task these are about.
        case 4: if (m_ramBase) add(Kind::TaskRuns, address()); break;
        case 6: if (m_ramBase) add(Kind::TaskReady, address()); break;
        case 7: if (m_ramBase) add(Kind::TaskWaits, address()); break;
        case 9: if (m_ramBase) add(Kind::TaskNamed, address(), n[1]); break;
        case 19: if (m_ramBase) add(Kind::TimerEnter, address()); break;
        case 29: if (m_ramBase) add(Kind::TaskEnded, address()); break;
        default: break; // of no use here
        }
    }
    m_rest.erase(m_rest.begin(), m_rest.begin() + ptrdiff_t(done));
    if (m_rest.size() > 0x8000)
        throw std::runtime_error("an event has no end");
}

void ForeignClock::setNominal(double hz)
{
    if (hz > 0)
        m_nominal = hz;
}

void ForeignClock::stopped()
{
    m_known = false;
    m_told.reset();
    m_used.reset();
    m_sights = m_windows = 0;
    m_first.reset();
    m_before.reset();
    m_least = 0;
    m_most = kAnyRate;
}

void ForeignClock::saw(uint32_t count, double from, double to)
{
    m_total += m_known || m_first ? double(int32_t(count - m_count)) : 0;
    const Sight sight{m_total, from, to};
    if (!m_first) {
        m_first = m_before = sight;
        startWindow(to);
    }
    // Its rate can be a few percent off, or what the firmware says of it is wrong. But if it stops now and
    // then, as in sleep, the rate over a longer time says nothing.
    const auto middle = [](const Sight &s) { return (s.from + s.to) / 2; };
    const double between = middle(sight) - middle(*m_before), blur = std::max(to - from, m_before->to - m_before->from);
    if (between > 0.5 && between > 20 * blur) {
        const double rate = (sight.count - m_before->count) / between, unsure = 0.005 + 2 * blur / between;
        if (m_lastRate > 0 && std::abs(rate / m_lastRate - 1) < unsure) {
            // Both ends were seen within some time, which limits what it can be, more and more so.
            const double all = sight.count - m_first->count;
            m_least = std::max(m_least, all / (to - m_first->from));
            if (from > m_first->to)
                m_most = std::min(m_most, all / (from - m_first->to));
            const double about = (m_least + m_most) / 2;
            if (m_nominal > 0 && std::abs(about / m_nominal - 1) < 0.02) {
                m_measured = 0; // close enough for m_trim to do the rest
            } else if (m_measured <= 0 || hz() < m_least || hz() > m_most) {
                m_measured = about;
                m_trim = 1;
            }
        } else {
            m_measured = m_least = 0;
            m_most = kAnyRate;
            m_first = sight;
        }
        m_lastRate = rate;
        m_before = sight;
    }
    if (hz() > 0) {
        // The last thing recorded is mostly from just before it was read, and in some rounds from right before.
        // So of all these times the ones that seem to come soonest are the most exact.
        const double passed = double(int32_t(count - m_count)) / hz(), guess = m_known ? m_time + passed : to;
        // It may have gone on by almost one since it was read.
        const double sure = std::clamp(guess, std::min(from - 1 / (m_nominal > 0 ? m_nominal : hz()), to), to);
        m_correction += sure - guess;
        m_time = sure;
        m_known = true;
        m_soonest = std::min(m_soonest, to - sure);
        const bool early = m_windows < 4; // quickly at first, and then more exactly
        if (++m_seen >= (early ? 30 : 50) && to - m_since > (early ? 0.3 : 1)) {
            m_time += m_soonest;
            m_correction += m_soonest;
            const double off = m_correction / (to - m_since);
            if (m_told && std::abs(off) < 0.01)
                m_trim = std::clamp(m_trim / (1 + (early ? 0.8 : 0.3) * off), 0.98, 1.02);
            startWindow(to);
            m_windows++;
        }
        // What was found out meanwhile should not change how long things seem to take, or by next to nothing.
        constexpr double kSlew = 0.005, kFar = 0.005;
        if (m_told) {
            const double told = *m_told + passed;
            const bool behind = told < from - kFar, ahead = told > to + kFar;
            m_told = behind || ahead ? m_time : told + std::clamp(m_time - told, -kSlew * std::abs(passed), kSlew * std::abs(passed));
            if (behind)
                m_used.reset();
            else if (m_used) // what is left of the way there may not get much shorter
                m_told = std::max(*m_told, m_used->second + (ahead ? 0.5 : 0.98) * double(int32_t(count - m_used->first)) / hz());
        } else if (++m_sights >= 50 || middle(sight) - middle(*m_first) > 0.5) {
            m_told = m_time;
            startWindow(to);
        }
    }
    m_count = count;
}

double ForeignClock::at(uint32_t count) const
{
    const auto apart = [](uint32_t a, uint32_t b) { return double(int32_t(a - b)); };
    if (m_used && apart(m_count, m_used->first) > 0 && apart(m_count, count) > 0 && apart(count, m_used->first) >= 0)
        return m_used->second + (*m_told - m_used->second) * apart(count, m_used->first) / apart(m_count, m_used->first);
    return *m_told + apart(count, m_count) / hz();
}

void EventReader::resumed(double t)
{
    m_latest = std::max(m_latest, t);
    m_clock.stopped();
    m_when.reset();
}

bool EventReader::open(Memory &memory)
{
    m_open = false;
    const auto channels = readRtt(memory, m_source.rtt);
    if (!channels)
        return false;
    for (size_t i = 0; i < channels->up.size() && i < channels->down.size(); i++) {
        const auto &up = channels->up[i], &down = channels->down[i];
        if (up.name != "SysView" || down.name != "SysView" || !up.size || !down.size)
            continue;
        m_up = up;
        m_down = down;
        const uint32_t written = memory.read32(up.written());
        if (written >= up.size)
            return false;
        // The firmware only ever adds whole events, so one starts here.
        memory.write32(up.written() + 4, written);
        *this = [&] {
            EventReader fresh(m_source);
            fresh.m_up = up;
            fresh.m_down = down;
            fresh.m_offset = fresh.m_acknowledged = fresh.m_written = written;
            fresh.m_open = true;
            if (m_source.dropCount)
                fresh.m_decoder.setDropped(memory.read32(m_source.dropCount));
            return fresh;
        }();
        askToStart(memory);
        return true;
    }
    return false;
}

void EventReader::askToStart(Memory &memory)
{
    try {
        rttPut(memory, m_down, {&kStart, 1});
    } catch (const RttChanged &) {
        m_open = false;
    }
}

void EventReader::askToStop(Memory &memory)
{
    if (!m_open)
        return;
    m_open = false;
    try {
        rttPut(memory, m_down, {&kStop, 1});
    } catch (const RttChanged &) { } // then it is not recording either
}

std::vector<EventReader::Range> EventReader::reads(uint32_t most)
{
    std::vector<Range> all;
    uint32_t from = m_offset;
    while (from != m_written && most > 0) {
        const uint32_t count = std::min(most, (m_written > from ? m_written : m_up.size) - from);
        all.push_back({m_up.data + from, count});
        most -= count;
        from = (from + count) % m_up.size;
    }
    return all;
}

std::optional<Memory::Op> EventReader::acknowledge() const
{
    if (m_acknowledged == m_offset)
        return std::nullopt;
    Memory::Op op{m_up.written() + 4};
    op.write = true;
    op.value = m_offset;
    return op;
}

void EventReader::addStatus(std::vector<Memory::Op> &ops) const
{
    ops.push_back({m_up.descriptor + 4, 4});
    ops.push_back({m_source.lastTime});
    ops.push_back({m_up.written()});
}

bool EventReader::finish(std::span<const uint8_t> data, const uint32_t *status, uint32_t now, double began, double t, double hz, std::vector<TargetEvent> &out)
{
    const uint32_t acknowledged = m_offset; // that was written before this round's reads
    m_acknowledged = acknowledged;
    const size_t before = m_waiting.size();
    try {
        m_decoder.feed(data, m_waiting);
    } catch (const std::runtime_error &) {
        return false;
    }
    m_any = m_any || !data.empty();
    m_offset = uint32_t((m_offset + data.size()) % m_up.size);

    // At the end of what was written, the decoder's last event is the one that the firmware
    // gives the time of.
    m_other = m_other || hz <= 0 || m_doubts > 20 + m_fits;
    if (m_first)
        m_beganBefore = began;
    if (caughtUp() && m_any && m_when) {
        m_clock.setNominal(m_decoder.frequency());
        m_clock.saw(m_decoder.corrected(), m_when->first, m_when->second);
        m_when.reset();
    }
    if (!m_other && caughtUp() && m_lastTime && m_any) {
        if (!m_decoder.whole())
            return false;
        const uint32_t shift = *m_lastTime - m_decoder.clock();
        if (m_shift ? shift == *m_shift : m_candidate == shift) {
            m_shift = shift;
            m_mismatches = 0;
        } else if (++m_mismatches > 5) {
            return false;
        }
        m_candidate = shift;
    }

    // `t` is when `now` was.
    if (m_other) {
        if (m_clock.ready()) {
            for (auto &e : m_waiting) {
                e.time = m_latest = std::max(m_latest, m_clock.at(e.cycles));
                m_clock.used(e.cycles, e.time);
                out.push_back(std::move(e));
            }
            m_waiting.clear();
        }
    } else if (m_shift && m_doubts < m_fits) { // else it takes a moment to see which clock it is
        for (auto &e : m_waiting) {
            e.cycles += *m_shift;
            e.time = std::max(m_latest, t + double(int32_t(e.cycles - now)) / hz);
            m_latest = e.time;
            out.push_back(std::move(e));
        }
        m_waiting.clear();
    }
    if (m_waiting.size() > kMostWaiting) {
        m_waiting.erase(m_waiting.begin(), m_waiting.begin() + ptrdiff_t(std::max(before, kMostWaiting / 2)));
    }

    if (status[0] != m_up.data || status[1] != m_up.size || status[2] >= m_up.size || status[5] >= m_up.size || status[3] != acknowledged)
        return false;
    // Only if no event came in between do these belong together.
    m_lastTime = status[2] == status[5] ? std::optional(status[4]) : std::nullopt;
    if (!m_first && status[2] != m_written && m_lastTime) // it is from this round
        now - *m_lastTime <= now - m_before ? m_fits++ : m_doubts++;
    if (status[2] != m_written)
        m_when = std::pair(m_beganBefore, t);
    m_beganBefore = began;
    m_written = status[2];
    m_before = now;
    m_first = false;
    return true;
}

} // namespace probe
