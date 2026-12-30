// Values of variables as text, and back.
#pragma once
#include "probe/memory.h"
#include "probe/variables.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace probe {

// Words read from the target.
class Snapshot {
public:
    Snapshot() = default;
    // `words` in ascending order, with one entry each in `values` and `ok`.
    Snapshot(std::vector<uint32_t> words, std::vector<uint32_t> values, std::vector<bool> ok);

    enum class Result { Ok, Missing, Failed };
    Result read(uint32_t address, uint32_t size, uint8_t *out) const;

private:
    std::vector<uint32_t> m_words, m_values;
    std::vector<bool> m_ok;
};

// For what is behind a pointer: finds out where that is now, from the words that addWords() asked for.
// False if the pointer does not lead anywhere, or that is not known yet. Always true for the rest.
bool place(const Program &program, Node &node, const Snapshot &snapshot);
// The same, but reads the pointers now. Throws if that fails.
bool place(const Program &program, Node &node, Memory &memory);

// Adds the aligned words that formatValue() needs, and place(). `text` is where a string was last seen to
// start, or 0.
void addWords(const Program &program, const Node &node, uint32_t text, std::vector<uint32_t> &words);

struct Formatted {
    enum class State { Missing, Unreadable, Inactive, Ok }; // Inactive: in another variant, or behind no pointer
    State state = State::Missing;
    std::string text; // empty for a struct or array with nothing short to say
    uint32_t textAddress = 0;
};
Formatted formatValue(const Program &program, const Node &node, const Snapshot &snapshot, bool hex);

bool isEditable(const Program &program, const Node &node);
// Names to pick from: those of an enum, or false and true. Empty for anything else.
std::vector<std::string> choices(const Program &program, const Node &node);

struct Edit {
    uint32_t address = 0;
    Bytes data, mask; // only the bits set in `mask` change
};
// Throws std::invalid_argument, with a reason to show, if `text` does not fit the type.
Edit parseValue(const Program &program, const Node &node, std::string_view text);
void write(Memory &memory, const Edit &edit);

} // namespace probe
