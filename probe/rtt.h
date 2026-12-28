// Text and other bytes through SEGGER RTT, in both directions. For numbers to plot see stream.h.
#pragma once
#include "probe/memory.h"

#include <optional>
#include <string>
#include <vector>

namespace probe {

struct RttBuffer {
    std::string name;
    uint32_t descriptor = 0, data = 0, size = 0;
    uint32_t written() const { return descriptor + 12; } // the address of WrOff. RdOff follows
    bool operator==(const RttBuffer &) const = default;
};
struct RttChannels {
    std::vector<RttBuffer> up, down; // to and from the host. A size of 0 is one not in use
    bool operator==(const RttChannels &) const = default;
};

// The firmware has set the buffers up again in another way, for instance after a reset.
class RttChanged : public std::runtime_error {
public:
    RttChanged() : std::runtime_error("the RTT buffer has changed") { }
};

constexpr uint32_t kRttMagic = 0x47474553; // "SEGG", the first word of the control block

// The buffers of the control block at that address, or none if the firmware has not set it up yet.
std::optional<RttChannels> readRtt(Memory &memory, uint32_t address);
// Takes everything out of an up-buffer. Throws RttChanged if the buffer is not what it was.
Bytes rttTake(Memory &memory, const RttBuffer &buffer);
// What an up-buffer still holds, taken out or not. Changes nothing. It may begin in mid-line.
Bytes rttKept(Memory &memory, const RttBuffer &buffer);
// Puts as much into a down-buffer as there is room for, and returns how much that was.
size_t rttPut(Memory &memory, const RttBuffer &buffer, std::span<const uint8_t> data);

// Takes the terminal's control codes out of the text: colours, and SEGGER's virtual terminals.
class RttFilter {
public:
    struct Result {
        Bytes text;
        bool cleared = false; // the firmware asked for an empty screen, before this text
    };
    Result feed(std::span<const uint8_t> data);
    void reset() { *this = {}; }

private:
    enum class State { Text, Terminal, Escape, Sequence } m_state = State::Text;
    std::string m_sequence;
};

} // namespace probe
