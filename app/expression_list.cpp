#include "app/expression_list.h"

#include <QContextMenuEvent>
#include <QHeaderView>
#include <QKeyEvent>
#include <QMenu>
#include <QPixmap>
#include <QSignalBlocker>
#include <algorithm>

ExpressionList::ExpressionList(QWidget *parent) : QTreeWidget(parent)
{
    setHeaderLabels({tr("Expressions")});
    setRootIsDecorated(false);
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    setToolTip(tr("Tick one to plot it. Double-click to change it, press Delete to remove it"));
    setContextMenuPolicy(Qt::CustomContextMenu);
    hide();
    // Not from within its own signals: what they set off fills the list anew.
    connect(this, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item) {
        emit toggled(item->text(0), item->checkState(0) == Qt::Checked);
    }, Qt::QueuedConnection);
    connect(this, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) { emit changeRequested(item->text(0)); });
    connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        const auto *item = itemAt(pos);
        if (!item)
            return;
        const QString text = item->text(0);
        QMenu menu(this);
        const auto *change = menu.addAction(tr("Change…")), *remove = menu.addAction(tr("Remove"));
        const auto *chosen = menu.exec(viewport()->mapToGlobal(pos));
        if (chosen == change)
            emit changeRequested(text);
        else if (chosen == remove)
            emit removeRequested(text);
    });
}

void ExpressionList::show(const QStringList &all, const std::map<QString, QColor> &plotted)
{
    const QSignalBlocker quiet(this);
    const bool resized = all.size() != topLevelItemCount();
    while (topLevelItemCount() > all.size())
        delete takeTopLevelItem(topLevelItemCount() - 1);
    while (topLevelItemCount() < all.size())
        new QTreeWidgetItem(this);
    for (int i = 0; i < all.size(); i++) {
        auto *item = topLevelItem(i);
        const auto it = plotted.find(all[i]);
        item->setText(0, all[i]);
        item->setCheckState(0, it != plotted.end() ? Qt::Checked : Qt::Unchecked);
        QPixmap mark(12, 12);
        mark.fill(it != plotted.end() ? it->second : QColor(Qt::transparent));
        item->setIcon(0, mark);
    }
    setVisible(!all.isEmpty());
    if (resized)
        updateGeometry();
    viewport()->update(); // as the signals that would do it are blocked
}

QSize ExpressionList::sizeHint() const
{
    const int row = topLevelItemCount() ? std::max(sizeHintForRow(0), 1) : 0;
    return {200, header()->sizeHint().height() + row * std::min(topLevelItemCount(), 8) + 2 * frameWidth() + 2};
}

void ExpressionList::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Delete && currentItem())
        emit removeRequested(currentItem()->text(0));
    else
        QTreeWidget::keyPressEvent(event);
}
