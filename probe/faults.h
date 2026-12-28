// Explains why a Cortex-M core is in a fault handler.
#pragma once
#include "probe/values.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace probe {

struct FaultRegisters {
    uint32_t icsr = 0, cfsr = 0, hfsr = 0, mmfar = 0, bfar = 0, sfsr = 0;
};

// The registers can be read while the core runs, without side effects.
void addFaultWords(std::vector<uint32_t> &words);
std::optional<FaultRegisters> readFaults(const Snapshot &snapshot);

// Whether the core is in a handler for faults right now. The other registers keep what they
// have until the program clears them, so by themselves they may be about an old fault.
bool inFaultHandler(const FaultRegisters &r);

// Such as "division by zero". Never empty.
std::string describeFault(const FaultRegisters &r);

} // namespace probe
