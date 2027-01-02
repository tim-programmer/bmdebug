// Typed variables from an ELF's debug info.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace probe {

// Snapshots have these numbers in them.
enum class Type : uint8_t { U8, I8, U16, I16, U32, I32, F32, F64, U64, I64 };

const char *typeName(Type t);
uint32_t typeSize(Type t);

// Something that one aligned 32-bit read can fetch, or a few for those of 64 bits.
struct Variable {
    std::string name; // full path, such as "motor.gains.kp" or "points[3].x"
    uint32_t address = 0;
    Type type = Type::U32;
    uint8_t bitOffset = 0, bitSize = 0; // bitSize 0: not a bit-field
    bool computed() const { return type == Type::F64 && address == 0; } // by the host, such as an expression
    bool operator==(const Variable &) const = default;
};

// Converts the aligned 32-bit word that contains `v` to its value. Not for 64 bits.
double decodeWord(const Variable &v, uint32_t word);

// Which words to read for some variables, and how to get their values from those.
//
// The target may write a value of 64 bits while its halves are being read. The high half of a
// double is right to about a millionth by itself, so any low half will do. Integers have theirs
// read twice, before and after the low one. If it moved by one, the low half tells which of them
// it goes with. If it moved by more, the result is somewhere near the old or the new value.
class WordPlan {
public:
    explicit WordPlan(const std::vector<Variable> &variables);
    const std::vector<uint32_t> &addresses() const { return m_addresses; } // aligned, to be read in this order
    double value(size_t variable, const uint32_t *words) const;

private:
    struct Place {
        Variable variable;
        size_t word = 0;
        size_t before = 0; // the high half of an integer of 64 bits, read ahead of the rest
    };
    std::vector<uint32_t> m_addresses;
    std::vector<Place> m_places;
};

struct TypeInfo {
    // Wide: a 64-bit number.
    enum class Kind : uint8_t { Scalar, Struct, Array, Unsupported, Wide };
    enum class Encoding : uint8_t { Unsigned, Signed, Float, Bool, Char, Unicode, Pointer };
    enum class Text : uint8_t { No, Terminated, Counted }; // Counted: only with a length next to it
    struct Member {
        std::string name;
        uint32_t offset;
        int type;
        uint8_t bitOffset, bitSize;
        int variant = -1; // index into `variants`: only there while that one is active
    };
    struct Enumerator {
        std::string name;
        int64_t value;
    };
    // One case of a Rust enum. Without a value it stands for all values not listed.
    struct Variant {
        std::string name;
        std::optional<uint64_t> value;
    };
    Kind kind = Kind::Unsupported;
    std::string name;
    uint32_t size = 0;
    Type scalar = Type::U32;     // Scalar
    std::vector<Member> members; // Struct: also unions; anonymous members are flattened in
    int element = -1;            // Array
    uint32_t count = 0;          // Array
    Encoding encoding = Encoding::Unsigned;    // Scalar and Wide
    Text text = Text::No;                      // pointer to characters
    int pointee = -1;                          // what a pointer leads to, if that can be shown
    std::vector<Enumerator> enumerators = {};  // enum
    std::vector<Variant> variants = {};        // Struct
    uint32_t tagOffset = 0, tagSize = 0;       // what tells the variants apart

    // The active variant for this tag, or -1.
    int variant(uint64_t tag) const;
};

// A variable, or a part of one.
struct Node {
    std::string path, label; // the label is just the last part of the path
    uint32_t address = 0;
    int type = 0; // index into Program::types
    uint8_t bitOffset = 0, bitSize = 0;
    // The node only means something while each of these variants is active.
    struct Guard {
        uint32_t address; // of the struct
        int type, variant;
    };
    std::vector<Guard> guards = {};
    // The pointer that leads here, if any, and where it pointed when last seen. Until then that is 0, and
    // the addresses here are offsets.
    std::shared_ptr<const Node> via = {};
    uint32_t target = 0;
    bool placed() const { return !via || target; }
};

// Whether there can be memory, which is safe to read, unlike peripherals. Those of Arm chips are where an ESP32-C6 has its memory.
constexpr bool mayBeMemory(uint32_t a, bool espressif)
{
    if (espressif)
        return (a >= 0x40000000 && a < 0x40050000) || (a >= 0x40800000 && a < 0x40880000) || (a >= 0x42000000 && a < 0x43000000) || (a >= 0x50000000 && a < 0x50004000);
    return a < 0x40000000 || (a >= 0x60000000 && a < 0xA0000000);
}

struct Program {
    struct Segment {
        uint32_t address, size;
        bool writable;
    };

    std::vector<TypeInfo> types;
    std::vector<Node> variables; // globals and statics, sorted by name
    uint32_t rttAddress = 0;     // SEGGER RTT control block, or 0
    bool typed = false;          // false: no debug info, so types are guesses from the size
    // Start of the code, for checking that the target runs this same program.
    uint32_t codeAddress = 0;
    std::vector<uint32_t> code;
    std::vector<std::pair<uint32_t, uint32_t>> spots; // more words, from all over the code: address and value
    std::vector<Segment> segments; // memory that the program occupies
    bool espressif = false;        // for an ESP32-C6
    bool riscv = false;            // for a RISC-V core, such as that one's
    bool inRam(uint32_t a) const { return espressif ? (a >= 0x40800000 && a < 0x40880000) || (a >= 0x50000000 && a < 0x50004000) : a >= 0x20000000 && a < 0x40000000; }
    std::map<std::string, int> kernelTypes; // structs that an RTOS only has pointers to, if any

    uint32_t childCount(const Node &node) const;
    Node child(const Node &node, uint32_t index) const;
    // What a pointer leads to: the members of a struct, or else a single thing. They still have to be
    // placed, see values.h. None if this is not a pointer, or nothing is known about that.
    bool isPointer(const Node &node) const;
    std::vector<Node> pointed(const Node &node) const;
    // Empty for structs and arrays, for what a Variable cannot be, and behind a pointer, which may change.
    std::optional<Variable> scalar(const Node &node) const;
    // Looks up a path as found in Node::path and Variable::name.
    std::optional<Node> node(std::string_view path) const;
    std::optional<Variable> find(std::string_view path) const;
};

Program readProgram(const std::string &path);

} // namespace probe
