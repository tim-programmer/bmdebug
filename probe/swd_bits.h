// Carries out CMSIS-DAP commands on a probe that can only shift raw SWD bits.
#pragma once
#include "probe/dap_link.h"

namespace probe {

class SwdBits : public DapLink {
public:
    size_t packetSize() const override { return 1028; } // room for 255 words
    size_t packetCount() const override { return 1; }
    Bytes command(std::span<const uint8_t> request) override;

protected:
    // Shifts `bits` clock cycles, least significant bit first. Where a bit of `drive` is
    // set the host puts out the bit from `out`, elsewhere the target drives the line.
    // Returns the line's level in every cycle.
    virtual Bytes shift(const Bytes &drive, const Bytes &out, size_t bits) = 0;
    virtual void setSpeed(uint32_t hz) = 0;

private:
    Bytes transfer(std::span<const uint8_t> request);
    bool align(const Bytes &in);

    unsigned m_idle = 2, m_retries = 100;
    // More idle cycles after each transfer, for a chip that is too slow for the clock. They grow
    // when WAITs, which cost trips over USB, come sooner than the cycles spent since the last one
    // would have been worth, and shrink otherwise.
    unsigned m_extra = 0;
    size_t m_spent = 0;
    bool m_laxTold = false;
    int m_skew = 0; // how many cycles later than expected the probe returns the bits
};

} // namespace probe
