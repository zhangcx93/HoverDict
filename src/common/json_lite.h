#pragma once

#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace hoverdict {

// Minimal, strict, dependency-free RFC 8259 JSON DOM + parser + serializer.
class JsonValue {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue>;

    JsonValue() = default;
    JsonValue(std::nullptr_t) : type_(Type::Null) {}
    JsonValue(bool b) : type_(Type::Bool), boolVal_(b) {}
    JsonValue(int n) : type_(Type::Number), numVal_(static_cast<double>(n)) {}
    JsonValue(int64_t n) : type_(Type::Number), numVal_(static_cast<double>(n)) {}
    JsonValue(double n) : type_(Type::Number), numVal_(n) {}
    JsonValue(const char* s) : type_(Type::String), strVal_(s ? s : "") {}
    JsonValue(std::string s) : type_(Type::String), strVal_(std::move(s)) {}
    JsonValue(Array a) : type_(Type::Array), arrVal_(std::move(a)) {}
    JsonValue(Object o) : type_(Type::Object), objVal_(std::move(o)) {
        keyOrder_.reserve(objVal_.size());
        for (const auto& kv : objVal_) keyOrder_.push_back(kv.first);
    }

    static JsonValue object() { return JsonValue(Object{}); }
    static JsonValue array()  { return JsonValue(Array{}); }

    bool isNull() const   { return type_ == Type::Null; }
    bool isBool() const   { return type_ == Type::Bool; }
    bool isNumber() const { return type_ == Type::Number; }
    bool isString() const { return type_ == Type::String; }
    bool isArray() const  { return type_ == Type::Array; }
    bool isObject() const { return type_ == Type::Object; }

    bool asBool(bool def = false) const { return isBool() ? boolVal_ : def; }
    double asDouble(double def = 0.0) const { return isNumber() ? numVal_ : def; }
    int asInt(int def = 0) const { return isNumber() ? static_cast<int>(numVal_) : def; }
    const std::string& asString() const {
        static const std::string kEmpty;
        return isString() ? strVal_ : kEmpty;
    }
    std::string asStringOr(const std::string& def) const { return isString() ? strVal_ : def; }
    const Array& asArray() const {
        static const Array kEmpty;
        return isArray() ? arrVal_ : kEmpty;
    }
    const Object& asObject() const {
        static const Object kEmpty;
        return isObject() ? objVal_ : kEmpty;
    }
    Array& asArrayMut() {
        if (!isArray()) { type_ = Type::Array; arrVal_.clear(); }
        return arrVal_;
    }

    bool has(const std::string& key) const {
        return isObject() && objVal_.find(key) != objVal_.end();
    }

    const JsonValue& get(const std::string& key) const {
        static const JsonValue kNull;
        if (!isObject()) return kNull;
        auto it = objVal_.find(key);
        return it != objVal_.end() ? it->second : kNull;
    }

    JsonValue& operator[](const std::string& key) {
        if (!isObject()) { type_ = Type::Object; objVal_.clear(); keyOrder_.clear(); }
        auto it = objVal_.find(key);
        if (it == objVal_.end()) {
            keyOrder_.push_back(key);
            return objVal_[key];
        }
        return it->second;
    }

    void push_back(JsonValue v) {
        asArrayMut().push_back(std::move(v));
    }

    static bool parse(const std::string& input, JsonValue& out, std::string* err = nullptr) {
        Parser p(input);
        if (input.size() >= 3 &&
            static_cast<unsigned char>(input[0]) == 0xEF &&
            static_cast<unsigned char>(input[1]) == 0xBB &&
            static_cast<unsigned char>(input[2]) == 0xBF) {
            p.pos = 3;
        }
        p.skipWs();
        if (!p.parseValue(out)) {
            if (err) *err = p.error;
            return false;
        }
        p.skipWs();
        if (p.pos != input.size()) {
            if (err) *err = "Trailing characters after JSON value";
            return false;
        }
        return true;
    }

