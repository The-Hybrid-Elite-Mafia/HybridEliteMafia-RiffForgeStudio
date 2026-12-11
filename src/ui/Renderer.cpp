#include "ui/Renderer.hpp"
#include "ui/FaceLayout.hpp"
#include "ui/FaceOverlay.hpp"
#include "ui/ImageOps.hpp"
#include "ui/Theme.hpp"
#include "MiniPngRead.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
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

constexpr Rgba8 kSoftText{0xD6, 0xDC, 0xE6, 0xFF};
constexpr Rgba8 kDimText {0x8E, 0x96, 0xA4, 0xFF};

Rgba8 themeAccent(Accent a) noexcept {
    switch (a) {
        case Accent::Cyan:  return {0x00, 0xF0, 0xFF, 0xFF};
        case Accent::Amber: return {0xFF, 0x8C, 0x00, 0xFF};
        case Accent::Green: return {0x00, 0xFF, 0x6A, 0xFF};
        case Accent::White: default: return {0xE0, 0xE6, 0xF0, 0xFF};
    }
}
const char* accentName(Accent a) noexcept {
    switch (a) {
        case Accent::Cyan:  return "cyan";
        case Accent::Amber: return "amber";
        case Accent::Green: return "green";
        default:            return "white";
    }
}

// Map a SpriteKind + Accent + value-is-active flag to the filename on disk
// (the generated stand-in sprites, used by controls without a skin).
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

std::string sizeKey(std::string_view base, int w, int h) {
    return std::string(base) + "@" + std::to_string(w) + "x" + std::to_string(h);
}

bool startsWith(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }

// How a skinned control is drawn (decided the same way when the art is
// prepared and when a frame is built).
enum class Look { None, Knob, ValueBox, Wheel, FaderCap, Slider, Switch, Pad, WhiteKey, BlackKey, Button };

Look lookOf(const ControlDecl& c) {
    if (c.skin.empty()) return Look::None;
    // An on/off switch drawn as a little slider: track + cap at either end.
    if (controlKind(c) == ControlKind::Toggle && c.skin.size() > 5 &&
        c.skin.substr(c.skin.size() - 5) == "/mini")
        return Look::Switch;
    switch (controlKind(c)) {
        // A knob drawn as a recessed box showing its value as text
        // (QUANTIZE 85%, RR 2, MONO/POLY); dragged up/down like a knob.
        case ControlKind::Knob:
            return c.label.find("{v}") != std::string_view::npos ? Look::ValueBox : Look::Knob;
        case ControlKind::FaderVert:   return c.skin.find("wheel") != std::string_view::npos ? Look::Wheel : Look::FaderCap;
        case ControlKind::SliderHoriz: return Look::Slider;
        default: break;
    }
    if (c.sprite == SpriteKind::StepPad)       return Look::Pad;
    if (c.sprite == SpriteKind::PianoWhiteKey) return Look::WhiteKey;
    if (c.sprite == SpriteKind::PianoBlackKey) return Look::BlackKey;
    return Look::Button;
}

// The rect a control's art covers (white keys reach up behind the blacks).
Rect drawRect(const ControlDecl& c, Look look) {
    if (look == Look::WhiteKey)
        return {c.rect.x, layout::kKeyDrawTop, c.rect.w, c.rect.y + c.rect.h - layout::kKeyDrawTop};
    return c.rect;
}

int arcSize(const Rect& r) { return std::max(r.w, r.h) + 16; }
int sliderCapW(const Rect&) { return kSliderCapLength; }
int faderCapH(const Rect& r, const Renderer::Image& cap) {
    if (!cap.valid()) return kFaderCapLength;
    return std::clamp(static_cast<int>(std::lround(double(r.w) * cap.h / cap.w)), kFaderCapLength, 80);
}

