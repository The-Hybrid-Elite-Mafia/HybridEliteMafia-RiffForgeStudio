#pragma once

#include "core/SnapshotCell.hpp"
#include <array>
#include <atomic>
#include "ui/ArrangeEditor.hpp"
#include "ui/ParamBus.hpp"
#include "ui/SongHistory.hpp"
#include "daw/Timeline.hpp"
#include "daw/RiffLab.hpp"
#include "dsp/RiffRepair.hpp"
#include "daw/Transport.hpp"
#include "midi/PatternForge.hpp"
#include "instruments/OneNoteForger.hpp"
#include "instruments/Sampler.hpp"
#include "instruments/ForgeBench.hpp"
#include "instruments/ForgedPlayer.hpp"
#include "core/RingBuffer.hpp"
#include "dsp/PhysicalModels.hpp"
#include "dsp/KeyboardSynth.hpp"
#include "ai/AceStepTags.hpp"
#include "ai/AceJobs.hpp"
#include "vst/InsertChain.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace hem::ui {

// Owns the engine instances and keeps them in sync with the ParamBus.
//
// Threading contract:
//  - The UI thread calls sync() each frame and makes every edit (timeline,
//    beat pattern, tags).
//  - The audio thread reads only through audioSnapshot(), beatSnapshot(),
//    timeline().renderBlock()/acquireSnapshot() and transport(); none of
//    those lock or allocate. It alone drives the synth voices returned by
//    karplus()/bowed()/sub808()/sampler().
//  - An offline render never borrows a live EngineGlue's voices: it
//    builds its own EngineGlue and calls copyProjectStateFrom().
class EngineGlue {
public:
    using BeatPin = SnapshotCell<hem::midi::BeatPattern>::Pin;

    explicit EngineGlue(double sampleRate);
    EngineGlue(const EngineGlue&)            = delete;
    EngineGlue& operator=(const EngineGlue&) = delete;

    double sampleRate() const noexcept { return sr_; }

    // UI thread, once per frame: consume transport and ACE triggers and
    // pull every continuous parameter.
    void sync(ParamBus& bus);

    // Pull continuous parameters only; consumes no trigger.
    void pullParams(const ParamBus& bus) noexcept;

    // Copy the project content (timeline tracks, beat pattern, piano roll,
    // forged instrument, mixer and synth parameters) from `other`. Voices
    // and transport stay untouched, so a fresh EngineGlue renders the same
    // project from silence at 0. Plugins are copied by copyInsertsFrom().
    // Must run on the thread that edits `other`.
    void copyProjectStateFrom(const EngineGlue& other);

    // Offline renders: open fresh copies of `other`'s insert plugins (master
    // rack and every track that can be heard here; muted tracks are skipped,
    // so call it after muting). Returns what could not be copied, in plain
    // words. Must run on the thread that edits `other`.
    std::vector<std::string> copyInsertsFrom(const EngineGlue& other);

    hem::Transport&              transport()       noexcept { return transport_; }
    const hem::Transport&        transport() const noexcept { return transport_; }
    hem::instruments::Sampler&   sampler()         noexcept { return sampler_; }
    hem::dsp::KarplusStrong&     karplus()         noexcept { return karplus_; }
    hem::dsp::BowedString&       bowed()           noexcept { return bowed_; }
    hem::dsp::Sub808&            sub808()          noexcept { return sub808_; }
    // Beat Forge lanes 02 TRAP HI-HATS and 04 SLIDE GTR PERC.
    hem::dsp::HiHat&             hiHat()           noexcept { return hiHat_; }
    hem::dsp::KarplusStrong&     slidePerc()       noexcept { return slidePerc_; }
    // Instrument Forge keyboard synth. The UI thread pushes key presses via
    // sync(); the audio thread calls applyPendingNotes() once per block to
    // drain them and refresh the knob values, then process() per sample.
    hem::dsp::KeyboardSynth&     keyboardSynth()   noexcept { return kbSynth_; }
    // 1-Note Forger instrument. Phys_Mode 3 (set when a forger layer is
    // loaded or a forger knob is moved; any physical-model mode button
    // switches back) routes the keyboard here instead of kbSynth_.
    hem::instruments::ForgedPlayer& forgedPlayer() noexcept { return forgedPlayer_; }
    hem::instruments::ForgeBench&   forgeBench()   noexcept { return forge_; }
    // Wait for a running forger rebuild and publish it (tests / tools).
    void settleForge(const ParamBus& bus);
    // Forget the forged instrument (NEW and OPEN).
    void resetForge();
    // Audio thread: feed the sound-card input to the forger's REC INPUT
    // (only while it is listening). Allocation-free.
    void pushForgeInput(const float* interleaved, std::size_t frames, int channels) noexcept;
    // Mono mix of track 1's first clip (what it plays), or empty.
    std::vector<float> trackOneMono() const;
    // Put a sound into forger layer `slot` (0..3): `mono` at `fileRate` Hz
    // (resampled to the session rate here), `name` shown on the LAYER
    // button. Switches the keys to the forged instrument. UI thread.
    void loadForgeLayer(int slot, std::vector<float> mono, int fileRate, std::string name);
    // Put a saved layer back (OPEN). Unlike loadForgeLayer() the keys stay
    // on the instrument the project was saved with.
    void restoreForgeLayer(int slot, std::vector<float> mono, int fileRate, std::string name);
    // What each forger layer holds ("" = empty), for the LAYER buttons.
    const std::array<std::string, 4>& forgeLayerNames() const noexcept { return forgeLayerNames_; }
    void applyPendingNotes() noexcept;
    hem::dsp::ForgeParams forgeParams() const noexcept;

