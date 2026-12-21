// AI Arranger gates: the JSON reader, the firewall between the AI and the
// engine, a 10,000-payload fuzzer, the local Ollama client (stand-in server
// and a real loopback socket), the Keep / Discard workflow, and the audio
// thread staying allocation-free while AI changes are put in and taken out.
#include "AllocProbe.hpp"
#include "TestKit.hpp"
#include "ai/ArrangerEdit.hpp"
#include "ai/ArrangerSession.hpp"
#include "ai/ClaudeCodeClient.hpp"
#include "ai/ProcessRunner.hpp"
#include "ai/MiniJson.hpp"
#include "ai/OllamaClient.hpp"
#include "audio/AudioIo.hpp"
#include "midi/PatternForge.hpp"
#include "ui/EngineGlue.hpp"
#include "ui/ParamBus.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
    using SockT = SOCKET;
    using SockLen = int;
    inline void closeSock(SockT s) { ::closesocket(s); }
    inline bool sockBad(SockT s) { return s == INVALID_SOCKET; }
#else
    #include <arpa/inet.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <unistd.h>
    using SockT = int;
    using SockLen = socklen_t;
    inline void closeSock(SockT s) { ::close(s); }
    inline bool sockBad(SockT s) { return s < 0; }
#endif

namespace hem::test {
namespace {

using namespace hem::ai;
using hem::midi::DrumLane;
using hem::midi::Note;
using L = ArrangeLimits;

// ---------------------------------------------------------------------------
// JSON reader
// ---------------------------------------------------------------------------

void gate_Json_Strictness() {
    const char* good[] = {
        R"({"a":1,"b":[true,false,null],"c":"x\"y\\z\u00e9\ud83c\udfb5"})",
        R"([])", R"({})", R"(-0.5e+3)", R"("plain")", R"(  {"n" : [ 1 , 2 ] }  )",
    };
    int goodOk = 0;
    for (const char* g : good) if (json::parse(g).ok) ++goodOk;
    check(goodOk == 6, "Arranger.Json: valid JSON is read", std::to_string(goodOk) + "/6");

    const char* bad[] = {
        R"({"a":1,})", R"([1,2,])", R"({'a':1})", R"({"a":NaN})", R"({"a":Infinity})",
        R"({"a":01})", R"({"a":1e999})", R"({"a":"line
break"})", R"({"a":1} extra)", R"({"a")", R"(// c
{})", R"({"a":"\x"})", R"({"a":"\ud800"})", R"()", R"({"a":.5})", R"({"a":-})",
    };
    int rejected = 0;
    for (const char* b : bad) if (!json::parse(b).ok) ++rejected;
    check(rejected == static_cast<int>(std::size(bad)), "Arranger.Json: broken JSON is refused",
          std::to_string(rejected) + "/" + std::to_string(std::size(bad)));

    std::string deep(200, '[');
    deep += std::string(200, ']');
    const auto d = json::parse(deep);
    check(!d.ok && d.error.find("deep") != std::string::npos, "Arranger.Json: 200-deep nesting refused (limit 64)", d.error);

    const auto e = json::parse(R"({"s":"\ud83c\udfb5"})");
    check(e.ok && e.value.find("s")->asString() == "\xF0\x9F\x8E\xB5", "Arranger.Json: surrogate pair -> UTF-8");

    json::Value o = json::Value::makeObject();
    o.set("txt", json::Value::makeString("a\"b\n\x01"));
    o.set("n", json::Value::makeNumber(1920));
    o.set("f", json::Value::makeNumber(0.25));
    const auto back = json::parse(json::write(o));
    check(back.ok && back.value.find("txt")->asString() == "a\"b\n\x01" &&
          back.value.find("n")->asNumber() == 1920.0 && back.value.find("f")->asNumber() == 0.25,
          "Arranger.Json: write -> parse round trip", json::write(o));
}

// ---------------------------------------------------------------------------
// The firewall
// ---------------------------------------------------------------------------

bool editIsSafe(const ArrangeEdit& e, std::string& why) {
    if (e.notes.size() > L::kMaxNotes) { why = "too many notes"; return false; }
    for (const Note& n : e.notes) {
        if (n.startTick < 0 || n.startTick >= L::kMaxTicks) { why = "start out of range"; return false; }
        if (n.lengthTicks < L::kMinNoteTicks) { why = "length too short"; return false; }
        if (n.startTick + n.lengthTicks > L::kMaxTicks) { why = "runs past bar 8"; return false; }
        if (n.pitch > L::kMaxPitch) { why = "pitch"; return false; }
        if (n.velocity < L::kMinVelocity || n.velocity > L::kMaxVelocity) { why = "velocity"; return false; }
    }
    for (std::size_t i = 1; i < e.notes.size(); ++i) {
        const auto& a = e.notes[i - 1];
        const auto& b = e.notes[i];
        if (a.startTick > b.startTick || (a.startTick == b.startTick && a.pitch >= b.pitch)) { why = "not sorted/unique"; return false; }
    }
    for (const auto& l : e.lanes)
        for (int s = 0; s < hem::midi::kStepCount; ++s)
            if (l.on[static_cast<std::size_t>(s)] &&
                (l.velocity[static_cast<std::size_t>(s)] < 1 || l.velocity[static_cast<std::size_t>(s)] > 127)) {
                why = "step velocity"; return false;
            }
    if (e.reply.size() > L::kMaxReplyChars) { why = "reply too long"; return false; }
    for (const char c : e.reply)
        if (static_cast<unsigned char>(c) < 0x20) { why = "control char in reply"; return false; }
    return true;
}

