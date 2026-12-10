// Riff Repair gates: the surgical Riff Repair orchestrator and the
// Extract-Audio-to-MIDI buttons. Every test drives the real WSOLA /
// TD-PSOLA / YIN / onset engines on a known synthetic fixture and
// measures the actual result -- note counts, pitch in Hz, buffer length,
// onset positions -- never an existence check.

#include "TestKit.hpp"

#include "ai/AceStepLocalBridge.hpp"
#include "daw/Timeline.hpp"
#include "dsp/RiffRepair.hpp"
#include "midi/MidiNote.hpp"
#include "midi/PatternForge.hpp"
#include "project/ProjectCommands.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

namespace hem::test {

namespace {

constexpr double kSr = 48000.0;

std::vector<float> sine(double hz, double seconds, double sr = kSr, float amp = 0.5f) {
    const std::size_t n = static_cast<std::size_t>(seconds * sr);
    std::vector<float> out(n);
    const double w = 2.0 * std::numbers::pi * hz / sr;
    for (std::size_t i = 0; i < n; ++i)
        out[i] = amp * static_cast<float>(std::sin(w * static_cast<double>(i)));
    return out;
}

// A train of short decaying bursts: a clean fixture for the onset detector.
std::vector<float> burstTrain(int bursts, double gapSec, double sr = kSr) {
    const std::size_t gap = static_cast<std::size_t>(gapSec * sr);
    std::vector<float> out(gap * static_cast<std::size_t>(bursts), 0.0f);
    const double w = 2.0 * std::numbers::pi * 220.0 / sr;
    for (int b = 0; b < bursts; ++b) {
        const std::size_t start = static_cast<std::size_t>(b) * gap;
        for (std::size_t i = 0; i < gap / 2 && start + i < out.size(); ++i) {
            const double env = std::exp(-6.0 * static_cast<double>(i) /
                                        (static_cast<double>(gap) / 2.0));
            out[start + i] = 0.6f * static_cast<float>(
                env * std::sin(w * static_cast<double>(i)));
        }
    }
    return out;
}

// A compact on/off signature of a beat pattern, for "did it change" tests.
std::string beatSignature(const hem::midi::BeatPattern& p) {
    std::string s;
    for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane) {
        const auto& row = p.row(static_cast<hem::midi::DrumLane>(lane));
        for (const auto& st : row.steps) s += st.on ? '1' : '0';
    }
    return s;
}

// Captures whether the last multipart body the mock saw carried WAV bytes.
bool g_sawRiffInBody = false;

std::vector<std::uint8_t> captureResponder(const std::string&, const std::string& path,
                                           const std::vector<std::uint8_t>& body,
                                           const std::string&, int& status) {
    status = 200;
    if (path == "/release_task") {
        // A RIFF/WAVE source attached by "Send Riff" shows up in the body.
        const std::string needle = "RIFF";
        const std::string hay(body.begin(), body.end());
        if (hay.find(needle) != std::string::npos) g_sawRiffInBody = true;
        const std::string json = R"({"task_id":"hem-send-1","state":"QUEUED"})";
        return {json.begin(), json.end()};
    }
    return {};
}

bool inDMinor(int midi) {
    // D natural minor pitch classes relative to C: D,E,F,G,A,Bb,C = 2,4,5,7,9,10,0
    static const int pcs[7] = {0, 2, 4, 5, 7, 9, 10};
    const int pc = ((midi % 12) + 12) % 12;
    for (int d : pcs) if (d == pc) return true;
    return false;
}

} // namespace

