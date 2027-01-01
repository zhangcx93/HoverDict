#pragma once

#include "ai/local_runtime.h"
#include "common/types.h"
#include "ui/word_highlight_core.h"

#include <cstdint>
#include <memory>
#include <string>

namespace hoverdict {

struct LaunchOptions {
    bool isQaMode = false;
    bool isQaSmoke = false;
    std::string qaFilter;
    bool forceOnboarding = false;
    bool cliMinimized = false;
    bool cliShow = false;
    bool uacDeclinedAtBoot = false;
};

struct OfflinePayload {
    uint64_t requestId = 0;
    DictEntry entry;
    OcrHit ocrHit;
    CapturedImage capInfo;
    WordBackdropStyle wordBackdrop;
    WordContentSignature wordSignature;
    WordHighlightAnchor wordAnchor;
    bool aiPending = false;
    bool isVisionFallbackPending = false;
};

struct AiPayload {
    uint64_t requestId = 0;
    AiExplainResult result;
    bool hasCorrectedDict = false;
    bool headwordReplaced = false; // True only when the headword itself changed (controls TTS re-read)
    DictEntry correctedDict;
    bool hasEnrichedHistoryDict = false; // Precomputed off-UI-thread dict entry for MainAiResult history persistence
    DictEntry enrichedHistoryDict;

    // Set when offline OCR missed (Vision fallback detected the word) or when AI expanded/corrected
    // the word into a meaningfully different span so the on-screen word highlight updates accordingly.
    bool hasWordHighlightUpdate = false;
    RectI wordRect{};
    std::vector<RectI> extraWordRects;
    uint32_t dpi = 96;
    RectI monitorRect{};
    WordBackdropStyle wordBackdrop{};
    WordContentSignature wordSignature{};
    WordHighlightAnchor wordAnchor{};
};

struct ParagraphStartPayload {
    uint64_t requestId = 0;
    RectI regionRect{};
    CapturedImage capInfo;
    std::string providerLabel;
};

struct UiEvent {
    enum class Kind {
        OfflineReady,
        LookupMissed,
        AiResult,
        AiAlignments,
        AiDone,
        ParagraphStarted,
        ParagraphChunk,
        ParagraphDone,
        MainAiResult,
        AiStatus,
        DictsLoaded,
        TtsState,
        CaptionUpdated
    } kind = Kind::AiDone;

    uint64_t requestId = 0;
    bool flag = false;
    size_t count = 0;
    std::string text;
    std::string extraText;
    std::unique_ptr<OfflinePayload> offline;
    std::unique_ptr<AiPayload> ai;
    std::unique_ptr<ParagraphStartPayload> paragraph;
    std::vector<WordAlignment> alignments;
};

struct AiStatusLabel {
    std::string text;
    bool ready = false;
};

inline AiStatusLabel formatPendingAiStatus(const AppConfig& cfg) {
    const AiProvider prov = cfg.ai.effectiveProvider();
    if (prov == AiProvider::Off) return { "Offline Only", false };
    if (prov == AiProvider::CloudApi) {
        std::string cm = cfg.ai.cloudModel.empty() ? "Not configured" : cfg.ai.cloudModel;
        return { "Cloud API \xC2\xB7 " + cm, !cfg.ai.cloudEndpoint.empty() && !cfg.ai.cloudModel.empty() };
    }
    if (prov == AiProvider::ExternalLocal) {
        std::string srv = inferExternalServerLabel(cfg.ai.externalEndpoint);
        std::string md = cfg.ai.externalModel.empty() ? "No model set" : cfg.ai.externalModel;
        return { "Probing " + srv + " (" + md + ")...", false };
    }
    if (cfg.ai.managedLlama.autoStart || cfg.ai.managedLlama.translateAutoStart) {
        std::string alias = cfg.ai.managedLlama.modelAlias.empty() ? cfg.ai.model : cfg.ai.managedLlama.modelAlias;
        std::string tAlias = cfg.ai.managedLlama.translateModelAlias.empty() ? cfg.ai.translateModel : cfg.ai.managedLlama.translateModelAlias;
        bool split = (cfg.ai.mode == "local_split" && cfg.ai.managedLlama.translateAutoStart && !tAlias.empty());
        return { split ? ("Loading " + alias + " + " + tAlias + "...") : ("Loading " + alias + "..."), false };
    }
    return { "Built-in Local (No model selected)", false };
}

} // namespace hoverdict
