#pragma once
// =============================================================================
// job_kit.hpp -- measuring tools and the engine rig for tests/job_harness.cpp.
//
// Everything in the "measure" part is written here, from scratch, so the
// checks do not lean on the app's own DSP (its YIN, FFT, onset detector).
// The rig drives the real engine exactly as the app does each frame:
//   ParamBus -> EngineGlue::sync -> dispatchFileCommands -> AudioIo::processBlock
// with interleaved stereo 512-frame blocks at 48 kHz.
// =============================================================================

#include "audio/AudioIo.hpp"
#include "daw/Timeline.hpp"
#include "daw/Transport.hpp"
#include "project/BounceEngine.hpp"
#include "project/ProjectCommands.hpp"
#include "project/WavIo.hpp"
#include "ui/ControlInput.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"
#include "core/DbHelpers.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

namespace jk {

namespace fs = std::filesystem;
using hem::ui::ParamId;

constexpr double      kSr    = 48000.0;
constexpr std::size_t kBlock = 512;
constexpr double      kPi    = 3.14159265358979323846;

// ---------------------------------------------------------------------------
// Signals
// ---------------------------------------------------------------------------
struct Stereo {
    std::vector<float> l, r;
    std::size_t frames() const { return l.size(); }
    std::vector<float> mono() const {
        std::vector<float> m(l.size());
        for (std::size_t i = 0; i < l.size(); ++i) m[i] = 0.5f * (l[i] + r[i]);
        return m;
    }
    std::vector<float> side() const {
        std::vector<float> m(l.size());
        for (std::size_t i = 0; i < l.size(); ++i) m[i] = 0.5f * (l[i] - r[i]);
        return m;
    }
};

inline double toDb(double lin) { return 20.0 * std::log10(std::max(lin, 1e-12)); }
inline double cents(double f, double ref) { return 1200.0 * std::log2(std::max(f, 1e-9) / std::max(ref, 1e-9)); }
inline double midiHz(double m) { return 440.0 * std::pow(2.0, (m - 69.0) / 12.0); }
inline std::size_t sec(double s) { return static_cast<std::size_t>(std::max(0.0, s) * kSr); }

inline double rms(const float* x, std::size_t n) {
    if (n == 0) return 0.0;
    double e = 0.0;
    for (std::size_t i = 0; i < n; ++i) e += double(x[i]) * double(x[i]);
    return std::sqrt(e / double(n));
}
inline double rmsRange(const std::vector<float>& x, double t0, double t1) {
    const std::size_t a = std::min(sec(t0), x.size()), b = std::min(sec(t1), x.size());
    return b > a ? rms(x.data() + a, b - a) : 0.0;
}
inline double peakAbs(const std::vector<float>& x) {
    double p = 0.0;
    for (float v : x) p = std::max(p, double(std::fabs(v)));
    return p;
}
inline double stereoRms(const Stereo& s) {
    double e = 0.0;
    for (std::size_t i = 0; i < s.frames(); ++i) e += double(s.l[i]) * double(s.l[i]) + double(s.r[i]) * double(s.r[i]);
    return std::sqrt(e / (2.0 * double(std::max<std::size_t>(1, s.frames()))));
}

// Amplitude of a sinusoid at f (peak units) over x[a..a+n), Hann window.
inline double toneAmp(const float* x, std::size_t n, double f) {
    if (n < 8) return 0.0;
    double re = 0.0, im = 0.0, wsum = 0.0;
    const double w0 = 2.0 * kPi * f / kSr;
    for (std::size_t i = 0; i < n; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * double(i) / double(n - 1));
        re += w * double(x[i]) * std::cos(w0 * double(i));
        im -= w * double(x[i]) * std::sin(w0 * double(i));
        wsum += w;
    }
    return 2.0 * std::sqrt(re * re + im * im) / wsum;
}
inline double toneAmpRange(const std::vector<float>& x, double t0, double t1, double f) {
    const std::size_t a = std::min(sec(t0), x.size()), b = std::min(sec(t1), x.size());
    return b > a + 8 ? toneAmp(x.data() + a, b - a, f) : 0.0;
}

