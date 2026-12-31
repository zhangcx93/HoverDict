#include "qa/win/qa_helpers.h"
#include "audio/audio_capture.h"
#include "audio/tts_cloud.h"
#include "caption/caption_client.h"
#include "caption/caption_fallback_pipeline.h"
#include "caption/caption_stream_align.h"
#include "caption/realtime_caption_session.h"
#include "common/utf8.h"
#include "platform/platform.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/client.h>
#if __has_include(<audioclientactivationparams.h>)
#include <audioclientactivationparams.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hoverdict {
namespace qa {

namespace {

struct FocalTrackerStats {
    uint64_t lastFrameCount = 0;
    uint32_t sampledFrames = 0;

    bool hadSrc = false;
    float prevSrcX = 0.0f;
    float prevSrcY = 0.0f;
    uint64_t prevSrcSeg = 0;
    float maxSrcFrameStepDip = 0.0f;
    uint32_t srcMoveFrames = 0;
    uint32_t srcSegmentTransitions = 0;
    bool sawSrcCorrectionPulse = false;

    bool hadTr = false;
    float prevTrX = 0.0f;
    float prevTrY = 0.0f;
    uint64_t prevTrSeg = 0;
    float maxTrFrameStepDip = 0.0f;
    uint32_t trMoveFrames = 0;
    uint32_t trSegmentTransitions = 0;
    bool sawTrCorrectionPulse = false;

    std::unordered_map<uint64_t, CaptionWindow::FocalPointTelemetry::BlockPos> prevBlocks;
    float maxExistingRowVerticalStepDip = 0.0f;
    uint32_t transVanishCount = 0;
    uint32_t transFlashWipeCount = 0;
    bool sawOrigSplitHorizontalGlide = false;
    bool sawTransSplitHorizontalGlide = false;

