// Draws a bar behind a number, as long as the share that the item gives for it.
#pragma once
#include <QPainter>
#include <QStyledItemDelegate>
#include <algorithm>

class BarDelegate : public QStyledItemDelegate {
public:
    BarDelegate(int role, QObject *parent) : QStyledItemDelegate(parent), m_role(role) { }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        const QVariant fill = index.data(m_role); // 0 to 1, or nothing for no bar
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

private:
    int m_role;
};
