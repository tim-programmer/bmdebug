// The tasks of a real FreeRTOS, against the board running poc/rtos. First without a window.
// Usage: rtos_test RTOS_ELF SCREENSHOT_DIR [minimal]
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/task_load.h"
#include "app/task_panel.h"
#include "probe/connection.h"
#include "probe/rtos.h"
#include "probe/watcher.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QDockWidget>
#include <QLabel>
#include <QSettings>
#include <QStandardPaths>
#include <QTest>
#include <QTreeView>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <thread>

using namespace probe;
using State = RtosTask::State;
using Clock = std::chrono::steady_clock;

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

static const char *text(State s)
{
    static const char *const names[] = {"running", "ready", "blocked", "suspended", "deleted"};
    return names[int(s)];
}

#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 4000))

static QModelIndex cell(MainWindow &w, const QString &task, int column)
{
    const auto *m = w.tasks()->table()->model();
    for (int row = 0; row < m->rowCount(); row++)
        if (m->index(row, 0).data().toString() == task)
            return m->index(row, column);
    return {};
}

static void testWindow(const QString &elf, const QString &shots, bool minimal)
{
    MainWindow w;
    w.resize(1300, 900);
    w.show();
    auto *dock = w.findChild<QDockWidget *>("tasks");
    CHECK(dock->isHidden() && !dock->toggleViewAction()->isVisible());
    CHECK(w.openElf(elf));
    CHECK(!dock->isHidden() && dock->toggleViewAction()->isVisible());
    w.start();
    QElapsedTimer t;
    t.start();
    const auto complete = [&] { return w.tasks()->summary()->text().contains(" tasks, tick "); };
    WAIT(complete());
    std::printf("      all tasks found after %lld ms\n", static_cast<long long>(t.elapsed()));
    std::printf("      %s\n", qPrintable(w.tasks()->summary()->text()));
    WAIT(cell(w, "receiver", TaskModel::WaitingFor).data().toString() == "data in queue g_commands");
    CHECK(cell(w, "holder", TaskModel::Priority).data().toString() == "5 (own 2)");
    CHECK(cell(w, "stopped", TaskModel::State).data().toString() == "suspended");
    WAIT(w.tasks()->hints()->text().contains("HIGH_ADDRESS") == minimal && w.tasks()->hints()->isHidden() == !minimal);
    if (!minimal)
        WAIT(cell(w, "deep", TaskModel::StackPeak).data().toString() == "528 of 1,024");

    // The timeline works with nothing plotted.
    auto *plot = w.findChild<PlotWidget *>();
    const auto rowNames = [&] {
        QStringList names;
        for (const auto &r : plot->tasks())
            names << r.name;
        return names;
    };
    CHECK(w.taskHistory().variables().size() == 1);
    WAIT(rowNames().contains("worker") && rowNames().contains("quick") && rowNames().contains("busy"));
    CHECK(!plot->tasks().empty() && plot->tasks().back().name == "IDLE" && plot->tasks().back().idle);
    CHECK(!rowNames().contains("stopped"));
    WAIT(cell(w, "worker", TaskModel::Load).data().toString().endsWith("%"));
    WAIT(w.tasks()->summary()->text().contains("% busy"));
    std::printf("      rows: %s\n", qPrintable(rowNames().join(", ")));

    // The load against what FreeRTOS counts, over the same time.
    double countedWorker = 0, countedQuick = 0;
    if (!minimal) {
        CHECK(w.setPlotted("g_worker_cycles", true) && w.setPlotted("g_quick_cycles", true));
        QTest::qWait(500);
        const uint64_t from = w.history().end();
        QTest::qWait(6000);
        const History &h = w.history();
        const uint64_t to = h.end() - 1;
        const double t0 = h.time(from), t1 = h.time(to);
        const auto load = taskLoad(w.taskHistory(), t0, t1);
        double sum = 0;
        for (const auto &[id, share] : load)
            sum += share;
        CHECK(std::abs(sum - 1) < 1e-9);
        for (size_t c = 0; c < 2; c++) {
            const QString name = c ? "quick" : "worker";
            const double counted = (h.value(c, to) - h.value(c, from)) / (t1 - t0) / w.status().coreHz;
            (c ? countedQuick : countedWorker) = counted;
            double sampled = 0;
            for (const auto &r : plot->tasks())
                if (r.name == name && load.contains(r.id))
                    sampled = load.at(r.id);
            std::printf("      %s: %.2f%% sampled, %.2f%% by FreeRTOS\n", qPrintable(name), 100 * sampled, 100 * counted);
            CHECK(counted > 0.02 && std::abs(sampled - counted) < 0.01);
        }
        plot->setSpan(0.05);
        QTest::qWait(300);
        w.grab().save(shots + "/timeline.png");
        plot->setSpan(1);
        CHECK(w.setPlotted("g_worker_cycles", false) && w.setPlotted("g_quick_cycles", false));
    }

    // Ending a halt leaves a gap that counts for nobody.
    w.toggleHalt();
    WAIT(w.status().core == RunControl::State::Halted);
    QTest::qWait(1000);
    w.toggleHalt();
    WAIT(w.status().core != RunControl::State::Halted);
    QTest::qWait(300);
    {
        const double end = w.taskHistory().time(w.taskHistory().end() - 1);
        double most = 0;
        for (const auto &[id, share] : taskLoad(w.taskHistory(), end - 1.4, end))
            for (const auto &r : plot->tasks())
                if (r.id == id && r.name != "busy")
                    most = std::max(most, share);
        std::printf("      most of any but busy, across a halt: %.1f%%\n", 100 * most);
        CHECK(most < 0.4);
    }

    // What it costs the plots.
    CHECK(w.setPlotted("g_busy", true) && w.setPlotted("g_created", true));
    QTest::qWait(500);
    struct Run { double rate, gap; };
    const auto sample = [&] {
        const uint64_t from = w.history().end();
        QTest::qWait(4000);
        const History &h = w.history();
        const uint64_t a = std::max(h.begin(), from), b = h.end();
        double gap = 0;
        for (uint64_t i = a + 1; i < b; i++)
            gap = std::max(gap, h.time(i) - h.time(i - 1));
        const double step = (h.time(b - 1) - h.time(a)) / double(b - 1 - a);
        return Run{1 / step, gap / step};
    };
    const Run timeline = sample();
    w.tasks()->setTimeline(false);
    CHECK(w.taskHistory().variables().empty());
    QTest::qWait(500);
    CHECK(w.tasks()->table()->isColumnHidden(TaskModel::Number) == minimal);
    if (minimal) {
        CHECK(cell(w, "worker", TaskModel::Load).data().toString().isEmpty() && w.tasks()->summary()->text().contains("CPU load is off"));
    } else { // then the kernel's own counters tell
        QTest::qWait(3000);
        const double worker = cell(w, "worker", TaskModel::Load).data(TaskModel::SortRole).toDouble(), quick = cell(w, "quick", TaskModel::Load).data(TaskModel::SortRole).toDouble();
        std::printf("      by the counters: worker %.2f%%, quick %.2f%%, %s\n", 100 * worker, 100 * quick, qPrintable(w.tasks()->summary()->text()));
        CHECK(countedWorker > 0 && std::abs(worker - countedWorker) < 0.01 && std::abs(quick - countedQuick) < 0.01);
        CHECK(w.tasks()->summary()->text().contains("% busy"));
    }
    const Run with = sample();
    // How often the table changes, by a number that always does.
    int changes = 0;
    QString last = w.tasks()->summary()->text();
    for (t.restart(); t.elapsed() < 3000; QTest::qWait(5))
        if (const QString now = w.tasks()->summary()->text(); std::exchange(last, now) != now)
            changes++;
    w.tasks()->setTimeline(true);
    QTest::qWait(1500);
    w.grab().save(shots + (minimal ? "/tasks-minimal.png" : "/tasks.png"));

    // The selection stays with its task while others come and go.
    auto *table = w.tasks()->table();
    table->setCurrentIndex(cell(w, "mailbox", 0));
    QTest::qWait(1500);
    CHECK(table->currentIndex().siblingAtColumn(0).data().toString() == "mailbox");
    dock->close();
    QTest::qWait(300);
    const Run without = sample();
    for (const auto &[name, r] : {std::pair("with timeline", timeline), {"tasks shown", with}, {"tasks hidden", without}})
        std::printf("      %s: %.0f samples/s, longest gap %.1f samples\n", name, r.rate, r.gap);
    std::printf("      the table changed %.1f times a second\n", changes / 3.0);
    CHECK(with.rate > 0.85 * without.rate && with.gap < 4.5);
    CHECK(changes >= 4);

    CHECK(w.taskHistory().variables().empty()); // hidden, it costs nothing

    // Closed, it stays closed; halted, it still works.
    CHECK(w.openElf(elf) && dock->isHidden());
    dock->toggleViewAction()->trigger();
    CHECK(w.openElf(elf) && !dock->isHidden());
    w.start();
    WAIT(w.status().state == LiveSampler::State::Running);
    WAIT(complete());
    w.toggleHalt();
    WAIT(w.status().core == RunControl::State::Halted);
    QTest::qWait(2000); // one that has just ended is still there the first time, and gone the next, up to 1.4 s later
    const QString held = w.tasks()->summary()->text();
    CHECK(complete());
    QTest::qWait(1200);
    std::printf("      held: %s, now: %s\n", qPrintable(held), qPrintable(w.tasks()->summary()->text()));
    CHECK(w.tasks()->summary()->text() == held);
    w.toggleHalt();
    WAIT(w.tasks()->summary()->text() != held);
    w.stop();
    QTest::qWait(300);
    CHECK(cell(w, "mailbox", 0).data(Qt::ForegroundRole).isValid()); // grey
}

