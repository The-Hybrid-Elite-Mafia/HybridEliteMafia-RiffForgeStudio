#include "daw/RiffLab.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace hem {

namespace {

const std::shared_ptr<SourceBuffer>& originalOf(const ClipOnTimeline& c) noexcept {
    return c.source->repairedFrom ? c.source->repairedFrom : c.source;
}

// Put another version of the same riff (the original or a repair) under a
// clip. The clip goes on playing the same part of the riff.
void refit(ClipOnTimeline& c, const std::shared_ptr<SourceBuffer>& to) {
    if (c.source == to) return;
    ClipPlacement pl = c.clip.placement();
    auto& fit = c.fit;
    const std::int64_t whole = originalOf(c)->frames();
    const auto scaled = [](std::int64_t at, std::int64_t from, std::int64_t into) {
        return from == into ? at
                            : std::llround(static_cast<double>(at) * static_cast<double>(into) / static_cast<double>(from));
    };
    // The part of the original it plays: as remembered, unless it was trimmed since.
    if (!c.source->repairedFrom) {
        fit.origOffset = pl.sourceOffsetSamples;
        fit.origLength = pl.lengthSamples;
    } else if (fit.origLength < 0 || fit.offset != pl.sourceOffsetSamples || fit.length != pl.lengthSamples) {
        fit.origOffset = scaled(pl.sourceOffsetSamples, c.source->frames(), whole);
        fit.origLength = scaled(pl.sourceOffsetSamples + pl.lengthSamples, c.source->frames(), whole) - fit.origOffset;
    }
    pl.sourceOffsetSamples = scaled(fit.origOffset, whole, to->frames());
    pl.lengthSamples       = scaled(fit.origOffset + fit.origLength, whole, to->frames()) - pl.sourceOffsetSamples;
    pl.fadeInSamples       = std::min(pl.fadeInSamples, static_cast<float>(pl.lengthSamples));
    pl.fadeOutSamples      = std::min(pl.fadeOutSamples, static_cast<float>(pl.lengthSamples) - pl.fadeInSamples);
    fit.offset = pl.sourceOffsetSamples;
    fit.length = pl.lengthSamples;
    c.clip     = AudioClip(c.clip.name(), to->numChannels, to->frames());
    c.clip.placement() = pl;
    c.source   = to;
}

} // namespace

RiffLab::~RiffLab() {
    if (job_.valid()) job_.wait();
}

bool RiffLab::isNeutral(const hem::dsp::RiffRepairParams& p) noexcept {
    const bool noQuantize = p.quantizeStrength <= 0.0f;
    const bool noSpeed    = std::fabs(p.speed - 1.0f) <= 1.0e-4f;
    const bool noTune     = std::fabs(p.tuneSemitones) <= 1.0e-4f &&
                            std::fabs(p.fineTuneCents) <= 1.0e-2f;
    const bool noSnap     = p.keyScaleSnapAmount * p.pitchCorrectionAmount <= 0.0f;
    return noQuantize && noSpeed && noTune && noSnap;
}

bool RiffLab::sameParams(const hem::dsp::RiffRepairParams& a,
                         const hem::dsp::RiffRepairParams& b) noexcept {
    return a.transientSensitivity == b.transientSensitivity &&
           a.quantizeStrength == b.quantizeStrength && a.swing == b.swing &&
           a.speed == b.speed && a.tuneSemitones == b.tuneSemitones &&
           a.keyScaleSnapAmount == b.keyScaleSnapAmount &&
           a.pitchCorrectionAmount == b.pitchCorrectionAmount &&
           a.fineTuneCents == b.fineTuneCents && a.formantLock == b.formantLock &&
           a.key == b.key;
}

void RiffLab::reset() {
    if (job_.valid()) job_.wait();
    job_ = {};
    original_.reset();
    shown_.reset();
    haveWanted_ = false;
    shownIsRepair_ = false;
    pendingRestart_ = false;
}

