// Finds a debug probe on USB, and holds on to it. Only for the files that talk to one.
#pragma once
#include <cstdint>
#include <functional>
#include <libusb.h>
#include <string>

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
        std::function<bool(const std::string &serial)> serial;
        std::function<bool(const libusb_interface_descriptor &, const std::string &name)> interface;
    };

    UsbProbe() = default;
    ~UsbProbe();
    UsbProbe(const UsbProbe &) = delete;
    UsbProbe &operator=(const UsbProbe &) = delete;
    // Takes the only one that fits. Throws if there is none, or more than one.
    void open(const Wanted &wanted);

private:
    bool findInterface(libusb_device *dev, libusb_device_handle *h, const Wanted &wanted);
    int m_interface = -1; // once it is ours
};

} // namespace probe
