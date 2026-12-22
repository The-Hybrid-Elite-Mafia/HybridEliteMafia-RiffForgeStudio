// HemTestGain.vst3 -- test fixture, built from source with the Steinberg SDK.
//
// A deliberately tiny, fully predictable effect so the host gates can check
// exact numbers: output = input * (2 * Gain). It is a "two-piece" plugin
// (audio part + separate control part), offers three variants (stereo,
// stereo with 64 samples of latency, mono-only), saves and restores its
// state, and reports back through an output parameter whether the control
// part managed to reach the audio part via the host.

#include "HemTestIds.hpp"

#include "base/source/fstreamer.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "public.sdk/source/main/pluginfactory.h"
#include "public.sdk/source/vst/vstaudioeffect.h"
#include "public.sdk/source/vst/vsteditcontroller.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

using namespace Steinberg;
namespace fx = hem::test::fixture;

const FUID kGainUid(0x48454D54, 0x4741494E, 0x50524F43, 0x00000001);
const FUID kGainLatencyUid(0x48454D54, 0x4741494E, 0x50524F43, 0x00000002);
const FUID kGainMonoUid(0x48454D54, 0x4741494E, 0x50524F43, 0x00000003);
const FUID kGainControllerUid(0x48454D54, 0x4741494E, 0x4354524C, 0x00000001);
const FUID kDelayControllerUid(0x48454D54, 0x4741494E, 0x4354524C, 0x00000002);

constexpr char kHelloMessage[] = "HemHello";

// ---- audio part ------------------------------------------------------------

class GainProcessor final : public Vst::AudioEffect {
public:
    enum class Variant { Stereo, Latency, Mono };

    explicit GainProcessor(Variant variant) : variant_(variant) {
        setControllerClass(variant == Variant::Latency ? kDelayControllerUid : kGainControllerUid);
    }

    static FUnknown* createStereo(void*) {
        return static_cast<Vst::IAudioProcessor*>(new GainProcessor(Variant::Stereo));
    }
    static FUnknown* createLatency(void*) {
        return static_cast<Vst::IAudioProcessor*>(new GainProcessor(Variant::Latency));
    }
    static FUnknown* createMono(void*) {
        return static_cast<Vst::IAudioProcessor*>(new GainProcessor(Variant::Mono));
    }

    tresult PLUGIN_API initialize(FUnknown* context) override {
        if (refuseToStart()) return kResultFalse;
        const tresult result = AudioEffect::initialize(context);
        if (result != kResultOk) return result;
        addAudioInput(STR16("In"), arrangement());
        addAudioOutput(STR16("Out"), arrangement());
        return kResultOk;
    }

    // Only the variant's own layout is accepted (so the mono variant really
    // does refuse the host's request for stereo).
    tresult PLUGIN_API setBusArrangements(Vst::SpeakerArrangement* inputs, int32 numIns,
                                          Vst::SpeakerArrangement* outputs,
                                          int32 numOuts) override {
        if (numIns == 1 && numOuts == 1 && inputs[0] == arrangement() &&
            outputs[0] == arrangement())
            return kResultOk;
        return kResultFalse;
    }

    uint32 PLUGIN_API getLatencySamples() override {
        return variant_ == Variant::Latency ? static_cast<uint32>(latency_) : 0;
    }

    tresult PLUGIN_API setActive(TBool state) override {
        // A new delay takes effect when the host switches the plugin off and on.
        if (state) latency_ = fx::latencyOf(wantedDelay_.load(std::memory_order_relaxed));
        for (auto& line : delay_) line.assign(static_cast<std::size_t>(latency_), 0.0f);
        delayPos_ = 0;
        return AudioEffect::setActive(state);
    }

