#include "probe/definitions.h"

#include <algorithm>
#include <cstring>
#include <dwarf.h>
#include <elfutils/libdw.h>
#include <fcntl.h>
#include <gelf.h>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

namespace probe {
namespace {

using Kind = Definition::Kind;

struct Candidate {
    Dwarf_Die die;
    Kind kind;
    const std::string *file;
    int line;
    bool declared, here;
    int functionLine; // of a local variable: where its function starts. Otherwise 0
    Dwarf_Off origin = 0; // of a function that is also inlined: the description that both share
};

struct Name {
    std::string base;
    std::vector<std::string> members;
};

// Splits "a::b[i].c->d" into "b" and {"c", "d"}. Nothing if it is anything else.
std::optional<Name> parse(std::string_view s)
{
    const auto letter = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || (c & 0x80); };
    Name name;
    std::string before = "::";
    size_t i = 0;
    const auto space = [&] {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])))
            i++;
    };
    for (;;) {
        space();
        const size_t start = i;
        while (i < s.size() && letter(s[i]))
            i++;
        if (i == start || std::isdigit(static_cast<unsigned char>(s[start])))
            return std::nullopt;
        const std::string word(s.substr(start, i - start));
        if (before != "::")
            name.members.push_back(word);
        else if (name.members.empty())
            name.base = word;
        else
            name.members.back() = word;
        for (space(); i < s.size() && s[i] == '['; space()) {
            int depth = 0;
            do
                depth += s[i] == '[' ? 1 : s[i] == ']' ? -1 : 0;
            while (++i < s.size() && depth);
            if (depth)
                return std::nullopt;
        }
        if (i == s.size())
            return name;
        if (s[i] == '.')
            before = ".", i++;
        else if (s.substr(i, 2) == "->" || s.substr(i, 2) == "::")
            before = s.substr(i, 2), i += 2;
        else
            return std::nullopt;
    }
}

bool typeOf(Dwarf_Die *die, Dwarf_Die *type)
{
    Dwarf_Attribute attr;
    return dwarf_formref_die(dwarf_attr_integrate(die, DW_AT_type, &attr), type) != nullptr;
}

class Finder {
public:
    Finder(Dwarf *dwarf, int line, const std::function<bool(const std::string &)> &isHere) : m_dwarf(dwarf), m_line(line), m_isHere(isHere) { }

    // Everything with that name, in the order of preference.
    std::vector<Candidate> find(const std::string &name)
    {
        m_name = name;
        m_all.clear();
        m_functionLine = 0;
        Dwarf_CU *cu = nullptr;
        Dwarf_Die die;
        uint8_t unitType;
        while (dwarf_get_units(m_dwarf, cu, &cu, nullptr, &unitType, &die, nullptr) == 0)
            if (unitType != DW_UT_skeleton) {
                Dwarf_Attribute attr;
                const char *folder = dwarf_formstring(dwarf_attr(&die, DW_AT_comp_dir, &attr));
                const char *producer = dwarf_formstring(dwarf_attr_integrate(&die, DW_AT_producer, &attr));
                m_folder = folder ? folder : "";
                m_gcc = producer && std::strncmp(producer, "GNU", 3) == 0;
                m_unit = die;
                const char *file = dwarf_diename(&die);
                m_unitHere = file && place(file).here;
                visit(&die, 0);
            }
        // The compiler can have made several copies of a function, or of parts of it, that share a
        // description. If that has the line of a prototype, a copy may know better, and then the
        // copy that starts first is the whole function.
        std::map<Dwarf_Off, Candidate> best;
        for (auto &c : m_all)
            if (c.origin) {
                Dwarf_Die shared;
                int line = 0;
                const auto differs = [&](const Candidate &x) {
                    return dwarf_offdie(m_dwarf, x.origin, &shared) && dwarf_decl_line(&shared, &line) == 0 && x.line != line;
                };
                const auto [it, added] = best.try_emplace(c.origin, c);
                if (!added && std::pair(!differs(c), c.line) < std::pair(!differs(it->second), it->second.line))
                    it->second = c;
            }
        std::erase_if(m_all, [&](Candidate &c) { return c.origin || best.contains(dwarf_dieoffset(&c.die)); });
        for (const auto &[origin, c] : best)
            m_all.push_back(c);
        // Of local variables only those count that belong to the function the line is in.
        std::erase_if(m_all, [&](const Candidate &c) { return c.functionLine && c.functionLine != m_functionLine; });
        std::stable_sort(m_all.begin(), m_all.end(), [](const auto &a, const auto &b) {
            const int ra = rank(a), rb = rank(b);
            return ra != rb ? ra < rb : ra == 0 && a.line > b.line; // the innermost, more or less
        });
        return m_all;
    }
    static int rank(const Candidate &c)
    {
        if (c.functionLine)
            return 0;
        switch (c.kind) {
        case Kind::Function:
        case Kind::Variable:
        case Kind::Parameter: return c.declared ? 6 : c.here ? 1 : 2;
        case Kind::Enumerator: return 3;
        case Kind::Type: return c.declared ? 7 : 4;
        case Kind::Member: return 5;
        }
        return 8;
    }

