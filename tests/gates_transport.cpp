// Transport gates: PLAY / STOP / PAUSE / locate drive one song position,
// and the timeline, the beat grid, the metronome and recorded takes all
// follow it to the sample.

#include "AllocProbe.hpp"
#include "TestKit.hpp"

#include "audio/AudioIo.hpp"
#include "daw/Timeline.hpp"
#include "daw/Transport.hpp"
#include "midi/PatternForge.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace hem::test {

namespace {

using hem::ui::ParamId;

constexpr int    kSr = 48000;
constexpr double kPi = 3.14159265358979323846;
constexpr std::size_t kFade = 300;   // comfortably past the 5 ms (240) ramp

std::shared_ptr<hem::SourceBuffer> source(std::int64_t frames, bool sine, float amp) {
    auto s = std::make_shared<hem::SourceBuffer>();
    s->sampleRate  = kSr;
    s->numChannels = 1;
    s->channels.assign(1, std::vector<float>(static_cast<std::size_t>(frames), amp));
    if (sine)
        for (std::int64_t i = 0; i < frames; ++i)
            s->channels[0][static_cast<std::size_t>(i)] = amp * static_cast<float>(
                std::sin(2.0 * kPi * 220.0 * static_cast<double>(i) / kSr));
    return s;
}

hem::ClipPlacement placeAt(std::int64_t start, std::int64_t length) {
    hem::ClipPlacement pl;
    pl.timelineStartSamples = start;
    pl.lengthSamples        = length;
    return pl;
}

void clearPattern(hem::ui::EngineGlue& glue) {
    auto edit = glue.editBeatPattern();
    for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
        for (auto& st : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps)
            st.on = false;
}

void onlyStep(hem::ui::EngineGlue& glue, int step) {
    clearPattern(glue);
    glue.editBeatPattern()
        ->row(hem::midi::DrumLane::Deep808Sub)
        .steps[static_cast<std::size_t>(step)].on = true;
}

// One engine + device, driven the way the app drives it: buttons go on
// the ParamBus, sync() runs on the "UI" side, render() is the callback.
struct Rig {
    hem::ui::ParamBus    bus;
    hem::ui::EngineGlue  glue{kSr};
    hem::audio::AudioIo  io{kSr, 512, glue, bus};
    AllocCounts          heap{};

    void press(ParamId button) { bus.fire(button); glue.sync(bus); }

