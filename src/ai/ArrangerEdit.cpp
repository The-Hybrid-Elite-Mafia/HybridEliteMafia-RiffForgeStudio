#include "ai/ArrangerEdit.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <tuple>
#include <utility>

namespace hem::ai {

using hem::midi::BeatPattern;
using hem::midi::DrumLane;
using hem::midi::Note;
using L = ArrangeLimits;

// ---------------------------------------------------------------------------
// Comparisons
// ---------------------------------------------------------------------------

bool sameNotes(const std::vector<Note>& a, const std::vector<Note>& b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const Note& x = a[i];
        const Note& y = b[i];
        if (x.startTick != y.startTick || x.lengthTicks != y.lengthTicks || x.pitch != y.pitch ||
            x.velocity != y.velocity || x.channel != y.channel)
            return false;
    }
    return true;
}

bool sameBeat(const BeatPattern& a, const BeatPattern& b) noexcept {
    if (a.swing() != b.swing()) return false;
    for (int l = 0; l < hem::midi::kDrumLanes; ++l) {
        const auto& ra = a.row(static_cast<DrumLane>(l));
        const auto& rb = b.row(static_cast<DrumLane>(l));
        if (ra.midiNote != rb.midiNote || ra.muted != rb.muted || ra.solo != rb.solo) return false;
        for (int s = 0; s < hem::midi::kStepCount; ++s) {
            const auto& sa = ra.steps[static_cast<std::size_t>(s)];
            const auto& sb = rb.steps[static_cast<std::size_t>(s)];
            if (sa.on != sb.on || sa.velocity != sb.velocity || sa.probability != sb.probability ||
                sa.roll != sb.roll)
                return false;
        }
    }
    return true;
}

bool sameState(const ArrangeState& a, const ArrangeState& b) noexcept {
    return sameNotes(a.roll, b.roll) && sameBeat(a.beat, b.beat);
}

