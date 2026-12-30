// The second core of a chip, against the board running poc/cores/build/core0.elf. Overwrites the start
// of its flash, and at the end puts the PoC program there.
// Usage: core_test CORE0_ELF CORE1_ELF CORE0_FLASH_ELF POC_FLASH_ELF SCREENSHOT_DIR
#include "app/chip_dialog.h"
#include "app/debugger.h"
#include "app/main_window.h"
#include "probe/connection.h"
#include "probe/elf_symbols.h"
#include "probe/flash.h"
#include "probe/live_sampler.h"
#include "probe/variables.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QLabel>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

using namespace probe;
using State = RunControl::State;
using Reason = RunControl::Reason;
using Session = GdbSession::State;

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

static void pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

struct Addresses {
    uint32_t ticks, hold, beats, square, start; // start: the first instruction of core 1
};

static Endpoint second()
{
    Endpoint e;
    e.core = 1;
    return e;
}

static bool counts(Memory &m, uint32_t address)
{
    const uint32_t before = m.read32(address);
    pause(20);
    return m.read32(address) != before;
}

static void testLibrary(const Addresses &at)
{
    std::puts("-- run control of core 1");
    {
        const auto c = connect(second());
        Memory &m = c->memory();
        RunControl &core = c->core();
        CHECK(core.number() == 1 && core.state() == State::Running && !core.hasFpu());
        CHECK(counts(m, at.beats));
        core.halt();
        CHECK(core.state() == State::Halted && core.reason() == Reason::Request);
        const uint32_t pc = core.readRegister(15);
        CHECK(pc >= 0x20040000 && pc < 0x20050000);
        CHECK(!counts(m, at.beats) && counts(m, at.ticks)); // core 0 goes on
        core.step();
        CHECK(core.readRegister(15) != pc && core.reason() == Reason::Step);
        core.setBreakpoint(at.square);
        core.resume();
        pause(20);
        CHECK(core.state() == State::Halted && core.readRegister(15) == at.square && core.reason() == Reason::Breakpoint);
        core.clearBreakpoint(at.square);
        core.setWatchpoint(at.beats, 4, RunControl::Access::Write);
        core.resume();
        pause(20);
        CHECK(core.state() == State::Halted && core.reason() == Reason::Watchpoint);
        core.clearWatchpoint(at.beats, 4, RunControl::Access::Write);
        core.resume();
        CHECK(counts(m, at.beats));

        std::puts("-- core 0 stops core 1, and starts it again");
        const auto hold = [&] {
            m.write32(at.hold, 200); // ms
            pause(50);
            return core.state() == State::Held;
        };
        const unsigned restarts = core.restarts();
        const uint32_t ticks = m.read32(at.ticks);
        CHECK(hold() && core.state() == State::Held && core.restarts() == restarts + 1);
        const auto error = [](auto f) -> std::string {
            try {
                f();
            } catch (const std::exception &e) {
                return e.what();
            }
            return "";
        };
        CHECK(error([&] { core.step(); }) == "the core is held in reset");
        CHECK(error([&] { core.readRegister(15); }) == "the core is held in reset");
        // The port would read it as 0.
        CHECK(error([&] { m.read32(at.ticks); }).starts_with("memory is out of reach"));
        CHECK(error([&] { m.write32(at.ticks, 0); }).starts_with("memory is out of reach"));
        pause(200);
        CHECK(core.state() == State::Running && core.restarts() == restarts + 1);
        CHECK(counts(m, at.beats) && m.read32(at.ticks) - ticks > 200);
        // Breakpoints survive that.
        CHECK(hold());
        core.setBreakpoint(at.square);
        pause(200);
        CHECK(core.state() == State::Halted && core.readRegister(15) == at.square);
        core.clearBreakpoint(at.square);
        core.resume();
        CHECK(core.state() == State::Running);
        // Asked to halt while it is held, it stops before it has done anything.
        CHECK(hold());
        core.halt();
        CHECK(core.state() == State::Held);
        pause(200);
        CHECK(core.state() == State::Halted && core.readRegister(15) == at.start && core.reason() == Reason::Reset);
        core.resume();
        CHECK(core.state() == State::Running && counts(m, at.beats));
        CHECK(hold()); // only once
        pause(200);
        CHECK(core.state() == State::Running);
        CHECK(hold());
        core.detach();
        pause(200);
    }
    {
        const auto c = connect({}); // core 0 is as it was
        CHECK(c->core().number() == 0 && c->core().state() == State::Running && counts(c->memory(), at.ticks) && counts(c->memory(), at.beats));
        c->core().halt();
        CHECK(!counts(c->memory(), at.ticks) && counts(c->memory(), at.beats));
        c->core().detach();
    }
    std::string error;
    try {
        Endpoint e;
        e.core = 2;
        connect(e);
    } catch (const std::exception &e) {
        error = e.what();
    }
    CHECK(error.starts_with("there is no core 2: only cores 0 to 1 were found"));
}

