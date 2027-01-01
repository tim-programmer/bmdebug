#include "app/task_panel.h"
#include "app/bar_delegate.h"
#include "app/task_load.h"

#include <QApplication>
#include <QCheckBox>
#include <QFont>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QLocale>
#include <QSortFilterProxyModel>
#include <QTreeView>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

namespace {

constexpr double kNearlyFull = 0.9;

QString stateText(probe::RtosTask::State state)
{
    using State = probe::RtosTask::State;
    switch (state) {
    case State::Running: return TaskModel::tr("running");
    case State::Ready: return TaskModel::tr("ready");
    case State::Blocked: return TaskModel::tr("waiting");
    case State::Suspended: return TaskModel::tr("suspended");
    case State::Deleted: return TaskModel::tr("deleted");
    }
    return {};
}

} // namespace

void TaskModel::setTasks(const std::vector<probe::RtosTask> &tasks)
{
    // Rows of tasks that stay must stay too, or the selection would be lost.
    size_t row = 0;
    for (const auto &t : tasks) {
        while (row < m_tasks.size() && m_tasks[row].id < t.id) {
            beginRemoveRows({}, int(row), int(row));
            m_tasks.erase(m_tasks.begin() + ptrdiff_t(row));
            endRemoveRows();
        }
        if (row < m_tasks.size() && m_tasks[row].id == t.id) {
            m_tasks[row] = t;
        } else {
            beginInsertRows({}, int(row), int(row));
            m_tasks.insert(m_tasks.begin() + ptrdiff_t(row), t);
            endInsertRows();
        }
        row++;
    }
    if (row < m_tasks.size()) {
        beginRemoveRows({}, int(row), int(m_tasks.size()) - 1);
        m_tasks.resize(row);
        endRemoveRows();
    }
    if (row > 0)
        emit dataChanged(index(0, 0), index(int(row) - 1, Columns - 1));
}

void TaskModel::setLoad(std::map<uint32_t, double> load)
{
    m_load = std::move(load);
    if (!m_tasks.empty())
        emit dataChanged(index(0, Load), index(rowCount() - 1, Load));
}

void TaskModel::setLive(bool live)
{
    if (m_live == live)
        return;
    m_live = live;
    if (!m_tasks.empty())
        emit dataChanged(index(0, 0), index(rowCount() - 1, Columns - 1));
}

QVariant TaskModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal)
        return {};
    if (role == Qt::DisplayRole) {
        const QString names[] = {tr("Task"), tr("State"), tr("Priority"), tr("CPU"), tr("Waiting for"), tr("Ticks left"), tr("Stack now"), tr("Stack peak"), tr("No.")};
        return names[section];
    }
    if (role == Qt::ToolTipRole && section == Load)
        return tr("Share of the core's time over the last second, or over the visible part of a frozen plot.\n"
                  "Interrupts count for the task that they interrupt, unless they have a row of their own.\n"
                  "Without the timeline it comes from the kernel's own run-time counters, if it has them.");
    if (role == Qt::ToolTipRole && section == Number)
        return tr("Counts up with every task that is created, so it tells apart two of the same name");
    if (role == Qt::ToolTipRole && section == StackNow)
        return tr("Bytes in use when the task last stopped running");
    if (role == Qt::ToolTipRole && section == StackPeak)
        return tr("The most bytes the task has ever used");
    return {};
}

