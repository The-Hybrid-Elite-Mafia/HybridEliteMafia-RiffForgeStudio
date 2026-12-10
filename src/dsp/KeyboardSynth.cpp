#include "dsp/KeyboardSynth.hpp"

#include <algorithm>
#include <cmath>

namespace hem::dsp {

float KeyboardSynth::midiToHz(int midiNote) noexcept {
    return 440.0f * std::pow(2.0f, static_cast<float>(midiNote - 69) / 12.0f);
}

void KeyboardSynth::setSampleRate(double sr) {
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

void KeyboardSynth::recomputeBody() noexcept {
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

void KeyboardSynth::setParams(const ForgeParams& p) noexcept {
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

int KeyboardSynth::pickVoice() noexcept {
    for (int i = 0; i < kMaxVoices; ++i)
        if (!voices_[static_cast<std::size_t>(i)].active()) return i;
    for (int i = 0; i < kMaxVoices; ++i)
        if (!voices_[static_cast<std::size_t>(i)].held) return i;
    return 0;
}

void KeyboardSynth::noteOn(int midiNote, float velocity) noexcept {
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

void KeyboardSynth::noteOff(int midiNote) noexcept {
    for (auto& v : voices_) {
        if (v.held && v.note == midiNote) {
            v.held = false;
            if (v.mode == 1) v.bow.release();  // plucks and 808s ring out
        }
    }
}

void KeyboardSynth::allNotesOff() noexcept {
    for (auto& v : voices_) {
        v.ks.stop(); v.bow.stop(); v.sub.stop();
        v.held = false;
        v.note = -1;
    }
}

float KeyboardSynth::process() noexcept {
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

bool KeyboardSynth::anyActive() const noexcept {
    for (const auto& v : voices_)
        if (v.active()) return true;
    return false;
}

} // namespace hem::dsp
