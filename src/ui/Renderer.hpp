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
// at its exact (x,y,w,h), with value indicators and labels on top.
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
        TintImage,   // image `image`'s alpha, painted in `color` (text, glows, arcs)
    };
    Type        type  = Type::Image;
    int         image = -1;       // index into Renderer::imageKeys()
    Rect        rect{};
    Rgba8       color{};
    float       angleRad = 0.0f;  // KnobNeedle: 0 = straight up, clockwise
    int         radius   = 0;     // KnobNeedle: needle runs from 2 to radius-1 px
};

enum class Align : int { Left = 0, Center = 1, Right = 2 };

class Renderer {
public:
    struct Image {
        int w = 0, h = 0;
        std::vector<std::uint8_t> rgba;
        bool valid() const noexcept { return w > 0 && h > 0 && !rgba.empty(); }
    };

    // Frames per pre-rotated knob (-135 .. +135 degrees) and per meter needle.
    static constexpr int kKnobFrames   = 61;
    static constexpr int kNeedleFrames = 41;

    explicit Renderer(std::string faceplatesRoot);

    // Load the plates, Steven's cut-outs, the font, and make every image a
    // control or the faceplate overlay draws at its exact on-screen size
    // (resized cut-outs, rotated knob frames, value arcs, glows, needles,
    // letters). Missing files stay invalid and are drawn as a tinted
    // accent rectangle instead.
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
    int  imageIndex(std::string_view key) const noexcept { return indexOf(key); }

    // ---- Drawing helpers for the faceplate overlay ------------------------
    // Text in the HEM label font (Rajdhani Bold). `px` is snapped to the
    // nearest prepared size. `y` is the top of the line. Returns the width.
    int  text(std::vector<DrawOp>& out, std::string_view s, int x, int y, int px,
              Rgba8 color, Align align = Align::Left, int maxW = 0) const;
    // Text centred vertically in `r`, aligned horizontally, cut with "..."
    // if it does not fit. Lines split at '\n' are stacked.
    void textIn(std::vector<DrawOp>& out, std::string_view s, const Rect& r, int px,
                Rgba8 color, Align align = Align::Center) const;
    int  textWidth(std::string_view s, int px) const;
    int  lineHeight(int px) const;
    // An image by key, stretched over `r` (no-op if the key is unknown).
    void image(std::vector<DrawOp>& out, std::string_view key, const Rect& r) const;
    void tinted(std::vector<DrawOp>& out, std::string_view key, const Rect& r, Rgba8 c) const;
    // A meter needle frame for a face of size w x h at 0..1 (0 = far left).
    void needle(std::vector<DrawOp>& out, const Rect& face, float pos, Rgba8 c) const;

    // Everything a control can paint: its rect, plus the value arc around a
    // knob, a slider cap's overhang, a fader cap taller than its travel
    // step, and a label printed under or over it.
    static Rect artBounds(const ControlDecl& c) noexcept;

    // The value a "{v}" label shows, e.g. "1/16", "85%", "MONO".
    static std::string valueText(ParamId p, float v);

private:
    int  indexOf(std::string_view key) const noexcept;
    int  add(std::string key, Image img);
    Image loadPng(const std::string& path) const;

    void prepareControlArt();
    void prepareOverlayArt();
    void prepareFont();
    int  fontSize(int px) const noexcept;

    void drawSprite(PixelBuffer& dst, const Image& img, const Rect& r, const Rgba8* tint) const;
    static void drawKnobNeedle(PixelBuffer& dst, const DrawOp& op);

    std::string                           root_;
    std::vector<std::string>              keys_;     // image index -> key
    std::vector<Image>                    images_;   // image index -> pixels
    std::unordered_map<std::string, int>  index_;    // key -> image index
    bool                                  loaded_ = false;

    struct Glyph { int atlasX = 0, w = 0, bearing = 0; float advance = 0.0f; };
    std::unordered_map<std::uint32_t, Glyph> glyphs_;   // code point -> glyph (64 px master)
    int fontMasterPx_ = 64, fontCellH_ = 0, fontAscent_ = 0;
    std::vector<int> fontSizes_;
};

} // namespace hem::ui