    // The member of what a variable is, or points to.
    std::optional<Candidate> member(Dwarf_Die *of, const std::string &name)
    {
        Dwarf_Die type;
        if (!typeOf(of, &type) || !strip(&type))
            return std::nullopt;
        if (dwarf_hasattr(&type, DW_AT_declaration)) { // another file has the rest
            const char *full = dwarf_diename(&type);
            if (!full)
                return std::nullopt;
            const auto all = find(full);
            const auto it = std::find_if(all.begin(), all.end(), [](const auto &c) { return c.kind == Kind::Type && !c.declared; });
            if (it == all.end())
                return std::nullopt;
            type = it->die;
            if (!strip(&type))
                return std::nullopt;
        }
        return memberIn(type, name, 0);
    }

private:
    // Goes through typedefs, pointers and arrays.
    static bool strip(Dwarf_Die *type)
    {
        for (int i = 0; i < 50; i++) {
            switch (dwarf_tag(type)) {
            case DW_TAG_structure_type:
            case DW_TAG_class_type:
            case DW_TAG_union_type:
                return true;
            default: {
                Dwarf_Die next;
                if (!typeOf(type, &next))
                    return false;
                *type = next;
            }
            }
        }
        return false;
    }

    std::optional<Candidate> memberIn(Dwarf_Die type, const std::string &name, int depth)
    {
        Dwarf_Die die;
        if (depth > 20 || dwarf_child(&type, &die) != 0)
            return std::nullopt;
        std::optional<Candidate> inner;
        do {
            const int tag = dwarf_tag(&die);
            const char *n = dwarf_diename(&die);
            if (tag == DW_TAG_member || tag == DW_TAG_variable) {
                if (n && name == n)
                    return candidate(die, Kind::Member, 0);
                Dwarf_Die to;
                if (!n && !inner && typeOf(&die, &to)) // anonymous, so its members count as ours
                    inner = memberIn(to, name, depth + 1);
            } else if (tag == DW_TAG_inheritance && !inner) {
                Dwarf_Die base;
                if (typeOf(&die, &base) && strip(&base))
                    inner = memberIn(base, name, depth + 1);
            } else if (tag == DW_TAG_variant_part) { // Rust
                inner = inner ? inner : memberIn(die, name, depth + 1);
            } else if (tag == DW_TAG_variant) {
                inner = inner ? inner : memberIn(die, name, depth + 1);
            }
        } while (dwarf_siblingof(&die, &die) == 0);
        return inner;
    }

    std::optional<Candidate> candidate(Dwarf_Die die, Kind kind, int functionLine)
    {
        const auto at = positionOf(&die);
        if (!at.place)
            return std::nullopt;
        Candidate c{die, kind, &at.place->name, at.line, dwarf_hasattr(&die, DW_AT_declaration) != 0, at.place->here, functionLine};
        Dwarf_Attribute attr;
        Dwarf_Die origin;
        if (kind == Kind::Function && dwarf_formref_die(dwarf_attr(&die, DW_AT_abstract_origin, &attr), &origin))
            c.origin = dwarf_dieoffset(&origin);
        return c;
    }

    struct Place {
        std::string name;
        bool here;
    };
    const Place &place(const char *file)
    {
        std::string name = file;
        if (!name.empty() && name[0] != '/' && name[0] != '\\' && !(name.size() > 1 && name[1] == ':'))
            name = m_folder + "/" + name;
        const auto it = m_places.find(name);
        return it != m_places.end() ? it->second : m_places.emplace(name, Place{name, m_isHere(name)}).first->second;
    }

