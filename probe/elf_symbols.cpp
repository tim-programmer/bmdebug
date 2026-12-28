#include "probe/elf_symbols.h"

#include <algorithm>
#include <cstring>
#include <elf.h>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <vector>

namespace probe {

namespace {

void readSymbols(const std::string &path, const std::function<void(const Elf32_Sym &, const char *name)> &use)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f)
        throw std::runtime_error("cannot open " + path);
    const auto fileSize = static_cast<uint64_t>(f.tellg());

    // Reads only the parts it needs: firmware ELFs are mostly debug info.
    const auto read = [&](uint64_t offset, void *dst, uint64_t n) {
        if (offset > fileSize || n > fileSize - offset)
            throw std::runtime_error(path + ": truncated or corrupt ELF");
        f.seekg(static_cast<std::streamoff>(offset));
        if (!f.read(static_cast<char *>(dst), static_cast<std::streamsize>(n)))
            throw std::runtime_error("error reading " + path);
    };

    Elf32_Ehdr eh;
    if (fileSize < sizeof eh)
        throw std::runtime_error(path + " is not an ELF file");
    read(0, &eh, sizeof eh);
    if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_ident[EI_CLASS] != ELFCLASS32 ||
        eh.e_ident[EI_DATA] != ELFDATA2LSB || eh.e_shentsize != sizeof(Elf32_Shdr))
        throw std::runtime_error(path + " is not a 32-bit little-endian ELF");

    std::vector<Elf32_Shdr> sections(eh.e_shnum);
    read(eh.e_shoff, sections.data(), sections.size() * sizeof(Elf32_Shdr));

    for (const auto &s : sections) {
        if (s.sh_type != SHT_SYMTAB || s.sh_link >= sections.size())
            continue;
        const auto &strings = sections[s.sh_link];
        // Check sizes before allocating: a corrupt header can claim gigabytes.
        if (s.sh_size > fileSize || strings.sh_size > fileSize)
            throw std::runtime_error(path + ": truncated or corrupt ELF");
        std::vector<Elf32_Sym> symbols(s.sh_size / sizeof(Elf32_Sym));
        read(s.sh_offset, symbols.data(), symbols.size() * sizeof(Elf32_Sym));
        std::string names(strings.sh_size, '\0');
        read(strings.sh_offset, names.data(), names.size());
        for (const auto &sym : symbols)
            if (sym.st_name < names.size())
                use(sym, names.c_str() + sym.st_name);
    }
}

} // namespace

std::vector<FunctionSymbol> readFunctions(const std::string &path)
{
    std::vector<FunctionSymbol> result;
    try {
        readSymbols(path, [&](const Elf32_Sym &sym, const char *name) {
            if (ELF32_ST_TYPE(sym.st_info) == STT_FUNC && sym.st_shndx != SHN_UNDEF)
                result.push_back({sym.st_value & ~1u, sym.st_size, name});
        });
    } catch (const std::exception &) {
        result.clear();
    }
    std::stable_sort(result.begin(), result.end(), [](const auto &a, const auto &b) { return a.address < b.address; });
    return result;
}

std::unordered_map<std::string, Symbol> readVariables(const std::string &path)
{
    std::unordered_map<std::string, Symbol> result;
    readSymbols(path, [&](const Elf32_Sym &sym, const char *name) {
        if (ELF32_ST_TYPE(sym.st_info) == STT_OBJECT)
            result.try_emplace(name, Symbol{sym.st_value, sym.st_size});
    });
    if (result.empty())
        throw std::runtime_error(path + " has no variables in its symbol table (stripped?)");
    return result;
}

} // namespace probe
