// Hybrid Elite Mafia -- RiffForge Studio
// Asset generator for the de-populated clean chassis plates and the
// transparent sprite library. Runs once at build time; outputs land in
// `faceplates/clean_plates/` and `faceplates/sprites/`.
//
// The clean plates the app draws are Steven's own art, made by
// tools/art/import_art.py; the drawn plates here are only a stand-in
// written when a plate file is missing. The sprites below are the
// fallback for controls without a cut-out ("skin").

#include "tools/MiniPng.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/Theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <numbers>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

using hem::ui::Rgba;
namespace color = hem::ui::color;

struct Image {
    int width  = 0;
    int height = 0;
    std::vector<std::uint8_t> px; // RGBA

    Image() = default;
    Image(int w, int h, Rgba fill = color::transparent) : width(w), height(h) {
        px.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0);
        clear(fill);
    }

    std::uint8_t* at(int x, int y) {
        return px.data() + (static_cast<std::size_t>(y) * static_cast<std::size_t>(width)
                           + static_cast<std::size_t>(x)) * 4u;
    }

    void put(int x, int y, Rgba c) {
        if (x < 0 || x >= width || y < 0 || y >= height) return;
        if (c.a == 255) {
            auto* p = at(x, y);
            p[0] = c.r; p[1] = c.g; p[2] = c.b; p[3] = 255;
        } else if (c.a > 0) {
            auto* p = at(x, y);
            const float a = static_cast<float>(c.a) / 255.0f;
            const float ia = 1.0f - a;
            p[0] = static_cast<std::uint8_t>(c.r * a + p[0] * ia);
            p[1] = static_cast<std::uint8_t>(c.g * a + p[1] * ia);
            p[2] = static_cast<std::uint8_t>(c.b * a + p[2] * ia);
            p[3] = std::max<std::uint8_t>(p[3], c.a);
        }
    }

    void clear(Rgba c) {
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                auto* p = at(x, y);
                p[0] = c.r; p[1] = c.g; p[2] = c.b; p[3] = c.a;
            }
    }

    void fillRect(int x, int y, int w, int h, Rgba c) {
        const int x1 = std::clamp(x,     0, width);
        const int y1 = std::clamp(y,     0, height);
        const int x2 = std::clamp(x + w, 0, width);
        const int y2 = std::clamp(y + h, 0, height);
        for (int yy = y1; yy < y2; ++yy)
            for (int xx = x1; xx < x2; ++xx) put(xx, yy, c);
    }

    void strokeRect(int x, int y, int w, int h, int thickness, Rgba c) {
        for (int t = 0; t < thickness; ++t) {
            fillRect(x + t,         y + t,         w - 2*t, 1,       c);
            fillRect(x + t,         y + h - 1 - t, w - 2*t, 1,       c);
            fillRect(x + t,         y + t,         1,       h - 2*t, c);
            fillRect(x + w - 1 - t, y + t,         1,       h - 2*t, c);
        }
    }

    void verticalGradient(int x, int y, int w, int h, Rgba top, Rgba bot) {
        const int y1 = std::clamp(y,     0, height);
        const int y2 = std::clamp(y + h, 0, height);
        for (int yy = y1; yy < y2; ++yy) {
            const float t = static_cast<float>(yy - y) / static_cast<float>(std::max(1, h - 1));
            Rgba c{
                static_cast<std::uint8_t>(top.r + (bot.r - top.r) * t),
                static_cast<std::uint8_t>(top.g + (bot.g - top.g) * t),
                static_cast<std::uint8_t>(top.b + (bot.b - top.b) * t),
                255
            };
            for (int xx = std::max(0, x); xx < std::min(width, x + w); ++xx)
                put(xx, yy, c);
        }
    }

    void fillCircle(int cx, int cy, float radius, Rgba c) {
        const int r = static_cast<int>(std::ceil(radius));
        for (int yy = cy - r; yy <= cy + r; ++yy) {
            for (int xx = cx - r; xx <= cx + r; ++xx) {
                const float dx = static_cast<float>(xx - cx);
                const float dy = static_cast<float>(yy - cy);
                const float d = std::sqrt(dx*dx + dy*dy);
                if (d <= radius) put(xx, yy, c);
                else if (d < radius + 1.0f) {
                    const float a = 1.0f - (d - radius);
                    put(xx, yy, {c.r, c.g, c.b, static_cast<std::uint8_t>(c.a * a)});
                }
            }
        }
    }

    void strokeCircle(int cx, int cy, float radius, float thickness, Rgba c) {
        const float inner = std::max(0.0f, radius - thickness);
        const int r = static_cast<int>(std::ceil(radius + 1.0f));
        for (int yy = cy - r; yy <= cy + r; ++yy) {
            for (int xx = cx - r; xx <= cx + r; ++xx) {
                const float dx = static_cast<float>(xx - cx);
                const float dy = static_cast<float>(yy - cy);
                const float d = std::sqrt(dx*dx + dy*dy);
                if (d <= radius && d >= inner) put(xx, yy, c);
            }
        }
    }

    // Minimal 5x7 bitmap font for silk-screen labels. Only uppercase letters,
    // digits, spaces and a few punctuation marks; enough for every label the
    // locked design system uses.
    void drawChar(int x, int y, char ch, Rgba c, int scale = 2);
    void drawText(int x, int y, std::string_view s, Rgba c, int scale = 2);
};

