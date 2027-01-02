// The low-power core of an ESP32-C6 in the window. Loads poc/espidf, built with ram.defaults and lp.defaults, into the RAM, and starts the program in
// flash again at the end. Needs a GDB for RISC-V.
// Usage: esp_lp_test BUILD_FOLDER SCREENSHOT_DIR
#include "app/debugger.h"
#include "app/main_window.h"
#include "probe/connection.h"
#include "probe/elf_symbols.h"
#include "probe/flash.h"

#include <QApplication>
#include <QComboBox>
#include <QFile>
#include <QLabel>
#include <QSettings>
#include <QStandardPaths>
#include <QTest>
#include <algorithm>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 8000))

using State = GdbSession::State;
using Core = probe::RunControl::State;

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("bmdebug-esp-lp-test");
    if (argc < 3)
        return std::puts("usage: esp_lp_test BUILD_FOLDER SCREENSHOT_DIR"), 2;
    QSettings().clear();
    const std::string folder = argv[1], elf = folder + "/esp-idf/main/lp_part/lp_part.elf";
    probe::Endpoint first;
    first.kind = probe::Endpoint::Kind::EspJtag;
    try {
        {
            const auto c = probe::connect(first);
            probe::ProgramProgress progress;
            probe::programTarget(c->memory(), c->core(), {}, probe::readImage(folder + "/espidf.elf"), probe::AfterProgram::Run, progress);
            c->core().detach();
        }
        { // Halted during a reset, it seems to be halted ever after, until the app sorts that out.
            auto low = first;
            low.core = 1;
            QTest::qWait(1000);
            {
                const auto c = probe::connect(low);
                c->core().halt();
                CHECK(c->core().state() == Core::Halted);
                c->core().leaveHalted();
            }
            const auto c = probe::connect(first);
            probe::ProgramProgress progress;
            probe::programTarget(c->memory(), c->core(), {}, probe::readImage(folder + "/espidf.elf"), probe::AfterProgram::Run, progress);
            c->core().detach();
            QTest::qWait(1000);
        }
        MainWindow w;
        w.resize(1500, 900);
        w.show();
        w.activateWindow();
        CHECK(QTest::qWaitForWindowActive(&w, 1000));
        CHECK(w.openElf(QString::fromStdString(elf)));
        w.setEndpoint(probe::Endpoint::Kind::EspJtag);
        w.findChild<QComboBox *>("core")->setCurrentIndex(1);
        CHECK(w.setPlotted("lp_counter", true) && w.setPlotted("lp_wave", true));
        probe::LiveSampler &sampler = w.sampler();
        GdbSession &gdb = w.debugger()->gdb();
        const auto symbol = [vars = probe::readVariables(elf)](const char *name) { return vars.at(name).address; };
        const auto get = [&](const char *name) {
            uint32_t v = 0;
            sampler.call([&, a = symbol(name)](probe::Memory &m, probe::RunControl &) { v = m.read32(a); });
            return v;
        };
        const auto set = [&](const char *name, uint32_t v) { sampler.call([&, a = symbol(name)](probe::Memory &m, probe::RunControl &) { m.write32(a, v); }); };
        const auto stack = [&] {
            QStringList all;
            for (const auto &f : gdb.frames())
                all << f.function;
            return all.join(" ");
        };
        QTest::keyClick(&w, Qt::Key_F4); // the source view
        QTest::keyClick(&w, Qt::Key_F5);
        WAIT(w.history().end() > 20000);
        CHECK(sampler.status().core == Core::Running && !sampler.status().programMismatch);
        const uint32_t before = get("lp_counter");
        QTest::qWait(200);
        CHECK(get("lp_counter") > before + 100);

        std::puts("-- halting");
        QTest::keyClick(&w, Qt::Key_F8);
        WAIT(gdb.state() == State::Halted && !gdb.frames().empty());
        std::printf("      %s\n", qPrintable(stack()));
        CHECK(stack().contains("main"));
        const uint32_t held = get("lp_counter");
        QTest::qWait(300);
        CHECK(get("lp_counter") == held);
        const auto mainFrame = std::find_if(gdb.frames().begin(), gdb.frames().end(), [](const auto &f) { return f.function == "main"; });
        const QString file = mainFrame == gdb.frames().end() ? QString() : mainFrame->file;
        int line = 0;
        QFile source(file);
        CHECK(source.open(QIODevice::ReadOnly));
        const QStringList lines = QString::fromUtf8(source.readAll()).split('\n');
        for (int i = 0; i < lines.size(); i++)
            if (lines[i].contains("lp_counter = n;"))
                line = i + 1;

        std::puts("-- breakpoints");
        gdb.addBreakpoint(file, line);
        gdb.resume();
        WAIT(gdb.state() == State::Running || get("lp_counter") > held);
        for (int i = 0; i < 2; i++) {
            WAIT(gdb.state() == State::Halted && stack().startsWith("lp_step triangle main"));
            if (i == 0) {
                w.grab().save(QString(argv[2]) + "/esp-lp.png");
                std::printf("      %s\n", qPrintable(stack()));
            }
            const auto at = get("lp_counter");
            gdb.resume();
            WAIT(get("lp_counter") > at);
        }

        std::puts("-- a program that sleeps most of the time");
        WAIT(gdb.state() == State::Halted && !gdb.breakpoints().empty());
        gdb.removeBreakpoint(gdb.breakpoints().empty() ? 0 : gdb.breakpoints()[0].number);
        gdb.resume();
        WAIT(gdb.state() == State::Running && gdb.breakpoints().empty());
        set("lp_sleep", 1);
        QTest::qWait(300);
        const auto samples = w.history().end();
        const uint32_t from = get("lp_counter");
        QTest::qWait(2000);
        const uint32_t wakes = get("lp_counter") - from;
        std::printf("      woke up %u times in 2 s, %lld samples, %u restarts, %s\n", wakes, (long long)(w.history().end() - samples), sampler.status().restarts,
                    qPrintable(w.findChild<QLabel *>("state")->text()));
        CHECK(wakes > 100 && wakes < 250 && w.history().end() > samples + 10000 && sampler.status().restarts == 0);
        CHECK(sampler.status().core == Core::Sleeping || sampler.status().core == Core::Running);
        gdb.addBreakpoint(file, line);
        for (int i = 0; i < 3; i++) {
            WAIT(gdb.state() == State::Halted && stack().startsWith("lp_step triangle main"));
            const auto at = get("lp_counter");
            gdb.resume();
            WAIT(get("lp_counter") == at + 1);
        }
        WAIT(gdb.state() == State::Halted && !gdb.breakpoints().empty());
        gdb.removeBreakpoint(gdb.breakpoints().empty() ? 0 : gdb.breakpoints()[0].number);
        gdb.resume();
        WAIT(gdb.state() == State::Running);
        QTest::qWait(300);
        QTest::keyClick(&w, Qt::Key_F8); // asleep or not
        WAIT(gdb.state() == State::Halted && !gdb.frames().empty());
        std::printf("      %s\n", qPrintable(stack()));
        gdb.resume();
        WAIT(gdb.state() == State::Running);

        std::puts("-- after a reset, when nothing starts it");
        sampler.call([](probe::Memory &, probe::RunControl &c) { c.reset(false); });
        WAIT(sampler.status().core == Core::Held);
        QTest::qWait(200);
        const auto had = w.history().end();
        QTest::qWait(500);
        std::printf("      %s\n", qPrintable(w.findChild<QLabel *>("state")->text()));
        CHECK(w.history().end() > had + 5000); // its memory can be read
        CHECK(w.findChild<QLabel *>("state")->text().contains("this core is off"));
        w.grab().save(QString(argv[2]) + "/esp-lp-off.png");
        w.stop();
    } catch (const std::exception &e) {
        std::printf("FAIL  %s\n", e.what());
        failures++;
    }
    try {
        const auto c = probe::connect(first);
        c->core().reset(false);
        c->core().detach();
    } catch (const std::exception &e) {
        std::printf("FAIL  starting the program in flash: %s\n", e.what());
        failures++;
    }
    QSettings().clear();
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
