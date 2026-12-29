// Source files that are somewhere else than where the program was built. Needs an ARM GDB, but
// no hardware. Usage: paths_test SCREENSHOT_DIR
#include "app/breakpoint_panel.h"
#include "app/debugger.h"
#include "app/main_window.h"
#include "app/path_dialog.h"

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QLabel>
#include <QPushButton>
#include <QSettings>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeWidget>
#include <cstdio>

using Rule = PathMap::Rule;
using Kind = GdbSession::Breakpoint::Kind;

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
// GDB can take long to start for the first time. What follows needs what is waited for, so it ends here without it.
#define WAIT(x) \
    do { \
        const bool came = QTest::qWaitFor([&] { return bool(x); }, 30000); \
        std::printf("%s  %s\n", came ? "ok  " : "FAIL", #x); \
        if (!came) \
            return 1; \
    } while (false)

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0); // so that nothing is lost in a crash
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("paths-test");
    if (GdbSession::findGdb().isEmpty())
        return std::puts("skipped: no ARM GDB"), 77;
    const QString data = TEST_DATA "/paths", shots = argc > 1 ? argv[1] : QDir::tempPath();
    // Two folders far apart, so that one rule is not enough, and other capitals.
    QTemporaryDir temp;
    const QString one = temp.path() + "/one", two = temp.path() + "/two";
    CHECK(QDir().mkpath(one + "/Src") && QDir().mkpath(two));
    CHECK(QFile::copy(data + "/src/main.c", one + "/Src/Main.c") && QFile::copy(data + "/other/helper.c", two + "/helper.c"));
#ifndef Q_OS_WIN // where it is the same file
    CHECK(QDir().mkpath(one + "/src") && QFile::copy(data + "/src/main.c", one + "/src/main.c"));
