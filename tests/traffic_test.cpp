// What the bandwidth goes to, and switching parts of it off. Needs the board running the PoC program:
// traffic_test POC_ELF SCREENSHOT_DIR [RTOS_ELF, if that runs instead]
#include "app/main_window.h"
#include "app/memory_panel.h"
#include "app/profile_panel.h"
#include "app/task_panel.h"
#include "app/terminal_panel.h"

#include <QApplication>
#include <QDockWidget>
#include <QLabel>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeWidget>
#include <cmath>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

using T = TrafficPanel;

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv);
    if (argc < 3)
        return std::puts("usage: traffic_test ELF SCREENSHOT_DIR [tasks]"), 2;
    const bool tasks = argc > 3;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("traffic-test");

    MainWindow w;
    w.resize(1500, 900);
    w.show();
    CHECK(w.openElf(argv[1]));
    auto &t = *w.traffic();
    const auto dock = [&](const char *name) { return w.findChild<QDockWidget *>(name); };
    dock("bandwidth")->show();
    const auto print = [&] {
        std::printf("      %s\n", qPrintable(t.note()->text()));
        for (int i = 0; i < T::Uses; i++)
            std::printf("      [%s] %-22s %16s %7s\n", !T::canSwitch(T::Use(i)) ? " " : t.on(T::Use(i)) ? "x" : "-", qPrintable(t.row(T::Use(i))->text(0)),
                        qPrintable(t.row(T::Use(i))->text(1)), qPrintable(t.row(T::Use(i))->text(2)));
    };
    const auto settle = [] { QTest::qWait(2600); }; // two of its rounds, the first of which may be mixed
    CHECK(t.note()->text().startsWith("Not connected"));

    if (tasks) {
        dock("tasks")->show();
        w.start();
        WAIT(w.status().state == probe::LiveSampler::State::Running);
        settle();
        print();
        const double with = w.sampleRate();
        CHECK(t.rate(T::Timeline) > 1000 && t.rate(T::Tasks) > 100 && std::abs(t.rate(T::Timeline) / (4 * with) - 1) < 0.1);
        CHECK(!w.taskHistory().variables().empty());
        CHECK(t.grab().save(QString(argv[2]) + "/bandwidth-tasks.png"));
        t.setOn(T::Timeline, false);
        settle();
        CHECK(t.rate(T::Timeline) == 0 && t.rate(T::Tasks) > 100 && w.taskHistory().variables().empty());
        // The box by the table is the same switch.
        CHECK(!w.tasks()->timeline() && !w.tasks()->summary()->text().contains("CPU load is off")); // by the kernel's own counters
        t.setOn(T::Tasks, false);
        settle();
        print();
        CHECK(t.rate(T::Tasks) == 0);
        t.setOn(T::Timeline, true);
        t.setOn(T::Tasks, true);
        settle();
        CHECK(t.rate(T::Timeline) > 1000 && t.rate(T::Tasks) > 100);
        CHECK(w.tasks()->timeline() && w.tasks()->summary()->text().contains("% busy"));
        w.tasks()->setTimeline(false);
        CHECK(!t.on(T::Timeline) && t.row(T::Timeline)->checkState(0) == Qt::Unchecked);
        w.tasks()->setTimeline(true);
        CHECK(t.on(T::Timeline));
        w.stop();
        std::printf("%d failure(s)\n", failures);
        return failures != 0;
    }

    CHECK(w.setPlotted("g_counter", true) && w.setPlotted("g_sine", true));
    w.start();
    WAIT(w.status().state == probe::LiveSampler::State::Running && w.history().end() > 3000);
    settle();
    print();
    const double alone = w.sampleRate();
    CHECK(alone > 1000 && std::abs(t.rate(T::Plot) / (8 * alone) - 1) < 0.1);
    CHECK(t.rate(T::Profile) == 0 && t.rate(T::Memory) == 0 && t.rate(T::Values) > 0 && t.rate(T::Other) > 4 * alone * 0.9);
    CHECK(t.row(T::Profile)->text(1) == "not in use");

    std::puts("-- more to read");
    dock("profile")->show();
    w.showMemory("0x20000000");
    w.memory()->setUpdating(true);
    settle();
    print();
    const double with = w.sampleRate();
    CHECK(t.rate(T::Profile) > 1000 && t.rate(T::Memory) > 200 && with < alone);
    CHECK(t.grab().save(QString(argv[2]) + "/bandwidth.png") && w.grab().save(QString(argv[2]) + "/bandwidth-window.png"));

    std::puts("-- switched off with the mouse, though it is still open");
    auto *row = t.row(T::Profile);
    const QRect at = t.tree()->visualItemRect(row);
    QTest::mouseClick(t.tree()->viewport(), Qt::LeftButton, {}, {at.left() + 10, at.center().y()});
    CHECK(!t.on(T::Profile) && row->checkState(0) == Qt::Unchecked);
    t.setOn(T::Memory, false);
    settle();
    print();
    CHECK(t.rate(T::Profile) == 0 && t.rate(T::Memory) == 0 && row->text(1).startsWith("off, was "));
    std::printf("      %.0f samples/s, %.0f with the rest, %.0f without it again\n", alone, with, w.sampleRate());
    CHECK(w.sampleRate() > with * 1.1 && w.sampleRate() > alone * 0.9);

    std::puts("-- without the plot, the values still change");
    t.setOn(T::Profile, true);
    t.setOn(T::Plot, false);
    settle();
    const auto end = w.history().end();
    CHECK(t.rate(T::Plot) == 0 && t.rate(T::Profile) > 1000 && std::isnan(w.history().value(0, end - 1)));
    t.setOn(T::Profile, false);
    settle();
    print();
    CHECK(t.rate(T::Plot) == 0 && t.rate(T::Profile) == 0 && t.rate(T::Values) > 0);
    t.setOn(T::Values, false);
    settle();
    CHECK(t.rate(T::Values) == 0);

    std::puts("-- all of it back");
    for (int i = 0; i < T::Uses; i++)
        t.setOn(T::Use(i), true);
    settle();
    print();
    CHECK(t.rate(T::Plot) > 1000 && t.rate(T::Profile) > 1000 && t.rate(T::Memory) > 200 && t.rate(T::Values) > 0);
    CHECK(!std::isnan(w.history().value(0, w.history().end() - 1)));

    std::puts("-- a stream, and text");
    CHECK(w.setStream("audio_in"));
    dock("terminal")->show();
    settle();
    print();
    CHECK(std::abs(t.rate(T::Stream) / (4 * 48000) - 1) < 0.1);
    CHECK(t.rate(T::Terminal) > 20);
    t.setOn(T::Stream, false);
    t.setOn(T::Terminal, false);
    settle();
    CHECK(t.rate(T::Stream) == 0 && t.rate(T::Terminal) == 0 && w.status().stream == probe::LiveSampler::Status::Stream::Off);
    CHECK(w.terminal()->note()->text().contains("Bandwidth"));
    t.setOn(T::Stream, true);
    t.setOn(T::Terminal, true);
    settle();
    CHECK(t.rate(T::Stream) > 20000 && t.rate(T::Terminal) > 20 && w.terminal()->note()->text().isEmpty());

    std::puts("-- halted, and disconnected");
    w.toggleHalt();
    WAIT(w.status().core == probe::RunControl::State::Halted);
    settle();
    CHECK(t.rate(T::Plot) == 0 && t.rate(T::Profile) == 0);
    w.stop();
    CHECK(QTest::qWaitFor([&] { return t.note()->text().startsWith("Not connected"); }, 3000));
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