    // A song saved before 0.1.4: its tracks keep the pan law they were mixed
    // with (centre 3 dB down).
    bool oldPanLaw() const noexcept { return oldPan_.load(std::memory_order_relaxed); }
    hem::ai::TagSet&             aceTags()         noexcept { return aceTags_; }
    // The ACE-Step lyric script as typed in the LYRIC SCRIPT EDITOR:
    // bracketed section lines ("[Verse 1]") with the words under them.
    // Sent as the lyrics= field on LAUNCH. UI thread.
    std::string&                 aceLyrics()       noexcept { return aceLyrics_; }
    const std::string&           aceLyrics() const noexcept { return aceLyrics_; }
    static const char*           defaultAceLyrics() noexcept;
    // ACE-Step Studio background jobs (song + stems). UI thread.
    hem::ai::AceJobs&            aceJobs()         noexcept { return aceJobs_; }

    // Peak levels for the faceplate meters. The audio thread raises them
    // (post-fader per mixer strip, master after the limiter); the UI takes
    // and clears them each frame. Lock-free; one writer, one reader.
    struct LevelMeters {
        std::array<std::atomic<float>, kMixerStrips> strip{};
        std::atomic<float> masterL{0.0f}, masterR{0.0f};
        static void raise(std::atomic<float>& a, float v) noexcept {
            if (v > a.load(std::memory_order_relaxed)) a.store(v, std::memory_order_relaxed);
        }
        static float take(std::atomic<float>& a) noexcept { return a.exchange(0.0f, std::memory_order_relaxed); }
    };
    LevelMeters&                 meters()          noexcept { return meters_; }
    // Master-bus VST3 insert rack (6 slots): HEM Twin Bus, HEM Step EQ
    // 5500, third-party effects. Edited on the UI thread; the audio thread
    // runs it through masterInserts().process(). An offline bounce never
    // borrows these plugin instances (they are not safe to run from two
    // threads): it opens its own copies, see copyInsertsFrom().
    hem::vst::InsertChain&       masterInserts()   noexcept { return masterInserts_; }
    // Per-channel VST3 insert rack (6 slots each) for mixer channels
    // 0..kMixerChannels-1 -- the Track Inspector's 6 slots edit the
    // selected channel's chain, the Console Mixer strips the per-strip
    // chain; both are the same object. The audio thread runs each in the
    // per-channel mixer path. UI-thread edited, like masterInserts().
    hem::vst::InsertChain&       channelInserts(int ch) noexcept {
        const int c = (ch < 0) ? 0 : (ch >= kMixerChannels ? kMixerChannels - 1 : ch);
        return channelInserts_[static_cast<std::size_t>(c)];
    }
    hem::Timeline&               timeline()        noexcept { return timeline_; }
    const hem::Timeline&         timeline()  const noexcept { return timeline_; }

    // Riff Lab: the Surgical Riff Repair knobs re-render track 1's riff in
    // the background (see daw/RiffLab.hpp). sync() drives it.
    hem::RiffLab&                riffLab()         noexcept { return riffLab_; }
    // The Riff Lab knob values as repair settings (session key included).
    static hem::dsp::RiffRepairParams riffParams(const ParamBus& bus) noexcept;
    // Wait for a running Riff Lab render and install it (tests / tools).
    void settleRiffLab(ParamBus& bus);

    // A status line from the last sync() worth showing, or "" (clears it).
    std::string takeStatus() { std::string s; s.swap(status_); return s; }

