#pragma once

// One loaded VST3 effect or instrument.
//
// Which thread may call what:
//   * AUDIO thread: process() only. It never allocates memory, never takes
//     a lock and never touches a file -- everything it needs is set up in
//     advance.
//   * UI thread: everything else (create, parameters, bypass, wet/dry,
//     state, editor window, idle, destruction). Call idle() regularly
//     (once per UI frame is ideal).
//
// Bypass and wet/dry are done here in the host, not by the plugin:
//   * Bypassed, or wet/dry at 0: the output is the input, bit for bit, and
//     the plugin's DSP is not run at all. If the plugin reports latency the
//     untouched signal is delayed by exactly that many samples, so switching
//     bypass never shifts the track in time and latencySamples() stays valid.
//   * Wet/dry m between 0 and 1: out = dry * (1 - m) + wet * m, with the dry
//     signal delayed by the plugin's latency so both line up.
//   * Changes to bypass or wet/dry while audio runs are faded over one audio
//     block so they do not click.
//   * While bypassed, parameter changes and note-offs still reach the plugin
//     (so nothing is stale or stuck when it comes back); new notes do not.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace hem::vst {

// How the audio engine will call process().
struct ProcessSetup {
    double sampleRate   = 48000.0;
    int    maxBlockSize = 1024;    // longer process() calls are split internally
    bool   offline      = false;   // true for bounce/export rendering
};

// Song position handed to the plugin with every block (tempo-synced delays,
// LFOs, arpeggiators and the like read this).
struct TransportInfo {
    double       tempoBpm           = 120.0;
    int          timeSigNumerator   = 4;
    int          timeSigDenominator = 4;
    std::int64_t samplePosition     = 0;   // song position of the block's first sample
    bool         playing            = false;
    bool         recording          = false;
    bool         looping            = false;
    double       loopStartQuarters  = 0.0;   // loop range in quarter notes
    double       loopEndQuarters    = 0.0;
};

// A MIDI-style event for instruments. sampleOffset is the position inside
// the block being processed (0 = first sample), so notes are sample-accurate.
struct MidiEvent {
    enum class Type : std::uint8_t {
        NoteOn,           // data1 = note 0..127, value = velocity 0..1
        NoteOff,          // data1 = note 0..127, value = release velocity 0..1
        ControlChange,    // data1 = controller 0..127, value = 0..1
        PitchBend,        // value = 0..1 (0.5 = centre)
        ChannelPressure,  // value = 0..1
        PolyPressure      // data1 = note 0..127, value = 0..1
    };
    Type         type         = Type::NoteOn;
    std::uint8_t channel      = 0;     // 0..15
    std::uint8_t data1        = 0;
    float        value        = 0.0f;
    int          sampleOffset = 0;
};

// One automatable control of the plugin. Values are always normalized 0..1.
struct ParameterInfo {
    std::uint32_t id = 0;
    std::string   title;
    std::string   units;
    double        defaultValue = 0.0;
    int           stepCount    = 0;      // 0 = continuous, 1 = on/off switch, n = n+1 positions
    bool          automatable  = false;
    bool          readOnly     = false;  // a meter or status value the plugin reports
    bool          isBypass     = false;  // the plugin's own bypass switch
};

class Vst3Plugin {
public:
    // Load the plugin class `pluginClassUid` (32 hex digits, from the
    // scanner) out of the .vst3 at `pluginFile`, wire it up and get it ready
    // to process with `processSetup`. Returns null and fills `error` in plain English on any
    // failure. UI thread.
    static std::unique_ptr<Vst3Plugin> create(const std::filesystem::path& pluginFile,
                                              const std::string&           pluginClassUid,
                                              const ProcessSetup&          processSetup,
                                              std::string&                 error);

    // UI thread only, and only once the audio thread can no longer be
    // calling process() on this plugin (InsertChain guarantees this). Closes
    // the editor window if it is open.
    ~Vst3Plugin();

    Vst3Plugin(const Vst3Plugin&)            = delete;
    Vst3Plugin& operator=(const Vst3Plugin&) = delete;

