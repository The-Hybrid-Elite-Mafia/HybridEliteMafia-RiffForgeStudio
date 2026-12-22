#include "audio/AudioIo.hpp"
#include "core/DbHelpers.hpp"
#include "daw/Timeline.hpp"
#include "midi/PatternForge.hpp"
#include "ui/ControlManifest.hpp"

#include <algorithm>
#include <cmath>

namespace hem::audio {

AudioIo::AudioIo(double sampleRate, std::size_t blockSize,
                 hem::ui::EngineGlue& glue, const hem::ui::ParamBus& bus,
                 Mode mode)
    : monoRing_(kDelayRing, 0.0f), clickRing_(kDelayRing, 0.0f),
      sr_(sampleRate), block_(std::max<std::size_t>(blockSize, 1)),
      glue_(glue), bus_(bus), mode_(mode),
      tlScratch_(block_ * 2, 0.0f),
      chL_(block_, 0.0f), chR_(block_, 0.0f),
      clickScratch_(block_, 0.0f), monScratch_(block_, 1.0f),
      trkL_(block_, 0.0f), trkR_(block_, 0.0f),
      oldL_(block_, 0.0f), oldR_(block_, 0.0f),
      revSendL_(block_, 0.0f), revSendR_(block_, 0.0f),
      dlySendL_(block_, 0.0f), dlySendR_(block_, 0.0f),
      capture_(static_cast<int>(sampleRate)) {
    // 10 ms, easing in and out: no corner that could be heard as a tick.
    swapCurve_.resize(static_cast<std::size_t>(std::max(1.0, sr_ * 0.010)));
    for (std::size_t i = 0; i < swapCurve_.size(); ++i) {
        const double x = std::sin(1.5707963267949 * (static_cast<double>(i) + 1.0) /
                                  static_cast<double>(swapCurve_.size()));
        swapCurve_[i] = static_cast<float>(x * x);
    }
    limiter_.prepare(sr_);
    for (auto& eq : chanEq_) eq.setSampleRate(sr_);
    reverb_.prepare(sr_);
    delay_.prepare(sr_);
    capture_.setEngineLatency(latencyFrames());
}

void AudioIo::setDeviceLatency(int inputFrames, int outputFrames) noexcept {
    capture_.setDeviceLatency(static_cast<std::int64_t>(std::max(inputFrames, 0)) +
                              std::max(outputFrames, 0));
}

// =============================================================================
// Plugin delay compensation
// =============================================================================

AudioIo::PluginDelays AudioIo::readPluginDelays() const noexcept {
    PluginDelays d;
    for (int ch = 0; ch < hem::ui::kMixerChannels; ++ch) {
        const int own = std::min(glue_.channelInserts(ch).latencySamples(), kMaxPluginDelay);
        d.track[static_cast<std::size_t>(ch)] = own;
        d.longest = std::max(d.longest, own);
    }
    d.master = std::min(glue_.masterInserts().latencySamples(), kMaxPluginDelay);
    return d;
}

int AudioIo::latencyFrames() const noexcept {
    const PluginDelays d = readPluginDelays();
    return d.longest + d.master + limiter_.latency();
}

// Pick up the plugins' delays for this chunk. When one changes while the song
// plays, sound that is already inside the plugins no longer lines up: keep
// quiet until it has passed, then ramp back in.
void AudioIo::updatePluginDelays() noexcept {
    const PluginDelays now  = readPluginDelays();
    const auto         here = static_cast<std::int64_t>(written_);
    if (runStart_ != kNoRun) {
        if (now.longest != delays_.longest || now.master != delays_.master) {
            mixFrom_  = here + now.longest;
            fadeGain_ = 0.0f;
            segMixed_ = oldestSegment();
            while (segMixed_ < segCount_ && segment(segMixed_).at + now.longest <= here) ++segMixed_;
        } else {
            for (std::size_t k = 0; k < now.track.size(); ++k)
                if (now.track[k] != delays_.track[k]) trackFrom_[k] = here + now.track[k];
        }
    }
    delays_ = now;
    capture_.setEngineLatency(now.longest + now.master + limiter_.latency());
}

// The song runs on from `songPos`, starting with this chunk. From the very
// top it comes in at full level (sample-exact); anywhere else it ramps in.
void AudioIo::beginSegment(std::int64_t songPos) noexcept {
    const auto here = static_cast<std::int64_t>(written_);
    if (!wasRolling_) {
        // Start from stop: whatever the plugins still hold is old sound. It
        // has all come out by the time the song reaches the mix.
        segCount_ = 0;
        segMixed_ = 0;
        runStart_ = here;
        runPos_   = songPos;
        mixFrom_  = here + delays_.longest;
        fadeGain_ = 0.0f;
        trackFrom_.fill(kLongAgo);
    }
    segs_[segCount_++ % kMaxSegments] = {here, songPos, songPos == 0 ? 1.0f : 0.0f};
}

void AudioIo::endRun() noexcept {
    stopVoices();
    runStart_ = kNoRun;
    glue_.transport().clearHeardSamples();
}

// What the song was doing at device frame `frame`: at most `maxFrames` of it,
// cut where a start, locate or loop wrap broke it.
AudioIo::Piece AudioIo::pieceAt(std::int64_t frame, std::size_t maxFrames) const noexcept {
    const auto upTo = [&](std::int64_t end) {
        return static_cast<std::size_t>(std::min(static_cast<std::int64_t>(maxFrames), end - frame));
    };
    if (frame < runStart_) return {upTo(runStart_), runPos_, false};
    std::int64_t      end    = kNoRun;
    for (std::size_t i = segCount_; i-- > oldestSegment();) {
        const Segment& s = segment(i);
        if (s.at <= frame) return {upTo(end), s.songPos + (frame - s.at), true};
        end = s.at;
    }
    return {upTo(end), runPos_, false};   // longer ago than remembered
}

void AudioIo::processBlock(const float* inInterleaved, float* outInterleaved) noexcept {
    process(inInterleaved, outInterleaved, block_);
}

void AudioIo::process(const float* inInterleaved, float* outInterleaved,
                      std::size_t numFrames) noexcept {
    if (!outInterleaved) return;
    const auto inStride = static_cast<std::size_t>(std::max(inputChannels_, 0));
    std::size_t done = 0;
    while (done < numFrames) {
        const std::size_t n = std::min(block_, numFrames - done);
        const float* in = (inInterleaved && inStride > 0)
                        ? inInterleaved + done * inStride
                        : nullptr;
        renderChunk(in, outInterleaved + 2 * done, n);
        glue_.noteFramesRendered(n);
        done += n;
    }
}

namespace {

constexpr double kFadeSeconds  = 0.005;   // click-free start/stop ramp
constexpr double kClickSeconds = 0.025;

std::int64_t stepSampleAt(std::int64_t step, double stepSamples) noexcept {
    return static_cast<std::int64_t>(std::ceil(static_cast<double>(step) * stepSamples));
}

// Deterministic 0..1 hash of a step index and a salt. Pure -- the same
// step always grooves the same way, so a bounce reproduces the live feel
// bit for bit. No state, no heap: safe on the audio thread.
float stepHash(std::int64_t step, std::uint64_t salt) noexcept {
    std::uint64_t x = static_cast<std::uint64_t>(step) * 0x9E3779B97F4A7C15ULL + salt * 0xD1B54A32D192ED03ULL;
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27; x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return static_cast<float>((x >> 40) & 0xFFFFFF) / 16777216.0f;   // 24-bit mantissa, [0,1)
}

// The groove the beat controls apply to one step: whether it fires, its
// velocity, and how far (never earlier) its hit slips from the grid.
struct StepGroove {
    bool         play;
    float        velocity;
    std::int64_t offsetSamples;
};

StepGroove grooveFor(std::int64_t step, double stepSamples,
                     float swing, float accent, float humanize, float probability) noexcept {
    StepGroove g{true, 0.5f, 0};
    // Probability: at 1.0 every step plays; lower rolls the dice per step.
    if (probability < 0.999f)
        g.play = stepHash(step, 1) < probability;
    // Velocity: accent the quarter-note downbeats, humanize the rest a little.
    float vel = 0.5f;
    if ((step % 4) == 0) vel += accent * 0.45f;
    if (humanize > 0.0f)  vel += (stepHash(step, 2) - 0.5f) * humanize * 0.3f;
    g.velocity = std::clamp(vel, 0.05f, 1.0f);
    // Swing: delay the odd 1/16s; 0.5 = straight, 0.75 = hard swing.
    const float swingFrac = std::clamp((swing - 0.5f) / 0.25f, 0.0f, 1.0f);
    double off = 0.0;
    if ((step % 2) == 1) off += static_cast<double>(swingFrac) * stepSamples * 0.5;
    // Humanize: push the hit a touch late (never early -> the clock stays
    // monotonic), up to ~6% of a step.
    if (humanize > 0.0f)
        off += static_cast<double>(stepHash(step, 3)) * static_cast<double>(humanize) * 0.06 * stepSamples;
    g.offsetSamples = static_cast<std::int64_t>(off);
    return g;
}

} // namespace

namespace { const hem::TrackSnap kNoTrack{}; }

const hem::TrackSnap& AudioIo::trackOn(const hem::TimelineSnapshot& s, std::size_t k) noexcept {
    return k < s.tracks.size() ? s.tracks[k] : kNoTrack;
}

void AudioIo::takeSong(bool rolling) noexcept {
    if (was_.get() != nullptr) {
        if (swapPos_ < swapCurve_.size()) return;
        was_ = {};
    }
    auto latest = glue_.timeline().acquireSnapshot();
    if (latest.get() == song_.get()) return;
    if (rolling && song_.get() != nullptr) {
        was_     = std::move(song_);
        swapPos_ = 0;
    }
    song_ = std::move(latest);
}

int AudioIo::buildTrackMix(const hem::TimelineSnapshot& snap) noexcept {
    // A track deleted a moment ago still fades out on its channel.
    const std::size_t channels = std::max(snap.tracks.size(), was_.get() ? was_->tracks.size() : 0);
    const int n = std::min(static_cast<int>(channels), kMixTracks);

    // A strip solo, or a track's own solo, silences everything else that
    // is not soloed: other tracks and the beat bus.
    bool anySolo = snap.anySolo ||
                   glue_.strip(hem::ui::kMixerStripBeatBus).solo;
    for (int i = 0; i < n && i < hem::ui::kMixerChannels && !anySolo; ++i)
        anySolo = glue_.strip(i).solo;
    anySolo_ = anySolo;
    const bool oldPan = glue_.oldPanLaw();

    for (int i = 0; i < n; ++i) {
        const auto& now = trackOn(snap, static_cast<std::size_t>(i));
        const auto& tr  = (!now.used && was_.get()) ? trackOn(*was_, static_cast<std::size_t>(i)) : now;
        const hem::ui::EngineGlue::StripParams st =
            (i < hem::ui::kMixerChannels) ? glue_.strip(i)
                                          : hem::ui::EngineGlue::StripParams{};
        const bool soloed = tr.solo || st.solo;
        const bool silent = tr.mute || st.mute || (anySolo && !soloed);
        const float g = silent ? 0.0f : tr.gain * st.gain * (st.phase ? -1.0f : 1.0f);
        float l = 0.0f, r = 0.0f;
        const float pan = std::clamp(tr.pan + st.pan, -1.0f, 1.0f);
        if (oldPan) hem::panGains(pan, g, l, r);
        else        hem::trackPanGains(pan, g, l, r);

        const auto k = static_cast<std::size_t>(i);
        hem::TrackMix& m = trackMix_[k];
        m.l0 = havePrev_[k] ? prevL_[k] : l;
        m.r0 = havePrev_[k] ? prevR_[k] : r;
        m.l1 = l;
        m.r1 = r;
        prevL_[k] = l;
        prevR_[k] = r;

        // Post-fader sends: a muted / soloed-out track feeds nothing.
        const float sa = silent ? 0.0f : st.auxA;
        const float sb = silent ? 0.0f : st.auxB;
        prevAuxA_[k] = havePrev_[k] ? auxA_[k] : sa;
        prevAuxB_[k] = havePrev_[k] ? auxB_[k] : sb;
        auxA_[k] = sa;
        auxB_[k] = sb;
        havePrev_[k] = true;
    }
    return n;
}

namespace {
// Linear ramp value at frame i of n, from a to b.
inline float rampAt(float a, float b, float invN, float fi) noexcept {
    return (a == b) ? b : a + (b - a) * invN * fi;
}
} // namespace

void AudioIo::renderTracks(const hem::TimelineSnapshot& snap, int mixed,
                           std::size_t n, const hem::vst::TransportInfo& tinfo) noexcept {
    float* const tlBuf = tlScratch_.data();
    std::fill(tlBuf, tlBuf + 2 * n, 0.0f);
    std::fill(revSendL_.begin(), revSendL_.begin() + n, 0.0f);
    std::fill(revSendR_.begin(), revSendR_.begin() + n, 0.0f);
    std::fill(dlySendL_.begin(), dlySendL_.begin() + n, 0.0f);
    std::fill(dlySendR_.begin(), dlySendR_.begin() + n, 0.0f);

    const float invN = 1.0f / static_cast<float>(n);
    bool anyRevSend = false, anyDlySend = false;

    // The first `quiet` frames come before the song reaches the mix.
    const auto here  = static_cast<std::int64_t>(written_);
    const auto quiet = static_cast<std::size_t>(
        std::clamp<std::int64_t>(mixFrom_ - here, 0, static_cast<std::int64_t>(n)));

    for (int i = 0; i < mixed; ++i) {
        const auto k = static_cast<std::size_t>(i);
        const hem::TrackSnap& track = trackOn(snap, k);
        const bool blending = was_.get() != nullptr && swapPos_ < swapCurve_.size() &&
                              trackOn(*was_, k).clipsId != track.clipsId;
        const hem::TrackMix& m = trackMix_[k];
        const float sa0 = prevAuxA_[k], sa1 = auxA_[k];
        const float sb0 = prevAuxB_[k], sb1 = auxB_[k];
        const bool gainZero = (m.l0 == 0.0f && m.r0 == 0.0f &&
                               m.l1 == 0.0f && m.r1 == 0.0f);
        const bool sendZero = (sa0 == 0.0f && sa1 == 0.0f &&
                               sb0 == 0.0f && sb1 == 0.0f);
        if (gainZero && sendZero) continue;

        const bool channel = i < hem::ui::kMixerChannels;
        const int  ownDelay = channel ? delays_.track[k] : 0;
        if (channel) {
            const auto st = glue_.strip(i);
            chanEq_[k].set(st.eqHf, st.eqHmf, st.eqLmf, st.eqLf);
        }
        const std::int64_t from = here - (delays_.longest - ownDelay);
        for (std::size_t at = 0; at < n;) {
            const Piece p = pieceAt(from + static_cast<std::int64_t>(at), n - at);
            float* const pL = trkL_.data() + at;
            float* const pR = trkR_.data() + at;
            // 1. Dry clips of this track (clip gain only) into planar scratch.
            if (p.playing) {
                hem::Timeline::renderTrackPlanar(track, p.songPos,
                                                 static_cast<int>(p.frames), pL, pR);
                if (blending) {
                    hem::Timeline::renderTrackPlanar(trackOn(*was_, k), p.songPos, static_cast<int>(p.frames),
                                                     oldL_.data() + at, oldR_.data() + at);
                    for (std::size_t s = 0; s < p.frames; ++s) {
                        const std::size_t f = swapPos_ + at + s;
                        if (f >= swapCurve_.size()) break;
                        const float g = swapCurve_[f];
                        pL[s] = oldL_[at + s] + (pL[s] - oldL_[at + s]) * g;
                        pR[s] = oldR_[at + s] + (pR[s] - oldR_[at + s]) * g;
                    }
                }
            } else {
                std::fill(pL, pL + p.frames, 0.0f);
                std::fill(pR, pR + p.frames, 0.0f);
            }
            // 2. 4-band EQ and 3. per-channel VST3 inserts (channels only).
            if (channel) {
                auto& eq = chanEq_[k];
                if (eq.active())
                    for (std::size_t s = 0; s < p.frames; ++s)
                        eq.processStereo(pL[s], pR[s]);
                hem::vst::TransportInfo ti = tinfo;
                ti.samplePosition = p.songPos;
                ti.playing        = tinfo.playing && p.playing;
                glue_.channelInserts(i).process(pL, pR, static_cast<int>(p.frames), ti);
            }
            at += p.frames;
        }
        // Old sound still inside the plugins never reaches the mix or a send.
        std::fill(trkL_.begin(), trkL_.begin() + static_cast<std::ptrdiff_t>(quiet), 0.0f);
        std::fill(trkR_.begin(), trkR_.begin() + static_cast<std::ptrdiff_t>(quiet), 0.0f);
        if (channel) {
            if (ownDelay > 0 && trackFed_[k] != here && here != runStart_)
                trackFrom_[k] = here + ownDelay;   // un-muted while playing
            trackFed_[k] = here + static_cast<std::int64_t>(n);
            const std::int64_t opens = trackFrom_[k] - here;   // may lie in the past
            if (static_cast<double>(opens) + 1.0 / static_cast<double>(fadeStep_) > 0.0)
                for (std::size_t s = 0; s < n; ++s) {
                    const auto  open = static_cast<std::int64_t>(s) - opens;
                    const float g = open < 0 ? 0.0f
                                             : std::min(1.0f, static_cast<float>(open + 1) * fadeStep_);
                    trkL_[s] *= g;
                    trkR_[s] *= g;
                }
        }

        // 4. Fader / pan ramp into the master sum; 5. post-fader Sends A/B.
        float peak = 0.0f;
        for (std::size_t s = 0; s < n; ++s) {
            const float fi = static_cast<float>(s);
            const float gL = rampAt(m.l0, m.l1, invN, fi);
            const float gR = rampAt(m.r0, m.r1, invN, fi);
            const float oL = trkL_[s] * gL;
            const float oR = trkR_[s] * gR;
            peak = std::max(peak, std::max(std::fabs(oL), std::fabs(oR)));
            tlBuf[2 * s    ] += oL;
            tlBuf[2 * s + 1] += oR;
            if (!sendZero) {
                const float a = rampAt(sa0, sa1, invN, fi);
                const float b = rampAt(sb0, sb1, invN, fi);
                revSendL_[s] += oL * a;
                revSendR_[s] += oR * a;
                dlySendL_[s] += oL * b;
                dlySendR_[s] += oR * b;
            }
        }
        if (i < hem::ui::kMixerStrips)
            hem::ui::EngineGlue::LevelMeters::raise(glue_.meters().strip[static_cast<std::size_t>(i)], peak);
        if (!sendZero) {
            if (sa0 != 0.0f || sa1 != 0.0f) anyRevSend = true;
            if (sb0 != 0.0f || sb1 != 0.0f) anyDlySend = true;
        }
    }

    // Return-bus levels (follow their strip fader; silenced by a solo).
    auto returnLevel = [&](int strip) noexcept {
        const auto st = glue_.strip(strip);
        if (st.mute || (anySolo_ && !st.solo)) return 0.0f;
        return st.gain;
    };
    const float revRet = returnLevel(hem::ui::kMixerStripReverbReturn);
    const float dlyRet = returnLevel(hem::ui::kMixerStripDelayReturn);
    if (!haveBusPrev_) { prevReverbRet_ = revRet; prevDelayRet_ = dlyRet; }

    // Reverb (Send A) return.
    if (anyRevSend || reverb_.active()) {
        for (std::size_t s = quiet; s < n; ++s) {
            float wL = 0.0f, wR = 0.0f;
            reverb_.process(revSendL_[s], revSendR_[s], wL, wR);
            const float g = rampAt(prevReverbRet_, revRet, invN, static_cast<float>(s));
            tlBuf[2 * s    ] += wL * g;
            tlBuf[2 * s + 1] += wR * g;
        }
    }
    // Delay (Send B) return.
    if (anyDlySend || delay_.active()) {
        for (std::size_t s = quiet; s < n; ++s) {
            float wL = 0.0f, wR = 0.0f;
            delay_.process(dlySendL_[s], dlySendR_[s], wL, wR);
            const float g = rampAt(prevDelayRet_, dlyRet, invN, static_cast<float>(s));
            tlBuf[2 * s    ] += wL * g;
            tlBuf[2 * s + 1] += wR * g;
        }
    }
    prevReverbRet_ = revRet;
    prevDelayRet_  = dlyRet;
}

void AudioIo::stopVoices() noexcept {
    fiddleOffAt_ = -1;
    rollAt_.fill(-1);
    glue_.sub808().stop();
    glue_.karplus().stop();
    glue_.bowed().stop();
    glue_.hiHat().stop();
    glue_.slidePerc().stop();
    glue_.rollSynth().allNotesOff();
    glue_.rollForged().allNotesOff();
    clickRemain_ = 0;
}

// Point the beat clock at the first 1/16 step at or after renderPos_.
void AudioIo::resyncBeatClock(double stepSamples) noexcept {
    stepSamples_ = stepSamples;
    std::int64_t k = static_cast<std::int64_t>(
        std::floor(static_cast<double>(renderPos_) / stepSamples));
    if (k < 0) k = 0;
    while (stepSampleAt(k, stepSamples) < renderPos_) ++k;
    nextStep_       = k;
    nextStepSample_ = stepSampleAt(k, stepSamples);
}

void AudioIo::renderChunk(const float* inInterleaved, float* outInterleaved,
                          std::size_t n) noexcept {
    hem::Transport& transport = glue_.transport();
    const hem::Transport::State state = transport.state();
    bool located = false;
    const std::int64_t playhead = transport.beginBlock(located);
    const bool rolling =
        state == hem::Transport::State::Playing ||
        state == hem::Transport::State::Recording;

    const float bpm = std::max(30.0f,
                               std::min(300.0f, bus_.get(hem::ui::ParamId::SessionBpm)));
    // Beat Forge settings for this chunk: step length follows Step
    // Resolution (1/8, 1/16, 1/32); the pattern wraps at Pattern Length.
    const auto beatCtl = glue_.beatControls();
    const double stepSamples = sr_ * 60.0 / static_cast<double>(bpm) / 4.0
                             * static_cast<double>(beatCtl.stepScale);
    const float rollFlam = std::clamp(bus_.get(hem::ui::ParamId::Beat_RollFlam), 0.0f, 1.0f);

    // Beat-groove controls (read once per chunk).
    const float grooveSwing  = bus_.get(hem::ui::ParamId::Beat_Swing);
    const float grooveAccent = bus_.get(hem::ui::ParamId::Beat_VelocityAccent);
    const float grooveHuman  = bus_.get(hem::ui::ParamId::Beat_Humanize);
    const float grooveProb   = bus_.get(hem::ui::ParamId::Beat_Probability);

    if (rolling || fadeGain_ > 0.0f) updatePluginDelays();
    if (rolling) {
        if (!wasRolling_ || located || playhead != renderPos_) {
            // Start, resume or locate: everything restarts from the
            // playhead.
            stopVoices();
            renderPos_ = playhead;
            beginSegment(playhead);
            resyncBeatClock(stepSamples);
        } else if (stepSamples != stepSamples_) {
            resyncBeatClock(stepSamples);
        }
    } else if (wasRolling_ && !located && state == hem::Transport::State::Paused &&
               delays_.longest > 0) {
        // PAUSE holds the playhead where the sound is, so that PLAY skips
        // nothing that was still on its way through the plugins.
        transport.holdPlayheadAt(
            pieceAt(static_cast<std::int64_t>(written_) - delays_.longest, 1).songPos);
    }
    fadeStep_ = static_cast<float>(1.0 / std::max(1.0, sr_ * kFadeSeconds));

    // Instrument Forge keyboard: drain this chunk's key edges and refresh
    // the knob values. Done before the idle check so a note played while
    // the transport is stopped still sounds.
    glue_.applyPendingNotes();
    const bool kbActive = glue_.keyboardSynth().anyActive() || glue_.forgedPlayer().anyActive();

    if (mode_ == Mode::Live) {
        const bool recording = (state == hem::Transport::State::Recording);
        capture_.setArmed(recording && bus_.firstArmedTrack() >= 0);
        if (inInterleaved) {
            capture_.pushInput(inInterleaved, n, inputChannels_, renderPos_);
            glue_.pushForgeInput(inInterleaved, n, inputChannels_);
        }
    }

    // Stopped or paused and the fade-out has finished: silence, no DSP --
    // unless the keyboard is still ringing, which must keep sounding.
    if (!rolling && fadeGain_ <= 0.0f && !kbActive) {
        if (runStart_ != kNoRun) endRun();
        wasRolling_ = false;
        song_ = {};   // nothing to blend from when PLAY comes
        was_  = {};
        std::fill(outInterleaved, outInterleaved + 2 * n, 0.0f);
        // Let the end of the fade play out of the master plugins' and the
        // limiter's delay lines.
        if (drainRemain_ > 0) {
            const float mon = (mode_ == Mode::Live) ? prevMonitor_ : 1.0f;
            const std::size_t d = std::min(n, static_cast<std::size_t>(drainRemain_));
            std::fill(chL_.begin(), chL_.begin() + static_cast<std::ptrdiff_t>(d), 0.0f);
            std::fill(chR_.begin(), chR_.begin() + static_cast<std::ptrdiff_t>(d), 0.0f);
            if (delays_.master > 0) {
                hem::vst::TransportInfo ti;
                ti.tempoBpm       = static_cast<double>(bpm);
                ti.samplePosition = renderPos_;
                glue_.masterInserts().process(chL_.data(), chR_.data(), static_cast<int>(d), ti);
            }
            for (std::size_t i = 0; i < d; ++i) {
                float l = std::isfinite(chL_[i]) ? chL_[i] : 0.0f;
                float r = std::isfinite(chR_[i]) ? chR_[i] : 0.0f;
                limiter_.processFrame(l, r);
                outInterleaved[2 * i    ] = l * mon;
                outInterleaved[2 * i + 1] = r * mon;
            }
            drainRemain_ -= static_cast<int>(d);
            if (drainRemain_ == 0) limiter_.reset();
        }
        written_ += n;
        return;
    }

    if (!rolling && fadeGain_ <= 0.0f) updatePluginDelays();   // only the keyboard sounds

    const auto snap = glue_.audioSnapshot();

    // One pinned beat pattern and one pinned timeline per chunk: both are
    // immutable for as long as the pins live, whatever the UI thread does.
    const auto  beatPin = glue_.beatSnapshot();
    const auto& bp      = *beatPin;
    const bool metronomeOn =
        mode_ == Mode::Live &&
        bus_.get(hem::ui::ParamId::TransportMetronome) >= 0.5f;

    // Transport info for every VST3 chain this block (per-channel inserts
    // in renderTracks and the master rack later).
    hem::vst::TransportInfo tinfo;
    tinfo.tempoBpm       = static_cast<double>(bpm);
    tinfo.samplePosition = renderPos_;
    tinfo.playing        = rolling;
    tinfo.recording      = (state == hem::Transport::State::Recording);

    float* const tlBuf = tlScratch_.data();
    bool beatSoloedOut = false;
    {
        takeSong(rolling);
        const int mixed = buildTrackMix(*song_);
        renderTracks(*song_, mixed, n, tinfo);
        swapPos_ = std::min(swapPos_ + n, swapCurve_.size());
        bool anySolo = song_->anySolo;
        for (int i = 0; i < hem::ui::kMixerChannels && !anySolo; ++i)
            anySolo = glue_.strip(i).solo;
        beatSoloedOut = anySolo && !glue_.strip(hem::ui::kMixerStripBeatBus).solo;
    }

    // Beat bus strip (mono instruments, equal-power pan) and master: ramp
    // from last chunk's values to this chunk's.
    const auto beat = glue_.strip(hem::ui::kMixerStripBeatBus);
    const float beatG = (beat.mute || beatSoloedOut) ? 0.0f
                      : beat.gain * (beat.phase ? -1.0f : 1.0f);
    float beatL = 0.0f, beatR = 0.0f;
    hem::panGains(beat.pan, beatG, beatL, beatR);
    // Centre = unity per side for the mono beat, as before panning existed.
    beatL *= 1.41421356f;
    beatR *= 1.41421356f;
    const float master  = snap.masterGain * (snap.masterPolarity ? -1.0f : 1.0f);
    // Monitor level: after the limiter, live output only, never bounced.
    const float monitor = (mode_ == Mode::Live) ? snap.monitorGain : 1.0f;
    if (!haveBusPrev_) {
        for (std::size_t l = 0; l < prevLaneGain_.size(); ++l) prevLaneGain_[l] = beatCtl.laneGain[l];
        prevBeatL_ = beatL; prevBeatR_ = beatR; prevMaster_ = master;
        prevMonitor_ = monitor;
        haveBusPrev_ = true;
    }
    const float invN = 1.0f / static_cast<float>(n);
    const float dBeatL  = (beatL  - prevBeatL_)  * invN;
    const float dBeatR  = (beatR  - prevBeatR_)  * invN;
    const float dMaster = (master - prevMaster_) * invN;
    const float dMon    = (monitor - prevMonitor_) * invN;

    const int clickLen = std::max(1, static_cast<int>(sr_ * kClickSeconds));
    // Instrument Forge settings shape the lanes the Beat Forge plays.
    const hem::dsp::ForgeParams forge = glue_.forgeParams();
    // Row mute / solo: with any lane soloed, only soloed lanes play.
    bool anyLaneSolo = false;
    for (int l = 0; l < hem::midi::kDrumLanes; ++l)
        anyLaneSolo = anyLaneSolo || bp.row(static_cast<hem::midi::DrumLane>(l)).solo;
    const auto laneOn = [&](int l) {
        const auto& row = bp.row(static_cast<hem::midi::DrumLane>(l));
        return !row.muted && (!anyLaneSolo || row.solo);
    };
    // String Tension on the plucked lanes follows the same law as the
    // keyboard (tighter = higher, 2^(t-0.5)); at the 0.5 default the lanes
    // sound exactly as before (period factor 0.5).
    const float laneTension = 0.5f * std::exp2(0.5f - std::clamp(snap.physTension, 0.0f, 1.0f));
    // One hit on lane `l` at velocity `vel`.
    const auto fireLane = [&](int l, float vel, std::int64_t stepIndex) {
        const auto i = static_cast<std::size_t>(l);
        // Row volume is the lane's output level (applied in the mix below),
        // so velocity here is only the groove (accent, humanize, roll).
        const float v = vel;
        (void)i;
        const float f = beatCtl.lanePitch[i];
        switch (l) {
            case 0:  // 01 DEEP 808 SUB
                glue_.sub808().trigger(55.0f * f, snap.physSubWeight, snap.physHarmDrive,
                                       forge.pitchEnvelope, v, forge.subRing);
                break;
            case 1:  // 02 TRAP HI-HATS: tight closed hat
                glue_.hiHat().trigger(v, 0.045f, f);   // row pitch tunes the metal
                break;
            case 2:  // 03 BANJO ROLL
                glue_.karplus().pluck(220.0f * f, snap.physHarmDrive, forge.pickPosition,
                                      laneTension, v,
                                      forge.exciterType, forge.fretBuzz,
                                      forge.stringRing, snap.physHarmDrive);
                break;
            case 3:  // 04 SLIDE GTR PERC: a short muted D3 slap, bright pick
                glue_.slidePerc().pluck(146.83f * f, 0.85f, 0.18f,
                                        laneTension, v,
                                        0.6f, forge.fretBuzz);
                break;
            case 4:  // 05 FIDDLE CHOP: bowed for one step, then the bow lifts
                glue_.bowed().bow(330.0f * f, snap.physTension, 0.5f, v);
                fiddleOffAt_ = stepSampleAt(stepIndex + 1, stepSamples_);
                break;
            default: break;
        }
    };
    const int patLen = std::clamp(beatCtl.patternLength, 1, 32);

    // Piano roll: which note-ons/offs fall in this chunk, at which frame.
    // The roll loops over its own length, locked to the song position.
    rollEdgeCount_ = 0;
    const bool rollForged = glue_.rollUsesForged();
    if (rolling) {
        const auto rp = glue_.rollSnapshot();
        const auto& rs = *rp;
        if (!rs.events.empty() && rs.loopTicks > 0) {
            const double spt  = sr_ * 60.0 / static_cast<double>(bpm) / static_cast<double>(hem::midi::kTicksPerQuarter);
            const double L    = static_cast<double>(rs.loopTicks);
            const double t0   = std::fmod(static_cast<double>(renderPos_) / spt, L);
            const double span = static_cast<double>(n) / spt;
            auto push = [&](double tick, double a, double base, bool on, const hem::midi::RollEvent& ev) {
                if (rollEdgeCount_ >= static_cast<int>(rollEdges_.size())) return;
                auto at = static_cast<std::int32_t>(base + (tick - a) * spt);
                at = std::clamp<std::int32_t>(at, 0, static_cast<std::int32_t>(n) - 1);
                if (on && renderPos_ + at >= triggerEnd_) return;   // the song is over
                rollEdges_[static_cast<std::size_t>(rollEdgeCount_++)] = {at, on, ev.pitch, ev.velocity};
            };
            auto scan = [&](double a, double b, double base) {
                for (const auto& ev : rs.events) {
                    if (ev.onTick >= a && ev.onTick < b) push(ev.onTick, a, base, true, ev);
                    const double off = std::fmod(ev.offTick, L);
                    if (off >= a && off < b) push(off, a, base, false, ev);
                }
            };
            if (t0 + span <= L) {
                scan(t0, t0 + span, 0.0);
            } else {
                scan(t0, L, 0.0);
                scan(0.0, t0 + span - L, (L - t0) * spt);
            }
            // In frame order; at the same frame a note-off goes first.
            for (int a = 1; a < rollEdgeCount_; ++a) {
                const RollEdge e = rollEdges_[static_cast<std::size_t>(a)];
                int b = a - 1;
                while (b >= 0 && (rollEdges_[static_cast<std::size_t>(b)].at > e.at ||
                                  (rollEdges_[static_cast<std::size_t>(b)].at == e.at &&
                                   rollEdges_[static_cast<std::size_t>(b)].on && !e.on))) {
                    rollEdges_[static_cast<std::size_t>(b + 1)] = rollEdges_[static_cast<std::size_t>(b)];
                    --b;
                }
                rollEdges_[static_cast<std::size_t>(b + 1)] = e;
            }
        }
    }
    const bool rollActive = rollEdgeCount_ > 0 || glue_.rollSynth().anyActive() || glue_.rollForged().anyActive();
    int rollNext = 0;

    // Device frame of this chunk's first sample, and how far behind the song
    // the mix and the metronome run (see "plugin delay compensation").
    const auto here = static_cast<std::int64_t>(written_);
    const std::int64_t mixLag   = delays_.longest;
    const std::int64_t clickLag = mixLag + delays_.master;
    const auto ringAt = [](std::int64_t frame) noexcept {
        return static_cast<std::size_t>(frame) & (kDelayRing - 1);
    };

    for (std::size_t i = 0; i < n; ++i) {
        const std::int64_t frame = here + static_cast<std::int64_t>(i);
        if (rolling) {
            // A start, locate or loop wrap reaches the mix: ramp in from it.
            while (segMixed_ < segCount_ && segment(segMixed_).at + mixLag <= frame)
                fadeGain_ = segment(segMixed_++).startGain;
            fadeGain_ = frame < mixFrom_ ? 0.0f : std::min(1.0f, fadeGain_ + fadeStep_);

            const std::int64_t now = renderPos_ + static_cast<std::int64_t>(i);
            if (fiddleOffAt_ >= 0 && now >= fiddleOffAt_) {
                glue_.bowed().release();
                fiddleOffAt_ = -1;
            }
            // Roll/Flam repeats that are due now.
            for (int l = 0; l < hem::midi::kDrumLanes; ++l) {
                auto& at = rollAt_[static_cast<std::size_t>(l)];
                if (at >= 0 && now >= at) {
                    fireLane(l, rollVel_[static_cast<std::size_t>(l)], nextStep_);
                    at = -1;
                }
            }
            while (now >= nextStepSample_ && nextStepSample_ < triggerEnd_) {
                const auto step = static_cast<std::size_t>(nextStep_ % patLen);
                const StepGroove gv = grooveFor(nextStep_, stepSamples_,
                                                grooveSwing, grooveAccent,
                                                grooveHuman, grooveProb);
                // Metronome: click every quarter note, accent on the bar.
                // (A steady click is a timing reference -- the groove never
                // moves it.)
                if (metronomeOn && (nextStep_ % 4) == 0) {
                    clickFreq_   = (nextStep_ % 16) == 0 ? 2000.0f : 1000.0f;
                    clickPhase_  = 0.0f;
                    clickRemain_ = clickLen;
                }
                if (gv.play) {
                    for (int l = 0; l < hem::midi::kDrumLanes; ++l) {
                        if (!laneOn(l)) continue;
                        if (!bp.row(static_cast<hem::midi::DrumLane>(l)).steps[step].on) continue;
                        fireLane(l, gv.velocity, nextStep_);
                        // Roll/Flam: a softer repeat up to half a step later.
                        if (rollFlam > 0.0f) {
                            rollAt_[static_cast<std::size_t>(l)] = now + std::max<std::int64_t>(1,
                                static_cast<std::int64_t>(static_cast<double>(rollFlam) * 0.5 * stepSamples_));
                            rollVel_[static_cast<std::size_t>(l)] = gv.velocity * 0.6f;
                        }
                    }
                }
                ++nextStep_;
                nextStepSample_ = stepSampleAt(nextStep_, stepSamples_)
                                + grooveFor(nextStep_, stepSamples_, grooveSwing,
                                            grooveAccent, grooveHuman, grooveProb).offsetSamples;
            }
        } else {
            fadeGain_ = std::max(0.0f, fadeGain_ - fadeStep_);
        }

        // Piano-roll note edges due at this frame.
        while (rollNext < rollEdgeCount_ &&
               rollEdges_[static_cast<std::size_t>(rollNext)].at <= static_cast<std::int32_t>(i)) {
            const RollEdge& e = rollEdges_[static_cast<std::size_t>(rollNext++)];
            if (rollForged) {
                if (e.on) glue_.rollForged().noteOn(e.pitch, e.vel); else glue_.rollForged().noteOff(e.pitch);
            } else {
                if (e.on) glue_.rollSynth().noteOn(e.pitch, e.vel); else glue_.rollSynth().noteOff(e.pitch);
            }
        }

        // Each lane through its row volume (ramped across the chunk).
        auto laneG = [&](int l) noexcept {
            const auto k = static_cast<std::size_t>(l);
            return prevLaneGain_[k] + (beatCtl.laneGain[k] - prevLaneGain_[k]) * invN * static_cast<float>(i);
        };
        float mono = 0.0f;
        mono += laneG(0) * glue_.sub808().process();
        mono += laneG(2) * glue_.karplus().process();
        mono += laneG(4) * glue_.bowed().process();
        mono += 0.35f * laneG(1) * glue_.hiHat().process();
        mono += 0.6f  * laneG(3) * glue_.slidePerc().process();
        mono *= 0.33f;
        // The piano roll plays the Instrument Forge sound on the beat bus.
        if (rollActive)
            mono += 0.6f * (glue_.rollSynth().process() + glue_.rollForged().process());

        // Metronome click.
        float click = 0.0f;
        if (clickRemain_ > 0) {
            const float env = static_cast<float>(clickRemain_)
                            / static_cast<float>(clickLen);
            click = 0.35f * env * std::sin(clickPhase_);
            clickPhase_ += 2.0f * 3.14159265f * clickFreq_
                        / static_cast<float>(sr_);
            if (clickPhase_ > 6.2831853f) clickPhase_ -= 6.2831853f;
            --clickRemain_;
        }

        // Both wait for the slowest track; what was left waiting by the last
        // STOP never sounds.
        monoRing_[ringAt(frame)]  = mono;
        clickRing_[ringAt(frame)] = click;
        mono  = frame - mixLag   >= runStart_ ? monoRing_[ringAt(frame - mixLag)]    : 0.0f;
        click = frame - clickLag >= runStart_ ? clickRing_[ringAt(frame - clickLag)] : 0.0f;

        const float fi = static_cast<float>(i);
        const float bL = (beatL  == prevBeatL_)  ? beatL  : prevBeatL_  + dBeatL  * fi;
        const float bR = (beatR  == prevBeatR_)  ? beatR  : prevBeatR_  + dBeatR  * fi;
        const float mg = (master == prevMaster_) ? master : prevMaster_ + dMaster * fi;
        const float mon = (monitor == prevMonitor_) ? monitor : prevMonitor_ + dMon * fi;

        float l = (mono * bL + tlBuf[2 * i    ]) * mg;
        float r = (mono * bR + tlBuf[2 * i + 1]) * mg;

        const float mid  = 0.5f * (l + r);
        const float side = 0.5f * (l - r) * snap.stereoWidth;
        // Instrument Forge keyboard: centre, through master gain/polarity,
        // but NOT through the beat's play/stop fade -- a live note you press
        // should sound whether or not the transport is rolling.
        const float kb = (glue_.keyboardSynth().process() + glue_.forgedPlayer().process()) * mg;
        // Master-bus mix (pre-inserts, pre-limiter) into the chain scratch.
        chL_[i] = (mid + side) * fadeGain_ + kb;
        chR_[i] = (mid - side) * fadeGain_ + kb;
        // The metronome is a monitoring aid: it bypasses the mixer, the
        // master inserts and master polarity, but still goes through the
        // limiter (so it stays in time) and follows the monitor level.
        clickScratch_[i] = click;
        monScratch_[i]   = mon;
    }

    // Master VST3 insert rack (HEM Twin Bus, Step EQ, third-party effects)
    // over the whole block, in place. Empty / all-bypassed chains cost
    // nothing. Allocation-free and lock-free on the audio thread.
    for (std::size_t at = 0; at < n;) {
        const Piece p = pieceAt(here - mixLag + static_cast<std::int64_t>(at), n - at);
        hem::vst::TransportInfo ti = tinfo;
        ti.samplePosition = p.songPos;
        ti.playing        = rolling && p.playing;
        glue_.masterInserts().process(chL_.data() + at, chR_.data() + at,
                                      static_cast<int>(p.frames), ti);
        at += p.frames;
    }

    float mPeakL = 0.0f, mPeakR = 0.0f;
    for (std::size_t i = 0; i < n; ++i) {
        float l = chL_[i] + clickScratch_[i];
        float r = chR_[i] + clickScratch_[i];
        // A NaN or Inf from any source (a misbehaving plugin included)
        // would poison the limiter's running sums: drop it here.
        if (!std::isfinite(l)) l = 0.0f;
        if (!std::isfinite(r)) r = 0.0f;
        limiter_.processFrame(l, r);
        outInterleaved[2 * i    ] = l * monScratch_[i];
        outInterleaved[2 * i + 1] = r * monScratch_[i];
        mPeakL = std::max(mPeakL, std::fabs(l));
        mPeakR = std::max(mPeakR, std::fabs(r));
    }
    hem::ui::EngineGlue::LevelMeters::raise(glue_.meters().masterL, mPeakL);
    hem::ui::EngineGlue::LevelMeters::raise(glue_.meters().masterR, mPeakR);

    for (std::size_t l = 0; l < prevLaneGain_.size(); ++l) prevLaneGain_[l] = beatCtl.laneGain[l];
    prevBeatL_  = beatL;
    prevBeatR_  = beatR;
    prevMaster_ = master;
    prevMonitor_ = monitor;
    drainRemain_ = delays_.master + limiter_.latency();

    renderPos_ += static_cast<std::int64_t>(n);
    if (rolling) {
        if (clickLag > 0)
            transport.setHeardSamples(pieceAt(here + static_cast<std::int64_t>(n) - clickLag, 1).songPos);
        else
            transport.clearHeardSamples();
        transport.advancePlayhead(static_cast<std::int64_t>(n));
        // Loop: when the playhead passes the loop end, wrap it back into
        // the region. The wrap is a locate the next block picks up, so the
        // beat clock and voices resync through the normal locate path.
        if (transport.loopActive()) {
            const std::int64_t ls = transport.loopStart();
            const std::int64_t le = transport.loopEnd();
            const std::int64_t pos = transport.positionSamples();
            if (pos >= le) {
                const std::int64_t span = le - ls;
                transport.setPositionSamples(ls + (pos - ls) % span);
            }
        }
    } else if (fadeGain_ <= 0.0f) {
        endRun();
    }
    wasRolling_ = rolling;
    written_ += n;
}

} // namespace hem::audio
