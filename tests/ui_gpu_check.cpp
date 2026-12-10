// =============================================================================
// ui_gpu_check — proves the GPU compositor draws the same picture as the CPU
// painter, then times both.
//
// For each of the 5 tabs and 4 control settings (defaults, two random
// sweeps, everything at maximum) it builds the frame both ways and compares
// every pixel. Then it times 200 frames of each path, waiting for the GPU
// to finish each one so the numbers are honest.
//
//   ui_gpu_check [repo-root] [--png <dir>]
//
// Needs a display with OpenGL 3.2 (a real desktop, or Xvfb + Mesa on Linux).
// Exit 0 = every pixel matches exactly, except pixels under a partly
// transparent sprite edge, which may differ by at most 1/255 (blend
// rounding); 1 = any other difference; 2 = no OpenGL.
// =============================================================================

#include "ui/ControlManifest.hpp"
#include "ui/GpuCompositor.hpp"
#include "ui/ParamBus.hpp"
#include "ui/PixelBuffer.hpp"
#include "ui/Renderer.hpp"
#include "ui/Theme.hpp"

#include <GLFW/glfw3.h>
#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif
#include <GL/gl.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

namespace {

using hem::ui::Tab;

void setState(hem::ui::ParamBus& bus, int state) {
    std::size_t n = 0;
    const auto* m = hem::ui::controlManifest(n);
    if (state == 0) return;                                   // defaults
    std::mt19937 rng(1234u + static_cast<unsigned>(state));
    std::uniform_real_distribution<float> u(0.0f, 1.0f);
    for (std::size_t i = 0; i < n; ++i)
        bus.set(m[i].param, state == 3 ? 1.0f : u(rng));
}

// Pixels where some sprite is partly transparent (alpha 1..254). Blending
// there is (src*a + dst*(255-a))/255: the CPU rounds down, a GPU rounds to
// nearest, so those pixels -- and only those -- may differ by 1/255.
std::vector<std::uint8_t> softEdgeMask(const hem::ui::Renderer& r,
                                       const std::vector<hem::ui::DrawOp>& ops) {
    const int W = hem::ui::kCanvasWidth, H = hem::ui::kCanvasHeight;
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(W) * static_cast<std::size_t>(H), 0);
    for (const auto& op : ops) {
        if (op.type != hem::ui::DrawOp::Type::Image) continue;
        const auto& img = r.imageAt(static_cast<std::size_t>(op.image));
        if (!img.valid() || op.rect.w <= 0 || op.rect.h <= 0) continue;
        for (int py = 0; py < op.rect.h; ++py) {
            const int sy = (py * img.h) / op.rect.h;
            for (int px = 0; px < op.rect.w; ++px) {
                const int sx = (px * img.w) / op.rect.w;
                const auto a = img.rgba[(static_cast<std::size_t>(sy) * static_cast<std::size_t>(img.w) +
                                         static_cast<std::size_t>(sx)) * 4u + 3u];
                const int dx = op.rect.x + px, dy = op.rect.y + py;
                if (a > 0 && a < 255 && dx >= 0 && dy >= 0 && dx < W && dy < H)
                    mask[static_cast<std::size_t>(dy) * static_cast<std::size_t>(W) + static_cast<std::size_t>(dx)] = 1;
            }
        }
    }
    return mask;
}

double medianOf(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0.0 : v[v.size() / 2];
}

} // namespace