// ---------------------------------------------------------------------------
// FFT (radix-2, complex, in place) -- our own, not the app's.
// ---------------------------------------------------------------------------
inline void fft(std::vector<std::complex<double>>& a) {
    const std::size_t n = a.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = -2.0 * kPi / double(len);
        const std::complex<double> wl(std::cos(ang), std::sin(ang));
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<double> w(1.0, 0.0);
            for (std::size_t k = 0; k < len / 2; ++k) {
                const auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

// Hann-windowed magnitude spectrum of x[t0..t1) zero-padded to nfft.
inline std::vector<double> magSpectrum(const std::vector<float>& x, double t0, double t1, std::size_t nfft) {
    const std::size_t a = std::min(sec(t0), x.size()), b = std::min(sec(t1), x.size());
    const std::size_t n = std::min(b > a ? b - a : 0, nfft);
    std::vector<std::complex<double>> buf(nfft);
    for (std::size_t i = 0; i < n; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * double(i) / double(std::max<std::size_t>(1, n - 1)));
        buf[i] = w * double(x[a + i]);
    }
    fft(buf);
    std::vector<double> m(nfft / 2);
    for (std::size_t k = 0; k < m.size(); ++k) m[k] = std::abs(buf[k]);
    return m;
}

// Power-weighted mean frequency of x[t0..t1).
inline double centroid(const std::vector<float>& x, double t0, double t1, double fmin = 20.0, double fmax = 20000.0) {
    const std::size_t nfft = 8192;
    const auto m = magSpectrum(x, t0, t1, nfft);
    double num = 0.0, den = 0.0;
    for (std::size_t k = 1; k < m.size(); ++k) {
        const double f = double(k) * kSr / double(nfft);
        if (f < fmin || f > fmax) continue;
        num += f * m[k] * m[k];
        den += m[k] * m[k];
    }
    return den > 0.0 ? num / den : 0.0;
}

// ---------------------------------------------------------------------------
// Pitch: normalised square difference (McLeod), parabolic interpolation.
// Returns 0 if no clear periodicity.
// ---------------------------------------------------------------------------
inline double pitchOf(const float* x, std::size_t n, double fmin = 25.0, double fmax = 2000.0) {
    const std::size_t minLag = std::max<std::size_t>(2, std::size_t(kSr / fmax));
    const std::size_t maxLag = std::min<std::size_t>(n / 2, std::size_t(kSr / fmin) + 2);
    if (maxLag <= minLag + 2) return 0.0;
    // Remove any DC first (an offset hides the zero crossings).
    double mean = 0.0;
    for (std::size_t i = 0; i < n; ++i) mean += double(x[i]);
    mean /= double(n);
    std::vector<double> y(n);
    for (std::size_t i = 0; i < n; ++i) y[i] = double(x[i]) - mean;
    std::vector<double> nsdf(maxLag + 2, 0.0);
    for (std::size_t tau = 0; tau <= maxLag + 1 && tau < n; ++tau) {
        double acf = 0.0, m = 0.0;
        for (std::size_t i = 0; i + tau < n; ++i) {
            acf += y[i] * y[i + tau];
            m += y[i] * y[i] + y[i + tau] * y[i + tau];
        }
        nsdf[tau] = m > 0.0 ? 2.0 * acf / m : 0.0;
    }
    // Key maxima between zero crossings (past the first negative dip).
    std::size_t t = 1;
    while (t < maxLag && nsdf[t] > 0.0) ++t;
    double best = 0.0;
    std::vector<std::pair<std::size_t, double>> peaks;
    while (t < maxLag) {
        while (t < maxLag && nsdf[t] <= 0.0) ++t;
        std::size_t pk = t; double pv = -1.0;
        while (t < maxLag && nsdf[t] > 0.0) { if (nsdf[t] > pv) { pv = nsdf[t]; pk = t; } ++t; }
        if (pv > 0.0 && pk >= minLag) { peaks.push_back({pk, pv}); best = std::max(best, pv); }
    }
    if (peaks.empty() || best < 0.5) return 0.0;
    for (auto [pk, pv] : peaks) {
        if (pv >= 0.9 * best) {
            const double a = nsdf[pk - 1], b = nsdf[pk], c = nsdf[pk + 1];
            const double den = a - 2.0 * b + c;
            const double shift = std::fabs(den) > 1e-12 ? 0.5 * (a - c) / den : 0.0;
            return kSr / (double(pk) + std::clamp(shift, -1.0, 1.0));
        }
    }
    return 0.0;
}
inline double pitchRange(const std::vector<float>& x, double t0, double t1, double fmin = 25.0, double fmax = 2000.0) {
    const std::size_t a = std::min(sec(t0), x.size()), b = std::min(sec(t1), x.size());
    return b > a ? pitchOf(x.data() + a, b - a, fmin, fmax) : 0.0;
}

// ---------------------------------------------------------------------------
// Hit / onset times. A hit = the envelope (1 ms RMS) jumping well above
// what came just before it. The time returned is the first sample that
// reaches 25% of that hit's early peak, so every hit of the same sound is
// timed at the same point of its attack (sub-millisecond).
// ---------------------------------------------------------------------------
// A hit must also reach within `minRelDb` of the loudest hit (a fragment of
// a note's tail is not a new note).
inline std::vector<double> hitTimes(const std::vector<float>& x, double floorDb = -60.0,
                                    double jumpDb = 9.0, double refractory = 0.012, double minRelDb = -20.0) {
    // Envelope: 6 ms RMS every 1 ms (longer than one period of anything
    // above 170 Hz, so a steady tone does not ripple into fake hits).
    const std::size_t hop = 48, win = 288;
    const std::size_t nf = x.size() > win ? (x.size() - win) / hop : 0;
    std::vector<double> env(nf, 0.0);
    double gpk = 0.0;
    for (std::size_t f = 0; f < nf; ++f) { env[f] = rms(x.data() + f * hop, win); gpk = std::max(gpk, env[f]); }
    const double floorLin = gpk * std::pow(10.0, floorDb / 20.0);
    const double jump = std::pow(10.0, jumpDb / 20.0);
    std::vector<std::pair<double, double>> cand;   // time, early peak
    double lastT = -1.0;
    for (std::size_t f = 0; f < nf; ++f) {
        if (env[f] < floorLin) continue;
        // Quietest moment in the 6-14 ms before this window.
        double before = floorLin * 0.1;
        if (f >= 6) {
            before = 1e9;
            for (std::size_t k = (f >= 14 ? f - 14 : 0); k + 6 <= f; ++k) before = std::min(before, env[k]);
            before = std::max(before, floorLin * 0.1);
        }
        if (env[f] <= jump * before) continue;
        // Refine on the waveform: the level just before, the early peak,
        // then the first sample a quarter of the way up.
        const std::size_t s0 = (f >= 8 ? f - 8 : 0) * hop;
        const std::size_t s1 = std::min(x.size(), f * hop + win + 480);
        const std::size_t sb = s0 >= 480 ? s0 - 480 : 0;
        double prior = 0.0;
        for (std::size_t i = sb; i < s0; ++i) prior = std::max(prior, double(std::fabs(x[i])));
        double pk = 0.0;
        for (std::size_t i = s0; i < s1; ++i) pk = std::max(pk, double(std::fabs(x[i])));
        const double thr = prior + 0.25 * (pk - prior);
        std::size_t on = s0;
        for (std::size_t i = s0; i < s1; ++i) if (double(std::fabs(x[i])) >= thr) { on = i; break; }
        const double t = double(on) / kSr;
        if (lastT < 0.0 || t - lastT >= refractory) { cand.push_back({t, pk}); lastT = t; }
        // Skip the rest of this rise.
        while (f + 1 < nf && env[f + 1] >= env[f]) ++f;
    }
    double top = 0.0;
    for (const auto& c : cand) top = std::max(top, c.second);
    std::vector<double> out;
    for (const auto& c : cand) if (c.second >= top * std::pow(10.0, minRelDb / 20.0)) out.push_back(c.first);
    return out;
}

// Time of the first sample after t0 whose 1 ms RMS rises above `frac` of the
// loudest 1 ms RMS in [t0, t1).
inline double soundStart(const std::vector<float>& x, double t0, double t1, double frac = 0.1) {
    const std::size_t hop = 48;
    double pk = 0.0;
    for (std::size_t a = sec(t0); a + hop <= std::min(sec(t1), x.size()); a += hop) pk = std::max(pk, rms(x.data() + a, hop));
    for (std::size_t a = sec(t0); a + hop <= std::min(sec(t1), x.size()); a += hop)
        if (rms(x.data() + a, hop) >= frac * pk && pk > 0.0) return double(a) / kSr;
    return -1.0;
}

// RMS envelope, `win` seconds per value.
inline std::vector<double> envelope(const std::vector<float>& x, double win) {
    const std::size_t hop = std::max<std::size_t>(1, sec(win));
    std::vector<double> e;
    for (std::size_t a = 0; a + hop <= x.size(); a += hop) e.push_back(rms(x.data() + a, hop));
    return e;
}

// Least-squares scalar a so that x ~ a*ref (both channels jointly), and how
// much of x is left over, in dB below x. -200 = x is exactly a*ref.
struct GainFit { double a = 0.0; double residualDb = -200.0; bool refSilent = true; };
inline GainFit gainFit(const Stereo& x, const Stereo& ref) {
    GainFit g;
    const std::size_t n = std::min(x.frames(), ref.frames());
    double xr = 0.0, rr = 0.0, xx = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        xr += double(x.l[i]) * double(ref.l[i]) + double(x.r[i]) * double(ref.r[i]);
        rr += double(ref.l[i]) * double(ref.l[i]) + double(ref.r[i]) * double(ref.r[i]);
        xx += double(x.l[i]) * double(x.l[i]) + double(x.r[i]) * double(x.r[i]);
    }
    if (rr <= 1e-18) { g.refSilent = true; return g; }
    g.refSilent = false;
    g.a = xr / rr;
    double e = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double dl = double(x.l[i]) - g.a * double(ref.l[i]), dr = double(x.r[i]) - g.a * double(ref.r[i]);
        e += dl * dl + dr * dr;
    }
    g.residualDb = (xx <= 1e-18) ? -200.0 : (e <= 0.0 ? -200.0 : 10.0 * std::log10(e / xx));
    return g;
}

