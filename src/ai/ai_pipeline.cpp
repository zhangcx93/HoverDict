#include "ai/ai_pipeline.h"
#include "ai/ai_client.h"
#include "ai/ai_internal.h"
#include "audio/tts_lang.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ocr/sentence_extractor.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace hoverdict {

namespace {

using namespace ai_detail;

constexpr double kMinStandaloneSenseConf   = 0.65;
constexpr double kMinPartialSenseConf      = 0.58;
constexpr double kMinDisplaySenseConf      = 0.42;
constexpr double kStandaloneSentenceProb   = 0.15;
constexpr double kLongProseStandaloneProb  = 0.10;
constexpr double kAlreadyTargetLangProb    = 0.88;

bool isCancelled(const std::atomic<bool>* flag) {
    return flag && flag->load(std::memory_order_acquire);
}

std::string shortProviderTag(const std::string& endpoint, const std::string& model) {
    std::string tag = cloudConnectorDisplayTag(detectCloudConnector(endpoint));
    std::string full = model.empty() ? tag : (tag + " \xC2\xB7 " + model);
    return (full.size() > 28) ? tag : full;
}

bool hasCleanFastPathSentence(const OcrHit& hit) {
    if (!hit.hasSentenceContext || hit.sentence.empty()) return false;
    if (hit.fromDirectText) return !hasSuspiciousOcrSentenceBoundary(hit);
    if (looksLikeGarbledOcrText(hit.sentence)) return false;
    if (!hit.paragraphContext.empty() && looksLikeGarbledOcrText(hit.paragraphContext)) {
        return false;
    }
    if (hasSuspiciousOcrSentenceBoundary(hit)) return false;
    return true;
}

// RAII wrapper guaranteeing child worker threads are ALWAYS cancelled and joined on scope exit,
// preventing any dangling references or leaked threads on early return or exceptions.
class ScopedWorker {
public:
    ScopedWorker() = default;
    ScopedWorker(std::thread t, std::shared_ptr<std::atomic<bool>> cancel)
        : t_(std::move(t)), cancel_(std::move(cancel)) {}
    ScopedWorker(const ScopedWorker&) = delete;
    ScopedWorker& operator=(const ScopedWorker&) = delete;
    ScopedWorker(ScopedWorker&&) noexcept = default;
    ScopedWorker& operator=(ScopedWorker&&) noexcept = default;

    ~ScopedWorker() { stopAndJoin(); }

    void cancel() {
        if (cancel_) cancel_->store(true, std::memory_order_release);
    }

    void stopAndJoin() {
        cancel();
        if (t_.joinable()) t_.join();
    }

private:
    std::thread t_;
    std::shared_ptr<std::atomic<bool>> cancel_;
};

double measureEquivalentContentLength(const std::string& s) {
    double weight = 0.0;
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        if (isCjkIdeographCp(cp)) weight += 3.5;
        else if (isKanaCp(cp) || isHangulCp(cp)) weight += 2.2;
        else if (isUnspacedBrahmicCp(cp)) {
            if (!isUnspacedBrahmicCombiningCp(cp)) weight += 1.8;
        } else if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) weight += 1.0;
    }
    return weight;
}

std::string buildCompactContextMeaningFromTrans(const LeanTranslateResult& transRes,
                                                const HighlightedText& trans,
                                                const std::vector<SenseCandidate>& senses,
                                                const HoverDecisionResult& dec) {
    if (!transRes.contextMeaning.empty()) {
        return transRes.contextMeaning;
    }
    if (dec.ok && dec.chosenSenseIndex >= 0 &&
        static_cast<size_t>(dec.chosenSenseIndex) < senses.size() &&
        dec.senseConfidence >= kMinDisplaySenseConf) {
        return formatChosenSenseMeaning(senses[static_cast<size_t>(dec.chosenSenseIndex)]);
    }
    if (!transRes.highlightInTranslation.empty()) {
        return transRes.highlightInTranslation;
    }
    if (!trans.highlights.empty()) {
        const auto& sp = trans.highlights.front();
        if (sp.start + sp.length <= trans.text.size()) {
            std::string hl = trimAscii(trans.text.substr(sp.start, sp.length));
            if (!hl.empty()) return hl;
        }
    }
    return {};
}

SmartPipelineOps makeDefaultOps() {
    SmartPipelineOps ops;
    ops.runDecision = runHoverDecision;
    ops.runLeanTranslate = [](const std::string& ep, const std::string& md, const std::string& key,
                              const std::string& tgt, const std::string& w, const std::string& sent,
                              const ScreenContext* sctx, int timeoutMs, const std::atomic<bool>* cancel) {
        return runLeanHoverSentenceTranslate(ep, md, key, tgt, w, sent, sctx, timeoutMs, cancel, nullptr);
    };
    ops.runLeanTranslateStream = [](const std::string& ep, const std::string& md, const std::string& key,
                                    const std::string& tgt, const std::string& w, const std::string& sent,
                                    const ScreenContext* sctx, int timeoutMs, const std::atomic<bool>* cancel,
                                    const LeanStreamProgressFn& onProg) {
        return runLeanHoverSentenceTranslate(ep, md, key, tgt, w, sent, sctx, timeoutMs, cancel, onProg);
    };
    ops.runFullExplain = [](const AppConfig& c, const OcrHit& h, const std::vector<uint8_t>& jpg,
                            const std::atomic<bool>* cancel, const ScreenContext* sctx, const DictEntry* dict) {
        return AiClient::explainAndTranslate(c, h, jpg, cancel, sctx, dict, /*deferAlignments=*/true);
    };
    return ops;
}

