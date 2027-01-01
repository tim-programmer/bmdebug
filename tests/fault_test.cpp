// All kinds of faults, in the real window against the board:
// fault_test FAULTS_ELF SCREENSHOT_DIR [gdb|plain]. Loads the program (poc/faults) into RAM itself.
#include "probe/flash.h"
#include "app/debugger.h"
#include "app/fault_dialog.h"
#include "app/main_window.h"
#include "app/breakpoint_panel.h"
#include "app/variable_panel.h"
#include "probe/elf_format.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QFile>
#include <QLabel>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTest>
#include <QTreeWidget>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 3000))

using namespace probe;

struct Case {
    const char *name;
    int fault;
    const char *text, *function; // what must be said, and where
};
static const Case kCases[] = {
    {"undefined instruction", 1, "undefined instruction", "go_wrong"},
    {"division", 2, "division by zero", "go_wrong"},
    {"unaligned", 3, "unaligned access", "go_wrong"},
    {"bus read", 4, "no memory at 0x2f000010", "go_wrong"},
    {"bus write", 5, "no memory at 0x2f000020", "go_wrong"},
    {"memory protection", 6, "memory protection forbids access to 0x2002", "go_wrong"},
    {"jump into nowhere", 7, "jump to where no code can run", ""},
    {"no Thumb bit", 8, "jump to an address without the Thumb bit", ""},
    {"FPU off", 9, "switched off, such as the FPU", "go_wrong"},
    {"stack overflow", 10, "stack overflow", ""},
};

struct Options {
    bool separate = false, recover = false, inHandler = false, interrupt = false, process = false;
};

static void load(const char *path, const Program &p, int fault, const Options &o)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        throw std::runtime_error("cannot read the ELF");
    const QByteArray elf = f.readAll();
    const auto *header = reinterpret_cast<const Elf32_Ehdr *>(elf.constData());
    const auto *segments = reinterpret_cast<const Elf32_Phdr *>(elf.constData() + header->e_phoff);
    const auto connection = connect({});
    Memory &m = connection->memory();
    RunControl &core = connection->core();
    core.reset(true);
    for (int i = 0; i < header->e_phnum; i++)
        if (const auto &s = segments[i]; s.p_type == PT_LOAD && s.p_filesz) {
            if (s.p_paddr < 0x20000000 || s.p_paddr >= 0x20068000)
                throw std::runtime_error("not a program for RAM");
            m.writeBytes(s.p_paddr, {reinterpret_cast<const uint8_t *>(elf.constData()) + s.p_offset, s.p_filesz});
        }
    probe::clearInterrupts(m);
    m.write32(0xE000ED08, segments[0].p_paddr);
    core.writeRegister(16, 0x01000000);
    core.writeRegister(15, header->e_entry & ~1u);
    core.resume();
    QTest::qWait(20);
    const auto set = [&](const char *name, uint32_t value) { m.write32(p.find(name)->address, value); };
    set("g_separate", o.separate);
    set("g_recover", o.recover);
    set("g_in_handler", o.inHandler);
    set("g_interrupt", o.interrupt);
    set("g_process", o.process);
    m.writeBytes(p.find("g_fault")->address, std::vector<uint8_t>{uint8_t(fault)});
}

