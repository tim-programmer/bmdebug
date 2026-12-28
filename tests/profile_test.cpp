// The profile, on the board running the PoC program: profile_test POC_ELF SCREENSHOT_DIR
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/profile_panel.h"

#include <QApplication>
#include <QComboBox>
#include <QDockWidget>
#include <QLabel>
#include <QPushButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeWidget>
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
        return std::puts("usage: profile_test POC_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("profile-test");

    MainWindow w;
    w.resize(1500, 900);
    w.show();
    CHECK(w.openElf(argv[1]) && w.setPlotted("g_counter", true));
    auto &p = *w.profile();
    auto *dock = w.findChild<QDockWidget *>("profile");
    const auto rate = [&] {
        const auto start = w.history().end();
        const double from = w.history().time(start - 1);
        QTest::qWait(1500);
        return double(w.history().end() - start) / (w.history().time(w.history().end() - 1) - from);
    };
    const auto print = [&] {
        double all = 0;
        for (int i = 0; i < p.tree()->topLevelItemCount(); i++) {
            const auto *f = p.tree()->topLevelItem(i);
            all += f->data(1, Qt::UserRole).toDouble();
            double lines = 0;
            for (int l = 0; l < f->childCount(); l++)
                lines += f->child(l)->data(1, Qt::UserRole).toDouble();
            if (f->childCount() < 100 && std::abs(lines - f->data(1, Qt::UserRole).toDouble()) > 1e-9)
                std::printf("FAIL  the lines of %s do not add up\n", qPrintable(f->text(0))), failures++;
            if (i < 8)
                std::printf("      %-24s %6s  %s\n", qPrintable(f->text(0)), qPrintable(f->text(1)), qPrintable(f->text(2)));
        }
        CHECK(std::abs(all - 1) < 1e-9);
    };
    w.start();
    WAIT(w.status().state == LiveSampler::State::Running && w.history().end() > 3000);
    if (w.status().state != LiveSampler::State::Running)
        return std::printf("no connection: %s\n", w.status().error.c_str()), 1;
    const double alone = rate();
    CHECK(p.tree()->topLevelItemCount() == 0);

    std::puts("-- since the start");
    dock->show();
    WAIT(p.tree()->topLevelItemCount() > 3);
    const double with = rate();
    std::printf("      %.0f samples/s, %.0f with the profile\n", alone, with);
    print();
    std::printf("      %s\n", qPrintable(p.note()->text()));
    // The program waits in its main loop for most of the time.
    CHECK(p.share("start") > 0.75 && p.share("start") < 0.97 && p.tree()->topLevelItem(0)->text(0) == "start");
    CHECK(p.share("SysTick_Handler") > 0.005 && p.share("audio_block") > 0.002);
    CHECK(p.share("(unknown)") < 0.01);
    p.tree()->topLevelItem(0)->setExpanded(true);
    CHECK(dock->grab().save(QString(argv[2]) + "/profile.png"));

    std::puts("-- it goes on counting, and what is open stays open");
    const auto samples = [&] { return p.note()->text().section(' ', 0, 0).remove(',').toULongLong(); };
    const auto before = samples();
    WAIT(samples() > before + 5000);
    CHECK(p.tree()->topLevelItem(0)->isExpanded());
    p.findChild<QPushButton *>()->click();
    WAIT(samples() > 0 && samples() < before);

    std::puts("-- halted, nothing is counted");
    w.toggleHalt();
    WAIT(w.status().core == RunControl::State::Halted);
    QTest::qWait(700);
    const auto held = samples();
    QTest::qWait(700);
    CHECK(samples() == held);
    const auto pc = w.status().pc;
    w.toggleHalt();
    WAIT(samples() > held);
    (void)pc;

    std::puts("-- only what the plot shows");
    auto *plot = w.findChild<PlotWidget *>();
    plot->setSpan(0.1);
    p.setOnlyPlot(true);
    WAIT(samples() > 500 && samples() < 3000);
    plot->setPaused(true);
    QTest::qWait(700);
    const auto still = samples();
    const QString first = p.tree()->topLevelItem(0)->text(1);
    QTest::qWait(700);
    CHECK(samples() == still && p.tree()->topLevelItem(0)->text(1) == first);
    print();
    p.setOnlyPlot(false);
    WAIT(samples() > still);

    std::puts("-- to the source, and to the instructions");
    emit p.tree()->itemDoubleClicked(p.tree()->topLevelItem(0), 0);
    WAIT(w.debugger()->source()->isVisible());
    CHECK(w.grab().save(QString(argv[2]) + "/profile-window.png"));

    std::puts("-- closed, it costs nothing");
    dock->hide();
    plot->setPaused(false);
    QTest::qWait(300);
    const double after = rate();
    std::printf("      %.0f samples/s\n", after);
    CHECK(after > 0.95 * alone);
    w.stop();
    std::printf("%d failures\n", failures);
    return failures != 0;
}