    // The rows are in the order of their addresses.
    static Dwarf_Line *firstAt(Dwarf_Lines *lines, size_t count, Dwarf_Addr address)
    {
        size_t low = 0, high = count;
        while (low < high) {
            const size_t middle = low + (high - low) / 2;
            Dwarf_Addr a = 0;
            dwarf_lineaddr(dwarf_onesrcline(lines, middle), &a);
            a < address ? low = middle + 1 : high = middle;
        }
        // The function before may end here, and then its last lines can come first in the list.
        // They are most likely somewhere else, while those of one function are close together.
        std::vector<std::pair<Dwarf_Line *, int>> here;
        bool end = false;
        for (; low < count; low++) {
            Dwarf_Line *line = dwarf_onesrcline(lines, low);
            Dwarf_Addr a = 0;
            bool ends = false;
            int number = 0;
            if (dwarf_lineaddr(line, &a) != 0 || a != address || dwarf_lineendsequence(line, &ends) != 0 || dwarf_lineno(line, &number) != 0)
                break;
            end = end || ends;
            if (!ends)
                here.push_back({line, number});
        }
        for (size_t i = 0; end && i + 1 < here.size(); i++)
            if (here[i + 1].second >= here[i].second && here[i + 1].second <= here[i].second + 10)
                return here[i].first;
        return here.empty() ? nullptr : here[0].first;
    }

    struct Position {
        const Place *place = nullptr;
        int line = 0;
    };
    Position positionOf(Dwarf_Die *die)
    {
        Position p;
        if (const char *file = dwarf_decl_file(die); file && dwarf_decl_line(die, &p.line) == 0 && p.line > 0)
            p.place = &place(file);
        // GCC can give the line of the prototype instead. The code is at the real place.
        // Parameters always have their real place.
        Dwarf_Addr start;
        Dwarf_Die child;
        int number = 0;
        if (m_gcc && dwarf_tag(die) == DW_TAG_subprogram && !dwarf_hasattr(die, DW_AT_declaration) && dwarf_child(die, &child) == 0 &&
            dwarf_tag(&child) == DW_TAG_formal_parameter && dwarf_decl_line(&child, &number) == 0 && number > 0 && dwarf_decl_file(&child)) {
            if (const Place *real = &place(dwarf_decl_file(&child)); real != p.place || number < p.line || number > p.line + 40)
                p = {real, number};
        } else if (m_gcc && dwarf_tag(die) == DW_TAG_subprogram && (m_unitHere || named(dwarf_diename(die))) && dwarf_entrypc(die, &start) == 0) {
            // Of several lines with this address, the first is that of the function itself.
            Dwarf_Lines *lines = nullptr;
            size_t count = 0;
            Dwarf_Line *line = dwarf_getsrclines(&m_unit, &lines, &count) == 0 ? firstAt(lines, count, start) : nullptr;
            const char *file = line ? dwarf_linesrc(line, nullptr, nullptr) : nullptr;
            if (file && dwarf_lineno(line, &number) == 0 && number > 0)
                // That is the line where the body starts, so keep the other one if it is just above.
                if (const Place *real = &place(file); real != p.place || number < p.line || number > p.line + 40)
                    p = {real, number};
        }
        return p;
    }

    bool named(const char *name) const
    {
        // A Rust function or type can have its parameters in its name, as in "max<u32>".
        return name && std::strncmp(name, m_name.c_str(), m_name.size()) == 0 && (!name[m_name.size()] || name[m_name.size()] == '<');
    }