    // Beat pattern. Read it on the UI thread through beatPattern(); change
    // it only through editBeatPattern() or setBeatPattern(), which publish
    // the result for the audio thread.
    const hem::midi::BeatPattern& beatPattern() const noexcept { return beatPattern_; }

    class BeatEdit {
    public:
        explicit BeatEdit(EngineGlue& g) noexcept : g_(g) {}
        BeatEdit(const BeatEdit&)            = delete;
        BeatEdit& operator=(const BeatEdit&) = delete;
        ~BeatEdit() { g_.publishBeatPattern(); }
        hem::midi::BeatPattern& operator*()  noexcept { return g_.beatPattern_; }
        hem::midi::BeatPattern* operator->() noexcept { return &g_.beatPattern_; }
    private:
        EngineGlue& g_;
    };
    BeatEdit editBeatPattern() noexcept { return BeatEdit(*this); }
    void     setBeatPattern(const hem::midi::BeatPattern& p);

    // Audio thread: pin the published beat pattern for one block.
    BeatPin beatSnapshot() const noexcept { return beatCell_.pin(); }

    // ---- Piano roll (Tab 4) ------------------------------------------------
    // The notes (UI thread). Change them only through setPianoRoll() or
    // editPianoRoll() + pianoRollChanged(), which publish for playback.
    const std::vector<hem::midi::Note>& pianoRoll() const noexcept { return roll_.notes(); }
    std::vector<hem::midi::Note>&       editPianoRoll() noexcept { return roll_.notes(); }
    void pianoRollChanged() noexcept { rollDirty_ = true; }
    void setPianoRoll(std::vector<hem::midi::Note> notes);
    // Offline renders: take every note out of the roll, effective at once
    // (setPianoRoll() waits for the next sync()).
    void silencePianoRoll();
    // What playback plays (performance controls applied). Audio thread.
    SnapshotCell<hem::midi::RollSnapshot>::Pin rollSnapshot() const noexcept { return rollCell_.pin(); }
    // UI thread: the snapshot last published (for drawing the loop length).
    std::int32_t rollLoopTicks() const noexcept { return rollLoopTicks_; }
    // The roll's own instrument voices (the Instrument Forge sound, apart
    // from the live keys so neither steals the other's notes). Audio thread.
    hem::dsp::KeyboardSynth&        rollSynth()  noexcept { return rollSynth_; }
    hem::instruments::ForgedPlayer& rollForged() noexcept { return rollForged_; }
    bool rollUsesForged() const noexcept { return kbRoute_.load(std::memory_order_relaxed) == 1; }

    // Beat Forge settings the audio thread reads once per block.
    struct BeatControls {
        std::array<float, kBeatLanes> laneGain{};      // row volume, 1.0 = default level
        std::array<float, kBeatLanes> lanePitch{};     // pitch ratio, 1.0 = no shift
        int   patternLength = 32;                      // 8 / 16 / 24 / 32 steps
        float stepScale     = 1.0f;                    // 2 = 1/8, 1 = 1/16, 0.5 = 1/32
    };
    BeatControls beatControls() const noexcept;

    // One mixer strip, ready to apply: `gain` is linear and already
    // includes the fader taper and the input trim.
    struct StripParams {
        float gain  = 1.0f;
        float pan   = 0.0f;
        bool  mute  = false;
        bool  solo  = false;
        bool  phase = false;
        float eqHf  = 0.0f;   // dB, 4-band parametric EQ
        float eqHmf = 0.0f;
        float eqLmf = 0.0f;
        float eqLf  = 0.0f;
        float auxA  = 0.0f;   // Send A (reverb) level 0..1
        float auxB  = 0.0f;   // Send B (delay)  level 0..1
    };
    // ---- Song editing (UI thread) ------------------------------------------
    // Undo, redo and deleting tracks.
    SongHistory&       history()       noexcept { return history_; }
    const SongHistory& history() const noexcept { return history_; }
    // The picked clip or track, and what the mouse does to clips.
    ArrangeEditor&       arrange()       noexcept { return arrange_; }
    const ArrangeEditor& arrange() const noexcept { return arrange_; }
    // Tell the controls which mixer channel each track row plays through.
    void publishRows(ParamBus& bus) const;
    // A deleted track's channel. Leaving: its solo no longer counts. Silent:
    // muted, so its plugins can be taken out.
    enum class Closing : int { No = 0, Leaving, Silent };
    void setChannelClosing(int channel, Closing c) noexcept;
    // Frames the audio thread has rendered.
    std::uint64_t framesRendered() const noexcept { return framesRendered_.load(std::memory_order_acquire); }
    void noteFramesRendered(std::size_t n) noexcept { framesRendered_.fetch_add(n, std::memory_order_release); }

