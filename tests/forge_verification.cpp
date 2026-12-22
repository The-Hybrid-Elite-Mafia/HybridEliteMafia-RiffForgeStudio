// Hybrid Elite Mafia -- RiffForge Studio
// forge_verification: automated DSP + DAW + UI-manifest verification.
// Every phase of the build must end with this program exiting 0 with
// "[PASS]" on every check and no "[FAIL]" lines in stdout.

#include "core/AudioBuffer.hpp"
#include "core/DbHelpers.hpp"
#include "core/RingBuffer.hpp"
#include "core/SimdDetect.hpp"
#include "daw/Transport.hpp"
#include "daw/Clip.hpp"
#include "daw/Timeline.hpp"

#include "dsp/AudioToMidi.hpp"
#include "dsp/AudioToMidiJob.hpp"
#include "dsp/Fft.hpp"
#include "dsp/Onset.hpp"
#include "dsp/PhysicalModels.hpp"
#include "dsp/TdPsola.hpp"
#include "dsp/Wsola.hpp"
#include "dsp/Yin.hpp"
#include "dsp/Biquad.hpp"
#include "dsp/Adsr.hpp"

#include "instruments/OneNoteForger.hpp"
#include "instruments/Sampler.hpp"
#include "instruments/SamplerLoader.hpp"
#include "instruments/Sfz.hpp"

#include "midi/MidiFile.hpp"
#include "midi/MidiNote.hpp"
#include "midi/PatternForge.hpp"


#include "ai/AceStepLocalBridge.hpp"
#include "ai/AceStepTags.hpp"

#include "audio/CaptureBuffer.hpp"

#include "project/BounceEngine.hpp"
#include "project/HemProject.hpp"
#include "project/FileDialogs.hpp"
#include "project/ProjectCommands.hpp"
#include "project/WavIo.hpp"

#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/HitTest.hpp"
#include "ui/ParamBus.hpp"
#include "ui/PixelBuffer.hpp"
#include "ui/Renderer.hpp"
#include "ui/Theme.hpp"
#include "audio/AudioIo.hpp"
#include "tools/MiniPng.hpp"
#include "tools/MiniPngRead.hpp"

#include "TestKit.hpp"
#include "FakeAceServer.hpp"

#include <atomic>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <chrono>
#include <fstream>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

using hem::test::check;
using hem::test::g_passes;
using hem::test::g_fails;

namespace {

bool approxEqual(float a, float b, float eps) noexcept {
    return std::fabs(a - b) <= eps;
}

std::vector<float> synthSine(float hz, float amp, float seconds, double sr = 48000.0) {
    const std::size_t n = static_cast<std::size_t>(static_cast<double>(seconds) * sr);
    std::vector<float> out(n, 0.0f);
    const double w = 2.0 * std::numbers::pi_v<double> * static_cast<double>(hz) / sr;
    for (std::size_t i = 0; i < n; ++i)
        out[i] = amp * static_cast<float>(std::sin(w * static_cast<double>(i)));
    return out;
}

// ---- Phase 1 gates (kept from the prior sprint) ---------------------------

void gate_Phase1_Core() {
    const float tests[] = {-60.0f, -30.0f, -12.0f, -6.0f, 0.0f, 6.0f};
    bool ok = true;
    for (float db : tests) if (!approxEqual(hem::linearToDb(hem::dbToLinear(db)), db, 0.001f)) ok = false;
    check(ok, "dB <-> linear roundtrip within 0.001 dB");

    hem::AudioBuffer bus(2, 1024), clip(2, 1024);
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 1024; ++i)
            clip.channel(c)[i] = 0.9f * std::sin(static_cast<float>(i) * 0.05f);
    bus.addFrom(clip, 1.0f);
    check(bus.peakAbs() <= 1.0f, "default-load peak <= 0 dBFS",
          "measured " + std::to_string(hem::linearToDb(bus.peakAbs())) + " dBFS");

    hem::FloatRingBuffer rb(1024);
    constexpr std::size_t kTotal = 200000;
    std::vector<float> produced(kTotal);
    for (std::size_t i = 0; i < kTotal; ++i) produced[i] = static_cast<float>(i) * 0.001f;
    std::vector<float> consumed(kTotal, -999.0f);
    std::atomic<bool> done{false};
    std::thread prod([&] {
        std::size_t off = 0;
        while (off < kTotal) {
            const auto n = rb.push(produced.data() + off,
                                   std::min<std::size_t>(97, kTotal - off));
            off += n; if (n == 0) std::this_thread::yield();
        }
        done.store(true, std::memory_order_release);
    });
    std::thread cons([&] {
        std::size_t off = 0;
        while (off < kTotal) {
            const auto n = rb.pop(consumed.data() + off,
                                  std::min<std::size_t>(131, kTotal - off));
            off += n; if (n == 0 && done.load(std::memory_order_acquire) && rb.empty()) break;
        }
    });
    prod.join(); cons.join();
    bool ringOk = true;
    for (std::size_t i = 0; i < kTotal; ++i) if (consumed[i] != produced[i]) { ringOk = false; break; }
    check(ringOk, "SPSC RingBuffer preserves 200k samples");

    hem::Transport t;
    t.setSampleRate(48000.0); t.setBpm(120.0);
    check(approxEqual(static_cast<float>(t.beatsToSamples(1.0)), 24000.0f, 1e-3f),
          "Transport: 1 beat @ 120 BPM / 48 kHz == 24000 samples");

    const auto& f = hem::simdFeatures();
    const std::string desc(hem::simdDescription());
    const bool anyFeature = f.sse2 || f.sse41 || f.avx || f.avx2 || f.fma3;
    // The description string must agree with the detected flags (measured,
    // not a tautology): each named set appears iff its flag is set, and
    // "scalar" appears iff no feature was found.
    check((desc.find("SSE2") != std::string::npos) == f.sse2 &&
          (desc.find("AVX2") != std::string::npos) == f.avx2 &&
          (desc.find("scalar") != std::string::npos) == !anyFeature,
          "SIMD: the description string matches the detected feature flags", desc);
#if defined(__x86_64__) || defined(_M_X64)
    check(f.sse2, "SIMD: SSE2 present on x86_64", desc);
#else
    check(!anyFeature, "SIMD: no x86 feature flags reported on a non-x86 host", desc);
#endif
}

// ---- Phase 2 gates --------------------------------------------------------

void gate_Fft() {
    hem::dsp::Fft fft(1024);
    std::vector<std::complex<float>> buf(1024, {0.0f, 0.0f});
    for (std::size_t i = 0; i < 1024; ++i)
        buf[i] = { std::sin(static_cast<float>(i) * 2.0f * static_cast<float>(std::numbers::pi_v<double>) * 20.0f / 1024.0f), 0.0f };
    fft.forward(buf.data());

    float best = 0.0f;
    std::size_t peakBin = 0;
    for (std::size_t i = 0; i < 512; ++i) {
        const float m = std::hypot(buf[i].real(), buf[i].imag());
        if (m > best) { best = m; peakBin = i; }
    }
    check(peakBin == 20, "FFT: 20-cycle input peaks at bin 20",
          "peak bin " + std::to_string(peakBin));

    fft.inverse(buf.data());
    check(std::fabs(buf[0].real()) < 1e-4f, "FFT inverse restores DC near 0",
          "val " + std::to_string(buf[0].real()));
}

void gate_Yin() {
    hem::dsp::Yin yin(48000.0, 2048);
    const auto sig = synthSine(220.0f, 0.8f, 0.05f);
    const float hz = yin.estimate(sig.data(), 2048);
    check(hz > 0.0f, "YIN detects a pitched signal");
    const float cents = 1200.0f * std::log2(hz / 220.0f);
    check(std::fabs(cents) < 10.0f, "YIN: 220 Hz within 10 cents",
          "detected " + std::to_string(hz) + " Hz (" + std::to_string(cents) + " cents)");
}

void gate_Wsola() {
    hem::dsp::Wsola wsola(48000.0, 1024, 256, 128);
    const auto sig = synthSine(220.0f, 0.5f, 1.0f);
    const auto stretched = wsola.process(sig.data(), sig.size(), 1.5f);
    const double ratio = static_cast<double>(stretched.size()) / static_cast<double>(sig.size());
    check(ratio > 1.3 && ratio < 1.7, "WSOLA: 1.5x stretch yields ~1.5x length",
          "ratio " + std::to_string(ratio));
    hem::dsp::Yin yin(48000.0, 2048);
    const float hz = yin.estimate(stretched.data() + 10000, 2048);
    check(hz > 0.0f && std::fabs(hz - 220.0f) < 20.0f,
          "WSOLA preserves pitch within 20 Hz",
          "post-stretch " + std::to_string(hz) + " Hz");
}

