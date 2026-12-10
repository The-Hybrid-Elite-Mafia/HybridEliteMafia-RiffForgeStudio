#pragma once

#include "dsp/Window.hpp"
#include "dsp/Yin.hpp"

#include <cstddef>
#include <functional>
#include <vector>

namespace hem::dsp {

// Time-Domain Pitch-Synchronous Overlap-Add (TD-PSOLA) that follows the
// pitch: the input is pitch-tracked (YIN every 512 samples), grains are cut
// one period either side of pitch marks that follow each note, and laid
// back down at the new period. Unvoiced parts (silence, noise, pick
// attacks) are passed through grain-for-grain. Offline (allocates).
class TdPsola {
public:
    TdPsola() = default;
    explicit TdPsola(double sampleRate) { init(sampleRate); }

    void init(double sampleRate);

    // Shift every note by `shiftSemitones`. formantRetain = true keeps each
    // grain's spectral envelope (the instrument's body stays put);
    // false squeezes/stretches the grains with the pitch.
    std::vector<float> shift(const float* input, std::size_t numSamples,
                             float shiftSemitones, bool formantRetain = true);

    // Shift each voiced stretch by the semitones `semitonesFor(hz)` gives
    // for its own detected pitch (pitch correction, key snapping).
    std::vector<float> shiftTracked(const float* input, std::size_t numSamples,
                                    const std::function<float(float hz)>& semitonesFor,
                                    bool formantRetain = true);
    // Same, with formant retention as an amount: 1 = the body stays put,
    // 0 = it moves with the pitch, in between = part way.
    std::vector<float> shiftTrackedAmount(const float* input, std::size_t numSamples,
                                          const std::function<float(float hz)>& semitonesFor,
                                          float formantRetain01);

    // Detected pitch (Hz, <= 0 = unvoiced) for every 512-sample hop; the
    // frame for hop k starts at k * 512.
    std::vector<float> trackPitch(const float* input, std::size_t numSamples);
    static constexpr std::size_t kHop = 512;
    static constexpr std::size_t kFrame = 2048;

private:
    double sampleRate_ = 48000.0;
    Yin    yin_{};
};

} // namespace hem::dsp
