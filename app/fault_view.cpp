// The window's part in explaining a fault: when to show the dialog, and what is in it.
#include "app/debugger.h"
#include "app/fault_dialog.h"
#include "app/log_panel.h"
#include "app/main_window.h"
#include "app/task_panel.h"
#include "probe/rtos.h"

#include <QAction>
#include <QCheckBox>
#include <QFileInfo>
#include <QSettings>

using State = probe::LiveSampler::State;

static QString hex(uint32_t v) { return QStringLiteral("0x%1").arg(v, 8, 16, QLatin1Char('0')); }

static QString exceptionName(uint32_t number)
{
    static const char *const names[] = {"HardFault", "MemManage", "BusFault", "UsageFault", "SecureFault"};
    return number >= 3 && number <= 7 ? QLatin1String(names[number - 3]) : number ? FaultDialog::tr("exception %1").arg(number) : FaultDialog::tr("no exception");
}

static QString hintFor(const probe::FaultRegisters &r)
{
    const auto bit = [&](int n) { return (r.cfsr >> n & 1) != 0; };
    if (bit(20) || bit(4) || bit(12))
        return FaultDialog::tr("Give that stack more room, or look for large local variables and deep calls. The saved registers are not to be trusted.");
    if (bit(10))
        return FaultDialog::tr("Writes wait in a buffer, so the address is lost. On a Cortex-M3 or M4, setting DISDEFWBUF (bit 1 of 0xE000E008) at the start of the program makes this fault exact, to find it.");
    if (bit(19))
        return FaultDialog::tr("The FPU is switched on in SystemInit(), through CPACR. Floating point before that, or in a program built for another core, does this.");
    if (bit(17) || bit(0) || bit(8))
        return FaultDialog::tr("Often a function pointer that is null, not set yet or overwritten, or a return address that was overwritten on the stack. LR tells where it came from.");
    if (bit(16))
        return FaultDialog::tr("Also what comes of running into data, or of code for another core.");
    return {};
}

static QString riscvWhat(const probe::FaultReport::RiscvFault &f, const std::vector<GdbSession::Frame> &frames)
{
    for (size_t i = 0; i < frames.size() && i < 4; i++) // an instruction that does not exist is how this ends
        if (const QString &name = frames[i].function; name == QLatin1String("abort") || name == QLatin1String("__assert_func") || name == QLatin1String("panic_abort"))
            return FaultDialog::tr("the program gave up by itself, with abort() or a failed assert");
    return QString::fromStdString(probe::describeFault(f));
}

static QString jumpHint() { return FaultDialog::tr("Often a function pointer that is null, not set yet or overwritten, or a return address that was overwritten on the stack. RA tells where it came from."); }

static QString hintFor(const probe::FaultReport::RiscvFault &f)
{
    if (f.cause <= 1 || f.cause == 12)
        return jumpHint();
    if (f.cause == 2)
        return FaultDialog::tr("Also what comes of running into data, of code for another core, or of __builtin_trap(), which compilers put where code should never get.");
    if (f.address && *f.address < 0x1000)
        return FaultDialog::tr("An address this low usually comes from a null pointer.");
    return {};
}

void MainWindow::setUpFaults()
{
    m_faultDialog = new FaultDialog(this);
    m_faultDialog->always()->setChecked(QSettings().value(QStringLiteral("showFaults"), true).toBool());
    connect(m_faultDialog->always(), &QCheckBox::toggled, this, [](bool on) { QSettings().setValue(QStringLiteral("showFaults"), on); });
    connect(m_faultDialog, &FaultDialog::halt, this, [this] {
        if (m_sampler.status().core != probe::RunControl::State::Halted)
            toggleHalt();
    });
    connect(m_faultDialog, &FaultDialog::saveSnapshot, this, &MainWindow::askSaveSnapshot);
    connect(m_faultDialog, &FaultDialog::showCode, this, [this] {
        if (m_faultPlace.line > 0)
            m_debugger->showPlace(m_faultPlace.file, m_faultPlace.line, {});
    });
    m_explainFault = new QAction(tr("Explain the fault…"), this);
    m_explainFault->setObjectName(QStringLiteral("explainFault"));
    m_explainFault->setEnabled(false);
    connect(m_explainFault, &QAction::triggered, this, [this] {
        m_faultWanted = true;
        m_faultKey.clear();
    });
}

