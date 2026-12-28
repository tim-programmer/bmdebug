// The register window, on the board running the PoC program.
// Usage: register_test POC_ELF SCREENSHOT_DIR
#include "app/main_window.h"
#include "app/value_delegate.h"

#include <QAction>
#include <QApplication>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QScrollBar>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeView>
#include <cstdio>
#include <fstream>
#include <unistd.h>

using namespace probe;
static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

static double residentMb()
{
    long total = 0, resident = 0;
    std::ifstream("/proc/self/statm") >> total >> resident;
    return double(resident) * double(sysconf(_SC_PAGESIZE)) / 1e6;
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QApplication app(argc, argv);
    if (argc < 3)
        return std::puts("usage: register_test POC_ELF SCREENSHOT_DIR"), 2;
    QTemporaryDir temp;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, temp.path());
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("register-test");
    std::optional<Chip> board;
    for (const QString &pack : findPacks())
        for (const Chip &c : chipsIn(pack))
            if (!board && c.name.startsWith("MCXN947"))
                board = c;
    if (!board)
        return std::puts("FAIL  no pack for the MCXN947. Install it: pyocd pack install mcxn947"), 1;

    MainWindow w;
    w.resize(1500, 900);
    w.show();
    CHECK(w.openElf(argv[1]) && w.setPlotted("g_counter", true));
    auto *dock = w.findChild<QDockWidget *>("registers");
    auto &panel = *w.registers();
    auto &model = *panel.model();
    CHECK(dock->isHidden() && !model.map());
    const double before = residentMb();
    dock->show();
    dock->raise();
    WAIT(panel.note()->isVisible() && panel.note()->text().startsWith("Which chip"));
    QElapsedTimer t;
    t.start();
    w.setChip(*board);
    WAIT(model.map());
    std::printf("      read in %lld ms, %.0f MB more in use (%.0f)\n", t.elapsed(), residentMb() - before, residentMb());
    CHECK(model.map() && model.map()->peripherals.size() > 100);
#ifndef __SANITIZE_ADDRESS__ // which needs far more itself
    CHECK(residentMb() < 300);
