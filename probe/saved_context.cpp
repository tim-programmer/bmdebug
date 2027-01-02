#include "probe/saved_context.h"
#include "probe/run_control.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>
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

using Registers = std::map<uint8_t, uint32_t>;

// From the chip's own frame. S16-S31 are at `high` if the FPU was in use.
std::optional<Registers> fromFrame(Memory &memory, uint32_t frame, bool fpu, uint32_t lowAt, uint32_t highAt)
{
    std::vector<uint32_t> f, low, high;
    try {
        f = readWords(memory, frame, fpu ? 26 : 8);
        low = readWords(memory, lowAt, 8);
        if (fpu)
            high = readWords(memory, highAt, 16);
    } catch (const std::exception &) { // beyond the end of the memory
        memory.clearErrors();
        return std::nullopt;
    }
    const uint32_t pc = f[6], xpsr = f[7];
    // Thumb code, not in an exception, and nothing in the bits that are always 0. Bit 20 can
    // be set on ARMv8-M: secure code that uses the FPU.
    if (!(xpsr & 1 << 24) || (xpsr & 0x00E001FF) || (pc & 1) || pc == 0 || pc >= 0xE0000000)
        return std::nullopt;
    Registers r;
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
        for (uint8_t i = 0; i < 16; i++) {
            r[uint8_t(64 + i)] = f[size_t(8 + i)];
            r[uint8_t(80 + i)] = high[i];
        }
        r[33] = f[24];
    }
    return r;
}

// The program counter, and X1 to X31.
std::optional<Registers> ofEspressif(Memory &memory, uint32_t sp)
{
    constexpr uint32_t kSize = 128;
    if (sp & 15)
        return std::nullopt;
    const auto saved = readWords(memory, sp, 32);
    const uint32_t pc = saved[0];
    if ((pc & 1) || !((pc >= 0x40000000 && pc < 0x40880000) || (pc >= 0x42000000 && pc < 0x43000000)))
        return std::nullopt;
    Registers r{{uint8_t(0), 0u}};
    for (uint8_t i = 1; i < 32; i++)
        if (i != 3)
            r[i] = saved[i];
    if (saved[2] <= sp || saved[2] > sp + 2 * kSize) // it was not put there, which is only for debuggers
        r[2] = sp + kSize;
    r[RunControl::kRiscvPc] = pc;
    return r;
}

// The program counter, X1, X5 to X31, how deep it is in critical sections, and mstatus. V11.3 has the latter before X1, and V10.4 has no depth.
std::optional<Registers> ofRiscvPort(Memory &memory, uint32_t sp)
{
    if (sp & 3)
        return std::nullopt;
    const auto saved = readWords(memory, sp, 31);
    const auto isStatus = [](uint32_t w) { return (w & 0x1800) == 0x1800 && w < 0x8000; }; // of a task in machine mode, and no address
    const size_t status = isStatus(saved[1]) && saved[30] < 0x100 ? 1 : isStatus(saved[29]) ? 29 : 30;
    if ((saved[0] & 1) || !saved[0] || !isStatus(saved[status]))
        return std::nullopt;
    Registers r{{uint8_t(0), 0u}, {uint8_t(2), sp + (status == 29 ? 120 : 124)}, {RunControl::kRiscvPc, saved[0]}, {uint8_t(RunControl::Csr::Mstatus), saved[status]}};
    size_t next = status == 1 ? 2 : 1;
    r[1] = saved[next++];
    for (uint8_t i = 5; i < 32; i++)
        r[i] = saved[next++];
    return r;
}

} // namespace

std::optional<Registers> readSavedRegisters(Memory &memory, uint32_t sp)
{
    if (sp & 3)
        return std::nullopt;
    const auto saved = readWords(memory, sp, 16); // the least that any of them takes
    for (const Layout &l : kLayouts) {
        if (l.exceptionReturn >= 0 && !isExceptionReturn(saved[size_t(l.exceptionReturn)]))
            continue;
        const bool fpu = l.exceptionReturn >= 0 && !(saved[size_t(l.exceptionReturn)] & 0x10);
        const bool threadX = fpu && l.exceptionReturn == 0; // LR, S16-S31, R4-R11
        const uint32_t end = sp + 4 * uint32_t(l.frame), low = sp + 4 * uint32_t(l.r4);
        if (auto r = fromFrame(memory, end + (fpu ? 64 : 0), fpu, threadX ? low + 64 : low, threadX ? sp + 4 : end))
            return r;
    }
    return std::nullopt;
}

std::optional<Registers> readSavedRegisters(Memory &memory, const SavedContext &saved)
{
    const uint32_t sp = memory.read32(saved.pointer);
    if (saved.order == SavedContext::Order::Stack)
        return readSavedRegisters(memory, sp);
    if (saved.order == SavedContext::Order::Espressif)
        return ofEspressif(memory, sp);
    if (saved.order == SavedContext::Order::Riscv)
        return ofRiscvPort(memory, sp);
    if (sp & 3)
        return std::nullopt;
    const bool fpu = saved.returnByte && !(memory.readBytes(saved.returnByte, 1).at(0) & 0x10);
    if (saved.order == SavedContext::Order::Zephyr)
        return fromFrame(memory, sp, fpu, saved.low, saved.high);
    return fromFrame(memory, sp + (fpu ? 96 : 32), fpu, fpu ? sp + 64 : sp, sp); // S16-S31, R4-R11
}

std::string toText(const SavedContext &saved)
{
    char text[80];
    if (saved.order == SavedContext::Order::Stack)
        std::snprintf(text, sizeof text, "%x", saved.pointer);
    else if (saved.order == SavedContext::Order::Espressif)
        std::snprintf(text, sizeof text, "%x espressif", saved.pointer);
    else if (saved.order == SavedContext::Order::Riscv)
        std::snprintf(text, sizeof text, "%x riscv", saved.pointer);
    else if (saved.order == SavedContext::Order::Rtx)
        std::snprintf(text, sizeof text, "%x rtx %x", saved.pointer, saved.returnByte);
    else
        std::snprintf(text, sizeof text, "%x zephyr %x %x %x", saved.pointer, saved.returnByte, saved.low, saved.high);
    return text;
}

std::optional<SavedContext> savedContextFrom(const std::string &text)
{
    std::istringstream in(text);
    std::string order;
    SavedContext c;
    // Also with 0x in front.
    const auto next = [&](uint32_t &to) {
        std::string word;
        if (!(in >> word))
            return false;
        char *end = nullptr;
        to = uint32_t(std::strtoul(word.c_str(), &end, 16));
        return !*end;
    };
    if (!next(c.pointer))
        return std::nullopt;
    if (in >> order && order == "espressif") {
        c.order = SavedContext::Order::Espressif;
    } else if (order == "riscv") {
        c.order = SavedContext::Order::Riscv;
    } else if (!order.empty()) {
        c.order = order == "rtx" ? SavedContext::Order::Rtx : SavedContext::Order::Zephyr;
        if ((order != "rtx" && order != "zephyr") || !next(c.returnByte) || (order == "zephyr" && !(next(c.low) && next(c.high))))
            return std::nullopt;
    }
    return in >> order ? std::nullopt : std::optional(c);
}

} // namespace probe
