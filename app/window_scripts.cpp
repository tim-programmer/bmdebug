// What a script can do with the window: see script_server.h.
#include "app/debugger.h"
#include "app/log_panel.h"
#include "app/main_window.h"
#include "app/script_server.h"
#include "app/terminal_panel.h"

#include <QAction>
#include <QComboBox>
#include <QFileInfo>
#include <QLabel>
#include <QSettings>
#include <QStatusBar>
#include <mutex>

using State = probe::LiveSampler::State;

struct MainWindow::Scripts final : ScriptWindow {
    static constexpr size_t kMost = 20'000'000; // numbers that wait to be fetched

    MainWindow &w;
    std::mutex mutex;
    std::vector<probe::LiveSampler::Batch> batches;
    size_t waiting = 0;
    std::vector<probe::TargetEvent> found;
    std::vector<probe::LiveSampler::SwoData::Write> writes;
    ScriptServer server{*this}; // last, as its thread uses all this

    explicit Scripts(MainWindow &window) : w(window) { }

    static void fail(const QString &text) { throw std::runtime_error(text.toStdString()); }

    probe::LiveSampler &sampler() override { return w.m_sampler; }

    std::vector<probe::LiveSampler::Batch> samples() override // from the script's thread
    {
        const std::lock_guard lock(mutex);
        waiting = 0;
        return std::exchange(batches, {});
    }
    void add(const probe::LiveSampler::Batch &batch)
    {
        const std::lock_guard lock(mutex);
        if (waiting + batch.rows.size() > kMost)
            return;
        waiting += batch.rows.size();
        batches.push_back(batch);
    }

    Opened open(const QString &elf) override
    {
        if (w.m_programming || w.m_capturing)
            fail(tr("the window is busy: %1").arg(w.m_state->text()));
        if (w.m_gdb && w.m_gdb->connected())
            fail(tr("another GDB is connected to the window through Serve GDB"));
        if (w.m_sampler.status().recorded) // a snapshot is no target
            w.stop();
        if (!w.leaveCopy())
            fail(tr("the window shows a snapshot, and its program could not be opened"));
        const QString path = elf.isEmpty() ? w.m_elfPath : QFileInfo(elf).absoluteFilePath();
        if (path.isEmpty())
            fail(tr("no program is open in the window, so say which ELF it is"));
        if (path != w.m_elfPath || QFileInfo(path).lastModified() != w.m_elfTime) {
            const bool other = path != w.m_elfPath;
            if (!w.openElf(path, true))
                fail(tr("cannot open %1. The window's log says why").arg(path));
            if (other)
                w.setProjectPath({});
        }
        w.m_scripted = true;
        // GDB would not understand what the script does to the core. It comes back in release().
        w.letGoOfGdb();
        const auto state = w.m_sampler.status().state;
        if (state != State::Running && state != State::Connecting) {
            w.start();
            if (w.m_sampler.status().state == State::Stopped)
                fail(w.statusBar()->currentMessage());
        }
        return {path, w.m_kind->currentData().toInt() == int(probe::Endpoint::Kind::GdbServer)};
    }

    void release() override
    {
        w.m_scripted = w.m_scriptText = w.m_scriptEvents = false;
        w.m_scriptTraced.clear();
        w.updateSwo(w.m_sampler.status());
        sample({});
        w.m_rtt.reset();
        w.m_attachTried = false;
    }

    void program(const std::optional<Chip> &chip, bool stopAtMain) override
    {
        if (w.m_programming)
            fail(tr("the window is programming already"));
        if (chip)
            w.setChip(*chip);
        w.m_programResult.reset();
        w.m_programError.clear();
        w.m_programAfter = stopAtMain ? probe::AfterProgram::StopAtMain : probe::AfterProgram::Run;
        w.program();
        w.m_programAfter.reset();
        if (!w.m_programming && !w.m_programResult && w.m_programError.isEmpty())
            w.m_programError = w.statusBar()->currentMessage();
    }

    std::optional<probe::ProgramResult> programmed(bool cancel) override
    {
        if (w.m_programming) {
            if (cancel)
                w.m_programming->progress.cancel = true;
            return std::nullopt;
        }
        if (!w.m_programResult)
            fail(w.m_programError.isEmpty() ? tr("it was not programmed") : w.m_programError);
        return w.m_programResult;
    }

    void sample(const std::vector<probe::Variable> &variables) override
    {
        w.collectSamples(); // to the very end
        if (!variables.empty()) {
            const std::lock_guard lock(mutex);
            batches.clear();
            waiting = 0;
        }
        w.m_scriptVariables = variables;
        w.applySelection();
    }