// While samples are taken, with nothing else asking for the core's state.
static void testSampler(const QString &elf, const Addresses &at)
{
    std::puts("-- the sampler");
    LiveSampler s;
    const auto all = readProgram(elf.toStdString());
    s.setVariables({*all.find("g_beats"), *all.find("g_squares")});
    LiveSampler::Config config;
    config.endpoint = second();
    s.start(config);
    const auto core = [&] { return s.status().core; };
    WAIT(s.status().state == LiveSampler::State::Running && s.status().coreHz > 47e6 && s.status().coreHz < 49e6);
    WAIT(core() == State::Running);
    s.poll();
    s.post([&](Memory &m, RunControl &) { m.write32(at.hold, 1000); }).get();
    WAIT(core() == State::Held);
    QTest::qWait(500);
    CHECK(core() == State::Held && s.status().restarts == 1);
    WAIT(core() == State::Running);
    QTest::qWait(300);
    // The program sets it to 100 * 99 * 199 / 6 or less, and counts from 0 again. No value is made up.
    size_t rows = 0, gaps = 0, zeros = 0;
    double last = 0, longest = 0;
    for (const auto &b : s.poll())
        for (size_t i = 0; i + 2 < b.rows.size(); i += 3, rows++) {
            gaps += std::isnan(b.rows[i + 1]);
            if (std::isnan(b.rows[i + 1]))
                continue;
            longest = std::max(longest, b.rows[i] - last);
            // Zero is right only for the first half millisecond.
            zeros += b.rows[i + 1] == 0;
            last = b.rows[i];
        }
    std::printf("      %zu samples, %zu gap(s), the longest %.3f s, %zu times 0\n", rows, gaps, longest, zeros);
    CHECK(rows > 1000 && gaps >= 1 && longest > 0.9 && longest < 1.2 && zeros < 50 && s.status().restarts == 1);
    s.stop();
}

