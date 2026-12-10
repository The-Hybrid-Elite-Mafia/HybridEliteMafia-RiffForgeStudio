// 1-Note Forger gates: one note in, a playable instrument out. Every gate
// loads a layer the way the app does (Layer button = track 1's audio, or
// REC INPUT = a note played into the sound card), lets the background
// build finish, then plays the on-screen keyboard and measures the audio.
#include "AllocProbe.hpp"
#include "TestKit.hpp"
#include "audio/AudioIo.hpp"
#include "dsp/Yin.hpp"
#include "ui/ControlInput.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace hem::test {
namespace {

using namespace hem::ui;
constexpr double kSr = 48000.0;
constexpr std::size_t kBlock = 512;
const double kPi = 3.14159265358979;

// A plucked-ish note: `hz` with 3 harmonics, slow decay, after `lead` s of silence.
std::vector<float> note(double hz, double seconds, double lead = 0.0, double amp = 0.5) {
    std::vector<float> x(static_cast<std::size_t>((seconds + lead) * kSr), 0.0f);
    const auto s0 = static_cast<std::size_t>(lead * kSr);
    for (std::size_t i = s0; i < x.size(); ++i) {
        const double t = static_cast<double>(i - s0) / kSr;
        const double e = std::exp(-t * 1.5) * std::min(1.0, t / 0.003);
        x[i] = static_cast<float>(amp * e * (std::sin(2 * kPi * hz * t) + 0.5 * std::sin(4 * kPi * hz * t)
                                             + 0.25 * std::sin(6 * kPi * hz * t)) / 1.75);
    }
    return x;
}

struct ForgeRig {
    ParamBus bus;
    EngineGlue glue{kSr};
    hem::audio::AudioIo io{kSr, kBlock, glue, bus};
    ForgeRig() { hem::midi::BeatPattern e; e.clear(); glue.setBeatPattern(e); glue.sync(bus); }
    void putOnTrackOne(const std::vector<float>& mono) {
        auto src = std::make_shared<hem::SourceBuffer>();
        src->sampleRate = static_cast<int>(kSr); src->numChannels = 1; src->channels.push_back(mono);
        hem::ClipPlacement pl; pl.lengthSamples = src->frames();
        glue.timeline().clear();
        glue.timeline().addClipToTrack(glue.timeline().addTrack("one note"), src, pl, "note");
    }
    void click(ParamId p) {
        std::size_t n = 0; const auto* m = controlManifest(n);
        for (std::size_t i = 0; i < n; ++i) if (m[i].param == p) {
            ControlInput in(bus);
            in.press(m[i].tab, m[i].rect.x + m[i].rect.w / 2, m[i].rect.y + m[i].rect.h / 2);
            in.release();
            break;
        }
        glue.sync(bus);
        glue.settleForge(bus);     // a build setting rebuilds in the background
        glue.sync(bus);
    }
    void loadLayer(int slot, const std::vector<float>& mono) {
        putOnTrackOne(mono);
        const ParamId b[4] = {ParamId::OneNote_Layer1, ParamId::OneNote_Layer2,
                              ParamId::OneNote_Layer3, ParamId::OneNote_Layer4};
        click(b[slot]);
        glue.settleForge(bus);
        glue.sync(bus);
    }
    void knob(ParamId p, float v) { bus.set(p, v); glue.sync(bus); glue.settleForge(bus); }
    void key(int n, bool on) { bus.set(keyboardKeyParam(n), on ? 1.0f : 0.0f); }
    std::vector<float> render(double seconds, const float* input = nullptr) {
        const auto total = static_cast<std::size_t>(seconds * kSr);
        std::vector<float> out, buf(kBlock * 2);
        std::size_t done = 0;
        while (out.size() < total) {
            glue.sync(bus);
            io.processBlock(input ? input + 2 * done : nullptr, buf.data());
            for (std::size_t i = 0; i < kBlock; ++i) out.push_back(buf[2 * i]);
            done += kBlock;
        }
        out.resize(total);
        return out;
    }
};

double rmsRange(const std::vector<float>& v, double a, double b) {
    const auto i0 = static_cast<std::size_t>(a * kSr), i1 = std::min(v.size(), static_cast<std::size_t>(b * kSr));
    double e = 0.0;
    for (std::size_t i = i0; i < i1; ++i) e += static_cast<double>(v[i]) * static_cast<double>(v[i]);
    return i1 > i0 ? std::sqrt(e / static_cast<double>(i1 - i0)) : 0.0;
}
double dbOf(double x) { return 20.0 * std::log10(std::max(x, 1e-12)); }
double pitchAt(const std::vector<float>& v, double t) {
    hem::dsp::Yin y(kSr, 2048); y.setRange(50.0f, 2000.0f);
    return static_cast<double>(y.estimate(v.data() + static_cast<std::size_t>(t * kSr), 2048));
}
std::string f2s(double x) { return std::to_string(x); }

void gate_ForgeLayerPlaysAcrossTheKeyboard() {
    ForgeRig rig;
    rig.loadLayer(0, note(220.0, 1.5));   // one A3 note
    check(std::lround(rig.bus.get(ParamId::Phys_Mode)) == 3,
          "1-Note Forger: loading a layer puts the forged instrument on the keyboard");
    rig.key(57, true); const auto a3 = rig.render(0.5); rig.key(57, false); rig.render(0.6);
    rig.key(69, true); const auto a4 = rig.render(0.5); rig.key(69, false); rig.render(0.6);
    rig.key(62, true); const auto d4 = rig.render(0.5); rig.key(62, false);
    const double fA3 = pitchAt(a3, 0.2), fA4 = pitchAt(a4, 0.2), fD4 = pitchAt(d4, 0.2);
    check(std::fabs(fA3 - 220.0) < 3.0 && std::fabs(fA4 - 440.0) < 5.0 && std::fabs(fD4 - 293.66) < 4.0,
          "1-Note Forger: one recorded A3 plays in tune on every key (A3, A4, D4)",
          f2s(fA3) + " / " + f2s(fA4) + " / " + f2s(fD4) + " Hz");

    rig.click(ParamId::Phys_Mode);   // first mode button = PLUCKED STRING
    // (the manifest's first Phys_Mode control is ModePlucked)
    check(std::lround(rig.bus.get(ParamId::Phys_Mode)) == 0,
          "1-Note Forger: a physical-model mode button takes the keyboard back");
}

void gate_ForgeEnvelopeKnobs() {
    auto play = [](auto setup, double hold, double tail) {
        ForgeRig rig;
        rig.loadLayer(0, note(220.0, 1.5));
        setup(rig);
        rig.key(57, true);
        auto v = rig.render(hold);
        rig.key(57, false);
        auto t = rig.render(tail);
        v.insert(v.end(), t.begin(), t.end());
        return v;
    };
    const auto fast = play([](ForgeRig& r){ r.knob(ParamId::OneNote_Attack, 0.0f); }, 0.4, 0.1);
    const auto slow = play([](ForgeRig& r){ r.knob(ParamId::OneNote_Attack, 0.8f); }, 0.4, 0.1);
    check(dbOf(rmsRange(fast, 0.0, 0.05)) - dbOf(rmsRange(slow, 0.0, 0.05)) > 12.0,
          "1-Note Forger ATTACK: a slow attack fades the note in",
          "first 50 ms: " + f2s(dbOf(rmsRange(fast, 0, 0.05))) + " vs " + f2s(dbOf(rmsRange(slow, 0, 0.05))) + " dB");

    const auto lowSus  = play([](ForgeRig& r){ r.knob(ParamId::OneNote_Sustain, 0.15f); r.knob(ParamId::OneNote_Decay, 0.05f); }, 0.6, 0.05);
    const auto highSus = play([](ForgeRig& r){ r.knob(ParamId::OneNote_Sustain, 1.0f); }, 0.6, 0.05);
    check(dbOf(rmsRange(highSus, 0.4, 0.6)) - dbOf(rmsRange(lowSus, 0.4, 0.6)) > 10.0,
          "1-Note Forger SUSTAIN + DECAY: the held level follows the sustain knob",
          f2s(dbOf(rmsRange(highSus, 0.4, 0.6))) + " vs " + f2s(dbOf(rmsRange(lowSus, 0.4, 0.6))) + " dB");

    const auto slowDecay = play([](ForgeRig& r){ r.knob(ParamId::OneNote_Sustain, 0.15f); r.knob(ParamId::OneNote_Decay, 1.5f); }, 0.6, 0.05);
    check(dbOf(rmsRange(slowDecay, 0.3, 0.4)) - dbOf(rmsRange(lowSus, 0.3, 0.4)) > 6.0,
          "1-Note Forger DECAY: a long decay falls to the sustain level more slowly");

    const auto shortRel = play([](ForgeRig& r){ r.knob(ParamId::OneNote_Release, 0.02f); }, 0.3, 0.8);
    const auto longRel  = play([](ForgeRig& r){ r.knob(ParamId::OneNote_Release, 2.0f); }, 0.3, 0.8);
    check(dbOf(rmsRange(longRel, 0.5, 0.8)) - dbOf(rmsRange(shortRel, 0.5, 0.8)) > 30.0,
          "1-Note Forger RELEASE: a long release rings on after the key is let go",
          f2s(dbOf(rmsRange(longRel, 0.5, 0.8))) + " vs " + f2s(dbOf(rmsRange(shortRel, 0.5, 0.8))) + " dB");

    const auto vt0 = play([](ForgeRig& r){ r.knob(ParamId::OneNote_VelocityTrack, 0.0f); }, 0.3, 0.0);
    const auto vt1 = play([](ForgeRig& r){ r.knob(ParamId::OneNote_VelocityTrack, 1.0f); }, 0.3, 0.0);
    check(dbOf(rmsRange(vt0, 0.05, 0.3)) - dbOf(rmsRange(vt1, 0.05, 0.3)) > 3.0,
          "1-Note Forger VELOCITY TRACK: full tracking makes a soft key quieter",
          f2s(dbOf(rmsRange(vt0, 0.05, 0.3))) + " vs " + f2s(dbOf(rmsRange(vt1, 0.05, 0.3))) + " dB");
}

void gate_ForgeRoundRobinMonoPoly() {
    auto twoHits = [](int rr) {
        ForgeRig rig;
        rig.loadLayer(0, note(220.0, 1.5));
        rig.knob(ParamId::OneNote_RoundRobin, static_cast<float>(rr));
        rig.key(57, true); auto a = rig.render(0.3); rig.key(57, false); rig.render(0.5);
        rig.key(57, true); auto b = rig.render(0.3);
        return std::make_pair(pitchAt(a, 0.1), pitchAt(b, 0.1));
    };
    const auto one = twoHits(1), four = twoHits(4);
    const double c1 = 1200.0 * std::log2(one.second / one.first);
    const double c4 = 1200.0 * std::log2(four.second / four.first);
    check(std::fabs(c1) < 0.5 && std::fabs(c4) > 2.0,
          "1-Note Forger ROUND ROBIN: with 4 takes a repeated note comes out slightly different",
          "1 take: " + f2s(c1) + " cents apart, 4 takes: " + f2s(c4) + " cents apart");

    auto chord = [](float monoPoly) {
        ForgeRig rig;
        rig.loadLayer(0, note(220.0, 1.5));
        rig.knob(ParamId::OneNote_MonoPoly, monoPoly);
        rig.knob(ParamId::OneNote_Release, 0.02f);
        rig.key(57, true); rig.render(0.2);
        rig.key(64, true);
        auto v = rig.render(0.4);
        return rmsRange(v, 0.1, 0.4);
    };
    const double poly = chord(1.0f), mono = chord(0.0f);
    check(dbOf(poly) - dbOf(mono) > 2.0,
          "1-Note Forger MONO/POLY: poly holds both notes, mono cuts the first",
          "two keys: poly " + f2s(dbOf(poly)) + " dB, mono " + f2s(dbOf(mono)) + " dB");
}

void gate_ForgeBuildSettings() {
    // Formant shift: same pitch, different tone colour.
    auto bright = [](const std::vector<float>& v) {
        double num = 0.0, den = 0.0;
        for (std::size_t i = 1; i < v.size(); ++i) {
            num += static_cast<double>(v[i] - v[i - 1]) * static_cast<double>(v[i] - v[i - 1]);
            den += static_cast<double>(v[i]) * static_cast<double>(v[i]);
        }
        return den > 0 ? std::sqrt(num / den) : 0.0;
    };
    auto playWith = [](auto setup, const std::vector<float>& src) {
        ForgeRig rig;
        rig.loadLayer(0, src);
        setup(rig);
        rig.key(57, true);
        return rig.render(0.6);
    };
    const auto src = note(220.0, 1.5);
    const auto plain = playWith([](ForgeRig&){}, src);
    const auto up = playWith([](ForgeRig& r){ r.knob(ParamId::OneNote_FormantShift, 7.0f); }, src);
    check(std::fabs(pitchAt(up, 0.2) / pitchAt(plain, 0.2) - 1.0) < 0.02 && bright(up) > bright(plain) * 1.1,
          "1-Note Forger FORMANT SHIFT: brighter tone colour, same pitch",
          "pitch " + f2s(pitchAt(plain, 0.2)) + " -> " + f2s(pitchAt(up, 0.2)) + " Hz, brightness " +
          f2s(bright(plain)) + " -> " + f2s(bright(up)));

    // Auto-trim: a note recorded after 0.4 s of silence starts on the key.
    const auto late = note(220.0, 1.5, 0.4);
    const auto trimmed = playWith([](ForgeRig&){}, late);
    const auto untrimmed = playWith([](ForgeRig& r){ r.click(ParamId::OneNote_AutoTrim); }, late);
    check(dbOf(rmsRange(trimmed, 0.0, 0.2)) > -30.0 && dbOf(rmsRange(untrimmed, 0.0, 0.2)) < -80.0,
          "1-Note Forger AUTO-TRIM: on = the note sounds at once; off = the recorded silence plays first",
          "first 0.2 s: on " + f2s(dbOf(rmsRange(trimmed, 0, 0.2))) + " dB, off " + f2s(dbOf(rmsRange(untrimmed, 0, 0.2))) + " dB");

    // Sustain loop: a 0.6 s note held for 2 s keeps sounding; the seam
    // crossfade changes the looped audio.
    const auto shortNote = note(220.0, 0.6);
    auto hold = [&](bool xfade) {
        ForgeRig rig;
        rig.loadLayer(0, shortNote);
        if (!xfade) rig.click(ParamId::OneNote_LoopCrossfade);
        rig.knob(ParamId::OneNote_Sustain, 1.0f);
        rig.key(57, true);
        return rig.render(2.0);
    };
    const auto withX = hold(true), noX = hold(false);
    double d = 0.0;
    for (std::size_t i = 0; i < withX.size(); ++i) d += std::fabs(static_cast<double>(withX[i] - noX[i]));
    check(dbOf(rmsRange(withX, 1.5, 2.0)) > -40.0,
          "1-Note Forger sustain loop: a short note keeps sounding while the key is held",
          "1.5-2.0 s: " + f2s(dbOf(rmsRange(withX, 1.5, 2.0))) + " dB");
    check(d / static_cast<double>(withX.size()) > 1e-5,
          "1-Note Forger LOOP CROSSFADE changes the looped sound (blended seam)");
}

void gate_ForgeRecordInput() {
    ForgeRig rig;
    rig.click(ParamId::OneNote_RecordInput);
    const bool listening = rig.bus.get(ParamId::OneNote_RecordInput) >= 0.5f;
    // Into the sound card: 0.3 s of silence, a 1 s A3 note, then silence.
    const auto played = note(220.0, 1.0, 0.3);
    std::vector<float> stereo(static_cast<std::size_t>(2.4 * kSr) * 2 + kBlock * 2, 0.0f);
    for (std::size_t i = 0; i < played.size(); ++i) { stereo[2 * i] = played[i]; stereo[2 * i + 1] = played[i]; }
    rig.render(2.4, stereo.data());
    rig.glue.settleForge(rig.bus);
    rig.glue.sync(rig.bus);
    const bool released = rig.bus.get(ParamId::OneNote_RecordInput) < 0.5f;
    const bool loaded = rig.glue.forgeBench().hasLayer(0);
    rig.key(69, true);
    const auto v = rig.render(0.5);
    check(listening && released && loaded && std::fabs(pitchAt(v, 0.2) - 440.0) < 5.0,
          "1-Note Forger REC INPUT: one note played into the sound card becomes a playable instrument",
          std::string("listening ") + (listening ? "yes" : "no") + ", stopped by itself " + (released ? "yes" : "no") +
          ", A4 plays at " + f2s(pitchAt(v, 0.2)) + " Hz");
}

void gate_ForgeAllocationFree() {
    ForgeRig rig;
    rig.loadLayer(0, note(220.0, 1.0));
    rig.loadLayer(1, note(330.0, 1.0));
    rig.knob(ParamId::OneNote_RoundRobin, 4.0f);
    std::vector<float> buf(kBlock * 2);
    rig.render(0.1);
    const auto before = threadAllocCounts();
    for (int i = 0; i < 300; ++i) {
        rig.key(57 + (i % 12), (i % 3) != 0);
        rig.glue.applyPendingNotes();
        rig.io.processBlock(nullptr, buf.data());
    }
    const auto after = threadAllocCounts();
    check(after.allocs == before.allocs,
          "1-Note Forger: playing the forged instrument does zero heap work on the audio path",
          std::to_string(after.allocs - before.allocs) + " allocs");
}

} // namespace

void runForgeGates() {
    gate_ForgeLayerPlaysAcrossTheKeyboard();
    gate_ForgeEnvelopeKnobs();
    gate_ForgeRoundRobinMonoPoly();
    gate_ForgeBuildSettings();
    gate_ForgeRecordInput();
    gate_ForgeAllocationFree();
}

} // namespace hem::test