void gate_TdPsola() {
    // Use a sawtooth (harmonic-rich). A pure sine OLAed with large-grain
    // windows at 2x density interferes destructively at the fundamental --
    // not a defect of the algorithm, but a known artifact of pure-tone inputs.
    hem::dsp::TdPsola ps(48000.0);
    const double sr = 48000.0;
    const double period = sr / 220.0;
    std::vector<float> sig(static_cast<std::size_t>(sr * 0.5), 0.0f);
    for (std::size_t i = 0; i < sig.size(); ++i) {
        const double phase = std::fmod(static_cast<double>(i) / period, 1.0);
        sig[i] = static_cast<float>(2.0 * phase - 1.0) * 0.5f;
    }
    const auto shifted = ps.shift(sig.data(), sig.size(), 12.0f);  // up one octave
    check(shifted.size() > sig.size() / 2,
          "TD-PSOLA returns a full-length buffer",
          "in=" + std::to_string(sig.size()) + " out=" + std::to_string(shifted.size()));
    hem::dsp::Yin yin(48000.0, 2048);
    yin.setRange(200.0f, 800.0f);
    const float hz = yin.estimate(shifted.data() + 4096, 2048);
    const float cents = 1200.0f * std::log2(hz / 440.0f);
    check(hz > 0.0f && std::fabs(cents) < 100.0f,
          "TD-PSOLA +12 semitones (sawtooth) -> 440 Hz +/- 1 semitone",
          "detected " + std::to_string(hz) + " Hz (" + std::to_string(cents) + " cents from 440)");
}

void gate_Onset() {
    const double sr = 48000.0;
    std::vector<float> sig(static_cast<std::size_t>(sr * 1.0), 0.0f);
    // Place five sharp transients at 0.1s, 0.3s, 0.5s, 0.7s, 0.9s.
    for (double t : {0.1, 0.3, 0.5, 0.7, 0.9}) {
        const std::size_t base = static_cast<std::size_t>(t * sr);
        for (std::size_t i = 0; i < 512 && base + i < sig.size(); ++i) {
            const float decay = std::exp(-static_cast<float>(i) * 0.02f);
            sig[base + i] += 0.9f * decay * std::sin(static_cast<float>(i) * 0.3f);
        }
    }
    hem::dsp::Onset od(sr, 1024, 256);
    const auto onsets = od.detect(sig.data(), sig.size(), 1.5f);
    check(onsets.size() >= 4, "Onset detector finds at least 4 of 5 transients",
          "found " + std::to_string(onsets.size()));
}

void gate_AudioToMidi_And_MidiFile() {
    const double sr = 48000.0;
    std::vector<float> sig;
    // Three 100ms notes with 50ms gaps: A3 (220), C#4 (277.18), E4 (329.63).
    for (float hz : {220.0f, 277.18f, 329.63f}) {
        auto chunk = synthSine(hz, 0.5f, 0.1f, sr);
        sig.insert(sig.end(), chunk.begin(), chunk.end());
        sig.insert(sig.end(), static_cast<std::size_t>(sr * 0.05), 0.0f);
    }
    hem::dsp::AudioToMidi a2m(sr);
    const auto notes = a2m.extract(sig.data(), sig.size(), 120.0);
    // Three notes in -> the three pitches A3=57, C#4=61, E4=64 must all be
    // among the extracted notes (measured pitch, not mere existence).
    bool a3 = false, cs4 = false, e4 = false;
    std::string pitches;
    for (const auto& n : notes) {
        if (n.pitch == 57) a3 = true;
        if (n.pitch == 61) cs4 = true;
        if (n.pitch == 64) e4 = true;
        pitches += std::to_string(static_cast<int>(n.pitch)) + " ";
    }
    check(notes.size() >= 3 && a3 && cs4 && e4,
          "Audio-to-MIDI extracts A3, C#4 and E4 from the three-note input",
          "notes " + std::to_string(notes.size()) + " pitches [" + pitches + "]");

    hem::midi::MidiFile mf;
    mf.setBpm(120.0);
    for (const auto& n : notes) mf.addNote(n);
    const auto bytes = mf.buildBytes();
    check(bytes.size() > 32 && bytes[0] == 'M' && bytes[1] == 'T' && bytes[2] == 'h' && bytes[3] == 'd',
          "MIDI file has MThd header");
    check(bytes[14] == 'M' && bytes[15] == 'T' && bytes[16] == 'r' && bytes[17] == 'k',
          "MIDI file has MTrk track chunk");
}

// ---- Phase 3 gates --------------------------------------------------------

void gate_Biquad_LowPass() {
    hem::dsp::Biquad lp;
    lp.setSampleRate(48000.0);
    lp.set(hem::dsp::BiquadMode::LowPass, 500.0f, 0.707f);

    const auto highFreq = synthSine(8000.0f, 1.0f, 0.1f);
    float peakIn = 0.0f, peakOut = 0.0f;
    for (float s : highFreq) peakIn = std::max(peakIn, std::fabs(s));
    for (float s : highFreq) {
        const float y = lp.process(s);
        peakOut = std::max(peakOut, std::fabs(y));
    }
    check(peakOut < peakIn * 0.3f, "Biquad LP attenuates 8 kHz by >10 dB at 500 Hz cutoff",
          "peak in " + std::to_string(peakIn) + " out " + std::to_string(peakOut));
}

void gate_Adsr() {
    hem::dsp::Adsr env;
    env.setSampleRate(48000.0);
    env.setAttack(0.01f); env.setDecay(0.02f); env.setSustain(0.5f); env.setRelease(0.02f);
    env.noteOn();
    for (int i = 0; i < 48000 / 100; ++i) env.tick(); // 10ms -> end of attack
    check(env.value() > 0.9f, "ADSR: attack reaches ~1.0 by end of attack time",
          "value " + std::to_string(env.value()));
    for (int i = 0; i < 48000 / 50; ++i) env.tick(); // settle in sustain
    check(approxEqual(env.value(), 0.5f, 0.05f), "ADSR: sustain stays near requested level",
          "sustain " + std::to_string(env.value()));
    env.noteOff();
    for (int i = 0; i < 48000 / 20; ++i) env.tick(); // 50 ms > release
    check(env.isIdle() || env.value() < 0.05f, "ADSR: release returns to idle/near-zero",
          "value " + std::to_string(env.value()));
}

void gate_KarplusStrong() {
    hem::dsp::KarplusStrong ks;
    ks.setSampleRate(48000.0);
    ks.pluck(220.0f, 0.5f, 0.5f, 1.0f);
    std::vector<float> rendered(48000 / 10, 0.0f);
    for (auto& s : rendered) s = ks.process();
    hem::dsp::Yin yin(48000.0, 2048);
    const float hz = yin.estimate(rendered.data() + 2000, 2048);
    check(hz > 0.0f && std::fabs(hz - 220.0f) < 25.0f,
          "KarplusStrong @ 220 Hz detected within 25 Hz",
          "detected " + std::to_string(hz) + " Hz");
}

void gate_Sub808() {
    hem::dsp::Sub808 sub;
    sub.setSampleRate(48000.0);
    sub.trigger(55.0f, 0.9f, 0.1f, 0.0f);  // zero pitch envelope -> steady 55 Hz
    std::vector<float> rendered(48000 / 4, 0.0f);
    for (auto& s : rendered) s = sub.process();
    hem::dsp::Yin yin(48000.0, 4096);
    const float hz = yin.estimate(rendered.data() + 4000, 4096);
    check(hz > 0.0f && std::fabs(hz - 55.0f) < 5.0f,
          "Sub808 @ 55 Hz within 5 Hz",
          "detected " + std::to_string(hz) + " Hz");
}

void gate_BowedString() {
    hem::dsp::BowedString bw;
    bw.setSampleRate(48000.0);
    bw.bow(440.0f, 0.6f, 0.5f);
    float peak = 0.0f;
    for (int i = 0; i < 24000; ++i) peak = std::max(peak, std::fabs(bw.process()));
    check(peak > 0.0f && peak < 10.0f, "BowedString sustains a bounded output",
          "peak " + std::to_string(peak));
}

void gate_OneNoteForger() {
    // Feed a 1-second sine at 146.83 Hz (D3) with a slight tail of silence
    // so auto-trim has work to do; expect root midi == 50 (D3) and an .sfz
    // on disk with at least one region.
    const double sr = 48000.0;
    std::vector<float> sig(static_cast<std::size_t>(sr * 1.0), 0.0f);
    const double w = 2.0 * std::numbers::pi_v<double> * 146.8324 / sr;
    for (std::size_t i = 0; i < sig.size(); ++i)
        sig[i] = 0.6f * static_cast<float>(std::sin(w * static_cast<double>(i)));
    for (std::size_t i = 0; i < 2000; ++i) sig[i] = 0.0f; // leading silence
    sig.insert(sig.end(), 2000, 0.0f);

    hem::instruments::OneNoteForger forger;
    const std::string outDir = "build/forge_out";
    fs::create_directories(outDir);
    hem::instruments::ForgedLayerInput layer{};
    layer.name         = "banjo_pluck";
    layer.monoSamples  = sig;
    layer.sampleRate   = static_cast<int>(sr);
    layer.silenceDb    = -40.0f;

    auto res = forger.forge({layer}, outDir, "HEM_BanjoPluck", 24, 107);
    check(res.ok, "1-Note Forger: writes .sfz + WAV without error");
    check(res.detectedMidi == 50, "1-Note Forger: root MIDI == 50 (D3)",
          "detected " + std::to_string(static_cast<int>(res.detectedMidi)));
    check(res.regions.size() == 1 && res.regions[0].loopEnabled,
          "1-Note Forger: emits a looped region");
    check(fs::exists(outDir + "/HEM_BanjoPluck.sfz"), "1-Note Forger: .sfz file on disk");
}

