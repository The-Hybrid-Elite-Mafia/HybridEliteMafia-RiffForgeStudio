// =============================================================================
// RiffForge Studio -- JOB harness: does every control do the job it is for?
//
// The older riffforge_harness proves each control CHANGES something. This one
// proves each control does ITS job, measured, against a formula written down
// before the run:
//   * the control list comes from the compiled app: controlManifest() and
//     paramSpec()/paramMeta() at run time (no hand-typed lists, no header
//     parsing). The run stops (exit 2) if any control has no spec, no
//     binding, no unit or no category, or if the manifest count changes.
//   * every control is moved through its REAL range: min / quarter / mid /
//     three-quarter / max (+ default) for knobs; every position of a stepped
//     control with up to 8 positions (else min/default/mid/max); both states
//     of a switch; real clicks (the app's own mouse code) for buttons; keys
//     held down.
//   * catchers, in this order:
//       DEAD_NO_CHANGE     no sound and no state changed at any position
//       GAIN_ONLY_FAKE     every position is the same sound, only louder or
//                          softer (least-squares gain fit, residual below
//                          -60 dB, nothing else changed) -- unless the control
//                          is marked "may change loudness" (faders, trims,
//                          master/stem/lane gains)
//       SNAP_MIN_MAX_ONLY  the middle of the range sounds exactly like one of
//                          the ends, while the ends differ
//   * then a measured JOB check for the control's class (pitch ratio, time
//     stretch, quantize/swing/humanize timing, ADSR shape, mute/solo, pan law,
//     fader/trim dB against the taper, EQ curves, accent/velocity contrast,
//     file/transport/routing results, full-length bounce...).
//       VERIFIED_JOB_PASS / VERIFIED_JOB_FAIL, or UNPROVEN with the exact
//       oracle that is missing. Nothing passes by default.
//
// Thresholds are fixed in this file and never loosened to make a control pass.
//
// Usage: job_harness [--out <dir>] [--only <name-substring>] [--inject-faults]
//   --inject-faults  deliberately breaks five named controls between the
//                    harness and the app (one dead, one louder-only, one that
//                    snaps, one wrong pitch, one wrong timing) and checks the
//                    harness catches every one. Exit 0 only if all 5 caught.
// Writes <out>/rifforge_job_audit.json, controls_job_matrix.csv,
//        controls_domain_table.csv, job_report.txt.
// Exit: 0 all good, 1 any VERIFIED_JOB_FAIL / GAIN_ONLY_FAKE / SNAP / DEAD,
//       2 the control table itself is broken.
// =============================================================================

#include "job_kit.hpp"
#include "FakeAceServer.hpp"
#include "midi/PatternForge.hpp"
#include "daw/ClipEdit.hpp"
#include "project/HemProject.hpp"
#include "dsp/RiffRepair.hpp"
#include "ui/FaceLayout.hpp"
#include "ui/PianoRollView.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>

using namespace jk;
using hem::ui::ControlDecl;
using hem::ui::ControlKind;
using hem::ui::ParamSpec;
using hem::ui::ParamType;
using hem::ui::Tab;

namespace {

// ---------------------------------------------------------------------------
// The table the harness was written against. A change to the manifest must
// come with a change here (and new job checks).
// ---------------------------------------------------------------------------
// Dec 2026 faceplate: the ACE-Step stem matrix shows all 13 rows at once
// (Steven's plate), so the 2 bank buttons went and stems 8-13 got their own
// fader + IMPORT: +10 placements, +11 parameters (12 new, bank select gone).
// Then the master volume got a second and third home on the plates that
// print one (Mixer big circle, ACE FULL MIXDOWN slider): +2 placements,
// same parameter (its job already covers it).
constexpr std::size_t kExpectedPlacements = 546;
constexpr std::size_t kExpectedParams     = 380;

// Fixed thresholds (written before the first run; never loosened).
constexpr double kSameDb        = -100.0;   // two renders this close = the same sound
constexpr double kGainOnlyResDb = -60.0;    // residual after a gain fit below this = gain only
constexpr double kLevelMoveDb   = 0.1;      // a gain fit this far from 0 dB = a level change

bool        g_faults = false;
bool        g_dump = false;
fs::path    g_out;
fs::path    g_scratch;
std::string g_vst3Pick;

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------
enum class St { Pass, Fail, GainOnly, Snap, Dead, Unproven };
const char* stName(St s) {
    switch (s) {
        case St::Pass:     return "VERIFIED_JOB_PASS";
        case St::Fail:     return "VERIFIED_JOB_FAIL";
        case St::GainOnly: return "GAIN_ONLY_FAKE";
        case St::Snap:     return "SNAP_MIN_MAX_ONLY";
        case St::Dead:     return "DEAD_NO_CHANGE";
        case St::Unproven: return "UNPROVEN";
    }
    return "?";
}

std::string f2(double v) { char b[48]; std::snprintf(b, sizeof b, "%.2f", v); return b; }
std::string f1(double v) { char b[48]; std::snprintf(b, sizeof b, "%.1f", v); return b; }
std::string f3(double v) { char b[48]; std::snprintf(b, sizeof b, "%.3f", v); return b; }
std::string jesc(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\t': o += "\\t"; break;
            default: if (static_cast<unsigned char>(c) < 0x20) o += ' '; else o += c;
        }
    }
    return o;
}
std::string csvq(const std::string& s) {
    std::string o = "\"";
    for (char c : s) { if (c == '"') o += "\"\""; else if (c == '\n') o += ' '; else o += c; }
    return o + "\"";
}

// ---------------------------------------------------------------------------
// Controls
// ---------------------------------------------------------------------------
struct Ctl {
    ParamId                          p{};
    std::string                      name;
    Tab                              tab{};
    std::vector<const ControlDecl*>  decls;
    ParamSpec                        spec;
    hem::ui::ParamMeta               meta;
    ControlKind                      kind = ControlKind::None;
    float                            def = 0.0f;
};

const char* tabName(Tab t) {
    switch (t) {
        case Tab::ArrangeRiffLab:  return "Arrange";
        case Tab::ConsoleMixer:    return "Mixer";
        case Tab::InstrumentForge: return "Instrument";
        case Tab::BeatPianoRoll:   return "Beat";
        case Tab::AceStepStudio:   return "ACE-Step";
    }
    return "?";
}
const char* typeName(ParamType t) {
    switch (t) {
        case ParamType::Trigger:    return "trigger";
        case ParamType::Toggle:     return "toggle";
        case ParamType::Continuous: return "continuous";
        case ParamType::Stepped:    return "stepped";
        case ParamType::Radio:      return "radio";
        case ParamType::Gate:       return "gate";
    }
    return "?";
}

std::vector<Ctl> loadControls(std::size_t& placements) {
    const auto* m = hem::ui::controlManifest(placements);
    std::map<int, Ctl> by;
    hem::ui::ParamBus defaults;
    for (std::size_t i = 0; i < placements; ++i) {
        const auto& d = m[i];
        auto& c = by[int(d.param)];
        if (c.decls.empty()) {
            c.p = d.param; c.name = std::string(d.name); c.tab = d.tab;
            c.spec = hem::ui::paramSpec(d.param);
            c.meta = hem::ui::paramMeta(d.param);
            c.kind = hem::ui::controlKind(d);
            c.def  = defaults.get(d.param);
        }
        c.decls.push_back(&d);
    }
    std::vector<Ctl> v;
    for (auto& [k, c] : by) v.push_back(c);
    return v;
}

const ControlDecl* findDecl(const std::string& name) {
    std::size_t n = 0;
    const auto* m = hem::ui::controlManifest(n);
    for (std::size_t i = 0; i < n; ++i) if (m[i].name == name) return &m[i];
    return nullptr;
}

// ---------------------------------------------------------------------------
// Fault injection: sits between the harness and the app, for 5 named controls.
// ---------------------------------------------------------------------------
void hset(Rig& r, const std::string& name, ParamId target, float v) {
    if (g_faults) {
        if (name == "Beat.Row2.Pitch") return;                                   // dead
        if (name == "Phys.FretBuzz") { target = ParamId::Track_MasterFader; v = 0.75f + 0.25f * v; } // louder only
        if (name == "Riff.FineTune") v = (v < 0.0f) ? -100.0f : 100.0f;          // snaps to the ends
        if (name == "Keyboard.Pitch.Wheel") v *= 0.5f;                           // wrong pitch
        if (name == "Beat.Swing") v = 0.5f + (v - 0.5f) * 0.5f;                  // wrong timing
    }
    r.bus.set(target, v);
}

// ---------------------------------------------------------------------------
// Positions, fixtures, observations
// ---------------------------------------------------------------------------
struct Pos {
    enum class How { None, Set, Click, Hold } how = How::None;
    std::string        label;
    float              v = 0.0f;          // the value the control ends at
    const ControlDecl* decl = nullptr;
    int                repeatMs = 0;      // click again after this much real time
};

struct Obs {
    Stereo                             a;
    std::string                        fp;          // non-audio state
    std::map<std::string, double>      num;
    std::map<std::string, std::string> str;
    bool                               finite = true;
    int                                latency = 0;
};

struct Probe {
    std::string fixture;
    double      seconds = 1.0;
    RigOpts     opts;
    double      actAt = 0.0;
    bool        settleAfterAct = true;
    std::function<void(Rig&)>                         setup;
    std::function<void(Rig&)>                         afterAct;
    std::function<void(Rig&, double)>                 events;
    std::function<void(Rig&, float*, double, std::size_t)> input;
    std::function<void(Rig&, Obs&)>                   collect;
};

int g_render = 0;

std::string fingerprint(Rig& r) {
    std::ostringstream s;
    auto& g = *r.glue;
    s << "T" << int(g.transport().state()) << " pos" << g.transport().positionSamples() / 4800
      << " bpm" << r.bus.get(ParamId::SessionBpm) << " loop" << (r.bus.get(ParamId::TransportLoop) >= 0.5f);
    s << " tr" << g.timeline().numTracks();
    for (int t = 0; t < g.timeline().numTracks(); ++t)
        for (const auto& c : g.timeline().track(t).clips())
            s << " c" << t << ":" << c.clip.placement().lengthSamples << "@" << c.clip.placement().timelineStartSamples
              << ":" << (c.source ? c.source->frames() : 0);
    s << " tags[" << g.aceTags().toTagsField() << "]";
    s << " ace[" << hem::project::aceRequestSummary(g, r.bus) << "]";
    for (int i = 0; i < hem::ai::AceJobs::kStems; ++i) s << int(g.aceJobs().stem(i).state) << g.aceJobs().stem(i).importedTrack;
    s << " body#" << std::hash<std::string>{}(hem::test::fakeace::lastBody());
    s << " roll";
    for (const auto& n : g.pianoRoll()) s << " " << int(n.pitch) << "@" << n.startTick << "/" << n.lengthTicks << "v" << int(n.velocity);
    s << " forge" << g.forgeBench().layerCount();
    for (int ch = 0; ch < hem::ui::kMixerChannels; ++ch) s << g.channelInserts(ch).occupiedCount();
    s << " pat";
    const auto& bp = g.beatPattern();
    for (int l = 0; l < hem::ui::kBeatLanes; ++l) {
        const auto& row = bp.row(static_cast<hem::midi::DrumLane>(l));
        s << "|" << row.muted << row.solo;
        for (const auto& st : row.steps) s << (st.on ? '1' : '0');
    }
    if (const auto* fader = findDecl("Mixer.Ch1.Fader")) s << " route" << int(hem::ui::resolveParam(*fader, r.bus));
    if (const auto* stem = findDecl("Ace.Stem1.Fader")) s << "/" << int(hem::ui::resolveParam(*stem, r.bus));
    std::error_code ec;
    int files = 0;
    for (auto it = fs::recursive_directory_iterator(r.dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file()) ++files;
    s << " files" << files;
    return s.str();
}

void applyPos(Rig& r, const Ctl& c, const Pos& p) {
    switch (p.how) {
        case Pos::How::None: return;
        case Pos::How::Set: {
            const ParamId target = p.decl ? hem::ui::resolveParam(*p.decl, r.bus) : c.p;
            hset(r, c.name, target, p.v);
            return;
        }
        case Pos::How::Click:
        case Pos::How::Hold: {
            const ControlDecl& d = *p.decl;
            if (c.spec.type == ParamType::Radio) {
                const ParamId t = hem::ui::resolveParam(d, r.bus);
                if (r.bus.get(t) == d.value) {   // already selected: choose another first
                    r.bus.set(t, d.value != c.spec.min ? c.spec.min : c.spec.max);
                    r.sync();
                }
            }
            const double cx = d.rect.x + d.rect.w * 0.5, cy = d.rect.y + d.rect.h * 0.5;
            const bool pressed = r.input.press(d.tab, cx, cy) != nullptr;
            if (pressed && p.how == Pos::How::Click) r.input.release();
            if (pressed && p.repeatMs > 0) {
                r.sync();
                const auto firstAt = std::chrono::steady_clock::now();
                std::this_thread::sleep_for(std::chrono::milliseconds(p.repeatMs));
                r.input.press(d.tab, cx, cy);
                r.input.release();
                r.sync();
                r.repeatedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - firstAt).count();
            }
            return;
        }
    }
}

Obs render(const Ctl& c, const Probe& pr, const Pos& pos) {
    const fs::path dir = g_scratch / ("r" + std::to_string(g_render++));
    Obs o;
    {
        Rig r(dir.string(), pr.opts);
        if (pr.setup) { pr.setup(r); r.settle(); }
        const std::size_t total = sec(pr.seconds);
        o.a.l.assign(total, 0.0f);
        o.a.r.assign(total, 0.0f);
        std::vector<float> out(kBlock * 2), in(kBlock * 2);
        bool acted = false;
        std::size_t done = 0;
        while (done < total) {
            const double t = double(done) / kSr;
            if (!acted && t + 1e-9 >= pr.actAt) {
                applyPos(r, c, pos);
                r.files();
                if (pr.afterAct) pr.afterAct(r);
                if (pr.settleAfterAct) r.settle();
                acted = true;
            }
            if (pr.events) pr.events(r, t);
            const float* inPtr = nullptr;
            if (pr.input) {
                std::fill(in.begin(), in.end(), 0.0f);
                pr.input(r, in.data(), t, kBlock);
                inPtr = in.data();
            }
            std::fill(out.begin(), out.end(), 0.0f);
            r.glue->sync(r.bus);
            if (auto s = hem::project::dispatchFileCommands(*r.glue, r.bus, r.dir); !s.empty()) r.lastStatus = s;
            r.io->processBlock(inPtr, out.data());
            if (auto s = hem::project::commitLiveTake(*r.glue, r.bus, r.io->capture()); !s.empty()) r.lastStatus = s;
            const std::size_t n = std::min(kBlock, total - done);
            for (std::size_t i = 0; i < n; ++i) {
                o.a.l[done + i] = out[2 * i];
                o.a.r[done + i] = out[2 * i + 1];
                if (!std::isfinite(out[2 * i]) || !std::isfinite(out[2 * i + 1])) o.finite = false;
            }
            done += n;
        }
        if (pos.how == Pos::How::Hold) r.input.release();
        o.latency = r.io->latencyFrames();
        o.fp = fingerprint(r);
        if (r.glue->transport().state() == hem::Transport::State::Recording) {
            r.bus.fire(ParamId::TransportStop);
            r.sync();
            hem::project::commitLiveTake(*r.glue, r.bus, r.io->capture());
        }
        o.str["status"] = r.lastStatus;
        if (pr.collect) pr.collect(r, o);
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    return o;
}

// ---------------------------------------------------------------------------
// The sweep of one control
// ---------------------------------------------------------------------------
std::vector<Pos> positionsFor(const Ctl& c) {
    std::vector<Pos> v;
    const ControlDecl* d0 = c.decls.front();
    const auto& s = c.spec;
    auto setPos = [&](float x) {
        for (const auto& p : v) if (p.how == Pos::How::Set && std::fabs(p.v - x) < 1e-6f) return;
        v.push_back({Pos::How::Set, "set " + f3(x), x, d0});
    };
    switch (s.type) {
        case ParamType::Trigger:
            v.push_back({Pos::How::None, "not pressed", 0.0f, d0});
            v.push_back({Pos::How::Click, c.p == ParamId::TransportTapTempo ? "two taps 500 ms apart" : "pressed", 1.0f, d0,
                         c.p == ParamId::TransportTapTempo ? 500 : 0});
            break;
        case ParamType::Toggle:
            v.push_back({Pos::How::None, std::string("as loaded (") + (c.def >= 0.5f ? "on" : "off") + ")", c.def, d0});
            v.push_back({Pos::How::Click, std::string("clicked (") + (c.def >= 0.5f ? "off" : "on") + ")", 1.0f - c.def, d0});
            break;
        case ParamType::Continuous:
            for (double f : {0.0, 0.25, 0.5, 0.75, 1.0}) setPos(float(double(s.min) + f * double(s.max - s.min)));
            setPos(c.def);
            break;
        case ParamType::Stepped: {
            const int n = int(std::lround((s.max - s.min) / s.step)) + 1;
            if (n <= 8) {
                for (int i = 0; i < n; ++i) setPos(s.min + float(i) * s.step);
            } else {
                setPos(s.min); setPos(c.def);
                setPos(s.min + std::round((s.max - s.min) * 0.5f / s.step) * s.step);
                setPos(s.max);
            }
            break;
        }
        case ParamType::Radio:
            for (const auto* d : c.decls) v.push_back({Pos::How::Click, std::string(d->name), d->value, d});
            break;
        case ParamType::Gate:
            v.push_back({Pos::How::None, "not held", 0.0f, d0});
            v.push_back({Pos::How::Hold, "held", 1.0f, d0});
            break;
    }
    return v;
}

struct Sweep {
    const Ctl&       c;
    Probe            pr;
    std::vector<Pos> pos;
    std::vector<Obs> obs;

    Obs& atValue(float v) {
        for (std::size_t i = 0; i < pos.size(); ++i)
            if (std::fabs(pos[i].v - v) < 1e-5f) return obs[i];
        pos.push_back({Pos::How::Set, "set " + f3(v), v, c.decls.front()});
        obs.push_back(render(c, pr, pos.back()));
        return obs.back();
    }
    Obs& on() {
        for (std::size_t i = 0; i < pos.size(); ++i) if (pos[i].how != Pos::How::None && pos[i].v >= 0.5f) return obs[i];
        for (std::size_t i = 0; i < pos.size(); ++i) if (pos[i].v >= 0.5f) return obs[i];
        return obs.back();
    }
    Obs& off() { for (std::size_t i = 0; i < pos.size(); ++i) if (pos[i].v < 0.5f) return obs[i]; return obs.front(); }
    Obs& pressed()    { for (std::size_t i = 0; i < pos.size(); ++i) if (pos[i].how != Pos::How::None) return obs[i]; return obs.back(); }
    Obs& notPressed() { for (std::size_t i = 0; i < pos.size(); ++i) if (pos[i].how == Pos::How::None) return obs[i]; return obs.front(); }
    // Render this control at value v with a different fixture.
    Obs custom(const Probe& p, float v) { return render(c, p, {Pos::How::Set, "custom", v, c.decls.front()}); }
};

struct JobOut {
    St          st = St::Unproven;
    std::string detail;
    std::string oracle;
    std::string events = "[]";
};

// Accumulates requirements; any failed one fails the job.
struct Req {
    bool ok = true;
    std::string text;
    void operator()(bool cond, const std::string& what) {
        if (!cond) ok = false;
        text += (cond ? "ok " : "FAIL ") + what + "; ";
    }
    JobOut out(const std::string& oracle, const std::string& events = "[]") const {
        return {ok ? St::Pass : St::Fail, text, oracle, events};
    }
};

using Verifier = std::function<JobOut(Sweep&)>;
struct Family { Probe probe; Verifier verify; };

// ---------------------------------------------------------------------------
// Fixture helpers
// ---------------------------------------------------------------------------
void setp(Rig& r, ParamId p, float v) { r.bus.set(p, v); }
ParamId mixer(int strip, hem::ui::MixerField f) { return hem::ui::mixerParam(strip, f); }

// One key held from t0 to t1 (seconds).
std::function<void(Rig&, double)> keyEvents(std::vector<std::tuple<int, double, double>> keys) {
    return [keys](Rig& r, double t) {
        const double blk = double(kBlock) / kSr;
        for (auto [n, a, b] : keys) {
            if (t <= a && a < t + blk) r.key(n, true);
            if (t <= b && b < t + blk) r.key(n, false);
        }
    };
}
std::function<void(Rig&, double)> fireAt(ParamId p, double at) {
    return [p, at](Rig& r, double t) { if (t <= at && at < t + double(kBlock) / kSr) r.bus.fire(p); };
}
std::function<void(Rig&, double)> both(std::function<void(Rig&, double)> a, std::function<void(Rig&, double)> b) {
    return [a, b](Rig& r, double t) { if (a) a(r, t); if (b) b(r, t); };
}

// Track-1 riffs for the Riff Lab.
std::vector<float> riffThreeNotes(double c0, double c1, double c2) {
    std::vector<float> v(sec(1.6), 0.0f);
    addHarmonicNote(v, 0.0, 0.42, midiHz(57 + c0 / 100.0), 0.25);
    addHarmonicNote(v, 0.5, 0.42, midiHz(60 + c1 / 100.0), 0.25);
    addHarmonicNote(v, 1.0, 0.42, midiHz(64 + c2 / 100.0), 0.25);
    return v;
}
constexpr double kLate[8] = {0.0, 0.021, 0.014, 0.033, 0.019, 0.027, 0.009, 0.031};
std::vector<float> riffLoose() {   // 8 plucks on the 1/8 grid, each a little late
    std::vector<float> v(sec(2.3), 0.0f);
    const int notes[4] = {57, 60, 64, 62};
    for (int k = 0; k < 8; ++k) addHarmonicNote(v, 0.25 * k + kLate[k], 0.2, midiHz(notes[k % 4]), 0.3, 6, 14.0);
    return v;
}
std::vector<float> riffSixteenths() {  // 8 plucks exactly on every 1/16
    std::vector<float> v(sec(1.4), 0.0f);
    for (int k = 0; k < 8; ++k) addHarmonicNote(v, 0.125 * k, 0.1, midiHz(k % 2 ? 64 : 57), 0.3, 6, 30.0);
    return v;
}
std::vector<float> riffGhosts() {   // strong notes with ghost notes between, from loud-ish to very quiet
    std::vector<float> v(sec(2.3), 0.0f);
    const double hz[8] = {220.0, 261.63, 293.66, 329.63, 220.0, 196.0, 246.94, 261.63};
    const double ghostDb[8] = {-3, -6, -9, -12, -15, -18, -21, -24};
    for (int k = 0; k < 16; ++k) {
        const bool ghost = (k % 2) == 1;
        const double amp = ghost ? 0.45 * std::pow(10.0, ghostDb[k / 2] / 20.0) : 0.45;
        addHarmonicNote(v, 0.125 * k + kLate[k % 8], 0.12, hz[k % 8], amp, 4, 30.0);
    }
    return v;
}

void riffSetup(Rig& r, const std::vector<float>& riff) {
    r.addTrack("riff", monoSource(riff));
    setp(r, ParamId::SessionKey, 21.0f);   // A minor
    r.sync();
}

// Onset times (relative to the first) in the output.
std::vector<double> onsetsRel(const Obs& o, double floorDb = -45.0) {
    auto h = hitTimes(o.a.mono(), floorDb);
    if (!h.empty()) { const double t0 = h[0]; for (auto& t : h) t -= t0; }
    return h;
}
std::string eventsJson(const std::vector<std::tuple<std::string, double, double>>& ev) {
    std::string s = "[";
    for (std::size_t i = 0; i < ev.size(); ++i) {
        const auto& [what, exp, got] = ev[i];
        s += (i ? "," : "") + std::string("{\"event\":\"") + jesc(what) + "\",\"expected_ms\":" + f3(exp * 1000.0) +
             ",\"measured_ms\":" + f3(got * 1000.0) + "}";
    }
    return s + "]";
}

// Pitch of each of the three riff notes (windows inside each note).
std::array<double, 3> threePitches(const Obs& o, double speed = 1.0) {
    const auto m = o.a.mono();
    std::array<double, 3> p{};
    for (int k = 0; k < 3; ++k) {
        const double t = 0.5 * k / speed + double(o.latency) / kSr;
        p[k] = pitchRange(m, t + 0.10 / speed, t + 0.10 / speed + 0.2, 80.0, 1000.0);
    }
    return p;
}

// ---------------------------------------------------------------------------
// FAMILIES. Each returns the fixture (Probe) and the measured job check.
// ---------------------------------------------------------------------------

// --- Transport --------------------------------------------------------------
Family famTransport(const Ctl& c) {
    Family f;
    auto tone = [](Rig& r) { r.addTrack("tone", monoSource(sine(440.0, 0.1, 3.0))); };
    const std::string& n = c.name;
    if (n == "Transport.Play") {
        f.probe.fixture = "440 Hz tone on track 1, transport stopped";
        f.probe.opts.play = false; f.probe.setup = tone; f.probe.seconds = 1.0;
        f.probe.collect = [](Rig& r, Obs& o) { o.num["transport"] = int(r.glue->transport().state()); };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed(); auto& np = s.notPressed();
            const auto m = p.a.mono();
            q(p.num["transport"] == 1, "transport is Playing");
            q(std::fabs(cents(pitchRange(m, 0.3, 0.9), 440.0)) < 3.0, "plays the track at 440 Hz +-3 cents");
            q(toDb(rmsRange(m, 0.3, 0.9)) > -40.0, "level above -40 dBFS");
            q(toDb(peakAbs(np.a.mono())) < -120.0, "silent when not pressed");
            return q.out("PLAY: state Playing and the track sounds at its own pitch; silence before");
        };
    } else if (n == "Transport.Stop" || n == "Transport.Pause") {
        const bool stop = n == "Transport.Stop";
        f.probe.fixture = "440 Hz tone playing; pressed at 0.5 s";
        f.probe.setup = tone; f.probe.actAt = 0.5; f.probe.seconds = 1.2;
        f.probe.collect = [](Rig& r, Obs& o) {
            o.num["transport"] = int(r.glue->transport().state());
            o.num["pos"] = double(r.glue->transport().positionSamples()) / kSr;
        };
        f.verify = [stop](Sweep& s) {
            Req q; auto& p = s.pressed(); auto& np = s.notPressed();
            const auto m = p.a.mono();
            q(p.num["transport"] == (stop ? 0 : 2), stop ? "transport is Stopped" : "transport is Paused");
            if (stop) q(p.num["pos"] == 0.0, "playhead back at 0 (got " + f3(p.num["pos"]) + " s)");
            else      q(std::fabs(p.num["pos"] - 0.5) < 0.025, "playhead held at 0.5 s (got " + f3(p.num["pos"]) + " s)");
            q(toDb(rmsRange(m, 0.56, 1.2)) < -100.0, "silent 60 ms after the press");
            q(toDb(rmsRange(np.a.mono(), 0.6, 1.1)) > -40.0, "keeps playing when not pressed");
            return q.out(stop ? "STOP: silence within 60 ms, playhead to 0" : "PAUSE: silence within 60 ms, playhead held where it was");
        };
    } else if (n == "Transport.Record") {
        f.probe.fixture = "channel 1 armed; sound card plays a 220 Hz note 0.6-1.4 s; REC at 0.5 s, STOP at 1.8 s";
        f.probe.setup = [](Rig& r) { setp(r, mixer(0, hem::ui::MixerField::RecArm), 1.0f); r.sync(); };
        f.probe.actAt = 0.5; f.probe.seconds = 2.0;
        f.probe.events = fireAt(ParamId::TransportStop, 1.8);
        f.probe.input = [](Rig&, float* in, double t, std::size_t nf) {
            for (std::size_t i = 0; i < nf; ++i) {
                const double tt = t + double(i) / kSr;
                const double v = (tt >= 0.6 && tt < 1.4) ? 0.3 * std::sin(2.0 * kPi * 220.0 * (tt - 0.6)) : 0.0;
                in[2 * i] = in[2 * i + 1] = float(v);
            }
        };
        f.probe.collect = [](Rig& r, Obs& o) {
            auto& tl = r.glue->timeline();
            o.num["clips"] = 0;
            if (tl.numTracks() > 0 && !tl.track(0).clips().empty()) {
                const auto& cot = tl.track(0).clips().back();
                o.num["clips"] = double(tl.track(0).clips().size());
                o.num["len"] = double(cot.clip.placement().lengthSamples) / kSr;
                o.num["start"] = double(cot.clip.placement().timelineStartSamples) / kSr;
                std::vector<float> m = cot.source->channels[0];
                o.num["pitch"] = pitchRange(m, 0.25, 0.75, 80, 1000);
                o.num["noteAt"] = soundStart(m, 0.0, double(m.size()) / kSr, 0.1);
            }
        };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed(); auto& np = s.notPressed();
            q(p.num["clips"] >= 1, "a take landed on the armed track");
            q(std::fabs(p.num["len"] - 1.3) < 0.1, "take length 1.3 s +-0.1 (got " + f3(p.num["len"]) + ")");
            q(std::fabs(cents(p.num["pitch"], 220.0)) < 5.0, "take pitch 220 Hz +-5 cents (got " + f2(p.num["pitch"]) + ")");
            q(std::fabs(p.num["start"] + p.num["noteAt"] - 0.6) < 0.03, "note sits at 0.6 s on the timeline +-30 ms (got " +
              f3(p.num["start"] + p.num["noteAt"]) + ")");
            q(np.num["clips"] == 0, "no take without REC");
            return q.out("REC: the sound-card note becomes a take of the right length, pitch and position");
        };
    } else if (n == "Transport.Loop") {
        f.probe.fixture = "1.0 s 440 Hz tone = the whole song; render 2.5 s";
        f.probe.setup = [](Rig& r) { r.addTrack("tone", monoSource(sine(440.0, 0.1, 1.0))); };
        f.probe.seconds = 2.5;
        f.verify = [](Sweep& s) {
            Req q; const auto on = s.on().a.mono(), off = s.off().a.mono();
            q(std::fabs(cents(pitchRange(on, 1.3, 1.8), 440.0)) < 3.0, "loop on: the tone plays again at 1.3-1.8 s");
            q(std::fabs(toDb(rmsRange(on, 1.3, 1.8)) - toDb(rmsRange(on, 0.3, 0.8))) < 0.5, "same level the second time");
            q(toDb(rmsRange(off, 1.3, 1.8)) < -100.0, "loop off: silence after the song end");
            return q.out("LOOP: the song region repeats");
        };
    } else if (n == "Transport.Metronome") {
        f.probe.fixture = "empty song, 120 BPM, 2.2 s";
        f.probe.seconds = 2.2;
        f.verify = [](Sweep& s) {
            Req q; const auto on = s.on().a.mono();
            auto h = hitTimes(on, -50.0);
            std::vector<std::tuple<std::string, double, double>> ev;
            q(h.size() >= 4, "at least 4 clicks in 2.2 s (got " + std::to_string(h.size()) + ")");
            for (std::size_t k = 1; k < h.size(); ++k) {
                ev.push_back({"click " + std::to_string(k), 0.5 * double(k), h[k] - h[0]});
                q(std::fabs(h[k] - h[0] - 0.5 * double(k)) < 0.001, "click " + std::to_string(k) + " at " + f1(500.0 * double(k)) + " ms +-1");
            }
            if (h.size() >= 2) {
                const double a2 = toneAmpRange(on, h[0], h[0] + 0.02, 2000.0), a1 = toneAmpRange(on, h[0], h[0] + 0.02, 1000.0);
                const double b2 = toneAmpRange(on, h[1], h[1] + 0.02, 2000.0), b1 = toneAmpRange(on, h[1], h[1] + 0.02, 1000.0);
                q(a2 > 4.0 * a1, "bar click is the 2 kHz accent");
                q(b1 > 4.0 * b2, "beat click is 1 kHz");
            }
            q(toDb(peakAbs(s.off().a.mono())) < -120.0, "off: silent");
            return q.out("METRONOME: a click every beat (500 ms at 120 BPM), accent on the bar", eventsJson(ev));
        };
    } else if (n == "Transport.TapTempo") {
        f.probe.fixture = "BPM 100, metronome on; two taps 500 ms apart (real time)";
        f.probe.setup = [](Rig& r) { setp(r, ParamId::SessionBpm, 100.0f); setp(r, ParamId::TransportMetronome, 1.0f); r.sync(); };
        f.probe.seconds = 2.2;
        f.probe.collect = [](Rig& r, Obs& o) { o.num["bpm"] = r.bus.get(ParamId::SessionBpm); o.num["gap"] = r.repeatedMs; };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            // Windows can wake up a timer step (15.6 ms) later than asked, so
            // the taps are checked against when they really came.
            const double real = 60000.0 / p.num["gap"];
            q(p.num["gap"] >= 499.0 && p.num["gap"] < 700.0, "the taps came about 0.5 s apart (" + f1(p.num["gap"]) + " ms)");
            q(std::fabs(p.num["bpm"] - real) < 1.0, "BPM " + f1(real) + " +-1 after taps " + f1(p.num["gap"]) + " ms apart (got " + f1(p.num["bpm"]) + ")");
            auto h = hitTimes(p.a.mono(), -50.0);
            if (h.size() >= 3) {
                const double gap = (h[2] - h[0]) / 2.0;
                q(std::fabs(gap - 60.0 / p.num["bpm"]) < 0.002, "metronome follows the tapped tempo (" + f1(gap * 1000.0) + " ms)");
            } else q(false, "metronome clicks found");
            q(std::fabs(s.notPressed().num["bpm"] - 100.0) < 0.01, "BPM unchanged without taps");
            return q.out("TAP: tempo = 60 / tap spacing");
        };
    }
    return f;
}