QVariant TaskModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid())
        return {};
    const probe::RtosTask &t = m_tasks[size_t(index.row())];
    const QLocale locale;
    const auto stack = index.column() == StackNow ? t.stackUsed : index.column() == StackPeak ? t.stackPeak : std::nullopt;
    const auto load = index.column() == Load ? m_load.find(t.id) : m_load.end();
    const bool full = stack && t.stackSize && *stack >= kNearlyFull * *t.stackSize;
    if (isInterrupt(t.id)) { // no task
        if (role == Qt::DisplayRole && index.column() != Name && index.column() != Load)
            return {};
        if (role == Qt::ToolTipRole && t.id != kInterrupts)
            return t.id < 16 ? tr("Exception %1").arg(t.id) : tr("Interrupt %1, number %2 in the vector table").arg(t.id - 16).arg(t.id);
        if (role == Qt::ToolTipRole)
            return tr("Time in handlers of interrupts and exceptions, also those of the system tick and of switching tasks");
    }
    switch (role) {
    case Qt::DisplayRole:
        switch (index.column()) {
        case Name: return QString::fromUtf8(t.name);
        case State: return stateText(t.state);
        case Priority:
            return !t.id ? QString() : t.priority == t.basePriority ? locale.toString(t.priority) : tr("%1 (own %2)").arg(t.priority).arg(t.basePriority);
        case Load:
            return m_load.empty() ? QString() : load == m_load.end() ? QStringLiteral("–")
                   : load->second < 0.001 ? tr("< 0.1%") : tr("%L1%").arg(100 * load->second, 0, 'f', 1);
        case WaitingFor: return QString::fromStdString(t.waitingFor);
        case TicksLeft: return t.ticksLeft ? locale.toString(*t.ticksLeft) : QString();
        case Number: return t.number ? QString::number(*t.number) : QString();
        default:
            return !stack ? QString() : t.stackSize ? tr("%L1 of %L2").arg(*stack).arg(*t.stackSize) : locale.toString(*stack);
        }
    case SortRole:
        switch (index.column()) {
        case Name: return QString::fromUtf8(t.name).toLower();
        case State: return int(t.state);
        case Priority: return m_lowIsUrgent && !isInterrupt(t.id) ? -double(t.priority) : double(t.priority); // the most urgent is the highest
        case Load: return load == m_load.end() ? 0.0 : load->second;
        case WaitingFor: return QString::fromStdString(t.waitingFor);
        case TicksLeft: return t.ticksLeft ? double(*t.ticksLeft) : 1e12;
        case Number: return t.number.value_or(0);
        default: return data(index, FillRole).isValid() ? data(index, FillRole) : QVariant(-1.0);
        }
    case FillRole:
        if (load != m_load.end())
            return load->second;
        return stack && t.stackSize ? QVariant(double(*stack) / *t.stackSize) : QVariant();
    case Qt::DecorationRole:
        return full ? QVariant(QIcon::fromTheme(QStringLiteral("dialog-warning"))) : QVariant();
    case Qt::ToolTipRole:
        if (full)
            return tr("Less than a tenth of this stack was left");
        if (index.column() == Priority && t.priority != t.basePriority)
            return tr("Raised because a more urgent task waits for a mutex that this one holds");
        if (!t.id)
            return index.column() == Name ? tr("When no task has anything to do. The kernel has no task for that.") : QVariant();
        if (index.column() == Name)
            return tr("Double-click for the call stack\nControl block at 0x%1").arg(t.id, 8, 16, QLatin1Char('0'));
        return index.column() == WaitingFor ? data(index, Qt::DisplayRole) : QVariant();
    case Qt::FontRole:
        if (t.state == probe::RtosTask::State::Running) {
            QFont font = QApplication::font();
            font.setBold(true);
            return font;
        }
        return {};
    case Qt::ForegroundRole:
        if (!m_live || t.state == probe::RtosTask::State::Deleted)
            return QApplication::palette().brush(QPalette::Disabled, QPalette::Text);
        return {};
    }
    return {};
}