// 5x7 bitmap font (columns=5, rows=7). Each char is 5 bytes; each byte's
// low 7 bits represent a column (bit 0 = top row). The table is populated
// at first use so the file stays portable C++23 (no C99 designated inits).
using Glyph = std::array<std::uint8_t, 5>;

const std::array<Glyph, 128>& fontTable() {
    static const std::array<Glyph, 128> table = [] {
        std::array<Glyph, 128> t{};
        auto set = [&](char ch, Glyph g) {
            t[static_cast<unsigned char>(ch)] = g;
        };
        set(' ', {0,0,0,0,0});
        set('!', {0,0,0x5F,0,0});
        set('"', {0,7,0,7,0});
        set(',', {0,0x80,0x60,0,0});
        set('-', {0x08,0x08,0x08,0x08,0x08});
        set('.', {0,0x60,0x60,0,0});
        set('/', {0x20,0x10,0x08,0x04,0x02});
        set('0', {0x3E,0x51,0x49,0x45,0x3E});
        set('1', {0,0x42,0x7F,0x40,0});
        set('2', {0x72,0x49,0x49,0x49,0x46});
        set('3', {0x22,0x41,0x49,0x49,0x36});
        set('4', {0x18,0x14,0x12,0x7F,0x10});
        set('5', {0x2F,0x45,0x45,0x45,0x39});
        set('6', {0x3E,0x49,0x49,0x49,0x32});
        set('7', {0x01,0x71,0x09,0x05,0x03});
        set('8', {0x36,0x49,0x49,0x49,0x36});
        set('9', {0x26,0x49,0x49,0x49,0x3E});
        set(':', {0,0x36,0x36,0,0});
        set('=', {0x14,0x14,0x14,0x14,0x14});
        set('A', {0x7C,0x12,0x11,0x12,0x7C});
        set('B', {0x7F,0x49,0x49,0x49,0x36});
        set('C', {0x3E,0x41,0x41,0x41,0x22});
        set('D', {0x7F,0x41,0x41,0x22,0x1C});
        set('E', {0x7F,0x49,0x49,0x49,0x41});
        set('F', {0x7F,0x09,0x09,0x09,0x01});
        set('G', {0x3E,0x41,0x49,0x49,0x7A});
        set('H', {0x7F,0x08,0x08,0x08,0x7F});
        set('I', {0,0x41,0x7F,0x41,0});
        set('J', {0x20,0x40,0x41,0x3F,0x01});
        set('K', {0x7F,0x08,0x14,0x22,0x41});
        set('L', {0x7F,0x40,0x40,0x40,0x40});
        set('M', {0x7F,0x02,0x0C,0x02,0x7F});
        set('N', {0x7F,0x04,0x08,0x10,0x7F});
        set('O', {0x3E,0x41,0x41,0x41,0x3E});
        set('P', {0x7F,0x09,0x09,0x09,0x06});
        set('Q', {0x3E,0x41,0x51,0x21,0x5E});
        set('R', {0x7F,0x09,0x19,0x29,0x46});
        set('S', {0x46,0x49,0x49,0x49,0x31});
        set('T', {0x01,0x01,0x7F,0x01,0x01});
        set('U', {0x3F,0x40,0x40,0x40,0x3F});
        set('V', {0x1F,0x20,0x40,0x20,0x1F});
        set('W', {0x3F,0x40,0x38,0x40,0x3F});
        set('X', {0x63,0x14,0x08,0x14,0x63});
        set('Y', {0x03,0x04,0x78,0x04,0x03});
        set('Z', {0x61,0x51,0x49,0x45,0x43});
        set('[', {0,0x7F,0x41,0x41,0});
        set(']', {0,0x41,0x41,0x7F,0});
        set('_', {0x40,0x40,0x40,0x40,0x40});
        return t;
    }();
    return table;
}

