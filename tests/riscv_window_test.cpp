// A RISC-V program in the real window: plots, source, steps, call stack and registers. Loads poc/riscv into the RAM of an RP2350, and
// starts the program in its flash again at the end. With "esp", the same on an ESP32-C6 on its own USB. Needs a GDB for RISC-V.
// Usage: riscv_window_test ELF SCREENSHOT_DIR [esp], with BMDEBUG_PROBE set to the serial number of the RP2350's probe
#include "app/cpu_panel.h"
#include "app/debugger.h"
#include "app/fault_dialog.h"
#include "app/main_window.h"
#include "app/plot_widget.h"
#include "app/source_view.h"
#include "probe/cmsis_dap.h"
#include "probe/connection.h"
#include "probe/elf_symbols.h"
#include "probe/flash.h"
#include "probe/riscv_memory.h"

#include <QApplication>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QProcess>
#include <QSettings>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTest>
#include <QTreeWidget>
#include <cstdio>

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))
#define WAIT(x) CHECK(QTest::qWaitFor([&] { return bool(x); }, 5000))

using State = GdbSession::State;

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    QStandardPaths::setTestModeEnabled(true);
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("bmdebug-riscv-test");
    if (argc < 3)
        return std::puts("usage: riscv_window_test ELF SCREENSHOT_DIR"), 2;
    QSettings().clear();
    const QString shots = argv[2];
    const bool esp = argc > 3;
    probe::Endpoint at;
    if (esp)
        at.kind = probe::Endpoint::Kind::EspJtag;
    std::printf("      GDB: %s\n", qPrintable(GdbSession::findGdb(true)));
    try {
        if (!esp) {
            probe::CmsisDap link;
            probe::RiscvMemory::restartAs(link, 8'000'000, 3, 3);
        }
        {
            const auto c = probe::connect(at);
            probe::ProgramProgress progress;
            probe::programTarget(c->memory(), c->core(), {}, probe::readImage(argv[1]), probe::AfterProgram::Run, progress);
            c->core().detach();
        }
        MainWindow w;
        w.resize(1500, 900);
        w.show();
        w.activateWindow();
        CHECK(QTest::qWaitForWindowActive(&w, 1000));
        CHECK(w.openElf(argv[1]));
        w.setEndpoint(at.kind);
        CHECK(w.setPlotted("g_counter", true) && w.setPlotted("g_live.half", true));
        Debugger &d = *w.debugger();
        GdbSession &gdb = d.gdb();
        QObject::connect(&d, &Debugger::message, [](const QString &m) { std::printf("      message: %s\n", qPrintable(m)); });
        const auto status = [&] {
            QString all;
            for (auto *l : w.statusBar()->findChildren<QLabel *>())
                all += l->text();
            return all;
        };
        const auto frame = [&](size_t i) { return i < gdb.frames().size() ? gdb.frames()[i] : GdbSession::Frame(); };
        const auto halted = [&] { return gdb.state() == State::Halted && !gdb.frames().empty(); };
        const auto local = [&](const char *name) { return d.locals()->findItems(name, Qt::MatchExactly).value(0); };
        QTest::keyClick(&w, Qt::Key_F4);
        WAIT(!gdb.sources().isEmpty());
        QString path;
        for (const QString &s : gdb.sources())
            if (s.endsWith("/main.c"))
                path = s;
        QFile f(path);
        CHECK(f.open(QIODevice::ReadOnly));
        const QStringList text = QString::fromUtf8(f.readAll()).split('\n');
        const auto lineOf = [&](const char *part) {
            for (int i = 0; i < text.size(); i++)
                if (text[i].contains(part))
                    return i + 1;
            return 0;
        };
        w.start();
        WAIT(w.history().end() > 20000);
        std::printf("      %s\n", qPrintable(status()));
        CHECK(!status().contains("halted") && w.history().value(0, w.history().end() - 1) > 0);

        // Into a function that calls itself.
        d.toggleBreakpoint(path, lineOf("return n ? descend"));
        WAIT(gdb.breakpoints().size() == 1);
        WAIT(halted());
        if (gdb.breakpoints().empty())
            throw std::runtime_error("no breakpoint");
        CHECK(frame(0).function == "descend" && status().contains("breakpoint at"));
        QString value;
        gdb.setCondition(gdb.breakpoints()[0].number, "n == 2");
        gdb.resume();
        WAIT(halted() && frame(3).function == "descend" && frame(4).function == "main");
        WAIT(local("n") && local("n")->text(1) == "2" && local("here"));
        CHECK(frame(5).function == "start" || gdb.frames().size() == 5);
        for (const auto &x : gdb.frames())
            std::printf("      %s line %d\n", qPrintable(x.function), x.line);
        d.toggleBreakpoint(path, lineOf("return n ? descend"));
        WAIT(gdb.breakpoints().empty());
        for (int i = 0; i < 3; i++) { // out of them again
            const auto depth = gdb.frames().size();
            QTest::keyClick(&w, Qt::Key_F11, Qt::ShiftModifier);
            WAIT(halted() && gdb.frames().size() < depth);
        }

        // Line by line, over a call and into one.
        const int call = lineOf("        tick(++n);");
        d.toggleBreakpoint(path, call);
        gdb.resume();
        WAIT(halted() && frame(0).line == call);
        gdb.evaluate("g_counter", [&](const QString &v) { value = v; });
        WAIT(!value.isEmpty());
        const int before = value.toInt();
        value.clear();
        QTest::keyClick(&w, Qt::Key_F10);
        WAIT(halted() && frame(0).line > call);
        gdb.evaluate("g_counter", [&](const QString &v) { value = v; });
        WAIT(value.toInt() == before + 1);
        gdb.resume();
        WAIT(halted() && frame(0).line == call);
        QTest::keyClick(&w, Qt::Key_F11);
        WAIT(halted() && frame(0).function == "tick" && frame(1).function == "main");
        const quint32 here = frame(0).address;
        gdb.stepInstruction();
        WAIT(halted() && frame(0).address > here && frame(0).address <= here + 4);

        std::vector<GdbSession::Register> registers;
        gdb.registers([&](std::vector<GdbSession::Register> all) { registers = std::move(all); });
        WAIT(registers.size() >= 33);
        QStringList names;
        for (const auto &r : registers)
            names << r.name;
        std::printf("      %s\n", qPrintable(names.join(' ')));
        CHECK(names.contains("sp") && names.contains("pc") && names.contains("a0") && names.contains("s11") && names.contains("t6") && names.contains("mcause"));
        CHECK(CpuPanel::meaning("mcause", 5) == "load access fault" && CpuPanel::meaning("mcause", 0x80000007) == "timer interrupt");
        QTest::qWait(300);
        w.grab().save(shots + (esp ? "/esp.png" : "/riscv.png"));

        d.toggleBreakpoint(path, call);
        WAIT(gdb.breakpoints().empty());
        gdb.resume();
        WAIT(gdb.state() == State::Running);

        // What went wrong, and where.
        const uint32_t ask = probe::readVariables(argv[1]).at("g_ask").address;
        FaultDialog *const dialog = w.faultDialog();
        w.sampler().call([&](probe::Memory &m, probe::RunControl &) { m.write32(ask, 4); });
        WAIT(halted() && gdb.faulted() && dialog->isVisible());
        std::printf("%s\n      status: %s\n", qPrintable(dialog->text()), qPrintable(status()));
        const auto said = dialog->content();
        CHECK(said.what == (esp ? "Illegal instruction" : "Jump to where no code can run") && said.hint.contains("function pointer") && said.where.contains("no code of this program") && said.where.contains("called from main") && said.canShow);
        CHECK(status().contains(esp ? "illegal instruction" : "jump to where no code can run") && gdb.frames()[size_t(gdb.currentFrame())].function == "main");
        dialog->grab().save(shots + (esp ? "/esp-fault.png" : "/riscv-fault.png"));
        dialog->close();

        const QString core = shots + "/riscv.core";
        constexpr uint32_t kPart = 0x8000;
        const auto registers_ = [&] {
            std::vector<uint32_t> values;
            w.sampler().call([&](probe::Memory &, probe::RunControl &c) {
                for (uint8_t i = 0; i <= uint8_t(probe::RunControl::Csr::Mscratch); i++)
                    values.push_back(c.readRegister(i));
            });
            return values;
        };
        const auto ram = [&] {
            probe::Bytes data;
            w.sampler().call([&](probe::Memory &m, probe::RunControl &) { data = m.readBytes(ask & ~0xFFFFFu, kPart); });
            return data;
        };
        const auto stack = [&] {
            QStringList all;
            for (const auto &x : gdb.frames())
                all << QString("%1 %2:%3").arg(x.address, 0, 16).arg(x.function).arg(x.line);
            return all;
        };
        const auto liveRegisters = registers_();
        const auto liveRam = ram();
        const auto liveStack = stack();
        CHECK(liveRegisters[32] != 0 && !liveStack.isEmpty() && w.saveSnapshot(core));
        WAIT(!w.savingSnapshot());
        std::printf("      %lld KB, %s\n", static_cast<long long>(QFileInfo(core).size() / 1024), qPrintable(w.snapshotError()));
        CHECK(w.snapshotError().isEmpty() && registers_() == liveRegisters);
        dialog->close();
        gdb.resume(); // its handler goes on
        WAIT(gdb.state() == State::Running);
        const auto samples = w.history().end();
        WAIT(w.history().end() > samples + 10000); // the plot goes on
        QTest::keyClick(&w, Qt::Key_F5, Qt::ShiftModifier);
        w.stop();
        QTest::qWait(300);

        // The same again from the file, without the board.
        CHECK(w.openSnapshot(core));
        WAIT(w.status().state == probe::LiveSampler::State::Running && w.status().recorded && halted() && gdb.faulted() && dialog->isVisible());
        CHECK(registers_() == liveRegisters);
        CHECK(ram() == liveRam);
        std::printf("      live: %s\n      here: %s\n", qPrintable(liveStack.join(", ")), qPrintable(stack().join(", ")));
        CHECK(stack() == liveStack);
        for (size_t i = 0; i < liveRegisters.size(); i++)
            if (const uint32_t now = registers_()[i]; now != liveRegisters[i])
                std::printf("      register %zu: 0x%08x live, 0x%08x here\n", i, liveRegisters[i], now);
        std::printf("      %s\n", qPrintable(status()));
        CHECK(dialog->content().what == said.what && dialog->content().where == said.where && dialog->content().saved == said.saved);
        CHECK(status().contains(esp ? "fault: illegal instruction" : "fault: jump to where no code can run"));
        dialog->close();
        QProcess p; // it is a file for GDB, too
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start(GdbSession::findGdb(true), {"-nx", "-batch", argv[1], "-core", core, "-ex", "p/x $pc", "-ex", "p/x $ra", "-ex", "p g_ask", "-ex", "info symbol $ra"});
        p.waitForFinished(20000);
        const QString said_ = QString::fromUtf8(p.readAll());
        std::printf("%s\n", qPrintable(said_));
        CHECK(said_.contains(QString("$1 = 0x%1").arg(liveRegisters[32], 0, 16)) && said_.contains(QString("$2 = 0x%1").arg(liveRegisters[1], 0, 16)) && said_.contains("$3 = 4") && said_.contains("main"));
    } catch (const std::exception &e) {
        std::printf("FAIL  %s\n", e.what());
        failures++;
    }
    try {
        if (esp) {
            const auto c = probe::connect(at);
            c->core().reset(false);
            c->core().detach();
        } else {
            probe::CmsisDap link;
            probe::RiscvMemory::restartAs(link, 8'000'000, 0, 0);
        }
    } catch (const std::exception &e) {
        std::printf("FAIL  starting the program in flash: %s\n", e.what());
        failures++;
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
