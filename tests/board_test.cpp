// Drives the real window against the board. Start the PoC program first
// (poc/host/livepoll.py), then: board_test POC_ELF OTHER_ELF SCREENSHOT_DIR [MORE_ELFS]
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/spectrum_widget.h"
#include "app/variable_model.h"
#include "app/variable_panel.h"

#include "probe/cmsis_dap.h"
#include "probe/mem_ap.h"
#include "tests/memory_use.h"

#include <QAction>
#include <QApplication>
#include <QDir>
#include <QDockWidget>
#include <QFileDialog>
#include <QSettings>
#include <QTimer>
#include <QLabel>
#include <QLineEdit>
#include <QTreeView>
#include <functional>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTest>
#include <cmath>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

static QString statusText(const MainWindow &w)
{
    QString all;
    for (auto *l : w.statusBar()->findChildren<QLabel *>())
        all += l->text() + " | ";
    return all;
}

// Plots g_counter next to `names` and checks every sample against what the firmware
// computes from the counter. The reads are a few us apart, so a neighbouring tick is fine.
static void checkMembers(MainWindow &w, const std::vector<std::pair<QString, std::function<double(int64_t)>>> &members)
{
    CHECK(w.setPlotted("g_counter", true));
    for (const auto &m : members)
        if (!w.setPlotted(m.first, true))
            std::printf("FAIL  cannot plot %s\n", qPrintable(m.first)), failures++;
    w.start();
    QTest::qWait(900);
    w.stop();
    const History &h = w.history();
    CHECK(h.end() > 3000);
    for (size_t v = 0; v < members.size(); v++) {
        uint64_t wrong = 0;
        for (uint64_t i = h.begin(); i < h.end(); i++) {
            const auto n = int64_t(h.value(0, i));
            bool ok = false;
            for (int lag = -2; lag <= 2; lag++)
                {
                const double expected = members[v].second(n + lag);
                ok |= std::abs(expected - h.value(v + 1, i)) < std::max(1e-5, 1e-6 * std::abs(expected)); // see WordPlan
            }
            wrong += !ok;
        }
        std::printf("%s  %s: %llu of %llu wrong\n", wrong ? "FAIL" : "ok  ", qPrintable(members[v].first),
                    static_cast<unsigned long long>(wrong), static_cast<unsigned long long>(h.end()));
        failures += wrong != 0;
    }
    w.setPlotted("g_counter", false);
    for (const auto &m : members)
        w.setPlotted(m.first, false);
}

static void setColors(bool dark)
{
    QPalette p = dark ? QPalette(QColor(0x2a, 0x2e, 0x32)) : QPalette(QColor(0xef, 0xf0, 0xf1));
    p.setColor(QPalette::Base, dark ? QColor(0x1b, 0x1e, 0x20) : QColor(Qt::white));
    QApplication::setPalette(p);
}

