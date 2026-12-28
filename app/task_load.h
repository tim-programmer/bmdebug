// How much of the time each task had the core, from samples of which one is running.
#pragma once
#include "app/history.h"

#include <cstdint>
#include <map>

// Each sample stands for the time until the next one, unless that is a gap in the recording,
// such as when the core was halted. Returns the longest time that is still not a gap, given
// samples [begin, end).
double longestStep(const History &history, uint64_t begin, uint64_t end);

// Shares of the time from `from` to `to`, by the value of the history's only variable. They
// add up to 1, or there are none.
std::map<uint32_t, double> taskLoad(const History &history, double from, double to);
