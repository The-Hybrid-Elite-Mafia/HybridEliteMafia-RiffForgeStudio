#include "ui/ControlManifest.hpp"

#include "dsp/PhysicalModels.hpp"

#include <algorithm>
#include <cmath>

namespace hem::ui {

namespace {

constexpr ParamSpec trigger() noexcept {
    return {ParamType::Trigger, 0.0f, 1.0f, 0.0f, 0.0f, false, true};
}
constexpr ParamSpec toggle(bool on) noexcept {
    return {ParamType::Toggle, 0.0f, 1.0f, on ? 1.0f : 0.0f, 1.0f, false, true};
}
constexpr ParamSpec continuous(float lo, float hi, float def) noexcept {
    return {ParamType::Continuous, lo, hi, def, 0.0f, false, true};
}
constexpr ParamSpec spring(float lo, float hi, float def) noexcept {
    return {ParamType::Continuous, lo, hi, def, 0.0f, true, true};
}
constexpr ParamSpec stepped(float lo, float hi, float def, float step) noexcept {
    return {ParamType::Stepped, lo, hi, def, step, false, true};
}
constexpr ParamSpec radio(float lo, float hi, float def) noexcept {
    return {ParamType::Radio, lo, hi, def, 1.0f, false, true};
}
constexpr ParamSpec gate() noexcept {
    return {ParamType::Gate, 0.0f, 1.0f, 0.0f, 1.0f, false, true};
}

ParamSpec mixerSpec(MixerField f) noexcept {
    switch (f) {
        case MixerField::Gain:   return continuous(-24.0f, 24.0f, 0.0f);   // dB trim
        case MixerField::Pan:    return continuous(-1.0f, 1.0f, 0.0f);
        case MixerField::Fader:  return continuous(0.0f, 1.0f, 0.75f);
        case MixerField::Mute:   return toggle(false);
        case MixerField::Solo:   return toggle(false);
        case MixerField::Phase:  return toggle(false);
        case MixerField::RecArm: return toggle(false);
        case MixerField::EqHf:
        case MixerField::EqHmf:
        case MixerField::EqLmf:
        case MixerField::EqLf:   return continuous(-15.0f, 15.0f, 0.0f);   // dB
        case MixerField::AuxA:
        case MixerField::AuxB:   return continuous(0.0f, 1.0f, 0.0f);
        case MixerField::Count:  break;
    }
    return {};
}

ParamSpec beatRowSpec(BeatRowField f) noexcept {
    switch (f) {
        case BeatRowField::Mute:   return toggle(false);
        case BeatRowField::Solo:   return toggle(false);
        case BeatRowField::Volume: return continuous(0.0f, 1.0f, 0.8f);
        case BeatRowField::Pitch:  return continuous(-12.0f, 12.0f, 0.0f);  // semitones
        case BeatRowField::Count:  break;
    }
    return {};
}

} // namespace

ParamSpec paramSpec(ParamId p) noexcept {
    if (isMixerParam(p))       return mixerSpec(mixerFieldOf(p));
    if (isBeatRowParam(p))     return beatRowSpec(beatRowFieldOf(p));
    if (isBeatStepParam(p))    return toggle(false);
    if (isKeyboardKeyParam(p)) return gate();

    const int id = static_cast<int>(p);
    if (id >= static_cast<int>(ParamId::Ace_Stem1_Fader) &&
        id <= static_cast<int>(ParamId::Ace_Stem13_Import)) {
        const bool fader = ((id - static_cast<int>(ParamId::Ace_Stem1_Fader)) % 2) == 0;
        return fader ? continuous(0.0f, 1.0f, 0.75f) : trigger();
    }
    if (id >= static_cast<int>(ParamId::Track_Vst3Slot1) &&
        id <= static_cast<int>(ParamId::Track_Vst3Slot6))
        return trigger();
    if (id >= static_cast<int>(ParamId::Ace_TagCountryTrap) &&
        id <= static_cast<int>(ParamId::Ace_TagNoBackingVocals))
        return toggle(false);

    switch (p) {
        // Transport / session
        case ParamId::TransportPlay:
        case ParamId::TransportStop:
        case ParamId::TransportPause:
        case ParamId::TransportRecord:
        case ParamId::TransportTapTempo:      return trigger();
        case ParamId::TransportLoop:
        case ParamId::TransportMetronome:     return toggle(false);
        case ParamId::SessionBpm:             return continuous(30.0f, 300.0f, 120.0f);
        // 0..11 = C..B major, 12..23 = C..B minor. 14 = D minor.
        case ParamId::SessionKey:             return stepped(0.0f, 23.0f, 14.0f, 1.0f);
        // 0 bar, 1 = 1/4, 2 = 1/8, 3 = 1/16, 4 = triplet
        case ParamId::SessionGrid:            return stepped(0.0f, 4.0f, 3.0f, 1.0f);
        case ParamId::SessionSnap:            return toggle(true);
        case ParamId::Song_OldStrings:
        case ParamId::Song_Old808:
        case ParamId::Song_OldPanLaw:         return toggle(false);
        case ParamId::Session_SelectedTrack:
            return stepped(0.0f, static_cast<float>(kMixerChannels - 1), 0.0f, 1.0f);

        // File actions
        case ParamId::FileNew:
        case ParamId::FileOpen:
        case ParamId::FileSave:
        case ParamId::FileImportStems:
        case ParamId::FileBounceMaster:
        case ParamId::FileExportStems:
        case ParamId::Edit_Undo:
        case ParamId::Edit_Redo:
        case ParamId::Edit_Split:
        case ParamId::Edit_Delete:            return trigger();

        // Tab 1: Riff Repair
        case ParamId::RiffRepair_TransientSensitivity: return continuous(0.0f, 1.0f, 0.5f);
        case ParamId::RiffRepair_WsolaQuantize:        return continuous(0.0f, 1.0f, 0.0f);   // neutral: riff untouched
        case ParamId::RiffRepair_WsolaSwing:           return continuous(0.5f, 0.75f, 0.5f);
        case ParamId::RiffRepair_TdPsolaTune:          return continuous(-12.0f, 12.0f, 0.0f);   // semitones
        case ParamId::RiffRepair_WsolaSpeed:           return continuous(0.5f, 2.0f, 1.0f);
        case ParamId::RiffRepair_TdPsolaFormantLock:   return continuous(0.0f, 1.0f, 1.0f);
        case ParamId::RiffRepair_KeyScaleSnap:         return continuous(0.0f, 1.0f, 1.0f);   // how far toward the key
        case ParamId::RiffRepair_FineTune:             return continuous(-100.0f, 100.0f, 0.0f); // cents
        case ParamId::RiffRepair_PitchCorrectionAmount:return continuous(0.0f, 1.0f, 0.0f);   // neutral: no correction
        case ParamId::RiffRepair_ExtractAudioToMidi:   return trigger();
        case ParamId::Track_MasterFader:               return continuous(0.0f, 1.0f, 0.75f);
        case ParamId::Track_RecordArm:                 return toggle(false);
        case ParamId::AceStep_LaunchFromTrack:         return trigger();

        // Tab 2: Mixer
        case ParamId::Mixer_BankSelect:
            return radio(0.0f, static_cast<float>(kMixerBanks - 1), 0.0f);
        case ParamId::Master_StereoWidth:     return continuous(0.0f, 2.0f, 1.0f);
        case ParamId::Master_MonitorLevel:    return continuous(0.0f, 1.0f, 1.0f);
        case ParamId::Master_Polarity:        return toggle(false);

        // Tab 3: Instrument Forge
        case ParamId::OneNote_Attack:         return continuous(0.0f, 2.0f, 0.02f);   // seconds
        case ParamId::OneNote_Decay:          return continuous(0.0f, 2.0f, 0.10f);
        case ParamId::OneNote_Sustain:        return continuous(0.0f, 1.0f, 0.80f);
        case ParamId::OneNote_Release:        return continuous(0.0f, 4.0f, 0.25f);
        case ParamId::OneNote_FormantShift:   return continuous(-12.0f, 12.0f, 0.0f); // semitones
        case ParamId::OneNote_VelocityTrack:  return continuous(0.0f, 1.0f, 0.5f);
        case ParamId::OneNote_RoundRobin:     return stepped(1.0f, 4.0f, 1.0f, 1.0f);
        case ParamId::OneNote_MonoPoly:       return stepped(0.0f, 1.0f, 1.0f, 1.0f); // 0 mono, 1 poly
        case ParamId::OneNote_RecordInput:    return toggle(false);
        case ParamId::OneNote_AutoTrim:       return toggle(true);
        case ParamId::OneNote_LoopCrossfade:  return toggle(true);
        case ParamId::OneNote_ForgeExportSfz:
        case ParamId::OneNote_Layer1:
        case ParamId::OneNote_Layer2:
        case ParamId::OneNote_Layer3:
        case ParamId::OneNote_Layer4:         return trigger();
        // A dial of this panel starts at 0, except where 0 would break the sound:
        // out of tune, silent, a tick, picked right at the bridge, no body, or an
        // 808 without its punch.
        case ParamId::Phys_StringTension:     return continuous(0.0f, 1.0f, 0.5f);    // in tune
        case ParamId::Phys_PickPosition:      return continuous(0.0f, 1.0f, 0.25f);   // a place on the string
        case ParamId::Phys_BodyResonance:     return continuous(0.0f, 1.0f, 0.5f);    // the wood WOOD DAMPING works on
        case ParamId::Phys_SubWeight:         return continuous(0.0f, 1.0f, 0.7f);    // the 808's level
        case ParamId::Phys_HarmonicDrive:     return continuous(0.0f, 1.0f, 0.3f);    // the 808's level and edge
        case ParamId::Phys_PitchEnvelope:     return continuous(0.0f, 1.0f, 0.5f);    // the drop at the start of an 808
        case ParamId::Phys_ExciterType:       return toggle(false);
        case ParamId::Phys_FretBuzz:          return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Phys_SubSaturation:     return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Phys_GlideTime:         return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Phys_WoodDamping:       return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Phys_StringRing:
        case ParamId::Phys_SubLength:         return continuous(0.0f, 1.0f, hem::dsp::kFactoryRing);
        case ParamId::Phys_Mode:              return radio(0.0f, 3.0f, 0.0f);   // 3 = 1-Note Forger instrument
        case ParamId::Keyboard_OctaveMinus:
        case ParamId::Keyboard_OctavePlus:    return trigger();
        case ParamId::Keyboard_Pitch:         return spring(-1.0f, 1.0f, 0.0f);
        case ParamId::Keyboard_Modulation:    return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Keyboard_ChordMode:
        case ParamId::Keyboard_ScaleLock:     return toggle(false);

        // Tab 4: Beat & Piano Roll
        case ParamId::Beat_Swing:             return continuous(0.5f, 0.75f, 0.5f);   // 50% = straight
        case ParamId::Beat_VelocityAccent:    return continuous(0.0f, 1.0f, 0.6f);
        case ParamId::Beat_RollFlam:          return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Beat_Probability:       return continuous(0.0f, 1.0f, 1.0f);
        case ParamId::Beat_Humanize:          return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Beat_GenerateCountryTrap: return trigger();
        // 0 = 1/8, 1 = 1/16, 2 = 1/32
        case ParamId::Beat_StepResolution:    return stepped(0.0f, 2.0f, 1.0f, 1.0f);
        case ParamId::Beat_PatternLength:     return stepped(8.0f, 32.0f, 32.0f, 8.0f);
        case ParamId::Piano_Quantize:         return continuous(0.0f, 1.0f, 1.0f);
        case ParamId::Piano_Strum:            return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Piano_Humanize:         return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Piano_Swing:            return continuous(0.5f, 0.75f, 0.5f);
        case ParamId::Piano_Tool:             return radio(0.0f, 2.0f, 0.0f);
        case ParamId::Piano_Velocity:         return toggle(true);
        case ParamId::Piano_Arpeggiator:      return toggle(false);
        case ParamId::Piano_ExtractFromAudio: return trigger();

        // Tab 5: ACE-Step Studio
        case ParamId::Ace_InferenceSteps:     return stepped(10.0f, 100.0f, 30.0f, 1.0f);
        case ParamId::Ace_GuidanceScale:      return continuous(1.0f, 15.0f, 4.0f);
        case ParamId::Ace_AudioCoverStrength: return continuous(0.0f, 1.0f, 0.5f);
        case ParamId::Ace_Duration:           return stepped(10.0f, 600.0f, 180.0f, 5.0f);  // seconds
        case ParamId::Ace_AudioInfluence:     return continuous(0.0f, 1.0f, 0.5f);
        case ParamId::Ace_PresetCountryTrap:
        case ParamId::Ace_PresetInstrumentalOnly:
        case ParamId::Ace_ClearTags:
        case ParamId::Ace_LaunchArrangementTask:
        case ParamId::Ace_ImportAllStems:     return trigger();
        case ParamId::Ace_StemBankSelect:     return radio(0.0f, 1.0f, 0.0f);

        default: break;
    }
    return {};
}


ParamMeta paramMeta(ParamId p) noexcept {
    auto m = [](const char* unit, const char* cat, bool loud = false) {
        return ParamMeta{unit, cat, loud, true};
    };
    if (isMixerParam(p)) {
        switch (mixerFieldOf(p)) {
            case MixerField::Gain:   return m("dB", "mixer", true);
            case MixerField::Pan:    return m("pan -1 L .. +1 R", "mixer");
            case MixerField::Fader:  return m("fader position (0.75 = 0 dB)", "mixer", true);
            case MixerField::Mute:
            case MixerField::Solo:
            case MixerField::Phase:
            case MixerField::RecArm: return m("on/off", "mixer");
            case MixerField::EqHf:
            case MixerField::EqHmf:
            case MixerField::EqLmf:
            case MixerField::EqLf:   return m("dB", "mixer-eq");
            case MixerField::AuxA:
            case MixerField::AuxB:   return m("send level 0..1", "mixer-send");
            case MixerField::Count:  break;
        }
        return {};
    }
    if (isBeatRowParam(p)) {
        switch (beatRowFieldOf(p)) {
            case BeatRowField::Mute:
            case BeatRowField::Solo:   return m("on/off", "beat-lane");
            case BeatRowField::Volume: return m("lane level (0.8 = normal)", "beat-lane", true);
            case BeatRowField::Pitch:  return m("semitones", "beat-lane");
            case BeatRowField::Count:  break;
        }
        return {};
    }
    if (isBeatStepParam(p))    return m("on/off", "beat-step");
    if (isKeyboardKeyParam(p)) return m("note (held)", "keyboard-key");
    const int id = static_cast<int>(p);
    if (id >= static_cast<int>(ParamId::Ace_Stem1_Fader) && id <= static_cast<int>(ParamId::Ace_Stem13_Import))
        return ((id - static_cast<int>(ParamId::Ace_Stem1_Fader)) % 2) == 0
            ? m("fader position (0.75 = 0 dB)", "ace-stem", true) : m("trigger", "ace-stem");
    if (id >= static_cast<int>(ParamId::Track_Vst3Slot1) && id <= static_cast<int>(ParamId::Track_Vst3Slot6))
        return m("trigger", "plugin-slot");
    if (id >= static_cast<int>(ParamId::Ace_TagCountryTrap) && id <= static_cast<int>(ParamId::Ace_TagNoBackingVocals))
        return m("on/off", "ace-tag");

    switch (p) {
        case ParamId::TransportPlay: case ParamId::TransportStop: case ParamId::TransportPause:
        case ParamId::TransportRecord: case ParamId::TransportTapTempo:
            return m("trigger", "transport");
        case ParamId::TransportLoop: case ParamId::TransportMetronome:
            return m("on/off", "transport");
        case ParamId::SessionBpm:            return m("BPM", "session");
        case ParamId::SessionKey:            return m("key 0-11 major, 12-23 minor", "session");
        case ParamId::SessionGrid:           return m("grid choice", "session");
        case ParamId::SessionSnap:           return m("on/off", "session");
        case ParamId::Song_OldStrings:
        case ParamId::Song_Old808:
        case ParamId::Song_OldPanLaw:        return m("set by OPEN on songs from before 0.1.4", "session");
        case ParamId::Session_SelectedTrack: return m("track index", "session");
        case ParamId::FileNew: case ParamId::FileOpen: case ParamId::FileSave:
        case ParamId::FileImportStems: case ParamId::FileBounceMaster: case ParamId::FileExportStems:
            return m("trigger", "file");
        case ParamId::Edit_Undo: case ParamId::Edit_Redo: case ParamId::Edit_Split: case ParamId::Edit_Delete:
            return m("trigger", "edit");
        case ParamId::RiffRepair_TransientSensitivity: return m("amount 0..1", "riff-lab");
        case ParamId::RiffRepair_WsolaQuantize:        return m("strength 0..1", "riff-lab");
        case ParamId::RiffRepair_WsolaSwing:           return m("swing 0.5 straight .. 0.75", "riff-lab");
        case ParamId::RiffRepair_TdPsolaTune:          return m("semitones", "riff-lab");
        case ParamId::RiffRepair_WsolaSpeed:           return m("x playback speed", "riff-lab");
        case ParamId::RiffRepair_TdPsolaFormantLock:   return m("amount 0..1", "riff-lab");
        case ParamId::RiffRepair_KeyScaleSnap:         return m("amount 0..1", "riff-lab");
        case ParamId::RiffRepair_FineTune:             return m("cents", "riff-lab");
        case ParamId::RiffRepair_PitchCorrectionAmount:return m("amount 0..1", "riff-lab");
        case ParamId::RiffRepair_ExtractAudioToMidi:   return m("trigger", "riff-lab");
        case ParamId::Track_MasterFader:               return m("fader position (0.75 = 0 dB)", "master", true);
        case ParamId::Track_RecordArm:                 return m("on/off", "inspector");
        case ParamId::AceStep_LaunchFromTrack:         return m("trigger", "ace");
        case ParamId::Mixer_BankSelect:                return m("bank choice", "mixer");
        case ParamId::Master_StereoWidth:              return m("width x (1 = as is)", "master");
        case ParamId::Master_MonitorLevel:             return m("monitor level (square law)", "master", true);
        case ParamId::Master_Polarity:                 return m("on/off", "master");
        case ParamId::OneNote_Attack: case ParamId::OneNote_Decay: case ParamId::OneNote_Release:
            return m("seconds", "forger");
        case ParamId::OneNote_Sustain:       return m("level 0..1", "forger");
        case ParamId::OneNote_FormantShift:  return m("semitones", "forger");
        case ParamId::OneNote_VelocityTrack: return m("amount 0..1", "forger");
        case ParamId::OneNote_RoundRobin:    return m("takes 1..4", "forger");
        case ParamId::OneNote_MonoPoly:      return m("0 mono / 1 poly", "forger");
        case ParamId::OneNote_RecordInput: case ParamId::OneNote_AutoTrim: case ParamId::OneNote_LoopCrossfade:
            return m("on/off", "forger");
        case ParamId::OneNote_ForgeExportSfz: case ParamId::OneNote_Layer1: case ParamId::OneNote_Layer2:
        case ParamId::OneNote_Layer3: case ParamId::OneNote_Layer4:
            return m("trigger", "forger");
        case ParamId::Phys_StringTension:  return m("amount 0..1 (0.5 = in tune)", "instrument");
        case ParamId::Phys_PickPosition:   return m("position along string 0..1", "instrument");
        case ParamId::Phys_BodyResonance:  return m("amount 0..1", "instrument");
        case ParamId::Phys_SubWeight:      return m("808 level 0..1", "instrument", true);
        case ParamId::Phys_HarmonicDrive:  return m("amount 0..1", "instrument");
        case ParamId::Phys_PitchEnvelope:  return m("pitch drop amount 0..1", "instrument");
        case ParamId::Phys_ExciterType:    return m("0 noise / 1 impulse", "instrument");
        case ParamId::Phys_FretBuzz:       return m("amount 0..1", "instrument");
        case ParamId::Phys_SubSaturation:  return m("amount 0..1", "instrument");
        case ParamId::Phys_GlideTime:      return m("0..1 = 0..0.5 s", "instrument");
        case ParamId::Phys_WoodDamping:    return m("amount 0..1", "instrument");
        case ParamId::Phys_StringRing:
        case ParamId::Phys_SubLength:      return m("0..1 = 0.25..12 s to fall 60 dB", "instrument");
        case ParamId::Phys_Mode:           return m("instrument choice", "instrument");
        case ParamId::Keyboard_OctaveMinus: case ParamId::Keyboard_OctavePlus:
            return m("trigger", "keyboard");
        case ParamId::Keyboard_Pitch:      return m("wheel -1..+1 = -2..+2 semitones", "keyboard");
        case ParamId::Keyboard_Modulation: return m("vibrato depth 0..1", "keyboard");
        case ParamId::Keyboard_ChordMode: case ParamId::Keyboard_ScaleLock:
            return m("on/off", "keyboard");
        case ParamId::Beat_Swing:           return m("swing 0.5 straight .. 0.75", "beat-groove");
        case ParamId::Beat_VelocityAccent:  return m("amount 0..1", "beat-groove");
        case ParamId::Beat_RollFlam:        return m("repeat delay 0..1 of half a step", "beat-groove");
        case ParamId::Beat_Probability:     return m("chance 0..1", "beat-groove");
        case ParamId::Beat_Humanize:        return m("amount 0..1", "beat-groove");
        case ParamId::Beat_GenerateCountryTrap: return m("trigger", "beat-groove");
        case ParamId::Beat_StepResolution:  return m("0 = 1/8, 1 = 1/16, 2 = 1/32", "beat-groove");
        case ParamId::Beat_PatternLength:   return m("steps", "beat-groove");
        case ParamId::Piano_Quantize:       return m("strength 0..1", "piano-roll");
        case ParamId::Piano_Strum:          return m("amount 0..1", "piano-roll");
        case ParamId::Piano_Humanize:       return m("amount 0..1", "piano-roll");
        case ParamId::Piano_Swing:          return m("swing 0.5 straight .. 0.75", "piano-roll");
        case ParamId::Piano_Tool:           return m("0 draw / 1 erase / 2 chord", "piano-roll");
        case ParamId::Piano_Velocity: case ParamId::Piano_Arpeggiator:
            return m("on/off", "piano-roll");
        case ParamId::Piano_ExtractFromAudio: return m("trigger", "piano-roll");
        case ParamId::Ace_InferenceSteps:     return m("steps", "ace");
        case ParamId::Ace_GuidanceScale:      return m("guidance", "ace");
        case ParamId::Ace_AudioCoverStrength: return m("amount 0..1", "ace");
        case ParamId::Ace_Duration:           return m("seconds", "ace");
        case ParamId::Ace_AudioInfluence:     return m("amount 0..1", "ace");
        case ParamId::Ace_PresetCountryTrap: case ParamId::Ace_PresetInstrumentalOnly:
        case ParamId::Ace_ClearTags: case ParamId::Ace_LaunchArrangementTask: case ParamId::Ace_ImportAllStems:
            return m("trigger", "ace");
        case ParamId::Ace_StemBankSelect:     return m("bank choice", "ace-stem");
        default: break;
    }
    return {};
}

float toNormalized(const ParamSpec& s, float value) noexcept {
    const float span = s.max - s.min;
    if (!(span > 0.0f)) return 0.0f;
    return std::clamp((value - s.min) / span, 0.0f, 1.0f);
}

float fromNormalized(const ParamSpec& s, float normalized) noexcept {
    const float n = std::clamp(normalized, 0.0f, 1.0f);
    float v = s.min + n * (s.max - s.min);
    if (s.type != ParamType::Continuous && s.step > 0.0f)
        v = s.min + std::round((v - s.min) / s.step) * s.step;
    return std::clamp(v, s.min, s.max);
}

} // namespace hem::ui
