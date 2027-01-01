// Parts of the window by themselves, without a board.
#include "app/breakpoint_panel.h"
#include "app/fault_dialog.h"
#include "app/source_view.h"
#include "app/swo_dialog.h"
#include "app/terminal_panel.h"

#include <QApplication>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>
#include <QTextBlock>
#include <QTreeWidget>
#include <cstring>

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
