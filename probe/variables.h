// Typed variables from an ELF's debug info.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace probe {

// F64 is only for what the host works out: nothing in the target is read like that.
enum class Type : uint8_t { U8, I8, U16, I16, U32, I32, F32, F64 };

const char *typeName(Type t);
uint32_t typeSize(Type t);

// Something a single aligned 32-bit read can fetch.
struct Variable {
    std::string name; // full path, such as "motor.gains.kp" or "points[3].x"
    uint32_t address = 0;
    Type type = Type::U32;
    uint8_t bitOffset = 0, bitSize = 0; // bitSize 0: not a bit-field
    bool operator==(const Variable &) const = default;
};

// Converts the aligned 32-bit word that contains `v` to its value.
double decodeWord(const Variable &v, uint32_t word);

struct TypeInfo {
    // Wide: a 64-bit number, which can be shown but not plotted.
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
};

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
    std::vector<Segment> segments; // memory that the program occupies
    std::map<std::string, int> kernelTypes; // structs that an RTOS only has pointers to, if any

    uint32_t childCount(const Node &node) const;
    Node child(const Node &node, uint32_t index) const;
    // Empty for structs and arrays, and for anything one 32-bit read cannot fetch.
    std::optional<Variable> scalar(const Node &node) const;
    // Looks up a path as found in Node::path and Variable::name.
    std::optional<Node> node(std::string_view path) const;
    std::optional<Variable> find(std::string_view path) const;
};

Program readProgram(const std::string &path);

} // namespace probe
