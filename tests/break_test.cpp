// The breakpoints window, in the real window against the board, which must be running the PoC
// program: break_test POC_ELF SCREENSHOT_DIR [HOST:PORT [GDB]]. The former is a GDB server to use instead of the probe.
#include "app/breakpoint_panel.h"
#include "app/debugger.h"
#include "app/log_panel.h"
#include "app/main_area.h"
#include "app/main_window.h"
#include "app/variable_panel.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTest>
#include <QTreeWidget>
#include <cstdio>

static int failures = 0;
static int patience = 4000; // ms
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, patience))

using State = GdbSession::State;
using Kind = GdbSession::Breakpoint::Kind;
using Column = BreakpointPanel::Column;

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("break-test");
    if (argc < 3)
        return std::puts("usage: break_test POC_ELF SCREENSHOT_DIR [HOST:PORT [GDB]]"), 2;
    QSettings().clear();
    if (argc > 4)
        QSettings().setValue("gdb", QString::fromLocal8Bit(argv[4]));
    const QString shots = argv[2];
    auto window = std::make_unique<MainWindow>();
    MainWindow &w = *window;
    w.resize(1400, 900);
    w.show();
    w.activateWindow();
    CHECK(QTest::qWaitForWindowActive(&w, 1000));
    if (argc > 3) { // each stop takes much longer
        patience = 25000;
        w.setEndpoint(probe::Endpoint::Kind::GdbServer, argv[3]);
    }
    CHECK(w.openElf(argv[1]));
    CHECK(w.setPlotted("g_counter", true));
    GdbSession &gdb = w.debugger()->gdb();
    auto *panel = w.debugger()->breakpointPanel();
    auto *tree = panel->tree();
    auto *dock = w.findChild<QDockWidget *>("breakpoints"), *source = w.findChild<QDockWidget *>("stack");
    auto *area = w.area();
    QString said;
    QObject::connect(w.debugger(), &Debugger::message, [&](const QString &m) {
        said = m;
        std::printf("      message: %s\n", qPrintable(m));
    });
    const auto status = [&] {
        QString all;
        for (auto *l : w.statusBar()->findChildren<QLabel *>())
            all += l->text();
        return all;
    };
    const auto halted = [&] { return gdb.state() == State::Halted && !gdb.frames().empty(); };
    const auto row = [&](const QString &start) -> QTreeWidgetItem * {
        for (int i = 0; i < tree->topLevelItemCount(); i++)
            if (tree->topLevelItem(i)->text(0).startsWith(start))
                return tree->topLevelItem(i);
        return nullptr;
    };
    const auto text = [&](const QString &start, int column) { return row(start) ? row(start)->text(column) : QString("missing"); };
    const auto add = [&](const char *what, Kind kind) {
        panel->kind()->setCurrentIndex(panel->kind()->findData(int(kind)));
        panel->input()->setFocus();
        QTest::keyClicks(panel->input(), what);
        QTest::keyClick(panel->input(), Qt::Key_Return);
    };

    // By itself, without the source view and before connecting.
    CHECK(dock->isHidden() && gdb.state() == State::Off);
    QTest::keyClick(&w, Qt::Key_B, Qt::ControlModifier);
    WAIT(!dock->isHidden() && source->isHidden() && gdb.state() == State::Offline);
    add("audio_block", Kind::Code);
    WAIT(row("audio_block  (main.c:"));
    add("no_such_function", Kind::Code);
    WAIT(said.contains("no_such_function"));
    add("audio_block", Kind::Code); // twice is once
    QTest::qWait(300);
    CHECK(tree->topLevelItemCount() == 1);

    // It stops there, which opens the source.
    w.start();
    WAIT(halted());
    CHECK(gdb.frames()[0].function == "audio_block" && !source->isHidden() && area->isSourceShown());
    WAIT(text("audio_block", Column::Hits) == "1");
    WAIT(row("audio_block") && row("audio_block")->font(0).bold());
    WAIT(panel->usage()->text().contains("1 of the chip's 8") && panel->usage()->text().contains("0 of 4"));

    if (failures)
        return std::puts("giving up"), 1;

    // A condition typed into the list, and one that makes no sense.
    row("audio_block")->setText(Column::Condition, "s_frame % 480 == 0");
    WAIT(gdb.breakpoints()[0].condition == "s_frame % 480 == 0");
    said.clear();
    row("audio_block")->setText(Column::Condition, "nonsense ==");
    WAIT(!said.isEmpty());
    WAIT(text("audio_block", Column::Condition) == "s_frame % 480 == 0");
    row("audio_block")->setCheckState(0, Qt::Unchecked);
    CHECK(!gdb.breakpoints()[0].enabled);

    // One that logs. Typed while the core runs, which it goes on doing.
    auto *log = w.findChild<QPlainTextEdit *>("logText");
    const auto logged = [&] {
        QStringList lines;
        for (const QString &l : log->toPlainText().split('\n'))
            if (const auto at = l.indexOf("» "); at >= 0)
                lines << l.mid(at + 2);
        return lines;
    };
    gdb.resume();
    WAIT(gdb.state() == State::Running);
    panel->setKind(Kind::Code, true);
    CHECK(!panel->message()->isHidden());
    QTest::keyClicks(panel->input(), "audio_block");
    QTest::keyClick(panel->input(), Qt::Key_Return);
    CHECK(tree->topLevelItemCount() == 1 && panel->input()->text() == "audio_block"); // the message is still missing
    panel->message()->setText("no { end");
    QTest::keyClick(panel->message(), Qt::Key_Return);
    WAIT(said.contains("needs a }"));
    // The same line has one already, so go by the address after it.
    const auto address = [&] { return *gdb.breakpoints()[0].addresses.begin(); };
    said.clear();
    QTest::keyClicks(panel->input(), QString("*0x%1").arg(address() + 2, 8, 16, QChar('0')));
    panel->message()->setText("frame {no_such_name}");
    QTest::keyClick(panel->message(), Qt::Key_Return);
    WAIT(said.contains("no_such_name"));
    CHECK(tree->topLevelItemCount() == 1);
    WAIT(gdb.state() == State::Running);
    w.debugger()->addBreakpoint("SysTick_Handler", Kind::Code, "frame {s_frame}, 100% \"ü\" \\n {{x}} {g_motor.gains} {s_frame * 2 + 1}");
    WAIT(tree->topLevelItemCount() == 2);
    WAIT(gdb.breakpoints().back().condition.isEmpty());
    WAIT(logged().size() > 5);
    CHECK(gdb.state() == State::Running);
    std::printf("      %s\n", qPrintable(logged().value(0)));
    static const QRegularExpression shape("^frame (\\d+), 100% \"ü\" \\\\n \\{x\\} \\{kp = .*, ki = .*\\} (\\d+)$");
    bool right = true;
    for (const QString &l : logged())
        if (const auto m = shape.match(l); !m.hasMatch() || m.captured(2).toUInt() != 2 * m.captured(1).toUInt() + 1)
            right = false, std::printf("      odd: %s\n", qPrintable(l));
    CHECK(right);
    // How often, how much sampling is left, and what that does to the program.
    const auto from0 = logged().size();
    const auto stops = [&] { return log->toPlainText().count("breakpoint at"); };
    const auto stops0 = stops();
    const uint64_t samples = w.history().end();
    QElapsedTimer t;
    t.start();
    QTest::qWait(2000);
    std::printf("      %.0f messages/s, %.0f samples/s\n", double(logged().size() - from0) * 1000 / double(t.elapsed()), double(w.history().end() - samples) * 1000 / double(t.elapsed()));
    CHECK(gdb.state() == State::Running);
    CHECK(gdb.breakpoints().back().hits > 5);
    CHECK(stops() == stops0); // its short halts are nothing to report

    if (logged().isEmpty())
        return std::puts("giving up"), 1;

    // Other text and a condition, in place.
    const int row1 = 1;
    tree->topLevelItem(row1)->setText(Column::Message, "now {s_frame}");
    WAIT(logged().last().startsWith("now "));
    WAIT(tree->topLevelItem(row1)->text(Column::Message) == "now {s_frame}");
    tree->topLevelItem(row1)->setText(Column::Message, "now {nonsense");
    WAIT(tree->topLevelItem(row1)->text(Column::Message) == "now {s_frame}");
    tree->topLevelItem(row1)->setText(Column::Condition, "s_frame % 480 == 0");
    WAIT(gdb.breakpoints()[1].condition == "s_frame % 480 == 0");
    QTest::qWait(300);
    const auto from1 = logged().size();
    QTest::qWait(argc > 3 ? 8000 : 2500);
    right = logged().size() > from1;
    for (qsizetype i = from1; i < logged().size(); i++)
        right &= logged()[i].mid(4).toUInt() % 480 == 0;
    CHECK(right);
    w.grab().save(shots + "/logpoints.png");

    // Neither Halt nor stepping is disturbed.
    tree->topLevelItem(row1)->setText(Column::Condition, "");
    WAIT(gdb.breakpoints()[1].condition.isEmpty());
    for (int i = 0; i < 3; i++) {
        gdb.interrupt();
        WAIT(halted());
        const auto n = logged().size();
        QTest::qWait(200);
        CHECK(gdb.state() == State::Halted && logged().size() == n);
        gdb.stepOver();
        WAIT(halted());
        gdb.resume();
        WAIT(gdb.state() == State::Running);
    }

    // One that cannot read its value, then a plain breakpoint again, which stops.
    said.clear();
    tree->topLevelItem(row1)->setText(Column::Message, "at nothing: {n} {*(int *)0xF0000000} {s_frame}");
    WAIT(gdb.breakpoints()[1].log.startsWith("at nothing"));
    QTest::qWait(500);
    std::printf("      state %d, said \"%s\", last \"%s\"\n", int(gdb.state()), qPrintable(said), qPrintable(logged().last()));
    CHECK(gdb.state() == State::Running && gdb.breakpoints()[1].hits > 3);
    CHECK(QRegularExpression("^at nothing: .+ <Cannot access memory at address 0xf0000000> \\?$").match(logged().last()).hasMatch());
    tree->topLevelItem(row1)->setText(Column::Message, "");
    WAIT(gdb.breakpoints()[1].log.isEmpty());
    WAIT(halted());
    CHECK(gdb.stopBreakpoint() == gdb.breakpoints()[1].number);
    tree->topLevelItem(row1)->setText(Column::Message, "kept {s_frame}");
    WAIT(gdb.breakpoints()[1].log == "kept {s_frame}");
    panel->remove({tree->topLevelItem(row1)});
    WAIT(tree->topLevelItemCount() == 1);

    // Data: from the variable tree while running, then typed.
    gdb.resume();
    WAIT(gdb.state() == State::Running);
    emit w.variables()->breakRequested("g_motor.phase");
    WAIT(halted());
    std::printf("      %s\n", qPrintable(status()));
    CHECK(status().contains("g_motor.phase changed from "));
    CHECK(row("g_motor.phase") && row("g_motor.phase")->font(0).bold() && !row("audio_block")->font(0).bold());
    w.grab().save(shots + "/breakpoints.png");
    row("g_motor.phase")->setCheckState(0, Qt::Unchecked);
    add("g_counter", Kind::Write);
    WAIT(row("g_counter"));
    row("g_counter")->setText(Column::Condition, "g_counter % 100 == 0");
    WAIT(gdb.breakpoints().back().condition == "g_counter % 100 == 0");
    gdb.resume();
    WAIT(halted());
    CHECK(status().contains("00, at") && status().contains("g_counter changed from"));
    row("g_counter")->setCheckState(0, Qt::Unchecked);
    add("g_counter", Kind::Read);
    WAIT(tree->topLevelItemCount() == 4); // another kind is another breakpoint
    gdb.resume();
    WAIT(halted());
    std::printf("      %s\n", qPrintable(status()));
    CHECK(status().contains("g_counter was used"));

    // Six where the chip has four: what does not fit is switched off, and the core runs.
    for (int i = 0; i < tree->topLevelItemCount(); i++)
        tree->topLevelItem(i)->setCheckState(0, Qt::Unchecked);
    said.clear();
    for (const char *v : {"g_values.half[0]", "g_values.half[1]", "g_values.mode", "g_values.precise", "g_motor.gains.kp", "g_motor.gains.ki"})
        add(v, Kind::Write);
    WAIT(tree->topLevelItemCount() == 10);
    CHECK(panel->usage()->text().contains("too many"));
    gdb.resume();
    WAIT(said.contains("no room"));
    WAIT(gdb.state() == State::Running);
    QTest::qWait(500);
    CHECK(gdb.state() == State::Running && !panel->usage()->text().contains("too many"));
    std::printf("      %s\n", qPrintable(panel->usage()->text()));

    // The same with ordinary ones, set on the fly.
    said.clear();
    QSet<int> lines;
    QString path;
    for (const QString &f : gdb.sources())
        if (f.endsWith("/main.c"))
            path = f;
    gdb.codeLines(path, [&](const QSet<int> &all) { lines = all; });
    WAIT(!lines.isEmpty());
    int from = 0, added = 0; // the start-up code, which does not run again
    for (const auto &b : gdb.breakpoints())
        from = std::max(from, b.function == "audio_block" ? b.line : 0);
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    const QStringList text2 = QString::fromUtf8(file.readAll()).split('\n');
    for (int i = 0; i < text2.size(); i++)
        if (text2[i].contains("static void clock_48mhz"))
            from = i + 2;
    for (int line = from; added < 10 && line < from + 60; line++)
        if (lines.contains(line)) {
            add(qPrintable(QString("main.c:%1").arg(line)), Kind::Code);
            added++;
        }
    CHECK(added == 10);
    WAIT(said.contains("no room"));
    QTest::qWait(1000);
    CHECK(gdb.state() == State::Running && !panel->usage()->text().contains("too many"));
    std::printf("      %s\n", qPrintable(panel->usage()->text()));
    const auto history = w.history().end();
    QTest::qWait(300);
    CHECK(w.history().end() > history + (argc > 3 ? 10 : 1000)); // so the core really runs
    while (tree->topLevelItemCount() > 10)
        panel->remove({tree->topLevelItem(10)});

    // The Delete key takes several at once, and running code may be left alone.
    tree->clearSelection();
    for (int i = 3; i < 10; i++)
        tree->topLevelItem(i)->setSelected(true);
    w.activateWindow(); // under Wine it is not any more
    tree->setFocus();
    WAIT(tree->hasFocus());
    QTest::keyClick(tree, Qt::Key_Delete);
    WAIT(tree->topLevelItemCount() == 3 && gdb.breakpoints().size() == 3);
    QTest::qWait(500);
    CHECK(gdb.state() == State::Running);
    add("*0x20020300", Kind::Code);
    add("Fault_Handler", Kind::Code);
    WAIT(tree->topLevelItemCount() == 5);
    CHECK(gdb.state() == State::Running || gdb.state() == State::Halted);
    w.debugger()->addBreakpoint("main.c:141", Kind::Code, "at {n}, a local");
    WAIT(tree->topLevelItemCount() == 6 && gdb.breakpoints().back().log == "at {n}, a local");

    // Remembered, whatever their kind.
    w.stop();
    const auto had = gdb.breakpoints();
    window.reset();
    MainWindow again;
    again.show();
    CHECK(again.openElf(argv[1]));
    auto &gdb2 = again.debugger()->gdb();
    WAIT(gdb2.breakpoints().size() == had.size());
    for (size_t i = 0; i < std::min(had.size(), gdb2.breakpoints().size()); i++) {
        const auto &a = had[i], &b = gdb2.breakpoints()[i];
        CHECK(a.kind == b.kind && a.expression == b.expression && a.line == b.line && a.enabled == b.enabled && a.log == b.log);
        WAIT(had[i].condition == gdb2.breakpoints()[i].condition);
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
