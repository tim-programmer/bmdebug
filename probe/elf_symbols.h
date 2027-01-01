#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace probe {

struct Symbol {
    uint32_t address, size;
};

// Global and static variables of a 32-bit little-endian ELF. If two statics share a
// name, the first one in the symbol table wins.
std::unordered_map<std::string, Symbol> readVariables(const std::string &path);

struct FunctionSymbol {
    uint32_t address, size; // the size can be 0 for assembly
    std::string name;
};
// The functions, by ascending address. Never throws: without any, there are none.
std::vector<FunctionSymbol> readFunctions(const std::string &path);

// Where constants are among the code, by ascending address, up to and without the second. Never throws.
std::vector<std::pair<uint32_t, uint32_t>> readConstants(const std::string &path);

} // namespace probe
