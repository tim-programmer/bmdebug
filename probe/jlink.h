// SEGGER J-Link, over USB. Needs none of SEGGER's software. Written from their "Reference manual
// for J-Link USB Protocol" (RM08001, revision 7). That only names the command for SWO. What is in it
// is as in the documentation of probe-rs (MIT or Apache 2.0).
#pragma once
#include "probe/probe_info.h"
#include "probe/swd_bits.h"
#include "probe/swo.h"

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
    std::unique_ptr<SwoPort> swo(); // null if it can't receive any. Only while this exists

protected:
    Bytes shift(const Bytes &drive, const Bytes &out, size_t bits) override;
    void setSpeed(uint32_t hz) override;

private:
    struct Impl;
    class Receiver;
    std::unique_ptr<Impl> d;
};

} // namespace probe
