// Looks up which function and source line an address belongs to.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace probe {

class SourceLines {
public:
    // Never throws: without debug info, it just finds nothing.
    explicit SourceLines(const std::string &elf);
    ~SourceLines();

    struct Place {
        std::string function, file; // empty if unknown; the file has its full path if the ELF does
        int line = 0;
    };
    Place find(uint32_t address) const;
    // The function's name from the symbol table, which also has those without debug info, such
    // as the C library's. Empty if there is none.
    std::string symbol(uint32_t address) const;
    // Where the code of a line starts, or that of the next one with code. The file can be given
    // by the last part of its path. Nothing if there is none.
    std::optional<uint32_t> address(const std::string &file, int line) const;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

// Where the code of a source file is, by line. `is` chooses the file, by the names in the ELF.
// Addresses up to and without the second, in ascending order. Constants between the instructions
// are left out. Never throws. Takes a moment for a large program.
using CodeRanges = std::vector<std::pair<uint32_t, uint32_t>>;
std::map<int, CodeRanges> codeOfFile(const std::string &elf, const std::function<bool(const std::string &)> &is);

} // namespace probe
