#include "ui/ImageOps.hpp"

#include <algorithm>
#include <cmath>

namespace hem::ui::img {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Premultiplied float RGBA, 4 floats per pixel.
struct FImg {
    int w = 0, h = 0;
    std::vector<float> p;
    float* at(int x, int y) { return &p[(std::size_t(y) * std::size_t(w) + std::size_t(x)) * 4u]; }
    const float* at(int x, int y) const { return &p[(std::size_t(y) * std::size_t(w) + std::size_t(x)) * 4u]; }
};

FImg toPremul(const Image& s) {
    FImg f;
    f.w = s.w; f.h = s.h;
    f.p.resize(std::size_t(s.w) * std::size_t(s.h) * 4u);
    for (std::size_t i = 0; i < std::size_t(s.w) * std::size_t(s.h); ++i) {
        const float a = s.rgba[i * 4 + 3] / 255.0f;
        f.p[i * 4 + 0] = s.rgba[i * 4 + 0] * a;
        f.p[i * 4 + 1] = s.rgba[i * 4 + 1] * a;
        f.p[i * 4 + 2] = s.rgba[i * 4 + 2] * a;
        f.p[i * 4 + 3] = a;
    }
    return f;
}

Image fromPremul(const FImg& f) {
    Image o;
    o.w = f.w; o.h = f.h;
    o.rgba.resize(std::size_t(f.w) * std::size_t(f.h) * 4u);
    for (std::size_t i = 0; i < std::size_t(f.w) * std::size_t(f.h); ++i) {
        const float a = std::clamp(f.p[i * 4 + 3], 0.0f, 1.0f);
        for (int c = 0; c < 3; ++c) {
            const float v = a > 1e-5f ? f.p[i * 4 + std::size_t(c)] / a : 0.0f;
            o.rgba[i * 4 + std::size_t(c)] = static_cast<std::uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
        }
        o.rgba[i * 4 + 3] = static_cast<std::uint8_t>(std::clamp(a * 255.0f + 0.5f, 0.0f, 255.0f));
    }
    return o;
}

// One axis of a separable resize: weights[i] lists (source index, weight).
struct Tap { int i; float w; };
std::vector<std::vector<Tap>> axisTaps(int src, int dst) {
    std::vector<std::vector<Tap>> t(static_cast<std::size_t>(dst));
    const double scale = double(src) / double(dst);
    for (int d = 0; d < dst; ++d) {
        auto& v = t[static_cast<std::size_t>(d)];
        if (scale > 1.0) {               // shrink: average the covered span
            const double a = d * scale, b = (d + 1) * scale;
            double sum = 0.0;
            for (int s = int(std::floor(a)); s < int(std::ceil(b)); ++s) {
                const double lo = std::max(a, double(s)), hi = std::min(b, double(s + 1));
                if (hi <= lo) continue;
                v.push_back({std::clamp(s, 0, src - 1), float(hi - lo)});
                sum += hi - lo;
            }
            for (auto& tp : v) tp.w = static_cast<float>(static_cast<double>(tp.w) / sum);
        } else {                          // grow: bilinear
            const double x = (d + 0.5) * scale - 0.5;
            const int x0 = int(std::floor(x));
            const float fr = float(x - x0);
            v.push_back({std::clamp(x0, 0, src - 1), 1.0f - fr});
            v.push_back({std::clamp(x0 + 1, 0, src - 1), fr});
        }
    }
    return t;
}

FImg resizeF(const FImg& s, int w, int h) {
    const auto tx = axisTaps(s.w, w);
    const auto ty = axisTaps(s.h, h);
    FImg mid;
    mid.w = w; mid.h = s.h;
    mid.p.assign(std::size_t(w) * std::size_t(s.h) * 4u, 0.0f);
    for (int y = 0; y < s.h; ++y)
        for (int x = 0; x < w; ++x) {
            float* o = mid.at(x, y);
            for (const Tap& tp : tx[std::size_t(x)]) {
                const float* i = s.at(tp.i, y);
                for (int c = 0; c < 4; ++c) o[c] += i[c] * tp.w;
            }
        }
    FImg out;
    out.w = w; out.h = h;
    out.p.assign(std::size_t(w) * std::size_t(h) * 4u, 0.0f);
    for (int y = 0; y < h; ++y)
        for (const Tap& tp : ty[std::size_t(y)])
            for (int x = 0; x < w; ++x) {
                float* o = out.at(x, y);
                const float* i = mid.at(x, tp.i);
                for (int c = 0; c < 4; ++c) o[c] += i[c] * tp.w;
            }
    return out;
}

FImg crop(const FImg& s, int x, int y, int w, int h) {
    FImg o;
    o.w = std::max(1, w); o.h = std::max(1, h);
    o.p.resize(std::size_t(o.w) * std::size_t(o.h) * 4u);
    for (int j = 0; j < o.h; ++j)
        for (int i = 0; i < o.w; ++i) {
            const float* src = s.at(std::clamp(x + i, 0, s.w - 1), std::clamp(y + j, 0, s.h - 1));
            std::copy(src, src + 4, o.at(i, j));
        }
    return o;
}

void paste(FImg& d, const FImg& s, int x, int y) {
    for (int j = 0; j < s.h; ++j)
        for (int i = 0; i < s.w; ++i) {
            const int dx = x + i, dy = y + j;
            if (dx < 0 || dy < 0 || dx >= d.w || dy >= d.h) continue;
            const float* src = s.at(i, j);
            std::copy(src, src + 4, d.at(dx, dy));
        }
}

void bilinear(const FImg& s, float x, float y, float out[4]) {
    const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
    const float fx = x - float(x0), fy = y - float(y0);
    for (int c = 0; c < 4; ++c) out[c] = 0.0f;
    const auto add = [&](int xi, int yi, float w) {
        if (xi < 0 || yi < 0 || xi >= s.w || yi >= s.h || w == 0.0f) return;
        const float* p = s.at(xi, yi);
        for (int c = 0; c < 4; ++c) out[c] += p[c] * w;
    };
    add(x0, y0, (1 - fx) * (1 - fy));
    add(x0 + 1, y0, fx * (1 - fy));
    add(x0, y0 + 1, (1 - fx) * fy);
    add(x0 + 1, y0 + 1, fx * fy);
}

Image alphaImage(int w, int h) {
    Image o;
    o.w = w; o.h = h;
    o.rgba.assign(std::size_t(w) * std::size_t(h) * 4u, 0);
    for (std::size_t i = 0; i < std::size_t(w) * std::size_t(h); ++i) {
        o.rgba[i * 4 + 0] = o.rgba[i * 4 + 1] = o.rgba[i * 4 + 2] = 255;
    }
    return o;
}

void setAlpha(Image& o, int x, int y, float a) {
    const std::size_t i = (std::size_t(y) * std::size_t(o.w) + std::size_t(x)) * 4u + 3u;
    o.rgba[i] = static_cast<std::uint8_t>(std::clamp(a * 255.0f + 0.5f, 0.0f, 255.0f));
}

} // namespace

