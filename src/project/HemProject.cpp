#include "project/HemProject.hpp"

#include <cmath>
#include <cstring>
#include <fstream>

namespace hem::project {

namespace {

void appendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>( v        & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >>  8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
}

void appendLe64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
}

std::uint64_t readLe64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    return v;
}

void appendFloat(std::vector<std::uint8_t>& out, float f) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    appendLe32(out, bits);
}

void appendString(std::vector<std::uint8_t>& out, const std::string& s) {
    appendLe32(out, static_cast<std::uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}

void appendBytes(std::vector<std::uint8_t>& out, const std::vector<std::uint8_t>& b) {
    appendLe32(out, static_cast<std::uint32_t>(b.size()));
    out.insert(out.end(), b.begin(), b.end());
}

std::uint32_t readLe32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0])
         | (static_cast<std::uint32_t>(p[1]) <<  8)
         | (static_cast<std::uint32_t>(p[2]) << 16)
         | (static_cast<std::uint32_t>(p[3]) << 24);
}

float readFloat(const std::uint8_t* p) {
    std::uint32_t bits = readLe32(p);
    float f = 0.0f;
    std::memcpy(&f, &bits, 4);
    return f;
}

bool readString(const std::vector<std::uint8_t>& bytes, std::size_t& off, std::string& out) {
    if (off + 4 > bytes.size()) return false;
    const std::uint32_t n = readLe32(bytes.data() + off);
    off += 4;
    if (off + n > bytes.size()) return false;
    out.assign(reinterpret_cast<const char*>(bytes.data() + off), n);
    off += n;
    return true;
}

bool readBytes(const std::vector<std::uint8_t>& bytes, std::size_t& off,
               std::vector<std::uint8_t>& out) {
    if (off + 4 > bytes.size()) return false;
    const std::uint32_t n = readLe32(bytes.data() + off);
    off += 4;
    if (off + n > bytes.size()) return false;
    out.assign(bytes.begin() + static_cast<std::ptrdiff_t>(off),
               bytes.begin() + static_cast<std::ptrdiff_t>(off + n));
    off += n;
    return true;
}

void emitChunk(std::vector<std::uint8_t>& out, const char tag[4],
               const std::vector<std::uint8_t>& payload) {
    out.push_back(static_cast<std::uint8_t>(tag[0]));
    out.push_back(static_cast<std::uint8_t>(tag[1]));
    out.push_back(static_cast<std::uint8_t>(tag[2]));
    out.push_back(static_cast<std::uint8_t>(tag[3]));
    appendLe32(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
}

} // namespace

std::vector<std::uint8_t> HemProject::toBytes() const {
    std::vector<std::uint8_t> out;
    appendLe32(out, kHemProjMagic);
    appendLe32(out, kHemProjVersion);
    appendLe32(out, static_cast<std::uint32_t>(std::lround(bpm * 1000.0)));

    for (const auto& t : tracks) {
        std::vector<std::uint8_t> p;
        appendString(p, t.name);
        appendLe32(p, static_cast<std::uint32_t>(t.channelCount));
        appendFloat(p, t.volumeDb);
        appendFloat(p, t.pan);
        p.push_back(t.muted ? 1u : 0u);
        p.push_back(t.solo  ? 1u : 0u);
        p.push_back(t.phaseInvert ? 1u : 0u);
        emitChunk(out, "TRCK", p);
    }

    for (const auto& m : midiClips) {
        std::vector<std::uint8_t> p;
        appendString(p, m.name);
        appendLe32(p, static_cast<std::uint32_t>(m.trackIndex));
        appendBytes(p, m.smfBytes);
        emitChunk(out, "MIDI", p);
    }

    for (const auto& c : audioClips) {
        std::vector<std::uint8_t> p;
        appendLe32  (p, static_cast<std::uint32_t>(c.trackIndex));
        appendString(p, c.name);
        appendString(p, c.wavPath);
        appendLe64  (p, static_cast<std::uint64_t>(c.timelineStartSamples));
        appendLe64  (p, static_cast<std::uint64_t>(c.lengthSamples));
        appendLe64  (p, static_cast<std::uint64_t>(c.sourceOffsetSamples));
        appendFloat (p, c.gainLinear);
        appendFloat (p, c.fadeInSamples);
        appendFloat (p, c.fadeOutSamples);
        p.push_back(c.looped ? 1u : 0u);
        emitChunk(out, "CLIP", p);
    }

    for (const auto& s : sfzInstruments) {
        std::vector<std::uint8_t> p;
        appendString(p, s.name);
        appendString(p, s.sfzPath);
        emitChunk(out, "SFZI", p);
    }

    for (const auto& l : forgeLayers) {
        std::vector<std::uint8_t> p;
        appendLe32(p, static_cast<std::uint32_t>(l.slot));
        appendString(p, l.name);
        appendString(p, l.wavPath);
        emitChunk(out, "FRGL", p);
    }

    // "VST4" = the full slot (where it sits and which file it came from);
    // older files hold "VST3" chunks, still read below.
    for (const auto& v : vst3Slots) {
        std::vector<std::uint8_t> p;
        appendString(p, v.pluginId);
        appendString(p, v.modulePath);
        appendLe32(p, static_cast<std::uint32_t>(v.channel));
        appendLe32(p, static_cast<std::uint32_t>(v.slot));
        p.push_back(v.bypassed ? 1u : 0u);
        appendFloat(p, v.wetMix);
        appendBytes(p, v.state);
        emitChunk(out, "VST4", p);
    }

    if (!params.empty()) {
        std::vector<std::uint8_t> p;
        appendLe32(p, static_cast<std::uint32_t>(params.size()));
        for (const auto& [id, v] : params) {
            appendLe32(p, static_cast<std::uint32_t>(id));
            appendFloat(p, v);
        }
        emitChunk(out, "PARM", p);
    }
    if (hasAceLyrics) {
        std::vector<std::uint8_t> p;
        appendString(p, aceLyrics);
        emitChunk(out, "LYRC", p);
    }
    return out;
}

