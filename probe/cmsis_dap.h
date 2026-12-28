// CMSIS-DAP v2 (USB bulk) transport.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace probe {

using Bytes = std::vector<uint8_t>;

class CmsisDap {
public:
    // Opens the first CMSIS-DAP v2 probe whose serial contains `serial` (empty: any).
    // Throws if none matches, or if more than one does.
    explicit CmsisDap(const std::string &serial = {});
    ~CmsisDap();
    CmsisDap(const CmsisDap &) = delete;
    CmsisDap &operator=(const CmsisDap &) = delete;

    const std::string &name() const;
    const std::string &serial() const;
    size_t packetSize() const;
    size_t packetCount() const;

    // One command, one response. Checks that the response echoes the command ID.
    Bytes command(std::span<const uint8_t> request);
    // As above, for commands that answer with a single DAP_OK status byte.
    void commandOk(std::span<const uint8_t> request);

    // Several commands, with as many in flight as the probe can hold. Returns the
    // responses in order.
    std::vector<Bytes> commands(std::span<const Bytes> requests);

    void setClock(uint32_t hz);

    // Sends `request` over and over with `depth` packets in flight. `onResponse` gets each
    // response in order and returns false to stop; packets already in flight are still
    // delivered, and its result is then ignored.
    void stream(std::span<const uint8_t> request, size_t depth,
                const std::function<bool(std::span<const uint8_t>)> &onResponse);

private:
    void send(std::span<const uint8_t> request);
    Bytes receive(uint8_t id);

    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace probe
