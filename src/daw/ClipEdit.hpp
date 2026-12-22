#pragma once

// Edits to the clips and tracks of a song. Every one is non-destructive: it
// changes where a clip sits and which part of its recording it plays, never
// the recording. They act at once, also while the song plays, and return
// false (changing nothing) when there is nothing to do.
//
// Editing thread (UI) only. Undo sits on top of this: see ui/SongHistory.hpp.

#include "daw/Timeline.hpp"

#include <cstdint>
#include <string>

namespace hem {

struct ClipRef {
    int row   = -1;    // track
    int index = -1;    // in that track's list of clips
    explicit operator bool() const noexcept { return row >= 0; }
};
ClipRef               findClip(const Timeline& tl, std::uint64_t id) noexcept;
const ClipOnTimeline& clipAt(const Timeline& tl, ClipRef r) noexcept;

// Length of one grid step in samples. `grid` as in the GRID readout:
// 0 bar, 1 = 1/4, 2 = 1/8, 3 = 1/16, 4 = 1/8 triplet.
double       gridSamples(int grid, double bpm, int sampleRate, int beatsPerBar, int beatUnit) noexcept;
// The grid line nearest to `t`, never before the start of the song.
std::int64_t snapToGrid(std::int64_t t, double step) noexcept;

// The shortest clip an edit leaves behind: 10 ms.
std::int64_t shortestClip(const Timeline& tl) noexcept;

bool moveClip(Timeline& tl, std::uint64_t id, int toRow, std::int64_t newStart);
// Drag an edge. It stops at the end of the recording and 10 ms short of the
// other edge; fades shrink to fit.
bool trimClipStart(Timeline& tl, std::uint64_t id, std::int64_t newStart);
bool trimClipEnd(Timeline& tl, std::uint64_t id, std::int64_t newEnd);
// Cut in two at song sample `at`. Returns the id of the right-hand piece, 0
// if `at` is not inside the clip. Played back, the two sound like the one.
std::uint64_t splitClip(Timeline& tl, std::uint64_t id, std::int64_t at);
// Fade lengths in samples; together at most as long as the clip.
bool setClipFades(Timeline& tl, std::uint64_t id, double in, double out);
bool removeClip(Timeline& tl, std::uint64_t id);
// Blank or unchanged names are refused.
bool renameTrack(Timeline& tl, int row, std::string name);

} // namespace hem
