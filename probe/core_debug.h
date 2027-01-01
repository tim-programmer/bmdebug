// Run control for one Cortex-M core. Uses only the core's own debug registers.
#pragma once
#include "probe/mem_ap.h"
#include "probe/run_control.h"

#include <cstdint>
#include <string>
#include <vector>

namespace probe {

class CoreDebug final : public RunControl {
public:
    // Removes breakpoints that an earlier debugger left behind. Otherwise writes nothing.
    explicit CoreDebug(MemAp &mem);

    State state() override;
    Reason reason(uint32_t *address = nullptr) override;
    unsigned number() const override { return m_mem.core(); }
    void halt() override;
    void resume() override;
    void step() override; // interrupts are held off meanwhile
    void reset(bool stop) override;
    uint32_t readRegister(uint8_t number) override;
    std::vector<uint32_t> readRegisters(std::span<const uint8_t> numbers) override;
    void writeRegister(uint8_t number, uint32_t value) override;
    bool hasFpu() override;
    // These use hardware comparators, so they work in flash too, but there are only a few.
    void setBreakpoint(uint32_t address) override;
    void clearBreakpoint(uint32_t address) override;
    void setWatchpoint(uint32_t address, uint32_t size, Access access) override;
    void clearWatchpoint(uint32_t address, uint32_t size, Access access) override;
    unsigned traceWrites(uint32_t address, uint32_t size) override;
    void catchFaults(bool on) override;
    bool catchResets(bool on) override;
    void leaveHalted() override;
    void detach() override;
    uint32_t haltFlagAddress() const override;
    void noteRestart() override;
    bool recover() override;
    bool unlock() override;

private:
    struct Watch {
        uint32_t address, size;
        Access access;
        bool used;
    };
    void control(uint32_t bits);
    // Halts a core that may be out of reach for moments, such as one that resets itself
    // again and again while its boot ROM shuts the debugger out.
    void catchIt(const char *what);
    void catchStart();
    bool isHeld();
    void noteHeld(bool held);
    void repair(); // sets up again what a reset has cleared
    bool skipBkpt();
    void waitHalted(const char *what);
    void prepare();
    void writeWatchpoint(size_t slot, const Watch &w);
    void restore(); // writes all comparators again
    void clearAll();
    void remove(uint32_t breakpoint);
    void guardReset(bool on);

    MemAp &m_mem;
    bool m_prepared = false, m_stepped = false, m_catching = false;
    bool m_catchingResets = false, m_atReset = false;
    bool m_guardHold = false; // for that, it stops at resets although nobody asked to catch them
    bool m_held = false; // in reset, when last seen
    bool m_hold = false; // it is to stay halted, also if it is reset meanwhile
    uint32_t m_guard = 0; // breakpoint of our own on the program's first instruction
    uint32_t m_hit = 0; // address of the watchpoint that halted the core
    bool m_v8 = true; // FPB and DWT come in two register layouts
    std::vector<uint32_t> m_breakpoints; // address per comparator; kFree if unused
    std::vector<Watch> m_watchpoints;
};

} // namespace probe
