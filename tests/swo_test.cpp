// SWO on the board, whose probe has to be able to receive it, without the window.
// Usage: swo_test ELF [jlink or HOST:PORT [CYCLES]], which has to run. Otherwise through a CMSIS-DAP probe.
// CYCLES: of the core per tick, 4800 if left out. BMDEBUG_PROBE: serial number of the probe.
#include "probe/elf_symbols.h"
#include "probe/live_sampler.h"
#include "probe/log.h"
#include "probe/variables.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

using namespace probe;
using S = LiveSampler::Status;

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

using Symbols = std::pair<uint32_t, uint32_t>;

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc < 2)
        return 2;
    const auto program = readProgram(argv[1]);
    const auto counter = program.find("g_counter");
    if (!counter)
        return 2;
    const auto range = [&](const char *name) {
        for (const auto &f : readFunctions(argv[1]))
            if (f.name == name)
                return Symbols{f.address, f.address + f.size};
        return Symbols{};
    };
    LiveSampler sampler;
    LiveSampler::Config config;
    if (const char *serial = std::getenv("BMDEBUG_PROBE"))
        config.endpoint.serial = serial;
    if (const std::string how = argc > 2 ? argv[2] : ""; how == "jlink") {
        config.endpoint.kind = Endpoint::Kind::JLink;
    } else if (const auto colon = how.find(':'); colon != std::string::npos) {
        config.endpoint.kind = Endpoint::Kind::GdbServer;
        config.endpoint.host = how.substr(0, colon);
        config.endpoint.port = uint16_t(std::atoi(how.c_str() + colon + 1));
    }
    std::vector<double> rows;
    LiveSampler::SwoData all;
    const auto run = [&](double seconds) {
        rows.clear();
        all = {};
        (void)sampler.poll();
        (void)sampler.pollSwo();
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            for (const auto &b : sampler.poll())
                rows.insert(rows.end(), b.rows.begin(), b.rows.end());
            auto d = sampler.pollSwo();
            all.texts.insert(all.texts.end(), d.texts.begin(), d.texts.end());
            all.counters.insert(all.counters.end(), d.counters.begin(), d.counters.end());
            all.events.insert(all.events.end(), d.events.begin(), d.events.end());
        }
        for (const auto &e : takeLog())
            std::printf("      %s\n", e.text.c_str());
    };
    const auto rate = [&](double seconds) { return double(rows.size()) / 2 / seconds; };
    const auto status = [&] {
        const auto s = sampler.status();
        std::printf("      %.0f samples/s, %llu bytes of SWO, %llu overflows, %llu losses, %zu counters, %zu events%s%s\n", rate(2), static_cast<unsigned long long>(s.swoBytes),
                    static_cast<unsigned long long>(s.swoOverflows), static_cast<unsigned long long>(s.swoLost), all.counters.size() / 2, all.events.size(), s.swoError.empty() ? "" : ": ", s.swoError.c_str());
        return s;
    };
    sampler.setVariables({*counter});
    sampler.start(config);
    run(1); // to connect
    run(2);
    CHECK(status().swo == S::Swo::Off);
    const double before = rate(2);

    std::puts("-- text, with its time");
    sampler.setSwo(SwoConfig{});
    run(0.5);
    run(2);
    auto s = status();
    CHECK(s.swo == S::Swo::Running && s.swoOverflows == 0 && s.swoLost == 0);
    CHECK(rate(2) > 0.7 * before);
    std::string text;
    double worst = 0;
    int lines = 0;
    for (const auto &t : all.texts) {
        text.append(t.bytes.begin(), t.bytes.end());
        const std::string whole(t.bytes.begin(), t.bytes.end());
        if (const auto at = whole.find("swo 0"); at != std::string::npos && whole.size() >= at + 14) {
            const double n = std::atof(whole.c_str() + at + 4);
            for (size_t i = 2; i + 1 < rows.size(); i += 2)
                if (rows[i + 1] >= n && rows[i - 1] < n) {
                    worst = std::max(worst, std::abs(t.time - rows[i]));
                    lines++;
                    break;
                }
        }
    }
    std::printf("      %d lines, at most %.3f ms from when the counter got there: %s\n", lines, 1000 * worst, text.substr(0, 32).c_str());
    CHECK(lines >= 3 && worst < 0.005);

    std::puts("-- the program counter as well");
    sampler.setSwo(SwoConfig{.profile = true});
    run(0.5);
    run(2);
    s = status();
    const double samples = double(all.counters.size()) / 2;
    std::printf("      %.0f expected\n", 2 * s.swoSamples);
    CHECK(s.swoSamples > 1000 && std::abs(samples / (2 * s.swoSamples) - 1) < 0.05);
    bool rising = true, known = true;
    for (size_t i = 0; i + 1 < all.counters.size(); i += 2) {
        rising = rising && (i == 0 || all.counters[i] >= all.counters[i - 2]);
        const auto pc = uint32_t(all.counters[i + 1]);
        if (pc >> 16 != 0x2002 && pc >> 16 != 0x2003) {
            std::printf("      0x%08x, number %zu at %.6f s\n", pc, i / 2, all.counters[i]);
            known = false;
        }
        if (i && all.counters[i] < all.counters[i - 2])
            std::printf("      number %zu is at %.6f s, after %.6f s\n", i / 2, all.counters[i], all.counters[i - 2]);
    }
    CHECK(rising && known);
    CHECK(s.swoLost == 0);

    // The share of the tick's interrupt, for later. Its code is everything but start(), which only waits.
    const Symbols symbols = range("start");
    double inside = 0;
    for (size_t i = 0; i + 1 < all.counters.size(); i += 2)
        inside += uint32_t(all.counters[i + 1]) < symbols.first || uint32_t(all.counters[i + 1]) >= symbols.second;
    inside /= samples;

    std::puts("-- interrupts");
    const double period = (argc > 3 ? std::atof(argv[3]) : 4800) / s.coreHz;
    for (const bool profile : {false, true}) { // at the same time, neither must disturb the other
        sampler.setSwo(SwoConfig{.baud = profile ? 4'000'000u : 2'000'000u, .text = false, .profile = profile, .interrupts = true});
        run(0.5);
        run(2);
        s = status();
        CHECK(s.swo == S::Swo::Running && s.swoOverflows == 0 && s.swoLost == 0);
        size_t ticks = 0;
        double wrong = 0, previous = -1, busy = 0, entered = -1, first = -1, last = 0;
        for (const auto &e : all.events)
            if (e.kind == TargetEvent::Kind::InterruptEnter) {
                entered = e.time;
                first = first < 0 ? e.time : first;
            } else if (e.kind == TargetEvent::Kind::InterruptExit && entered >= 0) {
                busy += e.time - entered;
                last = e.time;
            }
        std::printf("      the interrupt takes %.2f%% of the time, and by the samples %.2f%%\n", 100 * busy / (last - first), 100 * inside);
        CHECK(std::abs(busy / (last - first) - inside) < 0.015);
        for (const auto &e : all.events)
            if (e.kind == TargetEvent::Kind::InterruptEnter && e.id == 15) {
                if (previous >= 0)
                    wrong = std::max(wrong, std::abs(e.time - previous - period));
                previous = e.time;
                ticks++;
            }
        std::printf("      %zu ticks, and the time between two is off by at most %.2f us\n", ticks, 1e6 * wrong);
        CHECK(std::abs(double(ticks) * period / 2 - 1) < 0.05 && wrong < 50e-6); // in two seconds
    }

    std::puts("-- halting, and a reset in between");
    sampler.setSwo(SwoConfig{.profile = true});
    run(0.5);
    sampler.call([](Memory &, RunControl &c) { c.halt(); });
    run(0.5);
    run(0.3);
    CHECK(all.counters.empty());
    sampler.call([](Memory &, RunControl &c) { c.resume(); });
    run(0.3);
    run(2);
    s = status();
    CHECK(std::abs(double(all.counters.size()) / 2 / (2 * s.swoSamples) - 1) < 0.05 && s.swoLost < 3);
    double late = 0;
    if (!all.counters.empty() && !rows.empty())
        late = rows[rows.size() - 2] - all.counters[all.counters.size() - 2];
    std::printf("      the last one is %.1f ms before the last sample\n", 1000 * late);
    CHECK(std::abs(late) < 0.05);

    std::puts("-- without anything to sample, and off");
    sampler.setVariables({});
    run(1);
    CHECK(all.counters.size() > 1000);
    sampler.setSwo(std::nullopt);
    run(0.3);
    run(0.3);
    CHECK(sampler.status().swo == S::Swo::Off && all.counters.empty());
    sampler.call([](Memory &m, RunControl &) { CHECK((m.read32(0xE0000E80) & 1) == 0 && (m.read32(0xE0001000) & 0x11000) == 0); });
    std::puts("-- a speed that cannot be made");
    sampler.setSwo(SwoConfig{.baud = 7'000'000}); // a J-Link may take its own fastest instead
    run(0.3);
    CHECK(config.endpoint.kind == Endpoint::Kind::JLink || (sampler.status().swo == S::Swo::Failed && sampler.status().swoError.find("nearest") != std::string::npos));
    sampler.stop();
    std::printf("%d failure(s)\n", failures);
    return failures > 0;
}
