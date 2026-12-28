// Typed variables from an ELF's debug info.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace probe {

enum class Type : uint8_t { U8, I8, U16, I16, U32, I32, F32 };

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
    enum class Kind : uint8_t { Scalar, Struct, Array, Unsupported };
    struct Member {
        std::string name;
        uint32_t offset;
        int type;
        uint8_t bitOffset, bitSize;
    };
    Kind kind = Kind::Unsupported;
    std::string name;
    uint32_t size = 0;
    Type scalar = Type::U32;     // Scalar
    std::vector<Member> members; // Struct: also unions; anonymous members are flattened in
    int element = -1;            // Array
    uint32_t count = 0;          // Array
};

// A variable, or a part of one.
struct Node {
    std::string path, label; // the label is just the last part of the path
    uint32_t address = 0;
    int type = 0; // index into Program::types
    uint8_t bitOffset = 0, bitSize = 0;
};

struct Program {
    std::vector<TypeInfo> types;
    std::vector<Node> variables; // globals and statics, sorted by name
    uint32_t rttAddress = 0;     // SEGGER RTT control block, or 0
    bool typed = false;          // false: no debug info, so types are guesses from the size
    // Start of the code, for checking that the target runs this same program.
    uint32_t codeAddress = 0;
    std::vector<uint32_t> code;

    uint32_t childCount(const Node &node) const;
    Node child(const Node &node, uint32_t index) const;
    // Empty for structs and arrays, and for anything one 32-bit read cannot fetch.
    std::optional<Variable> scalar(const Node &node) const;
    // Looks up a path as found in Variable::name.
    std::optional<Variable> find(std::string_view path) const;
};

Program readProgram(const std::string &path);

} // namespace probe