bool stateIsPlayable(const ArrangeState& s, std::string& why) {
    if (s.roll.size() > L::kMaxNotes) { why = "roll too big"; return false; }
    const auto snap = hem::midi::renderRoll(s.roll, hem::midi::RollSettings{});
    for (const auto& ev : snap.events)
        if (!std::isfinite(ev.onTick) || !std::isfinite(ev.offTick) || !std::isfinite(ev.velocity) ||
            ev.onTick < 0.0 || ev.onTick >= static_cast<double>(snap.loopTicks) || ev.pitch > 127) {
            why = "bad roll event"; return false;
        }
    if (snap.loopTicks < 2 * L::kTicksPerBar || snap.loopTicks > L::kMaxTicks) { why = "loop length"; return false; }
    return true;
}

void gate_Firewall_Repairs() {
    // A good answer comes through untouched.
    {
        const auto p = parseArrangeEdit(R"({"reply":"Banjo roll in D minor.","roll":{"action":"replace","notes":[
            {"start":0,"length":240,"pitch":62,"velocity":100},{"start":240,"length":240,"pitch":65,"velocity":90}]},
            "beat":{"action":"replace","lanes":{"808":[{"step":1,"velocity":120},{"step":11}],"hats":[1,3,5,7]}}})");
        const auto& e = p.edit;
        const bool ok = p.ok && e.warnings.empty() && e.rollAction == RollAction::Replace && e.notes.size() == 2 &&
                        e.notes[1].startTick == 240 && e.notes[1].velocity == 90 && e.beatReplace &&
                        e.lanes[0].present && e.lanes[0].on[0] && e.lanes[0].velocity[0] == 120 && e.lanes[0].on[10] &&
                        e.lanes[1].on[6] && !e.lanes[2].present;
        check(ok, "Arranger.Firewall: clean answer read exactly", p.error);
    }
    // Model chatter around the JSON, a <think> block, code fences.
    {
        const auto p = parseArrangeEdit("<think>hmm {not json}</think>Sure! ```json\n"
                                        R"({"reply":"ok","roll":{"action":"keep"},"beat":{"action":"keep"}})" "\n```");
        check(p.ok && p.edit.reply == "ok" && !p.edit.changesSomething(),
              "Arranger.Firewall: <think> block, chatter and ``` fences are stripped", p.error);
    }
    // Every repair rule.
    {
        const auto p = parseArrangeEdit(R"({"reply":"x","roll":{"action":"replace","notes":[
            {"start":-10,"length":480,"pitch":60},
            {"start":99999,"length":480,"pitch":60},
            {"start":0,"length":480,"pitch":200},
            {"start":0,"length":1,"pitch":60,"velocity":500},
            {"start":15000,"length":4000,"pitch":61,"velocity":0},
            {"bar":2,"beat":1.5,"beats":0.5,"pitch":64},
            {"start":0,"length":480,"pitch":60,"velocity":77},
            "junk", {"length":480,"pitch":60}, {"start":10,"length":480}]},
            "beat":{"lanes":{"hats":[0,33,-1,2,{"step":4,"velocity":900}],"cowbell":[1],"808":"lots"}}})");
        const auto& e = p.edit;
        std::string why;
        const bool safe = editIsSafe(e, why);
        // Kept: (0,60) last duplicate vel 77 len 480; (15000,61) len 360 vel 1; bar 2 beat 1.5 -> 1920+240=2160 len 240.
        const bool notesRight = e.notes.size() == 3 &&
            e.notes[0].startTick == 0 && e.notes[0].pitch == 60 && e.notes[0].velocity == 77 && e.notes[0].lengthTicks == 480 &&
            e.notes[1].startTick == 2160 && e.notes[1].lengthTicks == 240 && e.notes[1].pitch == 64 &&
            e.notes[2].startTick == 15000 && e.notes[2].lengthTicks == 360 && e.notes[2].velocity == 1;
        const auto& hats = e.lanes[static_cast<std::size_t>(DrumLane::TrapHiHats)];
        const bool beatRight = hats.present && hats.on[1] && hats.on[3] && hats.velocity[3] == 127 &&
            std::count(hats.on.begin(), hats.on.end(), true) == 2 &&
            !e.lanes[static_cast<std::size_t>(DrumLane::Deep808Sub)].present;
        check(p.ok && safe && notesRight && beatRight && e.warnings.size() >= 12,
              "Arranger.Firewall: bad notes/steps repaired or dropped, each one reported",
              std::to_string(e.notes.size()) + " notes kept, " + std::to_string(e.warnings.size()) + " warnings " + why);
    }
    // Too many notes.
    {
        std::string s = R"({"roll":{"action":"replace","notes":[)";
        for (int i = 0; i < 3000; ++i) {
            if (i) s += ",";
            s += "{\"start\":" + std::to_string((i * 5) % 15000) + ",\"length\":30,\"pitch\":" + std::to_string(i % 128) + "}";
        }
        s += "]}}";
        const auto p = parseArrangeEdit(s);
        std::string why;
        check(p.ok && p.edit.notes.size() == L::kMaxNotes && editIsSafe(p.edit, why),
              "Arranger.Firewall: 3000-note answer capped at 512", std::to_string(p.edit.notes.size()));
    }
    // Rejected whole: no JSON, broken JSON, not an object.
    {
        const auto a = parseArrangeEdit("I think you should add more banjo.");
        const auto b = parseArrangeEdit(R"({"roll":{"action":"replace","notes":[{"start":0)");
        const auto c = parseArrangeEdit("[1,2,3]");
        check(!a.ok && !b.ok && !c.ok, "Arranger.Firewall: unreadable answers rejected, nothing changes",
              a.error + " | " + b.error + " | " + c.error);
    }
    // "replace" with only junk notes leaves the roll alone (does not wipe it).
    {
        const auto p = parseArrangeEdit(R"({"roll":{"action":"replace","notes":[{"pitch":500},"x"]}})");
        check(p.ok && p.edit.rollAction == RollAction::Keep,
              "Arranger.Firewall: all-junk replace does not wipe the roll");
    }
    // Apply: add merges and dedupes; clear empties; lanes not named stay.
    {
        ArrangeState s;
        s.roll = hem::midi::defaultHemRiff();
        s.beat = hem::midi::generateCountryTrapPattern();
        const auto fiddleBefore = s.beat.row(DrumLane::FiddleChop).steps;
        const auto p = parseArrangeEdit(R"({"roll":{"action":"add","notes":[{"start":3000,"length":240,"pitch":50,"velocity":90}]},
                                            "beat":{"action":"replace","lanes":{"808":[1,9,17,25]}}})");
        const auto after = applyArrangeEdit(s, p.edit);
        const auto& sub = after.beat.row(DrumLane::Deep808Sub).steps;
        int subOn = 0;
        for (const auto& st : sub) subOn += st.on ? 1 : 0;
        bool fiddleSame = true;
        for (int k = 0; k < hem::midi::kStepCount; ++k)
            fiddleSame = fiddleSame && after.beat.row(DrumLane::FiddleChop).steps[static_cast<std::size_t>(k)].on ==
                                       fiddleBefore[static_cast<std::size_t>(k)].on;
        const auto cleared = applyArrangeEdit(s, parseArrangeEdit(R"({"roll":{"action":"clear"}})").edit);
        std::string why;
        check(after.roll.size() == s.roll.size() + 1 && subOn == 4 && sub[8].on && fiddleSame && cleared.roll.empty() &&
              stateIsPlayable(after, why),
              "Arranger.Firewall: add / clear / single-lane replace do exactly that",
              describeChange(s, after));
    }
}

