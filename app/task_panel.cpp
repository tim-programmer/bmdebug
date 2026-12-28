#include "app/task_panel.h"

#include <QApplication>
#include <QFont>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QSortFilterProxyModel>
#include <QStyledItemDelegate>
#include <QTreeView>
#include <QVBoxLayout>

namespace {

constexpr double kNearlyFull = 0.9;

// Draws how full a stack is behind the numbers.
class StackDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        const QVariant fill = index.data(TaskModel::FillRole);
        if (fill.isValid() && !(option.state & QStyle::State_Selected)) {
            QRect r = option.rect.adjusted(1, 2, -1, -2);
            QColor color = option.palette.color(QPalette::Highlight);
            color.setAlphaF(0.12f);
            painter->fillRect(r, color);
            r.setWidth(qRound(r.width() * std::clamp(fill.toDouble(), 0.0, 1.0)));
            color.setAlphaF(0.35f);
            painter->fillRect(r, color);
        }
        QStyledItemDelegate::paint(painter, option, index);
    }
};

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
        const QString names[] = {tr("Task"), tr("State"), tr("Priority"), tr("Waiting for"), tr("Ticks left"), tr("Stack now"), tr("Stack peak")};
        return names[section];
    }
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
    const bool full = stack && t.stackSize && *stack >= kNearlyFull * *t.stackSize;
    switch (role) {
    case Qt::DisplayRole:
        switch (index.column()) {
        case Name: return QString::fromUtf8(t.name);
        case State: return stateText(t.state);
        case Priority:
            return t.priority == t.basePriority ? locale.toString(t.priority) : tr("%1 (own %2)").arg(t.priority).arg(t.basePriority);
        case WaitingFor: return QString::fromStdString(t.waitingFor);
        case TicksLeft: return t.ticksLeft ? locale.toString(*t.ticksLeft) : QString();
        default:
            return !stack ? QString() : t.stackSize ? tr("%L1 of %L2").arg(*stack).arg(*t.stackSize) : locale.toString(*stack);
        }
    case SortRole:
        switch (index.column()) {
        case Name: return QString::fromUtf8(t.name).toLower();
        case State: return int(t.state);
        case Priority: return t.priority;
        case WaitingFor: return QString::fromStdString(t.waitingFor);
        case TicksLeft: return t.ticksLeft ? double(*t.ticksLeft) : 1e12;
        default: return data(index, FillRole).isValid() ? data(index, FillRole) : QVariant(-1.0);
        }
    case FillRole:
        return stack && t.stackSize ? QVariant(double(*stack) / *t.stackSize) : QVariant();
    case Qt::DecorationRole:
        return full ? QVariant(QIcon::fromTheme(QStringLiteral("dialog-warning"))) : QVariant();
    case Qt::ToolTipRole:
        if (full)
            return tr("Less than a tenth of this stack was left");
        if (index.column() == Priority && t.priority != t.basePriority)
            return tr("Raised because a more urgent task waits for a mutex that this one holds");
        if (index.column() == Name)
            return tr("Control block at 0x%1").arg(t.id, 8, 16, QLatin1Char('0'));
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
    auto *delegate = new StackDelegate(this);
    m_table->setItemDelegateForColumn(TaskModel::StackNow, delegate);
    m_table->setItemDelegateForColumn(TaskModel::StackPeak, delegate);
    // Wide enough for what usually goes there, so that columns do not move with the values.
    const auto wide = [this](const char *text) { return m_table->fontMetrics().horizontalAdvance(QLatin1String(text)) + 24; };
    const char *const samples[] = {"configTASK_NAME", "suspended", "10 (own 10)", "data in queue g_commands.full", "Ticks left...", "10,000 of 10,000", "10,000 of 10,000"};
    for (int c = 0; c < TaskModel::Columns; c++)
        m_table->setColumnWidth(c, wide(samples[c]));
    m_table->header()->setStretchLastSection(false);

    m_summary = new QLabel;
    m_hints = new QLabel;
    m_hints->setWordWrap(true);
    m_hints->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_hints->hide();
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addWidget(m_summary);
    layout->addWidget(m_table);
    layout->addWidget(m_hints);
    clear();
}

void TaskPanel::show(const probe::Rtos &rtos)
{
    m_model->setTasks(rtos.tasks());
    const QString name = QString::fromStdString(rtos.name());
    m_summary->setText(!rtos.started() ? tr("%1 has not started yet").arg(name)
                       : rtos.complete() ? tr("%1, %2 tasks, tick %L3").arg(name).arg(rtos.tasks().size()).arg(rtos.ticks())
                                         : tr("%1, looking for tasks…").arg(name));
    QStringList lines;
    for (const auto &h : rtos.hints())
        lines << QString::fromStdString(h);
    m_hints->setText(lines.isEmpty() ? QString() : tr("To see more, set in FreeRTOSConfig.h:") + QLatin1Char('\n') + lines.join(QLatin1Char('\n')));
    m_hints->setVisible(!lines.isEmpty());
}

void TaskPanel::clear()
{
    m_model->setTasks({});
    m_summary->setText(tr("Start sampling to see the tasks"));
    m_hints->hide();
}

void TaskPanel::setLive(bool live) { m_model->setLive(live); }
