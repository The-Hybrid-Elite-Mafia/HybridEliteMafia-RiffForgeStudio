#pragma once

// A studio session for tests: the engine, its controls and the same button
// presses the app makes, plus the measuring tools the export, delay and
// real-plugin tests share.

#include "audio/AudioIo.hpp"
#include "fixtures/vst3/HemTestIds.hpp"
#include "midi/PatternForge.hpp"
#include "project/BounceEngine.hpp"
#include "project/PluginSlots.hpp"
#include "project/ProjectCommands.hpp"
#include "project/WavIo.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "vst/Vst3Plugin.hpp"
#include "vst/Vst3Scanner.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace hem::test::kit {

namespace fs = std::filesystem;
namespace fx = hem::test::fixture;
using hem::midi::Note;
using hem::project::WavBuffer;
using hem::ui::MixerField;
using hem::ui::mixerParam;
using hem::ui::ParamId;
using hem::vst::Vst3Plugin;

inline constexpr int         kSr    = 48000;
inline constexpr std::size_t kBlock = 512;
inline constexpr double      kPi    = 3.14159265358979;
inline constexpr char  kRoot[] = "build/_export_gates";

inline std::string num(double v) { char b[48]; std::snprintf(b, sizeof b, "%.7g", v); return b; }

inline std::string freshDir(const std::string& name) {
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

    // What the app does once per screen refresh.
    void frame() {
        glue.sync(bus);
        for (int ch = 0; ch < hem::ui::kMixerChannels; ++ch) glue.channelInserts(ch).idle();
    }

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

inline std::vector<Stem> exportStems(Session& s, const std::string& name) {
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

inline const Stem* findStem(const std::vector<Stem>& stems, const std::string& part) {
    for (const auto& st : stems)
        if (st.name.find(part) != std::string::npos) return &st;
    return nullptr;
}

inline std::string stemNames(const std::vector<Stem>& stems) {
    std::string s;
    for (const auto& st : stems) s += (s.empty() ? "" : ", ") + st.name;
    return s;
}

inline std::shared_ptr<hem::SourceBuffer> toneSource(double hz, double seconds, double level) {
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate  = kSr;
    src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(seconds * kSr)));
    auto& x = src->channels[0];
    for (std::size_t i = 0; i < x.size(); ++i)
        x[i] = static_cast<float>(level * std::sin(2.0 * kPi * hz * static_cast<double>(i) / kSr));
    return src;
}

inline void addTone(Session& s, const std::string& track, double hz, double seconds, double level = 0.2) {
    auto src = toneSource(hz, seconds, level);
    hem::ClipPlacement pl;
    pl.lengthSamples = src->frames();
    auto& tl = s.glue.timeline();
    tl.addClipToTrack(tl.addTrack(track), src, pl);
}

// A plucked note with a few harmonics: what gets fed to the 1-Note Forger.
inline std::vector<float> pluck(double hz, double seconds) {
    std::vector<float> x(static_cast<std::size_t>(seconds * kSr));
    for (std::size_t i = 0; i < x.size(); ++i) {
        const double t = static_cast<double>(i) / kSr;
        x[i] = static_cast<float>(0.5 * std::exp(-1.5 * t) * std::min(1.0, t / 0.003) *
                                  (std::sin(2 * kPi * hz * t) + 0.5 * std::sin(4 * kPi * hz * t) +
                                   0.25 * std::sin(6 * kPi * hz * t)) / 1.75);
    }
    return x;
}

inline Note mk(int step16, int len16, int pitch) {
    Note n;
    n.startTick   = step16 * 120;
    n.lengthTicks = len16 * 120 - 10;
    n.pitch       = static_cast<std::uint8_t>(pitch);
    n.velocity    = 100;
    return n;
}

inline std::vector<Note> riff() { return {mk(0, 3, 57), mk(4, 3, 60), mk(8, 3, 62), mk(20, 3, 64)}; }

inline double peak(const WavBuffer& w, double from = 0.0, double to = 1.0e9) {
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
inline double worst(const WavBuffer& a, const WavBuffer& b, double scale = 1.0) {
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

inline WavBuffer sumOf(const std::vector<Stem>& stems) {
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

#ifdef HEM_VST3_FIXTURE_DIR
inline const hem::vst::PluginDescription* fixturePlugin(const char* name) {
    static const hem::vst::ScanReport report = [] {
        hem::vst::ScanOptions o;
        o.includeDefaultFolders = false;
        o.extraPaths.push_back(fs::path(HEM_VST3_FIXTURE_DIR) / "HemTestGain.vst3");
        return hem::vst::scanVst3(o);
    }();
    return report.findByName(name);
}

// Put a fixture plugin in a track's slot, the way the plugin list does.
inline Vst3Plugin* loadOnTrack(Session& s, int track, int slot, const char* name) {
    const auto* d = fixturePlugin(name);
    if (!d) return nullptr;
    hem::project::loadPluginIntoSlot(s.glue, track, slot, d->modulePath, d->classUid);
    return s.glue.channelInserts(track).plugin(slot);
}
#endif

inline void setEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1); else unsetenv(name);
#endif
}

} // namespace hem::test::kit