bool HemProject::writeToFile(const std::string& path) const {
    const auto b = toBytes();
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(b.data()),
            static_cast<std::streamsize>(b.size()));
    return static_cast<bool>(f);
}

HemProject HemProject::fromBytes(const std::vector<std::uint8_t>& bytes, bool* ok) {
    HemProject p{};
    if (ok) *ok = false;
    if (bytes.size() < 12) return p;
    const std::uint32_t magic   = readLe32(bytes.data() + 0);
    const std::uint32_t version = readLe32(bytes.data() + 4);
    const std::uint32_t bpmQ    = readLe32(bytes.data() + 8);
    if (magic != kHemProjMagic || version == 0) return p;
    p.bpm = static_cast<double>(bpmQ) / 1000.0;

    std::size_t off = 12;
    while (off + 8 <= bytes.size()) {
        char tag[4] = {
            static_cast<char>(bytes[off + 0]),
            static_cast<char>(bytes[off + 1]),
            static_cast<char>(bytes[off + 2]),
            static_cast<char>(bytes[off + 3])
        };
        const std::uint32_t size = readLe32(bytes.data() + off + 4);
        off += 8;
        if (off + size > bytes.size()) return HemProject{};

        const std::size_t payloadEnd = off + size;

        if (std::memcmp(tag, "TRCK", 4) == 0) {
            TrackEntry t{};
            if (!readString(bytes, off, t.name)) return HemProject{};
            if (off + 4 > payloadEnd) return HemProject{};
            t.channelCount = static_cast<int>(readLe32(bytes.data() + off)); off += 4;
            if (off + 4 > payloadEnd) return HemProject{};
            t.volumeDb = readFloat(bytes.data() + off); off += 4;
            if (off + 4 > payloadEnd) return HemProject{};
            t.pan = readFloat(bytes.data() + off); off += 4;
            if (off + 3 > payloadEnd) return HemProject{};
            t.muted       = bytes[off++] != 0;
            t.solo        = bytes[off++] != 0;
            t.phaseInvert = bytes[off++] != 0;
            p.tracks.push_back(std::move(t));
        } else if (std::memcmp(tag, "MIDI", 4) == 0) {
            MidiClipEntry m{};
            if (!readString(bytes, off, m.name)) return HemProject{};
            if (off + 4 > payloadEnd) return HemProject{};
            m.trackIndex = static_cast<std::int32_t>(readLe32(bytes.data() + off)); off += 4;
            if (!readBytes(bytes, off, m.smfBytes)) return HemProject{};
            p.midiClips.push_back(std::move(m));
        } else if (std::memcmp(tag, "CLIP", 4) == 0) {
            AudioClipEntry c{};
            if (off + 4 > payloadEnd) return HemProject{};
            c.trackIndex = static_cast<std::int32_t>(readLe32(bytes.data() + off)); off += 4;
            if (!readString(bytes, off, c.name)) return HemProject{};
            if (!readString(bytes, off, c.wavPath)) return HemProject{};
            if (off + 24 > payloadEnd) return HemProject{};
            c.timelineStartSamples = static_cast<std::int64_t>(readLe64(bytes.data() + off)); off += 8;
            c.lengthSamples        = static_cast<std::int64_t>(readLe64(bytes.data() + off)); off += 8;
            c.sourceOffsetSamples  = static_cast<std::int64_t>(readLe64(bytes.data() + off)); off += 8;
            if (off + 12 > payloadEnd) return HemProject{};
            c.gainLinear     = readFloat(bytes.data() + off); off += 4;
            c.fadeInSamples  = readFloat(bytes.data() + off); off += 4;
            c.fadeOutSamples = readFloat(bytes.data() + off); off += 4;
            if (off + 1 > payloadEnd) return HemProject{};
            c.looped = bytes[off++] != 0;
            p.audioClips.push_back(std::move(c));
        } else if (std::memcmp(tag, "SFZI", 4) == 0) {
            SfzInstrumentEntry s{};
            if (!readString(bytes, off, s.name)) return HemProject{};
            if (!readString(bytes, off, s.sfzPath)) return HemProject{};
            p.sfzInstruments.push_back(std::move(s));
        } else if (std::memcmp(tag, "FRGL", 4) == 0) {
            ForgeLayerEntry l{};
            if (off + 4 > payloadEnd) return HemProject{};
            l.slot = static_cast<std::int32_t>(readLe32(bytes.data() + off)); off += 4;
            if (!readString(bytes, off, l.name)) return HemProject{};
            if (!readString(bytes, off, l.wavPath)) return HemProject{};
            p.forgeLayers.push_back(std::move(l));
        } else if (std::memcmp(tag, "VST3", 4) == 0) {
            Vst3SlotEntry v{};
            if (!readString(bytes, off, v.pluginId)) return HemProject{};
            if (off + 1 > payloadEnd) return HemProject{};
            v.bypassed = bytes[off++] != 0;
            if (off + 4 > payloadEnd) return HemProject{};
            v.wetMix = readFloat(bytes.data() + off); off += 4;
            if (!readBytes(bytes, off, v.state)) return HemProject{};
            p.vst3Slots.push_back(std::move(v));
        } else if (std::memcmp(tag, "VST4", 4) == 0) {
            Vst3SlotEntry v{};
            if (!readString(bytes, off, v.pluginId)) return HemProject{};
            if (!readString(bytes, off, v.modulePath)) return HemProject{};
            if (off + 9 > payloadEnd) return HemProject{};
            v.channel = static_cast<std::int32_t>(readLe32(bytes.data() + off)); off += 4;
            v.slot    = static_cast<std::int32_t>(readLe32(bytes.data() + off)); off += 4;
            v.bypassed = bytes[off++] != 0;
            if (off + 4 > payloadEnd) return HemProject{};
            v.wetMix = readFloat(bytes.data() + off); off += 4;
            if (!readBytes(bytes, off, v.state)) return HemProject{};
            p.vst3Slots.push_back(std::move(v));
        } else if (std::memcmp(tag, "PARM", 4) == 0) {
            if (off + 4 > payloadEnd) return HemProject{};
            const std::uint32_t n = readLe32(bytes.data() + off); off += 4;
            if (static_cast<std::size_t>(n) * 8u > payloadEnd - off) return HemProject{};
            for (std::uint32_t i = 0; i < n; ++i) {
                const auto id = static_cast<std::int32_t>(readLe32(bytes.data() + off)); off += 4;
                const float v = readFloat(bytes.data() + off); off += 4;
                p.params.push_back({id, v});
            }
        } else if (std::memcmp(tag, "LYRC", 4) == 0) {
            if (!readString(bytes, off, p.aceLyrics)) return HemProject{};
            p.hasAceLyrics = true;
        } else {
            // Unknown tag -- skip.
            off = payloadEnd;
        }

        if (off != payloadEnd) return HemProject{}; // malformed payload
    }

    if (ok) *ok = true;
    return p;
}

HemProject HemProject::loadFromFile(const std::string& path, bool* ok) {
    if (ok) *ok = false;
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                                     std::istreambuf_iterator<char>());
    return fromBytes(bytes, ok);
}

} // namespace hem::project