img::Image toImg(const Renderer::Image& r) { img::Image o; o.w = r.w; o.h = r.h; o.rgba = r.rgba; return o; }
Renderer::Image fromImg(img::Image&& i) { Renderer::Image o; o.w = i.w; o.h = i.h; o.rgba = std::move(i.rgba); return o; }

// Uniform resize when the shapes match, 9-slice when the control is much
// wider (or taller) than the cut-out, so rounded corners stay round.
img::Image fitTo(const img::Image& src, int w, int h) {
    const double as = double(src.w) / src.h, ad = double(w) / h;
    if (std::fabs(as - ad) / as < 0.18) return img::resize(src, w, h);
    return img::nineSlice(src, w, h, 0.28f);
}

// UTF-8 -> code points (labels use a few symbols: Ø, •, —).
std::vector<std::uint32_t> decode(std::string_view s) {
    std::vector<std::uint32_t> out;
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) { out.push_back(c); ++i; }
        else if ((c >> 5) == 0x6 && i + 1 < s.size()) {
            out.push_back(((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu)); i += 2;
        } else if ((c >> 4) == 0xE && i + 2 < s.size()) {
            out.push_back(((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 2]) & 0x3Fu)); i += 3;
        } else { ++i; }
    }
    return out;
}

std::string fmtFloat(float v, int decimals) {
    char b[32];
    std::snprintf(b, sizeof b, "%.*f", decimals, static_cast<double>(v));
    return b;
}

} // namespace

std::string Renderer::valueText(ParamId p, float v) {
    const int iv = static_cast<int>(std::lround(v));
    switch (p) {
        case ParamId::Beat_StepResolution: return iv <= 0 ? "1/8" : (iv >= 2 ? "1/32" : "1/16");
        case ParamId::Beat_PatternLength:  return std::to_string(iv) + " STEPS";
        case ParamId::Piano_Quantize:      return std::to_string(static_cast<int>(std::lround(v * 100.0f))) + "%";
        case ParamId::OneNote_RoundRobin:  return std::to_string(iv);
        case ParamId::OneNote_MonoPoly:    return iv <= 0 ? "MONO" : "POLY";
        default: return fmtFloat(v, 2);
    }
}

Renderer::Renderer(std::string faceplatesRoot) : root_(std::move(faceplatesRoot)) {}

Rect Renderer::artBounds(const ControlDecl& c) noexcept {
    const Look look = lookOf(c);
    Rect r = drawRect(c, look);
    const auto grow = [&](int l, int t, int rr, int b) { r = {r.x - l, r.y - t, r.w + l + rr, r.h + t + b}; };
    switch (look) {
        case Look::Knob: {
            const int s = arcSize(r);
            const int ex = (s - r.w + 1) / 2 + 1, ey = (s - r.h + 1) / 2 + 1;
            grow(ex, ey, ex, ey + (c.label.empty() ? 0 : 16));
            if (!c.label.empty()) grow(20, 0, 20, 0);
            break;
        }
        case Look::Slider:
        case Look::Switch:   grow(0, c.label.empty() ? 3 : 16, 0, 3); break;
        case Look::FaderCap: grow(0, 28, 0, 28); break;
        case Look::None:
            if (controlKind(c) == ControlKind::FaderVert || controlKind(c) == ControlKind::SliderHoriz) grow(0, 0, 0, kFaderCapLength);
            break;
        default: break;
    }
    return r;
}

Renderer::Image Renderer::loadPng(const std::string& path) const {
    Image e;
    hem::png::Image img;
    if (hem::png::load(path, img)) {
        e.w = static_cast<int>(img.width);
        e.h = static_cast<int>(img.height);
        e.rgba = std::move(img.pixels);
    }
    return e;
}

