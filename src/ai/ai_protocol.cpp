#include "ai/ai_internal.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"

#include <unordered_set>

namespace hoverdict {

namespace {

bool hasNonAsciiLatinDiacritic(const std::string& s) {
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if ((cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x1E00 && cp <= 0x1EFF)) return true;
    }
    return false;
}

bool containsEnoughEnglishFunctionWords(const std::string& s) {
    static const std::unordered_set<std::string> kEnStop = {
        "the", "and", "of", "to", "in", "is", "are", "was", "were", "that", "with", "for", "from", "have",
        "has", "had", "this", "not", "they", "which", "their", "would", "about", "been", "into", "there",
        "after", "also", "being", "through", "between", "while", "should", "could", "without", "where",
        "when", "because", "before", "under", "across"
    };
    std::string low = toLowerAscii(s), tok;
    std::unordered_set<std::string> seen;
    for (size_t i = 0; i <= low.size(); ++i) {
        char c = (i < low.size()) ? low[i] : ' ';
        if (c >= 'a' && c <= 'z') tok.push_back(c);
        else if (!tok.empty()) { if (kEnStop.find(tok) != kEnStop.end()) seen.insert(tok); tok.clear(); }
    }
    return seen.size() >= 2;
}

bool isSameScriptNearEcho(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    const std::string la = toLowerUtf8(trimAscii(a), hasTurkishSpecificChars(a));
    const std::string lb = toLowerUtf8(trimAscii(b), hasTurkishSpecificChars(b));
    if (la == lb) return true;

    auto extractTokens = [](const std::string& s) {
        std::unordered_set<std::string> toks;
        std::string cur;
        for (size_t pos = 0; pos < s.size(); ) {
            const size_t b0 = pos;
            const uint32_t cp = decodeUtf8Codepoint(s, pos);
            if (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) {
                if (!cur.empty()) { toks.insert(cur); cur.clear(); }
                toks.insert(s.substr(b0, pos - b0));
            } else if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) {
                cur.append(s, b0, pos - b0);
            } else if (!cur.empty()) {
                toks.insert(cur);
                cur.clear();
            }
        }
        if (!cur.empty()) toks.insert(cur);
        return toks;
    };
    auto ta = extractTokens(la);
    auto tb = extractTokens(lb);
    if (ta.empty() || tb.empty()) return false;
    size_t inter = 0;
    for (const auto& t : ta) if (tb.find(t) != tb.end()) ++inter;
    const size_t uni = ta.size() + tb.size() - inter;
    return uni > 0 && (inter * 100 >= uni * 72);
}

} // namespace

bool sentenceMatchesTargetLanguage(const std::string& sentence,
                                   const std::string& targetLang,
                                   const std::string& translation) {
    if (sentence.empty() || targetLang.empty()) return false;
    const std::string low = toLowerAscii(targetLang);
    const ScriptCounts sc = countScriptsUtf8(sentence);
    const int total = sc.total();
    if (total <= 0) return false;

    if (isChineseTargetLanguage(targetLang)) {
        // Weight each Han ideograph 3x vs alphabetic letters so Chinese sentences with inline English terms match cleanly
        const int nonHan = total - sc.cjk;
        if (sc.cjk >= 3 && sc.kana == 0 && sc.hangul == 0 && sc.cjk * 3 >= nonHan) return true;
    } else if (low.find("japanese") != std::string::npos) {
        const int jp = sc.kana + sc.cjk;
        if (sc.kana >= 2 && jp * 3 >= (total - jp)) return true;
    } else if (low.find("korean") != std::string::npos) {
        const int ko = sc.hangul + sc.cjk;
        if (sc.hangul >= 2 && ko * 3 >= (total - ko)) return true;
    } else if (low.find("russian") != std::string::npos) {
        if (sc.cyrillic >= 3 && sc.cyrillic * 2 >= total) return true;
    } else if (low.find("arabic") != std::string::npos) {
        if (sc.arabic >= 3 && sc.arabic * 2 >= total) return true;
    } else if (low.find("turkish") != std::string::npos) {
        if (sc.latin * 2 >= total && hasTurkishSpecificChars(sentence)) return true;
    } else if (low.find("english") != std::string::npos) {
        if (sc.latin * 5 >= total * 4 && !hasTurkishSpecificChars(sentence) &&
            !hasNonAsciiLatinDiacritic(sentence) && containsEnoughEnglishFunctionWords(sentence)) {
            return true;
        }
    }

    if (!translation.empty() && isSameScriptNearEcho(sentence, translation)) {
        return true;
    }
    return false;
}

