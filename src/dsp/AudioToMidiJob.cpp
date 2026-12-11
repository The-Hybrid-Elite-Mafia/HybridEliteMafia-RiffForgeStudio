#include "dsp/AudioToMidiJob.hpp"
#include "dsp/AudioToMidi.hpp"
#include "midi/MidiFile.hpp"
#include "project/WavIo.hpp"
#include "project/AudioFileRead.hpp"

#include <vector>

namespace hem::dsp {

bool extractAudioFileToMidiFile(const std::string& wavInPath,
                                const std::string& midiOutPath,
                                double bpm) {
    auto buf = hem::project::readAudioFile(wavInPath);
    if (buf.numChannels == 0 || buf.numFrames() <= 0) return false;

    const std::size_t frames = static_cast<std::size_t>(buf.numFrames());
    std::vector<float> mono(frames, 0.0f);
    const float invC = 1.0f / static_cast<float>(buf.numChannels);
    for (std::size_t f = 0; f < frames; ++f) {
        float sum = 0.0f;
        for (int c = 0; c < buf.numChannels; ++c)
            sum += buf.channels[static_cast<std::size_t>(c)][f];
        mono[f] = sum * invC;
    }

    AudioToMidi am(static_cast<double>(buf.sampleRate));
    const auto notes = am.extract(mono.data(), mono.size(), bpm);

    hem::midi::MidiFile mf;
    mf.setBpm(bpm);
    for (const auto& n : notes) mf.addNote(n);
    return mf.writeToFile(midiOutPath);
}

} // namespace hem::dsp
