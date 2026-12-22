#include "vst/Vst3Plugin.hpp"

#include "vst/Vst3EditorWindow.hpp"
#include "vst/Vst3Module.hpp"
#include "vst/Vst3Scanner.hpp"

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstmessage.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/vstspeaker.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/utility/stringconvert.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

namespace hem::vst {

namespace sb = Steinberg;
namespace sv = Steinberg::Vst;

namespace {

constexpr std::size_t kParamQueueCapacity = 4096;   // UI -> audio parameter changes
constexpr std::size_t kMidiQueueCapacity  = 1024;   // UI -> audio notes
constexpr int         kMaxEventsPerBlock  = 2048;
constexpr int         kMaxParamQueues     = 1024;   // distinct parameters per block
constexpr int         kMidiControllers    = 130;    // CC 0..127, aftertouch, pitch bend
constexpr int         kMaxLatencySamples  = 1 << 22;
constexpr int         kMaxBusChannels     = 64;

constexpr std::array<char, 8> kStateMagic = {'H', 'E', 'M', 'V', 'S', 'T', '3', 'S'};
constexpr std::uint32_t       kStateVersion = 1;

std::atomic<int> g_liveInstances{0};

// ---- lock-free single-producer / single-consumer queue -------------------
// All memory is allocated in the constructor. push() is called by one
// thread, peek()/pop() by one other thread.
template <class T>
class SpscQueue {
public:
    explicit SpscQueue(std::size_t capacityPow2)
        : buffer_(capacityPow2), mask_(capacityPow2 - 1) {}

    bool push(const T& item) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail >= buffer_.size()) return false;
        buffer_[head & mask_] = item;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }
    bool peek(T& out) const noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        const std::size_t head = head_.load(std::memory_order_acquire);
        if (head == tail) return false;
        out = buffer_[tail & mask_];
        return true;
    }
    void pop() noexcept {
        tail_.store(tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }

private:
    std::vector<T>           buffer_;
    std::size_t              mask_;
    std::atomic<std::size_t> head_{0};
    std::atomic<std::size_t> tail_{0};
};

struct ParamMessage {
    sv::ParamID    id    = 0;
    sv::ParamValue value = 0.0;
};

// Steinberg's COM-style interfaces deliberately have no virtual destructor
// (plugin and host objects are only ever released through release()), which
// trips -Wnon-virtual-dtor on every class that implements one. None of the
// classes below is ever deleted through an interface pointer.
#if defined(__GNUC__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif

// ---- host objects handed to the plugin -----------------------------------
// They are members of the plugin wrapper and live exactly as long as it
// does, so the COM-style reference count is not used to delete them.

template <class Interface>
sb::tresult queryFor(Interface* self, const sb::TUID iid, void** obj) noexcept {
    if (obj == nullptr) return sb::kInvalidArgument;
    if (sb::FUnknownPrivate::iidEqual(iid, Interface::iid) ||
        sb::FUnknownPrivate::iidEqual(iid, sb::FUnknown::iid)) {
        *obj = self;
        return sb::kResultOk;
    }
    *obj = nullptr;
    return sb::kNoInterface;
}

// The automation points of one parameter inside one audio block. Fixed
// storage: adding a point never allocates.
class RtParamQueue final : public sv::IParamValueQueue {
public:
    static constexpr int kMaxPoints = 16;

    void reset(sv::ParamID id) noexcept {
        id_    = id;
        count_ = 0;
    }
    sv::ParamValue lastValue() const noexcept {
        return count_ > 0 ? values_[static_cast<std::size_t>(count_ - 1)] : 0.0;
    }

    sv::ParamID PLUGIN_API getParameterId() override { return id_; }
    sb::int32 PLUGIN_API getPointCount() override { return count_; }
    sb::tresult PLUGIN_API getPoint(sb::int32 index, sb::int32& sampleOffset,
                                    sv::ParamValue& value) override {
        if (index < 0 || index >= count_) return sb::kResultFalse;
        sampleOffset = offsets_[static_cast<std::size_t>(index)];
        value        = values_[static_cast<std::size_t>(index)];
        return sb::kResultOk;
    }
    sb::tresult PLUGIN_API addPoint(sb::int32 sampleOffset, sv::ParamValue value,
                                    sb::int32& index) override {
        if (sampleOffset < 0) sampleOffset = 0;
        if (count_ > 0) {
            const std::size_t last = static_cast<std::size_t>(count_ - 1);
            // Points stay ordered in time; a point at an offset already
            // present, or one that arrives when the queue is full, replaces
            // the newest value instead of growing the queue.
            if (sampleOffset < offsets_[last]) sampleOffset = offsets_[last];
            if (sampleOffset == offsets_[last] || count_ == kMaxPoints) {
                offsets_[last] = sampleOffset;
                values_[last]  = value;
                index          = count_ - 1;
                return sb::kResultOk;
            }
        }
        const std::size_t slot = static_cast<std::size_t>(count_);
        offsets_[slot] = sampleOffset;
        values_[slot]  = value;
        index          = count_++;
        return sb::kResultOk;
    }

    sb::tresult PLUGIN_API queryInterface(const sb::TUID interfaceId, void** obj) override {
        return queryFor<sv::IParamValueQueue>(this, interfaceId, obj);
    }
    sb::uint32 PLUGIN_API addRef() override { return 1; }
    sb::uint32 PLUGIN_API release() override { return 1; }

private:
    sv::ParamID id_    = 0;
    sb::int32   count_ = 0;
    std::array<sb::int32, kMaxPoints>      offsets_{};
    std::array<sv::ParamValue, kMaxPoints> values_{};
};

// All parameter changes of one audio block. Fixed storage.
class RtParamChanges final : public sv::IParameterChanges {
public:
    void prepare(int maxQueues) { queues_.assign(static_cast<std::size_t>(maxQueues), {}); used_ = 0; }
    void clear() noexcept { used_ = 0; }
    bool full() const noexcept { return used_ >= static_cast<sb::int32>(queues_.size()); }
    int  count() const noexcept { return used_; }
    RtParamQueue& queue(int index) noexcept { return queues_[static_cast<std::size_t>(index)]; }

    RtParamQueue* find(sv::ParamID id) noexcept {
        for (sb::int32 i = 0; i < used_; ++i)
            if (queues_[static_cast<std::size_t>(i)].getParameterId() == id)
                return &queues_[static_cast<std::size_t>(i)];
        return nullptr;
    }
    // False when the block already carries as many different parameters as
    // there is room for.
    bool add(sv::ParamID id, sb::int32 sampleOffset, sv::ParamValue value) noexcept {
        sb::int32 index = 0;
        sv::IParamValueQueue* q = addParameterData(id, index);
        if (q == nullptr) return false;
        return q->addPoint(sampleOffset, value, index) == sb::kResultOk;
    }

