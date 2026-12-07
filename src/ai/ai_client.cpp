#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "common/i18n.h"
#include "common/json_lite.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/lemmatizer.h"
#include "ocr/sentence_extractor.h"

#include <chrono>

namespace hoverdict {

namespace {

bool matchPrefixAt(const std::string& s, size_t pos, const char* tok, size_t& tokLen) {
    tokLen = std::char_traits<char>::length(tok);
    return pos + tokLen <= s.size() && s.compare(pos, tokLen, tok) == 0;
}

bool matchSuffixAt(const std::string& s, size_t endPos, const char* tok, size_t& tokLen) {
    tokLen = std::char_traits<char>::length(tok);
    return endPos >= tokLen && s.compare(endPos - tokLen, tokLen, tok) == 0;
}

void trimHighlightSpanBounds(const std::string& s, size_t& start, size_t& end) {
    auto isSpaceAt = [&](size_t p, size_t& len) -> bool {
        if (p >= end) return false;
        unsigned char c = static_cast<unsigned char>(s[p]);
        if (c <= 0x20) { len = 1; return true; }
        if (matchPrefixAt(s, p, "\xC2\xA0", len)) return true;       // NBSP
        if (matchPrefixAt(s, p, "\xE3\x80\x80", len)) return true;   // Ideographic space
        return false;
    };
    auto isSpaceBefore = [&](size_t e, size_t& len) -> bool {
        if (e <= start) return false;
        unsigned char c = static_cast<unsigned char>(s[e - 1]);
        if (c <= 0x20) { len = 1; return true; }
        if (matchSuffixAt(s, e, "\xC2\xA0", len)) return true;
        if (matchSuffixAt(s, e, "\xE3\x80\x80", len)) return true;
        return false;
    };

    size_t step = 0;
    while (start < end && isSpaceAt(start, step)) start += step;
    while (end > start && isSpaceBefore(end, step)) end -= step;

    // Also strip stray outer quotes/punctuation if wrapped accidentally inside [[...]]
    const size_t wsStart = start;
    const size_t wsEnd = end;

    static const char* kLeadPunct[] = {
        "\"", "'", "(", "[", "{",
        "\xE2\x80\x9C", "\xE2\x80\x98", // “ ‘
        "\xEF\xBC\x88", "\xE3\x80\x8C", "\xE3\x80\x8E", "\xE3\x80\x8A" // （ 「 『 《
    };
    static const char* kTrailPunct[] = {
        ".", ",", ";", ":", "!", "?", "\"", "'", ")", "]", "}",
        "\xE2\x80\x9D", "\xE2\x80\x99", // ” ’
        "\xEF\xBC\x89", "\xE3\x80\x8D", "\xE3\x80\x8F", "\xE3\x80\x8B", // ） 」 』 》
        "\xE3\x80\x82", "\xEF\xBC\x8C", "\xEF\xBC\x9B", "\xEF\xBC\x9A", "\xEF\xBC\x81", "\xEF\xBC\x9F" // 。 ， ； ： ！ ？
    };

    bool changed = true;
    while (changed && start < end) {
        changed = false;
        while (start < end && isSpaceAt(start, step)) { start += step; changed = true; }
        for (const char* p : kLeadPunct) {
            if (matchPrefixAt(s, start, p, step) && start + step <= end) {
                start += step;
                changed = true;
                break;
            }
        }
    }
    changed = true;
    while (changed && end > start) {
        changed = false;
        while (end > start && isSpaceBefore(end, step)) { end -= step; changed = true; }
        for (const char* p : kTrailPunct) {
            if (matchSuffixAt(s, end, p, step) && end - step >= start) {
                end -= step;
                changed = true;
                break;
            }
        }
    }

    if (start >= end) {
        start = wsStart;
        end = wsEnd;
    }
}

bool isLemmaOfToken(const std::string& candidateBase, const std::string& surfaceToken) {
    std::string lowBase = toLowerAscii(trimAscii(candidateBase));
    std::string lowSurf = toLowerAscii(trimAscii(surfaceToken));
    if (lowBase.empty() || lowSurf.empty() || lowBase == lowSurf) return false;
    auto cands = generateLemmaCandidates(lowSurf);
    for (size_t i = 1; i < cands.size(); ++i) {
        if (cands[i] == lowBase) return true;
    }
    return false;
}

bool isNonCjkWordLetter(uint32_t cp) {
    return isUnicodeLetterCp(cp) && !isCjkIdeographCp(cp) && !isKanaCp(cp) && !isHangulCp(cp);
}

bool isUnicodeWordCharBefore(const std::string& s, size_t bytePos) {
    if (bytePos == 0 || bytePos > s.size()) return false;
    size_t p = bytePos - 1;
    while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) --p;
    size_t tmp = p;
    uint32_t cp = decodeUtf8Codepoint(s, tmp);
    return isNonCjkWordLetter(cp);
}

bool isUnicodeWordCharAt(const std::string& s, size_t bytePos) {
    if (bytePos >= s.size()) return false;
    size_t tmp = bytePos;
    uint32_t cp = decodeUtf8Codepoint(s, tmp);
    return isNonCjkWordLetter(cp);
}

bool tokenHasCjkOrKana(const std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isCjkIdeographCp(cp) || isKanaCp(cp)) return true;
    }
    return false;
}

size_t utf8CharCount(const std::string& s) {
    size_t n = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        decodeUtf8Codepoint(s, pos);
        ++n;
    }
    return n;
}

// Finds `needle` inside `haystack` using Unicode case-folding, returning the exact byte span in `haystack`.
bool findWordSpanUnicode(const std::string& haystack,
                         const std::string& needle,
                         bool wholeWord,
                         size_t& outStart,
                         size_t& outLen) {
    if (haystack.empty() || needle.empty()) return false;

    const bool trMode = hasTurkishSpecificChars(haystack) || hasTurkishSpecificChars(needle);
    std::string lowNeedle = toLowerUtf8(needle, trMode);
    if (lowNeedle.empty()) return false;

    // Build lowered haystack while mapping each lowered byte offset back to original haystack byte offset
    std::string lowHay;
    lowHay.reserve(haystack.size() + 8);
    std::vector<size_t> origOffs;
    origOffs.reserve(haystack.size() + 9);

    size_t pos = 0;
    while (pos < haystack.size()) {
        size_t origStart = pos;
        uint32_t cp = decodeUtf8Codepoint(haystack, pos);
        if (cp == 'I' && pos + 1 < haystack.size() &&
            static_cast<unsigned char>(haystack[pos]) == 0xCC &&
            static_cast<unsigned char>(haystack[pos + 1]) == 0x87) {
            pos += 2;
            origOffs.push_back(origStart);
            lowHay.push_back('i');
            continue;
        }
        std::string enc;
        encodeUtf8Codepoint(toLowerCodepoint(cp, trMode), enc);
        for (size_t k = 0; k < enc.size(); ++k) {
            origOffs.push_back(origStart);
            lowHay.push_back(enc[k]);
        }
    }
    origOffs.push_back(haystack.size());

    const bool cjkSubstr = tokenHasCjkOrKana(lowNeedle);
    size_t searchPos = 0;
    while ((searchPos = lowHay.find(lowNeedle, searchPos)) != std::string::npos) {
        size_t endPos = searchPos + lowNeedle.size();
        size_t origS = origOffs[searchPos];
        size_t origE = origOffs[endPos];
        bool ok = true;
        if (wholeWord && !cjkSubstr) {
            bool leftOk = (origS == 0) || !isUnicodeWordCharBefore(haystack, origS);
            bool rightOk = (origE >= haystack.size()) || !isUnicodeWordCharAt(haystack, origE);
            ok = leftOk && rightOk;
        }
        if (ok && origE > origS) {
            outStart = origS;
            outLen = origE - origS;
            return true;
        }
        searchPos += std::max<size_t>(1, lowNeedle.size());
    }
    return false;
}

bool containsWholeWordUnicode(const std::string& sentence, const std::string& word) {
    size_t s = 0, l = 0;
    return findWordSpanUnicode(sentence, word, true, s, l);
}

bool isSingleCjkChar(const std::string& s) {
    size_t pos = 0;
    if (s.empty()) return false;
    uint32_t cp = decodeUtf8Codepoint(s, pos);
    return pos == s.size() && isCjkIdeographCp(cp);
}

} // namespace

