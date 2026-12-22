#pragma once

#include "dsp/Biquad.hpp"

#include <cstddef>
#include <random>
#include <vector>

namespace hem::dsp {

// A knob position 0..1 as the time a note takes to fall 60 dB: 0.25 s to
// 12 s, 4 s at the factory setting.
inline constexpr float kFactoryRing = 0.7162f;
float ringSecondsOf(float knob) noexcept;

// Tone-preserving loudness for tanh(x * g) / g: what to multiply it by so
// that a sine of amplitude `level` keeps its loudness.
float driveMakeup(double g, double level) noexcept;

// When a new note takes the place of one that still sounds, the old one's
// last level glides to zero over a few milliseconds instead of jumping there.
class CutTail {
public:
    void setSampleRate(double sr) noexcept;
    void start(float lastLevel) noexcept { v_ = lastLevel; }
    bool active() const noexcept { return v_ != 0.0f; }
    float next() noexcept {
        const float out = v_;
        v_ *= k_;
        if (v_ < 1.0e-7f && v_ > -1.0e-7f) v_ = 0.0f;
        return out;
    }

private:
    float v_ = 0.0f;
    float k_ = 0.9896f;
};

// -----------------------------------------------------------------------
// Karplus-Strong plucked-string waveguide.
// Tuned for electric/acoustic banjo, Les Paul, slide guitar.
// -----------------------------------------------------------------------
class KarplusStrong {
public:
    static constexpr float kMinPitchHz = 20.0f;
    static constexpr float kMaxTension = 4.0f;

    KarplusStrong();

    // Sizes the delay line for the lowest pitch at this rate. Allocates:
    // call it during setup, never from the audio thread.
    void setSampleRate(double sr);

    // Pluck the string. pitchHz sets the fundamental, pickPosition in
    // [0..1] shifts the exciter spectrum, tension in (0..kMaxTension] scales
    // delay-line length. Real-time safe: reuses storage sized by
    // setSampleRate().
    // `ringSeconds` is how long the note takes to fall 60 dB (very high notes
    // die sooner, as on a real string) and `drive` in [0..1] adds harmonics
    // without changing that. ringSeconds 0 is the string of songs saved
    // before 0.1.4: `brightness` in [0..1] sets its damping, and there is no
    // drive.
    // `velocity` (0..1) scales the pluck's loudness; the timbral args are
    // unchanged by it. `exciterType` in [0..1] blends the seed from white
    // noise (0) toward a single impulse (1); `fretBuzz` in [0..1] adds a
    // non-linear buzz stage in the string loop. Both default to the values
    // that reproduce the original noise-seeded, buzz-free string, so the
    // beat engine's banjo keeps its exact timbre.
    void pluck(float pitchHz, float brightness = 0.5f, float pickPosition = 0.5f,
               float tension = 1.0f, float velocity = 1.0f,
               float exciterType = 0.0f, float fretBuzz = 0.0f,
               float ringSeconds = 0.0f, float drive = 0.0f) noexcept;

    bool  active() const noexcept { return active_; }
    float process() noexcept;
    void  stop() noexcept { active_ = false; writeIdx_ = 0; last_ = 0.0f; tail_.start(0.0f); }

    // Bend the ringing string: the loop is read `ratio` times faster
    // (2 = an octave up, 0.5 = an octave down, clamped to what the line
    // holds). Fractional, so slides and vibrato are smooth. Real-time safe.
    void  setPitchRatio(float ratio) noexcept;

private:
    void reserveLines();

    double             sampleRate_   = 48000.0;
    // The string loop: a ring of fixed capacity (sized by setSampleRate);
    // the pluck's period lives in the last `period_` slots before the
    // write head, and each sample reads back `delay_` slots.
    std::vector<float> line_{};
    std::vector<float> seed_{};      // pluck() noise scratch
    std::size_t        writeIdx_     = 0;
    std::size_t        period_       = 0;
    double             exactPeriod_  = 0.0;
    double             delay_        = 0.0;
    float              damping_      = 0.5f;
    float              fretBuzz_     = 0.0f;
    float              driveIn_      = 1.0f;   // Harmonic Drive: into tanh, and back
    float              driveOut_     = 1.0f;
    float              last_         = 0.0f;   // the last sample that came out
    CutTail            tail_{};
    int                silentRun_    = 0;
    bool               active_       = false;
};

// -----------------------------------------------------------------------
// Bowed string (fiddle): a digital-waveguide string split at the bow into
// a neck side and a bridge side. At the bow, a friction curve (stick-slip)
// pumps energy in: the string sticks to the moving bow, then slips -- the
// Helmholtz motion that makes a bowed string sing. The bridge reflection
// is a gentle low-pass (string losses). Both sides are fractional delay
// lines, so the pitch is exact and bends / glides / vibrato are smooth.
// -----------------------------------------------------------------------
class BowedString {
public:
    static constexpr float kMinPitchHz = 40.0f;

    BowedString();

    // Sizes both delay lines for the lowest pitch at this rate. Allocates:
    // call it during setup, never from the audio thread.
    void setSampleRate(double sr);