int Renderer::add(std::string key, Image img) {
    const auto it = index_.find(key);
    if (it != index_.end()) return it->second;
    const int idx = static_cast<int>(keys_.size());
    index_.emplace(key, idx);
    keys_.push_back(std::move(key));
    images_.push_back(std::move(img));
    return idx;
}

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
    // Plates first, at indices 0..4 (index == Tab value).
    for (int i = 0; i < 5; ++i)
        add(std::string("plate/") + kPlateNames[i], loadPng(root_ + "/clean_plates/" + kPlateNames[i]));
    for (const char* name : kSprites)
        add(name, loadPng(root_ + "/sprites/" + name));
    prepareFont();
    prepareControlArt();
    prepareOverlayArt();
    return true;
}

// ---- Art preparation (load time) ------------------------------------------

void Renderer::prepareControlArt() {
    std::unordered_map<std::string, img::Image> skins;
    const auto skin = [&](std::string_view name) -> const img::Image& {
        const std::string k(name);
        auto it = skins.find(k);
        if (it == skins.end()) {
            Image e = loadPng(root_ + "/skins/" + k + ".png");
            it = skins.emplace(k, toImg(e)).first;
        }
        return it->second;
    };
    const auto have = [&](const std::string& key) { return index_.count(key) != 0; };

    std::size_t n = 0;
    const auto* m = controlManifest(n);
    for (std::size_t i = 0; i < n; ++i) {
        const ControlDecl& c = m[i];
        const Look look = lookOf(c);
        if (look == Look::None || c.skin == "none") {
            if (c.skin == "none") {
                const std::string g = sizeKey("glow", c.rect.w, c.rect.h);
                if (!have(g)) add(g, fromImg(img::glowFrame(c.rect.w, c.rect.h, static_cast<float>(std::min(c.rect.w, c.rect.h)) * 0.22f, 5.0f)));
            }
            continue;
        }
        const Rect r = drawRect(c, look);
        switch (look) {
            case Look::Knob: {
                const img::Image& src = skin(c.skin);
                if (!src.valid()) break;
                for (int f = 0; f < kKnobFrames; ++f) {
                    const std::string k = sizeKey(std::string("k:") + std::string(c.skin), r.w, r.h) + "#" + std::to_string(f);
                    if (have(k)) break;
                    const float deg = -135.0f + 270.0f * float(f) / float(kKnobFrames - 1);
                    add(k, fromImg(img::rotated(src, r.w, r.h, deg)));
                }
                const int s = arcSize(r);
                for (int f = 0; f < kKnobFrames; ++f) {
                    const std::string k = "arc@" + std::to_string(s) + "#" + std::to_string(f);
                    if (have(k)) break;
                    const float deg = -135.0f + 270.0f * float(f) / float(kKnobFrames - 1);
                    add(k, fromImg(img::valueArc(s, f == 0 ? -136.0f : deg, std::max(2.0f, static_cast<float>(s) / 26.0f))));
                }
                break;
            }
            case Look::Wheel: {
                const std::string k = sizeKey("s:" + std::string(c.skin), r.w, r.h);
                if (!have(k)) add(k, fromImg(img::resize(skin(c.skin), r.w, r.h)));
                break;
            }
            case Look::FaderCap: {
                const img::Image& src = skin(c.skin);
                Image tmp; tmp.w = src.w; tmp.h = src.h;
                const int h = faderCapH(r, tmp);
                const std::string k = sizeKey("s:" + std::string(c.skin), r.w, h);
                const int idx = have(k) ? index_.at(k) : add(k, fromImg(img::resize(src, r.w, h)));
                index_.emplace(sizeKey("fcap:" + std::string(c.skin), r.w, r.h), idx);
                break;
            }
            case Look::Slider:
            case Look::Switch: {
                std::string capSkin;
                if (startsWith(c.skin, "cap:")) {
                    capSkin = std::string(c.skin.substr(4));
                } else {
                    const std::string track = std::string(c.skin) + "_track";
                    const std::string k = sizeKey("s:" + track, r.w, r.h);
                    if (!have(k)) add(k, fromImg(img::nineSlice(skin(track), r.w, r.h, 0.45f)));
                    capSkin = std::string(c.skin) + "_cap";
                }
                const int cw = sliderCapW(r), ch = r.h + 6;
                const std::string k = sizeKey("s:" + capSkin, cw, ch);
                if (!have(k)) add(k, fromImg(img::resize(skin(capSkin), cw, ch)));
                break;
            }
            case Look::Pad: {
                const std::string off = std::string(c.skin) + "_off";
                const std::string on  = std::string(c.skin) + "_on";
                const std::string k0 = sizeKey("s:" + off, r.w, r.h);
                if (!have(k0)) add(k0, fromImg(img::resize(skin(off), r.w, r.h)));
                const std::string k1 = sizeKey("s:" + on, r.w, r.h) + "~" + accentName(c.accent);
                if (!have(k1)) {
                    const Rgba8 a = themeAccent(c.accent);
                    add(k1, fromImg(img::colorize(img::resize(skin(on), r.w, r.h), a.r, a.g, a.b, 2.6f)));
                }
                break;
            }
            case Look::WhiteKey:
            case Look::BlackKey: {
                const std::string k = sizeKey("s:" + std::string(c.skin), r.w, r.h);
                if (!have(k)) {
                    img::Image up = img::resize(skin(c.skin), r.w, r.h);
                    add("dn:" + k.substr(2), fromImg(look == Look::WhiteKey ? img::colorize(up, 0x9F, 0xF8, 0xFF, 1.0f)
                                                                            : img::scaled(up, 1.9f)));
                    add(k, fromImg(std::move(up)));
                }
                break;
            }
            case Look::ValueBox:
            case Look::Button: {
                const std::string k = sizeKey("s:" + std::string(c.skin), r.w, r.h);
                if (!have(k)) add(k, fromImg(fitTo(skin(c.skin), r.w, r.h)));
                const std::string g = sizeKey("glow", r.w, r.h);
                if (!have(g)) add(g, fromImg(img::glowFrame(r.w, r.h, static_cast<float>(std::min(r.w, r.h)) * 0.22f, std::max(3.0f, static_cast<float>(std::min(r.w, r.h)) * 0.16f))));
                break;
            }
            case Look::None: break;
        }
    }
}