HighlightedText parseHighlightMarkers(const std::string& markedText) {
    HighlightedText res;
    if (markedText.empty()) return res;

    auto parsePair = [&](const std::string& openTag, const std::string& closeTag) -> bool {
        if (markedText.find(openTag) == std::string::npos) return false;
        res.text.clear();
        res.highlights.clear();
        size_t pos = 0;
        bool foundAny = false;
        while (pos < markedText.size()) {
            size_t s = markedText.find(openTag, pos);
            if (s == std::string::npos) {
                res.text.append(markedText, pos, markedText.size() - pos);
                break;
            }
            res.text.append(markedText, pos, s - pos);
            size_t contentStart = s + openTag.size();
            size_t e = markedText.find(closeTag, contentStart);
            if (e == std::string::npos) {
                // Unmatched tag: keep remainder raw
                res.text.append(markedText, s, markedText.size() - s);
                break;
            }
            std::string inner = markedText.substr(contentStart, e - contentStart);
            size_t afterClose = e + closeTag.size();

            // Deduplicate accidental double spaces when model writes "word [[ target ]] next"
            if (!res.text.empty() && res.text.back() == ' ') {
                size_t skip = 0;
                while (skip < inner.size() && inner[skip] == ' ') ++skip;
                if (skip > 0) inner.erase(0, skip);
            }
            if (afterClose < markedText.size() && markedText[afterClose] == ' ') {
                while (!inner.empty() && inner.back() == ' ') inner.pop_back();
            }

            size_t spanStart = res.text.size();
            res.text.append(inner);

            size_t hlStart = 0;
            size_t hlEnd = inner.size();
            trimHighlightSpanBounds(inner, hlStart, hlEnd);
            if (hlEnd > hlStart) {
                res.highlights.push_back({ spanStart + hlStart, hlEnd - hlStart });
                foundAny = true;
            }
            pos = afterClose;
        }
        return foundAny;
    };

    if (parsePair("[[", "]]")) return res;
    if (parsePair("<<", ">>")) return res;
    if (parsePair("**", "**")) return res;

    res.text = markedText;
    return res;
}

HighlightedText highlightWordInSentence(const std::string& sentence, const std::string& word) {
    HighlightedText res;
    res.text = sentence;
    if (sentence.empty() || word.empty()) return res;

    std::string cleanW = trimAscii(word);
    size_t ws = 0;
    size_t we = cleanW.size();
    trimHighlightSpanBounds(cleanW, ws, we);
    cleanW = cleanW.substr(ws, we - ws);
    if (cleanW.empty()) return res;

    // Pass 1: Unicode-aware whole-word match (direct substring for CJK/Kana, whole-word for Latin/Turkish/Arabic/Cyrillic)
    size_t matchS = 0, matchL = 0;
    if (findWordSpanUnicode(sentence, cleanW, true, matchS, matchL)) {
        res.highlights.push_back({ matchS, matchL });
        return res;
    }

    // Pass 2: English inflection / lemma-aware whole-word match
    std::string lowSent = toLowerAscii(sentence);
    std::string lowWord = toLowerAscii(cleanW);
    auto isWordCharAt = [&](size_t idx) -> bool {
        return idx < lowSent.size() && isAsciiAlpha(lowSent[idx]);
    };

    if (res.highlights.empty()) {
        size_t i = 0;
        while (i < lowSent.size()) {
            if (!isAsciiAlpha(lowSent[i])) {
                ++i;
                continue;
            }
            size_t start = i;
            while (i < lowSent.size() && (isAsciiAlpha(lowSent[i]) || lowSent[i] == '\'' || lowSent[i] == '-')) {
                ++i;
            }
            size_t end = i;
            while (end > start && !isAsciiAlpha(lowSent[end - 1])) --end;
            if (end > start) {
                std::string tok = lowSent.substr(start, end - start);
                if (isLemmaOfToken(lowWord, tok)) {
                    res.highlights.push_back({ start, end - start });
                    break;
                }
            }
        }
    }

    // Pass 3: Unicode prefix fallback (handles Turkish agglutinative suffixes like "güneş" in "güneşli"
    // or English over-stemmed "represent" in "representations")
    if (res.highlights.empty() && utf8CharCount(cleanW) >= 3) {
        size_t pS = 0, pL = 0;
        if (findWordSpanUnicode(sentence, cleanW, false, pS, pL) &&
            (pS == 0 || !isUnicodeWordCharBefore(sentence, pS))) {
            size_t end = pS + pL;
            if (!tokenHasCjkOrKana(cleanW)) {
                while (end < sentence.size() && isUnicodeWordCharAt(sentence, end)) {
                    size_t tmp = end;
                    decodeUtf8Codepoint(sentence, tmp);
                    end = tmp;
                }
            }
            res.highlights.push_back({ pS, end - pS });
        }
    }
    return res;
}

std::string sanitizeAiWord(const std::string& rawWord) {
    std::string s = trimAscii(rawWord);
    if (s.empty()) return {};

    // Normalize smart quotes / unicode hyphens / soft hyphens
    std::string norm;
    norm.reserve(s.size());
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0xAD) {
            i += 2; // Strip U+00AD soft hyphen
        } else if (c == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80) {
            unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if (b2 == 0x98 || b2 == 0x99) {
                norm.push_back('\'');
                i += 3;
                continue;
            }
            if (b2 == 0x90 || b2 == 0x91 || b2 == 0x93 || b2 == 0x94) {
                norm.push_back('-');
                i += 3;
                continue;
            }
            norm.push_back(s[i]);
            ++i;
        } else {
            norm.push_back(s[i]);
            ++i;
        }
    }
    s = std::move(norm);

    // Strip accidental inline highlight markers like [[Protenix]] or **Protenix**
    if (s.find("[[") != std::string::npos ||
        s.find("<<") != std::string::npos ||
        s.find("**") != std::string::npos) {
        s = trimAscii(parseHighlightMarkers(s).text);
    }
    if (s.empty()) return {};

    size_t start = 0;
    size_t end = s.size();
    trimHighlightSpanBounds(s, start, end);
    s = s.substr(start, end - start);
    if (s.empty() || s.size() > 64) return {};

    int spaceCount = 0;
    bool hasWordChar = false;
    for (unsigned char c : s) {
        if (c == '\r' || c == '\n' || c == '\t') return {};
        if (c == ' ') {
            ++spaceCount;
            if (spaceCount > 2) return {}; // Reject full-sentence hallucinations
        } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c >= 0x80) {
            hasWordChar = true;
        }
    }
    if (!hasWordChar) return {};
    return s;
}

bool shouldReplaceOcrWordWithAiWord(const std::string& ocrWord,
                                    const DictEntry& initialDict,
                                    const std::string& aiWord,
                                    const std::string& aiSentence) {
    std::string cleanAi = sanitizeAiWord(aiWord);
    if (cleanAi.empty()) return false;

    std::string cleanOcr = trimAscii(ocrWord);
    if (cleanOcr.empty()) return true;

    // Provisional single CJK character -> always let VLM expand to the full Chinese compound word!
    if (isSingleCjkChar(cleanOcr) && cleanAi != cleanOcr && cleanAi.find(cleanOcr) != std::string::npos) {
        return true;
    }

    const bool trMode = hasTurkishSpecificChars(cleanAi) || hasTurkishSpecificChars(cleanOcr);
    std::string lowAi = toLowerUtf8(cleanAi, trMode);
    std::string lowOcr = toLowerUtf8(cleanOcr, trMode);

    if (lowAi == lowOcr) {
        return !initialDict.found && cleanAi != cleanOcr;
    }

    if (initialDict.found) {
        if (!initialDict.lemma.empty() && toLowerUtf8(initialDict.lemma, trMode) == lowAi) {
            return false;
        }
        if (isLemmaOfToken(lowAi, cleanOcr)) {
            return false;
        }
        if (!aiSentence.empty() &&
            containsWholeWordUnicode(aiSentence, cleanOcr) &&
            !containsWholeWordUnicode(aiSentence, cleanAi)) {
            return false;
        }
    }

    return true;
}

