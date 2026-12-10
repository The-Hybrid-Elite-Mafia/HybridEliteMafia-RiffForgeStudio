// Session gates: record-arm decides where a take lands, the mixer and stem
// bank buttons decide what the on-screen strips drive.
#include "TestKit.hpp"
#include "FakeAceServer.hpp"
#include "audio/AudioIo.hpp"
#include "project/ProjectCommands.hpp"
#include "ui/ControlInput.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <cmath>
#include <string>
#include <vector>

namespace hem::test {
namespace {

using namespace hem::ui;
constexpr double kSr = 48000.0;
constexpr std::size_t kBlock = 512;

const ControlDecl* named(std::string_view n) {
    std::size_t c = 0; const auto* m = controlManifest(c);
    for (std::size_t i = 0; i < c; ++i) if (m[i].name == n) return &m[i];
    return nullptr;
}
void clickOn(ParamBus& bus, const ControlDecl* d) {
    ControlInput in(bus);
    in.press(d->tab, d->rect.x + d->rect.w / 2, d->rect.y + d->rect.h / 2);
    in.release();
}

// Record 1 s of a 440 Hz tone with channel `armed` (or none) armed.
int recordInto(int armed) {
    ParamBus bus;
    EngineGlue glue(kSr);
    hem::audio::AudioIo io(kSr, kBlock, glue, bus);
    hem::midi::BeatPattern e; e.clear(); glue.setBeatPattern(e);
    glue.timeline().addTrack("one");
    if (armed >= 0) bus.set(mixerParam(armed, MixerField::RecArm), 1.0f);
    bus.fire(ParamId::TransportRecord);
    glue.sync(bus);
    std::vector<float> in(kBlock * 2), out(kBlock * 2);
    double ph = 0.0;
    for (int b = 0; b < 94; ++b) {
        for (std::size_t i = 0; i < kBlock; ++i) {
            const float v = static_cast<float>(0.3 * std::sin(ph)); ph += 2 * 3.14159265358979 * 440.0 / kSr;
            in[2 * i] = v; in[2 * i + 1] = v;
        }
        glue.sync(bus);
        io.processBlock(in.data(), out.data());
        hem::project::commitLiveTake(glue, bus, io.capture());
    }
    bus.fire(ParamId::TransportStop);
    glue.sync(bus);
    hem::project::commitLiveTake(glue, bus, io.capture());
    for (int t = 0; t < glue.timeline().numTracks(); ++t)
        if (!glue.timeline().track(t).clips().empty()) return t;
    return -1;
}

void gate_RecordArmPicksTheTrack() {
    const int onThree = recordInto(2);
    const int none    = recordInto(-1);
    check(onThree == 2 && none == -1,
          "REC ARM: a take lands on the armed channel's track (channel 3 -> track 3); nothing armed = no take",
          "armed ch3 -> track " + std::to_string(onThree + 1) + ", unarmed -> " +
          (none < 0 ? std::string("no take") : "track " + std::to_string(none + 1)));
}

void gate_BankButtonsRouteTheStrips() {
    ParamBus bus;
    const ControlDecl* fader = named("Mixer.Ch1.Fader");
    const ControlDecl* bank2 = named("Mixer.Bank.CH9-16");
    const ControlDecl* bank1 = named("Mixer.Bank.CH1-8");
    if (!fader || !bank2 || !bank1) {
        check(false, "Mixer bank: controls found in the manifest");
        return;
    }
    const ParamId first = resolveParam(*fader, bus);
    clickOn(bus, bank2);
    const ParamId second = resolveParam(*fader, bus);
    clickOn(bus, bank1);
    const ParamId back = resolveParam(*fader, bus);
    check(first == mixerParam(0, MixerField::Fader) && second == mixerParam(8, MixerField::Fader) && back == first,
          "Mixer BANK buttons: the first on-screen fader drives channel 1, then channel 9, then channel 1 again");
}

void gate_AceStudioStems() {
    using hem::ai::AceJobs;
    namespace fa = hem::test::fakeace;
    fa::install();
    const std::string dir = "build/_ace_gate";
    ParamBus bus;
    EngineGlue glue(kSr);
    auto frame = [&]() { glue.sync(bus); return hem::project::dispatchFileCommands(glue, bus, dir); };

    // The request knobs change what LAUNCH would send.
    const std::string before = hem::project::aceRequestSummary(glue, bus);
    bus.set(ParamId::Ace_InferenceSteps, 60.0f);
    bus.set(ParamId::Ace_GuidanceScale, 9.0f);
    bus.set(ParamId::Ace_Duration, 120.0f);
    const std::string after = hem::project::aceRequestSummary(glue, bus);
    check(before != after && after.find("steps=60") != std::string::npos &&
          after.find("duration=120s") != std::string::npos,
          "ACE knobs: steps, guidance and duration change the request LAUNCH sends", after);

    // No song yet: a stem IMPORT says so.
    bus.fire(ParamId::Ace_Stem1_Import);
    const std::string early = frame();
    check(early.find("LAUNCH first") != std::string::npos, "ACE stem IMPORT before a song: says to LAUNCH first", early);

    // LAUNCH -> the song lands on row 13; IMPORT 13 puts it on a track.
    bus.fire(ParamId::Ace_LaunchArrangementTask);
    frame();
    glue.aceJobs().settle();
    frame();
    bus.fire(ParamId::Ace_Stem13_Import);
    const std::string mix = frame();
    const int mixTrack = glue.aceJobs().stem(AceJobs::kMixRow).importedTrack;
    check(mixTrack >= 0 && !glue.timeline().track(mixTrack).clips().empty(),
          "ACE: the generated song imports onto a track at Bar 1", mix);

    // Stem 1 IMPORT -> an extract task for VOCALS from the song, then imported.
    bus.fire(ParamId::Ace_Stem1_Import);
    const std::string asked = frame();
    glue.aceJobs().settle();
    const std::string landed = frame();
    const std::string body = fa::lastBody();
    const int vocTrack = glue.aceJobs().stem(0).importedTrack;
    check(fa::fieldOf(body, "task_type") == "extract" &&
          fa::fieldOf(body, "instruction") == "Extract the VOCALS track from the audio:" &&
          body.find("name=\"src_audio\"") != std::string::npos && vocTrack >= 0,
          "ACE stem IMPORT: pulls the stem out of the song (extract VOCALS) and imports it", asked + " | " + landed);

    // The row's fader drives that track's channel fader.
    bus.set(ParamId::Ace_Stem1_Fader, 0.3f);
    frame();
    check(std::fabs(bus.get(mixerParam(vocTrack, MixerField::Fader)) - 0.3f) < 1e-6f,
          "ACE stem fader: moves the imported stem's channel fader");

    // IMPORT ALL: every remaining stem is pulled and lands on its own track.
    const int tracksBefore = glue.timeline().numTracks();
    bus.fire(ParamId::Ace_ImportAllStems);
    frame();
    for (int i = 0; i < 20 && glue.aceJobs().busy(); ++i) { glue.aceJobs().settle(); frame(); }
    frame();
    check(glue.timeline().numTracks() - tracksBefore == 11,
          "ACE IMPORT ALL: the other 11 stems each land on their own track (nothing imported twice)",
          std::to_string(glue.timeline().numTracks() - tracksBefore) + " new tracks");

    // STEM BANK: the same rows show stems 8-13.
    const ControlDecl* row1 = named("Ace.Stem1.Fader");
    const ParamId bank1 = resolveParam(*row1, bus);
    clickOn(bus, named("Ace.StemBank.Select8to13"));
    const ParamId bank2 = resolveParam(*row1, bus);
    check(bank1 == ParamId::Ace_Stem1_Fader && bank2 == ParamId::Ace_Stem8_Fader &&
          resolveParam(*named("Ace.Stem7.Fader"), bus) == ParamId::None,
          "ACE STEM BANK: the rows switch to stems 8-13 (row 7 empty in bank 2)");
    fa::remove();
}

} // namespace

void runSessionGates() {
    gate_RecordArmPicksTheTrack();
    gate_BankButtonsRouteTheStrips();
    gate_AceStudioStems();
}

} // namespace hem::test