// Where tasks wait, by GDB.
static void testStacks(const QString &elf, const QString &shots, bool minimal)
{
    using Session = GdbSession::State;
    MainWindow w;
    w.resize(1500, 950);
    w.show();
    CHECK(w.openElf(elf));
    w.start();
    WAIT(w.tasks()->summary()->text().contains(" tasks, tick "));
    auto &gdb = w.debugger()->gdb();
    QString said;
    QObject::connect(w.debugger(), &Debugger::message, [&](const QString &m) { said = m; std::printf("      message: %s\n", qPrintable(m)); });
    const auto ask = [&](const QString &task) { emit w.tasks()->table()->activated(cell(w, task, 0)); };
    const auto place = [&] {
        const auto &f = gdb.frames();
        return size_t(gdb.currentFrame()) < f.size() ? f[size_t(gdb.currentFrame())] : GdbSession::Frame{};
    };

    // Not while it runs. The first one after a halt also brings up GDB and the source.
    ask("receiver");
    QTest::qWait(200);
    CHECK(gdb.state() != Session::Halted && gdb.shownTask().isEmpty());
    w.toggleHalt();
    WAIT(w.status().core == RunControl::State::Halted);
    QTest::qWait(700);
    ask("receiver");
    WAIT(gdb.shownTask() == "receiver" && place().function == "receiver");
    gdb.showCore();
    WAIT(gdb.shownTask().isEmpty() && !gdb.frames().empty());
    QTest::qWait(200);
    const auto before = gdb.frames();
    CHECK(w.debugger()->taskBar()->isHidden());

    double slowest = 0;
    for (const auto &[task, function] : std::initializer_list<std::pair<const char *, const char *>>{
             {"receiver", "receiver"}, {"sender", "sender"}, {"mailbox", "mailbox"}, {"signalled", "signalled"},
             {"notified", "notified"}, {"events", "events"}, {"sleeper", "sleeper"}, {"stopped", "stopped"},
             {"holder", "holder"}, {"wanter", "wanter"}, {"deep", "deep"}, {"churn", "churn"}, {"filter", "settle"}}) {
        QElapsedTimer t;
        t.start();
        ask(task);
        // The core can happen to have stopped in this very task. Then nothing is saved, and it shows the core itself.
        if (std::any_of(before.begin(), before.end(), [&](const auto &f) { return f.function == function; })) {
            QTest::qWait(500);
            std::printf("      %s was running\n", task);
            CHECK(gdb.shownTask().isEmpty() && w.debugger()->taskBar()->isHidden() && gdb.frames().size() == before.size()
                  && gdb.frames()[0].address == before[0].address);
            continue;
        }
        CHECK(QTest::qWaitFor([&] { return gdb.shownTask() == task && place().function == function && place().line > 0; }, 4000));
        slowest = std::max(slowest, double(t.nsecsElapsed()) / 1e6);
        QStringList calls;
        for (const auto &f : gdb.frames())
            calls << f.function;
        std::printf("      %s: %s\n", task, qPrintable(calls.join(" < ")));
        CHECK(!calls.contains("??") && calls.size() < 12 && w.debugger()->taskBar()->isVisible());
    }
    std::printf("      slowest %.0f ms\n", slowest);
    // The last one keeps a number in the FPU.
    const auto local = [&](const char *name) {
        for (const auto &v : gdb.locals())
            if (v.name == name)
                return v.value;
        return QString();
    };
    WAIT(!local("held").isEmpty());
    for (const auto &v : gdb.locals())
        std::printf("      %s = %s\n", qPrintable(v.name), qPrintable(v.value));
    CHECK(local("held") == "7.5");
    QTest::qWait(200);
    w.grab().save(shots + (minimal ? "/taskstack-minimal.png" : "/taskstack.png"));

    // And back: the core is where it was, steps, and goes on.
    gdb.showCore();
    // The frames follow a moment after the name of the task is gone.
    WAIT(gdb.shownTask().isEmpty() && gdb.frames().size() == before.size() && gdb.frames()[0].address == before[0].address
         && gdb.frames().back().address == before.back().address);
    ask("deep");
    WAIT(gdb.shownTask() == "deep");
    gdb.stepInstruction();
    WAIT(gdb.state() == Session::Halted && gdb.shownTask().isEmpty() && !gdb.frames().empty() && gdb.frames()[0].address != before[0].address);
    ask("worker");
    QTest::qWait(300);
    const auto value = [&](const char *name) {
        QString v;
        gdb.evaluate(name, [&](const QString &x) { v = x; });
        CHECK(QTest::qWaitFor([&] { return !v.isEmpty(); }, 2000));
        return v.toULongLong();
    };
    const auto busy = value("g_busy"), created = value("g_created");
    gdb.resume();
    WAIT(gdb.state() == Session::Running);
    QTest::qWait(1500);
    w.toggleHalt();
    WAIT(gdb.state() == Session::Halted && !gdb.frames().empty());
    CHECK(value("g_busy") > busy && value("g_created") > created + 5 && !gdb.faulted());
    // A breakpoint works right after looking at another task.
    ask("sender");
    WAIT(gdb.shownTask() == "sender");
    w.debugger()->addBreakpoint("brief", GdbSession::Breakpoint::Kind::Code);
    WAIT(gdb.breakpoints().size() == 1);
    gdb.resume();
    WAIT(gdb.state() == Session::Halted && gdb.stopBreakpoint() && !gdb.frames().empty() && gdb.frames()[0].function == "brief");
    w.stop();
    QTest::qWait(300);
}

