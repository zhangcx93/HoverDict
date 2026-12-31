#include "ui/win/settings_window.h"
#include "ui/win/settings/dict_catalog_dialog.h"
#include "ui/win/settings/model_library_dialog.h"
#include "ui/settings_presets.h"
#include "platform/win/win32_window_utils.h"
#include "common/utf8.h"

#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace hoverdict {

using namespace settings_ui;

namespace {
constexpr wchar_t kSettingsClass[] = L"HoverDict_SettingsWndV4";
constexpr UINT WM_APP_SETTINGS_VSYNC = WM_APP + 53;
} // namespace

// =============================================================================
// Lifecycle & public controls
// =============================================================================

SettingsWindow::SettingsWindow() = default;

SettingsWindow::~SettingsWindow() {
    close();
    waitForBackgroundTasks();
    appIcons_.reset();
}

void SettingsWindow::waitForBackgroundTasks() {
    if (modelLibDlg_) modelLibDlg_->waitForBackgroundTasks();
    if (dictDlg_) dictDlg_->waitForBackgroundTasks();
    asyncTasks_.joinAll();
}

HWND SettingsWindow::modelLibraryDialogHwnd() const { return modelLibDlg_ ? modelLibDlg_->hwnd() : nullptr; }
float SettingsWindow::modelLibraryDialogDpiScaleForQa() const { return modelLibDlg_ ? modelLibDlg_->dpiScale() : 0.0f; }
HWND SettingsWindow::dictCatalogDialogHwnd() const { return dictDlg_ ? dictDlg_->hwnd() : nullptr; }

void SettingsWindow::closeAllChildDialogs() {
    if (modelLibDlg_) {
        modelLibDlg_->close();
        asyncTasks_.adoptFrom(modelLibDlg_->taskGroup());
        modelLibDlg_.reset();
    }
    if (dictDlg_) {
        dictDlg_->close();
        asyncTasks_.adoptFrom(dictDlg_->taskGroup());
        dictDlg_.reset();
    }
}

void SettingsWindow::releaseIdleResources() {
    stopAnimPacer();
    vsyncPacer_.shutdown();
    vsyncReady_ = false;
    hoverPaintPending_ = false;
    surface_.release();
    appIcons_.reset();
    editHost_.resetResources();
    installedModels_.clear();
    installedModels_.shrink_to_fit();
    dicts_.clear();
    dicts_.shrink_to_fit();
    targets_.clear();
    targets_.shrink_to_fit();
    std::wstring{}.swap(aboutLay_.changelogText);
}

void SettingsWindow::close() {
    stopVoicePreview();
    closeAllChildDialogs();
    detachAllObservers();
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    asyncTasks_.reapFinished();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    releaseIdleResources();
}

void SettingsWindow::startAnimPacer() {
    if (!hwnd_ || !vsyncReady_ || animRunning_ || IsIconic(hwnd_)) return;
    lastAnimTick_ = std::chrono::steady_clock::now();
    vsyncPacer_.setActive(true);
    animRunning_ = true;
}

void SettingsWindow::stopAnimPacer() {
    if (!animRunning_) return;
    vsyncPacer_.setActive(false);
    animRunning_ = false;
}

void SettingsWindow::requestHoverRepaint() {
    if (!hwnd_) return;
    if (vsyncReady_ && !animRunning_) {
        hoverPaintPending_ = true;
        vsyncPacer_.requestSingleFrame();
    } else if (!vsyncReady_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::tickAnimation() {
    if (!hwnd_ || IsIconic(hwnd_)) { stopAnimPacer(); return; }
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - lastAnimTick_).count(), 0.0005f, 0.05f);
    lastAnimTick_ = now;

    const float eps = 0.35f / std::max(1.0f, dpiScale_);
    const float blend = 1.0f - std::exp(-30.0f * dt);
    targetScrollY_ = std::clamp(targetScrollY_, 0.0f, maxScrollY_);
    bool keepRunning = false;
    if (std::fabs(targetScrollY_ - scrollY_) > eps) {
        scrollY_ += (targetScrollY_ - scrollY_) * blend;
        if (std::fabs(targetScrollY_ - scrollY_) > eps) keepRunning = true;
        else scrollY_ = targetScrollY_;
    } else {
        scrollY_ = targetScrollY_;
    }
    hoverPaintPending_ = false;
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
    if (!keepRunning) stopAnimPacer();
}

