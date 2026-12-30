#include "app/debugger.h"
#include "app/breakpoint_panel.h"
#include "app/path_dialog.h"

#include "probe/definitions.h"

#include <QRegularExpression>
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QToolTip>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <utility>

static constexpr int kHandle = Qt::UserRole, kNumber = Qt::UserRole + 1;

static QTreeWidget *makeTree(const QStringList &headers, bool nested)
{
    auto *tree = new QTreeWidget;
    tree->setHeaderLabels(headers);
    tree->setRootIsDecorated(nested);
    tree->setUniformRowHeights(true);
    tree->setAlternatingRowColors(true);
    return tree;
}

Debugger::Debugger(QObject *parent) : QObject(parent)
{
    m_source = new SourceView;
    m_stack = makeTree({tr("Function"), tr("Location")}, false);
    m_locals = makeTree({tr("Name"), tr("Value"), tr("Type")}, true);
    m_breaks = new BreakpointPanel;
    m_taskName = new QLabel;
    m_taskName->setTextFormat(Qt::PlainText);
    auto *back = new QPushButton(tr("Back to the core"));
    connect(back, &QPushButton::clicked, &m_gdb, &GdbSession::showCore);
    m_taskBar = new QWidget;
    auto *bar = new QHBoxLayout(m_taskBar);
    bar->setContentsMargins(4, 2, 4, 2);
    bar->addWidget(m_taskName, 1);
    bar->addWidget(back);
    m_taskBar->hide();
    m_stackPanel = new QWidget;
    auto *column = new QVBoxLayout(m_stackPanel);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(0);
    column->addWidget(m_taskBar);
    column->addWidget(m_stack);

    connect(m_source, &SourceView::opened, this, &Debugger::setUpEdit);
    connect(&m_gdb, &GdbSession::framesChanged, this, &Debugger::showFrames);
    connect(&m_gdb, &GdbSession::localsChanged, this, &Debugger::showLocals);
    connect(&m_gdb, &GdbSession::breakpointsChanged, this, &Debugger::showBreakpoints);
    connect(&m_gdb, &GdbSession::sourcesChanged, this, [this] {
        QStringList present;
        for (const QString &path : m_gdb.sources())
            if (QFileInfo::exists(path))
                present << path;
        m_source->setSources(present);
        for (auto *edit : m_source->all()) // opened before GDB was there
            m_gdb.codeLines(edit->path(), [edit = QPointer(edit)](const QSet<int> &lines) {
                if (edit)
                    edit->setCodeLines(lines);
            });
    });
    connect(m_source, &SourceView::pathsRequested, this, &Debugger::editPaths);
    connect(m_source, &SourceView::findRequested, this, [this](const QString &file) {
        const QString name = PathMap::fileName(m_gdb.nameInElf(file));
        const QString now = QFileDialog::getOpenFileName(m_source, tr("Where is %1 now?").arg(PathMap::tidy(m_gdb.nameInElf(file))),
                                                         QFileInfo(m_elf).path(), QStringLiteral("%1 (%1);;%2 (*)").arg(name, tr("All files")));
        if (!now.isEmpty())
            learnPath(file, now);
    });
    connect(&m_gdb, &GdbSession::message, this, &Debugger::message);
    connect(&m_gdb, &GdbSession::stateChanged, this, [this] {
        // GDB died. Start it again, unless it cannot even do that.
        if (m_enabled && m_gdb.state() == GdbSession::State::Off && m_started.isValid() && m_started.elapsed() > 2000)
            QTimer::singleShot(0, this, [this] { m_enabled && m_gdb.state() == GdbSession::State::Off ? startGdb() : void(); });
    });

    connect(m_stack, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem *item) {
        if (item && !m_filling)
            m_gdb.selectFrame(item->data(0, kNumber).toInt());
    });
    connect(m_locals, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem *item) {
        m_open << pathOf(item);
        openItem(item);
    });
    connect(m_locals, &QTreeWidget::itemCollapsed, this, [this](QTreeWidgetItem *item) { m_open.remove(pathOf(item)); });
    connect(&m_gdb, &GdbSession::stateChanged, this, [this] {
        if (m_gdb.state() != GdbSession::State::Halted)
            m_breaks->setHit(0);
    });
    connect(m_breaks, &BreakpointPanel::addRequested, this, &Debugger::addBreakpoint);
    connect(m_breaks, &BreakpointPanel::removeRequested, &m_gdb, &GdbSession::removeBreakpoint);
    connect(m_breaks, &BreakpointPanel::enableRequested, &m_gdb, &GdbSession::setEnabled);
    connect(m_breaks, &BreakpointPanel::conditionRequested, &m_gdb, &GdbSession::setCondition);
    connect(m_breaks, &BreakpointPanel::logRequested, &m_gdb, &GdbSession::setLog);
    connect(m_breaks, &BreakpointPanel::openRequested, this, [this](int number) {
        for (const auto &b : m_gdb.breakpoints())
            if (b.number == number && !b.file.isEmpty()) {
                emit sourceWanted();
                m_source->open(b.file, b.line);
                return;
            }
    });
}

