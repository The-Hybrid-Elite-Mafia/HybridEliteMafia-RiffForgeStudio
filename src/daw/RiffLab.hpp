#pragma once

#include "daw/Timeline.hpp"
#include "dsp/RiffRepair.hpp"

#include <future>
#include <memory>
#include <string>
#include <vector>

namespace hem {

// Live Surgical Riff Repair on track 1 (timeline track 0, first clip).
//
// The Riff Lab knobs (quantize, swing, speed, tune, key snap, correction,
// fine tune, formant lock, transient sensitivity) re-render the riff in
// the background and swap the result onto the timeline, so what plays is
// the repaired riff. The original audio is kept: with every knob back at
// neutral (quantize 0, speed 1, tune 0, fine 0, no key correction) the
// original clip comes straight back, bit for bit.
//
// Trims, splits, fades and moves of the riff stay: they are carried over
// between the original and each repair, whose lengths can differ. A clip of
// the riff that is moved to another track leaves the Riff Lab and keeps the
// sound it had.
//
// The repaired riff is mono (the riff's channels mixed, then repaired once,
// so both sides stay locked together), played on every channel.
//
// Threading: UI thread only. The repair itself runs on a worker thread;
// update() starts it and later installs its result. The audio thread only
// ever sees finished timeline snapshots.
class RiffLab {
public:
    RiffLab() = default;
    RiffLab(const RiffLab&)            = delete;
    RiffLab& operator=(const RiffLab&) = delete;
    ~RiffLab();

    // True when these settings leave the riff untouched.
    static bool isNeutral(const hem::dsp::RiffRepairParams& p) noexcept;

    // Call every UI frame. Starts a re-render when the settings (or the
    // riff on track 1) changed, installs a finished render, restores the
    // original when the settings go neutral. Returns a status line when
    // something visible happened, else "".
    std::string update(Timeline& tl, const hem::dsp::RiffRepairParams& p, double bpm);

    // A re-render is running or waiting to start.
    bool busy() const noexcept { return job_.valid() || pendingRestart_; }

    // Block until no render is running, calling update() as the UI would
    // (tests and offline tools only).
    void settle(Timeline& tl, const hem::dsp::RiffRepairParams& p, double bpm);

    // The clip as it belongs in a project file. The knobs are saved too and
    // repair the riff again on OPEN, so a clip of the riff on track `row`
    // is saved with its original sound.
    ClipOnTimeline asSaved(const ClipOnTimeline& clip, int row) const;

    // Forget the riff (NEW project): the next update() starts fresh.
    void reset();

private:
    struct Result {
        std::shared_ptr<SourceBuffer> buffer;
        hem::dsp::RiffRepairParams    params;
        std::shared_ptr<SourceBuffer> from;     // the original it was made from
    };
    static Result render(std::shared_ptr<SourceBuffer> original,
                         hem::dsp::RiffRepairParams p, double bpm, int sampleRate);
    // Every clip of the riff on track 1 plays shown_.
    void putShown(Timeline& tl) const;
    static bool sameParams(const hem::dsp::RiffRepairParams& a,
                           const hem::dsp::RiffRepairParams& b) noexcept;

    std::shared_ptr<SourceBuffer> original_;   // the riff as it was recorded/imported
    std::shared_ptr<SourceBuffer> shown_;      // what the clip plays now
    hem::dsp::RiffRepairParams    wanted_{};
    double                        wantedBpm_ = 120.0;
    bool                          haveWanted_ = false;
    hem::dsp::RiffRepairParams    shownParams_{};
    double                        shownBpm_ = 0.0;
    bool                          shownIsRepair_ = false;
    std::future<Result>           job_;
    bool                          pendingRestart_ = false;
};

} // namespace hem
