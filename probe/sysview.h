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
    bool started() const { return m_ramBase.has_value(); }
    void setDropped(uint32_t count) { m_dropped = count; } // so far, by the firmware's count
    uint32_t frequency() const { return m_frequency; } // of the time stamps, as the firmware says

private:
    std::vector<uint8_t> m_rest;
    uint32_t m_clock = 0, m_frequency = 0;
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
    // `now` is the cycle count right after the status, at time `t`. Adds to `out` what has a time.
    // Returns false if the buffer was set up again or does not add up: then open() it again.
    bool finish(std::span<const uint8_t> data, const uint32_t *status, uint32_t now, double t, double hz, std::vector<TargetEvent> &out);
    // Whether the firmware should be asked to start once more, as it has not said a word.
    bool silent() const { return m_open && !m_decoder.started(); }
    void askToStart(Memory &memory);
    bool caughtUp() const { return m_offset == m_written; }
    // The time stamps are not from the cycle counter, so there is no telling when things were.
    bool otherClock() const { return m_doubts > 20 + m_fits; }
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
    std::vector<TargetEvent> m_waiting; // without a time so far
};

} // namespace probe
