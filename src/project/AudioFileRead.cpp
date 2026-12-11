#include "project/AudioFileRead.hpp"

#if defined(HEM_HAS_MINIAUDIO)
#  include "audio/AudioDecode.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace hem::project {

namespace {
std::string lowerExt(const std::string& path) {
    std::string e = std::filesystem::path(path).extension().string();
    for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}
} // namespace

bool isImportableAudio(const std::string& path) {
    const std::string e = lowerExt(path);
    return e == ".wav" || e == ".mp3" || e == ".flac";
}

WavBuffer readAudioFile(const std::string& path, std::string* error) {
    const std::string e = lowerExt(path);
    if (e == ".wav") {
        WavBuffer w = readWav(path);
        if (w.numFrames() > 0) return w;
    }
#if defined(HEM_HAS_MINIAUDIO)
    WavBuffer d;
    std::string why;
    if (hem::audio::decodeAudioFile(path, d, &why)) return d;
    if (error) *error = why;
#else
    if (error) *error = (e == ".wav") ? "not a WAV this reader understands"
                                      : "MP3/FLAC need the audio backend, which this build left out";
#endif
    WavBuffer empty;
    empty.numChannels = 0;
    return empty;
}

} // namespace hem::project
