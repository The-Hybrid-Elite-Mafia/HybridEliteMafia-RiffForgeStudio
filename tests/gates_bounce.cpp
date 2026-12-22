// Bounce gates: BOUNCE MASTER and EXPORT STEMS render the whole song,
// let the last notes ring out naturally, and produce stems that line up
// with (and add up to) the master.

#include "TestKit.hpp"

#include "dsp/PhysicalModels.hpp"
#include "midi/PatternForge.hpp"
#include "project/BounceEngine.hpp"
#include "project/ProjectCommands.hpp"
#include "project/WavIo.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace hem::test {

namespace {

using hem::ui::ParamId;
namespace fs = std::filesystem;

constexpr int kSr = 48000;

void clearPattern(hem::ui::EngineGlue& glue) {
    auto edit = glue.editBeatPattern();
    for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
        for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps)
            st.on = false;
}

// The longest ring-out a bounce allows with the factory's ring lengths.
const double kFactoryTail = 1.5 * static_cast<double>(hem::dsp::ringSecondsOf(hem::dsp::kFactoryRing));

// A clip of `seconds` that is a quiet 220 Hz tone, audible to its last sample.
void addToneClip(hem::ui::EngineGlue& glue, double seconds, std::int64_t start = 0) {
    const auto frames = static_cast<std::int64_t>(seconds * kSr + 0.5);
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate  = kSr;
    src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(frames)));
    for (std::int64_t i = 0; i < frames; ++i)
        src->channels[0][static_cast<std::size_t>(i)] =
            0.1f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 220.0 *
                                               static_cast<double>(i) / kSr)) + 0.05f;
    hem::ClipPlacement pl;
    pl.timelineStartSamples = start;
    pl.lengthSamples        = frames;
    auto& tl = glue.timeline();
    tl.addClipToTrack(tl.addTrack("Tone"), src, pl);
}

float peakIn(const hem::project::WavBuffer& w, double from, double to) {
    float p = 0.0f;
    const auto a = static_cast<std::size_t>(std::max(0.0, from * w.sampleRate));
    const auto b = std::min(static_cast<std::size_t>(to * w.sampleRate),
                            static_cast<std::size_t>(w.numFrames()));
    for (const auto& ch : w.channels)
        for (std::size_t i = a; i < b; ++i) p = std::max(p, std::fabs(ch[i]));
    return p;
}

std::string sec(std::int64_t frames) {
    return std::to_string(static_cast<double>(frames) / kSr) + " s";
}

// ---------------------------------------------------------------------------

void gate_SongLength() {
    {
        hem::ui::ParamBus bus;
        hem::ui::EngineGlue glue(kSr);
        addToneClip(glue, 23.4);
        const auto n = hem::project::songLengthFrames(glue, bus);
        check(n == 24LL * kSr, "Song length: 23.4 s of clips at 120 BPM = 12 whole bars = 24.0 s", sec(n));
    }
    {
        hem::ui::ParamBus bus;
        hem::ui::EngineGlue glue(kSr);
        const auto n = hem::project::songLengthFrames(glue, bus);
        check(n == 4LL * kSr, "Song length: empty timeline = one full 32-step pattern (2 bars, 4.0 s)", sec(n));
    }
    {
        hem::ui::ParamBus bus;
        hem::ui::EngineGlue glue(kSr);
        bus.set(ParamId::SessionBpm, 140.0f);
        addToneClip(glue, 10.0);
        // A 140 BPM bar is 1.7142857 s; 10 s needs 6 bars = 10.2857 s.
        const auto n = hem::project::songLengthFrames(glue, bus);
        check(n == 493715, "Song length at 140 BPM: 10 s of clips rounds up to 6 bars (493715 frames)",
              std::to_string(n));
    }
    {
        hem::ui::ParamBus bus;
        hem::ui::EngineGlue glue(kSr);
        addToneClip(glue, 2.0, 200LL * kSr);   // clip starting at 3:20
        const auto n = hem::project::songLengthFrames(glue, bus);
        check(n == 202LL * kSr, "Song length follows the LAST clip, wherever it starts (3:20 + 2 s)", sec(n));
    }
}

