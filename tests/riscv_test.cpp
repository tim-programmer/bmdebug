// The RISC-V cores of an RP2350, or with "esp" an ESP32-C6 on its own USB. Loads poc/riscv, built for that chip, into its RAM; flash is not
// touched. At the end, the program in flash is started again.
// Usage: riscv_test ELF [PROBE_SERIAL [jlink|esp]]
#include "probe/cmsis_dap.h"
#include "probe/connection.h"
#include "probe/elf_symbols.h"
#include "probe/faults.h"
#include "probe/flash.h"
#include "probe/jlink.h"
#include "probe/live_sampler.h"
#include "probe/log.h"
#include "probe/riscv_memory.h"
#include "probe/variables.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <thread>

using namespace probe;
using State = RunControl::State;
using Reason = RunControl::Reason;

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

static void pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

template <typename F> static std::string problem(F f)
{
    try {
        f();
    } catch (const std::exception &e) {
        return e.what();
    }
    return "";
}

static void restart(const Endpoint &e, uint32_t riscv, uint32_t stop)
{
    if (e.kind == Endpoint::Kind::EspJtag) { // it has one kind
        const auto c = connect(e);
        c->core().reset(stop);
        stop ? c->core().leaveHalted() : c->core().detach();
        return;
    }
    std::unique_ptr<DapLink> link;
    if (e.kind == Endpoint::Kind::JLink)
        link = std::make_unique<JLink>(e.serial);
    else
        link = std::make_unique<CmsisDap>(e.serial);
    RiscvMemory::restartAs(*link, e.swdHz, riscv, stop);
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc < 2)
        return std::puts("usage: riscv_test ELF [PROBE_SERIAL [jlink]]"), 2;
    Endpoint e;
    e.serial = argc > 2 ? argv[2] : "";
    if (argc > 3)
        e.kind = std::string(argv[3]) == "esp" ? Endpoint::Kind::EspJtag : Endpoint::Kind::JLink;
    const bool esp = e.kind == Endpoint::Kind::EspJtag;
    const uint32_t ram = esp ? 0x40800000 : 0x20000000, ramEnd = esp ? 0x40880000 : 0x20082000, rom = esp ? 0x40000000 : 0;
    try {
        const auto variables = readVariables(argv[1]);
        const auto at = [&](const char *name) { return variables.at(name).address; };
        uint32_t tick = 0, descend = 0;
        for (const auto &f : readFunctions(argv[1])) {
            if (f.name == "tick")
                tick = f.address;
            if (f.name == "descend")
                descend = f.address;
        }
        const uint32_t counter = at("g_counter"), live = at("g_live"), far = at("g_far"), ask = at("g_ask"), answered = at("g_answered"), trapped = at("g_trapped");

        restart(e, 3, 3);
        {
            const auto c = connect(e);
            Memory &m = c->memory();
            RunControl &core = c->core();
            std::printf("      %s, %s\n", c->name().c_str(), c->details().c_str());
            CHECK(core.riscv() && core.number() == 0 && core.state() == State::Halted);
            const auto counts = [&] {
                const uint32_t before = m.read32(counter);
                pause(20);
                return m.read32(counter) != before;
            };

            // Memory, in every size and shape.
            const uint32_t kFree = ram + 0x20000;
            Bytes data(3001);
            for (size_t i = 0; i < data.size(); i++)
                data[i] = uint8_t(i * 7 + i / 256);
            m.writeBytes(kFree + 1, data);
            CHECK(m.readBytes(kFree + 1, uint32_t(data.size())) == data);
            CHECK(m.readBytes(kFree + 2, 7) == Bytes(data.begin() + 1, data.begin() + 8));
            CHECK(m.readUnit(kFree + 1, 1) == data[0] && m.readUnit(kFree + 2, 2) == uint32_t(data[1] | data[2] << 8));
            CHECK(m.readBytes(ramEnd - 16, 16).size() == 16); // the end of the RAM
            const std::string nothing = problem([&] { m.read32(0x30000000); });
            std::printf("      reading where nothing is: \"%s\"\n", nothing.c_str());
            CHECK(esp || nothing.find("reading memory at 0x30000000 failed") == 0);
            m.clearErrors();
            CHECK(esp || problem([&] { m.writeBytes(0x30000000, data); }).find("failed") != std::string::npos);
            m.clearErrors();
            CHECK(m.readUnit(kFree + 1, 1) == data[0]);

            ProgramProgress progress;
            programTarget(m, core, {}, readImage(argv[1]), AfterProgram::StopAtMain, progress);
            CHECK(core.state() == State::Halted && core.reason() == Reason::Breakpoint);
            core.resume();
            pause(50);
            CHECK(core.state() == State::Running && counts());
            auto flash = readImage(argv[1]);
            flash.segments.push_back({0x10000000, Bytes(16)});
            FlashAlgorithm routines; // for Arm cores, so they must not be used
            routines.start = 0x10000000;
            routines.size = 0x10000;
            routines.sectors = {{0, 0x1000}};
            CHECK(problem([&] { programTarget(m, core, {&routines, 1}, flash, AfterProgram::Run, progress); }).find("no flash that could be programmed") != std::string::npos && counts());

            // Halting, registers and steps.
            core.halt();
            CHECK(core.state() == State::Halted && core.reason() == Reason::Request && !counts());
            std::vector<uint8_t> all(41);
            std::iota(all.begin(), all.end(), uint8_t(0));
            const auto before = core.readRegisters(all);
            CHECK(before[0] == 0 && before[2] > ram && before[2] < ram + 0x10000 && before[32] == core.pc() && before[32] - ram < 0x10000);
            core.writeRegister(6, 0x12345678);
            core.writeRegister(40, 0xCAFE0001); // mscratch
            const auto after = core.readRegisters(all);
            CHECK(after[6] == 0x12345678 && after[40] == 0xCAFE0001 && after[8] == before[8] && after[32] == before[32]);
            core.writeRegister(6, before[6]);
            const uint32_t pc = core.pc();
            core.step();
            CHECK(core.pc() != pc && core.state() == State::Halted && core.reason() == Reason::Step);

            // Breakpoints. This one is passed every 0.1 ms.
            core.setBreakpoint(tick);
            core.resume();
            pause(5);
            CHECK(core.state() == State::Halted && core.reason() == Reason::Breakpoint && core.pc() == tick);
            const uint32_t ticks = m.read32(counter);
            for (int i = 0; i < 10; i++) {
                core.resume();
                pause(2);
                core.state();
            }
            CHECK(m.read32(counter) == ticks + 10 && core.pc() == tick);
            core.step();
            CHECK(core.pc() != tick && core.reason() == Reason::Step);
            core.clearBreakpoint(tick);
            core.resume();
            CHECK(counts());
            core.setBreakpoint(descend); // while it runs
            pause(10);
            CHECK(core.state() == State::Halted && core.pc() == descend && core.readRegister(10) == 5); // a0
            unsigned more = 0;
            const std::string full = problem([&] {
                for (; more < 20; more++)
                    core.setBreakpoint(ram + 0x8000 + 4 * more);
            });
            std::printf("      %u breakpoints, then \"%s\"\n", more + 1, full.c_str());
            CHECK(more >= 1 && more < 20 && full.find("are in use") != std::string::npos);
            for (unsigned i = 0; i < more; i++)
                core.clearBreakpoint(ram + 0x8000 + 4 * i);
            core.clearBreakpoint(descend);
            if (esp) {
                core.setWatchpoint(counter, 4, RunControl::Access::Write);
                core.resume();
                pause(5);
                uint32_t where = 0;
                CHECK(core.state() == State::Halted && core.reason(&where) == Reason::Watchpoint && where == counter && core.pc() - tick < 64);
                core.clearWatchpoint(counter, 4, RunControl::Access::Write);
            } else {
                CHECK(problem([&] { core.setWatchpoint(counter, 4, RunControl::Access::Write); }).find("no watchpoints") != std::string::npos);
            }
            core.setBreakpoint(tick); // the trigger is free again, and works
            core.resume();
            pause(5);
            CHECK(core.state() == State::Halted && core.pc() == tick);
            core.clearBreakpoint(tick);

            // What the program does wrong, or to get attention.
            m.write32(ask, 1);
            core.resume();
            pause(5);
            CHECK(core.state() == State::Halted && core.reason() == Reason::Breakpoint && m.read32(answered) == 0);
            core.resume();
            pause(5);
            CHECK(core.state() == State::Running && m.read32(answered) == 1 && m.read32(trapped) == 0);
            m.write32(ask, 2);
            pause(5);
            CHECK(m.read32(answered) == 2 && m.read32(trapped) == 2); // illegal instruction
            m.write32(ask, 3);
            pause(5);
            CHECK(m.read32(answered) == 3 && m.read32(trapped) == (esp ? 2 : 5) && counts()); // the ESP32-C6 just reads 0 there. Others: load access fault

            // The same again, but halting before the program's handler.
            core.catchFaults(true);
            const auto described = [&] {
                const auto r = readFaultReport(m, core);
                return r.riscvFault ? describeFault(*r.riscvFault) : std::string("no fault");
            };
            struct Wrong { uint32_t what, cause; const char *text; };
            for (const Wrong &w : {Wrong{2, 2, "illegal instruction"}, Wrong{3, 5, "nothing that can be read at 0x30000000"}, Wrong{4, esp ? 2u : 1u, esp ? "illegal instruction" : "jump to where no code can run"}}) {
                if (esp && w.what == 3)
                    continue;
                m.write32(trapped, 0);
                m.write32(ask, w.what);
                pause(5);
                CHECK(core.state() == State::Halted && core.reason() == Reason::Fault && m.read32(trapped) == 0);
                const uint32_t at_ = core.pc(), ra = core.readRegister(1);
                std::printf("      %s, at 0x%08x\n", described().c_str(), at_);
                CHECK(described() == w.text && (w.what == 4 ? at_ == 0xF0000000 && ra - ram < 0x10000 : at_ - ram < 0x10000));
                if (w.what == 2)
                    CHECK(m.readUnit(at_, 2) == 0);
                core.step(); // into the handler
                CHECK(core.state() == State::Halted && core.reason() == Reason::Step && core.pc() != at_ && m.read32(trapped) == 0);
                core.resume();
                pause(5);
                CHECK(core.state() == State::Running && m.read32(answered) == w.what && m.read32(trapped) == w.cause && counts());
            }
            m.write32(ask, 2); // a step that ends in a fault, and then a way around it
            pause(5);
            CHECK(core.state() == State::Halted && core.reason() == Reason::Fault);
            const uint32_t bad = core.pc();
            m.write32(trapped, 0);
            core.writeRegister(RunControl::kRiscvPc, bad);
            core.step();
            CHECK(core.reason() == Reason::Fault && core.pc() == bad);
            core.writeRegister(RunControl::kRiscvPc, bad + 2);
            CHECK(core.pc() == bad + 2);
            core.resume();
            pause(5);
            CHECK(core.state() == State::Running && m.read32(answered) == 2 && m.read32(trapped) == 0 && counts());
            for (uint32_t i = 0; i < 4; i++) // all breakpoints can still be used
                core.setBreakpoint(ram + 0x20000 + 4 * i);
            for (uint32_t i = 0; i < 4; i++)
                core.clearBreakpoint(ram + 0x20000 + 4 * i);
            m.write32(ask, 0);
            pause(5);
            m.write32(ask, 2);
            pause(5);
            CHECK(core.state() == State::Halted && core.reason() == Reason::Fault); // and then it is back
            core.resume();
            pause(5);
            m.write32(ask, 5); // none of these is a fault
            for (int i = 0; i < 20; i++)
                pause(5), core.state();
            CHECK(core.state() == State::Running && m.read32(answered) == 5 && m.read32(trapped) == 11 && counts());
            core.catchFaults(false);

            core.reset(true);
            CHECK(core.riscv() && core.state() == State::Halted && core.reason() == Reason::Reset && core.pc() - rom < 0x8000 && !counts());
            pause(esp ? 3000 : 0); // longer than its watchdogs wait
            CHECK(core.state() == State::Halted && core.restarts() == 0);
            programTarget(m, core, {}, readImage(argv[1]), AfterProgram::Run, progress);
            pause(20);
            CHECK(counts() && core.restarts() == 0);
            core.detach();
        }
        {
            LiveSampler s;
            LiveSampler::Config config;
            config.endpoint = e;
            config.endpoint.swdHz = 16'000'000;
            s.start(config);
            for (int i = 0; i < 300 && s.status().state == LiveSampler::State::Connecting; i++)
                pause(10);
            CHECK(s.status().state == LiveSampler::State::Running && s.status().core == State::Running);
            const Variable count{"g_counter", counter, Type::U32};
            struct Case {
                const char *name;
                std::vector<Variable> list;
                double least;
            };
            const Variable halves[] = {{"axis0", live + 8, Type::I16}, {"axis1", live + 10, Type::I16}, {"half", live + 12, Type::F32}};
            for (const Case &c : {Case{"1 variable", {count}, 60000}, Case{"5 in a row", {{"counter", live, Type::U32}, {"inverse", live + 4, Type::U32}, halves[0], halves[1], halves[2]}, 8000},
                                  Case{"4 apart", {{"0", far, Type::U32}, {"1", far + 1024, Type::U32}, {"2", far + 2048, Type::U32}, {"3", far + 3072, Type::U32}}, 3000}, Case{"5 apart", {{"0", far, Type::U32}, {"1", far + 1024, Type::U32}, {"2", far + 2048, Type::U32}, {"3", far + 3072, Type::U32}, count}, 2000}}) {
                s.setVariables(c.list);
                pause(100);
                s.poll();
                // Other values are asked for meanwhile, as the window does.
                const auto began = std::chrono::steady_clock::now();
                size_t samples = 0, wrong = 0, shown = 0, others = 0, bad = 0;
                std::vector<std::pair<double, double>> times;
                double first = 0, firstValue = 0, last = 0, lastValue = 0, gap = 0;
                while (std::chrono::steady_clock::now() - began < std::chrono::seconds(1)) {
                    std::vector<uint32_t> words;
                    for (uint32_t i = 0; i < 40; i++)
                        words.push_back(far + 1024 * (i % 4) + 4 * (i / 4));
                    std::sort(words.begin(), words.end());
                    s.watcher().request(words);
                    pause(20);
                    if (const auto seen = s.watcher().take()) {
                        others++;
                        const auto v = [&](uint32_t i) {
                            uint32_t value = 0;
                            bad += seen->read(far + 1024 * i, 4, reinterpret_cast<uint8_t *>(&value)) != Snapshot::Result::Ok;
                            return value;
                        };
                        bad += !v(0) || v(3) - v(0) - 3 > 2000;
                    }
                    for (const auto &b : s.poll())
                        for (size_t i = 0; i < b.rows.size(); i += c.list.size() + 1) {
                            const double *row = &b.rows[i], v = row[1];
                            if (std::isnan(v))
                                continue;
                            if (samples && (v < lastValue || row[0] <= last))
                                wrong++;
                            if (c.list.size() == 5 && c.list[1].name == "inverse") { // the program may be half way through
                                const uint32_t n = uint32_t(v), inverse = ~uint32_t(row[2]);
                                wrong += n - inverse + 1 > 2 || std::abs(row[4] - 2 * row[3]) > 2000.1;
                            } else if (c.list.size() > 1) {
                                for (size_t k = 1; k < 4; k++)
                                    wrong += row[1 + k] < v + double(k) || row[1 + k] > v + double(k) + 20;
                            }
                            if (wrong > shown && shown++ < 3)
                                std::printf("      wrong: %.6f %.0f after %.6f %.0f, next %.0f, %.1f %.1f %.1f\n", row[0], v, last, lastValue, c.list.size() > 1 ? row[2] : 0, c.list.size() > 2 ? row[3] : 0, c.list.size() > 3 ? row[4] : 0, c.list.size() > 4 ? row[5] : 0);
                            if (!samples)
                                first = row[0], firstValue = v;
                            else
                                gap = std::max(gap, row[0] - last);
                            last = row[0];
                            lastValue = v;
                            times.push_back({row[0], v});
                            samples++;
                        }
                }
                const double rate = double(samples) / (last - first), hz = (lastValue - firstValue) / (last - first);
                std::printf("      %-10s %6.0f samples/s, counter at %.1f Hz, %zu wrong, longest gap %.2f ms, %zu rounds of other values, %zu bad\n", c.name, rate, hz, wrong, 1000 * gap, others, bad);
                // How far each time is from what the program's own clock says, beyond that of a tick.
                std::vector<double> off;
                for (const auto &[t, v] : times)
                    off.push_back((t - first) - (v - firstValue) / hz);
                std::sort(off.begin(), off.end());
                // A tick is 100 us, so 98 us is as good as it gets. The USB of an ESP32-C6 pauses at times.
                const bool timer = !std::getenv("BMDEBUG_NO_CYCLE_COUNTER");
                CHECK(!off.empty() && (!timer || off[off.size() * 99 / 100] - off[off.size() / 100] < (esp ? 400e-6 : 200e-6)));
                if (!off.empty())
                    std::printf("                 times are %.0f us apart from the program's in half of the cases, and %.0f us in 98%%\n", 1e6 * (off[off.size() * 3 / 4] - off[off.size() / 4]), 1e6 * (off[off.size() * 99 / 100] - off[off.size() / 100]));
                // The USB of an ESP32-C6 pauses at times, in the middle of a sample. What it reads after that is later.
                CHECK(rate > c.least && std::abs(hz / 10000 - 1) < 0.005 && wrong <= (esp ? samples / 100 : 0) && others > 5 && bad == 0 && gap < (timer ? 0.003 : 0.03));
            }
            s.setVariables({count});
            pause(50);
            s.call([](Memory &, RunControl &c) { c.halt(); });
            pause(50);
            CHECK(s.status().core == State::Halted && s.status().haltReason == Reason::Request && s.status().pc != 0);
            s.call([&](Memory &, RunControl &c) { c.setBreakpoint(tick); c.resume(); });
            pause(150);
            CHECK(s.status().core == State::Halted && s.status().haltReason == Reason::Breakpoint && s.status().pc == tick); // seen while it samples
            s.call([&](Memory &, RunControl &c) { c.clearBreakpoint(tick); c.resume(); });
            pause(50);
            s.poll();
            pause(100);
            CHECK(s.status().core == State::Running && !s.poll().empty());
            if (esp) { // the chip starts over by itself, and cuts off whatever the debugger was reading
                const unsigned before = s.status().restarts;
                try {
                    s.call([](Memory &m, RunControl &) { m.write32(0x600B1034, 1u << 31); });
                } catch (const std::exception &error) {
                    std::printf("      resetting: %s\n", error.what());
                }
                pause(1500);
                s.poll();
                pause(100);
                std::printf("      %u restart(s), %s\n", s.status().restarts - before, s.status().error.c_str());
                CHECK(s.status().state == LiveSampler::State::Running && s.status().restarts > before && !s.poll().empty());
            }
            s.setVariables({{"nothing", 0x30000000, Type::U32}});
            pause(300);
            std::printf("      sampling a bad address: %s\n", s.status().error.c_str());
            s.stop();
        }
        if (!esp) { // its second core is off
            e.core = 1;
            const auto c = connect(e);
            CHECK(c->core().riscv() && c->core().number() == 1);
            const uint32_t before = c->memory().read32(counter);
            c->core().halt(); // it waits in the boot ROM
            pause(10);
            CHECK(c->core().state() == State::Halted && c->core().pc() < 0x8000 && c->memory().read32(counter) != before);
            c->core().detach();
            e.core = 0;
        }
    } catch (const std::exception &error) {
        std::printf("FAIL  %s\n", error.what());
        failures++;
    }
    try {
        restart(e, 0, 0);
        connect(e); // what it runs then is up to the program in flash
    } catch (const std::exception &error) {
        std::printf("FAIL  starting the program in flash: %s\n", error.what());
        failures++;
    }
    for (const auto &entry : takeLog())
        if (entry.problem)
            std::printf("      log: %s\n", entry.text.c_str());
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
