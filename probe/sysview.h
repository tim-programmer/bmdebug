// Events that the firmware records with SEGGER SystemView: tasks, interrupts, marks and messages.
// Written from the description of the format in the comments of SEGGER_SYSVIEW.c.
#pragma once
#include "probe/rtt.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace probe {

struct TargetEvent {
    enum class Kind : uint8_t {
        Lost,         // `value` events are missing before this, or an unknown number if 0
        Started,      // the recording begins. What was known before may be out of date
        InterruptEnter, InterruptExit, // `id`: exception number, so 16 and up are the chip's own
        InterruptToScheduler,          // the same as InterruptExit, but the kernel goes on from here
        TaskRuns, TaskStops, TaskReady, TaskWaits, // `id`: address of its control block
        TaskNamed,    // `text`, with priority `value`
        TaskEnded,
        Idle,
        TimerEnter, TimerExit, // a software timer's function. `id`: its address
        Mark, MarkStart, MarkStop, MarkNamed,
        InterruptNamed,
        Message,      // `value`: 0 for a message, 1 for a warning, 2 for an error
        Threads,      // whatever is no interrupt goes on, which is all that SWO tells
        Paused, Resumed, // not from the firmware: the core was halted
    };
    Kind kind = Kind::Lost;
    uint32_t id = 0, value = 0;
    uint32_t cycles = 0; // by the firmware's time stamps, which wrap
    double time = 0;     // on the time line of the samples
    std::string text = {};
};

// Turns bytes into events. They can be cut off anywhere; the rest comes with the next ones.
class SysviewDecoder {
public:
    // Throws std::runtime_error if this cannot be right. Then nothing more can be made of it.
    void feed(std::span<const uint8_t> bytes, std::vector<TargetEvent> &out);
    bool whole() const { return m_rest.empty(); } // no event is cut off
    // Time of the last event, relative to the first bytes. Wraps.
    uint32_t clock() const { return m_clock; }
    uint32_t corrected() const { return m_when; } // the same, but never a tick too old: see correct()
    bool started() const { return m_ramBase.has_value(); }
    void setDropped(uint32_t count) { m_dropped = count; } // so far, by the firmware's count
    uint32_t frequency() const { return m_frequency; } // of the time stamps, as the firmware says

private:
    std::vector<uint8_t> m_rest;
    void correct(bool tickBegins, bool anew);
    uint32_t m_clock = 0, m_frequency = 0;
    uint32_t m_when = 0, m_tick = 0, m_newTick = 0; // m_tick: how far apart ticks are, 0: not known
    uint32_t m_firstTick = 0, m_ticks = 0;          // what its mean is taken from
    bool m_measured = false, m_added = false;       // m_tick is from many of them; m_when is not m_clock
    std::optional<uint32_t> m_lastTick;
    std::optional<uint32_t> m_ramBase; // is taken off addresses to make them short
    uint32_t m_shift = 0, m_dropped = 0;
};

// A message with its numbers put in, as printf() does. Never reads more than there are.
std::string formatMessage(std::string_view format, std::span<const uint32_t> values);

struct EventSource {
    uint32_t rtt = 0;      // the control block
    uint32_t lastTime = 0; // _SYSVIEW_Globals.LastTxTimeStamp: the time of the last event in the buffer
    uint32_t dropCount = 0; // _SYSVIEW_Globals.DropCount
    bool operator==(const EventSource &) const = default;
};

