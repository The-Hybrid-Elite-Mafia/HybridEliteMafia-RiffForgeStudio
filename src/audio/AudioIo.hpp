#pragma once

#include "audio/CaptureBuffer.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include "daw/Timeline.hpp"
#include "dsp/ChannelEq.hpp"
#include "dsp/Delay.hpp"
#include "dsp/Limiter.hpp"
#include "dsp/Reverb.hpp"
#include "vst/InsertChain.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace hem::audio {

// Minimal cross-platform audio-IO facade. On Windows we'll wire it to
// miniaudio (WASAPI / ASIO) later; the interface itself is backend-agnostic
// so the engine code and tests can run headless on Linux CI without a
// sound device.

struct AudioFrame {
    float left  = 0.0f;
    float right = 0.0f;
};

class AudioIo {
public:
    // Live: driven by the sound device callback; captures input and plays
    // the metronome. Offline: driven by a bounce on its own EngineGlue;
    // never captures and never clicks.
    enum class Mode { Live, Offline };

    AudioIo(double sampleRate, std::size_t blockSize,
            hem::ui::EngineGlue& glue, const hem::ui::ParamBus& bus,
            Mode mode = Mode::Live);

    // Process `blockSize` stereo frames. `inInterleaved` may be null for
    // playback-only. Writes interleaved stereo float samples to
    // `outInterleaved` (2*blockSize samples).
    //
    // Real-time safe: no heap allocation or release, no locks, no I/O.
    void processBlock(const float* inInterleaved, float* outInterleaved) noexcept;

    // Same, for any frame count: a sound device may ask for more or fewer
    // frames than `blockSize` on any callback. `inInterleaved` must hold
    // numFrames * inputChannels() samples, `outInterleaved` 2 * numFrames.
    void process(const float* inInterleaved, float* outInterleaved,
                 std::size_t numFrames) noexcept;

    // Song position from which the beat engine and the piano roll start no
    // new notes (notes already sounding ring out). Bounces use it for a
    // natural ending; default: never.
    void setTriggerEnd(std::int64_t songPos) noexcept { triggerEnd_ = songPos; }

    // Frames the output trails the song position by: the slowest track's
    // plugins, the master plugins and the master limiter's look-ahead.
    // Sound for song sample p leaves process() at device frame
    // p + latencyFrames() (from a start at the top). Any thread.
    int latencyFrames() const noexcept;
    // Master limiter, for gain-reduction metering and tests.
    hem::dsp::TruePeakLimiter&       limiter()       noexcept { return limiter_; }
    const hem::dsp::TruePeakLimiter& limiter() const noexcept { return limiter_; }

    // The open device's latencies, in frames (0 when unknown). Recorded
    // takes are moved earlier by output + input + latencyFrames() so they
    // land where the performer heard the song. UI thread.
    void setDeviceLatency(int inputFrames, int outputFrames) noexcept;

    double sampleRate() const noexcept { return sr_; }
    std::size_t blockSize() const noexcept { return block_; }

    // Frames rendered since construction, rolling or not. This is device
    // time, not song position: the song position is the transport's.
    std::uint64_t framesWritten() const noexcept { return written_; }

    // Live input capture. The device backend calls processBlock() with
    // interleaved input frames; AudioIo forwards them to the CaptureBuffer
    // while the transport is Recording and the track is armed.
    CaptureBuffer&       capture()       noexcept { return capture_; }
    const CaptureBuffer& capture() const noexcept { return capture_; }
    void setInputChannels(int ch)   noexcept { inputChannels_ = ch; }
    int  inputChannels() const      noexcept { return inputChannels_; }

private:
    // ---- plugin delay compensation -----------------------------------------
    //
    // A plugin that looks ahead hands its sound back late. The mix is held
    // back by the slowest track's plugins (`longest`), and everything meets
    // there on time:
    //   * a track whose own plugins add d frames gets its clips
    //     longest - d frames late;
    //   * beat and piano roll wait in monoRing_ for `longest` frames, the
    //     metronome in clickRing_ for longest + master (it does not pass
    //     through the master plugins);
    //   * sends and returns need nothing: they are fed from the mix.
    // The keyboard is live and is not held back.
    //
    // Time is counted in device frames (written_). The song position fed to
    // a track lies in the past, so the last starts, locates and loop wraps
    // are remembered in segs_.
    struct PluginDelays {
        std::array<int, hem::ui::kMixerChannels> track{};
        int longest = 0;
        int master  = 0;
    };
    static constexpr int          kMaxPluginDelay = 1 << 17;   // 2.7 s at 48 kHz; a longer one is not made up for
    static constexpr std::size_t  kDelayRing      = std::size_t{1} << 18;  // track + master delay
    static constexpr std::int64_t kNoRun          = INT64_MAX / 2;
    static constexpr std::int64_t kLongAgo        = INT64_MIN / 4;
    static constexpr std::size_t  kMaxSegments    = 256;

