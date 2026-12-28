// Streams that the firmware writes to a ring buffer: our own format (target/bmd_stream.h,
// docs/block-capture.md) and SEGGER RTT.
#pragma once
#include "probe/memory.h"
#include "probe/variables.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace probe {

struct StreamSource {
    enum class Kind { Bmd, Rtt };
    Kind kind = Kind::Bmd;
    std::string name;
    uint32_t address = 0; // the bmd_stream_t, or the RTT control block
    uint32_t buffer = 0;  // RTT up-buffer number
    std::string format;   // RTT only; empty: taken from the buffer's name
    bool operator==(const StreamSource &) const = default;
};

std::vector<StreamSource> findStreams(const Program &program);

// Parses a J-Scope style description of a frame, such as "i2i2" or "JScope_t4f4u2".
std::optional<std::vector<Type>> parseFormat(std::string_view text);

// Gives each frame a time on the same time line as everything else. It is only ever told
// how many frames existed at some moment, which lags by up to a block, so it follows the
// earliest sightings and works out the true frame rate as it goes.
class FrameClock {
public:
    // At time `t`, the frame count had just been seen to change to `frames`.
    // `next` is the first frame not yet timed; frames before it keep their time.
    void observe(double t, uint64_t frames, uint64_t next);
    bool ready() const { return m_period > 0; }
    double time(uint64_t frame) const { return m_baseTime + (double(frame) - double(m_baseFrame)) * m_period; }
    double rate() const { return m_period > 0 ? 1 / m_period : 0; }
    // Frames that must have gone missing, or a pause, since the last call.
    double takeJump() { return std::exchange(m_jump, 0.0); }

private:
    double m_period = 0, m_measured = 0, m_trim = 0;
    double m_baseTime = 0, m_jump = 0;
    uint64_t m_baseFrame = 0;
    // Measuring.
    std::optional<double> m_firstTime;
    uint64_t m_firstFrame = 0;
    int m_seen = 0;
    // Tracking.
    double m_windowStart = 0, m_earliest = 0;
};

// Follows one stream. Each round: reads() says what to fetch, along with status(), and
// finish() turns the results into frames.
class StreamReader {
public:
    explicit StreamReader(StreamSource source) : m_source(std::move(source)) { }

    // Reads the stream's description. Returns false if the firmware has not set it up
    // yet, and throws if it makes no sense.
    bool open(Memory &mem);
    bool isOpen() const { return m_open; }

    const std::vector<Type> &channels() const { return m_channels; }
    double nominalRate() const { return m_nominal; }
    double rate() const { return m_clock.rate(); }
    uint64_t lost() const { return m_lost; }
    // RTT only: the buffer has been almost full, so the firmware is probably dropping data.
    bool overrun() const { return m_overrun; }

    struct Range {
        uint32_t address, bytes;
    };
    // New data, at most `maxBytes`, as one or two stretches of memory.
    std::vector<Range> reads(uint32_t maxBytes);
    // Tells the target what has been read. RTT only: our own format needs no writes.
    std::optional<Memory::Op> acknowledge();
    // To be read after the data. The words go to finish().
    Memory::Op status() const;
    // `data` holds the bytes asked for by reads(). Appends rows of time and channel values
    // to `rows`; a row of NaN marks missing frames. Returns false if the target started
    // over: then call open() again.
    bool finish(const std::vector<uint8_t> &data, const uint32_t *status, double t, std::vector<double> &rows);

private:
    StreamSource m_source;
    bool m_open = false;
    std::vector<Type> m_channels;
    uint32_t m_frameSize = 0, m_data = 0;
    uint32_t m_ringBytes = 0;
    uint32_t m_capacity = 0, m_maxBlock = 0; // frames, Bmd only
    uint32_t m_descriptor = 0;               // Rtt only
    double m_nominal = 0;
    FrameClock m_clock;

    uint32_t m_lastStatus = 0;    // `written`, or WrOff
    uint32_t m_acknowledged = 0;  // RdOff as the target has it
    uint32_t m_offset = 0;        // of frame m_next in the ring, in bytes
    uint64_t m_total = 0;         // Bmd: frames, Rtt: bytes; counted from open()
    uint64_t m_next = 0;          // first frame not read yet
    uint32_t m_pending = 0;       // frames asked for by reads()
    uint64_t m_lost = 0;
    bool m_break = false, m_overrun = false;
};

} // namespace probe
