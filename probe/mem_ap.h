// Target memory access through an ADIv5 MEM-AP over SWD.
#pragma once
#include "probe/dap_link.h"

namespace probe {

class MemAp final : public Memory {
public:
    // Connects over SWD, powers up the debug port and selects access port `ap`.
    // Does not reset or halt the target.
    MemAp(DapLink &dap, uint32_t clockHz, uint8_t ap = 0);
    ~MemAp() override;
    MemAp(const MemAp &) = delete;
    MemAp &operator=(const MemAp &) = delete;

    uint32_t dpIdr() const { return m_dpIdr; }
    uint32_t apIdr() const { return m_apIdr; }

    // Sets the connection up again, for instance after the target was reset.
    void reconnect();
    void clearErrors() override;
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

    // A prebuilt packet that reads the same words `samples` times over.
    struct ReadPlan {
        Bytes request;
        size_t words;   // per sample
        size_t samples; // per packet
    };
    // `maxSamples` 0 means as many as fit. A sample never spans two packets. With `merge`,
    // words that follow each other in memory share one address write.
    ReadPlan plan(std::span<const uint32_t> addrs, size_t maxSamples, bool merge) const;

    // Checks a response to `plan` and appends its words, sample by sample, to `out`.
    static void decode(const ReadPlan &plan, std::span<const uint8_t> response, std::vector<uint32_t> &out);

private:
    uint32_t readReg(uint8_t reg);
    void writeReg(uint8_t reg, uint32_t value);

    DapLink &m_dap;
    uint32_t m_clockHz;
    uint8_t m_ap;
    uint32_t m_dpIdr = 0, m_apIdr = 0;
};

} // namespace probe
