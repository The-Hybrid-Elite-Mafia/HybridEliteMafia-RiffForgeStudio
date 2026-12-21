#include "ui/App.hpp"

#ifdef HEM_BUILD_UI

#include "ui/ControlInput.hpp"
#include "ui/GpuCompositor.hpp"
#include "ui/HitTest.hpp"
#include "ui/PianoRollView.hpp"
#include "ui/FaceFeed.hpp"
#include "ui/Theme.hpp"
#include "audio/AudioIo.hpp"
#include "audio/DeviceManager.hpp"
#include "project/ProjectCommands.hpp"
#include "project/PluginSlots.hpp"
#include "project/FileDialogs.hpp"
#include "project/AudioFileRead.hpp"
#include "ai/AceStepLocalBridge.hpp"
#include "ai/ArrangerSession.hpp"
#include "ui/FaceLayout.hpp"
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

namespace {
// Where projects, bounces and the audio-device choice go. Installed in
// Program Files the app folder is read-only, so on Windows this is
// Documents\RiffForge Studio (made if missing); elsewhere ./projects.
std::string defaultProjectDir() {
#ifdef _WIN32
    if (const char* up = std::getenv("USERPROFILE")) {
        std::filesystem::path d = std::filesystem::path(up) / "Documents" / "RiffForge Studio";
        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        if (!ec) return d.string();
    }
#endif
    return "./projects";
}
} // namespace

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
    hem::ui::FaceFeed           face;           // readouts, meters, names on the plates
    bool                        rollDrag = false;
    bool                        prevMouseDown = false;
    bool                        prevRightDown = false;
    double                      scrollNotches = 0.0;   // from the GLFW scroll callback
    std::string                 projectDir   = defaultProjectDir();
    std::string                 statusLine;

    // VST3 plugin picker (Track Inspector slot buttons).
    bool                        pickerOpen = false;
    int                         pickChannel = 0;
    int                         pickSlot    = 0;
    int                         pickSel     = -1;
    std::future<hem::vst::ScanReport>   scanJob;
    std::optional<hem::vst::ScanReport> scan;

    // Is the local ACE-Step server answering? Checked in the background
    // every few seconds so the ACE light tells the truth.
    std::future<bool>           aceProbe;
    std::chrono::steady_clock::time_point aceProbeAt{};
    int                         aceOnline = 0;
    // The lyric typing box's text buffer (ImGui edits it in place).
    std::vector<char>           lyricBuf;

    // AI ARRANGER (F9 or its button on the BEAT & PIANO ROLL page): talks
    // to Ollama on this computer only; changes wait for KEEP / DISCARD.
    hem::ai::ArrangerSession    arranger;
    bool                        arrangerOpen = false;
    bool                        prevF9 = false;
    std::vector<char>           arrPrompt = std::vector<char>(4096, '\0');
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
    // A quick tap (press and release between two frames) still counts as a
    // click: GLFW keeps the press until the next poll reads it.
    glfwSetInputMode(impl_->window, GLFW_STICKY_MOUSE_BUTTONS, GLFW_TRUE);

    // Installed before ImGui's backend, which chains to it.
    glfwSetWindowUserPointer(impl_->window, impl_.get());
    glfwSetScrollCallback(impl_->window, [](GLFWwindow* w, double, double dy) {
        if (auto* self = static_cast<Impl*>(glfwGetWindowUserPointer(w)))
            self->scrollNotches += dy;
    });

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    {
        // Window positions file next to the VST3 cache (the install folder
        // can be read-only).
        static std::string iniPath = (vst3CachePath().parent_path() / "imgui.ini").string();
        ImGui::GetIO().IniFilename = iniPath.c_str();
    }
    ImGui_ImplGlfw_InitForOpenGL(impl_->window, true);
    ImGui_ImplOpenGL3_Init("#version 150");
    applyHemStyle();

    impl_->glue      = std::make_unique<hem::ui::EngineGlue>(48000.0);
    // The studio opens silent: the 32-step beat stays empty until you press
    // ONE-CLICK BEAT GENERATE or click steps, so PLAY plays only your audio.
    impl_->glue->setBeatPattern(hem::midi::BeatPattern{});
    // Find the installed VST3 plugins right away (in the background, using
    // the saved list for files that have not changed), so the VST3 PLUGINS
    // browser and the insert-slot picker are filled without waiting.
    impl_->scanJob = startScan(false);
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