void Renderer::prepareOverlayArt() {
    for (const Rect& r : faceGlowRects()) {
        const std::string g = sizeKey("glow", r.w, r.h);
        if (!index_.count(g)) add(g, fromImg(img::glowFrame(r.w, r.h, static_cast<float>(std::min(r.w, r.h)) * 0.25f, 6.0f)));
    }
    // VU meters: one in each plate's bottom-centre window, two on the
    // mixer's master section.
    std::vector<std::pair<std::string, Rect>> faces;
    for (int t = 0; t < 5; ++t) {
        const auto& g = layout::kTop[static_cast<std::size_t>(t)];
        faces.emplace_back(std::string(g.skin) + "/vu", Rect{g.bottomWindow.x + 3, g.bottomWindow.y + 3,
                                                             g.bottomWindow.w - 6, g.bottomWindow.h - 6});
    }
    faces.emplace_back("mix/vu", Rect{layout::kMixMasterL.x + 3, layout::kMixMasterL.y + 3, layout::kMixMasterL.w - 6, layout::kMixMasterL.h - 6});
    for (const auto& [name, r] : faces) {
        const std::string k = sizeKey("s:" + name, r.w, r.h);
        if (!index_.count(k)) {
            Image e = loadPng(root_ + "/skins/" + name + ".png");
            if (e.valid()) add(k, fromImg(img::resize(toImg(e), r.w, r.h)));
        }
        for (int f = 0; f < kNeedleFrames; ++f) {
            const std::string nk = sizeKey("needle", r.w, r.h) + "#" + std::to_string(f);
            if (index_.count(nk)) break;
            const float deg = -46.0f + 92.0f * float(f) / float(kNeedleFrames - 1);
            add(nk, fromImg(img::needle(r.w, r.h, deg, 1.32f, 1.12f)));
        }
    }
}

