#pragma once

#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "app/lookup_orchestrator.h"
#include "capture/screen_capture.h"
#include "common/types.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "input/hotkey_monitor.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/winrt_ocr.h"
#include "ui/main_window.h"
#include "ui/onboarding_window.h"
#include "ui/popup_window.h"
#include "ui/settings_window.h"
#include "ui/word_highlight_overlay.h"

#include <windows.h>
#include <functional>
#include <string>

namespace hoverdict {

struct QaAppContext {
    HINSTANCE hInst = nullptr;
    HWND ctrlHwnd = nullptr;
    const AppConfig& cfg;
    double initElapsedMs = 0.0;

    ScreenCapture& capture;
    WinrtOcrEngine& ocr;
    CjkGlyphMatcher& cjkGlyphMatcher;
    DictManager& dictMgr;
    PopupWindow& popup;
    WordHighlightOverlay& wordHighlight;
    MainWindow& mainWnd;
    HotkeyMonitor& hotkeys;
    SettingsWindow& settings;
    OnboardingWindow& onboarding;
    LocalRuntimeManager& localRuntime;
    ModelManager& modelMgr;
    DictDownloader& dictDownloader;
    LookupOrchestrator& lookup;

    std::function<size_t()> totalLoadedEntries;
    std::function<void()> triggerPreviewCard;
    std::function<void()> shutdown;
};

int runQaSuite(QaAppContext& ctx, const std::wstring& outDir);

} // namespace hoverdict
