#pragma once

#include "ui/Renderer.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace hem::ui {

// GPU backend for the tab compositor.
//
// The CPU path (Renderer::paintTab) repaints all 1920x1080 pixels every
// frame and then ships ~8 MB to the graphics card. This class instead
// uploads every plate and sprite to the GPU ONCE (init) and, each frame,
// has the graphics card assemble the same picture from Renderer's draw
// list into an off-screen 1920x1080 texture. Only a few kilobytes of
// quad data cross the bus per frame.
//
// Output matches the CPU path: images use the same integer nearest-pixel
// mapping (texelFetch in the shader), knob needles are the same pixel
// stamps, bars / fills / outlines overwrite exactly like PixelBuffer.
// The only expected difference is rounding (at most 1/255) where a sprite
// edge is partly transparent.
//
// Needs a current OpenGL 3.2 context (GLSL 1.50). Every GL entry point
// past OpenGL 1.1 is looked up through the loader passed to init(), so it
// works with Windows' opengl32.dll as well as Mesa.
class GpuCompositor {
public:
    using ProcLoader = void* (*)(const char* name);

    GpuCompositor() = default;
    ~GpuCompositor();
    GpuCompositor(const GpuCompositor&)            = delete;
    GpuCompositor& operator=(const GpuCompositor&) = delete;

    // Load GL functions, compile the shader, create the 1920x1080 target
    // and upload every image the renderer knows. Returns false (with a
    // plain-English reason in error()) if any step fails; the caller then
    // keeps using the CPU path.
    bool init(const Renderer& renderer, ProcLoader loader);

    // Draw one frame's list into the off-screen target. Restores the
    // previously bound framebuffer, viewport, program, VAO and blend state.
    void render(const std::vector<DrawOp>& ops);

    // GL texture name of the finished 1920x1080 frame (row 0 = canvas top,
    // the same memory layout the CPU path uploads).
    unsigned int frameTexture() const noexcept { return colorTex_; }

    // Read the finished frame back into RGBA8 rows, canvas top first
    // (tests only -- this stalls the GPU).
    bool readBack(std::vector<std::uint8_t>& rgba) const;

    // Video memory used by the uploaded images + the frame target, bytes.
    std::size_t vramBytes() const noexcept { return vram_; }

    bool ready() const noexcept { return ready_; }
    const std::string& error() const noexcept { return error_; }

    // Release every GL object (needs the context current).
    void shutdown();

private:
    struct Vertex {
        float x, y;          // canvas pixels
        float rx, ry, rw, rh;// destination rect (image mapping)
        float r, g, b, a;    // solid colour (0..1)
        float mode;          // 0 = image, 1 = solid colour
        float tw, th;        // source image size in texels
    };

    void flush();
    void pushQuad(int x, int y, int w, int h, const Rect& map,
                  const Rgba8& color, float mode, int tw, int th);
    void beginBatch(unsigned int tex, bool blend);

    bool                       ready_ = false;
    std::string                error_;
    unsigned int               program_ = 0, vao_ = 0, vbo_ = 0, fbo_ = 0;
    unsigned int               colorTex_ = 0, whiteTex_ = 0;
    int                        locCanvas_ = -1, locTex_ = -1;
    std::vector<unsigned int>  textures_;   // per renderer image index (0 = missing)
    std::vector<int>           texW_, texH_;
    std::vector<Vertex>        verts_;
    unsigned int               batchTex_ = 0;
    bool                       batchBlend_ = false;
    std::size_t                vram_ = 0;
    std::size_t                vboCapacity_ = 0;
};

} // namespace hem::ui
