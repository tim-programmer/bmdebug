// Numbers about a part of a plotted variable, and a trigger as an oscilloscope has.
#pragma once
#include "app/history.h"

#include <optional>

struct Statistics {
    uint64_t samples = 0; // those with a value. If there are none, the rest means nothing
    double least = 0, most = 0, mean = 0, rms = 0;
};
Statistics statistics(const History &history, size_t column, double from, double to); // both ends belong to it

// The value that a variable had at `t`: that of the last sample until then. NaN if there is none.
double valueAt(const History &history, size_t column, double t);

// Waits for a variable to cross a level.
class Trigger {
public:
    enum class Edge { Rising, Falling, Either };
    struct Setup {
        probe::Variable variable;
        Edge edge = Edge::Rising;
        double level = 0;
        bool repeat = false; // rather than only once
    };

    explicit Trigger(Setup setup) : m_setup(std::move(setup)) { }
    const Setup &setup() const { return m_setup; }

    void arm();   // from the next sample on
    void hold() { m_armed = false; m_at.reset(); }
    bool armed() const { return m_armed; }
    // Looks at what is new. Returns the time of a crossing as soon as there are `after` seconds
    // of samples after it.
    std::optional<double> look(const History &history, size_t column, double after);

private:
    Setup m_setup;
    bool m_armed = true, m_fresh = true;
    uint64_t m_next = 0;
    std::optional<double> m_before; // the value of the last sample
    std::optional<double> m_at;     // a crossing, while there is not enough after it
};
