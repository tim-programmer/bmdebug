// The breakpoints window, in the real window against the board, which must be running the PoC
// program: break_test POC_ELF SCREENSHOT_DIR
#include "app/breakpoint_panel.h"
#include "app/debugger.h"
#include "app/main_area.h"
#include "app/main_window.h"
#include "app/variable_panel.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDockWidget>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTest>
#include <QTreeWidget>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 4000))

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
        return std::puts("usage: break_test POC_ELF SCREENSHOT_DIR"), 2;
    QSettings().clear();
    const QString shots = argv[2];
    auto window = std::make_unique<MainWindow>();
    MainWindow &w = *window;
    w.resize(1400, 900);
    w.show();
    w.activateWindow();
    CHECK(QTest::qWaitForWindowActive(&w, 1000));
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
    CHECK(w.history().end() > history + 1000); // so the core really runs
    while (tree->topLevelItemCount() > 10)
        panel->remove({tree->topLevelItem(10)});

    // The Delete key takes several at once, and running code may be left alone.
    tree->clearSelection();
    for (int i = 3; i < 10; i++)
        tree->topLevelItem(i)->setSelected(true);
    tree->setFocus();
    QTest::keyClick(tree, Qt::Key_Delete);
    WAIT(tree->topLevelItemCount() == 3 && gdb.breakpoints().size() == 3);
    QTest::qWait(500);
    CHECK(gdb.state() == State::Running);
    add("*0x20020300", Kind::Code);
    add("Fault_Handler", Kind::Code);
    WAIT(tree->topLevelItemCount() == 5);
    CHECK(gdb.state() == State::Running || gdb.state() == State::Halted);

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
        CHECK(a.kind == b.kind && a.expression == b.expression && a.line == b.line && a.enabled == b.enabled);
        WAIT(had[i].condition == gdb2.breakpoints()[i].condition);
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
