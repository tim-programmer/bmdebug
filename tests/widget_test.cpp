// Parts of the window by themselves, without a board.
#include "app/breakpoint_panel.h"
#include "app/fault_dialog.h"
#include "app/plot_widget.h"
#include "app/source_view.h"
#include "app/swo_dialog.h"
#include "app/terminal_panel.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTest>
#include <QTextBlock>
#include <QTimer>
#include <QTreeWidget>
#include <cstring>
#ifndef _WIN32
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#endif

class WidgetTest : public QObject {
    Q_OBJECT
private slots:
    void instructionsInSource()
    {
        SourceEdit edit("/src/test.c");
        const QStringList lines{"int a;", "/* a comment", "that goes on */", "int f(void)", "{", "return a;", "}"};
        edit.setPlainText(lines.join('\n'));
        edit.setCodeLines({4, 6, 7});
        edit.resize(600, 400);
        edit.ensurePolished();
        edit.grab();
        const auto lineText = [&](int block) { return edit.document()->findBlockByNumber(block).text(); };
        edit.setCurrentLine(6, true);
        edit.showInstructions(6, {{0x100, "ldr"}, {0x102, "bx"}});
        edit.showInstructions(4, {{0, "in f:"}, {0xfe, "push"}});
        QCOMPARE(edit.document()->blockCount(), 11);
        QVERIFY(lineText(4) == "in f:" && lineText(5) == "push" && lineText(7) == "return a;" && lineText(8) == "ldr" && lineText(10) == "}");
        QVERIFY(edit.isInstruction(4) && edit.isInstruction(9) && !edit.isInstruction(3) && !edit.isInstruction(7) && !edit.isInstruction(10));
        for (const int line : {1, 4, 5, 6, 7}) { // they keep their numbers
            edit.showLine(line);
            QVERIFY(edit.cursorLine() == line && edit.textCursor().block().text() == lines[line - 1] && !edit.cursorAddress());
        }
        edit.showLine(7);
        edit.showName("f"); // from below, over the instructions
        QVERIFY(edit.cursorLine() == 4 && edit.textCursor().selectedText() == "f");
        edit.setTextCursor(QTextCursor(edit.document()->findBlockByNumber(9)));
        QVERIFY(edit.cursorLine() == 6 && edit.cursorAddress() == 0x102 && edit.cursorExpression().isEmpty());

        // In the margin: the box, the line and an instruction.
        QWidget *margin = nullptr;
        for (auto *c : edit.findChildren<QWidget *>(Qt::FindDirectChildrenOnly))
            if (c != edit.viewport() && c->width() == edit.marginRect(1).width())
                margin = c;
        QVERIFY(margin);
        QSignalSpy toggled(&edit, &SourceEdit::instructionsToggled), clicked(&edit, &SourceEdit::marginClicked), address(&edit, &SourceEdit::addressClicked);
        const auto click = [&](QPoint at) { QTest::mouseClick(margin, Qt::LeftButton, {}, at); };
        click(edit.boxRect(6).center());
        QVERIFY(toggled.size() == 1 && toggled[0][0] == 6 && clicked.isEmpty());
        click(edit.marginRect(6).center());
        QVERIFY(clicked.size() == 1 && clicked[0][0] == 6);
        click(edit.boxRect(5).center()); // without code it has no box
        QVERIFY(clicked.size() == 2 && clicked[1][0] == 5);
        click(edit.marginRect(6, 1).center());
        click(edit.marginRect(4, 0).center()); // only a heading
        QVERIFY(address.size() == 1 && address[0][0].toUInt() == 0x102 && toggled.size() == 1);

        edit.showInstructions(6, {{0x200, "nop"}}); // others
        QVERIFY(lineText(8) == "nop" && lineText(9) == "}");
        edit.hideInstructions();
        QCOMPARE(edit.toPlainText(), lines.join('\n'));
    }

