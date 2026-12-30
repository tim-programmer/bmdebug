#include "probe/code_exits.h"

#include <algorithm>

namespace probe {
namespace {

// The lowest `bits` of v as a signed number.
int32_t extended(uint32_t v, int bits) { return int32_t(v << (32 - bits)) >> (32 - bits); }

} // namespace

std::optional<std::vector<uint32_t>> codeExits(uint32_t start, std::span<const uint8_t> code)
{
    std::vector<uint32_t> exits;
    const uint32_t end = start + uint32_t(code.size());
    const auto to = [&](uint32_t address) {
        if ((address < start || address >= end) && std::find(exits.begin(), exits.end(), address) == exits.end())
            exits.push_back(address);
    };
    const auto half = [&](size_t i) { return uint32_t(code[i] | code[i + 1] << 8); };
    size_t i = 0;
    while (i + 2 <= code.size()) {
        const uint32_t pc = start + uint32_t(i) + 4, a = half(i);
        i += 2;
        if (a >> 11 < 0x1D) { // 16 bits
            if (a >> 12 == 0xD) {
                if ((a >> 8 & 0xF) >= 0xE) // UDF, SVC
                    return std::nullopt;
                to(pc + uint32_t(extended(a & 0xFF, 8) * 2));
            } else if (a >> 11 == 0x1C) { // B
                to(pc + uint32_t(extended(a & 0x7FF, 11) * 2));
            } else if ((a & 0xF500) == 0xB100) { // CBZ, CBNZ
                to(pc + (a >> 9 & 1) * 64 + (a >> 3 & 31) * 2);
            } else if ((a & 0xFF00) == 0x4700 || (a & 0xFF00) == 0xBD00 || (a & 0xFF00) == 0xBE00) { // BX, BLX, POP to PC, BKPT
                return std::nullopt;
            } else if (((a & 0xFF00) == 0x4400 || (a & 0xFF00) == 0x4600) && (a & 0x87) == 0x87) { // ADD, MOV to PC
                return std::nullopt;
            }
            continue;
        }
        if (i + 2 > code.size()) // cut in half
            return std::nullopt;
        const uint32_t b = half(i);
        i += 2;
        if ((a & 0xF800) == 0xF000 && (b & 0x8000)) {
            const uint32_t s = a >> 10 & 1, j1 = b >> 13 & 1, j2 = b >> 11 & 1;
            if ((b & 0x1000)) { // B.W and BL
                const uint32_t i1 = !(j1 ^ s), i2 = !(j2 ^ s);
                to(pc + uint32_t(extended(s << 24 | i1 << 23 | i2 << 22 | (a & 0x3FF) << 12 | (b & 0x7FF) << 1, 25)));
            } else if (b & 0x4000) { // BLX, and the loops of ARMv8.1-M
                return std::nullopt;
            } else if ((a >> 6 & 0xE) != 0xE) { // a condition
                to(pc + uint32_t(extended(s << 20 | j2 << 19 | j1 << 18 | (a & 0x3F) << 12 | (b & 0x7FF) << 1, 21)));
            } else if (a != 0xF3BF && a != 0xF3AF && a != 0xF3EF && (a & 0xFFE0) != 0xF380) { // all but barriers, hints, MRS and MSR
                return std::nullopt;
            }
        } else if ((a & 0xFF70) == 0xF850 && b >> 12 == 15) { // LDR to PC
            return std::nullopt;
        } else if ((a & 0xFE50) == 0xE810 && (b & 0x8000)) { // LDM to PC
            return std::nullopt;
        } else if ((a & 0xFFF0) == 0xE8D0 && (b & 0xFFE0) == 0xF000) { // TBB, TBH
            return std::nullopt;
        }
    }
    if (i != code.size())
        return std::nullopt;
    to(end);
    return exits;
}

} // namespace probe