TaskPanel::TaskPanel(QWidget *parent) : QWidget(parent)
{
    m_model = new TaskModel(this);
    auto *sorted = new QSortFilterProxyModel(this);
    sorted->setSourceModel(m_model);
    sorted->setSortRole(TaskModel::SortRole);
    m_table = new QTreeView;
    m_table->setModel(sorted);
    m_table->setRootIsDecorated(false);
    m_table->setUniformRowHeights(true);
    m_table->setAllColumnsShowFocus(true);
    m_table->setSortingEnabled(true);
    m_table->sortByColumn(TaskModel::Priority, Qt::DescendingOrder);
    auto *delegate = new BarDelegate(TaskModel::FillRole, this);
    m_table->setItemDelegateForColumn(TaskModel::Load, delegate);
    m_table->setItemDelegateForColumn(TaskModel::StackNow, delegate);
    m_table->setItemDelegateForColumn(TaskModel::StackPeak, delegate);
    // Wide enough for what usually goes there, so that columns do not move with the values.
    const auto wide = [this](const char *text) { return m_table->fontMetrics().horizontalAdvance(QLatin1String(text)) + 24; };
    const char *const samples[] = {"configTASK_NAME", "suspended", "10 (own 10)", "100.0%", "data in queue g_commands.full", "Ticks left...", "10,000 of 10,000", "10,000 of 10,000", "10000"};
    for (int c = 0; c < TaskModel::Columns; c++)
        m_table->setColumnWidth(c, wide(samples[c]));
    m_table->header()->setStretchLastSection(false);
    m_table->setColumnHidden(TaskModel::Number, true); // until there are some

    const auto request = [this](const QModelIndex &index) {
        if (!index.isValid())
            return;
        if (const auto &t = m_model->task(static_cast<QSortFilterProxyModel *>(m_table->model())->mapToSource(index).row()); !isInterrupt(t.id))
            emit stackRequested(t);
    };
    connect(m_table, &QTreeView::activated, this, request); // double click, or Enter
    m_table->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_table, &QWidget::customContextMenuRequested, this, [this, request](const QPoint &pos) {
        const QPersistentModelIndex index = m_table->indexAt(pos);
        if (!index.isValid())
            return;
        QMenu menu(this);
        const QAction *stack = menu.addAction(tr("Show the call stack"));
        if (menu.exec(m_table->viewport()->mapToGlobal(pos)) == stack)
            request(index);
    });

    m_summary = new QLabel;
    m_hints = new QLabel;
    m_hints->setWordWrap(true);
    m_hints->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_hints->hide();
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    m_timeline = new QCheckBox(tr("CPU load and timeline"));
    m_timeline->setChecked(true);
    m_timeline->setToolTip(tr("Samples which task is running, along with the plotted variables, and shows it below them.\n"
                              "This slows sampling as much as plotting one more variable. Without it, the CPU load\n"
                              "is still shown if the program has configGENERATE_RUN_TIME_STATS."));
    connect(m_timeline, &QCheckBox::toggled, this, &TaskPanel::showSummary);
    connect(m_timeline, &QCheckBox::toggled, this, &TaskPanel::timelineChanged);
    m_interrupts = new QCheckBox(tr("Interrupts"));
    m_interrupts->setToolTip(tr("Also samples whether an interrupt is active, and gives them a row and a line of their own.\n"
                                "Without it, they count for the task that they interrupt, often the idle task.\n"
                                "This slows sampling as much as plotting one more variable."));
    connect(m_interrupts, &QCheckBox::toggled, this, &TaskPanel::showTasks);
    connect(m_interrupts, &QCheckBox::toggled, this, &TaskPanel::interruptsChanged);
    connect(m_timeline, &QCheckBox::toggled, this, [this] {
        m_interrupts->setEnabled(timeline());
        showTasks();
    });
    auto *top = new QHBoxLayout;
    top->addWidget(m_summary, 1);
    top->addWidget(m_timeline);
    top->addWidget(m_interrupts);
    layout->addLayout(top);
    layout->addWidget(m_table);
    layout->addWidget(m_hints);
    clear();
}

