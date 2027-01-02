#include "probe/esp_jtag.h"
#include "probe/debug_port.h"
#include "probe/log.h"
#include "probe/pause.h"
#include "probe/usb_probe.h"

#include <algorithm>
#include <deque>
#include <optional>

namespace probe {
namespace {

using namespace swd;
constexpr unsigned kTimeoutMs = 1000;
constexpr uint32_t kIdcode = 0x01, kDtmcs = 0x10, kDmi = 0x11; // instructions
constexpr int kInstructionBits = 5, kResultBits = 34;
constexpr uint32_t kDmiReset = 1u << 16;
constexpr uint32_t kDmStatus = 0x11;
constexpr uint64_t kNothing = 0, kReading = 1, kWriting = 2;
constexpr uint8_t kOk = 1, kFault = 4;

const UsbProbe::Wanted kWanted{
    "Espressif USB JTAG", [](const auto &device) { return device.idVendor == 0x303A && device.idProduct == 0x1001; },
    [](const std::string &its, const std::string &serial) { return its == serial; },
    [](const libusb_interface_descriptor &i, const std::string &) { return i.bInterfaceSubClass == 0xFF && i.bInterfaceProtocol == 1; }};

// Clocks for the chain, in the converter's commands of four bits. Each can be followed by how often to repeat it.
class Clocks {
public:
    void clock(bool tms, bool tdi, bool capture = false)
    {
        const int what = capture << 2 | tms << 1 | tdi;
        if (what != m_what)
            finishRun();
        m_what = what;
        m_times++;
        captured += capture;
    }
    void toIdle()
    {
        for (int i = 0; i < 6; i++)
            clock(true, false);
        clock(false, false);
    }
    void instruction(uint32_t value)
    {
        clock(true, false);
        clock(true, false);
        clock(false, false);
        clock(false, false);
        shift(value, kInstructionBits, 0);
    }
    // Returns what was there before, for as many bits as asked for.
    void data(uint64_t value, int bits, int capture, int idle = 0)
    {
        clock(true, false);
        clock(false, false);
        clock(false, false);
        shift(value, bits, capture);
        for (int i = 0; i < idle; i++)
            clock(false, false);
    }
    Bytes take()
    {
        finishRun();
        // What fills a packet is sent without asking. Asked with nothing there, it can send an empty packet, which would be taken for
        // the next answer.
        const bool ask = captured % 512;
        if (m_half != ask)
            add(kIgnored);
        if (ask)
            add(kFlush);
        return std::move(m_bytes);
    }
    size_t captured = 0;

private:
    static constexpr int kFlush = 0xA, kIgnored = 0xB;
    void shift(uint64_t value, int bits, int capture)
    {
        for (int i = 0; i < bits; i++)
            clock(i == bits - 1, value >> i & 1, i < capture);
        clock(true, false);
        clock(false, false);
    }
    void add(int nibble)
    {
        if (m_half)
            m_bytes.back() |= uint8_t(nibble);
        else
            m_bytes.push_back(uint8_t(nibble << 4));
        m_half = !m_half;
    }
    void finishRun()
    {
        if (!m_times)
            return;
        add(m_what);
        for (size_t more = m_times - 1; more; more >>= 2)
            add(0xC | int(more & 3));
        m_times = 0;
    }

    Bytes m_bytes;
    bool m_half = false;
    int m_what = -1;
    size_t m_times = 0;
};

uint64_t bitsAt(const Bytes &b, size_t at, int count)
{
    uint64_t v = 0;
    for (int i = 0; i < count; i++, at++)
        v |= uint64_t(b[at / 8] >> (at % 8) & 1) << i;
    return v;
}

} // namespace

struct EspJtag::Impl {
    // On its way through USB.
    struct Job {
        Bytes out, in;
        size_t expected = 0; // bytes
        libusb_transfer *to = libusb_alloc_transfer(0), *from = libusb_alloc_transfer(0);
        int active = 0;
        std::string problem;
        std::vector<std::optional<uint32_t>> words; // that the answer has. Those without a value come from the chain
        uint8_t transfers = 0;

        Job() = default;
        ~Job()
        {
            libusb_free_transfer(to);
            libusb_free_transfer(from);
        }
        Job(const Job &) = delete;
        Job &operator=(const Job &) = delete;
    };

    UsbProbe usb;
    uint32_t idcode = 0, dtmcs = 0;
    int addressBits = 7;
    int needed = 8, asked = 0; // clocks between two accesses
    uint32_t select = 0, address = 0;
    std::deque<std::unique_ptr<Job>> jobs;

    ~Impl()
    {
        if (usb.handle)
            cancel();
    }

