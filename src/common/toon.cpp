#include "common/toon.h"
#include "common/utf8.h"

#include <ctoon.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace hoverdict {

namespace {

const ctoon_val* asCVal(const void* p) {
    return static_cast<const ctoon_val*>(p);
}

ctoon_mut_doc* asMDoc(void* p) {
    return static_cast<ctoon_mut_doc*>(p);
}

ctoon_mut_val* asMVal(void* p) {
    return static_cast<ctoon_mut_val*>(p);
}

std::string stripThinkTagsLocal(std::string s) {
    while (true) {
        const size_t t0 = s.find("<think>");
        if (t0 == std::string::npos) break;
        const size_t t1 = s.find("</think>", t0);
        if (t1 == std::string::npos) {
            s.erase(t0);
            break;
        }
        s.erase(t0, (t1 + 8u) - t0);
    }
    return trimAscii(s);
}

bool extractFencedBlockIfPresent(const std::string& s, std::string& outBlock) {
    const size_t f0 = s.find("```");
    if (f0 == std::string::npos) return false;
    const size_t nl = s.find('\n', f0 + 3u);
    if (nl == std::string::npos) return false;
    const size_t f1 = s.find("```", nl + 1u);
    outBlock = trimAscii((f1 == std::string::npos) ? s.substr(nl + 1u) : s.substr(nl + 1u, f1 - (nl + 1u)));
    return !outBlock.empty();
}

bool tryReadToonBuffer(const std::string& buf,
                       ctoon_read_flag flags,
                       ctoon_doc*& outDoc,
                       std::string* outError) {
    outDoc = nullptr;
    if (buf.empty()) {
        if (outError) *outError = "Empty TOON input";
        return false;
    }
    ctoon_read_err err{};
    outDoc = ctoon_read_opts(const_cast<char*>(buf.data()), buf.size(), flags, nullptr, &err);
    if (!outDoc) {
        if (outError) *outError = err.msg ? err.msg : "Invalid TOON syntax";
        return false;
    }
    return true;
}

} // namespace

std::string stripToonEnvelope(const std::string& rawText) {
    std::string s = stripThinkTagsLocal(rawText);
    if (s.compare(0, 3, "```") == 0) {
        const size_t nl = s.find('\n');
        if (nl == std::string::npos) return {};
        s = trimAscii(s.substr(nl + 1u));
        if (s.size() >= 3u && s.compare(s.size() - 3u, 3u, "```") == 0) {
            s = trimAscii(s.substr(0, s.size() - 3u));
        }
    }
    return s;
}

// ===========================================================================
// ToonVal
// ===========================================================================

bool ToonVal::isNull() const { return raw_ && ctoon_is_null(const_cast<ctoon_val*>(asCVal(raw_))); }
bool ToonVal::isBool() const { return raw_ && ctoon_is_bool(const_cast<ctoon_val*>(asCVal(raw_))); }
bool ToonVal::isTrue() const { return raw_ && ctoon_is_true(const_cast<ctoon_val*>(asCVal(raw_))); }
bool ToonVal::isFalse() const { return raw_ && ctoon_is_false(const_cast<ctoon_val*>(asCVal(raw_))); }
bool ToonVal::isNum() const { return raw_ && ctoon_is_num(const_cast<ctoon_val*>(asCVal(raw_))); }
bool ToonVal::isStr() const { return raw_ && ctoon_is_str(const_cast<ctoon_val*>(asCVal(raw_))); }
bool ToonVal::isArr() const { return raw_ && ctoon_is_arr(const_cast<ctoon_val*>(asCVal(raw_))); }
bool ToonVal::isObj() const { return raw_ && ctoon_is_obj(const_cast<ctoon_val*>(asCVal(raw_))); }

std::string ToonVal::asStr(bool trim) const {
    if (!raw_) return {};
    auto* v = const_cast<ctoon_val*>(asCVal(raw_));
    if (ctoon_is_null(v) || ctoon_is_obj(v) || ctoon_is_arr(v)) return {};
    if (ctoon_is_bool(v)) return ctoon_is_true(v) ? "true" : "false";
    if (ctoon_is_str(v)) {
        const char* s = ctoon_get_str(v);
        const size_t len = ctoon_get_len(v);
        if (!s || len == 0) return {};
        std::string out(s, len);
        return trim ? trimAscii(out) : out;
    }
    if (ctoon_is_uint(v)) return std::to_string(ctoon_get_uint(v));
    if (ctoon_is_sint(v)) return std::to_string(ctoon_get_sint(v));
    if (ctoon_is_real(v)) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%.12g", ctoon_get_real(v));
        return buf;
    }
    return {};
}

