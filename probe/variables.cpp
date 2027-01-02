#include "probe/variables.h"
#include "probe/dwarf_file.h"
#include "probe/elf_file.h"
#include "probe/elf_symbols.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <dwarf.h>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

namespace probe {

const char *typeName(Type t)
{
    static const char *const names[] = {"u8", "i8", "u16", "i16", "u32", "i32", "float", "double", "u64", "i64"};
    return names[size_t(t)];
}

uint32_t typeSize(Type t)
{
    return t <= Type::I8 ? 1 : t <= Type::I16 ? 2 : t >= Type::F64 ? 8 : 4;
}

double decodeWord(const Variable &v, uint32_t word)
{
    word >>= 8 * (v.address & 3) + v.bitOffset;
    if (v.bitSize) {
        const uint32_t unused = 32u - v.bitSize;
        word <<= unused;
        return v.type == Type::I8 || v.type == Type::I16 || v.type == Type::I32
                   ? double(int32_t(word) >> unused) : double(word >> unused);
    }
    switch (v.type) {
    case Type::U8: return uint8_t(word);
    case Type::I8: return int8_t(word);
    case Type::U16: return uint16_t(word);
    case Type::I16: return int16_t(word);
    case Type::U32: return word;
    case Type::I32: return int32_t(word);
    case Type::F32: return double(std::bit_cast<float>(word));
    case Type::F64:
    case Type::U64:
    case Type::I64: break;
    }
    return 0;
}

WordPlan::WordPlan(const std::vector<Variable> &variables)
{
    const auto twice = [](const Variable &v) { return v.type == Type::U64 || v.type == Type::I64; };
    const auto tidy = [](std::vector<uint32_t> &all) {
        std::sort(all.begin(), all.end());
        all.erase(std::unique(all.begin(), all.end()), all.end());
    };
    const auto find = [](const std::vector<uint32_t> &all, uint32_t address) {
        return size_t(std::lower_bound(all.begin(), all.end(), address) - all.begin());
    };
    std::vector<uint32_t> before, words;
    for (const auto &v : variables) {
        words.push_back(v.address & ~3u);
        if (typeSize(v.type) == 8)
            words.push_back((v.address & ~3u) + 4);
        if (twice(v))
            before.push_back((v.address & ~3u) + 4);
    }
    tidy(before);
    tidy(words);
    for (const auto &v : variables)
        m_places.push_back({v, before.size() + find(words, v.address & ~3u), twice(v) ? find(before, (v.address & ~3u) + 4) : 0});
    m_addresses = std::move(before);
    m_addresses.insert(m_addresses.end(), words.begin(), words.end());
}

double WordPlan::value(size_t variable, const uint32_t *words) const
{
    const auto &[v, word, before] = m_places[variable];
    if (typeSize(v.type) < 8)
        return decodeWord(v, words[word]);
    const uint32_t low = words[word];
    uint32_t high = words[word + 1]; // the next address, so it is the next word as well
    if (v.type != Type::F64) {
        const uint32_t old = words[before];
        const bool upper = low >> 31;
        if ((high == old + 1 && upper) || (high == old - 1 && !upper)) // the low half is from before that
            high = old;
    }
    const uint64_t all = uint64_t(high) << 32 | low;
    return v.type == Type::F64 ? std::bit_cast<double>(all) : v.type == Type::I64 ? double(int64_t(all)) : double(all);
}

uint32_t Program::childCount(const Node &node) const
{
    const TypeInfo &t = types[size_t(node.type)];
    return t.kind == TypeInfo::Kind::Struct ? uint32_t(t.members.size())
           : t.kind == TypeInfo::Kind::Array ? t.count : 0;
}

Node Program::child(const Node &node, uint32_t index) const
{
    const TypeInfo &t = types[size_t(node.type)];
    if (t.kind == TypeInfo::Kind::Array) {
        const std::string label = "[" + std::to_string(index) + "]";
        return {node.path + label, label, node.address + index * types[size_t(t.element)].size, t.element, 0, 0, node.guards, node.via, node.target};
    }
    const auto &m = t.members.at(index);
    Node result{node.path + "." + m.name, m.name, node.address + m.offset, m.type, m.bitOffset, m.bitSize, node.guards, node.via, node.target};
    if (m.variant >= 0)
        result.guards.push_back({node.address, node.type, m.variant});
    return result;
}

bool Program::isPointer(const Node &node) const
{
    const TypeInfo &t = types[size_t(node.type)];
    return t.pointee >= 0 && !node.bitSize && types[size_t(t.pointee)].kind != TypeInfo::Kind::Unsupported;
}

std::vector<Node> Program::pointed(const Node &node) const
{
    std::vector<Node> all;
    if (!isPointer(node))
        return all;
    const int type = types[size_t(node.type)].pointee;
    const Node whole{node.path + "[0]", "[0]", 0, type, 0, 0, {}, std::make_shared<const Node>(node), 0};
    if (types[size_t(type)].kind != TypeInfo::Kind::Struct)
        return {whole};
    for (uint32_t i = 0; i < childCount(whole); i++) {
        all.push_back(child(whole, i));
        all.back().path = node.path + "->" + all.back().label;
    }
    return all;
}

int TypeInfo::variant(uint64_t tag) const
{
    int other = -1;
    for (size_t i = 0; i < variants.size(); i++) {
        if (variants[i].value == tag)
            return int(i);
        if (!variants[i].value)
            other = int(i);
    }
    return other;
}

std::optional<Variable> Program::scalar(const Node &node) const
{
    const TypeInfo &t = types[size_t(node.type)];
    if (node.via)
        return std::nullopt;
    if (t.kind == TypeInfo::Kind::Wide && !node.bitSize && (node.address & 3) == 0) {
        const bool isSigned = t.encoding == TypeInfo::Encoding::Signed;
        return Variable{node.path, node.address, t.encoding == TypeInfo::Encoding::Float ? Type::F64 : isSigned ? Type::I64 : Type::U64};
    }
    if (t.kind != TypeInfo::Kind::Scalar)
        return std::nullopt;
    const uint32_t bits = node.bitSize ? node.bitOffset + node.bitSize : 8 * typeSize(t.scalar);
    if (8 * (node.address & 3) + bits > 32) // packed data that straddles two words
        return std::nullopt;
    return Variable{node.path, node.address, t.scalar, node.bitOffset, node.bitSize};
}

std::optional<Variable> Program::find(std::string_view path) const
{
    const auto n = node(path);
    return n ? scalar(*n) : std::nullopt;
}

std::optional<Node> Program::node(std::string_view path) const
{
    // A child's path always extends its parent's by '.', '[' or "->".
    const auto leadsTo = [&](const Node &n) {
        return path.starts_with(n.path) &&
               (path.size() == n.path.size() || path[n.path.size()] == '.' || path[n.path.size()] == '[' || path.substr(n.path.size(), 2) == "->");
    };
    for (const Node &root : variables) {
        if (!leadsTo(root))
            continue;
        Node node = root;
        while (node.path.size() != path.size()) {
            const TypeInfo &t = types[size_t(node.type)];
            std::optional<Node> next;
            if (t.kind == TypeInfo::Kind::Array) { // no scan: arrays can be long
                uint32_t index = 0;
                const char *digits = path.data() + node.path.size() + 1, *end = path.data() + path.size();
                if (path[node.path.size()] == '[' && std::from_chars(digits, end, index).ec == std::errc() &&
                    index < t.count)
                    next = child(node, index);
            } else if (isPointer(node)) {
                for (Node &c : pointed(node))
                    if (leadsTo(c)) {
                        next = std::move(c);
                        break;
                    }
            } else {
                for (uint32_t i = 0; i < childCount(node) && !next; i++)
                    if (Node c = child(node, i); leadsTo(c))
                        next = std::move(c);
            }
            if (!next || !leadsTo(*next))
                break;
            node = std::move(*next);
        }
        if (node.path.size() == path.size())
            return node;
    }
    return std::nullopt;
}

namespace {

std::optional<Type> integerType(uint64_t size, bool isSigned)
{
    switch (size) {
    case 1: return isSigned ? Type::I8 : Type::U8;
    case 2: return isSigned ? Type::I16 : Type::U16;
    case 4: return isSigned ? Type::I32 : Type::U32;
    default: return std::nullopt;
    }
}

// Builds Program::types, one entry per distinct type in the debug info.
class TypeReader {
public:
    explicit TypeReader(std::vector<TypeInfo> &types) : m_types(types) { }

