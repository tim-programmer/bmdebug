// Drives a GDB process for source-level debugging. It serves for browsing source without a
// target too, and only connects when told to, because connecting halts the core.
#pragma once
#include "app/path_map.h"
#include "probe/saved_context.h"
#include "app/mi.h"

#include <memory>
#include <QTemporaryDir>
#include <QHash>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <functional>
#include <optional>
#include <vector>

class GdbSession : public QObject {
    Q_OBJECT
public:
    enum class State { Off, Offline, Connecting, Halted, Running };

    struct Frame {
        int level = 0;
        uint32_t address = 0;
        QString function, file; // the file has its full path, or is empty if unknown
        int line = 0;
    };
    struct Breakpoint {
        enum class Kind { Code, Write, Read, Access };
        int number = 0; // GDB's
        QString file;   // empty for data, and for code without debug information
        int line = 0;
        QString condition;
        bool enabled = true;
        int hits = 0;
        Kind kind = Kind::Code;
        QString expression; // the variable, or for code what it was set by, unless that is the line
        QString function;
        QSet<quint32> addresses; // of code: none, or several if the compiler has copied it
        bool atInstruction() const { return expression.startsWith(QLatin1Char('*')); } // rather than a line
        QString log = {}; // of code: say this instead of stopping, with values for {expressions}
    };
    struct Value {
        QString name, type, value;
        QString handle;  // for children(); empty for a plain value
        bool expandable = false;
    };

    // `Breakpoint::log`, taken apart.
    struct LogFormat {
        QStringList texts; // around the expressions, so one more than there are of those
        QStringList expressions;
        bool operator==(const LogFormat &) const = default;
    };
    static std::optional<LogFormat> logFormat(const QString &log); // nothing if the braces do not match

    explicit GdbSession(QObject *parent = nullptr);
    ~GdbSession() override;

    static QString findGdb(bool riscv = false); // empty if there is none that knows ARM, or RISC-V

    struct ProgramFile {
        QString elf;
        quint32 address = 0; // somewhere in its code
        bool operator==(const ProgramFile &) const = default;
    };
    // Several programs can be in the target. No two of them may be in the same place.
    QString forGdb(const QString &elf); // the file that GDB should read for it
    void start(const QString &gdb, const std::vector<ProgramFile> &programs);
    // Changes them without letting go of the target.
    void setPrograms(const std::vector<ProgramFile> &programs);
    void quit();
    State state() const { return m_state; }
    bool attached() const { return m_state == State::Halted || m_state == State::Running; }

    // `faulted`: the core halted because of a fault. GDB does not tell when it connects.
    void connectTarget(quint16 port, bool thenContinue, bool faulted = false);
    // To be called when the server ends the connection.
    void disconnected();

    void resume();
    void interrupt();
    void stepOver();
    void stepInto();
    void stepOut();
    void stepInstruction();
    void reset(bool halt);

    const std::vector<Frame> &frames() const { return m_frames; }
    int currentFrame() const { return m_frame; }
    // GDB's word for why the core stopped, such as "breakpoint-hit".
    const QString &stopReason() const { return m_reason; }
    bool faulted() const { return m_faulted; } // the core stopped on entry to a fault handler
    int stopBreakpoint() const { return m_stopNumber; } // the breakpoint's number, or 0
    const QString &stopDetail() const { return m_stopDetail; } // how a watched variable changed
    void selectFrame(int level);
    // Shows the frames of a task that is not running, given where its stack pointer was saved.
    // This lasts until the core moves, or showCore().
    void showTask(const QString &name, const probe::SavedContext &saved);
    void showCore();
    // The halted core has changed without GDB having done that, for instance by a reset.
    void lookAgain();
    const QString &shownTask() const { return m_task; } // empty for the core itself
    const std::vector<Value> &locals() const { return m_locals; }
    void children(const QString &handle, std::function<void(std::vector<Value>)> then);
    void evaluate(const QString &expression, std::function<void(QString)> then);

    struct Register {
        QString name, value; // hexadecimal, or a decimal fraction
        QString symbol;      // where it points into the program, if it does
    };
    // Those of the frame that is shown. Only answers while the core is halted.
    void registers(std::function<void(std::vector<Register>)> then, int frame = -1); // or of another one
    void setRegister(const QString &name, const QString &value); // of the core itself

