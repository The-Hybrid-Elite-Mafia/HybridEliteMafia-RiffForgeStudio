#include "audio/MiniaudioBackend.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Single-translation-unit miniaudio build. Isolated here so the giant
// header never reaches the rest of the codebase.
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING
// Decoding stays on: IMPORT reads MP3 and FLAC with miniaudio's built-in
// (public-domain) decoders -- see decodeAudioFile() at the end.
#include "miniaudio.h"
#include "audio/AudioDecode.hpp"

namespace hem::audio {

namespace {

// The engine is fed in slices of at most this many frames when device
// channels have to be picked apart, so the scratch buffers have a fixed size.
constexpr std::size_t kChunkFrames = 1024;

void appendUtf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// UTF-16 (WASAPI endpoint ids) -> UTF-8.
template <typename Unit>
std::string utf16ToUtf8(const Unit* text, std::size_t maxUnits) {
    std::string out;
    for (std::size_t i = 0; i < maxUnits && text[i] != 0; ++i) {
        std::uint32_t cp = static_cast<std::uint32_t>(text[i]) & 0xFFFFu;
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < maxUnits) {
            const std::uint32_t lo = static_cast<std::uint32_t>(text[i + 1]) & 0xFFFFu;
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                ++i;
            }
        }
        appendUtf8(out, cp);
    }
    return out;
}

std::string boundedText(const char* text, std::size_t maxChars) {
    std::size_t n = 0;
    while (n < maxChars && text[n] != '\0') ++n;
    return std::string(text, n);
}

std::string hexBytes(const void* data, std::size_t size) {
    static const char digits[] = "0123456789abcdef";
    const auto* bytes = static_cast<const unsigned char*>(data);
    std::string out;
    out.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(digits[bytes[i] >> 4]);
        out.push_back(digits[bytes[i] & 0x0F]);
    }
    return out;
}

// A text form of a device id that stays the same between runs, so it can be
// saved in a settings file and matched again at the next launch.
std::string deviceIdText(ma_backend backend, const ma_device_id& id) {
    switch (backend) {
        case ma_backend_wasapi:
            return utf16ToUtf8(id.wasapi, sizeof(id.wasapi) / sizeof(id.wasapi[0]));
        case ma_backend_dsound:     return hexBytes(id.dsound, sizeof(id.dsound));
        case ma_backend_winmm:      return "winmm:" + std::to_string(id.winmm);
        case ma_backend_alsa:       return boundedText(id.alsa, sizeof(id.alsa));
        case ma_backend_pulseaudio: return boundedText(id.pulse, sizeof(id.pulse));
        case ma_backend_jack:       return "jack:" + std::to_string(id.jack);
        case ma_backend_coreaudio:  return boundedText(id.coreaudio, sizeof(id.coreaudio));
        case ma_backend_sndio:      return boundedText(id.sndio, sizeof(id.sndio));
        case ma_backend_audio4:     return boundedText(id.audio4, sizeof(id.audio4));
        case ma_backend_oss:        return boundedText(id.oss, sizeof(id.oss));
        case ma_backend_null:       return "null:" + std::to_string(id.nullbackend);
        default:                    return hexBytes(&id, sizeof(id));
    }
}

// The sound systems tried for each kind, in order. Returns the count;
// 0 means "let miniaudio use its own full priority list".
ma_uint32 backendsFor(MiniaudioBackendKind kind, ma_backend out[4]) {
    switch (kind) {
        case MiniaudioBackendKind::Null:
            out[0] = ma_backend_null;
            return 1;
        case MiniaudioBackendKind::System:
#if defined(_WIN32)
            out[0] = ma_backend_wasapi;
            return 1;
#elif defined(__APPLE__)
            out[0] = ma_backend_coreaudio;
            return 1;
#else
            out[0] = ma_backend_pulseaudio;
            out[1] = ma_backend_alsa;
            out[2] = ma_backend_jack;
            return 3;
#endif
        case MiniaudioBackendKind::Auto:
        default:
            return 0;
    }
}

bool initContext(MiniaudioBackendKind kind, ma_context& context, std::string& error) {
    ma_backend backends[4] = {};
    const ma_uint32 count = backendsFor(kind, backends);
    const ma_result rc = ma_context_init(count > 0 ? backends : nullptr, count,
                                         nullptr, &context);
    if (rc != MA_SUCCESS) {
        error = std::string("No sound system is available on this computer (") +
                ma_result_description(rc) + ").";
        return false;
    }
    return true;
}