// --- File -----------------------------------------------------------------------
std::string newestWith(const std::string& dir, const std::string& ext) {
    std::string best; fs::file_time_type bt{};
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file()) continue;
        if (it->path().extension() != ext) continue;
        const auto t = fs::last_write_time(it->path(), ec);
        if (best.empty() || t > bt) { best = it->path().string(); bt = t; }
    }
    return best;
}

std::vector<hem::midi::Note> threeRollNotes() {
    std::vector<hem::midi::Note> v;
    for (int k = 0; k < 3; ++k) { hem::midi::Note n; n.pitch = std::uint8_t(57 + 3 * k); n.startTick = 480 * k; n.lengthTicks = 240; n.velocity = 100; v.push_back(n); }
    return v;
}

Family famFile(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    if (n == "File.New") {
        f.probe.fixture = "a track, piano-roll notes, Ch1 fader 0.3, width 1.5";
        f.probe.setup = [](Rig& r) {
            r.addTrack("tone", monoSource(sine(440.0, 0.1, 2.0)));
            r.glue->setPianoRoll(threeRollNotes());
            setp(r, mixer(0, hem::ui::MixerField::Fader), 0.3f); setp(r, ParamId::Master_StereoWidth, 1.5f); r.sync();
        };
        f.probe.seconds = 0.5;
        f.probe.collect = [](Rig& r, Obs& o) {
            o.num["tracks"] = r.glue->timeline().numTracks(); o.num["roll"] = double(r.glue->pianoRoll().size());
            o.num["fader"] = r.bus.get(mixer(0, hem::ui::MixerField::Fader)); o.num["width"] = r.bus.get(ParamId::Master_StereoWidth);
            o.num["transport"] = int(r.glue->transport().state());
        };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(p.num["tracks"] == 0, "no tracks"); q(p.num["roll"] == 0, "piano roll empty");
            q(p.num["fader"] == 0.75, "Ch1 fader back to 0.75"); q(p.num["width"] == 1.0, "width back to 1.0");
            q(p.num["transport"] == 0, "stopped"); q(toDb(peakAbs(p.a.mono())) < -100.0, "silent");
            q(s.notPressed().num["tracks"] == 1, "untouched without the press");
            return q.out("NEW: an empty project with every control at its default");
        };
    } else if (n == "File.Save" || n == "File.Open") {
        const bool save = n == "File.Save";
        auto build = [](Rig& r) {
            r.addTrack("tone330", monoSource(sine(330.0, 0.1, 1.0)));
            r.glue->setPianoRoll(threeRollNotes());
            setp(r, ParamId::Phys_StringRing, 0.0f);   // short roll notes: the track can be heard between them
            setp(r, ParamId::SessionBpm, 97.0f);
            setp(r, mixer(0, hem::ui::MixerField::Fader), 0.5f);
            setp(r, hem::ui::beatStepParam(1, 3), 1.0f);
            r.sync();
        };
        if (save) {
            f.probe.fixture = "330 Hz track, 3 roll notes, BPM 97, Ch1 fader 0.5, one beat pad";
            f.probe.setup = build;
            f.probe.collect = [](Rig& r, Obs& o) {
                const std::string path = newestWith(r.dir, ".hemproj");
                o.str["path"] = path;
                bool ok = false;
                if (!path.empty()) {
                    auto p = hem::project::HemProject::loadFromFile(path, &ok);
                    o.num["ok"] = ok; o.num["tracks"] = double(p.tracks.size()); o.num["clips"] = double(p.audioClips.size());
                    o.num["bpm"] = p.bpm; o.num["midi"] = double(p.midiClips.size()); o.num["params"] = double(p.params.size());
                    for (const auto& [id, v] : p.params) {
                        if (id == int(mixer(0, hem::ui::MixerField::Fader))) o.num["fader"] = v;
                        if (id == int(hem::ui::beatStepParam(1, 3))) o.num["pad"] = v;
                    }
                    if (!p.audioClips.empty()) {
                        auto w = hem::project::readWav((fs::path(path).parent_path() / p.audioClips[0].wavPath).string());
                        const auto ref = sine(330.0, 0.1, 1.0);
                        double err = w.numFrames() == std::int64_t(ref.size()) ? 0.0 : 1.0;
                        for (std::size_t i = 0; i < ref.size() && i < w.channels[0].size(); ++i)
                            err = std::max(err, double(std::fabs(w.channels[0][i] - ref[i])));
                        o.num["clipErr"] = err;
                    }
                }
            };
            f.verify = [](Sweep& s) {
                Req q; auto& p = s.pressed();
                q(!p.str["path"].empty() && p.num["ok"] == 1, "a .hemproj was written and reads back");
                q(p.num["tracks"] == 1 && p.num["clips"] == 1, "1 track, 1 clip saved");
                q(p.num.count("clipErr") && p.num["clipErr"] < 1e-6, "saved clip audio equals the original (max error " + f3(p.num["clipErr"]) + ")");
                q(std::fabs(p.num["bpm"] - 97.0) < 0.01, "BPM 97 saved");
                q(p.num["midi"] == 1, "piano roll saved");
                q(std::fabs(p.num["fader"] - 0.5) < 1e-6, "mixer fader saved (0.5)");
                q(p.num["pad"] == 1.0, "beat pad saved");
                q(s.notPressed().str["path"].empty(), "nothing written without the press");
                return q.out("SAVE: the file holds the audio bit-exact, tempo, roll, mixer and beat");
            };
        } else {
            f.probe.fixture = "a project saved by another session (330 Hz track, roll, BPM 97, fader 0.5, pad) is in the folder; this session is empty";
            f.probe.setup = [build](Rig& r) {
                {
                    Rig other(r.dir, RigOpts{});
                    build(other);
                    other.bus.fire(ParamId::FileSave);
                    other.files();
                }
                r.glue->timeline().clear();
                r.sync();
            };
            f.probe.seconds = 1.0;
            f.probe.collect = [](Rig& r, Obs& o) {
                o.num["tracks"] = r.glue->timeline().numTracks(); o.num["roll"] = double(r.glue->pianoRoll().size());
                o.num["bpm"] = r.bus.get(ParamId::SessionBpm); o.num["fader"] = r.bus.get(mixer(0, hem::ui::MixerField::Fader));
                o.num["pad"] = r.glue->beatPattern().row(static_cast<hem::midi::DrumLane>(1)).steps[3].on ? 1.0 : 0.0;
            };
            f.verify = [](Sweep& s) {
                Req q; auto& p = s.pressed();
                q(p.num["tracks"] == 1, "1 track back"); q(p.num["roll"] == 3, "3 roll notes back");
                q(std::fabs(p.num["bpm"] - 97.0) < 0.01, "BPM 97 back"); q(std::fabs(p.num["fader"] - 0.5) < 1e-6, "fader 0.5 back");
                q(p.num["pad"] == 1.0, "beat pad back");
                q(std::fabs(cents(pitchRange(p.a.mono(), 0.2, 0.8), 330.0)) < 3.0, "the opened track plays at 330 Hz");
                q(s.notPressed().num["tracks"] == 0, "nothing opened without the press");
                return q.out("OPEN: the saved project comes back and plays");
            };
        }
    } else if (n == "File.ImportStems") {
        f.probe.fixture = "a 44.1 kHz WAV (1 kHz, 1.0 s) in the folder";
        f.probe.setup = [](Rig& r) {
            hem::project::WavBuffer w; w.sampleRate = 44100; w.numChannels = 1;
            w.channels.assign(1, std::vector<float>(44100));
            for (std::size_t i = 0; i < 44100; ++i) w.channels[0][i] = float(0.2 * std::sin(2.0 * kPi * 1000.0 * double(i) / 44100.0));
            hem::project::writeWav(r.dir + "/stem_44k.wav", w, hem::project::WavFormat::Float32);
        };
        f.probe.seconds = 1.5;
        f.probe.collect = [](Rig& r, Obs& o) { o.num["tracks"] = r.glue->timeline().numTracks(); };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed(); const auto m = p.a.mono();
            q(p.num["tracks"] == 1, "one track added");
            q(std::fabs(cents(pitchRange(m, 0.2, 0.8, 200, 3000), 1000.0)) < 2.0, "plays at 1 kHz +-2 cents (rate converted)");
            q(toDb(rmsRange(m, 0.9, 0.98)) > -40.0 && toDb(rmsRange(m, 1.03, 1.4)) < -100.0, "ends at 1.0 s");
            q(s.notPressed().num["tracks"] == 0, "nothing without the press");
            return q.out("IMPORT: a WAV at another rate lands at Bar 1 with the right pitch and length");
        };
    } else if (n == "File.BounceMaster") {
        f.probe.fixture = "440 Hz track 5 s; playing live while the bounce is pressed";
        f.probe.setup = [](Rig& r) { r.addTrack("tone", monoSource(sine(440.0, 0.1, 5.0))); };
        f.probe.seconds = 5.2;
        f.probe.collect = [](Rig& r, Obs& o) {
            o.num["song"] = double(hem::project::songLengthFrames(*r.glue, r.bus)) / kSr;
            const std::string w = newestWith(r.dir, ".wav");
            o.str["wav"] = w;
            if (!w.empty()) {
                auto b = hem::project::readWav(w);
                o.num["len"] = double(b.numFrames()) / kSr;
                Stereo st; st.l = b.channels[0]; st.r = b.channels.size() > 1 ? b.channels[1] : b.channels[0];
                o.str["bounceRms"] = f3(toDb(rmsRange(st.mono(), 0.5, 4.5)));
                // Same 0.5-4.5 s stretch, best alignment, vs the live render.
                const auto live = o.a.mono(); const auto bm = st.mono();
                double best = -1.0;
                for (int lag = -256; lag <= 256; ++lag) {
                    double xy = 0, xx = 0, yy = 0;
                    for (std::size_t i = sec(0.5); i < sec(4.5); ++i) {
                        const std::size_t j = std::size_t(std::int64_t(i) + lag);
                        if (j >= bm.size() || i >= live.size()) break;
                        xy += double(live[i]) * double(bm[j]); xx += double(live[i]) * double(live[i]); yy += double(bm[j]) * double(bm[j]);
                    }
                    if (xx > 0 && yy > 0) best = std::max(best, xy / std::sqrt(xx * yy));
                }
                o.num["corr"] = best;
            }
        };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(!p.str["wav"].empty(), "a WAV was written");
            q(p.num["len"] >= p.num["song"] - 1e-6 && p.num["len"] <= p.num["song"] + hem::project::kMaxTailSeconds, "full length: " + f3(p.num["len"]) + " s (song " + f3(p.num["song"]) + " s, tail up to 4 s)");
            q(p.num["corr"] > 0.999, "bounce matches what plays live (correlation " + f3(p.num["corr"]) + ")");
            q(s.notPressed().str["wav"].empty(), "nothing without the press");
            return q.out("BOUNCE MASTER: the whole song, same sound as live");
        };
    } else if (n == "File.ExportStems") {
        f.probe.fixture = "two tracks (440, 660 Hz) + one beat pad";
        f.probe.setup = [](Rig& r) {
            r.addTrack("a440", monoSource(sine(440.0, 0.08, 3.0)));
            r.addTrack("b660", monoSource(sine(660.0, 0.08, 3.0)));
            setp(r, hem::ui::beatStepParam(1, 0), 1.0f); r.sync();
        };
        f.probe.seconds = 0.3;
        f.probe.collect = [](Rig& r, Obs& o) {
            std::string dir;
            std::error_code ec;
            for (auto& e : fs::directory_iterator(r.dir, ec)) if (e.is_directory() && e.path().filename().string().rfind("stems", 0) == 0) dir = e.path().string();
            o.str["dir"] = dir;
            if (dir.empty()) return;
            auto mix = hem::project::renderSong(*r.glue, r.bus);
            o.num["mixLen"] = double(mix.numFrames());
            std::vector<double> sumL(std::size_t(mix.numFrames()), 0.0), sumR(sumL.size(), 0.0);
            int count = 0; bool lensOk = true;
            for (auto& e : fs::directory_iterator(dir, ec)) {
                if (e.path().extension() != ".wav") continue;
                auto w = hem::project::readWav(e.path().string());
                ++count;
                if (w.numFrames() != mix.numFrames()) lensOk = false;
                for (std::size_t i = 0; i < sumL.size() && i < w.channels[0].size(); ++i) {
                    sumL[i] += double(w.channels[0][i]); sumR[i] += double(w.channels.size() > 1 ? w.channels[1][i] : w.channels[0][i]);
                }
            }
            o.num["stems"] = count; o.num["lensOk"] = lensOk;
            double e = 0, ref = 0;
            for (std::size_t i = 0; i < sumL.size(); ++i) {
                const double dl = sumL[i] - double(mix.channels[0][i]), dr = sumR[i] - double(mix.channels[1][i]);
                e += dl * dl + dr * dr; ref += double(mix.channels[0][i]) * double(mix.channels[0][i]) + double(mix.channels[1][i]) * double(mix.channels[1][i]);
            }
            o.num["sumErrDb"] = ref > 0 ? 10.0 * std::log10(std::max(e, 1e-30) / ref) : 0.0;
        };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(!p.str["dir"].empty(), "a stems folder was written");
            q(p.num["stems"] == 3, "3 stems (2 tracks + beat), got " + f1(p.num["stems"]));
            q(p.num["lensOk"] == 1, "every stem is as long as the full mix");
            q(p.num["sumErrDb"] < -50.0, "stems add up to the full mix (difference " + f1(p.num["sumErrDb"]) + " dB)");
            return q.out("EXPORT STEMS: one aligned file per part; together they ARE the mix");
        };
    }
    return f;
}