void Image::drawChar(int x, int y, char ch, Rgba c, int scale) {
    unsigned char uc = static_cast<unsigned char>(ch);
    if (uc >= 128) return;
    const Glyph& g = fontTable()[uc];
    for (int col = 0; col < 5; ++col) {
        const std::uint8_t bits = g[static_cast<std::size_t>(col)];
        for (int row = 0; row < 7; ++row) {
            if (bits & (1u << row))
                fillRect(x + col * scale, y + row * scale, scale, scale, c);
        }
    }
}

void Image::drawText(int x, int y, std::string_view s, Rgba c, int scale) {
    int cx = x;
    for (char raw : s) {
        char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
        drawChar(cx, y, ch, c, scale);
        cx += 6 * scale;
    }
}

// ---------------------------------------------------------------------------
// Clean-plate generators (no interactive controls drawn).
// ---------------------------------------------------------------------------

Image makeBaseChassis(std::string_view brandAccent) {
    Image img(hem::ui::kCanvasWidth, hem::ui::kCanvasHeight, color::obsidian);

    // Soft obsidian vertical gradient background.
    img.verticalGradient(0, 0, img.width, img.height,
                         {0x05,0x07,0x0A,255}, {0x10,0x13,0x18,255});

    // Top strip chassis (behind transport/file row).
    img.fillRect(0, 0, img.width, 90, color::gunmetal);
    img.strokeRect(0, 88, img.width, 2, 2, color::titanium);
    img.strokeRect(0, 0,  img.width, 90, 1, color::titanium);

    // Brand badge plate (not a control: text only).
    img.fillRect(20, 20, 420, 50, {0x0F,0x12,0x18,255});
    img.strokeRect(20, 20, 420, 50, 1, color::titanium);
    img.drawText(36, 36, "HYBRID ELITE MAFIA  -  RIFFFORGE STUDIO", color::softWhite, 2);

    // Status readouts strip at top-right.
    img.fillRect(1740, 20, 160, 50, {0x0B,0x0D,0x10,255});
    img.strokeRect(1740, 20, 160, 50, 1, color::titanium);
    img.drawText(1752, 30, "CPU", color::softWhite, 1);
    img.drawText(1752, 50, "RAM", color::softWhite, 1);

    // Tab selector bar.
    img.fillRect(0, 90, img.width, 36, {0x0B,0x0D,0x10,255});
    img.strokeRect(0, 124, img.width, 2, 2, color::titanium);
    const char* tabs[] = {"ARRANGE / RIFF LAB", "CONSOLE MIXER", "INSTRUMENT FORGE",
                          "BEAT & PIANO ROLL", "ACE-STEP STUDIO"};
    int tx = 40;
    for (const auto* t : tabs) {
        img.drawText(tx, 100, t, color::softWhite, 2);
        tx += 360;
    }

    // Decorative accent stripe along the brand accent color.
    Rgba accent = color::neonCyan;
    if (brandAccent == "amber") accent = color::warmAmber;
    if (brandAccent == "green") accent = color::electricLime;
    img.fillRect(0, 126, img.width, 2, accent);

    // Bottom chassis strip with footer label (chassis only).
    img.fillRect(0, img.height - 80, img.width, 80, color::gunmetal);
    img.strokeRect(0, img.height - 82, img.width, 2, 2, color::titanium);
    return img;
}