    sb::int32 PLUGIN_API getParameterCount() override { return used_; }
    sv::IParamValueQueue* PLUGIN_API getParameterData(sb::int32 index) override {
        if (index < 0 || index >= used_) return nullptr;
        return &queues_[static_cast<std::size_t>(index)];
    }
    sv::IParamValueQueue* PLUGIN_API addParameterData(const sv::ParamID& id,
                                                      sb::int32& index) override {
        for (sb::int32 i = 0; i < used_; ++i) {
            if (queues_[static_cast<std::size_t>(i)].getParameterId() == id) {
                index = i;
                return &queues_[static_cast<std::size_t>(i)];
            }
        }
        if (full()) return nullptr;
        index = used_++;
        queues_[static_cast<std::size_t>(index)].reset(id);
        return &queues_[static_cast<std::size_t>(index)];
    }

    sb::tresult PLUGIN_API queryInterface(const sb::TUID interfaceId, void** obj) override {
        return queryFor<sv::IParameterChanges>(this, interfaceId, obj);
    }
    sb::uint32 PLUGIN_API addRef() override { return 1; }
    sb::uint32 PLUGIN_API release() override { return 1; }

private:
    std::vector<RtParamQueue> queues_;
    sb::int32                 used_ = 0;
};

// The note events of one audio block. Fixed storage.
class RtEventList final : public sv::IEventList {
public:
    void prepare(int capacity) { events_.assign(static_cast<std::size_t>(capacity), sv::Event{}); count_ = 0; }
    void clear() noexcept { count_ = 0; }

    sb::int32 PLUGIN_API getEventCount() override { return count_; }
    sb::tresult PLUGIN_API getEvent(sb::int32 index, sv::Event& e) override {
        if (index < 0 || index >= count_) return sb::kResultFalse;
        e = events_[static_cast<std::size_t>(index)];
        return sb::kResultOk;
    }
    sb::tresult PLUGIN_API addEvent(sv::Event& e) override {
        if (count_ >= static_cast<sb::int32>(events_.size())) return sb::kResultFalse;
        events_[static_cast<std::size_t>(count_++)] = e;
        return sb::kResultOk;
    }

    sb::tresult PLUGIN_API queryInterface(const sb::TUID interfaceId, void** obj) override {
        return queryFor<sv::IEventList>(this, interfaceId, obj);
    }
    sb::uint32 PLUGIN_API addRef() override { return 1; }
    sb::uint32 PLUGIN_API release() override { return 1; }

private:
    std::vector<sv::Event> events_;
    sb::int32              count_ = 0;
};

std::string describeResult(sb::tresult r) {
    if (r == sb::kResultFalse)     return "the plugin answered 'no'";
    if (r == sb::kInvalidArgument) return "the plugin rejected the settings";
    if (r == sb::kNotImplemented)  return "the plugin does not implement this";
    if (r == sb::kInternalError)   return "the plugin reported an internal error";
    if (r == sb::kNotInitialized)  return "the plugin says it is not initialised";
    if (r == sb::kOutOfMemory)     return "the plugin ran out of memory";
    return "plugin error code " + std::to_string(static_cast<long long>(r));
}

void copyOrSilence(const float* in, float* out, int n) noexcept {
    if (in == nullptr) {
        std::memset(out, 0, static_cast<std::size_t>(n) * sizeof(float));
    } else if (in != out) {
        std::memmove(out, in, static_cast<std::size_t>(n) * sizeof(float));
    }
}

} // namespace

// =============================================================================

struct Vst3Plugin::Impl final : public sv::IComponentHandler {
    // ---- identity ----------------------------------------------------------
    std::string           name;
    std::string           vendor;
    std::string           classUid;
    std::filesystem::path modulePath;
    bool                  isInstrument = false;
    bool                  acceptsMidi  = false;

    // ---- the plugin (UI thread owns these) --------------------------------
    detail::ModulePtr                binary;        // keeps the .vst3 loaded
    sb::IPtr<sv::IComponent>         component;
    sb::IPtr<sv::IAudioProcessor>    processor;
    sb::IPtr<sv::IEditController>    controller;
    sb::IPtr<sv::IConnectionPoint>   componentPoint;
    sb::IPtr<sv::IConnectionPoint>   controllerPoint;
    bool singleComponent       = false;   // controller is the component itself
    bool componentInitialized  = false;
    bool controllerInitialized = false;
    bool connected             = false;
    bool active                = false;
    std::unique_ptr<detail::EditorWindow> editor;

    // ---- settings ----------------------------------------------------------
    hem::vst::ProcessSetup setup;
    std::atomic<int>          latency{0};
    std::atomic<std::int64_t> tail{0};
    std::atomic<bool>         bypass{false};
    std::atomic<float>        wet{1.0f};

    // ---- UI <-> audio hand-over (lock-free) -------------------------------
    SpscQueue<ParamMessage> uiParams{kParamQueueCapacity};    // UI -> audio
    SpscQueue<ParamMessage> outParams{kParamQueueCapacity};   // audio -> UI
    SpscQueue<MidiEvent>    uiMidi{kMidiQueueCapacity};       // UI -> audio
    std::atomic<sb::int32>  restartFlags{0};
    // "Do not disturb" handshake: the UI raises `suspended` and waits for
    // `busy` to drop before it reconfigures; the audio thread checks
    // `suspended` after raising `busy`. Neither side ever blocks the other.
    std::atomic<bool> suspended{true};
    std::atomic<bool> busy{false};
    // CC / pitch-bend / aftertouch -> parameter table, filled on the UI
    // thread (the plugin's mapping interface is UI-only), read by audio.
    std::unique_ptr<std::atomic<sv::ParamID>[]> midiMap;

    // ---- audio-thread state (touched by the UI only while suspended) ------
    int mainInChannels  = 0;
    int mainOutChannels = 0;
    std::vector<sv::AudioBusBuffers>  inBuses, outBuses;
    std::vector<std::vector<float*>>  inPointers, outPointers;
    std::vector<std::vector<float>>   inBuffers, outBuffers;
    std::vector<float>                zeroBuffer, scratchBuffer;
    std::vector<float>                dryL, dryR;       // one block of (delayed) dry signal
    std::vector<float>                delayL, delayR;   // latency-length ring for the dry path
    std::size_t                       delayPos = 0;
    sv::ProcessData                   data{};
    sv::ProcessContext                context{};
    RtParamChanges                    inChanges, outChanges;
    RtEventList                       inEvents, outEvents;
    float                             mix = 1.0f;       // wet amount currently applied
    bool                              snapMix = true;   // first block: no fade
    std::int64_t                      continuousSamples = 0;

    Impl() = default;
    virtual ~Impl() { teardown(); }
    Impl(const Impl&)            = delete;
    Impl& operator=(const Impl&) = delete;