// With 16-bit ticks the count wraps after 65.5 s. The table must not take that for a reset.
static void testWrap(const QString &elf)
{
    MainWindow w;
    w.show();
    CHECK(w.openElf(elf));
    w.start();
    const auto summary = [&] { return w.tasks()->summary()->text(); };
    const auto tick = [&] { return summary().section("tick ", 1).section(' ', 0, 0).remove(',').toUInt(); };
    WAIT(summary().contains(" tasks, tick "));
    std::printf("      %s\n", qPrintable(summary()));
    const int rows = w.tasks()->table()->model()->rowCount();
    uint32_t last = tick(), most = last;
    size_t fewer = 0, wraps = 0;
    QElapsedTimer t;
    for (t.start(); t.elapsed() < 70'000 && !(wraps && tick() > 1500);) {
        QTest::qWait(50);
        const uint32_t now = tick();
        wraps += now < last;
        last = now;
        most = std::max(most, now);
        fewer += w.tasks()->table()->model()->rowCount() < rows - 1; // one of them comes and goes
    }
    std::printf("      wrapped after %u, %zu times with fewer tasks; %s\n", most, fewer, qPrintable(summary()));
    // The table follows every half a second, in which the count goes up by about 2,000.
    CHECK(wraps == 1 && most > 62'000 && most < 65'536 && fewer == 0 && rows > 8);
}