// --- Riff Lab -------------------------------------------------------------------
Family famRiff(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    f.probe.seconds = 1.6;
    if (n == "Riff.TdPsolaTune" || n == "Riff.FineTune") {
        const bool fine = n == "Riff.FineTune";
        f.probe.fixture = "track 1: A3, C4, E4 in tune (harmonic notes), key A minor";
        f.probe.setup = [](Rig& r) { riffSetup(r, riffThreeNotes(0, 0, 0)); };
        f.verify = [fine](Sweep& s) {
            Req q;
            const double base[3] = {midiHz(57), midiHz(60), midiHz(64)};
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const auto p = threePitches(s.obs[i]);
                for (int k = 0; k < 3; ++k) {
                    const double expC = fine ? v : 100.0 * v;
                    const double got = cents(p[k], base[k]);
                    q(std::fabs(got - expC) < (fine ? 6.0 : 15.0),
                      "at " + f1(v) + ": note " + std::to_string(k + 1) + " moved " + f1(got) + " cents (want " + f1(expC) + ")");
                }
            }
            return q.out(fine ? "FINE TUNE: every note moves by the knob's cents (+-6)" : "TUNE: every note moves by the knob's semitones, ratio 2^(v/12) (+-15 cents)");
        };
    } else if (n == "Riff.PitchCorrectionAmt" || n == "Riff.KeyScaleSnap") {
        const bool corr = n == "Riff.PitchCorrectionAmt";
        f.probe.fixture = std::string("track 1: A3 +30c, C4 -20c, E4 +40c (all off pitch), key A minor; ") +
                          (corr ? "key snap 1" : "pitch correction 1");
        f.probe.setup = [corr](Rig& r) {
            riffSetup(r, riffThreeNotes(30, -20, 40));
            setp(r, corr ? ParamId::RiffRepair_KeyScaleSnap : ParamId::RiffRepair_PitchCorrectionAmount, 1.0f); r.sync();
        };
        f.verify = [](Sweep& s) {
            Req q;
            const double tgt[3] = {midiHz(57), midiHz(60), midiHz(64)}, off[3] = {30, -20, 40};
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const auto p = threePitches(s.obs[i]);
                for (int k = 0; k < 3; ++k) {
                    const double want = (1.0 - v) * off[k], got = cents(p[k], tgt[k]);
                    q(std::fabs(got - want) < 6.0, "at " + f2(v) + ": note " + std::to_string(k + 1) + " is " + f1(got) + " cents off key (want " + f1(want) + ")");
                }
            }
            return q.out("PITCH CORRECTION x KEY SNAP: what is left off-key = (1 - amount) x the original error (+-6 cents)");
        };
    } else if (n == "Riff.FormantLock") {
        f.probe.fixture = "track 1: a voice-like tone (150 Hz, formant 900 Hz), tune +5 semitones";
        f.probe.setup = [](Rig& r) {
            riffSetup(r, formantTone(150.0, 1.2, 0.3));
            setp(r, ParamId::RiffRepair_TdPsolaTune, 5.0f); r.sync();
        };
        f.probe.seconds = 1.2;
        f.verify = [](Sweep& s) {
            Req q;
            const double ratio = std::pow(2.0, 5.0 / 12.0);
            const auto src = formantTone(150.0, 1.2, 0.3);
            const double c0 = centroid(src, 0.2, 1.0);
            double prev = 1e9;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const auto m = s.obs[i].a.mono();
                q(std::fabs(cents(pitchRange(m, 0.3, 0.6, 80, 1000), 150.0 * ratio)) < 15.0, "at " + f2(v) + ": pitch still +5 semitones");
                const double cr = centroid(m, 0.2, 1.0) / c0;
                const double want = std::pow(ratio, 1.0 - v);
                q(std::fabs(cr / want - 1.0) < 0.10, "at " + f2(v) + ": tone colour moved x" + f3(cr) + " (want x" + f3(want) + " +-10%)");
                q(cr <= prev * 1.02, "colour shift shrinks as the lock goes up");
                prev = cr;
            }
            return q.out("FORMANT LOCK: pitch moves, the voice colour moves by ratio^(1-lock): 0 = chipmunk, 1 = natural");
        };
    } else if (n == "Riff.WsolaSpeed") {
        f.probe.fixture = "track 1: A3, C4, E4 in tune, 0.5 s apart";
        f.probe.setup = [](Rig& r) { riffSetup(r, riffThreeNotes(0, 0, 0)); };
        f.probe.seconds = 3.4;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            const double base[3] = {midiHz(57), midiHz(60), midiHz(64)};
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const auto h = onsetsRel(s.obs[i]);
                q(h.size() >= 3, "at x" + f2(v) + ": 3 notes found");
                for (int k = 1; k < 3 && std::size_t(k) < h.size(); ++k) {
                    ev.push_back({"speed " + f2(v) + " note " + std::to_string(k + 1), 0.5 * k / v, h[std::size_t(k)]});
                    q(std::fabs(h[std::size_t(k)] - 0.5 * k / v) < 0.010, "at x" + f2(v) + ": note " + std::to_string(k + 1) + " at " + f1(h[std::size_t(k)] * 1000) + " ms (want " + f1(500.0 * k / v) + ")");
                }
                const auto p = threePitches(s.obs[i], v);
                for (int k = 0; k < 3; ++k) q(std::fabs(cents(p[k], base[k])) < 15.0, "at x" + f2(v) + ": note " + std::to_string(k + 1) + " pitch unchanged");
            }
            return q.out("SPEED: timing scales by 1/speed (+-10 ms), pitch stays (+-15 cents)", eventsJson(ev));
        };
    } else if (n == "Riff.WsolaQuantize") {
        f.probe.fixture = "track 1: 8 plucks on the 1/8 grid, each 9-33 ms late";
        f.probe.setup = [](Rig& r) { riffSetup(r, riffLoose()); };
        f.probe.seconds = 2.3;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            double lateMean = 0.0; for (double l : kLate) lateMean += l / 8.0;
            double prev = 1e9;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const auto h = onsetsRel(s.obs[i]);
                q(h.size() == 8, "at " + f2(v) + ": 8 notes found (got " + std::to_string(h.size()) + ")");
                double err = 0.0;
                for (std::size_t k = 0; k < h.size(); ++k) {
                    const double grid = std::round(h[k] / 0.125) * 0.125;
                    err += std::fabs(h[k] - grid) / double(h.size());
                    ev.push_back({"q " + f2(v) + " note " + std::to_string(k + 1), grid, h[k]});
                }
                const double want = (1.0 - v) * lateMean;
                q(std::fabs(err - want) < 0.004, "at " + f2(v) + ": off-grid " + f1(err * 1000) + " ms (want " + f1(want * 1000) + " +-4)");
                q(err <= prev + 0.001, "tighter as quantize goes up");
                prev = err;
            }
            return q.out("QUANTIZE: off-grid timing = (1 - strength) x the original lateness (+-4 ms)", eventsJson(ev));
        };
    } else if (n == "Riff.WsolaSwing") {
        f.probe.fixture = "track 1: 8 plucks exactly on every 1/16; quantize 100%";
        f.probe.setup = [](Rig& r) { riffSetup(r, riffSixteenths()); setp(r, ParamId::RiffRepair_WsolaQuantize, 1.0f); r.sync(); };
        f.probe.seconds = 1.4;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, frac = std::clamp((v - 0.5) / 0.25, 0.0, 1.0);
                const auto h = onsetsRel(s.obs[i]);
                q(h.size() == 8, "at " + f2(v) + ": 8 notes found (got " + std::to_string(h.size()) + ")");
                for (std::size_t k = 0; k < h.size(); ++k) {
                    const double want = 0.125 * double(k) + ((k % 2) ? frac * 0.0625 : 0.0);
                    ev.push_back({"swing " + f2(v) + " note " + std::to_string(k + 1), want, h[k]});
                    q(std::fabs(h[k] - want) < 0.006, "at " + f2(v) + ": note " + std::to_string(k + 1) + " " + f1((h[k] - 0.125 * double(k)) * 1000) + " ms late (want " + f1((want - 0.125 * double(k)) * 1000) + ")");
                }
            }
            return q.out("SWING: odd 1/16s land (swing-0.5)/0.25 x half a 1/16 late (62.5 ms max at 120 BPM, +-6 ms)", eventsJson(ev));
        };
    } else if (n == "Riff.TransientSensitivity") {
        f.probe.fixture = "track 1: 8 strong plucks + 8 ghost notes from -3 to -24 dB; quantize 100%";
        f.probe.setup = [](Rig& r) { riffSetup(r, riffGhosts()); setp(r, ParamId::RiffRepair_WsolaQuantize, 1.0f); r.sync(); };
        f.probe.seconds = 2.3;
        f.probe.collect = [](Rig& r, Obs& o) {
            // The app's own transient detector, fed the app's own knob values
            // (EngineGlue::riffParams), on the riff: how many notes it finds.
            hem::dsp::RiffRepair rr; rr.init(kSr);
            const auto src = riffGhosts();
            o.num["onsets"] = double(rr.onsets(src.data(), src.size(), hem::ui::EngineGlue::riffParams(r.bus)).size());
        };
        f.verify = [](Sweep& s) {
            Req q;
            double prev = -1;
            for (std::size_t i = 0; i < s.pos.size(); ++i) if (s.pos[i].how == Pos::How::Set) {}
            std::vector<std::pair<double, double>> cv;
            for (std::size_t i = 0; i < s.pos.size(); ++i) cv.push_back({s.pos[i].v, s.obs[i].num["onsets"]});
            std::sort(cv.begin(), cv.end());
            for (auto [v, cnt] : cv) {
                q(cnt >= prev, "at " + f2(v) + ": finds " + f1(cnt) + " notes (never fewer as sensitivity rises)");
                prev = cnt;
            }
            q(cv.back().second >= 14, "full sensitivity finds the ghost notes (>= 14 of 16)");
            q(cv.size() >= 3 && cv[cv.size() / 2].second > cv.front().second && cv[cv.size() / 2].second < cv.back().second, "the middle finds some but not all");
            q(cv.front().second <= cv.back().second - 4, "low sensitivity ignores the quiet ones (>= 4 fewer)");
            return q.out("TRANSIENT SENSITIVITY: more notes detected as it rises (app detector, app knob values); the audio path is covered by the change check");
        };
    } else if (n == "Riff.ExtractAudioToMidi") {
        f.probe.fixture = "track 1: A3, C4, E4 in tune, one per beat";
        f.probe.setup = [](Rig& r) { riffSetup(r, riffThreeNotes(0, 0, 0)); };
        f.probe.seconds = 0.2;
        f.probe.collect = [](Rig& r, Obs& o) {
            std::string s;
            for (const auto& nn : r.glue->pianoRoll()) s += std::to_string(int(nn.pitch)) + "@" + std::to_string(nn.startTick) + " ";
            o.str["roll"] = s; o.num["roll"] = double(r.glue->pianoRoll().size());
            int okc = 0;
            const int want[3] = {57, 60, 64};
            for (int k = 0; k < 3; ++k)
                for (const auto& nn : r.glue->pianoRoll())
                    if (nn.pitch == want[k] && std::abs(nn.startTick - 480 * k) <= 60) { ++okc; break; }
            o.num["match"] = okc;
        };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(p.num["roll"] == 3, "3 notes in the piano roll (got: " + p.str["roll"] + ")");
            q(p.num["match"] == 3, "pitches 57, 60, 64 at beats 1, 2, 3 (+-60 ticks)");
            q(s.notPressed().num["roll"] == 0, "nothing without the press");
            return q.out("EXTRACT: the riff becomes the right MIDI notes at the right times");
        };
    }
    return f;
}

// --- The bottom rail: UNDO REDO SPLIT DELETE ----------------------------------------
// Track 1 holds two clips of a 330 Hz tone, 0-1 s and 2-3 s; the first is
// picked with the mouse and then trimmed to end at 0.5 s.
Family famEdit(const Ctl& c) {
    Family f;
    const std::string n = c.name;
    f.probe.opts.play = false;
    f.probe.fixture = "track 1: a tone at 0-1 s and one at 2-3 s; the first is picked" +
                      std::string(n == "Edit.Undo" ? ", its end trimmed to 0.5 s" : n == "Edit.Redo" ? ", its end trimmed to 0.5 s and that undone" :
                                  n == "Edit.Split" ? ", the playhead is at 0.5 s" : "") + "; PLAY after the press";
    f.probe.setup = [n](Rig& r) {
        const int t = r.addTrack("tone", monoSource(sine(330.0, 0.1, 1.0)));
        hem::ClipPlacement pl; pl.timelineStartSamples = 2 * std::int64_t(kSr); pl.lengthSamples = std::int64_t(kSr);
        r.glue->timeline().addClipToTrack(t, monoSource(sine(330.0, 0.1, 1.0)), pl, "late");
        r.sync();
        const auto& lanes = hem::ui::layout::kArrLanes;
        r.glue->arrange().press(*r.glue, r.bus, {}, lanes.x + 14.0, lanes.y + 24.0);
        r.glue->arrange().release(*r.glue, r.bus);
        auto& h = r.glue->history();
        h.capture(*r.glue, r.bus);
        if (n == "Edit.Undo" || n == "Edit.Redo") {
            hem::trimClipEnd(r.glue->timeline(), r.glue->arrange().selectedClip(), std::int64_t(kSr) / 2);
            h.capture(*r.glue, r.bus);
        }
        if (n == "Edit.Redo") h.undo(*r.glue, r.bus);
        if (n == "Edit.Split") r.glue->transport().setPositionSamples(std::int64_t(kSr) / 2);
    };
    f.probe.afterAct = [](Rig& r) {
        std::string s;
        for (const auto& k : r.glue->timeline().track(0).clips()) {
            const auto& p = k.clip.placement();
            s += (s.empty() ? "" : ", ") + f2(double(p.timelineStartSamples) / kSr) + "+" + f2(double(p.lengthSamples) / kSr) + " from " + f2(double(p.sourceOffsetSamples) / kSr);
        }
        r.lastStatus = s + " / " + r.lastStatus;
        r.glue->transport().setPositionSamples(0);
        r.bus.fire(ParamId::TransportPlay);
    };
    f.probe.seconds = 3.2;
    f.verify = [n](Sweep& s) {
        Req q;
        auto& p = s.pressed(); auto& z = s.notPressed();
        const std::string whole = "0.00+1.00 from 0.00, 2.00+1.00 from 0.00", trimmed = "0.00+0.50 from 0.00, 2.00+1.00 from 0.00";
        const std::string want = n == "Edit.Undo" ? whole : n == "Edit.Redo" ? trimmed : n == "Edit.Split" ? "0.00+0.50 from 0.00, 0.50+0.50 from 0.50, 2.00+1.00 from 0.00" : "2.00+1.00 from 0.00";
        const std::string before = n == "Edit.Undo" ? trimmed : whole;
        q(p.str["status"].starts_with(want + " /"), "clips are " + p.str["status"]);
        q(z.str["status"].starts_with(before + " /"), "untouched without the press: " + z.str["status"]);
        // What is heard: 0.1-0.4 s, 0.6-0.9 s, 2.2-2.8 s.
        const auto on = [](const Obs& o, double a, double b) { return toDb(rmsRange(o.a.mono(), a, b)) > -40.0; };
        q(on(p, 0.1, 0.4) == (n != "Edit.Delete") && on(p, 0.6, 0.9) == (n == "Edit.Undo" || n == "Edit.Split") && on(p, 2.2, 2.8), "and that is what plays");
        return q.out(n == "Edit.Undo" ? "UNDO: takes back the last edit" : n == "Edit.Redo" ? "REDO: makes the undone edit again"
                     : n == "Edit.Split" ? "SPLIT: cuts the picked clip in two at the playhead" : "DELETE: removes the picked clip and no other");
    };
    return f;
}

// --- Mixer / master / inspector ---------------------------------------------------
double ampAt(const std::vector<float>& x, double f) { return toneAmpRange(x, 0.3, 0.9, f); }

Family famMixer(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    auto monoTone = [](double amp) { return [amp](Rig& r) { r.addTrack("tone", monoSource(sine(440.0, amp, 2.0))); }; };
    f.probe.seconds = 1.0;
    auto levelJob = [](std::function<double(double)> wantDb, std::string oracle, double defV) {
        return [wantDb, oracle, defV](Sweep& s) {
            Req q;
            auto& ref = s.atValue(float(defV));
            const double a0 = ampAt(ref.a.mono(), 440.0);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, w = wantDb(v);
                const double got = toDb(ampAt(s.obs[i].a.mono(), 440.0)) - toDb(a0);
                if (w < -120.0) q(got < -100.0, "at " + f2(v) + ": silent");
                else q(std::fabs(got - w) < 0.2, "at " + f2(v) + ": " + f2(got) + " dB (want " + f2(w) + ")");
            }
            return q.out(oracle);
        };
    };
    if (n == "Mixer.Ch1.Fader" || n == "Track.MasterFader") {
        f.probe.fixture = "440 Hz tone on track 1 (-30 dBFS)";
        f.probe.setup = monoTone(0.03);
        f.verify = levelJob([](double v) { const double g = double(hem::faderGain(float(v))); return g <= 0 ? -200.0 : 20.0 * std::log10(g / double(hem::faderGain(0.75f))); },
                            "FADER: level = 20*log10(((pos/0.75)^2)) dB vs 0.75 (+-0.2 dB)", 0.75);
    } else if (n == "Mixer.Ch1.Gain") {
        f.probe.fixture = "440 Hz tone on track 1 (-40 dBFS)";
        f.probe.setup = monoTone(0.01);
        f.verify = levelJob([](double v) { return v; }, "TRIM: level moves by exactly the knob's dB (+-0.2)", 0.0);
    } else if (n == "Master.MonitorLevel") {
        f.probe.fixture = "440 Hz tone on track 1";
        f.probe.setup = monoTone(0.03);
        f.verify = levelJob([](double v) { return v <= 0 ? -200.0 : 40.0 * std::log10(v); }, "MONITOR: level = 40*log10(pos) dB (square law, +-0.2)", 1.0);
    } else if (n == "Mixer.Ch1.Pan") {
        f.probe.fixture = "mono 440 Hz tone on track 1";
        f.probe.setup = monoTone(0.03);
        f.verify = [](Sweep& s) {
            Req q;
            auto& ref = s.atValue(0.0f);
            const double l0 = toneAmpRange(ref.a.l, 0.3, 0.9, 440), r0 = toneAmpRange(ref.a.r, 0.3, 0.9, 440);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, ang = (v + 1.0) * kPi / 4.0;
                const double wl = std::min(1.0, std::cos(ang) / std::cos(kPi / 4)), wr = std::min(1.0, std::sin(ang) / std::sin(kPi / 4));
                const double gl = toneAmpRange(s.obs[i].a.l, 0.3, 0.9, 440) / l0, gr = toneAmpRange(s.obs[i].a.r, 0.3, 0.9, 440) / r0;
                auto chk = [&](double got, double want, const char* side) {
                    if (want < 1e-3) q(toDb(got) < -60.0, std::string("at ") + f2(v) + " " + side + " silent");
                    else q(std::fabs(toDb(got) - toDb(want)) < 0.3, std::string("at ") + f2(v) + " " + side + " " + f2(toDb(got)) + " dB (want " + f2(toDb(want)) + ")");
                };
                chk(gl, wl, "L"); chk(gr, wr, "R");
            }
            return q.out("PAN: the side turned to stays at the file's level, the other falls as sqrt(2)*cos or sin of (p+1)pi/4 (+-0.3 dB)");
        };
    } else if (n == "Master.StereoWidth") {
        f.probe.fixture = "stereo track: L = 440 Hz x0.03, R = 440 Hz x0.01 (side/mid = 0.5)";
        f.probe.setup = [](Rig& r) { r.addTrack("st", stereoSource(sine(440.0, 0.03, 2.0), sine(440.0, 0.01, 2.0))); };
        f.verify = [](Sweep& s) {
            Req q;
            auto& ref = s.atValue(1.0f);
            const double mid0 = ampAt(ref.a.mono(), 440);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double w = s.pos[i].v;
                const double mid = ampAt(s.obs[i].a.mono(), 440), side = ampAt(s.obs[i].a.side(), 440);
                q(std::fabs(toDb(mid / mid0)) < 0.1, "at " + f2(w) + ": centre unchanged (" + f2(toDb(mid / mid0)) + " dB)");
                if (w <= 0.0) q(toDb(side / mid) < -80.0, "at 0: mono (no side)");
                else q(std::fabs(side / mid / (0.5 * w) - 1.0) < 0.02, "at " + f2(w) + ": side/mid " + f3(side / mid) + " (want " + f3(0.5 * w) + ")");
            }
            return q.out("WIDTH: side = width x original side, centre untouched (+-2%)");
        };
    } else if (n == "Master.Polarity" || n == "Track.Phase") {
        f.probe.fixture = "440 Hz tone on track 1";
        f.probe.setup = monoTone(0.03);
        f.verify = [](Sweep& s) {
            Req q;
            const auto g = gainFit(s.on().a, s.off().a);
            q(std::fabs(g.a + 1.0) < 0.001, "output = -1 x the normal output (gain fit " + f3(g.a) + ")");
            q(g.residualDb < -80.0, "nothing else changes (residual " + f1(g.residualDb) + " dB)");
            return q.out("POLARITY: the waveform flips exactly (x -1)");
        };
    } else if (n == "Track.Mute" || n == "Track.Solo") {
        const bool mute = n == "Track.Mute";
        f.probe.fixture = "track 1 = 440 Hz, track 2 = 660 Hz; track 1 selected";
        f.probe.setup = [](Rig& r) { r.addTrack("a", monoSource(sine(440.0, 0.03, 2.0))); r.addTrack("b", monoSource(sine(660.0, 0.03, 2.0))); };
        f.verify = [mute](Sweep& s) {
            Req q;
            const auto on = s.on().a.mono(), off = s.off().a.mono();
            const double a440 = toDb(ampAt(on, 440) / ampAt(off, 440)), a660 = toDb(ampAt(on, 660) / ampAt(off, 660));
            if (mute) { q(a440 < -80.0, "track 1 silent (" + f1(a440) + " dB)"); q(std::fabs(a660) < 0.1, "track 2 untouched (" + f2(a660) + " dB)"); }
            else      { q(std::fabs(a440) < 0.1, "track 1 untouched (" + f2(a440) + " dB)"); q(a660 < -80.0, "track 2 silent (" + f1(a660) + " dB)"); }
            return q.out(mute ? "MUTE: only the selected track goes silent" : "SOLO: only the selected track is heard");
        };
    } else if (n == "Mixer.Ch1.RecArm" || n == "Track.RecordArm") {
        f.probe.fixture = "REC at 0.1 s, sound card plays 220 Hz 0.3-0.9 s, STOP at 1.2 s";
        f.probe.seconds = 1.4;
        f.probe.events = both(fireAt(ParamId::TransportRecord, 0.1), fireAt(ParamId::TransportStop, 1.2));
        f.probe.input = [](Rig&, float* in, double t, std::size_t n2) {
            for (std::size_t i = 0; i < n2; ++i) {
                const double tt = t + double(i) / kSr;
                in[2 * i] = in[2 * i + 1] = (tt >= 0.3 && tt < 0.9) ? float(0.3 * std::sin(2.0 * kPi * 220.0 * (tt - 0.3))) : 0.0f;
            }
        };
        f.probe.collect = [](Rig& r, Obs& o) {
            auto& tl = r.glue->timeline();
            o.num["clips"] = (tl.numTracks() > 0) ? double(tl.track(0).clips().size()) : 0.0;
            if (o.num["clips"] > 0) {
                const auto& m = tl.track(0).clips().back().source->channels[0];
                o.num["pitch"] = pitchRange(m, 0.3, 0.7, 80, 1000);
            }
        };
        f.verify = [](Sweep& s) {
            Req q;
            q(s.on().num["clips"] == 1, "armed: the take lands on track 1");
            q(std::fabs(cents(s.on().num["pitch"], 220.0)) < 5.0, "take is the 220 Hz input");
            q(s.off().num["clips"] == 0, "not armed: nothing is recorded");
            return q.out("RECORD ARM: REC writes the input only to the armed track");
        };
    } else if (n.rfind("Mixer.Ch1.Eq", 0) == 0) {
        struct B { const char* name; Rbj type; double f0, q; } bands[] = {
            {"Mixer.Ch1.EqLf", Rbj::LowShelf, 120, 0.707}, {"Mixer.Ch1.EqLmf", Rbj::Peak, 500, 1.0},
            {"Mixer.Ch1.EqHmf", Rbj::Peak, 2500, 1.0},     {"Mixer.Ch1.EqHf", Rbj::HighShelf, 8000, 0.707}};
        B b{};
        for (auto& x : bands) if (n == x.name) b = x;
        f.probe.fixture = "track 1: sines at 40, 120, 500, 1k, 2.5k, 8k, 16 kHz";
        f.probe.seconds = 1.5;
        f.probe.setup = [](Rig& r) {
            std::vector<float> v(sec(2.0), 0.0f);
            for (double fr : {40.0, 120.0, 500.0, 1000.0, 2500.0, 8000.0, 16000.0}) {
                const auto s1 = sine(fr, 0.004, 2.0);
                for (std::size_t i = 0; i < v.size(); ++i) v[i] += s1[i];
            }
            r.addTrack("multi", monoSource(v));
        };
        f.verify = [b](Sweep& s) {
            Req q;
            auto& ref = s.atValue(0.0f);
            const auto rm = ref.a.mono();
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double g = s.pos[i].v;
                const auto m = s.obs[i].a.mono();
                for (double fr : {40.0, 120.0, 500.0, 1000.0, 2500.0, 8000.0, 16000.0}) {
                    const double got = toDb(toneAmpRange(m, 0.3, 1.3, fr) / toneAmpRange(rm, 0.3, 1.3, fr));
                    const double want = rbjDb(b.type, b.f0, b.q, g, fr);
                    q(std::fabs(got - want) < 0.5, "at " + f1(g) + " dB, " + f1(fr) + " Hz: " + f2(got) + " (want " + f2(want) + ")");
                }
            }
            return q.out(std::string("EQ band: measured curve = the band's filter (") + (b.type == Rbj::Peak ? "peak" : "shelf") + " " + f1(b.f0) + " Hz, Q " + f3(b.q) + ") at 7 frequencies (+-0.5 dB)");
        };
    } else if (n == "Track.SendA.Reverb") {
        f.probe.fixture = "track 1: 100 ms 440 Hz burst at 0.1 s; listen to 0.5-1.5 s";
        f.probe.seconds = 2.0;
        f.probe.setup = [](Rig& r) { r.addTrack("burst", monoSource(sine(440.0, 0.1, 0.1, 0.1))); };
        f.verify = [](Sweep& s) {
            Req q;
            auto& full = s.atValue(1.0f);
            const double t1 = rmsRange(full.a.mono(), 0.5, 1.5);
            q(toDb(rmsRange(full.a.mono(), 1.0, 1.5)) > -90.0, "at 1: a tail is still ringing 0.8 s after the burst");
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, t = rmsRange(s.obs[i].a.mono(), 0.5, 1.5);
                if (v <= 0.0) q(toDb(t) < -110.0, "at 0: no tail");
                else q(std::fabs(toDb(t / t1) - toDb(v)) < 0.5, "at " + f2(v) + ": tail " + f2(toDb(t / t1)) + " dB vs full (want " + f2(toDb(v)) + ")");
            }
            return q.out("SEND A: reverb tail level = send level (20*log10(send) vs full, +-0.5 dB), long tail");
        };
    } else if (n == "Track.SendB.Delay") {
        f.probe.fixture = "track 1: 100 ms 440 Hz burst at 0.1 s";
        f.probe.seconds = 1.0;
        f.probe.setup = [](Rig& r) { r.addTrack("burst", monoSource(sine(440.0, 0.1, 0.1, 0.1))); };
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            auto& full = s.atValue(1.0f);
            const auto h = hitTimes(full.a.mono(), -60.0, 6.0, 0.1);
            q(h.size() >= 2, "an echo is heard");
            if (h.size() >= 2) { ev.push_back({"echo", 0.375, h[1] - h[0]}); q(std::fabs(h[1] - h[0] - 0.375) < 0.003, "echo " + f1((h[1] - h[0]) * 1000) + " ms after (want 375 +-3)"); }
            const double e1 = toneAmpRange(full.a.mono(), 0.49, 0.57, 440);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, e = toneAmpRange(s.obs[i].a.mono(), 0.49, 0.57, 440);
                if (v <= 0.0) q(toDb(e) < -110.0, "at 0: no echo");
                else q(std::fabs(toDb(e / e1) - toDb(v)) < 0.5, "at " + f2(v) + ": echo " + f2(toDb(e / e1)) + " dB vs full (want " + f2(toDb(v)) + ")");
            }
            return q.out("SEND B: an echo 375 ms later, its level = send level (+-0.5 dB)", eventsJson(ev));
        };
    } else if (n.rfind("Mixer.Bank.", 0) == 0) {
        f.probe.fixture = "tones on channels 1 (300 Hz), 9 (500), 17 (700), 25 (900) and a hat on the beat bus; after the bank click the on-screen fader 1 is pulled to 0";
        f.probe.seconds = 1.0;
        f.probe.setup = [](Rig& r) {
            const double hz[4] = {300, 500, 700, 900};
            for (int t = 0; t < 25; ++t) {
                if (t % 8 == 0) r.addTrack("ch" + std::to_string(t + 1), monoSource(sine(hz[t / 8], 0.02, 2.0)));
                else r.glue->timeline().addTrack("empty");
            }
            r.glue->timeline().rebuildSnapshot();
            for (int s2 = 0; s2 < 8; ++s2) setp(r, hem::ui::beatStepParam(1, s2 * 4), 1.0f);
            r.sync();
        };
        f.probe.afterAct = [](Rig& r) {
            const auto* d = findDecl("Mixer.Ch1.Fader");
            const ParamId t = hem::ui::resolveParam(*d, r.bus);
            r.bus.set(t, 0.0f);
            r.sync();
        };
        f.probe.collect = [](Rig& r, Obs& o) {
            const auto* d = findDecl("Mixer.Ch1.Fader");
            const int p = int(hem::ui::resolveParam(*d, r.bus));
            o.num["strip"] = double((p - int(mixer(0, hem::ui::MixerField::Fader))) / (int(mixer(1, hem::ui::MixerField::Fader)) - int(mixer(0, hem::ui::MixerField::Fader))));
        };
        f.verify = [](Sweep& s) {
            Req q;
            const double hz[4] = {300, 500, 700, 900};
            // Reference: nothing pulled down.
            Probe ref = s.pr; ref.afterAct = nullptr;
            Obs base = s.custom(ref, 0.0f);
            const auto bm = base.a.mono();
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const std::string lbl = s.pos[i].label;
                const int bank = int(std::lround(s.pos[i].v));
                const int want = bank * 8;
                q(int(s.obs[i].num["strip"]) == want, lbl + ": fader 1 drives strip " + std::to_string(want + 1));
                const auto m = s.obs[i].a.mono();
                for (int k = 0; k < 4; ++k) {
                    const double d = toDb(ampAt(m, hz[k]) / ampAt(bm, hz[k]));
                    if (k == bank) q(d < -80.0, lbl + ": channel " + std::to_string(k * 8 + 1) + " pulled down (" + f1(d) + " dB)");
                    else q(std::fabs(d) < 0.1, lbl + ": channel " + std::to_string(k * 8 + 1) + " untouched");
                }
                if (bank == 4) {
                    auto hi = [](const std::vector<float>& x) {
                        const auto sp = magSpectrum(x, 0.0, 0.17, 8192);
                        double e = 0; for (std::size_t k = std::size_t(5000.0 * 8192 / kSr); k < sp.size(); ++k) e += sp[k] * sp[k];
                        return 10.0 * std::log10(e + 1e-30);
                    };
                    q(hi(m) - hi(bm) < -40.0, lbl + ": the beat bus (hats) is pulled down (" + f1(hi(m) - hi(bm)) + " dB)");
                }
            }
            return q.out("BANK: after choosing a bank, on-screen strip 1 controls the first channel of that bank (measured in the sound)");
        };
    }
    return f;
}

