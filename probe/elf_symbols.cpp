#include "probe/elf_symbols.h"
#include "probe/elf_file.h"

#include <algorithm>
#include <functional>
#include <stdexcept>
#include <vector>

namespace probe {

namespace {

void readSymbols(const std::string &path, const std::function<void(const Elf32_Sym &, const char *name)> &use)
{
    ElfFile file(path);
    const auto sections = file.sections();
    for (const auto &s : sections) {
        if (s.sh_type != SHT_SYMTAB || s.sh_link >= sections.size())
            continue;
        const auto &strings = sections[s.sh_link];
        const auto symbols = file.list<Elf32_Sym>(s.sh_offset, s.sh_size / sizeof(Elf32_Sym));
        auto names = file.list<char>(strings.sh_offset, strings.sh_size);
        names.push_back(0);
        for (const auto &sym : symbols)
            if (sym.st_name < names.size())
                use(sym, names.data() + sym.st_name);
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

std::vector<std::pair<uint32_t, uint32_t>> readConstants(const std::string &path)
{
    std::vector<std::pair<uint32_t, bool>> marks; // the ABI's mapping symbols: $d for data, $t and $a for code
    try {
        readSymbols(path, [&](const Elf32_Sym &sym, const char *name) {
            if (name[0] == '$' && (name[1] == 'd' || name[1] == 't' || name[1] == 'a') && (!name[2] || name[2] == '.') && sym.st_shndx != SHN_UNDEF)
                marks.emplace_back(sym.st_value & ~1u, name[1] == 'd');
        });
    } catch (const std::exception &) {
        marks.clear();
    }
    std::stable_sort(marks.begin(), marks.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    std::vector<std::pair<uint32_t, uint32_t>> all;
    for (size_t i = 0; i < marks.size(); i++)
        if (marks[i].second && (i == 0 || !marks[i - 1].second)) {
            const auto code = std::find_if(marks.begin() + std::ptrdiff_t(i), marks.end(), [](const auto &m) { return !m.second; });
            const uint32_t end = code == marks.end() ? ~0u : code->first;
            if (end > marks[i].first)
                all.emplace_back(marks[i].first, end);
        }
    return all;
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
