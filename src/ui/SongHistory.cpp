#include "ui/SongHistory.hpp"

#include "daw/ClipEdit.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace hem::ui {

namespace {

constexpr double kRingOutSeconds = 0.12;   // a deleted track's plugins may ring this long
constexpr double kMuteSeconds    = 0.05;   // then the channel is muted this long before it is cleared

bool samePlace(const hem::ClipPlacement& a, const hem::ClipPlacement& b) noexcept {
    return a.timelineStartSamples == b.timelineStartSamples && a.lengthSamples == b.lengthSamples &&
           a.sourceOffsetSamples == b.sourceOffsetSamples && a.gainLinear == b.gainLinear &&
           a.fadeInSamples == b.fadeInSamples && a.fadeOutSamples == b.fadeOutSamples && a.looped == b.looped;
}
bool sameTrack(const hem::Track& a, const hem::Track& b) {
    return a.id() == b.id() && a.name() == b.name() && a.gain() == b.gain() && a.pan() == b.pan() &&
           a.mute() == b.mute() && a.solo() == b.solo() &&
           std::equal(a.clips().begin(), a.clips().end(), b.clips().begin(), b.clips().end(),
                      [](const auto& x, const auto& y) {
                          return x.id == y.id && x.source == y.source && samePlace(x.clip.placement(), y.clip.placement());
                      });
}
bool sameNotes(const std::vector<hem::midi::Note>& a, const std::vector<hem::midi::Note>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
        return x.startTick == y.startTick && x.lengthTicks == y.lengthTicks && x.pitch == y.pitch &&
               x.velocity == y.velocity && x.channel == y.channel;
    });
}

const hem::Track* trackWith(const std::vector<hem::Track>& tracks, std::uint64_t id) {
    const auto it = std::find_if(tracks.begin(), tracks.end(), [id](const auto& t) { return t.id() == id; });
    return it == tracks.end() ? nullptr : &*it;
}
int rowWith(const std::vector<hem::Track>& tracks, std::uint64_t id) {
    const auto* t = trackWith(tracks, id);
    return t ? static_cast<int>(t - tracks.data()) : -1;
}

} // namespace

SongHistory::Step SongHistory::takeStep(const EngineGlue& glue, const ParamBus& bus) {
    return {glue.timeline().tracks(), glue.pianoRoll(), bus.get(ParamId::SessionSnap) >= 0.5f};
}

bool SongHistory::unchanged(const Step& s, const EngineGlue& glue, const ParamBus& bus) {
    const auto& tracks = glue.timeline().tracks();
    return s.snap == (bus.get(ParamId::SessionSnap) >= 0.5f) && sameNotes(s.notes, glue.pianoRoll()) &&
           std::equal(tracks.begin(), tracks.end(), s.tracks.begin(), s.tracks.end(), sameTrack);
}

// What turned `before` into `after`, in the words of the person who did it.
std::string SongHistory::describe(const Step& before, const Step& after) {
    for (const auto& t : before.tracks)
        if (!trackWith(after.tracks, t.id())) return "delete track '" + t.name() + "'";
    std::string added;
    int count = 0;
    for (const auto& t : after.tracks)
        if (!trackWith(before.tracks, t.id())) { added = t.name(); ++count; }
    if (count > 1) return "add " + std::to_string(count) + " tracks";
    if (count == 1) return "add track '" + added + "'";
    if (before.snap != after.snap) return after.snap ? "SNAP on" : "SNAP off";

    std::map<std::uint64_t, std::pair<const hem::Track*, hem::ClipPlacement>> was;
    for (const auto& t : before.tracks) {
        if (const auto* now = trackWith(after.tracks, t.id()); now->name() != t.name())
            return "rename '" + t.name() + "' to '" + now->name() + "'";
        for (const auto& c : t.clips()) was[c.id] = {&t, c.clip.placement()};
    }
    std::string clipOn, change;
    bool trimmed = false;
    for (const auto& t : after.tracks)
        for (const auto& c : t.clips()) {
            const auto it = was.find(c.id);
            if (it == was.end()) { clipOn = t.name(); continue; }
            const auto& a = it->second.second;
            const auto& b = c.clip.placement();
            if (it->second.first->id() != t.id()) {
                change = "move clip to '" + t.name() + "'";
            } else if (a.lengthSamples != b.lengthSamples) {
                change  = "trim clip on '" + t.name() + "'";
                trimmed = true;
            } else if (a.timelineStartSamples != b.timelineStartSamples) {
                change = "move clip on '" + t.name() + "'";
            } else if (a.fadeInSamples != b.fadeInSamples || a.fadeOutSamples != b.fadeOutSamples) {
                change = "fade clip on '" + t.name() + "'";
            }
            was.erase(it);
        }
    // A split shortens one clip and adds another.
    if (!clipOn.empty()) return (trimmed ? "split clip on '" : "add clip on '") + clipOn + "'";
    if (!was.empty())    return "delete clip on '" + was.begin()->second.first->name() + "'";
    if (!change.empty()) return change;
    if (!sameNotes(before.notes, after.notes)) return "piano roll notes";
    return "edit";
}

