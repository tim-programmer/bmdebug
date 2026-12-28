// Several programs in one target, such as a bootloader and the application it starts: tells
// which of them an address belongs to.
#pragma once
#include "probe/memory.h"
#include "probe/variables.h"

#include <span>
#include <string>
#include <vector>

namespace probe {

// The programs that have code at `address`, as indices. Memory that a program also writes to
// only counts if no program has it as code or constants, since they tend to share their RAM.
std::vector<size_t> programsAt(std::span<const Program *const> programs, uint32_t address);
// Whether two programs cannot be in the target together, as with two slots for updates that
// are linked for the same place.
bool overlap(const Program &a, const Program &b);

// Pieces of an ELF's code at the start, around `address`, and spread over the rest.
struct Piece {
    uint32_t address;
    Bytes data;
};
std::vector<Piece> piecesOf(const std::string &elf, uint32_t address); // empty if it cannot be read
// Whether the target holds them.
bool holds(Memory &memory, const std::vector<Piece> &pieces);

} // namespace probe
