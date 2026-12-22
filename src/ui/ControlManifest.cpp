#include "ui/ControlManifest.hpp"
#include "ui/FaceLayout.hpp"
#include "ui/ParamBus.hpp"
#include "ui/Theme.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace hem::ui {

bool Rect::insideCanvas() const noexcept {
    return x >= 0 && y >= 0 && w > 0 && h > 0
        && (x + w) <= kCanvasWidth && (y + h) <= kCanvasHeight;
}

namespace {

// Static storage for the string_view names the manifest emits.
// Must be a std::deque: std::vector<std::string> would memmove its SSO
// buffers on reallocate and invalidate every string_view we handed out.
inline std::deque<std::string>& nameStorage() {
    static std::deque<std::string> s;
    return s;
}

std::string_view keepName(std::string s) {
    auto& v = nameStorage();
    v.push_back(std::move(s));
    return std::string_view{v.back()};
}

// A control: tab, name, where it sits on the plate, how it behaves, the
// parameter it drives and the cut-out that draws it.
struct Builder {
    std::vector<ControlDecl>& out;
    Tab t;
    void add(std::string name, Rect r, SpriteKind s, Accent a, ParamId p,
             std::string_view skin, std::string_view label = {},
             int slot = kSlotNone, float value = 0.0f) {
        ControlDecl d{t, keepName(std::move(name)), r, s, a, p, slot, value};
        d.skin  = skin;
        d.label = label;
        out.push_back(d);
    }
};

std::string_view skinOf(Tab t, const char* piece) {
    return keepName(std::string(layout::top(t).skin) + "/" + piece);
}

// The strip along the top of every page: the five transport holes, TAP
// TEMPO on the skull badge, the metronome in the round hole at the right
// edge, and the file buttons in the box beside the skull.
void addTopStrip(Builder& b, bool fileButtonsInBox) {
    const auto& g = layout::top(b.t);
    const int y = g.transportY, w = g.transportW, h = g.transportH;
    b.add("Transport.Play",   {g.transportX[0], y, w, h}, SpriteKind::ButtonPlay,  Accent::Green, ParamId::TransportPlay,   skinOf(b.t, "play"));
    b.add("Transport.Stop",   {g.transportX[1], y, w, h}, SpriteKind::ButtonStop,  Accent::White, ParamId::TransportStop,   skinOf(b.t, "stop"));
    b.add("Transport.Pause",  {g.transportX[2], y, w, h}, SpriteKind::ButtonPause, Accent::Amber, ParamId::TransportPause,  skinOf(b.t, "pause"));
    b.add("Transport.Record", {g.transportX[3], y, w, h}, SpriteKind::ButtonRec,   Accent::Amber, ParamId::TransportRecord, skinOf(b.t, "rec"));
    b.add("Transport.Loop",   {g.transportX[4], y, w, h}, SpriteKind::ButtonLoop,  Accent::Cyan,  ParamId::TransportLoop,   skinOf(b.t, "loop"));
    // The skull is baked into the plate: the control only lights it.
    b.add("Transport.TapTempo",  g.skull, SpriteKind::ButtonMetro, Accent::Cyan,  ParamId::TransportTapTempo, "none", "TAP");
    b.add("Transport.Metronome", g.jack,  SpriteKind::ButtonMetro, Accent::Amber, ParamId::TransportMetronome, "mix/led");

    const Rect& f = g.fileBox;
    const char* names[6]  = {"File.New", "File.Open", "File.Save", "File.ImportStems", "File.BounceMaster", "File.ExportStems"};
    const char* labels[6] = {"NEW", "OPEN", "SAVE", "IMPORT", "BOUNCE", "EXPORT"};
    const ParamId ps[6]   = {ParamId::FileNew, ParamId::FileOpen, ParamId::FileSave,
                             ParamId::FileImportStems, ParamId::FileBounceMaster, ParamId::FileExportStems};
    const Accent  as[6]   = {Accent::White, Accent::White, Accent::Green, Accent::Cyan, Accent::Amber, Accent::Amber};
    const int pad = 6, gap = 4;
    const int bw = (f.w - 2 * pad - 2 * gap) / 3;
    const int rows = fileButtonsInBox ? 2 : 1;
    const int bh = fileButtonsInBox ? (f.h - 2 * pad - gap) / 2 : 34;
    const int y0 = fileButtonsInBox ? f.y + pad : f.y + (f.h - bh) / 2;
    for (int i = 0; i < 3 * rows; ++i) {
        const int col = i % 3, row = i / 3;
        b.add(names[i], {f.x + pad + col * (bw + gap), y0 + row * (bh + gap), bw, bh},
              SpriteKind::ButtonStop, as[i], ps[i], "mix/btn", labels[i]);
    }
}

// The bottom rail, centred on y: UNDO and REDO on every page, SPLIT and
// DELETE where the clips are.
void addEditButtons(Builder& b, int y) {
    const char*   names[4]  = {"Edit.Undo", "Edit.Redo", "Edit.Split", "Edit.Delete"};
    const char*   labels[4] = {"UNDO", "REDO", "SPLIT", "DELETE"};
    const ParamId ps[4]     = {ParamId::Edit_Undo, ParamId::Edit_Redo, ParamId::Edit_Split, ParamId::Edit_Delete};
    for (int i = 0; i < (b.t == Tab::ArrangeRiffLab ? 4 : 2); ++i)
        b.add(names[i], {1207 + i * 92, y - 20, 86, 40}, SpriteKind::ButtonStop, Accent::White, ps[i], "mix/btn", labels[i]);
}

// ---- Tab 1 ARRANGE / RIFF LAB ---------------------------------------------

void buildArrangeTab(std::vector<ControlDecl>& out) {
    Builder b{out, Tab::ArrangeRiffLab};
    addTopStrip(b, true);
    addEditButtons(b, 974);

    // Surgical Riff Repair Lab: the four knob holes along the bottom, the
    // EXTRACT AUDIO TO MIDI square, and five fine-tuning knobs tucked into
    // the top corners of the two editor windows.
    b.add("Riff.WsolaQuantize",         {513, 838, 54, 54}, SpriteKind::KnobRingCyan,  Accent::Cyan,  ParamId::RiffRepair_WsolaQuantize,        "arr/knob");
    b.add("Riff.TdPsolaTune",           {701, 838, 54, 54}, SpriteKind::KnobRingAmber, Accent::Amber, ParamId::RiffRepair_TdPsolaTune,          "arr/knob");
    b.add("Riff.KeyScaleSnap",          {912, 845, 42, 42}, SpriteKind::KnobRingGreen, Accent::Green, ParamId::RiffRepair_KeyScaleSnap,         "arr/knob_key");
    b.add("Riff.PitchCorrectionAmt",    {1074, 847, 36, 36}, SpriteKind::KnobRingAmber, Accent::Amber, ParamId::RiffRepair_PitchCorrectionAmount, "arr/knob_sm");
    b.add("Riff.ExtractAudioToMidi",    {1249, 847, 38, 40}, SpriteKind::LaunchButton,  Accent::Cyan,  ParamId::RiffRepair_ExtractAudioToMidi,   "arr/sq");
    b.add("Riff.TransientSensitivity",  {846, 700, 28, 28}, SpriteKind::KnobRingAmber, Accent::Amber, ParamId::RiffRepair_TransientSensitivity, "arr/knob_sm", "SENS");
    b.add("Riff.WsolaSwing",            {882, 700, 28, 28}, SpriteKind::KnobRingCyan,  Accent::Cyan,  ParamId::RiffRepair_WsolaSwing,           "arr/knob_sm", "SWING");
    b.add("Riff.WsolaSpeed",            {918, 700, 28, 28}, SpriteKind::KnobRingCyan,  Accent::Cyan,  ParamId::RiffRepair_WsolaSpeed,           "arr/knob_sm", "SPEED");
    b.add("Riff.FormantLock",           {1346, 700, 28, 28}, SpriteKind::KnobRingGreen, Accent::Green, ParamId::RiffRepair_TdPsolaFormantLock,   "arr/knob_sm", "FORMANT");
    b.add("Riff.FineTune",              {1390, 700, 28, 28}, SpriteKind::KnobRingAmber, Accent::Amber, ParamId::RiffRepair_FineTune,             "arr/knob_sm", "FINE");

    // Track Inspector: six VST3 insert slots, then mute / solo / phase /
    // record arm and the big level knob for the selected track.
    const int slotY[6] = {345, 385, 424, 464, 503, 542};
    for (int i = 0; i < 6; ++i)
        b.add("Track.Vst3Slot" + std::to_string(i + 1), {1484, slotY[i], 224, 27},
              SpriteKind::ButtonStop, Accent::Cyan,
              static_cast<ParamId>(static_cast<int>(ParamId::Track_Vst3Slot1) + i), "arr/slot");
    const int sel = kSlotSelectedTrack;
    b.add("Track.Mute",        {1497, 610, 36, 35}, SpriteKind::ButtonMute,  Accent::Amber, mixerParam(0, MixerField::Mute),  "arr/m",     {}, sel);
    b.add("Track.Solo",        {1497, 660, 36, 35}, SpriteKind::ButtonSolo,  Accent::Cyan,  mixerParam(0, MixerField::Solo),  "arr/s",     {}, sel);
    b.add("Track.Phase",       {1565, 638, 35, 35}, SpriteKind::ButtonPhase, Accent::White, mixerParam(0, MixerField::Phase), "arr/phase", {}, sel);
    b.add("Track.RecordArm",   {1627, 640, 30, 30}, SpriteKind::ButtonRec,   Accent::Amber, ParamId::Track_RecordArm,         "arr/red");
    b.add("Track.MasterFader", {1703, 613, 84, 84}, SpriteKind::KnobRingCyan, Accent::Cyan, ParamId::Track_MasterFader,       "arr/knob_big");

    // LOCAL ACE-STEP 1.5 ACCELERATOR box: the send button, and the track's
    // two effect sends as sliders in the lower bar.
    b.add("Ace.LaunchFromTrack", {1485, 798, 328, 45}, SpriteKind::LaunchButton, Accent::Amber,
          ParamId::AceStep_LaunchFromTrack, "arr/gold", "SEND RIFF TO LOCAL ACE-STEP 1.5");
    b.add("Track.SendA.Reverb", {1492, 876, 150, 20}, SpriteKind::SliderTrackH, Accent::Amber, mixerParam(0, MixerField::AuxA), "beat/slider", "SEND A  REVERB", sel);
    b.add("Track.SendB.Delay",  {1656, 876, 150, 20}, SpriteKind::SliderTrackH, Accent::Amber, mixerParam(0, MixerField::AuxB), "beat/slider", "SEND B  DELAY",  sel);
}

// ---- Tab 2 CONSOLE MIXER --------------------------------------------------

void buildMixerTab(std::vector<ControlDecl>& out) {
    Builder b{out, Tab::ConsoleMixer};
    addTopStrip(b, true);
    addEditButtons(b, 967);

    const Rect banks[5] = {{284, 270, 154, 37}, {465, 270, 145, 37}, {634, 270, 149, 37}, {807, 270, 149, 37}, {980, 270, 150, 37}};
    const char* bankNames[5] = {"CH1-8", "CH9-16", "CH17-24", "CH25-32", "BUS-RET"};
    const char* bankLabels[5] = {"CH 1-8", "CH 9-16", "CH 17-24", "CH 25-32", "BUS / RETURN"};
    for (int i = 0; i < 5; ++i)
        b.add(std::string("Mixer.Bank.") + bankNames[i], banks[i], SpriteKind::ButtonStop, Accent::Cyan,
              ParamId::Mixer_BankSelect, "mix/btn", bankLabels[i], kSlotNone, static_cast<float>(i));

    const int gainX[8] = {121, 299, 475, 649, 822, 995, 1168, 1336};
    const int panX[8]  = {206, 383, 557, 731, 904, 1077, 1249, 1410};
    const int eqX[8][4] = {{105, 147, 188, 229}, {283, 324, 365, 406}, {459, 499, 539, 580}, {632, 673, 713, 754},
                           {806, 846, 886, 927}, {979, 1020, 1060, 1100}, {1152, 1192, 1232, 1272}, {1332, 1364, 1396, 1428}};
    const int muteX[8] = {117, 296, 471, 644, 818, 992, 1164, 1330};
    const int soloX[8] = {194, 372, 546, 719, 893, 1066, 1239, 1400};
    const int faderX[8] = {142, 319, 495, 669, 842, 1015, 1189, 1356};
    const auto f = [](MixerField field) { return mixerParam(0, field); };
    // The four small knobs under HPF / LLF / HMF / HF run low band to high.
    const MixerField eqFields[4] = {MixerField::EqLf, MixerField::EqLmf, MixerField::EqHmf, MixerField::EqHf};
    const char* eqNames[4] = {"EqLf", "EqLmf", "EqHmf", "EqHf"};
    const Accent eqAccent[4] = {Accent::Amber, Accent::Green, Accent::Amber, Accent::Cyan};
    for (int ch = 0; ch < 8; ++ch) {
        const std::string tag = "Mixer.Ch" + std::to_string(ch + 1) + ".";
        b.add(tag + "Gain",     {gainX[ch], 444, 34, 34}, SpriteKind::KnobRingCyan,  Accent::Cyan,  f(MixerField::Gain), "mix/knob", {}, ch);
        b.add(tag + "Pan",      {panX[ch],  444, 34, 34}, SpriteKind::KnobRingAmber, Accent::Amber, f(MixerField::Pan),  "mix/knob", {}, ch);
        b.add(tag + "AuxSendA", {gainX[ch], 514, 34, 34}, SpriteKind::KnobRingAmber, Accent::Amber, f(MixerField::AuxA), "mix/knob", {}, ch);
        b.add(tag + "AuxSendB", {panX[ch],  514, 34, 34}, SpriteKind::KnobRingAmber, Accent::Amber, f(MixerField::AuxB), "mix/knob", {}, ch);
        const int eqY = ch == 7 ? 386 : 573;
        for (int k = 0; k < 4; ++k)
            b.add(tag + eqNames[k], {eqX[ch][k], eqY, 24, 24}, SpriteKind::KnobRingGreen, eqAccent[k],
                  f(eqFields[k]), "mix/knob_sm", ch == 7 ? std::string_view(k == 0 ? "LF" : k == 1 ? "LMF" : k == 2 ? "HMF" : "HF") : std::string_view{}, ch);
        b.add(tag + "Mute", {muteX[ch], 626, 50, 29}, SpriteKind::ButtonMute, Accent::Amber, f(MixerField::Mute), "mix/m", {}, ch);
        b.add(tag + "Solo", {soloX[ch], 626, 50, 29}, SpriteKind::ButtonSolo, Accent::Cyan,  f(MixerField::Solo), "mix/s", {}, ch);
        if (ch == 7) {
            b.add(tag + "RecArm", {1331, 583, 50, 24}, SpriteKind::ButtonRec,   Accent::Amber, f(MixerField::RecArm), "mix/btn", "REC", ch);
            b.add(tag + "Phase",  {1400, 583, 49, 24}, SpriteKind::ButtonPhase, Accent::White, f(MixerField::Phase),  "mix/btn", "\xC3\x98", ch);
        } else {
            const int px = layout::kMixPlateX[static_cast<std::size_t>(ch)];
            b.add(tag + "RecArm", {px + 6,  384, 26, 26}, SpriteKind::ButtonRec,   Accent::Amber, f(MixerField::RecArm), "mix/led", {}, ch);
            b.add(tag + "Phase",  {px + 38, 384, 34, 26}, SpriteKind::ButtonPhase, Accent::White, f(MixerField::Phase),  "mix/btn", "\xC3\x98", ch);
        }
        // Long-throw fader in the plate's slot: the cap is the control.
        b.add(tag + "Fader", {faderX[ch] - 22, 660, 44, 202}, SpriteKind::FaderCapVert, Accent::Cyan, f(MixerField::Fader), "mix/fader_cap", {}, ch);
    }

    // Master section, as the plate labels it: the big unlabelled circle is
    // the master volume, the small hole under MONITOR LEVEL is the monitor
    // (speaker/headphone) level, the slot under STEREO WIDTH is the width.
    b.add("Master.Volume",       {1540, 745, 128, 128}, SpriteKind::KnobRingCyan,  Accent::Cyan,  ParamId::Track_MasterFader,   "mix/knob_big");
    b.add("Master.StereoWidth",  {1757, 758, 56, 23},   SpriteKind::SliderTrackH,  Accent::Cyan,  ParamId::Master_StereoWidth,  "cap:forge/ridged");
    b.add("Master.MonitorLevel", {1763, 822, 45, 45},   SpriteKind::KnobRingAmber, Accent::Amber, ParamId::Master_MonitorLevel, "mix/knob_sm");
    b.add("Master.Polarity",     {1700, 836, 36, 36},   SpriteKind::ButtonPhase,   Accent::White, ParamId::Master_Polarity,     "arr/round", "\xC3\x98");
}

// ---- Tab 3 INSTRUMENT FORGE -----------------------------------------------

void buildInstrumentTab(std::vector<ControlDecl>& out) {
    Builder b{out, Tab::InstrumentForge};
    addTopStrip(b, true);
    addEditButtons(b, 975);

    // 1-Note Forger
    b.add("OneNote.RecordInput",    {650, 460, 118, 30}, SpriteKind::ButtonRec,    Accent::Amber, ParamId::OneNote_RecordInput,    "forge/btn", "\xE2\x80\xA2 RECORD INPUT");
    b.add("OneNote.ForgeExportSfz", {784, 460, 120, 30}, SpriteKind::LaunchButton, Accent::Amber, ParamId::OneNote_ForgeExportSfz, "forge/btn", "FORGE .SFZ");
    b.add("OneNote.AutoTrim",       {650, 502, 118, 30}, SpriteKind::ButtonStop,   Accent::Cyan,  ParamId::OneNote_AutoTrim,       "forge/btn", "AUTO-TRIM");
    b.add("OneNote.LoopCrossfade",  {784, 502, 119, 30}, SpriteKind::ButtonStop,   Accent::Cyan,  ParamId::OneNote_LoopCrossfade,  "forge/btn", "LOOP CROSSFADE");
    b.add("OneNote.Layer1", {122, 573, 386, 32}, SpriteKind::ButtonStop, Accent::Cyan,  ParamId::OneNote_Layer1, "forge/btn");   // label drawn live (what it holds)
    b.add("OneNote.Layer2", {531, 573, 385, 32}, SpriteKind::ButtonStop, Accent::Cyan,  ParamId::OneNote_Layer2, "forge/btn");   // label drawn live (what it holds)
    b.add("OneNote.Layer3", {122, 625, 386, 35}, SpriteKind::ButtonStop, Accent::White, ParamId::OneNote_Layer3, "forge/btn");   // label drawn live (what it holds)
    b.add("OneNote.Layer4", {532, 625, 384, 35}, SpriteKind::ButtonStop, Accent::White, ParamId::OneNote_Layer4, "forge/btn");   // label drawn live (what it holds)

    // ADSR / formant / velocity knobs along the bottom of the capture window.
    struct K { ParamId p; const char* n; const char* l; Accent a; };
    const K knobs[6] = {
        {ParamId::OneNote_Attack,        "Attack",        "ATTACK",   Accent::Cyan},
        {ParamId::OneNote_Decay,         "Decay",         "DECAY",    Accent::Cyan},
        {ParamId::OneNote_Sustain,       "Sustain",       "SUSTAIN",  Accent::Amber},
        {ParamId::OneNote_Release,       "Release",       "RELEASE",  Accent::Amber},
        {ParamId::OneNote_FormantShift,  "FormantShift",  "FORMANT",  Accent::Amber},
        {ParamId::OneNote_VelocityTrack, "VelocityTrack", "VELOCITY", Accent::Green},
    };
    for (int i = 0; i < 6; ++i)
        b.add(std::string("OneNote.") + knobs[i].n, {170 + i * 80 - 18, 490, 36, 36},
              SpriteKind::KnobRingCyan, knobs[i].a, knobs[i].p, "forge/knob", knobs[i].l);

    // Physical modeling
    b.add("Phys.ModePlucked", {1012, 373, 231, 54}, SpriteKind::ButtonStop, Accent::Cyan,  ParamId::Phys_Mode, "forge/btn", "PLUCKED STRING / BANJO", kSlotNone, 0.0f);
    b.add("Phys.ModeBowed",   {1288, 373, 229, 54}, SpriteKind::ButtonStop, Accent::Amber, ParamId::Phys_Mode, "forge/btn", "BOWED FIDDLE",           kSlotNone, 1.0f);
    b.add("Phys.Mode808",     {1563, 373, 231, 54}, SpriteKind::ButtonStop, Accent::Green, ParamId::Phys_Mode, "forge/btn", "DEEP 808 SUB",           kSlotNone, 2.0f);
    const K phys[8] = {
        {ParamId::Phys_StringTension, "StringTension", "", Accent::Cyan},
        {ParamId::Phys_StringRing,    "StringRing",    "", Accent::Cyan},
        {ParamId::Phys_PickPosition,  "PickPosition",  "", Accent::Amber},
        {ParamId::Phys_BodyResonance, "BodyResonance", "", Accent::Green},
        {ParamId::Phys_SubWeight,     "SubWeight",     "", Accent::Cyan},
        {ParamId::Phys_SubLength,     "SubLength",     "", Accent::Cyan},
        {ParamId::Phys_HarmonicDrive, "HarmonicDrive", "", Accent::Amber},
        {ParamId::Phys_PitchEnvelope, "PitchEnvelope", "", Accent::Green},
    };
    // Four in a row, evenly spaced between the switches at x 1049 and 1757.
    const int pcx[4] = {1191, 1332, 1474, 1615}, pcy[2] = {509, 641};
    for (int i = 0; i < 8; ++i)
        b.add(std::string("Phys.") + phys[i].n, {pcx[i % 4] - 35, pcy[i / 4] - 35, 70, 70},
              SpriteKind::KnobRingCyan, phys[i].a, phys[i].p, "forge/knob");
    b.add("Phys.ExciterType",   {1020, 506, 59, 19}, SpriteKind::ToggleUp,     Accent::Amber, ParamId::Phys_ExciterType, "forge/mini");   // two-position switch: LOOP / PLUCK
    b.add("Phys.FretBuzz",      {1727, 505, 59, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Phys_FretBuzz,      "forge/mini");
    b.add("Phys.GlideTime",     {1727, 556, 59, 20}, SpriteKind::SliderTrackH, Accent::Cyan,  ParamId::Phys_GlideTime,     "forge/mini");
    b.add("Phys.WoodDamping",   {1020, 642, 59, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Phys_WoodDamping,   "forge/mini");
    b.add("Phys.SubSaturation", {1727, 642, 59, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Phys_SubSaturation, "forge/mini");

    // Keyboard tray: 29 white keys and 20 black keys, C1..C5. The black
    // keys' click areas are the band above the white keys' click areas so
    // no two overlap; the white keys are drawn full height behind them.
    for (int w = 0; w < 29; ++w)
        b.add("Keyboard.White" + std::to_string(w),
              {layout::kKeyTrayX + w * layout::kKeyW, layout::kWhiteY, layout::kKeyW - 1, layout::kWhiteH},
              SpriteKind::PianoWhiteKey, Accent::White, keyboardKeyParam(whiteKeyNote(w)), "forge/white_key");
    for (int spot = 0; spot < 28; ++spot) {
        const int note = blackKeyNote(spot);
        if (note < 0) continue;
        b.add("Keyboard.Black" + std::to_string(spot),
              {layout::kKeyTrayX + (spot + 1) * layout::kKeyW - 15, layout::kBlackY, 30, layout::kBlackH},
              SpriteKind::PianoBlackKey, Accent::White, keyboardKeyParam(note), "forge/black_key");
    }
    b.add("Keyboard.OctaveMinus", {164, 768, 47, 19}, SpriteKind::ButtonStop,   Accent::White, ParamId::Keyboard_OctaveMinus, "forge/btn", "OCT -");
    b.add("Keyboard.OctavePlus",  {239, 768, 47, 19}, SpriteKind::ButtonStop,   Accent::White, ParamId::Keyboard_OctavePlus,  "forge/btn", "OCT +");
    b.add("Keyboard.Pitch.Wheel", {152, 798, 38, 62}, SpriteKind::FaderCapVert, Accent::Cyan,  ParamId::Keyboard_Pitch,       "forge/wheel");
    b.add("Keyboard.Mod.Wheel",   {230, 798, 38, 62}, SpriteKind::FaderCapVert, Accent::Amber, ParamId::Keyboard_Modulation,  "forge/wheel");
    b.add("Keyboard.ChordMode",   {610, 759, 52, 23}, SpriteKind::ButtonStop,   Accent::Cyan,  ParamId::Keyboard_ChordMode,   "forge/btn", "CHORD");
    b.add("Keyboard.ScaleLock",   {669, 759, 52, 23}, SpriteKind::ButtonStop,   Accent::Amber, ParamId::Keyboard_ScaleLock,   "forge/btn", "SCALE");
    b.add("OneNote.RoundRobin",   {726, 759, 54, 23}, SpriteKind::KnobRingGreen, Accent::Green, ParamId::OneNote_RoundRobin,   "forge/btn", "RR {v}");
    b.add("OneNote.MonoPoly",     {785, 759, 54, 23}, SpriteKind::KnobRingGreen, Accent::Green, ParamId::OneNote_MonoPoly,     "forge/btn", "{v}");
}

// ---- Tab 4 BEAT & PIANO ROLL ----------------------------------------------

void buildBeatTab(std::vector<ControlDecl>& out) {
    Builder b{out, Tab::BeatPianoRoll};
    addTopStrip(b, true);
    addEditButtons(b, 993);

    // 32-step grid: 5 lanes x 32 steps, grouped in fours.
    const Accent laneAccent[5] = {Accent::Green, Accent::Cyan, Accent::Amber, Accent::Amber, Accent::Cyan};
    for (int lane = 0; lane < kBeatLanes; ++lane)
        for (int step = 0; step < kBeatSteps; ++step) {
            const int x = 558 + step * 34 + (step / 4) * 6;
            const int y = 324 + lane * 47;
            b.add("Beat.L" + std::to_string(lane) + ".S" + std::to_string(step), {x, y, 30, 38},
                  SpriteKind::StepPad, laneAccent[lane], beatStepParam(lane, step), "beat/pad");
        }

    for (int lane = 0; lane < kBeatLanes; ++lane) {
        const int y = layout::kBeatLaneY[static_cast<std::size_t>(lane)];
        const std::string tag = "Beat.Row" + std::to_string(lane) + ".";
        b.add(tag + "Mute",  {316, y + 3, 32, 30}, SpriteKind::ButtonMute,    Accent::Amber, beatRowParam(lane, BeatRowField::Mute),   "arr/m");
        b.add(tag + "Solo",  {362, y + 3, 32, 30}, SpriteKind::ButtonSolo,    Accent::Cyan,  beatRowParam(lane, BeatRowField::Solo),   "arr/s");
        b.add(tag + "Vol",   {424, y + 1, 35, 35}, SpriteKind::KnobRingCyan,  Accent::Cyan,  beatRowParam(lane, BeatRowField::Volume), "beat/knob");
        b.add(tag + "Pitch", {485, y + 1, 35, 35}, SpriteKind::KnobRingAmber, Accent::Amber, beatRowParam(lane, BeatRowField::Pitch),  "beat/knob");
    }

    b.add("Beat.StepResolution", {708, 266, 77, 33},   SpriteKind::ButtonStop,   Accent::White, ParamId::Beat_StepResolution, "beat/btn", "{v}");
    b.add("Beat.PatternLength",  {964, 266, 104, 33},  SpriteKind::ButtonStop,   Accent::White, ParamId::Beat_PatternLength,  "beat/btn", "{v}");
    b.add("Beat.Swing",          {1170, 265, 36, 36},  SpriteKind::KnobRingCyan, Accent::Cyan,  ParamId::Beat_Swing,          "beat/knob");
    b.add("Beat.GenCountryTrap", {1318, 266, 404, 33}, SpriteKind::LaunchButton, Accent::Cyan,  ParamId::Beat_GenerateCountryTrap, "beat/btn",
          "ONE-CLICK BEAT GENERATE: COUNTRY-TRAP");
    b.add("Beat.VelocityAccent", {1707, 356, 132, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Beat_VelocityAccent, "beat/slider");
    b.add("Beat.RollFlam",       {1707, 418, 132, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Beat_RollFlam,       "beat/slider");
    b.add("Beat.Probability",    {1707, 481, 132, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Beat_Probability,    "beat/slider");
    b.add("Beat.Humanize",       {1707, 541, 132, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Beat_Humanize,       "beat/slider");

    // Piano roll header and side controls.
    b.add("Piano.Quantize", {1266, 597, 61, 32},  SpriteKind::KnobRingCyan, Accent::Cyan,  ParamId::Piano_Quantize, "beat/btn", "{v}");
    b.add("Piano.Draw",     {1348, 597, 93, 31},  SpriteKind::ButtonStop, Accent::Cyan,  ParamId::Piano_Tool, "beat/btn", "DRAW",  kSlotNone, 0.0f);
    b.add("Piano.Erase",    {1461, 599, 88, 28},  SpriteKind::ButtonStop, Accent::White, ParamId::Piano_Tool, "beat/btn", "ERASE", kSlotNone, 1.0f);
    b.add("Piano.Chord",    {1568, 599, 95, 28},  SpriteKind::ButtonStop, Accent::Amber, ParamId::Piano_Tool, "beat/btn", "CHORD", kSlotNone, 2.0f);
    b.add("Piano.Velocity", {1682, 598, 122, 29}, SpriteKind::ButtonStop, Accent::Cyan,  ParamId::Piano_Velocity, "beat/btn", "VELOCITY");
    b.add("Piano.Strum",    {1705, 673, 134, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Piano_Strum,    "beat/slider");
    b.add("Piano.Humanize", {1705, 727, 134, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Piano_Humanize, "beat/slider");
    b.add("Piano.Swing",    {1705, 781, 134, 20}, SpriteKind::SliderTrackH, Accent::Amber, ParamId::Piano_Swing,    "beat/slider");
    b.add("Piano.Arp",      {1703, 815, 136, 35}, SpriteKind::ButtonStop, Accent::Cyan,  ParamId::Piano_Arpeggiator,     "beat/btn", "ARPEGGIATOR");
    b.add("Piano.Extract",  {1703, 869, 135, 40}, SpriteKind::ButtonStop, Accent::Amber, ParamId::Piano_ExtractFromAudio, "beat/btn", "EXTRACT\nFROM AUDIO");
}

// ---- Tab 5 ACE-STEP STUDIO ------------------------------------------------

void buildAceTab(std::vector<ControlDecl>& out) {
    Builder b{out, Tab::AceStepStudio};
    addTopStrip(b, false);   // NEW / OPEN / SAVE up top; the rest sit in the bottom bar
    addEditButtons(b, 976);

    struct K { ParamId p; const char* n; Accent a; int cx; };
    const K knobs[4] = {
        {ParamId::Ace_InferenceSteps,     "InferenceSteps",     Accent::Cyan,  475},
        {ParamId::Ace_GuidanceScale,      "GuidanceScale",      Accent::Amber, 595},
        {ParamId::Ace_AudioCoverStrength, "AudioCoverStrength", Accent::Amber, 715},
        {ParamId::Ace_Duration,           "Duration",           Accent::Cyan,  838},
    };
    for (const auto& k : knobs)
        b.add(std::string("Ace.") + k.n, {k.cx - 36, 404, 72, 72}, SpriteKind::KnobRingCyan, k.a, k.p, "ace/knob");
    b.add("Ace.AudioInfluence", {100, 524, 292, 20}, SpriteKind::SliderTrackH, Accent::Green, ParamId::Ace_AudioInfluence, "ace/slider");

    struct T { ParamId p; const char* n; const char* l; int x, y, w; };
    const T tags[10] = {
        {ParamId::Ace_TagCountryTrap,     "CountryTrapCrossover",          "COUNTRY TRAP CROSSOVER",            100, 632, 205},
        {ParamId::Ace_TagDeeringBanjo,    "DeeringElectricBanjo",          "DEERING ELECTRIC BANJO",            315, 632, 200},
        {ParamId::Ace_TagSlideGuitar,     "AcousticSlideGuitar",           "ACOUSTIC SLIDE GUITAR",             525, 632, 195},
        {ParamId::Ace_TagFiddle,          "Fiddle",                        "FIDDLE",                            730, 632, 95},
        {ParamId::Ace_TagSub808,          "Deep808SubBass",                "DEEP 808 SUB BASS",                 100, 676, 175},
        {ParamId::Ace_TagTrapHats,        "TrapHiHats",                    "TRAP HI-HATS",                      285, 676, 140},
        {ParamId::Ace_TagNoSnare,         "NoSnare",                       "NO SNARE",                          435, 676, 120},
        {ParamId::Ace_TagNoPiano,         "NoPiano",                       "NO PIANO",                          565, 676, 120},
        {ParamId::Ace_TagMaleLeadVocal,   "CleanDryCloseMicMaleLeadVocal", "CLEAN DRY CLOSE-MIC MALE LEAD VOCAL", 100, 720, 330},
        {ParamId::Ace_TagNoBackingVocals, "NoBackingVocals",               "NO BACKING VOCALS",                 440, 720, 190},
    };
    for (const auto& t : tags)
        b.add(std::string("Ace.Tag.") + t.n, {t.x, t.y, t.w, 34}, SpriteKind::ButtonStop, Accent::Cyan, t.p, "ace/pill", t.l);

    b.add("Ace.Preset.CountryTrap",      {199, 780, 193, 35}, SpriteKind::ButtonStop, Accent::Cyan,  ParamId::Ace_PresetCountryTrap,      "ace/btn", "HEM COUNTRY-TRAP");
    b.add("Ace.Preset.InstrumentalOnly", {426, 779, 258, 36}, SpriteKind::ButtonStop, Accent::White, ParamId::Ace_PresetInstrumentalOnly, "ace/btn", "HEM INSTRUMENTAL ONLY");
    b.add("Ace.ClearTags",               {770, 780, 132, 35}, SpriteKind::ButtonStop, Accent::Amber, ParamId::Ace_ClearTags,              "ace/btn", "CLEAR TAGS");
    b.add("Ace.LaunchArrangementTask",   {92, 836, 250, 66},  SpriteKind::LaunchButton, Accent::Amber, ParamId::Ace_LaunchArrangementTask, "ace/gold", "LAUNCH LOCAL\nARRANGEMENT TASK");

    // All 13 stem rows are on the plate: each row's fader cap rides the
    // plate's slot, and its IMPORT box pulls that stem onto the timeline.
    for (int i = 0; i < 13; ++i) {
        const int y = layout::kAceStemY[static_cast<std::size_t>(i)];
        const ParamId fp = static_cast<ParamId>(static_cast<int>(ParamId::Ace_Stem1_Fader)  + i * 2);
        const ParamId ip = static_cast<ParamId>(static_cast<int>(ParamId::Ace_Stem1_Import) + i * 2);
        b.add("Ace.Stem" + std::to_string(i + 1) + ".Fader",  {1586, y - 1, 100, 22}, SpriteKind::SliderTrackH, Accent::Cyan, fp, "cap:ace/slider_cap");
        b.add("Ace.Stem" + std::to_string(i + 1) + ".Import", {1771, y, 69, 20},       SpriteKind::ButtonStop,   Accent::Amber, ip, "ace/btn", "IMPORT");
    }
    // FULL MIXDOWN (MASTER) row: the master volume on its slider (the box
    // at the end of the row shows its level; row 13 imports the full mix).
    b.add("Ace.Mixdown.Volume", {1586, layout::kAceMasterRowY - 1, 100, 22}, SpriteKind::SliderTrackH, Accent::Cyan, ParamId::Track_MasterFader, "cap:ace/slider_cap");
    b.add("File.ImportStems",     {986, 841, 189, 39},  SpriteKind::ButtonStop,   Accent::Cyan,  ParamId::FileImportStems,  "ace/btn", "IMPORT STEMS");
    b.add("File.BounceMaster",    {1208, 841, 128, 39}, SpriteKind::ButtonStop,   Accent::Amber, ParamId::FileBounceMaster, "ace/btn", "BOUNCE");
    b.add("File.ExportStems",     {1368, 841, 141, 39}, SpriteKind::ButtonStop,   Accent::Amber, ParamId::FileExportStems,  "ace/btn", "EXPORT STEMS");
    b.add("Ace.ImportAll13Stems", {1542, 841, 274, 39}, SpriteKind::LaunchButton, Accent::Amber, ParamId::Ace_ImportAllStems, "ace/btn", "IMPORT ALL 13 STEMS");
}

bool isKnobSprite(SpriteKind k) noexcept {
    return k == SpriteKind::KnobCap      || k == SpriteKind::KnobRingCyan ||
           k == SpriteKind::KnobRingAmber || k == SpriteKind::KnobRingGreen;
}

} // namespace

int whiteKeyNote(int whiteIndex) noexcept {
    static constexpr int kOffsets[7] = {0, 2, 4, 5, 7, 9, 11};
    return kKeyboardLowNote + (whiteIndex / 7) * 12 + kOffsets[whiteIndex % 7];
}

int blackKeyNote(int spot) noexcept {
    // The gap after C, D, F, G, A holds a black key; after E and B none.
    static constexpr int kOffsets[7] = {1, 3, -1, 6, 8, 10, -1};
    const int off = kOffsets[spot % 7];
    return off < 0 ? -1 : kKeyboardLowNote + (spot / 7) * 12 + off;
}

ParamId resolveParam(const ControlDecl& c, const ParamBus& bus) noexcept {
    // ACE-Step stem rows: row `slot` of the selected stem bank.
    if (c.slot >= 0 && static_cast<int>(c.param) >= static_cast<int>(ParamId::Ace_Stem1_Fader) &&
        static_cast<int>(c.param) <= static_cast<int>(ParamId::Ace_Stem13_Import)) {
        const int bank = std::clamp(static_cast<int>(std::lround(bus.get(ParamId::Ace_StemBankSelect))), 0, 1);
        const int stem = bank * 7 + c.slot;
        if (stem >= 13) return ParamId::None;
        const int isImport = (static_cast<int>(c.param) - static_cast<int>(ParamId::Ace_Stem1_Fader)) % 2;
        return static_cast<ParamId>(static_cast<int>(ParamId::Ace_Stem1_Fader) + stem * 2 + isImport);
    }
    if (c.slot == kSlotNone || !isMixerParam(c.param)) return c.param;
    const MixerField field = mixerFieldOf(c.param);
    int strip = 0;
    if (c.slot == kSlotSelectedTrack) {
        strip = bus.selectedChannel();
    } else {
        const int bank = std::clamp(
            static_cast<int>(std::lround(bus.get(ParamId::Mixer_BankSelect))),
            0, kMixerBanks - 1);
        strip = bank * kMixerVisibleStrips + c.slot;
        if (strip >= kMixerStrips) return ParamId::None;
        if (strip < kMixerChannels) strip = bus.channelOfRow(strip);
    }
    return mixerParam(strip, field);
}

ControlKind controlKind(const ControlDecl& c) noexcept {
    const ParamSpec spec = paramSpec(c.param);
    if (!spec.known) return ControlKind::None;
    switch (spec.type) {
        case ParamType::Trigger: return ControlKind::Momentary;
        case ParamType::Toggle:  return ControlKind::Toggle;
        case ParamType::Radio:   return ControlKind::Radio;
        case ParamType::Gate:    return ControlKind::Gate;
        case ParamType::Continuous:
        case ParamType::Stepped:
            if (isKnobSprite(c.sprite))                  return ControlKind::Knob;
            if (c.sprite == SpriteKind::FaderCapVert)    return ControlKind::FaderVert;
            if (c.sprite == SpriteKind::SliderTrackH ||
                c.sprite == SpriteKind::SliderCapHoriz)  return ControlKind::SliderHoriz;
            // A stepped value on a button steps through its values.
            return spec.type == ParamType::Stepped ? ControlKind::Cycle
                                                   : ControlKind::None;
    }
    return ControlKind::None;
}

int controlTravelPx(const ControlDecl& c) noexcept {
    switch (controlKind(c)) {
        case ControlKind::Knob:        return kKnobTravelPx;
        case ControlKind::FaderVert:   return std::max(1, c.rect.h - kFaderCapLength);
        case ControlKind::SliderHoriz: return std::max(1, c.rect.w - kSliderCapLength);
        default:                       return 0;
    }
}

const ControlDecl* controlManifest(std::size_t& countOut) noexcept {
    static std::vector<ControlDecl> table;
    static std::once_flag once;
    std::call_once(once, [] {
        buildArrangeTab   (table);
        buildMixerTab     (table);
        buildInstrumentTab(table);
        buildBeatTab      (table);
        buildAceTab       (table);
    });
    countOut = table.size();
    return table.data();
}

std::size_t countControlsOnTab(Tab t) noexcept {
    std::size_t n = 0;
    const auto* p = controlManifest(n);
    std::size_t cnt = 0;
    for (std::size_t i = 0; i < n; ++i)
        if (p[i].tab == t) ++cnt;
    return cnt;
}

} // namespace hem::ui
