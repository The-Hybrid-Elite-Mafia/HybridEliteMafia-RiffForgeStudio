#pragma once

#include "project/HemProject.hpp"
#include "vst/Vst3Scanner.hpp"

#include <filesystem>
#include <optional>
#include <string>

namespace hem::ui { class EngineGlue; class ParamBus; }

namespace hem::project {

// The Track Inspector's six VST3 insert-slot buttons (Tab 1). They act on
// the track selected in the inspector (its mixer channel's insert chain).
struct SlotClick {
    int         channel = -1;     // -1: no slot button was pressed
    int         slot    = -1;     // 0..5
    bool        wantsPicker = false;   // empty slot: show the plugin list
    std::string status;
};

// Take a pending slot-button press. An occupied slot opens or closes the
// plugin's own window (Windows); an empty slot asks for a plugin.
SlotClick takeSlotClick(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus);

// Load a plugin into a channel's insert slot / empty that slot.
std::string loadPluginIntoSlot(hem::ui::EngineGlue& glue, int channel, int slot,
                               const std::filesystem::path& module, const std::string& classUid);
std::string removePluginFromSlot(hem::ui::EngineGlue& glue, int channel, int slot);

// Without a window (tests, CI): the first audio effect found under the
// folder named by the HEM_VST3_PICK environment variable, if set.
std::optional<hem::vst::PluginDescription> headlessPick();

// Project file: every loaded insert plugin with its saved state / put them back.
void        collectPluginSlots(hem::ui::EngineGlue& glue, HemProject& p);
std::string restorePluginSlots(hem::ui::EngineGlue& glue, const HemProject& p);
void        clearPluginSlots(hem::ui::EngineGlue& glue);

} // namespace hem::project
