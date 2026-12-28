// Reads the PoC firmware's variables while the core runs and reports how well that works.
// Takes the same measurements as poc/host/livepoll.py, for comparison. It only attaches:
// livepoll.py loads and starts the program.
#include "probe/cmsis_dap.h"
#include "probe/elf_symbols.h"
#include "probe/mem_ap.h"
#include "probe/pause.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t CYCCNT = 0xE0001004, DWT_CTRL = 0xE0001000, DEMCR = 0xE000EDFC;

struct Options {
    std::string mode = "both", elf = "poc/firmware/build/poc.elf", probe, csv;
    double seconds = 4, rate = 0;
    uint32_t swdHz = 8'000'000;
    size_t depth = 0;
    bool merge = false;
};

struct Params {
    uint32_t tickHz, cyclesPerTick, sineTicks;
};

[[noreturn]] void usage(const char *error)
{
    std::fprintf(stderr, "%s%s"
                 "usage: sampler [--mode single|stream|both] [--rate HZ] [--seconds S] [--swd-hz HZ]\n"
                 "               [--merge] [--depth N] [--probe SERIAL] [--elf FILE] [--csv FILE]\n"
                 "  --rate   pace single mode (default: flat out)\n"
                 "  --merge  read neighbouring variables with one address write\n"
                 "  --depth  packets in flight when streaming (default: all the probe has)\n"
                 "  --csv    write the samples; needs --mode single or stream\n",
                 error ? error : "", error ? "\n" : "");
    std::exit(error ? 2 : 0);
}

Options parse(int argc, char **argv)
{
    Options o;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        const auto text = [&]() -> std::string {
            if (++i >= argc)
                usage((a + " needs a value").c_str());
            return argv[i];
        };
        const auto number = [&](double min, double max) {
            const std::string s = text();
            char *end;
            const double v = std::strtod(s.c_str(), &end);
            if (s.empty() || *end || !(v >= min && v <= max))
                usage(("bad value for " + a + ": " + s).c_str());
            return v;
        };
        if (a == "--mode") o.mode = text();
        else if (a == "--rate") o.rate = number(0.1, 1e6);
        else if (a == "--seconds") o.seconds = number(0.1, 60); // CYCCNT wraps every 89 s
        else if (a == "--swd-hz") o.swdHz = uint32_t(number(1e4, 1e8));
        else if (a == "--depth") o.depth = size_t(number(1, 255));
        else if (a == "--merge") o.merge = true;
        else if (a == "--probe") o.probe = text();
        else if (a == "--elf") o.elf = text();
        else if (a == "--csv") o.csv = text();
        else if (a == "--help" || a == "-h") usage(nullptr);
        else usage(("unknown option " + a).c_str());
    }
    if (o.mode != "single" && o.mode != "stream" && o.mode != "both") usage("bad --mode");
    if (o.rate > 0 && o.mode == "stream") usage("--rate only applies to single mode");
    if (!o.csv.empty() && o.mode == "both") usage("--csv needs --mode single or stream");
    return o;
}

struct Mark {
    Clock::time_point host;
    uint32_t cycles;
};

// Pairs a host time with a target cycle count, using the quickest of 50 reads.
Mark clockMark(probe::MemAp &mem)
{
    Mark best{};
    auto shortest = Clock::duration::max();
    for (int i = 0; i < 50; i++) {
        const auto t0 = Clock::now();
        const uint32_t cycles = mem.read32(CYCCNT);
        const auto took = Clock::now() - t0;
        if (took < shortest) {
            shortest = took;
            best = {t0 + took / 2, cycles};
        }
    }
    return best;
}

// Returns the number of sample slots whose whole period passed without a sample.
uint64_t sampleSingle(probe::CmsisDap &dap, const probe::MemAp::ReadPlan &plan, const Options &o,
                      std::vector<uint32_t> &raw)
{
    uint64_t slot = 0, skipped = 0;
    const auto start = Clock::now();
    for (;;) {
        const auto now = Clock::now();
        const double elapsed = std::chrono::duration<double>(now - start).count();
        if (elapsed >= o.seconds)
            return skipped;
        if (o.rate > 0) {
            const auto due = uint64_t(elapsed * o.rate);
            if (due > slot) {
                skipped += due - slot;
                slot = due;
            }
            const auto when = start + std::chrono::duration_cast<Clock::duration>(
                                          std::chrono::duration<double>(double(slot) / o.rate));
            probe::pauseFor(std::chrono::duration_cast<std::chrono::microseconds>(when - Clock::now()) - std::chrono::microseconds(150));
            while (Clock::now() < when) { }
            slot++;
        }
        probe::MemAp::decode(plan, dap.command(plan.request), raw);
    }
}

