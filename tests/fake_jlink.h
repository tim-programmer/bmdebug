// Puts imitation J-Links on the USB bus of this program, next to the real devices: fake_jlink.cpp
// takes the place of the libusb functions that are used for them. They follow SEGGER's manual to
// the letter, and complain about whatever it does not allow. SWO is not in there: see probe/jlink.h.
#pragma once
#include "probe/memory.h"

#include <deque>
#include <functional>
#include <string>
#include <vector>

struct FakeJLink {
    std::string serial = "000012345678";
    int port = 1; // of the hub at port 4 of bus 9
    int packet = 64;
    bool split = false;       // sends the status of a transfer by itself
    bool emptyPackets = true; // after a reply that fills its last packet
    int denied = 0; // the error for opening it
    bool busy = false, otherInterface = false;
    uint32_t caps = 0x3BFF7FBF, interfaces = 3; // those in the manual
    unsigned millivolts = 3267;
    uint8_t status = 0; // of a transfer
    bool mute = false;  // does not answer transfers
    std::function<probe::Bytes(const probe::Bytes &drive, const probe::Bytes &out, size_t bits)> shift;
    std::function<void(uint32_t khz)> speed = [](uint32_t) {};
    std::function<void(bool low)> reset = [](bool) {};
    probe::Bytes swo;           // received, and not fetched yet
    uint32_t swoStatus = 0;     // of each answer about SWO
    uint32_t swoHz = 0, swoBuffer = 0; // 0: not receiving

    // What happened
    std::vector<std::string> complaints;
    std::vector<uint32_t> speeds;
    size_t transfers = 0, largest = 0, empties = 0;
    bool swd = false, claimed = false;
    int opened = 0;
    std::deque<probe::Bytes> packets; // not yet read

    void command(const probe::Bytes &c);
    void reply(const probe::Bytes &bytes);
};

extern std::vector<FakeJLink *> fakeJLinks; // those that are plugged in
