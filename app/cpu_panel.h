// The core's own registers while it is halted.
#pragma once
#include "app/gdb_session.h"

#include <QHash>
#include <QWidget>

class QLabel;
class QTreeWidget;
class QTreeWidgetItem;

class CpuPanel : public QWidget {
    Q_OBJECT
public:
    explicit CpuPanel(GdbSession &gdb, QWidget *parent = nullptr);

    QTreeWidget *tree() const { return m_tree; }
    QTreeWidgetItem *item(const QString &name) const { return m_items.value(name); }
    // What a register's bits stand for, such as the flags of xPSR.
    static QString meaning(const QString &name, uint32_t value);

signals:
    void memoryRequested(uint32_t address);
    void codeRequested(uint32_t address);

protected:
    void showEvent(QShowEvent *event) override;

private:
    void refresh();
    void fill(const std::vector<GdbSession::Register> &registers);

    GdbSession &m_gdb;
    QTreeWidget *m_tree;
    QLabel *m_note;
    QHash<QString, QTreeWidgetItem *> m_items;
    bool m_filling = false;
    unsigned m_asked = 0;
};
