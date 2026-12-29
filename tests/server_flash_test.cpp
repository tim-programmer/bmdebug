// Programs the board through somebody else's GDB server. Overwrites the start of its flash!
// Usage: server_flash_test large|small|both POC_FLASH_ELF LARGE_ELF HOST:PORT [CHIP], with a server started for the
// board. "self" instead of HOST:PORT takes our own server, on the only probe. NXP's needs a restart between the large and the small one, as it can only program once.
// CHIP is for a server that does not program flash: ours do it then, through the server.
#include "app/main_window.h"
#include "probe/gdb_server.h"

#include <QApplication>
#include <QFileInfo>
#include <QElapsedTimer>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <algorithm>
#include <cstdio>
#include <memory>

using namespace probe;
static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv);
    if (argc < 5)
        return std::puts("usage: server_flash_test large|small|both POC_FLASH_ELF LARGE_ELF HOST:PORT [CHIP]"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("server-flash-test");

    std::optional<Chip> board;
    if (argc > 5)
        for (const QString &pack : findPacks())
            for (const Chip &c : chipsIn(pack))
                if (!board && c.name.startsWith(argv[5]))
                    board = c;
    CHECK(argc < 6 || board);

    LiveSampler sampler; // for our own server, which does not program flash itself
    std::unique_ptr<GdbServer> own;
    QString address = argv[4];
    if (address == "self") {
        LiveSampler::Config config;
        sampler.start(std::move(config));
        CHECK(QTest::qWaitFor([&] { return sampler.status().state == LiveSampler::State::Running; }, 5000));
        own = std::make_unique<GdbServer>(sampler, 0);
        address = QString("localhost:%1").arg(own->port());
    }

    MainWindow w;
    w.show();
    w.setEndpoint(Endpoint::Kind::GdbServer, address);
    const auto program = [&](const QString &elf) {
        if (w.shownProgram() != elf) // this disconnects, and some servers quit then
            CHECK(w.openElf(elf));
        if (board)
            w.setChip(*board);
        CHECK(w.setPlotted("g_counter", true));
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 20; i++) { // some servers start again when a client has left
            t.restart();
            w.program();
            CHECK(QTest::qWaitFor([&] { return !w.programming(); }, 100000));
            if (w.programError().isEmpty() || w.status().state == LiveSampler::State::Running)
                break;
            QTest::qWait(1000);
        }
        std::printf("      %s (%.1f s)\n", qPrintable(w.programError().isEmpty() ? w.statusBar()->currentMessage() : w.programError()), double(t.elapsed()) / 1e3);
        return w.programError().isEmpty();
    };
    const auto counts = [&] {
        return QTest::qWaitFor([&] {
            const auto from = w.history().end();
            QTest::qWait(700);
            const History &h = w.history();
            return h.end() > from + 20 && h.value(0, h.end() - 1) > h.value(0, from);
        }, 8000);
    };

    const std::string what = argv[1];
    const QString small = QFileInfo(argv[2]).absoluteFilePath(), large = QFileInfo(argv[3]).absoluteFilePath();
    const Bytes data = readImage(argv[3]).segments[0].data;
    if (what != "small") {
        std::puts("-- a large program");
        CHECK(program(large));
        CHECK(counts());
        CHECK(!w.status().programMismatch);
    }
    if (what == "large") {
        w.stop();
        std::printf("%d failures\n", failures);
        return failures != 0;
    }

    std::puts("-- a small one in its place");
    CHECK(program(small));
    CHECK(counts());
    CHECK(!w.status().programMismatch);
    // The rest of the large one has to be there still.
    const size_t end = readImage(argv[2]).segments.back().address + readImage(argv[2]).segments.back().data.size();
    const uint32_t start = readImage(argv[3]).segments[0].address, from = uint32_t((end + 0x1FFF) & ~size_t(0x1FFF));
    const uint32_t size = start + uint32_t(data.size()) - from;
    Bytes rest;
    if (w.status().state != LiveSampler::State::Running)
        return std::puts("FAIL  no connection"), 1;
    auto reading = w.sampler().post([&](Memory &m, RunControl &c) {
        c.halt(); // some servers cannot read otherwise
        rest = m.readBytes(from, size);
        c.resume();
    });
    CHECK(QTest::qWaitFor([&] { return reading.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }, 60000));
    reading.get();
    CHECK(rest.size() == size && std::equal(rest.begin(), rest.end(), data.end() - size));

    std::puts("-- again, with nothing to do");
    if (w.status().state != LiveSampler::State::Running)
        std::printf("      the connection was lost: %s\n", w.status().error.c_str());
    CHECK(program(small) && w.statusBar()->currentMessage().contains("nothing was written"));
    CHECK(counts());

    std::puts("-- stop at main");
    w.setStopAtMain(true);
    CHECK(program(small));
    CHECK(QTest::qWaitFor([&] { return w.status().core == RunControl::State::Halted; }, 5000));
    CHECK((w.status().pc & ~1u) == readImage(argv[2]).main);
    w.toggleHalt();
    CHECK(counts());

    w.stop();
    std::printf("%d failures\n", failures);
    return failures != 0;
}