void runRiffRepairGates() {
    using namespace hem::ui;

    // --- snapMidiToKey: off-scale note moves onto the D-minor scale ---
    {
        // C#5 = MIDI 73 is NOT in D minor; it must snap to a scale degree.
        const int snapped = hem::dsp::snapMidiToKey(73, 14 /*D minor*/);
        check(inDMinor(snapped),
              "snapMidiToKey: C#5 snaps onto D-minor",
              "got MIDI " + std::to_string(snapped));
        check(std::abs(snapped - 73) <= 2,
              "snapMidiToKey: snap stays within 2 semitones",
              "delta " + std::to_string(snapped - 73));
        // A note already in scale is unchanged (D5 = 74).
        check(hem::dsp::snapMidiToKey(74, 14) == 74,
              "snapMidiToKey: in-scale D5 unchanged");
    }

    // --- Onset sensitivity knob changes the onset count ---
    {
        const auto sig = burstTrain(8, 0.25);
        hem::dsp::RiffRepair r;
        r.init(kSr);
        hem::dsp::RiffRepairParams lo;  lo.transientSensitivity = 0.0f;  // few
        hem::dsp::RiffRepairParams hi;  hi.transientSensitivity = 1.0f;  // many
        const auto nLo = r.onsets(sig.data(), sig.size(), lo).size();
        const auto nHi = r.onsets(sig.data(), sig.size(), hi).size();
        check(nHi >= nLo && nHi > 0,
              "RiffRepair onsets: higher sensitivity finds >= as many onsets",
              "lo=" + std::to_string(nLo) + " hi=" + std::to_string(nHi));
    }

    // --- WSOLA speed knob changes the repaired length ---
    {
        const auto sig = sine(220.0, 1.0);
        hem::dsp::RiffRepair r;
        r.init(kSr);
        hem::dsp::RiffRepairParams slow; slow.speed = 2.0f; slow.quantizeStrength = 0.0f;
        hem::dsp::RiffRepairParams fast; fast.speed = 0.5f; fast.quantizeStrength = 0.0f;
        const auto outSlow = r.quantize(sig.data(), sig.size(), 120.0, slow);
        const auto outFast = r.quantize(sig.data(), sig.size(), 120.0, fast);
        const double rSlow = static_cast<double>(outSlow.size()) /
                             static_cast<double>(sig.size());
        const double rFast = static_cast<double>(outFast.size()) /
                             static_cast<double>(sig.size());
        // SPEED is playback speed: 2.0 plays twice as fast (half as long).
        check(rSlow > 0.35 && rSlow < 0.65,
              "RiffRepair quantize: speed 2.0 plays twice as fast (half the length)",
              "ratio " + std::to_string(rSlow));
        check(rFast > 1.6 && rFast < 2.4,
              "RiffRepair quantize: speed 0.5 plays half as fast (twice the length)",
              "ratio " + std::to_string(rFast));
    }

    // --- Pitch correction snaps an off-key tone toward the scale ---
    {
        // C#5 ~ 554.37 Hz, off the D-minor scale.
        const auto sig = sine(554.37, 0.5);
        hem::dsp::RiffRepair r;
        r.init(kSr);
        hem::dsp::RiffRepairParams p;
        p.key = 14; p.keyScaleSnapAmount = 1.0f; p.pitchCorrectionAmount = 1.0f;
        p.speed = 1.0f; p.quantizeStrength = 0.0f;
        float dHz = -1.0f, tHz = -1.0f;
        auto out = r.pitchCorrect(sig.data(), sig.size(), p, dHz, tHz);
        check(dHz > 520.0f && dHz < 580.0f,
              "RiffRepair pitchCorrect: YIN detects the C#5 tone",
              "detected " + std::to_string(dHz) + " Hz");
        // Target should move down toward C5 (~523.25) or up toward D5 (~587.33).
        check(tHz > 0.0f && std::abs(tHz - dHz) > 5.0f,
              "RiffRepair pitchCorrect: off-key tone retuned toward scale",
              "target " + std::to_string(tHz) + " Hz");
        // TD-PSOLA keeps the buffer roughly the same length as the input.
        const double lenRatio = out.empty() ? 0.0
            : static_cast<double>(out.size()) / static_cast<double>(sig.size());
        check(lenRatio > 0.8 && lenRatio < 1.2,
              "RiffRepair pitchCorrect: output keeps the input length",
              "ratio " + std::to_string(lenRatio));
    }

    // --- Pitch correction with amount 0 leaves the tone put ---
    {
        const auto sig = sine(554.37, 0.5);
        hem::dsp::RiffRepair r;
        r.init(kSr);
        hem::dsp::RiffRepairParams p;
        p.pitchCorrectionAmount = 0.0f; p.tuneSemitones = 0.0f; p.fineTuneCents = 0.0f;
        p.speed = 1.0f; p.quantizeStrength = 0.0f;
        float dHz = -1.0f, tHz = -1.0f;
        auto out = r.pitchCorrect(sig.data(), sig.size(), p, dHz, tHz);
        check(out.size() == sig.size(),
              "RiffRepair pitchCorrect: amount 0 is a pass-through");
    }

    // --- Extract: a 440 Hz tone yields one A4 note; silence yields none ---
    {
        const auto tone = sine(440.0, 0.6);
        hem::dsp::RiffRepair r;
        r.init(kSr);
        hem::dsp::RiffRepairParams p;
        p.speed = 1.0f; p.quantizeStrength = 0.0f;
        p.pitchCorrectionAmount = 0.0f;  // do not retune: measure the real pitch
        const auto notes = r.extract(tone.data(), tone.size(), 120.0, p);
        check(!notes.empty(), "RiffRepair extract: 440 Hz tone yields a note",
              std::to_string(notes.size()) + " note(s)");
        if (!notes.empty()) {
            int a4 = 0;
            for (const auto& n : notes) if (n.pitch == 69) ++a4;
            check(a4 >= 1, "RiffRepair extract: tone pitch is A4 (MIDI 69)",
                  "A4 notes " + std::to_string(a4));
        }

        std::vector<float> silence(static_cast<std::size_t>(0.6 * kSr), 0.0f);
        const auto none = r.extract(silence.data(), silence.size(), 120.0, p);
        check(none.empty(), "RiffRepair extract: silence yields no notes",
              std::to_string(none.size()) + " note(s)");
    }

    // --- Extract trigger through ProjectCommands writes a .mid ---
    {
        auto glue = std::make_unique<EngineGlue>(kSr);
        ParamBus bus;
        bus.resetToDefaults();

        const int trk = glue->timeline().addTrack("riff");
        auto src = std::make_shared<hem::SourceBuffer>();
        src->sampleRate  = static_cast<int>(kSr);
        src->numChannels = 1;
        src->channels.push_back(sine(440.0, 0.6));
        hem::ClipPlacement pl;
        pl.timelineStartSamples = 0;
        pl.lengthSamples        = static_cast<std::int64_t>(src->channels[0].size());
        pl.sourceOffsetSamples  = 0;
        glue->timeline().addClipToTrack(trk, src, pl, "riff");

        // No trigger set -> nothing happens.
        const std::string idle =
            hem::project::runRiffExtract(*glue, bus, "build/_riffmid");
        check(idle.empty(), "runRiffExtract: no status when button not pressed");

        bus.fire(ParamId::RiffRepair_ExtractAudioToMidi);
        const std::string status =
            hem::project::runRiffExtract(*glue, bus, "build/_riffmid");
        check(status.find("[MIDI] Extracted") != std::string::npos,
              "runRiffExtract: Extract button writes a .mid",
              status);
    }

    // --- ACE preset survives the per-tick tag rebuild (the clobber bug) ---
    {
        EngineGlue glue(kSr);
        ParamBus bus;
        bus.resetToDefaults();
        bus.fire(ParamId::Ace_PresetInstrumentalOnly);
        glue.sync(bus);                // apply preset
        glue.sync(bus);                // a second tick must NOT wipe it
        glue.sync(bus);
        const std::string tags = glue.aceTags().toTagsField();
        check(tags.find("instrumental") != std::string::npos &&
              tags.find("no vocals") != std::string::npos,
              "ACE preset: Instrumental-Only survives repeated sync (no clobber)",
              tags);
        check(tags.find("clean dry close-mic male lead vocal") == std::string::npos,
              "ACE preset: Instrumental-Only has no male lead vocal tag");
    }

    // --- ClearTags empties a filled tag set ---
    {
        EngineGlue glue(kSr);
        ParamBus bus;
        bus.resetToDefaults();
        bus.fire(ParamId::Ace_PresetCountryTrap);
        glue.sync(bus);
        const bool filled = !glue.aceTags().toTagsField().empty();
        bus.fire(ParamId::Ace_ClearTags);
        glue.sync(bus);
        glue.sync(bus);
        check(filled && glue.aceTags().toTagsField().empty(),
              "ACE ClearTags: a filled tag set clears and stays clear",
              glue.aceTags().toTagsField());
    }

    // --- Beat "Generate Country-Trap" re-rolls to a fresh pattern ---
    {
        EngineGlue glue(kSr);
        ParamBus bus;
        bus.resetToDefaults();
        const std::string def = beatSignature(glue.beatPattern());
        bus.fire(ParamId::Beat_GenerateCountryTrap);
        glue.sync(bus);
        const std::string gen1 = beatSignature(glue.beatPattern());
        bus.fire(ParamId::Beat_GenerateCountryTrap);
        glue.sync(bus);
        const std::string gen2 = beatSignature(glue.beatPattern());
        auto hits = [](const std::string& s) { return std::count(s.begin(), s.end(), '1'); };
        check(gen1 != def && gen2 != gen1,
              "Beat Generate: each press makes a different country-trap pattern");
        check(hits(gen1) > 10 && hits(gen2) > 10,
              "Beat Generate: the generated pattern is a full groove",
              "hits " + std::to_string(hits(gen1)) + "/" + std::to_string(hits(gen2)));
    }

    // --- Forge & Export .sfz writes an instrument pack from the clip ---
    {
        auto glue = std::make_unique<EngineGlue>(kSr);
        ParamBus bus;
        bus.resetToDefaults();
        const int trk = glue->timeline().addTrack("forge");
        auto src = std::make_shared<hem::SourceBuffer>();
        src->sampleRate  = static_cast<int>(kSr);
        src->numChannels = 1;
        src->channels.push_back(sine(220.0, 0.8));
        hem::ClipPlacement pl;
        pl.lengthSamples = static_cast<std::int64_t>(src->channels[0].size());
        glue->timeline().addClipToTrack(trk, src, pl, "forge");

        const std::string outRoot = "build/_forgepack";
        std::error_code ec; std::filesystem::remove_all(outRoot, ec);
        bus.fire(ParamId::OneNote_ForgeExportSfz);
        const std::string status = hem::project::runForgeExport(*glue, bus, outRoot);
        check(status.find("[FORGE] Forged") != std::string::npos,
              "runForgeExport: Forge button exports an .sfz pack", status);
        int sfz = 0, wav = 0;
        for (auto it = std::filesystem::recursive_directory_iterator(outRoot, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (it->path().extension() == ".sfz") ++sfz;
            if (it->path().extension() == ".wav") ++wav;
        }
        check(sfz >= 1 && wav >= 1,
              "runForgeExport: the pack has an .sfz and at least one .wav",
              "sfz=" + std::to_string(sfz) + " wav=" + std::to_string(wav));
    }

    // --- "Send Riff to Local ACE-Step" attaches the track riff as WAV ---
    {
        auto glue = std::make_unique<EngineGlue>(kSr);
        ParamBus bus;
        bus.resetToDefaults();
        const int trk = glue->timeline().addTrack("riff");
        auto src = std::make_shared<hem::SourceBuffer>();
        src->sampleRate  = static_cast<int>(kSr);
        src->numChannels = 1;
        src->channels.push_back(sine(330.0, 0.5));
        hem::ClipPlacement pl;
        pl.lengthSamples = static_cast<std::int64_t>(src->channels[0].size());
        glue->timeline().addClipToTrack(trk, src, pl, "riff");

        g_sawRiffInBody = false;
        hem::ai::AceStepLocalBridge bridge;
        bridge.overrideTransportForTest(captureResponder);
        bus.fire(ParamId::AceStep_LaunchFromTrack);
        const std::string status = hem::project::launchAceTask(*glue, bus, bridge);
        check(status.find("Send Riff") != std::string::npos &&
              status.find("hem-send-1") != std::string::npos,
              "launchAceTask: Send-Riff posts the task and reads the id", status);
        check(g_sawRiffInBody,
              "launchAceTask: Send-Riff attaches the track riff as WAV bytes");
    }
}

} // namespace hem::test