void Renderer::prepareFont() {
    std::ifstream f(root_ + "/font/rajdhani_bold_64.txt");
    Image atlas = loadPng(root_ + "/font/rajdhani_bold_64.png");
    if (!f || !atlas.valid()) return;
    std::string line;
    if (!std::getline(f, line)) return;
    {
        std::istringstream hs(line);
        int desc = 0;
        hs >> fontMasterPx_ >> fontAscent_ >> desc >> fontCellH_;
    }
    while (std::getline(f, line)) {
        std::istringstream ls(line);
        std::uint32_t code = 0; Glyph g;
        if (ls >> code >> g.atlasX >> g.w >> g.bearing >> g.advance) glyphs_[code] = g;
    }
    const img::Image a = toImg(atlas);
    fontSizes_ = {9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28};
    for (int px : fontSizes_) {
        const double k = double(px) / fontMasterPx_;
        const int gh = std::max(1, static_cast<int>(std::lround(fontCellH_ * k)));
        for (const auto& [code, g] : glyphs_) {
            if (g.w <= 1 && code == 32) continue;
            img::Image cell;
            cell.w = g.w; cell.h = fontCellH_;
            cell.rgba.resize(std::size_t(cell.w) * std::size_t(cell.h) * 4u);
            for (int y = 0; y < cell.h; ++y)
                for (int x = 0; x < cell.w; ++x) {
                    const std::size_t s = (std::size_t(y) * std::size_t(a.w) + std::size_t(g.atlasX + x)) * 4u;
                    const std::size_t d = (std::size_t(y) * std::size_t(cell.w) + std::size_t(x)) * 4u;
                    for (int ch = 0; ch < 4; ++ch) cell.rgba[d + std::size_t(ch)] = a.rgba[s + std::size_t(ch)];
                }
            const int gw = std::max(1, static_cast<int>(std::lround(g.w * k)));
            add("font/" + std::to_string(px) + "/" + std::to_string(code), fromImg(img::resize(cell, gw, gh)));
        }
    }
}

int Renderer::fontSize(int px) const noexcept {
    if (fontSizes_.empty()) return px;
    int best = fontSizes_.front();
    for (int s : fontSizes_) if (std::abs(s - px) < std::abs(best - px)) best = s;
    return best;
}

const Renderer::Image& Renderer::imageAt(std::size_t i) const noexcept {
    static const Image empty;
    return i < images_.size() ? images_[i] : empty;
}

int Renderer::indexOf(std::string_view key) const noexcept {
    const auto it = index_.find(std::string(key));
    return it == index_.end() ? -1 : it->second;
}

// ---- Overlay helpers -------------------------------------------------------

int Renderer::lineHeight(int px) const {
    const int s = fontSize(px);
    return fontCellH_ > 0 ? static_cast<int>(std::lround(fontCellH_ * double(s) / fontMasterPx_)) : s;
}

int Renderer::textWidth(std::string_view s, int px) const {
    const double k = double(fontSize(px)) / fontMasterPx_;
    double w = 0.0;
    for (std::uint32_t c : decode(s)) {
        const auto it = glyphs_.find(c);
        w += (it != glyphs_.end() ? static_cast<double>(it->second.advance) : fontMasterPx_ * 0.5) * k;
    }
    return static_cast<int>(std::lround(w));
}

