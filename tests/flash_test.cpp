// Programs the board from the window. Overwrites the start of its flash!
// Usage: flash_test POC_ELF POC_FLASH_ELF SCREENSHOT_DIR [LARGE_ELF]
#include "app/chip_dialog.h"
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/terminal_panel.h"

#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QDockWidget>
#include <QFile>
#include <QPlainTextEdit>
#include <QLineEdit>
#include <QListWidget>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <cstdio>

using namespace probe;
using Session = GdbSession::State;
static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    // The packs are in the real data folder, but the settings must not be.
    QApplication app(argc, argv);
    if (argc < 4)
        return std::puts("usage: flash_test POC_ELF POC_FLASH_ELF SCREENSHOT_DIR [LARGE_ELF]"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("flash-test");
    CHECK(QSettings().fileName().startsWith(temp.path()));

    std::optional<Chip> board;
    for (const QString &pack : findPacks())
        for (const Chip &c : chipsIn(pack))
            if (!board && c.name.startsWith("MCXN947"))
                board = c;
    if (!board)
        return std::puts("FAIL  no pack for the MCXN947. Install it: pyocd pack install mcxn947"), 1;

    MainWindow w;
    w.resize(1400, 900);
    w.show();
    const auto done = [&] {
        CHECK(QTest::qWaitFor([&] { return !w.programming(); }, 30000));
        std::printf("      %s\n", qPrintable(w.statusBar()->currentMessage()));
        return w.programError().isEmpty();
    };
    const auto counts = [&] { // the program runs, and the plot shows it
        const auto from = w.history().end();
        QTest::qWait(700);
        const History &h = w.history();
        const bool ok = h.end() > from + 1000 && h.value(0, h.end() - 1) > h.value(0, from);
        if (!ok)
            std::printf("      %llu samples, counter from %.0f (at %.3f s) to %.0f (at %.3f s)\n", static_cast<unsigned long long>(h.end() - from),
                        h.value(0, from), h.time(from), h.value(0, h.end() - 1), h.time(h.end() - 1));
        return ok;
    };

    std::puts("-- a program for RAM needs no chip");
    CHECK(w.openElf(argv[1]) && w.setPlotted("g_counter", true));
    w.program();
    CHECK(w.programming());
    CHECK(done() && w.status().state == LiveSampler::State::Running);
    WAIT(counts());
    CHECK(!w.status().programMismatch);

    std::puts("-- in flash, asking for the chip once");
    const QString elf = temp.path() + "/firmware.elf";
    CHECK(QFile::copy(argv[2], elf) && w.openElf(elf));
    int asked = 0;
    QTimer::singleShot(300, &w, [&] { // the dialog blocks program()
        auto *dialog = qobject_cast<ChipDialog *>(QApplication::activeModalWidget());
        CHECK(dialog);
        if (!dialog)
            return;
        asked++;
        dialog->filter()->setText(board->name);
        CHECK(dialog->list()->count() == 1 && dialog->chip() == board);
        dialog->grab().save(QString(argv[3]) + "/chip.png");
        dialog->accept();
    });
    w.program();
    CHECK(done() && asked == 1);
    WAIT(counts());
    CHECK(!w.status().programMismatch && w.status().core != RunControl::State::Halted);
    CHECK(std::abs(w.status().coreHz / 48e6 - 1) < 0.05);

    std::puts("-- again, with nothing to do");
    w.program();
    CHECK(done() && w.statusBar()->currentMessage().contains("nothing was written"));
    WAIT(counts());

    std::puts("-- reset and halt is at the first instruction, although the boot ROM comes before");
    w.findChild<QAction *>("resetHalt")->trigger();
    WAIT(w.status().core == RunControl::State::Halted);
    CHECK((w.status().pc & ~1u) == readImage(argv[2]).entry);
    w.toggleHalt();
    WAIT(counts());

    std::puts("-- the terminal goes on after a reset, from the first line");
    w.findChild<QDockWidget *>("terminal")->show();
    const auto printed = [&] { return w.terminal()->output()->toPlainText(); };
    WAIT(printed().contains("\ntick "));
    for (int i = 0; i < 3; i++) {
        w.findChild<QAction *>("resetRun")->trigger();
        QTest::qWait(200);
        w.terminal()->clear();
        WAIT(printed().contains("tick 0000005000\ntick 0000010000\n"));
    }
    w.findChild<QDockWidget *>("terminal")->hide();

    std::puts("-- stop at main, and debug in flash");
    w.showSource(true);
    WAIT(!w.debugger()->gdb().sources().isEmpty());
    w.setStopAtMain(true);
    w.program();
    CHECK(done());
    auto &gdb = w.debugger()->gdb();
    WAIT(gdb.state() == Session::Halted && !gdb.frames().empty());
    CHECK(gdb.frames()[0].function == "main");
    w.debugger()->addBreakpoint("SysTick_Handler", GdbSession::Breakpoint::Kind::Code);
    WAIT(gdb.breakpoints().size() == 1);
    w.toggleHalt();
    WAIT(gdb.state() == Session::Halted && gdb.stopBreakpoint() && gdb.frames().size() > 1 && gdb.frames()[0].function == "SysTick_Handler");
    gdb.stepOver();
    WAIT(gdb.state() == Session::Halted && !gdb.frames().empty() && gdb.stopReason() == "end-stepping-range");
    w.grab().save(QString(argv[3]) + "/flash.png");

    std::puts("-- built again meanwhile, and programmed while GDB is halted in it");
    {
        // The same program with another string in it.
        QFile f(elf);
        CHECK(f.open(QIODevice::ReadWrite));
        const QByteArray data = f.readAll();
        const auto at = data.indexOf("JScope_i2i2");
        CHECK(at > 0);
        f.seek(at + 11);
        CHECK(f.write("", 1) == 1); // the same byte, but the file is newer
    }
    w.program();
    CHECK(done());
    WAIT(gdb.state() == Session::Halted && !gdb.frames().empty() && gdb.frames()[0].function == "main");
    CHECK(gdb.breakpoints().size() == 1);
    w.setStopAtMain(false);
    gdb.removeBreakpoint(gdb.breakpoints()[0].number);
    w.program();
    CHECK(done());
    w.showSource(false);
    WAIT(w.status().core == RunControl::State::Running || w.status().core == RunControl::State::Sleeping);
    WAIT(counts());

    if (argc > 4) {
        std::puts("-- a large one, cancelled and then again");
        // Change most of it, compared with what the last run of this test left behind.
        const QString large = temp.path() + "/large.elf";
        CHECK(QFile::copy(argv[4], large));
        {
            const Bytes data = readImage(argv[4]).segments[0].data;
            QFile f(large);
            CHECK(data.size() > 250'000 && f.open(QIODevice::ReadWrite));
            QByteArray all = f.readAll();
            const auto at = all.indexOf(QByteArray(reinterpret_cast<const char *>(&data[10'000]), 64));
            CHECK(at > 0);
            const char change = char(1 + QDateTime::currentSecsSinceEpoch() % 255);
            for (qsizetype i = at; i < at + 240'000; i++)
                all[i] = char(all[i] ^ change);
            f.seek(0);
            CHECK(f.write(all) == all.size());
        }
        CHECK(w.openElf(large));
        w.setChip(*board);
        CHECK(w.setPlotted("g_counter", true));
        QElapsedTimer t;
        t.start();
        w.program();
        QTest::qWait(1800);
        CHECK(w.programming() && w.statusBar()->currentMessage().isEmpty());
        w.grab().save(QString(argv[3]) + "/programming.png");
        w.program();
        CHECK(!done() && w.programError().contains("cancelled"));
        std::printf("      cancelled after %lld ms\n", static_cast<long long>(t.restart()));
        CHECK(w.status().state == LiveSampler::State::Running);
        w.program();
        CHECK(done());
        std::printf("      programmed in %lld ms\n", static_cast<long long>(t.elapsed()));
        WAIT(counts());
        // Stopping the connection halfway ends it cleanly too.
        CHECK(w.openElf(elf));
        w.program();
        QTest::qWait(400);
        w.stop();
        CHECK(done() || w.programError().contains("cancelled"));
        w.program();
        CHECK(done());
        CHECK(w.setPlotted("g_counter", true));
        WAIT(counts());
    }

    std::puts("-- nothing valid in flash, so the boot ROM keeps debuggers out");
    {
        const QString bad = temp.path() + "/bad.elf";
        CHECK(QFile::copy(argv[2], bad));
        const Bytes data = readImage(argv[2]).segments[0].data;
        QFile f(bad);
        CHECK(f.open(QIODevice::ReadWrite));
        QByteArray all = f.readAll();
        const auto at = all.indexOf(QByteArray(reinterpret_cast<const char *>(data.data()), 64));
        CHECK(at > 0);
        all.replace(at, 8, QByteArray(8, char(0xFF))); // the stack and the first instruction
        f.seek(0);
        f.write(all);
        f.close();
        CHECK(w.openElf(bad));
        w.setChip(*board);
        w.program();
        (void)done(); // it cannot start
        w.stop();
        w.start();
        CHECK(QTest::qWaitFor([&] { return w.status().state == LiveSampler::State::Running; }, 5000));
        CHECK(w.status().unlocked);
        std::printf("      %s; %s\n", w.status().unlocked ? "had to ask" : "was let in", qPrintable(w.statusBar()->currentMessage()));
        w.stop();
        CHECK(w.openElf(elf));
        w.program();
        CHECK(done());
        CHECK(w.setPlotted("g_counter", true));
        WAIT(counts());
    }
    w.stop();
    std::printf("%d failures\n", failures);
    return failures != 0;
}
