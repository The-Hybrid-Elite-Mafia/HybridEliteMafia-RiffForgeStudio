#include "dsp/PhysicalModels.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace hem::dsp {

namespace {

// Per-sample gain that falls 60 dB in `seconds`.
float decayPerSample(double seconds, double sr) noexcept {
    return static_cast<float>(std::pow(10.0, -3.0 / std::max(1.0, seconds * sr)));
}

} // namespace

float ringSecondsOf(float knob) noexcept {
    return 0.25f * std::pow(48.0f, std::clamp(knob, 0.0f, 1.0f));
}

float driveMakeup(double g, double level) noexcept {
    constexpr int kSteps = 64;
    double eIn = 0.0, eOut = 0.0;
    for (int i = 0; i < kSteps; ++i) {
        const double x = level * std::sin(2.0 * 3.14159265358979 * (i + 0.5) / kSteps);
        const double y = std::tanh(x * g) / g;
        eIn += x * x; eOut += y * y;
    }
    return static_cast<float>(std::sqrt(eIn / std::max(eOut, 1e-30)));
}

void CutTail::setSampleRate(double sr) noexcept {
    k_ = static_cast<float>(std::exp(-1.0 / (0.002 * std::max(1.0, sr))));
}

// ---- KarplusStrong --------------------------------------------------------

KarplusStrong::KarplusStrong() { reserveLines(); }

void KarplusStrong::setSampleRate(double sr) {
    sampleRate_ = (sr > 0.0) ? sr : 48000.0;
    tail_.setSampleRate(sampleRate_);
    reserveLines();
}

void KarplusStrong::reserveLines() {
    const auto maxLen = static_cast<std::size_t>(
        std::ceil(sampleRate_ / static_cast<double>(kMinPitchHz)
                  * static_cast<double>(kMaxTension))) + 4;
    line_.assign(maxLen, 0.0f);
    seed_.reserve(maxLen);
}

void KarplusStrong::pluck(float pitchHz, float brightness, float pickPosition, float tension,
                          float velocity, float exciterType, float fretBuzz,
                          float ringSeconds, float drive) noexcept {
    const bool rings = ringSeconds > 0.0f;
    tail_.start(rings && active_ ? last_ : 0.0f);
    velocity    = std::clamp(velocity, 0.0f, 1.0f);
    exciterType = std::clamp(exciterType, 0.0f, 1.0f);
    fretBuzz_   = std::clamp(fretBuzz, 0.0f, 1.0f);
    pitchHz = std::max(pitchHz, kMinPitchHz);
    tension = std::clamp(tension, 0.01f, kMaxTension);
    const std::size_t cap = line_.size();
    const double period = sampleRate_ / static_cast<double>(pitchHz) * static_cast<double>(tension);
    const std::size_t len = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::round(period)), 4, cap - 2);
    std::fill(line_.begin(), line_.end(), 0.0f);

    // Exciter: blend the seed from white noise (exciterType 0) toward a
    // single-sample impulse (exciterType 1). Noise gives a struck/breathy
    // attack; the impulse gives a sharp, hollow pick.
    std::mt19937 rng(0xC0FFEEu + static_cast<std::uint32_t>(len));
    std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
    // Picking right AT the end of the string would cancel everything (the
    // two reflections are identical): keep the pick 2% away from each end.
    const double pick = std::clamp(static_cast<double>(pickPosition), 0.02, 0.98);
    const std::size_t pickOffset =
        std::max<std::size_t>(1, static_cast<std::size_t>(pick * static_cast<double>(len)));
    seed_.resize(len);
    for (std::size_t i = 0; i < len; ++i) {
        const float noise   = dist(rng);
        const float impulse = (i == 0) ? 1.0f : 0.0f;
        seed_[i] = (1.0f - exciterType) * noise + exciterType * impulse;
    }
    // Pick-position comb: the seed minus a delayed copy of itself. The
    // period sits in the `len` slots just before the write head (slot 0),
    // oldest first, so sample k of the string comes out at step k.
    for (std::size_t i = 0; i < len; ++i) {
        const std::size_t j = (i + pickOffset) % len;
        line_[cap - len + i] = 0.5f * (seed_[i] - seed_[j]) * velocity;
    }

    damping_   = 0.5f + 0.49f * brightness;   // bright strings decay slower per cycle
    writeIdx_  = 0;
    // The loop reads back the exact (fractional) period, so every note is
    // in tune, not just the ones whose period is a whole number of samples.
    period_    = len;
    exactPeriod_ = std::clamp(period, 2.0, static_cast<double>(cap - 2));
    delay_     = exactPeriod_;
    driveIn_   = 1.0f;
    driveOut_  = 1.0f;
    if (rings) {
        // The loop goes round once a period: lose that period's share of 60 dB.
        damping_ = static_cast<float>(std::pow(
            10.0, -3.0 * exactPeriod_ / (sampleRate_ * static_cast<double>(ringSeconds))));
        const double d = std::clamp(static_cast<double>(drive), 0.0, 1.0);
        if (d > 0.0) {
            const double g = 1.0 + 12.0 * d * d;   // a ringing string sits near 0.1
            driveIn_  = static_cast<float>(g);
            driveOut_ = driveMakeup(g, 0.1) / driveIn_;
        }
    }
    silentRun_ = 0;
    active_    = true;
}

