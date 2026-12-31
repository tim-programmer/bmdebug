// Somebody's own GDB, through "Serve GDB": tasks as threads, and "load" into flash. Needs the board.
// Usage: serve_test threads RTOS_ELF, which has to run already
//        serve_test flash POC_FLASH_ELF OTHER_FLASH_ELF CHIP, which overwrites the start of the flash!
#include "app/log_panel.h"
#include "app/main_window.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QRegularExpression>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
#include <cstdio>

using State = probe::LiveSampler::State;
static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

static QString gdb(const QString &elf, uint16_t port, const QStringList &commands)
{
    QStringList args{"-nx", "-batch", elf, "-ex", "set pagination off", "-ex", "set width 0", "-ex", QString("target remote :%1").arg(port)};
    for (const QString &c : commands)
        args << "-ex" << c;
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start("arm-none-eabi-gdb", args);
    CHECK(QTest::qWaitFor([&] { return p.state() == QProcess::NotRunning; }, 60000));
    if (p.state() != QProcess::NotRunning) {
        p.kill();
        p.waitForFinished();
    }
    QString text = QString::fromUtf8(p.readAll());
    // Where GDB does not find its own Python and Guile files, it says so again and again.
    if (const auto head = text.indexOf("Suggest passing", text.indexOf("Guile support")); head >= 0)
        text.remove(0, text.indexOf('\n', head));
    text.truncate(text.indexOf("Error in function") >= 0 ? text.indexOf("Error in function") : text.size());
    text.remove(QRegularExpression("Python Exception [^\\n]*\\n"));
    std::printf("%s\n", qPrintable(text.section("\n", 0).replace("\n", "\n      | ")));
    return text;
}

static bool counts(MainWindow &w)
{
    return QTest::qWaitFor([&] {
        const auto from = w.history().end();
        QTest::qWait(400);
        const auto &h = w.history();
        return h.end() > from + 20 && h.value(0, h.end() - 1) > h.value(0, from);
    }, 5000);
}

static int logged(MainWindow &w, const char *what)
{
    QTest::qWait(300); // for the window to collect it
    return int(w.findChild<LogPanel *>()->report().count(QString(what)));
}

static void testThreads(MainWindow &w, uint16_t port, const QString &elf)
{
    CHECK(w.setPlotted("xTickCount", true));
    const QString all = gdb(elf, port, {"info threads", "thread apply all bt 4", "thread find sleeper", "thread find worker", "break brief", "continue", "info threads", "bt",
                                        "delete", "stepi", "stepi", "next", "bt"});
    const auto has = [](const QString &text, const QString &pattern) { return text.contains(QRegularExpression(pattern)); };
    CHECK(has(all, "\"worker\" \\((blocked|ready|running), priority 1"));
    CHECK(has(all, "\"stopped\" \\(suspended, priority 2"));
    CHECK(has(all, "\\* \\d+ +Thread \\d+ \"[^\"]+\" \\(running"));
    CHECK(has(all, "\"wanter\"[^\\n]*waits for"));
    CHECK(!all.contains("unavailable") && !all.contains("Cannot") && !all.contains("rror") && !all.contains("SIG"));
    // Each waiting task has its own stack, down to its function.
    int stacks = 0;
    for (const char *task : {"sleeper", "receiver", "signalled", "events", "holder", "stopped"})
        stacks += has(all, QString("\\(Thread \\d+ \"%1\"[^\\n]*\\n(#[^\\n]*\\n)*#[1-9] [^\\n]*\\b%1 \\(").arg(task));
    CHECK(stacks == 6);
    CHECK(all.contains("hit Breakpoint 1, brief") && has(all, "\\* \\d+ +Thread \\d+ \"brief\" \\(running"));
    CHECK(counts(w));

    // Through the kernel's switch from one task to the next.
    QStringList steps{"break vTaskSwitchContext", "continue", "delete", "thread"};
    for (int i = 0; i < 54; i++) // past where it names the next task
        steps << "stepi";
    steps << "thread" << "info threads";
    const QString through = gdb(elf, port, steps);
    const auto shown = QRegularExpression("Current thread is (\\d+)").globalMatch(through);
    QStringList threads;
    for (auto it = shown; it.hasNext();)
        threads << it.next().captured(1);
    CHECK(threads.size() == 2 && threads[0] == threads[1] && through.contains("PendSV_Handler") && !through.contains("SIG"));

    const auto numberOf = [&](const char *task) { return QRegularExpression(QString("Thread (\\d+) has target name '%1'").arg(task)).match(all).captured(1); };
    // GDB numbers them anew each time, and the one that the kernel was just moving from list to list comes last.
    const auto addressOf = [&](const char *task) { return QRegularExpression(QString("Thread (\\d+) \"%1\"").arg(task)).match(all).captured(1); };
    // Out of a loop of 27,000 instructions, while other tasks run it too.
    QElapsedTimer t;
    t.start();
    // GDB would step through all of it if it came from the line before, as the function is inlined.
    const QString loop = gdb(elf, port, {"break main.c:33", "disable 1.1", "continue", "delete", "echo before\\n", "next", "thread"});
    std::printf("      %.1f s\n", double(t.elapsed()) / 1e3);
    CHECK(t.elapsed() < 6000 && has(loop.section("before", 1), "\\n34\\t(.|\\n)*Current thread is \\d+ \\(Thread " + addressOf("worker") + "\\)"));

    // One that waits can be looked at, but its registers not changed. It can also be waited for.
    // GDB can come while another task or the tick has interrupted "worker". It leaves an inlined function by steps, and those
    // only the running task can do, and out of the tick it gets elsewhere. So then try again.
    QString one;
    for (int i = 0; i < 5; i++) {
        one = gdb(elf, port, {"thread", "thread " + numberOf("sleeper"), "set var $r0 = 5", "thread " + numberOf("worker"), "echo now finish\\n", "finish", "thread"});
        const QString before = one.section("now finish", 0, 0);
        const QString frame = "Switching to thread " + numberOf("worker") + " [^\\n]*\\n#0 +(0x[0-9a-f]+ in )?";
        if (has(before, frame + "vPortYield \\(") || (has(before, "Current thread is " + numberOf("worker") + " ") && has(before, frame + "(burn|worker) \\(")))
            break;
        std::printf("      interrupted, so again\n");
    }
    CHECK(one.contains("Could not write register"));
    // Usually it waits in there, but it can have been the one that ran.
    CHECK(has(one.section("now finish", 1), "\\n(Run till exit[^\\n]*\\n)?(0x[0-9a-f]+ in )?(xTaskDelayUntil|worker|burn) \\((.|\\n)*Current thread is " + numberOf("worker") + " "));
    // On its own, as the program is in RAM and does not start again after this.
    const QString reset = gdb(elf, port, {"info threads", "echo now reset\\n", "monitor reset", "info threads"});
    CHECK(reset.section("now reset", 0, 0).contains("\"worker\""));
    CHECK(has(reset.section("now reset", 1), "\\* \\d+ +Thread <?main|\\* \\d+ +Thread 1\\b|Remote target") && !reset.section("now reset", 1).contains("\"worker\""));
}

