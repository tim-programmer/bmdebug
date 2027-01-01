// The plot and events of the last seconds, in the form in which snapshots hold them.
#pragma once
#include "app/event_log.h"
#include "app/history.h"

#include <QByteArray>
#include <QHash>
#include <optional>

struct Recording {
    static constexpr double kSeconds = 10; // before the last sample or event

    struct Table {
        std::vector<probe::Variable> variables;
        std::vector<double> rows; // time plus one value per variable, as History::append() takes them
        Table() = default;
        Table(const History &history, double from);
        void fill(History &history) const; // replaces the samples, and keeps the columns
    };
    Table samples, stream, tasks; // tasks: see PlotWidget::setTaskHistory()
    std::vector<int> slots_;      // colours of `samples`
    std::vector<double> resets;
    EventLog events;
    std::vector<Table> writes;     // each write to some variables, in a table each
    std::vector<int> writeSlots;   // their colours
    Table code; // the program counter, for the profile
    QHash<uint32_t, uint64_t> counts; // of that, also from before

    bool empty() const { return counts.isEmpty() && samples.rows.empty() && writes.empty() && stream.rows.empty() && tasks.rows.empty() && events.runs().empty(); }
    QByteArray pack() const;
    // Nothing if it is damaged, or from a newer version. It may come from someone else.
    static std::optional<Recording> unpack(const QByteArray &data);
};
