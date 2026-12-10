#include "dsp/TdPsola.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace hem::dsp {

void TdPsola::init(double sampleRate) {
    sampleRate_ = (sampleRate > 0.0) ? sampleRate : 48000.0;
    yin_.init(sampleRate_, kFrame, 0.15f);
    yin_.setRange(50.0f, 1500.0f);
}

std::vector<float> TdPsola::trackPitch(const float* input, std::size_t n) {
    std::vector<float> hz;
    if (!input || n < kFrame) return hz;
    for (std::size_t pos = 0; pos + kFrame <= n; pos += kHop) {
        // Too quiet to be a note: unvoiced.
        double e = 0.0;
        for (std::size_t i = 0; i < kFrame; i += 4) { const double v = static_cast<double>(input[pos + i]); e += v * v; }
        if (e / (kFrame / 4.0) < 1.0e-7) { hz.push_back(-1.0f); continue; }
        const float f = yin_.estimate(input + pos, kFrame);
        hz.push_back((f > 0.0f && yin_.lastConfidence() > 0.5f) ? f : -1.0f);
    }
    return hz;
}

std::vector<float> TdPsola::shift(const float* input, std::size_t n,
                                  float shiftSemitones, bool formantRetain) {
    return shiftTracked(input, n, [shiftSemitones](float) { return shiftSemitones; }, formantRetain);
}

std::vector<float> TdPsola::shiftTracked(const float* input, std::size_t n,
                                         const std::function<float(float)>& semitonesFor,
                                         bool formantRetain) {
    return shiftTrackedAmount(input, n, semitonesFor, formantRetain ? 1.0f : 0.0f);
}

std::vector<float> TdPsola::shiftTrackedAmount(const float* input, std::size_t n,
                                               const std::function<float(float)>& semitonesFor,
                                               float formantRetain01) {
    const double keep = std::clamp(static_cast<double>(formantRetain01), 0.0, 1.0);
    if (!input || n == 0) return {};
    const std::vector<float> track = trackPitch(input, n);
    if (track.empty()) return std::vector<float>(input, input + n);
    auto pitchAt = [&](std::size_t pos) {
        const long k = (static_cast<long>(pos) - static_cast<long>(kFrame / 2)) / static_cast<long>(kHop);
        return track[static_cast<std::size_t>(std::clamp<long>(k, 0, static_cast<long>(track.size()) - 1))];
    };

    // 1. Analysis marks: one per period on the waveform's peaks while a note
    //    sounds; every 5 ms where nothing is pitched.
    struct Mark { std::size_t pos; std::size_t period; bool voiced; };
    std::vector<Mark> marks;
    const auto unvoicedStep = static_cast<std::size_t>(0.005 * sampleRate_);
    std::size_t m = 0;
    {
        const float hz0 = pitchAt(0);
        if (hz0 > 0.0f) {      // start the first voiced mark on a peak
            const auto p0 = static_cast<std::size_t>(sampleRate_ / static_cast<double>(hz0));
            std::size_t best = 0;
            for (std::size_t i = 0; i < std::min(p0, n); ++i) if (input[i] > input[best]) best = i;
            m = best;
        }
    }
    while (m < n) {
        const float hz = pitchAt(m);
        const bool voiced = hz > 0.0f;
        const std::size_t P = voiced ? std::max<std::size_t>(8, static_cast<std::size_t>(std::lround(sampleRate_ / static_cast<double>(hz))))
                                     : unvoicedStep;
        marks.push_back({m, P, voiced});
        std::size_t next = m + P;
        if (voiced && next < n) {
            const std::size_t search = std::max<std::size_t>(2, P / 4);
            const std::size_t lo = next - std::min(next, search);
            const std::size_t hi = std::min(n - 1, next + search);
            std::size_t best = next;
            for (std::size_t i = lo; i <= hi; ++i) if (input[i] > input[best]) best = i;
            next = std::max(best, m + P / 2 + 1);
        }
        m = next;
    }
    if (marks.empty()) return std::vector<float>(input, input + n);

    // 2. Synthesis: walk the output in steps of the new period, copying the
    //    grain of the nearest analysis mark.
    std::vector<float> out(n, 0.0f), norm(n, 0.0f);
    std::size_t j = 0;
    double t = static_cast<double>(marks.front().pos);
    while (t < static_cast<double>(n)) {
        while (j + 1 < marks.size() &&
               std::fabs(static_cast<double>(marks[j + 1].pos) - t) <= std::fabs(static_cast<double>(marks[j].pos) - t))
            ++j;
        const Mark& M = marks[j];
        const double ratio = M.voiced
            ? std::pow(2.0, static_cast<double>(semitonesFor(static_cast<float>(sampleRate_ / static_cast<double>(M.period)))) / 12.0)
            : 1.0;
        // Grain squeeze: none when the body is kept, the full pitch ratio
        // when it moves with the pitch, part way in between.
        const double scale = M.voiced ? std::pow(ratio, 1.0 - keep) : 1.0;
        const auto half = std::max<std::size_t>(2, static_cast<std::size_t>(std::lround(static_cast<double>(M.period) / scale)));
        const auto centre = static_cast<long>(std::lround(t));
        // Step to the next output grain, and the overlap-add gain that keeps
        // the level steady: Hann grains of length 2*half spaced `step` apart
        // add up to half/step on average. (Dividing by the summed window
        // sample by sample instead would undo the pitch change whenever the
        // grains stop overlapping -- an octave down came out unshifted.)
        const double step = M.voiced ? std::max(2.0, static_cast<double>(M.period) / ratio) : static_cast<double>(M.period);
        const float  gain = static_cast<float>(std::min(1.0, step / static_cast<double>(half)));
        for (std::size_t i = 0; i < 2 * half; ++i) {
            const long d = centre - static_cast<long>(half) + static_cast<long>(i);
            if (d < 0 || d >= static_cast<long>(n)) continue;
            const double sp = static_cast<double>(M.pos) + (static_cast<double>(i) - static_cast<double>(half)) * scale;
            if (sp < 0.0 || sp >= static_cast<double>(n - 1)) continue;
            const auto i0 = static_cast<std::size_t>(sp);
            const float fr = static_cast<float>(sp - static_cast<double>(i0));
            const float x = input[i0] + fr * (input[i0 + 1] - input[i0]);
            const float w = static_cast<float>(0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) /
                                                                    static_cast<double>(2 * half)));
            out[static_cast<std::size_t>(d)]  += x * w * gain;
            norm[static_cast<std::size_t>(d)] += w;
        }
        t += step;
    }
    // Only where no grain reached at all (before the first mark) does the
    // input pass through.
    for (std::size_t i = 0; i < n; ++i)
        if (norm[i] <= 1.0e-3f) out[i] = input[i];
    return out;
}

} // namespace hem::dsp
