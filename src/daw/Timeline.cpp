#include "daw/Timeline.hpp"
#include "dsp/Resampler.hpp"
#include "project/WavIo.hpp"
#include "project/AudioFileRead.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>

namespace hem {

namespace {

// Numbers for tracks, clips and clip line-ups: never handed out twice, so a
// copy of a song can always be told apart from what it was copied from.
std::uint64_t freshId() noexcept {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

bool samePlacement(const ClipPlacement& a, const ClipPlacement& b) noexcept {
    return a.timelineStartSamples == b.timelineStartSamples && a.lengthSamples == b.lengthSamples &&
           a.sourceOffsetSamples == b.sourceOffsetSamples && a.gainLinear == b.gainLinear &&
           a.fadeInSamples == b.fadeInSamples && a.fadeOutSamples == b.fadeOutSamples && a.looped == b.looped;
}
bool sameClips(const std::vector<ClipOnTimeline>& a, const std::vector<ClipOnTimeline>& b) noexcept {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
        return x.source == y.source && x.softIn == y.softIn && x.softOut == y.softOut &&
               samePlacement(x.clip.placement(), y.clip.placement());
    });
}

// The ramps for edges that cut into a sound. The start of a recording and its
// end stay as they are, and so do the two sides of a split: there the sound
// runs straight on.
void markSoftEdges(std::vector<ClipOnTimeline>& clips, int sampleRate) {
    const int in = sampleRate / 500, out = sampleRate / 200;   // 2 ms, 5 ms
    const auto runsOn = [&](const ClipOnTimeline& left, const ClipOnTimeline& right) {
        const auto& a = left.clip.placement();
        const auto& b = right.clip.placement();
        return left.source == right.source && !a.looped && !b.looped &&
               a.timelineStartSamples + a.lengthSamples == b.timelineStartSamples &&
               a.sourceOffsetSamples + a.lengthSamples == b.sourceOffsetSamples &&
               a.gainLinear == b.gainLinear && a.fadeOutSamples <= 0.0f && b.fadeInSamples <= 0.0f;
    };
    for (auto& c : clips) {
        c.softIn = c.softOut = 0;
        const auto& pl = c.clip.placement();
        if (!c.source || pl.looped || pl.lengthSamples <= 0) continue;
        const bool cutIn  = pl.sourceOffsetSamples > 0;
        const bool cutOut = pl.sourceOffsetSamples + pl.lengthSamples < c.source->frames();
        if (cutIn && std::none_of(clips.begin(), clips.end(), [&](const auto& o) { return runsOn(o, c); }))
            c.softIn = static_cast<int>(std::min<std::int64_t>(in, pl.lengthSamples / 2));
        if (cutOut && std::none_of(clips.begin(), clips.end(), [&](const auto& o) { return runsOn(c, o); }))
            c.softOut = static_cast<int>(std::min<std::int64_t>(out, pl.lengthSamples / 2));
    }
}

// Level of a soft edge at frame `rel` of `len`.
float softGain(const ClipOnTimeline& c, std::int64_t rel, std::int64_t len) noexcept {
    const auto ramp = [](std::int64_t i, int n) {
        const float s = std::sin(1.57079632679f * (static_cast<float>(i) + 0.5f) / static_cast<float>(n));
        return s * s;
    };
    float g = 1.0f;
    if (rel < c.softIn)        g *= ramp(rel, c.softIn);
    if (len - 1 - rel < c.softOut) g *= ramp(len - 1 - rel, c.softOut);
    return g;
}

} // namespace

void Track::addClip(std::shared_ptr<SourceBuffer> src, ClipPlacement place,
                    std::string name) {
    if (!src) return;
    ClipOnTimeline c;
    c.source = std::move(src);
    c.clip   = AudioClip(std::move(name), c.source->numChannels,
                         c.source->frames());
    c.clip.placement() = place;
    c.id = freshId();
    clips_.push_back(std::move(c));
}

