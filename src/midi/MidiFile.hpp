#pragma once

#include "midi/MidiNote.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace hem::midi {

// Minimal Type-0 Standard MIDI File writer. All notes land on channel 0
// of the single track. Tempo meta event at the start sets BPM.
class MidiFile {
public:
    MidiFile() = default;

    void setBpm(double bpm) noexcept { bpm_ = (bpm > 0.0) ? bpm : 120.0; }
    double bpm() const noexcept      { return bpm_; }

    void setTicksPerQuarter(std::int16_t tpq) noexcept {
        ticksPerQuarter_ = (tpq > 0) ? tpq : kTicksPerQuarter;
    }
    std::int16_t ticksPerQuarter() const noexcept { return ticksPerQuarter_; }

    void addNote(const Note& n) { notes_.push_back(n); }
    const std::vector<Note>& notes() const noexcept { return notes_; }
    void clear() noexcept { notes_.clear(); }

    // Build the SMF bytes and write them to `path`. Returns true on success.
    bool writeToFile(const std::string& path) const;

    // Build the SMF bytes without writing (useful for tests).
    std::vector<std::uint8_t> buildBytes() const;

    // Read a Standard MIDI File (format 0 or 1, any track count, running
    // status, any ticks-per-quarter -- rescaled to kTicksPerQuarter). Every
    // note on every channel is returned; the first tempo found sets bpm().
    // Returns false (and leaves the notes empty) if the bytes are not a
    // MIDI file.
    bool parseBytes(const std::vector<std::uint8_t>& bytes);
    bool readFromFile(const std::string& path);

private:
    double       bpm_             = 120.0;
    std::int16_t ticksPerQuarter_ = kTicksPerQuarter;
    std::vector<Note> notes_{};
};

} // namespace hem::midi
