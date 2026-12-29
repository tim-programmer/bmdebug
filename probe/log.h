// What went on, for whoever wants to find out why something does not work.
#pragma once
#include <chrono>
#include <string>
#include <vector>

namespace probe {

struct LogEntry {
    std::chrono::system_clock::time_point time;
    bool problem = false;
    std::string text;
};

// From any thread. What is said again within some seconds is only counted. Keeps the latest 2000
// until they are taken.
void log(const std::string &text, bool problem = false);
inline void logProblem(const std::string &text) { log(text, true); }
std::vector<LogEntry> takeLog();

} // namespace probe