bool ToonVal::asBool(bool defaultVal, bool* outOk) const {
    if (outOk) *outOk = false;
    if (!raw_) return defaultVal;
    auto* v = const_cast<ctoon_val*>(asCVal(raw_));
    if (ctoon_is_bool(v)) {
        if (outOk) *outOk = true;
        return ctoon_is_true(v);
    }
    if (ctoon_is_str(v)) {
        const std::string lo = toLowerAscii(asStr(true));
        if (lo == "true" || lo == "yes") {
            if (outOk) *outOk = true;
            return true;
        }
        if (lo == "false" || lo == "no") {
            if (outOk) *outOk = true;
            return false;
        }
    }
    return defaultVal;
}

int64_t ToonVal::asInt(int64_t defaultVal, bool* outOk) const {
    if (outOk) *outOk = false;
    if (!raw_) return defaultVal;
    auto* v = const_cast<ctoon_val*>(asCVal(raw_));
    if (ctoon_is_sint(v)) {
        if (outOk) *outOk = true;
        return ctoon_get_sint(v);
    }
    if (ctoon_is_uint(v)) {
        if (outOk) *outOk = true;
        return static_cast<int64_t>(ctoon_get_uint(v));
    }
    if (ctoon_is_real(v)) {
        if (outOk) *outOk = true;
        return static_cast<int64_t>(ctoon_get_real(v));
    }
    if (ctoon_is_str(v)) {
        const std::string s = asStr(true);
        if (!s.empty()) {
            char* end = nullptr;
            const long long parsed = std::strtoll(s.c_str(), &end, 10);
            if (end && *end == '\0') {
                if (outOk) *outOk = true;
                return static_cast<int64_t>(parsed);
            }
        }
    }
    return defaultVal;
}

double ToonVal::asDouble(double defaultVal, bool* outOk) const {
    if (outOk) *outOk = false;
    if (!raw_) return defaultVal;
    auto* v = const_cast<ctoon_val*>(asCVal(raw_));
    if (ctoon_is_num(v)) {
        if (outOk) *outOk = true;
        return ctoon_get_num(v);
    }
    if (ctoon_is_str(v)) {
        const std::string s = asStr(true);
        if (!s.empty()) {
            char* end = nullptr;
            const double parsed = std::strtod(s.c_str(), &end);
            if (end && *end == '\0') {
                if (outOk) *outOk = true;
                return parsed;
            }
        }
    }
    return defaultVal;
}

size_t ToonVal::size() const {
    if (!raw_) return 0;
    auto* v = const_cast<ctoon_val*>(asCVal(raw_));
    if (ctoon_is_arr(v)) return ctoon_arr_size(v);
    if (ctoon_is_obj(v)) return ctoon_obj_size(v);
    return 0;
}

ToonVal ToonVal::at(size_t index) const {
    if (!isArr()) return ToonVal{};
    return ToonVal(ctoon_arr_get(const_cast<ctoon_val*>(asCVal(raw_)), index));
}

bool ToonVal::has(const char* key) const {
    return isObj() && key && ctoon_obj_get(const_cast<ctoon_val*>(asCVal(raw_)), key) != nullptr;
}

ToonVal ToonVal::get(const char* key) const {
    if (!isObj() || !key) return ToonVal{};
    return ToonVal(ctoon_obj_get(const_cast<ctoon_val*>(asCVal(raw_)), key));
}

std::string ToonVal::getStr(const char* key, const char* altKey, bool trim) const {
    ToonVal v = get(key);
    if (!v.valid() && altKey) v = get(altKey);
    return v.asStr(trim);
}

bool ToonVal::getBool(const char* key, bool defaultVal, bool* outHas) const {
    ToonVal v = get(key);
    bool ok = false;
    const bool res = v.asBool(defaultVal, &ok);
    if (outHas) *outHas = ok;
    return ok ? res : defaultVal;
}

