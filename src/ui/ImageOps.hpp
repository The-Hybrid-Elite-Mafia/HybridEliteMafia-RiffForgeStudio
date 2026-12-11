#pragma once

// Load-time image work for the faceplate: resizing Steven's cut-outs to the
// exact size each control is drawn at, 9-slice stretching for buttons and
// bars, pre-rotated knob frames, value arcs, glow rings and meter needles.
//
// Everything here runs once when the assets load (UI thread), never per
// frame and never on the audio thread. Images are 8-bit RGBA, straight
// (not premultiplied) alpha, rows top first.

#include <cstdint>
#include <vector>

namespace hem::ui::img {

struct Image {
    int w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
    bool valid() const noexcept { return w > 0 && h > 0 && rgba.size() == std::size_t(w) * std::size_t(h) * 4u; }
};

// Area-weighted (shrinking) or bilinear (growing) resize, done on
// premultiplied colour so cut-out edges do not pick up dark fringes.
Image resize(const Image& src, int w, int h);

// Stretch keeping the corners: the four corners are scaled uniformly by the
// destination height (so rounded corners stay round), edges stretch along
// one axis, the centre along both. `cornerFrac` is the corner size as a
// fraction of the source's shorter side.
Image nineSlice(const Image& src, int w, int h, float cornerFrac = 0.30f);

// `src` turned clockwise by `degrees` about its centre and drawn into a
// w x h image (supersampled, so small knobs stay smooth).
Image rotated(const Image& src, int w, int h, float degrees);

// White ring arc (alpha only), for a knob's value: a faint full track from
// -135 to +135 degrees plus a bright arc from -135 to `toDeg`. Drawn
// tinted with the control's accent colour.
Image valueArc(int size, float toDeg, float thickness);

// Soft white glow just inside a rounded rectangle's border (lit buttons).
Image glowFrame(int w, int h, float radius, float width);

// A thin meter needle from a pivot below the centre of a w x h face,
// at `degrees` from straight up (alpha only, tint it).
Image needle(int w, int h, float degrees, float pivotYFrac, float lengthFrac);

// Colour multiply (keeps alpha): rgb *= k.
Image scaled(const Image& src, float k);

// Re-colour by luminance: grey levels of `src` become shades of (r,g,b),
// with a little extra brightness (lit step pads).
Image colorize(const Image& src, std::uint8_t r, std::uint8_t g, std::uint8_t b, float boost);

// Copy `src` into `dst` at (x, y), alpha-blended.
void blit(Image& dst, const Image& src, int x, int y);

} // namespace hem::ui::img
