// Snapshots, in the real window against the board:
// snapshot_test FAULTS_ELF RTOS_ELF POC_ELF EVENTS_ELF DIR. Loads the programs into RAM itself, and leaves the snapshots in DIR.
#include "app/cpu_panel.h"
#include "app/debugger.h"
#include "app/event_panel.h"
#include "app/main_window.h"
#include "app/memory_panel.h"
#include "app/plot_widget.h"
#include "app/profile_panel.h"
#include "app/task_panel.h"
#include "app/terminal_panel.h"
#include "app/variable_model.h"
#include "app/variable_panel.h"
#include "probe/flash.h"
#include "probe/saved_context.h"

#include <QApplication>
#include <QDockWidget>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProcess>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTest>
#include <QTreeView>
#include <QTreeWidget>
#include <cstdio>
#include <map>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

using namespace probe;

static void load(const std::string &elf, const std::map<std::string, uint32_t> &values = {})
{
    const ProgramImage image = readImage(elf);
    const Program p = readProgram(elf);
    const auto connection = connect({});
    Memory &m = connection->memory();
    RunControl &core = connection->core();
    core.reset(true);
    for (const auto &s : image.segments)
        m.writeBytes(s.address, s.data);
    clearInterrupts(m);
    m.write32(0xE000ED08, p.codeAddress);
    core.writeRegister(16, 0x01000000);
    core.writeRegister(13, m.read32(p.codeAddress));
    core.writeRegister(15, image.entry);
    core.resume();
    QTest::qWait(20);
    for (const auto &[name, value] : values)
        m.writeBytes(p.find(name)->address, Bytes{uint8_t(value)});
}

static QString barText(MainWindow &w)
{
    QString all;
    for (auto *l : w.statusBar()->findChildren<QLabel *>())
        all += l->text() + " | ";
    return all;
}

// What GDB and the core say about where it is.
static QStringList place(MainWindow &w)
{
    GdbSession &gdb = w.debugger()->gdb();
    QStringList all;
    for (const auto &f : gdb.frames())
        all << QString("%1 %2 %3:%4").arg(f.address, 0, 16).arg(f.function, f.file).arg(f.line);
    for (const auto &v : gdb.locals())
        all << v.name + " = " + v.value;
    return all;
}

static Bytes read(MainWindow &w, uint32_t address, uint32_t size)
{
    Bytes data;
    w.sampler().call([&](Memory &m, RunControl &) { data = m.readBytes(address, size); });
    return data;
}

static std::vector<uint32_t> registers(MainWindow &w)
{
    std::vector<uint32_t> values;
    w.sampler().call([&](Memory &, RunControl &c) {
        for (uint8_t i = 0; i < 96; i++)
            if (i <= 18 || i == 20 || i == 33 || i >= 64)
                values.push_back(c.readRegister(i));
    });
    return values;
}

static QStringList taskTable(MainWindow &w)
{
    const auto *m = w.tasks()->table()->model();
    QStringList rows;
    for (int row = 0; row < m->rowCount(); row++) {
        QStringList cells;
        for (const int column : {TaskModel::Name, TaskModel::State, TaskModel::Priority, TaskModel::WaitingFor, TaskModel::TicksLeft, TaskModel::StackNow, TaskModel::StackPeak})
            cells << m->index(row, column).data().toString();
        rows << cells.join(" / ");
    }
    rows.sort();
    return rows;
}

static void save(MainWindow &w, const QString &path)
{
    QElapsedTimer t;
    t.start();
    CHECK(w.saveSnapshot(path));
    CHECK(w.savingSnapshot());
    WAIT(!w.savingSnapshot());
    std::printf("      saved %lld KB in %lld ms\n", static_cast<long long>(QFileInfo(path).size() / 1024), static_cast<long long>(t.elapsed()));
    CHECK(w.snapshotError().isEmpty() && QFileInfo::exists(path));
    CHECK((QFileInfo(path).permissions() & (QFile::ReadGroup | QFile::ReadOther)) == 0);
}

static bool open(MainWindow &w, const QString &path)
{
    return w.openSnapshot(path) && QTest::qWaitFor([&] { return w.status().state == LiveSampler::State::Running; }, 5000);
}

