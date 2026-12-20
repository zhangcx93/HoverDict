#include "caption/caption_translator.h"
#include "ai/ai_chat_transport.h"
#include "caption/caption_context.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_text_format.h"
#include "common/log.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace hoverdict {

namespace {

std::string buildFastCaptionTranslateSystemPrompt(const std::string& destLang,
                                                  bool allowSameSentinel,
                                                  const std::string& sceneContextBlock,
                                                  bool /*hasDraft*/) {
    // Keep `draftRule` and `sameRule` unconditional so the `system` prompt stays 100% byte-identical
    // across `live` (no `<draft>`) and `final` (with `<draft>`) requests, keeping local LLM KV-cache hot!
    static constexpr const char* kDraftRule =
        "- If <draft> is given, it is ALREADY visible on screen to the reader: for <text status=\"live\">, keep <draft>'s opening wording verbatim and smoothly append only the translation of the newly spoken words (revise earlier words ONLY if the spoken source words themselves changed meaning); for <text status=\"final\">, keep the opening consistent unless the completed sentence or <scene>/<ctx> reveals an actual mishearing or broken phrasing.\n";
    const std::string draftRule(kDraftRule);
    const std::string statusRule =
        "- <text status=\"live\"> is an unfinished mid-sentence spoken fragment: translate ONLY the words spoken so far without inventing closures or adding a trailing period (unless <text> itself ends with . ? ! \xE3\x80\x82 \xEF\xBC\x9F \xEF\xBC\x81). <text status=\"final\"> is a finalized utterance: translate cleanly with natural punctuation.\n";
    std::string prompt;
    if (!allowSameSentinel) {
        prompt = "Live subtitle translator to " + destLang + ".\n"
                 "- Translate ONLY the exact words inside <text>; NEVER repeat <ctx> or <scene>, and NEVER finish, extrapolate, or pull unstated words/facts from <ctx> or <scene> when <text> is an incomplete fragment.\n" +
                 statusRule +
                 "- <text> comes from live ASR and may mishear a well-known term in <scene>'s domain or <ctx> as a phonetically similar word. Repair such a mishearing using its official/idiomatic " + destLang + " name ONLY when the spoken word is clearly a phonetic near-match and you are HIGHLY CONFIDENT of the exact real term; NEVER replace an ordinary sensible word or invent an unrelated/fictional name.\n"
                 "- Keep terminology consistent with <scene> and <ctx>.\n"
                 "- Even if <text> is a short or incomplete spoken fragment, ALWAYS translate its exact words into " + destLang + "; NEVER copy or echo the source language.\n" +
                 draftRule +
                 "- Plain text only: NEVER use LaTeX ($...$, \\pi) or Markdown (**...**); use Unicode symbols (\xCF\x80, \xC3\x97, \xC2\xB2).\n"
                 "- Output ONLY the natural " + destLang + " translation of <text>.";
    } else {
        const std::string sameRule =
            "- Output ONLY [SAME] if <text> ITSELF is already completely " + destLang +
            " (ignoring acronyms/brands) — NEVER output [SAME] just because <draft> already matches.\n";
        prompt = "Live subtitle translator to " + destLang + ".\n"
                 "- Translate ONLY the exact words inside <text>; NEVER repeat <ctx> or <scene>, and NEVER finish, extrapolate, or pull unstated words/facts from <ctx> or <scene> when <text> is an incomplete fragment.\n" +
                 statusRule +
                 "- <text> comes from live ASR and may mishear a well-known term in <scene>'s domain or <ctx> as a phonetically similar word. Repair such a mishearing using its official/idiomatic " + destLang + " name ONLY when the spoken word is clearly a phonetic near-match and you are HIGHLY CONFIDENT of the exact real term; NEVER replace an ordinary sensible word or invent an unrelated/fictional name.\n"
                 "- Keep terminology consistent with <scene> and <ctx>.\n" +
                 draftRule +
                 sameRule +
                 "- If mixed-language or foreign (even a short fragment), translate ALL foreign parts to " + destLang +
                 " and keep " + destLang + " natural; NEVER copy the foreign language or translate to English.\n"
                 "- Plain text only: NEVER use LaTeX ($...$, \\pi) or Markdown (**...**); use Unicode symbols (\xCF\x80, \xC3\x97, \xC2\xB2).\n"
                 "- Output ONLY the translation or [SAME].";
    }
    if (!sceneContextBlock.empty()) {
        prompt += "\n" + sceneContextBlock;
    }
    return prompt;
}

std::string normalizeDedupKey(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if ((cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) {
            out.push_back(static_cast<char>(cp));
        } else if (cp >= 'A' && cp <= 'Z') {
            out.push_back(static_cast<char>(cp + 32));
        } else if (cp > 0x7Fu && isUnicodeLetterCp(cp)) {
            encodeUtf8Codepoint(toLowerCodepoint(cp), out);
        }
    }
    return out;
}

bool isModelUnavailableError(const std::string& err) {
    const std::string lo = toLowerAscii(err);
    if (lo.find("http 404") != std::string::npos ||
        lo.find("model_not_found") != std::string::npos ||
        lo.find("invalid model") != std::string::npos) {
        return true;
    }
    if (lo.find("model") == std::string::npos) return false;
    return lo.find("not found") != std::string::npos ||
           lo.find("not supported") != std::string::npos ||
           lo.find("does not exist") != std::string::npos ||
           lo.find("unknown model") != std::string::npos ||
           lo.find("unavailable") != std::string::npos;
}

bool mightStillBeSameSentinelPrefix(const std::string& raw) {
    const std::string t = trimAscii(raw);
    if (t.empty()) return true;
    if (t[0] != '[') return false;
    const std::string lo = toLowerAscii(t);
    static constexpr const char* kFull = "[same]";
    return lo.size() <= 6 && std::string(kFull).compare(0, lo.size(), lo) == 0;
}

void stripXmlBlock(std::string& s, const char* openTag, const char* closeTag) {
    if (s.find('<') == std::string::npos) return;
    const size_t openLen = std::strlen(openTag);
    const size_t closeLen = std::strlen(closeTag);
    while (true) {
        const std::string lo = toLowerAscii(s);
        const size_t p = lo.find(openTag);
        if (p == std::string::npos) break;
        const size_t q = lo.find(closeTag, p + openLen);
        if (q != std::string::npos) {
            s.erase(p, (q + closeLen) - p);
        } else {
            // If an unclosed context wrapper leaked mid-stream, strip only the tag token itself
            s.erase(p, openLen);
        }
    }
}

std::string cleanTranslatedCaptionOutput(std::string raw, bool streamingPartial = false) {
    raw = ai_detail::stripThinkBlocks(std::move(raw));
    if (isSameLanguageCaptionSentinel(raw)) return {};
    // Strip any leaked prompt context blocks before unwrapping <text>...</text>.
    stripXmlBlock(raw, "<scene>", "</scene>");
    stripXmlBlock(raw, "<ctx>", "</ctx>");
    stripXmlBlock(raw, "<draft>", "</draft>");
    raw = trimAscii(raw);
    if (isSameLanguageCaptionSentinel(raw)) return {};
    if (asciiStartsWithIgnoreCase(raw, "<text")) {
        const size_t gt = raw.find('>');
        if (gt != std::string::npos && gt <= 32 && (gt == 5 || raw[5] == ' ')) {
            raw = trimAscii(raw.substr(gt + 1));
        } else if (streamingPartial && raw.size() <= 32 && (raw.size() == 5 || raw[5] == ' ')) {
            return {};
        }
    } else if (streamingPartial && !raw.empty() && raw.front() == '<' && raw.size() < 7) {
        const std::string lowHead = toLowerAscii(raw);
        for (const char* tag : { "<text", "<ctx>", "<scene>", "<draft>" }) {
            if (std::strncmp(tag, lowHead.c_str(), lowHead.size()) == 0) return {};
        }
    }
    if (raw.size() >= 7 && asciiStartsWithIgnoreCase(raw.substr(raw.size() - 7), "</text>")) {
        raw = trimAscii(raw.substr(0, raw.size() - 7));
    } else if (streamingPartial && !raw.empty()) {
        static constexpr const char* kCloseTag = "</text>";
        for (size_t k = std::min<size_t>(6, raw.size()); k >= 1; --k) {
            const std::string tailLow = toLowerAscii(raw.substr(raw.size() - k));
            if (std::strncmp(kCloseTag, tailLow.c_str(), k) == 0) {
                raw = trimAscii(raw.substr(0, raw.size() - k));
                break;
            }
        }
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    raw = normalizeCaptionRichText(raw, streamingPartial);
    raw = sanitizeCaptionTranscript(std::move(raw), streamingPartial, /*isTranslation=*/true);
    if (asciiStartsWithIgnoreCase(raw, "t:")) {
        raw = trimAscii(raw.substr(2));
    } else if (asciiStartsWithIgnoreCase(raw, "translation:")) {
        raw = trimAscii(raw.substr(12));
    }
    if (raw.size() >= 2 &&
        ((raw.front() == '"' && raw.back() == '"') ||
         (raw.front() == '\'' && raw.back() == '\''))) {
        raw = trimAscii(raw.substr(1, raw.size() - 2));
    }
    if (isSameLanguageCaptionSentinel(raw)) return {};
    return raw;
}

struct LatinWordStats {
    int totalWords = 0;
    int nonAcronymWords = 0;
    int diacriticWords = 0;
};

LatinWordStats analyzeLatinWordsUtf8(const std::string& text) {
    LatinWordStats st;
    size_t i = 0;
    int len = 0;
    bool allUpper = true;
    bool hasDiacritic = false;
    auto flush = [&]() {
        if (len >= 2) {
            ++st.totalWords;
            if (hasDiacritic) ++st.diacriticWords;
            if (!allUpper || hasDiacritic || len >= 6) {
                ++st.nonAcronymWords;
            }
        }
        len = 0;
        allUpper = true;
        hasDiacritic = false;
    };
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if ((cp >= 'A' && cp <= 'Z')) {
            ++len;
        } else if (cp >= 'a' && cp <= 'z') {
            ++len;
            allUpper = false;
        } else if (cp >= 0x00C0u && cp <= 0x024Fu && isUnicodeLetterCp(cp)) {
            ++len;
            hasDiacritic = true;
            allUpper = false;
        } else {
            flush();
        }
    }
    flush();
    return st;
}

bool isKnownLatinTargetLanguageName(const std::string& low) {
    static constexpr const char* kLatinTargets[] = {
        "english", "spanish", "french", "german", "portuguese", "italian",
        "turkish", "dutch", "polish", "swedish", "vietnamese", "indonesian", "malay"
    };
    for (const char* name : kLatinTargets) {
        if (low.find(name) != std::string::npos) return true;
    }
    return isLatinLanguageCode(low);
}

bool shouldHoldBackStreamingPartialEcho(const std::string& originalText,
                                        const std::string& partialTrans,
                                        const std::string& targetLang) {
    if (originalText.empty() || partialTrans.empty()) return false;
    const ScriptCounts tSc = countScriptsUtf8(partialTrans);
    if (tSc.total() == 0) return false;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    bool missingTargetScript = false;
    if (low.find("chinese") != std::string::npos || low.find("zh") != std::string::npos ||
        low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos) {
        missingTargetScript = (tSc.cjk == 0);
    } else if (low.find("japanese") != std::string::npos || low == "ja") {
        missingTargetScript = (tSc.kana == 0 && tSc.cjk == 0);
    } else if (low.find("korean") != std::string::npos || low == "ko") {
        missingTargetScript = (tSc.hangul == 0);
    } else if (low.find("russian") != std::string::npos || low == "ru") {
        missingTargetScript = (tSc.cyrillic == 0);
    } else if (low.find("arabic") != std::string::npos || low == "ar") {
        missingTargetScript = (tSc.arabic == 0);
    }
    if (!missingTargetScript) return false;
    const std::string nOrig = normalizeDedupKey(originalText);
    const std::string nPart = normalizeDedupKey(partialTrans);
    return !nPart.empty() && !nOrig.empty() && nOrig.find(nPart) != std::string::npos;
}

} // namespace