    // ---- IComponentHandler (called by the plugin on the UI thread) --------
    sb::tresult PLUGIN_API beginEdit(sv::ParamID) override { return sb::kResultOk; }
    sb::tresult PLUGIN_API performEdit(sv::ParamID id, sv::ParamValue value) override {
        // The user moved a control in the plugin's editor: send it to audio.
        return uiParams.push({id, value}) ? sb::kResultOk : sb::kResultFalse;
    }
    sb::tresult PLUGIN_API endEdit(sv::ParamID) override { return sb::kResultOk; }
    sb::tresult PLUGIN_API restartComponent(sb::int32 flags) override {
        restartFlags.fetch_or(flags, std::memory_order_acq_rel);   // carried out in idle()
        return sb::kResultOk;
    }
    sb::tresult PLUGIN_API queryInterface(const sb::TUID interfaceId, void** obj) override {
        return queryFor<sv::IComponentHandler>(this, interfaceId, obj);
    }
    sb::uint32 PLUGIN_API addRef() override { return 1; }
    sb::uint32 PLUGIN_API release() override { return 1; }

    // ---- UI-thread helpers -------------------------------------------------
    void suspendAudio() noexcept {
        suspended.store(true, std::memory_order_seq_cst);
        while (busy.load(std::memory_order_seq_cst)) std::this_thread::yield();
    }
    void resumeAudio() noexcept { suspended.store(false, std::memory_order_seq_cst); }

    bool load(const std::filesystem::path& path, const std::string& uidText,
              std::string& error);
    bool activate(const hem::vst::ProcessSetup& newSetup, std::string& error);
    void deactivate() noexcept;
    void teardown() noexcept;
    void rebuildMidiMap();
    void syncControllerFromComponent();
    void deliverWaitingParams() noexcept;

    // ---- audio-thread helpers ----------------------------------------------
    void processChunk(const float* inL, const float* inR, float* outL, float* outR, int n,
                      const TransportInfo& t, int chunkStart, int totalFrames,
                      const MidiEvent* events, int numEvents) noexcept;
    void gatherChanges(int n, int chunkStart, int totalFrames, const MidiEvent* events,
                       int numEvents, bool notesOffOnly) noexcept;
    void addEvent(const MidiEvent& e, int offset, bool notesOffOnly) noexcept;
    void fillContext(const TransportInfo& t, int chunkStart) noexcept;
    void forwardOutputChanges() noexcept;
    void flushWithoutAudio(int chunkStart, int totalFrames, const MidiEvent* events,
                           int numEvents) noexcept;
    void runEmptyBlock() noexcept;
    void delayedDry(const float* in, std::vector<float>& ring, float* out, int n,
                    std::size_t pos) noexcept;
};

#if defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif

// ---- loading ---------------------------------------------------------------

bool Vst3Plugin::Impl::load(const std::filesystem::path& path, const std::string& uidText,
                            std::string& error) {
    modulePath = path;
    classUid   = uidText;

    std::string loadError;
    binary = detail::acquireModule(path, loadError);
    if (!binary) {
        error = "Could not load " + pathToUtf8(path) + ": " + loadError;
        return false;
    }
    const auto uid = VST3::UID::fromString(uidText);
    if (!uid) {
        error = "'" + uidText + "' is not a valid plugin ID (32 hex digits expected)";
        return false;
    }

    const auto& factory = binary->getFactory();
    bool found = false;
    for (const auto& info : factory.classInfos()) {
        if (info.category() != kVstAudioEffectClass || !(info.ID() == *uid)) continue;
        name   = info.name();
        vendor = info.vendor().empty() ? factory.info().vendor() : info.vendor();
        const auto& cats = info.subCategories();
        isInstrument =
            std::find(cats.begin(), cats.end(), std::string("Instrument")) != cats.end();
        found = true;
        break;
    }
    if (!found) {
        error = pathToUtf8(path) + " does not contain a plugin with ID " + uidText;
        return false;
    }

    component = factory.createInstance<sv::IComponent>(*uid);
    if (!component) {
        error = name + ": the plugin could not create its audio component";
        return false;
    }
    if (const sb::tresult r = component->initialize(detail::hostContext()); r != sb::kResultOk) {
        error = name + ": the plugin failed to initialise (" + describeResult(r) + ")";
        component = nullptr;
        return false;
    }
    componentInitialized = true;

    processor = sb::FUnknownPtr<sv::IAudioProcessor>(component);
    if (!processor) {
        error = name + ": the plugin has no audio processor";
        return false;
    }

    // The control side is either the same object (one-piece plugin) or a
    // second class the component names.
    if (sb::FUnknownPtr<sv::IEditController> same(component); same) {
        controller      = same;
        singleComponent = true;
    } else {
        sb::TUID controllerId{};
        if (component->getControllerClassId(controllerId) == sb::kResultOk) {
            controller =
                factory.createInstance<sv::IEditController>(VST3::UID::fromTUID(controllerId));
            if (controller) {
                if (controller->initialize(detail::hostContext()) == sb::kResultOk)
                    controllerInitialized = true;
                else
                    controller = nullptr;
            }
        }
    }

    if (controller) {
        controller->setComponentHandler(this);
        if (!singleComponent) {
            componentPoint  = sb::FUnknownPtr<sv::IConnectionPoint>(component);
            controllerPoint = sb::FUnknownPtr<sv::IConnectionPoint>(controller);
            if (componentPoint && controllerPoint) {
                componentPoint->connect(controllerPoint);
                controllerPoint->connect(componentPoint);
                connected = true;
            }
        }
        syncControllerFromComponent();
    }

    acceptsMidi = component->getBusCount(sv::kEvent, sv::kInput) > 0;
    midiMap = std::make_unique<std::atomic<sv::ParamID>[]>(
        static_cast<std::size_t>(16 * kMidiControllers));
    rebuildMidiMap();

    return activate(setup, error);
}

void Vst3Plugin::Impl::syncControllerFromComponent() {
    if (!controller || singleComponent) return;
    sb::MemoryStream stream;
    if (component->getState(&stream) == sb::kResultOk) {
        stream.seek(0, sb::IBStream::kIBSeekSet, nullptr);
        controller->setComponentState(&stream);
    }
}

void Vst3Plugin::Impl::rebuildMidiMap() {
    const std::size_t entries = static_cast<std::size_t>(16 * kMidiControllers);
    sb::FUnknownPtr<sv::IMidiMapping> mapping(controller);
    for (std::size_t i = 0; i < entries; ++i) {
        sv::ParamID id = sv::kNoParamId;
        if (mapping) {
            const auto channel    = static_cast<sb::int16>(i / kMidiControllers);
            const auto controllerNumber =
                static_cast<sv::CtrlNumber>(i % kMidiControllers);
            sv::ParamID mapped = sv::kNoParamId;
            if (mapping->getMidiControllerAssignment(0, channel, controllerNumber, mapped) ==
                sb::kResultTrue)
                id = mapped;
        }
        midiMap[i].store(id, std::memory_order_relaxed);
    }
}

// ---- activation ------------------------------------------------------------