// The other kernels, with programs that are much alike.
struct Kernel {
    const char *name, *idle; // what the row is called for when there is nothing to do
    bool idleIsTask;
    const char *first, *raised;                    // the row at the top, and the priority of the holder
    std::vector<std::pair<const char *, const char *>> waits, states;
    const char *prefix = ""; // of the function that a thread runs
    int late = 0; // ticks that can be left too many. FreeRTOS keeps the time when one ends, and the count is read first
};
static const std::map<std::string, Kernel> kKernels = {
    {"threadx", {"ThreadX", "(idle)", false, "System Timer Thread", "3 (own 12)",
                 {{"sender", "space in queue full"}, {"signalled", "semaphore signal"}, {"events", "event flags events (0x5)"}, {"hungry", "memory of heap"},
                  {"blocked", "a block of blocks"}, {"wanter", "mutex lock, held by holder"}},
                 {{"stopped", "suspended"}, {"finished", "deleted"}}}},
    {"rtx", {"RTX5", "osRtxIdle", true, "holder", "48 (own 16)",
             {{"sender", "space in queue full"}, {"signalled", "semaphore signal"}, {"signalled2", "semaphore signal"}, {"events", "event flags events (0x5)"},
              {"flags", "thread flags (0x6)"}, {"blocked", "memory pool blocks"}, {"wanter", "mutex lock, held by holder"}, {"joiner", "the end of joined"}},
             {{"stopped", "suspended"}}}},
    {"cmsis", {"FreeRTOS", "IDLE", true, "Tmr Svc", "47 (own 15)", // one less than in CMSIS
               {{"sender", "space in queue g_full"}, {"signalled", "binary semaphore g_signal"}, {"signalled2", "binary semaphore g_signal"},
                {"events", "event group g_events"}, {"flags", "notification"}, {"blocked", "a block of g_blocks"},
                {"wanter", "recursive mutex g_lock, held by holder"}},
               {{"stopped", "suspended"}}, "", 600}}, // 0.15 seconds, as the core runs at four times what the program thinks
    {"zephyr", {"Zephyr", "idle", true, "wanter", "-2 (own 13)",
                {{"sender", "space in queue full"}, {"signalled", "semaphore signal"}, {"inside", "semaphore device_data.ready[1]"},
                 {"events", "events happened (0x5)"}, {"ordered", "data in fifo orders"}, {"condition", "condition changed"},
                 {"blocked", "a block of blocks"}, {"hungry", "memory of heap"}, {"poller", "k_poll()"}, {"wanter", "mutex lock, held by holder"},
                 {"joiner", "the end of joined"}},
                {{"stopped", "suspended"}}, "run_"}},
};