void gate_BounceButton_WholeSong() {
    hem::ui::ParamBus bus;
    hem::ui::EngineGlue glue(kSr);
    clearPattern(glue);
    addToneClip(glue, 23.4);
    glue.sync(bus);

    const std::string dir = "build/_bounce_song";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    bus.fire(ParamId::FileBounceMaster);
    const std::string msg = hem::project::dispatchFileCommands(glue, bus, dir);

    fs::path file;
    for (const auto& de : fs::directory_iterator(dir, ec))
        if (de.path().extension() == ".wav") file = de.path();
    const auto w = hem::project::readWav(file.string());
    check(w.numFrames() == 24LL * kSr,
          "BOUNCE MASTER: 23.4 s song -> exactly 24.0 s file (whole bars, no 8 s cap)",
          msg + " frames=" + std::to_string(w.numFrames()));
    check(peakIn(w, 23.0, 23.39) > 0.05f && peakIn(w, 23.41, 24.0) == 0.0f,
          "BOUNCE MASTER: the last 0.4 s of the clip is in the file, silence after it");
    fs::remove_all(dir, ec);
}

void gate_Bounce_ThreeMinuteSong() {
    hem::ui::ParamBus bus;
    hem::ui::EngineGlue glue(kSr);
    addToneClip(glue, 180.0);
    glue.sync(bus);
    const auto t0 = std::chrono::steady_clock::now();
    const auto w  = hem::project::renderSong(glue, bus);
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double len  = static_cast<double>(w.numFrames()) / kSr;
    check(len >= 180.0 && len <= 180.0 + kFactoryTail &&
          peakIn(w, 179.0, 180.0) > 0.05f,
          "Bounce: a 3-minute song with the beat playing renders to the end (plus ring-out)",
          std::to_string(len) + " s in " + std::to_string(took) + " s");
}

void gate_Bounce_RingOut() {
    // Only an 808 on the very last step (3.875 s) of a 4 s song.
    hem::ui::ParamBus bus;
    hem::ui::EngineGlue glue(kSr);
    clearPattern(glue);
    glue.editBeatPattern()->row(hem::midi::DrumLane::Deep808Sub).steps[31].on = true;
    glue.sync(bus);
    const auto w = hem::project::renderSong(glue, bus);
    const double len = static_cast<double>(w.numFrames()) / kSr;
    check(len > 4.1 && len < 4.0 + kFactoryTail,
          "Ring-out: an 808 hit on the last step decays naturally past the song end, not cut at 4.0 s",
          std::to_string(len) + " s");
    check(peakIn(w, 4.0, 4.1) > 0.001f && peakIn(w, len - 0.01, len) < 1.0e-4f,
          "Ring-out: sound continues after the song end and the file ends once it has died away");

    // ...and no new hit starts at the song end (step 1 of the next loop).
    // A short 808, so that the hit on step 1 is long gone by then.
    bus.set(ParamId::Phys_SubLength, 0.0f);
    hem::ui::EngineGlue g2(kSr);
    clearPattern(g2);
    g2.editBeatPattern()->row(hem::midi::DrumLane::Deep808Sub).steps[0].on = true;
    g2.sync(bus);
    const auto w2 = hem::project::renderSong(g2, bus);
    check(w2.numFrames() == 4LL * kSr && peakIn(w2, 3.99, 4.0) < 1.0e-4f,
          "Ring-out: no new beat hit starts once the song has ended",
          sec(w2.numFrames()));
}