std::string extractJsonFromLlmOutput(const std::string& llmText) {
    std::string s = llmText;

    // Strip optional reasoning block <think>...</think> emitted by some local reasoning models
    while (true) {
        size_t t0 = s.find("<think>");
        if (t0 == std::string::npos) break;
        size_t t1 = s.find("</think>", t0);
        if (t1 == std::string::npos) {
            s.erase(t0);
            break;
        }
        s.erase(t0, (t1 + 8) - t0);
    }

    // Locate outermost balanced JSON object { ... }
    size_t start = s.find('{');
    if (start == std::string::npos) return {};

    int depth = 0;
    bool inStr = false;
    bool esc = false;
    for (size_t i = start; i < s.size(); ++i) {
        char c = s[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
        } else {
            if (c == '"') inStr = true;
            else if (c == '{') ++depth;
            else if (c == '}') {
                if (--depth == 0) {
                    return s.substr(start, i - start + 1);
                }
            }
        }
    }
    return {};
}

namespace {

bool callChatCompletion(const std::string& endpoint,
                        const std::string& model,
                        const std::string& apiKey,
                        const std::string& systemPrompt,
                        const std::string& userText,
                        const std::vector<uint8_t>* jpegImage,
                        int maxTokens,
                        int timeoutMs,
                        const std::atomic<bool>* cancelFlag,
                        std::string& outAssistantText,
                        std::string& outError,
                        bool requireJson = true) {
    JsonValue payload = JsonValue::object();
    payload["model"] = model;
    payload["temperature"] = requireJson ? 0.1 : 0.3;
    payload["max_tokens"] = maxTokens;
    if (requireJson) {
        // Enforce valid JSON via grammar-constrained sampling on llama-server, Ollama, OpenAI, Gemini, DeepSeek!
        JsonValue respFmt = JsonValue::object();
        respFmt["type"] = "json_object";
        payload["response_format"] = std::move(respFmt);
    }

    JsonValue messages = JsonValue::array();

    if (!systemPrompt.empty()) {
        JsonValue sysMsg = JsonValue::object();
        sysMsg["role"] = "system";
        sysMsg["content"] = systemPrompt;
        messages.push_back(std::move(sysMsg));
    }

    JsonValue userMsg = JsonValue::object();
    userMsg["role"] = "user";
    if (jpegImage && !jpegImage->empty()) {
        JsonValue parts = JsonValue::array();

        JsonValue textPart = JsonValue::object();
        textPart["type"] = "text";
        textPart["text"] = userText;
        parts.push_back(std::move(textPart));

        JsonValue imgPart = JsonValue::object();
        imgPart["type"] = "image_url";
        JsonValue imgUrl = JsonValue::object();
        imgUrl["url"] = "data:image/jpeg;base64," + base64Encode(jpegImage->data(), jpegImage->size());
        imgPart["image_url"] = std::move(imgUrl);
        parts.push_back(std::move(imgPart));

        userMsg["content"] = std::move(parts);
    } else {
        userMsg["content"] = userText;
    }
    messages.push_back(std::move(userMsg));
    payload["messages"] = std::move(messages);

    HttpResponse resp = httpPostJson(endpoint, payload.dump(), apiKey, timeoutMs, cancelFlag);
    // Graceful fallback if a custom OpenAI-compatible server rejects response_format with HTTP 400/422
    if (requireJson && (resp.statusCode == 400 || resp.statusCode == 422)) {
        payload.asObjectMut().erase("response_format");
        resp = httpPostJson(endpoint, payload.dump(), apiKey, timeoutMs, cancelFlag);
    }
    if (!resp.ok()) {
        outError = resp.error.empty()
            ? ("HTTP " + std::to_string(resp.statusCode))
            : resp.error;
        return false;
    }

    JsonValue root;
    if (!JsonValue::parse(resp.body, root) || !root.isObject()) {
        outError = "Invalid JSON response from model endpoint";
        return false;
    }
    const auto& choices = root.get("choices");
    if (!choices.isArray() || choices.asArray().empty()) {
        outError = "Model response missing choices";
        return false;
    }
    const auto& msg = choices.asArray()[0].get("message");
    outAssistantText = msg.get("content").asString();
    if (outAssistantText.empty()) {
        outError = "Empty content from model";
        return false;
    }
    return true;
}

std::string stripThinkBlocks(std::string s) {
    while (true) {
        size_t t0 = s.find("<think>");
        if (t0 == std::string::npos) break;
        size_t t1 = s.find("</think>", t0);
        if (t1 == std::string::npos) {
            s.erase(t0);
            break;
        }
        s.erase(t0, (t1 + 8) - t0);
    }
    return trimAscii(s);
}

std::string wrapWordWithBrackets(const std::string& sentence, const std::string& word) {
    HighlightedText hl = highlightWordInSentence(sentence, word);
    if (hl.highlights.empty()) return sentence;
    const auto& sp = hl.highlights[0];
    if (sp.start + sp.length > hl.text.size()) return sentence;
    return hl.text.substr(0, sp.start) + "[[" + hl.text.substr(sp.start, sp.length) + "]]" +
           hl.text.substr(sp.start + sp.length);
}

bool containsCjkChars(const std::string& utf8) {
    for (size_t i = 0; i + 2 < utf8.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(utf8[i]);
        if (c >= 0xE4 && c <= 0xE9) return true;
    }
    return false;
}

} // namespace

std::string formatScreenContextForPrompt(const ScreenContext* screenCtx,
                                         const std::vector<std::string>& nearbyUiTexts) {
    std::string out;
    if (screenCtx && !screenCtx->empty()) {
        out += "Screen context: ";
        if (screenCtx->surfaceKind == "desktop") {
            out += "Windows Desktop (explorer.exe)";
        } else if (screenCtx->surfaceKind == "taskbar") {
            out += "Windows Taskbar (explorer.exe)";
        } else {
            out += (screenCtx->surfaceKind == "fullscreen") ? "Fullscreen app" : "App window";
            if (!screenCtx->windowTitle.empty()) {
                out += " title=\"" + screenCtx->windowTitle + "\"";
            }
            if (!screenCtx->processName.empty()) {
                out += " (process: " + screenCtx->processName + ")";
            }
        }
    }
    if (!nearbyUiTexts.empty()) {
        std::string joined;
        for (const auto& s : nearbyUiTexts) {
            std::string t = trimAscii(s);
            if (t.empty()) continue;
            if (!joined.empty()) joined += " | ";
            if (joined.size() + t.size() > 240) break;
            joined += t;
        }
        if (!joined.empty()) {
            if (!out.empty()) out += "\n";
            out += "Nearby visible UI/screen text: " + joined;
        }
    }
    return out;
}