struct FoundDevice {
    bool         found = false;
    ma_device_id id{};
    std::string  name;
};

// Looks a saved id up among the devices that exist right now.
FoundDevice findDevice(ma_context& context, bool playback, const std::string& wantedId) {
    FoundDevice result;
    ma_device_info* playbackInfos = nullptr;
    ma_device_info* captureInfos  = nullptr;
    ma_uint32 playbackCount = 0, captureCount = 0;
    if (ma_context_get_devices(&context, &playbackInfos, &playbackCount,
                               &captureInfos, &captureCount) != MA_SUCCESS) {
        return result;
    }
    const ma_device_info* infos = playback ? playbackInfos : captureInfos;
    const ma_uint32       count = playback ? playbackCount : captureCount;
    for (ma_uint32 i = 0; i < count; ++i) {
        if (deviceIdText(context.backend, infos[i].id) == wantedId) {
            result.found = true;
            result.id    = infos[i].id;
            result.name  = boundedText(infos[i].name, sizeof(infos[i].name));
            return result;
        }
    }
    return result;
}

} // namespace

struct MiniaudioBackend::Impl {
    ma_context context{};
    ma_device  device{};
    bool       contextReady = false;
    bool       active       = false;

    MiniaudioOpenInfo info;

    // Read by the device callback; set before the device starts.
    AudioIo*    io          = nullptr;
    std::size_t inCount     = 0;   // engine input channels (0..2)
    std::size_t inOffset    = 0;   // first device capture channel used
    std::size_t outOffset   = 0;   // first device playback channel used
    std::size_t outUsed     = 2;   // 1 or 2
    bool        direct      = true;   // device layout == engine layout: no copying
    std::array<float, kChunkFrames * 2> inScratch{};
    std::array<float, kChunkFrames * 2> outScratch{};

    std::atomic<bool> stopping{false};
    std::atomic<bool> lost{false};

    static void dataCallback(ma_device* dev, void* out, const void* in, ma_uint32 frames);
    static void notificationCallback(const ma_device_notification* note);
};

// Runs on the device's real-time thread: no allocation, no locks.
void MiniaudioBackend::Impl::dataCallback(ma_device* dev, void* out,
                                          const void* in, ma_uint32 frames) {
    auto* impl = static_cast<Impl*>(dev->pUserData);
    if (!impl || !impl->io || !out || frames == 0) return;
    hem::audio::AudioIo* io = impl->io;

    if (impl->direct) {
        io->process(static_cast<const float*>(in), static_cast<float*>(out),
                    static_cast<std::size_t>(frames));
        return;
    }

    // The device has more (or fewer) channels than the engine uses: pick
    // the chosen input channels out, and place the stereo mix on the chosen
    // output pair with every other output silent.
    const std::size_t devOut = dev->playback.channels;
    const std::size_t devIn  = (dev->type == ma_device_type_duplex) ? dev->capture.channels : 0;
    const auto* inF  = static_cast<const float*>(in);
    auto*       outF = static_cast<float*>(out);
    const std::size_t inCount = (inF && devIn > 0) ? impl->inCount : 0;

    std::size_t done = 0;
    while (done < frames) {
        const std::size_t n = std::min<std::size_t>(kChunkFrames, frames - done);

        for (std::size_t c = 0; c < inCount; ++c) {
            const float* src = inF + done * devIn + impl->inOffset + c;
            float*       dst = impl->inScratch.data() + c;
            for (std::size_t i = 0; i < n; ++i) dst[i * inCount] = src[i * devIn];
        }
        io->process(inCount > 0 ? impl->inScratch.data() : nullptr,
                    impl->outScratch.data(), n);

        float* dstFrame = outF + done * devOut;
        std::memset(dstFrame, 0, n * devOut * sizeof(float));
        if (impl->outUsed == 2) {
            for (std::size_t i = 0; i < n; ++i) {
                dstFrame[i * devOut + impl->outOffset    ] = impl->outScratch[2 * i];
                dstFrame[i * devOut + impl->outOffset + 1] = impl->outScratch[2 * i + 1];
            }
        } else {
            for (std::size_t i = 0; i < n; ++i) {
                dstFrame[i * devOut + impl->outOffset] =
                    0.5f * (impl->outScratch[2 * i] + impl->outScratch[2 * i + 1]);
            }
        }
        done += n;
    }
}