    static void LIBUSB_CALL done(libusb_transfer *t)
    {
        Job &job = *static_cast<Job *>(t->user_data);
        job.active--;
        if (t->status != LIBUSB_TRANSFER_COMPLETED && job.problem.empty())
            job.problem = t->status == LIBUSB_TRANSFER_TIMED_OUT ? "the chip's USB JTAG does not answer" : t->status == LIBUSB_TRANSFER_NO_DEVICE ? "the chip has left the USB" : "a USB transfer failed";
    }
    void submit(std::unique_ptr<Job> job)
    {
        Job &j = *job;
        jobs.push_back(std::move(job));
        if (j.expected) { // first, as the converter stops listening while nobody takes its answers
            j.in.resize((j.expected + 63) / 64 * 64);
            libusb_fill_bulk_transfer(j.from, usb.handle, usb.in, j.in.data(), int(j.in.size()), done, &j, kTimeoutMs);
            checkUsb(libusb_submit_transfer(j.from), "submitting a USB transfer");
            j.active++;
        }
        libusb_fill_bulk_transfer(j.to, usb.handle, usb.out, j.out.data(), int(j.out.size()), done, &j, kTimeoutMs);
        checkUsb(libusb_submit_transfer(j.to), "submitting a USB transfer");
        j.active++;
    }
    void handle() { libusb_handle_events(usb.ctx); }
    void cancel()
    {
        for (const auto &j : jobs)
            if (j->active) {
                libusb_cancel_transfer(j->to);
                libusb_cancel_transfer(j->from);
            }
        while (std::any_of(jobs.begin(), jobs.end(), [](const auto &j) { return j->active > 0; }))
            handle();
        jobs.clear();
    }
    std::unique_ptr<Job> finish()
    {
        while (jobs.front()->active)
            handle();
        auto job = std::move(jobs.front());
        jobs.pop_front();
        if (job->problem.empty() && size_t(job->expected ? job->from->actual_length : 0) < job->expected)
            job->problem = "the chip's USB JTAG sent too little: " + std::to_string(job->from->actual_length) + " of " + std::to_string(job->expected) + " bytes";
        if (!job->problem.empty()) {
            const std::string problem = job->problem;
            cancel();
            throw std::runtime_error(problem);
        }
        return job;
    }
    std::unique_ptr<Job> jobOf(Clocks &c)
    {
        auto job = std::make_unique<Job>();
        job->expected = (c.captured + 7) / 8;
        job->out = c.take();
        return job;
    }
    Bytes run(Clocks &c)
    {
        submit(jobOf(c));
        return finish()->in;
    }

    void scan(Clocks &c, uint32_t where, uint32_t value, uint64_t what, int capture) const
    {
        c.data(uint64_t(where) << kResultBits | uint64_t(value) << 2 | what, addressBits + kResultBits, capture, std::max(needed, asked));
    }
    void clearBusy()
    {
        Clocks c;
        c.instruction(kDtmcs);
        c.data(kDmiReset, 32, 0);
        c.instruction(kDmi);
        run(c);
    }
    void connect()
    {
        cancel();
        try {
            open();
        } catch (const std::exception &e) { // it can stop listening for good, and the manual names this as the way out
            logProblem(std::string("Resetting the USB of the chip: ") + e.what());
            cancel();
            checkUsb(libusb_reset_device(usb.handle), "resetting the USB of the chip");
            pauseFor(std::chrono::milliseconds(300));
            libusb_clear_halt(usb.handle, usb.out);
            libusb_clear_halt(usb.handle, usb.in);
            open();
        }
    }
    void open()
    {
        Bytes old(64);
        for (int got = 0, i = 0; i < 8; i++) // left from a program that did not end well
            if (libusb_bulk_transfer(usb.handle, usb.in, old.data(), int(old.size()), &got, 5) < 0)
                break;
        Clocks c;
        c.toIdle();
        c.instruction(kIdcode);
        c.data(0, 32, 32);
        c.instruction(kDtmcs);
        c.data(0, 32, 32);
        const Bytes r = run(c);
        idcode = uint32_t(bitsAt(r, 0, 32));
        dtmcs = uint32_t(bitsAt(r, 32, 32));
        if ((dtmcs & 0xF) != 1)
            throw std::runtime_error("there is no RISC-V debug module behind this JTAG (ID " + hex(idcode) + ", status " + hex(dtmcs) + ")");
        addressBits = int(dtmcs >> 4 & 0x3F);
        // The chip asks for fewer clocks than it needs, and that depends on both clocks.
        for (needed = 2; needed < 200; needed += needed / 2) {
            clearBusy();
            Clocks many;
            for (int i = 0; i < 200; i++)
                scan(many, kDmStatus, 0, kReading, 0);
            scan(many, 0, 0, kNothing, 2);
            if (bitsAt(run(many), 0, 2) == 0)
                break;
        }
        needed += needed / 2 + 1;
        clearBusy();
    }

