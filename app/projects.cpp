// The part of the window that keeps how it is set up in a file, and sets it up from one again.
#include "app/debugger.h"
#include "app/log_panel.h"
#include "app/main_area.h"
#include "app/main_window.h"
#include "app/path_map.h"
#include "app/plot_widget.h"
#include "app/probe_box.h"
#include "app/register_panel.h"
#include "app/spectrum_widget.h"
#include "app/xy_widget.h"
#include "app/task_panel.h"
#include "app/terminal_panel.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDockWidget>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QSaveFile>
#include <QSettings>
#include <QStatusBar>

using Kind = probe::Endpoint::Kind;

namespace {

constexpr int kFormat = 1;
const std::pair<Kind, const char *> kKinds[] = {{Kind::CmsisDap, "cmsis-dap"}, {Kind::JLink, "jlink"}, {Kind::GdbServer, "gdb-server"}, {Kind::EspJtag, "esp-jtag"}};

QString key(const char *name) { return QLatin1String(name); }

// Relative to the project if they are close, so that the folder can be moved or shared.
QString toFile(const QDir &folder, const QString &path)
{
    if (path.isEmpty() || !QDir::isAbsolutePath(path) || path.startsWith(QStringLiteral(":/"))) // that is inside of our program
        return path;
    const QString relative = folder.relativeFilePath(path);
    return relative.startsWith(QStringLiteral("../../../../")) ? path : relative;
}
QString fromFile(const QDir &folder, const QString &path) { return path.isEmpty() || path.startsWith(QStringLiteral(":/")) ? path : QDir::cleanPath(folder.absoluteFilePath(path)); }

// What is remembered for each ELF is in maps.
QVariant ofElf(const char *name, const QString &elf) { return QSettings().value(key(name)).toMap().value(elf); }
void setOfElf(const char *name, const QString &elf, const QVariant &value)
{
    QSettings settings;
    auto all = settings.value(key(name)).toMap();
    if (value.isNull() || (value.typeId() != QMetaType::QString && value.toList().isEmpty()))
        all.remove(elf);
    else
        all[elf] = value;
    settings.setValue(key(name), all);
}

QStringList strings(const QJsonValue &v) { return v.toVariant().toStringList(); }

} // namespace

QStringList MainWindow::plottedNames() const
{
    QStringList names;
    for (const auto &v : m_selected)
        names << QString::fromStdString(v.name);
    return names;
}

void MainWindow::setProjectPath(const QString &path)
{
    m_projectPath = path;
    QSettings settings;
    settings.setValue(key("project"), path);
    if (!path.isEmpty()) {
        QStringList recent = settings.value(key("recentProjects")).toStringList();
        recent.removeAll(path);
        recent.prepend(path);
        settings.setValue(key("recentProjects"), QStringList(recent.mid(0, 8)));
    }
    showTitle();
}

void MainWindow::showTitle()
{
    QStringList parts;
    if (!m_projectPath.isEmpty())
        parts << QFileInfo(m_projectPath).completeBaseName();
    if (!m_elfPath.isEmpty())
        parts << QFileInfo(m_elfPath).fileName();
    setWindowTitle((parts << QStringLiteral("bmdebug")).join(QStringLiteral(" – ")));
}

