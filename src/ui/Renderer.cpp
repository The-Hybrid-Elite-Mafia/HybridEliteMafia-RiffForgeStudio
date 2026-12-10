#include "ui/Renderer.hpp"
#include "ui/Theme.hpp"
#include "MiniPngRead.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace hem::ui {

namespace {

const char* const kPlateNames[] = {
    "01_arrange_riff_lab_clean.png",
    "02_console_mixer_clean.png",
    "03_instrument_forge_clean.png",
    "04_beat_piano_roll_clean.png",
    "05_acestep_studio_clean.png",
};

Rgba8 themeAccent(Accent a) noexcept {
    switch (a) {
        case Accent::Cyan:  return {0x00, 0xF0, 0xFF, 0xFF};
        case Accent::Amber: return {0xFF, 0x8C, 0x00, 0xFF};
        case Accent::Green: return {0x00, 0xFF, 0x6A, 0xFF};
        case Accent::White: default: return {0xE0, 0xE6, 0xF0, 0xFF};
    }
}

// Map a SpriteKind + Accent + value-is-active flag to the filename on disk.
std::string spriteFileFor(SpriteKind k, Accent a, bool active) noexcept {
    switch (k) {
        case SpriteKind::KnobCap:        return "knob_cap_64.png";
        case SpriteKind::KnobRingCyan:   return "knob_ring_cyan_72.png";
        case SpriteKind::KnobRingAmber:  return "knob_ring_amber_72.png";
        case SpriteKind::KnobRingGreen:  return "knob_ring_green_72.png";
        case SpriteKind::FaderCapVert:   return "fader_cap_vertical.png";
        case SpriteKind::FaderTrackVert: return "fader_track_vertical.png";
        case SpriteKind::SliderCapHoriz: return "slider_cap_horizontal.png";
        case SpriteKind::SliderTrackH:   return "slider_track_horizontal.png";
        case SpriteKind::ToggleUp:       return active ? "toggle_down.png" : "toggle_up.png";
        case SpriteKind::ToggleDown:     return "toggle_down.png";
        case SpriteKind::ButtonPlay:     return active ? "button_play_lit.png"  : "button_play_unlit.png";
        case SpriteKind::ButtonStop:     return active ? "button_stop_lit.png"  : "button_stop_unlit.png";
        case SpriteKind::ButtonPause:    return active ? "button_pause_lit.png" : "button_pause_unlit.png";
        case SpriteKind::ButtonRec:      return active ? "button_rec_lit.png"   : "button_rec_unlit.png";
        case SpriteKind::ButtonLoop:     return active ? "button_loop_lit.png"  : "button_loop_unlit.png";
        case SpriteKind::ButtonMetro:    return active ? "button_metro_lit.png" : "button_metro_unlit.png";
        case SpriteKind::ButtonMute:     return active ? "button_mute_lit.png"  : "button_mute_unlit.png";
        case SpriteKind::ButtonSolo:     return active ? "button_solo_lit.png"  : "button_solo_unlit.png";
        case SpriteKind::ButtonPhase:    return active ? "button_phase_lit.png" : "button_phase_unlit.png";
        case SpriteKind::StepPad:
            if (!active) return "pad_off.png";
            switch (a) {
                case Accent::Amber: return "pad_on_amber.png";
                case Accent::Green: return "pad_on_green.png";
                default:            return "pad_on_cyan.png";
            }
        case SpriteKind::LedLadderSeg:
            switch (a) {
                case Accent::Amber: return "led_orange.png";
                case Accent::Green: return "led_green.png";
                default:            return "led_yellow.png";
            }
        case SpriteKind::VuNeedle:       return "vu_needle.png";
        case SpriteKind::PianoWhiteKey:  return active ? "piano_key_white_down.png" : "piano_key_white_up.png";
        case SpriteKind::PianoBlackKey:  return active ? "piano_key_black_down.png" : "piano_key_black_up.png";
        case SpriteKind::TransientMark:  return "transient_marker.png";
        case SpriteKind::PitchBlob:      return "pitch_blob.png";
        case SpriteKind::LaunchButton:   return "launch_button_small.png";
    }
    return "";
}

} // namespace

Renderer::Renderer(std::string faceplatesRoot) : root_(std::move(faceplatesRoot)) {}