// ---------------------------------------------------------------------------
// Fuzzer: 10,000 malformed AI answers
// ---------------------------------------------------------------------------

std::string randomNumberText(std::mt19937& rng) {
    static const char* weird[] = {"-1", "0", "1e308", "-1e308", "1e999", "NaN", "Infinity", "-0", "3.7",
                                   "15359", "15360", "127", "128", "-2147483649", "4294967296", "0.0000001",
                                   "1e9", "1e10", "\"12\"", "null", "true", "[]", "{}"};
    // 1 number in 40 is a strange one (several of them make the whole
    // answer unreadable JSON, which is tested by the mutations anyway).
    std::uniform_int_distribution<int> pick(0, 39);
    if (pick(rng) == 0) return weird[std::uniform_int_distribution<int>(0, static_cast<int>(std::size(weird)) - 1)(rng)];
    return std::to_string(std::uniform_int_distribution<int>(-20000, 40000)(rng));
}

std::string randomAnswer(std::mt19937& rng) {
    std::uniform_int_distribution<int> coin(0, 1);
    std::uniform_int_distribution<int> d6(0, 5);
    std::string s = "{";
    if (coin(rng)) s += "\"reply\":\"ok\\u0001\\n" + std::string(static_cast<std::size_t>(d6(rng) * 300), 'z') + "\",";
    static const char* actions[] = {"replace", "add", "clear", "keep", "explode", "", "REPLACE"};
    s += "\"roll\":{\"action\":\"" + std::string(actions[std::uniform_int_distribution<int>(0, 6)(rng)]) + "\",\"notes\":[";
    const int n = std::uniform_int_distribution<int>(0, d6(rng) == 0 ? 900 : 40)(rng);
    for (int i = 0; i < n; ++i) {
        if (i) s += ",";
        switch (d6(rng)) {
        case 0: s += "{\"bar\":" + randomNumberText(rng) + ",\"beat\":" + randomNumberText(rng) + ",\"beats\":" + randomNumberText(rng) + ",\"pitch\":" + randomNumberText(rng) + "}"; break;
        case 1: s += "\"note\""; break;
        default:
            s += "{\"start\":" + randomNumberText(rng) + ",\"length\":" + randomNumberText(rng) +
                 ",\"pitch\":" + randomNumberText(rng) + ",\"velocity\":" + randomNumberText(rng) + "}";
        }
    }
    s += "]},\"beat\":{\"action\":\"replace\",\"lanes\":{";
    static const char* lanes[] = {"808", "hats", "banjo", "slide", "fiddle", "snare", "Hi Hat"};
    const int nl = std::uniform_int_distribution<int>(0, 7)(rng);
    for (int l = 0; l < nl; ++l) {
        if (l) s += ",";
        s += "\"" + std::string(lanes[std::uniform_int_distribution<int>(0, 6)(rng)]) + "\":[";
        const int ns = std::uniform_int_distribution<int>(0, 40)(rng);
        for (int k = 0; k < ns; ++k) {
            if (k) s += ",";
            if (coin(rng)) s += randomNumberText(rng);
            else s += "{\"step\":" + randomNumberText(rng) + ",\"velocity\":" + randomNumberText(rng) + "}";
        }
        s += "]";
    }
    s += "}}}";
    return s;
}

void mutate(std::string& s, std::mt19937& rng) {
    std::uniform_int_distribution<int> kind(0, 6);
    const int times = std::uniform_int_distribution<int>(0, 4)(rng);
    for (int t = 0; t < times && !s.empty(); ++t) {
        const std::size_t at = std::uniform_int_distribution<std::size_t>(0, s.size() - 1)(rng);
        switch (kind(rng)) {
        case 0: s[at] = static_cast<char>(std::uniform_int_distribution<int>(0, 255)(rng)); break;  // byte flip
        case 1: s.resize(at); break;                                                               // truncate
        case 2: s.erase(at, 1); break;
        case 3: s.insert(at, std::string(static_cast<std::size_t>(std::uniform_int_distribution<int>(1, 120)(rng)), '[')); break;
        case 4: s.insert(at, ",,"); break;
        case 5: s.insert(at, "\"\\ud800\""); break;
        default: s.insert(at, "1e999"); break;
        }
    }
}

