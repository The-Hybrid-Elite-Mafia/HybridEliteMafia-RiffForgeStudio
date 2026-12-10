#include "dsp/PhysicalModels.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace hem::dsp {

// ---- KarplusStrong --------------------------------------------------------

KarplusStrong::KarplusStrong() { reserveLines(); }

void KarplusStrong::setSampleRate(double sr) {
    sampleRate_ = (sr > 0.0) ? sr : 48000.0;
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
                          float velocity, float exciterType, float fretBuzz) noexcept {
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
    const std::size_t pickOffset =
        std::max<std::size_t>(1, static_cast<std::size_t>(
            static_cast<double>(pickPosition) * static_cast<double>(len)));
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
        std::ceil(sampleRate_ / static_cast<double>(kMinPitchHz))) + 8;
    upper_.reserve(maxLen);
    lower_.reserve(maxLen);
}

void BowedString::bow(float pitchHz, float bowForce, float bowVelocity, float velocity) noexcept {
    velocity_ = std::clamp(velocity, 0.0f, 1.0f);
    pitchHz = std::max(pitchHz, kMinPitchHz);
    const double period = sampleRate_ / static_cast<double>(pitchHz);
    const std::size_t total = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::round(period)), 8, upper_.capacity());
    upper_.assign(total, 0.0f);
    lower_.assign(total, 0.0f);
    nutIdx_      = 0;
    bridgeIdx_   = total - 1;
    bowForce_    = std::clamp(bowForce,    0.0f, 1.0f);
    bowVelocity_ = std::clamp(bowVelocity, 0.0f, 1.0f);
    bridgeFilter_.setSampleRate(sampleRate_);
    bridgeFilter_.set(BiquadMode::LowPass, pitchHz * 6.0f, 0.707f);
    bridgeFilter_.reset();   // a new bow stroke starts from a still string
    releaseGain_ = 1.0f;
    releasing_   = false;
    active_ = true;
}

void BowedString::setPitch(float pitchHz) noexcept {
    if (!active_) return;
    pitchHz = std::max(pitchHz, kMinPitchHz);
    const double period = sampleRate_ / static_cast<double>(pitchHz);
    const std::size_t total = std::clamp<std::size_t>(
        static_cast<std::size_t>(std::round(period)), 8, upper_.capacity());
    if (total == upper_.size()) return;
    // Shorten or lengthen both travelling-wave lines at the bridge end;
    // new slots start still. Within the reserved capacity: no allocation.
    upper_.resize(total, 0.0f);
    lower_.resize(total, 0.0f);
    bridgeIdx_ = total - 1;
    bridgeFilter_.set(BiquadMode::LowPass, pitchHz * 6.0f, 0.707f);
}

void BowedString::release() noexcept {
    if (!active_ || releasing_) return;
    releasing_ = true;
    // Exponential fade reaching -80 dB after kReleaseSeconds.
    const double n = static_cast<double>(kReleaseSeconds) * sampleRate_;
    releaseCoeff_ = static_cast<float>(std::pow(1.0e-4, 1.0 / std::max(1.0, n)));
}

float BowedString::process() noexcept {
    if (!active_ || upper_.empty()) return 0.0f;
    const float bowContactIn = upper_[bridgeIdx_ / 2] + lower_[bridgeIdx_ / 2];
    // A lifted bow puts no more energy into the string.
    const float dv = releasing_ ? 0.0f : (bowVelocity_ - bowContactIn);
    // Nonlinear slip-stick friction (compact approximation).
    const float absDv = std::fabs(dv);
    const float coeff = (absDv < 0.01f) ? 1.0f : (0.5f + 0.5f / (1.0f + absDv * 8.0f));
    const float bowSignal = coeff * dv * bowForce_;

    upper_[bridgeIdx_ / 2] += bowSignal * 0.5f;
    lower_[bridgeIdx_ / 2] += bowSignal * 0.5f;

    // Propagate.
    const float bridgeIn = bridgeFilter_.process(-upper_[bridgeIdx_]);
    const float nutIn    = -lower_[nutIdx_];
    for (std::size_t i = upper_.size() - 1; i > 0; --i) upper_[i] = upper_[i - 1];
    upper_[nutIdx_] = nutIn;
    for (std::size_t i = 0; i + 1 < lower_.size(); ++i) lower_[i] = lower_[i + 1];
    lower_[bridgeIdx_] = bridgeIn;

    if (releasing_) {
        releaseGain_ *= releaseCoeff_;
        if (releaseGain_ < 1.0e-4f) { active_ = false; releasing_ = false; return 0.0f; }
        return bridgeIn * 0.5f * releaseGain_ * velocity_;
    }
    return bridgeIn * 0.5f * velocity_;
}

// ---- Sub808 ---------------------------------------------------------------

void Sub808::trigger(float pitchHz, float subWeight, float drive, float pitchEnvAmount,
                     float velocity) noexcept {
    if (pitchHz <= 20.0f) pitchHz = 20.0f;
    pitchHz_     = pitchHz;
    pitchEnv_    = 1.0f;
    envAmount_   = std::clamp(pitchEnvAmount, 0.0f, 1.0f);
    drive_       = std::clamp(drive,          0.0f, 1.0f);
    subWeight_   = std::clamp(subWeight,      0.0f, 1.0f);
    amp_         = std::clamp(velocity, 0.0f, 1.0f);
    ampDecay_    = 0.9994f;
    phase_       = 0.0f;
    active_      = true;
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
    if (amp_ < 1e-5f) active_ = false;
    return s;
}

// ---- HiHat ---------------------------------------------------------------

void HiHat::trigger(float velocity, float decaySeconds) noexcept {
    amp_    = std::clamp(velocity, 0.0f, 1.25f);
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
        phase_[i] += kHz[i] * 8.0f * inv;   // up an octave x3: a bright, tight hat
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