    // Start bowing. bowForce 0..1 = bow pressure (more = grittier),
    // bowVelocity 0..1 = bow speed (more = louder, brighter), velocity =
    // note level. Real-time safe: reuses storage sized by setSampleRate().
    void bow(float pitchHz, float bowForce = 0.6f, float bowVelocity = 0.5f,
             float velocity = 1.0f) noexcept;
    // Lift the bow: the string stops being driven and its output fades
    // out over about kReleaseSeconds, after which the voice goes idle.
    static constexpr float kReleaseSeconds = 0.06f;
    void release() noexcept;
    bool releasing() const noexcept { return releasing_; }
    bool active() const noexcept { return active_; }
    float process() noexcept;
    void  stop() noexcept { active_ = false; releasing_ = false; }

    // Move the bowed note to `pitchHz` while it sounds (pitch wheel,
    // glide, vibrato). Fractional delays: smooth and in tune.
    void setPitch(float pitchHz) noexcept;

private:
    void reserveLines();
    // Read `line` `delay` samples (fractional) behind its write position.
    float readLine(const std::vector<float>& line, std::size_t writeIdx, double delay) const noexcept;

    double             sampleRate_ = 48000.0;
    float              velocity_   = 1.0f;
    std::vector<float> neck_{};          // bow -> nut -> bow
    std::vector<float> bridge_{};        // bow -> bridge -> bow
    std::size_t        writeIdx_   = 0;
    double             neckDelay_  = 100.0;
    double             bridgeDelay_ = 15.0;
    float              slope_      = 3.0f;    // friction curve steepness (from bow force)
    float              maxBowVel_  = 0.13f;   // bow speed at full stroke
    float              bowEnv_     = 0.0f;    // bow speed ramp 0..1
    float              bowRamp_    = 0.0f;    // per-sample ramp step
    float              lossY_      = 0.0f;    // bridge low-pass state
    float              lossPole_   = 0.6f;
    float              dcX_ = 0.0f, dcY_ = 0.0f, dcR_ = 0.9987f;   // output DC blocker
    float              releaseGain_  = 1.0f;
    float              releaseCoeff_ = 0.0f;
    bool               releasing_    = false;
    bool               active_      = false;
};

// -----------------------------------------------------------------------
// Harmonic 808 sub synthesizer.
// Sine oscillator with pitch envelope (frequency droop), soft-clip
// harmonic drive, and amplitude ADSR-like envelope.
// -----------------------------------------------------------------------
// Trap hi-hat: six detuned square oscillators (the classic metallic
// cluster) through a high-pass and a fast exponential decay. Deterministic,
// no heap, safe on the audio thread.
class HiHat {
public:
    void setSampleRate(double sr) noexcept { sampleRate_ = (sr > 0.0) ? sr : 48000.0; }
    // velocity 0..1; decaySeconds ~0.04 closed, ~0.25 open.
    // pitchRatio scales the metal partials (1 = stock tuning, 2 = an octave up).
    void trigger(float velocity = 1.0f, float decaySeconds = 0.045f, float pitchRatio = 1.0f) noexcept;
    bool  active() const noexcept { return active_; }
    float process() noexcept;
    // Full reset, so STOP -> PLAY replays bit for bit.
    void  stop() noexcept {
        active_ = false; amp_ = 0.0f;
        for (float& p : phase_) p = 0.0f;
        hpX_ = hpY_ = hpX2_ = hpY2_ = 0.0f;
    }

private:
    double sampleRate_ = 48000.0;
    float  phase_[6]   = {0, 0, 0, 0, 0, 0};
    float  amp_        = 0.0f;
    float  decay_      = 0.999f;
    float  pitch_      = 1.0f;
    float  hpX_        = 0.0f;
    float  hpY_        = 0.0f;
    float  hpY2_       = 0.0f;
    float  hpX2_       = 0.0f;
    bool   active_     = false;
};

class Sub808 {
public:
    void setSampleRate(double sr) noexcept {
        sampleRate_ = (sr > 0.0) ? sr : 48000.0;
        tail_.setSampleRate(sampleRate_);
    }

    // Trigger an 808 note at `pitchHz` with sub weight (0..1) and drive (0..1).
    // `ringSeconds` is how long the held note takes to fall 60 dB. 0 is the
    // 808 of songs saved before 0.1.4: gone in a quarter second, key or no key.
    void trigger(float pitchHz, float subWeight = 0.8f, float drive = 0.3f,
                 float pitchEnvAmount = 0.5f, float velocity = 1.0f,
                 float ringSeconds = 0.0f) noexcept;

    // The key came up: the note fades away in a quarter second.
    static constexpr float kReleaseSeconds = 0.24f;
    void release() noexcept;

    // Retune a sounding note without re-triggering it: lets a caller slew
    // the pitch for portamento/glide. Real-time safe.
    void setPitch(float pitchHz) noexcept { pitchHz_ = (pitchHz > 20.0f) ? pitchHz : 20.0f; }

    bool  active() const noexcept { return active_; }
    float process() noexcept;
    void  stop() noexcept { active_ = false; last_ = 0.0f; tail_.start(0.0f); }

private:
    double sampleRate_   = 48000.0;
    float  phase_        = 0.0f;
    float  pitchHz_      = 55.0f;
    float  pitchEnv_     = 0.0f;
    float  envAmount_    = 0.5f;
    float  drive_        = 0.3f;
    float  subWeight_    = 0.8f;
    float  amp_          = 0.0f;
    float  ampDecay_     = 0.9999f;
    float  last_         = 0.0f;    // the last sample that came out
    CutTail tail_{};
    bool   rings_        = false;   // LENGTH and the key set how the note dies
    bool   active_       = false;
};

} // namespace hem::dsp