    tresult PLUGIN_API process(Vst::ProcessData& data) override {
        if (data.inputParameterChanges != nullptr) {
            const int32 count = data.inputParameterChanges->getParameterCount();
            for (int32 i = 0; i < count; ++i) {
                Vst::IParamValueQueue* queue = data.inputParameterChanges->getParameterData(i);
                if (queue == nullptr) continue;
                int32           offset = 0;
                Vst::ParamValue value  = 0.0;
                if (queue->getPoint(queue->getPointCount() - 1, offset, value) != kResultOk)
                    continue;
                if (queue->getParameterId() == fx::kGainParam)
                    gain_.store(value, std::memory_order_relaxed);
                if (queue->getParameterId() == fx::kDelayParam)
                    wantedDelay_.store(value, std::memory_order_relaxed);
            }
        }
        if (data.outputParameterChanges != nullptr) {
            // Tells the control part, which asks the host for a restart.
            if (variant_ == Variant::Latency)
                report(data, fx::kDelayReportParam, wantedDelay_.load(std::memory_order_relaxed));
            report(data, fx::kConnectedParam,
                   connected_.load(std::memory_order_relaxed) ? 1.0 : 0.0);
            if (const Vst::ProcessContext* ctx = data.processContext; ctx != nullptr) {
                report(data, fx::kCtxTempoParam, ctx->tempo / 1000.0);
                report(data, fx::kCtxNumeratorParam, ctx->timeSigNumerator / 100.0);
                report(data, fx::kCtxDenominatorParam, ctx->timeSigDenominator / 100.0);
                report(data, fx::kCtxPlayingParam,
                       (ctx->state & Vst::ProcessContext::kPlaying) != 0 ? 1.0 : 0.0);
                report(data, fx::kCtxRecordingParam,
                       (ctx->state & Vst::ProcessContext::kRecording) != 0 ? 1.0 : 0.0);
                report(data, fx::kCtxSamplesParam,
                       static_cast<double>(ctx->projectTimeSamples) / fx::kCtxSamplesScale);
                report(data, fx::kCtxQuartersParam, ctx->projectTimeMusic / 1.0e6);
            }
        }
        if (data.numSamples <= 0 || data.numInputs < 1 || data.numOutputs < 1)
            return kResultOk;

        const float gain     = fx::gainMultiplier(gain_.load(std::memory_order_relaxed));
        const int32 channels = std::min<int32>(
            {data.inputs[0].numChannels, data.outputs[0].numChannels, kMaxChannels});
        for (int32 c = 0; c < channels; ++c) {
            const float* in  = data.inputs[0].channelBuffers32[c];
            float*       out = data.outputs[0].channelBuffers32[c];
            if (variant_ != Variant::Latency || latency_ == 0) {
                for (int32 i = 0; i < data.numSamples; ++i) out[i] = in[i] * gain;
                continue;
            }
            auto&       line = delay_[static_cast<std::size_t>(c)];
            std::size_t pos  = delayPos_;
            for (int32 i = 0; i < data.numSamples; ++i) {
                const float delayed = line[pos];
                line[pos] = in[i];
                out[i]    = delayed * gain;
                pos       = (pos + 1) % line.size();
            }
        }
        if (variant_ == Variant::Latency && latency_ > 0)
            delayPos_ = (delayPos_ + static_cast<std::size_t>(data.numSamples)) %
                        static_cast<std::size_t>(latency_);
        return kResultOk;
    }

    tresult PLUGIN_API setState(IBStream* state) override {
        IBStreamer streamer(state, kLittleEndian);
        double     gain = 0.0;
        if (!streamer.readDouble(gain)) return kResultFalse;
        gain_.store(std::clamp(gain, 0.0, 1.0), std::memory_order_relaxed);
        double delay = 0.0;   // states saved before the delay knob existed end here
        if (streamer.readDouble(delay))
            wantedDelay_.store(std::clamp(delay, 0.0, 1.0), std::memory_order_relaxed);
        return kResultOk;
    }

    tresult PLUGIN_API getState(IBStream* state) override {
        IBStreamer streamer(state, kLittleEndian);
        return streamer.writeDouble(gain_.load(std::memory_order_relaxed)) &&
                       streamer.writeDouble(wantedDelay_.load(std::memory_order_relaxed))
                   ? kResultOk
                   : kResultFalse;
    }

    // Message from the control part, delivered through the host.
    tresult PLUGIN_API notify(Vst::IMessage* message) override {
        if (message != nullptr && std::strcmp(message->getMessageID(), kHelloMessage) == 0) {
            connected_.store(true, std::memory_order_relaxed);
            return kResultOk;
        }
        return AudioEffect::notify(message);
    }

private:
    static constexpr int32 kMaxChannels = 2;

