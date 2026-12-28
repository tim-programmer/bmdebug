// Text through RTT, on the board running the PoC program: terminal_test POC_ELF SCREENSHOT_DIR
#include "app/main_window.h"
#include "app/terminal_panel.h"

#include <QApplication>
#include <QCheckBox>
#include <QDockWidget>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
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
        return std::puts("usage: terminal_test POC_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("terminal-test");

    MainWindow w;
    w.resize(1500, 900);
    w.show();
    CHECK(w.openElf(argv[1]) && w.setPlotted("g_counter", true));
    auto &t = *w.terminal();
    auto *dock = w.findChild<QDockWidget *>("terminal");
    const auto text = [&] { return t.output()->toPlainText(); };
    const auto ticks = [&] {
        std::vector<uint32_t> all;
        static const QRegularExpression line("(?:^|\n)tick (\\d{10})(?=\n)");
        for (auto it = line.globalMatch(text()); it.hasNext();)
            all.push_back(it.next().captured(1).toUInt());
        return all;
    };
    const auto rate = [&] {
        const auto start = w.history().end();
        const double from = w.history().time(start - 1);
        QTest::qWait(2000);
        return double(w.history().end() - start) / (w.history().time(w.history().end() - 1) - from);
    };
    w.start();
    WAIT(w.status().state == LiveSampler::State::Running && w.history().end() > 3000);
    if (w.status().state != LiveSampler::State::Running)
        return std::printf("no connection: %s\n", w.status().error.c_str()), 1;
    const double alone = rate();
    CHECK(text().isEmpty()); // closed, it takes nothing

    std::puts("-- output");
    dock->show();
    WAIT(t.channel() == 0);
    WAIT(ticks().size() >= 2);
    t.clear();
    const double with = rate();
    std::printf("      %.0f samples/s, %.0f with the terminal\n", alone, with);
    CHECK(with > 0.85 * alone);
    QTest::qWait(1500);
    const auto all = ticks();
    bool steady = all.size() >= 4;
    for (size_t i = 1; i < all.size(); i++)
        steady = steady && all[i] == all[i - 1] + 5000;
    std::printf("      %zu lines, from %u\n", all.size(), all.empty() ? 0 : all[0]);
    CHECK(steady);
    CHECK(!text().contains(QChar(0x1B)) && !text().contains("[32m"));

    std::puts("-- input");
    QTest::keyClicks(t.input(), "hello");
    QTest::keyClick(t.input(), Qt::Key_Return);
    WAIT(text().contains("you said hello\n"));
    CHECK(t.input()->text().isEmpty());
    QTest::keyClick(t.input(), Qt::Key_Up);
    CHECK(t.input()->text() == "hello");
    t.input()->clear();
    // More than the 16 bytes that fit at once.
    QTest::keyClicks(t.input(), "abcdefghijklmnopqrstuvwxyz0123456789");
    QTest::keyClick(t.input(), Qt::Key_Return);
    WAIT(text().contains("you said abcdefghijklmno") && text().contains("you said pqrstuvwxyz0123") && text().contains("you said 456789\n"));

    std::puts("-- with times");
    t.times()->setChecked(true);
    static const QRegularExpression timed("\n +(\\d+\\.\\d)  tick (\\d+)\n");
    WAIT(timed.match(text()).hasMatch());
    t.times()->setChecked(false);
    CHECK(dock->grab().save(QString(argv[2]) + "/terminal.png"));

    std::puts("-- halted and on");
    t.clear();
    WAIT(ticks().size() >= 1);
    w.toggleHalt();
    WAIT(w.status().core == RunControl::State::Halted);
    QTest::qWait(500);
    const QString held = text();
    QTest::qWait(700);
    CHECK(text() == held);
    w.toggleHalt();
    WAIT(text() != held);
    WAIT(ticks().size() >= 3);

    std::puts("-- the buffer that carries numbers is left to the plot");
    CHECK(w.setStream("RTT0", "u1"));
    WAIT(t.note()->isVisible() && t.note()->text().contains("plotted"));
    CHECK(w.setStream("RTT1"));
    WAIT(!t.note()->isVisible());
    t.clear();
    WAIT(ticks().size() >= 2); // both at once
    WAIT(w.status().stream == LiveSampler::Status::Stream::Running);
    CHECK(w.status().streamLost == 0);
    CHECK(w.setStream({}));

    w.stop();
    w.start(); // and once more
    t.clear();
    WAIT(ticks().size() >= 2);
    w.stop();
    std::printf("%d failures\n", failures);
    return failures != 0;
}
