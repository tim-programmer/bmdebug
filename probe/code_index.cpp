#include "probe/code_index.h"

#include "probe/dwarf_file.h"
#include "probe/elf_symbols.h"

#include <cstdlib>
#include <cxxabi.h>
#include <dwarf.h>
#include <memory>
#include <set>
#include <unordered_map>

namespace probe {

static std::string readable(const std::string &symbol)
{
    int status = 0;
    const std::unique_ptr<char, void (*)(void *)> plain(abi::__cxa_demangle(symbol.c_str(), nullptr, nullptr, &status), std::free);
    return status == 0 && plain ? plain.get() : symbol;
}

CodeIndex readCodeIndex(const std::string &elf)
{
    CodeIndex index;
    std::unordered_map<uint32_t, std::vector<size_t>> at; // several names can share an address
    std::set<std::pair<uint32_t, std::string>> seen;
    for (const auto &f : readFunctions(elf)) {
        if (f.name.empty() || !seen.emplace(f.address, f.name).second)
            continue;
        at[f.address].push_back(index.functions.size());
        index.functions.push_back({readable(f.name), {}, 0, f.address});
    }
    std::set<std::string> files;
    if (const auto dwarf = DwarfFile::open(elf))
        for (const auto &unit : dwarf->units()) {
            if (unit.type != DW_UT_compile)
                continue;
            const Die root = dwarf->root(unit);
            if (!root)
                continue;
            const auto lines = dwarf->lines(root);
            for (const auto &file : lines.files)
                if (!file.empty() && file.find("/<") == std::string::npos && file[0] != '<') // <built-in>
                    files.insert(file);
            // The first line at the start of a function is that of its definition.
            for (const auto &l : lines.lines) {
                if (l.end || l.line <= 0)
                    continue;
                if (const auto it = at.find(l.address); it != at.end())
                    for (const size_t i : it->second)
                        if (auto &f = index.functions[i]; f.file.empty()) {
                            f.file = lines.file(l);
                            f.line = int(l.line);
                        }
            }
        }
    index.files.assign(files.begin(), files.end());
    return index;
}

} // namespace probe
