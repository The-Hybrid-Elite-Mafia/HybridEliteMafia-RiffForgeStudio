// Piano roll gates: notes in the roll play in time through the Instrument
// Forge sound, every performance control changes the playback, the grid
// tools edit notes through the same code the window's mouse uses, and the
// roll survives Extract, MIDI import and Save/Open.
#include "AllocProbe.hpp"
#include "TestKit.hpp"
#include "audio/AudioIo.hpp"
#include "dsp/Onset.hpp"
#include "dsp/Yin.hpp"
#include "midi/MidiFile.hpp"
#include "project/ProjectCommands.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "ui/PianoRollView.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

namespace hem::test {
namespace {

using namespace hem::ui;
using hem::midi::Note;
constexpr double kSr = 48000.0;
constexpr std::size_t kBlock = 512;

struct RollRig {
    ParamBus bus;
    EngineGlue glue{kSr};
    hem::audio::AudioIo io{kSr, kBlock, glue, bus};
    RollRig() {
        hem::midi::BeatPattern e; e.clear(); glue.setBeatPattern(e);
        bus.set(ParamId::Phys_HarmonicDrive, 1.0f);   // a ringing string, easy to measure
        glue.sync(bus);
    }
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

Note mk(int step16, int len16, int pitch, int vel = 100) {
    Note n; n.startTick = step16 * 120; n.lengthTicks = len16 * 120 - 10;
    n.pitch = static_cast<std::uint8_t>(pitch); n.velocity = static_cast<std::uint8_t>(vel);
    return n;
}
std::vector<std::int64_t> onsetsOf(const std::vector<float>& v) {
    hem::dsp::Onset o; o.init(kSr);
    return o.detect(v.data(), v.size(), 1.5f);
}
double rms(const std::vector<float>& v, double a, double b) {
    const auto i0 = static_cast<std::size_t>(a * kSr), i1 = std::min(v.size(), static_cast<std::size_t>(b * kSr));
    double e = 0.0;
    for (std::size_t i = i0; i < i1; ++i) e += static_cast<double>(v[i]) * static_cast<double>(v[i]);
    return i1 > i0 ? std::sqrt(e / static_cast<double>(i1 - i0)) : 0.0;
}
double diff(const std::vector<float>& a, const std::vector<float>& b) {
    double d = 0.0;
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) d += std::fabs(static_cast<double>(a[i] - b[i]));
    return d / static_cast<double>(std::max<std::size_t>(1, a.size()));
}
std::string s(double x) { return std::to_string(x); }

void gate_RollPlaysInTime() {
    RollRig rig;
    const auto silent = rig.play(1.0);
    // Four quarter notes: A3 C4 D4 E4 at 120 BPM = every 0.5 s.
    rig.glue.setPianoRoll({mk(0, 2, 57), mk(4, 2, 60), mk(8, 2, 62), mk(12, 2, 64)});
    const auto v = rig.play(2.0);
    const auto on = onsetsOf(v);
    bool timed = on.size() >= 4;
    for (std::size_t k = 0; k < 4 && k < on.size(); ++k)
        timed = timed && std::fabs(static_cast<double>(on[k]) / kSr - 0.5 * static_cast<double>(k)) < 0.012;
    hem::dsp::Yin y(kSr, 2048); y.setRange(80.0f, 1000.0f);
    const double f = static_cast<double>(y.estimate(v.data() + static_cast<std::size_t>(1.05 * kSr), 2048));
    check(rms(silent, 0, 1) == 0.0 && timed && std::fabs(f - 293.66) < 4.0,
          "Piano roll: notes play on their beats through the Instrument Forge sound (D4 in tune)",
          std::to_string(on.size()) + " note starts, 3rd note " + s(f) + " Hz");

    // The roll loops over whole bars, 2 at least (4 s at 120 BPM): note 1
    // comes back at 4.0 s.
    const auto two = rig.play(4.6);
    const auto on2 = onsetsOf(two);
    bool looped = false;
    for (auto o : on2) looped = looped || std::fabs(static_cast<double>(o) / kSr - 4.0) < 0.012;
    check(looped, "Piano roll: the roll loops back to its first note after its length");
}

void gate_RollPerformanceControls() {
    const std::vector<Note> offbeats = {mk(0, 1, 62), mk(1, 1, 65), mk(2, 1, 69), mk(3, 1, 65),
                                        mk(8, 4, 50, 120), mk(8, 4, 53, 60), mk(8, 4, 57, 90)};
    auto render = [&](auto setup) {
        RollRig rig;
        rig.glue.setPianoRoll(offbeats);
        setup(rig);
        return rig.play(1.6);
    };
    const auto plain = render([](RollRig&){});
    // Swing: the off-beat 1/16 (2nd note) moves ~62 ms late.
    const auto sw = render([](RollRig& r){ r.bus.set(ParamId::Piano_Swing, 0.75f); });
    const auto a = onsetsOf(plain), b = onsetsOf(sw);
    const double moved = (a.size() > 1 && b.size() > 1) ? static_cast<double>(b[1] - a[1]) / kSr * 1000.0 : 0.0;
    check(std::fabs(moved - 62.5) < 8.0, "Piano roll SWING: off-beat 1/16 notes land late (62.5 ms at full swing)",
          s(moved) + " ms");

    // Quantize: notes drawn off the grid are pulled onto it.
    {
        auto loose = offbeats;
        for (auto& n : loose) n.startTick += 37;   // ~19 ms late at 120 BPM
        RollRig ref, q0, q1;
        ref.glue.setPianoRoll(offbeats);
        q0.glue.setPianoRoll(loose); q1.glue.setPianoRoll(loose);
        q0.bus.set(ParamId::Piano_Quantize, 0.0f);
        const auto r = onsetsOf(ref.play(1.0)), v0 = onsetsOf(q0.play(1.0)), v1 = onsetsOf(q1.play(1.0));
        const double late0 = (v0.empty() || r.empty()) ? 0 : static_cast<double>(v0[0] - r[0]) / kSr * 1000.0;
        const double late1 = (v1.empty() || r.empty()) ? 99 : static_cast<double>(v1[0] - r[0]) / kSr * 1000.0;
        check(late0 > 12.0 && std::fabs(late1) < 3.0, "Piano roll QUANTIZE: late notes snap onto the 1/16 grid",
              "first note " + s(late0) + " ms late unquantized, " + s(late1) + " ms quantized");
    }
    // Strum, Humanize, Arp, Velocity all change the sound.
    const auto st = render([](RollRig& r){ r.bus.set(ParamId::Piano_Strum, 1.0f); });
    const auto hu = render([](RollRig& r){ r.bus.set(ParamId::Piano_Humanize, 1.0f); });
    const auto ar = render([](RollRig& r){ r.bus.set(ParamId::Piano_Arpeggiator, 1.0f); });
    const auto ve = render([](RollRig& r){ r.bus.set(ParamId::Piano_Velocity, 0.0f); });
    check(diff(plain, st) > 1e-4, "Piano roll STRUM spreads the chord notes");
    check(diff(plain, hu) > 1e-4, "Piano roll HUMANIZE wobbles timing and velocity");
    check(diff(plain, ar) > 1e-4, "Piano roll ARP plays the chord as a rising arpeggio");
    check(diff(plain, ve) > 1e-4, "Piano roll VELOCITY off plays every note at full level");
    // Arp: the chord at 1.0 s becomes three separate 1/16 starts.
    int arpStarts = 0;
    for (auto o : onsetsOf(ar)) if (static_cast<double>(o) / kSr > 0.98 && static_cast<double>(o) / kSr < 1.4) ++arpStarts;
    check(arpStarts >= 3, "Piano roll ARP: the 3-note chord is heard as at least 3 separate starts",
          std::to_string(arpStarts) + " starts");
}

void gate_RollGridTools() {
    RollRig rig;
    PianoRollEditor ed;
    // Cell for D4 (62) at step 4: row from the top, column from the left.
    const int loop = 3840;   // the grid always shows at least 2 bars
    const double colW = static_cast<double>(PianoRollEditor::kGridW) / (loop / 120);
    const double x = PianoRollEditor::kGridX + 4.5 * colW;
    const double y = PianoRollEditor::kGridY + (PianoRollEditor::kRows - 1 - (62 - ed.lowPitch()) + 0.5) * PianoRollEditor::kRowH;
    rig.bus.set(ParamId::Piano_Tool, 0.0f);                       // DRAW
    ed.press(rig.glue, rig.bus, x, y);
    ed.move(rig.glue, x + 3 * colW, y);                           // drag: 4 steps long
    ed.release();
    const bool drawn = rig.glue.pianoRoll().size() == 1 && rig.glue.pianoRoll()[0].pitch == 62 &&
                       rig.glue.pianoRoll()[0].startTick == 480 && rig.glue.pianoRoll()[0].lengthTicks > 400;
    check(drawn, "Piano roll DRAW: a click + drag on the grid draws a D4 1/4 note at beat 2");
    const auto v = rig.play(1.0);
    check(rms(v, 0.0, 0.45) == 0.0 && rms(v, 0.5, 0.9) > 1e-3, "Piano roll DRAW: the drawn note plays at beat 2");

    rig.bus.set(ParamId::Piano_Tool, 2.0f);                       // CHORD
    ed.press(rig.glue, rig.bus, PianoRollEditor::kGridX + 8.5 * colW, y);
    ed.release();
    check(rig.glue.pianoRoll().size() == 4, "Piano roll CHORD: one click adds a three-note chord",
          std::to_string(rig.glue.pianoRoll().size()) + " notes");

    rig.bus.set(ParamId::Piano_Tool, 1.0f);                       // ERASE
    ed.press(rig.glue, rig.bus, x, y);
    ed.release();
    check(rig.glue.pianoRoll().size() == 3, "Piano roll ERASE: clicking a note removes it",
          std::to_string(rig.glue.pianoRoll().size()) + " notes left");
}

void gate_RollFilesAndExtract() {
    namespace fs = std::filesystem;
    const std::string dir = "build/_pianoroll_gate";
    std::error_code ec; fs::remove_all(dir, ec); fs::create_directories(dir, ec);

    // MIDI file -> IMPORT -> piano roll.
    hem::midi::MidiFile mf; mf.setBpm(120.0);
    for (const auto& n : hem::midi::defaultHemRiff()) mf.addNote(n);
    mf.writeToFile(dir + "/riff.mid");
    RollRig rig;
    rig.bus.fire(ParamId::FileImportStems);
    const std::string st = hem::project::dispatchFileCommands(rig.glue, rig.bus, dir);
    check(rig.glue.pianoRoll().size() == hem::midi::defaultHemRiff().size(),
          "Piano roll: IMPORT of a .mid file puts its notes in the roll", st);

    // SAVE then NEW then OPEN brings the roll back.
    rig.bus.fire(ParamId::FileSave);
    hem::project::dispatchFileCommands(rig.glue, rig.bus, dir);
    rig.bus.fire(ParamId::FileNew);
    hem::project::dispatchFileCommands(rig.glue, rig.bus, dir);
    const bool cleared = rig.glue.pianoRoll().empty();
    rig.bus.fire(ParamId::FileOpen);
    hem::project::dispatchFileCommands(rig.glue, rig.bus, dir);
    check(cleared && rig.glue.pianoRoll().size() == hem::midi::defaultHemRiff().size(),
          "Piano roll: NEW clears it; SAVE + OPEN brings every note back");

    // EXTRACT AUDIO TO MIDI lands the notes in the roll.
    RollRig ex;
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate = static_cast<int>(kSr); src->numChannels = 1;
    src->channels.emplace_back(static_cast<std::size_t>(kSr), 0.0f);
    for (std::size_t i = 0; i < src->channels[0].size(); ++i)
        src->channels[0][i] = static_cast<float>(0.4 * std::sin(2 * 3.14159265358979 * 440.0 * static_cast<double>(i) / kSr));
    hem::ClipPlacement pl; pl.lengthSamples = src->frames();
    ex.glue.timeline().addClipToTrack(ex.glue.timeline().addTrack("t"), src, pl, "t");
    ex.bus.fire(ParamId::Piano_ExtractFromAudio);
    hem::project::dispatchFileCommands(ex.glue, ex.bus, dir);
    bool a4 = false;
    for (const auto& n : ex.glue.pianoRoll()) a4 = a4 || n.pitch == 69;
    check(a4, "Piano roll: EXTRACT FROM AUDIO puts the detected notes (A4) in the roll");
}

void gate_RollAllocationFree() {
    RollRig rig;
    rig.glue.setPianoRoll(hem::midi::defaultHemRiff());
    rig.bus.set(ParamId::Piano_Arpeggiator, 1.0f);
    rig.play(0.2);
    std::vector<float> buf(kBlock * 2);
    const auto before = threadAllocCounts();
    for (int i = 0; i < 1000; ++i) rig.io.processBlock(nullptr, buf.data());
    const auto after = threadAllocCounts();
    check(after.allocs == before.allocs, "Piano roll playback: zero heap activity on the audio path",
          std::to_string(after.allocs - before.allocs) + " allocs");
}

} // namespace

void runPianoRollGates() {
    gate_RollPlaysInTime();
    gate_RollPerformanceControls();
    gate_RollGridTools();
    gate_RollFilesAndExtract();
    gate_RollAllocationFree();
}

} // namespace hem::test
