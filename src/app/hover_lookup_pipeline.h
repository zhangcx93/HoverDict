#pragma once

#include "common/types.h"
#include "dict/dict_manager.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/ocr_engine.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace hoverdict {

// Probes whether vision input is enabled and supported for the active AI endpoint/model.
bool probeHoverVisionCapability(const AppConfig& cfgSnap,
                                bool aiEnabled,
                                const std::atomic<bool>* cancelFlag = nullptr);

// Looks up `word` in `mgr`, returning a placeholder DictEntry (with headword/queriedWord set) on miss.
DictEntry lookupDictOrPlaceholder(DictManager& mgr, const std::string& word);

struct HoverLookupEnv {
    DictManager* dictMgr = nullptr;
    CjkGlyphMatcher* cjkGlyphMatcher = nullptr;
    IOcrEngine* ocrEngine = nullptr;
};

struct HoverLookupHooks {
    // Invoked once offline dict (or VisionFallback-pending state) is ready, before any AI network call.
    std::function<void(const DictEntry& offlineEntry, const OcrHit& refinedHit,
                       bool isVisionFallbackPending)> onOfflineReady;
    // Invoked right before AI inference (e.g. hold-gate wait + local runtime wake). Return false to abort.
    std::function<bool(std::string& outError)> onBeforeAi;
    // Invoked on streaming partial AI updates (optional).
    std::function<void(AiExplainResult partial, const DictEntry* partialCorrectedDict,
                       bool headwordReplaced)> onPartialAi;
    // Invoked when Stage-1 AI + post-processing finishes (before Phase-2 alignments).
    std::function<void(const AiExplainResult& ai, const DictEntry* correctedDict,
                       bool headwordReplaced, const RectI& refinedWordRect,
                       const std::vector<RectI>& refinedExtraWordRects)> onStage1Ready;
    // Invoked when Phase-2 word alignments finish (optional).
    std::function<void(const std::vector<WordAlignment>& alignments)> onAlignmentsReady;
};

struct HoverLookupOutcome {
    bool visionFallbackMissed = false; // !hit.found && (uniform || !aiEnabled || !visionCapable)
    bool aiAttempted = false;
    bool aiAborted = false;
    bool usedVision = false;
    bool usedSmartPipeline = false;
    bool hasCorrectedDict = false;
    bool headwordReplaced = false;
    bool typoApplied = false;
    std::string typoOriginal;
    OcrHit hit;                        // Refined hit (after ink rect refinement & CJK glyph hint)
    DictEntry initialDict;             // Offline dict lookup before AI
    DictEntry finalDict;               // Final dict after typo/word replacement or gap-fill
    AiExplainResult ai;                // Final AI result (including Phase-2 alignments if run)
    bool hasRefinedHighlight = false;  // True when Vision/AI refined primary or extra cross-line highlight rects
    RectI refinedWordRect;             // Non-empty when Vision/AI refined the on-screen highlight rect
    std::vector<RectI> refinedExtraWordRects;
    std::string aiAbortError;
};

// Single source of truth for HoverDict's end-to-end hover lookup behavior after capture + OCR:
//   offline dict + ZH-mismatch strip -> Vision gating & 3-panel JPEG + CJK pixel-stroke matcher ->
//   Smart Cloud Pipeline vs Unified explainAndTranslate (deferAlignments=isCloud) ->
//   CJK look-alike verification -> spelling-typo / word-replacement / neighbor-hijack guard / dict gap-fill ->
//   word-highlight rect refinement -> Phase-2 AiClient::alignSentencePair + highlight backfill.
// Shared identically by production LookupOrchestrator (Win/macOS) and live behavioral QA.
HoverLookupOutcome runHoverLookupPipeline(
    const HoverLookupEnv& env,
    const AppConfig& cfg,
    const CapturedImage& img,
    OcrHit hit,
    bool fromDirectHit,
    bool runAi,
    const std::atomic<bool>* cancelFlag = nullptr,
    const HoverLookupHooks* hooks = nullptr);

} // namespace hoverdict
