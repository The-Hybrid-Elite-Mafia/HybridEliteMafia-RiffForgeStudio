// What-you-hear-is-what-you-export gates. Every check presses the real
// BOUNCE MASTER, EXPORT STEMS, SAVE, NEW and OPEN buttons and reads the files
// they write:
//   * track plugins and the forged instrument are in the bounced WAV, and the
//     WAV matches live playback sample for sample;
//   * piano roll notes land in their own stem and in no other;
//   * a forged instrument comes back when a saved project is reopened.
// The plugins are the real .vst3 fixtures built from tests/fixtures/vst3.

#include "TestKit.hpp"

#include "audio/AudioIo.hpp"
#include "fixtures/vst3/HemTestIds.hpp"
#include "midi/PatternForge.hpp"
#include "project/BounceEngine.hpp"
#include "project/HemProject.hpp"
#include "project/PluginSlots.hpp"
#include "project/ProjectCommands.hpp"
#include "project/WavIo.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "vst/Vst3Plugin.hpp"
#include "vst/Vst3Scanner.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace hem::test {

namespace {

namespace fs = std::filesystem;
namespace fx = hem::test::fixture;
using hem::midi::Note;
using hem::project::WavBuffer;
using hem::ui::MixerField;
using hem::ui::mixerParam;
using hem::ui::ParamId;
using hem::vst::Vst3Plugin;

constexpr int         kSr    = 48000;
constexpr std::size_t kBlock = 512;
constexpr double      kPi    = 3.14159265358979;
const char* const     kRoot  = "build/_export_gates";

std::string num(double v) { char b[48]; std::snprintf(b, sizeof b, "%.7g", v); return b; }

std::string freshDir(const std::string& name) {
    const std::string dir = std::string(kRoot) + "/" + name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

// One studio session with an empty beat: the engine, its controls, and the
// same button presses the app makes.
struct Session {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue{static_cast<double>(kSr)};
    std::string         status;

    Session() {
        hem::midi::BeatPattern empty;
        empty.clear();
        glue.setBeatPattern(empty);
        glue.sync(bus);
    }

    void frame() { glue.sync(bus); }

    std::string press(ParamId button, const std::string& dir) {
        bus.fire(button);
        status = hem::project::dispatchFileCommands(glue, bus, dir);
        return status;
    }

    // Press PLAY from the top and return `frames` of what comes out of the
    // speakers, lined up with song sample 0.
    WavBuffer listen(std::int64_t frames) {
        hem::audio::AudioIo io(static_cast<double>(kSr), kBlock, glue, bus);
        bus.fire(ParamId::TransportStop);
        frame();
        bus.fire(ParamId::TransportPlay);
        frame();
        WavBuffer w;
        w.sampleRate  = kSr;
        w.numChannels = 2;
        w.channels.assign(2, {});
        const auto lead  = static_cast<std::size_t>(io.latencyFrames());
        const auto total = lead + static_cast<std::size_t>(frames);
        std::vector<float> buf(kBlock * 2);
        for (std::size_t done = 0; done < total; done += kBlock) {
            frame();
            io.processBlock(nullptr, buf.data());
            for (std::size_t i = 0; i < kBlock; ++i) {
                w.channels[0].push_back(buf[2 * i]);
                w.channels[1].push_back(buf[2 * i + 1]);
            }
        }
        for (auto& ch : w.channels) {
            ch.erase(ch.begin(), ch.begin() + static_cast<std::ptrdiff_t>(lead));
            ch.resize(static_cast<std::size_t>(frames));
        }
        bus.fire(ParamId::TransportStop);
        frame();
        for (int k = 0; k < 8; ++k) io.processBlock(nullptr, buf.data());   // let it go quiet
        return w;
    }

    WavBuffer bounce(const std::string& name) {
        const std::string dir = freshDir(name);
        press(ParamId::FileBounceMaster, dir);
        std::error_code ec;
        for (const auto& de : fs::directory_iterator(dir, ec))
            if (de.path().extension() == ".wav") return hem::project::readWav(de.path().string());
        return {};
    }
};

struct Stem {
    std::string name;   // file name without its folder
    WavBuffer   audio;
};

std::vector<Stem> exportStems(Session& s, const std::string& name) {
    const std::string dir = freshDir(name);
    s.press(ParamId::FileExportStems, dir);
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& de : fs::recursive_directory_iterator(dir, ec))
        if (de.path().extension() == ".wav") files.push_back(de.path());
    std::sort(files.begin(), files.end());
    std::vector<Stem> out;
    for (const auto& f : files) out.push_back({f.filename().string(), hem::project::readWav(f.string())});
    return out;
}

const Stem* findStem(const std::vector<Stem>& stems, const std::string& part) {
    for (const auto& st : stems)
        if (st.name.find(part) != std::string::npos) return &st;
    return nullptr;
}

std::string stemNames(const std::vector<Stem>& stems) {
    std::string s;
    for (const auto& st : stems) s += (s.empty() ? "" : ", ") + st.name;
    return s;
}

std::shared_ptr<hem::SourceBuffer> toneSource(double hz, double seconds, double level) {
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate  = kSr;
    src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(seconds * kSr)));
    auto& x = src->channels[0];
    for (std::size_t i = 0; i < x.size(); ++i)
        x[i] = static_cast<float>(level * std::sin(2.0 * kPi * hz * static_cast<double>(i) / kSr));
    return src;
}

