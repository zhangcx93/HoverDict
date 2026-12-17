#include "ai/ai_pipeline.h"
#include "ai/ai_client.h"
#include "ai/ai_internal.h"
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

// Conservative check: reject obviously noisy multi-line social/chrome excerpts so those
// still use the full sentence-cleanup prompt rather than translating attached UI chrome.
bool hasCleanFastPathSentence(const OcrHit& hit) {
    if (!hit.hasSentenceContext || hit.sentence.empty()) return false;
    if (looksLikeGarbledOcrText(hit.sentence)) return false;
    if (hasSuspiciousOcrSentenceBoundary(hit)) return false;
    if (hit.sentence.size() > 340) return false;
    if (hit.sentence.find('\n') != std::string::npos) return false;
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
        else if (isUnicodeLetterCp(cp) || (cp >= '0' && cp <= '9')) weight += 1.0;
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
    ops.runFullExplain = [](const AppConfig& c, const OcrHit& h, const std::vector<uint8_t>& jpg,
                            const std::atomic<bool>* cancel, const ScreenContext* sctx, const DictEntry* dict) {
        return AiClient::explainAndTranslate(c, h, jpg, cancel, sctx, dict, /*deferAlignments=*/true);
    };
    return ops;
}

} // namespace

bool shouldUseSmartCloudHoverPipeline(const AppConfig& cfg,
                                      const OcrHit& ocrHit,
                                      const DictEntry* initialDict,
                                      bool hasVisionImage) {
    if (cfg.ai.effectiveProvider() != AiProvider::CloudApi) return false;
    if (!cfg.ai.cloudFastPipeline) return false;
    if (hasVisionImage) return false;
    if (!ocrHit.found || ocrHit.word.empty()) return false;
    if (ocrHit.isProvisionalCjkChar || ocrHit.ocrContradictedByGlyphMatch) return false;
    if (looksLikeMojibakeToken(ocrHit.word)) return false;
    if (!hasCleanFastPathSentence(ocrHit)) return false;
    if (!initialDict || !initialDict->found || isPureInflectionStubEntry(*initialDict)) return false;
    if (isMissingOrStubPhonetic(initialDict->phonetic, initialDict->headword)) return false;
    if (initialDict->senses.empty() && initialDict->enSenses.empty() && initialDict->dictBlocks.empty()) {
        return false;
    }

    return !trimAscii(cfg.ai.cloudDecisionModel).empty() || !trimAscii(cfg.ai.effectiveTranslateModel()).empty();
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
    const std::function<void(const std::string&)>& onEarlyContextMeaning) {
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
    std::string sys =
        "You are a fast, precise hover dictionary & contextual translator. "
        "Output ONLY valid minified JSON with keys in exact order: "
        "{\"context_meaning\":\"...\",\"translation\":\"...\",\"highlight_in_translation\":\"...\"}.\n"
        "Rules:\n"
        "1) context_meaning: concise 1-line " + tgt + " meaning of the [[...]] target word tailored specifically to THIS exact sentence/domain "
        "(give the exact contextual sense first plus brief parenthetical nuance when helpful; never emit raw POS prefixes like 'a.' or a bare single word without nuance when context adds clarity).\n"
        "2) translation: natural, idiomatic, COMPLETE " + tgt + " translation of the ENTIRE sentence with ZERO omissions, ZERO untranslated common words, and ZERO slash alternatives like A/B "
        "(preserve proper nouns, math symbols, code identifiers, and technical acronyms; silently read past obvious minor OCR glitches such as 'Al'->'AI' or 'Ul'->'UI'). "
        "Keep [[...]] around ONLY the exact translated counterpart of the [[...]] target word (consistent with context_meaning; never highlight an adjacent modifier, verb, or noun even when word order changes).\n"
        "3) highlight_in_translation: exact verbatim substring inside [[...]] from translation (without brackets).";

    std::string userMsg;
    if (screenCtx && !screenCtx->windowTitle.empty()) {
        userMsg = "App: " + truncateUtf8Bytes(screenCtx->windowTitle, 80) + "\n";
    }
    if (!word.empty()) {
        userMsg += "Target word: " + word + "\n";
    }
    userMsg += "Sentence: " + markedSentence;

    const std::string plainSrc = trimAscii(parseHighlightMarkers(markedSentence).text);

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
        bool emittedEarly = false;
        ChatCallResponse cr = (tryIdx == 0)
            ? executeChatCompletionStream(req, [&](const std::string& delta) {
                  acc += delta;
                  if (onEarlyContextMeaning && !emittedEarly && acc.size() >= 24) {
                      std::string earlyCtx;
                      if (tryExtractPartialFastTranslateJson(acc, earlyCtx)) {
                          emittedEarly = true;
                          onEarlyContextMeaning(earlyCtx);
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

        std::string ctxMean, transMarked, hlTrans;
        JsonValue obj;
        bool wasSalvaged = false;
        if (parseLlmJsonObject(cr.assistantText, obj, nullptr, &wasSalvaged) && obj.isObject() &&
            obj.get("translation").isString()) {
            if (wasSalvaged) {
                if (tryIdx == 0 && prepareRetryBudget()) {
                    continue;
                }
                out.truncated = true;
                out.error = "Fast translate JSON truncated before closing";
                return out;
            }
            ctxMean = trimAscii(obj.get("context_meaning").asString());
            transMarked = trimAscii(obj.get("translation").asString());
            hlTrans = trimAscii(obj.get("highlight_in_translation").asString());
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

        if (transMarked.empty()) {
            out.error = "Empty translation from lean translator";
            return out;
        }
        HighlightedText parsedCheck = parseHighlightMarkers(transMarked);
        const bool hasHl = !parsedCheck.highlights.empty() || !hlTrans.empty();
        if (looksLikeIncompleteSentenceTranslation(plainSrc, parsedCheck.text, hasHl)) {
            if (tryIdx == 0 && prepareRetryBudget()) {
                logInfo("Smart pipeline Track B output looked incomplete; retrying once");
                continue;
            }
            out.truncated = true;
            out.error = "Translation appears incomplete relative to source sentence";
            return out;
        }

        out.ok = true;
        out.contextMeaning = std::move(ctxMean);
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

    const SmartPipelineOps ops = opsOverride ? *opsOverride : makeDefaultOps();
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
        logInfo(std::string("Smart cloud pipeline -> full single-pass fallback (") + reason + ")");
        outcome.usedFallbackFullPass = true;
        outcome.usedFastPipeline = false;
        outcome.needsPhase2Align = false;
        AppConfig fbCfg = cfg;
        fbCfg.ai.timeoutMs = std::max(2500, remMs);
        AiExplainResult fullRes = ops.runFullExplain(fbCfg, ocrHit, markedRoiJpeg, cancelFlag, screenCtx, initialDict);
        if (fullRes.ok) {
            outcome.result = std::move(fullRes);
            outcome.needsPhase2Align = outcome.result.alignments.empty() &&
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
        outcome.needsPhase2Align = outcome.result.ok && outcome.result.alignments.empty() &&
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

    const bool alreadySameLangLocal = sentenceMatchesTargetLanguage(ocrHit.sentence, targetLang);
    const bool launchTrackA = !decisionModel.empty();
    const bool launchTrackB = !alreadySameLangLocal && !translateModel.empty();

    if (!launchTrackA && !launchTrackB) {
        return runFullFallback("no eligible fast tracks", nullptr);
    }

    const double ocrRelPos = computeOcrWordRelPos(ocrHit);
    const std::string markedSrc = wrapWordWithBrackets(ocrHit.sentence, ocrHit.word, ocrRelPos);

    // Shared synchronization block owned via shared_ptr so threads remain memory-safe across scope exit.
    struct SharedSync {
        std::mutex mu;
        std::condition_variable cv;
        bool trackADone = false;
        bool trackBDone = false;
        bool trackBEarlyReady = false;
        std::string trackBEarlyCtx;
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
        const bool useNativeStream = (opsOverride == nullptr);
        int timeoutMs = cfg.ai.timeoutMs;
        std::string wordCopy = ocrHit.word;

        std::thread tB([sync, cancelB, fnTranslate, useNativeStream, endpoint, translateModel, apiKey,
                        targetLang, wordCopy, markedSrc, screenCopy, timeoutMs]() {
            LeanTranslateResult r;
            if (useNativeStream) {
                r = runLeanHoverSentenceTranslate(
                    endpoint, translateModel, apiKey, targetLang, wordCopy, markedSrc,
                    screenCopy.get(), timeoutMs, cancelB.get(),
                    [sync](const std::string& earlyCtx) {
                        {
                            std::lock_guard<std::mutex> lk(sync->mu);
                            sync->trackBEarlyCtx = earlyCtx;
                            sync->trackBEarlyReady = true;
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
    bool handledBEarly = !launchTrackB;
    bool emittedPartial = false;
    bool needFallback = false;
    std::string fallbackReason;
    bool finishedEarly = false;
    AiExplainResult partialSaved;

    HoverDecisionResult decSnap;
    LeanTranslateResult transSnap;
    std::string earlyCtxSnap;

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
        bool bEarlyNow = false;
        {
            std::unique_lock<std::mutex> lk(sync->mu);
            sync->cv.wait_for(lk, std::chrono::milliseconds(25), [&]() {
                return (sync->trackADone && !handledA) ||
                       (sync->trackBDone && !handledB) ||
                       (sync->trackBEarlyReady && !handledBEarly) ||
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
            if (sync->trackBEarlyReady && !handledBEarly) {
                earlyCtxSnap = sync->trackBEarlyCtx;
                handledBEarly = true;
                bEarlyNow = true;
            }
            if (sync->trackBDone && !handledB) {
                transSnap = sync->transRes;
                handledB = true;
                bReadyNow = true;
            }
        }

        // ---- Process Track B early streamed context_meaning (richer than raw offline dict!) ----
        if (bEarlyNow && !bReadyNow && !earlyCtxSnap.empty() && !emittedPartial) {
            emittedPartial = true;
            partialSaved.ok = true;
            partialSaved.isPartial = true;
            partialSaved.word = ocrHit.word;
            partialSaved.contextMeaning = earlyCtxSnap;
            partialSaved.providerLabel = shortProviderTag(endpoint, translateModel);
            partialSaved.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
            if (onPartialResult && !isCancelled(cancelFlag)) {
                onPartialResult(partialSaved);
            }
        }

        // ---- Process Track A (Decision API) ----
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
                        outcome.result.contextMeaning =
                            formatChosenSenseMeaning(senses[static_cast<size_t>(decSnap.chosenSenseIndex)]);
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
                        outcome.result.sentence = highlightWordInSentence(ocrHit.sentence, ocrHit.word, ocrRelPos);
                        outcome.result.providerLabel = shortProviderTag(endpoint, decisionModel);
                        outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
                        finishedEarly = true;
                    } else {
                        needFallback = true;
                        fallbackReason = "same-language sentence low sense confidence";
                    }
                }
                // Case 3: Word IS in a foreign sentence and Track B is still streaming -> emit instant partial sense!
                else if (launchTrackB && !handledB && !emittedPartial && validSense &&
                         decSnap.senseConfidence >= kMinPartialSenseConf) {
                    emittedPartial = true;
                    partialSaved.ok = true;
                    partialSaved.isPartial = true;
                    partialSaved.word = ocrHit.word;
                    partialSaved.contextMeaning =
                        formatChosenSenseMeaning(senses[static_cast<size_t>(decSnap.chosenSenseIndex)]);
                    partialSaved.providerLabel = shortProviderTag(endpoint, decisionModel);
                    partialSaved.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);
                    if (onPartialResult && !isCancelled(cancelFlag)) {
                        onPartialResult(partialSaved);
                    }
                }
                // Case 4: Same-language sentence with no Track B and low confidence -> escalate cleanly
                else if (!launchTrackB) {
                    needFallback = true;
                    fallbackReason = "no translate track and decision confidence insufficient";
                }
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
                if (!transSnap.contextMeaning.empty()) {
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
    if (needFallback) {
        return runFullFallback(fallbackReason.c_str(),
                               partialSaved.ok ? &partialSaved : nullptr,
                               (launchTrackB && !transSnap.ok) ? transSnap.error : std::string{});
    }

    // Assemble final result from Track B (+ Track A sense fallback if needed)
    if (launchTrackB && transSnap.ok) {
        HighlightedText srcHl = highlightWordInSentence(ocrHit.sentence, ocrHit.word, ocrRelPos);
        HighlightedText trHl = parseHighlightMarkers(transSnap.translationMarked);
        std::string ctxMean = buildCompactContextMeaningFromTrans(transSnap, trHl, senses, decSnap);
        const double srcRelPos = computeHighlightRelPos(srcHl, ocrRelPos);
        reconcileTranslationHighlight(trHl, transSnap.highlightInTranslation, ctxMean, ocrHit.word, srcRelPos);

        outcome.usedFastPipeline = true;
        outcome.needsPhase2Align = !srcHl.text.empty() && !trHl.text.empty();
        outcome.result.ok = true;
        outcome.result.isPartial = false;
        outcome.result.word = ocrHit.word;
        outcome.result.contextMeaning = std::move(ctxMean);
        outcome.result.sentence = std::move(srcHl);
        outcome.result.translation = std::move(trHl);
        outcome.result.providerLabel = shortProviderTag(endpoint, translateModel);
        outcome.result.elapsedMs = static_cast<double>(platform::monotonicMs() - tStart);

        logInfo("Smart pipeline OK in " + std::to_string(static_cast<int>(outcome.result.elapsedMs)) +
                "ms (" + outcome.result.providerLabel +
                (transSnap.usageSummary.empty() ? "" : (", " + transSnap.usageSummary)) + ")");
        return outcome;
    }

    return runFullFallback("no fast result produced", partialSaved.ok ? &partialSaved : nullptr);
}

} // namespace hoverdict
