#include "app/breakpoint_panel.h"

#include <QComboBox>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QShortcut>
#include <QStyledItemDelegate>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>

using Kind = GdbSession::Breakpoint::Kind;

static constexpr int kNumber = Qt::UserRole, kLogs = Qt::UserRole + 1;

namespace {

// Only conditions and messages can be typed over.
class TextDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        if (index.siblingAtColumn(0).data(kNumber).toInt() < 0)
            return nullptr;
        return index.column() == BreakpointPanel::Condition || index.column() == BreakpointPanel::Message ? QStyledItemDelegate::createEditor(parent, option, index) : nullptr;
    }
};

QString kindText(Kind kind)
{
    switch (kind) {
    case Kind::Code: return BreakpointPanel::tr("reached");
    case Kind::Write: return BreakpointPanel::tr("changed");
    case Kind::Read: return BreakpointPanel::tr("read");
    case Kind::Access: return BreakpointPanel::tr("read or written");
    }
    return {};
}

} // namespace

BreakpointPanel::BreakpointPanel(QWidget *parent) : QWidget(parent)
{
    m_kind = new QComboBox;
    for (const Kind k : {Kind::Code, Kind::Write, Kind::Read, Kind::Access})
        m_kind->addItem(k == Kind::Code ? tr("Stop at") : tr("Stop when %1").arg(kindText(k)), int(k));
    m_kind->insertItem(1, tr("Log at"), int(Kind::Code));
    m_kind->setItemData(1, true, kLogs);
    m_message = new QLineEdit;
    m_message->setClearButtonEnabled(true);
    m_message->setPlaceholderText(tr("message, e.g. speed is {g_motor.speed}"));
    m_message->setToolTip(tr("Written to the log each time the program gets there, with the values of what is in braces. It then goes on"));
    m_input = new QLineEdit;
    m_input->setClearButtonEnabled(true);
    const auto hint = [this] {
        m_input->setPlaceholderText(Kind(m_kind->currentData().toInt()) == Kind::Code ? tr("function, main.c:42 or *0x20001000")
                                                                                      : tr("variable, e.g. g_motor.phase"));
        m_message->setVisible(m_kind->currentData(kLogs).toBool());
    };
    hint();
    connect(m_kind, &QComboBox::currentIndexChanged, this, hint);
    auto *button = new QPushButton(tr("Add"));
    connect(button, &QPushButton::clicked, this, &BreakpointPanel::add);
    connect(m_input, &QLineEdit::returnPressed, this, &BreakpointPanel::add);
    connect(m_message, &QLineEdit::returnPressed, this, &BreakpointPanel::add);

    m_tree = new QTreeWidget;
    m_tree->setHeaderLabels({tr("Where"), tr("When"), tr("Only if"), tr("Logs"), tr("Hits")});
    m_tree->setRootIsDecorated(false);
    m_tree->setUniformRowHeights(true);
    m_tree->setAlternatingRowColors(true);
    m_tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    m_tree->setEditTriggers(QAbstractItemView::EditKeyPressed);
    m_tree->setItemDelegate(new TextDelegate(this));
    m_tree->setColumnWidth(Where, 230);
    m_tree->setColumnWidth(When, 150);
    m_tree->setColumnWidth(Condition, 180);
    m_tree->setColumnWidth(Message, 220);
    m_tree->header()->setStretchLastSection(false);
    connect(m_tree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item, int column) {
        if (m_filling)
            return;
        const int number = item->data(0, kNumber).toInt();
        if (number < 0) {
            if (column == Where)
                emit builtInToggled(-number - 1, item->checkState(0) == Qt::Checked);
        } else if (column == Where)
            emit enableRequested(number, item->checkState(0) == Qt::Checked);
        else if (column == Condition)
            emit conditionRequested(number, item->text(Condition).trimmed());
        else if (column == Message)
            emit logRequested(number, item->text(Message).trimmed());
    });
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item, int column) {
        if (item->data(0, kNumber).toInt() < 0)
            return;
        column == Condition || column == Message ? m_tree->editItem(item, column) : emit openRequested(item->data(0, kNumber).toInt());
    });
    connect(m_tree, &QWidget::customContextMenuRequested, this, &BreakpointPanel::showMenu);
    auto *remove = new QShortcut(QKeySequence::Delete, m_tree, nullptr, nullptr, Qt::WidgetShortcut);
    connect(remove, &QShortcut::activated, this, [this] { this->remove(m_tree->selectedItems()); });

    m_usage = new QLabel;
    m_usage->setWordWrap(true);
    auto *line = new QHBoxLayout;
    line->addWidget(m_kind);
    line->addWidget(m_input, 1);
    line->addWidget(m_message, 1);
    line->addWidget(button);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addLayout(line);
    layout->addWidget(m_tree);
    layout->addWidget(m_usage);
    showUsage();
}

