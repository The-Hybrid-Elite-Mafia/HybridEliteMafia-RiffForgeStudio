#pragma once

#include "core/SnapshotCell.hpp"
#include "daw/Clip.hpp"

#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace hem {

// Owned, deinterleaved float audio backing an AudioClip. Never mutated
// after it has been handed to a track, so readers may share it freely.
struct SourceBuffer {
    int                               sampleRate   = 0;
    int                               numChannels  = 0;
    std::vector<std::vector<float>>   channels;    // [ch][frame]
    // Set when this is Riff Lab's repair of a recording: that recording.
    std::shared_ptr<SourceBuffer>     repairedFrom;

    std::int64_t frames() const noexcept {
        return channels.empty()
             ? 0
             : static_cast<std::int64_t>(channels[0].size());
    }
};

struct ClipOnTimeline {
    std::shared_ptr<SourceBuffer> source;
    AudioClip                      clip;
    std::uint64_t                  id = 0;      // stays with the clip through every edit and undo

    // Riff Lab swaps the sound under a clip. Which part of the original
    // recording this clip plays, and the trim that part became in the sound
    // it has now: untouched trims go back sample for sample.
    struct RiffFit {
        std::int64_t origOffset = 0, origLength = -1;   // -1: never swapped
        std::int64_t offset = 0, length = 0;
    } fit;

    // Set in published snapshots only: a clip cut in the middle of a sound
    // starts and stops with a ramp this long (frames) instead of a click.
    int softIn = 0, softOut = 0;
};

class Track {
public:
    Track() = default;
    explicit Track(std::string name) : name_(std::move(name)) {}

    const std::string& name() const noexcept { return name_; }
    void setName(std::string n)              { name_ = std::move(n); }

    // Stays with the track through every edit and undo.
    std::uint64_t id() const noexcept { return id_; }
    // The mixer channel it plays through (0..). Deleting a track above it
    // changes the track's row, never its channel.
    int  channel() const noexcept     { return channel_; }
    void setChannel(int c) noexcept   { channel_ = c; }

    float gain()    const noexcept { return gain_;   }
    float pan()     const noexcept { return pan_;    }
    bool  mute()    const noexcept { return mute_;   }
    bool  solo()    const noexcept { return solo_;   }
    bool  armed()   const noexcept { return armed_;  }
    void  setGain (float g)        { gain_  = g; }
    void  setPan  (float p)        { pan_   = p; }  // -1 L .. +1 R
    void  setMute (bool  m)        { mute_  = m; }
    void  setSolo (bool  s)        { solo_  = s; }
    void  setArmed(bool  a)        { armed_ = a; }

    const std::vector<ClipOnTimeline>& clips() const noexcept { return clips_; }
    std::vector<ClipOnTimeline>&       clips()       noexcept { return clips_; }

    void addClip(std::shared_ptr<SourceBuffer> src, ClipPlacement place,
                 std::string name = "clip");

private:
    friend class Timeline;
    std::string                 name_{};
    std::uint64_t               id_      = 0;
    int                         channel_ = 0;
    float                       gain_  = 1.0f;
    float                       pan_   = 0.0f;
    bool                        mute_  = false;
    bool                        solo_  = false;
    bool                        armed_ = false;
    std::vector<ClipOnTimeline> clips_;
};

// Immutable per-track view that renderBlock reads.
struct TrackSnap {
    bool                        used    = false;   // false: no track plays on this channel
    std::uint64_t               clipsId = 0;       // same number = exactly the same clips
    float                       gain = 1.0f;
    float                       pan  = 0.0f;
    bool                        mute = false;
    bool                        solo = false;
    std::vector<ClipOnTimeline> clips;
};

// Immutable view of the whole timeline for one render block.
struct TimelineSnapshot {
    int                    sampleRate = 48000;
    bool                   anySolo    = false;
    std::vector<TrackSnap> tracks;     // by mixer channel
};

// Per-track output gains for one block, worked out by the mixer: left and
// right linear gains at the first and last frame; the render ramps
// linearly between them so fader, pan, mute and solo moves never click.
// Track mute/solo/gain/pan from the snapshot must already be folded in.
struct TrackMix {
    float l0 = 0.0f, r0 = 0.0f;
    float l1 = 0.0f, r1 = 0.0f;
};

// Pan of a track: -1 (L) .. +1 (R). In the centre both sides play the file at
// its own level; the side turned to stays there while the other fades out.
inline void trackPanGains(float pan, float gain, float& l, float& r) noexcept {
    const float p     = pan < -1.0f ? -1.0f : (pan > 1.0f ? 1.0f : pan);
    const float away  = p < 0.0f ? -p : p;
    const float other = 1.41421356f * std::sin((1.0f - away) * 0.25f * 3.14159265358979f);
    l = p > 0.0f ? other * gain : gain;
    r = p < 0.0f ? other * gain : gain;
}

// Equal-power pan law, 3 dB down per side in the centre: the beat bus (which
// makes those 3 dB up) and the tracks of songs saved before 0.1.4.
inline void panGains(float pan, float gain, float& l, float& r) noexcept {
    const float p   = pan < -1.0f ? -1.0f : (pan > 1.0f ? 1.0f : pan);
    const float ang = (p + 1.0f) * 0.25f * 3.14159265358979f;
    l = std::cos(ang) * gain;
    r = std::sin(ang) * gain;
}

