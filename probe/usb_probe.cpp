#include "probe/usb_probe.h"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <utility>

namespace probe {
namespace {

std::string stringDescriptor(libusb_device_handle *h, uint8_t index)
{
    unsigned char text[256];
    const int n = index ? libusb_get_string_descriptor_ascii(h, index, text, sizeof text) : 0;
    return n > 0 ? std::string(reinterpret_cast<char *>(text), size_t(n)) : "";
}

struct Closer {
    void operator()(libusb_device_handle *h) const { libusb_close(h); }
};

struct Found {
    ProbeInfo info;
    std::unique_ptr<libusb_device_handle, Closer> handle; // none if it cannot be opened
    uint8_t out = 0, in = 0;
    int packet = 64, interface = -1;
};

std::string portOf(libusb_device *dev)
{
    uint8_t ports[8];
    const int n = libusb_get_port_numbers(dev, ports, sizeof ports);
    std::string text = "usb:" + std::to_string(libusb_get_bus_number(dev));
    for (int i = 0; i < n; i++)
        text += (i ? "." : "-") + std::to_string(ports[i]);
    return n > 0 ? text : text + "@" + std::to_string(libusb_get_device_address(dev));
}

std::string whyNotOpened(int rc)
{
#ifdef _WIN32
    if (rc == LIBUSB_ERROR_ACCESS || rc == LIBUSB_ERROR_BUSY)
        return "another program is using it";
    if (rc == LIBUSB_ERROR_NOT_SUPPORTED || rc == LIBUSB_ERROR_NOT_FOUND)
        return "it does not have the WinUSB driver";
#else
    if (rc == LIBUSB_ERROR_ACCESS)
        return "no permission: check udev rules";
#endif
    return libusb_strerror(rc);
}

// The first two endpoints have to be bulk ones, one for each direction. More may follow, for SWO.
bool findInterface(libusb_device *dev, const UsbProbe::Wanted &wanted, Found &found)
{
    libusb_config_descriptor *config;
    if (libusb_get_active_config_descriptor(dev, &config) < 0)
        return false;
    for (int i = 0; i < config->bNumInterfaces && found.interface < 0; i++) {
        if (config->interface[i].num_altsetting < 1)
            continue;
        const auto &alt = config->interface[i].altsetting[0];
        if (alt.bInterfaceClass != LIBUSB_CLASS_VENDOR_SPEC || alt.bNumEndpoints < 2)
            continue;
        const auto *to = &alt.endpoint[0], *from = &alt.endpoint[1];
        if (to->bEndpointAddress & LIBUSB_ENDPOINT_IN)
            std::swap(to, from);
        const auto bulk = [](const auto *e) { return (e->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK; };
        if (!bulk(to) || !bulk(from) || (to->bEndpointAddress & LIBUSB_ENDPOINT_IN) || !(from->bEndpointAddress & LIBUSB_ENDPOINT_IN) ||
            !wanted.interface(alt, found.handle ? stringDescriptor(found.handle.get(), alt.iInterface) : ""))
            continue;
        found.out = to->bEndpointAddress;
        found.in = from->bEndpointAddress;
        found.packet = from->wMaxPacketSize ? from->wMaxPacketSize : 64;
        found.interface = alt.bInterfaceNumber;
    }
    libusb_free_config_descriptor(config);
    return found.interface >= 0;
}

// Those that cannot be opened are included if it still shows what they are. If not, `denied` tells
// that there was a device without permission.
std::vector<Found> scan(libusb_context *ctx, const UsbProbe::Wanted &wanted, bool *denied = nullptr)
{
    libusb_device **list;
    const ssize_t count = libusb_get_device_list(ctx, &list);
    checkUsb(static_cast<int>(count), "listing USB devices");
    std::vector<Found> all;
    for (ssize_t i = 0; i < count; i++) {
        libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) < 0 || desc.bDeviceClass == LIBUSB_CLASS_HUB || !wanted.device(desc))
            continue;
        Found f;
        libusb_device_handle *h = nullptr;
        const int rc = libusb_open(list[i], &h);
        if (rc == 0)
            f.handle.reset(h);
        if (!findInterface(list[i], wanted, f)) {
            if (rc == LIBUSB_ERROR_ACCESS && denied)
                *denied = true;
            continue;
        }
        f.info.port = portOf(list[i]);
        if (rc == 0) {
            f.info.serial = stringDescriptor(h, desc.iSerialNumber);
            f.info.name = stringDescriptor(h, desc.iProduct);
        } else {
            f.info.problem = whyNotOpened(rc);
        }
        all.push_back(std::move(f));
    }
    libusb_free_device_list(list, 1);
    for (Found &f : all) { // cheap ones can all have the same number
        const auto same = [&](const Found &o) { return o.info.serial == f.info.serial; };
        f.info.id = f.info.serial.empty() || std::count_if(all.begin(), all.end(), same) > 1 ? f.info.port : f.info.serial;
    }
    return all;
}

} // namespace