Image resize(const Image& src, int w, int h) {
    if (!src.valid() || w <= 0 || h <= 0) return {};
    if (w == src.w && h == src.h) return src;
    return fromPremul(resizeF(toPremul(src), w, h));
}

Image nineSlice(const Image& src, int w, int h, float cornerFrac) {
    if (!src.valid() || w <= 0 || h <= 0) return {};
    const FImg s = toPremul(src);
    int c = std::max(1, int(std::lround(static_cast<double>(std::min(src.w, src.h)) * static_cast<double>(cornerFrac))));
    c = std::min({c, src.w / 2, src.h / 2});
    int d = std::max(1, int(std::lround(double(c) * double(h) / double(src.h))));
    d = std::min({d, w / 2, h / 2});
    if (d <= 0 || c <= 0) return resize(src, w, h);
    const int sx[4] = {0, c, src.w - c, src.w};
    const int sy[4] = {0, c, src.h - c, src.h};
    const int dx[4] = {0, d, w - d, w};
    const int dy[4] = {0, d, h - d, h};
    FImg out;
    out.w = w; out.h = h;
    out.p.assign(std::size_t(w) * std::size_t(h) * 4u, 0.0f);
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i) {
            const int dw = dx[i + 1] - dx[i], dh = dy[j + 1] - dy[j];
            const int sw = sx[i + 1] - sx[i], sh = sy[j + 1] - sy[j];
            if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) continue;
            paste(out, resizeF(crop(s, sx[i], sy[j], sw, sh), dw, dh), dx[i], dy[j]);
        }
    return fromPremul(out);
}

