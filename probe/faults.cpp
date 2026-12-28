#include "probe/faults.h"

#include <cstdio>

namespace probe {
namespace {

constexpr uint32_t ICSR = 0xE000ED04, CFSR = 0xE000ED28, HFSR = 0xE000ED2C, MMFAR = 0xE000ED34, BFAR = 0xE000ED38,
                   SFSR = 0xE000EDE4;
constexpr uint32_t kMmfarValid = 1u << 7, kBfarValid = 1u << 15;

std::string at(uint32_t address)
{
    char text[16];
    std::snprintf(text, sizeof text, "0x%08x", address);
    return text;
}

} // namespace

void addFaultWords(std::vector<uint32_t> &words) { words.insert(words.end(), {ICSR, CFSR, HFSR, MMFAR, BFAR, SFSR}); }

std::optional<FaultRegisters> readFaults(const Snapshot &snapshot)
{
    FaultRegisters r;
    const auto read = [&](uint32_t address, uint32_t &value) {
        return snapshot.read(address, 4, reinterpret_cast<uint8_t *>(&value)) == Snapshot::Result::Ok;
    };
    if (!read(ICSR, r.icsr))
        return std::nullopt;
    // Smaller cores lack some of these.
    for (const auto &[address, value] : {std::pair(CFSR, &r.cfsr), {HFSR, &r.hfsr}, {MMFAR, &r.mmfar}, {BFAR, &r.bfar}, {SFSR, &r.sfsr}})
        if (!read(address, *value))
            *value = 0;
    return r;
}

bool inFaultHandler(const FaultRegisters &r)
{
    const uint32_t active = r.icsr & 0x1FF;
    return active >= 3 && active <= 7;
}

std::string describeFault(const FaultRegisters &r)
{
    const auto bit = [&](int n) { return (r.cfsr >> n & 1) != 0; };
    // The most telling first, as one fault can lead to others.
    if (bit(20))
        return "stack overflow";
    if (bit(25))
        return "division by zero";
    if (bit(24))
        return "unaligned access";
    if (bit(16))
        return "undefined instruction";
    if (bit(17))
        return "jump to an address without the Thumb bit";
    if (bit(19))
        return "instruction for a coprocessor that is switched off, such as the FPU";
    if (bit(18))
        return "invalid return from an interrupt";
    if (bit(0) || bit(8))
        return "jump to where no code can run";
    if (bit(4) || bit(12))
        return "no room to save registers for an interrupt, probably a stack overflow";
    if (bit(3) || bit(11))
        return "could not restore registers after an interrupt, the stack may be damaged";
    if (bit(5) || bit(13))
        return "could not save the FPU's registers";
    if (bit(1))
        return "memory protection forbids access" + (r.cfsr & kMmfarValid ? " to " + at(r.mmfar) : "");
    if (bit(9))
        return "no memory" + (r.cfsr & kBfarValid ? " at " + at(r.bfar) : " at the address used");
    if (bit(10))
        return "a write failed shortly before, its address is not known";
    if (r.sfsr & 0x3F)
        return "access that TrustZone forbids";
    if (r.hfsr & 2)
        return "the vector table could not be read";
    if (r.hfsr >> 31)
        return "bkpt instruction without a debugger";
    return "unknown fault";
}

} // namespace probe
