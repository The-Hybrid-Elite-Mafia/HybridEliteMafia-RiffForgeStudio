#pragma once

// One door for every place that loads a sound file from disk (IMPORT,
// Instrument Forge layers, the Riff Lab, project reload). WAV goes through
// the project's own reader; MP3 and FLAC (and WAV variants that reader does
// not know) go through miniaudio's decoders.

#include "project/WavIo.hpp"

#include <string>

namespace hem::project {

// True for the extensions IMPORT accepts: .wav .mp3 .flac (any case).
bool isImportableAudio(const std::string& path);

// The whole file as float channels at its own sample rate. Empty buffer
// (numChannels 0) on failure; `error` says why when given.
WavBuffer readAudioFile(const std::string& path, std::string* error = nullptr);

} // namespace hem::project
