// The plot and events of the last seconds, in the form in which snapshots hold them.
#pragma once
#include "app/event_log.h"
#include "app/history.h"

#include <QByteArray>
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

    bool empty() const { return samples.rows.empty() && stream.rows.empty() && tasks.rows.empty() && events.runs().empty(); }
    QByteArray pack() const;
    // Nothing if it is damaged, or from a newer version. It may come from someone else.
    static std::optional<Recording> unpack(const QByteArray &data);
};