Timeline::Timeline(int sampleRate) : sampleRate_(sampleRate) {
    rebuildSnapshot();
}

int Timeline::addTrack(std::string name) {
    if (numTracks() >= kMaxTracks) return -1;
    const int channel = nextChannel();
    tracks_.emplace_back(std::move(name));
    tracks_.back().id_      = freshId();
    tracks_.back().channel_ = channel;
    rebuildSnapshot();
    return static_cast<int>(tracks_.size()) - 1;
}

bool Timeline::importWav(int trackIdx, const std::string& wavPath,
                         std::int64_t startSample, float clipGain) {
    if (trackIdx < 0 || trackIdx >= numTracks()) return false;
    auto buf = hem::project::readAudioFile(wavPath);
    if (buf.numFrames() == 0) return false;

    auto src = std::make_shared<SourceBuffer>();
    src->sampleRate  = sampleRate_;
    src->numChannels = buf.numChannels;
    src->channels    = hem::dsp::resampleChannels(std::move(buf.channels), buf.sampleRate, sampleRate_);

    ClipPlacement place;
    place.timelineStartSamples = startSample;
    place.lengthSamples        = src->frames();
    place.sourceOffsetSamples  = 0;
    place.gainLinear           = clipGain;

    return addClipToTrack(trackIdx, std::move(src), place,
                          wavPath.substr(wavPath.find_last_of("/\\") + 1));
}

bool Timeline::addClipToTrack(int trackIdx, std::shared_ptr<SourceBuffer> src,
                              ClipPlacement place, std::string name) {
    if (trackIdx < 0 || trackIdx >= numTracks() || !src) return false;
    tracks_[static_cast<std::size_t>(trackIdx)].addClip(std::move(src), place,
                                                       std::move(name));
    rebuildSnapshot();
    return true;
}

void Timeline::clear() {
    tracks_.clear();
    rebuildSnapshot();
}

void Timeline::setTracks(std::vector<Track> tracks) {
    tracks_ = std::move(tracks);
    rebuildSnapshot();
}

bool Timeline::removeTrack(int idx) {
    if (idx < 0 || idx >= numTracks()) return false;
    tracks_.erase(tracks_.begin() + idx);
    rebuildSnapshot();
    return true;
}

int Timeline::nextFree(int from, bool held) const noexcept {
    while (rowOfChannel(from) >= 0 || (from < kMaxTracks && channelHeld(from) != held)) ++from;
    return from;
}

void Timeline::channelOrder(std::span<int> rows) const noexcept {
    std::size_t n = 0;
    for (; n < rows.size() && n < tracks_.size(); ++n) rows[n] = tracks_[n].channel();
    // Rows without a track: the free channels in order, held ones last.
    for (const bool held : {false, true})
        for (int c = nextFree(0, held); n < rows.size() && c < kMaxTracks; c = nextFree(c + 1, held))
            rows[n++] = c;
    for (int c = kMaxTracks; n < rows.size(); ++c) rows[n++] = c;
}

int Timeline::nextChannel() const noexcept {
    const int c = nextFree(0, false);
    return c < kMaxTracks ? c : nextFree(0, true);
}

int Timeline::rowOfChannel(int channel) const noexcept {
    for (int r = 0; r < numTracks(); ++r)
        if (tracks_[static_cast<std::size_t>(r)].channel() == channel) return r;
    return -1;
}

bool Timeline::channelHeld(int channel) const noexcept {
    return std::find(heldChannels_.begin(), heldChannels_.end(), channel) != heldChannels_.end();
}

void Timeline::holdChannel(int channel, bool hold) noexcept {
    std::erase(heldChannels_, channel);
    if (hold) heldChannels_.push_back(channel);
}

void Timeline::assignTracksFrom(const Timeline& other) {
    tracks_ = other.tracks_;
    rebuildSnapshot();
}

