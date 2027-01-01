// The part of the window that saves what a halted target holds, and opens it again later.
#include "app/debugger.h"
#include "app/event_panel.h"
#include "app/log_panel.h"
#include "app/main_window.h"
#include "app/path_map.h"
#include "app/plot_widget.h"

#include <QCryptographicHash>
#include <QDirIterator>
#include <QDockWidget>
#include <QStandardPaths>
#include <QtEndian>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QStatusBar>

using State = probe::LiveSampler::State;

QByteArray MainWindow::hashOf(const QString &path)
{
    QFile file(path);
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return file.open(QIODevice::ReadOnly) && hash.addData(&file) ? hash.result().toHex() : QByteArray();
}

namespace {

constexpr qint64 kMostElf = 512 << 20;

// Copies what is remembered about one ELF to another.
void inheritSettings(const QString &from, const QString &to)
{
    QSettings settings;
    for (const char *name : {"chips", "watched", "hexadecimal"}) {
        auto all = settings.value(QLatin1String(name)).toMap();
        if (!all.contains(from) || all.contains(to))
            continue;
        all[to] = QVariant(all[from]);
        settings.setValue(QLatin1String(name), all);
    }
    auto rules = PathMap::load();
    const bool known = std::any_of(rules.begin(), rules.end(), [&](const auto &r) { return r.elf == to; });
    const size_t count = known ? 0 : rules.size();
    for (size_t i = 0; i < count; i++)
        if (rules[i].elf == from) {
            auto rule = rules[i];
            rule.elf = to;
            rules.push_back(rule);
        }
    if (rules.size() > count && !known)
        PathMap::save(rules);
}

} // namespace

QString MainWindow::unpackElf(const probe::CoreFile::Elf &program)
{
    // The file may come from someone else, so nothing in it may decide where this ends up.
    const QString hash = QString::fromStdString(program.hash);
    static const QRegularExpression isHash(QStringLiteral("^[0-9a-f]{64}$"));
    QString name = QString::fromStdString(program.path).section(QRegularExpression(QStringLiteral("[/\\\\]")), -1);
    if (program.copy.size() < 5 || !isHash.match(hash).hasMatch())
        return {};
    if (name.isEmpty() || name.startsWith(QLatin1Char('.')))
        name = QStringLiteral("program.elf");
    const QString all = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/snapshots"), folder = all + QLatin1Char('/') + hash,
                  path = folder + QLatin1Char('/') + name;
    if (hashOf(path) == hash.toLatin1())
        return path;
    if (qFromBigEndian<quint32>(program.copy.data()) > kMostElf) // the size that it will have
        return {};
    const QByteArray elf = qUncompress(program.copy.data(), qsizetype(program.copy.size()));
    if (QCryptographicHash::hash(elf, QCryptographicHash::Sha256).toHex() != hash.toLatin1())
        return {};
    for (QDirIterator old(all, QDir::Dirs | QDir::NoDotAndDotDot); old.hasNext();) // these can be unpacked again
        if (old.next(); isHash.match(old.fileName()).hasMatch() && old.fileInfo().lastModified().daysTo(QDateTime::currentDateTime()) > 30)
            QDir(old.filePath()).removeRecursively();
    QSaveFile out(path);
    if (!QDir().mkpath(folder) || !QFile::setPermissions(folder, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner) ||
        !out.open(QIODevice::WriteOnly) || out.write(elf) != elf.size() || !out.commit())
        return {};
    if (QFile file(path); program.built > 0 && file.open(QIODevice::ReadWrite)) // tells if the sources are newer
        file.setFileTime(QDateTime::fromSecsSinceEpoch(program.built), QFileDevice::FileModificationTime);
    return path;
}

bool MainWindow::leaveCopy()
{
    if (m_elfOrigin.isEmpty() || !QFileInfo::exists(m_elfOrigin))
        return true;
    return openElf(QString(m_elfOrigin)); // which clears it
}

