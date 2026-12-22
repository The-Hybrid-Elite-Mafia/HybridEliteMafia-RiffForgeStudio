// Beat Forge gates: the pads, the row buttons and knobs, Roll/Flam, Pattern
// Length and Step Resolution change what the beat actually plays, all five
// lanes make sound, and the pads always show the pattern that plays.
//
// Every gate renders real audio through AudioIo (the live callback) and
// measures it; clicks go through ControlInput exactly as the window sends
// them.
#include "AllocProbe.hpp"
#include "TestKit.hpp"
#include "audio/AudioIo.hpp"
#include "dsp/Yin.hpp"
#include "midi/PatternForge.hpp"
#include "ui/ControlInput.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace hem::test {
namespace {

using namespace hem::ui;
using hem::midi::DrumLane;

constexpr double kSr    = 48000.0;
constexpr std::size_t kBlock = 512;

// A fresh engine with an EMPTY pattern (so each gate controls exactly what
// plays), transport rolling, pads in sync.
struct BeatRig {
    ParamBus   bus;
    EngineGlue glue{kSr};
    hem::audio::AudioIo io{kSr, kBlock, glue, bus};
    explicit BeatRig(bool emptyPattern = true) {
        if (emptyPattern) {
            hem::midi::BeatPattern p;
            p.clear();
            glue.setBeatPattern(p);
        }
        bus.fire(ParamId::TransportPlay);
        glue.sync(bus);
    }
    // Render `seconds` of mono-summed output, syncing every block like the app.
    std::vector<float> render(double seconds) {
        const std::size_t total = static_cast<std::size_t>(seconds * kSr);
        std::vector<float> out(total, 0.0f), buf(kBlock * 2, 0.0f);
        for (std::size_t done = 0; done < total; done += kBlock) {
            glue.sync(bus);
            io.processBlock(nullptr, buf.data());
            const std::size_t n = std::min(kBlock, total - done);
            for (std::size_t i = 0; i < n; ++i) out[done + i] = 0.5f * (buf[2 * i] + buf[2 * i + 1]);
        }
        return out;
    }
};

double rms(const std::vector<float>& v, std::size_t from = 0, std::size_t to = 0) {
    if (to == 0 || to > v.size()) to = v.size();
    double e = 0.0;
    for (std::size_t i = from; i < to; ++i) e += static_cast<double>(v[i]) * static_cast<double>(v[i]);
    return to > from ? std::sqrt(e / static_cast<double>(to - from)) : 0.0;
}
double db(double x) { return 20.0 * std::log10(std::max(x, 1e-12)); }

// Mean absolute difference between two renders (0 = identical).
double diff(const std::vector<float>& a, const std::vector<float>& b) {
    const std::size_t n = std::min(a.size(), b.size());
    double e = 0.0;
    for (std::size_t i = 0; i < n; ++i) e += std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i]));
    return n ? e / static_cast<double>(n) : 0.0;
}

const ControlDecl* decl(ParamId p) {
    std::size_t n = 0;
    const auto* m = controlManifest(n);
    for (std::size_t i = 0; i < n; ++i) if (m[i].param == p) return &m[i];
    return nullptr;
}

// Click a control the way the window does.
bool click(ParamBus& bus, ParamId p) {
    const ControlDecl* d = decl(p);
    if (!d) return false;
    ControlInput in(bus);
    const bool took = in.press(d->tab, d->rect.x + d->rect.w * 0.5, d->rect.y + d->rect.h * 0.5) != nullptr;
    in.release();
    return took;
}

// Index of the first sample louder than `thr` at or after `from`.
std::size_t firstHit(const std::vector<float>& v, std::size_t from, float thr = 0.01f) {
    for (std::size_t i = from; i < v.size(); ++i) if (std::fabs(v[i]) > thr) return i;
    return v.size();
}

// ---------------------------------------------------------------------------
void gate_EveryLaneSounds() {
    // Each lane alone, one hit on step 0: every lane must make sound.
    const char* names[] = {"808", "hi-hats", "banjo", "slide perc", "fiddle"};
    for (int l = 0; l < kBeatLanes; ++l) {
        BeatRig rig;
        rig.bus.set(beatStepParam(l, 0), 1.0f);       // a pad click lands as this value
        const auto out = rig.render(0.25);
        const double level = db(rms(out));
        check(level > -60.0,
              (std::string("Beat lane ") + names[l] + " makes sound when its pad is on").c_str(),
              "RMS " + std::to_string(level) + " dBFS");
    }
}

