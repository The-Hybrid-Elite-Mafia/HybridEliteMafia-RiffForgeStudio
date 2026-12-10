#pragma once

#include "ui/ControlManifest.hpp"
#include "ui/PixelBuffer.hpp"
#include "ui/ParamBus.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace hem::ui {

// One drawing step of a tab, in 1920x1080 canvas pixels. A tab is the
// clean chassis plate plus every control sprite from the manifest, stamped
// at its exact (x,y,w,h), with value indicators on top.
//
// The same list feeds two backends that must agree:
//   * Renderer::paintTab   -- CPU, into a PixelBuffer (CI, PNG export, tests)
//   * GpuCompositor        -- OpenGL, every image uploaded to the GPU once,
//                             the frame assembled on the graphics card
struct DrawOp {
    enum class Type : std::uint8_t {
        Image,       // image `image` stretched (nearest) over `rect`, alpha-blended
        Clear,       // whole canvas to `color` (no plate available)
        FillRect,    // `rect` blended with `color` (missing-asset fallback)
        StrokeRect,  // 1-pixel outline of `rect` in `color`
        KnobNeedle,  // needle from the rect centre at angle `angleRad`
        Bar,         // solid `rect` in `color` (fader / slider indicator)
    };
    Type        type  = Type::Image;
    int         image = -1;       // index into Renderer::imageKeys()
    Rect        rect{};
    Rgba8       color{};
    float       angleRad = 0.0f;  // KnobNeedle: 0 = straight up, clockwise
    int         radius   = 0;     // KnobNeedle: needle runs from 2 to radius-1 px
};

class Renderer {
public:
    struct Image {
        int w = 0, h = 0;
        std::vector<std::uint8_t> rgba;
        bool valid() const noexcept { return w > 0 && h > 0 && !rgba.empty(); }
    };

    explicit Renderer(std::string faceplatesRoot);

    // Load every plate and sprite PNG once. Missing files stay invalid and
    // are drawn as a tinted accent rectangle instead.
    bool ensureAssetsLoaded();

    // The drawing steps for `tab` with the current knob/button values.
    // `out` is cleared and refilled; reuse it across frames to avoid
    // reallocating.
    void buildDrawList(Tab tab, const ParamBus& bus, std::vector<DrawOp>& out) const;

    // CPU backend: paint `tab` into dst (resized to 1920x1080 if needed).
    void paintTab(Tab tab, const ParamBus& bus, PixelBuffer& dst) const;

    // Execute an already-built list on the CPU.
    void execute(const std::vector<DrawOp>& ops, PixelBuffer& dst) const;

    // Every image a draw list can reference, by index (DrawOp::image).
    // Plates come first (5), then the sprites. Stable for the life of the
    // Renderer, so a GPU backend can upload them once and keep the indices.
    std::size_t  imageCount() const noexcept { return keys_.size(); }
    const Image& imageAt(std::size_t i) const noexcept;
    const std::string& imageKey(std::size_t i) const noexcept { return keys_[i]; }

private:
    int  indexOf(std::string_view key) const noexcept;

    void drawSprite(PixelBuffer& dst, const Image& img, const Rect& r) const;
    static void drawKnobNeedle(PixelBuffer& dst, const DrawOp& op);

    std::string                           root_;
    std::vector<std::string>              keys_;     // image index -> key
    std::vector<Image>                    images_;   // image index -> pixels
    std::unordered_map<std::string, int>  index_;    // key -> image index
    bool                                  loaded_ = false;
};

} // namespace hem::ui
