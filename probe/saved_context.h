// The registers of a task that is not running, from where the kernel saved them.
#pragma once
#include "probe/memory.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace probe {

// Where to look for them.
struct SavedContext {
    enum class Order {
        Stack,  // all are on the task's stack, in one of the orders that FreeRTOS and ThreadX have
        Rtx,    // on the stack, but the exception's return value is in the control block
        Zephyr, // R4-R11 and the stack pointer are in the control block, and S16-S31 too
        Espressif, // a RISC-V core's, on the stack as ESP-IDF has them
        Riscv,     // the same, as FreeRTOS's own port and that of the RP2350 have them
    } order = Order::Stack;
    uint32_t pointer = 0; // address of the task's saved stack pointer; 0 if there is nothing to find
    uint32_t returnByte = 0; // address of the exception's return value, its low byte (Rtx, and Zephyr if it uses the FPU)
    uint32_t low = 0, high = 0; // addresses of R4-R11 and S16-S31 (Zephyr)
};

// `sp` is where the kernel left the task's stack pointer. Knows FreeRTOS's ports for GCC and
// clang without MPU wrappers, for all of ARMv6-M to ARMv8-M, and ThreadX's. Numbered as for RunControl.
// Nothing if it does not look like saved registers. Of a RISC-V core without GP, which never changes.
std::optional<std::map<uint8_t, uint32_t>> readSavedRegisters(Memory &memory, uint32_t sp);
std::optional<std::map<uint8_t, uint32_t>> readSavedRegisters(Memory &memory, const SavedContext &saved);

// As words for "monitor registers at", and back. Nothing if it is not one.
std::string toText(const SavedContext &saved);
std::optional<SavedContext> savedContextFrom(const std::string &text);

} // namespace probe
