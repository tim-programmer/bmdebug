#include "app/variable_panel.h"
#include "app/value_delegate.h"
#include "app/variable_model.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QShortcut>
#include <QStyledItemDelegate>
#include <QTreeView>
#include <QVBoxLayout>
#include <algorithm>

VariablePanel::VariablePanel(Kind kind, QWidget *parent) : QWidget(parent), m_kind(kind)
{
    m_model = new VariableModel(this);
    m_filter = new VariableFilter(this);
    m_filter->setFilterRole(VariableModel::PathRole);
    m_filter->setRecursiveFilteringEnabled(true);
    m_filter->setSourceModel(m_model);
    m_filter->setFilterCaseSensitivity(Qt::CaseInsensitive);
    m_tree = new QTreeView;
    m_tree->setAccessibleName(kind == Kind::All ? tr("Variables") : tr("Watch"));
    m_tree->setModel(m_filter);
    m_tree->setUniformRowHeights(true);
    m_tree->setAlternatingRowColors(true);
    m_tree->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_tree->installEventFilter(this);
    m_tree->setItemDelegateForColumn(VariableModel::Value, new ValueDelegate(this, VariableModel::ChoicesRole));
    m_tree->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QTreeView::customContextMenuRequested, this, &VariablePanel::showMenu);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    if (kind == Kind::All) {
        m_tree->setSortingEnabled(true);
        m_tree->sortByColumn(VariableModel::Name, Qt::AscendingOrder);
        m_search = new QLineEdit;
        m_search->setAccessibleName(tr("Filter variables"));
        m_search->setPlaceholderText(tr("Find a variable (Ctrl+K)"));
        m_search->setToolTip(tr("Filter by name or member, e.g. gains.kp. Press Enter to plot the first match, Down to browse, Esc to clear"));
        m_search->setClearButtonEnabled(true);
        m_search->installEventFilter(this);
        connect(m_search, &QLineEdit::textChanged, this, &VariablePanel::filterChanged);
        connect(m_search, &QLineEdit::returnPressed, this, [this] { firstMatch(true); });
        layout->addWidget(m_search);
        m_noMatch = new QLabel(tr("No matching variables.\nPress Esc to clear the filter."));
        m_noMatch->setAlignment(Qt::AlignCenter);
        m_noMatch->setWordWrap(true);
        m_noMatch->hide();
        (new QVBoxLayout(m_tree->viewport()))->addWidget(m_noMatch);
    } else {
        auto *remove = new QShortcut(QKeySequence::Delete, m_tree, nullptr, nullptr, Qt::WidgetShortcut);
        connect(remove, &QShortcut::activated, this, [this] {
            QModelIndex index = m_tree->currentIndex();
            while (index.parent().isValid())
                index = index.parent();
            if (index.isValid())
                emit watchRequested(index.siblingAtColumn(0).data(VariableModel::PathRole).toString(), false);
        });
    }
    layout->addWidget(m_tree);

    connect(m_model, &VariableModel::toggled, this, &VariablePanel::toggled);
    connect(m_model, &VariableModel::edited, this, &VariablePanel::edited);
    connect(m_model, &VariableModel::message, this, &VariablePanel::message);
}

void VariablePanel::setProgram(const probe::Program *program, std::vector<probe::Node> nodes)
{
    // Only the watch list is filled more than once per program, so keep its look.
    const bool first = m_model->columnCount() == 0 || m_kind == Kind::All;
    QStringList open;
    std::vector<int> widths;
    if (!first) {
        for (int row = 0; row < m_filter->rowCount(); row++)
            if (const auto index = m_filter->index(row, 0); m_tree->isExpanded(index))
                open << index.data(VariableModel::PathRole).toString();
        for (int c = 0; c < VariableModel::Columns; c++)
            widths.push_back(m_tree->columnWidth(c));
    }
    m_model->setProgram(program, std::move(nodes));
    if (first) {
        m_tree->resizeColumnToContents(VariableModel::Name);
        const int name = std::clamp(m_tree->columnWidth(VariableModel::Name), 130, 240);
        m_tree->setColumnWidth(VariableModel::Name, name);
        m_tree->setColumnWidth(VariableModel::Value, m_tree->fontMetrics().horizontalAdvance(QStringLiteral("-4294967295")) + 16);
        if (m_search)
            filterChanged(m_search->text());
        return;
    }
    for (int c = 0; c < VariableModel::Columns; c++)
        m_tree->setColumnWidth(c, widths[size_t(c)]);
    for (int row = 0; row < m_filter->rowCount(); row++)
        if (const auto index = m_filter->index(row, 0); open.contains(index.data(VariableModel::PathRole).toString()))
            m_tree->expand(index);
}

void VariablePanel::setMarked(const std::vector<probe::Variable> &variables, const std::vector<QColor> &colors)
{
    m_model->setMarked(variables, colors);
}

void VariablePanel::setHexadecimal(const QStringList &paths) { m_model->setHexadecimal(paths); }

void VariablePanel::setLive(bool live)
{
    if (m_model->isLive() == live)
        return;
    m_model->setLive(live);
    m_tree->viewport()->update();
}

