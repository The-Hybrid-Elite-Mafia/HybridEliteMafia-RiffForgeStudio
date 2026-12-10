#pragma once

#include "core/RingBuffer.hpp"
#include "core/SnapshotCell.hpp"
#include "instruments/ForgedPlayer.hpp"

#include <array>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace hem::instruments {

// The 1-Note Forger's workbench (UI thread). Holds the raw audio of up to
// four layer slots, turns them into a playable ForgedPatch in the
// background whenever a layer or a build setting changes, and publishes
// the result for the audio thread. Also turns a note played into the
// sound card (REC INPUT) into a layer.
class ForgeBench {
public:
    static constexpr int kSlots = 4;

    // Settings that change how the samples are prepared (a rebuild).
    struct BuildSettings {
        bool  autoTrim     = true;    // cut silence before and after the note
        bool  loopCrossfade = true;   // blend the sustain loop's seam
        float formantShift = 0.0f;    // semitones; moves the tone colour, not the pitch
        bool operator==(const BuildSettings&) const = default;
    };

    ForgeBench() = default;
    ForgeBench(const ForgeBench&)            = delete;
    ForgeBench& operator=(const ForgeBench&) = delete;
    ~ForgeBench();

    void setSampleRate(int sr) noexcept { sr_ = sr; }

    // Put raw mono audio into slot 0..3 (replaces what was there).
    void setLayer(int slot, std::vector<float> mono);
    bool hasLayer(int slot) const noexcept;
    int  layerCount() const noexcept;
    const std::vector<float>& rawLayer(int slot) const;
    // First empty slot, or 0 when all four are full.
    int  nextSlot() const noexcept;
    void clear();

    // UI frame: start a rebuild when needed and publish a finished one
    // into `cell`. Returns a status line when something visible happened.
    std::string update(const BuildSettings& s, SnapshotCell<ForgedPatch>& cell);
    bool busy() const noexcept { return job_.valid() || dirty_; }
    void settle(const BuildSettings& s, SnapshotCell<ForgedPatch>& cell);
    // Root pitch found for each slot by the last build (Hz, <= 0 if none).
    float rootHz(int slot) const noexcept { return roots_[static_cast<std::size_t>(slot & 3)]; }

    // Turn raw layers into a playable patch (any thread; allocates).
    static ForgedPatch build(const std::array<std::vector<float>, kSlots>& layers,
                             const BuildSettings& s, int sampleRate);

    // ---- REC INPUT: capture one played note --------------------------------
    // Start/stop listening. While listening, pump() collects what the audio
    // thread pushed into `ring`; the note starts at the first sound above
    // -40 dBFS and ends after 0.3 s below -50 dBFS (or 6 s at most).
    void startCapture() noexcept;
    void stopCapture() noexcept { capturing_ = false; }
    bool capturing() const noexcept { return capturing_; }
    // Returns true once a whole note was captured; it is then in `out`.
    bool pump(FloatRingBuffer& ring, std::vector<float>& out);
    // Force-finish (the button was switched off): true if a note was heard.
    bool finishCapture(std::vector<float>& out);

private:
    int sr_ = 48000;
    std::array<std::vector<float>, kSlots> layers_{};
    std::array<float, kSlots>              roots_{};
    BuildSettings                          builtWith_{};
    bool                                   dirty_ = false;
    bool                                   haveBuilt_ = false;
    bool                                   publishedEmpty_ = true;   // nothing playable published yet
    std::future<ForgedPatch>               job_;
    BuildSettings                          jobSettings_{};

    bool               capturing_ = false;
    bool               heard_ = false;
    std::vector<float> take_;
    std::size_t        quietRun_ = 0;
};

} // namespace hem::instruments
