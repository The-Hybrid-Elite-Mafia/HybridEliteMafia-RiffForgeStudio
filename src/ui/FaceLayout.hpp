#pragma once

// Where things sit on Steven's five clean plates (faceplates/clean_plates,
// 1920x1080 canvas pixels). Measured from the plates themselves: every
// rectangle here is one of the recessed holes, windows or bezels baked
// into the art. The control manifest, the faceplate overlay and the
// window's tab switching all read these, so a hole is measured once.

#include "ui/ControlManifest.hpp"

#include <array>

namespace hem::ui::layout {

// The strip along the top of every plate. The five plates were drawn
// separately, so each has its own measurements.
struct TopStrip {
    std::array<int, 5> transportX;     // PLAY STOP PAUSE REC LOOP holes
    int  transportY, transportW, transportH;
    Rect readout;                      // long display window: BPM, time, key...
    Rect skull;                        // skull badge (TAP TEMPO)
    Rect fileBox;                      // box right of the skull (file buttons)
    Rect jack;                         // round hole at the right edge (METRO)
    std::array<Rect, 5> tabs;          // the five page-selector holes
    Rect bottomWindow;                 // small window at the bottom centre (VU)
    const char* skin;                  // which green-screen sheet the tab uses
};

inline constexpr std::array<TopStrip, 5> kTop = {{
    // Tab 1 ARRANGE / RIFF LAB
    {{517, 586, 655, 723, 792}, 87, 57, 57,
     {872, 79, 500, 73}, {1462, 72, 88, 84}, {1574, 68, 179, 89}, {1781, 120, 34, 34},
     {{{495, 197, 177, 35}, {694, 197, 172, 35}, {890, 197, 180, 35}, {1094, 197, 176, 35}, {1292, 197, 160, 35}}},
     {850, 925, 222, 76}, "arr"},
    // Tab 2 CONSOLE MIXER
    {{521, 590, 658, 724, 791}, 80, 56, 56,
     {871, 73, 550, 72}, {1462, 64, 88, 90}, {1572, 63, 189, 90}, {1789, 103, 32, 33},
     {{{492, 192, 184, 37}, {695, 192, 179, 37}, {894, 192, 181, 37}, {1096, 192, 179, 37}, {1294, 192, 169, 37}}},
     {842, 930, 238, 76}, "mix"},
    // Tab 3 INSTRUMENT FORGE
    {{522, 590, 658, 727, 795}, 92, 48, 51,
     {871, 80, 540, 71}, {1462, 74, 86, 82}, {1572, 67, 182, 92}, {1778, 113, 32, 32},
     {{{495, 199, 175, 36}, {695, 199, 171, 36}, {891, 199, 176, 34}, {1093, 199, 173, 36}, {1290, 199, 159, 36}}},
     {852, 945, 214, 58}, "forge"},
    // Tab 4 BEAT & PIANO ROLL
    {{515, 584, 654, 725, 797}, 68, 62, 62,
     {884, 68, 560, 72}, {1476, 54, 88, 92}, {1588, 53, 193, 99}, {1801, 100, 34, 34},
     {{{494, 185, 183, 43}, {696, 185, 175, 43}, {890, 185, 198, 43}, {1108, 185, 198, 43}, {1328, 185, 194, 43}}},
     {830, 943, 262, 86}, "beat"},
    // Tab 5 ACE-STEP STUDIO
    {{530, 604, 675, 747, 819}, 73, 52, 53,
     {898, 65, 551, 71}, {1484, 56, 84, 90}, {1592, 53, 192, 91}, {1807, 99, 31, 31},
     {{{492, 184, 187, 37}, {703, 184, 175, 37}, {900, 184, 200, 37}, {1123, 184, 199, 37}, {1346, 184, 225, 37}}},
     {832, 933, 257, 83}, "ace"},
}};

inline const TopStrip& top(Tab t) noexcept { return kTop[static_cast<std::size_t>(t)]; }

inline constexpr const char* kTabNames[5] = {
    "ARRANGE / RIFF LAB", "CONSOLE MIXER", "INSTRUMENT FORGE", "BEAT & PIANO ROLL", "ACE-STEP STUDIO",
};

// ---- Tab 1 ----------------------------------------------------------------
inline constexpr Rect kArrBrowserTabs[3] = {{108, 311, 106, 42}, {223, 311, 106, 42}, {338, 310, 106, 43}};
inline constexpr Rect kArrBrowserList   = {103, 365, 349, 539};
inline constexpr Rect kArrTimeline      = {490, 271, 943, 359};
inline constexpr Rect kArrTrackHeaders  = {498, 323, 174, 297};
inline constexpr Rect kArrLanes         = {676, 323, 748, 297};
inline constexpr int  kArrTrackRows     = 6;
inline constexpr Rect kArrRiffWave      = {494, 695, 460, 124};
inline constexpr Rect kArrPitchView     = {964, 695, 463, 125};
inline constexpr Rect kArrInspectorMeter= {1726, 307, 99, 270};
// The two square buttons at the top-left of the timeline window: zoom.
inline constexpr Rect kArrZoomOut       = {506, 281, 33, 31};
inline constexpr Rect kArrZoomIn        = {549, 281, 34, 31};
// Forger LAYER buttons (the manifest places the controls on the same rects).
inline constexpr Rect kForgeLayer[4]    = {{122, 573, 386, 32}, {531, 573, 385, 32}, {122, 625, 386, 35}, {532, 625, 384, 35}};
inline constexpr Rect kArrSendBar       = {1484, 857, 329, 45};

// ---- Tab 2 ----------------------------------------------------------------
inline constexpr std::array<int, 8> kMixPlateX   = {108, 285, 461, 635, 809, 982, 1155, 1328};
inline constexpr std::array<int, 8> kMixMeterX   = {201, 376, 552, 726, 899, 1073, 1246, 1410};
inline constexpr int  kMixMeterY = 670, kMixMeterH = 183;
inline constexpr Rect kMixBankDisplay  = {1276, 269, 115, 41};
inline constexpr Rect kMixMasterL      = {1487, 305, 160, 90};
inline constexpr Rect kMixMasterR      = {1665, 305, 160, 90};
inline constexpr int  kMixInsertX = 1487, kMixInsertW = 232, kMixInsertH = 26;
inline constexpr std::array<int, 6> kMixInsertY = {486, 522, 556, 592, 627, 662};
inline constexpr Rect kMixOutputMeter  = {1743, 480, 88, 242};

// ---- Tab 3 ----------------------------------------------------------------
inline constexpr Rect kForgeWave       = {125, 372, 505, 168};
inline constexpr Rect kForgeRoot       = {650, 379, 254, 65};
inline constexpr int  kKeyTrayX = 311, kKeyW = 52, kWhiteY = 850, kWhiteH = 62, kBlackY = 792, kBlackH = 56;
inline constexpr int  kKeyDrawTop = 792;   // white keys are drawn from here (behind the blacks)

// ---- Tab 4 ----------------------------------------------------------------
inline constexpr std::array<int, 5> kBeatLaneY = {346, 391, 433, 476, 519};
inline constexpr Rect kBeatGrid        = {550, 318, 1141, 241};
inline constexpr Rect kRollKeyBox      = {857, 597, 102, 32};
inline constexpr Rect kRollSnapBox     = {1086, 597, 64, 32};
inline constexpr Rect kRollWindow      = {96, 644, 1584, 271};

// ---- Tab 5 ----------------------------------------------------------------
inline constexpr Rect kAceStatusBar    = {535, 318, 350, 24};
inline constexpr Rect kAceInputBox     = {92, 392, 310, 158};
inline constexpr Rect kAceLyrics       = {965, 354, 306, 454};
inline constexpr Rect kAceProgress     = {370, 868, 530, 25};
inline constexpr std::array<int, 13> kAceStemY = {375, 405, 436, 466, 495, 525, 555, 585, 614, 643, 673, 703, 732};
inline constexpr int  kAceMasterRowY = 785;
inline constexpr int  kAceStemNameX = 1340, kAceStemMeterX = 1690, kAceStemMeterW = 66;

} // namespace hem::ui::layout
