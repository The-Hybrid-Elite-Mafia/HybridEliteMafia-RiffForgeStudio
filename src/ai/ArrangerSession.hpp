#pragma once

#include "ai/ArrangerEdit.hpp"
#include "ai/OllamaClient.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace hem::ai {

// The AI Arranger's conversation and its Keep / Discard workflow.
//
// UI thread owns it. ask() hands the request to a worker thread (the
// model can take many seconds); poll() each frame collects the answer.
// A good answer becomes a PROPOSAL: the caller puts proposal() into the
// project so the producer can hear it, then presses KEEP (it stays) or
// DISCARD (discard() gives back exactly what was there before). Nothing
// here touches the engine or the audio thread itself.
class ArrangerSession {
public:
    enum class Phase { Idle, Thinking, Previewing };

    struct Event {
        enum class Kind { None, Proposal, Error, NoChange } kind = Kind::None;
        std::string message;      // plain words for the status line
    };

    ArrangerSession();
    ~ArrangerSession();
    ArrangerSession(const ArrangerSession&)            = delete;
    ArrangerSession& operator=(const ArrangerSession&) = delete;

    // ---- Server and model -------------------------------------------------
    bool setServer(const std::string& host, int port);   // this computer only
    const std::string& host() const noexcept { return host_; }
    int                port() const noexcept { return port_; }
    void setTimeoutSeconds(int s) noexcept { timeoutSec_ = s; }

    void setModel(std::string m) { model_ = std::move(m); }
    const std::string& model() const noexcept { return model_; }

    // Look for Ollama and its models in the background.
    void refreshModels();
    bool refreshing() const noexcept { return modelJob_.valid(); }
    // 1 = answering, 0 = not answering, -1 = not checked yet.
    int  online() const noexcept { return online_; }
    const std::vector<std::string>& models() const noexcept { return models_; }

    // ---- Asking -------------------------------------------------------------
    // Start a request. `current` is what the project holds now. False (with
    // the reason in status) if a request is running, a proposal is waiting
    // for KEEP / DISCARD, the prompt is empty, or no model is picked.
    bool ask(const std::string& prompt, const ArrangeState& current, double bpm, std::string& status);

    // UI frame: collect a finished request. On Kind::Proposal, put
    // proposal() into the project.
    Event poll();

    Phase phase() const noexcept { return phase_; }
    double thinkingSeconds() const noexcept;

    // ---- Keep / Discard -----------------------------------------------------
    const ArrangeState& proposal() const noexcept { return after_; }
    const ArrangeState& before()   const noexcept { return before_; }
    const std::string&  lastReply() const noexcept { return lastReply_; }
    const std::string&  lastChange() const noexcept { return lastChange_; }
    const std::vector<std::string>& lastWarnings() const noexcept { return lastWarnings_; }

    // The proposal stays. Returns a status line.
    std::string keep();
    // Put back the state from before the proposal: the caller must restore
    // before() into the project. Returns a status line; `current` is used
    // only to say whether hand edits made since the proposal are undone too.
    std::string discard(const ArrangeState& current);

    // The project was replaced (NEW / OPEN) while a proposal waited: stop
    // waiting for KEEP / DISCARD and restore nothing (restoring would put
    // the old project's notes into the new one).
    std::string abandon();

    // Wait for any running job (tests / tools).
    void settle();

    // The instructions and reply format sent to the model (public for
    // tests and so the format lives in one place).
    static std::string systemPrompt();
    static std::string replySchemaJson();

private:
    struct Answer {
        bool        ok = false;
        std::string error;
        EditParse   parsed;
        std::string raw;
    };
    struct Turn { std::string user, assistant; };

    std::string host_ = "127.0.0.1";
    int         port_ = 11434;
    int         timeoutSec_ = 240;
    std::string model_;
    int         online_ = -1;
    std::vector<std::string> models_;

    struct ModelScan { bool up = false; std::vector<std::string> models; };
    std::future<ModelScan> modelJob_;
    std::future<Answer>    job_;
    std::chrono::steady_clock::time_point askedAt_{};

    Phase        phase_ = Phase::Idle;
    ArrangeState before_;
    ArrangeState after_;
    std::string  pendingPrompt_;
    std::string  lastReply_, lastChange_;
    std::vector<std::string> lastWarnings_;
    std::vector<Turn> history_;          // recent kept/discarded turns, for follow-ups
    static constexpr std::size_t kHistoryTurns = 6;
};

} // namespace hem::ai
