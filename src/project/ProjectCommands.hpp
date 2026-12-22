#pragma once

#include "ai/AceStepLocalBridge.hpp"
#include "audio/CaptureBuffer.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace hem::ui { class ParamBus; class EngineGlue; }

namespace hem::project {

// Build an ACE-Step release-task request from the live engine state: the
// tag chips, the session BPM, and the ACE knobs (duration, cover strength,
// inference steps, guidance scale), plus the HEM-structured lyric skeleton.
// `srcWav` is the optional quantized source riff (WAV bytes).
// The LYRIC SCRIPT EDITOR text -> bracketed sections for ACE-Step.
// "[Verse 1]" lines start a section; parenthetical asides are dropped
// (HEM vocal rule: no parenthetical echoes). Empty text -> the HEM
// five-section skeleton.
hem::ai::LyricScript parseLyricScript(const std::string& text);

hem::ai::ReleaseTaskRequest buildAceReleaseRequest(hem::ui::EngineGlue& glue,
                                                   hem::ui::ParamBus&   bus,
                                                   std::vector<std::uint8_t> srcWav = {});

// Consume the ACE "Launch Arrangement Task" trigger: build the request and
// post it through `bridge` (injectable for tests). Returns a status line,
// or an empty string if the trigger did not fire.
std::string launchAceTask(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                          hem::ai::AceStepLocalBridge& bridge);

// Consume the "Extract Audio to MIDI" triggers (the Riff Lab button
// RiffRepair_ExtractAudioToMidi and the Piano Roll Piano_ExtractFromAudio
// button): run the surgical Riff Repair chain (WSOLA quantize + TD-PSOLA
// pitch-correct driven by the live Riff Lab knobs) on the first audio clip
// of track 0, extract MIDI notes, and write a `.mid` into `projectDir`.
// Returns a status line, or an empty string if neither trigger fired.
std::string runRiffExtract(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                           const std::string& projectDir);

// Consume the 1-Note Forger "Forge & Export .sfz pack" trigger
// (OneNote_ForgeExportSfz): forge an .sfz+WAV instrument pack from the
// first audio clip of track 0 into `projectDir`. Returns a status line, or
// an empty string if the trigger did not fire.
std::string runForgeExport(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                           const std::string& projectDir);

// Consumes the top-strip file-op triggers (FileNew / FileSave / FileOpen /
// FileImportStems / FileBounceMaster) and the bottom rail's edit triggers
// (UNDO, REDO, SPLIT, DELETE) from the ParamBus and performs them against the live EngineGlue. Returns a short human-readable
// status line describing the last command that fired this tick, or an
// empty string if nothing fired.
//
// `projectDir` is where .hemproj and bounced WAVs land when no OS file
// dialog is available (Linux CI, Windows headless builds). The App
// layer on Windows replaces the canonical paths with ones returned by
// the native file dialog.
// Once per UI frame: while REC runs, collect the input; when the transport
// leaves REC, put the take on the RECORD-ARMED track (the first armed
// mixer channel; missing tracks up to it are created), at the playhead
// position where recording began. Returns a status line or "".
std::string commitLiveTake(hem::ui::EngineGlue& glue, const hem::ui::ParamBus& bus,
                           hem::audio::CaptureBuffer& capture);

// The fields the LAUNCH button would send to ACE-Step right now, as text
// (what the knobs, tags and riff settings add up to). For checks and logs.
std::string aceRequestSummary(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus);

// ACE-Step Studio, once per UI frame: finished jobs, stem IMPORT buttons,
// IMPORT ALL, and the stem faders (which drive the imported tracks' faders).
std::string runAceStudio(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                         const std::string& projectDir);

// Files dropped on the window. Sound files: the first goes onto track `row`
// at song sample `start`, the others onto new tracks at the same place; with
// no such track every file gets a new one. MIDI files go to the piano roll.
std::string dropFiles(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                      const std::vector<std::string>& files, int row, std::int64_t start);

std::string dispatchFileCommands(hem::ui::EngineGlue& glue,
                                 hem::ui::ParamBus&   bus,
                                 const std::string&   projectDir);

} // namespace hem::project