void TaskPanel::show(const probe::Rtos &rtos)
{
    m_model->setLowIsUrgent(rtos.lowIsUrgent());
    m_tasks = rtos.tasks();
    showTasks();
    if (!rtos.tasks().empty())
        m_table->setColumnHidden(TaskModel::Number, !rtos.tasks().front().number);
    m_counted = rtos.complete() && !rtos.tasks().empty() && rtos.tasks().front().runTime;
    const QString name = QString::fromStdString(rtos.name());
    m_state = !rtos.doubt().empty() ? tr("%1: this makes no sense, as %2").arg(name, QString::fromStdString(rtos.doubt()))
                       : !rtos.started() ? tr("%1 has not started yet").arg(name)
                       : rtos.complete() ? tr("%1, %2 tasks, tick %L3").arg(name).arg(rtos.tasks().size()).arg(rtos.ticks())
                                         : tr("%1, %2 of %3 tasks so far, tick %L4").arg(name).arg(rtos.tasks().size()).arg(rtos.count()).arg(rtos.ticks());
    showSummary();
    QStringList lines;
    for (const auto &h : rtos.hints())
        lines << QString::fromStdString(h);
    m_hints->setText(lines.isEmpty() ? QString() : tr("To see more, set in %1:").arg(QString::fromStdString(rtos.settings())) + QLatin1Char('\n') + lines.join(QLatin1Char('\n')));
    if (!rtos.doubt().empty())
        m_hints->setText(tr("Perhaps the target runs another program than this ELF, or another build of it. Or something has written over the kernel's variables."));
    m_hints->setVisible(!m_hints->text().isEmpty());
}

void TaskPanel::clear()
{
    m_tasks.clear();
    m_interruptLoad = false;
    m_interruptNames.clear();
    showTasks();
    setLoad({});
    m_state = tr("Connect to see the tasks");
    showSummary();
    m_hints->hide();
}

void TaskPanel::setLive(bool live, bool recorded)
{
    m_model->setLive(live);
    if (std::exchange(m_sampling, live && !recorded) != m_sampling)
        showSummary();
}

void TaskPanel::setLoad(const std::map<uint32_t, double> &load)
{
    const double all = interruptLoad(load);
    if (std::exchange(m_interruptLoad, all > 0) != (all > 0))
        showTasks();
    auto shares = load;
    if (all > 0)
        shares[kInterrupts] = all;
    m_model->setLoad(shares);
    double idle = 0;
    bool known = false;
    for (int row = 0; row < m_model->rowCount(); row++)
        if (const auto &t = m_model->task(row); t.idle) {
            known = true;
            if (const auto it = load.find(t.id); it != load.end())
                idle += it->second;
        }
    m_busy = load.empty() || !known ? QString() : tr("CPU %1% busy").arg(100 * (1 - idle), 0, 'f', 0);
    showSummary();
}

void TaskPanel::showTasks()
{
    auto rows = m_tasks;
    if (!rows.empty() && (interrupts() || m_interruptLoad)) {
        probe::RtosTask all;
        all.id = kInterrupts;
        all.name = tr("(interrupts)").toStdString();
        all.priority = 1000001; // not shown, but keeps them at the top
        std::vector<probe::RtosTask> first{all};
        for (const auto &[number, name] : m_interruptNames) {
            all.id = number;
            all.name = "    " + name.toStdString();
            all.priority = 1000000;
            first.push_back(all);
        }
        rows.insert(rows.begin(), first.begin(), first.end());
        std::stable_sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
    }
    m_model->setTasks(rows);
}

void TaskPanel::setInterruptNames(const std::map<uint32_t, QString> &names)
{
    if (names == m_interruptNames)
        return;
    m_interruptNames = names;
    showTasks();
}

bool TaskPanel::interrupts() const { return timeline() && m_interrupts->isChecked() && m_canInterrupts; }

void TaskPanel::setInterrupts(bool on) { m_interrupts->setChecked(on); }

void TaskPanel::showSummary()
{
    QString load = m_busy;
    if (load.isEmpty() && m_sampling && !m_counted && m_model->rowCount() > 0) { // why the column is empty
        if (!m_timeline->isEnabled())
            load = tr("the CPU load of this program cannot be sampled");
        else if (!m_timeline->isChecked())
            load = tr("CPU load is off: tick “%1” to see it").arg(m_timeline->text());
    }
    m_summary->setText(load.isEmpty() ? m_state : m_state + QStringLiteral("  ·  ") + load);
}

bool TaskPanel::timeline() const { return m_timeline->isEnabled() && m_timeline->isChecked(); }

void TaskPanel::setTimeline(bool on) { m_timeline->setChecked(on); }

void TaskPanel::setTimelinePossible(bool possible)
{
    m_timeline->setEnabled(possible);
    m_interrupts->setEnabled(timeline());
    showSummary();
}
