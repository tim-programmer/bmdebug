// Carries out what scripts ask for: see docs/scripting.md. Needs no window.
#pragma once
#include "app/expression.h"
#include "probe/live_sampler.h"
#include "probe/rtt.h"
#include "probe/source_lines.h"

#include <QJsonObject>
#include <QString>
#include <atomic>
#include <chrono>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

class ScriptHost {
public:
    // Set `gone` from another thread when nobody waits for an answer any more.
    explicit ScriptHost(const std::atomic<bool> &gone) : m_gone(gone) { }

    // One request, and its answer: with "result", or with "error" and "kind". Never throws.
    QJsonObject handle(const QJsonObject &request);
    // To be called about 50 times a second in between: takes in samples and text.
    void idle();
    // Leaves the target running, without breakpoints of ours.
    void close();

private:
    using Clock = std::chrono::steady_clock;
    struct Recording {
        std::vector<probe::Variable> inputs;  // what is sampled
        std::vector<Expression> expressions;
        std::vector<size_t> columns;          // for each name, in the rows of inputs and then expressions
        std::vector<std::vector<double>> data; // time, and one for each name
        double last = std::numeric_limits<double>::infinity(); // time of the row before
        uint64_t lost = 0, dropped = 0;       // the second as it was at the start
        unsigned restarts = 0;
    };

    QJsonValue carryOut(const QString &what, const QJsonObject &r);
    QJsonValue connect(const QJsonObject &r);
    QJsonValue program(const QJsonObject &r);
    QJsonValue waitUntil(const QJsonObject &r);
    QJsonValue saveSnapshot(const QString &path);
    void loadElf();
    QJsonValue takeText(const QJsonObject &r);
    void startRecording(const QJsonObject &r);
    QJsonValue stopRecording();
    QJsonObject state();
    QJsonObject waitHalted(double seconds); // throws if it does not
    [[noreturn]] void complainHalted(const QString &meanwhile);
    void takeSamples();
    void takeRtt();
    void call(const std::function<void(probe::Memory &, probe::RunControl &)> &f);
    const probe::Program &elf() const; // throws if there is none
    probe::Node node(const QString &name) const;
    uint32_t place(const QString &text);
    QJsonValue value(const probe::Node &node, const probe::Bytes &bytes, uint32_t start) const;
    void edits(const probe::Node &node, const QJsonValue &value, std::vector<probe::Edit> &all) const;
    void wait(int milliseconds); // and see to samples and text. Throws if nobody is there any more

    const std::atomic<bool> &m_gone;
    probe::LiveSampler m_sampler;
    QString m_path;
    QByteArray m_hash; // of that file, as it was when it was read
    std::optional<probe::Program> m_program;
    std::unique_ptr<probe::SourceLines> m_lines;
    std::optional<Recording> m_recording;
    bool m_open = false, m_server = false, m_faults = false;

    bool m_text = false; // it is being collected
    int m_channel = 0;
    std::optional<probe::RttChannels> m_channels;
    probe::RttFilter m_filter;
    std::string m_collected;
    Clock::time_point m_lastText;
};