Image rotated(const Image& src, int w, int h, float degrees) {
    if (!src.valid() || w <= 0 || h <= 0) return {};
    const FImg s = toPremul(src);
    FImg out;
    out.w = w; out.h = h;
    out.p.assign(std::size_t(w) * std::size_t(h) * 4u, 0.0f);
    const double a = -static_cast<double>(degrees) * kPi / 180.0;      // inverse rotation
    const double ca = std::cos(a), sa = std::sin(a);
    const double kx = double(src.w) / double(w), ky = double(src.h) / double(h);
    const int S = 3;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float acc[4] = {0, 0, 0, 0};
            for (int j = 0; j < S; ++j)
                for (int i = 0; i < S; ++i) {
                    const double px = x + (i + 0.5) / S - w * 0.5;
                    const double py = y + (j + 0.5) / S - h * 0.5;
                    const double rx = px * ca - py * sa, ry = px * sa + py * ca;
                    float v[4];
                    bilinear(s, float(rx * kx + src.w * 0.5 - 0.5), float(ry * ky + src.h * 0.5 - 0.5), v);
                    for (int c = 0; c < 4; ++c) acc[c] += v[c];
                }
            float* o = out.at(x, y);
            for (int c = 0; c < 4; ++c) o[c] = acc[c] / float(S * S);
        }
    return fromPremul(out);
}

Image valueArc(int size, float toDegF, float thicknessF) {
    const double toDeg = toDegF, thickness = thicknessF;
    Image o = alphaImage(size, size);
    const double c = size * 0.5, r = size * 0.5 - thickness * 0.5 - thickness;
    const double halo = thickness * 1.4;
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) {
            const double dx = x + 0.5 - c, dy = y + 0.5 - c;
            const double d = std::sqrt(dx * dx + dy * dy);
            const double ang = std::atan2(dx, -dy) * 180.0 / kPi;   // 0 = up, clockwise +
            if (ang < -137.0 || ang > 137.0) continue;
            const double band = std::clamp(thickness * 0.5 + 0.5 - std::fabs(d - r), 0.0, 1.0);
            double a = band * 0.22;                                   // dim track
            const double past = (toDeg - ang) * kPi / 180.0 * r;     // px inside the lit arc
            if (toDeg > -135.0) {
                const double cov = std::clamp(past + 0.5, 0.0, 1.0);
                const double glow = std::exp(-(d - r) * (d - r) / (2.0 * halo * halo)) * 0.55;
                a = std::max(a, std::max(band, glow) * cov);
            }
            setAlpha(o, x, y, float(a));
        }
    return o;
}

Image glowFrame(int w, int h, float radius, float width) {
    Image o = alphaImage(w, h);
    const double rr = std::min<double>(radius, std::min(w, h) * 0.5);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            // Signed distance to the rounded rectangle (negative inside).
            const double px = std::fabs(x + 0.5 - w * 0.5) - (w * 0.5 - rr);
            const double py = std::fabs(y + 0.5 - h * 0.5) - (h * 0.5 - rr);
            const double outside = std::hypot(std::max(px, 0.0), std::max(py, 0.0));
            const double sd = outside + std::min(std::max(px, py), 0.0) - rr;
            if (sd > 0.0) continue;
            const double in = -sd;
            const double line = std::clamp(1.5 - std::fabs(in - 2.0), 0.0, 1.0) * 0.9;
            const double glow = std::exp(-in / std::max(1.0, static_cast<double>(width))) * 0.75;
            setAlpha(o, x, y, float(std::max(line, glow)));
        }
    return o;
}

