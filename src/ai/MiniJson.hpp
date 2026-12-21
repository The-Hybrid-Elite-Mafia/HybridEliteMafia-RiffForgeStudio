#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hem::ai::json {

// A small, strict JSON reader/writer (RFC 8259) for talking to the local
// Ollama server. Nothing here runs on the audio thread.
//
// Strictness: no comments, no trailing commas, no NaN/Infinity literals,
// no leading zeros, no raw control characters in strings, numbers that
// overflow a double are rejected. Nesting is capped (kMaxDepth) and input
// size is capped (kMaxBytes) so a hostile or broken reply cannot exhaust
// the stack or memory.
class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Value() = default;
    static Value makeNull()                 { return Value(); }
    static Value makeBool(bool b)           { Value v; v.type_ = Type::Bool; v.b_ = b; return v; }
    static Value makeNumber(double d)       { Value v; v.type_ = Type::Number; v.n_ = d; return v; }
    static Value makeString(std::string s)  { Value v; v.type_ = Type::String; v.s_ = std::move(s); return v; }
    static Value makeArray()                { Value v; v.type_ = Type::Array; return v; }
    static Value makeObject()               { Value v; v.type_ = Type::Object; return v; }

    Type type() const noexcept { return type_; }
    bool isNull()   const noexcept { return type_ == Type::Null; }
    bool isBool()   const noexcept { return type_ == Type::Bool; }
    bool isNumber() const noexcept { return type_ == Type::Number; }
    bool isString() const noexcept { return type_ == Type::String; }
    bool isArray()  const noexcept { return type_ == Type::Array; }
    bool isObject() const noexcept { return type_ == Type::Object; }

    bool               asBool()   const noexcept { return b_; }
    double             asNumber() const noexcept { return n_; }
    const std::string& asString() const noexcept { return s_; }

    const std::vector<Value>& items() const noexcept { return arr_; }
    std::vector<Value>&       items()       noexcept { return arr_; }
    // Object members in the order they appeared (duplicate keys: the last
    // one wins for find(), as most JSON readers do).
    const std::vector<std::pair<std::string, Value>>& members() const noexcept { return obj_; }

    void push(Value v) { arr_.push_back(std::move(v)); }
    void set(std::string key, Value v);

    // Object lookup; nullptr if this is not an object or the key is absent.
    const Value* find(std::string_view key) const noexcept;

private:
    Type   type_ = Type::Null;
    bool   b_ = false;
    double n_ = 0.0;
    std::string s_;
    std::vector<Value> arr_;
    std::vector<std::pair<std::string, Value>> obj_;
};

inline constexpr int         kMaxDepth = 64;
inline constexpr std::size_t kMaxBytes = 4u * 1024u * 1024u;

struct ParseResult {
    bool        ok = false;
    Value       value;
    std::string error;       // what was wrong, with the byte offset
};

ParseResult parse(std::string_view text);

// Serialise. Numbers that are whole and fit in 2^53 print without a
// decimal point; non-finite numbers (which parse() never produces) print
// as null so the output is always valid JSON.
std::string write(const Value& v);

// Quote and escape a string for JSON.
std::string quote(std::string_view s);

} // namespace hem::ai::json
