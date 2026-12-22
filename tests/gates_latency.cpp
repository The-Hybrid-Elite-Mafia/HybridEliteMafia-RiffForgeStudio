// Plugin delay gates. A plugin that looks ahead (a limiter, a linear-phase
// EQ, a pitch shifter) hands its sound back late and tells the host by how
// many samples. RiffForge must hold everything else back by the same amount,
// so the song sounds exactly as tight as it does without the plugin:
//   * in playback, in the bounce and in every stem;
//   * for clips, beat, piano roll, reverb / delay sends and the metronome;
//   * after starting in the middle, locating, looping, muting, and when a
//     plugin changes its delay while the song plays;
//   * for a recorded take, which must land where the performer heard it.
// The yardstick is always the same song without plugins: the plugins here
// only delay, so once lined up the sound must be the same sample for sample.

#include "TestKit.hpp"
#include "AllocProbe.hpp"
#include "SessionKit.hpp"

#include "ui/FaceFeed.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace hem::test {

namespace {

using namespace hem::test::kit;

constexpr int kDeep = 5000;   // more than nine audio blocks, like a linear-phase EQ

// A noise burst every quarter second, different for every seed: any shift,
// repeat or gap shows up at once.
std::shared_ptr<hem::SourceBuffer> burstSource(double seconds, std::uint32_t seed, double level = 0.12) {
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate  = kSr;
    src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(static_cast<std::size_t>(seconds * kSr)));
    std::uint32_t x = seed * 2654435761u + 1u;
    auto& y = src->channels[0];
    for (std::size_t i = 0; i < y.size(); ++i) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        const double env = std::exp(-static_cast<double>(i % 12000) / 3000.0);
        y[i] = static_cast<float>(level * env * (static_cast<double>(x) / 2147483648.0 - 1.0));
    }
    return src;
}

void addClip(Session& s, const std::string& track, std::shared_ptr<hem::SourceBuffer> src,
             double startSeconds = 0.0) {
    hem::ClipPlacement pl;
    pl.timelineStartSamples = static_cast<std::int64_t>(startSeconds * kSr);
    pl.lengthSamples        = src->frames();
    auto& tl = s.glue.timeline();
    tl.addClipToTrack(tl.addTrack(track), std::move(src), pl);
}

// One loud sample at `seconds`.
void addClick(Session& s, const std::string& track, double seconds) {
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate  = kSr;
    src->numChannels = 1;
    src->channels.assign(1, std::vector<float>(16, 0.0f));
    src->channels[0][0] = 0.5f;
    addClip(s, track, src, seconds);
}

// Load the stand-in that only delays: gain x1, `samples` late.
Vst3Plugin* setDelay(Session& s, hem::vst::InsertChain& chain, int slot, int samples) {
    Vst3Plugin* p = chain.plugin(slot);
    if (!p) {
        const auto* d = fixturePlugin(fx::kGainLatencyName);
        std::string err;
        if (!d || !chain.load(slot, d->modulePath, d->classUid, err)) return nullptr;
        p = chain.plugin(slot);
    }
    p->setParameter(fx::kGainParam, 0.5);
    p->setParameter(fx::kDelayParam, static_cast<double>(samples) / fx::kMaxTestLatency);
    p->saveState();   // delivers the knobs although nothing plays
    chain.idle();
    s.frame();
    return p;
}

int loudestAt(const std::vector<float>& x) {
    std::size_t best = 0;
    for (std::size_t i = 0; i < x.size(); ++i)
        if (std::fabs(x[i]) > std::fabs(x[best])) best = i;
    return x.empty() || x[best] == 0.0f ? -1 : static_cast<int>(best);
}

// A stretch of recorded output.
struct Sound {
    std::vector<float> l, r;
};

// A live device that keeps running: raw output, block by block.
struct Live : Sound {
    Session&               s;
    hem::audio::AudioIo    io;
    std::vector<float>     block = std::vector<float>(kBlock * 2);
    std::uint64_t          heapOps = 0;

    explicit Live(Session& session) : s(session), io(static_cast<double>(kSr), kBlock, session.glue, session.bus) {}