bool parseAiExplainJson(const std::string& rawLlm,
                        const OcrHit& ocrHit,
                        AiExplainResult& out) {
    std::string jsonText = extractJsonFromLlmOutput(rawLlm);
    if (jsonText.empty()) return false;

    JsonValue obj;
    if (!JsonValue::parse(jsonText, obj) || !obj.isObject()) return false;

    bool hasWordField = obj.has("word") && obj.get("word").isString();
    std::string rawWord = hasWordField ? obj.get("word").asString() : ocrHit.word;
    std::string word = sanitizeAiWord(rawWord);

    bool hasInSentenceField = obj.has("in_sentence") && obj.get("in_sentence").isBool();
    bool inSentence = hasInSentenceField ? obj.get("in_sentence").asBool(true) : true;

    bool hasSentenceField = obj.has("sentence");
    std::string sent;
    if (hasSentenceField) {
        sent = obj.get("sentence").isString() ? trimAscii(obj.get("sentence").asString()) : "";
    } else {
        sent = trimAscii(ocrHit.sentence);
    }

    std::string trans = trimAscii(obj.get("translation").asString());
    std::string hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
    std::string ctx = trimAscii(obj.get("context_meaning").asString());

    // If the model explicitly returned empty "word" when OCR also had no word (blank area),
    // keep out.word empty so Vision fallback won't show a bogus popup.
    if (!word.empty()) {
        out.word = word;
    } else if (hasWordField && trimAscii(rawWord).empty() && ocrHit.word.empty()) {
        out.word.clear();
    } else {
        out.word = ocrHit.word;
    }

    // Never force sentence extraction / translation components when the hovered word is NOT inside a real sentence:
    //  1) Model explicitly reported `"in_sentence": false`
    //  2) Model left `"sentence"` empty
    //  3) In word-lookup mode (`!out.word.empty()`), the returned `"sentence"` is just a standalone word echo
    //     or short non-sentence UI label (e.g. "Play", "Load Game", "Adobe Acrobat", "File Edit View")
    bool suppressSentence = false;
    if (hasInSentenceField && !inSentence) {
        suppressSentence = true;
    } else if (sent.empty()) {
        suppressSentence = true;
    } else if (!out.word.empty()) {
        std::string plainSent = trimAscii(parseHighlightMarkers(sent).text);
        if (!textLooksLikeSentenceContext(plainSent, out.word)) {
            suppressSentence = true;
        }
    }

    if (suppressSentence) {
        // Safety net: if a model put the contextual meaning into `translation` while leaving `context_meaning` blank,
        // promote it to `context_meaning` so the user still gets the answer without a bogus sentence box!
        if (ctx.empty() && !trans.empty()) {
            ctx = trimAscii(parseHighlightMarkers(trans).text);
        }
        sent.clear();
        trans.clear();
        hlTrans.clear();
    }

    if (sent.empty() && trans.empty() && ctx.empty()) return false;

    out.sentence = HighlightedText{};
    out.translation = HighlightedText{};

    if (!sent.empty()) {
        if (sent.find("[[") != std::string::npos) {
            out.sentence = parseHighlightMarkers(sent);
            // If the model highlighted the true word in `sentence` while echoing a wrong OCR hint in `word`,
            // recover the highlighted word when `out.word` doesn't even appear in `sentence`.
            if (out.sentence.highlights.size() == 1 && !out.word.empty()) {
                size_t dummyS = 0, dummyL = 0;
                if (!findWordSpanUnicode(out.sentence.text, out.word, false, dummyS, dummyL)) {
                    const auto& sp = out.sentence.highlights[0];
                    if (sp.start + sp.length <= out.sentence.text.size()) {
                        std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                        if (!hlWord.empty()) out.word = hlWord;
                    }
                }
            }
            if (out.sentence.highlights.empty() && !out.word.empty()) {
                out.sentence = highlightWordInSentence(out.sentence.text, out.word);
            }
        } else {
            out.sentence = highlightWordInSentence(sent, out.word);
        }

        // Reconcile `out.word` with the exact surface token highlighted in `out.sentence` when
        // the model lemmatized (e.g. "facilitate" for "facilitating", "representation" for
        // "representations") or over-stemmed ("represent" for "representations"), so downstream
        // dictionary lookup and lemmatization UI behave identically to direct OCR word picking.
        const bool isSyntheticMainWord = (!ocrHit.word.empty() && ocrHit.sentence == ocrHit.word &&
                                          toLowerUtf8(out.word) == toLowerUtf8(ocrHit.word));
        if (!isSyntheticMainWord && !out.word.empty() && out.sentence.highlights.size() == 1 &&
            !containsWholeWordUnicode(out.sentence.text, out.word)) {
            const auto& sp = out.sentence.highlights[0];
            if (sp.start + sp.length <= out.sentence.text.size()) {
                std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                if (!hlWord.empty() && toLowerUtf8(hlWord) != toLowerUtf8(out.word)) {
                    std::string lowW = toLowerUtf8(out.word);
                    std::string lowHl = toLowerUtf8(hlWord);
                    bool isInflection = isLemmaOfToken(lowW, hlWord);
                    bool isOverStemmedPrefix = (utf8CharCount(lowW) >= 4 && lowHl.size() > lowW.size() &&
                                                lowHl.compare(0, lowW.size(), lowW) == 0);
                    if (isInflection || isOverStemmedPrefix) {
                        out.word = hlWord;
                    }
                }
            }
        }
    }
    if (!trans.empty()) {
        out.translation = parseHighlightMarkers(trans);
        // Fallback 1: use dedicated `highlight_in_translation` field when model omits [[...]] inline markers
        if (out.translation.highlights.empty() && !hlTrans.empty()) {
            auto cleanHl = parseHighlightMarkers(hlTrans).text;
            size_t hs = 0, he = cleanHl.size();
            trimHighlightSpanBounds(cleanHl, hs, he);
            cleanHl = cleanHl.substr(hs, he - hs);
            if (!cleanHl.empty()) {
                size_t pS = 0, pL = 0;
                if (findWordSpanUnicode(out.translation.text, cleanHl, false, pS, pL)) {
                    out.translation.highlights.push_back({ pS, pL });
                }
            }
        }
        // Fallback 2: check if a core gloss phrase from context_meaning appears in translation (works for CJK & non-CJK!)
        if (out.translation.highlights.empty() && !ctx.empty()) {
            std::string cur;
            auto tryToken = [&](const std::string& rawTok) {
                if (!out.translation.highlights.empty()) return;
                std::string tok = trimAscii(rawTok);
                if (tok.empty()) return;
                bool isCjk = tokenHasCjkOrKana(tok);
                if (isCjk ? (tok.size() < 6) : (utf8CharCount(tok) < 3)) return;
                size_t pS = 0, pL = 0;
                if (findWordSpanUnicode(out.translation.text, tok, !isCjk, pS, pL)) {
                    out.translation.highlights.push_back({ pS, pL });
                }
            };
            for (size_t i = 0; i < ctx.size(); ++i) {
                unsigned char c = static_cast<unsigned char>(ctx[i]);
                if (c == ';' || c == ',' || c == '(' || c == ')' ||
                    (c == 0xEF && i + 2 < ctx.size())) {
                    tryToken(cur);
                    cur.clear();
                    if (c == 0xEF) i += 2;
                } else {
                    cur.push_back(ctx[i]);
                }
            }
            tryToken(cur);
        }
    }
    out.contextMeaning = ctx;
    out.ok = true;
    return true;
}