int main(int argc, char **argv)
{
    QStandardPaths::setTestModeEnabled(true); // leave the user's settings alone
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("bmdebug-test");
    if (argc < 4)
        return std::puts("usage: board_test POC_ELF OTHER_ELF SCREENSHOT_DIR"), 2;
    const QString shots = argv[3];
    setColors(false);

    { // replies stay matched to their commands when a read fails halfway through a stream
        const auto dap = std::make_unique<probe::CmsisDap>();
        probe::MemAp memory(*dap, 8'000'000);
        const uint32_t cpuid = memory.read32(0xE000ED00);
        int failed = 0, good = 0;
        for (int i = 0; i < 200; i++) {
            const uint32_t addresses[] = {0xE000ED00, 0x00F00000}; // nothing is at the second
            try {
                memory.repeat(addresses, [](std::span<const uint32_t>) { return true; }, false, nullptr);
            } catch (const std::exception &) {
                failed++;
            }
            try {
                memory.reconnect();
                good += memory.read32(0xE000ED00) == cpuid && memory.read32(0xE000EDF4 + 8) != cpuid;
            } catch (const std::exception &) {
            }
        }
        std::printf("      %d reads failed as they should, and %d times all was well after it\n", failed, good);
        CHECK(failed == 200 && good == 200);
    }

    MainWindow w;
    w.resize(1200, 720);
    w.show();
    CHECK(!w.openElf("/nonexistent", true));
    CHECK(w.openElf(argv[1]));

    const auto ramp = [](int k) { return [k](int64_t n) { return double((n % 1000 - 500) * k); }; };
    checkMembers(w, {{"g_motor.ticks", [](int64_t n) { return double(n); }},
                     {"g_motor.gains.ki", [](int64_t) { return 0.25; }},
                     {"g_motor.axis[0]", ramp(1)},
                     {"g_motor.axis[2]", ramp(3)},
                     {"g_motor.low_byte", [](int64_t n) { return double(n & 255); }},
                     {"g_motor.phase", [](int64_t n) { return double(n & 7); }},
                     {"g_motor.offset", [](int64_t n) { return double(n & 15) - 8; }}});
    checkMembers(w, {{"g_motor.raw.word", [](int64_t n) { return double(uint32_t(~n)); }},
                     {"g_motor.raw.byte[1]", [](int64_t n) { return double(uint32_t(~n) >> 8 & 255); }},
                     {"g_motor.negative", [](int64_t n) { return double(-n); }},
                     {"g_points[3].x", [](int64_t) { return 3.0; }},
                     {"g_points[3].y", [](int64_t n) { return double(n % 100 + 3); }},
                     {"g_grid[1][2]", [](int64_t) { return 12.0; }}});
    // Of 64 bits, so the halves are read one after the other. A mix of two values would be far off.
    checkMembers(w, {{"g_motor.wide", [](int64_t n) { return std::ldexp(double(n), 28); }},
                     {"g_motor.around", [](int64_t n) { return std::ldexp(double(std::abs(n % 256 - 128) - 64), 29); }},
                     {"g_motor.real", [](int64_t n) { return double(n) * 1.1; }}});
    CHECK(!w.setPlotted("g_motor", true));

    // Spectrum. The board's tick is 10 kHz by its own clock, so scale by what that measures.
    auto *dock = w.findChild<QDockWidget *>("spectrum");
    CHECK(dock->isHidden());
    dock->show();
    w.setPlotted("g_sine", true);
    w.setPlotted("g_motor.phase", true);
    w.setPlotted("g_counter", true);
    w.start();
    QTest::qWait(2300);
    {
        const History &rec = w.history();
        const uint64_t a = rec.begin(), b = rec.end() - 1;
        const double tick = (rec.value(2, b) - rec.value(2, a)) / (rec.time(b) - rec.time(a));
        const auto tone = [&](const char *name, double hz, double amplitude, double tolerance) {
            CHECK(w.spectrum()->select(name));
            const auto &s = w.spectrum()->spectrum();
            CHECK(s.has_value());
            if (!s)
                return;
            std::printf("      %s: %.3f Hz (expected %.3f), amplitude %.4f (expected %.4f), up to %.0f Hz\n", name,
                        s->peakHz, hz, s->peakAmplitude, amplitude, s->sampleHz / 2);
            CHECK(std::abs(s->peakHz - hz) < s->binHz * 0.1);
            CHECK(std::abs(s->peakAmplitude / amplitude - 1) < tolerance);
        };
        tone("g_sine", tick / 1000, 1, 0.01);
        w.grab().save(shots + "/spectrum-sine.png");
        // Sawtooth 0..7, one step per tick: the fundamental of eight held steps.
        const double x = M_PI / 8;
        tone("g_motor.phase", tick / 8, 1 / std::sin(x) * std::sin(x) / x, 0.1);
        QElapsedTimer cost;
        w.spectrum()->setPoints(65536);
        cost.start();
        w.spectrum()->refresh(w.plot()->viewEnd(), true);
        if (!w.spectrum()->spectrum())
            return std::puts("FAIL  no samples: is the PoC program running?"), 1;
        std::printf("      %zu-point refresh %lld ms\n", w.spectrum()->spectrum()->amplitude.size() * 2,
                    static_cast<long long>(cost.elapsed()));
        w.spectrum()->setPoints(8192);
        // Freezing holds the spectrum as well.
        w.plot()->setPaused(true);
        const double held = w.spectrum()->spectrum()->amplitude[50];
        QTest::qWait(300);
        CHECK(w.spectrum()->spectrum()->amplitude[50] == held);
        setColors(true);
        w.spectrum()->setDecibels(false);
        auto *view = w.spectrum()->findChildren<QWidget *>(Qt::FindDirectChildrenOnly).last();
        const double nyquist = w.spectrum()->spectrum()->sampleHz / 2;
        QTest::mouseMove(view, {int(100 + (view->width() - 114) * tick / 8 / nyquist), view->height() / 2});
        QTest::qWait(50);
        w.grab().save(shots + "/spectrum-saw-dark.png");
        setColors(false);
        w.spectrum()->setDecibels(true);
    }
    w.stop();
    CHECK(w.exportCsv(shots + "/export.csv", 1.0, 1.5));
    // Through the menu and dialog, with the suggested file name.
    QSettings().setValue("exportFolder", shots);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    for (auto *action : w.actions()) {
        // Qt's file dialog starts threads that crash ThreadSanitizer.
        if (!action->text().endsWith(QString::fromUtf8("…")) || action->text().startsWith("Open") || qEnvironmentVariableIsSet("SKIP_DIALOG"))
            continue;
        CHECK(action->isEnabled());
        QTimer::singleShot(300, [&] {
            if (auto *d = w.findChild<QFileDialog *>())
                static_cast<QDialog *>(d)->accept();
        });
        const auto files = [&] { return QDir(shots).entryInfoList({"poc-*.csv"}); };
        for (const auto &f : files())
            QFile::remove(f.filePath());
        action->trigger();
        CHECK(files().size() == 1 && files().first().size() > 10000);
        std::printf("      %s -> %s, %lld KB\n", qPrintable(action->text()), qPrintable(files().value(0).fileName()),
                    static_cast<long long>(files().value(0).size() / 1024));
    }
    QString why;
    CHECK(!w.exportCsv("/nonexistent/x.csv", 0, 1, &why) && !why.isEmpty());
    dock->hide();
    for (const auto *n : {"g_sine", "g_motor.phase", "g_counter"})
        w.setPlotted(n, false);

    // Streams: the same frames through our own format and through RTT, next to a polled
    // variable. Left is a 1 kHz sine, right counts frames.
    dock->show();
    w.plot()->setSpan(0.02);
    CHECK(w.setPlotted("g_counter", true));
    for (const char *name : {"audio_in", "RTT1"}) {
        CHECK(w.setStream(name));
        w.start();
        QTest::qWait(3500);
        const auto status = w.status();
        const History &f = w.streamHistory(), &poll = w.history();
        std::printf("      %s: %.1f frames/s, %llu lost, %.0f polled samples/s\n", name, status.streamHz,
                    static_cast<unsigned long long>(status.streamLost), w.sampleRate());
        CHECK(f.variables().size() == 2 && f.end() > 100000);
        CHECK(status.streamLost == 0 && !status.streamOverrun);
        if (f.variables().size() != 2 || f.empty())
            continue;
        uint64_t wrong = 0;
        for (uint64_t i = f.begin() + 1; i < f.end(); i++)
            wrong += uint16_t(int(f.value(1, i)) - int(f.value(1, i - 1))) != 1 || f.time(i) <= f.time(i - 1);
        CHECK(wrong == 0);
        // The firmware makes 4.8 frames per tick, so both lanes must agree on the time.
        double worst = 0;
        for (uint64_t i = poll.find(2); i < poll.find(3); i += 97) {
            const uint64_t k = f.find(poll.time(i));
            const double expected = poll.value(0, i) * 4.8;
            const auto off = int16_t(uint16_t(int64_t(expected)) - uint16_t(int(f.value(1, k))));
            worst = std::max(worst, std::abs(off / status.streamHz));
        }
        std::printf("      stream and polled variable agree to %.2f ms\n", worst * 1000);
        CHECK(worst < 0.002);
        CHECK(w.spectrum()->select(QString(name) + ":0"));
        const auto &s = w.spectrum()->spectrum();
        CHECK(s && std::abs(s->peakHz - status.streamHz / 48) < 0.5 && std::abs(s->peakAmplitude / 20000 - 1) < 0.001);
        if (s)
            std::printf("      peak %.2f Hz, amplitude %.1f\n", s->peakHz, s->peakAmplitude);
        w.grab().save(shots + "/stream-" + name + ".png");
        CHECK(w.exportCsv(shots + "/both.csv", 2, 2.1) && QFile::exists(shots + "/both-stream.csv"));

        // An expression of its channels, one of which is then taken off.
        const QString left = QString(name) + ":0", text = left + " * 2 + abs(" + name + ":1)";
        QString error;
        CHECK(!w.setPlotted("g_counter - " + left, true, &error) && error.contains("do not go together"));
        CHECK(!w.setPlotted("nothing:0 * 2", true, &error) && error.contains("nothing is not running"));
        CHECK(w.setPlotted(text, true) && f.variables().size() == 3 && f.variables()[2].name == text.toStdString());
        const uint64_t first = f.end();
        QTest::qWait(300);
        wrong = 0;
        for (uint64_t i = first; i < f.end(); i++)
            wrong += f.value(2, i) != f.value(0, i) * 2 + std::abs(f.value(1, i));
        CHECK(f.end() > first + 5000 && wrong == 0);
        emit w.plot()->removeRequested(1); // after g_counter
        CHECK(f.variables().size() == 2 && f.variables()[1].name == text.toStdString());
        const uint64_t second = f.end();
        QTest::qWait(300);
        CHECK(f.end() > second + 5000 && std::isfinite(f.value(1, f.end() - 1)));
        CHECK(w.setStream(name)); // chosen again, everything is back
        CHECK(QTest::qWaitFor([&] { return f.variables().size() == 3 && f.end() > 5000; }, 3000));
        CHECK(f.variables().size() == 3 && std::isfinite(f.value(2, f.end() - 1)));
        CHECK(w.setPlotted(text, false) && f.variables().size() == 2);
        w.stop();
    }
    CHECK(w.setStream("RTT0")); // the text terminal: no format
    w.start();
    QTest::qWait(600);
    std::printf("      %s\n", qPrintable(statusText(w)));
    CHECK(statusText(w).contains("does not describe its data"));
    CHECK(w.sampleRate() >= 0 && w.history().end() > 1000); // polling goes on
    CHECK(w.setStream("audio_in")); // switch while running
    QTest::qWait(1200);
    CHECK(w.streamHistory().end() > 10000);
    CHECK(w.setStream({}));
    CHECK(w.streamHistory().variables().empty());
    const uint64_t polled = w.history().end();
    QTest::qWait(200);
    CHECK(w.history().end() > polled);
    w.stop();
    w.setPlotted("g_counter", false);
    w.plot()->setSpan(1);
    dock->hide();

    // The tree: search opens structs, and long arrays load in groups when opened.
    auto *tree = w.variables()->tree();
    auto *filter = w.variables()->findChild<QLineEdit *>();
    auto *model = w.variables()->model();
    filter->setText("gains.k");
    CHECK(tree->model()->rowCount() == 1);
    CHECK(tree->isExpanded(tree->model()->index(0, 0)));
    filter->clear();
    const auto item = [&](const QString &name) { return model->findItems(name).value(0); };
    CHECK(item("g_history") && item("g_history")->rowCount() == 0 && model->hasChildren(item("g_history")->index()));
    CHECK(w.setPlotted("g_history[150]", true)); // ticked before it is ever shown
    model->fetchMore(item("g_history")->index());
    CHECK(item("g_history")->rowCount() == 3);
    auto *group = item("g_history")->child(1);
    CHECK(group->text() == QString::fromUtf8("[100 … 199]"));
    model->fetchMore(group->index());
    CHECK(group->rowCount() == 100 && group->child(50)->checkState() == Qt::Checked);
    group->child(50)->setCheckState(Qt::Unchecked);
    group->child(51)->setCheckState(Qt::Checked);
    w.setPlotted("g_motor.axis[1]", true);
    w.setPlotted("g_motor.phase", true);
    w.plot()->setSpan(0.05);
    w.start();
    QTest::qWait(700);
    CHECK(w.history().variables().size() == 3 && w.history().variables()[0].name == "g_history[151]");
    tree->collapseAll();
    for (const auto *n : {"g_motor", "g_history"})
        tree->expand(static_cast<VariableFilter *>(tree->model())->mapFromSource(item(n)->index()));
    QTest::qWait(100);
    w.grab().save(shots + "/structs.png");
    w.stop();
    for (const auto *n : {"g_history[151]", "g_motor.axis[1]", "g_motor.phase"})
        w.setPlotted(n, false);
    w.plot()->setSpan(1);

    CHECK(w.setPlotted("g_sine", true));
    CHECK(w.setPlotted("g_counter", true));
    w.start();
    QTest::qWait(3000);
    std::printf("      %s\n", qPrintable(statusText(w)));
    const History &h = w.history();
    CHECK(w.sampleRate() > 5000);
    CHECK(!statusText(w).contains("not running"));

    bool ordered = true, sineOk = true;
    double span = 0, ticks = 0;
    for (uint64_t i = h.begin() + 1; i < h.end(); i++) {
        ordered &= h.time(i) > h.time(i - 1) && h.value(1, i) >= h.value(1, i - 1);
        sineOk &= std::abs(h.value(0, i)) <= 1.0;
    }
    span = h.time(h.end() - 1) - h.time(h.begin());
    ticks = h.value(1, h.end() - 1) - h.value(1, h.begin());
    CHECK(ordered);
    CHECK(sineOk);
    std::printf("      counter %.1f ticks/s of target time\n", ticks / span);
    CHECK(std::abs(ticks / span / 10000 - 1) < 0.01);
    w.grab().save(shots + "/light.png");

    // Add a variable while running: the others keep their history.
    const uint64_t before = h.end();
    CHECK(w.setPlotted("g_tick_hz", true));
    QTest::qWait(600);
    CHECK(h.end() > before + 2000);
    CHECK(!std::isnan(h.value(0, before - 1)) && std::isnan(h.value(2, before - 1)));
    CHECK(h.value(2, h.end() - 1) == 10000);

    // Freeze: the view holds still while sampling goes on. Then hover.
    w.plot()->setPaused(true);
    const uint64_t frozen = h.end();
    setColors(true);
    QTest::mouseMove(w.plot(), {w.plot()->width() / 2, w.plot()->height() / 2});
    QTest::qWait(400);
    CHECK(h.end() > frozen);
    w.plot()->setSpan(0.25);
    w.grab().save(shots + "/dark-hover.png");
    w.plot()->setPaused(false);

    // Nothing ticked, then something again.
    for (const char *n : {"g_sine", "g_counter", "g_tick_hz"})
        w.setPlotted(n, false);
    QTest::qWait(500);
    const uint64_t idle = h.end();
    QTest::qWait(200);
    CHECK(h.end() == idle);
    w.setPlotted("g_counter", true);
    QTest::qWait(500);
    CHECK(h.end() > idle);
    CHECK(h.time(h.end() - 1) - h.time(idle - 1) > 0.6); // the gap shows up in the time line

    // Fewer of them in the plot, though as many are read.
    w.setPlotRate(100);
    QTest::qWait(200);
    const uint64_t few = h.end();
    const double from = h.time(few - 1);
    QTest::qWait(2000);
    const double kept = double(h.end() - few) / (h.time(h.end() - 1) - from);
    std::printf("      %.0f samples/s read, %.1f kept\n", w.sampleRate(), kept);
    CHECK(kept > 95 && kept < 101 && w.sampleRate() > 5000);
    CHECK(statusText(w).contains(", 100 kept"));
    w.setPlotRate(0);
    QTest::qWait(500);

    QElapsedTimer paint;
    w.setPlotted("g_sine", true);
    w.plot()->setSpan(30);
    QTest::qWait(300);
    paint.start();
    for (int i = 0; i < 10; i++)
        w.plot()->grab();
    std::printf("      paint %.1f ms with %llu samples, memory %ld MB\n", double(paint.elapsed()) / 10,
                static_cast<unsigned long long>(h.end() - h.begin()), long(residentMb() * 1000) / 1024);

    paint.start();
    w.stop();
    CHECK(paint.elapsed() < 200);
    CHECK(statusText(w).contains("Not connected"));
    w.start(); // reconnect
    QTest::qWait(1500);
    CHECK(h.end() > 5000);

    w.stop();
    { // another program has the probe
        probe::CmsisDap other;
        w.start();
        QTest::qWait(300);
        std::printf("      %s\n", qPrintable(statusText(w)));
        CHECK(statusText(w).contains("claiming the probe"));
    }
    w.start(); // and recovers once it is free
    QTest::qWait(800);
    CHECK(h.end() > 1000);

    // Halt, step and continue. The plot shows a gap, and time goes on by the clock on the wall.
    CHECK(w.plot() && w.setPlotted("g_counter", true));
    const auto isHalted = [&] { return w.status().core == probe::RunControl::State::Halted; };
    w.activateWindow(); // shortcuts need the focus
    CHECK(QTest::qWaitForWindowActive(&w, 1000));
    QTest::keyClick(&w, Qt::Key_F8);
    CHECK(QTest::qWaitFor(isHalted, 1000));
    const uint64_t atHalt = h.end();
    const double tHalt = h.time(atHalt - 1);
    QTest::qWait(500);
    CHECK(h.end() - atHalt < 3000); // only what was still queued
    std::printf("      %s\n", qPrintable(statusText(w)));
    CHECK(statusText(w).contains("halted at"));
    const uint32_t pc = w.status().pc;
    QTest::keyClick(&w, Qt::Key_F10, Qt::ControlModifier);
    CHECK(QTest::qWaitFor([&] { return w.status().pc != pc; }, 1000));
    w.plot()->setSpan(2);
    w.grab().save(shots + "/halted.png");
    QTest::keyClick(&w, Qt::Key_F8);
    CHECK(QTest::qWaitFor([&] { return !isHalted(); }, 1000));
    QTest::qWait(600);
    uint64_t gap = h.begin();
    for (uint64_t i = h.begin() + 1; i < h.end(); i++)
        if (h.time(i) - h.time(i - 1) > h.time(gap + 1) - h.time(gap))
            gap = i - 1;
    std::printf("      gap of %.3f s, starting %.3f s after the halt was seen\n", h.time(gap + 1) - h.time(gap), h.time(gap) - tHalt);
    CHECK(h.time(gap + 1) - h.time(gap) > 0.4);
    CHECK(h.end() > atHalt + 2000);
    w.grab().save(shots + "/resumed.png");

    { // The window as a client of a GDB server: its own kind, in a second window.
        const uint16_t port = w.serveGdb(true, 0);
        CHECK(port != 0);
        MainWindow client;
        client.resize(1200, 720);
        client.show();
        CHECK(client.openElf(argv[1]) && client.setPlotted("g_counter", true) && client.setPlotted("g_motor.phase", true));
        client.setEndpoint(probe::Endpoint::Kind::GdbServer, QString("localhost:%1").arg(port));
        client.start();
        QTest::qWait(2500);
        std::printf("      %s\n", qPrintable(statusText(client)));
        CHECK(client.history().end() > 100 && client.status().liveReads);
        CHECK(statusText(w).contains("GDB connected"));
        const History &c = client.history();
        const uint64_t i0 = c.find(0.5), i1 = c.end() - 1;
        const double perSecond = (c.value(0, i1) - c.value(0, i0)) / (c.time(i1) - c.time(i0));
        std::printf("      counter %.0f/s as seen through the GDB server\n", perSecond);
        CHECK(std::abs(perSecond / 10000 - 1) < 0.02);
        client.grab().save(shots + "/client.png");
        client.toggleHalt();
        CHECK(QTest::qWaitFor([&] { return isHalted() && client.status().core == probe::RunControl::State::Halted; }, 1000));
        client.toggleHalt();
        CHECK(QTest::qWaitFor([&] { return !isHalted(); }, 1000));
        client.stop();
        CHECK(QTest::qWaitFor([&] { return !statusText(w).contains("GDB connected"); }, 1000));
        CHECK(!isHalted());
        w.serveGdb(false);
    }

    CHECK(w.openElf(argv[2])); // a different program: must warn
    w.start();
    QTest::qWait(700);
    std::printf("      %s\n", qPrintable(statusText(w)));
    CHECK(statusText(w).contains("not running this ELF"));
    w.stop();
    for (int i = 4; i < argc; i++) { // extra ELFs: just open and expand them
        QElapsedTimer open;
        open.start();
        CHECK(w.openElf(argv[i], true));
        std::printf("      opened in %lld ms, memory %ld MB\n", static_cast<long long>(open.elapsed()), long(residentMb() * 1000) / 1024);
        filter->setText("st");
        filter->clear();
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
