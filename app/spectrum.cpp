#include "app/spectrum.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <numbers>

namespace {

constexpr size_t kMinPoints = 256;
constexpr double kPause = 5e-4; // between packets, with something else read there as well
using Complex = std::complex<double>;

// In-place radix-2 FFT. The size must be a power of two.
void fft(std::vector<Complex> &a)
{
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(a[i], a[j]);
    }
    std::vector<Complex> twiddle(n / 2);
    for (size_t i = 0; i < n / 2; i++)
        twiddle[i] = std::polar(1.0, -2 * std::numbers::pi * double(i) / double(n));
    for (size_t len = 2; len <= n; len <<= 1)
        for (size_t i = 0; i < n; i += len)
            for (size_t k = 0; k < len / 2; k++) {
                const Complex u = a[i + k], v = a[i + k + len / 2] * twiddle[k * (n / len)];
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
            }
}

} // namespace

std::optional<Spectrum> computeSpectrum(const History &h, size_t variable, uint64_t end, size_t points)
{
    end = std::min(end, h.end());
    if (end < h.begin() + kMinPoints)
        return std::nullopt;

    // Walk back to a gap, a missing value, or far enough. Packet boundaries stretch an
    // interval by less than half; a change of variables or a pause is many times longer.
    const double usual = (h.time(end - 1) - h.time(end - 33)) / 32;
    const double longest = std::max(h.frames() ? 5 * usual : std::max(5 * usual, kPause), h.frames() ? 0 : std::min(1e-3, usual * double(points) / 50));
    uint64_t first = end - 1;
    if (!std::isfinite(h.value(variable, first)))
        return std::nullopt;
    while (first > h.begin() && end - first < points && std::isfinite(h.value(variable, first - 1)) &&
           h.time(first) - h.time(first - 1) < longest)
        first--;
    const size_t n = std::bit_floor(size_t(end - first));
    if (n < kMinPoints)
        return std::nullopt;
    first = end - n;

    const double t0 = h.time(first), step = (h.time(end - 1) - t0) / double(n - 1);
    if (!(step > 0))
        return std::nullopt;

    // Cubic Hermite interpolation, with slopes from the neighbours on either side.
    const auto t = [&](size_t i) { return h.time(first + i); };
    const auto y = [&](size_t i) { return h.value(variable, first + i); };
    const auto slope = [&](size_t i) {
        if (i == 0)
            return (y(1) - y(0)) / (t(1) - t(0));
        if (i == n - 1)
            return (y(i) - y(i - 1)) / (t(i) - t(i - 1));
        const double a = t(i) - t(i - 1), b = t(i + 1) - t(i);
        return ((y(i) - y(i - 1)) / a * b + (y(i + 1) - y(i)) / b * a) / (a + b);
    };
    // Stream frames are evenly spaced already, apart from tiny corrections to the clock.
    bool even = true;
    for (size_t i = 1; i < n && even; i++)
        even = std::abs(t(i) - t(i - 1) - step) < 0.05 * step;

    std::vector<Complex> x(n);
    double mean = 0;
    for (size_t i = 0, k = 0; i < n; i++) {
        if (even) {
            x[i] = y(i);
            mean += y(i) / double(n);
            continue;
        }
        const double at = t0 + double(i) * step;
        while (k + 2 < n && t(k + 1) <= at)
            k++;
        const double dt = t(k + 1) - t(k), u = std::clamp((at - t(k)) / dt, 0.0, 1.0), v = 1 - u;
        const double value = y(k) * (1 + 2 * u) * v * v + y(k + 1) * (3 - 2 * u) * u * u +
                             dt * u * v * (slope(k) * v - slope(k + 1) * u);
        x[i] = value;
        mean += value / double(n);
    }

    // Hann window. Its mean is 1/2, and a real signal splits over +f and -f.
    for (size_t i = 0; i < n; i++)
        x[i] = (x[i] - mean) * (0.5 - 0.5 * std::cos(2 * std::numbers::pi * double(i) / double(n)));
    fft(x);

    Spectrum s;
    s.sampleHz = 1 / step;
    s.binHz = s.sampleHz / double(n);
    s.seconds = double(n) * step;
    s.mean = mean;
    s.amplitude.resize(n / 2);
    for (size_t i = 0; i < n / 2; i++)
        s.amplitude[i] = std::abs(x[i]) * 4 / double(n);

    // The bins next to the peak tell where between bins it lies, and so how much the
    // window took off its height. Bins 0 and 1 only hold what is left of the mean.
    const auto peak = std::max_element(s.amplitude.begin() + 2, s.amplitude.end() - 1);
    const double left = peak[-1], right = peak[1];
    double offset = 0;
    if (*peak > 0) {
        const double r = std::max(left, right) / *peak;
        offset = std::clamp((2 * r - 1) / (r + 1), 0.0, 0.5);
    }
    const double angle = std::numbers::pi * offset;
    s.peakAmplitude = *peak * (offset > 1e-6 ? angle * (1 - offset * offset) / std::sin(angle) : 1);
    s.peakHz = (double(peak - s.amplitude.begin()) + (right > left ? offset : -offset)) * s.binHz;
    return s;
}