    // Audio thread: strip 0..kMixerStrips-1 (see ControlManifest.hpp).
    StripParams strip(int s) const noexcept;
    // Offline renders: override one strip's solo after pullParams().
    void setStripSolo(int s, bool on) noexcept;

    // Per-block parameters for the audio thread. Gains are linear.
    struct AudioParams {
        float masterGain       = 1.0f;
        float stereoWidth      = 1.0f;
        bool  masterPolarity   = false;
        float monitorGain      = 1.0f;   // live output only, never bounced
        float physTension      = 0.5f;
        float physBodyRes      = 0.5f;
        float physSubWeight    = 0.7f;
        float physHarmDrive    = 0.3f;
    };
    AudioParams audioSnapshot() const noexcept;

private:
    LevelMeters meters_;
    void publishBeatPattern();
    void publishPianoRoll();
    std::vector<float> toSessionRate(std::vector<float> mono, int fileRate) const;
    void syncKeyboard(ParamBus& bus);
    void syncBeat(ParamBus& bus);
    void syncForge(ParamBus& bus);
    hem::instruments::ForgeBench::BuildSettings forgeBuildSettings(const ParamBus& bus) const;
    void writePatternToBus(ParamBus& bus);

    double                       sr_;
    hem::Transport               transport_;
    hem::midi::BeatPattern       beatPattern_;
    SnapshotCell<hem::midi::BeatPattern> beatCell_;
    hem::instruments::Sampler    sampler_;
    hem::dsp::KarplusStrong      karplus_;
    hem::dsp::BowedString        bowed_;
    hem::dsp::Sub808             sub808_;
    hem::dsp::HiHat              hiHat_;
    hem::dsp::KarplusStrong      slidePerc_;
    hem::ai::TagSet              aceTags_;
    hem::ai::AceJobs             aceJobs_;
    std::string                  aceLyrics_ = defaultAceLyrics();
    std::array<std::string, 4>   forgeLayerNames_{};
    bool                         forgeUseNext_ = false;
    // Tags set by a preset that have no on-screen chip (e.g. the
    // Instrumental-Only preset's "instrumental"/"no vocals"). The per-tick
    // tag rebuild unions these with the chip-driven tags so a preset is not
    // wiped on the next sync().
    std::vector<std::string>     aceExtraTags_;
    // Beat Forge "Generate Country-Trap" re-roll seed: each press advances it
    // so the one-click generator makes a fresh country-trap variation rather
    // than regenerating the identical default pattern.
    std::uint32_t                beatGenSeed_ = 0xC0FFEEu;
    // Pads and row buttons mirror the pattern both ways. setBeatPattern()
    // bumps patternVersion_; the next sync() writes the pattern onto the
    // pads. Otherwise a pad whose value differs from padShadow_ was clicked
    // and edits the pattern. (UI thread only.)
    std::uint64_t                patternVersion_ = 0;
    std::uint64_t                syncedVersion_  = ~std::uint64_t{0};
    std::array<bool, kBeatLanes * kBeatSteps> padShadow_{};
    std::array<bool, kBeatLanes>  muteShadow_{};
    std::array<bool, kBeatLanes>  soloShadow_{};
    std::array<std::atomic<float>, kBeatLanes> laneGain_{};
    std::array<std::atomic<float>, kBeatLanes> lanePitch_{};
    std::atomic<int>             patternLength_{32};
    std::atomic<float>           stepScale_{1.0f};
    hem::Timeline                timeline_;
    hem::midi::PianoRoll                    roll_;
    hem::midi::RollSettings                 rollSettings_{};
    bool                                    rollDirty_ = true;
    std::int32_t                            rollLoopTicks_ = 3840;
    SnapshotCell<hem::midi::RollSnapshot>   rollCell_;
    hem::dsp::KeyboardSynth                 rollSynth_;
    hem::instruments::ForgedPlayer          rollForged_;
    hem::RiffLab                 riffLab_;
    SongHistory                  history_;
    ArrangeEditor                arrange_;
    std::array<std::atomic<int>, kMixerChannels> closing_{};
    std::atomic<std::uint64_t>   framesRendered_{0};
    std::string                  status_;

