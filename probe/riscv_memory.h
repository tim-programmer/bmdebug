// Memory of a chip with RISC-V cores, and their Debug Module, behind a memory port over SWD. That is how an RP2350 has them.
// The module reads the chip's bus by itself, so the cores run on meanwhile.
#pragma once
#include "probe/debug_port.h"

#include <optional>
#include <string>

namespace probe {

class RiscvMemory final : public Memory {
public:
    // Throws CoreOff if this core does not run as a RISC-V core. Does not halt or reset anything.
    RiscvMemory(DapLink &dap, uint32_t clockHz, unsigned core = 0);
    ~RiscvMemory() override;
    RiscvMemory(const RiscvMemory &) = delete;
    RiscvMemory &operator=(const RiscvMemory &) = delete;

    uint32_t dpIdr() const { return m_dpIdr; }
    uint32_t apIdr() const { return m_apIdr; }
    unsigned core() const { return m_core; }

    // The registers of the Debug Module. They can also be read along with memory, at these addresses, where the chip has nothing.
    static constexpr uint32_t moduleAddress(uint32_t number) { return 0xFFFFF000 + 4 * number; }
    uint32_t module(uint32_t number) { return read32(moduleAddress(number)); }
    void setModule(uint32_t number, uint32_t value) { write32(moduleAddress(number), value); }
    // What to write to DMCONTROL for this core, without doing anything.
    uint32_t control() const { return 1 | m_core << 16; }

    void reconnect();
    // Resets the whole chip, and has the cores start again as they were: RISC-V ones, even if the chip prefers Arm. With
    // `stop`, this one halts before its first instruction.
    void restartChip(bool stop);
    bool isC6() const; // an ESP32-C6
    bool canBeOff() const { return m_core > 0 && m_dap.jtag(); } // the low-power core of one, which the program of the other core starts. Its memory can be read anyway
    // That core, as the power unit has it. It is off if nothing can wake it up.
    bool sleepsDeeply();
    bool nothingWakes() { return !(read32(kLowPower + 4) & 0xFFFF); }
    bool hasResetLine() const { return m_dap.jtag(); }
    // Resets an RP2350, whatever it runs, and has it start the cores in `riscv` as RISC-V ones and the others as Arm ones. Those
    // RISC-V ones in `stop` halt before their first instruction. Bit 0 is for core 0. If all are Arm ones, `stop` has them wait in the boot ROM.
    static void restartAs(DapLink &dap, uint32_t clockHz, uint32_t riscv, uint32_t stop);

    // Some chips start over if the program does not go on for a while. Has their watchdogs wait while the core is halted, or go on. Does
    // nothing for other chips, or if it is that way already.
    void holdWatchdogs(bool on);
    bool isRam(uint32_t address) const override;
    void clearErrors() override;
    void check() override;
    std::string condition() override;
    Bytes readBytes(uint32_t addr, uint32_t size) override;
    void writeBytes(uint32_t addr, std::span<const uint8_t> data) override;
    uint32_t readUnit(uint32_t addr, uint32_t size) override;
    void write32(uint32_t addr, uint32_t value) override;
    std::vector<uint32_t> batch(std::span<const Op> ops) override;
    bool seesHalts() const override { return true; }
    std::span<const double> times() const override { return m_times; }
    void repeat(std::span<const uint32_t> addrs, const std::function<bool(std::span<const uint32_t>)> &onSamples, bool prompt = false,
                Errands *errands = nullptr) override;

private:
    class Script;
    // What the port and the module were last told, where that is known.
    struct Setting {
        std::optional<uint32_t> tar, mode;
    };
    void restartByPin(bool stop);
    // A counter that runs at a fixed speed, whatever the core does.
    struct Timer {
        uint32_t address, latch; // writing kLatch to the latter, if any, has the former show the current value
        double hz;
    };
    const Timer &chipTimer() const;
    uint32_t readTimer();
    bool timerWorks(); // the program may not have started it
    std::vector<uint32_t> run(const Script &script);
    std::vector<uint32_t> runAll(std::span<const Op> ops);
    void openModule();
    void freeBus();
    void writeUnit(uint32_t addr, uint32_t size, uint32_t value);

    uint32_t m_sizes = 7; // of accesses that the module can make: 1 for bytes, 2 for halfwords, 4 for words
    std::vector<Op> m_watchdogs; // what to write for them to go on
    swd::DebugPort m_swd;
    DapLink &m_dap;
    uint32_t m_clockHz;
    static constexpr uint32_t kLowPower = 0x600B017C;
    unsigned m_core;
    uint32_t m_dpIdr = 0, m_apIdr = 0;
    Setting m_setting;
    enum class TimerState { Unknown, Good, Bad } m_timer = TimerState::Unknown; // until the next reset
    std::vector<double> m_times;
    uint64_t m_ticks = 0;     // of the timer, without wrapping
    uint32_t m_lastTicks = 0;
    int m_stops = 0; // how often it stood still while the core ran
};

} // namespace probe
