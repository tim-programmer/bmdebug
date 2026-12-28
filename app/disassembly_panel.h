// The instructions around where the core is, between the source lines they come from.
#pragma once
#include "app/gdb_session.h"

#include <QWidget>

class QLineEdit;
class QTreeWidget;
class QTreeWidgetItem;

class DisassemblyPanel : public QWidget {
    Q_OBJECT
public:
    explicit DisassemblyPanel(GdbSession &gdb, QWidget *parent = nullptr);

    // A function or an address. Also works without a target, as far as the ELF has the code.
    void open(const QString &place);
    QTreeWidget *tree() const { return m_tree; }
    QLineEdit *place() const { return m_place; }
    QTreeWidgetItem *itemAt(uint32_t address) const { return m_items.value(address); }
    uint32_t current() const { return m_current; } // where the core or the caller is, or 0

signals:
    void breakpointToggled(uint32_t address);
    void message(const QString &text);

protected:
    void showEvent(QShowEvent *event) override;

private:
    void follow(); // the frame that is shown
    void load(const QString &place, bool asked);
    void mark();
    QString sourceLine(const QString &file, int line);

    GdbSession &m_gdb;
    QTreeWidget *m_tree;
    QLineEdit *m_place;
    QHash<uint32_t, QTreeWidgetItem *> m_items;
    QHash<QString, QStringList> m_files; // their lines
    uint32_t m_current = 0;
    unsigned m_asked = 0;
};
