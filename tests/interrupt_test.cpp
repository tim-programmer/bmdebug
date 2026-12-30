// The share of interrupts among the tasks, on the board running poc/events: interrupt_test EVENTS_ELF SCREENSHOT_DIR
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/task_load.h"
#include "app/task_panel.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeView>
#include <cmath>
#include <cstdio>

using namespace probe;
static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv);
    if (argc < 3)
        return std::puts("usage: interrupt_test EVENTS_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("interrupt-test");

    const Program program = readProgram(argv[1]);
    MainWindow w;
    w.resize(1500, 900);
    w.show();
    CHECK(w.openElf(argv[1]));
    w.start();
    WAIT(w.status().state == LiveSampler::State::Running && w.tasks()->summary()->text().contains("busy"));
    const auto read = [&](const char *name) {
        uint32_t value = 0;
        w.sampler().call([&](Memory &m, RunControl &) { value = m.read32(program.find(name)->address); });
        return value;
    };
    const auto write = [&](const char *name, uint32_t value) { w.sampler().call([&](Memory &m, RunControl &) { m.write32(program.find(name)->address, value); }); };
    const auto shares = [&] { // over the last two seconds
        QTest::qWait(2500);
        const double end = w.taskHistory().time(w.taskHistory().end() - 1);
        return taskLoad(w.taskHistory(), end - 2, end);
    };
    const auto idle = [&] {
        const auto *m = w.tasks()->table()->model();
        double share = 0;
        for (int row = 0; row < m->rowCount(); row++)
            if (m->index(row, 0).data().toString() == "IDLE")
                share = m->index(row, TaskModel::Load).data(TaskModel::SortRole).toDouble();
        return share;
    };
    const auto named = [&](const char *name) {
        const auto *m = w.tasks()->table()->model();
        for (int row = 0; row < m->rowCount(); row++)
            if (m->index(row, 0).data().toString() == name)
                return true;
        return false;
    };
    const uint32_t hz = read("g_timer_hz"), length = read("g_timer_length");
    double clock = 0;
    w.sampler().call([&](Memory &m, RunControl &) { // the handler waits by the cycle counter
        QElapsedTimer t;
        t.start();
        const uint32_t from = m.read32(0xE0001004);
        QTest::qSleep(500);
        clock = double(m.read32(0xE0001004) - from) / (double(t.nsecsElapsed()) / 1e9);
    });
    std::printf("      core at %.2f MHz, timer at %u Hz, %u cycles in each\n", clock / 1e6, hz, length);
    CHECK(clock > 1e6);

    std::puts("-- off, they count for the tasks");
    auto load = shares();
    CHECK(!w.tasks()->interrupts() && interruptLoad(load) == 0 && !named("(interrupts)"));
    const double idleBefore = idle(), rateBefore = w.sampleRate();

    std::puts("-- on, the share is what the program spends in them");
    w.tasks()->setInterrupts(true);
    // The rest of the handler costs the same each time, so differences tell what the known part adds.
    struct Point { double known, seen, idle; };
    std::vector<Point> points;
    for (const double part : {0.0, 0.05, 0.1}) {
        const auto cycles = uint32_t(part * clock / hz);
        write("g_timer_length", cycles);
        const auto from = read("g_timer_count");
        QElapsedTimer t;
        t.start();
        load = shares();
        const double rate = double(read("g_timer_count") - from) / (double(t.nsecsElapsed()) / 1e9);
        points.push_back({rate * cycles / clock, interruptLoad(load), idle()});
        std::printf("      %5u cycles, %.0f times a second: %.2f%% known, %.2f%% seen; IDLE %.2f%%\n", cycles, rate, 100 * points.back().known,
                    100 * points.back().seen, 100 * points.back().idle);
    }
    for (size_t i = 1; i < points.size(); i++)
        CHECK(points[i].known > 0.03 && std::abs((points[i].seen - points[0].seen) - points[i].known) < 0.01);
    std::printf("      IDLE before: %.2f%%; %.0f samples/s before, %.0f with them\n", 100 * idleBefore, rateBefore, w.sampleRate());
    CHECK(points.back().idle < points.front().idle - 0.03);
    CHECK(named("(interrupts)"));
    std::puts("-- each one, by name");
    double each = 0;
    const auto *m = w.tasks()->table()->model();
    for (int row = 0; row < m->rowCount(); row++)
        if (const QString name = m->index(row, 0).data().toString(); name.startsWith("    ") || name == "(interrupts)") {
            const double share = m->index(row, TaskModel::Load).data(TaskModel::SortRole).toDouble();
            std::printf("      %-20s %6.2f%%  %s\n", qPrintable(name), 100 * share, qPrintable(m->index(row, 0).data(Qt::ToolTipRole).toString()));
            each += name.startsWith("    ") ? share : -share;
        }
    CHECK(std::abs(each) < 1e-9 && named("    SysTick"));
    CHECK(!w.findChild<PlotWidget *>()->tasks().empty() && w.findChild<PlotWidget *>()->tasks().size() > 3 && isInterrupt(w.findChild<PlotWidget *>()->tasks()[1].id));
    w.plot()->setSpan(0.02);
    QTest::qWait(400);
    w.grab().save(QString(argv[2]) + "/interrupts.png");

    std::puts("-- off again");
    write("g_timer_length", length);
    w.tasks()->setInterrupts(false);
    QTest::qWait(1800);
    CHECK(!named("(interrupts)"));
    w.stop();
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