// --- Instrument Forge: 1-Note Forger -------------------------------------------
// The one recorded note: 0.3 s of silence, then a steady 220 Hz harmonic
// tone (8 harmonics at 1/k) for 1.5 s. Track 1 is muted on the console so
// only the keyboard / roll is heard while the transport plays.
std::vector<float> forgeNote(double pad = 0.3) {
    std::vector<float> v(sec(pad + 1.5), 0.0f);
    addHarmonicNote(v, pad, 1.5, 220.0, 0.35, 8);
    return v;
}
void forgeSetup(Rig& r, bool layer = true, double pad = 0.3) {
    r.addTrack("note", monoSource(forgeNote(pad)));
    setp(r, mixer(0, hem::ui::MixerField::Mute), 1.0f);
    r.sync();
    if (layer) { r.bus.fire(ParamId::OneNote_Layer1); r.sync(); r.settle(); }
}
std::vector<double> env5ms(const std::vector<float>& x) { return envelope(x, 0.005); }
// First time (s) at/after t0 where the 5 ms envelope reaches `level`.
double reach(const std::vector<double>& e, double t0, double level, bool up) {
    for (std::size_t k = std::size_t(t0 / 0.005); k < e.size(); ++k)
        if (up ? e[k] >= level : e[k] <= level) return double(k) * 0.005 + 0.0025;
    return -1.0;
}

Family famForge(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    f.probe.setup = [](Rig& r) { forgeSetup(r); };
    f.probe.opts.play = false;   // keys sound with the transport stopped
    if (n == "OneNote.Attack") {
        f.probe.fixture = "one-note layer (steady 220 Hz harmonic note); key A3 held 0.1-2.8 s";
        f.probe.seconds = 2.9; f.probe.events = keyEvents({{57, 0.1, 2.8}});
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double A = s.pos[i].v;
                const auto e = env5ms(s.obs[i].a.mono());
                double pk = 0; for (std::size_t k = 0; k < e.size(); ++k) pk = std::max(pk, e[k]);
                const double t90 = reach(e, 0.1, 0.9 * pk, true) - 0.1;
                ev.push_back({"attack " + f2(A) + " 90%", 0.9 * A, t90});
                q(std::fabs(t90 - 0.9 * A) < 0.008 + 0.05 * A, "at " + f2(A) + " s: 90% after " + f1(t90 * 1000) + " ms (want " + f1(900 * A) + ")");
            }
            return q.out("ATTACK: linear rise, 90% level at 0.9 x attack time (+-8 ms +5%)", eventsJson(ev));
        };
    } else if (n == "OneNote.Decay") {
        f.probe.fixture = "one-note layer; attack 0, sustain 0.3; key A3 held 0.1-2.9 s";
        f.probe.setup = [](Rig& r) { forgeSetup(r); setp(r, ParamId::OneNote_Attack, 0.0f); setp(r, ParamId::OneNote_Sustain, 0.3f); r.sync(); };
        f.probe.seconds = 3.0; f.probe.events = keyEvents({{57, 0.1, 2.9}});
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            // Full level of the note (sustain 1, nothing to decay to).
            Probe full = s.pr;
            full.setup = [](Rig& r) { forgeSetup(r); setp(r, ParamId::OneNote_Attack, 0.0f); setp(r, ParamId::OneNote_Sustain, 1.0f); r.sync(); };
            const double top = env5ms(s.custom(full, 0.1f).a.mono())[std::size_t(1.0 / 0.005)];
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double D = s.pos[i].v;
                const auto e = env5ms(s.obs[i].a.mono());
                const double sus = e[std::size_t(2.7 / 0.005)];
                q(std::fabs(toDb(sus / top) - toDb(0.3)) < 0.5 || D == 0.0, "at " + f2(D) + ": settles at the sustain level (" + f2(toDb(sus / top)) + " dB)");
                const double tm = reach(e, 0.1, 0.5 * (top + sus), false) - 0.1;
                ev.push_back({"decay " + f2(D) + " half-way", 0.5 * D, tm});
                q(std::fabs(tm - 0.5 * D) < 0.008 + 0.05 * D, "at " + f2(D) + " s: half-way down after " + f1(tm * 1000) + " ms (want " + f1(500 * D) + ")");
            }
            return q.out("DECAY: linear fall to sustain, half-way at decay/2 (+-8 ms +5%)", eventsJson(ev));
        };
    } else if (n == "OneNote.Sustain") {
        f.probe.fixture = "one-note layer; attack 0; key A3 held 0.1-1.6 s";
        f.probe.setup = [](Rig& r) { forgeSetup(r); setp(r, ParamId::OneNote_Attack, 0.0f); r.sync(); };
        f.probe.seconds = 1.7; f.probe.events = keyEvents({{57, 0.1, 1.6}});
        f.verify = [](Sweep& s) {
            Req q;
            auto& full = s.atValue(1.0f);
            const double l1 = rmsRange(full.a.mono(), 1.0, 1.5);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double S = s.pos[i].v, l = rmsRange(s.obs[i].a.mono(), 1.0, 1.5);
                if (S <= 0.0) q(toDb(l / l1) < -60.0, "at 0: silent while held");
                else q(std::fabs(toDb(l / l1) - toDb(S)) < 0.3, "at " + f2(S) + ": held level " + f2(toDb(l / l1)) + " dB (want " + f2(toDb(S)) + ")");
            }
            return q.out("SUSTAIN: held level = sustain x full (+-0.3 dB)");
        };
    } else if (n == "OneNote.Release") {
        f.probe.fixture = "one-note layer; attack 0; key A3 0.1-0.5 s, then let go";
        f.probe.setup = [](Rig& r) { forgeSetup(r); setp(r, ParamId::OneNote_Attack, 0.0f); r.sync(); };
        f.probe.seconds = 4.8; f.probe.events = keyEvents({{57, 0.1, 0.5}});
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double R = s.pos[i].v;
                const auto e = env5ms(s.obs[i].a.mono());
                const double l0 = e[std::size_t(0.48 / 0.005)];
                const double t50 = reach(e, 0.5, 0.5 * l0, false) - 0.5;
                ev.push_back({"release " + f2(R) + " half", 0.5 * R, t50});
                q(t50 >= 0 && std::fabs(t50 - 0.5 * R) < 0.008 + 0.05 * R, "at " + f2(R) + " s: half level after " + f1(t50 * 1000) + " ms (want " + f1(500 * R) + ")");
            }
            return q.out("RELEASE: linear fade after the key lets go, half level at release/2 (+-8 ms +5%)", eventsJson(ev));
        };
    } else if (n == "OneNote.FormantShift") {
        f.probe.fixture = "one-note layer (220 Hz, 8 harmonics); key A3 held 0.1-1.2 s";
        f.probe.seconds = 1.3; f.probe.events = keyEvents({{57, 0.1, 1.2}});
        f.verify = [](Sweep& s) {
            Req q;
            auto& z = s.atValue(0.0f);
            const double c0 = centroid(z.a.mono(), 0.3, 1.0);
            std::vector<std::pair<double, double>> cv;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const auto m = s.obs[i].a.mono();
                q(std::fabs(cents(pitchRange(m, 0.3, 0.7, 80, 1000), 220.0)) < 10.0, "at " + f1(v) + ": pitch stays 220 Hz");
                cv.push_back({v, centroid(m, 0.3, 1.0) / c0});
            }
            std::sort(cv.begin(), cv.end());
            for (std::size_t k = 1; k < cv.size(); ++k) q(cv[k].second > cv[k - 1].second, "colour rises from " + f1(cv[k - 1].first) + " to " + f1(cv[k].first));
            q(cv.back().second > 1.15, "+12: brighter (x" + f3(cv.back().second) + ")");
            q(cv.front().second < 0.87, "-12: darker (x" + f3(cv.front().second) + ")");
            return q.out("FORMANT SHIFT: tone colour moves up/down, pitch stays");
        };
    } else if (n == "OneNote.VelocityTrack") {
        f.probe.fixture = "one-note layer on the piano roll: A3 at velocity 40, then A3 at 127 (playing)";
        f.probe.opts.play = true;
        f.probe.setup = [](Rig& r) {
            forgeSetup(r);
            std::vector<hem::midi::Note> v;
            hem::midi::Note a; a.pitch = 57; a.startTick = 0; a.lengthTicks = 360; a.velocity = 40; v.push_back(a);
            a.startTick = 960; a.velocity = 127; v.push_back(a);
            r.glue->setPianoRoll(v); r.sync();
        };
        f.probe.seconds = 1.6;
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double vt = s.pos[i].v;
                const auto m = s.obs[i].a.mono();
                const double soft = rmsRange(m, 0.1, 0.3), loud = rmsRange(m, 1.1, 1.3);
                const double want = toDb(((1 - vt) + vt * 1.0) / ((1 - vt) + vt * 40.0 / 127.0));
                q(std::fabs(toDb(loud / soft) - want) < 0.3, "at " + f2(vt) + ": loud-soft contrast " + f2(toDb(loud / soft)) + " dB (want " + f2(want) + ")");
            }
            return q.out("VELOCITY TRACK: contrast between a soft and a hard note = 20*log10(((1-vt)+vt*1)/((1-vt)+vt*v)) (+-0.3 dB)");
        };
    } else if (n == "OneNote.RoundRobin") {
        f.probe.fixture = "one-note layer; A3 played 4 times";
        f.probe.seconds = 2.2;
        f.probe.events = keyEvents({{57, 0.1, 0.4}, {57, 0.6, 0.9}, {57, 1.1, 1.4}, {57, 1.6, 1.9}});
        f.verify = [](Sweep& s) {
            Req q;
            const double cts[4] = {0, 4, -4, 8}, gns[4] = {1.0, 0.94, 0.97, 0.91};
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const int rr = int(std::lround(s.pos[i].v));
                const auto m = s.obs[i].a.mono();
                const double p0 = pitchRange(m, 0.15, 0.35, 80, 1000), l0 = rmsRange(m, 0.15, 0.35);
                for (int k = 1; k < 4; ++k) {
                    const double t = 0.1 + 0.5 * k;
                    const int take = k % rr;
                    const double dc = cents(pitchRange(m, t + 0.05, t + 0.25, 80, 1000), p0), dl = toDb(rmsRange(m, t + 0.05, t + 0.25) / l0);
                    q(std::fabs(dc - cts[take]) < 1.5, "RR " + std::to_string(rr) + " hit " + std::to_string(k + 1) + ": " + f1(dc) + " cents (want " + f1(cts[take]) + ")");
                    q(std::fabs(dl - toDb(gns[take])) < 0.3, "RR " + std::to_string(rr) + " hit " + std::to_string(k + 1) + ": " + f2(dl) + " dB (want " + f2(toDb(gns[take])) + ")");
                }
            }
            return q.out("ROUND ROBIN: repeated notes cycle through N slightly different takes (0/+4/-4/+8 cents, 0/-0.5/-0.3/-0.8 dB)");
        };
    } else if (n == "OneNote.MonoPoly") {
        f.probe.fixture = "one-note layer; A3 from 0.1 s, E4 from 0.6 s, both held";
        f.probe.seconds = 1.4; f.probe.events = keyEvents({{57, 0.1, 1.35}, {64, 0.6, 1.35}});
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const bool poly = s.pos[i].v >= 0.5f;
                const auto m = s.obs[i].a.mono();
                const double a = toneAmpRange(m, 0.85, 1.3, 220.0), e = toneAmpRange(m, 0.85, 1.3, midiHz(64));
                if (poly) q(std::fabs(toDb(a / e)) < 6.0, "poly: both notes sound (" + f1(toDb(a / e)) + " dB apart)");
                else q(toDb(a / e) < -30.0, "mono: the first note stops (" + f1(toDb(a / e)) + " dB)");
            }
            return q.out("MONO/POLY: poly holds both notes, mono keeps only the newest");
        };
    } else if (n == "OneNote.RecordInput") {
        f.probe.fixture = "no layer; sound card plays one 220 Hz note 0.2-1.0 s; wait for the instrument; then keys A3 (2.0 s) and E4 (2.7 s)";
        f.probe.setup = nullptr;
        f.probe.seconds = 3.4;
        f.probe.events = [](Rig& r, double t) {
            // The capture ends 0.3 s after the note dies away (~1.4 s); the
            // instrument builds in the background -- wait for it, as a user
            // waits for "Instrument ready".
            if (t >= 1.8 && t < 1.8 + double(kBlock) / kSr) { r.glue->settleForge(r.bus); r.settle(); }
            keyEvents({{57, 2.0, 2.6}, {64, 2.7, 3.3}})(r, t);
        };
        f.probe.input = [](Rig&, float* in, double t, std::size_t n2) {
            static const auto note = [] { std::vector<float> v(sec(0.8), 0.0f); addHarmonicNote(v, 0.0, 0.8, 220.0, 0.35, 8); return v; }();
            for (std::size_t i = 0; i < n2; ++i) {
                const std::int64_t k = std::int64_t((t - 0.2) * kSr) + std::int64_t(i);
                const float v = (k >= 0 && std::size_t(k) < note.size()) ? note[std::size_t(k)] : 0.0f;
                in[2 * i] = in[2 * i + 1] = v;
            }
        };
        f.probe.collect = [](Rig& r, Obs& o) {
            o.num["layers"] = r.glue->forgeBench().layerCount();
            o.num["captured"] = r.glue->forgeBench().hasLayer(0) ? double(r.glue->forgeBench().rawLayer(0).size()) / kSr : 0.0;
            if (std::getenv("HEM_JOB_DEBUG") && r.glue->forgeBench().hasLayer(0)) {
                std::array<std::vector<float>, hem::instruments::ForgeBench::kSlots> layers{};
                layers[0] = r.glue->forgeBench().rawLayer(0);
                const auto& raw = layers[0];
                double pk = 0; std::size_t at = 0; for (std::size_t i = 0; i < raw.size(); ++i) if (double(std::fabs(raw[i])) > pk) { pk = double(std::fabs(raw[i])); at = i; }
                const auto patch = hem::instruments::ForgeBench::build(layers, {}, int(kSr));
                std::printf("DEBUG raw %zu peak %.3f at %zu; zones %zu root %.2f loop %ld-%ld size %zu mode %.0f\n", raw.size(), pk, at, patch.zones.size(),
                            patch.zones.empty() ? 0.0 : double(patch.zones[0].rootHz), patch.zones.empty() ? 0L : long(patch.zones[0].loopStart),
                            patch.zones.empty() ? 0L : long(patch.zones[0].loopEnd), patch.zones.empty() ? std::size_t(0) : patch.zones[0].samples.size(), double(r.bus.get(ParamId::Phys_Mode)));
            }
        };
        f.verify = [](Sweep& s) {
            Req q; auto& on = s.on();
            const auto m = on.a.mono();
            q(on.num["layers"] == 1, "the note was captured into a layer");
            q(on.num["captured"] >= 0.8 && on.num["captured"] < 1.3, "the whole note was captured (" + f2(on.num["captured"]) + " s for a 0.8 s note + its quiet tail)");
            q(std::fabs(cents(pitchRange(m, 2.15, 2.45, 80, 1000), 220.0)) < 10.0, "A3 plays the captured note at 220 Hz");
            q(std::fabs(cents(pitchRange(m, 2.85, 3.15, 80, 1000), midiHz(64))) < 10.0, "E4 plays it at 329.6 Hz");
            q(s.off().num["layers"] == 0, "off: nothing captured");
            return q.out("REC INPUT: one sung/played note becomes a playable instrument in tune across the keys");
        };
    } else if (n == "OneNote.AutoTrim") {
        f.probe.fixture = "one-note layer recorded with 0.3 s of silence before the note; key A3 at 0.1 s";
        f.probe.seconds = 0.9; f.probe.events = keyEvents({{57, 0.1, 0.85}});
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            const double tOn = soundStart(s.on().a.mono(), 0.05, 0.9, 0.1) - 0.1, tOff = soundStart(s.off().a.mono(), 0.05, 0.9, 0.1) - 0.1;
            ev.push_back({"trim on: key to sound", 0.0, tOn}); ev.push_back({"trim off: key to sound", 0.3, tOff});
            q(tOn >= 0 && tOn < 0.015, "on: sound starts " + f1(tOn * 1000) + " ms after the key (want < 15)");
            q(std::fabs(tOff - 0.3) < 0.02, "off: the recorded silence is kept (" + f1(tOff * 1000) + " ms, want 300)");
            return q.out("AUTO-TRIM: the silence before the note is cut, so the key speaks at once", eventsJson(ev));
        };
    } else if (n == "OneNote.LoopCrossfade") {
        f.probe.fixture = "one-note layer from a live-like note (5 Hz vibrato and a fade, so the loop ends never match exactly); key A3 held 3.4 s";
        f.probe.setup = [](Rig& r) {
            std::vector<float> v(sec(1.8), 0.0f);
            for (std::size_t i = sec(0.3); i < v.size(); ++i) {
                const double t = double(i) / kSr - 0.3;
                const double ph = 2.0 * kPi * 220.0 * t + 0.3 * std::sin(2.0 * kPi * 5.0 * t);   // +-1 Hz-ish wobble
                double s2 = 0; for (int k = 1; k <= 8; ++k) s2 += std::sin(k * ph) / k;
                v[i] = float(0.2 * s2 * std::min(1.0, t / 0.005) * std::exp(-0.8 * t));   // and it fades, like a real note
            }
            r.addTrack("note", monoSource(v));
            setp(r, mixer(0, hem::ui::MixerField::Mute), 1.0f); r.sync();
            r.bus.fire(ParamId::OneNote_Layer1); r.sync(); r.settle();
        };
        f.probe.seconds = 3.6; f.probe.events = keyEvents({{57, 0.1, 3.5}});
        f.probe.collect = [](Rig& r, Obs& o) {
            std::array<std::vector<float>, hem::instruments::ForgeBench::kSlots> layers{};
            layers[0] = r.glue->forgeBench().rawLayer(0);
            hem::instruments::ForgeBench::BuildSettings bs;
            bs.autoTrim = r.bus.get(ParamId::OneNote_AutoTrim) >= 0.5f;
            bs.loopCrossfade = r.bus.get(ParamId::OneNote_LoopCrossfade) >= 0.5f;
            bs.formantShift = r.bus.get(ParamId::OneNote_FormantShift);
            const auto patch = hem::instruments::ForgeBench::build(layers, bs, int(kSr));
            if (patch.zones.empty()) return;
            const auto& z = patch.zones[0];
            o.num["looped"] = z.loop ? 1 : 0;
            double pk = 0; for (float v : z.samples) pk = std::max(pk, double(std::fabs(v)));
            double mis = 0;
            const std::int64_t X = std::min<std::int64_t>(std::int64_t(0.001 * kSr), z.loopStart);   // the last 1 ms before the jump
            for (std::int64_t j = 1; j <= X; ++j)
                mis = std::max(mis, double(std::fabs(z.samples[std::size_t(z.loopEnd - j)] - z.samples[std::size_t(z.loopStart - j)])));
            o.num["seam"] = pk > 0 ? mis / pk : 1.0;
        };
        f.verify = [](Sweep& s) {
            Req q;
            // The crossfade's job: make the last moments before the loop end
            // the same as the moments before the loop start, so the jump back
            // is seamless. Read that from the instrument the app built (same
            // raw layer, same settings from the console), and listen that the
            // held note keeps sounding.
            const auto on = s.on().a.mono();
            q(toDb(rmsRange(on, 3.0, 3.4) / rmsRange(on, 0.3, 0.7)) > -12.0, "on: still sounding at 3.0-3.4 s (sustain loop)");
            q(s.on().num["looped"] == 1 && s.off().num["looped"] == 1, "a sustain loop was set in both");
            q(s.on().num["seam"] < 0.05, "on: the last 1 ms before the loop end matches what comes before the loop start (difference " + f3(s.on().num["seam"]) + " of peak)");
            q(s.on().num["seam"] < 0.1 * s.off().num["seam"], "off: it does not (difference " + f3(s.off().num["seam"]) + " of peak)");
            return q.out("LOOP CROSSFADE: the held note loops without a click");
        };
    } else if (n == "OneNote.ForgeExportSfz") {
        f.probe.fixture = "one-note layer (220 Hz = A3)";
        f.probe.seconds = 0.2;
        f.probe.collect = [](Rig& r, Obs& o) {
            const std::string sfz = newestWith(r.dir, ".sfz");
            o.str["sfz"] = sfz;
            if (sfz.empty()) return;
            std::ifstream in(sfz); std::stringstream ss; ss << in.rdbuf(); const std::string t = ss.str();
            const auto k = t.find("pitch_keycenter=");
            o.num["key"] = k == std::string::npos ? -1 : std::atof(t.c_str() + k + 16);
            const auto sp = t.find("sample=");
            if (sp != std::string::npos) {
                std::string file = t.substr(sp + 7, t.find_first_of("\r\n", sp) - sp - 7);
                while (!file.empty() && (file.back() == ' ')) file.pop_back();
                auto w = hem::project::readWav((fs::path(sfz).parent_path() / file).string());
                if (w.numFrames() > 0) o.num["pitch"] = pitchRange(w.channels[0], 0.1, 0.5, 80, 1000);
            }
        };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(!p.str["sfz"].empty(), "an .sfz file was written");
            q(p.num["key"] == 57, "root key 57 (A3) written (got " + f1(p.num["key"]) + ")");
            q(std::fabs(cents(p.num["pitch"], 220.0)) < 5.0, "its sample is the 220 Hz note");
            q(s.notPressed().str["sfz"].empty(), "nothing without the press");
            return q.out("FORGE & EXPORT: an SFZ pack with the right root key and sample");
        };
    } else if (n.rfind("OneNote.Layer", 0) == 0) {
        const int slot = n.back() - '1';
        f.probe.fixture = "track 1 holds one 220 Hz note (muted on the console); key A3 0.1-0.8 s";
        f.probe.setup = [](Rig& r) { forgeSetup(r, false); };
        f.probe.seconds = 0.9; f.probe.events = keyEvents({{57, 0.1, 0.8}});
        f.probe.collect = [slot](Rig& r, Obs& o) { o.num["has"] = r.glue->forgeBench().hasLayer(slot); o.num["mode"] = r.bus.get(ParamId::Phys_Mode); };
        f.verify = [slot](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(p.num["has"] == 1, "layer " + std::to_string(slot + 1) + " holds the note");
            q(p.num["mode"] == 3, "the keyboard now plays the forged instrument");
            q(std::fabs(cents(pitchRange(p.a.mono(), 0.3, 0.6, 80, 1000), 220.0)) < 10.0, "A3 plays it at 220 Hz");
            q(s.notPressed().num["has"] == 0, "empty without the press");
            return q.out("LAYER: loads track 1's note into that layer and plays it in tune");
        };
    }
    return f;
}

