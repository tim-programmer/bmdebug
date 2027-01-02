#include "app/register_panel.h"

#include "app/value_delegate.h"

#include <QApplication>
#include <QClipboard>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPalette>
#include <QPushButton>
#include <QRegularExpression>
#include <QSortFilterProxyModel>
#include <QTreeView>
#include <QVBoxLayout>
#include <algorithm>

namespace {

// An index carries its parent: nothing for a peripheral, the peripheral for a register, and
// both for a field.
constexpr int kBits = 24;
quintptr registerId(int peripheral) { return quintptr(peripheral + 1); }
quintptr fieldId(int peripheral, int reg) { return quintptr(reg + 1) << kBits | quintptr(peripheral + 1); }

QString hex(uint32_t value, int digits) { return QStringLiteral("0x") + QStringLiteral("%1").arg(value, digits, 16, QLatin1Char('0')).toUpper(); }

} // namespace

// Descriptions rarely say that reading takes data out of a FIFO, so go by the name as well.
bool RegisterModel::mayChange(const RegisterMap::Register &r)
{
    static const QRegularExpression data(QStringLiteral(
        "^(DR?|DATA\\w*|\\w*FIFO(\\d*|[RD]\\w*)|\\w*RX_?(D(ATA|R)?|BUF\\w*)\\d*|\\w*RD?(DATA|DR|BR|BUF)\\w*|RFDR|\\w*POP\\w*|IAR|\\w*CLAIM\\w*)$"),
        QRegularExpression::CaseInsensitiveOption);
    return r.readChanges || data.match(r.name.section(QLatin1Char('.'), -1).remove(QRegularExpression(QStringLiteral("\\[\\d+\\]$")))).hasMatch();
}

void RegisterModel::setMap(std::shared_ptr<const RegisterMap> map)
{
    beginResetModel();
    m_map = std::move(map);
    m_values.clear();
    m_polled.clear();
    m_risky.clear();
    m_riskyNames.clear();
    endResetModel();
}

void RegisterModel::setRisky(const QStringList &peripherals)
{
    m_risky.clear();
    m_riskyNames = peripherals;
    if (m_map)
        for (const auto &p : m_map->peripherals)
            if (peripherals.contains(p.name))
                for (const auto &r : p.registers)
                    m_risky.insert(r.address);
    m_polled.subtract(m_risky);
    if (rowCount())
        emit dataChanged(index(0, 0), index(rowCount() - 1, Columns - 1));
}

QStringList RegisterModel::peripheralsAt(uint32_t address) const
{
    QStringList names;
    if (m_map)
        for (const auto &p : m_map->peripherals)
            if (std::any_of(p.registers.begin(), p.registers.end(), [&](const auto &r) { return r.address == address; }))
                names << p.name;
    return names;
}

void RegisterModel::setKept(const QStringList &peripherals)
{
    m_kept = peripherals;
    if (rowCount())
        emit dataChanged(index(0, Name), index(rowCount() - 1, Name));
}

bool RegisterModel::canKeep(int peripheral) const
{
    const auto &all = m_map->peripherals[size_t(peripheral)].registers;
    return std::any_of(all.begin(), all.end(), [this](const auto &r) { return r.readable && !m_risky.contains(r.address); });
}

std::vector<probe::RegisterGroup> RegisterModel::groups(const RegisterMap &map, const QStringList &kept, const QStringList &risky, const QSet<uint32_t> &polledByHand)
{
    QSet<uint32_t> hang, seen;
    for (const auto &p : map.peripherals)
        if (risky.contains(p.name))
            for (const auto &r : p.registers)
                hang.insert(r.address);
    // At one address, one description can say that reading changes something, and another not.
    for (const auto &p : map.peripherals)
        for (const auto &r : p.registers)
            if (mayChange(r))
                for (uint32_t i = 0; i < r.size; i++)
                    hang.insert(r.address + i);
    std::vector<probe::RegisterGroup> all;
    for (const auto &p : map.peripherals) {
        if (!kept.contains(p.name))
            continue;
        probe::RegisterGroup group{p.name.toStdString(), {}};
        for (const auto &r : p.registers) {
            bool bad = !r.readable;
            for (uint32_t i = 0; i < r.size; i++)
                bad = bad || hang.contains(r.address + i);
            if ((!bad || (r.readable && polledByHand.contains(r.address))) && !seen.contains(r.address)) {
                seen.insert(r.address);
                group.registers.emplace_back(r.address, r.size);
            }
        }
        if (!group.registers.empty())
            all.push_back(std::move(group));
    }
    return all;
}