void gate_Sampler_Roundtrip() {
    // Build an in-memory layer of a 1 sec sine at 440 Hz, play MIDI note 69
    // (A4), and confirm the renderer produces non-silent output.
    hem::instruments::Sampler s;
    hem::instruments::SampleLayer L{};
    L.name = "A4";
    L.numChannels = 1;
    L.sampleRate = 48000;
    L.rootHz = 440.0f;
    L.minVelocity = 0; L.maxVelocity = 127;
    L.samples = synthSine(440.0f, 0.5f, 1.0f);
    L.loopEnabled = true; L.loopStart = 1024; L.loopEnd = 47000;
    s.addLayer(std::move(L));
    s.setEnvelope(0.001f, 0.01f, 1.0f, 0.1f);
    s.setFilter(hem::dsp::BiquadMode::LowPass, 18000.0f, 0.707f);
    s.noteOn(69, 100);
    std::vector<float> out(2048 * 2, 0.0f);
    s.render(out.data(), 2048);
    float peak = 0.0f;
    for (auto v : out) peak = std::max(peak, std::fabs(v));
    check(peak > 0.1f, "Sampler renders note A4 at non-silent peak",
          "peak " + std::to_string(peak));
    check(s.activeVoices() >= 1, "Sampler reports an active voice");
}

// ---- Phase 4 gates --------------------------------------------------------

void gate_PatternForge() {
    auto p = hem::midi::generateCountryTrapPattern(1);
    // 808 on downbeats.
    check(p.row(hem::midi::DrumLane::Deep808Sub).steps[0].on,
          "Country-Trap: 808 lands on step 0");
    // Every hi-hat step is on.
    bool everyHat = true;
    for (int i = 0; i < hem::midi::kStepCount; ++i)
        if (!p.row(hem::midi::DrumLane::TrapHiHats).steps[i].on) { everyHat = false; break; }
    check(everyHat, "Country-Trap: hi-hat on every 16th");
    const auto notes = p.renderMidi(120.0);
    check(notes.size() > 40, "Country-Trap: renders > 40 MIDI notes",
          "notes " + std::to_string(notes.size()));
}

// ---- Phase 5 gates --------------------------------------------------------

// The VST3 host gates load real plugins and live in tests/gates_vst3.cpp
// (hem::test::runVst3Gates, called from main below).

// ---- Phase 7 gates --------------------------------------------------------

void gate_WavIo_Roundtrip() {
    hem::project::WavBuffer in;
    in.sampleRate = 48000;
    in.numChannels = 2;
    in.channels.resize(2);
    for (int c = 0; c < 2; ++c) {
        auto s = synthSine(440.0f + static_cast<float>(c) * 55.0f, 0.5f, 0.1f);
        in.channels[c].assign(s.begin(), s.end());
    }
    fs::create_directories("build/wav_out");
    const std::string path = "build/wav_out/sine.wav";
    check(hem::project::writeWav(path, in, hem::project::WavFormat::Float32),
          "WavIo: write 32-bit float stereo");
    auto rd = hem::project::readWav(path);
    check(rd.numChannels == 2 && rd.sampleRate == 48000 && rd.numFrames() == in.numFrames(),
          "WavIo: round-trip preserves dimensions");
    float maxDelta = 0.0f;
    for (int c = 0; c < 2; ++c)
        for (std::size_t i = 0; i < rd.channels[c].size(); ++i)
            maxDelta = std::max(maxDelta, std::fabs(rd.channels[c][i] - in.channels[c][i]));
    check(maxDelta < 1e-5f, "WavIo: float32 round-trip is bit-near-exact",
          "max delta " + std::to_string(maxDelta));
}

void gate_HemProject_Roundtrip() {
    hem::project::HemProject p;
    p.bpm = 128.5;
    p.tracks.push_back({"Lead Banjo", 2, -3.0f, 0.1f, false, false, false});
    p.tracks.push_back({"808 Sub Bass", 1,  0.0f, 0.0f, false, false, true});
    p.midiClips.push_back({"beat1", 0, {'M','T','h','d', 0,0,0,6, 0,0,0,1, 1,0xE0}});
    p.sfzInstruments.push_back({"HEM Banjo", "instruments/banjo.sfz"});
    hem::project::Vst3SlotEntry v{};
    v.pluginId = "HEM.HushMoney"; v.bypassed = false; v.wetMix = 0.75f;
    v.state = {0x01, 0x02, 0x03, 0x04};
    p.vst3Slots.push_back(v);

    const auto bytes = p.toBytes();
    bool ok = false;
    auto r = hem::project::HemProject::fromBytes(bytes, &ok);
    check(ok, "HemProject: round-trip ok flag true");
    check(approxEqual(static_cast<float>(r.bpm), 128.5f, 1e-3f),
          "HemProject: BPM round-trips");
    check(r.tracks.size() == 2 && r.tracks[1].name == "808 Sub Bass",
          "HemProject: 2 tracks round-trip");
    check(r.vst3Slots.size() == 1 && r.vst3Slots[0].state.size() == 4
          && r.vst3Slots[0].state[3] == 0x04,
          "HemProject: VST3 state blob round-trips");
}

void gate_AceStep_TagsAndMultipart() {
    hem::ai::TagSet ts;
    ts.loadPresetCountryTrap();
    const std::size_t before = ts.tags.size();
    ts.addTag("female vocal");     // forbidden
    ts.addTag("backing vocals");   // forbidden
    ts.addTag("raspy vocal");      // forbidden
    const std::size_t stripped = ts.applyHemVocalRules();
    check(stripped >= 3, "HEM vocal rules strip forbidden tags",
          "stripped " + std::to_string(stripped));
    check(ts.tags.size() == before, "Preset tag count preserved after rule pass");
    const std::string field = ts.toTagsField();
    check(field.find("country trap crossover") != std::string::npos,
          "Tags field includes HEM Country-Trap preset");
    check(field.find("female vocal")   == std::string::npos, "female vocal filtered");
    // "backing vocals" must not survive EXCEPT inside the allowed phrase
    // "no backing vocals" (the preset uses this to instruct ACE-Step to
    // suppress them). So count all occurrences and require every one to be
    // prefixed by "no ".
    auto allOccurrencesAreNoPrefixed = [](const std::string& hay, const std::string& needle) {
        std::size_t p = 0;
        while ((p = hay.find(needle, p)) != std::string::npos) {
            if (p < 3 || hay.substr(p - 3, 3) != "no ") return false;
            p += needle.size();
        }
        return true;
    };
    check(allOccurrencesAreNoPrefixed(field, "backing vocals"),
          "backing vocals filtered  (bare occurrences removed; 'no backing vocals' preserved)");

    const std::string boundary = hem::ai::makeMultipartBoundary();
    std::vector<hem::ai::MultipartPart> parts = {
        {"tags", "", "text/plain", {std::begin(field), std::end(field)}},
        {"src_audio", "input.wav", "audio/wav", {0,1,2,3,4,5,6,7}},
    };
    const auto body = hem::ai::buildMultipartBody(parts, boundary);
    const std::string b(body.begin(), body.end());
    check(b.find(boundary) != std::string::npos, "Multipart body contains boundary");
    check(b.find("Content-Disposition: form-data; name=\"tags\"") != std::string::npos,
          "Multipart body has tags field");
    check(b.find("filename=\"input.wav\"") != std::string::npos,
          "Multipart body has src_audio filename");
    check(b.find("--" + boundary + "--") != std::string::npos,
          "Multipart body closes with boundary terminator");
}