// How everything is set up, but for these programs, which need not be open.
QJsonObject MainWindow::projectOf(const QDir &folder, const QStringList &programs) const
{
    const QString elf = programs.first();
    QJsonArray others, watched, hexadecimal, breakpoints, paths;
    for (const QString &p : programs.mid(1))
        others << toFile(folder, p);
    for (const QString &p : programs) { // in the order of the programs
        watched << QJsonArray::fromStringList(ofElf("watched", p).toStringList());
        hexadecimal << QJsonArray::fromStringList(ofElf("hexadecimal", p).toStringList());
    }
    for (const QVariant &v : ofElf("breakpoints", elf).toList())
        if (const QVariantList b = v.toList(); b.size() >= 4)
            breakpoints << QJsonObject{{"file", b[0].toString()}, {"line", b[1].toInt()}, {"condition", b[2].toString()}, {"enabled", b[3].toBool()},
                                       {"kind", b.value(4).toInt()}, {"expression", b.value(5).toString()}, {"log", b.value(6).toString()}};
    for (const auto &r : PathMap::load())
        if (r.elf.isEmpty() || r.elf == elf)
            paths << QJsonObject{{"from", r.from}, {"to", toFile(folder, r.to)}, {"onlyThisProgram", !r.elf.isEmpty()}};

    QJsonObject o{{"format", kFormat}, {"program", toFile(folder, elf)}, {"otherPrograms", others}};
    const auto kind = Kind(m_kind->currentData().toInt());
    QString kindName;
    for (const auto &[k, name] : kKinds)
        if (k == kind)
            kindName = key(name);
    o["connection"] = QJsonObject{{"kind", kindName}, {"probe", QString::fromStdString(m_probe->id())}, {"probeName", m_probe->name()}, {"gdbServer", m_address->text()},
                                  {"swdHz", m_clock->currentData().toInt()}, {"core", m_core->currentData().toInt()}, {"serveGdb", m_gdb != nullptr}, {"haltAtResets", m_catchResets->isChecked()},
                                  {"haltAtFaults", m_catchFaults->isChecked()}};
    o["swo"] = QJsonObject{{"on", m_swo.on}, {"baud", double(m_swo.baud)}, {"byHand", m_swo.byHand}, {"registers", m_swo.writes}, {"traceMHz", m_swo.traceMHz}};
    if (const auto c = chip())
        o["chip"] = QJsonObject{{"name", c->name}, {"vendor", c->vendor}, {"pack", toFile(folder, c->pack)}};
    if (const QString svd = svdFile(); !svd.isEmpty())
        o["svd"] = toFile(folder, svd);
    if (const auto c = registerChip())
        o["registersInSnapshots"] = QJsonArray::fromStringList(keptRegisters(c->name));
    o["programming"] = QJsonObject{{"stopAtMain", m_stopAtMain->isChecked()}, {"writeOtherPrograms", m_programAll->isChecked()}};
    o["plotted"] = QJsonArray::fromStringList(plottedNames());
    o["eachWrite"] = QJsonArray::fromStringList(m_recording ? m_ownTraced : tracedNames());
    o["expressions"] = QJsonArray::fromStringList(m_expressionTexts);
    o["timeSpan"] = m_plot->span();
    o["samplesKept"] = plotRate();
    o["stream"] = QJsonObject{{"name", m_stream->currentIndex() > 0 ? m_stream->currentText() : QString()}, {"format", m_streamFormat->text()}};
    o["xy"] = QJsonObject{{"x", m_xy->x()}, {"y", m_xy->y()}, {"lines", m_xy->lines()}, {"sameScale", m_xy->sameScale()}};
    o["spectrum"] = QJsonObject{{"points", m_spectrum->points()}, {"decibels", m_spectrum->decibels()}};
    o["terminal"] = QJsonObject{{"times", m_terminal->times()->isChecked()}, {"ending", m_terminal->ending()},
                                {"port", m_terminal->serialId()}, {"portName", m_terminal->serialName()}, {"baud", m_terminal->baud()}};
    o["watched"] = watched;
    o["hexadecimal"] = hexadecimal;
    o["breakpoints"] = breakpoints;
    o["sourcePaths"] = paths;
    o["showTasks"] = QSettings().value(key("showTasks"), true).toBool();
    o["taskTimeline"] = QSettings().value(key("timeline"), true).toBool();
    o["taskInterrupts"] = QSettings().value(key("taskInterrupts"), false).toBool();
    o["window"] = QJsonObject{{"layout", QString::fromLatin1(saveState(kLayout).toBase64())}, {"geometry", QString::fromLatin1(saveGeometry().toBase64())},
                              {"main", QString::fromLatin1(m_area->save())}};
    return o;
}

