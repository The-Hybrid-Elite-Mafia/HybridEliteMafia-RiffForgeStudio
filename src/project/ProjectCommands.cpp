#include "project/ProjectCommands.hpp"

#include "ai/AceStepTags.hpp"
#include "daw/Timeline.hpp"
#include "daw/Transport.hpp"
#include "dsp/Resampler.hpp"
#include "dsp/RiffRepair.hpp"
#include "instruments/OneNoteForger.hpp"
#include "instruments/Sfz.hpp"
#include "midi/MidiFile.hpp"
#include "midi/PatternForge.hpp"
#include "project/FileDialogs.hpp"
#include "project/BounceEngine.hpp"
#include "project/HemProject.hpp"
#include "project/PluginSlots.hpp"
#include "project/WavIo.hpp"
#include "project/AudioFileRead.hpp"
#include "ui/ControlManifest.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <sstream>

namespace hem::project {

namespace {

std::string timestampedName(const std::string& stem, const std::string& ext) {
    using namespace std::chrono;
    const auto t = system_clock::to_time_t(system_clock::now());
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm);
    return stem + "_" + buf + ext;
}

// A control whose value is part of the project (not a button, key or
// a live capture switch).
bool isSavedSetting(hem::ui::ParamId id) {
    using hem::ui::ParamId;
    using hem::ui::ParamType;
    if (id == ParamId::None || id == ParamId::Track_RecordArm || id == ParamId::OneNote_RecordInput) return false;
    const auto spec = hem::ui::paramSpec(id);
    if (!spec.known) return false;
    return spec.type == ParamType::Toggle || spec.type == ParamType::Continuous ||
           spec.type == ParamType::Stepped || spec.type == ParamType::Radio;
}

// `lost` collects the names of sounds whose WAV could not be written.
HemProject snapshotFromGlue(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                            const std::string& clipsDir,
                            const std::string& clipsRelPrefix,
                            std::vector<std::string>& lost) {
    HemProject p;
    p.bpm = static_cast<double>(bus.get(hem::ui::ParamId::SessionBpm));
    std::map<const hem::SourceBuffer*, std::string> written;   // the pieces of a split share one file
    for (int i = 0; i < glue.timeline().numTracks(); ++i) {
        const auto& t = glue.timeline().track(i);
        TrackEntry e;
        e.name         = t.name();
        e.channelCount = 2;
        e.volumeDb     = 20.0f * std::log10(std::max(1e-6f, t.gain()));
        e.pan          = t.pan();
        e.muted        = t.mute();
        e.solo         = t.solo();
        p.tracks.push_back(std::move(e));

        int ci = 0;
        for (const auto& shown : t.clips()) {
            if (!shown.source) continue;
            const hem::ClipOnTimeline cot = glue.riffLab().asSaved(shown, i);
            const auto& src = cot.source;
            if (src->frames() == 0) continue;
            std::string& fname = written[src.get()];
            if (fname.empty()) {
                fname = "t" + std::to_string(i) + "_c" + std::to_string(ci) + ".wav";
                WavBuffer wb;
                wb.sampleRate  = src->sampleRate;
                wb.numChannels = src->numChannels;
                wb.channels    = src->channels;
                if (!writeWav(clipsDir + "/" + fname, wb, WavFormat::Float32)) lost.push_back(cot.clip.name());
            }

            AudioClipEntry ce;
            ce.trackIndex           = i;
            ce.name                 = cot.clip.name();
            ce.wavPath              = clipsRelPrefix + "/" + fname;
            ce.timelineStartSamples = cot.clip.placement().timelineStartSamples;
            ce.lengthSamples        = cot.clip.placement().lengthSamples;
            ce.sourceOffsetSamples  = cot.clip.placement().sourceOffsetSamples;
            ce.gainLinear           = cot.clip.placement().gainLinear;
            ce.fadeInSamples        = cot.clip.placement().fadeInSamples;
            ce.fadeOutSamples       = cot.clip.placement().fadeOutSamples;
            ce.looped               = cot.clip.placement().looped;
            p.audioClips.push_back(std::move(ce));
            ++ci;
        }
    }
    // The 1-Note Forger's layers, as they were loaded or recorded.
    const auto& bench = glue.forgeBench();
    for (int i = 0; i < hem::instruments::ForgeBench::kSlots; ++i) {
        if (!bench.hasLayer(i)) continue;
        const std::string fname = "forge_layer" + std::to_string(i + 1) + ".wav";
        ForgeLayerEntry le;
        le.slot    = i;
        le.name    = glue.forgeLayerNames()[static_cast<std::size_t>(i)];
        le.wavPath = clipsRelPrefix + "/" + fname;
        WavBuffer wb;
        wb.sampleRate  = glue.timeline().sampleRate();
        wb.numChannels = 1;
        wb.channels    = {bench.rawLayer(i)};
        if (!writeWav(clipsDir + "/" + fname, wb, WavFormat::Float32))
            lost.push_back("forged layer " + std::to_string(i + 1) + " (" + le.name + ")");
        p.forgeLayers.push_back(std::move(le));
    }
    // Every saved control setting: mixer, beat pads and rows, knobs and
    // switches. Buttons, keys and the live REC-input switch are not settings.
    for (int id = 0; id < 2048; ++id) {
        const auto pid = static_cast<hem::ui::ParamId>(id);
        if (!isSavedSetting(pid)) continue;
        // Track knobs go by row: an opened song has its tracks on channels 1, 2, 3...
        const bool track = hem::ui::isMixerParam(pid) && hem::ui::mixerStripOf(pid) < hem::ui::kMixerChannels;
        const float v = bus.get(track ? hem::ui::mixerParam(bus.channelOfRow(hem::ui::mixerStripOf(pid)),
                                                            hem::ui::mixerFieldOf(pid))
                                      : pid);
        // Keys on the forged instrument, but nothing is forged: don't save silent keys.
        if (pid == hem::ui::ParamId::Phys_Mode && v >= 2.5f && p.forgeLayers.empty()) continue;
        p.params.push_back({id, v});
    }
    p.aceLyrics    = glue.aceLyrics();
    p.hasAceLyrics = true;
    // The piano roll travels as a MIDI clip (not tied to a track).
    if (!glue.pianoRoll().empty()) {
        hem::midi::MidiFile mf;
        mf.setBpm(p.bpm);
        for (const auto& n : glue.pianoRoll()) mf.addNote(n);
        MidiClipEntry mc;
        mc.name       = "Piano Roll";
        mc.trackIndex = -1;
        mc.smfBytes   = mf.buildBytes();
        p.midiClips.push_back(std::move(mc));
    }
    return p;
}

// A sound file, ready to go on the timeline. Null if it cannot be read.
std::shared_ptr<hem::SourceBuffer> loadSource(const std::string& path, int sampleRate) {
    WavBuffer wav = readAudioFile(path);
    if (wav.numFrames() == 0) return nullptr;
    auto src = std::make_shared<hem::SourceBuffer>();
    src->sampleRate  = sampleRate;
    src->numChannels = wav.numChannels;
    src->channels    = hem::dsp::resampleChannels(std::move(wav.channels), wav.sampleRate, sampleRate);
    return src;
}

// Replace the timeline with the project's tracks and clips. The new
// content is assembled off to the side and swapped in with one publish,
// so the audio thread plays either the old project or the complete new
// one, never a half-loaded mix.
void restoreClipsIntoGlue(const HemProject& p, hem::ui::EngineGlue& glue,
                          const std::string& projFileDir) {
    hem::Timeline fresh(glue.timeline().sampleRate());
    for (std::size_t i = 0; i < p.tracks.size(); ++i) {
        const int idx = fresh.addTrack(p.tracks[i].name);
        if (idx < 0) break;   // more tracks than a timeline holds
        fresh.track(idx).setGain(std::pow(10.0f, p.tracks[i].volumeDb / 20.0f));
        fresh.track(idx).setPan (p.tracks[i].pan);
        fresh.track(idx).setMute(p.tracks[i].muted);
        fresh.track(idx).setSolo(p.tracks[i].solo);
    }
    std::map<std::string, std::shared_ptr<hem::SourceBuffer>> loaded;   // clips of one file share its sound
    for (const auto& c : p.audioClips) {
        if (c.trackIndex < 0 || c.trackIndex >= fresh.numTracks()) continue;
        const std::filesystem::path stored(c.wavPath);
        const std::string path = stored.is_absolute()
            ? stored.string()
            : (std::filesystem::path(projFileDir) / stored).string();
        auto& src = loaded[path];
        if (!src) src = loadSource(path, fresh.sampleRate());
        if (!src) continue;
        hem::ClipPlacement pl;
        pl.timelineStartSamples = c.timelineStartSamples;
        pl.lengthSamples        = c.lengthSamples;
        pl.sourceOffsetSamples  = c.sourceOffsetSamples;
        pl.gainLinear           = c.gainLinear;
        pl.fadeInSamples        = c.fadeInSamples;
        pl.fadeOutSamples       = c.fadeOutSamples;
        pl.looped               = c.looped;
        fresh.track(c.trackIndex).addClip(src, pl, c.name);
    }
    glue.timeline().assignTracksFrom(fresh);

    std::vector<hem::midi::Note> roll;
    for (const auto& mc : p.midiClips) {
        if (mc.name != "Piano Roll") continue;
        hem::midi::MidiFile mf;
        if (mf.parseBytes(mc.smfBytes)) roll = mf.notes();
    }
    glue.setPianoRoll(std::move(roll));
}

// Put the project's forged layers back and drop the ones of the project that
// was open before. Returns a piece of the status line ("" = no layers).
std::string restoreForgeLayers(const HemProject& p, hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                               const std::string& projFileDir) {
    glue.resetForge();
    bus.set(hem::ui::ParamId::OneNote_RecordInput, 0.0f);
    std::string missing;
    for (const auto& l : p.forgeLayers) {
        const std::filesystem::path stored(l.wavPath);
        const std::string path = stored.is_absolute()
            ? stored.string()
            : (std::filesystem::path(projFileDir) / stored).string();
        auto wav = readWav(path);
        if (wav.numFrames() == 0) {
            missing += ", forged layer " + std::to_string(l.slot + 1) + " (" + l.name + ") is MISSING its sound file";
            continue;
        }
        glue.restoreForgeLayer(l.slot, std::move(wav.channels[0]), wav.sampleRate, l.name);
    }
    const int back = glue.forgeBench().layerCount();
    // Nothing forged: the keys must not stay on an empty instrument.
    if (back == 0 && bus.get(hem::ui::ParamId::Phys_Mode) >= 2.5f)
        bus.set(hem::ui::ParamId::Phys_Mode, 0.0f);
    // Finish the build now: the keys work at once, and the forger's own
    // "ready" message does not replace OPEN's message (and its warnings).
    if (back > 0) glue.settleForge(bus);
    return (back > 0 ? ", " + std::to_string(back) + " forged layer(s)" : std::string()) + missing;
}

std::string joined(const std::vector<std::string>& parts) {
    std::string s;
    for (const auto& p : parts) s += (s.empty() ? "" : "; ") + p;
    return s;
}

hem::dsp::RiffRepairParams riffParamsFromBus(hem::ui::ParamBus& bus) {
    return hem::ui::EngineGlue::riffParams(bus);
}

} // namespace