// --- Physical models + keyboard --------------------------------------------------
void physSetup(Rig& r, int mode, float drive = 0.0f) {
    setp(r, ParamId::Phys_Mode, float(mode));
    setp(r, ParamId::Phys_HarmonicDrive, drive);
    r.sync();
}
double harmAmp(const std::vector<float>& m, double t0, double t1, double f0, int k) { return toneAmpRange(m, t0, t1, f0 * k); }
double thdOdd(const std::vector<float>& m, double t0, double t1, double f0) {
    const double h1 = harmAmp(m, t0, t1, f0, 1);
    double e = 0; for (int k : {3, 5, 7}) { const double a = harmAmp(m, t0, t1, f0, k); e += a * a; }
    return toDb(std::sqrt(e) / std::max(h1, 1e-12));
}
std::vector<double> pitchTrack(const std::vector<float>& m, double t0, double t1, double win, double hop, double fmin, double fmax) {
    std::vector<double> v;
    for (double t = t0; t + win <= t1; t += hop) v.push_back(pitchRange(m, t, t + win, fmin, fmax));
    return v;
}

Family famPhys(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    const double kOn = 0.05;
    if (n == "Phys.StringTension") {
        f.probe.fixture = "plucked string, factory ring; key A3 at 0.05 s";
        f.probe.setup = [](Rig& r) { physSetup(r, 0); };
        f.probe.seconds = 0.4; f.probe.events = keyEvents({{57, kOn, 0.35}});
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double t = s.pos[i].v, want = 1200.0 * (t - 0.5);
                const double got = cents(pitchRange(s.obs[i].a.mono(), 0.06, 0.16, 60, 1000), 220.0);
                q(std::fabs(got - want) < 8.0, "at " + f2(t) + ": " + f1(got) + " cents (want " + f1(want) + ")");
            }
            return q.out("STRING TENSION: tighter string = higher pitch, ratio 2^(tension-0.5), in tune at 0.5 (+-8 cents)");
        };
    } else if (n == "Phys.PickPosition") {
        f.probe.fixture = "plucked string, long ring; key A2 (110 Hz) at 0.05 s; spectrum of the first 60 ms";
        f.probe.setup = [](Rig& r) { physSetup(r, 0); };
        f.probe.seconds = 0.3; f.probe.events = keyEvents({{45, kOn, 0.25}});
        f.verify = [](Sweep& s) {
            Req q;
            auto& d = s.atValue(0.25f);
            const double ref = rmsRange(d.a.mono(), 0.05, 0.2);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double p = s.pos[i].v;
                const auto m = s.obs[i].a.mono();
                q(toDb(rmsRange(m, 0.05, 0.2) / ref) > -40.0, "at " + f2(p) + ": the string still sounds (" + f1(toDb(rmsRange(m, 0.05, 0.2) / ref)) + " dB)");
                const double f0 = pitchRange(m, 0.052, 0.15, 60, 400);
                int notch = 0;
                if (std::fabs(p - 0.25) < 1e-3 || std::fabs(p - 0.75) < 1e-3) notch = 4;
                if (std::fabs(p - 0.5) < 1e-3) notch = 2;
                if (notch && f0 > 0) {
                    const double hn = harmAmp(m, 0.052, 0.112, f0, notch);
                    const double nb = 0.5 * (harmAmp(m, 0.052, 0.112, f0, notch - 1) + harmAmp(m, 0.052, 0.112, f0, notch + 1));
                    q(toDb(hn / nb) < -15.0, "at " + f2(p) + ": harmonic " + std::to_string(notch) + " cancelled (" + f1(toDb(hn / nb)) + " dB vs neighbours)");
                }
            }
            return q.out("PICK POSITION: picking at 1/k of the string cancels harmonic k (comb notch >= 15 dB); every position sounds");
        };
    } else if (n == "Phys.BodyResonance" || n == "Phys.WoodDamping") {
        const bool body = n == "Phys.BodyResonance";
        f.probe.fixture = std::string("plucked string, long ring; key A2 (110 Hz); ") + (body ? "" : "body resonance 0.5; ") + "transfer measured against body resonance 0";
        f.probe.setup = [](Rig& r) { physSetup(r, 0); };
        f.probe.seconds = 0.5; f.probe.events = keyEvents({{45, kOn, 0.45}});
        f.verify = [body](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const double res = body ? v : 0.5, wood = body ? 0.0 : v;
                Probe flat = s.pr;
                flat.setup = [wood](Rig& r) { physSetup(r, 0); setp(r, ParamId::Phys_WoodDamping, float(wood)); setp(r, ParamId::Phys_BodyResonance, 0.0f); r.sync(); };
                // The control's own render is s.obs[i]; the flat reference shares every other setting.
                const Obs ref = render(s.c, flat, {Pos::How::None, "", 0, nullptr});
                const auto& o = s.obs[i];
                const auto m = o.a.mono(), rm = ref.a.mono();
                const double f0 = pitchRange(rm, 0.06, 0.2, 60, 400);
                std::vector<double> errs;
                for (int k = 1; k * f0 < 4500.0; ++k) {
                    const double a = harmAmp(rm, 0.06, 0.4, f0, k);
                    if (toDb(a / harmAmp(rm, 0.06, 0.4, f0, 1)) < -50.0) continue;
                    const double got = toDb(harmAmp(m, 0.06, 0.4, f0, k) / a);
                    const double want = rbjDb(Rbj::Peak, 200.0 + 1000.0 * res, 0.5 + 6.0 * (1.0 - wood), 12.0 * res, f0 * k);
                    errs.push_back(std::fabs(got - want));
                }
                std::sort(errs.begin(), errs.end());
                const double med = errs.empty() ? 99.0 : errs[errs.size() / 2];
                q(med < 1.0, "at " + f2(v) + ": body curve within " + f2(med) + " dB of the design (peak " + f1(200 + 1000 * res) + " Hz, +" + f1(12 * res) + " dB, Q " + f2(0.5 + 6 * (1 - wood)) + ")");
            }
            return q.out(body ? "BODY RESONANCE: a body peak at 200+1000*r Hz, +12*r dB (median error < 1 dB over the harmonics)"
                              : "WOOD DAMPING: damping widens the body peak, Q = 0.5 + 6*(1-damping) (median error < 1 dB)");
        };
    } else if (n == "Phys.SubWeight") {
        f.probe.fixture = "808 mode; key A2 at 0.05 s";
        f.probe.setup = [](Rig& r) { physSetup(r, 2, 0.3f); };
        f.probe.seconds = 0.3; f.probe.events = keyEvents({{45, kOn, 0.25}});
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::pair<double, double>> lv;   // the five evenly spaced settings
            for (std::size_t i = 0; i < s.pos.size() && i < 5; ++i) lv.push_back({s.pos[i].v, rmsRange(s.obs[i].a.mono(), 0.06, 0.12)});
            std::sort(lv.begin(), lv.end());
            q(toDb(lv.front().second) < -100.0, "at 0: no sub");
            for (std::size_t k = 1; k < lv.size(); ++k) q(lv[k].second > lv[k - 1].second * 1.05, "more sub from " + f2(lv[k - 1].first) + " to " + f2(lv[k].first));
            return q.out("808 SUB WEIGHT: the 808's level rises with the knob (a level control, marked loudness)");
        };
    } else if (n == "Phys.StringRing" || n == "Phys.SubLength") {
        const bool str = n == "Phys.StringRing";
        f.probe.fixture = str ? "plucked string; key A2 (110 Hz) held from 0.05 s" : "808 mode; key A2 (110 Hz) held from 0.05 s";
        f.probe.setup = [str](Rig& r) { physSetup(r, str ? 0 : 2); setp(r, ParamId::Phys_PitchEnvelope, 0.0f); r.sync(); };   // steady pitch, so the 110 Hz can be followed
        f.probe.seconds = 1.6; f.probe.events = keyEvents({{45, kOn, 1.55}});
        f.verify = [str](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, ring = 0.25 * std::pow(48.0, v);
                const auto m = s.obs[i].a.mono();
                // Two equal windows, as far apart as the note is loud enough to measure.
                const double gap = std::clamp(0.6 * ring, 0.1, 1.2);
                const double lost = toDb(harmAmp(m, 0.08, 0.18, 110.0, 1) / std::max(1e-12, harmAmp(m, 0.08 + gap, 0.18 + gap, 110.0, 1)));
                const double got = 60.0 * gap / std::max(lost, 1e-6);
                q(std::fabs(got / ring - 1.0) < 0.12, "at " + f2(v) + ": falls 60 dB in " + f2(got) + " s (want " + f2(ring) + ")");
            }
            return q.out(str ? "STRING RING: a held string falls 60 dB in 0.25 x 48^knob seconds, 0.25 to 12 (+-12 %)"
                             : "808 LENGTH: a held 808 falls 60 dB in 0.25 x 48^knob seconds, 0.25 to 12 (+-12 %)");
        };
    } else if (n == "Phys.HarmonicDrive" || n == "Phys.SubSaturation") {
        const bool drive = n == "Phys.HarmonicDrive";
        f.probe.fixture = std::string("808 mode, pitch envelope 0") + (drive ? "" : ", harmonic drive 0") + "; key A2 at 0.05 s";
        f.probe.setup = [drive](Rig& r) { physSetup(r, 2, drive ? 0.3f : 0.0f); setp(r, ParamId::Phys_PitchEnvelope, 0.0f); r.sync(); };
        f.probe.seconds = 0.2; f.probe.events = keyEvents({{45, kOn, 0.18}});
        f.verify = [drive](Sweep& s) {
            Req q;
            std::vector<std::pair<double, double>> d;
            for (std::size_t i = 0; i < s.pos.size(); ++i) d.push_back({s.pos[i].v, thdOdd(s.obs[i].a.mono(), 0.055, 0.105, 110.0)});
            std::sort(d.begin(), d.end());
            for (std::size_t k = 1; k < d.size(); ++k) q(d[k].second >= d[k - 1].second - 0.5, "distortion " + f1(d[k].second) + " dB at " + f2(d[k].first) + " (never less as it rises)");
            q(d.back().second - d.front().second >= 6.0, "max adds >= 6 dB of harmonics (" + f1(d.back().second - d.front().second) + ")");
            if (drive) {   // the string too: new harmonics, and not one bit of extra ring
                const auto string = [&](float k) {
                    Probe p = s.pr;
                    p.setup = [k](Rig& r) { physSetup(r, 0, k); };
                    p.seconds = 1.6; p.events = keyEvents({{45, 0.05, 1.55}});
                    return render(s.c, p, {Pos::How::None, "", 0, nullptr});
                };
                const Obs clean = string(0.0f), half = string(0.5f), full = string(1.0f);
                const double h = gainFit(half.a, clean.a).residualDb, w = gainFit(full.a, clean.a).residualDb;
                q(h > -45.0 && w > h + 6.0, "string: new harmonics " + f1(h) + " dB at 0.50, " + f1(w) + " dB at 1.00");
                const auto fall = [](const Obs& o) { return toDb(rmsRange(o.a.mono(), 0.7, 0.8) / rmsRange(o.a.mono(), 1.4, 1.5)); };
                q(std::fabs(fall(full) - fall(clean)) < 0.5, "string: rings as long with full drive as with none (" + f1(fall(full)) + " and " + f1(fall(clean)) + " dB lost in 0.7 s)");
            }
            return q.out("DRIVE / SATURATION: odd-harmonic distortion rises with the knob");
        };
    } else if (n == "Phys.FretBuzz") {
        f.probe.fixture = "plucked string, long ring; key A3 at 0.05 s";
        f.probe.setup = [](Rig& r) { physSetup(r, 0); };
        f.probe.seconds = 0.3; f.probe.events = keyEvents({{57, kOn, 0.25}});
        f.verify = [](Sweep& s) {
            Req q;
            auto& z = s.atValue(0.0f);
            std::vector<std::pair<double, double>> nl;
            for (std::size_t i = 0; i < s.pos.size(); ++i) nl.push_back({s.pos[i].v, s.pos[i].v == 0 ? -200.0 : gainFit(s.obs[i].a, z.a).residualDb});
            std::sort(nl.begin(), nl.end());
            for (std::size_t k = 1; k < nl.size(); ++k) q(nl[k].second >= nl[k - 1].second - 0.5, "buzz " + f1(nl[k].second) + " dB at " + f2(nl[k].first) + " (never less)");
            q(nl.back().second > -30.0, "full buzz changes the waveform, not just the level (" + f1(nl.back().second) + " dB of new content)");
            return q.out("FRET BUZZ: adds non-linear rattle to the string (content a gain change cannot explain), more as it rises");
        };
    } else if (n == "Phys.PitchEnvelope") {
        f.probe.fixture = "808 mode, no drive; key A3 (220 Hz) at 0.05 s";
        f.probe.setup = [](Rig& r) { physSetup(r, 2, 0.0f); };
        f.probe.seconds = 0.3; f.probe.events = keyEvents({{57, kOn, 0.25}});
        f.verify = [](Sweep& s) {
            Req q;
            const double tau = -1.0 / std::log(0.9995);   // samples (the design value)
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double e = s.pos[i].v;
                const auto m = s.obs[i].a.mono();
                const double t0 = soundStart(m, 0.02, 0.2, 0.02);   // the note's first sample
                // What a pitch reading over a window should give: the period
                // averaged over the window, weighted by the note's energy
                // (the 808 itself falls 60 dB in the 4 s of the factory LENGTH).
                const double tauAmp = 4.0 * kSr / std::log(1000.0);
                auto envMean = [tau, tauAmp, e](double a, double b) {
                    double num = 0, den = 0; const int na = int(a * kSr), nb = int(b * kSr);
                    for (int j = na; j < nb; ++j) {
                        const double w = std::exp(-2.0 * double(j) / tauAmp);
                        num += w / (1.0 + e * std::exp(-double(j) / tau)); den += w;
                    }
                    return den / num - 1.0;   // back to (ratio - 1)
                };
                const double early = pitchRange(m, t0 + 0.003, t0 + 0.023, 100, 1000);
                const double want = 220.0 * (1.0 + envMean(0.003, 0.023));
                q(std::fabs(cents(early, want)) < 25.0, "at " + f2(e) + ": first 20 ms at " + f1(early) + " Hz (want " + f1(want) + ")");
                const double late = pitchRange(m, t0 + 0.10, t0 + 0.14, 100, 1000), wantL = 220.0 * (1.0 + envMean(0.10, 0.14));
                q(std::fabs(cents(late, wantL)) < 15.0, "at " + f2(e) + ": falls to " + f1(late) + " Hz by 0.1 s (want " + f1(wantL) + ")");
            }
            return q.out("PITCH ENVELOPE: the 808 starts high by (1 + amount x env), env = exp(-t / 41.7 ms), and falls to the key's pitch");
        };
    } else if (n == "Phys.ExciterType") {
        f.probe.fixture = "plucked string, long ring, pick 0.25; key A2 (110 Hz) at 0.05 s";
        f.probe.setup = [](Rig& r) { physSetup(r, 0); };
        f.probe.seconds = 0.2; f.probe.events = keyEvents({{45, kOn, 0.18}});
        f.verify = [](Sweep& s) {
            Req q;
            auto rough = [](const std::vector<float>& m) {
                const double f0 = pitchRange(m, 0.052, 0.15, 60, 400);
                std::vector<double> db;
                for (int k = 1; k <= 11; ++k) {
                    if (k % 4 == 0) continue;
                    const double comb = 2.0 * std::fabs(std::sin(kPi * k * 0.25));
                    db.push_back(toDb(harmAmp(m, 0.051, 0.091, f0, k) / comb) + 6.0 * std::log2(double(k)) * 0.0);
                }
                // remove a straight-line tilt (the string's own low-pass), keep the jaggedness
                const double nn = double(db.size()); double sx = 0, sy = 0, sxx = 0, sxy = 0;
                for (std::size_t i = 0; i < db.size(); ++i) { const double x = double(i); sx += x; sy += db[i]; sxx += x * x; sxy += x * db[i]; }
                const double b = (nn * sxy - sx * sy) / (nn * sxx - sx * sx), a = (sy - b * sx) / nn;
                double e = 0; for (std::size_t i = 0; i < db.size(); ++i) { const double r = db[i] - (a + b * double(i)); e += r * r; }
                return std::sqrt(e / nn);
            };
            const double rOn = rough(s.on().a.mono()), rOff = rough(s.off().a.mono());
            q(rOn < 2.0, "impulse: smooth, even harmonics (jaggedness " + f2(rOn) + " dB)");
            q(rOff > 3.0, "noise: random harmonic levels (jaggedness " + f2(rOff) + " dB)");
            return q.out("EXCITER TYPE: impulse pluck = clean even spectrum, noise pluck = random grain");
        };
    } else if (n == "Phys.GlideTime") {
        f.probe.fixture = "bowed mode; A3 held, E4 pressed at 0.8 s while A3 is down (legato), A3 let go 10 ms later";
        f.probe.setup = [](Rig& r) { physSetup(r, 1, 0.3f); };
        f.probe.seconds = 2.0; f.probe.events = keyEvents({{57, kOn, 0.82}, {64, 0.8, 1.95}});
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            const double fa = 220.0, fb = midiHz(64);
            const double blkT = double(kBlock) / kSr, tOn = std::floor(0.8 / blkT) * blkT;   // E4 lands at this block
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double g = s.pos[i].v, tau = 0.5 * g;
                const auto m = s.obs[i].a.mono();
                // From 100 ms on (A3 lets go 20 ms after E4 and its bow fades over
                // 60 ms -- before that both strings sound), the pitch
                // should follow fb + (fa - fb) * exp(-t / tau).
                double e2 = 0; int cnt = 0;
                const double tEnd = std::min(1.9, tOn + 0.05 + 4.0 * tau + 0.1);
                for (double t = tOn + 0.10; t + 0.02 <= tEnd; t += 0.005) {
                    const double tm = t + 0.01 - tOn;
                    const double want = tau > 0 ? fb + (fa - fb) * std::exp(-tm / tau) : fb;
                    const double got = pitchRange(m, t, t + 0.02, 150, 500);
                    const double c2 = got > 0 ? cents(got, want) : 1200.0;
                    e2 += c2 * c2; ++cnt;
                    if (cnt % 10 == 1) ev.push_back({"glide " + f2(g) + " at " + f1(tm * 1000) + " ms (Hz x1000)", want / 1000.0, got / 1000.0});
                }
                const double rmsC = std::sqrt(e2 / std::max(1, cnt));
                q(rmsC < 20.0, "at " + f2(g) + ": pitch follows the glide curve (tau " + f1(tau * 1000) + " ms) within " + f1(rmsC) + " cents rms");
            }
            return q.out("GLIDE: legato notes slide along fb + (fa - fb) * exp(-t / (glide x 0.5 s)), within 20 cents rms", eventsJson(ev));
        };
    } else if (n.rfind("Phys.Mode", 0) == 0) {
        f.probe.fixture = "key A3 held 0.05-1.5 s (default knobs)";
        f.probe.seconds = 1.6; f.probe.events = keyEvents({{57, kOn, 1.5}});
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const int mode = int(std::lround(s.pos[i].v));
                const auto m = s.obs[i].a.mono();
                if (mode == 0) {
                    q(std::fabs(cents(pitchRange(m, 0.052, 0.092, 60, 1000), 220.0)) < 10.0, "plucked: 220 Hz");
                    const double fell = toDb(rmsRange(m, 1.3, 1.4) / rmsRange(m, 0.06, 0.1));
                    q(fell < -15.0 && fell > -40.0, "plucked: rings, and dies away while held (" + f1(fell) + " dB after 1.3 s)");
                } else if (mode == 1) {
                    q(std::fabs(cents(pitchRange(m, 0.5, 0.8, 60, 1000), 220.0)) < 15.0, "bowed: 220 Hz");
                    q(std::fabs(toDb(rmsRange(m, 1.0, 1.4) / rmsRange(m, 0.3, 0.7))) < 6.0, "bowed: sustains while held");
                } else {
                    const double h1 = harmAmp(m, 0.06, 0.12, 220.0 * 1.05, 1) + harmAmp(m, 0.06, 0.12, 220.0, 1);
                    q(toDb(harmAmp(m, 0.06, 0.12, 440.0, 1) / h1) < -10.0, "808: fundamental dominates");
                    const double p = cents(pitchRange(m, 0.15, 0.2, 100, 1000), 220.0);
                    q(p > -10.0 && p < 100.0, "808: pitch falls to the key (" + f1(p) + " cents)");
                }
            }
            return q.out("MODE: plucked string decays, bowed string sustains, 808 is a pure falling sub tone -- all at the key's pitch");
        };
    }
    return f;
}

