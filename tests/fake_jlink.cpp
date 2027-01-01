#include "tests/fake_jlink.h"

#include <algorithm>
#include <cstring>
#include <libusb.h>
#include <map>
#include <memory>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

using probe::Bytes;

std::vector<FakeJLink *> fakeJLinks;

void FakeJLink::reply(const Bytes &bytes)
{
    for (size_t at = 0; at < bytes.size(); at += size_t(packet))
        packets.emplace_back(bytes.begin() + long(at), bytes.begin() + long(std::min(bytes.size(), at + size_t(packet))));
    if (emptyPackets && bytes.size() % size_t(packet) == 0) {
        packets.emplace_back();
        empties++;
    }
}

void FakeJLink::command(const Bytes &c)
{
    const auto size = [&](size_t n) {
        if (c.size() != n)
            complaints.push_back("command " + std::to_string(c[0]) + " with " + std::to_string(c.size()) + " bytes");
        return c.size() == n;
    };
    const auto word = [](uint32_t v) { return Bytes{uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}; };
    if (std::any_of(packets.begin(), packets.end(), [](const Bytes &p) { return !p.empty(); }))
        complaints.push_back("a command before the last reply was read");
    if (c.empty())
        return complaints.push_back("an empty command");
    switch (c[0]) {
    case 0x05:
        if (size(3)) {
            speeds.push_back(c[1] | uint32_t(c[2]) << 8);
            speed(speeds.back());
        }
        break;
    case 0x07:
        if (size(1))
            reply({uint8_t(millivolts), uint8_t(millivolts >> 8), 1, 0, 0, 0, 1, 1});
        break;
    case 0xC0:
        if (size(1))
            reply({0x00, 0x6C, 0xDC, 0x02, 0x04, 0x00}); // 48 MHz, 4
        break;
    case 0xC7:
        if (!(caps >> 17 & 1))
            complaints.push_back("SELECT_IF is not supported");
        if (size(2)) {
            const uint32_t before = swd;
            if (c[1] < 32)
                swd = c[1] == 1;
            reply(word(c[1] == 0xFF ? interfaces : before));
        }
        break;
    case 0xCF: {
        const size_t bits = c.size() < 4 ? 0 : c[2] | size_t(c[3]) << 8, n = (bits + 7) / 8;
        if (!size(4 + 2 * n) || bits == 0)
            break;
        if (n > 2048)
            complaints.push_back("more bits than the buffers hold");
        if (!swd)
            complaints.push_back("a transfer without SWD");
        transfers++;
        largest = std::max(largest, bits);
        if (mute)
            break;
        Bytes in = shift(Bytes(c.begin() + 4, c.begin() + 4 + long(n)), Bytes(c.begin() + 4 + long(n), c.end()), bits);
        if (split) {
            reply(in);
            reply({status});
        } else {
            in.push_back(status);
            reply(in);
        }
        break;
    }
    case 0xDC:
    case 0xDD:
        if (size(1))
            reset(c[0] == 0xDC);
        break;
    case 0xEB: {
        // Parameters of a length, a number and that many bytes, up to a length of 0.
        std::map<unsigned, uint32_t> given;
        size_t at = 2;
        while (at + 6 <= c.size() && c[at] == 4) {
            given[c[at + 1]] = c[at + 2] | uint32_t(c[at + 3]) << 8 | uint32_t(c[at + 4]) << 16 | uint32_t(c[at + 5]) << 24;
            at += 6;
        }
        if (at + 1 != c.size() || c[at] != 0)
            return complaints.push_back("wrong parameters for SWO");
        const auto words = [&](std::initializer_list<uint32_t> values) {
            Bytes b;
            for (const uint32_t v : values)
                for (const uint8_t byte : word(v))
                    b.push_back(byte);
            return b;
        };
        switch (c[1]) {
        case 0x64:
            if (given.size() != 3 || given[1] != 0 || !given[2] || !given[4])
                complaints.push_back("SWO started without all it needs");
            if (!swoStatus) {
                swoHz = given[2];
                swoBuffer = given[4];
            }
            reply(word(swoStatus));
            break;
        case 0x65:
            swoHz = 0;
            reply(word(0));
            break;
        case 0x66: {
            const size_t n = std::min<size_t>(given[3], swo.size());
            Bytes b = words({swoStatus, uint32_t(n)});
            b.insert(b.end(), swo.begin(), swo.begin() + long(n));
            swo.erase(swo.begin(), swo.begin() + long(n));
            reply(b);
            break;
        }
        case 0x6E: reply(words({28, 0, 48'000'000, 8, 0xFFFF, 0, 0})); break; // 6 MHz at most
        default: complaints.push_back("unknown command for SWO " + std::to_string(c[1]));
        }
        break;
    }
    case 0xE8:
        if (size(1))
            reply(word(caps));
        break;
    default: complaints.push_back("unknown command " + std::to_string(c[0]));
    }
}

