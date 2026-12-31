#include "app/task_load.h"

#include <algorithm>
#include <cmath>
#include <vector>

double longestStep(const History &h, uint64_t begin, uint64_t end)
{
    // A few hundred steps from all over the range tell what is usual.
    std::vector<double> steps;
    const uint64_t stride = std::max<uint64_t>(1, (end - std::min(begin, end)) / 256);
    for (uint64_t i = begin; i + 1 < end; i += stride)
        steps.push_back(h.time(i + 1) - h.time(i));
    if (steps.empty())
        return 0;
    const auto middle = steps.begin() + ptrdiff_t(steps.size() / 2);
    std::nth_element(steps.begin(), middle, steps.end());
    return 10 * *middle;
}

// A kernel without an idle task waits in here, with no task to run.
constexpr uint32_t kPendSv = 14;

void markInterrupts(const std::vector<probe::Variable> &variables, std::vector<double> &rows, const probe::Variable &current, const probe::Variable &icsr)
{
    const auto task = std::find(variables.begin(), variables.end(), current), active = std::find(variables.begin(), variables.end(), icsr);
    if (task == variables.end() || active == variables.end())
        return;
    const size_t width = variables.size() + 1, to = size_t(task - variables.begin()) + 1, from = size_t(active - variables.begin()) + 1;
    for (size_t r = 0; r + width <= rows.size(); r += width)
        if (std::isfinite(rows[r + from]) && std::isfinite(rows[r + to]))
            if (const uint32_t number = uint32_t(rows[r + from]) & 0x1FF; number && !(number == kPendSv && rows[r + to] == 0)) // VECTACTIVE
                rows[r + to] = number;
}

double interruptLoad(const std::map<uint32_t, double> &load)
{
    double sum = 0;
    for (const auto &[id, share] : load)
        if (isInterrupt(id))
            sum += share;
    return sum;
}

std::map<uint32_t, double> taskLoad(const History &h, double from, double to)
{
    std::map<uint32_t, double> load;
    if (h.variables().empty())
        return load;
    const uint64_t begin = h.find(from), end = h.find(to);
    const double longest = longestStep(h, begin, end);
    double total = 0;
    for (size_t core = 0; core < h.variables().size(); core++)
        for (uint64_t i = begin; i + 1 < end; i++) {
            const double step = h.time(i + 1) - h.time(i), id = h.value(core, i);
            if (step > longest || !std::isfinite(id))
                continue;
            load[uint32_t(id)] += step;
            total += step;
        }
    for (auto &[id, share] : load)
        share /= total;
    return load;
}

bool CountedLoad::update(const probe::Rtos &rtos, double now)
{
    constexpr double kEvery = 0.9;
    const auto &tasks = rtos.tasks();
    if (std::none_of(tasks.begin(), tasks.end(), [](const auto &t) { return t.runTime.has_value(); })) {
        clear();
        return false;
    }
    if (!rtos.complete()) // a new task takes a moment to be found; the next result covers this time too
        return false;
    const bool restarted = rtos.ticks() < m_ticks;
    if (!m_counts.empty() && !restarted && (now - m_since < kEvery || rtos.ticks() == m_ticks))
        return false;
    std::map<uint32_t, double> load;
    double total = 0;
    const bool first = m_counts.empty() || restarted;
    std::map<uint32_t, Count> counts;
    for (const auto &t : tasks) {
        if (!t.runTime)
            continue;
        counts[t.id] = {t.number, *t.runTime};
        const auto old = m_counts.find(t.id);
        const bool same = old != m_counts.end() && old->second.number == t.number;
        const uint32_t ran = *t.runTime - (same ? old->second.time : 0); // the counters may wrap
        if (ran)
            load[t.id] = ran;
        total += ran;
    }
    m_counts = std::move(counts);
    m_since = now;
    m_ticks = rtos.ticks();
    if (first)
        return false;
    for (auto &[id, share] : load)
        share /= total;
    if (load.empty()) // nothing else has had the core
        for (const auto &t : tasks)
            if (t.state == probe::RtosTask::State::Running)
                load[t.id] = 1;
    m_load = std::move(load);
    return true;
}