std::string runRiffExtract(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                           const std::string& projectDir) {
    const bool riffBtn  = bus.consume(hem::ui::ParamId::RiffRepair_ExtractAudioToMidi);
    const bool pianoBtn = bus.consume(hem::ui::ParamId::Piano_ExtractFromAudio);
    if (!riffBtn && !pianoBtn) return {};

    const std::vector<float> mono = glue.trackOneMono();
    if (mono.empty())
        return "[MIDI] Extract: no audio clip on track 1 to analyze.";

    const double bpm = static_cast<double>(bus.get(hem::ui::ParamId::SessionBpm));
    // Track 1 already plays the repaired riff (the Riff Lab renders it
    // live), so extract exactly what is heard: no second repair pass.
    hem::dsp::RiffRepairParams rp = riffParamsFromBus(bus);
    rp.quantizeStrength      = 0.0f;
    rp.speed                 = 1.0f;
    rp.tuneSemitones         = 0.0f;
    rp.fineTuneCents         = 0.0f;
    rp.pitchCorrectionAmount = 0.0f;

    hem::dsp::RiffRepair repair;
    repair.init(glue.timeline().sampleRate());
    const std::vector<hem::midi::Note> notes =
        repair.extract(mono.data(), mono.size(), bpm, rp);

    std::error_code ec;
    std::filesystem::create_directories(projectDir, ec);
    const std::string path = projectDir + "/" + timestampedName("extracted", ".mid");

    hem::midi::MidiFile mf;
    mf.setBpm(bpm);
    for (const auto& n : notes) mf.addNote(n);
    const bool ok = mf.writeToFile(path);
    // The notes also land in the piano roll, where they play and can be edited.
    if (!notes.empty()) glue.setPianoRoll(notes);

    if (!ok)
        return "[MIDI] Extract: wrote " + std::to_string(notes.size()) +
               " note(s) but FAILED to save " + path;
    return "[MIDI] Extracted " + std::to_string(notes.size()) +
           " note(s) into the piano roll and " + path;
}

