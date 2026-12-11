// Control gates: every knob, fader and slider sweeps continuously through
// its range under the pointer, every button behaves as its kind says, and
// every on-screen control owns its own parameter (no two strips share a
// fader). The pointer is driven through ControlInput exactly as the app
// window drives it, in canvas coordinates.

#include "AllocProbe.hpp"
#include "TestKit.hpp"

#include "audio/AudioIo.hpp"
#include "core/DbHelpers.hpp"
#include "daw/Timeline.hpp"
#include "dsp/Yin.hpp"
#include "midi/PatternForge.hpp"
#include "ui/ControlInput.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/HitTest.hpp"
#include "ui/ParamBus.hpp"
#include "ui/PixelBuffer.hpp"
#include "ui/Renderer.hpp"
#include "ui/Theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace hem::test {

namespace {

using namespace hem::ui;

const ControlDecl* byName(std::string_view name) {
    std::size_t n = 0;
    const auto* m = controlManifest(n);
    for (std::size_t i = 0; i < n; ++i)
        if (m[i].name == name) return &m[i];
    return nullptr;
}

// The control with this name on this tab (top-strip names repeat per tab).
const ControlDecl* onTab(Tab t, std::string_view name) {
    std::size_t n = 0;
    const auto* m = controlManifest(n);
    for (std::size_t i = 0; i < n; ++i)
        if (m[i].tab == t && m[i].name == name) return &m[i];
    return nullptr;
}

double cx(const ControlDecl& c) { return c.rect.x + c.rect.w * 0.5; }
double cy(const ControlDecl& c) { return c.rect.y + c.rect.h * 0.5; }

std::string fmt(float v) { return std::to_string(v); }

// ---------------------------------------------------------------------------

void gate_Manifest_EveryControlOwnsItsParameter() {
    std::size_t n = 0;
    const auto* m = controlManifest(n);
    ParamBus bus;

    // Every control has a definition and a way to be operated.
    int unbound = 0;
    std::string firstUnbound;
    for (std::size_t i = 0; i < n; ++i) {
        if (!paramSpec(m[i].param).known || controlKind(m[i]) == ControlKind::None) {
            if (unbound++ == 0) firstUnbound = std::string(m[i].name);
        }
    }
    check(unbound == 0, "Every control on every tab has a defined parameter and a control kind",
          std::to_string(unbound) + " unbound, first: " + firstUnbound);

    // Within one tab (and one mixer bank) two controls may share a
    // parameter only if they are radio buttons choosing different values.
    int clashes = 0;
    std::string firstClash;
    for (int bank = 0; bank < kMixerBanks; ++bank) {
        bus.set(ParamId::Mixer_BankSelect, static_cast<float>(bank));
        for (int t = 0; t < 5; ++t) {
            std::map<int, const ControlDecl*> seen;
            for (std::size_t i = 0; i < n; ++i) {
                if (static_cast<int>(m[i].tab) != t) continue;
                const ParamId p = resolveParam(m[i], bus);
                if (p == ParamId::None) continue;
                auto [it, fresh] = seen.emplace(static_cast<int>(p), &m[i]);
                if (fresh) continue;
                const ControlDecl* other = it->second;
                const bool radioPair = controlKind(m[i]) == ControlKind::Radio &&
                                       controlKind(*other) == ControlKind::Radio &&
                                       m[i].value != other->value;
                if (!radioPair && clashes++ == 0)
                    firstClash = std::string(m[i].name) + " vs " + std::string(other->name);
            }
        }
    }
    check(clashes == 0, "No two controls on a tab drive the same parameter (all banks)",
          std::to_string(clashes) + " clashes, first: " + firstClash);

    // The 32 timeline channels and 3 buses each get their own strip in
    // exactly one bank slot; the empty slots of the last bank are unbound.
    std::set<int> strips;
    int emptySlots = 0;
    const ControlDecl* fader1 = byName("Mixer.Ch1.Fader");
    for (int bank = 0; bank < kMixerBanks; ++bank) {
        bus.set(ParamId::Mixer_BankSelect, static_cast<float>(bank));
        for (int slot = 0; slot < kMixerVisibleStrips; ++slot) {
            ControlDecl c = *fader1;
            c.slot = slot;
            const ParamId p = resolveParam(c, bus);
            if (p == ParamId::None) { ++emptySlots; continue; }
            strips.insert(mixerStripOf(p));
        }
    }
    check(strips.size() == static_cast<std::size_t>(kMixerStrips) && emptySlots == 5,
          "Mixer banks reach all 35 strips (32 tracks + beat bus + 2 returns), each once",
          "strips=" + std::to_string(strips.size()) + " empty=" + std::to_string(emptySlots));

    // Defaults come from the parameter definitions.
    int wrong = 0;
    std::string firstWrong;
    for (std::size_t i = 0; i < n; ++i) {
        const ParamId p = resolveParam(m[i], ParamBus{});
        if (p == ParamId::None) continue;
        const ParamSpec s = paramSpec(p);
        ParamBus fresh;
        if (fresh.get(p) != s.def && wrong++ == 0) firstWrong = std::string(m[i].name);
    }
    check(wrong == 0, "Every control starts at its declared default",
          std::to_string(wrong) + " wrong, first: " + firstWrong);
}

void gate_Knob_SweepsContinuously() {
    ParamBus     bus;
    ControlInput in(bus);
    const ControlDecl* k = byName("Phys.SubWeight");   // 0..1, default 0.7
    const ParamId p = k->param;

    bus.set(p, 0.2f);
    in.press(Tab::InstrumentForge, cx(*k), cy(*k));
    const bool noJump = bus.get(p) == 0.2f;

    // Drag up 100 px in 1 px steps: 100 distinct, rising values.
    std::vector<float> path;
    for (int i = 1; i <= 100; ++i) {
        in.move(cx(*k), cy(*k) - i);
        path.push_back(bus.get(p));
    }
    const std::set<float> distinct(path.begin(), path.end());
    const bool rising = std::is_sorted(path.begin(), path.end()) &&
                        std::adjacent_find(path.begin(), path.end()) == path.end();
    const float after100 = bus.get(p);
    check(noJump && distinct.size() == 100 && rising,
          "Knob: grabbing it does not move it; a slow drag passes through 100 distinct values",
          "distinct=" + std::to_string(distinct.size()));
    check(std::fabs(after100 - 0.7f) < 1e-4f,
          "Knob: 100 px up moves it half its range (200 px = full sweep)",
          "0.2 -> " + fmt(after100));

    // Past the top it clamps, and coming back down responds immediately.
    in.move(cx(*k), cy(*k) - 1000);
    const float top = bus.get(p);
    in.move(cx(*k), cy(*k) - 1000 + 20);
    const float backDown = bus.get(p);
    check(top == 1.0f && std::fabs(backDown - 0.9f) < 1e-4f,
          "Knob: clamps at maximum and reverses without dead travel",
          "top=" + fmt(top) + " then 20 px down=" + fmt(backDown));
    in.move(cx(*k), cy(*k) + 5000);
    check(bus.get(p) == 0.0f, "Knob: clamps at minimum", fmt(bus.get(p)));

    // The drag keeps hold of the knob after the pointer leaves its rect.
    in.move(cx(*k) + 400, cy(*k) + 5000 - 40);
    check(std::fabs(bus.get(p) - 0.2f) < 1e-4f,
          "Knob: keeps tracking when the pointer leaves the knob during a drag",
          fmt(bus.get(p)));
    in.release();
    in.move(cx(*k), cy(*k) - 300);
    check(std::fabs(bus.get(p) - 0.2f) < 1e-4f, "Knob: released, pointer movement no longer changes it");

    // Shift = fine: 100 px moves a twentieth of the range.
    bus.set(p, 0.5f);
    in.press(Tab::InstrumentForge, cx(*k), cy(*k), {true});
    in.move(cx(*k), cy(*k) - 100, {true});
    in.release();
    check(std::fabs(bus.get(p) - 0.55f) < 1e-4f, "Knob: Shift-drag is 10x finer",
          "0.5 -> " + fmt(bus.get(p)));

    // Units: BPM is not a knob here, but a dB knob is. Mixer EQ is
    // -15..+15 dB: 100 px up from 0 dB lands on +15? No: half the 30 dB
    // range = +15 dB from the centre... from 0 dB, 100 px = +15 dB.
    const ControlDecl* eq = byName("Mixer.Ch1.EqLf");
    const ParamId eqP = resolveParam(*eq, bus);
    in.press(Tab::ConsoleMixer, cx(*eq), cy(*eq));
    in.move(cx(*eq), cy(*eq) - 40);
    const float plus6 = bus.get(eqP);
    in.release();
    check(std::fabs(plus6 - 6.0f) < 1e-3f,
          "EQ knob works in dB: 40 px up from 0 dB gives +6 dB",
          fmt(plus6) + " dB");

    // A stepped knob only ever lands on whole steps.
    const ControlDecl* steps = byName("Ace.InferenceSteps");
    in.press(Tab::AceStepStudio, cx(*steps), cy(*steps));
    bool whole = true;
    std::set<float> vals;
    for (int i = 1; i <= 60; ++i) {
        in.move(cx(*steps), cy(*steps) - i);
        const float v = bus.get(steps->param);
        whole = whole && v == std::round(v);
        vals.insert(v);
    }
    in.release();
    check(whole && vals.size() > 20,
          "Stepped knob (inference steps): only whole numbers, and many of them along a drag",
          std::to_string(vals.size()) + " values");
}

void gate_Fader_FollowsThePointer() {
    ParamBus     bus;
    ControlInput in(bus);
    const ControlDecl* f = byName("Mixer.Ch1.Fader");
    const ParamId p = resolveParam(*f, bus);
    const int travel = controlTravelPx(*f);

    in.press(Tab::ConsoleMixer, cx(*f), cy(*f));
    const float start = bus.get(p);
    in.move(cx(*f), cy(*f) + 50);
    const float down50 = bus.get(p);
    check(start == 0.75f &&
          std::fabs((start - down50) - 50.0f / static_cast<float>(travel)) < 1e-4f,
          "Fader: the value moves exactly with the cap (50 px down = 50/travel of the range)",
          fmt(start) + " -> " + fmt(down50) + " travel=" + std::to_string(travel));

    // Pull it to the bottom (the drag clamps there), then sweep up the
    // whole travel one pixel at a time.
    in.move(cx(*f), cy(*f) + 2000);
    in.move(cx(*f), cy(*f) + 2000 - 1);
    in.move(cx(*f), cy(*f) + 2000);
    std::set<float> vals;
    for (int i = 0; i <= travel; ++i) {
        in.move(cx(*f), cy(*f) + 2000 - i);
        vals.insert(bus.get(p));
    }
    in.move(cx(*f), cy(*f) - 2000);
    const float top = bus.get(p);
    in.move(cx(*f), cy(*f) + 2000);
    const float bottom = bus.get(p);
    in.release();
    check(vals.size() == static_cast<std::size_t>(travel) + 1 && top == 1.0f && bottom == 0.0f,
          "Fader: one distinct level per pixel of travel, clamped at top and bottom",
          std::to_string(vals.size()) + " levels");

    // Horizontal slider: the 13 ACE-Step stem faders.
    const ControlDecl* s = byName("Ace.Stem4.Fader");
    const int sTravel = controlTravelPx(*s);
    in.press(Tab::AceStepStudio, cx(*s), cy(*s));
    in.move(cx(*s) - 30, cy(*s));
    in.release();
    check(std::fabs(bus.get(s->param) - (0.75f - 30.0f / static_cast<float>(sTravel))) < 1e-4f,
          "Stem slider: dragging left lowers it by exactly the distance moved",
          fmt(bus.get(s->param)));
    check(bus.get(byName("Ace.Stem5.Fader")->param) == 0.75f,
          "Stem slider: the neighbouring stem fader did not move");

    // Right-click puts a fader back where it started.
    in.resetToDefault(Tab::AceStepStudio, cx(*s), cy(*s));
    check(bus.get(s->param) == 0.75f, "Right-click resets a slider to its default");

    // Scroll wheel: 5 notches up = 10% of the range.
    bus.set(p, 0.5f);
    in.wheel(Tab::ConsoleMixer, cx(*f), cy(*f), 5.0);
    check(std::fabs(bus.get(p) - 0.6f) < 1e-4f, "Scroll wheel nudges a fader 2% per notch",
          fmt(bus.get(p)));

    // The pitch wheel springs back to centre on release.
    const ControlDecl* pw = byName("Keyboard.Pitch.Wheel");
    in.press(Tab::InstrumentForge, cx(*pw), cy(*pw));
    in.move(cx(*pw), cy(*pw) - 10);
    const float bent = bus.get(ParamId::Keyboard_Pitch);
    in.release();
    check(bent > 0.0f && bus.get(ParamId::Keyboard_Pitch) == 0.0f,
          "Pitch wheel: bends while held, springs back to centre on release",
          "held=" + fmt(bent));
}

void gate_Buttons_BehaveByKind() {
    ParamBus     bus;
    ControlInput in(bus);

    // Momentary: one press, one event.
    const ControlDecl* play = onTab(Tab::ArrangeRiffLab, "Transport.Play");
    in.press(Tab::ArrangeRiffLab, cx(*play), cy(*play));
    in.release();
    const bool once = bus.consume(ParamId::TransportPlay) && !bus.consume(ParamId::TransportPlay);
    check(once, "PLAY button: one click = exactly one play command");

    // Toggle: click on, click off.
    const ControlDecl* metro = onTab(Tab::ArrangeRiffLab, "Transport.Metronome");
    in.press(Tab::ArrangeRiffLab, cx(*metro), cy(*metro)); in.release();
    const float on = bus.get(ParamId::TransportMetronome);
    in.press(Tab::ArrangeRiffLab, cx(*metro), cy(*metro)); in.release();
    check(on == 1.0f && bus.get(ParamId::TransportMetronome) == 0.0f,
          "Metronome button latches on, then off");

    // Radio: the three physical-model modes select 0/1/2.
    const ControlDecl* bowed = byName("Phys.ModeBowed");
    const ControlDecl* sub   = byName("Phys.Mode808");
    in.press(Tab::InstrumentForge, cx(*bowed), cy(*bowed)); in.release();
    const float m1 = bus.get(ParamId::Phys_Mode);
    in.press(Tab::InstrumentForge, cx(*sub), cy(*sub)); in.release();
    check(m1 == 1.0f && bus.get(ParamId::Phys_Mode) == 2.0f,
          "Mode buttons select one model at a time (banjo / fiddle / 808)");

    // Cycle: step resolution 1/8 -> 1/16 -> 1/32 -> 1/8.
    const ControlDecl* res = byName("Beat.StepResolution");
    std::vector<float> seq;
    for (int i = 0; i < 3; ++i) {
        in.press(Tab::BeatPianoRoll, cx(*res), cy(*res)); in.release();
        seq.push_back(bus.get(ParamId::Beat_StepResolution));
    }
    check(seq == std::vector<float>{2.0f, 0.0f, 1.0f},
          "Step-resolution button cycles 1/32, 1/8, 1/16",
          fmt(seq[0]) + "," + fmt(seq[1]) + "," + fmt(seq[2]));

    // Step pads: each pad is its own step.
    const ControlDecl* pad = byName("Beat.L2.S5");
    in.press(Tab::BeatPianoRoll, cx(*pad), cy(*pad)); in.release();
    check(bus.get(beatStepParam(2, 5)) == 1.0f && bus.get(beatStepParam(2, 6)) == 0.0f &&
          bus.get(beatStepParam(1, 5)) == 0.0f,
          "Step pad: lights only lane 3 step 6, not its neighbours");
}

void gate_Keyboard_OneKeyPerNote() {
    // 49 keys: C1 (24) .. C5 (72), every note once.
    std::size_t n = 0;
    const auto* m = controlManifest(n);
    std::set<int> notes;
    int keys = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (m[i].sprite != SpriteKind::PianoWhiteKey && m[i].sprite != SpriteKind::PianoBlackKey)
            continue;
        ++keys;
        notes.insert(static_cast<int>(m[i].param) - kKeyboardKeyParamBase);
    }
    check(keys == 49 && notes.size() == 49 && *notes.begin() == 24 && *notes.rbegin() == 72,
          "Keyboard: 49 keys, C1..C5, each a different note",
          std::to_string(keys) + " keys, " + std::to_string(notes.size()) + " notes");