bool Renderer::ensureAssetsLoaded() {
    if (loaded_) return true;
    loaded_ = true;
    static const char* const kSprites[] = {
        "knob_cap_64.png","knob_ring_cyan_72.png","knob_ring_amber_72.png","knob_ring_green_72.png",
        "fader_cap_vertical.png","fader_track_vertical.png",
        "slider_cap_horizontal.png","slider_track_horizontal.png",
        "toggle_up.png","toggle_down.png",
        "button_play_lit.png","button_play_unlit.png","button_stop_lit.png","button_stop_unlit.png",
        "button_pause_lit.png","button_pause_unlit.png","button_rec_lit.png","button_rec_unlit.png",
        "button_loop_lit.png","button_loop_unlit.png","button_metro_lit.png","button_metro_unlit.png",
        "button_mute_lit.png","button_mute_unlit.png","button_solo_lit.png","button_solo_unlit.png",
        "button_phase_lit.png","button_phase_unlit.png",
        "pad_off.png","pad_on_cyan.png","pad_on_amber.png","pad_on_green.png",
        "led_green.png","led_yellow.png","led_orange.png","led_red.png",
        "vu_needle.png",
        "piano_key_white_up.png","piano_key_white_down.png",
        "piano_key_black_up.png","piano_key_black_down.png",
        "transient_marker.png","pitch_blob.png",
        "launch_button_small.png","launch_button_large.png",
    };
    const auto add = [&](std::string key, const std::string& path) {
        Image e;
        hem::png::Image img;
        if (hem::png::load(path, img)) {
            e.w = static_cast<int>(img.width);
            e.h = static_cast<int>(img.height);
            e.rgba = std::move(img.pixels);
        }
        index_.emplace(key, static_cast<int>(keys_.size()));
        keys_.push_back(std::move(key));
        images_.push_back(std::move(e));
    };
    // Plates first, at indices 0..4 (index == Tab value).
    for (int i = 0; i < 5; ++i)
        add(std::string("plate/") + kPlateNames[i], root_ + "/clean_plates/" + kPlateNames[i]);
    for (const char* name : kSprites)
        add(name, root_ + "/sprites/" + name);
    return true;
}

const Renderer::Image& Renderer::imageAt(std::size_t i) const noexcept {
    static const Image empty;
    return i < images_.size() ? images_[i] : empty;
}

int Renderer::indexOf(std::string_view key) const noexcept {
    const auto it = index_.find(std::string(key));
    return it == index_.end() ? -1 : it->second;
}

void Renderer::drawSprite(PixelBuffer& dst, const Image& img, const Rect& r) const {
    if (!img.valid() || r.w <= 0 || r.h <= 0) return;
    // Nearest-neighbor scale from (img.w, img.h) -> (r.w, r.h)
    for (int py = 0; py < r.h; ++py) {
        const int sy = (py * img.h) / r.h;
        for (int px = 0; px < r.w; ++px) {
            const int sx = (px * img.w) / r.w;
            const std::size_t s = (static_cast<std::size_t>(sy) *
                                    static_cast<std::size_t>(img.w) +
                                    static_cast<std::size_t>(sx)) * 4u;
            const std::uint8_t sa = img.rgba[s + 3];
            if (sa == 0) continue;
            const int dx = r.x + px;
            const int dy = r.y + py;
            if (dx < 0 || dy < 0 || dx >= dst.width() || dy >= dst.height()) continue;
            Rgba8 c{img.rgba[s + 0], img.rgba[s + 1], img.rgba[s + 2], sa};
            if (sa < 255) {
                const Rgba8 under = dst.getPixel(dx, dy);
                const int a  = sa;
                const int ia = 255 - a;
                c.r = static_cast<std::uint8_t>((c.r * a + under.r * ia) / 255);
                c.g = static_cast<std::uint8_t>((c.g * a + under.g * ia) / 255);
                c.b = static_cast<std::uint8_t>((c.b * a + under.b * ia) / 255);
                c.a = 255;
            }
            dst.putPixel(dx, dy, c);
        }
    }
}

void Renderer::drawKnobNeedle(PixelBuffer& dst, const DrawOp& op) {
    const int cx = op.rect.x + op.rect.w / 2;
    const int cy = op.rect.y + op.rect.h / 2;
    const double sa = std::sin(static_cast<double>(op.angleRad));
    const double ca = std::cos(static_cast<double>(op.angleRad));
    for (int i = 2; i < op.radius; ++i) {
        const double fi = static_cast<double>(i);
        const int x = cx + static_cast<int>(sa * fi);
        const int y = cy - static_cast<int>(ca * fi);
        dst.putPixel(x,     y,     op.color);
        dst.putPixel(x + 1, y,     op.color);
        dst.putPixel(x,     y + 1, op.color);
    }
}