    void sample(const CaptionWindow& wnd) {
        const auto& tel = wnd.focalPointTelemetry();
        if (tel.frameCount == 0 || tel.frameCount == lastFrameCount) return;
        lastFrameCount = tel.frameCount;
        ++sampledFrames;

        const float leftBaseX = wnd.chromeLayoutDip().bodyViewportDip.left;
        if (tel.sourceCorrectPulse > 0.10f) sawSrcCorrectionPulse = true;
        if (tel.transCorrectPulse > 0.10f) sawTrCorrectionPulse = true;

        if (tel.hasSourceCaret && tel.sourceCaretAlpha > 0.15f) {
            if (hadSrc) {
                const float step = std::hypot(tel.sourceCaretX - prevSrcX, tel.sourceCaretY - prevSrcY);
                if (step > 0.35f) ++srcMoveFrames;
                maxSrcFrameStepDip = std::max(maxSrcFrameStepDip, step);
                if (tel.sourceSegId != 0 && prevSrcSeg != 0 && tel.sourceSegId != prevSrcSeg) {
                    ++srcSegmentTransitions;
                }
            }
            prevSrcX = tel.sourceCaretX;
            prevSrcY = tel.sourceCaretY;
            prevSrcSeg = tel.sourceSegId;
            hadSrc = true;
        } else {
            hadSrc = false;
        }

        if (tel.hasTransCaret && tel.transCaretAlpha > 0.15f) {
            if (hadTr) {
                const float step = std::hypot(tel.transCaretX - prevTrX, tel.transCaretY - prevTrY);
                if (step > 0.35f) ++trMoveFrames;
                maxTrFrameStepDip = std::max(maxTrFrameStepDip, step);
                if (tel.transSegId != 0 && prevTrSeg != 0 && tel.transSegId != prevTrSeg) {
                    ++trSegmentTransitions;
                } else if (tel.transSegId != 0 && tel.transSegId == prevTrSeg &&
                           tel.blocks.size() == prevBlocks.size() &&
                           std::fabs(tel.transCaretY - prevTrY) < 8.0f &&
                           prevTrX > leftBaseX + 110.0f &&
                           tel.transCaretX < leftBaseX + 42.0f) {
                    ++transFlashWipeCount;
                }
            }
            prevTrX = tel.transCaretX;
            prevTrY = tel.transCaretY;
            prevTrSeg = tel.transSegId;
            hadTr = true;
        } else {
            hadTr = false;
        }

        std::unordered_map<uint64_t, CaptionWindow::FocalPointTelemetry::BlockPos> nextBlocks;
        for (const auto& b : tel.blocks) {
            nextBlocks[b.segmentId] = b;
            if (b.hasOrig && b.origX > leftBaseX + 12.0f) sawOrigSplitHorizontalGlide = true;
            if (b.hasTrans && b.transX > leftBaseX + 12.0f) sawTransSplitHorizontalGlide = true;
            auto pit = prevBlocks.find(b.segmentId);
            if (pit != prevBlocks.end()) {
                if (pit->second.hasTrans && !b.hasTrans) ++transVanishCount;
                // Measure vertical frame-to-frame continuity on stable rows (excluding rows whose
                // own height just shrank due to peeling a child split on this exact frame).
                if (b.heightDip + 4.0f >= pit->second.heightDip) {
                    const float dy = std::fabs(b.viewportTopDip - pit->second.viewportTopDip);
                    maxExistingRowVerticalStepDip = std::max(maxExistingRowVerticalStepDip, dy);
                }
            }
        }
        prevBlocks = std::move(nextBlocks);
    }
};

void pump60FpsAndSample(CaptionWindow& wnd, FocalTrackerStats& stats, DWORD totalMs,
                        const std::function<void()>& onPreSample = {}) {
    const uint64_t deadline = platform::monotonicMs() + totalMs;
    while (platform::monotonicMs() < deadline) {
        if (onPreSample) onPreSample();
        qa::pumpMessages(14);
        stats.sample(wnd);
    }
    if (onPreSample) onPreSample();
    stats.sample(wnd);
}

std::vector<int16_t> resamplePcmTo16k(const std::vector<uint8_t>& pcmBytes, uint32_t srcRate) {
    const size_t srcSamples = pcmBytes.size() / sizeof(int16_t);
    if (srcSamples == 0 || srcRate == 0) return {};
    const auto* src = reinterpret_cast<const int16_t*>(pcmBytes.data());
    if (srcRate == 16000u) return std::vector<int16_t>(src, src + srcSamples);
    const size_t dstSamples = static_cast<size_t>((static_cast<uint64_t>(srcSamples) * 16000ULL) / srcRate);
    std::vector<int16_t> dst(dstSamples);
    const double ratio = static_cast<double>(srcRate) / 16000.0;
    for (size_t i = 0; i < dstSamples; ++i) {
        const double pos = static_cast<double>(i) * ratio;
        const size_t idx = std::min(static_cast<size_t>(pos), srcSamples - 1u);
        const size_t nxt = std::min(idx + 1u, srcSamples - 1u);
        const double frac = pos - static_cast<double>(idx);
        const double v = static_cast<double>(src[idx]) * (1.0 - frac) + static_cast<double>(src[nxt]) * frac;
        dst[i] = static_cast<int16_t>(std::clamp(std::lround(v), -32768L, 32767L));
    }
    return dst;
}

} // namespace

void runLiveCaptionStreamingAndFocusQa(QaAppContext& ctx,
                                       Reporter& rep,
                                       const std::wstring& outDir,
                                       const AppConfig& baseDarkCfg) {
    // -----------------------------------------------------------------------
    // 1. 60-FPS Eye-Focal-Point Continuity Choreography on Real D2D CaptionWindow:
    //    Simulates a viewer locking their eyes on either the Original Transcribe Cursor
    //    or the Translation Cursor across:
    //      (a) word-by-word reveal + right-margin carriage-return line wrap (~550 DIP span),
    //      (b) LLM O:/T: live line break (`SplitCarryTransfer` 2D peeled-word glide + upward scroll),
    //      (c) LLM R: in-place phrasing correction (warm-amber `correctPulse` + smooth cursor glide),
    //      (d) LLM P (`merge_prev`) clause fold back onto parent line + return to 0 Hz idle VSync.
    // -----------------------------------------------------------------------
    {
        AppConfig focusCfg = baseDarkCfg;
        focusCfg.captionWidth = 620;
        focusCfg.captionHeight = 156;
        focusCfg.captionFontSize = 17;

        CaptionViewSnapshot s;
        s.active = true;
        s.displayMode = CaptionDisplayMode::Bilingual;
        s.lastSpeechMs = platform::monotonicMs();
        s.segments.push_back(CaptionSegment{
            101,
            "Geoffrey Hinton explains how modern neural",
            "\xE6\x9D\xB0\xE5\xBC\x97\xE9\x87\x8C\xC2\xB7\xE8\xBE\x9B\xE9\xA1\xBF\xE8\xA7\xA3\xE9\x87\x8A\xE4\xBA\x86\xE7\x8E\xB0\xE4\xBB\xA3\xE7\xA5\x9E\xE7\xBB\x8F",
            true, false, s.lastSpeechMs
        });
        ctx.captionWnd.show(focusCfg, s);
        ctx.captionWnd.finishAnimationsNow();

        FocalTrackerStats fStats;
        fStats.sample(ctx.captionWnd);

        // (a) Stream past the right margin to force a live 2-line wrap on BOTH tracks + second clause start
        s.segments[0].original =
            "Geoffrey Hinton explains how modern neural architectures learn internal representations. "
            "Now let us examine live focus";
        s.segments[0].translation =
            "\xE6\x9D\xB0\xE5\xBC\x97\xE9\x87\x8C\xC2\xB7\xE8\xBE\x9B\xE9\xA1\xBF\xE8\xA7\xA3\xE9\x87\x8A\xE4\xBA\x86\xE7\x8E\xB0\xE4\xBB\xA3\xE7\xA5\x9E\xE7\xBB\x8F\xE6\x9E\xB6\xE6\x9E\x84\xE5\xA6\x82\xE4\xBD\x95\xE5\xAD\xA6\xE4\xB9\xA0\xE5\x86\x85\xE9\x83\xA8\xE8\xA1\xA8\xE5\xBE\x81\xE3\x80\x82"
            "\xE7\x8E\xB0\xE5\x9C\xA8\xE6\x88\x91\xE4\xBB\xAC\xE6\x9D\xA5\xE7\x9C\x8B\xE5\xAE\x9E\xE6\x97\xB6\xE7\x84\xA6\xE7\x82\xB9";
        ctx.captionWnd.applySnapshot(s);
        pump60FpsAndSample(ctx.captionWnd, fStats, 460);

        // (b) Stage-2 O:/T: live split peels the trailing clause onto segment 102 while ASR immediately
        //     continues appending new words on segment 102 with zero pause!
        s.segments[0].original =
            "Geoffrey Hinton explains how modern neural architectures learn internal representations.";
        s.segments[0].translation =
            "\xE6\x9D\xB0\xE5\xBC\x97\xE9\x87\x8C\xC2\xB7\xE8\xBE\x9B\xE9\xA1\xBF\xE8\xA7\xA3\xE9\x87\x8A\xE4\xBA\x86\xE7\x8E\xB0\xE4\xBB\xA3\xE7\xA5\x9E\xE7\xBB\x8F\xE6\x9E\xB6\xE6\x9E\x84\xE5\xA6\x82\xE4\xBD\x95\xE5\xAD\xA6\xE4\xB9\xA0\xE5\x86\x85\xE9\x83\xA8\xE8\xA1\xA8\xE5\xBE\x81\xE3\x80\x82";
        s.segments[0].streaming = false;
        s.segments.push_back(CaptionSegment{
            102,
            "Now let us examine live focus persistence during subtitle splits",
            "\xE7\x8E\xB0\xE5\x9C\xA8\xE6\x88\x91\xE4\xBB\xAC\xE6\x9D\xA5\xE7\x9C\x8B\xE5\xAE\x9E\xE6\x97\xB6\xE7\x84\xA6\xE7\x82\xB9\xE5\x9C\xA8\xE5\xAD\x97\xE5\xB9\x95\xE5\x88\x86\xE8\xA1\x8C\xE6\x97\xB6\xE7\x9A\x84\xE8\xBF\x9E\xE8\xB4\xAF\xE6\x80\xA7",
            true, false, platform::monotonicMs()
        });
        ctx.captionWnd.applySnapshot(s);
        pump60FpsAndSample(ctx.captionWnd, fStats, 340);

        // (c) In-place R: refinement on translation + ASR homophone correction on source -> calm amber pulse!
        s.segments[1].original =
            "Now let us examine eye-focus persistence during subtitle line breaks";
        s.segments[1].translation =
            "\xE7\x8E\xB0\xE5\x9C\xA8\xE6\x88\x91\xE4\xBB\xAC\xE6\x9D\xA5\xE8\xA7\x82\xE5\xAF\x9F\xE8\xA7\x86\xE7\xBA\xBF\xE7\x84\xA6\xE7\x82\xB9\xE5\x9C\xA8\xE5\xAD\x97\xE5\xB9\x95\xE6\x8D\xA2\xE8\xA1\x8C\xE6\x97\xB6\xE7\x9A\x84\xE5\xB9\xB3\xE6\xBB\x91\xE8\xBF\xBD\xE8\xB8\xAA";
        ctx.captionWnd.applySnapshot(s);
        pump60FpsAndSample(ctx.captionWnd, fStats, 300);

        // (d) Short dangling pause creates segment 103, then LLM `P` (`merge_prev`) folds 103 back into 102!
        s.segments[1].streaming = false;
        s.segments.push_back(CaptionSegment{
            103,
            "without sudden jumps.",
            "\xE6\xAF\xAB\xE6\x97\xA0\xE7\xAA\x81\xE5\x85\x80\xE8\xB7\xB3\xE5\x8F\x98\xE3\x80\x82",
            true, false, platform::monotonicMs()
        });
        ctx.captionWnd.applySnapshot(s);
        pump60FpsAndSample(ctx.captionWnd, fStats, 220);

        s.segments.pop_back();
        s.segments[1].original =
            "Now let us examine eye-focus persistence during subtitle line breaks without sudden jumps.";
        s.segments[1].translation =
            "\xE7\x8E\xB0\xE5\x9C\xA8\xE6\x88\x91\xE4\xBB\xAC\xE6\x9D\xA5\xE8\xA7\x82\xE5\xAF\x9F\xE8\xA7\x86\xE7\xBA\xBF\xE7\x84\xA6\xE7\x82\xB9\xE5\x9C\xA8\xE5\xAD\x97\xE5\xB9\x95\xE6\x8D\xA2\xE8\xA1\x8C\xE6\x97\xB6\xE6\xAF\xAB\xE6\x97\xA0\xE7\xAA\x81\xE5\x85\x80\xE8\xB7\xB3\xE5\x8F\x98\xE7\x9A\x84\xE5\xB9\xB3\xE6\xBB\x91\xE8\xBF\xBD\xE8\xB8\xAA\xE3\x80\x82";
        s.segments[1].streaming = false;
        ctx.captionWnd.applySnapshot(s);
        pump60FpsAndSample(ctx.captionWnd, fStats, 420);
        ctx.captionWnd.hide();

        rep.check("Live Caption 60-FPS eye-focal-point continuity (wrap, split glide, merge fold, correction pulse)",
                  fStats.sampledFrames >= 25u &&
                  fStats.srcMoveFrames >= 10u &&
                  fStats.trMoveFrames >= 10u &&
                  fStats.srcSegmentTransitions >= 2u &&
                  fStats.sawOrigSplitHorizontalGlide &&
                  fStats.sawTransSplitHorizontalGlide &&
                  fStats.sawSrcCorrectionPulse &&
                  fStats.sawTrCorrectionPulse &&
                  fStats.maxExistingRowVerticalStepDip < 26.0f &&
                  fStats.maxSrcFrameStepDip < 260.0f &&
                  fStats.maxTrFrameStepDip < 260.0f &&
                  fStats.transVanishCount == 0u &&
                  fStats.transFlashWipeCount == 0u,
                  "frames=" + std::to_string(fStats.sampledFrames) +
                  " srcMoves=" + std::to_string(fStats.srcMoveFrames) +
                  " trMoves=" + std::to_string(fStats.trMoveFrames) +
                  " trVanish=" + std::to_string(fStats.transVanishCount) +
                  " trFlashWipe=" + std::to_string(fStats.transFlashWipeCount) +
                  " maxRowStep=" + std::to_string(static_cast<int>(std::lround(fStats.maxExistingRowVerticalStepDip))) + "dip" +
                  " maxSrcStep=" + std::to_string(static_cast<int>(std::lround(fStats.maxSrcFrameStepDip))) + "dip" +
                  " maxTrStep=" + std::to_string(static_cast<int>(std::lround(fStats.maxTrFrameStepDip))) + "dip" +
                  " splitGlide=" + std::to_string((fStats.sawOrigSplitHorizontalGlide && fStats.sawTransSplitHorizontalGlide) ? 1 : 0) +
                  " pulse=" + std::to_string((fStats.sawSrcCorrectionPulse && fStats.sawTrCorrectionPulse) ? 1 : 0));
    }

    // -----------------------------------------------------------------------
    // 2. End-to-End LIVE Real-World Spoken Lecture/Interview Audio -> Google `gemini-transcribe-live-1`
    //    WebSocket + `gemini-helium` SSE -> 60-FPS D2D CaptionWindow Focal-Point UX & Recall Verification
    // -----------------------------------------------------------------------
    const ResolvedCaptionRoute liveRoute = resolveCaptionRoute(ctx.cfg, ctx.modelMgr);
    const TtsCloudConfig ttsCfg = TtsCloudConfig::fromAppConfig(ctx.cfg);
    if ((liveRoute.kind != CaptionRouteKind::RealtimeGeminiLive &&
         liveRoute.kind != CaptionRouteKind::RealtimeBailian) ||
        trimAscii(liveRoute.primaryApiKey).empty() || !ttsCfg.isUsable()) {
        return;
    }

    const TtsStreamResult ttsA = synthesizeCloudTtsStream(
        ttsCfg,
        "We have studied artificial intelligence and deep neural networks for 26 years. "
        "Quantum computing explores physics and human consciousness in fascinating ways. "
        "Modern speech models now translate live conversations smoothly without losing your eye focus.",
        nullptr, nullptr, "", "en-US");
    const TtsStreamResult ttsB = synthesizeCloudTtsStream(
        ttsCfg,
        "Live transcription remains smooth and responsive even across long speaker pauses.",
        nullptr, nullptr, "", "en-US");
    const std::vector<int16_t> pcmA = ttsA.ok ? resamplePcmTo16k(ttsA.fullPcm, ttsA.sampleRate) : std::vector<int16_t>{};
    const std::vector<int16_t> pcmB = ttsB.ok ? resamplePcmTo16k(ttsB.fullPcm, ttsB.sampleRate) : std::vector<int16_t>{};

    AppConfig liveCfg = baseDarkCfg;
    liveCfg.captionWidth = 660;
    liveCfg.captionHeight = 164; // Realistic compact 2-slot overlay height to exercise live scrolling, wraps, & splits!
    liveCfg.targetLanguage = "Simplified Chinese";

    std::mutex liveMu;
    const CaptionTranslateTarget liveTarget = buildCaptionTranslateTarget(liveCfg, liveRoute);
    CaptionCenter liveCenter(liveCfg.targetLanguage, CaptionDisplayMode::Bilingual,
                             !liveRoute.translateEndpoint.empty() && !liveRoute.translateModel.empty());
    LlmTranslationWatcher liveWatcher(
        liveCenter,
        liveTarget.isLocalServer ? CaptionPacingPolicy::localDefault() : CaptionPacingPolicy::cloudDefault(),
        isStructuredCaptionTranslateTarget(liveTarget));
    CaptionContextAccumulator liveCtx;
    CaptionTranslationPool livePool;
    livePool.resetSession(1);

    std::atomic<bool> snapDirty{ false };
    std::atomic<uint32_t> interimCount{ 0 };
    std::atomic<uint32_t> finalTurnCount{ 0 };
    std::atomic<uint64_t> firstInterimMs{ 0 };
    std::atomic<uint64_t> lastTranscriptRxMs{ 0 };
    std::atomic<uint64_t> maxActiveGapMs{ 0 };
    std::atomic<bool> activelyFeedingSpeech{ false };
    const uint64_t tStreamStartMs = platform::monotonicMs();

    CaptionTranslateCallbacks tcbs;
    tcbs.onStreamDelta = [&](uint64_t sessGen, const CaptionLlmStreamDelta& delta) {
        if (sessGen != 1) return;
        std::lock_guard<std::mutex> lk(liveMu);
        const uint64_t prevVer = liveCenter.version();
        liveCenter.onLlmStreamDelta(delta);
        if (liveCenter.version() != prevVer) snapDirty.store(true, std::memory_order_release);
    };
    tcbs.onProposalCompleted = [&](uint64_t sessGen,
                                   const CaptionLlmProposalCompleted& proposal,
                                   const std::string& /*err*/) {
        if (sessGen != 1) return;
        std::vector<CaptionLlmEffect> effects;
        {
            std::lock_guard<std::mutex> lk(liveMu);
            liveCenter.onLlmProposalCompleted(proposal);
            effects = liveWatcher.drainEffects();
        }
        if (!effects.empty()) {
            executeCaptionLlmEffects(1, liveCfg, liveRoute, CaptionDisplayMode::Bilingual, effects, livePool, liveCtx);
        }
        snapDirty.store(true, std::memory_order_release);
    };
    livePool.configure(liveCfg, std::move(tcbs));

    RealtimeSessionConfig rcfg;
    rcfg.kind = (liveRoute.kind == CaptionRouteKind::RealtimeBailian)
        ? RealtimeStreamKind::BailianRealtimeTranscribe
        : RealtimeStreamKind::GeminiLiveTranscribe;
    rcfg.endpoint = liveRoute.primaryEndpoint;
    rcfg.apiKey = liveRoute.primaryApiKey;
    rcfg.targetLanguageCode = "zh-CN";

    RealtimeCaptionCallbacks rcbs;
    rcbs.onTurnUpdate = [&](const CaptionTurnUpdate& upd) {
        const uint64_t nowMs = platform::monotonicMs();
        if (!upd.fullText.empty()) {
            const uint64_t prevRx = lastTranscriptRxMs.exchange(nowMs, std::memory_order_acq_rel);
            if (prevRx > 0 && activelyFeedingSpeech.load(std::memory_order_acquire)) {
                const uint64_t gap = (nowMs > prevRx) ? (nowMs - prevRx) : 0ULL;
                uint64_t curMax = maxActiveGapMs.load(std::memory_order_acquire);
                while (gap > curMax && !maxActiveGapMs.compare_exchange_weak(curMax, gap)) {}
            }
            if (!upd.isFinal && !upd.speakerPaused) {
                interimCount.fetch_add(1, std::memory_order_acq_rel);
                uint64_t zero = 0;
                firstInterimMs.compare_exchange_strong(zero, nowMs - tStreamStartMs);
            }
        }
        if (upd.isFinal && !upd.fullText.empty()) finalTurnCount.fetch_add(1, std::memory_order_acq_rel);

        std::vector<CaptionLlmEffect> effects;
        {
            std::lock_guard<std::mutex> lk(liveMu);
            liveCenter.applyTurnUpdate(upd, nowMs);
            effects = liveWatcher.drainEffects();
        }
        if (!effects.empty()) {
            executeCaptionLlmEffects(1, liveCfg, liveRoute, CaptionDisplayMode::Bilingual, effects, livePool, liveCtx);
        }
        snapDirty.store(true, std::memory_order_release);
    };

    auto refreshLiveWnd = [&]() {
        const uint64_t nowMs = platform::monotonicMs();
        std::vector<CaptionLlmEffect> dueEffects;
        {
            std::lock_guard<std::mutex> lk(liveMu);
            if (liveWatcher.nextDueMs() != 0) dueEffects = liveWatcher.tick(nowMs);
        }
        if (!dueEffects.empty()) {
            executeCaptionLlmEffects(1, liveCfg, liveRoute, CaptionDisplayMode::Bilingual, dueEffects, livePool, liveCtx);
        }
        if (!snapDirty.exchange(false, std::memory_order_acq_rel)) return;
        CaptionViewSnapshot s;
        s.active = true;
        s.displayMode = CaptionDisplayMode::Bilingual;
        {
            std::lock_guard<std::mutex> lk(liveMu);
            liveCenter.populateViewSnapshot(s);
        }
        s.lastSpeechMs = nowMs;
        ctx.captionWnd.applySnapshot(s);
    };

    CaptionViewSnapshot initLiveSnap;
    initLiveSnap.active = true;
    initLiveSnap.displayMode = CaptionDisplayMode::Bilingual;
    ctx.captionWnd.show(liveCfg, initLiveSnap);

    FocalTrackerStats liveFocal;
    RealtimeCaptionSession liveRt;
    if (!pcmA.empty() && !pcmB.empty()) {
        liveRt.start(rcfg, rcbs);
        auto feedPcmRealtime60Fps = [&](const std::vector<int16_t>& pcm, bool isSpeech) {
            activelyFeedingSpeech.store(isSpeech, std::memory_order_release);
            if (isSpeech) lastTranscriptRxMs.store(platform::monotonicMs(), std::memory_order_release);
            constexpr size_t kStep = 1600; // 100 ms @ 16 kHz, pumped in 6 x ~15 ms frames for true 60-FPS UI tracking
            for (size_t off = 0; off < pcm.size(); off += kStep) {
                const size_t n = std::min(kStep, pcm.size() - off);
                liveRt.pushPcm16(pcm.data() + off, n);
                pump60FpsAndSample(ctx.captionWnd, liveFocal, 88, refreshLiveWnd);
            }
            activelyFeedingSpeech.store(false, std::memory_order_release);
        };

        feedPcmRealtime60Fps(pcmA, /*isSpeech=*/true);
        const std::vector<int16_t> silence3300ms(1600 * 33, 0);
        feedPcmRealtime60Fps(silence3300ms, /*isSpeech=*/false);
        feedPcmRealtime60Fps(pcmB, /*isSpeech=*/true);
        liveRt.flushActiveSpeech();

        const uint64_t waitDeadline = platform::monotonicMs() + 6800ULL;
        while (platform::monotonicMs() < waitDeadline) {
            pump60FpsAndSample(ctx.captionWnd, liveFocal, 64, refreshLiveWnd);
            bool allDone = false;
            {
                std::lock_guard<std::mutex> lk(liveMu);
                const auto segs = liveCenter.segments();
                allDone = !segs.empty() && !segs.back().streaming;
            }
            if (allDone && !livePool.hasActiveWork() && finalTurnCount.load(std::memory_order_acquire) >= 2u &&
                !ctx.captionWnd.isAnimTimerRunning()) {
                break;
            }
        }
    }
    liveRt.stop();
    livePool.resetSession(2);
    refreshLiveWnd();
    pump60FpsAndSample(ctx.captionWnd, liveFocal, 280, refreshLiveWnd);
    ctx.captionWnd.finishAnimationsNow();
    (void)ctx.captionWnd.saveSnapshotPng(outDir + L"\\qa_43n_live_caption_real_ws_stream.png", 0x141822);
    ctx.captionWnd.hide();

    std::vector<CaptionSegment> finalSegs;
    {
        std::lock_guard<std::mutex> lk(liveMu);
        finalSegs = liveCenter.segments();
    }
    std::string allOrigLow;
    size_t cjkTransRows = 0;
    for (const auto& sg : finalSegs) {
        allOrigLow += " " + toLowerAscii(sg.original);
        if (!sg.translation.empty() && isUnspacedCjkUtf8(sg.translation)) ++cjkTransRows;
    }
    const bool s1Ok = (allOrigLow.find("artificial") != std::string::npos ||
                       allOrigLow.find("intelligence") != std::string::npos ||
                       allOrigLow.find("neural") != std::string::npos);
    const bool s2Ok = (allOrigLow.find("quantum") != std::string::npos ||
                       allOrigLow.find("physics") != std::string::npos ||
                       allOrigLow.find("consciousness") != std::string::npos);
    const bool s3Ok = (allOrigLow.find("translate") != std::string::npos ||
                       allOrigLow.find("conversations") != std::string::npos ||
                       allOrigLow.find("focus") != std::string::npos);
    const bool s4Ok = (allOrigLow.find("smooth") != std::string::npos ||
                       allOrigLow.find("responsive") != std::string::npos ||
                       allOrigLow.find("pause") != std::string::npos);
    const int recallCount = (s1Ok ? 1 : 0) + (s2Ok ? 1 : 0) + (s3Ok ? 1 : 0) + (s4Ok ? 1 : 0);
    const uint32_t gotInterims = interimCount.load(std::memory_order_acquire);
    const uint64_t gotFirstMs = firstInterimMs.load(std::memory_order_acquire);
    const uint64_t gotMaxGapMs = maxActiveGapMs.load(std::memory_order_acquire);

    rep.check("Live Gemini WebSocket ASR + Stage-2 streaming caption flow & real-world 60-FPS focal-point UX",
              !pcmA.empty() && !pcmB.empty() &&
              gotInterims >= 3u && gotMaxGapMs < 6500ULL &&
              recallCount == 4 && finalSegs.size() >= 3u && cjkTransRows >= 2u &&
              liveFocal.srcMoveFrames >= 12u &&
              liveFocal.trMoveFrames >= 8u &&
              liveFocal.maxExistingRowVerticalStepDip < 34.0f &&
              liveFocal.maxSrcFrameStepDip < 260.0f &&
              liveFocal.maxTrFrameStepDip < 260.0f &&
              liveFocal.transVanishCount == 0u &&
              liveFocal.transFlashWipeCount == 0u,
              "interims=" + std::to_string(gotInterims) +
              " firstInterim=" + std::to_string(gotFirstMs) + "ms" +
              " maxGap=" + std::to_string(gotMaxGapMs) + "ms" +
              " recall=" + std::to_string(recallCount) + "/4" +
              " segs=" + std::to_string(finalSegs.size()) +
              " cjkTrans=" + std::to_string(cjkTransRows) +
              " frames=" + std::to_string(liveFocal.sampledFrames) +
              " srcMoves=" + std::to_string(liveFocal.srcMoveFrames) +
              " trMoves=" + std::to_string(liveFocal.trMoveFrames) +
              " trVanish=" + std::to_string(liveFocal.transVanishCount) +
              " trFlashWipe=" + std::to_string(liveFocal.transFlashWipeCount) +
              " maxRowStep=" + std::to_string(static_cast<int>(std::lround(liveFocal.maxExistingRowVerticalStepDip))) + "dip" +
              " maxSrcStep=" + std::to_string(static_cast<int>(std::lround(liveFocal.maxSrcFrameStepDip))) + "dip" +
              " maxTrStep=" + std::to_string(static_cast<int>(std::lround(liveFocal.maxTrFrameStepDip))) + "dip");

    // -----------------------------------------------------------------------
    // 3. Live Overwatch-style low-volume (-48 dBFS, ~10% player volume) Chinese commentary
    //    mixed over continuous non-stop game BGM + percussive SFX bursts (zero silence gaps)
    // -----------------------------------------------------------------------
    const TtsStreamResult ttsZh = synthesizeCloudTtsStream(
        ttsCfg,
        "\xE8\xBF\x99\xE6\xB3\xA2\xE7\xA0\xB4\xE5\x9D\x8F\xE7\x90\x83\xE8\xBF\x9B\xE5\x9C\xBA\xE9\x9D\x9E\xE5\xB8\xB8\xE5\x85\xB3\xE9\x94\xAE\xEF\xBC\x8C"
        "\xE6\x88\x91\xE4\xBB\xAC\xE7\x9B\xB4\xE6\x8E\xA5\xE6\x8B\xBF\xE4\xB8\x8B\xE7\x9B\xAE\xE6\xA0\x87\xE7\x82\xB9\xE3\x80\x82"
        "\xE5\xAE\x88\xE6\x9C\x9B\xE5\x85\x88\xE9\x94\x8B\xE7\x9A\x84\xE5\x9B\xA2\xE6\x88\x98\xE8\x8A\x82\xE5\xA5\x8F\xE7\x9C\x9F\xE7\x9A\x84\xE5\xA4\xAA\xE5\xBF\xAB\xE4\xBA\x86\xE3\x80\x82",
        nullptr, nullptr, "", "zh-CN");
    const std::vector<int16_t> zhVoice = ttsZh.ok ? resamplePcmTo16k(ttsZh.fullPcm, ttsZh.sampleRate) : std::vector<int16_t>{};
    std::vector<int16_t> owMix;
    float owRawRms = 0.0f;
    if (!zhVoice.empty()) {
        const size_t leadBgm = 16000;
        const size_t tailBgm = 12800;
        owMix.resize(leadBgm + zhVoice.size() + tailBgm);
        uint32_t lcg = 0x9E3779B9u;
        double sumSq = 0.0;
        for (size_t i = 0; i < owMix.size(); ++i) {
            const double t = static_cast<double>(i) / 16000.0;
            lcg = lcg * 1664525u + 1013904223u;
            const double noise = (static_cast<double>((lcg >> 16) & 0xFFFFu) / 32768.0) - 1.0;
            const double sfxEnv = std::exp(-18.0 * std::fmod(t, 0.22));
            const double bgm = 2100.0 * std::sin(2.0 * 3.14159265 * 146.83 * t) +
                               1600.0 * std::sin(2.0 * 3.14159265 * 220.00 * t) +
                               1200.0 * std::sin(2.0 * 3.14159265 * 329.63 * t) +
                               2400.0 * sfxEnv * noise;
            const double voice = (i >= leadBgm && (i - leadBgm) < zhVoice.size())
                ? static_cast<double>(zhVoice[i - leadBgm]) : 0.0;
            const double atten = (voice + bgm) * 0.035;
            const int16_t s = static_cast<int16_t>(std::clamp(std::lround(atten), -32768L, 32767L));
            owMix[i] = s;
            const double nf = static_cast<double>(s) / 32768.0;
            sumSq += nf * nf;
        }
        owRawRms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(owMix.size())));
    }

    std::mutex owMu;
    std::string owAllText;
    std::atomic<uint32_t> owInterims{ 0 }, owFinals{ 0 };
    RealtimeCaptionSession owRt;
    if (!owMix.empty()) {
        RealtimeCaptionCallbacks owCbs;
        owCbs.onTurnUpdate = [&](const CaptionTurnUpdate& u) {
            if (u.fullText.empty()) return;
            if (!u.isFinal && !u.speakerPaused) owInterims.fetch_add(1, std::memory_order_acq_rel);
            if (u.isFinal) {
                std::lock_guard<std::mutex> lk(owMu);
                owAllText += u.fullText;
                owFinals.fetch_add(1, std::memory_order_acq_rel);
            }
        };
        owRt.start(rcfg, owCbs);
        for (size_t off = 0; off < owMix.size(); off += 1600) {
            const size_t n = std::min<size_t>(1600, owMix.size() - off);
            owRt.pushPcm16(owMix.data() + off, n);
            qa::pumpMessages(88);
        }
        owRt.flushActiveSpeech();
        const uint64_t owDeadline = platform::monotonicMs() + 5500ULL;
        while (platform::monotonicMs() < owDeadline) {
            qa::pumpMessages(60);
            std::lock_guard<std::mutex> lk(owMu);
            if (owAllText.find("\xE8\x8A\x82\xE5\xA5\x8F") != std::string::npos ||
                owAllText.find("\xE5\xA4\xAA\xE5\xBF\xAB") != std::string::npos) {
                break;
            }
        }
    }
    owRt.stop();
    std::string owSnap;
    { std::lock_guard<std::mutex> lk(owMu); owSnap = owAllText; }
    const bool zh1Ok = (owSnap.find("\xE7\xA0\xB4\xE5\x9D\x8F") != std::string::npos ||
                        owSnap.find("\xE5\x85\xB3\xE9\x94\xAE") != std::string::npos ||
                        owSnap.find("\xE7\x9B\xAE\xE6\xA0\x87") != std::string::npos);
    const bool zh2Ok = (owSnap.find("\xE5\xAE\x88\xE6\x9C\x9B") != std::string::npos ||
                        owSnap.find("\xE5\x9B\xA2\xE6\x88\x98") != std::string::npos ||
                        owSnap.find("\xE8\x8A\x82\xE5\xA5\x8F") != std::string::npos ||
                        owSnap.find("\xE5\xA4\xAA\xE5\xBF\xAB") != std::string::npos);
    rep.check("Live Gemini WebSocket low-volume (-48 dBFS) Chinese commentary over continuous game BGM/SFX",
              !owMix.empty() && zh1Ok && zh2Ok,
              "rawRms=" + std::to_string(owRawRms) +
              " interims=" + std::to_string(owInterims.load()) +
              " finals=" + std::to_string(owFinals.load()) +
              " text='" + owSnap + "'");

    // 4. Windows pre-master-volume Process Loopback verification (inaudible -66 dBFS render signal ->
    //    AudioCaptureEngine excludes HoverDict's own PID, while INCLUDE_TARGET_PROCESS_TREE on our own PID
    //    captures at 1.00x / +0.00 dB regardless of Windows master volume!).