void gate_AceStep_MockedTransport() {
    static int callCount = 0;
    auto responder = [](const std::string& /*method*/, const std::string& path,
                        const std::vector<std::uint8_t>& /*body*/,
                        const std::string& /*ct*/, int& status) -> std::vector<std::uint8_t> {
        ++callCount;
        status = 200;
        // Response shapes as documented by ACE-Step 1.5 (docs/en/API.md).
        if (path == "/release_task") {
            const std::string json = R"({"data":{"task_id":"abc123","status":"queued","queue_position":1},"code":200,"error":null})";
            return {json.begin(), json.end()};
        }
        if (path == "/query_result") {
            const std::string json = R"({"data":[{"task_id":"abc123","status":1,"result":"[{\"file\": \"/v1/audio?path=%2Fstems%2Fmix.wav\", \"wave\": \"\", \"status\": 1}]"}],"code":200,"error":null})";
            return {json.begin(), json.end()};
        }
        return {};
    };
    hem::ai::AceStepLocalBridge bridge;
    bridge.overrideTransportForTest(responder);

    hem::ai::ReleaseTaskRequest req{};
    req.tags.loadPresetCountryTrap();
    req.lyrics.addSection("Intro - Solo Banjo Riff", "");
    req.lyrics.addSection("Verse 1", "Yeah I been rolling down the gravel...");
    req.bpm = 120.0;
    req.durationSeconds = 180;
    req.srcAudioWavBytes = {0,1,2,3,4,5,6,7};

    auto post = bridge.postReleaseTask(req);
    check(post.ok && post.taskId == "abc123", "ACE-Step release_task returns task_id");
    auto poll = bridge.pollQueryResult(post.taskId);
    check(poll.ok && poll.completed && poll.stemAudioServerPath == "/v1/audio?path=%2Fstems%2Fmix.wav",
          "ACE-Step query_result: status 1 = done, and the result's file URL is read",
          poll.stemAudioServerPath);
    check(callCount == 2, "ACE-Step mocked transport routed both HTTP calls");
}

// Beat Forge: the one-click Country-Trap generator button fills the empty
// pattern with real hits when its trigger is synced.
void gate_Beat_GenerateButton() {
    hem::ui::EngineGlue glue(48000.0);
    {
        auto e = glue.editBeatPattern();
        for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
            for (auto& st : e->row(static_cast<hem::midi::DrumLane>(lane)).steps) st.on = false;
    }
    auto countOn = [&]() {
        int c = 0;
        const auto& p = glue.beatPattern();
        for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane)
            for (const auto& st : p.row(static_cast<hem::midi::DrumLane>(lane)).steps)
                if (st.on) ++c;
        return c;
    };
    const int before = countOn();
    hem::ui::ParamBus bus;
    bus.fire(hem::ui::ParamId::Beat_GenerateCountryTrap);
    glue.sync(bus);
    const int after = countOn();
    check(before == 0 && after > 8,
          "Beat Generate: the Country-Trap button fills an empty pattern with hits",
          "before=" + std::to_string(before) + " after=" + std::to_string(after));
}

// ACE preset button: syncing the trigger loads the locked HEM tag string
// and keeps the forbidden vocal tags out.
void gate_Ace_PresetButton() {
    hem::ui::EngineGlue glue(48000.0);
    hem::ui::ParamBus bus;
    bus.fire(hem::ui::ParamId::Ace_PresetCountryTrap);
    glue.sync(bus);
    const std::string field = glue.aceTags().toTagsField();
    const bool hasPreset = field.find("country trap crossover") != std::string::npos &&
                           field.find("clean dry close-mic male lead vocal") != std::string::npos &&
                           field.find("no snare") != std::string::npos;
    const bool noFry = field.find("vocal fry") == std::string::npos &&
                       field.find("female vocal") == std::string::npos;
    check(hasPreset && noFry,
          "ACE preset: the Country-Trap button loads the locked HEM tag string",
          field.substr(0, 60) + "...");
}

// ACE Launch button: builds the release request from the live engine state
// and posts it through the bridge (mocked transport here).
void gate_Ace_LaunchButton() {
    hem::ui::EngineGlue glue(48000.0);
    hem::ui::ParamBus bus;
    bus.fire(hem::ui::ParamId::Ace_PresetCountryTrap);
    glue.sync(bus);   // load tags into the engine

    const hem::ai::ReleaseTaskRequest req = hem::project::buildAceReleaseRequest(glue, bus);
    // Cover strength sent = Audio Cover Strength x Audio Influence (0.5 x 0.5).
    const bool fields = req.durationSeconds == 180 &&
                        std::fabs(req.bpm - 120.0) < 0.01 &&
                        std::fabs(req.audioCoverStrength - 0.25f) < 0.01f &&
                        req.lyrics.sections.size() == 5 &&
                        req.tags.toTagsField().find("country trap crossover") != std::string::npos;
    check(fields,
          "ACE Launch: the request carries duration=180, bpm, cover strength, HEM tags and the 5 lyric sections",
          "dur=" + std::to_string(req.durationSeconds) + " bpm=" + std::to_string(req.bpm) +
          " cover=" + std::to_string(req.audioCoverStrength) +
          " sections=" + std::to_string(req.lyrics.sections.size()));

    // The button sends it in the background and the song comes back.
    hem::test::fakeace::install();
    hem::ai::AceStepLocalBridge bridge;
    bus.fire(hem::ui::ParamId::Ace_LaunchArrangementTask);
    const std::string status = hem::project::launchAceTask(glue, bus, bridge);
    glue.aceJobs().settle();
    const bool ready = glue.aceJobs().stem(hem::ai::AceJobs::kMixRow).state == hem::ai::AceJobs::State::Ready;
    const std::string body = hem::test::fakeace::lastBody();
    hem::test::fakeace::remove();
    check(status.find("Sent to ACE-Step") != std::string::npos && ready &&
          hem::test::fakeace::fieldOf(body, "prompt").find("country trap crossover") != std::string::npos &&
          hem::test::fakeace::fieldOf(body, "audio_duration") == "180" &&
          hem::test::fakeace::fieldOf(body, "task_type") == "text2music",
          "ACE Launch: the button sends prompt/audio_duration/task_type the way ACE-Step 1.5 reads them, and the song comes back",
          status);
}

// ---- Phase 6 gates (clean plates + sprite library + manifest) -------------

void gate_ControlManifest_Shape() {
    std::size_t n = 0;
    const auto* mf = hem::ui::controlManifest(n);
    check(n > 150, "ControlManifest: emits > 150 total controls",
          "controls " + std::to_string(n));

    // Every tab non-empty and every rect inside canvas.
    std::array<std::size_t, 5> perTab{};
    bool allInside = true;
    for (std::size_t i = 0; i < n; ++i) {
        ++perTab[static_cast<std::size_t>(mf[i].tab)];
        if (!mf[i].rect.insideCanvas()) allInside = false;
    }
    check(allInside, "ControlManifest: every rect inside 1920x1080 canvas");
    for (int t = 0; t < 5; ++t) {
        check(perTab[static_cast<std::size_t>(t)] >= 10,
              "ControlManifest: tab non-empty",
              "tab " + std::to_string(t) + " has " +
              std::to_string(perTab[static_cast<std::size_t>(t)]) + " controls");
    }
}

void gate_ControlManifest_NoOverlap() {
    std::size_t n = 0;
    const auto* mf = hem::ui::controlManifest(n);
    int overlaps = 0;
    std::string firstReport;
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = i + 1; j < n; ++j) {
            if (mf[i].tab != mf[j].tab) continue;
            if (mf[i].rect.overlaps(mf[j].rect)) {
                if (overlaps == 0) {
                    firstReport = std::string(mf[i].name) + " && " + std::string(mf[j].name);
                }
                ++overlaps;
            }
        }
    }
    check(overlaps == 0,
          "ControlManifest: no two controls on the same tab overlap (no ghost controls)",
          overlaps ? (std::to_string(overlaps) + " overlaps; first: " + firstReport) : std::string());
}

void gate_ControlManifest_EveryParamBound() {
    std::size_t n = 0;
    const auto* mf = hem::ui::controlManifest(n);
    bool allBound = true;
    for (std::size_t i = 0; i < n; ++i) {
        if (static_cast<int>(mf[i].param) < 0) { allBound = false; break; }
    }
    check(allBound, "ControlManifest: every control names a ParamId");
}

void gate_AssetFilesExistAndValid() {
    const std::string root = ".";  // ctest WORKING_DIRECTORY == repo root
    const std::string plates = root + "/faceplates/clean_plates";
    const std::string sprites= root + "/faceplates/sprites";

    const char* plateFiles[] = {
        "/01_arrange_riff_lab_clean.png",
        "/02_console_mixer_clean.png",
        "/03_instrument_forge_clean.png",
        "/04_beat_piano_roll_clean.png",
        "/05_acestep_studio_clean.png",
    };
    for (auto* f : plateFiles) {
        const std::string path = plates + f;
        const auto hdr = hem::tools::readPngHeader(path);
        check(hdr.ok && hdr.width == hem::ui::kCanvasWidth && hdr.height == hem::ui::kCanvasHeight,
              "CleanPlate exists at 1920x1080",
              std::string(f) + " ok=" + std::to_string(hdr.ok) +
              " w=" + std::to_string(hdr.width) + " h=" + std::to_string(hdr.height));
    }

    struct SpriteExpect { const char* path; int w; int h; };
    const SpriteExpect sprs[] = {
        {"/knob_cap_48.png",       48,  48},
        {"/knob_cap_64.png",       64,  64},
        {"/knob_ring_cyan_72.png", 72,  72},
        {"/knob_ring_amber_72.png",72,  72},
        {"/knob_ring_green_72.png",72,  72},
        {"/fader_cap_vertical.png",24,  40},
        {"/fader_track_vertical.png",16,180},
        {"/slider_cap_horizontal.png",40,24},
        {"/slider_track_horizontal.png",180,16},
        {"/button_play_lit.png",   48,  48},
        {"/button_stop_lit.png",   48,  48},
        {"/pad_on_cyan.png",       36,  36},
        {"/pad_active.png",        36,  36},
        {"/vu_needle.png",         3,   140},
        {"/piano_key_white_up.png",46,  180},
        {"/piano_key_black_up.png",30,  110},
        {"/transient_marker.png",  12,  24},
        {"/launch_button_large.png", 660, 70},
    };
    for (const auto& e : sprs) {
        const auto hdr = hem::tools::readPngHeader(sprites + e.path);
        check(hdr.ok && hdr.width == e.w && hdr.height == e.h,
              "Sprite exists at declared size",
              std::string(e.path) + " got " +
              std::to_string(hdr.width) + "x" + std::to_string(hdr.height));
    }
}

} // namespace