std::string runForgeExport(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                           const std::string& projectDir) {
    if (!bus.consume(hem::ui::ParamId::OneNote_ForgeExportSfz)) return {};

    // The loaded forger layers (stacked: all play together), or track 1's
    // clip when no layer is loaded.
    std::vector<hem::instruments::ForgedLayerInput> layers;
    auto& bench = glue.forgeBench();
    for (int i = 0; i < hem::instruments::ForgeBench::kSlots; ++i) {
        if (!bench.hasLayer(i)) continue;
        hem::instruments::ForgedLayerInput layer;
        layer.name        = "hem_forge_layer" + std::to_string(i + 1);
        layer.monoSamples = bench.rawLayer(i);
        layer.sampleRate  = static_cast<int>(glue.timeline().sampleRate());
        layers.push_back(std::move(layer));
    }
    if (layers.empty()) {
        const std::vector<float> mono = glue.trackOneMono();
        if (mono.empty())
            return "[FORGE] Export: load a layer (or put audio on track 1) first.";
        hem::instruments::ForgedLayerInput layer;
        layer.name        = "hem_forge";
        layer.monoSamples = mono;
        layer.sampleRate  = static_cast<int>(glue.timeline().sampleRate());
        layers.push_back(std::move(layer));
    }

    std::error_code ec;
    const std::string outDir = projectDir + "/" + timestampedName("forged_pack", "");
    std::filesystem::create_directories(outDir, ec);

    hem::instruments::OneNoteForger forger;
    const auto res = forger.forge(layers, outDir, "HEM_Forged_Instrument");
    if (!res.ok)
        return "[FORGE] Export FAILED (no clear pitch found in a layer).";
    return "[FORGE] Forged " + std::to_string(res.regions.size()) +
           " layer(s), root " + std::to_string(res.detectedMidi) +
           " (" + std::to_string(static_cast<int>(res.detectedHz)) + " Hz) -> " + outDir;
}

