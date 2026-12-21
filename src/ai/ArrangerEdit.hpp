#pragma once

#include "ai/MiniJson.hpp"
#include "midi/MidiNote.hpp"
#include "midi/PatternForge.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hem::ai {

// ---- AI Arranger: what the AI is allowed to change -------------------------
//
// The arranger edits two things only: the piano roll's notes and the Beat
// Forge's 32 steps on its five lanes. Everything the AI sends goes through
// parseArrangeEdit(), which is the firewall between a language model and
// the engine: it never trusts a field, clamps every number into the range
// the engine can play, drops what cannot be repaired, and reports each
// repair as a warning. A reply that cannot be read at all is rejected and
// nothing changes.

// Limits the firewall enforces (one place, so a change is one edit).
struct ArrangeLimits {
    static constexpr std::int32_t kTicksPerBar   = 4 * hem::midi::kTicksPerQuarter; // 1920, 4/4
    static constexpr std::int32_t kMaxBars       = 8;                                // the roll loops 2..8 bars
    static constexpr std::int32_t kMaxTicks      = kMaxBars * kTicksPerBar;          // 15360
    static constexpr std::int32_t kMinNoteTicks  = 30;                               // 1/64 note
    static constexpr std::size_t  kMaxNotes      = 512;
    static constexpr int          kMinPitch      = 0;
    static constexpr int          kMaxPitch      = 127;
    static constexpr int          kMinVelocity   = 1;
    static constexpr int          kMaxVelocity   = 127;
    static constexpr std::size_t  kMaxReplyChars = 600;
};

// The part of the project the arranger can see and change.
struct ArrangeState {
    std::vector<hem::midi::Note> roll;
    hem::midi::BeatPattern       beat;
};

bool sameNotes(const std::vector<hem::midi::Note>& a, const std::vector<hem::midi::Note>& b) noexcept;
bool sameBeat(const hem::midi::BeatPattern& a, const hem::midi::BeatPattern& b) noexcept;
bool sameState(const ArrangeState& a, const ArrangeState& b) noexcept;

enum class RollAction { Keep, Replace, Add, Clear };

struct LaneEdit {
    bool                                     present = false;     // lane named in the reply
    std::array<bool, hem::midi::kStepCount>  on{};
    std::array<std::uint8_t, hem::midi::kStepCount> velocity{};
};

// A checked, safe edit. Every number in here is already inside the limits.
struct ArrangeEdit {
    std::string                    reply;              // the AI's short note to the producer
    RollAction                     rollAction = RollAction::Keep;
    std::vector<hem::midi::Note>   notes;              // for Replace / Add
    bool                           beatReplace = false;
    std::array<LaneEdit, hem::midi::kDrumLanes> lanes{};
    std::vector<std::string>       warnings;           // every repair made
    bool changesSomething() const noexcept;
};

struct EditParse {
    bool        ok = false;
    ArrangeEdit edit;
    std::string error;           // why the whole reply was rejected
};

// Lane names the AI uses, in DrumLane order: "808", "hats", "banjo",
// "slide", "fiddle". A few spellings are accepted (see laneFromName).
std::string_view laneKey(hem::midi::DrumLane lane) noexcept;
std::optional<hem::midi::DrumLane> laneFromName(std::string_view name) noexcept;

// Read the AI's reply text. Tolerates what small models often wrap
// around JSON (a <think>...</think> block, ``` fences, a sentence before
// the first '{'), then applies the firewall.
EditParse parseArrangeEdit(std::string_view replyText);

// The same firewall on an already-parsed JSON value.
EditParse checkArrangeEdit(const json::Value& root);

// Build the new state. Never fails: the edit is already checked.
ArrangeState applyArrangeEdit(const ArrangeState& before, const ArrangeEdit& edit);

// One line for the producer: what the edit changes.
std::string describeChange(const ArrangeState& before, const ArrangeState& after);

// The current state as compact JSON for the AI to read.
std::string stateToJson(const ArrangeState& s);

// Pull the JSON object out of a model reply (see parseArrangeEdit).
std::string extractJsonObject(std::string_view replyText);

} // namespace hem::ai