namespace ai_detail {

std::string stripThinkBlocks(std::string s) {
    while (true) {
        size_t t0 = s.find("<think>");
        if (t0 == std::string::npos) break;
        size_t t1 = s.find("</think>", t0);
        if (t1 == std::string::npos) { s.erase(t0); break; }
        s.erase(t0, (t1 + 8) - t0);
    }
    return trimAscii(s);
}

double computeOcrWordRelPos(const OcrHit& hit) {
    if (hit.sentence.empty() || hit.wordOffsetInSentence == std::string::npos ||
        hit.wordOffsetInSentence >= hit.sentence.size()) {
        return -1.0;
    }
    return (static_cast<double>(hit.wordOffsetInSentence) + hit.wordLenInSentence * 0.5) /
           static_cast<double>(hit.sentence.size());
}

double computeHighlightRelPos(const HighlightedText& sent, double fallbackRelPos) {
    if (sent.text.empty() || sent.highlights.empty()) return fallbackRelPos;
    const auto& sp = sent.highlights[0];
    return (static_cast<double>(sp.start) + sp.length * 0.5) / static_cast<double>(sent.text.size());
}

std::vector<std::pair<std::string, std::string>> parseRawAlignmentPairs(const JsonValue& arrVal) {
    std::vector<std::pair<std::string, std::string>> pairs;
    if (!arrVal.isArray()) return pairs;
    const auto& arr = arrVal.asArray();
    pairs.reserve(arr.size());
    for (const auto& item : arr) {
        std::string sVal, tVal;
        if (item.isObject()) {
            if (item.get("s").isString()) sVal = item.get("s").asString();
            else if (item.get("src").isString()) sVal = item.get("src").asString();
            else if (item.get("source").isString()) sVal = item.get("source").asString();
            if (item.get("t").isString()) tVal = item.get("t").asString();
            else if (item.get("tgt").isString()) tVal = item.get("tgt").asString();
            else if (item.get("target").isString()) tVal = item.get("target").asString();
        } else if (item.isArray() && item.asArray().size() >= 2 &&
                   item.asArray()[0].isString() && item.asArray()[1].isString()) {
            sVal = item.asArray()[0].asString();
            tVal = item.asArray()[1].asString();
        }
        if (!sVal.empty() && !tVal.empty()) pairs.emplace_back(std::move(sVal), std::move(tVal));
    }
    return pairs;
}

std::string sanitizeAiDictDef(const std::string& rawDef) {
    if (rawDef.empty()) return {};
    std::string s;
    s.reserve(rawDef.size());
    for (size_t i = 0; i < rawDef.size(); ++i) {
        if (rawDef[i] == '\\' && i + 1 < rawDef.size() && rawDef[i + 1] == 'n') {
            s.push_back('\n');
            ++i;
        } else if (rawDef[i] == '\r') {
            if (i + 1 < rawDef.size() && rawDef[i + 1] == '\n') ++i;
            s.push_back('\n');
        } else {
            s.push_back(rawDef[i]);
        }
    }
    s = trimAscii(s);
    std::string low = toLowerAscii(s);
    if (s.empty() || low == "n/a" || low == "none" || low == "null" || low == "-") return {};

    // Keep at most 3 concise non-empty lines and cap total length to keep card clean
    std::string out;
    int lines = 0;
    size_t start = 0;
    while (start < s.size() && lines < 3) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) nl = s.size();
        std::string line = trimAscii(s.substr(start, nl - start));
        start = nl + 1;
        if (line.empty()) continue;
        line = convertInlineBracketedPinyin(line);
        if (line.size() > 140) line = truncateUtf8Bytes(line, 140);
        if (!out.empty()) out.push_back('\n');
        out += line;
        ++lines;
    }
    return out;
}

bool inputLooksLikeSentence(const std::string& trimmed) {
    if (trimmed.empty()) return false;
    for (unsigned char c : trimmed) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
            c == '.' || c == '?' || c == '!' || c == ',' || c == ';' || c == ':') {
            return true;
        }
    }
    static constexpr const char* kWidePunct[] = {
        "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x9F", "\xEF\xBC\x81", "\xEF\xBC\x9B", "\xD8\x9F"
    };
    for (const char* p : kWidePunct) if (trimmed.find(p) != std::string::npos) return true;
    return isCjkDominantUtf8(trimmed) && countUtf8Codepoints(trimmed) > 4;
}

std::string pickAlternateTargetForSameLangInput(const AppConfig& cfg, const std::string& targetLang) {
    std::string lowTarget = toLowerAscii(targetLang);
    for (const auto& code : cfg.sourceLanguages) {
        std::string name = sourceLanguageEnglishName(code);
        std::string lowName = toLowerAscii(name);
        if (lowTarget.find(lowName) == std::string::npos &&
            !(lowName == "chinese" && isChineseTargetLanguage(targetLang))) {
            return (lowName == "chinese") ? "Simplified Chinese" : name;
        }
    }
    return (lowTarget.find("english") != std::string::npos) ? "Simplified Chinese" : "English";
}

bool inputProbablyMatchesTargetLang(const std::string& text, const std::string& targetLang) {
    std::string low = toLowerAscii(targetLang);
    if (isChineseTargetLanguage(targetLang)) return isCjkDominantUtf8(text);
    if (low.find("turkish") != std::string::npos) return hasTurkishSpecificChars(text);
    ScriptCounts sc = countScriptsUtf8(text);
    const int total = sc.cjkAll() + sc.latin + sc.cyrillic + sc.arabic + sc.greek;
    if (low.find("arabic") != std::string::npos) return total > 0 && sc.arabic * 2 >= total;
    if (low.find("russian") != std::string::npos) return total > 0 && sc.cyrillic * 2 >= total;
    if (low.find("japanese") != std::string::npos) return sc.kana > 0;
    if (low.find("korean") != std::string::npos) return sc.hangul > 0;
    return false;
}

bool isHexChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool isJsonWs(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool isJsonDelim(char c) {
    return isJsonWs(c) || c == ',' || c == '}' || c == ']';
}

// Repairs common non-schema LLM JSON glitches without altering valid JSON:
// 1) Escapes invalid backslash sequences inside strings (e.g. Windows paths "src\ocr\foo.cpp", "C:\users", LaTeX "\alpha")
// 2) Strips trailing commas before '}' or ']' outside strings.
std::string repairLlmJsonSyntax(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 16);
    bool inStr = false;
    for (size_t i = 0; i < input.size(); ++i) {
        char c = input[i];
        if (inStr) {
            if (c == '\\') {
                if (i + 1 >= input.size()) {
                    out += "\\\\";
                } else {
                    char e = input[i + 1];
                    if (e == '"' || e == '\\' || e == '/' || e == 'b' ||
                        e == 'f' || e == 'n' || e == 'r' || e == 't') {
                        out.push_back('\\');
                        out.push_back(e);
                        ++i;
                    } else if (e == 'u' && i + 5 < input.size() &&
                               isHexChar(input[i + 2]) && isHexChar(input[i + 3]) &&
                               isHexChar(input[i + 4]) && isHexChar(input[i + 5])) {
                        out.append(input, i, 6);
                        i += 5;
                    } else {
                        out += "\\\\";
                        out.push_back(e);
                        ++i;
                    }
                }
            } else if (c == '"') {
                inStr = false;
                out.push_back(c);
            } else {
                out.push_back(c);
            }
        } else {
            if (c == '"') {
                inStr = true;
                out.push_back(c);
            } else if (c == ',') {
                size_t j = i + 1;
                while (j < input.size() && isJsonWs(input[j])) ++j;
                if (j < input.size() && (input[j] == '}' || input[j] == ']')) {
                    continue; // Drop trailing comma
                }
                out.push_back(c);
            } else {
                out.push_back(c);
            }
        }
    }
    return out;
}

