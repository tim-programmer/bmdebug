// A table of an RTOS's tasks.
#pragma once
#include "probe/rtos.h"

#include <QAbstractTableModel>
#include <QWidget>
#include <vector>

class QLabel;
class QTreeView;

class TaskModel : public QAbstractTableModel {
    Q_OBJECT
public:
    enum Column { Name, State, Priority, WaitingFor, TicksLeft, StackNow, StackPeak, Columns };
    enum Role { SortRole = Qt::UserRole + 1, FillRole }; // FillRole: how full a stack is, 0 to 1

    using QAbstractTableModel::QAbstractTableModel;
    void setTasks(const std::vector<probe::RtosTask> &tasks); // in order of `id`
    void setLive(bool live);
    bool isLive() const { return m_live; }

    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_tasks.size()); }
    int columnCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : Columns; }
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

private:
    std::vector<probe::RtosTask> m_tasks;
    bool m_live = false;
};

class TaskPanel : public QWidget {
    Q_OBJECT
public:
    explicit TaskPanel(QWidget *parent = nullptr);

    void show(const probe::Rtos &rtos);
    void clear();
    void setLive(bool live); // if not, the last state is shown in grey

    QTreeView *table() const { return m_table; }
    QLabel *summary() const { return m_summary; }
    QLabel *hints() const { return m_hints; }

private:
    TaskModel *m_model;
    QTreeView *m_table;
    QLabel *m_summary, *m_hints;
};