// Called by miniaudio when the device changes state.
void MiniaudioBackend::Impl::notificationCallback(const ma_device_notification* note) {
    if (!note || !note->pDevice) return;
    auto* impl = static_cast<Impl*>(note->pDevice->pUserData);
    if (!impl) return;
    if (note->type == ma_device_notification_type_stopped && !impl->stopping.load())
        impl->lost.store(true);
}


MiniaudioBackend::MiniaudioBackend(AudioIo& io)
    : io_(io), impl_(std::make_unique<Impl>()) {}

MiniaudioBackend::~MiniaudioBackend() { stop(); }

bool MiniaudioBackend::isOpen() const noexcept { return impl_->active; }
const MiniaudioOpenInfo& MiniaudioBackend::info() const noexcept { return impl_->info; }
bool MiniaudioBackend::consumeDeviceLost() noexcept { return impl_->lost.exchange(false); }

bool MiniaudioBackend::enumerate(MiniaudioBackendKind kind, MiniaudioDeviceList& list,
                                 std::string& error) {
    list = MiniaudioDeviceList{};
    ma_context context{};
    if (!initContext(kind, context, error)) return false;
    list.backendName = ma_get_backend_name(context.backend);

    ma_device_info* playbackInfos = nullptr;
    ma_device_info* captureInfos  = nullptr;
    ma_uint32 playbackCount = 0, captureCount = 0;
    const ma_result rc = ma_context_get_devices(&context, &playbackInfos, &playbackCount,
                                                &captureInfos, &captureCount);
    if (rc != MA_SUCCESS) {
        error = std::string("The sound devices could not be listed (") +
                ma_result_description(rc) + ").";
        ma_context_uninit(&context);
        return false;
    }
    const auto copy = [&](const ma_device_info* infos, ma_uint32 count,
                          std::vector<MiniaudioDeviceInfo>& out) {
        for (ma_uint32 i = 0; i < count; ++i) {
            MiniaudioDeviceInfo d;
            d.id        = deviceIdText(context.backend, infos[i].id);
            d.name      = boundedText(infos[i].name, sizeof(infos[i].name));
            d.isDefault = infos[i].isDefault != MA_FALSE;
            out.push_back(std::move(d));
        }
    };
    copy(playbackInfos, playbackCount, list.outputs);
    copy(captureInfos, captureCount, list.inputs);
    ma_context_uninit(&context);
    return true;
}

bool MiniaudioBackend::start() {
    return open(MiniaudioOpenParams{});
}

