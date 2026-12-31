#pragma once

#include "ai/local_runtime.h"
#include "ai/model_manager.h"
#include "app/lookup_orchestrator.h"
#include "caption/caption_orchestrator.h"
#include "capture/win/screen_capture_win.h"
#include "common/types.h"
#include "dict/dict_downloader.h"
#include "dict/dict_manager.h"
#include "input/hotkey_monitor.h"
#include "ocr/cjk_glyph_matcher.h"
#include "ocr/win/winrt_ocr.h"
#include "ui/win/caption_window.h"
#include "ui/win/main_window.h"
#include "ui/win/onboarding_window.h"
#include "ui/win/popup_window.h"
#include "ui/win/region_selection_overlay.h"
#include "ui/win/settings_window.h"
#include "ui/win/word_highlight_overlay.h"

#include <windows.h>
#include <functional>
#include <string>

namespace hoverdict {

struct QaAppContext {
    HINSTANCE hInst = nullptr;
    HWND ctrlHwnd = nullptr;
    const AppConfig& cfg;
    double initElapsedMs = 0.0;
    bool isSmoke = false;
    std::string qaFilter;

    ScreenCapture& capture;
    WinrtOcrEngine& ocr;
    CjkGlyphMatcher& cjkGlyphMatcher;
    DictManager& dictMgr;
    PopupWindow& popup;
    WordHighlightOverlay& wordHighlight;
    RegionSelectionOverlay& regionOverlay;
    MainWindow& mainWnd;
    HotkeyMonitor& hotkeys;
    SettingsWindow& settings;
    OnboardingWindow& onboarding;
    LocalRuntimeManager& localRuntime;
    ModelManager& modelMgr;
    DictDownloader& dictDownloader;
    LookupOrchestrator& lookup;
    CaptionOrchestrator& caption;
    CaptionWindow& captionWnd;

    std::function<size_t()> totalLoadedEntries;
    std::function<void(const AppConfig&)> applyConfig;
    std::function<void()> shutdown;
};

namespace qa {
class Reporter;
void runLiveCaptionQa(QaAppContext& ctx, Reporter& rep, const std::wstring& outDir);
} // namespace qa

int runQaSuite(QaAppContext& ctx, const std::wstring& outDir);

} // namespace hoverdict
