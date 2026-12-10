// VST3 host gates. Every check here drives REAL plugins: the fixtures in
// tests/fixtures/vst3 are compiled from source into genuine .vst3 bundles
// and loaded through the same code path as any commercial plugin.

#include "AllocProbe.hpp"
#include "TestKit.hpp"

#include "dsp/Yin.hpp"
#include "fixtures/vst3/HemTestIds.hpp"
#include "vst/Vst3Host.hpp"
#include "audio/AudioIo.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "midi/PatternForge.hpp"
#include "project/PluginSlots.hpp"
#include "project/ProjectCommands.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace hem::test {

namespace {

namespace fs = std::filesystem;
namespace fx = hem::test::fixture;
using hem::vst::InsertChain;
using hem::vst::MidiEvent;
using hem::vst::PluginDescription;
using hem::vst::ProcessSetup;
using hem::vst::ScanOptions;
using hem::vst::ScanReport;
using hem::vst::TransportInfo;
using hem::vst::Vst3Plugin;

constexpr int kBlock = 256;
constexpr int kSr    = 48000;

fs::path fixtureDir() { return fs::path(HEM_VST3_FIXTURE_DIR); }
fs::path hangDir()    { return fs::path(HEM_VST3_HANG_DIR); }
fs::path probeExe()   { return fs::path(HEM_VST3_PROBE_EXE); }
fs::path appExe()     { return fs::path(HEM_APP_EXE); }
fs::path workDir()    { return fixtureDir().parent_path() / "vst3_gate_work"; }

std::string num(double v) { return std::to_string(v); }

struct Stereo {
    std::vector<float> l, r;
    explicit Stereo(int frameCount = 0)
        : l(static_cast<std::size_t>(frameCount), 0.0f),
          r(static_cast<std::size_t>(frameCount), 0.0f) {}
    int frames() const { return static_cast<int>(l.size()); }
};

// Deterministic noise in [-0.9, 0.9], different on the two channels.
Stereo noise(int frames, std::uint32_t seed) {
    Stereo s(frames);
    std::uint32_t state = seed * 2654435761u + 12345u;
    auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return (static_cast<float>(state >> 8) / 8388608.0f - 1.0f) * 0.9f;
    };
    for (int i = 0; i < frames; ++i) {
        s.l[static_cast<std::size_t>(i)] = next();
        s.r[static_cast<std::size_t>(i)] = next();
    }
    return s;
}

bool bitExact(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() &&
           std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

float maxAbs(const std::vector<float>& v) {
    float m = 0.0f;
    for (const float x : v) m = std::max(m, std::fabs(x));
    return m;
}

float maxDiff(const std::vector<float>& a, const std::vector<float>& b) {
    float m = 0.0f;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i)
        m = std::max(m, std::fabs(a[i] - b[i]));
    return m;
}

// Push `in` through the plugin in blocks of `block` samples (separate
// input and output buffers).
Stereo run(Vst3Plugin& plugin, const Stereo& in, int block = kBlock,
           const TransportInfo& transport = {}) {
    Stereo out(in.frames());
    for (int pos = 0; pos < in.frames(); pos += block) {
        const int n = std::min(block, in.frames() - pos);
        plugin.process(in.l.data() + pos, in.r.data() + pos, out.l.data() + pos,
                       out.r.data() + pos, n, transport);
    }
    return out;
}

// Instrument: no audio input.
Stereo render(Vst3Plugin& plugin, int frames, const std::vector<MidiEvent>& firstBlockEvents = {},
              int block = kBlock) {
    Stereo out(frames);
    const TransportInfo transport;
    for (int pos = 0; pos < frames; pos += block) {
        const int n = std::min(block, frames - pos);
        const bool first = pos == 0 && !firstBlockEvents.empty();
        plugin.process(nullptr, nullptr, out.l.data() + pos, out.r.data() + pos, n, transport,
                       first ? firstBlockEvents.data() : nullptr,
                       first ? static_cast<int>(firstBlockEvents.size()) : 0);
    }
    return out;
}

MidiEvent midi(MidiEvent::Type type, int data1, float value, int offset) {
    MidiEvent e;
    e.type         = type;
    e.channel      = 0;
    e.data1        = static_cast<std::uint8_t>(data1);
    e.value        = value;
    e.sampleOffset = offset;
    return e;
}

// Frequency from upward zero crossings (interpolated), first to last.
double zeroCrossingHz(const std::vector<float>& x, int from, int to, double sampleRate) {
    double first = -1.0, last = -1.0;
    int    count = 0;
    for (int i = from + 1; i < to; ++i) {
        const double a = static_cast<double>(x[static_cast<std::size_t>(i - 1)]);
        const double b = static_cast<double>(x[static_cast<std::size_t>(i)]);
        if (a < 0.0 && b >= 0.0) {
            const double t = static_cast<double>(i - 1) + (-a) / (b - a);
            if (first < 0.0) first = t;
            last = t;
            ++count;
        }
    }
    if (count < 2) return 0.0;
    return static_cast<double>(count - 1) * sampleRate / (last - first);
}

double yinHz(const std::vector<float>& x, int from, double sampleRate) {
    constexpr std::size_t kFrame = 4096;
    hem::dsp::Yin yin(sampleRate, kFrame);
    return static_cast<double>(yin.estimate(x.data() + from, kFrame));
}

std::unique_ptr<Vst3Plugin> make(const ScanReport& scan, const char* name,
                                 const ProcessSetup& setup = {static_cast<double>(kSr), kBlock, false}) {
    const PluginDescription* d = scan.findByName(name);
    if (d == nullptr) return nullptr;
    std::string error;
    auto plugin = Vst3Plugin::create(d->modulePath, d->classUid, setup, error);
    if (!plugin) std::printf("       (could not create %s: %s)\n", name, error.c_str());
    return plugin;
}

