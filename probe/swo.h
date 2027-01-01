// What the chip sends by itself through its SWO pin: text of the firmware, samples of the program
// counter and the interrupts it takes. Packets are as in the ARMv7-M Architecture Reference Manual, appendix D4.
#pragma once
#include "probe/dap_link.h"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace probe {

// The end of the pin that is in the probe.
class SwoPort {
public:
    virtual ~SwoPort() = default;
    // Returns the speed it really uses, in bits per second. Throws if it can't do this one.
    virtual uint32_t start(uint32_t baud) = 0;
    virtual void stop() = 0;
    struct Data {
        Bytes bytes;
        bool lost = false; // some are missing before or within these
    };
    virtual Data read() = 0; // what there is, which can be nothing
};
// Null if the probe can't receive any.
std::unique_ptr<SwoPort> swoPort(DapLink &link);

struct SwoItem {
    enum class Kind : uint8_t {
        Text,     // `value`: 1, 2 or 4 bytes (`size`) that the firmware wrote to the stimulus port `id`
        Pc,       // `value`: a sample of the program counter
        Asleep,   // instead of one
        Enter, Exit, Return, // interrupt `id`, by exception number. Return: goes on with this one, 0 for none
        Write,    // `value`: what was written (`size` bytes) to the variable that watchpoint `id` is set to
        Overflow, // the chip had more to say than the pin can carry
        Lost,     // bytes went missing on the way
    };
    Kind kind = Kind::Text;
    uint8_t size = 0;
    uint32_t id = 0, value = 0;
    uint64_t cycles = 0; // since the decoder began, as far as the chip told
};

// Turns bytes into items. They can be cut off anywhere; the rest comes with the next ones.
class SwoDecoder {
public:
    // Items are only added once the time stamp behind them has come.
    void feed(std::span<const uint8_t> bytes, std::vector<SwoItem> &out);
    void lost(); // before the next bytes. Goes on at the next synchronisation
    uint64_t cycles() const { return m_cycles; }
    uint64_t skipped() const { return m_skipped; } // bytes that made no sense

private:
    std::vector<uint8_t> m_rest;
    std::vector<SwoItem> m_waiting; // for their time
    uint64_t m_cycles = 0, m_skipped = 0;
    unsigned m_zeros = 0;
    bool m_searching = false; // for a synchronisation packet
};

struct SwoConfig {
    struct Traced {
        uint32_t address, size; // 1, 2 or 4 aligned bytes
        bool operator==(const Traced &) const = default;
    };
    static constexpr size_t kMostTraced = 4; // as many as there are watchpoints, or fewer
    uint32_t baud = 4'000'000;
    bool text = true, profile = false, interrupts = false;
    // To route the trace clock and the pin. Empty: as is known for this chip, if it is.
    std::vector<std::pair<uint32_t, uint32_t>> writes = {};
    uint32_t traceHz = 0; // 0: as is known for this chip, or else the core's clock
    std::vector<Traced> traced = {}; // every write to these
    bool operator==(const SwoConfig &) const = default;
};
// "0x40000268 = 0x0", one to a line, with # for comments. Throws std::runtime_error that names a line that is wrong.
std::vector<std::pair<uint32_t, uint32_t>> parseWrites(const std::string &text);

// The chip's side of it. Changes debug registers, and those that route the pin.
class SwoSetup {
public:
    // Returns what was set up, for the log. Throws if it can't be.
    std::string apply(Memory &memory, const SwoConfig &config, uint32_t baud, double coreHz);
    void undo(Memory &memory); // only the sending is switched off. The pin stays as it is
    // Takes samples at another interval from now on. At an even pace they would always catch code that runs as
    // evenly, such as a timer's interrupt, at the same few places. Call it every few milliseconds.
    void vary(Memory &memory);
    double samples() const { return m_samples; } // of the program counter, per second
    // How many samples to take for the speed: cycles between two, and DWT_CTRL's bits for that.
    static std::pair<uint32_t, uint32_t> interval(double coreHz, uint32_t baud, bool interrupts);

private:
    double m_samples = 0;
    uint32_t m_control = 0, m_first = 0, m_turn = 0; // DWT_CTRL without the interval, and the shortest one
};

} // namespace probe
