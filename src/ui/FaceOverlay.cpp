#include "ui/FaceOverlay.hpp"
#include "ui/FaceLayout.hpp"
#include "ui/ParamBus.hpp"
#include "core/DbHelpers.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace hem::ui {

namespace {
// Browser list rows: first row under the one-line note, 26 px apart.
constexpr int kBrowserListTop = 34;
constexpr int kBrowserRowH    = 26;
}
namespace {

constexpr Rgba8 kCyan  {0x00, 0xF0, 0xFF, 0xFF};
constexpr Rgba8 kAmber {0xFF, 0x8C, 0x00, 0xFF};
constexpr Rgba8 kGreen {0x00, 0xFF, 0x6A, 0xFF};
constexpr Rgba8 kRed   {0xFF, 0x3B, 0x3B, 0xFF};
constexpr Rgba8 kYellow{0xF5, 0xE0, 0x56, 0xFF};
constexpr Rgba8 kText  {0xD6, 0xDC, 0xE6, 0xFF};
constexpr Rgba8 kDim   {0x7C, 0x84, 0x92, 0xFF};
constexpr Rgba8 kLedOff{0x1C, 0x20, 0x26, 0xFF};
constexpr Rgba8 kClipBg{0x06, 0x2A, 0x30, 0xFF};
constexpr Rgba8 kGrid  {0x1A, 0x1F, 0x26, 0xFF};
constexpr Rgba8 kNeedle{0x22, 0x14, 0x10, 0xFF};

std::string fmt1(double v) { char b[64]; std::snprintf(b, sizeof b, "%.1f", v); return b; }
std::string fmt2(double v) { char b[64]; std::snprintf(b, sizeof b, "%.2f", v); return b; }
std::string fmt3(int a, int b, int c) { char s[32]; std::snprintf(s, sizeof s, "%03d.%02d.%03d", a, b, c); return s; }

const char* const kKeyNames[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
std::string keyName(float v) {
    const int k = std::clamp(static_cast<int>(std::lround(v)), 0, 23);
    return std::string(kKeyNames[k % 12]) + (k >= 12 ? " MINOR" : " MAJOR");
}
std::string gridName(float v) {
    static const char* const n[5] = {"BAR", "1/4", "1/8", "1/16", "1/8T"};
    return n[std::clamp(static_cast<int>(std::lround(v)), 0, 4)];
}

void bar(std::vector<DrawOp>& out, const Rect& r, Rgba8 c) {
    if (r.w <= 0 || r.h <= 0) return;
    DrawOp op;
    op.type = DrawOp::Type::Bar;
    op.rect = r;
    op.color = c;
    out.push_back(op);
}

float toMeter(float lin) {
    // -48 dB .. +3 dB onto 0..1
    if (lin <= 1e-5f) return 0.0f;
    const float db = 20.0f * std::log10(lin);
    return std::clamp((db + 48.0f) / 51.0f, 0.0f, 1.0f);
}
float toVu(float lin) {
    // VU face: -20 .. +3 dB
    if (lin <= 1e-5f) return 0.0f;
    const float db = 20.0f * std::log10(lin);
    return std::clamp((db + 20.0f) / 23.0f, 0.0f, 1.0f);
}

// LED ladder: `cols` columns of segments filling `r` bottom-up.
void ladder(std::vector<DrawOp>& out, const Rect& r, const float* levels, int cols, int segs) {
    const int gap = 2;
    const int cw = (r.w - (cols + 1) * gap) / cols;
    const int sh = std::max(2, (r.h - (segs + 1) * gap) / segs);
    for (int c = 0; c < cols; ++c) {
        const int lit = static_cast<int>(std::lround(toMeter(levels[c]) * static_cast<float>(segs)));
        for (int s = 0; s < segs; ++s) {
            const float f = float(s) / float(segs - 1);
            Rgba8 col = f > 0.92f ? kRed : f > 0.80f ? kAmber : f > 0.66f ? kYellow : kGreen;
            if (s >= lit) col = kLedOff;
            bar(out, {r.x + gap + c * (cw + gap), r.y + r.h - gap - (s + 1) * (sh + gap) + gap, cw, sh}, col);
        }
    }
}

// Horizontal LED strip (stem rows).
void hstrip(std::vector<DrawOp>& out, const Rect& r, float level, int segs, Rgba8 litColor) {
    const int gap = 2;
    const int sw = std::max(2, (r.w - (segs + 1) * gap) / segs);
    const int lit = static_cast<int>(std::lround(std::clamp(level, 0.0f, 1.0f) * static_cast<float>(segs)));
    for (int s = 0; s < segs; ++s)
        bar(out, {r.x + gap + s * (sw + gap), r.y + 2, sw, r.h - 4}, s < lit ? litColor : kLedOff);
}

// Waveform from peak values (0..1), one 2-px bar every 3 px.
void wave(std::vector<DrawOp>& out, const Rect& r, const std::vector<float>& peaks, Rgba8 c) {
    if (peaks.empty() || r.w <= 2) return;
    const int mid = r.y + r.h / 2;
    for (int x = 0; x + 2 <= r.w; x += 3) {
        const std::size_t i = std::min(peaks.size() - 1, static_cast<std::size_t>(double(x) / r.w * static_cast<double>(peaks.size())));
        const int h = std::max(1, static_cast<int>(std::lround(std::clamp(peaks[i], 0.0f, 1.0f) * static_cast<float>(r.h / 2 - 1))));
        bar(out, {r.x + x, mid - h, 2, 2 * h}, c);
    }
}

void vu(const Renderer& rd, std::vector<DrawOp>& out, const std::string& skin, const Rect& window, float level) {
    const Rect face{window.x + 3, window.y + 3, window.w - 6, window.h - 6};
    rd.image(out, "s:" + skin + "@" + std::to_string(face.w) + "x" + std::to_string(face.h), face);
    rd.needle(out, face, toVu(level), kNeedle);
}

void glow(const Renderer& rd, std::vector<DrawOp>& out, const Rect& r, Rgba8 c) {
    rd.tinted(out, "glow@" + std::to_string(r.w) + "x" + std::to_string(r.h), r, c);
}

// ---- Shared strip -----------------------------------------------------------

// The SNAP readout starts here, as a part of the readout window's width.
constexpr double kSnapFrom = 0.88;

void topStrip(const Renderer& rd, const FaceState& s, const ParamBus& bus, std::vector<DrawOp>& out) {
    const auto& g = layout::top(s.tab);
    for (int i = 0; i < 5; ++i) {
        const Rect& t = g.tabs[static_cast<std::size_t>(i)];
        const bool on = i == static_cast<int>(s.tab);
        if (on) glow(rd, out, t, kCyan);
        rd.textIn(out, layout::kTabNames[i], t, 15, on ? kCyan : kText);
    }
    // Readout window: BPM | TIME SIG | POSITION | KEY | GRID | SNAP
    const Rect& r = g.readout;
    struct Cell { const char* label; std::string value; double from, to; Rgba8 c; };
    const bool snap = bus.get(ParamId::SessionSnap) >= 0.5f;
    const Cell cells[6] = {
        {"BPM",   fmt2(s.bpm),                                   0.00, 0.17, kCyan},
        {"",      std::to_string(s.tsNum) + "/" + std::to_string(s.tsDen), 0.17, 0.27, kCyan},
        {"",      fmt3(s.bar, s.beat, s.tick),                          0.27, 0.51, kCyan},
        {"KEY:",  keyName(bus.get(ParamId::SessionKey)),                0.51, 0.74, kAmber},
        {"GRID:", gridName(bus.get(ParamId::SessionGrid)),              0.74, kSnapFrom, kCyan},
        {"SNAP:", snap ? "ON" : "OFF",                                  kSnapFrom, 1.00, snap ? kCyan : kDim},
    };
    const int valuePx = r.h >= 70 ? 24 : 22;
    for (int i = 0; i < 6; ++i) {
        const auto& c = cells[i];
        const int x0 = r.x + static_cast<int>(r.w * c.from), x1 = r.x + static_cast<int>(r.w * c.to);
        if (c.label[0]) rd.text(out, c.label, x0 + 10, r.y + 7, 11, kText, Align::Left);
        rd.text(out, c.value, x0 + 10, r.y + r.h / 2 - 4, valuePx, c.c, Align::Left, x1 - x0 - 12);
        if (i > 0) bar(out, {x0, r.y + 10, 1, r.h - 20}, Rgba8{0x30, 0x36, 0x40, 0xFF});
    }
    // VU in the bottom-centre window: the master level.
    vu(rd, out, std::string(g.skin) + "/vu", g.bottomWindow, std::max(s.masterL, s.masterR));
}

// ---- Tab 1 --------------------------------------------------------------------

void arrange(const Renderer& rd, const FaceState& s, std::vector<DrawOp>& out) {
    using namespace layout;
    const char* bt[3] = {"SFZ PACKS", "SPLICE SOUNDS", "VST3 PLUGINS"};
    for (int i = 0; i < 3; ++i) {
        const bool on = i == s.browserTab;
        if (on) glow(rd, out, kArrBrowserTabs[i], kCyan);
        rd.textIn(out, bt[i], kArrBrowserTabs[i], 12, on ? kCyan : kText);
    }
    int y = kArrBrowserList.y + 10;
    if (!s.browserNote.empty())
        rd.text(out, s.browserNote, kArrBrowserList.x + 12, y, 12, kDim, Align::Left, kArrBrowserList.w - 20);
    else if (s.browserItems.empty())
        rd.text(out, "Drop WAV, MP3, FLAC or MIDI files on the window",
                kArrBrowserList.x + 12, y, 12, kDim, Align::Left, kArrBrowserList.w - 20);
    y = kArrBrowserList.y + kBrowserListTop;
    const int first = std::clamp(s.browserScroll, 0, std::max(0, static_cast<int>(s.browserItems.size()) - 1));
    for (std::size_t i = static_cast<std::size_t>(first); i < s.browserItems.size(); ++i) {
        if (y + 22 > kArrBrowserList.y + kArrBrowserList.h) break;
        rd.text(out, s.browserItems[i], kArrBrowserList.x + 14, y, 14, kText, Align::Left, kArrBrowserList.w - 24);
        y += kBrowserRowH;
    }

    // Zoom buttons (the two squares at the top-left of the timeline).
    rd.textIn(out, "-", kArrZoomOut, 20, kCyan);
    rd.textIn(out, "+", kArrZoomIn, 20, kCyan);
    rd.text(out, "ZOOM", kArrZoomIn.x + kArrZoomIn.w + 8, kArrZoomIn.y + 8, 11, kDim, Align::Left);

    // Ruler: bar numbers along the top of the lanes, from the first bar in view.
    const Rect& L = kArrLanes;
    const int every = s.viewBars <= 16 ? 1 : s.viewBars <= 32 ? 2 : s.viewBars <= 64 ? 4 : 8;
    for (int b = 0; b < s.viewBars; ++b) {
        const int x = L.x + static_cast<int>(double(L.w) * b / s.viewBars);
        const int barNo = s.viewStartBar + b + 1;
        if ((barNo - 1) % every == 0) {
            rd.text(out, std::to_string(barNo), x + 3, kArrTimeline.y + 18, 13, kText, Align::Left);
            bar(out, {x, kArrTimeline.y + 36, 1, 8}, kDim);
        }
        bar(out, {x, L.y, 1, L.h}, kGrid);
    }
    const int rowH = kArrTrackHeaders.h / kArrTrackRows;
    for (int i = 0; i < kArrTrackRows; ++i) {
        const int ry = kArrTrackHeaders.y + i * rowH;
        bar(out, {kArrTrackHeaders.x, ry + rowH - 1, kArrTrackHeaders.w + L.w + 4, 1}, Rgba8{0x26, 0x2C, 0x34, 0xFF});
        if (i >= static_cast<int>(s.tracks.size())) continue;
        const auto& t = s.tracks[static_cast<std::size_t>(i)];
        const bool sel = s.firstTrack + i == s.selectedTrack;
        if (sel) bar(out, {kArrTrackHeaders.x, ry + 2, 3, rowH - 5}, kAmber);
        char num[16]; std::snprintf(num, sizeof num, "%02d", s.firstTrack + i + 1);
        rd.text(out, std::string(num) + " - " + t.name, kArrTrackHeaders.x + 10, ry + rowH / 2 - 8, 14,
                sel ? kCyan : kText, Align::Left, kArrTrackHeaders.w - 16);
        for (const auto& c : t.clips) {
            const int x0 = L.x + static_cast<int>(std::clamp(c.start, 0.0, 1.0) * L.w);
            const int x1 = L.x + static_cast<int>(std::clamp(c.end, 0.0, 1.0) * L.w);
            if (x1 - x0 < 2) continue;
            const Rect cr{x0, ry + 4, x1 - x0, rowH - 9};
            bar(out, cr, kClipBg);
            const bool picked = c.id != 0 && c.id == s.selectedClip;
            const Rgba8 edge = picked ? kAmber : kCyan;
            bar(out, {cr.x, cr.y, cr.w, 1}, edge);
            bar(out, {cr.x, cr.y + cr.h - 1, cr.w, 1}, edge);
            if (c.headInView) bar(out, {cr.x, cr.y, 1, cr.h}, edge);
            if (c.tailInView) bar(out, {cr.x + cr.w - 1, cr.y, 1, cr.h}, edge);
            wave(out, {cr.x + 2, cr.y + 2, cr.w - 4, cr.h - 4}, c.peaks, kCyan);
            // Fades: the slope, and on the selected clip the grips to drag.
            const int in = static_cast<int>(c.fadeIn * L.w), outW = static_cast<int>(c.fadeOut * L.w);
            for (int px = 0; c.headInView && px < std::min(in, cr.w); px += 2)
                bar(out, {cr.x + px, cr.y + cr.h - 3 - (cr.h - 4) * px / in, 2, 2}, kAmber);
            for (int px = 0; c.tailInView && px < std::min(outW, cr.w); px += 2)
                bar(out, {cr.x + cr.w - 2 - px, cr.y + cr.h - 3 - (cr.h - 4) * px / outW, 2, 2}, kAmber);
            if (picked && c.headInView && in < cr.w)
                bar(out, {std::min(cr.x + in, cr.x + cr.w - 9), cr.y, 9, 9}, kAmber);
            if (picked && c.tailInView && outW < cr.w)
                bar(out, {std::max(cr.x + cr.w - 9 - outW, cr.x), cr.y, 9, 9}, kAmber);
        }
    }
    if (s.moreTracks > 0)
        rd.text(out, "+" + std::to_string(s.moreTracks) + " MORE: WHEEL HERE", kArrTrackHeaders.x + 10,
                kArrTimeline.y + 40, 10, kAmber, Align::Left, kArrTrackHeaders.w - 16);
    if (s.tracks.empty())
        rd.text(out, "No tracks yet: IMPORT a WAV, record, or let ACE-Step make one.", L.x + 20, L.y + 20, 14, kDim, Align::Left, L.w - 30);
    if (s.playhead >= 0.0 && s.playhead <= 1.0) {
        const int x = L.x + static_cast<int>(s.playhead * L.w);
        bar(out, {x, kArrTimeline.y + 14, 2, L.y + L.h - kArrTimeline.y - 14}, kAmber);
    }

    // Riff Repair editor: track 1's riff; pitch view grid.
    const Rect wv{kArrRiffWave.x + 8, kArrRiffWave.y + 36, kArrRiffWave.w - 16, kArrRiffWave.h - 44};
    if (s.riffPeaks.empty())
        rd.text(out, "Track 1's riff shows here", wv.x + 4, wv.y + wv.h / 2 - 8, 13, kDim, Align::Left);
    else
        wave(out, wv, s.riffPeaks, kCyan);
    const Rect pv{kArrPitchView.x + 8, kArrPitchView.y + 36, kArrPitchView.w - 16, kArrPitchView.h - 44};
    for (int i = 0; i <= 6; ++i) bar(out, {pv.x, pv.y + i * pv.h / 6, pv.w, 1}, kGrid);

    // Insert slot names.
    const int slotY[6] = {345, 385, 424, 464, 503, 542};
    for (int i = 0; i < 6; ++i) {
        const auto& nm = s.inserts[static_cast<std::size_t>(i)];
        rd.text(out, std::to_string(i + 1) + ": " + (nm.empty() ? std::string("+ add plugin") : nm),
                1494, slotY[i] + 6, 14, nm.empty() ? kDim : kCyan, Align::Left, 210);
    }
    const float sel = s.strip[static_cast<std::size_t>(std::clamp(s.selectedTrack, 0, kMixerStrips - 1))];
    const float lv[2] = {sel, sel};
    ladder(out, {kArrInspectorMeter.x + 8, kArrInspectorMeter.y + 8, kArrInspectorMeter.w - 16, kArrInspectorMeter.h - 16}, lv, 2, 22);
}

// "0.0 dB" for a fader position (0.75 = 0 dB), "OFF" at the bottom.
std::string faderDb(float pos) {
    const float g = hem::faderGain(pos);
    if (g <= 1e-5f) return "OFF";
    char b[32];
    std::snprintf(b, sizeof b, "%+.1f dB", static_cast<double>(20.0f * std::log10(g)));
    return b;
}

void arrangeReadouts(const Renderer& rd, const ParamBus& bus, std::vector<DrawOp>& out) {
    // KEY: the session key next to the plate's "KEY:", the knob's snap amount under it.
    std::string k = keyName(bus.get(ParamId::SessionKey));
    if (const auto sp = k.find(" MINOR"); sp != std::string::npos) k = k.substr(0, sp) + " MIN";
    if (const auto sp = k.find(" MAJOR"); sp != std::string::npos) k = k.substr(0, sp) + " MAJ";
    rd.text(out, k, 1012, 846, 14, kAmber, Align::Left, 56);
    rd.text(out, "SNAP " + std::to_string(static_cast<int>(std::lround(bus.get(ParamId::RiffRepair_KeyScaleSnap) * 100.0f))) + "%",
            1012, 866, 10, kDim, Align::Left, 56);
    // The big knob is the master volume.
    rd.text(out, "MASTER " + faderDb(bus.get(ParamId::Track_MasterFader)), 1745, 700, 11, kCyan, Align::Center);
}

// ---- Tab 2 --------------------------------------------------------------------

void mixer(const Renderer& rd, const FaceState& s, const ParamBus& bus, std::vector<DrawOp>& out) {
    using namespace layout;
    const int bank = std::clamp(static_cast<int>(std::lround(bus.get(ParamId::Mixer_BankSelect))), 0, kMixerBanks - 1);
    static const char* const bankNames[5] = {"BANK 1", "BANK 2", "BANK 3", "BANK 4", "BUSES"};
    rd.textIn(out, bankNames[bank], kMixBankDisplay, 16, kCyan);
    for (int ch = 0; ch < 8; ++ch) {
        const int strip = bank * kMixerVisibleStrips + ch;
        const int px = kMixPlateX[static_cast<std::size_t>(ch)];
        const int pw = ch == 7 ? 125 : 143;
        if (strip >= kMixerStrips) {
            rd.textIn(out, "-", {px, 868, pw, 33}, 14, kDim);
            continue;
        }
        rd.textIn(out, s.stripNames[static_cast<std::size_t>(ch)], {px, 868, pw, 33}, 14, kCyan);
        const auto& ins = s.stripInserts[static_cast<std::size_t>(ch)];
        const int lines = ch == 7 ? 1 : 3;
        for (int l = 0; l < lines; ++l) {
            const auto& nm = ins[static_cast<std::size_t>(l)];
            if (nm.empty()) continue;
            rd.text(out, nm, px + 6, 344 + l * 13, 11, kCyan, Align::Left, pw - 10);
        }
        const float lv[2] = {s.strip[static_cast<std::size_t>(strip)], s.strip[static_cast<std::size_t>(strip)]};
        ladder(out, {kMixMeterX[static_cast<std::size_t>(ch)] + 2, kMixMeterY + 2, ch == 7 ? 40 : 46, kMixMeterH - 4}, lv, 2, 24);
    }
    vu(rd, out, "mix/vu", kMixMasterL, s.masterL);
    vu(rd, out, "mix/vu", kMixMasterR, s.masterR);
    for (int i = 0; i < 6; ++i) {
        const auto& nm = s.masterInserts[static_cast<std::size_t>(i)];
        if (!nm.empty())
            rd.text(out, nm, kMixInsertX + 30, kMixInsertY[static_cast<std::size_t>(i)] + 5, 13, kCyan, Align::Left, kMixInsertW - 36);
    }
    rd.text(out, "MASTER VOLUME  " + faderDb(bus.get(ParamId::Track_MasterFader)), 1604, 878, 11, kCyan, Align::Center);
    const float lv[2] = {s.masterL, s.masterR};
    ladder(out, {kMixOutputMeter.x + 6, kMixOutputMeter.y + 6, kMixOutputMeter.w - 12, kMixOutputMeter.h - 12}, lv, 2, 28);
}

// ---- Tab 3 --------------------------------------------------------------------

void forge(const Renderer& rd, const FaceState& s, std::vector<DrawOp>& out) {
    using namespace layout;
    const Rect wv{kForgeWave.x + 10, kForgeWave.y + 8, kForgeWave.w - 20, 100};
    if (s.forgePeaks.empty())
        rd.text(out, "RECORD INPUT or load a layer: one note becomes an instrument", wv.x + 4, wv.y + 40, 13, kDim, Align::Left, wv.w);
    else
        wave(out, wv, s.forgePeaks, kCyan);
    const Rect& rb = kForgeRoot;
    if (s.rootText.empty()) {
        rd.textIn(out, "ROOT: --", {rb.x, rb.y + 4, rb.w, 34}, 22, kDim);
    } else {
        rd.textIn(out, s.rootText, {rb.x, rb.y + 4, rb.w, 34}, 22, kCyan);
        rd.textIn(out, "YIN DETECTED", {rb.x, rb.y + 38, rb.w, 22}, 12, kAmber);
    }
    // LAYER buttons: what each holds, lit when loaded.
    for (int i = 0; i < 4; ++i) {
        const Rect& r = kForgeLayer[i];
        const bool on = s.layerLoaded[static_cast<std::size_t>(i)];
        const std::string& nm = s.layerNames[static_cast<std::size_t>(i)];
        if (on) glow(rd, out, r, kCyan);
        rd.textIn(out, "LAYER " + std::to_string(i + 1) + (on ? ":  " + (nm.empty() ? std::string("loaded") : nm) : std::string("  -  click to load a sound")),
                  r, on ? 13 : 12, on ? kCyan : kText);
    }
    if (s.forgeKeys)
        rd.text(out, "KEYS PLAY: FORGED INSTRUMENT  (press a mode button to go back)", 1010, 340, 12, kAmber, Align::Left, 880);
}

// ---- Tab 4 --------------------------------------------------------------------

void beat(const Renderer& rd, const FaceState& s, const ParamBus& bus, std::vector<DrawOp>& out) {
    using namespace layout;
    static const char* const lanes[5] = {"01 - DEEP 808 SUB", "02 - TRAP HI-HATS", "03 - BANJO ROLL", "04 - SLIDE GTR PERC", "05 - FIDDLE CHOP"};
    const Rgba8 lc[5] = {kGreen, kCyan, kAmber, kAmber, kCyan};
    for (int i = 0; i < 5; ++i)
        rd.text(out, lanes[i], 110, kBeatLaneY[static_cast<std::size_t>(i)] + 9, 15, lc[i], Align::Left, 200);
    if (s.playStep >= 0 && s.playStep < kBeatSteps) {
        const int x = 558 + s.playStep * 34 + (s.playStep / 4) * 6;
        DrawOp op;
        op.type = DrawOp::Type::StrokeRect;
        op.rect = {x - 3, 320, 36, 236};
        op.color = kAmber;
        out.push_back(op);
        op.rect = {x - 2, 321, 34, 234};
        out.push_back(op);
    }
    rd.textIn(out, keyName(bus.get(ParamId::SessionKey)), kRollKeyBox, 15, kCyan);
    rd.textIn(out, gridName(bus.get(ParamId::SessionGrid)), kRollSnapBox, 15, kCyan);
}

// ---- Tab 5 --------------------------------------------------------------------

void ace(const Renderer& rd, const FaceState& s, const ParamBus& bus, std::vector<DrawOp>& out) {
    using namespace layout;
    // Status bar with its LED.
    // The light is green only when the ACE-Step server actually answers.
    const Rgba8 led = s.aceBusy ? kAmber : s.aceOnline == 1 ? kGreen : s.aceOnline == 2 ? kRed : kDim;
    const char* what = s.aceBusy ? "WORKING  " : s.aceOnline == 1 ? "ONLINE  " : s.aceOnline == 2 ? "NOT RUNNING  " : "CHECKING  ";
    bar(out, {kAceStatusBar.x + 8, kAceStatusBar.y + 8, 8, 8}, led);
    rd.text(out, std::string(what) + s.aceServer,
            kAceStatusBar.x + 26, kAceStatusBar.y + 4, 14, led, Align::Left, kAceStatusBar.w - 34);

    // Input riff source.
    const Rect& ib = kAceInputBox;
    rd.text(out, s.inputName.empty() ? "Track 1 riff" : s.inputName, ib.x + 8, ib.y + 8, 14, kText, Align::Left, 220);
    if (s.inputPeaks.empty())
        rd.text(out, "No riff on track 1 yet", ib.x + 8, ib.y + 60, 13, kDim, Align::Left);
    else
        wave(out, {ib.x + 6, ib.y + 36, ib.w - 12, 70}, s.inputPeaks, kCyan);
    const float infl = bus.get(ParamId::Ace_AudioInfluence);
    rd.text(out, "AUDIO INFLUENCE: " + std::to_string(static_cast<int>(std::lround(infl * 100.0f))) + "%",
            ib.x + 8, ib.y + 112, 12, kCyan, Align::Left);

    // Knob readouts under the plate's labels.
    const float steps = bus.get(ParamId::Ace_InferenceSteps);
    const float guid  = bus.get(ParamId::Ace_GuidanceScale);
    const float cover = bus.get(ParamId::Ace_AudioCoverStrength);
    const int   dur   = static_cast<int>(std::lround(bus.get(ParamId::Ace_Duration)));
    char durTxt[32]; std::snprintf(durTxt, sizeof durTxt, "%ds (%d:%02d)", dur, dur / 60, dur % 60);
    rd.text(out, std::to_string(static_cast<int>(std::lround(steps))), 475, 535, 15, kCyan, Align::Center);
    rd.text(out, fmt1(static_cast<double>(guid)), 595, 535, 15, kCyan, Align::Center);
    rd.text(out, std::to_string(static_cast<int>(std::lround(cover * 100.0f))) + " %", 715, 535, 15, kCyan, Align::Center);
    rd.text(out, durTxt, 838, 520, 15, kCyan, Align::Center);

    // Lyric script.
    const Rect& lb = kAceLyrics;
    int y = lb.y + 10;
    // In the app window a typing box sits here instead (it draws the text).
    for (const auto& [head, body] : s.lyricsLive ? decltype(s.lyrics){} : s.lyrics) {
        if (y + 20 > lb.y + lb.h) break;
        rd.text(out, "[" + head + "]", lb.x + 10, y, 14, kAmber, Align::Left, lb.w - 20);
        y += 22;
        if (!body.empty()) {
            rd.text(out, body, lb.x + 14, y, 12, kText, Align::Left, lb.w - 24);
            y += 18;
        }
        y += 6;
    }

    // Stem rows: name and an LED strip for the stem's state.
    for (int i = 0; i < 13; ++i) {
        const int ry = kAceStemY[static_cast<std::size_t>(i)];
        rd.text(out, s.stemNames[static_cast<std::size_t>(i)], kAceStemNameX, ry + 2, 13, kText, Align::Left, 240);
        const int st = s.stemState[static_cast<std::size_t>(i)];
        const Rgba8 c = st == 2 ? kGreen : st == 1 ? kAmber : st == 3 ? kRed : kLedOff;
        const float lv = st == 2 ? bus.get(static_cast<ParamId>(static_cast<int>(ParamId::Ace_Stem1_Fader) + i * 2)) : (st == 0 ? 0.0f : 1.0f);
        hstrip(out, {kAceStemMeterX, ry, kAceStemMeterW, 20}, lv, 8, c);
    }
    hstrip(out, {kAceStemMeterX, kAceMasterRowY, kAceStemMeterW, 20}, toMeter(std::max(s.masterL, s.masterR)), 8, kGreen);
    rd.textIn(out, faderDb(bus.get(ParamId::Track_MasterFader)), {1771, kAceMasterRowY + 1, 69, 20}, 12, kCyan);

    // Progress.
    const Rect& pb = kAceProgress;
    if (s.aceBusy) {
        bar(out, {pb.x + 3, pb.y + 4, static_cast<int>((pb.w - 6) * std::clamp(s.aceProgress, 0.0f, 1.0f)), pb.h - 8}, kCyan);
        rd.text(out, "GENERATING ARRANGEMENT & STEMS... " + std::to_string(static_cast<int>(std::lround(s.aceProgress * 100.0f))) + "%",
                pb.x, pb.y - 18, 13, kText, Align::Left);
    } else if (!s.aceStatus.empty()) {
        rd.text(out, s.aceStatus, pb.x, pb.y - 18, 12, kDim, Align::Left, pb.w);
    }
}

bool inside(const Rect& r, int x, int y) { return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h; }

} // namespace

void appendFace(const Renderer& rd, const FaceState& s, const ParamBus& bus, std::vector<DrawOp>& out) {
    topStrip(rd, s, bus, out);
    switch (s.tab) {
        case Tab::ArrangeRiffLab:  arrange(rd, s, out); arrangeReadouts(rd, bus, out); break;
        case Tab::ConsoleMixer:    mixer(rd, s, bus, out); break;
        case Tab::InstrumentForge: forge(rd, s, out); break;
        case Tab::BeatPianoRoll:   beat(rd, s, bus, out); break;
        case Tab::AceStepStudio:   ace(rd, s, bus, out); break;
    }
}

std::vector<Rect> faceGlowRects() {
    std::vector<Rect> v;
    for (const auto& g : layout::kTop)
        for (const auto& t : g.tabs) v.push_back(t);
    for (const auto& t : layout::kArrBrowserTabs) v.push_back(t);
    for (const auto& t : layout::kForgeLayer) v.push_back(t);
    return v;
}

int tabHit(Tab current, int x, int y) noexcept {
    const auto& g = layout::top(current);
    for (int i = 0; i < 5; ++i)
        if (inside(g.tabs[static_cast<std::size_t>(i)], x, y)) return i;
    return -1;
}

int browserVisibleRows() noexcept {
    return (layout::kArrBrowserList.h - kBrowserListTop - 22) / kBrowserRowH + 1;
}

int browserRowHit(int x, int y) noexcept {
    const auto& L = layout::kArrBrowserList;
    const int top = L.y + kBrowserListTop - 4;
    if (x < L.x || x >= L.x + L.w || y < top || y >= L.y + L.h) return -1;
    const int row = (y - top) / kBrowserRowH;
    return row < browserVisibleRows() ? row : -1;
}

int browserTabHit(int x, int y) noexcept {
    for (int i = 0; i < 3; ++i)
        if (inside(layout::kArrBrowserTabs[i], x, y)) return i;
    return -1;
}

int trackRowHit(int x, int y) noexcept {
    const Rect& h = layout::kArrTrackHeaders;
    if (!inside(h, x, y)) return -1;
    return (y - h.y) / (h.h / layout::kArrTrackRows);
}

bool snapHit(Tab current, int x, int y) noexcept {
    const Rect& r = layout::top(current).readout;
    return inside(r, x, y) && x >= r.x + static_cast<int>(r.w * kSnapFrom);
}

int bankArrowHit(int x, int y) noexcept {
    if (y < 270 || y > 307) return -1;
    if (x >= 1165 && x < 1205) return 0;
    if (x >= 1220 && x < 1262) return 1;
    return -1;
}

int zoomButtonHit(int x, int y) noexcept {
    if (inside(layout::kArrZoomOut, x, y)) return 0;
    if (inside(layout::kArrZoomIn, x, y))  return 1;
    return -1;
}

bool arrangeLanesHit(int x, int y) noexcept {
    return inside(layout::kArrTimeline, x, y);
}

bool audioPanelHit(Tab current, int x, int y) noexcept {
    return inside(layout::top(current).bottomWindow, x, y);
}

} // namespace hem::ui
