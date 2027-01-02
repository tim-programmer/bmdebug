// A program of ESP-IDF in the window, on an ESP32-C6, with its source and its tasks. Needs a GDB for RISC-V.
// Usage: esp_window_test ELF SCREENSHOT_DIR, with the ELF of poc/espidf in its build folder. That is programmed into the flash, which overwrites what
// is there, unless it was built with poc/espidf/ram.defaults: then it goes into the RAM, and the program in flash is started again at the end.
#include "app/debugger.h"
#include "app/fault_dialog.h"
#include "app/main_window.h"
#include "app/register_panel.h"
#include "app/task_panel.h"
#include "app/terminal_panel.h"
#include "probe/connection.h"
#include "probe/elf_symbols.h"
#include "probe/live_sampler.h"
#include "probe/log.h"

#include <QAbstractItemModel>
#include <QApplication>
#include <QComboBox>
#include <QDockWidget>
#include <QLabel>
#include <QPlainTextEdit>
#include <QSettings>
#include <QStandardPaths>
#include <QTest>
#include <QTreeView>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 15000))

using State = GdbSession::State;

static QStringList rows(const QAbstractItemView *view)
{
    QStringList list;
    for (int r = 0; r < view->model()->rowCount(); r++) {
        QStringList cells;
        for (int c = 0; c < view->model()->columnCount(); c++)
            cells << view->model()->index(r, c).data().toString();
        list << cells.join(QStringLiteral(" | "));
    }
    return list;
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("bmdebug-esp-window-test");
    if (argc < 3)
        return std::puts("usage: esp_window_test ELF SCREENSHOT_DIR"), 2;
    QSettings().clear();
    QSettings().setValue("stopAtMain", true);
    {
        MainWindow w;
        w.resize(1500, 900);
        w.show();
        w.activateWindow();
        CHECK(QTest::qWaitForWindowActive(&w, 1000));
        CHECK(w.openElf(argv[1]));
        w.setEndpoint(probe::Endpoint::Kind::EspJtag);
        CHECK(w.setPlotted("g_counter", true));
        probe::LiveSampler &sampler = w.sampler();
        GdbSession &gdb = w.debugger()->gdb();
        QTest::keyClick(&w, Qt::Key_F4); // the source view
        w.findChild<QDockWidget *>("terminal")->show(); // on the chip's own serial port, without asking
        WAIT(w.terminal()->serial());
        std::printf("      %s\n", qPrintable(w.terminal()->channels()->currentText()));
        QTest::qWait(300);
        w.terminal()->clear();
        w.program(); // to app_main
        WAIT(!w.programming());
        if (!w.programError().isEmpty())
            std::printf("      %s\n", qPrintable(w.programError()));
        CHECK(w.programError().isEmpty());
        WAIT(gdb.state() == State::Halted && !gdb.frames().empty());
        for (const auto &f : gdb.frames())
            std::printf("      %s %s:%d\n", qPrintable(f.function), qPrintable(f.file), f.line);
        CHECK(!gdb.frames().empty() && gdb.frames()[0].function == "app_main");
        w.grab().save(QString(argv[2]) + "/esp-main.png");
        QTest::keyClick(&w, Qt::Key_F8);
        WAIT(gdb.state() == State::Running);
        const auto samples = w.history().end();
        WAIT(w.history().end() > samples + 50000);
        WAIT(w.terminal()->output()->toPlainText().contains("Calling app_main()"));
        std::printf("%s\n", qPrintable(w.terminal()->output()->toPlainText().right(400)));
        CHECK(!sampler.status().programMismatch && sampler.status().restarts == 0);
        const QAbstractItemView *const view = w.tasks()->table();
        WAIT(rows(view).join(' ').contains("fast") && rows(view).join(' ').contains("slow") && rows(view).join(' ').contains("IDLE"));
        for (const QString &r : rows(view))
            std::printf("      task: %s\n", qPrintable(r));
        std::printf("      %s\n", qPrintable(w.tasks()->summary()->text()));
        QTest::keyClick(&w, Qt::Key_F8);
        WAIT(gdb.state() == State::Halted && !gdb.frames().empty());
        for (const auto &f : gdb.frames())
            std::printf("      %s %s:%d\n", qPrintable(f.function), qPrintable(f.file), f.line);
        QTest::qWait(500);
        w.grab().save(QString(argv[2]) + "/esp-tasks.png");
        // Where the tasks wait.
        for (const QString task : {"fast", "slow", "esp_timer"}) {
            const QAbstractItemModel *const m = view->model();
            for (int r = 0; r < m->rowCount(); r++)
                if (m->index(r, 0).data().toString() == task)
                    emit w.tasks()->table()->activated(m->index(r, 0));
            WAIT(gdb.shownTask() == task);
            QTest::qWait(500); // the frames follow
            std::printf("      %s, at frame %d:\n", qPrintable(task), gdb.currentFrame());
            QStringList functions;
            for (const auto &f : gdb.frames()) {
                std::printf("        %s:%d\n", qPrintable(f.function), f.line);
                functions << f.function;
            }
            CHECK(functions.contains(task == "esp_timer" ? QString("timer_task") : task) && functions.back() == "vPortTaskWrapper");
            CHECK(task == "esp_timer" || functions.value(gdb.currentFrame()) == task);
        }
        w.grab().save(QString(argv[2]) + "/esp-waiting.png");
        gdb.showCore();
        WAIT(gdb.shownTask().isEmpty() && !gdb.frames().empty());
        CHECK(!gdb.frames().empty() && gdb.frames().back().function == "vPortTaskWrapper");

        // The registers of the chip, which the app describes by itself.
        QTest::keyClick(&w, Qt::Key_F8);
        WAIT(gdb.state() == State::Running);
        w.findChild<QDockWidget *>("registers")->show();
        RegisterModel &registers = *w.registers()->model();
        WAIT(registers.map());
        if (registers.map()) {
            const auto cell = [&](const char *p, const char *r, const char *f = "") { return registers.indexOf(p, r, f).siblingAtColumn(RegisterModel::Value); };
            const auto show = [&](const QModelIndex &i) {
                const auto at = w.registers()->shown(i.siblingAtColumn(0));
                for (auto up = at; up.isValid(); up = up.parent())
                    w.registers()->tree()->expand(up);
                w.registers()->tree()->scrollTo(at, QAbstractItemView::PositionAtTop);
            };
            CHECK(registers.map()->peripherals.size() == 65);
            show(cell("PCR", "UART0_CONF"));
            WAIT(cell("PCR", "UART0_CONF").data().toString().startsWith("0x"));
            uint32_t now = 0;
            sampler.call([&](probe::Memory &m, probe::RunControl &) { now = m.read32(0x60096000); });
            CHECK(cell("PCR", "UART0_CONF").data().toString().toUInt(nullptr, 16) == now);
            w.grab().save(QString(argv[2]) + "/esp-registers.png");
            for (const auto &[p, r] : {std::pair("UART0", "FIFO"), std::pair("USB_DEVICE", "EP1"), std::pair("TWAI1", "INTERRUPT"), std::pair("RMT", "CH0DATA"), std::pair("MCPWM0", "CLK_CFG"), std::pair("IEEE802154", "COMMAND")}) {
                const auto *reg = registers.registerAt(cell(p, r));
                CHECK(reg && registers.onRequest(*reg));
            }
            // Nothing answers there with a clock for the bus but none of its own, as after a reset. All else goes on.
            uint32_t clocks[2] = {};
            sampler.call([&](probe::Memory &m, probe::RunControl &) {
                for (const uint32_t i : {0, 1})
                    clocks[i] = m.read32(0x6009609C + 4 * i);
                m.write32(0x6009609C, 1);
                m.write32(0x600960A0, 0x00404000);
            });
            const auto *dead = registers.registerAt(cell("MCPWM0", "CLK_CFG"));
            if (dead) {
                emit w.registers()->readRequested(dead->address, dead->size);
                WAIT(registers.known(dead->address));
                std::printf("      MCPWM0.CLK_CFG: \"%s\"\n", qPrintable(cell("MCPWM0", "CLK_CFG").data().toString()));
                CHECK(!cell("MCPWM0", "CLK_CFG").data().toString().startsWith("0x"));
                registers.setRisky({}); // and when it is read along with others
                show(cell("MCPWM0", "CLK_CFG"));
                const auto had = w.history().end();
                QTest::qWait(2000);
                std::printf("      %lld samples in 2 s meanwhile\n", (long long)(w.history().end() - had));
                CHECK(w.history().end() > had + 20000 && sampler.status().restarts == 0 && sampler.status().state == probe::LiveSampler::State::Running);
                registers.setRisky({"MCPWM0", "IEEE802154"});
            }
            sampler.call([&](probe::Memory &m, probe::RunControl &) {
                m.write32(0x600960A0, clocks[1]);
                m.write32(0x6009609C, clocks[0]);
            });
        }
        w.findChild<QDockWidget *>("registers")->hide();
        QTest::keyClick(&w, Qt::Key_F8);
        WAIT(gdb.state() == State::Halted && !gdb.frames().empty());

        // Crashes, which halt before the handler of ESP-IDF.
        const uint32_t crash = probe::readVariables(argv[1]).at("g_crash").address;
        FaultDialog *const dialog = w.faultDialog();
        const QString core = QString(argv[2]) + "/idf.core";
        QStringList crashTasks, crashStack;
        const auto tasks = [&] {
            QStringList all;
            for (const QString &r : rows(view))
                all << r.section(" | ", 0, 2);
            all.sort();
            return all;
        };
        const auto stackOf = [&](const QString &task) {
            const QAbstractItemModel *const m = view->model();
            for (int r = 0; r < m->rowCount(); r++)
                if (m->index(r, 0).data().toString() == task)
                    emit w.tasks()->table()->activated(m->index(r, 0));
            WAIT(gdb.shownTask() == task);
            QTest::qWait(500);
            QStringList all;
            for (const auto &f : gdb.frames())
                all << QString("%1 %2:%3").arg(f.address, 0, 16).arg(f.function).arg(f.line);
            return all;
        };
        for (const uint32_t how : {2u, 1u}) { // an illegal instruction, and abort()
            gdb.resume();
            WAIT(gdb.state() == State::Running);
            w.sampler().call([&](probe::Memory &m, probe::RunControl &) { m.write32(crash, how); });
            WAIT(gdb.state() == State::Halted && gdb.faulted() && dialog->isVisible());
            std::printf("%s\n", qPrintable(dialog->text()));
            const auto said = dialog->content();
            CHECK(said.what == (how == 1 ? "The program gave up by itself, with abort() or a failed assert" : "Illegal instruction"));
            CHECK(said.where.contains("slow (main.c:") && said.where.contains("in the task slow") && said.canShow);
            CHECK(gdb.frames()[size_t(gdb.currentFrame())].function == "slow" && gdb.frames().back().function == "vPortTaskWrapper");
            dialog->close();
            if (how == 2) {
                crashTasks = tasks();
                crashStack = stackOf("fast");
                gdb.showCore();
                CHECK(w.saveSnapshot(core));
                WAIT(!w.savingSnapshot());
                CHECK(w.snapshotError().isEmpty());
                WAIT(gdb.shownTask().isEmpty() && !gdb.frames().empty());
            }
            w.sampler().call([&](probe::Memory &m, probe::RunControl &c) {
                m.write32(crash, 0);
                if (how == 2) // go past it
                    c.writeRegister(probe::RunControl::kRiscvPc, c.pc() + 4);
            });
            if (how == 1) {
                gdb.resume(); // its handler has the program halt there once more
                WAIT(gdb.state() == State::Running);
                WAIT(gdb.state() == State::Halted);
                QTest::qWait(300);
                std::printf("      after going on: %s, %zu frames\n", gdb.frames().empty() ? "?" : qPrintable(gdb.frames()[0].function), gdb.frames().size());
                CHECK(!gdb.faulted());
            }
        }
        w.stop();
        WAIT(sampler.status().state != probe::LiveSampler::State::Running);

        // The first of them from its file.
        CHECK(w.openSnapshot(core));
        WAIT(w.status().recorded && gdb.state() == State::Halted && gdb.faulted() && dialog->isVisible());
        std::printf("      %s\n", qPrintable(dialog->content().where));
        CHECK(dialog->content().what == "Illegal instruction" && dialog->content().where.contains("slow (main.c:") && dialog->content().where.contains("in the task slow"));
        dialog->close();
        WAIT(tasks() == crashTasks);
        std::printf("      %s\n", qPrintable(tasks().join(", ")));
        const QStringList there = stackOf("fast");
        std::printf("      %s\n", qPrintable(there.join(", ")));
        CHECK(there.size() > 2 && there == crashStack);
        w.stop();
        for (const auto &l : probe::takeLog())
            std::printf("      log: %s\n", l.text.c_str());
    }
    try {
        probe::Endpoint e;
        e.kind = probe::Endpoint::Kind::EspJtag;
        const auto c = probe::connect(e);
        c->core().reset(false);
        QTest::qWait(1000);
        c->core().halt();
        CHECK(c->core().pc() >= 0x40800000); // not stuck in the boot ROM
        c->core().detach();
    } catch (const std::exception &e) {
        std::printf("FAIL  starting the program in flash: %s\n", e.what());
        failures++;
    }
    QSettings().clear();
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
