// The part of the window that deals with several programs in one target: which there are,
// which of them the core is in, and whose variables are shown.
#include "app/debugger.h"
#include "app/log_panel.h"
#include "app/main_window.h"
#include "app/code_lists.h"
#include "app/variable_panel.h"

#include "probe/log.h"
#include <QAction>
#include <QComboBox>
#include <QFileInfo>
#include <QMenu>
#include <QMessageBox>
#include <QSettings>
#include <QSignalBlocker>
#include <QStatusBar>
#include <algorithm>
#include <cmath>
#include <limits>

using State = probe::LiveSampler::State;

namespace {

bool inRam(uint32_t address) { return address >= 0x20000000 && address < 0x40000000; }

} // namespace

const probe::Variable MainWindow::kVectors{"(vector table)", 0xE000ED08};
const probe::Variable MainWindow::kActive{"(active interrupt)", 0xE000ED04};

std::unique_ptr<MainWindow::Other> MainWindow::loadOther(const QString &path)
{
    auto o = std::make_unique<Other>();
    o->path = QFileInfo(path).absoluteFilePath();
    o->time = QFileInfo(path).lastModified();
    o->hash = hashOf(path);
    o->program = probe::readProgram(path.toStdString());
    o->lines = std::make_unique<probe::SourceLines>(path.toStdString());
    try {
        o->entry = probe::readImage(path.toStdString()).entry;
    } catch (const std::exception &) { // nothing to load, but it has names
    }
    return o;
}

bool MainWindow::addProgram(const QString &path, bool quiet)
{
    const QString full = QFileInfo(path).absoluteFilePath();
    if (m_elfPath.isEmpty() || full == m_elfPath)
        return false;
    try {
        auto other = loadOther(full);
        const auto old = std::find_if(m_others.begin(), m_others.end(), [&](const auto &o) { return o->path == full; });
        if (old == m_others.end()) {
            m_others.push_back(std::move(other));
            m_profile.forgetPlaces(); // some may be in this one
        } else { // built again
            const bool was = m_shown == old->get();
            if (was)
                showProgram(m_elfPath);
            *old = std::move(other);
            if (was)
                showProgram(full);
        }
    } catch (const std::exception &e) {
        m_log->add(tr("Cannot open %1: %2").arg(path, QString::fromLocal8Bit(e.what())), true);
        if (!quiet)
            QMessageBox::warning(this, tr("Cannot open ELF"), QString::fromLocal8Bit(e.what()));
        return false;
    }
    saveOthers();
    programsChanged();
    return true;
}

void MainWindow::removeProgram(const QString &path)
{
    if (m_shown && m_shown->path == path)
        showProgram(m_elfPath);
    std::erase_if(m_others, [&](const auto &o) { return o->path == path; });
    saveOthers();
    programsChanged();
}

QStringList MainWindow::programs() const
{
    QStringList all{m_elfPath};
    for (const auto &o : m_others)
        all << o->path;
    return all;
}

void MainWindow::saveOthers() const
{
    QSettings settings;
    auto all = settings.value(QStringLiteral("programs")).toMap();
    if (m_others.empty())
        all.remove(m_elfPath);
    else
        all[m_elfPath] = programs().mid(1);
    settings.setValue(QStringLiteral("programs"), all);
}

const probe::Program &MainWindow::programOf(const QString &path) const
{
    for (const auto &o : m_others)
        if (o->path == path)
            return o->program;
    return m_program;
}

QString MainWindow::nameOf(const QString &path) const
{
    const QString name = path.section(QLatin1Char('/'), -1);
    const auto all = programs();
    return std::count_if(all.begin(), all.end(), [&](const QString &p) { return p.section(QLatin1Char('/'), -1) == name; }) > 1
               ? path.section(QLatin1Char('/'), -2) : name;
}

