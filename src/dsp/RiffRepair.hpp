#pragma once

#include "dsp/AudioToMidi.hpp"
#include "dsp/Onset.hpp"
#include "dsp/TdPsola.hpp"
#include "dsp/Wsola.hpp"
#include "dsp/Yin.hpp"
#include "midi/MidiNote.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace hem::dsp {

// Surgical Riff Repair orchestrator: ties the Riff Lab knobs to the real
// WSOLA / TD-PSOLA / YIN / onset engines.
//
//   transientSensitivity  -> spectral-flux onset detector sensitivity
//   quantizeStrength       -> how far each onset is pulled onto the grid
//   swing                  -> delays the odd 1/16 grid points
//   speed                  -> global WSOLA time-stretch
//   tuneSemitones          -> global TD-PSOLA pitch shift
//   keyScaleSnapAmount     -> how far the pitch is snapped to the key/scale
//   pitchCorrectionAmount  -> master amount of the pitch correction
//   fineTuneCents          -> fine offset in cents
//   formantLock            -> 0..1: how much the instrument's body (formants)
//                             stays put when the pitch moves (1 = fully)
//   key                    -> 0..11 major, 12..23 minor (as SessionKey)
//
// All methods are offline (not the audio thread): they allocate.
struct RiffRepairParams {
    float transientSensitivity  = 0.5f;
    float quantizeStrength      = 1.0f;
    float swing                 = 0.5f;
    float speed                 = 1.0f;
    float tuneSemitones         = 0.0f;
    float keyScaleSnapAmount    = 1.0f;
    float pitchCorrectionAmount = 1.0f;
    float fineTuneCents         = 0.0f;
    float formantLock           = 1.0f;
    int   key                   = 14;   // D minor
};

class RiffRepair {
public:
    void init(double sampleRate);

    // Onset positions (sample frames) under the transient-sensitivity knob.
    std::vector<std::int64_t> onsets(const float* in, std::size_t n,
                                     const RiffRepairParams& p);

    // Time-stretch to `speed`, then pull each onset onto the grid by
    // `quantizeStrength`. Returns the repaired buffer.
    std::vector<float> quantize(const float* in, std::size_t n, double bpm,
                                const RiffRepairParams& p);
    // Speed change that keeps every attack where it belongs: each note is
    // time-stretched on its own from its attack (stretch = out/in length).
    std::vector<float> stretchKeepAttacks(const float* in, std::size_t n, double stretch,
                                          const RiffRepairParams& p);

    // Snap the riff's pitch toward the key/scale and apply the global tune
    // + fine offset via TD-PSOLA. Returns the corrected buffer and reports
    // the detected and target pitch.
    std::vector<float> pitchCorrect(const float* in, std::size_t n,
                                    const RiffRepairParams& p,
                                    float& detectedHz, float& targetHz);

    // Full repair (quantize + pitch-correct) then extract to MIDI notes.
    std::vector<hem::midi::Note> extract(const float* in, std::size_t n,
                                         double bpm, const RiffRepairParams& p);

    double sampleRate() const noexcept { return sr_; }

private:
    double      sr_ = 48000.0;
    Onset       onset_{};
    Wsola       wsola_{};
    TdPsola     psola_{};
    Yin         yin_{};
    AudioToMidi toMidi_{};
};

// Snap a MIDI note to the nearest degree of the given key/scale.
// keyCode: 0..11 = C..B major, 12..23 = C..B minor (as SessionKey).
int snapMidiToKey(int midi, int keyCode) noexcept;

} // namespace hem::dsp