bool MiniaudioBackend::open(const MiniaudioOpenParams& params) {
    stop();
    Impl& d = *impl_;
    err_.clear();
    d.info = MiniaudioOpenInfo{};
    d.lost.store(false);
    d.stopping.store(false);

    if (!initContext(params.kind, d.context, err_)) return false;
    d.contextReady = true;
    const auto failWith = [&](const std::string& message) {
        if (d.contextReady) {
            ma_context_uninit(&d.context);
            d.contextReady = false;
        }
        err_ = message;
        return false;
    };

    // Resolve the chosen devices among the ones that exist right now.
    FoundDevice outDev, inDev;
    if (!params.outputId.empty()) {
        outDev = findDevice(d.context, true, params.outputId);
        if (!outDev.found)
            return failWith("The chosen output device is not connected.");
    }
    const int wantInputs = std::clamp(params.inputChannels, 0, 2);
    if (wantInputs > 0 && !params.inputId.empty()) {
        inDev = findDevice(d.context, false, params.inputId);
        if (!inDev.found)
            return failWith("The chosen input device is not connected.");
    }
    if (params.inputChannelOffset < 0 || params.outputChannelOffset < 0)
        return failWith("A channel number below 1 was asked for.");

    const ma_share_mode share = (params.shareMode == MiniaudioShareMode::Exclusive)
                              ? ma_share_mode_exclusive : ma_share_mode_shared;
    const auto periodFrames = static_cast<ma_uint32>(
        params.bufferFrames > 0 ? static_cast<std::size_t>(params.bufferFrames)
                                : io_.blockSize());

    // Channel count 0 asks for the device's own layout, so an interface
    // with more than two channels exposes all of them for channel picking.
    const auto makeConfig = [&](ma_device_type type) {
        ma_device_config cfg = ma_device_config_init(type);
        cfg.playback.format    = ma_format_f32;
        cfg.playback.channels  = 0;
        cfg.playback.shareMode = share;
        cfg.playback.pDeviceID = outDev.found ? &outDev.id : nullptr;
        if (type == ma_device_type_duplex) {
            cfg.capture.format    = ma_format_f32;
            cfg.capture.channels  = 0;
            cfg.capture.shareMode = share;
            cfg.capture.pDeviceID = inDev.found ? &inDev.id : nullptr;
        }
        cfg.sampleRate           = static_cast<ma_uint32>(io_.sampleRate());
        cfg.periodSizeInFrames   = periodFrames;
        cfg.dataCallback         = &Impl::dataCallback;
        cfg.notificationCallback = &Impl::notificationCallback;
        cfg.pUserData            = &d;
        return cfg;
    };

    // Duplex: capture + playback. A system without an input device will
    // fail duplex init, so we fall back to playback-only.
    bool      duplex = wantInputs > 0;
    ma_result rc     = MA_ERROR;
    if (duplex) {
        ma_device_config cfg = makeConfig(ma_device_type_duplex);
        rc = ma_device_init(&d.context, &cfg, &d.device);
        if (rc != MA_SUCCESS) {
            duplex = false;
            d.info.note += "No usable input device, so this runs playback-only. ";
        }
    }
    if (!duplex) {
        ma_device_config cfg = makeConfig(ma_device_type_playback);
        rc = ma_device_init(&d.context, &cfg, &d.device);
    }
    if (rc != MA_SUCCESS) {
        std::string message = "The sound device could not be opened (";
        message += ma_result_description(rc);
        message += ").";
        if (params.shareMode == MiniaudioShareMode::Exclusive)
            message += " Exclusive mode needs the device to be free: close other programs "
                       "that play sound, and allow exclusive control in the Windows sound "
                       "settings for this device.";
        return failWith(message);
    }

    // Work out how the device's channels map to the engine's.
    const auto devOut = static_cast<int>(d.device.playback.channels);
    const auto devIn  = duplex ? static_cast<int>(d.device.capture.channels) : 0;
    const auto failAfterInit = [&](const std::string& message) {
        ma_device_uninit(&d.device);
        return failWith(message);
    };
    if (devOut < 1) return failAfterInit("The sound device has no output channels.");
    if (params.outputChannelOffset >= devOut)
        return failAfterInit("The output device has " + std::to_string(devOut) +
                             " channel(s); output " +
                             std::to_string(params.outputChannelOffset + 1) +
                             " does not exist.");
    int inUsed = 0;
    if (duplex) {
        if (params.inputChannelOffset >= devIn)
            return failAfterInit("The input device has " + std::to_string(devIn) +
                                 " channel(s); input " +
                                 std::to_string(params.inputChannelOffset + 1) +
                                 " does not exist.");
        inUsed = std::min(wantInputs, devIn - params.inputChannelOffset);
    }
    const int outUsed = std::min(2, devOut - params.outputChannelOffset);

    d.io        = &io_;
    d.inCount   = static_cast<std::size_t>(inUsed);
    d.inOffset  = static_cast<std::size_t>(params.inputChannelOffset);
    d.outOffset = static_cast<std::size_t>(params.outputChannelOffset);
    d.outUsed   = static_cast<std::size_t>(outUsed);
    d.direct    = devOut == 2 && params.outputChannelOffset == 0 &&
                  (!duplex || (devIn == inUsed && params.inputChannelOffset == 0));
    io_.setInputChannels(inUsed);

    // What was actually negotiated.
    d.info.backendName = ma_get_backend_name(d.context.backend);
    d.info.outputName  = boundedText(d.device.playback.name, sizeof(d.device.playback.name));
    if (duplex)
        d.info.inputName = boundedText(d.device.capture.name, sizeof(d.device.capture.name));
    d.info.exclusive        = d.device.playback.shareMode == ma_share_mode_exclusive;
    d.info.sampleRate       = static_cast<double>(d.device.sampleRate);
    d.info.deviceSampleRate = static_cast<double>(d.device.playback.internalSampleRate);
    d.info.bufferFrames     = static_cast<int>(d.device.playback.internalPeriodSizeInFrames);
    d.info.periods          = static_cast<int>(d.device.playback.internalPeriods);
    d.info.inputChannels    = inUsed;
    d.info.outputChannels   = outUsed;
    d.info.deviceInputChannels  = devIn;
    d.info.deviceOutputChannels = devOut;
    const auto latencyFrames = [&](ma_uint32 period, ma_uint32 periods, ma_uint32 rate) {
        if (rate == 0) return 0;
        const double frames = static_cast<double>(period) * static_cast<double>(periods) *
                              d.info.sampleRate / static_cast<double>(rate);
        return static_cast<int>(std::lround(frames));
    };
    d.info.outputLatencyFrames = latencyFrames(d.device.playback.internalPeriodSizeInFrames,
                                               d.device.playback.internalPeriods,
                                               d.device.playback.internalSampleRate);
    if (duplex)
        d.info.inputLatencyFrames = latencyFrames(d.device.capture.internalPeriodSizeInFrames,
                                                  d.device.capture.internalPeriods,
                                                  d.device.capture.internalSampleRate);
    if (inUsed < wantInputs && duplex)
        d.info.note += "Recording from " + std::to_string(inUsed) + " input channel(s). ";
    if (outUsed == 1)
        d.info.note += "Only one output channel is available there, so left and right are "
                       "mixed to mono. ";
    if (params.shareMode == MiniaudioShareMode::Exclusive && !d.info.exclusive)
        d.info.note += "The device opened in shared mode, not exclusive. ";

    rc = ma_device_start(&d.device);
    if (rc != MA_SUCCESS) {
        d.stopping.store(true);
        return failAfterInit(std::string("The sound device opened but would not start (") +
                             ma_result_description(rc) + ").");
    }
    d.active = true;
    return true;
}

