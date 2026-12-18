#pragma once

#include "ai/ai_decision.h"
#include "common/types.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

struct LeanTranslateResult {
    bool ok = false;
    bool hasInSentence = false;
    bool inSentence = true;
    std::string contextMeaning;
    std::string sentenceMarked;
    std::string translationMarked;
    std::string highlightInTranslation;
    std::string usageSummary;
    std::string error;
    double elapsedMs = 0.0;
    bool truncated = false;
};

struct SmartHoverOutcome {
    AiExplainResult result;
    bool usedFastPipeline = false;     // True when served by parallel/streaming fast cloud pipeline
    bool needsPhase2Align = false;     // True when lean translation succeeded and background WordAlign should run
    bool usedFallbackFullPass = false; // True when escalated cleanly to full single-pass explainAndTranslate
    bool gatedOutDecision = false;     // True when unambiguous prose skipped redundant Track A Decision call
};

struct LeanStreamProgress {
    std::string contextMeaning;
    bool hasInSentence = false;
    bool inSentence = true;
    HighlightedText cleanedSentence;
    HighlightedText partialTranslation;
};

using LeanStreamProgressFn = std::function<void(const LeanStreamProgress& progress)>;

// Injectable operations for deterministic unit testing of concurrency, cancellation, and error fallbacks.
struct SmartPipelineOps {
    std::function<HoverDecisionResult(const std::string& endpoint,
                                      const std::string& model,
                                      const std::string& apiKey,
                                      const HoverDecisionInput& in,
                                      int timeoutMs,
                                      const std::atomic<bool>* cancelFlag)> runDecision;

    std::function<LeanTranslateResult(const std::string& endpoint,
                                      const std::string& model,
                                      const std::string& apiKey,
                                      const std::string& targetLanguage,
                                      const std::string& word,
                                      const std::string& markedSentence,
                                      const ScreenContext* screenCtx,
                                      int timeoutMs,
                                      const std::atomic<bool>* cancelFlag)> runLeanTranslate;

    std::function<LeanTranslateResult(const std::string& endpoint,
                                      const std::string& model,
                                      const std::string& apiKey,
                                      const std::string& targetLanguage,
                                      const std::string& word,
                                      const std::string& markedSentence,
                                      const ScreenContext* screenCtx,
                                      int timeoutMs,
                                      const std::atomic<bool>* cancelFlag,
                                      const LeanStreamProgressFn& onProgress)> runLeanTranslateStream;

    std::function<AiExplainResult(const AppConfig& cfg,
                                  const OcrHit& ocrHit,
                                  const std::vector<uint8_t>& markedRoiJpeg,
                                  const std::atomic<bool>* cancelFlag,
                                  const ScreenContext* screenCtx,
                                  const DictEntry* initialDict)> runFullExplain;

    // Optional lazy Vision JPEG encoder invoked ONLY when the fast text-only pipeline escalates to
    // full single-pass fallback (e.g. Track A low sense confidence / garbled non-installed script).
    std::function<std::vector<uint8_t>()> encodeFallbackVisionJpeg;
};

// Returns true when `cfg`, `ocrHit`, and `initialDict` qualify for the fast cloud pipeline:
// clean text-only prose lookup (no Vision needed), complete offline dict entry (no phonetic/stub gap),
// and `cloudFastPipeline` enabled. Lookups needing Vision, sentence extraction, or dictionary gap-fill
// go directly to the single-pass VLM with zero wasted Decision round-trip.
bool shouldUseSmartCloudHoverPipeline(const AppConfig& cfg,
                                      const OcrHit& ocrHit,
                                      const DictEntry* initialDict,
                                      bool hasVisionImage = false);

// Returns true when Track A (Decisions API) adds no routing value over streaming Track B alone:
// unambiguous foreign prose sentence (sentence punctuation, natural casing, no UI chrome separators,
// and locally confirmed non-target script/language), cutting parallel API calls in half on normal reading.
bool shouldGateOutDecisionTrack(const OcrHit& ocrHit,
                                const std::string& targetLanguage,
                                bool alreadySameLangLocal);

// Runs lean streaming contextual meaning + sentence translation (~70-110 output tokens)
// preserving [[...]] around the exact translated counterpart of the target word, with strict
// truncation and completeness verification so half-cut translations are never accepted.
LeanTranslateResult runLeanHoverSentenceTranslate(
    const std::string& endpoint,
    const std::string& model,
    const std::string& apiKey,
    const std::string& targetLanguage,
    const std::string& word,
    const std::string& markedSentence,
    const ScreenContext* screenCtx,
    int timeoutMs,
    const std::atomic<bool>* cancelFlag = nullptr,
    const LeanStreamProgressFn& onStreamProgress = nullptr);

// Pure completeness guard exposed for deterministic unit testing: returns true when `translationPlain`
// is suspiciously short relative to a substantial `sourcePlain` sentence (e.g. cut off mid-sentence).
bool looksLikeIncompleteSentenceTranslation(const std::string& sourcePlain,
                                            const std::string& translationPlain,
                                            bool hasTranslationHighlight);

// Orchestrates parallel Track A (Decision / Sense Classifier) + Track B (Lean Streaming Sentence Translation)
// under a single scoped coordinator with RAII thread join, cooperative cancellation, monotonic partial updates,
// and clean single-shot fallback to full `AiClient::explainAndTranslate` on any error or low-confidence edge case.
//
// `onPartialResult` is invoked strictly from the calling thread (never concurrently) when Track A finishes
// first with a high-confidence sense while Track B is still streaming the sentence translation.
SmartHoverOutcome runSmartCloudHoverPipeline(
    const AppConfig& cfg,
    const OcrHit& ocrHit,
    const std::vector<uint8_t>& markedRoiJpeg,
    const ScreenContext* screenCtx,
    const DictEntry* initialDict,
    const std::atomic<bool>* cancelFlag,
    const std::function<void(AiExplainResult)>& onPartialResult = nullptr,
    const SmartPipelineOps* opsOverride = nullptr);

} // namespace hoverdict