static void testKernel(const QString &elf, const QString &shots, const std::string &which)
{
    const Kernel &kernel = kKernels.at(which);
    using Session = GdbSession::State;
    MainWindow w;
    w.resize(1500, 950);
    w.show();
    CHECK(w.openElf(elf));
    w.start();
    const auto summary = [&] { return w.tasks()->summary()->text(); };
    const auto text = [&](const char *task, int column) { return cell(w, task, column).data().toString(); };
    WAIT(summary().startsWith(QString(kernel.name) + ", ") && summary().contains(" tasks, tick "));
    std::printf("      %s\n", qPrintable(summary()));
    // One comes and goes all the time. The table should not look unfinished because of that.
    int sure = 0;
    for (int i = 0; i < 100; i++, QTest::qWait(30))
        sure += !summary().contains(" so far");
    std::printf("      complete in %d of 100\n", sure);
    CHECK(sure > 75);
    WAIT(text("receiver", TaskModel::WaitingFor) == "data in queue commands");
    for (const auto &[task, what] : kernel.waits) {
        std::printf("      %s: %s\n", task, qPrintable(text(task, TaskModel::WaitingFor)));
        CHECK(text(task, TaskModel::WaitingFor) == what);
    }
    for (const auto &[task, state] : kernel.states)
        CHECK(text(task, TaskModel::State) == state);
    CHECK(text("holder", TaskModel::Priority) == kernel.raised);
    CHECK(w.tasks()->hints()->isHidden());
    CHECK(kernel.idleIsTask || (text(kernel.idle, TaskModel::Priority).isEmpty() && text(kernel.idle, TaskModel::StackNow).isEmpty()));
    // The most urgent at the top, which can be the lowest number.
    const auto *rows = w.tasks()->table()->model();
    CHECK(rows->index(0, 0).data().toString() == kernel.first && rows->index(rows->rowCount() - 1, 0).data().toString() == kernel.idle);
    std::printf("      from %s to %s\n", qPrintable(rows->index(0, 0).data().toString()), qPrintable(rows->index(rows->rowCount() - 1, 0).data().toString()));
    // Always there, however busy the kernel is with its lists.
    int told = 0, wrong = 0;
    int least = 1000;
    QStringList seen;
    for (int i = 0; i < 100; i++, QTest::qWait(50)) {
        const QString left = text("sleeper", TaskModel::TicksLeft);
        told += !left.isEmpty();
        wrong += !left.isEmpty() && QString(left).remove(',').toInt() > 5100 + kernel.late;
        if (seen.isEmpty() || seen.back() != left)
            seen << left;
        if (const QString worker = text("worker", TaskModel::TicksLeft); !worker.isEmpty())
            least = std::min(least, worker.toInt());
    }
    std::printf("      ticks left in %d of 100: %s; worker at least %d\n", told, qPrintable(seen.join(' ')), least);
    // About ten refreshes. After it has slept again, the list can change too much to tell for several of them.
    CHECK(told >= 30);
    CHECK(wrong == 0);
    CHECK(least <= 10 + kernel.late);
    // Once the thread has gone as deep as it goes, it counts the rest itself.
    const Program program = readProgram(elf.toStdString());
    CHECK(w.setPlotted("g_deep_free", true));
    WAIT(w.history().end() > w.history().begin() && std::isfinite(w.history().value(0, w.history().end() - 1)) && !text("deep", TaskModel::StackPeak).isEmpty());
    const int unused = int(w.history().value(0, w.history().end() - 1));
    std::printf("      deep: %s, %d never used\n", qPrintable(text("deep", TaskModel::StackPeak)), unused);
    WAIT(text("deep", TaskModel::StackPeak) == QString("%1 of 1,024").arg(1024 - unused));
    CHECK(w.setPlotted("g_deep_free", false));

    // The timeline. The worker runs 9,000 rounds of a loop every 10 ms, so it has a good part of the time.
    auto *plot = w.findChild<PlotWidget *>();
    const auto names = [&] {
        QStringList n;
        for (const auto &r : plot->tasks())
            n << r.name;
        return n;
    };
    WAIT(names().contains("worker") && names().contains("quick") && names().contains(kernel.idle));
    std::printf("      rows: %s\n", qPrintable(names().join(", ")));
    // The most urgent one first.
    CHECK(names().indexOf("quick") < names().indexOf("worker") && names().indexOf("worker") < names().indexOf(kernel.idle));
    QTest::qWait(3000);
    const double end = w.taskHistory().time(w.taskHistory().end() - 1);
    std::map<QString, double> load;
    double sum = 0;
    for (const auto &[id, share] : taskLoad(w.taskHistory(), end - 2, end)) {
        sum += share;
        for (const auto &r : plot->tasks())
            if (r.id == id)
                load[r.name] = share;
    }
    for (const auto &[name, share] : load)
        std::printf("      %s %.1f%%\n", qPrintable(name), 100 * share);
    CHECK(std::abs(sum - 1) < 1e-9 && load["worker"] > 0.1 && load[kernel.idle] > 0.2 && load[kernel.idle] < 0.9);
    WAIT(summary().contains("% busy") && text(kernel.idle, TaskModel::Load).endsWith("%"));
    std::printf("      %s\n", qPrintable(summary()));
    // With interrupts. Waiting inside PendSV is not one.
    w.tasks()->setInterrupts(true);
    QTest::qWait(2500);
    const auto percent = [&](const char *row) { return 100 * cell(w, row, TaskModel::Load).data(TaskModel::SortRole).toDouble(); };
    std::printf("      idle %.1f%%, interrupts %.1f%%\n", percent(kernel.idle), percent("(interrupts)"));
    CHECK(percent(kernel.idle) > 20 && percent("(interrupts)") > 0.1 && percent("(interrupts)") < 20);
    int ids = 0;
    for (int i = 0; i < rows->rowCount(); i++)
        ids += rows->index(i, 0).data().toString() == kernel.idle;
    CHECK(ids == 1 && rows->index(0, 0).data().toString() == "(interrupts)");
    w.grab().save(shots + "/" + QString::fromStdString(which) + ".png");
    w.tasks()->setInterrupts(false);

    // Where they wait.
    auto &gdb = w.debugger()->gdb();
    const auto place = [&] {
        const auto &f = gdb.frames();
        return size_t(gdb.currentFrame()) < f.size() ? f[size_t(gdb.currentFrame())] : GdbSession::Frame{};
    };
    w.toggleHalt();
    WAIT(w.status().core == RunControl::State::Halted);
    QTest::qWait(1000);
    std::vector<std::pair<const char *, std::string>> where;
    for (const auto &[task, what] : kernel.waits)
        where.push_back({task, std::string(kernel.prefix) + task});
    for (const char *task : {"receiver", "stopped", "holder", "sleeper"})
        where.push_back({task, std::string(kernel.prefix) + task});
    where.push_back({"filter", "settle"});
    for (const auto &[task, function] : where) {
        emit w.tasks()->table()->activated(cell(w, task, 0));
        CHECK(QTest::qWaitFor([&] { return gdb.shownTask() == task && place().function == QString::fromStdString(function) && place().line > 0; }, 5000));
        if (place().function != QString::fromStdString(function))
            std::printf("      %s: shows %s, %s:%d\n", task, qPrintable(gdb.shownTask()), qPrintable(place().function), place().line);
        QStringList calls;
        for (const auto &f : gdb.frames())
            calls << f.function;
        std::printf("      %s: %s\n", task, qPrintable(calls.join(" < ")));
        // What RTX5 starts a thread with was called by nobody.
        CHECK((!calls.contains("??") || calls.indexOf("??") == calls.indexOf("osThreadEntry") + 1) && calls.size() < 12);
    }
    const auto held = [&] {
        for (const auto &v : gdb.locals())
            if (v.name == "held")
                return v.value;
        return QString();
    };
    WAIT(held() == "7.5");
    w.grab().save(shots + "/" + QString::fromStdString(which) + "-stack.png");
    gdb.showCore();
    WAIT(gdb.shownTask().isEmpty());
    if (!kernel.idleIsTask) { // it has no stack to show
        emit w.tasks()->table()->activated(cell(w, kernel.idle, 0));
        QTest::qWait(500);
        CHECK(gdb.shownTask().isEmpty() && gdb.state() == Session::Halted);
    }
    gdb.resume();
    WAIT(gdb.state() == Session::Running);
    w.stop();
    QTest::qWait(300);
}

