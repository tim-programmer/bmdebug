// Carries out what scripts ask for: see docs/scripting.md. Needs no window.
#pragma once
#include "app/event_log.h"
#include "app/expression.h"
#include "app/packs.h"
#include "probe/flash.h"
#include "probe/live_sampler.h"
#include "probe/rtos.h"
#include "probe/rtt.h"
#include "probe/source_lines.h"

#include <QJsonObject>
#include <QString>
#include <atomic>
#include <chrono>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

// The window, for a script that controls it: then its connection is used, and it shows what goes
// on. All of this is called from the script's thread. What goes wrong is thrown.
class ScriptWindow {
public:
    virtual ~ScriptWindow() = default;
    struct Opened {
        QString elf;
        bool server; // rather than a probe
    };
    virtual probe::LiveSampler &sampler() = 0;
    // Gives the script control. Opens the ELF if there is one, and begins to connect if need be.
    virtual Opened open(const QString &elf) = 0;
    virtual void release() = 0;
    virtual void program(const std::optional<Chip> &chip, bool stopAtMain) = 0;
    virtual std::optional<probe::ProgramResult> programmed(bool cancel) = 0; // nothing: not yet
    // Samples these as well as what is plotted, until it gets an empty list.
    virtual void sample(const std::vector<probe::Variable> &variables) = 0;
    virtual std::vector<probe::LiveSampler::Batch> samples() = 0;
    // SystemView's events are collected for events() while this is on. Returns what the window knew so far.
    virtual EventLog takeEvents(bool on) = 0;
    virtual std::vector<probe::TargetEvent> events() = 0;
    // Has the chip send each write to these as well, until it gets an empty list, and collects them for written().
    virtual void traceWrites(const std::vector<probe::Variable> &variables) = 0;
    virtual std::vector<probe::LiveSampler::SwoData::Write> written() = 0;
    virtual void takeText(bool on) = 0; // RTT output is read by the script, and not by the window
    virtual void showText(int channel, const probe::Bytes &text) = 0;
    virtual void plot(const QString &name, bool on) = 0;
};

class ScriptHost {
public:
    // Set `gone` from another thread when nobody waits for an answer any more.
    explicit ScriptHost(const std::atomic<bool> &gone, ScriptWindow *window = nullptr)
        : m_gone(gone), m_window(window), m_sampler(window ? window->sampler() : m_own) { }

    // One request, and its answer: with "result", or with "error" and "kind". Never throws.
    QJsonObject handle(const QJsonObject &request);
    // To be called about 50 times a second in between: takes in samples and text.
    void idle();
    // Leaves the target running, without breakpoints of ours.
    void close();

private:
    using Clock = std::chrono::steady_clock;
    struct Recording {
        enum class Kind { Values, Profile, Load } kind = Kind::Values;
        std::vector<probe::Variable> inputs;  // what is sampled
        std::vector<Expression> expressions;
        std::vector<size_t> columns;          // for each name, in the rows of inputs and then expressions
        std::vector<std::vector<double>> data; // time, and one for each name
        double last = std::numeric_limits<double>::infinity(); // time of the row before
        uint64_t lost = 0, dropped = 0;       // the second as it was at the start
        unsigned restarts = 0;
    };

    struct Trace {
        EventLog log;
        double from = 0;
        unsigned restarts = 0; // as it was at the start
    };

    struct Writes {
        std::vector<probe::Variable> variables;
        std::vector<std::vector<double>> times, values; // for each
        uint64_t partial = 0; // writes to only a part of one
        uint64_t left = 0;    // there was no room for
        uint64_t missing = 0; // as it was at the start
        unsigned restarts = 0; // the same
    };

    QJsonValue carryOut(const QString &what, const QJsonObject &r);
    QJsonValue connect(const QJsonObject &r);
    QJsonValue program(const QJsonObject &r);
    QJsonValue waitUntil(const QJsonObject &r);
    QJsonValue saveSnapshot(const QString &path);
    void loadElf();
    void sample(const std::vector<probe::Variable> &variables);
    void begun(const probe::LiveSampler::Status &status);
    QJsonValue takeText(const QJsonObject &r);
    void startRecording(const QJsonObject &r);
    QJsonValue stopRecording();
    void startTrace();
    void takeEvents(); // for the trace
    void endTrace();
    QJsonValue stopTrace();
    void startWrites(const QJsonObject &r);
    void takeWrites();
    void endWrites();
    QJsonValue stopWrites();
    QJsonObject profileOf(const Recording &rec) const;
    QJsonObject loadOf(const Recording &rec);
    std::unique_ptr<probe::Rtos> readTasks(bool stacks); // `stacks`: takes the time to search those. Throws if there are none
    QJsonValue tasks();
    QJsonObject state();
    QJsonObject waitHalted(double seconds); // throws if it does not
    [[noreturn]] void complainHalted(const QString &meanwhile);
    void takeSamples();
    void takeRtt();
    void call(const std::function<void(probe::Memory &, probe::RunControl &)> &f);
    const probe::Program &elf() const; // throws if there is none
    probe::Node node(const QString &name);
    uint32_t place(const QString &text);
    QJsonValue value(const probe::Node &node, const probe::Bytes &bytes, uint32_t start) const;
    void edits(const probe::Node &node, const QJsonValue &value, std::vector<probe::Edit> &all) const;
    void wait(int milliseconds); // and see to samples and text. Throws if nobody is there any more

    const std::atomic<bool> &m_gone;
    ScriptWindow *const m_window; // null: there is none, and the connection is our own
    probe::LiveSampler m_own;
    probe::LiveSampler &m_sampler;
    std::set<uint32_t> m_breakpoints;                                              // set by the script
    std::set<std::tuple<uint32_t, uint32_t, probe::RunControl::Access>> m_watchpoints; // as well
    QString m_path;
    QByteArray m_hash; // of that file, as it was when it was read
    std::optional<probe::Program> m_program;
    std::unique_ptr<probe::SourceLines> m_lines;
    std::optional<Recording> m_recording;
    std::optional<Trace> m_trace; // can go on at the same time
    std::optional<Writes> m_writes; // as well
    bool m_open = false, m_server = false, m_faults = false;

    bool m_text = false; // it is being collected
    int m_channel = 0;
    std::optional<probe::RttChannels> m_channels;
    probe::RttFilter m_filter;
    std::string m_collected;
    Clock::time_point m_lastText;
};
