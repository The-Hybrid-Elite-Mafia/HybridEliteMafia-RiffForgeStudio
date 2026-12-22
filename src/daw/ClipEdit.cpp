#include "daw/ClipEdit.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace hem {

namespace {

ClipOnTimeline& clipIn(Timeline& tl, ClipRef r) {
    return tl.track(r.row).clips()[static_cast<std::size_t>(r.index)];
}

// Fades never reach past the clip, nor over each other.
void fitFades(ClipPlacement& pl) {
    const float len = static_cast<float>(pl.lengthSamples);
    pl.fadeInSamples  = std::clamp(pl.fadeInSamples, 0.0f, len);
    pl.fadeOutSamples = std::clamp(pl.fadeOutSamples, 0.0f, len - pl.fadeInSamples);
}

} // namespace

ClipRef findClip(const Timeline& tl, std::uint64_t id) noexcept {
    if (id == 0) return {};
    for (int r = 0; r < tl.numTracks(); ++r) {
        const auto& clips = tl.track(r).clips();
        for (std::size_t i = 0; i < clips.size(); ++i)
            if (clips[i].id == id) return {r, static_cast<int>(i)};
    }
    return {};
}

const ClipOnTimeline& clipAt(const Timeline& tl, ClipRef r) noexcept {
    return tl.track(r.row).clips()[static_cast<std::size_t>(r.index)];
}

double gridSamples(int grid, double bpm, int sampleRate, int beatsPerBar, int beatUnit) noexcept {
    const double quarter = sampleRate * 60.0 / std::max(1.0, bpm);
    switch (grid) {
        case 0:  return quarter * 4.0 / std::max(1, beatUnit) * std::max(1, beatsPerBar);
        case 1:  return quarter;
        case 2:  return quarter / 2.0;
        case 4:  return quarter / 3.0;
        default: return quarter / 4.0;
    }
}

std::int64_t snapToGrid(std::int64_t t, double step) noexcept {
    const double line = std::max(0.0, std::round(static_cast<double>(t) / step));
    return std::llround(line * step);
}

std::int64_t shortestClip(const Timeline& tl) noexcept { return tl.sampleRate() / 100; }

bool moveClip(Timeline& tl, std::uint64_t id, int toRow, std::int64_t newStart) {
    const ClipRef r = findClip(tl, id);
    if (!r || toRow < 0 || toRow >= tl.numTracks()) return false;
    newStart = std::max<std::int64_t>(0, newStart);
    auto& clip = clipIn(tl, r);
    if (toRow == r.row && clip.clip.placement().timelineStartSamples == newStart) return false;
    clip.clip.placement().timelineStartSamples = newStart;
    if (toRow != r.row) {
        ClipOnTimeline moving = std::move(clip);
        auto& from = tl.track(r.row).clips();
        from.erase(from.begin() + r.index);
        tl.track(toRow).clips().push_back(std::move(moving));
    }
    tl.rebuildSnapshot();
    return true;
}

bool trimClipStart(Timeline& tl, std::uint64_t id, std::int64_t newStart) {
    const ClipRef r = findClip(tl, id);
    if (!r) return false;
    auto& pl = clipIn(tl, r).clip.placement();
    const std::int64_t end = pl.timelineStartSamples + pl.lengthSamples;
    // Back to the first sample of the recording at most (a looped clip has
    // sound before that), and never before the start of the song.
    std::int64_t first = pl.looped ? 0 : pl.timelineStartSamples - pl.sourceOffsetSamples;
    first    = std::max<std::int64_t>(0, first);
    newStart = std::clamp(newStart, first, std::max(first, end - shortestClip(tl)));
    if (newStart == pl.timelineStartSamples) return false;
    pl.sourceOffsetSamples += newStart - pl.timelineStartSamples;
    pl.timelineStartSamples = newStart;
    pl.lengthSamples        = end - newStart;
    fitFades(pl);
    tl.rebuildSnapshot();
    return true;
}

bool trimClipEnd(Timeline& tl, std::uint64_t id, std::int64_t newEnd) {
    const ClipRef r = findClip(tl, id);
    if (!r) return false;
    auto& clip = clipIn(tl, r);
    auto& pl   = clip.clip.placement();
    std::int64_t length = newEnd - pl.timelineStartSamples;
    if (!pl.looped) length = std::min(length, clip.source->frames() - pl.sourceOffsetSamples);
    length = std::max(length, std::min(shortestClip(tl), pl.lengthSamples));
    if (length == pl.lengthSamples) return false;
    pl.lengthSamples = length;
    fitFades(pl);
    tl.rebuildSnapshot();
    return true;
}

std::uint64_t splitClip(Timeline& tl, std::uint64_t id, std::int64_t at) {
    const ClipRef r = findClip(tl, id);
    if (!r) return 0;
    auto& track = tl.track(r.row);
    const ClipOnTimeline whole = clipIn(tl, r);
    const auto& pl = whole.clip.placement();
    const std::int64_t left = at - pl.timelineStartSamples;
    const std::int64_t least = shortestClip(tl);
    if (left < least || pl.lengthSamples - left < least) return 0;

    // addClip() gives the new piece its number; then it moves next to the old.
    ClipPlacement right = pl;
    right.timelineStartSamples = at;
    right.sourceOffsetSamples += left;
    right.lengthSamples       -= left;
    right.fadeInSamples        = 0.0f;
    fitFades(right);
    track.addClip(whole.source, right, whole.clip.name());
    auto& clips = track.clips();
    clips.back().fit = whole.fit;
    std::rotate(clips.begin() + r.index + 1, clips.end() - 1, clips.end());

    auto& first = clips[static_cast<std::size_t>(r.index)].clip.placement();
    first.lengthSamples  = left;
    first.fadeOutSamples = 0.0f;
    fitFades(first);
    tl.rebuildSnapshot();
    return clips[static_cast<std::size_t>(r.index) + 1].id;
}

bool setClipFades(Timeline& tl, std::uint64_t id, double in, double out) {
    const ClipRef r = findClip(tl, id);
    if (!r) return false;
    auto& pl = clipIn(tl, r).clip.placement();
    ClipPlacement next = pl;
    next.fadeInSamples  = static_cast<float>(in);
    next.fadeOutSamples = static_cast<float>(out);
    fitFades(next);
    if (next.fadeInSamples == pl.fadeInSamples && next.fadeOutSamples == pl.fadeOutSamples) return false;
    pl = next;
    tl.rebuildSnapshot();
    return true;
}

bool removeClip(Timeline& tl, std::uint64_t id) {
    const ClipRef r = findClip(tl, id);
    if (!r) return false;
    auto& clips = tl.track(r.row).clips();
    clips.erase(clips.begin() + r.index);
    tl.rebuildSnapshot();
    return true;
}

bool renameTrack(Timeline& tl, int row, std::string name) {
    const auto from = name.find_first_not_of(" \t\r\n");
    if (row < 0 || row >= tl.numTracks() || from == std::string::npos) return false;
    name = name.substr(from, name.find_last_not_of(" \t\r\n") - from + 1);
    if (name == tl.track(row).name()) return false;
    tl.track(row).setName(std::move(name));
    return true;
}

} // namespace hem