namespace {

template <typename T> FakeJLink *fake(T *p)
{
    const auto it = std::find(fakeJLinks.begin(), fakeJLinks.end(), reinterpret_cast<FakeJLink *>(p));
    return it == fakeJLinks.end() ? nullptr : *it;
}

std::map<libusb_device **, libusb_device **> lists; // ours, and the real one

struct Config {
    libusb_endpoint_descriptor endpoints[2]{};
    libusb_interface_descriptor alts[2]{};
    libusb_interface interfaces[2]{};
    libusb_config_descriptor config{};
};
std::map<const libusb_config_descriptor *, std::unique_ptr<Config>> configs;

} // namespace

static void *real(const char *name)
{
#ifdef _WIN32
    static const HMODULE library = LoadLibraryA("libusb-1.0.dll");
    return reinterpret_cast<void *>(GetProcAddress(library, name));
#else
    return dlsym(RTLD_NEXT, name);
#endif
}
#define REAL(name) (reinterpret_cast<decltype(&name)>(real(#name)))

extern "C" {

ssize_t LIBUSB_CALL libusb_get_device_list(libusb_context *ctx, libusb_device ***list)
{
    libusb_device **others;
    const ssize_t n = REAL(libusb_get_device_list)(ctx, &others);
    if (n < 0)
        return n;
    *list = new libusb_device *[size_t(n) + fakeJLinks.size() + 1]();
    std::copy(others, others + n, *list);
    std::transform(fakeJLinks.begin(), fakeJLinks.end(), *list + n, [](auto *f) { return reinterpret_cast<libusb_device *>(f); });
    lists[*list] = others;
    return n + ssize_t(fakeJLinks.size());
}

void LIBUSB_CALL libusb_free_device_list(libusb_device **list, int unref)
{
    REAL(libusb_free_device_list)(lists.at(list), unref);
    lists.erase(list);
    delete[] list;
}

int LIBUSB_CALL libusb_get_device_descriptor(libusb_device *dev, libusb_device_descriptor *desc)
{
    if (!fake(dev))
        return REAL(libusb_get_device_descriptor)(dev, desc);
    *desc = {};
    desc->idVendor = 0x1366;
    desc->idProduct = 0x0101;
    desc->iProduct = 2;
    desc->iSerialNumber = 3;
    return 0;
}

uint8_t LIBUSB_CALL libusb_get_bus_number(libusb_device *dev) { return fake(dev) ? 9 : REAL(libusb_get_bus_number)(dev); }

int LIBUSB_CALL libusb_get_port_numbers(libusb_device *dev, uint8_t *ports, int size)
{
    auto *f = fake(dev);
    if (!f)
        return REAL(libusb_get_port_numbers)(dev, ports, size);
    ports[0] = 4;
    ports[1] = uint8_t(f->port);
    return 2;
}

int LIBUSB_CALL libusb_open(libusb_device *dev, libusb_device_handle **handle)
{
    auto *f = fake(dev);
    if (!f)
        return REAL(libusb_open)(dev, handle);
    if (f->denied)
        return f->denied;
    f->opened++;
    *handle = reinterpret_cast<libusb_device_handle *>(f);
    return 0;
}

void LIBUSB_CALL libusb_close(libusb_device_handle *handle)
{
    if (auto *f = fake(handle))
        f->opened--;
    else
        REAL(libusb_close)(handle);
}

int LIBUSB_CALL libusb_get_active_config_descriptor(libusb_device *dev, libusb_config_descriptor **config)
{
    auto *f = fake(dev);
    if (!f)
        return REAL(libusb_get_active_config_descriptor)(dev, config);
    auto c = std::make_unique<Config>();
    c->endpoints[0] = {.bLength = 7, .bDescriptorType = 5, .bEndpointAddress = 0x81, .bmAttributes = 2, .wMaxPacketSize = uint16_t(f->packet),
                       .bInterval = 0, .bRefresh = 0, .bSynchAddress = 0, .extra = nullptr, .extra_length = 0};
    c->endpoints[1] = c->endpoints[0];
    c->endpoints[1].bEndpointAddress = 0x02;
    c->alts[0].bInterfaceClass = LIBUSB_CLASS_COMM; // a serial port, as many of them have
    c->alts[1].bInterfaceNumber = 2;
    c->alts[1].bInterfaceClass = 0xFF;
    c->alts[1].bInterfaceSubClass = c->alts[1].bInterfaceProtocol = f->otherInterface ? 0 : 0xFF;
    c->alts[1].bNumEndpoints = 2;
    c->alts[1].endpoint = c->endpoints;
    for (int i = 0; i < 2; i++)
        c->interfaces[i] = {&c->alts[i], 1};
    c->config.bNumInterfaces = 2;
    c->config.interface = c->interfaces;
    *config = &c->config;
    configs[*config] = std::move(c);
    return 0;
}

void LIBUSB_CALL libusb_free_config_descriptor(libusb_config_descriptor *config)
{
    if (!configs.erase(config))
        REAL(libusb_free_config_descriptor)(config);
}

int LIBUSB_CALL libusb_get_string_descriptor_ascii(libusb_device_handle *handle, uint8_t index, unsigned char *data, int length)
{
    auto *f = fake(handle);
    if (!f)
        return REAL(libusb_get_string_descriptor_ascii)(handle, index, data, length);
    const std::string text = index == 2 ? "J-Link" : index == 3 ? f->serial : "";
    const int n = std::min(length, int(text.size()));
    std::memcpy(data, text.data(), size_t(n));
    return n;
}

int LIBUSB_CALL libusb_claim_interface(libusb_device_handle *handle, int number)
{
    auto *f = fake(handle);
    if (!f)
        return REAL(libusb_claim_interface)(handle, number);
    if (f->busy)
        return LIBUSB_ERROR_BUSY;
    if (number != 2)
        f->complaints.push_back("the wrong interface");
    f->claimed = true;
    return 0;
}

int LIBUSB_CALL libusb_release_interface(libusb_device_handle *handle, int number)
{
    auto *f = fake(handle);
    if (!f)
        return REAL(libusb_release_interface)(handle, number);
    f->claimed = false;
    return 0;
}

int LIBUSB_CALL libusb_bulk_transfer(libusb_device_handle *handle, unsigned char endpoint, unsigned char *data, int length, int *done, unsigned timeout)
{
    auto *f = fake(handle);
    if (!f)
        return REAL(libusb_bulk_transfer)(handle, endpoint, data, length, done, timeout);
    if (!f->claimed)
        f->complaints.push_back("a transfer without claiming it");
    *done = 0;
    if (endpoint == 0x02) {
        f->command(Bytes(data, data + length));
        *done = length;
        return 0;
    }
    while (*done < length) {
        if (f->packets.empty())
            return LIBUSB_ERROR_TIMEOUT; // without the wait
        const Bytes p = f->packets.front();
        f->packets.pop_front();
        if (int(p.size()) > length - *done) {
            f->complaints.push_back("no room for a packet");
            return LIBUSB_ERROR_OVERFLOW;
        }
        std::copy(p.begin(), p.end(), data + *done);
        *done += int(p.size());
        if (int(p.size()) < f->packet)
            return 0;
    }
    return 0;
}

} // extern "C"
