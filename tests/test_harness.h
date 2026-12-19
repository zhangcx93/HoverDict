#pragma once

#include "common/fs_utils.h"
#include "common/utf8.h"

#include <filesystem>
#include <iostream>
#include <string>

extern int gFailures;

#define EXPECT_TRUE(cond) do { \
    if (!(cond)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " expected true: " << #cond << "\n"; \
        ++gFailures; \
    } \
} while (0)

#define EXPECT_EQ(a, b) do { \
    auto _va = (a); auto _vb = (b); \
    if (!(_va == _vb)) { \
        std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " expected equal: " << #a << " vs " << #b << "\n"; \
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

// Common (test_common.cpp)
void testJson();
void testI18nAndDefaults();
void testMultilingualConfigRoundTrip();
void testStartupConfigAndRegistry();
void testVersionUpdaterAndRuntimeDownloader();

// Dict (test_dict.cpp)
void testLemmatizer();
void testStarDictAndMdxRoundTrip();
void testRealHdictIfPresent();
void testDictDownloaderBuilders();

// OCR (test_ocr.cpp, test_ocr_multilingual.cpp)
void testSentenceExtraction();
void testMixedCjkOcrAndHoverPrecision();
void testCjkGlyphMatcherAndLookAlikes();
void testMultilingualCodeMathAndFallbackOcr();
void testScientificIdentifiersAndSentencePreservation();

// AI & Runtime (test_ai_highlight.cpp, test_ai_runtime.cpp, test_ollama.cpp)
void testHighlightAndLlmParsing();
void testMultilingualAiParsingAndHighlighting();
void testContextualUiAndNonSentenceHandling();
void testHighlightReconciliationGeneralFix();
void testBidirectionalWordAlignments();
void testAsyncHttpInstantCancel();
void testModelCatalogAndManager();
void testExclusiveProvidersAndHardwareAccel();
void testNonBlockingRuntimeHelpers();
void testCloudApiOptimizations();
void testOllamaLocalEndToEnd();

// Input, Audio & UI Core (test_input_audio.cpp, test_ui_core.cpp)
void testHotkeyMonitorReliability();
void testParagraphDragAndSnipHotkeys();
void testStandbyIdlePredicatesAndSnapshotStore();
void testSpeakerControllerBehavior();
void testPopupDynamicExpansionAndPrefetchDefaults();
void testParagraphSidePlacementAndConfig();
void testTypographyInvariants();
void testLayoutEngineInvariants();
void testNonBlockingUiSourceInvariants();
void testCrossPlatformSourceInvariants();
void testStructuralCodebaseInvariants();
void testPlatformAndVlmEncoder();
void testWordHighlightCoreAndContentLoss();
void testLlmFallbackWordLocatorAndHighlightUpdate();
void testLlmWordHighlightRefinementAndRealFonts();
void testMultilingualOcrMojibakeAndHighlightOffsets();
void testTouchpadGestureAndCapabilities();
void testStreamingSseAndThinkFilter();
void testLookupHistoryAndFullExpandModel();
void testSmartCloudPipelineAndTts();
void testLiveCaptionPipelineAndLayout();
void testRealtimeStreamingCaptionPipeline();
void testCaptionContextWarmupAndVisualAccumulation();
void testCaptionUiPresentationAndAnimation();
void testEndToEndMultilingualUserJourneys();