void skipJsonWs(const std::string& s, size_t& pos) {
    while (pos < s.size() && isJsonWs(s[pos])) ++pos;
}

// Scans one complete JSON value starting at `pos` and returns its exclusive end offset, or npos if truncated/invalid.
size_t findEndOfJsonValue(const std::string& s, size_t pos) {
    if (pos >= s.size()) return std::string::npos;
    char c = s[pos];
    if (c == '"') {
        bool esc = false;
        for (size_t i = pos + 1; i < s.size(); ++i) {
            char ch = s[i];
            if (esc) esc = false;
            else if (ch == '\\') esc = true;
            else if (ch == '"') return i + 1;
        }
        return std::string::npos;
    }
    if (c == '{' || c == '[') {
        const char openCh = c;
        const char closeCh = (c == '{') ? '}' : ']';
        int depth = 0;
        bool inStr = false, esc = false;
        for (size_t i = pos; i < s.size(); ++i) {
            char ch = s[i];
            if (inStr) {
                if (esc) esc = false;
                else if (ch == '\\') esc = true;
                else if (ch == '"') inStr = false;
            } else if (ch == '"') {
                inStr = true;
            } else if (ch == openCh) {
                ++depth;
            } else if (ch == closeCh && --depth == 0) {
                return i + 1;
            }
        }
        return std::string::npos;
    }
    if (c == 't' && s.compare(pos, 4, "true") == 0) {
        size_t end = pos + 4;
        return (end == s.size() || isJsonDelim(s[end])) ? end : std::string::npos;
    }
    if (c == 'f' && s.compare(pos, 5, "false") == 0) {
        size_t end = pos + 5;
        return (end == s.size() || isJsonDelim(s[end])) ? end : std::string::npos;
    }
    if (c == 'n' && s.compare(pos, 4, "null") == 0) {
        size_t end = pos + 4;
        return (end == s.size() || isJsonDelim(s[end])) ? end : std::string::npos;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t i = pos;
        if (s[i] == '-') ++i;
        if (i >= s.size() || s[i] < '0' || s[i] > '9') return std::string::npos;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        if (i < s.size() && s[i] == '.') {
            ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return std::string::npos;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return std::string::npos;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
        }
        // Require a delimiter after a number in truncated input so half-written digits at EOF aren't accepted.
        return (i < s.size() && isJsonDelim(s[i])) ? i : std::string::npos;
    }
    return std::string::npos;
}

size_t findBalancedJsonObjectEnd(const std::string& s, size_t start) {
    return (start < s.size() && s[start] == '{') ? findEndOfJsonValue(s, start) : std::string::npos;
}

// Salvages all completed top-level `"key": value` pairs (plus completed elements of a truncated
// trailing array such as `"alignments": [...]`) from a truncated or tail-corrupted JSON object.
bool trySalvagePartialJsonObject(const std::string& rawFromBrace, JsonValue& outObj) {
    if (rawFromBrace.empty() || rawFromBrace[0] != '{') return false;
    std::string s = repairLlmJsonSyntax(rawFromBrace);
    size_t pos = 1;
    JsonValue::Object obj;

    while (pos < s.size()) {
        skipJsonWs(s, pos);
        if (pos >= s.size() || s[pos] == '}') break;
        if (s[pos] != '"') break;

        size_t keyEnd = findEndOfJsonValue(s, pos);
        if (keyEnd == std::string::npos) break;
        JsonValue keyVal;
        if (!JsonValue::parse(s.substr(pos, keyEnd - pos), keyVal) || !keyVal.isString()) break;
        std::string key = keyVal.asString();
        pos = keyEnd;

        skipJsonWs(s, pos);
        if (pos >= s.size() || s[pos] != ':') break;
        ++pos;
        skipJsonWs(s, pos);
        if (pos >= s.size()) break;

        size_t valEnd = findEndOfJsonValue(s, pos);
        if (valEnd == std::string::npos) {
            // If truncated inside a trailing array (e.g. "alignments": [{"s":...}, {"s":...),
            // recover every already-completed element and drop only the incomplete trailing item.
            if (s[pos] == '[') {
                ++pos;
                JsonValue arr = JsonValue::array();
                while (pos < s.size()) {
                    skipJsonWs(s, pos);
                    if (pos >= s.size() || s[pos] == ']') break;
                    size_t elemEnd = findEndOfJsonValue(s, pos);
                    if (elemEnd == std::string::npos) break;
                    JsonValue elem;
                    if (!JsonValue::parse(s.substr(pos, elemEnd - pos), elem)) break;
                    arr.push_back(std::move(elem));
                    pos = elemEnd;
                    skipJsonWs(s, pos);
                    if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
                    break;
                }
                obj[std::move(key)] = std::move(arr);
            }
            break;
        }

        JsonValue val;
        if (!JsonValue::parse(s.substr(pos, valEnd - pos), val)) break;
        obj[std::move(key)] = std::move(val);
        pos = valEnd;

        skipJsonWs(s, pos);
        if (pos < s.size() && s[pos] == ',') { ++pos; continue; }
        break;
    }

    if (obj.empty()) return false;
    outObj = JsonValue(std::move(obj));
    return true;
}