// Another program runs than that of the ELF.
static void testOther(const QString &elf, const QString &shots)
{
    MainWindow w;
    w.resize(1300, 900);
    w.show();
    CHECK(w.openElf(elf));
    w.start();
    WAIT(w.status().state == LiveSampler::State::Running);
    QTest::qWait(3000);
    const QString text = w.tasks()->summary()->text();
    std::printf("      %s\n      %s\n", qPrintable(text), qPrintable(w.tasks()->hints()->text()));
    CHECK(text.contains("makes no sense") || text.contains("has not started"));
    CHECK(!text.contains(" so far") && w.tasks()->table()->model()->rowCount() == 0);
    CHECK(!text.contains("makes no sense") || (w.tasks()->hints()->isVisible() && w.plot()->tasks().empty()));
    w.grab().save(shots + "/tasks-other.png");
}

int main(int argc, char **argv)
try {
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("rtos-test");
    QSettings().clear();
    if (argc < 3)
        return std::puts("usage: rtos_test RTOS_ELF SCREENSHOT_DIR [minimal|wrap|other|threadx|rtx|cmsis|zephyr]"), 2;
    if (argc > 3 && argv[3] != std::string("minimal")) {
        argv[3] == std::string("wrap") ? testWrap(argv[1]) : kKernels.contains(argv[3]) ? testKernel(argv[1], argv[2], argv[3]) : testOther(argv[1], argv[2]);
        std::printf("%d failures\n", failures);
        return failures != 0;
    }
    const bool minimal = argc > 3;
    const Program program = readProgram(argv[1]);
    const auto rtos = findRtos(program);
    CHECK(rtos != nullptr);
    if (!rtos)
        return 1;
    auto connection = connect({});
    Memory &memory = connection->memory();
    Watcher watcher;
    size_t words = 0, rounds = 0, partial = 0, strange = 0;
    double busy = 0;
    const auto round = [&] {
        std::vector<uint32_t> list;
        rtos->addWords(list);
        words = list.size();
        watcher.request(std::move(list));
        const auto t = Clock::now();
        watcher.finish(memory);
        busy += std::chrono::duration<double>(Clock::now() - t).count();
        rtos->update(*watcher.take());
        rounds++;
    };
    for (int i = 0; i < 60; i++) { // tasks are found by way of each other
        round();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // While tasks come and go, what is shown must make sense.
    const std::map<std::string, State> steady = {
        {"receiver", State::Blocked}, {"mailbox", State::Blocked}, {"signalled", State::Blocked},
        {"notified", State::Blocked}, {"events", State::Blocked}, {"stopped", State::Suspended},
        {"filter", State::Blocked}, {"holder", State::Suspended}, {"wanter", State::Blocked}};
    std::map<std::string, int> wrong;
    for (int i = 0; i < 400; i++) {
        round();
        partial += !rtos->complete();
        std::map<std::string, State> seen;
        for (const auto &t : rtos->tasks()) {
            seen[t.name] = t.state;
            strange += t.name != "IDLE" && t.name != "brief" && t.name != "busy" && t.name != "deep" && t.name != "churn" &&
                       t.name != "worker" && t.name != "quick" && t.name != "sleeper" && t.name != "sender" && !steady.contains(t.name);
        }
        for (const auto &[name, state] : steady)
            if (!seen.contains(name) || seen[name] != state)
                wrong[name]++;
    }
    std::printf("%zu words a round, %.1f ms; %zu of 400 rounds incomplete, %zu odd names\n", words, busy / double(rounds) * 1e3,
                partial, strange);
    for (const auto &[name, n] : wrong)
        std::printf("      %s wrong in %d rounds\n", name.c_str(), n);
    // This one gives up waiting every 9 seconds, and starts again at once.
    if (const auto m = wrong.find("mailbox"); m != wrong.end() && m->second <= 2)
        wrong.erase(m);
    CHECK(wrong.empty());
    CHECK(strange == 0);

    std::map<std::string, RtosTask> tasks;
    for (const auto &t : rtos->tasks()) {
        tasks[t.name] = t;
        const auto n = [](std::optional<uint32_t> v) { return v ? std::to_string(*v) : std::string("-"); };
        std::printf("  %08x %-10s %-9s %u/%u  %-42s left %-6s stack %s now, %s peak, of %s\n", t.id, t.name.c_str(), text(t.state),
                    t.priority, t.basePriority, t.waitingFor.c_str(), n(t.ticksLeft).c_str(), n(t.stackUsed).c_str(),
                    n(t.stackPeak).c_str(), n(t.stackSize).c_str());
    }
    for (const auto &h : rtos->hints())
        std::printf("  hint: %s\n", h.c_str());
    std::printf("  tick %u\n", rtos->ticks());

    CHECK(rtos->started());
    CHECK(partial < 60); // one of the tasks only lives for a few of these rounds
    CHECK(tasks["receiver"].waitingFor == "data in queue g_commands");
    CHECK(tasks["sender"].waitingFor == "space in queue g_queues.full");
    CHECK(tasks["mailbox"].waitingFor == "data in queue s_mailbox");
    CHECK(tasks["signalled"].waitingFor == (minimal ? "semaphore g_signal" : "binary semaphore g_signal"));
    CHECK(tasks["wanter"].waitingFor == "mutex g_lock, held by holder");
    CHECK(tasks["events"].waitingFor == "event group g_events");
    CHECK(tasks["notified"].waitingFor == "notification");
    CHECK(tasks["sleeper"].waitingFor == "delay");
    // The tick count is read some ms before the lists, and a task may start to wait again in between.
    CHECK(tasks["sleeper"].ticksLeft && *tasks["sleeper"].ticksLeft <= 5000 + 20);
    CHECK(tasks["sender"].ticksLeft && *tasks["sender"].ticksLeft <= 7000 + 20);
    CHECK(!tasks["receiver"].ticksLeft);
    CHECK(tasks["holder"].priority == 5 && tasks["holder"].basePriority == 2);
    CHECK(tasks["IDLE"].priority == 0);
    CHECK(tasks["deep"].stackSize == 1024);
    if (minimal) {
        CHECK(!tasks["busy"].stackSize && !tasks["deep"].stackPeak);
        CHECK(rtos->hints().size() == 3 && !tasks["busy"].number && !tasks["busy"].runTime);
    } else {
        CHECK(tasks["busy"].stackSize == 512);
        CHECK(rtos->hints().empty());
        CHECK(tasks["busy"].number == 1u && tasks["worker"].number == 2u && tasks["brief"].number.value_or(99) > 17u);
        const uint32_t unused = memory.read32(program.find("g_deep_free")->address);
        std::printf("      FreeRTOS says %u bytes of deep were never used\n", unused);
        CHECK(tasks["deep"].stackPeak == 1024 - unused);
    }
    connection.reset();
    testWindow(argv[1], argv[2], minimal);
    testStacks(argv[1], argv[2], minimal);
    std::printf("%d failures\n", failures);
    return failures != 0;
} catch (const std::exception &e) {
    std::printf("FAIL  %s\n", e.what());
    return 1;
}
