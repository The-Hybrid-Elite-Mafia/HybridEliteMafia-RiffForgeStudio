// =============================================================================
// RiffForge Studio — control & engine harness
//
// One self-contained test program. It links against the real RiffForge engine
// (hem_core) and drives it exactly the way the app does every frame:
//     ParamBus (the knobs)  ->  EngineGlue::sync()  ->  dispatchFileCommands()
//     ->  AudioIo::processBlock()  (the real audio callback)
// No sound card, no window. Everything is measured, nothing is assumed.
//
// Version 2 (Dec 10 2026, Steven's call to retire ASIO; harness bugs fixed):
//   * clicks go through the app's own mouse code (hem::ui::ControlInput),
//     pressed at the centre of the control; piano keys are held down for
//     the whole render, the way they are played. v1 copied the app's OLD
//     click rule (flip + fire), which could not switch a lit pad off.
//   * knobs / faders are swept across their real range (paramSpec min..max).
//     v1 swept raw 0..1, outside e.g. Swing's 0.50..0.75 range.
//   * a control that changes nothing on its own is measured once more with
//     one keyboard key held (C4): pitch wheel, chord mode, synth knobs only
//     act on a sounding note. Passing that way reads WORKS-WHEN key held.
//   * ASIO is no longer required (Steven uses a class-compliant USB sound
//     card through WASAPI); the driver list is still reported.
//   Pass/fail rules, thresholds and the sound comparison are unchanged.
//
// Version 2.1 (Dec 10 2026, after the engine work that wired the dead controls):
//   * per-control CONTEXT (written into each control's note): a control that
//     acts on something is measured with that something present -- notes in
//     the piano roll, a one-note forger layer, a loose riff on track 1 for the
//     Riff Lab, a song from a stand-in ACE-Step server (tests/FakeAceServer.hpp,
//     documented ACE-Step 1.5 API shapes), recording with a sound-card note,
//     a saved project to OPEN, a WAV to IMPORT. Radio buttons that are already
//     selected are measured from another choice.
//   * keys pressed AFTER the control (C#4, then F#4 legato, then released),
//     for controls that shape the next note (octave, chord, glide, release).
//   * tap tempo is tapped twice, 0.5 s apart (one tap cannot set a tempo).
//   * background work (Riff Lab render, forger build, ACE jobs) is waited for.
//   * the "what changed" check also sees loop, clips, ACE request/results,
//     piano-roll notes, forger layers, plug-ins and bank routing.
//   * a stepped control with exactly 2 positions that sounds different in
//     both counts as WORKS (a switch can only make 2 sounds).
//   * VST3 slot buttons pick the HemTestGain test effect (HEM_VST3_PICK).
//   Thresholds and the sound comparison are still unchanged.
//
// What it checks:
//   1. CONTROLS  Every control in the real ControlManifest (unique ParamIds).
//                Knobs / faders / sliders are swept 0, .25, .5, .75, 1 (or
//                0.5x..2x of the default when the default is above 1, like
//                BPM). Buttons / toggles / pads are clicked the way the app
//                clicks them. Sound is compared in STEREO against a baseline
//                render, sample by sample.
//                  LIVE         the sound follows the control through 3+ states
//                  SWITCH-ONLY  a knob/fader whose sound only has 2 states
//                  WORKS        a button that did something (sound, transport,
//                               file, tag) — what it did is listed
//                  NO EFFECT    moved / clicked it, nothing changed anywhere
//                  FREEZES      the engine never came back (app would hang)
//                  CRASHES      the engine process died
//                  METER        display only, not a control
//                Each control runs in its own child process with a time limit,
//                so one freeze or crash cannot stop the rest of the test.
//   2. BOUNCE    Presses the real BOUNCE MASTER and EXPORT STEMS buttons with a
//                12-second clip on the timeline and measures the file lengths.
//   3. AUDIO     Memory grabs (heap allocations) inside processBlock, lock calls
//      THREAD    (Linux build only), and time per block at 48 kHz and 96 kHz.
//   4. LEVELS    Default-load peak, NaN/Inf check, and a hot-signal test that
//                counts samples hard-clipped at 0 dBFS (no limiter = clipping).
//   5. CRASH     A child process plays audio on a real second thread while the
//                main thread hammers IMPORT. Crash or freeze = FAIL. Build with
//                -fsanitize=thread (Linux/clang/gcc) to see the races themselves.
//   6. AUDIO     Lists the audio drivers the bundled audio library can open
//      DRIVERS   (looks for ASIO).
//
// Usage:
//   riffforge_harness [--out <dir>] [--seconds <render seconds, default 2>]
// Writes <dir>/report.txt (plain English) and <dir>/controls.tsv (every
// control, every measurement). Exit code 0 = no FAIL, 1 = at least one FAIL.
//
// Build (CMake, added next to forge_verification):
//   add_executable(riffforge_harness tests/riffforge_harness.cpp)
//   target_link_libraries(riffforge_harness PRIVATE hem_core)
// =============================================================================

#include "audio/AudioIo.hpp"
#include "daw/Timeline.hpp"
#include "daw/Transport.hpp"
#include "project/BounceEngine.hpp"
#include "project/ProjectCommands.hpp"
#include "project/WavIo.hpp"
#include "ui/ControlInput.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "ui/PianoRollView.hpp"
#include "midi/PatternForge.hpp"
#include "FakeAceServer.hpp"

#if defined(HEM_HAS_MINIAUDIO)
#  include "miniaudio.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <new>
#if defined(_WIN32)
#  include <malloc.h>
#endif
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#  include <dlfcn.h>
#  include <pthread.h>
#endif
#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <csignal>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace fs = std::filesystem;
using hem::ui::ParamId;
using hem::ui::SpriteKind;

// -----------------------------------------------------------------------------
// Heap-allocation counter. Counts every operator new made on a thread while
// that thread has g_countAllocs switched on. Used to prove (or disprove) that
// the audio callback never grabs memory.
// -----------------------------------------------------------------------------
namespace {
thread_local bool        g_countAllocs = false;
std::atomic<std::int64_t> g_allocCount{0};
thread_local bool        g_countLocks = false;
std::atomic<std::int64_t> g_lockCount{0};

void* countedAlloc(std::size_t n) {
    if (g_countAllocs) g_allocCount.fetch_add(1, std::memory_order_relaxed);
    if (n == 0) n = 1;
    if (void* p = std::malloc(n)) return p;
    throw std::bad_alloc{};
}
void* countedAllocAligned(std::size_t n, std::size_t al) {
    if (g_countAllocs) g_allocCount.fetch_add(1, std::memory_order_relaxed);
    if (n == 0) n = 1;
#if defined(_WIN32)
    if (void* p = _aligned_malloc(n, al)) return p;
#else
    n = (n + al - 1) / al * al;
    if (void* p = std::aligned_alloc(al, n)) return p;
#endif
    throw std::bad_alloc{};
}
void freeAligned(void* p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}
} // namespace

