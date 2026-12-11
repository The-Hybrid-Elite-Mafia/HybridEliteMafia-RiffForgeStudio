#pragma once

// Compressed-audio import (MP3, FLAC; WAV too) through miniaudio's built-in
// decoders. Only present when the miniaudio backend is built
// (HEM_HAS_MINIAUDIO); use hem::project::readAudioFile() rather than this.

#include "project/WavIo.hpp"

#include <string>

namespace hem::audio {

// Decode the whole file at its own sample rate and channel count into
// float. False (and `error` filled) if the file can't be read.
bool decodeAudioFile(const std::string& path, hem::project::WavBuffer& out, std::string* error = nullptr);

} // namespace hem::audio