// How different two renders are, in dB below the louder one. -200 = identical.
inline double diffDb(const Stereo& a, const Stereo& b) {
    const std::size_t n = std::min(a.frames(), b.frames());
    double e = 0.0, ra = 0.0, rb = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double dl = double(a.l[i]) - double(b.l[i]), dr = double(a.r[i]) - double(b.r[i]);
        e += dl * dl + dr * dr;
        ra += double(a.l[i]) * double(a.l[i]) + double(a.r[i]) * double(a.r[i]);
        rb += double(b.l[i]) * double(b.l[i]) + double(b.r[i]) * double(b.r[i]);
    }
    if (a.frames() != b.frames()) return 0.0;
    if (e <= 0.0) return -200.0;
    const double ref = std::max({ra, rb, 1e-10 * double(std::max<std::size_t>(1, n))});
    return 10.0 * std::log10(e / ref);
}

// ---------------------------------------------------------------------------
// RBJ cookbook magnitude (our own implementation of the published formulas).
// ---------------------------------------------------------------------------
enum class Rbj { Peak, LowShelf, HighShelf };
inline double rbjDb(Rbj type, double f0, double q, double gainDb, double f) {
    const double A = std::pow(10.0, gainDb / 40.0);
    const double w0 = 2.0 * kPi * f0 / kSr;
    const double cw = std::cos(w0), sw = std::sin(w0);
    const double alpha = sw / (2.0 * q);
    double b0, b1, b2, a0, a1, a2;
    if (type == Rbj::Peak) {
        b0 = 1 + alpha * A; b1 = -2 * cw; b2 = 1 - alpha * A;
        a0 = 1 + alpha / A; a1 = -2 * cw; a2 = 1 - alpha / A;
    } else {
        const double sa = 2.0 * std::sqrt(A) * alpha;
        if (type == Rbj::LowShelf) {
            b0 = A * ((A + 1) - (A - 1) * cw + sa); b1 = 2 * A * ((A - 1) - (A + 1) * cw); b2 = A * ((A + 1) - (A - 1) * cw - sa);
            a0 = (A + 1) + (A - 1) * cw + sa;       a1 = -2 * ((A - 1) + (A + 1) * cw);    a2 = (A + 1) + (A - 1) * cw - sa;
        } else {
            b0 = A * ((A + 1) + (A - 1) * cw + sa); b1 = -2 * A * ((A - 1) + (A + 1) * cw); b2 = A * ((A + 1) + (A - 1) * cw - sa);
            a0 = (A + 1) - (A - 1) * cw + sa;       a1 = 2 * ((A - 1) - (A + 1) * cw);      a2 = (A + 1) - (A - 1) * cw - sa;
        }
    }
    const std::complex<double> z = std::polar(1.0, -2.0 * kPi * f / kSr);
    const auto num = b0 + b1 * z + b2 * z * z;
    const auto den = a0 + a1 * z + a2 * z * z;
    return 20.0 * std::log10(std::abs(num) / std::abs(den));
}