    ParamBus     bus;
    ControlInput in(bus);
    const ControlDecl* c1 = byName("Keyboard.White0");
    const ControlDecl* d1 = byName("Keyboard.White1");
    in.press(Tab::InstrumentForge, cx(*c1), cy(*c1));
    const bool cOn = bus.get(keyboardKeyParam(24)) == 1.0f;
    in.move(cx(*d1), cy(*d1));
    const bool slid = bus.get(keyboardKeyParam(24)) == 0.0f && bus.get(keyboardKeyParam(26)) == 1.0f;
    in.release();
    check(cOn && slid && bus.get(keyboardKeyParam(26)) == 0.0f,
          "Keyboard: key sounds while held, sliding plays the next key, release stops it");
}

void gate_Mixer_BanksAndInspector() {
    ParamBus     bus;
    ControlInput in(bus);

    // Bank 1: drag channel 1 fader down.
    const ControlDecl* f1 = byName("Mixer.Ch1.Fader");
    in.press(Tab::ConsoleMixer, cx(*f1), cy(*f1));
    in.move(cx(*f1), cy(*f1) + 100);
    in.release();
    const float ch1 = bus.get(mixerParam(0, MixerField::Fader));

    // Bank 2 (CH 9-16): the same on-screen fader is now channel 9.
    const ControlDecl* bank2 = byName("Mixer.Bank.CH9-16");
    in.press(Tab::ConsoleMixer, cx(*bank2), cy(*bank2)); in.release();
    in.press(Tab::ConsoleMixer, cx(*f1), cy(*f1));
    in.move(cx(*f1), cy(*f1) - 30);
    in.release();
    const float ch9 = bus.get(mixerParam(8, MixerField::Fader));
    check(ch1 < 0.75f && bus.get(mixerParam(0, MixerField::Fader)) == ch1 && ch9 > 0.75f &&
          bus.get(mixerParam(1, MixerField::Fader)) == 0.75f,
          "Mixer: every channel has its own fader; bank 2 moves channel 9, channel 1 keeps its level",
          "ch1=" + fmt(ch1) + " ch9=" + fmt(ch9));

    // Track inspector on Tab 1 edits the selected track's strip.
    bus.set(ParamId::Session_SelectedTrack, 3.0f);
    const ControlDecl* mute = byName("Track.Mute");
    const ControlDecl* sendA = byName("Track.SendA.Reverb");
    in.press(Tab::ArrangeRiffLab, cx(*mute), cy(*mute)); in.release();
    // Send A is a slider in the ACE box: drag it 40 % of its travel.
    in.press(Tab::ArrangeRiffLab, cx(*sendA), cy(*sendA));
    in.move(cx(*sendA) + 0.4 * controlTravelPx(*sendA), cy(*sendA));
    in.release();
    check(bus.get(mixerParam(3, MixerField::Mute)) == 1.0f &&
          std::fabs(bus.get(mixerParam(3, MixerField::AuxA)) - 0.4f) < 1e-4f &&
          bus.get(mixerParam(0, MixerField::Mute)) == 0.0f,
          "Track inspector: mute and Send A act on the selected track (4) only");

    // ...and the Mixer tab shows the same value for that channel.
    in.press(Tab::ConsoleMixer, cx(*byName("Mixer.Bank.CH1-8")), cy(*byName("Mixer.Bank.CH1-8")));
    in.release();
    const ParamId shown = resolveParam(*byName("Mixer.Ch4.Mute"), bus);
    check(shown == mixerParam(3, MixerField::Mute) && bus.get(shown) == 1.0f,
          "Mixer tab channel 4 mute shows the mute set from the track inspector");
}

