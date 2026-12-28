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

std::map<uint32_t, double> taskLoad(const History &h, double from, double to)
{
    std::map<uint32_t, double> load;
    if (h.variables().empty())
        return load;
    const uint64_t begin = h.find(from), end = h.find(to);
    const double longest = longestStep(h, begin, end);
    double total = 0;
    for (uint64_t i = begin; i + 1 < end; i++) {
        const double step = h.time(i + 1) - h.time(i), id = h.value(0, i);
        if (step > longest || !std::isfinite(id))
            continue;
        load[uint32_t(id)] += step;
        total += step;
    }
    for (auto &[id, share] : load)
        share /= total;
    return load;
}