void RegisterModel::setRecorded(bool recorded)
{
    if (m_recorded == recorded)
        return;
    m_recorded = recorded;
    m_values.clear();
    if (rowCount())
        emit dataChanged(index(0, 0), index(rowCount() - 1, Columns - 1));
}

void RegisterModel::setLive(bool live)
{
    if (m_live == live)
        return;
    m_live = live;
    if (m_map && !m_map->peripherals.empty()) // the views only look at what they show
        emit dataChanged(index(0, 0), index(rowCount() - 1, Columns - 1));
}

RegisterModel::Place RegisterModel::place(const QModelIndex &i) const
{
    if (!i.isValid() || !m_map)
        return {};
    const quintptr id = i.internalId();
    if (id == 0)
        return {i.row(), -1, -1};
    const int peripheral = int(id & ((quintptr(1) << kBits) - 1)) - 1, reg = int(id >> kBits) - 1;
    return reg < 0 ? Place{peripheral, i.row(), -1} : Place{peripheral, reg, i.row()};
}

const RegisterMap::Register *RegisterModel::registerAt(const QModelIndex &i) const
{
    const Place p = place(i);
    return p.reg < 0 ? nullptr : &m_map->peripherals[size_t(p.peripheral)].registers[size_t(p.reg)];
}

QModelIndex RegisterModel::indexOf(const QString &peripheral, const QString &name, const QString &field) const
{
    const auto row = [](const auto &list, const QString &n) {
        const auto it = std::find_if(list.begin(), list.end(), [&](const auto &x) { return x.name == n; });
        return it == list.end() ? -1 : int(it - list.begin());
    };
    if (!m_map)
        return {};
    const int p = row(m_map->peripherals, peripheral);
    if (p < 0 || name.isEmpty())
        return p < 0 ? QModelIndex() : index(p, 0);
    const auto &registers = m_map->peripherals[size_t(p)].registers;
    const int r = row(registers, name);
    if (r < 0 || field.isEmpty())
        return r < 0 ? QModelIndex() : index(r, 0, index(p, 0));
    const int f = row(registers[size_t(r)].fields, field);
    return f < 0 ? QModelIndex() : index(f, 0, index(r, 0, index(p, 0)));
}

bool RegisterModel::polled(const RegisterMap::Register &r) const
{
    return r.readable && (m_recorded || !onRequest(r) || m_polled.contains(r.address));
}

void RegisterModel::setPolled(const RegisterMap::Register &r, bool on)
{
    if (on)
        m_polled.insert(r.address);
    else
        m_polled.remove(r.address);
}

void RegisterModel::setValue(uint32_t address, std::optional<uint32_t> value)
{
    if (!m_map)
        return;
    const auto [it, isNew] = m_values.try_emplace(address);
    State &s = it->second;
    const bool changed = !isNew && s.value && value && *s.value != *value;
    if (!isNew && s.value == value && s.changed == changed)
        return;
    s = {value, changed};
    // Several peripherals can share an address.
    for (size_t p = 0; p < m_map->peripherals.size(); p++) {
        const auto &all = m_map->peripherals[p].registers;
        const auto less = [](const RegisterMap::Register &r, uint32_t a) { return r.address < a; };
        for (auto r = std::lower_bound(all.begin(), all.end(), address, less); r != all.end() && r->address == address; ++r) {
            const QModelIndex i = index(int(r - all.begin()), 0, index(int(p), 0));
            emit dataChanged(i.siblingAtColumn(Value), i.siblingAtColumn(Value));
            if (!r->fields.empty())
                emit dataChanged(index(0, Value, i), index(int(r->fields.size()) - 1, Value, i));
        }
    }
}

QModelIndex RegisterModel::index(int row, int column, const QModelIndex &parent) const
{
    if (row < 0 || column < 0 || column >= Columns || row >= rowCount(parent))
        return {};
    const Place p = place(parent);
    return createIndex(row, column, p.peripheral < 0 ? 0 : p.reg < 0 ? registerId(p.peripheral) : fieldId(p.peripheral, p.reg));
}

QModelIndex RegisterModel::parent(const QModelIndex &i) const
{
    const Place p = place(i);
    if (p.reg < 0)
        return {};
    return p.field < 0 ? createIndex(p.peripheral, 0, quintptr(0)) : createIndex(p.reg, 0, registerId(p.peripheral));
}

int RegisterModel::rowCount(const QModelIndex &parent) const
{
    if (!m_map || parent.column() > 0)
        return 0;
    const Place p = place(parent);
    if (p.peripheral < 0)
        return int(m_map->peripherals.size());
    const auto &registers = m_map->peripherals[size_t(p.peripheral)].registers;
    return p.reg < 0 ? int(registers.size()) : p.field < 0 ? int(registers[size_t(p.reg)].fields.size()) : 0;
}

