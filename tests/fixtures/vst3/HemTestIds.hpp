#pragma once

// Numbers shared by the test-fixture plugins and the gates that drive them.
// The fixtures are real VST3 plugins built from source; they exist only so
// forge_verification can prove the host against known-good behaviour.

#include <cstdint>

namespace hem::test::fixture {

inline constexpr char kVendor[] = "HEM Test Fixtures";

// ---- HemTestGain.vst3 (separate audio part and control part) ---------------
// Three plugins live in this one file:
inline constexpr char kGainName[]        = "HemTestGain";           // stereo, no latency
inline constexpr char kGainLatencyName[] = "HemTestGain Latency";   // stereo, delays by kGainLatency samples
inline constexpr char kGainMonoName[]    = "HemTestGain Mono";      // refuses stereo: mono in, mono out

// "Gain": normalized 0..1 maps to a multiplier of 0..2. The default 0.25 is
// a clearly audible 0.5x so "the plugin did nothing" can never pass as unity.
inline constexpr std::uint32_t kGainParam   = 100;
inline constexpr double        kGainDefault = 0.25;
// "Connected" (read-only): the audio part reports 1 here once the control
// part has greeted it through the host's two-way connection.
inline constexpr std::uint32_t kConnectedParam = 101;
// "Tint": lives only in the control part and is stored in its own state.
inline constexpr std::uint32_t kTintParam = 102;

// Read-only values through which the audio part reports the song position
// the host handed it with the last block (each scaled into 0..1):
inline constexpr std::uint32_t kCtxTempoParam       = 110;   // tempo / 1000
inline constexpr std::uint32_t kCtxNumeratorParam   = 111;   // time-signature top / 100
inline constexpr std::uint32_t kCtxDenominatorParam = 112;   // time-signature bottom / 100
inline constexpr std::uint32_t kCtxPlayingParam     = 113;   // 1 while playing
inline constexpr std::uint32_t kCtxRecordingParam   = 114;   // 1 while recording
inline constexpr std::uint32_t kCtxSamplesParam     = 115;   // sample position / kCtxSamplesScale
inline constexpr std::uint32_t kCtxQuartersParam    = 116;   // quarter-note position / 1e6
inline constexpr double        kCtxSamplesScale     = 1099511627776.0;   // 2^40

inline constexpr int kGainLatency = 64;

// While this environment variable is set, HemTestGain refuses to start.
inline constexpr char kRefuseEnv[] = "HEM_TEST_GAIN_REFUSE";

inline constexpr float gainMultiplier(double normalized) {
    return static_cast<float>(2.0 * normalized);
}

// ---- HemTestSynth.vst3 (one-piece instrument) ------------------------------
inline constexpr char kSynthName[] = "HemTestSynth";

// One sine voice: note-on starts it at the note's pitch (phase 0), note-off
// for that note stops it at once. Peak level = velocity * level * 0.5.
inline constexpr std::uint32_t kLevelParam = 1;   // default 1.0; MIDI CC 7 drives it
inline constexpr std::uint32_t kBendParam  = 2;   // default 0.5; MIDI pitch bend drives it
inline constexpr double        kBendRangeSemitones = 2.0;
inline constexpr float         kSynthPeak = 0.5f;

} // namespace hem::test::fixture