namespace {

size_t countUtf8Codepoints(const std::string& s) {
    size_t pos = 0, count = 0;
    while (pos < s.size()) {
        decodeUtf8Codepoint(s, pos);
        ++count;
    }
    return count;
}

std::string buildPromptExamplesForHover(const std::string& targetLang) {
    std::string low = toLowerAscii(targetLang);
    if (low.find("traditional") != std::string::npos || low == "zh-hant" || low == "zh-tw") {
        return "Example 1 (word inside a sentence):\n"
               "{\"word\":\"resilient\",\"in_sentence\":true,\"sentence\":\"She remained resilient despite the setback.\","
               "\"translation\":\"儘管遭遇挫折，她依然保持[[堅韌]]。\","
               "\"highlight_in_translation\":\"堅韌\","
               "\"context_meaning\":\"有韌性的；不屈不撓的（此處指面對挫折依然堅強）\"}\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
               "\"context_meaning\":\"開始遊戲（遊戲主選單中用於啟動遊戲的按鈕）\"}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
               "\"context_meaning\":\"播放（音樂播放器中的播放控制按鈕）\"}";
    }
    if (low.find("chinese") != std::string::npos || low == "zh" || low == "zh-hans" || low == "zh-cn") {
        return "Example 1 (word inside a sentence):\n"
               "{\"word\":\"resilient\",\"in_sentence\":true,\"sentence\":\"She remained resilient despite the setback.\","
               "\"translation\":\"尽管遭遇挫折，她依然保持[[坚韧]]。\","
               "\"highlight_in_translation\":\"坚韧\","
               "\"context_meaning\":\"有韧性的；不屈不挠的（此处指面对挫折依然坚强）\"}\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
               "\"context_meaning\":\"开始游戏（游戏主菜单中用于启动游戏的按钮）\"}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
               "\"context_meaning\":\"播放（音乐播放器中的播放控制按钮）\"}";
    }
    if (low.find("turkish") != std::string::npos || low == "tr") {
        return "Example 1 (word inside a sentence):\n"
               "{\"word\":\"resilient\",\"in_sentence\":true,\"sentence\":\"She remained resilient despite the setback.\","
               "\"translation\":\"Aksiliğe rağmen [[dirençli]] kaldı.\","
               "\"highlight_in_translation\":\"dirençli\","
               "\"context_meaning\":\"dirençli; zorluklara karşı dayanıklı\"}\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
               "\"context_meaning\":\"Oyunu Başlat (oyun ana menüsündeki başlatma düğmesi)\"}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"Play\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
               "\"context_meaning\":\"Oynat (müzik çalardaki oynatma düğmesi)\"}";
    }
    if (low.find("english") != std::string::npos || low == "en") {
        return "Example 1 (word inside a sentence):\n"
               "{\"word\":\"dayanıklı\",\"in_sentence\":true,\"sentence\":\"Zorluklara rağmen oldukça dayanıklı kaldı.\","
               "\"translation\":\"Despite the difficulties, she remained quite [[resilient]].\","
               "\"highlight_in_translation\":\"resilient\","
               "\"context_meaning\":\"resilient; able to withstand or recover quickly from difficulties\"}\n"
               "Example 2 (game main menu button — NOT in a sentence):\n"
               "{\"word\":\"Oyna\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
               "\"context_meaning\":\"Start Game (main menu button to launch the game)\"}\n"
               "Example 3 (music/media app button — NOT in a sentence):\n"
               "{\"word\":\"Oynat\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
               "\"context_meaning\":\"Play (playback control button in a music/media player)\"}";
    }
    return "Example 1 (word inside a sentence):\n"
           "{\"word\":\"<exact source word>\",\"in_sentence\":true,\"sentence\":\"<complete source sentence>\","
           "\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase]]>\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets>\","
           "\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\"}\n"
           "Example 2 (standalone UI/game/desktop label — NOT in a sentence):\n"
           "{\"word\":\"<exact source word>\",\"in_sentence\":false,\"sentence\":\"\",\"translation\":\"\",\"highlight_in_translation\":\"\","
           "\"context_meaning\":\"<domain-specific meaning in " + targetLang + " based on the visual scene and app UI>\"}";
}

std::string buildPromptExampleJson(const std::string& targetLang) {
    std::string low = toLowerAscii(targetLang);
    if (low.find("traditional") != std::string::npos || low == "zh-hant" || low == "zh-tw") {
        return "{\"word\":\"resilient\",\"sentence\":\"She remained resilient despite the setback.\","
               "\"translation\":\"儘管遭遇挫折，她依然保持[[堅韌]]。\","
               "\"highlight_in_translation\":\"堅韌\","
               "\"context_meaning\":\"有韌性的；不屈不撓的（此處指面對挫折依然堅強）\"}";
    }
    if (low.find("chinese") != std::string::npos || low == "zh" || low == "zh-hans" || low == "zh-cn") {
        return "{\"word\":\"resilient\",\"sentence\":\"She remained resilient despite the setback.\","
               "\"translation\":\"尽管遭遇挫折，她依然保持[[坚韧]]。\","
               "\"highlight_in_translation\":\"坚韧\","
               "\"context_meaning\":\"有韧性的；不屈不挠的（此处指面对挫折依然坚强）\"}";
    }
    if (low.find("turkish") != std::string::npos || low == "tr") {
        return "{\"word\":\"resilient\",\"sentence\":\"She remained resilient despite the setback.\","
               "\"translation\":\"Aksiliğe rağmen [[dirençli]] kaldı.\","
               "\"highlight_in_translation\":\"dirençli\","
               "\"context_meaning\":\"dirençli; zorluklara karşı dayanıklı\"}";
    }
    if (low.find("english") != std::string::npos || low == "en") {
        return "{\"word\":\"dayanıklı\",\"sentence\":\"Zorluklara rağmen oldukça dayanıklı kaldı.\","
               "\"translation\":\"Despite the difficulties, she remained quite [[resilient]].\","
               "\"highlight_in_translation\":\"resilient\","
               "\"context_meaning\":\"resilient; able to withstand or recover quickly from difficulties\"}";
    }
    return "{\"word\":\"<exact source word>\",\"sentence\":\"<complete source sentence>\","
           "\"translation\":\"<natural translation in " + targetLang + " with [[translated target phrase]]>\","
           "\"highlight_in_translation\":\"<verbatim translated target phrase without brackets>\","
           "\"context_meaning\":\"<concise 1-line contextual meaning in " + targetLang + ">\"}";
}

std::string buildSourceHintLine(const AppConfig& cfg) {
    std::string preferred = formatSourceLanguagesForPrompt(cfg.sourceLanguages);
    return "User commonly reads " + preferred +
           " (soft hint only — the text at the red ring may be in ANY language such as English, Chinese, Turkish, Arabic, Japanese, etc., or mixed languages, or surrounded by code/math formulas).";
}

bool inputLooksLikeSentence(const std::string& trimmed) {
    if (trimmed.empty()) return false;
    for (unsigned char c : trimmed) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return true;
        if (c == '.' || c == '?' || c == '!' || c == ',' || c == ';' || c == ':') return true;
    }
    if (trimmed.find("\xE3\x80\x82") != std::string::npos || // 。
        trimmed.find("\xEF\xBC\x8C") != std::string::npos || // ，
        trimmed.find("\xEF\xBC\x9F") != std::string::npos || // ？
        trimmed.find("\xEF\xBC\x81") != std::string::npos || // ！
        trimmed.find("\xEF\xBC\x9B") != std::string::npos || // ；
        trimmed.find("\xD8\x9F") != std::string::npos) {     // ؟
        return true;
    }
    if (isCjkDominantUtf8(trimmed)) {
        return countUtf8Codepoints(trimmed) > 4;
    }
    return false;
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
    if (isChineseTargetLanguage(targetLang)) {
        return isCjkDominantUtf8(text);
    }
    if (low.find("turkish") != std::string::npos) {
        return hasTurkishSpecificChars(text);
    }
    if (low.find("arabic") != std::string::npos) {
        size_t pos = 0, ar = 0, total = 0;
        while (pos < text.size()) {
            uint32_t cp = decodeUtf8Codepoint(text, pos);
            if (isUnicodeLetterCp(cp)) {
                ++total;
                if (isArabicCp(cp)) ++ar;
            }
        }
        return total > 0 && ar * 2 >= total;
    }
    if (low.find("russian") != std::string::npos) {
        size_t pos = 0, cyr = 0, total = 0;
        while (pos < text.size()) {
            uint32_t cp = decodeUtf8Codepoint(text, pos);
            if (isUnicodeLetterCp(cp)) {
                ++total;
                if (isCyrillicCp(cp)) ++cyr;
            }
        }
        return total > 0 && cyr * 2 >= total;
    }
    if (low.find("japanese") != std::string::npos) {
        size_t pos = 0;
        while (pos < text.size()) {
            if (isKanaCp(decodeUtf8Codepoint(text, pos))) return true;
        }
        return false;
    }
    if (low.find("korean") != std::string::npos) {
        size_t pos = 0;
        while (pos < text.size()) {
            if (isHangulCp(decodeUtf8Codepoint(text, pos))) return true;
        }
        return false;
    }
    return false;
}

} // namespace