    // The type that `die` (a variable, member or array) refers to.
    int typeOf(const Die &die)
    {
        const Die type = die.ref(DW_AT_type);
        if (!type)
            return add({});
        // Keep the typedef's name: "gains_t" says more than an unnamed struct does.
        const char *name = plainName(type);
        const Die bare = type.bare();
        return bare ? idOf(bare, name) : add({});
    }

    // `type` itself, without typedefs or qualifiers, by the name it goes by.
    int idOf(Die type, const char *name)
    {
        const auto key = std::pair(type.id(), std::string(name ? name : ""));
        if (const auto it = m_known.find(key); it != m_known.end())
            return it->second;
        const int id = add({});
        m_known.emplace(key, id);
        TypeInfo info = read(type);
        if (info.kind != TypeInfo::Kind::Array)
            info.name = name ? name : info.name;
        if (info.encoding == TypeInfo::Encoding::Pointer && info.text == TypeInfo::Text::No)
            m_pointers.push_back({id, type.ref(DW_AT_type)});
        m_types[size_t(id)] = std::move(info);
        return id;
    }

    // Reads what the pointers lead to, and the pointers in that, and so on. Those that a unit only
    // declares are looked up by name in the others.
    void follow(const std::vector<Die> &units)
    {
        std::map<std::string, std::vector<int>> declared;
        std::set<std::string> given; // looked for already
        while (!m_pointers.empty()) {
            while (!m_pointers.empty()) {
                const auto [id, to] = std::move(m_pointers.back());
                m_pointers.pop_back();
                const Die bare = to ? to.bare() : Die();
                if (!bare || bare.tag() == DW_TAG_subroutine_type)
                    continue;
                if (!bare.has(DW_AT_declaration))
                    m_types[size_t(id)].pointee = idOf(bare, plainName(to));
                else if (const char *name = bare.name())
                    declared[name].push_back(id);
            }
            if (std::all_of(declared.begin(), declared.end(), [&](const auto &d) { return given.contains(d.first); }))
                break;
            std::map<std::string, Die> found;
            for (const Die &unit : units)
                for (Die die = unit.child(); die; die = die.next()) {
                    const int tag = die.tag();
                    if (tag != DW_TAG_structure_type && tag != DW_TAG_class_type && tag != DW_TAG_union_type)
                        continue;
                    const char *name = die.name();
                    if (name && declared.contains(name) && !given.contains(name) && !die.has(DW_AT_declaration))
                        found.try_emplace(name, die);
                }
            for (const auto &[name, ids] : declared)
                given.insert(name);
            for (const auto &[name, die] : found)
                m_defined[name] = idOf(die, name.c_str());
        }
        for (const auto &[name, ids] : declared)
            if (const auto it = m_defined.find(name); it != m_defined.end())
                for (const int id : ids)
                    m_types[size_t(id)].pointee = it->second;
    }