void App::applyHemStyle() {
    ImGuiIO& io = ImGui::GetIO();
    const std::filesystem::path ttf = std::filesystem::path(facesDir_) / "font" / "Rajdhani-Bold.ttf";
    std::error_code ec;
    if (std::filesystem::exists(ttf, ec))
        io.Fonts->AddFontFromFileTTF(ttf.string().c_str(), 22.0f);
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 8.0f; st.FrameRounding = 5.0f; st.ChildRounding = 6.0f;
    st.WindowBorderSize = 2.0f; st.FrameBorderSize = 1.0f;
    st.WindowPadding = ImVec2(14, 12); st.ItemSpacing = ImVec2(10, 8); st.FramePadding = ImVec2(12, 6);
    auto c = [](int r, int g, int b, float a = 1.0f) {
        return ImVec4(static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f, a);
    };
    ImVec4* col = st.Colors;
    col[ImGuiCol_WindowBg]         = c(0x0B, 0x0D, 0x10, 0.97f);   // smoked obsidian
    col[ImGuiCol_ChildBg]          = c(0x11, 0x14, 0x19);
    col[ImGuiCol_PopupBg]          = c(0x16, 0x1A, 0x20);
    col[ImGuiCol_Border]           = c(0x2A, 0x30, 0x3C);           // titanium
    col[ImGuiCol_TitleBg]          = c(0x16, 0x1A, 0x20);           // gunmetal
    col[ImGuiCol_TitleBgActive]    = c(0x1C, 0x22, 0x2A);
    col[ImGuiCol_TitleBgCollapsed] = c(0x16, 0x1A, 0x20);
    col[ImGuiCol_Text]             = c(0xE6, 0xEA, 0xF0);
    col[ImGuiCol_TextDisabled]     = c(0x6A, 0x74, 0x84);
    col[ImGuiCol_FrameBg]          = c(0x16, 0x1A, 0x20);
    col[ImGuiCol_FrameBgHovered]   = c(0x20, 0x26, 0x30);
    col[ImGuiCol_FrameBgActive]    = c(0x24, 0x2C, 0x38);
    col[ImGuiCol_Button]           = c(0x1C, 0x22, 0x2A);
    col[ImGuiCol_ButtonHovered]    = c(0x00, 0x5A, 0x62);
    col[ImGuiCol_ButtonActive]     = c(0x00, 0xA8, 0xB4);
    col[ImGuiCol_Header]           = c(0x00, 0x4A, 0x52);
    col[ImGuiCol_HeaderHovered]    = c(0x00, 0x6A, 0x74);
    col[ImGuiCol_HeaderActive]     = c(0x00, 0xF0, 0xFF, 0.55f);   // neon cyan
    col[ImGuiCol_ScrollbarBg]      = c(0x0B, 0x0D, 0x10);
    col[ImGuiCol_ScrollbarGrab]    = c(0x2A, 0x30, 0x3C);
    col[ImGuiCol_ScrollbarGrabHovered] = c(0x00, 0x6A, 0x74);
    col[ImGuiCol_ScrollbarGrabActive]  = c(0x00, 0xF0, 0xFF);
    col[ImGuiCol_Separator]        = c(0x2A, 0x30, 0x3C);
    col[ImGuiCol_CheckMark]        = c(0x00, 0xF0, 0xFF);
    col[ImGuiCol_TextSelectedBg]   = c(0xFF, 0x8C, 0x00, 0.45f);   // amber
}