    void run(int blocks, const float* in = nullptr) {
        for (int b = 0; b < blocks; ++b) {
            s.frame();
            const AllocCounts a = threadAllocCounts();
            io.processBlock(in ? in + static_cast<std::size_t>(b) * kBlock * 2 : nullptr, block.data());
            const AllocCounts z = threadAllocCounts();
            heapOps += (z.allocs - a.allocs) + (z.frees - a.frees);
            for (std::size_t i = 0; i < kBlock; ++i) {
                l.push_back(block[2 * i]);
                r.push_back(block[2 * i + 1]);
            }
        }
    }
    void press(ParamId button) { s.bus.fire(button); s.frame(); }
    void locate(double seconds) { s.glue.transport().setPositionSamples(static_cast<std::int64_t>(seconds * kSr)); }
};

// Largest difference between `late`, moved earlier by `shift` samples, and
// `ref`, over the samples both have.
double worstShifted(const Sound& late, const Sound& ref, std::size_t shift) {
    double d = 0.0;
    for (std::size_t i = 0; i + shift < late.l.size() && i < ref.l.size(); ++i) {
        d = std::max(d, static_cast<double>(std::fabs(late.l[i + shift] - ref.l[i])));
        d = std::max(d, static_cast<double>(std::fabs(late.r[i + shift] - ref.r[i])));
    }
    return d;
}

float loudest(const std::vector<float>& x, std::size_t from, std::size_t to) {
    float p = 0.0f;
    for (std::size_t i = from; i < std::min(to, x.size()); ++i) p = std::max(p, std::fabs(x[i]));
    return p;
}

// Two clicks at the same moment, track 1 hard left and track 2 hard right.
void twoClicks(Session& s) {
    addClick(s, "Lead", 1.0);
    addClick(s, "Band", 1.0);
    s.bus.set(mixerParam(0, MixerField::Pan), -1.0f);
    s.bus.set(mixerParam(1, MixerField::Pan), 1.0f);
    s.frame();
}

void gate_Delay_TwoTracksLineUp() {
    Session s;
    twoClicks(s);
    setDelay(s, s.glue.channelInserts(0), 0, kDeep);
    const auto report = [](const WavBuffer& w) {
        return "track 1 (plugin) at " + num(loudestAt(w.channels[0])) + ", track 2 (no plugin) at " +
               num(loudestAt(w.channels[1]));
    };
    const WavBuffer live = s.listen(2LL * kSr);
    check(loudestAt(live.channels[0]) == kSr && loudestAt(live.channels[1]) == kSr,
          "PLUGIN DELAY playback: a 5000-sample plugin on track 1 does not make track 1 late", report(live));
    const WavBuffer w = s.bounce("delay_clicks");
    check(loudestAt(w.channels[0]) == kSr && loudestAt(w.channels[1]) == kSr,
          "PLUGIN DELAY bounce: both tracks land on the same sample, where they are on the timeline", report(w));

    const auto stems = exportStems(s, "delay_clicks_stems");
    const Stem* a = findStem(stems, "Lead");
    const Stem* b = findStem(stems, "Band");
    const int at1 = a ? loudestAt(a->audio.channels[0]) : -1;
    const int at2 = b ? loudestAt(b->audio.channels[1]) : -1;
    check(at1 == kSr && at2 == kSr,
          "PLUGIN DELAY stems: the stem of the track with the plugin is not late",
          "Lead at " + num(at1) + ", Band at " + num(at2));

    // Five plugins in a row add up; so does a bypassed one (bypass keeps the timing).
    for (int slot = 1; slot < 5; ++slot) setDelay(s, s.glue.channelInserts(0), slot, 700 + slot);
    s.glue.channelInserts(0).setBypassed(2, true);
    const WavBuffer five = s.listen(2LL * kSr);
    check(loudestAt(five.channels[0]) == kSr && loudestAt(five.channels[1]) == kSr,
          "PLUGIN DELAY playback: five delaying plugins in a row, one of them bypassed, still on time",
          report(five));
}