void addTone(Session& s, const std::string& track, double hz, double seconds, double level = 0.2) {
    auto src = toneSource(hz, seconds, level);
    hem::ClipPlacement pl;
    pl.lengthSamples = src->frames();
    auto& tl = s.glue.timeline();
    tl.addClipToTrack(tl.addTrack(track), src, pl);
}

// A plucked note with a few harmonics: what gets fed to the 1-Note Forger.
std::vector<float> pluck(double hz, double seconds) {
    std::vector<float> x(static_cast<std::size_t>(seconds * kSr));
    for (std::size_t i = 0; i < x.size(); ++i) {
        const double t = static_cast<double>(i) / kSr;
        x[i] = static_cast<float>(0.5 * std::exp(-1.5 * t) * std::min(1.0, t / 0.003) *
                                  (std::sin(2 * kPi * hz * t) + 0.5 * std::sin(4 * kPi * hz * t) +
                                   0.25 * std::sin(6 * kPi * hz * t)) / 1.75);
    }
    return x;
}

Note mk(int step16, int len16, int pitch) {
    Note n;
    n.startTick   = step16 * 120;
    n.lengthTicks = len16 * 120 - 10;
    n.pitch       = static_cast<std::uint8_t>(pitch);
    n.velocity    = 100;
    return n;
}

std::vector<Note> riff() { return {mk(0, 3, 57), mk(4, 3, 60), mk(8, 3, 62), mk(20, 3, 64)}; }

double peak(const WavBuffer& w, double from = 0.0, double to = 1.0e9) {
    float p = 0.0f;
    for (const auto& ch : w.channels) {
        const auto a = static_cast<std::size_t>(from * kSr);
        const auto b = std::min(ch.size(), static_cast<std::size_t>(std::min(to, 1.0e6) * kSr));
        for (std::size_t i = a; i < b; ++i) p = std::max(p, std::fabs(ch[i]));
    }
    return static_cast<double>(p);
}

// Largest sample difference between `a` and `scale * b` over the longer of
// the two (missing samples count as silence).
double worst(const WavBuffer& a, const WavBuffer& b, double scale = 1.0) {
    if (a.channels.size() != 2 || b.channels.size() != 2) return 1.0e9;
    double d = 0.0;
    for (std::size_t c = 0; c < 2; ++c) {
        const auto& x = a.channels[c];
        const auto& y = b.channels[c];
        for (std::size_t i = 0; i < std::max(x.size(), y.size()); ++i) {
            const double va = i < x.size() ? static_cast<double>(x[i]) : 0.0;
            const double vb = i < y.size() ? static_cast<double>(y[i]) : 0.0;
            d = std::max(d, std::fabs(va - scale * vb));
        }
    }
    return d;
}

WavBuffer sumOf(const std::vector<Stem>& stems) {
    WavBuffer t;
    t.numChannels = 2;
    t.channels.assign(2, {});
    for (const auto& st : stems)
        for (std::size_t c = 0; c < 2 && c < st.audio.channels.size(); ++c) {
            const auto& x = st.audio.channels[c];
            if (t.channels[c].size() < x.size()) t.channels[c].resize(x.size(), 0.0f);
            for (std::size_t i = 0; i < x.size(); ++i) t.channels[c][i] += x[i];
        }
    return t;
}

const hem::vst::PluginDescription* fixturePlugin(const char* name) {
    static const hem::vst::ScanReport report = [] {
        hem::vst::ScanOptions o;
        o.includeDefaultFolders = false;
        o.extraPaths.push_back(fs::path(HEM_VST3_FIXTURE_DIR) / "HemTestGain.vst3");
        return hem::vst::scanVst3(o);
    }();
    return report.findByName(name);
}

// Put a fixture plugin in a track's slot, the way the plugin list does.
Vst3Plugin* loadOnTrack(Session& s, int track, int slot, const char* name) {
    const auto* d = fixturePlugin(name);
    if (!d) return nullptr;
    hem::project::loadPluginIntoSlot(s.glue, track, slot, d->modulePath, d->classUid);
    return s.glue.channelInserts(track).plugin(slot);
}

void setEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1); else unsetenv(name);
#endif
}

// ===========================================================================
// 1. Bounce: plugins and the forged instrument
// ===========================================================================