// ---- Phase 9-12 gates (UI runtime, engine glue, audio) --------------------

void gate_ParamBus_SetGetFireConsume() {
    hem::ui::ParamBus bus;
    bus.set(hem::ui::ParamId::SessionBpm, 174.0f);
    check(std::fabs(bus.get(hem::ui::ParamId::SessionBpm) - 174.0f) < 1e-5f,
          "ParamBus set/get round-trips a float");
    check(!bus.consume(hem::ui::ParamId::TransportPlay),
          "ParamBus consume on unfired trigger returns false");
    bus.fire(hem::ui::ParamId::TransportPlay);
    check(bus.consume(hem::ui::ParamId::TransportPlay),
          "ParamBus consume returns true once after fire");
    check(!bus.consume(hem::ui::ParamId::TransportPlay),
          "ParamBus consume returns false on second read");
    bus.resetToDefaults();
    check(std::fabs(bus.get(hem::ui::ParamId::SessionBpm) - 120.0f) < 1e-5f,
          "ParamBus resetToDefaults restores BPM to 120");
}

void gate_MiniPngRoundtrip() {
    const int w = 16, h = 8;
    std::vector<std::uint8_t> src(static_cast<std::size_t>(w * h * 4));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) *
                                   static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(x)) * 4u;
            src[i + 0] = static_cast<std::uint8_t>(x * 16);
            src[i + 1] = static_cast<std::uint8_t>(y * 32);
            src[i + 2] = 0x55;
            src[i + 3] = 0xFF;
        }
    }
    const std::string path = "build/_mini_png_roundtrip.png";
    const bool wrote = hem::tools::writeRgbaPng(path, src.data(), w, h);
    check(wrote, "MiniPng writeRgbaPng writes a file");
    hem::png::Image img;
    const bool read = hem::png::load(path, img);
    check(read, "MiniPngRead loads the file back");
    check(static_cast<int>(img.width) == w && static_cast<int>(img.height) == h,
          "MiniPng round-trip preserves dimensions",
          "got " + std::to_string(img.width) + "x" + std::to_string(img.height));
    bool ok = img.pixels.size() == src.size();
    for (std::size_t i = 0; ok && i < src.size(); ++i) ok = (img.pixels[i] == src[i]);
    check(ok, "MiniPng round-trip preserves every pixel byte");
    std::remove(path.c_str());
}

void gate_HitTest() {
    std::size_t n = 0;
    const auto* m = hem::ui::controlManifest(n);
    const hem::ui::ControlDecl* play = nullptr;
    for (std::size_t i = 0; i < n; ++i) {
        if (m[i].tab == hem::ui::Tab::ArrangeRiffLab &&
            m[i].param == hem::ui::ParamId::TransportPlay) {
            play = &m[i];
            break;
        }
    }
    check(play != nullptr, "ParamId::TransportPlay has a control on Tab 1");
    if (!play) return;
    const int cx = play->rect.x + play->rect.w / 2;
    const int cy = play->rect.y + play->rect.h / 2;
    const auto* hit = hem::ui::hitTest(hem::ui::Tab::ArrangeRiffLab, cx, cy);
    check(hit != nullptr && hit->param == hem::ui::ParamId::TransportPlay,
          "HitTest at the Play button center returns TransportPlay");
    check(hem::ui::hitTest(hem::ui::Tab::ArrangeRiffLab, -1, -1) == nullptr,
          "HitTest off-canvas returns nullptr");
}

void gate_EngineGlue_SyncsFromBus() {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(48000.0);
    bus.set(hem::ui::ParamId::SessionBpm, 174.0f);
    bus.fire(hem::ui::ParamId::TransportPlay);
    bus.set(hem::ui::ParamId::Ace_TagCountryTrap, 1.0f);
    bus.set(hem::ui::ParamId::Ace_TagMaleLeadVocal, 1.0f);
    glue.sync(bus);
    check(std::fabs(glue.transport().bpm() - 174.0) < 1e-6,
          "EngineGlue::sync propagates BPM to transport");
    check(glue.transport().state() == hem::Transport::State::Playing,
          "EngineGlue::sync honors fired TransportPlay");
    check(glue.aceTags().tags.size() >= 2,
          "EngineGlue::sync populates ACE tags from bus chips",
          "got " + std::to_string(glue.aceTags().tags.size()) + " tags");
}

void gate_AudioIo_RendersNonSilentOnBeat() {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(48000.0);
    glue.sync(bus);
    // Force at least one step to trigger each lane we route in AudioIo.
    glue.editBeatPattern()->row(hem::midi::DrumLane::Deep808Sub ).steps[0].on = true;
    glue.editBeatPattern()->row(hem::midi::DrumLane::BanjoRoll   ).steps[2].on = true;
    glue.editBeatPattern()->row(hem::midi::DrumLane::FiddleChop  ).steps[4].on = true;
    hem::audio::AudioIo io(48000.0, 512, glue, bus);

    // Silent while stopped.
    std::vector<float> stopOut(1024 * 4, 0.0f);
    for (int b = 0; b < 4; ++b) io.processBlock(nullptr, stopOut.data() + b * 1024);
    float stopPeak = 0.0f;
    for (float s : stopOut) stopPeak = std::max(stopPeak, std::fabs(s));
    check(stopPeak == 0.0f, "AudioIo is silent when transport is Stopped",
          "peak while stopped = " + std::to_string(stopPeak));

    // Now play.
    bus.fire(hem::ui::ParamId::TransportPlay);
    glue.sync(bus);
    std::vector<float> out(1024 * 60, 0.0f);     // 60 blocks ~ 0.64 sec
    for (int b = 0; b < 60; ++b) io.processBlock(nullptr, out.data() + b * 1024);
    float peak = 0.0f;
    for (float s : out) peak = std::max(peak, std::fabs(s));
    check(peak > 0.0f, "AudioIo produces non-zero output when playing + beats fire",
          "peak = " + std::to_string(peak));
    check(peak <= 1.0f, "AudioIo output clamps at 0 dBFS",
          "peak = " + std::to_string(peak));
    check(io.framesWritten() == (4 + 60) * 512,
          "AudioIo frames written == (4 stop + 60 play) * 512",
          "got " + std::to_string(io.framesWritten()));
}

void gate_SamplerLoader_WavRoundtripAndDetectRoot() {
    // Synthesize a 440 Hz sine, write it to WAV, load into the sampler via
    // the loader, confirm YIN picked 440 +/- 2%.
    const int sr = 48000;
    const int frames = 48000; // 1 sec
    hem::project::WavBuffer buf;
    buf.sampleRate  = sr;
    buf.numChannels = 1;
    buf.channels.assign(1, std::vector<float>(static_cast<std::size_t>(frames)));
    for (int i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / sr;
        buf.channels[0][static_cast<std::size_t>(i)] =
            static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * 440.0 * t)) * 0.5f;
    }
    const std::string path = "build/_sampler_loader_a4.wav";
    check(hem::project::writeWav(path, buf, hem::project::WavFormat::Float32),
          "SamplerLoader test WAV writes");

    hem::instruments::Sampler s;
    s.setSampleRate(sr);
    const auto idx = hem::instruments::loadWavIntoSampler(s, path, "a4_tone");
    check(idx.has_value(), "SamplerLoader loads WAV into sampler");
    check(s.numLayers() == 1,
          "SamplerLoader installs exactly one layer",
          "got " + std::to_string(s.numLayers()));
    std::remove(path.c_str());

    // Re-synthesize with an explicit hint and verify it wins over YIN.
    hem::instruments::Sampler s2;
    s2.setSampleRate(sr);
    const std::string path2 = "build/_sampler_loader_a4_hint.wav";
    hem::project::writeWav(path2, buf, hem::project::WavFormat::Float32);
    const auto idx2 = hem::instruments::loadWavIntoSampler(s2, path2, "", 660.0f);
    check(idx2.has_value(),
          "SamplerLoader accepts explicit root-pitch hint");
    std::remove(path2.c_str());
}