void gate_Fiddle_ChopReleases() {
    hem::dsp::BowedString bw;
    bw.setSampleRate(kSr);
    bw.bow(330.0f, 0.6f, 0.5f);
    float held = 0.0f;
    for (int i = 0; i < kSr / 10; ++i) held = std::max(held, std::fabs(bw.process()));
    bw.release();
    int n = 0;
    while (bw.active() && n < kSr) { bw.process(); ++n; }
    check(held > 0.01f && !bw.active() && n < static_cast<int>(0.1 * kSr),
          "Fiddle: lifting the bow fades the string out and frees the voice (no endless drone)",
          "silent after " + std::to_string(1000.0 * n / kSr) + " ms");

    // The default country-trap pattern ends cleanly, nowhere near the
    // ring-out limit, once its strings and 808 are short.
    hem::ui::ParamBus bus;
    bus.set(ParamId::Phys_StringRing, 0.0f);
    bus.set(ParamId::Phys_SubLength, 0.0f);
    hem::ui::EngineGlue glue(kSr);
    glue.sync(bus);
    const auto w = hem::project::renderSong(glue, bus);
    const double tail = static_cast<double>(w.numFrames()) / kSr - 4.0;
    check(tail < 1.0, "Default beat: bounce ring-out under 1 s (fiddle chops no longer drone)",
          std::to_string(tail) + " s of tail");
}

void gate_ExportStems_AlignAndSum() {
    hem::ui::ParamBus bus;
    hem::ui::EngineGlue glue(kSr);
    addToneClip(glue, 9.3);
    addToneClip(glue, 3.0, 2LL * kSr);
    bus.set(hem::ui::mixerParam(1, hem::ui::MixerField::Pan), -0.6f);
    bus.set(hem::ui::mixerParam(1, hem::ui::MixerField::Fader), 0.6f);
    bus.set(hem::ui::mixerParam(0, hem::ui::MixerField::Solo), 1.0f);   // stems must ignore solo
    glue.sync(bus);

    const std::string dir = "build/_bounce_stems";
    std::error_code ec;
    fs::remove_all(dir, ec);
    const int n = hem::project::exportSongStems(glue, bus, dir);

    // The master is rendered without the solo, as the stems are.
    bus.set(hem::ui::mixerParam(0, hem::ui::MixerField::Solo), 0.0f);
    glue.sync(bus);
    const auto master = hem::project::renderSong(glue, bus);

    std::vector<hem::project::WavBuffer> stems;
    std::vector<fs::path> files;
    for (const auto& de : fs::directory_iterator(dir, ec)) files.push_back(de.path());
    std::sort(files.begin(), files.end());
    for (const auto& f : files) stems.push_back(hem::project::readWav(f.string()));

    bool sameLen = !stems.empty();
    for (const auto& s : stems) sameLen = sameLen && s.numFrames() == master.numFrames();
    check(n == 3 && stems.size() == 3 && sameLen &&
          files[2].filename().string() == "03_Beat_Forge.wav",
          "EXPORT STEMS: 2 track stems + Beat Forge stem, every one exactly as long as the master",
          std::to_string(n) + " stems, master " + sec(master.numFrames()));

    float worst = 0.0f;
    if (sameLen && stems.size() == 3)
        for (int ch = 0; ch < 2; ++ch)
            for (std::size_t i = 0; i < static_cast<std::size_t>(master.numFrames()); ++i) {
                const float sum = stems[0].channels[static_cast<std::size_t>(ch)][i] +
                                  stems[1].channels[static_cast<std::size_t>(ch)][i] +
                                  stems[2].channels[static_cast<std::size_t>(ch)][i];
                worst = std::max(worst, std::fabs(sum - master.channels[static_cast<std::size_t>(ch)][i]));
            }
    check(sameLen && worst < 1.0e-5f,
          "EXPORT STEMS: the stems added together equal the master bounce, sample for sample",
          "largest difference=" + std::to_string(worst));
    check(peakIn(stems[0], 0.0, 9.29) > 0.05f && peakIn(stems[0], 9.31, 10.0) == 0.0f &&
          peakIn(stems[1], 0.0, 1.99) == 0.0f && peakIn(stems[1], 2.01, 4.99) > 0.01f,
          "EXPORT STEMS: each stem holds its own track at its own place on the timeline");
    fs::remove_all(dir, ec);
}

} // namespace

void runBounceGates() {
    gate_SongLength();
    gate_BounceButton_WholeSong();
    gate_Bounce_ThreeMinuteSong();
    gate_Bounce_RingOut();
    gate_Fiddle_ChopReleases();
    gate_ExportStems_AlignAndSum();
}

} // namespace hem::test
