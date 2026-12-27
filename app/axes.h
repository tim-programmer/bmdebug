// Helpers shared by the plots.
#pragma once
#include <QColor>
#include <QString>
#include <algorithm>
#include <cmath>

namespace axes {

inline QColor mix(const QColor &a, const QColor &b, double t)
{
    return QColor::fromRgbF(float(a.redF() + (b.redF() - a.redF()) * t),
                            float(a.greenF() + (b.greenF() - a.greenF()) * t),
                            float(a.blueF() + (b.blueF() - a.blueF()) * t));
}

// Round step (1, 2 or 5 times a power of ten) that gives at most `count` intervals.
inline double tickStep(double range, double count)
{
    const double raw = range / std::max(count, 1.0);
    const double power = std::pow(10, std::floor(std::log10(raw)));
    for (double m : {1.0, 2.0, 5.0})
        if (m * power >= raw * 0.999)
            return m * power;
    return 10 * power;
}

inline QString tickLabel(double v, double step)
{
    if (std::abs(v) < step / 1000)
        v = 0;
    if (std::abs(v) >= 1e12 || (v != 0 && step < 1e-6))
        return QString::number(v, 'g', 6);
    return QString::number(v, 'f', std::max(0, int(-std::floor(std::log10(step) + 1e-9))));
}

} // namespace axes