// Tells when things were by a clock of the firmware that cannot be read, such as one made of SysTick and
// a count of ticks. All that is known is between which two moments something was recorded. That narrows down
// how the two clocks relate, while the time from one event to the next stays as exact as the firmware's.
class ForeignClock {
public:
    explicit ForeignClock(double nominal = 0) : m_nominal(nominal) { } // per second, 0: not known
    void setNominal(double hz);
    // When its count was `count`, it was between `from` and `to`. Counts wrap, and must not be older than the last one
    // by more than half of that.
    void saw(uint32_t count, double from, double to);
    bool ready() const { return m_told.has_value(); } // takes a moment
    double at(uint32_t count) const;
    // The last time that was made use of. What comes next goes on from there, or it could seem to be earlier
    // once more is known, and to take no time at all.
    void used(uint32_t count, double time) { m_used = {count, time}; }
    double hz() const { return (m_measured > 0 ? m_measured : m_nominal) * m_trim; }
    void stopped(); // and goes on now, so how it relates to ours is open again

private:
    struct Sight {
        double count, from, to;
    };
    static constexpr double kAnyRate = 1e10;
    double m_nominal, m_measured = 0, m_lastRate = 0;
    double m_least = 0, m_most = kAnyRate; // what it can be, since m_first
    bool m_known = false;
    uint32_t m_count = 0;
    double m_total = 0, m_time = 0; // both of m_count
    std::optional<std::pair<uint32_t, double>> m_used;
    std::optional<double> m_told; // m_time as at() has it, which goes after it slowly
    int m_sights = 0;
    double m_trim = 1; // for its rate, by how m_time had to be corrected lately:
    void startWindow(double t)
    {
        m_since = t;
        m_seen = 0;
        m_correction = 0;
        m_soonest = 1e9;
    }
    double m_since = 0, m_correction = 0, m_soonest = 1e9;
    int m_seen = 0, m_windows = 0;
    std::optional<Sight> m_first, m_before; // since it is steady, and the one that its rate was last taken from
};

// Follows the events along with other reading. Each round: acknowledge(), reads() and status()
// say what to do, in this order, and finish() takes the results.
class EventReader {
public:
    static constexpr size_t kStatusWords = 6;

    explicit EventReader(const EventSource &source) : m_source(source) { }
    // Finds the buffer, drops what is in it and asks the firmware to start. Returns false if
    // there is none so far.
    bool open(Memory &memory);
    bool isOpen() const { return m_open; }
    void close() { m_open = false; }
    void askToStop(Memory &memory); // it does so with its next event

    struct Range {
        uint32_t address, bytes;
    };
    std::vector<Range> reads(uint32_t most);
    std::optional<Memory::Op> acknowledge() const;
    void addStatus(std::vector<Memory::Op> &ops) const; // kStatusWords words
    // `now` is the cycle count right after the status, at time `t`, and `began` was before the status was read. With no
    // cycle counter, `hz` is 0. Adds to `out` what has a time.
    // Returns false if the buffer was set up again or does not add up: then open() it again.
    bool finish(std::span<const uint8_t> data, const uint32_t *status, uint32_t now, double began, double t, double hz, std::vector<TargetEvent> &out);
    // Whether the firmware should be asked to start once more, as it has not said a word.
    bool silent() const { return m_open && !m_decoder.started(); }
    void askToStart(Memory &memory);
    bool caughtUp() const { return m_offset == m_written; }
    // The time stamps are not from the cycle counter, so when things were is less exact.
    bool otherClock() const { return m_other; }
    void resumed(double t); // the core was halted until now, and maybe the clock with it
    uint32_t bufferSize() const { return m_up.size; }

private:
    EventSource m_source;
    bool m_open = false;
    RttBuffer m_up, m_down;
    uint32_t m_offset = 0, m_acknowledged = 0; // read so far, and what the firmware knows of that
    uint32_t m_written = 0;
    std::optional<uint32_t> m_lastTime;  // of the event that ends at m_written
    SysviewDecoder m_decoder;
    bool m_any = false; // there was an event
    std::optional<uint32_t> m_shift, m_candidate; // from the decoder's clock to the cycle counter
    int m_mismatches = 0, m_fits = 0, m_doubts = 0;
    uint32_t m_before = 0; // cycle count of the last round
    bool m_first = true;
    double m_latest = 0;
    bool m_other = false;
    ForeignClock m_clock;
    double m_beganBefore = 0;
    std::optional<std::pair<double, double>> m_when; // when the event that ends at m_written was recorded
    std::vector<TargetEvent> m_waiting; // without a time so far
};

} // namespace probe