bool isSameLanguageCaptionSentinel(const std::string& raw) {
    const std::string lo = toLowerAscii(trimAscii(raw));
    return lo == "[same]" || lo == "[same_lang]" || lo == "[no_translation]" || lo == "same";
}

bool captionTextAlreadyPureTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;

    const ScriptCounts sc = countScriptsUtf8(trimmed);
    if (sc.total() == 0) return true; // Pure numbers / punctuation only -> nothing to translate

    const int otherScripts = sc.hebrew + sc.indic + sc.unspacedBrahmic + sc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const LatinWordStats lat = analyzeLatinWordsUtf8(trimmed);

    const bool isZhTarget = (low.find("chinese") != std::string::npos ||
                             low.find("zh") != std::string::npos ||
                             low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZhTarget) {
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) {
            return false;
        }
        if (lat.diacriticWords > 0) return false;
        if (lat.nonAcronymWords >= 2) return false;
        if (lat.nonAcronymWords == 1 && sc.cjk < 3) return false;
        if (sc.latin >= 12 && sc.cjk < sc.latin) return false;
        return true;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        if (sc.kana == 0) return false;
        if (sc.hangul > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.cjkAll() >= sc.latin);
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        if (sc.hangul == 0) return false;
        if (sc.kana > 0 || sc.cjk > 0 || sc.arabic > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.hangul >= sc.latin);
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        if (sc.cyrillic == 0) return false;
        if (sc.cjkAll() > 0 || sc.arabic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.cyrillic >= sc.latin);
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        if (sc.arabic == 0) return false;
        if (sc.cjkAll() > 0 || sc.cyrillic > 0 || sc.greek > 0 || otherScripts > 0) return false;
        return lat.diacriticWords == 0 && lat.nonAcronymWords <= 1 && (sc.arabic >= sc.latin);
    }
    // For Latin-script and other world target languages (Thai, Hindi, Hebrew, English, Spanish, etc.),
    // let the translator distinguish languages accurately and return `[SAME]` when no translation is needed.
    return false;
}

