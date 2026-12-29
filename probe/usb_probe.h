// Finds a debug probe on USB, and holds on to it. Only for the files that talk to one.
#pragma once
#include "probe/probe_info.h"

#include <cstdint>
#include <functional>
#include <libusb.h>
#include <string>
#include <vector>

namespace probe {

void checkUsb(int rc, const char *what); // throws std::runtime_error if it is an error

struct UsbProbe {
    libusb_context *ctx = nullptr;
    libusb_device_handle *handle = nullptr;
    uint8_t out = 0, in = 0; // endpoints
    int packet = 64;         // the most that fits in a packet of `in`
    std::string name, serial;

    struct Wanted {
        const char *what;                                            // for messages
        std::function<bool(const libusb_device_descriptor &)> device; // before it is opened
        std::function<bool(const std::string &its, const std::string &serial)> fits; // besides an equal one
        std::function<bool(const libusb_interface_descriptor &, const std::string &name)> interface;
    };

    UsbProbe() = default;
    ~UsbProbe();
    UsbProbe(const UsbProbe &) = delete;
    UsbProbe &operator=(const UsbProbe &) = delete;
    // Takes the one with this ProbeInfo::id or serial number, or the only one if it is empty.
    // Throws if there is none, or more than one.
    void open(const Wanted &wanted, const std::string &id);
    // Those that are plugged in. Opens each for a moment, but claims none.
    static std::vector<ProbeInfo> list(const Wanted &wanted);

private:
    int m_interface = -1; // once it is ours
};

} // namespace probe