Family famKeyboard(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    f.probe.setup = [](Rig& r) { physSetup(r, 0); };
    if (hem::ui::isKeyboardKeyParam(c.p)) {
        const int note = int(c.p) - hem::ui::kKeyboardKeyParamBase;
        f.probe.fixture = "plucked string, long ring; key held from the start";
        f.probe.seconds = 0.35;
        f.verify = [note](Sweep& s) {
            Req q;
            const auto m = s.pressed().a.mono();
            const double want = midiHz(note);
            const double got = pitchRange(m, 0.01, note < 36 ? 0.3 : 0.12, 25, 1200);
            q(std::fabs(cents(got, want)) < 10.0, "MIDI " + std::to_string(note) + ": " + f2(got) + " Hz (want " + f2(want) + ", " + f1(cents(got, want)) + " cents)");
            q(toDb(peakAbs(s.notPressed().a.mono())) < -120.0, "silent when not pressed");
            return q.out("KEY: plays its own note, equal temperament A4 = 440 Hz (+-10 cents)");
        };
    } else if (n == "Keyboard.OctaveMinus" || n == "Keyboard.OctavePlus") {
        const bool up = n == "Keyboard.OctavePlus";
        f.probe.fixture = "plucked string, long ring; key A3 at 0.1 s";
        f.probe.seconds = 0.4; f.probe.events = keyEvents({{57, 0.1, 0.35}});
        f.verify = [up](Sweep& s) {
            Req q;
            const double want = up ? 440.0 : 110.0;
            const double got = pitchRange(s.pressed().a.mono(), 0.11, 0.25, 40, 1200);
            q(std::fabs(cents(got, want)) < 10.0, std::string("A3 now plays ") + f2(got) + " Hz (want " + f2(want) + ")");
            q(std::fabs(cents(pitchRange(s.notPressed().a.mono(), 0.11, 0.25, 40, 1200), 220.0)) < 10.0, "220 Hz without the press");
            return q.out(up ? "OCTAVE +: the keyboard plays an octave higher" : "OCTAVE -: the keyboard plays an octave lower");
        };
    } else if (n == "Keyboard.Pitch.Wheel") {
        f.probe.fixture = "plucked string, long ring; key A3 held from 0.05 s";
        f.probe.seconds = 0.3; f.probe.events = keyEvents({{57, 0.05, 0.28}});
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, want = 200.0 * v;
                const double got = cents(pitchRange(s.obs[i].a.mono(), 0.06, 0.2, 60, 1000), 220.0);
                q(std::fabs(got - want) < 5.0, "wheel " + f2(v) + ": " + f1(got) + " cents (want " + f1(want) + ")");
            }
            return q.out("PITCH WHEEL: bends up to +-2 semitones, 2^(2v/12) (+-5 cents)");
        };
    } else if (n == "Keyboard.Mod.Wheel") {
        f.probe.fixture = "bowed mode; key A3 held 0.05-2.0 s";
        f.probe.setup = [](Rig& r) { physSetup(r, 1, 0.3f); };
        f.probe.seconds = 2.0; f.probe.events = keyEvents({{57, 0.05, 1.98}});
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const auto tr = pitchTrack(s.obs[i].a.mono(), 0.4, 1.9, 0.03, 0.005, 150, 400);
                std::vector<double> c2; for (double p : tr) if (p > 0) c2.push_back(cents(p, 220.0));
                if (c2.size() < 100) { q(false, "pitch track"); continue; }
                std::vector<double> sorted = c2; std::sort(sorted.begin(), sorted.end());
                const double pp = sorted[sorted.size() * 97 / 100] - sorted[sorted.size() * 3 / 100];
                const double mean = std::accumulate(c2.begin(), c2.end(), 0.0) / double(c2.size());
                int zc = 0; for (std::size_t k = 1; k < c2.size(); ++k) if ((c2[k - 1] - mean) * (c2[k] - mean) < 0) ++zc;
                const double rate = zc / 2.0 / (0.005 * double(c2.size()));
                const double want = 100.0 * v;
                q(std::fabs(pp - want) < 5.0 + 0.1 * want, "mod " + f2(v) + ": vibrato " + f1(pp) + " cents peak-to-peak (want " + f1(want) + ")");
                if (v > 0.2) q(std::fabs(rate - 5.5) < 0.5, "mod " + f2(v) + ": vibrato rate " + f2(rate) + " Hz (want 5.5)");
            }
            return q.out("MOD WHEEL: vibrato depth = mod x 100 cents peak-to-peak at 5.5 Hz");
        };
    } else if (n == "Keyboard.ChordMode") {
        f.probe.fixture = "bowed mode; key A3 held 0.05-1.0 s";
        f.probe.setup = [](Rig& r) { physSetup(r, 1, 0.3f); };
        f.probe.seconds = 1.0; f.probe.events = keyEvents({{57, 0.05, 0.98}});
        f.verify = [](Sweep& s) {
            Req q;
            auto lv = [](const std::vector<float>& m, double hz) { return toneAmpRange(m, 0.4, 0.9, hz); };
            const auto on = s.on().a.mono(), off = s.off().a.mono();
            q(std::fabs(toDb(lv(on, midiHz(60)) / lv(on, 220))) < 10.0 && std::fabs(toDb(lv(on, midiHz(64)) / lv(on, 220))) < 10.0, "on: A3 + C4 + E4 (minor triad) all sound");
            q(toDb(lv(off, midiHz(60)) / lv(off, 220)) < -25.0 && toDb(lv(off, midiHz(64)) / lv(off, 220)) < -25.0, "off: only A3");
            return q.out("CHORD MODE: one key plays a minor triad (+3, +7 semitones)");
        };
    } else if (n == "Keyboard.ScaleLock") {
        f.probe.fixture = "plucked string, long ring; key C#4 (off the D-minor scale) held";
        f.probe.seconds = 0.3; f.probe.events = keyEvents({{61, 0.05, 0.28}});
        f.verify = [](Sweep& s) {
            Req q;
            q(std::fabs(cents(pitchRange(s.on().a.mono(), 0.06, 0.2, 60, 1000), midiHz(62))) < 10.0, "on: C#4 snaps to D4");
            q(std::fabs(cents(pitchRange(s.off().a.mono(), 0.06, 0.2, 60, 1000), midiHz(61))) < 10.0, "off: C#4 plays C#4");
            return q.out("SCALE LOCK: keys off D minor play the nearest scale note");
        };
    }
    return f;
}

// --- Beat Forge -------------------------------------------------------------------
// Beat hits: 6 dB jumps (a hat right after an accented hat is only ~7 dB up).
std::vector<double> beatHits(const std::vector<float>& m, double refractory = 0.012) { return hitTimes(m, -50.0, 6.0, refractory); }
std::vector<double> beatHitsRel(const Obs& o) { auto h = beatHits(o.a.mono()); if (!h.empty()) { const double t0 = h[0]; for (auto& t : h) t -= t0; } return h; }
const char* kLaneName[5] = {"808", "hats", "banjo", "slide", "fiddle"};

// Spectral signature of a hit: 1/3-octave band levels (dB, max = 0) of the
// first 80 ms.
std::vector<double> signature(const std::vector<float>& m, double t) {
    const auto spec = magSpectrum(m, t, t + 0.08, 8192);
    std::vector<double> b;
    for (double fc = 31.5; fc < 16000.0; fc *= std::pow(2.0, 1.0 / 3.0)) {
        double e = 0.0;
        for (std::size_t k = 1; k < spec.size(); ++k) {
            const double fr = double(k) * kSr / 8192.0;
            if (fr >= fc / std::pow(2.0, 1.0 / 6.0) && fr < fc * std::pow(2.0, 1.0 / 6.0)) e += spec[k] * spec[k];
        }
        b.push_back(10.0 * std::log10(e + 1e-20));
    }
    const double mx = *std::max_element(b.begin(), b.end());
    for (auto& x : b) x = std::max(x - mx, -60.0);
    return b;
}
double sigDist(const std::vector<double>& a, const std::vector<double>& b) {
    double e = 0; for (std::size_t i = 0; i < a.size(); ++i) e += std::fabs(a[i] - b[i]); return e / double(a.size());
}

struct LaneRef { std::vector<double> sig; double t0 = 0; Stereo audio; };
LaneRef& laneRef(int lane, int step) {
    static std::map<std::pair<int, int>, LaneRef> cache;
    auto key = std::make_pair(lane, step);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    Ctl dummy; dummy.name = "lane-ref";
    Probe p; p.seconds = std::max(0.125 * step + 0.6, 1.8);
    p.setup = [lane, step](Rig& r) { setp(r, hem::ui::beatStepParam(lane, step), 1.0f); r.sync(); };
    const Obs o = render(dummy, p, {});
    LaneRef lr; lr.audio = o.a;
    const auto m = o.a.mono();
    const auto h = beatHits(m, 0.1);
    lr.t0 = h.empty() ? 0.0 : h[0];
    lr.sig = signature(m, lr.t0);
    return cache[key] = lr;
}

void padsOn(Rig& r, std::vector<std::pair<int, int>> pads) { for (auto [l, s2] : pads) setp(r, hem::ui::beatStepParam(l, s2), 1.0f); r.sync(); }

Family famBeat(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    const int pid = int(c.p);
    if (pid >= hem::ui::kBeatStepParamBase && pid < hem::ui::kBeatStepParamBase + hem::ui::kBeatLanes * hem::ui::kBeatSteps) {
        const int lane = (pid - hem::ui::kBeatStepParamBase) / hem::ui::kBeatSteps, step = (pid - hem::ui::kBeatStepParamBase) % hem::ui::kBeatSteps;
        f.probe.fixture = "empty pattern; pad clicked; 120 BPM";
        f.probe.seconds = 0.125 * step + 0.5;
        f.verify = [lane, step](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            const auto m = s.on().a.mono();
            const auto h = beatHits(m, 0.1);   // one note per pad: a bowed attack builds up over ~30 ms
            q(h.size() == 1, "exactly one hit (got " + std::to_string(h.size()) + ")");
            if (!h.empty()) {
                const double t0 = laneRef(lane, 0).t0;
                ev.push_back({std::string(kLaneName[lane]) + " step " + std::to_string(step + 1), 0.125 * step, h[0] - t0});
                q(std::fabs(h[0] - t0 - 0.125 * step) < 0.001, "at step " + std::to_string(step + 1) + ": " + f1((h[0] - t0) * 1000) + " ms (want " + f1(125.0 * step) + ")");
                const auto sig = signature(m, h[0]);
                int best = -1; double bd = 1e9;
                for (int l = 0; l < 5; ++l) { const double d = sigDist(sig, laneRef(l, 0).sig); if (d < bd) { bd = d; best = l; } }
                q(best == lane, std::string("sounds like the ") + kLaneName[lane] + " lane (closest: " + (best >= 0 ? kLaneName[best] : "?") + ")");
            }
            q(toDb(peakAbs(s.off().a.mono())) < -120.0, "off: silent");
            return q.out("PAD: one hit of its own lane exactly on its 1/16 step (+-1 ms)", eventsJson(ev));
        };
        return f;
    }
    if (pid >= hem::ui::kBeatRowParamBase && pid < hem::ui::kBeatRowParamBase + 20) {
        const int lane = (pid - hem::ui::kBeatRowParamBase) / 4, field = (pid - hem::ui::kBeatRowParamBase) % 4;
        if (field == 0 || field == 1) {
            const bool mute = field == 0;
            f.probe.fixture = "one pad per lane: lane k on step 2k+1";
            f.probe.setup = [](Rig& r) { padsOn(r, {{0, 0}, {1, 2}, {2, 4}, {3, 6}, {4, 8}}); };
            f.probe.seconds = 1.8;
            f.verify = [lane, mute](Sweep& s) {
                Req q;
                // The beat bus is a plain sum of the lanes: compare with the lane alone.
                const auto& alone = laneRef(lane, 2 * lane).audio;
                const Stereo& all = s.off().a;
                Stereo want;
                if (mute) { want = all; for (std::size_t i = 0; i < want.frames() && i < alone.frames(); ++i) { want.l[i] -= alone.l[i]; want.r[i] -= alone.r[i]; } }
                else { want = alone; want.l.resize(all.frames(), 0.0f); want.r.resize(all.frames(), 0.0f); }
                Stereo got = s.on().a;
                const double d = diffDb(got, want);
                q(d < -60.0, std::string(mute ? "muted: everything except " : "soloed: only ") + kLaneName[lane] + " (difference " + f1(d) + " dB)");
                return q.out(mute ? "ROW MUTE: that lane drops out, the rest is untouched" : "ROW SOLO: only that lane plays");
            };
        } else if (field == 2) {
            f.probe.fixture = "one pad on step 1 of this lane";
            f.probe.setup = [lane](Rig& r) { padsOn(r, {{lane, 0}}); };
            f.probe.seconds = 0.6;
            f.verify = [](Sweep& s) {
                Req q;
                auto& ref = s.atValue(0.8f);
                const double r0 = rmsRange(ref.a.mono(), 0.0, 0.6);
                for (std::size_t i = 0; i < s.pos.size(); ++i) {
                    const double v = s.pos[i].v, l = rmsRange(s.obs[i].a.mono(), 0.0, 0.6);
                    if (v <= 0) q(toDb(l) < -120.0, "at 0: silent");
                    else q(std::fabs(toDb(l / r0) - toDb(v / 0.8)) < 0.3, "at " + f2(v) + ": " + f2(toDb(l / r0)) + " dB (want " + f2(toDb(v / 0.8)) + ")");
                }
                return q.out("ROW VOLUME: lane level = 20*log10(vol/0.8) dB (+-0.3)");
            };
        } else {
            f.probe.fixture = lane == 0 ? "one pad on step 1 of the 808 lane; 808 pitch envelope 0 (a steady tone to measure)" : "one pad on step 1 of this lane";
            f.probe.setup = [lane](Rig& r) { if (lane == 0) setp(r, ParamId::Phys_PitchEnvelope, 0.0f); padsOn(r, {{lane, 0}}); };
            f.probe.seconds = 0.6;
            f.verify = [lane](Sweep& s) {
                Req q;
                auto& ref = s.atValue(0.0f);
                const auto rm = ref.a.mono();
                for (std::size_t i = 0; i < s.pos.size(); ++i) {
                    const double v = s.pos[i].v, want = 100.0 * v;
                    const auto m = s.obs[i].a.mono();
                    double got = 0.0;
                    if (lane == 1) {
                        // Hats are six square waves: no single pitch. Their spectral
                        // peaks all move by the same ratio: find the shift (5-cent
                        // steps) that lands the reference's 24 strongest peaks
                        // (2-10 kHz) on the shifted spectrum.
                        const auto a = magSpectrum(rm, 0.0, 0.1, 16384), b = magSpectrum(m, 0.0, 0.1, 16384);
                        auto lg = [](const std::vector<double>& sp, double fr) {
                            const double k = fr * 16384.0 / kSr; const std::size_t k0 = std::size_t(k);
                            if (k0 + 1 >= sp.size()) return -30.0;
                            return std::log(1e-9 + sp[k0] + (sp[k0 + 1] - sp[k0]) * (k - double(k0)));
                        };
                        std::vector<std::pair<double, double>> pk;
                        for (std::size_t k = 1; k + 1 < a.size(); ++k) {
                            const double fr = double(k) * kSr / 16384.0;
                            if (fr < 2000.0 || fr > 10000.0) continue;
                            if (a[k] > a[k - 1] && a[k] >= a[k + 1]) pk.push_back({a[k], fr});
                        }
                        std::sort(pk.rbegin(), pk.rend());
                        if (pk.size() > 24) pk.resize(24);
                        // ...and the shifted spectrum's own peaks back onto the
                        // reference (square waves line up at 3/2 too, one way only).
                        std::vector<std::pair<double, double>> pkb;
                        for (std::size_t k = 1; k + 1 < b.size(); ++k) {
                            const double fr = double(k) * kSr / 16384.0;
                            if (fr < 1000.0 || fr > 10000.0) continue;
                            if (b[k] > b[k - 1] && b[k] >= b[k + 1]) pkb.push_back({b[k], fr});
                        }
                        std::sort(pkb.rbegin(), pkb.rend());
                        if (pkb.size() > 24) pkb.resize(24);
                        double best = -1e18; double bc = 0;
                        for (double c2 = -1300.0; c2 <= 1300.0; c2 += 5.0) {
                            const double r2 = std::pow(2.0, c2 / 1200.0);
                            double sc = 0;
                            for (const auto& pr2 : pk)  sc += lg(b, pr2.second * r2);
                            for (const auto& pr2 : pkb) sc += lg(a, pr2.second / r2);
                            if (sc > best) { best = sc; bc = c2; }
                        }
                        got = bc;
                        q(std::fabs(got - want) < 25.0, "at " + f1(v) + ": the metal shifted " + f1(got) + " cents (want " + f1(want) + ")");
                    } else {
                        const double t0 = lane == 0 ? 0.0 : 0.01, t1 = lane == 0 ? 0.3 : 0.08;
                        if (lane == 0) {
                            // The 808 is a sine that dies away in ~0.2 s (a few cycles
                            // at 27 Hz): find its spectral peak instead (fine search,
                            // +-5 semitones around the reference's peak x the ratio).
                            auto peakHz = [](const std::vector<float>& x, double lo, double hi) {
                                double bestA = -1, bestF = lo;
                                for (double fr = lo; fr <= hi; fr *= std::pow(2.0, 1.0 / 1200.0)) {
                                    const double am = toneAmpRange(x, 0.0, 0.3, fr);
                                    if (am > bestA) { bestA = am; bestF = fr; }
                                }
                                return bestF;
                            };
                            const double fr0 = peakHz(rm, 40.0, 80.0);
                            const double guess = fr0 * std::pow(2.0, v / 12.0);
                            got = cents(peakHz(m, guess / std::pow(2.0, 5.0 / 12.0), guess * std::pow(2.0, 5.0 / 12.0)), fr0);
                        } else {
                            got = cents(pitchRange(m, t0, t1, 20, 2000), pitchRange(rm, t0, t1, 20, 2000));
                        }
                        q(std::fabs(got - want) < 10.0, "at " + f1(v) + ": " + f1(got) + " cents (want " + f1(want) + ")");
                    }
                }
                return q.out("ROW PITCH: the lane is re-tuned by the knob's semitones (pitched lanes +-10 cents, hats +-25 cents)");
            };
        }
        return f;
    }
    auto hats = [](int count) { return [count](Rig& r) { std::vector<std::pair<int, int>> v; for (int k = 0; k < count; ++k) v.push_back({1, k}); padsOn(r, v); }; };
    if (n == "Beat.Swing") {
        f.probe.fixture = "hats on steps 1-8";
        f.probe.setup = hats(8); f.probe.seconds = 1.2;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, frac = std::clamp((v - 0.5) / 0.25, 0.0, 1.0);
                const auto h = beatHitsRel(s.obs[i]);
                q(h.size() == 8, "at " + f2(v) + ": 8 hits");
                for (std::size_t k = 1; k < h.size(); ++k) {
                    const double want = 0.125 * double(k) + ((k % 2) ? frac * 0.0625 : 0.0);
                    ev.push_back({"swing " + f2(v) + " hit " + std::to_string(k + 1), want, h[k]});
                    q(std::fabs(h[k] - want) < 0.001, "at " + f2(v) + " hit " + std::to_string(k + 1) + ": " + f2((h[k] - 0.125 * double(k)) * 1000) + " ms late (want " + f2((want - 0.125 * double(k)) * 1000) + ")");
                }
            }
            return q.out("SWING: odd 1/16s play (swing-0.5)/0.25 x half a step late (+-1 ms)", eventsJson(ev));
        };
    } else if (n == "Beat.VelocityAccent") {
        f.probe.fixture = "hats on steps 1-8";
        f.probe.setup = hats(8); f.probe.seconds = 1.2;
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double a = s.pos[i].v;
                const auto m = s.obs[i].a.mono();
                auto lvl = [&](int k) { return rmsRange(m, 0.125 * k, 0.125 * k + 0.004 + double(s.obs[i].latency) / kSr); };
                const double down = 0.5 * (lvl(0) + lvl(4)), up = (lvl(1) + lvl(2) + lvl(3) + lvl(5) + lvl(6) + lvl(7)) / 6.0;
                const double want = toDb((0.5 + 0.45 * a) / 0.5);
                q(std::fabs(toDb(down / up) - want) < 0.3, "at " + f2(a) + ": downbeats " + f2(toDb(down / up)) + " dB louder (want " + f2(want) + ")");
            }
            return q.out("ACCENT: quarter-note downbeats louder by 20*log10(1 + 0.9 x accent) dB (+-0.3)");
        };
    } else if (n == "Beat.RollFlam") {
        f.probe.fixture = "808 lane, one pad on step 1";
        f.probe.setup = [](Rig& r) { padsOn(r, {{0, 0}}); }; f.probe.seconds = 0.5;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            auto& z = s.atValue(0.0f);
            const auto zm = z.a.mono();
            const std::size_t lat = std::size_t(z.latency);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double r = s.pos[i].v;
                const auto m = s.obs[i].a.mono();
                std::size_t first = m.size();
                for (std::size_t k = 0; k < m.size(); ++k) if (std::fabs(m[k] - zm[k]) > 1e-6f) { first = k; break; }
                if (r <= 0) { q(first == m.size(), "at 0: no repeat"); continue; }
                const double d = double(first - lat) / kSr, want = r * 0.0625;
                ev.push_back({"roll " + f2(r), want, d});
                q(std::fabs(d - want) < 0.0005, "at " + f2(r) + ": repeat at " + f2(d * 1000) + " ms (want " + f2(want * 1000) + ")");
                // After the repeat the 808 restarts at 0.6 x the level: compare with a
                // fresh hit, from 5 ms on (the cut first hit glides out in 2 ms).
                double xy = 0, yy = 0;
                for (std::size_t k = sec(0.005); k < sec(0.035) && first + k < m.size(); ++k) { xy += double(m[first + k]) * double(zm[lat + k]); yy += double(zm[lat + k]) * double(zm[lat + k]); }
                const double g = yy > 0 ? xy / yy : 0;
                q(std::fabs(toDb(g) - toDb(0.6)) < 0.3, "at " + f2(r) + ": repeat " + f2(toDb(g)) + " dB (want -4.44)");
            }
            return q.out("ROLL/FLAM: a softer repeat (x0.6) roll x half a step after the hit (+-0.5 ms)", eventsJson(ev));
        };
    } else if (n == "Beat.Probability") {
        f.probe.fixture = "hats on all 32 steps; 2 bars (64 steps, render stops before step 65)";
        f.probe.setup = hats(32); f.probe.seconds = 7.98;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::pair<double, double>> cv;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double p = s.pos[i].v;
                const double cnt = double(beatHits(s.obs[i].a.mono(), 0.06).size());
                cv.push_back({p, cnt});
                if (p >= 0.999) q(cnt == 64, "at 1: all 64 steps play");
                else if (p <= 0.0) q(cnt == 0, "at 0: none play");
                else q(std::fabs(cnt / 64.0 - p) < 0.15, "at " + f2(p) + ": " + f1(cnt) + " of 64 play (want about " + f1(64 * p) + ")");
            }
            std::sort(cv.begin(), cv.end());
            for (std::size_t k = 1; k < cv.size(); ++k) q(cv[k].second >= cv[k - 1].second, "never fewer hits as it rises");
            return q.out("PROBABILITY: the share of steps that play = probability (+-0.15 over 64 steps)");
        };
    } else if (n == "Beat.Humanize") {
        f.probe.fixture = "hats on steps 1-16";
        f.probe.setup = hats(16); f.probe.seconds = 2.1;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            auto& z = s.atValue(0.0f);
            const auto hz = beatHits(z.a.mono());
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double h = s.pos[i].v;
                const auto t = beatHits(s.obs[i].a.mono());
                q(t.size() == hz.size() && t.size() == 16, "at " + f2(h) + ": 16 hits");
                double mx = 0, mn = 0;
                for (std::size_t k = 0; k < std::min(t.size(), hz.size()); ++k) {
                    const double o = t[k] - hz[k];
                    mx = std::max(mx, o); mn = std::min(mn, o);
                    ev.push_back({"humanize " + f2(h) + " hit " + std::to_string(k + 1), 0.0, o});
                }
                q(mn > -0.0003, "at " + f2(h) + ": never early (" + f2(mn * 1000) + " ms)");
                q(mx <= h * 0.0075 + 0.0003, "at " + f2(h) + ": at most " + f2(h * 7.5) + " ms late (got " + f2(mx * 1000) + ")");
                if (h >= 0.25) q(mx > 0.0005, "at " + f2(h) + ": the timing really moves");
            }
            return q.out("HUMANIZE: each hit drifts late by up to humanize x 6% of a step (7.5 ms at 120 BPM), never early", eventsJson(ev));
        };
    } else if (n == "Beat.GenCountryTrap") {
        f.probe.fixture = "empty pattern; press the generator; then each lane soloed";
        f.probe.seconds = 3.98;
        f.probe.collect = [](Rig& r, Obs& o) {
            const auto& bp = r.glue->beatPattern();
            std::set<int> steps;
            for (int l = 0; l < 5; ++l) {
                int cnt = 0, runs = 0; bool prev = false;
                for (int k = 0; k < 32; ++k) {
                    const bool on = bp.row(static_cast<hem::midi::DrumLane>(l)).steps[std::size_t(k)].on;
                    if (on) { ++cnt; steps.insert(k); if (!prev) ++runs; }
                    prev = on;
                }
                o.num[std::string("lane") + std::to_string(l)] = cnt;
                o.num[std::string("runs") + std::to_string(l)] = runs;
            }
            o.num["steps"] = double(steps.size());
        };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(p.num["lane0"] >= 2, "808 lane has hits (" + f1(p.num["lane0"]) + ")");
            q(p.num["lane1"] >= 8, "hat lane rolls (" + f1(p.num["lane1"]) + " hits)");
            // Every programmed pad is heard: play the generated pattern one lane
            // at a time (row SOLO) and count that lane's hits. The generator's
            // first press is always the same pattern, so the solo runs hear
            // the very pattern checked above.
            for (int l = 0; l < hem::ui::kBeatLanes; ++l) {
                Probe solo = s.pr;
                solo.setup = [l](Rig& r) { setp(r, ParamId::Phys_SubLength, 0.0f); r.bus.fire(ParamId::Beat_GenerateCountryTrap); r.sync(); setp(r, hem::ui::beatRowParam(l, hem::ui::BeatRowField::Solo), 1.0f); r.sync(); };
                const Obs o = s.custom(solo, 0.0f);
                const double pads = p.num[std::string("lane") + std::to_string(l)], runs = p.num[std::string("runs") + std::to_string(l)];
                const double hits = double(beatHits(o.a.mono(), 0.06).size());
                // A note held into the next step (bowed fiddle) can merge with it; the 808 is short here.
                const bool ok = l == 1 ? hits == pads : (hits >= runs && hits <= pads);
                q(ok, std::string(kLaneName[l]) + ": " + f1(hits) + " hits for " + f1(pads) + " pads");
            }
            return q.out("GENERATE: a country-trap pattern (808 + rolling hats, no snare/piano lanes exist) that plays");
        };
    } else if (n == "Beat.StepResolution") {
        f.probe.fixture = "hats on steps 1-8";
        f.probe.setup = hats(8); f.probe.seconds = 2.2;
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const int res = int(std::lround(s.pos[i].v));
                const double step = res <= 0 ? 0.25 : (res >= 2 ? 0.0625 : 0.125);
                const auto h = beatHitsRel(s.obs[i]);
                q(h.size() >= 8, "at " + std::to_string(res) + ": 8 hits");
                for (std::size_t k = 1; k < std::min<std::size_t>(h.size(), 8); ++k)
                    q(std::fabs(h[k] - step * double(k)) < 0.001, "res " + std::to_string(res) + " hit " + std::to_string(k + 1) + " at " + f1(h[k] * 1000) + " ms (want " + f1(step * double(k) * 1000) + ")");
            }
            return q.out("STEP RESOLUTION: steps are 1/8 (250 ms), 1/16 (125 ms), 1/32 (62.5 ms) at 120 BPM (+-1 ms)");
        };
    } else if (n == "Beat.PatternLength") {
        f.probe.fixture = "one hat on step 1";
        f.probe.setup = [](Rig& r) { padsOn(r, {{1, 0}}); }; f.probe.seconds = 4.2;
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const int L = int(std::lround(s.pos[i].v));
                const auto h = beatHitsRel(s.obs[i]);
                const std::size_t want = std::size_t(std::floor(4.1 / (0.125 * L))) + 1;
                q(h.size() == want, "length " + std::to_string(L) + ": " + std::to_string(h.size()) + " repeats in 4.1 s (want " + std::to_string(want) + ")");
                for (std::size_t k = 1; k < h.size(); ++k) q(std::fabs(h[k] - 0.125 * L * double(k)) < 0.001, "length " + std::to_string(L) + " repeat " + std::to_string(k) + " on time");
            }
            return q.out("PATTERN LENGTH: the pattern repeats every length x 1/16");
        };
    }
    return f;
}

