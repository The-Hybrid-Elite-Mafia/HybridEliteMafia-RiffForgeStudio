// Hybrid Elite Mafia -- RiffForge Studio
// Headless CI harness: boots the engines, paints each tab into a PNG,
// runs a short audio block through the mixer, and writes a verification
// summary. On Windows a GLFW/ImGui layer will wrap these same primitives
// into a real 60 Hz UI; this binary is the one the Linux sandbox runs.

#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "ui/Renderer.hpp"
#include "ui/FaceFeed.hpp"
#include "ui/PixelBuffer.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/Theme.hpp"
#include "audio/AudioIo.hpp"
#include "project/ProjectCommands.hpp"
#include "vst/Vst3Scanner.hpp"

#ifdef HEM_BUILD_UI
#  include "ui/App.hpp"
#endif

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    // The VST3 scanner restarts this same program as a short-lived helper
    // to load one plugin at a time, so a plugin that crashes on load cannot
    // take the studio down. When that is why we were started, do only that.
    if (int probeExit = 0; hem::vst::runProbeIfRequested(argc, argv, probeExit))
        return probeExit;

    std::string root = (argc > 1) ? argv[1] : ".";
    // Started from a shortcut or the Start menu the current folder may not
    // be the install folder: find the faceplates next to the program.
    if (argc <= 1 && argv && argv[0]) {
        std::error_code ec;
        if (!std::filesystem::exists(std::filesystem::path(root) / "faceplates", ec)) {
            const auto exeDir = std::filesystem::absolute(argv[0], ec).parent_path();
            if (!ec && std::filesystem::exists(exeDir / "faceplates", ec)) root = exeDir.string();
        }
    }
    std::string facesDir = root + "/faceplates";
    std::string outDir   = root + "/build/snapshots";

#ifdef HEM_BUILD_UI
    // Full GUI build: open a GLFW window, play through miniaudio.
    hem::ui::App app(facesDir);
    if (!app.init()) {
        std::fprintf(stderr, "[main] App::init failed, falling back to headless\n");
    } else {
        return app.run();
    }
#endif

    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);

    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue(48000.0);
    glue.sync(bus);

    hem::ui::Renderer   renderer(facesDir);
    renderer.ensureAssetsLoaded();

    const hem::ui::Tab tabs[] = {
        hem::ui::Tab::ArrangeRiffLab,
        hem::ui::Tab::ConsoleMixer,
        hem::ui::Tab::InstrumentForge,
        hem::ui::Tab::BeatPianoRoll,
        hem::ui::Tab::AceStepStudio,
    };
    const char* names[] = {
        "tab1_arrange", "tab2_mixer", "tab3_instrument",
        "tab4_beat",    "tab5_ace"
    };

    hem::ui::PixelBuffer fb(hem::ui::kCanvasWidth, hem::ui::kCanvasHeight);
    hem::ui::FaceFeed feed;
    std::vector<hem::ui::DrawOp> ops;
    for (int i = 0; i < 5; ++i) {
        // Controls, then the live faceplate (readouts, meters, names).
        renderer.buildDrawList(tabs[i], bus, ops);
        feed.update(glue, bus, tabs[i], 0.016);
        hem::ui::appendFace(renderer, feed.state(), bus, ops);
        renderer.execute(ops, fb);
        const std::string path = outDir + "/" + names[i] + ".png";
        if (!fb.saveToPng(path)) {
            std::fprintf(stderr, "[main] failed to save %s\n", path.c_str());
        } else {
            std::printf("[main] wrote %s (%d x %d)\n", path.c_str(), fb.width(), fb.height());
        }
    }

    // Run a short audio block so we exercise the audio path too.
    hem::audio::AudioIo io(48000.0, 512, glue, bus);
    std::vector<float> out(1024 * 10, 0.0f);
    for (int b = 0; b < 10; ++b) {
        io.processBlock(nullptr, out.data() + b * 1024);
    }
    float peak = 0.0f;
    for (float s : out) peak = std::max(peak, std::fabs(s));
    std::printf("[main] audio: %llu frames processed, peak = %.3f\n",
                static_cast<unsigned long long>(io.framesWritten()),
                static_cast<double>(peak));

    // Demonstrate the file-op pipeline: fire a bounce and show the path.
    glue.editBeatPattern()->row(hem::midi::DrumLane::Deep808Sub).steps[0].on = true;
    bus.fire(hem::ui::ParamId::FileBounceMaster);
    const std::string msg = hem::project::dispatchFileCommands(
        glue, bus, root + "/build/projects");
    if (!msg.empty()) std::printf("%s\n", msg.c_str());

    std::puts("[main] done.");
    return 0;
}
