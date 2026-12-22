#pragma once

// The plucked string, the 808 and the keyboard synth exactly as RiffForge
// Studio 0.1.3 had them (commit 48e1651, src/dsp), frozen. Songs saved by
// 0.1.3 must keep this sound: tests/gates_sound.cpp plays today's voices in
// old-song mode against these, sample for sample. Never "fix" this file.

#include "dsp/Biquad.hpp"
#include "dsp/PhysicalModels.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <random>
#include <vector>

namespace hem::v013 {

using hem::dsp::Biquad;
using hem::dsp::BiquadMode;
using hem::dsp::BowedString;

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
    int                silentRun_    = 0;
    bool               active_       = false;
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

struct ForgeParams {
    float stringTension = 0.5f;
    float pickPosition  = 0.5f;
    float bodyResonance = 0.5f;
    float subWeight     = 0.7f;
    float harmonicDrive = 0.3f;
    float pitchEnvelope = 0.5f;
    float exciterType   = 0.0f;
    float fretBuzz      = 0.0f;
    float subSaturation = 0.0f;
    float glideTime     = 0.0f;
    float woodDamping   = 0.5f;
    int   mode          = 0;   // 0 plucked string, 1 bowed fiddle, 2 808 sub
    float pitchBend     = 0.0f;  // pitch wheel -1..+1 = -2..+2 semitones, live
    float modWheel      = 0.0f;  // mod wheel 0..1: vibrato depth (0..+-50 cents, 5.5 Hz), live
};

class KeyboardSynth {
public:
    static constexpr int kMaxVoices = 6;

    // Allocates the voices' delay lines. Call during setup, not on audio.
    void setSampleRate(double sr);

    // Audio thread, once per block: copy the current knob values in.
    void setParams(const ForgeParams& p) noexcept;

    // Audio thread: start/stop a note. `midiNote` is the final pitch.
    void noteOn(int midiNote, float velocity) noexcept;
    void noteOff(int midiNote) noexcept;
    void allNotesOff() noexcept;

    // Audio thread, per sample: summed mono output of every active voice,
    // through the body resonator and saturation stages.
    float process() noexcept;

    bool anyActive() const noexcept;

    static float midiToHz(int midiNote) noexcept;

private:
    struct Voice {
        KarplusStrong ks{};
        BowedString   bow{};
        Sub808        sub{};
        int           note    = -1;
        int           mode    = 0;
        bool          held    = false;
        float         curHz   = 0.0f;
        float         targetHz = 0.0f;
        float         startHz = 0.0f;   // the pitch the string was plucked at
        float         lastSetHz = 0.0f; // last pitch sent to the model
        bool          active() const noexcept { return ks.active() || bow.active() || sub.active(); }
    };

    int  pickVoice() noexcept;
    void recomputeBody() noexcept;

