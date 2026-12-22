#pragma once

#include "core/RingBuffer.hpp"
#include "daw/Timeline.hpp"
#include "daw/Transport.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace hem::audio {

// Live input capture, split across two threads with no lock between them.
//
// Audio thread: pushInput() deinterleaves the incoming block into one
// lock-free SPSC ring per channel. It never allocates and never blocks;
// if the rings are full the frames are counted in droppedFrames().
//
// UI thread: pump() moves ring contents into a growable take buffer (all
// heap growth happens here), and commitToTimeline() turns the take into a
// clip. Every other member except armed()/setArmed() is UI-thread only.
//
// The rings hold about 5 s of audio; the UI thread must pump at least
// that often while recording (onTransportEdge does it every UI frame).
class CaptureBuffer {
public:
    static constexpr int kMaxChannels = 2;

    explicit CaptureBuffer(int sampleRate);

    int  sampleRate()      const noexcept { return sampleRate_; }
    bool armed()           const noexcept { return armed_.load(std::memory_order_acquire); }
    void setArmed(bool a)        noexcept { armed_.store(a, std::memory_order_release); }

    // Audio thread. `inInterleaved` may be null (no input device), in
    // which case nothing is captured. Captures only while armed. Inputs
    // with more than kMaxChannels channels keep the first two.
    // `timelinePos` is the playhead position of the first frame; the
    // first push of a take stamps it as the take's start.
    void pushInput(const float* inInterleaved, std::size_t numFrames,
                   int inputChannels, std::int64_t timelinePos = 0) noexcept;

    // Playhead position at which the current take began recording.
    std::int64_t takeStartSample() const noexcept {
        return takeStart_.load(std::memory_order_acquire);
    }

    // Round-trip delay to remove from a take's position, in frames: what
    // the performer hears trails the song by the engine's output delay and
    // the device's output latency, and what they play reaches the engine
    // after the device's input latency. A committed take is moved earlier
    // by this much; any part that would land before the song start is
    // trimmed off (slip), not lost from the source.
    // The two parts are set apart: the engine's by the audio thread (it
    // changes with the plugins), the device's by the UI thread.
    void setEngineLatency(std::int64_t frames) noexcept {
        engineLatency_.store(std::max<std::int64_t>(frames, 0), std::memory_order_release);
    }
    void setDeviceLatency(std::int64_t frames) noexcept {
        deviceLatency_.store(std::max<std::int64_t>(frames, 0), std::memory_order_release);
    }
    std::int64_t latencyCompensation() const noexcept {
        return engineLatency_.load(std::memory_order_acquire) +
               deviceLatency_.load(std::memory_order_acquire);
    }

    // Move everything the audio thread has delivered so far into the take.
    void pump();

    // Frames in the current take (pumps first).
    std::int64_t framesCaptured();

    // Frames the audio thread had to throw away because the rings were
    // full, since construction.
    std::uint64_t droppedFrames() const noexcept {
        return dropped_.load(std::memory_order_acquire);
    }

    // Upper bound on the frames delivered by the audio thread that pump()
    // has not collected yet (the fullest ring). Safe from any thread.
    std::size_t pendingFrames() const noexcept {
        std::size_t most = 0;
        for (const auto& r : ring_) most = std::max(most, r.sizeApprox());
        return most;
    }

    // Capacity of each per-channel ring, in frames.
    std::size_t ringCapacityFrames() const noexcept { return ring_[0].capacity(); }

    // Move the take onto `timeline.track(trackIdx)` as a clip starting at
    // `startSample` and publish it. Returns the frames committed (0 if
    // the take is empty or the track is invalid; an invalid track leaves
    // the take in place).
    std::int64_t commitToTimeline(hem::Timeline& timeline,
                                  int             trackIdx,
                                  std::int64_t    startSample);

    // Throw the current take away.
    void discard();

    // Call once per UI frame with the current transport state. Pumps
    // while recording; when the transport leaves Recording the take is
    // committed onto `timeline.track(trackIdx)` at the playhead position
    // where recording began, and its length returned.
    // `trackIdx` is clamped to a valid track; a timeline with no tracks
    // gets one named "REC". While idle, anything a just-finished audio
    // block delivered after the commit is dropped.
    std::int64_t onTransportEdge(hem::Transport::State now,
                                 hem::Timeline&        timeline,
                                 int                   trackIdx);

private:
    int                               sampleRate_;
    std::atomic<bool>                 armed_{false};
    std::atomic<int>                  takeChannels_{0};   // 0 until the first push of a take
    std::atomic<std::int64_t>         takeStart_{0};
    std::atomic<std::int64_t>         engineLatency_{0};
    std::atomic<std::int64_t>         deviceLatency_{0};
    std::atomic<std::uint64_t>        dropped_{0};
    hem::FloatRingBuffer              ring_[kMaxChannels];
    std::vector<std::vector<float>>   take_;              // [ch][frame], UI thread only
    hem::Transport::State             lastState_ = hem::Transport::State::Stopped;
};

} // namespace hem::audio
