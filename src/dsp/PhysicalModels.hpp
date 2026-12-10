#pragma once

#include "dsp/Biquad.hpp"

#include <cstddef>
#include <random>
#include <vector>

namespace hem::dsp {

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

    // Pluck the string. pitchHz sets the fundamental; brightness in [0..1]
    // controls the damping (higher = brighter), pickPosition in [0..1]
    // shifts the exciter spectrum, tension in (0..kMaxTension] scales
    // delay-line length. Real-time safe: reuses storage sized by
    // setSampleRate().
    // `velocity` (0..1) scales the pluck's loudness; the timbral args are
    // unchanged by it. `exciterType` in [0..1] blends the seed from white
    // noise (0) toward a single impulse (1); `fretBuzz` in [0..1] adds a
    // non-linear buzz stage in the string loop. Both default to the values
    // that reproduce the original noise-seeded, buzz-free string, so the
    // beat engine's banjo keeps its exact timbre.
    void pluck(float pitchHz, float brightness = 0.5f, float pickPosition = 0.5f,
               float tension = 1.0f, float velocity = 1.0f,
               float exciterType = 0.0f, float fretBuzz = 0.0f) noexcept;

    bool  active() const noexcept { return active_; }
    float process() noexcept;
    void  stop() noexcept { active_ = false; writeIdx_ = 0; }

    // Bend the ringing string: the loop is read `ratio` times faster
    // (2 = an octave up, 0.5 = an octave down, clamped to what the line
    // holds). Fractional, so slides and vibrato are smooth. At exactly 1
    // the output is bit-identical to an unbent string. Real-time safe.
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
    double             delay_        = 0.0;
    float              damping_      = 0.5f;
    float              fretBuzz_     = 0.0f;
    int                silentRun_    = 0;
    bool               active_       = false;
};

// -----------------------------------------------------------------------
// Helmholtz bowed-string model (simplified). Delay line with a
// non-linear reflection at the bridge; a bow friction function supplies
// slip-stick energy at the contact point. Tuned for fiddle.
// -----------------------------------------------------------------------
class BowedString {
public:
    static constexpr float kMinPitchHz = 40.0f;

    BowedString();

    // Sizes both delay lines for the lowest pitch at this rate. Allocates:
    // call it during setup, never from the audio thread.
    void setSampleRate(double sr);

    // Start bowing. Real-time safe: reuses storage sized by setSampleRate().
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
    // glide, vibrato). The string length changes in whole samples, so the
    // pitch moves in small steps (about 1/8 semitone around 330 Hz).
    // Real-time safe: the lines never grow past their reserved size.
    void setPitch(float pitchHz) noexcept;

private:
    void reserveLines();

    double             sampleRate_ = 48000.0;
    float              velocity_   = 1.0f;
    std::vector<float> upper_{};
    std::vector<float> lower_{};
    std::size_t        nutIdx_     = 0;
    std::size_t        bridgeIdx_  = 0;
    float              bowForce_    = 0.6f;
    float              bowVelocity_ = 0.5f;
    Biquad             bridgeFilter_{};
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
    void trigger(float velocity = 1.0f, float decaySeconds = 0.045f) noexcept;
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
    float  hpX_        = 0.0f;
    float  hpY_        = 0.0f;
    float  hpY2_       = 0.0f;
    float  hpX2_       = 0.0f;
    bool   active_     = false;
};

class Sub808 {
public:
    void setSampleRate(double sr) noexcept { sampleRate_ = (sr > 0.0) ? sr : 48000.0; }

    // Trigger an 808 note at `pitchHz` with sub weight (0..1) and drive (0..1).
    void trigger(float pitchHz, float subWeight = 0.8f, float drive = 0.3f,
                 float pitchEnvAmount = 0.5f, float velocity = 1.0f) noexcept;

    // Retune a sounding note without re-triggering it: lets a caller slew
    // the pitch for portamento/glide. Real-time safe.
    void setPitch(float pitchHz) noexcept { pitchHz_ = (pitchHz > 20.0f) ? pitchHz : 20.0f; }

    bool  active() const noexcept { return active_; }
    float process() noexcept;
    void  stop() noexcept { active_ = false; }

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
    bool   active_       = false;
};

} // namespace hem::dsp