    void builtInStops()
    {
        using Kind = GdbSession::Breakpoint::Kind;
        BreakpointPanel panel;
        panel.setBuiltIns({{"Any fault", "", "", true}, {"Reset", "", "", false}});
        const auto text = [&] {
            QString all;
            for (int i = 0; i < panel.tree()->topLevelItemCount(); i++)
                all += panel.tree()->topLevelItem(i)->text(0) + (panel.tree()->topLevelItem(i)->checkState(0) == Qt::Checked ? "+ " : "- ");
            return all;
        };
        GdbSession::Breakpoint a, b;
        a.number = 1, a.kind = b.kind = Kind::Write, a.expression = "a";
        b.number = 2, b.expression = "b";
        QCOMPARE(text(), "Any fault+ Reset- ");
        panel.show({a, b});
        QVERIFY(text() == "a+ b+ Any fault+ Reset- " && panel.count() == 2);
        QSignalSpy toggled(&panel, &BreakpointPanel::builtInToggled), removed(&panel, &BreakpointPanel::removeRequested), enabled(&panel, &BreakpointPanel::enableRequested);
        panel.tree()->topLevelItem(3)->setCheckState(0, Qt::Checked);
        QVERIFY(toggled.size() == 1 && toggled[0][0] == 1 && toggled[0][1] == true && enabled.isEmpty());
        panel.remove({panel.tree()->topLevelItem(0), panel.tree()->topLevelItem(2)}); // that one stays
        QVERIFY(removed.size() == 1 && removed[0][0] == 1);
        panel.show({b});
        panel.setBuiltIns({{"Any fault", "", "", false}, {"Reset", "", "", true}});
        QCOMPARE(text(), "b+ Any fault- Reset+ ");
        panel.show({});
        QCOMPARE(text(), "Any fault- Reset+ ");
        QVERIFY(toggled.size() == 1);
    }

    void markersSnap()
    {
        using K = probe::TargetEvent::Kind;
        const std::vector<probe::Variable> v{{"a", 0x20000000, probe::Type::U32}}, task{{"task", 0, probe::Type::U32}};
        History samples(1 << 12), writes(1 << 4), tasks(1 << 12);
        samples.setVariables(v);
        writes.setVariables(v);
        writes.setSteps(true);
        tasks.setVariables(task);
        for (int i = 0; i <= 1000; i++) {
            samples.append(v, std::vector<double>{i * 0.001, 1});
            tasks.append(task, std::vector<double>{i * 0.001, i < 700 ? 1.0 : 2.0});
        }
        writes.append(v, std::vector<double>{0.3001, 1, 0.9, 2});
        PlotWidget plot({&samples, &writes});
        plot.resize(1000, 400);
        plot.setSpan(1);
        plot.setPaused(true);
        plot.setResets({0.5});
        plot.setTaskHistory(&tasks);
        plot.grab();
        const double left = QFontMetricsF(plot.font()).horizontalAdvance("-4294967295") + 12, perPixel = 1 / (plot.width() - 14 - left);
        QCOMPARE(plot.viewEnd(), 1.0);
        // Drags marker A to so many pixels from `t`, and says where it is then.
        const auto drag = [&](double t, int pixels, Qt::KeyboardModifiers keys = {}) {
            plot.setMarkers(std::pair(0.1, 0.05));
            const auto at = [&](double time) { return QPoint(qRound(left + time / perPixel), 200); };
            QTest::mousePress(&plot, Qt::LeftButton, {}, at(0.1));
            const QPointF to = at(t) + QPoint(pixels, 0);
            QMouseEvent move(QEvent::MouseMove, to, plot.mapToGlobal(to), Qt::NoButton, Qt::LeftButton, keys);
            QApplication::sendEvent(&plot, &move);
            QTest::mouseRelease(&plot, Qt::LeftButton, {}, to.toPoint());
            return plot.markers()->first;
        };
        const auto free = [&](double at, double t, int pixels) { return at != t && std::abs(at - t - pixels * perPixel) <= perPixel; };
        for (const double t : {0.3001, 0.5, 0.7}) { // a write, a reset, another task
            QCOMPARE(drag(t, 6), t);
            QCOMPARE(drag(t, -6), t);
            QVERIFY(free(drag(t, 12), t, 12) && free(drag(t, 6, Qt::ShiftModifier), t, 6));
        }
        QVERIFY(free(drag(0.4, 3), 0.4, 3)); // samples are not events
        plot.setTrigger(Trigger::Setup{}, 0.4);
        QCOMPARE(drag(0.4, 3), 0.4);
        plot.setTrigger({});

        // These take the place of the tasks' timeline.
        EventLog log;
        log.add({{.kind = K::TaskRuns, .id = 1, .time = 0.01}, {.kind = K::InterruptEnter, .id = 40, .time = 0.2}, {.kind = K::InterruptExit, .time = 0.21},
                 {.kind = K::Message, .value = 1, .time = 0.4, .text = "here"}, {.kind = K::MarkStart, .id = 5, .time = 0.6}, {.kind = K::MarkStop, .id = 5, .time = 0.65},
                 {.kind = K::TaskReady, .id = 2, .time = 0.75}, {.kind = K::TaskRuns, .id = 2, .time = 0.8}});
        plot.setEvents(&log);
        plot.grab();
        for (const double t : {0.2, 0.21, 0.4, 0.5, 0.6, 0.65, 0.75, 0.8, 0.9})
            QCOMPARE(drag(t, 3), t);
        QVERIFY(free(drag(0.7, 3), 0.7, 3));
        const double between = drag(0.2, 6); // the nearer one of two
        QCOMPARE(between, 6 * perPixel > 0.0055 ? 0.21 : 0.2);
    }

