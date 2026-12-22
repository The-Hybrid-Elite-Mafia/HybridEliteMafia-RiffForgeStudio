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
    tail_.setSampleRate(sr_);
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
        satMakeup_ = driveMakeup(static_cast<double>(satDrive_), 0.1);
    }
}

int KeyboardSynth::pickOldVoice() const noexcept {
    for (int i = 0; i < kOldVoices; ++i)
        if (!voices_[static_cast<std::size_t>(i)].active()) return i;
    for (int i = 0; i < kOldVoices; ++i)
        if (!voices_[static_cast<std::size_t>(i)].held) return i;
    return 0;
}

// The same note again is the same string (or 808) struck again. Otherwise a
// free voice; with none free, the one let go of longest ago.
int KeyboardSynth::pickVoice(int midiNote) const noexcept {
    int  best = 0;
    auto rank = [](const Voice& v) { return !v.active() ? 0 : (v.held ? 2 : 1); };
    for (int i = 0; i < kMaxVoices; ++i) {
        const Voice& v = voices_[static_cast<std::size_t>(i)];
        if (p_.mode != 1 && v.active() && v.note == midiNote && v.mode == p_.mode) return i;
        const Voice& b = voices_[static_cast<std::size_t>(best)];
        if (rank(v) < rank(b) || (rank(v) == rank(b) && rank(v) > 0 && v.startedAt < b.startedAt)) best = i;
    }
    return best;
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
    const float ring = std::max(0.0f, p_.mode == 2 ? p_.subRing : p_.stringRing);
    const int idx = ring > 0.0f ? pickVoice(midiNote) : pickOldVoice();
    Voice& v = voices_[static_cast<std::size_t>(idx)];
    if (ring > 0.0f && v.active()) tail_.start(v.last + (tail_.active() ? tail_.next() : 0.0f));
    v.startedAt = now_;
    v.last      = 0.0f;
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
            v.sub.trigger(v.targetHz, p_.subWeight, p_.harmonicDrive, p_.pitchEnvelope, velocity, ring);
            v.sub.setPitch(v.curHz);
            break;
        default:
            v.ks.pluck(v.targetHz, p_.harmonicDrive, p_.pickPosition, tension,
                       velocity, p_.exciterType, p_.fretBuzz, ring, p_.harmonicDrive);
            break;
    }
}

void KeyboardSynth::noteOff(int midiNote) noexcept {
    for (auto& v : voices_) {
        if (v.held && v.note == midiNote) {
            v.held = false;
            if (v.mode == 1) v.bow.release();  // a pluck rings out
            if (v.mode == 2) v.sub.release();
        }
    }
}

void KeyboardSynth::allNotesOff() noexcept {
    for (auto& v : voices_) {
        v.ks.stop(); v.bow.stop(); v.sub.stop();
        v.held = false;
        v.note = -1;
        v.last = 0.0f;
    }
    tail_.start(0.0f);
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
                v.last = v.bow.process();
                break;
            case 2:
                if (hz != v.lastSetHz) { v.sub.setPitch(hz); v.lastSetHz = hz; }
                v.last = v.sub.process();
                break;
            default:
                if (hz != v.lastSetHz) {
                    // Exactly 1 when nothing bends, so a plain note stays
                    // bit-identical to the unbent string.
                    v.ks.setPitchRatio(hz == v.startHz ? 1.0f : hz / v.startHz);
                    v.lastSetHz = hz;
                }
                v.last = v.ks.process();
                break;
        }
        sum += v.last;
    }
    if (tail_.active()) sum += tail_.next();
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
