// Minimal, self-contained JSON value parser/serializer for the water-hammer
// service.  No third-party dependencies: the C++ bench link and the container
// image only need the standard library and POSIX sockets.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace whjson {

enum class Type { Null, Bool, Number, String, Array, Object };

struct Value {
    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    bool integerLiteral = false;  // render Number as an integer (counts, sizes)
    std::string string;
    std::vector<Value> array;
    std::map<std::string, Value> object;  // sorted keys -> stable output

    Value() = default;
    Value(bool b) : type(Type::Bool), boolean(b) {}
    Value(double n) : type(Type::Number), number(n) {}
    Value(int n) : type(Type::Number), number((double)n) {}
    Value(int64_t n) : type(Type::Number), number((double)n) {}
    Value(const char* s) : type(Type::String), string(s ? s : "") {}
    Value(const std::string& s) : type(Type::String), string(s) {}

    // Integer-valued response field rendered without a decimal point.
    static Value integer(int64_t n) {
        Value v((double)n);
        v.integerLiteral = true;
        return v;
    }

    bool isObject() const { return type == Type::Object; }
    bool isArray() const { return type == Type::Array; }
    bool isString() const { return type == Type::String; }
    bool isNumber() const { return type == Type::Number; }
    bool isBool() const { return type == Type::Bool; }
    bool isNull() const { return type == Type::Null; }

    const Value* find(const std::string& key) const {
        if (!isObject()) return nullptr;
        auto it = object.find(key);
        return it == object.end() ? nullptr : &it->second;
    }
    Value* find(const std::string& key) {
        if (!isObject()) return nullptr;
        auto it = object.find(key);
        return it == object.end() ? nullptr : &it->second;
    }

    // Accepts JSON numbers and numeric strings (the original Python API
    // accepted both via float(...)).  Returns false when absent/unparseable.
    bool asNumber(double& out) const {
        if (isNumber()) {
            out = number;
            return std::isfinite(out);
        }
        if (isString()) {
            const char* p = string.c_str();
            char* end = nullptr;
            double v = std::strtod(p, &end);
            if (end == p) return false;
            while (end && *end) {
                if (*end != ' ' && *end != '\t' && *end != '\r' && *end != '\n')
                    return false;
                ++end;
            }
            if (!std::isfinite(v)) return false;
            out = v;
            return true;
        }
        return false;
    }

    bool asBool(bool& out) const {
        if (isBool()) { out = boolean; return true; }
        if (isString()) {
            if (string == "true") { out = true; return true; }
            if (string == "false") { out = false; return true; }
        }
        if (isNumber()) { out = number != 0.0; return true; }
        return false;
    }

    std::string dump() const;
    static Value parse(const std::string& text, std::string* error = nullptr);
};

// Shortest-ish round-trippable decimal rendering, JSON safe (integer values
// get a ".0" suffix so consumers never mistake them for something else).
inline std::string formatDouble(double x) {
    if (std::isnan(x)) return "null";
    if (std::isinf(x)) return x < 0 ? "-1e999" : "1e999";
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "%.17g", x);
    std::string s(buf, (size_t)(n > 0 ? n : 0));
    if (s.find_first_of(".eE") == std::string::npos) s += ".0";
    return s;
}

inline std::string escapeString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    out.push_back('"');
    for (unsigned char ch : s) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char hex[8];
                    std::snprintf(hex, sizeof(hex), "\\u%04x", ch);
                    out += hex;
                } else {
                    out.push_back((char)ch);
                }
        }
    }
    out.push_back('"');
    return out;
}

inline std::string Value::dump() const {
    std::string out;
    switch (type) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += boolean ? "true" : "false"; break;
        case Type::Number:
            if (integerLiteral) out += std::to_string((int64_t)number);
            else out += formatDouble(number);
            break;
        case Type::String: out += escapeString(string); break;
        case Type::Array: {
            out.push_back('[');
            for (size_t i = 0; i < array.size(); ++i) {
                if (i) out.push_back(',');
                out += array[i].dump();
            }
            out.push_back(']');
            break;
        }
        case Type::Object: {
            out.push_back('{');
            bool first = true;
            for (const auto& kv : object) {
                if (!first) out.push_back(',');
                first = false;
                out += escapeString(kv.first);
                out.push_back(':');
                out += kv.second.dump();
            }
            out.push_back('}');
            break;
        }
    }
    return out;
}

namespace detail {

struct Parser {
    const std::string& s;
    size_t pos = 0;
    std::string err;

    explicit Parser(const std::string& text) : s(text) {}

    void fail(const std::string& m) {
        if (err.empty()) err = "JSON parse error at offset " + std::to_string(pos) + ": " + m;
    }

