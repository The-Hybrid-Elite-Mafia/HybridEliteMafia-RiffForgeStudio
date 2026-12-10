#include "ui/App.hpp"

#ifdef HEM_BUILD_UI

#include "ui/ControlInput.hpp"
#include "ui/GpuCompositor.hpp"
#include "ui/HitTest.hpp"
#include "ui/PianoRollView.hpp"
#include "ui/Theme.hpp"
#include "audio/AudioIo.hpp"
#include "audio/DeviceManager.hpp"
#include "project/ProjectCommands.hpp"
#include "project/PluginSlots.hpp"
#include "vst/Vst3Plugin.hpp"
#include "vst/Vst3Scanner.hpp"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

#ifdef _WIN32
#  include <windows.h>
#  define GLFW_EXPOSE_NATIVE_WIN32
#  include <GLFW/glfw3native.h>
#endif
#include <GL/gl.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <optional>

namespace hem::ui {

struct App::Impl {
    GLFWwindow*                 window = nullptr;
    unsigned int                tex    = 0;
    hem::ui::ParamBus           bus;
    std::unique_ptr<hem::ui::EngineGlue> glue;
    std::unique_ptr<hem::ui::Renderer>   renderer;
    hem::ui::PixelBuffer        fb;
    // GPU path (default): every plate/sprite uploaded once, frame built on
    // the graphics card. CPU path: the old paint-everything-then-upload,
    // kept as the fallback and for side-by-side timing (F8 switches).
    hem::ui::GpuCompositor      gpu;
    std::vector<hem::ui::DrawOp> ops;
    bool                        useGpu = false;
    bool                        prevF8 = false;
    // Rolling UI timing, shown in the top bar.
    double                      buildMsAvg = 0.0;   // building the frame (CPU time)
    double                      frameMsAvg = 0.0;   // whole loop, window to window
    std::chrono::steady_clock::time_point lastFrame{};
    hem::ui::Tab                currentTab = hem::ui::Tab::ArrangeRiffLab;
    std::unique_ptr<hem::audio::AudioIo>        io;
    std::unique_ptr<hem::audio::DeviceManager>  devices;
    bool                        showDevicePanel = false;
    hem::ui::ControlInput       input{bus};
    hem::ui::PianoRollEditor    roll;           // Tab 4 note grid
    bool                        rollDrag = false;
    bool                        prevMouseDown = false;
    bool                        prevRightDown = false;
    double                      scrollNotches = 0.0;   // from the GLFW scroll callback
    std::string                 projectDir   = "./projects";
    std::string                 statusLine;