void drawPanel(Image& img, int x, int y, int w, int h, std::string_view label,
               Rgba borderAccent = color::neonCyan) {
    img.fillRect(x, y, w, h, color::gunmetal);
    img.strokeRect(x, y, w, h, 2, color::titanium);
    // Recessed inner bezel.
    img.strokeRect(x + 6, y + 6, w - 12, h - 12, 1, {0x0F,0x12,0x18,255});
    // Accent corner notches (purely decorative).
    img.fillRect(x + 8,     y + 8, 20, 2, borderAccent);
    img.fillRect(x + w - 28,y + 8, 20, 2, borderAccent);
    // Silk-screen label.
    img.drawText(x + 16, y + 16, label, color::softWhite, 2);
}

Image makeArrangeClean() {
    auto img = makeBaseChassis("cyan");
    drawPanel(img, 20,  140, 260, 660, "BROWSER / SFZ / VST3 / FAVORITES");
    drawPanel(img, 300, 140, 1160, 500, "MULTI-TRACK TIMELINE  (UP TO 13 TRACKS)");
    drawPanel(img, 300, 660, 1160, 340, "SURGICAL RIFF REPAIR LAB  -  WSOLA / YIN / TD-PSOLA");
    drawPanel(img, 1480, 140, 420, 860, "TRACK INSPECTOR  /  VST3 CHAIN  /  ACE-STEP LAUNCH",
              color::warmAmber);
    return img;
}

Image makeMixerClean() {
    auto img = makeBaseChassis("cyan");
    drawPanel(img, 40, 140, 1620, 870, "32-CHANNEL CONSOLE MIXER  (BANK-SWITCHED)");
    drawPanel(img, 1680, 140, 220, 870, "MASTER BUS  /  VU  /  INSERTS",
              color::warmAmber);
    return img;
}

Image makeInstrumentClean() {
    auto img = makeBaseChassis("cyan");
    drawPanel(img, 40, 140, 920, 660, "1-NOTE-TO-INSTRUMENT FORGER  (SFZ EXPORT)");
    drawPanel(img, 980, 140, 900, 660, "PHYSICAL MODELING + 808 SUB DESIGNER",
              color::electricLime);
    drawPanel(img, 40, 820, 1840, 180, "EXPANDABLE 49-KEY KEYBOARD  /  PITCH + MOD WHEELS");
    return img;
}

Image makeBeatClean() {
    auto img = makeBaseChassis("amber");
    drawPanel(img, 40, 140, 1860, 530, "32-STEP BEAT FORGE  (5 PERCUSSION LANES)");
    drawPanel(img, 40, 690, 1860, 320, "POLYPHONIC PIANO ROLL  /  VELOCITY LANE  /  ARP",
              color::warmAmber);
    return img;
}

Image makeAceClean() {
    auto img = makeBaseChassis("amber");
    drawPanel(img, 40, 140, 960, 870, "LOCAL ACE-STEP 1.5 ACCELERATOR  -  127.0.0.1:8001",
              color::warmAmber);
    drawPanel(img, 1020, 140, 880, 870, "STRUCTURED LYRIC + STEM MATRIX STUDIO",
              color::neonCyan);
    return img;
}

// ---------------------------------------------------------------------------
// Sprite generators.
// ---------------------------------------------------------------------------