void gate_Renderer_ShowsTheValue() {
    Renderer r("faceplates");
    r.ensureAssetsLoaded();
    PixelBuffer a(kCanvasWidth, kCanvasHeight), b(kCanvasWidth, kCanvasHeight);

    struct Case { Tab tab; const char* name; float v1, v2; };
    const Case cases[] = {
        {Tab::InstrumentForge, "Phys.SubWeight",  0.40f, 0.45f},   // knob, both below 0.5
        {Tab::ConsoleMixer,    "Mixer.Ch3.Fader", 0.20f, 0.30f},   // vertical fader
        {Tab::AceStepStudio,   "Ace.Stem2.Fader", 0.60f, 0.70f},   // horizontal slider
    };
    for (const auto& k : cases) {
        const ControlDecl* c = byName(k.name);
        ParamBus bus;
        const ParamId p = resolveParam(*c, bus);
        bus.set(p, k.v1);
        r.paintTab(k.tab, bus, a);
        bus.set(p, k.v2);
        r.paintTab(k.tab, bus, b);
        long diff = 0, outside = 0;
        for (int y = 0; y < kCanvasHeight; ++y)
            for (int x = 0; x < kCanvasWidth; ++x) {
                const auto pa = a.getPixel(x, y), pb = b.getPixel(x, y);
                if (pa.r == pb.r && pa.g == pb.g && pa.b == pb.b) continue;
                ++diff;
                // The control's own art: its rect plus the value arc /
                // cap overhang around it.
                const Rect rc = Renderer::artBounds(*c);
                if (x < rc.x || x >= rc.x + rc.w || y < rc.y || y >= rc.y + rc.h) ++outside;
            }
        check(diff > 20 && outside == 0,
              (std::string("Screen: a small move of ") + k.name +
               " redraws it at the new position, and nothing else").c_str(),
              std::to_string(diff) + " px changed, " + std::to_string(outside) + " outside");
    }
}

