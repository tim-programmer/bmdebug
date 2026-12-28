#include "probe/cmsis_dap.h"

#include <algorithm>
#include <exception>
#include <libusb.h>
#include <stdexcept>

namespace probe {
namespace {

constexpr unsigned kTimeoutMs = 1000;

void check(int rc, const char *what)
{
    if (rc < 0)
        throw std::runtime_error(std::string(what) + ": " + libusb_strerror(rc));
}

std::string stringDescriptor(libusb_device_handle *h, uint8_t index)
{
    unsigned char text[256];
    int n = index ? libusb_get_string_descriptor_ascii(h, index, text, sizeof text) : 0;
    return n > 0 ? std::string(reinterpret_cast<char *>(text), static_cast<size_t>(n)) : "";
}

struct Interface {
    int number;
    uint8_t out, in;
};

// CMSIS-DAP v2: a vendor-class interface with "CMSIS-DAP" in its name, whose first two
// endpoints are bulk OUT and bulk IN. An optional third one carries SWO.
bool findInterface(libusb_device *dev, libusb_device_handle *h, Interface &found)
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
        const auto &out = alt.endpoint[0], &in = alt.endpoint[1];
        const auto bulk = [](const auto &e) {
            return (e.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK;
        };
        if (!bulk(out) || !bulk(in) || (out.bEndpointAddress & LIBUSB_ENDPOINT_IN) ||
            !(in.bEndpointAddress & LIBUSB_ENDPOINT_IN))
            continue;
        if (stringDescriptor(h, alt.iInterface).find("CMSIS-DAP") == std::string::npos)
            continue;
        found = {alt.bInterfaceNumber, out.bEndpointAddress, in.bEndpointAddress};
        ok = true;
    }
    libusb_free_config_descriptor(config);
    return ok;
}

} // namespace

struct CmsisDap::Impl {
    libusb_context *ctx = nullptr;
    libusb_device_handle *handle = nullptr;
    Interface itf{-1, 0, 0};
    std::string name, serial;
    size_t packetSize = 64, packetCount = 1;
    bool stale = false; // replies may be left that nobody waited for

    // Or each command would get the answer to an earlier one from then on.
    void dropStale()
    {
        Bytes reply(std::max<size_t>(packetSize, 512));
        int n;
        for (size_t i = 0; stale && i < 2 * packetCount + 2; i++)
            stale = libusb_bulk_transfer(handle, itf.in, reply.data(), static_cast<int>(reply.size()), &n, 20) == 0;
        stale = false;
    }

    ~Impl()
    {
        if (handle) {
            if (itf.number >= 0)
                libusb_release_interface(handle, itf.number);
            libusb_close(handle);
        }
        if (ctx)
            libusb_exit(ctx);
    }

    void open(const std::string &wanted);
};

void CmsisDap::Impl::open(const std::string &wanted)
{
    check(libusb_init(&ctx), "libusb_init");
    libusb_device **list;
    const ssize_t count = libusb_get_device_list(ctx, &list);
    check(static_cast<int>(count), "listing USB devices");

    int matches = 0;
    bool denied = false;
    for (ssize_t i = 0; i < count; i++) {
        libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) < 0 ||
            desc.bDeviceClass == LIBUSB_CLASS_HUB)
            continue;
        libusb_device_handle *h;
        const int rc = libusb_open(list[i], &h);
        if (rc < 0) {
            denied |= rc == LIBUSB_ERROR_ACCESS;
            continue;
        }
        Interface candidate;
        const std::string sn = stringDescriptor(h, desc.iSerialNumber);
        if (sn.find(wanted) != std::string::npos && findInterface(list[i], h, candidate) &&
            ++matches == 1) {
            handle = h;
            itf = candidate;
            serial = sn;
            name = stringDescriptor(h, desc.iProduct);
        } else {
            libusb_close(h);
        }
    }
    libusb_free_device_list(list, 1);

    const int number = itf.number;
    itf.number = -1; // not claimed yet
    if (matches == 0)
        throw std::runtime_error(std::string("no CMSIS-DAP v2 probe found") +
                                 (denied ? " (some USB devices could not be opened: check udev rules)" : ""));
    if (matches > 1)
        throw std::runtime_error("more than one CMSIS-DAP probe matches; give a serial number");
    check(libusb_claim_interface(handle, number), "claiming the probe (is another debugger using it?)");
    itf.number = number;
}

