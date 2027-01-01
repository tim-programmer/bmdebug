// Drives the source debugger in the real window against the board, which must be running the
// PoC program: debug_test POC_ELF SCREENSHOT_DIR
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/plot_widget.h"

#include <QAction>
#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QLabel>
#include <QAbstractButton>
#include <QCheckBox>
#include <QMenu>
#include <QMessageBox>
#include <QTimer>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QHelpEvent>
#include <QTest>
#include <QTextBlock>
#include <QToolTip>
#include <QTreeWidget>
#include <cmath>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 4000))

using State = GdbSession::State;

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("bmdebug-debug-test");
    if (argc < 3)
        return std::puts("usage: debug_test POC_ELF SCREENSHOT_DIR [FOLDER_IN_ELF FOLDER_HERE]"), 2;
    QSettings().clear();
    if (argc > 4) // for a program that was built somewhere else
        PathMap::save({{argv[3], argv[4], {}}});
    const QString shots = argv[2];

    // Finds lines by their text, so that the test survives edits to the program.
    QString path;
    QStringList text;
    const auto lineOf = [&](const char *part) {
        for (int i = 0; i < text.size(); i++)
            if (text[i].contains(part))
                return i + 1;
        std::printf("FAIL  no line with %s\n", part), failures++;
        return 0;
    };

    auto window = std::make_unique<MainWindow>();
    MainWindow &w = *window;
    w.resize(1500, 900);
    w.show();
    w.activateWindow();
    CHECK(QTest::qWaitForWindowActive(&w, 1000));
    CHECK(w.openElf(argv[1]));
    CHECK(w.setPlotted("g_counter", true) && w.setPlotted("g_sine", true));
    Debugger &d = *w.debugger();
    GdbSession &gdb = d.gdb();
    QObject::connect(&d, &Debugger::message, [](const QString &m) { std::printf("      message: %s\n", qPrintable(m)); });
    const auto status = [&] {
        QString all;
        for (auto *l : w.statusBar()->findChildren<QLabel *>())
            all += l->text();
        return all;
    };
    const auto frame = [&](size_t i) { return i < gdb.frames().size() ? gdb.frames()[i] : GdbSession::Frame(); };
    const auto local = [&](const char *name) -> QTreeWidgetItem * {
        return d.locals()->findItems(name, Qt::MatchExactly).value(0);
    };
    const auto halted = [&] { return gdb.state() == State::Halted && !gdb.frames().empty(); };

    // Browsing needs no target.
    QTest::keyClick(&w, Qt::Key_F4);
    CHECK(gdb.state() == State::Offline);
    WAIT(!gdb.sources().isEmpty());
    for (const QString &s : gdb.sources())
        if (s.endsWith("/main.c"))
            path = s;
    QFile f(path);
    CHECK(f.open(QIODevice::ReadOnly));
    text = QString::fromUtf8(f.readAll()).split('\n');
    SourceEdit *edit = d.source()->open(path);
    CHECK(edit && edit->toPlainText().startsWith(text[0]));
    if (!edit)
        return 1;

    // Showing the source does not disturb the core.
    w.start();
    WAIT(w.history().end() > 5000);
    CHECK(gdb.state() == State::Offline && !status().contains("halted"));

    // Values under the mouse and definitions, while the core runs and GDB is not connected.
    const auto placeOf = [&](SourceEdit *e, int line, const char *name) {
        const QTextBlock block = e->document()->findBlockByNumber(line - 1);
        QTextCursor c(block);
        c.setPosition(block.position() + int(block.text().indexOf(name)) + 1);
        e->showLine(line);
        const QTextCursor before = e->textCursor();
        e->setTextCursor(c);
        const QPoint at = e->cursorRect().center() + QPoint(1, 0);
        e->setTextCursor(before);
        return at;
    };
    const auto hover = [&](SourceEdit *e, int line, const char *name) {
        QToolTip::hideText();
        QTest::qWait(400); // it goes away with a delay
        const QPoint at = placeOf(e, line, name);
        QHelpEvent event(QEvent::ToolTip, at, e->viewport()->mapToGlobal(at));
        QCoreApplication::sendEvent(e->viewport(), &event);
        (void)QTest::qWaitFor([] { return !QToolTip::text().isEmpty(); }, 1000);
        return QToolTip::text();
    };
    const int increment = lineOf("uint32_t n = g_counter + 1u;");
    const QString first = hover(edit, increment, "g_counter"), second = hover(edit, increment, "g_counter");
    std::printf("      %s, then %s\n", qPrintable(first), qPrintable(second));
    const auto number = [](const QString &tip) { return tip.section(" = ", 1).section('\n', 0, 0).toLongLong(); };
    CHECK(first.startsWith("g_counter = ") && first.endsWith("\nuint32_t") && number(second) > number(first));
    const QString whole = hover(edit, lineOf("g_motor.ticks = n;"), "g_motor");
    std::printf("      %s\n", qPrintable(QString(whole).replace('\n', "\n      ")));
    CHECK(whole.contains("\n    ticks = ") && whole.contains("\n    axis = "));
    CHECK(hover(edit, lineOf("g_motor.ticks = n;"), "ticks").startsWith("g_motor.ticks = "));
    CHECK(hover(edit, increment, "n =").isEmpty()); // a local variable has no place while the core runs
    CHECK(gdb.state() == State::Offline && !status().contains("halted"));

    auto *source = d.source();
    const auto selected = [&] { return source->current()->textCursor().selectedText(); };
    QElapsedTimer lookup;
    lookup.start();
    QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::ControlModifier, placeOf(edit, increment, "g_counter"));
    std::printf("      found in %lld ms\n", static_cast<long long>(lookup.elapsed()));
    CHECK(edit->cursorLine() == lineOf("volatile uint32_t g_counter;") && selected() == "g_counter");
    QTest::keyClick(&w, Qt::Key_Left, Qt::AltModifier);
    CHECK(edit->cursorLine() == increment);
    QTest::keyClick(&w, Qt::Key_Right, Qt::AltModifier);
    CHECK(edit->cursorLine() == lineOf("volatile uint32_t g_counter;"));
    // From the keyboard, into another file, and back.
    QTest::mouseClick(edit->viewport(), Qt::LeftButton, {}, placeOf(edit, lineOf("bmd_write(&audio_in, block"), "bmd_write"));
    QTest::keyClick(&w, Qt::Key_F12);
    CHECK(source->current() != edit && source->current()->path().endsWith("bmd_stream.h") && selected() == "bmd_write");
    w.grab().save(shots + "/definition.png");
    QTest::keyClick(&w, Qt::Key_Left, Qt::AltModifier);
    CHECK(source->current() == edit && edit->cursorLine() == lineOf("bmd_write(&audio_in, block"));
    // A macro is not in the debug info, which it says. It stays where it is.
    QString said;
    const auto listening = QObject::connect(&d, &Debugger::message, [&](const QString &m) { said = m; });
    QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::ControlModifier, placeOf(edit, lineOf("sinf((float)(n % SINE_TICKS)"), "SINE_TICKS"));
    CHECK(said.contains("SINE_TICKS is not in the debug info") && source->current() == edit);
    QObject::disconnect(listening);

    // Instructions between the lines, without halting the core.
    const auto isOn = [&](int line) { return edit->hasInstructions(line); };
    auto *side = edit->findChildren<QWidget *>(Qt::FindDirectChildrenOnly).last();
    for (auto *c : edit->findChildren<QWidget *>(Qt::FindDirectChildrenOnly))
        if (c->geometry().width() == edit->marginRect(1).width())
            side = c;
    edit->showLine(increment);
    QElapsedTimer taken;
    taken.start();
    QTest::mouseClick(side, Qt::LeftButton, {}, edit->boxRect(increment).center());
    WAIT(isOn(increment));
    std::printf("      after %lld ms\n", static_cast<long long>(taken.elapsed()));
    for (const auto &i : edit->instructions().at(increment))
        std::printf("      %s\n", qPrintable(i.text));
    CHECK(edit->instructions().at(increment).front().text.contains("ldr") && gdb.state() == State::Offline && gdb.breakpoints().empty());
    d.showFunctionInstructions(edit, increment);
    WAIT(edit->instructions().size() > 5);
    edit->showLine(increment);
    w.grab().save(shots + "/instructions.png");
    edit->hideInstructions();
    CHECK(edit->instructions().empty() && edit->cursorLine() == increment);

    // A click in the margin while the core runs.
    const int toneLine = lineOf("block[i][0] = "), frameLine = lineOf("block[i][1] = ");
    edit->showLine(toneLine);
    auto *margin = edit->findChildren<QWidget *>(Qt::FindDirectChildrenOnly).last();
    for (auto *c : edit->findChildren<QWidget *>(Qt::FindDirectChildrenOnly))
        if (c->geometry().width() == edit->marginRect(1).width())
            margin = c;
    QTest::mouseClick(margin, Qt::LeftButton, {}, edit->marginRect(toneLine).center());
    WAIT(gdb.breakpoints().size() == 1);
    CHECK(gdb.breakpoints()[0].line == toneLine);
    WAIT(halted());
    std::printf("      %s\n", qPrintable(status()));
    CHECK(status().contains("breakpoint at"));
    CHECK(frame(0).function == "audio_block" && frame(0).line == toneLine);
    CHECK(frame(1).function == "SysTick_Handler");
    CHECK(gdb.breakpoints()[0].hits == 1);
    // GDB knows local variables as well.
    const QString tip = hover(edit, toneLine, "i]");
    std::printf("      %s\n", qPrintable(tip));
    CHECK(tip.startsWith("i = ") && tip.contains('\n'));
    CHECK(hover(edit, increment, "g_counter").endsWith("\nuint32_t"));
    QToolTip::hideText();
    WAIT(local("i") && local("block"));
    CHECK(local("i") && local("i")->text(1) == "0");
    if (auto *block = local("block")) {
        CHECK(block->childIndicatorPolicy() == QTreeWidgetItem::ShowIndicator || block->childCount() > 0);
        block->setExpanded(true);
        WAIT(local("block") && local("block")->childCount() > 0);
    }
    w.plot()->setSpan(1);
    QTest::qWait(150);
    w.grab().save(shots + "/source.png");

    // One instruction at a time, with a breakpoint on one.
    d.toggleInstructions(edit, toneLine);
    WAIT(isOn(toneLine));
    const auto rows = edit->instructions().at(toneLine);
    size_t at = 0; // a loop can have some of the line elsewhere
    while (at < rows.size() && rows[at].address != frame(0).address)
        at++;
    CHECK(at + 3 < rows.size());
    gdb.stepInstruction();
    WAIT(halted() && frame(0).address == rows[at + 1].address);
    QTest::mouseClick(side, Qt::LeftButton, {}, edit->marginRect(toneLine, int(at) + 2).center());
    WAIT(gdb.breakpoints().size() == 2 && gdb.breakpoints()[1].addresses.contains(rows[at + 2].address));
    w.grab().save(shots + "/instruction.png");
    QTest::keyClick(&w, Qt::Key_F8);
    WAIT(halted() && frame(0).address == rows[at + 2].address);
    QTest::mouseClick(side, Qt::LeftButton, {}, edit->marginRect(toneLine, int(at) + 2).center());
    WAIT(gdb.breakpoints().size() == 1);
    d.toggleInstructions(edit, toneLine);
    QTest::keyClick(&w, Qt::Key_F8); // around to the line again
    WAIT(halted() && frame(0).address == rows[at].address && local("i"));

    // Stepping. The opened array stays open.
    QTest::keyClick(&w, Qt::Key_F10);
    WAIT(halted() && frame(0).line == frameLine);
    WAIT(local("block") && local("block")->childCount() > 0);
    const auto boldBlock = [&] {
        const auto *b = local("block");
        for (int i = 0; b && i < b->childCount(); i++)
            for (int k = 0; k < b->child(i)->childCount(); k++)
                if (b->child(i)->child(k)->font(1).bold())
                    return true;
        return false;
    };
    WAIT(local("block") && local("block")->childCount() == 24);
    local("block")->child(0)->setExpanded(true);
    WAIT(local("block")->child(0)->childCount() == 2);
    CHECK(!boldBlock());
    gdb.evaluate("block[0][0] = 12345", [](const QString &) { });
    QTest::keyClick(&w, Qt::Key_F10); // the values are read again, and one is new
    WAIT(halted() && boldBlock());
    QTest::keyClick(&w, Qt::Key_F8);
    WAIT(halted() && frame(0).line == toneLine && local("i"));

    QString value;
    gdb.evaluate("s_frame % 48u", [&](const QString &v) { value = v; });
    WAIT(!value.isEmpty());
    CHECK(value.toInt() < 48);

    // The caller's frame.
    d.stack()->setCurrentItem(d.stack()->topLevelItem(1));
    WAIT(local("n") && !local("i"));
    CHECK(gdb.currentFrame() == 1);
    w.grab().save(shots + "/source-caller.png");
    d.stack()->setCurrentItem(d.stack()->topLevelItem(0));
    WAIT(local("i"));

    // A condition, set from a halted core.
    gdb.setCondition(gdb.breakpoints()[0].number, "s_frame % 240 == 48");
    WAIT(gdb.breakpoints()[0].condition == "s_frame % 240 == 48");
    gdb.resume();
    WAIT(gdb.state() == State::Running);
    QElapsedTimer wait;
    wait.start();
    WAIT(halted());
    std::printf("      the condition came true after %lld ms\n", static_cast<long long>(wait.elapsed()));
    gdb.evaluate("s_frame % 240", [&](const QString &v) { value = v; });
    WAIT(value == "48");
    // One that is never true keeps halting the core. Interrupting has to work all the same.
    gdb.setCondition(gdb.breakpoints()[0].number, "s_frame == 1");
    gdb.resume();
    for (int i = 0; i < 5; i++) {
        WAIT(gdb.state() == State::Running);
        QTest::qWait(130 + 37 * i);
        gdb.interrupt();
        WAIT(halted());
        gdb.resume();
    }
    WAIT(gdb.state() == State::Running);
    gdb.interrupt();
    WAIT(halted());
    gdb.setCondition(gdb.breakpoints()[0].number, "nonsense ==");
    QTest::qWait(200);
    CHECK(gdb.breakpoints()[0].condition == "s_frame == 1");
    gdb.setCondition(gdb.breakpoints()[0].number, {});
    gdb.resume();
    CHECK(gdb.state() == State::Running);
    WAIT(halted() && frame(0).line == toneLine);

    // Remove it. Then into a function in another file, out of it again, and run on.
    d.toggleBreakpoint(path, toneLine);
    CHECK(gdb.breakpoints().empty());
    QString rtt;
    for (const QString &file : gdb.sources())
        if (file.endsWith("/SEGGER_RTT.c"))
            rtt = file;
    if (auto *other = d.source()->open(rtt)) { // only there if the program was built with RTT
        const QStringList lines = other->toPlainText().split('\n');
        int line = 0;
        for (int i = 0; i < lines.size() && !line; i++)
            if (lines[i].startsWith("unsigned SEGGER_RTT_Write(") && !lines[i].contains(';'))
                line = i + 1;
        d.source()->open(path);
        d.toggleBreakpoint(rtt, line);
        WAIT(gdb.breakpoints().size() == 1);
        gdb.resume();
        WAIT(halted() && frame(0).function == "SEGGER_RTT_Write");
        CHECK(d.source()->current() == other);
        CHECK(!other->extraSelections().isEmpty() && edit->extraSelections().isEmpty());
        gdb.removeBreakpoint(gdb.breakpoints()[0].number);
        QTest::keyClick(&w, Qt::Key_F11, Qt::ShiftModifier);
        WAIT(halted() && frame(0).function != "SEGGER_RTT_Write");
        std::printf("      stepped out to %s line %d\n", qPrintable(frame(0).function), frame(0).line);
        CHECK(d.source()->current() == edit);
    }
    QTest::keyClick(&w, Qt::Key_F8);
    WAIT(gdb.state() == State::Running);
    const uint64_t resumed = w.history().end();
    QTest::qWait(500);
    CHECK(gdb.state() == State::Running && w.history().end() > resumed + 3000);

    // Changing breakpoints on the fly halts only briefly, and the views do not notice.
    int shown = 0;
    const auto count = QObject::connect(&gdb, &GdbSession::framesChanged, [&] { shown++; });
    const int idleLine = lineOf("void Fault_Handler(void)") + 1; // never runs
    const uint64_t before = w.history().end();
    d.toggleBreakpoint(path, idleLine + 1);
    WAIT(gdb.breakpoints().size() == 1);
    QTest::qWait(600);
    CHECK(gdb.state() == State::Running && shown == 0);
    double gap = 0;
    for (uint64_t i = before; i + 1 < w.history().end(); i++)
        gap = std::max(gap, w.history().time(i + 1) - w.history().time(i));
    std::printf("      setting a breakpoint paused the core for at most %.0f ms\n", gap * 1000);
    CHECK(gap < 0.2);
    QObject::disconnect(count);

    // Halt anywhere, step an instruction, and let it go.
    QTest::keyClick(&w, Qt::Key_F8);
    WAIT(halted());
    const uint32_t pc = frame(0).address;
    gdb.stepInstruction();
    WAIT(halted() && frame(0).address != pc);
    w.showSource(false);
    CHECK(gdb.state() == State::Halted); // refused while GDB is in charge

    // Stop from halted: the core runs on. Then reconnect: the breakpoint is still there.
    w.stop();
    CHECK(gdb.state() == State::Offline && gdb.breakpoints().size() == 1);
    const int tickLine = lineOf("g_motor.phase = ");
    d.toggleBreakpoint(path, tickLine);
    WAIT(gdb.breakpoints().size() == 2);
    w.start();
    WAIT(halted() && frame(0).line == tickLine);
    CHECK(w.history().end() > 0);
    // Stop while running, and once more.
    d.toggleBreakpoint(path, tickLine);
    gdb.resume();
    WAIT(gdb.state() == State::Running);
    w.stop();
    CHECK(gdb.state() == State::Offline);
    w.start();
    WAIT(gdb.state() == State::Running);
    QTest::qWait(300);
    CHECK(gdb.state() == State::Running && !w.history().empty());

    // GDB dying is not the end of the session.
    const auto process = gdb.findChild<QProcess *>();
    CHECK(process);
    if (process)
        process->kill();
    WAIT(gdb.state() == State::Off);
    WAIT(gdb.state() == State::Offline && gdb.breakpoints().size() == 1);
    w.toggleHalt();
    WAIT(halted());
    w.stop();

    // The user is asked what to do with a halted core.
    int asked = 0;
    const auto answer = [&](const char *button, bool always = false) {
        QTimer::singleShot(300, &w, [&, button, always] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            asked++;
            if (asked == 1)
                box->grab().save(shots + "/when-halted.png");
            box->checkBox()->setChecked(always);
            for (auto *b : box->buttons())
                if (b->text().remove('&') == button)
                    return b->click();
            std::printf("FAIL  no button %s\n", button), failures++;
            box->reject();
        });
    };
    const auto running = [&] { return w.sampler().status().state == probe::LiveSampler::State::Running; };
    const auto pressStop = [&] {
        std::printf("      active: %d\n", w.isActiveWindow());
        w.activateWindow(); // a question can leave it without the focus here
        (void)QTest::qWaitForWindowActive(&w, 1000);
        QTest::keyClick(&w, Qt::Key_F5);
    };
    const auto haltIt = [&] {
        w.start();
        (void)QTest::qWaitFor([&] { return running() && gdb.state() == State::Running; }, 4000);
        w.toggleHalt();
        return QTest::qWaitFor(halted, 4000);
    };
    CHECK(haltIt());
    answer("Cancel");
    pressStop();
    CHECK(asked == 1 && running() && halted());
    answer("Cancel");
    CHECK(!w.close() && w.isVisible() && asked == 2 && running());
    const uint32_t stoppedAt = frame(0).address;
    answer("Leave it halted");
    pressStop();
    CHECK(asked == 3 && !running());
    QTest::qWait(1000);
    w.start();
    WAIT(halted() && frame(0).address == stoppedAt); // as if nothing had happened
    answer("Let it run", true);
    pressStop();
    CHECK(asked == 4 && !running());
    w.start();
    WAIT(gdb.state() == State::Running);
    pressStop(); // nothing to ask while it runs
    CHECK(asked == 4 && !running() && haltIt());
    pressStop(); // and it is remembered
    CHECK(asked == 4 && !running());
    QSettings().remove("whenHalted");
    w.start();
    WAIT(gdb.state() == State::Running);
    CHECK(haltIt());
    answer("Leave it halted");
    CHECK(w.close() && asked == 5 && !running());
    w.show();
    w.start();
    WAIT(halted());
    w.stop();

    // Plot from the source.
    CHECK(w.setPlotted("g_sine", false));
    QMenu menu;
    emit d.expressionMenu(&menu, "g_motor.phase");
    CHECK(menu.actions().size() == 3 && menu.actions()[0]->text() == "Watch g_motor.phase");
    menu.actions().value(1)->trigger();
    CHECK(w.history().variables().size() == 2 && w.history().variables()[1].name == "g_motor.phase");

    // A new session remembers the breakpoints.
    window.reset();
    MainWindow again;
    again.show();
    CHECK(again.openElf(argv[1]));
    again.showSource(true);
    WAIT(again.debugger()->gdb().breakpoints().size() == 1);
    CHECK(again.debugger()->breakpointPanel()->count() == 1);
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