bool captionTextCanPlausiblyBeTargetLang(const std::string& text, const std::string& targetLang) {
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty()) return true;
    const ScriptCounts sc = countScriptsUtf8(trimmed);
    if (sc.total() == 0) return true;

    const int otherScripts = sc.hebrew + sc.indic + sc.unspacedBrahmic + sc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const bool isZhTarget = (low.find("chinese") != std::string::npos ||
                             low.find("zh") != std::string::npos ||
                             low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZhTarget) {
        if (sc.cjk == 0) return false;
        if (sc.kana > 0 || sc.hangul > 0 || sc.cyrillic > 0 || sc.arabic > 0 || sc.greek > 0 || otherScripts > 0) {
            return false;
        }
        return sc.cjk * 2 >= sc.latin;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        return (sc.kana > 0 || sc.cjk > 0) && sc.hangul == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        return sc.hangul > 0 && sc.kana == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        return sc.cyrillic > 0 && sc.cjkAll() == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        return sc.arabic > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && otherScripts == 0;
    }
    if (low.find("greek") != std::string::npos || low == "el") {
        return sc.greek > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && sc.arabic == 0 && otherScripts == 0;
    }
    if (isKnownLatinTargetLanguageName(low)) {
        return sc.latin > 0 && sc.cjkAll() == 0 && sc.cyrillic == 0 && sc.arabic == 0 && sc.greek == 0 && otherScripts == 0;
    }
    // Custom world-script target (e.g. Thai, Hindi, Hebrew): plausible when non-Latin world script letters exist
    return otherScripts > 0 || sc.latin > 0;
}