#endif

    struct Case { const char *elf, *src, *other; };
    for (const Case &c : {Case{"wsl", "/home/dev/fw/src", "/home/dev/fw/other"},
                          {"windows", "C:\\Users\\dev\\fw\\src", "c:/users/dev/FW/other\\"},
                          {"mixed", "C:/Users/dev/fw/src", "C:\\Users\\dev\\fw\\other"},
                          {"relative", "src", "./other"}}) {
        std::printf("-- %s\n", c.elf);
        QSettings().clear();
        const QString elf = data + "/" + c.elf + ".elf";
        const QString mainFile = one + "/src/main.c", helper = two + "/helper.c";
        {
            MainWindow w;
            w.show();
            CHECK(w.openElf(elf));
            auto &d = *w.debugger();
            auto &gdb = d.gdb();
            d.setEnabled(true);
            WAIT(gdb.sources().size() == 2);
            CHECK(!gdb.sources().contains(mainFile));

            // Not found, and then shown by the user.
            CHECK(!d.source()->open(gdb.localName(gdb.sourcesInElf()[0])) && !d.source()->findButton()->isHidden());
            d.setPathRules({{c.src, one + "/src", elf}, {c.other, two, {}}, {c.src, "/nowhere", {}}, {"/else", "/x", "/other.elf"}});
            CHECK(gdb.sources().contains(mainFile) && gdb.sources().contains(helper));
            auto *edit = d.source()->open(mainFile);
            CHECK(edit && d.source()->findButton()->isHidden());
            d.toggleBreakpoint(mainFile, 5);
            WAIT(gdb.breakpoints().size() == 1);
            d.toggleBreakpoint(helper, 3);
            WAIT(gdb.breakpoints().size() == 2);
            d.addBreakpoint("helper", Kind::Code);
            WAIT(gdb.breakpoints().size() == 3);
            d.addBreakpoint("main.c:6", Kind::Code);
            WAIT(gdb.breakpoints().size() == 4);
            for (const auto &b : gdb.breakpoints())
                std::printf("      %s line %d in %s\n", qPrintable(b.file), b.line, qPrintable(b.function));
            CHECK(gdb.breakpoints()[0].file == mainFile && gdb.breakpoints()[0].line == 5 && gdb.breakpoints()[0].function == "main");
            CHECK(gdb.breakpoints()[1].file == helper && gdb.breakpoints()[1].function == "helper");
            CHECK(gdb.breakpoints().back().file == mainFile && gdb.breakpoints().back().function == "main");
            QSet<int> lines;
            gdb.codeLines(helper, [&](const QSet<int> &l) { lines = l; });
            WAIT(lines.contains(4));

            // Without the rules the breakpoints stay, and with them they are found again.
            d.setPathRules({});
            CHECK(gdb.breakpoints()[0].file != mainFile);
            d.setPathRules({{c.src, one + "/src", {}}, {c.other, two, {}}});
            CHECK(gdb.breakpoints()[0].file == mainFile && gdb.breakpoints()[1].file == helper);
            d.setEnabled(false);
        }
        // The next time, everything is still there.
        MainWindow w;
        w.show();
        CHECK(w.openElf(elf));
        auto &gdb = w.debugger()->gdb();
        w.debugger()->setEnabled(true);
        WAIT(gdb.breakpoints().size() == 4);
        CHECK(gdb.breakpoints()[0].file == mainFile && gdb.breakpoints()[1].file == helper);

        // Learning a rule from one file.
        w.debugger()->setPathRules({});
        const QString before = gdb.localName([&] {
            for (const QString &f : gdb.sourcesInElf())
                if (f.endsWith("main.c"))
                    return f;
            return QString();
        }());
        CHECK(!w.debugger()->learnPath(before, helper));
        CHECK(PathMap::load().empty());
        CHECK(w.debugger()->learnPath(before, mainFile));
        CHECK(w.debugger()->source()->current() && w.debugger()->source()->current()->path() == mainFile);
        CHECK(PathMap::load().size() == 1 && PathMap::load()[0].elf == elf);
        std::printf("      learned %s -> one\n", qPrintable(PathMap::load()[0].from));

        PathDialog dialog({{c.src, one + "/src", elf}, {"/else", "/x", "/other.elf"}}, elf, gdb.sourcesInElf());
        dialog.show();
        CHECK(dialog.summary()->text() == "1 of 2 source files found");
        CHECK(dialog.table()->rowCount() == 1 && dialog.table()->item(0, 3)->text() == "1");
        CHECK(dialog.missing()->topLevelItemCount() == 1);
        const QString folder = dialog.missing()->topLevelItem(0)->text(0);
        std::printf("      missing: %s\n", qPrintable(folder));
        dialog.addRule({folder, {}, elf});
        CHECK(dialog.rules().size() == 2); // not complete yet
        dialog.grab().save(shots + "/paths.png");
        dialog.table()->item(1, 1)->setText(two);
        CHECK(dialog.summary()->text() == "2 of 2 source files found" && dialog.missing()->topLevelItemCount() == 0);
        CHECK(dialog.rules().size() == 3 && dialog.rules()[0].elf == "/other.elf");
    }
    std::puts("-- guidance");
    { // A project that has moved from /home/dev/fw, with the ELF in its build folder.
        const QString now = one + "/moved", elf = now + "/build/out/app.elf";
        CHECK(QDir().mkpath(now + "/build/out") && QDir().mkpath(now + "/src/deep") && QDir().mkpath(two + "/lib"));
        for (const QString &f : {now + "/src/main.c", now + "/src/deep/a.c", two + "/lib/x.c", now + "/lonely.c"})
            CHECK(QFile::copy(data + "/src/main.c", f));
        const QStringList files{"/home/dev/fw/src/main.c", "/home/dev/fw/src/deep/a.c", "/opt/sdk/lib/x.c", "/elsewhere/lonely.c"};
        const auto rules = PathMap::suggest(files, elf, {});
        CHECK(rules.size() == 1 && rules[0] == (PathMap::Rule{"/home/dev/fw", now, elf})); // and not lonely.c, by its name alone
        CHECK(PathMap::suggest(files, elf, rules).empty());
        // The whole path is below a folder, as in \\\\wsl.localhost\\Ubuntu.
        CHECK(QDir().mkpath(two + "/root/home/dev/fw/src") && QFile::copy(data + "/src/main.c", two + "/root/home/dev/fw/src/main.c"));
        const auto whole = PathMap::suggest({files[0]}, two + "/root/home/dev/fw/app.elf", {});
        CHECK(whole.size() == 1 && whole[0].from == "/" && whole[0].to == two + "/root");
        const PathMap::Rule share = PathMap::learn(files[0], "//wsl.localhost/Ubuntu/home/dev/fw/src/main.c").value_or(PathMap::Rule{});
#ifdef Q_OS_WIN // elsewhere the two slashes become one
        CHECK(share.from == "/" && share.to == "//wsl.localhost/Ubuntu");
        CHECK(PathMap({share}, elf).local(files[1]) == "//wsl.localhost/Ubuntu/home/dev/fw/src/deep/a.c");
#else
        CHECK(share.from == "/");
        // Such a share is a folder like any other here, so GDB can be tried with it.
        GdbSession gdb;
        QStringList messages;
        QObject::connect(&gdb, &GdbSession::message, &gdb, [&](const QString &m) { messages << m; });
        const QString program = data + "/wsl.elf", network = "/" + program;
        CHECK(gdb.forGdb(program) == program);
        const QString copy = gdb.forGdb(network), again = gdb.forGdb(network);
        CHECK(copy != network && copy != again && copy.endsWith("/wsl.elf") && QFileInfo(copy).size() == QFileInfo(program).size());
        gdb.start("gdb", {{network, 0}});
        WAIT(gdb.sources().size() == 2);
        CHECK(messages.isEmpty() && !QFileInfo::exists(copy)); // that was from before the start
#endif

        PathDialog dialog({}, elf, files);
        dialog.show();
        CHECK(dialog.useSuggestion()->isVisible() && dialog.summary()->text().startsWith("0 of 4"));
        dialog.grab().save(shots + "/paths-help.png");
        dialog.useSuggestion()->click();
        CHECK(!dialog.useSuggestion()->isVisible() && dialog.summary()->text().startsWith("2 of 4") && dialog.hint()->text().isEmpty());
        dialog.addRule({"/opt/sdk/lib", {}, elf});
        CHECK(dialog.hint()->text().contains("Choose folder"));
        dialog.setFolder(one);
        CHECK(dialog.hint()->text().contains("x.c") && dialog.table()->item(1, 1)->text() == one);
        dialog.setFolder(two); // one above
        CHECK(dialog.summary()->text().startsWith("3 of 4") && dialog.hint()->text().isEmpty());
        CHECK(dialog.table()->item(1, 0)->text() == "/opt/sdk" && dialog.table()->item(1, 1)->text() == two);
        dialog.addRule({"/typo", two, elf});
        CHECK(dialog.hint()->text().contains("starts with /typo"));
        dialog.table()->item(2, 0)->setText("/elsewhere");
        dialog.table()->item(2, 1)->setText("/no/such");
        CHECK(dialog.hint()->text().contains("no folder"));
    }
    QSettings().clear();
    std::printf("%d failures\n", failures);
    return failures != 0;
}
