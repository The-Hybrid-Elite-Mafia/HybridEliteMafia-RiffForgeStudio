#include "ai/ArrangerSession.hpp"

#include <algorithm>
#include <cstdio>

namespace hem::ai {

ArrangerSession::ArrangerSession() = default;

ArrangerSession::~ArrangerSession() { settle(); }

bool ArrangerSession::setServer(const std::string& host, int port) {
    OllamaClient probe;
    if (!probe.setServer(host, port)) return false;
    host_ = probe.host();
    port_ = probe.port();
    online_ = -1;
    return true;
}

bool ArrangerSession::setEngine(Engine e) {
    if (e == engine_) return true;
    if (phase_ != Phase::Idle || modelJob_.valid()) return false;
    engine_ = e;
    return true;
}

void ArrangerSession::setModel(std::string m) {
    if (engine_ == Engine::Ollama) model_ = std::move(m);
    else                           claudeModel_ = std::move(m);
}

std::string ArrangerSession::claudeTranscript(const std::vector<std::pair<std::string, std::string>>& turns,
                                              const std::string& current) {
    std::string t;
    if (!turns.empty()) {
        t += "EARLIER IN THIS SESSION (oldest first):\n";
        for (const auto& [user, assistant] : turns)
            t += "Producer: " + user + "\nYou answered: " + assistant + "\n\n";
        t += "NOW:\n";
    }
    t += current;
    t += "\n\nAnswer with the JSON object only.";
    return t;
}

void ArrangerSession::refreshModels() {
    if (modelJob_.valid()) return;
    if (engine_ == Engine::ClaudeSubscription) {
        const std::string exe = claudeExe_;
        modelJob_ = std::async(std::launch::async, [exe] {
            ModelScan s;
            s.engine = Engine::ClaudeSubscription;
            ClaudeCodeClient c;
            c.setExecutable(exe);
            s.up = !c.locate().empty();
            if (s.up) s.version = c.version();
            return s;
        });
        return;
    }
    const std::string host = host_;
    const int port = port_;
    modelJob_ = std::async(std::launch::async, [host, port] {
        ModelScan s;
        OllamaClient c;
        c.setServer(host, port);
        c.setTimeoutSeconds(10);
        s.up = c.isServerUp();
        if (s.up) s.models = c.listModels();
        return s;
    });
}

double ArrangerSession::thinkingSeconds() const noexcept {
    if (phase_ != Phase::Thinking) return 0.0;
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - askedAt_).count();
}

std::string ArrangerSession::systemPrompt() {
    return
        "You are the AI Arranger inside Hybrid Elite Mafia RiffForge Studio, a music production app.\n"
        "The producer tells you what to change. You change the PIANO ROLL notes and/or the 32-STEP BEAT, "
        "then answer with ONE JSON object and nothing else.\n"
        "\n"
        "House sound (use it unless the producer asks for something else): country trap crossover. "
        "Deering electric banjo, acoustic slide guitar, fiddle, deep steady 808 sub bass, crisp trap hi-hat rolls. "
        "No snare. No piano parts.\n"
        "\n"
        "PIANO ROLL: time is in ticks. 480 ticks = 1 beat, 1920 ticks = 1 bar (4/4). The roll holds at most 8 bars "
        "(ticks 0 to 15359); it loops over the bars it uses (2 to 8). Each note is "
        "{\"start\":ticks,\"length\":ticks,\"pitch\":MIDI 0-127 (60 = middle C),\"velocity\":1-127}.\n"
        "roll.action: \"keep\" = do not touch the roll; \"replace\" = notes is the WHOLE new roll "
        "(include every note that should stay); \"add\" = notes are added to what is there; \"clear\" = empty it.\n"
        "\n"
        "BEAT: 32 steps numbered 1 to 32 (normally 16th notes, so 2 bars). Lanes: \"808\" (deep 808 sub hits), "
        "\"hats\" (trap hi-hats), \"banjo\" (banjo roll hits), \"slide\" (slide guitar percussion), "
        "\"fiddle\" (fiddle chops). Each lane is the full list of steps that play: [{\"step\":1-32,\"velocity\":1-127}]. "
        "An empty list silences that lane. Lanes you leave out stay as they are.\n"
        "beat.action: \"keep\" = do not touch the beat; \"replace\" = use the lanes you give.\n"
        "\n"
        "\"reply\": one or two plain sentences to the producer saying what you changed. No lyrics.\n"
        "Only change what the producer asked for; set the other part's action to \"keep\".\n"
        "Answer with JSON only.";
}