bool ArrangeEdit::changesSomething() const noexcept {
    if (rollAction != RollAction::Keep) return true;
    if (beatReplace)
        for (const auto& l : lanes)
            if (l.present) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Lane names
// ---------------------------------------------------------------------------

std::string_view laneKey(DrumLane lane) noexcept {
    switch (lane) {
    case DrumLane::Deep808Sub:   return "808";
    case DrumLane::TrapHiHats:   return "hats";
    case DrumLane::BanjoRoll:    return "banjo";
    case DrumLane::SlideGtrPerc: return "slide";
    case DrumLane::FiddleChop:   return "fiddle";
    default:                     return "";
    }
}

std::optional<DrumLane> laneFromName(std::string_view name) noexcept {
    std::string n;
    for (const char c : name) {
        if (c >= 'A' && c <= 'Z') n.push_back(static_cast<char>(c - 'A' + 'a'));
        else if (c != ' ' && c != '_' && c != '-') n.push_back(c);
    }
    if (n == "808" || n == "sub" || n == "808sub" || n == "deep808sub" || n == "bass") return DrumLane::Deep808Sub;
    if (n == "hats" || n == "hat" || n == "hihat" || n == "hihats" || n == "traphihats") return DrumLane::TrapHiHats;
    if (n == "banjo" || n == "banjoroll") return DrumLane::BanjoRoll;
    if (n == "slide" || n == "slidegtr" || n == "slideguitar" || n == "slidegtrperc") return DrumLane::SlideGtrPerc;
    if (n == "fiddle" || n == "fiddlechop") return DrumLane::FiddleChop;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Reading the reply
// ---------------------------------------------------------------------------

std::string extractJsonObject(std::string_view t) {
    // Drop a reasoning block some local models print first.
    std::string s(t);
    for (;;) {
        const auto a = s.find("<think>");
        if (a == std::string::npos) break;
        const auto b = s.find("</think>", a);
        if (b == std::string::npos) { s.erase(a); break; }
        s.erase(a, b + 8 - a);
    }
    // From the first '{' to its matching '}' (string-aware), so a sentence
    // or ``` fence around the object is ignored.
    const auto first = s.find('{');
    if (first == std::string::npos) return {};
    int depth = 0;
    bool inStr = false, esc = false;
    for (std::size_t i = first; i < s.size(); ++i) {
        const char c = s[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') inStr = true;
        else if (c == '{') ++depth;
        else if (c == '}') {
            if (--depth == 0) return s.substr(first, i - first + 1);
        }
    }
    return s.substr(first);   // unbalanced: let the strict parser say why
}

namespace {

// A JSON number as a whole number inside [lo, hi], or nullopt if it is not
// a number or is far outside any sane range. Rounds to nearest.
std::optional<long long> wholeNumber(const json::Value* v) {
    if (!v || !v->isNumber()) return std::nullopt;
    const double d = v->asNumber();
    if (!std::isfinite(d) || std::fabs(d) > 1.0e9) return std::nullopt;
    return static_cast<long long>(std::llround(d));
}

std::optional<double> realNumber(const json::Value* v) {
    if (!v || !v->isNumber()) return std::nullopt;
    const double d = v->asNumber();
    if (!std::isfinite(d) || std::fabs(d) > 1.0e9) return std::nullopt;
    return d;
}

std::string cleanReply(const std::string& in) {
    std::string out;
    for (const char c : in) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u == '\n' || u == '\t') out.push_back(' ');
        else if (u >= 0x20 && u != 0x7F) out.push_back(c);
        if (out.size() >= L::kMaxReplyChars) break;
    }
    return out;
}

// One note from the reply. Accepts {"start","length"} in ticks, or
// {"bar","beat","beats"} (bar and beat count from 1; beat may be
// fractional). Returns nullopt (with a warning) if it cannot be repaired.
std::optional<Note> readNote(const json::Value& v, std::size_t idx, std::vector<std::string>& warn) {
    auto w = [&](const std::string& what) {
        warn.push_back("note " + std::to_string(idx + 1) + ": " + what);
    };
    if (!v.isObject()) { w("not an object, dropped"); return std::nullopt; }

    // Start.
    long long start = 0;
    if (auto s = wholeNumber(v.find("start"))) {
        start = *s;
    } else if (auto bar = realNumber(v.find("bar"))) {
        const double beat = realNumber(v.find("beat")).value_or(1.0);
        const double t = (*bar - 1.0) * L::kTicksPerBar + (beat - 1.0) * hem::midi::kTicksPerQuarter;
        if (!std::isfinite(t) || std::fabs(t) > 1.0e9) { w("bad bar/beat, dropped"); return std::nullopt; }
        start = std::llround(t);
    } else {
        w("no start time, dropped");
        return std::nullopt;
    }
    if (start < 0)            { w("starts before bar 1, dropped"); return std::nullopt; }
    if (start >= L::kMaxTicks) { w("starts after bar 8, dropped"); return std::nullopt; }

    // Length.
    long long len = hem::midi::kTicksPerQuarter;
    if (auto l = wholeNumber(v.find("length"))) {
        len = *l;
    } else if (auto b = realNumber(v.find("beats"))) {
        len = std::llround(*b * hem::midi::kTicksPerQuarter);
    } else {
        w("no length, using 1 beat");
    }
    if (len < L::kMinNoteTicks) { w("too short, set to 1/64 note"); len = L::kMinNoteTicks; }
    if (start + len > L::kMaxTicks) { w("ran past bar 8, shortened"); len = L::kMaxTicks - start; }

    // Pitch.
    auto p = wholeNumber(v.find("pitch"));
    if (!p) { w("no pitch, dropped"); return std::nullopt; }
    if (*p < L::kMinPitch || *p > L::kMaxPitch) { w("pitch outside 0..127, dropped"); return std::nullopt; }

    // Velocity.
    long long vel = 100;
    if (const json::Value* vv = v.find("velocity")) {
        if (auto q = wholeNumber(vv)) {
            vel = *q;
            if (vel < L::kMinVelocity || vel > L::kMaxVelocity) {
                w("velocity clamped to 1..127");
                vel = std::clamp<long long>(vel, L::kMinVelocity, L::kMaxVelocity);
            }
        } else {
            w("bad velocity, using 100");
        }
    }

    Note n;
    n.startTick   = static_cast<std::int32_t>(start);
    n.lengthTicks = static_cast<std::int32_t>(len);
    n.pitch       = static_cast<std::uint8_t>(*p);
    n.velocity    = static_cast<std::uint8_t>(vel);
    n.channel     = 0;
    return n;
}

// Sort by start then pitch; a second note at the same start and pitch
// replaces the first (the AI sent it twice).
void tidyNotes(std::vector<Note>& notes, std::vector<std::string>& warn) {
    std::map<std::pair<std::int32_t, int>, Note> byKey;
    for (const Note& n : notes) {
        const auto key = std::make_pair(n.startTick, static_cast<int>(n.pitch));
        if (byKey.count(key)) warn.push_back("duplicate note at the same time and pitch merged");
        byKey[key] = n;
    }
    notes.clear();
    for (auto& kv : byKey) notes.push_back(kv.second);
    if (notes.size() > L::kMaxNotes) {
        warn.push_back("more than " + std::to_string(L::kMaxNotes) + " notes, the rest dropped");
        notes.resize(L::kMaxNotes);
    }
}

void readRoll(const json::Value& roll, ArrangeEdit& e) {
    if (!roll.isObject()) { e.warnings.push_back("roll: not an object, ignored"); return; }
    std::string action = "replace";
    if (const json::Value* a = roll.find("action")) {
        if (!a->isString()) { e.warnings.push_back("roll: bad action, roll left alone"); return; }
        action = a->asString();
    }
    if (action == "keep" || action == "none") { e.rollAction = RollAction::Keep; return; }
    if (action == "clear") { e.rollAction = RollAction::Clear; return; }
    if (action != "replace" && action != "add") {
        e.warnings.push_back("roll: unknown action '" + action.substr(0, 20) + "', roll left alone");
        return;
    }
    const json::Value* notes = roll.find("notes");
    if (!notes || !notes->isArray()) {
        e.warnings.push_back("roll: no notes list, roll left alone");
        return;
    }
    // Do not even look at a runaway list past a generous bound.
    const std::size_t look = std::min<std::size_t>(notes->items().size(), L::kMaxNotes * 4);
    if (notes->items().size() > look) e.warnings.push_back("roll: very long notes list cut short");
    std::vector<Note> out;
    out.reserve(look);
    for (std::size_t i = 0; i < look; ++i)
        if (auto n = readNote(notes->items()[i], i, e.warnings)) out.push_back(*n);
    tidyNotes(out, e.warnings);
    if (out.empty() && action == "replace" && !notes->items().empty()) {
        e.warnings.push_back("roll: none of the notes could be used, roll left alone");
        return;
    }
    e.notes = std::move(out);
    e.rollAction = (action == "add") ? RollAction::Add : RollAction::Replace;
    if (e.rollAction == RollAction::Add && e.notes.empty()) e.rollAction = RollAction::Keep;
}

void readLane(const json::Value& v, std::string_view name, LaneEdit& out, std::vector<std::string>& warn) {
    const std::string tag = "beat " + std::string(name) + ": ";
    if (!v.isArray()) { warn.push_back(tag + "not a list of steps, lane left alone"); return; }
    LaneEdit le;
    le.present = true;
    le.velocity.fill(100);
    const std::size_t look = std::min<std::size_t>(v.items().size(), 256);
    for (std::size_t i = 0; i < look; ++i) {
        const json::Value& s = v.items()[i];
        std::optional<long long> step;
        long long vel = 100;
        if (s.isNumber()) {
            step = wholeNumber(&s);
        } else if (s.isObject()) {
            step = wholeNumber(s.find("step"));
            if (const json::Value* vv = s.find("velocity")) {
                if (auto q = wholeNumber(vv)) vel = std::clamp<long long>(*q, L::kMinVelocity, L::kMaxVelocity);
                else warn.push_back(tag + "bad velocity, using 100");
            }
        }
        if (!step) { warn.push_back(tag + "unreadable step dropped"); continue; }
        if (*step < 1 || *step > hem::midi::kStepCount) {
            warn.push_back(tag + "step " + std::to_string(*step) + " is outside 1..32, dropped");
            continue;
        }
        const auto k = static_cast<std::size_t>(*step - 1);
        le.on[k] = true;
        le.velocity[k] = static_cast<std::uint8_t>(vel);
    }
    out = le;
}

void readBeat(const json::Value& beat, ArrangeEdit& e) {
    if (!beat.isObject()) { e.warnings.push_back("beat: not an object, ignored"); return; }
    if (const json::Value* a = beat.find("action")) {
        if (a->isString() && (a->asString() == "keep" || a->asString() == "none")) return;
    }
    const json::Value* lanes = beat.find("lanes");
    if (!lanes || !lanes->isObject()) { e.warnings.push_back("beat: no lanes, beat left alone"); return; }
    for (const auto& m : lanes->members()) {
        const auto lane = laneFromName(m.first);
        if (!lane) { e.warnings.push_back("beat: unknown lane '" + m.first.substr(0, 20) + "' ignored"); continue; }
        readLane(m.second, laneKey(*lane), e.lanes[static_cast<std::size_t>(*lane)], e.warnings);
    }
    for (const auto& l : e.lanes)
        if (l.present) { e.beatReplace = true; break; }
}

} // namespace

EditParse checkArrangeEdit(const json::Value& root) {
    EditParse r;
    if (!root.isObject()) { r.error = "the AI's answer was not a JSON object"; return r; }
    ArrangeEdit e;
    if (const json::Value* rep = root.find("reply"))
        if (rep->isString()) e.reply = cleanReply(rep->asString());
    if (const json::Value* roll = root.find("roll")) readRoll(*roll, e);
    if (const json::Value* beat = root.find("beat")) readBeat(*beat, e);
    r.ok = true;
    r.edit = std::move(e);
    return r;
}

EditParse parseArrangeEdit(std::string_view replyText) {
    EditParse r;
    const std::string obj = extractJsonObject(replyText);
    if (obj.empty()) { r.error = "the AI did not answer with JSON"; return r; }
    const auto pr = json::parse(obj);
    if (!pr.ok) { r.error = "the AI's JSON was broken (" + pr.error + ")"; return r; }
    return checkArrangeEdit(pr.value);
}

// ---------------------------------------------------------------------------
// Applying and describing
// ---------------------------------------------------------------------------

ArrangeState applyArrangeEdit(const ArrangeState& before, const ArrangeEdit& edit) {
    ArrangeState after = before;
    switch (edit.rollAction) {
    case RollAction::Keep:    break;
    case RollAction::Clear:   after.roll.clear(); break;
    case RollAction::Replace: after.roll = edit.notes; break;
    case RollAction::Add: {
        std::vector<std::string> ignored;
        std::vector<Note> merged = before.roll;
        merged.insert(merged.end(), edit.notes.begin(), edit.notes.end());
        tidyNotes(merged, ignored);
        after.roll = std::move(merged);
        break;
    }
    }
    if (edit.beatReplace) {
        for (int l = 0; l < hem::midi::kDrumLanes; ++l) {
            const LaneEdit& le = edit.lanes[static_cast<std::size_t>(l)];
            if (!le.present) continue;
            auto& row = after.beat.row(static_cast<DrumLane>(l));
            for (int s = 0; s < hem::midi::kStepCount; ++s) {
                auto& st = row.steps[static_cast<std::size_t>(s)];
                st.on = le.on[static_cast<std::size_t>(s)];
                if (st.on) st.velocity = le.velocity[static_cast<std::size_t>(s)];
            }
        }
    }
    return after;
}

std::string describeChange(const ArrangeState& before, const ArrangeState& after) {
    std::string out;
    // Notes: count how many of the old notes are gone and how many are new.
    auto key = [](const Note& n) {
        return std::make_tuple(n.startTick, n.lengthTicks, static_cast<int>(n.pitch), static_cast<int>(n.velocity));
    };
    std::multiset<std::tuple<std::int32_t, std::int32_t, int, int>> a, b;
    for (const auto& n : before.roll) a.insert(key(n));
    for (const auto& n : after.roll)  b.insert(key(n));
    // Multiset difference both ways: what is only in `after` came in, what
    // is only in `before` went out.
    auto bb = b;
    for (const auto& k : a) { auto it = bb.find(k); if (it != bb.end()) bb.erase(it); }
    auto aa = a;
    for (const auto& k : b) { auto it = aa.find(k); if (it != aa.end()) aa.erase(it); }
    const int added   = static_cast<int>(bb.size());
    const int removed = static_cast<int>(aa.size());
    if (added || removed)
        out += "Piano roll: " + std::to_string(added) + " note(s) in, " + std::to_string(removed) +
               " out (" + std::to_string(after.roll.size()) + " total).";
    std::string beat;
    for (int l = 0; l < hem::midi::kDrumLanes; ++l) {
        const auto& ra = before.beat.row(static_cast<DrumLane>(l));
        const auto& rb = after.beat.row(static_cast<DrumLane>(l));
        int changed = 0, count = 0;
        for (int s = 0; s < hem::midi::kStepCount; ++s) {
            const auto& sa = ra.steps[static_cast<std::size_t>(s)];
            const auto& sb = rb.steps[static_cast<std::size_t>(s)];
            if (sa.on != sb.on || (sb.on && sa.velocity != sb.velocity)) ++changed;
            if (sb.on) ++count;
        }
        if (changed) {
            if (!beat.empty()) beat += ", ";
            beat += std::string(laneKey(static_cast<DrumLane>(l))) + " " + std::to_string(changed) +
                    " step(s) changed (" + std::to_string(count) + " on)";
        }
    }
    if (!beat.empty()) {
        if (!out.empty()) out += "  ";
        out += "Beat: " + beat + ".";
    }
    if (out.empty()) out = "No change.";
    return out;
}

std::string stateToJson(const ArrangeState& s) {
    json::Value root = json::Value::makeObject();
    json::Value notes = json::Value::makeArray();
    for (const auto& n : s.roll) {
        json::Value o = json::Value::makeObject();
        o.set("start", json::Value::makeNumber(n.startTick));
        o.set("length", json::Value::makeNumber(n.lengthTicks));
        o.set("pitch", json::Value::makeNumber(n.pitch));
        o.set("velocity", json::Value::makeNumber(n.velocity));
        notes.push(std::move(o));
    }
    json::Value roll = json::Value::makeObject();
    roll.set("notes", std::move(notes));
    root.set("roll", std::move(roll));

    json::Value lanes = json::Value::makeObject();
    for (int l = 0; l < hem::midi::kDrumLanes; ++l) {
        const auto& row = s.beat.row(static_cast<DrumLane>(l));
        json::Value steps = json::Value::makeArray();
        for (int k = 0; k < hem::midi::kStepCount; ++k) {
            const auto& st = row.steps[static_cast<std::size_t>(k)];
            if (!st.on) continue;
            json::Value o = json::Value::makeObject();
            o.set("step", json::Value::makeNumber(k + 1));
            o.set("velocity", json::Value::makeNumber(st.velocity));
            steps.push(std::move(o));
        }
        lanes.set(std::string(laneKey(static_cast<DrumLane>(l))), std::move(steps));
    }
    json::Value beat = json::Value::makeObject();
    beat.set("lanes", std::move(lanes));
    root.set("beat", std::move(beat));
    return json::write(root);
}

} // namespace hem::ai
