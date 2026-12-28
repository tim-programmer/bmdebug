#include "probe/usb_probe.h"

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

// The first two endpoints have to be bulk ones, one for each direction. More may follow, for SWO.
bool UsbProbe::findInterface(libusb_device *dev, libusb_device_handle *h, const Wanted &wanted)
{
    libusb_config_descriptor *config;
    if (libusb_get_active_config_descriptor(dev, &config) < 0)
        return false;
    bool ok = false;
    for (int i = 0; i < config->bNumInterfaces && !ok; i++) {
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
            !wanted.interface(alt, stringDescriptor(h, alt.iInterface)))
            continue;
        if (!handle) { // or else there already is one, and this only gets counted
            out = to->bEndpointAddress;
            in = from->bEndpointAddress;
            packet = from->wMaxPacketSize ? from->wMaxPacketSize : 64;
            m_interface = alt.bInterfaceNumber;
        }
        ok = true;
    }
    libusb_free_config_descriptor(config);
    return ok;
}

void UsbProbe::open(const Wanted &wanted)
{
    checkUsb(libusb_init(&ctx), "libusb_init");
    libusb_device **list;
    const ssize_t count = libusb_get_device_list(ctx, &list);
    checkUsb(static_cast<int>(count), "listing USB devices");

    int matches = 0;
    bool denied = false;
    for (ssize_t i = 0; i < count; i++) {
        libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) < 0 || desc.bDeviceClass == LIBUSB_CLASS_HUB || !wanted.device(desc))
            continue;
        libusb_device_handle *h;
        const int rc = libusb_open(list[i], &h);
        if (rc < 0) {
            denied |= rc == LIBUSB_ERROR_ACCESS;
            continue;
        }
        const std::string sn = stringDescriptor(h, desc.iSerialNumber);
        if (wanted.serial(sn) && findInterface(list[i], h, wanted) && ++matches == 1) {
            handle = h;
            serial = sn;
            name = stringDescriptor(h, desc.iProduct);
        } else {
            libusb_close(h);
        }
    }
    libusb_free_device_list(list, 1);

    const int number = m_interface;
    m_interface = -1; // not claimed yet
    if (matches == 0)
        throw std::runtime_error("no " + std::string(wanted.what) + " found" +
                                 (denied ? " (some USB devices could not be opened: check udev rules)" : ""));
    if (matches > 1)
        throw std::runtime_error("more than one " + std::string(wanted.what) + " found; give a serial number");
    checkUsb(libusb_claim_interface(handle, number), "claiming the probe (is another debugger using it?)");
    m_interface = number;
}

} // namespace probe