void sampleStream(probe::CmsisDap &dap, const probe::MemAp::ReadPlan &plan, const Options &o,
                  std::vector<uint32_t> &raw)
{
    const auto end = Clock::now() + std::chrono::duration<double>(o.seconds);
    dap.stream(plan.request, o.depth ? o.depth : dap.packetCount(), [&](std::span<const uint8_t> r) {
        probe::MemAp::decode(plan, r, raw);
        return Clock::now() < end;
    });
}

struct Layout {
    size_t words, counter, sine; // positions within a sample; word 0 is CYCCNT
};

void report(const std::vector<uint32_t> &raw, Layout at, const Params &p, Mark first, Mark last,
            const Options &o, bool paced, uint64_t skipped)
{
    const size_t n = raw.size() / at.words;
    if (n < 3)
        throw std::runtime_error("too few samples to analyse");
    const double hz = double(last.cycles - first.cycles) /
                      std::chrono::duration<double>(last.host - first.host).count();

    // Unsigned differences, so counter wrap-around is harmless.
    std::vector<double> gaps;
    gaps.reserve(n - 1);
    uint64_t cycles = 0, ticks = 0, unseen = 0;
    for (size_t i = 1; i < n; i++) {
        const uint32_t *a = &raw[(i - 1) * at.words], *b = a + at.words;
        const uint32_t dc = b[0] - a[0], dt = b[at.counter] - a[at.counter];
        if (dc == 0)
            throw std::runtime_error("the cycle counter is not running");
        gaps.push_back(dc / hz * 1e6);
        cycles += dc;
        ticks += dt;
        unseen += dt > 1 ? dt - 1 : 0;
    }

    // The two variables are read a few us apart, so the sine may belong to a nearby tick.
    size_t same = 0, adjacent = 0;
    for (size_t i = 0; i < n; i++) {
        const uint32_t *s = &raw[i * at.words];
        const float sine = std::bit_cast<float>(s[at.sine]);
        for (int lag : {0, 1, -1, 2, 3}) {
            const double phase = double((s[at.counter] + uint32_t(lag)) % p.sineTicks) / p.sineTicks;
            if (std::abs(std::sin(2 * std::numbers::pi * phase) - double(sine)) < 1e-5) {
                (lag == 0 ? same : adjacent)++;
                break;
            }
        }
    }

    std::vector<double> sorted = gaps;
    std::sort(sorted.begin(), sorted.end());
    const auto pct = [&](double q) { return sorted[size_t(q * double(sorted.size() - 1))]; };
    const double span = double(cycles) / hz, tickRate = double(ticks) / span;
    double variance = 0;
    const double mean = span * 1e6 / double(gaps.size());
    for (double g : gaps)
        variance += (g - mean) * (g - mean);

    std::printf("  samples            %zu in %.2f s\n", n, span);
    std::printf("  sample rate        %.0f Hz", double(n - 1) / span);
    paced ? std::printf(" (asked for %g)\n", o.rate) : std::printf("\n");
    std::printf("  interval           median %.1f us, 1-99%% %.1f-%.1f, min %.1f, max %.1f, std %.1f\n",
                pct(.5), pct(.01), pct(.99), sorted.front(), sorted.back(),
                std::sqrt(variance / double(gaps.size())));
    if (paced)
        std::printf("  missed slots       %llu\n", static_cast<unsigned long long>(skipped));
    std::printf("  counter unseen     %llu of %llu values (%.2f%%)\n", static_cast<unsigned long long>(unseen),
                static_cast<unsigned long long>(ticks), 100.0 * double(unseen) / double(std::max<uint64_t>(ticks, 1)));
    std::printf("  target clock       %.3f MHz; counter %.1f Hz by host clock (%u nominal)\n", hz / 1e6,
                tickRate, p.tickHz);
    std::printf("  counter vs cycles  %+.2f ticks over the run\n",
                double(ticks) - double(cycles) / p.cyclesPerTick);
    std::printf("  sine vs counter    %zu same tick, %zu adjacent tick, %zu unexplained\n", same, adjacent,
                n - same - adjacent);
    if (std::abs(tickRate / p.tickHz - 1) > 0.03)
        std::printf("  WARNING: counter rate is off by more than 3%%\n");

    if (!o.csv.empty()) {
        std::FILE *f = std::fopen(o.csv.c_str(), "w");
        if (!f)
            throw std::runtime_error("cannot write " + o.csv);
        std::fprintf(f, "target_time_s,g_counter,g_sine\n");
        double t = 0;
        for (size_t i = 0; i < n; i++) {
            t += i ? gaps[i - 1] / 1e6 : 0;
            const uint32_t *s = &raw[i * at.words];
            std::fprintf(f, "%.9f,%u,%.7g\n", t, s[at.counter], double(std::bit_cast<float>(s[at.sine])));
        }
        if (std::fclose(f) != 0)
            throw std::runtime_error("error writing " + o.csv);
    }
}

