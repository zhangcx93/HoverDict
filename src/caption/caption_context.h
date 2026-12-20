#pragma once

#include "audio/audio_capture.h"
#include "capture/screen_capture.h"
#include "common/types.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hoverdict {

// Neutralizes XML-style prompt delimiter tags (e.g. </scene>, </text>, </ctx>, </draft>) in untrusted
// ASR/OCR/window/chat text while preserving normal math/code angle brackets (like `std::vector<int>` or `x < y`).
std::string neutralizeCaptionPromptTags(std::string s);

// Accumulated forward-only context card for Live Caption ASR biasing & real-time translation.
// Never rewrites historical transcript rows; strictly improves future dictation and translation
// with zero added hot-path latency.
struct CaptionSessionContext {
    std::string topic;                      // 1 concise specific line (e.g. game/show/subject/speakers)
    std::string glossary;                   // Semicolon-separated domain jargon & ASR homophone mappings in targetLanguage
    std::string asrHints;                   // Comma-separated canonical proper nouns/jargon in spoken language for ASR biasing
    std::vector<std::string> languageCodes; // Normalized BCP-47 spoken language hints for cloud ASR (e.g. cmn-Hans-CN, en-US)
    uint64_t revision = 0;
    uint64_t updatedAtMs = 0;

    bool empty() const {
        return topic.empty() && glossary.empty() && asrHints.empty() && languageCodes.empty();
    }

    // Formats a stable, prefix-cache-friendly `<scene>` block appended to translation system prompts.
    std::string formatForTranslationSystemPrompt() const;

    // Formats canonical spoken-language vocabulary terms (merging `asrHints` + canonical LHS `glossary` keys)
    // snapped strictly to whole-term boundaries. Default caps (12 items / 220 bytes) fit Whisper/OpenAI/local
    // prompt windows; never emits meta-language `topic` prose or target-language translations.
    std::string formatForAsrPrompt(size_t maxItems = 12, size_t maxBytes = 220) const;

    // Richer vocabulary pack for cloud ASR backends supporting large customVocabulary lists (e.g. Gemini Live).
    std::string formatForCloudVocabulary() const { return formatForAsrPrompt(64, 1600); }
};

// Normalizes comma/semicolon-separated spoken language hints into deduplicated Google/BCP-47 codes
// (e.g. `zh`/`zh-CN` -> `cmn-Hans-CN`, `zh-TW` -> `cmn-Hant-TW`, `en` -> `en-US`; `auto` -> empty).
std::vector<std::string> parseSpeechLanguageCodes(const std::string& raw);

// Tiny 16x9 Rec.601 contrast-aware luminance signature used to reject blank/DRM frames while
// preserving dark-mode lectures/terminals/3Blue1Brown diagrams and skipping redundant static uploads.
struct CaptionFrameLumaSig {
    static constexpr int kGridW = 16;
    static constexpr int kGridH = 9;
    static constexpr size_t kCellCount = static_cast<size_t>(kGridW * kGridH);

    uint8_t cells[kCellCount]{};
    bool valid = false;
    bool mostlyBlack = false;
};

CaptionFrameLumaSig computeFrameLumaSignature(const CapturedImage& img);
float computeFrameLumaMad(const CaptionFrameLumaSig& a, const CaptionFrameLumaSig& b);

// Parses `TOPIC:` / `GLOSSARY:` / `ASR:` tagged output from the background context reasoner.
// Sanitizes markdown/think/delimiter tags, deduplicates & drops identity/placeholder items, and
// enforces whole-entry byte caps without mid-term truncation.
bool parseCaptionContextReply(const std::string& rawReply, CaptionSessionContext& outCtx);

// Merges a newly parsed context card with `prevCtx`. On static-screen text-only refreshes within
// the same topic/window, preserves prior visual HUD glossary & ASR hints with LRU capping instead
// of wiping them when casual dialogue temporarily yields `GLOSSARY: none` / `ASR: none`.
CaptionSessionContext mergeCaptionContextTurn(const CaptionSessionContext& prevCtx,
                                              const CaptionSessionContext& incoming,
                                              bool hasScreenshot,
                                              bool windowSwitched);

// Formats active app/window metadata (ignoring HoverDict itself, desktop shell, and OS utilities)
// into a compact 1-line hint, and detects material app/video/tab title switches.
bool isCaptionIgnoredWindowContext(const ScreenContext& screenCtx);
std::string formatCaptionWindowContextLine(const ScreenContext& screenCtx);
bool hasCaptionWindowTopicSwitched(const ScreenContext& prevCtx, const ScreenContext& curCtx);

// Builds compact universal prompts for the background warmup & mid-session context reasoner.
void buildCaptionContextReasonerPrompts(const std::string& targetLang,
                                        const CaptionSessionContext& existingCtx,
                                        const std::string& recentDialogueBlock,
                                        bool hasScreenshot,
                                        std::string& outSystemPrompt,
                                        std::string& outUserText,
                                        const std::string& windowContextLine = {});

