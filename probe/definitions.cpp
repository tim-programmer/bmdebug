#include "probe/definitions.h"
#include "probe/dwarf_file.h"

#include <algorithm>
#include <cstring>
#include <dwarf.h>
#include <fstream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace probe {
namespace {

using Kind = Definition::Kind;

struct Candidate {
    Die die;
    Kind kind;
    const std::string *file;
    int line;
    bool declared, here;
    int functionLine; // of a local variable: where its function starts. Otherwise 0
    uint64_t origin = 0; // of a function that is also inlined: the description that both share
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

class Finder {
public:
    Finder(const DwarfFile &dwarf, int line, const std::function<bool(const std::string &)> &isHere) : m_dwarf(dwarf), m_line(line), m_isHere(isHere) { }

    // Everything with that name, in the order of preference.
    std::vector<Candidate> find(const std::string &name)
    {
        m_name = name;
        m_all.clear();
        m_functionLine = 0;
        for (const auto &unit : m_dwarf.units())
            if (const Die die = unit.type != DW_UT_skeleton ? m_dwarf.root(unit) : Die()) {
                const char *folder = die.text(DW_AT_comp_dir);
                const char *producer = die.text(DW_AT_producer);
                m_folder = folder ? folder : "";
                m_gcc = producer && std::strncmp(producer, "GNU", 3) == 0;
                m_unit = &unit;
                m_lines.reset();
                const char *file = die.name();
                m_unitHere = file && place(file).here;
                visit(die, 0);
            }
        // The compiler can have made several copies of a function, or of parts of it, that share a
        // description. If that has the line of a prototype, a copy may know better, and then the
        // copy that starts first is the whole function.
        std::map<uint64_t, Candidate> best;
        for (auto &c : m_all)
            if (c.origin) {
                const Die shared = m_dwarf.byId(c.origin);
                const int line = shared ? shared.declaredLine() : 0;
                const auto differs = [&](const Candidate &x) { return line && x.line != line; };
                const auto [it, added] = best.try_emplace(c.origin, c);
                if (!added && std::pair(!differs(c), c.line) < std::pair(!differs(it->second), it->second.line))
                    it->second = c;
            }
        std::erase_if(m_all, [&](Candidate &c) { return c.origin || best.contains(c.die.id()); });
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
    std::optional<Candidate> member(const Die &of, const std::string &name)
    {
        Die type = of.ref(DW_AT_type);
        if (!type || !strip(type))
            return std::nullopt;
        if (type.has(DW_AT_declaration)) { // another file has the rest
            const char *full = type.name();
            if (!full)
                return std::nullopt;
            const auto all = find(full);
            const auto it = std::find_if(all.begin(), all.end(), [](const auto &c) { return c.kind == Kind::Type && !c.declared; });
            if (it == all.end())
                return std::nullopt;
            type = it->die;
            if (!strip(type))
                return std::nullopt;
        }
        return memberIn(type, name, 0);
    }

private:
    // Goes through typedefs, pointers and arrays.
    static bool strip(Die &type)
    {
        for (int i = 0; i < 50; i++) {
            switch (type.tag()) {
            case DW_TAG_structure_type:
            case DW_TAG_class_type:
            case DW_TAG_union_type:
                return true;
            default: {
                Die next = type.ref(DW_AT_type);
                if (!next)
                    return false;
                type = std::move(next);
            }
            }
        }
        return false;
    }

    std::optional<Candidate> memberIn(Die type, const std::string &name, int depth)
    {
        if (depth > 20)
            return std::nullopt;
        std::optional<Candidate> inner;
        for (Die die = type.child(); die; die = die.next()) {
            const int tag = die.tag();
            const char *n = die.name();
            if (tag == DW_TAG_member || tag == DW_TAG_variable) {
                if (n && name == n)
                    return candidate(die, Kind::Member, 0);
                if (!n && !inner) // anonymous, so its members count as ours
                    if (const Die to = die.ref(DW_AT_type))
                        inner = memberIn(to, name, depth + 1);
            } else if (tag == DW_TAG_inheritance && !inner) {
                Die base = die.ref(DW_AT_type);
                if (base && strip(base))
                    inner = memberIn(base, name, depth + 1);
            } else if (tag == DW_TAG_variant_part) { // Rust
                inner = inner ? inner : memberIn(die, name, depth + 1);
            } else if (tag == DW_TAG_variant) {
                inner = inner ? inner : memberIn(die, name, depth + 1);
            }
        }
        return inner;
    }

    std::optional<Candidate> candidate(Die die, Kind kind, int functionLine)
    {
        const auto at = positionOf(die);
        if (!at.place)
            return std::nullopt;
        Candidate c{die, kind, &at.place->name, at.line, die.has(DW_AT_declaration), at.place->here, functionLine};
        if (kind == Kind::Function)
            if (const Die origin = die.ownRef(DW_AT_abstract_origin))
                c.origin = origin.id();
        return c;
    }

    struct Place {
        std::string name;
        bool here;
    };
    const Place &place(std::string name)
    {
        if (!name.empty() && name[0] != '/' && name[0] != '\\' && !(name.size() > 1 && name[1] == ':'))
            name = m_folder + "/" + name;
        const auto it = m_places.find(name);
        return it != m_places.end() ? it->second : m_places.emplace(name, Place{name, m_isHere(name)}).first->second;
    }

    static const DwarfFile::Line *firstAt(const std::vector<DwarfFile::Line> &lines, uint32_t address)
    {
        // The function before may end here, and then its last lines can come first in the list.
        // They are most likely somewhere else, while those of one function are close together.
        std::vector<const DwarfFile::Line *> here;
        bool end = false;
        for (auto l = std::lower_bound(lines.begin(), lines.end(), address, [](const auto &x, uint32_t a) { return x.address < a; });
             l != lines.end() && l->address == address; ++l) {
            end = end || l->end;
            if (!l->end)
                here.push_back(&*l);
        }
        for (size_t i = 0; end && i + 1 < here.size(); i++)
            if (here[i + 1]->line >= here[i]->line && here[i + 1]->line <= here[i]->line + 10)
                return here[i];
        return here.empty() ? nullptr : here[0];
    }

    struct Position {
        const Place *place = nullptr;
        int line = 0;
    };
    Position positionOf(const Die &die)
    {
        Position p;
        p.line = die.declaredLine();
        if (const auto *file = p.line > 0 ? die.declaredFile() : nullptr)
            p.place = &place(*file);
        // GCC can give the line of the prototype instead. The code is at the real place.
        // Parameters always have their real place.
        if (!m_gcc || die.tag() != DW_TAG_subprogram)
            return p;
        const Die child = die.has(DW_AT_declaration) ? Die() : die.child();
        const bool parameter = child && child.tag() == DW_TAG_formal_parameter;
        const int number = parameter ? child.declaredLine() : 0;
        if (const auto *file = number > 0 ? child.declaredFile() : nullptr) {
            if (const Place *real = &place(*file); real != p.place || number < p.line || number > p.line + 40)
                p = {real, number};
        } else if (const auto start = m_unitHere || named(die.name()) ? die.entry() : std::nullopt) {
            // Of several lines with this address, the first is that of the function itself.
            if (!m_lines)
                m_lines = m_dwarf.lines(m_dwarf.root(*m_unit));
            if (const auto *l = firstAt(m_lines->lines, *start); l && l->line > 0)
                // That is the line where the body starts, so keep the other one if it is just above.
                if (const Place *real = &place(m_lines->file(*l)); real != p.place || l->line < p.line || l->line > p.line + 40)
                    p = {real, l->line};
        }
        return p;
    }

    bool named(const char *name) const
    {
        // A Rust function or type can have its parameters in its name, as in "max<u32>".
        return name && std::strncmp(name, m_name.c_str(), m_name.size()) == 0 && (!name[m_name.size()] || name[m_name.size()] == '<');
    }

    void visit(const Die &parent, int functionLine)
    {
        for (Die die = parent.child(); die; die = die.next()) {
            std::optional<Kind> kind;
            bool inside = false;
            int function = functionLine;
            const int tag = die.tag();
            switch (tag) {
            case DW_TAG_subprogram: {
                kind = Kind::Function;
                inside = true;
                function = -1; // not a function whose local variables could be meant
                if (die.has(DW_AT_declaration))
                    break;
                if (const auto at = positionOf(die); at.place && at.place->here && at.line <= m_line) {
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
            if (kind && named(die.name())) {
                const bool local = functionLine && (tag == DW_TAG_variable || tag == DW_TAG_formal_parameter);
                Die at = die;
                if (tag == DW_TAG_enumerator && !die.has(DW_AT_decl_line)) { // the enum is what has a line
                    const Die whole = parent.ownRef(DW_AT_specification);
                    at = whole ? whole : parent;
                }
                if (const auto c = candidate(at, *kind, local ? functionLine : 0); c && (!local || (functionLine > 0 && c->here && c->line <= m_line)))
                    m_all.push_back(*c);
            }
            if (inside)
                visit(die, function);
        }
    }

    const DwarfFile &m_dwarf;
    int m_line;
    const std::function<bool(const std::string &)> &m_isHere;
    std::map<std::string, Place> m_places;
    std::string m_folder; // of the unit, and more about it
    bool m_gcc = false, m_unitHere = false;
    const DwarfFile::Unit *m_unit = nullptr;
    std::optional<DwarfFile::Lines> m_lines; // of that unit, once they are needed
    std::string m_name;
    std::vector<Candidate> m_all;
    int m_functionLine = 0; // the start of the function that the line is in
};

} // namespace

std::vector<Definition> findDefinitions(const std::string &path, const std::string &expression, int line,
                                        const std::function<bool(const std::string &)> &isHere)
{
    const auto name = parse(expression);
    if (!name)
        return {};
    if (!std::ifstream(path))
        throw std::runtime_error("cannot open " + path);
    const auto dwarf = DwarfFile::open(path);
    if (!dwarf)
        return {};

    Finder finder(*dwarf, line, isHere);
    auto found = finder.find(name->base);
    std::string last = name->base;
    if (!name->members.empty()) {
        last = name->members.back();
        std::optional<Candidate> at = found.empty() ? std::nullopt : std::optional(found[0]);
        for (const auto &m : name->members)
            if (at)
                at = finder.member(at->die, m);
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
