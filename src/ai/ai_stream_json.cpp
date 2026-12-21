#include "ai/ai_internal.h"
#include "audio/tts_lang.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"

namespace hoverdict {

namespace ai_detail {

// Defined in ai_protocol.cpp
std::string collapseSentenceLineBreaks(const std::string& raw);

namespace {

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

} // namespace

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
    outPartial.sourceLang = normalizeLanguageHintTag(obj.get("lang").asString());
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
    size_t transCutPos = std::string::npos, transKeyPos = std::string::npos, transKeyLen = 0;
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
                } else if (sentCutPos == std::string::npos &&
                           (accumulatedJson.compare(i, 10, "\"sentence\"") == 0 ||
                            accumulatedJson.compare(i, 3, "\"s\"") == 0)) {
                    sentCutPos = lastCommaAtDepth1;
                } else if (accumulatedJson.compare(i, 13, "\"translation\"") == 0) {
                    transCutPos = lastCommaAtDepth1;
                    transKeyPos = i;
                    transKeyLen = 13;
                    break;
                } else if (accumulatedJson.compare(i, 3, "\"t\"") == 0) {
                    transCutPos = lastCommaAtDepth1;
                    transKeyPos = i;
                    transKeyLen = 3;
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
    const bool isCompact = !obj.has("context_meaning") && obj.has("m");
    std::string ctx = trimAscii((isCompact ? obj.get("m") : obj.get("context_meaning")).asString());
    if (ctx.empty()) return false;
    outState.contextMeaning = std::move(ctx);
    if (obj.has("in_sentence") && obj.get("in_sentence").isBool()) {
        outState.hasInSentence = true;
        outState.inSentence = obj.get("in_sentence").asBool(true);
    }
    if (transCutPos == std::string::npos) return true;
    if (!outState.hasInSentence || outState.inSentence) {
        const JsonValue& sVal = isCompact ? obj.get("s") : obj.get("sentence");
        std::string rawSent = sVal.isString()
            ? collapseSentenceLineBreaks(trimAscii(sVal.asString())) : std::string{};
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

    // Decode any already-arrived characters of `"translation": "..."` / `"t": "..."` safely across escape & UTF-8 boundaries.
    size_t p = transKeyPos + transKeyLen;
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

} // namespace hoverdict