int64_t ToonVal::getInt(const char* key, int64_t defaultVal, bool* outHas) const {
    ToonVal v = get(key);
    bool ok = false;
    const int64_t res = v.asInt(defaultVal, &ok);
    if (outHas) *outHas = ok;
    return ok ? res : defaultVal;
}

double ToonVal::getDouble(const char* key, double defaultVal, bool* outHas) const {
    ToonVal v = get(key);
    bool ok = false;
    const double res = v.asDouble(defaultVal, &ok);
    if (outHas) *outHas = ok;
    return ok ? res : defaultVal;
}

std::vector<std::pair<std::string, std::string>> ToonVal::getPairs(const char* key,
                                                                   const char* altKey) const {
    std::vector<std::pair<std::string, std::string>> pairs;
    ToonVal arr = get(key);
    if (!arr.isArr() && altKey) arr = get(altKey);
    if (!arr.isArr()) return pairs;

    const size_t n = arr.size();
    pairs.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const ToonVal item = arr.at(i);
        std::string sVal, tVal;
        if (item.isObj()) {
            sVal = item.getStr("s", "src");
            if (sVal.empty()) sVal = item.getStr("source");
            tVal = item.getStr("t", "tgt");
            if (tVal.empty()) tVal = item.getStr("target");
        } else if (item.isArr() && item.size() >= 2u) {
            sVal = item.at(0).asStr();
            tVal = item.at(1).asStr();
        }
        if (!sVal.empty() && !tVal.empty()) {
            pairs.emplace_back(std::move(sVal), std::move(tVal));
        }
    }
    return pairs;
}

std::vector<std::string> ToonVal::getStringList(const char* key, char splitDelim) const {
    std::vector<std::string> out;
    const ToonVal v = get(key);
    if (!v.valid() || v.isNull()) return out;
    if (v.isArr()) {
        const size_t n = v.size();
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            std::string item = v.at(i).asStr(true);
            if (!item.empty()) out.push_back(std::move(item));
        }
        return out;
    }
    const std::string raw = v.asStr(true);
    if (raw.empty()) return out;
    for (size_t pos = 0; pos < raw.size(); ) {
        size_t sep = raw.find(splitDelim, pos);
        if (sep == std::string::npos) sep = raw.size();
        std::string item = trimAscii(raw.substr(pos, sep - pos));
        if (!item.empty()) out.push_back(std::move(item));
        pos = (sep < raw.size()) ? (sep + 1u) : raw.size();
    }
    return out;
}

// ===========================================================================
// ToonDoc
// ===========================================================================

ToonDoc::~ToonDoc() { reset(); }

ToonDoc::ToonDoc(ToonDoc&& other) noexcept : doc_(other.doc_) {
    other.doc_ = nullptr;
}

ToonDoc& ToonDoc::operator=(ToonDoc&& other) noexcept {
    if (this != &other) {
        reset();
        doc_ = other.doc_;
        other.doc_ = nullptr;
    }
    return *this;
}

void ToonDoc::reset() {
    if (doc_) {
        ctoon_doc_free(static_cast<ctoon_doc*>(doc_));
        doc_ = nullptr;
    }
}

ToonVal ToonDoc::root() const {
    if (!doc_) return ToonVal{};
    return ToonVal(ctoon_doc_get_root(static_cast<ctoon_doc*>(doc_)));
}

bool ToonDoc::parse(const std::string& rawToon,
                    ToonDoc& outDoc,
                    std::string* outError,
                    bool strict) {
    outDoc.reset();
    if (outError) outError->clear();
    const ctoon_read_flag flg = strict ? CTOON_READ_NOFLAG : CTOON_READ_NON_STRICT;
    ctoon_doc* parsed = nullptr;
    if (!tryReadToonBuffer(rawToon, flg, parsed, outError)) return false;
    outDoc.doc_ = parsed;
    return true;
}