// Everything the mixer can play at once.
void fullSong(Session& s) {
    addClip(s, "Banjo", burstSource(3.0, 1));
    addClip(s, "Fiddle", burstSource(3.5, 2));
    addClip(s, "Slide", burstSource(3.2, 3));
    s.glue.setBeatPattern(hem::midi::generateCountryTrapPattern());
    s.glue.setPianoRoll(riff());
    s.bus.set(mixerParam(0, MixerField::Pan), -0.4f);
    s.bus.set(mixerParam(1, MixerField::Pan), 0.5f);
    s.bus.set(mixerParam(0, MixerField::AuxB), 0.3f);
    s.bus.set(mixerParam(1, MixerField::AuxA), 0.4f);
    s.bus.set(mixerParam(2, MixerField::AuxA), 0.2f);
    s.frame();
}

void gate_Delay_FullSongSoundsTheSame() {
    Session ref, s;
    fullSong(ref);
    fullSong(s);
    setDelay(s, s.glue.channelInserts(0), 0, kDeep);
    setDelay(s, s.glue.channelInserts(1), 3, 64);
    setDelay(s, s.glue.masterInserts(), 0, 777);

    const WavBuffer liveRef = ref.listen(4LL * kSr);
    const WavBuffer live    = s.listen(4LL * kSr);
    check(peak(liveRef) > 0.2 && worst(live, liveRef) < 1.0e-6,
          "PLUGIN DELAY playback: tracks, beat, piano roll, reverb and delay sends stay together with three delaying plugins",
          "largest difference from the song without them " + num(worst(live, liveRef)));

    const WavBuffer mixRef = ref.bounce("delay_full_ref");
    const WavBuffer mix    = s.bounce("delay_full");
    check(mix.numFrames() == mixRef.numFrames() && worst(mix, mixRef) < 1.0e-6,
          "PLUGIN DELAY bounce: the same song, same length, first sample to last",
          num(static_cast<double>(mix.numFrames())) + " samples, largest difference " + num(worst(mix, mixRef)));

    const auto stemsRef = exportStems(ref, "delay_full_stems_ref");
    const auto stems    = exportStems(s, "delay_full_stems");
    double off = stems.size() == stemsRef.size() && !stems.empty() ? 0.0 : 1.0e9;
    for (std::size_t i = 0; i < stems.size() && i < stemsRef.size(); ++i)
        off = std::max(off, worst(stems[i].audio, stemsRef[i].audio));
    // This song's stems miss its bounce by about -99 dB even without plugins;
    // the plugins must not add to that.
    const double sumRef = worst(sumOf(stemsRef), mixRef), sum = worst(sumOf(stems), mix);
    check(off < 1.0e-6 && sumRef < 1.0e-4 && sum <= sumRef + 1.0e-7,
          "PLUGIN DELAY stems: every stem is on time and together they are the bounce",
          num(static_cast<double>(stems.size())) + " stems, largest difference " + num(off) +
          ", sum off by " + num(sum) + " (without plugins " + num(sumRef) + ")");
}

void gate_Delay_MetronomeStaysOnTheBeat() {
    // A clip click on beat 2; the metronome clicks on every beat. 120 BPM.
    const auto build = [](Session& s) {
        addClip(s, "Banjo", burstSource(2.0, 4));
        s.bus.set(ParamId::SessionBpm, 120.0f);
        s.bus.set(ParamId::TransportMetronome, 1.0f);
        s.frame();
    };
    Session ref, s;
    build(ref);
    build(s);
    setDelay(s, s.glue.channelInserts(0), 0, 3000);
    setDelay(s, s.glue.masterInserts(), 1, 2000);
    const double off = worst(s.listen(2LL * kSr), ref.listen(2LL * kSr));
    check(off < 1.0e-6, "PLUGIN DELAY metronome: the click stays on the beat with delaying plugins on a track and the master",
          "largest difference " + num(off));
}