    std::vector<float> render(std::size_t frames, const float* in = nullptr) {
        std::vector<float> out(frames * 2, 123.0f);
        const auto before = threadAllocCounts();
        io.process(in, out.data(), frames);
        const auto after = threadAllocCounts();
        heap.allocs += after.allocs - before.allocs;
        heap.frees  += after.frees  - before.frees;
        return out;
    }
    std::int64_t pos() const { return glue.transport().positionSamples(); }
    // Output delay of the master limiter's look-ahead: song sample p
    // leaves the device at frame p + lat() (from a start at the top).
    std::size_t lat() const { return static_cast<std::size_t>(io.latencyFrames()); }
};

float peak(const std::vector<float>& v, std::size_t fromFrame, std::size_t toFrame) {
    float p = 0.0f;
    for (std::size_t i = 2 * fromFrame; i < 2 * toFrame && i < v.size(); ++i)
        p = std::max(p, std::fabs(v[i]));
    return p;
}

// Index of the first frame with any non-zero sample, or -1.
std::int64_t firstSound(const std::vector<float>& v) {
    for (std::size_t i = 0; i < v.size(); ++i)
        if (v[i] != 0.0f) return static_cast<std::int64_t>(i / 2);
    return -1;
}

// Largest jump between consecutive left samples, starting from `prev`.
float maxStep(const std::vector<float>& v, float prev) {
    float m = 0.0f;
    for (std::size_t i = 0; i < v.size(); i += 2) {
        m = std::max(m, std::fabs(v[i] - prev));
        prev = v[i];
    }
    return m;
}

bool sameFrom(const std::vector<float>& got, std::size_t gotFrame,
              const std::vector<float>& ref, std::size_t refFrame, std::size_t frames) {
    if (2 * (gotFrame + frames) > got.size() || 2 * (refFrame + frames) > ref.size())
        return false;
    return std::equal(got.begin() + static_cast<std::ptrdiff_t>(2 * gotFrame),
                      got.begin() + static_cast<std::ptrdiff_t>(2 * (gotFrame + frames)),
                      ref.begin() + static_cast<std::ptrdiff_t>(2 * refFrame));
}

// ---------------------------------------------------------------------------

void gate_Transport_Locate() {
    hem::Transport t;
    bool located = true;
    check(t.beginBlock(located) == 0 && !located,
          "Transport: a block with no locate reports none");
    t.setPositionSamples(4321);
    const bool visible = (t.positionSamples() == 4321);
    const std::int64_t at = t.beginBlock(located);
    check(visible && at == 4321 && located,
          "Transport: locate is visible at once and applied at the next block");
    t.advancePlayhead(512);
    check(t.beginBlock(located) == 4833 && !located && t.positionSamples() == 4833,
          "Transport: playhead advances from the located position");
    t.setPositionSamples(-50);
    check(t.positionSamples() == 0, "Transport: locate before the start clamps to 0");
}

void gate_Transport_PlayAfterIdle() {
    // Reference: PLAY pressed the instant the device opens.
    Rig ref;
    auto& rtl = ref.glue.timeline();
    rtl.addClipToTrack(rtl.addTrack("A"), source(2 * kSr, true, 0.4f), placeAt(0, 2 * kSr));
    ref.press(ParamId::TransportPlay);
    const auto want = ref.render(40000);

    // Same project, but the device has been running for ~10 s first.
    Rig rig;
    auto& tl = rig.glue.timeline();
    tl.addClipToTrack(tl.addTrack("A"), source(2 * kSr, true, 0.4f), placeAt(0, 2 * kSr));
    rig.glue.sync(rig.bus);
    const auto idle = rig.render(480000);
    check(peak(idle, 0, 480000) == 0.0f && rig.pos() == 0,
          "Idle device: pure silence and the song position stays at 0");
    rig.press(ParamId::TransportPlay);
    const auto got = rig.render(40000);
    check(got == want && peak(got, 0, 40000) > 0.1f,
          "PLAY after 10 s idle: song starts from bar 1, bit-identical to an immediate PLAY",
          "peak=" + std::to_string(peak(got, 0, 40000)));
    check(rig.pos() == 40000, "PLAY: song position advanced by the frames rendered",
          "pos=" + std::to_string(rig.pos()));

    // STOP rewinds; the next PLAY is the same performance again: voices
    // and beat clock restart instead of carrying on from where they froze.
    rig.press(ParamId::TransportStop);
    const bool rewound = (rig.pos() == 0);
    const auto tail = rig.render(2048);
    rig.press(ParamId::TransportPlay);
    const auto again = rig.render(40000);
    check(rewound && peak(tail, kFade + rig.lat(), 2048) == 0.0f && again == want,
          "STOP rewinds to the top; PLAY again is bit-identical to the first pass");
    check(rig.heap.allocs == 0 && rig.heap.frees == 0,
          "Play / stop / play: no heap activity inside the audio callback",
          "allocs=" + std::to_string(rig.heap.allocs) +
          " frees=" + std::to_string(rig.heap.frees));
}

void gate_Transport_PauseAndStopAreClickFree() {
    Rig rig;
    clearPattern(rig.glue);
    auto& tl = rig.glue.timeline();
    tl.addClipToTrack(tl.addTrack("DC"), source(20 * kSr, false, 0.5f), placeAt(0, 20 * kSr));
    rig.press(ParamId::TransportPlay);
    const auto a = rig.render(4800);
    const float level = a[a.size() - 2];
    const float ramp  = level / 200.0f;   // one 5 ms fade step, with margin

    rig.press(ParamId::TransportPause);
    const auto paused = rig.render(4800);
    const std::size_t L = rig.lat();
    check(level > 0.1f && maxStep(paused, level) <= ramp &&
          peak(paused, kFade + L, 4800) == 0.0f,
          "PAUSE: output ramps to silence with no step (was a hard cut)",
          "level=" + std::to_string(level) +
          " maxStep=" + std::to_string(maxStep(paused, level)));
    check(rig.pos() == 4800, "PAUSE: song position holds",
          "pos=" + std::to_string(rig.pos()));

    rig.press(ParamId::TransportPlay);
    const auto resumed = rig.render(4800);
    check(std::fabs(resumed[0]) <= ramp && maxStep(resumed, 0.0f) <= ramp &&
          resumed[2 * (kFade + L)] == level && resumed[resumed.size() - 2] == level,
          "Resume from PAUSE: ramps back in to the exact level",
          "first=" + std::to_string(resumed[0]) +
          " maxStep=" + std::to_string(maxStep(resumed, 0.0f)));
    check(rig.pos() == 9600, "Resume: continues from the paused position",
          "pos=" + std::to_string(rig.pos()));

    rig.press(ParamId::TransportStop);
    const auto stopped = rig.render(4800);
    check(maxStep(stopped, level) <= ramp && peak(stopped, kFade + L, 4800) == 0.0f &&
          rig.pos() == 0,
          "STOP: ramps to silence with no step, position back to 0",
          "maxStep=" + std::to_string(maxStep(stopped, level)));
    check(rig.heap.allocs == 0 && rig.heap.frees == 0,
          "Pause / resume / stop: no heap activity inside the audio callback");
}

void gate_Transport_LocatePlaysTheRightAudio() {
    Rig ref;
    clearPattern(ref.glue);
    auto& rtl = ref.glue.timeline();
    rtl.addClipToTrack(rtl.addTrack("A"), source(2 * kSr, true, 0.4f), placeAt(0, 2 * kSr));
    ref.press(ParamId::TransportPlay);
    const auto want = ref.render(60000);

    Rig rig;
    clearPattern(rig.glue);
    auto& tl = rig.glue.timeline();
    tl.addClipToTrack(tl.addTrack("A"), source(2 * kSr, true, 0.4f), placeAt(0, 2 * kSr));
    rig.glue.transport().setPositionSamples(30000);
    rig.press(ParamId::TransportPlay);
    const auto got = rig.render(10000);
    const std::size_t L = rig.lat();
    check(sameFrom(got, kFade + L, want, 30000 + kFade + L, 10000 - kFade - L) &&
          maxStep(got, 0.0f) < 0.02f,
          "Locate then PLAY: plays the audio at that position, ramped in",
          "maxStep=" + std::to_string(maxStep(got, 0.0f)));

    // Locate while rolling.
    rig.glue.transport().setPositionSamples(5000);
    const auto jumped = rig.render(10000);
    check(sameFrom(jumped, kFade + L, want, 5000 + kFade + L, 10000 - kFade - L) &&
          rig.pos() == 15000,
          "Locate while playing: playback continues from the new position",
          "pos=" + std::to_string(rig.pos()));
}

void gate_BeatClock_LockedToSongPosition() {
    // 120 BPM at 48 kHz: one 1/16 step is exactly 6000 samples.
    {
        Rig rig;
        onlyStep(rig.glue, 0);
        rig.press(ParamId::TransportPlay);
        const auto out = rig.render(6000);
        check(firstSound(out) == static_cast<std::int64_t>(rig.lat()),
              "Beat grid: step 1 sounds on the first sample of bar 1 (was skipped until the loop came round)",
              "first sounding frame=" + std::to_string(firstSound(out)));
    }
    {
        Rig rig;
        onlyStep(rig.glue, 4);
        rig.press(ParamId::TransportPlay);
        const auto out = rig.render(30000);
        check(firstSound(out) == 24000 + static_cast<std::int64_t>(rig.lat()),
              "Beat grid @120 BPM: step 5 sounds at sample 24000 exactly",
              "first sounding frame=" + std::to_string(firstSound(out)));
    }
    {
        Rig rig;
        onlyStep(rig.glue, 31);
        rig.press(ParamId::TransportPlay);
        const auto out = rig.render(190000);
        check(firstSound(out) == 186000 + static_cast<std::int64_t>(rig.lat()),
              "Beat grid @120 BPM: step 32 sounds at sample 186000 exactly (no drift)",
              "first sounding frame=" + std::to_string(firstSound(out)));
    }
    {
        // 140 BPM: a step is 5142.857 samples; step 5 lands on ceil(20571.43).
        Rig rig;
        onlyStep(rig.glue, 4);
        rig.bus.set(ParamId::SessionBpm, 140.0f);
        rig.press(ParamId::TransportPlay);
        const auto out = rig.render(30000);
        check(firstSound(out) == 20572 + static_cast<std::int64_t>(rig.lat()),
              "Beat grid @140 BPM: step 5 sounds at sample 20572 exactly",
              "first sounding frame=" + std::to_string(firstSound(out)));
    }
    {
        // Start mid-song at sample 100000: the next step is #17 at 102000.
        Rig rig;
        onlyStep(rig.glue, 17);
        rig.glue.transport().setPositionSamples(100000);
        rig.press(ParamId::TransportPlay);
        const auto out = rig.render(6000);
        check(firstSound(out) == 2000 + static_cast<std::int64_t>(rig.lat()),
              "Beat grid after a locate: the next step lands on the song's grid, not the device's",
              "first sounding frame=" + std::to_string(firstSound(out)));
    }
    {
        // Starting exactly on a step plays that step.
        Rig rig;
        onlyStep(rig.glue, 4);
        rig.glue.transport().setPositionSamples(24000);
        rig.press(ParamId::TransportPlay);
        const auto out = rig.render(600);
        const auto L = static_cast<std::int64_t>(rig.lat());
        check(firstSound(out) >= L && firstSound(out) <= L + 1,
              "Beat grid: starting exactly on a step plays it",
              "first sounding frame=" + std::to_string(firstSound(out)));
    }
}

void gate_Metronome_OnTheBeat() {
    Rig rig;
    clearPattern(rig.glue);
    rig.bus.set(ParamId::TransportMetronome, 1.0f);
    rig.press(ParamId::TransportPlay);
    const auto out = rig.render(100000);

    // Frames are counted in song time: the output trails it by lat().
    const auto L = [&](std::size_t frame) { return out[2 * (frame + rig.lat())]; };
    const auto quiet = [&](std::size_t from, std::size_t to) {
        return peak(out, from + rig.lat(), to + rig.lat()) == 0.0f;
    };
    // 25 ms click = 1200 samples; quarter note = 24000 samples.
    const bool onBeat =
        L(1) != 0.0f && quiet(1200, 24000) && L(24000) == 0.0f &&
        L(24001) != 0.0f && quiet(25200, 48000) && L(48001) != 0.0f &&
        L(72001) != 0.0f && L(96001) != 0.0f;
    check(onBeat, "Metronome: a click on every quarter note, starting at sample 0, silence between",
          "L1=" + std::to_string(L(1)) + " L24001=" + std::to_string(L(24001)));

    // Bar accent is 2 kHz, the other beats 1 kHz: the first click sample
    // is sin(2*pi*f/sr), so the accent is 1.983x larger.
    const float ratio = L(24001) != 0.0f ? L(1) / L(24001) : 0.0f;
    check(std::fabs(ratio - 1.983f) < 0.01f && L(96001) == L(1) && L(48001) == L(24001),
          "Metronome: accent on the first beat of each bar only",
          "accent/normal=" + std::to_string(ratio));
}

void gate_Record_TakeLandsWhereRecordingStarted() {
    Rig rig;
    clearPattern(rig.glue);
    rig.io.setInputChannels(2);
    rig.glue.timeline().addTrack("REC");
    rig.bus.set(hem::ui::ParamId::Track_RecordArm, 1.0f);
    rig.glue.sync(rig.bus);

    std::vector<float> in(512 * 2);
    float v = 0.0f;
    const auto feed = [&](int blocks) {
        for (int b = 0; b < blocks; ++b) {
            for (std::size_t f = 0; f < 512; ++f) {
                v += 1.0f;
                in[2 * f]     =  v;
                in[2 * f + 1] = -v;
            }
            rig.render(512, in.data());
            rig.io.capture().onTransportEdge(rig.glue.transport().state(),
                                             rig.glue.timeline(), 0);
        }
    };

    feed(100);                                      // device idle, input present
    rig.glue.transport().setPositionSamples(48000); // bar 1 + 1 s
    rig.press(ParamId::TransportRecord);
    const float firstRecorded = v + 1.0f;
    feed(10);
    rig.press(ParamId::TransportStop);
    for (std::size_t f = 0; f < 512; ++f) { v += 1.0f; in[2 * f] = v; in[2 * f + 1] = -v; }
    rig.render(512, in.data());
    const auto n = rig.io.capture().onTransportEdge(rig.glue.transport().state(),
                                                    rig.glue.timeline(), 0);

    const auto& clips = rig.glue.timeline().track(0).clips();
    const bool one = (clips.size() == 1);
    const std::int64_t start = one ? clips[0].clip.placement().timelineStartSamples : -1;
    // The take is moved earlier by the record round-trip latency (here the
    // master limiter's output delay, as there is no device) so it lines up
    // with what the performer heard.
    const std::int64_t comp = static_cast<std::int64_t>(rig.lat());
    check(n == 5120 && one && start == 48000 - comp,
          "Record: the take is placed where recording began, less the round-trip latency",
          "frames=" + std::to_string(n) + " start=" + std::to_string(start) +
          " comp=" + std::to_string(comp));

    // Play it back from the top: silence until 48000, then the take.
    rig.bus.set(hem::ui::ParamId::Track_RecordArm, 0.0f);
    rig.press(ParamId::TransportPlay);
    // On playback the limiter delays by the same latency, so the recorded
    // sound comes back out at exactly 48000 -- where the performer put it.
    const auto out = rig.render(48010 + rig.lat());
    check(firstSound(out) == 48000 && firstRecorded > 1.0f,
          "Record: round-trip -- the take plays back on the exact sample it was cut at",
          "first sounding frame=" + std::to_string(firstSound(out)));
    check(rig.heap.allocs == 0 && rig.heap.frees == 0,
          "Record / stop / play: no heap activity inside the audio callback",
          "allocs=" + std::to_string(rig.heap.allocs) +
          " frees=" + std::to_string(rig.heap.frees));
}

// Tap tempo: the BPM is the average of the inter-tap intervals, and a long
// gap starts a fresh series.
void gate_Transport_TapTempo() {
    {   // A slow picture gets to both taps late and almost together: the
        // tempo still comes from when the mouse went down.
        hem::ui::EngineGlue late(static_cast<double>(kSr));
        hem::ui::ParamBus   bus;
        late.sync(bus);
        for (const double at : {10.0, 10.5}) {
            late.pressedAt(at);
            bus.fire(hem::ui::ParamId::TransportTapTempo);
            late.sync(bus);
        }
        const double bpm = static_cast<double>(bus.get(hem::ui::ParamId::SessionBpm));
        check(std::fabs(bpm - 120.0) < 0.01, "Tap tempo: counts from the clicks, not from the picture", std::to_string(bpm));
    }
    hem::ui::EngineGlue glue(static_cast<double>(kSr));
    // Four taps 0.5 s apart -> 120 BPM.
    glue.tapTempo(0.0);
    glue.tapTempo(0.5);
    glue.tapTempo(1.0);
    const double bpm120 = glue.tapTempo(1.5);
    check(std::fabs(bpm120 - 120.0) < 1.0,
          "Tap tempo: taps 0.5 s apart set 120 BPM",
          "bpm=" + std::to_string(bpm120));

    // A long gap resets the series: the next pair sets a new tempo.
    glue.tapTempo(30.0);                 // gap > 2 s -> series reset, no BPM yet
    glue.tapTempo(30.3);                 // first interval of the new series
    const double bpm200 = glue.tapTempo(30.6);  // 0.3 s -> 200 BPM
    check(std::fabs(bpm200 - 200.0) < 2.0,
          "Tap tempo: after a long gap a fresh 0.3 s series sets 200 BPM",
          "bpm=" + std::to_string(bpm200));
}

// Loop: with the loop toggle on, the playhead wraps back inside the region
// instead of running past its end.
void gate_Transport_Loop() {
    auto makeGlue = []() {
        auto g = std::make_unique<hem::ui::EngineGlue>(static_cast<double>(kSr));
        // One 1-second clip on track 0 defines the song length (loop end).
        hem::ClipPlacement pl; pl.lengthSamples = kSr;
        g->timeline().addClipToTrack(g->timeline().addTrack("S"),
                                     source(kSr, true, 0.2f), pl);
        return g;
    };
    const int frames = kSr + kSr / 2;   // 1.5 s of playback

    auto looped = makeGlue();
    {
        hem::ui::ParamBus bus;
        hem::audio::AudioIo io(kSr, 512, *looped, bus);
        looped->transport().setState(hem::Transport::State::Stopped);
        looped->transport().setPositionSamples(0);
        bus.set(ParamId::TransportLoop, 1.0f);
        bus.fire(ParamId::TransportPlay);
        looped->sync(bus);
        std::vector<float> out(static_cast<std::size_t>(frames) * 2);
        io.process(nullptr, out.data(), frames);
    }
    const std::int64_t loopedPos = looped->transport().positionSamples();

    auto straight = makeGlue();
    {
        hem::ui::ParamBus bus;
        hem::audio::AudioIo io(kSr, 512, *straight, bus);
        straight->transport().setState(hem::Transport::State::Stopped);
        straight->transport().setPositionSamples(0);
        bus.set(ParamId::TransportLoop, 0.0f);
        bus.fire(ParamId::TransportPlay);
        straight->sync(bus);
        std::vector<float> out(static_cast<std::size_t>(frames) * 2);
        io.process(nullptr, out.data(), frames);
    }
    const std::int64_t straightPos = straight->transport().positionSamples();

    check(loopedPos > 0 && loopedPos < kSr,
          "Loop: the playhead wraps back inside the 1 s loop region",
          "loopedPos=" + std::to_string(loopedPos));
    check(straightPos > kSr,
          "Loop off: the playhead runs straight past the song end",
          "straightPos=" + std::to_string(straightPos));
}

} // namespace

void runTransportGates() {
    gate_Transport_Locate();
    gate_Transport_PlayAfterIdle();
    gate_Transport_PauseAndStopAreClickFree();
    gate_Transport_LocatePlaysTheRightAudio();
    gate_BeatClock_LockedToSongPosition();
    gate_Metronome_OnTheBeat();
    gate_Record_TakeLandsWhereRecordingStarted();
    gate_Transport_TapTempo();
    gate_Transport_Loop();
}

} // namespace hem::test
