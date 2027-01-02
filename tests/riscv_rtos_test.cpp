// A program with FreeRTOS's own RISC-V port in the window: the tasks, and where the waiting ones are. Loads poc/rtos into the RAM of an RP2350, and starts
// the program in its flash again at the end. Needs a GDB for RISC-V.
// Usage: riscv_rtos_test ELF SCREENSHOT_DIR, with an ELF of `make -C poc/rtos riscv`, and BMDEBUG_PROBE set to the serial number of the RP2350's probe
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/task_panel.h"
#include "probe/cmsis_dap.h"
#include "probe/connection.h"
#include "probe/flash.h"
#include "probe/riscv_memory.h"

#include <QAbstractItemModel>
#include <QApplication>
#include <QFile>
#include <QLabel>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QTest>
#include <QTreeView>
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
    QApplication::setApplicationName("bmdebug-riscv-rtos-test");
    if (argc < 3)
        return std::puts("usage: riscv_rtos_test ELF SCREENSHOT_DIR"), 2;
    QSettings().clear();
    try {
        {
            probe::CmsisDap link;
            probe::RiscvMemory::restartAs(link, 8'000'000, 3, 3);
        }
        {
            const auto c = probe::connect({});
            probe::ProgramProgress progress;
            probe::programTarget(c->memory(), c->core(), {}, probe::readImage(argv[1]), probe::AfterProgram::Run, progress);
            c->core().detach();
        }
        MainWindow w;
        w.resize(1500, 900);
        w.show();
        w.activateWindow();
        CHECK(QTest::qWaitForWindowActive(&w, 1000));
        CHECK(w.openElf(argv[1]));
        CHECK(w.setPlotted("g_busy", true));
        QTest::keyClick(&w, Qt::Key_F4); // the source view
        QAbstractItemView *const view = w.tasks()->table();
        const auto rows = [&] {
            QStringList all;
            for (int r = 0; r < view->model()->rowCount(); r++) {
                QStringList cells;
                for (int c = 0; c < view->model()->columnCount(); c++)
                    cells << view->model()->index(r, c).data().toString();
                all << cells.join(" | ");
            }
            return all;
        };
        const auto with = [&](const QString &name) { return rows().filter(QRegularExpression("^" + name + " \\|")).join(""); };
        QTest::keyClick(&w, Qt::Key_F5);
        WAIT(rows().size() > 15 && with("wanter").contains("g_lock"));
        QTest::qWait(1000);
        std::printf("      %s\n      %s\n", qPrintable(rows().join("\n      ")), qPrintable(w.tasks()->summary()->text()));
        CHECK(with("receiver").contains("g_commands") && with("deep").contains("waiting") && with("stopped").contains("suspended"));

        GdbSession &gdb = w.debugger()->gdb();
        WAIT(gdb.state() == State::Offline); // it only samples so far
        QTest::keyClick(&w, Qt::Key_F8);
        WAIT(gdb.state() == State::Halted && !gdb.frames().empty());
        QTest::qWait(1500); // for the table to be of now
        const auto stackOf = [&](const QString &task) {
            for (int r = 0; r < view->model()->rowCount(); r++)
                if (view->model()->index(r, 0).data().toString() == task)
                    emit w.tasks()->table()->activated(view->model()->index(r, 0));
            (void)QTest::qWaitFor([&] { return gdb.shownTask() == task; }, 3000);
            QTest::qWait(300);
            QStringList all;
            for (const auto &f : gdb.frames())
                all << QString("%1:%2").arg(f.function).arg(f.line);
            return all;
        };
        QStringList live;
        for (const QString task : {"worker", "sleeper", "receiver", "sender", "mailbox", "signalled", "notified", "events", "filter", "stopped", "holder", "wanter", "churn", "deep"}) {
            if (with(task).contains("| running |") || with(task).contains("| ready |")) { // the core happened to halt there, or is about to go there
                CHECK(task == "worker");
                continue;
            }
            const QStringList stack = stackOf(task);
            std::printf("      %s: %s (at %d)\n", qPrintable(task), qPrintable(stack.join(", ")), gdb.currentFrame());
            live << stack;
            CHECK(gdb.shownTask() == task && stack.size() > 1 && stack.back().startsWith(task + ":"));
            const QString own = gdb.frames().empty() ? QString() : gdb.frames()[size_t(gdb.currentFrame())].function;
            CHECK(own == (task == "filter" ? QString("settle") : task));
            if (task == "filter") { // values that were in registers
                QStringList values;
                for (const auto &v : gdb.locals())
                    values << v.name + "=" + v.value;
                std::printf("      %s\n", qPrintable(values.join(", ")));
                CHECK(values.contains("held=7.5"));
            }
        }
        w.grab().save(QString(argv[2]) + "/riscv-rtos.png");
        gdb.showCore();
        WAIT(gdb.shownTask().isEmpty() && !gdb.frames().empty());

        const QString core = QString(argv[2]) + "/rtos.core";
        CHECK(w.saveSnapshot(core));
        WAIT(!w.savingSnapshot());
        gdb.resume();
        WAIT(gdb.state() == State::Running);
        QTest::qWait(300);
        CHECK(w.openSnapshot(core));
        WAIT(w.status().recorded && gdb.state() == State::Halted && with("deep").contains("waiting"));
        QTest::qWait(500);
        CHECK(live.contains(stackOf("filter").value(0)) && stackOf("deep").back().startsWith("deep:"));
        w.stop();
        QFile::remove(core);
    } catch (const std::exception &e) {
        std::printf("FAIL  %s\n", e.what());
        failures++;
    }
    try {
        probe::CmsisDap link;
        probe::RiscvMemory::restartAs(link, 8'000'000, 0, 0);
    } catch (const std::exception &e) {
        std::printf("FAIL  starting the program in flash: %s\n", e.what());
        failures++;
    }
    QSettings().clear();
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