    void crowdedPlot()
    {
        std::vector<probe::Variable> vars;
        for (int i = 0; i < 8; i++)
            vars.push_back({"signal" + std::to_string(i), 0x20000000 + 4 * unsigned(i)});
        History samples(128);
        samples.setVariables(vars);
        for (int i = 0; i <= 100; i++)
            samples.append(vars, std::vector<double>{i / 10.0, 1, 2, 3, 4, 5, 6, 7, 8});
        PlotWidget plot({&samples});
        plot.resize(600, 230);
        plot.setStatistics(true);
        plot.show();
        plot.grab();
        auto *bar = plot.findChild<QScrollBar *>();
        QVERIFY(bar && bar->isVisible() && bar->pageStep() > 0);
        QCOMPARE(bar->maximum() + bar->pageStep(), 8);
        QTest::keyClick(&plot, Qt::Key_Down);
        QCOMPARE(bar->value(), 1);
        QVERIFY(!plot.paused());

        // The first visible lane is no longer signal0.
        size_t removed = vars.size();
        connect(&plot, &PlotWidget::removeRequested, &plot, [&](size_t lane) { removed = lane; });
        QTimer::singleShot(0, &plot, [&] {
            if (auto *menu = plot.findChild<QMenu *>()) {
                menu->setActiveAction(menu->actions().first());
                QTest::keyClick(menu, Qt::Key_Return);
            }
        });
        const QPoint at(150, 10);
        QContextMenuEvent event(QContextMenuEvent::Mouse, at, plot.mapToGlobal(at));
        QApplication::sendEvent(&plot, &event);
        QCOMPARE(removed, 1u);

        for (int i = 0; i < 4; i++) {
            QWheelEvent wheel(at, plot.mapToGlobal(at), {}, {0, -30}, {}, Qt::ShiftModifier, Qt::ScrollUpdate, false);
            QApplication::sendEvent(&plot, &wheel);
        }
        QCOMPARE(bar->value(), 2); // a wheel step, in four smaller movements
        QCOMPARE(plot.span(), 1.);
        QTest::keyClick(&plot, Qt::Key_Left);
        QVERIFY(plot.paused());
        QCOMPARE(plot.viewEnd(), 9.9);
        QTest::keyClick(&plot, Qt::Key_Plus);
        QCOMPARE(plot.span(), 0.8);
        QCOMPARE(plot.viewEnd(), 9.8); // zoom around the middle
        QTest::keyClick(&plot, Qt::Key_Home);
        QCOMPARE(plot.viewEnd(), 0.8);
        QTest::keyClick(&plot, Qt::Key_End);
        QVERIFY(!plot.paused());
        QCOMPARE(plot.viewEnd(), 10.);

        plot.resize(300, 400);
        plot.setMarkers(std::pair(9.25, 9.75));
        plot.grab();
        QVERIFY(plot.markerNote().contains("9.250000") && plot.markerNote(true).contains("2 Hz"));
        QVERIFY(plot.laneNote(2, true).contains("\n") && plot.laneNote(2, true).contains("RMS 3"));
        plot.resize(900, 1250);
        plot.grab();
        QVERIFY(bar->isHidden() && bar->value() == 0);
        QCOMPARE(bar->pageStep(), 8);
    }

