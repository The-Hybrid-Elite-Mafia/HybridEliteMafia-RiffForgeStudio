// Editing the song: moving, splitting, trimming and fading clips, renaming
// and deleting tracks, SNAP, dropped files, undo and redo -- by themselves,
// through SAVE and OPEN, and while the song plays.

#include "TestKit.hpp"
#include "SessionKit.hpp"

#include "core/DbHelpers.hpp"
#include "daw/ClipEdit.hpp"
#include "ui/ArrangeEditor.hpp"
#include "ui/ControlInput.hpp"
#include "ui/FaceFeed.hpp"
#include "ui/FaceLayout.hpp"
#include "ui/PianoRollView.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>

namespace hem::test {

namespace {

using namespace kit;

// A steady low tone: any jump in the sound shows up as a jump between two
// neighbouring samples far above what the tone itself does.
constexpr double kHz    = 110.0;
constexpr double kLevel = 0.5;

// The largest step between neighbouring samples beyond the tone's own.
double worstJump(const std::vector<float>& x, std::size_t from, std::size_t to) {
    double d = 0.0;
    for (std::size_t i = std::max<std::size_t>(from, 2); i < std::min(x.size(), to); ++i) {
        // Second difference: near zero for a smooth tone, large at a click.
        const double a = static_cast<double>(x[i]) - 2.0 * static_cast<double>(x[i - 1]) + static_cast<double>(x[i - 2]);
        d = std::max(d, std::fabs(a));
    }
    return d;
}

// The app as it runs: one thread plays blocks, this thread edits.
struct Playing {
    Session&                     s;
    hem::audio::AudioIo          io;
    std::vector<float>           left;      // what came out of the speakers
    std::atomic<std::int64_t>    frames{0};
    std::atomic<bool>            stop{false};
    std::thread                  audio;

    explicit Playing(Session& session, std::size_t block = 128)
        : s(session), io(static_cast<double>(kSr), block, session.glue, session.bus) {
        s.bus.fire(ParamId::TransportPlay);
        s.frame();
        left.reserve(static_cast<std::size_t>(kSr) * 30);
        audio = std::thread([this, block] {
            std::vector<float> buf(block * 2);
            while (!stop.load(std::memory_order_acquire)) {
                io.processBlock(nullptr, buf.data());
                for (std::size_t i = 0; i < block; ++i) left.push_back(buf[2 * i]);
                frames.fetch_add(static_cast<std::int64_t>(block), std::memory_order_acq_rel);
                std::this_thread::sleep_for(std::chrono::microseconds(300));   // about 9 times real speed
            }
        });
    }
    ~Playing() { finish(); }
    void finish() {
        if (!audio.joinable()) return;
        stop.store(true, std::memory_order_release);
        audio.join();
        s.bus.fire(ParamId::TransportStop);
        s.frame();
    }
    // Let the song run on by `n` frames.
    void run(std::int64_t n) {
        const std::int64_t until = frames.load(std::memory_order_acquire) + n;
        while (frames.load(std::memory_order_acquire) < until) {
            s.frame();
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }
};


using hem::ui::ArrangeEditor;
using hem::ui::SongHistory;

// ---- The app's Arrange page: mouse in canvas pixels, keys, the same calls
// the window makes. At 120 BPM and 13 bars across, a bar is 57.5 px.
struct Desk : Session {
    hem::ui::FaceFeed face;
    ArrangeEditor&    arrange = glue.arrange();
    std::string       said;

    Desk() { tick(); }
    hem::Timeline& tl() { return glue.timeline(); }
    SongHistory&   history() { return glue.history(); }