// ---------------------------------------------------------------------------
// Test signals
// ---------------------------------------------------------------------------
inline std::shared_ptr<hem::SourceBuffer> monoSource(const std::vector<float>& v) {
    auto s = std::make_shared<hem::SourceBuffer>();
    s->sampleRate = int(kSr); s->numChannels = 1;
    s->channels.assign(1, v);
    return s;
}
inline std::shared_ptr<hem::SourceBuffer> stereoSource(const std::vector<float>& l, const std::vector<float>& r) {
    auto s = std::make_shared<hem::SourceBuffer>();
    s->sampleRate = int(kSr); s->numChannels = 2;
    s->channels = {l, r};
    return s;
}
// Sine, with 5 ms fades at each end.
inline std::vector<float> sine(double hz, double amp, double seconds, double startPad = 0.0) {
    std::vector<float> v(sec(seconds + startPad), 0.0f);
    const std::size_t a = sec(startPad), n = sec(seconds), fade = sec(0.005);
    for (std::size_t i = 0; i < n && a + i < v.size(); ++i) {
        double g = amp;
        if (i < fade) g *= double(i) / double(fade);
        if (n - i < fade) g *= double(n - i) / double(fade);
        v[a + i] = float(g * std::sin(2.0 * kPi * hz * double(i) / kSr));
    }
    return v;
}
// A harmonic tone (n harmonics at 1/k) with a fixed formant-like tilt.
inline void addHarmonicNote(std::vector<float>& v, double t0, double dur, double hz, double amp,
                            int harmonics = 6, double decay = 0.0) {
    const std::size_t a = sec(t0), n = sec(dur), fade = sec(0.004);
    if (v.size() < a + n) v.resize(a + n, 0.0f);
    for (std::size_t i = 0; i < n; ++i) {
        const double t = double(i) / kSr;
        double g = amp * (decay > 0.0 ? std::exp(-t * decay) : 1.0);
        if (i < fade) g *= double(i) / double(fade);
        if (n - i < fade) g *= double(n - i) / double(fade);
        double s = 0.0;
        for (int k = 1; k <= harmonics; ++k) s += std::sin(2.0 * kPi * hz * k * t) / k;
        v[a + i] += float(g * s * 0.6);
    }
}
// Voice-like: sawtooth at hz through a fixed resonance near `formantHz`.
inline std::vector<float> formantTone(double hz, double seconds, double amp, double formantHz = 900.0) {
    std::vector<float> v(sec(seconds), 0.0f);
    const std::size_t fade = sec(0.01);
    for (std::size_t i = 0; i < v.size(); ++i) {
        const double t = double(i) / kSr;
        double s = 0.0;
        for (int k = 1; k * hz < 12000.0; ++k) {
            const double f = k * hz;
            const double r = (f - formantHz) / (0.35 * formantHz);
            s += std::sin(2.0 * kPi * f * t) / (1.0 + r * r) / std::sqrt(double(k));
        }
        double g = amp;
        if (i < fade) g *= double(i) / double(fade);
        if (v.size() - i < fade) g *= double(v.size() - i) / double(fade);
        v[i] = float(g * s * 0.5);
    }
    return v;
}