AiExplainResult AiClient::explainAndTranslate(const AppConfig& cfg,
                                              const OcrHit& ocrHit,
                                              const std::vector<uint8_t>& markedRoiJpeg,
                                              const std::atomic<bool>* cancelFlag,
                                              const ScreenContext* screenCtx) {
    auto t0 = std::chrono::steady_clock::now();
    AiExplainResult res;

    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) {
        res.errorMessage = "AI disabled";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string hoverExamples = buildPromptExamplesForHover(targetLang);
    const std::string exampleJson = buildPromptExampleJson(targetLang);
    const std::string sourceHintLine = buildSourceHintLine(cfg);
    const std::string screenContextBlock = formatScreenContextForPrompt(screenCtx, ocrHit.nearbyUiTexts);
    const bool ocrHasSafeSentence =
        ocrHit.hasSentenceContext && !ocrHit.sentence.empty() && !looksLikeGarbledOcrText(ocrHit.sentence);

    // Resolve exclusively from the active provider
    bool isCloud = (prov == AiProvider::CloudApi);
    bool isExternal = (prov == AiProvider::ExternalLocal);
    bool isSplit = cfg.ai.effectiveIsSplit();

    std::string primaryEndpoint = cfg.ai.effectivePrimaryEndpoint();
    std::string primaryModel    = cfg.ai.effectivePrimaryModel();
    std::string primaryKey      = cfg.ai.effectivePrimaryApiKey();
    bool useVision              = cfg.ai.effectiveVisionEnabled();

    std::string transEndpoint   = cfg.ai.effectiveTranslateEndpoint();
    std::string transModel      = cfg.ai.effectiveTranslateModel();
    std::string transKey        = cfg.ai.effectiveTranslateApiKey();

    std::string sourceTag = isCloud ? "API"
                          : (isExternal ? inferExternalServerLabel(primaryEndpoint) : "Built-in");

    if (primaryEndpoint.empty() || primaryModel.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    const std::vector<uint8_t>* imgPtr = (useVision && !markedRoiJpeg.empty()) ? &markedRoiJpeg : nullptr;

    if (isSplit && !transEndpoint.empty() && !transModel.empty()) {
        // ---- TWO-STAGE LOCAL PIPELINE ----
        // Stage 1: Vision model inspects cursor-marked scene image + app metadata to identify the exact word/term,
        // give a rich scene-aware contextual meaning, and decide whether the word sits inside a real sentence.
        OcrHit refined = ocrHit;
        if (!ocrHasSafeSentence) {
            refined.sentence.clear();
        }
        std::string stage1ContextMeaning;
        bool stage1InSentence = ocrHasSafeSentence;
        bool stage1Succeeded = false;

        if (imgPtr) {
            const std::string visionSys =
                "You analyze a screenshot for a visual hover dictionary. A red hollow ring marks the exact mouse cursor position. " +
                sourceHintLine + " "
                "Use EVERYTHING visible in the screenshot and screen metadata — game visuals/menus/HUDs, music/video players, desktop icons/taskbar, web UI/buttons/tabs, IDE/code, surrounding labels, and window title/process — not just the isolated word. "
                "Tasks: "
                "(1) Identify the exact word or compound term under the red ring in whatever language it is written (for CJK extract the natural 1-4 character word/term; for Latin/Turkish/Arabic/Cyrillic keep all diacritics/accents and exact surface form without reducing derived forms; in code/math extract only the meaningful identifier/word without operators/brackets; rejoin hyphenated line breaks; never mistake the red ring for 'O' or '0'; set \"word\" to \"\" if no readable word is at the red ring). "
                "(2) Write a concise 1-line `context_meaning` in " + targetLang + " giving the exact domain-specific meaning right here (e.g., differentiate a game menu button vs music player button vs desktop app icon vs web action vs prose usage). "
                "(3) Set `in_sentence` to true ONLY if the hovered word is genuinely part of a complete prose sentence, dialogue line, tooltip sentence, or code/math statement, and extract that complete sentence into `sentence`. "
                "If the word is an isolated UI label, button, menu item, tab, desktop icon, app/game title, or HUD tag (NOT in a sentence), you MUST set `\"in_sentence\":false` and `\"sentence\":\"\"` — never echo the single word or glue adjacent menu buttons into a fake sentence. "
                "Output ONLY valid minified JSON: {\"word\":\"...\",\"in_sentence\":true/false,\"sentence\":\"...\",\"context_meaning\":\"...\"}";

            std::string visionUser = "Inspect the red ring AND the full visible UI/game/desktop scene. Return the exact hovered word, a scene-accurate " + targetLang + " contextual meaning, and (only if inside a real sentence) the complete sentence.";
            if (!screenContextBlock.empty()) {
                visionUser += "\n" + screenContextBlock;
            }
            if (!ocrHit.word.empty()) {
                visionUser += "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the image pixels): word=\"" + ocrHit.word + "\"";
                if (ocrHasSafeSentence) {
                    visionUser += ", draft_sentence=\"" + ocrHit.sentence + "\"";
                }
            }

            std::string vOut, vErr;
            if (callChatCompletion(primaryEndpoint, primaryModel, primaryKey,
                                   visionSys, visionUser, imgPtr, 280,
                                   cfg.ai.timeoutMs, cancelFlag, vOut, vErr)) {
                std::string vj = extractJsonFromLlmOutput(vOut);
                JsonValue vo;
                if (!vj.empty() && JsonValue::parse(vj, vo) && vo.isObject()) {
                    stage1Succeeded = true;
                    bool hasW = vo.has("word") && vo.get("word").isString();
                    std::string rawW = hasW ? vo.get("word").asString() : "";
                    std::string w = sanitizeAiWord(rawW);
                    std::string s = vo.get("sentence").isString() ? trimAscii(vo.get("sentence").asString()) : "";
                    stage1ContextMeaning = trimAscii(vo.get("context_meaning").asString());
                    if (!w.empty()) refined.word = w;
                    else if (hasW && trimAscii(rawW).empty() && ocrHit.word.empty()) refined.word.clear();

                    bool hasInSent = vo.has("in_sentence") && vo.get("in_sentence").isBool();
                    bool modelInSent = hasInSent ? vo.get("in_sentence").asBool(true) : !s.empty();
                    if (!modelInSent || s.empty() || !textLooksLikeSentenceContext(s, refined.word)) {
                        stage1InSentence = false;
                        refined.sentence.clear();
                    } else {
                        stage1InSentence = true;
                        refined.sentence = s;
                    }
                }
            }
        }
        if (cancelFlag && cancelFlag->load()) return res;

        // If Vision confirmed empty blank area, stop without bogus translation
        if (refined.word.empty() && refined.sentence.empty() && stage1ContextMeaning.empty()) {
            res.errorMessage = "No readable word at cursor";
            return res;
        }

        // Fast-path for non-sentence UI/game/desktop words: Stage 1 already understood the full visual scene
        // and produced `context_meaning` — skip Stage 2 completely so we neither force a fake sentence translation
        // nor waste a second LLM call!
        const bool hasRealSentence = stage1InSentence && !refined.sentence.empty() &&
                                     textLooksLikeSentenceContext(refined.sentence, refined.word);
        if (!hasRealSentence && stage1Succeeded && !stage1ContextMeaning.empty()) {
            res.ok = true;
            res.word = refined.word;
            res.contextMeaning = stage1ContextMeaning;
            res.providerLabel = sourceTag + " · " + primaryModel;
            if (res.providerLabel.size() > 28) {
                res.providerLabel = imgPtr ? (sourceTag + " VLM") : sourceTag;
            }
            auto t1 = std::chrono::steady_clock::now();
            res.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
            return res;
        }

        const bool useDedicatedMt = (!isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(transModel);
        std::string splitLabel = sourceTag + " Split · " + transModel;
        if (splitLabel.size() > 28) splitLabel = sourceTag + " Split";

        if (!hasRealSentence) {
            // Vision was off or Stage 1 returned no context_meaning on a non-sentence UI label:
            // ask generalist translator (or primary LLM if Stage 2 is a dedicated MT model) for a concise
            // scene/app-aware explanation WITHOUT forcing a sentence or sentence translation!
            std::string ep = useDedicatedMt ? primaryEndpoint : transEndpoint;
            std::string md = useDedicatedMt ? primaryModel : transModel;
            std::string key = useDedicatedMt ? primaryKey : transKey;

            const std::string ctxOnlySys =
                "You are a concise, ultra-accurate multilingual contextual dictionary. "
                "The user hovered over a standalone UI label, button, menu item, icon, or heading (NOT inside a sentence). "
                "Use the Screen context (window title, app process, desktop/fullscreen state) and Nearby visible UI/screen text to infer the exact domain-specific meaning of the hovered word right here in " + targetLang + ". "
                "Do NOT invent or force a sentence or sentence translation: keep `in_sentence` false and `sentence`/`translation` empty.\n" +
                hoverExamples + "\n"
                "Output ONLY valid minified JSON with keys: word, in_sentence, sentence, translation, highlight_in_translation, context_meaning.";

            std::string ctxOnlyUser = "Target word: " + refined.word + "\nContext type: Standalone UI label / menu / icon (not in a sentence).";
            if (!screenContextBlock.empty()) {
                ctxOnlyUser += "\n" + screenContextBlock;
            }

            std::string tOut, tErr;
            if (callChatCompletion(ep, md, key, ctxOnlySys, ctxOnlyUser, nullptr, 240,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, true)) {
                if (parseAiExplainJson(tOut, refined, res)) {
                    res.providerLabel = useDedicatedMt ? (sourceTag + " · " + md) : splitLabel;
                    if (res.providerLabel.size() > 28) res.providerLabel = sourceTag;
                } else {
                    res.errorMessage = "Could not parse context JSON";
                }
            } else {
                res.errorMessage = tErr;
            }
        } else if (useDedicatedMt) {
            // Stage 2A: Native delimiter-preserving prompt for dedicated MT models (e.g. Hy-MT3 1.8B / 7B / 30B-A3B)
            const std::string& srcSentence = refined.sentence;
            std::string markedSrc = wrapWordWithBrackets(srcSentence, refined.word);
            std::string mtUser =
                "Please accurately translate the following text into " + targetLang + ".\n"
                "The text may be in any language, mixed languages, or contain inline math formulas or code identifiers (keep math symbols/code syntax intact while translating prose naturally). "
                "You must retain the exact same [[...]] delimiters around the corresponding translated word or phrase in the translation. "
                "Translate naturally and completely with zero untranslated common words (preserve only proper nouns, code symbols, or acronyms). "
                "Output ONLY the translated result without any additional explanation:\n\n" +
                markedSrc;

            std::string tOut, tErr;
            if (callChatCompletion(transEndpoint, transModel, transKey,
                                   "", mtUser, nullptr, 512,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, false)) {
                std::string cleanTrans = stripThinkBlocks(tOut);
                if (cleanTrans.size() >= 2 && cleanTrans.front() == '"' && cleanTrans.back() == '"') {
                    cleanTrans = trimAscii(cleanTrans.substr(1, cleanTrans.size() - 2));
                }
                if (!cleanTrans.empty()) {
                    res.ok = true;
                    res.word = refined.word;
                    res.sentence = highlightWordInSentence(srcSentence, refined.word);
                    res.translation = parseHighlightMarkers(cleanTrans);
                    res.contextMeaning = stage1ContextMeaning;

                    // Fallback highlight matching if dedicated MT dropped [[...]] markers
                    if (res.translation.highlights.empty() && !stage1ContextMeaning.empty()) {
                        std::string cur;
                        auto tryTok = [&](const std::string& rawTok) {
                            if (!res.translation.highlights.empty()) return;
                            std::string tok = trimAscii(rawTok);
                            size_t cps = countUtf8Codepoints(tok);
                            bool cjk = isCjkDominantUtf8(tok);
                            if ((cjk && cps < 2) || (!cjk && cps < 3)) return;
                            size_t sp = 0, sl = 0;
                            if (cjk) {
                                size_t p = res.translation.text.find(tok);
                                if (p != std::string::npos) {
                                    res.translation.highlights.push_back({ p, tok.size() });
                                }
                            } else if (findWordSpanUnicode(res.translation.text, tok, true, sp, sl)) {
                                res.translation.highlights.push_back({ sp, sl });
                            }
                        };
                        for (size_t i = 0; i < stage1ContextMeaning.size(); ++i) {
                            unsigned char c = static_cast<unsigned char>(stage1ContextMeaning[i]);
                            if (c == ';' || c == ',' || c == '(' || c == '/' ||
                                (c == 0xEF && i + 2 < stage1ContextMeaning.size())) {
                                tryTok(cur);
                                cur.clear();
                                if (c == 0xEF) i += 2;
                            } else {
                                cur.push_back(stage1ContextMeaning[i]);
                            }
                        }
                        tryTok(cur);
                    }
                    res.providerLabel = splitLabel;
                } else {
                    res.errorMessage = "Empty translation from dedicated MT model";
                }
            } else {
                res.errorMessage = tErr;
            }
        } else {
            // Stage 2B: Generalist LLM translator (e.g. Qwen3 14B, Qwen3.5 9B, Ollama)
            const std::string& srcSentence = refined.sentence;
            const std::string transSys =
                "You are a concise, ultra-accurate multilingual dictionary & translator. "
                "The source text may be in any language, mixed languages, or contain inline math equations or code identifiers. "
                "Translate the ENTIRE sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, math expressions, code identifiers, or technical acronyms; if the sentence is already in " + targetLang + ", keep or lightly clarify it in " + targetLang + "). "
                "Inside `translation`, wrap the exact translated phrase for the target word in [[...]], AND also copy that exact translated substring into `highlight_in_translation`. "
                "Also give a concise 1-line contextual meaning of the target word in " + targetLang + " considering both the sentence and any Screen/App context.\n"
                "Example output: " + exampleJson + "\n"
                "Output ONLY valid minified JSON with keys: word, sentence, translation, highlight_in_translation, context_meaning.";

            std::string transUser = "Target word: " + refined.word + "\nSentence: " + srcSentence;
            if (!screenContextBlock.empty()) {
                transUser += "\n" + screenContextBlock;
            }

            std::string tOut, tErr;
            if (callChatCompletion(transEndpoint, transModel, transKey,
                                   transSys, transUser, nullptr, 512,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, true)) {
                if (parseAiExplainJson(tOut, refined, res)) {
                    if (res.contextMeaning.empty() && !stage1ContextMeaning.empty()) {
                        res.contextMeaning = stage1ContextMeaning;
                    }
                    res.providerLabel = splitLabel;
                } else {
                    logWarn("Unparseable translator output: " + tOut.substr(0, 240));
                    res.errorMessage = "Could not parse translation JSON";
                }
            } else {
                res.errorMessage = tErr;
            }
        }
    } else {
        // ---- UNIFIED SINGLE-PASS MODE (Local VLM, Local Text LLM, or Cloud OpenAI-Compatible API) ----
        std::string sysPrompt;
        std::string userPrompt;

        if (imgPtr) {
            sysPrompt =
                "You are a fast, precise multilingual visual hover dictionary that understands the FULL screen context — "
                "not just the hovered word, but everything visible on screen (game menus/HUDs/artwork, music/video players, "
                "desktop icons/taskbar, web UI/buttons/tabs, IDEs/code, documents, and app window metadata).\n"
                "A small red hollow ring with outer cross ticks on the screenshot marks the user's cursor. " +
                sourceHintLine + "\n"
                "Tasks:\n"
                "1) Identify the exact word or compound term at the red ring in whatever language it is written (verify against pixels; preserve all diacritics/accents such as Turkish ç/ğ/ı/İ/ö/ş/ü; for Chinese/Japanese/Korean extract the natural 1-4 character word/term around the cursor; if surrounded by math equations or code, extract only the meaningful word/identifier at the red ring without surrounding operators/brackets; if split across a line break with a hyphen, join both halves; keep the exact surface word without reducing derived forms; never mistake the red ring itself for 'O' or '0'; if no readable word is at the red ring, set \"word\" to \"\").\n"
                "2) Give a concise 1-line `context_meaning` in " + targetLang + " grounded in EVERYTHING you can understand from the visual scene, icons, layout, surrounding controls, and Screen/App metadata — put the exact domain-specific equivalent for THIS scene first (never give generic dictionary lists when the game/app/web/desktop context clearly determines the exact meaning).\n"
                "3) Decide whether the hovered word is genuinely inside a complete prose sentence, dialogue line, tooltip sentence, or code/math statement (`in_sentence`: true), OR is an isolated UI element — such as a button, menu item, tab, navigation label, desktop icon, app/game title, HUD stat label, or standalone heading (`in_sentence`: false).\n"
                "4) ONLY when `in_sentence` is true: extract the COMPLETE source sentence into `sentence`, translate the ENTIRE sentence naturally into " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms; if already in " + targetLang + ", keep or clarify naturally), wrapping the translated phrase for the target word inside [[...]], and copy that exact translated substring (without brackets) into `highlight_in_translation`.\n"
                "5) When `in_sentence` is false (word is NOT inside a sentence): you MUST set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"`. NEVER force a single word, short button label, or adjacent menu items into a fake sentence, and NEVER invent an example sentence that is not on screen.\n" +
                hoverExamples + "\n"
                "Output ONLY valid minified JSON with keys: word, in_sentence, sentence, translation, highlight_in_translation, context_meaning.";

            userPrompt = "Look at the red ring AND the entire visible scene (game/app/web/desktop UI, icons, surrounding labels, and screen context). Identify the hovered word, explain its exact meaning right here in " + targetLang + ", and ONLY extract/translate a sentence if the word is genuinely inside a sentence (otherwise set in_sentence=false and leave sentence/translation empty).";
            if (!screenContextBlock.empty()) {
                userPrompt += "\n" + screenContextBlock;
            }
            if (!ocrHit.word.empty()) {
                userPrompt += "\nFast OCR hint (may be wrong, truncated, or missing diacritics — always trust the image pixels at the red ring): word=\"" + ocrHit.word + "\"";
                if (ocrHasSafeSentence) {
                    userPrompt += ", draft_sentence=\"" + ocrHit.sentence + "\"";
                }
            }
        } else {
            sysPrompt =
                "You are a fast, precise multilingual hover dictionary that understands app, game, desktop, web UI, and prose context. "
                "The input may be in any language, mixed languages, or contain inline math formulas or code identifiers. "
                "Use the Screen context (window title, process, desktop/fullscreen state), Nearby visible UI/screen text, and any containing sentence to give a concise 1-line `context_meaning` in " + targetLang + " with the exact domain-specific meaning for THIS context first. "
                "If a real containing sentence is provided (`in_sentence`: true), translate the ENTIRE sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math formulas, code identifiers, or technical acronyms), wrapping the translated target phrase in [[...]], and copy it into `highlight_in_translation`. "
                "If the word is NOT inside a sentence (standalone UI button, menu item, icon, tab, or heading), set `\"in_sentence\":false`, `\"sentence\":\"\"`, `\"translation\":\"\"`, `\"highlight_in_translation\":\"\"` — NEVER force or invent a sentence.\n" +
                hoverExamples + "\n"
                "Output ONLY valid minified JSON with keys: word, in_sentence, sentence, translation, highlight_in_translation, context_meaning.";

            userPrompt = "Target word: " + ocrHit.word;
            if (ocrHasSafeSentence) {
                userPrompt += "\nSentence: " + ocrHit.sentence;
            } else {
                userPrompt += "\nContext type: Standalone UI label / menu / icon / heading (not in a sentence — set in_sentence=false and leave sentence/translation empty).";
            }
            if (!screenContextBlock.empty()) {
                userPrompt += "\n" + screenContextBlock;
            }
        }

        std::string llmText, err;
        if (callChatCompletion(primaryEndpoint, primaryModel, primaryKey,
                               sysPrompt, userPrompt, imgPtr, 512,
                               cfg.ai.timeoutMs, cancelFlag, llmText, err)) {
            if (parseAiExplainJson(llmText, ocrHit, res)) {
                res.providerLabel = sourceTag + " · " + primaryModel;
                if (res.providerLabel.size() > 28) {
                    res.providerLabel = isCloud ? "Cloud API" : (imgPtr ? (sourceTag + " VLM") : sourceTag);
                }
            } else {
                logWarn("Unparseable model output: " + llmText.substr(0, 240));
                res.errorMessage = "Could not parse model JSON output";
            }
        } else {
            res.errorMessage = err;
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    res.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (!res.ok) {
        logWarn("AI explain failed (" + res.errorMessage + ")");
    }
    return res;
}

AiExplainResult AiClient::explainOrTranslateText(const AppConfig& cfg,
                                                 const std::string& inputText,
                                                 const std::atomic<bool>* cancelFlag) {
    auto t0 = std::chrono::steady_clock::now();
    AiExplainResult res;

    std::string trimmed = trimAscii(inputText);
    if (trimmed.empty()) return res;

    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) {
        res.errorMessage = "AI mode is turned off in Settings";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string altLang = pickAlternateTargetForSameLangInput(cfg, targetLang);
    const bool sameAsTarget = inputProbablyMatchesTargetLang(trimmed, targetLang);
    const std::string effectiveDest = sameAsTarget ? altLang : targetLang;

    bool isCloud = (prov == AiProvider::CloudApi);
    bool isExternal = (prov == AiProvider::ExternalLocal);
    bool isSplit = cfg.ai.effectiveIsSplit();

    std::string primaryEp = cfg.ai.effectivePrimaryEndpoint();
    std::string primaryMd = cfg.ai.effectivePrimaryModel();
    std::string primaryKey = cfg.ai.effectivePrimaryApiKey();
    std::string transEp = cfg.ai.effectiveTranslateEndpoint();
    std::string transMd = cfg.ai.effectiveTranslateModel();
    std::string transKey = cfg.ai.effectiveTranslateApiKey();

    std::string endpoint = (isSplit && !transEp.empty()) ? transEp : primaryEp;
    std::string model    = (isSplit && !transMd.empty()) ? transMd : primaryMd;
    std::string apiKey   = isSplit ? transKey : primaryKey;
    std::string sourceTag = isCloud ? "API"
                          : (isExternal ? inferExternalServerLabel(primaryEp) : "Built-in");

    if (endpoint.empty() || model.empty()) {
        res.errorMessage = "AI endpoint/model not configured";
        return res;
    }

    bool looksLikeSentence = inputLooksLikeSentence(trimmed);
    bool useDedicatedMt = (!isCloud && isSplit &&
                           ((!isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(model)));

    // For single-word dictionary examples, dedicated MT models aren't encyclopedias -> use primary VLM/LLM instead
    if (!looksLikeSentence && useDedicatedMt && !primaryEp.empty() && !primaryMd.empty()) {
        endpoint = primaryEp;
        model = primaryMd;
        apiKey = primaryKey;
        useDedicatedMt = false;
    }

    if (looksLikeSentence && useDedicatedMt) {
        std::string mtPrompt =
            "Translate the following text into " + effectiveDest +
            ". Preserve inline math symbols or code identifiers naturally. Note that you should ONLY output the translated result without any additional explanation:\n\n" +
            trimmed;
        std::string llmText, err;
        if (callChatCompletion(endpoint, model, apiKey, "", mtPrompt,
                               nullptr, 512, cfg.ai.timeoutMs, cancelFlag, llmText, err, false)) {
            res.ok = true;
            res.sentence.text = trimmed;
            res.translation.text = stripThinkBlocks(llmText);
            res.providerLabel = sourceTag + " MT · " + model;
            if (res.providerLabel.size() > 28) res.providerLabel = sourceTag + " MT";
        } else {
            res.errorMessage = err;
        }
    } else {
        std::string sysPrompt;
        std::string userPrompt;
        if (looksLikeSentence) {
            sysPrompt =
                "You are a fast, high-accuracy multilingual translator. "
                "If the input is already in " + targetLang + ", translate it naturally into idiomatic " + altLang + ". "
                "Otherwise translate it into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve proper nouns, math expressions, code identifiers, and technical acronyms). "
                "Also give a concise 1-line note in " + targetLang + " explaining any key idiom or nuance (or empty string if straightforward). "
                "Output ONLY valid minified JSON: {\"translation\":\"...\",\"context_meaning\":\"...\"}";
            userPrompt = "Text: " + trimmed;
        } else {
            const std::string exampleJson = buildPromptExampleJson(effectiveDest);
            sysPrompt =
                "You are a concise, high-accuracy multilingual dictionary. "
                "The word may be in any language (English, Chinese, Turkish, Arabic, Japanese, etc.). "
                "Give a crisp contextual explanation in " + effectiveDest + " and ONE natural example sentence in the SAME language as the input word using that word, "
                "plus a FULL natural " + effectiveDest + " translation of that example sentence (translate ALL common words into " + effectiveDest + "). "
                "Wrap the translated counterpart of the target word inside [[...]] and copy it to `highlight_in_translation`.\n"
                "Example output: " + exampleJson + "\n"
                "Output ONLY valid minified JSON with keys: word, sentence, translation, highlight_in_translation, context_meaning.";
            userPrompt = "Word: " + trimmed;
        }

        std::string llmText, err;
        if (callChatCompletion(endpoint, model, apiKey, sysPrompt, userPrompt,
                               nullptr, 512, cfg.ai.timeoutMs, cancelFlag, llmText, err, true)) {
            OcrHit synthetic;
            synthetic.word = looksLikeSentence ? "" : trimmed;
            synthetic.sentence = trimmed;
            if (parseAiExplainJson(llmText, synthetic, res)) {
                if (looksLikeSentence) {
                    res.sentence.text = trimmed;
                    res.sentence.highlights.clear();
                }
                res.providerLabel = sourceTag + " · " + model;
                if (res.providerLabel.size() > 28) res.providerLabel = isCloud ? "Cloud API" : sourceTag;
            } else {
                res.ok = true;
                res.sentence.text = trimmed;
                res.translation.text = stripThinkBlocks(llmText);
                res.providerLabel = isCloud ? "Cloud API" : sourceTag;
            }
        } else {
            res.errorMessage = err;
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    res.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return res;
}

bool AiClient::testConnection(const std::string& endpoint,
                              const std::string& model,
                              const std::string& apiKey,
                              std::string& outMessage,
                              const std::atomic<bool>* cancelFlag) {
    auto t0 = std::chrono::steady_clock::now();
    std::string out, err;
    bool ok = callChatCompletion(
        endpoint, model, apiKey,
        "Reply with JSON {\"ok\":true}.",
        "ping",
        nullptr, 32, 8000, cancelFlag, out, err);
    auto t1 = std::chrono::steady_clock::now();
    int ms = static_cast<int>(std::chrono::duration<double, std::milli>(t1 - t0).count());
    if (ok) {
        outMessage = "Connected (" + std::to_string(ms) + " ms)";
        return true;
    }
    outMessage = "Failed: " + err;
    return false;
}

} // namespace hoverdict