Image makeKnobCap(int size) {
    Image img(size, size);
    const int cx = size / 2, cy = size / 2;
    const float r  = static_cast<float>(size) * 0.46f;
    // Chrome gradient rings.
    for (float t = 0.0f; t <= 1.0f; t += 1.0f / r) {
        const Rgba c{
            static_cast<std::uint8_t>(color::chromeLo.r + (color::chromeHi.r - color::chromeLo.r) * t),
            static_cast<std::uint8_t>(color::chromeLo.g + (color::chromeHi.g - color::chromeLo.g) * t),
            static_cast<std::uint8_t>(color::chromeLo.b + (color::chromeHi.b - color::chromeLo.b) * t),
            255};
        img.fillCircle(cx, cy, r * (1.0f - t), c);
    }
    // Indicator tick at 0 degrees (pointing up).
    img.fillRect(cx - 1, cy - static_cast<int>(r) + 3, 2, static_cast<int>(r) / 2 + 1,
                 color::softWhite);
    return img;
}

Image makeKnobRing(int size, Rgba accent) {
    Image img(size, size);
    const int cx = size / 2, cy = size / 2;
    const float r = static_cast<float>(size) * 0.47f;
    // Draw the LED arc from -135 to +135 degrees as a stroked ring of dots.
    const int steps = 48;
    for (int i = 0; i < steps; ++i) {
        const float a = static_cast<float>(-135 + 270 * i / (steps - 1))
                       * static_cast<float>(std::numbers::pi_v<double>) / 180.0f;
        const int x = cx + static_cast<int>(r * std::sin(a));
        const int y = cy - static_cast<int>(r * std::cos(a));
        img.fillCircle(x, y, 2.5f, accent);
    }
    return img;
}

Image makeFaderCapVert() {
    Image img(24, 40);
    img.verticalGradient(0, 0, 24, 40, color::chromeHi, color::chromeLo);
    img.strokeRect(0, 0, 24, 40, 1, color::titanium);
    img.fillRect(2, 18, 20, 4, color::neonCyan);
    return img;
}

Image makeFaderTrackVert() {
    Image img(16, 180);
    img.fillRect(0, 0, 16, 180, color::obsidian);
    img.strokeRect(0, 0, 16, 180, 1, color::titanium);
    img.fillRect(7, 2, 2, 176, color::titanium);
    return img;
}

Image makeSliderTrackH() {
    Image img(180, 16);
    img.fillRect(0, 0, 180, 16, color::obsidian);
    img.strokeRect(0, 0, 180, 16, 1, color::titanium);
    img.fillRect(2, 7, 176, 2, color::titanium);
    return img;
}

Image makeSliderCapH() {
    Image img(40, 24);
    img.verticalGradient(0, 0, 40, 24, color::chromeHi, color::chromeLo);
    img.strokeRect(0, 0, 40, 24, 1, color::titanium);
    img.fillRect(18, 2, 4, 20, color::neonCyan);
    return img;
}

Image makeToggle(bool up) {
    Image img(32, 24);
    img.fillRect(0, 10, 32, 4, color::titanium);
    img.strokeRect(0, 0, 32, 24, 1, color::titanium);
    if (up) img.fillRect(12, 2,  8, 10, color::chromeHi);
    else    img.fillRect(12, 12, 8, 10, color::chromeHi);
    return img;
}

Image makeButton(int w, int h, Rgba lit, bool on) {
    Image img(w, h);
    img.fillRect(0, 0, w, h, color::obsidian);
    img.strokeRect(0, 0, w, h, 2, color::titanium);
    if (on) img.fillRect(3, 3, w - 6, h - 6, lit);
    else    img.fillRect(3, 3, w - 6, h - 6, color::gunmetal);
    return img;
}

Image makeStepPad(int state /* 0 off, 1 on, 2 active */, Rgba accent) {
    Image img(36, 36);
    img.fillRect(0, 0, 36, 36, color::obsidian);
    img.strokeRect(0, 0, 36, 36, 2, color::titanium);
    if (state == 1) img.fillRect(3, 3, 30, 30, accent);
    if (state == 2) {
        img.fillRect(3, 3, 30, 30, color::warmAmber);
        img.strokeRect(1, 1, 34, 34, 2, color::warmAmber);
    }
    return img;
}