std::string ArrangerSession::replySchemaJson() {
    // Written out in full (no $ref): Ollama turns this into a grammar, and
    // plain nested schemas are the safest form for that.
    const std::string steps =
        R"({"type":"array","items":{"type":"object","properties":{)"
        R"("step":{"type":"integer"},"velocity":{"type":"integer"}},"required":["step"]}})";
    return std::string(R"({"type":"object","properties":{)") +
           R"("reply":{"type":"string"},)"
           R"("roll":{"type":"object","properties":{)"
             R"("action":{"type":"string","enum":["keep","replace","add","clear"]},)"
             R"("notes":{"type":"array","items":{"type":"object","properties":{)"
               R"("start":{"type":"integer"},"length":{"type":"integer"},)"
               R"("pitch":{"type":"integer"},"velocity":{"type":"integer"}},)"
               R"("required":["start","length","pitch","velocity"]}}},)"
             R"("required":["action"]},)"
           R"("beat":{"type":"object","properties":{)"
             R"("action":{"type":"string","enum":["keep","replace"]},)"
             R"("lanes":{"type":"object","properties":{)" +
               R"("808":)" + steps + R"(,"hats":)" + steps + R"(,"banjo":)" + steps +
               R"(,"slide":)" + steps + R"(,"fiddle":)" + steps + R"(}}},)"
             R"("required":["action"]}},)"
           R"("required":["reply","roll","beat"]})";
}

bool ArrangerSession::ask(const std::string& prompt, const ArrangeState& current, double bpm,
                          std::string& status) {
    if (phase_ == Phase::Thinking) { status = "[AI] Still working on the last request."; return false; }
    if (phase_ == Phase::Previewing) { status = "[AI] KEEP or DISCARD the last change first."; return false; }
    std::string p = prompt;
    while (!p.empty() && (p.back() == ' ' || p.back() == '\n' || p.back() == '\r' || p.back() == '\t')) p.pop_back();
    if (p.empty()) { status = "[AI] Type what you want changed first."; return false; }
    if (engine_ == Engine::Ollama && model_.empty()) {
        status = "[AI] Pick an AI model first (none found yet: is Ollama running?).";
        return false;
    }
    if (p.size() > 4000) p.resize(4000);

    before_ = current;
    pendingPrompt_ = p;

    std::vector<OllamaClient::ChatMessage> msgs;
    msgs.push_back({"system", systemPrompt()});
    for (const auto& t : history_) {
        msgs.push_back({"user", t.user});
        msgs.push_back({"assistant", t.assistant});
    }
    char tempo[64];
    std::snprintf(tempo, sizeof tempo, "%.1f", bpm);
    msgs.push_back({"user",
        "Tempo: " + std::string(tempo) + " BPM.\nWhat is in the project now:\n" + stateToJson(current) +
        "\n\nProducer's request: " + p});

    askedAt_ = std::chrono::steady_clock::now();
    if (engine_ == Engine::ClaudeSubscription) {
        std::vector<std::pair<std::string, std::string>> turns;
        for (const auto& t : history_) turns.emplace_back(t.user, t.assistant);
        const std::string text = claudeTranscript(turns, msgs.back().content);
        const std::string exe = claudeExe_, model = claudeModel_, sys = systemPrompt();
        const int timeout = timeoutSec_;
        job_ = std::async(std::launch::async, [exe, model, sys, text, timeout] {
            Answer a;
            ClaudeCodeClient c;
            c.setExecutable(exe);
            c.setTimeoutSeconds(timeout);
            const auto r = c.ask(sys, text, model);
            if (!r.ok) { a.error = r.error; return a; }
            a.raw = r.content;
            a.parsed = parseArrangeEdit(r.content);
            if (!a.parsed.ok) { a.error = a.parsed.error; return a; }
            a.ok = true;
            return a;
        });
        phase_ = Phase::Thinking;
        status = "[AI] Asking Claude (your subscription)...";
        return true;
    }
    const std::string host = host_, model = model_, schema = replySchemaJson();
    const int port = port_, timeout = timeoutSec_;
    job_ = std::async(std::launch::async, [host, port, timeout, model, schema, msgs = std::move(msgs)] {
        Answer a;
        OllamaClient c;
        c.setServer(host, port);
        c.setTimeoutSeconds(timeout);
        const auto r = c.chat(model, msgs, schema);
        if (!r.ok) { a.error = r.error; return a; }
        a.raw = r.content;
        a.parsed = parseArrangeEdit(r.content);
        if (!a.parsed.ok) { a.error = a.parsed.error; return a; }
        a.ok = true;
        return a;
    });
    phase_ = Phase::Thinking;
    status = "[AI] Asking " + model_ + "...";
    return true;
}

