// Session gates: record-arm decides where a take lands, the mixer and stem
// bank buttons decide what the on-screen strips drive.
#include "TestKit.hpp"
#include "FakeAceServer.hpp"
#include "audio/AudioIo.hpp"
#include "project/ProjectCommands.hpp"
#include "project/WavIo.hpp"
#include "dsp/Resampler.hpp"
#include <chrono>
#include <filesystem>
#include "ui/ControlInput.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "ui/FaceFeed.hpp"
#include "project/AudioFileRead.hpp"
#include "project/HemProject.hpp"

#include <cmath>
#include <string>
#include <vector>

namespace hem::test {
namespace {

using namespace hem::ui;
constexpr double kSr = 48000.0;
constexpr std::size_t kBlock = 512;

const ControlDecl* named(std::string_view n) {
    std::size_t c = 0; const auto* m = controlManifest(c);
    for (std::size_t i = 0; i < c; ++i) if (m[i].name == n) return &m[i];
    return nullptr;
}
void clickOn(ParamBus& bus, const ControlDecl* d) {
    ControlInput in(bus);
    in.press(d->tab, d->rect.x + d->rect.w / 2, d->rect.y + d->rect.h / 2);
    in.release();
}

// Record 1 s of a 440 Hz tone with channel `armed` (or none) armed.
int recordInto(int armed) {
    ParamBus bus;
    EngineGlue glue(kSr);
    hem::audio::AudioIo io(kSr, kBlock, glue, bus);
    hem::midi::BeatPattern e; e.clear(); glue.setBeatPattern(e);
    glue.timeline().addTrack("one");
    if (armed >= 0) bus.set(mixerParam(armed, MixerField::RecArm), 1.0f);
    bus.fire(ParamId::TransportRecord);
    glue.sync(bus);
    std::vector<float> in(kBlock * 2), out(kBlock * 2);
    double ph = 0.0;
    for (int b = 0; b < 94; ++b) {
        for (std::size_t i = 0; i < kBlock; ++i) {
            const float v = static_cast<float>(0.3 * std::sin(ph)); ph += 2 * 3.14159265358979 * 440.0 / kSr;
            in[2 * i] = v; in[2 * i + 1] = v;
        }
        glue.sync(bus);
        io.processBlock(in.data(), out.data());
        hem::project::commitLiveTake(glue, bus, io.capture());
    }
    bus.fire(ParamId::TransportStop);
    glue.sync(bus);
    hem::project::commitLiveTake(glue, bus, io.capture());
    for (int t = 0; t < glue.timeline().numTracks(); ++t)
        if (!glue.timeline().track(t).clips().empty()) return t;
    return -1;
}

void gate_RecordArmPicksTheTrack() {
    const int onThree = recordInto(2);
    const int none    = recordInto(-1);
    check(onThree == 2 && none == -1,
          "REC ARM: a take lands on the armed channel's track (channel 3 -> track 3); nothing armed = no take",
          "armed ch3 -> track " + std::to_string(onThree + 1) + ", unarmed -> " +
          (none < 0 ? std::string("no take") : "track " + std::to_string(none + 1)));
}

void gate_BankButtonsRouteTheStrips() {
    ParamBus bus;
    const ControlDecl* fader = named("Mixer.Ch1.Fader");
    const ControlDecl* bank2 = named("Mixer.Bank.CH9-16");
    const ControlDecl* bank1 = named("Mixer.Bank.CH1-8");
    if (!fader || !bank2 || !bank1) {
        check(false, "Mixer bank: controls found in the manifest");
        return;
    }
    const ParamId first = resolveParam(*fader, bus);
    clickOn(bus, bank2);
    const ParamId second = resolveParam(*fader, bus);
    clickOn(bus, bank1);
    const ParamId back = resolveParam(*fader, bus);
    check(first == mixerParam(0, MixerField::Fader) && second == mixerParam(8, MixerField::Fader) && back == first,
          "Mixer BANK buttons: the first on-screen fader drives channel 1, then channel 9, then channel 1 again");
}

void gate_AceStudioStems() {
    using hem::ai::AceJobs;
    namespace fa = hem::test::fakeace;
    fa::install();
    const std::string dir = "build/_ace_gate";
    ParamBus bus;
    EngineGlue glue(kSr);
    auto frame = [&]() { glue.sync(bus); return hem::project::dispatchFileCommands(glue, bus, dir); };

    // The request knobs change what LAUNCH would send.
    const std::string before = hem::project::aceRequestSummary(glue, bus);
    bus.set(ParamId::Ace_InferenceSteps, 60.0f);
    bus.set(ParamId::Ace_GuidanceScale, 9.0f);
    bus.set(ParamId::Ace_Duration, 120.0f);
    const std::string after = hem::project::aceRequestSummary(glue, bus);
    check(before != after && after.find("steps=60") != std::string::npos &&
          after.find("duration=120s") != std::string::npos,
          "ACE knobs: steps, guidance and duration change the request LAUNCH sends", after);

    // No song yet: a stem IMPORT says so.
    bus.fire(ParamId::Ace_Stem1_Import);
    const std::string early = frame();
    check(early.find("LAUNCH first") != std::string::npos, "ACE stem IMPORT before a song: says to LAUNCH first", early);

    // LAUNCH -> the song lands on row 13; IMPORT 13 puts it on a track.
    bus.fire(ParamId::Ace_LaunchArrangementTask);
    frame();
    glue.aceJobs().settle();
    frame();
    bus.fire(ParamId::Ace_Stem13_Import);
    const std::string mix = frame();
    const int mixTrack = glue.aceJobs().stem(AceJobs::kMixRow).importedTrack;
    check(mixTrack >= 0 && !glue.timeline().track(mixTrack).clips().empty(),
          "ACE: the generated song imports onto a track at Bar 1", mix);

    // Stem 1 IMPORT -> an extract task for VOCALS from the song, then imported.
    bus.fire(ParamId::Ace_Stem1_Import);
    const std::string asked = frame();
    glue.aceJobs().settle();
    const std::string landed = frame();
    const std::string body = fa::lastBody();
    const int vocTrack = glue.aceJobs().stem(0).importedTrack;
    check(fa::fieldOf(body, "task_type") == "extract" &&
          fa::fieldOf(body, "instruction") == "Extract the VOCALS track from the audio:" &&
          body.find("name=\"src_audio\"") != std::string::npos && vocTrack >= 0,
          "ACE stem IMPORT: pulls the stem out of the song (extract VOCALS) and imports it", asked + " | " + landed);

    // The row's fader drives that track's channel fader.
    bus.set(ParamId::Ace_Stem1_Fader, 0.3f);
    frame();
    check(std::fabs(bus.get(mixerParam(vocTrack, MixerField::Fader)) - 0.3f) < 1e-6f,
          "ACE stem fader: moves the imported stem's channel fader");

    // IMPORT ALL: every remaining stem is pulled and lands on its own track.
    const int tracksBefore = glue.timeline().numTracks();
    bus.fire(ParamId::Ace_ImportAllStems);
    frame();
    for (int i = 0; i < 20 && glue.aceJobs().busy(); ++i) { glue.aceJobs().settle(); frame(); }
    frame();
    check(glue.timeline().numTracks() - tracksBefore == 11,
          "ACE IMPORT ALL: the other 11 stems each land on their own track (nothing imported twice)",
          std::to_string(glue.timeline().numTracks() - tracksBefore) + " new tracks");

    // All 13 stem rows are on the plate at once: row N drives stem N.
    bool rowsOk = true;
    std::string bad;
    for (int i = 0; i < 13; ++i) {
        const ControlDecl* f = named("Ace.Stem" + std::to_string(i + 1) + ".Fader");
        const ControlDecl* m = named("Ace.Stem" + std::to_string(i + 1) + ".Import");
        const ParamId wantF = static_cast<ParamId>(static_cast<int>(ParamId::Ace_Stem1_Fader) + i * 2);
        const ParamId wantI = static_cast<ParamId>(static_cast<int>(ParamId::Ace_Stem1_Import) + i * 2);
        if (!f || !m || resolveParam(*f, bus) != wantF || resolveParam(*m, bus) != wantI) {
            rowsOk = false;
            bad += " row " + std::to_string(i + 1);
        }
    }
    check(rowsOk, "ACE STEM MATRIX: all 13 rows are on screen, each row drives its own stem", bad);
    fa::remove();
}

// Residual of `v` against the best-fit sine at `hz` (dB below the signal).
double sineResidualDb(const std::vector<float>& v, double sr, double hz, std::size_t a, std::size_t b) {
    double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0;
    for (std::size_t i = a; i < b; ++i) {
        const double t = 2 * 3.14159265358979 * hz * static_cast<double>(i) / sr;
        const double s0 = std::sin(t), c0 = std::cos(t), y = static_cast<double>(v[i]);
        ss += s0 * s0; sc += s0 * c0; cc += c0 * c0; ys += y * s0; yc += y * c0;
    }
    const double det = ss * cc - sc * sc;
    const double A = (ys * cc - yc * sc) / det, B = (yc * ss - ys * sc) / det;
    double e = 0, p = 0;
    for (std::size_t i = a; i < b; ++i) {
        const double t = 2 * 3.14159265358979 * hz * static_cast<double>(i) / sr;
        const double fit = A * std::sin(t) + B * std::cos(t);
        const double d = static_cast<double>(v[i]) - fit;
        e += d * d; p += fit * fit;
    }
    return 10.0 * std::log10(std::max(e, 1e-30) / std::max(p, 1e-30));
}

void gate_ImportResamples() {
    namespace fs = std::filesystem;
    const std::string dir = "build/_resample_gate";
    std::error_code ec; fs::create_directories(dir, ec);
    auto writeTone = [&](const std::string& name, int sr, double hz, double seconds, double hz2 = 0.0) {
        hem::project::WavBuffer w; w.sampleRate = sr; w.numChannels = 1;
        const auto n = static_cast<std::size_t>(seconds * sr);
        w.channels.assign(1, std::vector<float>(n));
        for (std::size_t i = 0; i < n; ++i) {
            double v = 0.4 * std::sin(2 * 3.14159265358979 * hz * static_cast<double>(i) / sr);
            if (hz2 > 0) v += 0.4 * std::sin(2 * 3.14159265358979 * hz2 * static_cast<double>(i) / sr);
            w.channels[0][i] = static_cast<float>(v);
        }
        hem::project::writeWav(dir + "/" + name, w, hem::project::WavFormat::Float32);
        return dir + "/" + name;
    };
    // 44.1 kHz file in a 48 kHz project: same length in seconds, same pitch, clean.
    hem::Timeline tl(48000);
    const int t = tl.addTrack("cd");
    tl.importWav(t, writeTone("cd.wav", 44100, 1000.0, 2.0), 0);
    const auto& src = *tl.track(t).clips().front().source;
    const double secs = static_cast<double>(src.frames()) / 48000.0;
    const double res = sineResidualDb(src.channels[0], 48000.0, 1000.0, 4800, 91200);
    check(std::fabs(secs - 2.0) < 0.001 && res < -90.0,
          "IMPORT 44.1 kHz WAV: converted to 48 kHz -- same length, same 1 kHz pitch, residual far below hearing",
          std::to_string(secs) + " s, residual " + std::to_string(res) + " dB");

    // 96 kHz file: a 30 kHz tone (above the 24 kHz project limit) is removed, not folded down.
    hem::Timeline tl2(48000);
    const int t2 = tl2.addTrack("hires");
    tl2.importWav(t2, writeTone("hires.wav", 96000, 5000.0, 1.0, 30000.0), 0);
    const auto& s2 = *tl2.track(t2).clips().front().source;
    const double res2 = sineResidualDb(s2.channels[0], 48000.0, 5000.0, 4800, 43200);
    check(res2 < -80.0,
          "IMPORT 96 kHz WAV: a 30 kHz tone is filtered out (no aliasing), the 5 kHz tone stays clean",
          "everything but 5 kHz: " + std::to_string(res2) + " dB");

    // Speed: a 3-minute stereo 44.1 kHz song.
    std::vector<std::vector<float>> song(2, std::vector<float>(44100 * 180, 0.1f));
    const auto t0 = std::chrono::steady_clock::now();
    const auto conv = hem::dsp::resampleChannels(std::move(song), 44100, 48000);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(conv.size() == 2 && conv[0].size() == 48000u * 180u,
          "IMPORT conversion speed: a 3-minute stereo 44.1 kHz song", std::to_string(ms) + " ms in this workspace");
}

// IMPORT takes MP3 and FLAC (Suno downloads), not just WAV: the real IMPORT
// button path, headless (it takes every song file in the project folder).
void gate_ImportCompressed() {
    namespace fs = std::filesystem;
#ifndef HEM_TEST_FIXTURE_DIR
#define HEM_TEST_FIXTURE_DIR "tests/fixtures"
#endif
    const fs::path fx(HEM_TEST_FIXTURE_DIR);
    const std::string dir = "build/_import_mp3_gate";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    fs::copy_file(fx / "tone440_1s.mp3",  fs::path(dir) / "tone440_1s.mp3", fs::copy_options::overwrite_existing, ec);
    fs::copy_file(fx / "tone440_1s.flac", fs::path(dir) / "tone440_1s.flac", fs::copy_options::overwrite_existing, ec);

    hem::ui::EngineGlue glue(48000.0);
    hem::ui::ParamBus bus;
    bus.fire(hem::ui::ParamId::FileImportStems);
    const std::string msg = hem::project::dispatchFileCommands(glue, bus, dir);
    auto& tl = glue.timeline();
    bool ok = tl.numTracks() == 2;
    std::string detail = msg;
    for (int t = 0; ok && t < tl.numTracks(); ++t) {
        const auto& clips = tl.track(t).clips();
        if (clips.empty() || !clips.front().source) { ok = false; break; }
        const auto& ch = clips.front().source->channels[0];
        const double secs = static_cast<double>(ch.size()) / 48000.0;
        // Pitch from zero crossings over the middle half second.
        int zc = 0;
        const std::size_t a = 12000, b = 36000;
        for (std::size_t i = a + 1; i < b && i < ch.size(); ++i)
            if ((ch[i - 1] < 0.0f) != (ch[i] < 0.0f)) ++zc;
        const double hz = zc / 2.0 / (static_cast<double>(b - a) / 48000.0);
        detail += " | " + tl.track(t).name() + ": " + std::to_string(secs) + " s, " + std::to_string(hz) + " Hz";
        if (std::fabs(secs - 1.0) > 0.08 || std::fabs(hz - 440.0) > 4.0) ok = false;
    }
    check(ok, "IMPORT MP3 + FLAC: both land on their own track, 1 s long, 440 Hz, at 48 kHz", detail);
}

// The typed lyric script reaches ACE-Step as bracketed sections, without
// parenthetical echoes, and survives SAVE / OPEN.
void gate_LyricScript() {
    const auto ls = hem::project::parseLyricScript(
        "[Intro - Solo Banjo Riff]\n\n[Verse 1]\nrolled in on a diesel (yeah)\nbanjo on the dash\n\n[Hook / Chorus]\nride it out\n");
    const std::string field = ls.toLyricsField();
    const bool shape = ls.sections.size() == 3 && ls.sections[1].first == "Verse 1" &&
                       ls.sections[1].second == "rolled in on a diesel\nbanjo on the dash" &&
                       field.find("(yeah)") == std::string::npos && field.find("[Hook / Chorus]") != std::string::npos;
    hem::project::HemProject p;
    p.aceLyrics = "[Verse 1]\nline one";
    p.hasAceLyrics = true;
    bool ok = false;
    const auto back = hem::project::HemProject::fromBytes(p.toBytes(), &ok);
    check(shape && ok && back.hasAceLyrics && back.aceLyrics == p.aceLyrics,
          "LYRIC SCRIPT EDITOR: typed sections go to ACE-Step as [Section] blocks, (echoes) dropped, saved in .hemproj",
          field);
}

// A LAYER loaded from a sound file (MP3 here) lands in the forger, keeps its
// name for the button, and puts the keys on the forged instrument.
void gate_ForgeLayerFromFile() {
    const auto wav = hem::project::readAudioFile(std::string(HEM_TEST_FIXTURE_DIR) + "/tone440_1s.mp3");
    hem::ui::EngineGlue glue(48000.0);
    hem::ui::ParamBus bus;
    std::vector<float> mono(static_cast<std::size_t>(wav.numFrames()), 0.0f);
    for (const auto& ch : wav.channels)
        for (std::size_t i = 0; i < mono.size(); ++i) mono[i] += ch[i] / static_cast<float>(wav.numChannels);
    glue.loadForgeLayer(1, std::move(mono), wav.sampleRate, "tone440_1s.mp3");
    glue.sync(bus);
    glue.settleForge(bus);
    const bool loaded = glue.forgeBench().hasLayer(1) && glue.forgeLayerNames()[1] == "tone440_1s.mp3";
    const float root = glue.forgeBench().rootHz(1);
    check(loaded && std::lround(bus.get(hem::ui::ParamId::Phys_Mode)) == 3 && std::fabs(root - 440.0f) < 5.0f,
          "FORGE LAYER from a file: MP3 loads into layer 2, button shows its name, keys play it, root found",
          "root " + std::to_string(root) + " Hz, mode " + std::to_string(bus.get(hem::ui::ParamId::Phys_Mode)));
}

// The Arrange timeline pages with the song: at bar 20 the view shows bars
// 14-26 and the ruler starts at 14; the zoom buttons change how many bars.
void gate_TimelinePages() {
    hem::ui::EngineGlue glue(48000.0);
    hem::ui::ParamBus bus;
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate = 48000; src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(48000 * 120, 0.1f));   // 2 minutes = 60 bars at 120 BPM
    hem::ClipPlacement pl; pl.lengthSamples = src->frames();
    const int t = glue.timeline().addTrack("song");
    glue.timeline().addClipToTrack(t, src, pl);
    glue.transport().setPositionSamples(static_cast<std::int64_t>(48000.0 * 2.0 * 19.5));   // bar 20
    glue.transport().setState(hem::Transport::State::Playing);
    hem::ui::FaceFeed feed;
    feed.update(glue, bus, hem::ui::Tab::ArrangeRiffLab, 1.0 / 60.0);
    const auto& s = feed.state();
    const bool paged = s.viewStartBar == 13 && s.playhead > 0.4 && s.playhead < 0.6 &&
                       !s.tracks.empty() && !s.tracks[0].clips.empty();
    const int before = s.viewBars;
    feed.zoom(-1);
    const int out = feed.state().viewBars;
    check(paged && out > before,
          "ARRANGE timeline: follows the playhead past bar 13 (view starts at bar 14), zoom shows more bars",
          "start bar " + std::to_string(s.viewStartBar + 1) + ", playhead " + std::to_string(s.playhead) +
          ", zoom " + std::to_string(before) + " -> " + std::to_string(out) + " bars");
    glue.transport().setState(hem::Transport::State::Stopped);
}

// The ACE light: answering server = up; nothing listening = down.
void gate_AceServerCheck() {
    hem::test::fakeace::install();
    hem::ai::AceStepLocalBridge up;
    const bool a = up.isServerUp();
    hem::test::fakeace::remove();
    hem::ai::AceStepLocalBridge down;
    down.setServer("127.0.0.1", 1);   // nothing listens on port 1
    const bool b = down.isServerUp();
    check(a && !b, "ACE light: green only when the ACE-Step server answers, red when nothing is running",
          std::string("stand-in server: ") + (a ? "up" : "down") + ", empty port: " + (b ? "up" : "down"));
}

} // namespace

void runSessionGates() {
    gate_LyricScript();
    gate_ForgeLayerFromFile();
    gate_TimelinePages();
    gate_AceServerCheck();
    gate_ImportCompressed();
    gate_RecordArmPicksTheTrack();
    gate_BankButtonsRouteTheStrips();
    gate_AceStudioStems();
    gate_ImportResamples();
}

} // namespace hem::test
