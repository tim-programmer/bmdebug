// Looks up which function and source line an address belongs to.
#pragma once
#include <cstdint>
#include <memory>
#include <string>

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

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace probe
