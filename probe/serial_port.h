// A serial port of this computer, such as the one that a board or its debug probe has on USB. It is read all the time, in a thread of its
// own, until something goes wrong, such as unplugging it. Then it takes a new SerialPort.
#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace probe {

struct SerialPortInfo {
    std::string path;        // to open it: "/dev/ttyACM0" or "COM3"
    std::string description; // may be empty
    uint16_t vendor = 0, product = 0; // on USB
    std::string serial;      // may be empty
    std::string port;        // as ProbeInfo::port; empty if not known
    int interface = -1;      // of the USB device; -1: not known

    // Espressif's USB JTAG has a serial port too. Its two control lines reset the chip.
    bool espressif() const { return vendor == 0x303A && product == 0x1001; }
    std::string id() const; // stays the same when the device gets another path
};

class SerialPort {
public:
    static std::vector<SerialPortInfo> list();

    SerialPort(const SerialPortInfo &info, uint32_t baud);
    ~SerialPort();
    SerialPort(const SerialPort &) = delete;
    SerialPort &operator=(const SerialPort &) = delete;

    std::vector<uint8_t> take(); // what came since the last time
    bool send(std::span<const uint8_t> bytes); // false: too much is waiting already
    bool isOpen() const; // not before it has been opened, nor after it has ended
    std::string problem() const; // why it has ended, or empty

private:
    struct Impl;
    std::shared_ptr<Impl> d;
};

} // namespace probe
