#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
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

} // namespace probe
