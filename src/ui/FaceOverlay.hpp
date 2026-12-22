#pragma once

// The live parts of each faceplate that are not knobs or buttons: page
// tabs, the top readout window (BPM, time, key, grid), VU meters and LED
// ladders, track lanes with clip waveforms, the riff editor waveform,
// insert-slot names, the forger's root-note display, the Beat Forge lane
// names and play position, the ACE-Step lyric script, stem rows and
// progress bar.
//
// FaceState is a plain snapshot the window fills from the engine once per
// frame, so this file has no engine dependencies and draws the same thing
// in tests as on screen.

#include "ui/ControlManifest.hpp"
#include "ui/Renderer.hpp"

#include <array>
#include <string>
#include <vector>

namespace hem::ui {

struct FaceState {
    Tab   tab = Tab::ArrangeRiffLab;

    // Top readout window.
    double bpm = 120.0;
    int    tsNum = 4, tsDen = 4;
    int    bar = 1, beat = 1, tick = 0;
    bool   playing = false, recording = false;

    // Meter levels, linear peak 0..1+ (already smoothed by the caller).
    float masterL = 0.0f, masterR = 0.0f;
    std::array<float, kMixerStrips> strip{};

    // Tab 1
    struct Clip {
        double start = 0.0, end = 0.0;     // 0..1 of the view, cut to it
        std::vector<float> peaks;
        std::uint64_t id = 0;
        double fadeIn = 0.0, fadeOut = 0.0;            // lengths, in views
        bool   headInView = true, tailInView = true;   // its real start / end can be seen
    };
    struct TrackRow { std::string name; std::vector<Clip> clips; };
    std::vector<TrackRow> tracks;
    int    firstTrack = 0;             // first row shown (wheel over the names)
    int    moreTracks = 0;             // tracks that do not fit in the six rows
    std::uint64_t selectedClip = 0;    // drawn with its grips
    int    selectedTrack = 0;
    double playhead = -1.0;            // 0..1 of the view, < 0 = hidden
    int    viewBars = 13;              // bars shown across the lanes
    int    viewStartBar = 0;           // first bar shown (0-based)
    std::vector<float> riffPeaks;      // track 1, for the Riff Repair editor
    std::array<std::string, 6> inserts;  // selected track's VST3 slots ("" = empty)
    int    browserTab = 2;             // 0 SFZ, 1 SPLICE, 2 VST3
    std::vector<std::string> browserItems;
    std::string browserNote;           // shown above the list ("156 plug-ins ...", "Scanning ...")
    int    browserScroll = 0;          // first list row shown

    // Tab 2
    std::array<std::string, 8> stripNames;
    std::array<std::array<std::string, 3>, 8> stripInserts;
    std::array<std::string, 6> masterInserts;

    // Tab 3
    std::string rootText;              // "ROOT: D3 (146.8 Hz)" or ""
    std::vector<float> forgePeaks;
    std::array<bool, 4> layerLoaded{};
    std::array<std::string, 4> layerNames;   // what each layer holds
    bool   forgeKeys = false;          // the keyboard plays the forged sound

    // Tab 4
    int playStep = -1;                 // step the Beat Forge is on, -1 stopped

    // Tab 5
    std::string aceServer = "127.0.0.1:8001";
    int    aceOnline = 0;              // 0 not checked yet, 1 answering, 2 not running
    bool   lyricsLive = false;         // the window draws a typing box over the script
    bool   aceBusy = false;
    float  aceProgress = 0.0f;
    std::string aceStatus;
    std::vector<float> inputPeaks;
    std::string inputName;
    std::vector<std::pair<std::string, std::string>> lyrics;   // section, text
    std::array<int, 13> stemState{};   // 0 empty, 1 working, 2 ready, 3 failed
    std::array<std::string, 13> stemNames;
};

// Append the live parts of `s.tab` on top of the controls.
void appendFace(const Renderer& r, const FaceState& s, const ParamBus& bus, std::vector<DrawOp>& out);

// Glow frames the overlay needs, prepared with the rest of the art.
// (Called by Renderer; listed here so both agree on the sizes.)
std::vector<Rect> faceGlowRects();

// Where the window should treat a click as a page change, a browser tab,
// a track pick, or a bank step: index of the hit or -1.
int  tabHit(Tab current, int x, int y) noexcept;
int  browserTabHit(int x, int y) noexcept;
int  trackRowHit(int x, int y) noexcept;
// Browser list: which visible row (0-based) a point is on, or -1.
int  browserRowHit(int x, int y) noexcept;
// How many list rows fit in the browser.
int  browserVisibleRows() noexcept;
bool snapHit(Tab current, int x, int y) noexcept;   // the SNAP readout: click = on/off
int  bankArrowHit(int x, int y) noexcept;       // -1 none, 0 left, 1 right
bool audioPanelHit(Tab current, int x, int y) noexcept;
int  zoomButtonHit(int x, int y) noexcept;      // Arrange: -1 none, 0 zoom out, 1 zoom in
bool arrangeLanesHit(int x, int y) noexcept;    // over the timeline (wheel scrolls it)

} // namespace hem::ui
