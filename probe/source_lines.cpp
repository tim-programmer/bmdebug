#include "probe/source_lines.h"

#include "probe/dwarf_file.h"
#include "probe/elf_symbols.h"

#include <algorithm>
#include <dwarf.h>
#include <optional>
#include <utility>
#include <vector>

namespace probe {

struct SourceLines::Impl {
    std::string path;
    std::optional<std::vector<FunctionSymbol>> functions; // once they are needed
    std::unique_ptr<DwarfFile> dwarf;

    using Ranges = std::vector<std::pair<uint32_t, uint32_t>>;
    static bool contain(const Ranges &all, uint32_t address)
    {
        return std::any_of(all.begin(), all.end(), [&](const auto &r) { return address >= r.first && address < r.second; });
    }
    struct Scope {
        Ranges ranges;
        const char *function; // its name, or null for a block
        size_t end;           // of those inside it, which follow
    };
    struct Unit {
        size_t index;
        Ranges ranges;
        bool read = false; // what follows, once it is needed
        std::vector<Scope> scopes = {};
        DwarfFile::Lines lines = {};
    };
    std::vector<Unit> units;

    void visit(const Die &parent, Unit &unit)
    {
        for (Die die = parent.child(); die; die = die.next())
            switch (const int tag = die.tag()) {
            case DW_TAG_namespace:
            case DW_TAG_module:
            case DW_TAG_class_type:
            case DW_TAG_structure_type: visit(die, unit); break; // these have no code themselves
            case DW_TAG_subprogram:
            case DW_TAG_inlined_subroutine:
            case DW_TAG_lexical_block:
            case DW_TAG_try_block:
            case DW_TAG_catch_block:
            case DW_TAG_with_stmt: {
                auto ranges = die.ranges();
                if (ranges.empty())
                    break;
                const bool function = tag == DW_TAG_subprogram || tag == DW_TAG_inlined_subroutine;
                const size_t at = unit.scopes.size();
                unit.scopes.push_back({std::move(ranges), function ? die.name() : nullptr, 0});
                visit(die, unit);
                unit.scopes[at].end = unit.scopes.size();
                break;
            }
            default: break;
            }
    }
};

SourceLines::SourceLines(const std::string &elf) : d(std::make_unique<Impl>())
{
    d->path = elf;
    d->dwarf = DwarfFile::open(elf);
    for (size_t i = 0; d->dwarf && i < d->dwarf->units().size(); i++)
        if (const auto &u = d->dwarf->units()[i]; u.type == DW_UT_compile)
            if (const Die root = d->dwarf->root(u))
                if (auto ranges = root.ranges(); !ranges.empty())
                    d->units.push_back({i, std::move(ranges)});
}

SourceLines::~SourceLines() = default;

std::map<int, CodeRanges> codeOfFile(const std::string &elf, const std::function<bool(const std::string &)> &is)
{
    std::map<int, CodeRanges> found;
    const auto dwarf = DwarfFile::open(elf);
    if (!dwarf)
        return found;
    const CodeRanges constants = readConstants(elf);
    const auto add = [&](int line, uint32_t from, uint32_t to) {
        auto it = std::upper_bound(constants.begin(), constants.end(), from, [](uint32_t a, const auto &c) { return a < c.second; });
        for (; from < to; ++it) {
            const bool any = it != constants.end() && it->first < to;
            if (const uint32_t end = any ? it->first : to; end > from) {
                auto &ranges = found[line];
                if (!ranges.empty() && ranges.back().second == from)
                    ranges.back().second = end;
                else
                    ranges.emplace_back(from, end);
            }
            if (!any)
                break;
            from = it->second;
        }
    };
    for (const auto &u : dwarf->units()) {
        if (u.type != DW_UT_compile)
            continue;
        const auto lines = dwarf->lines(dwarf->root(u));
        std::vector<bool> right;
        for (const auto &f : lines.files)
            right.push_back(is(f));
        if (std::find(right.begin(), right.end(), true) == right.end())
            continue;
        for (size_t i = 0; i + 1 < lines.lines.size(); i++)
            if (const auto &l = lines.lines[i]; !l.end && l.line > 0 && right[l.file] && lines.lines[i + 1].address > l.address)
                add(l.line, l.address, lines.lines[i + 1].address);
    }
    for (auto &[line, ranges] : found) { // several units can have copies of the same, such as a template
        std::sort(ranges.begin(), ranges.end());
        ranges.erase(std::unique(ranges.begin(), ranges.end()), ranges.end());
    }
    return found;
}

std::string SourceLines::symbol(uint32_t address) const
{
    if (!d->functions)
        d->functions = readFunctions(d->path);
    const auto &all = *d->functions;
    auto it = std::upper_bound(all.begin(), all.end(), address, [](uint32_t a, const FunctionSymbol &f) { return a < f.address; });
    if (it == all.begin())
        return {};
    --it;
    // Assembly often has no size. Then it goes on to the next one, within reason.
    return address - it->address < (it->size ? it->size : 1024) ? it->name : std::string();
}

std::optional<uint32_t> SourceLines::address(const std::string &file, int line) const
{
    std::string wanted = file;
    std::replace(wanted.begin(), wanted.end(), '\\', '/');
    const auto fits = [&](std::string name) {
        std::replace(name.begin(), name.end(), '\\', '/');
        return name.ends_with(wanted) && (name.size() == wanted.size() || name[name.size() - wanted.size() - 1] == '/');
    };
    int best = 0;
    std::optional<uint32_t> found;
    for (const auto &unit : d->units) {
        const auto lines = d->dwarf->lines(d->dwarf->root(d->dwarf->units()[unit.index]));
        std::vector<bool> right;
        for (const auto &f : lines.files)
            right.push_back(fits(f));
        for (size_t i = 0; i + 1 < lines.lines.size(); i++)
            // One that is followed by another at the same address has no code of its own.
            if (const auto &l = lines.lines[i]; !l.end && lines.lines[i + 1].address != l.address && l.line >= line && right[l.file] && (!found || l.line < best || (l.line == best && l.address < *found))) {
                best = l.line;
                found = l.address;
            }
    }
    return found;
}

SourceLines::Place SourceLines::find(uint32_t address) const
{
    Place place;
    const auto unit = std::find_if(d->units.begin(), d->units.end(), [&](const auto &u) { return Impl::contain(u.ranges, address); });
    if (unit == d->units.end())
        return place;
    if (!std::exchange(unit->read, true)) {
        const Die root = d->dwarf->root(d->dwarf->units()[unit->index]);
        unit->lines = d->dwarf->lines(root);
        d->visit(root, *unit);
    }
    const auto &lines = unit->lines.lines;
    const auto after = std::upper_bound(lines.begin(), lines.end(), address, [](uint32_t a, const auto &l) { return a < l.address; });
    if (after != lines.begin() && !std::prev(after)->end) {
        place.file = unit->lines.file(*std::prev(after));
        place.line = std::prev(after)->line;
    }
    // The innermost one, so inlined functions win.
    for (size_t i = 0, end = unit->scopes.size(); i < end;) {
        const auto &scope = unit->scopes[i];
        if (!Impl::contain(scope.ranges, address)) {
            i = scope.end;
            continue;
        }
        if (scope.function)
            place.function = scope.function;
        end = scope.end;
        i++;
    }
    return place;
}

} // namespace probe
