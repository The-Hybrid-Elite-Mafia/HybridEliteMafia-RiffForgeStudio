#pragma once

#include "midi/MidiNote.hpp"

#include <array>
#include <cstdint>
#include <random>
#include <string_view>
#include <vector>

namespace hem::midi {

// ---- 32-step Beat Forge ---------------------------------------------------
// Five dedicated percussion lanes exactly as locked in the Tab 4 spec.
enum class DrumLane : int {
    Deep808Sub     = 0, // 01 DEEP 808 SUB
    TrapHiHats     = 1, // 02 TRAP HI-HATS
    BanjoRoll      = 2, // 03 BANJO ROLL
    SlideGtrPerc   = 3, // 04 SLIDE GTR PERC
    FiddleChop     = 4, // 05 FIDDLE CHOP
    Count          = 5
};

inline constexpr int kDrumLanes = static_cast<int>(DrumLane::Count);
inline constexpr int kStepCount = 32;

struct Step {
    bool          on         = false;
    std::uint8_t  velocity   = 100;
    std::uint8_t  probability = 100;  // 0-100%
    std::uint8_t  roll       = 0;     // flam/roll multiplier (0 = none)
};

struct DrumRow {
    DrumLane      lane = DrumLane::Deep808Sub;
    std::string_view name;
    std::uint8_t  midiNote = 36;
    bool          muted = false;
    bool          solo  = false;
    std::array<Step, kStepCount> steps{};
};

class BeatPattern {
public:
    BeatPattern();

    void clear() noexcept;

    DrumRow&       row(DrumLane l) noexcept       { return rows_[static_cast<int>(l)]; }
    const DrumRow& row(DrumLane l) const noexcept { return rows_[static_cast<int>(l)]; }

    void setSwing(float swing01) noexcept { swing_ = std::max(0.0f, std::min(0.5f, swing01)); }
    float swing() const noexcept { return swing_; }

    // Render pattern as a flat list of Notes at the given BPM + tick resolution.
    std::vector<Note> renderMidi(double bpm,
                                 std::int16_t ticksPerQuarter = kTicksPerQuarter) const;

private:
    std::array<DrumRow, kDrumLanes> rows_;
    float swing_ = 0.0f;
};

// One-click generator for the HEM Country-Trap beat: syncopated 808s,
// driving hi-hat rolls, banjo rolls, no snare, no piano.
BeatPattern generateCountryTrapPattern(std::uint32_t seed = 0xC0FFEEu);

// ---- Piano roll -----------------------------------------------------------

class PianoRoll {
public:
    void addNote(const Note& n) { notes_.push_back(n); }
    const std::vector<Note>& notes() const noexcept { return notes_; }
    std::vector<Note>&       notes()       noexcept { return notes_; }
    void clear() noexcept { notes_.clear(); }

    // Snap each note's start to the nearest `gridTicks` boundary at the
    // given strength (0 = none, 1 = full).
    void quantize(int gridTicks, float strength) noexcept;

    // Humanize note starts and velocities by small random deltas.
    void humanize(float startJitterTicks, int velocityJitter, std::uint32_t seed = 42);

    // Simple arpeggiator: rebuilds the note list as consecutive arpeggio
    // steps from the given chord (vector of MIDI pitches) at tick stride.
    static std::vector<Note> arpeggiate(const std::vector<std::uint8_t>& chord,
                                        int startTick, int stepTicks, int noteLenTicks,
                                        int cycles, std::uint8_t velocity = 100);

private:
    std::vector<Note> notes_{};
};

// ---- Piano roll playback ---------------------------------------------------

// What the playback engine plays: every note as on/off times in ticks
// within the loop (480 ticks per quarter), after the roll's performance
// controls have been applied.
struct RollEvent {
    double       onTick  = 0.0;
    double       offTick = 0.0;    // may pass loopTicks: wraps to the loop start
    std::uint8_t pitch   = 60;
    float        velocity = 0.8f;  // 0..1
};

struct RollSnapshot {
    std::vector<RollEvent> events;            // sorted by onTick
    std::int32_t           loopTicks = 3840;  // whole bars, 2 to 8
};

// The piano roll's performance controls. None of them edits the notes:
// they shape how the notes are played (non-destructive).
struct RollSettings {
    float quantize    = 1.0f;   // pull note starts to the 1/16 grid (0..1)
    float strum       = 0.0f;   // spread chord notes low-to-high (0..1 = up to 1/10 beat apart)
    float humanize    = 0.0f;   // timing (up to +-1/20 beat) and velocity (up to +-20) wobble
    float swing       = 0.5f;   // 0.5 straight .. 0.75 full swing on the off-beat 1/16s
    bool  useVelocity = true;   // off = every note at full velocity
    bool  arpeggiate  = false;  // chords play as rising 1/16 arpeggios
    bool operator==(const RollSettings&) const = default;
};

RollSnapshot renderRoll(const std::vector<Note>& notes, const RollSettings& s);

// A 2-bar D-minor banjo riff in the HEM country-trap style, ending on a
// D-minor chord (so strum/arp have something to work on). The roll starts
// empty; tests and the harness use this as known content.
std::vector<Note> defaultHemRiff();

} // namespace hem::midi
