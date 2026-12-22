#pragma once

#include "ui/ControlManifest.hpp"

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <string_view>

namespace hem::ui {

// Thread-safe snapshot of every DSP parameter the UI can drive.
// UI thread writes; audio thread reads. No locks on the audio path.
//
// Each ParamId maps to one std::atomic<float>; triggers (buttons) use
// 0.0f -> 1.0f edge semantics with helper fire()/consume(). Values are in
// the parameter's own units (see paramSpec()): BPM, dB, seconds, 0..1.
// ParamId::None reads as 0 and ignores writes.
class ParamBus {
public:
    ParamBus() noexcept;

    // Continuous value in [-1, 1] or any float the engine interprets.
    void   set(ParamId p, float value) noexcept;
    float  get(ParamId p) const noexcept;

    // Momentary trigger: UI calls fire(); engine's next tick calls consume()
    // which returns true once per press and resets to 0.
    void   fire(ParamId p) noexcept;
    bool   consume(ParamId p) noexcept;

    // Put every parameter back to the default its ParamSpec declares.
    void   resetToDefaults() noexcept;

    // Number of slots -- defined so callers can iterate without knowing
    // ParamId's actual enum size.
    static constexpr std::size_t kNumSlots = 2048;

    // Which mixer channel each of the first 32 track rows plays through. The
    // knobs of a channel are its own; the rows only say which one a mixer
    // strip or the Track Inspector shows. Set by the engine glue.
    void   setRowChannel(int row, int channel) noexcept;
    int    channelOfRow(int row) const noexcept;
    int    selectedChannel() const noexcept;   // of Session_SelectedTrack

    // First record-armed track (row), or -1 if none.
    int    firstArmedTrack() const noexcept;

private:
    // Aliases (Track_RecordArm) -> the parameter that actually holds the value.
    ParamId target(ParamId p) const noexcept;
    static std::size_t index(ParamId p) noexcept;
    std::atomic<float> values_[kNumSlots];
    std::atomic<int>   rowChannel_[kMixerChannels];
};

} // namespace hem::ui