void SongHistory::capture(EngineGlue& glue, ParamBus& bus) {
    if (dragging_) return;
    if (!started_) { now_ = takeStep(glue, bus); started_ = true; return; }
    if (unchanged(now_, glue, bus)) return;
    undo_.push_back(std::exchange(now_, takeStep(glue, bus)));
    if (undo_.size() > kMaxSteps) undo_.erase(undo_.begin());
    redo_.clear();
    dropUnusedShelves();
}

void SongHistory::absorb(EngineGlue& glue, ParamBus& bus) {
    if (started_ && !dragging_ && !unchanged(now_, glue, bus)) now_ = takeStep(glue, bus);
}

// A take belongs to its armed track, which must be there when the take ends.
bool SongHistory::recording(const EngineGlue& glue) noexcept {
    return glue.transport().state() == hem::Transport::State::Recording;
}

std::string SongHistory::undo(EngineGlue& glue, ParamBus& bus) {
    if (dragging_) return {};
    if (recording(glue)) return "[UNDO] Not while recording. Press STOP first.";
    capture(glue, bus);
    if (undo_.empty()) return "[UNDO] Nothing to undo.";
    Step to = std::move(undo_.back());
    undo_.pop_back();
    const std::string what = describe(to, now_);
    redo_.push_back(std::move(now_));
    apply(glue, bus, to);
    now_ = takeStep(glue, bus);
    return "[UNDO] Undid: " + what + ".";
}

std::string SongHistory::redo(EngineGlue& glue, ParamBus& bus) {
    if (dragging_) return {};
    if (recording(glue)) return "[REDO] Not while recording. Press STOP first.";
    capture(glue, bus);
    if (redo_.empty()) return "[REDO] Nothing to redo.";
    Step to = std::move(redo_.back());
    redo_.pop_back();
    const std::string what = describe(now_, to);
    undo_.push_back(std::move(now_));
    apply(glue, bus, to);
    now_ = takeStep(glue, bus);
    return "[REDO] Did again: " + what + ".";
}

bool SongHistory::deleteTrack(EngineGlue& glue, ParamBus& bus, int row) {
    if (dragging_ || recording(glue) || row < 0 || row >= glue.timeline().numTracks()) return false;
    capture(glue, bus);
    auto tracks = glue.timeline().tracks();
    tracks.erase(tracks.begin() + row);
    applyTracks(glue, bus, std::move(tracks));
    capture(glue, bus);
    return true;
}

void SongHistory::reset(EngineGlue& glue, ParamBus& bus) {
    dragging_ = false;
    finishClosing(glue, bus);
    undo_.clear();
    redo_.clear();
    shelf_.clear();
    glue.publishRows(bus);
    now_     = takeStep(glue, bus);
    started_ = true;
}

void SongHistory::apply(EngineGlue& glue, ParamBus& bus, const Step& s) {
    bus.set(ParamId::SessionSnap, s.snap ? 1.0f : 0.0f);
    if (!sameNotes(s.notes, glue.pianoRoll())) glue.setPianoRoll(s.notes);
    applyTracks(glue, bus, s.tracks);
}

void SongHistory::applyTracks(EngineGlue& glue, ParamBus& bus, std::vector<hem::Track> tracks) {
    auto& tl = glue.timeline();
    const std::vector<hem::Track> old = tl.tracks();
    const int  selRow = static_cast<int>(std::lround(bus.get(ParamId::Session_SelectedTrack)));
    const auto selId  = selRow >= 0 && selRow < static_cast<int>(old.size()) ? old[static_cast<std::size_t>(selRow)].id() : 0;
    int select = -1;

    // Tracks that go: the channel rings out before it is cleared.
    for (const auto& t : old) {
        if (trackWith(tracks, t.id())) continue;
        closing_.push_back({t.id(), t.channel(), glue.framesRendered(), std::chrono::steady_clock::now(), false});
        tl.holdChannel(t.channel(), true);
        if (t.channel() < kMixerChannels) glue.setChannelClosing(t.channel(), EngineGlue::Closing::Leaving);
    }
    // Tracks that stay keep the channel they have now.
    std::vector<int> used;
    for (auto& t : tracks)
        if (const auto* now = trackWith(old, t.id())) {
            t.setChannel(now->channel());
            used.push_back(t.channel());
        }
    // Tracks that come back: to their own channel if it is still theirs or free.
    for (std::size_t row = 0; row < tracks.size(); ++row) {
        auto& t = tracks[row];
        if (trackWith(old, t.id())) continue;
        select = rowWith(tracks, t.id());
        const auto c = std::find_if(closing_.begin(), closing_.end(), [&](const Closing& x) { return x.track == t.id(); });
        if (c != closing_.end()) {
            t.setChannel(c->channel);
            tl.holdChannel(c->channel, false);
            if (c->channel < kMixerChannels) glue.setChannelClosing(c->channel, EngineGlue::Closing::No);
            closing_.erase(c);
        } else {
            const auto free = [&](int ch) {
                return !tl.channelHeld(ch) && std::find(used.begin(), used.end(), ch) == used.end();
            };
            int ch = t.channel();
            for (int k = 0; !free(ch); ++k) ch = k;
            // More than 32 tracks: a track that moved up into the mixer while
            // this one was gone, and now moves out again, hands its channel over.
            if (ch >= kMixerChannels && row < static_cast<std::size_t>(kMixerChannels))
                for (std::size_t r = tracks.size() - 1; r >= static_cast<std::size_t>(kMixerChannels); --r)
                    if (auto& out = tracks[r]; trackWith(old, out.id()) && out.channel() < kMixerChannels) {
                        shelve(glue, bus, {out.id(), out.channel(), 0, {}, true});
                        used.push_back(ch);
                        ch = out.channel();
                        out.setChannel(used.back());
                        break;
                    }
            t.setChannel(ch);
            unshelve(glue, bus, t.id(), ch);   // knobs and plugins first, so the first sound already has them
        }
        used.push_back(t.channel());
    }
    const int last = static_cast<int>(tracks.size()) - 1;
    if (select < 0) select = selId != 0 ? rowWith(tracks, selId) : selRow;
    if (select < 0) select = std::clamp(selRow, 0, std::max(0, last));
    tl.setTracks(std::move(tracks));
    glue.publishRows(bus);
    bus.set(ParamId::Session_SelectedTrack, static_cast<float>(std::min(select, kMixerChannels - 1)));
}

