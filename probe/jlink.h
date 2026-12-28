// SEGGER J-Link, through the open source libjaylink. SEGGER's own software is not needed.
#pragma once
#include "probe/swd_bits.h"

#include <memory>

namespace probe {

class JLink final : public SwdBits {
public:
    // Opens the J-Link with this serial number (empty: the only one). Throws if there is none,
    // or if this program was built without libjaylink.
    explicit JLink(const std::string &serial = {});
    ~JLink() override;

    static bool available(); // whether it was built in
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
