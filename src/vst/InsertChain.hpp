#pragma once

// The 6 insert slots of one mixer channel (or of the master / a bus).
//
// Audio flows through slot 1, then slot 2, ... then slot 6. Empty slots and
// bypassed slots cost nothing: an empty chain, or one where every plugin is
// bypassed, hands back exactly the samples it was given.
//
// Which thread may call what:
//   * AUDIO thread: process() and latencySamples() only. No memory
//     allocation, no locks.
//   * UI thread: everything else. You may load, remove, reorder and bypass
//     plugins while the audio thread is in the middle of process(); the
//     audio thread keeps using the line-up it started the block with and
//     picks up the new one on its next block.
//
// Removed plugins are never destroyed on the audio thread, and never while
// the audio thread could still be using them: they are parked and destroyed
// by a later UI-thread call (any edit, idle(), or the chain's destructor)
// once the audio thread has moved on. Call idle() once per UI frame.

#include "core/SnapshotCell.hpp"
#include "vst/Vst3Plugin.hpp"

#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace hem::vst {

class InsertChain {
public:
    static constexpr int kSlotCount = 6;

    InsertChain();
    ~InsertChain();
    InsertChain(const InsertChain&)            = delete;
    InsertChain& operator=(const InsertChain&) = delete;

    // ---- UI thread ---------------------------------------------------------

    // Sample rate / block size for every plugin in the chain, now and for
    // plugins loaded later. Returns false (with the reason) if a plugin
    // refuses the new settings; that plugin then passes audio through.
    bool setProcessSetup(const ProcessSetup& setup, std::string& error);
    ProcessSetup processSetup() const noexcept { return setup_; }

    // Load a plugin from disk into `slot` (0..5), replacing what was there.
    // On failure the slot is left as it was and `error` says why.
    bool load(int slot, const std::filesystem::path& modulePath, const std::string& classUid,
              std::string& error);
    // Put an already-created plugin into `slot`, replacing what was there.
    bool insert(int slot, std::unique_ptr<Vst3Plugin> plugin);
    // Empty a slot. The plugin (and its editor window) is destroyed on the
    // UI thread as soon as the audio thread is done with it.
    void remove(int slot);
    void clear();
    // Drag-reorder: take the plugin out of `from` and drop it at `to`; the
    // slots in between shift by one to make room.
    bool move(int from, int to);

    // Take all the plugins out of the rack, alive and with their settings,
    // or put such a set back (replacing what is there). Editors close.
    using Rack = std::array<std::shared_ptr<Vst3Plugin>, kSlotCount>;
    Rack take();
    void put(const Rack& rack);

    // Something in a copied rack that is not as it was in the original.
    struct CopyProblem {
        int         slot = 0;           // 0..5
        std::string plugin;             // the plugin's name
        std::string reason;
        bool        missing = false;    // true: not in the copy at all
    };
    // Fill this rack with new copies of `other`'s plugins: same slots,
    // settings, bypass and wet/dry. `other` keeps its own plugins (one
    // plugin cannot be run from two threads). A bypassed plugin without
    // latency does nothing to the sound and is left out.
    std::vector<CopyProblem> copyPluginsFrom(const InsertChain& other);

    // The plugin in a slot (parameters, editor, state...), or null if empty.
    Vst3Plugin*       plugin(int slot) noexcept;
    const Vst3Plugin* plugin(int slot) const noexcept;
    bool occupied(int slot) const noexcept { return plugin(slot) != nullptr; }
    int  occupiedCount() const noexcept;

    // Per-slot bypass and wet/dry (0 = dry, 1 = plugin). No effect on an
    // empty slot.
    void  setBypassed(int slot, bool on) noexcept;
    bool  bypassed(int slot) const noexcept;
    void  setWetMix(int slot, float mix01) noexcept;
    float wetMix(int slot) const noexcept;

    // Total delay of the chain in samples, for delay compensation. Safe from
    // any thread; the audio thread reads the line-up it is about to play.
    int latencySamples() const noexcept;

    // Once per UI frame: runs each plugin's idle() and destroys removed
    // plugins the audio thread has let go of.
    void idle();
    // Removed plugins still waiting for the audio thread to let go.
    std::size_t pendingRemovals() const noexcept;

    // ---- AUDIO thread ------------------------------------------------------

    // Run the chain over one stereo block, in place. `events` (optional) are
    // sample-accurate MIDI events, delivered to every plugin in the chain
    // that accepts MIDI.
    void process(float* left, float* right, int frames, const TransportInfo& transport,
                 const MidiEvent* events = nullptr, int numEvents = 0) noexcept;

private:
    // One immutable line-up. The audio thread pins the current one for the
    // length of a block; the shared_ptrs keep its plugins alive until the
    // line-up itself is retired and freed -- which SnapshotCell only ever
    // does on the UI thread.
    struct Lineup {
        std::array<std::shared_ptr<Vst3Plugin>, kSlotCount> slots;
        std::array<Vst3Plugin*, kSlotCount>                 order{};   // non-empty slots, packed
        int                                                 count = 0;
    };

    void publish();
    void collect();

    ProcessSetup                                        setup_;
    std::array<std::shared_ptr<Vst3Plugin>, kSlotCount> slots_;
    SnapshotCell<Lineup>                                lineup_;
};

} // namespace hem::vst
