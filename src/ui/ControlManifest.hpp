#pragma once

#include <cstdint>
#include <string_view>

namespace hem::ui {

enum class Tab : int {
    ArrangeRiffLab = 0,
    ConsoleMixer   = 1,
    InstrumentForge= 2,
    BeatPianoRoll  = 3,
    AceStepStudio  = 4,
};

enum class SpriteKind : int {
    KnobCap        = 0,
    KnobRingCyan   = 1,
    KnobRingAmber  = 2,
    KnobRingGreen  = 3,
    FaderCapVert   = 4,
    FaderTrackVert = 5,
    SliderCapHoriz = 6,
    SliderTrackH   = 7,
    ToggleUp       = 8,
    ToggleDown     = 9,
    ButtonPlay     = 10,
    ButtonStop     = 11,
    ButtonPause    = 12,
    ButtonRec      = 13,
    ButtonLoop     = 14,
    ButtonMetro    = 15,
    ButtonMute     = 16,
    ButtonSolo     = 17,
    ButtonPhase    = 18,
    StepPad        = 19,
    LedLadderSeg   = 20,
    VuNeedle       = 21,
    PianoWhiteKey  = 22,
    PianoBlackKey  = 23,
    TransientMark  = 24,
    PitchBlob      = 25,
    LaunchButton   = 26,
};

enum class Accent : int { Cyan = 0, Amber = 1, Green = 2, White = 3 };

// Every DSP parameter a control can drive. Each enum value is the stable
// contract between the UI and the engine; new params are appended only.
enum class ParamId : int {
    None = -1,

    // Transport / project
    TransportPlay = 0,
    TransportStop = 1,
    TransportPause = 2,
    TransportRecord = 3,
    TransportLoop = 4,
    TransportMetronome = 5,
    TransportTapTempo = 6,
    SessionBpm = 7,
    SessionKey = 8,
    SessionGrid = 9,
    Session_SelectedTrack = 10,   // which track (row) the Tab 1 inspector shows
    SessionSnap = 11,             // clip edits land on the grid
    // Marks a song carries, no control on the faceplate: it was first saved
    // before 0.1.4 and keeps the sound it had then.
    Song_OldStrings = 12,         // ends when STRING RING is turned
    Song_Old808     = 13,         // ends when 808 LENGTH is turned
    Song_OldPanLaw  = 14,         // tracks panned to the centre play 3 dB down

    // Project file actions
    FileNew  = 20,
    FileOpen = 21,
    FileSave = 22,
    FileImportStems = 23,
    FileBounceMaster = 24,
    FileExportStems  = 25,

    // Editing, on the bottom rail (UNDO and REDO on every page)
    Edit_Undo   = 30,
    Edit_Redo   = 31,
    Edit_Split  = 32,
    Edit_Delete = 33,

    // ---- Tab 1 Arrange / Riff Lab ----
    RiffRepair_TransientSensitivity = 100,
    RiffRepair_WsolaQuantize        = 101,
    RiffRepair_WsolaSwing           = 102,
    RiffRepair_TdPsolaTune          = 103,
    RiffRepair_WsolaSpeed           = 104,
    RiffRepair_TdPsolaFormantLock   = 105,
    RiffRepair_KeyScaleSnap         = 106,
    RiffRepair_FineTune             = 107,
    RiffRepair_PitchCorrectionAmount= 108,
    RiffRepair_ExtractAudioToMidi   = 109,
    // The inspector's send / mute / solo / phase controls are views of the
    // selected track's mixer strip: see mixerParam() below.
    Track_MasterFader               = 122,
    // Record arm of the selected track. ParamBus forwards reads and writes
    // to mixerParam(selected track, MixerField::RecArm), so this and the
    // Mixer tab's arm button are one switch.
    Track_RecordArm                 = 132,
    Track_Vst3Slot1                 = 126,
    Track_Vst3Slot2                 = 127,
    Track_Vst3Slot3                 = 128,
    Track_Vst3Slot4                 = 129,
    Track_Vst3Slot5                 = 130,
    Track_Vst3Slot6                 = 131,
    AceStep_LaunchFromTrack         = 140,

    // ---- Tab 2 Console Mixer ----
    // Per-strip parameters (gain, pan, EQ, sends, fader, ...) are one
    // ParamId per strip per field: see mixerParam() below.
    Mixer_BankSelect                = 200,   // 0..4: which 8 strips are shown
    Master_StereoWidth              = 230,
    Master_MonitorLevel             = 231,
    Master_Polarity                 = 232,