bool Vst3Plugin::Impl::activate(const hem::vst::ProcessSetup& newSetup, std::string& error) {
    setup = newSetup;
    setup.maxBlockSize = std::clamp(setup.maxBlockSize, 1, 1 << 20);
    if (!(setup.sampleRate > 0.0)) {
        error = name + ": the sample rate must be greater than zero";
        return false;
    }
    if (processor->canProcessSampleSize(sv::kSample32) != sb::kResultOk) {
        error = name + ": the plugin cannot process 32-bit float audio";
        return false;
    }

    // -- buses: stereo on the main input and output where the plugin allows
    //    it; side-chain and extra buses stay switched off.
    const sb::int32 numIn  = component->getBusCount(sv::kAudio, sv::kInput);
    const sb::int32 numOut = component->getBusCount(sv::kAudio, sv::kOutput);

    auto readArrangements = [&](sv::BusDirection dir, sb::int32 count) {
        std::vector<sv::SpeakerArrangement> arr(static_cast<std::size_t>(count), 0);
        for (sb::int32 i = 0; i < count; ++i) {
            sv::SpeakerArrangement a = 0;
            if (processor->getBusArrangement(dir, i, a) != sb::kResultOk) {
                sv::BusInfo info{};
                a = 0;
                if (component->getBusInfo(sv::kAudio, dir, i, info) == sb::kResultOk) {
                    const int ch = std::clamp(static_cast<int>(info.channelCount), 0, 63);
                    a = (sv::SpeakerArrangement{1} << ch) - 1;
                }
            }
            arr[static_cast<std::size_t>(i)] = a;
        }
        return arr;
    };
    auto isMain = [&](sv::BusDirection dir, sb::int32 count) {
        if (count <= 0) return false;
        sv::BusInfo info{};
        return component->getBusInfo(sv::kAudio, dir, 0, info) == sb::kResultOk &&
               info.busType == sv::kMain;
    };
    const bool hasMainIn  = isMain(sv::kInput, numIn);
    const bool hasMainOut = isMain(sv::kOutput, numOut);

    auto inArr  = readArrangements(sv::kInput, numIn);
    auto outArr = readArrangements(sv::kOutput, numOut);
    auto wantIn  = inArr;
    auto wantOut = outArr;
    if (hasMainIn)  wantIn[0]  = sv::SpeakerArr::kStereo;
    if (hasMainOut) wantOut[0] = sv::SpeakerArr::kStereo;
    if (wantIn != inArr || wantOut != outArr) {
        // The plugin may refuse (a mono-only effect, say); whatever it ends
        // up with is read back below and the host adapts.
        processor->setBusArrangements(wantIn.empty() ? nullptr : wantIn.data(), numIn,
                                      wantOut.empty() ? nullptr : wantOut.data(), numOut);
        inArr  = readArrangements(sv::kInput, numIn);
        outArr = readArrangements(sv::kOutput, numOut);
    }
    for (sb::int32 i = 0; i < numIn; ++i)
        component->activateBus(sv::kAudio, sv::kInput, i, i == 0 && hasMainIn);
    for (sb::int32 i = 0; i < numOut; ++i)
        component->activateBus(sv::kAudio, sv::kOutput, i, i == 0 && hasMainOut);
    const sb::int32 eventIns = component->getBusCount(sv::kEvent, sv::kInput);
    for (sb::int32 i = 0; i < eventIns; ++i)
        component->activateBus(sv::kEvent, sv::kInput, i, i == 0);

    sv::ProcessSetup ps{};
    ps.processMode        = setup.offline ? sv::kOffline : sv::kRealtime;
    ps.symbolicSampleSize = sv::kSample32;
    ps.maxSamplesPerBlock = setup.maxBlockSize;
    ps.sampleRate         = setup.sampleRate;
    if (const sb::tresult r = processor->setupProcessing(ps);
        r != sb::kResultOk && r != sb::kNotImplemented) {
        error = name + ": the plugin refused the sample rate / block size (" +
                describeResult(r) + ")";
        return false;
    }
    if (const sb::tresult r = component->setActive(true);
        r != sb::kResultOk && r != sb::kNotImplemented) {
        error = name + ": the plugin failed to switch on (" + describeResult(r) + ")";
        return false;
    }
    active = true;

    const int reportedLatency = static_cast<int>(
        std::min<sb::uint32>(processor->getLatencySamples(), kMaxLatencySamples));
    latency.store(reportedLatency, std::memory_order_relaxed);
    const sb::uint32 reportedTail = processor->getTailSamples();
    tail.store(reportedTail == sv::kInfiniteTail ? -1 : static_cast<std::int64_t>(reportedTail),
               std::memory_order_relaxed);

    // -- every buffer the audio thread will ever need, allocated now --------
    const std::size_t block = static_cast<std::size_t>(setup.maxBlockSize);
    auto channelsOf = [](sv::SpeakerArrangement a) {
        return std::clamp(static_cast<int>(sv::SpeakerArr::getChannelCount(a)), 0,
                          kMaxBusChannels);
    };
    mainInChannels  = hasMainIn ? channelsOf(inArr[0]) : 0;
    mainOutChannels = hasMainOut ? channelsOf(outArr[0]) : 0;

    zeroBuffer.assign(block, 0.0f);
    scratchBuffer.assign(block, 0.0f);
    dryL.assign(block, 0.0f);
    dryR.assign(block, 0.0f);
    inBuffers.assign(static_cast<std::size_t>(mainInChannels), std::vector<float>(block, 0.0f));
    outBuffers.assign(static_cast<std::size_t>(mainOutChannels), std::vector<float>(block, 0.0f));
    delayL.assign(static_cast<std::size_t>(reportedLatency), 0.0f);
    delayR.assign(static_cast<std::size_t>(reportedLatency), 0.0f);
    delayPos = 0;

    auto buildBuses = [&](const std::vector<sv::SpeakerArrangement>& arr, bool hasMain,
                          std::vector<std::vector<float>>& mainBuffers, float* spare,
                          std::vector<sv::AudioBusBuffers>& buses,
                          std::vector<std::vector<float*>>& pointers) {
        buses.assign(arr.size(), sv::AudioBusBuffers{});
        pointers.assign(arr.size(), {});
        for (std::size_t b = 0; b < arr.size(); ++b) {
            const int channels = channelsOf(arr[b]);
            pointers[b].assign(static_cast<std::size_t>(channels), spare);
            if (b == 0 && hasMain)
                for (std::size_t c = 0; c < mainBuffers.size(); ++c)
                    pointers[b][c] = mainBuffers[c].data();
            buses[b].numChannels      = channels;
            buses[b].silenceFlags     = 0;
            buses[b].channelBuffers32 = pointers[b].empty() ? nullptr : pointers[b].data();
        }
    };
    // Switched-off inputs read silence; switched-off outputs write into a
    // spare buffer nobody listens to.
    buildBuses(inArr, hasMainIn, inBuffers, zeroBuffer.data(), inBuses, inPointers);
    buildBuses(outArr, hasMainOut, outBuffers, scratchBuffer.data(), outBuses, outPointers);

    const int paramCount = controller ? static_cast<int>(controller->getParameterCount()) : 0;
    const int queues     = std::clamp(paramCount, 16, kMaxParamQueues);
    inChanges.prepare(queues);
    outChanges.prepare(queues);
    inEvents.prepare(kMaxEventsPerBlock);
    outEvents.prepare(kMaxEventsPerBlock);

    data = sv::ProcessData{};
    data.processMode            = ps.processMode;
    data.symbolicSampleSize     = sv::kSample32;
    data.numInputs              = static_cast<sb::int32>(inBuses.size());
    data.numOutputs             = static_cast<sb::int32>(outBuses.size());
    data.inputs                 = inBuses.empty() ? nullptr : inBuses.data();
    data.outputs                = outBuses.empty() ? nullptr : outBuses.data();
    data.inputParameterChanges  = &inChanges;
    data.outputParameterChanges = &outChanges;
    data.inputEvents            = &inEvents;
    data.outputEvents           = &outEvents;
    data.processContext         = &context;
    context = sv::ProcessContext{};
    snapMix = true;

    processor->setProcessing(true);
    return true;
}

