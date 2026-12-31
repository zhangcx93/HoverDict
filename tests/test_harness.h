#pragma once

#include "common/fs_utils.h"
#include "common/utf8.h"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>

extern int gFailures;
extern int gAssertions;

namespace hoverdict::test_detail {

template <typename T, typename = void>
struct IsOstreamable : std::false_type {};
template <typename T>
struct IsOstreamable<T, std::void_t<decltype(std::declval<std::ostream&>() << std::declval<const T&>())>>
    : std::true_type {};

template <typename T>
std::string formatVal(const T& v) {
    using D = std::decay_t<T>;
    if constexpr (std::is_same_v<D, std::nullptr_t>) {
        return "nullptr";
    } else if constexpr (std::is_same_v<D, bool>) {
        return v ? "true" : "false";
    } else if constexpr (std::is_same_v<D, std::string> || std::is_same_v<D, std::string_view>) {
        return "\"" + std::string(v) + "\"";
    } else if constexpr (std::is_same_v<D, const char*> || std::is_same_v<D, char*>) {
        return v ? ("\"" + std::string(v) + "\"") : "nullptr";
    } else if constexpr (std::is_same_v<D, std::wstring>) {
        return "\"" + hoverdict::wideToUtf8(v) + "\"";
    } else if constexpr (std::is_same_v<D, const wchar_t*> || std::is_same_v<D, wchar_t*>) {
        return v ? ("\"" + hoverdict::wideToUtf8(v) + "\"") : "nullptr";
    } else if constexpr (std::is_same_v<D, char> || std::is_same_v<D, signed char> || std::is_same_v<D, unsigned char>) {
        return std::to_string(static_cast<int>(v));
    } else if constexpr (std::is_enum_v<D>) {
        return std::to_string(static_cast<std::underlying_type_t<D>>(v));
    } else if constexpr (IsOstreamable<D>::value) {
        std::ostringstream oss;
        oss << v;
        return oss.str();
    } else {
        return "<?>";
    }
}

} // namespace hoverdict::test_detail

