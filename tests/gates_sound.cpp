// How the instruments and tracks sound at FACTORY settings: the 808 and the
// strings ring, Harmonic Drive only drives, a centred track plays at its
// file's level -- and songs saved by 0.1.3 keep the sound they had.

#include "TestKit.hpp"
#include "SessionKit.hpp"
#include "fixtures/OldVoices.hpp"
#include "dsp/KeyboardSynth.hpp"
#include "project/AudioFileRead.hpp"

namespace hem::test {

namespace {

using namespace kit;
using hem::ui::ControlDecl;

#ifndef HEM_TEST_FIXTURE_DIR
#define HEM_TEST_FIXTURE_DIR "tests/fixtures"
#endif

std::string sec(double v) { char b[32]; std::snprintf(b, sizeof b, "%.2f s", v); return b; }
std::string db(double v)  { char b[32]; std::snprintf(b, sizeof b, "%.2f dB", std::fabs(v) < 0.005 ? 0.0 : v); return b; }

const ControlDecl* control(const char* name) {
    std::size_t n = 0;
    const ControlDecl* all = hem::ui::controlManifest(n);
    for (std::size_t i = 0; i < n; ++i)
        if (all[i].name == name) return &all[i];
    return nullptr;
}

// Loudness over time, one value every 10 ms, each over 40 ms.
struct Envelope {
    std::vector<double> v;
    explicit Envelope(const std::vector<float>& x) {
        const std::size_t win = kSr / 25, hop = kSr / 100;
        for (std::size_t at = 0; at + win <= x.size(); at += hop) {
            double e = 0.0;
            for (std::size_t i = 0; i < win; ++i) e += static_cast<double>(x[at + i]) * static_cast<double>(x[at + i]);
            v.push_back(std::sqrt(e / static_cast<double>(win)));
        }
    }
    double loudest() const { return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end()); }
    // Seconds until the sound has fallen `drop` dB below its loudest, for good.
    double fallTime(double drop) const {
        const double lim = loudest() * std::pow(10.0, -drop / 20.0);
        std::size_t last = 0;
        for (std::size_t i = 0; i < v.size(); ++i) if (v[i] > lim) last = i;
        return static_cast<double>(last) / 100.0;
    }
    double dbAt(double seconds) const {
        const auto i = std::min(v.size() - 1, static_cast<std::size_t>(seconds * 100.0));
        return 20.0 * std::log10(std::max(v[i], 1.0e-9) / std::max(loudest(), 1.0e-9));
    }
    // dB lost per second between two times.
    double fallPerSecond(double a, double b) const { return (dbAt(a) - dbAt(b)) / (b - a); }
};

// What is in `x` that turning `clean` up or down cannot give, in dB under `x`:
// the harmonics that were added to it.
double addedDb(const std::vector<float>& x, const std::vector<float>& clean, double from, double to) {
    double xx = 0.0, xc = 0.0, cc = 0.0;
    const auto a = static_cast<std::size_t>(from * kSr), b = std::min({x.size(), clean.size(), static_cast<std::size_t>(to * kSr)});
    for (std::size_t i = a; i < b; ++i) {
        const double p = static_cast<double>(x[i]), q = static_cast<double>(clean[i]);
        xx += p * p; xc += p * q; cc += q * q;
    }
    return 10.0 * std::log10(std::max(1.0 - xc * xc / std::max(xx * cc, 1.0e-30), 1.0e-12));
}

// The app with an instrument picked, everything else as it comes from the
// factory. Keys go down and up on the on-screen keyboard.
struct Keys : Session {
    hem::audio::AudioIo io{static_cast<double>(kSr), kBlock, glue, bus};
    explicit Keys(int instrument) { bus.set(ParamId::Phys_Mode, static_cast<float>(instrument)); frame(); }