bool MainWindow::saveProject(const QString &path, QString *error)
{
    const auto fail = [&](const QString &text) {
        if (error)
            *error = text;
        return false;
    };
    if (m_elfPath.isEmpty())
        return fail(tr("Open the firmware's ELF first."));
    if (!m_elfOrigin.isEmpty())
        return fail(tr("This program is from a snapshot. Open the ELF itself first."));
    saveSettings();
    const QString file = QFileInfo(path).absoluteFilePath();
    const QDir folder = QFileInfo(file).absoluteDir();
    const QJsonObject o = projectOf(folder, programs());
    QSaveFile out(file);
    const QByteArray text = QJsonDocument(o).toJson();
    if (!out.open(QIODevice::WriteOnly) || out.write(text) != text.size() || !out.commit())
        return fail(tr("Could not write %1: %2").arg(file, out.errorString()));
    setProjectPath(file);
    statusBar()->showMessage(tr("Saved the project %1").arg(QDir::toNativeSeparators(file)), 5000);
    return true;
}

bool MainWindow::newProject(const NewProjectDialog::Setup &setup, QString *error)
{
    if (m_elfOrigin.isEmpty())
        saveSettings(); // of what is open now
    const QDir folder = QFileInfo(setup.file).absoluteDir();
    QJsonObject o = projectOf(folder, QStringList{setup.elf} + setup.others);
    auto connection = o["connection"].toObject();
    for (const auto &[k, name] : kKinds)
        if (k == setup.kind)
            connection["kind"] = key(name);
    connection["probe"] = setup.probe;
    connection["probeName"] = setup.probeName;
    connection["gdbServer"] = setup.gdbServer;
    connection["swdHz"] = setup.swdHz;
    connection["core"] = setup.core;
    connection["serveGdb"] = connection["haltAtResets"] = false;
    o["connection"] = connection;
    // These are of the program that is open now. The layout stays as it is.
    for (const char *name : {"chip", "svd", "registersInSnapshots", "stream", "window"})
        o.remove(key(name));
    o["plotted"] = o["eachWrite"] = QJsonArray();
    o["expressions"] = QJsonArray::fromStringList(ofElf("expressions", setup.elf).toStringList());
    if (setup.chip)
        o["chip"] = QJsonObject{{"name", setup.chip->name}, {"vendor", setup.chip->vendor}, {"pack", toFile(folder, setup.chip->pack)}};
    if (!setup.svd.isEmpty())
        o["svd"] = toFile(folder, setup.svd);
    if (!setup.keep)
        for (const char *name : {"watched", "hexadecimal", "breakpoints", "expressions"})
            o[key(name)] = QJsonArray();
    QSaveFile out(setup.file);
    const QByteArray text = QJsonDocument(o).toJson();
    if (!out.open(QIODevice::WriteOnly) || out.write(text) != text.size() || !out.commit()) {
        if (error)
            *error = tr("Could not write %1: %2").arg(QDir::toNativeSeparators(setup.file), out.errorString());
        return false;
    }
    return openProject(setup.file);
}

void MainWindow::askNewProject()
{
    NewProjectDialog::Setup start;
    if (m_projectPath.isEmpty() && !m_elfPath.isEmpty() && m_elfOrigin.isEmpty()) { // what is open, but in no project yet
        start.elf = m_elfPath;
        start.others = programs().mid(1);
        start.svd = svdFile();
    }
    start.kind = Kind(m_kind->currentData().toInt());
    if (start.kind != Kind::CmsisDap && start.kind != Kind::JLink && start.kind != Kind::GdbServer && start.kind != Kind::EspJtag)
        start.kind = Kind::CmsisDap;
    start.gdbServer = m_address->text();
    start.swdHz = m_clock->currentData().toInt();
    start.core = m_core->currentData().toInt();
    start.chip = chip();
    std::vector<std::pair<QString, int>> clocks;
    for (int i = 0; i < m_clock->count(); i++)
        clocks.emplace_back(m_clock->itemText(i), m_clock->itemData(i).toInt());
    const auto known = [](const QString &elf) {
        return !elf.isEmpty() && (!ofElf("breakpoints", elf).toList().isEmpty() || !ofElf("watched", elf).toStringList().isEmpty() || !ofElf("expressions", elf).toStringList().isEmpty());
    };
    NewProjectDialog dialog(start, clocks, known, this);
    if (dialog.exec() != QDialog::Accepted || !askStop())
        return;
    if (QString error; !newProject(dialog.setup(), &error) && !error.isEmpty()) {
        m_log->add(error, true);
        QMessageBox::warning(this, tr("Cannot make the project"), error);
    }
}