    int add(TypeInfo info)
    {
        m_types.push_back(std::move(info));
        return int(m_types.size()) - 1;
    }

private:
    // The type's name, whether or not it is const or volatile. Null if it has none.
    static const char *plainName(Die type)
    {
        for (int i = 0; type && i < 100; i++) {
            if (const char *name = type.name())
                return name;
            const int tag = type.tag();
            if (tag != DW_TAG_const_type && tag != DW_TAG_volatile_type && tag != DW_TAG_restrict_type && tag != DW_TAG_atomic_type)
                return nullptr;
            type = type.ref(DW_AT_type);
        }
        return nullptr;
    }

    // Names what a pointer points to. Does not add that type, which may lead to many others.
    static std::string pointeeName(const Die &pointer)
    {
        const Die to = pointer.ref(DW_AT_type);
        if (!to)
            return "void";
        if (const char *name = plainName(to))
            return name;
        const Die bare = to.bare();
        if (!bare)
            return "void"; // const void
        switch (bare.tag()) {
        case DW_TAG_pointer_type: return pointeeName(bare) + " *";
        case DW_TAG_subroutine_type: return "function";
        case DW_TAG_array_type: return "array";
        case DW_TAG_union_type: return "union";
        case DW_TAG_enumeration_type: return "enum";
        default: return "struct";
        }
    }

    static void setWide(TypeInfo &info, TypeInfo::Encoding encoding)
    {
        info.encoding = encoding;
        if (info.kind == TypeInfo::Kind::Unsupported && info.size == 8)
            info.kind = TypeInfo::Kind::Wide;
    }

    static void setScalar(TypeInfo &info, std::optional<Type> scalar)
    {
        if (scalar) {
            info.kind = TypeInfo::Kind::Scalar;
            info.scalar = *scalar;
        }
    }