    void swoDialog()
    {
        SwoDialog dialog({true, 3'000'000, false, "", 0});
        QVERIFY(dialog.settings().on && dialog.settings().baud == 3'000'000 && dialog.okButton()->isEnabled() && dialog.settings().config().writes.empty());
        SwoDialog wrong({true, 2'000'000, true, "0x10 = 1\nnonsense", 16});
        QVERIFY(!wrong.okButton()->isEnabled());
        wrong.findChild<QPlainTextEdit *>()->setPlainText("0x10 = 1");
        QVERIFY(wrong.okButton()->isEnabled());
        const auto c = wrong.settings().config();
        QVERIFY(c.traceHz == 16'000'000 && c.writes.size() == 1);
    }

    void swoInTerminal()
    {
        TerminalPanel t;
        const auto bytes = [](const char *s) { return probe::Bytes(s, s + strlen(s)); };
        t.appendSwo(0, bytes("no"), 0); // it is off
        QCOMPARE(t.channel(), -1);
        t.setSwo(true);
        QCOMPARE(t.channel(), TerminalPanel::kSwo);
        t.appendSwo(0, bytes("one\n"), 0);
        t.appendSwo(3, bytes("three\n"), 0);
        QCOMPARE(t.output()->toPlainText(), "one\n");
        probe::RttChannels rtt; // comes up, and the choice stays
        rtt.up.resize(1);
        rtt.up[0].size = 100;
        t.setChannels(&rtt);
        QCOMPARE(t.channel(), TerminalPanel::kSwo);
        t.select(TerminalPanel::kSwo + 3);
        QCOMPARE(t.output()->toPlainText(), "one\nthree\n");
        t.setSwo(false);
        QCOMPARE(t.channel(), 0);
    }

