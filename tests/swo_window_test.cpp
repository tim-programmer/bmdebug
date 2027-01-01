// The window with SWO, on a board whose probe can receive it: swo_window_test POC_ELF SCREENSHOT_DIR
#include "app/event_panel.h"
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/profile_panel.h"
#include "app/terminal_panel.h"

#include <QApplication>
#include <QDockWidget>
#include <QLabel>
#include <QPlainTextEdit>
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

    std::puts("-- halting and going on");
    w.sampler().call([](Memory &, RunControl &c) { c.halt(); });
    QTest::qWait(300);
    w.sampler().call([](Memory &, RunControl &c) { c.resume(); });
    const auto before = words();
    WAIT(words() > before + 50'000);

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