QString RegisterModel::valueText(const Place &p) const
{
    const auto &r = m_map->peripherals[size_t(p.peripheral)].registers[size_t(p.reg)];
    const RegisterMap::Field *f = p.field < 0 ? nullptr : &r.fields[size_t(p.field)];
    if (f ? !f->readable : !r.readable)
        return tr("write only");
    const auto it = m_values.find(r.address);
    if (it == m_values.end())
        return polled(r) ? QString() : f ? QString() : tr("not read");
    if (!it->second.value)
        return f ? QString() : m_recorded ? tr("not in the snapshot") : tr("cannot be read");
    if (!f)
        return hex(*it->second.value, 2 * r.size);
    const uint32_t v = (*it->second.value & f->mask()) >> f->bit;
    const QString number = f->width <= 4 ? QString::number(v) : hex(v, (f->width + 3) / 4);
    if (f->values >= 0)
        for (const auto &named : m_map->values[size_t(f->values)])
            if (named.value == v)
                return QStringLiteral("%1 (%2)").arg(named.name, number);
    return number;
}

QVariant RegisterModel::data(const QModelIndex &i, int role) const
{
    const Place p = place(i);
    if (p.peripheral < 0)
        return {};
    const auto &peripheral = m_map->peripherals[size_t(p.peripheral)];
    const RegisterMap::Register *r = p.reg < 0 ? nullptr : &peripheral.registers[size_t(p.reg)];
    const RegisterMap::Field *f = p.field < 0 ? nullptr : &r->fields[size_t(p.field)];
    const QString &name = f ? f->name : r ? r->name : peripheral.name, &about = f ? f->description : r ? r->description : peripheral.description;
    switch (role) {
    case Qt::CheckStateRole:
        return !r && i.column() == Name && canKeep(p.peripheral) ? QVariant(m_kept.contains(peripheral.name) ? Qt::Checked : Qt::Unchecked) : QVariant();
    case Qt::DisplayRole:
        if (i.column() == Name)
            return !f ? name : f->width == 1 ? QStringLiteral("%1  [%2]").arg(name).arg(f->bit) : QStringLiteral("%1  [%2:%3]").arg(name).arg(f->bit + f->width - 1).arg(f->bit);
        return i.column() == Description ? QVariant(about) : r ? QVariant(valueText(p)) : QVariant();
    case Qt::EditRole:
        if (r && i.column() == Value) {
            const QString text = valueText(p);
            return m_values.contains(r->address) ? text : QString();
        }
        return {};
    case ChoicesRole:
        if (f && i.column() == Value && f->values >= 0) {
            QStringList names;
            for (const auto &v : m_map->values[size_t(f->values)])
                names << v.name;
            return names;
        }
        return {};
    case Qt::ToolTipRole: {
        QString text = about.toHtmlEscaped();
        if (!r)
            return QStringLiteral("<p>%1</p><p>%2</p><p>%3</p>").arg(text, hex(peripheral.base, 8), canKeep(p.peripheral) ? tr("Tick it to keep its registers in snapshots, except those that reading may change.") : tr("Snapshots leave it out, as reading it can hang the chip."));
        if (i.column() == Value && f && f->values >= 0) { // what the value now stands for
            const auto it = m_values.find(r->address);
            if (it != m_values.end() && it->second.value)
                for (const auto &v : m_map->values[size_t(f->values)])
                    if (v.value == (*it->second.value & f->mask()) >> f->bit)
                        text = v.description.toHtmlEscaped();
        }
        text = QStringLiteral("<p>%1</p>").arg(text);
        if (!f)
            text += QStringLiteral("<p>%1</p>").arg(hex(r->address, 8));
        if (!f && r->readable && m_risky.contains(r->address))
            text += QStringLiteral("<p>%1</p>").arg(tr("Reading this can hang the chip's bus, for instance while its clock is off, and freeing that can take a reset through the pin. So it is only read on request: right-click it."));
        else if (!f && mayChange(*r) && r->readable)
            text += QStringLiteral("<p>%1</p>").arg(tr("Reading this may change something, such as taking data out of a FIFO, so it is only read on request: right-click it."));
        return text;
    }
    case Qt::FontRole:
        if (r && i.column() == Value) {
            const auto it = m_values.find(r->address);
            if (it != m_values.end() && it->second.changed && !f) {
                QFont font = QApplication::font();
                font.setBold(true);
                return font;
            }
        }
        return {};
    case Qt::ForegroundRole:
        if (r && i.column() == Value && (!m_live || !m_values.contains(r->address)))
            return QApplication::palette().brush(QPalette::Disabled, QPalette::Text);
        return {};
    }
    return {};
}

