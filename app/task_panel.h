// A table of an RTOS's tasks.
#pragma once
#include "probe/rtos.h"

#include <QAbstractTableModel>
#include <QWidget>
#include <map>
#include <vector>

class QCheckBox;
class QLabel;
class QTreeView;

class TaskModel : public QAbstractTableModel {
    Q_OBJECT
public:
    enum Column { Name, State, Priority, Load, WaitingFor, TicksLeft, StackNow, StackPeak, Number, Columns };
    enum Role { SortRole = Qt::UserRole + 1, FillRole }; // FillRole: length of the bar, 0 to 1

    using QAbstractTableModel::QAbstractTableModel;
    void setTasks(const std::vector<probe::RtosTask> &tasks); // in order of `id`
    void setLoad(std::map<uint32_t, double> load); // shares of the core's time by task
    void setLive(bool live);
    void setLowIsUrgent(bool low) { m_lowIsUrgent = low; } // before setTasks()
    bool isLive() const { return m_live; }
    const probe::RtosTask &task(int row) const { return m_tasks[size_t(row)]; }

    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_tasks.size()); }
    int columnCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : Columns; }
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

private:
    std::vector<probe::RtosTask> m_tasks;
    std::map<uint32_t, double> m_load;
    bool m_live = false, m_lowIsUrgent = false;
};

class TaskPanel : public QWidget {
    Q_OBJECT
public:
    explicit TaskPanel(QWidget *parent = nullptr);

    void show(const probe::Rtos &rtos);
    void clear();
    void setLoad(const std::map<uint32_t, double> &load);
    // Whether to sample which task runs, which the load and the timeline need.
    bool timeline() const;
    // Whether to sample with it if an interrupt is active, for a row of its own.
    bool interrupts() const;
    void setInterruptsKnown(bool on) { m_canInterrupts = on; } // whether the core tells which one it is in
    void setInterrupts(bool on);
    void setInterruptNames(const std::map<uint32_t, QString> &names); // a row for each
    void setTimeline(bool on);
    void setTimelinePossible(bool possible);
    // If not live, the last state is shown in grey. In a snapshot nothing more can be sampled.
    void setLive(bool live, bool recorded = false);

    QTreeView *table() const { return m_table; }
    QLabel *summary() const { return m_summary; }
    QLabel *hints() const { return m_hints; }

signals:
    void timelineChanged(bool on);
    void interruptsChanged(bool on);
    void stackRequested(const probe::RtosTask &task);

private:
    TaskModel *m_model;
    QTreeView *m_table;
    void showSummary();
    void showTasks();

    bool m_canInterrupts = true;
    QCheckBox *m_timeline, *m_interrupts;
    std::vector<probe::RtosTask> m_tasks; // without the row for the interrupts
    bool m_interruptLoad = false;         // whether there is some
    std::map<uint32_t, QString> m_interruptNames;
    QString m_state, m_busy; // parts of the summary
    bool m_sampling = false, m_counted = false; // the latter: the kernel counts the load itself
    QLabel *m_summary, *m_hints;
};
