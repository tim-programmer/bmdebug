#include "probe/log.h"

#include <algorithm>
#include <deque>
#include <mutex>
#include <utility>

namespace probe {
namespace {

using Clock = std::chrono::steady_clock;
struct Said {
    std::string text;
    Clock::time_point when;
    unsigned again = 0; // since then
};

std::mutex mutex;
std::vector<LogEntry> entries;
std::deque<Said> said; // the latest few

} // namespace

void log(const std::string &text, bool problem)
{
    const std::lock_guard lock(mutex);
    const auto now = Clock::now();
    unsigned again = 0;
    if (const auto it = std::find_if(said.begin(), said.end(), [&](const Said &s) { return s.text == text; }); it != said.end()) {
        if (problem && now - it->when < std::chrono::seconds(5)) {
            it->again++;
            return;
        }
        again = it->again;
        said.erase(it);
    }
    if (!problem)
        said.clear(); // something new has begun
    said.push_back({text, now});
    if (said.size() > 16)
        said.pop_front();
    if (entries.size() >= 2000)
        entries.erase(entries.begin(), entries.begin() + 500);
    entries.push_back({std::chrono::system_clock::now(), problem, again ? text + " (and " + std::to_string(again) + " times before this)" : text});
}

std::vector<LogEntry> takeLog()
{
    const std::lock_guard lock(mutex);
    return std::exchange(entries, {});
}

} // namespace probe
