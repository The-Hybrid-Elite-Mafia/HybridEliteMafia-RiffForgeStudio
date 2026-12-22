#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace hem::project {

// Binary .hemproj container. Chunked little-endian format.
//
// Header: 4-byte magic "HEMP", 4-byte LE version, 4-byte LE session BPM*1000.
// Then zero or more chunks:
//   4-byte tag, 4-byte LE payload size, <size> bytes.
// Tags: "TRCK" (track strip), "MIDI" (midi clip), "SFZI" (sfz instrument
// path), "VST3" (opaque VST3 state blob), "MIXR" (mixer routing), "FRGL"
// (one 1-Note Forger layer).
// Reader skips unknown tags for forward compatibility.

inline constexpr std::uint32_t kHemProjMagic   = 0x504D4548u; // 'HEMP' little-endian
inline constexpr std::uint32_t kHemProjVersion = 1;

struct TrackEntry {
    std::string name;
    int         channelCount = 2;
    float       volumeDb     = 0.0f;
    float       pan          = 0.0f;
    bool        muted        = false;
    bool        solo         = false;
    bool        phaseInvert  = false;
};

struct MidiClipEntry {
    std::string      name;
    std::int32_t     trackIndex = 0;
    std::vector<std::uint8_t> smfBytes;  // full SMF file as bytes
};

struct Vst3SlotEntry {
    std::string      pluginId;   // Steinberg uid string, e.g. "HEM.HushMoney"
    std::string      modulePath; // the .vst3 file or bundle it was loaded from
    std::int32_t     channel = 0;    // mixer channel 0..31 (-1 = master rack)
    std::int32_t     slot    = 0;    // insert slot 0..5
    bool             bypassed = false;
    float            wetMix   = 1.0f;
    std::vector<std::uint8_t> state;     // opaque binary blob the plugin supplies
};

struct SfzInstrumentEntry {
    std::string      name;
    std::string      sfzPath;
};

// One loaded 1-Note Forger layer. Its sound is a WAV beside the clips' WAVs;
// the forger's knobs travel with the other control settings ("PARM").
struct ForgeLayerEntry {
    std::int32_t     slot = 0;   // LAYER button 0..3
    std::string      name;       // what the button shows
    std::string      wavPath;    // absolute or relative to .hemproj file
};

struct AudioClipEntry {
    std::int32_t     trackIndex          = 0;
    std::string      name;
    std::string      wavPath;             // absolute or relative to .hemproj file
    std::int64_t     timelineStartSamples= 0;
    std::int64_t     lengthSamples       = 0;
    std::int64_t     sourceOffsetSamples = 0;
    float            gainLinear          = 1.0f;
    float            fadeInSamples       = 0.0f;
    float            fadeOutSamples      = 0.0f;
    bool             looped              = false;
};

struct HemProject {
    double bpm = 120.0;

    std::vector<TrackEntry>         tracks;
    std::vector<MidiClipEntry>      midiClips;
    std::vector<AudioClipEntry>     audioClips;
    std::vector<SfzInstrumentEntry> sfzInstruments;
    std::vector<Vst3SlotEntry>      vst3Slots;
    std::vector<ForgeLayerEntry>    forgeLayers;   // older files have none
    // "PARM": every saved control setting (mixer, beat pads, knobs) as
    // (parameter id, value) pairs. Older files have none.
    std::vector<std::pair<std::int32_t, float>> params;
    // "LYRC": the ACE-Step lyric script as typed. Older files have none.
    std::string aceLyrics;
    bool        hasAceLyrics = false;

    // Serialize to raw bytes.
    std::vector<std::uint8_t> toBytes() const;

    // Write to file. Returns true on success.
    bool writeToFile(const std::string& path) const;

    // Load from file / bytes.
    static HemProject fromBytes(const std::vector<std::uint8_t>& bytes, bool* ok = nullptr);
    static HemProject loadFromFile(const std::string& path, bool* ok = nullptr);
};

} // namespace hem::project