    TypeInfo read(const Die &type)
    {
        TypeInfo info;
        uint64_t size = type.number(DW_AT_byte_size).value_or(0); // arrays rarely have one
        if (size > UINT32_MAX)
            size = 0;
        info.size = uint32_t(size);
        switch (type.tag()) {
        case DW_TAG_pointer_type:
        case DW_TAG_reference_type:
        case DW_TAG_rvalue_reference_type: {
            const std::string to = pointeeName(type);
            info.name = to + (type.tag() == DW_TAG_pointer_type ? " *" : " &");
            info.size = 4;
            info.text = to == "char" ? TypeInfo::Text::Terminated
                        : to == "u8" ? TypeInfo::Text::Counted : TypeInfo::Text::No;
            info.encoding = TypeInfo::Encoding::Pointer;
            setScalar(info, Type::U32);
            break;
        }
        case DW_TAG_enumeration_type: { // the underlying type, where given, knows the sign
            const Die to = type.ownRef(DW_AT_type), base = to ? to.bare() : Die();
            const auto encoding = base ? base.number(DW_AT_encoding) : std::nullopt;
            const bool isSigned = encoding == DW_ATE_signed || encoding == DW_ATE_signed_char;
            setScalar(info, integerType(size, isSigned));
            setWide(info, isSigned ? TypeInfo::Encoding::Signed : TypeInfo::Encoding::Unsigned);
            info.name = "enum";
            for (Die die = type.child(); die; die = die.next())
                if (const char *name = die.name(); name && die.tag() == DW_TAG_enumerator)
                    if (const auto value = die.signedNumber(DW_AT_const_value))
                        info.enumerators.push_back({name, *value});
            break;
        }
        case DW_TAG_base_type:
            switch (const auto encoding = type.number(DW_AT_encoding).value_or(0)) {
            case DW_ATE_float:
                if (size == 4)
                    setScalar(info, Type::F32);
                setWide(info, TypeInfo::Encoding::Float);
                break;
            case DW_ATE_signed:
            case DW_ATE_signed_char:
                setScalar(info, integerType(size, true));
                setWide(info, TypeInfo::Encoding::Signed);
                break;
            case DW_ATE_boolean:
            case DW_ATE_unsigned:
            case DW_ATE_unsigned_char:
            case DW_ATE_UTF:
                setScalar(info, integerType(size, false));
                setWide(info, encoding == DW_ATE_boolean ? TypeInfo::Encoding::Bool
                              : encoding == DW_ATE_UTF ? TypeInfo::Encoding::Unicode : TypeInfo::Encoding::Unsigned);
                break;
            default:
                break;
            }
            // Not uint8_t or int8_t, which are other types: those are numbers.
            if (const char *name = type.name(); name && size == 1 && std::strcmp(name, "char") == 0)
                info.encoding = TypeInfo::Encoding::Char;
            break;
        case DW_TAG_structure_type:
        case DW_TAG_class_type:
        case DW_TAG_union_type:
            info.name = type.tag() == DW_TAG_union_type ? "union" : "struct";
            readMembers(type, info);
            break;
        case DW_TAG_array_type:
            return readArray(type, info.size);
        default:
            break;
        }
        return info;
    }

    void readMembers(const Die &type, TypeInfo &info)
    {
        for (Die die = type.child(); die; die = die.next()) {
            const int tag = die.tag();
            if (tag == DW_TAG_variant_part)
                readVariants(die, info);
            if (tag != DW_TAG_member && tag != DW_TAG_inheritance)
                continue;
            if (die.has(DW_AT_external) || die.has(DW_AT_const_value))
                continue; // C++ static member
            TypeInfo::Member m{};
            m.offset = uint32_t(die.number(DW_AT_data_member_location).value_or(0));
            m.type = typeOf(die);
            if (const auto bits = die.number(DW_AT_bit_size)) {
                uint64_t start; // counted from the start of the struct
                if (const auto offset = die.number(DW_AT_data_bit_offset)) {
                    start = *offset;
                } else { // DWARF 3 and older count from the top of the storage unit
                    const uint64_t unit = 8 * die.number(DW_AT_byte_size)
                                                  .value_or(m_types[size_t(m.type)].size);
                    start = 8ull * m.offset + unit - die.number(DW_AT_bit_offset).value_or(0) - *bits;
                }
                if (*bits == 0 || *bits > 32)
                    continue;
                m.offset = uint32_t(start / 8);
                m.bitOffset = uint8_t(start % 8);
                m.bitSize = uint8_t(*bits);
            }
            const char *name = die.name();
            const TypeInfo &t = m_types[size_t(m.type)];
            if (name) {
                m.name = name;
                info.members.push_back(std::move(m));
            } else if (t.kind == TypeInfo::Kind::Struct) { // anonymous member or base class
                const auto inner = t.members;
                for (auto i : inner) {
                    i.offset += m.offset;
                    info.members.push_back(std::move(i));
                }
            }
        }
        if (!info.members.empty())
            info.kind = TypeInfo::Kind::Struct;
    }