std::string commitLiveTake(hem::ui::EngineGlue& glue, const hem::ui::ParamBus& bus,
                           hem::audio::CaptureBuffer& capture) {
    auto& tl = glue.timeline();
    const auto now = glue.transport().state();
    int target = bus.firstArmedTrack();
    if (now != hem::Transport::State::Recording && target >= 0) {
        // The take goes on the armed channel's own track.
        while (tl.numTracks() <= target && tl.numTracks() < hem::Timeline::kMaxTracks)
            tl.addTrack("REC " + std::to_string(tl.numTracks() + 1));
    }
    const std::int64_t n = capture.onTransportEdge(now, tl, target);
    if (n <= 0) return {};
    char buf[96];
    std::snprintf(buf, sizeof buf, "[REC] Take of %.2f s committed to track %d.",
                  static_cast<double>(n) / tl.sampleRate(), target + 1);
    return buf;
}

namespace {

struct ImportResult { int audio = 0, midi = 0; std::string bad; };

// Bring files into the song. Sound files land at song sample `start`: the
// first on track `row` if there is one, the rest each on a new track. MIDI
// files go into the piano roll (Tab 4).
ImportResult importFiles(hem::ui::EngineGlue& glue, const std::vector<std::string>& files,
                         int row, std::int64_t start) {
    ImportResult r;
    auto& tl = glue.timeline();
    for (const auto& f : files) {
        const std::filesystem::path fp(f);
        const auto refuse = [&] { r.bad += (r.bad.empty() ? "" : ", ") + fp.filename().string(); };
        std::string ext = fp.extension().string();
        for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext == ".mid" || ext == ".midi") {
            hem::midi::MidiFile mf;
            if (mf.readFromFile(f) && !mf.notes().empty()) { glue.setPianoRoll(mf.notes()); ++r.midi; }
            else refuse();
            continue;
        }
        // Decode first, so a file that can't be read leaves no empty track.
        auto src = isImportableAudio(f) ? loadSource(f, tl.sampleRate()) : nullptr;
        if (!src) { refuse(); continue; }
        const int onto = row >= 0 && row < tl.numTracks() && r.audio == 0 ? row : tl.addTrack(fp.stem().string());
        if (onto < 0) { refuse(); continue; }
        hem::ClipPlacement pl;
        pl.timelineStartSamples = start;
        pl.lengthSamples        = src->frames();
        if (tl.addClipToTrack(onto, std::move(src), pl, fp.filename().string())) ++r.audio;
    }
    return r;
}

} // namespace

std::string dropFiles(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                      const std::vector<std::string>& files, int row, std::int64_t start) {
    if (files.empty()) return {};
    glue.history().capture(glue, bus);   // what was there before is one undo step away
    const bool onTrack = row >= 0 && row < glue.timeline().numTracks();
    const ImportResult r = importFiles(glue, files, row, start);
    glue.history().capture(glue, bus);
    std::string msg = "[DROP]";
    if (r.audio > 0)
        msg += " " + std::to_string(r.audio) + " sound file(s) added" +
               (onTrack ? ", the first on track " + std::to_string(row + 1) : std::string(" on new tracks")) + ".";
    if (r.midi > 0)      msg += " MIDI -> piano roll.";
    if (!r.bad.empty())  msg += " Can't use: " + r.bad + ". Drop WAV, MP3, FLAC or MIDI files.";
    return msg;
}