bool tryParseObjectStrictOrRepaired(const std::string& candidate, JsonValue& outObj, std::string& lastErr) {
    std::string err;
    if (JsonValue::parse(candidate, outObj, &err) && outObj.isObject()) return true;
    lastErr = err;
    std::string repaired = repairLlmJsonSyntax(candidate);
    if (repaired != candidate && JsonValue::parse(repaired, outObj, &err) && outObj.isObject()) return true;
    if (!err.empty()) lastErr = err;
    return false;
}

bool parseLlmJsonObject(const std::string& rawLlm,
                        JsonValue& outObj,
                        std::string* outDiagError,
                        bool* outSalvaged) {
    if (outSalvaged) *outSalvaged = false;
    if (outDiagError) outDiagError->clear();

    std::string s = stripThinkBlocks(rawLlm);
    if (s.empty()) {
        if (outDiagError) *outDiagError = "Empty output after stripping think blocks";
        return false;
    }

    // Collect candidate '{' offsets: prefer objects inside ```json / ``` fences first, then top-level '{' in order.
    std::vector<size_t> starts;
    auto pushUnique = [&](size_t idx) {
        if (idx == std::string::npos || idx >= s.size() || s[idx] != '{') return;
        for (size_t existing : starts) if (existing == idx) return;
        if (starts.size() < 24) starts.push_back(idx);
    };

    size_t fencePos = 0;
    while ((fencePos = s.find("```", fencePos)) != std::string::npos) {
        size_t nl = s.find('\n', fencePos + 3);
        if (nl == std::string::npos) break;
        size_t closeFence = s.find("```", nl + 1);
        size_t brace = s.find('{', nl + 1);
        if (brace != std::string::npos && (closeFence == std::string::npos || brace < closeFence)) {
            pushUnique(brace);
        }
        fencePos = (closeFence == std::string::npos) ? s.size() : (closeFence + 3);
    }

    for (size_t i = 0; i < s.size() && starts.size() < 24; ++i) {
        if (s[i] == '{') {
            pushUnique(i);
            size_t end = findBalancedJsonObjectEnd(s, i);
            if (end != std::string::npos && end > i) i = end - 1;
        }
    }

    if (starts.empty()) {
        if (outDiagError) *outDiagError = "No '{' found in model output";
        return false;
    }

    std::string lastErr = "Unclosed JSON object (truncated)";
    std::vector<size_t> failedBalancedStarts;
    for (size_t st : starts) {
        size_t end = findBalancedJsonObjectEnd(s, st);
        if (end != std::string::npos) {
            if (tryParseObjectStrictOrRepaired(s.substr(st, end - st), outObj, lastErr)) {
                return true;
            }
            failedBalancedStarts.push_back(st);
            continue;
        }
        // Unclosed '{' at `st`: attempt partial salvage BEFORE scanning any nested '{...}' inside it
        // (e.g. an inner {"s":"...","t":"..."} alignment element inside a truncated outer HoverExplain object).
        if (trySalvagePartialJsonObject(s.substr(st), outObj)) {
            if (outSalvaged) *outSalvaged = true;
            if (outDiagError) *outDiagError = "Truncated JSON salvaged";
            return true;
        }
    }

    // Last resort: salvage completed leading members from a balanced-but-tail-corrupted object.
    for (size_t st : failedBalancedStarts) {
        if (trySalvagePartialJsonObject(s.substr(st), outObj)) {
            if (outSalvaged) *outSalvaged = true;
            if (outDiagError) *outDiagError = lastErr;
            return true;
        }
    }

    if (outDiagError) *outDiagError = lastErr;
    return false;
}

} // namespace ai_detail

std::string extractJsonFromLlmOutput(const std::string& llmText) {
    std::string s = ai_detail::stripThinkBlocks(llmText);
    std::string firstBalanced;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '{') continue;
        size_t end = ai_detail::findBalancedJsonObjectEnd(s, i);
        if (end == std::string::npos) continue;
        std::string cand = s.substr(i, end - i);
        if (firstBalanced.empty()) firstBalanced = cand;
        JsonValue probe;
        std::string err;
        if (ai_detail::tryParseObjectStrictOrRepaired(cand, probe, err)) {
            return cand;
        }
        i = end - 1;
    }
    return firstBalanced;
}

namespace ai_detail {

namespace {

std::string collapseSentenceLineBreaks(const std::string& raw) {
    if (raw.find('\n') == std::string::npos && raw.find('\r') == std::string::npos) return raw;
    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
        if (raw[i] == '\r' || raw[i] == '\n') {
            while (i < raw.size() && (raw[i] == '\r' || raw[i] == '\n' || raw[i] == ' ' || raw[i] == '\t')) ++i;
            if (!out.empty() && i < raw.size() && out.back() != ' ') {
                // Only insert a space across line breaks when not joining two CJK ideographs/kana directly.
                size_t pPrev = out.size() - 1;
                while (pPrev > 0 && (static_cast<unsigned char>(out[pPrev]) & 0xC0) == 0x80) --pPrev;
                size_t tmpPrev = pPrev;
                uint32_t prevCp = decodeUtf8Codepoint(out, tmpPrev);
                size_t tmpNext = i;
                uint32_t nextCp = decodeUtf8Codepoint(raw, tmpNext);
                bool prevCjk = isCjkIdeographCp(prevCp) || isKanaCp(prevCp) || isUnspacedBrahmicCp(prevCp);
                bool nextCjk = isCjkIdeographCp(nextCp) || isKanaCp(nextCp) || isUnspacedBrahmicCp(nextCp);
                if (!(prevCjk && nextCjk)) out.push_back(' ');
            }
        } else {
            out.push_back(raw[i++]);
        }
    }
    return trimAscii(out);
}

double rebaseRelPosForCleanedSentence(const OcrHit& ocrHit, const std::string& cleanPlainSent) {
    const double baseRel = computeOcrWordRelPos(ocrHit);
    if (cleanPlainSent.empty() || ocrHit.sentence.empty() ||
        ocrHit.wordOffsetInSentence == std::string::npos ||
        ocrHit.wordOffsetInSentence >= ocrHit.sentence.size()) {
        return baseRel;
    }
    if (cleanPlainSent.size() >= ocrHit.sentence.size()) return baseRel;
    size_t subOff = ocrHit.sentence.find(cleanPlainSent);
    if (subOff == std::string::npos) {
        std::string lowFull = toLowerUtf8(ocrHit.sentence);
        std::string lowSub = toLowerUtf8(cleanPlainSent);
        if (lowFull.size() == ocrHit.sentence.size() && lowSub.size() == cleanPlainSent.size()) {
            subOff = lowFull.find(lowSub);
        }
    }
    if (subOff != std::string::npos &&
        ocrHit.wordOffsetInSentence >= subOff &&
        ocrHit.wordOffsetInSentence < subOff + cleanPlainSent.size()) {
        double relOffset = static_cast<double>(ocrHit.wordOffsetInSentence - subOff) + ocrHit.wordLenInSentence * 0.5;
        return std::clamp(relOffset / static_cast<double>(cleanPlainSent.size()), 0.0, 1.0);
    }
    return baseRel;
}

} // namespace