std::vector<int> VariablePanel::visible() const
{
    std::vector<int> entries;
    if (!m_tree->isVisible())
        return entries;
    const int bottom = m_tree->viewport()->height();
    for (QModelIndex i = m_tree->indexAt({0, 0}).siblingAtColumn(0); i.isValid() && m_tree->visualRect(i).top() < bottom;
         i = m_tree->indexBelow(i))
        entries.push_back(i.data(VariableModel::EntryRole).toInt());
    return entries;
}

void VariablePanel::addWords(std::vector<uint32_t> &words) const { m_model->addWords(visible(), words); }

void VariablePanel::showValues(const probe::Snapshot &snapshot) { m_model->showValues(visible(), snapshot); }

void VariablePanel::filterChanged(const QString &text)
{
    m_filter->setFilterFixedString(text);
    m_noMatch->setVisible(!text.isEmpty() && m_filter->rowCount() == 0);
    if (text.size() < 2)
        return;
    // Reveal matches inside structs.
    for (const auto &index : m_model->ancestorsOfMatches(text))
        m_tree->expand(m_filter->mapFromSource(index));
}

void VariablePanel::firstMatch(bool plot)
{
    QModelIndex row = m_filter->index(0, VariableModel::Name);
    if (!row.isValid())
        return;
    // A struct can be visible only because a member matches.
    while (!row.data(VariableModel::PathRole).toString().contains(m_search->text(), Qt::CaseInsensitive)) {
        const QModelIndex child = m_filter->index(0, VariableModel::Name, row);
        if (!child.isValid())
            break;
        m_tree->expand(row);
        row = child;
    }
    m_tree->setCurrentIndex(row);
    if (plot && !m_search->text().isEmpty() && (row.flags() & Qt::ItemIsUserCheckable)) {
        m_filter->setData(row, Qt::Checked, Qt::CheckStateRole);
        m_search->selectAll(); // ready for the next variable
    } else {
        m_tree->setFocus();
    }
}

bool VariablePanel::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::KeyPress) {
        const auto *key = static_cast<QKeyEvent *>(event);
        if (object == m_search && key->key() == Qt::Key_Down) {
            firstMatch(false);
            return true;
        }
        if (m_search && key->key() == Qt::Key_Escape && !m_search->text().isEmpty()) {
            m_search->clear();
            m_search->setFocus();
            return true;
        }
        if (object == m_tree && key->key() == Qt::Key_F2) {
            const auto value = m_tree->currentIndex().siblingAtColumn(VariableModel::Value);
            if (value.flags() & Qt::ItemIsEditable) {
                m_tree->setCurrentIndex(value);
                m_tree->edit(value);
                return true;
            }
        }
    }
    return QWidget::eventFilter(object, event);
}

void VariablePanel::showMenu(const QPoint &pos)
{
    const QModelIndex index = m_tree->indexAt(pos).siblingAtColumn(0);
    if (!index.isValid())
        return;
    const QString path = index.data(VariableModel::PathRole).toString();
    const QModelIndex value = index.siblingAtColumn(VariableModel::Value);
    const QString text = value.data().toString();
    QMenu menu;
    menu.setToolTipsVisible(true);
    if (value.flags() & Qt::ItemIsEditable)
        menu.addAction(tr("Change value…"), this, [this, value] {
            m_tree->setCurrentIndex(value);
            m_tree->edit(value);
        });
    if (!text.isEmpty())
        menu.addAction(tr("Copy value"), this, [text] { QApplication::clipboard()->setText(text); });
    menu.addAction(tr("Copy name"), this, [path] { QApplication::clipboard()->setText(path); });
    if (const QString address = index.siblingAtColumn(VariableModel::Address).data().toString(); !address.isEmpty())
        menu.addAction(tr("Copy address"), this, [address] { QApplication::clipboard()->setText(address); });
    auto *hex = menu.addAction(tr("Hexadecimal"));
    hex->setCheckable(true);
    hex->setChecked(m_model->isHexadecimal(path));
    connect(hex, &QAction::triggered, this, [this, path](bool on) { emit hexadecimalRequested(path, on); });
    menu.addSeparator();
    if (index.data(VariableModel::BreakableRole).toBool())
        menu.addAction(tr("Stop when it changes"), this, [this, path] { emit breakRequested(path); });
    if (index.data(VariableModel::BreakableRole).toBool() || m_traced.contains(path)) {
        auto *trace = menu.addAction(tr("Plot each write (SWO)"));
        trace->setCheckable(true);
        trace->setChecked(m_traced.contains(path));
        trace->setToolTip(tr("The chip sends every value it gets, with the exact time"));
        connect(trace, &QAction::triggered, this, [this, path](bool on) { emit traceRequested(path, on); });
    }
    if (index.flags() & Qt::ItemIsUserCheckable)
        menu.addAction(tr("Use in an expression"), this, [this, path] { emit expressionRequested(path); });
    menu.addAction(tr("Show in memory"), this, [this, path] { emit memoryRequested(path); });
    if (m_kind == Kind::All)
        menu.addAction(tr("Watch %1").arg(path), this, [this, path] { emit watchRequested(path, true); });
    else if (!index.parent().isValid())
        menu.addAction(tr("Remove from Watch"), this, [this, path] { emit watchRequested(path, false); });
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}