// Called several times a second.
void MainWindow::updateFault(const probe::LiveSampler::Status &status)
{
    auto &gdb = m_debugger->gdb();
    const bool connected = status.state == State::Running && !m_programming;
    const bool halted = connected && status.core == probe::RunControl::State::Halted;
    const bool passing = halted && gdb.state() == GdbSession::State::Running; // only to look at a condition
    if (passing)
        return;
    const bool withGdb = halted && gdb.state() == GdbSession::State::Halted;
    const bool fault = connected && ((!status.riscv && !m_fault.isEmpty()) || (halted ? withGdb ? gdb.faulted() : status.haltReason == probe::RunControl::Reason::Fault
                                                                   : status.core == probe::RunControl::State::LockedUp));
    m_explainFault->setEnabled(fault);
    if (!fault) {
        if (std::exchange(m_faultSince, {}).isValid() && m_faultDialog->isVisible())
            m_faultDialog->setOld();
        m_faultKey.clear();
        m_faultWanted = false;
        m_faultRead = {};
        if (!std::exchange(m_riscvFault, {}).isEmpty())
            m_fault.clear();
        return;
    }
    if (!m_faultSince.isValid()) {
        m_faultSince.start();
        m_taskRoundsBefore = m_taskRounds;
        m_faultWanted = m_faultDialog->always()->isChecked() && !m_scripted;
    }
    // Once GDB has the call stack. And a handler that puts things right is nobody's business.
    if (!halted ? m_faultSince.elapsed() < 400 : gdb.state() == GdbSession::State::Connecting || (withGdb && gdb.frames().empty()))
        return;
    // Nor before the tasks are those of now. One round of reading them may have been under way.
    if (halted && m_rtos && m_rtos->started() && m_tasks->isVisible() && m_taskRounds - m_taskRoundsBefore < 2 && m_faultSince.elapsed() < 1500)
        return;
    if (!m_faultWanted && !m_faultDialog->isVisible() && !(status.riscv && m_riscvFault.isEmpty())) // the status bar shows it too
        return;
    const QString key = QStringLiteral("%1 %2 %3 %4").arg(halted).arg(halted ? status.pc : 0).arg(withGdb).arg(int(status.core));
    if (key != m_faultKey && !m_faultRead.valid()) {
        m_faultKey = key;
        m_faultReport = std::make_shared<probe::FaultReport>();
        try {
            m_faultRead = m_sampler.post([report = m_faultReport](probe::Memory &m, probe::RunControl &c) { *report = probe::readFaultReport(m, c); });
        } catch (const std::exception &) { // it is about to stop
        }
    }
    if (!m_faultRead.valid() || m_faultRead.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    try {
        m_faultRead.get();
        if (m_faultReport->riscvFault)
            m_fault = m_riscvFault = riscvWhat(*m_faultReport->riscvFault, gdb.frames());
        if (!m_faultWanted && !m_faultDialog->isVisible())
            return;
        m_faultWanted = false;
        showFault(*m_faultReport, withGdb, status.core == probe::RunControl::State::LockedUp);
    } catch (const std::exception &) { // the status bar says what is wrong with the connection
    }
}

void MainWindow::showFault(const probe::FaultReport &report, bool withGdb, bool lockedUp)
{
    auto &gdb = m_debugger->gdb();
    const auto &r = report.registers;
    const uint32_t active = r.icsr & 0x1FF;
    FaultDialog::Content c;
    c.what = report.small ? tr("Hard fault") : QString::fromStdString(probe::describeFault(r));
    c.what[0] = c.what[0].toUpper();
    c.hint = report.small ? tr("This kind of core does not say why. Usual causes are an unaligned access, no memory at the address used, or a jump to a wrong address.") : hintFor(r);
    c.canHalt = !report.halted;
    if (lockedUp)
        c.note = tr("The core has locked up: another fault happened inside the handler. Only a reset gets it going again.");
    else if (!report.halted)
        c.note = tr("The core still runs, in its fault handler. What it was doing before can be read once it is halted.");

    if (const auto &f = report.riscvFault) {
        c.what = riscvWhat(*f, gdb.frames());
        c.what[0] = c.what[0].toUpper();
        c.hint = c.what.contains(QLatin1String("abort()")) ? QString() : hintFor(*f);
        c.faults.push_back({QStringLiteral("mcause"), hex(f->cause), QString::fromStdString(probe::riscvCause(f->cause))});
        c.faults.push_back({QStringLiteral("mtval"), hex(f->value), f->value ? f->cause == 2 ? tr("the instruction") : tr("the address") : tr("not all cores tell more here")});
        if (f->address && !f->value)
            c.faults.push_back({tr("address"), hex(*f->address), tr("of the access, by the instruction and its registers")});
        c.faults.push_back({QStringLiteral("mstatus"), hex(f->status), f->status >> 7 & 1 ? tr("interrupts were on") : tr("interrupts were off, as in a handler or a critical section")});
    } else {
        c.faults.push_back({QStringLiteral("ICSR"), hex(r.icsr), tr("in %1").arg(exceptionName(active))});
    }
    if (!report.small && !report.riscv) {
        const auto add = [&](const char *name, uint32_t value) {
            c.faults.push_back({QLatin1String(name), hex(value), {}});
            for (const auto &b : probe::faultBits(name, value))
                c.faults.push_back({QString::fromStdString(b.name), {}, QString::fromStdString(b.meaning), true});
        };
        add("CFSR", r.cfsr);
        add("HFSR", r.hfsr);
        c.faults.push_back({QStringLiteral("MMFAR"), hex(r.mmfar), r.cfsr >> 7 & 1 ? tr("the address of the access") : tr("not valid")});
        c.faults.push_back({QStringLiteral("BFAR"), hex(r.bfar), r.cfsr >> 15 & 1 ? tr("the address of the access") : tr("not valid")});
        if (report.afsr)
            c.faults.push_back({QStringLiteral("AFSR"), hex(report.afsr), tr("defined by the chip's maker")});
        if (r.sfsr) {
            add("SFSR", r.sfsr);
            c.faults.push_back({QStringLiteral("SFAR"), hex(report.sfar), r.sfsr >> 6 & 1 ? tr("the address of the access") : tr("not valid")});
        }
    }

    m_faultPlace = {};
    const auto nameOfCode = [this](uint32_t address) {
        const auto at = placeOf(address);
        return at.function.isEmpty() ? QString() : at.line > 0 ? QStringLiteral("%1 (%2:%3)").arg(at.function, PathMap::fileName(at.file)).arg(at.line) : at.function;
    };
    if (report.frame) {
        static const char *const names[] = {"PC", "LR", "R0", "R1", "R2", "R3", "R12", "xPSR"};
        static constexpr int order[] = {6, 5, 0, 1, 2, 3, 4, 7};
        for (int i = 0; i < 8; i++) {
            const uint32_t v = report.frame->words[size_t(order[i])];
            c.saved.push_back({QLatin1String(names[i]), hex(v), i < 2 ? nameOfCode((v & ~1u) - (i == 1 ? 2 : 0)) : QString()}); // a return address is behind the call
        }
        c.saved.insert(c.saved.begin() + 2, {QStringLiteral("SP"), hex(report.frame->sp), report.lr & 4 ? tr("the process stack (PSP)") : tr("the main stack (MSP)")});
        m_faultPlace = placeOf(report.frame->words[6] & ~1u);
        c.where = tr("At %1").arg(nameOfCode(report.frame->words[6] & ~1u));
        if (m_faultPlace.function.isEmpty())
            c.where = tr("At %1, which is no code of this program").arg(hex(report.frame->words[6]));
    }
    if (const auto &f = report.riscvFault) {
        static const char *const names[] = {"zero", "RA", "SP", "GP", "TP", "T0", "T1", "T2", "S0", "S1", "A0", "A1", "A2", "A3", "A4", "A5",
                                            "A6", "A7", "S2", "S3", "S4", "S5", "S6", "S7", "S8", "S9", "S10", "S11", "T3", "T4", "T5", "T6"};
        const auto &x = f->registers;
        c.saved.push_back({QStringLiteral("PC"), hex(x[32]), nameOfCode(x[32])});
        c.saved.push_back({QStringLiteral("RA"), hex(x[1]), nameOfCode(x[1] - 2)}); // behind the call
        for (size_t i = 2; i < 32; i++)
            c.saved.push_back({QLatin1String(names[i]), hex(x[i]), {}});
        m_faultPlace = placeOf(x[32]);
        c.where = m_faultPlace.function.isEmpty() ? tr("At %1, which is no code of this program").arg(hex(x[32])) : tr("At %1").arg(nameOfCode(x[32]));
        // The same that the source view shows, such as what called abort().
        if (const int shown = gdb.currentFrame(); withGdb && shown > 0 && size_t(shown) < gdb.frames().size())
            if (const auto &at = gdb.frames()[size_t(shown)]; at.line > 0) {
                m_faultPlace = {at.function, gdb.nameInElf(at.file), at.line};
                c.where += tr(", called from %1 (%2:%3)").arg(at.function, QFileInfo(at.file).fileName()).arg(at.line);
            }
        if (m_faultPlace.function.isEmpty()) // it jumped into nowhere, where GDB cannot always go on from
            if (const auto from = placeOf(x[1] - 2); from.line > 0) {
                m_faultPlace = from;
                c.where += tr(", called from %1").arg(nameOfCode(x[1] - 2));
            }
        if (f->cause == 2 && placeOf(x[32]).function.isEmpty()) // some chips just read something where there is nothing
            c.hint = jumpHint();
    }
    if (report.halted && m_rtos && m_taskRounds - m_taskRoundsBefore >= 2 && m_rtos->started() && m_rtos->doubt().empty())
        for (const auto &t : m_rtos->tasks())
            if (t.state == probe::RtosTask::State::Running)
                c.where += (c.where.isEmpty() ? QString() : QStringLiteral(", ")) + tr("in the task %1").arg(QString::fromUtf8(t.name));

    int before = -1; // the handler
    if (withGdb) {
        const auto &frames = gdb.frames();
        for (size_t i = 0; i < frames.size(); i++) {
            const auto &f = frames[i];
            if (f.function == QLatin1String("<signal handler called>") && before < 0)
                before = int(i) + 1;
            c.stack.push_back({f.function.isEmpty() ? tr("unknown") : f.function, hex(f.address),
                               f.file.isEmpty() ? QString() : QStringLiteral("%1:%2").arg(QFileInfo(f.file).fileName()).arg(f.line)});
        }
        if (before >= int(frames.size()))
            before = -1;
    }
    // Where the first of our own code is, as it may have jumped into nowhere.
    if (before > 0 && m_faultPlace.line == 0)
        for (size_t i = size_t(before); i < gdb.frames().size(); i++)
            if (const auto &f = gdb.frames()[i]; f.line > 0) {
                m_faultPlace = {f.function, gdb.nameInElf(f.file), f.line};
                if (c.where.isEmpty() || int(i) > before)
                    c.where += (c.where.isEmpty() ? tr("At %1 (%2:%3)") : tr(", called from %1 (%2:%3)")).arg(f.function, QFileInfo(f.file).fileName()).arg(f.line);
                break;
            }
    c.canShow = m_faultPlace.line > 0;
    m_log->add(tr("Fault: %1").arg(QStringList{c.what, c.where}.join(QStringLiteral(". "))), true);
    if (report.halted && !report.frame && before < 0 && !report.riscvFault)
        c.note = tr("What the core was doing before is not known: the saved registers are gone, or the handler has moved on.");
    m_faultDialog->show(c);
    if (before > 0 && !report.frame) // the handler has used the stack since, and GDB knows how
        gdb.registers([this, c, key = m_faultKey](const std::vector<GdbSession::Register> &all) {
            if (key != m_faultKey || !m_faultDialog->isVisible())
                return;
            auto more = c;
            for (const auto &reg : all)
                if (static const QStringList wanted{"pc", "lr", "sp", "r0", "r1", "r2", "r3", "r12"}; wanted.contains(reg.name))
                    more.saved.push_back({reg.name.toUpper(), reg.value, reg.symbol});
            m_faultDialog->show(more);
        }, before);
}