QVariant RegisterModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    const QString names[] = {tr("Register"), tr("Value"), tr("Description")};
    return names[section];
}

Qt::ItemFlags RegisterModel::flags(const QModelIndex &i) const
{
    const Place p = place(i);
    auto flags = QAbstractItemModel::flags(i);
    if (p.peripheral >= 0 && p.reg < 0 && i.column() == Name && canKeep(p.peripheral))
        flags |= Qt::ItemIsUserCheckable;
    if (m_live && p.reg >= 0 && i.column() == Value) {
        const auto &r = m_map->peripherals[size_t(p.peripheral)].registers[size_t(p.reg)];
        if (r.writable && (p.field < 0 || r.fields[size_t(p.field)].writable))
            flags |= Qt::ItemIsEditable;
    }
    return flags;
}

bool RegisterModel::setData(const QModelIndex &i, const QVariant &value, int role)
{
    const Place p = place(i);
    if (role == Qt::CheckStateRole && i.column() == Name && p.peripheral >= 0 && p.reg < 0 && canKeep(p.peripheral)) {
        const QString &name = m_map->peripherals[size_t(p.peripheral)].name;
        m_kept.removeAll(name);
        if (value.toInt() == Qt::Checked)
            m_kept << name;
        emit dataChanged(i, i, {Qt::CheckStateRole});
        emit keptChanged();
        return true;
    }
    if (role != Qt::EditRole || i.column() != Value || p.reg < 0)
        return false;
    const auto &r = m_map->peripherals[size_t(p.peripheral)].registers[size_t(p.reg)];
    const RegisterMap::Field *f = p.field < 0 ? nullptr : &r.fields[size_t(p.field)];
    const QString text = value.toString().trimmed();
    if (text.isEmpty() || text == data(i, Qt::EditRole).toString())
        return false;
    std::optional<uint32_t> number;
    if (f && f->values >= 0)
        for (const auto &v : m_map->values[size_t(f->values)])
            if (text.compare(v.name, Qt::CaseInsensitive) == 0)
                number = v.value;
    if (!number) {
        const bool hexadecimal = text.startsWith(QLatin1String("0x"), Qt::CaseInsensitive), binary = text.startsWith(QLatin1String("0b"), Qt::CaseInsensitive);
        bool ok = false;
        const qulonglong n = (hexadecimal || binary ? text.mid(2) : text).toULongLong(&ok, hexadecimal ? 16 : binary ? 2 : 10);
        if (!ok) {
            emit message(tr("%1 is not a number").arg(text));
            return false;
        }
        const uint32_t most = f ? f->mask() >> f->bit : r.size == 4 ? ~0u : (1u << 8 * r.size) - 1;
        if (n > most) {
            emit message(tr("%1 has room for at most %2").arg(f ? f->name : r.name, hex(most, 1)));
            return false;
        }
        number = uint32_t(n);
    }
    if (f && r.readable && (mayChange(r) || !polled(r))) { // the rest of it would have to be read
        emit message(tr("%1 is not to be read without being asked, so set the register as a whole").arg(r.name));
        return false;
    }
    emit edited({r, f ? std::optional(*f) : std::nullopt, *number});
    return true;
}

RegisterPanel::RegisterPanel(QWidget *parent) : QWidget(parent)
{
    m_model = new RegisterModel(this);
    m_filter = new QSortFilterProxyModel(this);
    m_filter->setSourceModel(m_model);
    m_filter->setFilterCaseSensitivity(Qt::CaseInsensitive);
    m_filter->setRecursiveFilteringEnabled(true);
    m_filter->setAutoAcceptChildRows(true);
    m_filterText = new QLineEdit;
    m_filterText->setPlaceholderText(tr("Filter, e.g. GPIO0 or BAUD"));
    m_filterText->setClearButtonEnabled(true);
    connect(m_filterText, &QLineEdit::textChanged, m_filter, &QSortFilterProxyModel::setFilterFixedString);
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_choose = new QPushButton(tr("Choose the chip…"));
    connect(m_choose, &QPushButton::clicked, this, &RegisterPanel::chooseChip);
    m_svd = new QPushButton(tr("Open an SVD file…"));
    m_svd->setObjectName(QStringLiteral("openSvd"));
    m_svd->setToolTip(tr("Takes the registers from a CMSIS-SVD file of the chip maker instead of a CMSIS pack"));
    connect(m_svd, &QPushButton::clicked, this, &RegisterPanel::chooseSvd);
    m_tree = new QTreeView;
    m_tree->setModel(m_filter);
    m_tree->setUniformRowHeights(true);
    m_tree->setAllColumnsShowFocus(true);
    m_tree->setItemDelegateForColumn(RegisterModel::Value, new ValueDelegate(this));
    m_tree->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    m_tree->setColumnWidth(RegisterModel::Name, 190);
    m_tree->setColumnWidth(RegisterModel::Value, 130);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QWidget::customContextMenuRequested, this, &RegisterPanel::showMenu);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addWidget(m_note);
    layout->addWidget(m_choose, 0, Qt::AlignLeft);
    layout->addWidget(m_svd, 0, Qt::AlignLeft);
    layout->addWidget(m_filterText);
    layout->addWidget(m_tree);
    setNote({}, true);
}