void Debugger::setEnabled(bool on)
{
    if (on == m_enabled)
        return;
    m_enabled = on;
    if (on)
        startGdb();
    else
        m_gdb.quit();
}

void Debugger::setElf(const QString &path)
{
    m_programs = {{path, 0}};
    m_shownElf = path;
    if (path != m_elf) {
        m_elf = path;
        m_gdb.setPaths(PathMap(PathMap::load(), m_elf)); // files can be opened without GDB
        m_source->closeAll();
        m_open.clear();
        m_kept.clear();
        const auto all = QSettings().value(QStringLiteral("breakpoints")).toMap();
        for (const QVariant &v : all[m_elf].toList()) {
            const QVariantList b = v.toList();
            if (b.size() == 4 || b.size() == 6 || b.size() == 7) { // 4: from before there were others than lines, 6: before messages
                m_kept.push_back({0, b[0].toString(), b[1].toInt(), b[2].toString(), b[3].toBool(), 0,
                                  GdbSession::Breakpoint::Kind(b.value(4).toInt()), b.value(5).toString(), {}, {}, b.value(6).toString()});
            }
        }
    }
    if (m_enabled)
        startGdb();
}

void Debugger::setPrograms(const std::vector<GdbSession::ProgramFile> &programs)
{
    if (programs.empty())
        return;
    m_programs = programs;
    updateElfTime();
    m_gdb.setPrograms(programs);
}

void Debugger::updateElfTime()
{
    // It is not known which of them a file belongs to, so go by the newest.
    QDateTime newest;
    for (const auto &p : m_programs)
        if (const auto time = QFileInfo(p.elf).lastModified(); !newest.isValid() || time > newest)
            newest = time;
    m_source->setElfTime(newest);
}

void Debugger::startGdb()
{
    if (m_elf.isEmpty())
        return;
    const QString configured = QSettings().value(QStringLiteral("gdb")).toString();
    const QString gdb = configured.isEmpty() ? GdbSession::findGdb() : configured;
    if (gdb.isEmpty()) {
        emit message(tr("Source debugging needs arm-none-eabi-gdb or gdb-multiarch, and neither is installed"));
        return;
    }
    updateElfTime();
    m_started.start();
    m_gdb.start(gdb, m_programs);
    m_gdb.setPaths(PathMap(PathMap::load(), m_elf));
    m_restoring = true; // so that the list is not saved half full
    for (const auto &b : std::vector(m_kept))
        m_gdb.addBreakpoint(b);
    // Its answer comes after those for the breakpoints.
    m_gdb.codeLines({}, [this](const QSet<int> &) {
        m_restoring = false;
        showBreakpoints();
    });
}

void Debugger::setPathRules(const std::vector<PathMap::Rule> &rules)
{
    PathMap::save(rules);
    m_gdb.setPaths(PathMap(rules, m_elf));
}

bool Debugger::learnPath(const QString &file, const QString &now)
{
    const QString inElf = m_gdb.nameInElf(file);
    auto rule = PathMap::learn(inElf, now);
    if (!rule) {
        emit message(tr("%1 is not the same file as %2").arg(QFileInfo(now).fileName(), PathMap::tidy(inElf)));
        return false;
    }
    rule->elf = m_elf;
    auto rules = PathMap::load();
    std::erase_if(rules, [&](const auto &r) { return PathMap::tidy(r.from) == rule->from && r.elf == rule->elf; });
    rules.push_back(*rule);
    setPathRules(rules);
    emit message(tr("Looking for %1 in %2 from now on").arg(rule->from, rule->to));
    m_source->open(m_gdb.localName(inElf));
    return true;
}

void Debugger::editPaths()
{
    PathDialog dialog(PathMap::load(), m_elf, m_gdb.sourcesInElf(), m_source);
    if (dialog.exec() == QDialog::Accepted)
        setPathRules(dialog.rules());
}