    void visit(Dwarf_Die *parent, int functionLine)
    {
        Dwarf_Die die;
        if (dwarf_child(parent, &die) != 0)
            return;
        do {
            std::optional<Kind> kind;
            bool inside = false;
            int function = functionLine;
            const int tag = dwarf_tag(&die);
            switch (tag) {
            case DW_TAG_subprogram: {
                kind = Kind::Function;
                inside = true;
                function = -1; // not a function whose local variables could be meant
                if (dwarf_hasattr(&die, DW_AT_declaration))
                    break;
                if (const auto at = positionOf(&die); at.place && at.place->here && at.line <= m_line) {
                    function = at.line;
                    m_functionLine = std::max(m_functionLine, at.line);
                }
                break;
            }
            case DW_TAG_variable: kind = Kind::Variable; break;
            case DW_TAG_formal_parameter: kind = Kind::Parameter; break;
            case DW_TAG_structure_type:
            case DW_TAG_class_type:
            case DW_TAG_union_type:
            case DW_TAG_enumeration_type:
            case DW_TAG_interface_type: inside = true; [[fallthrough]];
            case DW_TAG_typedef:
            case DW_TAG_base_type: kind = Kind::Type; break;
            case DW_TAG_enumerator: kind = Kind::Enumerator; break;
            case DW_TAG_member: kind = Kind::Member; break;
            case DW_TAG_namespace:
            case DW_TAG_module:
            case DW_TAG_variant_part:
            case DW_TAG_variant:
            case DW_TAG_lexical_block: inside = true; break;
            default: break;
            }
            if (kind && named(dwarf_diename(&die))) {
                const bool local = functionLine && (tag == DW_TAG_variable || tag == DW_TAG_formal_parameter);
                Dwarf_Die at = die;
                Dwarf_Attribute attr;
                if (tag == DW_TAG_enumerator && !dwarf_hasattr(&die, DW_AT_decl_line)) { // the enum is what has a line
                    at = *parent;
                    if (dwarf_hasattr(parent, DW_AT_specification))
                        dwarf_formref_die(dwarf_attr(parent, DW_AT_specification, &attr), &at);
                }
                if (const auto c = candidate(at, *kind, local ? functionLine : 0); c && (!local || (functionLine > 0 && c->here && c->line <= m_line)))
                    m_all.push_back(*c);
            }
            if (inside)
                visit(&die, function);
        } while (dwarf_siblingof(&die, &die) == 0);
    }

    Dwarf *m_dwarf;
    int m_line;
    const std::function<bool(const std::string &)> &m_isHere;
    std::map<std::string, Place> m_places;
    std::string m_folder; // of the unit, and more about it
    bool m_gcc = false, m_unitHere = false;
    Dwarf_Die m_unit{};
    std::string m_name;
    std::vector<Candidate> m_all;
    int m_functionLine = 0; // the start of the function that the line is in
};

struct File {
    int fd;
    ~File()
    {
        if (fd >= 0)
            close(fd);
    }
};

} // namespace

std::vector<Definition> findDefinitions(const std::string &path, const std::string &expression, int line,
                                        const std::function<bool(const std::string &)> &isHere)
{
    const auto name = parse(expression);
    if (!name)
        return {};
    elf_version(EV_CURRENT);
    const File file{open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    if (file.fd < 0)
        throw std::runtime_error("cannot open " + path);
    const std::unique_ptr<Elf, int (*)(Elf *)> elf(elf_begin(file.fd, ELF_C_READ_MMAP, nullptr), elf_end);
    const std::unique_ptr<Dwarf, int (*)(Dwarf *)> dwarf(elf ? dwarf_begin_elf(elf.get(), DWARF_C_READ, nullptr) : nullptr, dwarf_end);
    if (!dwarf)
        return {};

    Finder finder(dwarf.get(), line, isHere);
    auto found = finder.find(name->base);
    std::string last = name->base;
    if (!name->members.empty()) {
        last = name->members.back();
        std::optional<Candidate> at = found.empty() ? std::nullopt : std::optional(found[0]);
        for (const auto &m : name->members)
            if (at)
                at = finder.member(&at->die, m);
        // If the type is not known, anything with that name will have to do. It can also be a method.
        found = at ? std::vector{*at} : finder.find(last);
        if (!at)
            std::erase_if(found, [](const Candidate &c) { return c.functionLine || (c.kind != Kind::Member && c.kind != Kind::Function); });
    }

    std::vector<Definition> result;
    for (const auto &c : found) {
        if (Finder::rank(c) != Finder::rank(found[0]) || (c.functionLine && !result.empty()))
            break;
        if (std::none_of(result.begin(), result.end(), [&](const auto &d) { return d.line == c.line && d.file == *c.file; }))
            result.push_back({c.kind, last, *c.file, c.line, c.declared});
    }
    return result;
}

} // namespace probe