void gate_Delay_StartLocateLoop() {
    // The same moves on both sessions; the one with the plugins may answer
    // later (that is what the delay is), but never differently.
    const auto play = [](Session& s, Live& live) {
        live.press(ParamId::TransportPlay);
        live.run(60);
        live.press(ParamId::TransportStop);
        live.run(40);
        live.locate(1.3);                       // start in the middle
        live.press(ParamId::TransportPlay);
        live.run(70);
        live.locate(0.4);                       // jump while playing
        live.run(50);
        s.glue.transport().setLoopRegion(48000 / 2, 48000 / 2 + 4100);   // shorter than the plugin's delay
        s.glue.transport().setLoopEnabled(true);
        live.run(120);
        s.glue.transport().setLoopEnabled(false);
        live.run(60);
        live.press(ParamId::TransportStop);
        live.run(40);
    };
    Session ref, s;
    for (Session* x : {&ref, &s}) {
        addClip(*x, "Banjo", burstSource(4.0, 5));
        addClip(*x, "Fiddle", burstSource(4.0, 6));
        x->glue.setBeatPattern(hem::midi::generateCountryTrapPattern());
        x->frame();
    }
    setDelay(s, s.glue.channelInserts(0), 0, kDeep);
    setDelay(s, s.glue.channelInserts(1), 0, 300);

    Live a(ref), b(s);
    play(ref, a);
    play(s, b);
    const auto extra = static_cast<std::size_t>(b.io.latencyFrames() - a.io.latencyFrames());

    // STOP is answered at once in both, so compare up to the first STOP, and
    // from the second PLAY to the second STOP.
    const auto part = [](const Live& x, int fromBlock, int toBlock) {
        const int i = fromBlock * static_cast<int>(kBlock), j = toBlock * static_cast<int>(kBlock);
        return Sound{{x.l.begin() + i, x.l.begin() + j}, {x.r.begin() + i, x.r.begin() + j}};
    };
    const Sound a1 = part(a, 0, 60), b1 = part(b, 0, 60);
    const Sound a2 = part(a, 100, 400), b2 = part(b, 100, 400);
    check(extra == static_cast<std::size_t>(kDeep) && worstShifted(b1, a1, extra) < 1.0e-6,
          "PLUGIN DELAY: PLAY from the top plays the song on time from its first sample",
          "engine reports " + num(static_cast<double>(extra)) + " samples extra, largest difference " +
          num(worstShifted(b1, a1, extra)));
    check(loudest(a2.l, 0, 30000) > 0.05f && worstShifted(b2, a2, extra) < 1.0e-6,
          "PLUGIN DELAY: starting in the middle, jumping while playing and a loop shorter than the delay all stay on time",
          "largest difference " + num(worstShifted(b2, a2, extra)));

    const auto lead = static_cast<std::size_t>(b.io.latencyFrames());
    const float early = std::max(loudest(b2.l, 0, lead), loudest(b2.r, 0, lead));
    check(early == 0.0f, "PLUGIN DELAY: PLAY never starts with left-over sound from before the last STOP",
          "loudest sample before the song starts: " + num(static_cast<double>(early)));
    check(loudest(b.l, b.l.size() - 20 * kBlock, b.l.size()) == 0.0f,
          "PLUGIN DELAY: STOP goes quiet and stays quiet");
}

void gate_Delay_NoOldSoundOnMasterOrUnmute() {
    // Noise for 1 s, then nothing. Whatever plays later is old sound.
    Session s;
    addClip(s, "Banjo", burstSource(1.0, 7, 0.4));
    setDelay(s, s.glue.channelInserts(0), 0, kDeep);
    setDelay(s, s.glue.masterInserts(), 0, kDeep);
    Live live(s);
    live.press(ParamId::TransportPlay);
    live.run(80);
    live.press(ParamId::TransportStop);
    live.run(40);
    live.locate(2.0);
    live.press(ParamId::TransportPlay);
    const std::size_t from = live.l.size();
    live.run(60);
    const float old = loudest(live.l, from, live.l.size());
    check(loudest(live.l, 0, from) > 0.1f && old == 0.0f,
          "PLUGIN DELAY: playing an empty part after STOP is silent (no old sound from a track or master plugin)",
          "loudest sample " + num(static_cast<double>(old)));
    live.press(ParamId::TransportStop);
    live.run(40);

    live.locate(0.0);
    live.press(ParamId::TransportPlay);
    live.run(60);
    s.bus.set(mixerParam(0, MixerField::Mute), 1.0f);
    live.run(100);   // well past the end of the noise
    const std::size_t unmuted = live.l.size();
    s.bus.set(mixerParam(0, MixerField::Mute), 0.0f);
    live.run(60);
    const float back = loudest(live.l, unmuted, live.l.size());
    check(back == 0.0f, "PLUGIN DELAY: un-muting a track does not play what it held from before the mute",
          "loudest sample " + num(static_cast<double>(back)));
}