bool Debugger::hasBreakpoints() const
{
    for (const auto &b : m_gdb.breakpoints())
        if (b.enabled)
            return true;
    return false;
}

void Debugger::toggleBreakpoint(const QString &file, int line)
{
    if (m_gdb.state() == GdbSession::State::Off)
        return;
    for (const auto &b : m_gdb.breakpoints())
        if (b.file == file && b.line == line) {
            m_gdb.removeBreakpoint(b.number);
            return;
        }
    m_gdb.addBreakpoint(file, line);
    emit breakpointAdded();
}

void Debugger::addBreakpoint(const QString &expression, GdbSession::Breakpoint::Kind kind, const QString &log)
{
    if (m_gdb.state() == GdbSession::State::Off)
        return;
    GdbSession::Breakpoint b;
    b.kind = kind;
    b.expression = expression;
    b.log = log;
    if (!log.isEmpty())
        emit logWanted();
    m_gdb.addBreakpoint(b);
    emit breakpointAdded();
}

void Debugger::toggleBreakpointAtCursor()
{
    if (const auto *edit = m_source->current())
        toggleBreakpoint(edit->path(), edit->cursorLine());
}

void Debugger::setUpEdit(SourceEdit *edit)
{
    connect(edit, &SourceEdit::marginClicked, this, [this, edit](int line) { toggleBreakpoint(edit->path(), line); });
    connect(edit, &SourceEdit::marginMenu, this, [this, edit](int line, const QPoint &pos) {
        for (const auto &b : m_gdb.breakpoints())
            if (b.file == edit->path() && b.line == line) {
                breakpointMenu(b.number, pos);
                return;
            }
        if (m_gdb.state() == GdbSession::State::Off)
            return;
        QMenu menu;
        menu.addAction(tr("Breakpoint here"), this, [=, this] { toggleBreakpoint(edit->path(), line); });
        menu.addAction(tr("Log a message here…"), this, [=, this] { askLog(edit->path(), line); });
        menu.exec(pos);
    });
    connect(edit, &SourceEdit::hovered, this, [this, edit](const QString &expression, const QPoint &pos) { emit hovered(edit, expression, pos); });
    connect(edit, &SourceEdit::definitionWanted, this, &Debugger::goToDefinition);
    connect(edit, &SourceEdit::wordMenu, this, [this, edit](const QString &expression, int line, const QPoint &pos) {
        QMenu menu(edit);
        if (!expression.isEmpty()) {
            menu.addAction(tr("Go to the definition of %1").arg(expression.section(QRegularExpression(QStringLiteral("[.>:]")), -1).trimmed()), this,
                           [this, expression, line] { goToDefinition(expression, line); });
            menu.addSeparator();
        }
        if (!expression.isEmpty())
            emit expressionMenu(&menu, expression);
        const auto *copy = menu.addAction(tr("Copy"), edit, &QPlainTextEdit::copy);
        const_cast<QAction *>(copy)->setEnabled(edit->textCursor().hasSelection());
        menu.exec(pos);
    });
    m_gdb.codeLines(edit->path(), [edit = QPointer(edit)](const QSet<int> &lines) {
        if (edit)
            edit->setCodeLines(lines);
    });
    updateMarks();
}

void Debugger::goToDefinitionAtCursor()
{
    if (const auto *edit = m_source->current())
        goToDefinition(edit->cursorExpression(), edit->cursorLine());
}

