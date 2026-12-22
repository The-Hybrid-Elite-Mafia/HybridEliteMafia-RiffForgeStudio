cmake_minimum_required(VERSION 3.24)
project(HybridEliteMafia_RiffForgeStudio
        VERSION 0.2.0
        DESCRIPTION "Hybrid Elite Mafia -- RiffForge Studio (offline Windows x64 DAW)"
        LANGUAGES CXX)

# --- Global policy --------------------------------------------------------
# Windows: the C/C++ runtime is linked into the EXE, so it starts on a PC
# without the Visual C++ Redistributable installed (no DLLs to ship).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(USE_MSVC_RUNTIME_LIBRARY_DLL OFF CACHE BOOL "GLFW: static MSVC runtime" FORCE)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# --- Options --------------------------------------------------------------
option(HEM_BUILD_TESTS       "Build forge_verification test suite"             ON)
option(HEM_ENABLE_AVX2       "Enable AVX2 code paths when supported"           ON)
option(HEM_BUILD_UI          "Build the ImGui/GLFW/OpenGL UI (Windows; Linux for the GPU check)"   OFF)
option(HEM_BUILD_AUDIO_IO    "Build the miniaudio WASAPI/ASIO backend"         ON)
option(HEM_GENERATE_ASSETS   "Run the asset generator during build"            ON)
option(HEM_WERROR            "Treat compiler warnings in HEM code as errors"   OFF)

# --- Compiler warnings ----------------------------------------------------
if(MSVC)
    add_compile_options(/W4 /permissive- /Zc:preprocessor /Zc:__cplusplus /utf-8)
    add_compile_options(/external:W0 /external:anglebrackets)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
    add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion
                        -Wcast-align -Wunused -Wdouble-promotion -Wformat=2
                        # C++-only checks (GLFW's C sources would print noise)
                        $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor>
                        $<$<COMPILE_LANGUAGE:CXX>:-Wold-style-cast>
                        $<$<COMPILE_LANGUAGE:CXX>:-Woverloaded-virtual>)
endif()

if(HEM_WERROR)
    if(MSVC)
        add_compile_options(/WX)
    else()
        add_compile_options(-Werror)
    endif()
endif()

if(HEM_ENABLE_AVX2)
    if(MSVC)
        add_compile_options(/arch:AVX2)
    else()
        include(CheckCXXCompilerFlag)
        check_cxx_compiler_flag(-mavx2 HEM_HAS_MAVX2)
        if(HEM_HAS_MAVX2)
            add_compile_options(-mavx2 -mfma)
        endif()
    endif()
endif()

# --- Core static library --------------------------------------------------
add_library(hem_core STATIC
    src/core/AudioBuffer.cpp
    src/core/SimdDetect.cpp

    src/daw/Transport.cpp
    src/daw/Clip.cpp
    src/daw/ClipEdit.cpp
    src/daw/Timeline.cpp
    src/daw/RiffLab.cpp

    src/dsp/Fft.cpp
    src/dsp/Yin.cpp
    src/dsp/Onset.cpp
    src/dsp/Wsola.cpp
    src/dsp/TdPsola.cpp
    src/dsp/AudioToMidi.cpp
    src/dsp/AudioToMidiJob.cpp
    src/dsp/RiffRepair.cpp
    src/dsp/Resampler.cpp
    src/dsp/PhysicalModels.cpp
    src/dsp/KeyboardSynth.cpp
    src/dsp/Limiter.cpp

    src/midi/MidiFile.cpp
    src/midi/PatternForge.cpp

    src/instruments/Sampler.cpp
    src/instruments/ForgedPlayer.cpp
    src/instruments/ForgeBench.cpp
    src/instruments/SamplerLoader.cpp
    src/instruments/Sfz.cpp
    src/instruments/OneNoteForger.cpp

    src/ai/AceStepTags.cpp
    src/ai/AceJobs.cpp
    src/ai/AceStepLocalBridge.cpp

    src/project/WavIo.cpp
    src/project/AudioFileRead.cpp
    src/project/HemProject.cpp
    src/project/BounceEngine.cpp
    src/project/ProjectCommands.cpp
    src/project/PluginSlots.cpp
    src/project/FileDialogs.cpp

    src/ui/ControlManifest.cpp
    src/ui/ControlInput.cpp
    src/ui/PianoRollView.cpp
    src/ui/ParamSpec.cpp
    src/ui/ParamBus.cpp
    src/ui/PixelBuffer.cpp
    src/ui/HitTest.cpp
    src/ui/Renderer.cpp
    src/ui/ImageOps.cpp
    src/ui/FaceOverlay.cpp
    src/ui/FaceFeed.cpp
    src/ui/EngineGlue.cpp
    src/ui/EventPump.cpp
    src/ui/SongHistory.cpp
    src/ui/ArrangeEditor.cpp

    src/audio/AudioIo.cpp
    src/audio/CaptureBuffer.cpp
    src/audio/asio/AsioSampleConvert.cpp
    src/audio/asio/AsioDevice.cpp
    src/audio/asio/AsioDriverRegistry.cpp
)