void MainWindow::askSaveSnapshot()
{
    QSettings settings;
    QFileDialog dialog(this, tr("Save a snapshot"), settings.value(QStringLiteral("snapshotFolder"), QDir::homePath()).toString(),
                       tr("Snapshots (*.core);;All files (*)"));
    dialog.setAcceptMode(QFileDialog::AcceptSave);
    dialog.setDefaultSuffix(QStringLiteral("core"));
    dialog.selectFile(QStringLiteral("%1-%2.core").arg(QFileInfo(m_elfPath).completeBaseName(),
                                                     QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))));
    if (dialog.exec() == QDialog::Accepted && !dialog.selectedFiles().isEmpty())
        saveSnapshot(dialog.selectedFiles().first());
}

bool MainWindow::saveSnapshot(const QString &path)
{
    const auto status = m_sampler.status();
    if (m_capturing || m_programming || refuseInSnapshot())
        return false;
    if (status.state != State::Running || status.recorded || status.core != probe::RunControl::State::Halted) {
        statusBar()->showMessage(tr("Halt the core first (F8) to save a snapshot."), 8000);
        return false;
    }
    m_snapshotError.clear();
    auto c = std::make_shared<Capturing>();
    c->path = path;
    c->segments = m_program.segments;
    for (const auto &o : m_others)
        c->segments.insert(c->segments.end(), o->program.segments.begin(), o->program.segments.end());
    c->programs.push_back({m_elfPath.toStdString(), m_elfHash.toStdString(), m_elfTime.toSecsSinceEpoch()});
    for (const auto &o : m_others)
        c->programs.push_back({o->path.toStdString(), o->hash.toStdString(), o->time.toSecsSinceEpoch()});
    if (m_rtos)
        for (const auto &t : m_rtos->tasks())
            c->tasks.push_back(t.id);
    // Nothing is sampled while the core is halted, so this ends there.
    const bool events = !m_eventDock->isHidden() && !m_eventLog.runs().empty();
    double end = events ? m_eventLog.end() : 0;
    const bool profile = !m_profileDock->isHidden();
    for (const auto *h : {&m_history, &m_streamHistory, &m_taskHistory, &m_codeHistory})
        if (!h->empty() && !h->variables().empty())
            end = std::max(end, h->time(h->end() - 1));
    for (const auto &h : m_writes)
        if (!h.empty())
            end = std::max(end, h.time(h.end() - 1));
    const double from = end - Recording::kSeconds;
    Recording recording;
    recording.samples = {m_history, from};
    if (!recording.samples.variables.empty())
        recording.slots_ = m_slots;
    recording.stream = {m_streamHistory, from};
    recording.tasks = {m_taskHistory, from};
    for (size_t i = 0; i < m_traced.size(); i++)
        if (Recording::Table t(m_writes[i], from); !t.rows.empty()) {
            recording.writes.push_back(std::move(t));
            recording.writeSlots.push_back(m_writeSlots[i]);
        }
    recording.resets = m_plot->resets();
    if (profile) {
        m_profile.take(m_codeHistory);
        recording.code = {m_codeHistory, from};
        recording.counts = m_profile.counts();
    }
    if (events) {
        recording.events = m_eventLog;
        recording.events.forgetBefore(from);
    }
    if (!recording.empty())
        c->recording = std::move(recording);
    c->connection = status.connection;
    const auto ofChip = registerChip();
    QStringList kept, risky;
    std::shared_ptr<const RegisterMap> map;
    if (ofChip) {
        c->chip = ofChip->name;
        kept = keptRegisters(c->chip);
        risky = riskyRegisters(c->chip);
        if (m_registersOf == ofChip) // or else it is read first
            map = m_registers->model()->sharedMap();
        if (map)
            risky = m_registers->model()->risky();
    }
    const auto describe = [ofChip, kept, map, risky, byHand = m_registers->model()->polledByHand()] {
        return kept.isEmpty() ? std::vector<probe::RegisterGroup>() : RegisterModel::groups(map ? *map : readRegisterMap(registerDescription(*ofChip)), kept, risky, byHand);
    };
    try {
        m_captured = m_sampler.post([c, describe](probe::Memory &memory, probe::RunControl &core) {
            try {
                c->registers = describe();
            } catch (const std::exception &e) {
                c->noRegisters = QString::fromLocal8Bit(e.what());
            }
            c->result = probe::capture(memory, core, c->segments, c->progress);
            if (const auto last = std::exchange(c->recording, {})) {
                const QByteArray packed = last->pack();
                c->result.recording.assign(packed.begin(), packed.end());
            }
            for (auto &p : c->programs) {
                const QString elf = QString::fromStdString(p.path);
                QFile file(elf);
                QByteArray content;
                if (file.open(QIODevice::ReadOnly) && file.size() <= kMostElf)
                    content = file.readAll();
                // Not if it was built again since it was opened here.
                if (content.isEmpty() || QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex().toStdString() != p.hash) {
                    c->without << QFileInfo(elf).fileName();
                    continue;
                }
                const QByteArray packed = qCompress(content);
                p.copy.assign(packed.begin(), packed.end());
            }
            try { // last, as one that hangs the chip must not cost the rest
                c->unreadable = probe::captureRegisters(memory, c->registers, c->result, c->progress);
            } catch (const probe::BusStuck &) {
                if (const int group = c->progress.group; group >= 0)
                    c->hung = QString::fromStdString(c->registers[size_t(group)].name);
                throw; // nothing more can be read
            }
        });
    } catch (const std::exception &e) {
        m_snapshotError = QString::fromLocal8Bit(e.what());
        statusBar()->showMessage(tr("No snapshot: %1").arg(m_snapshotError), 15000);
        return false;
    }
    QSettings().setValue(QStringLiteral("snapshotFolder"), QFileInfo(path).absolutePath());
    statusBar()->clearMessage(); // it would hide the progress
    m_capturing = std::move(c);
    showStatus(status);
    return true;
}

