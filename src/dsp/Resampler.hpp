#pragma once

#include <vector>

namespace hem::dsp {

// High-quality sample-rate conversion for imported audio (offline, not the
// audio thread: it allocates). Windowed-sinc (Kaiser, beta 9) with 32 zero
// crossings each side, cutoff at 0.95 of the lower Nyquist, so a 44.1 kHz
// or 96 kHz file plays at the right speed and pitch in a 48 kHz project.
// The output has round(n * toRate / fromRate) samples (same duration).
std::vector<float> resample(const std::vector<float>& in, double fromRate, double toRate);

// Every channel of a file, converted in parallel (one thread per channel).
// Returns the input untouched when the rates already match.
std::vector<std::vector<float>> resampleChannels(std::vector<std::vector<float>> channels,
                                                 int fromRate, int toRate);

} // namespace hem::dsp
