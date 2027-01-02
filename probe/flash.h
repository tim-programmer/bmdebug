// Puts a program on the target, using the flash routines that chip makers publish in CMSIS
// packs (FLM files). The routines run on the target's own core.
#pragma once
#include "probe/memory.h"
#include "probe/run_control.h"

#include <stdexcept>
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace probe {

struct FlashAlgorithm {
    std::string name;
    uint32_t start = 0, size = 0;       // what it can program
    uint32_t ramStart = 0, ramSize = 0; // where it may run
    Bytes code;                         // to go anywhere in RAM, including its variables
    uint32_t staticBase = 0;            // these are offsets into it
    uint32_t init = 0, uninit = 0, eraseSector = 0, programPage = 0;
    std::optional<uint32_t> map; // in our own ones: to be called before the flash is read
    uint32_t pageSize = 0, programMs = 0, eraseMs = 0;
    bool riscv = false; // what cores it is for
    uint8_t empty = 0xFF; // what erased memory reads as
    struct Sectors {
        uint32_t offset, size; // all sectors from here to the next entry are this large
    };
    std::vector<Sectors> sectors;
    static constexpr uint32_t kReturn = 8;
    // A bkpt to return to, the code, the stack, and a page of data.
    uint32_t stackEnd() const { return (kReturn + uint32_t(code.size()) + (riscv ? 4096 : 1024) + 7) & ~7u; } // from ramStart, which is a multiple of 8
    uint32_t ramNeeded() const { return stackEnd() + pageSize; }
};

// The program is for the other kind of cores than those that the chip runs now. Nothing was touched yet.
class OtherCores : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Throws if it is not usable. The caller adds where in RAM it may run, and can correct `start`.
FlashAlgorithm readFlashAlgorithm(std::span<const uint8_t> flm);

// Where the RAM of Arm chips is, and that of an ESP32-C6.
constexpr bool usuallyRam(uint32_t address) { return (address >= 0x20000000 && address < 0x40000000) || (address >= 0x40800000 && address < 0x40880000); }

struct Segment {
    uint32_t address;
    Bytes data;
};
struct ProgramImage {
    std::vector<Segment> segments; // as loaded, in ascending order
    uint32_t entry = 0;
    uint32_t main = 0; // 0 if there is none
    std::optional<bool> riscv; // or for Arm; nothing if it is not known
    std::string chip; // if the program tells, see imageToProgram()
};
ProgramImage readImage(const std::string &elf); // throws

struct ProgramProgress {
    enum class Step { Compare, Erase, Program, Verify };
    std::atomic<Step> step = Step::Compare;
    std::atomic<uint32_t> done = 0, total = 0; // bytes, of this step
    std::atomic<bool> cancel = false;
};
struct ProgramResult {
    uint32_t bytes = 0;            // in the program
    uint32_t sectors = 0, written = 0; // sectors that it is in, and those that had to change
    bool byServer = false; // `written` is all of them, as the GDB server finds out itself which differ
    uint32_t mainAfter = 0; // it had not got to main after so many seconds, so it was left running. 0 if it did, or did not have to
};

// It did not answer in all the time that it could need. It may still be at work, so leave the chip alone.
struct ServerSilent : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A GDB server that programs flash itself.
class FlashServer {
public:
    virtual ~FlashServer() = default;
    struct Region {
        uint32_t start, size, sector;
    };
    virtual std::vector<Region> flashRegions() = 0; // none if it does not do this
    // Resets and halts, but only in the server's own way, or throws. NXP's fails to program after any other.
    virtual void resetByServer() = 0;
    // Whole sectors. Some servers put everything off until finishFlash(), and report errors there.
    virtual void eraseFlash(uint32_t address, uint32_t size) = 0;
    virtual void writeFlash(uint32_t address, std::span<const uint8_t> data, const std::function<void(size_t)> &written) = 0;
    virtual void finishFlash() = 0;
    // Does not say where its flash is, but programs what is simply written there, as SEGGER's does.
    // The three above do that then. A reset makes it finish, if it has not by then.
    virtual bool takesPlainWrites() const { return false; }
};

enum class AfterProgram { Run, StopAtMain, Halt }; // Halt: at its first instruction

// For starting a program in RAM on a halted core. A boot ROM can let the program in flash run
// before the core halts, even in an interrupt, and the next one would then never get its own.
void clearInterrupts(Memory &memory);

// Resets the target, writes whatever differs, checks it all and starts the program. What else
// is in the same sectors is kept. Parts for RAM are written there, and a program entirely in
// RAM is started without a reset. Throws, and leaves the core halted, if anything goes wrong.
ProgramResult programTarget(Memory &memory, RunControl &core, std::span<const FlashAlgorithm> algorithms,
                            const ProgramImage &image, AfterProgram after, ProgramProgress &progress);

} // namespace probe