static void testWindow(char **argv, const Addresses &at, const std::vector<FlashAlgorithm> &algorithms, const QString &shots)
{
    std::puts("-- the window");
    MainWindow w;
    w.resize(1400, 900);
    w.show();
    CHECK(w.openElf(argv[2]));
    auto *which = w.findChild<QComboBox *>("core");
    CHECK(which && which->isVisible() && which->currentIndex() == 0);
    w.setEndpoint(Endpoint::Kind::GdbServer, "localhost:1");
    WAIT(!which->isVisible());
    w.setEndpoint(Endpoint::Kind::CmsisDap);
    which->setCurrentIndex(1);
    w.start();
    auto &gdb = w.debugger()->gdb();
    const auto status = [&] { return w.sampler().status(); };
    WAIT(status().state == LiveSampler::State::Running && !status().programMismatch);
    CHECK(!which->isEnabled());
    const auto hold = [&](uint32_t on) { w.sampler().post([=](Memory &m, RunControl &) { m.write32(at.hold, on); }).get(); }; // ms
    const auto shows = [&](const QString &text) {
        for (const auto *l : w.findChildren<QLabel *>())
            if (l->text().contains(text))
                return true;
        return false;
    };
    // GDB finds its way around on this core.
    w.showSource(true);
    w.toggleHalt();
    WAIT(gdb.state() == Session::Halted && !gdb.frames().empty());
    if (gdb.frames().empty())
        return;
    WAIT(std::any_of(gdb.frames().begin(), gdb.frames().end(), [](const auto &f) { return f.function == "program"; }));
    w.grab().save(shots + "/core1.png");
    CHECK(QFile::exists(shots + "/core1.png"));
    w.debugger()->addBreakpoint("square", GdbSession::Breakpoint::Kind::Code);
    w.toggleHalt();
    WAIT(gdb.state() == Session::Halted && gdb.stopBreakpoint() && gdb.frames()[0].function == "square");
    w.program();
    CHECK(!w.programming() && w.programError().contains("core 0"));
    for (const auto &b : std::vector(gdb.breakpoints().begin(), gdb.breakpoints().end()))
        gdb.removeBreakpoint(b.number);
    w.toggleHalt();
    WAIT(gdb.state() == Session::Running && status().core == State::Running);
    hold(1500);
    WAIT(status().core == State::Held);
    WAIT(shows("held in reset"));
    w.grab().save(shots + "/core1-held.png");
    WAIT(status().core == State::Running && !shows("held in reset"));

    // With core 0 in RAM nothing starts it after a reset.
    w.findChild<QAction *>("resetHalt")->trigger();
    WAIT(status().core == State::Held);
    QTest::qWait(500);
    CHECK(status().core == State::Held && status().state == LiveSampler::State::Running);
    w.stop();
    CHECK(which->isEnabled());

    std::puts("-- resets, with core 0 in flash");
    const auto put = [&](const char *elf) {
        const auto c = connect({});
        ProgramProgress progress;
        const auto image = readImage(elf);
        const auto r = programTarget(c->memory(), c->core(), algorithms, image, AfterProgram::Run, progress);
        std::printf("      %u bytes written\n", unsigned(r.written));
        c->core().detach();
    };
    put(argv[3]);
    std::string refused;
    try {
        const auto c = connect(second());
        ProgramProgress progress;
        programTarget(c->memory(), c->core(), algorithms, readImage(argv[3]), AfterProgram::Run, progress);
    } catch (const std::exception &e) {
        refused = e.what();
    }
    CHECK(refused.find("through core 0") != std::string::npos);
    pause(100);
    const uint32_t ticks = readVariables(argv[3]).at("g_ticks").address; // elsewhere than in RAM
    for (int i = 0; i < 3; i++) {
        const auto c = connect(second());
        RunControl &core = c->core();
        CHECK(core.state() == State::Running && counts(c->memory(), at.beats));
        core.reset(true);
        CHECK(core.state() == State::Halted && core.readRegister(15) == at.start);
        CHECK(counts(c->memory(), ticks) && core.restarts() == 0);
        core.resume();
        CHECK(core.state() == State::Running && counts(c->memory(), at.beats));
        core.reset(false);
        CHECK(core.state() == State::Running && counts(c->memory(), at.beats) && core.restarts() == 0);
        core.detach();
    }
    w.start();
    WAIT(status().state == LiveSampler::State::Running && status().core == State::Running);
    w.toggleHalt();
    WAIT(gdb.state() == Session::Halted);
    w.findChild<QAction *>("resetHalt")->trigger(); // GDB is let go, and comes back
    WAIT(status().core == State::Halted && status().pc == at.start);
    WAIT(gdb.state() == Session::Halted && !gdb.frames().empty() && gdb.frames()[0].function == "Reset_Handler");
    w.grab().save(shots + "/core1-reset.png");
    w.toggleHalt();
    WAIT(status().core == State::Running);
    w.findChild<QAction *>("resetRun")->trigger();
    QTest::qWait(1500);
    CHECK(status().core == State::Running && status().state == LiveSampler::State::Running && status().restarts == 0);
    w.stop();
    CHECK(QSettings().value("core").isNull() || QSettings().value("core").toInt() == 0 || QSettings().value("core").toInt() == 1);
    put(argv[4]);
    try {
        connect(second());
        std::puts("      core 1 can be reached, though nothing uses it");
    } catch (const std::exception &e) {
        std::printf("      %s\n", e.what());
    }
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv);
    if (argc < 6)
        return std::puts("usage: core_test CORE0_ELF CORE1_ELF CORE0_FLASH_ELF POC_FLASH_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("core-test");
    CHECK(QSettings().fileName().startsWith(temp.path()));
    std::vector<FlashAlgorithm> algorithms;
    for (const QString &pack : findPacks())
        for (const Chip &c : chipsIn(pack))
            if (algorithms.empty() && c.name.startsWith("MCXN947"))
                algorithms = flashAlgorithms(c);
    if (algorithms.empty())
        return std::puts("FAIL  no pack for the MCXN947. Install it: pyocd pack install mcxn947"), 1;

    Addresses at{};
    const auto find = [](const char *elf, const char *name) {
        if (const auto all = readVariables(elf); all.contains(name))
            return all.at(name).address;
        for (const auto &f : readFunctions(elf))
            if (f.name == name)
                return f.address & ~1u;
        std::printf("FAIL  no %s\n", name);
        failures++;
        return 0u;
    };
    at = {find(argv[1], "g_ticks"), find(argv[1], "g_hold"), find(argv[2], "g_beats"), find(argv[2], "square"), find(argv[2], "Reset_Handler")};
    try {
        testLibrary(at);
        testSampler(argv[2], at);
        testWindow(argv, at, algorithms, QString::fromLocal8Bit(argv[5]));
    } catch (const std::exception &e) {
        std::printf("FAIL  %s\n", e.what());
        failures++;
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
