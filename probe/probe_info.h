// A debug probe that is plugged in.
#pragma once
#include <string>

namespace probe {

struct ProbeInfo {
    std::string id;      // for Endpoint::serial: the serial number, or the USB port if that does not tell it apart
    std::string name;    // may be empty
    std::string serial;  // may be empty
    std::string port;    // such as "usb:1-4.2": bus 1, port 4 of it, port 2 of the hub there
    std::string problem; // why it cannot be used, or empty
};

} // namespace probe