bool hasProsePunctuation(const std::string& s, size_t wordCount, int unspacedCps) {
    static constexpr const char* kWideEnd[] = {
        "\xE3\x80\x82", "\xEF\xBC\x9F", "\xEF\xBC\x81", "\xE2\x80\xA6", "\xD8\x9F"
    };
    for (const char* p : kWideEnd) {
        if (s.find(p) != std::string::npos) return true;
    }
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '?' || c == '!') return true;
        if (c == '.') {
            const bool prevDigit = (i > 0 && s[i - 1] >= '0' && s[i - 1] <= '9');
            const bool nextDigit = (i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9');
            if (prevDigit && nextDigit) continue;
            if (i + 1 == s.size()) return true;
            char nx = s[i + 1];
            if (nx == ' ' || nx == '\n' || nx == '"' || nx == '\'' || nx == ')' || nx == ']') return true;
            if (i + 3 <= s.size() &&
                (s.compare(i + 1, 3, "\xE2\x80\x9D") == 0 || s.compare(i + 1, 3, "\xE2\x80\x99") == 0)) {
                return true;
            }
        }
    }
    if (wordCount >= 8 || unspacedCps >= 14) {
        if (s.find(',') != std::string::npos || s.find(';') != std::string::npos || s.find(':') != std::string::npos ||
            s.find("\xEF\xBC\x8C") != std::string::npos || s.find("\xEF\xBC\x9B") != std::string::npos ||
            s.find("\xEF\xBC\x9A") != std::string::npos || s.find("\xE3\x80\x81") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool isAllTitleCaseTokens(const std::string& s) {
    size_t casedWords = 0, upperWords = 0;
    bool inWord = false;
    for (size_t pos = 0; pos < s.size(); ) {
        const uint32_t cp = decodeUtf8Codepoint(s, pos);
        const bool isUnspaced = isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp) || isUnspacedBrahmicCp(cp);
        if (isUnicodeLetterCp(cp) && !isUnspaced) {
            if (!inWord) {
                inWord = true;
                ++casedWords;
                if (isUnicodeUpperCp(cp)) ++upperWords;
            }
        } else if (cp != '\'' && cp != '-' && cp != 0x2019 && !isUnicodeCombiningMarkCp(cp)) {
            inWord = false;
        }
    }
    return casedWords >= 3 && upperWords == casedWords;
}

HighlightedText buildCleanedSentenceHighlight(const std::string& rawSentMarked,
                                              const std::string& word,
                                              double fallbackRelPos) {
    std::string collapsed = trimAscii(rawSentMarked);
    for (char& ch : collapsed) if (ch == '\r' || ch == '\n') ch = ' ';
    collapsed = collapseSpacesUtf8(collapsed, false);
    if (collapsed.empty()) return {};
    HighlightedText hl = (collapsed.find("[[") != std::string::npos)
        ? parseHighlightMarkers(collapsed)
        : highlightWordInSentence(collapsed, word, fallbackRelPos);
    if (hl.highlights.empty() && !word.empty()) {
        hl = highlightWordInSentence(hl.text, word, fallbackRelPos);
    }
    return hl;
}

} // namespace

namespace ai_detail {

bool isConfidentInstalledScriptProse(const OcrHit& hit) {
    const ScriptCounts sentSc = countScriptsUtf8(hit.sentence);
    if (sentSc.kana >= 2 || sentSc.hangul >= 2) return true;
    const size_t wordCps = countUtf8Codepoints(hit.word);
    if (sentSc.cjk >= 10 && wordCps >= 2 &&
        hit.lineSubstantiveWords >= 4 &&
        hit.lineKnownWords * 5 >= hit.lineSubstantiveWords * 4) {
        return true;
    }
    if (sentSc.cjk == 0 && !hit.lineWords.empty()) {
        int groundedLatinWords = 0;
        for (const auto& lw : hit.lineWords) {
            std::string cl = cleanLookupToken(lw.text);
            if (countUtf8Codepoints(cl) >= 4 && !looksLikeMojibakeToken(lw.text)) ++groundedLatinWords;
        }
        return groundedLatinWords >= 3;
    }
    return false;
}

} // namespace ai_detail

bool shouldUseSmartCloudHoverPipeline(const AppConfig& cfg,
                                      const OcrHit& ocrHit,
                                      const DictEntry* initialDict,
                                      bool hasVisionImage) {
    if (cfg.ai.effectiveProvider() != AiProvider::CloudApi) return false;
    if (!cfg.ai.cloudFastPipeline) return false;
    if (hasVisionImage) return false;
    if (!ocrHit.found || ocrHit.word.empty()) return false;
    if (ocrHit.isProvisionalCjkChar || ocrHit.ocrContradictedByGlyphMatch) return false;
    if (!ocrHit.fromDirectText) {
        if (ocrHit.hasUninstalledRequestedScript && !isConfidentInstalledScriptProse(ocrHit)) return false;
        if (looksLikeMojibakeToken(ocrHit.word) || looksLikeMojibakeToken(ocrHit.rawToken) ||
            isDigitCorruptedOcrToken(ocrHit.rawToken, ocrHit.word)) return false;
        if (ocrHit.lineSubstantiveWords >= 3 && ocrHit.lineKnownWords * 5 < ocrHit.lineSubstantiveWords * 3) {
            return false;
        }
    }
    if (!hasCleanFastPathSentence(ocrHit)) return false;
    if (!initialDict || !initialDict->found || isPureInflectionStubEntry(*initialDict)) return false;
    if (isMissingOrStubPhonetic(initialDict->phonetic, initialDict->headword)) return false;
    {
        const std::string& ctx = !ocrHit.paragraphContext.empty() ? ocrHit.paragraphContext : ocrHit.sentence;
        const ScriptCounts sc = countScriptsUtf8(ctx);
        if ((sc.kana > 0 || sc.hangul > 0) &&
            isChineseHeadwordDictSource(initialDict->source, initialDict->phonetic)) {
            return false;
        }
    }
    if (initialDict->senses.empty() && initialDict->enSenses.empty() && initialDict->dictBlocks.empty()) {
        return false;
    }

    return !trimAscii(cfg.ai.cloudDecisionModel).empty() || !trimAscii(cfg.ai.effectiveTranslateModel()).empty();
}

bool shouldGateOutDecisionTrack(const OcrHit& ocrHit,
                                const std::string& targetLanguage,
                                bool alreadySameLangLocal) {
    (void)targetLanguage;
    if (alreadySameLangLocal) return false;
    if (!ocrHit.hasSentenceContext || ocrHit.sentence.empty()) return false;

    const std::string s = trimAscii(ocrHit.sentence);
    if (s.empty()) return false;

    static constexpr const char* kUiSeparators[] = {
        " | ", " > ", " / ", " :: ", " \xE2\x80\xA2 ", " \xC2\xB7 ", " \xE2\x80\xB9 ", " \xE2\x80\xBA ", " \xC2\xBB "
    };
    if (s.find('\t') != std::string::npos) return false;
    for (const char* sep : kUiSeparators) {
        if (s.find(sep) != std::string::npos) return false;
    }

    const ScriptCounts sc = countScriptsUtf8(s);
    if (sc.total() <= 0) return false;

    const size_t wordCount = countWordTokens(s);
    const int unspacedCps = sc.unspaced();
    if (unspacedCps < 10 && wordCount < 5) return false;
    if (!hasProsePunctuation(s, wordCount, unspacedCps)) return false;
    if (unspacedCps < 10 && isAllTitleCaseTokens(s)) return false;
    return true;
}

