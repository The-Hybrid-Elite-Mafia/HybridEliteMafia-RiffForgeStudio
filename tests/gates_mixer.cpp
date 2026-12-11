// Mixer gates: the per-channel render path. Every mixer channel's 4-band
// EQ, pan law, mute, solo, gain and Sends A/B (into the real reverb and
// delay return buses) must change that channel's sound in a way these
// gates measure against a known fixture. Each test plays a pure sine clip
// on one or two timeline tracks through a real AudioIo and measures the
// engine's actual stereo output -- no existence checks.

#include "TestKit.hpp"

#include "audio/AudioIo.hpp"
#include "daw/Timeline.hpp"
#include "midi/PatternForge.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hem::test {

namespace {

using namespace hem::ui;
constexpr int kSr = 48000;

// A glue with the beat sequencer fully silenced, so only the timeline
// tracks reach the output.
std::unique_ptr<hem::ui::EngineGlue> silentBeatGlue() {
    auto g = std::make_unique<hem::ui::EngineGlue>(static_cast<double>(kSr));
    auto edit = g->editBeatPattern();
    for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
        for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps)
            st.on = false;
    return g;
}

// Add a mono sine clip of `seconds` at `freq`, amplitude `amp`, onto a new
// track; returns the track (== mixer channel) index.
int addSine(hem::ui::EngineGlue& g, double freq, float amp, double seconds) {
    const int len = static_cast<int>(kSr * seconds);
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate = kSr; src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(len), 0.0f));
    for (int i = 0; i < len; ++i)
        src->channels[0][static_cast<std::size_t>(i)] = amp * static_cast<float>(
            std::sin(2.0 * 3.14159265358979 * freq * i / kSr));
    hem::ClipPlacement pl; pl.lengthSamples = len;
    const int t = g.timeline().addTrack("S");
    g.timeline().addClipToTrack(t, src, pl);
    return t;
}

// Render `frames` of the engine, after applying `setup` to the ParamBus.
std::vector<float> render(hem::ui::EngineGlue& g,
                          const std::function<void(hem::ui::ParamBus&)>& setup,
                          int frames) {
    hem::ui::ParamBus bus;
    hem::audio::AudioIo io(kSr, 512, g, bus);
    g.transport().setState(hem::Transport::State::Stopped);
    g.transport().setPositionSamples(0);
    if (setup) setup(bus);
    bus.fire(hem::ui::ParamId::TransportPlay);
    g.sync(bus);
    std::vector<float> out(static_cast<std::size_t>(frames) * 2, 0.0f);
    io.process(nullptr, out.data(), frames);
    return out;
}

// RMS over the stereo region [frameA, frameB) of an interleaved buffer.
double rmsRegion(const std::vector<float>& out, int frameA, int frameB) {
    double acc = 0.0; int n = 0;
    const int lo = std::max(0, frameA);
    const int hi = std::min(static_cast<int>(out.size() / 2), frameB);
    for (int i = lo; i < hi; ++i) {
        const double l = static_cast<double>(out[2 * i]);
        const double r = static_cast<double>(out[2 * i + 1]);
        acc += l * l + r * r;
        n += 2;
    }
    return n > 0 ? std::sqrt(acc / n) : 0.0;
}

double rmsSide(const std::vector<float>& out, int frameA, int frameB, int side) {
    double acc = 0.0; int n = 0;
    const int lo = std::max(0, frameA);
    const int hi = std::min(static_cast<int>(out.size() / 2), frameB);
    for (int i = lo; i < hi; ++i) {
        const double v = static_cast<double>(out[2 * i + side]);
        acc += v * v;
        ++n;
    }
    return n > 0 ? std::sqrt(acc / n) : 0.0;
}

ParamId mp(int strip, MixerField f) { return mixerParam(strip, f); }

// One EQ band: a sine at the band centre rises when that band is boosted.
void gate_EqBand(const char* label, MixerField band, double centreHz) {
    const int frames = kSr;              // 1 s
    const int warm   = 6000;             // skip fade-in + EQ settle

    auto flat = silentBeatGlue();
    addSine(*flat, centreHz, 0.1f, 1.0);
    const double flatRms = rmsRegion(render(*flat, nullptr, frames), warm, frames);

    auto boost = silentBeatGlue();
    addSine(*boost, centreHz, 0.1f, 1.0);
    const double boostRms = rmsRegion(
        render(*boost, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, band), 12.0f);   // +12 dB on this band of channel 0
        }, frames), warm, frames);

    check(flatRms > 1.0e-3 && boostRms > flatRms * 1.6,
          label,
          "flat=" + std::to_string(flatRms) + " +12dB=" + std::to_string(boostRms));
}

