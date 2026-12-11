#include "instruments/SamplerLoader.hpp"
#include "dsp/Yin.hpp"
#include "project/WavIo.hpp"
#include "project/AudioFileRead.hpp"

#include <algorithm>
#include <filesystem>
#include <vector>

namespace hem::instruments {

std::optional<std::size_t> loadWavIntoSampler(Sampler& sampler,
                                              const std::string& wavPath,
                                              const std::string& layerName,
                                              std::optional<float> rootHzHint) {
    const auto buf = hem::project::readAudioFile(wavPath);
    if (buf.numChannels == 0 || buf.numFrames() <= 0) return std::nullopt;

    SampleLayer layer;
    if (layerName.empty()) {
        try {
            layer.name = std::filesystem::path(wavPath).stem().string();
        } catch (...) { layer.name = "sample"; }
    } else {
        layer.name = layerName;
    }
    layer.numChannels = buf.numChannels;
    layer.sampleRate  = buf.sampleRate;
    layer.minVelocity = 0;
    layer.maxVelocity = 127;
    layer.loopEnabled = false;

    // Interleave into a single float vector (matches SampleLayer's contract).
    const auto frames = static_cast<std::size_t>(buf.numFrames());
    layer.samples.resize(frames * static_cast<std::size_t>(buf.numChannels));
    for (std::size_t f = 0; f < frames; ++f)
        for (int c = 0; c < buf.numChannels; ++c)
            layer.samples[f * static_cast<std::size_t>(buf.numChannels) +
                          static_cast<std::size_t>(c)] = buf.channels[static_cast<std::size_t>(c)][f];

    // Root pitch
    if (rootHzHint) {
        layer.rootHz = *rootHzHint;
    } else {
        // YIN on the first channel of the first 32k samples.
        const std::size_t analysisLen = std::min<std::size_t>(frames, 32768);
        if (analysisLen >= 2048 && !buf.channels.empty()) {
            hem::dsp::Yin yin(static_cast<double>(buf.sampleRate), 2048);
            yin.setRange(40.0f, 2000.0f);
            const float hz = yin.estimate(buf.channels[0].data(), 2048);
            layer.rootHz = (hz > 20.0f && hz < 8000.0f) ? hz : 440.0f;
        } else {
            layer.rootHz = 440.0f;
        }
    }

    const std::size_t idx = sampler.numLayers();
    sampler.addLayer(std::move(layer));
    return idx;
}

} // namespace hem::instruments