void writeFile(const fs::path& p, const std::string& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

bool waitFor(const std::atomic<std::uint64_t>& counter, std::uint64_t target) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (counter.load(std::memory_order_acquire) < target) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

// ---- Scanner --------------------------------------------------------------

// Lays out: two things that are not plugins, deep inside nested folders.
void prepareBrokenFiles() {
    std::error_code ec;
    fs::remove_all(workDir(), ec);
    const fs::path deep = workDir() / "nested" / "deeper";
    writeFile(deep / "NotAPlugin.vst3", "this is a text file, not a plugin binary\n");

    // A bundle with the right folder layout whose binary is garbage. The
    // architecture folder and file extension are copied from a real fixture.
    fs::path archDir, binaryExt;
    for (const auto& arch : fs::directory_iterator(fixtureDir() / "HemTestGain.vst3" / "Contents")) {
        for (const auto& file : fs::directory_iterator(arch.path())) {
            archDir   = arch.path().filename();
            binaryExt = file.path().extension();
        }
    }
    fs::path binary = deep / "Garbage.vst3" / "Contents" / archDir / "Garbage";
    binary += binaryExt;
    writeFile(binary, std::string(4096, '\x5A'));
}

const hem::vst::ScannedModule* findModule(const ScanReport& r, const char* stem) {
    for (const auto& m : r.modules)
        if (m.path.stem() == stem) return &m;
    return nullptr;
}

ScanReport gate_Scanner() {
    prepareBrokenFiles();
    const fs::path cache = workDir() / "vst3_cache.json";

    ScanOptions opt;
    opt.includeDefaultFolders = false;
    opt.extraPaths = {fixtureDir() / "HemTestGain.vst3",    // direct paths to a .vst3
                      fixtureDir() / "HemTestSynth.vst3",
                      workDir()};                           // a folder, searched recursively
    opt.cacheFile = cache;

    const std::uint64_t loads0 = hem::vst::pluginBinaryLoadCount();
    const ScanReport first = hem::vst::scanVst3(opt);
    const std::uint64_t loads1 = hem::vst::pluginBinaryLoadCount();

    check(first.modules.size() == 4, "VST3 scan: finds the 2 fixture bundles and the 2 broken files",
          "modules " + std::to_string(first.modules.size()));
    check(loads1 - loads0 == 2 && first.modulesLoaded == 4 && first.modulesFromCache == 0,
          "VST3 scan: first scan really loads the plugin binaries",
          "binaries loaded " + std::to_string(loads1 - loads0) + ", modules tried " +
              std::to_string(first.modulesLoaded));

    const PluginDescription* gain  = first.findByName(fx::kGainName);
    const PluginDescription* synth = first.findByName(fx::kSynthName);
    check(gain != nullptr && gain->vendor == fx::kVendor && gain->subCategories == "Fx" &&
              !gain->isInstrument && gain->version == "1.0.0" && gain->classUid.size() == 32,
          "VST3 scan: HemTestGain listed as an effect with name/vendor/version/category/ID",
          gain ? gain->vendor + " | " + gain->subCategories + " | " + gain->classUid : "missing");
    check(synth != nullptr && synth->vendor == fx::kVendor &&
              synth->subCategories == "Instrument|Synth" && synth->isInstrument,
          "VST3 scan: HemTestSynth listed as an instrument",
          synth ? synth->vendor + " | " + synth->subCategories : "missing");
    check(first.findByName(fx::kGainLatencyName) != nullptr &&
              first.findByName(fx::kGainMonoName) != nullptr && first.plugins().size() == 4,
          "VST3 scan: every plugin inside a multi-plugin file is listed",
          "plugins " + std::to_string(first.plugins().size()));
    check(gain != nullptr && first.findByUid(gain->classUid) == gain,
          "VST3 scan: plugins can be looked up by class ID");

    const auto* text    = findModule(first, "NotAPlugin");
    const auto* garbage = findModule(first, "Garbage");
    check(text != nullptr && !text->loaded && !text->error.empty() && text->plugins.empty(),
          "VST3 scan: a non-plugin .vst3 file is reported as failed with a reason",
          text ? text->error : "not found");
    check(garbage != nullptr && !garbage->loaded && !garbage->error.empty(),
          "VST3 scan: a bundle with a corrupt binary is reported as failed with a reason",
          garbage ? garbage->error : "not found");
    check(first.failures().size() == 2 && gain != nullptr && synth != nullptr,
          "VST3 scan: broken files do not stop the scan");

    check(first.cacheWritten && fs::exists(cache) && fs::file_size(cache) > 200,
          "VST3 scan: writes vst3_cache.json");

    // Second scan: everything must come from the cache -- no binary loaded.
    const ScanReport second = hem::vst::scanVst3(opt);
    const std::uint64_t loads2 = hem::vst::pluginBinaryLoadCount();
    check(loads2 == loads1 && second.modulesLoaded == 0 && second.modulesFromCache == 4,
          "VST3 scan: second scan reuses the cache and loads no plugin binary",
          "binaries loaded " + std::to_string(loads2 - loads1) + ", from cache " +
              std::to_string(second.modulesFromCache));
    bool sameList = second.plugins().size() == first.plugins().size();
    for (const auto& p : first.plugins()) {
        const PluginDescription* q = second.findByUid(p.classUid);
        sameList = sameList && q != nullptr && q->name == p.name && q->vendor == p.vendor &&
                   q->subCategories == p.subCategories && q->version == p.version &&
                   q->isInstrument == p.isInstrument && q->modulePath == p.modulePath;
    }
    const auto* cachedText = findModule(second, "NotAPlugin");
    check(sameList && second.failures().size() == 2 && cachedText != nullptr &&
              cachedText->fromCache && cachedText->error == (text ? text->error : ""),
          "VST3 scan: cached results match the freshly loaded ones (failures included)");

    // A file that changed on disk is loaded again; the others stay cached.
    writeFile(workDir() / "nested" / "deeper" / "NotAPlugin.vst3", "changed size and time stamp");
    const ScanReport third = hem::vst::scanVst3(opt);
    check(third.modulesLoaded == 1 && third.modulesFromCache == 3,
          "VST3 scan: only the plugin file that changed is loaded again",
          "loaded " + std::to_string(third.modulesLoaded) + ", cached " +
              std::to_string(third.modulesFromCache));

    // Rescan ignores the cache.
    const std::uint64_t loads3 = hem::vst::pluginBinaryLoadCount();
    const ScanReport rescan = hem::vst::rescanVst3(opt);
    const std::uint64_t loads4 = hem::vst::pluginBinaryLoadCount();
    check(rescan.modulesLoaded == 4 && rescan.modulesFromCache == 0 && loads4 - loads3 == 2 &&
              rescan.plugins().size() == 4,
          "VST3 rescan: ignores the cache and loads every plugin again",
          "binaries loaded " + std::to_string(loads4 - loads3));

    // A damaged cache file is ignored, not fatal.
    writeFile(cache, "{ \"version\": 1, \"modules\": [ {{{ not json");
    const ScanReport afterDamage = hem::vst::scanVst3(opt);
    check(afterDamage.modulesLoaded == 4 && afterDamage.plugins().size() == 4 &&
              afterDamage.cacheWritten,
          "VST3 scan: a damaged cache file is ignored and rewritten");

    // Crash protection: scan through the helper process, including a
    // plugin that performs an illegal memory write the moment it is asked
    // for its contents.
    ScanOptions guarded;
    guarded.includeDefaultFolders = false;
    guarded.extraPaths      = {fixtureDir(), workDir()};
    guarded.probeExecutable = probeExe();
    const std::uint64_t loads5 = hem::vst::pluginBinaryLoadCount();
    const ScanReport safe = hem::vst::scanVst3(guarded);
    const std::uint64_t loads6 = hem::vst::pluginBinaryLoadCount();
    const auto* crash = findModule(safe, "HemTestCrash");
    check(crash != nullptr && !crash->loaded && !crash->error.empty(),
          "VST3 scan: a plugin that crashes on load is reported as failed with a reason",
          crash ? crash->error : "not found");
    bool sameAsInProcess = safe.plugins().size() == first.plugins().size();
    for (const auto& p : first.plugins()) {
        const PluginDescription* q = safe.findByUid(p.classUid);
        sameAsInProcess = sameAsInProcess && q != nullptr && q->name == p.name &&
                          q->vendor == p.vendor && q->subCategories == p.subCategories;
    }
    check(safe.modules.size() == 5 && safe.failures().size() == 3 && sameAsInProcess,
          "VST3 scan: the crash does not stop the scan; the good plugins are all found",
          "modules " + std::to_string(safe.modules.size()) + ", failed " +
              std::to_string(safe.failures().size()));
    check(loads6 == loads5,
          "VST3 scan: with crash protection no plugin binary is loaded inside the app itself");

    // The shipped app has no separate helper file: the studio's own
    // executable answers the helper command line.
    ScanOptions viaApp;
    viaApp.includeDefaultFolders = false;
    viaApp.extraPaths      = {fixtureDir() / "HemTestGain.vst3", fixtureDir() / "HemTestCrash.vst3"};
    viaApp.probeExecutable = appExe();
    const ScanReport shipped = hem::vst::scanVst3(viaApp);
    check(shipped.modules.size() == 2 && shipped.plugins().size() == 3 &&
              shipped.findByName(fx::kGainLatencyName) != nullptr && shipped.failures().size() == 1 &&
              hem::vst::pluginBinaryLoadCount() == loads6,
          "VST3 scan: the studio executable itself works as the crash-protection helper",
          "plugins " + std::to_string(shipped.plugins().size()) + ", failed " +
              std::to_string(shipped.failures().size()));

    return first;
}

// A plugin that never returns from its factory request must be stopped by
// the out-of-process probe's timeout: the parent reports a timeout, reaps
// the killed child (waitpid after SIGKILL in the scanner), survives, and
// goes on to list the good plugin in the same folder.
void gate_ScanHangTimeout() {
    ScanOptions hang;
    hang.includeDefaultFolders = false;
    hang.extraPaths      = {fixtureDir() / "HemTestGain.vst3",
                            hangDir() / "HemTestHang.vst3"};
    hang.probeExecutable = probeExe();
    hang.probeTimeoutMs  = 4000;   // short, so the gate does not stall long

    const std::uint64_t loadsA = hem::vst::pluginBinaryLoadCount();
    const auto t0 = std::chrono::steady_clock::now();
    const ScanReport r = hem::vst::scanVst3(hang);
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    const std::uint64_t loadsB = hem::vst::pluginBinaryLoadCount();

    const auto* hangMod = findModule(r, "HemTestHang");
    const bool timedOut = hangMod != nullptr && !hangMod->loaded &&
                          hangMod->error.find("did not finish loading") != std::string::npos;

    check(timedOut,
          "VST3 scan: a plugin that hangs on load is stopped by the probe timeout",
          hangMod ? hangMod->error : "not found");
    check(r.findByName(fx::kGainName) != nullptr && r.modules.size() == 2 &&
              r.failures().size() == 1,
          "VST3 scan: the hang does not stop the scan; the good plugin is still listed",
          "modules " + std::to_string(r.modules.size()) + ", failed " +
              std::to_string(r.failures().size()));
    check(elapsedMs < 20000,
          "VST3 scan: the hung probe is killed near its timeout, not left to run",
          "elapsed " + std::to_string(elapsedMs) + " ms (timeout 4000 ms)");
    check(loadsB == loadsA,
          "VST3 scan: the hanging plugin's binary is never loaded inside the app itself");
}

// ---- Gain effect ------------------------------------------------------------

std::vector<float> scaled(const std::vector<float>& in, float gain) {
    std::vector<float> out(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) out[i] = in[i] * gain;
    return out;
}

std::vector<float> delayed(const std::vector<float>& in, int samples) {
    std::vector<float> out(in.size(), 0.0f);
    for (std::size_t i = static_cast<std::size_t>(samples); i < in.size(); ++i)
        out[i] = in[i - static_cast<std::size_t>(samples)];
    return out;
}

void gate_LoadErrors(const ScanReport& scan) {
    const PluginDescription* gain = scan.findByName(fx::kGainName);
    if (gain == nullptr) {
        check(false, "VST3 load: fixture available");
        return;
    }
    std::string error;
    const ProcessSetup setup{static_cast<double>(kSr), kBlock, false};
    check(Vst3Plugin::create(workDir() / "Missing.vst3", gain->classUid, setup, error) == nullptr &&
              !error.empty(),
          "VST3 load: a missing plugin file fails with a reason", error);
    check(Vst3Plugin::create(gain->modulePath, "00000000000000000000000000000000", setup, error) ==
              nullptr && !error.empty(),
          "VST3 load: an unknown class ID fails with a reason", error);
    check(Vst3Plugin::create(gain->modulePath, "not-an-id", setup, error) == nullptr &&
              !error.empty(),
          "VST3 load: a malformed class ID fails with a reason", error);
}

void gate_GainEffect(const ScanReport& scan) {
    const int live0 = Vst3Plugin::liveInstanceCount();
    auto gain = make(scan, fx::kGainName);
    if (!gain) {
        check(false, "VST3 gain: plugin instance created");
        return;
    }
    check(gain->name() == fx::kGainName && gain->vendor() == fx::kVendor &&
              gain->hasSeparateController() && !gain->isInstrument() &&
              gain->mainInputChannels() == 2 && gain->mainOutputChannels() == 2 &&
              gain->latencySamples() == 0 && gain->tailSamples() == 0,
          "VST3 gain: two-piece stereo effect loads, reports zero latency and no tail",
          "in " + std::to_string(gain->mainInputChannels()) + " out " +
              std::to_string(gain->mainOutputChannels()));

    const hem::vst::ParameterInfo info = gain->parameterInfo(0);
    check(gain->parameterCount() == 10 && info.id == fx::kGainParam && info.title == "Gain" &&
              info.units == "x" && info.automatable && !info.readOnly &&
              info.defaultValue == fx::kGainDefault && gain->parameter(fx::kGainParam) == fx::kGainDefault &&
              gain->parameterInfo(1).readOnly,
          "VST3 gain: parameter list read from the plugin's control part",
          info.title + " default " + num(info.defaultValue));

    const Stereo in = noise(kBlock * 4, 1);

    // Default gain is 0.5x: the plugin must really have processed.
    Stereo out = run(*gain, in);
    check(bitExact(out.l, scaled(in.l, 0.5f)) && bitExact(out.r, scaled(in.r, 0.5f)),
          "VST3 gain: default output = input x 0.5, exact to the last bit",
          "max diff " + num(static_cast<double>(maxDiff(out.l, scaled(in.l, 0.5f)))));

    bool allExact = true;
    std::string detail;
    for (const double value : {0.0, 0.1, 0.5, 0.8, 1.0}) {
        gain->setParameter(fx::kGainParam, value);
        out = run(*gain, in);
        const float g = fx::gainMultiplier(value);
        const bool ok = bitExact(out.l, scaled(in.l, g)) && bitExact(out.r, scaled(in.r, g));
        allExact = allExact && ok && gain->parameter(fx::kGainParam) == value;
        detail += num(value).substr(0, 4) + (ok ? " ok  " : " WRONG  ");
    }
    check(allExact, "VST3 gain: parameter changes reach the audio thread; output = input x gain exactly",
          detail);

    // In place (same buffers in and out), odd block sizes, and a call
    // longer than the announced maximum block.
    gain->setParameter(fx::kGainParam, 0.8);
    Stereo inPlace = in;
    for (int pos = 0; pos < in.frames();) {
        const int n = std::min(pos == 0 ? 1 : 77, in.frames() - pos);
        gain->process(inPlace.l.data() + pos, inPlace.r.data() + pos, inPlace.l.data() + pos,
                      inPlace.r.data() + pos, n, TransportInfo{});
        pos += n;
    }
    Stereo big(in.frames());
    gain->process(in.l.data(), in.r.data(), big.l.data(), big.r.data(), in.frames(), TransportInfo{});
    check(bitExact(inPlace.l, scaled(in.l, 1.6f)) && bitExact(inPlace.r, scaled(in.r, 1.6f)) &&
              bitExact(big.l, scaled(in.l, 1.6f)) && bitExact(big.r, scaled(in.r, 1.6f)),
          "VST3 gain: in-place, odd-sized and oversized blocks give the same exact result");

    // Two-way connection + values reported by the audio thread.
    const double connectedBefore = gain->parameter(fx::kConnectedParam);
    TransportInfo song;
    song.tempoBpm           = 93.5;
    song.timeSigNumerator   = 7;
    song.timeSigDenominator = 8;
    song.samplePosition     = 96000;
    song.playing            = true;
    song.recording          = true;
    run(*gain, noise(kBlock, 9), kBlock, song);
    gain->idle();
    check(connectedBefore == 0.0 && gain->parameter(fx::kConnectedParam) == 1.0,
          "VST3 gain: control part reached the audio part through the host, and the audio "
          "thread's report came back through idle()");
    const double quarters = 96000.0 / kSr * 93.5 / 60.0;
    check(std::fabs(gain->parameter(fx::kCtxTempoParam) * 1000.0 - 93.5) < 1e-9 &&
              std::lround(gain->parameter(fx::kCtxNumeratorParam) * 100.0) == 7 &&
              std::lround(gain->parameter(fx::kCtxDenominatorParam) * 100.0) == 8 &&
              gain->parameter(fx::kCtxPlayingParam) == 1.0 &&
              gain->parameter(fx::kCtxRecordingParam) == 1.0 &&
              std::llround(gain->parameter(fx::kCtxSamplesParam) * fx::kCtxSamplesScale) == 96000 &&
              std::fabs(gain->parameter(fx::kCtxQuartersParam) * 1.0e6 - quarters) < 1e-6,
          "VST3 gain: plugin receives tempo, time signature, song position, play/record flags",
          "tempo " + num(gain->parameter(fx::kCtxTempoParam) * 1000.0) + " quarters " +
              num(gain->parameter(fx::kCtxQuartersParam) * 1.0e6));
    song.playing   = false;
    song.recording = false;
    run(*gain, noise(kBlock, 9), kBlock, song);
    gain->idle();
    check(gain->parameter(fx::kCtxPlayingParam) == 0.0 && gain->parameter(fx::kCtxRecordingParam) == 0.0,
          "VST3 gain: play/record flags clear when the transport stops");

    // ---- bypass ----
    gain->setBypassed(true);
    run(*gain, noise(kBlock, 3));              // the one-block fade into bypass
    out = run(*gain, in);
    check(gain->bypassed() && bitExact(out.l, in.l) && bitExact(out.r, in.r),
          "VST3 gain: bypassed output is the input bit for bit (0.0 dB)");
    gain->setBypassed(false);
    Stereo fade = run(*gain, noise(kBlock, 3));
    const Stereo fadeIn = noise(kBlock, 3);
    bool monotone = true;
    for (int i = 0; i < kBlock; ++i) {
        // dry 1.0x gliding to wet 1.6x: every sample sits between the two.
        const float d = fadeIn.l[static_cast<std::size_t>(i)];
        const float o = fade.l[static_cast<std::size_t>(i)];
        monotone = monotone && std::fabs(o) >= std::fabs(d) - 1e-6f &&
                   std::fabs(o) <= std::fabs(d) * 1.6f + 1e-6f;
    }
    out = run(*gain, in);
    check(monotone && bitExact(out.l, scaled(in.l, 1.6f)),
          "VST3 gain: leaving bypass glides over one block (no click), then is exact again");

    // ---- wet/dry ----
    gain->setWetMix(0.5f);
    run(*gain, noise(kBlock, 3));              // glide to the new mix
    out = run(*gain, in);
    std::vector<float> mid(in.l.size());
    for (std::size_t i = 0; i < mid.size(); ++i) {
        const float wet = in.l[i] * 1.6f;
        mid[i] = in.l[i] * 0.5f + wet * 0.5f;
    }
    check(gain->wetMix() == 0.5f && bitExact(out.l, mid),
          "VST3 gain: wet/dry 50% is the exact midpoint of dry and wet",
          "max diff " + num(static_cast<double>(maxDiff(out.l, mid))));
    gain->setWetMix(0.25f);
    run(*gain, noise(kBlock, 3));
    out = run(*gain, in);
    float worst = 0.0f;
    for (std::size_t i = 0; i < in.l.size(); ++i)
        worst = std::max(worst, std::fabs(out.l[i] - (in.l[i] * 0.75f + in.l[i] * 1.6f * 0.25f)));
    check(worst < 1e-6f, "VST3 gain: wet/dry 25% = 75% dry + 25% wet",
          "max diff " + num(static_cast<double>(worst)));
    gain->setWetMix(0.0f);
    run(*gain, noise(kBlock, 3));
    out = run(*gain, in);
    check(bitExact(out.l, in.l) && bitExact(out.r, in.r),
          "VST3 gain: wet/dry 0% is the input bit for bit");
    gain->setWetMix(1.0f);

    // ---- sample rate / block size change ----
    std::string error;
    const bool reconfigured = gain->reconfigure({44100.0, 64, false}, error);
    out = run(*gain, in, 64);
    check(reconfigured && gain->setup().sampleRate == 44100.0 && gain->setup().maxBlockSize == 64 &&
              bitExact(out.l, scaled(in.l, 1.6f)),
          "VST3 gain: sample rate / block size can be changed; settings survive", error);

    // ---- editor ----
    std::string editorError;
    const bool opened = gain->openEditor(editorError);
#ifdef _WIN32
    check(Vst3Plugin::editorSupportedOnThisPlatform() && !opened && !gain->editorOpen() &&
              editorError.find("no editor") != std::string::npos,
          "VST3 editor: a plugin without an editor says so instead of opening a window",
          editorError);
#else
    check(!Vst3Plugin::editorSupportedOnThisPlatform() && !opened && !gain->editorOpen() &&
              editorError.find("not supported on this platform") != std::string::npos,
          "VST3 editor: on this platform opening an editor reports 'not supported'",
          editorError);
#endif

    gain.reset();
    check(Vst3Plugin::liveInstanceCount() == live0, "VST3 gain: instance destroyed cleanly");
}

void gate_LatencyAndMono(const ScanReport& scan) {
    const Stereo in = noise(kBlock * 4, 21);

    auto lat = make(scan, fx::kGainLatencyName);
    if (!lat) {
        check(false, "VST3 latency: plugin instance created");
        return;
    }
    lat->setParameter(fx::kGainParam, 0.8);
    Stereo out = run(*lat, in);
    check(lat->latencySamples() == fx::kGainLatency &&
              bitExact(out.l, scaled(delayed(in.l, fx::kGainLatency), 1.6f)) &&
              bitExact(out.r, scaled(delayed(in.r, fx::kGainLatency), 1.6f)),
          "VST3 latency: plugin reports 64 samples and its output is late by exactly that",
          "reported " + std::to_string(lat->latencySamples()));

    // Wet/dry with latency: the dry signal must be delayed to line up.
    auto mixed = make(scan, fx::kGainLatencyName);
    mixed->setParameter(fx::kGainParam, 0.8);
    mixed->setWetMix(0.5f);
    out = run(*mixed, in);
    const std::vector<float> late = delayed(in.l, fx::kGainLatency);
    std::vector<float> mid(late.size());
    for (std::size_t i = 0; i < mid.size(); ++i) {
        const float wet = late[i] * 1.6f;
        mid[i] = late[i] * 0.5f + wet * 0.5f;
    }
    check(bitExact(out.l, mid),
          "VST3 latency: wet/dry lines the dry signal up with the plugin's delay (exact midpoint)",
          "max diff " + num(static_cast<double>(maxDiff(out.l, mid))));

    // Bypass with latency: untouched signal, same delay, so timing never jumps.
    auto bypassed = make(scan, fx::kGainLatencyName);
    bypassed->setBypassed(true);
    out = run(*bypassed, in);
    check(bitExact(out.l, delayed(in.l, fx::kGainLatency)) &&
              bitExact(out.r, delayed(in.r, fx::kGainLatency)),
          "VST3 latency: bypass passes the samples unchanged, delayed by the reported latency");

    // A plugin that refuses stereo is fed the mono sum and heard on both sides.
    auto mono = make(scan, fx::kGainMonoName);
    if (!mono) {
        check(false, "VST3 mono: plugin instance created");
        return;
    }
    mono->setParameter(fx::kGainParam, 0.8);
    out = run(*mono, in);
    std::vector<float> expected(in.l.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const float sum = 0.5f * (in.l[i] + in.r[i]);
        expected[i] = sum * 1.6f;
    }
    check(mono->mainInputChannels() == 1 && mono->mainOutputChannels() == 1 &&
              bitExact(out.l, expected) && bitExact(out.r, expected),
          "VST3 mono: a mono-only plugin gets the L+R average and plays on both channels");
}

void gate_State(const ScanReport& scan) {
    auto a = make(scan, fx::kGainName);
    auto b = make(scan, fx::kGainName);
    auto synth = make(scan, fx::kSynthName);
    if (!a || !b || !synth) {
        check(false, "VST3 state: plugin instances created");
        return;
    }
    const Stereo in = noise(kBlock * 2, 33);
    a->setParameter(fx::kGainParam, 0.9);
    a->setParameter(fx::kTintParam, 0.7);
    const Stereo outA = run(*a, in);
    const std::vector<std::uint8_t> blob = a->saveState();

    const Stereo before = run(*b, in);
    std::string error;
    const bool restored = b->restoreState(blob, error);
    const Stereo outB = run(*b, in);
    check(restored && blob.size() > 60 && !bitExact(before.l, outA.l) &&
              bitExact(outB.l, outA.l) && bitExact(outB.r, outA.r),
          "VST3 state: saved bytes restored into a fresh instance reproduce identical audio",
          "blob " + std::to_string(blob.size()) + " bytes " + error);
    check(b->parameter(fx::kGainParam) == 0.9,
          "VST3 state: the control part is told the restored audio state (setComponentState)",
          "gain shown " + num(b->parameter(fx::kGainParam)));
    check(b->parameter(fx::kTintParam) == 0.7,
          "VST3 state: the control part's own state is saved and restored too",
          "tint " + num(b->parameter(fx::kTintParam)));
    check(b->saveState() == blob, "VST3 state: saving the restored instance gives the same bytes");

    // Refusals leave the plugin untouched.
    std::vector<std::uint8_t> cut(blob.begin(), blob.begin() + 50);
    std::vector<std::uint8_t> junk(200, 0xAB);
    std::string e1, e2, e3;
    const bool r1 = b->restoreState(cut, e1);
    const bool r2 = b->restoreState(junk, e2);
    const bool r3 = b->restoreState(synth->saveState(), e3);
    const Stereo after = run(*b, in);
    check(!r1 && !r2 && !r3 && !e1.empty() && !e2.empty() && !e3.empty() && bitExact(after.l, outA.l),
          "VST3 state: damaged bytes or another plugin's state are refused with a reason",
          e1 + " / " + e2 + " / " + e3);

    // One-piece plugin: state round-trip.
    synth->setParameter(fx::kLevelParam, 0.3);
    render(*synth, kBlock);
    const auto synthBlob = synth->saveState();
    auto synth2 = make(scan, fx::kSynthName);
    const bool ok = synth2 && synth2->restoreState(synthBlob, error);
    check(ok && std::fabs(synth2->parameter(fx::kLevelParam) - 0.3) < 1e-12,
          "VST3 state: one-piece plugin state round-trips", error);
}

// ---- Instrument ----------------------------------------------------------

void gate_Synth(const ScanReport& scan) {
    auto synth = make(scan, fx::kSynthName);
    if (!synth) {
        check(false, "VST3 synth: plugin instance created");
        return;
    }
    check(synth->isInstrument() && synth->acceptsMidi() && !synth->hasSeparateController() &&
              synth->mainInputChannels() == 0 && synth->mainOutputChannels() == 2 &&
              synth->parameterCount() == 2,
          "VST3 synth: one-piece instrument loads with a MIDI input and no audio input");

    Stereo out = render(*synth, kBlock * 8);
    check(maxAbs(out.l) == 0.0f && maxAbs(out.r) == 0.0f, "VST3 synth: silent while no note is held");

    // A4 at sample 100 of the block.
    constexpr int kStart = 100;
    out = render(*synth, kSr / 2, {midi(MidiEvent::Type::NoteOn, 69, 1.0f, kStart)});
    float before = 0.0f;
    for (int i = 0; i <= kStart; ++i) before = std::max(before, std::fabs(out.l[static_cast<std::size_t>(i)]));
    check(before == 0.0f && out.l[kStart + 1] > 0.0f,
          "VST3 synth: note-on starts exactly at its sample position inside the block",
          "sample 101 = " + num(static_cast<double>(out.l[kStart + 1])));
    const double hzA4  = zeroCrossingHz(out.l, 1024, kSr / 2, kSr);
    const double yinA4 = yinHz(out.l, 2048, kSr);
    check(std::fabs(hzA4 - 440.0) < 0.05 && std::fabs(yinA4 - 440.0) < 2.0,
          "VST3 synth: note 69 sounds at 440 Hz (zero crossings and YIN agree)",
          "zero-cross " + num(hzA4) + " Hz, YIN " + num(yinA4) + " Hz");
    check(std::fabs(maxAbs(out.l) - fx::kSynthPeak) < 1e-3f && bitExact(out.l, out.r),
          "VST3 synth: full-velocity note peaks at the expected level on both channels",
          "peak " + num(static_cast<double>(maxAbs(out.l))));

    // Note-off at sample 37: silence from there on.
    constexpr int kStop = 37;
    out = render(*synth, kBlock * 4, {midi(MidiEvent::Type::NoteOff, 69, 0.0f, kStop)});
    float head = 0.0f, tailPeak = 0.0f;
    for (int i = 0; i < kStop; ++i) head = std::max(head, std::fabs(out.l[static_cast<std::size_t>(i)]));
    for (int i = kStop; i < out.frames(); ++i)
        tailPeak = std::max(tailPeak, std::fabs(out.l[static_cast<std::size_t>(i)]));
    check(head > 0.01f && tailPeak == 0.0f,
          "VST3 synth: note-off stops the sound exactly at its sample position",
          "before " + num(static_cast<double>(head)) + " after " + num(static_cast<double>(tailPeak)));

    // Another pitch, half velocity.
    out = render(*synth, kSr / 2, {midi(MidiEvent::Type::NoteOn, 57, 0.5f, 0)});
    const double hzA3 = zeroCrossingHz(out.l, 1024, kSr / 2, kSr);
    check(std::fabs(hzA3 - 220.0) < 0.05 && std::fabs(maxAbs(out.l) - 0.25f) < 1e-3f,
          "VST3 synth: note 57 at half velocity = 220 Hz at half level",
          num(hzA3) + " Hz, peak " + num(static_cast<double>(maxAbs(out.l))));

    // Pitch bend and CC 7 reach the parameters the plugin mapped them to.
    out = render(*synth, kSr / 2, {midi(MidiEvent::Type::PitchBend, 0, 1.0f, 0),
                                   midi(MidiEvent::Type::ControlChange, 7, 0.5f, 0)});
    const double hzBent   = zeroCrossingHz(out.l, 1024, kSr / 2, kSr);
    const double expected = 220.0 * std::pow(2.0, 2.0 / 12.0);
    check(std::fabs(hzBent - expected) < 0.05 && std::fabs(maxAbs(out.l) - 0.125f) < 1e-3f,
          "VST3 synth: pitch bend and MIDI CC are routed to the plugin's mapped parameters",
          num(hzBent) + " Hz (want " + num(expected) + "), peak " +
              num(static_cast<double>(maxAbs(out.l))));
    render(*synth, kBlock, {midi(MidiEvent::Type::NoteOff, 57, 0.0f, 0),
                            midi(MidiEvent::Type::PitchBend, 0, 0.5f, 0),
                            midi(MidiEvent::Type::ControlChange, 7, 1.0f, 0)});

    // Notes played from the UI thread (on-screen keyboard).
    synth->sendMidi(midi(MidiEvent::Type::NoteOn, 81, 1.0f, 0));
    out = render(*synth, kSr / 4);
    const double hzA5 = zeroCrossingHz(out.l, 512, kSr / 4, kSr);
    synth->sendMidi(midi(MidiEvent::Type::NoteOff, 81, 0.0f, 0));
    const Stereo quiet = render(*synth, kBlock * 2);
    check(std::fabs(hzA5 - 880.0) < 0.1 && maxAbs(quiet.l) == 0.0f,
          "VST3 synth: notes sent from the UI thread play and stop", num(hzA5) + " Hz");

    // A held note must not come back after bypass: the note-off sent while
    // bypassed still reaches the plugin.
    render(*synth, kBlock, {midi(MidiEvent::Type::NoteOn, 69, 1.0f, 0)});
    synth->setBypassed(true);
    render(*synth, kBlock);                                   // fade to bypass
    out = render(*synth, kBlock * 2, {midi(MidiEvent::Type::NoteOff, 69, 0.0f, 5)});
    const bool silentInBypass = maxAbs(out.l) == 0.0f;
    synth->setBypassed(false);
    out = render(*synth, kBlock * 4);
    check(silentInBypass && maxAbs(out.l) == 0.0f,
          "VST3 synth: a note released while the plugin is bypassed does not hang",
          "peak after bypass " + num(static_cast<double>(maxAbs(out.l))));

    // The sample rate given to the plugin is the one it runs at.
    std::string error;
    const bool ok = synth->reconfigure({44100.0, 128, false}, error);
    out = render(*synth, 22050, {midi(MidiEvent::Type::NoteOn, 69, 1.0f, 0)}, 128);
    const double hz441 = zeroCrossingHz(out.l, 1024, 22050, 44100.0);
    check(ok && std::fabs(hz441 - 440.0) < 0.05,
          "VST3 synth: after a sample-rate change the pitch is still right",
          num(hz441) + " Hz " + error);
}

// ---- Real-time safety ----------------------------------------------------

void gate_RealtimeSafety(const ScanReport& scan) {
    auto gain  = make(scan, fx::kGainLatencyName);
    auto synth = make(scan, fx::kSynthName);
    if (!gain || !synth) {
        check(false, "VST3 real-time: plugin instances created");
        return;
    }
    constexpr int kBlocks = 4000;
    const Stereo in = noise(kBlock, 77);
    Stereo out(kBlock), voice(kBlock);
    const std::vector<MidiEvent> events = {
        midi(MidiEvent::Type::NoteOn, 60, 0.8f, 10),
        midi(MidiEvent::Type::ControlChange, 7, 0.6f, 50),
        midi(MidiEvent::Type::PitchBend, 0, 0.7f, 90),
        midi(MidiEvent::Type::NoteOff, 60, 0.0f, 200)};

    // A second thread plays the part of the UI: parameter moves, notes,
    // bypass and wet/dry changes, idle(), all while audio runs.
    std::atomic<bool>          stop{false};
    std::atomic<std::uint64_t> uiRounds{0};
    std::thread ui([&]() {
        std::uint64_t round = 0;
        while (!stop.load(std::memory_order_acquire)) {
            const double v = static_cast<double>(round % 100) / 100.0;
            gain->setParameter(fx::kGainParam, v);
            gain->setBypassed(round % 37 < 5);
            gain->setWetMix(static_cast<float>(round % 11) / 10.0f);
            synth->setParameter(fx::kLevelParam, v);
            synth->sendMidi(midi(round % 2 == 0 ? MidiEvent::Type::NoteOn : MidiEvent::Type::NoteOff,
                                 72, 0.5f, 0));
            gain->idle();
            synth->idle();
            ++round;
            uiRounds.store(round, std::memory_order_release);
            std::this_thread::yield();
        }
    });
    waitFor(uiRounds, 1);

    TransportInfo transport;
    transport.playing = true;
    const AllocCounts before = threadAllocCounts();
    for (int i = 0; i < kBlocks; ++i) {
        transport.samplePosition = static_cast<std::int64_t>(i) * kBlock;
        gain->process(in.l.data(), in.r.data(), out.l.data(), out.r.data(), kBlock, transport);
        synth->process(nullptr, nullptr, voice.l.data(), voice.r.data(), kBlock, transport,
                       events.data(), static_cast<int>(events.size()));
    }
    const AllocCounts after = threadAllocCounts();
    const std::uint64_t rounds = uiRounds.load(std::memory_order_acquire);
    stop.store(true, std::memory_order_release);
    ui.join();

    check(after.allocs == before.allocs && after.frees == before.frees,
          "VST3 real-time: 8000 process calls with live parameter moves, notes, bypass and "
          "wet/dry changes -- zero heap allocations and zero frees on the audio thread",
          "allocs " + std::to_string(after.allocs - before.allocs) + ", frees " +
              std::to_string(after.frees - before.frees) + ", UI rounds meanwhile " +
              std::to_string(rounds));

    // After the storm the plugin still answers exactly.
    gain->setBypassed(false);
    gain->setWetMix(1.0f);
    gain->setParameter(fx::kGainParam, 0.5);
    run(*gain, noise(kBlock, 5));
    const Stereo probe = noise(kBlock * 2, 6);
    const Stereo settled = run(*gain, probe);
    bool exact = true;
    for (std::size_t i = static_cast<std::size_t>(fx::kGainLatency); i < probe.l.size(); ++i)
        exact = exact && settled.l[i] == probe.l[i - static_cast<std::size_t>(fx::kGainLatency)];
    check(exact, "VST3 real-time: after the stress the plugin's output is exact again");
}

// ---- Insert chain ---------------------------------------------------------

void gate_InsertChain(const ScanReport& scan) {
    const PluginDescription* gainDesc = scan.findByName(fx::kGainName);
    const PluginDescription* latDesc  = scan.findByName(fx::kGainLatencyName);
    if (gainDesc == nullptr || latDesc == nullptr) {
        check(false, "VST3 chain: fixtures available");
        return;
    }
    const int live0 = Vst3Plugin::liveInstanceCount();
    const Stereo in = noise(kBlock * 3, 55);
    const TransportInfo transport;
    std::string error;

    auto runChain = [&](InsertChain& chain) {
        Stereo buf = in;
        for (int pos = 0; pos < buf.frames(); pos += kBlock)
            chain.process(buf.l.data() + pos, buf.r.data() + pos, kBlock, transport);
        return buf;
    };

    {
        InsertChain chain;
        check(chain.setProcessSetup({static_cast<double>(kSr), kBlock, false}, error) &&
                  InsertChain::kSlotCount == 6 && chain.occupiedCount() == 0,
              "VST3 chain: six insert slots, all empty to start with");

        Stereo out = in;
        const AllocCounts a0 = threadAllocCounts();
        chain.process(out.l.data(), out.r.data(), out.frames(), transport);
        const AllocCounts a1 = threadAllocCounts();
        check(bitExact(out.l, in.l) && bitExact(out.r, in.r) && a1.allocs == a0.allocs &&
                  a1.frees == a0.frees,
              "VST3 chain: an empty chain returns the input bit for bit and touches no memory");

        const bool l0 = chain.load(0, gainDesc->modulePath, gainDesc->classUid, error);
        const bool l3 = chain.load(3, gainDesc->modulePath, gainDesc->classUid, error);
        check(l0 && l3 && chain.occupiedCount() == 2 && chain.occupied(0) && !chain.occupied(1) &&
                  chain.occupied(3) && Vst3Plugin::liveInstanceCount() == live0 + 2,
              "VST3 chain: plugins load into chosen slots", error);
        chain.plugin(0)->setParameter(fx::kGainParam, 0.8);    // x1.6
        chain.plugin(3)->setParameter(fx::kGainParam, 0.25);   // x0.5
        out = runChain(chain);
        check(bitExact(out.l, scaled(scaled(in.l, 1.6f), 0.5f)) &&
                  bitExact(out.r, scaled(scaled(in.r, 1.6f), 0.5f)),
              "VST3 chain: two gain plugins in series multiply (x1.6 then x0.5), exactly");

        // Drag slot 0 down to slot 4: 3 moves up to 2, the dragged one lands on 4.
        Vst3Plugin* const first  = chain.plugin(0);
        Vst3Plugin* const second = chain.plugin(3);
        const bool moved = chain.move(0, 4);
        out = runChain(chain);
        check(moved && chain.plugin(4) == first && chain.plugin(2) == second && !chain.occupied(0) &&
                  !chain.occupied(3) && chain.occupiedCount() == 2 &&
                  bitExact(out.l, scaled(scaled(in.l, 0.5f), 1.6f)),
              "VST3 chain: drag-reorder moves the plugin and audio follows the new order");
        chain.move(4, 0);
        check(chain.plugin(0) == first && chain.plugin(3) == second,
              "VST3 chain: dragging back restores the original order");

        // Per-slot bypass and wet/dry.
        chain.setBypassed(0, true);
        runChain(chain);                       // one-block fade
        out = runChain(chain);
        check(chain.bypassed(0) && !chain.bypassed(3) && bitExact(out.l, scaled(in.l, 0.5f)),
              "VST3 chain: bypassing one slot leaves only the other plugin's effect");
        chain.setBypassed(3, true);
        runChain(chain);
        out = runChain(chain);
        check(bitExact(out.l, in.l) && bitExact(out.r, in.r),
              "VST3 chain: with every slot bypassed the chain returns the input bit for bit");
        chain.setBypassed(0, false);
        chain.setBypassed(3, false);
        chain.setWetMix(3, 0.5f);
        runChain(chain);
        out = runChain(chain);
        std::vector<float> want(in.l.size());
        for (std::size_t i = 0; i < want.size(); ++i) {
            const float a   = in.l[i] * 1.6f;
            const float wet = a * 0.5f;
            want[i] = a * 0.5f + wet * 0.5f;
        }
        check(chain.wetMix(3) == 0.5f && bitExact(out.l, want),
              "VST3 chain: per-slot wet/dry at 50% is the exact midpoint");
        chain.setWetMix(3, 1.0f);

        // Latency adds up.
        const bool l5 = chain.load(5, latDesc->modulePath, latDesc->classUid, error);
        check(l5 && chain.latencySamples() == fx::kGainLatency,
              "VST3 chain: reports the summed latency of its plugins",
              std::to_string(chain.latencySamples()) + " samples");

        // Replace and remove: instances are destroyed, not leaked.
        const bool replaced = chain.load(0, gainDesc->modulePath, gainDesc->classUid, error);
        check(replaced && chain.plugin(0) != first && Vst3Plugin::liveInstanceCount() == live0 + 3 &&
                  chain.pendingRemovals() == 0,
              "VST3 chain: loading into an occupied slot destroys the plugin it replaces");
        chain.remove(5);
        check(!chain.occupied(5) && Vst3Plugin::liveInstanceCount() == live0 + 2,
              "VST3 chain: removing a plugin destroys it");
        check(!chain.load(1, workDir() / "Missing.vst3", gainDesc->classUid, error) &&
                  !chain.occupied(1) && !error.empty() && !chain.load(9, gainDesc->modulePath,
                                                                      gainDesc->classUid, error),
              "VST3 chain: a failed load leaves the slot empty and says why", error);
    }
    check(Vst3Plugin::liveInstanceCount() == live0,
          "VST3 chain: destroying the chain destroys its remaining plugins");
}

// The UI thread loads, reorders, bypasses and removes plugins flat out
// while another thread processes audio continuously. Run under
// ThreadSanitizer and ASan in CI.
void gate_InsertChainLive(const ScanReport& scan) {
    const PluginDescription* gainDesc = scan.findByName(fx::kGainName);
    if (gainDesc == nullptr) {
        check(false, "VST3 chain live: fixture available");
        return;
    }
    const int live0 = Vst3Plugin::liveInstanceCount();
    std::string error;
    const ProcessSetup setup{static_cast<double>(kSr), kBlock, false};
    // Keeps the plugin binary loaded for the whole test.
    auto anchor = Vst3Plugin::create(gainDesc->modulePath, gainDesc->classUid, setup, error);

    InsertChain chain;
    chain.setProcessSetup(setup, error);

    const Stereo in = noise(kBlock, 91);
    std::atomic<bool>          stop{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<bool>          sane{true};
    AllocCounts                audioHeap{};

    std::thread audio([&]() {
        Stereo buf(kBlock);
        TransportInfo transport;
        transport.playing = true;
        const AllocCounts before = threadAllocCounts();
        std::uint64_t n = 0;
        while (!stop.load(std::memory_order_acquire)) {
            std::memcpy(buf.l.data(), in.l.data(), sizeof(float) * kBlock);
            std::memcpy(buf.r.data(), in.r.data(), sizeof(float) * kBlock);
            transport.samplePosition = static_cast<std::int64_t>(n) * kBlock;
            chain.process(buf.l.data(), buf.r.data(), kBlock, transport);
            // Every plugin here has gain <= 1 and wet/dry only blends, so no
            // output sample may ever be louder than its input sample.
            for (int i = 0; i < kBlock; ++i) {
                const std::size_t k = static_cast<std::size_t>(i);
                if (!(std::fabs(buf.l[k]) <= std::fabs(in.l[k]) + 1e-6f) ||
                    !(std::fabs(buf.r[k]) <= std::fabs(in.r[k]) + 1e-6f))
                    sane.store(false, std::memory_order_relaxed);
            }
            blocks.store(++n, std::memory_order_release);
        }
        const AllocCounts after = threadAllocCounts();
        audioHeap.allocs = after.allocs - before.allocs;
        audioHeap.frees  = after.frees - before.frees;
    });

    constexpr int kEdits = 600;
    int  loads = 0, removes = 0, movesDone = 0;
    bool interleaved = waitFor(blocks, 1);
    std::uint32_t rng = 2463534242u;
    auto pick = [&rng](std::uint32_t n) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        return static_cast<int>(rng % n);
    };
    for (int edit = 0; edit < kEdits && interleaved; ++edit) {
        const int slot = pick(InsertChain::kSlotCount);
        switch (pick(6)) {
            case 0:
            case 1:
                if (chain.load(slot, gainDesc->modulePath, gainDesc->classUid, error)) {
                    chain.plugin(slot)->setParameter(fx::kGainParam,
                                                    static_cast<double>(pick(51)) / 100.0);
                    ++loads;
                }
                break;
            case 2:
                if (chain.move(slot, pick(InsertChain::kSlotCount))) ++movesDone;
                break;
            case 3:
                chain.setBypassed(slot, pick(2) == 0);
                chain.setWetMix(slot, static_cast<float>(pick(11)) / 10.0f);
                break;
            case 4:
                if (chain.occupied(slot)) {
                    chain.remove(slot);
                    ++removes;
                }
                break;
            default:
                if (chain.occupied(slot))
                    chain.plugin(slot)->setParameter(fx::kGainParam,
                                                    static_cast<double>(pick(51)) / 100.0);
                break;
        }
        chain.idle();
        // Make sure audio really ran between edits.
        if (edit % 4 == 0) interleaved = waitFor(blocks, blocks.load(std::memory_order_acquire) + 1);
    }

    // Settle on a known line-up while audio is still running.
    chain.clear();
    chain.load(1, gainDesc->modulePath, gainDesc->classUid, error);
    chain.load(4, gainDesc->modulePath, gainDesc->classUid, error);
    chain.plugin(1)->setParameter(fx::kGainParam, 0.25);
    chain.plugin(4)->setParameter(fx::kGainParam, 0.25);
    interleaved = interleaved && waitFor(blocks, blocks.load(std::memory_order_acquire) + 3);
    chain.idle();
    interleaved = interleaved && waitFor(blocks, blocks.load(std::memory_order_acquire) + 2);
    chain.idle();
    const std::size_t pending = chain.pendingRemovals();
    const int liveWhileRunning = Vst3Plugin::liveInstanceCount();

    stop.store(true, std::memory_order_release);
    audio.join();

    check(interleaved && loads > 100 && removes > 30 && movesDone > 50,
          "VST3 chain live: UI thread edited the chain hundreds of times while audio was processing",
          std::to_string(loads) + " loads, " + std::to_string(removes) + " removes, " +
              std::to_string(movesDone) + " moves, " +
              std::to_string(blocks.load()) + " audio blocks");
    check(sane.load(), "VST3 chain live: audio stayed valid through every edit (never louder than its input)");
    check(audioHeap.allocs == 0 && audioHeap.frees == 0,
          "VST3 chain live: the audio thread never allocated or freed -- no plugin was created "
          "or destroyed on it",
          "allocs " + std::to_string(audioHeap.allocs) + ", frees " + std::to_string(audioHeap.frees));
    check(pending == 0 && liveWhileRunning == live0 + 3,
          "VST3 chain live: every removed plugin was destroyed on the UI thread once audio let go",
          "alive " + std::to_string(liveWhileRunning - live0) + " (2 in chain + 1 held by the test), "
              "waiting " + std::to_string(pending));

    Stereo buf = in;
    const TransportInfo transport;
    chain.process(buf.l.data(), buf.r.data(), kBlock, transport);
    check(bitExact(buf.l, scaled(scaled(in.l, 0.5f), 0.5f)),
          "VST3 chain live: afterwards the chain's output is exact again (x0.5 then x0.5)");

    chain.clear();
    anchor.reset();
    check(Vst3Plugin::liveInstanceCount() == live0 && chain.pendingRemovals() == 0,
          "VST3 chain live: nothing left alive at the end",
          "alive " + std::to_string(Vst3Plugin::liveInstanceCount() - live0));
}

// A real VST3 effect loaded into the engine's MASTER insert rack must
// actually process the master bus -- otherwise "loads a plugin" is theatre.
void gate_MasterRackInEngine(const ScanReport& scan) {
    const PluginDescription* gain = scan.findByName(fx::kGainName);
    if (!gain) { check(false, "VST3 master rack: gain fixture missing"); return; }

    // A quiet 220 Hz sine on one track (0.3) -- well under the limiter, so
    // the plugin's gain shows through cleanly.
    auto makeGlue = [&]() {
        auto g = std::make_unique<hem::ui::EngineGlue>(static_cast<double>(kSr));
        auto edit = g->editBeatPattern();
        for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
            for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps) st.on = false;
        return g;
    };
    auto addSine = [&](hem::ui::EngineGlue& g) {
        auto src = std::make_shared<hem::SourceBuffer>();
        src->sampleRate = kSr; src->numChannels = 1;
        src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(kSr), 0.0f));
        for (int i = 0; i < kSr; ++i)
            src->channels[0][static_cast<std::size_t>(i)] = static_cast<float>(
                0.3 * std::sin(2.0 * 3.14159265358979 * 220.0 * i / kSr));
        hem::ClipPlacement pl; pl.lengthSamples = kSr;
        g.timeline().addClipToTrack(g.timeline().addTrack("S"), src, pl);
    };

    auto peakOf = [&](hem::ui::EngineGlue& g) {
        hem::ui::ParamBus bus;
        hem::audio::AudioIo io(kSr, 512, g, bus);
        g.transport().setState(hem::Transport::State::Stopped);
        g.transport().setPositionSamples(0);
        bus.fire(hem::ui::ParamId::TransportPlay);
        g.sync(bus);
        std::vector<float> out(static_cast<std::size_t>(kSr) * 2);
        io.process(nullptr, out.data(), kSr);
        float p = 0.0f;
        for (std::size_t i = 2 * 5000; i < out.size(); ++i) p = std::max(p, std::fabs(out[i]));
        return p;
    };

    // No plugin: the dry peak.
    auto dry = makeGlue(); addSine(*dry);
    const float dryPeak = peakOf(*dry);

    // Gain fixture in master slot 1 at the default 0.25 => 0.5x.
    auto wet = makeGlue(); addSine(*wet);
    std::string err;
    const bool loaded = wet->masterInserts().load(0, gain->modulePath, gain->classUid, err);
    const float halfPeak = peakOf(*wet);

    // Push the same plugin's gain to 0.5 => 1.0x (unity): back to dry.
    if (auto* p = wet->masterInserts().plugin(0)) p->setParameter(fx::kGainParam, 0.5);
    const float unityPeak = peakOf(*wet);

    check(loaded && dryPeak > 0.2f &&
          std::fabs(halfPeak / dryPeak - 0.5f) < 0.02f,
          "VST3 master rack: a real plugin in the master inserts halves the engine output at 0.5x",
          "dry=" + std::to_string(dryPeak) + " wet=" + std::to_string(halfPeak));
    check(std::fabs(unityPeak / dryPeak - 1.0f) < 0.02f,
          "VST3 master rack: turning the plugin's gain to unity restores the dry level",
          "unity=" + std::to_string(unityPeak) + " dry=" + std::to_string(dryPeak));

    // Bypassing the slot is bit-for-bit the dry mix again.
    wet->masterInserts().setBypassed(0, true);
    if (auto* p = wet->masterInserts().plugin(0)) p->setParameter(fx::kGainParam, 0.25);
    const float bypPeak = peakOf(*wet);
    check(std::fabs(bypPeak / dryPeak - 1.0f) < 0.02f,
          "VST3 master rack: bypassing the master slot returns the dry mix",
          "bypassed=" + std::to_string(bypPeak) + " dry=" + std::to_string(dryPeak));
}

