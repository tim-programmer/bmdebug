#include "app/profile_panel.h"
#include "app/bar_delegate.h"

#include <QComboBox>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QPushButton>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace {

enum Column { Name, Share, Where };
constexpr int kFill = Qt::UserRole, kFile = Qt::UserRole + 1, kLine = Qt::UserRole + 2, kAddress = Qt::UserRole + 3;

struct Item : QTreeWidgetItem {
    using QTreeWidgetItem::QTreeWidgetItem;
    bool operator<(const QTreeWidgetItem &other) const override
    {
        const int column = treeWidget() ? treeWidget()->sortColumn() : int(Share);
        return column == Share ? data(Share, kFill).toDouble() < other.data(Share, kFill).toDouble() : text(column) < other.text(column);
    }
};

void fill(QTreeWidgetItem *item, const Profile::Line &line, double share)
{
    item->setText(Share, QStringLiteral("%1%").arg(100 * share, 0, 'f', 1));
    item->setData(Share, kFill, share);
    item->setText(Where, line.line ? QStringLiteral("%1:%2").arg(QFileInfo(line.file).fileName()).arg(line.line)
                                   : QStringLiteral("0x%1").arg(line.address, 8, 16, QLatin1Char('0')));
    item->setToolTip(Where, line.file);
    item->setData(Name, kFile, line.file);
    item->setData(Name, kLine, line.line);
    item->setData(Name, kAddress, line.address);
}

} // namespace

ProfilePanel::ProfilePanel(QWidget *parent) : QWidget(parent)
{
    m_range = new QComboBox;
    m_range->addItem(tr("Since the start"));
    m_range->addItem(tr("What the plot shows"));
    m_range->setToolTip(tr("Pause the plot and zoom in to see what ran just then"));
    connect(m_range, &QComboBox::currentIndexChanged, this, &ProfilePanel::rangeChanged);
    auto *again = new QPushButton(tr("Start over"));
    connect(again, &QPushButton::clicked, this, &ProfilePanel::startOver);
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_tree = new QTreeWidget;
    m_tree->setHeaderLabels({tr("Function"), tr("Time"), tr("Mostly at")});
    m_tree->setUniformRowHeights(true);
    m_tree->setItemDelegateForColumn(Share, new BarDelegate(kFill, m_tree));
    m_tree->setSortingEnabled(true);
    m_tree->sortByColumn(Share, Qt::DescendingOrder);
    m_tree->header()->setStretchLastSection(true);
    m_tree->setColumnWidth(Name, 230);
    m_tree->setExpandsOnDoubleClick(false);
    m_tree->setToolTip(tr("Double-click to see the source"));
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) { open(item, false); });
    connect(m_tree, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        const auto *item = m_tree->itemAt(pos);
        if (!item)
            return;
        // The items can change while the menu is open.
        const QString file = item->data(Name, kFile).toString();
        const int line = item->data(Name, kLine).toInt();
        const uint32_t address = item->data(Name, kAddress).toUInt();
        QMenu menu(this);
        menu.addAction(tr("Show the source"), this, [=, this] { emit placeRequested(file, line); })->setEnabled(line > 0);
        menu.addAction(tr("Show the instructions"), this, [=, this] { emit codeRequested(address); });
        menu.exec(m_tree->viewport()->mapToGlobal(pos));
    });
    auto *bar = new QHBoxLayout;
    bar->addWidget(m_range, 1);
    bar->addWidget(again);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addLayout(bar);
    layout->addWidget(m_note);
    layout->addWidget(m_tree, 1);
    clear();
}

bool ProfilePanel::onlyPlot() const { return m_range->currentIndex() == 1; }
void ProfilePanel::setOnlyPlot(bool on) { m_range->setCurrentIndex(on); }

void ProfilePanel::open(const QTreeWidgetItem *item, bool code)
{
    if (const int line = item->data(Name, kLine).toInt(); line > 0 && !code)
        emit placeRequested(item->data(Name, kFile).toString(), line);
    else
        emit codeRequested(item->data(Name, kAddress).toUInt());
}

void ProfilePanel::clear()
{
    m_items.clear();
    m_tree->clear();
    m_note->setText(tr("Start sampling to see which functions take the time"));
}

double ProfilePanel::share(const QString &function) const
{
    double sum = -1;
    for (int i = 0; i < m_tree->topLevelItemCount(); i++)
        if (const auto *item = m_tree->topLevelItem(i); item->text(Name) == function)
            sum = std::max(sum, 0.0) + item->data(Share, kFill).toDouble();
    return sum;
}

void ProfilePanel::show(const Profile::Result &r)
{
    if (r.unsupported) {
        m_items.clear();
        m_tree->clear();
        m_note->setText(tr("This core does not tell where it is while it runs, so there is nothing to count."));
        return;
    }
    m_note->setText(r.samples ? tr("%L1 samples").arg(r.samples) + (r.complete ? QString() : tr(", still looking up names"))
                              : tr("No samples so far"));
    // Items stay where they can, so that what is open or selected remains so.
    m_tree->setUpdatesEnabled(false);
    m_tree->setSortingEnabled(false);
    auto old = std::exchange(m_items, {});
    for (const auto &f : r.functions) {
        const QString key = f.name + QLatin1Char('\n') + f.lines.front().file;
        QTreeWidgetItem *item = old.take(key);
        if (!item)
            item = new Item(m_tree);
        m_items[key] = item;
        item->setText(Name, f.name.isEmpty() ? tr("(unknown)") : f.name);
        fill(item, f.lines.front(), double(f.samples) / double(r.samples));
        const int count = int(std::min<size_t>(f.lines.size(), 100));
        while (item->childCount() > count)
            delete item->takeChild(count);
        while (item->childCount() < count)
            new Item(item);
        for (int i = 0; i < count; i++) {
            const auto &line = f.lines[size_t(i)];
            fill(item->child(i), line, double(line.samples) / double(r.samples));
        }
    }
    qDeleteAll(old);
    m_tree->setSortingEnabled(true);
    m_tree->setUpdatesEnabled(true);
}