std::string dispatchFileCommands(hem::ui::EngineGlue& glue,
                                 hem::ui::ParamBus&   bus,
                                 const std::string&   projectDir) {
    std::error_code ec;
    std::filesystem::create_directories(projectDir, ec);

    if (bus.consume(hem::ui::ParamId::FileNew)) {
        const int tracks = glue.timeline().numTracks();
        glue.transport().setState(hem::Transport::State::Stopped);
        glue.transport().setPositionSamples(0);
        glue.timeline().clear();
        // A new project starts silent: no beat steps until you generate or
        // draw them (the beat plays along with the song on PLAY).
        glue.setBeatPattern(hem::midi::BeatPattern{});
        glue.resetForge();
        glue.setPianoRoll({});
        clearPluginSlots(glue);
        glue.aceLyrics() = hem::ui::EngineGlue::defaultAceLyrics();
        bus.resetToDefaults();
        glue.history().reset(glue, bus);
        return "[FILE] New project (removed " + std::to_string(tracks) +
               " track(s), controls back to defaults).";
    }

    if (bus.consume(hem::ui::ParamId::FileSave)) {
        // Native Save-As dialog on Windows; headless this lands in projectDir.
        const std::string stem = timestampedName("session", "");
        const auto chosen = saveHemProject(projectDir, stem);
        if (!chosen) return "[FILE] Save cancelled.";
        const std::string path = *chosen;
        const std::filesystem::path pp(path);
        const std::string base = pp.stem().string();
        const std::string parent = pp.has_parent_path() ? pp.parent_path().string() : projectDir;
        const std::string clipsAbs = parent + "/" + base + "_clips";
        std::filesystem::create_directories(clipsAbs, ec);
        std::vector<std::string> lost;
        glue.history().finishClosing(glue, bus);
        auto p = snapshotFromGlue(glue, bus, clipsAbs, base + "_clips", lost);
        collectPluginSlots(glue, p);
        if (!p.writeToFile(path)) return "[FILE] Save FAILED to " + path;
        if (!lost.empty())
            return "[FILE] Save INCOMPLETE: could not write the sound of " + joined(lost) + " -> " + path;
        return "[FILE] Saved " + path +
               " (" + std::to_string(p.audioClips.size()) + " clips" +
               (p.forgeLayers.empty() ? std::string()
                                      : ", " + std::to_string(p.forgeLayers.size()) + " forged layer(s)") + ")";
    }

    if (bus.consume(hem::ui::ParamId::FileOpen)) {
        // Native Open dialog on Windows; headless this picks the newest
        // .hemproj in projectDir.
        const auto chosen = openHemProject(projectDir);
        if (!chosen)
            return "[FILE] Open: no .hemproj chosen (none found in " + projectDir + ").";
        const std::filesystem::path pick(*chosen);
        bool ok = false;
        auto p = HemProject::loadFromFile(pick.string(), &ok);
        if (!ok) return "[FILE] Open FAILED: " + pick.string();
        glue.history().finishClosing(glue, bus);
        bus.set(hem::ui::ParamId::SessionBpm, static_cast<float>(p.bpm));
        restoreClipsIntoGlue(p, glue, pick.parent_path().string());
        // Songs from before 0.1.4 say nothing about these: they keep the
        // strings, the 808 and the centre level they were made with.
        for (const auto old : {hem::ui::ParamId::Song_OldStrings, hem::ui::ParamId::Song_Old808,
                               hem::ui::ParamId::Song_OldPanLaw})
            bus.set(old, 1.0f);
        for (const auto knob : {hem::ui::ParamId::Phys_StringRing, hem::ui::ParamId::Phys_SubLength})
            bus.set(knob, hem::ui::paramSpec(knob).def);
        // Control settings (files from before PARM existed keep the current
        // ones; the dials that started elsewhere back then go back there).
        if (p.params.empty()) {
            bus.set(hem::ui::ParamId::Phys_HarmonicDrive, 0.3f);
            bus.set(hem::ui::ParamId::Phys_PitchEnvelope, 0.5f);
            bus.set(hem::ui::ParamId::Phys_GlideTime, 0.05f);
            bus.set(hem::ui::ParamId::Phys_WoodDamping, 0.5f);
        }
        for (const auto& [id, v] : p.params) {
            const auto pid = static_cast<hem::ui::ParamId>(id);
            if (isSavedSetting(pid) && std::isfinite(v)) bus.set(pid, v);
        }
        if (p.hasAceLyrics) glue.aceLyrics() = p.aceLyrics;
        const std::string forged = restoreForgeLayers(p, glue, bus, pick.parent_path().string());
        const std::string plugs = restorePluginSlots(glue, p);
        glue.history().reset(glue, bus);
        return "[FILE] Opened " + pick.string() +
               " (" + std::to_string(p.tracks.size()) + " tracks, " +
               std::to_string(p.audioClips.size()) + " clips" + forged +
               (plugs.empty() ? std::string() : ", " + plugs) +
               (bus.get(hem::ui::ParamId::Song_OldPanLaw) >= 0.5f ? ", an older song: it keeps its old sound" : "") + ")";
    }

    if (bus.consume(hem::ui::ParamId::FileBounceMaster)) {
        const std::string path =
            projectDir + "/" + timestampedName("master", ".wav");
        glue.settleForge(bus);   // a layer loaded a moment ago is still being built
        std::vector<std::string> problems;
        if (!bounceSongToWav(glue, bus, path, WavFormat::Float32, &problems))
            return "[FILE] Bounce FAILED to " + path;
        if (!problems.empty())
            return "[FILE] Bounced, but " + joined(problems) + " -> " + path;
        return "[FILE] Bounced master -> " + path;
    }

    if (bus.consume(hem::ui::ParamId::FileExportStems)) {
        const std::string stemDir =
            projectDir + "/" + timestampedName("stems", "");
        std::filesystem::create_directories(stemDir, ec);
        glue.settleForge(bus);
        std::vector<std::string> problems;
        const int n = exportSongStems(glue, bus, stemDir, WavFormat::Float32, &problems);
        return "[FILE] Exported " + std::to_string(n) + " stem(s)" +
               (problems.empty() ? std::string() : ", but " + joined(problems)) + " -> " + stemDir;
    }

    if (bus.consume(hem::ui::ParamId::FileImportStems)) {
        // Native multi-select Import dialog on Windows; headless this takes
        // every .wav / .mid in projectDir. Each file lands on a fresh track
        // aligned to Bar 1.
        const std::vector<std::string> files = importMedia(projectDir);
        if (files.empty())
            return "[FILE] Import: no files chosen.";
        const ImportResult r = importFiles(glue, files, -1, 0);
        std::string msg = "[FILE] Imported " + std::to_string(r.audio) +
                          " song/stem file(s) of " + std::to_string(files.size()) + " chosen.";
        if (!r.bad.empty()) msg += " Could not be read: " + r.bad + ".";
        if (r.midi > 0) msg += " MIDI -> piano roll.";
        return msg;
    }

    // Track Inspector VST3 slots. The app window takes these first and shows
    // its plugin list; without a window (tests, CI) an empty slot loads the
    // first effect found under $HEM_VST3_PICK.
    if (const SlotClick c = takeSlotClick(glue, bus); c.channel >= 0) {
        if (!c.wantsPicker) return c.status;
        if (const auto pick = headlessPick())
            return loadPluginIntoSlot(glue, c.channel, c.slot, pick->modulePath, pick->classUid);
        return "[VST3] Track " + std::to_string(c.channel + 1) + " slot " + std::to_string(c.slot + 1) +
               ": no plugin chosen.";
    }

    // Extract Audio to MIDI (Riff Lab + Piano Roll buttons).
    if (std::string s = runRiffExtract(glue, bus, projectDir); !s.empty())
        return s;

    // 1-Note Forger: Forge & Export .sfz pack button.
    if (std::string s = runForgeExport(glue, bus, projectDir); !s.empty())
        return s;

    // ACE-Step: the Launch Arrangement Task button (Tab 5) and the Riff Lab
    // "Send Riff to Local ACE-Step" trigger (Tab 1). Both talk only to the
    // user's local ACE-Step 1.5 server at 127.0.0.1:8001; offline this
    // reports that the server could not be reached.
    hem::ai::AceStepLocalBridge aceBridge;
    aceBridge.setServer("127.0.0.1", 8001);
    // Songs and stems land in this project's folder -- set before LAUNCH,
    // or the first song of a session went to a default folder instead.
    glue.aceJobs().setOutputDir(projectDir);
    if (std::string s = launchAceTask(glue, bus, aceBridge); !s.empty())
        return s;
    if (std::string s = runAceStudio(glue, bus, projectDir); !s.empty())
        return s;

    // UNDO, REDO, SPLIT and DELETE on the bottom rail.
    return glue.arrange().buttons(glue, bus);
}