void gate_Bounce_TrackPlugin() {
    Session s;
    addTone(s, "Lead", 220.0, 3.0);
    const WavBuffer dry = s.bounce("plugin_dry");

    // Gain knob at 0.35 = x0.7: not the plugin's default, so this also proves
    // the knob setting travels into the bounce.
    Vst3Plugin* p = loadOnTrack(s, 0, 1, fx::kGainName);
    if (!p) { check(false, "BOUNCE plugin: the test plugin loads on track 1"); return; }
    p->setParameter(fx::kGainParam, 0.35);
    const WavBuffer live = s.listen(4LL * kSr);
    const WavBuffer wet  = s.bounce("plugin_wet");
    check(peak(dry) > 0.1 && worst(wet, dry, 0.7) < 1.0e-6,
          "BOUNCE plugin: a x0.7 plugin on track 1 is in the bounced WAV (every sample is 0.7 x the dry bounce)",
          "peak dry " + num(peak(dry)) + ", with plugin " + num(peak(wet)) +
          ", largest difference from 0.7 x dry " + num(worst(wet, dry, 0.7)));
    check(peak(live) > 0.05 && worst(wet, live) < 1.0e-6,
          "BOUNCE plugin: the bounced WAV matches live playback sample for sample",
          "peak live " + num(peak(live)) + ", bounced " + num(peak(wet)) +
          ", largest difference " + num(worst(wet, live)));

    // Turn the plugin's knob while playback is stopped, bounce at once.
    p->setParameter(fx::kGainParam, 0.10);   // x0.2
    const WavBuffer turned = s.bounce("plugin_turned");
    check(worst(turned, dry, 0.2) < 1.0e-6,
          "BOUNCE plugin: a plugin knob turned while playback is stopped is in the bounce",
          "expected peak " + num(0.2 * peak(dry)) + ", got " + num(peak(turned)));

    // Bypass and wet/dry travel too.
    s.glue.channelInserts(0).setBypassed(1, true);
    const WavBuffer bypassed = s.bounce("plugin_bypassed");
    s.glue.channelInserts(0).setBypassed(1, false);
    s.glue.channelInserts(0).setWetMix(1, 0.5f);
    const WavBuffer half = s.bounce("plugin_half");
    check(worst(bypassed, dry) < 1.0e-6 && worst(half, dry, 0.6) < 1.0e-6,
          "BOUNCE plugin: bypass bounces the dry track, 50% wet/dry bounces half and half",
          "bypassed off by " + num(worst(bypassed, dry)) + ", 50% off by " + num(worst(half, dry, 0.6)));
}

void gate_Bounce_FullMixMatchesPlayback() {
    // Two tracks, panned and sent to the reverb, two plugins, and the beat.
    Session s;
    addTone(s, "Banjo", 220.0, 3.0, 0.15);
    addTone(s, "Fiddle", 330.0, 3.5, 0.15);
    s.glue.setBeatPattern(hem::midi::generateCountryTrapPattern());
    s.bus.set(mixerParam(0, MixerField::Pan), -0.4f);
    s.bus.set(mixerParam(1, MixerField::Pan), 0.5f);
    s.bus.set(mixerParam(1, MixerField::AuxA), 0.4f);
    s.frame();
    Vst3Plugin* a = loadOnTrack(s, 0, 0, fx::kGainName);
    Vst3Plugin* b = loadOnTrack(s, 1, 0, fx::kGainLatencyName);
    if (!a || !b) { check(false, "BOUNCE full mix: the test plugins load"); return; }
    a->setParameter(fx::kGainParam, 0.8);
    b->setParameter(fx::kGainParam, 0.3);
    const WavBuffer live = s.listen(4LL * kSr);
    WavBuffer mix = s.bounce("full_mix");
    const std::int64_t len = mix.numFrames();
    for (auto& ch : mix.channels) ch.resize(static_cast<std::size_t>(4LL * kSr), 0.0f);
    check(len >= 4LL * kSr && peak(live) > 0.1 && worst(mix, live) < 1.0e-5,
          "BOUNCE full mix: two tracks with plugins + reverb send + beat match live playback for the whole song",
          "peak live " + num(peak(live)) + ", bounced " + num(peak(mix)) +
          ", largest difference " + num(worst(mix, live)));
}

void gate_Bounce_MasterPlugin() {
    Session s;
    addTone(s, "Lead", 220.0, 3.0);
    const WavBuffer dry = s.bounce("master_dry");
    const auto* d = fixturePlugin(fx::kGainLatencyName);
    std::string err;
    if (!d || !s.glue.masterInserts().load(0, d->modulePath, d->classUid, err)) {
        check(false, "BOUNCE master rack: the test plugin loads", err);
        return;
    }
    s.glue.masterInserts().plugin(0)->setParameter(fx::kGainParam, 0.35);
    s.listen(kSr / 2);
    const WavBuffer wet = s.bounce("master_wet");
    check(wet.numFrames() == dry.numFrames() && worst(wet, dry, 0.7) < 1.0e-6,
          "BOUNCE master rack: a master plugin is in the WAV, and its 64-sample delay does not push the song late",
          "largest difference from 0.7 x dry " + num(worst(wet, dry, 0.7)));
}