void MiniaudioBackend::stop() {
    if (!impl_) return;
    Impl& d = *impl_;
    if (d.active) {
        d.stopping.store(true);
        ma_device_uninit(&d.device);
        d.active = false;
    }
    if (d.contextReady) {
        ma_context_uninit(&d.context);
        d.contextReady = false;
    }
}

bool decodeAudioFile(const std::string& path, hem::project::WavBuffer& out, std::string* error) {
    out = hem::project::WavBuffer{};
    out.numChannels = 0;
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 0, 0);   // native channels + rate
    ma_decoder dec;
#if defined(_WIN32)
    std::wstring wpath;
    {
        const int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        if (n > 0) {
            wpath.assign(static_cast<std::size_t>(n - 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), n);
        }
    }
    const ma_result rc = ma_decoder_init_file_w(wpath.c_str(), &cfg, &dec);
#else
    const ma_result rc = ma_decoder_init_file(path.c_str(), &cfg, &dec);
#endif
    if (rc != MA_SUCCESS) {
        if (error) *error = std::string("could not read this audio file (") + ma_result_description(rc) + ")";
        return false;
    }
    const int ch = static_cast<int>(dec.outputChannels);
    const int sr = static_cast<int>(dec.outputSampleRate);
    if (ch <= 0 || sr <= 0) {
        ma_decoder_uninit(&dec);
        if (error) *error = "the file has no audio channels";
        return false;
    }
    out.numChannels = ch;
    out.sampleRate  = sr;
    out.channels.assign(static_cast<std::size_t>(ch), {});
    ma_uint64 total = 0;
    if (ma_decoder_get_length_in_pcm_frames(&dec, &total) == MA_SUCCESS && total > 0)
        for (auto& c : out.channels) c.reserve(static_cast<std::size_t>(total));
    std::vector<float> chunk(static_cast<std::size_t>(4096) * static_cast<std::size_t>(ch));
    for (;;) {
        ma_uint64 got = 0;
        const ma_result r = ma_decoder_read_pcm_frames(&dec, chunk.data(), 4096, &got);
        for (ma_uint64 f = 0; f < got; ++f)
            for (int c = 0; c < ch; ++c)
                out.channels[static_cast<std::size_t>(c)].push_back(
                    chunk[static_cast<std::size_t>(f) * static_cast<std::size_t>(ch) + static_cast<std::size_t>(c)]);
        if (r != MA_SUCCESS || got < 4096) break;
    }
    ma_decoder_uninit(&dec);
    if (out.numFrames() == 0) {
        out.numChannels = 0;
        if (error) *error = "the file decoded to no audio";
        return false;
    }
    return true;
}

} // namespace hem::audio
