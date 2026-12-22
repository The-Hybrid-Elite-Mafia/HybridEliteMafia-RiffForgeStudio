#include "ui/PianoRollView.hpp"

#include "dsp/RiffRepair.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>

namespace hem::ui {

namespace {
constexpr int kShortestTicks = PianoRollEditor::kStepTicks / 8;   // shortest note with SNAP off

bool isBlackKey(int pitch) noexcept {
    switch (((pitch % 12) + 12) % 12) { case 1: case 3: case 6: case 8: case 10: return true; default: return false; }
}
int gridLoopTicks(const EngineGlue& glue) noexcept {
    return std::max(PianoRollEditor::kStepTicks * 32, static_cast<int>(glue.rollLoopTicks()));
}
} // namespace

int PianoRollEditor::pitchAt(double y) const noexcept {
    const int row = static_cast<int>((y - kGridY) / kRowH);
    return lowPitch_ + (kRows - 1 - std::clamp(row, 0, kRows - 1));
}

int PianoRollEditor::stepAt(double x, int loopTicks) const noexcept {
    const int steps = std::max(1, loopTicks / kStepTicks);
    const int s = static_cast<int>((x - kGridX) / (static_cast<double>(kGridW) / steps));
    return std::clamp(s, 0, steps - 1);
}

int PianoRollEditor::noteAt(const std::vector<hem::midi::Note>& notes, int pitch, int tick) const noexcept {
    for (std::size_t i = 0; i < notes.size(); ++i) {
        const auto& n = notes[i];
        if (n.pitch == pitch && tick >= n.startTick && tick < n.startTick + std::max(1, n.lengthTicks))
            return static_cast<int>(i);
    }
    return -1;
}

int PianoRollEditor::tickAt(double x, int loopTicks) noexcept {
    return std::clamp(static_cast<int>(std::lround((x - kGridX) / kGridW * loopTicks)), 0, loopTicks);
}

int PianoRollEditor::noteUnder(const std::vector<hem::midi::Note>& notes, double x, double y,
                               int loopTicks) const noexcept {
    const int hit = noteAt(notes, pitchAt(y), tickAt(x, loopTicks));
    return hit >= 0 ? hit : noteAt(notes, pitchAt(y), stepAt(x, loopTicks) * kStepTicks);
}

bool PianoRollEditor::press(EngineGlue& glue, const ParamBus& bus, double x, double y) {
    if (!inGrid(x, y)) return false;
    free_ = bus.get(ParamId::SessionSnap) < 0.5f;
    const int loop  = gridLoopTicks(glue);
    const int pitch = pitchAt(y);
    const int tick  = free_ ? std::min(tickAt(x, loop), loop - kShortestTicks) : stepAt(x, loop) * kStepTicks;
    const int tool  = static_cast<int>(std::lround(bus.get(ParamId::Piano_Tool)));
    auto& notes = glue.editPianoRoll();
    const int hit = noteUnder(notes, x, y, loop);

    if (tool == 1) {                                   // ERASE
        erasing_ = true;
        if (hit >= 0) {
            notes.erase(notes.begin() + hit);
            glue.pianoRollChanged();
        }
        return true;
    }
    if (tool == 2) {                                   // CHORD
        const int key = static_cast<int>(std::lround(bus.get(ParamId::SessionKey)));
        const int root = hem::dsp::snapMidiToKey(pitch, key);
        // Stack scale thirds: the next in-key notes 3-4 and 7 semitones up.
        auto inKeyNear = [&](int target) { return hem::dsp::snapMidiToKey(target, key); };
        const int chord[3] = {root, inKeyNear(root + 3), inKeyNear(root + 7)};
        for (int p : chord) {
            hem::midi::Note n;
            n.startTick = tick; n.lengthTicks = 4 * kStepTicks - 10;
            n.pitch = static_cast<std::uint8_t>(std::clamp(p, 0, 127)); n.velocity = 100;
            notes.push_back(n);
        }
        glue.pianoRollChanged();
        return true;
    }
    // DRAW
    if (hit >= 0) {
        dragNote_ = hit;                               // lengthen an existing note
        return true;
    }
    hem::midi::Note n;
    n.startTick = tick; n.lengthTicks = kStepTicks - 10;
    n.pitch = static_cast<std::uint8_t>(std::clamp(pitch, 0, 127)); n.velocity = 100;
    notes.push_back(n);
    dragNote_ = static_cast<int>(notes.size()) - 1;
    glue.pianoRollChanged();
    return true;
}

void PianoRollEditor::move(EngineGlue& glue, double x, double y) {
    auto& notes = glue.editPianoRoll();
    const int loop = gridLoopTicks(glue);
    if (erasing_) {
        if (!inGrid(x, y)) return;
        const int hit = noteUnder(notes, x, y, loop);
        if (hit >= 0) { notes.erase(notes.begin() + hit); glue.pianoRollChanged(); }
        return;
    }
    if (dragNote_ < 0 || dragNote_ >= static_cast<int>(notes.size())) return;
    auto& n = notes[static_cast<std::size_t>(dragNote_)];
    const int endStep = stepAt(std::max(x, static_cast<double>(kGridX)), loop) + 1;
    const int len = free_ ? std::max(kShortestTicks, tickAt(x, loop) - n.startTick)
                          : std::max(kStepTicks, endStep * kStepTicks - n.startTick) - 10;
    if (len != n.lengthTicks) { n.lengthTicks = len; glue.pianoRollChanged(); }
}

void PianoRollEditor::appendDrawOps(const std::vector<hem::midi::Note>& notes, int loopTicks,
                                    double playheadTick, std::vector<DrawOp>& out,
                                    const Renderer* rd) const {
    loopTicks = std::max(kStepTicks * 32, loopTicks);
    auto fill = [&](int x, int y, int w, int h, Rgba8 c) {
        DrawOp op; op.type = DrawOp::Type::FillRect; op.rect = {x, y, w, h}; op.color = c; out.push_back(op);
    };
    auto stroke = [&](int x, int y, int w, int h, Rgba8 c) {
        DrawOp op; op.type = DrawOp::Type::StrokeRect; op.rect = {x, y, w, h}; op.color = c; out.push_back(op);
    };
    // Rows: black-key lanes darker; key column on the left.
    for (int r = 0; r < kRows; ++r) {
        const int pitch = lowPitch_ + (kRows - 1 - r);
        const int y = kGridY + r * kRowH;
        const bool black = isBlackKey(pitch);
        fill(kGridX, y, kGridW, kRowH, black ? Rgba8{0x0E, 0x11, 0x16, 0xFF} : Rgba8{0x16, 0x1A, 0x20, 0xFF});
        fill(kKeyColX, y, kGridX - kKeyColX - 2, kRowH - 1,
             black ? Rgba8{0x10, 0x12, 0x16, 0xFF} : Rgba8{0xD8, 0xDC, 0xE2, 0xFF});
        if (pitch % 12 == 0)   // every C: a cyan tick on the key
            fill(kKeyColX, y + kRowH - 2, 10, 2, Rgba8{0x00, 0xF0, 0xFF, 0xFF});
    }
    // Columns: 1/16 faint, beats titanium, bars brighter.
    const int steps = loopTicks / kStepTicks;
    for (int s = 0; s <= steps; ++s) {
        const int x = static_cast<int>(xOfTick(s * kStepTicks, loopTicks));
        const Rgba8 c = (s % 16 == 0) ? Rgba8{0x55, 0x60, 0x74, 0xFF}
                      : (s % 4 == 0)  ? Rgba8{0x2A, 0x30, 0x3C, 0xFF}
                                      : Rgba8{0x1D, 0x22, 0x2A, 0xFF};
        fill(std::min(x, kGridX + kGridW - 1), kGridY, 1, kGridH, c);
    }
    // Notes: cyan blocks, brighter with velocity, amber cap on the attack.
    for (const auto& n : notes) {
        if (n.pitch < lowPitch_ || n.pitch >= lowPitch_ + kRows) continue;
        const int r = kRows - 1 - (n.pitch - lowPitch_);
        const double t0 = std::fmod(static_cast<double>(n.startTick), static_cast<double>(loopTicks));
        const int x0 = static_cast<int>(xOfTick(t0, loopTicks));
        const int x1 = static_cast<int>(xOfTick(std::min<double>(t0 + std::max(1, n.lengthTicks), loopTicks), loopTicks));
        const int y  = kGridY + r * kRowH + 1;
        const auto v = static_cast<std::uint8_t>(110 + (n.velocity * 145) / 127);
        fill(x0 + 1, y, std::max(2, x1 - x0 - 1), kRowH - 2, Rgba8{0x00, static_cast<std::uint8_t>((0xF0 * v) / 255), static_cast<std::uint8_t>((0xFF * v) / 255), 0xFF});
        fill(x0 + 1, y, 3, kRowH - 2, Rgba8{0xFF, 0x8C, 0x00, 0xFF});
        stroke(x0 + 1, y, std::max(2, x1 - x0 - 1), kRowH - 2, Rgba8{0x0B, 0x0D, 0x10, 0xFF});
    }
    // Playhead.
    if (playheadTick >= 0.0) {
        const int x = static_cast<int>(xOfTick(std::fmod(playheadTick, loopTicks), loopTicks));
        fill(x, kGridY, 2, kGridH, Rgba8{0xFF, 0x8C, 0x00, 0xFF});
    }
    stroke(kGridX - 1, kGridY - 1, kGridW + 2, kGridH + 2, Rgba8{0x2A, 0x30, 0x3C, 0xFF});
    if (rd) {
        for (int r = 0; r < kRows; ++r) {
            const int pitch = lowPitch_ + (kRows - 1 - r);
            if (pitch % 12 != 0) continue;
            rd->text(out, "C" + std::to_string(pitch / 12 - 1), kKeyColX + 14, kGridY + r * kRowH - 1, 10,
                     Rgba8{0x0B, 0x0D, 0x10, 0xFF}, Align::Left);
        }
        rd->text(out, "SCROLL WHEEL: OCTAVE UP / DOWN", kGridX + kGridW, kGridY + kGridH + 4, 10,
                 Rgba8{0x6A, 0x74, 0x84, 0xFF}, Align::Right);
    }
}

} // namespace hem::ui