    double                         sr_ = 48000.0;
    std::array<Voice, kMaxVoices>  voices_{};
    ForgeParams                    p_{};
    Biquad                         body_{};
    float                          glideCoeff_ = 0.0f;   // per-sample slew
    float                          lastHz_     = 55.0f;
    bool                           havePrev_   = false;  // a note was played before (something to glide from)
    std::uint64_t                  now_        = 0;      // samples processed (note timing)
    std::uint64_t                  lastOnAt_   = 0;      // when the last note started
    float                          satDrive_   = 1.0f;   // Saturation: pre-gain into tanh
    float                          satMakeup_  = 1.0f;   // and the level make-up after it
    float                          lastSat_    = 0.0f;
    bool                           bodyDirty_  = true;
    double                         vibPhase_   = 0.0;   // vibrato LFO, 0..1
};

// ---- KarplusStrong --------------------------------------------------------

inline KarplusStrong::KarplusStrong() { reserveLines(); }

inline void KarplusStrong::setSampleRate(double sr) {
    sampleRate_ = (sr > 0.0) ? sr : 48000.0;
    reserveLines();
}

inline void KarplusStrong::reserveLines() {
    const auto maxLen = static_cast<std::size_t>(
        std::ceil(sampleRate_ / static_cast<double>(kMinPitchHz)
                  * static_cast<double>(kMaxTension))) + 4;
    line_.assign(maxLen, 0.0f);
    seed_.reserve(maxLen);
}

inline void KarplusStrong::pluck(float pitchHz, float brightness, float pickPosition, float tension,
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
    silentRun_ = 0;
    active_    = true;
}

inline void KarplusStrong::setPitchRatio(float ratio) noexcept {
    if (period_ == 0) return;
    const double r = std::clamp(static_cast<double>(ratio), 0.25, 4.0);
    const double maxDelay = static_cast<double>(line_.size() - 2);
    delay_ = std::clamp(exactPeriod_ / r, 2.0, maxDelay);
}

inline float KarplusStrong::process() noexcept {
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

inline void Sub808::trigger(float pitchHz, float subWeight, float drive, float pitchEnvAmount,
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

inline float Sub808::process() noexcept {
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

inline float KeyboardSynth::midiToHz(int midiNote) noexcept {
    return 440.0f * std::pow(2.0f, static_cast<float>(midiNote - 69) / 12.0f);
}

inline void KeyboardSynth::setSampleRate(double sr) {
    sr_ = (sr > 0.0) ? sr : 48000.0;
    for (auto& v : voices_) {
        v.ks.setSampleRate(sr_);
        v.bow.setSampleRate(sr_);
        v.sub.setSampleRate(sr_);
    }
    body_.setSampleRate(sr_);
    bodyDirty_ = true;
    recomputeBody();
}

inline void KeyboardSynth::recomputeBody() noexcept {
    // Body resonator: a resonant peak whose centre and strength both track
    // "body resonance" (at 0 the body is flat -- no colour), and whose
    // sharpness tracks the inverse of "wood damping" (a damped body rings
    // less, so its peak is broad).
    const float res  = std::clamp(p_.bodyResonance, 0.0f, 1.0f);
    const float freq = 200.0f + 1000.0f * res;
    const float q    = 0.5f + (1.0f - std::clamp(p_.woodDamping, 0.0f, 1.0f)) * 6.0f;
    body_.set(BiquadMode::Peak, freq, q, 12.0f * res);
    bodyDirty_ = false;
}

inline void KeyboardSynth::setParams(const ForgeParams& p) noexcept {
    const bool bodyChanged = (p.bodyResonance != p_.bodyResonance) ||
                             (p.woodDamping   != p_.woodDamping);
    p_ = p;
    // Portamento coefficient: glideTime 0 means instant (coeff 1), up to a
    // ~0.5 s slew at full. One-pole step toward the target per sample.
    const float glideSec = std::clamp(p_.glideTime, 0.0f, 1.0f) * 0.5f;
    glideCoeff_ = (glideSec < 1.0e-4f)
                ? 1.0f
                : 1.0f - std::exp(-1.0f / (glideSec * static_cast<float>(sr_)));
    if (bodyChanged || bodyDirty_) recomputeBody();
    // Saturation: drive into tanh, then make the level back up so the knob
    // adds harmonics instead of just turning the sound up. The make-up is
    // set so a -20 dBFS sine keeps its loudness (RMS) at any setting.
    const float sat = std::clamp(p_.subSaturation, 0.0f, 1.0f);
    if (sat != lastSat_) {
        lastSat_  = sat;
        satDrive_ = 1.0f + 29.0f * sat;
        constexpr int kSteps = 64;
        constexpr double kRef = 0.1;
        double eIn = 0.0, eOut = 0.0;
        for (int i = 0; i < kSteps; ++i) {
            const double x = kRef * std::sin(2.0 * 3.14159265358979 * (i + 0.5) / kSteps);
            const double y = std::tanh(x * static_cast<double>(satDrive_)) / static_cast<double>(satDrive_);
            eIn += x * x; eOut += y * y;
        }
        satMakeup_ = static_cast<float>(std::sqrt(eIn / std::max(eOut, 1e-30)));
    }
}

inline int KeyboardSynth::pickVoice() noexcept {
    for (int i = 0; i < kMaxVoices; ++i)
        if (!voices_[static_cast<std::size_t>(i)].active()) return i;
    for (int i = 0; i < kMaxVoices; ++i)
        if (!voices_[static_cast<std::size_t>(i)].held) return i;
    return 0;
}

inline void KeyboardSynth::noteOn(int midiNote, float velocity) noexcept {
    velocity = std::clamp(velocity, 0.0f, 1.0f);
    // Glide is for one line played note after note: legato = a new note
    // while ONE other key is still down (even if its plucked string has
    // already died away), pressed a moment (60 ms+) after it. Notes of a
    // chord or a strum start together and never swoop from each other.
    int held = 0;
    for (const auto& o : voices_) held += o.held ? 1 : 0;
    const bool chordNote = havePrev_ && (now_ - lastOnAt_) < static_cast<std::uint64_t>(0.06 * sr_);
    const bool legato = held == 1 && !chordNote;
    lastOnAt_ = now_;
    const int idx = pickVoice();
    Voice& v = voices_[static_cast<std::size_t>(idx)];
    v.ks.stop(); v.bow.stop(); v.sub.stop();
    v.note     = midiNote;
    v.mode     = p_.mode;
    v.held     = true;
    v.targetHz = midiToHz(midiNote);
    // The 808 always slides from the last note; string and fiddle only
    // when this key is pressed while another is still held.
    // Glide needs a note to come from: the very first note starts in place.
    const bool slide = havePrev_ && !chordNote && glideCoeff_ < 1.0f && (p_.mode == 2 || legato);
    havePrev_ = true;
    v.curHz    = slide ? lastHz_ : v.targetHz;
    v.startHz  = v.targetHz;
    v.lastSetHz = 0.0f;
    lastHz_    = v.targetHz;

    // String tension tunes the string like a real one: tighter = higher.
    // At the default (0.5) the key plays in tune; the knob's ends are a
    // half octave either way.
    const float tension = std::exp2(0.5f - std::clamp(p_.stringTension, 0.0f, 1.0f));
    switch (p_.mode) {
        case 1:
            v.bow.bow(v.targetHz, std::clamp(p_.stringTension, 0.0f, 1.0f), 0.5f, velocity);
            break;
        case 2:
            v.sub.trigger(v.targetHz, p_.subWeight, p_.harmonicDrive, p_.pitchEnvelope, velocity);
            v.sub.setPitch(v.curHz);
            break;
        default:
            v.ks.pluck(v.targetHz, p_.harmonicDrive, p_.pickPosition, tension,
                       velocity, p_.exciterType, p_.fretBuzz);
            break;
    }
}

inline void KeyboardSynth::noteOff(int midiNote) noexcept {
    for (auto& v : voices_) {
        if (v.held && v.note == midiNote) {
            v.held = false;
            if (v.mode == 1) v.bow.release();  // plucks and 808s ring out
        }
    }
}

inline void KeyboardSynth::allNotesOff() noexcept {
    for (auto& v : voices_) {
        v.ks.stop(); v.bow.stop(); v.sub.stop();
        v.held = false;
        v.note = -1;
    }
}

inline float KeyboardSynth::process() noexcept {
    ++now_;
    // Live pitch: wheel (+-2 semitones) plus mod-wheel vibrato.
    float mult = 1.0f;
    const float bend = std::clamp(p_.pitchBend, -1.0f, 1.0f) * 2.0f;
    const float vibDepth = std::clamp(p_.modWheel, 0.0f, 1.0f) * 0.5f;
    if (vibDepth > 0.0f) {
        vibPhase_ += 5.5 / sr_;
        if (vibPhase_ >= 1.0) vibPhase_ -= 1.0;
    }
    if (bend != 0.0f || vibDepth > 0.0f) {
        const float vib = vibDepth * static_cast<float>(std::sin(2.0 * 3.14159265358979 * vibPhase_));
        mult = std::exp2((bend + vib) / 12.0f);
    }

    float sum = 0.0f;
    for (auto& v : voices_) {
        if (!v.active()) continue;
        if (glideCoeff_ < 1.0f && std::fabs(v.targetHz - v.curHz) > 1.0e-3f)
            v.curHz += (v.targetHz - v.curHz) * glideCoeff_;
        else
            v.curHz = v.targetHz;
        const float hz = v.curHz * mult;
        switch (v.mode) {
            case 1:
                if (hz != v.lastSetHz) { v.bow.setPitch(hz); v.lastSetHz = hz; }
                sum += v.bow.process();
                break;
            case 2:
                if (hz != v.lastSetHz) { v.sub.setPitch(hz); v.lastSetHz = hz; }
                sum += v.sub.process();
                break;
            default:
                if (hz != v.lastSetHz) {
                    // Exactly 1 when nothing bends, so a plain note stays
                    // bit-identical to the unbent string.
                    v.ks.setPitchRatio(hz == v.startHz ? 1.0f : hz / v.startHz);
                    v.lastSetHz = hz;
                }
                sum += v.ks.process();
                break;
        }
    }
    sum *= 0.5f;   // polyphony headroom

    // Output saturation (the 808 "sub saturation" drive): a soft blend so
    // sat == 0 is the clean sum bit for bit.
    const float sat = std::clamp(p_.subSaturation, 0.0f, 1.0f);
    if (sat > 0.0f) {
        const float driven = std::tanh(sum * satDrive_) / satDrive_ * satMakeup_;
        sum = (1.0f - sat) * sum + sat * driven;
    }

    return body_.process(sum);
}

inline bool KeyboardSynth::anyActive() const noexcept {
    for (const auto& v : voices_)
        if (v.active()) return true;
    return false;
}

} // namespace hem::v013
