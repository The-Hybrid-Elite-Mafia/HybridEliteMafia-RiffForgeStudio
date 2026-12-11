#pragma once

#include <optional>
#include <string>
#include <vector>

namespace hem::project {

// Native OS file pickers for the top-strip OPEN / SAVE AS / IMPORT buttons.
//
// On Windows (_WIN32 / HEM_WINDOWS) these open the real COM dialogs
// (IFileOpenDialog / IFileSaveDialog) so the producer picks the file. On
// every other platform (Linux CI, headless builds) they fall back to a
// deterministic choice under `fallbackDir`, so the engine and the
// verification suite run with no window and no user present:
//   - openHemProject : the newest .hemproj in fallbackDir (nullopt if none)
//   - saveHemProject : fallbackDir + "/" + suggestedName + ".hemproj"
//   - importMedia    : every .wav / .mid in fallbackDir
//
// A cancelled dialog returns std::nullopt (open/save) or an empty vector
// (import).
//
// Environment variable HEM_HEADLESS=1 forces the fallback on Windows too,
// so automated test runs never sit waiting on a dialog nobody can click.

// Pick a .hemproj to open. `fallbackDir` is used headless.
std::optional<std::string> openHemProject(const std::string& fallbackDir);

// Pick where to save a .hemproj. `suggestedName` is the default file name
// WITHOUT extension (e.g. "session_20261210_040000"). Returns the full
// chosen path (with the .hemproj extension).
std::optional<std::string> saveHemProject(const std::string& fallbackDir,
                                          const std::string& suggestedName);

// Pick one or more audio/MIDI files to import. Returns their full paths.
std::vector<std::string> importMedia(const std::string& fallbackDir);

// One sound file (WAV / MP3 / FLAC) for an Instrument Forge layer. Only a
// real window asks; headless (tests, HEM_HEADLESS=1, Linux) gets nullopt.
std::optional<std::string> pickAudioFile(const std::string& title);

} // namespace hem::project