void BreakpointPanel::add()
{
    const QString text = m_input->text().trimmed();
    if (text.isEmpty())
        return m_input->setFocus();
    const bool logs = m_kind->currentData(kLogs).toBool();
    const QString log = logs ? m_message->text().trimmed() : QString();
    if (logs && log.isEmpty())
        return m_message->setFocus();
    emit addRequested(text, Kind(m_kind->currentData().toInt()), log);
    m_input->clear();
    m_message->clear();
}

void BreakpointPanel::setKind(Kind kind, bool logs)
{
    for (int i = 0; i < m_kind->count(); i++)
        if (Kind(m_kind->itemData(i).toInt()) == kind && m_kind->itemData(i, kLogs).toBool() == logs)
            m_kind->setCurrentIndex(i);
}

void BreakpointPanel::remove(const QList<QTreeWidgetItem *> &items)
{
    std::vector<int> numbers; // the list is filled again after each
    for (const auto *i : items)
        if (const int n = i->data(0, kNumber).toInt(); n > 0)
            numbers.push_back(n);
    for (const int n : numbers)
        emit removeRequested(n);
}

void BreakpointPanel::show(const std::vector<GdbSession::Breakpoint> &breakpoints)
{
    m_breakpoints = breakpoints;
    m_filling = true;
    // Rows are reused, so that the selection and an open editor survive a new hit count.
    const auto rows = [this] { return size_t(m_tree->topLevelItemCount()) - m_builtIns.size(); }; // which come after them
    while (rows() > breakpoints.size())
        delete m_tree->topLevelItem(int(rows()) - 1);
    for (size_t i = 0; i < breakpoints.size(); i++) {
        const auto &b = breakpoints[i];
        auto *item = i < rows() ? m_tree->topLevelItem(int(i)) : new QTreeWidgetItem;
        if (!item->treeWidget())
            m_tree->insertTopLevelItem(int(i), item);
        const QString place = b.file.isEmpty() ? QString() : QStringLiteral("%1:%2").arg(QFileInfo(b.file).fileName()).arg(b.line);
        const QString what = b.kind != Kind::Code || place.isEmpty() ? b.expression : b.function;
        item->setText(Where, what.isEmpty() ? place : place.isEmpty() ? what : QStringLiteral("%1  (%2)").arg(what, place));
        item->setToolTip(Where, b.file);
        item->setText(When, kindText(b.kind));
        if (b.kind == Kind::Write)
            item->setToolTip(When, tr("Writing the same value again does not count"));
        item->setText(Condition, b.condition);
        item->setToolTip(Condition, tr("For example  i == 3 && motor.speed > 100"));
        item->setText(Message, b.log);
        item->setToolTip(Message, b.kind == Kind::Code ? tr("Written to the log instead of stopping, for example  speed is {motor.speed}") : tr("Only for code"));
        item->setText(Hits, QString::number(b.hits));
        item->setTextAlignment(Hits, Qt::AlignRight | Qt::AlignVCenter);
        item->setData(0, kNumber, b.number);
        item->setCheckState(0, b.enabled ? Qt::Checked : Qt::Unchecked);
        item->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsUserCheckable | Qt::ItemIsEditable);
    }
    m_filling = false;
    setHit(m_hit);
    showUsage();
}