int main(int argc, char** argv) {
    std::string root = ".";
    std::string pngDir;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--png" && i + 1 < argc) pngDir = argv[++i];
        else root = a;
    }

    if (!glfwInit()) { std::puts("FAIL  no display (glfwInit failed)"); return 2; }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    GLFWwindow* win = glfwCreateWindow(64, 64, "ui_gpu_check", nullptr, nullptr);
    if (!win) { std::puts("FAIL  could not create an OpenGL 3.2 context"); glfwTerminate(); return 2; }
    glfwMakeContextCurrent(win);
    glfwSwapInterval(0);
    std::printf("OpenGL: %s | %s\n",
                reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
                reinterpret_cast<const char*>(glGetString(GL_VERSION)));

    hem::ui::Renderer renderer(root + "/faceplates");
    renderer.ensureAssetsLoaded();
    std::size_t validImages = 0;
    for (std::size_t i = 0; i < renderer.imageCount(); ++i)
        if (renderer.imageAt(i).valid()) ++validImages;

    hem::ui::GpuCompositor gpu;
    if (!gpu.init(renderer, [](const char* n) -> void* {
            return reinterpret_cast<void*>(glfwGetProcAddress(n)); })) {
        std::printf("FAIL  GPU compositor did not start: %s\n", gpu.error().c_str());
        glfwDestroyWindow(win); glfwTerminate();
        return 1;
    }
    std::printf("Uploaded %zu of %zu images once: %.1f MB of video memory\n",
                validImages, renderer.imageCount(),
                static_cast<double>(gpu.vramBytes()) / (1024.0 * 1024.0));

    // ---- 1. Same picture? ------------------------------------------------
    hem::ui::PixelBuffer cpu(hem::ui::kCanvasWidth, hem::ui::kCanvasHeight);
    std::vector<std::uint8_t> got;
    std::vector<hem::ui::DrawOp> ops;
    const char* tabNames[] = {"arrange", "mixer", "instrument", "beat", "ace"};
    const char* stateNames[] = {"defaults", "random A", "random B", "all max"};
    const std::size_t pixels = static_cast<std::size_t>(hem::ui::kCanvasWidth) * hem::ui::kCanvasHeight;
    bool allOk = true;
    if (!pngDir.empty()) std::filesystem::create_directories(pngDir);

    for (int state = 0; state < 4; ++state) {
        hem::ui::ParamBus bus;
        setState(bus, state);
        for (int t = 0; t < 5; ++t) {
            const Tab tab = static_cast<Tab>(t);
            cpu.clear(hem::ui::Rgba8{0, 0, 0, 0});
            renderer.paintTab(tab, bus, cpu);
            renderer.buildDrawList(tab, bus, ops);
            gpu.render(ops);
            if (!gpu.readBack(got)) { std::puts("FAIL  could not read the GPU frame back"); allOk = false; continue; }

            const auto soft = softEdgeMask(renderer, ops);
            std::size_t exact = 0, off1 = 0, worse = 0, offOutsideSoft = 0;
            int maxDiff = 0;
            for (std::size_t p = 0; p < pixels; ++p) {
                int d = 0;
                for (int c = 0; c < 4; ++c)
                    d = std::max(d, std::abs(int(cpu.data()[p * 4 + static_cast<std::size_t>(c)]) -
                                             int(got[p * 4 + static_cast<std::size_t>(c)])));
                maxDiff = std::max(maxDiff, d);
                if (d == 0) ++exact; else if (d <= 1) ++off1; else ++worse;
                if (d != 0 && !soft[p]) ++offOutsideSoft;
            }
            const double pctExact = 100.0 * static_cast<double>(exact) / static_cast<double>(pixels);
            const bool ok = worse == 0 && offOutsideSoft == 0;
            allOk = allOk && ok;
            std::printf("%s  %-10s %-8s  %3zu draw steps  %.4f%% identical, %zu off by 1/255 (all on soft sprite edges: %s), %zu worse (max diff %d)\n",
                        ok ? "PASS" : "FAIL", tabNames[t], stateNames[state], ops.size(),
                        pctExact, off1, offOutsideSoft == 0 ? "yes" : "NO", worse, maxDiff);

            if (!pngDir.empty() && state == 1) {
                hem::ui::PixelBuffer out(hem::ui::kCanvasWidth, hem::ui::kCanvasHeight);
                std::memcpy(out.data(), got.data(), got.size());
                out.saveToPng(pngDir + "/gpu_" + tabNames[t] + ".png");
            }
        }
    }

    // ---- 2. How long does each path take? ---------------------------------
    // Each frame waits for the GPU (glFinish) so queued work is counted.
    hem::ui::ParamBus bus;
    setState(bus, 1);
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    const int frames = 200;
    std::vector<double> cpuPaint, cpuTotal, gpuTotal, gpuBuild;
    for (int f = 0; f < frames; ++f) {
        const Tab tab = static_cast<Tab>(f % 5);
        // CPU path: paint every pixel, upload ~8 MB.
        glFinish();
        const auto a0 = std::chrono::steady_clock::now();
        renderer.paintTab(tab, bus, cpu);
        const auto a1 = std::chrono::steady_clock::now();
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cpu.width(), cpu.height(), 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, cpu.data());
        glFinish();
        const auto a2 = std::chrono::steady_clock::now();
        // GPU path: build the list, let the card assemble it.
        const auto b0 = std::chrono::steady_clock::now();
        renderer.buildDrawList(tab, bus, ops);
        const auto b1 = std::chrono::steady_clock::now();
        gpu.render(ops);
        glFinish();
        const auto b2 = std::chrono::steady_clock::now();
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
        cpuPaint.push_back(ms(a1 - a0));
        cpuTotal.push_back(ms(a2 - a0));
        gpuBuild.push_back(ms(b1 - b0));
        gpuTotal.push_back(ms(b2 - b0));
    }
    glDeleteTextures(1, &tex);
    std::printf("\nTiming, median of %d frames on: %s\n", frames,
                reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    std::printf("  CPU path: paint %.2f ms + upload = %.2f ms per frame\n",
                medianOf(cpuPaint), medianOf(cpuTotal));
    std::printf("  GPU path: build list %.3f ms, whole frame %.2f ms\n",
                medianOf(gpuBuild), medianOf(gpuTotal));
    std::printf("  Per-frame data sent to the graphics card: CPU path %.1f MB, GPU path %zu draw steps\n",
                static_cast<double>(pixels * 4u) / (1024.0 * 1024.0), ops.size());

    gpu.shutdown();
    glfwDestroyWindow(win);
    glfwTerminate();
    std::printf("\n%s\n", allOk ? "RESULT: GPU frames match the CPU painter" : "RESULT: MISMATCH");
    return allOk ? 0 : 1;
}