bool isBareSingleWordEcho(const std::string& plainSent, const std::string& targetWord) {
    const std::string cs = trimHighlightText(trimAscii(plainSent));
    if (cs.empty()) return true;
    const std::string cw = trimHighlightText(trimAscii(targetWord));
    if (cw.empty()) return false;
    const bool trMode = hasTurkishSpecificChars(cs) || hasTurkishSpecificChars(cw);
    if (toLowerUtf8(cs, trMode) == toLowerUtf8(cw, trMode)) return true;
    const std::string ks = buildCompactNormalizedKey(cs, false);
    const std::string kw = buildCompactNormalizedKey(cw, false);
    return !ks.empty() && ks == kw;
}

LlmJsonParseStatus parseAiExplainJsonDetailed(const std::string& rawLlm,
                                              const OcrHit& ocrHit,
                                              AiExplainResult& out,
                                              std::string* outDiagError,
                                              size_t* outRawAlignCount) {
    if (outRawAlignCount) *outRawAlignCount = 0;
    JsonValue obj;
    bool wasSalvaged = false;
    std::string diag;
    if (!parseLlmJsonObject(rawLlm, obj, &diag, &wasSalvaged) || !obj.isObject()) {
        if (outDiagError) *outDiagError = diag.empty() ? "Invalid JSON object" : diag;
        return LlmJsonParseStatus::InvalidJson;
    }

    bool hasWordField = obj.has("word") && obj.get("word").isString();
    std::string rawWord = hasWordField ? obj.get("word").asString() : ocrHit.word;
    std::string word = sanitizeAiWord(rawWord);
    std::string rawTypoOf = obj.get("typo_of").isString() ? obj.get("typo_of").asString() : "";
    std::string typoOf = sanitizeAiWord(rawTypoOf);
    std::string rawPhonetic = obj.get("phonetic").isString() ? trimAscii(obj.get("phonetic").asString()) : "";
    std::string rawLemma = obj.get("lemma").isString() ? trimAscii(obj.get("lemma").asString()) : "";
    std::string rawDictDef = obj.get("dict_def").isString() ? obj.get("dict_def").asString() : "";

    bool hasInSentenceField = obj.has("in_sentence") && obj.get("in_sentence").isBool();
    bool inSentence = hasInSentenceField ? obj.get("in_sentence").asBool(true) : true;
    std::string sent = obj.has("sentence")
        ? (obj.get("sentence").isString() ? collapseSentenceLineBreaks(trimAscii(obj.get("sentence").asString())) : "")
        : collapseSentenceLineBreaks(trimAscii(ocrHit.sentence));
    std::string trans = collapseSentenceLineBreaks(trimAscii(obj.get("translation").asString()));
    std::string hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
    std::string ctx = trimAscii(obj.get("context_meaning").asString());

    std::string cleanDictDef = sanitizeAiDictDef(rawDictDef);

    // Completeness guard for salvaged (truncated / tail-corrupted) JSON:
    // accept lossless recovery (e.g. cut off inside `alignments` or `highlight_in_translation`),
    // but reject if core fields (`sentence` / `translation` or `context_meaning`) were cut off mid-generation.
    if (wasSalvaged) {
        const bool expectedSentence = (hasInSentenceField && inSentence) ||
                                      (!hasInSentenceField && !sent.empty());
        if (expectedSentence && (trans.empty() || (hasInSentenceField && !obj.has("sentence")))) {
            if (outDiagError) *outDiagError = "Truncated before sentence/translation completed";
            return LlmJsonParseStatus::InvalidJson;
        }
        if (!expectedSentence && ctx.empty() && cleanDictDef.empty() && trans.empty()) {
            if (outDiagError) *outDiagError = "Truncated before context_meaning completed";
            return LlmJsonParseStatus::InvalidJson;
        }
    }

    if (!word.empty()) out.word = word;
    else if (hasWordField && trimAscii(rawWord).empty() && ocrHit.word.empty()) out.word.clear();
    else out.word = ocrHit.word;

    if (!typoOf.empty() && !out.word.empty()) {
        const bool trMode = hasTurkishSpecificChars(typoOf) || hasTurkishSpecificChars(out.word);
        if (toLowerUtf8(typoOf, trMode) == toLowerUtf8(out.word, trMode)) typoOf.clear();
    }
    out.typoOf = std::move(typoOf);

    const std::string plainSentPreview = trimAscii(parseHighlightMarkers(sent).text);
    // For hover typo fixes, the screen's verbatim sentence contains `typoOf` (e.g. "大家大喊 [[Juestic]]！");
    // for Main UI word searches, the AI-generated example sentence uses the corrected `word` (e.g. "maintains [[homeostasis]]").
    const std::string sentenceTargetWord =
        (!out.typoOf.empty() && !plainSentPreview.empty() &&
         !containsWholeWordUnicode(plainSentPreview, out.word) &&
         containsWholeWordUnicode(plainSentPreview, out.typoOf))
            ? out.typoOf : out.word;
    // Respect the LLM's explicit `in_sentence` decision across all scripts/languages; only guard against
    // degenerate single-word echo (or non-sentence OCR hover fallback when a non-schema model omitted both fields).
    const bool usedFallbackOcrSent =
        ocrHit.found && !ocrHit.word.empty() && !ocrHit.hasSentenceContext && !obj.has("sentence") && !hasInSentenceField;
    bool suppressSentence = (hasInSentenceField && !inSentence) || sent.empty() || usedFallbackOcrSent ||
        (!sentenceTargetWord.empty() && isBareSingleWordEcho(plainSentPreview, sentenceTargetWord));
    if (suppressSentence) {
        if (ctx.empty() && !trans.empty()) ctx = trimAscii(parseHighlightMarkers(trans).text);
        sent.clear();
        trans.clear();
        hlTrans.clear();
    }
    if (sent.empty() && trans.empty() && ctx.empty() && cleanDictDef.empty() && rawPhonetic.empty()) {
        if (outDiagError) *outDiagError = "Valid JSON with empty fields (no readable word)";
        return LlmJsonParseStatus::EmptyResponse;
    }

    out.sentence = HighlightedText{};
    out.translation = HighlightedText{};
    out.alignments.clear();
    const std::string plainSentForRebase = trimAscii(parseHighlightMarkers(sent).text);
    const double ocrRelPos = rebaseRelPosForCleanedSentence(ocrHit, plainSentForRebase);

    std::vector<std::pair<std::string, std::string>> rawAlignPairs;
    if (!suppressSentence && obj.has("alignments") && obj.get("alignments").isArray()) {
        rawAlignPairs = parseRawAlignmentPairs(obj.get("alignments"));
    }
    if (outRawAlignCount) *outRawAlignCount = rawAlignPairs.size();

    if (!sent.empty()) {
        if (sent.find("[[") != std::string::npos) {
            out.sentence = parseHighlightMarkers(sent);
            if (out.sentence.highlights.size() == 1 && !sentenceTargetWord.empty() && out.typoOf.empty()) {
                size_t dummyS = 0, dummyL = 0;
                if (!findWordSpanUnicode(out.sentence.text, out.word, false, dummyS, dummyL)) {
                    const auto& sp = out.sentence.highlights[0];
                    if (sp.start + sp.length <= out.sentence.text.size()) {
                        std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                        if (!hlWord.empty()) out.word = hlWord;
                    }
                }
            }
            const std::string& activeSentWord = sentenceTargetWord;
            if (!activeSentWord.empty() && !out.sentence.highlights.empty()) {
                const auto& sp = out.sentence.highlights[0];
                std::string hlTok = (sp.start + sp.length <= out.sentence.text.size())
                    ? out.sentence.text.substr(sp.start, sp.length) : "";
                std::string kHl = buildCompactNormalizedKey(hlTok, false);
                std::string kW = buildCompactNormalizedKey(activeSentWord, false);
                bool matchesWord = (!kHl.empty() && !kW.empty()) &&
                    (kHl == kW || isLemmaOfToken(kW, kHl) || isLemmaOfToken(kHl, kW) ||
                     (countUtf8Codepoints(kW) >= 3 && kHl.size() > kW.size() && kHl.compare(0, kW.size(), kW) == 0));
                if (!matchesWord || out.sentence.highlights.size() > 1) {
                    auto reHl = highlightWordInSentence(out.sentence.text, activeSentWord, ocrRelPos);
                    if (!reHl.highlights.empty()) out.sentence = std::move(reHl);
                }
            }
            if (out.sentence.highlights.empty() && !activeSentWord.empty()) {
                out.sentence = highlightWordInSentence(out.sentence.text, activeSentWord, ocrRelPos);
            }
        } else {
            out.sentence = highlightWordInSentence(sent, sentenceTargetWord, ocrRelPos);
        }

        const bool isSyntheticMainWord = (!ocrHit.word.empty() && ocrHit.sentence == ocrHit.word &&
                                          toLowerUtf8(out.word) == toLowerUtf8(ocrHit.word));
        if (out.typoOf.empty() && !isSyntheticMainWord && !out.word.empty() && out.sentence.highlights.size() == 1 &&
            !containsWholeWordUnicode(out.sentence.text, out.word)) {
            const auto& sp = out.sentence.highlights[0];
            if (sp.start + sp.length <= out.sentence.text.size()) {
                std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                if (!hlWord.empty() && toLowerUtf8(hlWord) != toLowerUtf8(out.word)) {
                    std::string lowW = toLowerUtf8(out.word), lowHl = toLowerUtf8(hlWord);
                    bool isInflection = isLemmaOfToken(lowW, hlWord);
                    bool isOverStemmed = (countUtf8Codepoints(lowW) >= 4 && lowHl.size() > lowW.size() &&
                                          lowHl.compare(0, lowW.size(), lowW) == 0);
                    if (isInflection || isOverStemmed) out.word = hlWord;
                }
            }
        }
    }

    if (!trans.empty()) {
        out.translation = parseHighlightMarkers(trans);
        const double srcRelPos = computeHighlightRelPos(out.sentence, ocrRelPos);
        const std::string& alignLookupWord = sentenceTargetWord;
        if (hlTrans.empty() && !rawAlignPairs.empty() && !alignLookupWord.empty()) {
            hlTrans = findAlignedTargetHintForWord(out.sentence, alignLookupWord, rawAlignPairs);
        }
        reconcileTranslationHighlight(out.translation, hlTrans, ctx, out.word, srcRelPos);
    }
    if (!out.sentence.text.empty() && !out.translation.text.empty()) {
        out.alignments = resolveWordAlignments(out.sentence, out.translation, rawAlignPairs);
        out.hasLlmAlignments = !rawAlignPairs.empty();
    }
    out.phonetic = normalizePhoneticForWord(out.word, rawPhonetic);
    out.lemma = sanitizeAiWord(rawLemma);
    if (!out.lemma.empty() && !out.word.empty()) {
        const bool trMode = hasTurkishSpecificChars(out.word) || hasTurkishSpecificChars(out.lemma);
        if (toLowerUtf8(out.lemma, trMode) == toLowerUtf8(out.word, trMode)) out.lemma.clear();
    }
    out.dictDef = std::move(cleanDictDef);
    out.contextMeaning = ctx;
    out.ok = true;
    return wasSalvaged ? LlmJsonParseStatus::OkSalvaged : LlmJsonParseStatus::Ok;
}