Image makeLedSegment(Rgba c) {
    Image img(6, 6);
    img.fillRect(0, 0, 6, 6, c);
    return img;
}

Image makeVuNeedle() {
    Image img(3, 140);
    img.fillRect(0, 0, 3, 140, color::warmAmber);
    return img;
}

Image makePianoWhiteKey(bool pressed) {
    Image img(46, 180);
    img.fillRect(0, 0, 46, 180, pressed ? color::neonCyan : color::pianoWhite);
    img.strokeRect(0, 0, 46, 180, 1, color::titanium);
    return img;
}

Image makePianoBlackKey(bool pressed) {
    Image img(30, 110);
    img.fillRect(0, 0, 30, 110, pressed ? color::warmAmber : color::pianoBlack);
    img.strokeRect(0, 0, 30, 110, 1, color::titanium);
    return img;
}

Image makeTransientMarker() {
    Image img(12, 24);
    for (int y = 0; y < 24; ++y) {
        const int w = 12 - std::abs(y - 4) / 2;
        for (int x = (12 - w) / 2; x < (12 + w) / 2; ++x) img.put(x, y, color::warmAmber);
    }
    return img;
}

Image makePitchBlob() {
    Image img(28, 18);
    img.fillCircle(14, 9, 8.0f, color::warmAmber);
    return img;
}

Image makeLaunchButton(int w, int h) {
    Image img(w, h);
    img.verticalGradient(0, 0, w, h, {0xFF,0xA0,0x40,255}, {0xCC,0x60,0x10,255});
    img.strokeRect(0, 0, w, h, 2, color::titanium);
    img.drawText(w / 2 - 50, h / 2 - 8, "LAUNCH", color::obsidian, 2);
    return img;
}

bool writeImage(const std::string& path, const Image& img) {
    return hem::tools::writeRgbaPng(path, img.px.data(), img.width, img.height);
}

} // namespace

