// The source-level debugger: source view, call stack, local variables and breakpoints, with
// GDB behind them. The window provides the connection.
#pragma once
#include "app/gdb_session.h"
#include "app/instructions.h"
#include "app/source_view.h"

#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <map>

class BreakpointPanel;
class QLabel;
class QTreeWidget;
class QTreeWidgetItem;

class Debugger : public QObject {
    Q_OBJECT
public:
    explicit Debugger(QObject *parent = nullptr);

    SourceView *source() const { return m_source; }
    QTreeWidget *stack() const { return m_stack; }
    QWidget *stackPanel() const { return m_stackPanel; } // the same with what it is the stack of
    QWidget *taskBar() const { return m_taskBar; } // shown while it is that of a waiting task
    QTreeWidget *locals() const { return m_locals; }
    BreakpointPanel *breakpointPanel() const { return m_breaks; }
    GdbSession &gdb() { return m_gdb; }

    // Starts GDB when `on`, and ends it otherwise. Breakpoints are kept.
    void setEnabled(bool on);
    void setElf(const QString &path);
    void forgetElf() { m_elf.clear(); } // so that setElf() takes everything from the settings again
    // All the programs GDB should know. The first one is usually that of setElf().
    void setPrograms(const std::vector<GdbSession::ProgramFile> &programs);
    // Where definitions are looked up first.
    void setShownProgram(const QString &elf) { m_shownElf = elf; }
    bool hasBreakpoints() const; // enabled ones

    void toggleBreakpoint(const QString &file, int line);
    // Code by function, FILE:LINE or *ADDRESS, and data by the variable's name.
    void addBreakpoint(const QString &expression, GdbSession::Breakpoint::Kind kind, const QString &log = {});
    void toggleBreakpointAtCursor();
    // Shows or hides the instructions below a line, or those of all lines of the function around it.
    void toggleInstructions(SourceEdit *edit, int line);
    void showFunctionInstructions(SourceEdit *edit, int line);
    void toggleBreakpoint(quint32 address);
    void askLog(const QString &file, int line); // what to log there, instead of stopping
    // Shows where something in the source is defined. Works without a connection.
    void goToDefinition(const QString &expression, int line);
    void goToDefinitionAtCursor();
    // Opens a file by its name in the ELF, at a line unless that is 0.
    void showPlace(const QString &file, int line, const QString &name = {});

    // Where to find source files that have moved since the program was built.
    void setPathRules(const std::vector<PathMap::Rule> &rules);
    // The user says that `file`, which could not be opened, is `now` there.
    bool learnPath(const QString &file, const QString &now);
    void editPaths();

signals:
    // The mouse rests on something in the source.
    void hovered(SourceEdit *edit, const QString &expression, const QPoint &globalPos);
    void logWanted(); // a breakpoint that logs was added
    void breakpointAdded(); // the window may have to connect for it to take effect
    void message(const QString &text);
    void sourceWanted(); // something was opened in the source view
    // The user opened the menu on an expression in the source, and it gets extra entries.
    void expressionMenu(QMenu *menu, const QString &expression);

private:
    void setUpEdit(SourceEdit *edit);
    void startGdb();
    struct FileCode {
        QString elf;
        std::map<int, Instructions::Ranges> lines;
    };
    const FileCode &codeOf(const QString &file);
    void showInstructions(SourceEdit *edit, const std::vector<int> &lines);
    void addInstructionActions(QMenu &menu, SourceEdit *edit, int line);
    void updateElfTime();
    void showFrames();
    void showLocals();
    void showBreakpoints();
    void updateMarks();
    void askCondition(int number);
    void breakpointMenu(int number, const QPoint &globalPos);
    void fill(QTreeWidgetItem *parent, const std::vector<GdbSession::Value> &values);
    void openItem(QTreeWidgetItem *item);
    static QString pathOf(const QTreeWidgetItem *item);
    void save() const;

    GdbSession m_gdb;
    SourceView *m_source;
    Instructions m_instructions;
    QHash<QString, FileCode> m_code; // of files that were asked for
    QHash<QString, QString> m_codeElfs; // as GDB can read them
    unsigned m_codeEpoch = 0; // changes with the program
    QTreeWidget *m_stack, *m_locals;
    QWidget *m_stackPanel, *m_taskBar;
    QLabel *m_taskName;
    BreakpointPanel *m_breaks;
    QString m_elf, m_shownElf;
    std::vector<GdbSession::ProgramFile> m_programs;
    QElapsedTimer m_started;
    bool m_enabled = false, m_filling = false, m_restoring = false;
    std::vector<GdbSession::Breakpoint> m_kept; // survive a restart of GDB
    QSet<QString> m_open;                // expanded locals, by function and path
    QHash<QString, QString> m_previous, m_values; // to show what changed
    QString m_function;
};
