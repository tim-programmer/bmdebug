#include "probe/jlink.h"
#include "probe/log.h"
#include "probe/usb_probe.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

namespace probe {
namespace {

constexpr uint16_t kSegger = 0x1366; // USB vendor
constexpr unsigned kTimeoutMs = 5000; // what the J-Link itself allows for a command

constexpr uint32_t kSwoBuffer = 32768; // in the J-Link

enum Command : uint8_t {
    SetSpeed = 0x05,
    GetState = 0x07,
    GetSpeeds = 0xC0,
    SelectInterface = 0xC7,
    ShiftBits = 0xCF, // EMU_CMD_HW_JTAG3, which is for SWD too
    ResetLow = 0xDC,
    ResetHigh = 0xDD,
    GetCaps = 0xE8,
    Swo = 0xEB,
};
constexpr unsigned kCanGetSpeeds = 9, kCanSelectInterface = 17, kCanSwo = 23; // bits of GetCaps
enum SwoCommand : uint8_t { SwoStart = 0x64, SwoStop = 0x65, SwoRead = 0x66, SwoSpeeds = 0x6E };
enum SwoParameter : uint8_t { SwoMode = 1, SwoBaud = 2, SwoReadSize = 3, SwoBuffer = 4 }; // each of 4 bytes
constexpr uint8_t kSwd = 1, kWhichInterfaces = 0xFF;

uint32_t get32(const Bytes &b, size_t at = 0) { return b[at] | uint32_t(b[at + 1]) << 8 | uint32_t(b[at + 2]) << 16 | uint32_t(b[at + 3]) << 24; }

std::string withoutZeros(const std::string &serial) { return serial.substr(std::min(serial.find_first_not_of('0'), serial.size())); }

const UsbProbe::Wanted kWanted{
    "J-Link", [](const auto &device) { return device.idVendor == kSegger; },
    [](const std::string &its, const std::string &serial) { return !withoutZeros(serial).empty() && withoutZeros(its) == withoutZeros(serial); },
    [](const auto &interface, const std::string &) { return interface.bInterfaceSubClass == 0xFF && interface.bInterfaceProtocol == 0xFF; }};

Bytes swoCommand(SwoCommand what, std::initializer_list<std::pair<SwoParameter, uint32_t>> parameters)
{
    Bytes b{Swo, what};
    for (const auto &[name, v] : parameters)
        b.insert(b.end(), {4, name, uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)});
    b.push_back(0);
    return b;
}

} // namespace

struct JLink::Impl {
    UsbProbe usb;
    uint32_t maxKhz = 50000;
    bool canSwo = false;
    bool stale = true; // replies may be left that nobody waited for

    void send(const Bytes &command)
    {
        // Or each command would get the answer to an earlier one from then on.
        Bytes junk(size_t(usb.packet) * 64);
        for (int i = 0, n; stale && i < 100; i++)
            stale = libusb_bulk_transfer(usb.handle, usb.in, junk.data(), int(junk.size()), &n, 20) == 0;
        stale = true; // unless this goes well
        int n = 0;
        checkUsb(libusb_bulk_transfer(usb.handle, usb.out, const_cast<uint8_t *>(command.data()), int(command.size()), &n, kTimeoutMs), "USB write to the J-Link");
        if (size_t(n) != command.size())
            throw std::runtime_error("the J-Link did not take a whole command");
        stale = false;
    }

    // Sends a command and reads its reply, which can come in several pieces. An empty packet may
    // follow one that fills its last packet, and then only shows up at the next read.
    // `sized`: that is only the head, with the size of the rest in its second word.
    Bytes ask(const Bytes &command, size_t size, bool sized = false)
    {
        send(command);
        stale = true; // unless this goes well
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kTimeoutMs);
        const auto packet = size_t(usb.packet);
        Bytes reply(size + packet);
        size_t got = 0;
        while (got < size) {
            int n = 0;
            // Whole packets, or libusb has nowhere to put the rest of one.
            const size_t room = (size - got + packet - 1) / packet * packet;
            checkUsb(libusb_bulk_transfer(usb.handle, usb.in, reply.data() + got, int(room), &n, kTimeoutMs), "USB read from the J-Link");
            got += size_t(n);
            if (sized && size == 8 && got >= size) // the length of the rest
                size += std::min<size_t>(get32(reply, 4), kSwoBuffer);
            reply.resize(std::max(reply.size(), size + packet));
            if (n == 0 && std::chrono::steady_clock::now() > end)
                throw std::runtime_error("the J-Link does not answer");
        }
        if (got != size)
            throw std::runtime_error("unexpected reply from the J-Link");
        stale = false;
        reply.resize(size);
        return reply;
    }
};