    // ---- Tab 3 Instrument Forge ----
    OneNote_Attack                  = 300,
    OneNote_Decay                   = 301,
    OneNote_Sustain                 = 302,
    OneNote_Release                 = 303,
    OneNote_FormantShift            = 304,
    OneNote_VelocityTrack           = 305,
    OneNote_RoundRobin              = 306,
    OneNote_MonoPoly                = 307,
    OneNote_RecordInput             = 308,
    OneNote_AutoTrim                = 309,
    OneNote_LoopCrossfade           = 310,
    OneNote_ForgeExportSfz          = 311,
    OneNote_Layer1                  = 312,
    OneNote_Layer2                  = 313,
    OneNote_Layer3                  = 314,
    OneNote_Layer4                  = 315,
    Phys_StringTension              = 330,
    Phys_PickPosition               = 331,
    Phys_BodyResonance              = 332,
    Phys_SubWeight                  = 333,
    Phys_HarmonicDrive              = 334,
    Phys_PitchEnvelope              = 335,
    Phys_ExciterType                = 336,
    Phys_FretBuzz                   = 337,
    Phys_SubSaturation              = 338,
    Phys_GlideTime                  = 339,
    Phys_WoodDamping                = 340,
    Phys_Mode                       = 341,   // 0 plucked, 1 bowed, 2 808
    Phys_StringRing                 = 342,   // how long a plucked string rings
    Phys_SubLength                  = 343,   // how long a held 808 rings
    Keyboard_OctaveMinus            = 350,
    Keyboard_OctavePlus             = 351,
    Keyboard_Pitch                  = 352,
    Keyboard_Modulation             = 353,
    Keyboard_ChordMode              = 354,
    Keyboard_ScaleLock              = 355,

    // ---- Tab 4 Beat & Piano Roll ----
    // Step pads and per-lane row controls are one ParamId each: see
    // beatStepParam() and beatRowParam() below.
    Beat_Swing                      = 510,
    Beat_VelocityAccent             = 511,
    Beat_RollFlam                   = 512,
    Beat_Probability                = 513,
    Beat_Humanize                   = 514,
    Beat_GenerateCountryTrap        = 515,
    Beat_StepResolution             = 516,
    Beat_PatternLength              = 517,
    Piano_Quantize                  = 520,
    Piano_Strum                     = 521,
    Piano_Humanize                  = 522,
    Piano_Swing                     = 523,
    Piano_Tool                      = 524,   // 0 draw, 1 erase, 2 chord
    Piano_Velocity                  = 527,
    Piano_Arpeggiator               = 528,
    Piano_ExtractFromAudio          = 529,

