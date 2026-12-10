#pragma once

#include "dsp/Adsr.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace hem::instruments {

// One forged sample layer, ready to play: trimmed mono audio, its detected
// root pitch, and a sustain loop.
struct ForgedZone {
    std::vector<float> samples;
    float              rootHz    = 440.0f;
    std::int64_t       loopStart = 0;
    std::int64_t       loopEnd   = 0;     // exclusive; loop only if > loopStart
    bool               loop      = false;
};

// The whole playable instrument: up to 4 stacked layers (all sound
// together on every key, each from its own root). Immutable once built;
// the audio thread reads it through a SnapshotCell.
struct ForgedPatch {
    std::vector<ForgedZone> zones;
    int                     sampleRate = 48000;
    bool empty() const noexcept { return zones.empty(); }
};

// Per-block playing settings (the 1-Note Forger knobs that act live).
struct ForgedSettings {
    float attack   = 0.02f;   // seconds
    float decay    = 0.10f;
    float sustain  = 0.80f;   // level 0..1
    float release  = 0.25f;
    float velocityTrack = 0.5f;   // 0 = every note the same level, 1 = full velocity
    int   roundRobin    = 1;      // 1..4 slightly different takes, cycled per note
    bool  poly          = true;   // false = mono: a new note cuts the last
};

// Real-time sampler for the forged instrument. Allocation-free and
// lock-free: every method is safe on the audio thread. The caller keeps
// the patch alive while voices play it (EngineGlue holds a SnapshotCell
// pin across blocks and calls setPatch() when it changes).
class ForgedPlayer {
public:
    static constexpr int kMaxVoices = 8;
    static constexpr int kMaxZones  = 4;

    void setSampleRate(double sr) noexcept;
    // A different patch stops every voice at once (no stale data played).
    void setPatch(const ForgedPatch* p) noexcept;
    void setSettings(const ForgedSettings& s) noexcept { set_ = s; }

    void noteOn(int midiNote, float velocity01) noexcept;
    void noteOff(int midiNote) noexcept;
    void allNotesOff() noexcept;

    float process() noexcept;
    bool  anyActive() const noexcept;
    bool  hasPatch() const noexcept { return patch_ && !patch_->empty(); }

private:
    struct Voice {
        bool   active = false;
        bool   held   = false;
        int    note   = -1;
        float  gain   = 1.0f;
        std::array<double, kMaxZones> phase{};
        std::array<double, kMaxZones> step{};
        std::array<bool,   kMaxZones> zoneOn{};
        hem::dsp::Adsr env;
    };

    double              sr_ = 48000.0;
    const ForgedPatch*  patch_ = nullptr;
    ForgedSettings      set_{};
    std::array<Voice, kMaxVoices> voices_{};
    int                 rrCursor_ = 0;
};

} // namespace hem::instruments