void MainWindow::checkCapture()
{
    if (!m_capturing || m_captured.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    const auto c = std::exchange(m_capturing, {});
    try {
        try {
            m_captured.get();
        } catch (const std::exception &) {
            if (c->hung.isEmpty())
                throw;
        }
        c->result.programs = c->programs;
        c->result.tasks = c->tasks;
        c->result.connection = c->connection;
        c->result.taken = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")).toStdString();
        const probe::Bytes bytes = probe::writeCoreFile(c->result);
        QSaveFile out(c->path);
        // RAM can hold secrets, so this is for the user alone.
        if (!out.open(QIODevice::WriteOnly) || !out.setPermissions(QFile::ReadOwner | QFile::WriteOwner) ||
            out.write(reinterpret_cast<const char *>(bytes.data()), qint64(bytes.size())) != qint64(bytes.size()) || !out.commit())
            throw std::runtime_error(tr("could not write %1: %2").arg(c->path, out.errorString()).toLocal8Bit().toStdString());
        const QString saved = tr("Saved %L1 KB to %2").arg((bytes.size() + 1023) / 1024).arg(QDir::toNativeSeparators(c->path));
        QStringList problems;
        if (!c->without.isEmpty())
            problems << tr("without %1, which was changed since it was opened. Keep the version that is in the target").arg(c->without.join(QStringLiteral(", ")));
        if (!c->hung.isEmpty())
            problems << tr("reading %1 hung the chip, so its registers and those after it are missing").arg(c->hung);
        if (!c->noRegisters.isEmpty())
            problems << tr("there are no peripheral registers: %1").arg(c->noRegisters);
        if (c->unreadable)
            problems << tr("%Ln peripheral register(s) could not be read. Their clocks may be off", nullptr, int(c->unreadable));
        if (!problems.isEmpty())
            statusBar()->showMessage(tr("%1, but %2").arg(saved, problems.join(QStringLiteral("; "))), 20000);
        else
            statusBar()->showMessage(tr("%1. It holds the program and all of the target's RAM, which can include keys and passwords").arg(saved), 20000);
    } catch (const std::exception &e) {
        m_snapshotError = QString::fromLocal8Bit(e.what());
        statusBar()->showMessage(tr("No snapshot: %1").arg(m_snapshotError), 15000);
    }
}

void MainWindow::askOpenSnapshot()
{
    const QString path = QFileDialog::getOpenFileName(this, tr("Open a snapshot"), QSettings().value(QStringLiteral("snapshotFolder"), QDir::homePath()).toString(),
                                                      tr("Snapshots (*.core);;All files (*)"));
    if (!path.isEmpty() && askStop())
        openSnapshot(path);
}

bool MainWindow::openSnapshot(const QString &path)
{
    m_snapshotError.clear();
    probe::CoreFile file;
    try {
        file = probe::readCoreFile(path.toStdString());
    } catch (const std::exception &e) {
        m_snapshotError = QString::fromLocal8Bit(e.what());
        m_log->add(tr("Cannot open the snapshot: %1").arg(m_snapshotError), true);
        QMessageBox::warning(this, tr("Cannot open the snapshot"), m_snapshotError);
        return false;
    }
    // Its programs have to be open: the user's own if they are still the same, or else the copies.
    QStringList copied;
    std::vector<QString> paths;
    for (const auto &p : file.programs) {
        QString at = QString::fromStdString(p.path);
        if (!p.hash.empty() && hashOf(at).toStdString() != p.hash)
            if (const QString copy = unpackElf(p); !copy.isEmpty()) {
                copied << QFileInfo(at).fileName();
                at = copy;
            }
        paths.push_back(at);
    }
    // What is remembered about the user's own ELF must not get mixed with copies.
    if (!copied.isEmpty() && paths[0] == QString::fromStdString(file.programs[0].path)) {
        if (const QString copy = unpackElf(file.programs[0]); !copy.isEmpty()) {
            paths[0] = copy;
        } else {
            copied.clear();
            for (size_t i = 0; i < paths.size(); i++)
                paths[i] = QString::fromStdString(file.programs[i].path);
        }
    }
    const QString origin = !paths.empty() && paths[0] != QString::fromStdString(file.programs[0].path) ? QString::fromStdString(file.programs[0].path) : QString();
    if (!origin.isEmpty()) {
        QStringList rest;
        for (size_t i = 0; i < paths.size(); i++) {
            inheritSettings(QString::fromStdString(file.programs[i].path), paths[i]);
            if (i > 0)
                rest << paths[i];
        }
        QSettings settings;
        auto all = settings.value(QStringLiteral("programs")).toMap();
        all[paths[0]] = rest;
        settings.setValue(QStringLiteral("programs"), all);
    }
    QStringList changed;
    const QString wanted = paths.empty() ? (m_elfOrigin.isEmpty() ? m_elfPath : m_elfOrigin) : paths[0];
    QString elf = wanted;
    if (elf.isEmpty() || !QFileInfo::exists(elf)) {
        elf = askElf(wanted.isEmpty() ? tr("Which program is this snapshot of?")
                                      : tr("%1 is not there any more. Open the program of this snapshot").arg(wanted));
        if (elf.isEmpty())
            return false;
    }
    if ((QFileInfo(elf).absoluteFilePath() != m_elfPath || QFileInfo(elf).lastModified() != m_elfTime ||
         (!origin.isEmpty() && !std::equal(paths.begin(), paths.end(), programs().begin(), programs().end()))) && !openElf(elf))
        return false;
    m_elfOrigin = origin;
    if (!origin.isEmpty())
        setWindowTitle(tr("%1, from the snapshot – bmdebug").arg(QFileInfo(m_elfPath).fileName()));
    if (!file.programs.empty() && !file.programs[0].hash.empty() && file.programs[0].hash != m_elfHash.toStdString())
        changed << nameOf(m_elfPath);
    QStringList gone;
    for (size_t i = 1; i < file.programs.size(); i++) {
        const QString other = paths[i];
        const auto it = std::find_if(m_others.begin(), m_others.end(), [&](const auto &o) { return o->path == other; });
        const bool current = it != m_others.end() && (*it)->time == QFileInfo(other).lastModified();
        if (!current && !addProgram(other, true))
            gone << other;
        else if (!file.programs[i].hash.empty() && hashOf(other).toStdString() != file.programs[i].hash)
            changed << nameOf(other);
    }

    stop();
    QSettings().setValue(QStringLiteral("snapshotFolder"), QFileInfo(path).absolutePath());
    m_snapshotChanged = changed;
    probe::LiveSampler::Config config;
    config.endpoint.kind = probe::Endpoint::Kind::File;
    config.endpoint.path = path.toStdString();
    begin(std::move(config));
    if (m_rtos)
        m_rtos->expect(file.tasks);
    bool damaged = false;
    if (!file.recording.empty()) {
        auto recording = Recording::unpack(QByteArray(reinterpret_cast<const char *>(file.recording.data()), qsizetype(file.recording.size())));
        damaged = !recording;
        if (recording)
            showRecording(std::move(*recording));
    }
    showSource(true); // to see where it was
    statusBar()->clearMessage(); // what it says is about something else
    if (damaged)
        statusBar()->showMessage(tr("The plot in this snapshot is damaged, or from a newer version"), 15000);
    else if (!gone.isEmpty())
        statusBar()->showMessage(tr("Not found: %1").arg(gone.join(QStringLiteral(", "))), 15000);
    else if (!copied.isEmpty())
        statusBar()->showMessage(tr("%1 is not the same any more, so the copy in the snapshot is used").arg(copied.join(QStringLiteral(", "))), 15000);
    return true;
}

void MainWindow::showRecording(Recording recording)
{
    m_ownPlotted.clear();
    for (const auto &v : m_selected)
        m_ownPlotted << QString::fromStdString(v.name);
    m_ownTraced = tracedNames();
    clearTraced();
    m_recording = std::move(recording);
    m_eventLog = std::exchange(m_recording->events, {});
    m_selected = m_recording->samples.variables;
    m_slots = m_recording->slots_;
    m_streamAll.clear();
    m_streamExpressions.clear();
    m_streamSlots.clear();
    m_streamHistory.setVariables({});
    m_profile.restore(m_recording->counts, m_recording->code.rows.size() / 2);
    m_profileTimer.invalidate();
    for (const auto &t : m_recording->writes)
        setTraced(QString::fromStdString(t.variables.front().name).remove(eachWrite()), true);
    applySelection(); // fills the plot too
    if (!m_recording->counts.isEmpty())
        m_profileDock->show();
    if (!m_recording->stream.variables.empty()) {
        setStreamChannels(m_recording->stream.variables);
        m_recording->stream.fill(m_streamHistory);
    }
    if (!m_eventLog.runs().empty()) {
        m_eventDock->show();
        m_eventDock->raise();
        m_eventTimer.invalidate();
        m_plot->setEvents(&m_eventLog);
    }
    m_loadTimer.invalidate();
    m_plot->update();
}

void MainWindow::leaveRecording()
{
    if (!m_recording)
        return;
    clearTraced();
    m_recording.reset();
    m_selected.clear();
    m_expressions.clear();
    m_slots.clear();
    m_history.clear();
    m_taskHistory.clear();
    m_codeHistory.clear();
    m_profile.clear();
    m_eventLog.clear();
    m_eventPanel->clear();
    setStreamChannels({});
    applySelection();
    for (const auto &name : std::exchange(m_ownPlotted, {}))
        setPlotted(name, true);
    for (const auto &name : std::exchange(m_ownTraced, {}))
        setTraced(name, true);
}

bool MainWindow::refuseInSnapshot()
{
    if (!m_sampler.status().recorded)
        return false;
    statusBar()->showMessage(tr("This is a snapshot, so nothing can run or be changed."), 8000);
    return true;
}