void gate_Fuzz_TenThousand() {
    std::mt19937 rng(0x5EEDu);
    ArrangeState base;
    base.roll = hem::midi::defaultHemRiff();
    base.beat = hem::midi::generateCountryTrapPattern();

    int accepted = 0, rejected = 0, unsafe = 0, unplayable = 0, changed = 0;
    std::string firstProblem;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 10000; ++i) {
        std::string payload = randomAnswer(rng);
        if (i % 3 != 0) mutate(payload, rng);       // 2 in 3 are also corrupted
        if (i % 97 == 0) payload = std::string(static_cast<std::size_t>(i % 5000), '{');
        const auto p = parseArrangeEdit(payload);
        if (!p.ok) { ++rejected; continue; }
        ++accepted;
        std::string why;
        if (!editIsSafe(p.edit, why)) { ++unsafe; if (firstProblem.empty()) firstProblem = "edit " + std::to_string(i) + ": " + why; continue; }
        const auto after = applyArrangeEdit(base, p.edit);
        if (!stateIsPlayable(after, why)) { ++unplayable; if (firstProblem.empty()) firstProblem = "state " + std::to_string(i) + ": " + why; continue; }
        if (!sameState(base, after)) ++changed;
        // Rollback is exact: putting `base` back gives back `base`.
        ArrangeState restored = after;
        restored = base;
        if (!sameState(restored, base)) { ++unsafe; if (firstProblem.empty()) firstProblem = "rollback"; }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    char detail[200];
    std::snprintf(detail, sizeof detail, "10000 payloads in %.0f ms: %d rejected whole, %d accepted (%d made a change), 0 crashes",
                  ms, rejected, accepted, changed);
    check(unsafe == 0 && unplayable == 0 && accepted + rejected == 10000 && accepted > 1000 && rejected > 1000,
          "Arranger.Fuzz: 10,000 malformed AI answers -> no crash, nothing unsafe reaches the engine",
          firstProblem.empty() ? std::string(detail) : firstProblem);
}

// ---------------------------------------------------------------------------
// Ollama client and the Keep / Discard session (stand-in server)
// ---------------------------------------------------------------------------

std::atomic<int> g_chatCalls{0};
std::atomic<int> g_mode{0};       // 0 good answer, 1 broken JSON, 2 refuse "think", 3 nothing-to-change
std::string      g_lastChatBody;

std::string fakeOllama(const std::string& method, const std::string& path, const std::string& body, int& status) {
    status = 200;
    if (method == "GET" && path == "/api/version") return R"({"version":"0.0.0-test"})";
    if (method == "GET" && path == "/api/tags")
        return R"({"models":[{"name":"qwen3.5:2b","model":"qwen3.5:2b"},{"name":"llama3.2:3b"}]})";
    if (method == "POST" && path == "/api/chat") {
        ++g_chatCalls;
        g_lastChatBody = body;
        const int mode = g_mode.load();
        if (mode == 2 && body.find("\"think\"") != std::string::npos) {
            status = 400;
            return R"({"error":"\"think\" is not supported by this model"})";
        }
        std::string content;
        if (mode == 1) content = R"({"reply":"oops","roll":{"action":"replace","notes":[{"start":0,)";
        else if (mode == 3) content = R"({"reply":"Sounds good already.","roll":{"action":"keep"},"beat":{"action":"keep"}})";
        else content = R"({"reply":"Steady 808 on the one and a hat roll.","roll":{"action":"replace","notes":[)"
                       R"({"start":0,"length":480,"pitch":50,"velocity":110},{"start":960,"length":480,"pitch":53,"velocity":100},)"
                       R"({"start":1920,"length":960,"pitch":57,"velocity":100}]},)"
                       R"("beat":{"action":"replace","lanes":{"808":[{"step":1,"velocity":127},{"step":17,"velocity":127}],)"
                       R"("hats":[1,3,5,7,9,11,13,15,17,19,21,23,25,27,28,29,30,31,32]}}})";
        return "{\"model\":\"qwen3.5:2b\",\"message\":{\"role\":\"assistant\",\"content\":" + json::quote(content) +
               "},\"done\":true}";
    }
    status = 404;
    return R"({"error":"not found"})";
}

