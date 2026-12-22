#include "daw/ClipEdit.hpp"
namespace hem {
ClipRef findClip(const Timeline&, std::uint64_t) noexcept { return {}; }
const ClipOnTimeline& clipAt(const Timeline& tl, ClipRef r) noexcept { return tl.track(r.row).clips()[static_cast<std::size_t>(r.index)]; }
double gridSamples(int, double, int, int, int) noexcept { return 1.0; }
std::int64_t snapToGrid(std::int64_t t, double) noexcept { return t; }
std::int64_t shortestClip(const Timeline&) noexcept { return 1; }
bool moveClip(Timeline&, std::uint64_t, int, std::int64_t) { return false; }
bool trimClipStart(Timeline&, std::uint64_t, std::int64_t) { return false; }
bool trimClipEnd(Timeline&, std::uint64_t, std::int64_t) { return false; }
std::uint64_t splitClip(Timeline&, std::uint64_t, std::int64_t) { return 0; }
bool setClipFades(Timeline&, std::uint64_t, double, double) { return false; }
bool removeClip(Timeline&, std::uint64_t) { return false; }
bool renameTrack(Timeline&, int, std::string) { return false; }
}
