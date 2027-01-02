// Amplitude spectrum of a stretch of recorded samples.
#pragma once
#include "app/history.h"

#include <optional>

struct Spectrum {
    std::vector<double> amplitude; // peak amplitude per bin, in the variable's units
    double binHz = 0;
    double sampleHz = 0;           // nothing above half of this is visible
    double seconds = 0;            // length analysed
    double mean = 0;               // removed before the transform
    double peakHz = 0, peakAmplitude = 0; // strongest component, interpolated between bins
};

// Uses the last `points` (a power of two) samples before `end`. If a gap in time or a
// missing value comes sooner, it uses the largest power of two that fits after it, and
// returns nothing below 256 samples.
//
// Reading something else in between, such as SWO, makes a short break between polled samples.
// That is no gap if it takes less than 0.5 ms, or 2% of the time asked for and 1 ms at most.
//
// Polled samples are not evenly spaced, so they are first interpolated onto an even grid.
// That is accurate for signals well below the sample rate and rolls off towards half of it.
std::optional<Spectrum> computeSpectrum(const History &history, size_t variable, uint64_t end, size_t points);