ArrangerSession::Event waitFor(ArrangerSession& s) {
    for (int i = 0; i < 2000; ++i) {
        auto ev = s.poll();
        if (ev.kind != ArrangerSession::Event::Kind::None) return ev;
        if (s.phase() != ArrangerSession::Phase::Thinking && !s.refreshing()) return ev;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return {};
}

void gate_Ollama_LocalOnly() {
    OllamaClient c;
    const bool refused = !c.setServer("8.8.8.8", 11434) && !c.setServer("api.example.com", 443) &&
                         !c.setServer("192.168.1.5", 11434) && c.host() == "127.0.0.1";
    const bool allowed = c.setServer("localhost", 11500) && c.host() == "127.0.0.1" && c.port() == 11500;
    ArrangerSession s;
    check(refused && allowed && !s.setServer("10.0.0.2", 11434),
          "Arranger.Ollama: only this computer can be the AI server (offline rule)");

    std::string dec;
    const bool c1 = decodeChunked("4\r\nWiki\r\n6;x=1\r\npedia \r\nE\r\nin \r\n\r\nchunks.\r\n0\r\n\r\n", dec) &&
                    dec == "Wikipedia in \r\n\r\nchunks.";
    const bool c2 = !decodeChunked("5\r\nabc\r\n0\r\n\r\n", dec) && !decodeChunked("zz\r\n", dec);
    check(c1 && c2, "Arranger.Ollama: chunked HTTP bodies decoded, broken ones refused");
}

void gate_Session_KeepDiscard() {
    OllamaClient::setGlobalTestResponder(&fakeOllama);
    ArrangerSession s;
    s.refreshModels();
    waitFor(s);
    s.poll();
    check(s.online() == 1 && s.models().size() == 2 && s.model() == "qwen3.5:2b",
          "Arranger.Session: finds Ollama and its models; picks the first", s.model());

    ArrangeState start;
    start.roll = hem::midi::defaultHemRiff();
    start.beat = hem::midi::generateCountryTrapPattern();

    std::string status;
    g_mode = 0;
    const bool asked = s.ask("give me a steady 808 and a hat roll", start, 140.0, status);
    const auto ev = waitFor(s);
    const auto pr = json::parse(g_lastChatBody);
    bool bodyOk = pr.ok;
    if (bodyOk) {
        const auto* fmt = pr.value.find("format");
        const auto* msgs = pr.value.find("messages");
        const auto* stream = pr.value.find("stream");
        bodyOk = fmt && fmt->isObject() && msgs && msgs->isArray() && msgs->items().size() == 2 &&
                 stream && stream->isBool() && !stream->asBool() &&
                 msgs->items()[1].find("content")->asString().find("140.0 BPM") != std::string::npos &&
                 msgs->items()[1].find("content")->asString().find("\"808\"") != std::string::npos;
    }
    check(asked && bodyOk, "Arranger.Session: request carries the reply schema, tempo and the current project");
    const bool proposed = ev.kind == ArrangerSession::Event::Kind::Proposal &&
                          s.phase() == ArrangerSession::Phase::Previewing && s.proposal().roll.size() == 3 &&
                          s.proposal().beat.row(DrumLane::Deep808Sub).steps[16].on && sameState(s.before(), start);
    check(proposed, "Arranger.Session: good answer becomes a proposal to listen to", ev.message);

    // While a proposal waits, a new request is refused.
    std::string st2;
    check(!s.ask("more", start, 140.0, st2) && st2.find("KEEP or DISCARD") != std::string::npos,
          "Arranger.Session: must KEEP or DISCARD before the next request");

    // Discard gives back exactly the start.
    const auto proposal = s.proposal();
    const std::string dmsg = s.discard(proposal);
    check(sameState(s.before(), start) && s.phase() == ArrangerSession::Phase::Idle &&
          dmsg.find("hand edits") == std::string::npos,
          "Arranger.Session: DISCARD returns the exact earlier notes and beat", dmsg);

    // Ask again, KEEP: the proposal becomes the new baseline.
    g_mode = 0;
    s.ask("again", start, 140.0, status);
    waitFor(s);
    const auto kept = s.proposal();
    s.keep();
    check(s.phase() == ArrangerSession::Phase::Idle && sameState(s.before(), kept),
          "Arranger.Session: KEEP makes the change stay");
    const auto pr2 = json::parse(g_lastChatBody);
    const bool historySent = pr2.ok && pr2.value.find("messages")->items().size() == 4 &&
        pr2.value.find("messages")->items()[2].find("content")->asString().find("DISCARDED") != std::string::npos;
    check(historySent, "Arranger.Session: follow-up requests tell the AI what was discarded");

    // Broken answer: nothing changes.
    g_mode = 1;
    s.ask("break it", kept, 140.0, status);
    const auto bad = waitFor(s);
    check(bad.kind == ArrangerSession::Event::Kind::Error && s.phase() == ArrangerSession::Phase::Idle,
          "Arranger.Session: broken AI answer -> error, project untouched", bad.message);

    // Old Ollama that does not know the "think" switch: retried without it.
    g_mode = 2;
    const int before = g_chatCalls.load();
    s.ask("try", start, 140.0, status);
    const auto retry = waitFor(s);
    check(retry.kind == ArrangerSession::Event::Kind::Proposal && g_chatCalls.load() - before == 2 &&
          g_lastChatBody.find("\"think\"") == std::string::npos,
          "Arranger.Session: retries once without the thinking switch for older Ollama", retry.message);
    s.discard(s.proposal());

    // An answer that changes nothing is reported, not previewed.
    g_mode = 3;
    s.ask("is it good?", kept, 140.0, status);
    const auto none = waitFor(s);
    check(none.kind == ArrangerSession::Event::Kind::NoChange && s.phase() == ArrangerSession::Phase::Idle,
          "Arranger.Session: 'no change' answers do not ask for KEEP/DISCARD", none.message);

    // Server down.
    OllamaClient::setGlobalTestResponder(nullptr);
    ArrangerSession down;
    down.setServer("127.0.0.1", 1);   // nothing listens on port 1
    down.setTimeoutSeconds(5);
    down.setModel("qwen3.5:2b");
    down.ask("hello", kept, 120.0, status);
    const auto off = waitFor(down);
    check(off.kind == ArrangerSession::Event::Kind::Error && off.message.find("did not answer") != std::string::npos,
          "Arranger.Session: Ollama not running -> plain message, nothing changes", off.message);
}

// A real HTTP server on 127.0.0.1 answering with a chunked body, to prove
// the client's own socket path (not the test hook) works end to end.
void gate_Ollama_RealSocket() {
#if defined(_WIN32)
    WSADATA wsa{};
    ::WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    const SockT srv = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    int one = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
    if (sockBad(srv) || ::bind(srv, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(srv, 4) != 0) {
        check(false, "Arranger.Ollama: real loopback socket", "could not open a test port");
        closeSock(srv);
        return;
    }
    SockLen len = sizeof sa;
    ::getsockname(srv, reinterpret_cast<sockaddr*>(&sa), &len);
    const int port = ntohs(sa.sin_port);

    std::string seen;
    std::thread th([&] {
        for (int k = 0; k < 2; ++k) {
            const SockT c = ::accept(srv, nullptr, nullptr);
            if (sockBad(c)) return;
            std::string req;
            char buf[4096];
            for (;;) {
                const auto n = ::recv(c, buf, static_cast<int>(sizeof buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<std::size_t>(n));
                const auto he = req.find("\r\n\r\n");
                if (he != std::string::npos) {
                    const auto cl = req.find("Content-Length: ");
                    const std::size_t want = cl == std::string::npos ? 0 : std::stoul(req.substr(cl + 16));
                    if (req.size() >= he + 4 + want) break;
                }
            }
            seen += req;
            std::string bodyA, resp;
            if (req.rfind("GET /api/tags", 0) == 0) {
                bodyA = R"({"models":[{"name":"qwen3:8b"}]})";
                resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(bodyA.size()) + "\r\n\r\n" + bodyA;
            } else {
                bodyA = R"({"message":{"role":"assistant","content":"{\"reply\":\"hi\"}"},"done":true})";
                const std::string half1 = bodyA.substr(0, 20), half2 = bodyA.substr(20);
                char h1[16], h2[16];
                std::snprintf(h1, sizeof h1, "%zx", half1.size());
                std::snprintf(h2, sizeof h2, "%zx", half2.size());
                resp = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + std::string(h1) + "\r\n" + half1 +
                       "\r\n" + std::string(h2) + "\r\n" + half2 + "\r\n0\r\n\r\n";
            }
            ::send(c, resp.data(), static_cast<int>(resp.size()), 0);
            closeSock(c);
        }
    });
    OllamaClient cl;
    cl.setServer("127.0.0.1", port);
    cl.setTimeoutSeconds(10);
    const auto models = cl.listModels();
    const auto r = cl.chat("qwen3:8b", {{"user", "hello"}}, "");
    th.join();
    closeSock(srv);
    check(models.size() == 1 && models[0] == "qwen3:8b" && r.ok && r.content == "{\"reply\":\"hi\"}" &&
          seen.find("POST /api/chat HTTP/1.1") != std::string::npos &&
          seen.find("\"stream\":false") != std::string::npos,
          "Arranger.Ollama: real 127.0.0.1 socket, plain + chunked answers", r.error);
}


// ---------------------------------------------------------------------------
// Claude (my subscription): the Claude Code program, via a stand-in
// ---------------------------------------------------------------------------

void setEnv(const char* k, const std::string& v) {
#if defined(_WIN32)
    ::_putenv_s(k, v.c_str());
#else
    ::setenv(k, v.c_str(), 1);
#endif
}

std::string readFile(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void gate_Claude_ProcessRunner() {
    // Windows argument quoting (the rules the C runtime splits by).
    const bool q = quoteWindowsArg("plain") == "plain" && quoteWindowsArg("") == "\"\"" &&
                   quoteWindowsArg("a b") == "\"a b\"" && quoteWindowsArg("say \"hi\"") == "\"say \\\"hi\\\"\"" &&
                   quoteWindowsArg("C:\\dir with space\\") == "\"C:\\dir with space\\\\\"";
    check(q, "Arranger.Claude: Windows argument quoting");

    const std::string exe = HEM_FAKE_CLAUDE_EXE;
    const auto v = runProcess(exe, {"--version"}, {}, {}, 20);
    check(v.started && v.exitCode == 0 && v.out.rfind("9.9.9", 0) == 0,
          "Arranger.Claude: runs a program and reads its output", v.out + v.launchError);

    const auto missing = runProcess(exe + "-not-there", {}, {}, {}, 5);
    check(!missing.started && !missing.launchError.empty(),
          "Arranger.Claude: a missing program is reported, not a crash", missing.launchError);

    setEnv("FAKE_CLAUDE_MODE", "hang");
    const auto t0 = std::chrono::steady_clock::now();
    const auto h = runProcess(exe, {"-p"}, "x", {}, 2);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    setEnv("FAKE_CLAUDE_MODE", "good");
    check(h.started && h.timedOut && secs < 10.0,
          "Arranger.Claude: a program that hangs is stopped at the time limit",
          std::to_string(secs) + " s for a 2 s limit");
}

void gate_Claude_Client() {
    const std::string exe = HEM_FAKE_CLAUDE_EXE;
    const auto logPath = std::filesystem::temp_directory_path() / "hem_fake_claude_log.txt";
    setEnv("FAKE_CLAUDE_LOG", logPath.string());
    setEnv("FAKE_CLAUDE_MODE", "good");

    ClaudeCodeClient c;
    c.setExecutable(exe);
    check(c.locate() == exe && c.version() == "9.9.9 (Claude Code)",
          "Arranger.Claude: finds Claude Code and reads its version", c.version());

    const auto r = c.ask(ArrangerSession::systemPrompt(), "Producer's request: banjo roll\nwith \"quotes\"", "sonnet");
    const std::string log = readFile(logPath);
    const bool argsRight = log.find("ARG [-p]") != std::string::npos &&
                           log.find("ARG [--output-format]\nARG [json]") != std::string::npos &&
                           log.find("ARG [--tools]\nARG []") != std::string::npos &&
                           log.find("ARG [--no-session-persistence]") != std::string::npos &&
                           log.find("ARG [--model]\nARG [sonnet]") != std::string::npos &&
                           log.find("ARG [--bare]") == std::string::npos &&
                           log.find("SYS ok") != std::string::npos &&
                           log.find("banjo roll\nwith \"quotes\"") != std::string::npos;
    check(r.ok && argsRight, "Arranger.Claude: print mode, JSON out, tools off, no --bare (keeps the subscription login), "
                             "instructions in a file, request on stdin", r.error);
    const auto parsed = parseArrangeEdit(r.content);
    check(parsed.ok && parsed.edit.notes.size() == 3 && parsed.edit.lanes[0].present,
          "Arranger.Claude: Claude's answer goes through the same firewall", parsed.error);

    // "default" sends no --model.
    (void)c.ask("x", "y", "default");
    check(readFile(logPath).find("--model") == std::string::npos, "Arranger.Claude: 'default' lets Claude Code choose the model");

    setEnv("FAKE_CLAUDE_MODE", "error");
    const auto e = c.ask("x", "y", "default");
    check(!e.ok && e.error.find("Not logged in") != std::string::npos && e.error.find("signed in") != std::string::npos,
          "Arranger.Claude: signed-out / limit errors are shown in plain words", e.error);

    setEnv("FAKE_CLAUDE_MODE", "garbage");
    const auto g = c.ask("x", "y", "default");
    check(!g.ok && g.error.find("did not answer") != std::string::npos,
          "Arranger.Claude: a non-JSON answer is refused", g.error);

    setEnv("FAKE_CLAUDE_MODE", "oldflags");
    const auto o = c.ask(ArrangerSession::systemPrompt(), "Producer's request: hats", "default");
    const std::string olog = readFile(logPath);
    check(o.ok && olog.find("ARGC 3") != std::string::npos && olog.find("INSTRUCTIONS:") != std::string::npos &&
          olog.find("Producer's request: hats") != std::string::npos,
          "Arranger.Claude: older Claude Code -> retried with the minimum flags", o.error);

    ClaudeCodeClient none;
    none.setExecutable("/definitely/not/here/claude");
    const auto n = none.ask("x", "y", "default");
    check(none.locate().empty() && !n.ok && n.error.find("not installed") != std::string::npos,
          "Arranger.Claude: Claude Code not installed -> plain message", n.error);

#if defined(_WIN32)
    // npm installs claude as a .cmd file: it must work through cmd.exe too,
    // empty argument included.
    setEnv("FAKE_CLAUDE_MODE", "good");
    const auto cmdPath = std::filesystem::temp_directory_path() / "hem fake claude.cmd";
    {
        std::ofstream f(cmdPath, std::ios::binary);
        std::string w = exe;
        for (auto& ch : w) if (ch == '/') ch = '\\';
        f << "@\"" << w << "\" %*\r\n";
    }
    ClaudeCodeClient viaCmd;
    viaCmd.setExecutable(cmdPath.string());
    const auto rc = viaCmd.ask(ArrangerSession::systemPrompt(), "Producer's request: via cmd", "default");
    const std::string clog = readFile(logPath);
    check(rc.ok && clog.find("ARG [--tools]\nARG []") != std::string::npos && clog.find("SYS ok") != std::string::npos,
          "Arranger.Claude: a .cmd install (npm) runs through cmd.exe with the same arguments", rc.error);
    std::error_code ec;
    std::filesystem::remove(cmdPath, ec);
#endif
    setEnv("FAKE_CLAUDE_MODE", "good");
    std::error_code ec2;
    std::filesystem::remove(logPath, ec2);
}

void gate_Claude_Session() {
    const std::string exe = HEM_FAKE_CLAUDE_EXE;
    const auto logPath = std::filesystem::temp_directory_path() / "hem_fake_claude_log2.txt";
    setEnv("FAKE_CLAUDE_LOG", logPath.string());
    setEnv("FAKE_CLAUDE_MODE", "good");
    OllamaClient::setGlobalTestResponder(&fakeOllama);

    ArrangerSession s;
    s.setClaudeExecutable(exe);
    const bool defaultLocal = s.engine() == ArrangerSession::Engine::Ollama;
    s.setEngine(ArrangerSession::Engine::ClaudeSubscription);
    s.refreshModels();
    waitFor(s);
    s.poll();
    check(defaultLocal && s.online() == 1 && s.claudeVersion() == "9.9.9 (Claude Code)" && s.model() == "default" &&
          s.models().size() == 4,
          "Arranger.Claude: Local is the default; Claude switch finds Claude Code, models default/sonnet/opus/haiku");

    ArrangeState start;
    start.roll = hem::midi::defaultHemRiff();
    start.beat = hem::midi::generateCountryTrapPattern();
    std::string status;
    const int ollamaCalls = g_chatCalls.load();
    s.ask("banjo roll", start, 150.0, status);
    const auto ev = waitFor(s);
    check(ev.kind == ArrangerSession::Event::Kind::Proposal && s.proposal().roll.size() == 3 &&
          g_chatCalls.load() == ollamaCalls && s.lastReply().rfind("Claude:", 0) == 0,
          "Arranger.Claude: request goes to Claude (not Ollama) and becomes a KEEP/DISCARD proposal", ev.message);
    const bool locked = !s.setEngine(ArrangerSession::Engine::Ollama);
    s.discard(s.proposal());
    check(locked && sameState(s.before(), start), "Arranger.Claude: engine can't switch mid-change; DISCARD restores");

    s.ask("again with hats", start, 150.0, status);
    waitFor(s);
    const std::string log = readFile(logPath);
    check(log.find("EARLIER IN THIS SESSION") != std::string::npos && log.find("DISCARDED") != std::string::npos &&
          log.find("150.0 BPM") != std::string::npos && log.find("again with hats") != std::string::npos,
          "Arranger.Claude: follow-ups carry the earlier turns and the discard");
    s.keep();
    const bool back = s.setEngine(ArrangerSession::Engine::Ollama) && s.engine() == ArrangerSession::Engine::Ollama;
    check(back, "Arranger.Claude: switch back to Local after KEEP");

    setEnv("FAKE_CLAUDE_MODE", "good");
    OllamaClient::setGlobalTestResponder(nullptr);
    std::error_code ec;
    std::filesystem::remove(logPath, ec);
}

// ---------------------------------------------------------------------------
// Engine: AI changes go in and out while audio plays
// ---------------------------------------------------------------------------

constexpr double kSr = 48000.0;
constexpr std::size_t kBlock = 512;

struct Rig {
    hem::ui::ParamBus   bus;
    hem::ui::EngineGlue glue{kSr};
    hem::audio::AudioIo io{kSr, kBlock, glue, bus};
    void put(const ArrangeState& s) { glue.setPianoRoll(s.roll); glue.setBeatPattern(s.beat); }
    ArrangeState get() const { return {glue.pianoRoll(), glue.beatPattern()}; }
    std::vector<float> render(double seconds) {
        bus.fire(hem::ui::ParamId::TransportPlay);
        const std::size_t total = static_cast<std::size_t>(seconds * kSr);
        std::vector<float> out(total, 0.0f), buf(kBlock * 2, 0.0f);
        for (std::size_t done = 0; done < total; done += kBlock) {
            glue.sync(bus);
            io.processBlock(nullptr, buf.data());
            const std::size_t n = std::min(kBlock, total - done);
            for (std::size_t i = 0; i < n; ++i) out[done + i] = 0.5f * (buf[2 * i] + buf[2 * i + 1]);
        }
        return out;
    }
};

double meanAbsDiff(const std::vector<float>& a, const std::vector<float>& b) {
    const std::size_t n = std::min(a.size(), b.size());
    double e = 0.0;
    for (std::size_t i = 0; i < n; ++i) e += std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i]));
    return n ? e / static_cast<double>(n) : 0.0;
}