void KarplusStrong::setPitchRatio(float ratio) noexcept {
    if (period_ == 0) return;
    const double r = std::clamp(static_cast<double>(ratio), 0.25, 4.0);
    const double maxDelay = static_cast<double>(line_.size() - 2);
    delay_ = std::clamp(exactPeriod_ / r, 2.0, maxDelay);
}

float KarplusStrong::process() noexcept {
    if (!active_ || line_.empty()) return 0.0f;
    const std::size_t cap = line_.size();
    // Read the sample written `delay_` steps ago (and its successor) with
    // linear interpolation. At an integer delay the fraction is exactly 0
    // and this is the plain two-tap string loop.
    const double whole = std::floor(delay_);
    const auto   d     = static_cast<std::size_t>(whole);
    const float  frac  = static_cast<float>(delay_ - whole);
    const std::size_t a  = (writeIdx_ + cap - d) % cap;          // delay d
    const std::size_t a1 = (a + cap - 1) % cap;                  // delay d+1
    const std::size_t b  = (a + 1) % cap;                        // delay d-1
    const float cur  = (frac == 0.0f) ? line_[a] : line_[a] + frac * (line_[a1] - line_[a]);
    const float nxt  = (frac == 0.0f) ? line_[b] : line_[b] + frac * (line_[a] - line_[b]);
    float out = cur;
    // Fret buzz: a non-linear reflection that adds odd harmonics as the
    // string slaps the fret. At fretBuzz_ == 0 the output is bit-identical
    // to the plain string.
    if (fretBuzz_ > 0.0f) {
        const float driven = std::tanh(out * (1.0f + 6.0f * fretBuzz_));
        out = (1.0f - fretBuzz_) * out + fretBuzz_ * driven;
    }
    // Harmonic Drive works on what comes off the string, not on the string:
    // it cannot change how long the note rings. Off, it changes no bit.
    if (driveIn_ > 1.0f) out = std::tanh(out * driveIn_) * driveOut_;
    if (tail_.active()) out += tail_.next();
    last_ = out;
    const float next = damping_ * 0.5f * (cur + nxt);
    line_[writeIdx_] = next;
    writeIdx_ = (writeIdx_ + 1) % cap;
    // Go idle once the string has rung out, so a silent voice costs nothing.
    if (std::fabs(next) < 1e-6f && std::fabs(out) < 1e-6f) {
        if (++silentRun_ > 2048) { active_ = false; silentRun_ = 0; }
    } else {
        silentRun_ = 0;
    }
    return out;
}

// ---- BowedString ----------------------------------------------------------

BowedString::BowedString() { reserveLines(); }

void BowedString::setSampleRate(double sr) {
    sampleRate_ = (sr > 0.0) ? sr : 48000.0;
    reserveLines();
}

void BowedString::reserveLines() {
    const auto maxLen = static_cast<std::size_t>(
        std::ceil(sampleRate_ / static_cast<double>(kMinPitchHz))) + 16;
    neck_.assign(maxLen, 0.0f);
    bridge_.assign(maxLen, 0.0f);
    writeIdx_ = 0;
}

