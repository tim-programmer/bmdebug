#include "probe/saved_context.h"

#include <cstring>
#include <vector>

namespace probe {
namespace {

std::vector<uint32_t> readWords(Memory &memory, uint32_t address, size_t count)
{
    const auto bytes = memory.readBytes(address, uint32_t(count * 4));
    std::vector<uint32_t> words(count);
    std::memcpy(words.data(), bytes.data(), count * 4);
    return words;
}

// Returns to thread mode, on the process stack.
bool isExceptionReturn(uint32_t w) { return w >= 0xFFFFFF80 && (w & 0xE) == 0xC; }

// Where things are, in words from the stack pointer. The chip's own frame comes last, after
// S16-S31 if the task used the FPU.
struct Layout {
    int exceptionReturn, r4, frame;
};
constexpr Layout kLayouts[] = {
    {1, 2, 10},  // ARMv8-M: PSPLIM, LR, R4-R11
    {2, 3, 11},  // the same with TrustZone: secure context first
    {5, 6, 14},  // both of these with four words for pointer authentication
    {6, 7, 15},
    {8, 0, 9},   // Cortex-M4F and M7: R4-R11, LR
    {0, 1, 9},   // Cortex-M0 since V11, and ThreadX: LR, R4-R11
    {-1, 0, 8},  // Cortex-M3, and M0 before: R4-R11
};

} // namespace

std::optional<std::map<uint8_t, uint32_t>> readSavedRegisters(Memory &memory, uint32_t sp)
{
    if (sp & 3)
        return std::nullopt;
    const auto saved = readWords(memory, sp, 16); // the least that any of them takes
    for (const Layout &l : kLayouts) {
        if (l.exceptionReturn >= 0 && !isExceptionReturn(saved[size_t(l.exceptionReturn)]))
            continue;
        const bool fpu = l.exceptionReturn >= 0 && !(saved[size_t(l.exceptionReturn)] & 0x10);
        const bool threadX = fpu && l.exceptionReturn == 0; // LR, S16-S31, R4-R11
        const uint32_t high = threadX ? sp + 4 : sp + 4 * uint32_t(l.frame), frame = sp + 4 * uint32_t(l.frame) + (fpu ? 64 : 0);
        std::vector<uint32_t> f, low(saved.begin() + l.r4, saved.begin() + l.r4 + 8);
        try {
            f = readWords(memory, frame, fpu ? 26 : 8);
            if (threadX)
                low = readWords(memory, high + 64, 8);
        } catch (const std::exception &) { // beyond the end of the memory
            memory.clearErrors();
            continue;
        }
        const uint32_t pc = f[6], xpsr = f[7];
        // Thumb code, not in an exception, and nothing in the bits that are always 0. Bit 20 can
        // be set on ARMv8-M: secure code that uses the FPU.
        if (!(xpsr & 1 << 24) || (xpsr & 0x00E001FF) || (pc & 1) || pc == 0 || pc >= 0xE0000000)
            continue;
        std::map<uint8_t, uint32_t> r;
        for (uint8_t i = 0; i < 4; i++)
            r[i] = f[i];
        for (uint8_t i = 0; i < 8; i++)
            r[uint8_t(4 + i)] = low[i];
        r[12] = f[4];
        r[14] = f[5];
        r[15] = pc;
        r[16] = xpsr & ~(1u << 9 | 1u << 20);
        r[13] = r[18] = frame + (fpu ? 104 : 32) + (xpsr & 1 << 9 ? 4 : 0); // that bit: aligned to 8
        r[20] = (fpu ? 6u : 2u) << 24;                                      // CONTROL
        if (fpu) {
            const auto s = readWords(memory, high, 16);
            for (uint8_t i = 0; i < 16; i++) {
                r[uint8_t(64 + i)] = f[size_t(8 + i)];
                r[uint8_t(80 + i)] = s[i];
            }
            r[33] = f[24];
        }
        return r;
    }
    return std::nullopt;
}

} // namespace probe