bool ToonDoc::parseLlm(const std::string& rawLlm,
                       ToonDoc& outDoc,
                       std::string* outError,
                       bool* outSalvaged,
                       bool allowLineTrimSalvage) {
    outDoc.reset();
    if (outError) outError->clear();
    if (outSalvaged) *outSalvaged = false;

    std::string cleaned = stripToonEnvelope(rawLlm);
    if (cleaned.empty()) {
        if (outError) *outError = "Empty output after stripping think/fence blocks";
        return false;
    }

    const ctoon_read_flag kLlmFlags = CTOON_READ_NON_STRICT | CTOON_READ_ALLOW_EXT_ESCAPE;

    auto acceptObjDoc = [&](ctoon_doc* cand) -> bool {
        if (!cand) return false;
        ctoon_val* r = ctoon_doc_get_root(cand);
        if (!r || !ctoon_is_obj(r) || ctoon_obj_size(r) == 0) {
            ctoon_doc_free(cand);
            return false;
        }
        outDoc.doc_ = cand;
        return true;
    };

    std::string firstErr;
    ctoon_doc* doc = nullptr;
    if (tryReadToonBuffer(cleaned, kLlmFlags, doc, &firstErr) && acceptObjDoc(doc)) {
        return true;
    }

    // If the model emitted prose before a fenced ```toon ... ``` block, extract that fenced block.
    std::string fenced;
    if (extractFencedBlockIfPresent(stripThinkTagsLocal(rawLlm), fenced) && fenced != cleaned) {
        if (tryReadToonBuffer(fenced, kLlmFlags, doc, nullptr) && acceptObjDoc(doc)) {
            return true;
        }
        cleaned = std::move(fenced);
    }

    // If the model emitted a 1-2 line prose preamble before `key: ...`, advance to the first key-value line.
    {
        size_t lineStart = 0;
        for (int skip = 0; skip < 4 && lineStart < cleaned.size(); ++skip) {
            const size_t nl = cleaned.find('\n', lineStart);
            if (nl == std::string::npos) break;
            const std::string line = trimAscii(cleaned.substr(lineStart, nl - lineStart));
            const size_t colon = line.find(':');
            if (colon != std::string::npos && colon > 0 && colon <= 32 &&
                line.find(' ') > colon) {
                if (lineStart > 0) {
                    const std::string tail = trimAscii(cleaned.substr(lineStart));
                    if (tryReadToonBuffer(tail, kLlmFlags, doc, nullptr) && acceptObjDoc(doc)) {
                        return true;
                    }
                }
                break;
            }
            lineStart = nl + 1u;
        }
    }

    // Truncated / tail-corrupted salvage: peel back up to 4 incomplete trailing lines at `\n` boundaries.
    if (allowLineTrimSalvage) {
        size_t endPos = cleaned.size();
        for (int drop = 0; drop < 4; ++drop) {
            const size_t nl = cleaned.rfind('\n', endPos - 1u);
            if (nl == std::string::npos || nl == 0) break;
            endPos = nl;
            const std::string prefix = trimAscii(cleaned.substr(0, endPos));
            if (prefix.empty()) break;
            if (tryReadToonBuffer(prefix, kLlmFlags, doc, nullptr) && acceptObjDoc(doc)) {
                if (outSalvaged) *outSalvaged = true;
                return true;
            }
        }
    }

    if (outError) *outError = firstErr.empty() ? "Invalid TOON object" : firstErr;
    return false;
}

// ===========================================================================
// ToonWriter / ToonMutObj / ToonMutArr
// ===========================================================================

ToonMutObj& ToonMutObj::setStr(const char* key, const std::string& val) {
    if (valid() && key) ctoon_mut_obj_add_strcpy(asMDoc(mdoc_), asMVal(obj_), key, val.c_str());
    return *this;
}

ToonMutObj& ToonMutObj::setStrIfNonEmpty(const char* key, const std::string& val) {
    if (!val.empty()) setStr(key, val);
    return *this;
}

ToonMutObj& ToonMutObj::setStrOrNull(const char* key, const std::string& val) {
    if (val.empty()) setNull(key);
    else setStr(key, val);
    return *this;
}

ToonMutObj& ToonMutObj::setNull(const char* key) {
    if (valid() && key) ctoon_mut_obj_add_null(asMDoc(mdoc_), asMVal(obj_), key);
    return *this;
}

ToonMutObj& ToonMutObj::setBool(const char* key, bool val) {
    if (valid() && key) ctoon_mut_obj_add_bool(asMDoc(mdoc_), asMVal(obj_), key, val);
    return *this;
}