bool tryExtractPartialStreamingHoverJson(const std::string& accumulatedJson,
                                         const std::string& fallbackWord,
                                         AiExplainResult& outPartial) {
    // Locate top-level `"in_sentence"` key after a comma (outside string literals) so we know
    // `word`, `typo_of`, `phonetic`, `lemma`, `dict_def`, and `context_meaning` have completed.
    size_t objStart = accumulatedJson.find('{');
    if (objStart == std::string::npos) return false;

    bool inStr = false, esc = false;
    int depth = 0;
    size_t lastCommaAtDepth1 = std::string::npos;
    size_t cutPos = std::string::npos;
    for (size_t i = objStart; i < accumulatedJson.size(); ++i) {
        char c = accumulatedJson[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') {
            if (depth == 1 && lastCommaAtDepth1 != std::string::npos &&
                accumulatedJson.compare(i, 13, "\"in_sentence\"") == 0) {
                cutPos = lastCommaAtDepth1;
                break;
            }
            inStr = true;
        } else if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            --depth;
            if (depth <= 0) break;
        } else if (c == ',' && depth == 1) {
            lastCommaAtDepth1 = i;
        }
    }
    if (cutPos == std::string::npos || cutPos <= objStart) return false;

    JsonValue obj;
    std::string closedPrefix = accumulatedJson.substr(objStart, cutPos - objStart) + "}";
    if (!JsonValue::parse(closedPrefix, obj) || !obj.isObject()) return false;

    std::string typo = sanitizeAiWord(obj.get("typo_of").asString());
    if (!typo.empty()) return false; // Wait for full pass to validate spelling typo corrections

    std::string word = sanitizeAiWord(obj.get("word").asString());
    if (word.empty()) word = sanitizeAiWord(fallbackWord);
    std::string ctx = trimAscii(obj.get("context_meaning").asString());
    if (word.empty() || ctx.empty()) return false;

    outPartial = AiExplainResult{};
    outPartial.ok = true;
    outPartial.isPartial = true;
    outPartial.word = word;
    outPartial.phonetic = normalizePhoneticForWord(word, obj.get("phonetic").asString());
    outPartial.lemma = sanitizeAiWord(obj.get("lemma").asString());
    if (!outPartial.lemma.empty()) {
        const bool trMode = hasTurkishSpecificChars(word) || hasTurkishSpecificChars(outPartial.lemma);
        if (toLowerUtf8(outPartial.lemma, trMode) == toLowerUtf8(word, trMode)) outPartial.lemma.clear();
    }
    outPartial.dictDef = sanitizeAiDictDef(obj.get("dict_def").asString());
    outPartial.contextMeaning = std::move(ctx);
    return true;
}