void run(const Options &o)
{
    const auto vars = probe::readVariables(o.elf);
    const auto address = [&](const char *name) {
        const auto it = vars.find(name);
        if (it == vars.end() || it->second.size != 4)
            throw std::runtime_error(o.elf + " has no 32-bit variable " + name);
        return it->second.address;
    };

    probe::CmsisDap dap(o.probe);
    probe::MemAp mem(dap, o.swdHz);
    std::printf("%s, %zu x %zu byte packets, SWD asked for %g MHz, DP %08x AP %08x\n", dap.name().c_str(),
                dap.packetCount(), dap.packetSize(), o.swdHz / 1e6, mem.dpIdr(), mem.apIdr());

    const uint32_t before = mem.read32(address("g_counter"));
    probe::pauseFor(std::chrono::milliseconds(20));
    if (mem.read32(address("g_counter")) == before)
        throw std::runtime_error("g_counter is not moving; start the program with poc/host/livepoll.py");
    mem.write32(DEMCR, mem.read32(DEMCR) | 1u << 24);
    mem.write32(DWT_CTRL, mem.read32(DWT_CTRL) | 1u);
    const Params params{mem.read32(address("g_tick_hz")), mem.read32(address("g_cycles_per_tick")),
                        mem.read32(address("g_sine_ticks"))};
    if (!params.tickHz || !params.cyclesPerTick || !params.sineTicks)
        throw std::runtime_error("the running program does not match " + o.elf);

    // Merging needs ascending addresses; otherwise keep the Python script's order.
    std::vector<uint32_t> addrs{CYCCNT, address("g_counter"), address("g_sine")};
    Layout at{3, 1, 2};
    if (o.merge && addrs[2] < addrs[1]) {
        std::swap(addrs[1], addrs[2]);
        at = {3, 2, 1};
    }

    for (const std::string mode : {"single", "stream"}) {
        if (o.mode != "both" && o.mode != mode)
            continue;
        const bool single = mode == "single";
        const auto plan = mem.plan(addrs, single ? 1 : 0, o.merge);
        std::vector<uint32_t> raw;
        raw.reserve(size_t(o.seconds * 50'000) * addrs.size());
        std::printf("\n%s (%zu per packet):\n", mode.c_str(), plan.samples);
        const Mark first = clockMark(mem);
        uint64_t skipped = 0;
        if (single)
            skipped = sampleSingle(dap, plan, o, raw);
        else
            sampleStream(dap, plan, o, raw);
        report(raw, at, params, first, clockMark(mem), o, single && o.rate > 0, skipped);
    }
}

} // namespace

int main(int argc, char **argv)
{
    try {
        run(parse(argc, argv));
    } catch (const std::exception &e) {
        std::fflush(stdout);
        std::fprintf(stderr, "sampler: %s\n", e.what());
        return 1;
    }
}