bool MainWindow::openProject(const QString &path)
{
    const QString file = QFileInfo(path).absoluteFilePath();
    const QDir folder = QFileInfo(file).absoluteDir();
    const auto fail = [&](const QString &text) {
        const QString all = tr("Cannot open the project %1: %2").arg(QDir::toNativeSeparators(file), text);
        m_log->add(all, true);
        QMessageBox::warning(this, tr("Cannot open the project"), all);
        return false;
    };
    QFile in(file);
    if (!in.open(QIODevice::ReadOnly))
        return fail(in.errorString());
    if (in.size() > 16 << 20)
        return fail(tr("it is not a project of bmdebug"));
    QJsonParseError problem;
    const QJsonObject o = QJsonDocument::fromJson(in.readAll(), &problem).object();
    if (problem.error != QJsonParseError::NoError)
        return fail(problem.errorString());
    if (!o["format"].isDouble() || !o["program"].isString())
        return fail(tr("it is not a project of bmdebug"));
    if (o["format"].toInt() > kFormat)
        return fail(tr("it is from a newer version of bmdebug"));

    QString elf = fromFile(folder, o["program"].toString());
    if (!QFileInfo::exists(elf)) {
        elf = askElf(tr("%1 is not there. Open the program of this project").arg(QDir::toNativeSeparators(elf)));
        if (elf.isEmpty())
            return false;
        elf = QFileInfo(elf).absoluteFilePath();
    }
    try { // before anything is changed
        (void)probe::readProgram(elf.toStdString());
    } catch (const std::exception &e) {
        return fail(tr("%1: %2").arg(QDir::toNativeSeparators(elf), QString::fromLocal8Bit(e.what())));
    }
    stop();
    leaveRecording();
    m_log->add(tr("Opening the project %1").arg(QDir::toNativeSeparators(file)));
    // Nothing of what is there now goes along.
    for (const QString &name : plottedNames())
        setPlotted(name, false);
    clearTraced();
    setStream({});
    m_debugger->forgetElf();

    // What is remembered for its programs. Opening them takes it from there.
    QStringList all{elf};
    for (const QString &p : strings(o["otherPrograms"]))
        all << fromFile(folder, p);
    setOfElf("programs", elf, all.mid(1));
    for (const char *name : {"watched", "hexadecimal"})
        for (qsizetype i = 0; i < all.size(); i++)
            setOfElf(name, all[i], strings(o[key(name)].toArray().at(i)));
    QVariantList breakpoints;
    for (const auto &v : o["breakpoints"].toArray()) {
        const QJsonObject b = v.toObject();
        breakpoints << QVariant(QVariantList{b["file"].toString(), b["line"].toInt(), b["condition"].toString(), b["enabled"].toBool(true),
                                             std::clamp(b["kind"].toInt(), 0, int(GdbSession::Breakpoint::Kind::Access)), b["expression"].toString(), b["log"].toString()});
    }
    setOfElf("breakpoints", elf, breakpoints);
    setOfElf("expressions", elf, strings(o["expressions"]));
    const QJsonObject c = o["chip"].toObject();
    setOfElf("chips", elf, c.isEmpty() ? QStringList() : QStringList{c["name"].toString(), c["vendor"].toString(), fromFile(folder, c["pack"].toString())});
    const QString svd = fromFile(folder, o["svd"].toString());
    setOfElf("svd", elf, svd.isEmpty() ? QVariant() : QVariant(svd));
    auto rules = PathMap::load();
    std::erase_if(rules, [&](const auto &r) { return r.elf == elf; });
    for (const auto &v : o["sourcePaths"].toArray()) {
        const QJsonObject r = v.toObject();
        const PathMap::Rule rule{r["from"].toString(), fromFile(folder, r["to"].toString()), r["onlyThisProgram"].toBool() ? elf : QString()};
        if (std::find(rules.begin(), rules.end(), rule) == rules.end())
            rules.push_back(rule);
    }
    PathMap::save(rules);

    QSettings settings;
    m_tasks->setTimeline(o["taskTimeline"].toBool(true));
    settings.setValue(key("timeline"), o["taskTimeline"].toBool(true));
    m_tasks->setInterrupts(o["taskInterrupts"].toBool());
    m_elfPath = elf; // so that this is about the right program
    m_elfOrigin.clear();
    if (const auto r = registerChip(); r && o["registersInSnapshots"].isArray())
        settings.setValue(key("snapshotRegisters/") + r->name, strings(o["registersInSnapshots"]));

    const QJsonObject connection = o["connection"].toObject();
    for (const auto &[kind, name] : kKinds)
        if (connection["kind"].toString() == key(name)) {
            setEndpoint(kind, connection["gdbServer"].toString());
            if (kind != Kind::GdbServer)
                m_probe->choose(connection["probe"].toString(), connection["probeName"].toString());
        }
    if (const int i = m_clock->findData(connection["swdHz"].toInt()); i >= 0)
        m_clock->setCurrentIndex(i);
    m_core->setCurrentIndex(std::max(0, m_core->findData(connection["core"].toInt())));
    m_catchResets->setChecked(connection["haltAtResets"].toBool());
    m_catchFaults->setChecked(connection["haltAtFaults"].toBool(true));
    m_serve->setChecked(connection["serveGdb"].toBool());
    const QJsonObject swo = o["swo"].toObject();
    setSwo({swo["on"].toBool(), uint32_t(swo["baud"].toDouble(4e6)), swo["byHand"].toBool(), swo["registers"].toString(), swo["traceMHz"].toDouble()});
    const QJsonObject programming = o["programming"].toObject(), spectrum = o["spectrum"].toObject(), stream = o["stream"].toObject(),
                      terminal = o["terminal"].toObject(), window = o["window"].toObject();
    m_stopAtMain->setChecked(programming["stopAtMain"].toBool());
    m_programAll->setChecked(programming["writeOtherPrograms"].toBool());
    m_spectrum->setPoints(spectrum["points"].toInt(m_spectrum->points()));
    m_spectrum->setDecibels(spectrum["decibels"].toBool(true));
    m_terminal->times()->setChecked(terminal["times"].toBool());
    m_terminal->setEnding(terminal["ending"].toInt());
    m_terminal->setBaud(terminal["baud"].toInt(115200));
    m_terminal->chooseSerial(terminal["port"].toString(), terminal["portName"].toString());
    setPlotRate(o["samplesKept"].toDouble());
    if (const double span = o["timeSpan"].toDouble(); span > 0)
        m_plot->setSpan(span);
    if (const QByteArray geometry = QByteArray::fromBase64(window["geometry"].toString().toLatin1()); !geometry.isEmpty())
        restoreGeometry(geometry);
    if (const QByteArray layout = QByteArray::fromBase64(window["layout"].toString().toLatin1()); !layout.isEmpty())
        restoreState(layout, kLayout);
    m_area->restore(window["main"].toString().toLatin1());
    m_tasksDock->hide(); // until the program has tasks

    settings.setValue(key("showTasks"), o["showTasks"].toBool(true));
    m_registersOf.reset();
    if (!openElf(elf))
        return false;
    m_sourceAction->setChecked(m_area->sourceOn());
    updateGdb();

    QStringList missing;
    if (const QString name = stream["name"].toString(); !name.isEmpty() && !setStream(name, stream["format"].toString()))
        missing << name;
    for (const QString &name : strings(o["plotted"]))
        if (!setPlotted(name, true))
            missing << name;
    for (const QString &name : strings(o["eachWrite"]))
        if (!setTraced(name, true))
            missing << name;
    const QJsonObject xy = o["xy"].toObject();
    m_xy->setLines(xy["lines"].toBool());
    m_xy->setSameScale(xy["sameScale"].toBool());
    m_xy->select(xy["x"].toString(), xy["y"].toString()); // not if it is of a stream, as that has no channels yet
    setProjectPath(file);
    if (!missing.isEmpty())
        statusBar()->showMessage(tr("Not in the program any more, so not plotted: %1").arg(missing.join(QStringLiteral(", "))), 15000);
    return true;
}