RiffLab::Result RiffLab::render(std::shared_ptr<SourceBuffer> original,
                                hem::dsp::RiffRepairParams p, double bpm, int sampleRate) {
    Result r;
    r.params = p;
    r.from   = original;
    if (!original || original->frames() == 0) return r;

    // Mono mix of the riff's channels.
    const auto n  = static_cast<std::size_t>(original->frames());
    const int  ch = std::max(1, original->numChannels);
    std::vector<float> mono(n, 0.0f);
    for (int c = 0; c < ch && c < static_cast<int>(original->channels.size()); ++c) {
        const auto& d = original->channels[static_cast<std::size_t>(c)];
        for (std::size_t i = 0; i < std::min(n, d.size()); ++i) mono[i] += d[i];
    }
    const float inv = 1.0f / static_cast<float>(ch);
    for (auto& v : mono) v *= inv;

    hem::dsp::RiffRepair repair;
    repair.init(static_cast<double>(sampleRate));
    std::vector<float> timed = repair.quantize(mono.data(), mono.size(), bpm, p);
    float dHz = -1.0f, tHz = -1.0f;
    std::vector<float> fixed = repair.pitchCorrect(timed.data(), timed.size(), p, dHz, tHz);
    if (fixed.empty()) return r;

    auto buf = std::make_shared<SourceBuffer>();
    buf->sampleRate  = sampleRate;
    buf->numChannels = ch;
    buf->channels.assign(static_cast<std::size_t>(ch), fixed);
    buf->repairedFrom = original;
    r.buffer = std::move(buf);
    return r;
}

void RiffLab::putShown(Timeline& tl) const {
    std::vector<ClipOnTimeline*> riff;
    for (auto& c : tl.track(0).clips())
        if (c.source && originalOf(c) == original_) riff.push_back(&c);
    std::sort(riff.begin(), riff.end(), [](const auto* a, const auto* b) {
        return a->clip.placement().timelineStartSamples < b->clip.placement().timelineStartSamples;
    });
    bool changed = false;
    std::int64_t endWas = -1, endIs = -1;
    for (auto* c : riff) {
        const ClipPlacement was = c->clip.placement();
        if (c->source != shown_) { refit(*c, shown_); changed = true; }
        auto& pl = c->clip.placement();
        if (was.timelineStartSamples == endWas) pl.timelineStartSamples = endIs;   // pieces that touched still touch
        endWas = was.timelineStartSamples + was.lengthSamples;
        endIs  = pl.timelineStartSamples + pl.lengthSamples;
    }
    if (changed) tl.rebuildSnapshot();
}

ClipOnTimeline RiffLab::asSaved(const ClipOnTimeline& clip, int row) const {
    ClipOnTimeline c = clip;
    if (row == 0 && c.source && original_ && originalOf(c) == original_) refit(c, original_);
    return c;
}

std::string RiffLab::update(Timeline& tl, const hem::dsp::RiffRepairParams& p, double bpm) {
    std::string status;
    // Which riff is on track 1 now? Its first clip's: imported, recorded,
    // opened, moved there or brought back by undo.
    std::shared_ptr<SourceBuffer> onClip;
    if (tl.numTracks() > 0 && !tl.track(0).clips().empty())
        onClip = tl.track(0).clips().front().source;
    if (!onClip) {
        if (original_) { original_.reset(); shown_.reset(); shownIsRepair_ = false; }
        return status;
    }
    if (const auto riff = onClip->repairedFrom ? onClip->repairedFrom : onClip; riff != original_) {
        original_      = riff;
        shown_         = onClip;
        shownIsRepair_ = false;
        haveWanted_    = false;   // re-apply the current knobs to the new riff
    }
    putShown(tl);

    // A finished render: install it if it still matches what is wanted.
    if (job_.valid() &&
        job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        Result r = job_.get();
        job_ = {};
        if (r.buffer && r.from == original_ && haveWanted_ && sameParams(r.params, wanted_)) {
            shown_ = r.buffer;
            putShown(tl);
            shownParams_   = r.params;
            shownBpm_      = wantedBpm_;
            shownIsRepair_ = true;
            status = "[RIFF] Repaired riff on track 1 updated.";
        }
    }

    const bool changed = !haveWanted_ || !sameParams(p, wanted_) || bpm != wantedBpm_;
    if (changed) {
        wanted_ = p; wantedBpm_ = bpm; haveWanted_ = true;
        if (isNeutral(p)) {
            if (shown_ != original_) {
                shown_ = original_;
                putShown(tl);
                status = "[RIFF] Riff Lab at neutral: original riff restored.";
            }
            shownIsRepair_ = false;
            pendingRestart_ = false;
            return status;
        }
        if (shownIsRepair_ && sameParams(p, shownParams_) && bpm == shownBpm_) {
            pendingRestart_ = false;
            return status;
        }
        pendingRestart_ = true;
    }
    if (pendingRestart_ && !job_.valid() && !isNeutral(wanted_)) {
        job_ = std::async(std::launch::async, &RiffLab::render, original_, wanted_,
                          wantedBpm_, tl.sampleRate());
        pendingRestart_ = false;
    }
    return status;
}

void RiffLab::settle(Timeline& tl, const hem::dsp::RiffRepairParams& p, double bpm) {
    update(tl, p, bpm);
    while (busy()) {
        if (job_.valid()) job_.wait();
        update(tl, p, bpm);
    }
}

} // namespace hem
