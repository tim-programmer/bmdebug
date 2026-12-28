// Target memory access through an ADIv5 MEM-AP over SWD.
#pragma once
#include "probe/cmsis_dap.h"

#include <cstdint>
#include <span>
#include <vector>

namespace probe {

class MemAp {
public:
    // Connects over SWD, powers up the debug port and selects access port `ap`.
    // Does not reset or halt the target.
    MemAp(CmsisDap &dap, uint32_t clockHz, uint8_t ap = 0);
    ~MemAp();
    MemAp(const MemAp &) = delete;
    MemAp &operator=(const MemAp &) = delete;

    uint32_t dpIdr() const { return m_dpIdr; }
    uint32_t apIdr() const { return m_apIdr; }

    uint32_t read32(uint32_t addr);
    void write32(uint32_t addr, uint32_t value);

    // A run of consecutive words to read, or one word to write.
    struct Op {
        uint32_t address;
        uint32_t words = 1;
        bool write = false;
        uint32_t value = 0;
    };
    // Carries out the operations in order, packed into as few packets as possible.
    // Returns everything that was read.
    std::vector<uint32_t> batch(std::span<const Op> ops);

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

    CmsisDap &m_dap;
    uint32_t m_dpIdr = 0, m_apIdr = 0;
};

} // namespace probe
