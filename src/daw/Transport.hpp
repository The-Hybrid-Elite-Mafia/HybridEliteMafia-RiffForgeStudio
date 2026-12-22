#pragma once

#include <atomic>
#include <cstdint>

namespace hem {

// DAW master transport. BPM, time signature, sample rate, playhead.
//
// The playhead belongs to the audio thread: it reads it with beginBlock()
// at the top of every block and moves it with advancePlayhead(). Any other
// thread moves the playhead with setPositionSamples(), which is a locate
// request the audio thread applies at its next block boundary, so a block
// is always rendered from one consistent position.
// PPQ <-> samples conversion is exact in double.
class Transport {
public:
    enum class State : int { Stopped = 0, Playing = 1, Paused = 2, Recording = 3 };

    Transport() = default;

    void setSampleRate(double sr) noexcept { sampleRate_ = (sr > 0.0 ? sr : 48000.0); }
    double sampleRate() const noexcept     { return sampleRate_; }

    void setBpm(double bpm) noexcept { bpm_ = (bpm > 0.0 ? bpm : 120.0); }
    double bpm() const noexcept      { return bpm_; }

    void setTimeSignature(int numerator, int denominator) noexcept {
        if (numerator   > 0) tsNumerator_   = numerator;
        if (denominator > 0) tsDenominator_ = denominator;
    }
    int tsNumerator()   const noexcept { return tsNumerator_;   }
    int tsDenominator() const noexcept { return tsDenominator_; }

    void setState(State s) noexcept  { state_.store(s, std::memory_order_release); }
    State state() const noexcept     { return state_.load(std::memory_order_acquire); }

    // Loop region. When enabled and the playhead reaches loopEnd it wraps
    // back to loopStart. Any thread may set these; the audio thread reads
    // them once per block. A region is active only when enabled and
    // loopEnd > loopStart.
    void setLoopEnabled(bool on) noexcept { loopEnabled_.store(on, std::memory_order_release); }
    bool loopEnabled() const noexcept     { return loopEnabled_.load(std::memory_order_acquire); }
    void setLoopRegion(std::int64_t start, std::int64_t end) noexcept {
        loopStart_.store(start < 0 ? 0 : start, std::memory_order_release);
        loopEnd_.store(end   < 0 ? 0 : end,     std::memory_order_release);
    }
    std::int64_t loopStart() const noexcept { return loopStart_.load(std::memory_order_acquire); }
    std::int64_t loopEnd()   const noexcept { return loopEnd_.load(std::memory_order_acquire); }
    bool loopActive() const noexcept {
        return loopEnabled() && loopEnd() > loopStart();
    }

    // Locate: any thread. Takes effect at the audio thread's next block.
    void setPositionSamples(std::int64_t s) noexcept {
        pendingLocate_.store(s < 0 ? 0 : s, std::memory_order_release);
    }

    // Where the playhead is, or where it is about to be if a locate has
    // not been picked up yet.
    std::int64_t positionSamples() const noexcept {
        const std::int64_t pending = pendingLocate_.load(std::memory_order_acquire);
        return pending != kNoLocate ? pending
                                    : positionSamples_.load(std::memory_order_acquire);
    }

    // Audio thread, top of each block: apply a pending locate and return
    // the position this block starts at. `located` reports whether the
    // playhead was moved by a locate since the previous block.
    std::int64_t beginBlock(bool& located) noexcept {
        const std::int64_t pending =
            pendingLocate_.exchange(kNoLocate, std::memory_order_acq_rel);
        located = (pending != kNoLocate);
        if (located) positionSamples_.store(pending, std::memory_order_release);
        return positionSamples_.load(std::memory_order_acquire);
    }

    // The song position you hear, for the playhead on screen. It trails the
    // playhead while plugins with a delay are playing.
    std::int64_t heardSamples() const noexcept {
        const std::int64_t heard = heardSamples_.load(std::memory_order_acquire);
        const State        now   = state();
        const bool         runs  = now == State::Playing || now == State::Recording;
        return runs && heard != kNoLocate ? heard : positionSamples();
    }
    // Audio thread: set it while it differs from the playhead, clear it when
    // it does not.
    void setHeardSamples(std::int64_t s) noexcept { heardSamples_.store(s, std::memory_order_release); }
    void clearHeardSamples() noexcept             { setHeardSamples(kNoLocate); }

    // Audio thread, on PAUSE: hold the playhead at `s`. A locate that was
    // asked for meanwhile still wins.
    void holdPlayheadAt(std::int64_t s) noexcept {
        positionSamples_.store(s < 0 ? 0 : s, std::memory_order_release);
    }

    // Audio thread, end of each block it rendered while rolling.
    void advancePlayhead(std::int64_t frames) noexcept {
        positionSamples_.fetch_add(frames, std::memory_order_acq_rel);
    }

    // Beats (quarter notes) <-> samples at the current BPM and sample rate.
    double beatsToSeconds(double beats) const noexcept { return (beats * 60.0) / bpm_; }
    double secondsToBeats(double sec)   const noexcept { return (sec * bpm_) / 60.0; }

    double beatsToSamples(double beats) const noexcept { return beatsToSeconds(beats) * sampleRate_; }
    double samplesToBeats(double s)     const noexcept { return secondsToBeats(s / sampleRate_); }

    double positionBeats() const noexcept {
        return samplesToBeats(static_cast<double>(positionSamples()));
    }

private:
    double             sampleRate_      = 48000.0;
    double             bpm_             = 120.0;
    int                tsNumerator_     = 4;
    int                tsDenominator_   = 4;
    std::atomic<State> state_{State::Stopped};
    static constexpr std::int64_t kNoLocate = INT64_MIN;
    std::atomic<std::int64_t> positionSamples_{0};
    std::atomic<std::int64_t> pendingLocate_{kNoLocate};
    std::atomic<std::int64_t> heardSamples_{kNoLocate};
    std::atomic<bool>         loopEnabled_{false};
    std::atomic<std::int64_t> loopStart_{0};
    std::atomic<std::int64_t> loopEnd_{0};
};

} // namespace hem
