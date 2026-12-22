#include "vst/InsertChain.hpp"

#include <algorithm>
#include <utility>

namespace hem::vst {

namespace {
bool validSlot(int slot) noexcept { return slot >= 0 && slot < InsertChain::kSlotCount; }
} // namespace

InsertChain::InsertChain() = default;

// The audio thread must have stopped calling process() on this chain before
// it is destroyed (the mixer removes the channel from its own audio line-up
// first). Every plugin still in the chain is destroyed here, on the UI thread.
InsertChain::~InsertChain() = default;

void InsertChain::publish() {
    auto next = std::make_unique<Lineup>();
    next->slots = slots_;
    for (const auto& p : slots_)
        if (p) next->order[static_cast<std::size_t>(next->count++)] = p.get();
    // The previous line-up is retired inside publish() and freed there (UI
    // thread) once the audio thread no longer has it pinned; that is the
    // moment a removed plugin is actually destroyed.
    lineup_.publish(std::move(next));
}

void InsertChain::collect() {
    // Line-ups that were still pinned by the audio thread when they were
    // replaced are freed here (UI thread) once it has moved on -- and with
    // them the plugins that were removed.
    lineup_.collect();
}

bool InsertChain::setProcessSetup(const ProcessSetup& setup, std::string& error) {
    error.clear();
    setup_ = setup;
    bool ok = true;
    for (auto& p : slots_) {
        if (!p) continue;
        std::string one;
        if (!p->reconfigure(setup, one)) {
            ok = false;
            if (!error.empty()) error += "; ";
            error += one;
        }
    }
    return ok;
}

bool InsertChain::load(int slot, const std::filesystem::path& modulePath,
                       const std::string& classUid, std::string& error) {
    if (!validSlot(slot)) {
        error = "insert slot must be 1 to 6";
        return false;
    }
    auto plugin = Vst3Plugin::create(modulePath, classUid, setup_, error);
    if (!plugin) return false;
    return insert(slot, std::move(plugin));
}

bool InsertChain::insert(int slot, std::unique_ptr<Vst3Plugin> plugin) {
    if (!validSlot(slot) || !plugin) return false;
    slots_[static_cast<std::size_t>(slot)] = std::shared_ptr<Vst3Plugin>(std::move(plugin));
    publish();
    return true;
}

void InsertChain::remove(int slot) {
    if (!validSlot(slot) || !slots_[static_cast<std::size_t>(slot)]) return;
    // Close the editor now: the window must not outlive the user's intent
    // even if the audio thread holds the plugin for one more block.
    slots_[static_cast<std::size_t>(slot)]->closeEditor();
    slots_[static_cast<std::size_t>(slot)].reset();
    publish();
}

void InsertChain::clear() {
    bool any = false;
    for (auto& p : slots_) {
        if (!p) continue;
        p->closeEditor();
        p.reset();
        any = true;
    }
    if (any) publish();
}

InsertChain::Rack InsertChain::take() {
    Rack r = slots_;
    clear();
    return r;
}

void InsertChain::put(const Rack& rack) {
    clear();
    slots_ = rack;
    publish();
}

bool InsertChain::move(int from, int to) {
    if (!validSlot(from) || !validSlot(to)) return false;
    if (from == to) return true;
    const auto first = slots_.begin();
    if (from < to) std::rotate(first + from, first + from + 1, first + to + 1);
    else           std::rotate(first + to, first + from, first + from + 1);
    publish();
    return true;
}

std::vector<InsertChain::CopyProblem> InsertChain::copyPluginsFrom(const InsertChain& other) {
    std::vector<CopyProblem> problems;
    clear();
    for (int slot = 0; slot < kSlotCount; ++slot) {
        const Vst3Plugin* from = other.plugin(slot);
        if (from == nullptr || (from->bypassed() && from->latencySamples() == 0)) continue;
        std::string error;
        auto copy = Vst3Plugin::create(from->modulePath(), from->classUid(), setup_, error);
        if (!copy) {
            problems.push_back({slot, from->name(), error, true});
            continue;
        }
        if (!copy->restoreState(from->saveState(), error))
            problems.push_back({slot, from->name(), error, false});
        copy->setBypassed(from->bypassed());
        copy->setWetMix(from->wetMix());
        copy->idle();   // carry out a restart the settings asked for (new latency)
        insert(slot, std::move(copy));
    }
    return problems;
}

Vst3Plugin* InsertChain::plugin(int slot) noexcept {
    return validSlot(slot) ? slots_[static_cast<std::size_t>(slot)].get() : nullptr;
}

const Vst3Plugin* InsertChain::plugin(int slot) const noexcept {
    return validSlot(slot) ? slots_[static_cast<std::size_t>(slot)].get() : nullptr;
}

int InsertChain::occupiedCount() const noexcept {
    return static_cast<int>(std::count_if(slots_.begin(), slots_.end(),
                                          [](const auto& p) { return p != nullptr; }));
}

void InsertChain::setBypassed(int slot, bool on) noexcept {
    if (Vst3Plugin* p = plugin(slot)) p->setBypassed(on);
}

bool InsertChain::bypassed(int slot) const noexcept {
    const Vst3Plugin* p = plugin(slot);
    return p != nullptr && p->bypassed();
}

void InsertChain::setWetMix(int slot, float mix01) noexcept {
    if (Vst3Plugin* p = plugin(slot)) p->setWetMix(mix01);
}

float InsertChain::wetMix(int slot) const noexcept {
    const Vst3Plugin* p = plugin(slot);
    return p != nullptr ? p->wetMix() : 1.0f;
}

int InsertChain::latencySamples() const noexcept {
    const auto pinned = lineup_.pin();
    int total = 0;
    for (int i = 0; i < pinned->count; ++i)
        total += pinned->order[static_cast<std::size_t>(i)]->latencySamples();
    return total;
}

void InsertChain::idle() {
    for (auto& p : slots_)
        if (p) p->idle();
    collect();
}

std::size_t InsertChain::pendingRemovals() const noexcept { return lineup_.retiredCount(); }

void InsertChain::process(float* left, float* right, int frames,
                          const TransportInfo& transport, const MidiEvent* events,
                          int numEvents) noexcept {
    if (frames <= 0 || left == nullptr || right == nullptr) return;
    const auto pinned = lineup_.pin();   // lock-free; released at end of block
    const Lineup& lineup = *pinned;
    for (int i = 0; i < lineup.count; ++i)
        lineup.order[static_cast<std::size_t>(i)]->process(left, right, left, right, frames,
                                                           transport, events, numEvents);
}

} // namespace hem::vst