void gate_Engine_ReadsPerStripControls() {
    // The Beat Forge instruments play through the BEAT bus strip.
    const auto render = [](float beatFader, bool beatMute) {
        ParamBus bus;
        hem::ui::EngineGlue glue(48000.0);
        bus.set(mixerParam(kMixerStripBeatBus, MixerField::Fader), beatFader);
        bus.set(mixerParam(kMixerStripBeatBus, MixerField::Mute), beatMute ? 1.0f : 0.0f);
        // Isolate the fader from the beat groove: plain 0.5 velocity, no
        // accent (which would push the +5 dB case into the master limiter).
        bus.set(ParamId::Beat_VelocityAccent, 0.0f);
        bus.fire(ParamId::TransportPlay);
        glue.sync(bus);
        hem::audio::AudioIo io(48000.0, 512, glue, bus);
        std::vector<float> out(48000 * 2);
        io.process(nullptr, out.data(), 48000);
        float pk = 0.0f;
        for (float s : out) pk = std::max(pk, std::fabs(s));
        return pk;
    };
    // Fader taper: 0.75 is unity, half that position is a quarter of
    // the level (-12 dB), the top is +5 dB.
    const float unity = render(0.75f, false);
    const float low   = render(0.375f, false);
    const float top   = render(1.0f, false);
    const float muted = render(0.75f, true);
    check(unity > 0.01f && std::fabs(low / unity - 0.25f) < 0.005f &&
          std::fabs(20.0f * std::log10(top / unity) - 5.0f) < 0.1f && muted == 0.0f,
          "Beat bus fader: unity at its default, -12 dB at half way, +5 dB at the top; mute silences it",
          "unity=" + fmt(unity) + " half=" + fmt(low) + " top=" + fmt(top) + " muted=" + fmt(muted));

    // Record arm comes from any track's own arm button.
    ParamBus bus;
    check(bus.firstArmedTrack() == -1, "No track armed by default");
    bus.set(mixerParam(6, MixerField::RecArm), 1.0f);
    check(bus.firstArmedTrack() == 6, "Arming track 7 makes it the record target");

    // The inspector's arm button is the selected track's arm switch.
    ParamBus b2;
    b2.set(ParamId::Session_SelectedTrack, 4.0f);
    b2.set(ParamId::Track_RecordArm, 1.0f);
    const bool same = b2.get(mixerParam(4, MixerField::RecArm)) == 1.0f && b2.firstArmedTrack() == 4;
    b2.set(ParamId::Session_SelectedTrack, 2.0f);
    check(same && b2.get(ParamId::Track_RecordArm) == 0.0f,
          "Inspector arm button arms the selected track (5), and shows track 3's own state when 3 is selected");
}

// Two tracks of constant DC (track 1 = 0.2, track 2 = 0.1), beat off, so
// every sample of the output is predictable.
struct MixRig {
    ParamBus                 bus;
    hem::ui::EngineGlue      glue{48000.0};
    hem::audio::AudioIo      io{48000.0, 512, glue, bus};

    MixRig() {
        auto edit = glue.editBeatPattern();
        for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
            for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps)
                st.on = false;
    }
    void addDc(float level) {
        auto src = std::make_shared<hem::SourceBuffer>();
        src->sampleRate  = 48000;
        src->numChannels = 1;
        src->channels.assign(1, std::vector<float>(480000, level));
        hem::ClipPlacement pl;
        pl.lengthSamples = 480000;
        auto& tl = glue.timeline();
        tl.addClipToTrack(tl.addTrack("DC"), src, pl);
    }
    void start() { bus.fire(ParamId::TransportPlay); glue.sync(bus); }
    std::vector<float> render(std::size_t frames) {
        glue.sync(bus);
        std::vector<float> out(frames * 2);
        io.process(nullptr, out.data(), frames);
        return out;
    }
};

void gate_Mixer_StripsShapeTheirOwnTrack() {
    const float c = static_cast<float>(std::cos(3.14159265358979 / 4.0));   // centre pan law
    MixRig rig;
    rig.addDc(0.2f);
    rig.addDc(0.1f);
    rig.start();
    const auto at = [](const std::vector<float>& v) { return std::make_pair(v[v.size() - 2], v.back()); };
    const auto near = [](float a, float b) { return std::fabs(a - b) < 1e-5f; };

    auto [l0, r0] = at(rig.render(1024));
    check(near(l0, 0.3f * c) && near(r0, 0.3f * c),
          "Mixer: default strips are unity (fader at 0.75 = 0 dB)", fmt(l0));

    rig.bus.set(mixerParam(0, MixerField::Fader), 0.375f);              // -12 dB on track 1 only
    auto [l1, r1] = at(rig.render(1024));
    check(near(l1, (0.2f * 0.25f + 0.1f) * c),
          "Mixer: channel 1 fader at half way turns only track 1 down by 12 dB", fmt(l1));

    rig.bus.set(mixerParam(0, MixerField::Fader), 0.75f);
    rig.bus.set(mixerParam(1, MixerField::Gain), 6.0f);                  // +6 dB trim on track 2
    auto [l2, r2] = at(rig.render(1024));
    check(near(l2, (0.2f + 0.1f * hem::dbToLinear(6.0f)) * c),
          "Mixer: channel 2 gain trim (+6 dB) raises only track 2", fmt(l2));
    rig.bus.set(mixerParam(1, MixerField::Gain), 0.0f);

    rig.bus.set(mixerParam(0, MixerField::Pan), 1.0f);                    // track 1 hard right
    auto [l3, r3] = at(rig.render(1024));
    check(near(l3, 0.1f * c) && near(r3, 0.2f + 0.1f * c),
          "Mixer: channel 1 pan hard right moves track 1 fully to the right",
          "L=" + fmt(l3) + " R=" + fmt(r3));
    rig.bus.set(mixerParam(0, MixerField::Pan), 0.0f);

    rig.bus.set(mixerParam(0, MixerField::Phase), 1.0f);
    auto [l4, r4] = at(rig.render(1024));
    check(near(l4, (-0.2f + 0.1f) * c), "Mixer: channel 1 phase flips only track 1", fmt(l4));
    rig.bus.set(mixerParam(0, MixerField::Phase), 0.0f);

    rig.bus.set(mixerParam(1, MixerField::Mute), 1.0f);
    auto [l5, r5] = at(rig.render(1024));
    check(near(l5, 0.2f * c), "Mixer: channel 2 mute silences only track 2", fmt(l5));
    rig.bus.set(mixerParam(1, MixerField::Mute), 0.0f);

    rig.bus.set(mixerParam(1, MixerField::Solo), 1.0f);
    auto [l6, r6] = at(rig.render(1024));
    check(near(l6, 0.1f * c), "Mixer: channel 2 solo leaves only track 2", fmt(l6));
    rig.bus.set(mixerParam(1, MixerField::Solo), 0.0f);
    rig.render(1024);

    // A mute is a ramp across one block, not a step.
    const auto before = rig.render(512);
    rig.bus.set(mixerParam(0, MixerField::Mute), 1.0f);
    const auto during = rig.render(512);
    float worst = 0.0f, prev = before[before.size() - 2];
    for (std::size_t i = 0; i < during.size(); i += 2) {
        worst = std::max(worst, std::fabs(during[i] - prev));
        prev = during[i];
    }
    const auto after = rig.render(512);
    // The master limiter delays everything by its look-ahead, so the ramp
    // straddles `during` and `after`: check the steps across both.
    for (std::size_t i = 0; i < after.size(); i += 2) {
        worst = std::max(worst, std::fabs(after[i] - prev));
        prev = after[i];
    }
    const auto lat = static_cast<std::size_t>(rig.io.latencyFrames());
    check(worst < 0.2f * c / 400.0f && near(after[2 * lat], 0.1f * c) && near(after[after.size() - 2], 0.1f * c),
          "Mixer: mute fades out over one block with no step (no click)",
          "largest step=" + std::to_string(worst));

    // The mixer adds no heap activity to the audio callback.
    for (int i = 0; i < 200; ++i) {
        rig.bus.set(mixerParam(i % 2, MixerField::Fader), 0.5f + 0.001f * static_cast<float>(i));
        rig.bus.set(mixerParam(i % 2, MixerField::Pan), (i % 3 == 0) ? 0.5f : -0.5f);
        rig.glue.sync(rig.bus);
        std::vector<float> out(512 * 2);
        const auto b0 = threadAllocCounts();
        rig.io.process(nullptr, out.data(), 512);
        const auto b1 = threadAllocCounts();
        if (b1.allocs != b0.allocs || b1.frees != b0.frees) { worst = -1.0f; break; }
    }
    check(worst >= 0.0f, "Mixer: 200 callbacks with moving faders and pans, no heap activity");
}

