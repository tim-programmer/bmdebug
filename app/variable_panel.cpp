#include "app/variable_panel.h"
#include "app/variable_model.h"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QHeaderView>
#include <QLineEdit>
#include <QMenu>
#include <QShortcut>
#include <QStyledItemDelegate>
#include <QTreeView>
#include <QVBoxLayout>
#include <algorithm>

namespace {

// Offers the names of an enum, and leaves an open editor alone when the value changes.
class ValueDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        const QStringList names = index.data(VariableModel::ChoicesRole).toStringList();
        if (names.isEmpty())
            return QStyledItemDelegate::createEditor(parent, option, index);
        auto *box = new QComboBox(parent);
        box->setEditable(true); // numbers are fine as well
        box->setInsertPolicy(QComboBox::NoInsert);
        box->addItems(names);
        connect(box, &QComboBox::activated, this, [this, box] {
            auto *self = const_cast<ValueDelegate *>(this);
            emit self->commitData(box);
            emit self->closeEditor(box);
        });
        return box;
    }

    void setEditorData(QWidget *editor, const QModelIndex &index) const override
    {
        if (editor->property("filled").toBool())
            return;
        editor->setProperty("filled", true);
        if (auto *box = qobject_cast<QComboBox *>(editor)) {
            const QString text = index.data(Qt::EditRole).toString();
            box->setCurrentIndex(box->findText(text.section(QStringLiteral(" ("), 0, 0)));
            box->setEditText(text);
            box->lineEdit()->selectAll();
            return;
        }
        QStyledItemDelegate::setEditorData(editor, index);
    }

    void setModelData(QWidget *editor, QAbstractItemModel *model, const QModelIndex &index) const override
    {
        const auto *box = qobject_cast<QComboBox *>(editor);
        const auto *line = qobject_cast<QLineEdit *>(editor);
        const QString text = box ? box->currentText() : line ? line->text() : QString();
        // Leaving the editor without a change must not write anything.
        if (box || (line && line->isModified()))
            if (text != index.data(Qt::EditRole).toString())
                model->setData(index, text, Qt::EditRole);
    }
};

} // namespace

VariablePanel::VariablePanel(Kind kind, QWidget *parent) : QWidget(parent), m_kind(kind)
{
    m_model = new VariableModel(this);
    m_filter = new VariableFilter(this);
    m_filter->setFilterRole(VariableModel::PathRole);
    m_filter->setRecursiveFilteringEnabled(true);
    m_filter->setSourceModel(m_model);
    m_filter->setFilterCaseSensitivity(Qt::CaseInsensitive);
    m_tree = new QTreeView;
    m_tree->setModel(m_filter);
    m_tree->setUniformRowHeights(true);
    m_tree->setItemDelegateForColumn(VariableModel::Value, new ValueDelegate(this));
    m_tree->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QTreeView::customContextMenuRequested, this, &VariablePanel::showMenu);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    if (kind == Kind::All) {
        m_tree->setSortingEnabled(true);
        m_tree->sortByColumn(VariableModel::Name, Qt::AscendingOrder);
        auto *search = new QLineEdit;
        search->setPlaceholderText(tr("Filter, e.g. gains.kp"));
        search->setClearButtonEnabled(true);
        connect(search, &QLineEdit::textChanged, this, &VariablePanel::filterChanged);
        layout->addWidget(search);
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
        m_tree->setColumnWidth(VariableModel::Value, 110);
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
    if (text.size() < 2)
        return;
    // Reveal matches inside structs.
    for (const auto &index : m_model->ancestorsOfMatches(text))
        m_tree->expand(m_filter->mapFromSource(index));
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
    if (value.flags() & Qt::ItemIsEditable)
        menu.addAction(tr("Change value…"), this, [this, value] {
            m_tree->setCurrentIndex(value);
            m_tree->edit(value);
        });
    if (!text.isEmpty())
        menu.addAction(tr("Copy value"), this, [text] { QApplication::clipboard()->setText(text); });
    auto *hex = menu.addAction(tr("Hexadecimal"));
    hex->setCheckable(true);
    hex->setChecked(m_model->isHexadecimal(path));
    connect(hex, &QAction::triggered, this, [this, path](bool on) { emit hexadecimalRequested(path, on); });
    menu.addSeparator();
    if (index.data(VariableModel::BreakableRole).toBool())
        menu.addAction(tr("Stop when it changes"), this, [this, path] { emit breakRequested(path); });
    if (m_kind == Kind::All)
        menu.addAction(tr("Watch %1").arg(path), this, [this, path] { emit watchRequested(path, true); });
    else if (!index.parent().isValid())
        menu.addAction(tr("Remove from Watch"), this, [this, path] { emit watchRequested(path, false); });
    menu.exec(m_tree->viewport()->mapToGlobal(pos));
}