float BowedString::readLine(const std::vector<float>& line, std::size_t writeIdx, double delay) const noexcept {
    const std::size_t cap = line.size();
    const double d = std::clamp(delay, 1.0, static_cast<double>(cap - 2));
    const auto whole = static_cast<std::size_t>(d);
    const float frac = static_cast<float>(d - static_cast<double>(whole));
    const std::size_t i0 = (writeIdx + cap - whole) % cap;
    const std::size_t i1 = (i0 + cap - 1) % cap;
    return line[i0] + frac * (line[i1] - line[i0]);
}

void BowedString::setPitch(float pitchHz) noexcept {
    pitchHz = std::max(pitchHz, kMinPitchHz);
    // One period of loop delay, less what the bridge low-pass and the two
    // one-sample read/write steps add.
    const double f = static_cast<double>(pitchHz);
    const double w = 2.0 * std::numbers::pi * f / sampleRate_;
    const double p = static_cast<double>(lossPole_);
    // Phase delay of y = (1-p) x + p y[-1] at f.
    const double lpLag = std::atan2(p * std::sin(w), 1.0 - p * std::cos(w)) / w;
    const double loop = std::max(4.0, sampleRate_ / f - lpLag - 2.0);
    constexpr double kBowPos = 0.127236;          // bow 1/8 of the way from the bridge
    bridgeDelay_ = loop * kBowPos * 0.5;
    neckDelay_   = loop * (1.0 - kBowPos) * 0.5;
}

void BowedString::bow(float pitchHz, float bowForce, float bowVelocity, float velocity) noexcept {
    velocity_ = std::clamp(velocity, 0.0f, 1.0f);
    const float force = std::clamp(bowForce, 0.0f, 1.0f);
    const float speed = std::clamp(bowVelocity, 0.0f, 1.0f);
    slope_     = 5.0f - 4.0f * force;                       // more pressure = flatter curve = more grip
    maxBowVel_ = (0.03f + 0.2f * velocity_) * (0.5f + speed);
    std::fill(neck_.begin(), neck_.end(), 0.0f);           // a new stroke starts from a still string
    std::fill(bridge_.begin(), bridge_.end(), 0.0f);
    writeIdx_ = 0;
    lossY_    = 0.0f;
    lossPole_ = 0.6f;
    dcX_ = dcY_ = 0.0f;
    dcR_ = static_cast<float>(1.0 - 2.0 * std::numbers::pi * 10.0 / sampleRate_);
    setPitch(pitchHz);
    bowEnv_   = 0.0f;
    bowRamp_  = static_cast<float>(1.0 / (0.02 * sampleRate_));   // 20 ms bow attack
    releaseGain_ = 1.0f;
    releasing_   = false;
    active_      = true;
}

void BowedString::release() noexcept {
    if (!active_ || releasing_) return;
    releasing_ = true;
    const double n = static_cast<double>(kReleaseSeconds) * sampleRate_;
    releaseCoeff_ = static_cast<float>(std::pow(1.0e-4, 1.0 / std::max(1.0, n)));
}

float BowedString::process() noexcept {
    if (!active_ || neck_.empty()) return 0.0f;
    bowEnv_ = releasing_ ? std::max(0.0f, bowEnv_ - bowRamp_) : std::min(1.0f, bowEnv_ + bowRamp_);
    const float bowVel = maxBowVel_ * bowEnv_;

    // Waves arriving back at the bow from each end (inverted on reflection;
    // the bridge side loses a little treble each trip).
    const float fromBridge = readLine(bridge_, writeIdx_, 2.0 * bridgeDelay_);
    const float fromNeck   = readLine(neck_,   writeIdx_, 2.0 * neckDelay_);
    lossY_ = (1.0f - lossPole_) * fromBridge + lossPole_ * lossY_;
    const float bridgeRefl = -0.995f * lossY_;
    const float nutRefl    = -fromNeck;

    // Stick-slip friction at the bow.
    const float stringVel = bridgeRefl + nutRefl;
    const float velDiff   = bowVel - stringVel;
    const float y  = std::fabs((velDiff + 0.001f) * slope_) + 0.75f;
    const float y2 = y * y;
    const float fr = std::min(1.0f, 1.0f / (y2 * y2));        // (|x| + 0.75)^-4
    const float newVel = velDiff * fr;

    const std::size_t cap = neck_.size();
    writeIdx_ = (writeIdx_ + 1) % cap;
    neck_[writeIdx_]   = bridgeRefl + newVel;
    bridge_[writeIdx_] = nutRefl + newVel;

    // Output: the wave at the bridge, DC-blocked (10 Hz), at about the
    // plucked string's level.
    const float raw = fromBridge * 0.6f * velocity_;
    dcY_ = raw - dcX_ + dcR_ * dcY_;
    dcX_ = raw;
    float out = dcY_;
    if (releasing_) {
        releaseGain_ *= releaseCoeff_;
        if (releaseGain_ < 1.0e-4f) { active_ = false; releasing_ = false; return 0.0f; }
        out *= releaseGain_;
    }
    return out;
}