    // From device frame `at` the song runs on from `songPos`; the mix comes
    // in at `startGain` and ramps up from there.
    struct Segment {
        std::int64_t at = 0, songPos = 0;
        float        startGain = 0.0f;
    };
    // An unbroken stretch of song (or, when not `playing`, of nothing).
    struct Piece {
        std::size_t  frames  = 0;
        std::int64_t songPos = 0;
        bool         playing = false;
    };

    PluginDelays readPluginDelays() const noexcept;
    void         updatePluginDelays() noexcept;
    void         beginSegment(std::int64_t songPos) noexcept;   // at written_
    void         endRun() noexcept;
    Piece        pieceAt(std::int64_t frame, std::size_t maxFrames) const noexcept;
    const Segment& segment(std::size_t i) const noexcept { return segs_[i % kMaxSegments]; }
    std::size_t    oldestSegment() const noexcept { return segCount_ - std::min(segCount_, kMaxSegments); }

    PluginDelays                      delays_{};
    std::array<Segment, kMaxSegments> segs_{};
    std::size_t                       segCount_ = 0;        // since the last start
    std::size_t                       segMixed_ = 0;        // how many have reached the mix
    std::int64_t                      runStart_ = kNoRun;   // device frame of the last start
    std::int64_t                      runPos_   = 0;        // song position it started from
    std::int64_t                      mixFrom_  = 0;        // the mix is silent before this frame
    std::vector<float>                monoRing_, clickRing_;

    void renderChunk(const float* inInterleaved, float* outInterleaved,
                     std::size_t n) noexcept;   // n <= block_
    void resyncBeatClock(double stepSamples) noexcept;
    // Work out this chunk's per-track gains and send levels from the
    // snapshot and the mixer strips; returns how many tracks it filled.
    int  buildTrackMix(const hem::TimelineSnapshot& snap) noexcept;
    // Take over the song as last edited. If it changed while playing, the
    // tracks whose clips changed blend from the old clips into the new ones
    // (swapPos_ of swapLen_ frames done); a further edit waits for the end.
    void takeSong(bool rolling) noexcept;
    // The clips on mixer channel `k`; none when no track plays there.
    static const hem::TrackSnap& trackOn(const hem::TimelineSnapshot& s, std::size_t k) noexcept;
    // Per-channel mixer render: for each track, dry clips -> 4-band EQ ->
    // per-channel VST3 inserts -> fader/pan -> Sends A/B, summed into
    // tlScratch_ (interleaved), then the reverb and delay return buses
    // mixed back in. Fills `n` frames, each track as far behind the song
    // position as its plugins need.
    void renderTracks(const hem::TimelineSnapshot& snap, int mixed,
                      std::size_t n, const hem::vst::TransportInfo& tinfo) noexcept;
    void stopVoices() noexcept;

    double                 sr_;
    std::size_t            block_;
    hem::ui::EngineGlue&   glue_;
    const hem::ui::ParamBus& bus_;
    Mode                   mode_;
    std::uint64_t          written_ = 0;

    // Timeline mix for the current block; sized once in the constructor.
    std::vector<float>     tlScratch_;
    // De-interleaved master-bus scratch for the insert rack, plus the
    // per-sample click and monitor gain held across the chain. Sized once.
    std::vector<float>     chL_, chR_, clickScratch_, monScratch_;
    // Per-track dry scratch and the two send-bus accumulators (Send A ->
    // reverb, Send B -> delay). Planar, sized block_, allocated once.
    std::vector<float>     trkL_, trkR_, oldL_, oldR_;
    std::vector<float>     revSendL_, revSendR_, dlySendL_, dlySendR_;

