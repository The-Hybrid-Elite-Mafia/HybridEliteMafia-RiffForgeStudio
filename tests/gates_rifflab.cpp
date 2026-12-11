// Riff Lab gates: the Surgical Riff Repair knobs change what track 1 PLAYS.
// Each gate turns knobs on the ParamBus, lets the background render finish
// (EngineGlue::settleRiffLab, what the UI does over a few frames), then
// renders the live audio path and measures it.
#include "AllocProbe.hpp"
#include "TestKit.hpp"
#include "audio/AudioIo.hpp"
#include "dsp/Onset.hpp"
#include "dsp/Yin.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/FaceLayout.hpp"
#include "ui/FaceOverlay.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace hem::test {
namespace {

using namespace hem::ui;
constexpr double kSr = 48000.0;
constexpr std::size_t kBlock = 512;

// A plucked riff: 8 notes of A3 (220 Hz), each struck a little late
// against the 120 BPM 1/8 grid (0.25 s), like a loose live take.
std::shared_ptr<hem::SourceBuffer> looseRiff(double spacing = 0.25) {
    const double pi = 3.14159265358979;
    const std::size_t n = static_cast<std::size_t>(2.2 * kSr);
    std::vector<float> x(n, 0.0f);
    const double late[8] = {0.0, 0.031, 0.018, 0.042, 0.027, 0.036, 0.012, 0.039};
    for (int k = 0; k < 8; ++k) {
        const auto s0 = static_cast<std::size_t>((spacing * k + late[k]) * kSr);
        for (std::size_t i = 0; s0 + i < n && i < static_cast<std::size_t>(0.22 * kSr); ++i) {
            const double t = static_cast<double>(i) / kSr;
            x[s0 + i] += static_cast<float>(0.5 * std::exp(-t * 9.0) *
                         (std::sin(2 * pi * 220.0 * t) + 0.4 * std::sin(2 * pi * 440.0 * t)));
        }
    }
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate = static_cast<int>(kSr);
    src->numChannels = 1;
    src->channels.push_back(std::move(x));
    return src;
}

struct LabRig {
    ParamBus bus;
    EngineGlue glue{kSr};
    hem::audio::AudioIo io{kSr, kBlock, glue, bus};
    std::shared_ptr<hem::SourceBuffer> original;
    explicit LabRig(double spacing = 0.25) : original(looseRiff(spacing)) {
        hem::midi::BeatPattern empty; empty.clear();
        glue.setBeatPattern(empty);
        const int t = glue.timeline().addTrack("riff");
        hem::ClipPlacement pl;
        pl.lengthSamples = original->frames();
        glue.timeline().addClipToTrack(t, original, pl, "riff");
        glue.sync(bus);
    }
    void knob(ParamId p, float v) { bus.set(p, v); glue.sync(bus); glue.settleRiffLab(bus); }
    const hem::SourceBuffer* playing() const {
        return glue.timeline().track(0).clips().front().source.get();
    }
    std::int64_t clipLength() const {
        return glue.timeline().track(0).clips().front().clip.placement().lengthSamples;
    }
    // Play from the top and return the left channel.
    std::vector<float> play(double seconds) {
        bus.fire(ParamId::TransportStop); glue.sync(bus);
        bus.fire(ParamId::TransportPlay); glue.sync(bus);
        const auto total = static_cast<std::size_t>(seconds * kSr);
        std::vector<float> out, buf(kBlock * 2);
        while (out.size() < total) {
            glue.sync(bus);
            io.processBlock(nullptr, buf.data());
            for (std::size_t i = 0; i < kBlock; ++i) out.push_back(buf[2 * i]);
        }
        out.resize(total);
        return out;
    }
};

double pitchOf(const std::vector<float>& v, double atSec) {
    hem::dsp::Yin yin(kSr, 2048);
    yin.setRange(80.0f, 1000.0f);
    return static_cast<double>(yin.estimate(v.data() + static_cast<std::size_t>(atSec * kSr), 2048));
}

// Mean distance (ms) of the detected note starts from the 1/8 grid.
double gridError(const std::vector<float>& v) {
    hem::dsp::Onset onset; onset.init(kSr);
    const auto ons = onset.detect(v.data(), v.size(), 1.5f);
    if (ons.empty()) return 1e9;
    const double step = 0.25 * kSr;
    double e = 0.0;
    for (auto o : ons) {
        const double k = std::floor(static_cast<double>(o) / step + 0.5);
        e += std::fabs(static_cast<double>(o) - k * step);
    }
    return e / static_cast<double>(ons.size()) / kSr * 1000.0;
}

void gate_RiffLabNeutralByDefault() {
    LabRig rig;
    check(rig.playing() == rig.original.get(),
          "Riff Lab: with the knobs at default the riff plays untouched (same audio, no render)");
}

void gate_RiffLabTune() {
    LabRig rig;
    const double f0 = pitchOf(rig.play(1.0), 0.05);
    rig.knob(ParamId::RiffRepair_TdPsolaTune, 12.0f);
    const double f1 = pitchOf(rig.play(1.0), 0.05);
    check(rig.playing() != rig.original.get() && f0 > 0.0 && std::fabs(f1 / f0 - 2.0) < 0.06,
          "Riff Lab TUNE +12: track 1 now plays the riff an octave up",
          std::to_string(f0) + " Hz -> " + std::to_string(f1) + " Hz");

    rig.knob(ParamId::RiffRepair_FineTune, 50.0f);
    const double f2 = pitchOf(rig.play(1.0), 0.05);
    check(f2 > f1 * 1.01 && f2 < f1 * 1.05, "Riff Lab FINE TUNE +50 cents raises the riff a quarter tone",
          std::to_string(f1) + " Hz -> " + std::to_string(f2) + " Hz");

    // Formant lock changes the shifted sound (it is only heard when shifting).
    const auto locked = rig.play(1.0);
    rig.knob(ParamId::RiffRepair_TdPsolaFormantLock, 0.0f);
    const auto unlocked = rig.play(1.0);
    double d = 0.0;
    for (std::size_t i = 0; i < locked.size(); ++i) d += std::fabs(static_cast<double>(locked[i] - unlocked[i]));
    check(d / static_cast<double>(locked.size()) > 1e-4, "Riff Lab FORMANT LOCK changes the shifted riff");

    // Back to neutral: the very original audio comes back, bit for bit.
    rig.knob(ParamId::RiffRepair_TdPsolaTune, 0.0f);
    rig.knob(ParamId::RiffRepair_FineTune, 0.0f);
    check(rig.playing() == rig.original.get() && rig.clipLength() == rig.original->frames(),
          "Riff Lab: knobs back to neutral restore the original riff exactly");
}

void gate_RiffLabSpeedAndQuantize() {
    {
        LabRig rig;
        rig.knob(ParamId::RiffRepair_WsolaSpeed, 2.0f);
        const double ratio = static_cast<double>(rig.clipLength()) / static_cast<double>(rig.original->frames());
        const double fs = pitchOf(rig.play(1.0), 0.05);
        check(std::fabs(ratio - 0.5) < 0.03 && std::fabs(fs - 220.0) < 8.0,
              "Riff Lab SPEED x2: the riff plays in half the time at the same pitch",
              "length x" + std::to_string(ratio) + ", pitch " + std::to_string(fs) + " Hz");
    }
    {
        LabRig rig;
        const double before = gridError(rig.play(2.2));
        rig.knob(ParamId::RiffRepair_WsolaQuantize, 1.0f);
        const double after = gridError(rig.play(2.2));
        check(after < before * 0.5,
              "Riff Lab QUANTIZE 100%: late notes are pulled onto the beat",
              "average distance from the grid " + std::to_string(before) + " ms -> " + std::to_string(after) + " ms");

    }
    {
        // Swing delays the off-beat 1/16 notes: a riff of straight 1/16s.
        LabRig rig(0.125);
        rig.knob(ParamId::RiffRepair_WsolaQuantize, 1.0f);
        const auto straight = rig.play(1.2);
        rig.knob(ParamId::RiffRepair_WsolaSwing, 0.75f);
        const auto swung = rig.play(1.2);
        hem::dsp::Onset onset; onset.init(kSr);
        const auto a = onset.detect(straight.data(), straight.size(), 1.5f);
        const auto b = onset.detect(swung.data(), swung.size(), 1.5f);
        // Full swing (75%) puts the off-beat 1/16 at 75% of the 1/8 pair:
        // the 2nd note lands half a 1/16 (62.5 ms at 120 BPM) later; the
        // 3rd (on the beat) does not move.
        const double d1 = (a.size() > 2 && b.size() > 2) ? static_cast<double>(b[1] - a[1]) / kSr * 1000.0 : 0.0;
        const double d2 = (a.size() > 2 && b.size() > 2) ? static_cast<double>(b[2] - a[2]) / kSr * 1000.0 : 99.0;
        check(std::fabs(d1 - 62.5) < 6.0 && std::fabs(d2) < 6.0,
              "Riff Lab SWING pushes the off-beat 1/16 notes late, leaves the beat alone",
              "off-beat moved " + std::to_string(d1) + " ms, on-beat " + std::to_string(d2) + " ms");
    }
}

void gate_RiffLabKeySnap() {
    // A riff a quarter tone flat of A3 is pulled onto A with correction on.
    LabRig rig;
    rig.bus.set(ParamId::SessionKey, 21.0f);   // A minor
    {
        auto edit = std::make_shared<hem::SourceBuffer>(*rig.original);
        // Re-make the riff at 213.7 Hz (~50 cents flat of A3).
        const double pi = 3.14159265358979;
        for (std::size_t i = 0; i < edit->channels[0].size(); ++i)
            edit->channels[0][i] = static_cast<float>(0.4 * std::sin(2 * pi * 213.7 * static_cast<double>(i) / kSr));
        hem::ClipPlacement pl; pl.lengthSamples = edit->frames();
        rig.glue.timeline().clear();
        rig.glue.timeline().addClipToTrack(rig.glue.timeline().addTrack("flat"), edit, pl, "flat");
        rig.glue.sync(rig.bus);
    }
    const double f0 = pitchOf(rig.play(1.0), 0.2);
    rig.knob(ParamId::RiffRepair_PitchCorrectionAmount, 1.0f);
    const double f1 = pitchOf(rig.play(1.0), 0.2);
    rig.knob(ParamId::RiffRepair_KeyScaleSnap, 0.5f);
    const double fHalf = pitchOf(rig.play(1.0), 0.2);
    check(std::fabs(f1 - 220.0) < 3.0 && fHalf > f0 + 1.0 && fHalf < f1 - 1.0,
          "Riff Lab PITCH CORRECTION + KEY SNAP pull a flat riff onto the key (half snap = half way)",
          std::to_string(f0) + " Hz -> full " + std::to_string(f1) + " Hz, half " + std::to_string(fHalf) + " Hz");
}

void gate_RiffLabNeverStallsTheUi() {
    LabRig rig;
    rig.bus.set(ParamId::RiffRepair_WsolaQuantize, 1.0f);
    rig.bus.set(ParamId::RiffRepair_TdPsolaTune, 3.0f);
    const auto t0 = std::chrono::steady_clock::now();
    rig.glue.sync(rig.bus);                      // starts the render, must not wait for it
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const bool startedInBackground = rig.glue.riffLab().busy();
    // The audio keeps playing the old riff with zero heap activity meanwhile.
    std::vector<float> buf(kBlock * 2);
    rig.bus.fire(ParamId::TransportPlay); rig.glue.sync(rig.bus);
    const auto before = threadAllocCounts();
    for (int i = 0; i < 200; ++i) rig.io.processBlock(nullptr, buf.data());
    const auto after = threadAllocCounts();
    rig.glue.settleRiffLab(rig.bus);
    check(startedInBackground && ms < 20.0,
          "Riff Lab: turning a knob never freezes the screen (the repair renders in the background)",
          "UI frame took " + std::to_string(ms) + " ms");
    check(after.allocs == before.allocs, "Riff Lab: audio path stays allocation-free while a repair renders",
          std::to_string(after.allocs - before.allocs) + " allocs");
}

void gate_RiffLabTransientSensitivity() {
    // Loud notes on the beat with quiet ghost notes between them: the
    // sensitivity knob decides whether the ghosts count as notes. Each note
    // rings on until the next one (2 ms fade): an earlier version cut the
    // loud notes off dead at 110 ms, and the detector's hits on those cuts
    // were being counted as the ghost notes.
    const double pi = 3.14159265358979;
    std::vector<float> x(static_cast<std::size_t>(2.0 * kSr), 0.0f);
    const auto len  = static_cast<std::size_t>(0.124 * kSr);
    const auto fade = static_cast<std::size_t>(0.002 * kSr);
    for (int k = 0; k < 16; ++k) {
        const double amp = (k % 2 == 0) ? 0.6 : 0.06;          // ghost = -20 dB
        const auto s0 = static_cast<std::size_t>(0.125 * k * kSr);
        for (std::size_t i = 0; s0 + i < x.size() && i < len; ++i) {
            const double t = static_cast<double>(i) / kSr;
            double g = amp * std::exp(-t * 20.0);
            if (len - i < fade) g *= static_cast<double>(len - i) / static_cast<double>(fade);
            x[s0 + i] += static_cast<float>(g * std::sin(2 * pi * 330.0 * t));
        }
    }
    hem::dsp::RiffRepair r; r.init(kSr);
    hem::dsp::RiffRepairParams lo, hi;
    lo.transientSensitivity = 0.0f; hi.transientSensitivity = 1.0f;
    const auto nLo = r.onsets(x.data(), x.size(), lo).size();
    const auto nHi = r.onsets(x.data(), x.size(), hi).size();
    check(nLo >= 7 && nLo <= 9 && nHi >= 14,
          "Riff Lab TRANSIENT SENSITIVITY: low hears only the strong notes, high also the ghost notes",
          "low " + std::to_string(nLo) + " notes, high " + std::to_string(nHi) + " notes (8 strong + 8 ghost)");
}

void gate_RiffLabMelody() {
    // A real riff has several notes. Three 0.5 s notes, each a little out
    // of tune: A3 +0, C4 +25 cents, E4 -30 cents (A minor).
    const double pi = 3.14159265358979;
    const double hz[3] = {220.0, 261.63 * std::pow(2.0, 25.0 / 1200.0), 329.63 * std::pow(2.0, -30.0 / 1200.0)};
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate = static_cast<int>(kSr); src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(1.5 * kSr), 0.0f));
    for (std::size_t i = 0; i < src->channels[0].size(); ++i) {
        const double t = static_cast<double>(i) / kSr;
        const int k = std::min(2, static_cast<int>(t / 0.5));
        const double tn = t - 0.5 * k;
        src->channels[0][i] = static_cast<float>(0.4 * std::exp(-tn * 2.0) *
            (std::sin(2 * pi * hz[k] * tn) + 0.3 * std::sin(4 * pi * hz[k] * tn)));
    }
    LabRig rig;
    rig.bus.set(ParamId::SessionKey, 21.0f);    // A minor
    rig.glue.timeline().clear();
    hem::ClipPlacement pl; pl.lengthSamples = src->frames();
    rig.glue.timeline().addClipToTrack(rig.glue.timeline().addTrack("melody"), src, pl, "melody");
    rig.glue.sync(rig.bus);

    auto noteHz = [&](const std::vector<float>& v, int k) { return pitchOf(v, 0.5 * k + 0.15); };
    rig.knob(ParamId::RiffRepair_TdPsolaTune, 12.0f);
    const auto up = rig.play(1.5);
    bool octave = true;
    std::string detail;
    for (int k = 0; k < 3; ++k) {
        const double f = noteHz(up, k);
        octave = octave && std::fabs(1200.0 * std::log2(f / (2.0 * hz[k]))) < 15.0;
        detail += std::to_string(static_cast<int>(f)) + " ";
    }
    check(octave, "Riff Lab TUNE on a 3-note riff: every note moves up an octave (not just one pitch)",
          detail + "Hz (want " + std::to_string(static_cast<int>(2 * hz[0])) + " " +
          std::to_string(static_cast<int>(2 * hz[1])) + " " + std::to_string(static_cast<int>(2 * hz[2])) + ")");

    rig.knob(ParamId::RiffRepair_TdPsolaTune, 0.0f);
    rig.knob(ParamId::RiffRepair_PitchCorrectionAmount, 1.0f);
    const auto fixed = rig.play(1.5);
    const double want[3] = {220.0, 261.63, 329.63};
    bool tuned = true;
    detail.clear();
    for (int k = 0; k < 3; ++k) {
        const double c = 1200.0 * std::log2(noteHz(fixed, k) / want[k]);
        tuned = tuned && std::fabs(c) < 8.0;
        detail += std::to_string(static_cast<int>(std::lround(c))) + " ";
    }
    check(tuned, "Riff Lab PITCH CORRECTION on a 3-note riff: each note pulled onto its own key note",
          "cents off after: " + detail + "(before: 0 +25 -30)");
}

} // namespace

