#include "probe/dwarf_file.h"

#include <algorithm>
#include <dwarf.h>
#include <libdwarf.h>
#include <span>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

namespace probe {
namespace {

constexpr uint64_t kTypes = uint64_t(1) << 63; // in an id: it is in .debug_types

// Calls a function that takes a Dwarf_Error last, and returns whether it had something to give.
template <typename F> bool ok(Dwarf_Debug dbg, F call)
{
    Dwarf_Error error = nullptr;
    const int result = call(&error);
    if (result == DW_DLV_ERROR && error)
        dwarf_dealloc_error(dbg, error);
    return result == DW_DLV_OK;
}

uint64_t leb(std::span<const uint8_t> &bytes)
{
    uint64_t value = 0;
    for (int shift = 0; !bytes.empty(); shift += 7) {
        const uint8_t b = bytes[0];
        bytes = bytes.subspan(1);
        if (shift < 64)
            value |= uint64_t(b & 0x7F) << shift;
        if (!(b & 0x80))
            break;
    }
    return value;
}

} // namespace

struct Die::Attribute {
    Dwarf_Attribute a = nullptr;
    Dwarf_Half form = 0;
    Die of; // the entry that has it

    Attribute() = default;
    Attribute(Attribute &&o) noexcept : a(std::exchange(o.a, nullptr)), form(o.form), of(std::move(o.of)) { }
    Attribute &operator=(Attribute &&o) noexcept
    {
        std::swap(a, o.a);
        form = o.form;
        of = std::move(o.of);
        return *this;
    }
    ~Attribute()
    {
        if (a)
            dwarf_dealloc_attribute(a);
    }
    explicit operator bool() const { return a != nullptr; }
};

Die::Die(const DwarfFile *file, Raw raw) : m_file(file), d(raw, [](Raw r) { dwarf_dealloc_die(r); }) { }

uint64_t Die::id() const
{
    Dwarf_Off offset = 0;
    ok(m_file->m_dbg, [&](auto *e) { return dwarf_dieoffset(d.get(), &offset, e); });
    return offset | (dwarf_get_die_infotypes_flag(d.get()) ? 0 : kTypes);
}

int Die::tag() const
{
    Dwarf_Half tag = 0;
    return d && ok(m_file->m_dbg, [&](auto *e) { return dwarf_tag(d.get(), &tag, e); }) ? tag : 0;
}

Die Die::child() const
{
    Raw raw = nullptr;
    return ok(m_file->m_dbg, [&](auto *e) { return dwarf_child(d.get(), &raw, e); }) ? Die(m_file, raw) : Die();
}

Die Die::next() const
{
    Raw raw = nullptr;
    return ok(m_file->m_dbg, [&](auto *e) { return dwarf_siblingof_c(d.get(), &raw, e); }) ? Die(m_file, raw) : Die();
}

bool Die::has(int attribute) const
{
    Dwarf_Bool yes = false;
    return ok(m_file->m_dbg, [&](auto *e) { return dwarf_hasattr(d.get(), Dwarf_Half(attribute), &yes, e); }) && yes;
}

Die::Attribute Die::own(int attribute) const
{
    Attribute result;
    if (d && ok(m_file->m_dbg, [&](auto *e) { return dwarf_attr(d.get(), Dwarf_Half(attribute), &result.a, e); }) &&
        ok(m_file->m_dbg, [&](auto *e) { return dwarf_whatform(result.a, &result.form, e); }))
        result.of = *this;
    return result;
}

Die::Attribute Die::any(int attribute) const
{
    Die die = *this;
    for (int i = 0; i < 16 && die; i++) {
        if (auto a = die.own(attribute))
            return a;
        const Die origin = die.ownRef(DW_AT_abstract_origin);
        die = origin ? origin : die.ownRef(DW_AT_specification);
    }
    return {};
}

Die Die::target(const Attribute &a) const
{
    if (!a)
        return {};
    Raw raw = nullptr;
    Dwarf_Bool info = true;
    if (a.form == DW_FORM_ref_sig8) {
        Dwarf_Sig8 signature;
        return ok(m_file->m_dbg, [&](auto *e) { return dwarf_formsig8(a.a, &signature, e); }) &&
                       ok(m_file->m_dbg, [&](auto *e) { return dwarf_find_die_given_sig8(m_file->m_dbg, &signature, &raw, &info, e); })
                   ? Die(m_file, raw) : Die();
    }
    Dwarf_Off offset = 0;
    return ok(m_file->m_dbg, [&](auto *e) { return dwarf_global_formref_b(a.a, &offset, &info, e); }) ? m_file->at(offset, info) : Die();
}

Die Die::ref(int attribute) const { return target(any(attribute)); }
Die Die::ownRef(int attribute) const { return target(own(attribute)); }

const char *Die::text(int attribute) const
{
    const auto a = any(attribute);
    char *text = nullptr; // into the file, so it stays
    return a && ok(m_file->m_dbg, [&](auto *e) { return dwarf_formstring(a.a, &text, e); }) ? text : nullptr;
}

const char *Die::name() const { return text(DW_AT_name); }

std::optional<int64_t> Die::signedNumber(int attribute) const
{
    const auto a = own(attribute);
    Dwarf_Signed value = 0;
    if (a && ok(m_file->m_dbg, [&](auto *e) { return dwarf_formsdata(a.a, &value, e); }))
        return value;
    Dwarf_Unsigned other = 0;
    if (a && ok(m_file->m_dbg, [&](auto *e) { return dwarf_formudata(a.a, &other, e); }))
        return int64_t(other);
    return std::nullopt;
}

std::optional<uint64_t> Die::number(int attribute) const
{
    const auto a = any(attribute);
    if (!a)
        return std::nullopt;
    Dwarf_Unsigned value = 0;
    if (a.form != DW_FORM_sdata && a.form != DW_FORM_implicit_const &&
        ok(m_file->m_dbg, [&](auto *e) { return dwarf_formudata(a.a, &value, e); }))
        return value;
    Dwarf_Signed other = 0;
    if (ok(m_file->m_dbg, [&](auto *e) { return dwarf_formsdata(a.a, &other, e); }))
        return uint64_t(other);
    return std::nullopt;
}

int Die::declaredLine() const { return int(number(DW_AT_decl_line).value_or(0)); }

const std::string *Die::declaredFile() const
{
    const auto a = any(DW_AT_decl_file);
    const auto number = a ? a.of.number(DW_AT_decl_file) : std::nullopt;
    if (!number)
        return nullptr;
    // The number belongs to the unit of the entry that has it.
    const auto &all = m_file->filesFor(a.of);
    return *number >= all.firstFile && *number - all.firstFile < all.files.size() ? &all.files[size_t(*number - all.firstFile)] : nullptr;
}

std::optional<uint32_t> Die::entry() const
{
    Dwarf_Addr address = 0;
    for (const int attribute : {DW_AT_entry_pc, DW_AT_low_pc})
        if (const auto a = own(attribute); a && ok(m_file->m_dbg, [&](auto *e) { return dwarf_formaddr(a.a, &address, e); }))
            return uint32_t(address);
    return std::nullopt;
}

std::vector<std::pair<uint32_t, uint32_t>> Die::ranges() const
{
    const auto dbg = m_file->m_dbg;
    std::vector<std::pair<uint32_t, uint32_t>> all;
    const auto add = [&](uint64_t from, uint64_t to) {
        if (from < to)
            all.emplace_back(uint32_t(from), uint32_t(std::min<uint64_t>(to, UINT32_MAX)));
    };
    Dwarf_Addr low = 0, high = 0;
    Dwarf_Half form = 0;
    Dwarf_Form_Class kind = DW_FORM_CLASS_UNKNOWN;
    if (ok(dbg, [&](auto *e) { return dwarf_lowpc(d.get(), &low, e); }) && ok(dbg, [&](auto *e) { return dwarf_highpc_b(d.get(), &high, &form, &kind, e); })) {
        add(low, kind == DW_FORM_CLASS_CONSTANT ? low + high : high);
        return all;
    }
    const auto a = own(DW_AT_ranges);
    if (!a)
        return all;
    Dwarf_Half version = 0, size = 0;
    dwarf_get_version_of_die(d.get(), &version, &size);
    Dwarf_Unsigned offset = 0;
    if (!ok(dbg, [&](auto *e) { return dwarf_global_formref(a.a, &offset, e); }) && !ok(dbg, [&](auto *e) { return dwarf_formudata(a.a, &offset, e); }))
        return all;
    if (version >= 5) {
        Dwarf_Rnglists_Head head = nullptr;
        Dwarf_Unsigned count = 0, global = 0;
        if (!ok(dbg, [&](auto *e) { return dwarf_rnglists_get_rle_head(a.a, a.form, offset, &head, &count, &global, e); }))
            return all;
        for (Dwarf_Unsigned i = 0; i < count; i++) {
            unsigned length = 0, code = 0;
            Dwarf_Unsigned raw1 = 0, raw2 = 0, from = 0, to = 0;
            Dwarf_Bool missing = false;
            if (!ok(dbg, [&](auto *e) { return dwarf_get_rnglists_entry_fields_a(head, i, &length, &code, &raw1, &raw2, &missing, &from, &to, e); }))
                break;
            if (!missing && code != DW_RLE_end_of_list && code != DW_RLE_base_address && code != DW_RLE_base_addressx)
                add(from, to);
        }
        dwarf_dealloc_rnglists_head(head);
        return all;
    }
    Dwarf_Off root = 0;
    Dwarf_Addr base = 0;
    if (ok(dbg, [&](auto *e) { return dwarf_CU_dieoffset_given_die(d.get(), &root, e); }))
        if (const Die unit = m_file->at(root, dwarf_get_die_infotypes_flag(d.get())))
            ok(dbg, [&](auto *e) { return dwarf_lowpc(unit.d.get(), &base, e); });
    Dwarf_Ranges *list = nullptr;
    Dwarf_Signed count = 0;
    Dwarf_Unsigned bytes = 0;
    Dwarf_Off real = 0;
    if (!ok(dbg, [&](auto *e) { return dwarf_get_ranges_b(dbg, offset, d.get(), &real, &list, &count, &bytes, e); }))
        return all;
    for (Dwarf_Signed i = 0; i < count && list[i].dwr_type != DW_RANGES_END; i++)
        if (list[i].dwr_type == DW_RANGES_ADDRESS_SELECTION)
            base = list[i].dwr_addr2;
        else
            add(base + list[i].dwr_addr1, base + list[i].dwr_addr2);
    dwarf_dealloc_ranges(dbg, list, count);
    return all;
}

std::optional<uint32_t> Die::fixedAddress() const
{
    const auto dbg = m_file->m_dbg;
    const auto a = own(DW_AT_location);
    if (!a)
        return std::nullopt;
    std::span<const uint8_t> code;
    Dwarf_Unsigned size = 0;
    Dwarf_Ptr data = nullptr;
    Dwarf_Block *block = nullptr;
    if (a.form == DW_FORM_exprloc) {
        if (ok(dbg, [&](auto *e) { return dwarf_formexprloc(a.a, &size, &data, e); }))
            code = {static_cast<const uint8_t *>(data), size_t(size)};
    } else if (a.form == DW_FORM_block || a.form == DW_FORM_block1 || a.form == DW_FORM_block2 || a.form == DW_FORM_block4) {
        if (ok(dbg, [&](auto *e) { return dwarf_formblock(a.a, &block, e); })) {
            code = {static_cast<const uint8_t *>(block->bl_data), size_t(block->bl_len)}; // into the file
            dwarf_dealloc(dbg, block, DW_DLA_BLOCK);
        }
    } // or else it changes along with the program counter
    if (code.empty())
        return std::nullopt;
    const uint8_t first = code[0];
    code = code.subspan(1);
    uint64_t address = 0;
    if (first == DW_OP_addr && code.size() >= 4) {
        address = uint32_t(code[0] | code[1] << 8 | code[2] << 16) | uint32_t(code[3]) << 24;
        code = code.subspan(4);
    } else if (first == DW_OP_addrx || first == DW_OP_GNU_addr_index) { // clang, with DWARF 5
        const uint64_t index = leb(code);
        Dwarf_Addr found = 0;
        if (!ok(dbg, [&](auto *e) { return dwarf_debug_addr_index_to_addr(d.get(), index, &found, e); }))
            return std::nullopt;
        address = found;
    } else {
        return std::nullopt;
    }
    if (!code.empty()) { // one of several statics that clang has merged
        if (code[0] != DW_OP_plus_uconst)
            return std::nullopt;
        code = code.subspan(1);
        address += leb(code);
    }
    return code.empty() ? std::optional(uint32_t(address)) : std::nullopt;
}

Die Die::bare() const
{
    Die type = *this;
    for (int i = 0; i < 100; i++)
        switch (type.tag()) {
        case DW_TAG_typedef:
        case DW_TAG_const_type:
        case DW_TAG_volatile_type:
        case DW_TAG_restrict_type:
        case DW_TAG_atomic_type:
        case DW_TAG_immutable_type:
        case DW_TAG_packed_type:
        case DW_TAG_shared_type: type = type.ref(DW_AT_type); break;
        default: return type;
        }
    return {};
}

static void closeFile([[maybe_unused]] int number)
{
#ifdef _WIN32
    if (number >= 0)
        _close(number);
#endif
}

std::unique_ptr<DwarfFile> DwarfFile::open(const std::string &path)
{
    // Debug information is large, and most of it is never looked at.
    [[maybe_unused]] static const auto before = dwarf_set_load_preference(Dwarf_Alloc_Mmap);
    Dwarf_Debug dbg = nullptr;
    Dwarf_Error error = nullptr;
#ifdef _WIN32
    // Files stay open, so allow others to delete and replace this one: it may be built again.
    const HANDLE handle = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return nullptr;
    const int number = _open_osfhandle(intptr_t(handle), _O_RDONLY | _O_BINARY);
    const int result = dwarf_init_b(number, DW_GROUPNUMBER_ANY, nullptr, nullptr, &dbg, &error);
#else
    constexpr int number = -1;
    const int result = dwarf_init_path(path.c_str(), nullptr, 0, DW_GROUPNUMBER_ANY, nullptr, nullptr, &dbg, &error);
#endif
    if (result == DW_DLV_ERROR)
        dwarf_dealloc_error(dbg, error);
    if (result != DW_DLV_OK) {
        closeFile(number);
        return nullptr;
    }
    std::unique_ptr<DwarfFile> file(new DwarfFile(dbg));
    file->m_number = number;
    for (const bool info : {true, false})
        for (;;) {
            Dwarf_Die root = nullptr;
            Dwarf_Unsigned length = 0, typeOffset = 0, next = 0;
            Dwarf_Off abbreviations = 0;
            Dwarf_Half version = 0, addressSize = 0, lengthSize = 0, extension = 0, type = 0;
            Dwarf_Sig8 signature;
            if (!ok(dbg, [&](auto *e) {
                    return dwarf_next_cu_header_e(dbg, info, &root, &length, &version, &abbreviations, &addressSize, &lengthSize, &extension, &signature, &typeOffset, &next, &type, e);
                }))
                break;
            const Die die(file.get(), root);
            file->m_units.push_back({die.id() & ~kTypes, info, type});
        }
    return file;
}

DwarfFile::~DwarfFile()
{
    dwarf_finish(m_dbg);
    closeFile(m_number);
}

Die DwarfFile::at(uint64_t offset, bool info) const
{
    Dwarf_Die raw = nullptr;
    return ok(m_dbg, [&](auto *e) { return dwarf_offdie_b(m_dbg, offset, info, &raw, e); }) ? Die(this, raw) : Die();
}

Die DwarfFile::byId(uint64_t id) const { return at(id & ~kTypes, !(id & kTypes)); }

DwarfFile::Lines DwarfFile::read(const Die &root, bool lines) const
{
    Lines all;
    Dwarf_Unsigned version = 0;
    Dwarf_Small tables = 0;
    Dwarf_Line_Context context = nullptr;
    if (!root || !ok(m_dbg, [&](auto *e) { return dwarf_srclines_b(root.d.get(), &version, &tables, &context, e); }))
        return all;
    const char *folder = root.text(DW_AT_comp_dir);
    const auto text = [](const char *s) { return s ? std::string(s) : std::string(); };
    std::vector<std::string> folders;
    if (version < 5)
        folders.push_back(text(folder));
    Dwarf_Signed count = 0, base = 0, end = 0;
    ok(m_dbg, [&](auto *e) { return dwarf_srclines_include_dir_count(context, &count, e); });
    for (Dwarf_Signed i = 0; i < count; i++) {
        const char *name = nullptr;
        ok(m_dbg, [&](auto *e) { return dwarf_srclines_include_dir_data(context, i + (version < 5), &name, e); });
        folders.push_back(text(name));
    }
    // They can be relative to where the compiler ran, such as ../src with Ninja.
    const auto absolute = [](const std::string &s) {
        return s[0] == '/' || s[0] == '\\' || (s.size() > 1 && s[1] == ':');
    };
    for (auto &f : folders)
        if (!f.empty() && !absolute(f) && folder && *folder && f != folder)
            f = text(folder) + "/" + f;
    if (ok(m_dbg, [&](auto *e) { return dwarf_srclines_files_indexes(context, &base, &count, &end, e); })) {
        all.firstFile = uint32_t(base);
        for (Dwarf_Signed i = base; i < end; i++) {
            const char *name = nullptr;
            Dwarf_Unsigned in = 0, time = 0, size = 0;
            Dwarf_Form_Data16 *md5 = nullptr;
            ok(m_dbg, [&](auto *e) { return dwarf_srclines_files_data_b(context, i, &name, &in, &time, &size, &md5, e); });
            std::string file = text(name);
            if (!file.empty() && !absolute(file) && in < folders.size() && !folders[size_t(in)].empty())
                file = folders[size_t(in)] + "/" + file;
            all.files.push_back(std::move(file));
        }
    }
    Dwarf_Line *rows = nullptr;
    if (lines && ok(m_dbg, [&](auto *e) { return dwarf_srclines_from_linecontext(context, &rows, &count, e); })) {
        all.lines.reserve(size_t(count));
        for (Dwarf_Signed i = 0; i < count; i++) {
            Dwarf_Addr address = 0;
            Dwarf_Unsigned line = 0, file = 0;
            Dwarf_Bool ends = false;
            if (ok(m_dbg, [&](auto *e) { return dwarf_lineaddr(rows[i], &address, e); }) && ok(m_dbg, [&](auto *e) { return dwarf_lineno(rows[i], &line, e); }) &&
                ok(m_dbg, [&](auto *e) { return dwarf_line_srcfileno(rows[i], &file, e); }) && ok(m_dbg, [&](auto *e) { return dwarf_lineendsequence(rows[i], &ends, e); }) &&
                file >= Dwarf_Unsigned(base) && file - Dwarf_Unsigned(base) < all.files.size())
                all.lines.push_back({uint32_t(address), int(line), uint32_t(file) - uint32_t(base), ends != 0});
        }
        // Where one sequence ends and another starts, the end comes first.
        std::stable_sort(all.lines.begin(), all.lines.end(), [](const Line &a, const Line &b) {
            return a.address != b.address ? a.address < b.address : a.end > b.end;
        });
    }
    dwarf_srclines_dealloc_b(context);
    return all;
}

const DwarfFile::Lines &DwarfFile::filesFor(const Die &die) const
{
    static const Lines none;
    Dwarf_Off offset = 0;
    if (!ok(m_dbg, [&](auto *e) { return dwarf_CU_dieoffset_given_die(die.d.get(), &offset, e); }))
        return none;
    const Die root = at(offset, dwarf_get_die_infotypes_flag(die.d.get()));
    const auto a = root ? root.own(DW_AT_stmt_list) : Die::Attribute();
    Dwarf_Off table = 0;
    if (!a || !ok(m_dbg, [&](auto *e) { return dwarf_global_formref(a.a, &table, e); }))
        return none;
    const auto it = m_files.find(table);
    return it != m_files.end() ? it->second : m_files.emplace(table, read(root, false)).first->second;
}

} // namespace probe
