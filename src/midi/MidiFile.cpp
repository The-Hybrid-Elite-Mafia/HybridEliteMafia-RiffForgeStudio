#include "midi/MidiFile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace hem::midi {

namespace {

void writeBe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >>  8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>( v        & 0xFF));
}

void writeBe16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>( v       & 0xFF));
}

void writeVarLen(std::vector<std::uint8_t>& out, std::uint32_t v) {
    std::uint8_t bytes[5];
    int n = 0;
    bytes[n++] = static_cast<std::uint8_t>(v & 0x7F);
    while ((v >>= 7) != 0) bytes[n++] = static_cast<std::uint8_t>((v & 0x7F) | 0x80);
    for (int i = n - 1; i >= 0; --i) out.push_back(bytes[i]);
}

struct TrackEvent {
    std::uint32_t tick = 0;
    std::vector<std::uint8_t> bytes;
    int priority = 0; // lower priority goes first when ticks tie (tempo before notes)
};

} // namespace

std::vector<std::uint8_t> MidiFile::buildBytes() const {
    std::vector<std::uint8_t> out;

    // ---- Header chunk ----
    out.insert(out.end(), {'M','T','h','d'});
    writeBe32(out, 6);
    writeBe16(out, 0);                       // format 0
    writeBe16(out, 1);                       // 1 track
    writeBe16(out, static_cast<std::uint16_t>(ticksPerQuarter_));

    // ---- Collect events ----
    std::vector<TrackEvent> events;
    // Tempo meta: FF 51 03 tt tt tt
    {
        const std::uint32_t microPerQuarter =
            static_cast<std::uint32_t>(60000000.0 / bpm_);
        TrackEvent ev{};
        ev.tick = 0;
        ev.bytes = {0xFF, 0x51, 0x03,
                    static_cast<std::uint8_t>((microPerQuarter >> 16) & 0xFF),
                    static_cast<std::uint8_t>((microPerQuarter >>  8) & 0xFF),
                    static_cast<std::uint8_t>( microPerQuarter        & 0xFF)};
        ev.priority = -1;
        events.push_back(ev);
    }

    for (const Note& n : notes_) {
        const std::uint32_t t0 = static_cast<std::uint32_t>(std::max(0, n.startTick));
        const std::uint32_t t1 = t0 + static_cast<std::uint32_t>(std::max(1, n.lengthTicks));
        TrackEvent on{};
        on.tick = t0;
        on.bytes = {static_cast<std::uint8_t>(0x90 | (n.channel & 0x0F)),
                    static_cast<std::uint8_t>(n.pitch & 0x7F),
                    static_cast<std::uint8_t>(n.velocity & 0x7F)};
        events.push_back(on);

        TrackEvent off{};
        off.tick = t1;
        off.bytes = {static_cast<std::uint8_t>(0x80 | (n.channel & 0x0F)),
                     static_cast<std::uint8_t>(n.pitch & 0x7F),
                     0};
        events.push_back(off);
    }

    std::stable_sort(events.begin(), events.end(),
                     [](const TrackEvent& a, const TrackEvent& b) {
                         if (a.tick != b.tick) return a.tick < b.tick;
                         return a.priority < b.priority;
                     });

    // ---- Track chunk ----
    std::vector<std::uint8_t> track;
    std::uint32_t prevTick = 0;
    for (const auto& ev : events) {
        writeVarLen(track, ev.tick - prevTick);
        track.insert(track.end(), ev.bytes.begin(), ev.bytes.end());
        prevTick = ev.tick;
    }
    // End of Track meta event (FF 2F 00).
    writeVarLen(track, 0);
    track.push_back(0xFF); track.push_back(0x2F); track.push_back(0x00);

    out.insert(out.end(), {'M','T','r','k'});
    writeBe32(out, static_cast<std::uint32_t>(track.size()));
    out.insert(out.end(), track.begin(), track.end());
    return out;
}

bool MidiFile::writeToFile(const std::string& path) const {
    const auto bytes = buildBytes();
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const auto written = std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    return written == bytes.size();
}