bool isUntranslatedCaptionEcho(const std::string& originalText,
                               const std::string& candidateTrans,
                               const std::string& targetLang) {
    const std::string orig = trimAscii(originalText);
    const std::string trans = trimAscii(candidateTrans);
    if (orig.empty() || trans.empty()) return false;
    if (captionTextAlreadyPureTargetLang(orig, targetLang)) return false;

    const std::string nOrig = normalizeDedupKey(orig);
    const std::string nTrans = normalizeDedupKey(trans);
    if (nOrig.size() >= 2 && nOrig == nTrans) return true;

    const ScriptCounts oSc = countScriptsUtf8(orig);
    const ScriptCounts tSc = countScriptsUtf8(trans);
    if (tSc.total() == 0) return false; // Pure numbers / punctuation (e.g. "0.907") are valid in any language

    const int tOther = tSc.hebrew + tSc.indic + tSc.unspacedBrahmic + tSc.otherAlpha;
    const std::string low = toLowerAscii(targetLang.empty() ? "Simplified Chinese" : targetLang);
    const bool isZh = (low.find("chinese") != std::string::npos ||
                       low.find("zh") != std::string::npos ||
                       low.find("\xE4\xB8\xAD\xE6\x96\x87") != std::string::npos);
    if (isZh) {
        if (tSc.cjk == 0 &&
            (tSc.hangul > 0 || tSc.kana > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tSc.greek > 0 || tOther > 0 ||
             (tSc.latin >= 3 && oSc.latin >= 3))) {
            return true;
        }
        if (tSc.hangul > 0 && tSc.hangul >= tSc.cjk) return true;
        if (tSc.kana > 0 && tSc.kana >= tSc.cjk) return true;
        if (tOther > 0 && tOther >= tSc.cjk) return true;
        return false;
    }
    if (low.find("japanese") != std::string::npos || low == "ja") {
        return (tSc.kana == 0 && tSc.cjk == 0) &&
               (tSc.hangul > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("korean") != std::string::npos || low == "ko") {
        return tSc.hangul == 0 &&
               (tSc.cjk > 0 || tSc.kana > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("russian") != std::string::npos || low == "ru") {
        return tSc.cyrillic == 0 && (tSc.cjkAll() > 0 || tSc.arabic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (low.find("arabic") != std::string::npos || low == "ar") {
        return tSc.arabic == 0 && (tSc.cjkAll() > 0 || tSc.cyrillic > 0 || tOther > 0 || (tSc.latin >= 3 && oSc.latin >= 3));
    }
    if (isKnownLatinTargetLanguageName(low)) {
        return tSc.latin == 0 && (tSc.cjkAll() > 0 || tSc.cyrillic > 0 || tSc.arabic > 0 || tSc.greek > 0 || tOther > 0);
    }
    return false;
}

CaptionTranslationPool::CaptionTranslationPool() = default;

void CaptionTranslationPool::ensureWorkersStartedLocked() {
    if (exit_ || !workers_.empty()) return;
    workers_.reserve(kPoolThreads);
    for (size_t i = 0; i < kPoolThreads; ++i) {
        workers_.emplace_back([this]() { workerMain(); });
    }
}

CaptionTranslationPool::~CaptionTranslationPool() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        exit_ = true;
        pending_.clear();
        for (auto& slot : inFlight_) {
            if (slot.cancel) slot.cancel->store(true, std::memory_order_release);
        }
    }
    cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
}

std::string CaptionTranslationPool::resolveEffectiveModelLocked(const std::string& endpoint,
                                                                const std::string& requestedModel) const {
    auto it = activeModelFallback_.find(endpoint + "|" + requestedModel);
    return (it != activeModelFallback_.end() && !it->second.empty()) ? it->second : requestedModel;
}

void CaptionTranslationPool::configure(const AppConfig& cfg, CaptionTranslateCallbacks cbs) {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (cfgSnap_.ai != cfg.ai) {
            activeModelFallback_.clear();
        }
        if (cfgSnap_.targetLanguage != cfg.targetLanguage) {
            ++poolEpoch_;
            pending_.clear();
            latestRevBySeg_.clear();
            latestFinalRevBySeg_.clear();
            latestAppliedRevBySeg_.clear();
            completedBySeg_.clear();
            for (auto& slot : inFlight_) {
                if (slot.cancel) slot.cancel->store(true, std::memory_order_release);
            }
            wake = true;
        }
        cfgSnap_ = cfg;
        cbs_ = std::move(cbs);
    }
    if (wake) cv_.notify_all();
}

void CaptionTranslationPool::resetSession(uint64_t newSessionGen) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        activeSessionGen_ = newSessionGen;
        ++poolEpoch_;
        pending_.clear();
        latestRevBySeg_.clear();
        latestFinalRevBySeg_.clear();
        latestAppliedRevBySeg_.clear();
        completedBySeg_.clear();
        for (auto& slot : inFlight_) {
            if (slot.cancel) slot.cancel->store(true, std::memory_order_release);
        }
    }
    cv_.notify_all();
}

void CaptionTranslationPool::cancelSegment(uint64_t sessionGen, uint64_t segId, bool markFinal) {
    if (segId == 0) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || sessionGen != activeSessionGen_) return;
        const uint64_t rev = ++latestRevBySeg_[segId];
        latestAppliedRevBySeg_[segId] = rev;
        if (markFinal) {
            latestFinalRevBySeg_[segId] = rev;
        } else {
            latestFinalRevBySeg_.erase(segId);
        }
        completedBySeg_.erase(segId);
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
            return e.job.segId == segId;
        }), pending_.end());
        for (auto& slot : inFlight_) {
            if (slot.segId == segId && slot.cancel) {
                slot.cancel->store(true, std::memory_order_release);
            }
        }
    }
    cv_.notify_all();
}

bool CaptionTranslationPool::hasActiveWork() const {
    std::lock_guard<std::mutex> lk(mu_);
    return !pending_.empty() || !inFlight_.empty();
}