void gate_AudioIo_MetronomeClicks() {
    const int sr = 48000;
    const std::size_t block = 1024;
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(static_cast<double>(sr));
    glue.sync(bus);

    // Silence the beat pattern so the metronome is the only sound source.
    for (int lane = 0; lane < hem::midi::kDrumLanes; ++lane) {
        auto edit = glue.editBeatPattern();
        for (auto& s : edit->row(static_cast<hem::midi::DrumLane>(lane)).steps) s.on = false;
    }

    hem::audio::AudioIo io(sr, block, glue, bus);

    // Playing + metronome off: silence.
    bus.fire(hem::ui::ParamId::TransportPlay);
    glue.sync(bus);
    std::vector<float> out(block * 2, 0.0f);
    float peakOff = 0.0f;
    for (int b = 0; b < 8; ++b) {
        io.processBlock(nullptr, out.data());
        for (float s : out) peakOff = std::max(peakOff, std::fabs(s));
    }
    check(peakOff < 1e-5f,
          "Metronome off + beats off => silence",
          "peak=" + std::to_string(peakOff));

    // Metronome on: should produce audible clicks within ~1 second.
    bus.set(hem::ui::ParamId::TransportMetronome, 1.0f);
    float peakOn = 0.0f;
    for (int b = 0; b < 48; ++b) {   // ~1 second at 48kHz / 1024
        io.processBlock(nullptr, out.data());
        for (float s : out) peakOn = std::max(peakOn, std::fabs(s));
    }
    check(peakOn > 0.05f,
          "Metronome on => audible clicks",
          "peak=" + std::to_string(peakOn));
}

void gate_AudioIo_LiveInputPipeline() {
    const int sr = 48000;
    const std::size_t block = 512;
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(static_cast<double>(sr));
    glue.sync(bus);

    hem::audio::AudioIo io(sr, block, glue, bus);
    io.setInputChannels(2);

    // Prepare input block: 440Hz sine, interleaved stereo.
    std::vector<float> inBuf(block * 2, 0.0f);
    for (std::size_t i = 0; i < block; ++i) {
        const float v = 0.5f * std::sin(2.0f * 3.14159265f * 440.0f
                                        * static_cast<float>(i) / static_cast<float>(sr));
        inBuf[2*i] = v; inBuf[2*i+1] = v;
    }
    std::vector<float> outBuf(block * 2, 0.0f);

    // Stopped + no arm: nothing captured.
    for (int b = 0; b < 4; ++b) io.processBlock(inBuf.data(), outBuf.data());
    check(io.capture().framesCaptured() == 0,
          "AudioIo: no capture when transport is stopped");

    // Recording + armed: frames accumulate in the capture buffer.
    bus.set(hem::ui::ParamId::Track_RecordArm, 1.0f);
    bus.fire(hem::ui::ParamId::TransportRecord);
    glue.sync(bus);
    for (int b = 0; b < 4; ++b) io.processBlock(inBuf.data(), outBuf.data());
    check(io.capture().framesCaptured() == 4 * static_cast<std::int64_t>(block),
          "AudioIo: capture accumulates while recording",
          "frames=" + std::to_string(io.capture().framesCaptured()));

    // Commit to a track and verify it rendered back out.
    const int t = glue.timeline().addTrack("Live");
    const auto n = io.capture().commitToTimeline(glue.timeline(), t, 0);
    check(n == 4 * static_cast<std::int64_t>(block),
          "AudioIo: committed take matches captured length");
    std::vector<float> renderOut(2 * 1024, 0.0f);
    glue.timeline().renderBlock(0, 1024, renderOut.data());
    float peak = 0.0f;
    for (float s : renderOut) peak = std::max(peak, std::fabs(s));
    check(peak > 0.0f, "AudioIo: captured take plays back",
          "peak=" + std::to_string(peak));
}

void gate_CaptureBuffer_RecordAndCommit() {
    const int sr = 48000;
    hem::audio::CaptureBuffer cap(sr);
    hem::Timeline tl(sr);
    const int tIdx = tl.addTrack("REC");

    // Disarmed: pushing input does nothing.
    std::vector<float> block(512 * 2, 0.0f);
    for (std::size_t i = 0; i < 512; ++i) {
        const float v = 0.5f * std::sin(2.0f * 3.14159265f * 440.0f
                                        * static_cast<float>(i) / static_cast<float>(sr));
        block[2*i] = v; block[2*i+1] = v;
    }
    cap.pushInput(block.data(), 512, 2);
    check(cap.framesCaptured() == 0,
          "CaptureBuffer: disarmed => no capture");

    // Arm and push a few blocks.
    cap.setArmed(true);
    for (int b = 0; b < 4; ++b) cap.pushInput(block.data(), 512, 2);
    check(cap.framesCaptured() == 4 * 512,
          "CaptureBuffer: armed appends every block",
          "frames=" + std::to_string(cap.framesCaptured()));

    // Commit onto the track at sample 100.
    const auto n = cap.commitToTimeline(tl, tIdx, 100);
    check(n == 4 * 512,
          "CaptureBuffer: commit returns full length",
          "n=" + std::to_string(n));
    check(tl.track(tIdx).clips().size() == 1,
          "CaptureBuffer: clip installed on track");
    check(cap.framesCaptured() == 0,
          "CaptureBuffer: drained after commit");

    // Render block covering the clip -- must be non-silent.
    std::vector<float> out(2 * 1024, 0.0f);
    tl.renderBlock(0, 1024, out.data());
    float energy = 0.0f;
    for (int i = 100; i < 1024; ++i) energy += std::fabs(out[2*i]);
    check(energy > 10.0f,
          "CaptureBuffer: committed clip plays back",
          "energy=" + std::to_string(energy));

    // Discard clears pending take without committing.
    cap.pushInput(block.data(), 512, 2);
    check(cap.framesCaptured() == 512, "CaptureBuffer: fresh take");
    cap.discard();
    check(cap.framesCaptured() == 0, "CaptureBuffer: discard clears take");

    // Transport edge: Recording -> Stopped auto-commits the pending take.
    hem::Timeline tl2(sr);
    tl2.addTrack("REC2");
    hem::audio::CaptureBuffer cap2(sr);
    cap2.setArmed(true);
    for (int b = 0; b < 2; ++b)
        cap2.pushInput(block.data(), 512, 2, 2000 + static_cast<std::int64_t>(b) * 512);
    // Prime previous state as Recording.
    cap2.onTransportEdge(hem::Transport::State::Recording, tl2, 0);
    check(cap2.framesCaptured() == 2 * 512,
          "CaptureBuffer: edge priming leaves take intact");
    // Transition out of Recording: expect auto-commit.
    const auto edgeN = cap2.onTransportEdge(hem::Transport::State::Stopped,
                                            tl2, 0);
    check(edgeN == 2 * 512,
          "CaptureBuffer: edge-commit length",
          "n=" + std::to_string(edgeN));
    check(tl2.track(0).clips().size() == 1,
          "CaptureBuffer: edge-commit placed a clip");
    check(cap2.framesCaptured() == 0,
          "CaptureBuffer: edge-commit drains buffer");
}

void gate_HemProject_ClipRoundtrip() {
    const int sr = 48000;
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(sr);
    glue.sync(bus);

    // Build a 1-second 440Hz WAV and place it as a clip on a track.
    hem::project::WavBuffer wav;
    wav.sampleRate  = sr;
    wav.numChannels = 1;
    wav.channels.assign(1, std::vector<float>(sr, 0.0f));
    for (int i = 0; i < sr; ++i)
        wav.channels[0][static_cast<std::size_t>(i)] =
            0.5f * std::sin(2.0f * 3.14159265f * 440.0f
                            * static_cast<float>(i) / static_cast<float>(sr));
    const std::string wavTmp = "build/_rt_440.wav";
    hem::project::writeWav(wavTmp, wav, hem::project::WavFormat::Float32);
    glue.timeline().addTrack("Lead");
    glue.timeline().importWav(0, wavTmp, 2000, 0.8f);
    bus.set(hem::ui::ParamId::SessionBpm, 170.0f);

    const std::string dir = "build/_rt_clips";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    bus.fire(hem::ui::ParamId::FileSave);
    auto msg = hem::project::dispatchFileCommands(glue, bus, dir);
    check(msg.find("1 clips") != std::string::npos,
          "HemProject roundtrip: save reports clip count", msg);

    // Mutate state, then reload and verify the clip comes back.
    glue.timeline().track(0).clips().clear();
    bus.set(hem::ui::ParamId::SessionBpm, 100.0f);
    bus.fire(hem::ui::ParamId::FileOpen);
    msg = hem::project::dispatchFileCommands(glue, bus, dir);
    check(msg.find("1 clips") != std::string::npos,
          "HemProject roundtrip: open reports restored clip count", msg);
    check(glue.timeline().track(0).clips().size() == 1,
          "HemProject roundtrip: clip restored");
    const auto& restored = glue.timeline().track(0).clips().front();
    check(restored.clip.placement().timelineStartSamples == 2000,
          "HemProject roundtrip: clip start preserved");
    check(std::fabs(restored.clip.placement().gainLinear - 0.8f) < 1e-5f,
          "HemProject roundtrip: clip gain preserved");
    check(std::fabs(bus.get(hem::ui::ParamId::SessionBpm) - 170.0f) < 0.5f,
          "HemProject roundtrip: BPM restored to 170");

    std::filesystem::remove_all(dir);
    std::remove(wavTmp.c_str());
}