// Multi-track audio timeline with a fixed project sample rate.
//
// Threading: the editing thread (UI) owns tracks_ and is the only thread
// that may call the non-const members. renderBlock() and
// acquireSnapshot() may be called from any thread at any time: they read
// a published immutable snapshot, never tracks_.
//
// Edits made through track(i) directly (setMute, setGain, addClip, ...)
// are not audible until rebuildSnapshot() publishes them. addTrack,
// importWav, addClipToTrack, clear and assignTracksFrom publish for you.
class Timeline {
public:
    using SnapshotPin = SnapshotCell<TimelineSnapshot>::Pin;

    explicit Timeline(int sampleRate = 48000);

    int sampleRate() const noexcept { return sampleRate_; }

    int   numTracks() const noexcept { return static_cast<int>(tracks_.size()); }
    Track&       track(int idx)       { return tracks_[static_cast<std::size_t>(idx)]; }
    const Track& track(int idx) const { return tracks_[static_cast<std::size_t>(idx)]; }

    // Most tracks a project can hold (the mixer has a gain ramp for each).
    static constexpr int kMaxTracks = 256;

    // Allocate a new track; returns its index, or -1 if the timeline
    // already holds kMaxTracks tracks.
    int addTrack(std::string name = "Track");

    // Import a WAV file onto `trackIdx` starting at `startSample` on the
    // master timeline. Returns false if the track or the file is invalid.
    bool importWav(int trackIdx, const std::string& wavPath,
                   std::int64_t startSample, float clipGain = 1.0f);

    // Install a prepared SourceBuffer as a clip on `trackIdx`.
    bool addClipToTrack(int trackIdx, std::shared_ptr<SourceBuffer> src,
                        ClipPlacement place, std::string name = "clip");

    // Remove every track and clip.
    void clear();

    // All the tracks at once, in row order (undo keeps copies of these).
    const std::vector<Track>& tracks() const noexcept { return tracks_; }
    void setTracks(std::vector<Track> tracks);
    // Take a track off the timeline. The tracks below move up a row.
    bool removeTrack(int idx);

    // Fill in the mixer channel of each row: the tracks' own, then the
    // free channels in order for the rows without a track.
    void channelOrder(std::span<int> rows) const noexcept;
    // The row of the track on a mixer channel, -1 if none plays there.
    int rowOfChannel(int channel) const noexcept;
    // Keep a free channel from being handed to a new track (a deleted track
    // is still ringing out on it).
    void holdChannel(int channel, bool hold) noexcept;
    bool channelHeld(int channel) const noexcept;
    // The channel the next new track gets.
    int nextChannel() const noexcept;

    // Replace this timeline's tracks with a copy of `other`'s (audio
    // sources are shared, not duplicated). Must run on the thread that
    // edits `other`.
    void assignTracksFrom(const Timeline& other);

    // Publish the current tracks_ so renderBlock() sees them.
    void rebuildSnapshot();

    // Pin the published snapshot. Lock-free, allocation-free.
    SnapshotPin acquireSnapshot() const noexcept { return cell_.pin(); }

    // Render `numFrames` of stereo audio starting at absolute timeline
    // sample `tlStart` into interleaved `outStereo` (size >= 2*numFrames),
    // overwriting it. Reads one pinned snapshot for the whole block.
    void renderBlock(std::int64_t tlStart, int numFrames,
                     float* outStereo) const noexcept;

    static void renderBlockFrom(const TimelineSnapshot& s,
                                std::int64_t tlStart, int numFrames,
                                float* outStereo) noexcept;

    // Same, with the mixer's per-track gains: track i uses mix[i]
    // (mixCount must cover every track in `s`).
    static void renderBlockFrom(const TimelineSnapshot& s,
                                std::int64_t tlStart, int numFrames,
                                float* outStereo,
                                const TrackMix* mix, int mixCount) noexcept;

    // Render ONE track's clips at unity gain (clip gain only -- no track
    // gain, pan, mute or solo) into the planar buffers outL/outR (each
    // size >= numFrames), overwriting them. Used by the per-channel mixer
    // path, which applies EQ, inserts, fader, pan and sends afterwards.
    static void renderTrackPlanar(const TrackSnap& tr,
                                  std::int64_t tlStart, int numFrames,
                                  float* outL, float* outR) noexcept;

    // Timeline position just past the end of the last clip on any track,
    // 0 if there are no clips (editing thread only).
    std::int64_t endSamples() const noexcept;

    // True if any track in tracks_ is solo-ed (editing thread only).
    bool anyTrackSoloed() const noexcept;

    // Retired snapshots a reader still has pinned (editing thread only).
    std::size_t retiredSnapshotCount() const noexcept { return cell_.retiredCount(); }

private:
    int                            sampleRate_;
    std::vector<Track>             tracks_;
    // The first channel at or after `from` with no track, held or not held.
    int nextFree(int from, bool held) const noexcept;

    std::vector<int>               heldChannels_;
    SnapshotCell<TimelineSnapshot> cell_;
};

} // namespace hem
