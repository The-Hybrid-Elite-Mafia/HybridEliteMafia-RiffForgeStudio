#include "ui/ArrangeEditor.hpp"

#include "daw/ClipEdit.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/FaceLayout.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace hem::ui {

namespace {

constexpr Rect kLanes = layout::kArrLanes;
constexpr int  kRowH  = kLanes.h / layout::kArrTrackRows;
constexpr double kEdgePx = 7.0;      // how near a side edge counts as on it
constexpr double kGripPx = 9.0;      // and a fade grip
constexpr double kStartPx = 4.0;     // a press moves nothing until the mouse has gone this far

double barSamples(const EngineGlue& glue, const ParamBus& bus) {
    const auto& tr = glue.transport();
    return hem::gridSamples(0, static_cast<double>(bus.get(ParamId::SessionBpm)), glue.timeline().sampleRate(),
                            tr.tsNumerator(), tr.tsDenominator());
}

// On the grid with SNAP on, as it is with SNAP off.
std::int64_t placed(const EngineGlue& glue, const ParamBus& bus, double sample) {
    const auto at = std::max<std::int64_t>(0, std::llround(sample));
    if (bus.get(ParamId::SessionSnap) < 0.5f) return at;
    const auto& tr = glue.transport();
    return hem::snapToGrid(at, hem::gridSamples(static_cast<int>(std::lround(bus.get(ParamId::SessionGrid))),
                                                static_cast<double>(bus.get(ParamId::SessionBpm)),
                                                glue.timeline().sampleRate(), tr.tsNumerator(), tr.tsDenominator()));
}

// Row of the song under a canvas y (may be one without a track).
int rowAt(const FaceState& view, double y) {
    const int shown = static_cast<int>(std::floor((y - kLanes.y) / kRowH));
    return view.firstTrack + std::clamp(shown, 0, layout::kArrTrackRows - 1);
}

bool onLanes(double x, double y) {
    return x >= kLanes.x && x < kLanes.x + kLanes.w && y >= kLanes.y && y < kLanes.y + kRowH * layout::kArrTrackRows;
}

} // namespace

double ArrangeEditor::sampleAt(const EngineGlue& glue, const ParamBus& bus, const FaceState& view, double x) {
    const double bar = barSamples(glue, bus);
    return bar * (view.viewStartBar + (x - kLanes.x) / kLanes.w * view.viewBars);
}

double ArrangeEditor::xOf(const EngineGlue& glue, const ParamBus& bus, const FaceState& view, double sample) {
    return kLanes.x + (sample / barSamples(glue, bus) - view.viewStartBar) / view.viewBars * kLanes.w;
}

ArrangeEditor::Spot ArrangeEditor::spotAt(const EngineGlue& glue, const ParamBus& bus, const FaceState& view,
                                          double x, double y) {
    if (view.tab != Tab::ArrangeRiffLab || !onLanes(x, y)) return {};
    return {rowAt(view, y), placed(glue, bus, sampleAt(glue, bus, view, x))};
}

ArrangeEditor::Hit ArrangeEditor::hitTest(const EngineGlue& glue, const ParamBus& bus, const FaceState& view,
                                          double x, double y) const {
    if (!onLanes(x, y)) return {};
    const int row = rowAt(view, y);
    if (row >= glue.timeline().numTracks()) return {};
    const auto&  clips = glue.timeline().track(row).clips();
    const double top   = kLanes.y + (row - view.firstTrack) * kRowH + 4;
    // The clip drawn last lies on top; the selected one goes first, so its
    // grips can be reached where clips touch.
    Hit hit;
    const auto look = [&](const hem::ClipOnTimeline& c) {
        const auto&  pl = c.clip.placement();
        const double x0 = xOf(glue, bus, view, static_cast<double>(pl.timelineStartSamples));
        const double x1 = xOf(glue, bus, view, static_cast<double>(pl.timelineStartSamples + pl.lengthSamples));
        if (x < x0 - 1.0 || x > x1 + 1.0) return false;
        hit.clip = c.id;
        hit.part = Part::Body;
        if (c.id == clip_ && y < top + 13.0) {
            const double perPx = barSamples(glue, bus) * view.viewBars / kLanes.w;
            const double in  = x0 + static_cast<double>(pl.fadeInSamples) / perPx;
            const double out = x1 - static_cast<double>(pl.fadeOutSamples) / perPx;
            const bool nearIn = std::fabs(x - in) <= kGripPx, nearOut = std::fabs(x - out) <= kGripPx;
            if (nearIn && (!nearOut || std::fabs(x - in) <= std::fabs(x - out))) { hit.part = Part::FadeIn;  return true; }
            if (nearOut)                                                         { hit.part = Part::FadeOut; return true; }
        }
        const double edge = std::min(kEdgePx, (x1 - x0) / 4.0);
        if (x <= x0 + edge)      hit.part = Part::Start;
        else if (x >= x1 - edge) hit.part = Part::End;
        return true;
    };
    for (const auto& c : clips)
        if (c.id == clip_ && look(c)) return hit;
    for (auto c = clips.rbegin(); c != clips.rend(); ++c)
        if (look(*c)) return hit;
    return {};
}

bool ArrangeEditor::press(EngineGlue& glue, ParamBus& bus, const FaceState& view, double x, double y) {
    if (!onLanes(x, y)) return false;
    const Hit hit = hitTest(glue, bus, view, x, y);
    clip_        = hit.clip;
    trackPicked_ = false;
    const auto ref = hem::findClip(glue.timeline(), hit.clip);
    if (!ref) return true;
    bus.set(ParamId::Session_SelectedTrack, static_cast<float>(std::min(ref.row, kMixerChannels - 1)));
    glue.history().capture(glue, bus);
    glue.history().beginDrag();
    part_    = hit.part;
    moved_   = false;
    downX_   = x;
    downY_   = y;
    downRow_ = ref.row;
    from_    = hem::clipAt(glue.timeline(), ref).clip.placement();
    return true;
}