void CaptionTranslationPool::submit(CaptionTranslateJob job) {
    if (job.segId == 0 || trimAscii(job.originalText).empty()) return;
    if (job.target.endpoint.empty() || job.target.model.empty()) return;

    const std::string effTargetLang = job.target.targetLanguage.empty()
        ? "Simplified Chinese" : job.target.targetLanguage;
    const std::string normKey = normalizeDedupKey(job.originalText);
    const std::string rawWantModel = (!job.isFinal && !job.target.interimModel.empty())
        ? job.target.interimModel : job.target.model;

    std::vector<std::pair<uint64_t, uint64_t>> evictedFinals;
    CaptionTranslateCallbacks evictedCbs;
    bool notifyWorker = false;

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (exit_ || job.sessionGen != activeSessionGen_) return;

        // Never let a late speculative draft overwrite or supersede an already finalized segment!
        if (!job.isFinal && latestFinalRevBySeg_.find(job.segId) != latestFinalRevBySeg_.end()) {
            return;
        }

        // On single-slot local GPUs, skip speculative drafts whenever >= 2 finalized sentences are
        // already queued so limited VRAM/compute prioritizes finalized lines with zero backlog.
        if (!job.isFinal && ai_detail::isLocalEndpointUrl(job.target.endpoint)) {
            size_t queuedFinals = 0;
            for (const auto& q : pending_) {
                if (q.job.isFinal) ++queuedFinals;
            }
            if (queuedFinals >= 2u) return;
        }

        const std::string wantModel = resolveEffectiveModelLocked(job.target.endpoint, rawWantModel);

        // Zero-waste in-flight promotion: if FINAL arrives with the exact same normalized wording AND
        // the same effective model tier as an already in-flight speculative translation, promote it!
        if (job.isFinal && !normKey.empty()) {
            for (auto& slot : inFlight_) {
                if (slot.segId == job.segId && slot.cancel && !slot.cancel->load(std::memory_order_acquire) &&
                    slot.origNormKey == normKey && slot.targetLang == effTargetLang && slot.model == wantModel) {
                    slot.isFinal = true;
                    if (slot.promotedFinal) slot.promotedFinal->store(true, std::memory_order_release);
                    latestRevBySeg_[job.segId] = slot.revision;
                    latestFinalRevBySeg_[job.segId] = slot.revision;
                    pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
                        return e.job.segId == job.segId;
                    }), pending_.end());
                    return;
                }
            }
        }

        const uint64_t rev = ++latestRevBySeg_[job.segId];
        if (job.isFinal) {
            latestFinalRevBySeg_[job.segId] = rev;
        }
        if (latestRevBySeg_.size() > 256) {
            uint64_t minKeep = (job.segId > 128) ? (job.segId - 128) : 0;
            for (auto it = latestRevBySeg_.begin(); it != latestRevBySeg_.end(); ) {
                if (it->first < minKeep) it = latestRevBySeg_.erase(it);
                else ++it;
            }
            for (auto it = latestFinalRevBySeg_.begin(); it != latestFinalRevBySeg_.end(); ) {
                if (it->first < minKeep) it = latestFinalRevBySeg_.erase(it);
                else ++it;
            }
            for (auto it = latestAppliedRevBySeg_.begin(); it != latestAppliedRevBySeg_.end(); ) {
                if (it->first < minKeep) it = latestAppliedRevBySeg_.erase(it);
                else ++it;
            }
            for (auto it = completedBySeg_.begin(); it != completedBySeg_.end(); ) {
                if (it->first < minKeep) it = completedBySeg_.erase(it);
                else ++it;
            }
        }

        for (auto& slot : inFlight_) {
            if (slot.segId != job.segId || slot.revision >= rev || !slot.cancel) continue;
            if (job.isFinal) {
                slot.cancel->store(true, std::memory_order_release);
            } else {
                const bool extendsInFlightPrefix =
                    !slot.origNormKey.empty() && normKey.size() >= slot.origNormKey.size() &&
                    normKey.compare(0, slot.origNormKey.size(), slot.origNormKey) == 0 &&
                    slot.targetLang == effTargetLang && slot.model == wantModel;
                // Cancel stale speculative jobs immediately whenever ASR auto-corrected the in-flight prefix
                // (or target/model changed), while keeping pure right-extensions running so live translation
                // updates continuously instead of starving behind repeated pre-completion cancellations.
                if (!extendsInFlightPrefix) {
                    slot.cancel->store(true, std::memory_order_release);
                }
            }
        }

        // Coalesce if a pending job for this segment already exists
        bool coalesced = false;
        for (auto& q : pending_) {
            if (q.job.segId == job.segId) {
                if (q.job.isFinal && !job.isFinal) return;
                q.job = std::move(job);
                q.revision = rev;
                q.epoch = poolEpoch_;
                coalesced = true;
                notifyWorker = true;
                break;
            }
        }

        if (!coalesced) {
            // Cap pending backlog so extreme outages never build up multi-sentence lag.
            // If an extreme burst evicts a FINAL job, notify `onFinished(ok=false, isFinal=true)` outside `mu_`
            // so its UI segment never stays stuck in `streaming = true`.
            while (pending_.size() >= 10) {
                auto specIt = std::find_if(pending_.begin(), pending_.end(),
                                           [](const QueuedEntry& e) { return !e.job.isFinal; });
                if (specIt != pending_.end()) {
                    pending_.erase(specIt);
                } else {
                    if (evictedFinals.empty()) evictedCbs = cbs_;
                    evictedFinals.emplace_back(pending_.front().job.sessionGen, pending_.front().job.segId);
                    pending_.pop_front();
                }
            }

            pending_.push_back(QueuedEntry{ std::move(job), rev, poolEpoch_ });
            notifyWorker = true;
        }
        if (notifyWorker) {
            ensureWorkersStartedLocked();
        }
    }

    if (notifyWorker) cv_.notify_one();
    if (!evictedFinals.empty() && evictedCbs.onFinished) {
        for (const auto& ev : evictedFinals) {
            evictedCbs.onFinished(ev.first, ev.second, false, {}, true, {});
        }
    }
}