#define EXPECT_TRUE(cond) do { \
    ++gAssertions; \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " expected true: " << #cond << "\n"; \
        ++gFailures; \
    } \
} while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(a, b) do { \
    ++gAssertions; \
    auto _va = (a); auto _vb = (b); \
    if (!(_va == _vb)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" << #a << ", " << #b << ")\n" \
                  << "  actual  : " << ::hoverdict::test_detail::formatVal(_va) << "\n" \
                  << "  expected: " << ::hoverdict::test_detail::formatVal(_vb) << "\n"; \
        ++gFailures; \
    } \
} while (0)

#define EXPECT_NE(a, b) do { \
    ++gAssertions; \
    auto _va = (a); auto _vb = (b); \
    if (_va == _vb) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NE(" << #a << ", " << #b << ") both=" \
                  << ::hoverdict::test_detail::formatVal(_va) << "\n"; \
        ++gFailures; \
    } \
} while (0)

#define EXPECT_NEAR(a, b, eps) do { \
    ++gAssertions; \
    auto _va = static_cast<double>(a); auto _vb = static_cast<double>(b); auto _ve = static_cast<double>(eps); \
    if (!(std::fabs(_va - _vb) <= _ve)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NEAR(" << #a << ", " << #b << ", " << #eps \
                  << ") actual=" << _va << " expected=" << _vb << "\n"; \
        ++gFailures; \
    } \
} while (0)

inline std::wstring tempTestDirW() {
    std::error_code ec;
    auto p = std::filesystem::temp_directory_path(ec);
    std::wstring w = hoverdict::pathToWide(p);
    if (!w.empty() && w.back() != L'\\' && w.back() != L'/') {
#ifdef _WIN32
        w.push_back(L'\\');
#else
        w.push_back(L'/');
#endif
    }
    return w;
}

// Structural & Source Invariants (test_codebase_invariants.cpp)
void testNonBlockingUiSourceInvariants();
void testCrossPlatformSourceInvariants();
void testStructuralCodebaseInvariants();

// Common & Platform (test_common.cpp)
void testJsonAndUtf8Invariants();
void testPlatformAndAsyncPrimitives();
void testI18nFullCatalogInvariants();
void testConfigSerializationAndMigration();
void testStartupRegistration();
void testVersionUpdaterAndRuntimeStaging();

// Offline Dictionary (test_dict.cpp)
void testLemmatizer();
void testStarDictMdxAndIndexOnlyProbes();
void testRichHtmlXdxfMdxAndFirstMatchMode();
void testDictManagerConcurrentReload();
void testHdictBuildersAndCatalog();
void testPhoneticFormattingInvariants();
void testMacSystemDictParser();

// OCR & Word Locator (test_ocr.cpp, test_word_locator.cpp)
void testOcrTokenizationAndMojibakeInvariants();
void testOcrSentenceAndParagraphExtractionInvariants();
void testSelectableTextPickerCrossPlatformInvariants();
void testCjkGlyphMatcherAndLookAlikes();
void testWordLocatorSyntheticAndRefinementInvariants();
void testWordLocatorMultilingualClearTypeInvariants();

// Input, Audio & TTS (test_input_audio.cpp, test_tts_audio.cpp)
void testHotkeyChordStateMachine();
void testRegionDragAndPopupDismissPolicy();
void testStandbyHookPredicatesAndSnapshotStore();
void testTouchpadGestureRecognizer();
void testSpeakerControllerBehavior();
void testAudioMixerAndResamplerInvariants();
void testTtsConfigRoutingAndPayloads();
void testTtsVoiceCatalogAndDemos();
void testCloudAndLocalTtsStreamingContracts();
void testCloudTtsTransientRetryAndCancel();

// UI Core & App Lookup Orchestrator (test_ui_core.cpp, test_lookup_orchestrator.cpp)
void testPopupPlacementAndTransitions();
void testThemeTypographyAndLayoutInvariants();
void testDictCardViewModelInvariants();
void testContextSenseMatchAndReelInvariants();
void testWordHighlightCoreAndContentLoss();
void testCaptureAndVlmEncoderInvariants();
void testWin32ScrollAndVsyncPacer();
void testLookupHistoryStoreAndAsyncPersistence();
void testLookupOrchestratorStateMachineInvariants();
void testHoverLookupPipelineEndToEndJourneys();

// AI Connectors, Transport, Pipeline, Highlight & Local Runtime (test_ai_*.cpp)
void testAiEndpointNormalizationAndConnectors();
void testAiPayloadBuildersAndResponseParsers();
void testAiOfficialCloudModesAndPresets();
void testAiTransportRetryDowngradeAndCaps();
void testAiTransportHedgeCancelAndPhases();
void testStreamingSseAndThinkFilterInvariants();
void testSmartCloudRoutingAndDecisions();
void testSmartCloudConcurrentPipelineInvariants();
void testAiClientSingleSplitAndMtContracts();
void testAiJsonParsingTypoAndGroundingInvariants();
void testHighlightReconciliationAndSpanInvariants();
void testBidirectionalWordAlignmentInvariants();
void testModelCatalogAndManagerInvariants();
void testHardwareAccelAndManagedLlamaContracts();
void testLocalEndpointProbeAndIdlePredicates();

// Live Caption Protocol, Reconciler, Format/VAD, Context, UI & Realtime WS (test_caption_*.cpp)
void testRealtimeWireProtocolsAndUpsampler();
void testRealtimeInterimStabilizerInvariants();
void testCaptionDeltaParsersAndLanguageRouting();
void testCaptionStage2AdapterAndPostParseParity();
void testCaptionReconcilerTurnLifecycleInvariants();
void testCaptionReconcilerModelSplitAndMergePrev();
void testCaptionReconcilerSameLanguageAndPauseMerge();
void testCaptionRoutingAndSpeculativeGate();
void testCaptionTextFormatAndGlossaryInvariants();
void testCaptionStreamAlignAndLanguageInvariants();
void testAudioCodecAndAdaptiveSpeechLeveler();
void testVadClauseChunkerAndLocalWindow();
void testCaptionContextParseAndTagNeutralization();
void testCaptionContextFormattingAndSignatures();
void testCaptionContextAccumulatorAndPromptRouting();
void testCaptionDisplayLinesAndTransStyles();
void testCaptionChromeLayoutAndWordHitInvariants();
void testCaptionFeedScrollInvariants();
void testCaptionLineRevealAndSplitMergeContinuity();
void testCaptionPresentationVSyncAndErrorState();
void testWebSocketTransportAndSessionLifecycle();
void testGeminiLiveTurnFinalityAndFailoverInvariants();
void testGeminiLiveRolloverAndTokenInvariants();
void testOpenAiRealtimeSessionInvariants();
void testCaptionTranslationPoolConcurrencyAndInvariants();
void testCaptionWorkerLifecycleAndZeroIdleThreads();
void testLocalSpeechStreamAndFallbackPipeline();
void testEventDrivenPrimitivesAndScaleDown();
void testCaptionDecoupledProtocolAndStabilizer();
void testCaptionDecoupledStreamIndependenceAndReconciler();
