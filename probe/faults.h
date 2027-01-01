// Explains why a Cortex-M core is in a fault handler.
#pragma once
#include "probe/values.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace probe {

class Memory;
class RunControl;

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

struct FaultBit {
    std::string name, meaning;
};
// Everything that is set, by register: "CFSR", "HFSR" or "SFSR".
std::vector<FaultBit> faultBits(const std::string &name, uint32_t value);

// More than the watcher reads all the time, for one look at a fault.
struct FaultReport {
    FaultRegisters registers;
    bool small = false; // a Cortex-M0 or the like, which only has ICSR of them
    uint32_t afsr = 0, sfar = 0;
    // These only if the core is halted.
    bool halted = false;
    uint32_t msp = 0, psp = 0, lr = 0, pc = 0;
    // What the core saved on the stack before the handler: R0-R3, R12, LR, PC and xPSR, and the
    // stack pointer before that. Nothing if it is not known where that is.
    struct Frame {
        std::array<uint32_t, 8> words;
        uint32_t sp;
    };
    std::optional<Frame> frame;
};
// Changes nothing. Throws if not even ICSR can be read.
FaultReport readFaultReport(Memory &memory, RunControl &core);

} // namespace probe