int main(int argc, char** argv) {
    const std::string repoRoot = (argc > 1) ? argv[1] : ".";
    const std::string platesDir  = repoRoot + "/faceplates/clean_plates";
    const std::string spritesDir = repoRoot + "/faceplates/sprites";
    fs::create_directories(platesDir);
    fs::create_directories(spritesDir);

    // ---- Clean plates ----
    // Steven's own plates (tools/art/import_art.py) live in this folder and
    // are what the app draws. A drawn stand-in is written only where a
    // plate is missing, so a build never overwrites his art.
    const auto plate = [&](const char* name, auto make) {
        const std::string path = platesDir + "/" + name;
        if (!fs::exists(path)) writeImage(path, make());
    };
    plate("01_arrange_riff_lab_clean.png", makeArrangeClean);
    plate("02_console_mixer_clean.png",    makeMixerClean);
    plate("03_instrument_forge_clean.png", makeInstrumentClean);
    plate("04_beat_piano_roll_clean.png",  makeBeatClean);
    plate("05_acestep_studio_clean.png",   makeAceClean);

    // ---- Sprites ----
    writeImage(spritesDir + "/knob_cap_48.png",  makeKnobCap(48));
    writeImage(spritesDir + "/knob_cap_64.png",  makeKnobCap(64));
    writeImage(spritesDir + "/knob_ring_cyan_72.png",  makeKnobRing(72, color::neonCyan));
    writeImage(spritesDir + "/knob_ring_amber_72.png", makeKnobRing(72, color::warmAmber));
    writeImage(spritesDir + "/knob_ring_green_72.png", makeKnobRing(72, color::electricLime));
    writeImage(spritesDir + "/fader_cap_vertical.png", makeFaderCapVert());
    writeImage(spritesDir + "/fader_track_vertical.png", makeFaderTrackVert());
    writeImage(spritesDir + "/slider_track_horizontal.png", makeSliderTrackH());
    writeImage(spritesDir + "/slider_cap_horizontal.png",   makeSliderCapH());
    writeImage(spritesDir + "/toggle_up.png",   makeToggle(true));
    writeImage(spritesDir + "/toggle_down.png", makeToggle(false));
    writeImage(spritesDir + "/button_play_lit.png",    makeButton(48, 48, color::electricLime, true));
    writeImage(spritesDir + "/button_play_unlit.png",  makeButton(48, 48, color::electricLime, false));
    writeImage(spritesDir + "/button_stop_lit.png",    makeButton(48, 48, color::softWhite, true));
    writeImage(spritesDir + "/button_stop_unlit.png",  makeButton(48, 48, color::softWhite, false));
    writeImage(spritesDir + "/button_pause_lit.png",   makeButton(48, 48, color::softWhite, true));
    writeImage(spritesDir + "/button_pause_unlit.png", makeButton(48, 48, color::softWhite, false));
    writeImage(spritesDir + "/button_rec_lit.png",     makeButton(48, 48, color::ledRed, true));
    writeImage(spritesDir + "/button_rec_unlit.png",   makeButton(48, 48, color::ledRed, false));
    writeImage(spritesDir + "/button_loop_lit.png",    makeButton(48, 48, color::neonCyan, true));
    writeImage(spritesDir + "/button_loop_unlit.png",  makeButton(48, 48, color::neonCyan, false));
    writeImage(spritesDir + "/button_metro_lit.png",   makeButton(48, 48, color::warmAmber, true));
    writeImage(spritesDir + "/button_metro_unlit.png", makeButton(48, 48, color::warmAmber, false));
    writeImage(spritesDir + "/button_mute_lit.png",    makeButton(30, 24, color::ledRed, true));
    writeImage(spritesDir + "/button_mute_unlit.png",  makeButton(30, 24, color::ledRed, false));
    writeImage(spritesDir + "/button_solo_lit.png",    makeButton(30, 24, color::neonCyan, true));
    writeImage(spritesDir + "/button_solo_unlit.png",  makeButton(30, 24, color::neonCyan, false));
    writeImage(spritesDir + "/button_phase_lit.png",   makeButton(30, 24, color::softWhite, true));
    writeImage(spritesDir + "/button_phase_unlit.png", makeButton(30, 24, color::softWhite, false));
    writeImage(spritesDir + "/pad_off.png",           makeStepPad(0, color::neonCyan));
    writeImage(spritesDir + "/pad_on_cyan.png",       makeStepPad(1, color::neonCyan));
    writeImage(spritesDir + "/pad_on_amber.png",      makeStepPad(1, color::warmAmber));
    writeImage(spritesDir + "/pad_on_green.png",      makeStepPad(1, color::electricLime));
    writeImage(spritesDir + "/pad_active.png",        makeStepPad(2, color::warmAmber));
    writeImage(spritesDir + "/led_green.png",         makeLedSegment(color::ledGreen));
    writeImage(spritesDir + "/led_yellow.png",        makeLedSegment(color::ledYellow));
    writeImage(spritesDir + "/led_orange.png",        makeLedSegment(color::ledOrange));
    writeImage(spritesDir + "/led_red.png",           makeLedSegment(color::ledRed));
    writeImage(spritesDir + "/vu_needle.png",         makeVuNeedle());
    writeImage(spritesDir + "/piano_key_white_up.png",     makePianoWhiteKey(false));
    writeImage(spritesDir + "/piano_key_white_down.png",   makePianoWhiteKey(true));
    writeImage(spritesDir + "/piano_key_black_up.png",     makePianoBlackKey(false));
    writeImage(spritesDir + "/piano_key_black_down.png",   makePianoBlackKey(true));
    writeImage(spritesDir + "/transient_marker.png",  makeTransientMarker());
    writeImage(spritesDir + "/pitch_blob.png",        makePitchBlob());
    writeImage(spritesDir + "/launch_button_small.png", makeLaunchButton(180, 48));
    writeImage(spritesDir + "/launch_button_large.png", makeLaunchButton(660, 70));

    std::printf("gen_assets: sprite library written; clean plates kept.\n");
    return 0;
}