bool CaptionTranslationPool::popNextJob(QueuedEntry& outEntry,
                                        std::shared_ptr<std::atomic<bool>>& outCancel,
                                        std::shared_ptr<std::atomic<bool>>& outPromotedFinal) {
    std::unique_lock<std::mutex> lk(mu_);
    while (true) {
        if (exit_) return false;

        int bestIdx = -1;
        for (size_t i = 0; i < pending_.size(); ++i) {
            const auto& cand = pending_[i];
            if (cand.job.sessionGen != activeSessionGen_ || cand.epoch != poolEpoch_) continue;
            const bool isLocal = ai_detail::isLocalEndpointUrl(cand.job.target.endpoint);
            if (isLocal && activeLocalCount_ >= 1) continue;

            bool segBusy = false;
            for (const auto& slot : inFlight_) {
                if (slot.segId == cand.job.segId) {
                    segBusy = true;
                    break;
                }
            }
            if (segBusy) continue;

            if (bestIdx < 0) {
                bestIdx = static_cast<int>(i);
            } else {
                const auto& cur = pending_[static_cast<size_t>(bestIdx)];
                if (cand.job.isFinal && !cur.job.isFinal) {
                    bestIdx = static_cast<int>(i);
                } else if (cand.job.isFinal == cur.job.isFinal) {
                    if (cand.job.isFinal ? (cand.job.segId < cur.job.segId)
                                         : (cand.job.segId > cur.job.segId)) {
                        bestIdx = static_cast<int>(i);
                    }
                }
            }
        }

        if (bestIdx >= 0) {
            outEntry = std::move(pending_[static_cast<size_t>(bestIdx)]);
            pending_.erase(pending_.begin() + bestIdx);
            outCancel = std::make_shared<std::atomic<bool>>(false);
            outPromotedFinal = std::make_shared<std::atomic<bool>>(outEntry.job.isFinal);
            const std::string effLang = outEntry.job.target.targetLanguage.empty()
                ? "Simplified Chinese" : outEntry.job.target.targetLanguage;
            const std::string rawSlotModel = (!outEntry.job.isFinal && !outEntry.job.target.interimModel.empty())
                ? outEntry.job.target.interimModel : outEntry.job.target.model;
            const std::string slotModel = resolveEffectiveModelLocked(outEntry.job.target.endpoint, rawSlotModel);
            inFlight_.push_back(InFlightSlot{
                outEntry.job.segId, outEntry.revision, outEntry.job.isFinal,
                normalizeDedupKey(outEntry.job.originalText), effLang, slotModel,
                outCancel, outPromotedFinal
            });
            if (ai_detail::isLocalEndpointUrl(outEntry.job.target.endpoint)) {
                ++activeLocalCount_;
            }
            return true;
        }

        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const QueuedEntry& e) {
            return e.job.sessionGen != activeSessionGen_ || e.epoch != poolEpoch_;
        }), pending_.end());

        cv_.wait(lk);
    }
}

