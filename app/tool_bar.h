// Keep the controls in reach on a small screen. Lose labels in groups before
// letting Qt put whole buttons behind the overflow arrow.
#pragma once
#include <QEvent>
#include <QToolBar>
#include <QToolButton>

class ToolBar : public QToolBar {
public:
    explicit ToolBar(const QString &title) : QToolBar(title)
    {
        setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    }

    void compactTogether(const QList<QAction *> &actions)
    {
        Group group;
        for (auto *a : actions)
            if (auto *b = qobject_cast<QToolButton *>(widgetForAction(a)))
                group.buttons << b;
        m_groups << group;
    }

protected:
    bool event(QEvent *e) override
    {
        const bool result = QToolBar::event(e);
        if (isVisible() && (e->type() == QEvent::Resize || e->type() == QEvent::LayoutRequest || e->type() == QEvent::Show)) {
            // Measure the buttons themselves so this follows the system style and font.
            int spare = width() - sizeHint().width();
            const bool vertical = orientation() == Qt::Vertical;
            while ((vertical || spare < 0) && m_compact < m_groups.size()) {
                auto &group = m_groups[m_compact++];
                group.saved = 0;
                for (auto *b : group.buttons) {
                    const int before = b->sizeHint().width();
                    b->setToolButtonStyle(Qt::ToolButtonIconOnly);
                    group.saved += before - b->sizeHint().width();
                }
                spare += group.saved;
            }
            while (!vertical && m_compact && spare >= m_groups[m_compact - 1].saved) {
                const auto &group = m_groups[--m_compact];
                for (auto *b : group.buttons)
                    b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
                spare -= group.saved;
            }
        }
        return result;
    }

private:
    struct Group {
        QList<QToolButton *> buttons;
        int saved = 0;
    };
    QList<Group> m_groups;
    qsizetype m_compact = 0;
};