hem::ai::LyricScript parseLyricScript(const std::string& text) {
    hem::ai::LyricScript out;
    auto trim = [](std::string v) {
        const auto a = v.find_first_not_of(" \t\r");
        if (a == std::string::npos) return std::string();
        const auto b = v.find_last_not_of(" \t\r");
        return v.substr(a, b - a + 1);
    };
    // HEM vocal rule: no parenthetical echoes -- "(yeah)" style asides go.
    auto noEchoes = [](const std::string& v) {
        std::string r;
        int depth = 0;
        for (char c : v) {
            if (c == '(') { ++depth; continue; }
            if (c == ')') { if (depth > 0) --depth; continue; }
            if (depth == 0) r += c;
        }
        return r;
    };
    std::string header, body;
    bool open = false;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const std::string t = trim(line);
        if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
            if (open) out.addSection(header, trim(body));
            header = trim(t.substr(1, t.size() - 2));
            body.clear();
            open = true;
            continue;
        }
        const std::string words = trim(noEchoes(t));
        if (words.empty()) continue;
        if (!open) { header = "Verse 1"; open = true; }
        if (!body.empty()) body += "\n";
        body += words;
    }
    if (open) out.addSection(header, trim(body));
    if (out.sections.empty()) {
        out.addSection("Intro - Solo Banjo Riff", "");
        out.addSection("Verse 1", "");
        out.addSection("Hook / Chorus", "");
        out.addSection("Verse 2", "");
        out.addSection("Outro", "");
    }
    return out;
}