// --- Piano roll ---------------------------------------------------------------------
std::vector<hem::midi::Note> notesAt(std::vector<std::tuple<int, int, int, int>> v) {   // pitch, tick, len, vel
    std::vector<hem::midi::Note> o;
    for (auto [p, t, l, vel] : v) { hem::midi::Note n; n.pitch = std::uint8_t(p); n.startTick = t; n.lengthTicks = l; n.velocity = std::uint8_t(vel); o.push_back(n); }
    return o;
}
void rollSetup(Rig& r, std::vector<hem::midi::Note> notes) {
    setp(r, ParamId::Phys_StringRing, 0.0f);   // short notes, so each one can be told from the last
    r.glue->setPianoRoll(std::move(notes));
    r.sync();
}
constexpr double kTick = 60.0 / 120.0 / 480.0;   // seconds per tick at 120 BPM

Family famPiano(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    if (n == "Piano.Quantize") {
        const int off[8] = {0, 25, 40, 20, 50, 30, 45, 35};
        f.probe.fixture = "8 notes every 1/8, played 20-50 ticks late";
        f.probe.setup = [off](Rig& r) { std::vector<std::tuple<int, int, int, int>> v; for (int k = 0; k < 8; ++k) v.push_back({k % 2 ? 64 : 57, 240 * k + off[k], 100, 100}); rollSetup(r, notesAt(v)); };
        f.probe.seconds = 2.1;
        f.verify = [off](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const auto h = onsetsRel(s.obs[i], -50.0);
                q(h.size() == 8, "at " + f2(v) + ": 8 notes");
                for (std::size_t k = 1; k < h.size(); ++k) {
                    const double want = 0.25 * double(k) + (1.0 - v) * off[k] * kTick;
                    ev.push_back({"q " + f2(v) + " note " + std::to_string(k + 1), want, h[k]});
                    q(std::fabs(h[k] - want) < 0.0015, "at " + f2(v) + " note " + std::to_string(k + 1) + ": " + f2((h[k] - 0.25 * double(k)) * 1000) + " ms off grid (want " + f2((want - 0.25 * double(k)) * 1000) + ")");
                }
            }
            return q.out("QUANTIZE: notes pulled to the 1/16 grid by the amount, (1 - q) x lateness left (+-1.5 ms)", eventsJson(ev));
        };
    } else if (n == "Piano.Strum") {
        f.probe.fixture = "A3+C4+E4 chord at beat 1";
        f.probe.setup = [](Rig& r) { rollSetup(r, notesAt({{57, 0, 400, 100}, {60, 0, 400, 100}, {64, 0, 400, 100}})); };
        f.probe.seconds = 0.5;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            // Each chord note alone (same synth, fresh): the strummed chord is
            // their sum, each shifted by its strum delay. Peel the notes off in
            // order and find each one's delay by cross-correlation.
            std::array<std::vector<float>, 3> solo;
            for (int k = 0; k < 3; ++k) {
                Probe one = s.pr;
                const int pitch = k == 0 ? 57 : (k == 1 ? 60 : 64);
                one.setup = [pitch](Rig& r) { rollSetup(r, notesAt({{pitch, 0, 400, 100}})); };
                solo[std::size_t(k)] = s.custom(one, 0.0f).a.mono();
            }
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                std::vector<float> res = s.obs[i].a.mono();
                for (std::size_t j = 0; j < res.size() && j < solo[0].size(); ++j) res[j] -= solo[0][j];
                for (int k = 1; k < 3; ++k) {
                    const auto& x = solo[std::size_t(k)];
                    double best = -1e18; std::size_t bl = 0;
                    for (std::size_t lag = 0; lag < sec(0.15); ++lag) {
                        double c2 = 0;
                        for (std::size_t j = 0; j + lag < res.size() && j < sec(0.2); ++j) c2 += double(res[j + lag]) * double(x[j]);
                        if (c2 > best) { best = c2; bl = lag; }
                    }
                    for (std::size_t j = 0; j + bl < res.size() && j < x.size(); ++j) res[j + bl] -= x[j];
                    const double tk = double(bl) / kSr, want = k * v * 48.0 * kTick;
                    ev.push_back({"strum " + f2(v) + " note " + std::to_string(k + 1), want, tk});
                    q(std::fabs(tk - want) < 0.002, "at " + f2(v) + ": note " + std::to_string(k + 1) + " " + f1(tk * 1000) + " ms after the first (want " + f1(want * 1000) + ")");
                }
                const auto mm = s.obs[i].a.mono();
                const double left = toDb(rms(res.data(), res.size()) / std::max(1e-12, rms(mm.data(), mm.size())));
                q(left < -40.0, "at " + f2(v) + ": nothing else is left over (" + f1(left) + " dB: the chord is exactly its 3 notes)");
            }
            return q.out("STRUM: chord notes roll low to high, k x strum x 1/10 beat apart (+-2 ms, found by peeling each note off the mix)", eventsJson(ev));
        };
    } else if (n == "Piano.Humanize") {
        f.probe.fixture = "8 notes exactly every 1/8";
        f.probe.setup = [](Rig& r) { std::vector<std::tuple<int, int, int, int>> v; for (int k = 0; k < 8; ++k) v.push_back({k % 2 ? 64 : 57, 240 * k, 100, 100}); rollSetup(r, notesAt(v)); };
        f.probe.seconds = 2.1;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            auto& z = s.atValue(0.0f);
            const auto hz = hitTimes(z.a.mono(), -50.0);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double h = s.pos[i].v;
                const auto t = hitTimes(s.obs[i].a.mono(), -50.0);
                q(t.size() == 8 && hz.size() == 8, "at " + f2(h) + ": 8 notes");
                double mx = 0;
                for (std::size_t k = 0; k < std::min(t.size(), hz.size()); ++k) {
                    mx = std::max(mx, std::fabs(t[k] - hz[k]));
                    ev.push_back({"humanize " + f2(h) + " note " + std::to_string(k + 1), 0.0, t[k] - hz[k]});
                }
                q(mx <= h * 24.0 * kTick + 0.0015, "at " + f2(h) + ": within +-" + f1(h * 25) + " ms (got " + f2(mx * 1000) + ")");
                if (h >= 0.5) q(mx > 0.002, "at " + f2(h) + ": the timing really moves");
            }
            return q.out("HUMANIZE: each note wobbles by up to +-humanize x 1/20 beat", eventsJson(ev));
        };
    } else if (n == "Piano.Swing") {
        f.probe.fixture = "8 notes exactly on every 1/16";
        f.probe.setup = [](Rig& r) { std::vector<std::tuple<int, int, int, int>> v; for (int k = 0; k < 8; ++k) v.push_back({k % 2 ? 64 : 57, 120 * k, 60, 100}); rollSetup(r, notesAt(v)); };
        f.probe.seconds = 1.2;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, frac = std::clamp((v - 0.5) / 0.25, 0.0, 1.0);
                const auto h = onsetsRel(s.obs[i], -50.0);
                q(h.size() == 8, "at " + f2(v) + ": 8 notes");
                for (std::size_t k = 1; k < h.size(); ++k) {
                    const double want = 0.125 * double(k) + ((k % 2) ? frac * 60.0 * kTick : 0.0);
                    ev.push_back({"swing " + f2(v) + " note " + std::to_string(k + 1), want, h[k]});
                    q(std::fabs(h[k] - want) < 0.0015, "at " + f2(v) + " note " + std::to_string(k + 1) + ": " + f2((h[k] - 0.125 * double(k)) * 1000) + " ms late (want " + f2((want - 0.125 * double(k)) * 1000) + ")");
                }
            }
            return q.out("SWING: odd 1/16 notes land up to half a 1/16 late (+-1.5 ms)", eventsJson(ev));
        };
    } else if (n == "Piano.Draw" || n == "Piano.Erase" || n == "Piano.Chord") {
        f.probe.fixture = "roll holds A3 at beat 1 and D4 at beat 2; after choosing the tool, one click: ERASE on the D4, DRAW/CHORD on F4 at beat 3";
        f.probe.setup = [](Rig& r) { rollSetup(r, notesAt({{57, 0, 200, 100}, {62, 480, 200, 100}})); };
        f.probe.seconds = 1.5;
        f.probe.afterAct = [](Rig& r) {
            const int tool = int(std::lround(r.bus.get(ParamId::Piano_Tool)));
            hem::ui::PianoRollEditor ed;
            const int pitch = tool == 1 ? 62 : 65, col = tool == 1 ? 4 : 8;
            const double colW = double(hem::ui::PianoRollEditor::kGridW) / (std::max(3840, int(r.glue->rollLoopTicks())) / 120);
            const double x = hem::ui::PianoRollEditor::kGridX + (col + 0.5) * colW;
            const double y = hem::ui::PianoRollEditor::kGridY + (hem::ui::PianoRollEditor::kRows - 1 - (pitch - ed.lowPitch()) + 0.5) * hem::ui::PianoRollEditor::kRowH;
            ed.press(*r.glue, r.bus, x, y);
            ed.release();
            r.sync();
        };
        f.probe.collect = [](Rig& r, Obs& o) {
            int d4 = 0, f4 = 0, at960 = 0;
            for (const auto& nn : r.glue->pianoRoll()) {
                if (nn.pitch == 62 && nn.startTick == 480) ++d4;
                if (nn.pitch == 65 && nn.startTick == 960) ++f4;
                if (nn.startTick == 960) ++at960;
            }
            o.num["d4"] = d4; o.num["f4"] = f4; o.num["at960"] = at960;
        };
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const int tool = int(std::lround(s.pos[i].v));
                auto& o = s.obs[i];
                const auto m = o.a.mono();
                if (tool == 1) {
                    q(o.num["d4"] == 0, "ERASE: the D4 note is gone");
                    q(toneAmpRange(m, 0.5, 0.6, midiHz(62)) < 0.05 * toneAmpRange(m, 0.0, 0.1, midiHz(57)), "ERASE: no D4 heard at beat 2");
                } else if (tool == 0) {
                    q(o.num["f4"] == 1 && o.num["at960"] == 1, "DRAW: one F4 note at beat 3");
                    q(std::fabs(cents(pitchRange(m, 1.0, 1.04, 100, 1000), midiHz(65))) < 15.0, "DRAW: F4 heard at beat 3");
                } else {
                    q(o.num["f4"] == 1 && o.num["at960"] == 3, "CHORD: a 3-note chord at beat 3 (got " + f1(o.num["at960"]) + " notes)");
                }
            }
            return q.out("TOOLS: DRAW adds one note, CHORD adds a 3-note chord, ERASE removes the clicked note -- heard in playback");
        };
    } else if (n == "Piano.Velocity") {
        f.probe.fixture = "A3 at velocity 40 (beat 1) and A3 at velocity 120 (beat 3)";
        // No drive: it presses the hard note down.
        f.probe.setup = [](Rig& r) { setp(r, ParamId::Phys_HarmonicDrive, 0.0f); rollSetup(r, notesAt({{57, 0, 200, 40}, {57, 960, 200, 120}})); };
        f.probe.seconds = 1.4;
        f.verify = [](Sweep& s) {
            Req q;
            auto contrast = [](const std::vector<float>& m) { return toDb(rmsRange(m, 1.0, 1.06) / rmsRange(m, 0.0, 0.06)); };
            q(std::fabs(contrast(s.on().a.mono()) - toDb(120.0 / 40.0)) < 0.5, "on: hard note " + f2(contrast(s.on().a.mono())) + " dB louder (want 9.54)");
            q(std::fabs(contrast(s.off().a.mono())) < 0.3, "off: both the same level (" + f2(contrast(s.off().a.mono())) + " dB)");
            return q.out("VELOCITY: on = note velocities shape the level (20*log10(v2/v1)), off = all equal");
        };
    } else if (n == "Piano.Arp") {
        f.probe.fixture = "A3+C4+E4 chord, 1 beat long";
        f.probe.setup = [](Rig& r) { rollSetup(r, notesAt({{57, 0, 480, 100}, {60, 0, 480, 100}, {64, 0, 480, 100}})); };
        f.probe.seconds = 0.7;
        f.verify = [](Sweep& s) {
            Req q;
            std::vector<std::tuple<std::string, double, double>> ev;
            const auto on = s.on().a.mono();
            const auto h = onsetsRel(s.on(), -50.0);
            q(h.size() == 4, "on: 4 notes in the beat (got " + std::to_string(h.size()) + ")");
            const int seq[4] = {57, 60, 64, 57};
            const double t0 = hitTimes(on, -50.0).empty() ? 0 : hitTimes(on, -50.0)[0];
            for (std::size_t k = 0; k < h.size() && k < 4; ++k) {
                ev.push_back({"arp note " + std::to_string(k + 1), 0.125 * double(k), h[k]});
                q(std::fabs(h[k] - 0.125 * double(k)) < 0.0015, "on: note " + std::to_string(k + 1) + " at " + f1(h[k] * 1000) + " ms (want " + f1(125.0 * double(k)) + ")");
                q(std::fabs(cents(pitchRange(on, t0 + h[k] + 0.003, t0 + h[k] + 0.04, 100, 1000), midiHz(seq[k]))) < 15.0, "on: note " + std::to_string(k + 1) + " is MIDI " + std::to_string(seq[k]));
            }
            q(onsetsRel(s.off(), -50.0).size() == 1, "off: the chord plays at once");
            return q.out("ARPEGGIATOR: the chord plays as rising 1/16 notes (125 ms apart at 120 BPM)", eventsJson(ev));
        };
    } else if (n == "Piano.Extract") {
        Ctl x = c; x.name = "Riff.ExtractAudioToMidi";
        return famRiff(x);
    }
    return f;
}

// --- ACE-Step (stand-in server with the documented ACE-Step 1.5 API) -------------
std::string field(const std::string& body, const std::string& name) { return hem::test::fakeace::fieldOf(body, name); }
bool hasField(const std::string& body, const std::string& name) { return body.find("name=\"" + name + "\"") != std::string::npos; }

void aceLaunch(Rig& r) {
    r.bus.fire(ParamId::Ace_LaunchArrangementTask);
    r.files(); r.settle();
}
void aceSettleAll(Rig& r) { for (int i = 0; i < 20; ++i) r.settle(); }

int classHz(const std::string& cls) {
    static const char* classes[] = {"vocals", "guitar", "strings", "bass", "drums", "woodwinds", "percussion", "synth", "backing_vocals"};
    for (int i = 0; i < 9; ++i) if (cls == classes[i]) return 300 + 50 * i;
    return 220;
}

Family famAce(const Ctl& c) {
    Family f;
    const std::string& n = c.name;
    f.probe.seconds = 0.3;
    auto withBody = [](Rig&, Obs& o) { o.str["body"] = hem::test::fakeace::lastBody(); };
    auto launchAfter = [](Rig& r) { aceLaunch(r); };
    if (n == "Ace.InferenceSteps" || n == "Ace.GuidanceScale" || n == "Ace.Duration") {
        const std::string fld = n == "Ace.InferenceSteps" ? "inference_steps" : (n == "Ace.GuidanceScale" ? "guidance_scale" : "audio_duration");
        f.probe.fixture = "knob set, then LAUNCH; read the request the server received";
        f.probe.afterAct = launchAfter; f.probe.collect = withBody;
        f.verify = [fld](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, got = std::atof(field(s.obs[i].str["body"], fld).c_str());
                q(std::fabs(got - v) < (fld == "guidance_scale" ? 0.01 : 0.5), fld + " = " + f2(got) + " (want " + f2(v) + ")");
            }
            return q.out("ACE knob: the request field " + fld + " carries the knob's value");
        };
    } else if (n == "Ace.AudioCoverStrength" || n == "Ace.AudioInfluence") {
        const bool cover = n == "Ace.AudioCoverStrength";
        f.probe.fixture = "riff on track 1; knob set, then LAUNCH";
        f.probe.setup = [](Rig& r) { r.addTrack("riff", monoSource(sine(220.0, 0.2, 1.0))); };
        f.probe.afterAct = launchAfter; f.probe.collect = withBody;
        f.verify = [cover](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v;
                const std::string& b = s.obs[i].str["body"];
                const double want = cover ? v * 0.5 : 0.5 * v;
                const bool riff = cover ? true : v > 0.0;
                q(std::fabs(std::atof(field(b, "audio_cover_strength").c_str()) - want) < 0.001, "at " + f2(v) + ": cover strength " + field(b, "audio_cover_strength") + " (want " + f3(want) + ")");
                q(hasField(b, "src_audio") == riff && field(b, "task_type") == (riff ? "cover" : "text2music"), "at " + f2(v) + (riff ? ": the riff is sent, task cover" : ": no riff, task text2music"));
            }
            return q.out(cover ? "COVER STRENGTH: sent as cover x influence" : "AUDIO INFLUENCE: 0 = text only; above 0 the riff is sent and followed by cover x influence");
        };
    } else if (n.rfind("Ace.Tag.", 0) == 0) {
        static const std::map<std::string, std::string> tag = {
            {"Ace.Tag.CountryTrapCrossover", "country trap crossover"}, {"Ace.Tag.DeeringElectricBanjo", "Deering electric banjo"},
            {"Ace.Tag.AcousticSlideGuitar", "acoustic slide guitar"}, {"Ace.Tag.Fiddle", "fiddle"}, {"Ace.Tag.Deep808SubBass", "deep 808 sub bass"},
            {"Ace.Tag.TrapHiHats", "crisp trap hi-hats"}, {"Ace.Tag.NoSnare", "no snare"}, {"Ace.Tag.NoPiano", "no piano"},
            {"Ace.Tag.CleanDryCloseMicMaleLeadVocal", "clean dry close-mic male lead vocal"}, {"Ace.Tag.NoBackingVocals", "no backing vocals"}};
        const std::string t = tag.count(n) ? tag.at(n) : "?";
        f.probe.fixture = "chip toggled, then LAUNCH";
        f.probe.afterAct = launchAfter; f.probe.collect = withBody;
        f.verify = [t](Sweep& s) {
            Req q;
            auto has = [&](const std::string& b) { const std::string p = ", " + field(b, "prompt") + ","; return p.find(", " + t + ",") != std::string::npos; };
            q(has(s.on().str["body"]), "on: prompt has \"" + t + "\"");
            q(!has(s.off().str["body"]), "off: prompt lacks it");
            return q.out("TAG CHIP: adds exactly its tag to the prompt");
        };
    } else if (n == "Ace.Preset.CountryTrap" || n == "Ace.Preset.InstrumentalOnly" || n == "Ace.ClearTags") {
        const std::string want = n == "Ace.Preset.CountryTrap"
            ? "country trap crossover, Deering electric banjo, acoustic slide guitar, fiddle, deep 808 sub bass, crisp trap hi-hats, no snare, no piano, clean dry close-mic male lead vocal, no backing vocals"
            : (n == "Ace.Preset.InstrumentalOnly"
               ? "country trap crossover, Deering electric banjo, acoustic slide guitar, fiddle, deep 808 sub bass, crisp trap hi-hats, no snare, no piano, instrumental, no vocals"
               : "");
        f.probe.fixture = n == "Ace.ClearTags" ? "Country-Trap preset first; then the button, then LAUNCH" : "the button, then LAUNCH";
        if (n == "Ace.ClearTags") f.probe.setup = [](Rig& r) { r.bus.fire(ParamId::Ace_PresetCountryTrap); r.sync(); };
        f.probe.afterAct = launchAfter; f.probe.collect = withBody;
        f.verify = [want](Sweep& s) {
            Req q;
            const std::string got = field(s.pressed().str["body"], "prompt");
            q(got == want, "prompt = \"" + got + "\"");
            return q.out("PRESET: the prompt is exactly the HEM preset (vocal rules included)");
        };
    } else if (n == "Ace.LaunchArrangementTask" || n == "Ace.LaunchFromTrack") {
        const bool track = n == "Ace.LaunchFromTrack";
        f.probe.fixture = track ? "riff on track 1; press SEND RIFF" : "press LAUNCH";
        if (track) f.probe.setup = [](Rig& r) { r.addTrack("riff", monoSource(sine(220.0, 0.2, 1.0))); };
        f.probe.collect = [](Rig& r, Obs& o) {
            o.str["body"] = hem::test::fakeace::lastBody();
            const auto& st = r.glue->aceJobs().stem(hem::ai::AceJobs::kMixRow);
            o.num["ready"] = st.state == hem::ai::AceJobs::State::Ready;
            if (!st.file.empty()) { auto w = hem::project::readWav(st.file); if (w.numFrames() > 0) o.num["pitch"] = pitchRange(w.channels[0], 0.2, 0.6, 80, 1000); }
        };
        f.verify = [track](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(p.num["ready"] == 1, "the song came back and is ready (row 13)");
            q(std::fabs(cents(p.num["pitch"], 220.0)) < 5.0, "the downloaded song is the server's audio (220 Hz)");
            if (track) q(hasField(p.str["body"], "src_audio") && field(p.str["body"], "task_type") == "cover", "the riff was sent as a cover task");
            q(s.notPressed().num["ready"] == 0, "nothing without the press");
            return q.out(track ? "SEND RIFF: track 1 goes to ACE-Step as a cover; the song comes back" : "LAUNCH: a request goes out and the song comes back");
        };
    } else if (n.rfind("Ace.StemBank", 0) == 0) {
        f.probe.fixture = "song made; choose the bank, then click the on-screen row 1 IMPORT";
        f.probe.setup = [](Rig& r) { aceLaunch(r); };
        f.probe.afterAct = [](Rig& r) {
            const auto* d = findDecl("Ace.Stem1.Import");
            r.input.press(d->tab, d->rect.x + d->rect.w * 0.5, d->rect.y + d->rect.h * 0.5); r.input.release();
            r.files(); aceSettleAll(r);
        };
        f.probe.seconds = 0.8;
        f.verify = [](Sweep& s) {
            Req q;
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const int bank = int(std::lround(s.pos[i].v));
                const int row = bank * 7;
                const double want = classHz(hem::ai::AceJobs::trackClassFor(row));
                q(std::fabs(cents(pitchRange(s.obs[i].a.mono(), 0.2, 0.6, 80, 1000), want)) < 5.0,
                  s.pos[i].label + ": row 1 imports stem " + std::to_string(row + 1) + " (" + hem::ai::AceJobs::stemName(row) + ")");
            }
            return q.out("STEM BANK: the 7 on-screen rows switch between stems 1-7 and 8-13");
        };
    } else if (n == "Ace.Stem13.Import") {
        // Row 13 is the Full Mixdown Reference: the song itself, no extract.
        f.probe.fixture = "song made by the stand-in server; row 13's IMPORT";
        f.probe.setup = [](Rig& r) { aceLaunch(r); };
        f.probe.afterAct = [](Rig& r) { aceSettleAll(r); };
        f.probe.seconds = 0.8;
        f.probe.collect = [](Rig& r, Obs& o) { o.str["body"] = hem::test::fakeace::lastBody(); o.num["tracks"] = r.glue->timeline().numTracks(); };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(field(p.str["body"], "task_type") != "extract", "no extract task: the song is imported as it is");
            q(p.num["tracks"] == 1, "one track imported");
            q(std::fabs(cents(pitchRange(p.a.mono(), 0.2, 0.6, 80, 1000), 220.0)) < 5.0, "the imported audio is the server's song (220 Hz)");
            q(soundStart(p.a.mono(), 0.0, 0.5, 0.1) < 0.01, "it sits at Bar 1");
            q(s.notPressed().num["tracks"] == 0, "nothing imported without the press");
            return q.out("MIXDOWN IMPORT: row 13 puts the whole generated song on a track at Bar 1");
        };
    } else if (n.rfind("Ace.Stem", 0) == 0 && n.find(".Import") != std::string::npos) {
        const int row = std::atoi(n.c_str() + 8) - 1;
        f.probe.fixture = "song made by the stand-in server; this row's IMPORT";
        f.probe.setup = [](Rig& r) { aceLaunch(r); };
        f.probe.afterAct = [](Rig& r) { aceSettleAll(r); };
        f.probe.seconds = 0.8;
        f.probe.collect = [](Rig& r, Obs& o) { o.str["body"] = hem::test::fakeace::lastBody(); o.num["tracks"] = r.glue->timeline().numTracks(); };
        f.verify = [row](Sweep& s) {
            Req q; auto& p = s.pressed();
            const std::string cls = hem::ai::AceJobs::trackClassFor(row);
            std::string up = cls; for (auto& ch : up) ch = char(std::toupper(static_cast<unsigned char>(ch)));
            q(field(p.str["body"], "task_type") == "extract" && field(p.str["body"], "instruction").find("the " + up + " track") != std::string::npos,
              "asked ACE-Step to extract the " + up + " track");
            q(p.num["tracks"] == 1, "one track imported");
            q(std::fabs(cents(pitchRange(p.a.mono(), 0.2, 0.6, 80, 1000), classHz(cls))) < 5.0, "the imported stem is the server's " + cls + " audio");
            q(soundStart(p.a.mono(), 0.0, 0.5, 0.1) < 0.01, "it sits at Bar 1");
            return q.out("STEM IMPORT: pulls its own instrument class out of the song and lands it at Bar 1");
        };
    } else if (n.rfind("Ace.Stem", 0) == 0 && n.find(".Fader") != std::string::npos) {
        const int row = std::atoi(n.c_str() + 8) - 1;
        f.probe.fixture = "song made; this row's stem imported; fader moved";
        f.probe.setup = [row](Rig& r) {
            aceLaunch(r);
            r.bus.fire(static_cast<ParamId>(int(ParamId::Ace_Stem1_Import) + row * 2));
            r.files(); aceSettleAll(r);
        };
        f.probe.seconds = 0.8;
        f.verify = [row](Sweep& s) {
            Req q;
            const double hz = classHz(hem::ai::AceJobs::trackClassFor(row));
            auto& ref = s.atValue(0.75f);
            const double a0 = toneAmpRange(ref.a.mono(), 0.2, 0.6, hz);
            for (std::size_t i = 0; i < s.pos.size(); ++i) {
                const double v = s.pos[i].v, g = hem::faderGain(float(v));
                const double got = toDb(toneAmpRange(s.obs[i].a.mono(), 0.2, 0.6, hz) / a0);
                if (g <= 0) q(got < -100.0, "at 0: silent");
                else q(std::fabs(got - toDb(g)) < 0.2, "at " + f2(v) + ": " + f2(got) + " dB (want " + f2(toDb(g)) + ")");
            }
            return q.out("STEM FADER: drives its imported track's fader, same taper as the console (+-0.2 dB)");
        };
    } else if (n == "Ace.ImportAll13Stems") {
        f.probe.fixture = "song made; IMPORT ALL; wait for every stem";
        f.probe.setup = [](Rig& r) { aceLaunch(r); };
        f.probe.afterAct = [](Rig& r) { aceSettleAll(r); };
        f.probe.seconds = 0.3;
        f.probe.collect = [](Rig& r, Obs& o) {
            auto& tl = r.glue->timeline();
            o.num["tracks"] = tl.numTracks();
            int good = 0;
            for (int row = 0; row < 13; ++row) {
                const int t = r.glue->aceJobs().stem(row).importedTrack;
                if (t < 0 || t >= tl.numTracks() || tl.track(t).clips().empty()) continue;
                const auto& m = tl.track(t).clips().front().source->channels[0];
                const double want = row == 12 ? 220.0 : classHz(hem::ai::AceJobs::trackClassFor(row));
                if (std::fabs(cents(pitchRange(m, 0.2, 0.6, 80, 1000), want)) < 5.0) ++good;
            }
            o.num["good"] = good;
        };
        f.verify = [](Sweep& s) {
            Req q; auto& p = s.pressed();
            q(p.num["tracks"] == 13, "13 tracks on the timeline (got " + f1(p.num["tracks"]) + ")");
            q(p.num["good"] == 13, "each holds its own stem's audio (" + f1(p.num["good"]) + " of 13)");
            return q.out("IMPORT ALL: the song and all 12 stems land, each the right part");
        };
    }
    return f;
}

