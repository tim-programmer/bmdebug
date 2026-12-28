// The part of the window that saves what a halted target holds, and opens it again later.
#include "app/debugger.h"
#include "app/main_window.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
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
    c->programs.push_back({m_elfPath.toStdString(), m_elfHash.toStdString()});
    for (const auto &o : m_others)
        c->programs.push_back({o->path.toStdString(), o->hash.toStdString()});
    if (m_rtos)
        for (const auto &t : m_rtos->tasks())
            c->tasks.push_back(t.id);
    try {
        m_captured = m_sampler.post([c](probe::Memory &memory, probe::RunControl &core) {
            c->result = probe::capture(memory, core, c->segments, c->progress);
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
        m_captured.get();
        c->result.programs = c->programs;
        c->result.tasks = c->tasks;
        c->result.connection = m_sampler.status().connection;
        c->result.taken = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")).toStdString();
        const probe::Bytes bytes = probe::writeCoreFile(c->result);
        QSaveFile out(c->path);
        // RAM can hold secrets, so this is for the user alone.
        if (!out.open(QIODevice::WriteOnly) || !out.setPermissions(QFile::ReadOwner | QFile::WriteOwner) ||
            out.write(reinterpret_cast<const char *>(bytes.data()), qint64(bytes.size())) != qint64(bytes.size()) || !out.commit())
            throw std::runtime_error(tr("could not write %1: %2").arg(c->path, out.errorString()).toLocal8Bit().toStdString());
        statusBar()->showMessage(tr("Saved %L1 KB to %2. It holds everything in the target's RAM, which can include keys and passwords")
                                     .arg((bytes.size() + 1023) / 1024).arg(QDir::toNativeSeparators(c->path)), 20000);
    } catch (const std::exception &e) {
        m_snapshotError = QString::fromLocal8Bit(e.what());
        statusBar()->showMessage(tr("No snapshot: %1").arg(m_snapshotError), 15000);
    }
}

void MainWindow::askOpenSnapshot()
{
    const QString path = QFileDialog::getOpenFileName(this, tr("Open a snapshot"), QSettings().value(QStringLiteral("snapshotFolder"), QDir::homePath()).toString(),
                                                      tr("Snapshots (*.core);;All files (*)"));
    if (!path.isEmpty())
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
        QMessageBox::warning(this, tr("Cannot open the snapshot"), m_snapshotError);
        return false;
    }
    // Its program has to be open. If that has moved, only the user knows where to.
    QStringList changed;
    const QString wanted = file.programs.empty() ? m_elfPath : QString::fromStdString(file.programs[0].path);
    QString elf = wanted;
    if (elf.isEmpty() || !QFileInfo::exists(elf)) {
        elf = askElf(wanted.isEmpty() ? tr("Which program is this snapshot of?")
                                      : tr("%1 is not there any more. Open the program of this snapshot").arg(wanted));
        if (elf.isEmpty())
            return false;
    }
    if ((QFileInfo(elf).absoluteFilePath() != m_elfPath || QFileInfo(elf).lastModified() != m_elfTime) && !openElf(elf))
        return false;
    if (!file.programs.empty() && !file.programs[0].hash.empty() && file.programs[0].hash != m_elfHash.toStdString())
        changed << nameOf(m_elfPath);
    QStringList gone;
    for (size_t i = 1; i < file.programs.size(); i++) {
        const QString other = QString::fromStdString(file.programs[i].path);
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
    showSource(true); // to see where it was
    if (!gone.isEmpty())
        statusBar()->showMessage(tr("Not found: %1").arg(gone.join(QStringLiteral(", "))), 15000);
    return true;
}

bool MainWindow::refuseInSnapshot()
{
    if (!m_sampler.status().recorded)
        return false;
    statusBar()->showMessage(tr("This is a snapshot, so nothing can run or be changed."), 8000);
    return true;
}