    // VST3 plugin picker (Track Inspector slot buttons).
    bool                        pickerOpen = false;
    int                         pickChannel = 0;
    int                         pickSlot    = 0;
    int                         pickSel     = -1;
    std::future<hem::vst::ScanReport>   scanJob;
    std::optional<hem::vst::ScanReport> scan;
};

namespace {
// Where the VST3 scan cache lives: the user's app-data folder.
std::filesystem::path vst3CachePath() {
#ifdef _WIN32
    const char* base = std::getenv("APPDATA");
    std::filesystem::path dir = base ? std::filesystem::path(base) : std::filesystem::path(".");
    dir /= "HybridEliteMafia";
    dir /= "RiffForgeStudio";
#else
    const char* home = std::getenv("HOME");
    std::filesystem::path dir = home ? std::filesystem::path(home) / ".config" / "riffforge" : std::filesystem::path(".");
#endif
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir / "vst3_cache.json";
}

std::future<hem::vst::ScanReport> startScan(bool rescan) {
    hem::vst::ScanOptions o;
    o.cacheFile       = vst3CachePath();
    o.probeExecutable = hem::vst::currentExecutablePath();   // a crashing plugin can't take the app down
    return std::async(std::launch::async, [o, rescan] {
        return rescan ? hem::vst::rescanVst3(o) : hem::vst::scanVst3(o);
    });
}
} // namespace

App::App(std::string faceplatesRoot)
    : impl_(std::make_unique<Impl>()), facesDir_(std::move(faceplatesRoot)) {}

App::~App() {
    if (impl_->devices) impl_->devices->close();
    if (impl_->tex)     glDeleteTextures(1, &impl_->tex);
    if (impl_->window)  impl_->gpu.shutdown();   // context is still current here
    if (impl_->window) {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        glfwDestroyWindow(impl_->window);
        glfwTerminate();
    }
}

bool App::init() {
    if (!glfwInit()) return false;
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
#if defined(__APPLE__)
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#endif
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    impl_->window = glfwCreateWindow(
        hem::ui::kCanvasWidth, hem::ui::kCanvasHeight,
        "Hybrid Elite Mafia -- RiffForge Studio", nullptr, nullptr);
    if (!impl_->window) { glfwTerminate(); return false; }
    glfwMakeContextCurrent(impl_->window);
    glfwSwapInterval(1);

    // Installed before ImGui's backend, which chains to it.
    glfwSetWindowUserPointer(impl_->window, impl_.get());
    glfwSetScrollCallback(impl_->window, [](GLFWwindow* w, double, double dy) {
        if (auto* self = static_cast<Impl*>(glfwGetWindowUserPointer(w)))
            self->scrollNotches += dy;
    });

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui_ImplGlfw_InitForOpenGL(impl_->window, true);
    ImGui_ImplOpenGL3_Init("#version 150");

    impl_->glue      = std::make_unique<hem::ui::EngineGlue>(48000.0);
    impl_->renderer  = std::make_unique<hem::ui::Renderer>(facesDir_);
    impl_->renderer->ensureAssetsLoaded();
    impl_->fb.resize(hem::ui::kCanvasWidth, hem::ui::kCanvasHeight);

    impl_->io      = std::make_unique<hem::audio::AudioIo>(
        48000.0, 512, *impl_->glue, impl_->bus);
    impl_->devices = std::make_unique<hem::audio::DeviceManager>(*impl_->io);
#ifdef _WIN32
    impl_->devices->setNativeWindowHandle(glfwGetWin32Window(impl_->window));
#endif
    // Open the device Steven last chose (ASIO F-5A, WASAPI, ...), or the
    // system default if there is none or it is gone.
    const auto rep = impl_->devices->openSavedOrDefault(impl_->projectDir);
    impl_->io->setDeviceLatency(rep.inputLatencyFrames, rep.outputLatencyFrames);
    impl_->statusLine = rep.ok
        ? "[AUDIO] " + rep.backendName + ": " + rep.deviceName + " @ "
          + std::to_string(rep.sampleRate) + " Hz, " + std::to_string(rep.bufferFrames)
          + "-frame buffer" + (rep.message.empty() ? "" : " (" + rep.message + ")")
        : "[AUDIO] no device: " + rep.error + " (silent)";

    glGenTextures(1, &impl_->tex);
    glBindTexture(GL_TEXTURE_2D, impl_->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    // Hand every plate and sprite to the graphics card once.
    impl_->useGpu = impl_->gpu.init(*impl_->renderer, [](const char* name) -> void* {
        return reinterpret_cast<void*>(glfwGetProcAddress(name));
    });
    if (!impl_->useGpu)
        impl_->statusLine = "[UI] GPU drawing unavailable (" + impl_->gpu.error() +
                            "), using the CPU painter";
    return true;
}

void App::drawPluginPicker() {
    ImGui::SetNextWindowSize(ImVec2(560, 460), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(120, 120), ImGuiCond_FirstUseEver);
    char title[96];
    std::snprintf(title, sizeof title, "Plugin for track %d, slot %d###vst3picker",
                  impl_->pickChannel + 1, impl_->pickSlot + 1);
    if (!ImGui::Begin(title, &impl_->pickerOpen)) { ImGui::End(); return; }
    if (impl_->scanJob.valid()) {
        ImGui::TextUnformatted("Looking through your VST3 folders...");
        ImGui::TextUnformatted("(the first time can take a minute; after that it is instant)");
        ImGui::End();
        return;
    }
    if (!impl_->scan) { ImGui::End(); return; }
    const auto plugins = impl_->scan->plugins();
    ImGui::Text("%d effect(s) found.  Double-click one to load it.", static_cast<int>(
        std::count_if(plugins.begin(), plugins.end(), [](const auto& d) { return !d.isInstrument; })));
    ImGui::BeginChild("##list", ImVec2(0, -70), true);
    for (int i = 0; i < static_cast<int>(plugins.size()); ++i) {
        const auto& d = plugins[static_cast<std::size_t>(i)];
        if (d.isInstrument) continue;   // insert slots take effects
        const std::string label = d.name + "   (" + d.vendor + ")";
        if (ImGui::Selectable(label.c_str(), impl_->pickSel == i, ImGuiSelectableFlags_AllowDoubleClick)) {
            impl_->pickSel = i;
            if (ImGui::IsMouseDoubleClicked(0)) {
                impl_->statusLine = hem::project::loadPluginIntoSlot(*impl_->glue, impl_->pickChannel,
                                                                      impl_->pickSlot, d.modulePath, d.classUid);
                impl_->pickerOpen = false;
            }
        }
    }
    ImGui::EndChild();
    const bool canLoad = impl_->pickSel >= 0 && impl_->pickSel < static_cast<int>(plugins.size());
    if (ImGui::Button("Load") && canLoad) {
        const auto& d = plugins[static_cast<std::size_t>(impl_->pickSel)];
        impl_->statusLine = hem::project::loadPluginIntoSlot(*impl_->glue, impl_->pickChannel,
                                                              impl_->pickSlot, d.modulePath, d.classUid);
        impl_->pickerOpen = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("Rescan VST3 folders")) { impl_->scan.reset(); impl_->scanJob = startScan(true); }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) impl_->pickerOpen = false;
    const auto fails = impl_->scan->failures();
    if (!fails.empty())
        ImGui::Text("%d plugin file(s) could not be loaded (see vst3_cache.json).", static_cast<int>(fails.size()));
    ImGui::TextUnformatted("Right-click a full slot to empty it. Click it to open the plugin's window.");
    ImGui::End();
}

void App::drawDevicePanel() {
    auto& dm = *impl_->devices;
    ImGui::SetNextWindowSize(ImVec2(460, 0), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(80, 80), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Audio Device", &impl_->showDevicePanel)) { ImGui::End(); return; }

    const auto& st = dm.status();
    ImGui::Text("Now playing: %s", st.ok ? st.deviceName.c_str() : "(none)");
    if (st.ok) {
        ImGui::Text("%s  %d Hz  %d-frame buffer", st.backendName.c_str(),
                    st.sampleRate, st.bufferFrames);
        ImGui::Text("Latency: %.1f ms out, %.1f ms in%s",
                    1000.0 * st.outputLatencyFrames / std::max(1, st.sampleRate),
                    1000.0 * st.inputLatencyFrames  / std::max(1, st.sampleRate),
                    st.latencyReportedByDriver ? " (from the driver)" : " (estimated)");
        if (st.spec.backend == hem::audio::DeviceBackend::Asio) {
            ImGui::SameLine();
            if (ImGui::SmallButton("ASIO Panel")) dm.showAsioControlPanel();
        }
    }

    ImGui::Separator();
    ImGui::TextUnformatted("Output device (click to switch):");
    const auto outs = dm.listOutputDevices();
    for (const auto& d : outs) {
        const bool current = st.ok && d.id == st.spec.deviceId &&
                             d.backend == st.spec.backend;
        std::string label = std::string(hem::audio::deviceBackendLabel(d.backend)) +
                            "  |  " + d.name + (d.isDefault ? "  (default)" : "");
        if (ImGui::Selectable(label.c_str(), current)) {
            auto spec = hem::audio::DeviceManager::specFor(d);
            spec.inputChannels = impl_->io->inputChannels();
            const auto rep = dm.open(spec);
            impl_->io->setDeviceLatency(rep.inputLatencyFrames, rep.outputLatencyFrames);
            if (rep.ok) {
                std::string err;
                hem::audio::DeviceManager::saveSpec(impl_->projectDir, rep.spec, err);
                impl_->statusLine = "[AUDIO] " + rep.backendName + ": " + rep.deviceName
                                  + (rep.message.empty() ? "" : " (" + rep.message + ")");
            } else {
                impl_->statusLine = "[AUDIO] could not open " + d.name + ": " + rep.error;
            }
        }
    }
    ImGui::End();
}

int App::run() {
    if (!impl_->window) return 1;
    while (!quit_ && !glfwWindowShouldClose(impl_->window)) {
        glfwPollEvents();

        // UI-side sync
        impl_->glue->sync(impl_->bus);

        // An ASIO driver can ask to be reopened (reset, buffer-size or
        // sample-rate change, device unplugged). Honour it here, on the UI
        // thread, and refresh the record-latency compensation.
        if (impl_->devices) {
            if (impl_->devices->pollReopenRequest()) {
                const auto rep = impl_->devices->reopen();
                impl_->io->setDeviceLatency(rep.inputLatencyFrames, rep.outputLatencyFrames);
                impl_->statusLine = rep.ok
                    ? "[AUDIO] reopened " + rep.deviceName + " @ "
                      + std::to_string(rep.bufferFrames) + " frames"
                    : "[AUDIO] reopen failed: " + rep.error;
            } else if (impl_->devices->pollLatencyChange()) {
                const auto& r = impl_->devices->status();
                impl_->io->setDeviceLatency(r.inputLatencyFrames, r.outputLatencyFrames);
            }
        }

        // Track Inspector VST3 slots: an empty slot opens the plugin list,
        // a full one opens/closes the plugin's own window.
        if (const auto click = hem::project::takeSlotClick(*impl_->glue, impl_->bus); click.channel >= 0) {
            if (click.wantsPicker) {
                impl_->pickerOpen  = true;
                impl_->pickChannel = click.channel;
                impl_->pickSlot    = click.slot;
                impl_->pickSel     = -1;
                if (!impl_->scan && !impl_->scanJob.valid()) impl_->scanJob = startScan(false);
            } else {
                impl_->statusLine = click.status;
            }
        }
        if (impl_->scanJob.valid() &&
            impl_->scanJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            impl_->scan = impl_->scanJob.get();
        // Plugins' own windows and parameter updates.
        for (int ch = 0; ch < hem::ui::kMixerChannels; ++ch) impl_->glue->channelInserts(ch).idle();

        // Top-strip file ops: BOUNCE MASTER / SAVE / OPEN / NEW / IMPORT.
        auto cmd = hem::project::dispatchFileCommands(
            *impl_->glue, impl_->bus, impl_->projectDir);
        if (!cmd.empty()) impl_->statusLine = std::move(cmd);
        if (auto st = impl_->glue->takeStatus(); !st.empty()) impl_->statusLine = std::move(st);

        // Auto-commit live take on REC -> any-other-state transition.
        if (impl_->io) {
            auto st = hem::project::commitLiveTake(*impl_->glue, impl_->bus, impl_->io->capture());
            if (!st.empty()) impl_->statusLine = std::move(st);
        }

        // F8 switches GPU <-> CPU drawing, to compare speed on this PC.
        const bool f8 = glfwGetKey(impl_->window, GLFW_KEY_F8) == GLFW_PRESS;
        if (f8 && !impl_->prevF8 && impl_->gpu.ready()) impl_->useGpu = !impl_->useGpu;
        impl_->prevF8 = f8;

        // Build the current tab's frame.
        const auto t0 = std::chrono::steady_clock::now();
        unsigned int frameTex = impl_->tex;
        impl_->renderer->buildDrawList(impl_->currentTab, impl_->bus, impl_->ops);
        if (impl_->currentTab == hem::ui::Tab::BeatPianoRoll) {
            // The piano-roll grid, its notes and the playhead.
            const auto& tp = impl_->glue->transport();
            const double bpm = std::max(30.0, static_cast<double>(impl_->bus.get(hem::ui::ParamId::SessionBpm)));
            const double tick = static_cast<double>(tp.positionSamples()) /
                (impl_->glue->sampleRate() * 60.0 / bpm / hem::midi::kTicksPerQuarter);
            impl_->roll.appendDrawOps(impl_->glue->pianoRoll(), impl_->glue->rollLoopTicks(),
                                      tp.state() == hem::Transport::State::Stopped ? -1.0 : tick,
                                      impl_->ops);
        }
        if (impl_->useGpu) {
            // GPU: the graphics card assembles the picture from art it
            // already holds; only the list of quads is sent.
            impl_->gpu.render(impl_->ops);
            frameTex = impl_->gpu.frameTexture();
        } else {
            // CPU: paint all 1920x1080 pixels, then upload ~8 MB.
            impl_->renderer->execute(impl_->ops, impl_->fb);
            glBindTexture(GL_TEXTURE_2D, impl_->tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                         impl_->fb.width(), impl_->fb.height(),
                         0, GL_RGBA, GL_UNSIGNED_BYTE, impl_->fb.data());
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double buildMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double frameMs = impl_->lastFrame.time_since_epoch().count() == 0 ? 0.0
            : std::chrono::duration<double, std::milli>(t1 - impl_->lastFrame).count();
        impl_->lastFrame  = t1;
        impl_->buildMsAvg = impl_->buildMsAvg * 0.95 + buildMs * 0.05;
        if (frameMs > 0.0) impl_->frameMsAvg = impl_->frameMsAvg * 0.95 + frameMs * 0.05;

        // Mouse input -> HitTest -> ParamBus
        double mx, my;
        glfwGetCursorPos(impl_->window, &mx, &my);
        int winW, winH;
        glfwGetFramebufferSize(impl_->window, &winW, &winH);
        const double cx = mx * static_cast<double>(hem::ui::kCanvasWidth) /
                           static_cast<double>(winW ? winW : 1);
        const double cy = my * static_cast<double>(hem::ui::kCanvasHeight) /
                           static_cast<double>(winH ? winH : 1);
        bool down = glfwGetMouseButton(impl_->window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
        bool rdown = glfwGetMouseButton(impl_->window, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS;
        hem::ui::PointerMods mods;
        mods.fine = glfwGetKey(impl_->window, GLFW_KEY_LEFT_SHIFT)  == GLFW_PRESS ||
                    glfwGetKey(impl_->window, GLFW_KEY_RIGHT_SHIFT) == GLFW_PRESS;
        // A click on one of the app's pop-up windows (plugin list, audio
        // device) is not a click on the faceplate underneath.
        if (ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse && !impl_->prevMouseDown) {
            down = false;
            rdown = false;
        }
        const bool onRoll = impl_->currentTab == hem::ui::Tab::BeatPianoRoll &&
                            hem::ui::PianoRollEditor::inGrid(cx, cy);
        // Right-click on a full VST3 slot removes its plugin.
        if (rdown && !impl_->prevRightDown) {
            if (const auto* d = hem::ui::hitTest(impl_->currentTab, static_cast<int>(cx), static_cast<int>(cy))) {
                const int p = static_cast<int>(d->param) - static_cast<int>(hem::ui::ParamId::Track_Vst3Slot1);
                if (p >= 0 && p < hem::vst::InsertChain::kSlotCount) {
                    const int ch = std::clamp(static_cast<int>(std::lround(impl_->bus.get(hem::ui::ParamId::Session_SelectedTrack))),
                                              0, hem::ui::kMixerChannels - 1);
                    auto st = hem::project::removePluginFromSlot(*impl_->glue, ch, p);
                    if (!st.empty()) impl_->statusLine = std::move(st);
                }
            }
        }
        if (down && !impl_->prevMouseDown) {
            impl_->rollDrag = onRoll && impl_->roll.press(*impl_->glue, impl_->bus, cx, cy);
            if (!impl_->rollDrag) impl_->input.press(impl_->currentTab, cx, cy, mods);
        } else if (down) {
            if (impl_->rollDrag) impl_->roll.move(*impl_->glue, cx, cy);
            else                 impl_->input.move(cx, cy, mods);
        } else if (impl_->prevMouseDown) {
            if (impl_->rollDrag) impl_->roll.release();
            else                 impl_->input.release();
            impl_->rollDrag = false;
        }
        // Right-click resets a knob/fader/slider to its default.
        if (rdown && !impl_->prevRightDown)
            impl_->input.resetToDefault(impl_->currentTab, cx, cy);
        if (impl_->scrollNotches != 0.0 && onRoll) {
            impl_->roll.wheel(impl_->scrollNotches);
            impl_->scrollNotches = 0.0;
        }
        if (impl_->scrollNotches != 0.0) {
            impl_->input.wheel(impl_->currentTab, cx, cy, impl_->scrollNotches, mods);
            impl_->scrollNotches = 0.0;
        }
        impl_->prevMouseDown  = down;
        impl_->prevRightDown  = rdown;

        // Draw: ImGui frame with the texture stretched over the viewport,
        // plus a thin status strip overlay.
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(static_cast<float>(winW),
                                        static_cast<float>(winH)));
        ImGui::Begin("##hem_canvas", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove     | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoInputs);
        ImGui::GetWindowDrawList()->AddImage(
            static_cast<ImTextureID>(frameTex),
            ImVec2(0, 0),
            ImVec2(static_cast<float>(winW), static_cast<float>(winH)));
        ImGui::End();

        // Tab-switch bar.
        ImGui::SetNextWindowPos(ImVec2(10, 10));
        ImGui::SetNextWindowBgAlpha(0.35f);
        ImGui::Begin("Tabs", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoMove);
        const char* names[] = {"Arrange", "Mixer", "Instrument", "Beat", "ACE-Step"};
        const hem::ui::Tab all[] = {
            hem::ui::Tab::ArrangeRiffLab, hem::ui::Tab::ConsoleMixer,
            hem::ui::Tab::InstrumentForge, hem::ui::Tab::BeatPianoRoll,
            hem::ui::Tab::AceStepStudio};
        for (int i = 0; i < 5; ++i) {
            if (i > 0) ImGui::SameLine();
            if (ImGui::Button(names[i])) impl_->currentTab = all[i];
        }
        ImGui::SameLine();
        if (ImGui::Button("Audio Device")) impl_->showDevicePanel = !impl_->showDevicePanel;
        ImGui::SameLine();
        ImGui::Text("UI %s  build %.2f ms  frame %.1f ms (%.0f fps)  [F8 switch]",
                    impl_->useGpu ? "GPU" : "CPU", impl_->buildMsAvg, impl_->frameMsAvg,
                    impl_->frameMsAvg > 0.0 ? 1000.0 / impl_->frameMsAvg : 0.0);
        ImGui::End();

        if (impl_->showDevicePanel && impl_->devices)
            drawDevicePanel();
        if (impl_->pickerOpen)
            drawPluginPicker();

        // Names of the plugins in the Track Inspector's slots, on the slots.
        if (impl_->currentTab == hem::ui::Tab::ArrangeRiffLab) {
            const int ch = std::clamp(static_cast<int>(std::lround(impl_->bus.get(hem::ui::ParamId::Session_SelectedTrack))),
                                      0, hem::ui::kMixerChannels - 1);
            auto& chain = impl_->glue->channelInserts(ch);
            std::size_t nDecl = 0;
            const auto* decl = hem::ui::controlManifest(nDecl);
            auto* dl = ImGui::GetForegroundDrawList();
            const float sx = static_cast<float>(winW) / hem::ui::kCanvasWidth;
            const float sy = static_cast<float>(winH) / hem::ui::kCanvasHeight;
            for (std::size_t i = 0; i < nDecl; ++i) {
                const auto& d = decl[i];
                if (d.tab != hem::ui::Tab::ArrangeRiffLab) continue;
                const int slot = static_cast<int>(d.param) - static_cast<int>(hem::ui::ParamId::Track_Vst3Slot1);
                if (slot < 0 || slot >= hem::vst::InsertChain::kSlotCount) continue;
                const auto* pl = chain.plugin(slot);
                const std::string label = pl ? pl->name() : std::string("+ add plugin");
                dl->AddText(ImVec2(static_cast<float>(d.rect.x + 8) * sx,
                                   static_cast<float>(d.rect.y + d.rect.h / 2 - 7) * sy),
                            pl ? IM_COL32(0, 240, 255, 255) : IM_COL32(120, 130, 145, 255), label.c_str());
            }
        }

        // ACE-Step progress while a song or stem is being made.
        if (impl_->glue->aceJobs().busy()) {
            ImGui::SetNextWindowPos(ImVec2(static_cast<float>(winW) - 330.0f, static_cast<float>(winH) - 44.0f));
            ImGui::SetNextWindowBgAlpha(0.7f);
            ImGui::Begin("ACE progress", nullptr,
                         ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
            ImGui::ProgressBar(impl_->glue->aceJobs().progress(), ImVec2(300.0f, 0.0f), "ACE-Step working...");
            ImGui::End();
        }

        // Status strip.
        if (!impl_->statusLine.empty()) {
            ImGui::SetNextWindowPos(
                ImVec2(10.0f, static_cast<float>(winH) - 40.0f));
            ImGui::SetNextWindowBgAlpha(0.6f);
            ImGui::Begin("Status", nullptr,
                         ImGuiWindowFlags_NoTitleBar |
                         ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoMove);
            ImGui::TextUnformatted(impl_->statusLine.c_str());
            ImGui::End();
        }

        ImGui::Render();
        glViewport(0, 0, winW, winH);
        glClearColor(0.04f, 0.05f, 0.06f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(impl_->window);
    }
    return 0;
}

} // namespace hem::ui

#endif  // HEM_BUILD_UI