void gate_PadClickEditsPattern() {
    BeatRig rig;
    const auto silent = rig.render(0.5);
    const bool took = click(rig.bus, beatStepParam(static_cast<int>(DrumLane::Deep808Sub), 0));
    rig.glue.sync(rig.bus);
    const bool inPattern = rig.glue.beatPattern().row(DrumLane::Deep808Sub).steps[0].on;
    BeatRig after;
    after.bus.set(beatStepParam(0, 0), 1.0f);
    const auto withHit = after.render(0.5);
    check(took && inPattern, "Beat pad click switches the step on in the playing pattern");
    check(db(rms(silent)) < -90.0 && db(rms(withHit)) > -40.0,
          "Beat pad: empty pattern is silent, one 808 pad makes it play",
          std::to_string(db(rms(silent))) + " -> " + std::to_string(db(rms(withHit))) + " dBFS");

    // Clicking a lit pad switches it off again.
    click(rig.bus, beatStepParam(0, 0));
    rig.glue.sync(rig.bus);
    check(!rig.glue.beatPattern().row(DrumLane::Deep808Sub).steps[0].on,
          "Beat pad: clicking a lit pad switches the step off");
}

void gate_PadsShowGeneratedPattern() {
    BeatRig rig(false);                                    // default Country-Trap pattern
    bool allMatch = true;
    for (int l = 0; l < kBeatLanes; ++l)
        for (int s = 0; s < kBeatSteps; ++s)
            allMatch = allMatch && ((rig.bus.get(beatStepParam(l, s)) >= 0.5f) ==
                       rig.glue.beatPattern().row(static_cast<DrumLane>(l)).steps[static_cast<std::size_t>(s)].on);
    check(allMatch, "Beat pads light up exactly the steps the pattern plays");

    click(rig.bus, ParamId::Beat_GenerateCountryTrap);
    rig.glue.sync(rig.bus);   // generator runs
    rig.glue.sync(rig.bus);   // pads refresh
    bool regenMatch = true;
    for (int l = 0; l < kBeatLanes; ++l)
        for (int s = 0; s < kBeatSteps; ++s)
            regenMatch = regenMatch && ((rig.bus.get(beatStepParam(l, s)) >= 0.5f) ==
                         rig.glue.beatPattern().row(static_cast<DrumLane>(l)).steps[static_cast<std::size_t>(s)].on);
    check(regenMatch, "Beat pads follow a freshly generated pattern");
}

void gate_RowMuteSoloVolumePitch() {
    // 808 on step 0, banjo on step 0.
    auto setup = [](BeatRig& r) {
        r.bus.set(beatStepParam(0, 0), 1.0f);
        r.bus.set(beatStepParam(2, 0), 1.0f);
    };
    BeatRig both;  setup(both);
    BeatRig mute;  setup(mute);  click(mute.bus, beatRowParam(0, BeatRowField::Mute));
    BeatRig solo;  setup(solo);  click(solo.bus, beatRowParam(2, BeatRowField::Solo));
    BeatRig banjoOnly; banjoOnly.bus.set(beatStepParam(2, 0), 1.0f);
    const auto a = both.render(0.4), m = mute.render(0.4), s = solo.render(0.4), b = banjoOnly.render(0.4);
    check(diff(m, b) < 1e-6 && diff(a, b) > 1e-4,
          "Beat row MUTE silences that lane only (808 muted = banjo alone)");
    check(diff(s, b) < 1e-6, "Beat row SOLO plays only the soloed lane");

    BeatRig quiet; quiet.bus.set(beatStepParam(0, 0), 1.0f);
    quiet.bus.set(beatRowParam(0, BeatRowField::Volume), 0.2f);
    BeatRig loud;  loud.bus.set(beatStepParam(0, 0), 1.0f);
    const double lq = db(rms(quiet.render(0.4))), ll = db(rms(loud.render(0.4)));
    check(ll - lq > 6.0, "Beat row VOLUME turns its lane down",
          "default " + std::to_string(ll) + " dBFS, volume 0.2: " + std::to_string(lq) + " dBFS");

    // Banjo (lane 2) at row pitch 0 and +12: YIN on the ringing string must
    // read about twice the frequency.
    auto pitchOf = [](float semis) {
        BeatRig r;
        r.bus.set(beatStepParam(2, 0), 1.0f);
        r.bus.set(beatRowParam(2, BeatRowField::Pitch), semis);
        const auto v = r.render(0.2);
        hem::dsp::Yin yin(kSr, 2048);
        return yin.estimate(v.data() + static_cast<std::size_t>(0.03 * kSr), 2048);
    };
    const float f0 = pitchOf(0.0f), f12 = pitchOf(12.0f);
    const double ratio = f0 > 0.0f ? static_cast<double>(f12) / static_cast<double>(f0) : 0.0;
    check(ratio > 1.9 && ratio < 2.1, "Beat row PITCH +12 raises the banjo an octave",
          std::to_string(f0) + " Hz -> " + std::to_string(f12) + " Hz");
}

