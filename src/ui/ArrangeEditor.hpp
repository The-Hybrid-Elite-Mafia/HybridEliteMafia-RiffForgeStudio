#pragma once

// Mouse and key editing on the Arrange page: canvas coordinates in, song
// edits out. No window-system types, so tests drive it the way the mouse does.
//
//   drag a clip          move it, in time and onto other tracks
//   drag its side edge   trim
//   drag an orange grip  fade in / fade out (on the clip that is selected)
//   S                    split the clip under the mouse; with the mouse
//                        elsewhere, the selected clip at the playhead
//   Delete               the selected clip, or the track whose name was clicked
//   UNDO REDO SPLIT DELETE on the bottom rail do what the keys do; SPLIT cuts
//                        the selected clip at the playhead
//
// With SNAP on, moves, trims and splits land on the grid. UI thread only.

#include "daw/Clip.hpp"
#include "ui/FaceOverlay.hpp"

#include <cstdint>
#include <string>

namespace hem::ui {

class EngineGlue;
class ParamBus;

class ArrangeEditor {
public:
    enum class Part { None, Body, Start, End, FadeIn, FadeOut };
    struct Hit { std::uint64_t clip = 0; Part part = Part::None; };

    // Left button. press() returns true if it took the click.
    bool press(EngineGlue& glue, ParamBus& bus, const FaceState& view, double x, double y);
    void move(EngineGlue& glue, ParamBus& bus, const FaceState& view, double x, double y);
    void release(EngineGlue& glue, ParamBus& bus);
    bool dragging() const noexcept { return part_ != Part::None; }

    // What a press at this point would take hold of.
    Hit  hitTest(const EngineGlue& glue, const ParamBus& bus, const FaceState& view, double x, double y) const;

    // Keys. Each returns a status line.
    std::string split(EngineGlue& glue, ParamBus& bus, const FaceState& view, double x, double y);
    std::string remove(EngineGlue& glue, ParamBus& bus);

    // The bottom rail's four buttons: does what was pressed and returns a
    // status line, empty when none was.
    std::string buttons(EngineGlue& glue, ParamBus& bus);

    // A track name was clicked: Delete now means that track.
    void pickTrack() noexcept { clip_ = 0; trackPicked_ = true; }
    void clearSelection() noexcept { clip_ = 0; trackPicked_ = false; }
    std::uint64_t selectedClip() const noexcept { return clip_; }

    // Where files dropped at this point go: song position (on the grid with
    // SNAP on) and row; row -1 when the point is not on the lanes.
    struct Spot { int row = -1; std::int64_t start = 0; };
    static Spot spotAt(const EngineGlue& glue, const ParamBus& bus, const FaceState& view, double x, double y);

    // Song sample under a canvas x, and back.
    static double sampleAt(const EngineGlue& glue, const ParamBus& bus, const FaceState& view, double x);
    static double xOf(const EngineGlue& glue, const ParamBus& bus, const FaceState& view, double sample);

private:
    std::uint64_t clip_ = 0;             // selected
    bool          trackPicked_ = false;
    Part          part_ = Part::None;    // being dragged
    bool          moved_ = false;        // the drag has left the spot it started on
    double        downX_ = 0.0, downY_ = 0.0;
    int           downRow_ = 0;
    hem::ClipPlacement from_{};          // the clip as it was at the press
};

} // namespace hem::ui
