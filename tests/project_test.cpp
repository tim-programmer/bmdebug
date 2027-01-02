// Projects, SVD files and the menus in the window. Needs no hardware: project_test FOLDER
#include "app/terminal_panel.h"
#include "app/debugger.h"
#include "app/log_panel.h"
#include "app/code_lists.h"
#include "app/main_area.h"
#include "app/expression_list.h"
#include "app/main_window.h"
#include "app/path_map.h"
#include "app/plot_widget.h"
#include "app/probe_box.h"
#include "app/profile_panel.h"
#include "app/register_panel.h"
#include "app/source_view.h"
#include "app/spectrum_widget.h"
#include "app/xy_widget.h"
#include "app/variable_model.h"
#include "app/variable_panel.h"

#include <QAction>
#include <QCheckBox>
#include <QLabel>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QSettings>
#include <QStandardPaths>
#include <QLineEdit>
#include <QTabBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTextLayout>
#include <QTextBlock>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeView>
#include <cmath>
#include <numbers>
#include <set>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
using Kind = probe::Endpoint::Kind;

static void write(const QString &path, const QByteArray &text)
{
    QFile f(path);
    if (f.open(QIODevice::WriteOnly))
        f.write(text);
}
static QByteArray read(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}
// Opens a project that cannot be, and returns what the message box says.
static QString refused(MainWindow &w, const QString &path)
{
    QString text;
    QTimer::singleShot(100, [&] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            text = box->text();
            box->accept();
        }
    });
    return w.openProject(path) ? "opened" : text;
}

static const QByteArray kSvd = R"(<device><name>TEST</name><peripherals><peripheral><name>PORT%1</name><baseAddress>0x40000000</baseAddress>
<registers><register><name>MODE</name><addressOffset>4</addressOffset><size>32</size><fields><field><name>SPEED</name><bitOffset>2</bitOffset><bitWidth>3</bitWidth></field></fields>
</register></registers></peripheral></peripherals></device>)";

