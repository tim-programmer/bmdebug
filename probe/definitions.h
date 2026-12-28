// Finds where the names in source code are defined, using the ELF's debug info.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace probe {

struct Definition {
    enum class Kind { Function, Variable, Parameter, Type, Member, Enumerator };
    Kind kind = Kind::Variable;
    std::string name;
    std::string file; // as in the ELF
    int line = 0;
    bool declared = false; // only a declaration: the rest is not in the debug info
};

// Where `expression`, such as "motor->gains[i].kp", is defined, or its last part to be exact.
// It appears in the given line of the file for which `isHere` is true, which decides between
// things of the same name. More than one result means that it is not clear which is meant.
// Reads the debug info anew each time, and keeps nothing. Throws if the ELF cannot be read.
std::vector<Definition> findDefinitions(const std::string &elf, const std::string &expression, int line,
                                        const std::function<bool(const std::string &file)> &isHere);

} // namespace probe