void MainWindow::programsChanged()
{
    m_running.clear();
    m_followedPc = m_placePc = 1;
    m_vtor.reset();
    m_vtorDoubts = 0;
    m_vtorWrong = false;
    m_blanking = {};
    m_inTarget.clear();
    m_identify.reset();
    m_identified = {};
    m_checkPlaces = true;
    {
        const QSignalBlocker block(m_programBox);
        m_programBox->clear();
        for (const QString &p : programs()) {
            m_programBox->addItem(nameOf(p), p);
            m_programBox->setItemData(m_programBox->count() - 1, p, Qt::ToolTipRole);
        }
        m_programBox->setCurrentIndex(m_programBox->findData(shownProgram()));
    }
    m_programBox->setVisible(!m_others.empty());
    m_programAll->setVisible(!m_others.empty());
    tellGdb();
    applySelection(); // samples VTOR only if there are several
}

void MainWindow::fillProgramMenu()
{
    m_openMenu->clear();
    auto *add = m_openMenu->addAction(tr("Add a bootloader or other program…"), this, [this] {
        const QString path = askElf(tr("Add a program that is in the same target"));
        if (!path.isEmpty())
            addProgram(path);
    });
    add->setEnabled(!m_elfPath.isEmpty());
    if (!m_others.empty())
        m_openMenu->addSeparator();
    for (const auto &o : m_others)
        m_openMenu->addAction(tr("Remove %1").arg(nameOf(o->path)), this, [this, path = o->path] { removeProgram(path); })->setToolTip(o->path);
}

// Two programs for the same place cannot both be named to GDB, so take what is in the target.
void MainWindow::tellGdb()
{
    QStringList all = programs();
    std::stable_partition(all.begin(), all.end(), [this](const QString &p) {
        const auto it = m_inTarget.find(p);
        return it != m_inTarget.end() && it->second;
    });
    std::vector<GdbSession::ProgramFile> files;
    for (const QString &path : std::as_const(all)) {
        const auto &p = programOf(path);
        if (std::none_of(files.begin(), files.end(), [&](const auto &f) { return probe::overlap(programOf(f.elf), p); }))
            files.push_back({path, p.codeAddress});
    }
    // The first one decides what a name means that several have.
    std::stable_partition(files.begin(), files.end(), [this](const auto &f) { return f.elf == m_elfPath; });
    m_debugger->setPrograms(files);
}

uint32_t MainWindow::firstEntry() const
{
    // What runs after a reset is almost always at the lowest address in flash.
    uint32_t entry = m_entry, lowest = inRam(m_program.codeAddress) ? ~0u : m_program.codeAddress;
    for (const auto &o : m_others)
        if (o->entry && !inRam(o->program.codeAddress) && o->program.codeAddress < lowest) {
            entry = o->entry;
            lowest = o->program.codeAddress;
        }
    return entry;
}

std::vector<QString> MainWindow::programsWith(uint32_t address) const
{
    const QStringList paths = programs();
    std::vector<const probe::Program *> all;
    for (const QString &p : paths)
        all.push_back(&programOf(p));
    std::vector<QString> found;
    for (const size_t i : probe::programsAt(all, address))
        found.push_back(paths[qsizetype(i)]);
    // Those known not to be there do not count.
    if (found.size() > 1 && std::any_of(found.begin(), found.end(), [this](const QString &p) { return m_inTarget.contains(p) && m_inTarget.at(p); }))
        std::erase_if(found, [this](const QString &p) { return !m_inTarget.contains(p) || !m_inTarget.at(p); });
    return found;
}

// Compares the target's memory with programs that are linked for the same place.
void MainWindow::identify(const std::vector<QString> &paths, uint32_t address)
{
    if (m_identified.valid())
        return;
    auto job = std::make_shared<Identify>();
    for (const QString &p : paths)
        job->candidates.push_back({p, probe::piecesOf(p.toStdString(), address), false});
    try {
        m_identified = m_sampler.post([job](probe::Memory &memory, probe::RunControl &) {
            for (auto &c : job->candidates)
                c.there = probe::holds(memory, c.pieces);
        });
        m_identify = job;
    } catch (const std::exception &) { // not connected any more
    }
}