    // ---- Tab 5 ACE-Step Studio ----
    Ace_InferenceSteps              = 600,
    Ace_GuidanceScale               = 601,
    Ace_AudioCoverStrength          = 602,
    Ace_Duration                    = 603,
    Ace_AudioInfluence              = 604,
    Ace_TagCountryTrap              = 610,
    Ace_TagDeeringBanjo             = 611,
    Ace_TagSlideGuitar              = 612,
    Ace_TagFiddle                   = 613,
    Ace_TagSub808                   = 614,
    Ace_TagTrapHats                 = 615,
    Ace_TagNoSnare                  = 616,
    Ace_TagNoPiano                  = 617,
    Ace_TagMaleLeadVocal            = 618,
    Ace_TagNoBackingVocals          = 619,
    Ace_PresetCountryTrap           = 620,
    Ace_PresetInstrumentalOnly      = 621,
    Ace_ClearTags                   = 622,
    Ace_LaunchArrangementTask       = 623,
    Ace_StemBankSelect              = 629,
    Ace_Stem1_Fader                 = 630,
    Ace_Stem1_Import                = 631,
    Ace_Stem2_Fader                 = 632,
    Ace_Stem2_Import                = 633,
    Ace_Stem3_Fader                 = 634,
    Ace_Stem3_Import                = 635,
    Ace_Stem4_Fader                 = 636,
    Ace_Stem4_Import                = 637,
    Ace_Stem5_Fader                 = 638,
    Ace_Stem5_Import                = 639,
    Ace_Stem6_Fader                 = 640,
    Ace_Stem6_Import                = 641,
    Ace_Stem7_Fader                 = 642,
    Ace_Stem7_Import                = 643,
    Ace_Stem8_Fader                 = 644,
    Ace_Stem8_Import                = 645,
    Ace_Stem9_Fader                 = 646,
    Ace_Stem9_Import                = 647,
    Ace_Stem10_Fader                = 648,
    Ace_Stem10_Import               = 649,
    Ace_Stem11_Fader                = 650,
    Ace_Stem11_Import               = 651,
    Ace_Stem12_Fader                = 652,
    Ace_Stem12_Import               = 653,
    Ace_Stem13_Fader                = 654,
    Ace_Stem13_Import               = 655,
    Ace_ImportAllStems              = 656,
};

// ---- Parameter families: one ParamId per instance -------------------------
//
// A mixer strip, a beat lane, a step pad and a piano key each own their
// values, so two strips can never share a fader.

// Mixer strips 0..31 are the timeline tracks; then the buses.
inline constexpr int kMixerChannels          = 32;
inline constexpr int kMixerStripBeatBus      = 32;   // Beat Forge sum
inline constexpr int kMixerStripReverbReturn = 33;   // Send A return
inline constexpr int kMixerStripDelayReturn  = 34;   // Send B return
inline constexpr int kMixerStrips            = 35;
inline constexpr int kMixerVisibleStrips     = 8;
inline constexpr int kMixerBanks             = 5;

enum class MixerField : int {
    Gain = 0, Pan, Fader, Mute, Solo, Phase, RecArm,
    EqHf, EqHmf, EqLmf, EqLf, AuxA, AuxB,
    Count
};

inline constexpr int kMixerParamBase   = 1000;
inline constexpr int kMixerParamStride = 16;

constexpr ParamId mixerParam(int strip, MixerField f) noexcept {
    return static_cast<ParamId>(kMixerParamBase + strip * kMixerParamStride
                                + static_cast<int>(f));
}
constexpr bool isMixerParam(ParamId p) noexcept {
    const int i = static_cast<int>(p) - kMixerParamBase;
    return i >= 0 && i < kMixerStrips * kMixerParamStride
        && (i % kMixerParamStride) < static_cast<int>(MixerField::Count);
}
constexpr int mixerStripOf(ParamId p) noexcept {
    return (static_cast<int>(p) - kMixerParamBase) / kMixerParamStride;
}
constexpr MixerField mixerFieldOf(ParamId p) noexcept {
    return static_cast<MixerField>((static_cast<int>(p) - kMixerParamBase)
                                   % kMixerParamStride);
}

inline constexpr int kBeatLanes = 5;
inline constexpr int kBeatSteps = 32;

enum class BeatRowField : int { Mute = 0, Solo, Volume, Pitch, Count };

inline constexpr int kBeatRowParamBase  = 1600;
inline constexpr int kBeatStepParamBase = 1700;

constexpr ParamId beatRowParam(int lane, BeatRowField f) noexcept {
    return static_cast<ParamId>(kBeatRowParamBase
                                + lane * static_cast<int>(BeatRowField::Count)
                                + static_cast<int>(f));
}
constexpr bool isBeatRowParam(ParamId p) noexcept {
    const int i = static_cast<int>(p) - kBeatRowParamBase;
    return i >= 0 && i < kBeatLanes * static_cast<int>(BeatRowField::Count);
}
constexpr BeatRowField beatRowFieldOf(ParamId p) noexcept {
    return static_cast<BeatRowField>((static_cast<int>(p) - kBeatRowParamBase)
                                     % static_cast<int>(BeatRowField::Count));
}
constexpr ParamId beatStepParam(int lane, int step) noexcept {
    return static_cast<ParamId>(kBeatStepParamBase + lane * kBeatSteps + step);
}
constexpr bool isBeatStepParam(ParamId p) noexcept {
    const int i = static_cast<int>(p) - kBeatStepParamBase;
    return i >= 0 && i < kBeatLanes * kBeatSteps;
}

// On-screen keyboard: one gate per MIDI note. The 49 keys span C1..C5.
inline constexpr int kKeyboardKeyParamBase = 1900;
inline constexpr int kKeyboardLowNote      = 24;   // C1
inline constexpr int kKeyboardHighNote     = 72;   // C5

constexpr ParamId keyboardKeyParam(int midiNote) noexcept {
    return static_cast<ParamId>(kKeyboardKeyParamBase + midiNote);
}
constexpr bool isKeyboardKeyParam(ParamId p) noexcept {
    const int i = static_cast<int>(p) - kKeyboardKeyParamBase;
    return i >= 0 && i < 128;
}

// ---- What a parameter is and what values it can take ----------------------

enum class ParamType : int {
    Trigger,     // momentary: one press = one event
    Toggle,      // latching on/off
    Continuous,  // any value in [min, max]
    Stepped,     // whole steps of `step` in [min, max]
    Radio,       // one of several buttons sets it to that button's value
    Gate,        // on while held (piano keys)
};

struct ParamSpec {
    ParamType type       = ParamType::Trigger;
    float     min        = 0.0f;
    float     max        = 1.0f;
    float     def        = 0.0f;
    float     step       = 0.0f;    // Stepped only
    bool      springBack = false;   // returns to `def` on release (pitch wheel)
    bool      known      = false;   // false: this ParamId has no definition
};

// The definition of every parameter. `known` is false for ids that do
// not exist.
ParamSpec paramSpec(ParamId p) noexcept;

// What a parameter means, for checks and documentation: its unit, which
// part of the studio it belongs to, and whether changing loudness IS its
// job (faders, trims, lane / stem / monitor levels). `known` is false for
// ids without an entry -- the job harness fails if any control has none.
struct ParamMeta {
    const char* unit     = "";
    const char* category = "";
    bool        loudness = false;
    bool        known    = false;
};
ParamMeta paramMeta(ParamId p) noexcept;

// Knob/fader position 0..1 <-> parameter value (clamped, stepped).
float toNormalized  (const ParamSpec& s, float value)      noexcept;
float fromNormalized(const ParamSpec& s, float normalized) noexcept;

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool overlaps(const Rect& o) const noexcept {
        return !(x + w <= o.x || o.x + o.w <= x || y + h <= o.y || o.y + o.h <= y);
    }
    bool insideCanvas() const noexcept;
};

