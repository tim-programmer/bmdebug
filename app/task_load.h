// How much of the time each task had the core, from samples of which one is running.
#pragma once
#include "app/history.h"
#include "probe/rtos.h"

#include <cstdint>
#include <map>
#include <vector>

// Each sample stands for the time until the next one, unless that is a gap in the recording,
// such as when the core was halted. Returns the longest time that is still not a gap, given
// samples [begin, end).
double longestStep(const History &history, uint64_t begin, uint64_t end);

// Where a task's `id` is expected, small numbers stand for the interrupts, as in the vector
// table. No control block is there. The first is never active, and means all of them.
constexpr uint32_t kInterrupts = 1;
constexpr bool isInterrupt(uint32_t id) { return id >= kInterrupts && id < 0x200; }
double interruptLoad(const std::map<uint32_t, double> &load); // of all of them, 0 to 1

// Of rows of time plus one value per variable: where an interrupt is active by `icsr`, the
// value of `current` becomes its number. Without both in `variables`, nothing changes.
void markInterrupts(const std::vector<probe::Variable> &variables, std::vector<double> &rows, const probe::Variable &current, const probe::Variable &icsr);

// Shares of the time from `from` to `to`, by the values of the history's variables, one for each core.
// They add up to 1 for all of the cores together, or there are none.
std::map<uint32_t, double> taskLoad(const History &history, double from, double to);

// The same from the kernel's own run-time counters, over the last second or so. They only move
// when another task gets the core, but miss none, however short.
class CountedLoad {
public:
    // Returns true if there is a new result. `now` is in seconds, by any clock.
    bool update(const probe::Rtos &rtos, double now);
    void clear() { *this = {}; }
    const std::map<uint32_t, double> &load() const { return m_load; }

private:
    struct Count {
        std::optional<uint32_t> number;
        uint32_t time;
    };
    std::map<uint32_t, Count> m_counts;
    std::map<uint32_t, double> m_load;
    double m_since = 0;
    uint32_t m_ticks = 0;
};
