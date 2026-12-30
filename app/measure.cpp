#include "app/measure.h"

#include <algorithm>
#include <cmath>
#include <utility>

Statistics statistics(const History &h, size_t column, double from, double to)
{
    Statistics s;
    double sum = 0, squares = 0;
    for (uint64_t i = std::max(h.begin(), h.find(from)); i < h.end() && h.time(i) <= to; i++) {
        const double y = h.value(column, i);
        if (!std::isfinite(y))
            continue;
        s.least = s.samples ? std::min(s.least, y) : y;
        s.most = s.samples ? std::max(s.most, y) : y;
        s.samples++;
        sum += y;
        squares += y * y;
    }
    if (s.samples) {
        s.mean = sum / double(s.samples);
        s.rms = std::sqrt(squares / double(s.samples));
    }
    return s;
}

double valueAt(const History &h, size_t column, double t)
{
    uint64_t i = h.find(t);
    if (i < h.end() && h.time(i) == t)
        return h.value(column, i);
    return i > h.begin() ? h.value(column, i - 1) : NAN;
}

void Trigger::arm()
{
    m_armed = m_fresh = true;
    m_before.reset();
    m_at.reset();
}

std::optional<double> Trigger::look(const History &h, size_t column, double after)
{
    if (!m_armed)
        return {};
    if (std::exchange(m_fresh, false))
        m_next = h.end();
    if (m_next > h.end()) { // it was cleared
        m_next = 0;
        m_before.reset();
        m_at.reset();
    }
    for (m_next = std::max(m_next, h.begin()); !m_at && m_next < h.end(); m_next++) {
        const double y = h.value(column, m_next);
        if (!std::isfinite(y)) {
            m_before.reset();
            continue;
        }
        const bool up = m_before && *m_before < m_setup.level && y >= m_setup.level;
        const bool down = m_before && *m_before > m_setup.level && y <= m_setup.level;
        m_before = y;
        if ((up && m_setup.edge != Edge::Falling) || (down && m_setup.edge != Edge::Rising))
            m_at = h.time(m_next);
    }
    if (!m_at || h.empty() || h.time(h.end() - 1) < *m_at + after)
        return {};
    const double at = *m_at;
    if (!m_setup.repeat)
        m_armed = false;
    m_at.reset();
    m_before.reset();
    m_next = h.end(); // what came meanwhile is skipped
    return at;
}