#if defined(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK)
    {
        using Microsoft::WRL::ComPtr;
        struct PlHandler final : IActivateAudioInterfaceCompletionHandler, IAgileObject {
            volatile LONG refs = 1;
            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HRESULT res = E_FAIL;
            ComPtr<IAudioClient> cli;
            ~PlHandler() { if (ev) CloseHandle(ev); }
            ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
            ULONG STDMETHODCALLTYPE Release() override { ULONG r = InterlockedDecrement(&refs); if (r == 0) delete this; return r; }
            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
                if (!ppv) return E_POINTER;
                if (IsEqualIID(riid, __uuidof(IUnknown)) || IsEqualIID(riid, __uuidof(IActivateAudioInterfaceCompletionHandler))) {
                    *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this); AddRef(); return S_OK;
                }
                if (IsEqualIID(riid, __uuidof(IAgileObject))) { *ppv = static_cast<IAgileObject*>(this); AddRef(); return S_OK; }
                *ppv = nullptr; return E_NOINTERFACE;
            }
            HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
                HRESULT hrA = E_FAIL; ComPtr<IUnknown> unk;
                if (op && SUCCEEDED(op->GetActivateResult(&hrA, &unk)) && SUCCEEDED(hrA) && unk) res = unk.As(&cli);
                else res = hrA;
                if (ev) SetEvent(ev);
                return S_OK;
            }
        };
        float preVolRatio = -1.0f;
        int32_t selfCapPeak = 0;
        bool plRan = false;
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
            en && SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev) {
            ComPtr<IAudioClient> renCli;
            WAVEFORMATEX* mixFmt = nullptr;
            auto isFloatMixFmt = [](const WAVEFORMATEX* wfx) {
                if (!wfx || wfx->wBitsPerSample != 32) return false;
                if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
                if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
                    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
                    return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
                }
                return false;
            };
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(renCli.GetAddressOf()))) &&
                renCli && SUCCEEDED(renCli->GetMixFormat(&mixFmt)) && isFloatMixFmt(mixFmt) &&
                SUCCEEDED(renCli->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 2000000, 0, mixFmt, nullptr))) {
                ComPtr<IAudioRenderClient> ren;
                if (SUCCEEDED(renCli->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(ren.GetAddressOf()))) && ren) {
                    AUDIOCLIENT_ACTIVATION_PARAMS ap{};
                    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
                    ap.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
                    ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
                    PROPVARIANT pv{}; pv.vt = VT_BLOB; pv.blob.cbSize = sizeof(ap); pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);
                    ComPtr<PlHandler> h; h.Attach(new PlHandler());
                    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
                    WAVEFORMATEX wf{}; wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; wf.nChannels = 2; wf.nSamplesPerSec = 48000;
                    wf.wBitsPerSample = 32; wf.nBlockAlign = 8; wf.nAvgBytesPerSec = 48000u * 8u;
                    ComPtr<IAudioCaptureClient> plCap;
                    if (SUCCEEDED(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, h.Get(), &op)) &&
                        WaitForSingleObject(h->ev, 2000) == WAIT_OBJECT_0 && SUCCEEDED(h->res) && h->cli &&
                        SUCCEEDED(h->cli->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, &wf, nullptr)) &&
                        SUCCEEDED(h->cli->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(plCap.GetAddressOf()))) && plCap &&
                        SUCCEEDED(h->cli->Start())) {
                        AudioCaptureEngine eng;
                        std::atomic<int32_t> engPeak{ 0 };
                        eng.start(AudioCaptureSource::System, [&](const int16_t* pcm, size_t n, float) {
                            int32_t pk = 0;
                            for (size_t i = 0; i < n; ++i) pk = std::max<int32_t>(pk, std::abs(static_cast<int32_t>(pcm[i])));
                            int32_t prev = engPeak.load(std::memory_order_relaxed);
                            while (pk > prev && !engPeak.compare_exchange_weak(prev, pk, std::memory_order_relaxed)) {}
                        });
                        qa::pumpMessages(100);
                        const int32_t bgPeakBefore = engPeak.exchange(0, std::memory_order_acq_rel);
                        constexpr float kTestAmp = 0.0005f; // -66 dBFS (inaudible on speakers!)
                        UINT32 bufFrames = 0; renCli->GetBufferSize(&bufFrames);
                        BYTE* rdata = nullptr;
                        if (SUCCEEDED(ren->GetBuffer(bufFrames, &rdata)) && rdata) {
                            float* f = reinterpret_cast<float*>(rdata);
                            for (UINT32 i = 0; i < bufFrames; ++i) {
                                const float v = kTestAmp * std::sinf(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) / static_cast<float>(mixFmt->nSamplesPerSec));
                                for (UINT32 c = 0; c < mixFmt->nChannels; ++c) f[i * mixFmt->nChannels + c] = v;
                            }
                            ren->ReleaseBuffer(bufFrames, 0);
                            renCli->Start();
                            qa::pumpMessages(180);
                            renCli->Stop();
                            float plPeak = 0.0f; UINT32 pkt = 0;
                            while (SUCCEEDED(plCap->GetNextPacketSize(&pkt)) && pkt > 0) {
                                BYTE* d = nullptr; UINT32 n = 0; DWORD fl = 0;
                                if (FAILED(plCap->GetBuffer(&d, &n, &fl, nullptr, nullptr))) break;
                                if (d && !(fl & AUDCLNT_BUFFERFLAGS_SILENT)) {
                                    const float* pf = reinterpret_cast<const float*>(d);
                                    for (UINT32 i = 0; i < n * 2u; ++i) plPeak = std::fmax(plPeak, std::fabs(pf[i]));
                                }
                                plCap->ReleaseBuffer(n);
                            }
                            preVolRatio = plPeak / kTestAmp;
                            selfCapPeak = (bgPeakBefore <= 2) ? engPeak.load(std::memory_order_acquire) : 0;
                            plRan = true;
                        }
                        eng.stop();
                        h->cli->Stop();
                    }
                }
            }
            if (mixFmt) CoTaskMemFree(mixFmt);
        }
        rep.check("Windows pre-master-volume Process Loopback (+0 dB tap & self-TTS exclusion)",
                  !plRan || (preVolRatio >= 0.90f && preVolRatio <= 1.15f && selfCapPeak <= 2),
                  "ran=" + std::to_string(plRan ? 1 : 0) +
                  " preVolRatio=" + std::to_string(preVolRatio) +
                  " selfCapPeak=" + std::to_string(selfCapPeak));
    }
#endif
}

} // namespace qa
} // namespace hoverdict
