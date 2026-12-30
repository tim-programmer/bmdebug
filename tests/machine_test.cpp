// Memory, disassembly and CPU registers, on the board running the PoC program.
// Usage: machine_test POC_ELF SCREENSHOT_DIR
#include "app/cpu_panel.h"
#include "app/debugger.h"
#include "app/disassembly_panel.h"
#include "app/main_window.h"
#include "app/memory_panel.h"

#include <QApplication>
#include <QDockWidget>
#include <QLabel>
#include <QLineEdit>
#include <QToolButton>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeWidget>
#include <bit>
#include <cstdio>

using namespace probe;
using Session = GdbSession::State;
static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv);
    if (argc < 3)
        return std::puts("usage: machine_test POC_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("machine-test");
    const QString shots = argv[2];

    MainWindow w;
    w.resize(1600, 1000);
    w.show();
    w.activateWindow();
    CHECK(w.openElf(argv[1]) && w.setPlotted("g_counter", true));
    auto &gdb = w.debugger()->gdb();
    auto &view = *w.memory()->view();
    auto &code = *w.disassembly();
    auto &cpu = *w.cpu();
    auto *memoryDock = w.findChild<QDockWidget *>("memory"), *codeDock = w.findChild<QDockWidget *>("disassembly"), *cpuDock = w.findChild<QDockWidget *>("cpu");
    const auto status = [&] { return w.statusBar()->currentMessage(); };
    const auto word = [&](uint32_t address) {
        uint32_t v = 0;
        w.sampler().call([&](Memory &m, RunControl &) { v = m.read32(address); });
        return v;
    };
    const auto rate = [&] {
        const auto start = w.history().end();
        const double from = w.history().time(start - 1);
        QTest::qWait(1500);
        return double(w.history().end() - start) / (w.history().time(w.history().end() - 1) - from);
    };

    std::puts("-- memory, while the core runs");
    w.start();
    WAIT(w.status().state == LiveSampler::State::Running && w.history().end() > 3000);
    if (w.status().state != LiveSampler::State::Running)
        return std::printf("no connection: %s\n", w.status().error.c_str()), 1;
    const double alone = rate();
    std::vector<uint32_t> words;
    view.addWords(words);
    CHECK(words.empty()); // hidden, it costs nothing
    w.showMemory("g_counter");
    const uint32_t counter = view.cursor();
    CHECK(memoryDock->isVisible() && counter >= 0x20000000);
    view.setFormat(MemoryView::Format::Word);
    WAIT(!view.textAt(counter).isEmpty());
    const uint32_t first = view.textAt(counter).toUInt(nullptr, 16);
    QTest::qWait(500);
    CHECK(view.textAt(counter).toUInt(nullptr, 16) == first && w.memory()->status().startsWith("Read at ")); // only once
    w.memory()->findChild<QToolButton *>()->click();
    WAIT(view.textAt(counter).toUInt(nullptr, 16) > first + 100);
    const uint32_t second = view.textAt(counter).toUInt(nullptr, 16);
    w.memory()->setUpdating(true);
    WAIT(view.textAt(counter).toUInt(nullptr, 16) > second + 100);
    w.memory()->setUpdating(false);
    w.memory()->setUpdating(true);
    const double shown = rate();
    std::printf("      %.0f samples/s, %.0f with memory in view\n", alone, shown);
    CHECK(shown > 0.85 * alone);
    CHECK(w.status().core != RunControl::State::Halted && gdb.state() != Session::Halted);

    std::puts("-- how often");
    const auto often = [&](size_t i) { return w.memory(i)->status().section(' ', 0, 0).remove(',').toDouble(); };
    for (const double wanted : {1.0, 5.0, 10.0, 100.0, 1000.0, Refresher::kMost}) {
        w.memory()->setRate(wanted);
        QTest::qWait(wanted < 5 ? 5500 : 2600);
        std::printf("      %10.0f: %s, %zu bytes; %.0f samples/s\n", wanted, qPrintable(w.memory()->status()), [&] { std::vector<uint32_t> all; view.addWords(all); return 4 * all.size(); }(), w.sampleRate());
        CHECK(wanted > 100 ? often(0) > 20 : std::abs(often(0) / wanted - 1) < (wanted < 100 ? 0.15 : 0.9));
    }
    w.setPlotted("g_counter", false); // nothing else to read
    for (const double wanted : {100.0, 1000.0, Refresher::kMost}) {
        w.memory()->setRate(wanted);
        QTest::qWait(2600);
        std::printf("      %10.0f: %s, without a plot\n", wanted, qPrintable(w.memory()->status()));
    }
    w.setPlotted("g_counter", true);
    w.memory()->setRate(5);

    std::puts("-- four of them");
    for (size_t i = 1; i < 4; i++) {
        auto *d = w.findChild<QDockWidget *>("memory" + QString::number(i + 1));
        CHECK(d && d->isHidden());
        d->show();
        CHECK(w.memory(i)->open("g_counter") && !w.memory(i)->updating());
        w.memory(i)->view()->setFormat(MemoryView::Format::Word);
    }
    w.memory(2)->setRate(10);
    w.memory(2)->setUpdating(true);
    QTest::qWait(700);
    QString once = w.memory(1)->view()->textAt(counter);
    QTest::qWait(2500);
    CHECK(!once.isEmpty() && w.memory(1)->view()->textAt(counter) == once && w.memory(3)->status().startsWith("Read at "));
    CHECK(std::abs(often(0) - 5) < 1 && std::abs(often(2) - 10) < 1.5);
    CHECK(w.width() == 1600);
    CHECK(w.grab().save(shots + "/memories.png"));
    for (size_t i = 1; i < 4; i++)
        w.findChild<QDockWidget *>("memory" + QString::number(i + 1))->hide();
    w.memory()->setUpdating(false);

    std::puts("-- against what is really there, in every format");
    w.showMemory("0x20020000"); // the program itself
    const uint32_t vector = word(0x20020000);
    WAIT(view.textAt(0x20020000) == QStringLiteral("%1").arg(vector, 8, 16, QLatin1Char('0')).toUpper());
    view.setFormat(MemoryView::Format::Half);
    CHECK(view.textAt(0x20020002).toUInt(nullptr, 16) == vector >> 16);
    view.setFormat(MemoryView::Format::Bytes);
    CHECK(view.textAt(0x20020001).toUInt(nullptr, 16) == (vector >> 8 & 0xFF));
    CHECK(view.charactersAt(0x20020000).size() == 16);

    std::puts("-- changing it");
    const uint32_t spare = 0x20010000; // the PoC program does not use this
    const uint32_t before = word(spare);
    w.showMemory("0x20010000");
    WAIT(!view.textAt(spare).isEmpty());
    view.setFocus();
    for (const char *byte : {"48", "69", "21"}) {
        QTest::keyClicks(&view, QString(byte).left(1));
        auto *editor = view.viewport()->findChild<QLineEdit *>();
        CHECK(editor && editor->isVisible());
        QTest::keyClicks(editor, QString(byte).mid(1));
        QTest::keyClick(editor, Qt::Key_Return);
    }
    CHECK(view.cursor() == spare + 3 && !view.viewport()->findChild<QLineEdit *>()->isVisible());
    WAIT(word(spare) == ((before & 0xFF000000) | 0x216948));
    WAIT(view.charactersAt(spare).startsWith("Hi!"));
    view.goTo(spare);
    view.edit();
    auto *editor = view.viewport()->findChild<QLineEdit *>();
    editor->setText("123");
    QTest::keyClick(editor, Qt::Key_Return);
    CHECK(status().contains("not a hexadecimal number"));
    view.edit();
    editor->setText("00");
    QTest::keyClick(editor, Qt::Key_Escape);
    CHECK(!editor->isVisible());
    QTest::qWait(300);
    CHECK((word(spare) & 0xFF) == 0x48);
    view.setFormat(MemoryView::Format::Float);
    view.goTo(spare + 4);
    WAIT(!view.textAt(spare + 4).isEmpty());
    view.edit("-1.5");
    QTest::keyClick(editor, Qt::Key_Return);
    WAIT(word(spare + 4) == std::bit_cast<uint32_t>(-1.5f) && view.textAt(spare + 4) == "-1.5");
    CHECK(memoryDock->grab().save(shots + "/memory.png"));

    std::puts("-- where there is none");
    view.setFormat(MemoryView::Format::Bytes);
    w.showMemory("0x00F00000");
    QTest::qWait(700);
    CHECK(view.textAt(0x00F00000).isEmpty());
    words.clear();
    view.addWords(words);
    CHECK(words.empty()); // and it is not asked for over and over
    CHECK(rate() > 0.85 * alone);
    w.showMemory("0x4004C000"); // registers: this one would hang the chip
    words.clear();
    view.addWords(words);
    CHECK(words.empty());
    QTest::qWait(500);
    CHECK(w.status().state == LiveSampler::State::Running);
    CHECK(!w.memory()->open("no_such_thing") && status().contains("neither an address nor a variable"));
    w.showMemory("0xFFFFFFFF");
    CHECK(view.cursor() == 0xFFFFFFFF);
    QTest::keyClick(&view, Qt::Key_Right);
    CHECK(view.cursor() == 0xFFFFFFFF);
    w.showMemory("0");
    QTest::keyClick(&view, Qt::Key_PageUp);
    CHECK(view.cursor() == 0);
    w.showMemory("g_counter + 0x10");
    CHECK(view.cursor() == counter + 0x10);

    std::puts("-- instructions and registers, once halted");
    codeDock->show();
    cpuDock->show();
    CHECK(cpu.tree()->topLevelItemCount() == 0);
    w.toggleHalt();
    WAIT(gdb.state() == Session::Halted && !gdb.frames().empty());
    WAIT(code.itemAt(code.current()) && cpu.item("pc") && cpu.item("pc")->text(1).toUInt(nullptr, 0) == gdb.frames()[0].address);
    CHECK(code.current() == gdb.frames()[0].address);
    std::vector<uint32_t> own;
    const std::vector<uint8_t> numbers{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18};
    const char *const names[] = {"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc", "xpsr", "msp", "psp"};
    w.sampler().call([&](Memory &, RunControl &c) { own = c.readRegisters(numbers); });
    int same = 0;
    for (size_t i = 0; i < own.size(); i++)
        same += cpu.item(names[i]) && cpu.item(names[i])->text(1).toUInt(nullptr, 0) == own[i];
    CHECK(same == 19);
    QStringList all;
    for (int i = 0; i < cpu.tree()->topLevelItemCount(); i++) {
        const auto *item = cpu.tree()->topLevelItem(i);
        all << item->text(0);
        if (i < 24 || i > cpu.tree()->topLevelItemCount() - 3)
            std::printf("      %-9s %-12s %s\n", qPrintable(item->text(0)), qPrintable(item->text(1)), qPrintable(item->text(2)));
    }
    CHECK(all.contains("control") && all.contains("primask") && all.contains("s0") && all.contains("s31") && all.contains("fpscr"));

    std::puts("-- stepping");
    const auto step = [&] {
        const uint32_t from = gdb.frames().empty() ? 0 : gdb.frames()[0].address;
        gdb.stepInstruction();
        return QTest::qWaitFor([&] { return gdb.state() == Session::Halted && !gdb.frames().empty() && gdb.frames()[0].address != from &&
                                            code.current() == gdb.frames()[0].address && code.itemAt(code.current()) &&
                                            cpu.item("pc")->text(1).toUInt(nullptr, 0) == code.current(); }, 3000);
    };
    int steps = 0;
    for (int i = 0; i < 12; i++)
        steps += step();
    CHECK(steps == 12);

    std::puts("-- changing a register");
    const QString r12 = cpu.item("r12")->text(1);
    cpu.item("r12")->setText(1, "0x1234");
    WAIT(cpu.item("r12")->text(1) == "0x00001234" && cpu.item("r12")->font(1).bold());
    uint32_t now = 0;
    w.sampler().call([&](Memory &, RunControl &c) { now = c.readRegister(12); });
    CHECK(now == 0x1234);
    cpu.item("r12")->setText(1, "$sp + 8");
    WAIT(cpu.item("r12")->text(1).toUInt(nullptr, 0) == cpu.item("sp")->text(1).toUInt(nullptr, 0) + 8);
    cpu.item("r12")->setText(1, "0x1234");
    WAIT(cpu.item("r12")->text(1) == "0x00001234");
    cpu.item("r12")->setText(1, "nonsense");
    QTest::qWait(300);
    CHECK(cpu.item("r12")->text(1) == "0x00001234");
    std::printf("      said: %s\n", qPrintable(status()));
    cpu.item("r12")->setText(1, r12);
    WAIT(cpu.item("r12")->text(1) == r12);
    if (cpu.item("s31")) {
        const QString s31 = cpu.item("s31")->text(1);
        cpu.item("s31")->setText(1, "2.25");
        WAIT(cpu.item("s31")->text(1) == "2.25");
        w.sampler().call([&](Memory &, RunControl &c) { now = c.readRegister(64 + 31); });
        CHECK(now == std::bit_cast<uint32_t>(2.25f));
        cpu.item("s31")->setText(1, s31);
        WAIT(cpu.item("s31")->text(1) == s31);
    }
    for (auto [dock, name] : {std::pair(codeDock, "/disassembly.png"), {cpuDock, "/cpu.png"}})
        CHECK(dock->grab().save(shots + name));

    std::puts("-- a breakpoint on an instruction");
    code.open("SysTick_Handler");
    QTreeWidgetItem *target = nullptr;
    WAIT((target = [&]() -> QTreeWidgetItem * {
        for (int i = 0; i < code.tree()->topLevelItemCount(); i++)
            if (auto *item = code.tree()->topLevelItem(i); item->toolTip(0).startsWith("SysTick_Handler +") && !item->toolTip(0).endsWith("+ 0"))
                return item;
        return nullptr;
    }()));
    const uint32_t at = target ? target->text(0).trimmed().toUInt(nullptr, 0) : 0;
    emit code.tree()->itemDoubleClicked(target, 0);
    WAIT(code.itemAt(at) && code.itemAt(at)->text(0).startsWith("●")); // the view may have filled itself anew
    gdb.resume();
    WAIT(gdb.state() == Session::Halted && !gdb.frames().empty() && gdb.frames()[0].address == at && gdb.stopBreakpoint());
    WAIT(cpu.item("xpsr")->text(2).contains("SysTick"));
    // Its caller: what was interrupted.
    CHECK(gdb.frames().size() > 2 && gdb.frames()[2].function == "start");
    if (gdb.frames().size() > 2) {
        gdb.selectFrame(2);
        WAIT(code.current() == gdb.frames()[2].address && code.itemAt(code.current()) && cpu.item("pc")->text(1).toUInt(nullptr, 0) == code.current());
        CHECK(!(cpu.item("r0")->flags() & Qt::ItemIsEditable));
        gdb.selectFrame(0);
        WAIT(code.current() == at && code.itemAt(at));
    }
    emit code.tree()->itemDoubleClicked(code.itemAt(at), 0);
    WAIT(gdb.breakpoints().empty() && !code.itemAt(at)->text(0).startsWith("●"));

    std::puts("-- without a target");
    gdb.resume();
    WAIT(gdb.state() == Session::Running);
    WAIT(!(cpu.item("r0")->flags() & Qt::ItemIsEditable));
    w.stop();
    WAIT(gdb.state() == Session::Offline);
    code.open("Fault_Handler");
    WAIT(code.tree()->topLevelItemCount() > 0 && code.tree()->findItems("b.n", Qt::MatchContains, 1).size() == 1);
    code.open("nowhere_at_all");
    WAIT(status().contains("No instructions for nowhere_at_all"));
    code.tree()->clear();
    std::printf("%d failures\n", failures);
    return failures != 0;
}
