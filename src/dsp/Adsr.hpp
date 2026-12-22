#pragma once

#include <algorithm>
#include <cmath>

namespace hem::dsp {

// Attack / Decay / Sustain / Release envelope. All times in seconds at
// a given sample rate. tick() returns the next envelope value in [0..1].
class Adsr {
public:
    enum class Stage : int { Idle = 0, Attack, Decay, Sustain, Release };

    void setSampleRate(double sr) noexcept { sampleRate_ = (sr > 0.0) ? sr : 48000.0; }
    void setAttack (float sec) noexcept { attack_  = std::max(0.0005f, sec); }
    void setDecay  (float sec) noexcept { decay_   = std::max(0.0005f, sec); }
    void setSustain(float lvl) noexcept { sustain_ = std::clamp(lvl, 0.0f, 1.0f); }
    void setRelease(float sec) noexcept { release_ = std::max(0.0005f, sec); }

    void noteOn()  noexcept { stage_ = Stage::Attack; }
    void noteOff() noexcept { stage_ = Stage::Release; relStart_ = value_; }
    // Cut to silence: the next noteOn() starts its attack from zero.
    void reset()   noexcept { stage_ = Stage::Idle; value_ = 0.0f; relStart_ = 0.0f; }

    bool  isIdle() const noexcept { return stage_ == Stage::Idle; }
    float value() const noexcept  { return value_; }
    Stage stage() const noexcept  { return stage_; }

    float tick() noexcept {
        switch (stage_) {
            case Stage::Attack: {
                const float step = 1.0f / static_cast<float>(sampleRate_ * static_cast<double>(attack_));
                value_ += step;
                if (value_ >= 1.0f) { value_ = 1.0f; stage_ = Stage::Decay; }
                break;
            }
            case Stage::Decay: {
                const float step = (1.0f - sustain_) / static_cast<float>(sampleRate_ * static_cast<double>(decay_));
                value_ -= step;
                if (value_ <= sustain_) { value_ = sustain_; stage_ = Stage::Sustain; }
                break;
            }
            case Stage::Sustain:
                value_ = sustain_;
                break;
            case Stage::Release: {
                const float step = relStart_ / static_cast<float>(sampleRate_ * static_cast<double>(release_));
                value_ -= step;
                if (value_ <= 0.0f) { value_ = 0.0f; stage_ = Stage::Idle; }
                break;
            }
            case Stage::Idle:
                value_ = 0.0f;
                break;
        }
        return value_;
    }

private:
    double sampleRate_ = 48000.0;
    float  attack_  = 0.01f;
    float  decay_   = 0.10f;
    float  sustain_ = 0.80f;
    float  release_ = 0.20f;
    float  value_    = 0.0f;
    float  relStart_ = 0.0f;
    Stage  stage_    = Stage::Idle;
};

} // namespace hem::dsp
