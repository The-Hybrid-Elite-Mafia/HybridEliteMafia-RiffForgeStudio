#pragma once

#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "ui/PixelBuffer.hpp"
#include "ui/Renderer.hpp"
#include "audio/AudioIo.hpp"

#include <memory>
#include <string>

namespace hem::ui {

// Top-level application. Owns the Renderer, EngineGlue, ParamBus and
// AudioIo; opens a GLFW window + OpenGL3 context + Dear ImGui context,
// paints the current Tab's PixelBuffer as a textured fullscreen quad,
// handles mouse input through HitTest -> ParamBus.
//
// Enabled only when HEM_BUILD_UI is defined by CMake (requires GLFW,
// OpenGL and Dear ImGui -- all pulled via FetchContent in CMakeLists.txt
// when HEM_BUILD_UI is ON). The non-UI headless harness in main.cpp is
// still the entry point for Linux CI builds.
class App {
public:
    App(std::string faceplatesRoot);
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    // Create the window, bind OpenGL, start audio. Returns false on failure.
    bool init();

    // Drive the event loop at 60 Hz until the user closes the window.
    // Returns 0 on clean shutdown, non-zero on error.
    int  run();

    void requestQuit() noexcept { quit_ = true; }

private:
    // One screen refresh. `pictureOnly`: draw, but take no clicks and run no
    // commands (see pictureOnlyFrame()).
    void frame(bool pictureOnly);
    void pictureOnlyFrame();
    void drawDevicePanel();   // the Audio Device picker window
    void drawPluginPicker();  // the VST3 plugin list for a Track Inspector slot
    void drawLyricEditor(int winW, int winH);   // ACE-Step LYRIC SCRIPT EDITOR typing box
    void drawRenameBox(int winW, int winH);     // new name for a track
    void applyHemStyle();     // HEM colours + Rajdhani font for the pop-up windows

    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool                  quit_ = false;
    std::string           facesDir_;
};

} // namespace hem::ui