    // Per-channel 4-band EQ (one per mixer channel) and the two return
    // buses. Owned and run only by the audio thread; allocation happens
    // in the constructor.
    std::array<hem::dsp::ChannelEq, hem::ui::kMixerChannels> chanEq_{};
    hem::dsp::Reverb       reverb_{};
    hem::dsp::DelayReturn  delay_{};

    // The song being played, the one it was before the edit now blending in
    // (empty otherwise), and the blend: 0..1 for each of its frames.
    hem::Timeline::SnapshotPin song_, was_;
    std::vector<float>     swapCurve_;
    std::size_t            swapPos_ = 0;

    // Mixer gains: the value reached at the end of the previous chunk, so
    // each chunk ramps from there to the new target (no zipper noise).
    static constexpr int   kMixTracks = hem::Timeline::kMaxTracks;
    std::array<hem::TrackMix, kMixTracks> trackMix_{};
    std::array<float, kMixTracks>         prevL_{};
    std::array<float, kMixTracks>         prevR_{};
    std::array<bool,  kMixTracks>         havePrev_{};
    // Per-track Send A / Send B levels (target this chunk, value at the end
    // of the previous chunk) so sends ramp without zipper noise.
    std::array<float, kMixTracks>         auxA_{};
    std::array<float, kMixTracks>         auxB_{};
    std::array<float, kMixTracks>         prevAuxA_{};
    std::array<float, kMixTracks>         prevAuxB_{};
    // A track's plugins hold old sound after a mute or a change of their
    // delay: the track stays silent until trackFrom_ (device frame), then
    // ramps in. trackFed_: the frame its plugins were last run up to.
    std::array<std::int64_t, hem::ui::kMixerChannels> trackFrom_{};
    std::array<std::int64_t, hem::ui::kMixerChannels> trackFed_{};
    // "Something is soloed" for this chunk (tracks, channel strips or the
    // beat bus): return buses are silenced when it holds and they are not
    // themselves soloed.
    bool                   anySolo_ = false;
    float                  prevBeatL_ = 0.0f, prevBeatR_ = 0.0f;
    // Beat Forge row volumes (output gain per lane), last chunk's values for a click-free ramp.
    std::array<float, 5> prevLaneGain_{1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    float                  prevMaster_ = 0.0f;
    float                  prevMonitor_ = 1.0f;
    float                  prevReverbRet_ = 0.0f, prevDelayRet_ = 0.0f;
    bool                   haveBusPrev_ = false;

    // Song position of the next frame to render. Follows the transport
    // playhead while rolling; runs on past it for the short fade-out
    // after STOP/PAUSE.
    std::int64_t           renderPos_  = 0;
    bool                   wasRolling_ = false;
    float                  fadeGain_   = 0.0f;   // 0 = silent, 1 = full
    float                  fadeStep_   = 1.0f;   // per-sample ramp

    // Beat clock, locked to the song position: step k of the 1/16 grid
    // sounds at sample ceil(k * stepSamples_).
    double                 stepSamples_    = 0.0;
    std::int64_t           nextStep_       = 0;
    std::int64_t           nextStepSample_ = 0;
    std::int64_t           triggerEnd_     = INT64_MAX;
    std::int64_t           fiddleOffAt_    = -1;   // song position to lift the bow
    // Roll/Flam: one pending repeat hit per beat lane (-1 = none).
    std::array<std::int64_t, 5> rollAt_{-1, -1, -1, -1, -1};
    // Piano-roll note edges falling inside the current chunk.
    struct RollEdge { std::int32_t at = 0; bool on = false; std::uint8_t pitch = 0; float vel = 0.0f; };
    std::array<RollEdge, 256> rollEdges_{};
    int                       rollEdgeCount_ = 0;
    std::array<float, 5>        rollVel_{};

    // Master true-peak limiter (-1 dBTP) in place of a hard clip. After
    // the music stops it (and any delaying master plugin before it) keeps
    // running on silence until the delay has played out, then goes idle.
    hem::dsp::TruePeakLimiter limiter_;
    int                    drainRemain_ = 0;

    CaptureBuffer          capture_;
    int                    inputChannels_ = 2;

    // Metronome state.
    float                  clickFreq_   = 1000.0f;
    float                  clickPhase_  = 0.0f;
    int                    clickRemain_ = 0;
};

} // namespace hem::audio