    // Stands in for a plugin that will not open a second copy of itself.
    static bool refuseToStart() {
#ifdef _WIN32
        char value[8];
        return GetEnvironmentVariableA(fx::kRefuseEnv, value, sizeof value) > 0;
#else
        const char* value = std::getenv(fx::kRefuseEnv);
        return value != nullptr && *value != '\0';
#endif
    }

    static void report(Vst::ProcessData& data, Vst::ParamID id, double value) {
        int32 index = 0;
        if (Vst::IParamValueQueue* queue =
                data.outputParameterChanges->addParameterData(id, index))
            queue->addPoint(0, value, index);
    }

    Vst::SpeakerArrangement arrangement() const {
        return variant_ == Variant::Mono ? Vst::SpeakerArr::kMono : Vst::SpeakerArr::kStereo;
    }

    Variant             variant_;
    std::atomic<double> gain_{fx::kGainDefault};
    std::atomic<bool>   connected_{false};
    std::atomic<double> wantedDelay_{fx::kDelayDefault};
    int                 latency_ = fx::kGainLatency;
    std::array<std::vector<float>, kMaxChannels> delay_{};
    std::size_t delayPos_ = 0;
};

// ---- control part ----------------------------------------------------------

class GainController : public Vst::EditController {
public:
    static FUnknown* create(void*) {
        return static_cast<Vst::IEditController*>(new GainController());
    }

    tresult PLUGIN_API initialize(FUnknown* context) override {
        const tresult result = EditController::initialize(context);
        if (result != kResultOk) return result;
        parameters.addParameter(STR16("Gain"), STR16("x"), 0, fx::kGainDefault,
                                Vst::ParameterInfo::kCanAutomate,
                                static_cast<int32>(fx::kGainParam));
        parameters.addParameter(STR16("Connected"), nullptr, 1, 0.0,
                                Vst::ParameterInfo::kIsReadOnly,
                                static_cast<int32>(fx::kConnectedParam));
        parameters.addParameter(STR16("Tint"), nullptr, 0, 0.0, Vst::ParameterInfo::kNoFlags,
                                static_cast<int32>(fx::kTintParam));
        const Vst::ParamID reported[] = {
            fx::kCtxTempoParam,   fx::kCtxNumeratorParam, fx::kCtxDenominatorParam,
            fx::kCtxPlayingParam, fx::kCtxRecordingParam, fx::kCtxSamplesParam,
            fx::kCtxQuartersParam};
        for (const Vst::ParamID id : reported)
            parameters.addParameter(STR16("Song position report"), nullptr, 0, 0.0,
                                    Vst::ParameterInfo::kIsReadOnly, static_cast<int32>(id));
        return kResultOk;
    }

    // The host hands over the audio part's state so the controls match it.
    tresult PLUGIN_API setComponentState(IBStream* state) override {
        IBStreamer streamer(state, kLittleEndian);
        double     gain = 0.0;
        if (!streamer.readDouble(gain)) return kResultFalse;
        setParamNormalized(fx::kGainParam, gain);
        return kResultOk;
    }

    // The control part's own state: the Tint value.
    tresult PLUGIN_API getState(IBStream* state) override {
        IBStreamer streamer(state, kLittleEndian);
        return streamer.writeDouble(getParamNormalized(fx::kTintParam)) ? kResultOk
                                                                         : kResultFalse;
    }

    tresult PLUGIN_API setState(IBStream* state) override {
        IBStreamer streamer(state, kLittleEndian);
        double     tint = 0.0;
        if (!streamer.readDouble(tint)) return kResultFalse;
        setParamNormalized(fx::kTintParam, tint);
        return kResultOk;
    }

    // Greet the audio part as soon as the host has connected the two.
    tresult PLUGIN_API connect(Vst::IConnectionPoint* other) override {
        const tresult result = EditController::connect(other);
        if (result == kResultOk) {
            if (IPtr<Vst::IMessage> message = owned(allocateMessage())) {
                message->setMessageID(kHelloMessage);
                sendMessage(message);
            }
        }
        return result;
    }
};