static QString gdbSays(const QString &elf, const QString &core, const QStringList &commands)
{
    QStringList args{"-nx", "-batch", elf, "-core", core};
    for (const QString &c : commands)
        args << "-ex" << c;
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start("arm-none-eabi-gdb", args);
    p.waitForFinished(20000);
    return QString::fromUtf8(p.readAll());
}

int main(int argc, char **argv)
try {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("snapshot-test");
    if (argc < 6)
        return std::puts("usage: snapshot_test FAULTS_ELF RTOS_ELF POC_ELF EVENTS_ELF DIR"), 2;
    QSettings().clear();
    const QString faults = argv[1], rtos = argv[2], poc = argv[3], dir = argv[5];
    constexpr uint32_t kRam = 0x20000000, kRamSize = 0x60000;

    std::puts("== a crash");
    const QString crash = dir + "/crash.core";
    QStringList livePlace;
    QString liveText;
    Bytes liveRam;
    std::vector<uint32_t> liveRegisters;
    {
        load(argv[1], {{"g_separate", 1}, {"g_fault", 2}});
        MainWindow w;
        w.resize(1400, 900);
        w.show();
        CHECK(w.openElf(faults));
        CHECK(!w.saveSnapshot(crash)); // nothing is connected
        w.showSource(true);
        w.debugger()->addBreakpoint("unexpected", GdbSession::Breakpoint::Kind::Code);
        w.start();
        GdbSession &gdb = w.debugger()->gdb();
        WAIT(gdb.state() == GdbSession::State::Running);
        CHECK(!w.saveSnapshot(crash)); // it runs
        const Program p = readProgram(argv[1]);
        emit w.variables()->edited(parseValue(p, *p.node("g_ready"), "1"));
        WAIT(gdb.state() == GdbSession::State::Halted && !gdb.frames().empty() && barText(w).contains("division by zero"));
        QTest::qWait(500);
        livePlace = place(w);
        liveText = barText(w).section("  ·  ", 1).section(" | ", 0, 0);
        liveRam = read(w, kRam, kRamSize);
        liveRegisters = registers(w);
        save(w, crash);
        CHECK(gdb.state() == GdbSession::State::Halted && place(w) == livePlace); // it did no harm
        CHECK(read(w, kRam, kRamSize) == liveRam && registers(w) == liveRegisters);
        gdb.resume();
        WAIT(gdb.state() == GdbSession::State::Running);
        w.stop();
    }
    {
        const auto taken = connect({}); // nobody else can use the probe now
        MainWindow w;
        w.resize(1400, 900);
        w.show();
        CHECK(open(w, crash)); // and it finds the program itself
        GdbSession &gdb = w.debugger()->gdb();
        WAIT(gdb.state() == GdbSession::State::Halted && !gdb.frames().empty() && place(w).size() == livePlace.size());
        CHECK(place(w) == livePlace);
        if (place(w) != livePlace)
            std::printf("live:\n%s\nnow:\n%s\n", qPrintable(livePlace.join('\n')), qPrintable(place(w).join('\n')));
        WAIT(barText(w).contains("division by zero"));
        QTest::qWait(300);
        const QString text = barText(w);
        std::printf("      %s\n", qPrintable(text));
        CHECK(text.startsWith("Snapshot crash.core of 20") && text.section("  ·  ", 1).section(" | ", 0, 0) == liveText);
        CHECK(!text.contains(QChar(0x26A0))); // no warnings
        CHECK(read(w, kRam, kRamSize) == liveRam);
        CHECK(registers(w) == liveRegisters);
        w.showMemory("g_ready");
        QTest::qWait(500);
        w.grab().save(dir + "/snapshot.png");

        std::puts("-- nothing can be changed");
        const Program p = readProgram(argv[1]);
        emit w.variables()->edited(parseValue(p, *p.node("g_ready"), "77"));
        CHECK(w.statusBar()->currentMessage().contains("This is a snapshot"));
        w.toggleHalt();
        w.program();
        CHECK(!w.programming() && !w.saveSnapshot(dir + "/again.core"));
        for (auto *a : w.findChildren<QAction *>())
            if (QStringList{"Continue", "Instruction", "Over", "Into", "Out", "Program", "Reset and run", "Reset and halt", "Save…"}.contains(a->text()))
                CHECK(!a->isEnabled());
        gdb.setRegister("r0", "5");
        QTest::qWait(500);
        CHECK(read(w, kRam, kRamSize) == liveRam && registers(w) == liveRegisters && w.status().state == LiveSampler::State::Running);
        std::printf("      after changing r0: %s\n", qPrintable(w.statusBar()->currentMessage()));
        CHECK(gdb.state() == GdbSession::State::Halted);
        w.stop();
        CHECK(barText(w).startsWith("Not connected | "));
        CHECK(!w.status().recorded);
    }

    std::puts("-- GDB by itself");
    {
        const QString text = gdbSays(faults, crash, {"bt", "p g_ready", "p/x $xpsr", "info registers pc"});
        std::printf("%s\n", qPrintable(text.right(900)));
        CHECK(text.contains("go_wrong") && text.contains("$1 = 1"));
    }

    std::puts("== tasks");
    {
        const QString path = dir + "/tasks.core";
        load(argv[2]);
        MainWindow w;
        w.resize(1400, 900);
        w.show();
        CHECK(w.openElf(rtos));
        w.start();
        WAIT(w.tasks()->summary()->text().contains(" tasks, tick "));
        w.toggleHalt();
        WAIT(w.debugger()->gdb().state() == GdbSession::State::Halted);
        WAIT(!taskTable(w).filter(QRegularExpression("/ $")).size()); // the stacks take a moment
        QTest::qWait(1500); // what is shown may still be from before the halt
        const QStringList tasks = taskTable(w);
        const QString summary = w.tasks()->summary()->text().section(',', 0, 1);
        const auto stackOf = [&](const char *name) {
            auto *table = w.tasks()->table();
            for (int row = 0; row < table->model()->rowCount(); row++)
                if (table->model()->index(row, 0).data().toString() == name)
                    emit table->activated(table->model()->index(row, 0));
            CHECK(QTest::qWaitFor([&] { return w.debugger()->gdb().shownTask() == name && !w.debugger()->gdb().frames().empty(); }, 5000));
            QTest::qWait(500);
            return place(w);
        };
        const QStringList stack = stackOf("receiver");
        CHECK(tasks.size() > 5 && stack.size() > 2);
        save(w, path);
        w.stop();
        CHECK(open(w, path));
        WAIT(w.debugger()->gdb().state() == GdbSession::State::Halted && taskTable(w) == tasks);
        if (const auto now = taskTable(w); now != tasks)
            std::printf("live:\n%s\nnow:\n%s\n", qPrintable(tasks.join('\n')), qPrintable(now.join('\n')));
        CHECK(w.tasks()->summary()->text().section(',', 0, 1) == summary);
        CHECK(w.tasks()->summary()->text().contains("busy") && w.findChild<PlotWidget *>()->tasks().size() > 5); // the timeline is kept too
        std::printf("      %s\n", qPrintable(w.tasks()->summary()->text()));
        CHECK(stackOf("receiver") == stack);
        std::printf("      %s\n", qPrintable(stack.value(0)));
        w.grab().save(dir + "/snapshot-tasks.png");
        w.stop();
        w.start(); // the board again
        WAIT(w.status().state == LiveSampler::State::Running && w.status().core != RunControl::State::Halted && !w.status().recorded);
        WAIT(w.tasks()->summary()->text().contains(" tasks, tick "));
        w.stop();
    }

    std::puts("== the plot and events before it");
    {
        const QString elf = argv[4], path = dir + "/plot.core", none = dir + "/no-plot.core";
        load(argv[4]);
        MainWindow w;
        w.resize(1500, 1000);
        w.show();
        CHECK(w.openElf(elf) && w.setPlotted("g_event_cost", true) && w.setPlotted("g_timer_count", true) && w.setPlotted("g_timer_count % 10", true));
        CHECK(w.setPlotted("g_event_cost", false)); // so that the first colour is free
        w.findChild<QDockWidget *>("events")->show();
        w.findChild<QDockWidget *>("profile")->show();
        CHECK(w.setStream("counted"));
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        QTest::qWait(12500);
        w.toggleHalt();
        WAIT(w.status().core == RunControl::State::Halted && w.debugger()->gdb().state() == GdbSession::State::Halted);
        QTest::qWait(700);
        const History &h = w.history();
        const auto rowsOf = [&](double from) {
            std::vector<double> all;
            for (uint64_t i = h.find(from); i < h.end(); i++)
                for (const double x : {h.time(i), h.value(0, i), h.value(1, i)})
                    all.push_back(x);
            return all;
        };
        const auto table = [&] {
            QStringList all;
            const auto *t = w.eventPanel()->table();
            for (int i = 0; i < t->topLevelItemCount(); i++)
                for (int c = 0; c < t->columnCount(); c++)
                    all << t->topLevelItem(i)->text(c);
            return all;
        };
        auto *plot = w.findChild<PlotWidget *>();
        plot->setSpan(0.05);
        const double end = plot->recorded()->second, from = end - 9.9;
        const auto live = rowsOf(from);
        const auto runs = w.events().runs();
        const QStringList liveTable = table();
        auto *profile = w.findChild<ProfilePanel *>();
        const auto profiled = [&] {
            QStringList all;
            for (int i = 0; i < profile->tree()->topLevelItemCount(); i++)
                all << profile->tree()->topLevelItem(i)->text(0) + profile->tree()->topLevelItem(i)->text(1);
            all.sort();
            return all << profile->note()->text();
        };
        const QStringList liveProfile = profiled();
        CHECK(liveProfile.size() > 3 && !liveProfile.last().contains("looking"));
        std::printf("      profile: %s\n", qPrintable(liveProfile.join(", ")));
        const QImage livePlot = plot->grab().toImage();
        livePlot.save(dir + "/plot-live.png");
        CHECK(live.size() > 100000 && runs.size() > 50000 && plot->recorded()->first < 1);
        std::printf("      %d values, %d changes\n", int(live.size()), int(runs.size()));
        save(w, path);
        w.stop();
        CHECK(w.setPlotted("g_timer_count % 10", false) && w.setPlotted("g_flood", true)); // what the user plots later
        w.findChild<QDockWidget *>("events")->hide();
        w.findChild<QDockWidget *>("profile")->hide();
        profile->clear();
        const auto same = [&] {
            CHECK(rowsOf(from) == live);
            CHECK(plot->recorded()->second == end && plot->recorded()->first > end - 10.01);
            const auto &now = w.events().runs();
            CHECK(now.size() > 50000 && std::equal(now.rbegin(), now.rend() - 1, runs.rbegin(), [](const auto &a, const auto &b) { return a.begin == b.begin && a.key == b.key; }));
        };
        QElapsedTimer t;
        t.start();
        CHECK(open(w, path));
        std::printf("      opened in %lld ms\n", static_cast<long long>(t.elapsed()));
        same();
        WAIT(table() == liveTable);
        WAIT(profiled() == liveProfile);
        profile->setOnlyPlot(true);
        WAIT(profiled().size() > 1 && profiled() != liveProfile);
        std::printf("      in the plot: %s\n", qPrintable(profiled().last()));
        profile->setOnlyPlot(false);
        emit profile->startOver();
        w.findChild<QDockWidget *>("profile")->hide();
        QTest::qWait(300);
        w.findChild<QDockWidget *>("profile")->show(); // which counts nothing twice
        QTest::qWait(700);
        CHECK(profiled() == liveProfile);
        CHECK(h.variables().size() == 2 && h.variables()[1].name == "g_timer_count % 10");
        QTest::qWait(500);
        CHECK(plot->grab().toImage() == livePlot);
        plot->grab().save(dir + "/plot-opened.png");
        w.grab().save(dir + "/snapshot-plot.png");
        std::printf("      %s\n", qPrintable(w.eventPanel()->note()->text()));
        // One that is not plotted for a while, and one that was not plotted then.
        CHECK(w.setPlotted("g_timer_count", false) && w.setPlotted("g_timer_count % 10", false) && w.setPlotted("g_flood", true) && w.setPlotted("g_flood", false));
        CHECK(w.setPlotted("g_timer_count", true) && w.setPlotted("g_timer_count % 10", true));
        same();
        emit w.eventPanel()->startOver();
        QTest::qWait(400);
        CHECK(table() == liveTable);
        emit w.eventPanel()->timeRequested(0.5);
        CHECK(!plot->paused() && w.statusBar()->currentMessage().contains("before what is kept"));
        CHECK(w.exportCsv(dir + "/plot.csv", from, end));
        w.stop();
        same(); // still there to look at
        CHECK(open(w, path));
        same();
        w.start(); // the board again, with the user's own choice
        WAIT(w.status().state == LiveSampler::State::Running && !w.status().recorded);
        CHECK(h.variables().size() == 2 && h.variables()[0].name == "g_timer_count" && h.variables()[1].name == "g_flood");
        WAIT(w.status().core == RunControl::State::Running && h.end() > 1000 && plot->recorded()->second < 5);

        std::puts("-- with nothing plotted");
        CHECK(w.setPlotted("g_timer_count", false) && w.setPlotted("g_flood", false) && w.setStream({}));
        w.findChild<QDockWidget *>("events")->hide();
        w.findChild<QDockWidget *>("profile")->hide();
        w.findChild<QDockWidget *>("tasks")->hide();
        w.stop();
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        w.toggleHalt();
        WAIT(w.status().core == RunControl::State::Halted);
        save(w, none);
        w.stop();
        CHECK(w.setPlotted("g_flood", true) && open(w, none) && !plot->recorded() && h.variables().size() == 1);
        CHECK(readCoreFile(none.toStdString()).recording.empty() && !readCoreFile(path.toStdString()).recording.empty());
        std::printf("      %lld KB with a plot, %lld KB without; the plot takes %d KB\n", static_cast<long long>(QFileInfo(path).size() / 1024), static_cast<long long>(QFileInfo(none).size() / 1024),
                    int(readCoreFile(path.toStdString()).recording.size() / 1024));
        CHECK(gdbSays(elf, path, {"bt"}).contains("#0"));
        CoreFile file = readCoreFile(path.toStdString());
        file.recording.resize(file.recording.size() / 2);
        const Bytes damaged = writeCoreFile(file);
        QFile bad(dir + "/damaged.core");
        CHECK(bad.open(QIODevice::WriteOnly) && bad.write(reinterpret_cast<const char *>(damaged.data()), qint64(damaged.size())) == qint64(damaged.size()));
        bad.close();
        CHECK(open(w, bad.fileName()));
        CHECK(!plot->recorded());
        CHECK(w.statusBar()->currentMessage().contains("damaged"));
        std::printf("      %s\n", qPrintable(w.statusBar()->currentMessage()));
        WAIT(w.status().core == RunControl::State::Halted); // the rest of it is good
        w.stop();
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        w.stop();
    }

    std::puts("== text, and a program that was built again");
    {
        const QString path = dir + "/text.core", copy = dir + "/snapshot-copy.elf";
        QFile::remove(copy);
        CHECK(QFile::copy(poc, copy));
        load(argv[3]);
        MainWindow w;
        w.show();
        CHECK(w.openElf(copy));
        w.findChild<QDockWidget *>("terminal")->show();
        w.start();
        const auto lines = [&] { return w.terminal()->output()->toPlainText().split('\n', Qt::SkipEmptyParts); };
        WAIT(lines().size() > 3);
        w.toggleHalt();
        WAIT(w.status().core == RunControl::State::Halted);
        QTest::qWait(500);
        const QStringList live = lines();
        WAIT(w.debugger()->gdb().state() == GdbSession::State::Halted && !place(w).isEmpty());
        const QStringList stopped = place(w); // it can be in an interrupt
        std::printf("      halted at %s\n", qPrintable(stopped.value(0)));
        std::printf("      live: %lld lines, the last is %s\n", static_cast<long long>(live.size()), qPrintable(live.last()));
        save(w, path);
        w.stop();
        CHECK(open(w, path));
        WAIT(!lines().isEmpty() && lines().last() == live.last());
        CHECK(lines().size() >= 3 && !barText(w).contains("built again"));
        w.stop();
        const QString own = QFileInfo(copy).absoluteFilePath();
        CHECK(w.programs().value(0) == own); // the file is the same, so no copy is needed
        CHECK(w.setWatched("g_counter", true));
        const auto built = QFileInfo(copy).lastModified();
        const auto change = [&] {
            QFile f(copy);
            return f.open(QIODevice::Append) && f.write("x") == 1;
        };
        CHECK(change());
        CHECK(open(w, path));
        CHECK(w.statusBar()->currentMessage().contains("snapshot-copy.elf is not the same any more, so the copy"));
        const QString unpacked = w.programs().value(0);
        std::printf("      %s\n", qPrintable(unpacked));
        CHECK(unpacked != own && w.windowTitle().contains("from the snapshot") && QFileInfo(unpacked).fileName() == "snapshot-copy.elf");
        CHECK(std::abs(QFileInfo(unpacked).lastModified().secsTo(built)) <= 1);
        {
            QFile a(unpacked), b(poc);
            CHECK(a.open(QIODevice::ReadOnly) && b.open(QIODevice::ReadOnly) && a.readAll() == b.readAll());
        }
        CHECK(w.watch()->model()->rowCount() == 1); // as for the user's own
        WAIT(w.debugger()->gdb().state() == GdbSession::State::Halted && !stopped.isEmpty() && place(w) == stopped);
        CHECK(!barText(w).contains(QChar(0x26A0)));
        w.stop();
        std::puts("-- back to the board means back to the user's own program");
        w.start();
        CHECK(w.programs().value(0) == own && !w.windowTitle().contains("from the snapshot"));
        w.stop();
        CHECK(open(w, path) && w.programs().value(0) == unpacked);
        w.stop();
        CHECK(QFile::rename(copy, copy + ".away"));
        w.program();
        CHECK(!w.programming() && w.programs().value(0) == unpacked);
        w.stop();
        CHECK(open(w, path) && w.programs().value(0) == unpacked); // also if there is nothing else
        w.stop();
        CHECK(QFile::rename(copy + ".away", copy));

        std::puts("-- without a copy, or with one that is damaged, it warns");
        CoreFile file = readCoreFile(path.toStdString());
        CHECK(file.programs.size() == 1 && file.programs[0].copy.size() > 1000);
        const auto openChanged = [&](const char *name) {
            QDir(QFileInfo(unpacked).path()).removeRecursively();
            const Bytes bytes = writeCoreFile(file);
            QFile f(dir + name);
            CHECK(f.open(QIODevice::WriteOnly) && f.write(reinterpret_cast<const char *>(bytes.data()), qint64(bytes.size())) > 0);
            f.close();
            CHECK(open(w, f.fileName()));
            WAIT(barText(w).contains("snapshot-copy.elf was built again since this snapshot"));
            CHECK(w.programs().value(0) == own && !QFileInfo::exists(unpacked));
            w.stop();
            CHECK(!barText(w).contains("built again"));
        };
        file.programs[0].copy[500] ^= 1;
        openChanged("/damaged.core");
        file.programs[0].copy.clear();
        openChanged("/without.core");

        std::puts("-- an ELF that was built again while it is open is not taken along");
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        w.toggleHalt();
        WAIT(w.status().core == RunControl::State::Halted);
        CHECK(change());
        save(w, dir + "/late.core");
        CHECK(w.statusBar()->currentMessage().contains("without snapshot-copy.elf"));
        CHECK(readCoreFile((dir + "/late.core").toStdString()).programs[0].copy.empty());
        w.stop();

        std::puts("-- a core file that GDB made");
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        w.toggleHalt();
        WAIT(w.debugger()->gdb().state() == GdbSession::State::Halted && !w.debugger()->gdb().frames().empty());
        QTest::qWait(300);
        std::printf("GDB is %d, %s\n", int(w.debugger()->gdb().state()), qPrintable(w.statusBar()->currentMessage()));
        const QString function = place(w).value(0), foreign = dir + "/foreign.core";
        w.stop();
        const uint16_t port = w.serveGdb(true, 0);
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        QProcess gdb;
        gdb.start("arm-none-eabi-gdb", {"-nx", "-batch", poc, "-ex", QString("target remote :%1").arg(port), "-ex", "bt", "-ex", "generate-core-file " + foreign});
        CHECK(QTest::qWaitFor([&] { return gdb.state() == QProcess::NotRunning; }, 20000));
        const QString said = QString::fromUtf8(gdb.readAll());
        std::printf("%s\n", qPrintable(said.right(300)));
        w.stop();
        w.serveGdb(false);
        CHECK(QFileInfo::exists(foreign));
        CHECK(open(w, foreign));
        WAIT(w.debugger()->gdb().state() == GdbSession::State::Halted && !w.debugger()->gdb().frames().empty());
        QTest::qWait(300);
        std::printf("      %s\n      %s\n", qPrintable(place(w).value(0)), qPrintable(barText(w)));
        CHECK(said.contains("#0") && said.contains(w.debugger()->gdb().frames()[0].function));
        w.stop();
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
} catch (const std::exception &e) {
    std::printf("FAIL  %s\n", e.what());
    return 1;
}