void SettingsWindow::relayoutAndRepaint() {
    if (!hwnd_) return;
    computeLayout();
    targetScrollY_ = std::clamp(targetScrollY_, 0.0f, maxScrollY_);
    if (!animRunning_) scrollY_ = targetScrollY_;
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::selectTab(int tabIndex) {
    if (tabIndex < 0 || tabIndex > 4) return;
    activeTab_ = static_cast<Tab>(tabIndex);
    dropdown_.close();
    stopAnimPacer();
    scrollY_ = targetScrollY_ = 0.0f;
    if (activeTab_ == Tab::AiSetup) refreshInstalledModels();
    if (activeTab_ == Tab::Languages || activeTab_ == Tab::AiSetup) {
        if (!osSystemVoicesLoaded_) startSystemVoicesScan();
    }
    relayoutAndRepaint();
}

void SettingsWindow::selectProviderForQa(int providerIndex) {
    if (providerIndex >= 0 && providerIndex <= 3) {
        handleClickTarget({ ACT_SELECT_PROVIDER, providerIndex });
    }
}

void SettingsWindow::selectCloudModeForQa(int modeIndex) {
    if (modeIndex >= 0 && modeIndex <= 3) {
        handleClickTarget({ ACT_CLOUD_MODE_SEG, modeIndex });
    }
}

void SettingsWindow::openModelLibraryModalForQa(bool open) {
    if (open) openModelLibraryDialog();
    else if (modelLibDlg_) {
        modelLibDlg_->close();
        asyncTasks_.adoptFrom(modelLibDlg_->taskGroup());
        modelLibDlg_.reset();
    }
}

void SettingsWindow::selectModelLibrarySubTabForQa(int subTab) {
    if (modelLibDlg_ && modelLibDlg_->isOpen()) {
        modelLibDlg_->selectSubTabForQa(subTab);
    }
}

void SettingsWindow::openDictCatalogModalForQa(bool open) {
    if (open) openDictCatalogDialog();
    else if (dictDlg_) {
        dictDlg_->close();
        asyncTasks_.adoptFrom(dictDlg_->taskGroup());
        dictDlg_.reset();
    }
}

bool SettingsWindow::clickSaveForQa() {
    if (!hasPendingChanges()) return false;
    handleClickTarget({ ACT_SAVE });
    return true;
}

void SettingsWindow::toggleAutoReadForQa() { handleClickTarget({ ACT_TOGGLE_AUTOREAD }); }
void SettingsWindow::toggleLaunchAtStartupForQa() { handleClickTarget({ ACT_TOGGLE_LAUNCH_STARTUP }); }
void SettingsWindow::toggleStartMinimizedForQa() { handleClickTarget({ ACT_TOGGLE_START_MINIMIZED }); }
void SettingsWindow::toggleHistoryEnabledForQa() { handleClickTarget({ ACT_TOGGLE_HISTORY }); }

void SettingsWindow::updateThemeVisuals() {
    std::string pref = (themeIdx_ == 1) ? "dark" : (themeIdx_ == 2 ? "light" : "auto");
    dark_ = ui::resolveDarkTheme(pref);
    editHost_.updateTheme(dark_);
    dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
    if (hwnd_) {
        ui::applyWindowTheme(hwnd_, dark_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::show(HINSTANCE hInst,
                          HWND owner,
                          const AppConfig& currentCfg,
                          ModelManager* modelMgr,
                          ApplyCallback onApply,
                          BeforeDeleteCallback onBeforeDelete,
                          DictDownloader* dictDownloader,
                          OpenOnboardingCallback onOpenOnboarding,
                          UpdateManager* updateMgr,
                          ApplyUpdateRestartCallback onApplyUpdateAndRestart,
                          int initialTab) {
    if (hwnd_) {
        syncRuntimeState(currentCfg);
        if (initialTab >= 0 && initialTab <= 4) selectTab(initialTab);
        if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
        SetForegroundWindow(hwnd_);
        return;
    }

    hInst_ = hInst;
    savedCfg_ = currentCfg;
    syncCloudProfilesOnLoad(savedCfg_);
    workingCfg_ = savedCfg_;
    uiLang_ = resolveUiLanguage(currentCfg.uiLanguage);
    onApply_ = std::move(onApply);
    onBeforeDelete_ = std::move(onBeforeDelete);
    dictDownloader_ = dictDownloader;
    onOpenOnboarding_ = std::move(onOpenOnboarding);
    updateMgr_ = updateMgr;
    onApplyUpdateAndRestart_ = std::move(onApplyUpdateAndRestart);
    dictDlSnap_ = dictDownloader_ ? dictDownloader_->downloadState() : DictDownloadSnapshot{};
    if (updateMgr_) {
        updateSnap_ = updateMgr_->snapshot();
    } else {
        UpdateManager fallback;
        updateSnap_ = fallback.snapshot();
    }

    if (modelMgr) {
        modelMgr_ = modelMgr;
        ownedModelMgr_.reset();
    } else {
        ownedModelMgr_ = std::make_unique<ModelManager>();
        modelMgr_ = ownedModelMgr_.get();
    }

    activeTab_ = (initialTab >= 0 && initialTab <= 4) ? static_cast<Tab>(initialTab) : Tab::General;
    dropdown_.close();
    scrollY_ = targetScrollY_ = 0.0f;
    hoverPaintPending_ = false;
    lastMouseClientPx_ = { -99999, -99999 };
    hoveredTargetIdx_ = -1;
    trackingMouseLeave_ = false;
    chrome_.clearCaptionHover(true);
    builtinStatusText_.clear();  builtinStatusKind_ = 0;
    externalStatusText_.clear(); externalStatusKind_ = 0;
    cloudStatusText_.clear();    cloudStatusKind_ = 0;
    footerNotice_.clear();       footerNoticeKind_ = 0;
    suppressEditChange_ = false;
    deletedActiveModel_ = false;
    userPickedBuiltinModel_ = false;
    dirtyCacheValid_ = false;
    previewPlaying_ = false;
    previewLoading_ = false;
    previewVoiceId_.clear();
    hwInv_ = {};
    dlSnap_ = modelMgr_->downloadState();

    if (!surface_.init(uiLang_)) return;
    surface_.setUiLanguage(uiLang_);
    if (!appIcons_.bigIcon && !appIcons_.smallIcon) appIcons_.load(hInst_);

    mailbox_ = std::make_shared<AsyncMailbox<AsyncMsg>>(WM_APP_SETTINGS_ASYNC);
    rebindModelManagerObserver();
    rebindDictDownloaderObserver();
    rebindUpdateManagerObserver();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = ui::windowThunk<SettingsWindow, &SettingsWindow::hwnd_, &SettingsWindow::handleMessage>;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSettingsClass;
    applyAppIconToWndClass(wc, hInst);
    RegisterClassExW(&wc);

    HMONITOR hMon = (owner && IsWindow(owner))
        ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
        : ui::monitorForCursor(false);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    UINT monDpi = std::max<UINT>(96, platform::win32::queryMonitorDpi(hMon));
    dpiScale_ = ui::dpiToScale(monDpi);
    int monW = mi.rcWork.right - mi.rcWork.left;
    int monH = mi.rcWork.bottom - mi.rcWork.top;
    int clientW = std::min(static_cast<int>(std::round(980.0f * dpiScale_)), std::max(720, monW - 72));
    int clientH = std::min(static_cast<int>(std::round(772.0f * dpiScale_)), std::max(580, monH - 64));

    SIZE outer = ui::CustomWindowChrome::outerSizeForClient(clientW, clientH, monDpi);
    POINT pos = ui::centerWindowOnMonitor(hMon, outer.cx, outer.cy);

    std::wstring wndTitle = trW(uiLang_, StrId::SetWindowTitle);
    hwnd_ = CreateWindowExW(0, kSettingsClass, wndTitle.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                            pos.x, pos.y, outer.cx, outer.cy, nullptr, nullptr, hInst, this);
    if (hwnd_) {
        vsyncReady_ = vsyncPacer_.start(hwnd_, WM_APP_SETTINGS_VSYNC);
        if (vsyncReady_) vsyncPacer_.updateTargetMonitor(hwnd_);
        if (mailbox_) mailbox_->attach(hwnd_);
        appIcons_.applyTo(hwnd_);
        chrome_.attach(hwnd_);
        updateThemeVisuals();
        relayoutAndRepaint();
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
        startHardwareProbe();
        if (activeTab_ == Tab::Languages || activeTab_ == Tab::AiSetup) startSystemVoicesScan();
    }
}

void SettingsWindow::createEditControls() {
    struct Spec { HWND* slot; int id; DWORD style; const wchar_t* cue; };
    const Spec specs[] = {
        { &edHoldMs_,        IDE_HOLD_MS,         ES_NUMBER,   L"200" },
        { &edExtEndpoint_,   IDE_EXT_ENDPOINT,    0,           L"http://127.0.0.1:11434/v1/chat/completions" },
        { &edExtModel_,      IDE_EXT_MODEL,       0,           L"e.g. qwen2.5vl:3b" },
        { &edExtTransEp_,    IDE_EXT_TRANS_EP,    0,           L"" },
        { &edExtTransModel_, IDE_EXT_TRANS_MODEL, 0,           L"" },
        { &edExtApiKey_,     IDE_EXT_KEY,         ES_PASSWORD, L"" },
        { &edExtAsrEp_,      IDE_EXT_ASR_ENDPOINT, 0,          L"" },
        { &edExtAsrModel_,   IDE_EXT_ASR_MODEL,   0,           L"" },
        { &edExtTtsEp_,      IDE_EXT_TTS_ENDPOINT, 0,          L"" },
        { &edExtTtsModel_,   IDE_EXT_TTS_MODEL,   0,           L"" },
        { &edExtTtsVoice_,   IDE_EXT_TTS_VOICE,   0,           L"" },
        { &edCloudEndpoint_,      IDE_CLOUD_ENDPOINT,       0,           L"https://api.openai.com/v1/chat/completions" },
        { &edCloudModel_,         IDE_CLOUD_MODEL,          0,           L"gpt-4o-mini" },
        { &edCloudApiKey_,        IDE_CLOUD_KEY,            ES_PASSWORD, L"sk-..." },
        { &edCloudTransModel_,    IDE_CLOUD_TRANS_MODEL,    0,           L"" },
        { &edCloudDecisionModel_, IDE_CLOUD_DECISION_MODEL, 0,           L"" },
        { &edTtsCloudModel_,      IDE_TTS_CLOUD_MODEL,      0,           L"" },
        { &edTtsCloudVoice_,      IDE_TTS_CLOUD_VOICE,      0,           L"Kore" }
    };
    for (const auto& s : specs) *s.slot = editHost_.createEdit(s.id, s.style, s.cue);
    updateEditCueBanners();
}

void SettingsWindow::updateEditCueBanners() {
    editHost_.setCue(edExtTransEp_,         trW(uiLang_, StrId::CueExtTransEp));
    editHost_.setCue(edExtTransModel_,      trW(uiLang_, StrId::CueExtTransModel));
    editHost_.setCue(edExtApiKey_,          trW(uiLang_, StrId::CueOptional));
    editHost_.setCue(edExtAsrEp_,           trW(uiLang_, StrId::CueExtAsrEp));
    editHost_.setCue(edExtAsrModel_,        trW(uiLang_, StrId::CueExtAsrModel));
    editHost_.setCue(edExtTtsEp_,           trW(uiLang_, StrId::CueExtTtsEp));
    editHost_.setCue(edExtTtsModel_,        trW(uiLang_, StrId::CueExtTtsModel));
    editHost_.setCue(edExtTtsVoice_,        trW(uiLang_, StrId::CueExtTtsVoice));
    editHost_.setCue(edCloudTransModel_,    trW(uiLang_, StrId::CueCloudTransModel));
    editHost_.setCue(edCloudDecisionModel_, trW(uiLang_, StrId::CueCloudDecisionModel));
    editHost_.setCue(edTtsCloudModel_,      trW(uiLang_, StrId::CueTtsCloudModel));
    updateCloudApiKeyCue();
}

void SettingsWindow::updateCloudApiKeyCue() {
    if (cloudApiMode_ == CloudApiMode::GeminiOfficial) {
        editHost_.setCue(edCloudApiKey_, L"AIza...");
        editHost_.setCue(edTtsCloudVoice_, L"Kore");
    } else if (cloudApiMode_ == CloudApiMode::BailianOfficial) {
        editHost_.setCue(edCloudApiKey_, L"sk-...");
        editHost_.setCue(edTtsCloudVoice_, L"longanlingxin_v3.1");
    } else if (cloudApiMode_ == CloudApiMode::OpenAiOfficial) {
        editHost_.setCue(edCloudApiKey_, L"sk-...");
        editHost_.setCue(edTtsCloudVoice_, L"coral");
    } else {
        editHost_.setCue(edCloudApiKey_, L"sk-...");
        editHost_.setCue(edTtsCloudVoice_, L"Kore");
    }
}

void SettingsWindow::destroyEditControls() {
    editHost_.destroyEdits();
    edHoldMs_ = edExtEndpoint_ = edExtModel_ = edExtTransEp_ = edExtTransModel_ = edExtApiKey_ = nullptr;
    edExtAsrEp_ = edExtAsrModel_ = edExtTtsEp_ = edExtTtsModel_ = edExtTtsVoice_ = nullptr;
    edCloudEndpoint_ = edCloudModel_ = edCloudApiKey_ = edCloudTransModel_ = edCloudDecisionModel_ = nullptr;
    edTtsCloudModel_ = edTtsCloudVoice_ = nullptr;
}

// =============================================================================
// Shared target helpers
// =============================================================================

void SettingsWindow::addTarget(int kind, const RectF& r, bool sticky, int idx, std::string arg) {
    targets_.push_back({ kind, idx, std::move(arg), r, sticky });
}

bool SettingsWindow::isTargetEnabled(const ClickTarget& ct) const {
    return (ct.kind != ACT_SAVE) || hasPendingChanges();
}

bool SettingsWindow::isTargetHovered(int kind, int idx, const std::string& arg) const {
    if (hoveredTargetIdx_ < 0 || hoveredTargetIdx_ >= static_cast<int>(targets_.size())) return false;
    const auto& t = targets_[hoveredTargetIdx_];
    return t.kind == kind && (idx < 0 || t.index == idx) && (arg.empty() || t.strArg == arg);
}

std::vector<ui::SegmentItem> SettingsWindow::collectSegments(int actionKind, int count) const {
    std::vector<ui::SegmentItem> items(static_cast<size_t>(std::max(0, count)));
    for (const auto& t : targets_) {
        if (t.kind == actionKind && t.index >= 0 && t.index < count) {
            items[t.index] = { t.rect, isTargetHovered(actionKind, t.index) };
        }
    }
    return items;
}

// =============================================================================
// Native child modal dialogs
// =============================================================================

void SettingsWindow::onModelsChangedFromLibrary(const std::string& deletedModelId) {
    if (!deletedModelId.empty()) {
        std::string prevVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_) : savedCfg_.ai.activeVisionModelId;
        std::string prevTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;
        if (deletedModelId == prevVid || deletedModelId == prevTid ||
            deletedModelId == savedCfg_.ai.activeVisionModelId ||
            deletedModelId == savedCfg_.ai.activeTranslateModelId ||
            deletedModelId == savedCfg_.ai.activeSpeechModelId ||
            deletedModelId == savedCfg_.ai.activeTtsModelId) {
            deletedActiveModel_ = true;
        }
        if (selectedVisionId_ == deletedModelId) selectedVisionId_.clear();
        if (selectedTranslateId_ == deletedModelId) selectedTranslateId_.clear();
        if (selectedSpeechId_ == deletedModelId) selectedSpeechId_.clear();
        if (selectedTtsId_ == deletedModelId) selectedTtsId_.clear();
    }
    refreshInstalledModels();
    if (selectedVisionId_.empty()) {
        for (const auto& inst : installedModels_) {
            if (inst.hasVision()) { selectedVisionId_ = inst.id; break; }
        }
    }
    if (activeProvider_ == AiProvider::BuiltinLocal) applyBuiltinSelectionToWorkingConfig();
    invalidateDirtyCache();
    relayoutAndRepaint();
}

void SettingsWindow::openModelLibraryDialog() {
    closeDropdown();
    if (!hwnd_ || !modelMgr_) return;
    if (modelLibDlg_ && modelLibDlg_->isOpen()) { SetForegroundWindow(modelLibDlg_->hwnd()); return; }
    if (modelLibDlg_) {
        modelLibDlg_->close();
        asyncTasks_.adoptFrom(modelLibDlg_->taskGroup());
        modelLibDlg_.reset();
    }

    auto settingsMb = mailbox_;
    modelLibDlg_ = std::make_unique<ModelLibraryDialog>();
    modelLibDlg_->show(
        hInst_, hwnd_, dark_, uiLang_, modelMgr_, savedCfg_,
        workingCfg_.ai.hfMirrorUrl, workingCfg_.ai.hfToken,
        [this](const std::string& deletedModelId) {
            onModelsChangedFromLibrary(deletedModelId);
        },
        [this](const std::string& mirrorUrl) {
            workingCfg_.ai.hfMirrorUrl = mirrorUrl;
            footerNotice_.clear();
            invalidateDirtyCache();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        },
        onBeforeDelete_,
        [this]() {
            rebindModelManagerObserver();
            if (modelMgr_) dlSnap_ = modelMgr_->downloadState();
            refreshInstalledModels();
            invalidateDirtyCache();
            relayoutAndRepaint();
        },
        [settingsMb](const std::string& deletedModelId) {
            if (!settingsMb || settingsMb->isCancelled()) return;
            AsyncMsg m;
            m.type = AsyncMsg::Type::ModelDeleted;
            m.ok = true;
            m.text = deletedModelId;
            settingsMb->post(std::move(m));
        });
}

void SettingsWindow::openDictCatalogDialog() {
    closeDropdown();
    if (!hwnd_ || !dictDownloader_) return;
    if (dictDlg_ && dictDlg_->isOpen()) { SetForegroundWindow(dictDlg_->hwnd()); return; }
    if (dictDlg_) {
        dictDlg_->close();
        asyncTasks_.adoptFrom(dictDlg_->taskGroup());
        dictDlg_.reset();
    }

    std::string initSrc = sourceLanguages_.empty() ? "en" : normalizeSourceLanguageCode(sourceLanguages_[0]);
    std::string initTgt;
    const auto& langs = targetLanguagePresets();
    if (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size())) {
        initTgt = targetLanguageNameToShortCode(langs[targetLangIdx_].value);
    }

    dictDlg_ = std::make_unique<DictCatalogDialog>();
    dictDlg_->show(
        hInst_, hwnd_, dark_, uiLang_, dictDownloader_, dictPaths(), initSrc, initTgt,
        [this](const std::string& storedPath) {
            if (storedPath.empty()) return;
            addDictionaryPath(storedPath);
            std::string norm = storedPath;
            std::replace(norm.begin(), norm.end(), '\\', '/');
            footerNotice_ = L"\x2713 " + utf8ToWide(norm);
            footerNoticeKind_ = 2;
            relayoutAndRepaint();
        },
        [this]() {
            rebindDictDownloaderObserver();
            if (dictDownloader_) dictDlSnap_ = dictDownloader_->downloadState();
            relayoutAndRepaint();
        });
}

// =============================================================================
// Action dispatch & Win32 message loop
// =============================================================================

void SettingsWindow::handleClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_NAV_TAB:
            if (ct.index >= 0 && ct.index <= 4) selectTab(ct.index);
            return;
        case ACT_OPEN_MODEL_LIBRARY:
            openModelLibraryDialog();
            return;
        case ACT_OPEN_DICT_CATALOG:
            openDictCatalogDialog();
            return;
        case ACT_SAVE: {
            if (!hasPendingChanges()) return;
            stopVoicePreview();
            closeDropdown();
            AppConfig updated = buildFinalConfig();
            savedCfg_ = workingCfg_ = updated;
            deletedActiveModel_ = false;
            userPickedBuiltinModel_ = false;
            if (edHoldMs_) {
                std::string holdStr = std::to_string(updated.holdMs);
                if (ui::getEditTextUtf8(edHoldMs_) != holdStr) {
                    bool prev = suppressEditChange_;
                    suppressEditChange_ = true;
                    ui::setEditTextUtf8(edHoldMs_, holdStr);
                    suppressEditChange_ = prev;
                }
            }
            invalidateDirtyCache();
            if (onApply_) onApply_(updated);
            footerNotice_ = L"\x2713 " + trW(uiLang_, StrId::SetFooterSaved);
            footerNoticeKind_ = 2;
            hoveredTargetIdx_ = -1;
            relayoutAndRepaint();
            if (hwnd_) SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return;
        }
        case ACT_CANCEL:
            closeAllChildDialogs();
            DestroyWindow(hwnd_);
            return;
        default:
            break;
    }

    invalidateDirtyCache();
    if (handleAiSetupAction(ct)) { invalidateDirtyCache(); return; }
    if (handleAboutAction(ct)) { invalidateDirtyCache(); return; }
    handleGeneralLangOrDictAction(ct);
    invalidateDirtyCache();
}