void gate_Delay_ChangesWhilePlaying() {
    Session s;
    addClick(s, "Lead", 3.0);
    addClick(s, "Band", 3.0);
    s.bus.set(mixerParam(0, MixerField::Pan), -1.0f);
    s.bus.set(mixerParam(1, MixerField::Pan), 1.0f);
    setDelay(s, s.glue.channelInserts(0), 0, 64);
    Live live(s);
    live.press(ParamId::TransportPlay);
    live.run(60);
    // The user switches the plugin to a deeper mode while the song plays.
    s.glue.channelInserts(0).plugin(0)->setParameter(fx::kDelayParam, 9000.0 / fx::kMaxTestLatency);
    live.run(60);
    const int now = s.glue.channelInserts(0).latencySamples();
    live.run(240);
    const int a = loudestAt(live.l), b = loudestAt(live.r);
    check(now == 9000 && a > 0 && a == b,
          "PLUGIN DELAY: a plugin that changes its delay while the song plays is lined up again by itself",
          "plugin now reports " + num(now) + ", track 1 at " + num(a) + ", track 2 at " + num(b));
    check(a == 3 * kSr + live.io.latencyFrames(),
          "PLUGIN DELAY: the engine reports the new total delay, and the sound really has it",
          "heard " + num(a - 3 * kSr) + " samples after its place, engine says " + num(live.io.latencyFrames()));
    check(live.heapOps == 0, "PLUGIN DELAY: no memory is allocated or freed on the audio thread",
          num(static_cast<double>(live.heapOps)) + " heap calls in " + num(static_cast<double>(live.l.size() / kBlock)) + " blocks");

    // Taking the plugin out while the song plays: back to no extra delay.
    live.press(ParamId::TransportStop);
    live.run(40);
    live.locate(0.0);
    live.l.clear();
    live.r.clear();
    live.press(ParamId::TransportPlay);
    live.run(60);
    s.glue.channelInserts(0).remove(0);
    live.run(300);
    const int c = loudestAt(live.l), d = loudestAt(live.r);
    check(c > 0 && c == d && c == 3 * kSr + live.io.latencyFrames(),
          "PLUGIN DELAY: taking the plugin out while the song plays lines everything up again",
          "track 1 at " + num(c) + ", track 2 at " + num(d));
}

