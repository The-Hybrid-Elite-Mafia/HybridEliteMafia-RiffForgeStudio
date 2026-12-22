#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cmath>

namespace hem::ui {

ParamBus::ParamBus() noexcept {
    for (int r = 0; r < kMixerChannels; ++r) setRowChannel(r, r);
    resetToDefaults();
}

std::size_t ParamBus::index(ParamId p) noexcept {
    const int i = static_cast<int>(p);
    // Slot 0 is TransportPlay, so out-of-range ids get a spare slot of
    // their own at the very end rather than aliasing a real parameter.
    return (i >= 0 && static_cast<std::size_t>(i) < kNumSlots - 1)
         ? static_cast<std::size_t>(i) : (kNumSlots - 1);
}

ParamId ParamBus::target(ParamId p) const noexcept {
    if (p != ParamId::Track_RecordArm) return p;
    return mixerParam(selectedChannel(), MixerField::RecArm);
}

void ParamBus::setRowChannel(int row, int channel) noexcept {
    if (row >= 0 && row < kMixerChannels && channel >= 0 && channel < kMixerChannels)
        rowChannel_[row].store(channel, std::memory_order_release);
}

int ParamBus::channelOfRow(int row) const noexcept {
    return rowChannel_[std::clamp(row, 0, kMixerChannels - 1)].load(std::memory_order_acquire);
}

int ParamBus::selectedChannel() const noexcept {
    return channelOfRow(static_cast<int>(std::lround(
        values_[index(ParamId::Session_SelectedTrack)].load(std::memory_order_acquire))));
}

void ParamBus::set(ParamId p, float value) noexcept {
    p = target(p);
    if (p == ParamId::None) return;
    values_[index(p)].store(value, std::memory_order_release);
}

float ParamBus::get(ParamId p) const noexcept {
    p = target(p);
    if (p == ParamId::None) return 0.0f;
    return values_[index(p)].load(std::memory_order_acquire);
}

void ParamBus::fire(ParamId p) noexcept {
    p = target(p);
    if (p == ParamId::None) return;
    values_[index(p)].store(1.0f, std::memory_order_release);
}

bool ParamBus::consume(ParamId p) noexcept {
    p = target(p);
    if (p == ParamId::None) return false;
    // exchange: a press that lands between a load and a store can never
    // be lost or seen twice.
    return values_[index(p)].exchange(0.0f, std::memory_order_acq_rel) >= 0.5f;
}

int ParamBus::firstArmedTrack() const noexcept {
    for (int row = 0; row < kMixerChannels; ++row)
        if (get(mixerParam(channelOfRow(row), MixerField::RecArm)) >= 0.5f) return row;
    return -1;
}

void ParamBus::resetToDefaults() noexcept {
    for (std::size_t i = 0; i < kNumSlots; ++i) {
        const auto id = static_cast<ParamId>(static_cast<int>(i));
        const ParamSpec spec = (id == ParamId::Track_RecordArm) ? ParamSpec{}   // alias: no storage
                                                                : paramSpec(id);
        values_[i].store(spec.known ? spec.def : 0.0f, std::memory_order_relaxed);
    }
}

} // namespace hem::ui
