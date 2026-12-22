#include "ui/FaceFeed.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/FaceLayout.hpp"
#include "ui/ParamBus.hpp"
#include "ai/AceJobs.hpp"
#include "vst/InsertChain.hpp"
#include "vst/Vst3Plugin.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace hem::ui {

std::string noteName(float hz) {
    if (!(hz > 0.0f)) return {};
    static const char* const n[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    const int midi = static_cast<int>(std::lround(69.0 + 12.0 * std::log2(static_cast<double>(hz) / 440.0)));
    char b[48];
    std::snprintf(b, sizeof b, "%s%d (%.1f Hz)", n[((midi % 12) + 12) % 12], midi / 12 - 1, static_cast<double>(hz));
    return b;
}

const std::vector<float>& FaceFeed::peaksOf(const std::vector<float>& mono, std::size_t offset,
                                            std::size_t length, int bins) {
    const auto key = std::make_tuple(static_cast<const void*>(mono.data()), offset, length, bins);
    auto it = peakCache_.find(key);
    if (it != peakCache_.end()) return it->second;
    if (peakCache_.size() > 256) peakCache_.clear();
    std::vector<float> p(static_cast<std::size_t>(bins), 0.0f);
    const std::size_t end = std::min(mono.size(), offset + length);
    if (end > offset && bins > 0) {
        const double per = double(end - offset) / bins;
        float top = 1e-6f;
        for (int b = 0; b < bins; ++b) {
            const auto a = offset + static_cast<std::size_t>(b * per);
            const auto z = std::min(end, offset + static_cast<std::size_t>((b + 1) * per) + 1);
            float m = 0.0f;
            for (std::size_t i = a; i < z; i += 4) m = std::max(m, std::fabs(mono[i]));
            p[static_cast<std::size_t>(b)] = m;
            top = std::max(top, m);
        }
        // Scale so quiet takes still show their shape.
        const float k = top < 0.25f ? 0.25f / top : 1.0f;
        for (float& v : p) v = std::min(1.0f, v * k);
    }
    return peakCache_.emplace(key, std::move(p)).first->second;
}

void FaceFeed::scrollBars(int bars) noexcept {
    s_.viewStartBar = std::max(0, s_.viewStartBar + bars);
}

void FaceFeed::scrollTracks(int rows, int numTracks) noexcept {
    s_.firstTrack = std::clamp(s_.firstTrack + rows, 0, std::max(0, numTracks - layout::kArrTrackRows));
}

void FaceFeed::showTrack(int row, int numTracks) noexcept {
    s_.firstTrack = std::clamp(s_.firstTrack, row - layout::kArrTrackRows + 1, std::max(0, row));
    scrollTracks(0, numTracks);
}

void FaceFeed::zoom(int dir) noexcept {
    static constexpr int kSteps[] = {4, 8, 13, 16, 26, 32, 52, 64, 104, 128};
    int i = 0;
    while (i < 9 && kSteps[i] < s_.viewBars) ++i;
    i = std::clamp(i + (dir > 0 ? -1 : 1), 0, 9);
    s_.viewBars = kSteps[i];
}

void FaceFeed::update(EngineGlue& glue, const ParamBus& bus, Tab tab, double dt) {
    FaceState& s = s_;
    s.tab = tab;

    // ---- transport / readout
    const auto& tr = glue.transport();
    s.bpm   = bus.get(ParamId::SessionBpm);
    s.tsNum = tr.tsNumerator();
    s.tsDen = tr.tsDenominator();
    const double sr = glue.sampleRate() > 0 ? glue.sampleRate() : 48000.0;
    const double beatSamples = sr * 60.0 / std::max(1.0, s.bpm) * 4.0 / std::max(1, s.tsDen);
    const double pos = static_cast<double>(tr.heardSamples());
    const double beats = pos / beatSamples;
    s.bar  = static_cast<int>(beats / std::max(1, s.tsNum)) + 1;
    s.beat = static_cast<int>(std::fmod(beats, std::max(1, s.tsNum))) + 1;
    s.tick = static_cast<int>((beats - std::floor(beats)) * 960.0);
    const auto st = tr.state();
    s.playing   = st == hem::Transport::State::Playing || st == hem::Transport::State::Recording;
    s.recording = st == hem::Transport::State::Recording;

    // ---- meters: peak hold with a ~0.3 s fall
    const float fall = static_cast<float>(std::exp(-std::max(0.0, dt) / 0.30));
    auto& m = glue.meters();
    const auto follow = [&](float& shown, std::atomic<float>& src) {
        const float v = EngineGlue::LevelMeters::take(src);
        shown = std::max(v, shown * fall);
    };
    follow(s.masterL, m.masterL);
    follow(s.masterR, m.masterR);
    // Shown by row, like the strips themselves.
    for (int i = 0; i < kMixerStrips; ++i)
        follow(s.strip[static_cast<std::size_t>(i)],
               m.strip[static_cast<std::size_t>(i < kMixerChannels ? bus.channelOfRow(i) : i)]);

    // ---- tracks (Tab 1 lanes, Tab 2 names)
    auto& tl = glue.timeline();
    const double barSamples  = beatSamples * std::max(1, s.tsNum);
    const double viewSamples = barSamples * s.viewBars;
    // Page the view along with the playhead while playing.
    if (s.playing) {
        const int playBar = static_cast<int>(pos / barSamples);
        if (playBar < s.viewStartBar || playBar >= s.viewStartBar + s.viewBars)
            s.viewStartBar = (playBar / s.viewBars) * s.viewBars;
    }
    const double viewStart = barSamples * s.viewStartBar;
    s.tracks.clear();
    scrollTracks(0, tl.numTracks());
    s.moreTracks = std::max(0, tl.numTracks() - layout::kArrTrackRows);
    for (int i = s.firstTrack; i < std::min(tl.numTracks(), s.firstTrack + layout::kArrTrackRows); ++i) {
        const auto& t = tl.track(i);
        FaceState::TrackRow row;
        row.name = t.name();
        for (const auto& c : t.clips()) {
            if (!c.source || c.source->channels.empty()) continue;
            const auto& pl = c.clip.placement();
            FaceState::Clip fc;
            const double c0 = static_cast<double>(pl.timelineStartSamples);
            const double c1 = c0 + static_cast<double>(pl.lengthSamples);
            fc.start = (c0 - viewStart) / viewSamples;
            fc.end   = (c1 - viewStart) / viewSamples;
            if (fc.start >= 1.0 || fc.end <= 0.0) continue;
            fc.id         = c.id;
            fc.fadeIn     = static_cast<double>(pl.fadeInSamples) / viewSamples;
            fc.fadeOut    = static_cast<double>(pl.fadeOutSamples) / viewSamples;
            fc.headInView = fc.start >= 0.0;
            fc.tailInView = fc.end <= 1.0;
            // Only the part of the clip inside the view: its own waveform.
            const double v0 = std::max(c0, viewStart), v1 = std::min(c1, viewStart + viewSamples);
            const auto srcOff = static_cast<std::size_t>(std::max<std::int64_t>(0, pl.sourceOffsetSamples)) +
                                static_cast<std::size_t>(v0 - c0);
            const auto srcLen = static_cast<std::size_t>(std::max(0.0, v1 - v0));
            fc.start = std::max(0.0, fc.start);
            fc.end   = std::min(1.0, fc.end);
            const int bins = std::clamp(static_cast<int>((fc.end - fc.start) * 250.0), 8, 250);
            fc.peaks = peaksOf(c.source->channels[0], srcOff, srcLen, bins);
            row.clips.push_back(std::move(fc));
        }
        s.tracks.push_back(std::move(row));
    }
    s.selectedTrack = std::clamp(static_cast<int>(std::lround(bus.get(ParamId::Session_SelectedTrack))), 0, kMixerChannels - 1);
    {
        const double ph = (pos - viewStart) / viewSamples;
        s.playhead = ((s.playing || pos > 0) && ph >= 0.0 && ph <= 1.0) ? ph : -1.0;
    }

    s.riffPeaks.clear();
    s.inputName.clear();
    if (tl.numTracks() > 0) {
        const auto& t0 = tl.track(0);
        for (const auto& c : t0.clips()) {
            if (!c.source || c.source->channels.empty()) continue;
            const auto& pl = c.clip.placement();
            s.riffPeaks = peaksOf(c.source->channels[0], static_cast<std::size_t>(std::max<std::int64_t>(0, pl.sourceOffsetSamples)),
                                  static_cast<std::size_t>(std::max<std::int64_t>(0, pl.lengthSamples)), 150);
            s.inputName = c.clip.name();
            break;
        }
    }
    s.inputPeaks = s.riffPeaks;

    // ---- insert names
    const auto nameOf = [](const hem::vst::InsertChain& ch, int slot) -> std::string {
        const auto* p = ch.plugin(slot);
        return p ? p->name() : std::string();
    };
    for (int i = 0; i < 6; ++i)
        s.inserts[static_cast<std::size_t>(i)] = nameOf(glue.channelInserts(bus.channelOfRow(s.selectedTrack)), i);
    for (int i = 0; i < 6; ++i)
        s.masterInserts[static_cast<std::size_t>(i)] = nameOf(glue.masterInserts(), i);
    const int bank = std::clamp(static_cast<int>(std::lround(bus.get(ParamId::Mixer_BankSelect))), 0, kMixerBanks - 1);
    for (int ch = 0; ch < 8; ++ch) {
        const int strip = bank * kMixerVisibleStrips + ch;
        auto& nm = s.stripNames[static_cast<std::size_t>(ch)];
        auto& ins = s.stripInserts[static_cast<std::size_t>(ch)];
        ins = {};
        if (strip == kMixerStripBeatBus)          nm = "BEAT BUS";
        else if (strip == kMixerStripReverbReturn) nm = "REVERB A";
        else if (strip == kMixerStripDelayReturn)  nm = "DELAY B";
        else if (strip >= kMixerStrips)            nm.clear();
        else {
            nm = strip < tl.numTracks() ? tl.track(strip).name() : "CH " + std::to_string(strip + 1);
            int k = 0;
            for (int i = 0; i < 6 && k < 3; ++i) {
                std::string n = nameOf(glue.channelInserts(bus.channelOfRow(strip)), i);
                if (!n.empty()) ins[static_cast<std::size_t>(k++)] = std::move(n);
            }
        }
    }

    // ---- forger
    auto& fb = glue.forgeBench();
    s.rootText.clear();
    s.forgePeaks.clear();
    s.forgeKeys = std::lround(bus.get(ParamId::Phys_Mode)) == 3;
    for (int i = 0; i < 4; ++i) {
        s.layerLoaded[static_cast<std::size_t>(i)] = fb.hasLayer(i);
        s.layerNames[static_cast<std::size_t>(i)] = fb.hasLayer(i) ? glue.forgeLayerNames()[static_cast<std::size_t>(i)] : std::string();
        if (s.rootText.empty() && fb.rootHz(i) > 0.0f) s.rootText = "ROOT: " + noteName(fb.rootHz(i));
        if (s.forgePeaks.empty() && fb.hasLayer(i)) {
            const auto& raw = fb.rawLayer(i);
            s.forgePeaks = peaksOf(raw, 0, raw.size(), 160);
        }
    }

    // ---- beat position
    if (s.playing) {
        const int res = static_cast<int>(std::lround(bus.get(ParamId::Beat_StepResolution)));
        const double stepSamples = beatSamples / 4.0 * (res <= 0 ? 2.0 : (res >= 2 ? 0.5 : 1.0));
        const int len = std::clamp(static_cast<int>(std::lround(bus.get(ParamId::Beat_PatternLength))), 8, kBeatSteps);
        s.playStep = static_cast<int>(pos / stepSamples) % len;
    } else {
        s.playStep = -1;
    }

    // ---- ACE-Step
    auto& aj = glue.aceJobs();
    s.aceBusy = aj.busy();
    s.aceProgress = aj.progress();
    for (int i = 0; i < 13; ++i) {
        const auto& stem = aj.stem(i);
        // The plate prints the row numbers, so drop the "01 " in front.
        std::string nm = hem::ai::AceJobs::stemName(i);
        if (nm.size() > 3 && nm[2] == ' ') nm = nm.substr(3);
        s.stemNames[static_cast<std::size_t>(i)] = nm;
        s.stemState[static_cast<std::size_t>(i)] =
            stem.state == hem::ai::AceJobs::State::Working ? 1 :
            stem.state == hem::ai::AceJobs::State::Ready   ? 2 :
            stem.state == hem::ai::AceJobs::State::Failed  ? 3 : 0;
    }
    // The lyric script, split into its bracketed sections for drawing.
    s.lyrics.clear();
    {
        std::string head, body;
        bool open = false;
        std::size_t a = 0;
        const std::string& txt = glue.aceLyrics();
        while (a <= txt.size()) {
            std::size_t b = txt.find('\n', a);
            if (b == std::string::npos) b = txt.size();
            std::string line = txt.substr(a, b - a);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
                if (open) s.lyrics.push_back({head, body});
                head = line.substr(1, line.size() - 2);
                body.clear();
                open = true;
            } else if (!line.empty()) {
                if (!open) { head = "Verse 1"; open = true; }
                body += (body.empty() ? "" : " / ") + line;
            }
            a = b + 1;
        }
        if (open) s.lyrics.push_back({head, body});
    }
}

} // namespace hem::ui
