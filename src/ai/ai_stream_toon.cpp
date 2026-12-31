#include "ai/ai_internal.h"
#include "audio/tts_lang.h"
#include "common/toon.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"

namespace hoverdict::ai_detail {

// Defined in ai_protocol.cpp
std::string collapseSentenceLineBreaks(const std::string& raw);

namespace {

// Closes an in-progress `[[...` highlight marker on a streaming partial translation
// without flashing a dangling `[` or empty `[[]]`.
std::string normalizeStreamingHighlightPreview(std::string decoded) {
    bool openPair = false;
    size_t openPos = std::string::npos;
    for (size_t k = 0; k + 1u < decoded.size(); ++k) {
        if (!openPair && decoded[k] == '[' && decoded[k + 1u] == '[') {
            openPair = true;
            openPos = k;
            ++k;
        } else if (openPair && decoded[k] == ']' && decoded[k + 1u] == ']') {
            openPair = false;
            openPos = std::string::npos;
            ++k;
        }
    }
    if (openPair && openPos != std::string::npos) {
        if (!decoded.empty() && decoded.back() == ']') decoded.pop_back();
        if (trimAscii(decoded.substr(openPos + 2u)).empty()) decoded.erase(openPos);
        else decoded += "]]";
    } else if (!decoded.empty() && decoded.back() == '[') {
        decoded.pop_back();
    }
    return decoded;
}

} // namespace

bool tryExtractPartialStreamingHoverToon(const std::string& accumulatedToon,
                                         const std::string& fallbackWord,
                                         AiExplainResult& outPartial) {
    const size_t nl = accumulatedToon.rfind('\n');
    if (nl == std::string::npos) return false;

    ToonDoc doc;
    if (!ToonDoc::parseLlm(accumulatedToon.substr(0, nl), doc, nullptr, nullptr,
                           /*allowLineTrimSalvage=*/false)) {
        return false;
    }
    const ToonVal root = doc.root();
    if (!root.isObj()) return false;

    bool hasInSent = false;
    (void)root.getBool("in_sentence", true, &hasInSent);
    const bool completedSenseBoundary =
        hasInSent || root.has("sentence") || root.has("s") || root.has("translation") || root.has("t");
    if (!completedSenseBoundary) return false;

    const std::string typo = sanitizeAiWord(root.getStr("typo_of", "y"));
    if (!typo.empty()) return false; // Wait for full pass to validate spelling typo corrections

    std::string word = sanitizeAiWord(root.getStr("word", "w"));
    if (word.empty()) word = sanitizeAiWord(fallbackWord);
    std::string ctx = trimAscii(root.getStr("context_meaning", "m"));
    if (word.empty() || ctx.empty()) return false;

    outPartial = AiExplainResult{};
    outPartial.ok = true;
    outPartial.isPartial = true;
    outPartial.word = word;
    outPartial.sourceLang = normalizeLanguageHintTag(root.getStr("lang", "l"));
    outPartial.phonetic = normalizePhoneticForWord(word, root.getStr("phonetic", "p"));
    outPartial.lemma = sanitizeAiWord(root.getStr("lemma", "b"));
    if (!outPartial.lemma.empty()) {
        const bool trMode = hasTurkishSpecificChars(word) || hasTurkishSpecificChars(outPartial.lemma);
        if (toLowerUtf8(outPartial.lemma, trMode) == toLowerUtf8(word, trMode)) outPartial.lemma.clear();
    }
    outPartial.dictDef = sanitizeAiDictDef(root.getStr("dict_def", "d"));
    outPartial.contextMeaning = std::move(ctx);
    return true;
}

bool tryExtractStreamingFastTranslateProgress(const std::string& accumulatedToon,
                                              const std::string& targetWord,
                                              FastTranslateStreamState& outState) {
    outState = FastTranslateStreamState{};
    const size_t nl = accumulatedToon.rfind('\n');
    if (nl == std::string::npos) return false;

    ToonDoc completedDoc;
    if (!ToonDoc::parseLlm(accumulatedToon.substr(0, nl), completedDoc, nullptr, nullptr,
                           /*allowLineTrimSalvage=*/false)) {
        return false;
    }
    const ToonVal cRoot = completedDoc.root();
    if (!cRoot.isObj()) return false;

    std::string ctx = trimAscii(cRoot.getStr("context_meaning", "m"));
    if (ctx.empty()) return false;
    outState.contextMeaning = std::move(ctx);

    bool hasInSent = false;
    const bool inSent = cRoot.getBool("in_sentence", true, &hasInSent);
    if (hasInSent) {
        outState.hasInSentence = true;
        outState.inSentence = inSent;
    }

    if (!outState.hasInSentence || outState.inSentence) {
        const std::string rawSent = collapseSentenceLineBreaks(cRoot.getStr("sentence", "s"));
        const std::string plainSent = trimAscii(parseHighlightMarkers(rawSent).text);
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

    ToonDoc liveDoc;
    if (ToonDoc::parseLlm(accumulatedToon, liveDoc, nullptr, nullptr,
                          /*allowLineTrimSalvage=*/false)) {
        const ToonVal lRoot = liveDoc.root();
        if (lRoot.has("translation") || lRoot.has("t")) {
            std::string decoded = collapseSentenceLineBreaks(lRoot.getStr("translation", "t"));
            decoded = normalizeStreamingHighlightPreview(std::move(decoded));
            if (!decoded.empty()) {
                outState.partialTranslation = parseHighlightMarkers(decoded);
            }
        }
    }
    return true;
}

bool tryExtractStreamingFastTranslateProgress(const std::string& accumulatedToon,
                                              std::string& outContextMeaning,
                                              HighlightedText& outPartialTranslation) {
    FastTranslateStreamState st;
    if (!tryExtractStreamingFastTranslateProgress(accumulatedToon, {}, st)) {
        outContextMeaning.clear();
        outPartialTranslation = HighlightedText{};
        return false;
    }
    outContextMeaning = std::move(st.contextMeaning);
    outPartialTranslation = std::move(st.partialTranslation);
    return true;
}

bool tryExtractPartialFastTranslateToon(const std::string& accumulatedToon,
                                        std::string& outContextMeaning) {
    HighlightedText unusedTr;
    return tryExtractStreamingFastTranslateProgress(accumulatedToon, outContextMeaning, unusedTr);
}

} // namespace hoverdict::ai_detail
