#include "project/PluginSlots.hpp"

#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "vst/Vst3Plugin.hpp"

#include <algorithm>
#include <cmath>
#include <array>
#include <cstdlib>

namespace hem::project {

namespace {
// "Track 3" for a mixer channel: the row its track is on.
std::string trackLabel(const hem::ui::EngineGlue& glue, int channel) {
    const int row = glue.timeline().rowOfChannel(channel);
    return std::to_string((row >= 0 ? row : channel) + 1);
}
} // namespace

SlotClick takeSlotClick(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus) {
    SlotClick c;
    for (int i = 0; i < hem::vst::InsertChain::kSlotCount; ++i) {
        const auto p = static_cast<hem::ui::ParamId>(static_cast<int>(hem::ui::ParamId::Track_Vst3Slot1) + i);
        if (!bus.consume(p)) continue;
        c.channel = bus.selectedChannel();
        c.slot = i;
        auto& chain = glue.channelInserts(c.channel);
        if (auto* pl = chain.plugin(i)) {
            std::string err;
            if (hem::vst::Vst3Plugin::editorSupportedOnThisPlatform()) {
                const bool open = pl->toggleEditor(err);
                c.status = "[VST3] " + pl->name() + (open ? ": window open." : ": window closed.");
                if (!err.empty()) c.status = "[VST3] " + pl->name() + ": " + err;
            } else {
                c.status = "[VST3] Track " + trackLabel(glue, c.channel) + " slot " +
                           std::to_string(i + 1) + ": " + pl->name() + " (plugin windows open on Windows only).";
            }
        } else {
            c.wantsPicker = true;
        }
        break;
    }
    return c;
}

std::string loadPluginIntoSlot(hem::ui::EngineGlue& glue, int channel, int slot,
                               const std::filesystem::path& module, const std::string& classUid) {
    std::string err;
    auto& chain = glue.channelInserts(channel);
    if (!chain.load(slot, module, classUid, err))
        return "[VST3] Could not load into track " + trackLabel(glue, channel) + " slot " +
               std::to_string(slot + 1) + ": " + err;
    const auto* pl = chain.plugin(slot);
    return "[VST3] Loaded " + (pl ? pl->name() : module.filename().string()) + " on track " +
           trackLabel(glue, channel) + ", slot " + std::to_string(slot + 1) + ".";
}

std::string removePluginFromSlot(hem::ui::EngineGlue& glue, int channel, int slot) {
    auto& chain = glue.channelInserts(channel);
    const auto* pl = chain.plugin(slot);
    if (!pl) return {};
    const std::string name = pl->name();
    chain.remove(slot);
    return "[VST3] Removed " + name + " from track " + trackLabel(glue, channel) +
           ", slot " + std::to_string(slot + 1) + ".";
}

std::optional<hem::vst::PluginDescription> headlessPick() {
    const char* dir = std::getenv("HEM_VST3_PICK");
    if (!dir || !*dir) return std::nullopt;
    hem::vst::ScanOptions o;
    o.includeDefaultFolders = false;
    o.extraPaths.push_back(dir);
    const auto rep = hem::vst::scanVst3(o);
    for (const auto& d : rep.plugins())
        if (!d.isInstrument) return d;
    return std::nullopt;
}

void collectPluginSlots(hem::ui::EngineGlue& glue, HemProject& p) {
    // By row: an opened song has its tracks on channels 1, 2, 3...
    std::array<int, hem::ui::kMixerChannels> order{};
    glue.timeline().channelOrder(order);
    for (int row = 0; row < hem::ui::kMixerChannels; ++row) {
        const int ch = order[static_cast<std::size_t>(row)];
        if (ch >= hem::ui::kMixerChannels) continue;
        auto& chain = glue.channelInserts(ch);
        for (int s = 0; s < hem::vst::InsertChain::kSlotCount; ++s) {
            const auto* pl = chain.plugin(s);
            if (!pl) continue;
            Vst3SlotEntry e;
            e.pluginId   = pl->classUid();
            e.modulePath = pl->modulePath().string();
            e.channel    = row;
            e.slot       = s;
            e.bypassed   = chain.bypassed(s);
            e.wetMix     = chain.wetMix(s);
            e.state      = pl->saveState();
            p.vst3Slots.push_back(std::move(e));
        }
    }
}

void clearPluginSlots(hem::ui::EngineGlue& glue) {
    for (int ch = 0; ch < hem::ui::kMixerChannels; ++ch) glue.channelInserts(ch).clear();
}

std::string restorePluginSlots(hem::ui::EngineGlue& glue, const HemProject& p) {
    clearPluginSlots(glue);
    int loaded = 0, failed = 0;
    std::string firstError;
    for (const auto& e : p.vst3Slots) {
        if (e.modulePath.empty() || e.channel < 0 || e.channel >= hem::ui::kMixerChannels) { ++failed; continue; }
        auto& chain = glue.channelInserts(e.channel);
        std::string err;
        if (!chain.load(e.slot, e.modulePath, e.pluginId, err)) {
            ++failed;
            if (firstError.empty()) firstError = err;
            continue;
        }
        if (!e.state.empty()) chain.plugin(e.slot)->restoreState(e.state, err);
        chain.setBypassed(e.slot, e.bypassed);
        chain.setWetMix(e.slot, e.wetMix);
        ++loaded;
    }
    if (loaded == 0 && failed == 0) return {};
    std::string s = std::to_string(loaded) + " plugin(s) restored";
    if (failed > 0) s += ", " + std::to_string(failed) + " missing (" + firstError + ")";
    return s;
}

} // namespace hem::project
