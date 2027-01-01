// Reads parts of a 32-bit little-endian ELF file. Firmware ELFs are mostly debug information, so
// not all of it.
#pragma once
#include "probe/elf_format.h"
#include "probe/memory.h"

#include <fstream>
#include <string>
#include <vector>

namespace probe {

class ElfFile {
public:
    explicit ElfFile(const std::string &path); // throws std::runtime_error, as do the others
    std::vector<Elf32_Phdr> loads();           // segments of the program
    std::vector<Elf32_Shdr> sections();
    uint64_t size() const { return m_size; }
    bool riscv() const { return m_header.e_machine == EM_RISCV; }
    void read(uint64_t offset, void *to, uint64_t size);
    template <typename T> std::vector<T> list(uint64_t offset, uint64_t count)
    {
        // Check before allocating: a corrupt header can claim gigabytes.
        if (count > m_size / sizeof(T))
            damaged();
        std::vector<T> all(count);
        read(offset, all.data(), count * sizeof(T));
        return all;
    }

private:
    [[noreturn]] void damaged() const;
    std::string m_path;
    std::ifstream m_file;
    uint64_t m_size = 0;
    Elf32_Ehdr m_header{};
};

} // namespace probe