int Renderer::text(std::vector<DrawOp>& out, std::string_view s, int x, int y, int px,
                   Rgba8 color, Align align, int maxW) const {
    const int size = fontSize(px);
    std::string str(s);
    if (maxW > 0 && textWidth(str, size) > maxW) {
        while (!str.empty() && textWidth(str + "...", size) > maxW) str.pop_back();
        str += "...";
    }
    const int w = textWidth(str, size);
    double pen = x;
    if (align == Align::Center) pen = x - w * 0.5;
    else if (align == Align::Right) pen = x - w;
    const double k = double(size) / fontMasterPx_;
    const std::string prefix = "font/" + std::to_string(size) + "/";
    // Line box: drop 2 px of the cell's top padding so `y` is the top.
    const int top = y - static_cast<int>(std::lround(2 * k));
    for (std::uint32_t c : decode(str)) {
        const auto it = glyphs_.find(c);
        if (it == glyphs_.end()) { pen += fontMasterPx_ * 0.5 * k; continue; }
        const int idx = indexOf(prefix + std::to_string(c));
        if (idx >= 0) {
            const Image& g = images_[static_cast<std::size_t>(idx)];
            DrawOp op;
            op.type  = DrawOp::Type::TintImage;
            op.image = idx;
            op.rect  = Rect{static_cast<int>(std::lround(pen + it->second.bearing * k)), top, g.w, g.h};
            op.color = color;
            out.push_back(op);
        }
        pen += static_cast<double>(it->second.advance) * k;
    }
    return w;
}

void Renderer::textIn(std::vector<DrawOp>& out, std::string_view s, const Rect& r, int px,
                      Rgba8 color, Align align) const {
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= s.size(); ++i)
        if (i == s.size() || s[i] == '\n') { lines.push_back(s.substr(start, i - start)); start = i + 1; }
    int size = fontSize(px);
    const int capH = static_cast<int>(std::lround(fontAscent_ * double(size) / fontMasterPx_ * 0.72));
    const int lh = static_cast<int>(std::lround(size * 1.05));
    const int total = capH + (static_cast<int>(lines.size()) - 1) * lh;
    int y = r.y + (r.h - total) / 2 - static_cast<int>(std::lround((fontAscent_ * double(size) / fontMasterPx_) - capH));
    for (auto ln : lines) {
        const int x = align == Align::Left ? r.x + 6 : (align == Align::Right ? r.x + r.w - 6 : r.x + r.w / 2);
        text(out, ln, x, y, size, color, align, r.w - 8);
        y += lh;
    }
}

void Renderer::image(std::vector<DrawOp>& out, std::string_view key, const Rect& r) const {
    const int idx = indexOf(key);
    if (idx < 0) return;
    DrawOp op;
    op.type = DrawOp::Type::Image;
    op.image = idx;
    op.rect = r;
    out.push_back(op);
}

void Renderer::tinted(std::vector<DrawOp>& out, std::string_view key, const Rect& r, Rgba8 c) const {
    const int idx = indexOf(key);
    if (idx < 0) return;
    DrawOp op;
    op.type = DrawOp::Type::TintImage;
    op.image = idx;
    op.rect = r;
    op.color = c;
    out.push_back(op);
}

void Renderer::needle(std::vector<DrawOp>& out, const Rect& face, float pos, Rgba8 c) const {
    const int f = std::clamp(static_cast<int>(std::lround(pos * (kNeedleFrames - 1))), 0, kNeedleFrames - 1);
    tinted(out, sizeKey("needle", face.w, face.h) + "#" + std::to_string(f), face, c);
}

// ---- Drawing ----------------------------------------------------------------

