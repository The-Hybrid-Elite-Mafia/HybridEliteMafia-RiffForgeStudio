#pragma once

#include "dsp/Biquad.hpp"
#include "dsp/PhysicalModels.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace hem::dsp {

// Every Instrument Forge knob, in one struct. 0..1 unless noted.
struct ForgeParams {
    float stringTension = 0.5f;
    float pickPosition  = 0.5f;
    float bodyResonance = 0.5f;
    float subWeight     = 0.7f;
    float harmonicDrive = 0.3f;
    float pitchEnvelope = 0.5f;
    float exciterType   = 0.0f;
    float fretBuzz      = 0.0f;
    float subSaturation = 0.0f;
    float glideTime     = 0.0f;
    float woodDamping   = 0.5f;
    int   mode          = 0;   // 0 plucked string, 1 bowed fiddle, 2 808 sub
    float pitchBend     = 0.0f;  // pitch wheel -1..+1 = -2..+2 semitones, live
    float modWheel      = 0.0f;  // mod wheel 0..1: vibrato depth (0..+-50 cents, 5.5 Hz), live
    // How long a string and a held 808 take to fall 60 dB, in seconds. 0 = as
    // in songs saved before 0.1.4: Harmonic Drive sets the string's ring, and
    // the 808 is gone in a quarter second.
    float stringRing    = 4.0f;
    float subRing       = 4.0f;
};

// A lock-free single-producer/single-consumer queue of note events. The UI
// thread pushes key presses/releases; the audio thread drains them at the
// start of a block. POD events, fixed storage, no locks and no allocation
// on either side after construction.
class NoteEventQueue {
public:
    struct Event {
        std::int16_t note = 0;    // MIDI note, already octave/scale adjusted
        float        velocity = 0.0f;
        bool         on = false;  // true = note-on, false = note-off
    };

    // Push one event (UI thread). Returns false if the queue is full.
    bool push(const Event& e) noexcept {
        const auto h = head_.load(std::memory_order_relaxed);
        const auto t = tail_.load(std::memory_order_acquire);
        if (h - t >= kCapacity) return false;
        buffer_[h & kMask] = e;
        head_.store(h + 1, std::memory_order_release);
        return true;
    }

    // Pop one event (audio thread). Returns false if empty.
    bool pop(Event& out) noexcept {
        const auto t = tail_.load(std::memory_order_relaxed);
        const auto h = head_.load(std::memory_order_acquire);
        if (h == t) return false;
        out = buffer_[t & kMask];
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }

private:
    static constexpr std::size_t kCapacity = 256;   // power of two
    static constexpr std::size_t kMask     = kCapacity - 1;
    std::array<Event, kCapacity> buffer_{};
    std::atomic<std::size_t>     head_{0};
    std::atomic<std::size_t>     tail_{0};
};

// Polyphonic Instrument-Forge voice engine. One of three physical models
// per note (chosen by ForgeParams::mode at note-on), a shared body
// resonator, output saturation, live pitch wheel and mod-wheel vibrato on
// every mode, and glide: the 808 always slides from the last note, the
// string and fiddle slide when a new key is pressed while another is still
// held down (legato), so a single note starts clean on pitch. Real-time safe: setSampleRate() reserves all storage; every
// other method reuses it.
class KeyboardSynth {
public:
    static constexpr int kMaxVoices = 12;
    static constexpr int kOldVoices = 6;   // what songs saved before 0.1.4 play with

    // Allocates the voices' delay lines. Call during setup, not on audio.
    void setSampleRate(double sr);

    // Audio thread, once per block: copy the current knob values in.
    void setParams(const ForgeParams& p) noexcept;

    // Audio thread: start/stop a note. `midiNote` is the final pitch.
    void noteOn(int midiNote, float velocity) noexcept;
    void noteOff(int midiNote) noexcept;
    void allNotesOff() noexcept;

    // Audio thread, per sample: summed mono output of every active voice,
    // through the body resonator and saturation stages.
    float process() noexcept;

    bool anyActive() const noexcept;

    static float midiToHz(int midiNote) noexcept;

private:
    struct Voice {
        KarplusStrong ks{};
        BowedString   bow{};
        Sub808        sub{};
        int           note    = -1;
        int           mode    = 0;
        bool          held    = false;
        float         curHz   = 0.0f;
        float         targetHz = 0.0f;
        float         startHz = 0.0f;   // the pitch the string was plucked at
        float         lastSetHz = 0.0f; // last pitch sent to the model
        std::uint64_t startedAt = 0;
        float         last    = 0.0f;   // the last sample that came out
        bool          active() const noexcept { return ks.active() || bow.active() || sub.active(); }
    };

    int  pickOldVoice() const noexcept;
    int  pickVoice(int midiNote) const noexcept;
    void recomputeBody() noexcept;

    double                         sr_ = 48000.0;
    std::array<Voice, kMaxVoices>  voices_{};
    ForgeParams                    p_{};
    Biquad                         body_{};
    float                          glideCoeff_ = 0.0f;   // per-sample slew
    float                          lastHz_     = 55.0f;
    bool                           havePrev_   = false;  // a note was played before (something to glide from)
    std::uint64_t                  now_        = 0;      // samples processed (note timing)
    std::uint64_t                  lastOnAt_   = 0;      // when the last note started
    float                          satDrive_   = 1.0f;   // Saturation: pre-gain into tanh
    float                          satMakeup_  = 1.0f;   // and the level make-up after it
    float                          lastSat_    = 0.0f;
    bool                           bodyDirty_  = true;
    double                         vibPhase_   = 0.0;   // vibrato LFO, 0..1
    CutTail                        tail_{};             // of a voice taken for a new note
};

} // namespace hem::dsp