// HemTestGain Latency: the same controls plus the delay knob.
class DelayController final : public GainController {
public:
    static FUnknown* create(void*) {
        return static_cast<Vst::IEditController*>(new DelayController());
    }

    tresult PLUGIN_API initialize(FUnknown* context) override {
        const tresult result = GainController::initialize(context);
        if (result != kResultOk) return result;
        parameters.addParameter(STR16("Delay"), nullptr, 0, fx::kDelayDefault,
                                Vst::ParameterInfo::kNoFlags,
                                static_cast<int32>(fx::kDelayParam));
        parameters.addParameter(STR16("Delay report"), nullptr, 0, fx::kDelayDefault,
                                Vst::ParameterInfo::kIsReadOnly,
                                static_cast<int32>(fx::kDelayReportParam));
        return kResultOk;
    }

    tresult PLUGIN_API setComponentState(IBStream* state) override {
        const tresult result = GainController::setComponentState(state);
        IBStreamer    streamer(state, kLittleEndian);
        double        delay = 0.0;   // follows the gain in the audio part's state
        if (result == kResultOk && streamer.readDouble(delay)) {
            setParamNormalized(fx::kDelayParam, delay);
            setParamNormalized(fx::kDelayReportParam, delay);
        }
        return result;
    }

    // The audio part's delay changed: ask the host to switch it off and on.
    tresult PLUGIN_API setParamNormalized(Vst::ParamID id, Vst::ParamValue value) override {
        const bool newDelay = id == fx::kDelayReportParam && value != getParamNormalized(id);
        const tresult result = EditController::setParamNormalized(id, value);
        if (newDelay && componentHandler) componentHandler->restartComponent(Vst::kLatencyChanged);
        return result;
    }
};

} // namespace

// ---- the plugin file's table of contents -----------------------------------

SMTG_EXPORT_SYMBOL Steinberg::IPluginFactory* PLUGIN_API GetPluginFactory() {
    using namespace Steinberg;
    if (gPluginFactory != nullptr) {
        gPluginFactory->addRef();
        return gPluginFactory;
    }
    static PFactoryInfo factoryInfo(fx::kVendor, "", "", Vst::kDefaultFactoryFlags);
    gPluginFactory = new CPluginFactory(factoryInfo);

    static PClassInfo2 gainClass(kGainUid.toTUID(), PClassInfo::kManyInstances,
                                 kVstAudioEffectClass, fx::kGainName, Vst::kDistributable,
                                 "Fx", fx::kVendor, "1.0.0", kVstVersionString);
    gPluginFactory->registerClass(&gainClass, &GainProcessor::createStereo);

    static PClassInfo2 latencyClass(kGainLatencyUid.toTUID(), PClassInfo::kManyInstances,
                                    kVstAudioEffectClass, fx::kGainLatencyName,
                                    Vst::kDistributable, "Fx|Delay", fx::kVendor, "1.0.0",
                                    kVstVersionString);
    gPluginFactory->registerClass(&latencyClass, &GainProcessor::createLatency);

    static PClassInfo2 monoClass(kGainMonoUid.toTUID(), PClassInfo::kManyInstances,
                                 kVstAudioEffectClass, fx::kGainMonoName, Vst::kDistributable,
                                 "Fx|Mono", fx::kVendor, "1.0.0", kVstVersionString);
    gPluginFactory->registerClass(&monoClass, &GainProcessor::createMono);

    static PClassInfo2 controllerClass(kGainControllerUid.toTUID(), PClassInfo::kManyInstances,
                                       kVstComponentControllerClass, "HemTestGain Controller",
                                       0, "", fx::kVendor, "1.0.0", kVstVersionString);
    gPluginFactory->registerClass(&controllerClass, &GainController::create);

    static PClassInfo2 delayControllerClass(kDelayControllerUid.toTUID(), PClassInfo::kManyInstances,
                                            kVstComponentControllerClass,
                                            "HemTestGain Latency Controller", 0, "", fx::kVendor,
                                            "1.0.0", kVstVersionString);
    gPluginFactory->registerClass(&delayControllerClass, &DelayController::create);
    return gPluginFactory;
}