void RegisterPanel::setMap(std::shared_ptr<const RegisterMap> map)
{
    m_model->setMap(std::move(map));
    m_note->hide();
    m_choose->hide();
    m_svd->hide();
    m_filterText->show();
    m_tree->show();
}

void RegisterPanel::setNote(const QString &text, bool choose)
{
    m_model->setMap(nullptr);
    m_note->setText(text);
    m_note->setVisible(!text.isEmpty());
    m_choose->setVisible(choose);
    m_svd->setVisible(choose);
    m_filterText->hide();
    m_tree->setVisible(false);
}

QModelIndex RegisterPanel::shown(const QModelIndex &source) const { return m_filter->mapFromSource(source); }

std::vector<const RegisterMap::Register *> RegisterPanel::visible() const
{
    std::vector<const RegisterMap::Register *> all;
    if (!m_tree->isVisible())
        return all;
    const int bottom = m_tree->viewport()->height();
    for (QModelIndex i = m_tree->indexAt({0, 0}); i.isValid() && m_tree->visualRect(i).top() < bottom; i = m_tree->indexBelow(i))
        if (const auto *r = m_model->registerAt(m_filter->mapToSource(i)); r && (all.empty() || all.back() != r) && m_model->polled(*r))
            all.push_back(r);
    return all;
}

void RegisterPanel::addWords(std::vector<uint32_t> &words) const
{
    for (const auto *r : visible())
        if (r->size == 4)
            words.push_back(r->address);
}

std::vector<std::pair<uint32_t, uint32_t>> RegisterPanel::small() const
{
    std::vector<std::pair<uint32_t, uint32_t>> all;
    for (const auto *r : visible())
        if (r->size < 4)
            all.emplace_back(r->address, r->size);
    return all;
}

void RegisterPanel::showValues(const probe::Snapshot &snapshot)
{
    for (const auto *r : visible()) {
        if (r->size < 4)
            continue;
        uint8_t b[4];
        const auto result = snapshot.read(r->address, 4, b);
        if (result == probe::Snapshot::Result::Ok)
            m_model->setValue(r->address, uint32_t(b[0] | b[1] << 8 | b[2] << 16) | uint32_t(b[3]) << 24);
        else if (result == probe::Snapshot::Result::Failed)
            m_model->setValue(r->address, std::nullopt);
    }
}

std::vector<uint32_t> RegisterPanel::untried() const
{
    std::vector<uint32_t> all;
    for (const auto *r : visible())
        if (r->size == 4 && !m_model->known(r->address))
            all.push_back(r->address);
    return all;
}

void RegisterPanel::showMenu(const QPoint &pos)
{
    const QPersistentModelIndex at = m_filter->mapToSource(m_tree->indexAt(pos).siblingAtColumn(RegisterModel::Value));
    const auto *r = m_model->registerAt(at);
    if (!r)
        return;
    QMenu menu(this);
    if (m_model->flags(at) & Qt::ItemIsEditable)
        menu.addAction(tr("Change value…"), this, [this, at] { m_tree->edit(m_filter->mapFromSource(at)); });
    if (const QString text = at.data().toString(); !text.isEmpty())
        menu.addAction(tr("Copy value"), this, [text] { QApplication::clipboard()->setText(text); });
    if (r->readable && !m_model->recorded() && m_model->onRequest(*r)) {
        const uint32_t address = r->address, size = r->size;
        menu.addAction(tr("Read it once"), this, [this, address, size] { emit readRequested(address, size); });
        auto *keep = menu.addAction(tr("Keep reading it"));
        keep->setCheckable(true);
        keep->setChecked(m_model->polled(*r));
        connect(keep, &QAction::toggled, this, [this, copy = *r](bool on) { m_model->setPolled(copy, on); });
    }
    if (!menu.isEmpty())
        menu.exec(m_tree->viewport()->mapToGlobal(pos));
}
