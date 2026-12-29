// Debug information, through libdwarf. Nothing in here throws: what is missing or damaged is
// as if it were not there.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct Dwarf_Die_s;
struct Dwarf_Debug_s;

namespace probe {

class DwarfFile;

// One entry. Cheap to copy; valid as long as its file. Attributes are given by their DW_AT_ number.
class Die {
public:
    Die() = default;
    explicit operator bool() const { return d != nullptr; }
    uint64_t id() const; // unique in the file
    int tag() const;
    Die child() const; // the first
    Die next() const;  // with the same parent

    // These also look at the entry that this one completes or is a copy of.
    const char *name() const;
    const char *text(int attribute) const;
    std::optional<uint64_t> number(int attribute) const;
    Die ref(int attribute) const;
    int declaredLine() const;                // 0 if unknown
    const std::string *declaredFile() const; // null if unknown

    // These only look at the entry itself.
    bool has(int attribute) const;
    std::optional<int64_t> signedNumber(int attribute) const;
    Die ownRef(int attribute) const;
    std::optional<uint32_t> entry() const; // where its code starts
    std::vector<std::pair<uint32_t, uint32_t>> ranges() const; // of its code, up to and without the second
    std::optional<uint32_t> fixedAddress() const; // of a variable

    // A type without typedefs, const and the like. Empty for void.
    Die bare() const;

private:
    friend class DwarfFile;
    using Raw = Dwarf_Die_s *;
    Die(const DwarfFile *file, Raw raw);
    struct Attribute;
    Attribute own(int attribute) const;
    Attribute any(int attribute) const;
    Die target(const Attribute &a) const;

    const DwarfFile *m_file = nullptr;
    std::shared_ptr<Dwarf_Die_s> d;
};

class DwarfFile {
public:
    // Null if there is no debug information.
    static std::unique_ptr<DwarfFile> open(const std::string &path);
    ~DwarfFile();
    DwarfFile(const DwarfFile &) = delete;
    DwarfFile &operator=(const DwarfFile &) = delete;

    struct Unit {
        uint64_t offset;
        bool info; // or in .debug_types
        int type;  // DW_UT_
    };
    const std::vector<Unit> &units() const { return m_units; }
    Die root(const Unit &unit) const { return at(unit.offset, unit.info); }
    Die byId(uint64_t id) const;

    struct Line {
        uint32_t address;
        int line;
        uint32_t file; // index into Lines::files
        bool end;      // of a sequence: the address is behind it
    };
    struct Lines {
        std::vector<Line> lines; // by address
        std::vector<std::string> files;
        uint32_t firstFile = 0; // the number that the first of `files` goes by
        const std::string &file(const Line &l) const { return files[l.file]; }
    };
    // The line table of the unit that `die` is the root of. Only its files are kept.
    Lines lines(const Die &die) const { return read(die, true); }

private:
    friend class Die;
    explicit DwarfFile(Dwarf_Debug_s *dbg) : m_dbg(dbg) { }
    Die at(uint64_t offset, bool info) const;
    Lines read(const Die &root, bool lines) const;
    const Lines &filesFor(const Die &die) const;

    Dwarf_Debug_s *m_dbg;
    int m_number = -1; // if it was opened here
    std::vector<Unit> m_units;
    mutable std::map<uint64_t, Lines> m_files; // by the place of the line table
};

} // namespace probe
