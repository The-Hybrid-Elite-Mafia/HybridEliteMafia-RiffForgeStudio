#include "dsp/Onset.hpp"

#include <algorithm>
#include <cmath>

namespace hem::dsp {

void Onset::init(double sampleRate, std::size_t fftSize, std::size_t hopSize) {
    sampleRate_ = (sampleRate > 0.0) ? sampleRate : 48000.0;
    fftSize_    = fftSize;
    hop_        = (hopSize > 0) ? hopSize : fftSize / 4;
    fft_.init(fftSize_);
    window_.init(WindowType::Hann, fftSize_);
    frame_.assign(fftSize_, 0.0f);
    spec_.assign(fftSize_, {0.0f, 0.0f});
    prevMag_.assign(fftSize_ / 2 + 1, 0.0f);
    flux_.clear();
}

std::vector<std::int64_t> Onset::detect(const float* input, std::size_t numSamples,
                                        float sensitivity) {
    flux_.clear();
    std::fill(prevMag_.begin(), prevMag_.end(), 0.0f);

    if (numSamples < fftSize_) return {};

    const std::size_t nBins = fftSize_ / 2 + 1;

    for (std::size_t pos = 0; pos + fftSize_ <= numSamples; pos += hop_) {
        for (std::size_t i = 0; i < fftSize_; ++i) frame_[i] = input[pos + i];
        window_.applyIn(frame_.data(), fftSize_);

        for (std::size_t i = 0; i < fftSize_; ++i)
            spec_[i] = { frame_[i], 0.0f };
        fft_.forward(spec_.data());

        float sumPositive = 0.0f;
        for (std::size_t k = 0; k < nBins; ++k) {
            const float mag = std::hypot(spec_[k].real(), spec_[k].imag());
            const float d   = mag - prevMag_[k];
            if (d > 0.0f) sumPositive += d;
            prevMag_[k] = mag;
        }
        flux_.push_back(sumPositive);
    }

    if (flux_.empty()) return {};

    // Simple adaptive threshold: running mean over a short window.
    const std::size_t winFrames = 8;
    std::vector<float> smoothed(flux_.size(), 0.0f);
    for (std::size_t i = 0; i < flux_.size(); ++i) {
        const std::size_t lo = (i >= winFrames) ? i - winFrames : 0;
        const std::size_t hi = std::min(flux_.size() - 1, i + winFrames);
        float sum = 0.0f;
        for (std::size_t j = lo; j <= hi; ++j) sum += flux_[j];
        smoothed[i] = sum / static_cast<float>(hi - lo + 1);
    }

    // Absolute floor: a bump in the flux must also be a real share of the
    // loudest attack in the clip, so the slow wobble of a ringing note's
    // decay is not taken for a new note. Higher sensitivity = lower floor.
    const float peakFlux = *std::max_element(flux_.begin(), flux_.end());
    const float floorLevel = peakFlux * 0.06f * std::max(0.5f, sensitivity);

    std::vector<std::int64_t> onsets;
    const std::size_t refractoryFrames = std::max<std::size_t>(1,
        static_cast<std::size_t>(0.05 * sampleRate_ / static_cast<double>(hop_)));
    std::size_t lastOnset = 0;
    for (std::size_t i = 0; i + 1 < flux_.size(); ++i) {
        const float threshold = std::max(smoothed[i] * sensitivity, floorLevel) + 1e-6f;
        const bool  peak = (i == 0 || flux_[i] >= flux_[i - 1]) && flux_[i] >= flux_[i + 1];
        if (flux_[i] > threshold && peak) {
            if (onsets.empty() || i - lastOnset >= refractoryFrames) {
                // The flux jumps as the attack crosses into the middle of
                // the analysis window: report the window centre.
                onsets.push_back(static_cast<std::int64_t>(i * hop_ + fftSize_ / 2));
                lastOnset = i;
            }
        }
    }
    return onsets;
}

} // namespace hem::dsp
