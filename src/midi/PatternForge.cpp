#include "midi/PatternForge.hpp"

#include <algorithm>
#include <cmath>

namespace hem::midi {

BeatPattern::BeatPattern() {
    rows_[0] = {DrumLane::Deep808Sub,   "DEEP 808 SUB",   36};
    rows_[1] = {DrumLane::TrapHiHats,   "TRAP HI-HATS",   42};
    rows_[2] = {DrumLane::BanjoRoll,    "BANJO ROLL",     60};
    rows_[3] = {DrumLane::SlideGtrPerc, "SLIDE GTR PERC", 64};
    rows_[4] = {DrumLane::FiddleChop,   "FIDDLE CHOP",    67};
}

void BeatPattern::clear() noexcept {
    for (auto& r : rows_) for (auto& s : r.steps) s = Step{};
}

std::vector<Note> BeatPattern::renderMidi(double bpm,
                                          std::int16_t ticksPerQuarter) const {
    std::vector<Note> notes;
    const double sixteenthTicks = static_cast<double>(ticksPerQuarter) / 4.0;
    (void)bpm;

    bool anySolo = false;
    for (const auto& r : rows_) if (r.solo) { anySolo = true; break; }

    for (const auto& r : rows_) {
        if (r.muted) continue;
        if (anySolo && !r.solo) continue;
        for (int i = 0; i < kStepCount; ++i) {
            const Step& s = r.steps[i];
            if (!s.on) continue;
            if (s.probability < 100) {
                // Deterministic probability: skip if the step's index-derived
                // hash falls above the probability threshold. For a real
                // playback engine this would consult a RNG per bar.
                const std::uint32_t h = (static_cast<std::uint32_t>(i) * 2654435761u
                                      ^ static_cast<std::uint32_t>(r.midiNote) * 40503u) & 0x7Fu;
                if (h * 100u / 128u > static_cast<std::uint32_t>(s.probability)) continue;
            }
            double startTick = static_cast<double>(i) * sixteenthTicks;
            // Swing: delay off-beat 16ths by swing_ of a 16th.
            if ((i & 1) == 1) startTick += static_cast<double>(swing_) * sixteenthTicks;

            if (s.roll <= 0) {
                Note n{};
                n.startTick   = static_cast<std::int32_t>(std::round(startTick));
                n.lengthTicks = static_cast<std::int32_t>(std::round(sixteenthTicks));
                n.pitch       = r.midiNote;
                n.velocity    = s.velocity;
                n.channel     = 9;
                notes.push_back(n);
            } else {
                const int subdivs = s.roll + 1;
                const double stride = sixteenthTicks / static_cast<double>(subdivs);
                for (int k = 0; k < subdivs; ++k) {
                    Note n{};
                    n.startTick   = static_cast<std::int32_t>(std::round(startTick + stride * k));
                    n.lengthTicks = static_cast<std::int32_t>(std::round(stride * 0.8));
                    n.pitch       = r.midiNote;
                    n.velocity    = static_cast<std::uint8_t>(
                        std::max<int>(1, static_cast<int>(s.velocity) - k * 6));
                    n.channel     = 9;
                    notes.push_back(n);
                }
            }
        }
    }
    return notes;
}

BeatPattern generateCountryTrapPattern(std::uint32_t seed) {
    BeatPattern p;
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> coin(0, 1);
    std::uniform_int_distribution<int> vel(96, 120);

    // 808 Sub Bass: downbeats + syncopated accents on 4, 7, 11, 15, 22, 27.
    auto& sub = p.row(DrumLane::Deep808Sub);
    const int subPattern[] = {0, 4, 7, 11, 15, 18, 22, 27};
    for (int s : subPattern) {
        sub.steps[s].on = true;
        sub.steps[s].velocity = 118;
    }

    // Trap Hi-Hats: every 16th at moderate velocity + occasional rolls at 15 and 31.
    auto& hats = p.row(DrumLane::TrapHiHats);
    for (int i = 0; i < kStepCount; ++i) {
        hats.steps[i].on       = true;
        hats.steps[i].velocity = static_cast<std::uint8_t>((i % 2 == 0) ? 110 : 88);
    }
    hats.steps[15].roll = 2;   // triplet flam
    hats.steps[31].roll = 3;   // 4-note roll
    hats.steps[7].velocity  = 72; // ghost
    hats.steps[23].velocity = 72;

    // Banjo roll: driving 1/8 with a flam on beat 4.
    auto& banjo = p.row(DrumLane::BanjoRoll);
    for (int i = 0; i < kStepCount; i += 2) {
        banjo.steps[i].on       = true;
        banjo.steps[i].velocity = static_cast<std::uint8_t>(vel(rng));
    }
    banjo.steps[6].roll  = 1;
    banjo.steps[14].roll = 1;

    // Slide guitar percussive stabs on the 3 and 7 of each half-bar.
    auto& slide = p.row(DrumLane::SlideGtrPerc);
    for (int i : {2, 10, 18, 26}) {
        slide.steps[i].on = true;
        slide.steps[i].velocity = 100;
    }

    // Fiddle chops: upbeat offbeats.
    auto& fid = p.row(DrumLane::FiddleChop);
    for (int i : {5, 13, 21, 29}) {
        fid.steps[i].on = coin(rng) == 1;
        fid.steps[i].velocity = 92;
    }

    p.setSwing(0.15f); // locked default swing
    return p;
}

void PianoRoll::quantize(int gridTicks, float strength) noexcept {
    if (gridTicks <= 0 || strength <= 0.0f) return;
    if (strength > 1.0f) strength = 1.0f;
    for (auto& n : notes_) {
        const int snapped = ((n.startTick + gridTicks / 2) / gridTicks) * gridTicks;
        const int delta   = snapped - n.startTick;
        n.startTick += static_cast<std::int32_t>(std::round(static_cast<float>(delta) * strength));
    }
}

void PianoRoll::humanize(float startJitterTicks, int velocityJitter, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> startD(-startJitterTicks, startJitterTicks);
    std::uniform_int_distribution<int>    velD(-velocityJitter, velocityJitter);
    for (auto& n : notes_) {
        n.startTick += static_cast<std::int32_t>(std::round(startD(rng)));
        if (n.startTick < 0) n.startTick = 0;
        const int v = std::clamp<int>(static_cast<int>(n.velocity) + velD(rng), 1, 127);
        n.velocity  = static_cast<std::uint8_t>(v);
    }
}

std::vector<Note> PianoRoll::arpeggiate(const std::vector<std::uint8_t>& chord,
                                        int startTick, int stepTicks, int noteLenTicks,
                                        int cycles, std::uint8_t velocity) {
    std::vector<Note> notes;
    if (chord.empty() || cycles <= 0 || stepTicks <= 0) return notes;
    int tick = startTick;
    for (int c = 0; c < cycles; ++c) {
        for (std::uint8_t p : chord) {
            Note n{};
            n.startTick   = tick;
            n.lengthTicks = noteLenTicks;
            n.pitch       = p;
            n.velocity    = velocity;
            n.channel     = 0;
            notes.push_back(n);
            tick += stepTicks;
        }
    }
    return notes;
}

RollSnapshot renderRoll(const std::vector<Note>& notes, const RollSettings& s) {
    constexpr double kStep = kTicksPerQuarter / 4.0;      // 1/16 = 120 ticks
    constexpr double kBar  = kTicksPerQuarter * 4.0;
    RollSnapshot out;
    if (notes.empty()) return out;

    struct N { double on, len; std::uint8_t pitch; double vel; std::size_t idx; };
    std::vector<N> ns;
    ns.reserve(notes.size());
    const double q  = std::clamp(static_cast<double>(s.quantize), 0.0, 1.0);
    const double sw = std::clamp((static_cast<double>(s.swing) - 0.5) / 0.25, 0.0, 1.0);
    for (std::size_t i = 0; i < notes.size(); ++i) {
        const Note& n = notes[i];
        double on = static_cast<double>(n.startTick);
        const double k = std::floor(on / kStep + 0.5);
        on += (k * kStep - on) * q;                                   // quantize
        // Swing: notes on (or pulled to) an off-beat 1/16 land late.
        if (std::fabs(on - k * kStep) < 1.0 && static_cast<std::int64_t>(k) % 2 == 1)
            on += sw * kStep * 0.5;
        const double vel = s.useVelocity ? static_cast<double>(n.velocity) / 127.0 : 100.0 / 127.0;
        ns.push_back({on, std::max(10.0, static_cast<double>(n.lengthTicks)), n.pitch, vel, i});
    }
    std::sort(ns.begin(), ns.end(), [](const N& a, const N& b) {
        return a.on != b.on ? a.on < b.on : a.pitch < b.pitch;
    });

    // Chords: notes starting within 1/32 of each other.
    std::vector<N> played;
    played.reserve(ns.size() * 4);
    for (std::size_t i = 0; i < ns.size();) {
        std::size_t j = i + 1;
        while (j < ns.size() && ns[j].on - ns[i].on < kStep * 0.5) ++j;
        const std::size_t size = j - i;
        if (size >= 2 && s.arpeggiate) {
            // Rising 1/16 arpeggio over the chord's length.
            double len = 0.0;
            for (std::size_t k = i; k < j; ++k) len = std::max(len, ns[k].len);
            const int steps = std::max(1, static_cast<int>(len / kStep));
            for (int st = 0; st < steps; ++st) {
                N a = ns[i + static_cast<std::size_t>(st) % size];
                a.on  = ns[i].on + st * kStep;
                a.len = kStep * 0.9;
                played.push_back(a);
            }
        } else {
            for (std::size_t k = i; k < j; ++k) {
                N a = ns[k];
                if (size >= 2) a.on += static_cast<double>(k - i) * std::clamp(static_cast<double>(s.strum), 0.0, 1.0)
                                     * (kTicksPerQuarter / 10.0);
                played.push_back(a);
            }
        }
        i = j;
    }

    // Humanize: a fixed wobble per note (same every loop pass), scaled by the knob.
    const double h = std::clamp(static_cast<double>(s.humanize), 0.0, 1.0);
    double end = 0.0;
    for (auto& a : played) {
        if (h > 0.0) {
            std::uint32_t x = static_cast<std::uint32_t>(a.idx * 2654435761u + static_cast<std::uint32_t>(a.on));
            x ^= x >> 13; x *= 0x5bd1e995u; x ^= x >> 15;
            const double r1 = static_cast<double>(x & 0xFFFF) / 65535.0 * 2.0 - 1.0;
            const double r2 = static_cast<double>((x >> 16) & 0xFFFF) / 65535.0 * 2.0 - 1.0;
            a.on  = std::max(0.0, a.on + r1 * h * (kTicksPerQuarter / 20.0));
            a.vel = std::clamp(a.vel + r2 * h * (20.0 / 127.0), 1.0 / 127.0, 1.0);
        }
        end = std::max(end, a.on + a.len);
    }
    // At least 2 bars (what the grid shows), whole bars, at most 8.
    out.loopTicks = static_cast<std::int32_t>(std::clamp(std::ceil(end / kBar), 2.0, 8.0) * kBar);
    for (const auto& a : played) {
        RollEvent e;
        e.onTick   = std::fmod(a.on, static_cast<double>(out.loopTicks));
        e.offTick  = e.onTick + a.len;
        e.pitch    = a.pitch;
        e.velocity = static_cast<float>(a.vel);
        out.events.push_back(e);
    }
    std::sort(out.events.begin(), out.events.end(),
              [](const RollEvent& a, const RollEvent& b) { return a.onTick < b.onTick; });
    return out;
}

std::vector<Note> defaultHemRiff() {
    // (step in 1/16, length in 1/16, pitch, velocity). D minor, banjo-style
    // forward roll over two bars, closing on a D-minor chord.
    struct R { int step, len, pitch, vel; };
    static constexpr R kRiff[] = {
        {0, 2, 62, 112}, {2, 1, 57, 78}, {3, 1, 65, 92}, {4, 2, 62, 104}, {6, 1, 57, 74},
        {7, 1, 69, 96},  {8, 2, 67, 108}, {10, 1, 65, 80}, {11, 1, 62, 90}, {12, 2, 64, 100},
        {14, 2, 60, 84},
        {16, 2, 62, 112}, {18, 1, 57, 78}, {19, 1, 65, 92}, {20, 2, 67, 104}, {22, 1, 65, 76},
        {23, 1, 64, 88},
        {24, 8, 50, 110}, {24, 8, 53, 96}, {24, 8, 57, 100},   // D-minor chord
    };
    std::vector<Note> notes;
    for (const auto& r : kRiff) {
        Note n;
        n.startTick   = r.step * (kTicksPerQuarter / 4);
        n.lengthTicks = r.len * (kTicksPerQuarter / 4) - 10;
        n.pitch       = static_cast<std::uint8_t>(r.pitch);
        n.velocity    = static_cast<std::uint8_t>(r.vel);
        notes.push_back(n);
    }
    return notes;
}

} // namespace hem::midi
