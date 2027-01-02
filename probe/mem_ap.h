// Target memory access through an ADIv5 or ADIv6 MEM-AP over SWD.
#pragma once
#include "probe/debug_port.h"

#include <map>
#include <optional>

#include <string>

namespace probe {

class MemAp final : public Memory {
public:
    // Connects over SWD, powers up the debug port and selects the access port of the core with that
    // number, counted from 0 in the order of their ports. Throws CoreOff if it does not answer.
    // Does not reset or halt the target.
    MemAp(DapLink &dap, uint32_t clockHz, unsigned core = 0);
    ~MemAp() override;
    MemAp(const MemAp &) = delete;
    MemAp &operator=(const MemAp &) = delete;

    uint32_t dpIdr() const { return m_dpIdr; }
    uint32_t apIdr() const { return m_apIdr; }
    unsigned core() const { return m_core; }
    // While the core is in reset, its port only leads to its debug registers: everything else reads as 0,
    // without an error. So those accesses throw then.
    void setHeld(bool held) { m_held = held; }

    // Sets the connection up again, for instance after the target was reset.
    void reconnect();
    void clearErrors() override;
    // To be called before a core is reset, for chips where that leaves the others running.
    void stopOthers();
    // Resets all of the chip where that takes more than resetting the core, and returns true then. The core still has to be reset
    // afterwards, and has forgotten its breakpoints.
    bool restartChip();
    bool rp2350() const { return m_rp2350; }
    // NXP's boot ROM closes the core to debuggers while it finds no valid program, for instance
    // after programming was interrupted. This asks it for a debug session, which resets the
    // chip. Returns false, having done nothing, if that is not the situation.
    bool openMailbox();

    Bytes readBytes(uint32_t addr, uint32_t size) override;
    void writeBytes(uint32_t addr, std::span<const uint8_t> data) override;
    uint32_t readUnit(uint32_t addr, uint32_t size) override;
    uint32_t read32(uint32_t addr) override;
    void write32(uint32_t addr, uint32_t value) override;
    std::vector<uint32_t> batch(std::span<const Op> ops) override;
    void repeat(std::span<const uint32_t> addrs,
                const std::function<bool(std::span<const uint32_t>)> &onSamples, bool prompt = false,
                Errands *errands = nullptr) override;
    void repeatTimed(uint32_t clock, std::span<const uint32_t> addrs, const std::function<bool(std::span<const uint32_t>)> &onSamples,
                     bool prompt = false, Errands *errands = nullptr) override;

    // A prebuilt packet that reads the same words `samples` times over.
    struct ReadPlan {
        Bytes request;
        size_t words;   // per sample
        size_t samples; // per packet
    };
    // `maxSamples` 0 means as many as fit. A sample never spans two packets. With `merge`,
    // words that follow each other in memory share one address write.
    ReadPlan plan(std::span<const uint32_t> addrs, size_t maxSamples, bool merge) const;

    // One that reads `clock` only before the first and after the last sample.
    struct TimedPlan {
        ReadPlan plan; // of everything in the packet, as one sample
        size_t words, samples;
        // `fixed`: an address stays as it is until another one is written, rather than moving on with each read. So a single word has its address
        // sent only once, and the packet relies on starting with that of the clock.
        bool fixed;
        std::vector<uint32_t> at; // when each sample is read after the first look at the clock: at first a guess, in transfers,
        uint32_t end;             // and the second look
        // Turns what was read into samples that start with the clock.
        void expand(std::span<const uint32_t> raw, std::vector<uint32_t> &out) const;
    };
    // Has no samples if not even one fits.
    TimedPlan timedPlan(uint32_t clock, std::span<const uint32_t> addrs, size_t maxTransfers) const;

    // Checks a response to `plan` and appends its words, sample by sample, to `out`.
    static void decode(const ReadPlan &plan, std::span<const uint8_t> response, std::vector<uint32_t> &out);

    std::string condition() override;

private:
    struct Port {
        uint32_t main = 0, id = 0; // what to write to SELECT for CSW, TAR and DRW, and for IDR
        std::string name;
        uint32_t csw = kCsw;
    };
    static constexpr uint32_t kCsw = 0x23000052; // privileged data access, 32-bit, auto-increment
    // Several debug ports can share the wires: that of each core of an RP2040, for instance. They only answer
    // once they are woken up and one is picked, by its chip and which one it is there. `target` 0: just wake it.
    void wake(uint32_t target);
    bool callRp2040();
    bool findShared();
    std::optional<uint32_t> m_target; // for wake()
    bool m_rp2350 = false;
    void openPort();
    bool runsRiscv();
    Port findPort();
    bool hasCore(Port &port);
    void listPorts(uint32_t base, int depth, std::vector<uint32_t> &ports);
    Port m_port;
    bool m_known = false, m_v6 = false; // the port was found; the debug port is an ADIv6 one
    uint32_t readReg(uint8_t reg) { return m_swd.read(reg); }
    void writeReg(uint8_t reg, uint32_t value) { m_swd.write(reg, value); }

    // `fixedAt`: for a plan with fixed addresses, what the address is between packets
    void repeatPlan(const ReadPlan &plan, size_t errandSize, const std::function<bool(std::span<const uint32_t>)> &onWords, bool prompt, Errands *errands,
                    std::optional<uint32_t> fixedAt = {});
    void fixAddress(uint32_t address);
    void freeAddress();
    bool m_fixed = false;
    // Finds out how long this probe takes for each part of a packet, by having it read the clock everywhere.
    void measure(TimedPlan &plan, uint32_t clock, std::span<const uint32_t> addrs, size_t maxTransfers, bool prompt);
    std::map<Bytes, std::pair<std::vector<uint32_t>, uint32_t>> m_measured; // by the kinds of transfers

    swd::DebugPort m_swd;
    DapLink &m_dap;
    uint32_t m_clockHz;
    unsigned m_core;
    bool m_held = false;
    void needMemory(uint32_t address) const;
    uint32_t m_dpIdr = 0, m_apIdr = 0;
};

} // namespace probe