// The beat-groove knobs (Swing, Velocity Accent, Probability, Humanize)
// used to be read by nothing. Each one must now change the beat audibly,
// and the groove must be deterministic so a bounce reproduces the feel.
void gate_Beat_GrooveControls() {
    // One 808 hit on a chosen 1/16 step; 120 BPM => a step is 6000 samples.
    auto renderStep = [](int onStep, auto setup) {
        ParamBus bus;
        hem::ui::EngineGlue glue(48000.0);
        {
            auto edit = glue.editBeatPattern();
            for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
                for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps) st.on = false;
            edit->row(hem::midi::DrumLane::Deep808Sub).steps[static_cast<std::size_t>(onStep)].on = true;
        }
        setup(bus);
        bus.fire(ParamId::TransportPlay);
        glue.sync(bus);
        hem::audio::AudioIo io(48000.0, 512, glue, bus);
        std::vector<float> out(static_cast<std::size_t>(48000) * 2);
        io.process(nullptr, out.data(), 48000);
        return out;
    };
    auto firstSound = [](const std::vector<float>& v) -> std::int64_t {
        for (std::size_t i = 0; i < v.size(); ++i)
            if (std::fabs(v[i]) > 1e-4f) return static_cast<std::int64_t>(i / 2);
        return -1;
    };
    auto peak = [](const std::vector<float>& v) {
        float p = 0.0f; for (float s : v) p = std::max(p, std::fabs(s)); return p;
    };

    // Swing: an odd 1/16 (step 1) fires on the grid when straight, clearly
    // later when swung. The limiter latency shifts both equally.
    const auto straight = renderStep(1, [](ParamBus& b){ b.set(ParamId::Beat_Swing, 0.5f); });
    const auto swung    = renderStep(1, [](ParamBus& b){ b.set(ParamId::Beat_Swing, 0.75f); });
    const std::int64_t tStraight = firstSound(straight), tSwung = firstSound(swung);
    check(tStraight >= 0 && tSwung - tStraight > 2000,
          "Beat Swing: delays the off-beat 1/16 (straight ~6000, hard swing ~+3000 samples)",
          "straight=" + std::to_string(tStraight) + " swung=" + std::to_string(tSwung));

    // Velocity Accent: the downbeat (step 0) is louder with accent up.
    const auto flat    = renderStep(0, [](ParamBus& b){ b.set(ParamId::Beat_VelocityAccent, 0.0f); });
    const auto accented= renderStep(0, [](ParamBus& b){ b.set(ParamId::Beat_VelocityAccent, 1.0f); });
    const float pf = peak(flat), pa = peak(accented);
    check(pf > 0.01f && pa > pf * 1.4f,
          "Beat Velocity Accent: raises the downbeat hit's level",
          "flat=" + fmt(pf) + " accented=" + fmt(pa));

    // Probability: 0 silences the beat, 1 always plays it.
    const auto none = renderStep(0, [](ParamBus& b){ b.set(ParamId::Beat_Probability, 0.0f); });
    const auto all  = renderStep(0, [](ParamBus& b){ b.set(ParamId::Beat_Probability, 1.0f); });
    check(firstSound(none) == -1 && firstSound(all) >= 0,
          "Beat Probability: 0% drops every hit, 100% keeps them",
          "none peak=" + fmt(peak(none)));

    // Humanize is deterministic: the same settings render identically, so a
    // bounce matches the live performance.
    const auto h1 = renderStep(0, [](ParamBus& b){ b.set(ParamId::Beat_Humanize, 1.0f); });
    const auto h2 = renderStep(0, [](ParamBus& b){ b.set(ParamId::Beat_Humanize, 1.0f); });
    const auto plain = renderStep(0, [](ParamBus& b){ b.set(ParamId::Beat_Humanize, 0.0f); });
    check(h1 == h2 && h1 != plain,
          "Beat Humanize: changes the feel but is reproducible (identical across renders)");
}

// ---------------------------------------------------------------------------
// Instrument Forge: the keyboard plays notes and every physical-model knob
// changes the sound. Measured on real rendered audio, one check per control.
// ---------------------------------------------------------------------------

double forgeMidiHz(int note) {
    return 440.0 * std::pow(2.0, static_cast<double>(note - 69) / 12.0);
}

// Crude spectral tilt: derivative energy over signal energy. Higher = brighter.
double brightnessOf(const std::vector<float>& v) {
    double num = 0.0, den = 0.0; float prev = 0.0f;
    for (std::size_t f = 0; f < v.size() / 2; ++f) {
        const float s = v[2 * f];
        num += static_cast<double>(s - prev) * static_cast<double>(s - prev);
        den += static_cast<double>(s) * static_cast<double>(s);
        prev = s;
    }
    return den > 1e-12 ? std::sqrt(num / den) : 0.0;
}

double rmsOf(const std::vector<float>& v) {
    double s = 0.0; const std::size_t frames = v.size() / 2;
    for (std::size_t f = 0; f < frames; ++f)
        s += static_cast<double>(v[2 * f]) * static_cast<double>(v[2 * f]);
    return frames ? std::sqrt(s / static_cast<double>(frames)) : 0.0;
}

// Fundamental via sub-sample-interpolated positive-going zero crossings on
// the left channel, averaged over a window. Accurate to a fraction of a Hz
// on the clean near-sine tones these gates drive. fmin/fmax clamp noise: a
// result outside the band is treated as "no reading".
double acPitch(const std::vector<float>& v, double sr, std::size_t startF,
               std::size_t frames, double fmin, double fmax) {
    const std::size_t N = v.size() / 2;
    const std::size_t end = std::min(N, startF + frames);
    double firstX = -1.0, lastX = -1.0; int count = 0;
    for (std::size_t f = startF; f + 1 < end; ++f) {
        const float a = v[2 * f], b = v[2 * (f + 1)];
        if (a <= 0.0f && b > 0.0f) {
            const double frac = (a == b) ? 0.0 : static_cast<double>(-a) / static_cast<double>(b - a);
            const double x = static_cast<double>(f) + frac;
            if (firstX < 0.0) firstX = x;
            lastX = x; ++count;
        }
    }
    if (count < 2 || lastX <= firstX) return 0.0;
    const double f0 = sr * static_cast<double>(count - 1) / (lastX - firstX);
    return (f0 >= fmin && f0 <= fmax) ? f0 : 0.0;
}

// Fundamental via positive-going zero crossings on the left channel, over a
// window. Used where only a clear change (not sub-Hz accuracy) matters.
double freqWindow(const std::vector<float>& v, double sr, std::size_t startF, std::size_t frames) {
    const std::size_t N = v.size() / 2;
    const std::size_t end = std::min(N, startF + frames);
    int cross = 0; std::size_t first = 0, last = 0; float prev = 0.0f;
    for (std::size_t f = startF; f < end; ++f) {
        const float s = v[2 * f];
        if (prev <= 0.0f && s > 0.0f) { if (cross == 0) first = f; last = f; ++cross; }
        prev = s;
    }
    if (cross < 2 || last == first) return 0.0;
    return sr * static_cast<double>(cross - 1) / static_cast<double>(last - first);
}

// Drives the Instrument Forge keyboard the way the UI does: set knobs, press
// or release keys, render. Transport stays stopped -- a pressed key sounds
// anyway. The beat pattern is cleared so only the keyboard is heard.
struct KeyRig {
    ParamBus            bus;
    hem::ui::EngineGlue glue{48000.0};
    hem::audio::AudioIo io{48000.0, 512, glue, bus};

    KeyRig() {
        auto edit = glue.editBeatPattern();
        for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
            for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps)
                st.on = false;
    }
    void setKnob(ParamId p, float v) { bus.set(p, v); }
    void setMode(int mode) { bus.set(ParamId::Phys_Mode, static_cast<float>(mode)); }
    void key(int note, bool on) { bus.set(keyboardKeyParam(note), on ? 1.0f : 0.0f); }
    void fire(ParamId p) { bus.fire(p); }
    std::vector<float> render(std::size_t frames) {
        glue.sync(bus);
        std::vector<float> out(frames * 2);
        io.process(nullptr, out.data(), frames);
        return out;
    }
};