JLink::JLink(const std::string &serial) : d(std::make_unique<Impl>())
{
    d->usb.open(kWanted, serial);
    if (d->usb.name.empty())
        d->usb.name = "J-Link";
    if (const auto number = withoutZeros(d->usb.serial); !number.empty())
        d->usb.name += " " + number;

    const uint32_t can = get32(d->ask({GetCaps}, 4));
    if (!(can >> kCanSelectInterface & 1) || !(get32(d->ask({SelectInterface, kWhichInterfaces}, 4)) >> kSwd & 1))
        throw std::runtime_error("this J-Link does not support SWD");
    d->canSwo = can >> kCanSwo & 1;
    d->ask({SelectInterface, kSwd}, 4); // answers with the one before
    if (can >> kCanGetSpeeds & 1) {
        const Bytes speeds = d->ask({GetSpeeds}, 6);
        if (const unsigned divider = speeds[4] | unsigned(speeds[5]) << 8)
            if (const uint32_t khz = get32(speeds) / divider / 1000)
                d->maxKhz = std::min(d->maxKhz, khz);
    }
    const Bytes state = d->ask({GetState}, 8);
    if ((state[0] | state[1] << 8) < 1000) // mV
        throw std::runtime_error("the J-Link sees no target voltage: check the cable and that the board has power");
}

JLink::~JLink() = default;

std::vector<ProbeInfo> JLink::list()
{
    auto all = UsbProbe::list(kWanted);
    for (auto &p : all) {
        if (p.id == p.serial) // as it is printed on them
            p.id = withoutZeros(p.serial);
        p.serial = withoutZeros(p.serial);
        if (p.id.empty())
            p.id = p.port;
    }
    return all;
}

const std::string &JLink::name() const { return d->usb.name; }

Bytes JLink::shift(const Bytes &drive, const Bytes &out, size_t bits)
{
    const size_t bytes = (bits + 7) / 8;
    if (bits == 0 || bits > 0xFFFF || drive.size() != bytes || out.size() != bytes)
        throw std::logic_error("wrong number of bits for a J-Link");
    Bytes command{ShiftBits, 0, uint8_t(bits), uint8_t(bits >> 8)};
    command.reserve(4 + 2 * bytes);
    command.insert(command.end(), drive.begin(), drive.end());
    command.insert(command.end(), out.begin(), out.end());
    Bytes in = d->ask(command, bytes + 1);
    if (in.back() != 0)
        throw std::runtime_error("the J-Link reports error " + std::to_string(in.back()) + " for an SWD transfer");
    in.pop_back();
    return in;
}

void JLink::setSpeed(uint32_t hz)
{
    const uint32_t khz = std::clamp<uint32_t>(hz / 1000, 5, std::max(d->maxKhz, 5u));
    d->send({SetSpeed, uint8_t(khz), uint8_t(khz >> 8)});
}

class JLink::Receiver final : public SwoPort {
public:
    explicit Receiver(Impl &d) : m_d(d) { }
    ~Receiver() override
    {
        try {
            stop();
        } catch (const std::exception &) { } // it may be gone
    }

    uint32_t start(uint32_t baud) override
    {
        stop();
        const Bytes r = m_d.ask(swoCommand(SwoSpeeds, {{SwoMode, 0}}), 28);
        const uint32_t hz = get32(r, 8), least = std::max(1u, get32(r, 12)), most = std::max(least, get32(r, 16));
        // The chip fits itself to this one, so it may be a little off what was asked for.
        if (baud > hz / least) {
            log("This J-Link receives SWO at " + std::to_string(hz / least / 1000) + " kbaud at most");
            baud = hz / least;
        }
        const uint32_t divider = std::clamp((hz + baud / 2) / std::max(1u, baud), least, most), actual = hz / divider;
        if (std::abs(double(actual) / baud - 1) > 0.1)
            throw std::runtime_error("this J-Link cannot receive SWO at " + std::to_string(baud) + " baud. The nearest is " + std::to_string(actual));
        if (const uint32_t status = get32(m_d.ask(swoCommand(SwoStart, {{SwoMode, 0}, {SwoBaud, actual}, {SwoBuffer, kSwoBuffer}}), 4)))
            throw std::runtime_error("the J-Link reports error " + std::to_string(int32_t(status)) + " for receiving SWO");
        m_on = true;
        return actual;
    }
    void stop() override
    {
        if (std::exchange(m_on, false))
            m_d.ask(swoCommand(SwoStop, {}), 4);
    }
    Data read() override
    {
        Data data;
        if (!m_on)
            return data;
        data.bytes = m_d.ask(swoCommand(SwoRead, {{SwoReadSize, kSwoBuffer}}), 8, true);
        data.lost = get32(data.bytes) & 1;
        data.bytes.erase(data.bytes.begin(), data.bytes.begin() + 8);
        return data;
    }

private:
    Impl &m_d;
    bool m_on = false;
};

std::unique_ptr<SwoPort> JLink::swo() { return d->canSwo ? std::make_unique<Receiver>(*d) : nullptr; }

void JLink::holdReset(bool on) { d->send({on ? ResetLow : ResetHigh}); }

} // namespace probe