bool MidiFile::parseBytes(const std::vector<std::uint8_t>& b) {
    notes_.clear();
    std::size_t p = 0;
    auto need = [&](std::size_t n) { return p + n <= b.size(); };
    auto be32 = [&](std::size_t at) {
        return (static_cast<std::uint32_t>(b[at]) << 24) | (static_cast<std::uint32_t>(b[at + 1]) << 16) |
               (static_cast<std::uint32_t>(b[at + 2]) << 8) | static_cast<std::uint32_t>(b[at + 3]);
    };
    if (!need(14) || b[0] != 'M' || b[1] != 'T' || b[2] != 'h' || b[3] != 'd') return false;
    const std::uint32_t hlen = be32(4);
    const int ntracks = (b[10] << 8) | b[11];
    const int division = (b[12] << 8) | b[13];
    if (division <= 0 || (division & 0x8000)) return false;   // SMPTE timing not supported
    const double scale = static_cast<double>(kTicksPerQuarter) / static_cast<double>(division);
    p = 8 + hlen;
    bool tempoSet = false;
    for (int t = 0; t < ntracks && need(8); ++t) {
        const bool isTrk = b[p] == 'M' && b[p + 1] == 'T' && b[p + 2] == 'r' && b[p + 3] == 'k';
        const std::uint32_t len = be32(p + 4);
        p += 8;
        const std::size_t end = std::min(b.size(), p + len);
        if (!isTrk) { p = end; continue; }
        std::uint32_t tick = 0;
        std::uint8_t status = 0;
        // Open notes per (channel, pitch): start tick and velocity.
        std::vector<std::int64_t> openStart(16 * 128, -1);
        std::vector<std::uint8_t> openVel(16 * 128, 0);
        while (p < end) {
            std::uint32_t delta = 0;
            for (int k = 0; k < 4 && p < end; ++k) {
                const std::uint8_t c = b[p++];
                delta = (delta << 7) | (c & 0x7F);
                if (!(c & 0x80)) break;
            }
            tick += delta;
            if (p >= end) break;
            std::uint8_t c = b[p];
            if (c & 0x80) { status = c; ++p; }
            if (status == 0xFF) {                         // meta
                if (p + 1 >= end) break;
                const std::uint8_t type = b[p++];
                std::uint32_t mlen = 0;
                for (int k = 0; k < 4 && p < end; ++k) {
                    const std::uint8_t d = b[p++];
                    mlen = (mlen << 7) | (d & 0x7F);
                    if (!(d & 0x80)) break;
                }
                if (type == 0x51 && mlen == 3 && p + 3 <= end && !tempoSet) {
                    const std::uint32_t us = (static_cast<std::uint32_t>(b[p]) << 16) |
                                             (static_cast<std::uint32_t>(b[p + 1]) << 8) | b[p + 2];
                    if (us > 0) { bpm_ = 60000000.0 / static_cast<double>(us); tempoSet = true; }
                }
                p += mlen;
                status = 0;
                continue;
            }
            if (status == 0xF0 || status == 0xF7) {      // sysex
                std::uint32_t slen = 0;
                for (int k = 0; k < 4 && p < end; ++k) {
                    const std::uint8_t d = b[p++];
                    slen = (slen << 7) | (d & 0x7F);
                    if (!(d & 0x80)) break;
                }
                p += slen;
                status = 0;
                continue;
            }
            const std::uint8_t hi = status & 0xF0, ch = status & 0x0F;
            const int dataBytes = (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
            if (hi < 0x80 || p + static_cast<std::size_t>(dataBytes) > end) break;
            const std::uint8_t d1 = b[p], d2 = dataBytes == 2 ? b[p + 1] : 0;
            p += static_cast<std::size_t>(dataBytes);
            const std::size_t key = static_cast<std::size_t>(ch) * 128 + (d1 & 0x7F);
            const bool on  = hi == 0x90 && d2 > 0;
            const bool off = hi == 0x80 || (hi == 0x90 && d2 == 0);
            if ((on || off) && openStart[key] >= 0) {
                Note n;
                n.startTick   = static_cast<std::int32_t>(std::lround(static_cast<double>(openStart[key]) * scale));
                n.lengthTicks = std::max<std::int32_t>(1, static_cast<std::int32_t>(
                    std::lround(static_cast<double>(static_cast<std::int64_t>(tick) - openStart[key]) * scale)));
                n.pitch = d1 & 0x7F; n.velocity = openVel[key]; n.channel = ch;
                notes_.push_back(n);
                openStart[key] = -1;
            }
            if (on) { openStart[key] = tick; openVel[key] = d2; }
        }
        p = end;
    }
    std::stable_sort(notes_.begin(), notes_.end(),
                     [](const Note& a, const Note& c) { return a.startTick < c.startTick; });
    return true;
}

bool MidiFile::readFromFile(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<std::uint8_t> bytes;
    std::uint8_t buf[4096];
    std::size_t got;
    while ((got = std::fread(buf, 1, sizeof buf, f)) > 0) bytes.insert(bytes.end(), buf, buf + got);
    std::fclose(f);
    return parseBytes(bytes);
}

} // namespace hem::midi