double yinAt(const std::vector<float>& v, double sr, double atSec);
void setupDefaultPluck(KeyRig& r) {
    r.setMode(0);
    r.setKnob(ParamId::Phys_HarmonicDrive, 1.0f);   // a long-ringing string to measure
    r.setKnob(ParamId::Phys_BodyResonance, 0.0f);
    r.setKnob(ParamId::Phys_GlideTime, 0.0f);
}

void gate_Forge_Keyboard() {
    const double sr = 48000.0;
    // A clean 808 sine (no drive, no pitch envelope) so pitch is exact.
    // A gentle 808 with a neutral body setting is a near-pure sine, so the
    // fundamental is unambiguous to the pitch meter.
    auto playNote = [&](int note, auto setup) {
        KeyRig rig;
        rig.setMode(2);
        rig.setKnob(ParamId::Phys_SubWeight, 0.3f);
        rig.setKnob(ParamId::Phys_HarmonicDrive, 0.0f);
        rig.setKnob(ParamId::Phys_PitchEnvelope, 0.0f);
        rig.setKnob(ParamId::Phys_SubSaturation, 0.0f);
        rig.setKnob(ParamId::Phys_BodyResonance, 0.0f);
        rig.setKnob(ParamId::Phys_WoodDamping, 1.0f);
        rig.setKnob(ParamId::Phys_GlideTime, 0.0f);
        rig.setKnob(ParamId::Keyboard_Modulation, 0.0f);
        setup(rig);
        rig.key(note, true);
        return rig.render(static_cast<std::size_t>(sr * 0.4));
    };

    // A key with nothing pressed is silent; pressing D4 sounds at 293.66 Hz.
    const auto d4 = playNote(62, [](KeyRig&){});
    const double fD4 = acPitch(d4, sr, 800, 4800, 80.0, 800.0);
    check(rmsOf(d4) > 0.01 && std::fabs(fD4 - forgeMidiHz(62)) < 2.0,
          "Keyboard: pressing D4 plays a note at its pitch (~293.7 Hz)",
          "rms=" + fmt(static_cast<float>(rmsOf(d4))) + " f=" + fmt(static_cast<float>(fD4)));

    // Octave + shifts the whole keyboard up 12 semitones: note 50 -> ~note 62.
    const auto lo  = playNote(50, [](KeyRig&){});
    const auto hi  = playNote(50, [](KeyRig& r){ r.fire(ParamId::Keyboard_OctavePlus); });
    const double fLo = acPitch(lo, sr, 800, 4800, 80.0, 800.0);
    const double fHi = acPitch(hi, sr, 800, 4800, 80.0, 800.0);
    check(fLo > 1.0 && fHi / fLo > 1.95 && fHi / fLo < 2.05,
          "Keyboard: Octave + raises the played note exactly one octave",
          "lo=" + fmt(static_cast<float>(fLo)) + " hi=" + fmt(static_cast<float>(fHi)));

    // Scale Lock snaps an off-scale key (C#4, note 61) onto the D-minor grid
    // -> D4 (62), not the C#4 it would otherwise play.
    const auto snapped = playNote(61, [](KeyRig& r){ r.setKnob(ParamId::Keyboard_ScaleLock, 1.0f); });
    const double fSnap = acPitch(snapped, sr, 800, 4800, 80.0, 800.0);
    check(std::fabs(fSnap - forgeMidiHz(62)) < 3.0 && std::fabs(fSnap - forgeMidiHz(61)) > 8.0,
          "Keyboard: Scale Lock snaps C#4 to the nearest D-minor degree (D4)",
          "f=" + fmt(static_cast<float>(fSnap)));

    // Chord mode: one key press sounds a stacked triad, louder and richer
    // than the single note.
    const auto single = playNote(62, [](KeyRig&){});
    const auto chord  = playNote(62, [](KeyRig& r){ r.setKnob(ParamId::Keyboard_ChordMode, 1.0f); });
    check(rmsOf(chord) > rmsOf(single) * 1.3 && chord != single,
          "Keyboard: Chord mode turns one key into a triad",
          "single rms=" + fmt(static_cast<float>(rmsOf(single))) +
          " chord rms=" + fmt(static_cast<float>(rmsOf(chord))));
}

void gate_Forge_Mode() {
    const double sr = 48000.0;
    auto playMode = [&](int mode) {
        KeyRig rig; rig.setMode(mode);
        rig.key(57, true);                 // A3
        return rig.render(static_cast<std::size_t>(sr * 0.3));
    };
    const auto pluck = playMode(0);
    const auto bow   = playMode(1);
    const auto sub   = playMode(2);
    const double bp = brightnessOf(pluck), bs = brightnessOf(sub);
    check(rmsOf(pluck) > 0.005 && rmsOf(bow) > 0.005 && rmsOf(sub) > 0.005,
          "Forge Mode: all three models (plucked, bowed, 808) make sound",
          "rms pluck=" + fmt(static_cast<float>(rmsOf(pluck))) +
          " bow=" + fmt(static_cast<float>(rmsOf(bow))) +
          " sub=" + fmt(static_cast<float>(rmsOf(sub))));
    // The 808 sub is far darker than the plucked string; the three timbres
    // are distinct.
    check(bp > bs * 1.5 && pluck != bow && bow != sub,
          "Forge Mode: the mode buttons pick genuinely different voices",
          "bright pluck=" + fmt(static_cast<float>(bp)) + " sub=" + fmt(static_cast<float>(bs)));
}