void Renderer::drawSprite(PixelBuffer& dst, const Image& img, const Rect& r, const Rgba8* tint) const {
    if (!img.valid() || r.w <= 0 || r.h <= 0) return;
    // Nearest-neighbor scale from (img.w, img.h) -> (r.w, r.h)
    for (int py = 0; py < r.h; ++py) {
        const int dy = r.y + py;
        if (dy < 0 || dy >= dst.height()) continue;
        const int sy = (py * img.h) / r.h;
        for (int px = 0; px < r.w; ++px) {
            const int dx = r.x + px;
            if (dx < 0 || dx >= dst.width()) continue;
            const int sx = (px * img.w) / r.w;
            const std::size_t s = (static_cast<std::size_t>(sy) *
                                    static_cast<std::size_t>(img.w) +
                                    static_cast<std::size_t>(sx)) * 4u;
            std::uint8_t sa = img.rgba[s + 3];
            Rgba8 c{img.rgba[s + 0], img.rgba[s + 1], img.rgba[s + 2], sa};
            if (tint) {
                sa = static_cast<std::uint8_t>((sa * tint->a + 127) / 255);
                c = Rgba8{tint->r, tint->g, tint->b, sa};
            }
            if (sa == 0) continue;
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
        // A control with no strip behind it (bank 5's empty slots) draws dim.
        const bool unbound = param == ParamId::None;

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
        const auto bar = [&](const Rect& r, Rgba8 col) {
            DrawOp op;
            op.type  = DrawOp::Type::Bar;
            op.color = col;
            op.rect  = r;
            out.push_back(op);
        };
        // 2-pixel indicator line across the middle of a fader / slider cap.
        const auto capLine = [&](const Rect& r) {
            if (r.w > r.h) {   // horizontal track: vertical line
                const int x = r.x + static_cast<int>(0.5f * static_cast<float>(r.w - 1));
                bar(Rect{x, r.y, 2, r.h}, accent);
            } else {           // vertical track: horizontal line
                const int y = r.y + r.h - 1 - static_cast<int>(0.5f * static_cast<float>(r.h - 1));
                bar(Rect{r.x, y, r.w, 2}, accent);
            }
        };
        const auto label = [&](std::string_view l, const Rect& r, bool lit) {
            if (l.empty()) return;
            std::string s(l);
            const auto at = s.find("{v}");
            if (at != std::string::npos) s.replace(at, 3, valueText(param, raw));
            int lines = 1;
            for (char ch : s) if (ch == '\n') ++lines;
            int px = std::clamp(static_cast<int>(std::lround(r.h * (lines > 1 ? 0.30 : 0.46))), 10, 20);
            while (px > 10 && textWidth(s.substr(0, s.find('\n')), px) > r.w - 10) --px;
            // Dark lettering on the gold plates, like engraved brass.
            const bool gold = c.skin.find("gold") != std::string_view::npos;
            const Rgba8 col = unbound ? kDimText : gold ? (lit ? Rgba8{0x10, 0x08, 0x00, 0xFF} : Rgba8{0x2A, 0x18, 0x04, 0xFF})
                                                        : (lit ? accent : kSoftText);
            textIn(out, s, r, px, col);
        };

        const Look look = lookOf(c);
        if (look == Look::None) {
            // ---- The generated stand-in sprites --------------------------
            if (kind == ControlKind::FaderVert) {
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
            continue;
        }

        // ---- Steven's art ---------------------------------------------------
        const Rect r = drawRect(c, look);
        const std::string base = sizeKey("s:" + std::string(c.skin), r.w, r.h);
        switch (look) {
            case Look::Knob: {
                const int f = std::clamp(static_cast<int>(std::lround(pos * (kKnobFrames - 1))), 0, kKnobFrames - 1);
                const int s = arcSize(r);
                const Rect ar{r.x + r.w / 2 - s / 2, r.y + r.h / 2 - s / 2, s, s};
                tinted(out, "arc@" + std::to_string(s) + "#" + std::to_string(unbound ? 0 : f), ar, accent);
                stamp(sizeKey("k:" + std::string(c.skin), r.w, r.h) + "#" + std::to_string(f), r);
                if (!c.label.empty())
                    text(out, c.label, r.x + r.w / 2, r.y + r.h + 3, r.w < 40 ? 10 : 12, kSoftText, Align::Center);
                break;
            }
            case Look::ValueBox:
                stamp(base, r);
                label(c.label, r, true);
                break;
            case Look::Wheel: {
                stamp(base, r);
                const int y = r.y + r.h - 3 - static_cast<int>(std::lround(pos * static_cast<float>(r.h - 6)));
                bar(Rect{r.x + 3, y, r.w - 6, 2}, accent);
                break;
            }
            case Look::FaderCap: {
                const int travel = controlTravelPx(c);
                const int capY = c.rect.y + static_cast<int>(std::lround((1.0f - pos) * static_cast<float>(travel)));
                const int idx = indexOf(sizeKey("fcap:" + std::string(c.skin), r.w, r.h));
                const int ch = idx >= 0 ? images_[static_cast<std::size_t>(idx)].h : kFaderCapLength;
                const Rect cap{c.rect.x, capY + kFaderCapLength / 2 - ch / 2, c.rect.w, ch};
                if (idx >= 0) {
                    DrawOp op;
                    op.type = DrawOp::Type::Image;
                    op.image = idx;
                    op.rect = cap;
                    out.push_back(op);
                } else {
                    stamp("fader_cap_vertical.png", cap);
                }
                bar(Rect{cap.x + 4, cap.y + ch / 2 - 1, cap.w - 8, 2}, accent);
                break;
            }
            case Look::Slider: {
                std::string capSkin;
                if (startsWith(c.skin, "cap:")) capSkin = std::string(c.skin.substr(4));
                else {
                    stamp(sizeKey("s:" + std::string(c.skin) + "_track", r.w, r.h), r);
                    capSkin = std::string(c.skin) + "_cap";
                }
                const int travel = controlTravelPx(c);
                const int capX = c.rect.x + static_cast<int>(std::lround(pos * static_cast<float>(travel)));
                const int lit = capX + kSliderCapLength / 2 - (r.x + 4);
                if (lit > 0 && !unbound) bar(Rect{r.x + 4, r.y + r.h / 2 - 1, lit, 3}, accent);
                stamp(sizeKey("s:" + capSkin, sliderCapW(r), r.h + 6), Rect{capX, r.y - 3, kSliderCapLength, r.h + 6});
                if (!c.label.empty())
                    text(out, c.label, r.x, r.y - 15, 11, kSoftText, Align::Left);
                break;
            }
            case Look::Switch: {
                stamp(sizeKey("s:" + std::string(c.skin) + "_track", r.w, r.h), r);
                const std::string capSkin = std::string(c.skin) + "_cap";
                const int travel = std::max(0, r.w - kSliderCapLength);
                const int capX = r.x + (active ? travel : 0);
                if (active) bar(Rect{r.x + 4, r.y + r.h / 2 - 1, travel, 3}, accent);
                stamp(sizeKey("s:" + capSkin, sliderCapW(r), r.h + 6), Rect{capX, r.y - 3, kSliderCapLength, r.h + 6});
                break;
            }
            case Look::Pad:
                stamp(active ? sizeKey("s:" + std::string(c.skin) + "_on", r.w, r.h) + "~" + accentName(c.accent)
                             : sizeKey("s:" + std::string(c.skin) + "_off", r.w, r.h), r);
                break;
            case Look::WhiteKey:
            case Look::BlackKey:
                stamp(active ? "dn:" + base.substr(2) : base, r);
                break;
            case Look::Button:
                if (c.skin != "none") stamp(base, r);
                if (active || (kind == ControlKind::Radio && active))
                    tinted(out, sizeKey("glow", r.w, r.h), r, accent);
                if (c.skin != "none") label(c.label, r, active);
                break;
            case Look::None: break;
        }
    }
}

void Renderer::execute(const std::vector<DrawOp>& ops, PixelBuffer& dst) const {
    if (dst.width() != kCanvasWidth || dst.height() != kCanvasHeight)
        dst.resize(kCanvasWidth, kCanvasHeight);
    for (const DrawOp& op : ops) {
        switch (op.type) {
            case DrawOp::Type::Image:
                drawSprite(dst, imageAt(static_cast<std::size_t>(op.image)), op.rect, nullptr);
                break;
            case DrawOp::Type::TintImage:
                drawSprite(dst, imageAt(static_cast<std::size_t>(op.image)), op.rect, &op.color);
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