void App::drawLyricEditor(int winW, int winH) {
    // A borderless typing box exactly over the plate's LYRIC SCRIPT EDITOR.
    const Rect& lb = hem::ui::layout::kAceLyrics;
    const float sx = static_cast<float>(winW) / static_cast<float>(hem::ui::kCanvasWidth);
    const float sy = static_cast<float>(winH) / static_cast<float>(hem::ui::kCanvasHeight);
    std::string& text = impl_->glue->aceLyrics();
    if (impl_->lyricBuf.size() < text.size() + 4096) impl_->lyricBuf.resize(text.size() + 4096);
    if (!ImGui::IsAnyItemActive() || impl_->lyricBuf[0] == '\0') {
        std::copy(text.begin(), text.end(), impl_->lyricBuf.begin());
        impl_->lyricBuf[text.size()] = '\0';
    }
    ImGui::SetNextWindowPos(ImVec2((static_cast<float>(lb.x) + 6.0f) * sx, (static_cast<float>(lb.y) + 6.0f) * sy));
    ImGui::SetNextWindowSize(ImVec2((static_cast<float>(lb.w) - 12.0f) * sx, (static_cast<float>(lb.h) - 12.0f) * sy));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.70f, 0.25f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##lyrics", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground);
    ImGui::SetWindowFontScale(0.78f);
    if (ImGui::InputTextMultiline("##lyrictext", impl_->lyricBuf.data(), impl_->lyricBuf.size(),
                                  ImVec2(-1.0f, -1.0f), ImGuiInputTextFlags_AllowTabInput)) {
        text.assign(impl_->lyricBuf.data());
        if (impl_->lyricBuf.size() < text.size() + 1024) impl_->lyricBuf.resize(text.size() + 4096);
    }
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
}

void App::arrangerFrame() {
    auto ev = impl_->arranger.poll();
    using K = hem::ai::ArrangerSession::Event::Kind;
    if (ev.kind == K::Proposal) {
        // Put the proposal into the project so it plays right away.
        const auto& p = impl_->arranger.proposal();
        impl_->glue->setPianoRoll(p.roll);
        impl_->glue->setBeatPattern(p.beat);
    }
    if (ev.kind != K::None) impl_->statusLine = std::move(ev.message);
}

