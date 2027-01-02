// Halting, stepping, breakpoints and registers, however the target is connected.
#pragma once
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace probe {

class RunControl {
public:
    virtual ~RunControl() = default;

    // Held: in reset or off, until another core starts it. Then its registers are out of reach, and so is all memory, unless readsWhileHeld().
    enum class State { Running, Sleeping, Halted, LockedUp, Held };
    enum class Reason { None, Request, Step, Breakpoint, Watchpoint, Fault, Reset };
    enum class Access : uint8_t { Read = 1, Write = 2, Any = 3, Trace = 4 }; // Trace: see traceWrites()

    // A RISC-V core instead of a Cortex-M. Its registers have numbers of their own: 0-31 and kRiscvPc, then those of Csr.
    virtual bool riscv() const { return false; }
    static constexpr uint8_t kRiscvPc = 32;
    enum class Csr : uint8_t { Mstatus = 33, Mcause, Mepc, Mtval, Mtvec, Mie, Mip, Mscratch };
    uint32_t pc() { return readRegister(riscv() ? kRiscvPc : 15) & ~1u; }

    virtual State state() = 0;
    // Why the core last halted. For Watchpoint, `address` is the variable's.
    virtual Reason reason(uint32_t *address = nullptr) = 0;

    virtual unsigned number() const { return 0; } // of the core, see Endpoint::core
    // One that is held in reset will halt at its first instruction instead, once it is started.
    virtual void halt() = 0;
    virtual bool readsWhileHeld() const { return false; }
    virtual void resume() = 0;
    virtual void step() = 0; // one instruction
    // With `stop`, halts at the first instruction, which may be in a boot ROM. See setEntry().
    // All cores are reset. If another one has to start this one, it may be Held afterwards.
    virtual void reset(bool stop) = 0;
    // The first instruction of the program. Some boot ROMs shut the debugger out, and then
    // reset() can only stop there if it knows where that is. 0 if unknown.
    void setEntry(uint32_t address) { m_entry = address & ~1u; }
    uint32_t entry() const { return m_entry; }
    unsigned resets() const { return m_resets; } // how often reset() was used
    // How often the core was seen to have been reset by something else, such as its own program
    // or a watchdog. Several in quick succession can count as one.
    unsigned restarts() const { return m_restarts; }
    // Tries to reach the core again after an error, since it may only have been out of reach
    // during a reset. Returns whether that worked, and does not wait.
    virtual bool recover() { return false; }
    // Asks a chip that keeps debuggers out to let us in, see MemAp::openMailbox(). It is reset
    // then, and is locked again after another reset. Returns whether that was needed and worked.
    virtual bool unlock() { return false; }
    // For our own flash routines: has a chip that was halted at a reset get ready for them, and leaves it halted. Throws if its flash must not be written.
    virtual void prepareFlash() { }
    // The same for a program in RAM: some need the boot ROM to have started.
    virtual void prepareRam() { }

    // Numbered as in the core's DCRSR: 0-15, 16 xPSR, 17 MSP, 18 PSP, 20 CONTROL to
    // PRIMASK, 33 FPSCR, 64-95 S0-S31. The core must be halted.
    virtual uint32_t readRegister(uint8_t number) = 0;
    // Several at once, which can be much quicker.
    virtual std::vector<uint32_t> readRegisters(std::span<const uint8_t> numbers)
    {
        std::vector<uint32_t> values;
        for (const uint8_t n : numbers)
            values.push_back(readRegister(n));
        return values;
    }
    virtual void writeRegister(uint8_t number, uint32_t value) = 0;
    virtual bool hasFpu() = 0;

    virtual unsigned watchpoints() { return 0; } // the same. They can be the same ones as the breakpoints
    virtual unsigned breakpoints() { return 0; } // how many there can be, if the core tells that only to us. It is halted
    // Setting one throws if none is free. Clearing an unknown one does nothing.
    virtual void setBreakpoint(uint32_t address) = 0;
    virtual void clearBreakpoint(uint32_t address) = 0;
    virtual void setWatchpoint(uint32_t address, uint32_t size, Access access) = 0; // aligned 1, 2 or 4 bytes
    virtual void clearWatchpoint(uint32_t address, uint32_t size, Access access) = 0;
    // Has the chip send each write to these 1, 2 or 4 aligned bytes through SWO, instead of halting. Takes one of the
    // watchpoints, and returns its number, which the chip sends along. To be cleared like one, with Access::Trace.
    virtual unsigned traceWrites(uint32_t, uint32_t) { throw std::runtime_error("this connection cannot record writes"); }
    // Halts on faults before the handler runs, if the connection can.
    virtual void catchFaults(bool on) = 0;

    // Halts whenever something other than reset() resets the core, before the program runs. That
    // may take a breakpoint, see setEntry(). Returns false if the connection cannot do it.
    virtual bool catchResets(bool on) { return !on; }

    // Removes everything set here, but a halted core stays halted.
    virtual void leaveHalted() = 0;
    // Removes everything set here, and lets the core run if it is halted.
    virtual void detach() = 0;

    // A word to read along with other memory. Some of its bits tell that the core is halted, or was reset.
    // No address if there is none, and state() has to be asked.
    struct HaltFlag {
        uint32_t address = 0, halted = 1u << 17, reset = 1u << 25;
    };
    virtual HaltFlag haltFlag() const { return {}; }
    // To be called if the word says that it was reset.
    virtual void noteRestart() { }

protected:
    uint32_t m_entry = 0;
    unsigned m_resets = 0, m_restarts = 0;
};

} // namespace probe
