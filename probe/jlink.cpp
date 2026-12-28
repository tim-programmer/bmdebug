#include "probe/jlink.h"

#include <algorithm>
#include <cstdlib>

#ifdef HAVE_JAYLINK
#include <libjaylink/libjaylink.h>

namespace probe {
namespace {

void check(int rc, const char *what)
{
    if (rc != JAYLINK_OK)
        throw std::runtime_error(std::string("J-Link: ") + what + ": " + jaylink_strerror(rc));
}

} // namespace

struct JLink::Impl {
    jaylink_context *context = nullptr;
    jaylink_device_handle *handle = nullptr;
    std::string name;

    ~Impl()
    {
        if (handle)
            jaylink_close(handle);
        if (context)
            jaylink_exit(context);
    }
};

JLink::JLink(const std::string &serial) : d(std::make_unique<Impl>())
{
    check(jaylink_init(&d->context), "starting libjaylink");
    check(jaylink_discovery_scan(d->context, JAYLINK_HIF_USB), "looking for probes");
    jaylink_device **devices;
    size_t count = 0;
    check(jaylink_get_devices(d->context, &devices, &count), "listing probes");
    jaylink_device *chosen = nullptr;
    int matches = 0;
    uint32_t number = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t sn = 0;
        const bool known = jaylink_device_get_serial_number(devices[i], &sn) == JAYLINK_OK;
        if (serial.empty() || (known && sn == std::strtoul(serial.c_str(), nullptr, 10))) {
            if (++matches == 1) {
                chosen = jaylink_ref_device(devices[i]);
                number = sn;
            }
        }
    }
    jaylink_free_devices(devices, true);
    if (matches != 1) {
        if (chosen)
            jaylink_unref_device(chosen);
        throw std::runtime_error(matches ? "more than one J-Link found; give a serial number" : "no J-Link found");
    }
    const int rc = jaylink_open(chosen, &d->handle);
    jaylink_unref_device(chosen);
    check(rc, "opening it (is another program using it, or are udev rules missing?)");
    d->name = "J-Link " + std::to_string(number);

    uint8_t caps[JAYLINK_DEV_EXT_CAPS_SIZE] = {};
    check(jaylink_get_caps(d->handle, caps), "reading its capabilities");
    if (jaylink_has_cap(caps, JAYLINK_DEV_CAP_GET_EXT_CAPS))
        check(jaylink_get_extended_caps(d->handle, caps), "reading its capabilities");
    uint32_t interfaces = 0;
    if (jaylink_has_cap(caps, JAYLINK_DEV_CAP_SELECT_TIF))
        check(jaylink_get_available_interfaces(d->handle, &interfaces), "reading its interfaces");
    if (!(interfaces & 1u << JAYLINK_TIF_SWD))
        throw std::runtime_error("this J-Link does not support SWD");
    check(jaylink_select_interface(d->handle, JAYLINK_TIF_SWD, nullptr), "selecting SWD");

    jaylink_hardware_status status;
    if (jaylink_get_hardware_status(d->handle, &status) == JAYLINK_OK && status.target_voltage < 1000)
        throw std::runtime_error("the J-Link sees no target voltage: check the cable and that the board has power");
}

JLink::~JLink() = default;

bool JLink::available() { return true; }
const std::string &JLink::name() const { return d->name; }

Bytes JLink::shift(const Bytes &drive, const Bytes &out, size_t bits)
{
    Bytes in(out.size());
    check(jaylink_swd_io(d->handle, drive.data(), out.data(), in.data(), uint16_t(bits)), "SWD transfer");
    return in;
}

void JLink::setSpeed(uint32_t hz)
{
    check(jaylink_set_speed(d->handle, uint16_t(std::clamp<uint32_t>(hz / 1000, 5, 50000))), "setting the clock");
}

void JLink::holdReset(bool on)
{
    check(on ? jaylink_clear_reset(d->handle) : jaylink_set_reset(d->handle), "moving the reset pin");
}

} // namespace probe

#else

namespace probe {

struct JLink::Impl { };
JLink::JLink(const std::string &) { throw std::runtime_error("this build has no J-Link support (libjaylink was missing)"); }
JLink::~JLink() = default;
bool JLink::available() { return false; }
const std::string &JLink::name() const { throw std::logic_error("no J-Link"); }
Bytes JLink::shift(const Bytes &, const Bytes &, size_t) { return {}; }
void JLink::setSpeed(uint32_t) { }
void JLink::holdReset(bool) { }

} // namespace probe

#endif
