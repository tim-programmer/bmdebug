// Run control of a RISC-V core, through the Debug Module that RiscvMemory talks to.
#pragma once
#include "probe/riscv_memory.h"
#include "probe/run_control.h"

#include <chrono>
#include <functional>
#include <optional>
#include <vector>

namespace probe {

class RiscvDebug final : public RunControl {
public:
    explicit RiscvDebug(RiscvMemory &mem);

    bool riscv() const override { return true; }
    unsigned number() const override { return m_mem.core(); }
    State state() override;
    bool readsWhileHeld() const override { return m_mem.canBeOff(); }
    Reason reason(uint32_t *address = nullptr) override;
    void halt() override;
    void resume() override;
    void step() override; // interrupts are held off meanwhile
    void reset(bool stop) override;
    bool recover() override;
    bool unlock() override;
    void prepareFlash() override;
    void prepareRam() override;
    uint32_t readRegister(uint8_t number) override;
    std::vector<uint32_t> readRegisters(std::span<const uint8_t> numbers) override;
    void writeRegister(uint8_t number, uint32_t value) override;
    bool hasFpu() override { return false; }

    unsigned breakpoints() override;
    unsigned watchpoints() override;

    // These need the core to halt, so if it runs, it does so for about a millisecond.
    void setBreakpoint(uint32_t address) override;
    void clearBreakpoint(uint32_t address) override;
    void setWatchpoint(uint32_t address, uint32_t size, Access access) override;
    void clearWatchpoint(uint32_t address, uint32_t size, Access access) override;
    // With a breakpoint where the program has its handler, if one is free. Where that is can only be read while the core is halted, so some time after
    // a reset it halts for a moment to look. At a fault, the registers are those of the code that caused it, and the handler runs if the core goes on.
    void catchFaults(bool on) override;
    bool catchResets(bool on) override;
    void leaveHalted() override;
    void detach() override;
    HaltFlag haltFlag() const override;
    void noteRestart() override;

private:
    struct Trigger {
        uint32_t address = 0, size = 0; // 0 for a breakpoint
        Access access = Access::Any;
        bool used = false;
        bool faults = false; // for the handler
    };
    uint32_t status() { return m_mem.module(0x11); }
    void command(uint32_t bits) { m_mem.setModule(0x10, m_mem.control() | bits); }
    void waitFor(uint32_t bits, const char *what);
    void halted(const std::function<void()> &f); // whether it runs or not
    void stopNow();
    void go(bool single);
    void transfer(uint32_t command); // an abstract command
    uint32_t general(unsigned number);
    void setGeneral(unsigned number, uint32_t value);
    uint32_t csr(uint32_t number);
    void setCsr(uint32_t number, uint32_t value);
    void findTriggers();
    void writeTrigger(size_t slot);
    size_t freeTrigger();
    void clearAll();
    bool skipEbreak();
    void placeCatch(); // these need the core to be halted
    void dropCatch();
    bool atHandler();  // it just got there

    RiscvMemory &m_mem;
    std::vector<Trigger> m_triggers;
    bool answer();
    bool m_ebreaks = false, m_leaving = false; // EBREAK halts the core
    uint32_t m_crashAt = 0; // the program wants to halt there, with the first trigger
    bool m_catching = false; // faults
    bool m_atFault = false;  // halted before the handler, which is where its own program counter is
    uint32_t m_faultPc = 0, m_notAt = 0; // no catching with a handler at the latter, which has to do with more than faults
    int m_otherTraps = 0;
    std::optional<std::chrono::steady_clock::time_point> m_lookAt; // for the handler, after a reset
    bool m_told = false;   // about watchpoints that the program did not get
    bool m_found = false;  // the triggers
    bool isOff(); // only for a core that can be: see there
    bool wokeUp();
    bool m_off = false, m_asleep = false, m_wasOff = false, m_pending = false; // the latter: asked to halt when it wakes up
    bool m_unsure = false; // "halted" may be from before a reset
    bool m_watches = false; // they can also compare addresses of data
    bool m_hold = false;   // it is to stay halted, also if it is reset meanwhile
    bool m_stepped = false, m_atReset = false, m_catchingResets = false;
};

} // namespace probe
