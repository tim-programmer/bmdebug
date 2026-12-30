// Shows and edits values in the real window, against the board running the PoC program:
// value_test POC_ELF SCREENSHOT_DIR
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/spectrum.h"
#include "app/variable_model.h"
#include "app/variable_panel.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTest>
#include <QTreeView>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 3000))

using Column = VariableModel::Column;

static QModelIndex findIn(const QAbstractItemModel *m, const QString &path, const QModelIndex &parent = {})
{
    for (int row = 0; row < m->rowCount(parent); row++) {
        const auto i = m->index(row, 0, parent);
        const QString p = i.data(VariableModel::PathRole).toString();
        if (p == path)
            return i;
        if (path.startsWith(p) && path.size() > p.size() && (path[p.size()] == '.' || path[p.size()] == '[' || path[p.size()] == '-'))
            if (const auto inner = findIn(m, path, i); inner.isValid())
                return inner;
    }
    return {};
}

static QModelIndex cell(VariablePanel *panel, const QString &path)
{
    return findIn(panel->tree()->model(), path).siblingAtColumn(Column::Value);
}

static QString value(VariablePanel *panel, const QString &path) { return cell(panel, path).data().toString(); }

// Types into the cell the way a user would.
static void type(VariablePanel *panel, const QString &path, const QString &text)
{
    auto *tree = panel->tree();
    const auto index = cell(panel, path);
    tree->scrollTo(index);
    tree->setCurrentIndex(index);
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, {}, tree->visualRect(index).center());
    QTest::mouseDClick(tree->viewport(), Qt::LeftButton, {}, tree->visualRect(index).center());
    QWidget *editor = nullptr;
    for (auto *e : tree->viewport()->findChildren<QWidget *>(Qt::FindDirectChildrenOnly))
        if (qobject_cast<QLineEdit *>(e) || qobject_cast<QComboBox *>(e))
            editor = e;
    if (!editor) {
        std::printf("FAIL  no editor for %s\n", qPrintable(path));
        failures++;
        return;
    }
    QTest::qWait(450); // values are read again meanwhile, which must not disturb it
    auto *line = qobject_cast<QLineEdit *>(editor);
    if (auto *box = qobject_cast<QComboBox *>(editor))
        line = box->lineEdit();
    line->selectAll();
    QTest::keyClicks(line, text);
    QTest::qWait(250);
    CHECK(line->text() == text);
    QTest::keyClick(editor, Qt::Key_Return);
}