std::int64_t Timeline::endSamples() const noexcept {
    std::int64_t end = 0;
    for (const auto& t : tracks_)
        for (const auto& c : t.clips()) {
            const auto& pl = c.clip.placement();
            if (pl.lengthSamples > 0)
                end = std::max(end, pl.timelineStartSamples + pl.lengthSamples);
        }
    return end;
}

bool Timeline::anyTrackSoloed() const noexcept {
    for (const auto& t : tracks_) if (t.solo()) return true;
    return false;
}

void Timeline::rebuildSnapshot() {
    auto fresh        = std::make_unique<TimelineSnapshot>();
    fresh->sampleRate = sampleRate_;
    int channels = 0;
    for (const auto& tr : tracks_) channels = std::max(channels, tr.channel() + 1);
    fresh->tracks.resize(static_cast<std::size_t>(channels));
    SnapshotPin before = cell_.pin();
    for (const auto& tr : tracks_) {
        const auto k = static_cast<std::size_t>(tr.channel());
        TrackSnap& ts = fresh->tracks[k];
        ts.used  = true;
        ts.gain  = tr.gain();
        ts.pan   = tr.pan();
        ts.mute  = tr.mute();
        ts.solo  = tr.solo();
        ts.clips = tr.clips();
        markSoftEdges(ts.clips, sampleRate_);
        const bool same = k < before->tracks.size() && before->tracks[k].used &&
                          sameClips(before->tracks[k].clips, ts.clips);
        ts.clipsId = same ? before->tracks[k].clipsId : freshId();
        fresh->anySolo = fresh->anySolo || ts.solo;
    }
    before = {};   // let go, or it could not be freed below
    cell_.publish(std::move(fresh));
}

void Timeline::renderBlock(std::int64_t tlStart, int numFrames,
                           float* outStereo) const noexcept {
    const SnapshotPin snap = cell_.pin();
    renderBlockFrom(*snap, tlStart, numFrames, outStereo);
}

namespace {

// Add one track's clips into outStereo with gains ramping linearly from
// (l0, r0) at frame 0 to (l1, r1) at frame numFrames.
void mixTrack(const TrackSnap& tr, std::int64_t tlStart, int numFrames,
              float* outStereo, const TrackMix& m) noexcept {
    const float invN = 1.0f / static_cast<float>(numFrames);
    const float dL = (m.l1 - m.l0) * invN;
    const float dR = (m.r1 - m.r0) * invN;

    for (const auto& cot : tr.clips) {
        const auto& pl   = cot.clip.placement();
        const auto  src  = cot.source.get();
        if (!src || src->channels.empty())    continue;
        if (pl.lengthSamples <= 0)            continue;

        const std::int64_t clipEnd = pl.timelineStartSamples + pl.lengthSamples;
        const std::int64_t blockEnd= tlStart + numFrames;
        if (clipEnd <= tlStart || pl.timelineStartSamples >= blockEnd)
            continue;

        const std::int64_t beg = std::max(tlStart, pl.timelineStartSamples);
        const std::int64_t end = std::min(blockEnd, clipEnd);
        const int srcCh        = src->numChannels;

        for (std::int64_t t = beg; t < end; ++t) {
            const std::int64_t srcIdx = cot.clip.timelineToSource(t);
            if (srcIdx < 0 || srcIdx >= src->frames()) continue;

            float sL, sR;
            if (srcCh >= 2) {
                sL = src->channels[0][static_cast<std::size_t>(srcIdx)];
                sR = src->channels[1][static_cast<std::size_t>(srcIdx)];
            } else {
                sL = sR = src->channels[0][static_cast<std::size_t>(srcIdx)];
            }
            float cg = cot.clip.gainAt(t);
            if (cot.softIn > 0 || cot.softOut > 0)
                cg *= softGain(cot, t - pl.timelineStartSamples, pl.lengthSamples);
            const int   oi = static_cast<int>(t - tlStart);
            const float fi = static_cast<float>(oi);
            const float gL = (m.l0 == m.l1) ? m.l0 : m.l0 + dL * fi;
            const float gR = (m.r0 == m.r1) ? m.r0 : m.r0 + dR * fi;
            outStereo[2 * oi    ] += sL * cg * gL;
            outStereo[2 * oi + 1] += sR * cg * gR;
        }
    }
}

} // namespace