CmsisDap::CmsisDap(const std::string &serial) : d(std::make_unique<Impl>())
{
    d->open(serial);

    // Drop replies left over from a program that was killed mid-command.
    Bytes junk(4096);
    int got;
    while (libusb_bulk_transfer(d->handle, d->itf.in, junk.data(), static_cast<int>(junk.size()),
                                &got, 20) == 0) { }

    const uint8_t sizeQuery[] = {0x00, 0xFF}, countQuery[] = {0x00, 0xFE};
    const Bytes size = command(sizeQuery), count = command(countQuery);
    if (size.size() < 4 || size[1] != 2 || count.size() < 3 || count[1] != 1)
        throw std::runtime_error("probe did not report its packet size and count");
    d->packetSize = static_cast<size_t>(size[2] | size[3] << 8);
    d->packetCount = std::max<size_t>(count[2], 1);
}

CmsisDap::~CmsisDap() = default;

const std::string &CmsisDap::name() const { return d->name; }
const std::string &CmsisDap::serial() const { return d->serial; }
size_t CmsisDap::packetSize() const { return d->packetSize; }
size_t CmsisDap::packetCount() const { return d->packetCount; }

void CmsisDap::send(std::span<const uint8_t> request)
{
    if (request.empty() || request.size() > d->packetSize)
        throw std::logic_error("CMSIS-DAP request does not fit in a packet");
    if (d->stale)
        d->dropStale();
    int n;
    check(libusb_bulk_transfer(d->handle, d->itf.out, const_cast<uint8_t *>(request.data()),
                               static_cast<int>(request.size()), &n, kTimeoutMs), "USB write");
}

Bytes CmsisDap::receive(uint8_t id)
{
    int n;
    Bytes reply(std::max<size_t>(d->packetSize, 512));
    d->stale = true; // unless this goes well
    check(libusb_bulk_transfer(d->handle, d->itf.in, reply.data(), static_cast<int>(reply.size()),
                               &n, kTimeoutMs), "USB read");
    reply.resize(static_cast<size_t>(n));
    if (reply.size() < 2 || reply[0] != id)
        throw std::runtime_error("unexpected reply to CMSIS-DAP command " + std::to_string(id));
    d->stale = false;
    return reply;
}

Bytes CmsisDap::command(std::span<const uint8_t> request)
{
    send(request);
    return receive(request[0]);
}

void CmsisDap::holdReset(bool on)
{
    const uint8_t pins[] = {0x10, uint8_t(on ? 0 : 0x80), 0x80, 0, 0, 0, 0}; // only nRESET
    command(pins);
}

std::vector<Bytes> CmsisDap::commands(std::span<const Bytes> requests)
{
    std::vector<Bytes> replies;
    replies.reserve(requests.size());
    for (size_t sent = 0; replies.size() < requests.size();) {
        if (sent < requests.size() && sent - replies.size() < d->packetCount)
            send(requests[sent++]);
        else
            replies.push_back(receive(requests[replies.size()][0]));
    }
    return replies;
}

namespace {

struct Stream {
    const std::function<bool(std::span<const uint8_t>)> &onResponse;
    const std::function<bool(Bytes &)> &replace;
    Bytes &usual;
    size_t packetSize;
    std::vector<Bytes> others; // one per slot, as it has to last until it is sent
    std::vector<libusb_transfer *> in, out;
    int active = 0;
    bool stopping = false, cancelled = false;
    std::exception_ptr error;

    ~Stream()
    {
        for (auto *list : {&in, &out})
            for (auto *t : *list)
                libusb_free_transfer(t);
    }

    void submit(libusb_transfer *t)
    {
        check(libusb_submit_transfer(t), "submitting USB transfer");
        active++;
    }

