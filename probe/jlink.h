// SEGGER J-Link, over USB. Needs none of SEGGER's software. Written from their "Reference manual
// for J-Link USB Protocol" (RM08001, revision 7).
#pragma once
#include "probe/probe_info.h"
#include "probe/swd_bits.h"

#include <memory>
#include <vector>

namespace probe {

class JLink final : public SwdBits {
public:
    // Opens the J-Link with this serial number or ProbeInfo::id (empty: the only one). Throws if there is none.
    explicit JLink(const std::string &serial = {});
    ~JLink() override;
    static std::vector<ProbeInfo> list();

    const std::string &name() const override;
    void holdReset(bool on) override;

protected:
    Bytes shift(const Bytes &drive, const Bytes &out, size_t bits) override;
    void setSpeed(uint32_t hz) override;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace probe
