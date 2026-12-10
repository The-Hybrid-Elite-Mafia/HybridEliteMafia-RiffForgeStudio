#include "ui/ControlManifest.hpp"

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
        case ParamId::Session_SelectedTrack:
            return stepped(0.0f, static_cast<float>(kMixerChannels - 1), 0.0f, 1.0f);

        // File actions
        case ParamId::FileNew:
        case ParamId::FileOpen:
        case ParamId::FileSave:
        case ParamId::FileImportStems:
        case ParamId::FileBounceMaster:
        case ParamId::FileExportStems:        return trigger();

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
        case ParamId::Phys_StringTension:     return continuous(0.0f, 1.0f, 0.5f);
        case ParamId::Phys_PickPosition:      return continuous(0.0f, 1.0f, 0.25f);
        case ParamId::Phys_BodyResonance:     return continuous(0.0f, 1.0f, 0.5f);
        case ParamId::Phys_SubWeight:         return continuous(0.0f, 1.0f, 0.7f);
        case ParamId::Phys_HarmonicDrive:     return continuous(0.0f, 1.0f, 0.3f);
        case ParamId::Phys_PitchEnvelope:     return continuous(0.0f, 1.0f, 0.5f);
        case ParamId::Phys_ExciterType:       return toggle(false);
        case ParamId::Phys_FretBuzz:          return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Phys_SubSaturation:     return continuous(0.0f, 1.0f, 0.0f);
        case ParamId::Phys_GlideTime:         return continuous(0.0f, 1.0f, 0.05f);
        case ParamId::Phys_WoodDamping:       return continuous(0.0f, 1.0f, 0.5f);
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