void MainWindow::askSaveProject(bool anew)
{
    QString path = m_projectPath;
    if (QFile old(path); !path.isEmpty() && old.open(QIODevice::ReadOnly)) // it may be of another program, if a snapshot was opened for instance
        if (const auto o = QJsonDocument::fromJson(old.readAll()).object(); fromFile(QFileInfo(path).absoluteDir(), o["program"].toString()) != m_elfPath)
            anew = true;
    if (anew || path.isEmpty()) {
        const QString start = !path.isEmpty() ? path : m_elfPath.isEmpty() ? QDir::homePath() : QFileInfo(m_elfPath).path() + QLatin1Char('/') + QFileInfo(m_elfPath).completeBaseName() + QStringLiteral(".bmdebug");
        QFileDialog dialog(this, tr("Save the project"), QFileInfo(start).path(), tr("Projects (*.bmdebug);;All files (*)"));
        dialog.setAcceptMode(QFileDialog::AcceptSave);
        dialog.setDefaultSuffix(QStringLiteral("bmdebug"));
        dialog.selectFile(QFileInfo(start).fileName());
        if (dialog.exec() != QDialog::Accepted || dialog.selectedFiles().isEmpty())
            return;
        path = dialog.selectedFiles().first();
    }
    if (QString error; !saveProject(path, &error)) {
        m_log->add(error, true);
        QMessageBox::warning(this, tr("Cannot save the project"), error);
    }
}

