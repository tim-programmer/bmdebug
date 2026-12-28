#include "probe/variables.h"
#include "probe/elf_symbols.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <dwarf.h>
#include <elfutils/libdw.h>
#include <fcntl.h>
#include <gelf.h>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unistd.h>

namespace probe {

const char *typeName(Type t)
{
    static const char *const names[] = {"u8", "i8", "u16", "i16", "u32", "i32", "float", "double"};
    return names[size_t(t)];
}

uint32_t typeSize(Type t)
{
    return t <= Type::I8 ? 1 : t <= Type::I16 ? 2 : t == Type::F64 ? 8 : 4;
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
    case Type::F64: break;
    }
    return 0;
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
        return {node.path + label, label, node.address + index * types[size_t(t.element)].size, t.element, 0, 0, node.guards};
    }
    const auto &m = t.members.at(index);
    Node result{node.path + "." + m.name, m.name, node.address + m.offset, m.type, m.bitOffset, m.bitSize, node.guards};
    if (m.variant >= 0)
        result.guards.push_back({node.address, node.type, m.variant});
    return result;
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
    // A child's path always extends its parent's by '.' or '['.
    const auto leadsTo = [&](const Node &n) {
        return path.starts_with(n.path) &&
               (path.size() == n.path.size() || path[n.path.size()] == '.' || path[n.path.size()] == '[');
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

std::optional<uint64_t> number(Dwarf_Die *die, unsigned name)
{
    Dwarf_Attribute attr;
    Dwarf_Word value;
    if (dwarf_formudata(dwarf_attr_integrate(die, name, &attr), &value) != 0)
        return std::nullopt;
    return value;
}

// Builds Program::types, one entry per distinct type in the debug info.
class TypeReader {
public:
    explicit TypeReader(std::vector<TypeInfo> &types) : m_types(types) { }

    // The type that `die` (a variable, member or array) refers to.
    int typeOf(Dwarf_Die *die)
    {
        Dwarf_Attribute attr;
        Dwarf_Die type;
        if (!dwarf_formref_die(dwarf_attr_integrate(die, DW_AT_type, &attr), &type))
            return add({});
        // Keep the typedef's name: "gains_t" says more than an unnamed struct does.
        const char *name = plainName(type);
        if (dwarf_peel_type(&type, &type) != 0)
            return add({});
        return idOf(type, name);
    }

    // `type` itself, without typedefs or qualifiers, by the name it goes by.
    int idOf(Dwarf_Die type, const char *name)
    {
        const auto key = std::pair(dwarf_dieoffset(&type), std::string(name ? name : ""));
        if (const auto it = m_known.find(key); it != m_known.end())
            return it->second;
        const int id = add({});
        m_known.emplace(key, id);
        TypeInfo info = read(&type);
        if (info.kind != TypeInfo::Kind::Array)
            info.name = name ? name : info.name;
        m_types[size_t(id)] = std::move(info);
        return id;
    }

    int add(TypeInfo info)
    {
        m_types.push_back(std::move(info));
        return int(m_types.size()) - 1;
    }

private:
    // The type's name, whether or not it is const or volatile. Null if it has none.
    static const char *plainName(Dwarf_Die type)
    {
        for (Dwarf_Attribute attr;;) {
            if (const char *name = dwarf_diename(&type))
                return name;
            const int tag = dwarf_tag(&type);
            if ((tag != DW_TAG_const_type && tag != DW_TAG_volatile_type && tag != DW_TAG_restrict_type &&
                 tag != DW_TAG_atomic_type) ||
                !dwarf_formref_die(dwarf_attr_integrate(&type, DW_AT_type, &attr), &type))
                return nullptr;
        }
    }

    // Names what a pointer points to. Does not add that type, which may lead to many others.
    static std::string pointeeName(Dwarf_Die *pointer)
    {
        Dwarf_Attribute attr;
        Dwarf_Die to, bare;
        if (!dwarf_formref_die(dwarf_attr_integrate(pointer, DW_AT_type, &attr), &to))
            return "void";
        if (const char *name = plainName(to))
            return name;
        if (dwarf_peel_type(&to, &bare) != 0)
            return "void"; // const void
        switch (dwarf_tag(&bare)) {
        case DW_TAG_pointer_type: return pointeeName(&bare) + " *";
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

    TypeInfo read(Dwarf_Die *type)
    {
        TypeInfo info;
        Dwarf_Word size = 0;
        if (dwarf_aggregate_size(type, &size) != 0 || size > UINT32_MAX)
            size = 0;
        info.size = uint32_t(size);
        switch (dwarf_tag(type)) {
        case DW_TAG_pointer_type:
        case DW_TAG_reference_type:
        case DW_TAG_rvalue_reference_type: {
            const std::string to = pointeeName(type);
            info.name = to + (dwarf_tag(type) == DW_TAG_pointer_type ? " *" : " &");
            info.size = 4;
            info.text = to == "char" ? TypeInfo::Text::Terminated
                        : to == "u8" ? TypeInfo::Text::Counted : TypeInfo::Text::No;
            info.encoding = TypeInfo::Encoding::Pointer;
            setScalar(info, Type::U32);
            break;
        }
        case DW_TAG_enumeration_type: { // the underlying type, where given, knows the sign
            Dwarf_Attribute attr;
            Dwarf_Die base;
            const bool typed = dwarf_formref_die(dwarf_attr(type, DW_AT_type, &attr), &base) &&
                               dwarf_peel_type(&base, &base) == 0;
            const auto encoding = typed ? number(&base, DW_AT_encoding) : std::nullopt;
            const bool isSigned = encoding == DW_ATE_signed || encoding == DW_ATE_signed_char;
            setScalar(info, integerType(size, isSigned));
            setWide(info, isSigned ? TypeInfo::Encoding::Signed : TypeInfo::Encoding::Unsigned);
            info.name = "enum";
            Dwarf_Die die;
            if (dwarf_child(type, &die) == 0)
                do {
                    Dwarf_Attribute value;
                    Dwarf_Sword v = 0;
                    const char *name = dwarf_diename(&die);
                    if (dwarf_tag(&die) == DW_TAG_enumerator && name &&
                        dwarf_formsdata(dwarf_attr(&die, DW_AT_const_value, &value), &v) == 0)
                        info.enumerators.push_back({name, v});
                } while (dwarf_siblingof(&die, &die) == 0);
            break;
        }
        case DW_TAG_base_type:
            switch (const auto encoding = number(type, DW_AT_encoding).value_or(0)) {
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
            if (const char *name = dwarf_diename(type); name && size == 1 && std::strcmp(name, "char") == 0)
                info.encoding = TypeInfo::Encoding::Char;
            break;
        case DW_TAG_structure_type:
        case DW_TAG_class_type:
        case DW_TAG_union_type:
            info.name = dwarf_tag(type) == DW_TAG_union_type ? "union" : "struct";
            readMembers(type, info);
            break;
        case DW_TAG_array_type:
            return readArray(type, info.size);
        default:
            break;
        }
        return info;
    }

    void readMembers(Dwarf_Die *type, TypeInfo &info)
    {
        Dwarf_Die die;
        if (dwarf_child(type, &die) != 0)
            return;
        do {
            const int tag = dwarf_tag(&die);
            if (tag == DW_TAG_variant_part)
                readVariants(&die, info);
            if (tag != DW_TAG_member && tag != DW_TAG_inheritance)
                continue;
            if (dwarf_hasattr(&die, DW_AT_external) || dwarf_hasattr(&die, DW_AT_const_value))
                continue; // C++ static member
            TypeInfo::Member m{};
            m.offset = uint32_t(number(&die, DW_AT_data_member_location).value_or(0));
            m.type = typeOf(&die);
            if (const auto bits = number(&die, DW_AT_bit_size)) {
                uint64_t start; // counted from the start of the struct
                if (const auto offset = number(&die, DW_AT_data_bit_offset)) {
                    start = *offset;
                } else { // DWARF 3 and older count from the top of the storage unit
                    const uint64_t unit = 8 * number(&die, DW_AT_byte_size)
                                                  .value_or(m_types[size_t(m.type)].size);
                    start = 8ull * m.offset + unit - number(&die, DW_AT_bit_offset).value_or(0) - *bits;
                }
                if (*bits == 0 || *bits > 32)
                    continue;
                m.offset = uint32_t(start / 8);
                m.bitOffset = uint8_t(start % 8);
                m.bitSize = uint8_t(*bits);
            }
            const char *name = dwarf_diename(&die);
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
        } while (dwarf_siblingof(&die, &die) == 0);
        if (!info.members.empty())
            info.kind = TypeInfo::Kind::Struct;
    }

    // A Rust enum whose cases hold data. The compiler describes each case as a member.
    void readVariants(Dwarf_Die *part, TypeInfo &info)
    {
        Dwarf_Attribute attr;
        Dwarf_Die tag, die;
        if (!info.variants.empty())
            return;
        if (dwarf_formref_die(dwarf_attr(part, DW_AT_discr, &attr), &tag)) {
            info.tagOffset = uint32_t(number(&tag, DW_AT_data_member_location).value_or(0));
            info.tagSize = m_types[size_t(typeOf(&tag))].size;
        }
        if (info.tagSize > 8 || dwarf_child(part, &die) != 0)
            return;
        do {
            Dwarf_Die member;
            if (dwarf_tag(&die) != DW_TAG_variant || dwarf_child(&die, &member) != 0)
                continue;
            const char *name = dwarf_diename(&member);
            if (dwarf_tag(&member) != DW_TAG_member || !name)
                continue;
            auto value = number(&die, DW_AT_discr_value);
            if (value && info.tagSize < 8)
                *value &= (uint64_t(1) << (8 * info.tagSize)) - 1;
            const auto offset = uint32_t(number(&member, DW_AT_data_member_location).value_or(0));
            info.members.push_back({name, offset, typeOf(&member), 0, 0, int(info.variants.size())});
            info.variants.push_back({name, value});
        } while (dwarf_siblingof(&die, &die) == 0);
    }

    TypeInfo readArray(Dwarf_Die *type, uint32_t size)
    {
        std::vector<uint32_t> counts;
        Dwarf_Die die;
        if (dwarf_child(type, &die) == 0)
            do {
                if (dwarf_tag(&die) != DW_TAG_subrange_type)
                    continue;
                uint64_t n = 0; // stays 0 for flexible array members
                if (const auto count = number(&die, DW_AT_count))
                    n = *count;
                else if (const auto upper = number(&die, DW_AT_upper_bound))
                    n = *upper + 1;
                counts.push_back(n > UINT32_MAX ? 0 : uint32_t(n));
            } while (dwarf_siblingof(&die, &die) == 0);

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
    std::map<std::pair<Dwarf_Off, std::string>, int> m_known;
};

std::optional<uint32_t> fixedAddress(Dwarf_Die *die)
{
    Dwarf_Attribute attr;
    Dwarf_Op *ops;
    size_t count;
    if (dwarf_getlocation(dwarf_attr(die, DW_AT_location, &attr), &ops, &count) != 0 || count < 1 || count > 2)
        return std::nullopt;
    Dwarf_Addr address = ops[0].number;
    if (ops[0].atom == DW_OP_addrx || ops[0].atom == DW_OP_GNU_addr_index) { // clang, with DWARF 5
        Dwarf_Attribute indexed;
        if (dwarf_getlocation_attr(&attr, &ops[0], &indexed) != 0 || dwarf_formaddr(&indexed, &address) != 0)
            return std::nullopt;
    } else if (ops[0].atom != DW_OP_addr) {
        return std::nullopt;
    }
    if (count == 2) { // one of several statics that clang has merged
        if (ops[1].atom != DW_OP_plus_uconst)
            return std::nullopt;
        address += ops[1].number;
    }
    return uint32_t(address);
}

using Found = std::map<std::pair<std::string, uint32_t>, int>;

void visit(Dwarf_Die *parent, const std::string &scope, TypeReader &types, Found &found)
{
    Dwarf_Die die;
    if (dwarf_child(parent, &die) != 0)
        return;
    do {
        const char *name = dwarf_diename(&die);
        switch (dwarf_tag(&die)) {
        case DW_TAG_variable: {
            // Address 0 is what the linker leaves behind for variables it dropped.
            const auto address = fixedAddress(&die);
            if (name && address && *address != 0 && !found.contains({scope + name, *address}))
                found.emplace(std::pair(scope + name, *address), types.typeOf(&die));
            break;
        }
        case DW_TAG_namespace:
        case DW_TAG_subprogram:
            visit(&die, name ? scope + name + "::" : scope, types, found);
            break;
        case DW_TAG_lexical_block:
            visit(&die, scope, types, found);
            break;
        default:
            break;
        }
    } while (dwarf_siblingof(&die, &die) == 0);
}

void findKernelTypes(Dwarf_Die *unit, TypeReader &types, std::map<std::string, int> &found)
{
    static const std::string_view names[] = {"tskTaskControlBlock", "QueueDefinition", "EventGroupDef_t"};
    Dwarf_Die die;
    if (dwarf_child(unit, &die) != 0)
        return;
    do {
        const char *name = dwarf_tag(&die) == DW_TAG_structure_type ? dwarf_diename(&die) : nullptr;
        if (name && !dwarf_hasattr(&die, DW_AT_declaration) && !found.contains(name) &&
            std::find(std::begin(names), std::end(names), name) != std::end(names))
            found.emplace(name, types.idOf(die, name));
    } while (dwarf_siblingof(&die, &die) == 0);
}

struct File {
    int fd;
    ~File() { if (fd >= 0) close(fd); }
};

void readCode(Elf *elf, Program &program)
{
    size_t count = 0;
    elf_getphdrnum(elf, &count);
    for (size_t i = 0; i < count; i++)
        if (GElf_Phdr ph; gelf_getphdr(elf, int(i), &ph) && ph.p_type == PT_LOAD && ph.p_memsz > 0)
            program.segments.push_back({uint32_t(ph.p_vaddr), uint32_t(ph.p_memsz), (ph.p_flags & PF_W) != 0});
    for (size_t i = 0; i < count; i++) {
        GElf_Phdr ph;
        if (!gelf_getphdr(elf, int(i), &ph) || ph.p_type != PT_LOAD || !(ph.p_flags & PF_X) ||
            ph.p_filesz < 4)
            continue;
        const size_t bytes = std::min<size_t>(ph.p_filesz, 256) & ~size_t(3);
        Elf_Data *data = elf_getdata_rawchunk(elf, int64_t(ph.p_offset), bytes, ELF_T_BYTE);
        if (!data || data->d_size < bytes)
            continue;
        program.codeAddress = uint32_t(ph.p_vaddr);
        program.code.resize(bytes / 4);
        std::memcpy(program.code.data(), data->d_buf, bytes);
        return;
    }
}

} // namespace

Program readProgram(const std::string &path)
{
    Program program;
    const auto symbols = readVariables(path); // also rejects anything but a 32-bit LE ELF

    elf_version(EV_CURRENT);
    const File file{open(path.c_str(), O_RDONLY | O_CLOEXEC)};
    if (file.fd < 0)
        throw std::runtime_error("cannot open " + path);
    const std::unique_ptr<Elf, int (*)(Elf *)> elf(elf_begin(file.fd, ELF_C_READ_MMAP, nullptr), elf_end);
    if (!elf)
        throw std::runtime_error(path + ": " + elf_errmsg(-1));
    readCode(elf.get(), program);

    if (const auto rtt = symbols.find("_SEGGER_RTT"); rtt != symbols.end())
        program.rttAddress = rtt->second.address;

    Found found;
    TypeReader types(program.types);
    if (const std::unique_ptr<Dwarf, int (*)(Dwarf *)> dwarf(
            dwarf_begin_elf(elf.get(), DWARF_C_READ, nullptr), dwarf_end); dwarf) {
        Dwarf_CU *cu = nullptr;
        Dwarf_Die die;
        uint8_t unitType;
        while (dwarf_get_units(dwarf.get(), cu, &cu, nullptr, &unitType, &die, nullptr) == 0)
            if (unitType == DW_UT_compile || unitType == DW_UT_partial) {
                visit(&die, "", types, found);
                findKernelTypes(&die, types, program.kernelTypes);
            }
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