    std::string dump(int indent = -1) const {
        std::string out;
        dumpImpl(out, indent, 0);
        return out;
    }

private:
    Type type_ = Type::Null;
    bool boolVal_ = false;
    double numVal_ = 0.0;
    std::string strVal_;
    Array arrVal_;
    Object objVal_;
    std::vector<std::string> keyOrder_;

    JsonValue(Object o, std::vector<std::string> order)
        : type_(Type::Object), objVal_(std::move(o)), keyOrder_(std::move(order)) {}

    struct Parser {
        const std::string& s;
        size_t pos = 0;
        int depth = 0;
        std::string error;

        explicit Parser(const std::string& src) : s(src) {}

        void skipWs() {
            while (pos < s.size()) {
                char c = s[pos];
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos;
                else break;
            }
        }

        bool parseHex4(uint32_t& out) {
            if (pos + 4 > s.size()) { error = "Truncated \\u escape"; return false; }
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i) {
                char c = s[pos++];
                v <<= 4;
                if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
                else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
                else { error = "Invalid hex digit in \\u escape"; return false; }
            }
            out = v;
            return true;
        }

        bool parseString(std::string& out) {
            if (pos >= s.size() || s[pos] != '"') { error = "Expected '\"'"; return false; }
            ++pos;
            out.clear();
            while (pos < s.size()) {
                char c = s[pos++];
                if (c == '"') return true;
                if (c == '\\') {
                    if (pos >= s.size()) { error = "Unterminated escape"; return false; }
                    char e = s[pos++];
                    switch (e) {
                        case '"':  out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/':  out.push_back('/'); break;
                        case 'b':  out.push_back('\b'); break;
                        case 'f':  out.push_back('\f'); break;
                        case 'n':  out.push_back('\n'); break;
                        case 'r':  out.push_back('\r'); break;
                        case 't':  out.push_back('\t'); break;
                        case 'u': {
                            uint32_t cp = 0;
                            if (!parseHex4(cp)) return false;
                            if (cp >= 0xD800 && cp <= 0xDBFF) {
                                if (pos + 2 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                                    pos += 2;
                                    uint32_t low = 0;
                                    if (!parseHex4(low)) return false;
                                    if (low >= 0xDC00 && low <= 0xDFFF) {
                                        cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                                    }
                                }
                            }
                            encodeUtf8Codepoint(cp, out);
                            break;
                        }
                        default:
                            error = "Invalid escape sequence";
                            return false;
                    }
                } else {
                    out.push_back(c);
                }
            }
            error = "Unterminated string";
            return false;
        }