void gate_Delay_RecordedTakeLandsOnTheBeat() {
    // Track 1 has a click at 1 s and a delaying plugin; so has the master.
    // The performer plays exactly when that click is heard. Track 2 records.
    const auto build = [](Session& s) {
        addClick(s, "Guide", 1.0);
        s.glue.timeline().addTrack("Take");
        setDelay(s, s.glue.channelInserts(0), 0, kDeep);
        setDelay(s, s.glue.masterInserts(), 0, 1500);
    };
    int heard = -1;
    {
        Session s;
        build(s);
        Live live(s);
        live.press(ParamId::TransportPlay);
        live.run(140);
        heard = loudestAt(live.l);
    }
    Session s;
    build(s);
    Live live(s);
    live.io.setInputChannels(2);
    s.bus.set(mixerParam(1, MixerField::RecArm), 1.0f);
    s.frame();
    std::vector<float> in(140 * kBlock * 2, 0.0f);
    if (heard >= 0) in[static_cast<std::size_t>(heard) * 2] = in[static_cast<std::size_t>(heard) * 2 + 1] = 0.7f;
    live.press(ParamId::TransportRecord);
    for (int b = 0; b < 140; ++b) {
        live.run(1, in.data() + static_cast<std::size_t>(b) * kBlock * 2);
        hem::project::commitLiveTake(s.glue, s.bus, live.io.capture());
    }
    live.press(ParamId::TransportStop);
    live.run(1);
    hem::project::commitLiveTake(s.glue, s.bus, live.io.capture());

    std::int64_t at = -1;
    int track = -1;
    const auto& tl = s.glue.timeline();
    for (int t = 0; t < tl.numTracks(); ++t)
        for (const auto& c : tl.track(t).clips()) {
            if (t == 0) continue;   // the guide itself
            const auto& pl = c.clip.placement();
            const auto src = c.source;
            for (std::int64_t p = pl.timelineStartSamples; p < pl.timelineStartSamples + pl.lengthSamples; ++p) {
                const std::int64_t i = c.clip.timelineToSource(p);
                if (i >= 0 && i < src->frames() && src->channels[0][static_cast<std::size_t>(i)] > 0.5f) { at = p; track = t; }
            }
        }
    check(heard > 0 && at == kSr,
          "PLUGIN DELAY recording: a take played along with the song lands exactly where it was heard",
          "guide click at " + num(kSr) + ", heard at output sample " + num(heard) + ", take landed at " +
          num(static_cast<double>(at)) + " on track " + num(track + 1));
}

void gate_Delay_PluginKnowsItsSongPosition() {
    // Tempo-synced plugins work from the song position the host gives them:
    // it must be the position of the sound they are fed, not of the playhead.
    Session s;
    addClip(s, "Deep", burstSource(3.0, 8));
    addClip(s, "Plain", burstSource(3.0, 9));
    setDelay(s, s.glue.channelInserts(0), 0, kDeep);
    const auto* d = fixturePlugin(fx::kGainName);
    std::string err;
    for (int ch = 0; ch < 2; ++ch) s.glue.channelInserts(ch).load(1, d->modulePath, d->classUid, err);
    s.glue.masterInserts().load(0, d->modulePath, d->classUid, err);
    Live live(s);
    live.press(ParamId::TransportPlay);
    live.run(100);
    s.frame();
    s.glue.masterInserts().idle();
    const auto told = [](Vst3Plugin* p) {
        return p ? static_cast<std::int64_t>(std::llround(p->parameter(fx::kCtxSamplesParam) * fx::kCtxSamplesScale)) : -1;
    };
    const std::int64_t playhead = 99 * static_cast<std::int64_t>(kBlock);   // start of the last block
    const std::int64_t t1 = told(s.glue.channelInserts(0).plugin(1)), t2 = told(s.glue.channelInserts(1).plugin(1));
    const std::int64_t tm = told(s.glue.masterInserts().plugin(0));
    check(t1 == playhead && t2 == playhead - kDeep && tm == playhead - kDeep,
          "PLUGIN DELAY: every plugin is told the song position of the sound it is working on",
          "playhead " + num(static_cast<double>(playhead)) + ", track 1 told " + num(static_cast<double>(t1)) +
          ", track 2 " + num(static_cast<double>(t2)) + ", master " + num(static_cast<double>(tm)));
}

