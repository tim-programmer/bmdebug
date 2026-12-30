// Plots of expressions, on the board running the PoC program: expression_test POC_ELF SCREENSHOT_DIR
#include <QDockWidget>
#include "app/xy_widget.h"
#include "app/expression_list.h"
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/spectrum_widget.h"

#include <QAction>
#include <QApplication>
#include <QFile>
#include <QLineEdit>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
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
        return std::puts("usage: expression_test POC_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("expression-test");
    const QString shots = argv[2];

    MainWindow w;
    w.resize(1500, 900);
    w.show();
    CHECK(w.openElf(argv[1]));
    const auto enter = [&](const char *text) {
        w.expression()->setText(text);
        QTest::keyClick(w.expression(), Qt::Key_Return);
    };
    const auto names = [&] {
        QStringList all;
        for (const auto &v : w.history().variables())
            all << QString::fromStdString(v.name);
        return all;
    };
    const auto rate = [&] {
        QTest::qWait(300);
        const auto start = w.history().end();
        const double from = w.history().time(start - 1);
        QTest::qWait(1500);
        return double(w.history().end() - start) / (w.history().time(w.history().end() - 1) - from);
    };
    // How many of the last samples there are, and in how many `right` does not hold.
    const auto check = [&](auto right) {
        const History &h = w.history();
        const uint64_t from = std::max(h.begin(), h.end() - std::min<uint64_t>(h.end(), 5000));
        size_t wrong = 0;
        for (uint64_t i = from; i < h.end(); i++)
            wrong += !right(h, i);
        std::printf("      %d samples, %d wrong\n", int(h.end() - from), int(wrong));
        return h.end() - from == 5000 && wrong == 0;
    };

    std::puts("-- an expression alone samples what it needs");
    enter("g_sine * 2 + 1");
    CHECK(names() == QStringList{"g_sine * 2 + 1"} && w.expression()->text().isEmpty());
    w.start();
    WAIT(w.history().end() > 20000);
    CHECK(w.setPlotted("g_sine", true));
    QTest::qWait(700);
    CHECK(check([](const History &h, uint64_t i) { return h.value(0, i) == h.value(1, i) * 2 + 1; }));
    const double plain = rate();

    std::puts("-- several, with variables that are not plotted themselves");
    enter("g_counter & 7");
    enter("(g_counter & 1) == 0");
    enter("g_counter + g_motor.negative");
    CHECK(names().size() == 5);
    CHECK(w.setPlotted("g_counter", true));
    QTest::qWait(700);
    CHECK(check([](const History &h, uint64_t i) {
        const auto n = uint32_t(h.value(5, i));
        return h.value(2, i) == (n & 7) && h.value(3, i) == !(n & 1);
    }));
    { // two that change together, but are read one after the other
        const History &h = w.history();
        size_t zero = 0, all = 0;
        double most = 0;
        for (uint64_t i = h.end() - 5000; i < h.end(); i++) {
            all++;
            zero += h.value(4, i) == 0;
            most = std::max(most, std::abs(h.value(4, i)));
        }
        std::printf("      the sum is 0 in %d of %d samples, and at most %g off\n", int(zero), int(all), most);
        CHECK(zero > all / 4 && most <= 1);
    }
    std::printf("      %.0f samples/s with one variable, %.0f with four that come from three places\n", plain, rate());
    w.plot()->setSpan(0.05);
    w.spectrum()->parentWidget()->show();
    QTest::qWait(500);
    w.grab().save(shots + "/expressions.png");

    std::puts("-- one against another");
    w.findChild<QDockWidget *>("xy")->show();
    CHECK(w.xy()->select("g_sine", "g_sine * 2 + 1"));
    w.plot()->setSpan(1);
    WAIT(w.xy()->samples() > 2000);
    const auto straight = [&] {
        const auto &p = w.xy()->points();
        return !p.empty() && std::all_of(p.begin(), p.end(), [](const QPointF &v) { return std::isnan(v.x()) || v.y() == v.x() * 2 + 1; });
    };
    CHECK(straight() && w.xy()->bounds()->width() > 0);
    const double end = w.plot()->viewEnd();
    w.plot()->setMarkers(std::pair(end - 0.2, end - 0.3)); // only what is between them
    QTest::qWait(200);
    std::printf("      %d samples between the markers\n", int(w.xy()->samples()));
    CHECK(w.xy()->samples() > 100 && w.xy()->samples() < 0.13 * w.sampleRate() && straight());
    w.plot()->setMarkers({});
    w.grab().save(shots + "/xy.png");
    w.findChild<QDockWidget *>("xy")->hide();

    std::puts("-- changing one keeps the others");
    emit w.plot()->changeRequested(2);
    CHECK(w.expression()->text() == "g_counter & 7");
    enter("g_counter &");
    CHECK(w.statusBar()->currentMessage().startsWith("Cannot plot that: ") && names().contains("g_counter & 7"));
    std::printf("      %s\n", qPrintable(w.statusBar()->currentMessage()));
    w.expression()->clear();
    emit w.plot()->changeRequested(2);
    enter("g_counter & 3");
    CHECK(names().contains("g_counter & 3") && !names().contains("g_counter & 7") && names().size() == 6);
    emit w.plot()->removeRequested(0);
    CHECK(!names().contains("g_sine * 2 + 1") && names().size() == 5);

    std::puts("-- listed, and switched off and on there");
    auto &list = *w.expressions();
    const auto item = [&](const char *text) { return list.findItems(text, Qt::MatchExactly).value(0); };
    const auto click = [&](const char *text) {
        list.scrollToItem(item(text));
        const QRect at = list.visualItemRect(item(text));
        QTest::mouseClick(list.viewport(), Qt::LeftButton, {}, {at.left() + 10, at.center().y()});
        QTest::qWait(50);
    };
    // The one that was taken off the plot is still there. The one that was changed is not.
    CHECK(list.isVisible() && list.topLevelItemCount() == 4 && item("g_sine * 2 + 1") && !item("g_counter & 7"));
    CHECK(item("g_sine * 2 + 1")->checkState(0) == Qt::Unchecked && item("g_counter & 3")->checkState(0) == Qt::Checked);
    click("g_sine * 2 + 1");
    CHECK(names().contains("g_sine * 2 + 1") && item("g_sine * 2 + 1")->checkState(0) == Qt::Checked);
    click("g_counter & 3");
    CHECK(!names().contains("g_counter & 3") && item("g_counter & 3") && item("g_counter & 3")->checkState(0) == Qt::Unchecked);
    QTest::qWait(300);
    w.grab().save(shots + "/expression-list.png");
    click("g_counter & 3");
    click("g_sine * 2 + 1");
    CHECK(names().contains("g_counter & 3") && !names().contains("g_sine * 2 + 1"));
    enter("g_sine * 2 + 1"); // typing it again does not list it twice
    CHECK(list.topLevelItemCount() == 4 && names().contains("g_sine * 2 + 1"));
    emit list.changeRequested("g_sine * 2 + 1");
    CHECK(w.expression()->text() == "g_sine * 2 + 1");
    enter("pow(g_sine, 2)");
    CHECK(list.topLevelItemCount() == 4 && !item("g_sine * 2 + 1") && names().contains("pow(g_sine, 2)"));
    list.setCurrentItem(item("pow(g_sine, 2)"));
    QTest::keyClick(&list, Qt::Key_Delete);
    CHECK(list.topLevelItemCount() == 3 && !names().contains("pow(g_sine, 2)") && names().size() == 5);

    std::puts("-- at most as many as there are colours");
    enter("g_counter + 1");
    enter("g_counter + 2");
    enter("g_counter + 3");
    CHECK(names().size() == 8);
    enter("g_counter + 4");
    CHECK(names().size() == 8 && w.expression()->text() == "g_counter + 4");
    w.expression()->clear();
    emit w.plot()->changeRequested(size_t(names().indexOf("g_counter + 1")));
    enter("g_counter + 5");
    CHECK(names().size() == 8 && names().contains("g_counter + 5") && !names().contains("g_counter + 1"));

    std::puts("-- the plot starts over");
    {
        auto *clear = w.plot()->actions().last();
        CHECK(clear && clear->isEnabled());
        const double last = w.history().time(w.history().end() - 1);
        const auto plotted = names();
        w.plot()->setPaused(true);
        clear->trigger();
        CHECK(w.history().empty() || w.history().time(w.history().begin()) > last);
        CHECK(!w.plot()->isVisible() || !w.plot()->paused());
        WAIT(w.history().end() > 2000);
        CHECK(w.history().time(w.history().begin()) > last && names() == plotted);
        QTest::qWait(1500);
        CHECK(w.sampleRate() > 1000 && w.sampleRate() < 100000);
    }

    std::puts("-- markers and statistics");
    {
        auto *plot = w.plot();
        const auto action = [&](const char *text) { for (auto *a : plot->actions()) if (a->text() == text) return a; return static_cast<QAction *>(nullptr); };
        const auto sine = size_t(names().indexOf("g_sine"));
        CHECK(sine < 8);
        plot->setSpan(0.5);
        action("Statistics")->setChecked(true);
        action("Measure with two markers")->trigger();
        CHECK(plot->paused() && plot->markers() && plot->laneNote(sine).contains("min -") && plot->laneNote(sine).contains("RMS 0."));
        std::printf("      %s\n      %s\n", qPrintable(plot->laneNote(sine)), qPrintable(plot->markerNote()));
        // The first one, dragged to the left.
        const auto before = *plot->markers();
        const auto x = [&](double t) { // the inverse of what the plot does, found by trying
            const double left = QFontMetricsF(plot->font()).horizontalAdvance("-4294967295") + 12;
            return left + (t - plot->viewEnd() + plot->span()) / plot->span() * (plot->width() - 14 - left);
        };
        const QPoint at(qRound(x(before.first)), plot->height() / 2);
        QTest::mousePress(plot, Qt::LeftButton, {}, at);
        QTest::mouseMove(plot, at - QPoint(60, 0));
        QTest::mouseRelease(plot, Qt::LeftButton, {}, at - QPoint(60, 0));
        CHECK(plot->markers()->first < before.first - 0.01 && plot->markers()->second == before.second);
        QTest::mouseMove(plot, at + QPoint(30, 0));
        CHECK(w.grab().save(shots + "/markers.png"));
        action("Measure with two markers")->trigger();
        CHECK(!plot->markers());

        std::puts("-- trigger");
        Trigger::Setup setup;
        setup.variable = w.history().variables()[sine];
        setup.level = 0.25;
        plot->setSpan(0.2);
        w.setTrigger(setup);
        CHECK(!plot->paused());
        WAIT(plot->paused());
        const double middle = plot->viewEnd() - plot->span() / 2;
        const auto near = [&](double t) { return valueAt(w.history(), size_t(names().indexOf("g_sine")), t); };
        std::printf("      %.3f before, %.3f at it, %.3f after\n", near(middle - 0.002), near(middle), near(middle + 0.002));
        CHECK(near(middle - 0.002) < 0.25 && near(middle) >= 0.25 && near(middle) < 0.35 && near(middle + 0.002) > 0.25);
        CHECK(w.grab().save(shots + "/trigger.png"));
        const double first = plot->viewEnd();
        QTest::qWait(1500);
        CHECK(plot->viewEnd() == first); // only once
        plot->setPaused(false);
        WAIT(plot->paused() && plot->viewEnd() > first);
        setup.edge = Trigger::Edge::Falling;
        setup.repeat = true;
        w.setTrigger(setup);
        WAIT(plot->paused());
        const double one = plot->viewEnd();
        CHECK(near(one - 0.1 - 0.002) > 0.25);
        WAIT(plot->viewEnd() > one);
        plot->showTime(plot->viewEnd() - 0.2); // looking around holds it
        const double held = plot->viewEnd();
        QTest::qWait(1500);
        CHECK(plot->viewEnd() == held);
        w.setTrigger({});
        action("Statistics")->setChecked(false);
        plot->setPaused(false);
    }

    std::puts("-- saved, and kept for the same program");
    QString error;
    CHECK(w.exportCsv(shots + "/expressions.csv", w.history().time(w.history().end() - 100), 1e12, &error));
    QFile csv(shots + "/expressions.csv");
    CHECK(csv.open(QIODevice::ReadOnly) && csv.readLine().contains(",g_counter + g_motor.negative,"));
    const auto before = names();
    click("g_counter + 3");
    CHECK(names().size() == 7);
    const auto less = names();
    const int listed = list.topLevelItemCount();
    CHECK(w.openElf(argv[1]) && names() == less && list.topLevelItemCount() == listed && item("g_counter + 3")->checkState(0) == Qt::Unchecked);
    QTest::qWait(50);
    CHECK(names() == less);
    CHECK(before.size() == 8);
    w.stop();
    CHECK(!w.setPlotted("g_counter / nothing", true, &error) && error.contains("nothing"));
    CHECK(!w.setPlotted("g_motor", true) && !w.setPlotted("g_motor * 2", true));
    CHECK(w.setPlotted("g_motor.wide * 2", true) && w.setPlotted("g_motor.wide * 2", false));
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
