// A bootloader and an application in the board, and what happens when the application crashes.
// stages_test FOLDER_WITH_ELFS SCREENSHOT_DIR. Overwrites the start of the board's flash!
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/variable_model.h"
#include "app/variable_panel.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QHelpEvent>
#include <QLabel>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTextBlock>
#include <QToolTip>
#include <QTreeWidget>
#include <cstdio>

using namespace probe;
using Session = GdbSession::State;
using Core = RunControl::State;
static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv); // the packs are in the real data folder, but the settings must not be
    if (argc < 3)
        return std::puts("usage: stages_test FOLDER_WITH_ELFS SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("stages-test");
    const QString folder = QFileInfo(argv[1]).absoluteFilePath(), shots = argv[2];
    const QString appElf = folder + "/app.elf", bootElf = folder + "/boot.elf", otherElf = folder + "/app-other.elf";

    std::optional<Chip> board;
    for (const QString &pack : findPacks())
        for (const Chip &c : chipsIn(pack))
            if (!board && c.name.startsWith("MCXN947"))
                board = c;
    if (!board)
        return std::puts("FAIL  no pack for the MCXN947. Install it: pyocd pack install mcxn947"), 1;

    auto window = std::make_unique<MainWindow>();
    window->resize(1500, 900);
    window->show();
    MainWindow &w = *window;
    auto &gdb = w.debugger()->gdb();
    const auto status = [&] {
        QString all;
        for (auto *l : w.statusBar()->findChildren<QLabel *>())
            all += l->text() + ' ';
        return all;
    };
    const auto show = [&](const char *what) { std::printf("      %s: %s\n", what, qPrintable(status())); };
    const auto programmed = [&] {
        w.program();
        CHECK(QTest::qWaitFor([&] { return !w.programming(); }, 30000));
        std::printf("      %s\n", qPrintable(w.statusBar()->currentMessage()));
        return w.programError().isEmpty();
    };
    const auto poke = [&](const char *elf, const char *name, const char *value) { // as in the variable tree
        w.showProgram(folder + "/" + elf);
        auto *model = w.variables()->model();
        for (int i = 0; i < model->rowCount(); i++)
            if (model->index(i, 0).data().toString() == name) {
                CHECK(QTest::qWaitFor([&] { return (model->index(i, VariableModel::Value).flags() & Qt::ItemIsEditable) != 0; }, 3000));
                return model->setData(model->index(i, VariableModel::Value), value);
            }
        return false;
    };
    const auto halted = [&] { return gdb.state() == Session::Halted && !gdb.frames().empty(); };

    std::puts("-- both written at once, and the application runs");
    CHECK(w.openElf(appElf) && w.addProgram(bootElf));
    CHECK(w.programs() == QStringList({appElf, bootElf}));
    w.setChip(*board);
    w.setProgramAll(true);
    CHECK(w.setPlotted("g_counter", true));
    CHECK(programmed());
    WAIT(w.runningProgram() == appElf || w.runningProgram() == bootElf);
    if (w.runningProgram() == bootElf) { // it remembers an earlier crash
        CHECK(poke("boot.elf", "g_leave", "1"));
        w.showProgram(appElf);
    }
    WAIT(w.runningProgram() == appElf);
    CHECK(w.shownProgram() == appElf && w.status().restarts == 0);
    show("running");
    CHECK(status().contains("in app.elf") && !status().contains("⚠"));

    std::puts("-- it crashes, resets and ends up in the bootloader. The connection survives");
    CHECK(poke("app.elf", "g_crash", "1"));
    WAIT(w.runningProgram() == bootElf);
    CHECK(w.status().state == LiveSampler::State::Running && w.status().restarts == 1);
    WAIT(status().contains("in boot.elf"));
    show("crashed");
    CHECK(status().contains("was reset at") && status().contains("values of app.elf may be"));
    const auto from = w.history().end();
    WAIT(w.history().end() > from + 1000);

    std::puts("-- halting there shows the bootloader's source, although the application is open");
    w.showSource(true);
    WAIT(!gdb.sources().isEmpty());
    w.toggleHalt();
    WAIT(halted());
    CHECK(gdb.frames()[0].function == "wait_for_update" && gdb.frames()[0].file.endsWith("/boot.c"));
    CHECK(gdb.frames().size() > 1 && gdb.frames()[1].function == "main");
    WAIT(w.shownProgram() == bootElf && w.runningProgram() == bootElf);
    auto *source = w.debugger()->source();
    CHECK(source->current() && source->current()->path().endsWith("/boot.c"));
    show("halted");
    CHECK(status().contains("wait_for_update") && status().contains("boot.c") && status().contains("in boot.elf") && !status().contains("may be left over"));
    // Its own variables, of which one has the same name as the application's.
    const auto value = [&](const char *name) {
        auto *model = w.variables()->model();
        for (int i = 0; i < model->rowCount(); i++)
            if (model->index(i, 0).data().toString() == name)
                return model->index(i, VariableModel::Value).data().toString();
        return QString("none");
    };
    WAIT(value("g_state") == "WAITING_FOR_UPDATE (1)" || value("g_state").startsWith("WAITING_FOR_UPDATE"));
    CHECK(value("g_crash") == "none");
    const auto hover = [&](const char *line, const char *name) {
        SourceEdit *e = source->current();
        QTextBlock block = e->document()->begin();
        while (block.isValid() && !block.text().contains(line))
            block = block.next();
        const QTextCursor before = e->textCursor();
        QTextCursor c(block);
        c.setPosition(block.position() + int(block.text().indexOf(name)) + 1);
        e->setTextCursor(c);
        const QPoint at = e->cursorRect().center() + QPoint(1, 0);
        e->setTextCursor(before);
        QToolTip::hideText();
        QTest::qWait(400);
        QHelpEvent event(QEvent::ToolTip, at, e->viewport()->mapToGlobal(at));
        QCoreApplication::sendEvent(e->viewport(), &event);
        (void)QTest::qWaitFor([] { return !QToolTip::text().isEmpty(); }, 1000);
        return QToolTip::text();
    };
    const QString tip = hover("g_counter = g_counter + 1;", "g_counter");
    std::printf("      %s\n", qPrintable(tip));
    CHECK(tip.contains("boot.elf") && tip.section(" = ", 1).section('\n', 0, 0) == value("g_counter"));
    QToolTip::hideText();
    w.grab().save(shots + "/stages.png");
    w.debugger()->goToDefinition("g_counter", source->current()->cursorLine());
    CHECK(source->current()->path().endsWith("/boot.c")); // not the one in app.c
    gdb.stepOver();
    WAIT(gdb.stopReason() == "end-stepping-range" && halted());
    CHECK(w.shownProgram() == bootElf);

    std::puts("-- a breakpoint in the application, set while in the bootloader");
    w.debugger()->addBreakpoint("work", GdbSession::Breakpoint::Kind::Code);
    WAIT(gdb.breakpoints().size() == 1 && gdb.breakpoints()[0].addresses.size() == 1);
    CHECK(poke("boot.elf", "g_leave", "1"));
    w.toggleHalt();
    WAIT(halted() && gdb.stopReason() == "breakpoint-hit");
    CHECK(gdb.frames()[0].function == "work" && gdb.frames()[0].file.endsWith("/app.c"));
    WAIT(w.shownProgram() == appElf && source->current()->path().endsWith("/app.c"));
    show("at the breakpoint");
    gdb.removeBreakpoint(gdb.breakpoints()[0].number);

    std::puts("-- breakpoints still work after a crash");
    w.debugger()->addBreakpoint("wait_for_update", GdbSession::Breakpoint::Kind::Code);
    WAIT(gdb.breakpoints().size() == 1);
    CHECK(poke("app.elf", "g_crash", "1"));
    w.toggleHalt();
    WAIT(halted() && gdb.frames()[0].function != "work");
    if (gdb.faulted()) { // GDB stops at the fault itself
        show("at the fault");
        CHECK(gdb.frames()[size_t(gdb.currentFrame())].function == "store");
        w.toggleHalt();
        WAIT(halted() && gdb.stopReason() == "breakpoint-hit");
    }
    CHECK(gdb.frames()[0].function == "wait_for_update");
    WAIT(w.shownProgram() == bootElf);
    show("in the bootloader");
    gdb.removeBreakpoint(gdb.breakpoints()[0].number);

    std::puts("-- added while it is halted there: the names appear, and it stays halted");
    CHECK(w.status().restarts == 2);
    w.removeProgram(bootElf);
    WAIT(status().contains("not in app.elf"));
    show("without its ELF");
    CHECK(halted() && w.shownProgram() == appElf);
    CHECK(w.addProgram(bootElf));
    WAIT(w.shownProgram() == bootElf && halted() && gdb.frames()[0].function == "wait_for_update");
    CHECK(w.status().core == Core::Halted);

    std::puts("-- two programs for the same place: the one that is in the target counts");
    CHECK(w.addProgram(otherElf));
    CHECK(poke("boot.elf", "g_leave", "1"));
    w.debugger()->addBreakpoint("work", GdbSession::Breakpoint::Kind::Code);
    WAIT(gdb.breakpoints().size() == 1);
    w.toggleHalt();
    WAIT(halted() && gdb.stopReason() == "breakpoint-hit");
    WAIT(w.shownProgram() == appElf);
    CHECK(!status().contains("does not hold"));
    gdb.removeBreakpoint(gdb.breakpoints()[0].number);
    w.stop();
    // Now with the other one in the target.
    CHECK(w.openElf(otherElf) && w.programs().size() == 1);
    w.setChip(*board);
    w.setProgramAll(false);
    CHECK(programmed());
    w.stop();
    CHECK(w.openElf(appElf) && w.programs() == QStringList({appElf, bootElf, otherElf})); // remembered
    w.start();
    WAIT(w.runningProgram() == otherElf);
    show("the other one");
    CHECK(!status().contains("does not hold"));
    w.toggleHalt();
    WAIT(halted() && w.shownProgram() == otherElf);
    show("halted");
    CHECK(w.status().core == Core::Halted && gdb.frames().back().function == "main");
    // It cannot be written along with the one in its place.
    w.setProgramAll(true);
    w.program();
    CHECK(!w.programming() && w.programError().contains("same place"));
    std::printf("      %s\n", qPrintable(w.programError()));

    std::puts("-- and back, with a stop at main");
    w.removeProgram(otherElf);
    w.setStopAtMain(true);
    CHECK(programmed());
    WAIT(halted() && gdb.frames()[0].function == "main");
    WAIT(w.shownProgram() == appElf);
    show("at main");
    w.findChild<QAction *>("resetHalt")->trigger();
    WAIT(w.shownProgram() == bootElf);
    show("after reset and halt");
    CHECK((w.status().pc & ~1u) == readImage(bootElf.toStdString()).entry);

    std::puts("-- a bootloader without an application, so that it resets over and over");
    w.stop();
    w.setStopAtMain(false);
    w.setProgramAll(false);
    CHECK(w.openElf(folder + "/broken.elf") && w.addProgram(bootElf));
    w.setChip(*board);
    (void)programmed(); // it may not get far enough to be called running
    WAIT(w.status().state == LiveSampler::State::Running && w.status().restarts > 3);
    QTest::qWait(1500);
    show("resetting");
    CHECK(w.status().state == LiveSampler::State::Running && status().contains("was reset"));
    w.toggleHalt();
    WAIT(w.status().core == Core::Halted);
    WAIT(halted());
    show("caught");
    const unsigned caught = w.status().restarts;
    QTest::qWait(700);
    // The chip resets a core that has locked up once more, but then it stays put.
    CHECK(w.status().restarts <= caught + 1 && w.status().core == Core::Halted);
    CHECK(halted() && (gdb.frames()[0].address & ~1u) == (w.status().pc & ~1u)); // GDB has noticed
    w.stop();
    CHECK(w.openElf(appElf));
    CHECK(programmed());
    WAIT(w.runningProgram() == appElf || w.runningProgram() == bootElf);
    w.stop();
    window.reset();
    std::printf("%d failures\n", failures);
    return failures != 0;
}
