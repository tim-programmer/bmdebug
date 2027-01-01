// The breakpoints window: a list that can be edited in place, and a line to add more.
#pragma once
#include "app/gdb_session.h"

#include <QWidget>
#include <optional>

class QComboBox;
class QLabel;
class QLineEdit;
class QTreeWidget;
class QTreeWidgetItem;

class BreakpointPanel : public QWidget {
    Q_OBJECT
public:
    enum Column { Where, When, Condition, Message, Hits, Columns };

    explicit BreakpointPanel(QWidget *parent = nullptr);

    void show(const std::vector<GdbSession::Breakpoint> &breakpoints);
    void setHit(int number); // the one that stopped the core, or 0
    // What halts the core besides those: after them in the list, to be switched on and off.
    struct BuiltIn {
        QString where, when, tip;
        bool on;
        bool operator==(const BuiltIn &) const = default;
    };
    void setBuiltIns(const std::vector<BuiltIn> &all);
    int count() const { return int(m_breakpoints.size()); } // without those
    // How many the chip has. Unknown until connected.
    struct Limits { int code = 0, data = 0; };
    void setLimits(std::optional<Limits> limits);

    QTreeWidget *tree() const { return m_tree; }
    QLineEdit *input() const { return m_input; }
    QLineEdit *message() const { return m_message; }
    QComboBox *kind() const { return m_kind; }
    void setKind(GdbSession::Breakpoint::Kind kind, bool logs = false);
    QLabel *usage() const { return m_usage; }
    void remove(const QList<QTreeWidgetItem *> &items);

signals:
    void builtInToggled(int index, bool on);
    void addRequested(const QString &text, GdbSession::Breakpoint::Kind kind, const QString &log);
    void removeRequested(int number);
    void enableRequested(int number, bool on);
    void conditionRequested(int number, const QString &condition);
    void logRequested(int number, const QString &log);
    void openRequested(int number); // in the source view

private:
    void add();
    void showUsage();
    void showMenu(const QPoint &pos);

    QTreeWidget *m_tree;
    QLineEdit *m_input, *m_message;
    QComboBox *m_kind;
    QLabel *m_usage;
    std::vector<GdbSession::Breakpoint> m_breakpoints;
    std::vector<BuiltIn> m_builtIns; // their numbers are -1, -2 and so on
    std::optional<Limits> m_limits;
    int m_hit = 0;
    bool m_filling = false;
};
