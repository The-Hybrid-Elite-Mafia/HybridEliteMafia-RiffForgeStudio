// Real plugin check: RiffForge with the plugins that are really installed on
// this computer, not the small stand-ins the other tests use.
//
//   real_plugins --out DIR [--probe RiffForge.exe] [--only "HEM SURGEON"]
//
//   1. Scan the standard VST3 folders the way the app does (each plugin file
//      is opened by a helper process) and list what opened and what did not.
//   2. Open every plugin and measure the delay it adds against the delay it
//      reports.
//   3. Put every plugin on one of two identical tracks: the track must be as
//      early as the other one, in playback and in the bounce.
//   4. HEM SURGEON, HEM ENFORCER, HEM SAT and HEM DARK MATTER 4D, set to
//      change the sound clearly: bounce = playback, the stems are right, and
//      SAVE / OPEN brings everything back, a forged instrument included.
//
// Needs HEM Elite Rack and HEM Dark Matter installed. Writes DIR/report.txt,
// DIR/plugins.csv and the WAVs to listen to. Exit 1 on any failure.

#include "SessionKit.hpp"

#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <span>

namespace {

using namespace hem::test::kit;

std::ofstream g_report;
int           g_passed = 0, g_failed = 0;

void line(const std::string& text) {
    std::printf("%s\n", text.c_str());
    std::fflush(stdout);
    g_report << text << '\n' << std::flush;
}
void check(bool ok, const std::string& what, const std::string& detail) {
    line(std::string(ok ? "[PASS] " : "[FAIL] ") + what + "  -- " + detail);
    ++(ok ? g_passed : g_failed);
}
std::string dB(double x) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f dB", 20.0 * std::log10(std::max(x, 1.0e-9)));
    return b;
}

// A plucked riff with a noise pick on every note: has highs and lows, loud
// and quiet parts, and a different start for every note. Quiet enough that
// the master limiter stays out of it: stems only add up without it.
std::shared_ptr<hem::SourceBuffer> riffSource(double seconds, std::uint32_t seed) {
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate  = kSr;
    src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(seconds * kSr)));
    static constexpr std::array<double, 5> notes{220.0, 261.63, 329.63, 392.0, 440.0};
    std::uint32_t x = seed * 2654435761u + 1u;
    auto& y = src->channels[0];
    for (std::size_t i = 0; i < y.size(); ++i) {
        const std::size_t note = i / 12000;
        const double      t    = static_cast<double>(i % 12000) / kSr;
        const double      f    = notes[(note + seed) % notes.size()];
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        const double noise = static_cast<double>(x) / 2147483648.0 - 1.0;
        y[i] = static_cast<float>(0.12 * std::exp(-9.0 * t) * (std::sin(2 * kPi * f * t) + 0.4 * std::sin(4 * kPi * f * t)) +
                                  0.08 * std::exp(-60.0 * t) * noise);
    }
    return src;
}

void addTrack(Session& s, const std::string& name, std::shared_ptr<hem::SourceBuffer> src) {
    hem::ClipPlacement pl;
    pl.lengthSamples = src->frames();
    auto& tl = s.glue.timeline();
    tl.addClipToTrack(tl.addTrack(name), std::move(src), pl);
}

// By how many samples `late` trails `ref`: the shift with the strongest
// match, looked for between -100 and `most` samples.
int trails(const std::vector<float>& late, const std::vector<float>& ref, int most, double& match) {
    constexpr int kFrom = 24000, kLen = 6000;
    double best = 0.0, energy = 0.0, refEnergy = 0.0;
    int    at   = 0;
    for (int i = kFrom; i < kFrom + kLen; ++i) refEnergy += static_cast<double>(ref[static_cast<std::size_t>(i)]) * static_cast<double>(ref[static_cast<std::size_t>(i)]);
    for (int s = -100; s <= most; ++s) {
        double c = 0.0, e = 0.0;
        for (int i = kFrom; i < kFrom + kLen; ++i) {
            const auto a = static_cast<double>(late[static_cast<std::size_t>(i + s)]);
            c += a * static_cast<double>(ref[static_cast<std::size_t>(i)]);
            e += a * a;
        }
        if (std::fabs(c) > std::fabs(best)) { best = c; at = s; energy = e; }
    }
    match = best / std::sqrt(energy * refEnergy + 1.0e-30);
    return at;
}

struct Survey {
    hem::vst::PluginDescription d;
    std::string failed;             // why it did not open
    int    reported = 0, measured = 0, playback = 0, bounced = 0;
    int    smear = 0;               // how much its effect moves the strongest match
    double match = 0.0, playMatch = 0.0;
    bool   finite = true, silent = false;
};