int main(int argc, char **argv)
try {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("fault-test");
    if (argc < 3)
        return std::puts("usage: fault_test FAULTS_ELF SCREENSHOT_DIR [gdb|plain]"), 2;
    QSettings().clear();
    const QString only = argc > 3 ? argv[3] : "", shots = argv[2];
    const Program p = readProgram(argv[1]);
    MainWindow w;
    w.resize(1400, 900);
    w.show();
    CHECK(w.openElf(argv[1]));
    CHECK(w.setPlotted("g_alive", true));
    GdbSession &gdb = w.debugger()->gdb();
    const auto status = [&] {
        QString all;
        for (auto *l : w.statusBar()->findChildren<QLabel *>())
            all += l->text() + " | ";
        return all;
    };
    const auto go = [&] { emit w.variables()->edited(parseValue(p, *p.node("g_ready"), "1")); };
    const auto running = [&] { return w.status().state == LiveSampler::State::Running && w.history().end() > 100; };
    const auto word = [&](const char *name) { // through a connection of its own, after stop()
        return connect({})->memory().read32(p.find(name)->address);
    };

    FaultDialog *dialog = w.faultDialog();
    const auto value = [&](const std::vector<FaultDialog::Row> &rows, const char *name) {
        for (const auto &r : rows)
            if (r.name == name)
                return r.value + ' ' + r.meaning;
        return QString();
    };
    const auto explains = [&](const Case &c) { // the FPU and the others say it in their own way
        return dialog->isVisible() && dialog->content().what.contains(c.text, Qt::CaseInsensitive) && !value(dialog->content().faults, "CFSR").isEmpty();
    };

    if (only != "gdb") {
        std::puts("== only plotting: nothing halts, but the window says what is wrong");
        for (const bool separate : {false, true})
            for (const Case &c : kCases) {
                std::printf("-- %s, %s\n", c.name, separate ? "own handler" : "hard fault");
                load(argv[1], p, c.fault, {.separate = separate});
                w.start();
                WAIT(running());
                CHECK(!status().contains("fault"));
                go();
                WAIT(status().contains("in a fault handler") && status().contains(c.text));
                CHECK(w.status().core == RunControl::State::Running);
                WAIT(explains(c) && dialog->content().canHalt && dialog->content().saved.empty());
                if (c.fault == 2) { // look closer: the handler has its own registers by now, or not
                    emit dialog->halt();
                    WAIT(!dialog->content().canHalt && !dialog->content().faults.empty());
                    std::printf("%s", qPrintable(dialog->text()));
                }
                dialog->close();
                w.stop();
                CHECK(!status().contains("fault"));
            }
        std::puts("-- lockup");
        load(argv[1], p, 1, {.inHandler = true});
        w.start();
        WAIT(running());
        go();
        WAIT(status().contains("locked up after a fault: undefined instruction"));
        w.toggleHalt();
        WAIT(w.status().core == RunControl::State::Halted);
        QTest::qWait(100);
        std::printf("      %s\n", qPrintable(status()));
        w.stop();
        std::puts("-- bkpt");
        load(argv[1], p, 11, {});
        w.start();
        WAIT(running());
        go();
        WAIT(w.status().core == RunControl::State::Halted && status().contains("breakpoint at go_wrong"));
        w.stop();
        std::puts("-- a handler that recovers is nobody's business");
        dialog->close();
        load(argv[1], p, 1, {.separate = true, .recover = true});
        w.start();
        WAIT(running());
        go();
        QTest::qWait(700);
        CHECK(!status().contains("fault") && w.status().core == RunControl::State::Running && !dialog->isVisible());
        w.stop();
        CHECK(word("g_handled") == 1 && word("g_after") == 1);
    }

    if (only != "plain") {
        std::puts("== with GDB: stops there and shows the code that did it");
        w.showSource(true);
        w.debugger()->addBreakpoint("unexpected", GdbSession::Breakpoint::Kind::Code); // so that GDB connects
        WAIT(gdb.breakpoints().size() == 1);
        const auto run0 = [&](const Case &c) {
            load(argv[1], p, c.fault, {});
            w.start();
            WAIT(gdb.state() == GdbSession::State::Running && running());
            go();
            WAIT(gdb.state() == GdbSession::State::Halted && !gdb.frames().empty());
            QTest::qWait(500);
        };
        const auto run = [&](const Case &c, const Options &o) {
            dialog->close(); // of the one before
            load(argv[1], p, c.fault, o);
            w.start();
            WAIT(gdb.state() == GdbSession::State::Running && running());
            go();
            WAIT(gdb.state() == GdbSession::State::Halted && !gdb.frames().empty());
            WAIT(status().contains(c.text));
            std::printf("      %s\n      ", qPrintable(status()));
            for (const auto &f : gdb.frames())
                std::printf("%s%s:%d", f.level == gdb.currentFrame() ? " ->" : "  ", qPrintable(f.function), f.line);
            std::puts("");
            if (*c.function)
                CHECK(gdb.frames()[size_t(gdb.currentFrame())].function == c.function);
            if (c.fault == 11) // no fault
                return CHECK(!dialog->isVisible());
            WAIT(explains(c) && !dialog->content().stack.empty());
            const auto &said = dialog->content();
            if (*c.function)
                CHECK(said.where.contains(c.function) && said.canShow && value(said.saved, "PC").contains(c.function) && value(said.saved, "SP").contains(o.process ? "PSP" : "MSP"));
            if (c.fault == 4)
                CHECK(value(said.faults, "BFAR").startsWith("0x2f000010 the address") && dialog->text().contains("PRECISERR"));
            if (o.separate)
                CHECK(!value(said.faults, "ICSR").contains("HardFault"));
            std::printf("      %s | %s\n", qPrintable(said.what), qPrintable(said.where));
        };
        for (const bool separate : {false, true})
            for (const Case &c : kCases) {
                std::printf("-- %s, %s\n", c.name, separate ? "own handler" : "hard fault");
                run(c, {.separate = separate});
                if (c.fault == 2 && separate)
                    w.grab().save(shots + "/fault.png"), dialog->grab().save(shots + "/fault-dialog.png"), std::printf("%s", qPrintable(dialog->text()));
                dialog->close();
                w.stop();
            }
        std::puts("-- in an interrupt, and on the process stack");
        run(kCases[1], {.interrupt = true});
        w.stop();
        run(kCases[1], {.separate = true, .process = true});
        w.stop();
        run(kCases[9], {.separate = true, .process = true});
        w.stop();
        std::puts("-- a handler that recovers: Continue goes on");
        run(kCases[0], {.separate = true, .recover = true});
        gdb.resume();
        WAIT(gdb.state() == GdbSession::State::Running);
        QTest::qWait(600);
        CHECK(gdb.state() == GdbSession::State::Running && !status().contains("fault"));
        w.stop();
        CHECK(word("g_handled") == 1 && word("g_after") == 1);
        std::puts("-- a fault in the handler: Continue leads to lockup");
        run(kCases[1], {.inHandler = true});
        gdb.resume();
        WAIT(status().contains("locked up"));
        w.toggleHalt();
        WAIT(gdb.state() == GdbSession::State::Halted);
        std::printf("      %s\n", qPrintable(status()));
        w.stop();
        std::puts("-- connecting after the crash");
        load(argv[1], p, 2, {});
        w.start();
        WAIT(gdb.state() == GdbSession::State::Running && running());
        go();
        WAIT(gdb.state() == GdbSession::State::Halted);
        WAIT(dialog->isVisible());
        gdb.resume(); // into the handler, where it stays
        WAIT(status().contains("in a fault handler: division by zero"));
        w.toggleHalt();
        WAIT(status().contains("halted at handle") && status().contains("in a fault handler: division by zero"));
        WAIT(value(dialog->content().saved, "PC").contains("go_wrong")); // GDB finds it, although the handler uses the stack
        std::printf("%s", qPrintable(dialog->text()));
        w.stop();
        dialog->close();
        std::puts("-- not halting at faults, as the breakpoints window says");
        auto *tree = w.debugger()->breakpointPanel()->tree();
        QTreeWidgetItem *any = nullptr;
        for (int i = 0; i < tree->topLevelItemCount(); i++)
            if (tree->topLevelItem(i)->text(0) == "Any fault")
                any = tree->topLevelItem(i);
        CHECK(any && any->checkState(0) == Qt::Checked);
        for (const bool before : {true, false}) { // connecting
            load(argv[1], p, 2, {});
            if (before)
                any->setCheckState(0, Qt::Unchecked);
            w.start();
            WAIT(gdb.state() == GdbSession::State::Running && running());
            if (!before) {
                any->setCheckState(0, Qt::Checked);
                QTest::qWait(200);
                any->setCheckState(0, Qt::Unchecked);
                QTest::qWait(200);
            }
            go();
            WAIT(status().contains("in a fault handler: division by zero"));
            CHECK(gdb.state() == GdbSession::State::Running);
            WAIT(dialog->isVisible() && dialog->content().canHalt);
            dialog->close();
            w.stop();
            any->setCheckState(0, Qt::Checked);
        }
        std::puts("-- without the dialog");
        dialog->always()->setChecked(false);
        run0(kCases[1]);
        CHECK(!dialog->isVisible());
        w.findChild<QAction *>("explainFault")->trigger();
        WAIT(explains(kCases[1]));
        dialog->always()->setChecked(true);
        dialog->close();
        w.stop();
        std::puts("-- bkpt: stops, and Continue gets past it");
        run({"bkpt", 11, "breakpoint at go_wrong", "go_wrong"}, {});
        gdb.resume();
        QTest::qWait(600);
        std::printf("      %s\n", qPrintable(status()));
        CHECK(gdb.state() == GdbSession::State::Running);
        w.stop();
        CHECK(word("g_after") == 1);
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
} catch (const std::exception &e) {
    std::printf("FAIL  %s\n", e.what());
    return 1;
}