LRESULT SettingsWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    {
        LRESULT chromeRes = 0;
        if (msg == WM_NCMOUSEMOVE && hoveredTargetIdx_ >= 0) {
            lastMouseClientPx_ = { -99999, -99999 };
            hoveredTargetIdx_ = -1;
            requestHoverRepaint();
        }
        auto isTitleInteractive = [this](float xDip, float yDip) {
            return dropdown_.isOpen() && dropdown_.rect().contains(xDip, yDip);
        };
        if (chrome_.handleMessage(hwnd_, msg, wParam, lParam, dpiScale_, isTitleInteractive, chromeRes)) {
            return chromeRes;
        }
    }

    switch (msg) {
        case WM_CREATE:
            dpiScale_ = ui::queryWindowDpiScale(hwnd_);
            editHost_.attach(hwnd_, hInst_, {
                nullptr,
                [this]() { if (dropdown_.isOpen()) closeDropdown(); else if (hwnd_) DestroyWindow(hwnd_); },
                [this]() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); },
                [this]() { if (dropdown_.isOpen()) closeDropdown(); }
            });
            dropdown_.attach(hwnd_, hInst_, {
                [this](int tag, const DropdownHit& hit) {
                    if (tag == static_cast<int>(DropdownKind::TtsVoice)) {
                        handleVoiceDropdownHit(hit);
                    } else if (hit.kind == DropdownHit::Kind::SelectItem && hit.index >= 0) {
                        handleDropdownPick(hit.index);
                    }
                }
            });
            dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
            createEditControls();
            populateFromConfig(workingCfg_);
            return 0;

        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE && !suppressEditChange_) {
                int id = LOWORD(wParam);
                syncEditToWorkingConfig(id);
                footerNotice_.clear();
                if (id >= IDE_EXT_ENDPOINT && id <= IDE_EXT_KEY) {
                    externalStatusText_.clear();
                    externalStatusKind_ = 0;
                } else if (id >= IDE_CLOUD_ENDPOINT && id <= IDE_CLOUD_DECISION_MODEL) {
                    cloudStatusText_.clear();
                    cloudStatusKind_ = 0;
                }
                invalidateDirtyCache();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_GETMINMAXINFO:
            if (auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam)) {
                float sc = inDpiChange_ ? std::max(1.0f, dpiScale_) : ui::queryWindowDpiScale(hwnd_);
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::round(680.0f * sc));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::round(540.0f * sc));
            }
            return 0;

        case WM_SIZE:
            closeDropdown();
            if (wParam == SIZE_MINIMIZED) {
                stopAnimPacer();
                scrollY_ = targetScrollY_;
                surface_.releaseBackBuffer();
                return 0;
            }
            relayoutAndRepaint();
            return 0;

        case WM_WINDOWPOSCHANGED: {
            const LRESULT res = DefWindowProcW(hwnd_, msg, wParam, lParam);
            if (vsyncReady_ && lParam) {
                const auto* wp = reinterpret_cast<const WINDOWPOS*>(lParam);
                if ((wp->flags & SWP_NOMOVE) == 0) vsyncPacer_.updateTargetMonitor(hwnd_);
            }
            return res;
        }

        case WM_APP_SETTINGS_VSYNC: {
            platform::win32::VsyncFramePacer::ScopedTickAck ack(vsyncPacer_);
            if (animRunning_) {
                tickAnimation();
            } else if (hoverPaintPending_) {
                hoverPaintPending_ = false;
                if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_DPICHANGED:
            closeDropdown();
            ui::applyDpiChanged(hwnd_, wParam, lParam, dpiScale_, inDpiChange_,
                                [this]() { relayoutAndRepaint(); });
            return 0;

        case WM_CTLCOLOREDIT:
            return editHost_.handleCtlColor(reinterpret_cast<HDC>(wParam), reinterpret_cast<HWND>(lParam), dark_);

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (dropdown_.isOpen()) {
                dropdown_.handleWheel(delta);
                return 0;
            }
            const float bodyViewH = std::max(22.0f, clientH_ - kHeaderH - kFooterH);
            const float stepDip = platform::win32::querySystemWheelScrollDip(delta, 22.0f, bodyViewH);
            const float baseScroll = animRunning_ ? targetScrollY_ : scrollY_;
            const float next = std::clamp(baseScroll - stepDip, 0.0f, maxScrollY_);
            if (std::fabs(next - scrollY_) > 0.25f || std::fabs(next - targetScrollY_) > 0.25f) {
                targetScrollY_ = next;
                if (vsyncReady_) {
                    startAnimPacer();
                } else {
                    scrollY_ = next;
                    positionNativeEdits();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return 0;
        }

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (dropdown_.isOpen()) closeDropdown();
                else DestroyWindow(hwnd_);
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            bool chromeDirty = chrome_.clearCaptionHover(false);
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            const int mxPx = GET_X_LPARAM(lParam);
            const int myPx = GET_Y_LPARAM(lParam);
            if (!chromeDirty && mxPx == lastMouseClientPx_.x && myPx == lastMouseClientPx_.y) {
                return 0;
            }
            lastMouseClientPx_ = { mxPx, myPx };
            float x = static_cast<float>(mxPx) / dpiScale_;
            float y = static_cast<float>(myPx) / dpiScale_;
            float ys = y + scrollY_;

            int nextTarget = -1;
            if (!dropdown_.isOpen()) {
                for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                    const auto& t = targets_[i];
                    bool hit = t.sticky ? t.rect.contains(x, y)
                                        : (x >= sidebarW_ && y > kHeaderH && y < clientH_ - kFooterH && t.rect.contains(x, ys));
                    if (hit) {
                        if (isTargetEnabled(t)) nextTarget = i;
                        break;
                    }
                }
            }
            if (chromeDirty || nextTarget != hoveredTargetIdx_) {
                hoveredTargetIdx_ = nextTarget;
                if (chromeDirty) InvalidateRect(hwnd_, nullptr, FALSE);
                else requestHoverRepaint();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            lastMouseClientPx_ = { -99999, -99999 };
            if (hoveredTargetIdx_ >= 0) {
                hoveredTargetIdx_ = -1;
                requestHoverRepaint();
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                bool hand = !dropdown_.isOpen() &&
                            hoveredTargetIdx_ >= 0 &&
                            hoveredTargetIdx_ < static_cast<int>(targets_.size()) &&
                            isTargetEnabled(targets_[hoveredTargetIdx_]);
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_LBUTTONUP: {
            if (chrome_.clearCaptionHover(true)) InvalidateRect(hwnd_, nullptr, FALSE);
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            float ys = y + scrollY_;

            if (dropdown_.isOpen()) {
                closeDropdown();
                return 0;
            }

            for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                const auto& t = targets_[i];
                bool hit = t.sticky ? t.rect.contains(x, y)
                                    : (x >= sidebarW_ && y > kHeaderH && y < clientH_ - kFooterH && t.rect.contains(x, ys));
                if (hit) {
                    if (isTargetEnabled(t)) { ClickTarget copy = t; handleClickTarget(copy); }
                    return 0;
                }
            }

            editHost_.focusAt({
                { genLay_.fHoldMs.control, edHoldMs_ },
                { aiLay_.fExtEndpoint.control, edExtEndpoint_ },
                { aiLay_.fExtModel.control, edExtModel_ },
                { aiLay_.fExtTransEp.control, edExtTransEp_ },
                { aiLay_.fExtTransModel.control, edExtTransModel_ },
                { aiLay_.fExtApiKey.control, edExtApiKey_ },
                { aiLay_.fExtAsrEp.control, edExtAsrEp_ },
                { aiLay_.fExtAsrModel.control, edExtAsrModel_ },
                { aiLay_.fExtTtsEp.control, edExtTtsEp_ },
                { aiLay_.fExtTtsModel.control, edExtTtsModel_ },
                { aiLay_.fExtTtsVoice.control, edExtTtsVoice_ },
                { aiLay_.fCloudEndpoint.control, edCloudEndpoint_ },
                { aiLay_.fCloudModel.control, edCloudModel_ },
                { aiLay_.fCloudApiKey.control, edCloudApiKey_ },
                { aiLay_.fCloudTransModel.control, edCloudTransModel_ },
                { aiLay_.fCloudDecisionModel.control, edCloudDecisionModel_ },
                { aiLay_.fTtsCloudModel.control, edTtsCloudModel_ },
                { aiLay_.fTtsCloudVoice.control, edTtsCloudVoice_ }
            }, x, ys);
            return 0;
        }

        case WM_APP_SETTINGS_ASYNC:
            drainAsyncMailbox();
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            renderToDC(dc);
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_PRINTCLIENT:
            renderToDC(reinterpret_cast<HDC>(wParam));
            return 0;

        case WM_DESTROY:
            stopVoicePreview();
            dropdown_.destroy();
            closeAllChildDialogs();
            detachAllObservers();
            if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
            destroyEditControls();
            hwnd_ = nullptr;
            releaseIdleResources();
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
