#include "instruments/ForgeBench.hpp"

#include "core/DbHelpers.hpp"
#include "dsp/TdPsola.hpp"
#include "dsp/Yin.hpp"
#include "instruments/OneNoteForger.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>

namespace hem::instruments {

ForgeBench::~ForgeBench() {
    if (job_.valid()) job_.wait();
}

void ForgeBench::setLayer(int slot, std::vector<float> mono) {
    if (slot < 0 || slot >= kSlots) return;
    layers_[static_cast<std::size_t>(slot)] = std::move(mono);
    dirty_ = true;
}

bool ForgeBench::hasLayer(int slot) const noexcept {
    return slot >= 0 && slot < kSlots && !layers_[static_cast<std::size_t>(slot)].empty();
}

int ForgeBench::layerCount() const noexcept {
    int n = 0;
    for (const auto& l : layers_) if (!l.empty()) ++n;
    return n;
}

const std::vector<float>& ForgeBench::rawLayer(int slot) const {
    return layers_[static_cast<std::size_t>(std::clamp(slot, 0, kSlots - 1))];
}

int ForgeBench::nextSlot() const noexcept {
    for (int i = 0; i < kSlots; ++i) if (!hasLayer(i)) return i;
    return 0;
}

void ForgeBench::clear() {
    if (job_.valid()) job_.wait();
    job_ = {};
    for (auto& l : layers_) l.clear();
    roots_ = {};
    dirty_ = true;
    capturing_ = false;
    take_.clear();
}

namespace {

float findRoot(const std::vector<float>& x, int sr) {
    if (x.size() < 4096) return -1.0f;
    hem::dsp::Yin yin(static_cast<double>(sr), 2048);
    yin.setRange(40.0f, 2000.0f);
    // Try the middle, then a quarter in, then three quarters in.
    for (double at : {0.5, 0.25, 0.75, 0.1}) {
        const auto pos = static_cast<std::size_t>(at * static_cast<double>(x.size() - 2048));
        const float hz = yin.estimate(x.data() + pos, 2048);
        if (hz > 0.0f) return hz;
    }
    return -1.0f;
}

} // namespace

ForgedPatch ForgeBench::build(const std::array<std::vector<float>, kSlots>& layers,
                              const BuildSettings& s, int sampleRate) {
    ForgedPatch patch;
    patch.sampleRate = sampleRate;
    for (const auto& raw : layers) {
        ForgedZone z;
        if (raw.empty()) { patch.zones.push_back(std::move(z)); continue; }

        // 1. Trim silence (keep 2 ms before the attack).
        std::vector<float> x;
        if (s.autoTrim) {
            auto [a, b] = OneNoteForger::autoTrim(raw.data(), static_cast<std::int64_t>(raw.size()), -45.0f);
            const auto pre = static_cast<std::int64_t>(0.002 * sampleRate);
            a = std::max<std::int64_t>(0, a - pre);
            if (b - a < 2048) { a = 0; b = static_cast<std::int64_t>(raw.size()) - 1; }
            x.assign(raw.begin() + a, raw.begin() + b + 1);
        } else {
            x = raw;
        }

        // 2. Root pitch. No clear pitch: the sample plays as recorded on C4.
        float root = findRoot(x, sampleRate);
        if (root <= 0.0f) root = 261.6256f;

        // 3. Formant shift: speed the sample up/down by the shift (moves
        //    pitch AND tone colour), then pitch it back with formant-locked
        //    TD-PSOLA (restores the pitch, keeps the moved colour).
        if (std::fabs(s.formantShift) > 0.01f && x.size() > 4096) {
            const double r = std::pow(2.0, static_cast<double>(s.formantShift) / 12.0);
            const auto n2 = static_cast<std::size_t>(static_cast<double>(x.size()) / r);
            std::vector<float> y(n2, 0.0f);
            for (std::size_t i = 0; i < n2; ++i) {
                const double sp = static_cast<double>(i) * r;
                const auto i0 = static_cast<std::size_t>(sp);
                if (i0 + 1 >= x.size()) break;
                const float fr = static_cast<float>(sp - static_cast<double>(i0));
                y[i] = x[i0] + fr * (x[i0 + 1] - x[i0]);
            }
            hem::dsp::TdPsola ps(static_cast<double>(sampleRate));
            x = ps.shift(y.data(), y.size(), -s.formantShift, true);
        }

        // 4. Sustain loop on zero crossings, optionally with a blended seam.
        const auto n = static_cast<std::int64_t>(x.size());
        auto [ls, le] = OneNoteForger::pickZeroCrossLoop(x.data(), 0, n - 1, sampleRate, root);
        if (le > ls + 16 && le < n) {
            z.loop = true;
            z.loopStart = ls;
            z.loopEnd = le;
            if (s.loopCrossfade) {
                // Blend the last part of the loop into the audio just before
                // the loop start, so the jump back is seamless.
                const std::int64_t X = std::min<std::int64_t>({(le - ls) / 2, ls,
                    static_cast<std::int64_t>(0.02 * sampleRate)});
                // Linear (equal-gain) fade: the two ends of a loop are the
                // same note a few periods apart, so they add in phase. An
                // equal-power (sqrt) fade would bump the level ~3 dB every
                // pass through the loop -- a wobble on every held note.
                for (std::int64_t k = 0; k < X; ++k) {
                    const float w = static_cast<float>(k + 1) / static_cast<float>(X + 1);
                    const auto dst = static_cast<std::size_t>(le - X + k);
                    const auto src = static_cast<std::size_t>(ls - X + k);
                    x[dst] = x[dst] * (1.0f - w) + x[src] * w;
                }
            }
        }
        z.rootHz  = root;
        z.samples = std::move(x);
        patch.zones.push_back(std::move(z));
    }
    // No layer at all: an empty patch (the keyboard is silent in forge mode).
    bool any = false;
    for (const auto& z : patch.zones) any = any || !z.samples.empty();
    if (!any) patch.zones.clear();
    return patch;
}

std::string ForgeBench::update(const BuildSettings& s, SnapshotCell<ForgedPatch>& cell) {
    std::string status;
    if (job_.valid() && job_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        ForgedPatch p = job_.get();
        job_ = {};
        for (std::size_t i = 0; i < kSlots; ++i)
            roots_[i] = (i < p.zones.size() && !p.zones[i].samples.empty()) ? p.zones[i].rootHz : -1.0f;
        const int layers = layerCount();
        publishedEmpty_ = p.empty();
        cell.publish(std::make_unique<const ForgedPatch>(std::move(p)));
        builtWith_ = jobSettings_;
        haveBuilt_ = true;
        if (layers > 0) {
            char buf[128];
            std::snprintf(buf, sizeof buf, "[FORGE] Instrument ready: %d layer(s), root %.1f Hz -- play it on the keys.",
                          layers, static_cast<double>(roots_[0] > 0.0f ? roots_[0] : 0.0f));
            status = buf;
        }
    }
    // Settings moved since the running (or last finished) build: rebuild.
    if (job_.valid() ? !(s == jobSettings_) : (!haveBuilt_ || !(s == builtWith_)))
        dirty_ = true;
    // Nothing loaded and nothing playable out there: no build needed.
    if (dirty_ && !job_.valid() && layerCount() == 0 && publishedEmpty_) {
        dirty_ = false;
        builtWith_ = s;
        haveBuilt_ = true;
    }
    if (dirty_ && !job_.valid()) {
        jobSettings_ = s;
        job_ = std::async(std::launch::async, &ForgeBench::build, layers_, s, sr_);
        dirty_ = false;
    }
    return status;
}

void ForgeBench::settle(const BuildSettings& s, SnapshotCell<ForgedPatch>& cell) {
    update(s, cell);
    while (busy()) {
        if (job_.valid()) job_.wait();
        update(s, cell);
    }
}

void ForgeBench::startCapture() noexcept {
    capturing_ = true;
    heard_ = false;
    take_.clear();
    quietRun_ = 0;
}

bool ForgeBench::pump(FloatRingBuffer& ring, std::vector<float>& out) {
    float buf[512];
    const float startThr = hem::dbToLinear(-40.0f);
    const float quietThr = hem::dbToLinear(-50.0f);
    const auto  quietEnd = static_cast<std::size_t>(0.3 * sr_);
    const auto  maxLen   = static_cast<std::size_t>(6.0 * sr_);
    const auto  pre      = static_cast<std::size_t>(0.01 * sr_);
    std::size_t got;
    while ((got = ring.pop(buf, 512)) > 0) {
        if (!capturing_) continue;           // not listening: drop it
        for (std::size_t i = 0; i < got; ++i) {
            const float a = std::fabs(buf[i]);
            if (!heard_) {
                // Keep a short run-in so the attack is whole.
                take_.push_back(buf[i]);
                if (take_.size() > 2 * pre)
                    take_.erase(take_.begin(), take_.end() - static_cast<std::ptrdiff_t>(pre));
                if (a >= startThr) {
                    heard_ = true;
                    if (take_.size() > pre)
                        take_.erase(take_.begin(), take_.end() - static_cast<std::ptrdiff_t>(pre));
                }
                continue;
            }
            take_.push_back(buf[i]);
            quietRun_ = (a < quietThr) ? quietRun_ + 1 : 0;
            if (quietRun_ >= quietEnd || take_.size() >= maxLen) {
                capturing_ = false;
                out = std::move(take_);
                take_.clear();
                return true;
            }
        }
    }
    return false;
}

bool ForgeBench::finishCapture(std::vector<float>& out) {
    const bool ok = capturing_ && heard_ && take_.size() > static_cast<std::size_t>(0.05 * sr_);
    capturing_ = false;
    if (ok) out = std::move(take_);
    take_.clear();
    return ok;
}

} // namespace hem::instruments