struct CaptionContextPolicy {
    uint64_t startupWarmupDelayMs    = 450ULL;    // Stage 1: Hidden visual warmup shortly after Live Caption starts
    uint64_t speechWarmupMinGapMs    = 6000ULL;   // Stage 2: Early speech consolidation after initial lines
    size_t   speechWarmupMinSegments = 2;         // Finalized lines before Stage 2 triggers
    uint64_t deepWarmupMinGapMs      = 14000ULL;  // Stage 3: Deep warmup once speaker moves past opening greetings
    size_t   deepWarmupMinSegments   = 5;         // Total finalized lines before Stage 3 triggers
    uint64_t steadyIntervalCloudMs   = 45000ULL;  // Mid-session periodic visual/dialogue refresh (cloud)
    uint64_t steadyIntervalLocalMs   = 90000ULL;  // Conservative cadence on local single-GPU runtimes
    size_t   steadyMinNewSegments    = 2;         // Skip periodic refresh when silent/paused (0 idle cost)
    uint64_t windowSwitchProbeMs     = 5000ULL;   // Fast window/tab-switch check during active speech
    uint64_t resumeRefreshPauseMs    = 15000ULL;  // Re-warmup cleanly after prolonged pause (>= 15s)
    uint64_t idleResetGapMs          = 180000ULL; // Clear stale topic after >= 3 min complete silence
    uint64_t localBusyDeferMs        = 2500ULL;   // Defer local GPU context call while translation is active
    float    staticFrameMadThreshold = 5.5f;      // Skip JPEG attachment when screen pixels are static
    int      cloudMaxImgW            = 1280;
    int      cloudMaxImgH            = 720;
    int      cloudJpegQuality        = 78;
    int      localMaxImgW            = 768;
    int      localMaxImgH            = 432;
    int      localJpegQuality        = 74;
};

// Asynchronous background "slow-brain" context accumulator for Live Caption.
// Runs a hidden warmup pass on session start (visual screenshot when System/Both audio + vision enabled)
// followed by early speech consolidation, fast window/tab-switch adaptation, and periodic refreshes.
// Publishes lock-protected `CaptionSessionContext` snapshots read in O(1) by future ASR & translation jobs.
class CaptionContextAccumulator {
public:
    using PrepareLocalLlmFn = std::function<bool(const AppConfig& cfg,
                                                 const std::atomic<bool>* cancelFlag,
                                                 std::shared_ptr<void>& outGuard,
                                                 std::string& outError)>;
    using RecentDialogueFn = std::function<std::string()>;
    using LocalBusyFn = std::function<bool()>;
    using ContextUpdatedFn = std::function<void(uint64_t sessionGen, const CaptionSessionContext& ctx)>;

    CaptionContextAccumulator();
    ~CaptionContextAccumulator();

    CaptionContextAccumulator(const CaptionContextAccumulator&) = delete;
    CaptionContextAccumulator& operator=(const CaptionContextAccumulator&) = delete;

    void attach(IScreenCapture* capture,
                PrepareLocalLlmFn prepareLocalLlm,
                RecentDialogueFn getRecentDialogue,
                LocalBusyFn isLocalBusy,
                ContextUpdatedFn onContextUpdated);

    void startSession(uint64_t sessionGen, const AppConfig& cfg, AudioCaptureSource source);
    void stopSession(uint64_t newSessionGen);
    void setPaused(bool paused);
    void setSource(AudioCaptureSource source);
    void updateConfig(const AppConfig& cfg);
    void configure(const AppConfig& cfg) { updateConfig(cfg); }
    void clearContext();
    void notifyFinalizedSegment(uint64_t sessionGen);

    CaptionSessionContext currentContext() const;

    // Test-only knobs for deterministic unit tests (zero effect in production).
    void setPolicyForTests(const CaptionContextPolicy& policy);
    void setCaptureRectProviderForTests(std::function<RectI()> fn);

private:
    enum class RefreshReason : uint8_t {
        None = 0,
        VisualWarmup,
        SpeechWarmup,
        DeepWarmup,
        WindowSwitchProbe,
        PeriodicRefresh
    };

    void workerLoop();
    void resetWarmupTrackingLocked(uint64_t now, bool clearCtx, bool clearWinCtx, bool resetRetries);
    RectI resolveTargetMonitorRect(const AppConfig& cfg) const;
    bool captureSceneAndSignature(const AppConfig& cfg,
                                  bool isLocal,
                                  bool encodeJpeg,
                                  const CaptionContextPolicy& pol,
                                  CaptionFrameLumaSig& inOutLastSig,
                                  std::vector<uint8_t>& outJpeg,
                                  ScreenContext& outScreenCtx,
                                  float& outMad) const;

    mutable std::mutex mu_;
    std::condition_variable cv_;

    IScreenCapture* capture_ = nullptr;
    PrepareLocalLlmFn prepareLocalLlm_;
    RecentDialogueFn getRecentDialogue_;
    LocalBusyFn isLocalBusy_;
    ContextUpdatedFn onContextUpdated_;
    std::function<RectI()> testRectProvider_;

    CaptionContextPolicy policy_{};
    AppConfig cfgSnap_;
    AudioCaptureSource source_ = AudioCaptureSource::System;
    bool active_ = false;
    bool paused_ = false;
    bool exit_ = false;
    uint64_t sessionGen_ = 0;
    std::shared_ptr<std::atomic<bool>> cancelFlag_;

    uint64_t sessionStartedMs_ = 0;
    uint64_t pausedAtMs_ = 0;
    uint64_t lastSpeechMs_ = 0;
    uint64_t lastRefreshMs_ = 0;
    uint64_t lastWindowProbeMs_ = 0;
    uint64_t retryNotBeforeMs_ = 0;
    int consecutiveFailures_ = 0;
    bool visualWarmupAttempted_ = false;
    bool speechWarmupCompleted_ = false;
    bool deepWarmupCompleted_ = false;
    uint64_t totalFinalizedSegments_ = 0;
    uint64_t segmentsAtLastRefresh_ = 0;
    CaptionFrameLumaSig lastSentFrameSig_{};
    ScreenContext lastWindowCtx_{};

    CaptionSessionContext ctx_{};
    std::thread worker_;
};

} // namespace hoverdict