    // A Rust enum whose cases hold data. The compiler describes each case as a member.
    void readVariants(const Die &part, TypeInfo &info)
    {
        if (!info.variants.empty())
            return;
        if (const Die tag = part.ownRef(DW_AT_discr)) {
            info.tagOffset = uint32_t(tag.number(DW_AT_data_member_location).value_or(0));
            info.tagSize = m_types[size_t(typeOf(tag))].size;
        }
        if (info.tagSize > 8)
            return;
        for (Die die = part.child(); die; die = die.next()) {
            const Die member = die.tag() == DW_TAG_variant ? die.child() : Die();
            if (!member)
                continue;
            const char *name = member.name();
            if (member.tag() != DW_TAG_member || !name)
                continue;
            auto value = die.number(DW_AT_discr_value);
            if (value && info.tagSize < 8)
                *value &= (uint64_t(1) << (8 * info.tagSize)) - 1;
            const auto offset = uint32_t(member.number(DW_AT_data_member_location).value_or(0));
            info.members.push_back({name, offset, typeOf(member), 0, 0, int(info.variants.size())});
            info.variants.push_back({name, value});
        }
    }

    TypeInfo readArray(const Die &type, uint32_t size)
    {
        std::vector<uint32_t> counts;
        for (Die die = type.child(); die; die = die.next()) {
            if (die.tag() != DW_TAG_subrange_type)
                continue;
            uint64_t n = 0; // stays 0 for flexible array members
            if (const auto count = die.number(DW_AT_count))
                n = *count;
            else if (const auto upper = die.number(DW_AT_upper_bound))
                n = *upper + 1;
            counts.push_back(n > UINT32_MAX ? 0 : uint32_t(n));
        }

        int element = typeOf(type);
        std::string suffix;
        TypeInfo info;
        const std::string base = m_types[size_t(element)].name;
        for (size_t d = counts.size(); d-- > 0;) { // innermost dimension first
            suffix = "[" + std::to_string(counts[d]) + "]" + suffix;
            const uint32_t each = m_types[size_t(element)].size;
            info = {};
            info.kind = counts[d] && each ? TypeInfo::Kind::Array : TypeInfo::Kind::Unsupported;
            info.name = base + suffix;
            info.element = element;
            info.count = counts[d];
            info.size = each * counts[d];
            if (d > 0)
                element = add(info);
        }
        if (counts.size() == 1 && size && info.count)
            info.size = size;
        return info;
    }