void checkUsb(int rc, const char *what)
{
    if (rc < 0)
        throw std::runtime_error(std::string(what) + ": " + libusb_strerror(rc));
}

UsbProbe::~UsbProbe()
{
    if (handle) {
        if (m_interface >= 0)
            libusb_release_interface(handle, m_interface);
        libusb_close(handle);
    }
    if (ctx)
        libusb_exit(ctx);
}

void UsbProbe::open(const Wanted &wanted, const std::string &chosen)
{
    checkUsb(libusb_init(&ctx), "libusb_init");
    bool denied = false;
    std::vector<Found> all = scan(ctx, wanted, &denied);
    const std::string what = wanted.what;
    std::string id = chosen;
    // For tests, next to other probes. If it is a CMSIS-DAP one that is not there, this has to fail rather than to use another board.
    if (const char *mine = std::getenv("BMDEBUG_PROBE"); mine && id.empty() && (what != "J-Link" || std::any_of(all.begin(), all.end(), [&](const Found &f) { return f.info.serial == mine; })))
        id = mine;
    if (!id.empty()) {
        // One that is exactly this goes before others that also fit.
        const auto exact = [&](const Found &f) { return f.info.id == id || f.info.port == id || f.info.serial == id; };
        const bool any = std::any_of(all.begin(), all.end(), exact);
        std::erase_if(all, [&](const Found &f) { return any ? !exact(f) : !wanted.fits(f.info.serial, id); });
    }
    const auto usable = [](const Found &f) { return f.handle != nullptr; };
    const auto count = std::count_if(all.begin(), all.end(), usable);
    if (count == 0 && !all.empty())
        throw std::runtime_error("the " + what + (all[0].info.serial.empty() ? " at " + all[0].info.port : " " + all[0].info.serial) +
                                 " cannot be opened: " + all[0].info.problem);
    if (count == 0)
        throw std::runtime_error("no " + what + " found" + (id.empty() ? "" : " with serial number or port " + id) +
                                 (denied ? " (some USB devices could not be opened: check udev rules)" : ""));
    if (count > 1) {
        std::string ids;
        for (const Found &f : all)
            if (usable(f))
                ids += (ids.empty() ? "" : ", ") + f.info.id;
        throw std::runtime_error("more than one " + what + " found (" + ids + "): choose one");
    }
    Found &f = *std::find_if(all.begin(), all.end(), usable);
    handle = f.handle.release();
    out = f.out;
    in = f.in;
    packet = f.packet;
    name = f.info.name;
    serial = f.info.serial;
    checkUsb(libusb_claim_interface(handle, f.interface), "claiming the probe (is another debugger using it?)");
    m_interface = f.interface;
}

std::vector<ProbeInfo> UsbProbe::list(const Wanted &wanted)
{
    UsbProbe usb; // for its context
    checkUsb(libusb_init(&usb.ctx), "libusb_init");
    std::vector<ProbeInfo> infos;
    for (Found &f : scan(usb.ctx, wanted))
        infos.push_back(std::move(f.info));
    return infos;
}

} // namespace probe