    // The reply slot goes first so the probe never waits for somewhere to put an answer.
    void submitPair(size_t slot)
    {
        if (replace) {
            const bool other = replace(others[slot]);
            Bytes &request = other ? others[slot] : usual;
            if (request.empty() || request.size() > packetSize)
                throw std::logic_error("CMSIS-DAP request does not fit in a packet");
            out[slot]->buffer = request.data();
            out[slot]->length = static_cast<int>(request.size());
        }
        submit(in[slot]);
        submit(out[slot]);
    }

    void fail(std::exception_ptr e)
    {
        if (!error)
            error = e;
        stopping = true;
        if (!cancelled) {
            cancelled = true;
            for (auto *list : {&in, &out})
                for (auto *t : *list)
                    libusb_cancel_transfer(t); // harmless if it is not in flight
        }
    }

    // Exceptions must not escape into libusb, so both callbacks end in fail().
    void done(libusb_transfer *t)
    {
        active--;
        if (cancelled)
            return;
        try {
            if (t->status != LIBUSB_TRANSFER_COMPLETED)
                throw std::runtime_error(std::string("USB transfer failed: ") +
                                         libusb_error_name(t->status == LIBUSB_TRANSFER_TIMED_OUT
                                                               ? LIBUSB_ERROR_TIMEOUT : LIBUSB_ERROR_IO));
            if (!(t->endpoint & LIBUSB_ENDPOINT_IN))
                return;
            if (!error) {
                // An error of the target's is no reason to cancel: the probe answers what it
                // has been sent, and those replies have to be taken in.
                try {
                    if (!onResponse({t->buffer, static_cast<size_t>(t->actual_length)}))
                        stopping = true;
                } catch (...) {
                    error = std::current_exception();
                    stopping = true;
                }
            }
            if (!stopping)
                submitPair(static_cast<size_t>(std::find(in.begin(), in.end(), t) - in.begin()));
        } catch (...) {
            fail(std::current_exception());
        }
    }

    static void LIBUSB_CALL callback(libusb_transfer *t) { static_cast<Stream *>(t->user_data)->done(t); }
};

} // namespace

void CmsisDap::stream(std::span<const uint8_t> request, size_t depth,
                      const std::function<bool(std::span<const uint8_t>)> &onResponse,
                      const std::function<bool(Bytes &)> &replace)
{
    if (request.empty() || request.size() > d->packetSize)
        throw std::logic_error("CMSIS-DAP request does not fit in a packet");
    depth = std::clamp<size_t>(depth, 1, d->packetCount);

    Bytes tx(request.begin(), request.end());
    const size_t rxSize = std::max<size_t>(d->packetSize, 512);
    std::vector<Bytes> rx(depth, Bytes(rxSize));
    Stream s{onResponse, replace, tx, d->packetSize, std::vector<Bytes>(depth), {}, {}, 0, false, false, nullptr};
    for (size_t i = 0; i < depth; i++) {
        for (auto *list : {&s.in, &s.out}) {
            libusb_transfer *t = libusb_alloc_transfer(0);
            if (!t)
                throw std::bad_alloc();
            list->push_back(t);
        }
        libusb_fill_bulk_transfer(s.in[i], d->handle, d->itf.in, rx[i].data(), static_cast<int>(rxSize),
                                  Stream::callback, &s, kTimeoutMs);
        libusb_fill_bulk_transfer(s.out[i], d->handle, d->itf.out, tx.data(), static_cast<int>(tx.size()),
                                  Stream::callback, &s, kTimeoutMs);
    }
    if (d->stale)
        d->dropStale();
    // An OUT transfer always completes before the reply it causes, so a pair is free to
    // reuse once its reply has arrived.
    try {
        for (size_t i = 0; i < depth; i++)
            s.submitPair(i);
    } catch (...) {
        s.fail(std::current_exception());
    }
    while (s.active > 0) {
        const int rc = libusb_handle_events(d->ctx);
        if (rc < 0 && rc != LIBUSB_ERROR_INTERRUPTED)
            s.fail(std::make_exception_ptr(std::runtime_error(libusb_strerror(rc))));
    }
    d->stale = s.cancelled;
    if (s.error)
        std::rethrow_exception(s.error);
}

} // namespace probe
