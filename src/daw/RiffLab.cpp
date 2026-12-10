#include "daw/RiffLab.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace hem {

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
    originalPlacement_ = {};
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
    r.buffer = std::move(buf);
    return r;
}

void RiffLab::install(Timeline& tl, const std::shared_ptr<SourceBuffer>& buf) {
    if (tl.numTracks() == 0 || tl.track(0).clips().empty() || !buf) return;
    auto& cot = tl.track(0).clips().front();
    // The original gets its own trim back; a repair plays whole, from
    // the same start, with the clip's gain and fades.
    ClipPlacement pl = (buf == original_) ? originalPlacement_ : cot.clip.placement();
    pl.timelineStartSamples = cot.clip.placement().timelineStartSamples;
    if (buf != original_) {
        pl.sourceOffsetSamples = 0;
        pl.lengthSamples       = buf->frames();
        pl.looped              = false;
    }
    const std::string name = cot.clip.name();
    cot.source = buf;
    cot.clip   = AudioClip(name, buf->numChannels, buf->frames());
    cot.clip.placement() = pl;
    shown_ = buf;
    tl.rebuildSnapshot();
}

std::string RiffLab::update(Timeline& tl, const hem::dsp::RiffRepairParams& p, double bpm) {
    std::string status;
    // Which riff is on track 1 now? A clip we did not put there (import,
    // record, open) becomes the new original.
    std::shared_ptr<SourceBuffer> onClip;
    if (tl.numTracks() > 0 && !tl.track(0).clips().empty())
        onClip = tl.track(0).clips().front().source;
    if (!onClip) {
        if (original_) { original_.reset(); shown_.reset(); shownIsRepair_ = false; }
        return status;
    }
    if (onClip != shown_ && onClip != original_) {
        original_       = onClip;
        shown_          = onClip;
        originalPlacement_ = tl.track(0).clips().front().clip.placement();
        shownIsRepair_  = false;
        haveWanted_     = false;   // re-apply the current knobs to the new riff
    }

    // A finished render: install it if it still matches what is wanted.
    if (job_.valid() &&
        job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        Result r = job_.get();
        job_ = {};
        if (r.buffer && r.from == original_ && haveWanted_ && sameParams(r.params, wanted_)) {
            install(tl, r.buffer);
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
                install(tl, original_);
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