hem::ai::ReleaseTaskRequest buildAceReleaseRequest(hem::ui::EngineGlue& glue,
                                                   hem::ui::ParamBus&   bus,
                                                   std::vector<std::uint8_t> srcWav) {
    hem::ai::ReleaseTaskRequest req;
    req.tags               = glue.aceTags();
    req.bpm                = static_cast<double>(bus.get(hem::ui::ParamId::SessionBpm));
    req.durationSeconds    = static_cast<int>(std::lround(bus.get(hem::ui::ParamId::Ace_Duration)));
    req.inferenceSteps     = static_cast<int>(std::lround(bus.get(hem::ui::ParamId::Ace_InferenceSteps)));
    req.guidanceScale      = bus.get(hem::ui::ParamId::Ace_GuidanceScale);
    // With a riff attached the song is a "cover" of it: Audio Cover
    // Strength x Audio Influence is how closely it follows the riff.
    req.audioCoverStrength = std::clamp(bus.get(hem::ui::ParamId::Ace_AudioCoverStrength), 0.0f, 1.0f) *
                             std::clamp(bus.get(hem::ui::ParamId::Ace_AudioInfluence), 0.0f, 1.0f);
    req.taskType           = srcWav.empty() ? "text2music" : "cover";
    // The LYRIC SCRIPT EDITOR's text, as bracketed sections.
    req.lyrics = parseLyricScript(glue.aceLyrics());
    req.srcAudioWavBytes = std::move(srcWav);
    return req;
}

namespace {
// Track 1's riff as 16-bit WAV bytes (what LAUNCH sends when Audio
// Influence is up, and what SEND RIFF always sends).
std::vector<std::uint8_t> trackOneWav(hem::ui::EngineGlue& glue) {
    const std::vector<float> mono = glue.trackOneMono();
    if (mono.empty()) return {};
    WavBuffer wb;
    wb.sampleRate  = static_cast<int>(glue.timeline().sampleRate());
    wb.numChannels = 1;
    wb.channels    = {mono};
    return buildWavBytes(wb, WavFormat::Pcm16);
}
bool riffWanted(hem::ui::ParamBus& bus) {
    return bus.get(hem::ui::ParamId::Ace_AudioInfluence) > 0.0f;
}
} // namespace

std::string aceRequestSummary(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus) {
    const bool riff = riffWanted(bus) && !glue.trackOneMono().empty();
    const auto req = buildAceReleaseRequest(glue, bus, riff ? std::vector<std::uint8_t>{1} : std::vector<std::uint8_t>{});
    hem::ai::TagSet t = req.tags;
    t.applyHemVocalRules();
    char buf[256];
    std::snprintf(buf, sizeof buf, "task=%s bpm=%d duration=%ds steps=%d guidance=%.2f cover=%.3f | ",
                  req.taskType.c_str(), static_cast<int>(req.bpm + 0.5), req.durationSeconds,
                  req.inferenceSteps, static_cast<double>(req.guidanceScale),
                  static_cast<double>(req.audioCoverStrength));
    return buf + t.toTagsField();
}

std::string launchAceTask(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                          hem::ai::AceStepLocalBridge& bridge) {
    const bool launch    = bus.consume(hem::ui::ParamId::Ace_LaunchArrangementTask);
    const bool fromTrack = bus.consume(hem::ui::ParamId::AceStep_LaunchFromTrack);
    if (!launch && !fromTrack) return {};

    // SEND RIFF always attaches track 1's riff; LAUNCH does when Audio
    // Influence is above zero.
    std::vector<std::uint8_t> srcWav;
    if (fromTrack || riffWanted(bus)) srcWav = trackOneWav(glue);
    if (fromTrack && srcWav.empty())
        return "[ACE] Send Riff: no audio on track 1 to send.";
    hem::ai::ReleaseTaskRequest req = buildAceReleaseRequest(glue, bus, std::move(srcWav));
    if (fromTrack && req.audioCoverStrength <= 0.0f)
        req.audioCoverStrength = std::clamp(bus.get(hem::ui::ParamId::Ace_AudioCoverStrength), 0.0f, 1.0f);

    auto& jobs = glue.aceJobs();
    jobs.setServer(bridge.host(), bridge.port());
    std::string status;
    jobs.launch(std::move(req), status);
    return status;
}