// The delay the plugin really adds, on its own, outside the mixer. Most
// plugins change nothing until a knob is turned: the match is perfect and its
// place is the delay. For one that does (a room simulator, say), the delay is
// where a single click first comes out.
void measureAlone(Survey& r, Vst3Plugin& p, const std::vector<float>& in) {
    std::vector<float> l(kBlock), rr(kBlock), out;
    hem::vst::TransportInfo t;
    t.playing = true;
    double loud = 0.0;
    for (std::size_t at = 0; at + kBlock <= in.size(); at += kBlock) {
        std::copy_n(in.begin() + static_cast<std::ptrdiff_t>(at), kBlock, l.begin());
        rr = l;
        t.samplePosition = static_cast<std::int64_t>(at);
        p.process(l.data(), rr.data(), l.data(), rr.data(), static_cast<int>(kBlock), t);
        for (std::size_t i = 0; i < kBlock; ++i) {
            r.finite = r.finite && std::isfinite(l[i]) && std::isfinite(rr[i]);
            loud = std::max(loud, static_cast<double>(std::fabs(l[i])));
        }
        out.insert(out.end(), l.begin(), l.end());
        p.idle();
    }
    r.silent   = loud < 1.0e-6;
    r.reported = p.latencySamples();
    r.measured = r.silent ? -1 : trails(out, in, r.reported + 200, r.match);
    if (r.silent || std::fabs(r.match) > 0.99) return;

    std::vector<float> click;
    for (std::size_t b = 0; b < 120; ++b) {
        std::fill(l.begin(), l.end(), 0.0f);
        if (b == 60) l[0] = 0.25f;
        rr = l;
        p.process(l.data(), rr.data(), l.data(), rr.data(), static_cast<int>(kBlock), t);
        if (b >= 60) click.insert(click.end(), l.begin(), l.end());
    }
    float top = 0.0f;
    for (const float v : click) top = std::max(top, std::fabs(v));
    const auto first = std::find_if(click.begin(), click.end(), [&](float v) { return std::fabs(v) >= 0.5f * top; });
    const int  at    = static_cast<int>(first - click.begin());
    r.smear    = r.measured - at;
    r.measured = at;
}

// Two identical tracks, hard left and hard right; the plugin sits on the
// left one. Reads how late the left one is.
void measureInSong(Survey& r, const std::shared_ptr<hem::SourceBuffer>& src) {
    Session s;
    addTrack(s, "With", src);
    addTrack(s, "Without", src);
    s.bus.set(mixerParam(0, MixerField::Pan), -1.0f);
    s.bus.set(mixerParam(1, MixerField::Pan), 1.0f);
    s.frame();
    hem::project::loadPluginIntoSlot(s.glue, 0, 0, r.d.modulePath, r.d.classUid);
    s.frame();
    if (!s.glue.channelInserts(0).occupied(0)) { r.failed = "opened in the scan but not in a track slot"; return; }
    const int  most = r.reported + 200;
    double     m    = 0.0;
    const auto live = s.listen(kSr);
    r.playback = trails(live.channels[0], live.channels[1], most, r.playMatch) - r.smear;
    const auto mix = hem::project::renderMix(s.glue, s.bus, 1.0);
    r.bounced = trails(mix.channels[0], mix.channels[1], most, m) - r.smear;
    r.playMatch = std::min(std::fabs(r.playMatch), std::fabs(m));
}

struct Knob { const char* title; double value; };

// Turn knobs by name; returns what the plugin itself shows for them.
std::string turn(Vst3Plugin& p, std::span<const Knob> knobs, bool& found) {
    std::string shows;
    for (const Knob& k : knobs) {
        bool one = false;
        for (int i = 0; i < p.parameterCount() && !one; ++i) {
            const auto info = p.parameterInfo(i);
            if (info.title != k.title) continue;
            one = p.setParameter(info.id, k.value);
            p.saveState();   // delivers the knob although nothing plays yet
            shows += (shows.empty() ? "" : ", ") + info.title + " " + p.parameterText(info.id);
        }
        found = found && one;
    }
    p.idle();
    return shows;
}

void save(const std::string& dir, const std::string& name, const WavBuffer& w) {
    hem::project::writeWav(dir + "/" + name, w, hem::project::WavFormat::Pcm24);
}

