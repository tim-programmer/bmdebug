// The registers of a task that is not running, from where the kernel saved them.
#pragma once
#include "probe/memory.h"

#include <cstdint>
#include <map>
#include <optional>

namespace probe {

// `sp` is where the kernel left the task's stack pointer. Knows FreeRTOS's ports for GCC and
// clang without MPU wrappers, for all of ARMv6-M to ARMv8-M. Numbered as for RunControl.
// Nothing if it does not look like saved registers.
std::optional<std::map<uint8_t, uint32_t>> readSavedRegisters(Memory &memory, uint32_t sp);

} // namespace probe
