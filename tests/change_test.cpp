// An RP2350 that goes from Arm to RISC-V cores and back in the open window: as it is programmed, and by itself after a reset. The plot
// has to go on. Overwrites the start of the flash. Needs poc/rp2040/flash, built for both kinds of cores, and a GDB for RISC-V.
// Usage: change_test ARM_ELF RISCV_ELF SCREENSHOT_DIR, with BMDEBUG_PROBE set to the probe's serial number
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/packs.h"
#include "probe/cmsis_dap.h"
#include "probe/live_sampler.h"
#include "probe/log.h"
#include "probe/riscv_memory.h"

#include <QApplication>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QTest>
#include <algorithm>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 8000))

using State = GdbSession::State;

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("bmdebug-change-test");
    if (argc < 4)
        return std::puts("usage: change_test ARM_ELF RISCV_ELF SCREENSHOT_DIR"), 2;
    QSettings().clear();
    const QString elf[] = {argv[1], argv[2]};
    const auto showLog = [] {
        for (const auto &l : probe::takeLog())
            std::printf("      log: %s\n", l.text.c_str());
    };
    std::optional<Chip> chip;
    for (const Chip &c : chipsIn(":/bmdebug/packs/rp2350"))
        chip = c;
    CHECK(chip && chip->name == "RP2350");
    // In one connection, each time with another kind of cores.
    for (const int first : {0, 1}) {
        MainWindow w;
        w.resize(1400, 800);
        w.show();
        w.activateWindow();
        CHECK(QTest::qWaitForWindowActive(&w, 1000));
        probe::LiveSampler &sampler = w.sampler();
        for (const int k : {first, 1 - first}) {
            std::printf("--- to %s\n", k ? "RISC-V" : "Arm");
            CHECK(w.openElf(elf[k]));
            w.setChip(*chip);
            CHECK(w.setPlotted("g_laps", true));
            w.program();
            WAIT(!w.programming());
            if (!w.programError().isEmpty())
                std::printf("      %s\n", qPrintable(w.programError()));
            CHECK(w.programError().isEmpty() && sampler.status().riscv == bool(k));
            const auto samples = w.history().end();
            WAIT(w.history().end() > samples + 2000);
            CHECK(!sampler.status().programMismatch);
            if (first == 0 && k == 0) // the next window remembers it
                QTest::keyClick(&w, Qt::Key_F4);
            GdbSession &gdb = w.debugger()->gdb();
            QTest::keyClick(&w, Qt::Key_F8);
            WAIT(gdb.state() == State::Halted && !gdb.frames().empty());
            std::printf("      in %s\n", gdb.frames().empty() ? "?" : qPrintable(gdb.frames()[0].function));
            CHECK(!gdb.frames().empty() && gdb.frames().back().function.contains(QRegularExpression("main|_start|platform_entry|entry|reset")));
            w.grab().save(QString(argv[3]) + (k ? "/change-riscv.png" : "/change-arm.png"));
            QTest::keyClick(&w, Qt::Key_F8);
            WAIT(gdb.state() == State::Running);
        }
        w.stop();
        WAIT(sampler.status().state != probe::LiveSampler::State::Running);
        showLog();
    }
    // The flash now has the Arm program. Cores of the other kind leave it to the boot ROM to change that, as the program starts.
    for (const int k : {0, 1}) {
        std::printf("--- by itself to %s\n", k ? "RISC-V" : "Arm");
        probe::LiveSampler sampler;
        if (k) { // to have that one in flash
            probe::ProgramProgress progress;
            const auto algorithms = flashAlgorithms(*chip);
            sampler.start({});
            WAIT(sampler.status().state == probe::LiveSampler::State::Running);
            sampler.post([&](probe::Memory &m, probe::RunControl &c) { probe::programTarget(m, c, algorithms, probe::readImage(argv[2]), probe::AfterProgram::Run, progress); }).get();
            sampler.stop();
        }
        {
            probe::CmsisDap link;
            probe::RiscvMemory::restartAs(link, 8'000'000, k ? 0 : 3, 3);
        }
        sampler.setVariables({{"word", 0x20000100, probe::Type::U32}});
        sampler.start({});
        WAIT(sampler.status().state == probe::LiveSampler::State::Running);
        CHECK(sampler.status().riscv == !k);
        std::vector<double> times;
        const auto collect = [&] {
            for (const auto &b : sampler.poll())
                for (size_t i = 0; i < b.rows.size(); i += 2)
                    times.push_back(b.rows[i]);
            return times.size();
        };
        sampler.post([](probe::Memory &, probe::RunControl &c) { c.halt(); c.resume(); }).get();
        WAIT(collect() > 1000);
        const double before = times.back();
        sampler.post([](probe::Memory &, probe::RunControl &c) { c.reset(false); }).get();
        WAIT(sampler.status().riscv == bool(k));
        const auto count = collect();
        WAIT(collect() > count + 2000);
        const auto status = sampler.status();
        std::printf("      %u restart(s), times from %.3f to %.3f s, before the change %.3f s\n", status.restarts, times.front(), times.back(), before);
        CHECK(status.restarts <= 1 && times.back() > before);
        CHECK(std::is_sorted(times.begin(), times.end()));
        sampler.stop();
        showLog();
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
