#include "test_harness.h"

int gFailures = 0;

int main() {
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
    testTouchpadGestureAndCapabilities();
    testScientificIdentifiersAndSentencePreservation();
    testLookupHistoryAndFullExpandModel();

    if (gFailures == 0) {
        std::cout << "ALL HOVERDICT CORE TESTS PASSED!\n";
        return 0;
    }
    std::cerr << gFailures << " test(s) FAILED.\n";
    return 1;
}