double peakAbs(const std::vector<float>& a) {
    double p = 0.0;
    for (const float v : a) p = std::max(p, static_cast<double>(std::fabs(v)));
    return p;
}

void gate_Engine_ProposalAudibleAndDiscardExact() {
    ArrangeState start;
    start.roll = hem::midi::defaultHemRiff();
    start.beat = hem::midi::generateCountryTrapPattern();
    const auto edit = parseArrangeEdit(R"({"roll":{"action":"replace","notes":[{"start":0,"length":960,"pitch":45,"velocity":120},
        {"start":1920,"length":960,"pitch":48,"velocity":120}]},"beat":{"action":"replace","lanes":{"hats":[],"808":[1,5,9,13,17,21,25,29]}}})");
    const auto proposal = applyArrangeEdit(start, edit.edit);

    Rig a;  a.put(start);
    const auto ref = a.render(3.0);

    Rig b;  b.put(start);  b.put(proposal);
    const auto withAi = b.render(3.0);

    Rig c;  c.put(start);  c.put(proposal);  c.put(start);   // DISCARD before playing
    const auto restored = c.render(3.0);

    const double dAi = meanAbsDiff(ref, withAi);
    const double dBack = meanAbsDiff(ref, restored);
    char d[160];
    std::snprintf(d, sizeof d, "proposal differs by %.5f (mean |diff|), discard differs by %.3g, peaks %.3f/%.3f",
                  dAi, dBack, peakAbs(ref), peakAbs(withAi));
    check(dAi > 1e-4 && dBack == 0.0 && peakAbs(withAi) <= 1.0 && peakAbs(ref) > 1e-3,
          "Arranger.Engine: an AI proposal is audible; DISCARD sounds bit-identical to before", d);
    check(sameState(c.get(), start), "Arranger.Engine: DISCARD restores the engine's notes and pads exactly");
}

