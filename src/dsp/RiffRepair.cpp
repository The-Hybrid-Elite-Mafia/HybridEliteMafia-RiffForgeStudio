#include "dsp/RiffRepair.hpp"

#include <algorithm>
#include <cmath>

namespace hem::dsp {

namespace {
// Major and natural-minor scale degrees (semitone classes from the root).
constexpr int kMajor[7] = {0, 2, 4, 5, 7, 9, 11};
constexpr int kMinor[7] = {0, 2, 3, 5, 7, 8, 10};
} // namespace

int snapMidiToKey(int midi, int keyCode) noexcept {
    keyCode = ((keyCode % 24) + 24) % 24;
    const bool minor = keyCode >= 12;
    const int  root  = minor ? keyCode - 12 : keyCode;
    const int* scale = minor ? kMinor : kMajor;

    const int pc = ((midi - root) % 12 + 12) % 12;
    int best = 0, bestDist = 99;
    for (int i = 0; i < 7; ++i) {
        int d = std::abs(pc - scale[i]);
        d = std::min(d, 12 - d);
        if (d < bestDist) { bestDist = d; best = scale[i]; }
    }
    // Rebuild the absolute MIDI note in the nearest octave to the original.
    // (midi - pc) is already aligned to the root pitch class; add the chosen
    // scale degree only -- adding `root` again would double-count it.
    const int baseNote = midi - pc + best;
    int result = baseNote;
    for (int c : {baseNote - 12, baseNote, baseNote + 12})
        if (std::abs(c - midi) < std::abs(result - midi)) result = c;
    return result;
}

void RiffRepair::init(double sampleRate) {
    sr_ = (sampleRate > 0.0) ? sampleRate : 48000.0;
    onset_.init(sr_);
    wsola_.init(sr_);
    psola_.init(sr_);
    yin_.init(sr_, 2048);
    toMidi_.init(sr_);
}

std::vector<std::int64_t> RiffRepair::onsets(const float* in, std::size_t n,
                                             const RiffRepairParams& p) {
    if (!in || n == 0) return {};
    // Knob 0 -> few onsets (sensitivity 2.5), 1 -> many (sensitivity 1.05).
    // Knob 0 -> only clear, strong attacks (2.5); 1 -> soft ghost notes too (0.7).
    const float sens = 2.5f - 1.8f * std::clamp(p.transientSensitivity, 0.0f, 1.0f);
    std::vector<std::int64_t> raw = onset_.detect(in, n, sens);
    // A note that stops short also splashes the spectrum; that is the END
    // of a note, not a new one. Drop an "onset" after which the sound falls
    // away to a quarter of what it was (-12 dB) -- a real note, even a
    // quiet ghost note riding on a louder one's tail, never does.
    const auto rmsOf = [&](std::int64_t a, std::int64_t b) {
        a = std::clamp<std::int64_t>(a, 0, static_cast<std::int64_t>(n));
        b = std::clamp<std::int64_t>(b, 0, static_cast<std::int64_t>(n));
        double e = 0.0;
        for (std::int64_t i = a; i < b; ++i) e += static_cast<double>(in[i]) * static_cast<double>(in[i]);
        return b > a ? std::sqrt(e / static_cast<double>(b - a)) : 0.0;
    };
    const auto ms = [&](double m) { return static_cast<std::int64_t>(m * 0.001 * sr_); };
    std::vector<std::int64_t> out;
    out.reserve(raw.size());
    for (const auto o : raw) {
        const double before = rmsOf(o - ms(4.0), o);           // the moment just before
        const double after  = rmsOf(o + ms(2.0), o + ms(12.0));
        if (!(before > 1.0e-6 && after < 0.25 * before)) out.push_back(o);
    }
    return out;
}

std::vector<float> RiffRepair::stretchKeepAttacks(const float* in, std::size_t n, double stretch,
                                                  const RiffRepairParams& p) {
    const auto total = static_cast<std::int64_t>(std::llround(static_cast<double>(n) * stretch));
    std::vector<float> out(static_cast<std::size_t>(std::max<std::int64_t>(total, 1)), 0.0f);
    // Note boundaries: just before each attack (keep the pick noise).
    const auto preRoll = static_cast<std::int64_t>(0.005 * sr_);
    std::vector<std::int64_t> b{0};
    for (auto o : onsets(in, n, p)) {
        const std::int64_t s = o - preRoll;
        // A cut needs a whole note on each side (20 ms at least).
        if (s >= b.back() + 4 * preRoll && s < static_cast<std::int64_t>(n)) b.push_back(s);
    }
    b.push_back(static_cast<std::int64_t>(n));

    const std::size_t frame = wsola_.frameSize();
    const auto fadeIn  = static_cast<std::int64_t>(0.001 * sr_);
    const auto fadeOut = static_cast<std::int64_t>(0.004 * sr_);
    for (std::size_t i = 0; i + 1 < b.size(); ++i) {
        const std::int64_t d0 = std::llround(static_cast<double>(b[i]) * stretch);
        const std::int64_t d1 = (i + 2 < b.size()) ? std::llround(static_cast<double>(b[i + 1]) * stretch) : total;
        const std::int64_t want = d1 - d0;
        if (want <= 0) continue;
        // The note plus a frame of silence, so WSOLA runs to the note's end.
        std::vector<float> seg(in + b[i], in + b[i + 1]);
        seg.resize(seg.size() + frame, 0.0f);
        std::vector<float> y = wsola_.process(seg.data(), seg.size(), static_cast<float>(stretch));
        const std::int64_t len = std::min<std::int64_t>(want, static_cast<std::int64_t>(y.size()));
        // Overlap-add smears a sudden drop (a note cut short) into a few
        // copies a grain apart -- little ghost blips after the note. Make
        // the stretched note follow the original's loudness contour,
        // stretched in time: 5 ms RMS in vs out, gain capped at +2 dB.
        {
            const std::size_t sn = seg.size(), yn = y.size();
            std::vector<double> ci(sn + 1, 0.0), co(yn + 1, 0.0);
            for (std::size_t k = 0; k < sn; ++k) ci[k + 1] = ci[k] + static_cast<double>(seg[k]) * static_cast<double>(seg[k]);
            for (std::size_t k = 0; k < yn; ++k) co[k + 1] = co[k] + static_cast<double>(y[k]) * static_cast<double>(y[k]);
            const auto h = static_cast<std::int64_t>(0.0025 * sr_);
            auto rmsAt = [h](const std::vector<double>& c, std::int64_t at) {
                const std::int64_t n2 = static_cast<std::int64_t>(c.size()) - 1;
                const std::int64_t a = std::clamp<std::int64_t>(at - h, 0, n2), e = std::clamp<std::int64_t>(at + h, 0, n2);
                return e > a ? std::sqrt((c[static_cast<std::size_t>(e)] - c[static_cast<std::size_t>(a)]) / static_cast<double>(e - a)) : 0.0;
            };
            double gs = 1.0;
            const double smooth = 1.0 - std::exp(-1.0 / (0.001 * sr_));
            for (std::int64_t k = 0; k < len; ++k) {
                const double ein  = rmsAt(ci, std::llround(static_cast<double>(k) / stretch));
                const double eout = rmsAt(co, k);
                const double g = (eout > 1.0e-9) ? std::min(1.25, ein / eout) : 1.0;
                gs += (g - gs) * smooth;
                y[static_cast<std::size_t>(k)] *= static_cast<float>(gs);
            }
        }
        for (std::int64_t k = 0; k < len; ++k) {
            float g = 1.0f;
            if (i > 0 && k < fadeIn) g = static_cast<float>(k) / static_cast<float>(fadeIn);
            if (i + 2 < b.size() && len - k <= fadeOut) g *= static_cast<float>(len - k) / static_cast<float>(fadeOut);
            out[static_cast<std::size_t>(d0 + k)] += y[static_cast<std::size_t>(k)] * g;
        }
    }
    return out;
}

std::vector<float> RiffRepair::quantize(const float* in, std::size_t n, double bpm,
                                        const RiffRepairParams& p) {
    if (!in || n == 0) return {};
    const float speed = std::clamp(p.speed, 0.25f, 4.0f);

    // 1. Time-stretch. Speed 2 = twice as fast = half the length, so the
    // stretch factor (output/input length) is 1/speed. Each note is
    // stretched on its own, starting at its attack: one WSOLA pass over
    // the whole riff would copy every attack into the grains around it
    // (a slowed riff then flams each note and moves it ~40 ms early).
    std::vector<float> work =
        (std::fabs(speed - 1.0f) > 1.0e-4f) ? stretchKeepAttacks(in, n, 1.0 / static_cast<double>(speed), p)
                                            : std::vector<float>(in, in + n);
    if (work.empty()) return work;

    const float strength = std::clamp(p.quantizeStrength, 0.0f, 1.0f);
    if (strength <= 0.0f) return work;

    // 2. Onset-align to the 1/16 grid.
    const auto ons = onsets(work.data(), work.size(), p);
    if (ons.empty()) return work;

    const double step = sr_ * 60.0 / std::max(30.0, bpm) / 4.0;  // 1/16
    const double swingFrac = std::clamp((p.swing - 0.5f) / 0.25f, 0.0f, 1.0f);

    auto gridPos = [&](std::int64_t s) -> std::int64_t {
        double k = std::floor(static_cast<double>(s) / step + 0.5);
        if (k < 0.0) k = 0.0;
        double g = k * step;
        if ((static_cast<std::int64_t>(k) % 2) == 1) g += swingFrac * step * 0.5;
        return static_cast<std::int64_t>(g);
    };

    // Segment boundaries: 0, each onset, end.
    std::vector<std::int64_t> src;
    src.reserve(ons.size() + 2);
    src.push_back(0);
    for (auto o : ons) if (o > 0 && o < static_cast<std::int64_t>(work.size())) src.push_back(o);
    src.push_back(static_cast<std::int64_t>(work.size()));

    // Target boundaries: boundary 0 stays at 0; each onset moves toward its
    // grid point by `strength`; keep them strictly increasing.
    std::vector<std::int64_t> dst(src.size());
    dst[0] = 0;
    for (std::size_t i = 1; i + 1 < src.size(); ++i) {
        const std::int64_t g = gridPos(src[i]);
        std::int64_t t = src[i] + static_cast<std::int64_t>(
            strength * static_cast<float>(g - src[i]));
        if (t < dst[i - 1] + 1) t = dst[i - 1] + 1;
        dst[i] = t;
    }
    // Tail segment keeps its original length.
    dst.back() = dst[dst.size() - 2] + (src.back() - src[src.size() - 2]);

    // 3. Slice and move: each note (from just before its attack to just
    // before the next one) is moved whole to its target start, so the
    // attack lands where it should with no stretching artefacts. A note
    // moved earlier is shortened; a note moved later leaves a short gap
    // before it. Every slice gets a 4 ms fade-out at its end and a 1 ms
    // fade-in, so the cuts never click.
    const auto preRoll = static_cast<std::int64_t>(0.005 * sr_);   // keep the pick noise
    const auto fadeOut = static_cast<std::int64_t>(0.004 * sr_);
    const auto fadeIn  = static_cast<std::int64_t>(0.001 * sr_);
    const std::int64_t total = dst.back();
    std::vector<float> out(static_cast<std::size_t>(std::max<std::int64_t>(total, 1)), 0.0f);
    const auto workLen = static_cast<std::int64_t>(work.size());
    for (std::size_t i = 0; i + 1 < src.size(); ++i) {
        const std::int64_t pre    = (i == 0) ? 0 : std::min(preRoll, src[i] - src[i - 1] - 1);
        const std::int64_t sStart = src[i] - std::max<std::int64_t>(pre, 0);
        const std::int64_t dStart = dst[i] - std::max<std::int64_t>(pre, 0);
        const std::int64_t dEndNext = (i + 2 < src.size())
            ? dst[i + 1] - std::min(preRoll, std::max<std::int64_t>(dst[i + 1] - dst[i] - 1, 0))
            : total;
        // Source available for this slice: up to just before the next attack.
        const std::int64_t sEndAvail = (i + 2 < src.size())
            ? src[i + 1] - std::min(preRoll, std::max<std::int64_t>(src[i + 1] - src[i] - 1, 0))
            : workLen;
        const std::int64_t len = std::min(dEndNext - dStart, sEndAvail - sStart);
        if (len <= 0) continue;
        for (std::int64_t k = 0; k < len; ++k) {
            const std::int64_t d = dStart + k, sIdx = sStart + k;
            if (d < 0 || d >= total || sIdx < 0 || sIdx >= workLen) continue;
            float g = 1.0f;
            if (i > 0 && k < fadeIn) g = static_cast<float>(k) / static_cast<float>(fadeIn);
            if (i + 2 < src.size() && len - k <= fadeOut)
                g *= static_cast<float>(len - k) / static_cast<float>(fadeOut);
            out[static_cast<std::size_t>(d)] += work[static_cast<std::size_t>(sIdx)] * g;
        }
    }
    return out;
}

std::vector<float> RiffRepair::pitchCorrect(const float* in, std::size_t n,
                                            const RiffRepairParams& p,
                                            float& detectedHz, float& targetHz) {
    detectedHz = -1.0f;
    targetHz   = -1.0f;
    if (!in || n == 0) return {};

    // Detect the dominant pitch on the loudest 2048-sample window.
    const std::size_t frame = 2048;
    float bestRms = 0.0f;
    std::size_t bestOff = 0;
    for (std::size_t off = 0; off + frame <= n; off += frame / 2) {
        double acc = 0.0;
        for (std::size_t i = 0; i < frame; ++i) {
            const double v = static_cast<double>(in[off + i]);
            acc += v * v;
        }
        const float rms = static_cast<float>(std::sqrt(acc / frame));
        if (rms > bestRms) { bestRms = rms; bestOff = off; }
    }
    if (n >= frame)
        detectedHz = yin_.estimate(in + bestOff, frame);

    // Every note is corrected on its own: its pitch is pulled toward the
    // nearest in-key note (exact, cents included) by key snap x correction,
    // then the global tune + fine offset is added.
    const float base = p.tuneSemitones + p.fineTuneCents / 100.0f;
    const float pull = std::clamp(p.keyScaleSnapAmount, 0.0f, 1.0f) *
                       std::clamp(p.pitchCorrectionAmount, 0.0f, 1.0f);
    auto semis = [&](float hz) -> float {
        if (hz <= 0.0f || pull <= 0.0f) return base;
        const double exact = 69.0 + 12.0 * std::log2(static_cast<double>(hz) / 440.0);
        const int snapped = snapMidiToKey(static_cast<int>(std::lround(exact)), p.key);
        return base + pull * static_cast<float>(static_cast<double>(snapped) - exact);
    };
    if (detectedHz > 0.0f) targetHz = detectedHz * std::pow(2.0f, semis(detectedHz) / 12.0f);

    if (std::fabs(base) < 1.0e-4f && pull <= 0.0f)
        return std::vector<float>(in, in + n);
    return psola_.shiftTrackedAmount(in, n, semis, p.formantLock);
}

std::vector<hem::midi::Note> RiffRepair::extract(const float* in, std::size_t n,
                                                 double bpm, const RiffRepairParams& p) {
    if (!in || n == 0) return {};
    // Repair first (quantize timing, correct pitch), then extract.
    std::vector<float> repaired = quantize(in, n, bpm, p);
    float dHz = -1.0f, tHz = -1.0f;
    repaired = pitchCorrect(repaired.data(), repaired.size(), p, dHz, tHz);
    if (repaired.empty()) return {};
    return toMidi_.extract(repaired.data(), repaired.size(), bpm);
}

} // namespace hem::dsp