void* operator new(std::size_t n) { return countedAlloc(n); }
void* operator new[](std::size_t n) { return countedAlloc(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    try { return countedAlloc(n); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    try { return countedAlloc(n); } catch (...) { return nullptr; }
}
void* operator new(std::size_t n, std::align_val_t a) { return countedAllocAligned(n, static_cast<std::size_t>(a)); }
void* operator new[](std::size_t n, std::align_val_t a) { return countedAllocAligned(n, static_cast<std::size_t>(a)); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { freeAligned(p); }
void operator delete[](void* p, std::align_val_t) noexcept { freeAligned(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { freeAligned(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { freeAligned(p); }

// -----------------------------------------------------------------------------
// Lock counter (Linux only): std::mutex goes through pthread_mutex_lock, which
// this program overrides and forwards to the real one. Windows std::mutex uses
// SRW locks that cannot be intercepted this way, so there it is not measured.
// -----------------------------------------------------------------------------
#if defined(__linux__)
extern "C" int pthread_mutex_lock(pthread_mutex_t* m) {
    using Fn = int (*)(pthread_mutex_t*);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "pthread_mutex_lock"));
    if (g_countLocks) g_lockCount.fetch_add(1, std::memory_order_relaxed);
    return real(m);
}
static constexpr bool kLocksMeasured = true;
#else
static constexpr bool kLocksMeasured = false;
#endif

namespace {

constexpr double      kSr    = 48000.0;
constexpr std::size_t kBlock = 512;

// -----------------------------------------------------------------------------
// Small helpers
// -----------------------------------------------------------------------------
struct Stereo {
    std::vector<float> l, r;
    std::size_t frames() const { return l.size(); }
};

double rmsOf(const Stereo& s) {
    double e = 0.0;
    for (std::size_t i = 0; i < s.frames(); ++i)
        e += double(s.l[i]) * double(s.l[i]) + double(s.r[i]) * double(s.r[i]);
    return std::sqrt(e / (2.0 * double(std::max<std::size_t>(1, s.frames()))));
}

// Difference between two renders in dB below the reference level.
// -200 means bit-identical.
double diffDb(const Stereo& a, const Stereo& ref) {
    const std::size_t n = std::min(a.frames(), ref.frames());
    double e = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double dl = double(a.l[i]) - double(ref.l[i]);
        const double dr = double(a.r[i]) - double(ref.r[i]);
        e += dl * dl + dr * dr;
    }
    if (n == 0 || e <= 0.0) return -200.0;
    const double diffRms = std::sqrt(e / (2.0 * double(n)));
    const double refRms  = std::max(rmsOf(ref), 1e-5);   // floor at -100 dBFS
    return 20.0 * std::log10(diffRms / refRms);
}

std::string fmt1(double v) { char b[32]; std::snprintf(b, sizeof b, "%.1f", v); return b; }
std::string fmt2(double v) { char b[32]; std::snprintf(b, sizeof b, "%.2f", v); return b; }
double toDb(double lin) { return 20.0 * std::log10(std::max(lin, 1e-12)); }

const char* tabName(hem::ui::Tab t) {
    switch (t) {
        case hem::ui::Tab::ArrangeRiffLab:  return "Arrange";
        case hem::ui::Tab::ConsoleMixer:    return "Mixer";
        case hem::ui::Tab::InstrumentForge: return "Instrument";
        case hem::ui::Tab::BeatPianoRoll:   return "Beat";
        case hem::ui::Tab::AceStepStudio:   return "ACE-Step";
    }
    return "?";
}

enum class Kind { Continuous, Button, Meter };

Kind kindOf(SpriteKind s) {
    switch (s) {
        case SpriteKind::KnobCap: case SpriteKind::KnobRingCyan:
        case SpriteKind::KnobRingAmber: case SpriteKind::KnobRingGreen:
        case SpriteKind::FaderCapVert: case SpriteKind::FaderTrackVert:
        case SpriteKind::SliderCapHoriz: case SpriteKind::SliderTrackH:
        case SpriteKind::TransientMark: case SpriteKind::PitchBlob:
            return Kind::Continuous;
        case SpriteKind::LedLadderSeg: case SpriteKind::VuNeedle:
            return Kind::Meter;
        default:
            return Kind::Button;
    }
}

const char* kindName(Kind k) {
    switch (k) {
        case Kind::Continuous: return "knob/fader";
        case Kind::Button:     return "button";
        case Kind::Meter:      return "meter";
    }
    return "?";
}

// 12-second stereo test clip: a plucked-guitar-like tone that is different on
// the left and right so pan / width / polarity changes are visible. Scaled so
// its loudest sample sits exactly at `peakDb` dBFS.
hem::project::WavBuffer makeTestClip(double seconds, double peakDb) {
    hem::project::WavBuffer w;
    w.sampleRate  = int(kSr);
    w.numChannels = 2;
    const std::size_t n = std::size_t(seconds * kSr);
    w.channels.assign(2, std::vector<float>(n, 0.0f));
    const double pi = 3.14159265358979323846;
    for (std::size_t i = 0; i < n; ++i) {
        const double t  = double(i) / kSr;
        const double tn = std::fmod(t, 0.5);                 // new note every 0.5 s
        const double env = std::exp(-tn * 6.0);
        const int    note = int(t / 0.5) % 4;
        const double f = 196.0 * std::pow(2.0, (note * 3) / 12.0);
        double l = 0.0, r = 0.0;
        for (int k = 1; k <= 6; ++k) {
            const double a = env / k;
            l += a * std::sin(2 * pi * f * k * t);
            r += a * std::sin(2 * pi * f * k * t * 1.003 + 0.7 * k);
        }
        w.channels[0][i] = float(l);
        w.channels[1][i] = float(r * 0.8);
    }
    float pk = 0.0f;
    for (auto& ch : w.channels) for (float v : ch) pk = std::max(pk, std::fabs(v));
    const float scale = float(std::pow(10.0, peakDb / 20.0)) / std::max(pk, 1e-9f);
    for (auto& ch : w.channels) for (float& v : ch) v *= scale;
    return w;
}

// Everything a single render needs, built fresh each time so one test can
// never leak state into the next.
struct Rig {
    hem::ui::ParamBus                    bus;
    std::unique_ptr<hem::ui::EngineGlue> glue;
    std::unique_ptr<hem::audio::AudioIo> io;
    std::string                          projectDir;

    Rig(double sr, std::size_t block, const std::string& clipPath, const std::string& projDir,
        bool startPlaying = true)
        : glue(std::make_unique<hem::ui::EngineGlue>(sr)),
          projectDir(projDir) {
        std::error_code ec;
        fs::create_directories(projectDir, ec);
        if (!clipPath.empty()) {
            const int t = glue->timeline().addTrack("Test clip");
            glue->timeline().importWav(t, clipPath, 0);
        }
        io = std::make_unique<hem::audio::AudioIo>(sr, block, *glue, bus);
        // Press PLAY the way the app does: fire the trigger, sync.
        if (startPlaying) {
            bus.fire(ParamId::TransportPlay);
            glue->sync(bus);
        }
    }

    // One UI tick + one audio block, in the same order the app runs them.
    std::string tick(float* out, const float* in = nullptr) {
        glue->sync(bus);
        std::string s = hem::project::dispatchFileCommands(*glue, bus, projectDir);
        io->processBlock(in, out);
        return s;
    }
};

// Non-audio state the controls can change: transport, BPM, loop, tracks and
// clips, ACE request and jobs, piano-roll notes, forger layers, plug-ins,
// files written, and which channel/stem the bank-switched controls drive.
// Used so a control that does real non-sound work is credited.
struct StateFingerprint {
    int         transport = 0;
    double      bpm = 0.0;
    bool        loop = false;
    int         tracks = 0;
    int         clips = 0;
    std::string tags;
    std::string aceRequest;
    int         aceReady = 0;
    std::size_t rollNotes = 0;
    int         forgeLayers = 0;
    int         plugins = 0;
    int         routing = 0;
    int         filesInProject = 0;
    bool operator==(const StateFingerprint&) const = default;
};

int routingOf(const hem::ui::ParamBus& bus) {
    // Which parameter the first mixer-strip fader and the first ACE stem row
    // drive right now (the bank buttons change these).
    std::size_t n = 0;
    const auto* m = hem::ui::controlManifest(n);
    int r = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (m[i].name == "Mixer.Ch1.Fader" || m[i].name == "Ace.Stem1.Fader")
            r = r * 4096 + int(hem::ui::resolveParam(m[i], bus));
    }
    return r;
}

StateFingerprint fingerprint(Rig& rig) {
    StateFingerprint f;
    f.transport = int(rig.glue->transport().state());
    f.bpm       = rig.glue->transport().bpm();
    f.loop      = rig.bus.get(ParamId::TransportLoop) >= 0.5f;
    f.tracks    = rig.glue->timeline().numTracks();
    for (int t = 0; t < f.tracks; ++t) f.clips += int(rig.glue->timeline().track(t).clips().size());
    f.tags      = rig.glue->aceTags().toTagsField();
    f.aceRequest = hem::project::aceRequestSummary(*rig.glue, rig.bus);
    for (int i = 0; i < hem::ai::AceJobs::kStems; ++i)
        if (rig.glue->aceJobs().stem(i).state == hem::ai::AceJobs::State::Ready) ++f.aceReady;
    f.rollNotes   = rig.glue->pianoRoll().size();
    f.forgeLayers = rig.glue->forgeBench().layerCount();
    for (int ch = 0; ch < hem::ui::kMixerChannels; ++ch)
        f.plugins += rig.glue->channelInserts(ch).occupiedCount();
    f.routing = routingOf(rig.bus);
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(rig.projectDir, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file()) ++f.filesInProject;
    return f;
}

std::string describeChange(const StateFingerprint& a, const StateFingerprint& b) {
    std::vector<std::string> parts;
    static const char* names[] = {"Stopped", "Playing", "Paused", "Recording"};
    if (a.transport != b.transport)
        parts.push_back(std::string("transport ") + names[a.transport & 3] + " -> " + names[b.transport & 3]);
    if (a.bpm != b.bpm) parts.push_back("BPM " + fmt1(a.bpm) + " -> " + fmt1(b.bpm));
    if (a.loop != b.loop) parts.push_back(std::string("loop ") + (b.loop ? "on" : "off"));
    if (a.tracks != b.tracks) parts.push_back("tracks " + std::to_string(a.tracks) + " -> " + std::to_string(b.tracks));
    if (a.clips != b.clips) parts.push_back("clips " + std::to_string(a.clips) + " -> " + std::to_string(b.clips));
    if (a.tags != b.tags) parts.push_back("ACE tags changed");
    if (a.aceRequest != b.aceRequest && a.tags == b.tags) parts.push_back("ACE request changed");
    if (a.aceReady != b.aceReady) parts.push_back("ACE results " + std::to_string(a.aceReady) + " -> " + std::to_string(b.aceReady));
    if (a.rollNotes != b.rollNotes) parts.push_back("piano-roll notes " + std::to_string(a.rollNotes) + " -> " + std::to_string(b.rollNotes));
    if (a.forgeLayers != b.forgeLayers) parts.push_back("forger layers " + std::to_string(a.forgeLayers) + " -> " + std::to_string(b.forgeLayers));
    if (a.plugins != b.plugins) parts.push_back("plug-ins " + std::to_string(a.plugins) + " -> " + std::to_string(b.plugins));
    if (a.routing != b.routing) parts.push_back("bank switched (the on-screen controls now drive other channels/stems)");
    if (a.filesInProject != b.filesInProject)
        parts.push_back("files written " + std::to_string(b.filesInProject - a.filesInProject));
    std::string s;
    for (std::size_t i = 0; i < parts.size(); ++i) s += (i ? "; " : "") + parts[i];
    return s;
}

struct Action {
    enum class Type { None, Set, Click } type = Type::None;
    ParamId param{};
    float   value = 0.0f;
    // Click: where the app's mouse lands, and whether the button stays down
    // for the whole render (piano keys / gates).
    hem::ui::Tab  tab{};
    hem::ui::Rect rect{};
    bool          hold = false;
    int           repeatAfterMs = 0;   // >0: click again after this much real time (tap tempo)
};

// How a control is measured. Most need nothing; some only act in context:
// a held or newly pressed note, content in the piano roll, a loaded forger
// layer, a song from ACE-Step, a sound-card input while recording.
struct Scenario {
    std::string label;                          // written into the note
    std::function<void(Rig&)> setup;            // applied before baseline AND action
    bool   keyHeld  = false;                    // C4 down for the whole render
    bool   keyAfter = false;                    // C#4 at 0.1 s, then F#4 (legato) at 0.6 s
    bool   inputNote = false;                   // the sound card plays a note (0.2-1.2 s)
    double seconds  = 0.0;                      // 0 = the normal render length
    double keyAfterAt = 0.1;
    std::function<void(Rig&)> afterAction;      // e.g. a click on the piano-roll grid
};

// Context keys.
constexpr int kContextKey = 60;                 // C4 (held)
constexpr int kAfterKey1  = 61, kAfterKey2 = 66; // C#4, F#4 (off the D-minor scale on purpose)

struct RenderResult {
    Stereo           audio;
    StateFingerprint before, after;
    std::string      statusLine;
    bool             finite = true;
    float            peak = 0.0f;
    std::int64_t     clampedSamples = 0;
    bool             triggerConsumed = false;
};

int g_renderCounter = 0;

// Let background work finish the way a user waits a moment: the Riff Lab
// render, the forger build, ACE-Step jobs (then one more frame to import).
std::string settleBackground(Rig& rig) {
    rig.glue->settleRiffLab(rig.bus);
    rig.glue->settleForge(rig.bus);
    rig.glue->aceJobs().settle();
    rig.glue->sync(rig.bus);
    return hem::project::dispatchFileCommands(*rig.glue, rig.bus, rig.projectDir);
}

RenderResult render(const std::string& clipPath, const fs::path& scratch,
                    const Action& act, double seconds, const Scenario& sc = {}) {
    const std::string projDir = (scratch / ("proj_" + std::to_string(g_renderCounter++))).string();
    // PLAY can only show what it does from a stopped transport.
    const bool startPlaying = !(act.type == Action::Type::Click && act.param == ParamId::TransportPlay);
    Rig rig(kSr, kBlock, clipPath, projDir, startPlaying);
    RenderResult r;
    if (sc.setup) { sc.setup(rig); settleBackground(rig); }
    if (sc.keyHeld) {
        rig.bus.set(hem::ui::keyboardKeyParam(kContextKey), 1.0f);
        rig.glue->sync(rig.bus);
    }
    r.before = fingerprint(rig);

    hem::ui::ControlInput input(rig.bus);
    bool pressed = false;
    const double cx = act.rect.x + act.rect.w * 0.5;
    const double cy = act.rect.y + act.rect.h * 0.5;
    if (act.type == Action::Type::Set) {
        rig.bus.set(act.param, act.value);
    } else if (act.type == Action::Type::Click) {
        // The app's own mouse code, pressed at the control's centre.
        pressed = input.press(act.tab, cx, cy) != nullptr;
        if (pressed && !act.hold) input.release();
        if (pressed && act.repeatAfterMs > 0) {
            // A second tap after real time passes (tap tempo needs two).
            rig.glue->sync(rig.bus);
            std::this_thread::sleep_for(std::chrono::milliseconds(act.repeatAfterMs));
            input.press(act.tab, cx, cy);
            input.release();
        }
    }
    if (act.type == Action::Type::None && sc.afterAction) { sc.afterAction(rig); rig.glue->sync(rig.bus); }
    if (act.type != Action::Type::None) {
        rig.glue->sync(rig.bus);
        if (std::string s = hem::project::dispatchFileCommands(*rig.glue, rig.bus, rig.projectDir); !s.empty())
            r.statusLine = s;
        if (sc.afterAction) { sc.afterAction(rig); rig.glue->sync(rig.bus); }
        if (std::string s = settleBackground(rig); !s.empty()) r.statusLine = s;
    }

    const double secs = sc.seconds > 0.0 ? sc.seconds : seconds;
    const std::size_t total = std::size_t(secs * kSr);
    r.audio.l.assign(total, 0.0f);
    r.audio.r.assign(total, 0.0f);
    std::vector<float> out(kBlock * 2, 0.0f), in(kBlock * 2, 0.0f);
    std::size_t done = 0;
    const std::size_t k1 = std::size_t(sc.keyAfterAt * kSr), k2 = std::size_t((sc.keyAfterAt + 0.5) * kSr);
    while (done < total) {
        if (sc.keyAfter) {
            // C#4 down, F#4 down while C#4 is held (legato), C#4 up, F#4 up.
            const std::size_t k1up = k2 + std::size_t(0.05 * kSr), k2up = k2 + std::size_t(0.6 * kSr);
            auto at = [&](std::size_t k) { return done <= k && k < done + kBlock; };
            if (at(k1))   rig.bus.set(hem::ui::keyboardKeyParam(kAfterKey1), 1.0f);
            if (at(k2))   rig.bus.set(hem::ui::keyboardKeyParam(kAfterKey2), 1.0f);
            if (at(k1up)) rig.bus.set(hem::ui::keyboardKeyParam(kAfterKey1), 0.0f);
            if (at(k2up)) rig.bus.set(hem::ui::keyboardKeyParam(kAfterKey2), 0.0f);
        }
        const float* inPtr = nullptr;
        if (sc.inputNote) {
            for (std::size_t i = 0; i < kBlock; ++i) {
                const double t = double(done + i) / kSr - 0.2;
                const double v = (t >= 0.0 && t < 1.0)
                    ? 0.4 * std::exp(-t * 3.0) * std::sin(2.0 * 3.14159265358979 * 220.0 * t) : 0.0;
                in[2 * i] = in[2 * i + 1] = float(v);
            }
            inPtr = in.data();
        }
        std::fill(out.begin(), out.end(), 0.0f);
        std::string s = rig.tick(out.data(), inPtr);
        if (!s.empty()) r.statusLine = s;
        // A REC take lands when the transport leaves REC (as the app does).
        if (auto t = hem::project::commitLiveTake(*rig.glue, rig.bus, rig.io->capture()); !t.empty()) r.statusLine = t;
        if (sc.inputNote) rig.glue->settleForge(rig.bus);
        const std::size_t n = std::min(kBlock, total - done);
        for (std::size_t i = 0; i < n; ++i) {
            const float L = out[2 * i], R = out[2 * i + 1];
            r.audio.l[done + i] = L;
            r.audio.r[done + i] = R;
            if (!std::isfinite(L) || !std::isfinite(R)) { r.finite = false; continue; }
            r.peak = std::max({r.peak, std::fabs(L), std::fabs(R)});
            if (std::fabs(L) >= 0.99999f) ++r.clampedSamples;
            if (std::fabs(R) >= 0.99999f) ++r.clampedSamples;
        }
        done += n;
    }
    if (pressed && act.hold) input.release();
    r.after = fingerprint(rig);
    // Leave REC so a take is committed, then count the clips again (the
    // transport state recorded above is the one the control left).
    if (rig.glue->transport().state() == hem::Transport::State::Recording) {
        rig.bus.fire(ParamId::TransportStop);
        rig.glue->sync(rig.bus);
        hem::project::commitLiveTake(*rig.glue, rig.bus, rig.io->capture());
        r.after.clips = fingerprint(rig).clips;
    }
    if (act.type == Action::Type::Click)
        r.triggerConsumed = pressed;
    return r;
}

// -----------------------------------------------------------------------------
// Run this same program again as a child process, with a time limit, so a
// control that freezes or crashes the engine gets reported instead of taking
// the whole harness down with it.
// -----------------------------------------------------------------------------
struct ChildResult { int exitCode = -1; bool timedOut = false; };

std::string selfPath() {
#if defined(_WIN32)
    char buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameA(nullptr, buf, DWORD(sizeof buf));
    return std::string(buf, n);
#elif defined(__linux__)
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec).string();
#else
    return {};
#endif
}

ChildResult runChild(const std::vector<std::string>& args, double timeoutSec) {
    ChildResult r;
    const std::string exe = selfPath();
#if defined(_WIN32)
    std::string cmd = "\"" + exe + "\"";
    for (auto& a : args) cmd += " \"" + a + "\"";
    STARTUPINFOA si{}; si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::vector<char> line(cmd.begin(), cmd.end()); line.push_back('\0');
    if (!CreateProcessA(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        return r;
    const DWORD w = WaitForSingleObject(pi.hProcess, DWORD(timeoutSec * 1000.0));
    if (w == WAIT_TIMEOUT) {
        r.timedOut = true;
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
    } else {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        r.exitCode = int(code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
#else
    std::vector<std::string> all{exe};
    all.insert(all.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (auto& a : all) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) { execv(exe.c_str(), argv.data()); _exit(127); }
    if (pid < 0) return r;
    const auto until = std::chrono::steady_clock::now()
                     + std::chrono::milliseconds(long(timeoutSec * 1000.0));
    int st = 0;
    for (;;) {
        const pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            if (WIFEXITED(st)) r.exitCode = WEXITSTATUS(st);
            else if (WIFSIGNALED(st)) r.exitCode = 128 + WTERMSIG(st);
            break;
        }
        if (std::chrono::steady_clock::now() > until) {
            r.timedOut = true;
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#endif
    return r;
}

// -----------------------------------------------------------------------------
// Report collection
// -----------------------------------------------------------------------------
struct Report {
    std::ostringstream text;
    int fails = 0, passes = 0, infos = 0;
    void line(const std::string& s) { text << s << "\n"; std::printf("%s\n", s.c_str()); std::fflush(stdout); }
    void pass(const std::string& s) { ++passes; line("  PASS  " + s); }
    void fail(const std::string& s) { ++fails;  line("  FAIL  " + s); }
    void info(const std::string& s) { ++infos;  line("  INFO  " + s); }
};

// -----------------------------------------------------------------------------
// 1. Controls
// -----------------------------------------------------------------------------
struct ControlInfo {
    ParamId          param{};
    std::string      name;
    hem::ui::Tab     tab{};
    SpriteKind       sprite{};
    hem::ui::Rect    rect{};
    bool             gate = false;   // held while pressed (piano keys)
    int              placements = 0;
    hem::ui::ControlKind ckind = hem::ui::ControlKind::None;
    float            radioValue = 0.0f;  // radio buttons: the value they select
};

std::vector<ControlInfo> uniqueControls() {
    std::size_t count = 0;
    const auto* decls = hem::ui::controlManifest(count);
    std::map<int, ControlInfo> byParam;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& d = decls[i];
        auto& c = byParam[int(d.param)];
        if (c.placements == 0) {
            c.param  = d.param;
            c.name   = std::string(d.name);
            c.tab    = d.tab;
            c.sprite = d.sprite;
            c.rect   = d.rect;
            c.gate   = hem::ui::controlKind(d) == hem::ui::ControlKind::Gate;
            c.ckind  = hem::ui::controlKind(d);
            c.radioValue = d.value;
        }
        ++c.placements;
    }
    std::vector<ControlInfo> v;
    for (auto& [k, c] : byParam) v.push_back(c);
    return v;
}

void clickRollGrid(Rig& r);

// A one-note clip for the 1-Note Forger: 0.3 s of silence, then a 1.2 s
// plucked A3 -- what a forger layer is made from.
std::shared_ptr<hem::SourceBuffer> oneNoteClip() {
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate = int(kSr); src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(std::size_t(1.5 * kSr), 0.0f));
    for (std::size_t i = std::size_t(0.3 * kSr); i < src->channels[0].size(); ++i) {
        const double t = double(i) / kSr - 0.3;
        src->channels[0][i] = float(0.5 * std::exp(-t * 1.5) *
            (std::sin(2 * 3.14159265358979 * 220.0 * t) + 0.5 * std::sin(4 * 3.14159265358979 * 220.0 * t)) / 1.5);
    }
    return src;
}

bool startsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

// The context a control is measured in (see Scenario). Every context here
// is something a user does first: put notes in the roll, load a forger
// layer, make a song in ACE-Step, record with a sound-card input.
Scenario scenarioFor(const ControlInfo& c) {
    Scenario sc;
    const std::string& n = c.name;
    auto addSetup = [&](std::function<void(Rig&)> f) {
        auto prev = sc.setup;
        sc.setup = [prev, f](Rig& r) { if (prev) prev(r); f(r); };
    };
    // A radio button that is already selected can only show what it does
    // when something else was selected first.
    if (c.ckind == hem::ui::ControlKind::Radio) {
        hem::ui::ParamBus defaults;
        if (defaults.get(c.param) == c.radioValue) {
            const auto spec = hem::ui::paramSpec(c.param);
            const float other = (c.radioValue != spec.min) ? spec.min : spec.max;
            const ParamId p = c.param;
            addSetup([p, other](Rig& r) { r.bus.set(p, other); r.glue->sync(r.bus); });
            sc.label = "another choice selected first";
        }
    }
    if (startsWith(n, "Piano.")) {
        addSetup([](Rig& r) {
            auto riff = hem::midi::defaultHemRiff();
            for (std::size_t i = 0; i < riff.size(); ++i) riff[i].startTick += (i % 3 == 0) ? 37 : 0;   // played a bit loose
            r.glue->setPianoRoll(std::move(riff));
        });
        sc.label = "piano roll holds a 2-bar test riff, played a bit loose";
        if (c.ckind == hem::ui::ControlKind::Radio) {
            // An editing tool: after choosing it, click one grid cell (D4,
            // beat 2) the way the window's mouse does.
            sc.afterAction = clickRollGrid;
            sc.label += "; then one click on the note grid with this tool";
        }
    }
    if (startsWith(n, "OneNote.") && n != "OneNote.RecordInput" && n != "OneNote.ForgeExportSfz") {
        addSetup([](Rig& r) {
            auto& tl = r.glue->timeline();
            if (tl.numTracks() == 0) tl.addTrack("note");
            tl.track(0).clips().clear();
            hem::ClipPlacement pl; pl.lengthSamples = std::int64_t(1.5 * kSr);
            tl.track(0).addClip(oneNoteClip(), pl, "note");
            tl.rebuildSnapshot();
        });
        if (!startsWith(n, "OneNote.Layer")) {
            addSetup([](Rig& r) { r.bus.fire(ParamId::OneNote_Layer1); r.glue->sync(r.bus); });
            sc.label = "a one-note layer loaded";
        } else {
            sc.label = "track 1 holds one recorded note";
        }
        sc.keyAfter = true;
        sc.keyAfterAt = 0.1;
    }
    if (n == "OneNote.RecordInput") {
        sc.inputNote = true; sc.seconds = 3.0; sc.keyAfter = true; sc.keyAfterAt = 2.0;
        sc.label = "the sound card plays one note; then two keys";
    }
    if (startsWith(n, "Riff.")) {
        // A loose live riff on track 1: notes on 1/16s (off-beats too),
        // each a little late, some a little out of tune, some ghost notes.
        addSetup([](Rig& r) {
            auto src = std::make_shared<hem::SourceBuffer>();
            src->sampleRate = int(kSr); src->numChannels = 1;
            src->channels.assign(1, std::vector<float>(std::size_t(2.2 * kSr), 0.0f));
            const double late[8]  = {0.0, 0.021, 0.014, 0.033, 0.019, 0.027, 0.009, 0.031};
            const double hz[8]    = {220.0, 261.63 * 1.012, 293.66, 329.63 * 0.985, 220.0, 196.0 * 1.01, 246.94, 261.63};
            for (int k = 0; k < 16; ++k) {
                const bool ghost = (k % 2) == 1;
                const auto s0 = std::size_t((0.125 * k + late[k % 8]) * kSr);
                for (std::size_t i = 0; s0 + i < src->channels[0].size() && i < std::size_t(0.6 * kSr); ++i) {   // rings out, no cut
                    const double t = double(i) / kSr;
                    src->channels[0][s0 + i] += float((ghost ? 0.05 : 0.45) * std::exp(-t * 12.0) *
                        std::sin(2 * 3.14159265358979 * hz[k % 8] * t));
                }
            }
            auto& tl = r.glue->timeline();
            if (tl.numTracks() == 0) tl.addTrack("riff");
            tl.track(0).clips().clear();
            hem::ClipPlacement pl; pl.lengthSamples = src->frames();
            tl.track(0).addClip(src, pl, "riff");
            tl.rebuildSnapshot();
            r.bus.set(ParamId::SessionKey, 21.0f);   // A minor
            r.glue->sync(r.bus);
        });
        sc.label = "track 1 holds a loose, slightly out-of-tune riff";
        if (n == "Riff.TransientSensitivity" || n == "Riff.WsolaSwing") {
            addSetup([](Rig& r) { r.bus.set(ParamId::RiffRepair_WsolaQuantize, 1.0f); r.glue->sync(r.bus); });
            sc.label += "; quantize at 100% (these two shape quantizing)";
        } else if (n == "Riff.FormantLock") {
            addSetup([](Rig& r) { r.bus.set(ParamId::RiffRepair_TdPsolaTune, 5.0f); r.glue->sync(r.bus); });
            sc.label += "; tune +5 (formant lock shapes a pitch shift)";
        } else if (n == "Riff.KeyScaleSnap") {
            addSetup([](Rig& r) { r.bus.set(ParamId::RiffRepair_PitchCorrectionAmount, 1.0f); r.glue->sync(r.bus); });
            sc.label += "; pitch correction on (key snap shapes it)";
        }
    }
    if (startsWith(n, "Track.Vst3Slot")) sc.label = "plug-in picked: HemTestGain test effect (HEM_VST3_PICK)";
    if (n == "Ace.ClearTags") {
        addSetup([](Rig& r) { r.bus.fire(ParamId::Ace_PresetCountryTrap); r.glue->sync(r.bus); });
        sc.label = "tags filled first (Country-Trap preset)";
    }
    if (startsWith(n, "Ace.Stem") && !startsWith(n, "Ace.StemBank")) {
        addSetup([](Rig& r) {
            r.bus.fire(ParamId::Ace_LaunchArrangementTask);
            r.glue->sync(r.bus);
            hem::project::dispatchFileCommands(*r.glue, r.bus, r.projectDir);
        });
        if (n.find(".Fader") != std::string::npos) {
            // A stem fader drives its imported stem: import that stem first.
            const int row = std::atoi(n.c_str() + 8) - 1;
            addSetup([row](Rig& r) {
                settleBackground(r);
                r.bus.fire(static_cast<ParamId>(int(ParamId::Ace_Stem1_Import) + row * 2));
                r.glue->sync(r.bus);
                hem::project::dispatchFileCommands(*r.glue, r.bus, r.projectDir);
            });
            sc.label = "song made by the stand-in ACE server, this stem imported";
        } else {
            sc.label = "song made by the stand-in ACE server";
        }
    }
    if (n == "Ace.ImportAll13Stems") {
        addSetup([](Rig& r) {
            r.bus.fire(ParamId::Ace_LaunchArrangementTask);
            r.glue->sync(r.bus);
            hem::project::dispatchFileCommands(*r.glue, r.bus, r.projectDir);
        });
        sc.label = "song made by the stand-in ACE server";
    }
    if (n == "Track.RecordArm" || (startsWith(n, "Mixer.Ch") && n.find("RecArm") != std::string::npos)) {
        addSetup([](Rig& r) { r.bus.fire(ParamId::TransportRecord); r.glue->sync(r.bus); });
        sc.inputNote = true;
        sc.label = "recording, sound card playing a note";
    }
    if (n == "Transport.Loop") { sc.seconds = 12.8; sc.label = "rendered past the song end (12 s)"; }
    if (n == "File.Open") {
        // Something to open: a saved project with a second track.
        addSetup([](Rig& r) {
            r.glue->timeline().addTrack("saved second track");
            r.bus.fire(ParamId::FileSave);
            r.glue->sync(r.bus);
            hem::project::dispatchFileCommands(*r.glue, r.bus, r.projectDir);
            r.glue->timeline().clear();
            r.glue->sync(r.bus);
        });
        sc.label = "a saved project is waiting in the folder";
    }
    if (n == "File.ImportStems") {
        addSetup([](Rig& r) {
            hem::project::WavBuffer w; w.sampleRate = 44100; w.numChannels = 1;
            w.channels.assign(1, std::vector<float>(44100, 0.0f));
            for (std::size_t i = 0; i < w.channels[0].size(); ++i)
                w.channels[0][i] = float(0.3 * std::sin(2 * 3.14159265358979 * 330.0 * double(i) / 44100.0));
            hem::project::writeWav(r.projectDir + "/stem_44k.wav", w, hem::project::WavFormat::Float32);
        });
        sc.label = "a 44.1 kHz WAV is waiting in the folder";
    }
    if (startsWith(n, "Beat.")) sc.seconds = 4.5;
    return sc;
}

// The piano-roll grid cell a tool click lands on (D4 at beat 2).
void clickRollGrid(Rig& r) {
    hem::ui::PianoRollEditor ed;
    const double colW = double(hem::ui::PianoRollEditor::kGridW) / (std::max(3840, int(r.glue->rollLoopTicks())) / 120);
    const double x = hem::ui::PianoRollEditor::kGridX + 4.5 * colW;
    const double y = hem::ui::PianoRollEditor::kGridY +
                     (hem::ui::PianoRollEditor::kRows - 1 - (62 - ed.lowPitch()) + 0.5) * hem::ui::PianoRollEditor::kRowH;
    ed.press(*r.glue, r.bus, x, y);
    ed.move(*r.glue, x + 2 * colW, y);
    ed.release();
}

// Measures ONE control and writes one result line to `outFile`. Runs inside a
// child process (see runChild) so a freeze or crash only loses this control.
// Line format: status \t values_tested \t change_vs_baseline_dB \t distinct \t other_effect \t note
int measureOneControl(int paramId, const fs::path& scratch, const std::string& clipPath,
                      double seconds, const fs::path& outFile) {
    const double kThresh = -60.0;   // a change 60 dB below the music counts as "no change"
    const auto controls = uniqueControls();
    const ControlInfo* found = nullptr;
    for (auto& c : controls) if (int(c.param) == paramId) found = &c;
    if (!found) return 3;
    const ControlInfo& c = *found;
    const Kind k = kindOf(c.sprite);
    // The beat pattern is 32 steps = 4 s at 120 BPM: a Beat-tab control is
    // rendered for a whole bar, or steps 17-32 would fall past the end.
    if (c.tab == hem::ui::Tab::BeatPianoRoll) seconds = std::max(seconds, 4.5);
    // ACE-Step controls talk to a stand-in ACE server (in this process).
    if (c.tab == hem::ui::Tab::AceStepStudio || c.param == ParamId::AceStep_LaunchFromTrack)
        hem::test::fakeace::install();
    // VST3 slot buttons pick the HemTestGain test effect when it was built.
    if (startsWith(c.name, "Track.Vst3Slot")) {
        for (const fs::path& cand : {fs::path("vst3_fixtures/HemTestGain.vst3"),
                                    fs::path(selfPath()).parent_path() / "vst3_fixtures/HemTestGain.vst3"}) {
            std::error_code ec;
            if (fs::exists(cand, ec)) {
#if defined(_WIN32)
                _putenv_s("HEM_VST3_PICK", fs::absolute(cand).string().c_str());
#else
                setenv("HEM_VST3_PICK", fs::absolute(cand).string().c_str(), 1);
#endif
                break;
            }
        }
    }

    std::string status, valuesTested, changes, other, note;
    int distinct = 0;

    if (k == Kind::Meter) {
        status = "METER";
        note = "display only";
    } else {
        // One full measurement in one context.
        auto measure = [&](const Scenario& key) {
            status.clear(); valuesTested.clear(); changes.clear(); other.clear(); note.clear();
            distinct = 0;
            // PLAY is judged against a stopped baseline; everything else against PLAYING.
            const bool isPlay = c.param == ParamId::TransportPlay;
            RenderResult baseline;
            if (isPlay) {
                const ControlInfo* stop = nullptr;
                for (auto& o : controls) if (o.param == ParamId::TransportStop) stop = &o;
                Action a{Action::Type::Click, ParamId::TransportStop, 1.0f,
                         stop ? stop->tab : c.tab, stop ? stop->rect : hem::ui::Rect{}, false};
                baseline = render(clipPath, scratch, a, seconds, key);
            } else {
                baseline = render(clipPath, scratch, {}, seconds, key);
            }
            if (k == Kind::Continuous) {
                // Sweep the control's real range when the app defines one;
                // otherwise 0..1 (or around the default for unit values).
                const hem::ui::ParamSpec spec = hem::ui::paramSpec(c.param);
                hem::ui::ParamBus defaults;
                const float def = defaults.get(c.param);
                std::vector<float> vals;
                if (spec.known && spec.max > spec.min) {
                    for (float f : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f})
                        vals.push_back(spec.min + f * (spec.max - spec.min));
                } else if (def > 1.0f) {
                    vals = {def * 0.5f, def * 0.75f, def * 1.25f, def * 1.5f, def * 2.0f};
                } else {
                    vals = {0.0f, 0.25f, 0.5f, 0.75f, 1.0f};
                }

                std::vector<RenderResult> rs;
                for (float v : vals) {
                    rs.push_back(render(clipPath, scratch, {Action::Type::Set, c.param, v}, seconds, key));
                    valuesTested += (valuesTested.empty() ? "" : ",") + fmt2(double(v));
                    changes      += (changes.empty() ? "" : ",") + fmt1(diffDb(rs.back().audio, baseline.audio));
                }
                // How many different sounds did the 5 settings make?
                std::vector<std::size_t> reps;
                for (std::size_t i = 0; i < rs.size(); ++i) {
                    bool same = false;
                    for (auto j : reps)
                        if (diffDb(rs[i].audio, rs[j].audio) <= kThresh) { same = true; break; }
                    if (!same) reps.push_back(i);
                }
                bool baselineMatched = false, anySound = false, anyOther = false;
                for (auto& r : rs) {
                    const double d = diffDb(r.audio, baseline.audio);
                    if (d <= kThresh) baselineMatched = true; else anySound = true;
                    const auto ch = describeChange(r.before, r.after);
                    if (!ch.empty()) { anyOther = true; other = ch; }
                    if (!r.finite) note = "NaN/Inf in output";
                }
                distinct = int(reps.size()) + (baselineMatched ? 0 : 1);
                // A stepped control with only two positions is a switch: two
                // sounds is all it can make.
                const bool twoPosition = spec.known && spec.step > 0.0f &&
                                         std::lround((spec.max - spec.min) / spec.step) == 1;
                if (!anySound && !anyOther)      status = "NO EFFECT";
                else if (twoPosition && anySound) { status = "WORKS"; note = "2-position switch: both positions sound different"; }
                else if (!anySound && anyOther)  status = "WORKS";
                else if (distinct >= 3)          status = "LIVE";
                else                             status = "SWITCH-ONLY";
            } else {
                Action a{Action::Type::Click, c.param, 1.0f, c.tab, c.rect, c.gate};
                // Tap tempo sets the BPM from the gap between two taps.
                if (c.param == ParamId::TransportTapTempo) a.repeatAfterMs = 500;
                auto r = render(clipPath, scratch, a, seconds, key);
                valuesTested = c.gate ? "press+hold" : (a.repeatAfterMs > 0 ? "two taps 0.5 s apart" : "click");
                const double d = diffDb(r.audio, baseline.audio);
                changes = fmt1(d);
                other = describeChange(r.before, r.after);
                if (!r.statusLine.empty() && r.statusLine != baseline.statusLine)
                    other += (other.empty() ? "" : "; ") + std::string("status: ") + r.statusLine;
                distinct = d > kThresh ? 2 : 1;
                if (!r.finite) note = "NaN/Inf in output";
                status = (d > kThresh || !other.empty()) ? "WORKS" : "NO EFFECT";
                if (!r.triggerConsumed && status == "NO EFFECT")
                    note += (note.empty() ? "" : "; ") + std::string("the app's mouse code did not take the click");
            }
        };
        // The control's own context first, then (if it did nothing) with a
        // key held, then with keys pressed after it.
        const Scenario base = scenarioFor(c);
        measure(base);
        if (!base.label.empty()) note += (note.empty() ? "" : "; ") + std::string("context: ") + base.label;
        if (status == "NO EFFECT" || status == "SWITCH-ONLY") {
            const std::string firstStatus = status, firstChanges = changes, firstNote = note;
            Scenario held = base;  held.keyHeld = true;
            Scenario after = base; after.keyAfter = true;
            measure(held);
            std::string how = "measured with C4 held";
            if (status == "NO EFFECT" || status == "SWITCH-ONLY") { measure(after); how = "measured with keys pressed after it"; }
            if (status == "NO EFFECT" || status == "SWITCH-ONLY") {
                status = firstStatus;                 // report the plain result
                changes = firstChanges;
                note = firstNote + (firstNote.empty() ? "" : "; ") + "also nothing with a key held or pressed after";
            } else {
                note = firstNote + (firstNote.empty() ? "" : "; ") + "acts on a played note: " + how;
                status = (status == "LIVE") ? "LIVE-WHEN key held" : "WORKS-WHEN key held";
            }
        }
    }
    for (auto* f : {&other, &note}) for (auto& ch : *f) if (ch == '\t' || ch == '\n') ch = ' ';
    std::ofstream(outFile) << status << '\t' << valuesTested << '\t' << changes << '\t'
                           << distinct << '\t' << other << '\t' << note << '\n';
    return 0;
}

void testControls(Report& rep, const std::string& clipPath, const fs::path& scratch,
                  double seconds, const fs::path& outDir) {
    rep.line("");
    rep.line("1. CONTROLS — every control, measured in stereo against a baseline");
    {
        const auto baseline = render(clipPath, scratch, {}, seconds);
        rep.line("  baseline: " + fmt1(seconds) + " s of PLAY with the beat + a 12 s stereo clip, level "
                 + fmt1(toDb(rmsOf(baseline.audio))) + " dBFS RMS");
    }

    std::ofstream tsv(outDir / "controls.tsv");
    tsv << "param_id\tname\ttab\ttype\tplacements\tstatus\tvalues_tested\tchange_vs_baseline_dB\tdistinct_sounds\tother_effect\tnote\n";

    std::map<std::string, int> tally;
    std::size_t manifestCount = 0;
    hem::ui::controlManifest(manifestCount);
    const auto controls = uniqueControls();
    rep.line("  " + std::to_string(manifestCount) + " controls drawn on screen, "
             + std::to_string(controls.size()) + " different settings behind them");

    std::map<std::string, std::vector<std::string>> lists;
    const double timeoutSec = 60.0 + seconds * 10.0;
    int idx = 0;
    for (const auto& c : controls) {
        ++idx;
        const fs::path cdir = scratch / ("ctl_" + std::to_string(int(c.param)));
        std::error_code ec;
        fs::create_directories(cdir, ec);
        const fs::path res = cdir / "result.tsv";
        const auto cr = runChild({"--one-control", std::to_string(int(c.param)), cdir.string(),
                                  clipPath, fmt2(seconds), res.string()}, timeoutSec);
        std::string line;
        if (cr.timedOut) {
            line = "FREEZES\t\t\t0\t\tengine did not finish within " + fmt1(timeoutSec) + " s (app would hang)";
        } else if (cr.exitCode != 0) {
            line = "CRASHES\t\t\t0\t\tprocess died, exit code " + std::to_string(cr.exitCode);
        } else {
            std::ifstream in(res);
            std::getline(in, line);
            if (line.empty()) line = "CRASHES\t\t\t0\t\tno result written";
        }
        fs::remove_all(cdir, ec);
        const std::string status = line.substr(0, line.find('\t'));
        ++tally[status];
        if (status == "NO EFFECT" || status == "SWITCH-ONLY" || status == "FREEZES" || status == "CRASHES")
            lists[status].push_back(c.name);
        tsv << int(c.param) << '\t' << c.name << '\t' << tabName(c.tab) << '\t' << kindName(kindOf(c.sprite))
            << '\t' << c.placements << '\t' << line << '\n';
        tsv.flush();
        if (idx % 25 == 0) { std::printf("    ...%d of %zu controls measured\n", idx, controls.size()); std::fflush(stdout); }
    }

    rep.line("  results (full detail in controls.tsv):");
    for (const char* s : {"LIVE", "LIVE-WHEN key held", "SWITCH-ONLY", "WORKS", "WORKS-WHEN key held",
                          "NO EFFECT", "FREEZES", "CRASHES", "METER"})
        rep.line(std::string("    ") + s + std::string(std::max<std::size_t>(1, 21 - std::string(s).size()), ' ')
                 + std::to_string(tally[s]));
    const int good = tally["LIVE"] + tally["WORKS"] + tally["LIVE-WHEN key held"] + tally["WORKS-WHEN key held"];
    const int bad  = tally["NO EFFECT"] + tally["SWITCH-ONLY"] + tally["FREEZES"] + tally["CRASHES"];
    if (bad == 0) rep.pass("every control does something (" + std::to_string(good) + ")");
    else          rep.fail(std::to_string(bad) + " of " + std::to_string(int(controls.size()) - tally["METER"])
                           + " controls do nothing, only switch on/off, freeze or crash");
    for (const char* title : {"FREEZES", "CRASHES", "SWITCH-ONLY", "NO EFFECT"}) {
        const auto& v = lists[title];
        if (v.empty()) continue;
        rep.line(std::string("  ") + title + ":");
        std::string row = "    ";
        for (std::size_t i = 0; i < v.size(); ++i) {
            row += v[i] + (i + 1 < v.size() ? ", " : "");
            if (row.size() > 100) { rep.line(row); row = "    "; }
        }
        if (row.size() > 4) rep.line(row);
    }
}

// -----------------------------------------------------------------------------
// 2. Bounce through the real buttons
// -----------------------------------------------------------------------------
fs::path newestMatching(const fs::path& dir, const std::string& prefix, bool wantDir) {
    fs::path best; fs::file_time_type bt{};
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        const auto n = e.path().filename().string();
        if (n.rfind(prefix, 0) != 0) continue;
        if (wantDir != e.is_directory()) continue;
        auto t = fs::last_write_time(e.path(), ec);
        if (best.empty() || t > bt) { best = e.path(); bt = t; }
    }
    return best;
}

void testBounce(Report& rep, const std::string& clipPath, const fs::path& scratch, double clipSeconds) {
    rep.line("");
    rep.line("2. BOUNCE — pressing the real BOUNCE MASTER / EXPORT STEMS buttons, " + fmt1(clipSeconds) + " s song on the timeline");

    for (int which = 0; which < 2; ++which) {
        const bool master = which == 0;
        const std::string projDir = (scratch / (master ? "bounce_master" : "bounce_stems")).string();
        Rig rig(kSr, kBlock, clipPath, projDir);
        rig.glue->transport().setState(hem::Transport::State::Stopped);
        rig.bus.fire(master ? ParamId::FileBounceMaster : ParamId::FileExportStems);
        rig.glue->sync(rig.bus);
        const std::string status = hem::project::dispatchFileCommands(*rig.glue, rig.bus, projDir);

        std::vector<fs::path> files;
        if (master) {
            auto f = newestMatching(projDir, "master_", false);
            if (!f.empty()) files.push_back(f);
        } else {
            auto d = newestMatching(projDir, "stems_", true);
            std::error_code ec;
            if (!d.empty())
                for (auto& e : fs::directory_iterator(d, ec))
                    if (e.path().extension() == ".wav") files.push_back(e.path());
        }
        const std::string label = master ? "BOUNCE MASTER" : "EXPORT STEMS";
        if (files.empty()) {
            rep.fail(label + ": no WAV written (app said: \"" + status + "\")");
            continue;
        }
        for (auto& f : files) {
            auto w = hem::project::readWav(f.string());
            const double secs = w.sampleRate > 0 ? double(w.numFrames()) / w.sampleRate : 0.0;
            // Is the end of the song (after 8 s) in the file and audible?
            double tailRms = 0.0;
            const std::int64_t from = std::int64_t(8.5 * w.sampleRate);
            std::int64_t cnt = 0;
            for (std::int64_t i = from; i < w.numFrames(); ++i)
                for (auto& ch : w.channels) { const double v = double(ch[std::size_t(i)]); tailRms += v * v; ++cnt; }
            tailRms = cnt ? std::sqrt(tailRms / double(cnt)) : 0.0;
            const std::string msg = label + " " + f.filename().string() + ": " + fmt2(secs) + " s long (song is "
                                  + fmt1(clipSeconds) + " s), audio after 8.5 s: "
                                  + (cnt ? fmt1(toDb(tailRms)) + " dBFS" : std::string("none"));
            if (secs + 0.05 >= clipSeconds && cnt && toDb(tailRms) > -80.0) rep.pass(msg);
            else rep.fail(msg);
        }
    }
}

// -----------------------------------------------------------------------------
// 3. Audio-thread rules: allocations, locks, time per block
// -----------------------------------------------------------------------------
void testAudioThread(Report& rep, const std::string& clipPath, const fs::path& scratch) {
    rep.line("");
    rep.line("3. AUDIO THREAD — the rules: no memory grabs, no locks, finish on time");

    struct RtCase { const char* name; bool record; };
    for (const RtCase sc : {RtCase{"playing (beat + clip)", false}, RtCase{"recording (input armed)", true}}) {
        Rig rig(kSr, kBlock, clipPath, (scratch / (sc.record ? "rt_rec" : "rt_play")).string());
        std::vector<float> in(kBlock * 2, 0.0f), out(kBlock * 2, 0.0f);
        for (std::size_t i = 0; i < in.size(); ++i) in[i] = 0.1f * float(std::sin(double(i) * 0.05));
        if (sc.record) {
            rig.bus.set(ParamId::Track_RecordArm, 1.0f);
            rig.bus.fire(ParamId::TransportRecord);
        }
        rig.glue->sync(rig.bus);
        for (int i = 0; i < 32; ++i) rig.io->processBlock(sc.record ? in.data() : nullptr, out.data());   // warm-up

        const int blocks = 1000;
        g_allocCount = 0; g_lockCount = 0;
        for (int i = 0; i < blocks; ++i) {
            g_countAllocs = true; g_countLocks = true;
            rig.io->processBlock(sc.record ? in.data() : nullptr, out.data());   // the real audio callback
            g_countAllocs = false; g_countLocks = false;
        }
        const auto allocs = g_allocCount.load();
        const auto locks  = g_lockCount.load();
        const std::string a = std::string(sc.name) + ": " + std::to_string(allocs) + " memory grabs in "
                            + std::to_string(blocks) + " blocks (" + fmt2(double(allocs) / blocks) + " per block)";
        if (allocs == 0) rep.pass(a); else rep.fail(a);
        if (kLocksMeasured) {
            const std::string l = std::string(sc.name) + ": " + std::to_string(locks) + " lock calls in "
                                + std::to_string(blocks) + " blocks";
            if (locks == 0) rep.pass(l); else rep.fail(l);
        } else {
            rep.info(std::string(sc.name) + ": lock calls not measured on this platform (run the Linux build)");
        }
    }

    for (double sr : {48000.0, 96000.0}) {
        const std::string projDir = (scratch / ("rt_time_" + std::to_string(int(sr)))).string();
        Rig rig(sr, kBlock, clipPath, projDir);
        std::vector<float> out(kBlock * 2, 0.0f);
        for (int i = 0; i < 50; ++i) rig.io->processBlock(nullptr, out.data());
        std::vector<double> us;
        const int blocks = 2000;
        us.reserve(blocks);
        for (int i = 0; i < blocks; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            rig.io->processBlock(nullptr, out.data());
            const auto t1 = std::chrono::steady_clock::now();
            us.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        }
        std::sort(us.begin(), us.end());
        const double budget = double(kBlock) / sr * 1e6;
        const double med = us[us.size() / 2], p99 = us[us.size() * 99 / 100], worst = us.back();
        const std::string m = fmt1(sr / 1000.0) + " kHz, " + std::to_string(kBlock) + "-frame blocks: median "
                            + fmt1(med) + " us (" + fmt2(100.0 * med / budget) + "% of the " + fmt1(budget / 1000.0)
                            + " ms budget), 99th pct " + fmt1(p99) + " us, worst " + fmt1(worst) + " us";
        if (worst < budget) rep.pass(m); else rep.fail(m);
    }
}

// -----------------------------------------------------------------------------
// 4. Levels
// -----------------------------------------------------------------------------
void testLevels(Report& rep, const fs::path& scratch, const std::string& hotClipPath) {
    rep.line("");
    rep.line("4. LEVELS — default load and a hot signal");

    auto def = render("", scratch, {}, 8.0);
    const std::string m = "default load, PLAY pressed, 8 s: peak " + fmt2(toDb(def.peak)) + " dBFS, "
                        + std::to_string(def.clampedSamples) + " samples at 0 dBFS, "
                        + (def.finite ? "no NaN/Inf" : "NaN/Inf FOUND");
    if (def.finite && def.peak < 0.99999f && def.clampedSamples == 0) rep.pass(m); else rep.fail(m);

    auto hot = render(hotClipPath, scratch, {}, 8.0);
    const std::string h = "hot clip (peaks at +6 dBFS going into the master): peak " + fmt2(toDb(hot.peak))
                        + " dBFS, " + std::to_string(hot.clampedSamples)
                        + " samples hard-clipped at 0 dBFS (a master limiter would keep this at 0)";
    if (hot.finite && hot.clampedSamples == 0) rep.pass(h); else rep.fail(h);
}

// -----------------------------------------------------------------------------
// 5. Crash test: audio thread playing while the UI imports / clears tracks.
// Runs in a child process so a crash can be reported instead of killing us.
// -----------------------------------------------------------------------------
int raceChild(const fs::path& scratch, const std::string& clipPath) {
    const std::string projDir = (scratch / "race_proj").string();
    std::error_code ec;
    fs::create_directories(projDir, ec);
    for (int i = 0; i < 3; ++i) fs::copy_file(clipPath, fs::path(projDir) / ("import_" + std::to_string(i) + ".wav"),
                                              fs::copy_options::overwrite_existing, ec);
    Rig rig(kSr, kBlock, clipPath, projDir);
    std::atomic<bool> stop{false};
    std::atomic<long> blocks{0};
    std::thread audio([&] {
        std::vector<float> out(kBlock * 2, 0.0f);
        while (!stop.load()) { rig.io->processBlock(nullptr, out.data()); ++blocks; }
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    int rounds = 0;
    while (std::chrono::steady_clock::now() < until) {
        rig.bus.fire(ParamId::FileImportStems);                       // adds tracks while audio reads them
        rig.glue->sync(rig.bus);
        hem::project::dispatchFileCommands(*rig.glue, rig.bus, projDir);
        ++rounds;
    }
    stop = true;
    audio.join();
    std::printf("race child: %d import rounds, %ld audio blocks, no crash\n", rounds, blocks.load());
    return 0;
}

void testCrash(Report& rep, const fs::path& scratch, const std::string& clipPath) {
    rep.line("");
    rep.line("5. CRASH — audio playing on its own thread while IMPORT adds tracks (4 s, child process)");
    const auto cr = runChild({"--race-child", scratch.string(), clipPath}, 30.0);
    if (cr.timedOut)
        rep.fail("FROZE (no finish within 30 s) while importing during playback");
    else if (cr.exitCode == 0)
        rep.info("no crash this run. That does NOT prove it is safe: nothing in the code stops the two threads "
                 "touching the tracks at once (a race-checker build shows it). Re-run several times.");
    else
        rep.fail("CRASHED (exit code " + std::to_string(cr.exitCode) + ") while importing during playback");
}

// -----------------------------------------------------------------------------
// 6. Audio drivers available in the bundled audio library
// -----------------------------------------------------------------------------
void testDrivers(Report& rep) {
    rep.line("");
    rep.line("6. AUDIO DRIVERS — what the bundled audio library can open on this machine");
#if defined(HEM_HAS_MINIAUDIO)
    ma_backend list[MA_BACKEND_COUNT];
    size_t n = 0;
    if (ma_get_enabled_backends(list, MA_BACKEND_COUNT, &n) != MA_SUCCESS) {
        rep.fail("could not ask the audio library for its drivers");
        return;
    }
    std::string names;
    bool asio = false;
    for (size_t i = 0; i < n; ++i) {
        const std::string nm = ma_get_backend_name(list[i]);
        names += (i ? ", " : "") + nm;
        std::string up = nm;
        for (auto& ch : up) ch = char(std::toupper(static_cast<unsigned char>(ch)));
        if (up.find("ASIO") != std::string::npos) asio = true;
    }
    rep.line("  drivers: " + names);
    if (asio) rep.info("ASIO driver available");
    else      rep.info("no ASIO in this audio library -- not required: Steven uses a USB sound card "
                       "through WASAPI (decision Dec 10 2026)");
#else
    rep.info("built without the audio library (HEM_BUILD_AUDIO_IO=OFF), drivers not checked");
#endif
}

} // namespace

// =============================================================================
int main(int argc, char** argv) {
    if (argc >= 4 && std::string(argv[1]) == "--race-child")
        return raceChild(argv[2], argv[3]);
    if (argc >= 7 && std::string(argv[1]) == "--one-control")
        return measureOneControl(std::atoi(argv[2]), argv[3], argv[4], std::atof(argv[5]), argv[6]);

    fs::path outDir = "harness-out";
    double   seconds = 2.0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) outDir = argv[++i];
        else if (a == "--seconds" && i + 1 < argc) seconds = std::max(0.5, std::atof(argv[++i]));
        else { std::fprintf(stderr, "usage: %s [--out <dir>] [--seconds <s>]\n", argv[0]); return 2; }
    }
    std::error_code ec;
    fs::create_directories(outDir, ec);
    const fs::path scratch = fs::absolute(outDir / "scratch");
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch / "assets", ec);

    // Test clips live outside every project folder so IMPORT never sees them.
    const double clipSeconds = 12.0;
    const std::string clipPath = (scratch / "assets" / "test_clip_12s.wav").string();
    const std::string hotPath  = (scratch / "assets" / "hot_clip_12s.wav").string();
    if (!hem::project::writeWav(clipPath, makeTestClip(clipSeconds, -12.0)) ||
        !hem::project::writeWav(hotPath,  makeTestClip(clipSeconds, 6.0))) {
        std::fprintf(stderr, "could not write test clips into %s\n", scratch.string().c_str());
        return 2;
    }

    Report rep;
    rep.line("RiffForge Studio harness — real engine, measured");
    rep.line("  sample rate 48 kHz, block 512 frames, render " + fmt1(seconds) + " s per control setting");

    testControls(rep, clipPath, scratch, seconds, outDir);
    testBounce(rep, clipPath, scratch, clipSeconds);
    testAudioThread(rep, clipPath, scratch);
    testLevels(rep, scratch, hotPath);
    testCrash(rep, scratch, clipPath);
    testDrivers(rep);

    rep.line("");
    rep.line("NOT CHECKED BY THIS HARNESS:");
    rep.line("  - knob DRAGGING with the mouse: knobs/faders are set to 5 values directly (buttons and keys");
    rep.line("    ARE clicked through the app's own mouse code). Dragging is proven in forge_verification.");
    rep.line("  - third-party VST3 plug-ins: slot buttons are checked with the HemTestGain test effect only.");
    rep.line("  - Steven's real ACE-Step server: ACE controls talk to a stand-in that answers like the");
    rep.line("    documented ACE-Step 1.5 API. The real server, its models and its sound are not tested here.");
    rep.line("  - real sound-card input: REC and REC INPUT are fed a generated note, not a USB sound card.");
    rep.line("");
    rep.line("TOTAL: " + std::to_string(rep.passes) + " PASS, " + std::to_string(rep.fails) + " FAIL, "
             + std::to_string(rep.infos) + " INFO");

    std::ofstream(outDir / "report.txt") << rep.text.str();
    fs::remove_all(scratch, ec);
    return rep.fails == 0 ? 0 : 1;
}
