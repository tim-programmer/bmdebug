// Helpers shared by both ends of the GDB remote protocol.
#pragma once
#include "probe/memory.h"

#include <charconv>
#include <stdexcept>
#include <string>
#include <string_view>

namespace probe::rsp {

inline std::string hex(std::span<const uint8_t> data)
{
    static const char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(2 * data.size());
    for (const uint8_t b : data) {
        s += digits[b >> 4];
        s += digits[b & 15];
    }
    return s;
}

inline std::string hex(const std::string &text) { return hex({reinterpret_cast<const uint8_t *>(text.data()), text.size()}); }

inline Bytes unhex(std::string_view s)
{
    Bytes out(s.size() / 2);
    for (size_t i = 0; i < out.size(); i++)
        if (std::from_chars(&s[2 * i], &s[2 * i] + 2, out[i], 16).ptr != &s[2 * i] + 2)
            throw std::runtime_error("bad hex in a GDB packet");
    return out;
}

// Wraps a payload up for sending.
inline std::string frame(std::string_view payload)
{
    std::string out = "$";
    uint8_t sum = 0;
    for (char c : payload) {
        if (c == '$' || c == '#' || c == '}' || c == '*') {
            out += '}';
            sum = uint8_t(sum + '}');
            c = char(c ^ 0x20);
        }
        out += c;
        sum = uint8_t(sum + uint8_t(c));
    }
    return out + '#' + hex({&sum, 1});
}

enum class Parse { Packet, Corrupt, Incomplete };

// Takes the packet off the front of `buffer`, which must start with its '$'.
inline Parse unframe(std::string &buffer, std::string &payload)
{
    const size_t end = buffer.find('#');
    if (end == std::string::npos || buffer.size() < end + 3)
        return Parse::Incomplete;
    payload.clear();
    uint8_t sum = 0;
    for (size_t i = 1; i < end; i++) {
        const char c = buffer[i];
        sum = uint8_t(sum + uint8_t(c));
        if (c == '}' && i + 1 < end) {
            i++;
            sum = uint8_t(sum + uint8_t(buffer[i]));
            payload += char(buffer[i] ^ 0x20);
        } else if (c == '*' && i + 1 < end && !payload.empty()) { // run-length encoding
            i++;
            sum = uint8_t(sum + uint8_t(buffer[i]));
            payload.append(size_t(std::max(0, buffer[i] - 29)), payload.back());
        } else {
            payload += c;
        }
    }
    uint8_t expected = 0;
    std::from_chars(&buffer[end + 1], &buffer[end + 1] + 2, expected, 16);
    buffer.erase(0, end + 3);
    return sum == expected ? Parse::Packet : Parse::Corrupt;
}

} // namespace probe::rsp