void Timeline::renderBlockFrom(const TimelineSnapshot& s,
                               std::int64_t tlStart, int numFrames,
                               float* outStereo) noexcept {
    if (!outStereo || numFrames <= 0) return;
    std::fill(outStereo, outStereo + 2 * numFrames, 0.0f);
    const bool soloing = s.anySolo;

    for (const auto& tr : s.tracks) {
        if (tr.mute)             continue;
        if (soloing && !tr.solo) continue;
        TrackMix m;
        trackPanGains(tr.pan, tr.gain, m.l0, m.r0);
        m.l1 = m.l0;
        m.r1 = m.r0;
        mixTrack(tr, tlStart, numFrames, outStereo, m);
    }
}

void Timeline::renderBlockFrom(const TimelineSnapshot& s,
                               std::int64_t tlStart, int numFrames,
                               float* outStereo,
                               const TrackMix* mix, int mixCount) noexcept {
    if (!outStereo || numFrames <= 0) return;
    std::fill(outStereo, outStereo + 2 * numFrames, 0.0f);
    const int n = std::min(static_cast<int>(s.tracks.size()), mixCount);
    for (int i = 0; i < n; ++i) {
        const TrackMix& m = mix[i];
        if (m.l0 == 0.0f && m.r0 == 0.0f && m.l1 == 0.0f && m.r1 == 0.0f) continue;
        mixTrack(s.tracks[static_cast<std::size_t>(i)], tlStart, numFrames, outStereo, m);
    }
}

void Timeline::renderTrackPlanar(const TrackSnap& tr,
                                 std::int64_t tlStart, int numFrames,
                                 float* outL, float* outR) noexcept {
    if (!outL || !outR || numFrames <= 0) return;
    const auto nf = static_cast<std::size_t>(numFrames);
    std::fill(outL, outL + nf, 0.0f);
    std::fill(outR, outR + nf, 0.0f);

    for (const auto& cot : tr.clips) {
        const auto& pl  = cot.clip.placement();
        const auto  src = cot.source.get();
        if (!src || src->channels.empty()) continue;
        if (pl.lengthSamples <= 0)         continue;

        const std::int64_t clipEnd  = pl.timelineStartSamples + pl.lengthSamples;
        const std::int64_t blockEnd = tlStart + numFrames;
        if (clipEnd <= tlStart || pl.timelineStartSamples >= blockEnd)
            continue;

        const std::int64_t beg = std::max(tlStart, pl.timelineStartSamples);
        const std::int64_t end = std::min(blockEnd, clipEnd);
        const int srcCh        = src->numChannels;

        for (std::int64_t t = beg; t < end; ++t) {
            const std::int64_t srcIdx = cot.clip.timelineToSource(t);
            if (srcIdx < 0 || srcIdx >= src->frames()) continue;

            float sL, sR;
            if (srcCh >= 2) {
                sL = src->channels[0][static_cast<std::size_t>(srcIdx)];
                sR = src->channels[1][static_cast<std::size_t>(srcIdx)];
            } else {
                sL = sR = src->channels[0][static_cast<std::size_t>(srcIdx)];
            }
            float cg = cot.clip.gainAt(t);
            if (cot.softIn > 0 || cot.softOut > 0)
                cg *= softGain(cot, t - pl.timelineStartSamples, pl.lengthSamples);
            const auto  oi = static_cast<std::size_t>(t - tlStart);
            outL[oi] += sL * cg;
            outR[oi] += sR * cg;
        }
    }
}

} // namespace hem