bool looksLikeIncompleteSentenceTranslation(const std::string& sourcePlain,
                                            const std::string& translationPlain,
                                            bool hasTranslationHighlight) {
    const std::string src = trimAscii(sourcePlain);
    const std::string tr = trimAscii(translationPlain);
    if (src.empty()) return false;
    if (tr.empty()) return true;

    const double srcEq = measureEquivalentContentLength(src);
    const size_t srcWords = countWordTokens(src);
    if (srcEq < 75.0 && srcWords < 12) return false;

    const double trEq = measureEquivalentContentLength(tr);
    const double ratio = (srcEq > 0.0) ? (trEq / srcEq) : 1.0;
    if (ratio < 0.25) return true;
    if (!hasTranslationHighlight && ratio < 0.36) return true;
    return false;
}

LeanTranslateResult runLeanHoverSentenceTranslate(
    const std::string& endpoint,
    const std::string& model,
    const std::string& apiKey,
    const std::string& targetLanguage,
    const std::string& word,
    const std::string& markedSentence,
    const ScreenContext* screenCtx,
    int timeoutMs,
    const std::atomic<bool>* cancelFlag,
    const LeanStreamProgressFn& onStreamProgress) {
    LeanTranslateResult out;
    if (trimAscii(endpoint).empty() || trimAscii(model).empty() || trimAscii(markedSentence).empty()) {
        out.error = "Lean translate request missing required fields";
        return out;
    }
    if (isCancelled(cancelFlag)) {
        out.error = "Cancelled";
        return out;
    }

    const std::string tgt = targetLanguage.empty() ? "Simplified Chinese" : targetLanguage;
    const bool useCompactHelium = isGeminiHeliumModel(model);
    const bool multiLineBlock = (markedSentence.find('\n') != std::string::npos);
    std::string sys = useCompactHelium
        ? ("Hover dictionary to " + tgt + ". Output ONLY single-line minified JSON (no markdown, omit empty keys): "
           "{\"m\":\"<concise " + tgt + " sense of [[word]] for this app/context, no POS>\","
           "\"s\":\"<ONLY the single complete sentence with [[word]]; strip ALL UI chrome, 'Translated from ...'/'Show original' banners, @handles, timestamps, counts, headings & other sentences; join wraps; fix OCR glitches (e.g. 10096->100%, Al->AI)" +
           std::string(multiLineBlock ? "; ALWAYS include s for sentences>" : "; omit ONLY if input is already one verbatim clean sentence>") +
           ",\"t\":\"<natural complete " + tgt + " translation wrapping ONLY [[word]]'s counterpart in [[...]]; omit if standalone UI button/menu/header or already " + tgt + ">\"}.\n"
           "For standalone UI labels/buttons/menus (not a real sentence), emit ONLY {\"m\":\"...\"}.")
        : ("You are a fast, precise multilingual hover dictionary & contextual translator. "
           "Output ONLY valid minified JSON with keys in exact order: "
           "{\"context_meaning\":\"...\",\"in_sentence\":true,\"sentence\":\"...\",\"translation\":\"...\",\"highlight_in_translation\":\"...\"}.\n"
           "Rules:\n"
           "1) context_meaning: concise 1-line " + tgt + " meaning of the [[...]] target word tailored specifically to THIS exact context/app "
           "(give the exact contextual sense first plus brief parenthetical nuance when helpful; never emit raw POS prefixes like 'a.').\n"
           "2) in_sentence: true ONLY if the [[...]] word genuinely sits inside a prose sentence, clause, spoken chat/comment utterance, or code/math statement; "
           "false if [[...]] is inside a standalone UI button, menu item, tab, author/user header, status/translation banner, or metadata bar.\n"
           "3) sentence: if in_sentence is false, set \"\". Otherwise isolate ONLY the single complete original-language sentence (or self-contained chat utterance) containing [[...]] from the OCR block: "
           "strip ALL surrounding UI chrome, translation/status banners (in any language, e.g. 'Translated from ...' / 'Show original'), author names, @handles, chat speaker nicknames, timestamps, engagement counts, bullet markers, OCR'd file-icon badges, and adjacent unrelated sentences; "
           "join wrapped lines cleanly into one line, silently repair obvious minor OCR character glitches in surrounding context (e.g. '10096'->'100%', 'Al'->'AI', 'vlbeta'->'v1beta') while keeping [[...]] around the hovered word.\n"
           "4) translation: if in_sentence is false OR `sentence` is already in " + tgt + ", set \"\". "
           "Otherwise write a natural, idiomatic, COMPLETE " + tgt + " translation of ONLY `sentence` (zero omissions, zero slash alternatives like A/B; preserve proper nouns, math symbols, and code identifiers), "
           "keeping [[...]] around ONLY the exact translated counterpart of the [[...]] target word.\n"
           "5) highlight_in_translation: exact verbatim substring inside [[...]] from translation (without brackets), or \"\" if translation is empty.");

    std::string userMsg;
    if (screenCtx && !screenCtx->windowTitle.empty()) {
        userMsg = "App: " + truncateUtf8Bytes(screenCtx->windowTitle, 80);
        if (!screenCtx->processName.empty()) userMsg += " (" + screenCtx->processName + ")";
        userMsg += "\n";
    }
    if (!word.empty()) {
        userMsg += "Target word: " + word + "\n";
    }
    userMsg += (markedSentence.find('\n') != std::string::npos)
        ? "OCR text block around cursor (with screen line breaks):\n" + markedSentence
        : "OCR excerpt around cursor:\n" + markedSentence;

    const std::string plainInputSrc = trimAscii(parseHighlightMarkers(markedSentence).text);

    ChatCallRequest req;
    req.endpoint = endpoint;
    req.model = model;
    req.apiKey = apiKey;
    req.systemPrompt = std::move(sys);
    req.userText = std::move(userMsg);
    const int baseBudgetMs = std::max(3000, timeoutMs);
    req.maxTokens = 2048;
    req.timeoutMs = baseBudgetMs;
    req.cancelFlag = cancelFlag;
    req.schema = AiJsonSchemaKind::FastHoverTranslate;

    const uint64_t t0 = platform::monotonicMs();
    auto prepareRetryBudget = [&]() -> bool {
        if (isCancelled(cancelFlag)) return false;
        const int remMs = baseBudgetMs - static_cast<int>(out.elapsedMs);
        if (remMs < 2500) return false;
        req.maxTokens = 4096;
        req.timeoutMs = remMs;
        return true;
    };
    for (int tryIdx = 0; tryIdx < 2; ++tryIdx) {
        std::string acc;
        bool emittedFirst = false;
        bool emittedSentence = false;
        size_t lastEmittedTrBytes = 0;
        uint64_t lastEmitMs = 0;
        ChatCallResponse cr = (tryIdx == 0)
            ? executeChatCompletionStream(req, [&](const std::string& delta) {
                  acc += delta;
                  if (!onStreamProgress || acc.size() < 24) return;
                  const uint64_t nowMs = platform::monotonicMs();
                  if (emittedFirst && emittedSentence && (nowMs - lastEmitMs) < 45) return;
                  FastTranslateStreamState st;
                  if (tryExtractStreamingFastTranslateProgress(acc, word, st)) {
                      const bool newlyGotSentence = !emittedSentence &&
                          (!st.cleanedSentence.text.empty() || (st.hasInSentence && !st.inSentence));
                      if (!emittedFirst || newlyGotSentence || st.partialTranslation.text.size() > lastEmittedTrBytes) {
                          emittedFirst = true;
                          if (newlyGotSentence) emittedSentence = true;
                          lastEmitMs = nowMs;
                          lastEmittedTrBytes = st.partialTranslation.text.size();
                          LeanStreamProgress prog;
                          prog.contextMeaning = std::move(st.contextMeaning);
                          prog.hasInSentence = st.hasInSentence;
                          prog.inSentence = st.inSentence;
                          prog.cleanedSentence = std::move(st.cleanedSentence);
                          prog.partialTranslation = std::move(st.partialTranslation);
                          onStreamProgress(prog);
                      }
                  }
              })
            : executeChatCompletion(req);
        out.elapsedMs = static_cast<double>(platform::monotonicMs() - t0);
        out.usageSummary = std::move(cr.usageSummary);
        out.truncated = cr.truncated;
        if (!cr.ok) {
            out.error = std::move(cr.error);
            return out;
        }

        if (cr.truncated) {
            if (tryIdx == 0 && prepareRetryBudget()) {
                logInfo("Smart pipeline Track B truncated (" +
                        (cr.finishReason.empty() ? "MAX_TOKENS" : cr.finishReason) +
                        (out.usageSummary.empty() ? "" : (", " + out.usageSummary)) +
                        "); retrying once with larger token budget");
                continue;
            }
            out.error = "Translation truncated before completion (" +
                        (cr.finishReason.empty() ? "MAX_TOKENS" : cr.finishReason) + ")";
            return out;
        }

        std::string ctxMean, sentMarked, transMarked, hlTrans;
        bool hasInSent = false, inSent = true;
        JsonValue obj;
        bool wasSalvaged = false;
        if (parseLlmJsonObject(cr.assistantText, obj, nullptr, &wasSalvaged) && obj.isObject() &&
            (obj.has("translation") || obj.has("context_meaning") || obj.has("m") || obj.has("t"))) {
            if (wasSalvaged) {
                if (tryIdx == 0 && prepareRetryBudget()) {
                    continue;
                }
                out.truncated = true;
                out.error = "Fast translate JSON truncated before closing";
                return out;
            }
            const bool isCompact = !obj.has("context_meaning") && !obj.has("translation") && (obj.has("m") || obj.has("t"));
            ctxMean = trimAscii((isCompact ? obj.get("m") : obj.get("context_meaning")).asString());
            sentMarked = (isCompact ? obj.get("s") : obj.get("sentence")).isString()
                ? trimAscii((isCompact ? obj.get("s") : obj.get("sentence")).asString()) : std::string{};
            transMarked = (isCompact ? obj.get("t") : obj.get("translation")).isString()
                ? trimAscii((isCompact ? obj.get("t") : obj.get("translation")).asString()) : std::string{};
            hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
            if (obj.has("in_sentence") && obj.get("in_sentence").isBool()) {
                hasInSent = true;
                inSent = obj.get("in_sentence").asBool(true);
            } else if (isCompact) {
                hasInSent = true;
                inSent = !sentMarked.empty() || !transMarked.empty();
            }
            if (hlTrans.empty() && !transMarked.empty()) {
                const HighlightedText trHl = parseHighlightMarkers(transMarked);
                if (!trHl.highlights.empty()) {
                    const auto& sp = trHl.highlights.front();
                    if (sp.start + sp.length <= trHl.text.size()) {
                        hlTrans = trimAscii(trHl.text.substr(sp.start, sp.length));
                    }
                }
            }
        } else {
            // Graceful plain-text fallback for third-party proxies that ignore responseSchema
            std::string cleaned = trimAscii(stripThinkBlocks(cr.assistantText));
            if (cleaned.size() >= 2 && cleaned.front() == '"' && cleaned.back() == '"') {
                cleaned = trimAscii(cleaned.substr(1, cleaned.size() - 2));
            }
            if (size_t nl = cleaned.find('\n'); nl != std::string::npos) {
                std::string firstLine = trimAscii(cleaned.substr(0, nl));
                if (!firstLine.empty()) cleaned = std::move(firstLine);
            }
            transMarked = std::move(cleaned);
        }

        const std::string plainCleanedSent = !sentMarked.empty()
            ? trimAscii(parseHighlightMarkers(sentMarked).text) : std::string{};
        if (hasInSent && (!inSent || (!sentMarked.empty() && isBareSingleWordEcho(plainCleanedSent, word)))) {
            if (ctxMean.empty()) {
                out.error = "Empty context_meaning for standalone UI word";
                return out;
            }
            out.ok = true;
            out.hasInSentence = true;
            out.inSentence = false;
            out.contextMeaning = std::move(ctxMean);
            return out;
        }

        const std::string& effectiveSrcPlain = !plainCleanedSent.empty() ? plainCleanedSent : plainInputSrc;
        if (transMarked.empty()) {
            if (!ctxMean.empty() && !plainCleanedSent.empty() &&
                sentenceMatchesTargetLanguage(plainCleanedSent, tgt)) {
                out.ok = true;
                out.hasInSentence = hasInSent;
                out.inSentence = true;
                out.contextMeaning = std::move(ctxMean);
                out.sentenceMarked = std::move(sentMarked);
                return out;
            }
            out.error = "Empty translation from lean translator";
            return out;
        }
        HighlightedText parsedCheck = parseHighlightMarkers(transMarked);
        const bool hasHl = !parsedCheck.highlights.empty() || !hlTrans.empty();
        const bool hasSourceLeak = translationHasUntranslatedSourceLeak(effectiveSrcPlain, parsedCheck.text, tgt);
        if (hasSourceLeak || looksLikeIncompleteSentenceTranslation(effectiveSrcPlain, parsedCheck.text, hasHl)) {
            if (tryIdx == 0 && prepareRetryBudget()) {
                logInfo(std::string("Smart pipeline Track B output ") +
                        (hasSourceLeak ? "leaked untranslated source script" : "looked incomplete") +
                        "; retrying once");
                continue;
            }
            out.truncated = !hasSourceLeak;
            out.error = hasSourceLeak
                ? "Translation leaked untranslated source-language script/clauses"
                : "Translation appears incomplete relative to source sentence";
            return out;
        }

        out.ok = true;
        out.hasInSentence = hasInSent;
        out.inSentence = true;
        out.contextMeaning = std::move(ctxMean);
        out.sentenceMarked = std::move(sentMarked);
        out.translationMarked = std::move(transMarked);
        out.highlightInTranslation = std::move(hlTrans);
        return out;
    }
    return out;
}

