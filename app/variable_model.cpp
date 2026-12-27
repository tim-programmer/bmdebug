#include "app/variable_model.h"

#include <QPixmap>
#include <algorithm>
#include <utility>

namespace {
constexpr uint32_t kGroup = 100;          // elements shown per level of a long array
constexpr uint32_t kSmallArray = 32;      // loaded up front, so that search finds it
constexpr size_t kLoadUpFront = 20'000;   // items
}

QString VariableModel::key(const probe::Variable &v)
{
    return QString::fromStdString(v.name) + QLatin1Char('@') + QString::number(v.address, 16);
}

void VariableModel::setProgram(const probe::Program *program)
{
    clear();
    m_entries.clear();
    m_items.clear();
    m_marked.clear();
    m_program = program;
    setHorizontalHeaderLabels({tr("Name"), tr("Type"), tr("Address")});
    disconnect(this, &QStandardItemModel::itemChanged, this, &VariableModel::changed);
    connect(this, &QStandardItemModel::itemChanged, this, &VariableModel::changed);

    for (const auto &node : program->variables)
        add(invisibleRootItem(), {node, 0, program->childCount(node), false, false});

    // Breadth first, so that one huge nested type cannot use up the whole allowance.
    std::vector<QStandardItem *> queue;
    const auto enqueue = [&](QStandardItem *parent) {
        for (int row = 0; row < parent->rowCount(); row++)
            queue.push_back(parent->child(row));
    };
    enqueue(invisibleRootItem());
    for (size_t i = 0; i < queue.size() && m_entries.size() < kLoadUpFront; i++) {
        const Entry &e = m_entries[size_t(queue[i]->data(EntryRole).toInt())];
        const bool array = program->types[size_t(e.node.type)].kind == probe::TypeInfo::Kind::Array;
        if (e.count == 0 || (array && e.count > kSmallArray))
            continue;
        load(queue[i]);
        enqueue(queue[i]);
    }
}

const VariableModel::Entry *VariableModel::entry(const QModelIndex &index) const
{
    const QStandardItem *item = index.isValid() ? itemFromIndex(index.siblingAtColumn(0)) : nullptr;
    return item ? &m_entries[size_t(item->data(EntryRole).toInt())] : nullptr;
}

bool VariableModel::hasChildren(const QModelIndex &parent) const
{
    if (!parent.isValid())
        return QStandardItemModel::hasChildren(parent);
    const Entry *e = parent.column() == 0 ? entry(parent) : nullptr;
    return e && e->count > 0;
}

bool VariableModel::canFetchMore(const QModelIndex &parent) const
{
    const Entry *e = parent.column() == 0 ? entry(parent) : nullptr;
    return e && e->count > 0 && !e->loaded;
}

void VariableModel::fetchMore(const QModelIndex &parent)
{
    if (canFetchMore(parent))
        load(itemFromIndex(parent));
}

void VariableModel::load(QStandardItem *item)
{
    auto &stored = m_entries[size_t(item->data(EntryRole).toInt())];
    if (stored.loaded)
        return;
    stored.loaded = true;
    const Entry e = stored; // add() may move m_entries
    if (!e.group && e.count > kGroup && m_program->types[size_t(e.node.type)].kind == probe::TypeInfo::Kind::Array) {
        for (uint32_t first = 0; first < e.count; first += std::min(kGroup, e.count - first))
            add(item, {e.node, first, std::min(kGroup, e.count - first), false, true});
        return;
    }
    for (uint32_t i = 0; i < e.count; i++) {
        probe::Node child = m_program->child(e.node, e.first + i);
        const uint32_t count = m_program->childCount(child);
        add(item, {std::move(child), 0, count, false, false});
    }
}

void VariableModel::add(QStandardItem *parent, Entry e)
{
    const auto variable = m_program->scalar(e.node);
    const auto &type = m_program->types[size_t(e.node.type)];
    const QString path = QString::fromStdString(e.node.path);

    auto *name = new QStandardItem(e.group ? QStringLiteral("[%1 … %2]").arg(e.first).arg(e.first + e.count - 1)
                                           : QString::fromStdString(e.node.label));
    QString typeText = e.group ? QString() : QString::fromStdString(type.name);
    if (e.node.bitSize)
        typeText += QStringLiteral(" : %1").arg(e.node.bitSize);
    auto *kind = new QStandardItem(typeText);
    const uint32_t offset = e.group ? e.first * m_program->types[size_t(type.element)].size : 0;
    auto *address = new QStandardItem(QStringLiteral("0x%1").arg(e.node.address + offset, 8, 16, QLatin1Char('0')));

    name->setData(int(m_entries.size()), EntryRole);
    name->setData(path, PathRole);
    name->setToolTip(path);
    kind->setToolTip(typeText);
    if (variable) {
        name->setCheckable(true);
        m_items.insert(key(*variable), name);
        if (const auto it = m_marked.constFind(key(*variable)); it != m_marked.constEnd())
            mark(name, *it);
    } else if (e.count == 0) {
        for (auto *item : {name, kind, address})
            item->setEnabled(false);
        name->setToolTip(tr("%1: cannot be read with a single 32-bit access").arg(path));
    }
    m_entries.push_back(std::move(e));
    parent->appendRow({name, kind, address});
}

void VariableModel::mark(QStandardItem *item, const QColor &color)
{
    const bool was = m_updating;
    m_updating = true;
    if (color.isValid()) {
        QPixmap swatch(12, 12);
        swatch.fill(color);
        item->setData(swatch, Qt::DecorationRole);
    } else {
        item->setData(QVariant(), Qt::DecorationRole);
    }
    item->setCheckState(color.isValid() ? Qt::Checked : Qt::Unchecked);
    m_updating = was;
}

void VariableModel::setMarked(const std::vector<probe::Variable> &variables, const std::vector<QColor> &colors)
{
    const auto old = std::exchange(m_marked, {});
    for (size_t i = 0; i < variables.size(); i++)
        m_marked.insert(key(variables[i]), colors[i]);
    for (auto it = old.begin(); it != old.end(); ++it)
        if (auto *item = m_items.value(it.key()); item && !m_marked.contains(it.key()))
            mark(item, {});
    for (auto it = m_marked.begin(); it != m_marked.end(); ++it)
        if (auto *item = m_items.value(it.key()))
            mark(item, it.value());
}

void VariableModel::changed(QStandardItem *item)
{
    if (m_updating || !item->isCheckable())
        return;
    const auto variable = m_program->scalar(m_entries[size_t(item->data(EntryRole).toInt())].node);
    const bool on = item->checkState() == Qt::Checked;
    if (!variable || on == m_marked.contains(key(*variable)))
        return;
    emit toggled(*variable, on);
    // The receiver may have said no, so show what is really ticked.
    mark(item, m_marked.value(key(*variable)));
}

QList<QPersistentModelIndex> VariableModel::ancestorsOfMatches(const QString &text) const
{
    QList<QPersistentModelIndex> result;
    for (const auto *item : m_items) {
        if (!item->data(PathRole).toString().contains(text, Qt::CaseInsensitive))
            continue;
        for (const auto *p = item->parent(); p; p = p->parent())
            if (!p->data(PathRole).toString().contains(text, Qt::CaseInsensitive) && !result.contains(p->index()))
                result.append(p->index());
        if (result.size() > 200)
            break;
    }
    return result;
}

bool VariableFilter::lessThan(const QModelIndex &a, const QModelIndex &b) const
{
    if (a.parent().isValid())
        return sortOrder() == Qt::AscendingOrder ? a.row() < b.row() : a.row() > b.row();
    return QSortFilterProxyModel::lessThan(a, b);
}
