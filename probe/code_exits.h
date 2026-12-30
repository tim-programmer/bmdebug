// Where Thumb code goes when it leaves a range of addresses.
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace probe {

// The addresses outside of `code`, which is at `start`, that it can go on at: those it branches
// to or calls, and what comes after it. Nothing if that cannot be told from the code alone, as with
// a return or a jump table.
std::optional<std::vector<uint32_t>> codeExits(uint32_t start, std::span<const uint8_t> code);

} // namespace probe