    std::unique_ptr<Job> encode(std::span<const uint8_t> request)
    {
        Clocks c;
        std::vector<std::optional<uint32_t>> words;
        bool pending = false; // the next scan brings what the last one read
        const auto access = [&](uint32_t value, uint64_t what) {
            scan(c, address / 4, value, what, pending ? kResultBits : 0);
            pending = what == kReading;
        };
        size_t at = 3;
        for (int i = 0; i < request[2]; i++) {
            const uint8_t what = request[at++];
            const bool reading = what & kRead;
            const uint8_t reg = what & 0xD;
            uint32_t value = 0;
            if (!reading) {
                value = get32(&request[at]);
                at += 4;
            }
            if (reg == AP_DRW && (select & 0xF0) != 0xF0) {
                access(value, reading ? kReading : kWriting);
                if (reading)
                    words.push_back(std::nullopt);
            } else if (reading) {
                words.push_back(reg == AP_IDR ? dtmcs : reg == DP_CTRL_STAT ? 0xF0000000 : reg == DP_DPIDR ? idcode : reg == AP_TAR ? address : 0);
            } else if (reg == AP_TAR) {
                address = value;
            } else if (reg == DP_SELECT) {
                select = value;
            } else if (reg == DP_ABORT) {
                clearBusy();
            }
        }
        scan(c, 0, 0, kNothing, kResultBits); // also tells whether all went well
        auto job = jobOf(c);
        job->words = std::move(words);
        job->transfers = request[2];
        return job;
    }
    Bytes decode(const Job &job)
    {
        Bytes reply{kTransfer, job.transfers, kOk};
        size_t at = 0;
        for (const auto &w : job.words) {
            put32(reply, w ? *w : uint32_t(bitsAt(job.in, at + 2, 32)));
            at += w ? 0 : kResultBits;
        }
        // An error stays until it is cleared, so the last result tells of all of them. If the last access was a read, that is its own.
        const size_t reads = size_t(std::count(job.words.begin(), job.words.end(), std::nullopt));
        const size_t last = job.expected * 8 >= (reads + 1) * kResultBits ? reads : reads - 1;
        if (const auto status = bitsAt(job.in, last * kResultBits, 2)) {
            if (status == 3)
                needed = std::min(needed * 2, 250);
            return {kTransfer, 0, kFault};
        }
        return reply;
    }
};

EspJtag::EspJtag(const std::string &serial) : d(std::make_unique<Impl>()) { d->usb.open(kWanted, serial); }
EspJtag::~EspJtag() = default;
std::vector<ProbeInfo> EspJtag::list() { return UsbProbe::list(kWanted); }
const std::string &EspJtag::name() const { return d->usb.name; }

// The command among those for the chain would do that too, but then the converter stopped listening.
void EspJtag::holdReset(bool on)
{
    d->cancel();
    checkUsb(libusb_control_transfer(d->usb.handle, 0x40, 1, on ? 1 << 4 : 0, 2, nullptr, 0, kTimeoutMs), "resetting the chip");
}

Bytes EspJtag::command(std::span<const uint8_t> request)
{
    Bytes reply{request[0], 0};
    switch (request[0]) {
    case 0x02: // connect
        d->connect();
        reply[1] = 1;
        break;
    case 0x04: d->asked = request[1]; break; // idle clocks
    case 0x11: { // speed
        const uint32_t divider = std::clamp<uint32_t>((48'000'000 + get32(&request[1]) - 1) / std::max<uint32_t>(get32(&request[1]), 1), 2, 255);
        checkUsb(libusb_control_transfer(d->usb.handle, 0x40, 0, uint16_t(divider), 2, nullptr, 0, kTimeoutMs), "setting the JTAG clock");
        break;
    }
    case kTransfer:
        d->submit(d->encode(request));
        return d->decode(*d->finish());
    default: break;
    }
    return reply;
}

std::vector<Bytes> EspJtag::commands(std::span<const Bytes> requests)
{
    std::vector<Bytes> replies;
    const bool plain = std::all_of(requests.begin(), requests.end(), [](const Bytes &r) { return r[0] == kTransfer; });
    for (size_t sent = 0; replies.size() < requests.size();) {
        if (!plain)
            replies.push_back(command(requests[replies.size()]));
        else if (sent < requests.size() && d->jobs.size() < packetCount())
            d->submit(d->encode(requests[sent++]));
        else
            replies.push_back(d->decode(*d->finish()));
    }
    return replies;
}

void EspJtag::stream(std::span<const uint8_t> request, size_t depth, const std::function<bool(std::span<const uint8_t>)> &onResponse,
                     const std::function<bool(Bytes &)> &replace)
{
    Bytes other;
    const auto send = [&] { d->submit(d->encode(replace && replace(other) ? std::span<const uint8_t>(other) : request)); };
    try {
        for (size_t i = 0; i < std::clamp<size_t>(depth, 1, packetCount()); i++)
            send();
        for (bool more = true; !d->jobs.empty();) {
            const Bytes reply = d->decode(*d->finish());
            more = onResponse(reply) && more;
            if (more)
                send();
        }
    } catch (...) {
        d->cancel();
        throw;
    }
}

} // namespace probe