// Special values of ControlDecl::slot.
inline constexpr int kSlotNone          = -1;
inline constexpr int kSlotSelectedTrack = -2;

struct ControlDecl {
    Tab              tab;
    std::string_view name;
    Rect             rect;
    SpriteKind       sprite;
    Accent           accent;
    // The parameter this control drives. For a mixer-strip control this
    // names the field (as strip 0's id) and `slot` says which strip.
    ParamId          param;
    // kSlotNone: `param` is used as is. 0..7: the n-th visible mixer strip
    // of the selected bank. kSlotSelectedTrack: the track selected in the
    // Tab 1 inspector.
    int              slot  = kSlotNone;
    // Radio buttons: the value this button selects.
    float            value = 0.0f;
    // Art: which cut-out from Steven's sheets draws this control, as
    // "<tab>/<piece>" under faceplates/skins (e.g. "ace/knob"). Sliders
    // name a pair: "<tab>/<piece>" -> <piece>_track + <piece>_cap; a skin
    // written "cap:<tab>/<piece>" draws only the cap because the plate
    // already has the slot. Empty: the generated stand-in sprites.
    std::string_view skin  = {};
    // Text printed on the control (buttons) or under it (knobs). "{v}"
    // is replaced by the control's current value, e.g. "1/16" or "85%".
    std::string_view label = {};
};

// How a control reacts to the mouse.
enum class ControlKind : int {
    None,         // not interactive (misconfigured or currently unbound)
    Momentary,    // fires its trigger on press
    Toggle,       // flips on press
    Radio,        // selects its value on press
    Cycle,        // steps to the next value on press, wrapping
    Gate,         // on while held
    Knob,         // vertical drag, relative
    FaderVert,    // vertical drag, cap follows the pointer
    SliderHoriz,  // horizontal drag, cap follows the pointer
};

// A fader cap's length along its travel, in canvas pixels. Drawing and
// dragging both use controlTravelPx(), so the cap stays under the pointer.
inline constexpr int kFaderCapLength  = 28;   // vertical faders
inline constexpr int kSliderCapLength = 16;   // horizontal sliders
inline constexpr int kKnobTravelPx    = 200;  // vertical drag for a full sweep

class ParamBus;

// The parameter a control drives right now (mixer bank and track
// selection applied). ParamId::None if the control is unbound, e.g. a
// strip slot beyond the last bus.
ParamId     resolveParam(const ControlDecl& c, const ParamBus& bus) noexcept;
ControlKind controlKind (const ControlDecl& c) noexcept;

// Pointer distance, in canvas pixels, that sweeps a knob, fader or slider
// from its minimum to its maximum. 0 for every other kind.
int controlTravelPx(const ControlDecl& c) noexcept;

// White/black on-screen key index -> MIDI note (C1 = white 0).
int whiteKeyNote(int whiteIndex) noexcept;
// `spot` counts black-key positions the same way the white keys are
// counted (the gap after white key `spot`); -1 if there is no black key.
int blackKeyNote(int spot) noexcept;

// All the interactive controls across all 5 tabs. Every entry has a real
// DSP param binding. Verified by forge_verification.
const ControlDecl* controlManifest(std::size_t& countOut) noexcept;

// Helpers.
std::size_t countControlsOnTab(Tab t) noexcept;

} // namespace hem::ui