    void skipWs() {
        while (pos < s.size()) {
            char c = s[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos;
            else break;
        }
    }

    bool consume(char c) {
        skipWs();
        if (pos < s.size() && s[pos] == c) { ++pos; return true; }
        return false;
    }

    bool parseValue(Value& v) {
        skipWs();
        if (pos >= s.size()) { fail("unexpected end of input"); return false; }
        char c = s[pos];
        if (c == '{') return parseObject(v);
        if (c == '[') return parseArray(v);
        if (c == '"') { std::string str; if (!parseString(str)) return false; v = Value(str); return true; }
        if (c == 't') return parseLiteral("true", Value(true));
        if (c == 'f') return parseLiteral("false", Value(false));
        if (c == 'n') return parseLiteral("null", Value());
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(v);
        fail("unexpected character");
        return false;
    }

    bool parseLiteral(const char* lit, Value v) {
        size_t len = std::strlen(lit);
        if (s.compare(pos, len, lit) != 0) { fail("invalid literal"); return false; }
        pos += len;
        v = std::move(v);
        return true;
    }

    bool parseString(std::string& out) {
        if (s[pos] != '"') { fail("expected string"); return false; }
        ++pos;
        while (pos < s.size()) {
            unsigned char c = (unsigned char)s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= s.size()) { fail("bad escape"); return false; }
                char e = s[pos++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        unsigned cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            if (pos >= s.size()) { fail("bad \\u escape"); return false; }
                            char h = s[pos++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                            else { fail("bad hex digit in \\u"); return false; }
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            // high surrogate: expect \uXXXX low surrogate
                            if (pos + 6 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                                pos += 2;
                                unsigned lo = 0;
                                for (int i = 0; i < 4; ++i) {
                                    char h = s[pos++];
                                    lo <<= 4;
                                    if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                                    else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                                    else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                                    else { fail("bad low surrogate"); return false; }
                                }
                                if (lo < 0xDC00 || lo > 0xDFFF) { fail("bad surrogate pair"); return false; }
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            } else {
                                fail("missing low surrogate"); return false;
                            }
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default: fail("unknown escape"); return false;
                }
            } else {
                out.push_back((char)c);
            }
        }
        fail("unterminated string");
        return false;
    }

    static void appendUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) out.push_back((char)cp);
        else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }

    bool parseNumber(Value& v) {
        size_t start = pos;
        if (s[pos] == '-') ++pos;
        while (pos < s.size()) {
            char c = s[pos];
            if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-')
                ++pos;
            else break;
        }
        std::string token = s.substr(start, pos - start);
        char* end = nullptr;
        double d = std::strtod(token.c_str(), &end);
        if (end == token.c_str() || (end && *end != '\0') || !std::isfinite(d)) {
            fail("invalid number " + token);
            return false;
        }
        v = Value(d);
        return true;
    }

    bool parseObject(Value& v) {
        v = Value();
        v.type = Type::Object;
        ++pos;  // '{'
        skipWs();
        if (consume('}')) return true;
        while (true) {
            skipWs();
            if (pos >= s.size() || s[pos] != '"') { fail("expected string key"); return false; }
            std::string key;
            if (!parseString(key)) return false;
            if (!consume(':')) { fail("expected ':'"); return false; }
            Value val;
            if (!parseValue(val)) return false;
            v.object[key] = std::move(val);
            skipWs();
            if (pos >= s.size()) { fail("unterminated object"); return false; }
            if (s[pos] == ',') { ++pos; continue; }
            if (s[pos] == '}') { ++pos; return true; }
            fail("expected ',' or '}'");
            return false;
        }
    }

    bool parseArray(Value& v) {
        v = Value();
        v.type = Type::Array;
        ++pos;  // '['
        skipWs();
        if (consume(']')) return true;
        while (true) {
            Value val;
            if (!parseValue(val)) return false;
            v.array.push_back(std::move(val));
            skipWs();
            if (pos >= s.size()) { fail("unterminated array"); return false; }
            if (s[pos] == ',') { ++pos; continue; }
            if (s[pos] == ']') { ++pos; return true; }
            fail("expected ',' or ']'");
            return false;
        }
    }
};

}  // namespace detail

inline Value Value::parse(const std::string& text, std::string* error) {
    detail::Parser p(text);
    Value v;
    if (!p.parseValue(v)) {
        if (error) *error = p.err;
        return Value();
    }
    p.skipWs();
    if (p.pos != text.size()) {
        if (error) *error = "JSON parse error at offset " + std::to_string(p.pos) + ": trailing data";
        return Value();
    }
    return v;
}

}  // namespace whjson