// A real VST3 effect loaded into a per-CHANNEL insert rack must process
// only that channel -- not the master, not a neighbouring channel.
void gate_PerChannelInsertInEngine(const ScanReport& scan) {
    const PluginDescription* gain = scan.findByName(fx::kGainName);
    if (!gain) { check(false, "VST3 per-channel insert: gain fixture missing"); return; }

    auto makeGlue = [&]() {
        auto g = std::make_unique<hem::ui::EngineGlue>(static_cast<double>(kSr));
        auto edit = g->editBeatPattern();
        for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
            for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps) st.on = false;
        return g;
    };
    auto addSineAt = [&](hem::ui::EngineGlue& g, double freq) {
        auto src = std::make_shared<hem::SourceBuffer>();
        src->sampleRate = kSr; src->numChannels = 1;
        src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(kSr), 0.0f));
        for (int i = 0; i < kSr; ++i)
            src->channels[0][static_cast<std::size_t>(i)] = static_cast<float>(
                0.3 * std::sin(2.0 * 3.14159265358979 * freq * i / kSr));
        hem::ClipPlacement pl; pl.lengthSamples = kSr;
        g.timeline().addClipToTrack(g.timeline().addTrack("S"), src, pl);
    };
    auto peakOf = [&](hem::ui::EngineGlue& g) {
        hem::ui::ParamBus bus;
        hem::audio::AudioIo io(kSr, 512, g, bus);
        g.transport().setState(hem::Transport::State::Stopped);
        g.transport().setPositionSamples(0);
        bus.fire(hem::ui::ParamId::TransportPlay);
        g.sync(bus);
        std::vector<float> out(static_cast<std::size_t>(kSr) * 2);
        io.process(nullptr, out.data(), kSr);
        float p = 0.0f;
        for (std::size_t i = 2 * 5000; i < out.size(); ++i) p = std::max(p, std::fabs(out[i]));
        return p;
    };

    // One channel, one clip: the insert on channel 0 halves it at 0.25.
    auto dry = makeGlue(); addSineAt(*dry, 220.0);
    const float dryPeak = peakOf(*dry);

    auto wet = makeGlue(); addSineAt(*wet, 220.0);
    std::string err;
    const bool loaded = wet->channelInserts(0).load(0, gain->modulePath, gain->classUid, err);
    const float halfPeak = peakOf(*wet);

    check(loaded && dryPeak > 0.2f && std::fabs(halfPeak / dryPeak - 0.5f) < 0.02f,
          "VST3 per-channel insert: a plugin on channel 0 halves that channel at 0.5x",
          "dry=" + std::to_string(dryPeak) + " wet=" + std::to_string(halfPeak));

    // Two channels: loading the insert on channel 1 must NOT change channel
    // 0. Measure channel 0 alone (channel 1 muted) with and without the
    // channel-1 insert present.
    auto twoA = makeGlue(); addSineAt(*twoA, 220.0); addSineAt(*twoA, 220.0);
    auto twoB = makeGlue(); addSineAt(*twoB, 220.0); addSineAt(*twoB, 220.0);
    std::string err2;
    twoB->channelInserts(1).load(0, gain->modulePath, gain->classUid, err2);

    auto ch0Only = [&](hem::ui::EngineGlue& g) {
        hem::ui::ParamBus bus;
        hem::audio::AudioIo io(kSr, 512, g, bus);
        g.transport().setState(hem::Transport::State::Stopped);
        g.transport().setPositionSamples(0);
        bus.set(static_cast<hem::ui::ParamId>(mixerParam(1, hem::ui::MixerField::Mute)), 1.0f);
        bus.fire(hem::ui::ParamId::TransportPlay);
        g.sync(bus);
        std::vector<float> out(static_cast<std::size_t>(kSr) * 2);
        io.process(nullptr, out.data(), kSr);
        float p = 0.0f;
        for (std::size_t i = 2 * 5000; i < out.size(); ++i) p = std::max(p, std::fabs(out[i]));
        return p;
    };
    const float ch0NoInsert   = ch0Only(*twoA);
    const float ch0WithInsert = ch0Only(*twoB);
    check(ch0NoInsert > 0.2f && std::fabs(ch0WithInsert / ch0NoInsert - 1.0f) < 0.02f,
          "VST3 per-channel insert: a plugin on channel 1 does not touch channel 0",
          "ch0=" + std::to_string(ch0NoInsert) + " ch0(+ch1 insert)=" + std::to_string(ch0WithInsert));
}

} // namespace

