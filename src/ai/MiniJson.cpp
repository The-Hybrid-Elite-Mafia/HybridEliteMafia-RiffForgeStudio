#include "ai/MiniJson.hpp"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace hem::ai::json {

void Value::set(std::string key, Value v) {
    for (auto& m : obj_) {
        if (m.first == key) { m.second = std::move(v); return; }
    }
    obj_.emplace_back(std::move(key), std::move(v));
}

const Value* Value::find(std::string_view key) const noexcept {
    if (type_ != Type::Object) return nullptr;
    const Value* hit = nullptr;
    for (const auto& m : obj_)
        if (m.first == key) hit = &m.second;   // last duplicate wins
    return hit;
}

namespace {

class Parser {
public:
    explicit Parser(std::string_view t) : t_(t) {}

    ParseResult run() {
        ParseResult r;
        if (t_.size() > kMaxBytes) { r.error = "reply too large"; return r; }
        skipWs();
        Value v;
        if (!parseValue(v, 0)) { r.error = err_ + " at byte " + std::to_string(pos_); return r; }
        skipWs();
        if (pos_ != t_.size()) { r.error = "extra text after JSON at byte " + std::to_string(pos_); return r; }
        r.ok = true;
        r.value = std::move(v);
        return r;
    }

private:
    bool fail(const char* what) { if (err_.empty()) err_ = what; return false; }

    void skipWs() {
        while (pos_ < t_.size()) {
            const char c = t_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
            else break;
        }
    }

    bool literal(std::string_view word) {
        if (t_.substr(pos_, word.size()) != word) return fail("bad literal");
        pos_ += word.size();
        return true;
    }

    bool parseValue(Value& out, int depth) {
        if (depth > kMaxDepth) return fail("nested too deep");
        if (pos_ >= t_.size()) return fail("unexpected end");
        const char c = t_[pos_];
        switch (c) {
        case '{': return parseObject(out, depth);
        case '[': return parseArray(out, depth);
        case '"': { std::string s; if (!parseString(s)) return false; out = Value::makeString(std::move(s)); return true; }
        case 't': if (!literal("true"))  return false; out = Value::makeBool(true);  return true;
        case 'f': if (!literal("false")) return false; out = Value::makeBool(false); return true;
        case 'n': if (!literal("null"))  return false; out = Value::makeNull();      return true;
        default:
            if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
            return fail("unexpected character");
        }
    }

    bool parseObject(Value& out, int depth) {
        ++pos_;  // {
        out = Value::makeObject();
        skipWs();
        if (pos_ < t_.size() && t_[pos_] == '}') { ++pos_; return true; }
        for (;;) {
            skipWs();
            if (pos_ >= t_.size() || t_[pos_] != '"') return fail("expected key");
            std::string key;
            if (!parseString(key)) return false;
            skipWs();
            if (pos_ >= t_.size() || t_[pos_] != ':') return fail("expected ':'");
            ++pos_;
            skipWs();
            Value v;
            if (!parseValue(v, depth + 1)) return false;
            out.set(std::move(key), std::move(v));
            skipWs();
            if (pos_ >= t_.size()) return fail("unexpected end in object");
            if (t_[pos_] == ',') { ++pos_; continue; }
            if (t_[pos_] == '}') { ++pos_; return true; }
            return fail("expected ',' or '}'");
        }
    }

    bool parseArray(Value& out, int depth) {
        ++pos_;  // [
        out = Value::makeArray();
        skipWs();
        if (pos_ < t_.size() && t_[pos_] == ']') { ++pos_; return true; }
        for (;;) {
            skipWs();
            Value v;
            if (!parseValue(v, depth + 1)) return false;
            out.push(std::move(v));
            skipWs();
            if (pos_ >= t_.size()) return fail("unexpected end in array");
            if (t_[pos_] == ',') { ++pos_; continue; }
            if (t_[pos_] == ']') { ++pos_; return true; }
            return fail("expected ',' or ']'");
        }
    }

    static int hexVal(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    bool read4Hex(unsigned& cp) {
        if (pos_ + 4 > t_.size()) return fail("short \\u escape");
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            const int h = hexVal(t_[pos_ + static_cast<std::size_t>(i)]);
            if (h < 0) return fail("bad \\u escape");
            cp = cp * 16u + static_cast<unsigned>(h);
        }
        pos_ += 4;
        return true;
    }