    struct Instruction {
        uint32_t address = 0;
        QString function, text, opcodes;
        int offset = 0; // in the function
    };
    struct CodeLine {
        QString file; // as in Frame
        int line = 0; // 0: unknown
        std::vector<Instruction> instructions;
    };
    // The function by that name or around that address, or a few instructions if there is none.
    // Does nothing while the core runs. `then` gets nothing and an error if that fails.
    void disassemble(const QString &place, std::function<void(std::vector<CodeLine>, QString error)> then);

    // A running core is halted for a moment to change breakpoints.
    const std::vector<Breakpoint> &breakpoints() const { return m_breakpoints; }
    void addBreakpoint(const QString &file, int line);
    // By `expression` if it has one, or else by file and line. `number` and `hits` do not matter.
    void addBreakpoint(const Breakpoint &wanted);
    void removeBreakpoint(int number);
    void setCondition(int number, const QString &condition);
    void setEnabled(int number, bool enabled);
    void setLog(int number, const QString &log); // empty: stop there

    const QStringList &sources() const { return m_sources; } // full paths on this computer
    const QStringList &sourcesInElf() const { return m_listed; } // the same as GDB has them
    // All file names here are those of this computer, and only GDB sees the ones in the ELF.
    void setPaths(const PathMap &paths);
    QString localName(const QString &inElf);
    QString nameInElf(const QString &file) const { return m_names.value(file, file); }
    // The lines of a file that have code.
    void codeLines(const QString &file, std::function<void(QSet<int>)> then);

signals:
    void stateChanged();
    void framesChanged(); // the core stopped somewhere, or another frame was selected
    void localsChanged();
    void breakpointsChanged();
    void sourcesChanged();
    void message(const QString &text); // something went wrong
    void logged(const QString &text);  // by a breakpoint that logs

private:
    using Reply = std::function<void(const MiRecord &)>;
    void send(const QString &command, Reply reply = {});
    void readOutput();
    void handle(const MiRecord &record);
    void stopped(const QVariantMap &data);
    void setState(State state);
    void execute(const QString &command);
    void clearViews();
    void refresh();
    void showFrames();
    void readLocals();
    void leaveTask();
    int firstOwnFrame() const;
    void updateBreakpoint(const QVariantMap &data);
    // `replaced` goes, and its place in the list is taken, once GDB has accepted the new one.
    void insert(const Breakpoint &wanted, int replaced);
    void readConsole(const QString &text);
    void logFailed(const QString &error);
    // Switches off what the chip had no room for, if that is what `error` is about.
    bool dropRefused(const MiRecord &error);
    void resumeOurs();
    void pause();
    // Runs `f` while GDB accepts commands, that is, not while the core runs.
    void whileHalted(std::function<void()> f);
    Frame frameOf(const QVariantMap &data);

    QProcess m_process{this};
    QByteArray m_buffer;
    State m_state = State::Off;
    int m_token = 0, m_runToken = 0; // the latter started the core
    QString m_line; // what GDB has printed of a line so far
    QHash<int, LogFormat> m_logs; // by the number that GDB prints with the values
    int m_lastLog = 0;
    QString m_notes; // what GDB has said since its last answer
    QHash<int, Reply> m_replies;
    const bool m_log = qEnvironmentVariableIsSet("BMDEBUG_LOG_GDB"); // to stderr, for finding faults
    bool m_quitting = false;
    bool m_pausing = false;     // we interrupted the core ourselves, and mean to let it go on
    bool m_goingOn = false;     // it has been told to, and takes no more commands
    bool m_canLogValues = true;
    std::vector<std::function<void()>> m_whenHalted;
    std::vector<Frame> m_frames;
    int m_frame = 0;
    QString m_task;
    uint32_t m_taskEnd = 0; // where FreeRTOS tasks return to if they do, which is no caller
    bool m_shown = false; // whether the views hold anything
    QString m_reason, m_stopDetail;
    int m_stopNumber = 0;
    int m_stale = 0; // connections that ended before GDB answered
    bool m_faulted = false, m_faultedBefore = false;
    std::vector<Value> m_locals;
    unsigned m_epoch = 0;       // counts stops and frame changes, to drop late replies
    QStringList m_handles;
    std::vector<Breakpoint> m_breakpoints;
    void findSources();
    void listSources();
    void addProgram(const QString &path, bool first);
    std::unique_ptr<QTemporaryDir> m_copies;
    int m_copied = 0;
    std::vector<ProgramFile> m_programs;
    void whenListed(std::function<void()> then);

    QStringList m_sources, m_listed;
    PathMap m_paths;
    QHash<QString, QString> m_files, m_names; // from the name in the ELF, and back to it
    bool m_isListed = false;
    std::vector<std::function<void()>> m_whenListed;
};