if(HEM_BUILD_UI)
    include(FetchContent)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL        OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG        3.4
        GIT_SHALLOW    TRUE)
    FetchContent_Declare(imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG        v1.91.5
        GIT_SHALLOW    TRUE)
    FetchContent_MakeAvailable(glfw imgui)
    # GLFW is outside code: our strict warnings (and -Werror) are for HEM
    # code only, so switch them off for its own sources.
    if(MSVC)
        target_compile_options(glfw PRIVATE /w)
    else()
        target_compile_options(glfw PRIVATE -w)
    endif()

    # Dear ImGui is header-only w/ a thin backend; build it as a static lib.
    add_library(hem_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp)
    # SYSTEM: Dear ImGui's own headers must not trip our -Werror warnings.
    target_include_directories(hem_imgui SYSTEM PUBLIC
        ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
    target_link_libraries(hem_imgui PUBLIC glfw)
    if(MSVC)
        target_compile_options(hem_imgui PRIVATE /w)
    else()
        target_compile_options(hem_imgui PRIVATE -w)
    endif()

    target_sources(hem_core PRIVATE src/ui/App.cpp src/ui/GpuCompositor.cpp)
    target_link_libraries(hem_core PUBLIC hem_imgui)
    find_package(OpenGL REQUIRED)
    target_link_libraries(hem_core PUBLIC OpenGL::GL)
    target_compile_definitions(hem_core PUBLIC HEM_BUILD_UI=1)
endif()

if(HEM_BUILD_AUDIO_IO)
    target_sources(hem_core PRIVATE src/audio/MiniaudioBackend.cpp
                                    src/audio/DeviceManager.cpp)
    target_include_directories(hem_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniaudio)
    target_compile_definitions(hem_core PUBLIC HEM_HAS_MINIAUDIO=1)
    # Silence third-party warnings only on the miniaudio TU.
    if(MSVC)
        set_source_files_properties(src/audio/MiniaudioBackend.cpp
            PROPERTIES COMPILE_OPTIONS "/w")
    else()
        set_source_files_properties(src/audio/MiniaudioBackend.cpp
            PROPERTIES COMPILE_OPTIONS "-w")
    endif()
    if(UNIX AND NOT APPLE)
        find_package(Threads REQUIRED)
        target_link_libraries(hem_core PUBLIC Threads::Threads ${CMAKE_DL_LIBS} m)
    elseif(APPLE)
        target_link_libraries(hem_core PUBLIC "-framework CoreAudio"
                                              "-framework CoreFoundation"
                                              "-framework AudioToolbox"
                                              "-framework AudioUnit")
    endif()
endif()
target_include_directories(hem_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tools)
target_compile_features(hem_core PUBLIC cxx_std_23)

# --- VST3 host (official Steinberg SDK, fetched at a pinned tag) ----------
include(cmake/HemVst3.cmake)
target_link_libraries(hem_core PUBLIC hem_vst)

if(WIN32)
    target_compile_definitions(hem_core PUBLIC HEM_PLATFORM_WINDOWS=1)
    # ASIO driver enumeration (registry) and instantiation (COM); shell32
    # for the native IFileOpenDialog / IFileSaveDialog pickers.
    target_link_libraries(hem_core PUBLIC ole32 shell32 advapi32 user32)
    if(HEM_BUILD_AUDIO_IO)
        target_link_libraries(hem_core PUBLIC winhttp)
    endif()
else()
    target_compile_definitions(hem_core PUBLIC HEM_PLATFORM_WINDOWS=0)
endif()

# --- Asset generator (offline PNG writer -> clean plates + sprites) -------
add_executable(gen_assets tools/gen_assets.cpp)
target_link_libraries(gen_assets PRIVATE hem_core)
target_include_directories(gen_assets PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src)

# --- Main application executable (headless CI harness; GLFW layer on Win) --
add_executable(HybridEliteMafia_RiffForgeStudio src/main.cpp)
target_link_libraries(HybridEliteMafia_RiffForgeStudio PRIVATE hem_core)
target_include_directories(HybridEliteMafia_RiffForgeStudio PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_dependencies(HybridEliteMafia_RiffForgeStudio gen_assets)

if(HEM_GENERATE_ASSETS)
    add_custom_command(TARGET gen_assets POST_BUILD
        COMMAND gen_assets "${CMAKE_CURRENT_SOURCE_DIR}"
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Generating HEM clean plates and sprite library")
endif()

# --- Tests ----------------------------------------------------------------
if(HEM_BUILD_TESTS)
    enable_testing()
    add_executable(forge_verification
        tests/forge_verification.cpp
        tests/gates_realtime.cpp tests/gates_transport.cpp tests/gates_controls.cpp tests/gates_bounce.cpp tests/gates_limiter.cpp
        tests/gates_asio.cpp tests/gates_vst3.cpp tests/gates_mixer.cpp tests/gates_riffrepair.cpp tests/gates_beat.cpp tests/gates_rifflab.cpp tests/gates_forge.cpp tests/gates_pianoroll.cpp tests/gates_session.cpp tests/gates_export.cpp tests/gates_latency.cpp tests/gates_window.cpp tests/gates_edit.cpp tests/gates_sound.cpp
        tests/AllocProbe.cpp)
    target_link_libraries(forge_verification PRIVATE hem_core)
    target_include_directories(forge_verification PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    find_package(Threads REQUIRED)
    target_link_libraries(forge_verification PRIVATE Threads::Threads)

    # Make sure the assets exist before the test runs, so the manifest +
    # file-size verification gates have real PNGs to check.
    add_dependencies(forge_verification gen_assets)

    # Real VST3 plugins built from source for the VST3 host gates.
    hem_vst3_add_test_fixtures()
    add_dependencies(forge_verification
        HemTestGain HemTestSynth HemTestCrash HemTestHang hem_vst3_probe
        HybridEliteMafia_RiffForgeStudio)
    set_property(SOURCE tests/gates_session.cpp tests/gates_sound.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "HEM_TEST_FIXTURE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures\"")
    set_property(SOURCE tests/gates_export.cpp tests/gates_latency.cpp tests/gates_edit.cpp tests/gates_sound.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "HEM_VST3_FIXTURE_DIR=\"${HEM_VST3_FIXTURE_DIR}\"")
    set_property(SOURCE tests/gates_vst3.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        "HEM_VST3_FIXTURE_DIR=\"${HEM_VST3_FIXTURE_DIR}\""
        "HEM_VST3_HANG_DIR=\"${HEM_VST3_HANG_DIR}\""
        "HEM_VST3_PROBE_EXE=\"$<TARGET_FILE:hem_vst3_probe>\""
        "HEM_APP_EXE=\"$<TARGET_FILE:HybridEliteMafia_RiffForgeStudio>\"")

    add_test(NAME forge_verification COMMAND forge_verification
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(forge_verification PROPERTIES
        TIMEOUT 300
        FAIL_REGULAR_EXPRESSION "\\[FAIL\\]")

    # Control & engine harness: sweeps every control through the real engine,
    # presses the real bounce buttons, checks the audio-thread rules.
    # Writes harness-out/report.txt + controls.tsv. Exit 1 on any FAIL.
    add_executable(riffforge_harness tests/riffforge_harness.cpp)
    target_link_libraries(riffforge_harness PRIVATE hem_core)
    target_include_directories(riffforge_harness PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR})

    # Job harness: does every control do ITS job? Sweeps each control in the
    # manifest through its real range and checks the result against a
    # formula (pitch, timing, level, EQ curve, file contents...). Writes
    # job-out/rifforge_job_audit.json + controls_job_matrix.csv. Exit 1 on
    # any failed job, 2 if the control table itself is broken.
    add_executable(job_harness tests/job_harness.cpp)
    target_link_libraries(job_harness PRIVATE hem_core)
    target_include_directories(job_harness PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_definitions(job_harness PRIVATE
        "HEM_VST3_FIXTURE_DIR=\"${HEM_VST3_FIXTURE_DIR}\"")
    add_dependencies(job_harness HemTestGain)

    # Real plugin check: the plugins installed on this computer, HEM Elite
    # Rack and HEM Dark Matter among them. The Windows workflow installs both
    # and runs it; without them it fails and says what is missing.
    add_executable(real_plugins tests/real_plugins.cpp)
    target_link_libraries(real_plugins PRIVATE hem_core)
    target_include_directories(real_plugins PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests)

    # Real mouse and keyboard on the real app window (Windows only). The
    # Windows workflow runs it and keeps the pictures.
    if(WIN32)
        add_executable(real_clicks tests/real_clicks.cpp)
        target_link_libraries(real_clicks PRIVATE hem_core ole32 shell32 user32 gdi32)
        target_include_directories(real_clicks PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src)
    endif()

    # GPU compositor check (needs a display): draws every tab on the GPU and
    # on the CPU with the same controls and compares them pixel by pixel,
    # then times both paths. Exit 1 if the pictures disagree.
    if(HEM_BUILD_UI)
        add_executable(ui_gpu_check tests/ui_gpu_check.cpp)
        target_link_libraries(ui_gpu_check PRIVATE hem_core)
        target_include_directories(ui_gpu_check PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src)
        add_dependencies(ui_gpu_check gen_assets)
    endif()
endif()

message(STATUS "HEM RiffForge Studio: core library configured "
        "(UI=${HEM_BUILD_UI} VST3=${HEM_VST3_SDK_TAG} Audio=${HEM_BUILD_AUDIO_IO} "
        "Tests=${HEM_BUILD_TESTS} AVX2=${HEM_ENABLE_AVX2} "
        "Assets=${HEM_GENERATE_ASSETS})")
