#include "ai/ai_client.h"
#include "ai/http_client.h"
#include "ai/local_runtime.h"
#include "ai/model_manager.h"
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

bool containsWholeWordAscii(const std::string& sentence, const std::string& word) {
    if (sentence.empty() || word.empty()) return false;
    std::string lowSent = toLowerAscii(sentence);
    std::string lowWord = toLowerAscii(trimAscii(word));
    if (lowWord.empty()) return false;
    auto isWordCharAt = [&](size_t idx) -> bool {
        return idx < lowSent.size() && isAsciiAlpha(lowSent[idx]);
    };
    size_t pos = 0;
    while ((pos = lowSent.find(lowWord, pos)) != std::string::npos) {
        bool leftOk = (pos == 0) || !isWordCharAt(pos - 1);
        bool rightOk = (pos + lowWord.size() >= lowSent.size()) || !isWordCharAt(pos + lowWord.size());
        if (leftOk && rightOk) return true;
        pos += lowWord.size();
    }
    return false;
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

    std::string lowSent = toLowerAscii(sentence);
    std::string lowWord = toLowerAscii(trimAscii(word));
    // Strip any stray outer punctuation/quotes so we only ever highlight the clean word itself
    size_t ws = 0;
    size_t we = lowWord.size();
    trimHighlightSpanBounds(lowWord, ws, we);
    lowWord = lowWord.substr(ws, we - ws);
    if (lowWord.empty()) return res;

    auto isWordCharAt = [&](size_t idx) -> bool {
        return idx < lowSent.size() && isAsciiAlpha(lowSent[idx]);
    };

    // First try exact whole-word match
    size_t pos = 0;
    while ((pos = lowSent.find(lowWord, pos)) != std::string::npos) {
        bool leftOk = (pos == 0) || !isWordCharAt(pos - 1);
        bool rightOk = (pos + lowWord.size() >= lowSent.size()) || !isWordCharAt(pos + lowWord.size());
        if (leftOk && rightOk) {
            res.highlights.push_back({ pos, lowWord.size() });
            break;
        }
        pos += lowWord.size();
    }

    // Pass 2: inflection / lemma-aware whole-word match
    // (e.g. "facilitate" matches "facilitating", "study" matches "studied", "go" matches "went",
    //  "representation" matches "representations").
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

    // Pass 3: prefix fallback (e.g. stem "represent" in "representations" when model over-stemmed)
    if (res.highlights.empty() && lowWord.size() >= 3) {
        size_t p = lowSent.find(lowWord);
        if (p != std::string::npos && (p == 0 || !isWordCharAt(p - 1))) {
            size_t end = p + lowWord.size();
            while (end < lowSent.size() && isWordCharAt(end)) ++end;
            res.highlights.push_back({ p, end - p });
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

    std::string lowAi = toLowerAscii(cleanAi);
    std::string lowOcr = toLowerAscii(cleanOcr);

    if (lowAi == lowOcr) {
        // Same word case-insensitively: update display casing when local dict didn't recognize OCR's form.
        return !initialDict.found && cleanAi != cleanOcr;
    }

    if (initialDict.found) {
        // If OCR matched a valid inflected form (e.g. "running" -> lemma "run", "representations" ->
        // "representation") and the model returned its base lemma, preserve the hovered inflected form.
        if (!initialDict.lemma.empty() && toLowerAscii(initialDict.lemma) == lowAi) {
            return false;
        }
        if (isLemmaOfToken(lowAi, cleanOcr)) {
            return false;
        }
        // If OCR already matched a real word that appears verbatim in the model's own extracted sentence,
        // while the model's `word` does NOT appear as a whole word in that sentence (e.g. over-stemming
        // "representations" -> "represent"), keep the verified OCR word.
        if (!aiSentence.empty() &&
            containsWholeWordAscii(aiSentence, cleanOcr) &&
            !containsWholeWordAscii(aiSentence, cleanAi)) {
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
    std::string sent = trimAscii(obj.get("sentence").asStringOr(ocrHit.sentence));
    std::string trans = trimAscii(obj.get("translation").asString());
    std::string hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
    std::string ctx = trimAscii(obj.get("context_meaning").asString());

    if (sent.empty() && trans.empty() && ctx.empty()) return false;

    // If the model explicitly returned empty "word" when OCR also had no word (blank area),
    // keep out.word empty so Vision fallback won't show a bogus popup.
    if (!word.empty()) {
        out.word = word;
    } else if (hasWordField && trimAscii(rawWord).empty() && ocrHit.word.empty()) {
        out.word.clear();
    } else {
        out.word = ocrHit.word;
    }

    if (!sent.empty()) {
        if (sent.find("[[") != std::string::npos) {
            out.sentence = parseHighlightMarkers(sent);
            // If the model highlighted the true word in `sentence` while echoing a wrong OCR hint in `word`,
            // recover the highlighted word when `out.word` doesn't even appear in `sentence`.
            if (out.sentence.highlights.size() == 1 && !out.word.empty()) {
                std::string lowSent = toLowerAscii(out.sentence.text);
                std::string lowW = toLowerAscii(out.word);
                if (lowSent.find(lowW) == std::string::npos) {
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
                                          toLowerAscii(out.word) == toLowerAscii(ocrHit.word));
        if (!isSyntheticMainWord && !out.word.empty() && out.sentence.highlights.size() == 1 &&
            !containsWholeWordAscii(out.sentence.text, out.word)) {
            const auto& sp = out.sentence.highlights[0];
            if (sp.start + sp.length <= out.sentence.text.size()) {
                std::string hlWord = sanitizeAiWord(out.sentence.text.substr(sp.start, sp.length));
                if (!hlWord.empty() && toLowerAscii(hlWord) != toLowerAscii(out.word)) {
                    std::string lowW = toLowerAscii(out.word);
                    std::string lowHl = toLowerAscii(hlWord);
                    bool isInflection = isLemmaOfToken(lowW, hlWord);
                    bool isOverStemmedPrefix = (lowW.size() >= 4 && lowHl.size() > lowW.size() &&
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
            // Strip accidental brackets/quotes/whitespace
            auto cleanHl = parseHighlightMarkers(hlTrans).text;
            size_t hs = 0, he = cleanHl.size();
            trimHighlightSpanBounds(cleanHl, hs, he);
            cleanHl = cleanHl.substr(hs, he - hs);
            if (!cleanHl.empty()) {
                size_t p = out.translation.text.find(cleanHl);
                if (p != std::string::npos) {
                    out.translation.highlights.push_back({ p, cleanHl.size() });
                }
            }
        }
        // Fallback 2: check if a core Chinese gloss phrase from context_meaning appears verbatim in translation
        if (out.translation.highlights.empty() && !ctx.empty()) {
            std::string cur;
            auto tryToken = [&](const std::string& tok) {
                if (!out.translation.highlights.empty() || tok.size() < 6) return; // >=2 CJK chars (6 UTF-8 bytes)
                size_t p = out.translation.text.find(tok);
                if (p != std::string::npos) {
                    out.translation.highlights.push_back({ p, tok.size() });
                }
            };
            for (size_t i = 0; i < ctx.size(); ++i) {
                unsigned char c = static_cast<unsigned char>(ctx[i]);
                if (c == ';' || c == ',' || c == '(' || c == ' ' ||
                    (c == 0xEF && i + 2 < ctx.size())) { // Chinese punctuation (U+FF00..FFEF)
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

AiExplainResult AiClient::explainAndTranslate(const AppConfig& cfg,
                                              const OcrHit& ocrHit,
                                              const std::vector<uint8_t>& markedRoiJpeg,
                                              const std::atomic<bool>* cancelFlag) {
    auto t0 = std::chrono::steady_clock::now();
    AiExplainResult res;

    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) {
        res.errorMessage = "AI disabled";
        return res;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;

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
        // Stage 1: Vision model inspects cursor-marked ROI image to extract exact word, complete sentence,
        // and concise contextual meaning grounded in the screenshot pixels.
        OcrHit refined = ocrHit;
        std::string stage1ContextMeaning;
        if (imgPtr) {
            const std::string visionSys =
                "You extract text from a cropped screenshot. A red hollow ring marks the exact mouse cursor position. "
                "Identify the single English word under the red ring, the complete sentence it belongs to, and a concise 1-line contextual meaning of that word in " + targetLang + ". "
                "If the word is split across a line break with a hyphen (e.g. 'repre-' + 'sentations'), join both halves into the complete word ('representations'). "
                "Output the exact surface word as written in the sentence — never reduce a noun/adjective to a root verb (e.g. keep 'representations', not 'represent'). "
                "Never mistake the red cursor ring itself for 'O' or '0'; if there is no readable word at the red ring, set \"word\" to \"\". "
                "Output ONLY valid minified JSON: {\"word\":\"...\",\"sentence\":\"...\",\"context_meaning\":\"...\"}";

            std::string visionUser = "Find the exact word inside/at the red cursor ring, the full sentence containing it, and a concise 1-line " + targetLang + " contextual meaning of the word.";
            if (!ocrHit.word.empty()) {
                visionUser += "\nFast OCR hint (may be wrong — always trust the image pixels): word=\"" + ocrHit.word + "\"";
                if (!ocrHit.sentence.empty() && !looksLikeGarbledOcrText(ocrHit.sentence)) {
                    visionUser += ", sentence=\"" + ocrHit.sentence + "\"";
                }
            }

            std::string vOut, vErr;
            if (callChatCompletion(primaryEndpoint, primaryModel, primaryKey,
                                   visionSys, visionUser, imgPtr, 260,
                                   cfg.ai.timeoutMs, cancelFlag, vOut, vErr)) {
                std::string vj = extractJsonFromLlmOutput(vOut);
                JsonValue vo;
                if (!vj.empty() && JsonValue::parse(vj, vo) && vo.isObject()) {
                    bool hasW = vo.has("word") && vo.get("word").isString();
                    std::string rawW = hasW ? vo.get("word").asString() : "";
                    std::string w = sanitizeAiWord(rawW);
                    std::string s = trimAscii(vo.get("sentence").asString());
                    stage1ContextMeaning = trimAscii(vo.get("context_meaning").asString());
                    if (!w.empty()) refined.word = w;
                    else if (hasW && trimAscii(rawW).empty() && ocrHit.word.empty()) refined.word.clear();
                    if (!s.empty()) refined.sentence = s;
                }
            }
        }
        if (cancelFlag && cancelFlag->load()) return res;

        // If Vision confirmed empty blank area, stop without bogus translation
        if (refined.word.empty() && refined.sentence.empty()) {
            res.errorMessage = "No readable word at cursor";
            return res;
        }

        const bool useDedicatedMt = (!isExternal && cfg.ai.translateIsDedicatedMt) || isDedicatedMtModelName(transModel);
        const std::string srcSentence = refined.sentence.empty() ? refined.word : refined.sentence;
        std::string splitLabel = sourceTag + " Split · " + transModel;
        if (splitLabel.size() > 28) splitLabel = sourceTag + " Split";

        if (useDedicatedMt) {
            // Stage 2A: Native delimiter-preserving prompt for dedicated MT models (e.g. Hy-MT3 1.8B / 7B / 30B-A3B)
            std::string markedSrc = wrapWordWithBrackets(srcSentence, refined.word);
            std::string mtUser =
                "Please accurately translate the following text into " + targetLang + ".\n"
                "You must retain the exact same [[...]] delimiters around the corresponding translated word or phrase in the translation. "
                "Translate naturally and completely with zero untranslated common words (preserve only proper nouns or acronyms). "
                "Output ONLY the translated result without any additional explanation:\n\n" +
                markedSrc;

            std::string tOut, tErr;
            if (callChatCompletion(transEndpoint, transModel, transKey,
                                   "", mtUser, nullptr, 512,
                                   cfg.ai.timeoutMs, cancelFlag, tOut, tErr, false)) {
                std::string cleanTrans = stripThinkBlocks(tOut);
                // Strip accidental outer quotes if model wrapped output in quotes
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
                        auto tryTok = [&](const std::string& tok) {
                            if (!res.translation.highlights.empty() || tok.size() < 6) return;
                            size_t p = res.translation.text.find(tok);
                            if (p != std::string::npos) res.translation.highlights.push_back({ p, tok.size() });
                        };
                        for (size_t i = 0; i < stage1ContextMeaning.size(); ++i) {
                            unsigned char c = static_cast<unsigned char>(stage1ContextMeaning[i]);
                            if (c == ';' || c == ',' || c == '(' || c == ' ' ||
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
            const std::string transSys =
                "You are a concise, ultra-accurate bilingual dictionary & translator. "
                "Translate the ENTIRE English sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, names, or technical acronyms). "
                "Inside `translation`, wrap the exact translated phrase for the target word in [[...]], AND also copy that exact translated substring into `highlight_in_translation`. "
                "Also give a concise 1-line contextual meaning of the target word in this sentence. "
                "Example output: {\"word\":\"resilient\",\"sentence\":\"She remained resilient despite the setback.\",\"translation\":\"尽管遭遇挫折，她依然保持[[坚韧]]。\",\"highlight_in_translation\":\"坚韧\",\"context_meaning\":\"有韧性的；能迅速恢复的（此处指面对挫折不屈不挠）\"}\n"
                "Output ONLY valid minified JSON with keys: word, sentence, translation, highlight_in_translation, context_meaning.";

            std::string transUser = "Target word: " + refined.word + "\nSentence: " + srcSentence;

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
                "You are a fast, precise visual hover dictionary. "
                "A small red hollow ring with outer cross ticks on the screenshot marks the user's cursor. "
                "Tasks:\n"
                "1) Identify the exact English word at the red ring (verify against pixels; fix any OCR typo; if split across a line break with a hyphen like 'repre-' + 'sentations', join both halves into 'representations'; always output the exact surface word in the sentence and NEVER shorten a derived noun/adjective to a root verb such as 'represent' for 'representations'; never mistake the red ring itself for 'O' or '0'; if no readable word is at the red ring, set \"word\" to \"\").\n"
                "2) Extract the COMPLETE sentence containing that word directly from the screenshot pixels.\n"
                "3) Translate the ENTIRE sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, names, or technical acronyms; if the sentence is already mixed with " + targetLang + ", keep the natural " + targetLang + " text intact), wrapping the exact translated phrase corresponding to the target word inside [[...]].\n"
                "4) Copy that exact translated phrase (verbatim substring from translation, without brackets) into `highlight_in_translation`.\n"
                "5) Give a concise 1-line contextual explanation of the word in " + targetLang + " for this sentence.\n"
                "Example output:\n"
                "{\"word\":\"resilient\",\"sentence\":\"She remained resilient despite the setback.\",\"translation\":\"尽管遭遇挫折，她依然保持[[坚韧]]。\",\"highlight_in_translation\":\"坚韧\",\"context_meaning\":\"有韧性的；不屈不挠的（此处指面对挫折依然坚强）\"}\n"
                "Output ONLY valid minified JSON with keys: word, sentence, translation, highlight_in_translation, context_meaning.";

            userPrompt = "Look at the red ring in the screenshot. Extract the hovered word, its full sentence, contextual meaning, full natural " + targetLang + " sentence translation with [[...]] around the translated target word, and `highlight_in_translation`.";
            if (!ocrHit.word.empty()) {
                userPrompt += "\nFast OCR hint (may be wrong — always trust the image pixels at the red ring): word=\"" + ocrHit.word + "\"";
                if (!ocrHit.sentence.empty() && !looksLikeGarbledOcrText(ocrHit.sentence)) {
                    userPrompt += ", draft_sentence=\"" + ocrHit.sentence + "\"";
                }
            }
        } else {
            sysPrompt =
                "You are a fast, precise bilingual hover dictionary. "
                "Translate the ENTIRE English sentence into natural, idiomatic " + targetLang + " with ZERO untranslated common words (preserve only proper nouns, names, or technical acronyms), wrapping the exact translated phrase corresponding to the target word inside [[...]], AND copy that exact translated substring into `highlight_in_translation`. "
                "Also give a concise 1-line contextual explanation of the target word in " + targetLang + " for this sentence.\n"
                "Example output:\n"
                "{\"word\":\"resilient\",\"sentence\":\"She remained resilient despite the setback.\",\"translation\":\"尽管遭遇挫折，她依然保持[[坚韧]]。\",\"highlight_in_translation\":\"坚韧\",\"context_meaning\":\"有韧性的；不屈不挠的（此处指面对挫折依然坚强）\"}\n"
                "Output ONLY valid minified JSON with keys: word, sentence, translation, highlight_in_translation, context_meaning.";

            const bool safeSent = !ocrHit.sentence.empty() && !looksLikeGarbledOcrText(ocrHit.sentence);
            userPrompt = "Target word: " + ocrHit.word + "\nSentence: " +
                         (safeSent ? ocrHit.sentence : ocrHit.word);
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

    bool looksLikeSentence = (trimmed.find(' ') != std::string::npos) || containsCjkChars(trimmed);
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
        std::string destLang = containsCjkChars(trimmed) ? "English" : targetLang;
        std::string mtPrompt =
            "Translate the following text into " + destLang +
            ". Note that you should ONLY output the translated result without any additional explanation:\n\n" +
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
                "You are a fast, high-accuracy bilingual translator. "
                "If the input is English, translate it into natural, idiomatic " + targetLang + " with ZERO untranslated common words. "
                "If the input is Chinese, translate it naturally into idiomatic English. "
                "Also give a concise 1-line note explaining any key idiom or nuance (or empty string if straightforward). "
                "Output ONLY valid minified JSON: {\"translation\":\"...\",\"context_meaning\":\"...\"}";
            userPrompt = "Text: " + trimmed;
        } else {
            sysPrompt =
                "You are a concise, high-accuracy bilingual dictionary. "
                "Give a crisp contextual explanation in " + targetLang + " and ONE natural English example sentence using the word, "
                "plus a FULL natural " + targetLang + " translation of that example sentence (translate ALL words into " + targetLang + ", never leave the target English word untranslated!). "
                "Wrap the translated counterpart of the target word inside [[...]] and copy it to `highlight_in_translation`.\n"
                "Example output: {\"word\":\"resilient\",\"sentence\":\"She remained resilient despite the setback.\",\"translation\":\"尽管遭遇挫折，她依然保持[[坚韧]]。\",\"highlight_in_translation\":\"坚韧\",\"context_meaning\":\"有韧性的；不屈不挠的\"}\n"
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
                // Graceful raw text fallback if model didn't wrap in JSON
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