static void xyPlot()
{
    const probe::Variable a{"a", 0x20000000}, b{"b", 0x20000004}, c{"c", 0x20000008}, s{"s:0", 0}, t{"s:1", 1};
    History h, stream;
    h.setVariables({a, b, c});
    stream.setVariables({s, t});
    XyWidget w({&h, &stream});
    w.setColors({0, 1, 2, 3, 4});
    w.resize(300, 300);
    w.show();
    CHECK(w.select("a", "b") && w.x() == "a" && w.y() == "b" && !w.bounds());
    CHECK(!w.select("a", "s:0") && !w.select("a", "a") && !w.select("d", "a")); // the first: other times
    CHECK(w.select("s:1", "s:0") && w.select("a", "b"));

    // Around a circle, 8 samples each time, with a gap in the middle.
    std::vector<double> rows;
    const auto add = [&](int from, int to) {
        for (int i = from; i < to; i++)
            rows.insert(rows.end(), {i * 1e-3, 3 * std::cos(i * std::numbers::pi / 4), 3 * std::sin(i * std::numbers::pi / 4), double(i)});
    };
    add(0, 500);
    rows.insert(rows.end(), {0.5, std::nan(""), std::nan(""), std::nan("")});
    add(501, 1000);
    h.append({a, b, c}, rows);
    w.refresh(0, 1, true);
    CHECK(w.samples() == 999u);
    CHECK(w.points().size() == 1000u);
    CHECK(std::isnan(w.points()[500].x()) && w.points()[2].y() == 3);
    CHECK(std::abs(w.bounds()->width() - 6) < 1e-9 && std::abs(w.bounds()->top() + 3) < 1e-9);
    w.refresh(0.1, 0.2, true);
    CHECK(w.samples() == 101u);
    for (const bool on : {false, true}) {
        w.setLines(on);
        w.setSameScale(on);
        CHECK(!w.grab().isNull());
    }
    // So many that not all are drawn: still all 8 places, and the gap.
    rows.clear();
    add(1000, 200'000);
    h.append({a, b, c}, rows);
    w.refresh(0, 200, true);
    CHECK(w.samples() == 199'999u);
    CHECK(w.points().size() > 15'000 && w.points().size() < 25'000);
    std::set<std::pair<int, int>> places;
    size_t gaps = 0;
    for (const auto &p : w.points())
        if (std::isnan(p.x()))
            gaps++;
        else
            places.insert({int(std::lround(p.x() * 10)), int(std::lround(p.y() * 10))});
    CHECK(places.size() == 8u);
    CHECK(gaps == 1u);
    h.setVariables({a, c}); // b is gone
    w.setColors({0, 2, 3, 4});
    CHECK(w.x() == "a" && w.y() == "c" && !w.grab().isNull());
    h.setVariables({a});
    w.setColors({0, 3, 4});
    CHECK(w.y().isEmpty() && !w.bounds() && !w.grab().isNull());
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("project-test");
    QSettings().clear();
    xyPlot();
    QTemporaryDir tmp;
    const QString a = tmp.path() + "/first", b = tmp.path() + "/moved here";
    QDir().mkpath(a + "/build");
    QDir().mkpath(b);
    const QString elf = a + "/build/app.elf", project = a + "/my.bmdebug";
    QFile::copy(TEST_DATA "/kernel.elf", elf);
    QFile::copy(TEST_DATA "/rust.elf", a + "/build/boot.elf");
    write(a + "/chip.svd", QByteArray(kSvd).replace("%1", "A"));
    QByteArray saved;
    const auto registers = [](MainWindow &w) {
        const auto *map = w.registers()->model()->map();
        return map && !map->peripherals.empty() ? map->peripherals[0].name : QString();
    };
    const auto shortcuts = [](MainWindow &w) {
        QMap<QString, QSet<QString>> all;
        QStringList twice;
        for (const auto *x : w.findChildren<QAction *>())
            for (const auto &k : x->shortcuts())
                all[k.toString()] << QString::number(quintptr(x));
        for (auto it = all.begin(); it != all.end(); ++it)
            if (it->size() > 1)
                twice << it.key();
        return twice.join(' ');
    };

    std::puts("== from an empty window to a plotted member, without the mouse");
    {
        MainWindow w;
        w.show();
        w.activateWindow();
        QTest::qWait(100);
        const auto *heading = w.plot()->findChild<QLabel *>("plotTitle");
        const auto *span = w.findChild<QComboBox *>("timeSpan");
        CHECK(heading && heading->isVisible() && heading->text().contains("Open"));
        CHECK(span && span->isVisible());
        CHECK(!w.variables()->filter()->isEnabled() && !w.expression()->isEnabled());
        const QString file = TEST_DATA "/pointers/pointers.elf";
        QMimeData data;
#if QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
        const QPointF pos = w.plot()->mapTo(&w, w.plot()->rect().center());
#else
        const QPoint pos = w.plot()->mapTo(&w, w.plot()->rect().center());
#endif
        const auto drag = [&](const QList<QUrl> &urls) {
            data.setUrls(urls);
            QDragEnterEvent enter(pos, Qt::CopyAction, &data, Qt::LeftButton, {});
            QApplication::sendEvent(&w, &enter);
            return enter.isAccepted();
        };
        CHECK(!drag({QUrl::fromLocalFile(a + "/chip.svd")}));
        CHECK(!drag({QUrl::fromLocalFile(file), QUrl::fromLocalFile(elf)}));
        CHECK(drag({QUrl::fromLocalFile(file)}));
        QDropEvent drop(pos, Qt::CopyAction, &data, Qt::LeftButton, {});
        QApplication::sendEvent(&w, &drop);
        CHECK(drop.isAccepted() && w.shownProgram() == file && w.status().state == probe::LiveSampler::State::Stopped);
        CHECK(heading && heading->text().contains("Choose variables"));
        CHECK(w.variables()->filter()->isEnabled() && w.expression()->isEnabled());

        auto *dock = w.findChild<QDockWidget *>("variables");
        auto *search = w.variables()->filter();
        auto *tree = w.variables()->tree();
        dock->hide();
        QTest::keyClick(&w, Qt::Key_K, Qt::ControlModifier);
        CHECK(QTest::qWaitFor([&] { return !dock->visibleRegion().isEmpty() && search->hasFocus(); }, 2000));
        search->setText("missing");
        QTest::keyClick(search, Qt::Key_Return);
        CHECK(w.history().variables().empty());
        QTest::keyClick(search, Qt::Key_Escape);
        CHECK(search->text().isEmpty());
        search->setText("ring[0].AT.x");
        tree->collapseAll(); // the filter still finds the member inside it
        QTest::keyClick(search, Qt::Key_Return);
        CHECK(w.history().variables().size() == 1 && w.history().variables().front().name == "g_ring[0].at.x");
        CHECK(heading && heading->text().contains("Ready") && search->hasSelectedText());
        QTest::keyClick(search, Qt::Key_Return); // never uncheck by accident
        CHECK(w.history().variables().size() == 1);
        QTest::keyClick(search, Qt::Key_Down);
        CHECK(tree->hasFocus() && tree->currentIndex().data(VariableModel::PathRole).toString() == "g_ring[0].at.x");
        CHECK(tree->currentIndex().data(Qt::ToolTipRole).toString().contains("0x2000"));
        QTest::keyClick(tree, Qt::Key_Space);
        CHECK(w.history().variables().empty());
        QTest::keyClick(tree, Qt::Key_Escape);
        CHECK(search->text().isEmpty() && search->hasFocus());
    }
    QSettings().clear();
    std::puts("== set up a window, and save that");
    {
        MainWindow w;
        w.show();
        QString error;
        CHECK(!w.saveProject(project, &error) && error.contains("ELF") && !QFile::exists(project));
        CHECK(w.openElf(elf) && w.addProgram(a + "/build/boot.elf"));
        CHECK(w.setPlotted("xTickCount", true) && w.setPlotted("xTickCount * 2 + 1", true));
        CHECK(w.setPlotted("xTickCount + 5", true) && w.setPlotted("xTickCount + 5", false)); // stays in the list
        CHECK(w.setWatched("queue", true) && w.setWatched("tcb[0].uxPriority", true));
        w.setEndpoint(Kind::JLink);
        w.findChild<ProbeBox *>("probe")->choose("12345678", "J-Link – 12345678");
        w.plot()->setSpan(0.5);
        w.setPlotRate(100);
        w.terminal()->setBaud(460800);
        w.terminal()->chooseSerial("0001:0002/gone/3", "/dev/gone");
        w.spectrum()->setPoints(4096);
        CHECK(w.xy()->select("xTickCount * 2 + 1", "xTickCount"));
        w.xy()->setLines(true);
        w.setStopAtMain(true);
        PathMap::save({{"/src", a + "/sources", elf}, {"/other", "/elsewhere", "another.elf"}});
        QSettings().setValue("breakpoints", QVariantMap{{elf, QVariantList{QVariant(QVariantList{"kernel.c", 60, "x > 1", true, 0, "", "x is {x}"})}}});
        w.setSvdFile(a + "/chip.svd");
        CHECK(QTest::qWaitFor([&] { return registers(w) == "PORTA"; }, 5000));
        w.findChild<QDockWidget *>("log")->show();
        CHECK(w.setTraced("xTickCount", true));
        CHECK(w.saveProject(project, &error) && w.projectPath() == project);
        CHECK(w.windowTitle() == "my – app.elf – bmdebug");
        saved = read(project);
        std::printf("%s\n", saved.replace("\n", "\n      ").left(2600).constData());
        CHECK(!saved.contains("\"program\": \"/") && saved.contains("\"program\": \"build/app.elf\"") && saved.contains("\"svd\": \"chip.svd\""));
        CHECK(!saved.contains("another.elf") && !saved.contains("/elsewhere"));
        CHECK(!w.saveProject(tmp.path() + "/nowhere/a.bmdebug", &error) && error.contains("nowhere"));
        CHECK(w.projectPath() == project);
        std::printf("      twice: %s\n", qPrintable(shortcuts(w)));
        CHECK(shortcuts(w).isEmpty());
        QStringList menus;
        for (auto *m : w.menuBar()->actions())
            menus << m->text();
        CHECK(menus.join(' ') == "&File &Target &Debug &View &Help");
        if (argc > 2)
            w.grab().save(QString(argv[2]) + "/project.png");
    }

    std::puts("== lists of functions and files");
    {
        // Built in another place: /home/dev/fw, which is now here. It works without GDB too.
        const QByteArray programs = qgetenv("PATH");
        qputenv("PATH", "/nowhere");
        CHECK(GdbSession::findGdb().isEmpty());
        QSettings().clear();
        const QString data = QStringLiteral(TEST_DATA "/paths");
        PathMap::save({{QStringLiteral("/home/dev/fw"), data, {}}});
        MainWindow w;
        w.resize(1200, 720);
        w.show();
        CHECK(w.openElf(data + "/wsl.elf"));
        auto *functions = w.codeLists()->functions();
        auto *files = w.codeLists()->files();
        const auto rows = [](CodeList *l) { return l->view()->model()->rowCount(); };
        const auto text = [](CodeList *l, int row, int column) { return l->view()->model()->index(row, column).data().toString(); };
        const auto click = [](CodeList *l, int row) {
            QTest::mouseClick(l->view()->viewport(), Qt::LeftButton, {}, l->view()->visualRect(l->view()->model()->index(row, 0)).center());
        };
        const auto seen = [](QWidget *l) { return !l->visibleRegion().isEmpty(); };
        QTest::qWait(300);
        CHECK(seen(w.findChild<QDockWidget *>("variables")) && !seen(functions) && !seen(files) && rows(functions) == 0); // nothing is read before it is wanted
        for (const char *name : {"functions", "files"}) {
            auto *dock = w.findChild<QDockWidget *>(name);
            CHECK(dock && !dock->isHidden());
            dock->raise();
            CHECK(QTest::qWaitFor([&] { return seen(dock->widget()) && rows(functions) > 0 && rows(files) > 0; }, 10000));
        }
        for (int i = 0; i < rows(functions); i++)
            std::printf("      %s | %s\n", qPrintable(text(functions, i, 0)), qPrintable(text(functions, i, 1)));
        for (int i = 0; i < rows(files); i++)
            std::printf("      %s | %s\n", qPrintable(text(files, i, 0)), qPrintable(text(files, i, 1)));
        files->filter()->setText("absent-file-name");
        CHECK(rows(files) == 0 && files->findChild<QLabel *>()->isVisible());
        QTest::keyClick(files->filter(), Qt::Key_Escape);
        CHECK(rows(files) > 0 && !files->findChild<QLabel *>()->isVisible());
        files->filter()->setText("helper.c");
        CHECK(rows(files) == 1);
        click(files, 0);
        auto *source = w.debugger()->source();
        CHECK(w.area()->isSourceShown() && source->current() && source->current()->path() == data + "/other/helper.c");
        w.findChild<QDockWidget *>("functions")->raise();
        CHECK(QTest::qWaitFor([&] { return seen(functions); }, 2000));
        functions->filter()->setText("MAIN.C:");
        CHECK(rows(functions) > 0);
        functions->filter()->setText("main");
        int row = 0;
        while (row < rows(functions) && text(functions, row, 0) != "main")
            row++;
        CHECK(row < rows(functions));
        click(functions, row);
        CHECK(source->current() && source->current()->path() == data + "/src/main.c" && source->current()->textCursor().selectedText() == "main");
        auto *search = source->findChild<QLineEdit *>("findInSource");
        source->current()->setFocus();
        QTest::keyClick(source->current(), Qt::Key_F, Qt::ControlModifier);
        CHECK(QTest::qWaitFor([&] { return search && search->hasFocus(); }, 2000));
        CHECK(search->selectedText() == "main");
        QTest::keyClicks(search, "HELPER");
        CHECK(source->current()->textCursor().selectedText() == "helper" && source->current()->cursorLine() == 5);
        QTest::keyClick(search, Qt::Key_Return);
        CHECK(source->current()->cursorLine() == 2); // wrap at the end
        QTest::keyClick(search, Qt::Key_Return, Qt::ShiftModifier);
        CHECK(source->current()->cursorLine() == 5);
        QTest::keyClick(search, Qt::Key_Escape);
        CHECK(!search->isVisible() && source->current()->hasFocus());
#ifdef HAVE_SYNTAX_HIGHLIGHTING
        std::set<QRgb> colours;
        for (auto line = source->current()->document()->begin(); line.isValid(); line = line.next())
            for (const auto &f : line.layout()->formats())
                if (f.format.hasProperty(QTextFormat::ForegroundBrush))
                    colours.insert(f.format.foreground().color().rgb());
        std::printf("      %d colours in the source\n", int(colours.size()));
        CHECK(colours.size() > 2);
#endif
        source->back(); // as after a jump to a definition
        CHECK(source->current()->path() == data + "/other/helper.c");
        w.showSource(false);
        emit w.findChild<ProfilePanel *>()->placeRequested("/home/dev/fw/src/main.c", 3); // also where the paths are replaced
        CHECK(w.area()->isSourceShown() && source->current()->path() == data + "/src/main.c" && source->current()->cursorLine() == 3);
        source->back();
        QTest::keyClick(functions->filter(), Qt::Key_Return);
        CHECK(source->current()->path() == data + "/src/main.c");
        QTest::qWait(300);
        if (argc > 2)
            w.grab().save(QString(argv[2]) + "/lists.png");
        CHECK(w.openElf(elf)); // another program
        CHECK(QTest::qWaitFor([&] { return functions->filter()->clear(), rows(functions) > 0 && text(functions, 0, 0) != "main"; }, 10000) || rows(functions) == 0);
        w.showSource(false);
        QSettings().clear();
        qputenv("PATH", programs);
    }

#ifdef HAVE_SYNTAX_HIGHLIGHTING
    std::puts("== colours for Alloy and Jai");
    for (const QString name : {"sample.alloy", "sample.jai"}) {
        const QString path = QString(TEST_DATA) + "/syntax/" + name;
        QFile file(path);
        CHECK(file.open(QIODevice::ReadOnly));
        SourceEdit e(path);
        e.setPlainText(QString::fromUtf8(file.readAll()));
        QTest::qWait(50); // it is coloured a little later
        const auto colour = [&](const QString &text) { // and whether it is bold, of where this starts, after a '|' if there is one
            const int at = e.toPlainText().indexOf(QString(text).remove('|')) + std::max(0, int(text.indexOf('|')));
            const QTextBlock block = e.document()->findBlock(at);
            if (!e.toPlainText().contains(QString(text).remove('|')))
                qFatal("%s is not in %s", qPrintable(text), qPrintable(name));
            for (const auto &f : block.layout()->formats())
                if (at - block.position() >= f.start && at - block.position() < f.start + f.length)
                    return std::pair(f.format.foreground().color().rgb(), f.format.fontWeight() > 400);
            return std::pair(QRgb(0), false);
        };
        const auto normal = colour("| = 0"), comment = colour("/* outer"), type = colour(name == "sample.jai" ? "s32" : "u32"), string = colour("\"");
        CHECK(std::set({normal, comment, colour("0..10"), string, colour("print"), colour("return")}).size() == 6);
        CHECK(colour("return") == colour("for ") && colour("main ::") == colour("print") && type != normal);
        if (name == "sample.alloy") {
            CHECK(type == colour("Mode ::") && type == colour("Circle") && type == colour("|int {"));
            CHECK(colour("inner */| mut") != comment && colour("*/ |mut") == colour("enum")); // comments do not nest
            CHECK(colour("Shape |for") == colour("return") && colour("|from :=") != colour("return")); // a name there
            CHECK(colour("|\\t") != string && colour("|\\q") == string); // an escape, and none
        } else {
            CHECK(colour("inner */ |still") == comment && colour("Speed") == type); // here they do
            CHECK(colour("|if text") != colour("if x") && colour("|if text") != normal); // in a #string
            CHECK(colour("|END;") == colour("#string") && colour("|after") == colour("print") && colour("@note") != normal);
        }
    }
#endif

    std::puts("== every button of the tool bars has an icon, and they are equally high");
    {
        MainWindow w;
        w.resize(2400, 900); // so that all fit
        w.show();
        CHECK(w.openElf(elf));
        QTest::qWait(100);
        for (const auto *bar : w.findChildren<QToolBar *>()) {
            QSet<int> heights;
            int buttons = 0;
            for (const auto *button : bar->findChildren<QToolButton *>()) {
                if (!button->isVisible() || button->objectName() == "qt_toolbar_ext_button")
                    continue;
                buttons++;
                heights << button->height();
                const QImage icon = button->icon().pixmap(button->iconSize()).toImage();
                bool drawn = false;
                for (int y = 0; y < icon.height(); y++)
                    for (int x = 0; x < icon.width(); x++)
                        drawn |= icon.pixelColor(x, y).alpha() > 100;
                if (!drawn)
                    std::printf("FAIL  %s has no icon\n", qPrintable(button->text())), failures++;
            }
            std::printf("      %s: %d buttons\n", qPrintable(bar->windowTitle()), buttons);
            CHECK(buttons >= 7 && heights.size() == 1);
        }
        if (argc > 2)
            w.grab().copy(0, 0, 1500, 130).save(QString(argv[2]) + "/bars.png");
        auto *main = w.findChild<QToolBar *>("main");
        const auto compact = [main] {
            for (const auto *button : main->findChildren<QToolButton *>())
                if (button->defaultAction() && button->defaultAction()->shortcut() == QKeySequence(Qt::CTRL | Qt::Key_I))
                    return button->toolButtonStyle() == Qt::ToolButtonIconOnly;
            return false;
        };
        w.resize(720, 600);
        CHECK(QTest::qWaitFor(compact, 2000));
        w.resize(2400, 900);
        CHECK(QTest::qWaitFor([&] { return !compact(); }, 2000));
    }

    std::puts("== the source is in the middle");
    {
        QSettings().remove("mainArea");
        MainWindow w;
        w.show();
        CHECK(w.openElf(elf));
        auto *area = w.area();
        auto *plot = static_cast<QWidget *>(w.plot());
        auto *source = static_cast<QWidget *>(w.debugger()->source());
        QAction *action = nullptr;
        for (auto *x : w.findChildren<QAction *>())
            if (x->shortcut() == QKeySequence(Qt::Key_F4))
                action = x;
        CHECK(plot->isVisible() && !source->isVisible() && !area->tabs()->isVisible());
        action->trigger();
        CHECK(!plot->isVisible() && source->isVisible() && area->tabs()->isVisible() && action->isChecked());
        area->tabs()->setCurrentIndex(0);
        CHECK(plot->isVisible() && !source->isVisible());
        action->trigger(); // it is behind the plot, so it comes to the front
        CHECK(source->isVisible() && action->isChecked());
        area->sideButton()->click();
        CHECK(plot->isVisible() && source->isVisible() && plot->width() > 100 && source->width() > 100);
        if (argc > 2)
            w.grab().save(QString(argv[2]) + "/side.png");
        const QByteArray set = area->save();
        action->trigger();
        CHECK(plot->isVisible() && !source->isVisible() && !action->isChecked());
        area->restore(set);
        CHECK(plot->isVisible() && source->isVisible());
        area->restore("nonsense");
        CHECK(plot->isVisible() && !source->isVisible());
        w.showSource(true);
        CHECK(!plot->isVisible() && source->isVisible());
    }
    {
        MainWindow w; // the next time it is the same
        w.show();
        CHECK(w.area()->isSourceShown() && !w.area()->sideBySide());
        w.showSource(false);
    }

    std::puts("== open it with nothing remembered, in another folder");
    QSettings().clear();
    QDir().rename(a + "/build", b + "/build");
    for (const char *name : {"/my.bmdebug", "/chip.svd"})
        QFile::rename(a + name, b + name);
    const QString there = b + "/my.bmdebug", moved = b + "/build/app.elf";
    {
        MainWindow w;
        w.show();
        CHECK(w.openElf(TEST_DATA "/rust.elf")); // something else, which must not be mixed in
        CHECK(w.openProject(there));
        CHECK(w.tracedNames() == QStringList("xTickCount"));
        CHECK(w.programs() == QStringList({moved, b + "/build/boot.elf"}));
        CHECK(w.history().variables().size() == 2 && w.history().variables()[1].name == "xTickCount * 2 + 1");
        CHECK(w.watch()->model()->rowCount() == 2);
        auto *box = w.findChild<ProbeBox *>("probe");
        CHECK(box->isVisible() && box->id() == "12345678");
        CHECK(w.plotRate() == 100);
        CHECK(w.terminal()->baud() == 460800 && w.terminal()->serialId() == "0001:0002/gone/3" && w.terminal()->serialName() == "/dev/gone");
        CHECK(w.plot()->span() == 0.5 && w.spectrum()->points() == 4096);
        CHECK(w.xy()->x() == "xTickCount * 2 + 1" && w.xy()->y() == "xTickCount" && w.xy()->lines() && !w.xy()->sameScale());
        CHECK(QTest::qWaitFor([&] { return registers(w) == "PORTA"; }, 5000));
        const auto rules = PathMap::load();
        CHECK(rules.size() == 1 && rules[0].from == "/src" && rules[0].to == b + "/sources" && rules[0].elf == moved);
        CHECK(QSettings().value("breakpoints").toMap().value(moved).toList().size() == 1);
        CHECK(QSettings().value("breakpoints").toMap().value(moved).toList()[0].toList().value(6) == "x is {x}");
        CHECK(!w.findChild<QDockWidget *>("log")->isHidden() && w.windowTitle() == "my – app.elf – bmdebug");
        CHECK(QSettings().value("recentProjects").toStringList() == QStringList(there));

        std::puts("== again over changes, and saved again it is the same");
        w.setPlotted("xTickCount", false);
        w.setWatched("queue", false);
        w.setEndpoint(Kind::GdbServer, "host:1");
        w.setSvdFile({});
        CHECK(w.openProject(there));
        CHECK(w.history().variables().size() == 2 && w.watch()->model()->rowCount() == 2 && box->isVisible());
        CHECK(QTest::qWaitFor([&] { return registers(w) == "PORTA"; }, 5000));
        auto own = QJsonDocument::fromJson(read(there)).object(); // with a chip that the program has its own pack for
        own["chip"] = QJsonObject{{"name", "RP2350"}, {"vendor", "Raspberry Pi"}, {"pack", ":/bmdebug/packs/rp2350"}};
        write(there, QJsonDocument(own).toJson());
        CHECK(w.openProject(there));
        const auto before = QJsonDocument::fromJson(read(there)).object();
        CHECK(w.saveProject(there));
        auto after = QJsonDocument::fromJson(read(there)).object();
        for (const QString &k : before.keys())
            if (k != "window" && before[k] != after[k])
                std::printf("FAIL  %s changed\n", qPrintable(k)), failures++;
        write(b + "/chip.svd", QByteArray(kSvd).replace("%1", "B"));
        w.setSvdFile(b + "/chip.svd"); // the same file, but changed
        CHECK(QTest::qWaitFor([&] { return registers(w) == "PORTB"; }, 5000));
        write(b + "/chip.svd", QByteArray(kSvd).replace("%1", "C"));
        w.setSvdFile(b + "/chip.svd");
        write(b + "/chip.svd", QByteArray(kSvd).replace("%1", "D"));
        w.setSvdFile(b + "/chip.svd"); // while the one before may still be loading
        CHECK(QTest::qWaitFor([&] { return registers(w) == "PORTD"; }, 5000));
        write(b + "/chip.svd", QByteArray(kSvd).replace("%1", "B"));
        w.setSvdFile(b + "/chip.svd");
        CHECK(QTest::qWaitFor([&] { return registers(w) == "PORTB"; }, 5000));

        std::puts("== what cannot be opened changes nothing");
        write(b + "/bad.bmdebug", "{ nonsense");
        CHECK(refused(w, b + "/bad.bmdebug").contains("bad.bmdebug"));
        write(b + "/bad.bmdebug", "[1]");
        CHECK(refused(w, b + "/bad.bmdebug").contains("not a project"));
        write(b + "/bad.bmdebug", R"({"format": 99, "program": "build/app.elf"})");
        CHECK(refused(w, b + "/bad.bmdebug").contains("newer"));
        write(b + "/bad.bmdebug", R"({"format": 1, "program": "bad.bmdebug"})");
        CHECK(refused(w, b + "/bad.bmdebug").contains("bad.bmdebug"));
        CHECK(w.projectPath() == there && w.history().variables().size() == 2);
        CHECK(w.expressions()->topLevelItemCount() == 2 && w.expressions()->topLevelItem(1)->text(0) == "xTickCount + 5" &&
              w.expressions()->topLevelItem(0)->checkState(0) == Qt::Checked && w.expressions()->topLevelItem(1)->checkState(0) == Qt::Unchecked);
        CHECK(w.findChild<QPlainTextEdit *>("logText")->toPlainText().contains("Cannot open the project"));

        std::puts("== a new project by the dialog");
        const QString fresh = b + "/fresh.bmdebug", boot = b + "/build/boot.elf", app2 = b + "/build/app.elf";
        CHECK(w.setPlotted("xTickCount", true) && w.setWatched("queue", true));
        // Fills the dialog that askNewProject() shows, and any question that it asks.
        const auto ask = [&](const std::function<void(NewProjectDialog &)> &fill, QMessageBox::StandardButton answer) {
            bool seen = false;
            QTimer::singleShot(0, &w, [&] {
                auto *d = qobject_cast<NewProjectDialog *>(QApplication::activeModalWidget());
                if (!d)
                    return;
                seen = true;
                fill(*d);
                QTimer::singleShot(50, d, [d, answer] {
                    if (auto *question = d->findChild<QMessageBox *>())
                        question->button(answer)->click();
                });
                d->accept();
                if (d->isVisible())
                    d->reject();
            });
            w.askNewProject();
            CHECK(seen);
        };
        QString note;
        const auto noteOf = [&](NewProjectDialog &d) { return d.findChild<QLabel *>("newNote")->text(); };
        ask([&](NewProjectDialog &d) {
            CHECK(d.setup().elf.isEmpty()); // as a project is open
            d.accept();
            CHECK(d.isVisible() && noteOf(d).contains("ELF"));
            d.setElf(b + "/chip.svd");
            d.accept();
            CHECK(d.isVisible() && noteOf(d).contains("chip.svd"));
            d.setElf(app2);
            CHECK(d.setup().file == b + "/build/app.bmdebug" && noteOf(d).size() > 0 && d.findChild<QLabel *>("newNote")->isHidden());
            d.findChild<QComboBox *>("newKind")->setCurrentIndex(2);
            d.findChild<QLineEdit *>("newAddress")->clear();
            d.accept();
            CHECK(d.isVisible() && noteOf(d).contains("address"));
            d.findChild<QLineEdit *>("newFile")->setText(b + "/nowhere/x.bmdebug");
            d.findChild<QComboBox *>("newKind")->setCurrentIndex(0);
        }, QMessageBox::No);
        CHECK(w.projectPath() == there && w.history().variables().size() >= 1); // it was given up
        const auto fill = [&](NewProjectDialog &d) {
            d.setElf(app2);
            d.addOther(boot);
            d.addOther(boot);
            d.findChild<QComboBox *>("newKind")->setCurrentIndex(1);
            d.findChild<QComboBox *>("newClock")->setCurrentIndex(1);
            d.findChild<QComboBox *>("newCore")->setCurrentIndex(1);
            d.findChild<ProbeBox *>("probe")->choose("777", "J-Link – 777");
            d.findChild<QLineEdit *>("newSvd")->setText(b + "/chip.svd");
            d.findChild<QLineEdit *>("newFile")->setText(b + "/fresh");
            if (argc > 2)
                d.grab().save(QString(argv[2]) + "/new-project.png");
        };
        ask(fill, QMessageBox::No);
        const auto made = QJsonDocument::fromJson(read(fresh)).object();
        CHECK(w.projectPath() == fresh && w.programs() == QStringList({app2, boot}) && w.history().variables().empty());
        CHECK(made["program"] == "build/app.elf" && made["svd"] == "chip.svd" && made["connection"].toObject()["kind"] == "jlink" &&
              made["connection"].toObject()["probe"] == "777" && made["connection"].toObject()["swdHz"] == 2'000'000 &&
              made["connection"].toObject()["core"] == 1 && w.findChild<QComboBox *>("core")->currentIndex() == 1);
        CHECK(!made["watched"].toArray().at(0).toArray().isEmpty()); // was remembered
        CHECK(QTest::qWaitFor([&] { return registers(w) == "PORTB"; }, 5000));
        const auto untouched = read(fresh);
        ask([&](NewProjectDialog &d) { fill(d); d.findChild<QComboBox *>("newClock")->setCurrentIndex(0); }, QMessageBox::No);
        CHECK(read(fresh) == untouched); // it asks before it replaces one
        ask([&](NewProjectDialog &d) { fill(d); d.findChild<QCheckBox *>("newKeep")->setChecked(false); }, QMessageBox::Yes);
        const auto empty = QJsonDocument::fromJson(read(fresh)).object();
        CHECK(read(fresh) != untouched && empty["watched"].toArray().isEmpty() && empty["breakpoints"].toArray().isEmpty() && !empty["sourcePaths"].toArray().isEmpty());

        // Wrong types and missing things do no harm.
        write(b + "/odd.bmdebug", R"({"format": 1, "program": "build/app.elf", "plotted": ["gone", 5, "xTickCount"], "watched": 7, "breakpoints": [1, {}],
            "connection": "x", "window": {"layout": "AAAA", "geometry": "zz"}, "timeSpan": -1, "svd": "gone.svd", "sourcePaths": [{}], "terminal": {"ending": 99}})");
        CHECK(w.openProject(b + "/odd.bmdebug"));
        CHECK(w.history().variables().size() == 1 && w.programs().size() == 1);
        CHECK(w.findChild<QPlainTextEdit *>("logText")->toPlainText().contains("not plotted: gone"));
    }
    QSettings().clear();
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
