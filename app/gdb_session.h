// Drives a GDB process for source-level debugging. It serves for browsing source without a
// target too, and only connects when told to, because connecting halts the core.
#pragma once
#include "app/mi.h"

#include <QHash>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <functional>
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
        int number = 0; // GDB's
        QString file;
        int line = 0;
        QString condition;
        bool enabled = true;
        int hits = 0;
    };
    struct Value {
        QString name, type, value;
        QString handle;  // for children(); empty for a plain value
        bool expandable = false;
    };

    explicit GdbSession(QObject *parent = nullptr);
    ~GdbSession() override;

    static QString findGdb(); // empty if there is none that knows ARM

    void start(const QString &gdb, const QString &elf);
    void quit();
    State state() const { return m_state; }
    bool attached() const { return m_state == State::Halted || m_state == State::Running; }

    void connectTarget(quint16 port, bool thenContinue);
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
    void selectFrame(int level);
    const std::vector<Value> &locals() const { return m_locals; }
    void children(const QString &handle, std::function<void(std::vector<Value>)> then);
    void evaluate(const QString &expression, std::function<void(QString)> then);

    // A running core is halted for a moment to change breakpoints.
    const std::vector<Breakpoint> &breakpoints() const { return m_breakpoints; }
    void addBreakpoint(const QString &file, int line, const QString &condition = {}, bool enabled = true);
    void removeBreakpoint(int number);
    void setCondition(int number, const QString &condition);
    void setEnabled(int number, bool enabled);

    const QStringList &sources() const { return m_sources; } // full paths
    // The lines of a file that have code.
    void codeLines(const QString &file, std::function<void(QSet<int>)> then);

signals:
    void stateChanged();
    void framesChanged(); // the core stopped somewhere, or another frame was selected
    void localsChanged();
    void breakpointsChanged();
    void sourcesChanged();
    void message(const QString &text); // something went wrong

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
    void readLocals();
    void updateBreakpoint(const QVariantMap &data);
    // Runs `f` while GDB accepts commands, that is, not while the core runs.
    void whileHalted(std::function<void()> f);
    static Frame frameOf(const QVariantMap &data);

    QProcess m_process{this};
    QByteArray m_buffer;
    State m_state = State::Off;
    int m_token = 0;
    QHash<int, Reply> m_replies;
    const bool m_log = qEnvironmentVariableIsSet("BMDEBUG_LOG_GDB"); // to stderr, for finding faults
    bool m_quitting = false;
    bool m_pausing = false;     // we interrupted the core ourselves, and mean to let it go on
    std::vector<std::function<void()>> m_whenHalted;
    std::vector<Frame> m_frames;
    int m_frame = 0;
    bool m_shown = false; // whether the views hold anything
    QString m_reason;
    std::vector<Value> m_locals;
    unsigned m_epoch = 0;       // counts stops and frame changes, to drop late replies
    QStringList m_handles;
    std::vector<Breakpoint> m_breakpoints;
    QStringList m_sources;
};