std::string runAceStudio(hem::ui::EngineGlue& glue, hem::ui::ParamBus& bus,
                         const std::string& projectDir) {
    using hem::ai::AceJobs;
    auto& jobs = glue.aceJobs();
    jobs.setOutputDir(projectDir);
    std::string status = jobs.poll();
    auto& tl = glue.timeline();
    // Where each imported stem's track is now (it may have moved or gone).
    for (int row = 0; row < AceJobs::kStems; ++row) {
        auto& st = jobs.stem(row);
        if (st.importedId == 0) continue;
        st.importedTrack = -1;
        for (int t = 0; t < tl.numTracks(); ++t)
            if (tl.track(t).id() == st.importedId) st.importedTrack = t;
    }

    auto importStem = [&](int row) -> std::string {
        auto& st = jobs.stem(row);
        const int idx = tl.addTrack(AceJobs::stemName(row));
        if (idx < 0) return "[ACE] No room for another track.";
        if (!tl.importWav(idx, st.file, 0)) return "[ACE] Could not read " + st.file;
        st.importedTrack = idx;
        st.importedId    = tl.track(idx).id();
        // The row's fader becomes that track's fader.
        if (const int ch = tl.track(idx).channel(); ch < hem::ui::kMixerChannels)
            bus.set(hem::ui::mixerParam(ch, hem::ui::MixerField::Fader),
                    bus.get(static_cast<hem::ui::ParamId>(static_cast<int>(hem::ui::ParamId::Ace_Stem1_Fader) + row * 2)));
        return std::string("[ACE] Imported ") + AceJobs::stemName(row) + " to track " + std::to_string(idx + 1) + " at Bar 1.";
    };

    // Stems that were pulled for an IMPORT press land as soon as they arrive.
    for (int row = 0; row < AceJobs::kStems; ++row) {
        auto& st = jobs.stem(row);
        if (st.state == AceJobs::State::Ready && st.importWhenReady) {
            st.importWhenReady = false;
            status = importStem(row);
        }
    }

    // A row's IMPORT button.
    for (int row = 0; row < AceJobs::kStems; ++row) {
        const auto p = static_cast<hem::ui::ParamId>(static_cast<int>(hem::ui::ParamId::Ace_Stem1_Import) + row * 2);
        if (!bus.consume(p)) continue;
        auto& st = jobs.stem(row);
        if (st.state == AceJobs::State::Ready) status = importStem(row);
        else if (row == AceJobs::kMixRow)
            status = st.state == AceJobs::State::Working ? "[ACE] The song is still being made..."
                                                         : "[ACE] No song yet: press LAUNCH first.";
        else if (st.state == AceJobs::State::Working) status = "[ACE] Still pulling that stem...";
        else jobs.requestStem(row, status);
    }

    // IMPORT ALL: the song now, every stem as it is pulled.
    if (bus.consume(hem::ui::ParamId::Ace_ImportAllStems)) {
        if (jobs.stem(AceJobs::kMixRow).state != AceJobs::State::Ready) {
            status = "[ACE] No song yet: press LAUNCH first.";
        } else {
            // Anything already on the timeline stays as it is.
            int imported = 0, queued = 0;
            std::string s2;
            if (jobs.stem(AceJobs::kMixRow).importedTrack < 0) { importStem(AceJobs::kMixRow); ++imported; }
            for (int row = 0; row < AceJobs::kMixRow; ++row) {
                auto& st = jobs.stem(row);
                if (st.importedTrack >= 0 || st.state == AceJobs::State::Working) continue;
                if (st.state == AceJobs::State::Ready) { importStem(row); ++imported; }
                else if (jobs.requestStem(row, s2)) ++queued;
            }
            status = "[ACE] Import all: " + std::to_string(imported) + " imported now.";
            if (queued > 0) status += " Pulling " + std::to_string(queued) + " stems, one at a time; each lands when ready.";
        }
    }

    // Stem faders follow onto the imported tracks' channel faders.
    for (int row = 0; row < AceJobs::kStems; ++row) {
        const int t = jobs.stem(row).importedTrack;
        if (t < 0 || t >= tl.numTracks() || tl.track(t).channel() >= hem::ui::kMixerChannels) continue;
        const float v = bus.get(static_cast<hem::ui::ParamId>(static_cast<int>(hem::ui::ParamId::Ace_Stem1_Fader) + row * 2));
        bus.set(hem::ui::mixerParam(tl.track(t).channel(), hem::ui::MixerField::Fader), v);
    }
    return status;
}

} // namespace hem::project
