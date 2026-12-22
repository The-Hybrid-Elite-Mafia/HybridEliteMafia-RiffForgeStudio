#include "ui/EngineGlue.hpp"

#include "core/DbHelpers.hpp"
#include "dsp/Resampler.hpp"

#include <cstdio>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <memory>

namespace hem::ui {

namespace {
// Snap a MIDI note to the nearest degree of the D natural-minor scale
// (D E F G A Bb C). Stays in the closest octave to the original note.
int quantizeToDMinor(int note) noexcept {
    static constexpr int pcs[7] = {2, 4, 5, 7, 9, 10, 0};  // relative to C
    const int pc = ((note % 12) + 12) % 12;
    int best = pc, bestDist = 99;
    for (int k : pcs) {
        int d = std::abs(pc - k);
        d = std::min(d, 12 - d);
        if (d < bestDist) { bestDist = d; best = k; }
    }
    const int cand = note - pc + best;
    int result = cand;
    for (int c : {cand - 12, cand, cand + 12})
        if (std::abs(c - note) < std::abs(result - note)) result = c;
    return result;
}
} // namespace

EngineGlue::EngineGlue(double sampleRate)
    : sr_(sampleRate),
      timeline_(static_cast<int>(sampleRate)) {
    transport_.setSampleRate(sampleRate);
    sampler_.setSampleRate(sampleRate);
    karplus_.setSampleRate(sampleRate);
    bowed_.setSampleRate(sampleRate);
    sub808_.setSampleRate(sampleRate);
    hiHat_.setSampleRate(sampleRate);
    slidePerc_.setSampleRate(sampleRate);
    kbSynth_.setSampleRate(sampleRate);
    forgedPlayer_.setSampleRate(sampleRate);
    rollSynth_.setSampleRate(sampleRate);
    rollForged_.setSampleRate(sampleRate);
    forge_.setSampleRate(static_cast<int>(sampleRate));
    for (auto& g : laneGain_)  g.store(1.0f, std::memory_order_relaxed);
    for (auto& p : lanePitch_) p.store(1.0f, std::memory_order_relaxed);
    setBeatPattern(hem::midi::generateCountryTrapPattern());

    std::string err;
    masterInserts_.setProcessSetup({sampleRate, 512, false}, err);
    for (auto& ch : channelInserts_)
        ch.setProcessSetup({sampleRate, 512, false}, err);
}

void EngineGlue::setPianoRoll(std::vector<hem::midi::Note> notes) {
    roll_.notes() = std::move(notes);
    rollDirty_ = true;
}

void EngineGlue::publishPianoRoll() {
    auto snap = std::make_unique<hem::midi::RollSnapshot>(hem::midi::renderRoll(roll_.notes(), rollSettings_));
    rollLoopTicks_ = snap->loopTicks;
    rollCell_.publish(std::move(snap));
    rollDirty_ = false;
}

void EngineGlue::silencePianoRoll() {
    roll_.notes().clear();
    publishPianoRoll();
}

void EngineGlue::publishBeatPattern() {
    beatCell_.publish(std::make_unique<const hem::midi::BeatPattern>(beatPattern_));
}

void EngineGlue::setBeatPattern(const hem::midi::BeatPattern& p) {
    beatPattern_ = p;
    ++patternVersion_;          // the next sync() shows it on the pads
    publishBeatPattern();
}

EngineGlue::StripParams EngineGlue::strip(int s) const noexcept {
    StripParams p;
    if (s < 0 || s >= kMixerStrips) return p;
    const auto& a = strips_[static_cast<std::size_t>(s)];
    p.gain  = a.gain.load(std::memory_order_relaxed);
    p.pan   = a.pan.load(std::memory_order_relaxed);
    p.mute  = a.mute.load(std::memory_order_relaxed);
    p.solo  = a.solo.load(std::memory_order_relaxed);
    p.phase = a.phase.load(std::memory_order_relaxed);
    p.eqHf  = a.eqHf.load(std::memory_order_relaxed);
    p.eqHmf = a.eqHmf.load(std::memory_order_relaxed);
    p.eqLmf = a.eqLmf.load(std::memory_order_relaxed);
    p.eqLf  = a.eqLf.load(std::memory_order_relaxed);
    p.auxA  = a.auxA.load(std::memory_order_relaxed);
    p.auxB  = a.auxB.load(std::memory_order_relaxed);
    // The channel of a track that was just deleted (see SongHistory).
    if (s < kMixerChannels)
        if (const int c = closing_[static_cast<std::size_t>(s)].load(std::memory_order_relaxed); c != 0) {
            p.solo = false;
            p.mute = p.mute || c == static_cast<int>(Closing::Silent);
        }
    return p;
}

void EngineGlue::setChannelClosing(int channel, Closing c) noexcept {
    closing_[static_cast<std::size_t>(channel)].store(static_cast<int>(c), std::memory_order_relaxed);
}

void EngineGlue::publishRows(ParamBus& bus) const {
    std::array<int, kMixerChannels> order{};
    timeline_.channelOrder(order);
    // With more than 32 tracks a row can wait a moment for a channel of the
    // mixer; until then it shows one that nobody else shows.
    for (int row = 0; row < kMixerChannels; ++row) {
        int& ch = order[static_cast<std::size_t>(row)];
        for (int c = 0; ch >= kMixerChannels && c < kMixerChannels; ++c)
            if (std::find(order.begin(), order.end(), c) == order.end()) ch = c;
        bus.setRowChannel(row, ch);
    }
}

EngineGlue::AudioParams EngineGlue::audioSnapshot() const noexcept {
    AudioParams p;
    p.masterGain       = masterGain_.load(std::memory_order_relaxed);
    p.stereoWidth      = stereoWidth_.load(std::memory_order_relaxed);
    p.masterPolarity   = masterPolarity_.load(std::memory_order_relaxed);
    p.monitorGain      = monitorGain_.load(std::memory_order_relaxed);
    p.physTension      = physTension_.load(std::memory_order_relaxed);
    p.physBodyRes      = physBodyRes_.load(std::memory_order_relaxed);
    p.physSubWeight    = physSubWeight_.load(std::memory_order_relaxed);
    p.physHarmDrive    = physHarmDrive_.load(std::memory_order_relaxed);
    return p;
}

void EngineGlue::pullParams(const ParamBus& bus) noexcept {
    masterGain_.store(hem::faderGain(bus.get(ParamId::Track_MasterFader)),
                      std::memory_order_relaxed);
    stereoWidth_.store(bus.get(ParamId::Master_StereoWidth), std::memory_order_relaxed);
    masterPolarity_.store(bus.get(ParamId::Master_Polarity) >= 0.5f, std::memory_order_relaxed);
    // Monitor level only ever attenuates (it sits after the limiter):
    // full turn = unity, square-law taper.
    {
        const float m = std::clamp(bus.get(ParamId::Master_MonitorLevel), 0.0f, 1.0f);
        monitorGain_.store(m * m, std::memory_order_relaxed);
    }

    for (int s = 0; s < kMixerStrips; ++s) {
        auto& a = strips_[static_cast<std::size_t>(s)];
        const float fader = hem::faderGain(bus.get(mixerParam(s, MixerField::Fader)));
        const float trim  = hem::dbToLinear(bus.get(mixerParam(s, MixerField::Gain)));
        a.gain.store(fader * trim, std::memory_order_relaxed);
        a.pan.store(std::clamp(bus.get(mixerParam(s, MixerField::Pan)), -1.0f, 1.0f),
                    std::memory_order_relaxed);
        a.mute.store(bus.get(mixerParam(s, MixerField::Mute))  >= 0.5f, std::memory_order_relaxed);
        a.solo.store(bus.get(mixerParam(s, MixerField::Solo))  >= 0.5f, std::memory_order_relaxed);
        a.phase.store(bus.get(mixerParam(s, MixerField::Phase)) >= 0.5f, std::memory_order_relaxed);
        a.eqHf.store(bus.get(mixerParam(s, MixerField::EqHf)),  std::memory_order_relaxed);
        a.eqHmf.store(bus.get(mixerParam(s, MixerField::EqHmf)), std::memory_order_relaxed);
        a.eqLmf.store(bus.get(mixerParam(s, MixerField::EqLmf)), std::memory_order_relaxed);
        a.eqLf.store(bus.get(mixerParam(s, MixerField::EqLf)),  std::memory_order_relaxed);
        a.auxA.store(std::clamp(bus.get(mixerParam(s, MixerField::AuxA)), 0.0f, 1.0f),
                     std::memory_order_relaxed);
        a.auxB.store(std::clamp(bus.get(mixerParam(s, MixerField::AuxB)), 0.0f, 1.0f),
                     std::memory_order_relaxed);
    }

    physTension_.store(bus.get(ParamId::Phys_StringTension), std::memory_order_relaxed);
    physBodyRes_.store(bus.get(ParamId::Phys_BodyResonance), std::memory_order_relaxed);
    physSubWeight_.store(bus.get(ParamId::Phys_SubWeight), std::memory_order_relaxed);
    physHarmDrive_.store(bus.get(ParamId::Phys_HarmonicDrive), std::memory_order_relaxed);
    physPick_.store(bus.get(ParamId::Phys_PickPosition), std::memory_order_relaxed);
    physPitchEnv_.store(bus.get(ParamId::Phys_PitchEnvelope), std::memory_order_relaxed);
    physExciter_.store(bus.get(ParamId::Phys_ExciterType), std::memory_order_relaxed);
    physFretBuzz_.store(bus.get(ParamId::Phys_FretBuzz), std::memory_order_relaxed);
    physSubSat_.store(bus.get(ParamId::Phys_SubSaturation), std::memory_order_relaxed);
    physGlide_.store(bus.get(ParamId::Phys_GlideTime), std::memory_order_relaxed);
    physWoodDamp_.store(bus.get(ParamId::Phys_WoodDamping), std::memory_order_relaxed);
    physMode_.store(static_cast<int>(std::lround(bus.get(ParamId::Phys_Mode))),
                    std::memory_order_relaxed);
    physStringRing_.store(bus.get(ParamId::Song_OldStrings) >= 0.5f
                              ? 0.0f : hem::dsp::ringSecondsOf(bus.get(ParamId::Phys_StringRing)),
                          std::memory_order_relaxed);
    physSubRing_.store(bus.get(ParamId::Song_Old808) >= 0.5f
                           ? 0.0f : hem::dsp::ringSecondsOf(bus.get(ParamId::Phys_SubLength)),
                       std::memory_order_relaxed);
    oldPan_.store(bus.get(ParamId::Song_OldPanLaw) >= 0.5f, std::memory_order_relaxed);
    kbBend_.store(std::clamp(bus.get(ParamId::Keyboard_Pitch), -1.0f, 1.0f),
                  std::memory_order_relaxed);
    kbMod_.store(std::clamp(bus.get(ParamId::Keyboard_Modulation), 0.0f, 1.0f),
                 std::memory_order_relaxed);
}

hem::dsp::ForgeParams EngineGlue::forgeParams() const noexcept {
    hem::dsp::ForgeParams p;
    p.stringTension = physTension_.load(std::memory_order_relaxed);
    p.pickPosition  = physPick_.load(std::memory_order_relaxed);
    p.bodyResonance = physBodyRes_.load(std::memory_order_relaxed);
    p.subWeight     = physSubWeight_.load(std::memory_order_relaxed);
    p.harmonicDrive = physHarmDrive_.load(std::memory_order_relaxed);
    p.pitchEnvelope = physPitchEnv_.load(std::memory_order_relaxed);
    p.exciterType   = physExciter_.load(std::memory_order_relaxed);
    p.fretBuzz      = physFretBuzz_.load(std::memory_order_relaxed);
    p.subSaturation = physSubSat_.load(std::memory_order_relaxed);
    p.glideTime     = physGlide_.load(std::memory_order_relaxed);
    p.woodDamping   = physWoodDamp_.load(std::memory_order_relaxed);
    p.mode          = std::clamp(physMode_.load(std::memory_order_relaxed), 0, 2);
    p.pitchBend     = kbBend_.load(std::memory_order_relaxed);
    p.modWheel      = kbMod_.load(std::memory_order_relaxed);
    p.stringRing    = physStringRing_.load(std::memory_order_relaxed);
    p.subRing       = physSubRing_.load(std::memory_order_relaxed);
    return p;
}

void EngineGlue::applyPendingNotes() noexcept {
    kbSynth_.setParams(forgeParams());

    // Forged instrument: hold a pin on the published patch for as long as
    // voices may read it; a new patch stops the old voices first.
    {
        auto p = forgeCell_.pin();
        if (p.get() != forgePin_.get()) {
            forgedPlayer_.setPatch(p.get());
            rollForged_.setPatch(p.get());
            forgePin_ = std::move(p);
        }
    }
    rollSynth_.setParams(forgeParams());
    hem::instruments::ForgedSettings fs;
    fs.attack        = fAtk_.load(std::memory_order_relaxed);
    fs.decay         = fDec_.load(std::memory_order_relaxed);
    fs.sustain       = fSus_.load(std::memory_order_relaxed);
    fs.release       = fRel_.load(std::memory_order_relaxed);
    fs.velocityTrack = fVelTrack_.load(std::memory_order_relaxed);
    fs.roundRobin    = fRoundRobin_.load(std::memory_order_relaxed);
    fs.poly          = fPoly_.load(std::memory_order_relaxed);
    forgedPlayer_.setSettings(fs);
    rollForged_.setSettings(fs);

    // Phys_Mode 3 = the keyboard plays the forged instrument. Switching
    // instruments lets go of every note on the one left behind.
    const int route = (physMode_.load(std::memory_order_relaxed) == 3) ? 1 : 0;
    if (route != kbRoute_.load(std::memory_order_relaxed)) {
        if (route == 1) { kbSynth_.allNotesOff(); rollSynth_.allNotesOff(); }
        else            { forgedPlayer_.allNotesOff(); rollForged_.allNotesOff(); }
        kbRoute_.store(route, std::memory_order_relaxed);
    }
    hem::dsp::NoteEventQueue::Event e;
    while (noteQ_.pop(e)) {
        if (route == 1) {
            if (e.on) forgedPlayer_.noteOn(e.note, e.velocity);
            else      forgedPlayer_.noteOff(e.note);
        } else {
            if (e.on) kbSynth_.noteOn(e.note, e.velocity);
            else      kbSynth_.noteOff(e.note);
        }
    }
}

void EngineGlue::pushForgeInput(const float* in, std::size_t frames, int channels) noexcept {
    if (!in || frames == 0 || !forgeListening_.load(std::memory_order_relaxed)) return;
    const int ch = std::max(1, channels);
    float mono[256];
    std::size_t done = 0;
    while (done < frames) {
        const std::size_t n = std::min<std::size_t>(256, frames - done);
        for (std::size_t i = 0; i < n; ++i) {
            float acc = 0.0f;
            for (int c = 0; c < ch; ++c) acc += in[(done + i) * static_cast<std::size_t>(ch) + static_cast<std::size_t>(c)];
            mono[i] = acc / static_cast<float>(ch);
        }
        forgeRing_.push(mono, n);
        done += n;
    }
}

std::vector<float> EngineGlue::trackOneMono() const {
    if (timeline_.numTracks() == 0) return {};
    for (const auto& cot : timeline_.track(0).clips()) {
        const auto& src = cot.source;
        if (!src || src->frames() == 0 || src->channels.empty()) continue;
        // What the clip plays: its trimmed region of the source.
        const auto& pl = cot.clip.placement();
        const std::int64_t off = std::clamp<std::int64_t>(pl.sourceOffsetSamples, 0, src->frames());
        const std::int64_t len = std::clamp<std::int64_t>(pl.lengthSamples > 0 ? pl.lengthSamples : src->frames(),
                                                          0, src->frames() - off);
        std::vector<float> mono(static_cast<std::size_t>(len), 0.0f);
        const int ch = std::max(1, src->numChannels);
        for (int c = 0; c < ch && c < static_cast<int>(src->channels.size()); ++c) {
            const auto& d = src->channels[static_cast<std::size_t>(c)];
            for (std::int64_t i = 0; i < len; ++i)
                mono[static_cast<std::size_t>(i)] += d[static_cast<std::size_t>(off + i)];
        }
        const float inv = 1.0f / static_cast<float>(ch);
        for (auto& v : mono) v *= inv;
        return mono;
    }
    return {};
}

hem::instruments::ForgeBench::BuildSettings EngineGlue::forgeBuildSettings(const ParamBus& bus) const {
    hem::instruments::ForgeBench::BuildSettings b;
    b.autoTrim      = bus.get(ParamId::OneNote_AutoTrim) >= 0.5f;
    b.loopCrossfade = bus.get(ParamId::OneNote_LoopCrossfade) >= 0.5f;
    b.formantShift  = std::clamp(bus.get(ParamId::OneNote_FormantShift), -12.0f, 12.0f);
    return b;
}

void EngineGlue::settleForge(const ParamBus& bus) {
    forge_.settle(forgeBuildSettings(bus), forgeCell_);
}

const char* EngineGlue::defaultAceLyrics() noexcept {
    return "[Intro - Solo Banjo Riff]\n\n[Verse 1]\n\n[Hook / Chorus]\n\n[Verse 2]\n\n[Outro]\n";
}

std::vector<float> EngineGlue::toSessionRate(std::vector<float> mono, int fileRate) const {
    if (fileRate <= 0 || static_cast<double>(fileRate) == sr_) return mono;
    std::vector<std::vector<float>> ch{std::move(mono)};
    ch = hem::dsp::resampleChannels(std::move(ch), fileRate, static_cast<int>(sr_));
    return std::move(ch[0]);
}

void EngineGlue::restoreForgeLayer(int slot, std::vector<float> mono, int fileRate, std::string name) {
    if (slot < 0 || slot > 3 || mono.empty()) return;
    forge_.setLayer(slot, toSessionRate(std::move(mono), fileRate));
    forgeLayerNames_[static_cast<std::size_t>(slot)] = std::move(name);
}

void EngineGlue::loadForgeLayer(int slot, std::vector<float> mono, int fileRate, std::string name) {
    if (slot < 0 || slot > 3 || mono.empty()) return;
    mono = toSessionRate(std::move(mono), fileRate);
    const double secs = static_cast<double>(mono.size()) / sr_;
    forge_.setLayer(slot, std::move(mono));
    forgeLayerNames_[static_cast<std::size_t>(slot)] = name;
    forgeUseNext_ = true;
    char buf[160];
    std::snprintf(buf, sizeof buf, "[FORGE] Layer %d: %s (%.1f s). Building...", slot + 1, name.c_str(), secs);
    status_ = buf;
}

void EngineGlue::resetForge() {
    forgeLayerNames_ = {};
    forgeUseNext_ = false;
    forgeKnobShadowSet_ = false;   // knobs set by NEW / OPEN are not knob moves
    forge_.clear();
    forgeListening_.store(false, std::memory_order_relaxed);
    forgeCell_.publish(std::make_unique<const hem::instruments::ForgedPatch>());
}

void EngineGlue::syncForge(ParamBus& bus) {
    auto useForge = [&] {
        bus.set(ParamId::Phys_Mode, 3.0f);
        physMode_.store(3, std::memory_order_relaxed);
    };
    // A layer loaded from a file (loadForgeLayer) puts the keys on it too.
    if (forgeUseNext_) { forgeUseNext_ = false; useForge(); }
    // Layer buttons: load what track 1 plays into that slot. (In the app
    // window the LAYER buttons open a file picker first; this is what a
    // press does with no window -- tests -- or when the picker is skipped.)
    const ParamId layerBtn[4] = {ParamId::OneNote_Layer1, ParamId::OneNote_Layer2,
                                 ParamId::OneNote_Layer3, ParamId::OneNote_Layer4};
    for (int i = 0; i < 4; ++i) {
        if (!bus.consume(layerBtn[i])) continue;
        auto mono = trackOneMono();
        if (mono.empty()) {
            status_ = "[FORGE] Layer " + std::to_string(i + 1) + ": no audio on track 1 to load.";
            continue;
        }
        const double secs = static_cast<double>(mono.size()) / sr_;
        forge_.setLayer(i, std::move(mono));
        forgeLayerNames_[static_cast<std::size_t>(i)] = "track 1";
        useForge();
        char buf[96];
        std::snprintf(buf, sizeof buf, "[FORGE] Layer %d loaded from track 1 (%.1f s). Building...", i + 1, secs);
        status_ = buf;
    }

    // REC INPUT: listen for one note played into the sound card.
    const bool rec = bus.get(ParamId::OneNote_RecordInput) >= 0.5f;
    if (rec && !prevRecInput_) {
        float junk[512];
        while (forgeRing_.pop(junk, 512) > 0) {}
        forge_.startCapture();
        forgeListening_.store(true, std::memory_order_relaxed);
        status_ = "[FORGE] Listening: play ONE note into your sound card.";
    }
    std::vector<float> note;
    bool gotNote = false;
    if (rec) {
        gotNote = forge_.pump(forgeRing_, note);
    } else if (prevRecInput_) {
        forge_.pump(forgeRing_, note);           // collect the tail
        gotNote = forge_.finishCapture(note);
        if (!gotNote) status_ = "[FORGE] REC stopped: no note was heard.";
    }
    if (gotNote) {
        const int slot = forge_.nextSlot();
        const double secs = static_cast<double>(note.size()) / sr_;
        forge_.setLayer(slot, std::move(note));
        forgeLayerNames_[static_cast<std::size_t>(slot)] = "recorded note";
        forgeListening_.store(false, std::memory_order_relaxed);
        bus.set(ParamId::OneNote_RecordInput, 0.0f);   // the button lets go by itself
        useForge();
        char buf[96];
        std::snprintf(buf, sizeof buf, "[FORGE] Captured a %.1f s note into layer %d. Building...", secs, slot + 1);
        status_ = buf;
    }
    if (!(bus.get(ParamId::OneNote_RecordInput) >= 0.5f))
        forgeListening_.store(false, std::memory_order_relaxed);
    prevRecInput_ = bus.get(ParamId::OneNote_RecordInput) >= 0.5f;

    // Playing knobs (live) -> atomics for the audio thread.
    const float k[8] = {bus.get(ParamId::OneNote_Attack), bus.get(ParamId::OneNote_Decay),
                        bus.get(ParamId::OneNote_Sustain), bus.get(ParamId::OneNote_Release),
                        bus.get(ParamId::OneNote_FormantShift), bus.get(ParamId::OneNote_VelocityTrack),
                        bus.get(ParamId::OneNote_RoundRobin), bus.get(ParamId::OneNote_MonoPoly)};
    fAtk_.store(std::clamp(k[0], 0.0f, 2.0f), std::memory_order_relaxed);
    fDec_.store(std::clamp(k[1], 0.0f, 2.0f), std::memory_order_relaxed);
    fSus_.store(std::clamp(k[2], 0.0f, 1.0f), std::memory_order_relaxed);
    fRel_.store(std::clamp(k[3], 0.0f, 4.0f), std::memory_order_relaxed);
    fVelTrack_.store(std::clamp(k[5], 0.0f, 1.0f), std::memory_order_relaxed);
    fRoundRobin_.store(std::clamp(static_cast<int>(std::lround(k[6])), 1, 4), std::memory_order_relaxed);
    fPoly_.store(k[7] >= 0.5f, std::memory_order_relaxed);
    // Moving a forger knob while an instrument is loaded puts it on the keys.
    if (forgeKnobShadowSet_ && forge_.layerCount() > 0) {
        for (std::size_t i = 0; i < 8; ++i)
            if (k[i] != forgeKnobShadow_[i]) { useForge(); break; }
    }
    for (std::size_t i = 0; i < 8; ++i) forgeKnobShadow_[i] = k[i];
    forgeKnobShadowSet_ = true;

    if (std::string st = forge_.update(forgeBuildSettings(bus), forgeCell_); !st.empty())
        status_ = std::move(st);
}

void EngineGlue::copyProjectStateFrom(const EngineGlue& other) {
    timeline_.assignTracksFrom(other.timeline_);
    setBeatPattern(other.beatPattern_);
    roll_.notes() = other.roll_.notes();
    rollSettings_ = other.rollSettings_;
    publishPianoRoll();

    // The forged instrument as it plays now, with its playing knobs.
    forgeCell_.publish(std::make_unique<const hem::instruments::ForgedPatch>(*other.forgeCell_.pin()));
    fAtk_.store(other.fAtk_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    fDec_.store(other.fDec_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    fSus_.store(other.fSus_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    fRel_.store(other.fRel_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    fVelTrack_.store(other.fVelTrack_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    fRoundRobin_.store(other.fRoundRobin_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    fPoly_.store(other.fPoly_.load(std::memory_order_relaxed), std::memory_order_relaxed);

    for (int s = 0; s < kMixerStrips; ++s) {
        const StripParams p = other.strip(s);
        auto& a = strips_[static_cast<std::size_t>(s)];
        a.gain.store(p.gain, std::memory_order_relaxed);
        a.pan.store(p.pan, std::memory_order_relaxed);
        a.mute.store(p.mute, std::memory_order_relaxed);
        a.solo.store(p.solo, std::memory_order_relaxed);
        a.phase.store(p.phase, std::memory_order_relaxed);
        a.eqHf.store(p.eqHf, std::memory_order_relaxed);
        a.eqHmf.store(p.eqHmf, std::memory_order_relaxed);
        a.eqLmf.store(p.eqLmf, std::memory_order_relaxed);
        a.eqLf.store(p.eqLf, std::memory_order_relaxed);
        a.auxA.store(p.auxA, std::memory_order_relaxed);
        a.auxB.store(p.auxB, std::memory_order_relaxed);
    }

    const AudioParams p = other.audioSnapshot();
    masterGain_.store(p.masterGain, std::memory_order_relaxed);
    stereoWidth_.store(p.stereoWidth, std::memory_order_relaxed);
    masterPolarity_.store(p.masterPolarity, std::memory_order_relaxed);
    monitorGain_.store(p.monitorGain, std::memory_order_relaxed);
    physTension_.store(p.physTension, std::memory_order_relaxed);
    physBodyRes_.store(p.physBodyRes, std::memory_order_relaxed);
    physSubWeight_.store(p.physSubWeight, std::memory_order_relaxed);
    physHarmDrive_.store(p.physHarmDrive, std::memory_order_relaxed);
    physStringRing_.store(other.physStringRing_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physSubRing_.store(other.physSubRing_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    oldPan_.store(other.oldPan_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physPick_.store(other.physPick_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physPitchEnv_.store(other.physPitchEnv_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physExciter_.store(other.physExciter_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physFretBuzz_.store(other.physFretBuzz_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physSubSat_.store(other.physSubSat_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physGlide_.store(other.physGlide_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physWoodDamp_.store(other.physWoodDamp_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    physMode_.store(other.physMode_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    kbBend_.store(other.kbBend_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    kbMod_.store(other.kbMod_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    for (int l = 0; l < kBeatLanes; ++l) {
        const auto i = static_cast<std::size_t>(l);
        laneGain_[i].store(other.laneGain_[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
        lanePitch_[i].store(other.lanePitch_[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    patternLength_.store(other.patternLength_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    stepScale_.store(other.stepScale_.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

std::vector<std::string> EngineGlue::copyInsertsFrom(const EngineGlue& other) {
    std::vector<std::string> problems;
    const auto copyRack = [&](hem::vst::InsertChain& to, const hem::vst::InsertChain& from,
                              const std::string& where) {
        if (from.occupiedCount() == 0) return;
        std::string err;
        to.setProcessSetup({sr_, 512, true}, err);   // tell the plugins this is a bounce
        for (const auto& p : to.copyPluginsFrom(from))
            problems.push_back((p.missing ? "WITHOUT " : "CHECK the settings of ") + p.plugin + " (" +
                               where + ", slot " + std::to_string(p.slot + 1) + "): " + p.reason);
    };
    for (int row = 0; row < timeline_.numTracks(); ++row) {
        const int ch = timeline_.track(row).channel();
        if (ch >= kMixerChannels || timeline_.track(row).mute() || strip(ch).mute) continue;
        const auto i = static_cast<std::size_t>(ch);
        copyRack(channelInserts_[i], other.channelInserts_[i], "track " + std::to_string(row + 1));
    }
    copyRack(masterInserts_, other.masterInserts_, "master");
    return problems;
}

EngineGlue::BeatControls EngineGlue::beatControls() const noexcept {
    BeatControls c;
    for (int l = 0; l < kBeatLanes; ++l) {
        const auto i = static_cast<std::size_t>(l);
        c.laneGain[i]  = laneGain_[i].load(std::memory_order_relaxed);
        c.lanePitch[i] = lanePitch_[i].load(std::memory_order_relaxed);
    }
    c.patternLength = patternLength_.load(std::memory_order_relaxed);
    c.stepScale     = stepScale_.load(std::memory_order_relaxed);
    return c;
}

void EngineGlue::writePatternToBus(ParamBus& bus) {
    for (int l = 0; l < kBeatLanes; ++l) {
        const auto& row = beatPattern_.row(static_cast<hem::midi::DrumLane>(l));
        for (int st = 0; st < kBeatSteps; ++st) {
            const bool on = row.steps[static_cast<std::size_t>(st)].on;
            bus.set(beatStepParam(l, st), on ? 1.0f : 0.0f);
            padShadow_[static_cast<std::size_t>(l * kBeatSteps + st)] = on;
        }
        bus.set(beatRowParam(l, BeatRowField::Mute), row.muted ? 1.0f : 0.0f);
        bus.set(beatRowParam(l, BeatRowField::Solo), row.solo  ? 1.0f : 0.0f);
        muteShadow_[static_cast<std::size_t>(l)] = row.muted;
        soloShadow_[static_cast<std::size_t>(l)] = row.solo;
    }
}

void EngineGlue::syncBeat(ParamBus& bus) {
    // Row volume (0..1, default 0.8 = the lane's normal level) and pitch
    // (semitones), Pattern Length and Step Resolution.
    for (int l = 0; l < kBeatLanes; ++l) {
        const auto i = static_cast<std::size_t>(l);
        const float vol  = std::clamp(bus.get(beatRowParam(l, BeatRowField::Volume)), 0.0f, 1.0f);
        const float semi = std::clamp(bus.get(beatRowParam(l, BeatRowField::Pitch)), -12.0f, 12.0f);
        laneGain_[i].store(vol / 0.8f, std::memory_order_relaxed);
        lanePitch_[i].store(std::exp2(semi / 12.0f), std::memory_order_relaxed);
    }
    const int len = static_cast<int>(std::lround(bus.get(ParamId::Beat_PatternLength)));
    patternLength_.store(std::clamp(len / 8 * 8, 8, kBeatSteps), std::memory_order_relaxed);
    const int res = static_cast<int>(std::lround(bus.get(ParamId::Beat_StepResolution)));
    stepScale_.store(res <= 0 ? 2.0f : (res >= 2 ? 0.5f : 1.0f), std::memory_order_relaxed);

    // A new pattern (generator, NEW, OPEN) shows on the pads.
    if (syncedVersion_ != patternVersion_) {
        writePatternToBus(bus);
        syncedVersion_ = patternVersion_;
        return;
    }
    // Otherwise any pad or row button that differs from what we last
    // showed was clicked: apply it to the playing pattern.
    bool changed = false;
    for (int l = 0; l < kBeatLanes; ++l) {
        auto& row = beatPattern_.row(static_cast<hem::midi::DrumLane>(l));
        for (int st = 0; st < kBeatSteps; ++st) {
            const auto k  = static_cast<std::size_t>(l * kBeatSteps + st);
            const bool on = bus.get(beatStepParam(l, st)) >= 0.5f;
            if (on != padShadow_[k]) {
                row.steps[static_cast<std::size_t>(st)].on = on;
                padShadow_[k] = on;
                changed = true;
            }
        }
        const auto i = static_cast<std::size_t>(l);
        const bool mute = bus.get(beatRowParam(l, BeatRowField::Mute)) >= 0.5f;
        const bool solo = bus.get(beatRowParam(l, BeatRowField::Solo)) >= 0.5f;
        if (mute != muteShadow_[i]) { row.muted = mute; muteShadow_[i] = mute; changed = true; }
        if (solo != soloShadow_[i]) { row.solo  = solo; soloShadow_[i] = solo; changed = true; }
    }
    if (changed) publishBeatPattern();
}

void EngineGlue::setStripSolo(int s, bool on) noexcept {
    if (s >= 0 && s < kMixerStrips)
        strips_[static_cast<std::size_t>(s)].solo.store(on, std::memory_order_relaxed);
}

double EngineGlue::tapTempo(double nowSeconds) noexcept {
    if (lastTapSec_ >= 0.0) {
        const double dt = nowSeconds - lastTapSec_;
        if (dt > 0.0 && dt <= kTapResetSeconds) {
            const int idx = tapCount_ % static_cast<int>(tapIntervals_.size());
            tapIntervals_[static_cast<std::size_t>(idx)] = dt;
            ++tapCount_;
        } else {
            tapCount_ = 0;   // too long a gap: start a fresh series
        }
    }
    lastTapSec_ = nowSeconds;
    const int n = std::min(tapCount_, static_cast<int>(tapIntervals_.size()));
    if (n <= 0) return 0.0;
    double sum = 0.0;
    for (int i = 0; i < n; ++i) sum += tapIntervals_[static_cast<std::size_t>(i)];
    const double mean = sum / n;
    if (mean <= 0.0) return 0.0;
    return std::clamp(60.0 / mean, 30.0, 300.0);
}

hem::dsp::RiffRepairParams EngineGlue::riffParams(const ParamBus& bus) noexcept {
    hem::dsp::RiffRepairParams p;
    p.transientSensitivity  = bus.get(ParamId::RiffRepair_TransientSensitivity);
    p.quantizeStrength      = bus.get(ParamId::RiffRepair_WsolaQuantize);
    p.swing                 = bus.get(ParamId::RiffRepair_WsolaSwing);
    p.speed                 = bus.get(ParamId::RiffRepair_WsolaSpeed);
    p.tuneSemitones         = bus.get(ParamId::RiffRepair_TdPsolaTune);
    p.keyScaleSnapAmount    = bus.get(ParamId::RiffRepair_KeyScaleSnap);
    p.pitchCorrectionAmount = bus.get(ParamId::RiffRepair_PitchCorrectionAmount);
    p.fineTuneCents         = bus.get(ParamId::RiffRepair_FineTune);
    p.formantLock           = std::clamp(bus.get(ParamId::RiffRepair_TdPsolaFormantLock), 0.0f, 1.0f);
    p.key                   = static_cast<int>(std::lround(bus.get(ParamId::SessionKey)));
    return p;
}

void EngineGlue::settleRiffLab(ParamBus& bus) {
    history_.capture(*this, bus);
    riffLab_.settle(timeline_, riffParams(bus), static_cast<double>(bus.get(ParamId::SessionBpm)));
    history_.absorb(*this, bus);
}

void EngineGlue::sync(ParamBus& bus) {
    history_.update(*this, bus);
    transport_.setBpm(bus.get(ParamId::SessionBpm));
    if (bus.consume(ParamId::TransportPlay))
        transport_.setState(hem::Transport::State::Playing);
    if (bus.consume(ParamId::TransportStop)) {
        // STOP rewinds to the top; PAUSE holds the playhead where it is.
        transport_.setState(hem::Transport::State::Stopped);
        transport_.setPositionSamples(0);
    }
    if (bus.consume(ParamId::TransportPause))
        transport_.setState(hem::Transport::State::Paused);
    if (bus.consume(ParamId::TransportRecord))
        transport_.setState(hem::Transport::State::Recording);

    // Tap tempo: each press sets the BPM from the recent tap spacing.
    if (bus.consume(ParamId::TransportTapTempo)) {
        const double nowSec = std::chrono::duration<double>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const double bpm = tapTempo(pressedAt_ >= 0.0 ? pressedAt_ : nowSec);
        if (bpm > 0.0) {
            bus.set(ParamId::SessionBpm, static_cast<float>(bpm));
            transport_.setBpm(bpm);
        }
    }

    // Loop: the toggle enables wrapping over the current song region (the
    // timeline's end, or four bars when the timeline is empty).
    const bool loopOn = bus.get(ParamId::TransportLoop) >= 0.5f;
    transport_.setLoopEnabled(loopOn);
    if (loopOn) {
        std::int64_t end = timeline_.endSamples();
        if (end <= 0) {
            const double bpm = std::max(30.0, static_cast<double>(bus.get(ParamId::SessionBpm)));
            end = static_cast<std::int64_t>(sr_ * (60.0 / bpm) * 16.0);  // 4 bars of 4/4
        }
        transport_.setLoopRegion(0, end);
    }

    // A song from before 0.1.4 opens with its old strings and 808, which have
    // no length to set. Turning STRING RING or 808 LENGTH brings in the new one.
    struct Old { ParamId mark, knob; const char* said; };
    static constexpr Old kOld[] = {
        {ParamId::Song_OldStrings, ParamId::Phys_StringRing,
         "[FORGE] This older song now plays the new strings. Open it again to go back."},
        {ParamId::Song_Old808, ParamId::Phys_SubLength,
         "[FORGE] This older song now plays the new 808. Open it again to go back."},
    };
    for (const auto& o : kOld)
        if (bus.get(o.mark) >= 0.5f && bus.get(o.knob) != paramSpec(o.knob).def) {
            bus.set(o.mark, 0.0f);
            status_ = o.said;
        }
    pullParams(bus);

    // The ten style-tag chips, each paired with the tag text it emits.
    struct T { ParamId p; const char* tag; };
    static const T kChips[] = {
        {ParamId::Ace_TagCountryTrap,     "country trap crossover"},
        {ParamId::Ace_TagDeeringBanjo,    "Deering electric banjo"},
        {ParamId::Ace_TagSlideGuitar,     "acoustic slide guitar"},
        {ParamId::Ace_TagFiddle,          "fiddle"},
        {ParamId::Ace_TagSub808,          "deep 808 sub bass"},
        {ParamId::Ace_TagTrapHats,        "crisp trap hi-hats"},
        {ParamId::Ace_TagNoSnare,         "no snare"},
        {ParamId::Ace_TagNoPiano,         "no piano"},
        {ParamId::Ace_TagMaleLeadVocal,   "clean dry close-mic male lead vocal"},
        {ParamId::Ace_TagNoBackingVocals, "no backing vocals"},
    };

    // Presets act on the persistent chip + extra-tag state FIRST, so the
    // rebuild below reflects them and the next sync() does not wipe them.
    auto setChips = [&](std::initializer_list<bool> on) {
        std::size_t i = 0;
        for (bool v : on) { bus.set(kChips[i].p, v ? 1.0f : 0.0f); ++i; }
    };
    if (bus.consume(ParamId::Ace_PresetCountryTrap)) {
        setChips({true, true, true, true, true, true, true, true, true, true});
        aceExtraTags_.clear();
    }
    if (bus.consume(ParamId::Ace_PresetInstrumentalOnly)) {
        // All instrument tags on, both vocal chips off, plus the two
        // instrumental-only tags that have no chip of their own.
        setChips({true, true, true, true, true, true, true, true, false, false});
        aceExtraTags_ = {"instrumental", "no vocals"};
    }
    if (bus.consume(ParamId::Ace_ClearTags)) {
        setChips({false, false, false, false, false, false, false, false, false, false});
        aceExtraTags_.clear();
    }

    // Rebuild the live TagSet from the chips, then union the preset-only tags.
    aceTags_.clear();
    for (const auto& t : kChips)
        if (bus.get(t.p) >= 0.5f) aceTags_.addTag(t.tag);
    for (const auto& t : aceExtraTags_) aceTags_.addTag(t);

    // Beat Forge: the one-click Country-Trap generator makes a fresh
    // country-trap variation each press (advancing the re-roll seed).
    if (bus.consume(ParamId::Beat_GenerateCountryTrap)) {
        beatGenSeed_ = beatGenSeed_ * 1664525u + 1013904223u;  // LCG step
        setBeatPattern(hem::midi::generateCountryTrapPattern(beatGenSeed_));
    }

    syncBeat(bus);

    // Piano roll: performance controls; republish when they or the notes change.
    {
        hem::midi::RollSettings rs;
        rs.quantize    = bus.get(ParamId::Piano_Quantize);
        rs.strum       = bus.get(ParamId::Piano_Strum);
        rs.humanize    = bus.get(ParamId::Piano_Humanize);
        rs.swing       = bus.get(ParamId::Piano_Swing);
        rs.useVelocity = bus.get(ParamId::Piano_Velocity) >= 0.5f;
        rs.arpeggiate  = bus.get(ParamId::Piano_Arpeggiator) >= 0.5f;
        if (rollDirty_ || !(rs == rollSettings_)) {
            rollSettings_ = rs;
            publishPianoRoll();
        }
    }
    syncForge(bus);
    syncKeyboard(bus);

    if (history_.dragging()) return;   // the riff may be what is being dragged
    if (std::string s = riffLab_.update(timeline_, riffParams(bus),
                                        static_cast<double>(bus.get(ParamId::SessionBpm)));
        !s.empty())
        status_ = std::move(s);
    history_.absorb(*this, bus);       // a re-rendered riff is not an edit
}

void EngineGlue::syncKeyboard(ParamBus& bus) {
    // Octave buttons are momentary: each press shifts the whole keyboard.
    if (bus.consume(ParamId::Keyboard_OctaveMinus))
        octaveShift_ = std::max(-3, octaveShift_ - 1);
    if (bus.consume(ParamId::Keyboard_OctavePlus))
        octaveShift_ = std::min( 3, octaveShift_ + 1);

    const bool  chord     = bus.get(ParamId::Keyboard_ChordMode) >= 0.5f;
    const bool  scaleLock = bus.get(ParamId::Keyboard_ScaleLock) >= 0.5f;
    // Key velocity is fixed; the mod wheel is live vibrato (forgeParams).
    const float velocity  = 0.55f;

    auto emit = [&](int base, bool on) {
        const float v = on ? velocity : 0.0f;
        auto push1 = [&](int note) {
            note = std::clamp(note, 0, 127);
            noteQ_.push({static_cast<std::int16_t>(note), v, on});
        };
        push1(base);
        if (chord) {
            // Stacked minor triad; snapped back to the scale when locked.
            int third = base + 3, fifth = base + 7;
            if (scaleLock) { third = quantizeToDMinor(third); fifth = quantizeToDMinor(fifth); }
            push1(third);
            push1(fifth);
        }
    };

    for (int note = kKeyboardLowNote; note <= kKeyboardHighNote; ++note) {
        const bool down = bus.get(keyboardKeyParam(note)) >= 0.5f;
        bool& was = kbHeld_[static_cast<std::size_t>(note)];
        if (down == was) continue;
        was = down;
        int base = std::clamp(note + 12 * octaveShift_, 0, 127);
        if (scaleLock) base = quantizeToDMinor(base);
        emit(base, down);
    }
}

} // namespace hem::ui