    void tick() {
        frame();
        face.update(glue, bus, hem::ui::Tab::ArrangeRiffLab, 0.016);
    }
    double x(double samples) const {
        const auto& L = hem::ui::layout::kArrLanes;
        const auto& v = face.state();
        return L.x + (samples - v.viewStartBar * 96000.0) / (v.viewBars * 96000.0) * L.w;
    }
    static double y(int shownRow, double part = 0.5) {
        const auto& L = hem::ui::layout::kArrLanes;
        const int h = L.h / hem::ui::layout::kArrTrackRows;
        return L.y + shownRow * h + 4 + part * (h - 9);
    }
    void drag(double x0, double y0, double x1, double y1) {
        if (arrange.press(glue, bus, face.state(), x0, y0)) {
            for (int i = 1; i <= 8; ++i) {
                arrange.move(glue, bus, face.state(), x0 + (x1 - x0) * i / 8.0, y0 + (y1 - y0) * i / 8.0);
                tick();
            }
            arrange.release(glue, bus);
        }
        tick();
    }
    void click(double x0, double y0) { drag(x0, y0, x0, y0); }
    void undo() { said = history().undo(glue, bus); tick(); }
    void redo() { said = history().redo(glue, bus); tick(); }
    void splitAt(double sample, int row) { said = arrange.split(glue, bus, face.state(), x(sample), y(row)); tick(); }
    void pressDelete() { said = arrange.remove(glue, bus); tick(); }
    void snap(bool on) { bus.set(ParamId::SessionSnap, on ? 1.0f : 0.0f); tick(); }
    int  tracks() { return tl().numTracks(); }
    std::size_t clips(int row) { return row < tracks() ? tl().track(row).clips().size() : 0; }
    hem::ClipPlacement at(int row, std::size_t i = 0) {
        return i < clips(row) ? tl().track(row).clips()[i].clip.placement() : hem::ClipPlacement{-1, -1, -1};
    }
    float knob(int row, MixerField f) { return bus.get(mixerParam(bus.channelOfRow(row), f)); }
    void  setKnob(int row, MixerField f, float v) { bus.set(mixerParam(bus.channelOfRow(row), f), v); tick(); }
    hem::vst::InsertChain& rack(int row) { return glue.channelInserts(bus.channelOfRow(row)); }
    const Vst3Plugin* loadGain(int row, double gain) {
        Vst3Plugin* p = loadOnTrack(*this, bus.channelOfRow(row), 0, fx::kGainName);
        if (p == nullptr) return nullptr;
        p->setParameter(fx::kGainParam, gain);
        tick();
        return p;
    }
    // Everything an edit can change, as text.
    std::string song() {
        std::string s;
        for (const auto& t : tl().tracks()) {
            s += "[" + t.name();
            for (const auto& c : t.clips()) {
                const auto& p = c.clip.placement();
                s += " " + std::to_string(p.timelineStartSamples) + "+" + std::to_string(p.lengthSamples) + "@" +
                     std::to_string(p.sourceOffsetSamples) + "/" + num(p.fadeInSamples) + "/" + num(p.fadeOutSamples);
            }
            s += "]";
        }
        return s + (bus.get(ParamId::SessionSnap) >= 0.5f ? " snap" : " free");
    }
};

std::string text(const hem::ClipPlacement& p) {
    return "start " + std::to_string(p.timelineStartSamples) + ", length " + std::to_string(p.lengthSamples) +
           ", from " + std::to_string(p.sourceOffsetSamples);
}

void clipGates() {
    Desk d;
    addTone(d, "banjo", 220.0, 8.0);      // 4 bars
    addTone(d, "slide", 330.0, 8.0);
    d.tick();
    const auto start = d.song();

    // Move: two bars to the right, one track down.
    d.drag(d.x(48000), d.y(0), d.x(48000 + 192000), d.y(1));
    check(d.clips(0) == 0 && d.clips(1) == 2 && d.at(1, 1).timelineStartSamples == 192000 && d.at(1, 1).lengthSamples == 384000,
          "EDIT clips: dragging a clip moves it in time and onto another track", d.song());
    d.undo();
    check(!d.said.empty() && d.song() == start, "UNDO: a moved clip goes back", d.song());
    d.redo();
    check(d.clips(0) == 0 && d.clips(1) == 2 && d.at(1, 1).timelineStartSamples == 192000, "REDO: and moves again", d.song());
    d.undo();
    d.click(d.x(100000), d.y(0));
    check(d.song() == start && d.arrange.selectedClip() != 0, "EDIT clips: a plain click selects and moves nothing", d.song());

    // Trim both ends, one bar each.
    d.drag(d.x(0) + 2, d.y(0, 0.8), d.x(96000) + 2, d.y(0, 0.8));
    check(d.at(0).timelineStartSamples == 96000 && d.at(0).sourceOffsetSamples == 96000 && d.at(0).lengthSamples == 288000,
          "EDIT clips: dragging the left edge trims the start, the sound stays in place", text(d.at(0)));
    d.drag(d.x(384000) - 2, d.y(0, 0.8), d.x(288000) - 2, d.y(0, 0.8));
    check(d.at(0).timelineStartSamples == 96000 && d.at(0).lengthSamples == 192000, "EDIT clips: dragging the right edge trims the end",
          text(d.at(0)));
    d.drag(d.x(288000) - 2, d.y(0, 0.8), d.x(900000), d.y(0, 0.8));
    check(d.at(0).lengthSamples == 288000, "EDIT clips: an edge cannot be pulled past the end of the recording", text(d.at(0)));
    d.undo(); d.undo();
    check(d.at(0).timelineStartSamples == 96000 && d.at(0).lengthSamples == 288000, "UNDO: trims come off one at a time", text(d.at(0)));
    d.undo();
    check(!d.said.empty() && d.song() == start, "UNDO: until the clip is whole again", d.song());

    // Fades: the grips of the selected clip.
    d.click(d.x(100000), d.y(0));
    d.drag(d.x(0) + 1, d.y(0, 0.05), d.x(48000) + 1, d.y(0, 0.05));
    d.drag(d.x(384000) - 1, d.y(0, 0.05), d.x(288000) - 1, d.y(0, 0.05));
    check(std::fabs(d.at(0).fadeInSamples - 48000.0f) < 2000.0f && std::fabs(d.at(0).fadeOutSamples - 96000.0f) < 2000.0f &&
              d.at(0).lengthSamples == 384000,
          "EDIT clips: the orange grips set the fade in and fade out",
          "in " + num(d.at(0).fadeInSamples) + ", out " + num(d.at(0).fadeOutSamples) + " samples");
    d.setKnob(0, MixerField::Solo, 1.0f);
    const auto heard = d.listen(384000);
    d.setKnob(0, MixerField::Solo, 0.0f);
    check(peak(heard, 0.0, 0.05) < 0.01 && peak(heard, 3.0, 4.0) > 0.14 && peak(heard, 7.95, 8.0) < 0.01,
          "EDIT clips: the fades can be heard",
          "first 0.05 s " + num(peak(heard, 0.0, 0.05)) + ", middle " + num(peak(heard, 3.0, 4.0)) + ", last 0.05 s " +
              num(peak(heard, 7.95, 8.0)));
    d.undo(); d.undo();
    check(!d.said.empty() && d.song() == start, "UNDO: fades come off", d.song());

    // Split, move the right half away, and undo both.
    const auto whole = d.listen(384000);
    d.splitAt(192000 + 700, 0);
    check(d.clips(0) == 2 && d.at(0, 0).lengthSamples == 192000 && d.at(0, 1).timelineStartSamples == 192000 &&
              d.at(0, 1).sourceOffsetSamples == 192000 && d.at(0, 1).lengthSamples == 192000,
          "EDIT clips: S splits the clip under the mouse", d.song());
    check(d.clips(0) == 2 && worst(d.listen(384000), whole) == 0.0, "EDIT clips: a split alone does not change one sample",
          "biggest difference " + num(worst(d.listen(384000), whole)));
    d.click(d.x(300000), d.y(0));
    d.pressDelete();
    check(d.clips(0) == 1 && d.at(0).lengthSamples == 192000, "EDIT clips: Delete removes the selected piece", d.song());
    d.undo(); d.undo();
    check(d.song() == start && d.history().redoSteps() == 2, "UNDO: the piece comes back and the split closes", d.song());
}

// UNDO, REDO, SPLIT and DELETE on the bottom rail, clicked where they are drawn.
void buttonGates() {
    using hem::ui::Tab;
    Desk d;
    hem::ui::ControlInput mouse(d.bus);
    // Clicks the button of that name on that page; false if it is not there.
    const auto click = [&](Tab tab, const char* name) {
        std::size_t n = 0;
        const auto* all = hem::ui::controlManifest(n);
        for (std::size_t i = 0; i < n; ++i) {
            if (all[i].tab != tab || all[i].name != name) continue;
            const auto& r = all[i].rect;
            const double cx = r.x + r.w * 0.5, cy = r.y + r.h * 0.5;
            const bool lanes = d.arrange.press(d.glue, d.bus, d.face.state(), cx, cy);   // the app asks here first
            const bool hit = !lanes && mouse.press(tab, cx, cy) == &all[i];
            mouse.release();
            d.said = hem::project::dispatchFileCommands(d.glue, d.bus, "build/_edit_buttons");   // once per frame in the app
            d.tick();
            return hit;
        }
        return false;
    };
    addTone(d, "banjo", 220.0, 8.0);
    addTone(d, "slide", 330.0, 8.0);
    d.tick();
    const auto start = d.song();

    check(click(Tab::ArrangeRiffLab, "Edit.Split") && d.song() == start && d.said.find("click a clip first") != std::string::npos,
          "SPLIT button: with no clip picked it cuts nothing and says what to do", d.said);
    d.click(d.x(100000), d.y(0));
    d.glue.transport().setPositionSamples(192000);
    const bool split = click(Tab::ArrangeRiffLab, "Edit.Split");
    check(split && d.clips(0) == 2 && d.at(0, 0).lengthSamples == 192000 && d.at(0, 1).timelineStartSamples == 192000 &&
              d.at(0, 1).sourceOffsetSamples == 192000 && d.clips(1) == 1,
          "SPLIT button: cuts the picked clip at the playhead", d.song());
    const auto cut = d.song();
    const bool removed = click(Tab::ArrangeRiffLab, "Edit.Delete");
    check(removed && d.clips(0) == 1 && d.at(0).lengthSamples == 192000 && d.clips(1) == 1,
          "DELETE button: removes the picked piece and nothing else", d.song());
    const auto less = d.song();

    bool every = true;
    std::string where;
    for (const Tab tab : {Tab::ArrangeRiffLab, Tab::ConsoleMixer, Tab::InstrumentForge, Tab::BeatPianoRoll, Tab::AceStepStudio}) {
        const bool u1 = click(tab, "Edit.Undo") && d.song() == cut;
        const bool u2 = click(tab, "Edit.Undo") && d.song() == start;
        const bool r1 = click(tab, "Edit.Redo") && d.song() == cut;
        const bool r2 = click(tab, "Edit.Redo") && d.song() == less;
        const bool only = tab == Tab::ArrangeRiffLab || (!click(tab, "Edit.Split") && !click(tab, "Edit.Delete"));
        if (!(u1 && u2 && r1 && r2 && only)) { every = false; where += " page " + std::to_string(static_cast<int>(tab) + 1); }
    }
    check(every, "UNDO and REDO buttons: two steps back and two forward, on all five pages", where);

    d.bus.set(ParamId::Session_SelectedTrack, 1.0f);
    d.arrange.pickTrack();
    check(click(Tab::ArrangeRiffLab, "Edit.Delete") && d.tracks() == 1, "DELETE button: with a track name picked it removes the track", d.song());
    check(click(Tab::ArrangeRiffLab, "Edit.Undo") && d.song() == less, "UNDO button: and brings it back", d.song());
}

void snapGates() {
    Desk d;
    addTone(d, "banjo", 220.0, 4.0);
    d.tick();
    const double off = 96000 + 2100;                       // a third of a 1/16 past bar 2
    d.drag(d.x(48000), d.y(0), d.x(48000 + off), d.y(0));
    check(d.at(0).timelineStartSamples == 96000, "SNAP on: a dragged clip lands on the grid", text(d.at(0)));
    d.undo();
    const auto& r = hem::ui::layout::top(hem::ui::Tab::ArrangeRiffLab).readout;
    const bool hit = hem::ui::snapHit(hem::ui::Tab::ArrangeRiffLab, r.x + r.w - 25, r.y + r.h / 2);
    check(hit && !hem::ui::snapHit(hem::ui::Tab::ArrangeRiffLab, r.x + 20, r.y + 20),
          "SNAP: the SNAP readout takes the click, its neighbours do not");
    d.snap(false);
    d.drag(d.x(48000), d.y(0), d.x(48000 + off), d.y(0));
    check(std::llabs(d.at(0).timelineStartSamples - static_cast<std::int64_t>(off)) < 20,
          "SNAP off: it lands where you let go", text(d.at(0)));
    d.splitAt(off + 31000, 0);
    check(d.clips(0) == 2 && d.at(0, 1).timelineStartSamples % 6000 != 0, "SNAP off: a split lands under the mouse", d.song());
    for (int i = 0; i < 3; ++i) d.undo();
    check(d.bus.get(ParamId::SessionSnap) >= 0.5f && d.at(0).timelineStartSamples == 0, "UNDO: switching SNAP is undone too", d.song());
    d.redo();
    check(!d.said.empty() && d.bus.get(ParamId::SessionSnap) < 0.5f, "REDO: and redone", d.song());
}

// The piano roll shows the same SNAP readout, so it has to mean the same.
void rollSnapGates() {
    using Roll = hem::ui::PianoRollEditor;
    Desk d;
    Roll roll;
    const int loop = 32 * Roll::kStepTicks;
    const auto draw = [&](double fromTick, double toTick, double y) {
        const auto px = [&](double t) { return Roll::xOfTick(t, loop); };
        d.history().beginDrag();
        roll.press(d.glue, d.bus, px(fromTick), y);
        for (int i = 1; i <= 8; ++i) { roll.move(d.glue, px(fromTick + (toTick - fromTick) * i / 8.0), y); d.tick(); }
        roll.release();
        d.history().endDrag();
        d.tick();
    };
    const auto shown = [&] {
        std::string s;
        for (const auto& n : d.glue.pianoRoll()) s += std::to_string(n.startTick) + "+" + std::to_string(n.lengthTicks) + " ";
        return s;
    };
    draw(290, 700, Roll::kGridY + 40);
    check(shown() == "240+470 ", "SNAP on: a drawn note starts and ends on the grid", shown());
    d.undo();
    check(d.glue.pianoRoll().empty() && d.history().redoSteps() == 1, "UNDO: a note drawn in one go comes off in one go", shown());
    d.snap(false);
    draw(290, 700, Roll::kGridY + 40);
    const auto notes = d.glue.pianoRoll();
    check(notes.size() == 1 && std::abs(notes[0].startTick - 290) <= 3 &&
              std::abs(notes[0].startTick + notes[0].lengthTicks - 700) <= 3,
          "SNAP off: a drawn note starts and ends where the mouse was", shown());
    // Back on: the note is still found where it is.
    d.snap(true);
    d.bus.set(ParamId::Piano_Tool, 1.0f);
    draw(300, 300, Roll::kGridY + 40);
    check(notes.size() == 1 && d.glue.pianoRoll().empty(), "SNAP on again: ERASE finds a note that is off the grid", shown());
}

void trackGates() {
    Desk d;
    addTone(d, "banjo", 220.0, 4.0);
    addTone(d, "slide", 330.0, 4.0);
    addTone(d, "bass", 110.0, 4.0);
    d.tick();
    const bool named = hem::renameTrack(d.tl(), 1, "slide guitar");
    d.tick();
    check(named && d.tl().track(1).name() == "slide guitar" && !hem::renameTrack(d.tl(), 1, "  "),
          "EDIT tracks: a track takes a new name, never a blank one", d.tl().track(1).name());
    d.undo();
    check(named && d.tl().track(1).name() == "slide", "UNDO: the old name comes back", d.tl().track(1).name());
    d.redo();

    // A track with everything on it: knobs, a plugin with its own setting.
    d.setKnob(1, MixerField::Fader, 0.4f);
    d.setKnob(1, MixerField::Pan, -0.5f);
    d.setKnob(1, MixerField::EqHf, 6.0f);
    d.setKnob(1, MixerField::AuxA, 0.3f);
    d.setKnob(2, MixerField::Fader, 0.6f);
    const Vst3Plugin* plug = d.loadGain(1, 0.35);
    d.rack(1).setWetMix(0, 0.8f);
    check(plug != nullptr, "EDIT tracks: the test plugin is on track 2");
    const auto before = d.song();
    const auto heard  = d.listen(4 * kSr);

    d.bus.set(ParamId::Session_SelectedTrack, 1.0f);
    d.arrange.pickTrack();
    d.pressDelete();
    check(d.tracks() == 2 && d.tl().track(1).name() == "bass" && std::fabs(d.knob(1, MixerField::Fader) - 0.6f) < 1e-6f &&
              d.rack(1).occupiedCount() == 0,
          "EDIT tracks: Delete takes the track away; the next one moves up with its own knobs", d.song());
    d.history().finishClosing(d.glue, d.bus);
    d.tick();
    bool clean = d.tracks() == 2;
    for (int row = 2; row < hem::ui::kMixerChannels; ++row)
        clean = clean && d.rack(row).occupiedCount() == 0 && std::fabs(d.knob(row, MixerField::Fader) - 0.75f) < 1e-6f &&
                d.knob(row, MixerField::Pan) == 0.0f;
    check(clean, "EDIT tracks: the freed mixer channel is clean, no knob or plugin is left behind");

    d.undo();
    const auto* back = d.tracks() == 3 ? d.rack(1).plugin(0) : nullptr;
    check(!d.said.empty() && d.song() == before, "UNDO: the deleted track is back in its place with its clips", d.song());
    check(d.tracks() == 3 && back == plug && back != nullptr && d.history().redoSteps() == 1 &&
              std::fabs(back->parameter(fx::kGainParam) - 0.35) < 1e-6 && std::fabs(d.rack(1).wetMix(0) - 0.8f) < 1e-6f,
          "UNDO: with its plugin, the same one, still set the way it was");
    check(d.history().redoSteps() == 1 && std::fabs(d.knob(1, MixerField::Fader) - 0.4f) < 1e-6f &&
              std::fabs(d.knob(1, MixerField::Pan) + 0.5f) < 1e-6f && std::fabs(d.knob(1, MixerField::EqHf) - 6.0f) < 1e-6f &&
              std::fabs(d.knob(1, MixerField::AuxA) - 0.3f) < 1e-6f && std::fabs(d.knob(2, MixerField::Fader) - 0.6f) < 1e-6f,
          "UNDO: and its knobs");
    check(d.history().redoSteps() == 1 && worst(d.listen(4 * kSr), heard) < 1e-6, "UNDO: the song sounds as before the delete",
          "biggest difference " + num(worst(d.listen(4 * kSr), heard)));
    d.redo();
    check(d.tracks() == 2 && d.tl().track(1).name() == "bass", "REDO: deletes it again", d.song());

    // A new track after a delete starts with clean knobs, and undo of both
    // still finds the old ones.
    d.history().finishClosing(d.glue, d.bus);
    addTone(d, "fiddle", 440.0, 2.0);
    d.tick();
    check(d.tracks() == 3 && d.tl().track(2).name() == "fiddle" && std::fabs(d.knob(2, MixerField::Fader) - 0.75f) < 1e-6f,
          "EDIT tracks: a track added after a delete starts with its knobs at default");
    d.undo(); d.undo();
    check(d.song() == before && std::fabs(d.knob(1, MixerField::Fader) - 0.4f) < 1e-6f && d.rack(1).plugin(0) == plug,
          "UNDO: adding a track, then the delete", d.song());
    // The mixer strips follow the rows.
    d.redo();
    const auto* fader = [] {
        std::size_t n = 0;
        const auto* c = hem::ui::controlManifest(n);
        for (std::size_t i = 0; i < n; ++i)
            if (c[i].tab == hem::ui::Tab::ConsoleMixer && c[i].slot == 1 && c[i].param == mixerParam(0, MixerField::Fader)) return c + i;
        return static_cast<const hem::ui::ControlDecl*>(nullptr);
    }();
    check(fader != nullptr && d.tracks() == 2 && std::fabs(d.bus.get(hem::ui::resolveParam(*fader, d.bus)) - 0.6f) < 1e-6f,
          "EDIT tracks: mixer strip 2 now shows the track that moved up");
}

// A take that is being recorded belongs to its armed track: that track must
// still be there when the take ends.
void recordingGates() {
    Desk d;
    addTone(d, "old", 220.0, 1.0);
    d.tick();
    addTone(d, "vocal", 330.0, 1.0);
    d.tick();
    d.bus.set(ParamId::Session_SelectedTrack, 1.0f);
    d.bus.set(ParamId::Track_RecordArm, 1.0f);
    d.press(ParamId::TransportRecord, freshDir("rec"));
    d.tick();
    const bool rec = d.glue.transport().state() == hem::Transport::State::Recording;
    d.arrange.pickTrack();
    d.pressDelete();
    const auto afterDelete = d.said;
    d.undo();
    check(rec && d.tracks() == 2 && afterDelete.find("recording") != std::string::npos && d.said.find("recording") != std::string::npos,
          "TRACKS: no track can be deleted or undone away while recording", afterDelete + " / " + d.said);
    d.press(ParamId::TransportStop, freshDir("rec"));
    d.tick();
    d.undo();
    check(rec && d.tracks() == 1, "UNDO: works again after STOP", d.song());
}

// More tracks than the window has rows (6), and than the mixer has channels (32).
void manyTracksGates() {
    Desk d;
    for (int i = 1; i <= 40; ++i) addTone(d, "t" + std::to_string(i), 100.0 + 10.0 * i, 1.0, 0.01);
    d.tick();
    const auto distinct = [&] {
        std::vector<int> ch;
        for (int r = 0; r < hem::ui::kMixerChannels; ++r) ch.push_back(d.bus.channelOfRow(r));
        std::sort(ch.begin(), ch.end());
        return std::adjacent_find(ch.begin(), ch.end()) == ch.end() && ch.front() == 0 && ch.back() == hem::ui::kMixerChannels - 1;
    };
    d.face.scrollTracks(100, d.tracks());
    d.tick();
    const int seen = d.face.state().firstTrack;
    d.click(d.x(10000), Desk::y(5));
    const auto ref = hem::findClip(d.tl(), d.arrange.selectedClip());
    check(seen == 34 && ref.row == 39, "TRACKS: with 40 tracks the last one can be scrolled to and picked",
          "first row shown " + std::to_string(seen + 1) + ", picked track " + std::to_string(ref.row + 1));

    d.setKnob(4, MixerField::Fader, 0.33f);
    d.setKnob(31, MixerField::Fader, 0.66f);
    const auto before = d.song();
    const auto id33 = d.tl().track(32).id();
    d.history().deleteTrack(d.glue, d.bus, 4);
    d.history().finishClosing(d.glue, d.bus);
    d.tick();
    check(distinct() && d.tl().track(31).id() == id33 && d.tl().track(31).channel() < hem::ui::kMixerChannels &&
              std::fabs(d.knob(30, MixerField::Fader) - 0.66f) < 1e-6f && std::fabs(d.knob(31, MixerField::Fader) - 0.75f) < 1e-6f,
          "TRACKS: when one of 40 goes, track 33 moves up into the mixer with clean knobs");
    d.undo();
    d.tick();
    check(d.song() == before && distinct() && std::fabs(d.knob(4, MixerField::Fader) - 0.33f) < 1e-6f &&
              std::fabs(d.knob(31, MixerField::Fader) - 0.66f) < 1e-6f,
          "UNDO: and back, every knob on its own track",
          "track 5 fader " + num(d.knob(4, MixerField::Fader)) + ", track 32 fader " + num(d.knob(31, MixerField::Fader)));
}

void dropGates() {
    const std::string dir = freshDir("drop");
    WavBuffer w;
    w.sampleRate = kSr; w.numChannels = 1; w.channels = {toneSource(200.0, 2.0, 0.3)->channels[0]};
    hem::project::writeWav(dir + "/pluck.wav", w, hem::project::WavFormat::Float32);
    hem::project::writeWav(dir + "/hat.wav", w, hem::project::WavFormat::Float32);
    hem::midi::MidiFile mf;
    for (const auto& n : riff()) mf.addNote(n);
    mf.writeToFile(dir + "/riff.mid");

    Desk d;
    addTone(d, "banjo", 220.0, 4.0);
    d.tick();
    const auto before = d.song();
    const auto spot = ArrangeEditor::spotAt(d.glue, d.bus, d.face.state(), d.x(5 * 96000 + 900), d.y(0));
    check(spot.row == 0 && spot.start == 5 * 96000, "DROP: the spot under the mouse is track 1, bar 6",
          "row " + std::to_string(spot.row) + ", sample " + std::to_string(spot.start));
    d.said = hem::project::dropFiles(d.glue, d.bus, {dir + "/pluck.wav", dir + "/hat.wav"}, spot.row, spot.start);
    d.tick();
    check(d.tracks() == 2 && d.clips(0) == 2 && d.at(0, 1).timelineStartSamples == 480000 && d.at(1).timelineStartSamples == 480000 &&
              d.tl().track(1).name() == "hat",
          "DROP: the first file lands on that track at that bar, the second on a new track", d.song() + " " + d.said);
    d.undo();
    check(d.song() == before && d.history().redoSteps() == 1, "UNDO: one step takes the dropped files off again", d.song());
    const auto off = ArrangeEditor::spotAt(d.glue, d.bus, d.face.state(), 1600.0, 400.0);
    d.said = hem::project::dropFiles(d.glue, d.bus, {dir + "/pluck.wav"}, off.row, off.start);
    d.tick();
    check(d.tracks() == 2 && d.at(1).timelineStartSamples == 0 && d.at(1).lengthSamples == 96000,
          "DROP: anywhere else on the window makes a new track at bar 1", d.song());
    d.said = hem::project::dropFiles(d.glue, d.bus, {dir + "/riff.mid"}, -1, 0);
    d.tick();
    check(d.glue.pianoRoll().size() == riff().size(), "DROP: a MIDI file goes into the piano roll", d.said);
    d.undo();
    check(d.glue.pianoRoll().empty() && d.history().redoSteps() == 1, "UNDO: and comes out again", d.said);
    d.said = hem::project::dropFiles(d.glue, d.bus, {dir + "/nothing.txt"}, -1, 0);
    check(d.said.find("nothing.txt") != std::string::npos, "DROP: a file it cannot use is named, not ignored", d.said);
}

// Every edit, then SAVE, then OPEN in a fresh app.
void saveOpenGates() {
    const std::string dir = freshDir("edit_save");
    Desk d;
    addTone(d, "banjo", 220.0, 8.0);
    addTone(d, "gone", 550.0, 8.0);
    addTone(d, "slide", 330.0, 8.0);
    addTone(d, "bass", 110.0, 8.0);
    d.tick();
    d.setKnob(1, MixerField::Fader, 0.2f);
    d.setKnob(2, MixerField::Fader, 0.5f);
    d.setKnob(3, MixerField::Pan, 0.7f);
    d.loadGain(1, 0.9);
    d.loadGain(2, 0.35);
    d.drag(d.x(48000), d.y(0), d.x(48000 + 96000), d.y(0));          // move
    d.splitAt(96000 + 192000, 0);                                      // split
    d.click(d.x(400000), d.y(0));
    d.drag(d.x(480000) - 2, d.y(0, 0.8), d.x(384000) - 2, d.y(0, 0.8));   // trim
    d.click(d.x(200000), d.y(2));
    d.drag(d.x(0) + 1, d.y(2, 0.05), d.x(60000) + 1, d.y(2, 0.05));       // fade
    d.click(d.x(200000), d.y(3));
    d.snap(false);
    d.drag(d.x(48000), d.y(3), d.x(48000 + 12345), d.y(3));            // free move
    hem::renameTrack(d.tl(), 2, "lap steel");
    d.tick();
    const auto steps = d.history().undoSteps();
    d.history().deleteTrack(d.glue, d.bus, 1);
    d.tick();
    check(steps == 8 && d.tracks() == 3, "SAVE/OPEN: seven edits and a deleted track are in the song",
          std::to_string(steps) + " steps (the first is adding the tracks), " + d.song());
    const auto song  = d.song();
    const auto sound = d.listen(10 * kSr);
    d.press(ParamId::FileSave, dir);
    const bool saved = d.status.find("Saved") != std::string::npos;

    Desk e;
    e.press(ParamId::FileOpen, dir);
    e.tick();
    check(saved && e.song() == song && steps == 8, "SAVE/OPEN: every edit is still there", e.song());
    check(e.tracks() == 3 && std::fabs(e.knob(1, MixerField::Fader) - 0.5f) < 1e-6f && std::fabs(e.knob(2, MixerField::Pan) - 0.7f) < 1e-6f &&
              e.rack(0).occupiedCount() == 0 && e.rack(1).occupiedCount() == 1 && e.rack(2).occupiedCount() == 0 &&
              std::fabs(e.rack(1).plugin(0)->parameter(fx::kGainParam) - 0.35) < 1e-6,
          "SAVE/OPEN: knobs and plugins are on the right tracks after a delete");
    check(steps == 8 && worst(e.listen(10 * kSr), sound) < 1e-6, "SAVE/OPEN: the opened song sounds the same",
          "biggest difference " + num(worst(e.listen(10 * kSr), sound)));
    check(steps == 8 && worst(d.bounce("edit_bounce"), e.bounce("edit_bounce2")) < 1e-6, "SAVE/OPEN: and bounces the same");
    check(steps == 8 && e.history().undoSteps() == 0, "SAVE/OPEN: an opened song starts with nothing to undo");
    std::size_t wavs = 0;
    std::error_code ec;
    for (const auto& f : fs::recursive_directory_iterator(dir, ec)) wavs += f.path().extension() == ".wav";
    check(steps == 8 && wavs == 3, "SAVE/OPEN: the two halves of a split share one sound file", std::to_string(wavs) + " files for 3 recordings");
}

// Riff Lab repairs the riff on track 1; the edits made to it must survive.
void riffGates() {
    Desk d;
    addTone(d, "riff", 220.0, 4.0);
    d.tick();
    d.drag(d.x(0) + 2, d.y(0, 0.8), d.x(48000) + 2, d.y(0, 0.8));       // trim one second
    const auto trimmed = d.at(0);
    d.bus.set(ParamId::RiffRepair_TdPsolaTune, 2.0f);
    d.glue.settleRiffLab(d.bus);
    d.tick();
    check(trimmed.sourceOffsetSamples == 48000 && std::llabs(d.at(0).sourceOffsetSamples - 48000) <= 2 &&
              std::llabs(d.at(0).lengthSamples - 144000) <= 2 && d.at(0).timelineStartSamples == 48000,
          "RIFF LAB: a trimmed riff stays trimmed when a Riff Lab knob turns", text(d.at(0)));
    d.splitAt(96000, 0);
    const auto cut = d.song();
    d.bus.set(ParamId::RiffRepair_TdPsolaTune, 3.0f);
    d.glue.settleRiffLab(d.bus);
    d.tick();
    check(d.clips(0) == 2 && d.song() == cut && d.tl().track(0).clips()[0].source == d.tl().track(0).clips()[1].source,
          "RIFF LAB: both halves of a split riff follow the knob", d.song());
    const std::string dir = freshDir("riff_save");
    d.press(ParamId::FileSave, dir);
    const auto sound = d.listen(4 * kSr);
    Desk e;
    e.press(ParamId::FileOpen, dir);
    e.glue.settleRiffLab(e.bus);
    e.tick();
    check(d.clips(0) == 2 && e.song() == cut && worst(e.listen(4 * kSr), sound) < 1e-3,
          "RIFF LAB: SAVE and OPEN: the repair is not done twice", "biggest difference " + num(worst(e.listen(4 * kSr), sound)));
    d.bus.set(ParamId::RiffRepair_TdPsolaTune, 0.0f);
    d.glue.settleRiffLab(d.bus);
    d.tick();
    d.undo();
    check(!d.said.empty() && d.clips(0) == 1 && d.at(0).sourceOffsetSamples == trimmed.sourceOffsetSamples && d.at(0).lengthSamples == trimmed.lengthSamples &&
              d.tl().track(0).clips()[0].source->repairedFrom == nullptr,
          "RIFF LAB: knob back at zero, then undo: the trimmed original, sample for sample", d.song());
    d.undo();
    check(d.at(0).lengthSamples == 192000 && d.history().undoSteps() == 1, "RIFF LAB: its own re-renders are not undo steps",
          std::to_string(d.history().undoSteps()) + " step left (adding the riff)");
}

// ---- While the song plays ------------------------------------------------------

void clickGates() {
    // The clip under the playhead is pushed half a wave later: the sound has
    // to change, but it must not click.
    Session s;
    addTone(s, "tone", kHz, 20.0, kLevel);
    double jump = 0.0, calm = 0.0;
    {
        Playing p(s);
        p.run(kSr / 2);
        const auto before = static_cast<std::size_t>(p.frames.load());
        s.glue.timeline().track(0).clips()[0].clip.placement().sourceOffsetSamples = 109;
        s.glue.timeline().rebuildSnapshot();
        p.run(kSr / 4);
        p.finish();
        calm = worstJump(p.left, 2400, before);
        jump = worstJump(p.left, before > 512 ? before - 512 : 0, p.left.size());
    }
    check(jump < 20.0 * calm && calm > 0.0, "EDIT PLAYING: changing the clip under the playhead does not click",
          "jump " + num(jump) + ", the tone's own " + num(calm));
}

// Each edit made while a steady tone plays, right where the playhead is.
void playingGates() {
    struct Edit { const char* name; std::function<bool(Desk&, std::int64_t)> run; };
    const auto first = [](Desk& d) { return d.clips(0) ? d.tl().track(0).clips()[0].id : 0; };
    const Edit edits[] = {
        {"moving the clip", [&](Desk& d, std::int64_t now) { return now > 0 && hem::moveClip(d.tl(), first(d), 0, 109); }},
        {"trimming its start past the playhead", [&](Desk& d, std::int64_t now) { return hem::trimClipStart(d.tl(), first(d), now + 40000); }},
        {"trimming its end before the playhead", [&](Desk& d, std::int64_t now) { return hem::trimClipEnd(d.tl(), first(d), now - 5000); }},
        {"splitting at the playhead", [&](Desk& d, std::int64_t now) { return hem::splitClip(d.tl(), first(d), now + 200) != 0; }},
        {"fading", [&](Desk& d, std::int64_t now) { return hem::setClipFades(d.tl(), first(d), static_cast<double>(now) * 2.0, 0.0); }},
        {"deleting the clip", [&](Desk& d, std::int64_t) { return hem::removeClip(d.tl(), first(d)); }},
        {"deleting the track", [&](Desk& d, std::int64_t) { return d.history().deleteTrack(d.glue, d.bus, 0); }},
        {"a clip that ends mid-sound", [&](Desk& d, std::int64_t now) { return hem::trimClipEnd(d.tl(), first(d), now + 15000); }},
    };
    for (const auto& e : edits) {
        Desk d;
        addTone(d, "tone", kHz, 20.0, kLevel);
        d.setKnob(0, MixerField::Fader, 0.6f);       // not at default: a reset knob would be heard
        d.setKnob(0, MixerField::Solo, 1.0f);
        d.tick();
        bool did = false, undone = false;
        double calm = 0.0, jump = 0.0;
        {
            Playing p(d);
            p.run(kSr / 2);
            const auto a = static_cast<std::size_t>(p.frames.load());
            did  = e.run(d, static_cast<std::int64_t>(a));
            d.history().capture(d.glue, d.bus);
            p.run(kSr / 2);
            undone = d.history().undo(d.glue, d.bus).starts_with("[UNDO] Undid") && d.clips(0) == 1 && d.at(0).lengthSamples == 960000;
            p.run(kSr / 3);
            p.finish();                              // only now is p.left ours to read
            calm = worstJump(p.left, 2400, a - 512);
            jump = worstJump(p.left, a > 512 ? a - 512 : 0, p.left.size());
        }
        check(did && undone && calm > 0.0 && jump < 20.0 * calm,
              ("EDIT PLAYING: no click from " + std::string(e.name) + ", nor from undoing it").c_str(),
              (did ? "" : "the edit did nothing; ") + std::string("jump ") + num(jump) + ", the tone's own " + num(calm));
    }
}

// Whatever is done to other tracks, a track that is left alone must play on
// without one sample changed.
void untouchedGates() {
    const auto record = [](bool edit, int& done) {
        Desk d;
        addTone(d, "steady", kHz, 20.0, kLevel);
        addTone(d, "busy", 330.0, 20.0);
        d.setKnob(1, MixerField::Fader, 0.0f);       // silent: only what it does to its neighbour counts
        d.loadGain(1, 0.5);
        d.tick();
        const auto id = d.tl().track(1).clips()[0].id;
        Playing p(d);
        p.run(9600);
        for (int i = 0; i < 40; ++i) {
            if (edit) {
                // Five edits, then five undos, four times over.
                if (i % 10 == 0)      done += hem::moveClip(d.tl(), id, 1, 4800 * (i + 1));
                else if (i % 10 == 1) done += hem::splitClip(d.tl(), id, d.at(1).timelineStartSamples + 90000) != 0;
                else if (i % 10 == 2) done += hem::trimClipEnd(d.tl(), id, d.at(1).timelineStartSamples + 50000);
                else if (i % 10 == 3) done += hem::setClipFades(d.tl(), id, 9000.0, 3000.0);
                else if (i % 10 == 4) done += d.history().deleteTrack(d.glue, d.bus, 1);
                else                  done += d.history().undo(d.glue, d.bus).starts_with("[UNDO] Undid");
            }
            p.run(2400);
        }
        p.finish();
        return p.left;
    };
    int done = 0, none = 0;
    const auto calm = record(false, none);
    const auto busy = record(true, done);
    double d = 0.0;
    const std::size_t n = std::min(calm.size(), busy.size());
    for (std::size_t i = 0; i < n; ++i) d = std::max(d, std::fabs(static_cast<double>(calm[i]) - static_cast<double>(busy[i])));
    check(done == 40 && n > static_cast<std::size_t>(2 * kSr) && d < 1e-6,
          "EDIT PLAYING: 40 edits on one track do not change a sample of the track next to it",
          std::to_string(done) + " edits, biggest difference " + num(d));
}

} // namespace

void runEditGates() {
    clipGates();
    trackGates();
    buttonGates();
    snapGates();
    rollSnapGates();
    recordingGates();
    manyTracksGates();
    dropGates();
    saveOpenGates();
    riffGates();
    clickGates();
    playingGates();
    untouchedGates();
}

} // namespace hem::test