void App::drawArranger() {
    using Phase = hem::ai::ArrangerSession::Phase;
    auto& ar = impl_->arranger;
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(std::max(440.0f, disp.x * 0.32f), std::max(420.0f, disp.y * 0.62f)), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImVec2(disp.x - 20.0f, disp.y * 0.12f), ImGuiCond_Appearing, ImVec2(1.0f, 0.0f));
    if (!ImGui::Begin("HEM AI ARRANGER###arranger", &impl_->arrangerOpen, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    const ImVec4 cyan(0.0f, 0.94f, 1.0f, 1.0f), amber(1.0f, 0.55f, 0.0f, 1.0f), grey(0.62f, 0.66f, 0.72f, 1.0f);

    // Which AI answers.
    using Engine = hem::ai::ArrangerSession::Engine;
    const bool canSwitch = ar.phase() == Phase::Idle && !ar.refreshing();
    ImGui::BeginDisabled(!canSwitch);
    if (ImGui::RadioButton("Local (Ollama)", ar.engine() == Engine::Ollama) && ar.engine() != Engine::Ollama) {
        ar.setEngine(Engine::Ollama);
        if (ar.online() != 1) ar.refreshModels();
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("Claude (my subscription)", ar.engine() == Engine::ClaudeSubscription) &&
        ar.engine() != Engine::ClaudeSubscription) {
        ar.setEngine(Engine::ClaudeSubscription);
        if (ar.online() != 1) ar.refreshModels();
    }
    ImGui::EndDisabled();

    const int on = ar.online();
    if (ar.engine() == Engine::Ollama) {
        // Server line.
        ImGui::TextColored(grey, "Ollama on this computer (%s:%d):", ar.host().c_str(), ar.port());
        ImGui::SameLine();
        if (ar.refreshing())      ImGui::TextColored(grey, "checking...");
        else if (on == 1)         ImGui::TextColored(cyan, "RUNNING");
        else if (on == 0)         ImGui::TextColored(amber, "NOT RUNNING");
        else                      ImGui::TextColored(grey, "not checked");
        ImGui::SameLine();
        if (ImGui::SmallButton("Check again")) ar.refreshModels();
    } else {
        ImGui::TextColored(grey, "Claude Code on this PC:");
        ImGui::SameLine();
        if (ar.refreshing())      ImGui::TextColored(grey, "checking...");
        else if (on == 1)         ImGui::TextColored(cyan, "FOUND %s", ar.claudeVersion().c_str());
        else if (on == 0)         ImGui::TextColored(amber, "NOT FOUND");
        else                      ImGui::TextColored(grey, "not checked");
        ImGui::SameLine();
        if (ImGui::SmallButton("Check again")) ar.refreshModels();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(amber, "Uses the internet and your Claude usage. Sends your request and the notes/beat "
                                  "as text (no audio). Claude Code must be signed in to your Claude account.");
        ImGui::PopTextWrapPos();
    }

    // Model picker.
    const auto& models = ar.models();
    if (models.empty()) {
        ImGui::TextColored(amber, on == 1 ? "Ollama has no models installed." : "Start Ollama, then press Check again.");
    } else {
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::BeginDisabled(ar.phase() != Phase::Idle);
        if (ImGui::BeginCombo("##model", ar.model().empty() ? "pick a model" : ar.model().c_str())) {
            for (const auto& m : models)
                if (ImGui::Selectable(m.c_str(), m == ar.model())) ar.setModel(m);
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
    }
    ImGui::Separator();

    // The request.
    ImGui::TextColored(grey, "Tell it what to change in the piano roll and the beat:");
    const bool idle = ar.phase() == Phase::Idle;
    ImGui::BeginDisabled(!idle);
    ImGui::InputTextMultiline("##arrprompt", impl_->arrPrompt.data(), impl_->arrPrompt.size(),
                              ImVec2(-1.0f, ImGui::GetTextLineHeight() * 5.0f));
    const bool canSend = idle && !ar.model().empty() && impl_->arrPrompt[0] != '\0' &&
                         !(ar.engine() == Engine::ClaudeSubscription && on == 0);
    ImGui::BeginDisabled(!canSend);
    if (ImGui::Button("SEND", ImVec2(120.0f, 0.0f))) {
        std::string st;
        const hem::ai::ArrangeState now{impl_->glue->pianoRoll(), impl_->glue->beatPattern()};
        ar.ask(std::string(impl_->arrPrompt.data()), now,
               static_cast<double>(impl_->bus.get(hem::ui::ParamId::SessionBpm)), st);
        impl_->statusLine = std::move(st);
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    // Working / waiting for KEEP or DISCARD.
    if (ar.phase() == Phase::Thinking) {
        ImGui::SameLine();
        ImGui::TextColored(cyan, "Thinking... %.0f s", ar.thinkingSeconds());
    }
    if (!ar.lastReply().empty()) {
        ImGui::Separator();
        ImGui::TextColored(cyan, "AI:");
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(ar.lastReply().c_str());
        ImGui::PopTextWrapPos();
    }
    if (!ar.lastChange().empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(amber, "%s", ar.lastChange().c_str());
        ImGui::PopTextWrapPos();
    }
    if (!ar.lastWarnings().empty() &&
        ImGui::TreeNode("##warn", "%d part(s) of the AI's answer were fixed or thrown out",
                        static_cast<int>(ar.lastWarnings().size()))) {
        for (const auto& w : ar.lastWarnings()) ImGui::BulletText("%s", w.c_str());
        ImGui::TreePop();
    }
    if (ar.phase() == Phase::Previewing) {
        ImGui::Separator();
        ImGui::TextColored(grey, "Playing the AI's change now. Keep it?");
        if (ImGui::Button("KEEP", ImVec2(140.0f, 0.0f))) {
            impl_->statusLine = ar.keep();
            impl_->arrPrompt[0] = '\0';
        }
        ImGui::SameLine();
        if (ImGui::Button("DISCARD", ImVec2(140.0f, 0.0f))) {
            const hem::ai::ArrangeState now{impl_->glue->pianoRoll(), impl_->glue->beatPattern()};
            impl_->statusLine = ar.discard(now);
            impl_->glue->setPianoRoll(ar.before().roll);
            impl_->glue->setBeatPattern(ar.before().beat);
        }
    }
    ImGui::Separator();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(grey, "%s", ar.engine() == Engine::Ollama
        ? "Changes the piano roll notes and the Beat Forge pads only. Nothing leaves this computer."
        : "Changes the piano roll notes and the Beat Forge pads only.");
    ImGui::PopTextWrapPos();
    ImGui::End();
}

void App::drawPluginPicker() {
    // Centred, sized to the window, in the HEM colours.
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(std::max(420.0f, disp.x * 0.42f), std::max(380.0f, disp.y * 0.72f)), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImVec2(disp.x * 0.5f, disp.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowFocus();
    char title[96];
    std::snprintf(title, sizeof title, "HEM PLUGIN RACK  -  track %d, insert slot %d###vst3picker",
                  impl_->pickChannel + 1, impl_->pickSlot + 1);
    if (!ImGui::Begin(title, &impl_->pickerOpen, ImGuiWindowFlags_NoCollapse)) { ImGui::End(); return; }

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

        // Instrument Forge LAYER buttons: pick a sound file (WAV, MP3,
        // FLAC) for that layer. Cancel leaves the layer as it was.
        {
            const hem::ui::ParamId layerBtn[4] = {hem::ui::ParamId::OneNote_Layer1, hem::ui::ParamId::OneNote_Layer2,
                                                  hem::ui::ParamId::OneNote_Layer3, hem::ui::ParamId::OneNote_Layer4};
            for (int i = 0; i < 4; ++i) {
                if (!impl_->bus.consume(layerBtn[i])) continue;
                const auto file = hem::project::pickAudioFile("Sound for forger layer " + std::to_string(i + 1) +
                                                              " (one note works best)");
                if (!file) { impl_->statusLine = "[FORGE] Layer " + std::to_string(i + 1) + ": no file chosen."; continue; }
                std::string why;
                auto wav = hem::project::readAudioFile(*file, &why);
                if (wav.numFrames() == 0) { impl_->statusLine = "[FORGE] Could not read " + *file + ": " + why; continue; }
                std::vector<float> mono(static_cast<std::size_t>(wav.numFrames()), 0.0f);
                const float inv = 1.0f / static_cast<float>(wav.numChannels);
                for (const auto& ch : wav.channels)
                    for (std::size_t f = 0; f < mono.size() && f < ch.size(); ++f) mono[f] += ch[f] * inv;
                impl_->glue->loadForgeLayer(i, std::move(mono), wav.sampleRate,
                                            std::filesystem::path(*file).filename().string());
            }
        }

        // ACE-Step server check, every 4 s in the background.
        {
            const auto now = std::chrono::steady_clock::now();
            if (impl_->aceProbe.valid() &&
                impl_->aceProbe.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                impl_->aceOnline = impl_->aceProbe.get() ? 1 : 2;
            if (!impl_->aceProbe.valid() && now - impl_->aceProbeAt > std::chrono::seconds(4)) {
                impl_->aceProbeAt = now;
                impl_->aceProbe = std::async(std::launch::async, [] {
                    hem::ai::AceStepLocalBridge b;
                    b.setServer("127.0.0.1", 8001);
                    return b.isServerUp();
                });
            }
        }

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
        if (!cmd.empty()) {
            impl_->statusLine = std::move(cmd);
            // NEW / OPEN replaced the project under a waiting AI change.
            if (impl_->arranger.phase() == hem::ai::ArrangerSession::Phase::Previewing &&
                !hem::ai::sameState({impl_->glue->pianoRoll(), impl_->glue->beatPattern()},
                                    impl_->arranger.proposal()))
                impl_->statusLine = impl_->arranger.abandon();
        }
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

        // F9 opens / closes the AI ARRANGER.
        const bool f9 = glfwGetKey(impl_->window, GLFW_KEY_F9) == GLFW_PRESS;
        if (f9 && !impl_->prevF9) {
            impl_->arrangerOpen = !impl_->arrangerOpen;
            if (impl_->arrangerOpen && impl_->arranger.online() != 1) impl_->arranger.refreshModels();
        }
        impl_->prevF9 = f9;
        arrangerFrame();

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
                                      impl_->ops, impl_->renderer.get());
        }
        // The live faceplate: tab labels, readouts, meters, lanes, names.
        impl_->face.update(*impl_->glue, impl_->bus, impl_->currentTab,
                           impl_->frameMsAvg > 0.0 ? impl_->frameMsAvg / 1000.0 : 1.0 / 60.0);
        impl_->face.state().aceOnline  = impl_->aceOnline;
        impl_->face.state().lyricsLive = true;
        hem::ui::appendFace(*impl_->renderer, impl_->face.state(), impl_->bus, impl_->ops);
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
        // The cursor is in window coordinates (not framebuffer pixels, which
        // differ on a scaled display): map through the window size.
        int scrW = 0, scrH = 0;
        glfwGetWindowSize(impl_->window, &scrW, &scrH);
        const double cx = mx * static_cast<double>(hem::ui::kCanvasWidth) /
                           static_cast<double>(scrW > 0 ? scrW : (winW ? winW : 1));
        const double cy = my * static_cast<double>(hem::ui::kCanvasHeight) /
                           static_cast<double>(scrH > 0 ? scrH : (winH ? winH : 1));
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
        // Plate hotspots that are not engine parameters: the page tabs, the
        // browser tabs, picking a track, the mixer's < BANK > arrows, and the
        // VU window (audio device settings).
        bool usedHotspot = false;
        if (down && !impl_->prevMouseDown) {
            const int ix = static_cast<int>(cx), iy = static_cast<int>(cy);
            const hem::ui::Tab all[] = {
                hem::ui::Tab::ArrangeRiffLab, hem::ui::Tab::ConsoleMixer,
                hem::ui::Tab::InstrumentForge, hem::ui::Tab::BeatPianoRoll,
                hem::ui::Tab::AceStepStudio};
            bool used = true;
            if (const int t = hem::ui::tabHit(impl_->currentTab, ix, iy); t >= 0) {
                impl_->currentTab = all[t];
            } else if (hem::ui::audioPanelHit(impl_->currentTab, ix, iy)) {
                impl_->showDevicePanel = !impl_->showDevicePanel;
            } else if (impl_->currentTab == hem::ui::Tab::ArrangeRiffLab && hem::ui::browserTabHit(ix, iy) >= 0) {
                impl_->face.state().browserTab = hem::ui::browserTabHit(ix, iy);
                if (impl_->face.state().browserTab == 2 && !impl_->scan && !impl_->scanJob.valid())
                    impl_->scanJob = startScan(false);
            } else if (impl_->currentTab == hem::ui::Tab::ArrangeRiffLab && impl_->face.state().browserTab == 2 &&
                       impl_->scan && hem::ui::browserRowHit(ix, iy) >= 0) {
                // Click a plugin in the VST3 list: it goes into the selected
                // track's first empty insert slot.
                const auto plugins = impl_->scan->plugins();
                const int idx = impl_->face.state().browserScroll + hem::ui::browserRowHit(ix, iy);
                if (idx >= 0 && idx < static_cast<int>(plugins.size())) {
                    const int ch = std::clamp(static_cast<int>(std::lround(impl_->bus.get(hem::ui::ParamId::Session_SelectedTrack))),
                                              0, hem::ui::kMixerChannels - 1);
                    auto& chain = impl_->glue->channelInserts(ch);
                    int slot = -1;
                    for (int k = 0; k < hem::vst::InsertChain::kSlotCount; ++k)
                        if (!chain.occupied(k)) { slot = k; break; }
                    const auto& d = plugins[static_cast<std::size_t>(idx)];
                    impl_->statusLine = slot < 0
                        ? "[VST3] Track " + std::to_string(ch + 1) + " has all 6 insert slots full. Right-click a slot to empty it."
                        : hem::project::loadPluginIntoSlot(*impl_->glue, ch, slot, d.modulePath, d.classUid);
                }
            } else if (impl_->currentTab == hem::ui::Tab::ArrangeRiffLab && hem::ui::trackRowHit(ix, iy) >= 0) {
                const int row = hem::ui::trackRowHit(ix, iy);
                if (row < impl_->glue->timeline().numTracks())
                    impl_->bus.set(hem::ui::ParamId::Session_SelectedTrack, static_cast<float>(row));
            } else if (impl_->currentTab == hem::ui::Tab::ArrangeRiffLab && hem::ui::zoomButtonHit(ix, iy) >= 0) {
                impl_->face.zoom(hem::ui::zoomButtonHit(ix, iy) == 1 ? 1 : -1);
            } else if (impl_->currentTab == hem::ui::Tab::ConsoleMixer && hem::ui::bankArrowHit(ix, iy) >= 0) {
                const int b = static_cast<int>(std::lround(impl_->bus.get(hem::ui::ParamId::Mixer_BankSelect)));
                const int nb = std::clamp(b + (hem::ui::bankArrowHit(ix, iy) == 0 ? -1 : 1), 0, hem::ui::kMixerBanks - 1);
                impl_->bus.set(hem::ui::ParamId::Mixer_BankSelect, static_cast<float>(nb));
            } else {
                used = false;
            }
            usedHotspot = used;
        }
        // The browser's list: VST3 plugins once scanned.
        {
            auto& items = impl_->face.state().browserItems;
            auto& note  = impl_->face.state().browserNote;
            items.clear();
            note.clear();
            if (impl_->face.state().browserTab == 2) {
                if (impl_->scan) {
                    for (const auto& p : impl_->scan->plugins()) items.push_back(p.name);
                    const auto fails = impl_->scan->failures().size();
                    note = std::to_string(items.size()) + " plug-ins. Click one to add it to the selected track." +
                           (fails ? " (" + std::to_string(fails) + " file(s) would not load)" : "");
                    if (items.empty()) note = "No VST3 plug-ins found in your VST3 folders.";
                } else {
                    note = "Finding your VST3 plug-ins...";
                }
            } else if (impl_->face.state().browserTab != 2)
                for (int t = 0; t < impl_->glue->timeline().numTracks(); ++t)
                    for (const auto& c : impl_->glue->timeline().track(t).clips())
                        items.push_back(c.clip.name());
        }
        if (down && !impl_->prevMouseDown && !usedHotspot) {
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
        // Wheel over the browser list scrolls it three rows per notch.
        if (impl_->scrollNotches != 0.0 && impl_->currentTab == hem::ui::Tab::ArrangeRiffLab &&
            hem::ui::browserRowHit(static_cast<int>(cx), static_cast<int>(cy)) >= 0) {
            auto& st = impl_->face.state();
            const int maxFirst = std::max(0, static_cast<int>(st.browserItems.size()) - hem::ui::browserVisibleRows());
            st.browserScroll = std::clamp(st.browserScroll + (impl_->scrollNotches > 0 ? -3 : 3), 0, maxFirst);
            impl_->scrollNotches = 0.0;
        }
        // Wheel over the Arrange timeline scrolls it a bar per notch.
        if (impl_->scrollNotches != 0.0 && impl_->currentTab == hem::ui::Tab::ArrangeRiffLab &&
            hem::ui::arrangeLanesHit(static_cast<int>(cx), static_cast<int>(cy))) {
            impl_->face.scrollBars(impl_->scrollNotches > 0 ? -1 : 1);
            impl_->scrollNotches = 0.0;
        }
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
        // Pop-up text follows the window size like the faceplate does.
        ImGui::GetIO().FontGlobalScale =
            std::clamp(static_cast<float>(winH) / static_cast<float>(hem::ui::kCanvasHeight), 0.6f, 1.4f);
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

        if (impl_->showDevicePanel && impl_->devices)
            drawDevicePanel();
        if (impl_->pickerOpen)
            drawPluginPicker();
        if (impl_->currentTab == hem::ui::Tab::AceStepStudio)
            drawLyricEditor(winW, winH);
        if (impl_->currentTab == hem::ui::Tab::BeatPianoRoll && !impl_->arrangerOpen) {
            // The way in: a live button in the empty space right of the
            // PIANO ROLL EDITOR title (canvas x 450..770, y 596..632).
            const float sx = static_cast<float>(winW) / static_cast<float>(hem::ui::kCanvasWidth);
            const float sy = static_cast<float>(winH) / static_cast<float>(hem::ui::kCanvasHeight);
            ImGui::SetNextWindowPos(ImVec2(450.0f * sx, 614.0f * sy), ImGuiCond_Always, ImVec2(0.0f, 0.5f));
            ImGui::SetNextWindowBgAlpha(0.0f);
            ImGui::Begin("##arrbtn", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.086f, 0.102f, 0.125f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.94f, 1.0f, 1.0f));
            if (ImGui::Button("AI ARRANGER  (F9)")) {
                impl_->arrangerOpen = true;
                if (impl_->arranger.online() != 1) impl_->arranger.refreshModels();
            }
            ImGui::PopStyleColor(2);
            ImGui::End();
        }
        if (impl_->arrangerOpen)
            drawArranger();

        // Status strip.
        if (!impl_->statusLine.empty()) {
            ImGui::SetNextWindowPos(
                ImVec2(10.0f, static_cast<float>(winH) - 40.0f * ImGui::GetIO().FontGlobalScale - 6.0f));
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