void Vst3Plugin::Impl::deactivate() noexcept {
    if (!active) return;
    if (processor) processor->setProcessing(false);
    if (component) component->setActive(false);
    active = false;
}

void Vst3Plugin::Impl::teardown() noexcept {
    editor.reset();
    suspendAudio();
    deactivate();
    if (connected) {
        componentPoint->disconnect(controllerPoint);
        controllerPoint->disconnect(componentPoint);
        connected = false;
    }
    componentPoint  = nullptr;
    controllerPoint = nullptr;
    if (controller) controller->setComponentHandler(nullptr);
    if (controller && controllerInitialized) controller->terminate();
    controller = nullptr;
    processor  = nullptr;
    if (component && componentInitialized) component->terminate();
    component = nullptr;
    binary.reset();   // unloads the plugin file if this was its last user
}

// ---- audio thread ----------------------------------------------------------

void Vst3Plugin::Impl::fillContext(const TransportInfo& t, int chunkStart) noexcept {
    const double tempo = t.tempoBpm > 0.0 ? t.tempoBpm : 120.0;
    const int    num   = t.timeSigNumerator > 0 ? t.timeSigNumerator : 4;
    const int    den   = t.timeSigDenominator > 0 ? t.timeSigDenominator : 4;

    sb::uint32 state = sv::ProcessContext::kTempoValid | sv::ProcessContext::kTimeSigValid |
                       sv::ProcessContext::kProjectTimeMusicValid |
                       sv::ProcessContext::kBarPositionValid |
                       sv::ProcessContext::kContTimeValid;
    if (t.playing)   state |= sv::ProcessContext::kPlaying;
    if (t.recording) state |= sv::ProcessContext::kRecording;
    if (t.looping)
        state |= sv::ProcessContext::kCycleActive | sv::ProcessContext::kCycleValid;

    const std::int64_t position = t.samplePosition + (t.playing ? chunkStart : 0);
    const double quarters = static_cast<double>(position) / setup.sampleRate * tempo / 60.0;
    const double barLength = static_cast<double>(num) * 4.0 / static_cast<double>(den);

    context.state                = state;
    context.sampleRate           = setup.sampleRate;
    context.projectTimeSamples   = position;
    context.continousTimeSamples = continuousSamples;
    context.projectTimeMusic     = quarters;
    context.barPositionMusic     = std::floor(quarters / barLength) * barLength;
    context.cycleStartMusic      = t.loopStartQuarters;
    context.cycleEndMusic        = t.loopEndQuarters;
    context.tempo                = tempo;
    context.timeSigNumerator     = num;
    context.timeSigDenominator   = den;
}

void Vst3Plugin::Impl::addEvent(const MidiEvent& e, int offset, bool notesOffOnly) noexcept {
    const auto channel = static_cast<sb::int16>(e.channel & 0x0F);
    const auto note    = static_cast<sb::int16>(e.data1 & 0x7F);
    const float value  = std::clamp(e.value, 0.0f, 1.0f);

    sv::Event ev{};
    ev.busIndex     = 0;
    ev.sampleOffset = offset;
    ev.ppqPosition  = 0.0;
    ev.flags        = 0;

    switch (e.type) {
        case MidiEvent::Type::NoteOn:
            if (notesOffOnly) return;
            ev.type            = sv::Event::kNoteOnEvent;
            ev.noteOn.channel  = channel;
            ev.noteOn.pitch    = note;
            ev.noteOn.tuning   = 0.0f;
            ev.noteOn.velocity = value;
            ev.noteOn.length   = 0;
            ev.noteOn.noteId   = -1;
            inEvents.addEvent(ev);
            return;
        case MidiEvent::Type::NoteOff:
            ev.type             = sv::Event::kNoteOffEvent;
            ev.noteOff.channel  = channel;
            ev.noteOff.pitch    = note;
            ev.noteOff.velocity = value;
            ev.noteOff.noteId   = -1;
            ev.noteOff.tuning   = 0.0f;
            inEvents.addEvent(ev);
            return;
        case MidiEvent::Type::PolyPressure:
            if (notesOffOnly) return;
            ev.type                  = sv::Event::kPolyPressureEvent;
            ev.polyPressure.channel  = channel;
            ev.polyPressure.pitch    = note;
            ev.polyPressure.pressure = value;
            ev.polyPressure.noteId   = -1;
            inEvents.addEvent(ev);
            return;
        case MidiEvent::Type::ControlChange:
        case MidiEvent::Type::PitchBend:
        case MidiEvent::Type::ChannelPressure: {
            // VST3 has no raw controller events: the plugin says which of
            // its parameters each controller drives.
            int controllerNumber = note;
            if (e.type == MidiEvent::Type::PitchBend)       controllerNumber = sv::kPitchBend;
            if (e.type == MidiEvent::Type::ChannelPressure) controllerNumber = sv::kAfterTouch;
            const std::size_t slot =
                static_cast<std::size_t>(channel) * kMidiControllers +
                static_cast<std::size_t>(controllerNumber);
            const sv::ParamID id = midiMap[slot].load(std::memory_order_relaxed);
            if (id != sv::kNoParamId) inChanges.add(id, offset, static_cast<double>(value));
            return;
        }
    }
}

void Vst3Plugin::Impl::gatherChanges(int n, int chunkStart, int totalFrames,
                                     const MidiEvent* events, int numEvents,
                                     bool notesOffOnly) noexcept {
    inChanges.clear();
    outChanges.clear();
    inEvents.clear();
    outEvents.clear();

    // Parameter changes queued by the UI. Anything that does not fit in
    // this block stays queued for the next one.
    ParamMessage message;
    while (uiParams.peek(message)) {
        if (inChanges.find(message.id) == nullptr && inChanges.full()) break;
        inChanges.add(message.id, 0, message.value);
        uiParams.pop();
    }
    // Notes played from the UI: start of the block.
    MidiEvent queued;
    while (uiMidi.peek(queued)) {
        addEvent(queued, 0, notesOffOnly);
        uiMidi.pop();
    }
    // Sample-accurate events from the sequencer that fall inside this chunk.
    if (events != nullptr && acceptsMidi) {
        for (int i = 0; i < numEvents; ++i) {
            const int offset = std::clamp(events[i].sampleOffset, 0, totalFrames - 1);
            if (offset < chunkStart || offset >= chunkStart + n) continue;
            addEvent(events[i], notesOffOnly ? 0 : offset - chunkStart, notesOffOnly);
        }
    }
}