int main(int argc, char **argv)
{
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("value-test");
    if (argc < 3)
        return std::puts("usage: value_test POC_ELF SCREENSHOT_DIR"), 2;
    const QString shots = argv[2];
    QSettings().clear();
    using State = probe::LiveSampler::State;
    auto window = std::make_unique<MainWindow>();
    MainWindow *w = window.get();
    w->resize(1300, 900);
    w->show();
    CHECK(w->openElf(argv[1]));
    auto *all = w->variables(), *watch = w->watch();
    const auto open = [&](VariablePanel *panel, const QString &path) { panel->tree()->expand(findIn(panel->tree()->model(), path)); };

    // Values without plotting anything.
    CHECK(value(all, "g_tick_hz").isEmpty());
    w->start();
    WAIT(w->status().state == State::Running);
    WAIT(value(all, "g_tick_hz") == "10000");
    const auto count = [&] { return value(all, "g_counter").toLongLong(); };
    const qint64 n0 = count();
    QTest::qWait(1000);
    std::printf("      g_counter went up by %lld in 1 s\n", static_cast<long long>(count() - n0));
    CHECK(std::abs(double(count() - n0) - 10000) < 4500); // refreshed every 0.2 s

    open(all, "g_values");
    open(all, "g_values.bits");
    open(all, "g_values.half");
    all->tree()->scrollTo(findIn(all->tree()->model(), "g_values.bits.c"));
    all->tree()->scrollTo(findIn(all->tree()->model(), "g_values"), QAbstractItemView::PositionAtTop);
    WAIT(value(all, "g_values.mode") == "MODE_FAST (5)");
    WAIT(value(all, "g_values.text").endsWith("\"pointed \\\"at\\\"\""));
    CHECK(value(all, "g_values.on") == "true" && value(all, "g_values.letter") == "65 'A'");
    CHECK(value(all, "g_values.name") == "\"board\"" && value(all, "g_values.precise") == "0.1");
    CHECK(value(all, "g_values.big") == "-5000000000" && value(all, "g_values.half[1]") == "2");
    CHECK(value(all, "g_values.bits.a") == "3" && value(all, "g_values.bits.b") == "-4" && value(all, "g_values.bits.c") == "5");

    // Through pointers: a ring of three, the first and last of which lead to g_motor.
    open(all, "g_first");
    open(all, "g_first->motor");
    all->tree()->scrollTo(findIn(all->tree()->model(), "g_first"), QAbstractItemView::PositionAtTop);
    WAIT(value(all, "g_first->id") == "10");
    WAIT(std::abs(value(all, "g_first->motor->ticks").toDouble() - double(count())) < 20'000 && value(all, "g_first->motor->ticks").toLongLong() > 0);
    CHECK(value(all, "g_first->motor->gains").isEmpty());
    for (const char *path : {"g_first->next", "g_first->next->next", "g_first->next->next->next", "g_first->number"})
        open(all, path);
    all->tree()->scrollTo(findIn(all->tree()->model(), "g_first->next"), QAbstractItemView::PositionAtTop);
    WAIT(value(all, "g_first->next->id") == "20" && value(all, "g_first->next->next->id") == "30" && value(all, "g_first->next->next->next->id") == "10");
    all->tree()->scrollTo(findIn(all->tree()->model(), "g_first->number[0]"));
    WAIT(value(all, "g_first->number[0]") == "1234");
    const auto idOf = [&](const char *path) { return cell(all, path).siblingAtColumn(Column::Name); };
    CHECK(!(idOf("g_first->id").flags() & Qt::ItemIsUserCheckable) && !w->setPlotted("g_first->id", true));
    w->setWatched("g_first->next->id", true);
    WAIT(value(watch, "g_first->next->id") == "20");
    type(watch, "g_first->next->id", "21");
    WAIT(value(watch, "g_first->next->id") == "21");
    type(watch, "g_first->next->id", "20");
    w->grab().save(shots + "/pointers.png");
    { // The pointer moves on, and everything with it. Then nowhere, and back.
        const auto p = probe::readProgram(argv[1]);
        const uint32_t first = p.node("g_first")->address;
        uint32_t start = 0, second = 0;
        w->sampler().call([&](probe::Memory &m, probe::RunControl &) { start = m.read32(first); second = m.read32(start); m.write32(first, second); });
        WAIT(value(watch, "g_first->next->id") == "30");
        w->sampler().call([&](probe::Memory &m, probe::RunControl &) { m.write32(first, 0); });
        WAIT(value(watch, "g_first->next->id") == "–");
        all->tree()->scrollTo(findIn(all->tree()->model(), "g_first->motor->ticks"));
        WAIT(value(all, "g_first->motor->ticks") == "–");
        w->sampler().call([&](probe::Memory &m, probe::RunControl &) { m.write32(first, start); });
        WAIT(value(watch, "g_first->next->id") == "20");
    }
    w->setWatched("g_first->next->id", false);
    all->tree()->collapse(findIn(all->tree()->model(), "g_first"));
    all->tree()->scrollToTop();
    all->tree()->scrollTo(findIn(all->tree()->model(), "g_counter"));
    qobject_cast<QDockWidget *>(watch->parentWidget())->hide(); // as it was
    WAIT(count() > 0 && value(all, "g_values.mode") == "MODE_FAST (5)");

    // Now with plots, at full speed, and with the FFT's idea of a gap.
    struct Run { double rate, gap, amplitude; size_t points; };
    const auto sample = [&](int ms) {
        const uint64_t from = w->history().end();
        QTest::qWait(ms);
        const History &h = w->history();
        const uint64_t a = std::max(h.begin(), from), b = h.end();
        double gap = 0;
        for (uint64_t i = a + 1; i < b; i++)
            gap = std::max(gap, h.time(i) - h.time(i - 1));
        const double step = (h.time(b - 1) - h.time(a)) / double(b - 1 - a);
        const auto s = computeSpectrum(h, 0, b, 16384);
        return Run{1 / step, gap / step, s ? s->peakAmplitude : 0, s ? s->amplitude.size() * 2 : 0};
    };
    CHECK(w->setPlotted("g_sine", true) && w->setPlotted("g_counter", true));
    QTest::qWait(500);
    const Run busy = sample(4000);
    const qint64 n1 = count();
    QTest::qWait(1000);
    CHECK(std::abs(double(count() - n1) - 10000) < 4500);
    w->grab().save(shots + "/values.png");
    auto *dock = w->findChild<QDockWidget *>("variables");
    dock->hide();
    QTest::qWait(500);
    const Run quiet = sample(4000);
    dock->show();
    for (const auto &[name, r] : {std::pair("values shown", busy), {"values hidden", quiet}})
        std::printf("      %s: %.0f samples/s, longest gap %.1f samples, %zu-point FFT, amplitude %.4f\n", name, r.rate, r.gap,
                    r.points, r.amplitude);
    CHECK(busy.gap < 4.5 && busy.points == 16384 && std::abs(busy.amplitude - 1) < 0.01);
    CHECK(busy.rate > 0.93 * quiet.rate);

    // Editing, while plotting.
    QTest::qWait(300);
    type(all, "g_values.half[1]", "0xBEEF");
    WAIT(value(all, "g_values.half[1]") == "48879");
    CHECK(value(all, "g_values.half[0]") == "1");
    type(all, "g_values.mode", "MODE_SLOW");
    WAIT(value(all, "g_values.mode") == "MODE_SLOW (1)");
    type(all, "g_values.mode", "-1");
    WAIT(value(all, "g_values.mode") == "MODE_NEGATIVE (-1)");
    type(all, "g_values.on", "false");
    WAIT(value(all, "g_values.on") == "false");
    CHECK(value(all, "g_values.letter") == "65 'A'");
    type(all, "g_values.precise", "-2.5e-7");
    WAIT(value(all, "g_values.precise") == "-2.5e-07");
    type(all, "g_values.big", "1234567890123456789");
    WAIT(value(all, "g_values.big") == "1234567890123456789");
    type(all, "g_values.bits.b", "31");
    WAIT(value(all, "g_values.bits.b") == "31");
    CHECK(value(all, "g_values.bits.a") == "3" && value(all, "g_values.bits.c") == "5");
    type(all, "g_values.bits.b", "32"); // does not fit
    WAIT(w->statusBar()->currentMessage().contains("does not fit"));
    QTest::qWait(400);
    CHECK(value(all, "g_values.bits.b") == "31");
    CHECK(w->setPlotted("g_values.half[0]", true));
    type(all, "g_values.half[0]", "777");
    WAIT(w->history().variables().size() == 3 && w->history().value(2, w->history().end() - 1) == 777);
    w->setPlotted("g_values.half[0]", false);

    // The watch list.
    auto *watchDock = w->findChild<QDockWidget *>("watch");
    CHECK(watchDock->isHidden());
    CHECK(w->setWatched("g_motor.gains", true) && w->setWatched("g_values.half[1]", true) && !w->setWatched("g_motor.nothing", true));
    CHECK(!watchDock->isHidden());
    open(watch, "g_motor.gains");
    WAIT(value(watch, "g_motor.gains.kp") == "1.5" && value(watch, "g_values.half[1]") == "48879");
    CHECK(watch->tree()->model()->index(1, 0).data().toString() == "g_values.half[1]");
    emit watch->hexadecimalRequested("g_values", true);
    WAIT(value(watch, "g_values.half[1]") == "0xbeef" && value(all, "g_values.half[1]") == "0xbeef");
    emit watch->hexadecimalRequested("g_values.half[1]", false);
    WAIT(value(watch, "g_values.half[1]") == "48879");
    // Another entry leaves this one open.
    CHECK(w->setWatched("g_sine", true));
    CHECK(watch->tree()->isExpanded(watch->tree()->model()->index(0, 0)));
    CHECK(findIn(watch->tree()->model(), "g_sine").data(Qt::CheckStateRole) == Qt::Checked); // it is plotted
    watch->tree()->setCurrentIndex(watch->tree()->model()->index(2, 0));
    watch->tree()->setFocus();
    QTest::keyClick(watch->tree(), Qt::Key_Delete);
    CHECK(watch->model()->rowCount() == 2);

    // Streams have their own way of sampling.
    CHECK(w->setStream("audio_in"));
    QTest::qWait(800);
    const qint64 n2 = count();
    int changes = 0;
    QElapsedTimer clock;
    clock.start();
    for (qint64 last = n2; clock.elapsed() < 1000; QTest::qWait(5))
        changes += std::exchange(last, count()) != last;
    QElapsedTimer paint;
    paint.start();
    w->plot()->repaint();
    std::printf("      %d refreshes in 1 s, painting takes %.0f ms\n", changes, double(paint.nsecsElapsed()) / 1e6);
    CHECK(changes >= 3);
    w->grab().save(shots + "/stream-1s.png");
    std::printf("      next to a stream, g_counter went up by %lld in 1 s\n", static_cast<long long>(count() - n2));
    CHECK(std::abs(double(count() - n2) - 10000) < 4500);
    CHECK(w->status().streamLost == 0 && w->status().stream == probe::LiveSampler::Status::Stream::Running);
    w->setStream({});

    // Halted, values hold still and can still be changed.
    w->toggleHalt();
    WAIT(w->status().core == probe::RunControl::State::Halted);
    QTest::qWait(500);
    const qint64 held = count();
    type(all, "g_values.half[1]", "2");
    WAIT(value(all, "g_values.half[1]") == "2");
    CHECK(count() == held);
    w->toggleHalt();
    WAIT(count() > held);
    type(all, "g_values.on", "true");
    WAIT(value(all, "g_values.on") == "true");
    w->grab().save(shots + "/watch.png");

    // Afterwards the last values stay, but cannot be edited.
    w->stop();
    QTest::qWait(50);
    CHECK(count() > held && !(cell(all, "g_counter").flags() & Qt::ItemIsEditable));
    CHECK(w->status().error.empty());

    // The watch list comes back with the ELF.
    window = std::make_unique<MainWindow>();
    w = window.get();
    w->show();
    CHECK(w->openElf(argv[1]));
    CHECK(w->watch()->model()->rowCount() == 2 && !w->findChild<QDockWidget *>("watch")->isHidden());
    window.reset();
    QSettings().clear();
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