#endif
    if (!model.map())
        return 1;

    const auto cell = [&](const char *p, const char *r, const char *f = "") { return model.indexOf(p, r, f).siblingAtColumn(RegisterModel::Value); };
    const auto text = [&](const QModelIndex &i) { return i.data().toString(); };
    const auto show = [&](const QModelIndex &i) {
        const auto at = panel.shown(i.siblingAtColumn(0));
        for (auto up = at; up.isValid(); up = up.parent())
            panel.tree()->expand(up);
        panel.tree()->scrollTo(at, QAbstractItemView::PositionAtTop);
    };
    const auto word = [&](uint32_t address, uint32_t size = 4) {
        uint32_t v = 0;
        w.sampler().call([&](Memory &m, RunControl &) { v = m.readUnit(address, size); });
        return v;
    };
    std::vector<uint32_t> words;
    panel.addWords(words);
    CHECK(words.empty() && panel.small().empty()); // closed, it costs nothing
    CHECK(!(model.flags(cell("SYSCON0", "AHBCLKCTRL0")) & Qt::ItemIsEditable)); // not connected

    w.start();
    WAIT(w.status().state == LiveSampler::State::Running);
    if (w.status().state != LiveSampler::State::Running)
        return std::printf("no connection: %s\n", w.status().error.c_str()), 1;
    show(cell("SYSCON0", "AHBCLKCTRL0"));
    WAIT(text(cell("SYSCON0", "AHBCLKCTRL0")).startsWith("0x"));
    CHECK(text(cell("SYSCON0", "AHBCLKCTRL0")).mid(2).toUInt(nullptr, 16) == word(0x40000200));
    std::printf("      AHBCLKCTRL0 %s, GPIO0 %s\n", qPrintable(text(cell("SYSCON0", "AHBCLKCTRL0"))), qPrintable(text(cell("SYSCON0", "AHBCLKCTRL0", "GPIO0"))));
    CHECK(text(cell("SYSCON0", "AHBCLKCTRLSET[0]")) == "write only");
    CHECK(text(cell("LPUART4", "DATA")) == "not read");

    std::puts("-- change a field by name, then another peripheral by number");
    const uint32_t clocks = word(0x40000200);
    const auto names = cell("SYSCON0", "AHBCLKCTRL0", "GPIO0").data(ChoicesRole).toStringList();
    std::printf("      choices: %s\n", qPrintable(names.join(", ")));
    CHECK(names.size() == 2);
    CHECK(model.setData(cell("SYSCON0", "AHBCLKCTRL0", "GPIO0"), names.value(1)));
    WAIT(text(cell("SYSCON0", "AHBCLKCTRL0", "GPIO0")).contains("(1)"));
    CHECK(word(0x40000200) == (clocks | 1u << 19));
    show(cell("GPIO0", "PDOR"));
    WAIT(text(cell("GPIO0", "PDOR")).startsWith("0x"));
    CHECK(model.setData(cell("GPIO0", "PDOR"), "0x400"));
    WAIT(text(cell("GPIO0", "PDOR")) == "0x00000400" && text(cell("GPIO0", "PDOR", "PDO10")).contains("1"));
    CHECK(cell("GPIO0", "PDOR").data(Qt::FontRole).value<QFont>().bold() || word(0x40096040) == 0x400);
    CHECK(dock->grab().save(QString(argv[2]) + "/registers.png"));

    std::puts("-- registers that are bytes");
    // Outputs read back, if their input buffers are on.
    CHECK(model.setData(cell("GPIO0", "PDDR"), "0xC00"));
    const auto buffers = [&](uint32_t value) {
        w.sampler().call([&](Memory &m, RunControl &) {
            for (const uint32_t pcr : {0x401160A8u, 0x401160ACu}) // PORT0, pins 10 and 11
                m.write32(pcr, value);
        });
    };
    CHECK(model.setData(cell("SYSCON0", "AHBCLKCTRL0", "PORT0"), "ENABLE"));
    QTest::qWait(100);
    buffers(0x1000);
    CHECK(model.registerAt(cell("GPIO0", "PDR[10]")) && model.registerAt(cell("GPIO0", "PDR[10]"))->size == 1);
    show(cell("GPIO0", "PDR[10]"));
    WAIT(text(cell("GPIO0", "PDR[10]")) == "0x01");
    WAIT(text(cell("GPIO0", "PDR[11]")) == "0x00");
    CHECK(model.setData(cell("GPIO0", "PDR[11]"), "1"));
    WAIT(text(cell("GPIO0", "PDR[11]")) == "0x01" && word(0x40096040) == 0xC00);

    std::puts("-- what cannot be done is said");
    const auto status = [&] { return w.statusBar()->currentMessage(); };
    CHECK(!model.setData(cell("GPIO0", "PDR[11]"), "0x100") && status().contains("room for at most 0xFF"));
    CHECK(!model.setData(cell("GPIO0", "PDOR"), "soon") && status().contains("not a number"));
    CHECK(!(model.flags(cell("GPIO0", "VERID")) & Qt::ItemIsEditable));

    std::puts("-- the filter");
    panel.filter()->setText("baud");
    CHECK(!panel.shown(model.indexOf("GPIO0")).isValid() && panel.shown(model.indexOf("LPUART4")).isValid());
    panel.filter()->clear();

    std::puts("-- every peripheral once, watching for harm");
    // Not those that protect or program the chip.
    const QStringList leave{"FMU", "PUF", "ELS", "ITRC", "GDET", "CDOG", "WWDT", "EWM", "PKC", "TRNG", "OTPC", "VBAT", "TDET", "SPC", "SM3", "S50"};
    int readable = 0, zero = 0, refused = 0;
    QStringList refusedBy;
    const auto from = w.history().end();
    const auto restarts = w.status().restarts;
    t.start();
    for (int p = 0; p < model.rowCount(); p++) {
        const auto &peripheral = model.map()->peripherals[size_t(p)];
        const RegisterMap::Register *first = nullptr;
        for (const auto &r : peripheral.registers)
            if (!first && model.polled(r))
                first = &r;
        if (!first || std::any_of(leave.begin(), leave.end(), [&](const QString &l) { return peripheral.name.startsWith(l); }))
            continue;
        bool ok = true;
        uint32_t v = 0;
        if (w.status().state != LiveSampler::State::Running) {
            std::printf("      lost at %s: %s\n", qPrintable(peripheral.name), w.status().error.c_str());
            break;
        }
        w.sampler().call([&](Memory &m, RunControl &) {
            try {
                v = m.readUnit(first->address, first->size);
            } catch (const std::exception &) {
                m.clearErrors();
                ok = false;
            }
        });
        ok ? (v ? readable : zero)++ : refused++;
        if (!ok)
            refusedBy << peripheral.name;
    }
    std::printf("      %d with a value, %d zero, %d refused (%s), %lld ms\n", readable, zero, refused, qPrintable(refusedBy.join(' ')), t.elapsed());
    CHECK(readable + zero > 50);
    WAIT(w.history().end() > from + 500);
    CHECK(w.status().state == LiveSampler::State::Running && w.status().restarts == restarts);

    if (!refusedBy.isEmpty()) {
        std::puts("-- one that refuses, in view");
        const auto &peripheral = model.map()->peripherals[size_t(model.indexOf(refusedBy[0]).row())];
        const RegisterMap::Register *r = nullptr;
        for (const auto &x : peripheral.registers)
            if (!r && x.size == 4 && model.polled(x))
                r = &x;
        if (r) {
            const auto at = model.indexOf(peripheral.name, r->name).siblingAtColumn(RegisterModel::Value);
            show(at);
            WAIT(text(at) == "cannot be read");
            const auto start = w.history().end();
            const double began = w.history().time(start - 1);
            QTest::qWait(1500);
            std::printf("      %.0f samples/s meanwhile\n", double(w.history().end() - start) / (w.history().time(w.history().end() - 1) - began));
            CHECK(w.history().end() > start + 500 && w.status().state == LiveSampler::State::Running);
            if (r->writable) {
                CHECK(model.setData(at, "0"));
                WAIT(status().contains("cannot be written"));
            }
        }
    }

    std::puts("-- it hangs the chip, so it is left alone");
    show(cell("RTC0", "YEARMON"));
    QTest::qWait(800);
    CHECK(text(cell("RTC0", "YEARMON")) == "not read" && w.status().state == LiveSampler::State::Running);
    CHECK(!model.setData(cell("RTC0", "YEARMON", "MON_CNT"), "1") && status().contains("without being asked"));

    std::puts("-- in a snapshot");
    {
        const auto box = [&](const char *p) { return model.indexOf(p).data(Qt::CheckStateRole); };
        const auto tick = [&](const char *p, bool on) { return model.setData(model.indexOf(p), on ? Qt::Checked : Qt::Unchecked, Qt::CheckStateRole); };
        CHECK(box("GPIO0") == Qt::Unchecked && !box("RTC0").isValid() && !tick("RTC0", true));
        const QStringList ticked{"GPIO0", "SYSCON0", "LPUART4", "CTIMER0", refusedBy.value(0)};
        for (const QString &n : ticked)
            CHECK(tick(qPrintable(n), true));
        CHECK(box("GPIO0") == Qt::Checked && (model.flags(model.indexOf("GPIO0")) & Qt::ItemIsUserCheckable));
        const QString path = QString(argv[2]) + "/registers.core";
        const auto halt = [&](MainWindow &x) {
            WAIT(x.status().state == LiveSampler::State::Running);
            x.toggleHalt();
            WAIT(x.status().core == RunControl::State::Halted);
        };
        const auto save = [&](MainWindow &x) {
            CHECK(x.saveSnapshot(path));
            CHECK(QTest::qWaitFor([&] { return !x.savingSnapshot(); }, 15000) && x.snapshotError().isEmpty());
            std::printf("      %s\n", qPrintable(x.statusBar()->currentMessage()));
        };
        halt(w);
        t.start();
        save(w);
        std::printf("      in %lld ms, %lld KB\n", t.elapsed(), QFileInfo(path).size() / 1024);
        CHECK(status().contains("could not be read"));
        const auto groups = RegisterModel::groups(*model.map(), ticked, model.risky(), {});
        CHECK(groups.size() == size_t(ticked.size()));
        const auto held = [&](const CoreFile &f, uint32_t address) -> std::optional<uint8_t> {
            for (const auto &s : f.memory)
                if (address >= s.address && address - s.address < s.data.size())
                    return s.data[address - s.address];
            return std::nullopt;
        };
        // The core is still halted, so what does not run by itself is as it was.
        const auto compare = [&](const CoreFile &f) {
            int all = 0, missing = 0, other = 0;
            for (const auto &g : groups)
                for (const auto &[address, size] : g.registers) {
                    all++;
                    uint32_t now = 0;
                    bool there = true;
                    const uint32_t at = address, bytes = size;
                    w.sampler().call([&](Memory &m, RunControl &) {
                        try {
                            now = m.readUnit(at, bytes);
                        } catch (const std::exception &) {
                            m.clearErrors();
                            there = false;
                        }
                    });
                    missing += held(f, address).has_value() != there;
                    for (uint32_t i = 0; there && i < size; i++)
                        if (held(f, address + i) != uint8_t(now >> (8 * i))) {
                            other++;
                            std::printf("      %s 0x%08x is 0x%x now\n", g.name.c_str(), address, now);
                            break;
                        }
                }
            std::printf("      %d registers, %d there in only one of them, %d with another value\n", all, missing, other);
            CHECK(all > 100 && missing == 0 && other <= 3);
        };
        const CoreFile file = readCoreFile(path.toStdString());
        compare(file);
        CHECK(model.map()->peripherals[size_t(model.indexOf("LPUART4").row())].registers.size() > 5);
        CHECK(!held(file, model.registerAt(cell("LPUART4", "DATA"))->address) && held(file, model.registerAt(cell("LPUART4", "BAUD"))->address));

        // Looking at it: what was read by hand is not needed, and what is missing says so.
        const QString pdor = text(cell("GPIO0", "PDOR"));
        w.stop();
        CHECK(w.openSnapshot(path));
        WAIT(w.status().state == LiveSampler::State::Running && w.status().recorded);
        show(cell("GPIO0", "PDOR"));
        WAIT(text(cell("GPIO0", "PDOR")) == "0x00000C00" || text(cell("GPIO0", "PDOR")) == pdor);
        show(cell("GPIO0", "PDR[11]"));
        WAIT(text(cell("GPIO0", "PDR[11]")) == "0x01");
        show(cell("LPUART4", "DATA"));
        WAIT(text(cell("LPUART4", "DATA")) == "not in the snapshot");
        show(cell("GPIO1", "PDOR"));
        WAIT(text(cell("GPIO1", "PDOR")) == "not in the snapshot");
        CHECK(dock->grab().save(QString(argv[2]) + "/registers-snapshot.png"));
        w.stop();

        std::puts("-- with the panel closed, so that nothing is known about the chip yet");
        {
            MainWindow other;
            CHECK(other.openElf(argv[1]));
            other.findChild<QDockWidget *>("registers")->hide();
            other.start();
            WAIT(other.status().core == RunControl::State::Halted || other.status().core == RunControl::State::Running);
            if (other.status().core == RunControl::State::Running)
                halt(other);
            CHECK(!other.registers()->model()->map());
            QFile::remove(path);
            save(other);
            const CoreFile again = readCoreFile(path.toStdString());
            CHECK(again.memory.size() == file.memory.size());
            other.toggleHalt();
            WAIT(other.status().core == RunControl::State::Running);
        }
        for (const QString &n : ticked)
            tick(qPrintable(n), false);
        CHECK(QSettings().value("snapshotRegisters/" + board->name).toStringList().isEmpty());
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        show(cell("GPIO0", "PDOR"));
        WAIT(text(cell("GPIO0", "PDOR")).startsWith("0x") && (model.flags(cell("GPIO0", "PDOR")) & Qt::ItemIsEditable));
    }

    std::puts("-- as it was");
    buffers(0);
    CHECK(model.setData(cell("GPIO0", "PDOR"), "0") && model.setData(cell("GPIO0", "PDDR"), "0"));
    CHECK(model.setData(cell("SYSCON0", "AHBCLKCTRL0"), QStringLiteral("0x%1").arg(clocks, 0, 16)));
    WAIT(word(0x40000200) == clocks);
    w.stop();
    WAIT(!(model.flags(cell("GPIO0", "PDOR")) & Qt::ItemIsEditable));

    std::puts("-- one that hangs, and is not known to");
    auto *state = w.findChild<QLabel *>("state");
    auto *pin = w.findChild<QAction *>("pinReset");
    for (const bool small : {true, false}) { // a half word, and a word among others
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        QSettings().remove("hangingRegisters");
        show(small ? cell("RTC0", "YEARMON") : cell("RTC_SUBSYSTEM0", model.map()->peripherals[size_t(model.indexOf("RTC_SUBSYSTEM0").row())].registers[0].name.toUtf8()));
        QTest::qWait(300);
        model.setRisky({});
        WAIT(w.status().state == LiveSampler::State::Failed);
        QTest::qWait(100);
        const QString said = state ? state->text() : QString();
        const QStringList kept = QSettings().value("hangingRegisters/" + board->name).toStringList();
        std::printf("      %s\n      kept: %s\n", qPrintable(said), qPrintable(kept.join(", ")));
        CHECK(w.status().stuck && said.contains(small ? "RTC0" : "RTC_SUBSYSTEM0"));
        CHECK(kept.contains(small ? "RTC0" : "RTC_SUBSYSTEM0") && kept.size() <= 2);
        w.start(); // does not help
        WAIT(w.status().state == LiveSampler::State::Failed && w.status().stuck);
        QTest::qWait(100);
        CHECK(pin && pin->isEnabled());
        pin->trigger();
        WAIT(w.status().state == LiveSampler::State::Running);
        QTest::qWait(700); // the RTC is still in view
        CHECK(w.status().state == LiveSampler::State::Running && word(0xE000ED00) != 0);
        w.stop();
    }
    std::puts("-- one that hangs while a snapshot is saved");
    {
        const QString path = QString(argv[2]) + "/hung.core";
        QFile::remove(path);
        w.start();
        WAIT(w.status().state == LiveSampler::State::Running);
        w.toggleHalt();
        WAIT(w.status().core == RunControl::State::Halted);
        show(cell("GPIO0", "PDOR"));
        QTest::qWait(500);
        QSettings().remove("hangingRegisters");
        model.setRisky({});
        for (const char *p : {"GPIO0", "RTC0", "SYSCON0"})
            CHECK(model.setData(model.indexOf(p), Qt::Checked, Qt::CheckStateRole));
        CHECK(w.saveSnapshot(path));
        CHECK(QTest::qWaitFor([&] { return !w.savingSnapshot(); }, 15000) && w.snapshotError().isEmpty());
        std::printf("      %s\n", qPrintable(status()));
        CHECK(status().contains("reading RTC0 hung the chip"));
        WAIT(w.status().state == LiveSampler::State::Failed);
        QTest::qWait(100);
        std::printf("      %s\n", qPrintable(state->text()));
        CHECK(state->text().contains("RTC0") && QSettings().value("hangingRegisters/" + board->name).toStringList() == QStringList{"RTC0"});
        const CoreFile file = readCoreFile(path.toStdString());
        const auto has = [&](uint32_t address) {
            return std::any_of(file.memory.begin(), file.memory.end(), [&](const auto &s) { return address >= s.address && address - s.address < s.data.size(); });
        };
        CHECK(has(0x20000000) && has(model.registerAt(cell("GPIO0", "PDOR"))->address) && !has(0x40000200) && !file.programs[0].copy.empty());
        pin->trigger();
        WAIT(w.status().state == LiveSampler::State::Running);
        w.stop();
    }
    std::printf("%d failures\n", failures);
    return failures != 0;
}