    struct StripAtomics {
        std::atomic<float> gain{1.0f};
        std::atomic<float> pan{0.0f};
        std::atomic<bool>  mute{false};
        std::atomic<bool>  solo{false};
        std::atomic<bool>  phase{false};
        std::atomic<float> eqHf{0.0f};
        std::atomic<float> eqHmf{0.0f};
        std::atomic<float> eqLmf{0.0f};
        std::atomic<float> eqLf{0.0f};
        std::atomic<float> auxA{0.0f};
        std::atomic<float> auxB{0.0f};
    };
    std::array<StripAtomics, kMixerStrips> strips_{};

    std::atomic<float> masterGain_{1.0f};
    std::atomic<float> stereoWidth_{1.0f};
    std::atomic<bool>  masterPolarity_{false};
    std::atomic<float> monitorGain_{1.0f};
    std::atomic<float> physTension_{0.5f};
    std::atomic<float> physBodyRes_{0.5f};
    std::atomic<float> physSubWeight_{0.7f};
    std::atomic<float> physHarmDrive_{0.3f};
    // The eight Instrument Forge knobs that D4 wires, plus the mode radio.
    std::atomic<float> physPick_{0.5f};
    std::atomic<float> physPitchEnv_{0.5f};
    std::atomic<float> physExciter_{0.0f};
    std::atomic<float> physFretBuzz_{0.0f};
    std::atomic<float> physSubSat_{0.0f};
    std::atomic<float> physGlide_{0.0f};
    std::atomic<float> physWoodDamp_{0.5f};
    std::atomic<int>   physMode_{0};
    std::atomic<float> physStringRing_{4.0f};   // seconds; 0 = as in songs saved before 0.1.4
    std::atomic<float> physSubRing_{4.0f};
    std::atomic<bool>  oldPan_{false};
    std::atomic<float> kbBend_{0.0f};   // pitch wheel -1..+1
    std::atomic<float> kbMod_{0.0f};    // mod wheel 0..1 (vibrato)
    hem::vst::InsertChain masterInserts_;
    std::array<hem::vst::InsertChain, kMixerChannels> channelInserts_{};

    // Instrument Forge keyboard. kbSynth_ is driven only by the audio
    // thread; noteQ_ carries key edges from the UI thread. kbHeld_ and
    // octaveShift_ are UI-thread state used by sync() to find those edges.
    hem::dsp::KeyboardSynth   kbSynth_;
    hem::dsp::NoteEventQueue  noteQ_;

    // 1-Note Forger. forge_ is UI-thread; forgeCell_ publishes the built
    // instrument; forgedPlayer_ and forgePin_ belong to the audio thread.
    hem::instruments::ForgeBench                        forge_;
    SnapshotCell<hem::instruments::ForgedPatch>         forgeCell_;
    hem::instruments::ForgedPlayer                      forgedPlayer_;
    SnapshotCell<hem::instruments::ForgedPatch>::Pin    forgePin_;
    hem::FloatRingBuffer                                forgeRing_{1u << 19};
    std::atomic<bool>                                   forgeListening_{false};
    std::atomic<float> fAtk_{0.02f}, fDec_{0.10f}, fSus_{0.8f}, fRel_{0.25f}, fVelTrack_{0.5f};
    std::atomic<int>   fRoundRobin_{1};
    std::atomic<bool>  fPoly_{true};
    std::atomic<int>   kbRoute_{0};          // audio thread's last route (0 synth, 1 forged)
    std::array<float, 8> forgeKnobShadow_{};
    bool                 forgeKnobShadowSet_ = false;
    bool                 prevRecInput_ = false;
    std::array<bool, 128>     kbHeld_{};
    int                       octaveShift_ = 0;

    // Tap tempo (UI thread). Each tap records a time in seconds; the BPM is
    // the average of the recent inter-tap intervals. A gap longer than
    // kTapResetSeconds starts a fresh series.
    static constexpr double   kTapResetSeconds = 2.0;
    double                    lastTapSec_ = -1.0;
    double                    pressedAt_  = -1.0;
    std::array<double, 4>     tapIntervals_{};
    int                       tapCount_   = 0;

public:
    // Register a tap at `nowSeconds` and return the BPM implied by the
    // recent taps (0 if there are not yet two taps). Pure of wall-clock so
    // it can be tested with controlled timestamps; sync() calls it with the
    // time of the click, or a steady-clock reading when there was none.
    double tapTempo(double nowSeconds) noexcept;
    // When the mouse went down for the press that is being handled, in
    // seconds. A tap counts from there, not from the next sync().
    void   pressedAt(double seconds) noexcept { pressedAt_ = seconds; }
};

} // namespace hem::ui
