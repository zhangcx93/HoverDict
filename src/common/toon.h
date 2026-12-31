#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace hoverdict {

enum class ToonDelimiter : uint8_t {
    Comma = 0,
    Tab   = 1,
    Pipe  = 2
};

// Strips `<think>...</think>` blocks (including an unclosed trailing `<think>`),
// leading/trailing ASCII whitespace, and optional Markdown ```toon ... ``` fences.
std::string stripToonEnvelope(const std::string& rawText);

// Non-owning read-only view over a decoded CToon value node.
class ToonVal {
public:
    ToonVal() = default;
    explicit ToonVal(const void* raw) : raw_(raw) {}

    bool valid() const { return raw_ != nullptr; }
    explicit operator bool() const { return raw_ != nullptr; }

    bool isNull() const;
    bool isBool() const;
    bool isTrue() const;
    bool isFalse() const;
    bool isNum() const;
    bool isStr() const;
    bool isArr() const;
    bool isObj() const;

    std::string asStr(bool trim = true) const;
    bool asBool(bool defaultVal = false, bool* outOk = nullptr) const;
    int64_t asInt(int64_t defaultVal = 0, bool* outOk = nullptr) const;
    double asDouble(double defaultVal = 0.0, bool* outOk = nullptr) const;

    size_t size() const;
    ToonVal at(size_t index) const;
    bool has(const char* key) const;
    ToonVal get(const char* key) const;

    std::string getStr(const char* key, const char* altKey = nullptr, bool trim = true) const;
    bool getBool(const char* key, bool defaultVal = false, bool* outHas = nullptr) const;
    int64_t getInt(const char* key, int64_t defaultVal = 0, bool* outHas = nullptr) const;
    double getDouble(const char* key, double defaultVal = 0.0, bool* outHas = nullptr) const;

    // Extracts ordered `(source, target)` pairs from a TOON tabular or list array
    // (`{i|s|t}`, `{s|t}`, `{src|tgt}`, or `{source|target}`).
    std::vector<std::pair<std::string, std::string>> getPairs(const char* key,
                                                              const char* altKey = nullptr) const;

    // Reads either a TOON array (`key[N]: a, b, c`) or a delimiter-separated scalar string.
    std::vector<std::string> getStringList(const char* key, char splitDelim = ',') const;

private:
    const void* raw_ = nullptr;
};

// Move-only RAII wrapper around an immutable decoded `ctoon_doc*`.
class ToonDoc {
public:
    ToonDoc() = default;
    ~ToonDoc();

    ToonDoc(const ToonDoc&) = delete;
    ToonDoc& operator=(const ToonDoc&) = delete;
    ToonDoc(ToonDoc&& other) noexcept;
    ToonDoc& operator=(ToonDoc&& other) noexcept;

    void reset();
    bool valid() const { return doc_ != nullptr; }
    ToonVal root() const;

    // Decodes a TOON document (`strict = false` enables TOON §13/§14 non-strict recovery).
    static bool parse(const std::string& rawToon,
                      ToonDoc& outDoc,
                      std::string* outError = nullptr,
                      bool strict = false);

    // Decodes an LLM TOON response or live SSE streaming prefix:
    // strips `<think>` / code fences, enables `CTOON_READ_NON_STRICT | CTOON_READ_ALLOW_EXT_ESCAPE`,
    // and optionally salvages truncated trailing lines at `\n` boundaries when `allowLineTrimSalvage` is true.
    static bool parseLlm(const std::string& rawLlm,
                         ToonDoc& outDoc,
                         std::string* outError = nullptr,
                         bool* outSalvaged = nullptr,
                         bool allowLineTrimSalvage = true);

private:
    void* doc_ = nullptr;
};

class ToonMutArr;

class ToonMutObj {
public:
    ToonMutObj() = default;
    ToonMutObj(void* mdoc, void* obj) : mdoc_(mdoc), obj_(obj) {}

    bool valid() const { return mdoc_ != nullptr && obj_ != nullptr; }
    ToonMutObj& setStr(const char* key, const std::string& val);
    ToonMutObj& setStrIfNonEmpty(const char* key, const std::string& val);
    ToonMutObj& setStrOrNull(const char* key, const std::string& val);
    ToonMutObj& setNull(const char* key);
    ToonMutObj& setBool(const char* key, bool val);
    ToonMutObj& setInt(const char* key, int64_t val);
    ToonMutObj& setUint(const char* key, uint64_t val);
    ToonMutObj& setDouble(const char* key, double val);
    ToonMutObj& setStrArray(const char* key, const std::vector<std::string>& items);
    ToonMutArr addArray(const char* key);

private:
    void* mdoc_ = nullptr;
    void* obj_ = nullptr;
};

class ToonMutArr {
public:
    ToonMutArr() = default;
    ToonMutArr(void* mdoc, void* arr) : mdoc_(mdoc), arr_(arr) {}

    bool valid() const { return mdoc_ != nullptr && arr_ != nullptr; }
    ToonMutObj addObj();
    ToonMutArr& addStr(const std::string& val);
    ToonMutArr& addInt(int64_t val);
    ToonMutArr& addUint(uint64_t val);

private:
    void* mdoc_ = nullptr;
    void* arr_ = nullptr;
};

// Move-only RAII builder for serializing structured LLM inputs/outputs into TOON.
class ToonWriter {
public:
    ToonWriter();
    ~ToonWriter();

    ToonWriter(const ToonWriter&) = delete;
    ToonWriter& operator=(const ToonWriter&) = delete;
    ToonWriter(ToonWriter&& other) noexcept;
    ToonWriter& operator=(ToonWriter&& other) noexcept;

    ToonMutObj root() { return ToonMutObj(mdoc_, root_); }

    ToonWriter& setStr(const char* key, const std::string& val) { root().setStr(key, val); return *this; }
    ToonWriter& setStrIfNonEmpty(const char* key, const std::string& val) { root().setStrIfNonEmpty(key, val); return *this; }
    ToonWriter& setStrOrNull(const char* key, const std::string& val) { root().setStrOrNull(key, val); return *this; }
    ToonWriter& setNull(const char* key) { root().setNull(key); return *this; }
    ToonWriter& setBool(const char* key, bool val) { root().setBool(key, val); return *this; }
    ToonWriter& setInt(const char* key, int64_t val) { root().setInt(key, val); return *this; }
    ToonWriter& setUint(const char* key, uint64_t val) { root().setUint(key, val); return *this; }
    ToonWriter& setDouble(const char* key, double val) { root().setDouble(key, val); return *this; }
    ToonWriter& setStrArray(const char* key, const std::vector<std::string>& items) { root().setStrArray(key, items); return *this; }
    ToonMutArr addArray(const char* key) { return root().addArray(key); }

    std::string encode(ToonDelimiter delim = ToonDelimiter::Pipe, int indent = 2) const;

private:
    void* mdoc_ = nullptr;
    void* root_ = nullptr;
};

} // namespace hoverdict