static void testFlash(MainWindow &w, uint16_t port, const QString &elf, const QString &other)
{
    CHECK(w.setPlotted("g_counter", true));
    const QString first = gdb(other, port, {"info mem", "load", "x/2xw 0"});
    CHECK(first.contains("flash blocksize") && first.contains("Transfer rate"));
    CHECK(w.status().programMismatch);
    const QString text = gdb(elf, port, {"load", "compare-sections", "break main", "continue", "info breakpoints", "stepi", "load", "continue"});
    CHECK(text.count("Transfer rate") == 2 && logged(w, "Programmed and checked") == 2 && logged(w, "nothing was written") == 1);
    CHECK(text.count("MIS-MATCHED") == 0 && text.count("matched") > 1);
    CHECK(text.count("Breakpoint 1, main") == 2);
    CHECK(QTest::qWaitFor([&] { return !w.status().programMismatch; }, 1000));
    CHECK(counts(w));
    // Resets, and comes up by itself.
    gdb(elf, port, {"monitor reset", "maintenance flush register-cache", "info registers pc"});
    CHECK(counts(w));
    const QString no = gdb(elf, port, {"flash-erase"});
    CHECK(logged(w, "does not erase flash without writing") == 1 && !no.contains("rased"));
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv);
    if (argc < 3)
        return std::puts("usage: serve_test threads RTOS_ELF | flash POC_FLASH_ELF OTHER_FLASH_ELF CHIP"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("serve-test");
    const bool flash = argc > 4 && !strcmp(argv[1], "flash");
    MainWindow w;
    w.show();
    CHECK(w.openElf(argv[2]));
    if (flash) {
        std::optional<Chip> board;
        for (const QString &pack : findPacks())
            for (const Chip &c : chipsIn(pack))
                if (!board && c.name.startsWith(argv[4]))
                    board = c;
        CHECK(board.has_value());
        if (board)
            w.setChip(*board);
    }
    const uint16_t port = w.serveGdb(true, 0);
    CHECK(port);
    w.start();
    CHECK(QTest::qWaitFor([&] { return w.status().state == State::Running; }, 5000));
    flash ? testFlash(w, port, argv[2], argv[3]) : testThreads(w, port, argv[2]);
    w.stop();
    std::printf("%d failures\n", failures);
    return failures != 0;
}