void gate_Delay_PauseAndPlayhead() {
    Session ref, s;
    for (Session* x : {&ref, &s}) {
        addClip(*x, "Banjo", burstSource(4.0, 10));
        addClip(*x, "Fiddle", burstSource(4.0, 11));
        x->bus.set(ParamId::SessionBpm, 120.0f);
        x->frame();
    }
    setDelay(s, s.glue.channelInserts(0), 0, kDeep);
    setDelay(s, s.glue.masterInserts(), 0, 777);
    Live live(s);
    hem::ui::FaceFeed face;
    live.press(ParamId::TransportPlay);
    live.run(5);
    face.update(s.glue, s.bus, hem::ui::Tab::ArrangeRiffLab, 0.016);
    const bool waits = face.state().bar == 1 && face.state().beat == 1 && face.state().tick == 0;
    live.run(55);
    // Half a second is one beat: the readout must follow the sound.
    face.update(s.glue, s.bus, hem::ui::Tab::ArrangeRiffLab, 0.016);
    const std::int64_t heard = 60 * static_cast<std::int64_t>(kBlock) - kDeep - 777;
    const double beats = static_cast<double>(heard) / 24000.0;
    const int tick = static_cast<int>((beats - std::floor(beats)) * 960.0);
    check(waits && face.state().bar == 1 && face.state().beat == static_cast<int>(beats) + 1 &&
              face.state().tick == tick,
          "PLUGIN DELAY: the bar / beat readout shows what you hear, not what the plugins are still working on",
          "shows beat " + num(face.state().beat) + " tick " + num(face.state().tick) + ", heard beat " +
          num(static_cast<int>(beats) + 1) + " tick " + num(tick));

    live.press(ParamId::TransportPause);
    live.run(40);
    const std::int64_t stopped = 60 * static_cast<std::int64_t>(kBlock) - kDeep;   // what had reached the mix
    const std::int64_t at = s.glue.transport().positionSamples();
    Sound resumed;
    const std::size_t from = live.l.size();
    live.press(ParamId::TransportPlay);
    live.run(80);
    resumed.l.assign(live.l.begin() + static_cast<std::ptrdiff_t>(from), live.l.end());
    resumed.r.assign(live.r.begin() + static_cast<std::ptrdiff_t>(from), live.r.end());

    Live plain(ref);
    ref.glue.transport().setPositionSamples(stopped);
    plain.press(ParamId::TransportPlay);
    plain.run(80);
    const double off = worstShifted(resumed, plain, static_cast<std::size_t>(kDeep) + 777);
    check(at == stopped && loudest(resumed.l, 0, resumed.l.size()) > 0.05f && off < 1.0e-6,
          "PLUGIN DELAY: PAUSE then PLAY carries on where the sound stopped and skips nothing",
          "paused at " + num(static_cast<double>(at)) + ", sound had reached " + num(static_cast<double>(stopped)) +
          ", largest difference after PLAY " + num(off));
}

void gate_Delay_ChangeAfterManyLoops() {
    // Practising over a short loop for hundreds of passes, then switching the
    // plugin to a deeper mode: no stray dips once it has settled.
    Session ref, s;
    for (Session* x : {&ref, &s}) {
        addClip(*x, "Banjo", burstSource(9.0, 14));
        addClip(*x, "Fiddle", burstSource(9.0, 15));
        x->frame();
    }
    setDelay(s, s.glue.channelInserts(0), 0, 64);
    Live a(ref), b(s);
    constexpr int kLoops = 700, kAfter = 700;   // audio blocks
    for (Live* x : {&a, &b}) {
        x->s.glue.transport().setLoopRegion(24000, 24600);
        x->s.glue.transport().setLoopEnabled(true);
        x->press(ParamId::TransportPlay);
        x->run(kLoops);
        if (x == &b) s.glue.channelInserts(0).plugin(0)->setParameter(fx::kDelayParam, static_cast<double>(kDeep) / fx::kMaxTestLatency);
        x->run(4);
        x->s.glue.transport().setLoopEnabled(false);
        x->run(kAfter);
    }
    const auto settled = static_cast<std::ptrdiff_t>((kLoops + 4 + kDeep / static_cast<int>(kBlock) + 3) * static_cast<int>(kBlock));
    const Sound late{{b.l.begin() + settled + kDeep, b.l.end()}, {b.r.begin() + settled + kDeep, b.r.end()}};
    const Sound on{{a.l.begin() + settled, a.l.end()}, {a.r.begin() + settled, a.r.end()}};
    const double off = worstShifted(late, on, 0);
    check(b.io.latencyFrames() - a.io.latencyFrames() == kDeep && loudest(on.l, 0, on.l.size()) > 0.05f && off < 1.0e-6,
          "PLUGIN DELAY: a delay change after hundreds of loop passes settles cleanly, with no dips later on",
          "largest difference " + num(off));
}