// --- VST3 insert slots ------------------------------------------------------------
Family famVst(const Ctl& c) {
    Family f;
    const int slot = c.name.back() - '1';
    f.probe.fixture = "440 Hz tone on track 1; click the slot (picks the HemTestGain test effect: x0.5)";
    f.probe.setup = [](Rig& r) { r.addTrack("tone", monoSource(sine(440.0, 0.05, 2.0))); };
    f.probe.seconds = 1.0;
    f.probe.collect = [slot](Rig& r, Obs& o) { o.num["occupied"] = r.glue->channelInserts(0).occupiedCount(); o.num["slot"] = slot; };
    f.verify = [](Sweep& s) {
        if (g_vst3Pick.empty())
            return JobOut{St::Unproven, "", "needs the HemTestGain.vst3 test effect next to the harness; it was not found", "[]"};
        Req q;
        q(s.pressed().num["occupied"] == 1, "a plug-in sits in the slot");
        const auto g = gainFit(s.pressed().a, s.notPressed().a);
        q(std::fabs(toDb(g.a) + 6.02) < 0.1, "the sound goes through it: " + f2(toDb(g.a)) + " dB (the effect is -6.02 dB)");
        return q.out("INSERT SLOT: the clicked slot loads a plug-in and the track plays through it");
    };
    return f;
}

Family familyFor(const Ctl& c) {
    const std::string& n = c.name;
    auto starts = [&](const char* p) { return n.rfind(p, 0) == 0; };
    if (starts("Transport.")) return famTransport(c);
    if (starts("File.")) return famFile(c);
    if (starts("Edit.")) return famEdit(c);
    if (starts("Riff.")) return famRiff(c);
    if (starts("Track.Vst3Slot")) return famVst(c);
    if (n == "Ace.LaunchFromTrack" || starts("Ace.")) return famAce(c);
    if (starts("Mixer.") || starts("Master.") || starts("Track.")) return famMixer(c);
    if (starts("OneNote.")) return famForge(c);
    if (starts("Phys.")) return famPhys(c);
    if (starts("Keyboard.")) return famKeyboard(c);
    if (starts("Beat.")) return famBeat(c);
    if (starts("Piano.")) return famPiano(c);
    return {};
}

// ---------------------------------------------------------------------------
// One control, start to finish
// ---------------------------------------------------------------------------
struct Result {
    const Ctl*  c = nullptr;
    St          st = St::Unproven;
    std::string catcher, detail, oracle, fixture, positions, events = "[]";
    double      seconds = 0;
};

Result runControl(const Ctl& c) {
    Result res; res.c = &c;
    const auto t0 = std::chrono::steady_clock::now();
    Family fam = familyFor(c);
    res.fixture = fam.probe.fixture;
    Sweep s{c, fam.probe, positionsFor(c), {}};
    for (const auto& p : s.pos) {
        s.obs.push_back(render(c, s.pr, p));
        res.positions += (res.positions.empty() ? "" : " | ") + p.label;
    }
    const std::size_t nPos = s.pos.size();
    if (g_dump) {
        std::error_code ec2;
        fs::create_directories(g_out / "dump", ec2);
        for (std::size_t i = 0; i < nPos; ++i) {
            hem::project::WavBuffer w; w.sampleRate = int(kSr); w.numChannels = 2; w.channels = {s.obs[i].a.l, s.obs[i].a.r};
            hem::project::writeWav((g_out / "dump" / (c.name + "_" + std::to_string(i) + ".wav")).string(), w, hem::project::WavFormat::Float32);
        }
    }
    bool finite = true;
    for (auto& o : s.obs) finite = finite && o.finite;

    // 1. Dead: every position sounds and looks the same.
    bool anyChange = false;
    for (std::size_t i = 1; i < nPos; ++i)
        if (diffDb(s.obs[i].a, s.obs[0].a) > kSameDb || s.obs[i].fp != s.obs[0].fp) anyChange = true;
    if (!anyChange) {
        res.st = St::Dead; res.catcher = "dead";
        res.detail = "no position changed the sound or any state";
    }
    // 2. Louder only.
    if (res.st == St::Unproven) {
        bool stateSame = true;
        for (std::size_t i = 1; i < nPos; ++i) stateSame = stateSame && s.obs[i].fp == s.obs[0].fp;
        std::size_t ref = nPos;
        for (std::size_t i = 0; i < nPos; ++i) if (std::fabs(s.pos[i].v - c.def) < 1e-6f && stereoRms(s.obs[i].a) > 1e-7) ref = i;
        if (ref == nPos) for (std::size_t i = 0; i < nPos; ++i) if (stereoRms(s.obs[i].a) > 1e-7) { ref = i; break; }
        if (stateSame && ref < nPos) {
            // Silent positions say nothing about "only louder" (switching a
            // sound off is not a level trick): only sounding positions count.
            bool allGain = true, moved = false;
            std::string fits;
            for (std::size_t i = 0; i < nPos; ++i) {
                if (i == ref || stereoRms(s.obs[i].a) <= 1e-7) continue;
                const auto g = gainFit(s.obs[i].a, s.obs[ref].a);
                fits += s.pos[i].label + ": x" + f3(g.a) + " (residual " + f1(g.residualDb) + " dB); ";
                if (g.residualDb > kGainOnlyResDb) allGain = false;
                if (std::fabs(toDb(std::fabs(g.a))) > kLevelMoveDb) moved = true;
            }
            if (allGain && moved && !c.meta.loudness) {
                res.st = St::GainOnly; res.catcher = "gain-only";
                res.detail = "every position is the same sound at another level: " + fits;
            }
        }
    }
    // 3. Snaps to the ends.
    if (res.st == St::Unproven && c.spec.type == ParamType::Continuous) {
        auto& mn = s.atValue(c.spec.min);
        auto& mx = s.atValue(c.spec.max);
        auto& md = s.atValue(0.5f * (c.spec.min + c.spec.max));
        auto same = [](const Obs& a, const Obs& b) { return diffDb(a.a, b.a) <= kSameDb && a.fp == b.fp; };
        if (!same(mn, mx) && (same(md, mn) || same(md, mx))) {
            res.st = St::Snap; res.catcher = "snap";
            res.detail = std::string("the middle of the range sounds exactly like the ") + (same(md, mn) ? "minimum" : "maximum");
        }
    }
    // 4. The job.
    if (res.st == St::Unproven) {
        if (!fam.verify) {
            res.st = St::Unproven;
            res.oracle = "no job check written for this control";
        } else {
            JobOut j = fam.verify(s);
            res.st = j.st; res.detail = j.detail; res.oracle = j.oracle; res.events = j.events;
            if (!finite) { res.st = St::Fail; res.detail = "NaN/Inf in the output; " + res.detail; }
        }
    }
    if (res.oracle.empty() && fam.verify) {
        // Catchers fired first; still record which oracle would have run.
        JobOut j = fam.verify(s);
        res.oracle = j.oracle;
        if (res.detail.size() < 2000) res.detail += " || job check: " + std::string(stName(j.st)) + ": " + j.detail;
    }
    res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return res;
}

} // namespace

// =============================================================================
int main(int argc, char** argv) {
    fs::path out = "job-out";
    std::string only;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a == "--only" && i + 1 < argc) only = argv[++i];
        else if (a == "--inject-faults") g_faults = true;
        else if (a == "--dump") g_dump = true;
    }
    std::error_code ec;
    fs::create_directories(out, ec);
    g_out = out;
    g_scratch = fs::absolute(out) / "scratch";
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);

    // The stand-in ACE-Step server answers every ACE request (no network).
    hem::test::fakeace::install();
    // VST3 slot clicks pick the HemTestGain test effect when it was built.
    {
        const fs::path self = fs::absolute(argv[0]).parent_path();
        for (const fs::path& cand : {self / "vst3_fixtures/HemTestGain.vst3", fs::path("build/vst3_fixtures/HemTestGain.vst3"),
#ifdef HEM_VST3_FIXTURE_DIR
                                     fs::path(HEM_VST3_FIXTURE_DIR) / "HemTestGain.vst3",
#endif
                                     fs::path("vst3_fixtures/HemTestGain.vst3")}) {
            if (fs::exists(cand, ec)) { g_vst3Pick = fs::absolute(cand).string(); break; }
        }
        if (!g_vst3Pick.empty()) {
#if defined(_WIN32)
            _putenv_s("HEM_VST3_PICK", g_vst3Pick.c_str());
#else
            setenv("HEM_VST3_PICK", g_vst3Pick.c_str(), 1);
#endif
        }
    }

    // ---- 1. The domain table, from the compiled app -------------------------
    std::size_t placements = 0;
    auto controls = loadControls(placements);
    std::vector<std::string> tableErrors;
    if (placements != kExpectedPlacements)
        tableErrors.push_back("manifest has " + std::to_string(placements) + " placements, the harness table expects " + std::to_string(kExpectedPlacements));
    if (controls.size() != kExpectedParams)
        tableErrors.push_back("manifest has " + std::to_string(controls.size()) + " parameters, the harness table expects " + std::to_string(kExpectedParams));
    {
        hem::ui::ParamBus bus;
        std::ofstream dt(out / "controls_domain_table.csv");
        dt << "param_id,name,tab,placements,type,min,max,default,step,unit,category,may_change_loudness,binding_ok\n";
        for (const auto& c : controls) {
            bool bind = true;
            for (const auto* d : c.decls) if (d->param == ParamId::None || hem::ui::resolveParam(*d, bus) == ParamId::None) bind = false;
            if (!c.spec.known) tableErrors.push_back(c.name + ": no spec");
            if (!bind) tableErrors.push_back(c.name + ": no binding");
            if (!c.meta.known || std::string(c.meta.unit).empty()) tableErrors.push_back(c.name + ": no unit");
            if (!c.meta.known || std::string(c.meta.category).empty()) tableErrors.push_back(c.name + ": no category");
            dt << int(c.p) << "," << csvq(c.name) << "," << tabName(c.tab) << "," << c.decls.size() << "," << typeName(c.spec.type) << ","
               << c.spec.min << "," << c.spec.max << "," << c.def << "," << c.spec.step << "," << csvq(c.meta.unit) << ","
               << csvq(c.meta.category) << "," << (c.meta.loudness ? "yes" : "no") << "," << (bind ? "yes" : "no") << "\n";
        }
    }
    if (!tableErrors.empty()) {
        std::cerr << "CONTROL TABLE BROKEN -- the harness will not guess:\n";
        for (const auto& e : tableErrors) std::cerr << "  " << e << "\n";
        return 2;
    }
    std::printf("domain table: %zu placements, %zu parameters, every one has a spec, binding, unit and category\n",
                placements, controls.size());

    // ---- 2. Every control ---------------------------------------------------
    static const std::vector<std::pair<std::string, St>> kFaults = {
        {"Beat.Row2.Pitch", St::Dead}, {"Phys.FretBuzz", St::GainOnly}, {"Riff.FineTune", St::Snap},
        {"Keyboard.Pitch.Wheel", St::Fail}, {"Beat.Swing", St::Fail}};
    std::vector<Result> results;
    const auto tStart = std::chrono::steady_clock::now();
    int idx = 0;
    for (const auto& c : controls) {
        ++idx;
        if (!only.empty() && c.name.find(only) == std::string::npos) continue;
        if (g_faults) {
            bool named = false;
            for (const auto& [nm, st] : kFaults) named = named || nm == c.name;
            if (!named) continue;
        }
        Result r = runControl(c);
        std::printf("[%3d/%zu] %-34s %-18s %.1fs\n", idx, controls.size(), c.name.c_str(), stName(r.st), r.seconds);
        if (r.st != St::Pass) std::printf("        %s\n", r.detail.substr(0, 600).c_str());
        std::fflush(stdout);
        results.push_back(std::move(r));
    }
    const double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();

    // ---- 3. Things the cloud cannot check -----------------------------------
    const std::vector<std::pair<std::string, std::string>> envUnproven = {
        {"Steven's real ACE-Step 1.5 server and models", "the cloud has no ACE-Step install or GPU; every ACE control was checked against a stand-in server that answers in the documented ACE-Step 1.5 API shapes, not the real thing (extract also needs a base/sft model)"},
        {"Third-party VST3 plug-ins (HEM plug-ins and others)", "only the HemTestGain test effect is built here; other plug-ins' editors, states and sound are not checked"},
        {"Steven's USB sound card (WASAPI)", "no sound card in the cloud; audio is driven through the same callback (AudioIo::processBlock) the sound card calls, but device open, buffer sizes and real latency are not checked"},
        {"How it sounds by ear", "every check here is a number against a formula; whether it sounds good is Steven's call"},
    };

    // ---- 4. Outputs ---------------------------------------------------------
    std::map<St, int> tally;
    for (const auto& r : results) ++tally[r.st];
    {
        std::ofstream csv(out / "controls_job_matrix.csv");
        csv << "param_id,name,tab,type,placements,unit,category,may_change_loudness,status,positions,fixture,oracle,detail,seconds\n";
        for (const auto& r : results) {
            const Ctl& c = *r.c;
            csv << int(c.p) << "," << csvq(c.name) << "," << tabName(c.tab) << "," << typeName(c.spec.type) << "," << c.decls.size() << ","
                << csvq(c.meta.unit) << "," << csvq(c.meta.category) << "," << (c.meta.loudness ? "yes" : "no") << "," << stName(r.st) << ","
                << csvq(r.positions) << "," << csvq(r.fixture) << "," << csvq(r.oracle) << "," << csvq(r.detail) << "," << f1(r.seconds) << "\n";
        }
    }
    bool faultsCaught = true;
    std::string faultReport;
    if (g_faults) {
        for (const auto& [nm, want] : kFaults) {
            St got = St::Unproven; bool found = false;
            for (const auto& r : results) if (r.c->name == nm) { got = r.st; found = true; }
            const bool ok = found && got == want;
            faultsCaught = faultsCaught && ok;
            faultReport += "  " + std::string(ok ? "CAUGHT " : "MISSED ") + nm + ": expected " + stName(want) + ", harness said " + stName(got) + "\n";
        }
    }
    {
        std::ofstream js(out / "rifforge_job_audit.json");
        js << "{\n  \"harness\": \"job_harness\",\n  \"fault_injection\": " << (g_faults ? "true" : "false") << ",\n";
        js << "  \"sample_rate\": 48000, \"block_frames\": 512,\n";
        js << "  \"manifest\": {\"placements\": " << placements << ", \"parameters\": " << controls.size() << "},\n";
        js << "  \"thresholds\": {\"same_sound_db\": " << kSameDb << ", \"gain_only_residual_db\": " << kGainOnlyResDb << ", \"level_move_db\": " << kLevelMoveDb << "},\n";
        js << "  \"counts\": {";
        bool first = true;
        for (St s2 : {St::Pass, St::Fail, St::GainOnly, St::Snap, St::Dead, St::Unproven}) {
            js << (first ? "" : ", ") << "\"" << stName(s2) << "\": " << tally[s2];
            first = false;
        }
        js << "},\n  \"controls_checked\": " << results.size() << ",\n  \"run_seconds\": " << f1(total) << ",\n";
        if (g_faults) js << "  \"faults_all_caught\": " << (faultsCaught ? "true" : "false") << ",\n";
        js << "  \"environment_unproven\": [\n";
        for (std::size_t i = 0; i < envUnproven.size(); ++i)
            js << "    {\"item\": \"" << jesc(envUnproven[i].first) << "\", \"status\": \"UNPROVEN\", \"reason\": \"" << jesc(envUnproven[i].second) << "\"}"
               << (i + 1 < envUnproven.size() ? "," : "") << "\n";
        js << "  ],\n  \"controls\": [\n";
        for (std::size_t i = 0; i < results.size(); ++i) {
            const auto& r = results[i];
            const Ctl& c = *r.c;
            js << "    {\"param_id\": " << int(c.p) << ", \"name\": \"" << jesc(c.name) << "\", \"tab\": \"" << tabName(c.tab)
               << "\", \"type\": \"" << typeName(c.spec.type) << "\", \"placements\": " << c.decls.size()
               << ", \"range\": [" << c.spec.min << ", " << c.spec.max << "], \"default\": " << c.def
               << ", \"unit\": \"" << jesc(c.meta.unit) << "\", \"category\": \"" << jesc(c.meta.category)
               << "\", \"may_change_loudness\": " << (c.meta.loudness ? "true" : "false")
               << ", \"status\": \"" << stName(r.st) << "\", \"positions\": \"" << jesc(r.positions)
               << "\", \"fixture\": \"" << jesc(r.fixture) << "\", \"oracle\": \"" << jesc(r.oracle)
               << "\", \"detail\": \"" << jesc(r.detail) << "\", \"timing_events\": " << r.events << "}"
               << (i + 1 < results.size() ? "," : "") << "\n";
        }
        js << "  ]\n}\n";
    }
    {
        std::ofstream rep(out / "job_report.txt");
        rep << "RiffForge Studio -- JOB harness (does each control do its job?)\n";
        rep << "  " << placements << " controls on screen, " << controls.size() << " parameters; checked " << results.size()
            << (g_faults ? " (FAULT-INJECTION BUILD: 5 controls deliberately broken)" : "") << "\n\n";
        for (St s2 : {St::Pass, St::Fail, St::GainOnly, St::Snap, St::Dead, St::Unproven})
            rep << "  " << stName(s2) << std::string(20 - std::string(stName(s2)).size(), ' ') << tally[s2] << "\n";
        rep << "\n";
        for (const auto& r : results)
            if (r.st != St::Pass) rep << r.c->name << ": " << stName(r.st) << "\n    " << r.oracle << "\n    " << r.detail.substr(0, 1500) << "\n";
        rep << "\nNot checkable in the cloud (UNPROVEN):\n";
        for (const auto& [item, why] : envUnproven) rep << "  " << item << ": " << why << "\n";
        if (g_faults) rep << "\nFault injection:\n" << faultReport;
    }
    std::printf("\n");
    for (St s2 : {St::Pass, St::Fail, St::GainOnly, St::Snap, St::Dead, St::Unproven}) std::printf("  %-20s %d\n", stName(s2), tally[s2]);
    std::printf("  run time %.1f s\n", total);
    fs::remove_all(g_scratch, ec);
    hem::test::fakeace::remove();
    if (g_faults) {
        std::printf("\nFault injection:\n%s", faultReport.c_str());
        return faultsCaught ? 0 : 1;
    }
    const int bad = tally[St::Fail] + tally[St::GainOnly] + tally[St::Snap] + tally[St::Dead];
    return bad == 0 ? 0 : 1;
}