    static void appendUtf8(std::string& s, unsigned cp) {
        if (cp < 0x80) {
            s.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            s.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            s.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            s.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            s.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parseString(std::string& out) {
        ++pos_;  // opening quote
        for (;;) {
            if (pos_ >= t_.size()) return fail("unterminated string");
            const unsigned char c = static_cast<unsigned char>(t_[pos_]);
            if (c == '"') { ++pos_; return true; }
            if (c < 0x20) return fail("control character in string");
            if (c != '\\') { out.push_back(static_cast<char>(c)); ++pos_; continue; }
            ++pos_;
            if (pos_ >= t_.size()) return fail("unterminated escape");
            const char e = t_[pos_++];
            switch (e) {
            case '"':  out.push_back('"');  break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/');  break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u': {
                unsigned cp = 0;
                if (!read4Hex(cp)) return false;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (pos_ + 2 > t_.size() || t_[pos_] != '\\' || t_[pos_ + 1] != 'u')
                        return fail("lone high surrogate");
                    pos_ += 2;
                    unsigned lo = 0;
                    if (!read4Hex(lo)) return false;
                    if (lo < 0xDC00 || lo > 0xDFFF) return fail("bad low surrogate");
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return fail("lone low surrogate");
                }
                appendUtf8(out, cp);
                break;
            }
            default: return fail("bad escape");
            }
        }
    }

    bool parseNumber(Value& out) {
        const std::size_t start = pos_;
        if (t_[pos_] == '-') ++pos_;
        if (pos_ >= t_.size()) return fail("bad number");
        if (t_[pos_] == '0') {
            ++pos_;
            if (pos_ < t_.size() && t_[pos_] >= '0' && t_[pos_] <= '9') return fail("leading zero");
        } else if (t_[pos_] >= '1' && t_[pos_] <= '9') {
            while (pos_ < t_.size() && t_[pos_] >= '0' && t_[pos_] <= '9') ++pos_;
        } else {
            return fail("bad number");
        }
        if (pos_ < t_.size() && t_[pos_] == '.') {
            ++pos_;
            if (pos_ >= t_.size() || t_[pos_] < '0' || t_[pos_] > '9') return fail("bad fraction");
            while (pos_ < t_.size() && t_[pos_] >= '0' && t_[pos_] <= '9') ++pos_;
        }
        if (pos_ < t_.size() && (t_[pos_] == 'e' || t_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < t_.size() && (t_[pos_] == '+' || t_[pos_] == '-')) ++pos_;
            if (pos_ >= t_.size() || t_[pos_] < '0' || t_[pos_] > '9') return fail("bad exponent");
            while (pos_ < t_.size() && t_[pos_] >= '0' && t_[pos_] <= '9') ++pos_;
        }
        const std::string num(t_.substr(start, pos_ - start));
        errno = 0;
        char* end = nullptr;
        const double d = std::strtod(num.c_str(), &end);
        if (end != num.c_str() + num.size()) return fail("bad number");
        if (!std::isfinite(d)) return fail("number out of range");
        out = Value::makeNumber(d);
        return true;
    }

    std::string_view t_;
    std::size_t      pos_ = 0;
    std::string      err_;
};

void writeTo(std::string& o, const Value& v) {
    switch (v.type()) {
    case Value::Type::Null:   o += "null"; break;
    case Value::Type::Bool:   o += v.asBool() ? "true" : "false"; break;
    case Value::Type::Number: {
        const double d = v.asNumber();
        if (!std::isfinite(d)) { o += "null"; break; }
        if (d == std::floor(d) && std::fabs(d) < 9007199254740992.0) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(d));
            o += buf;
        } else {
            char buf[40];
            std::snprintf(buf, sizeof buf, "%.17g", d);
            o += buf;
        }
        break;
    }
    case Value::Type::String: o += quote(v.asString()); break;
    case Value::Type::Array: {
        o.push_back('[');
        bool first = true;
        for (const auto& it : v.items()) {
            if (!first) o.push_back(',');
            first = false;
            writeTo(o, it);
        }
        o.push_back(']');
        break;
    }
    case Value::Type::Object: {
        o.push_back('{');
        bool first = true;
        for (const auto& m : v.members()) {
            if (!first) o.push_back(',');
            first = false;
            o += quote(m.first);
            o.push_back(':');
            writeTo(o, m.second);
        }
        o.push_back('}');
        break;
    }
    }
}

} // namespace

ParseResult parse(std::string_view text) {
    return Parser(text).run();
}

std::string write(const Value& v) {
    std::string o;
    writeTo(o, v);
    return o;
}

std::string quote(std::string_view s) {
    std::string o;
    o.reserve(s.size() + 2);
    o.push_back('"');
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n";  break;
        case '\r': o += "\\r";  break;
        case '\t': o += "\\t";  break;
        case '\b': o += "\\b";  break;
        case '\f': o += "\\f";  break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
                o += buf;
            } else {
                o.push_back(ch);
            }
        }
    }
    o.push_back('"');
    return o;
}

} // namespace hem::ai::json
