#pragma once

// Fills a FaceState (what the faceplate shows besides its controls) from
// the running engine, once per UI frame. Waveform peaks are computed once
// per clip and kept; meters fall back smoothly between audio blocks.
// UI thread only.

#include "ui/FaceOverlay.hpp"

#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace hem::ui {

class EngineGlue;
class ParamBus;

class FaceFeed {
public:
    // `dt`: seconds since the last update (meter fall-back).
    void update(EngineGlue& glue, const ParamBus& bus, Tab tab, double dt);
    const FaceState& state() const noexcept { return s_; }
    FaceState&       state()       noexcept { return s_; }

    // Arrange timeline view: scroll by whole bars (mouse wheel over the
    // lanes) and zoom (the two square buttons: fewer / more bars shown).
    // While the song plays the view pages along with the playhead.
    void scrollBars(int bars) noexcept;
    void zoom(int dir) noexcept;          // -1 zoom out (more bars), +1 in
    // Six tracks fit: scroll by whole rows, or to where a row can be seen.
    void scrollTracks(int rows, int numTracks) noexcept;
    void showTrack(int row, int numTracks) noexcept;

private:
    const std::vector<float>& peaksOf(const std::vector<float>& mono, std::size_t offset,
                                      std::size_t length, int bins);

    FaceState s_;
    std::map<std::tuple<const void*, std::size_t, std::size_t, int>, std::vector<float>> peakCache_;
};

// "D3 (146.8 Hz)" for a frequency.
std::string noteName(float hz);

} // namespace hem::ui