void gate_Bounce_WhilePlaying() {
    // The song is playing on the sound card thread while BOUNCE is pressed.
    Session s;
    addTone(s, "Lead", 220.0, 3.0);
    const WavBuffer dry = s.bounce("playing_dry");
    Vst3Plugin* p = loadOnTrack(s, 0, 0, fx::kGainName);
    if (!p) { check(false, "BOUNCE while playing: the test plugin loads"); return; }
    p->setParameter(fx::kGainParam, 0.35);
    s.listen(kSr / 10);
    const int before = Vst3Plugin::liveInstanceCount();

    hem::audio::AudioIo io(static_cast<double>(kSr), kBlock, s.glue, s.bus);
    s.bus.fire(ParamId::TransportPlay);
    s.frame();
    std::atomic<bool> stop{false};
    std::atomic<bool> liveOk{true};
    std::atomic<long> blocks{0};
    std::thread card([&] {
        std::vector<float> buf(kBlock * 2);
        while (!stop.load()) {
            io.processBlock(nullptr, buf.data());
            for (const float v : buf)
                if (!std::isfinite(v) || std::fabs(v) > 0.16f) liveOk.store(false);
            blocks.fetch_add(1);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });
    while (blocks.load() < 3) std::this_thread::yield();
    const WavBuffer wet = s.bounce("playing_wet");
    stop.store(true);
    card.join();
    check(worst(wet, dry, 0.7) < 1.0e-6 && liveOk.load(),
          "BOUNCE while playing: the WAV has the plugin and playback is not disturbed",
          "largest difference from 0.7 x dry " + num(worst(wet, dry, 0.7)) + ", " +
          std::to_string(blocks.load()) + " live blocks");
    check(Vst3Plugin::liveInstanceCount() == before && s.glue.channelInserts(0).plugin(0) == p &&
          std::fabs(p->parameter(fx::kGainParam) - 0.35) < 1.0e-9,
          "BOUNCE while playing: your own plugin stays loaded with its setting; the bounce's copy is gone",
          "plugins alive " + std::to_string(before) + " -> " + std::to_string(Vst3Plugin::liveInstanceCount()));
}

void gate_Bounce_PluginThatWontOpen() {
    // Some plugins refuse a second copy of themselves. The bounce must say so.
    Session s;
    addTone(s, "Lead", 220.0, 1.0);
    if (!loadOnTrack(s, 0, 2, fx::kGainName)) { check(false, "BOUNCE refused plugin: the test plugin loads"); return; }
    setEnv(fx::kRefuseEnv, "1");
    const WavBuffer w = s.bounce("refused");
    const std::string master = s.status;
    exportStems(s, "refused_stems");
    const std::string stems = s.status;
    setEnv(fx::kRefuseEnv, "");
    auto tells = [](const std::string& m) {
        return m.find("WITHOUT") != std::string::npos && m.find(fx::kGainName) != std::string::npos &&
               m.find("track 1") != std::string::npos && m.find("slot 3") != std::string::npos;
    };
    check(w.numFrames() > 0 && tells(master) && tells(stems),
          "BOUNCE / EXPORT: if a plugin will not open for the bounce, the message names it, its track and slot",
          master);
}

void gate_Bounce_ForgedInstrument() {
    Session s;
    s.glue.loadForgeLayer(0, pluck(220.0, 1.5), kSr, "pluck.wav");
    s.glue.setPianoRoll(riff());
    s.frame();
    // BOUNCE pressed straight away, while the instrument is still being built.
    const WavBuffer early = s.bounce("forged_early");
    s.glue.settleForge(s.bus);
    s.frame();
    const WavBuffer live = s.listen(4LL * kSr);
    WavBuffer wav = s.bounce("forged");
    const std::int64_t len = wav.numFrames();
    for (auto& ch : wav.channels) ch.resize(static_cast<std::size_t>(4LL * kSr), 0.0f);
    check(peak(live) > 0.05 && len >= 4LL * kSr && worst(wav, live) < 1.0e-6,
          "BOUNCE forged instrument: piano roll notes on a forged instrument match live playback sample for sample",
          "peak live " + num(peak(live)) + ", bounced " + num(peak(wav)) +
          ", largest difference " + num(worst(wav, live)));
    check(peak(early) > 0.05,
          "BOUNCE forged instrument: pressing BOUNCE right after loading a layer waits for the instrument",
          "peak " + num(peak(early)));

    // The forger's playing knobs shape the bounce too.
    s.bus.set(ParamId::OneNote_Attack, 0.5f);
    s.bus.set(ParamId::OneNote_Sustain, 0.3f);
    s.frame();
    s.glue.settleForge(s.bus);
    const WavBuffer slowLive = s.listen(4LL * kSr);
    WavBuffer slow = s.bounce("forged_knobs");
    for (auto& ch : slow.channels) ch.resize(static_cast<std::size_t>(4LL * kSr), 0.0f);
    check(worst(slowLive, live) > 0.01 && worst(slow, slowLive) < 1.0e-6,
          "BOUNCE forged instrument: the Forger's ATTACK and SUSTAIN knobs are in the bounce",
          "largest difference from live " + num(worst(slow, slowLive)));

    // STOP in the middle of a note, PLAY again: the same sound every time.
    s.listen(kSr / 5);
    const WavBuffer again = s.listen(4LL * kSr);
    check(worst(again, slowLive) < 1.0e-6,
          "FORGED instrument: STOP in the middle of a note, then PLAY, sounds the same as the first time",
          "largest difference " + num(worst(again, slowLive)));

    s.bus.set(ParamId::OneNote_RoundRobin, 4.0f);
    s.frame();
    s.listen(kSr);   // leaves the round robin part way through its takes
    const WavBuffer rrLive = s.listen(4LL * kSr);
    WavBuffer rr = s.bounce("forged_round_robin");
    for (auto& ch : rr.channels) ch.resize(static_cast<std::size_t>(4LL * kSr), 0.0f);
    check(worst(rrLive, again) > 0.001 && worst(rr, rrLive) < 1.0e-6,
          "BOUNCE forged instrument: with ROUND ROBIN on, the bounce plays the same takes as playback",
          "largest difference from live " + num(worst(rr, rrLive)));
}

void gate_Bounce_LastEchoIsKept() {
    // A click 10 ms before the end of a 4 s song, sent to the delay: its
    // first echo comes 375 ms later, after a gap of silence.
    Session s;
    auto src = toneSource(1000.0, 0.005, 0.5);
    hem::ClipPlacement pl;
    pl.timelineStartSamples = static_cast<std::int64_t>(3.99 * kSr);
    pl.lengthSamples        = src->frames();
    auto& tl = s.glue.timeline();
    tl.addClipToTrack(tl.addTrack("Click"), src, pl);
    s.bus.set(mixerParam(0, MixerField::AuxB), 1.0f);
    s.frame();
    const WavBuffer w = s.bounce("echo");
    check(peak(w, 3.98, 4.0) > 0.1 && peak(w, 4.3, 4.5) > 0.01,
          "BOUNCE ring-out: an echo that comes after a gap of silence at the end is in the file",
          "click " + num(peak(w, 3.98, 4.0)) + ", echo " + num(peak(w, 4.3, 4.5)) + ", file " +
          num(static_cast<double>(w.numFrames()) / kSr) + " s");
}

void gate_Bounce_RollLengthAndEnding() {
    // An 8-bar piano roll and nothing else: 16 s at 120 BPM.
    Session s;
    s.glue.setPianoRoll({mk(0, 2, 57), mk(7 * 16, 2, 62)});   // bar 1 and bar 8
    s.frame();
    const WavBuffer w = s.bounce("roll_long");
    check(static_cast<double>(w.numFrames()) / kSr >= 16.0 && peak(w, 14.0, 14.4) > 0.005,
          "BOUNCE piano roll: an 8-bar roll is bounced to its last bar",
          num(static_cast<double>(w.numFrames()) / kSr) + " s, bar 8 peak " + num(peak(w, 14.0, 14.4)));

    // A 4 s song with one roll note at the very start: the ring-out after the
    // end must not hold the note played again.
    Session t;
    t.bus.set(ParamId::Phys_HarmonicDrive, 1.0f);   // a string that rings for seconds
    t.glue.setPianoRoll({mk(0, 4, 57)});
    t.frame();
    const WavBuffer tail = hem::project::renderSong(t.glue, t.bus);
    const double before = peak(tail, 3.9, 4.0), after = peak(tail, 4.0, 9.0);
    check(tail.numFrames() >= 4LL * kSr && after <= before + 1.0e-6,
          "BOUNCE piano roll: no roll note starts again after the song has ended",
          "peak before the end " + num(before) + ", after it " + num(after) + ", file " +
          num(static_cast<double>(tail.numFrames()) / kSr) + " s");
}

// ===========================================================================
// 2. Stems: the piano roll stays in its own file
// ===========================================================================

void gate_Stems_RollOnlyInItsOwnStem() {
    // The same song with and without piano roll notes. Track 1 has a plugin.
    auto build = [](Session& s, bool roll) {
        addTone(s, "Banjo", 220.0, 3.0, 0.1);
        addTone(s, "Fiddle", 330.0, 3.5, 0.1);
        s.glue.setBeatPattern(hem::midi::generateCountryTrapPattern());
        s.bus.set(mixerParam(0, MixerField::Pan), -0.3f);
        if (roll) s.glue.setPianoRoll(riff());
        s.frame();
        if (Vst3Plugin* p = loadOnTrack(s, 0, 0, fx::kGainName)) p->setParameter(fx::kGainParam, 0.35);
        s.listen(kSr / 10);
    };
    Session with, without;
    build(with, true);
    build(without, false);
    const auto a = exportStems(with, "stems_with_roll");
    const auto b = exportStems(without, "stems_no_roll");
    const WavBuffer mix = with.bounce("stems_mix");

    bool sameTracks = true;
    double leak = 0.0;
    for (const char* part : {"Banjo", "Fiddle", "Beat_Forge"}) {
        const Stem* x = findStem(a, part);
        const Stem* y = findStem(b, part);
        if (!x || !y || peak(x->audio) < 0.01) { sameTracks = false; continue; }
        leak = std::max(leak, worst(x->audio, y->audio));
    }
    check(sameTracks && leak == 0.0,
          "STEMS: adding piano roll notes changes nothing in the Banjo, Fiddle and Beat Forge stems (bit for bit)",
          "roll sound found in the other stems: " + num(leak) + "; files: " + stemNames(a));

    const Stem* roll = findStem(a, "Piano_Roll");
    Session alone;
    alone.glue.setPianoRoll(riff());
    alone.frame();
    WavBuffer solo = alone.bounce("stems_roll_alone");
    if (roll)
        for (auto& ch : solo.channels) ch.resize(static_cast<std::size_t>(roll->audio.numFrames()), 0.0f);
    check(roll && peak(roll->audio) > 0.02 && worst(roll->audio, solo) < 1.0e-6 &&
          findStem(b, "Piano_Roll") == nullptr,
          "STEMS: the piano roll gets its own stem, holding only the roll; no roll notes = no extra file",
          roll ? "largest difference from the roll played alone " + num(worst(roll->audio, solo))
               : "no Piano_Roll stem in: " + stemNames(a));

    bool sameLen = !a.empty();
    for (const auto& st : a) sameLen = sameLen && st.audio.numFrames() == mix.numFrames();
    check(sameLen && worst(sumOf(a), mix) < 1.0e-5,
          "STEMS: all stems are as long as the bounce and add up to it, plugin and piano roll included",
          std::to_string(a.size()) + " stems, largest difference " + num(worst(sumOf(a), mix)));

    // The plugin is in its own track's stem and in no other.
    Session clean;
    addTone(clean, "Banjo", 220.0, 3.0, 0.1);
    addTone(clean, "Fiddle", 330.0, 3.5, 0.1);
    clean.bus.set(mixerParam(0, MixerField::Pan), -0.3f);
    clean.frame();
    const auto c = exportStems(clean, "stems_no_plugin");
    const Stem *p1 = findStem(a, "Banjo"), *d1 = findStem(c, "Banjo");
    const Stem *p2 = findStem(a, "Fiddle"), *d2 = findStem(c, "Fiddle");
    const double off1 = (p1 && d1) ? worst(p1->audio, d1->audio, 0.7) : 1.0e9;
    const double off2 = (p2 && d2) ? worst(p2->audio, d2->audio) : 1.0e9;
    check(off1 < 1.0e-6 && off2 < 1.0e-6,
          "STEMS: the plugin on track 1 is in track 1's stem and leaves track 2's stem alone",
          "track 1 off 0.7 x dry by " + num(off1) + ", track 2 changed by " + num(off2));
}

void gate_Stems_RollOnlySong() {
    // No tracks and no beat: only a forged instrument played by the roll.
    Session s;
    s.glue.loadForgeLayer(0, pluck(220.0, 1.0), kSr, "pluck.wav");
    s.glue.setPianoRoll(riff());
    s.frame();
    s.glue.settleForge(s.bus);
    s.frame();
    const auto stems = exportStems(s, "stems_roll_only");
    const WavBuffer mix = s.bounce("stems_roll_only_mix");
    check(stems.size() == 1 && peak(mix) > 0.02 && worst(stems[0].audio, mix) < 1.0e-6,
          "STEMS: a song that is only a forged instrument on the piano roll exports one stem equal to the bounce",
          std::to_string(stems.size()) + " file(s): " + stemNames(stems) + "; bounce peak " + num(peak(mix)));
}

void gate_Stems_FixedLengthHelpers() {
    // The fixed-length versions of the same exports have the same rule.
    Session s;
    addTone(s, "Quiet", 220.0, 1.0, 0.0);   // a silent clip
    s.glue.setPianoRoll(riff());
    s.frame();
    const std::string dir = freshDir("fixed");
    hem::project::bounceTimelineStemsToDir(s.glue, s.bus, dir + "/tracks", 2.0);
    hem::project::bounceStemsToDir(s.glue, s.bus, dir + "/lanes", 2.0);
    double p = 0.0;
    int files = 0;
    std::error_code ec;
    for (const auto& de : fs::recursive_directory_iterator(dir, ec))
        if (de.path().extension() == ".wav") { p = std::max(p, peak(hem::project::readWav(de.path().string()))); ++files; }
    check(files == 6 && p == 0.0, "STEMS: the per-lane and per-track helpers hold no piano roll notes either",
          std::to_string(files) + " files, loudest " + num(p));
}

// ===========================================================================
// 3. Forger: the instrument is saved with the project
// ===========================================================================

// Not the Forger, but the same button: SAVE reads a plugin's settings the
// same way the bounce does.
void gate_Save_PluginKnobTurnedWhileStopped() {
    const std::string dir = freshDir("save_knob");
    {
        Session s;
        addTone(s, "Lead", 220.0, 1.0);
        Vst3Plugin* p = loadOnTrack(s, 0, 0, fx::kGainName);
        if (!p) { check(false, "SAVE plugin knob: the test plugin loads"); return; }
        p->setParameter(fx::kGainParam, 0.35);
        s.press(ParamId::FileSave, dir);
    }
    Session s;
    s.press(ParamId::FileOpen, dir);
    const Vst3Plugin* p = s.glue.channelInserts(0).plugin(0);
    const double knob = p ? p->parameter(fx::kGainParam) : -1.0;
    check(std::fabs(knob - 0.35) < 1.0e-9,
          "SAVE: a plugin knob turned while playback is stopped is in the saved project",
          "knob set to 0.35, reopened at " + num(knob));
}

void gate_Forger_SaveAndReopen() {
    const std::string dir = freshDir("forger_project");
    const auto l1 = pluck(220.0, 1.5);
    const auto l3 = pluck(330.0, 1.0);

    WavBuffer before;
    {
        Session s;
        s.glue.loadForgeLayer(0, l1, kSr, "banjo pluck.wav");
        s.glue.loadForgeLayer(2, l3, kSr, "slide note.mp3");
        s.glue.setPianoRoll(riff());
        s.frame();
        s.bus.set(ParamId::OneNote_Release, 0.6f);
        s.bus.set(ParamId::OneNote_FormantShift, 3.0f);
        s.frame();
        s.glue.settleForge(s.bus);
        s.frame();
        before = s.listen(4LL * kSr);
        s.press(ParamId::FileSave, dir);
    }

    // The studio is closed and started again: a brand new session.
    Session s;
    const std::string opened = s.press(ParamId::FileOpen, dir);
    s.frame();
    s.glue.settleForge(s.bus);
    s.frame();
    auto& bench = s.glue.forgeBench();
    check(bench.layerCount() == 2 && bench.rawLayer(0) == l1 && bench.rawLayer(2) == l3,
          "FORGER save: after SAVE, restart and OPEN both forged layers are back, sample for sample, in their slots",
          std::to_string(bench.layerCount()) + " layer(s) back; " + opened);
    check(s.glue.forgeLayerNames()[0] == "banjo pluck.wav" && s.glue.forgeLayerNames()[2] == "slide note.mp3" &&
          s.glue.forgeLayerNames()[1].empty() && std::lround(s.bus.get(ParamId::Phys_Mode)) == 3,
          "FORGER save: the LAYER buttons show their names again and the keys are on the forged instrument",
          "layer 1 '" + s.glue.forgeLayerNames()[0] + "', layer 3 '" + s.glue.forgeLayerNames()[2] + "', mode " +
          num(static_cast<double>(s.bus.get(ParamId::Phys_Mode))));
    const WavBuffer after = s.listen(4LL * kSr);
    check(peak(before) > 0.05 && worst(after, before) < 1.0e-6,
          "FORGER save: the reopened instrument plays exactly what it played before",
          "peak before " + num(peak(before)) + ", after " + num(peak(after)) +
          ", largest difference " + num(worst(after, before)));
}

void gate_Forger_ReopenKeepsTheChosenInstrument() {
    // Layers are loaded, but the keys were put back on PLUCKED STRING.
    const std::string dir = freshDir("forger_mode");
    {
        Session s;
        s.glue.loadForgeLayer(1, pluck(220.0, 1.0), kSr, "a.wav");
        s.frame();
        s.bus.set(ParamId::OneNote_Attack, 0.4f);
        s.frame();
        s.bus.set(ParamId::Phys_Mode, 0.0f);
        s.frame();
        s.press(ParamId::FileSave, dir);
    }
    Session s;
    s.bus.set(ParamId::Phys_Mode, 2.0f);
    s.frame();
    s.press(ParamId::FileOpen, dir);
    s.frame();
    s.frame();
    check(s.glue.forgeBench().hasLayer(1) && std::lround(s.bus.get(ParamId::Phys_Mode)) == 0,
          "FORGER save: a project saved with the keys on PLUCKED STRING reopens on it, layers still loaded",
          std::to_string(s.glue.forgeBench().layerCount()) + " layer(s), mode " +
          num(static_cast<double>(s.bus.get(ParamId::Phys_Mode))));
}

void gate_Forger_OpeningAnotherProject() {
    // Project B has no forged instrument (every file from before this did
    // not). Opening it must not leave project A's instrument behind.
    const std::string dir = freshDir("forger_other");
    {
        Session b;
        addTone(b, "Lead", 220.0, 1.0);
        b.press(ParamId::FileSave, dir);
    }
    Session s;
    s.glue.loadForgeLayer(0, pluck(220.0, 1.0), kSr, "project A.wav");
    s.frame();
    s.glue.settleForge(s.bus);
    s.frame();
    s.press(ParamId::FileOpen, dir);
    s.frame();
    s.glue.settleForge(s.bus);
    s.frame();
    check(s.glue.timeline().numTracks() == 1 && s.glue.forgeBench().layerCount() == 0 &&
          s.glue.forgeLayerNames()[0].empty() && std::lround(s.bus.get(ParamId::Phys_Mode)) == 0,
          "FORGER save: opening a project with no forged instrument clears the old one and frees the keys",
          std::to_string(s.glue.forgeBench().layerCount()) + " layer(s) left, mode " +
          num(static_cast<double>(s.bus.get(ParamId::Phys_Mode))));
}

void gate_Forger_MissingLayerFile() {
    // The project was moved without its _clips folder: OPEN must say so.
    const std::string dir = freshDir("forger_missing");
    {
        Session s;
        s.glue.loadForgeLayer(0, pluck(220.0, 1.0), kSr, "lost note.wav");
        s.frame();
        s.press(ParamId::FileSave, dir);
    }
    std::error_code ec;
    for (const auto& de : fs::directory_iterator(dir, ec))
        if (de.is_directory()) { fs::remove_all(de.path(), ec); break; }
    Session s;
    const std::string msg = s.press(ParamId::FileOpen, dir);
    s.frame();
    check(msg.find("lost note.wav") != std::string::npos && s.glue.forgeBench().layerCount() == 0 &&
          std::lround(s.bus.get(ParamId::Phys_Mode)) == 0,
          "FORGER save: if a layer's sound file is gone, OPEN names the missing layer", msg);
}

void gate_Forger_MissingLayerWarningStays() {
    // One layer of two is lost. The other one is rebuilt after OPEN: its
    // "instrument ready" message must not wipe the warning off the screen.
    const std::string dir = freshDir("forger_half_missing");
    {
        Session s;
        s.glue.loadForgeLayer(0, pluck(220.0, 1.0), kSr, "kept note.wav");
        s.glue.loadForgeLayer(1, pluck(220.0, 1.0), kSr, "lost note.wav");
        s.frame();
        s.press(ParamId::FileSave, dir);
    }
    std::error_code ec;
    std::vector<fs::path> gone;
    for (const auto& de : fs::recursive_directory_iterator(dir, ec))
        if (de.path().filename() == "forge_layer2.wav") gone.push_back(de.path());
    for (const auto& f : gone) fs::remove(f, ec);

    Session s;
    std::string onScreen = s.press(ParamId::FileOpen, dir);
    for (int i = 0; i < 100; ++i) {   // one second of app frames
        s.frame();
        if (auto st = s.glue.takeStatus(); !st.empty()) onScreen = std::move(st);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(s.glue.forgeBench().layerCount() == 1 && onScreen.find("lost note.wav") != std::string::npos,
          "FORGER save: the missing-layer warning stays on screen while the other layer is rebuilt",
          onScreen);
}

} // namespace

void runExportGates() {
    gate_Bounce_TrackPlugin();
    gate_Bounce_FullMixMatchesPlayback();
    gate_Bounce_MasterPlugin();
    gate_Bounce_WhilePlaying();
    gate_Bounce_PluginThatWontOpen();
    gate_Bounce_ForgedInstrument();
    gate_Bounce_RollLengthAndEnding();
    gate_Bounce_LastEchoIsKept();
    gate_Stems_RollOnlyInItsOwnStem();
    gate_Stems_RollOnlySong();
    gate_Stems_FixedLengthHelpers();
    gate_Save_PluginKnobTurnedWhileStopped();
    gate_Forger_SaveAndReopen();
    gate_Forger_ReopenKeepsTheChosenInstrument();
    gate_Forger_OpeningAnotherProject();
    gate_Forger_MissingLayerFile();
    gate_Forger_MissingLayerWarningStays();
    std::error_code ec;
    fs::remove_all(kRoot, ec);
}

} // namespace hem::test
