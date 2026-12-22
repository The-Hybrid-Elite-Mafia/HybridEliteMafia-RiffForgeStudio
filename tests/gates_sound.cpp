// How the instruments and tracks sound at FACTORY settings: the 808 and the
// strings ring, Harmonic Drive only drives, a centred track plays at its
// file's level -- and songs saved by 0.1.3 keep the sound they had.

#include "TestKit.hpp"
#include "SessionKit.hpp"
#include "project/AudioFileRead.hpp"

namespace hem::test {

namespace {

using namespace kit;
using hem::ui::ControlDecl;

#ifndef HEM_TEST_FIXTURE_DIR
#define HEM_TEST_FIXTURE_DIR "tests/fixtures"
#endif

std::string sec(double v) { char b[32]; std::snprintf(b, sizeof b, "%.2f s", v); return b; }
std::string db(double v)  { char b[32]; std::snprintf(b, sizeof b, "%.2f dB", v); return b; }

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

// Loudness of one harmonic.
double tone(const std::vector<float>& x, double from, double to, double hz) {
    double re = 0.0, im = 0.0, w = 0.0;
    const auto a = static_cast<std::size_t>(from * kSr), b = std::min(x.size(), static_cast<std::size_t>(to * kSr));
    for (std::size_t i = a; i < b; ++i) {
        const double win = 0.5 - 0.5 * std::cos(2.0 * kPi * static_cast<double>(i - a) / static_cast<double>(b - a));
        const double ph  = 2.0 * kPi * hz * static_cast<double>(i) / kSr;
        re += win * static_cast<double>(x[i]) * std::cos(ph);
        im += win * static_cast<double>(x[i]) * std::sin(ph);
        w  += win;
    }
    return 2.0 * std::sqrt(re * re + im * im) / w;
}

// How much harder harmonics 3, 5 and 7 stand out than the note itself, dB.
double oddHarmonicsDb(const std::vector<float>& x, double from, double to, double hz) {
    double e = 0.0;
    for (int k : {3, 5, 7}) { const double h = tone(x, from, to, hz * k); e += h * h; }
    return 20.0 * std::log10(std::max(std::sqrt(e), 1.0e-12) / std::max(tone(x, from, to, hz), 1.0e-12));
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

void gate_808_LengthKnob() {
    const ControlDecl* c = control("Phys.Length");
    if (!c) {
        check(false, "808: a LENGTH knob sets how long a held note rings", "there is no such knob");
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
          "808: the LENGTH knob sets how long a held note rings",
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
    std::vector<double> fall, odd, loud;
    std::string s;
    for (float d : {0.0f, 0.3f, 1.0f}) {
        Keys k(kString);
        k.bus.set(ParamId::Phys_HarmonicDrive, d);
        const auto x = k.play(45, 4.0, 4.0);   // A2
        const Envelope e(x);
        fall.push_back(e.fallPerSecond(1.5, 3.5));
        odd.push_back(oddHarmonicsDb(x, 0.4, 0.8, 110.0));
        loud.push_back(20.0 * std::log10(std::max(e.v[40], 1.0e-9)));
        s += (s.empty() ? "" : "; ") + std::string("drive ") + num(static_cast<double>(d)) + ": 60 dB down after " +
             sec(e.fallTime(60.0)) + ", harmonics " + db(odd.back());
    }
    check(std::fabs(fall[0] - fall[1]) < 0.5 && std::fabs(fall[0] - fall[2]) < 0.5 && fall[0] > 5.0,
          "Plucked string: Harmonic Drive does not change how long the string rings", s);
    check(odd[1] > odd[0] + 0.3 && odd[2] > odd[1] + 3.0 && std::fabs(loud[2] - loud[0]) < 6.0,
          "Plucked string: Harmonic Drive adds harmonics",
          s + "; loudness moves " + db(loud[2] - loud[0]) + " from none to full");
}

void gate_String_LengthKnob() {
    const ControlDecl* c = control("Phys.Length");
    if (!c) {
        check(false, "Plucked string: the LENGTH knob sets how long it rings", "there is no such knob");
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
          "Plucked string: the LENGTH knob sets how long it rings",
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
// 4. Songs saved by 0.1.3
// ===========================================================================

// Open one of the 0.1.3 songs the way the OPEN button does.
std::string openOld(Session& s, int song) {
    const fs::path from = fs::path(HEM_TEST_FIXTURE_DIR) / "old_songs" / ("song" + std::to_string(song));
    const std::string dir = freshDir("old_song" + std::to_string(song));
    std::error_code ec;
    fs::copy(from, dir, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    s.press(ParamId::FileOpen, dir);
    s.frame();
    return dir;
}

WavBuffer oldBounce(int song) {
    return hem::project::readAudioFile(std::string(HEM_TEST_FIXTURE_DIR) + "/old_songs/song" +
                                       std::to_string(song) + "/bounce_0.1.3.flac");
}

void gate_OldSongs_SoundTheSame() {
    for (int song : {1, 2}) {
        const WavBuffer was = oldBounce(song);
        Session s;
        const std::string dir = openOld(s, song);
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

} // namespace

void runSoundGates() {
    gate_808_HeldNoteRings();
    gate_808_LengthKnob();
    gate_808_RollAndPadsRing();
    gate_String_RingsAtFactory();
    gate_String_DriveIsDrive();
    gate_String_LengthKnob();
    gate_Centre_PlaysAtTheFilesLevel();
    gate_Pan_Sweep();
    gate_OldSongs_SoundTheSame();
}

} // namespace hem::test