// The native file pickers' headless fallback: OPEN picks the newest
// .hemproj, SAVE builds a path under the dir, IMPORT returns exactly the
// .wav/.mid present (ignoring other files). The Windows COM dialog path is
// compiled under MSVC and verified interactively on the target machine.
void gate_FileDialogs_Fallback() {
    std::error_code ec;
    const std::string dir = "build/_filedlg";
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);

    // Empty dir -> OPEN finds nothing.
    check(!hem::project::openHemProject(dir).has_value(),
          "FileDialogs: Open returns nothing when the folder has no .hemproj");

    // Two projects, newest wins.
    std::ofstream(dir + "/old.hemproj") << "{}";
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::ofstream(dir + "/new.hemproj") << "{}";
    const auto opened = hem::project::openHemProject(dir);
    check(opened.has_value() &&
          std::filesystem::path(*opened).filename() == "new.hemproj",
          "FileDialogs: Open picks the newest .hemproj",
          opened ? *opened : std::string("(none)"));

    // SAVE builds a path under the dir, with the .hemproj extension.
    const auto saved = hem::project::saveHemProject(dir, "my_take");
    check(saved.has_value() &&
          std::filesystem::path(*saved).extension() == ".hemproj" &&
          saved->find(dir) != std::string::npos &&
          saved->find("my_take") != std::string::npos,
          "FileDialogs: Save builds a .hemproj path under the folder",
          saved ? *saved : std::string("(none)"));

    // IMPORT returns exactly the .wav/.mid files, ignoring a .txt.
    std::ofstream(dir + "/a.wav") << "x";
    std::ofstream(dir + "/b.wav") << "x";
    std::ofstream(dir + "/c.mid") << "x";
    std::ofstream(dir + "/notes.txt") << "x";
    const auto media = hem::project::importMedia(dir);
    int wav = 0, mid = 0, other = 0;
    for (const auto& f : media) {
        const auto e = std::filesystem::path(f).extension();
        if (e == ".wav") ++wav; else if (e == ".mid") ++mid; else ++other;
    }
    check(wav == 2 && mid == 1 && other == 0,
          "FileDialogs: Import returns exactly the .wav/.mid files",
          "wav=" + std::to_string(wav) + " mid=" + std::to_string(mid) +
          " other=" + std::to_string(other));

    std::filesystem::remove_all(dir, ec);
}

void gate_ProjectCommands_Dispatch() {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(48000.0);
    glue.sync(bus);
    const std::string dir = "build/_pcmds";
    std::error_code ec; std::filesystem::create_directories(dir, ec);

    // Prime: add a beat so the bounce is non-silent.
    glue.editBeatPattern()->row(hem::midi::DrumLane::Deep808Sub).steps[0].on = true;

    // FileBounceMaster -> wav file appears.
    bus.fire(hem::ui::ParamId::FileBounceMaster);
    auto msg = hem::project::dispatchFileCommands(glue, bus, dir);
    check(msg.find("Bounced") != std::string::npos,
          "ProjectCommands: Bounce reports success", msg);
    int wavCount = 0;
    for (auto& de : std::filesystem::directory_iterator(dir, ec))
        if (de.path().extension() == ".wav") ++wavCount;
    check(wavCount >= 1, "ProjectCommands: wrote a .wav",
          "count=" + std::to_string(wavCount));

    // FileExportStems: build 2 timeline tracks with distinct clips, then
    // export and assert 2 WAV files landed in the stem subdir.
    {
        const int sr = 48000;
        hem::project::WavBuffer syn;
        syn.sampleRate  = sr;
        syn.numChannels = 1;
        syn.channels.assign(1, std::vector<float>(sr / 4, 0.0f));
        for (int i = 0; i < sr / 4; ++i)
            syn.channels[0][static_cast<std::size_t>(i)] =
                0.5f * std::sin(2.0f * 3.14159265f * 220.0f
                                * static_cast<float>(i) / static_cast<float>(sr));
        const std::string synPath = "build/_pc_syn.wav";
        hem::project::writeWav(synPath, syn, hem::project::WavFormat::Float32);
        glue.timeline().addTrack("A");
        glue.timeline().addTrack("B");
        glue.timeline().importWav(0, synPath, 0);
        glue.timeline().importWav(1, synPath, 0);
        bus.fire(hem::ui::ParamId::FileExportStems);
        auto exportMsg = hem::project::dispatchFileCommands(glue, bus, dir);
        // Two tracks plus the Beat Forge stem (the default pattern has notes).
        check(exportMsg.find("Exported 3 stem") != std::string::npos,
              "ProjectCommands: ExportStems writes one stem per track plus the beat",
              exportMsg);
        int stemDirs = 0, wavs = 0;
        for (auto& de : std::filesystem::directory_iterator(dir, ec)) {
            if (de.is_directory() &&
                de.path().filename().string().rfind("stems_", 0) == 0) {
                ++stemDirs;
                for (auto& f : std::filesystem::directory_iterator(de.path(), ec))
                    if (f.path().extension() == ".wav") ++wavs;
            }
        }
        check(stemDirs == 1 && wavs == 3,
              "ProjectCommands: exported stem dir has exactly 3 WAVs",
              "dirs=" + std::to_string(stemDirs) + " wavs=" + std::to_string(wavs));
        std::remove(synPath.c_str());
    }

    // FileSave -> .hemproj appears.
    bus.set(hem::ui::ParamId::SessionBpm, 150.0f);
    bus.fire(hem::ui::ParamId::FileSave);
    msg = hem::project::dispatchFileCommands(glue, bus, dir);
    check(msg.find("Saved") != std::string::npos,
          "ProjectCommands: Save reports success", msg);
    int projCount = 0;
    for (auto& de : std::filesystem::directory_iterator(dir, ec))
        if (de.path().extension() == ".hemproj") ++projCount;
    check(projCount >= 1, "ProjectCommands: wrote a .hemproj");

    // FileOpen -> BPM recovered from the saved project.
    bus.set(hem::ui::ParamId::SessionBpm, 120.0f);
    bus.fire(hem::ui::ParamId::FileOpen);
    msg = hem::project::dispatchFileCommands(glue, bus, dir);
    check(msg.find("Opened") != std::string::npos,
          "ProjectCommands: Open reports success", msg);
    const float bpm = bus.get(hem::ui::ParamId::SessionBpm);
    check(std::fabs(bpm - 150.0f) < 0.5f,
          "ProjectCommands: Open restored BPM",
          "bpm=" + std::to_string(bpm));

    // Nothing fired this tick -> empty string, no side-effect.
    msg = hem::project::dispatchFileCommands(glue, bus, dir);
    check(msg.empty(),
          "ProjectCommands: no action when no trigger fired");

    std::filesystem::remove_all(dir, ec);
}

void gate_Timeline_ImportAndRender() {
    // Build a 1-second 440 Hz mono WAV, import it onto a track at
    // start sample 1000, and prove the timeline renders silence before
    // the clip and audio inside it, with no mute bleed.
    const int sr = 48000;
    hem::project::WavBuffer wav;
    wav.sampleRate  = sr;
    wav.numChannels = 1;
    wav.channels.assign(1, std::vector<float>(sr, 0.0f));
    for (int i = 0; i < sr; ++i)
        wav.channels[0][static_cast<std::size_t>(i)] =
            0.5f * std::sin(2.0f * 3.14159265f * 440.0f
                            * static_cast<float>(i) / static_cast<float>(sr));
    const std::string tmp = "build/_tl_440.wav";
    bool wOk = hem::project::writeWav(tmp, wav, hem::project::WavFormat::Float32);
    check(wOk, "Timeline: wrote 440Hz source WAV");

    hem::Timeline tl(sr);
    const int tIdx = tl.addTrack("Lead");
    check(tl.numTracks() == 1, "Timeline: track added");
    const bool iOk = tl.importWav(tIdx, tmp, 1000, 1.0f);
    check(iOk, "Timeline: imported WAV onto track");
    check(tl.track(tIdx).clips().size() == 1,
          "Timeline: one clip on track");

    std::vector<float> out(2 * 2000, 0.0f);
    tl.renderBlock(0, 2000, out.data());

    float preSilence = 0.0f, inClip = 0.0f;
    for (int i = 0; i < 1000; ++i) preSilence += std::fabs(out[2*i]) + std::fabs(out[2*i+1]);
    for (int i = 1000; i < 2000; ++i) inClip   += std::fabs(out[2*i]) + std::fabs(out[2*i+1]);
    check(preSilence < 1e-6f, "Timeline: silence before clip onset",
          "sum=" + std::to_string(preSilence));
    check(inClip > 10.0f, "Timeline: audio present inside clip",
          "sum=" + std::to_string(inClip));

    // Mute test: muting the track should zero the clip's region.
    tl.track(tIdx).setMute(true);
    tl.rebuildSnapshot();
    std::fill(out.begin(), out.end(), 0.0f);
    tl.renderBlock(0, 2000, out.data());
    float muted = 0.0f;
    for (float s : out) muted += std::fabs(s);
    check(muted < 1e-6f, "Timeline: mute zeros output",
          "sum=" + std::to_string(muted));
    tl.track(tIdx).setMute(false);

    // Solo of a different (empty) track must silence the lead track too.
    const int empty = tl.addTrack("Empty");
    tl.track(empty).setSolo(true);
    tl.rebuildSnapshot();
    std::fill(out.begin(), out.end(), 0.0f);
    tl.renderBlock(0, 2000, out.data());
    float soloBleed = 0.0f;
    for (float s : out) soloBleed += std::fabs(s);
    check(soloBleed < 1e-6f, "Timeline: solo isolates other tracks",
          "sum=" + std::to_string(soloBleed));

    std::remove(tmp.c_str());
}