void gate_Forge_PluckKnobs() {
    const double sr = 48000.0;
    auto play = [&](auto setup) {
        KeyRig rig; rig.setMode(0);            // plucked string
        setup(rig);
        rig.key(57, true);                     // A3
        return rig.render(static_cast<std::size_t>(sr * 0.3));
    };
    auto differ = [](const std::vector<float>& a, const std::vector<float>& b) {
        double d = 0.0; for (std::size_t i = 0; i < a.size(); ++i)
            d += static_cast<double>(a[i] - b[i]) * static_cast<double>(a[i] - b[i]);
        return std::sqrt(d / static_cast<double>(a.size()));
    };

    // Pick position: moving the pick comb changes the harmonic balance.
    const auto pkA = play([](KeyRig& r){ r.setKnob(ParamId::Phys_PickPosition, 0.1f); });
    const auto pkB = play([](KeyRig& r){ r.setKnob(ParamId::Phys_PickPosition, 0.9f); });
    check(rmsOf(pkA) > 0.002 && differ(pkA, pkB) > 1e-3,
          "Forge Pick Position: changes the string's harmonic content",
          "rmsdiff=" + fmt(static_cast<float>(differ(pkA, pkB))));

    // Exciter type: noise seed vs impulse seed -- different attack spectrum.
    const auto exN = play([](KeyRig& r){ r.setKnob(ParamId::Phys_ExciterType, 0.0f); });
    const auto exI = play([](KeyRig& r){ r.setKnob(ParamId::Phys_ExciterType, 1.0f); });
    check(differ(exN, exI) > 1e-3 && std::fabs(brightnessOf(exN) - brightnessOf(exI)) > 1e-3,
          "Forge Exciter Type: blends the seed from noise to impulse",
          "nBright=" + fmt(static_cast<float>(brightnessOf(exN))) +
          " iBright=" + fmt(static_cast<float>(brightnessOf(exI))));

    // Fret buzz: the non-linear slap stage reshapes the string's waveform.
    const auto bzOff = play([](KeyRig& r){ r.setKnob(ParamId::Phys_FretBuzz, 0.0f); });
    const auto bzOn  = play([](KeyRig& r){ r.setKnob(ParamId::Phys_FretBuzz, 1.0f); });
    check(rmsOf(bzOff) > 0.002 && differ(bzOff, bzOn) > 1e-3,
          "Forge Fret Buzz: the non-linear slap stage changes the string sound",
          "rmsdiff=" + fmt(static_cast<float>(differ(bzOff, bzOn))));

    // Body resonance: the resonator's centre frequency reshapes the tone.
    const auto brLo = play([](KeyRig& r){ r.setKnob(ParamId::Phys_BodyResonance, 0.1f); });
    const auto brHi = play([](KeyRig& r){ r.setKnob(ParamId::Phys_BodyResonance, 0.9f); });
    check(differ(brLo, brHi) > 1e-3,
          "Forge Body Resonance: moves the body resonator and recolours the tone",
          "rmsdiff=" + fmt(static_cast<float>(differ(brLo, brHi))));

    // Wood damping: the resonator's Q changes how much the body rings.
    const auto wdLo = play([](KeyRig& r){ r.setKnob(ParamId::Phys_WoodDamping, 0.1f); });
    const auto wdHi = play([](KeyRig& r){ r.setKnob(ParamId::Phys_WoodDamping, 0.9f); });
    check(differ(wdLo, wdHi) > 1e-3,
          "Forge Wood Damping: changes the body resonator's Q",
          "rmsdiff=" + fmt(static_cast<float>(differ(wdLo, wdHi))));

    // At the default tension the plucked string plays the key in tune.
    {
        KeyRig r; setupDefaultPluck(r);
        r.key(62, true);
        const auto v = r.render(static_cast<std::size_t>(sr * 0.3));
        const double f = yinAt(v, sr, 0.05);
        check(std::fabs(f - 293.66) < 3.0, "Forge plucked string: D4 at the default tension plays at D4 (293.7 Hz)",
              fmt(static_cast<float>(f)) + " Hz");
    }

    // String tension: scales the delay line, so the pitch moves.
    const auto tnLo = play([](KeyRig& r){ r.setKnob(ParamId::Phys_StringTension, 0.2f); });
    const auto tnHi = play([](KeyRig& r){ r.setKnob(ParamId::Phys_StringTension, 0.9f); });
    check(freqWindow(tnLo, sr, 500, 8000) > 1.0 &&
          std::fabs(freqWindow(tnLo, sr, 500, 8000) - freqWindow(tnHi, sr, 500, 8000)) > 2.0,
          "Forge String Tension: retunes the plucked string",
          "lo=" + fmt(static_cast<float>(freqWindow(tnLo, sr, 500, 8000))) +
          " hi=" + fmt(static_cast<float>(freqWindow(tnHi, sr, 500, 8000))));
}

void gate_Forge_SubKnobs() {
    const double sr = 48000.0;
    auto play = [&](auto setup) {
        KeyRig rig; rig.setMode(2);            // 808 sub
        rig.setKnob(ParamId::Keyboard_Modulation, 0.0f);
        setup(rig);
        rig.key(45, true);                     // A2
        return rig.render(static_cast<std::size_t>(sr * 0.4));
    };

    // Sub weight: the oscillator level. More weight, louder sub.
    const auto swLo = play([](KeyRig& r){ r.setKnob(ParamId::Phys_SubWeight, 0.2f); });
    const auto swHi = play([](KeyRig& r){ r.setKnob(ParamId::Phys_SubWeight, 1.0f); });
    check(rmsOf(swHi) > rmsOf(swLo) * 1.3,
          "Forge Sub Weight: raises the 808 oscillator level",
          "lo=" + fmt(static_cast<float>(rmsOf(swLo))) + " hi=" + fmt(static_cast<float>(rmsOf(swHi))));

    // Harmonic drive and sub saturation both add harmonics (brighter).
    const auto hdLo = play([](KeyRig& r){ r.setKnob(ParamId::Phys_HarmonicDrive, 0.0f); });
    const auto hdHi = play([](KeyRig& r){ r.setKnob(ParamId::Phys_HarmonicDrive, 1.0f); });
    check(brightnessOf(hdHi) > brightnessOf(hdLo) * 1.1,
          "Forge Harmonic Drive: saturates the 808 (brighter)",
          "lo=" + fmt(static_cast<float>(brightnessOf(hdLo))) +
          " hi=" + fmt(static_cast<float>(brightnessOf(hdHi))));

    const auto ssLo = play([](KeyRig& r){ r.setKnob(ParamId::Phys_SubWeight, 1.0f);
                                          r.setKnob(ParamId::Phys_HarmonicDrive, 0.0f);
                                          r.setKnob(ParamId::Phys_SubSaturation, 0.0f); });
    const auto ssHi = play([](KeyRig& r){ r.setKnob(ParamId::Phys_SubWeight, 1.0f);
                                          r.setKnob(ParamId::Phys_HarmonicDrive, 0.0f);
                                          r.setKnob(ParamId::Phys_SubSaturation, 1.0f); });
    check(brightnessOf(ssHi) > brightnessOf(ssLo) * 1.1,
          "Forge Sub Saturation: output drive adds harmonics",
          "lo=" + fmt(static_cast<float>(brightnessOf(ssLo))) +
          " hi=" + fmt(static_cast<float>(brightnessOf(ssHi))));

    // Pitch envelope: a droop at the attack. With it, the start pitch is well
    // above the settled pitch; without it, start and end match.
    auto startEnd = [&](float env) {
        const auto out = play([env](KeyRig& r){ r.setKnob(ParamId::Phys_SubWeight, 0.3f);
                                                r.setKnob(ParamId::Phys_HarmonicDrive, 0.0f);
                                                r.setKnob(ParamId::Phys_BodyResonance, 0.0f);
                                                r.setKnob(ParamId::Phys_WoodDamping, 1.0f);
                                                r.setKnob(ParamId::Phys_GlideTime, 0.0f);
                                                r.setKnob(ParamId::Phys_PitchEnvelope, env); });
        const double fStart = acPitch(out, sr, 300, 1500, 60.0, 1200.0);
        const double fEnd   = acPitch(out, sr, 5000, 3000, 60.0, 400.0);
        return std::make_pair(fStart, fEnd);
    };
    const auto [s0, e0] = startEnd(0.0f);
    const auto [s1, e1] = startEnd(1.0f);
    check(s0 > 1.0 && e0 > 1.0 && (s0 / e0) < 1.2 && (s1 / e1) > 1.4,
          "Forge Pitch Envelope: bends the 808 start pitch down to the note",
          "flat ratio=" + fmt(static_cast<float>(s0 / e0)) +
          " env ratio=" + fmt(static_cast<float>(s1 / e1)));

    // Glide: play a low note, release it, then a high note. With glide the
    // second note starts low and slides up; without it, it starts on pitch.
    auto glideRun = [&](float glide) {
        KeyRig rig; rig.setMode(2);
        rig.setKnob(ParamId::Keyboard_Modulation, 0.0f);
        rig.setKnob(ParamId::Phys_HarmonicDrive, 0.0f);
        rig.setKnob(ParamId::Phys_PitchEnvelope, 0.0f);
        rig.setKnob(ParamId::Phys_GlideTime, glide);
        rig.key(45, true);  rig.render(static_cast<std::size_t>(sr * 0.12));   // A2
        rig.key(45, false);
        rig.key(69, true);                                                     // A4
        return rig.render(static_cast<std::size_t>(sr * 0.25));
    };
    const auto noGlide = glideRun(0.0f);
    const auto glided  = glideRun(1.0f);
    const double fNoGlide = freqWindow(noGlide, sr, 500, 3000);
    const double fGlided  = freqWindow(glided,  sr, 500, 3000);
    check(fNoGlide > 1.0 && fGlided > 1.0 && fGlided < fNoGlide - 20.0,
          "Forge Glide Time: the new note slides up instead of jumping",
          "noGlide start=" + fmt(static_cast<float>(fNoGlide)) +
          " glided start=" + fmt(static_cast<float>(fGlided)));
}