void Debugger::goToDefinition(const QString &expression, int line)
{
    const auto *edit = m_source->current();
    if (!edit || expression.isEmpty())
        return;
    std::vector<probe::Definition> all;
    try {
        const QString here = PathMap::tidy(m_gdb.nameInElf(edit->path()));
        // The program that this file is part of knows best.
        QStringList elfs{m_shownElf};
        for (const auto &p : m_programs)
            if (!elfs.contains(p.elf))
                elfs << p.elf;
        for (const QString &elf : std::as_const(elfs)) {
            bool part = false;
            auto found = probe::findDefinitions(elf.toStdString(), expression.toStdString(), line, [&](const std::string &file) {
                const bool is = PathMap::tidy(QString::fromStdString(file)) == here;
                part = part || is;
                return is;
            });
            if (!found.empty() && (part || all.empty()))
                all = std::move(found);
            if (part && !all.empty())
                break;
        }
    } catch (const std::exception &e) {
        emit message(QString::fromLocal8Bit(e.what()));
        return;
    }
    if (all.empty()) {
        emit message(tr("%1 is not in the debug info. Macros are not, nor what the compiler left out.").arg(expression));
        return;
    }
    const auto go = [this](const probe::Definition &d) {
        if (m_source->jump(m_gdb.localName(PathMap::tidy(QString::fromStdString(d.file))), d.line, QString::fromStdString(d.name)) && d.declared)
            emit message(tr("This only declares %1. Its definition has no debug info.").arg(QString::fromStdString(d.name)));
    };
    if (all.size() == 1) {
        go(all[0]);
        return;
    }
    auto *menu = new QMenu(m_source);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    for (const auto &d : all) {
        const QString file = PathMap::tidy(QString::fromStdString(d.file));
        menu->addAction(QStringLiteral("%1:%2  –  %3").arg(PathMap::fileName(file)).arg(d.line).arg(file.section(QLatin1Char('/'), 0, -2)), this, [go, d] { go(d); });
    }
    menu->popup(QCursor::pos());
}

void Debugger::showPlace(const QString &file, int line, const QString &name)
{
    emit sourceWanted();
    m_source->jump(m_gdb.localName(PathMap::tidy(file)), line, name);
}

void Debugger::breakpointMenu(int number, const QPoint &globalPos)
{
    const auto &all = m_gdb.breakpoints();
    const auto it = std::find_if(all.begin(), all.end(), [&](const auto &b) { return b.number == number; });
    if (it == all.end())
        return;
    const bool enabled = it->enabled;
    QMenu menu;
    menu.addAction(tr("Condition…"), this, [this, number] { askCondition(number); });
    if (it->kind == GdbSession::Breakpoint::Kind::Code) {
        const QString file = it->file, log = it->log;
        const int line = it->line;
        if (!file.isEmpty())
            menu.addAction(log.isEmpty() ? tr("Log a message instead…") : tr("Message…"), this, [=, this] { askLog(file, line); });
        if (!log.isEmpty())
            menu.addAction(tr("Stop instead"), this, [=, this] { m_gdb.setLog(number, {}); });
    }
    menu.addAction(enabled ? tr("Disable") : tr("Enable"), this, [=, this] { m_gdb.setEnabled(number, !enabled); });
    menu.addAction(tr("Remove"), this, [this, number] { m_gdb.removeBreakpoint(number); });
    menu.exec(globalPos);
}

void Debugger::askCondition(int number)
{
    QString old;
    for (const auto &b : m_gdb.breakpoints())
        if (b.number == number)
            old = b.condition;
    bool ok = false;
    const QString text = QInputDialog::getText(m_source, tr("Breakpoint condition"),
        tr("Stop only if this is true, for example  i == 3 && motor.speed > 100\n"
           "The core halts briefly every time it gets there, to check."), QLineEdit::Normal, old, &ok);
    if (ok)
        m_gdb.setCondition(number, text.trimmed());
}

void Debugger::askLog(const QString &file, int line)
{
    const auto at = [&](const auto &b) { return b.file == file && b.line == line; };
    const auto find = [&]() -> const GdbSession::Breakpoint * {
        const auto &all = m_gdb.breakpoints();
        const auto it = std::find_if(all.begin(), all.end(), at);
        return it == all.end() ? nullptr : &*it;
    };
    const auto *old = find();
    bool ok = false;
    const QString text = QInputDialog::getText(m_source, tr("Log a message"),
        tr("What to write to the log each time the program gets here, for example  speed is {motor.speed}\n"
           "Local variables work too. The core halts briefly every time, and goes on by itself."), QLineEdit::Normal, old ? old->log : QString(), &ok).trimmed();
    if (!ok || text.isEmpty())
        return;
    emit logWanted();
    if (const auto *b = find()) { // others may have come and gone meanwhile
        m_gdb.setLog(b->number, text);
        return;
    }
    GdbSession::Breakpoint b;
    b.file = file;
    b.line = line;
    b.log = text;
    m_gdb.addBreakpoint(b);
    emit breakpointAdded();
}