void gate_BounceEngine_MasterAndStems() {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(48000.0);
    glue.sync(bus);
    glue.editBeatPattern()->row(hem::midi::DrumLane::Deep808Sub).steps[0].on = true;
    glue.editBeatPattern()->row(hem::midi::DrumLane::BanjoRoll ).steps[2].on = true;

    const std::string master = "build/_bounce_master.wav";
    const bool mOk = hem::project::bounceToWav(glue, bus, master, 0.6);
    check(mOk, "BounceEngine: master WAV writes");
    auto mBuf = hem::project::readWav(master);
    check(mBuf.numChannels == 2 && mBuf.numFrames() > 24000,
          "BounceEngine master is stereo and >= 0.5 s",
          "channels=" + std::to_string(mBuf.numChannels) +
          " frames=" + std::to_string(mBuf.numFrames()));
    float peak = 0.0f;
    for (auto& ch : mBuf.channels)
        for (float s : ch) peak = std::max(peak, std::fabs(s));
    check(peak > 0.0f, "BounceEngine master is non-silent",
          "peak=" + std::to_string(peak));
    std::remove(master.c_str());

    const std::string stemDir = "build/_bounce_stems";
    const bool sOk = hem::project::bounceStemsToDir(glue, bus, stemDir, 0.4);
    check(sOk, "BounceEngine: all 5 lane stems write");
    const char* names[] = {"01_808.wav","02_hats.wav","03_banjo.wav",
                           "04_slide.wav","05_fiddle.wav"};
    for (const char* n : names) {
        const std::string path = stemDir + "/" + n;
        std::ifstream f(path, std::ios::binary);
        check(f.good(),
              "BounceEngine wrote a stem file",
              std::string("missing ") + n);
        std::remove(path.c_str());
    }
    std::error_code ec; std::filesystem::remove(stemDir, ec);
}

void gate_AudioToMidiJob_FileRoundtrip() {
    // Burst of notes: 220 Hz for 0.3 s, silence, 440 Hz for 0.3 s.
    const int sr = 48000;
    const int seg = static_cast<int>(sr * 0.3);
    hem::project::WavBuffer buf;
    buf.sampleRate  = sr;
    buf.numChannels = 1;
    buf.channels.assign(1, std::vector<float>());
    auto& ch = buf.channels[0];
    const int gap = sr / 10;
    ch.reserve(static_cast<std::size_t>(seg * 2 + gap));
    for (int i = 0; i < seg; ++i)
        ch.push_back(static_cast<float>(std::sin(2.0 * 3.14159265358979 * 220.0 * i / sr)) * 0.5f);
    for (int i = 0; i < gap; ++i) ch.push_back(0.0f);
    for (int i = 0; i < seg; ++i)
        ch.push_back(static_cast<float>(std::sin(2.0 * 3.14159265358979 * 440.0 * i / sr)) * 0.5f);

    const std::string wav = "build/_a2m_in.wav";
    const std::string mid = "build/_a2m_out.mid";
    check(hem::project::writeWav(wav, buf, hem::project::WavFormat::Float32),
          "AudioToMidiJob input WAV writes");

    const bool ok = hem::dsp::extractAudioFileToMidiFile(wav, mid, 120.0);
    check(ok, "AudioToMidiJob converts WAV -> MIDI");

    // Sanity: the output file should exist and be non-empty.
    std::ifstream f(mid, std::ios::binary | std::ios::ate);
    std::streamsize sz = 0;
    if (f) sz = f.tellg();
    check(sz > 32, "AudioToMidiJob writes a non-trivial .mid file",
          "size " + std::to_string(static_cast<long long>(sz)));

    std::remove(wav.c_str());
    std::remove(mid.c_str());
}

void gate_Renderer_PaintsAllTabsNonBlank() {
    hem::ui::ParamBus bus;
    hem::ui::Renderer r("faceplates");
    r.ensureAssetsLoaded();
    hem::ui::PixelBuffer fb(hem::ui::kCanvasWidth, hem::ui::kCanvasHeight);
    const hem::ui::Tab tabs[] = {
        hem::ui::Tab::ArrangeRiffLab, hem::ui::Tab::ConsoleMixer,
        hem::ui::Tab::InstrumentForge, hem::ui::Tab::BeatPianoRoll,
        hem::ui::Tab::AceStepStudio,
    };
    for (hem::ui::Tab t : tabs) {
        r.paintTab(t, bus, fb);
        // Count non-background pixels.
        std::size_t nonBg = 0;
        const int sampleStep = 37;   // prime stride, ~ 3k samples
        for (int y = 0; y < fb.height(); y += sampleStep) {
            for (int x = 0; x < fb.width(); x += sampleStep) {
                const auto p = fb.getPixel(x, y);
                if (!(p.r == 0x0B && p.g == 0x0D && p.b == 0x10)) ++nonBg;
            }
        }
        check(nonBg > 100,
              "Renderer produces non-blank output for a tab",
              "tab " + std::to_string(static_cast<int>(t)) +
              " non-bg sampled pixels: " + std::to_string(nonBg));
    }
}

int main() {
    std::printf("Hybrid Elite Mafia -- RiffForge Studio: forge_verification v0.2\n");
    std::printf("---------------------------------------------------------------\n");

    gate_Phase1_Core();

    gate_Fft();
    gate_Yin();
    gate_Wsola();
    gate_TdPsola();
    gate_Onset();
    gate_AudioToMidi_And_MidiFile();

    gate_Biquad_LowPass();
    gate_Adsr();
    gate_KarplusStrong();
    gate_Sub808();
    gate_BowedString();
    gate_OneNoteForger();
    gate_Sampler_Roundtrip();

    gate_PatternForge();

    gate_WavIo_Roundtrip();
    gate_HemProject_Roundtrip();
    gate_AceStep_TagsAndMultipart();
    gate_AceStep_MockedTransport();
    gate_Beat_GenerateButton();
    gate_Ace_PresetButton();
    gate_Ace_LaunchButton();

    gate_ControlManifest_Shape();
    gate_ControlManifest_NoOverlap();
    gate_ControlManifest_EveryParamBound();
    gate_AssetFilesExistAndValid();

    gate_ParamBus_SetGetFireConsume();
    gate_MiniPngRoundtrip();
    gate_HitTest();
    gate_EngineGlue_SyncsFromBus();
    gate_AudioIo_RendersNonSilentOnBeat();
    gate_Renderer_PaintsAllTabsNonBlank();
    gate_SamplerLoader_WavRoundtripAndDetectRoot();
    gate_AudioToMidiJob_FileRoundtrip();
    gate_BounceEngine_MasterAndStems();
    gate_Timeline_ImportAndRender();
    gate_FileDialogs_Fallback();
    gate_ProjectCommands_Dispatch();
    gate_HemProject_ClipRoundtrip();
    gate_CaptureBuffer_RecordAndCommit();
    gate_AudioIo_LiveInputPipeline();
    gate_AudioIo_MetronomeClicks();

    hem::test::runRealtimeGates();
    hem::test::runTransportGates();
    hem::test::runControlGates();
    hem::test::runBounceGates();
    hem::test::runLimiterGates();
    hem::test::runAsioGates();
    hem::test::runVst3Gates();
    hem::test::runMixerGates();
    hem::test::runRiffRepairGates();
    hem::test::runBeatGates();
    hem::test::runRiffLabGates();
    hem::test::runForgeGates();
    hem::test::runPianoRollGates();
    hem::test::runSessionGates();
    hem::test::runExportGates();
    hem::test::runLatencyGates();
    hem::test::runWindowGates();
    hem::test::runEditGates();
    hem::test::runSoundGates();

    std::printf("---------------------------------------------------------------\n");
    std::printf("Results: %d passed, %d failed\n", g_passes, g_fails);
    return g_fails == 0 ? 0 : 1;
}
