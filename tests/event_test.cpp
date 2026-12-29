// Events that the firmware records, on the board running poc/events: event_test EVENTS_ELF SCREENSHOT_DIR
#include "app/event_panel.h"
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/terminal_panel.h"

#include <QApplication>
#include <QComboBox>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QLabel>
#include <QSettings>
#include <QTemporaryDir>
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
        return std::puts("usage: event_test EVENTS_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("event-test");
    const QString shots = argv[2];
    using W = EventLog::What;

    const Program program = readProgram(argv[1]);
    MainWindow w;
    w.resize(1500, 1000);
    w.show();
    CHECK(w.openElf(argv[1]) && w.setPlotted("g_timer_count", true));
    auto *dock = w.findChild<QDockWidget *>("events");
    const auto &log = w.events();
    auto &panel = *w.eventPanel();
    const auto read = [&](const char *name) {
        uint32_t value = 0;
        w.sampler().call([&](Memory &m, RunControl &) { value = m.read32(program.find(name)->address); });
        return value;
    };
    const auto recording = [&] {
        const auto v = *program.find("_SYSVIEW_Globals.EnableState");
        uint32_t word = 0;
        w.sampler().call([&](Memory &m, RunControl &) { word = m.read32(v.address & ~3u); });
        return int(decodeWord(v, word));
    };
    const auto write = [&](const char *name, uint32_t value) { w.sampler().call([&](Memory &m, RunControl &) { m.write32(program.find(name)->address, value); }); };
    const auto rate = [&] {
        const auto start = w.history().end();
        const double from = w.history().time(start - 1);
        QTest::qWait(1500);
        return double(w.history().end() - start) / (w.history().time(w.history().end() - 1) - from);
    };
    const auto row = [&](const char *name) -> QTreeWidgetItem * {
        for (int i = 0; i < panel.table()->topLevelItemCount(); i++)
            if (panel.table()->topLevelItem(i)->text(0) == name)
                return panel.table()->topLevelItem(i);
        return nullptr;
    };
    const auto keyOf = [&](const char *name) {
        for (const auto &[k, s] : log.stats())
            if (log.name(k) == name)
                return k;
        return EventLog::key(W::Unknown);
    };
    w.start();
    WAIT(w.status().state == LiveSampler::State::Running && w.history().end() > 3000);
    if (w.status().state != LiveSampler::State::Running)
        return std::printf("no connection: %s\n", w.status().error.c_str()), 1;
    const double alone = rate(), hz = w.status().coreHz;
    CHECK(recording() == 0 && log.runs().empty());

    std::puts("-- opening the panel makes the firmware start");
    write("g_timer_length", uint32_t(hz * 100e-6));
    dock->show();
    WAIT(w.status().events == LiveSampler::Status::Events::Running);
    WAIT(row("Timer") && row("SysTick") && row("waiter") && row("worker") && row("low") && row("idle") && row("filter"));
    CHECK(recording() == 1);
    QTest::qWait(500);
    emit panel.startOver();
    const uint32_t countBefore = read("g_timer_count");
    const double with = rate();
    QTest::qWait(1500);
    const uint32_t countAfter = read("g_timer_count");
    QTest::qWait(400);
    const auto timer = log.stats().at(keyOf("Timer"));
    std::printf("      %s; %s\n", qPrintable(panel.note()->text()), qPrintable(w.status().eventsError.c_str()));
    std::printf("      %.0f samples/s alone, %.0f with %.0f KB/s of events; one event takes the firmware %u cycles, at most %u\n", alone, with,
                double(w.status().eventBytes) / w.history().time(w.history().end() - 1) / 1024, read("g_event_cost"), read("g_event_cost_max"));
    CHECK(timer.count >= countAfter - countBefore && timer.count < countAfter - countBefore + 500);
    CHECK(std::abs(double(timer.count) / log.known() - 500) < 5);
    CHECK(log.lost() == 0);
    const double each = timer.total / double(timer.count);
    std::printf("      the timer's handler took %.1f us on average, at most %.1f\n", each * 1e6, timer.longest * 1e6);
    CHECK(each > 100e-6 && each < 115e-6 && timer.longest < 130e-6);
    double load = 0;
    for (const auto &[k, s] : log.stats()) {
        if (EventLog::what(k) != W::Mark)
            load += s.total;
        std::printf("      %-10s %6d times, %5.1f%%, longest %9s, wait %9s\n", qPrintable(log.name(k)), int(s.count), 100 * s.total / log.known(), qPrintable(durationText(s.longest)), qPrintable(durationText(s.longestWait)));
    }
    CHECK(std::abs(load / log.known() - 1) < 1e-9);
    CHECK(panel.messages()->topLevelItemCount() > 5);
    QStringList said;
    for (int i = 0; i < panel.messages()->topLevelItemCount(); i++)
        said << panel.messages()->topLevelItem(i)->text(1);
    CHECK(said.filter(QRegularExpression("^pass -\\d+ of 3, 0x00ab$")).size() > 5 && said.contains("four more") && said.contains("sync"));

    std::puts("-- halting: the times against the firmware's own");
    w.toggleHalt();
    WAIT(w.status().core == RunControl::State::Halted);
    QTest::qWait(300);
    CHECK(EventLog::what(log.runs().back().key) == W::Paused);
    std::vector<uint32_t> starts(256);
    const uint32_t count = read("g_timer_count");
    w.sampler().call([&](Memory &m, RunControl &) { const Memory::Op op{program.node("g_starts")->address, 256}; starts = m.batch({&op, 1}); });
    std::vector<double> begins; // of the handlers, the latest first
    const auto timerKey = keyOf("Timer");
    for (size_t i = log.runs().size(); i-- > 1 && begins.size() < 250;)
        if (log.runs()[i].key == timerKey && EventLog::what(log.runs()[i - 1].key) != W::Paused)
            begins.push_back(log.runs()[i].begin);
    // The core may have stopped in the handler, after its event but before it counted.
    const uint32_t newest = starts[(count - 1) % 256];
    uint32_t cycles = 0;
    w.sampler().call([&](Memory &m, RunControl &) { cycles = m.read32(0xE0001004); });
    const double age = double(cycles - newest) / hz, seenAge = log.runs().back().begin - begins.at(0);
    if (age - seenAge > 1e-3)
        begins.erase(begins.begin());
    std::printf("      the latest began %.2f us before the halt, by its event %.2f\n", age * 1e6, seenAge * 1e6);
    double worst = 0;
    for (size_t i = 0; i < 200 && i < begins.size(); i++)
        worst = std::max(worst, std::abs((begins[0] - begins[i]) * hz - double(newest - starts[(count - 1 - i) % 256])));
    std::printf("      200 handlers: off by at most %.0f cycles, or %.2f us\n", worst, worst / hz * 1e6);
    CHECK(begins.size() > 200 && worst < 1e-6 * hz);
    // The plotted count goes up right after the handler starts.
    const History &h = w.history();
    int wrong = 0, seen = 0, late = 0;
    double earliest = 1, latest = -1;
    for (size_t i = 1; i < 200; i++) {
        const double value = double(count - i);
        uint64_t s = h.find(begins[i] - 200e-6);
        while (s < h.end() && h.value(0, s) < value)
            s++;
        if (s >= h.end() || s == h.begin() || h.value(0, s) != value || !std::isfinite(h.value(0, s - 1)))
            continue;
        seen++;
        const double before = h.time(s - 1) - begins[i], after = h.time(s) - begins[i]; // it went up between these
        wrong += before > 8e-6 || after < -100e-6;
        late += after < -30e-6; // the count is read a little after its time, and now and then the probe takes longer
        earliest = std::min(earliest, after);
        latest = std::max(latest, before);
    }
    std::printf("      against the samples: %d of %d wrong. Seen from %.1f us, and not yet at up to %.1f us\n", wrong, seen, earliest * 1e6, latest * 1e6);
    CHECK(seen > 150 && wrong == 0 && late <= 5);
    w.plot()->setSpan(0.05);
    w.plot()->setPaused(true);
    QTest::qWait(100);
    w.grab().save(shots + "/events.png");
    CHECK(panel.messages()->topLevelItemCount() > 0);
    emit panel.table()->itemDoubleClicked(row("waiter"), 6);
    w.plot()->setSpan(0.002);
    QTest::mouseMove(w.plot(), QPoint(w.plot()->width() / 2, w.plot()->height() - 60));
    QTest::qWait(100);
    w.grab().save(shots + "/events-close.png");
    w.plot()->setPaused(false);

    CHECK(log.stats().at(keyOf("waiter")).longestWait < 1e-3);

    std::puts("-- going on");
    const auto lost = log.lost();
    const auto timers = log.stats().at(timerKey).count;
    w.toggleHalt();
    WAIT(w.status().core == RunControl::State::Running && log.stats().at(timerKey).count > timers + 200);
    CHECK(log.lost() == lost && w.status().events == LiveSampler::Status::Events::Running);
    size_t pauses = 0, runs = 0;
    for (size_t i = 0; i + 1 < log.runs().size(); i++) {
        pauses += EventLog::what(log.runs()[i].key) == W::Paused;
        runs += log.runs()[i].begin <= log.runs()[i + 1].begin;
    }
    CHECK(pauses == 1 && runs == log.runs().size() - 1);

    std::puts("-- more than the buffer can hold");
    const auto notes = log.notesBefore() + log.notes().size();
    write("g_flood", 20000);
    WAIT(log.lost() > 0);
    QTest::qWait(1500);
    size_t marks = 0;
    for (const auto &n : log.notes())
        marks += n.text == "Mark 3";
    std::printf("      %d of 20000 arrived, %d notes more. %s\n", int(marks), int(log.notesBefore() + log.notes().size() - notes), qPrintable(panel.note()->text()));
    CHECK(marks + log.lost() >= 20000 && marks + log.lost() < 24000);
    CHECK(panel.note()->text().contains(" lost: the buffer of 4,096 bytes"));
    const auto after = log.stats().at(timerKey).count;
    QTest::qWait(1000);
    CHECK(log.stats().at(timerKey).count - after > 450);

    std::puts("-- switched off, while the panel stays open");
    w.traffic()->setOn(TrafficPanel::Events, false);
    WAIT(w.status().events == LiveSampler::Status::Events::Off && recording() == 0 && panel.note()->text().contains("Bandwidth"));
    w.traffic()->setOn(TrafficPanel::Events, true);
    WAIT(w.status().events == LiveSampler::Status::Events::Running && recording() == 1 && w.traffic()->rate(TrafficPanel::Events) > 1000);

    std::puts("-- the firmware starts over");
    const auto notedBefore = log.stats().at(timerKey).count;
    CHECK(read("g_timer_count") > 2000);
    w.sampler().call([&](Memory &m, RunControl &c) {
        c.halt();
        clearInterrupts(m); // or one that it is in now would never come again
        c.writeRegister(20, 0); // on the main stack
        c.writeRegister(16, 1 << 24);
        c.writeRegister(15, readImage(argv[1]).entry & ~1u);
        c.resume();
    });
    QTest::qWait(1500);
    CHECK(read("g_timer_count") < 2000);
    WAIT(w.status().events == LiveSampler::Status::Events::Running && log.stats().at(timerKey).count > notedBefore + 400);

    std::puts("-- together with a stream, and with the terminal");
    CHECK(w.setStream("counted"));
    WAIT(w.status().stream == LiveSampler::Status::Stream::Running);
    QTest::qWait(1000);
    std::printf("      the stream has %.2f frames/s, %d lost\n", w.status().streamHz, int(w.status().streamLost));
    CHECK(std::abs(w.status().streamHz - 500) < 10 && w.status().streamLost == 0 && w.status().events == LiveSampler::Status::Events::Running);
    const auto withStream = log.stats().at(timerKey).count;
    QTest::qWait(1000);
    CHECK(log.stats().at(timerKey).count - withStream > 450);
    CHECK(w.setStream({}));

    std::puts("-- without variables, and closing it makes the firmware stop");
    CHECK(w.setPlotted("g_timer_count", false));
    const auto without = log.stats().at(timerKey).count;
    QTest::qWait(1000);
    CHECK(log.stats().at(timerKey).count - without > 450);
    dock->hide();
    WAIT(w.status().events == LiveSampler::Status::Events::Off);
    QTest::qWait(100);
    CHECK(recording() == 0);
    dock->show();
    WAIT(w.status().events == LiveSampler::Status::Events::Running && recording() == 1);
    w.stop();
    QTest::qWait(50);
    w.start();
    dock->hide();
    WAIT(w.status().state == LiveSampler::State::Running);
    CHECK(recording() == 0);
    std::puts("-- drawing as many as are kept");
    {
        EventLog full;
        std::vector<TargetEvent> many;
        for (uint32_t i = 0; i < 1100000; i++)
            many.push_back({.kind = i % 2 ? TargetEvent::Kind::InterruptExit : TargetEvent::Kind::InterruptEnter, .id = 16 + i / 2 % 5, .time = i * 50e-6});
        full.add(many);
        PlotWidget plot({});
        plot.resize(1500, 600);
        plot.setEvents(&full);
        for (const double span : {60.0, 1.0}) {
            plot.setSpan(span);
            QElapsedTimer timer2;
            timer2.start();
            for (int i = 0; i < 5; i++)
                plot.grab();
            std::printf("      %d changes, %g s of them drawn in %.1f ms\n", int(full.runs().size()), span, double(timer2.elapsed()) / 5);
        }
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