ToonMutObj& ToonMutObj::setInt(const char* key, int64_t val) {
    if (valid() && key) ctoon_mut_obj_add_sint(asMDoc(mdoc_), asMVal(obj_), key, val);
    return *this;
}

ToonMutObj& ToonMutObj::setUint(const char* key, uint64_t val) {
    if (valid() && key) ctoon_mut_obj_add_uint(asMDoc(mdoc_), asMVal(obj_), key, val);
    return *this;
}

ToonMutObj& ToonMutObj::setDouble(const char* key, double val) {
    if (valid() && key) ctoon_mut_obj_add_real(asMDoc(mdoc_), asMVal(obj_), key, val);
    return *this;
}

ToonMutObj& ToonMutObj::setStrArray(const char* key, const std::vector<std::string>& items) {
    if (!valid() || !key) return *this;
    ToonMutArr arr = addArray(key);
    for (const auto& it : items) arr.addStr(it);
    return *this;
}

ToonMutArr ToonMutObj::addArray(const char* key) {
    if (!valid() || !key) return ToonMutArr{};
    return ToonMutArr(mdoc_, ctoon_mut_obj_add_arr(asMDoc(mdoc_), asMVal(obj_), key));
}

ToonMutObj ToonMutArr::addObj() {
    if (!valid()) return ToonMutObj{};
    return ToonMutObj(mdoc_, ctoon_mut_arr_add_obj(asMDoc(mdoc_), asMVal(arr_)));
}

ToonMutArr& ToonMutArr::addStr(const std::string& val) {
    if (valid()) ctoon_mut_arr_add_strcpy(asMDoc(mdoc_), asMVal(arr_), val.c_str());
    return *this;
}

ToonMutArr& ToonMutArr::addInt(int64_t val) {
    if (valid()) ctoon_mut_arr_add_sint(asMDoc(mdoc_), asMVal(arr_), val);
    return *this;
}

ToonMutArr& ToonMutArr::addUint(uint64_t val) {
    if (valid()) ctoon_mut_arr_add_uint(asMDoc(mdoc_), asMVal(arr_), val);
    return *this;
}

ToonWriter::ToonWriter() {
    ctoon_mut_doc* md = ctoon_mut_doc_new(nullptr);
    if (md) {
        ctoon_mut_val* rt = ctoon_mut_obj(md);
        ctoon_mut_doc_set_root(md, rt);
        mdoc_ = md;
        root_ = rt;
    }
}

ToonWriter::~ToonWriter() {
    if (mdoc_) {
        ctoon_mut_doc_free(asMDoc(mdoc_));
        mdoc_ = nullptr;
        root_ = nullptr;
    }
}

ToonWriter::ToonWriter(ToonWriter&& other) noexcept
    : mdoc_(other.mdoc_), root_(other.root_) {
    other.mdoc_ = nullptr;
    other.root_ = nullptr;
}

ToonWriter& ToonWriter::operator=(ToonWriter&& other) noexcept {
    if (this != &other) {
        if (mdoc_) ctoon_mut_doc_free(asMDoc(mdoc_));
        mdoc_ = other.mdoc_;
        root_ = other.root_;
        other.mdoc_ = nullptr;
        other.root_ = nullptr;
    }
    return *this;
}

std::string ToonWriter::encode(ToonDelimiter delim, int indent) const {
    if (!mdoc_) return {};
    ctoon_write_options wopts{};
    wopts.flag = CTOON_WRITE_NOFLAG;
    wopts.delimiter = (delim == ToonDelimiter::Tab) ? CTOON_DELIMITER_TAB
                    : ((delim == ToonDelimiter::Pipe) ? CTOON_DELIMITER_PIPE : CTOON_DELIMITER_COMMA);
    wopts.indent = (indent > 0) ? static_cast<uint8_t>(indent) : static_cast<uint8_t>(2);

    size_t outLen = 0;
    ctoon_write_err werr{};
    char* encoded = ctoon_mut_write_opts(asMDoc(mdoc_), &wopts, nullptr, &outLen, &werr);
    std::string out;
    if (encoded) {
        out.assign(encoded, outLen);
        std::free(encoded);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

} // namespace hoverdict
