#include "app/event_panel.h"
#include "app/bar_delegate.h"
#include "app/plot_widget.h"

#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QScrollBar>
#include <QSplitter>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace {

enum Column { Name, Kind, Count, Rate, Load, Longest, Wait };
constexpr int kFill = Qt::UserRole, kSort = Qt::UserRole + 1, kTime = Qt::UserRole + 2;

struct Item : QTreeWidgetItem {
    using QTreeWidgetItem::QTreeWidgetItem;
    bool operator<(const QTreeWidgetItem &other) const override
    {
        const int c = treeWidget() ? treeWidget()->sortColumn() : int(Load);
        return c > Kind ? data(c, kSort).toDouble() < other.data(c, kSort).toDouble() : text(c) < other.text(c);
    }
};

} // namespace

EventPanel::EventPanel(QWidget *parent) : QWidget(parent)
{
    m_note = new QLabel;
    m_note->setWordWrap(true);
    auto *again = new QPushButton(tr("Start over"));
    again->setToolTip(tr("Count from now on"));
    connect(again, &QPushButton::clicked, this, &EventPanel::startOver);

    m_table = new QTreeWidget;
    m_table->setHeaderLabels({tr("Name"), tr("Kind"), tr("Times"), tr("Per second"), tr("CPU"), tr("Longest"), tr("Longest wait")});
    m_table->headerItem()->setToolTip(Load, tr("Without the time of interrupts that came in between"));
    m_table->headerItem()->setToolTip(Longest, tr("From start to end, with everything that came in between. Double-click to see it in the plot"));
    m_table->headerItem()->setToolTip(Wait, tr("Ready to run, while something else did. Double-click to see it in the plot"));
    m_table->setRootIsDecorated(false);
    m_table->setUniformRowHeights(true);
    m_table->setAllColumnsShowFocus(true);
    m_table->setItemDelegateForColumn(Load, new BarDelegate(kFill, m_table));
    m_table->setSortingEnabled(true);
    m_table->sortByColumn(Load, Qt::DescendingOrder);
    m_table->setColumnWidth(Name, 150);
    for (int c = Kind; c <= Wait; c++)
        m_table->setColumnWidth(c, 85);
    m_messages = new QTreeWidget;
    m_messages->setHeaderLabels({tr("Time (s)"), tr("Message")});
    m_messages->setRootIsDecorated(false);
    m_messages->setUniformRowHeights(true);
    m_messages->setToolTip(tr("Double-click to see it in the plot"));
    for (auto *tree : {m_table, m_messages})
        connect(tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item, int column) {
            if (const QVariant t = item->data(column == Wait ? int(Wait) : int(Name), kTime); t.isValid())
                emit timeRequested(t.toDouble());
        });

    auto *bar = new QHBoxLayout;
    bar->addWidget(m_note, 1);
    bar->addWidget(again);
    auto *split = new QSplitter;
    split->addWidget(m_table);
    split->addWidget(m_messages);
    split->setStretchFactor(0, 2);
    split->setStretchFactor(1, 1);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addLayout(bar);
    layout->addWidget(split, 1);
}

void EventPanel::setNote(const QString &text)
{
    if (m_note->text() != text)
        m_note->setText(text);
}

void EventPanel::clear()
{
    m_table->clear();
    m_items.clear();
    m_messages->clear();
    m_shown = 0;
}

void EventPanel::show(const EventLog &log)
{
    using What = EventLog::What;
    m_table->setSortingEnabled(false); // until all have their numbers
    for (auto it = m_items.begin(); it != m_items.end();) {
        if (log.stats().contains(it->first)) {
            ++it;
        } else {
            delete it->second;
            it = m_items.erase(it);
        }
    }
    for (const auto &[k, s] : log.stats()) {
        auto *&item = m_items[k];
        if (!item) {
            item = new Item(m_table);
            for (int c = Count; c <= Wait; c++)
                item->setTextAlignment(c, Qt::AlignRight | Qt::AlignVCenter);
        }
        const What what = EventLog::what(k);
        const double known = log.known();
        const auto put = [&](int column, double value, const QString &text) {
            item->setData(column, kSort, value);
            item->setText(column, text);
        };
        item->setText(Name, log.name(k));
        item->setText(Kind, what == What::Interrupt ? tr("interrupt") : what == What::Task ? tr("task") : what == What::Timer ? tr("timer") : what == What::Mark ? tr("mark") : QString());
        put(Count, double(s.count), s.count ? QLocale().toString(qulonglong(s.count)) : QString());
        put(Rate, known > 0 ? double(s.count) / known : 0, known > 0 && s.count ? QString::number(double(s.count) / known, 'f', 1) : QString());
        const double load = known > 0 ? s.total / known : 0;
        put(Load, load, QStringLiteral("%1%").arg(100 * load, 0, 'f', 1));
        item->setData(Load, kFill, load);
        const bool idle = what == What::Idle || what == What::Scheduler || what == What::Threads;
        put(Longest, s.longest, s.longest > 0 && !idle ? durationText(s.longest) : QString());
        put(Wait, s.longestWait, s.longestWait > 0 ? durationText(s.longestWait) : QString());
        if (s.longest > 0)
            item->setData(Name, kTime, s.longestAt + s.longest / 2);
        if (s.longestWait > 0)
            item->setData(Wait, kTime, s.longestWaitAt + s.longestWait / 2);
    }
    m_table->setSortingEnabled(true);

    const uint64_t all = log.notesBefore() + log.notes().size();
    if (all == m_shown)
        return;
    const auto *bar = m_messages->verticalScrollBar();
    const bool follow = bar->value() == bar->maximum();
    QList<QTreeWidgetItem *> fresh;
    for (uint64_t i = std::max(m_shown, log.notesBefore()); i < all; i++) {
        const auto &n = log.notes()[size_t(i - log.notesBefore())];
        auto *item = new QTreeWidgetItem({QString::number(n.time, 'f', 6), n.text});
        item->setData(0, kTime, n.time);
        if (n.level >= EventLog::Note::Level::Warning) {
            QFont bold = font();
            bold.setBold(true);
            item->setFont(1, bold);
        }
        fresh << item;
    }
    m_shown = all;
    m_messages->addTopLevelItems(fresh);
    if (const int extra = m_messages->topLevelItemCount() - 10'000; extra > 0)
        for (int i = 0; i < extra; i++)
            delete m_messages->takeTopLevelItem(0);
    if (follow)
        m_messages->scrollToBottom();
}