// Bounce, stems and SAVE / OPEN with one real plugin, set so it clearly
// changes the sound.
void gateSong(const hem::vst::ScanReport& rep, const std::string& out, const char* name,
              std::span<const Knob> knobs) {
    const auto* d = rep.findByName(name);
    if (!d) { check(false, std::string(name) + ": is installed", "the scan did not find it"); return; }

    const auto build = [&](Session& s) {
        addTrack(s, "Lead", riffSource(3.0, 1));
        addTrack(s, "Band", riffSource(3.0, 2));
        s.bus.set(mixerParam(1, MixerField::Pan), 0.5f);
        s.glue.setPianoRoll(riff());
        s.glue.loadForgeLayer(0, pluck(220.0, 1.2), kSr, "banjo pluck.wav");
        s.frame();
        s.glue.settleForge(s.bus);
        s.frame();
    };
    Session dry, s;
    build(dry);
    build(s);
    hem::project::loadPluginIntoSlot(s.glue, 0, 0, d->modulePath, d->classUid);
    Vst3Plugin* p = s.glue.channelInserts(0).plugin(0);
    if (!p) { check(false, std::string(name) + ": loads into a track slot", s.status); return; }
    bool found = true;
    const std::string shows = turn(*p, knobs, found);
    s.frame();
    check(found, std::string(name) + ": loads into slot 1 of track 1 and its knobs turn", shows);

    // The song is 4 s long: after that the piano roll starts over in playback
    // while the bounce rings out.
    constexpr std::int64_t kSong = 4LL * kSr;
    const WavBuffer dryLive = dry.listen(kSong);
    const WavBuffer live    = s.listen(kSong);
    const WavBuffer mix     = s.bounce("real_mix");
    WavBuffer       cut     = mix;
    for (auto& ch : cut.channels) ch.resize(static_cast<std::size_t>(kSong), 0.0f);
    std::string file(name);
    std::replace(file.begin(), file.end(), ' ', '_');
    save(out, file + "_playback.wav", live);
    save(out, file + "_bounce.wav", mix);
    save(out, file + "_dry.wav", dryLive);

    const double change = worst(live, dryLive);
    const double diff   = worst(cut, live);
    check(change > 0.02 && diff < 1.0e-4,
          std::string(name) + ": the bounce is what you hear in playback",
          "the plugin changes the sound by up to " + dB(change) + ", bounce differs from playback by at most " + dB(diff));

    // Stems: the plugin is in its own track's stem and in no other.
    const auto stems = exportStems(s, "real_stems");
    const auto plain = exportStems(dry, "real_stems_dry");
    const Stem* lead = findStem(stems, "Lead");
    const Stem* leadDry = findStem(plain, "Lead");
    double others = 0.0;
    std::string list;
    for (const auto& st : stems) {
        list += (list.empty() ? "" : ", ") + st.name;
        if (st.name.find("Lead") != std::string::npos) continue;
        const Stem* same = findStem(plain, st.name);
        others = std::max(others, same ? worst(st.audio, same->audio) : 1.0e9);
    }
    const double inLead = lead && leadDry ? worst(lead->audio, leadDry->audio) : 0.0;
    const double sum    = worst(sumOf(stems), mix);
    check(inLead > 0.02 && others < 1.0e-6 && sum < 1.0e-3,
          std::string(name) + ": the stems are right",
          std::to_string(stems.size()) + " stems; the plugin changes its own stem by " + dB(inLead) +
          " and the others by " + dB(others) + "; added up they miss the bounce by " + dB(sum));

    // SAVE, close, start again, OPEN: plugin, knobs and forged instrument.
    const std::string dir = freshDir("real_project");
    s.press(ParamId::FileSave, dir);
    Session again;
    const std::string opened = again.press(ParamId::FileOpen, dir);
    again.frame();
    again.glue.settleForge(again.bus);
    again.frame();
    Vst3Plugin* back = again.glue.channelInserts(0).plugin(0);
    int wrong = 0, compared = 0;
    if (back)
        for (int i = 0; i < p->parameterCount(); ++i) {
            const auto info = p->parameterInfo(i);
            if (info.readOnly) continue;
            ++compared;
            if (std::fabs(p->parameter(info.id) - back->parameter(info.id)) > 1.0e-4) ++wrong;
        }
    const double after = worst(again.bounce("real_mix_again"), mix);
    check(back && back->name() == name && wrong == 0 && again.glue.forgeBench().layerCount() == 1 && after < 1.0e-4,
          std::string(name) + ": SAVE, close and OPEN brings back the plugin, its knobs and the forged instrument",
          std::to_string(compared - wrong) + " of " + std::to_string(compared) + " knobs the same, " +
          std::to_string(again.glue.forgeBench().layerCount()) + " forged layer, the new bounce differs by " + dB(after) +
          (back ? "" : "; " + opened));
}

