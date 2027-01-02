// What everything that talks to a debug port over SWD has in common. Only for the files that do.
#pragma once
#include "probe/dap_link.h"

#include <string>

namespace probe::swd {

// DAP_Transfer request bits: 0 = AP, 1 = read, 2-3 = register address bits A2-A3.
inline constexpr uint8_t kAp = 1, kRead = 2;
inline constexpr uint8_t DP_ABORT = 0x0, DP_DPIDR = 0x0, DP_CTRL_STAT = 0x4, DP_SELECT = 0x8;
inline constexpr uint8_t AP_CSW = kAp | 0x0, AP_TAR = kAp | 0x4, AP_DRW = kAp | 0xC, AP_IDR = kAp | 0xC;
inline constexpr uint8_t kTransfer = 0x05;

// Line reset, JTAG-to-SWD select, line reset, idle.
inline constexpr uint8_t kToSwd[] = {0x12, 136, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x9E, 0xE7,
                              0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};

void put32(Bytes &b, uint32_t v);
uint32_t get32(const uint8_t *p);
std::string hex(uint32_t v);
inline bool isMemory(uint32_t id) { return (id >> 13 & 0xF) == 8; } // the ID of an access port

// Throws if not all of the request was carried out, and `words` read.
void checkTransfer(std::span<const uint8_t> request, std::span<const uint8_t> response, size_t words);

class DebugPort {
public:
    explicit DebugPort(DapLink &link) : m_link(link) { }
    DapLink &link() { return m_link; }

    void connect(uint32_t clockHz); // sets the probe up, but sends nothing to the chip
    void pace(uint32_t clockHz, uint8_t idle); // idle cycles after each transfer
    uint32_t read(uint8_t reg);
    void write(uint8_t reg, uint32_t value);
    void clearErrors() { write(DP_ABORT, 0x1E); }
    void powerUp();

private:
    DapLink &m_link;
};

} // namespace probe::swd