ArrangerSession::Event ArrangerSession::poll() {
    Event ev;
    if (modelJob_.valid() &&
        modelJob_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        ModelScan s = modelJob_.get();
        if (s.engine == Engine::ClaudeSubscription) {
            claudeFound_ = s.up ? 1 : 0;
            claudeVersion_ = s.version;
        } else {
            online_ = s.up ? 1 : 0;
            models_ = std::move(s.models);
            if (model_.empty() || std::find(models_.begin(), models_.end(), model_) == models_.end()) {
                model_.clear();
                if (!models_.empty()) model_ = models_.front();
            }
        }
    }
    if (phase_ != Phase::Thinking || !job_.valid()) return ev;
    if (job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return ev;

    Answer a = job_.get();
    if (!a.ok) {
        phase_ = Phase::Idle;
        ev.kind = Event::Kind::Error;
        ev.message = "[AI] Nothing changed: " + a.error;
        lastReply_.clear();
        lastChange_.clear();
        lastWarnings_.clear();
        return ev;
    }
    const ArrangeEdit& e = a.parsed.edit;
    lastReply_ = e.reply;
    lastWarnings_ = e.warnings;
    after_ = applyArrangeEdit(before_, e);
    if (!e.changesSomething() || sameState(before_, after_)) {
        phase_ = Phase::Idle;
        lastChange_ = "No change.";
        history_.push_back({pendingPrompt_, a.raw});
        if (history_.size() > kHistoryTurns) history_.erase(history_.begin());
        ev.kind = Event::Kind::NoChange;
        ev.message = "[AI] The AI did not change anything." +
                     (e.warnings.empty() ? std::string() : " (" + std::to_string(e.warnings.size()) + " part(s) of its answer were unusable)");
        return ev;
    }
    lastChange_ = describeChange(before_, after_);
    phase_ = Phase::Previewing;
    history_.push_back({pendingPrompt_, a.raw});
    if (history_.size() > kHistoryTurns) history_.erase(history_.begin());
    ev.kind = Event::Kind::Proposal;
    ev.message = "[AI] " + lastChange_ + "  Listen, then KEEP or DISCARD.";
    return ev;
}

std::string ArrangerSession::keep() {
    if (phase_ != Phase::Previewing) return "[AI] Nothing to keep.";
    phase_ = Phase::Idle;
    before_ = after_;
    lastChange_ = "Kept: " + lastChange_;
    return "[AI] Kept.";
}

std::string ArrangerSession::discard(const ArrangeState& current) {
    if (phase_ != Phase::Previewing) return "[AI] Nothing to discard.";
    phase_ = Phase::Idle;
    const bool handEdited = !sameState(current, after_);
    if (!history_.empty())
        history_.back().assistant += "\n(The producer DISCARDED this change; the project went back to how it was.)";
    after_ = before_;
    lastReply_.clear();
    lastWarnings_.clear();
    lastChange_ = "Discarded: back to how it was.";
    return handEdited
        ? "[AI] Discarded: back to how it was before the AI change (your hand edits since then are undone too)."
        : "[AI] Discarded: back to how it was before the AI change.";
}

std::string ArrangerSession::abandon() {
    if (phase_ != Phase::Previewing) return {};
    phase_ = Phase::Idle;
    before_ = after_;
    lastReply_.clear();
    lastWarnings_.clear();
    lastChange_.clear();
    return "[AI] The project changed, so the waiting AI change was closed (nothing restored).";
}

void ArrangerSession::settle() {
    if (modelJob_.valid()) modelJob_.wait();
    if (job_.valid()) job_.wait();
}

} // namespace hem::ai