void ArrangeEditor::move(EngineGlue& glue, ParamBus& bus, const FaceState& view, double x, double y) {
    if (part_ == Part::None) return;
    if (!moved_ && std::hypot(x - downX_, y - downY_) < kStartPx) return;
    moved_ = true;
    auto& tl = glue.timeline();
    // How far the mouse has gone, in song samples. Always from where the
    // clip was at the press, so nothing adds up along the way.
    const double by    = (x - downX_) / kLanes.w * view.viewBars * barSamples(glue, bus);
    const double start = static_cast<double>(from_.timelineStartSamples);
    const double end   = start + static_cast<double>(from_.lengthSamples);
    switch (part_) {
        case Part::Body: {
            const int row = std::clamp(downRow_ + rowAt(view, y) - rowAt(view, downY_), 0, tl.numTracks() - 1);
            // Straight up or down: the clip changes track and keeps its place in time.
            const bool sideways = std::fabs(x - downX_) >= kStartPx;
            if (hem::moveClip(tl, clip_, row, sideways ? placed(glue, bus, start + by) : from_.timelineStartSamples))
                bus.set(ParamId::Session_SelectedTrack, static_cast<float>(std::min(row, kMixerChannels - 1)));
            break;
        }
        case Part::Start:   hem::trimClipStart(tl, clip_, placed(glue, bus, start + by)); break;
        case Part::End:     hem::trimClipEnd(tl, clip_, placed(glue, bus, end + by)); break;
        case Part::FadeIn:
            hem::setClipFades(tl, clip_, std::clamp(static_cast<double>(from_.fadeInSamples) + by, 0.0,
                                                    end - start - static_cast<double>(from_.fadeOutSamples)),
                              static_cast<double>(from_.fadeOutSamples));
            break;
        case Part::FadeOut:
            hem::setClipFades(tl, clip_, static_cast<double>(from_.fadeInSamples),
                              std::clamp(static_cast<double>(from_.fadeOutSamples) - by, 0.0,
                                         end - start - static_cast<double>(from_.fadeInSamples)));
            break;
        case Part::None: break;
    }
}

void ArrangeEditor::release(EngineGlue& glue, ParamBus& bus) {
    if (part_ == Part::None) return;
    part_ = Part::None;
    glue.history().endDrag();
    glue.history().capture(glue, bus);
}

std::string ArrangeEditor::split(EngineGlue& glue, ParamBus& bus, const FaceState& view, double x, double y) {
    if (dragging()) return {};
    auto& tl = glue.timeline();
    std::uint64_t id = hitTest(glue, bus, view, x, y).clip;
    std::int64_t  at = 0;
    if (id != 0) {
        at = placed(glue, bus, sampleAt(glue, bus, view, x));
    } else if (hem::findClip(tl, clip_)) {
        id = clip_;
        at = placed(glue, bus, static_cast<double>(glue.transport().heardSamples()));
    } else {
        return "[EDIT] Split: point at a clip and press S.";
    }
    glue.history().capture(glue, bus);
    const std::uint64_t right = hem::splitClip(tl, id, at);
    if (right == 0) return "[EDIT] Split: no room to cut here.";
    clip_        = right;
    trackPicked_ = false;
    glue.history().capture(glue, bus);
    return "[EDIT] Split. The right-hand piece is selected.";
}

std::string ArrangeEditor::remove(EngineGlue& glue, ParamBus& bus) {
    if (dragging()) return {};
    auto& tl = glue.timeline();
    glue.history().capture(glue, bus);
    if (const auto ref = hem::findClip(tl, clip_)) {
        const std::string name = hem::clipAt(tl, ref).clip.name();
        hem::removeClip(tl, clip_);
        clip_ = 0;
        glue.history().capture(glue, bus);
        return "[EDIT] Deleted clip '" + name + "'. Ctrl+Z brings it back.";
    }
    const int row = static_cast<int>(std::lround(bus.get(ParamId::Session_SelectedTrack)));
    if (!trackPicked_ || row >= tl.numTracks())
        return "[EDIT] Delete: click a clip or a track name first.";
    const std::string name = tl.track(row).name();
    if (!glue.history().deleteTrack(glue, bus, row))
        return "[EDIT] A track can't be deleted while recording. Press STOP first.";
    trackPicked_ = false;    // a second press must not take the next track too
    return "[EDIT] Deleted track '" + name + "'. Ctrl+Z brings it back, plugins and knobs too.";
}

std::string ArrangeEditor::buttons(EngineGlue& glue, ParamBus& bus) {
    std::string st;
    if (bus.consume(ParamId::Edit_Undo)) st = glue.history().undo(glue, bus);
    if (bus.consume(ParamId::Edit_Redo)) st = glue.history().redo(glue, bus);
    if (bus.consume(ParamId::Edit_Split)) {
        // The mouse is on the button, so the cut goes to the playhead.
        st = hem::findClip(glue.timeline(), clip_) ? split(glue, bus, FaceState{}, -1.0, -1.0)
                                                   : "[EDIT] Split: click a clip first. It is cut at the playhead.";
    }
    if (bus.consume(ParamId::Edit_Delete)) st = remove(glue, bus);
    return st;
}

} // namespace hem::ui