    // With a pair of connected terminals of the system for a port and the board at its other end.
    void serialPorts()
    {
#ifdef _WIN32
        QSKIP("needs pseudo terminals");
#else
        struct Board {
            int file = ::posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
            std::string path;
            QByteArray all;
            Board()
            {
                if (::grantpt(file) == 0 && ::unlockpt(file) == 0)
                    path = ::ptsname(file);
            }
            ~Board() { ::close(file); }
            void print(const char *text) { QCOMPARE(::write(file, text, std::strlen(text)), ssize_t(std::strlen(text))); }
            QByteArray got()
            {
                char b[256];
                const ssize_t n = ::read(file, b, sizeof b);
                return all += n > 0 ? QByteArray(b, n) : QByteArray();
            }
        };
        auto board = std::make_unique<Board>();
        QVERIFY(!board->path.empty());
        const probe::SerialPortInfo esp{.path = board->path, .description = "USB JTAG", .vendor = 0x303A, .product = 0x1001, .serial = "AB:CD", .port = "usb:1-2", .interface = 0},
            other{.path = "/dev/nothing-here", .description = "Other", .vendor = 1, .product = 2, .serial = "a/b", .port = "usb:1-3", .interface = 2};
        std::vector<probe::SerialPortInfo> ports{other, esp};
        bool shown = false;
        std::optional<double> now = 12.34;
        std::optional<std::string> espressif;
        TerminalPanel t;
        t.show();
        t.setSurroundings({[&] { return shown; }, [&] { return now; }, [&] { return espressif; }, [&] { return ports; }});
        const auto text = [&] { return t.output()->toPlainText(); };
        QTest::qWait(150);
        QCOMPARE(t.channels()->count(), 0); // does not even look
        shown = true;
        QTRY_COMPARE(t.channels()->count(), 3);
        QVERIFY(t.channel() == -1 && !t.serial() && !t.input()->isEnabled()); // opens none by itself
        espressif = "XX"; // another one
        QTest::qWait(150);
        QVERIFY(!t.serial());
        espressif = "AB:CD";
        QTRY_VERIFY(t.serial());
        QVERIFY(t.channels()->currentText().endsWith("USB JTAG") && !t.speed()->isVisible() && t.serialId().isEmpty());

        QTest::qWait(100);
        board->print("\x1b[0;32mI (5) main: one\x1b[0m\r\ntw");
        QTRY_COMPARE(text(), "I (5) main: one\ntw");
        t.times()->setChecked(true);
        board->print("o\r\nthree\r\n");
        QTRY_COMPARE(text(), "I (5) main: one\ntwo\n     12.3  three\n");
        now.reset();
        board->print("four\r\n");
        QTRY_VERIFY(QRegularExpression("\n\\d\\d:\\d\\d:\\d\\d\\.\\d  four\n$").match(text()).hasMatch());
        t.times()->setChecked(false);
        QSignalSpy entered(&t, &TerminalPanel::entered);
        t.setEnding(2);
        QTest::keyClicks(t.input(), "hello");
        QTest::keyClick(t.input(), Qt::Key_Return);
        QTRY_COMPARE(board->got(), "hello\r\n");
        QVERIFY(t.input()->text().isEmpty() && entered.isEmpty());
        t.setEnding(0);

        // What is said about RTT has no place here, and its buffers do not take over.
        t.setNote("no RTT");
        QVERIFY(!t.note()->isVisible());
        probe::RttChannels rtt;
        rtt.up = {{"Terminal", 0x100, 0x200, 64}};
        t.setChannels(&rtt);
        QVERIFY(t.serial() && t.channels()->findText("Nothing") < 0);
        t.setChannels(nullptr);
        QVERIFY(t.serial());

        // Hidden, it lets go of the port.
        shown = false;
        QTest::qWait(200);
        t.clear();
        shown = true;
        QTest::qWait(200);
        board->print("again\n");
        QTRY_COMPARE(text(), "again\n");

        // Unplugged and back, under another name.
        ports = {other};
        board.reset();
        QTRY_VERIFY(t.note()->isVisible() && t.note()->text().contains("not plugged in"));
        QVERIFY(t.serial());
        QTest::keyClicks(t.input(), "x");
        QTest::keyClick(t.input(), Qt::Key_Return);
        QCOMPARE(t.input()->text(), "x"); // not lost
        t.input()->clear();
        const Board first; // takes the name of the one before
        board = std::make_unique<Board>();
        auto back = esp;
        back.path = board->path;
        QVERIFY(back.path != esp.path && back.id() == esp.id());
        ports = {other, back};
        QTRY_VERIFY(!t.channels()->currentText().isEmpty() && t.channels()->currentText().startsWith(QString::fromStdString(back.path).section('/', -1)));
        QTest::qWait(200);
        board->print("back\n");
        QTRY_VERIFY(text().endsWith("back\n"));
        QVERIFY(!t.note()->isVisible());

        // The user's own choice stays.
        espressif.reset();
        QTRY_VERIFY(!t.serial() && t.channel() == -1);
        t.chooseSerial("0001:0002/a/b/2", "/dev/old");
        QVERIFY(t.serial() && t.serialId() == "0001:0002/a/b/2" && t.serialName() == "/dev/nothing-here" && t.speed()->isVisible());
        QTRY_VERIFY(t.note()->isVisible() && t.note()->text().contains("/dev/nothing-here"));
        espressif = "";
        QTest::qWait(150);
        QVERIFY(t.serialId() == "0001:0002/a/b/2");
        // One that is not there yet.
        t.chooseSerial("0003:0004/S/1", "/dev/later");
        QTRY_VERIFY(t.note()->text().contains("/dev/later"));
        QCOMPARE(t.serialId(), "0003:0004/S/1");
        ports.push_back({.path = esp.path, .description = {}, .vendor = 3, .product = 4, .serial = "S", .port = {}, .interface = 1});
        QTRY_VERIFY(!t.note()->isVisible() || !t.note()->text().contains("plugged"));
        QCOMPARE(t.channels()->findData(t.channel()), t.channels()->currentIndex());
        QCOMPARE(t.serialName(), QString::fromStdString(esp.path));
        t.chooseSerial({}, {});
        QVERIFY(!t.serial());
#endif
    }

    void faultDialog()
    {
        FaultDialog dialog(nullptr);
        dialog.show({"Division by zero", "At f (a.c:3)", "", "", {{"CFSR", "0x02000000", ""}, {"DIVBYZERO", "", "division by zero", true}}, {{"PC", "0x00000100", "f"}}, {}, true, false});
        QVERIFY(dialog.isVisible());
        QCOMPARE(dialog.text(), "Division by zero\nAt f (a.c:3)\n\nCFSR             0x02000000\n  DIVBYZERO                  division by zero\n\nPC               0x00000100  f\n");
        dialog.setOld();
        QVERIFY(dialog.text().contains("has gone on"));
    }
};

int main(int argc, char **argv)
{
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("widget-test");
    WidgetTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "widget_test.moc"
