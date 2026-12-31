// Both cores of an RP2040, which share the wires to the probe, or of an RP2350. Loads poc/rp2040 into its RAM; flash is not touched.
// Usage: rp2040_test RP2040_OR_RP2350_ELF [PROBE_SERIAL [jlink]]
#include "probe/connection.h"
#include "probe/elf_symbols.h"
#include "probe/flash.h"
#include "probe/live_sampler.h"
#include "probe/log.h"
#include "probe/variables.h"

#include <chrono>
#include <cstdio>
#include <thread>

using namespace probe;
using State = RunControl::State;
using Reason = RunControl::Reason;

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

static void pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static bool counts(Memory &m, uint32_t address)
{
    const uint32_t before = m.read32(address);
    pause(20);
    return m.read32(address) != before;
}

static std::string problem(const Endpoint &e)
{
    try {
        connect(e);
    } catch (const std::exception &error) {
        return error.what();
    }
    return "";
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc < 2)
        return std::puts("usage: rp2040_test RP2040_ELF [PROBE_SERIAL [jlink]]"), 2;
    Endpoint first;
    first.serial = argc > 2 ? argv[2] : "";
    if (argc > 3)
        first.kind = Endpoint::Kind::JLink;
    Endpoint second = first;
    second.core = 1;
    try {
        const auto variables = readVariables(argv[1]);
        const uint32_t ticks = variables.at("g_ticks").address, beats = variables.at("g_beats").address, hold = variables.at("g_hold").address;
        uint32_t square = 0;
        bool m33 = false; // an RP2350
        for (const auto &f : readFunctions(argv[1]))
            if (f.name == "square")
                square = f.address & ~1u;
        {
            const auto c = connect(first);
            std::printf("      %s, %s\n", c->name().c_str(), c->details().c_str());
            CHECK(c->core().number() == 0);
            m33 = (c->memory().read32(0xE000ED00) >> 4 & 0xFFF) == 0xD21;
            ProgramProgress progress;
            programTarget(c->memory(), c->core(), {}, readImage(argv[1]), AfterProgram::Run, progress);
            pause(100);
            CHECK(c->core().state() == State::Running && counts(c->memory(), ticks) && counts(c->memory(), beats));
            c->core().detach();
        }
        {
            const auto c = connect(second);
            Memory &m = c->memory();
            RunControl &core = c->core();
            CHECK(core.number() == 1 && core.state() == State::Running && core.hasFpu() == m33);
            core.halt();
            CHECK(core.state() == State::Halted && core.reason() == Reason::Request);
            CHECK(!counts(m, beats) && counts(m, ticks)); // core 0 goes on
            CHECK(m.read32(0xD0000000) == 1); // which core reads this
            const uint32_t pc = core.readRegister(15);
            core.step();
            CHECK(core.readRegister(15) != pc && core.reason() == Reason::Step);
            core.resume();
            CHECK(counts(m, beats));
            std::string refused;
            try {
                core.setBreakpoint(square);
            } catch (const std::exception &e) {
                refused = e.what();
            }
            if (m33) {
                CHECK(refused.empty() && (pause(50), core.state() == State::Halted) && core.readRegister(15) == square && core.reason() == Reason::Breakpoint);
                core.clearBreakpoint(square);
                core.resume();
                CHECK(counts(m, beats));
            } else {
                CHECK(refused.find("only has breakpoints below 0x20000000") != std::string::npos);
            }
            std::string gone; // when core 1 is switched off its debug port is, too, and maybe before the write is answered
            try {
                m.write32(hold, 300);
                pause(100);
                core.state();
            } catch (const std::exception &e) {
                gone = e.what();
            }
            CHECK(m33 ? gone.empty() : gone.find("no answer from the target") != std::string::npos); // the other one's port stays
            pause(400);
            CHECK(core.recover());
            CHECK(core.state() == State::Running && counts(m, beats));
            core.detach();
        }
        {
            const auto c = connect(first);
            c->core().halt();
            CHECK(!counts(c->memory(), ticks) && counts(c->memory(), beats) && c->memory().read32(0xD0000000) == 0);
            c->core().reset(true); // which core 1 would survive
            CHECK(c->core().state() == State::Halted && c->core().reason() == Reason::Reset && !counts(c->memory(), beats));
            ProgramProgress progress;
            programTarget(c->memory(), c->core(), {}, readImage(argv[1]), AfterProgram::Run, progress);
            pause(100);
            CHECK(counts(c->memory(), ticks) && counts(c->memory(), beats));
            c->core().detach();
        }
        Endpoint third = first;
        third.core = 2;
        CHECK(problem(third).starts_with("there is no core 2"));
        for (const Endpoint &e : {first, second}) {
            LiveSampler s;
            const auto program = readProgram(argv[1]);
            s.setVariables({*program.find("g_ticks"), *program.find("g_beats")});
            LiveSampler::Config config;
            config.endpoint = e;
            s.start(config);
            pause(1000);
            CHECK(s.status().state == LiveSampler::State::Running && s.status().restarts == 0);
            s.poll();
            pause(1000);
            size_t rows = 0;
            double begin = 0, end = 0, a = 0, b = 0, x = 0, y = 0;
            for (const auto &batch : s.poll())
                for (size_t i = 0; i + 2 < batch.rows.size(); i += 3) {
                    if (!rows++)
                        begin = batch.rows[i], a = batch.rows[i + 1], b = batch.rows[i + 2];
                    end = batch.rows[i], x = batch.rows[i + 1], y = batch.rows[i + 2];
                }
            std::printf("      core %u: %zu samples/s, %.1f and %.1f per second\n", e.core, rows, (x - a) / (end - begin), (y - b) / (end - begin));
            CHECK(rows > 500 && (x - a) / (end - begin) > 980 && (x - a) / (end - begin) < 1020 && (y - b) / (end - begin) > 1960 && (y - b) / (end - begin) < 2040);
            if (e.core == 1) { // the same while it samples
                try {
                    s.call([&](Memory &m, RunControl &) { m.write32(hold, 300); });
                } catch (const std::exception &) { // as above
                }
                pause(2500);
                s.poll();
                pause(300);
                size_t after = 0;
                for (const auto &batch : s.poll())
                    after += batch.rows.size() / 3;
                std::printf("      after core 1 was off: state %d, %u restarts, %zu samples\n", int(s.status().state), unsigned(s.status().restarts), after);
                CHECK(s.status().state == LiveSampler::State::Running && s.status().restarts > 0 && after > 100);
            }
            s.stop();
        }
        {
            const auto c = connect(second); // a reset of the chip puts it back into the boot ROM
            c->core().reset(true);
            CHECK(c->core().state() == State::Halted && c->core().readRegister(15) < 0x8000);
            c->core().detach();
        }
    } catch (const std::exception &e) {
        std::printf("FAIL  %s\n", e.what());
        failures++;
    }
    for (const auto &l : takeLog())
        std::printf("log   %s\n", l.text.c_str());
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