Image needle(int w, int h, float degrees, float pivotYFrac, float lengthFrac) {
    Image o = alphaImage(w, h);
    const double px = w * 0.5, py = h * static_cast<double>(pivotYFrac);
    const double a = static_cast<double>(degrees) * kPi / 180.0;
    const double len = h * static_cast<double>(lengthFrac);
    const double ex = px + std::sin(a) * len, ey = py - std::cos(a) * len;
    const double vx = ex - px, vy = ey - py, vv = vx * vx + vy * vy;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const double qx = x + 0.5 - px, qy = y + 0.5 - py;
            const double t = std::clamp((qx * vx + qy * vy) / vv, 0.0, 1.0);
            const double dx = qx - vx * t, dy = qy - vy * t;
            const double dist = std::sqrt(dx * dx + dy * dy);
            const double half = 1.3 - 0.6 * t;               // tapers to the tip
            const double al = std::clamp(half + 0.5 - dist, 0.0, 1.0);
            if (al > 0) setAlpha(o, x, y, float(al));
        }
    return o;
}

Image scaled(const Image& src, float k) {
    Image o = src;
    for (std::size_t i = 0; i + 3 < o.rgba.size(); i += 4)
        for (int c = 0; c < 3; ++c)
            o.rgba[i + std::size_t(c)] = static_cast<std::uint8_t>(std::clamp(o.rgba[i + std::size_t(c)] * k + 0.5f, 0.0f, 255.0f));
    return o;
}

Image colorize(const Image& src, std::uint8_t r, std::uint8_t g, std::uint8_t b, float boost) {
    Image o = src;
    for (std::size_t i = 0; i + 3 < o.rgba.size(); i += 4) {
        const float l = (0.30f * o.rgba[i] + 0.59f * o.rgba[i + 1] + 0.11f * o.rgba[i + 2]) / 255.0f;
        const float k = std::clamp(l * boost + 0.18f, 0.0f, 1.6f);
        const float white = std::max(0.0f, k - 1.0f);        // hot centre goes toward white
        o.rgba[i + 0] = static_cast<std::uint8_t>(std::clamp(r * std::min(k, 1.0f) + 255.0f * white, 0.0f, 255.0f));
        o.rgba[i + 1] = static_cast<std::uint8_t>(std::clamp(g * std::min(k, 1.0f) + 255.0f * white, 0.0f, 255.0f));
        o.rgba[i + 2] = static_cast<std::uint8_t>(std::clamp(b * std::min(k, 1.0f) + 255.0f * white, 0.0f, 255.0f));
    }
    return o;
}

void blit(Image& dst, const Image& src, int x, int y) {
    for (int j = 0; j < src.h; ++j)
        for (int i = 0; i < src.w; ++i) {
            const int dx = x + i, dy = y + j;
            if (dx < 0 || dy < 0 || dx >= dst.w || dy >= dst.h) continue;
            const std::size_t s = (std::size_t(j) * std::size_t(src.w) + std::size_t(i)) * 4u;
            const std::size_t d = (std::size_t(dy) * std::size_t(dst.w) + std::size_t(dx)) * 4u;
            const float a = src.rgba[s + 3] / 255.0f;
            const float da = dst.rgba[d + 3] / 255.0f;
            const float oa = a + da * (1 - a);
            for (int c = 0; c < 3; ++c) {
                const float v = oa > 0 ? (src.rgba[s + std::size_t(c)] * a + dst.rgba[d + std::size_t(c)] * da * (1 - a)) / oa : 0.0f;
                dst.rgba[d + std::size_t(c)] = static_cast<std::uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
            }
            dst.rgba[d + 3] = static_cast<std::uint8_t>(std::clamp(oa * 255.0f + 0.5f, 0.0f, 255.0f));
        }
}

} // namespace hem::ui::img