bool tryExtractStreamingFastTranslateProgress(const std::string& accumulatedJson,
                                              const std::string& targetWord,
                                              FastTranslateStreamState& outState) {
    outState = FastTranslateStreamState{};
    size_t objStart = accumulatedJson.find('{');
    if (objStart == std::string::npos) return false;

    bool inStr = false, esc = false;
    int depth = 0;
    size_t lastCommaAtDepth1 = std::string::npos;
    size_t inSentCutPos = std::string::npos, sentCutPos = std::string::npos;
    size_t transCutPos = std::string::npos, transKeyPos = std::string::npos;
    for (size_t i = objStart; i < accumulatedJson.size(); ++i) {
        char c = accumulatedJson[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') {
            if (depth == 1 && lastCommaAtDepth1 != std::string::npos) {
                if (inSentCutPos == std::string::npos && accumulatedJson.compare(i, 13, "\"in_sentence\"") == 0) {
                    inSentCutPos = lastCommaAtDepth1;
                } else if (sentCutPos == std::string::npos && accumulatedJson.compare(i, 10, "\"sentence\"") == 0) {
                    sentCutPos = lastCommaAtDepth1;
                } else if (accumulatedJson.compare(i, 13, "\"translation\"") == 0) {
                    transCutPos = lastCommaAtDepth1;
                    transKeyPos = i;
                    break;
                }
            }
            inStr = true;
        } else if (c == '{' || c == '[') { ++depth;
        } else if (c == '}' || c == ']') { if (--depth <= 0) break;
        } else if (c == ',' && depth == 1) { lastCommaAtDepth1 = i; }
    }

    const size_t cutPos = (transCutPos != std::string::npos) ? transCutPos
                        : (sentCutPos != std::string::npos ? sentCutPos : inSentCutPos);
    if (cutPos == std::string::npos || cutPos <= objStart) return false;

    JsonValue obj;
    if (!JsonValue::parse(accumulatedJson.substr(objStart, cutPos - objStart) + "}", obj) || !obj.isObject()) {
        return false;
    }
    std::string ctx = trimAscii(obj.get("context_meaning").asString());
    if (ctx.empty()) return false;
    outState.contextMeaning = std::move(ctx);
    if (obj.has("in_sentence") && obj.get("in_sentence").isBool()) {
        outState.hasInSentence = true;
        outState.inSentence = obj.get("in_sentence").asBool(true);
    }
    if (transCutPos == std::string::npos) return true;
    if (!outState.hasInSentence || outState.inSentence) {
        std::string rawSent = obj.get("sentence").isString()
            ? collapseSentenceLineBreaks(trimAscii(obj.get("sentence").asString())) : std::string{};
        std::string plainSent = trimAscii(parseHighlightMarkers(rawSent).text);
        if (!plainSent.empty() && !isBareSingleWordEcho(plainSent, targetWord)) {
            outState.cleanedSentence = (rawSent.find("[[") != std::string::npos)
                ? parseHighlightMarkers(rawSent)
                : highlightWordInSentence(rawSent, targetWord);
            if (outState.cleanedSentence.highlights.empty() && !targetWord.empty()) {
                outState.cleanedSentence = highlightWordInSentence(outState.cleanedSentence.text, targetWord);
            }
        }
    }
    if (outState.hasInSentence && !outState.inSentence) return true;

    // Decode any already-arrived characters of `"translation": "..."` safely across escape & UTF-8 boundaries.
    size_t p = transKeyPos + 13;
    skipJsonWs(accumulatedJson, p);
    if (p >= accumulatedJson.size() || accumulatedJson[p] != ':') return true;
    ++p;
    skipJsonWs(accumulatedJson, p);
    if (p >= accumulatedJson.size() || accumulatedJson[p] != '"') return true;

    size_t safeEnd = p + 1;
    for (size_t i = p + 1; i < accumulatedJson.size(); ) {
        char c = accumulatedJson[i];
        if (c == '"') { safeEnd = i; break; }
        if (c == '\\') {
            if (i + 1 >= accumulatedJson.size()) break;
            char e = accumulatedJson[i + 1];
            if (e == 'u') {
                if (i + 5 >= accumulatedJson.size() ||
                    !isHexChar(accumulatedJson[i + 2]) || !isHexChar(accumulatedJson[i + 3]) ||
                    !isHexChar(accumulatedJson[i + 4]) || !isHexChar(accumulatedJson[i + 5])) {
                    break;
                }
                const char h0 = static_cast<char>(accumulatedJson[i + 2] | 0x20);
                const char h1 = static_cast<char>(accumulatedJson[i + 3] | 0x20);
                if (h0 == 'd' && ((h1 >= '8' && h1 <= '9') || (h1 >= 'a' && h1 <= 'b'))) {
                    if (i + 11 >= accumulatedJson.size() ||
                        accumulatedJson[i + 6] != '\\' || accumulatedJson[i + 7] != 'u' ||
                        !isHexChar(accumulatedJson[i + 8]) || !isHexChar(accumulatedJson[i + 9]) ||
                        !isHexChar(accumulatedJson[i + 10]) || !isHexChar(accumulatedJson[i + 11])) {
                        break;
                    }
                    i += 12; safeEnd = i; continue;
                }
                i += 6; safeEnd = i; continue;
            }
            i += 2; safeEnd = i; continue;
        }
        const unsigned char b = static_cast<unsigned char>(c);
        size_t cpLen = (b < 0x80u) ? 1 : ((b & 0xE0u) == 0xC0u) ? 2 : ((b & 0xF0u) == 0xE0u) ? 3 : ((b & 0xF8u) == 0xF0u) ? 4 : 1;
        if (i + cpLen > accumulatedJson.size()) break;
        bool validCont = true;
        for (size_t k = 1; k < cpLen; ++k) {
            if ((static_cast<unsigned char>(accumulatedJson[i + k]) & 0xC0u) != 0x80u) { validCont = false; break; }
        }
        i += validCont ? cpLen : 1;
        safeEnd = i;
    }

    if (safeEnd > p + 1) {
        JsonValue strVal;
        if (JsonValue::parse(repairLlmJsonSyntax(accumulatedJson.substr(p, safeEnd - p) + "\""), strVal) && strVal.isString()) {
            std::string decoded = collapseSentenceLineBreaks(strVal.asString());
            bool openPair = false;
            size_t openPos = std::string::npos;
            for (size_t k = 0; k + 1 < decoded.size(); ++k) {
                if (!openPair && decoded[k] == '[' && decoded[k + 1] == '[') { openPair = true; openPos = k; ++k; }
                else if (openPair && decoded[k] == ']' && decoded[k + 1] == ']') { openPair = false; openPos = std::string::npos; ++k; }
            }
            if (openPair && openPos != std::string::npos) {
                if (!decoded.empty() && decoded.back() == ']') decoded.pop_back();
                if (trimAscii(decoded.substr(openPos + 2)).empty()) decoded.erase(openPos);
                else decoded += "]]";
            } else if (!decoded.empty() && decoded.back() == '[') {
                decoded.pop_back();
            }
            if (!decoded.empty()) outState.partialTranslation = parseHighlightMarkers(decoded);
        }
    }
    return true;
}

bool tryExtractStreamingFastTranslateProgress(const std::string& accumulatedJson,
                                              std::string& outContextMeaning,
                                              HighlightedText& outPartialTranslation) {
    FastTranslateStreamState st;
    if (!tryExtractStreamingFastTranslateProgress(accumulatedJson, {}, st)) {
        outContextMeaning.clear();
        outPartialTranslation = HighlightedText{};
        return false;
    }
    outContextMeaning = std::move(st.contextMeaning);
    outPartialTranslation = std::move(st.partialTranslation);
    return true;
}

bool tryExtractPartialFastTranslateJson(const std::string& accumulatedJson,
                                        std::string& outContextMeaning) {
    HighlightedText unusedTr;
    return tryExtractStreamingFastTranslateProgress(accumulatedJson, outContextMeaning, unusedTr);
}

} // namespace ai_detail

bool parseAiExplainJson(const std::string& rawLlm,
                        const OcrHit& ocrHit,
                        AiExplainResult& out) {
    auto st = ai_detail::parseAiExplainJsonDetailed(rawLlm, ocrHit, out);
    return st == ai_detail::LlmJsonParseStatus::Ok ||
           st == ai_detail::LlmJsonParseStatus::OkSalvaged;
}

} // namespace hoverdict