    std::vector<probe::TargetEvent> events() override // from the script's thread
    {
        const std::lock_guard lock(mutex);
        return std::exchange(found, {});
    }
    void add(const std::vector<probe::TargetEvent> &events)
    {
        const std::lock_guard lock(mutex);
        found.insert(found.end(), events.begin(), events.end());
        if (found.size() > kMost / 10)
            found = {probe::TargetEvent{.kind = probe::TargetEvent::Kind::Lost, .time = found.back().time}};
    }
    EventLog takeEvents(bool on) override
    {
        w.updateEvents(); // to the very end
        if (on)
            (void)events();
        w.m_scriptEvents = on;
        EventLog log;
        if (on) {
            log = w.m_eventLog;
            w.updateEvents();
        }
        return log;
    }

    std::vector<probe::LiveSampler::SwoData::Write> written() override // from the script's thread
    {
        const std::lock_guard lock(mutex);
        return std::exchange(writes, {});
    }
    void add(const std::vector<probe::LiveSampler::SwoData::Write> &all)
    {
        const std::lock_guard lock(mutex);
        if (writes.size() + all.size() < kMost / 4)
            writes.insert(writes.end(), all.begin(), all.end());
    }
    void traceWrites(const std::vector<probe::Variable> &variables) override
    {
        w.updateSwo(w.m_sampler.status()); // to the very end
        if (const size_t all = w.tracedWith(variables).size(); !variables.empty() && all > probe::SwoConfig::kMostTraced)
            fail(tr("the chip can only record writes to %1 variables at once, and the window plots some already").arg(probe::SwoConfig::kMostTraced));
        w.m_scriptTraced = variables;
        w.updateSwo(w.m_sampler.status());
    }

    void takeText(bool on) override { w.m_scriptText = on; }
    void showText(int channel, const probe::Bytes &text) override
    {
        if (w.m_terminal->channel() == channel)
            w.m_terminal->append(text, w.m_history.empty() ? 0 : w.m_history.time(w.m_history.end() - 1));
    }

    void plot(const QString &name, bool on) override
    {
        QString error;
        if (!w.setPlotted(name, on, &error) && on)
            fail(error.isEmpty() ? tr("\"%1\" cannot be plotted. It has to be a number, and there is only room for so many").arg(name) : error);
    }
};

void MainWindow::setUpScripts()
{
    m_scripts = std::make_shared<Scripts>(*this);
    m_scriptNote = new QLabel(tr("A script is in control"));
    m_scriptNote->setObjectName(QStringLiteral("scriptNote"));
    m_scriptNote->hide();
    statusBar()->addPermanentWidget(m_scriptNote);
    connect(&m_scripts->server, &ScriptServer::connectedChanged, this, [this](bool on) {
        m_scriptNote->setVisible(on);
        m_log->add(on ? tr("A script has connected") : tr("The script has ended"));
    });
    m_allowScripts = new QAction(tr("Allow scripts"), this);
    m_allowScripts->setObjectName(QStringLiteral("allowScripts"));
    m_allowScripts->setCheckable(true);
    m_allowScripts->setToolTip(tr("Lets Python scripts that you run on this computer control this window, and with it the target"));
    connect(m_allowScripts, &QAction::triggered, this, [this](bool on) {
        // Only what the user has chosen, and not that another window was first.
        if (allowScripts(on) == on)
            QSettings().setValue(QStringLiteral("allowScripts"), on);
    });
    if (QSettings().value(QStringLiteral("allowScripts"), false).toBool())
        allowScripts(true);
}

bool MainWindow::allowScripts(bool on)
{
    auto &server = m_scripts->server;
    if (on != server.listening()) {
        try {
            on ? server.listen() : server.close();
            m_log->add(on ? tr("Scripts can control this window, through %1").arg(server.address()) : tr("Scripts cannot control this window any more"));
        } catch (const std::exception &e) {
            const QString text = tr("Scripts cannot control this window: %1").arg(QString::fromUtf8(e.what()));
            statusBar()->showMessage(text, 10000);
        }
    }
    m_allowScripts->setChecked(server.listening());
    return server.listening();
}

void MainWindow::endScripts() { m_scripts.reset(); }

void MainWindow::giveSamples(const probe::LiveSampler::Batch &batch)
{
    if (!m_scriptVariables.empty() && m_scripts)
        m_scripts->add(batch);
}

void MainWindow::giveWrites(const std::vector<probe::LiveSampler::SwoData::Write> &writes)
{
    if (!m_scriptTraced.empty() && m_scripts && !writes.empty())
        m_scripts->add(writes);
}

void MainWindow::giveEvents(const std::vector<probe::TargetEvent> &events)
{
    if (m_scripts && !events.empty())
        m_scripts->add(events);
}

// A halted core stays halted.
void MainWindow::letGoOfGdb()
{
    if (m_ownGdb)
        m_ownGdb->leaveHalted();
    m_ownGdb.reset();
    m_debugger->gdb().disconnected();
}
