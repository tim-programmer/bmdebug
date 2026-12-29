// The functions and source files of a program, for lists of them.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace probe {

struct CodeIndex {
    struct Function {
        std::string name; // readable, with the parameters if it is C++
        std::string file; // as the ELF has it, empty if it has no debug info
        int line = 0;
        uint32_t address = 0;
    };
    std::vector<Function> functions; // by address
    std::vector<std::string> files;  // also headers, sorted, each once
};

// Never throws: without symbols or debug info, there is just less in it. Takes a moment for a
// large program, and can run in any thread.
CodeIndex readCodeIndex(const std::string &elf);

} // namespace probe
