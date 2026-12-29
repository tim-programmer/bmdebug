// CMSIS-DAP v2 (USB bulk) transport.
#pragma once
#include "probe/dap_link.h"
#include "probe/probe_info.h"

#include <memory>

namespace probe {

class CmsisDap final : public DapLink {
public:
    // Opens the CMSIS-DAP v2 probe with this ProbeInfo::id, or whose serial contains `serial` (empty: any).
    // Throws if none matches, or if more than one does.
    explicit CmsisDap(const std::string &serial = {});
    ~CmsisDap() override;
    static std::vector<ProbeInfo> list();
    CmsisDap(const CmsisDap &) = delete;
    CmsisDap &operator=(const CmsisDap &) = delete;

    const std::string &name() const override;
    const std::string &serial() const;
    size_t packetSize() const override;
    size_t packetCount() const override;

    Bytes command(std::span<const uint8_t> request) override;
    void holdReset(bool on) override;
    std::vector<Bytes> commands(std::span<const Bytes> requests) override;
    void stream(std::span<const uint8_t> request, size_t depth,
                const std::function<bool(std::span<const uint8_t>)> &onResponse,
                const std::function<bool(Bytes &)> &replace = {}) override;

private:
    void send(std::span<const uint8_t> request);
    Bytes receive(uint8_t id);

    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace probe