void gate_Delay_EditsWhileTheSoundCardRuns() {
    // The sound card's thread plays while the app's thread loads, removes,
    // re-tunes and bypasses delaying plugins, plays, stops and jumps.
    Session ref, s;
    for (Session* x : {&ref, &s}) {
        addClip(*x, "Banjo", burstSource(4.0, 12));
        addClip(*x, "Fiddle", burstSource(4.0, 13));
        x->frame();
    }
    hem::audio::AudioIo io(static_cast<double>(kSr), kBlock, s.glue, s.bus);
    std::atomic<bool>   quit{false};
    std::atomic<int>    blocks{0};
    std::atomic<bool>   clean{true};
    std::atomic<std::uint64_t> heapOps{0};
    std::thread card([&] {
        std::vector<float> out(kBlock * 2);
        while (!quit.load(std::memory_order_relaxed)) {
            const AllocCounts a = threadAllocCounts();
            io.processBlock(nullptr, out.data());
            const AllocCounts z = threadAllocCounts();
            heapOps.fetch_add((z.allocs - a.allocs) + (z.frees - a.frees), std::memory_order_relaxed);
            for (const float v : out)
                if (!std::isfinite(v) || std::fabs(v) > 1.0f) clean.store(false, std::memory_order_relaxed);
            blocks.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });
    const auto waitBlocks = [&](int n) {
        const int until = blocks.load(std::memory_order_relaxed) + n;
        while (blocks.load(std::memory_order_relaxed) < until) std::this_thread::yield();
    };
    s.bus.fire(ParamId::TransportPlay);
    s.frame();
    for (int i = 0; i < 48; ++i) {
        auto& chain = i % 5 == 4 ? s.glue.masterInserts() : s.glue.channelInserts(i % 3);
        switch (i % 6) {
            case 0: case 1: case 2: setDelay(s, chain, i % 4, (i * 977) % 9000); break;
            case 3: chain.remove(i % 4); break;
            case 4: chain.setBypassed(0, (i % 12) == 4); break;
            default:
                s.bus.fire(i % 12 == 5 ? ParamId::TransportStop : ParamId::TransportPlay);
                s.frame();
                if (i % 12 != 5) s.glue.transport().setPositionSamples(i * 1000);
                break;
        }
        chain.idle();
        s.frame();
        waitBlocks(3);
    }
    s.bus.fire(ParamId::TransportStop);
    s.frame();
    waitBlocks(3);
    quit.store(true, std::memory_order_relaxed);
    card.join();
    check(clean.load() && heapOps.load() == 0,
          "PLUGIN DELAY: 48 plugin and transport changes while the sound card runs, no bad sound and no audio-thread memory use",
          num(blocks.load()) + " blocks, " + num(static_cast<double>(heapOps.load())) + " heap calls");

    // After all that the song still lines up.
    Live a(ref), b(s);
    for (Live* x : {&a, &b}) {
        x->press(ParamId::TransportPlay);
        x->run(150);
    }
    const auto extra = static_cast<std::size_t>(b.io.latencyFrames() - a.io.latencyFrames());
    check(extra > 0 && worstShifted(b, a, extra) < 1.0e-6,
          "PLUGIN DELAY: after those changes the song is still on time, sample for sample",
          num(static_cast<double>(extra)) + " samples of plugin delay, largest difference " + num(worstShifted(b, a, extra)));
}

} // namespace

void runLatencyGates() {
    if (Session probe; !setDelay(probe, probe.glue.channelInserts(0), 0, 64)) {
        check(false, "PLUGIN DELAY: the delaying test plugin loads");
        return;
    }
    gate_Delay_TwoTracksLineUp();
    gate_Delay_FullSongSoundsTheSame();
    gate_Delay_MetronomeStaysOnTheBeat();
    gate_Delay_StartLocateLoop();
    gate_Delay_NoOldSoundOnMasterOrUnmute();
    gate_Delay_ChangesWhilePlaying();
    gate_Delay_RecordedTakeLandsOnTheBeat();
    gate_Delay_PluginKnowsItsSongPosition();
    gate_Delay_PauseAndPlayhead();
    gate_Delay_ChangeAfterManyLoops();
    gate_Delay_EditsWhileTheSoundCardRuns();
    std::error_code ec;
    fs::remove_all(kRoot, ec);
}

} // namespace hem::test
