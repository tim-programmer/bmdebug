// Numbers and messages from the events that the firmware records.
#pragma once
#include "app/event_log.h"

#include <QWidget>
#include <optional>

class QLabel;
class QTreeWidget;
class QTreeWidgetItem;

class EventPanel : public QWidget {
    Q_OBJECT
public:
    explicit EventPanel(QWidget *parent = nullptr);

    void show(const EventLog &log);
    void clear();
    void setNote(const QString &text);
    QLabel *note() const { return m_note; }
    QTreeWidget *table() const { return m_table; }
    QTreeWidget *messages() const { return m_messages; }

signals:
    void startOver();
    void timeRequested(double t);

private:
    QLabel *m_note;
    QTreeWidget *m_table, *m_messages;
    std::map<EventLog::Key, QTreeWidgetItem *> m_items;
    uint64_t m_shown = 0; // notes, with those that are gone
};