// Pitch wheel, mod-wheel vibrato and glide act on a SOUNDING note, live, on
// every instrument mode. Measured with YIN on the rendered audio.
double yinAt(const std::vector<float>& v, double sr, double atSec) {
    constexpr std::size_t kN = 2048;
    std::vector<float> mono(kN, 0.0f);
    const auto start = static_cast<std::size_t>(atSec * sr);
    for (std::size_t i = 0; i < kN && 2 * (start + i) < v.size(); ++i) mono[i] = v[2 * (start + i)];
    hem::dsp::Yin yin(sr, kN);
    yin.setRange(60.0f, 1500.0f);
    return static_cast<double>(yin.estimate(mono.data(), kN));
}

void gate_Forge_WheelsAndGlide() {
    const double sr = 48000.0;
    auto setupClean = [](KeyRig& r, int mode) {
        r.setMode(mode);
        r.setKnob(ParamId::Phys_SubWeight, 0.3f);
        r.setKnob(ParamId::Phys_HarmonicDrive, mode == 0 ? 1.0f : 0.0f);  // long-ringing string
        r.setKnob(ParamId::Phys_PitchEnvelope, 0.0f);
        r.setKnob(ParamId::Phys_SubSaturation, 0.0f);
        r.setKnob(ParamId::Phys_BodyResonance, 0.0f);
        r.setKnob(ParamId::Phys_WoodDamping, 1.0f);
        r.setKnob(ParamId::Phys_GlideTime, 0.0f);
        r.setKnob(ParamId::Keyboard_Modulation, 0.0f);
    };
    const char* modeName[] = {"string", "fiddle", "808"};
    const int   modeNote[] = {57, 69, 50};

    // Pitch wheel full up = +2 semitones, on a note that is already sounding.
    for (int mode = 0; mode < 3; ++mode) {
        KeyRig flat, bent;
        setupClean(flat, mode); setupClean(bent, mode);
        flat.key(modeNote[mode], true); bent.key(modeNote[mode], true);
        auto a0 = flat.render(static_cast<std::size_t>(sr * 0.1));
        auto b0 = bent.render(static_cast<std::size_t>(sr * 0.1));
        bent.setKnob(ParamId::Keyboard_Pitch, 1.0f);           // wheel pushed while the note rings
        auto a = flat.render(static_cast<std::size_t>(sr * 0.3));
        auto b = bent.render(static_cast<std::size_t>(sr * 0.3));
        const double f0 = yinAt(a, sr, 0.15), f1 = yinAt(b, sr, 0.15);
        const double ratio = f0 > 0.0 ? f1 / f0 : 0.0;
        const double tol = (mode == 1) ? 0.03 : 0.01;   // fiddle moves in whole-sample steps
        check(std::fabs(ratio - 1.12246) < tol,
              (std::string("Pitch wheel: full up bends the sounding ") + modeName[mode] + " +2 semitones").c_str(),
              fmt(static_cast<float>(f0)) + " Hz -> " + fmt(static_cast<float>(f1)) + " Hz");
    }

    // Mod wheel: vibrato. The pitch wobbles at full wheel, holds still at 0.
    for (int mode : {0, 2}) {
        auto spread = [&](float mod) {
            KeyRig r; setupClean(r, mode);
            r.setKnob(ParamId::Keyboard_Modulation, mod);
            r.key(modeNote[mode], true);
            auto v = r.render(static_cast<std::size_t>(sr * 0.6));
            double lo = 1e9, hi = 0.0;
            // The 808 dies away within ~0.2 s; the string rings on.
            const double t0 = mode == 2 ? 0.0 : 0.1, t1 = mode == 2 ? 0.12 : 0.5;
            for (double t = t0; t < t1; t += 0.01) {
                const double f = yinAt(v, sr, t);
                if (f > 0.0) { lo = std::min(lo, f); hi = std::max(hi, f); }
            }
            return hi > 0.0 ? 1200.0 * std::log2(hi / lo) : 0.0;   // cents
        };
        const double still = spread(0.0f), wob = spread(1.0f);
        check(still < 30.0 && wob > still + 50.0,
              (std::string("Mod wheel: full = vibrato on the ") + modeName[mode] + ", none at 0").c_str(),
              "pitch spread " + fmt(static_cast<float>(still)) + " cents -> " + fmt(static_cast<float>(wob)) + " cents");
    }

    // Glide (fiddle): a key pressed while another is held slides up to its
    // pitch; with glide 0 it lands on pitch at once; a single note never
    // slides. (The fiddle lets go of the old note in 60 ms, so the new one
    // can be measured on its own; the string uses the same slide code.)
    auto slideAt = [&](float glide, bool legato) {
        KeyRig r; setupClean(r, 1);
        r.setKnob(ParamId::Phys_GlideTime, glide);
        if (legato) { r.key(57, true); r.render(static_cast<std::size_t>(sr * 0.2)); }
        r.key(69, true);
        auto head = r.render(512);                       // new key goes down first...
        if (legato) r.key(57, false);                    // ...then the old one comes up
        auto v = r.render(static_cast<std::size_t>(sr * 0.4));
        v.insert(v.begin(), head.begin(), head.end());
        return yinAt(v, sr, 0.1);
    };
    const double instant = slideAt(0.0f, true), slid = slideAt(1.0f, true), single = slideAt(1.0f, false);
    check(std::fabs(instant - single) < 8.0 && single > 400.0 && slid > 220.0 && slid < 0.8 * single,
          "Glide: a legato fiddle note slides up from the held note; glide 0 or a single note lands on pitch",
          "100 ms in: glide0 " + fmt(static_cast<float>(instant)) + " Hz, glide1 " + fmt(static_cast<float>(slid)) +
          " Hz, single " + fmt(static_cast<float>(single)) + " Hz");

    // All of it stays allocation-free on the audio thread.
    {
        KeyRig r; setupClean(r, 1);
        r.setKnob(ParamId::Keyboard_Modulation, 1.0f);
        r.setKnob(ParamId::Phys_GlideTime, 0.5f);
        r.key(62, true); r.key(69, true);
        r.render(4096);
        std::vector<float> buf(1024);
        const auto before = threadAllocCounts();
        for (int i = 0; i < 400; ++i) {
            r.setKnob(ParamId::Keyboard_Pitch, static_cast<float>(i % 40) / 20.0f - 1.0f);
            r.glue.sync(r.bus);
            r.io.process(nullptr, buf.data(), 512);
        }
        const auto after = threadAllocCounts();
        check(after.allocs == before.allocs, "Pitch wheel + vibrato + glide: zero heap activity on the audio path",
              std::to_string(after.allocs - before.allocs) + " allocs");
    }
}

} // namespace

void runControlGates() {
    gate_Manifest_EveryControlOwnsItsParameter();
    gate_Knob_SweepsContinuously();
    gate_Fader_FollowsThePointer();
    gate_Buttons_BehaveByKind();
    gate_Keyboard_OneKeyPerNote();
    gate_Mixer_BanksAndInspector();
    gate_Renderer_ShowsTheValue();
    gate_Engine_ReadsPerStripControls();
    gate_Beat_GrooveControls();
    gate_Mixer_StripsShapeTheirOwnTrack();
    gate_Forge_Keyboard();
    gate_Forge_Mode();
    gate_Forge_PluckKnobs();
    gate_Forge_SubKnobs();
    gate_Forge_WheelsAndGlide();
}

} // namespace hem::test