void gate_Engine_AudioThreadNoAllocWhileAiEdits() {
    Rig r;
    ArrangeState start;
    start.roll = hem::midi::defaultHemRiff();
    start.beat = hem::midi::generateCountryTrapPattern();
    r.put(start);
    r.bus.fire(hem::ui::ParamId::TransportPlay);
    r.glue.sync(r.bus);
    std::vector<float> warm(kBlock * 2);
    for (int i = 0; i < 40; ++i) { r.glue.sync(r.bus); r.io.processBlock(nullptr, warm.data()); }

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> audioAllocs{0}, blocks{0};
    std::atomic<bool> nonFinite{false};
    std::thread audio([&] {
        std::vector<float> buf(kBlock * 2);
        const auto a0 = threadAllocCounts();
        while (!stop.load()) {
            r.io.processBlock(nullptr, buf.data());
            for (const float v : buf) if (!std::isfinite(v)) nonFinite = true;
            ++blocks;
        }
        const auto a1 = threadAllocCounts();
        audioAllocs = (a1.allocs - a0.allocs) + (a1.frees - a0.frees);
    });
    std::mt19937 rng(7);
    int swaps = 0;
    for (int i = 0; i < 200; ++i) {
        std::string payload = randomAnswer(rng);
        const auto p = parseArrangeEdit(payload);
        const ArrangeState next = p.ok ? applyArrangeEdit(start, p.edit) : start;
        r.put(next);              // AI proposal goes in
        r.glue.sync(r.bus);
        std::this_thread::sleep_for(std::chrono::microseconds(500));
        r.put(start);             // DISCARD
        r.glue.sync(r.bus);
        ++swaps;
    }
    stop = true;
    audio.join();
    check(audioAllocs.load() == 0 && blocks.load() > 50 && !nonFinite.load(),
          "Arranger.Engine: 200 AI proposals in and out during playback -> 0 audio-thread allocations, no NaN/Inf",
          std::to_string(blocks.load()) + " audio blocks, " + std::to_string(audioAllocs.load()) + " allocations");
}

} // namespace

void runArrangerGates() {
    gate_Json_Strictness();
    gate_Firewall_Repairs();
    gate_Fuzz_TenThousand();
    gate_Ollama_LocalOnly();
    gate_Session_KeepDiscard();
    gate_Ollama_RealSocket();
    gate_Claude_ProcessRunner();
    gate_Claude_Client();
    gate_Claude_Session();
    gate_Engine_ProposalAudibleAndDiscardExact();
    gate_Engine_AudioThreadNoAllocWhileAiEdits();
}

} // namespace hem::test