// The Track Inspector slot buttons, end to end: click an empty slot, a
// plugin is chosen (headless: $HEM_VST3_PICK), it processes that track,
// SAVE + OPEN brings it back with its settings, emptying the slot removes it.
void gate_TrackSlotButtons(const ScanReport& scan) {
    const PluginDescription* gain = scan.findByName(fx::kGainName);
    if (!gain) { check(false, "VST3 slot buttons: gain fixture missing"); return; }
#ifdef _WIN32
    _putenv_s("HEM_VST3_PICK", gain->modulePath.string().c_str());
#else
    setenv("HEM_VST3_PICK", gain->modulePath.string().c_str(), 1);
#endif
    const std::string dir = (workDir() / "slot_project").string();
    std::error_code ec; fs::remove_all(dir, ec); fs::create_directories(dir, ec);

    hem::ui::ParamBus bus;
    auto glue = std::make_unique<hem::ui::EngineGlue>(static_cast<double>(kSr));
    { auto e = glue->editBeatPattern(); for (int l = 0; l < hem::midi::kDrumLanes; ++l)
        for (auto& st : e->row(static_cast<hem::midi::DrumLane>(l)).steps) st.on = false; }
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate = kSr; src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(kSr), 0.0f));
    for (int i = 0; i < kSr; ++i)
        src->channels[0][static_cast<std::size_t>(i)] = static_cast<float>(0.3 * std::sin(2.0 * 3.14159265358979 * 220.0 * i / kSr));
    hem::ClipPlacement pl; pl.lengthSamples = kSr;
    glue->timeline().addClipToTrack(glue->timeline().addTrack("S"), src, pl);
    auto peak = [&]() {
        hem::audio::AudioIo io(kSr, 512, *glue, bus);
        glue->transport().setState(hem::Transport::State::Stopped);
        glue->transport().setPositionSamples(0);
        bus.fire(hem::ui::ParamId::TransportPlay);
        glue->sync(bus);
        std::vector<float> out(static_cast<std::size_t>(kSr) * 2);
        io.process(nullptr, out.data(), kSr);
        float p = 0.0f;
        for (std::size_t i = 2 * 5000; i < out.size(); ++i) p = std::max(p, std::fabs(out[i]));
        bus.fire(hem::ui::ParamId::TransportStop); glue->sync(bus);
        return p;
    };
    const float dry = peak();
    bus.fire(hem::ui::ParamId::Track_Vst3Slot2);                 // track 1, slot 2
    const std::string st = hem::project::dispatchFileCommands(*glue, bus, dir);
    const bool inSlot = glue->channelInserts(0).plugin(1) != nullptr;
    const float wet = peak();
    check(inSlot && std::fabs(wet / dry - 0.5f) < 0.02f,
          "VST3 slot button: clicking an empty slot loads a plugin that processes that track", st);

    bus.fire(hem::ui::ParamId::FileSave);
    hem::project::dispatchFileCommands(*glue, bus, dir);
    hem::project::clearPluginSlots(*glue);
    const float cleared = peak();
    bus.fire(hem::ui::ParamId::FileOpen);
    const std::string opened = hem::project::dispatchFileCommands(*glue, bus, dir);
    const bool back = glue->channelInserts(0).plugin(1) != nullptr;
    const float reopened = peak();
    check(std::fabs(cleared / dry - 1.0f) < 0.02f && back && std::fabs(reopened / dry - 0.5f) < 0.02f,
          "VST3 slots: SAVE + OPEN puts the plugin back in the same track and slot", opened);

    const std::string rm = hem::project::removePluginFromSlot(*glue, 0, 1);
    check(glue->channelInserts(0).plugin(1) == nullptr && std::fabs(peak() / dry - 1.0f) < 0.02f,
          "VST3 slots: emptying a slot (right-click) takes the plugin out", rm);
#ifdef _WIN32
    _putenv_s("HEM_VST3_PICK", "");
#else
    unsetenv("HEM_VST3_PICK");
#endif
}

void runVst3Gates() {
    const ScanReport scan = gate_Scanner();
    gate_ScanHangTimeout();
    gate_LoadErrors(scan);
    gate_GainEffect(scan);
    gate_LatencyAndMono(scan);
    gate_State(scan);
    gate_Synth(scan);
    gate_RealtimeSafety(scan);
    gate_InsertChain(scan);
    gate_InsertChainLive(scan);
    gate_MasterRackInEngine(scan);
    gate_PerChannelInsertInEngine(scan);
    gate_TrackSlotButtons(scan);
}

} // namespace hem::test
