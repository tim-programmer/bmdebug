// The window with SWO, on a board whose probe can receive it: swo_window_test POC_ELF SCREENSHOT_DIR
#include "app/event_panel.h"
#include "app/main_window.h"
#include "app/traffic_panel.h"
#include "app/plot_widget.h"
#include "app/profile_panel.h"
#include "app/terminal_panel.h"

#include <QApplication>
#include <QDir>
#include <QDockWidget>
#include <QLabel>
#include <QPlainTextEdit>
#include <QSettings>
#include <QTemporaryDir>
#include <QStatusBar>
#include <QTest>
#include <QTreeWidget>
#include <cmath>
#include <cstdio>

using namespace probe;
static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv);
    if (argc < 3)
        return std::puts("usage: swo_window_test POC_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("swo-test");
    const QString shots = argv[2];
    using Swo = LiveSampler::Status::Swo;

    MainWindow w;
    w.resize(1500, 900);
    w.show();
    CHECK(w.openElf(argv[1]) && w.setPlotted("g_counter", true));
    auto &terminal = *w.terminal();
    auto *profile = w.findChild<ProfilePanel *>();
    auto *events = w.eventPanel();
    const auto dock = [&](const char *name) { return w.findChild<QDockWidget *>(name); };
    const auto words = [&] { return w.status().swoBytes; };
    w.start();
    WAIT(w.status().state == LiveSampler::State::Running && w.history().end() > 3000);
    if (w.status().state != LiveSampler::State::Running)
        return std::printf("no connection: %s\n", w.status().error.c_str()), 1;
    CHECK(w.status().swo == Swo::Off);

    std::puts("-- text");
    dock("terminal")->show();
    SwoSettings settings;
    settings.on = true;
    w.setSwo(settings);
    WAIT(w.status().swo == Swo::Running);
    terminal.select(TerminalPanel::kSwo);
    WAIT(terminal.output()->toPlainText().count("swo 0000") >= 2);
    CHECK(terminal.note()->isHidden() && w.status().swoSamples == 0);
    terminal.select(0); // RTT goes on next to it
    WAIT(terminal.output()->toPlainText().contains("tick 0000"));

    std::puts("-- the profile, without reading the program counter");
    dock("profile")->show();
    WAIT(w.status().swoSamples > 1000);
    QTest::qWait(500);
    emit profile->startOver();
    QTest::qWait(2000);
    const double bySwo = 1 - profile->share("start");
    std::printf("      %s; not in start(): %.1f%%\n", qPrintable(profile->note()->text()), 100 * bySwo);
    CHECK(bySwo > 0.08 && bySwo < 0.3);

    std::puts("-- interrupts");
    dock("events")->show();
    const auto row = [&](const QString &name) -> QTreeWidgetItem * {
        for (int i = 0; i < events->table()->topLevelItemCount(); i++)
            if (events->table()->topLevelItem(i)->text(0) == name)
                return events->table()->topLevelItem(i);
        return nullptr;
    };
    WAIT(row("SysTick"));
    QTest::qWait(1500);
    std::printf("      %s\n", qPrintable(events->note()->text()));
    for (int i = 0; i < events->table()->topLevelItemCount(); i++) {
        QString line = "      ";
        for (int c = 0; c < events->table()->columnCount(); c++)
            line += events->table()->topLevelItem(i)->text(c) + " | ";
        std::puts(qPrintable(line));
    }
    const auto share = [&](const char *name) { return row(name) ? row(name)->text(4).remove('%').toDouble() / 100 : -1; };
    CHECK(std::abs(share("SysTick") + share("no interrupt") - 1) < 0.002 && std::abs(share("SysTick") - bySwo) < 0.02);
    CHECK(events->note()->text().contains("interrupts through SWO") && w.status().swoLost == 0);
    w.plot()->setSpan(0.002);
    QTest::qWait(300);
    w.grab().save(shots + "/swo.png");
    CHECK(words() > 100'000);

    std::puts("-- each write to some variables");
    dock("profile")->hide();
    dock("events")->hide();
    QString error;
    CHECK(!w.setTraced("g_motor.wide", true, &error) && error.contains("1, 2 or 4 bytes"));
    CHECK(!w.setTraced("g_motor.phase", true, &error) && !w.setTraced("nothing", true, &error));
    CHECK(w.setTraced("g_motor.low_byte", true) && w.setTraced("g_points[1].x", true) && w.setTraced("g_counter", true) && w.setTraced("g_sine", true));
    CHECK(!w.setTraced("g_motor.ticks", true, &error) && error.contains("4 at most"));
    CHECK(w.setTraced("g_points[1].x", false)); // those behind it move up
    CHECK(w.tracedNames() == QStringList({"g_motor.low_byte", "g_counter", "g_sine"}));
    WAIT(w.writes(2).end() > 20'000);
    const auto &low = w.writes(0), &count = w.writes(1), &sine = w.writes(2);
    CHECK(low.variables().front().name == "g_motor.low_byte (each write)" && w.writes(3).variables().empty());
    bool right = true;
    size_t compared = 0;
    for (uint64_t i = count.end() - 10'000; i < count.end(); i++) {
        right = right && count.value(0, i) == count.value(0, i - 1) + 1;
        const uint64_t l = low.find(count.time(i));
        if (l + 1 < low.end() && low.time(l) - count.time(i) < 90e-6) {
            right = right && low.value(0, l) == std::fmod(count.value(0, i), 256);
            compared++;
        }
    }
    CHECK(right && compared > 9000);
    CHECK(std::abs(sine.value(0, sine.end() - 1)) <= 1);
    w.setPlotted("g_counter", false);
    w.plot()->setSpan(0.003);
    QTest::qWait(300);
    w.grab().save(shots + "/writes.png");
    {
        QTemporaryDir folder;
        CHECK(w.exportCsv(folder.filePath("x.csv"), w.plot()->viewEnd() - 0.1, w.plot()->viewEnd()));
        const auto files = QDir(folder.path()).entryList(QDir::Files);
        std::printf("      %s\n", qPrintable(files.join(", ")));
        CHECK(files.size() == 3);
    }
    w.clearPlot();
    CHECK(w.setTraced("g_motor.low_byte", false) && w.setTraced("g_sine", false));
    CHECK(w.writes(0).variables().front().name == "g_counter (each write)");
    w.setPlotted("g_counter", true);
    QTest::qWait(300); // until the chip is set up for that, which starts the count of bytes over

    std::puts("-- halting and going on");
    w.sampler().call([](Memory &, RunControl &c) { c.halt(); });
    QTest::qWait(300);
    w.sampler().call([](Memory &, RunControl &c) { c.resume(); });
    const auto before = words();
    WAIT(words() > before + 50'000);
    const auto written = w.writes(0).end();
    WAIT(w.writes(0).end() > written + 5000);

    std::puts("-- in a snapshot");
    w.sampler().call([](Memory &, RunControl &c) { c.halt(); });
    WAIT(w.status().core == RunControl::State::Halted);
    QTest::qWait(300);
    const auto table = [&] {
        std::vector<std::pair<double, double>> rows;
        const auto &h = w.writes(0);
        for (uint64_t i = h.end() - std::min<uint64_t>(h.end(), 5000); i < h.end(); i++)
            rows.emplace_back(h.time(i), h.value(0, i));
        return rows;
    };
    const auto live = table();
    const QString file = temp.filePath("writes.core");
    CHECK(w.saveSnapshot(file));
    WAIT(!w.savingSnapshot());
    w.sampler().call([](Memory &, RunControl &c) { c.resume(); });
    CHECK(w.openSnapshot(file));
    WAIT(w.status().recorded && w.writes(0).end() >= 5000);
    CHECK(live.size() == 5000 && table() == live && w.tracedNames() == QStringList("g_counter"));
    CHECK(w.writes(0).variables().front().name == "g_counter (each write)" && !w.setTraced("g_sine", true, &error) && error.contains("none in this snapshot"));
    w.plot()->setSpan(0.003);
    QTest::qWait(300);
    w.grab().save(shots + "/writes-snapshot.png");
    CHECK(w.setTraced("g_counter", false) && w.writes(0).variables().empty() && w.setTraced("g_counter", true) && table() == live);
    w.start(); // the board again, with what was chosen for it
    WAIT(w.status().state == LiveSampler::State::Running && !w.status().recorded);
    CHECK(w.tracedNames() == QStringList("g_counter"));
    WAIT(w.writes(0).end() > 5000);
    CHECK(w.setTraced("g_counter", false) && w.tracedNames().isEmpty());

    std::puts("-- switched off in the Bandwidth window, for now");
    auto &traffic = *w.traffic();
    w.findChild<QDockWidget *>("bandwidth")->show();
    WAIT(traffic.rate(TrafficPanel::Swo) > 1000);
    CHECK(w.setTraced("g_counter", true));
    traffic.setOn(TrafficPanel::Swo, false);
    WAIT(w.status().swo == Swo::Off);
    WAIT(traffic.row(TrafficPanel::Swo)->text(1).startsWith("off, was "));
    CHECK(QSettings().value("swo").toBool() && w.statusBar()->currentMessage().contains("Bandwidth"));
    const auto dropped = w.status().dropped;
    emit profile->startOver();
    QTest::qWait(1200);
    CHECK(1 - profile->share("start") > 0 && w.status().dropped == dropped); // by reading
    traffic.setOn(TrafficPanel::Swo, true);
    WAIT(w.status().swo == Swo::Running && w.status().swoBytes > 1000);
    WAIT(w.writes(0).end() > 1000);
    CHECK(!w.statusBar()->currentMessage().contains("No writes"));
    CHECK(w.setTraced("g_counter", false));
    WAIT(traffic.rate(TrafficPanel::Swo) > 1000);
    traffic.grab().save(shots + "/bandwidth-swo.png");

    std::puts("-- off: the profile goes on by reading");
    settings.on = false;
    w.setSwo(settings);
    WAIT(w.status().swo == Swo::Off);
    emit profile->startOver();
    QTest::qWait(2000);
    const double byReading = 1 - profile->share("start");
    std::printf("      not in start(): %.1f%%\n", 100 * byReading);
    CHECK(std::abs(byReading - bySwo) < 0.03);
    w.stop();

    std::puts("-- a wrong speed");
    settings.on = true;
    settings.baud = 7'000'000;
    w.setSwo(settings);
    w.start();
    WAIT(w.status().swo == Swo::Failed);
    terminal.select(TerminalPanel::kSwo);
    WAIT(terminal.note()->text().contains("Choose another speed"));
    w.stop();
    std::printf("%d failure(s)\n", failures);
    return failures > 0;
}