void MainWindow::askOpenProject()
{
    const QString start = m_projectPath.isEmpty() ? m_elfPath : m_projectPath;
    const QString path = QFileDialog::getOpenFileName(this, tr("Open a project"), start.isEmpty() ? QDir::homePath() : QFileInfo(start).path(),
                                                      tr("Projects (*.bmdebug);;All files (*)"));
    if (!path.isEmpty() && askStop())
        openProject(path);
}

QString MainWindow::svdFile() const { return ofElf("svd", m_elfPath).toString(); }

void MainWindow::setSvdFile(const QString &path)
{
    setOfElf("svd", m_elfPath, path.isEmpty() ? QVariant() : QVariant(QFileInfo(path).absoluteFilePath()));
    m_registersOf.reset(); // also if it is the same file, which may have changed
    m_registersDock->show();
    m_registersDock->raise();
    loadRegisters();
}

void MainWindow::askSvdFile()
{
    if (m_elfPath.isEmpty()) {
        statusBar()->showMessage(tr("Open the firmware's ELF first."), 5000);
        return;
    }
    QString start = svdFile();
    if (start.isEmpty())
        start = QSettings().value(key("svdFolder"), QFileInfo(m_elfPath).path()).toString();
    const QString path = QFileDialog::getOpenFileName(this, tr("Open the description of the chip's registers"), start, tr("CMSIS-SVD (*.svd *.xml);;All files (*)"));
    if (path.isEmpty())
        return;
    QSettings().setValue(key("svdFolder"), QFileInfo(path).path());
    setSvdFile(path);
}

// Its registers come from an SVD file that the user has chosen, or else from the chip's pack.
std::optional<Chip> MainWindow::registerChip() const
{
    if (const QString svd = svdFile(); !svd.isEmpty())
        return Chip{QFileInfo(svd).completeBaseName(), {}, svd};
    if (m_program.espressif) // the app has that one itself, so there is nothing to choose
        return ownChip(QStringLiteral("ESP32-C6"));
    return chip();
}

void MainWindow::fillRecentProjects(QMenu *menu)
{
    menu->clear();
    for (const QString &p : QSettings().value(key("recentProjects")).toStringList())
        menu->addAction(QDir::toNativeSeparators(p), this, [this, p] { askStop() && openProject(p); })->setEnabled(QFileInfo::exists(p));
    menu->setEnabled(!menu->isEmpty());
}