void gate_PatternLengthAndResolution() {
    // 120 BPM: 1/16 step = 0.125 s. Hit on step 0 only; pattern length 8
    // wraps after 1 s, length 32 after 4 s.
    BeatRig len8;  len8.bus.set(beatStepParam(0, 0), 1.0f);
    len8.bus.set(ParamId::Phys_SubLength, 0.0f);   // the first hit is gone before the second
    len8.bus.set(ParamId::Beat_PatternLength, 8.0f);
    const auto v8 = len8.render(1.3);
    const std::size_t second8 = firstHit(v8, static_cast<std::size_t>(0.9 * kSr), 0.02f);
    check(std::fabs(static_cast<double>(second8) / kSr - 1.0) < 0.02,
          "Beat PATTERN LENGTH 8: the loop repeats after 8 steps (1.00 s at 120 BPM)",
          "second hit at " + std::to_string(static_cast<double>(second8) / kSr) + " s");

    BeatRig r8;  r8.bus.set(beatStepParam(0, 1), 1.0f);            // step 1
    r8.bus.set(ParamId::Beat_StepResolution, 0.0f);                 // 1/8
    BeatRig r16; r16.bus.set(beatStepParam(0, 1), 1.0f);            // 1/16
    const auto a = r8.render(0.4), b = r16.render(0.4);
    const double t8 = static_cast<double>(firstHit(a, 0, 0.02f)) / kSr;
    const double t16 = static_cast<double>(firstHit(b, 0, 0.02f)) / kSr;
    check(std::fabs(t16 - 0.125) < 0.01 && std::fabs(t8 - 0.25) < 0.01,
          "Beat STEP RESOLUTION: step 1 lands at 1/16 = 0.125 s, at 1/8 = 0.25 s",
          "1/16 " + std::to_string(t16) + " s, 1/8 " + std::to_string(t8) + " s");
}

void gate_RollFlamAddsRepeat() {
    BeatRig dry;  dry.bus.set(beatStepParam(1, 0), 1.0f);           // one hat
    BeatRig flam; flam.bus.set(beatStepParam(1, 0), 1.0f);
    flam.bus.set(ParamId::Beat_RollFlam, 1.0f);
    const auto d = dry.render(0.3), f = flam.render(0.3);
    // The repeat lands half a 1/16 step later (~31 ms): energy after 40 ms
    // must be clearly higher with Roll/Flam up.
    const std::size_t from = static_cast<std::size_t>(0.06 * kSr), to = static_cast<std::size_t>(0.12 * kSr);
    const double ed = db(rms(d, from, to)), ef = db(rms(f, from, to));
    check(ef - ed > 6.0, "Beat ROLL/FLAM adds a repeat hit after the step",
          "60-120 ms: " + std::to_string(ed) + " -> " + std::to_string(ef) + " dBFS");
}

void gate_BeatPathStaysAllocationFree() {
    BeatRig rig(false);
    rig.bus.set(ParamId::Beat_RollFlam, 0.7f);
    rig.bus.set(beatRowParam(1, BeatRowField::Solo), 1.0f);
    rig.glue.sync(rig.bus);
    std::vector<float> buf(kBlock * 2, 0.0f);
    for (int i = 0; i < 20; ++i) rig.io.processBlock(nullptr, buf.data());
    const auto before = threadAllocCounts();
    for (int i = 0; i < 2000; ++i) rig.io.processBlock(nullptr, buf.data());
    const auto after = threadAllocCounts();
    check(after.allocs == before.allocs && after.frees == before.frees,
          "Beat Forge audio path: zero heap activity over 2000 blocks (all lanes, solo, roll)",
          std::to_string(after.allocs - before.allocs) + " allocs");
}

} // namespace

void runBeatGates() {
    gate_EveryLaneSounds();
    gate_PadClickEditsPattern();
    gate_PadsShowGeneratedPattern();
    gate_RowMuteSoloVolumePitch();
    gate_PatternLengthAndResolution();
    gate_RollFlamAddsRepeat();
    gate_BeatPathStaysAllocationFree();
}

} // namespace hem::test
