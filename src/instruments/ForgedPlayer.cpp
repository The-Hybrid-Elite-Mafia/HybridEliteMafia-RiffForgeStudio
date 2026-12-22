#include "instruments/ForgedPlayer.hpp"

#include <algorithm>
#include <cmath>

namespace hem::instruments {

namespace {
// The round-robin takes: tiny tuning and level differences, so a repeated
// note never sounds machine-gunned. Take 0 is the sample as recorded.
constexpr float kRrCents[4] = {0.0f, 4.0f, -4.0f, 8.0f};
constexpr float kRrGain[4]  = {1.0f, 0.94f, 0.97f, 0.91f};
} // namespace

void ForgedPlayer::setSampleRate(double sr) noexcept {
    sr_ = (sr > 0.0) ? sr : 48000.0;
    for (auto& v : voices_) v.env.setSampleRate(sr_);
}

void ForgedPlayer::setPatch(const ForgedPatch* p) noexcept {
    if (p == patch_) return;
    allNotesOff();
    patch_ = p;
}

void ForgedPlayer::noteOn(int midiNote, float velocity01) noexcept {
    if (!hasPatch()) return;
    if (!set_.poly) {
        for (auto& v : voices_) { v.active = false; v.held = false; }
    }
    // A free voice, else the quietest released one, else voice 0.
    Voice* v = nullptr;
    for (auto& c : voices_) if (!c.active) { v = &c; break; }
    if (!v) for (auto& c : voices_) if (!c.held) { v = &c; break; }
    if (!v) v = &voices_[0];

    const int rr = std::clamp(set_.roundRobin, 1, 4);
    const int take = rrCursor_ % rr;
    rrCursor_ = (rrCursor_ + 1) % 4;

    const float vel = std::clamp(velocity01, 0.0f, 1.0f);
    const float vt  = std::clamp(set_.velocityTrack, 0.0f, 1.0f);
    v->gain   = ((1.0f - vt) + vt * vel) * kRrGain[take];
    v->note   = midiNote;
    v->active = true;
    v->held   = true;
    const double noteHz = 440.0 * std::pow(2.0, (midiNote - 69) / 12.0
                                                + static_cast<double>(kRrCents[take]) / 1200.0);
    const auto zones = std::min<std::size_t>(patch_->zones.size(), kMaxZones);
    for (std::size_t z = 0; z < kMaxZones; ++z) {
        v->zoneOn[z] = z < zones && !patch_->zones[z].samples.empty();
        v->phase[z]  = 0.0;
        v->step[z]   = v->zoneOn[z]
            ? noteHz / static_cast<double>(patch_->zones[z].rootHz)
              * static_cast<double>(patch_->sampleRate) / sr_
            : 0.0;
    }
    v->env.setSampleRate(sr_);
    v->env.setAttack(set_.attack);
    v->env.setDecay(set_.decay);
    v->env.setSustain(set_.sustain);
    v->env.setRelease(set_.release);
    v->env.noteOn();
}

void ForgedPlayer::noteOff(int midiNote) noexcept {
    for (auto& v : voices_) {
        if (v.active && v.held && v.note == midiNote) {
            v.held = false;
            v.env.setRelease(set_.release);
            v.env.noteOff();
        }
    }
}

void ForgedPlayer::allNotesOff() noexcept {
    for (auto& v : voices_) { v.active = false; v.held = false; v.note = -1; v.env.reset(); }
    rrCursor_ = 0;   // PLAY from the top always plays the same takes
}

bool ForgedPlayer::anyActive() const noexcept {
    for (const auto& v : voices_) if (v.active) return true;
    return false;
}

float ForgedPlayer::process() noexcept {
    if (!patch_) return 0.0f;
    float sum = 0.0f;
    for (auto& v : voices_) {
        if (!v.active) continue;
        float s = 0.0f;
        bool anyZone = false;
        for (std::size_t z = 0; z < kMaxZones; ++z) {
            if (!v.zoneOn[z]) continue;
            const ForgedZone& Z = patch_->zones[z];
            const auto len = static_cast<double>(Z.samples.size());
            double& ph = v.phase[z];
            if (Z.loop && Z.loopEnd > Z.loopStart && ph >= static_cast<double>(Z.loopEnd)) {
                const double ll = static_cast<double>(Z.loopEnd - Z.loopStart);
                ph = static_cast<double>(Z.loopStart) + std::fmod(ph - static_cast<double>(Z.loopStart), ll);
            }
            if (ph >= len - 1.0) { v.zoneOn[z] = false; continue; }
            const auto i0 = static_cast<std::size_t>(ph);
            const float fr = static_cast<float>(ph - static_cast<double>(i0));
            s += Z.samples[i0] + fr * (Z.samples[i0 + 1] - Z.samples[i0]);
            ph += v.step[z];
            anyZone = true;
        }
        const float e = v.env.tick();
        sum += s * e * v.gain;
        if (!anyZone || v.env.isIdle()) { v.active = false; v.held = false; }
    }
    return sum;
}

} // namespace hem::instruments
