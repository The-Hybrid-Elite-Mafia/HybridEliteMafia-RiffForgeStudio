#include "dsp/TdPsola.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace hem::dsp {

void TdPsola::init(double sampleRate) {
    sampleRate_ = (sampleRate > 0.0) ? sampleRate : 48000.0;
    yin_.init(sampleRate_, 2048, 0.15f);
}

std::vector<std::size_t> TdPsola::findPitchMarks(const float* input, std::size_t n,
                                                 float& detectedHz) {
    const std::size_t frame = 2048;
    if (n < frame) { detectedHz = -1.0f; return {}; }

    // Estimate pitch at the signal's center for stability.
    const std::size_t center = (n - frame) / 2;
    const float hz = yin_.estimate(input + center, frame);
    detectedHz = hz;
    if (hz <= 0.0f) return {};

    const std::size_t period = static_cast<std::size_t>(
        std::round(sampleRate_ / static_cast<double>(hz)));
    if (period < 8) return {};

    // Place marks at the POSITIVE peak within +/- search samples of each
    // ideal period boundary. Using signed max (not |x|) keeps marks one full
    // period apart; |x| would double them and effectively halve the period.
    const std::size_t search = std::max<std::size_t>(4, period / 4);
    std::vector<std::size_t> marks;
    marks.reserve(n / period + 2);

    std::size_t pos = period;
    while (pos + search < n) {
        const std::size_t lo = (pos >= search) ? pos - search : 0;
        const std::size_t hi = std::min(n - 1, pos + search);
        std::size_t best    = pos;
        float       bestVal = input[pos];
        for (std::size_t i = lo; i <= hi; ++i) {
            if (input[i] > bestVal) { bestVal = input[i]; best = i; }
        }
        marks.push_back(best);
        pos = best + period;
    }
    return marks;
}

std::vector<float> TdPsola::shift(const float* input, std::size_t numSamples,
                                  float shiftSemitones, bool formantRetain) {
    if (numSamples == 0) return {};
    float detectedHz = -1.0f;
    const auto marks = findPitchMarks(input, numSamples, detectedHz);
    if (marks.size() < 2 || detectedHz <= 0.0f) {
        return std::vector<float>(input, input + numSamples); // unvoiced: pass through
    }

    const double ratio    = std::pow(2.0, static_cast<double>(shiftSemitones) / 12.0);
    const std::size_t srcPeriod = static_cast<std::size_t>(
        std::round(sampleRate_ / static_cast<double>(detectedHz)));
    const std::size_t newPeriod = std::max<std::size_t>(
        2, static_cast<std::size_t>(std::round(static_cast<double>(srcPeriod) / ratio)));
    // Formant lock ON: each output grain is one source period either side,
    // copied as is -- the spectral envelope (the "body" of the voice or
    // instrument) stays put while the pitch moves. OFF: each grain is
    // squeezed/stretched by the pitch ratio, so the formants move with the
    // pitch (the brighter, "chipmunk" sound of a plain speed-up).
    const double grainScale = formantRetain ? 1.0 : ratio;
    const std::size_t grainHalf = std::max<std::size_t>(
        2, static_cast<std::size_t>(std::round(static_cast<double>(srcPeriod) / grainScale)));

    // How far either side of a source mark a grain reads.
    const std::size_t readSpan = formantRetain
        ? grainHalf
        : static_cast<std::size_t>(std::ceil(static_cast<double>(grainHalf) * grainScale)) + 1;

    std::vector<float> output(numSamples, 0.0f);
    std::vector<float> norm(numSamples, 0.0f);

    // Build a Hann grain envelope of width 2*grainHalf.
    const std::size_t grainLen = 2 * grainHalf;
    Window grainWin;
    grainWin.init(WindowType::Hann, grainLen);

    std::size_t writePos = marks.front();
    std::size_t markIdx  = 0;

    while (writePos + grainHalf < numSamples) {
        // Pick the source mark nearest to the current write position.
        while (markIdx + 1 < marks.size() &&
               std::labs(static_cast<long>(marks[markIdx + 1]) - static_cast<long>(writePos)) <
               std::labs(static_cast<long>(marks[markIdx]) - static_cast<long>(writePos))) {
            ++markIdx;
        }
        const std::size_t srcCenter = marks[markIdx];
        if (srcCenter < readSpan || srcCenter + readSpan >= numSamples) break;

        for (std::size_t i = 0; i < grainLen; ++i) {
            // The grain center must land at writePos: so grain sample i goes
            // to writePos - grainHalf + i. Skip any i whose destination is
            // negative or past the output -- never collapse to dst=i, which
            // would stack every leading grain at index 0.
            if (i + writePos < grainHalf) continue;
            const std::size_t dstIdx = writePos - grainHalf + i;
            if (dstIdx >= output.size()) break;
            const float w = grainWin.value(i);
            float x;
            if (formantRetain) {
                x = input[srcCenter - grainHalf + i];
            } else {
                // Read the source period at `ratio` speed around its centre.
                const double rel = (static_cast<double>(i) - static_cast<double>(grainHalf)) * grainScale;
                const double sp  = static_cast<double>(srcCenter) + rel;
                const auto   i0  = static_cast<std::size_t>(std::floor(sp));
                const float  fr  = static_cast<float>(sp - std::floor(sp));
                x = input[i0] + fr * (input[i0 + 1] - input[i0]);
            }
            output[dstIdx] += x * w;
            norm[dstIdx]   += w;
        }
        writePos += newPeriod;
    }

    for (std::size_t i = 0; i < output.size(); ++i) {
        if (norm[i] > 1e-8f) output[i] /= norm[i];
    }
    return output;
}

} // namespace hem::dsp
