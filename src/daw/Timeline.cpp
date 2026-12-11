#include "daw/Timeline.hpp"
#include "dsp/Resampler.hpp"
#include "project/WavIo.hpp"
#include "project/AudioFileRead.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace hem {

void Track::addClip(std::shared_ptr<SourceBuffer> src, ClipPlacement place,
                    std::string name) {
    if (!src) return;
    ClipOnTimeline c;
    c.source = std::move(src);
    c.clip   = AudioClip(std::move(name), c.source->numChannels,
                         c.source->frames());
    c.clip.placement() = place;
    clips_.push_back(std::move(c));
}

Timeline::Timeline(int sampleRate) : sampleRate_(sampleRate) {
    rebuildSnapshot();
}

int Timeline::addTrack(std::string name) {
    if (numTracks() >= kMaxTracks) return -1;
    tracks_.emplace_back(std::move(name));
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
    fresh->tracks.reserve(tracks_.size());
    for (const auto& tr : tracks_) {
        TrackSnap ts;
        ts.gain  = tr.gain();
        ts.pan   = tr.pan();
        ts.mute  = tr.mute();
        ts.solo  = tr.solo();
        ts.clips = tr.clips();
        fresh->anySolo = fresh->anySolo || ts.solo;
        fresh->tracks.push_back(std::move(ts));
    }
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
            const float cg = cot.clip.gainAt(t);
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
        panGains(tr.pan, tr.gain, m.l0, m.r0);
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
            const float cg = cot.clip.gainAt(t);
            const auto  oi = static_cast<std::size_t>(t - tlStart);
            outL[oi] += sL * cg;
            outR[oi] += sR * cg;
        }
    }
}

} // namespace hem