void Debugger::showFrames()
{
    m_breaks->setHit(m_gdb.stopBreakpoint());
    m_taskName->setText(tr("Waiting task: %1").arg(m_gdb.shownTask()));
    m_taskBar->setVisible(!m_gdb.shownTask().isEmpty());
    const QSignalBlocker block(m_stack);
    m_filling = true;
    m_stack->clear();
    const auto &frames = m_gdb.frames();
    for (const auto &f : frames) {
        const QString address = QStringLiteral("0x%1").arg(f.address, 8, 16, QLatin1Char('0'));
        auto *item = new QTreeWidgetItem(m_stack, {f.function.isEmpty() ? address : f.function,
            f.file.isEmpty() ? address : QStringLiteral("%1:%2").arg(QFileInfo(f.file).fileName()).arg(f.line)});
        item->setData(0, kNumber, f.level);
        item->setToolTip(1, QStringLiteral("%1 %2").arg(address, f.file));
        if (f.level == m_gdb.currentFrame())
            m_stack->setCurrentItem(item);
    }
    m_stack->resizeColumnToContents(0);
    m_filling = false;
    if (frames.empty()) {
        m_source->setCurrentPlace({}, 0, true);
        return;
    }
    const auto &f = frames[size_t(m_gdb.currentFrame())];
    const QString function = f.function;
    if (function != m_function) // nothing to compare with
        m_values.clear();
    m_function = function;
    m_source->setCurrentPlace(f.file, f.line, m_gdb.currentFrame() == 0 && m_gdb.shownTask().isEmpty());
}

QString Debugger::pathOf(const QTreeWidgetItem *item)
{
    QString path;
    for (; item; item = item->parent())
        path = item->text(0) + QLatin1Char('/') + path;
    return path;
}

void Debugger::fill(QTreeWidgetItem *parent, const std::vector<GdbSession::Value> &values)
{
    for (const auto &v : values) {
        auto *item = new QTreeWidgetItem(parent, {v.name, v.value, v.type});
        item->setToolTip(1, v.value);
        item->setData(0, kHandle, v.handle);
        const QString path = pathOf(item);
        if (!v.value.isEmpty()) {
            if (const auto old = m_previous.constFind(path); old != m_previous.constEnd() && *old != v.value) {
                QFont bold = m_locals->font();
                bold.setBold(true);
                item->setFont(1, bold);
            }
            m_values[path] = v.value;
        }
        if (v.expandable) {
            item->setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator);
            if (m_open.contains(path)) {
                item->setExpanded(true);
                openItem(item);
            }
        }
    }
}

void Debugger::openItem(QTreeWidgetItem *item)
{
    const QString handle = item->data(0, kHandle).toString();
    if (handle.isEmpty() || item->childCount() > 0)
        return;
    item->setData(0, kHandle, QString()); // ask once
    // The session drops the answer if the core moves on first, and only then are items deleted.
    m_gdb.children(handle, [this, item](const std::vector<GdbSession::Value> &values) {
        const QSignalBlocker block(m_locals);
        fill(item, values);
    });
}

void Debugger::showLocals()
{
    const QSignalBlocker block(m_locals);
    m_locals->clear();
    if (m_gdb.state() != GdbSession::State::Halted)
        return; // but keep the values, to compare with after a step
    m_previous = std::exchange(m_values, {});
    fill(m_locals->invisibleRootItem(), m_gdb.locals());
    m_locals->resizeColumnToContents(0);
}

void Debugger::showBreakpoints()
{
    if (m_restoring)
        return;
    m_breaks->show(m_gdb.breakpoints());
    updateMarks();
    if (m_gdb.state() != GdbSession::State::Off) {
        m_kept = m_gdb.breakpoints();
        save();
    }
}

void Debugger::updateMarks()
{
    for (auto *edit : m_source->all()) {
        QHash<int, SourceEdit::Mark> marks;
        for (const auto &b : m_gdb.breakpoints())
            if (b.file == edit->path())
                marks[b.line] = !b.enabled ? SourceEdit::Mark::Off
                              : !b.log.isEmpty() ? SourceEdit::Mark::Log
                              : b.condition.isEmpty() ? SourceEdit::Mark::On : SourceEdit::Mark::Conditional;
        edit->setMarks(marks);
    }
}

void Debugger::save() const
{
    QSettings settings;
    auto all = settings.value(QStringLiteral("breakpoints")).toMap();
    QVariantList list;
    for (const auto &b : m_kept)
        list << QVariant(QVariantList{b.file, b.line, b.condition, b.enabled, int(b.kind), b.expression, b.log});
    if (all.value(m_elf).toList() == list)
        return;
    list.isEmpty() ? void(all.remove(m_elf)) : void(all[m_elf] = list);
    settings.setValue(QStringLiteral("breakpoints"), all);
}