void gate_EqCut() {
    const int frames = kSr;
    const int warm   = 6000;
    auto flat = silentBeatGlue();
    addSine(*flat, 500.0, 0.1f, 1.0);
    const double flatRms = rmsRegion(render(*flat, nullptr, frames), warm, frames);

    auto cut = silentBeatGlue();
    addSine(*cut, 500.0, 0.1f, 1.0);
    const double cutRms = rmsRegion(
        render(*cut, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, MixerField::EqLmf), -12.0f);
        }, frames), warm, frames);
    check(cutRms < flatRms * 0.7,
          "Mixer channel: EqLmf -12 dB cuts a 500 Hz tone on that channel",
          "flat=" + std::to_string(flatRms) + " -12dB=" + std::to_string(cutRms));
}

void gate_Pan() {
    const int frames = 20000;
    const int warm   = 6000;
    auto g = silentBeatGlue();
    addSine(*g, 220.0, 0.1f, 1.0);
    // Centre: equal power, L ~= R.
    auto cen = render(*g, nullptr, frames);
    const double cL = rmsSide(cen, warm, frames, 0);
    const double cR = rmsSide(cen, warm, frames, 1);

    auto g2 = silentBeatGlue();
    addSine(*g2, 220.0, 0.1f, 1.0);
    auto left = render(*g2, [&](hem::ui::ParamBus& b) {
        b.set(mp(0, MixerField::Pan), -1.0f);
    }, frames);
    const double lL = rmsSide(left, warm, frames, 0);
    const double lR = rmsSide(left, warm, frames, 1);

    check(cL > 1.0e-3 && std::fabs(cL - cR) < cL * 0.05,
          "Mixer channel: centre pan is equal power (L == R)",
          "L=" + std::to_string(cL) + " R=" + std::to_string(cR));
    check(lL > 1.0e-3 && lR < lL * 0.05,
          "Mixer channel: hard-left pan sends the signal to the left only",
          "L=" + std::to_string(lL) + " R=" + std::to_string(lR));
}

void gate_MuteSolo() {
    const int frames = 20000;
    const int warm   = 6000;

    // Two channels: 220 Hz on ch0, 660 Hz on ch1.
    auto baseGlue = [&]() {
        auto g = silentBeatGlue();
        addSine(*g, 220.0, 0.1f, 1.0);   // track/channel 0
        addSine(*g, 660.0, 0.1f, 1.0);   // track/channel 1
        return g;
    };

    auto full = baseGlue();
    const double fullRms = rmsRegion(render(*full, nullptr, frames), warm, frames);

    // Mute channel 0: its tone is gone, so total energy drops.
    auto muted = baseGlue();
    const double mutedRms = rmsRegion(
        render(*muted, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, MixerField::Mute), 1.0f);
        }, frames), warm, frames);

    // Solo channel 0: channel 1 is silenced.
    auto solo0 = baseGlue();
    const double solo0Rms = rmsRegion(
        render(*solo0, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, MixerField::Solo), 1.0f);
        }, frames), warm, frames);

    // Muted-but-soloed channel 0 is still silent (mute wins), and nothing
    // else plays, so the whole output is silent.
    auto muteSolo = baseGlue();
    const double muteSoloRms = rmsRegion(
        render(*muteSolo, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, MixerField::Mute), 1.0f);
            b.set(mp(0, MixerField::Solo), 1.0f);
        }, frames), warm, frames);

    check(fullRms > 1.0e-3 && mutedRms < fullRms * 0.85 && mutedRms > 1.0e-4,
          "Mixer channel: muting one channel drops it from the mix",
          "full=" + std::to_string(fullRms) + " muted=" + std::to_string(mutedRms));
    check(solo0Rms > 1.0e-3 && solo0Rms < fullRms * 0.95,
          "Mixer channel: soloing channel 0 silences the other channel",
          "full=" + std::to_string(fullRms) + " solo0=" + std::to_string(solo0Rms));
    check(muteSoloRms < fullRms * 0.02,
          "Mixer channel: a muted-but-soloed channel stays silent (mute wins)",
          "muteSolo=" + std::to_string(muteSoloRms));
}

void gate_Gain() {
    const int frames = 20000;
    const int warm   = 6000;
    auto flat = silentBeatGlue();
    addSine(*flat, 220.0, 0.1f, 1.0);
    const double unity = rmsRegion(render(*flat, nullptr, frames), warm, frames);

    auto quiet = silentBeatGlue();
    addSine(*quiet, 220.0, 0.1f, 1.0);
    const double trimmed = rmsRegion(
        render(*quiet, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, MixerField::Gain), -6.0f);   // -6 dB trim
        }, frames), warm, frames);
    // -6 dB is 0.501x.
    check(unity > 1.0e-3 && std::fabs(trimmed / unity - 0.501) < 0.05,
          "Mixer channel: -6 dB gain trim halves (approx) that channel's level",
          "unity=" + std::to_string(unity) + " -6dB=" + std::to_string(trimmed));
}