void MainWindow::followCore(const probe::LiveSampler::Status &status)
{
    if (status.state != State::Running || m_programming) {
        m_running.clear();
        m_followedPc = 1;
        m_outside = false;
        m_vtor.reset();
        m_checkPlaces = true;
        return;
    }
    const bool halted = status.core == probe::RunControl::State::Halted;
    if (m_identified.valid()) {
        if (m_identified.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        const auto job = std::exchange(m_identify, {});
        try {
            m_identified.get();
            for (const auto &c : job->candidates)
                m_inTarget[c.path] = c.there;
            m_blanking = {};
            tellGdb();
            m_followedPc = 1; // look again, now that this is known
            m_vtor.reset();
        } catch (const std::exception &) { // the connection ended
        }
        m_identified = {};
    }
    if (std::exchange(m_checkPlaces, false)) {
        m_inTarget.clear();
        std::vector<QString> doubtful;
        const auto all = programs();
        for (const QString &a : all)
            if (std::any_of(all.begin(), all.end(), [&](const QString &b) { return a != b && probe::overlap(programOf(a), programOf(b)); }))
                doubtful.push_back(a);
        if (!doubtful.empty()) {
            identify(doubtful, 0);
            return;
        }
    }
    if (!halted) {
        m_followedRestarts = status.restarts;
        m_differs = 0;
        m_followedPc = 1;
        m_outside = false;
        return;
    }
    // GDB halts the core for moments that do not count.
    const auto gdb = m_debugger->gdb().state();
    // GDB does not notice if a halted core is reset. It may be busy just then, so this waits for
    // it, and looks twice because one of the two may only be a moment behind.
    const auto &frames = m_debugger->gdb().frames();
    if (m_followedRestarts != status.restarts && gdb == GdbSession::State::Halted && !frames.empty() && m_debugger->gdb().shownTask().isEmpty()) {
        const bool same = (frames[0].address & ~1u) == (status.pc & ~1u);
        if (same || ++m_differs > 1) {
            m_followedRestarts = status.restarts;
            m_differs = 0;
            if (!same)
                m_debugger->gdb().lookAgain();
        }
    }
    if (status.pc == m_followedPc || gdb == GdbSession::State::Running || gdb == GdbSession::State::Connecting)
        return;
    m_followedPc = status.pc;
    m_placePc = 1;
    const auto found = programsWith(status.pc);
    m_outside = found.empty();
    setRunning(found.size() == 1 ? found[0] : QString());
    if (found.size() == 1)
        showProgram(found[0]);
}

// While the core runs, its vector table tells, as each program sets that when it starts.
void MainWindow::followVectors(uint32_t vtor)
{
    if (m_others.empty() || m_vtor == vtor)
        return;
    m_vtor = vtor;
    const auto found = programsWith(vtor);
    setRunning(found.size() == 1 ? found[0] : QString());
}

void MainWindow::checkVectors(uint32_t vtor, uint32_t pc)
{
    // One program can use functions of another, so a few samples do not count.
    constexpr int kSure = 8;
    if (m_others.empty())
        return;
    const auto at = pc == 0 || pc == 0xFFFFFFFF ? std::vector<QString>() : programsWith(pc);
    if (at.size() == 1) {
        const auto by = programsWith(vtor);
        const bool agree = by.size() != 1 || by[0] == at[0];
        m_vtorDoubts = agree ? 0 : std::min(m_vtorDoubts + 1, kSure);
        const bool wrong = m_vtorDoubts == kSure || (m_vtorWrong && by.size() != 1);
        if (std::exchange(m_vtorWrong, wrong) != wrong) {
            m_vtor.reset();
            m_blanking = {};
        }
    }
    if (!m_vtorWrong)
        followVectors(vtor);
    else if (at.size() == 1)
        setRunning(at[0]);
}

// The chip has the program, but some GDB servers leave the core in a routine of their own. Then nothing
// moves, although it runs.
void MainWindow::checkPlace(uint32_t pc, const probe::LiveSampler::Status &status)
{
    constexpr int kSure = 10; // a boot ROM can take a moment
    if (m_strays < 0 || pc == 0 || pc == 0xFFFFFFFF || m_elfPath.isEmpty() || status.programMismatch || status.recorded || m_programming ||
        status.core != probe::RunControl::State::Running)
        return;
    if (!programsWith(pc).empty()) {
        m_strays = -1;
    } else if (++m_strays == kSure) {
        m_strays = -1;
        const QString place = QStringLiteral("0x%1").arg(pc, 8, 16, QLatin1Char('0'));
        probe::logProblem("The core has not been in the program since connecting. It is at " + place.toStdString() + ", perhaps in a routine of the GDB server or the boot ROM. A reset starts the program");
        statusBar()->showMessage(tr("The core runs, but not in this program: it is at %1. Reset it to start the program").arg(place), 15000);
    }
}

void MainWindow::blankOthers(probe::LiveSampler::Batch &batch)
{
    const auto &all = *batch.variables;
    if (m_others.empty() || all.empty() || !(all.back() == kVectors))
        return;
    auto &b = m_blanking;
    if (b.variables != batch.variables) {
        b = {batch.variables, {}, 1, {}};
        for (const auto &v : all) {
            b.owners.emplace_back();
            for (const QString &p : programs())
                if (programOf(p).find(v.name) == v)
                    b.owners.back().push_back(p);
        }
    }
    const size_t width = all.size() + 1;
    for (size_t row = 0; row + width <= batch.rows.size(); row += width) {
        const double value = batch.rows[row + width - 1];
        if (!std::isfinite(value))
            continue;
        if (const auto vtor = uint32_t(value); vtor != b.vtor || b.blank.empty()) {
            b.vtor = vtor;
            const auto from = m_vtorWrong ? std::vector<QString>() : programsWith(vtor);
            b.blank.clear();
            for (const auto &owners : b.owners) // if it is not known what runs, show everything
                b.blank.push_back(!from.empty() && !owners.empty() &&
                                  std::none_of(owners.begin(), owners.end(), [&](const QString &p) { return std::find(from.begin(), from.end(), p) != from.end(); }));
        }
        for (size_t v = 0; v < all.size(); v++)
            if (b.blank[v])
                batch.rows[row + 1 + v] = std::numeric_limits<double>::quiet_NaN();
    }
}

void MainWindow::setRunning(const QString &path)
{
    if (path == m_running)
        return;
    m_running = path;
    m_placePc = 1;
}

void MainWindow::showProgram(const QString &path)
{
    if (path == shownProgram())
        return;
    m_shown = nullptr;
    for (const auto &o : m_others)
        if (o->path == path)
            m_shown = o.get();
    showVariables();
    const QSignalBlocker block(m_programBox);
    m_programBox->setCurrentIndex(m_programBox->findData(shownProgram()));
}

void MainWindow::showVariables()
{
    m_hover = {};
    m_sampler.watcher().clear(); // what is on its way belongs to the other one
    m_debugger->setShownProgram(shownProgram());
    const auto saved = [this](const char *name) { return QSettings().value(QLatin1String(name)).toMap().value(shownProgram()).toStringList(); };
    m_watched = saved("watched");
    m_hexadecimal = saved("hexadecimal");
    for (auto *panel : {m_variables, m_watch})
        panel->setHexadecimal(m_hexadecimal);
    m_variables->setProgram(&shown(), shown().variables);
    m_code->setProgram(shownProgram());
    fillWatch();
}

const probe::SourceLines *MainWindow::linesOfCore() const
{
    for (const auto &o : m_others)
        if (o->path == m_running)
            return o->lines.get();
    return m_lines.get();
}

// About ELFs that are not what the target holds.
QStringList MainWindow::mismatches(const probe::LiveSampler::Status &status) const
{
    const auto all = programs();
    const auto wrong = [&](qsizetype i) {
        return i == 0 ? status.programMismatch : size_t(i - 1) < status.othersMismatch.size() && status.othersMismatch[size_t(i - 1)];
    };
    QStringList names;
    for (qsizetype i = 0; i < all.size(); i++) {
        if (!wrong(i))
            continue;
        bool replaced = false; // the target has another one in its place
        for (qsizetype k = 0; k < all.size(); k++)
            replaced = replaced || (k != i && !wrong(k) && probe::overlap(programOf(all[i]), programOf(all[k])));
        if (!replaced)
            names << nameOf(all[i]);
    }
    return names;
}