void Sub808::trigger(float pitchHz, float subWeight, float drive, float pitchEnvAmount,
                     float velocity, float ringSeconds) noexcept {
    rings_ = ringSeconds > 0.0f;
    tail_.start(rings_ && active_ ? last_ : 0.0f);
    if (pitchHz <= 20.0f) pitchHz = 20.0f;
    pitchHz_     = pitchHz;
    pitchEnv_    = 1.0f;
    envAmount_   = std::clamp(pitchEnvAmount, 0.0f, 1.0f);
    drive_       = std::clamp(drive,          0.0f, 1.0f);
    subWeight_   = std::clamp(subWeight,      0.0f, 1.0f);
    amp_         = std::clamp(velocity, 0.0f, 1.0f);
    ampDecay_    = rings_ ? decayPerSample(static_cast<double>(ringSeconds), sampleRate_) : 0.9994f;
    phase_       = 0.0f;
    active_      = true;
}

void Sub808::release() noexcept {
    if (rings_) ampDecay_ = std::min(ampDecay_, decayPerSample(static_cast<double>(kReleaseSeconds), sampleRate_));
}

float Sub808::process() noexcept {
    if (!active_) return 0.0f;
    const float freq = pitchHz_ * (1.0f + envAmount_ * pitchEnv_);
    const float inc  = static_cast<float>(2.0 * std::numbers::pi_v<double>) * freq /
                       static_cast<float>(sampleRate_);
    phase_ += inc;
    if (phase_ > static_cast<float>(2.0 * std::numbers::pi_v<double>))
        phase_ -= static_cast<float>(2.0 * std::numbers::pi_v<double>);

    float s = std::sin(phase_) * subWeight_;
    // Soft-clip harmonic drive.
    s = std::tanh(s * (1.0f + 3.0f * drive_));
    s *= amp_;
    amp_       *= ampDecay_;
    pitchEnv_  *= 0.9995f;
    if (tail_.active()) s += tail_.next();
    last_ = s;
    if (amp_ < 1e-5f) active_ = false;
    return s;
}

// ---- HiHat ---------------------------------------------------------------

void HiHat::trigger(float velocity, float decaySeconds, float pitchRatio) noexcept {
    amp_    = std::clamp(velocity, 0.0f, 1.25f);
    pitch_  = std::clamp(pitchRatio, 0.25f, 4.0f);
    const double tau = std::max(0.005, static_cast<double>(decaySeconds));
    decay_  = static_cast<float>(std::exp(-1.0 / (tau * sampleRate_)));
    active_ = true;
}

float HiHat::process() noexcept {
    if (!active_) return 0.0f;
    // Six inharmonic square partials (ratios of the classic metal cluster).
    static constexpr float kHz[6] = {205.3f, 304.4f, 369.6f, 522.7f, 540.0f, 800.0f};
    const float inv = static_cast<float>(1.0 / sampleRate_);
    float sum = 0.0f;
    for (int i = 0; i < 6; ++i) {
        phase_[i] += kHz[i] * 8.0f * pitch_ * inv;   // up an octave x3: a bright, tight hat
        if (phase_[i] >= 1.0f) phase_[i] -= 1.0f;
        sum += (phase_[i] < 0.5f) ? 1.0f : -1.0f;
    }
    sum *= (1.0f / 6.0f);
    // Two first-order high-passes (~6 kHz) strip the low body.
    const float a = 0.55f;
    hpY_  = a * (hpY_ + sum - hpX_);   hpX_  = sum;
    hpY2_ = a * (hpY2_ + hpY_ - hpX2_); hpX2_ = hpY_;
    const float out = hpY2_ * amp_;
    amp_ *= decay_;
    if (amp_ < 1.0e-4f) { active_ = false; amp_ = 0.0f; }
    return out;
}

} // namespace hem::dsp
