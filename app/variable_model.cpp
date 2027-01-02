#include "app/variable_model.h"

#include <QGuiApplication>
#include <QPalette>
#include <QPixmap>
#include <algorithm>
#include <stdexcept>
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

void VariableModel::setProgram(const probe::Program *program, std::vector<probe::Node> nodes)
{
    clear();
    m_entries.clear();
    m_items.clear();
    m_marked.clear();
    m_program = program;
    setHorizontalHeaderLabels({tr("Name"), tr("Value"), tr("Type"), tr("Address")});
    disconnect(this, &QStandardItemModel::itemChanged, this, &VariableModel::changed);
    connect(this, &QStandardItemModel::itemChanged, this, &VariableModel::changed);

    for (auto &node : nodes) {
        const uint32_t count = countOf(node);
        add(invisibleRootItem(), {std::move(node), 0, count, false, false});
    }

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
        if (e.count == 0 || (array && e.count > kSmallArray) || program->isPointer(e.node)) // those may go round in circles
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

uint32_t VariableModel::countOf(const probe::Node &node) const
{
    if (!m_program->isPointer(node))
        return m_program->childCount(node);
    const auto &to = m_program->types[size_t(m_program->types[size_t(node.type)].pointee)];
    return to.kind == probe::TypeInfo::Kind::Struct ? uint32_t(to.members.size()) : 1;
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
    for (auto &child : m_program->pointed(e.node)) {
        const uint32_t count = countOf(child);
        add(item, {std::move(child), 0, count, false, false});
    }
    for (uint32_t i = 0; i < e.count && !m_program->isPointer(e.node); i++) {
        probe::Node child = m_program->child(e.node, e.first + i);
        const uint32_t count = countOf(child);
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
    auto *value = new QStandardItem;
    auto *kind = new QStandardItem(typeText);
    const uint32_t offset = e.group ? e.first * m_program->types[size_t(type.element)].size : 0;
    auto *address = new QStandardItem(e.node.via ? QString() : QStringLiteral("0x%1").arg(e.node.address + offset, 8, 16, QLatin1Char('0')));

    name->setData(int(m_entries.size()), EntryRole);
    name->setData(path, PathRole);
    name->setToolTip(path);
    kind->setToolTip(typeText);
    if (variable) {
        name->setCheckable(true);
        if (const auto it = m_marked.constFind(key(*variable)); it != m_marked.constEnd())
            mark(name, *it);
    } else if (e.count == 0 && type.kind == probe::TypeInfo::Kind::Unsupported) {
        for (auto *item : {name, value, kind, address})
            item->setEnabled(false);
    } else if (e.node.via) {
        name->setToolTip(tr("%1: cannot be plotted, as the pointer to it may change").arg(path));
    } else if (e.count == 0) {
        name->setToolTip(tr("%1: cannot be plotted, as it takes more than a single 32-bit access").arg(path));
    }
    if (e.count == 0 || variable)
        m_items.insert(key({e.node.path, e.node.address}), name);
    for (auto *item : {name, kind, address})
        item->setEditable(false);
    value->setEditable(!e.group && probe::isEditable(*m_program, e.node));
    e.value = value;
    e.address = address;
    m_entries.push_back(std::move(e));
    parent->appendRow({name, value, kind, address});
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

void VariableModel::setHexadecimal(const QStringList &paths)
{
    m_hex = QSet<QString>(paths.begin(), paths.end());
}

bool VariableModel::isHexadecimal(QString path) const
{
    while (!m_hex.isEmpty() && !path.isEmpty()) {
        if (m_hex.contains(path))
            return true;
        path.truncate(std::max({qsizetype(0), path.lastIndexOf(QLatin1Char('.')), path.lastIndexOf(QLatin1Char('[')), path.lastIndexOf(QLatin1String("->"))}));
    }
    return false;
}

void VariableModel::setLive(bool live)
{
    m_live = live;
}

void VariableModel::addWords(const std::vector<int> &entries, std::vector<uint32_t> &words) const
{
    for (const int i : entries)
        if (const Entry &e = m_entries[size_t(i)]; !e.group)
            probe::addWords(*m_program, e.node, e.text, words);
}

void VariableModel::showValues(const std::vector<int> &entries, const probe::Snapshot &snapshot)
{
    using State = probe::Formatted::State;
    for (const int i : entries) {
        Entry &e = m_entries[size_t(i)];
        if (e.group)
            continue;
        if (e.node.via) {
            const bool placed = probe::place(*m_program, e.node, snapshot);
            const QString address = placed ? QStringLiteral("0x%1").arg(e.node.address, 8, 16, QLatin1Char('0')) : QString();
            if (e.address->text() != address) {
                e.address->setText(address);
                e.value->setEditable(probe::isEditable(*m_program, e.node));
            }
        }
        const auto v = probe::formatValue(*m_program, e.node, snapshot, isHexadecimal(QString::fromStdString(e.node.path)));
        if (v.state == State::Missing) // it has only just come into view
            continue;
        e.text = v.textAddress;
        const QString text = v.state == State::Unreadable ? tr("unreadable")
                             : v.state == State::Inactive ? QStringLiteral("–") : QString::fromStdString(v.text);
        if (e.value->text() != text) {
            e.value->setText(text);
            e.value->setToolTip(text);
        }
    }
}

QVariant VariableModel::data(const QModelIndex &index, int role) const
{
    if (role == Qt::ToolTipRole && index.column() == Name) {
        // The last two columns are often outside the dock. Resolve the address
        // on demand, as it can change when following a pointer.
        const QString details = index.siblingAtColumn(Type).data().toString() + QStringLiteral("   ") + index.siblingAtColumn(Address).data().toString();
        return (QStandardItemModel::data(index, role).toString() + QLatin1Char('\n') + details).trimmed();
    }
    if (role == Qt::ForegroundRole && index.column() == Value && !m_live)
        return QGuiApplication::palette().brush(QPalette::Disabled, QPalette::Text);
    if (role == BreakableRole) { // what one of the chip's comparators can watch
        const Entry *e = index.isValid() ? entry(index) : nullptr;
        if (!e || e->group || e->node.via || m_program->childCount(e->node) > 0)
            return false;
        const uint32_t size = m_program->types[size_t(e->node.type)].size;
        return (size == 1 || size == 2 || size == 4) && e->node.address % size == 0;
    }
    if (role == ChoicesRole && index.isValid()) {
        QStringList names;
        for (const auto &name : probe::choices(*m_program, entry(index)->node))
            names << QString::fromStdString(name);
        return names;
    }
    return QStandardItemModel::data(index, role);
}

Qt::ItemFlags VariableModel::flags(const QModelIndex &index) const
{
    const auto flags = QStandardItemModel::flags(index);
    return m_live ? flags : flags & ~Qt::ItemIsEditable;
}

bool VariableModel::setData(const QModelIndex &index, const QVariant &value, int role)
{
    if (role != Qt::EditRole || index.column() != Value)
        return QStandardItemModel::setData(index, value, role);
    if (!(flags(index) & Qt::ItemIsEditable))
        return false;
    try {
        emit edited(probe::parseValue(*m_program, entry(index)->node, value.toString().toStdString()));
        return true;
    } catch (const std::invalid_argument &e) {
        emit message(QString::fromStdString(e.what()));
        return false;
    }
}

bool VariableFilter::lessThan(const QModelIndex &a, const QModelIndex &b) const
{
    if (a.column() == VariableModel::Value) // rows must not jump about while values change
        return a.row() < b.row();
    if (a.parent().isValid())
        return sortOrder() == Qt::AscendingOrder ? a.row() < b.row() : a.row() > b.row();
    return QSortFilterProxyModel::lessThan(a, b);
}