        bool parseNumber(JsonValue& out) {
            size_t start = pos;
            if (pos < s.size() && s[pos] == '-') ++pos;
            if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') {
                error = "Invalid number";
                return false;
            }
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            if (pos < s.size() && s[pos] == '.') {
                ++pos;
                while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            }
            if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
                ++pos;
                if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
                while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
            }
            std::string tok = s.substr(start, pos - start);
            char* endp = nullptr;
            double v = std::strtod(tok.c_str(), &endp);
            if (endp != tok.c_str() + tok.size()) {
                error = "Failed to parse number";
                return false;
            }
            out = JsonValue(v);
            return true;
        }

        bool parseValue(JsonValue& out) {
            if (++depth > 128) { error = "JSON nesting too deep"; return false; }
            skipWs();
            if (pos >= s.size()) { error = "Unexpected EOF"; return false; }
            char c = s[pos];
            bool ok = false;
            if (c == '"') {
                std::string str;
                ok = parseString(str);
                if (ok) out = JsonValue(std::move(str));
            } else if (c == '{') {
                ++pos;
                Object obj;
                std::vector<std::string> order;
                skipWs();
                if (pos < s.size() && s[pos] == '}') {
                    ++pos;
                    out = JsonValue(std::move(obj), std::move(order));
                    ok = true;
                } else {
                    while (true) {
                        skipWs();
                        std::string key;
                        if (!parseString(key)) { ok = false; break; }
                        skipWs();
                        if (pos >= s.size() || s[pos] != ':') { error = "Expected ':'"; ok = false; break; }
                        ++pos;
                        JsonValue val;
                        if (!parseValue(val)) { ok = false; break; }
                        if (obj.find(key) == obj.end()) order.push_back(key);
                        obj[std::move(key)] = std::move(val);
                        skipWs();
                        if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                        if (pos < s.size() && s[pos] == '}') { ++pos; out = JsonValue(std::move(obj), std::move(order)); ok = true; break; }
                        error = "Expected ',' or '}'";
                        ok = false;
                        break;
                    }
                }
            } else if (c == '[') {
                ++pos;
                Array arr;
                skipWs();
                if (pos < s.size() && s[pos] == ']') {
                    ++pos;
                    out = JsonValue(std::move(arr));
                    ok = true;
                } else {
                    while (true) {
                        JsonValue val;
                        if (!parseValue(val)) { ok = false; break; }
                        arr.push_back(std::move(val));
                        skipWs();
                        if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                        if (pos < s.size() && s[pos] == ']') { ++pos; out = JsonValue(std::move(arr)); ok = true; break; }
                        error = "Expected ',' or ']'";
                        ok = false;
                        break;
                    }
                }
            } else if (c == 't' && s.compare(pos, 4, "true") == 0) {
                pos += 4; out = JsonValue(true); ok = true;
            } else if (c == 'f' && s.compare(pos, 5, "false") == 0) {
                pos += 5; out = JsonValue(false); ok = true;
            } else if (c == 'n' && s.compare(pos, 4, "null") == 0) {
                pos += 4; out = JsonValue(nullptr); ok = true;
            } else if (c == '-' || (c >= '0' && c <= '9')) {
                ok = parseNumber(out);
            } else {
                error = "Unexpected character in JSON";
                ok = false;
            }
            --depth;
            return ok;
        }
    };

    static void dumpString(std::string& out, const std::string& s) {
        out.push_back('"');
        for (unsigned char c : s) {
            switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        out.push_back('"');
    }

    void dumpImpl(std::string& out, int indent, int level) const {
        auto nl = [&](int lvl) {
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<size_t>(indent * lvl), ' ');
            }
        };
        switch (type_) {
            case Type::Null: out += "null"; break;
            case Type::Bool: out += (boolVal_ ? "true" : "false"); break;
            case Type::Number: {
                if (std::isfinite(numVal_) && std::floor(numVal_) == numVal_ &&
                    std::fabs(numVal_) < 9007199254740992.0) {
                    char buf[32];
                    snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(numVal_));
                    out += buf;
                } else {
                    char buf[64];
                    snprintf(buf, sizeof(buf), "%.12g", numVal_);
                    out += buf;
                }
                break;
            }
            case Type::String: dumpString(out, strVal_); break;
            case Type::Array: {
                out.push_back('[');
                for (size_t i = 0; i < arrVal_.size(); ++i) {
                    if (i > 0) out.push_back(',');
                    if (indent >= 0) nl(level + 1);
                    arrVal_[i].dumpImpl(out, indent, level + 1);
                }
                if (!arrVal_.empty() && indent >= 0) nl(level);
                out.push_back(']');
                break;
            }
            case Type::Object: {
                out.push_back('{');
                bool first = true;
                auto emitPair = [&](const std::string& k, const JsonValue& v) {
                    if (!first) out.push_back(',');
                    first = false;
                    if (indent >= 0) nl(level + 1);
                    dumpString(out, k);
                    out += (indent >= 0 ? ": " : ":");
                    v.dumpImpl(out, indent, level + 1);
                };
                for (const auto& k : keyOrder_) {
                    auto it = objVal_.find(k);
                    if (it != objVal_.end()) emitPair(it->first, it->second);
                }
                if (keyOrder_.size() < objVal_.size()) {
                    for (const auto& kv : objVal_) {
                        if (std::find(keyOrder_.begin(), keyOrder_.end(), kv.first) == keyOrder_.end()) {
                            emitPair(kv.first, kv.second);
                        }
                    }
                }
                if (!objVal_.empty() && indent >= 0) nl(level);
                out.push_back('}');
                break;
            }
        }
    }
};

} // namespace hoverdict