SmartHoverOutcome runSmartCloudHoverPipeline(
    const AppConfig& cfg,
    const OcrHit& ocrHit,
    const std::vector<uint8_t>& markedRoiJpeg,
    const ScreenContext* screenCtx,
    const DictEntry* initialDict,
    const std::atomic<bool>* cancelFlag,
    const std::function<void(AiExplainResult)>& onPartialResult,
    const SmartPipelineOps* opsOverride) {

    SmartPipelineOps ops = makeDefaultOps();
    if (opsOverride) {
        if (opsOverride->runDecision) ops.runDecision = opsOverride->runDecision;
        if (opsOverride->runLeanTranslate || opsOverride->runLeanTranslateStream) {
            ops.runLeanTranslate = opsOverride->runLeanTranslate;
            ops.runLeanTranslateStream = opsOverride->runLeanTranslateStream;
        }
        if (opsOverride->runFullExplain) ops.runFullExplain = opsOverride->runFullExplain;
        if (opsOverride->encodeFallbackVisionJpeg) ops.encodeFallbackVisionJpeg = opsOverride->encodeFallbackVisionJpeg;
    }
    SmartHoverOutcome outcome;
    const uint64_t tStart = platform::monotonicMs();

    const int pipelineBudgetMs = std::max(3000, cfg.ai.timeoutMs);

    auto runFullFallback = [&](const char* reason, const AiExplainResult* partialBackup,
                               const std::string& priorTrackError = {}) -> SmartHoverOutcome {
        if (isCancelled(cancelFlag)) {
            outcome.result.errorMessage = "Cancelled";
            return outcome;
        }
        const int elapsedMs = static_cast<int>(platform::monotonicMs() - tStart);
        const int remMs = pipelineBudgetMs - elapsedMs;
        if (!priorTrackError.empty() && (isFatalSameEndpointError(priorTrackError) || remMs < 2500)) {
            if (partialBackup && partialBackup->ok) {
                logWarn("Skipping doomed/expired full fallback (" + priorTrackError + "); keeping fast-track sense result");
                outcome.result = *partialBackup;
                outcome.result.isPartial = false;
                outcome.usedFastPipeline = true;
            } else {
                outcome.result.ok = false;
                outcome.result.errorMessage = priorTrackError;
                outcome.result.elapsedMs = static_cast<double>(elapsedMs);
            }
            return outcome;
        }
        const std::vector<uint8_t> lazyJpeg =
            (markedRoiJpeg.empty() && ops.encodeFallbackVisionJpeg) ? ops.encodeFallbackVisionJpeg() : std::vector<uint8_t>{};
        const std::vector<uint8_t>& fbJpeg = !markedRoiJpeg.empty() ? markedRoiJpeg : lazyJpeg;
        logInfo(std::string("Smart cloud pipeline -> full single-pass fallback") +
                (!fbJpeg.empty() ? " [vision] (" : " (") + reason + ")");
        outcome.usedFallbackFullPass = true;
        outcome.usedFastPipeline = false;
        outcome.needsPhase2Align = false;
        AppConfig fbCfg = cfg;
        fbCfg.ai.timeoutMs = std::max(2500, remMs);
        AiExplainResult fullRes = ops.runFullExplain(fbCfg, ocrHit, fbJpeg, cancelFlag, screenCtx, initialDict);
        if (fullRes.ok) {
            outcome.result = std::move(fullRes);
            outcome.needsPhase2Align = !outcome.result.hasLlmAlignments &&
                                       !outcome.result.sentence.text.empty() &&
                                       !outcome.result.translation.text.empty();
        } else if (partialBackup && partialBackup->ok) {
            // Preserve valid sense result if full fallback failed transiently
            logWarn("Full fallback failed (" + fullRes.errorMessage + "); keeping fast-track sense result");
            outcome.result = *partialBackup;
            outcome.result.isPartial = false;
            outcome.usedFastPipeline = true;
        } else {
            outcome.result = std::move(fullRes);
        }
        return outcome;
    };

    if (!shouldUseSmartCloudHoverPipeline(cfg, ocrHit, initialDict, !markedRoiJpeg.empty())) {
        outcome.result = ops.runFullExplain(cfg, ocrHit, markedRoiJpeg, cancelFlag, screenCtx, initialDict);
        outcome.usedFallbackFullPass = true;
        outcome.needsPhase2Align = outcome.result.ok && !outcome.result.hasLlmAlignments &&
                                   !outcome.result.sentence.text.empty() &&
                                   !outcome.result.translation.text.empty();
        return outcome;
    }

    const std::string targetLang = cfg.targetLanguage.empty() ? "Simplified Chinese" : cfg.targetLanguage;
    const std::string endpoint = cfg.ai.cloudEndpoint;
    const std::string apiKey = cfg.ai.cloudApiKey;
    const std::string decisionModel = trimAscii(cfg.ai.cloudDecisionModel);
    const std::string translateModel = cfg.ai.effectiveTranslateModel();

    std::vector<SenseCandidate> senses = extractSenseCandidatesFromDict(*initialDict, targetLang, 10);
    if (senses.empty()) {
        return runFullFallback("no extractable offline senses", nullptr);
    }

    const bool alreadySameLangLocal = sentenceMatchesTargetLanguage(ocrHit.sentence, targetLang) &&
        !(ocrHit.fromDirectText && ocrHit.spatialLinesContext.find('\n') != std::string::npos);
    const bool launchTrackB = !alreadySameLangLocal && !translateModel.empty();
    outcome.gatedOutDecision = !decisionModel.empty() && launchTrackB &&
                               shouldGateOutDecisionTrack(ocrHit, targetLang, alreadySameLangLocal);
    const bool launchTrackA = !decisionModel.empty() && !outcome.gatedOutDecision;

    if (!launchTrackA && !launchTrackB) {
        return runFullFallback("no eligible fast tracks", nullptr);
    }

    const double ocrRelPos = computeOcrWordRelPos(ocrHit);
    const HighlightedText fallbackSrcHl = highlightWordInSentence(ocrHit.sentence, ocrHit.word, ocrRelPos);
    const std::string markedSrc = buildMarkedOcrExcerptBlock(ocrHit, ocrRelPos);

    // Shared synchronization block owned via shared_ptr so threads remain memory-safe across scope exit.
    struct SharedSync {
        std::mutex mu;
        std::condition_variable cv;
        bool trackADone = false;
        bool trackBDone = false;
        uint64_t trackBStreamSeq = 0;
        LeanStreamProgress trackBStreamProg;
        HoverDecisionResult decRes;
        LeanTranslateResult transRes;
    };
    auto sync = std::make_shared<SharedSync>();
    auto cancelA = std::make_shared<std::atomic<bool>>(false);
    auto cancelB = std::make_shared<std::atomic<bool>>(false);

    if (!launchTrackA) sync->trackADone = true;
    if (!launchTrackB) sync->trackBDone = true;

    ScopedWorker workerA;
    if (launchTrackA) {
        HoverDecisionInput din;
        din.word = ocrHit.word;
        din.sentence = ocrHit.sentence;
        din.targetLanguage = targetLang;
        din.hasSentenceContext = true;
        din.nearbyUiTexts = ocrHit.nearbyUiTexts;
        din.senses = senses;

        auto screenCopy = screenCtx ? std::make_shared<ScreenContext>(*screenCtx) : nullptr;
        auto fnDecision = ops.runDecision;
        int timeoutMs = cfg.ai.timeoutMs;

        std::thread tA([sync, cancelA, fnDecision, endpoint, decisionModel, apiKey,
                        din = std::move(din), screenCopy, timeoutMs]() mutable {
            din.screenCtx = screenCopy.get();
            HoverDecisionResult r = fnDecision(endpoint, decisionModel, apiKey, din, timeoutMs, cancelA.get());
            {
                std::lock_guard<std::mutex> lk(sync->mu);
                sync->decRes = std::move(r);
                sync->trackADone = true;
            }
            sync->cv.notify_one();
        });
        workerA = ScopedWorker(std::move(tA), cancelA);
    }

    ScopedWorker workerB;
    if (launchTrackB) {
        auto screenCopy = screenCtx ? std::make_shared<ScreenContext>(*screenCtx) : nullptr;
        auto fnTranslate = ops.runLeanTranslate;
        auto fnTranslateStream = ops.runLeanTranslateStream;
        int timeoutMs = cfg.ai.timeoutMs;
        std::string wordCopy = ocrHit.word;

        std::thread tB([sync, cancelB, fnTranslate, fnTranslateStream, endpoint, translateModel, apiKey,
                        targetLang, wordCopy, markedSrc, screenCopy, timeoutMs]() {
            LeanTranslateResult r;
            if (fnTranslateStream) {
                r = fnTranslateStream(
                    endpoint, translateModel, apiKey, targetLang, wordCopy, markedSrc,
                    screenCopy.get(), timeoutMs, cancelB.get(),
                    [sync](const LeanStreamProgress& prog) {
                        {
                            std::lock_guard<std::mutex> lk(sync->mu);
                            sync->trackBStreamProg = prog;
                            ++sync->trackBStreamSeq;
                        }
                        sync->cv.notify_one();
                    });
            } else {
                r = fnTranslate(endpoint, translateModel, apiKey, targetLang,
                                wordCopy, markedSrc, screenCopy.get(),
                                timeoutMs, cancelB.get());
            }
            {
                std::lock_guard<std::mutex> lk(sync->mu);
                sync->transRes = std::move(r);
                sync->trackBDone = true;
            }
            sync->cv.notify_one();
        });
        workerB = ScopedWorker(std::move(tB), cancelB);
    }

    // Single-owner coordinator loop: processes Track A & Track B completions strictly sequentially
    // on this worker thread, guaranteeing monotonic UI transitions and zero callback races.
    bool handledA = !launchTrackA;
    bool handledB = !launchTrackB;
    uint64_t handledBStreamSeq = 0;
    bool needFallback = false;
    std::string fallbackReason;
    bool finishedEarly = false;
    AiExplainResult partialSaved;
    AiExplainResult decBackup;

    HoverDecisionResult decSnap;
    LeanTranslateResult transSnap;
    LeanStreamProgress streamSnap;

    const double effStandaloneProb =
        (countWordTokens(ocrHit.sentence) >= 8 || ocrHit.sentence.size() >= 60)
            ? kLongProseStandaloneProb : kStandaloneSentenceProb;

    while (!finishedEarly && !needFallback && (!handledA || !handledB)) {
        if (isCancelled(cancelFlag)) {
            workerA.cancel();
            workerB.cancel();
            outcome.result.errorMessage = "Cancelled";
            return outcome;
        }

        bool aReadyNow = false;
        bool bReadyNow = false;
        bool bStreamNow = false;
        {
            std::unique_lock<std::mutex> lk(sync->mu);
            sync->cv.wait_for(lk, std::chrono::milliseconds(25), [&]() {
                return (sync->trackADone && !handledA) ||
                       (sync->trackBDone && !handledB) ||
                       (handledA && sync->trackBStreamSeq > handledBStreamSeq) ||
                       isCancelled(cancelFlag);
            });
            if (isCancelled(cancelFlag)) {
                workerA.cancel();
                workerB.cancel();
                outcome.result.errorMessage = "Cancelled";
                return outcome;
            }
            if (sync->trackADone && !handledA) {
                decSnap = sync->decRes;
                handledA = true;
                aReadyNow = true;
            }
            if (sync->trackBDone && !handledB) {
                transSnap = sync->transRes;
                handledB = true;
                bReadyNow = true;
            }
            if (handledA && !bReadyNow && sync->trackBStreamSeq > handledBStreamSeq) {
                streamSnap = sync->trackBStreamProg;
                handledBStreamSeq = sync->trackBStreamSeq;
                bStreamNow = true;
            }
        }

        // ---- Process Track A (Decision API: UI-chrome guard, same-language sense, & silent fallback backup) ----
        if (aReadyNow) {
            if (!decSnap.ok) {
                if (decSnap.error != "Cancelled") {
                    logWarn("Smart pipeline Track A (decision) failed in " +
                            std::to_string(static_cast<int>(decSnap.elapsedMs)) + "ms (" + decSnap.error + ")");
                }
                if (!launchTrackB) {
                    needFallback = true;
                    fallbackReason = "decision track failed with no translate track";
                }
            } else {
                const bool validSense = (decSnap.chosenSenseIndex >= 0 &&
                                         static_cast<size_t>(decSnap.chosenSenseIndex) < senses.size());
                logInfo("Smart pipeline Track A OK in " + std::to_string(static_cast<int>(decSnap.elapsedMs)) +
                        "ms (sense=" + (validSense ? std::to_string(decSnap.chosenSenseIndex) : "none") +
                        " conf=" + std::to_string(static_cast<int>(decSnap.senseConfidence * 100.0)) + "%" +
                        (decSnap.hasInSentence ? (" inSent=" + std::to_string(static_cast<int>(decSnap.inSentenceProb * 100.0)) + "%") : "") +
                        (decSnap.inputTokens > 0 ? (" in=" + std::to_string(decSnap.inputTokens)) : "") + ")");

                // Case 1: Decision detected OCR glued non-sentence UI fragments into a fake sentence
                if (decSnap.hasInSentence && decSnap.inSentenceProb < effStandaloneProb) {
                    workerB.cancel();
                    if (validSense && decSnap.senseConfidence >= kMinStandaloneSenseConf) {
                        outcome.usedFastPipeline = true;
                        outcome.needsPhase2Align = false;
                        outcome.result.ok = true;
                        outcome.result.word = ocrHit.word;
            outcome.result.sourceLang = inferContextualSourceLanguage(
                ocrHit.word, ocrHit.sentence, initialDict ? initialDict->phonetic : std::string{}, cfg.sourceLanguages);
                        outcome.result.contextMeaning =
                            formatChosenSenseMeaning(senses[static_cast<size_t>(decSnap.chosenSenseIndex)]);
                        outcome.result.matchedSenseIdx = decSnap.chosenSenseIndex;
                        outcome.result.providerLabel = shortProviderTag(endpoint, decisionModel);
                        outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
                        finishedEarly = true;
                    } else {
                        needFallback = true;
                        fallbackReason = "standalone UI sense low confidence";
                    }
                }
                // Case 2: Sentence already in target language -> no translation needed!
                else if (alreadySameLangLocal ||
                         (decSnap.hasAlreadyTargetLang && decSnap.alreadyTargetProb >= kAlreadyTargetLangProb)) {
                    workerB.cancel();
                    if (validSense && decSnap.senseConfidence >= kMinPartialSenseConf) {
                        outcome.usedFastPipeline = true;
                        outcome.needsPhase2Align = false;
                        outcome.result.ok = true;
                        outcome.result.word = ocrHit.word;
                        outcome.result.contextMeaning =
                            formatChosenSenseMeaning(senses[static_cast<size_t>(decSnap.chosenSenseIndex)]);
                        outcome.result.sentence = fallbackSrcHl;
                        outcome.result.sourceLang = inferContextualSourceLanguage(
                            ocrHit.word, ocrHit.sentence, initialDict ? initialDict->phonetic : std::string{}, cfg.sourceLanguages);
                        outcome.result.providerLabel = shortProviderTag(endpoint, decisionModel);
                        outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
                        finishedEarly = true;
                    } else {
                        needFallback = true;
                        fallbackReason = "same-language sentence low sense confidence";
                    }
                }
                // Case 3: Foreign sentence while Track B is running -> do NOT flash redundant offline-dict
                // text in the AI section; keep high-confidence sense silently as transient-failure backup only.
                else if (launchTrackB && validSense && decSnap.senseConfidence >= kMinPartialSenseConf) {
                    decBackup.ok = true;
                    decBackup.word = ocrHit.word;
                    decBackup.contextMeaning =
                        formatChosenSenseMeaning(senses[static_cast<size_t>(decSnap.chosenSenseIndex)]);
                    decBackup.matchedSenseIdx = decSnap.chosenSenseIndex;
                    decBackup.providerLabel = shortProviderTag(endpoint, decisionModel);
                    decBackup.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
                }
                // Case 4: Same-language sentence with no Track B and low confidence -> escalate cleanly
                else if (!launchTrackB) {
                    needFallback = true;
                    fallbackReason = "no translate track and decision confidence insufficient";
                }
            }
        }

        // ---- Process Track B progressive streamed context_meaning + LLM-cleaned sentence + partial translation ----
        if (bStreamNow && !bReadyNow && !finishedEarly && !needFallback && !streamSnap.contextMeaning.empty()) {
            AiExplainResult partial;
            partial.ok = true;
            partial.isPartial = true;
            partial.word = ocrHit.word;
            partial.contextMeaning = streamSnap.contextMeaning;
            if (!(streamSnap.hasInSentence && !streamSnap.inSentence)) {
                if (!streamSnap.cleanedSentence.text.empty() &&
                    isSentenceGroundedToHoveredLine(ocrHit, streamSnap.cleanedSentence, ocrHit.word)) {
                    partial.sentence = streamSnap.cleanedSentence;
                    partial.translation = streamSnap.partialTranslation;
                } else if (streamSnap.cleanedSentence.text.empty() && !streamSnap.partialTranslation.text.empty()) {
                    partial.sentence = fallbackSrcHl;
                    partial.translation = streamSnap.partialTranslation;
                }
            }
            partial.providerLabel = shortProviderTag(endpoint, translateModel);
            partial.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
            partialSaved = partial;
            if (onPartialResult && !isCancelled(cancelFlag)) {
                onPartialResult(std::move(partial));
            }
        }

        // ---- Process Track B (Lean Streaming Contextual Meaning + Sentence Translation) ----
        if (bReadyNow && !finishedEarly && !needFallback) {
            if (!transSnap.ok) {
                if (transSnap.error != "Cancelled") {
                    logWarn("Smart pipeline Track B (lean translate) failed in " +
                            std::to_string(static_cast<int>(transSnap.elapsedMs)) + "ms (" + transSnap.error + ")");
                }
                workerA.cancel();
                needFallback = true;
                fallbackReason = "lean translate failed: " + transSnap.error;
            }
            // If Track B already produced rich context_meaning + complete translation, cancel Track A
            // immediately with ZERO extra wait! Only give Track A a tiny grace window when Track B
            // returned no context_meaning (e.g. plain-text fallback).
            if (transSnap.ok && !handledA) {
                const bool sentGrounded = transSnap.sentenceMarked.empty() ||
                    (transSnap.hasInSentence && !transSnap.inSentence) ||
                    isSentenceGroundedToHoveredLine(
                        ocrHit, buildCleanedSentenceHighlight(transSnap.sentenceMarked, ocrHit.word, ocrRelPos), ocrHit.word);
                if (!transSnap.contextMeaning.empty() && sentGrounded) {
                    workerA.cancel();
                    handledA = true;
                } else {
                    std::unique_lock<std::mutex> lk(sync->mu);
                    sync->cv.wait_for(lk, std::chrono::milliseconds(150), [&]() {
                        return sync->trackADone || isCancelled(cancelFlag);
                    });
                    if (sync->trackADone && !handledA) {
                        decSnap = sync->decRes;
                        handledA = true;
                    } else {
                        workerA.cancel();
                        handledA = true;
                    }
                }
            }
        }
    }

    // Ensure all child threads are stopped and joined before fallback or returning.
    workerA.stopAndJoin();
    workerB.stopAndJoin();

    if (isCancelled(cancelFlag)) {
        outcome.result.errorMessage = "Cancelled";
        return outcome;
    }
    if (finishedEarly) {
        return outcome;
    }
    const AiExplainResult* fallbackBackup =
        partialSaved.ok ? &partialSaved : (decBackup.ok ? &decBackup : nullptr);
    if (needFallback) {
        return runFullFallback(fallbackReason.c_str(),
                               fallbackBackup,
                               (launchTrackB && !transSnap.ok) ? transSnap.error : std::string{});
    }

    // Assemble final result from Track B (+ Track A sense fallback if needed)
    if (launchTrackB && transSnap.ok) {
        if (transSnap.hasInSentence && !transSnap.inSentence) {
            outcome.usedFastPipeline = true;
            outcome.needsPhase2Align = false;
            outcome.result.ok = true;
            outcome.result.isPartial = false;
            outcome.result.word = ocrHit.word;
            outcome.result.sourceLang = inferContextualSourceLanguage(
                ocrHit.word, ocrHit.sentence, initialDict ? initialDict->phonetic : std::string{}, cfg.sourceLanguages);
            outcome.result.contextMeaning = !transSnap.contextMeaning.empty()
                ? std::move(transSnap.contextMeaning)
                : buildCompactContextMeaningFromTrans(transSnap, {}, senses, decSnap);
            outcome.result.providerLabel = shortProviderTag(endpoint, translateModel);
            outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
            logInfo("Smart pipeline OK [standalone] in " + std::to_string(static_cast<int>(outcome.result.elapsedMs)) +
                    "ms (" + outcome.result.providerLabel +
                    (outcome.gatedOutDecision ? ", decision=gated" : "") +
                    (transSnap.usageSummary.empty() ? "" : (", " + transSnap.usageSummary)) + ")");
            return outcome;
        }

        HighlightedText finalSrcHl = !transSnap.sentenceMarked.empty()
            ? buildCleanedSentenceHighlight(transSnap.sentenceMarked, ocrHit.word, ocrRelPos)
            : fallbackSrcHl;
        if (finalSrcHl.text.empty()) finalSrcHl = fallbackSrcHl;
        if (!transSnap.sentenceMarked.empty() &&
            !isSentenceGroundedToHoveredLine(ocrHit, finalSrcHl, ocrHit.word)) {
            return runFullFallback("lean translate sentence drifted off hovered line", fallbackBackup);
        }

        HighlightedText trHl = !transSnap.translationMarked.empty()
            ? parseHighlightMarkers(transSnap.translationMarked)
            : HighlightedText{};
        std::string ctxMean = buildCompactContextMeaningFromTrans(transSnap, trHl, senses, decSnap);
        if (!trHl.text.empty()) {
            const double srcRelPos = computeHighlightRelPos(finalSrcHl, ocrRelPos);
            reconcileTranslationHighlight(trHl, transSnap.highlightInTranslation, ctxMean, ocrHit.word, srcRelPos);
        }

        outcome.usedFastPipeline = true;
        outcome.needsPhase2Align = !finalSrcHl.text.empty() && !trHl.text.empty();
        outcome.result.ok = true;
        outcome.result.isPartial = false;
        outcome.result.word = ocrHit.word;
        outcome.result.sourceLang = inferContextualSourceLanguage(
            ocrHit.word, finalSrcHl.text, initialDict ? initialDict->phonetic : std::string{}, cfg.sourceLanguages);
        outcome.result.contextMeaning = std::move(ctxMean);
        if (decSnap.ok && decSnap.chosenSenseIndex >= 0 && decSnap.senseConfidence >= kMinDisplaySenseConf) {
            outcome.result.matchedSenseIdx = decSnap.chosenSenseIndex;
        }
        outcome.result.sentence = std::move(finalSrcHl);
        outcome.result.translation = std::move(trHl);
        outcome.result.providerLabel = shortProviderTag(endpoint, translateModel);
        outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);

        logInfo("Smart pipeline OK in " + std::to_string(static_cast<int>(outcome.result.elapsedMs)) +
                "ms (" + outcome.result.providerLabel +
                (outcome.gatedOutDecision ? ", decision=gated" : "") +
                (transSnap.usageSummary.empty() ? "" : (", " + transSnap.usageSummary)) + ")");
        return outcome;
    }

    return runFullFallback("no fast result produced", fallbackBackup);
}

} // namespace hoverdict