void Renderer::buildDrawList(Tab tab, const ParamBus& bus, std::vector<DrawOp>& out) const {
    out.clear();

    // 1) clean chassis plate.
    const int plateIdx = static_cast<int>(tab);
    if (imageAt(static_cast<std::size_t>(plateIdx)).valid()) {
        DrawOp op;
        op.type  = DrawOp::Type::Image;
        op.image = plateIdx;
        op.rect  = Rect{0, 0, kCanvasWidth, kCanvasHeight};
        out.push_back(op);
    } else {
        DrawOp op;
        op.type  = DrawOp::Type::Clear;
        op.color = Rgba8{0x0B, 0x0D, 0x10, 0xFF};
        out.push_back(op);
    }

    // 2) walk the manifest and stamp every control for this tab.
    std::size_t n = 0;
    const auto* m = controlManifest(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& c = m[i];
        if (c.tab != tab) continue;

        // The parameter this control shows right now (bank / selected
        // track applied) and where it sits in its range.
        const ControlKind kind  = controlKind(c);
        const ParamId     param = resolveParam(c, bus);
        const ParamSpec   spec  = paramSpec(param);
        const float       raw   = bus.get(param);
        const float       pos   = spec.known ? toNormalized(spec, raw) : 0.0f;

        bool active = false;
        switch (kind) {
            case ControlKind::Toggle:
            case ControlKind::Gate:
            case ControlKind::Momentary: active = raw >= 0.5f; break;
            case ControlKind::Radio:     active = std::fabs(raw - c.value) < 0.5f; break;
            default: break;
        }

        const Rgba8 accent = themeAccent(c.accent);
        const auto stamp = [&](const std::string& file, const Rect& r) {
            const int idx = indexOf(file);
            if (idx >= 0 && imageAt(static_cast<std::size_t>(idx)).valid()) {
                DrawOp op;
                op.type  = DrawOp::Type::Image;
                op.image = idx;
                op.rect  = r;
                out.push_back(op);
            } else {
                // Missing asset -> a filled rect in the accent color.
                DrawOp fill;
                fill.type  = DrawOp::Type::FillRect;
                fill.rect  = r;
                fill.color = accent;
                fill.color.a = 0x40;
                out.push_back(fill);
                DrawOp stroke;
                stroke.type  = DrawOp::Type::StrokeRect;
                stroke.rect  = r;
                stroke.color = accent;
                out.push_back(stroke);
            }
        };
        // 2-pixel indicator line across the middle of a fader / slider cap.
        const auto capLine = [&](const Rect& r) {
            DrawOp op;
            op.type  = DrawOp::Type::Bar;
            op.color = accent;
            if (r.w > r.h) {   // horizontal track: vertical line
                const int x = r.x + static_cast<int>(0.5f * static_cast<float>(r.w - 1));
                op.rect = Rect{x, r.y, 2, r.h};
            } else {           // vertical track: horizontal line
                const int y = r.y + r.h - 1 - static_cast<int>(0.5f * static_cast<float>(r.h - 1));
                op.rect = Rect{r.x, y, r.w, 2};
            }
            out.push_back(op);
        };

        if (kind == ControlKind::FaderVert) {
            // Track over the whole rect, cap at the value: top = maximum.
            const int travel = controlTravelPx(c);
            const int capY = c.rect.y + static_cast<int>(
                std::lround((1.0f - pos) * static_cast<float>(travel)));
            stamp("fader_track_vertical.png", c.rect);
            const Rect cap{c.rect.x, capY, c.rect.w, kFaderCapLength};
            stamp("fader_cap_vertical.png", cap);
            capLine(cap);
        } else if (kind == ControlKind::SliderHoriz) {
            const int travel = controlTravelPx(c);
            const int capX = c.rect.x + static_cast<int>(
                std::lround(pos * static_cast<float>(travel)));
            stamp("slider_track_horizontal.png", c.rect);
            const Rect cap{capX, c.rect.y, kSliderCapLength, c.rect.h};
            stamp("slider_cap_horizontal.png", cap);
            capLine(cap);
        } else {
            stamp(spriteFileFor(c.sprite, c.accent, active), c.rect);
            if (kind == ControlKind::Knob) {
                const float v = std::clamp(pos, 0.0f, 1.0f);
                // Sweep -135deg .. +135deg; v=0.5 is straight up.
                const int radius = (std::min(c.rect.w, c.rect.h) / 2) - 4;
                if (radius > 2) {
                    DrawOp op;
                    op.type     = DrawOp::Type::KnobNeedle;
                    op.rect     = c.rect;
                    op.color    = accent;
                    op.angleRad = (-135.0f + v * 270.0f) * 3.14159265f / 180.0f;
                    op.radius   = radius;
                    out.push_back(op);
                }
            }
        }
    }
}

void Renderer::execute(const std::vector<DrawOp>& ops, PixelBuffer& dst) const {
    if (dst.width() != kCanvasWidth || dst.height() != kCanvasHeight)
        dst.resize(kCanvasWidth, kCanvasHeight);
    for (const DrawOp& op : ops) {
        switch (op.type) {
            case DrawOp::Type::Image:
                drawSprite(dst, imageAt(static_cast<std::size_t>(op.image)), op.rect);
                break;
            case DrawOp::Type::Clear:
                dst.clear(op.color);
                break;
            case DrawOp::Type::FillRect:
                dst.fillRect(op.rect.x, op.rect.y, op.rect.w, op.rect.h, op.color);
                break;
            case DrawOp::Type::StrokeRect:
                dst.strokeRect(op.rect.x, op.rect.y, op.rect.w, op.rect.h, op.color);
                break;
            case DrawOp::Type::KnobNeedle:
                drawKnobNeedle(dst, op);
                break;
            case DrawOp::Type::Bar:
                for (int py = op.rect.y; py < op.rect.y + op.rect.h; ++py)
                    for (int px = op.rect.x; px < op.rect.x + op.rect.w; ++px)
                        dst.putPixel(px, py, op.color);
                break;
        }
    }
}

void Renderer::paintTab(Tab tab, const ParamBus& bus, PixelBuffer& dst) const {
    std::vector<DrawOp> ops;
    buildDrawList(tab, bus, ops);
    execute(ops, dst);
}

} // namespace hem::ui