// Put a deleted track's knobs and plugins aside and leave the channel as new.
void SongHistory::shelve(EngineGlue& glue, ParamBus& bus, const Closing& c) {
    if (c.channel < kMixerChannels) {
        Shelved& s = shelf_[c.track];
        for (std::size_t f = 0; f < s.knobs.size(); ++f) {
            const ParamId p = mixerParam(c.channel, static_cast<MixerField>(f));
            s.knobs[f] = bus.get(p);
            bus.set(p, paramSpec(p).def);
        }
        s.rack = glue.channelInserts(c.channel).take();
        glue.setChannelClosing(c.channel, EngineGlue::Closing::No);
    }
    glue.timeline().holdChannel(c.channel, false);
}

// Put a track's knobs and plugins on its mixer channel, if any were kept.
void SongHistory::unshelve(EngineGlue& glue, ParamBus& bus, std::uint64_t track, int channel) {
    const auto shelf = shelf_.find(track);
    if (shelf == shelf_.end() || channel >= kMixerChannels) return;
    for (std::size_t f = 0; f < shelf->second.knobs.size(); ++f)
        bus.set(mixerParam(channel, static_cast<MixerField>(f)), shelf->second.knobs[f]);
    glue.channelInserts(channel).put(shelf->second.rack);
    shelf_.erase(shelf);
    glue.pullParams(bus);
}

void SongHistory::finishClosing(EngineGlue& glue, ParamBus& bus) {
    for (const auto& c : std::exchange(closing_, {})) shelve(glue, bus, c);
    glue.pullParams(bus);
    dropUnusedShelves();
}

void SongHistory::update(EngineGlue& glue, ParamBus& bus) {
    const auto wall = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < closing_.size();) {
        auto& c = closing_[i];
        // By audio time; by the clock when no sound card is running.
        const double need  = c.silent ? kMuteSeconds : kRingOutSeconds;
        const double audio = static_cast<double>(glue.framesRendered() - c.framesAt) / glue.sampleRate();
        const double clock = std::chrono::duration<double>(wall - c.at).count();
        if (audio < need && clock < 4.0 * need) { ++i; continue; }
        if (!c.silent) {
            c.silent   = true;
            c.framesAt = glue.framesRendered();
            c.at       = wall;
            if (c.channel < kMixerChannels) glue.setChannelClosing(c.channel, EngineGlue::Closing::Silent);
            ++i;
            continue;
        }
        const Closing gone = c;
        closing_.erase(closing_.begin() + static_cast<std::ptrdiff_t>(i));
        shelve(glue, bus, gone);
        glue.pullParams(bus);
        dropUnusedShelves();
    }
    // More than 32 tracks: one that moved up into the mixer's rows gets one
    // of its channels as soon as one is free.
    auto& tl = glue.timeline();
    for (int r = 0; closing_.empty() && r < std::min(tl.numTracks(), kMixerChannels); ++r) {
        if (tl.track(r).channel() < kMixerChannels) continue;
        const int ch = tl.nextChannel();
        if (ch >= kMixerChannels) break;
        unshelve(glue, bus, tl.track(r).id(), ch);
        tl.track(r).setChannel(ch);
        tl.rebuildSnapshot();
    }
    glue.publishRows(bus);
    capture(glue, bus);
}

void SongHistory::dropUnusedShelves() {
    std::erase_if(shelf_, [this](const auto& s) {
        const auto has = [&](const Step& st) { return trackWith(st.tracks, s.first) != nullptr; };
        return !has(now_) && !std::any_of(undo_.begin(), undo_.end(), has) && !std::any_of(redo_.begin(), redo_.end(), has);
    });
}

} // namespace hem::ui