void Vst3Plugin::Impl::forwardOutputChanges() noexcept {
    const int count = outChanges.count();
    for (int i = 0; i < count; ++i) {
        RtParamQueue& q = outChanges.queue(i);
        if (q.getPointCount() > 0) outParams.push({q.getParameterId(), q.lastValue()});
    }
}

// The plugin is not being run (bypassed), but parameter changes and
// note-offs must still reach it so nothing is stale or stuck when it comes
// back. VST3 defines a zero-length process call for exactly this.
void Vst3Plugin::Impl::flushWithoutAudio(int chunkStart, int totalFrames,
                                         const MidiEvent* events, int numEvents) noexcept {
    bool pending = !uiParams.empty() || !uiMidi.empty();
    if (!pending && events != nullptr && acceptsMidi) {
        for (int i = 0; i < numEvents && !pending; ++i) {
            const int offset = std::clamp(events[i].sampleOffset, 0, totalFrames - 1);
            pending = events[i].type == MidiEvent::Type::NoteOff && offset >= chunkStart;
        }
    }
    if (!pending) return;

    gatherChanges(totalFrames - chunkStart, chunkStart, totalFrames, events, numEvents, true);
    runEmptyBlock();
}

// One zero-length process call: hands over what gatherChanges() or
// deliverWaitingParams() collected, without any audio.
void Vst3Plugin::Impl::runEmptyBlock() noexcept {
    sv::AudioBusBuffers* const savedInputs  = data.inputs;
    sv::AudioBusBuffers* const savedOutputs = data.outputs;
    const sb::int32 savedNumInputs  = data.numInputs;
    const sb::int32 savedNumOutputs = data.numOutputs;
    data.numSamples = 0;
    data.numInputs  = 0;
    data.numOutputs = 0;
    data.inputs     = nullptr;
    data.outputs    = nullptr;
    processor->process(data);
    data.inputs     = savedInputs;
    data.outputs    = savedOutputs;
    data.numInputs  = savedNumInputs;
    data.numOutputs = savedNumOutputs;
    forwardOutputChanges();
}

// Knob moves reach the plugin's audio part with the next audio block. While
// playback is stopped no block comes, so the audio part -- which is where
// the saved state is read from -- would still hold the old values.
void Vst3Plugin::Impl::deliverWaitingParams() noexcept {
    // While the song plays, the next audio block (milliseconds away) takes
    // them by itself: give it the chance, so playback is never interrupted.
    for (int ms = 0; ms < 50 && !uiParams.empty(); ++ms)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (uiParams.empty() || !active) return;

    suspendAudio();
    ParamMessage message;
    while (uiParams.peek(message)) {
        inChanges.clear();
        outChanges.clear();
        inEvents.clear();
        outEvents.clear();
        while (uiParams.peek(message)) {
            if (inChanges.find(message.id) == nullptr && inChanges.full()) break;
            inChanges.add(message.id, 0, message.value);
            uiParams.pop();
        }
        runEmptyBlock();
    }
    resumeAudio();
}

void Vst3Plugin::Impl::delayedDry(const float* in, std::vector<float>& ring, float* out, int n,
                                  std::size_t pos) noexcept {
    const std::size_t size = ring.size();
    float* const      r    = ring.data();
    for (int i = 0; i < n; ++i) {
        const float delayed = r[pos];
        r[pos] = in != nullptr ? in[i] : 0.0f;
        out[i] = delayed;
        if (++pos == size) pos = 0;
    }
}

void Vst3Plugin::Impl::processChunk(const float* inL, const float* inR, float* outL,
                                    float* outR, int n, const TransportInfo& t,
                                    int chunkStart, int totalFrames, const MidiEvent* events,
                                    int numEvents) noexcept {
    if (inR == nullptr) inR = inL;
    if (inL == nullptr) inL = inR;
    const std::size_t bytes = static_cast<std::size_t>(n) * sizeof(float);

    const float target = bypass.load(std::memory_order_relaxed)
                             ? 0.0f
                             : std::clamp(wet.load(std::memory_order_relaxed), 0.0f, 1.0f);
    if (snapMix) {
        mix     = target;
        snapMix = false;
    }
    const int  lat       = static_cast<int>(delayL.size());
    const bool runPlugin = mix != 0.0f || target != 0.0f;

    if (!runPlugin) {
        // Bypassed: the plugin's DSP is skipped entirely.
        if (chunkStart == 0) flushWithoutAudio(chunkStart, totalFrames, events, numEvents);
        if (lat == 0) {
            copyOrSilence(inL, outL, n);
            copyOrSilence(inR, outR, n);
        } else {
            delayedDry(inL, delayL, outL, n, delayPos);
            delayedDry(inR, delayR, outR, n, delayPos);
            delayPos = (delayPos + static_cast<std::size_t>(n)) % delayL.size();
        }
        continuousSamples += n;
        return;
    }

    // -- the plugin's input, in the channel layout it asked for -------------
    if (mainInChannels == 1) {
        float* mono = inBuffers[0].data();
        if (inL == nullptr) std::memset(mono, 0, bytes);
        else for (int i = 0; i < n; ++i) mono[i] = 0.5f * (inL[i] + inR[i]);
    } else if (mainInChannels >= 2) {
        if (inL == nullptr) {
            std::memset(inBuffers[0].data(), 0, bytes);
            std::memset(inBuffers[1].data(), 0, bytes);
        } else {
            std::memcpy(inBuffers[0].data(), inL, bytes);
            std::memcpy(inBuffers[1].data(), inR, bytes);
        }
        for (std::size_t c = 2; c < inBuffers.size(); ++c)
            std::memset(inBuffers[c].data(), 0, bytes);
    }

    // -- the dry signal, lined up with the plugin's latency ------------------
    const bool fullyWet = mix == 1.0f && target == 1.0f && mainOutChannels > 0;
    if (lat > 0) {
        delayedDry(inL, delayL, dryL.data(), n, delayPos);
        delayedDry(inR, delayR, dryR.data(), n, delayPos);
        delayPos = (delayPos + static_cast<std::size_t>(n)) % delayL.size();
    } else if (!fullyWet) {
        copyOrSilence(inL, dryL.data(), n);
        copyOrSilence(inR, dryR.data(), n);
    }

    // -- run the plugin -------------------------------------------------------
    gatherChanges(n, chunkStart, totalFrames, events, numEvents, false);
    fillContext(t, chunkStart);
    data.numSamples = n;
    for (auto& bus : inBuses)  bus.silenceFlags = 0;
    for (auto& bus : outBuses) bus.silenceFlags = 0;
    processor->process(data);
    forwardOutputChanges();
    continuousSamples += n;

    // -- wet/dry -------------------------------------------------------------
    const float* wetL = dryL.data();
    const float* wetR = dryR.data();
    if (mainOutChannels == 1) {
        wetL = wetR = outBuffers[0].data();
    } else if (mainOutChannels >= 2) {
        wetL = outBuffers[0].data();
        wetR = outBuffers[1].data();
    }

    if (fullyWet) {
        std::memcpy(outL, wetL, bytes);
        std::memcpy(outR, wetR, bytes);
    } else if (mix == target) {
        const float m = mix;
        const float d = 1.0f - m;
        for (int i = 0; i < n; ++i) {
            outL[i] = dryL[static_cast<std::size_t>(i)] * d + wetL[i] * m;
            outR[i] = dryR[static_cast<std::size_t>(i)] * d + wetR[i] * m;
        }
    } else {
        // Bypass or wet/dry just changed: glide there across this block.
        const float step = (target - mix) / static_cast<float>(n);
        float m = mix;
        for (int i = 0; i < n; ++i) {
            m += step;
            const float d = 1.0f - m;
            outL[i] = dryL[static_cast<std::size_t>(i)] * d + wetL[i] * m;
            outR[i] = dryR[static_cast<std::size_t>(i)] * d + wetR[i] * m;
        }
        mix = target;
    }
}