// The slowest plugins together: one on a track, one on the master.
void gateSlowest(std::vector<Survey> all, const std::string& out) {
    std::erase_if(all, [](const Survey& r) { return !r.failed.empty() || r.silent || r.d.isInstrument || r.reported <= 0; });
    std::sort(all.begin(), all.end(), [](const Survey& a, const Survey& b) { return a.reported > b.reported; });
    if (all.size() < 2) { check(false, "DELAY: two plugins with a delay are installed", std::to_string(all.size()) + " found"); return; }

    const auto build = [](Session& s) {
        addTrack(s, "Lead", riffSource(3.0, 1));
        addTrack(s, "Band", riffSource(3.0, 1));
        s.bus.set(mixerParam(0, MixerField::Pan), -1.0f);
        s.bus.set(mixerParam(1, MixerField::Pan), 1.0f);
        s.frame();
    };
    Session dry, s;
    build(dry);
    build(s);
    std::string err;
    hem::project::loadPluginIntoSlot(s.glue, 0, 0, all[0].d.modulePath, all[0].d.classUid);
    s.glue.masterInserts().load(0, all[1].d.modulePath, all[1].d.classUid, err);
    s.frame();
    const int total = s.glue.channelInserts(0).latencySamples() + s.glue.masterInserts().latencySamples();
    const WavBuffer ref = dry.listen(3LL * kSr), live = s.listen(3LL * kSr), mix = s.bounce("real_slowest");
    save(out, "slowest_playback.wav", live);
    save(out, "slowest_bounce.wav", mix);
    double m1 = 0, m2 = 0, m3 = 0, m4 = 0;
    const int most = total + 200;
    const int a = trails(live.channels[0], ref.channels[0], most, m1), b = trails(live.channels[1], ref.channels[1], most, m2);
    const int c = trails(mix.channels[0], ref.channels[0], most, m3), e = trails(mix.channels[1], ref.channels[1], most, m4);
    check(a == 0 && b == 0 && c == 0 && e == 0 && std::min({m1, m2, m3, m4}) > 0.9,
          "DELAY: " + all[0].d.name + " (" + std::to_string(all[0].reported) + " samples) on a track and " +
              all[1].d.name + " (" + std::to_string(all[1].reported) + ") on the master, still on time",
          "late in playback: " + std::to_string(a) + " and " + std::to_string(b) + " samples; in the bounce: " +
              std::to_string(c) + " and " + std::to_string(e));
}

} // namespace