    void run(std::vector<float>& out, double seconds) {
        std::vector<float> buf(kBlock * 2);
        const auto until = out.size() + static_cast<std::size_t>(seconds * kSr);
        while (out.size() < until) {
            frame();
            io.processBlock(nullptr, buf.data());
            for (std::size_t i = 0; i < kBlock; ++i) out.push_back(buf[2 * i]);
        }
    }
    // One key held for `held` seconds, then let go; `total` seconds of sound.
    std::vector<float> play(int note, double held, double total) {
        std::vector<float> out;
        bus.set(hem::ui::keyboardKeyParam(note), 1.0f);
        run(out, held);
        bus.set(hem::ui::keyboardKeyParam(note), 0.0f);
        if (total > held) run(out, total - held);
        return out;
    }
};
enum { kString = 0, kFiddle = 1, k808 = 2 };

// ===========================================================================
// 1. The 808
// ===========================================================================

void gate_808_HeldNoteRings() {
    Keys k(k808);
    const Envelope e(k.play(36, 6.0, 6.0));   // C2, held
    check(e.dbAt(1.0) > -24.0 && e.fallTime(60.0) > 2.0,
          "808 at factory settings: a held C2 is still ringing after 1 second",
          "20 dB down after " + sec(e.fallTime(20.0)) + ", 60 dB down after " + sec(e.fallTime(60.0)) +
          ", level at 1 s " + db(e.dbAt(1.0)));
}

// Hz of the first whole wave after `from` seconds, by its rising zero crossings.
double pitchAt(const std::vector<float>& x, double from) {
    double first = -1.0;
    for (auto i = static_cast<std::size_t>(from * kSr) + 1; i < x.size(); ++i) {
        if (x[i - 1] > 0.0f || x[i] <= 0.0f) continue;
        const double at = static_cast<double>(i) - static_cast<double>(x[i]) / static_cast<double>(x[i] - x[i - 1]);
        if (first >= 0.0) return kSr / (at - first);
        first = at;
    }
    return 0.0;
}

void gate_808_FactoryPunch() {
    const auto peak = [](const std::vector<float>& x) {
        float p = 0.0f;
        for (float v : x) p = std::max(p, std::fabs(v));
        return static_cast<double>(p);
    };
    Keys now(k808), then(k808);
    // The 808 of 0.1.3 as a new song had it.
    then.bus.set(ParamId::Song_Old808, 1.0f);
    then.bus.set(ParamId::Song_OldPanLaw, 1.0f);
    then.bus.set(ParamId::Phys_HarmonicDrive, 0.3f);
    then.bus.set(ParamId::Phys_PitchEnvelope, 0.5f);
    const auto a = now.play(36, 1.0, 1.0), b = then.play(36, 1.0, 1.0);
    const double start = pitchAt(a, 0.0), end = pitchAt(a, 0.5), louder = 20.0 * std::log10(peak(a) / peak(b));
    check(start > 1.25 * end && std::fabs(end - 65.41) < 0.7 && std::fabs(louder) < 1.0,
          "808 at factory settings: a hit has its punch, as loud as in 0.1.3",
          "starts at " + std::to_string(start) + " Hz, settles at " + std::to_string(end) + " Hz; peak " +
          db(louder) + " against 0.1.3");
}

void gate_808_LengthKnob() {
    const ControlDecl* c = control("Phys.SubLength");
    if (!c) {
        check(false, "808: the 808 LENGTH knob sets how long a held note rings", "there is no such knob");
        return;
    }
    const auto spec = hem::ui::paramSpec(c->param);
    std::vector<double> t;
    for (float at : {spec.min, spec.def, spec.max}) {
        Keys k(k808);
        k.bus.set(c->param, at);
        const Envelope e(k.play(36, 16.0, 16.0));
        t.push_back(e.fallTime(60.0));
    }
    check(t[0] < 0.6 && t[1] > 2.0 && t[2] > 2.0 * t[1],
          "808: the 808 LENGTH knob sets how long a held note rings",
          "60 dB down after " + sec(t[0]) + " at the left stop, " + sec(t[1]) + " at the factory setting, " +
          sec(t[2]) + " at the right stop");
}

void gate_808_RollAndPadsRing() {
    // A C2 one bar long on the piano roll (2 s at 120 BPM).
    Session roll;
    roll.bus.set(ParamId::Phys_Mode, 2.0f);
    roll.glue.setPianoRoll({mk(0, 16, 36)});
    roll.frame();
    const Envelope r(roll.listen(2 * kSr).channels[0]);
    check(r.dbAt(1.0) > -24.0, "808 at factory settings: a one-bar piano roll note lasts the bar",
          "level after 1 s " + db(r.dbAt(1.0)) + ", 60 dB down after " + sec(r.fallTime(60.0)));

    // One hit on the beat's 808 row.
    Session pad;
    hem::midi::BeatPattern bp;
    bp.clear();
    bp.row(static_cast<hem::midi::DrumLane>(0)).steps[0].on = true;
    pad.glue.setBeatPattern(bp);
    pad.frame();
    const Envelope p(pad.listen(3 * kSr).channels[0]);
    check(p.dbAt(1.0) > -24.0, "808 at factory settings: a hit on the beat's 808 row rings on",
          "level after 1 s " + db(p.dbAt(1.0)) + ", 60 dB down after " + sec(p.fallTime(60.0)));
}

// ===========================================================================
// 2. The strings
// ===========================================================================

void gate_String_RingsAtFactory() {
    Keys k(kString);
    const Envelope e(k.play(57, 6.0, 6.0));   // A3
    check(e.fallTime(20.0) > 0.5 && e.fallTime(60.0) > 2.0,
          "Plucked string at factory settings: an A3 rings like a string, not a tick",
          "20 dB down after " + sec(e.fallTime(20.0)) + ", 60 dB down after " + sec(e.fallTime(60.0)));

    // The beat's banjo row plays the same string.
    Session pad;
    hem::midi::BeatPattern bp;
    bp.clear();
    bp.row(static_cast<hem::midi::DrumLane>(2)).steps[0].on = true;
    pad.glue.setBeatPattern(bp);
    pad.frame();
    const Envelope p(pad.listen(3 * kSr).channels[0]);
    check(p.fallTime(20.0) > 0.4, "Plucked string at factory settings: a hit on the beat's banjo row rings",
          "20 dB down after " + sec(p.fallTime(20.0)) + ", 60 dB down after " + sec(p.fallTime(60.0)));
}

void gate_String_DriveIsDrive() {
    // Harmonic Drive at 0, factory and full: the note dies away at the same
    // speed every time, and more drive means more harmonics.
    std::vector<double> fall, added, loud;
    std::vector<float>  clean;
    std::string s;
    for (float d : {0.0f, 0.3f, 1.0f}) {
        Keys k(kString);
        k.bus.set(ParamId::Phys_HarmonicDrive, d);
        const auto x = k.play(45, 4.0, 4.0);   // A2
        const Envelope e(x);
        fall.push_back(e.fallPerSecond(1.5, 3.5));
        if (clean.empty()) clean = x;
        added.push_back(addedDb(x, clean, 0.05, 0.8));
        loud.push_back(20.0 * std::log10(std::max(e.v[40], 1.0e-9)));
        s += (s.empty() ? "" : "; ") + std::string("drive ") + num(static_cast<double>(d)) + ": loses " + db(fall.back()) +
             " a second, 60 dB down after " + sec(e.fallTime(60.0)) + ", added harmonics " + db(added.back());
    }
    check(std::fabs(fall[0] - fall[1]) < 0.5 && std::fabs(fall[0] - fall[2]) < 0.5 && fall[0] > 5.0,
          "Plucked string: Harmonic Drive does not change how long the string rings", s);
    check(added[0] < -100.0 && added[1] > -50.0 && added[2] > added[1] + 6.0 && std::fabs(loud[2] - loud[0]) < 6.0,
          "Plucked string: Harmonic Drive adds harmonics",
          s + "; loudness moves " + db(loud[2] - loud[0]) + " from none to full");
}

void gate_String_LengthKnob() {
    const ControlDecl* c = control("Phys.StringRing");
    if (!c) {
        check(false, "Plucked string: the STRING RING knob sets how long it rings", "there is no such knob");
        return;
    }
    const auto spec = hem::ui::paramSpec(c->param);
    std::vector<double> t;
    for (float at : {spec.min, spec.def, spec.max}) {
        Keys k(kString);
        k.bus.set(c->param, at);
        t.push_back(Envelope(k.play(45, 16.0, 16.0)).fallTime(60.0));
    }
    check(t[0] < 0.6 && t[1] > 2.0 && t[2] > 2.0 * t[1],
          "Plucked string: the STRING RING knob sets how long it rings",
          "60 dB down after " + sec(t[0]) + " at the left stop, " + sec(t[1]) + " at the factory setting, " +
          sec(t[2]) + " at the right stop");
}

// ===========================================================================
// 3. The centre
// ===========================================================================

// How loud `got` is against `file`, dB.
double levelDb(const std::vector<float>& got, const std::vector<float>& file) {
    double gf = 0.0, ff = 0.0;
    for (std::size_t i = 0; i < std::min(got.size(), file.size()); ++i) {
        gf += static_cast<double>(got[i]) * static_cast<double>(file[i]);
        ff += static_cast<double>(file[i]) * static_cast<double>(file[i]);
    }
    return 20.0 * std::log10(std::max(std::fabs(gf / ff), 1.0e-9));
}

void gate_Centre_PlaysAtTheFilesLevel() {
    // A stereo file on a track, nothing touched.
    Session s;
    addTone(s, "Song", 220.0, 2.0, 0.4);
    const std::vector<float> file = s.glue.timeline().track(0).clips()[0].source->channels[0];
    s.frame();
    const WavBuffer live = s.listen(static_cast<std::int64_t>(file.size()));
    const WavBuffer wav  = s.bounce("centre_level");
    const auto stems     = exportStems(s, "centre_stems");
    const Stem* st       = findStem(stems, "Song");
    const double a = levelDb(live.channels[0], file), b = levelDb(wav.channels.at(0), file),
                 c = st ? levelDb(st->audio.channels[0], file) : -999.0, r = levelDb(wav.channels.at(1), file);
    double off = 0.0;
    for (std::size_t i = 0; i < file.size(); ++i) off = std::max(off, std::fabs(static_cast<double>(wav.channels[0][i] - file[i])));
    check(std::fabs(a) < 0.01 && std::fabs(b) < 0.01 && std::fabs(c) < 0.01 && std::fabs(r) < 0.01,
          "Track panned to the centre plays at its file's own level",
          "speakers " + db(a) + ", BOUNCE " + db(b) + " left " + db(r) + " right, STEM " + db(c) +
          " against the file; biggest difference between the bounce and the file " + num(off));
}

void gate_Pan_Sweep() {
    // From hard left to hard right: the side turned to stays at the file's
    // level, the other side only ever falls, and neither is ever louder.
    std::vector<double> l, r;
    std::string s;
    for (float p : {-1.0f, -0.5f, -0.1f, 0.0f, 0.1f, 0.5f, 1.0f}) {
        Session k;
        addTone(k, "Song", 220.0, 2.0, 0.4);
        const auto file = k.glue.timeline().track(0).clips()[0].source->channels[0];
        k.bus.set(mixerParam(0, MixerField::Pan), p);
        k.frame();
        const WavBuffer w = k.listen(static_cast<std::int64_t>(file.size()));
        l.push_back(levelDb(w.channels[0], file));
        r.push_back(levelDb(w.channels[1], file));
        s += (s.empty() ? "" : "; ") + num(static_cast<double>(p)) + ": " + db(l.back()) + " / " + db(r.back());
    }
    bool ok = true;
    for (std::size_t i = 0; i < l.size(); ++i) {
        if (i <= 3) ok = ok && std::fabs(l[i]) < 0.01;
        if (i >= 3) ok = ok && std::fabs(r[i]) < 0.01;
        if (i > 3)  ok = ok && l[i] < l[i - 1] - 0.1;
        if (i > 0 && i <= 3) ok = ok && r[i] > r[i - 1] + 0.1;
    }
    check(ok && l.back() < -100.0 && r.front() < -100.0,
          "PAN: the side you turn to stays at the file's level, the other side fades to nothing", s);
}

// ===========================================================================
// 4. Notes on top of ringing notes
// ===========================================================================

// The biggest corner in the waveform: a click is a jump, and a jump is large
// here where a low smooth tone is not.
double corner(const std::vector<float>& x, double from, double to) {
    double d = 0.0;
    for (auto i = static_cast<std::size_t>(from * kSr) + 2; i < std::min(x.size(), static_cast<std::size_t>(to * kSr)); ++i)
        d = std::max(d, std::fabs(static_cast<double>(x[i]) - 2.0 * static_cast<double>(x[i - 1]) + static_cast<double>(x[i - 2])));
    return d;
}

void gate_KeyUp_And_NewNotes() {
    // Let go after 1 s: the 808 fades in a quarter second, no thud, no hum.
    Keys k(k808);
    const auto x = k.play(36, 1.0, 2.0);
    const Envelope e(x);
    check(e.dbAt(0.95) > -20.0 && e.dbAt(1.4) < -60.0,
          "808: letting go of the key ends the note in a quarter second",
          "level just before " + db(e.dbAt(0.95)) + ", 0.4 s after " + db(e.dbAt(1.4)));

    // Twenty 808 notes on top of each other, all keys held: more notes than
    // the synth has voices, and none may click. A click would be as tall as
    // the note it cuts (over 0.1 here).
    Keys m(k808);
    m.bus.set(ParamId::Phys_HarmonicDrive, 0.0f);
    m.bus.set(ParamId::Phys_PitchEnvelope, 0.0f);
    std::vector<float> all;
    for (int i = 0; i < 20; ++i) {
        m.bus.set(hem::ui::keyboardKeyParam(24 + i), 1.0f);
        m.run(all, 0.1);
    }
    // One key struck again and again while it rings.
    for (int i = 0; i < 10; ++i) {
        m.bus.set(hem::ui::keyboardKeyParam(30), i % 2 ? 1.0f : 0.0f);
        m.run(all, 0.1);
    }
    const double c = corner(all, 0.0, 3.0);
    check(peak({kSr, 2, {all, all}}) > 0.3 && c < 0.02,
          "808: new notes on top of ringing ones never click", "biggest corner in the wave " + num(c));

    // The beat's 808 row hit every beat, each hit cutting the last.
    Session pad;
    pad.bus.set(ParamId::Phys_HarmonicDrive, 0.0f);
    pad.bus.set(ParamId::Phys_PitchEnvelope, 0.0f);
    hem::midi::BeatPattern bp;
    bp.clear();
    for (std::size_t st = 0; st < 32; st += 3) bp.row(static_cast<hem::midi::DrumLane>(0)).steps[st].on = true;
    pad.glue.setBeatPattern(bp);
    pad.frame();
    const auto p = pad.listen(4 * kSr).channels[0];
    check(corner(p, 0.0, 4.0) < 0.01, "808: hits on the beat's 808 row that cut a ringing one never click",
          "biggest corner in the wave " + num(corner(p, 0.0, 4.0)));
}

// ===========================================================================
// 5. Songs saved by 0.1.3
// ===========================================================================

// Open one of the 0.1.3 songs the way the OPEN button does.
void openOld(Session& s, int song) {
    s.press(ParamId::FileOpen, std::string(HEM_TEST_FIXTURE_DIR) + "/old_songs/song" + std::to_string(song));
    s.frame();
}

WavBuffer oldBounce(int song) {
    return hem::project::readAudioFile(std::string(HEM_TEST_FIXTURE_DIR) + "/old_songs/song" +
                                       std::to_string(song) + "/bounce_0.1.3.flac");
}

void gate_OldSongs_SoundTheSame() {
    for (int song : {1, 2}) {
        const WavBuffer was = oldBounce(song);
        Session s;
        openOld(s, song);
        const WavBuffer now = s.bounce("old_song_bounce");
        const double d = worst(now, was);
        // -80 dBFS: other compilers round sin() and tanh() differently.
        check(was.numFrames() > kSr && now.numFrames() == was.numFrames() && peak(was) > 0.3 && d < 1.0e-4,
              ("Old song " + std::to_string(song) + " saved by 0.1.3 bounces the same as in 0.1.3").c_str(),
              "biggest difference " + num(d) + " (" + db(20.0 * std::log10(std::max(d, 1.0e-12))) + "), length " +
              num(static_cast<double>(now.numFrames())) + " and " + num(static_cast<double>(was.numFrames())) +
              " samples; " + s.status);

        // Saved again and opened again: still the old sound.
        const std::string again = freshDir("old_song_again");
        s.press(ParamId::FileSave, again);
        Session t;
        t.press(ParamId::FileOpen, again);
        t.frame();
        const double d2 = worst(t.bounce("old_song_bounce2"), was);
        check(d2 < 1.0e-4,
              ("Old song " + std::to_string(song) + " saved by this version and opened again still bounces the same").c_str(),
              "biggest difference " + num(d2));
    }
}

// Today's voices in old-song mode against the 0.1.3 voices themselves: every
// instrument, every knob, chords, slides, bends, more notes than voices.
void gate_OldVoices_BitForBit() {
    std::mt19937 rng(1234);
    const auto pick = [&](float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(rng); };
    double worstDiff = 0.0, loudest = 0.0;
    int    notes = 0;
    for (int take = 0; take < 30; ++take) {
        hem::dsp::KeyboardSynth  now;
        hem::v013::KeyboardSynth was;
        now.setSampleRate(kSr);
        was.setSampleRate(kSr);
        hem::dsp::ForgeParams  a;
        hem::v013::ForgeParams b;
        a.stringRing = a.subRing = 0.0f;
        a.mode = b.mode = take % 3;
        std::vector<int> down;
        for (int block = 0; block < 120; ++block) {
            if (block % 15 == 0) {
                a.stringTension = b.stringTension = pick(0.0f, 1.0f);
                a.pickPosition  = b.pickPosition  = pick(0.0f, 1.0f);
                a.bodyResonance = b.bodyResonance = pick(0.0f, 1.0f);
                a.subWeight     = b.subWeight     = pick(0.0f, 1.0f);
                a.harmonicDrive = b.harmonicDrive = pick(0.0f, 1.0f);
                a.pitchEnvelope = b.pitchEnvelope = pick(0.0f, 1.0f);
                a.exciterType   = b.exciterType   = pick(0.0f, 1.0f);
                a.fretBuzz      = b.fretBuzz      = pick(0.0f, 1.0f) > 0.5f ? pick(0.0f, 1.0f) : 0.0f;
                a.subSaturation = b.subSaturation = pick(0.0f, 1.0f) > 0.5f ? pick(0.0f, 1.0f) : 0.0f;
                a.glideTime     = b.glideTime     = pick(0.0f, 0.4f);
                a.woodDamping   = b.woodDamping   = pick(0.0f, 1.0f);
                a.pitchBend     = b.pitchBend     = pick(-1.0f, 1.0f);
                a.modWheel      = b.modWheel      = pick(0.0f, 1.0f);
                now.setParams(a);
                was.setParams(b);
            }
            if (pick(0.0f, 1.0f) < 0.4f) {
                const int   n = static_cast<int>(pick(24.0f, 84.0f));
                const float v = pick(0.2f, 1.0f);
                now.noteOn(n, v);
                was.noteOn(n, v);
                down.push_back(n);
                ++notes;
            }
            if (down.size() > 7 || (!down.empty() && pick(0.0f, 1.0f) < 0.3f)) {
                now.noteOff(down.front());
                was.noteOff(down.front());
                down.erase(down.begin());
            }
            for (int i = 0; i < 256; ++i) {
                const float x = now.process(), y = was.process();
                worstDiff = std::max(worstDiff, std::fabs(static_cast<double>(x - y)));
                loudest   = std::max(loudest, std::fabs(static_cast<double>(y)));
            }
        }
    }
    check(worstDiff < 1.0e-6 && loudest > 0.3 && notes > 1000,
          "Old songs: the strings, fiddle and 808 are the 0.1.3 ones, sample for sample, at every knob setting",
          std::to_string(notes) + " notes, biggest difference " + num(worstDiff));
}

void gate_OldSongs_LengthAndNew() {
    // In an old song, 808 LENGTH brings in the new 808 and nothing else, and
    // STRING RING the new strings and nothing else. The song says so.
    for (const auto& [knob, mark, other] : {std::array{ParamId::Phys_SubLength, ParamId::Song_Old808, ParamId::Song_OldStrings},
                                            std::array{ParamId::Phys_StringRing, ParamId::Song_OldStrings, ParamId::Song_Old808}}) {
        Session s;
        openOld(s, 2);
        const auto on = [&](ParamId p) { return s.bus.get(p) >= 0.5f; };
        s.frame();   // looking at it changes nothing
        const bool old = on(mark) && on(other) && on(ParamId::Song_OldPanLaw) && s.status.find("older song") != std::string::npos;
        s.bus.set(knob, 0.9f);
        s.frame();
        const std::string said = s.glue.takeStatus();
        const double d = worst(s.bounce("old_song_length"), oldBounce(2));
        check(old && !on(mark) && on(other) && on(ParamId::Song_OldPanLaw) && !said.empty() && d > 0.01,
              knob == ParamId::Phys_SubLength
                  ? "Old songs: turning 808 LENGTH brings in the new 808 and leaves the rest old"
                  : "Old songs: turning STRING RING brings in the new strings and leaves the rest old",
              "\"" + said + "\"");
    }

    Session s;
    openOld(s, 2);
    // NEW after an old song: new sound, and it stays new through SAVE and OPEN.
    s.press(ParamId::FileNew, freshDir("old_song_new"));
    s.frame();
    const auto listenTo = [](Session& t) {
        t.bus.set(ParamId::Phys_Mode, 2.0f);
        t.glue.setPianoRoll({mk(0, 16, 36)});
        t.frame();
        return t.bounce("old_song_new_bounce");
    };
    addTone(s, "Song", 220.0, 2.0, 0.3);
    s.bus.set(ParamId::Phys_SubLength, 0.85f);
    const WavBuffer fresh = listenTo(s);
    const std::string dir = freshDir("new_song");
    s.press(ParamId::FileSave, dir);
    Session t;
    openOld(t, 1);   // an old song was open before
    t.press(ParamId::FileOpen, dir);
    const bool nw = t.status.find("older song") == std::string::npos;
    t.frame();
    const double length = static_cast<double>(t.bus.get(ParamId::Phys_SubLength));
    const double again = worst(listenTo(t), fresh);
    check(nw && again == 0.0 && std::fabs(length - 0.85) < 1.0e-6 && Envelope(fresh.channels[0]).dbAt(1.5) > -24.0,
          "New songs: SAVE and OPEN keep the new sound and the 808 LENGTH setting",
          "biggest difference after opening again " + num(again) + ", 808 LENGTH " + num(length));
}

} // namespace

void runSoundGates() {
    gate_808_HeldNoteRings();
    gate_808_FactoryPunch();
    gate_808_LengthKnob();
    gate_808_RollAndPadsRing();
    gate_String_RingsAtFactory();
    gate_String_DriveIsDrive();
    gate_String_LengthKnob();
    gate_Centre_PlaysAtTheFilesLevel();
    gate_Pan_Sweep();
    gate_KeyUp_And_NewNotes();
    gate_OldSongs_SoundTheSame();
    gate_OldVoices_BitForBit();
    gate_OldSongs_LengthAndNew();
}

} // namespace hem::test