// =============================================================================
// Public API
// =============================================================================

Vst3Plugin::Vst3Plugin(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
    g_liveInstances.fetch_add(1, std::memory_order_relaxed);
}

Vst3Plugin::~Vst3Plugin() {
    impl_.reset();
    g_liveInstances.fetch_sub(1, std::memory_order_relaxed);
}

std::unique_ptr<Vst3Plugin> Vst3Plugin::create(const std::filesystem::path& pluginFile,
                                               const std::string&           pluginClassUid,
                                               const ProcessSetup&          processSetup,
                                               std::string&                 error) {
    error.clear();
    auto impl = std::make_unique<Impl>();
    impl->setup = processSetup;
    bool ok = false;
    try {
        ok = impl->load(pluginFile, pluginClassUid, error);
    } catch (const std::exception& e) {
        error = std::string("the plugin threw an exception while starting: ") + e.what();
    } catch (...) {
        error = "the plugin threw an unknown exception while starting";
    }
    if (!ok) {
        if (error.empty()) error = "the plugin could not be started";
        return nullptr;
    }
    impl->resumeAudio();
    return std::unique_ptr<Vst3Plugin>(new Vst3Plugin(std::move(impl)));
}

int Vst3Plugin::liveInstanceCount() noexcept {
    return g_liveInstances.load(std::memory_order_relaxed);
}

const std::string& Vst3Plugin::name() const noexcept { return impl_->name; }
const std::string& Vst3Plugin::vendor() const noexcept { return impl_->vendor; }
const std::string& Vst3Plugin::classUid() const noexcept { return impl_->classUid; }
const std::filesystem::path& Vst3Plugin::modulePath() const noexcept {
    return impl_->modulePath;
}
bool Vst3Plugin::isInstrument() const noexcept { return impl_->isInstrument; }
bool Vst3Plugin::acceptsMidi() const noexcept { return impl_->acceptsMidi; }
bool Vst3Plugin::hasSeparateController() const noexcept {
    return impl_->controller && !impl_->singleComponent;
}

bool Vst3Plugin::reconfigure(const ProcessSetup& processSetup, std::string& error) {
    error.clear();
    Impl& s = *impl_;
    s.suspendAudio();
    s.deactivate();
    if (!s.activate(processSetup, error)) return false;   // stays passed-through
    s.resumeAudio();
    return true;
}

ProcessSetup Vst3Plugin::setup() const noexcept { return impl_->setup; }

int Vst3Plugin::latencySamples() const noexcept {
    return impl_->latency.load(std::memory_order_relaxed);
}
std::int64_t Vst3Plugin::tailSamples() const noexcept {
    return impl_->tail.load(std::memory_order_relaxed);
}
int Vst3Plugin::mainInputChannels() const noexcept { return impl_->mainInChannels; }
int Vst3Plugin::mainOutputChannels() const noexcept { return impl_->mainOutChannels; }

void Vst3Plugin::process(const float* inL, const float* inR, float* outL, float* outR,
                         int frames, const TransportInfo& transport, const MidiEvent* events,
                         int numEvents) noexcept {
    if (frames <= 0 || outL == nullptr || outR == nullptr) return;
    Impl& s = *impl_;

    // Someone else is inside process() right now (e.g. a bounce and the live
    // engine sharing one chain): a plugin cannot run twice at once, so this
    // caller gets the untouched signal.
    if (s.busy.exchange(true, std::memory_order_seq_cst)) {
        copyOrSilence(inL != nullptr ? inL : inR, outL, frames);
        copyOrSilence(inR != nullptr ? inR : inL, outR, frames);
        return;
    }
    // The UI thread is reconfiguring the plugin: pass the signal through.
    if (s.suspended.load(std::memory_order_seq_cst)) {
        s.busy.store(false, std::memory_order_seq_cst);
        copyOrSilence(inL != nullptr ? inL : inR, outL, frames);
        copyOrSilence(inR != nullptr ? inR : inL, outR, frames);
        return;
    }

    const int block = s.setup.maxBlockSize;
    for (int start = 0; start < frames; start += block) {
        const int n = std::min(block, frames - start);
        s.processChunk(inL != nullptr ? inL + start : nullptr,
                       inR != nullptr ? inR + start : nullptr, outL + start, outR + start, n,
                       transport, start, frames, events, numEvents);
    }
    s.busy.store(false, std::memory_order_seq_cst);
}

void Vst3Plugin::setBypassed(bool on) noexcept {
    impl_->bypass.store(on, std::memory_order_relaxed);
}
bool Vst3Plugin::bypassed() const noexcept {
    return impl_->bypass.load(std::memory_order_relaxed);
}
void Vst3Plugin::setWetMix(float mix01) noexcept {
    impl_->wet.store(std::clamp(mix01, 0.0f, 1.0f), std::memory_order_relaxed);
}
float Vst3Plugin::wetMix() const noexcept { return impl_->wet.load(std::memory_order_relaxed); }

int Vst3Plugin::parameterCount() const {
    return impl_->controller ? static_cast<int>(impl_->controller->getParameterCount()) : 0;
}

ParameterInfo Vst3Plugin::parameterInfo(int index) const {
    ParameterInfo out;
    if (!impl_->controller || index < 0 || index >= parameterCount()) return out;
    sv::ParameterInfo info{};
    if (impl_->controller->getParameterInfo(index, info) != sb::kResultOk) return out;
    out.id           = info.id;
    out.title        = sv::StringConvert::convert(info.title);
    out.units        = sv::StringConvert::convert(info.units);
    out.defaultValue = info.defaultNormalizedValue;
    out.stepCount    = info.stepCount;
    out.automatable  = (info.flags & sv::ParameterInfo::kCanAutomate) != 0;
    out.readOnly     = (info.flags & sv::ParameterInfo::kIsReadOnly) != 0;
    out.isBypass     = (info.flags & sv::ParameterInfo::kIsBypass) != 0;
    return out;
}

double Vst3Plugin::parameter(std::uint32_t id) const {
    return impl_->controller ? impl_->controller->getParamNormalized(id) : 0.0;
}

