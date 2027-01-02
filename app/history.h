// Fixed-size sample history: one shared time column and one value column per variable.
#pragma once
#include "probe/variables.h"

#include <cstdint>
#include <span>
#include <vector>

class History {
public:
    // `capacity` must be a power of two. 1M samples is about a minute at 18k samples/s, or 11 s at 95k.
    explicit History(size_t capacity = size_t(1) << 20);

    void clear(); // forgets samples, keeps the columns
    // Keeps the columns of variables that stay. New ones start out empty (NaN).
    void setVariables(const std::vector<probe::Variable> &variables);
    const std::vector<probe::Variable> &variables() const { return m_variables; }

    // Rows of time plus one value per entry of `source`. Values of variables without a
    // column are ignored; columns missing from `source` get NaN.
    void append(const std::vector<probe::Variable> &source, std::span<const double> rows);

    // Each value holds until the next one, as all changes are in here. Without, what is between two samples is not known.
    void setSteps(bool on) { m_steps = on; }
    bool steps() const { return m_steps; }

    // Frames that the firmware took at an even rate. Where time is missing, some of them were lost.
    void setFrames(bool on) { m_frames = on; }
    bool frames() const { return m_frames; }

    // Samples are numbered from the start of the recording; [begin, end) are still held.
    uint64_t begin() const { return m_end > m_time.size() ? m_end - m_time.size() : 0; }
    uint64_t end() const { return m_end; }
    bool empty() const { return m_end == 0; }
    double time(uint64_t i) const { return m_time[i & m_mask]; }
    double value(size_t variable, uint64_t i) const { return m_values[variable][i & m_mask]; }
    // First sample at or after `t`, or end().
    uint64_t find(double t) const;

private:
    size_t m_mask;
    uint64_t m_end = 0;
    bool m_steps = false, m_frames = false;
    std::vector<double> m_time;
    std::vector<probe::Variable> m_variables;
    std::vector<std::vector<double>> m_values;
};

// Keeps about so many rows per second, evenly spaced, and with their exact times.
class Thinner {
public:
    explicit Thinner(double perSecond = 0) : m_rate(perSecond) { }
    double rate() const { return m_rate; } // 0: all of them
    // Removes rows of `width` values, the first of which is the time. A gap stays one.
    void thin(std::vector<double> &rows, size_t width);

private:
    double m_rate;
    double m_last = -1; // which step of time the last one was in
    bool m_gap = false;
};

// How many samples per second to keep, or 0 for all. If all are wanted, but the time shown takes more than there is room for, it is as many
// as fit, or the 17,000 that the quickest probes once gave.
double samplesToKeep(double wanted, double measured, double shown, size_t room = size_t(1) << 20);

// One plotted line. Polled variables and stream channels live in separate histories,
// because they are sampled at different times.
struct Lane {
    const History *history;
    size_t column;
    const probe::Variable &variable() const { return history->variables()[column]; }
};

inline std::vector<Lane> lanesOf(const std::vector<const History *> &histories)
{
    std::vector<Lane> lanes;
    for (const auto *h : histories)
        for (size_t c = 0; c < h->variables().size(); c++)
            lanes.push_back({h, c});
    return lanes;
}
