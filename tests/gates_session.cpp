// Session gates: record-arm decides where a take lands, the mixer and stem
// bank buttons decide what the on-screen strips drive.
#include "TestKit.hpp"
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

} // namespace

void runSessionGates() {
    gate_RecordArmPicksTheTrack();
    gate_BankButtonsRouteTheStrips();
}

} // namespace hem::test