    // ---- identity ----------------------------------------------------------
    const std::string&           name() const noexcept;
    const std::string&           vendor() const noexcept;
    const std::string&           classUid() const noexcept;
    const std::filesystem::path& modulePath() const noexcept;
    bool isInstrument() const noexcept;      // listed as an instrument (VSTi)
    bool acceptsMidi() const noexcept;       // has a MIDI/event input
    bool hasSeparateController() const noexcept;   // false: one-piece plugin

    // ---- audio set-up (UI thread) -----------------------------------------
    // Change sample rate / block size. Safe while the audio thread is
    // running: audio passes through untouched for the moment it takes.
    bool reconfigure(const ProcessSetup& processSetup, std::string& error);
    ProcessSetup setup() const noexcept;

    // Delay the plugin adds, in samples (for delay compensation). Any thread.
    int latencySamples() const noexcept;
    // How long the plugin keeps sounding after its input stops, in samples.
    // -1 means "forever" (the plugin asks never to be stopped). Any thread.
    std::int64_t tailSamples() const noexcept;
    // Channels of the plugin's main input / output (0 = none, e.g. an
    // instrument has no audio input). The host always talks stereo to you.
    int mainInputChannels() const noexcept;
    int mainOutputChannels() const noexcept;

    // ---- the audio call (AUDIO thread) -------------------------------------
    // Process `frames` samples of stereo. inL/inR may be the same buffers as
    // outL/outR (in-place) and may be null (silence in, for instruments).
    // `events` are sample-accurate MIDI events for this block.
    void process(const float* inL, const float* inR, float* outL, float* outR, int frames,
                 const TransportInfo& transport, const MidiEvent* events = nullptr,
                 int numEvents = 0) noexcept;

    // ---- bypass and wet/dry (any thread) -----------------------------------
    void  setBypassed(bool on) noexcept;
    bool  bypassed() const noexcept;
    void  setWetMix(float mix01) noexcept;   // 0 = all dry, 1 = all plugin
    float wetMix() const noexcept;

    // ---- parameters (UI thread) --------------------------------------------
    int           parameterCount() const;
    ParameterInfo parameterInfo(int index) const;
    double        parameter(std::uint32_t id) const;          // normalized 0..1
    std::string   parameterText(std::uint32_t id) const;      // "-6.0 dB"
    // Queue a change for the audio thread (applied at the start of its next
    // block). Returns false only if more than 4096 changes are waiting.
    bool setParameter(std::uint32_t id, double normalized);

    // Play a note / send a controller from the UI thread (on-screen
    // keyboard, pads). Applied at the start of the next audio block.
    bool sendMidi(const MidiEvent& event);

    // ---- state for the project file (UI thread) ---------------------------
    // Everything the plugin wants remembered, as one block of bytes. Embed
    // it in the .hemproj as-is. Knob moves the audio thread has not picked
    // up yet (playback is stopped) are delivered first, so they are in it.
    std::vector<std::uint8_t> saveState() const;
    // Put a saved block back. Fails (and changes nothing) if the bytes were
    // saved by a different plugin or are damaged.
    bool restoreState(std::span<const std::uint8_t> state, std::string& error);

    // ---- housekeeping (UI thread) ------------------------------------------
    // Hands values the plugin reported from the audio thread (meters,
    // automation written by the plugin) to its editor, and carries out
    // restarts the plugin asked for (e.g. its latency changed).
    void idle();

    // ---- editor window (UI thread) -----------------------------------------
    // Windows: a native, DPI-aware window containing the plugin's own
    // editor. Its messages are handled by the UI thread's normal message
    // loop (the one GLFW already runs). Other platforms: openEditor returns
    // false with "not supported on this platform".
    static bool editorSupportedOnThisPlatform() noexcept;
    bool openEditor(std::string& error);
    void closeEditor();
    bool toggleEditor(std::string& error);   // returns true if now open
    bool editorOpen() const;                 // false once the user closed the window

    // Plugins currently alive in this process (for leak checks).
    static int liveInstanceCount() noexcept;

private:
    struct Impl;
    explicit Vst3Plugin(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace hem::vst
