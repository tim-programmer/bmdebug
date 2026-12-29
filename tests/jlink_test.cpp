// The J-Link code against imitation ones, with a small SWD target behind them. No hardware needed.
#include "probe/jlink.h"
#include "tests/fake_jlink.h"

#include <libusb.h>

#include <bit>
#include <cstdio>

using namespace probe;

static int failures = 0;
#define CHECK(what) \
    do { \
        const bool good = (what); \
        std::printf("%s  %s\n", good ? "ok  " : "FAIL", #what); \
        failures += !good; \
    } while (false)

// Answers every read with a value that depends on the register, and keeps what is written.
struct Target {
    std::vector<uint32_t> written;
    uint8_t ack = 1;
    int waits = 0; // how many times it answers WAIT first

    static uint32_t value(unsigned head) { return 0x9E3779B1u * (head + 1); }
    Bytes shift(const Bytes &drive, const Bytes &out, size_t bits)
    {
        const auto bit = [](const Bytes &b, size_t i) { return b[i / 8] >> (i % 8) & 1; };
        Bytes in = out;
        const auto put = [&](size_t at, uint64_t v, int n) {
            for (int i = 0; i < n; i++, at++)
                in[at / 8] = uint8_t((in[at / 8] & ~(1u << at % 8)) | unsigned(v >> i & 1) << (at % 8));
        };
        bool refusing = false;
        for (size_t i = 0; i + 54 <= bits;) {
            if (!bit(out, i) || !bit(drive, i) || bit(out, i + 6) || !bit(out, i + 7)) {
                i++;
                continue;
            }
            unsigned head = 0;
            for (unsigned k = 0; k < 4; k++)
                head |= unsigned(bit(out, i + 1 + k)) << k;
            const bool abort = head == 0;
            if (waits > 0 && !abort && !refusing) {
                waits--;
                refusing = true;
            }
            put(i + 9, refusing && !abort ? 2 : ack, 3);
            if (head & 2) {
                const uint32_t v = value(head);
                put(i + 12, v | uint64_t(std::popcount(v) & 1) << 32, 33);
            } else if (!refusing) {
                uint32_t v = 0;
                for (size_t k = 0; k < 32; k++)
                    v |= uint32_t(bit(out, i + 13 + k)) << k;
                written.push_back(v);
            }
            i += 46;
        }
        return in;
    }
};

static std::string failure(const std::function<void()> &f)
{
    try {
        f();
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}
static bool has(const std::string &text, const char *part) { return text.find(part) != std::string::npos; }

#ifdef _WIN32
constexpr const char *kNoAccess = "another program is using it";
#else
constexpr const char *kNoAccess = "check udev rules";
#endif

int main()
{
    // One with nothing special, and what goes over the wire
    for (const int packet : {64, 512})
        for (const bool split : {false, true})
            for (const bool empty : {false, true}) {
                std::printf("-- packets of %d, %s, %s\n", packet, split ? "status by itself" : "status with the data", empty ? "empty packets" : "no empty packets");
                Target target;
                FakeJLink fake;
                fake.packet = packet;
                fake.split = split;
                fake.emptyPackets = empty;
                fake.shift = [&](const Bytes &a, const Bytes &b, size_t n) { return target.shift(a, b, n); };
                bool low = false;
                fake.reset = [&](bool on) { low = on; };
                fakeJLinks = {&fake};
                {
                    JLink link;
                    CHECK(link.name() == "J-Link 12345678");
                    link.setClock(1'000'000);
                    link.setClock(100'000'000);
                    link.setClock(100);
                    CHECK((fake.speeds == std::vector<uint32_t>{1000, 12000, 5}));
                    link.holdReset(true);
                    CHECK(low);
                    link.holdReset(false);
                    CHECK(!low);
                    bool right = true;
                    size_t reads = 0;
                    for (int k = 0; k < 2 * 255; k++) { // many lengths of replies, of which some fill their packets
                        const int n = k / 2 + 1;
                        const uint8_t idle[] = {0x04, uint8_t(k % 2 ? 10 : 2), 100, 0, 0, 0};
                        link.command(idle);
                        Bytes request{0x05, 0, uint8_t(n)};
                        for (int i = 0; i < n; i++)
                            request.push_back(uint8_t(i % 3 == 0 ? 0xE : 0x2)); // DP reads
                        const Bytes r = link.command(request);
                        right = right && r.size() == size_t(3 + 4 * n) && r[1] == n && r[2] == 1;
                        for (int i = 0; right && i < n; i++, reads++) {
                            const uint32_t v = Target::value(i % 3 == 0 ? 0xE : 0x2);
                            for (int b = 0; b < 4; b++)
                                right = right && r[size_t(3 + 4 * i + b)] == uint8_t(v >> 8 * b);
                        }
                    }
                    CHECK(right && reads == 255 * 256);
                    CHECK(fake.largest > 8000 && fake.largest <= 16384);
                    CHECK(!empty || fake.empties > 0);
                    const uint8_t write[] = {0x05, 0, 1, 0x8, 0x78, 0x56, 0x34, 0x12};
                    target.written.clear();
                    CHECK(link.command(write)[2] == 1 && target.written == std::vector<uint32_t>{0x12345678});
                    target.waits = 3;
                    const uint8_t read[] = {0x05, 0, 2, 0x2, 0xE};
                    CHECK(link.command(read)[2] == 1 && target.waits == 0);
                }
                CHECK(fake.complaints.empty() && fake.opened == 0 && !fake.claimed);
                for (const auto &c : fake.complaints)
                    std::printf("      %s\n", c.c_str());
            }

    std::puts("-- choosing one");
    Target target;
    const auto shift = [&](const Bytes &a, const Bytes &b, size_t n) { return target.shift(a, b, n); };
    FakeJLink one, two;
    one.shift = two.shift = shift;
    two.serial = "000087654321";
    fakeJLinks = {&one, &two};
    CHECK(has(failure([] { JLink link; }), "more than one J-Link"));
    CHECK(JLink("87654321").name() == "J-Link 87654321" && JLink("000012345678").name() == "J-Link 12345678");
    CHECK(has(failure([] { JLink link("5678"); }), "no J-Link found"));
    CHECK(has(failure([] { JLink link("0"); }), "no J-Link found"));
    CHECK(has(failure([] { JLink link; }), "12345678") && has(failure([] { JLink link; }), "87654321"));
    two.port = 2;
    const auto ids = [] {
        std::string text;
        for (const auto &p : JLink::list())
            text += p.id + (p.problem.empty() ? " " : "! ");
        return text;
    };
    CHECK(ids() == "12345678 87654321 " && JLink::list()[1].port == "usb:9-4.2" && JLink::list()[1].name == "J-Link");
    CHECK(JLink("usb:9-4.2").name() == "J-Link 87654321");
    two.busy = true; // in use by another program, which only shows later
    CHECK(ids() == "12345678 87654321 ");
    two.busy = false;
    two.serial = one.serial; // as clones have
    CHECK(ids() == "usb:9-4.1 usb:9-4.2 ");
    CHECK(has(failure([] { JLink link("12345678"); }), "usb:9-4.1, usb:9-4.2"));
    {
        JLink link("usb:9-4.2");
        CHECK(two.claimed && !one.claimed);
    }
    one.serial = two.serial = "";
    CHECK(ids() == "usb:9-4.1 usb:9-4.2 ");
    one.serial = "000012345678";
    two.serial = "000087654321";
    two.denied = LIBUSB_ERROR_NOT_SUPPORTED; // SEGGER's driver on Windows
    CHECK(ids() == "12345678 usb:9-4.2! " && !JLink::list()[1].problem.empty());
    CHECK(JLink().name() == "J-Link 12345678");
    CHECK(has(failure([] { JLink link("usb:9-4.2"); }), "at usb:9-4.2 cannot be opened"));
    two.denied = 0;
    CHECK(one.opened == 0 && two.opened == 0 && !one.claimed && !two.claimed);
    fakeJLinks = {};
    CHECK(has(failure([] { JLink link("1"); }), "no J-Link found"));

    std::puts("-- ones that cannot be used");
    const auto opening = [&](const std::function<void(FakeJLink &)> &change) {
        FakeJLink f;
        f.shift = shift;
        change(f);
        fakeJLinks = {&f};
        const std::string text = failure([] { JLink link; });
        if (f.opened || f.claimed || !f.complaints.empty())
            return "not left as it was: " + text;
        return text;
    };
    CHECK(opening([](auto &) {}).empty());
    CHECK(opening([](auto &f) { f.caps &= ~(1u << 9); }).empty()); // does not tell its speeds
    CHECK(has(opening([](auto &f) { f.caps &= ~(1u << 17); }), "does not support SWD"));
    CHECK(has(opening([](auto &f) { f.interfaces = 1; }), "does not support SWD"));
    CHECK(has(opening([](auto &f) { f.millivolts = 12; }), "no target voltage"));
    CHECK(has(opening([](auto &f) { f.denied = LIBUSB_ERROR_ACCESS; }), kNoAccess));
    CHECK(has(opening([](auto &f) { f.busy = true; }), "is another debugger using it"));
    CHECK(has(opening([](auto &f) { f.otherInterface = true; }), "no J-Link found"));

    std::puts("-- trouble later on");
    FakeJLink f;
    f.shift = shift;
    f.packets = {Bytes(64, 0xAA), Bytes(10, 0xAA)}; // left by a program that was killed
    fakeJLinks = {&f};
    {
        JLink link;
        const uint8_t read[] = {0x05, 0, 1, 0x2};
        const auto right = [&] { const Bytes r = link.command(read); return r.size() == 7 && r[3] == uint8_t(Target::value(2)); };
        CHECK(right());
        f.status = 1;
        CHECK(has(failure([&] { link.command(read); }), "reports error 1"));
        f.status = 0;
        CHECK(right());
        f.mute = true;
        CHECK(has(failure([&] { link.command(read); }), "USB read from the J-Link"));
        f.mute = false;
        f.reply(Bytes(20, 0x55)); // the answer comes after all
        CHECK(f.complaints.empty());
        CHECK(right());
        target.ack = 4; // FAULT
        CHECK(link.command(read)[2] == 4);
        target.ack = 1;
        CHECK(right());
    }
    fakeJLinks = {};
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