void BreakpointPanel::setBuiltIns(const std::vector<BuiltIn> &all)
{
    if (all == m_builtIns)
        return;
    m_filling = true;
    for (size_t i = m_builtIns.size(); i < all.size(); i++)
        new QTreeWidgetItem(m_tree);
    m_builtIns = all;
    const int first = m_tree->topLevelItemCount() - int(all.size());
    for (int i = 0; i < int(all.size()); i++) {
        auto *item = m_tree->topLevelItem(first + i);
        const auto &b = all[size_t(i)];
        item->setData(0, kNumber, -i - 1);
        item->setText(Where, b.where);
        item->setText(When, b.when);
        for (int c = 0; c < Columns; c++) {
            item->setToolTip(c, b.tip);
            item->setForeground(c, palette().brush(QPalette::PlaceholderText));
        }
        item->setCheckState(0, b.on ? Qt::Checked : Qt::Unchecked);
        item->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
    }
    m_filling = false;
}

void BreakpointPanel::setHit(int number)
{
    m_hit = number;
    m_filling = true;
    for (int i = 0; i < m_tree->topLevelItemCount(); i++) {
        auto *item = m_tree->topLevelItem(i);
        QFont font = m_tree->font();
        font.setBold(item->data(0, kNumber).toInt() == number);
        for (int c = 0; c < Columns; c++)
            item->setFont(c, font);
    }
    m_filling = false;
}

void BreakpointPanel::setLimits(std::optional<Limits> limits)
{
    m_limits = limits;
    showUsage();
}

void BreakpointPanel::showUsage()
{
    QSet<quint32> addresses; // two lines may share one, and some take several
    int watched = 0;
    for (const auto &b : m_breakpoints) {
        if (!b.enabled)
            continue;
        addresses.unite(b.addresses);
        watched += b.kind != Kind::Code;
    }
    const int code = int(addresses.size());
    if (m_breakpoints.empty() && !m_limits)
        m_usage->setText(tr("Click left of a line number in the source, or add one here."));
    else if (!m_limits)
        m_usage->setText(tr("%1 for code and %2 for data switched on").arg(code).arg(watched));
    else
        m_usage->setText(tr("In use: %1 of the chip's %2 for code, %3 of %4 for data").arg(code).arg(m_limits->code).arg(watched).arg(m_limits->data) +
                         (code > m_limits->code || watched > m_limits->data ? tr("  –  ⚠ too many, switch some off") : QString()));
}

void BreakpointPanel::showMenu(const QPoint &pos)
{
    QMenu menu;
    if (auto *item = m_tree->itemAt(pos)) {
        const int number = item->data(0, kNumber).toInt();
        if (number < 0)
            return;
        const auto it = std::find_if(m_breakpoints.begin(), m_breakpoints.end(), [&](const auto &b) { return b.number == number; });
        if (it != m_breakpoints.end() && !it->file.isEmpty())
            menu.addAction(tr("Show source"), this, [this, number] { emit openRequested(number); });
        menu.addAction(tr("Change condition"), this, [this, item] { m_tree->editItem(item, Condition); });
        if (it != m_breakpoints.end() && it->kind == Kind::Code) {
            menu.addAction(it->log.isEmpty() ? tr("Log a message instead") : tr("Change message"), this, [this, item] { m_tree->editItem(item, Message); });
            if (!it->log.isEmpty())
                menu.addAction(tr("Stop instead"), this, [this, number] { emit logRequested(number, {}); });
        }
        menu.addAction(tr("Remove"), this, [this] { remove(m_tree->selectedItems()); });
        menu.addSeparator();
    }
    const auto all = [this](bool on) {
        for (const auto &b : std::vector(m_breakpoints))
            if (b.enabled != on)
                emit enableRequested(b.number, on);
    };
    const bool any = !m_breakpoints.empty();
    menu.addAction(tr("Switch all on"), this, [all] { all(true); })->setEnabled(any);
    menu.addAction(tr("Switch all off"), this, [all] { all(false); })->setEnabled(any);
    menu.addAction(tr("Remove all"), this, [this] {
        for (const auto &b : std::vector(m_breakpoints))
            emit removeRequested(b.number);
    })->setEnabled(any);
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}