void CaptionTranslationPool::workerMain() {
    while (true) {
        QueuedEntry entry;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::shared_ptr<std::atomic<bool>> promotedFinal;
        if (!popNextJob(entry, cancel, promotedFinal)) break;

        const bool isLocal = ai_detail::isLocalEndpointUrl(entry.job.target.endpoint);
        const std::string targetLang = entry.job.target.targetLanguage.empty()
            ? "Simplified Chinese" : entry.job.target.targetLanguage;
        const std::string normKey = normalizeDedupKey(entry.job.originalText);

        AppConfig cfg;
        CaptionTranslateCallbacks cbs;
        bool hasCompletedMatch = false;
        std::string cachedTrans;
        const std::string rawRequestedModel = (!entry.job.isFinal && !entry.job.target.interimModel.empty())
            ? entry.job.target.interimModel : entry.job.target.model;
        const std::string fallbackKey = entry.job.target.endpoint + "|" + rawRequestedModel;
        std::string activeModel;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cfg = cfgSnap_;
            cbs = cbs_;
            activeModel = resolveEffectiveModelLocked(entry.job.target.endpoint, rawRequestedModel);
            auto cit = completedBySeg_.find(entry.job.segId);
            if (!normKey.empty() && cit != completedBySeg_.end() &&
                cit->second.origNormKey == normKey && cit->second.targetLang == targetLang &&
                cit->second.model == activeModel) {
                hasCompletedMatch = true;
                cachedTrans = cit->second.translation;
            }
        }

        auto isStillCurrent = [&]() -> bool {
            if (cancel->load(std::memory_order_acquire)) return false;
            std::lock_guard<std::mutex> lk(mu_);
            if (exit_ || entry.job.sessionGen != activeSessionGen_ || entry.epoch != poolEpoch_) return false;
            auto fit = latestFinalRevBySeg_.find(entry.job.segId);
            if (fit != latestFinalRevBySeg_.end() && fit->second > entry.revision) return false;
            auto ait = latestAppliedRevBySeg_.find(entry.job.segId);
            if (ait != latestAppliedRevBySeg_.end() && ait->second >= entry.revision) return false;
            if (entry.job.isFinal || promotedFinal->load(std::memory_order_acquire)) {
                auto it = latestRevBySeg_.find(entry.job.segId);
                return it != latestRevBySeg_.end() && it->second == entry.revision;
            }
            return true;
        };

        // Atomically checks currency, reads `promotedFinal`, writes `completedBySeg_` cache, and removes the
        // `inFlight_` slot under ONE `mu_` critical section — eliminating any race between `submit(FINAL)`
        // in-flight promotion and worker completion.
        auto finalizeAndReleaseSlot = [&](bool cacheableOk,
                                          const std::string& cacheTrans,
                                          bool& outStillCurrent,
                                          bool& outEffFinal) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                outEffFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                bool cur = !cancel->load(std::memory_order_acquire) &&
                           !exit_ && (entry.job.sessionGen == activeSessionGen_) &&
                           (entry.epoch == poolEpoch_);
                if (cur) {
                    auto fit = latestFinalRevBySeg_.find(entry.job.segId);
                    auto ait = latestAppliedRevBySeg_.find(entry.job.segId);
                    if ((fit != latestFinalRevBySeg_.end() && fit->second > entry.revision) ||
                        (ait != latestAppliedRevBySeg_.end() && ait->second >= entry.revision)) {
                        cur = false;
                    } else if (outEffFinal) {
                        auto it = latestRevBySeg_.find(entry.job.segId);
                        cur = (it != latestRevBySeg_.end() && it->second == entry.revision);
                    }
                }
                outStillCurrent = cur;
                if (cur && entry.job.sessionGen == activeSessionGen_) {
                    auto& applied = latestAppliedRevBySeg_[entry.job.segId];
                    if (entry.revision > applied) applied = entry.revision;
                    if (cacheableOk && !normKey.empty()) {
                        completedBySeg_[entry.job.segId] = CompletedSegCache{ normKey, targetLang, activeModel, cacheTrans };
                    }
                }
                for (auto it = inFlight_.begin(); it != inFlight_.end(); ++it) {
                    if (it->cancel == cancel) {
                        inFlight_.erase(it);
                        break;
                    }
                }
                if (isLocal && activeLocalCount_ > 0) --activeLocalCount_;
            }
            cv_.notify_all();
        };

        if (hasCompletedMatch) {
            bool cur = false, effFinal = false;
            finalizeAndReleaseSlot(false, {}, cur, effFinal);
            if (cur && cbs.onFinished) {
                logInfo("LiveCaption [Translate dedup] seg=" + std::to_string(entry.job.segId) +
                        (effFinal ? " (final)" : " (live)") + " reused cached translation (0 tokens)");
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, cachedTrans, effFinal, {});
            }
            continue;
        }

        std::shared_ptr<void> localGuard;
        if (entry.job.target.isBuiltinLocal && cbs.prepareLocalLlm) {
            std::string wakeErr;
            if (!cbs.prepareLocalLlm(cfg, cancel.get(), localGuard, wakeErr)) {
                bool cur = false, effFinal = false;
                finalizeAndReleaseSlot(false, {}, cur, effFinal);
                if (cur && cbs.onFinished) {
                    cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, wakeErr);
                }
                continue;
            }
        }

        if (captionTextAlreadyPureTargetLang(entry.job.originalText, targetLang)) {
            bool cur = false, effFinal = false;
            finalizeAndReleaseSlot(false, {}, cur, effFinal);
            if (cur && cbs.onFinished) {
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, {}, effFinal, {});
            }
            continue;
        }
        const std::string destLang = targetLang;
        const bool allowSameSentinel = captionTextCanPlausiblyBeTargetLang(entry.job.originalText, destLang);

        ai_detail::ChatCallRequest req;
        req.endpoint = entry.job.target.endpoint;
        req.model = activeModel;
        req.apiKey = entry.job.target.apiKey;
        req.maxTokens = 220;
        req.timeoutMs = isLocal ? 9000 : 7500;
        req.cancelFlag = cancel.get();
        req.schema = ai_detail::AiJsonSchemaKind::None;
        req.allowLocalTransientRetry = isLocal;
        req.allowHedge = !isLocal;

        auto configureRequestBody = [&](bool includeDraft, bool permitSame) {
            req.systemPrompt.clear();
            req.userText.clear();
            const bool effIsFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
            if (entry.job.target.isDedicatedMt) {
                const std::string lowMt = toLowerAscii(activeModel);
                const bool barePromptOnly = (lowMt.find("translategemma") != std::string::npos);
                if (!barePromptOnly) {
                    if (!entry.job.sceneContextBlock.empty()) {
                        req.userText += entry.job.sceneContextBlock + "\n";
                    }
                    if (!entry.job.priorContextSentence.empty()) {
                        req.userText += "<ctx>\n" + neutralizeCaptionPromptTags(entry.job.priorContextSentence) + "\n</ctx>\n";
                    }
                }
                const bool hasRefCtx = !req.userText.empty();
                const char* spanKind = (!barePromptOnly && !effIsFinal)
                    ? "unfinished live spoken fragment"
                    : "spoken subtitle";
                const std::string fragNote = (!barePromptOnly && !effIsFinal)
                    ? "; do NOT invent endings or add a trailing period unless present"
                    : "";
                req.userText += permitSame
                    ? (std::string("Translate ONLY the following ") + spanKind + " into natural " + destLang +
                       (hasRefCtx ? " (use <scene>/<ctx> for terminology and pronouns only; never repeat them; " : " (") +
                       "if already completely in " + destLang + ", output [SAME]; keep any " + destLang +
                       " words as-is" + fragNote + "):\n" + entry.job.originalText)
                    : (std::string("Translate ONLY the following ") + spanKind + " into natural " + destLang +
                       (hasRefCtx ? (" (use <scene>/<ctx> for terminology and pronouns only; never repeat them" + fragNote + ")")
                                  : (fragNote.empty() ? "" : (" (" + fragNote.substr(2) + ")"))) +
                       ":\n" + entry.job.originalText);
            } else {
                const bool hasDraft = includeDraft && !entry.job.existingTranslationDraft.empty();
                req.systemPrompt = buildFastCaptionTranslateSystemPrompt(
                    destLang, permitSame, entry.job.sceneContextBlock, hasDraft);
                if (!entry.job.priorContextSentence.empty()) {
                    req.userText += "<ctx>\n" + neutralizeCaptionPromptTags(entry.job.priorContextSentence) + "\n</ctx>\n";
                }
                if (hasDraft) {
                    req.userText += "<draft>" + neutralizeCaptionPromptTags(entry.job.existingTranslationDraft) + "</draft>\n";
                }
                req.userText += std::string(effIsFinal ? "<text status=\"final\">" : "<text status=\"live\">") +
                                neutralizeCaptionPromptTags(entry.job.originalText) + "</text>";
            }
        };
        const bool upgradingFromLiteInterim = entry.job.isFinal &&
            !entry.job.target.interimModel.empty() && entry.job.target.interimModel != activeModel;
        configureRequestBody(/*includeDraft=*/!upgradingFromLiteInterim, /*permitSame=*/allowSameSentinel);

        const uint64_t t0 = platform::monotonicMs();
        std::string acc;
        uint64_t lastEmitMs = 0;

        auto runAttempt = [&]() -> ai_detail::ChatCallResponse {
            acc.clear();
            lastEmitMs = 0;
            return ai_detail::executeChatCompletionStream(req, [&](const std::string& delta) {
                acc += delta;
                if (!isStillCurrent()) {
                    cancel->store(true, std::memory_order_release);
                    return;
                }
                if (mightStillBeSameSentinelPrefix(acc)) return;
                const uint64_t now = platform::monotonicMs();
                if (lastEmitMs == 0 || now - lastEmitMs >= 16ULL) {
                    const std::string clean = cleanTranslatedCaptionOutput(acc, /*streamingPartial=*/true);
                    if (!clean.empty() && cbs.onPartial &&
                        !isUntranslatedCaptionEcho(entry.job.originalText, clean, destLang) &&
                        !shouldHoldBackStreamingPartialEcho(entry.job.originalText, clean, destLang)) {
                        lastEmitMs = now;
                        const bool effFinal = entry.job.isFinal || promotedFinal->load(std::memory_order_acquire);
                        cbs.onPartial(entry.job.sessionGen, entry.job.segId, clean, effFinal);
                    }
                }
            });
        };

        ai_detail::ChatCallResponse resp = runAttempt();
        if (!resp.ok && !cancel->load(std::memory_order_acquire) &&
            !entry.job.target.fallbackModel.empty() && activeModel != entry.job.target.fallbackModel &&
            isModelUnavailableError(resp.error)) {
            logWarn("LiveCaption [Translate] model '" + activeModel + "' unavailable (" + resp.error +
                    ") — falling back to '" + entry.job.target.fallbackModel + "'");
            activeModel = entry.job.target.fallbackModel;
            {
                std::lock_guard<std::mutex> lk(mu_);
                activeModelFallback_[fallbackKey] = activeModel;
                for (auto& slot : inFlight_) {
                    if (slot.cancel == cancel) {
                        slot.model = activeModel;
                        break;
                    }
                }
            }
            req.model = activeModel;
            resp = runAttempt();
        }

        std::string rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
        bool isSameLang = resp.ok && isSameLanguageCaptionSentinel(rawResult);
        if (isSameLang && !cancel->load(std::memory_order_acquire) &&
            (!allowSameSentinel || !entry.job.existingTranslationDraft.empty())) {
            logWarn("LiveCaption [Translate] rejected spurious [SAME] on seg=" +
                    std::to_string(entry.job.segId) + " — retrying cleanly without <draft>");
            configureRequestBody(/*includeDraft=*/false, /*permitSame=*/false);
            resp = runAttempt();
            rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
            isSameLang = false;
        }

        std::string finalTrans = isSameLang ? std::string{} : cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);

        bool suppressedEcho = false;
        if (resp.ok && !isSameLang && !finalTrans.empty() && !cancel->load(std::memory_order_acquire) &&
            isUntranslatedCaptionEcho(entry.job.originalText, finalTrans, destLang)) {
            logWarn("LiveCaption [Translate] rejected untranslated source echo on seg=" +
                    std::to_string(entry.job.segId) + " — retrying strictly in " + destLang);
            configureRequestBody(/*includeDraft=*/false, /*permitSame=*/false);
            req.systemPrompt += "\nCRITICAL: Do NOT echo or copy the foreign source words! Output ONLY a " +
                                destLang + " translation.";
            const std::string prevModel = req.model;
            if (!entry.job.target.fallbackModel.empty() && entry.job.target.fallbackModel != req.model) {
                req.model = entry.job.target.fallbackModel;
            }
            resp = runAttempt();
            req.model = prevModel;
            rawResult = ai_detail::stripThinkBlocks(acc.empty() ? resp.assistantText : acc);
            finalTrans = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
            if (!finalTrans.empty() && isUntranslatedCaptionEcho(entry.job.originalText, finalTrans, destLang)) {
                logWarn("LiveCaption [Translate] retry still echoed source language on seg=" +
                        std::to_string(entry.job.segId) + " — suppressing untranslated echo");
                finalTrans.clear();
                suppressedEcho = true;
                resp.ok = true;
                resp.error.clear();
            }
        }

        const bool okDone = resp.ok && (isSameLang || suppressedEcho || !finalTrans.empty());
        bool stillCurrent = false;
        bool effFinal = false;
        finalizeAndReleaseSlot(okDone && !suppressedEcho, finalTrans, stillCurrent, effFinal);

        if (!stillCurrent) continue;

        const uint64_t elapsedMs = platform::monotonicMs() - t0;
        if (okDone) {
            logInfo("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                    (effFinal ? " (final)" : " (live)") +
                    (isSameLang ? " [same-lang]" : "") +
                    " latency=" + std::to_string(elapsedMs) + "ms" +
                    (resp.usageSummary.empty() ? "" : (" (" + resp.usageSummary + ")")));
            if (cbs.onFinished) {
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, true, finalTrans, effFinal, {});
            }
        } else {
            if (!resp.error.empty() && resp.error != "Cancelled") {
                logWarn("LiveCaption [Translate " + activeModel + "] seg=" + std::to_string(entry.job.segId) +
                        " failed in " + std::to_string(elapsedMs) + "ms: " + resp.error);
            }
            if (cbs.onFinished) {
                cbs.onFinished(entry.job.sessionGen, entry.job.segId, false, {}, effFinal, resp.error);
            }
        }
    }
}

} // namespace hoverdict
