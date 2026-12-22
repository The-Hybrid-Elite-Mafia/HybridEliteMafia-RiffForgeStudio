#pragma once

#include "midi/MidiNote.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/Renderer.hpp"

#include <cstdint>
#include <vector>

namespace hem::ui {

class EngineGlue;
class ParamBus;

// Tab 4's piano-roll grid: drawing and mouse editing. The grid sits in the
// "POLYPHONIC PIANO ROLL" panel of the Beat & Piano Roll plate, left of
// the roll tool buttons, and shows two octaves at a time (the scroll wheel
// moves it by an octave) across the whole roll loop in 1/16 columns.
class PianoRollEditor {
public:
    // Inside the PIANO ROLL EDITOR window of the Beat & Piano Roll plate
    // (96,644 .. 1680,915): key column, 24 rows, velocity lane below.
    static constexpr int kKeyColX = 104;
    static constexpr int kGridX   = 150;
    static constexpr int kGridY   = 652;
    static constexpr int kGridW   = 1520;
    static constexpr int kRows    = 24;
    static constexpr int kRowH    = 9;    // 24 rows end above the plate's VELOCITY / CC LANES label
    static constexpr int kGridH   = kRows * kRowH;
    static constexpr int kStepTicks = hem::midi::kTicksPerQuarter / 4;   // 1/16

    static Rect gridRect() noexcept { return {kGridX, kGridY, kGridW, kGridH}; }
    static bool inGrid(double x, double y) noexcept {
        return x >= kGridX && x < kGridX + kGridW && y >= kGridY && y < kGridY + kGridH;
    }

    int  lowPitch() const noexcept { return lowPitch_; }
    void setLowPitch(int p) noexcept { lowPitch_ = p < 0 ? 0 : (p > 127 - kRows ? 127 - kRows : p); }

    // Mouse on the grid, canvas pixels. The tool comes from Piano_Tool:
    //   DRAW  click an empty cell = new 1/16 note; drag right = longer.
    //         Click on a note and drag = change its length.
    //   ERASE click or drag over notes = remove them.
    //   CHORD click = a three-note chord of the session key on that cell.
    // With SNAP off, notes start and end where the mouse is, not on 1/16s.
    // Returns true when the press landed on the grid (and was used).
    bool press(EngineGlue& glue, const ParamBus& bus, double x, double y);
    void move(EngineGlue& glue, double x, double y);
    void release() noexcept { dragNote_ = -1; erasing_ = false; }
    // Scroll wheel over the grid: an octave per notch.
    void wheel(double notches) noexcept { setLowPitch(lowPitch_ + (notches > 0 ? 12 : -12)); }

    // Grid cell under a canvas point.
    int pitchAt(double y) const noexcept;
    int stepAt(double x, int loopTicks) const noexcept;
    // Canvas x of a tick.
    static double xOfTick(double tick, int loopTicks) noexcept {
        return kGridX + tick / static_cast<double>(loopTicks) * kGridW;
    }

    // Draw the grid, the notes and the playhead on top of the tab's list.
    // With a renderer, every C key is labelled (C3, C4 ...) and the octave
    // scroll hint is shown.
    void appendDrawOps(const std::vector<hem::midi::Note>& notes, int loopTicks,
                       double playheadTick, std::vector<DrawOp>& out,
                       const Renderer* rd = nullptr) const;

private:
    int  noteAt(const std::vector<hem::midi::Note>& notes, int pitch, int tick) const noexcept;
    static int tickAt(double x, int loopTicks) noexcept;   // exact, no grid
    // The note under the mouse, or else the one in its 1/16 cell.
    int  noteUnder(const std::vector<hem::midi::Note>& notes, double x, double y, int loopTicks) const noexcept;

    int  lowPitch_  = 48;      // C3 at the bottom row
    int  dragNote_  = -1;      // note being lengthened
    bool erasing_   = false;
    bool free_      = false;   // SNAP was off at the press
};

} // namespace hem::ui
