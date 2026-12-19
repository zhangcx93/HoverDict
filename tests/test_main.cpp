#include "test_harness.h"
#include "platform/process.h"

#ifndef _WIN32
#include <csignal>
#endif

int gFailures = 0;

int main() {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    int selfUpdateExit = 0;
    if (hoverdict::platform::tryRunSelfUpdateHelperIfRequested(selfUpdateExit)) {
        return selfUpdateExit;
    }

    testJson();
    testLemmatizer();
    testSentenceExtraction();
    testMixedCjkOcrAndHoverPrecision();
    testCjkGlyphMatcherAndLookAlikes();
    testHighlightAndLlmParsing();
    testPopupDynamicExpansionAndPrefetchDefaults();
    testStarDictAndMdxRoundTrip();
    testRealHdictIfPresent();
    testHotkeyMonitorReliability();
    testParagraphDragAndSnipHotkeys();
    testStandbyIdlePredicatesAndSnapshotStore();
    testSpeakerControllerBehavior();
    testParagraphSidePlacementAndConfig();
    testStreamingSseAndThinkFilter();
    testAsyncHttpInstantCancel();
    testModelCatalogAndManager();
    testExclusiveProvidersAndHardwareAccel();
    testTypographyInvariants();
    testLayoutEngineInvariants();
    testNonBlockingUiSourceInvariants();
    testCrossPlatformSourceInvariants();
    testStructuralCodebaseInvariants();
    testPlatformAndVlmEncoder();
    testNonBlockingRuntimeHelpers();
    testCloudApiOptimizations();
    testOllamaLocalEndToEnd();
    testI18nAndDefaults();
    testMultilingualConfigRoundTrip();
    testStartupConfigAndRegistry();
    testVersionUpdaterAndRuntimeDownloader();
    testDictDownloaderBuilders();
    testMultilingualCodeMathAndFallbackOcr();
    testMultilingualAiParsingAndHighlighting();
    testContextualUiAndNonSentenceHandling();
    testHighlightReconciliationGeneralFix();
    testBidirectionalWordAlignments();
    testWordHighlightCoreAndContentLoss();
    testLlmFallbackWordLocatorAndHighlightUpdate();
    testLlmWordHighlightRefinementAndRealFonts();
    testMultilingualOcrMojibakeAndHighlightOffsets();
    testTouchpadGestureAndCapabilities();
    testScientificIdentifiersAndSentencePreservation();
    testLookupHistoryAndFullExpandModel();
    testSmartCloudPipelineAndTts();
    testLiveCaptionPipelineAndLayout();
    testRealtimeStreamingCaptionPipeline();
    testCaptionContextWarmupAndVisualAccumulation();
    testCaptionUiPresentationAndAnimation();
    testEndToEndMultilingualUserJourneys();

    if (gFailures == 0) {
        std::cout << "ALL HOVERDICT CORE TESTS PASSED!\n";
        return 0;
    }
    std::cerr << gFailures << " test(s) FAILED.\n";
    return 1;
}