    std::vector<TypeInfo> &m_types;
    std::map<std::pair<uint64_t, std::string>, int> m_known;
    std::vector<std::pair<int, Die>> m_pointers; // to be followed
    std::map<std::string, int> m_defined;
};

using Found = std::map<std::pair<std::string, uint32_t>, int>;

void visit(const Die &parent, const std::string &scope, TypeReader &types, Found &found)
{
    for (Die die = parent.child(); die; die = die.next()) {
        const char *name = die.name();
        switch (die.tag()) {
        case DW_TAG_variable: {
            // Address 0 is what the linker leaves behind for variables it dropped.
            const auto address = die.fixedAddress();
            if (name && address && *address != 0 && !found.contains({scope + name, *address}))
                found.emplace(std::pair(scope + name, *address), types.typeOf(die));
            break;
        }
        case DW_TAG_namespace:
        case DW_TAG_subprogram:
            visit(die, name ? scope + name + "::" : scope, types, found);
            break;
        case DW_TAG_lexical_block:
            visit(die, scope, types, found);
            break;
        default:
            break;
        }
    }
}

void findKernelTypes(const Die &unit, TypeReader &types, std::map<std::string, int> &found)
{
    static const std::string_view names[] = {"tskTaskControlBlock", "QueueDefinition", "EventGroupDef_t", "MemPoolDef_t",
                                              "TX_THREAD_STRUCT", "TX_QUEUE_STRUCT", "TX_SEMAPHORE_STRUCT", "TX_MUTEX_STRUCT",
                                              "TX_EVENT_FLAGS_GROUP_STRUCT", "TX_BLOCK_POOL_STRUCT", "TX_BYTE_POOL_STRUCT",
                                              "osRtxThread_s", "osRtxMutex_s", "k_thread"};
    for (Die die = unit.child(); die; die = die.next()) {
        const char *name = die.tag() == DW_TAG_structure_type ? die.name() : nullptr;
        if (name && !die.has(DW_AT_declaration) && !found.contains(name) &&
            std::find(std::begin(names), std::end(names), name) != std::end(names))
            found.emplace(name, types.idOf(die, name));
    }
}

// Two builds can well start with the same code. Only what a program does not change itself.
void readSpots(ElfFile &file, const Elf32_Phdr &segment, Program &program)
{
    std::vector<Elf32_Shdr> parts;
    uint32_t words = 0;
    for (const auto &s : file.sections()) {
        const bool id = s.sh_type == SHT_NOTE && s.sh_size <= 64; // most likely the linker's build ID
        if (!(s.sh_flags & SHF_ALLOC) || s.sh_flags & SHF_WRITE || s.sh_addr % 4 || s.sh_size < 4 || s.sh_addr < segment.p_vaddr ||
            uint64_t(s.sh_addr) + s.sh_size > uint64_t(segment.p_vaddr) + segment.p_filesz)
            continue;
        if (id) {
            const auto all = file.list<uint32_t>(s.sh_offset, s.sh_size / 4);
            for (uint32_t i = 0; i < all.size(); i++)
                program.spots.push_back({s.sh_addr + 4 * i, all[i]});
        } else if (s.sh_type == SHT_PROGBITS && s.sh_flags & SHF_EXECINSTR) {
            parts.push_back(s);
            words += s.sh_size / 4;
        }
    }
    constexpr uint32_t count = 64;
    for (uint32_t i = 0; i < count && words > count; i++) {
        uint32_t at = uint32_t((2 * uint64_t(i) + 1) * words / (2 * count));
        for (const auto &s : parts) {
            if (at < s.sh_size / 4) {
                program.spots.push_back({s.sh_addr + 4 * at, file.list<uint32_t>(s.sh_offset + 4 * at, 1)[0]});
                break;
            }
            at -= s.sh_size / 4;
        }
    }
}

void readCode(const std::string &path, Program &program)
{
    ElfFile file(path);
    const auto loads = file.loads();
    for (const auto &ph : loads)
        if (ph.p_memsz > 0)
            program.segments.push_back({ph.p_vaddr, ph.p_memsz, (ph.p_flags & PF_W) != 0});
    program.riscv = file.riscv();
    program.espressif = program.riscv && std::any_of(program.segments.begin(), program.segments.end(), [](const auto &s) {
        return (s.address >= 0x40800000 && s.address < 0x40880000) || (s.address >= 0x50000000 && s.address < 0x50004000); // or for its low-power core
    });
    for (const auto &ph : loads)
        if ((ph.p_flags & PF_X) && ph.p_filesz >= 4) {
            program.code = file.list<uint32_t>(ph.p_offset, std::min(ph.p_filesz, 256u) / 4);
            program.codeAddress = ph.p_vaddr;
            readSpots(file, ph, program);
            return;
        }
}

} // namespace

Program readProgram(const std::string &path)
{
    Program program;
    const auto symbols = readVariables(path); // also rejects anything but a 32-bit LE ELF

    readCode(path, program);

    if (const auto rtt = symbols.find("_SEGGER_RTT"); rtt != symbols.end())
        program.rttAddress = rtt->second.address;

    Found found;
    TypeReader types(program.types);
    if (const auto dwarf = DwarfFile::open(path)) {
        std::vector<Die> units;
        for (const auto &unit : dwarf->units())
            if (unit.type == DW_UT_compile || unit.type == DW_UT_partial)
                if (const Die root = dwarf->root(unit)) {
                    visit(root, "", types, found);
                    findKernelTypes(root, types, program.kernelTypes);
                    units.push_back(root);
                }
        types.follow(units);
    }
    program.typed = !found.empty();
    for (const auto &[key, type] : found)
        program.variables.push_back({key.first, key.first, key.second, type});
    if (!program.typed) {
        for (const auto &[name, symbol] : symbols)
            if (const auto scalar = integerType(symbol.size, false)) {
                TypeInfo info{TypeInfo::Kind::Scalar, std::string(typeName(*scalar)) + "?", symbol.size, *scalar, {}};
                program.variables.push_back({name, name, symbol.address, types.add(std::move(info))});
            }
        std::sort(program.variables.begin(), program.variables.end(),
                  [](const auto &a, const auto &b) { return a.path < b.path; });
    }
    return program;
}

} // namespace probe