void gate_BrowserListRows() {
    // The VST3 browser list: every visible row is clickable, rows map in
    // order, and points outside the list are not rows.
    const auto& L = hem::ui::layout::kArrBrowserList;
    const int rows = hem::ui::browserVisibleRows();
    bool inOrder = rows >= 15;
    for (int r = 0; r < rows && inOrder; ++r)
        inOrder = hem::ui::browserRowHit(L.x + 40, L.y + 34 + r * 26 + 8) == r;
    const bool outside = hem::ui::browserRowHit(L.x - 5, L.y + 60) == -1 &&
                         hem::ui::browserRowHit(L.x + 40, L.y + L.h + 5) == -1 &&
                         hem::ui::browserRowHit(L.x + 40, L.y + 5) == -1;
    check(inOrder && outside, "Browser: VST3 list rows are clickable top to bottom", std::to_string(rows) + " rows shown");
}

void runRiffLabGates() {
    gate_BrowserListRows();
    gate_RiffLabNeutralByDefault();
    gate_RiffLabTune();
    gate_RiffLabSpeedAndQuantize();
    gate_RiffLabKeySnap();
    gate_RiffLabMelody();
    gate_RiffLabTransientSensitivity();
    gate_RiffLabNeverStallsTheUi();
}

} // namespace hem::test