// ---------------------------------------------------------------------------
// The engine rig.
// ---------------------------------------------------------------------------
struct RigOpts {
    bool   quietBeat = true;     // empty the Beat Forge pattern first
    bool   play      = true;     // press PLAY before the action
    double bpm       = 120.0;
};

struct Rig {
    hem::ui::ParamBus                    bus;
    std::unique_ptr<hem::ui::EngineGlue> glue;
    std::unique_ptr<hem::audio::AudioIo> io;
    std::string                          dir;
    hem::ui::ControlInput                input;
    std::string                          lastStatus;
    double repeatedMs = 0.0;   // the real time between two taps

    Rig(const std::string& projectDir, const RigOpts& o)
        : glue(std::make_unique<hem::ui::EngineGlue>(kSr)), dir(projectDir), input(bus) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        io = std::make_unique<hem::audio::AudioIo>(kSr, kBlock, *glue, bus);
        bus.set(ParamId::SessionBpm, float(o.bpm));
        glue->sync(bus);                       // the pattern appears on the pads
        if (o.quietBeat) {
            for (int l = 0; l < hem::ui::kBeatLanes; ++l)
                for (int s = 0; s < hem::ui::kBeatSteps; ++s) bus.set(hem::ui::beatStepParam(l, s), 0.0f);
            glue->sync(bus);
        }
        if (o.play) { bus.fire(ParamId::TransportPlay); glue->sync(bus); }
    }

    int addTrack(const std::string& name, std::shared_ptr<hem::SourceBuffer> src, double startSec = 0.0) {
        auto& tl = glue->timeline();
        const int t = tl.addTrack(name);
        hem::ClipPlacement pl;
        pl.timelineStartSamples = std::int64_t(startSec * kSr);
        pl.lengthSamples = src->frames();
        tl.track(t).addClip(std::move(src), pl, name);
        tl.rebuildSnapshot();
        return t;
    }
    void sync() { glue->sync(bus); }
    std::string files() {
        glue->sync(bus);
        std::string s = hem::project::dispatchFileCommands(*glue, bus, dir);
        if (!s.empty()) lastStatus = s;
        return s;
    }
    void settle() {
        glue->settleRiffLab(bus);
        glue->settleForge(bus);
        glue->aceJobs().settle();
        files();
        glue->settleForge(bus);
        files();
    }
    void key(int note, bool down) { bus.set(hem::ui::keyboardKeyParam(note), down ? 1.0f : 0.0f); }
};

} // namespace jk
