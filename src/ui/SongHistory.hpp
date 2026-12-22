#pragma once

// Undo and redo.
//
// A step is the whole song as it was: tracks, clips, piano-roll notes and the
// SNAP switch (the recordings themselves are shared, not copied). Steps are
// not announced: capture() notices that the song changed since the last look,
// so every way of changing it is covered, buttons and imports included. Riff
// Lab re-rendering the riff is not an edit and is passed over (absorb()).
//
// Also takes tracks away and brings them back while the song plays. A deleted
// track's mixer channel stays as it is until its last sound is gone; then its
// knobs and plugins are put aside with the track, and the channel is clean
// for the next one. Undo puts all of it back, the same plugins included.
//
// UI thread only.

#include "daw/Timeline.hpp"
#include "midi/MidiFile.hpp"
#include "ui/ControlManifest.hpp"
#include "vst/InsertChain.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace hem::ui {

class EngineGlue;
class ParamBus;

class SongHistory {
public:
    static constexpr std::size_t kMaxSteps = 200;

    // Once per UI frame: clears channels of deleted tracks that have gone
    // quiet, then capture().
    void update(EngineGlue& glue, ParamBus& bus);
    // If the song changed, what it was becomes an undo step.
    void capture(EngineGlue& glue, ParamBus& bus);
    // The song changed, but not by an edit: no step.
    void absorb(EngineGlue& glue, ParamBus& bus);
    // While the mouse drags something the song changes with every move; all
    // of it is one step, taken when the drag ends.
    void beginDrag() noexcept { dragging_ = true; }
    void endDrag() noexcept   { dragging_ = false; }
    bool dragging() const noexcept { return dragging_; }

    // Return a status line that says what was undone or redone.
    std::string undo(EngineGlue& glue, ParamBus& bus);
    std::string redo(EngineGlue& glue, ParamBus& bus);
    std::size_t undoSteps() const noexcept { return undo_.size(); }
    std::size_t redoSteps() const noexcept { return redo_.size(); }

    // Take a track off the song, with its clips, plugins and knobs.
    bool deleteTrack(EngineGlue& glue, ParamBus& bus, int row);

    // A new or opened song: nothing to undo.
    void reset(EngineGlue& glue, ParamBus& bus);
    // Clear the channels of deleted tracks now (before a save).
    void finishClosing(EngineGlue& glue, ParamBus& bus);

private:
    struct Step {
        std::vector<hem::Track>      tracks;
        std::vector<hem::midi::Note> notes;
        bool                         snap = true;
    };
    // What a deleted track had besides its clips.
    struct Shelved {
        std::array<float, static_cast<std::size_t>(MixerField::Count)> knobs{};
        hem::vst::InsertChain::Rack                                    rack;
    };
    struct Closing {
        std::uint64_t                         track = 0;
        int                                   channel = 0;
        std::uint64_t                         framesAt = 0;      // audio time of this stage
        std::chrono::steady_clock::time_point at{};
        bool                                  silent = false;    // second stage: channel muted
    };

    static Step takeStep(const EngineGlue& glue, const ParamBus& bus);
    static bool unchanged(const Step& s, const EngineGlue& glue, const ParamBus& bus);
    static std::string describe(const Step& before, const Step& after);
    void apply(EngineGlue& glue, ParamBus& bus, const Step& s);
    void applyTracks(EngineGlue& glue, ParamBus& bus, std::vector<hem::Track> tracks);
    void shelve(EngineGlue& glue, ParamBus& bus, const Closing& c);
    void unshelve(EngineGlue& glue, ParamBus& bus, std::uint64_t track, int channel);
    static bool recording(const EngineGlue& glue) noexcept;
    void dropUnusedShelves();

    std::vector<Step>                undo_, redo_;
    Step                             now_;
    bool                             started_  = false;
    bool                             dragging_ = false;
    std::vector<Closing>             closing_;
    std::map<std::uint64_t, Shelved> shelf_;    // by track id
};

} // namespace hem::ui