// Send A -> reverb and Send B -> delay add audible energy AFTER the dry
// clip has ended (the return tail), which is zero when the send is closed.
void gate_Sends() {
    const double clipSec = 0.2;
    const int    frames  = static_cast<int>(kSr * 0.6);
    const int    tailA   = static_cast<int>(kSr * 0.30);  // after the 0.2 s clip
    const int    tailB   = frames;

    auto dryGlue = [&]() {
        auto g = silentBeatGlue();
        addSine(*g, 220.0, 0.2f, clipSec);
        return g;
    };

    // No send: the tail region is essentially silent.
    auto none = dryGlue();
    const double noneTail = rmsRegion(render(*none, nullptr, frames), tailA, tailB);

    // Send A fully open -> reverb return rings on past the clip.
    auto rev = dryGlue();
    const double revTail = rmsRegion(
        render(*rev, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, MixerField::AuxA), 1.0f);
        }, frames), tailA, tailB);

    // Send B fully open -> delay repeats past the clip.
    auto dly = dryGlue();
    const double dlyTail = rmsRegion(
        render(*dly, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, MixerField::AuxB), 1.0f);
        }, frames), tailA, tailB);

    check(noneTail < 1.0e-4,
          "Mixer sends: with both sends closed there is no tail after the clip",
          "tail=" + std::to_string(noneTail));
    check(revTail > noneTail + 1.0e-3,
          "Mixer Send A: opening it feeds the reverb return (audible tail)",
          "closed=" + std::to_string(noneTail) + " open=" + std::to_string(revTail));
    check(dlyTail > noneTail + 1.0e-3,
          "Mixer Send B: opening it feeds the delay return (audible repeats)",
          "closed=" + std::to_string(noneTail) + " open=" + std::to_string(dlyTail));

    // The reverb return strip fader controls how much comes back: pulling
    // it to zero removes the tail even with the send wide open.
    auto revMuted = dryGlue();
    const double revMutedTail = rmsRegion(
        render(*revMuted, [&](hem::ui::ParamBus& b) {
            b.set(mp(0, MixerField::AuxA), 1.0f);
            b.set(mp(kMixerStripReverbReturn, MixerField::Mute), 1.0f);
        }, frames), tailA, tailB);
    check(revMutedTail < revTail * 0.1,
          "Mixer Send A: muting the reverb return strip removes the wet tail",
          "open=" + std::to_string(revTail) + " returnMuted=" + std::to_string(revMutedTail));
}

// The faceplate meters: a playing clip lifts its strip meter AND the master
// L/R meters (they feed the master VUs, the OUTPUT ladder and the bottom VU).
void gate_Meters() {
    auto g = silentBeatGlue();
    addSine(*g, 440.0, 0.3f, 1.0);
    auto& m = g->meters();
    (void)hem::ui::EngineGlue::LevelMeters::take(m.masterL);
    (void)hem::ui::EngineGlue::LevelMeters::take(m.masterR);
    (void)hem::ui::EngineGlue::LevelMeters::take(m.strip[0]);
    (void)render(*g, nullptr, kSr / 2);
    const float st = hem::ui::EngineGlue::LevelMeters::take(m.strip[0]);
    const float ml = hem::ui::EngineGlue::LevelMeters::take(m.masterL);
    const float mr = hem::ui::EngineGlue::LevelMeters::take(m.masterR);
    check(st > 0.05f && ml > 0.05f && mr > 0.05f,
          "Meters: a playing clip moves its strip meter and the master L/R meters",
          "strip=" + std::to_string(st) + " masterL=" + std::to_string(ml) + " masterR=" + std::to_string(mr));
}

} // namespace

void runMixerGates() {
    gate_Meters();
    gate_EqBand("Mixer channel: EqLf +12 dB lifts a 120 Hz tone on that channel",
                MixerField::EqLf, 120.0);
    gate_EqBand("Mixer channel: EqLmf +12 dB lifts a 500 Hz tone on that channel",
                MixerField::EqLmf, 500.0);
    gate_EqBand("Mixer channel: EqHmf +12 dB lifts a 2.5 kHz tone on that channel",
                MixerField::EqHmf, 2500.0);
    gate_EqBand("Mixer channel: EqHf +12 dB lifts an 8 kHz tone on that channel",
                MixerField::EqHf, 8000.0);
    gate_EqCut();
    gate_Pan();
    gate_MuteSolo();
    gate_Gain();
    gate_Sends();
}

} // namespace hem::test
