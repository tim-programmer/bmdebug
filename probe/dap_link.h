// Something that carries out CMSIS-DAP commands: a real probe, or an imitation of one.
#pragma once
#include "probe/memory.h"

#include <stdexcept>
#include <string>

namespace probe {

class DapLink {
public:
    virtual ~DapLink() = default;

    virtual const std::string &name() const = 0;
    virtual size_t packetSize() const = 0;
    virtual size_t packetCount() const = 0;
    virtual bool jtag() const { return false; } // it leads to the Debug Module of a RISC-V chip, see EspJtag

    // One command, one response. Checks that the response echoes the command ID.
    virtual Bytes command(std::span<const uint8_t> request) = 0;
    // Pulls the target's reset pin low, or lets go of it.
    virtual void holdReset(bool) { throw std::runtime_error("this probe has no reset pin"); }
    // Several commands, with as many in flight as the probe can hold. Returns the
    // responses in order.
    virtual std::vector<Bytes> commands(std::span<const Bytes> requests)
    {
        std::vector<Bytes> replies;
        for (const Bytes &r : requests)
            replies.push_back(command(r));
        return replies;
    }
    // Sends `request` over and over with `depth` packets in flight. `onResponse` gets each
    // response in order and returns false to stop; packets already in flight are still
    // delivered, and its result is then ignored. `replace`, if any, is asked once for each
    // packet sent, in order, and can fill in another request to send instead.
    virtual void stream(std::span<const uint8_t> request, size_t /*depth*/,
                        const std::function<bool(std::span<const uint8_t>)> &onResponse,
                        const std::function<bool(Bytes &)> &replace = {})
    {
        Bytes other;
        while (onResponse(command(replace && replace(other) ? std::span<const uint8_t>(other) : request))) { }
    }

    // For commands that answer with a single DAP_OK status byte.
    void commandOk(std::span<const uint8_t> request)
    {
        if (command(request)[1] != 0)
            throw std::runtime_error("probe rejected CMSIS-DAP command " + std::to_string(request[0]));
    }
    void setClock(uint32_t hz)
    {
        const uint8_t r[] = {0x11, uint8_t(hz), uint8_t(hz >> 8), uint8_t(hz >> 16), uint8_t(hz >> 24)};
        commandOk(r);
    }
};

} // namespace probe
