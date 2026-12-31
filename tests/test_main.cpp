#include "test_harness.h"
#include "platform/process.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <vector>

#ifndef _WIN32
#include <csignal>
#endif

int gFailures = 0;
int gAssertions = 0;

namespace {

struct SuiteEntry {
    const char* name;
    void (*fn)();
};

#define HOVERDICT_SUITE(fn) { #fn, &fn }

std::vector<std::string> splitCsvLower(const std::string& raw) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= raw.size()) {
        size_t sep = raw.find_first_of(",|", start);
        if (sep == std::string::npos) sep = raw.size();
        std::string item = hoverdict::toLowerAscii(hoverdict::trimAscii(raw.substr(start, sep - start)));
        if (!item.empty()) out.push_back(std::move(item));
        start = sep + 1;
    }
    return out;
}

bool matchesAnySubstring(const std::string& lowerName, const std::vector<std::string>& needles) {
    for (const auto& n : needles) {
        if (lowerName.find(n) != std::string::npos) return true;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    int selfUpdateExit = 0;
    if (hoverdict::platform::tryRunSelfUpdateHelperIfRequested(selfUpdateExit)) {
        return selfUpdateExit;
    }

    const SuiteEntry kSuites[] = {
        // Codebase & Anti-Stacking Gates (run first to fail fast on structural regressions)
        HOVERDICT_SUITE(testNonBlockingUiSourceInvariants),
        HOVERDICT_SUITE(testCrossPlatformSourceInvariants),
        HOVERDICT_SUITE(testStructuralCodebaseInvariants),

        // Common & Platform
        HOVERDICT_SUITE(testJsonAndUtf8Invariants),
        HOVERDICT_SUITE(testPlatformAndAsyncPrimitives),
        HOVERDICT_SUITE(testI18nFullCatalogInvariants),
        HOVERDICT_SUITE(testConfigSerializationAndMigration),
        HOVERDICT_SUITE(testStartupRegistration),
        HOVERDICT_SUITE(testVersionUpdaterAndRuntimeStaging),

        // Offline Dictionary
        HOVERDICT_SUITE(testLemmatizer),
        HOVERDICT_SUITE(testStarDictMdxAndIndexOnlyProbes),
        HOVERDICT_SUITE(testRichHtmlXdxfMdxAndFirstMatchMode),
        HOVERDICT_SUITE(testDictManagerConcurrentReload),
        HOVERDICT_SUITE(testHdictBuildersAndCatalog),
        HOVERDICT_SUITE(testPhoneticFormattingInvariants),
        HOVERDICT_SUITE(testMacSystemDictParser),

        // OCR & Word Locator
        HOVERDICT_SUITE(testOcrTokenizationAndMojibakeInvariants),
        HOVERDICT_SUITE(testOcrSentenceAndParagraphExtractionInvariants),
        HOVERDICT_SUITE(testSelectableTextPickerCrossPlatformInvariants),
        HOVERDICT_SUITE(testCjkGlyphMatcherAndLookAlikes),
        HOVERDICT_SUITE(testWordLocatorSyntheticAndRefinementInvariants),
        HOVERDICT_SUITE(testWordLocatorMultilingualClearTypeInvariants),

        // Input, Audio & TTS
        HOVERDICT_SUITE(testHotkeyChordStateMachine),
        HOVERDICT_SUITE(testRegionDragAndPopupDismissPolicy),
        HOVERDICT_SUITE(testStandbyHookPredicatesAndSnapshotStore),
        HOVERDICT_SUITE(testTouchpadGestureRecognizer),
        HOVERDICT_SUITE(testSpeakerControllerBehavior),
        HOVERDICT_SUITE(testAudioMixerAndResamplerInvariants),
        HOVERDICT_SUITE(testTtsConfigRoutingAndPayloads),
        HOVERDICT_SUITE(testTtsVoiceCatalogAndDemos),
        HOVERDICT_SUITE(testCloudAndLocalTtsStreamingContracts),
        HOVERDICT_SUITE(testCloudTtsTransientRetryAndCancel),

        // UI Core & App Lookup Orchestrator
        HOVERDICT_SUITE(testPopupPlacementAndTransitions),
        HOVERDICT_SUITE(testThemeTypographyAndLayoutInvariants),
        HOVERDICT_SUITE(testDictCardViewModelInvariants),
        HOVERDICT_SUITE(testContextSenseMatchAndReelInvariants),
        HOVERDICT_SUITE(testWordHighlightCoreAndContentLoss),
        HOVERDICT_SUITE(testCaptureAndVlmEncoderInvariants),
        HOVERDICT_SUITE(testWin32ScrollAndVsyncPacer),
        HOVERDICT_SUITE(testLookupHistoryStoreAndAsyncPersistence),
        HOVERDICT_SUITE(testLookupOrchestratorStateMachineInvariants),
        HOVERDICT_SUITE(testHoverLookupPipelineEndToEndJourneys),

        // AI Connectors, Transport, Pipeline, Highlight & Local Runtime
        HOVERDICT_SUITE(testAiEndpointNormalizationAndConnectors),
        HOVERDICT_SUITE(testAiPayloadBuildersAndResponseParsers),
        HOVERDICT_SUITE(testAiOfficialCloudModesAndPresets),
        HOVERDICT_SUITE(testAiTransportRetryDowngradeAndCaps),
        HOVERDICT_SUITE(testAiTransportHedgeCancelAndPhases),
        HOVERDICT_SUITE(testStreamingSseAndThinkFilterInvariants),
        HOVERDICT_SUITE(testSmartCloudRoutingAndDecisions),
        HOVERDICT_SUITE(testSmartCloudConcurrentPipelineInvariants),
        HOVERDICT_SUITE(testAiClientSingleSplitAndMtContracts),
        HOVERDICT_SUITE(testAiJsonParsingTypoAndGroundingInvariants),
        HOVERDICT_SUITE(testHighlightReconciliationAndSpanInvariants),
        HOVERDICT_SUITE(testBidirectionalWordAlignmentInvariants),
        HOVERDICT_SUITE(testModelCatalogAndManagerInvariants),
        HOVERDICT_SUITE(testHardwareAccelAndManagedLlamaContracts),
        HOVERDICT_SUITE(testLocalEndpointProbeAndIdlePredicates),

        // Live Caption Protocol, Reconciler, Format/VAD, Context, UI & Realtime WS
        HOVERDICT_SUITE(testRealtimeWireProtocolsAndUpsampler),
        HOVERDICT_SUITE(testRealtimeInterimStabilizerInvariants),
        HOVERDICT_SUITE(testCaptionDeltaParsersAndLanguageRouting),
        HOVERDICT_SUITE(testCaptionStage2AdapterAndPostParseParity),
        HOVERDICT_SUITE(testCaptionReconcilerTurnLifecycleInvariants),
        HOVERDICT_SUITE(testCaptionReconcilerModelSplitAndMergePrev),
        HOVERDICT_SUITE(testCaptionReconcilerSameLanguageAndPauseMerge),
        HOVERDICT_SUITE(testCaptionRoutingAndSpeculativeGate),
        HOVERDICT_SUITE(testCaptionTextFormatAndGlossaryInvariants),
        HOVERDICT_SUITE(testCaptionStreamAlignAndLanguageInvariants),
        HOVERDICT_SUITE(testAudioCodecAndAdaptiveSpeechLeveler),
        HOVERDICT_SUITE(testVadClauseChunkerAndLocalWindow),
        HOVERDICT_SUITE(testCaptionContextParseAndTagNeutralization),
        HOVERDICT_SUITE(testCaptionContextFormattingAndSignatures),
        HOVERDICT_SUITE(testCaptionContextAccumulatorAndPromptRouting),
        HOVERDICT_SUITE(testCaptionDisplayLinesAndTransStyles),
        HOVERDICT_SUITE(testCaptionChromeLayoutAndWordHitInvariants),
        HOVERDICT_SUITE(testCaptionFeedScrollInvariants),
        HOVERDICT_SUITE(testCaptionLineRevealAndSplitMergeContinuity),
        HOVERDICT_SUITE(testCaptionPresentationVSyncAndErrorState),
        HOVERDICT_SUITE(testWebSocketTransportAndSessionLifecycle),
        HOVERDICT_SUITE(testGeminiLiveTurnFinalityAndFailoverInvariants),
        HOVERDICT_SUITE(testGeminiLiveRolloverAndTokenInvariants),
        HOVERDICT_SUITE(testOpenAiRealtimeSessionInvariants),
        HOVERDICT_SUITE(testCaptionTranslationPoolConcurrencyAndInvariants),
        HOVERDICT_SUITE(testCaptionWorkerLifecycleAndZeroIdleThreads),
        HOVERDICT_SUITE(testLocalSpeechStreamAndFallbackPipeline),
        HOVERDICT_SUITE(testEventDrivenPrimitivesAndScaleDown),
    };

    std::vector<std::string> includeFilters;
    std::vector<std::string> excludeFilters;
    bool listOnly = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--list") {
            listOnly = true;
        } else if (arg.rfind("--filter=", 0) == 0) {
            auto v = splitCsvLower(arg.substr(9));
            includeFilters.insert(includeFilters.end(), v.begin(), v.end());
        } else if (arg == "--filter" && i + 1 < argc) {
            auto v = splitCsvLower(argv[++i]);
            includeFilters.insert(includeFilters.end(), v.begin(), v.end());
        } else if (arg.rfind("--exclude=", 0) == 0) {
            auto v = splitCsvLower(arg.substr(10));
            excludeFilters.insert(excludeFilters.end(), v.begin(), v.end());
        }
    }

    if (listOnly) {
        for (const auto& s : kSuites) std::cout << s.name << "\n";
        return 0;
    }

    struct TimingRow { const char* name; double ms; int checks; };
    std::vector<TimingRow> timings;
    int ranSuites = 0;

    for (const auto& s : kSuites) {
        const std::string low = hoverdict::toLowerAscii(s.name);
        if (!includeFilters.empty() && !matchesAnySubstring(low, includeFilters)) continue;
        if (!excludeFilters.empty() && matchesAnySubstring(low, excludeFilters)) continue;

        ++ranSuites;
        const int failsBefore = gFailures;
        const int assertsBefore = gAssertions;
        const auto t0 = std::chrono::steady_clock::now();
        s.fn();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const int checks = gAssertions - assertsBefore;
        const int newFails = gFailures - failsBefore;
        timings.push_back({ s.name, ms, checks });

        if (newFails > 0) {
            std::cerr << "[FAIL] " << s.name << " (+" << newFails << " failure(s), "
                      << std::fixed << std::setprecision(1) << ms << " ms)\n";
        } else if (!includeFilters.empty()) {
            std::cout << "[PASS] " << s.name << " (" << checks << " checks, "
                      << std::fixed << std::setprecision(1) << ms << " ms)\n";
        }
    }

    if (ranSuites == 0) {
        std::cerr << "[FAIL] No test suites matched --filter.\n";
        return 1;
    }

    std::sort(timings.begin(), timings.end(), [](const TimingRow& a, const TimingRow& b) { return a.ms > b.ms; });
    std::cout << "Ran " << ranSuites << " suite(s), " << gAssertions << " assertion(s). Slowest:";
    for (size_t i = 0; i < std::min<size_t>(5, timings.size()); ++i) {
        std::cout << " " << timings[i].name << "=" << std::fixed << std::setprecision(0) << timings[i].ms << "ms";
    }
    std::cout << "\n";

    if (gFailures == 0) {
        std::cout << "ALL HOVERDICT CORE TESTS PASSED!\n";
        return 0;
    }
    std::cerr << gFailures << " test(s) FAILED.\n";
    return 1;
}
