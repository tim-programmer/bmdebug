// The USB-to-JTAG converter that Espressif builds into its RISC-V chips, such as the ESP32-C6. Written from chapter 32 of the
// "ESP32-C6 Technical Reference Manual" and from the "RISC-V External Debug Support" specification, version 0.13.
//
// To RiscvMemory it looks like a debug port whose memory port leads to the Debug Module, as an RP2350 has it. There is none
// of that here: each access to the port becomes a scan of the chain.
#pragma once
#include "probe/dap_link.h"
#include "probe/probe_info.h"

#include <memory>

namespace probe {

class EspJtag final : public DapLink {
public:
    // Opens the one with this serial number or ProbeInfo::id (empty: the only one). Throws if there is none.
    explicit EspJtag(const std::string &serial = {});
    ~EspJtag() override;
    static std::vector<ProbeInfo> list();

    const std::string &name() const override;
    size_t packetSize() const override { return 512; }
    size_t packetCount() const override { return 4; }
    bool jtag() const override { return true; }
    Bytes command(std::span<const uint8_t> request) override;
    void holdReset(bool on) override; // of all but this converter
    std::vector<Bytes> commands(std::span<const Bytes> requests) override;
    void stream(std::span<const uint8_t> request, size_t depth, const std::function<bool(std::span<const uint8_t>)> &onResponse,
                const std::function<bool(Bytes &)> &replace = {}) override;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace probe
