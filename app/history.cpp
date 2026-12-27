#include "app/history.h"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>

static constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

History::History(size_t capacity) : m_mask(capacity - 1), m_time(capacity)
{
    if (!std::has_single_bit(capacity))
        throw std::invalid_argument("history capacity must be a power of two");
}

void History::clear()
{
    m_end = 0; // old values are unreachable now, and overwritten before they come back in range
}

void History::setVariables(const std::vector<probe::Variable> &variables)
{
    std::vector<std::vector<double>> values;
    for (const auto &v : variables) {
        const auto old = std::find(m_variables.begin(), m_variables.end(), v);
        if (old != m_variables.end())
            values.push_back(std::move(m_values[size_t(old - m_variables.begin())]));
        else
            values.emplace_back(m_time.size(), kNaN);
    }
    m_values = std::move(values);
    m_variables = variables;
}

void History::append(const std::vector<probe::Variable> &source, std::span<const double> rows)
{
    const size_t width = source.size() + 1, count = rows.size() / width;
    for (size_t r = 0; r < count; r++)
        m_time[(m_end + r) & m_mask] = rows[r * width];
    for (size_t c = 0; c < m_variables.size(); c++) {
        const auto it = std::find(source.begin(), source.end(), m_variables[c]);
        const size_t column = size_t(it - source.begin()) + 1;
        for (size_t r = 0; r < count; r++)
            m_values[c][(m_end + r) & m_mask] = it == source.end() ? kNaN : rows[r * width + column];
    }
    m_end += count;
}

uint64_t History::find(double t) const
{
    uint64_t lo = begin(), hi = end();
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (time(mid) < t)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}