int main(int argc, char** argv) {
    if (int probeExit = 0; hem::vst::runProbeIfRequested(argc, argv, probeExit)) return probeExit;
    std::string           out = "real-plugins-out";
    std::filesystem::path probe = hem::vst::currentExecutablePath();
    std::string only;   // one plugin's name: a quick look
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--only") == 0) only = argv[i + 1];
        if (std::strcmp(argv[i], "--out") == 0) out = argv[i + 1];
        else if (std::strcmp(argv[i], "--probe") == 0) probe = std::filesystem::absolute(argv[i + 1]);
    }
    setEnv("HEM_HEADLESS", "1");   // nobody is here to answer a file window
    std::error_code ec;
    fs::create_directories(out, ec);
    g_report.open(out + "/report.txt");
    const auto t0 = std::chrono::steady_clock::now();

    // 1. The app's own scan.
    hem::vst::ScanOptions o;
    o.probeExecutable = probe;
    const auto rep = hem::vst::scanVst3(o);
    line("RiffForge scan, helper program " + hem::vst::pathToUtf8(probe.filename()));
    for (const auto& f : hem::vst::defaultVst3Folders()) line("  looked in " + hem::vst::pathToUtf8(f));
    for (const auto& m : rep.modules)
        line("  " + hem::vst::pathToUtf8(m.path.filename()) + ": " +
             (m.loaded ? std::to_string(m.plugins.size()) + " plugins" : "DID NOT OPEN: " + m.error));
    const auto plugins = rep.plugins();
    int rack = 0, dark = 0;
    for (const auto& d : plugins) {
        const std::string file = hem::vst::pathToUtf8(d.modulePath);
        rack += file.find("HEM-Elite-Rack") != std::string::npos;
        dark += file.find("HEM Dark Matter") != std::string::npos;
    }
    check(rack > 0 && dark > 0 && rep.failures().empty(), "SCAN: RiffForge finds HEM Elite Rack and HEM Dark Matter",
          std::to_string(rack) + " plugins in the Elite Rack, " + std::to_string(dark) + " in Dark Matter, " +
          std::to_string(rep.failures().size()) + " plugin files failed");

    // 2 and 3. Every plugin.
    const auto src = riffSource(2.0, 1);
    std::vector<Survey> all;
    for (const auto& d : plugins) {
        if (!only.empty() && d.name != only) continue;
        Survey r;
        r.d = d;
        {
            std::string err;
            auto p = Vst3Plugin::create(d.modulePath, d.classUid, {static_cast<double>(kSr), static_cast<int>(kBlock), false}, err);
            if (!p) r.failed = err;
            else if (!d.isInstrument) measureAlone(r, *p, src->channels[0]);
        }
        if (r.failed.empty() && !d.isInstrument) measureInSong(r, src);
        all.push_back(r);
    }
    std::ofstream csv(out + "/plugins.csv");
    csv << "plugin,type,opened,delay it reports (samples),delay it adds (samples),late in playback (samples),late in the bounce (samples),note\n";
    int opened = 0, delaying = 0, honest = 0, onTime = 0, judged = 0;
    for (const auto& r : all) {
        std::string note = r.failed;
        const bool  ok   = r.failed.empty();
        opened += ok;
        if (ok && r.d.isInstrument) note = "an instrument: plays from notes, not a track effect";
        else if (ok && r.silent) note = "makes no sound by itself, timing not judged";
        else if (ok) {
            ++judged;
            const bool fair  = r.measured == r.reported;
            const bool early = r.playback == 0 && r.bounced == 0 && r.finite;
            delaying += r.reported > 0;
            honest += fair;
            onTime += early;
            if (!r.finite) note = "put out a broken number";
            else if (!fair) note = "adds a different delay than it reports";
            else if (!early) note = "LATE";
            if (r.reported > 0 || !note.empty())
                line("  " + r.d.name + ": reports " + std::to_string(r.reported) + ", adds " + std::to_string(r.measured) +
                     ", late in playback " + std::to_string(r.playback) + ", late in the bounce " + std::to_string(r.bounced) +
                     (note.empty() ? "" : "  <-- " + note));
        }
        if (!note.empty() && (!ok || r.d.isInstrument || r.silent)) line("  " + r.d.name + ": " + note);
        csv << r.d.name << ',' << r.d.subCategories << ',' << (ok ? "yes" : "NO") << ',' << r.reported << ','
            << r.measured << ',' << r.playback << ',' << r.bounced << ',' << note << '\n';
    }
    const auto count = [](int n) { return std::to_string(n); };
    check(opened == static_cast<int>(all.size()) && opened > 0, "OPEN: every plugin opens",
          count(opened) + " of " + count(static_cast<int>(all.size())));
    check(honest == judged && judged > 0, "DELAY: every plugin adds exactly the delay it reports",
          count(honest) + " of " + count(judged) + "; " + count(delaying) + " of them add a delay");
    check(onTime == judged && delaying > 0, "DELAY: with any plugin on track 1, track 1 is on time in playback and in the bounce",
          count(onTime) + " of " + count(judged) + " plugins");
    gateSlowest(all, out);

    // 4. Set to change the sound.
    static constexpr std::array surgeon{Knob{"Band 1 On", 1.0}, Knob{"Band 1 Frequency", 0.62}, Knob{"Band 1 Gain", 0.67},
                                        Knob{"Band 2 On", 1.0}, Knob{"Band 2 Frequency", 0.35}, Knob{"Band 2 Gain", 0.25}};
    static constexpr std::array enforcer{Knob{"Threshold", 0.35}, Knob{"Ratio", 0.8}, Knob{"Mix", 1.0}, Knob{"Makeup", 0.3}};
    static constexpr std::array sat{Knob{"SATURATE", 0.7}, Knob{"CRISP / WARM", 0.8}};
    static constexpr std::array matter4d{Knob{"REVERB", 0.5}, Knob{"DECAY", 0.2}, Knob{"DELAY", 0.4}};
    gateSong(rep, out, "HEM SURGEON", surgeon);
    gateSong(rep, out, "HEM ENFORCER", enforcer);
    gateSong(rep, out, "HEM SAT", sat);
    gateSong(rep, out, "HEM DARK MATTER 4D", matter4d);

    fs::remove_all(kRoot, ec);
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    line("Results: " + std::to_string(g_passed) + " passed, " + std::to_string(g_failed) + " failed, " +
         std::to_string(static_cast<int>(took)) + " s");
    return g_failed == 0 ? 0 : 1;
}