std::string Vst3Plugin::parameterText(std::uint32_t id) const {
    if (!impl_->controller) return {};
    sv::String128 text{};
    if (impl_->controller->getParamStringByValue(
            id, impl_->controller->getParamNormalized(id), text) != sb::kResultOk)
        return {};
    return sv::StringConvert::convert(text);
}

bool Vst3Plugin::setParameter(std::uint32_t id, double normalized) {
    const double value = std::clamp(normalized, 0.0, 1.0);
    if (impl_->controller) impl_->controller->setParamNormalized(id, value);
    return impl_->uiParams.push({id, value});
}

bool Vst3Plugin::sendMidi(const MidiEvent& event) { return impl_->uiMidi.push(event); }

// ---- state -----------------------------------------------------------------

namespace {

void appendU64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}
void appendU32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}
void appendStream(std::vector<std::uint8_t>& out, const sb::MemoryStream& stream) {
    const std::uint64_t size = static_cast<std::uint64_t>(stream.getSize());
    appendU64(out, size);
    const char* bytes = stream.getData();
    for (std::uint64_t i = 0; i < size; ++i)
        out.push_back(static_cast<std::uint8_t>(bytes[i]));
}

struct StateReader {
    std::span<const std::uint8_t> bytes;
    std::size_t                   pos = 0;

    bool u32(std::uint32_t& v) {
        if (bytes.size() - pos < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(bytes[pos++]) << (8 * i);
        return true;
    }
    bool u64(std::uint64_t& v) {
        if (bytes.size() - pos < 8) return false;
        v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(bytes[pos++]) << (8 * i);
        return true;
    }
    bool blob(std::vector<char>& out) {
        std::uint64_t size = 0;
        if (!u64(size) || size > bytes.size() - pos) return false;
        out.resize(static_cast<std::size_t>(size));
        for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<char>(bytes[pos++]);
        return true;
    }
};

} // namespace

std::vector<std::uint8_t> Vst3Plugin::saveState() const {
    impl_->deliverWaitingParams();
    const Impl& s = *impl_;
    sb::MemoryStream componentState;
    sb::MemoryStream controllerState;
    if (s.component) s.component->getState(&componentState);
    if (s.controller && !s.singleComponent) s.controller->getState(&controllerState);

    std::vector<std::uint8_t> out;
    out.reserve(64 + static_cast<std::size_t>(componentState.getSize()) +
                static_cast<std::size_t>(controllerState.getSize()));
    for (const char c : kStateMagic) out.push_back(static_cast<std::uint8_t>(c));
    appendU32(out, kStateVersion);
    for (std::size_t i = 0; i < 32; ++i)
        out.push_back(i < s.classUid.size() ? static_cast<std::uint8_t>(s.classUid[i]) : 0);
    appendStream(out, componentState);
    appendStream(out, controllerState);
    return out;
}

bool Vst3Plugin::restoreState(std::span<const std::uint8_t> state, std::string& error) {
    error.clear();
    Impl& s = *impl_;
    StateReader reader{state};

    if (state.size() < kStateMagic.size() ||
        !std::equal(kStateMagic.begin(), kStateMagic.end(), state.begin(),
                    [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; })) {
        error = "this is not saved RiffForge plugin state";
        return false;
    }
    reader.pos = kStateMagic.size();
    std::uint32_t version = 0;
    if (!reader.u32(version) || version != kStateVersion) {
        error = "the saved plugin state uses an unknown format version";
        return false;
    }
    if (state.size() - reader.pos < 32) {
        error = "the saved plugin state is cut short";
        return false;
    }
    std::string savedUid(32, '\0');
    for (char& c : savedUid) c = static_cast<char>(state[reader.pos++]);
    if (savedUid != s.classUid) {
        error = "the saved state belongs to a different plugin (ID " + savedUid + ")";
        return false;
    }
    std::vector<char> componentBytes;
    std::vector<char> controllerBytes;
    if (!reader.blob(componentBytes) || !reader.blob(controllerBytes)) {
        error = "the saved plugin state is cut short";
        return false;
    }

    if (!componentBytes.empty()) {
        sb::MemoryStream stream(componentBytes.data(),
                                static_cast<sb::TSize>(componentBytes.size()));
        const sb::tresult r = s.component->setState(&stream);
        if (r != sb::kResultOk && r != sb::kNotImplemented) {
            error = s.name + ": the plugin rejected its saved state (" + describeResult(r) + ")";
            return false;
        }
        // The control side must be told what the audio side now holds, or
        // the editor would show stale values.
        if (s.controller && !s.singleComponent) {
            stream.seek(0, sb::IBStream::kIBSeekSet, nullptr);
            s.controller->setComponentState(&stream);
        }
    }
    if (!controllerBytes.empty() && s.controller && !s.singleComponent) {
        sb::MemoryStream stream(controllerBytes.data(),
                                static_cast<sb::TSize>(controllerBytes.size()));
        s.controller->setState(&stream);
    }
    return true;
}

// ---- housekeeping ----------------------------------------------------------

void Vst3Plugin::idle() {
    Impl& s = *impl_;

    ParamMessage message;
    while (s.outParams.peek(message)) {
        s.outParams.pop();
        if (s.controller) s.controller->setParamNormalized(message.id, message.value);
    }

    const sb::int32 flags = s.restartFlags.exchange(0, std::memory_order_acq_rel);
    if ((flags & sv::kMidiCCAssignmentChanged) != 0) s.rebuildMidiMap();
    if ((flags & (sv::kLatencyChanged | sv::kIoChanged | sv::kReloadComponent)) != 0) {
        // The plugin asked to be switched off and on again (its latency or
        // bus layout changed). Audio passes through for that moment.
        std::string ignored;
        const ProcessSetup current = s.setup;
        s.suspendAudio();
        s.deactivate();
        if (s.activate(current, ignored)) s.resumeAudio();
    }

    if (s.editor && !s.editor->isOpen()) s.editor.reset();
}

// ---- editor ----------------------------------------------------------------

bool Vst3Plugin::editorSupportedOnThisPlatform() noexcept {
    return detail::editorWindowsSupported();
}

bool Vst3Plugin::openEditor(std::string& error) {
    error.clear();
    Impl& s = *impl_;
    if (s.editor && s.editor->isOpen()) return true;
    s.editor.reset();
    if (!detail::editorWindowsSupported()) {
        error = "Plugin editor windows are not supported on this platform (Windows only).";
        return false;
    }
    if (!s.controller) {
        error = s.name + " has no editor.";
        return false;
    }
    s.editor = detail::openEditorWindow(s.controller.get(), s.name, error);
    return s.editor != nullptr;
}

void Vst3Plugin::closeEditor() { impl_->editor.reset(); }

bool Vst3Plugin::toggleEditor(std::string& error) {
    error.clear();
    if (editorOpen()) {
        closeEditor();
        return false;
    }
    return openEditor(error);
}

bool Vst3Plugin::editorOpen() const { return impl_->editor && impl_->editor->isOpen(); }

} // namespace hem::vst
