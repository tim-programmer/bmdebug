// Keeps what a halted target holds in an ELF core file, and looks at such a file later as if it
// were the target. GDB can open the files too, along with the program's ELF.
#pragma once
#include "probe/connection.h"
#include "probe/flash.h"
#include "probe/variables.h"

#include <atomic>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace probe {

struct CoreFile {
    bool riscv = false; // or a Cortex-M
    std::vector<Segment> memory; // in ascending order, and apart from each other
    std::map<uint8_t, uint32_t> registers; // numbered as in RunControl
    RunControl::Reason reason = RunControl::Reason::None;
    uint32_t reasonAddress = 0;
    // The rest is empty if another program wrote the file.
    std::string connection, taken; // what it was read through, and when
    struct Elf {
        std::string path, hash;
        int64_t built = 0; // seconds since 1970, or 0 if unknown
        Bytes copy = {};   // of the file, in whatever form the caller packs it. May be empty
    };
    std::vector<Elf> programs;
    std::vector<uint32_t> tasks; // see Rtos::expect()
    Bytes recording = {}; // what was plotted before, in the caller's own form. May be empty
};

struct CaptureProgress {
    std::atomic<uint32_t> bytes = 0;
    std::atomic<bool> cancel = false;
    std::atomic<int> group = -1; // that captureRegisters() is reading
};

// Reads the registers, what `segments` cover, the RAM around those that are written to and
// around the stack pointers, and the core's own fault and interrupt registers. No peripherals,
// as reading some of them has side effects. What cannot be read is left out. Writes nothing.
// Throws if the core is running.
CoreFile capture(Memory &memory, RunControl &core, std::span<const Program::Segment> segments, CaptureProgress &progress);

// Peripheral registers, read at their own size and once unless that fails.
struct RegisterGroup {
    std::string name;
    std::vector<std::pair<uint32_t, uint32_t>> registers; // address and size
};
// Adds what can be read to `file`, and returns how many could not be. Throws BusStuck if one of
// them hangs the bus, and then `file` has those before it.
size_t captureRegisters(Memory &memory, std::span<const RegisterGroup> groups, CoreFile &file, CaptureProgress &progress);

Bytes writeCoreFile(const CoreFile &core);
CoreFile readCoreFile(const std::string &path); // throws
bool isCoreFile(const std::string &path);

// A halted core that cannot be changed.
std::unique_ptr<Connection> openCoreFile(const std::string &path);

} // namespace probe
