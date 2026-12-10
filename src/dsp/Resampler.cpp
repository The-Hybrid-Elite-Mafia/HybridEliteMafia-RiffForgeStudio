#include "dsp/Resampler.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <future>
#include <numeric>

namespace hem::dsp {

namespace {

constexpr int    kZeroCrossings = 32;     // per side, at the filter's own rate
constexpr int    kPhases        = 1024;   // table resolution between input samples
constexpr double kBeta          = 9.0;
constexpr double kPi            = 3.14159265358979323846;

double besselI0(double x) {
    double sum = 1.0, term = 1.0;
    const double q = x * x / 4.0;
    for (int k = 1; k < 60; ++k) {
        term *= q / (static_cast<double>(k) * static_cast<double>(k));
        sum += term;
        if (term < 1e-12 * sum) break;
    }
    return sum;
}

// Kaiser-windowed sinc sampled at kPhases points per zero crossing, for
// t in [0, kZeroCrossings]. Symmetric, so only one side is stored.
const std::vector<double>& kernelTable() {
    static const std::vector<double> table = [] {
        std::vector<double> t(static_cast<std::size_t>(kZeroCrossings * kPhases + 2), 0.0);
        const double i0b = besselI0(kBeta);
        for (std::size_t i = 0; i < t.size(); ++i) {
            const double x = static_cast<double>(i) / kPhases;            // in zero crossings
            if (x >= kZeroCrossings) { t[i] = 0.0; continue; }
            const double sinc = (x == 0.0) ? 1.0 : std::sin(kPi * x) / (kPi * x);
            const double r = x / kZeroCrossings;
            const double w = besselI0(kBeta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0b;
            t[i] = sinc * w;
        }
        return t;
    }();
    return table;
}

} // namespace

std::vector<float> resample(const std::vector<float>& in, double fromRate, double toRate) {
    if (in.empty() || fromRate <= 0.0 || toRate <= 0.0) return in;
    if (std::fabs(fromRate - toRate) < 1e-9) return in;

    const auto& K = kernelTable();
    const double ratio  = toRate / fromRate;                 // output samples per input sample
    const double cutoff = 0.95 * std::min(1.0, ratio);       // of the input Nyquist
    // Kernel spacing in zero crossings per input sample.
    const double step   = cutoff;
    const double halfWidth = kZeroCrossings / step;          // in input samples
    const auto nOut = static_cast<std::size_t>(std::llround(static_cast<double>(in.size()) * ratio));
    std::vector<float> out(nOut, 0.0f);
    const auto nIn = static_cast<std::int64_t>(in.size());

    for (std::size_t o = 0; o < nOut; ++o) {
        const double centre = static_cast<double>(o) / ratio;   // position in the input
        const auto first = static_cast<std::int64_t>(std::ceil(centre - halfWidth));
        const auto last  = static_cast<std::int64_t>(std::floor(centre + halfWidth));
        double acc = 0.0;
        for (std::int64_t i = std::max<std::int64_t>(0, first); i <= std::min(nIn - 1, last); ++i) {
            const double x = std::fabs(static_cast<double>(i) - centre) * step * kPhases;
            const auto   k = static_cast<std::size_t>(x);
            if (k + 1 >= K.size()) continue;
            const double fr = x - static_cast<double>(k);
            const double h  = K[k] + fr * (K[k + 1] - K[k]);
            acc += h * static_cast<double>(in[static_cast<std::size_t>(i)]);
        }
        out[o] = static_cast<float>(acc * cutoff);
    }
    return out;
}

namespace {
// Fast path for whole-number rates (44100 -> 48000 etc.): the output
// positions repeat every L outputs, so each of the L kernels is computed
// once and the work is plain dot products.
std::vector<float> resamplePolyphase(const std::vector<float>& in, int fromRate, int toRate) {
    const auto& K = kernelTable();
    const int g = std::gcd(fromRate, toRate);
    const int L = toRate / g, M = fromRate / g;         // out = in * L / M
    const double ratio  = static_cast<double>(toRate) / fromRate;
    const double cutoff = 0.95 * std::min(1.0, ratio);
    const double halfWidth = kZeroCrossings / cutoff;
    const int taps = 2 * static_cast<int>(std::ceil(halfWidth)) + 1;
    // Kernel for phase p: output o with o % L == p sits at input centre
    // (o*M)/L = base + p*M/L ... we precompute taps around floor(centre).
    std::vector<float> bank(static_cast<std::size_t>(L) * static_cast<std::size_t>(taps));
    for (int p = 0; p < L; ++p) {
        const double frac = static_cast<double>((static_cast<long long>(p) * M) % L) / L;   // centre - floor(centre)
        for (int k = 0; k < taps; ++k) {
            const double i = static_cast<double>(k - taps / 2);                          // offset from floor(centre)
            const double x = std::fabs(i - frac) * cutoff * kPhases;
            const auto   kk = static_cast<std::size_t>(x);
            const double h = (kk + 1 < K.size()) ? K[kk] + (x - static_cast<double>(kk)) * (K[kk + 1] - K[kk]) : 0.0;
            bank[static_cast<std::size_t>(p) * static_cast<std::size_t>(taps) + static_cast<std::size_t>(k)] =
                static_cast<float>(h * cutoff);
        }
    }
    const auto nIn  = static_cast<long long>(in.size());
    const auto nOut = static_cast<std::size_t>(std::llround(static_cast<double>(in.size()) * ratio));
    std::vector<float> out(nOut, 0.0f);
    const int half = taps / 2;
    for (std::size_t o = 0; o < nOut; ++o) {
        const long long num  = static_cast<long long>(o) * M;
        const long long base = num / L;
        const int p = static_cast<int>(o % static_cast<std::size_t>(L));
        const float* h = &bank[static_cast<std::size_t>(p) * static_cast<std::size_t>(taps)];
        const long long first = base - half;
        float acc = 0.0f;
        if (first >= 0 && first + taps <= nIn) {
            const float* x = &in[static_cast<std::size_t>(first)];
            for (int k = 0; k < taps; ++k) acc += h[k] * x[k];
        } else {
            for (int k = 0; k < taps; ++k) {
                const long long i = first + k;
                if (i >= 0 && i < nIn) acc += h[k] * in[static_cast<std::size_t>(i)];
            }
        }
        out[o] = acc;
    }
    return out;
}
} // namespace

std::vector<std::vector<float>> resampleChannels(std::vector<std::vector<float>> channels,
                                                 int fromRate, int toRate) {
    if (fromRate == toRate || fromRate <= 0 || toRate <= 0) return channels;
    std::vector<std::future<std::vector<float>>> jobs;
    for (auto& c : channels)
        jobs.push_back(std::async(std::launch::async, [&c, fromRate, toRate] {
            const int L = toRate / std::gcd(fromRate, toRate);
            return L <= 4096 ? resamplePolyphase(c, fromRate, toRate) : resample(c, fromRate, toRate);
        }));
    std::vector<std::vector<float>> out;
    for (auto& j : jobs) out.push_back(j.get());
    return out;
}

} // namespace hem::dsp
