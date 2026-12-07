#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "ui/tray_icon.h"
#include "common/utf8.h"

#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace hoverdict {

using namespace settings_ui;

namespace {

constexpr wchar_t kSettingsClass[] = L"HoverDict_SettingsWndV4";

} // namespace

// =============================================================================
// Lifecycle & public controls
// =============================================================================

SettingsWindow::~SettingsWindow() {
    close();
    waitForBackgroundTasks();
    appIcons_.reset();
}

void SettingsWindow::waitForBackgroundTasks() {
    if (deleteThread_.joinable()) {
        deleteThread_.join();
    }
}

void SettingsWindow::closeAllChildDialogs() {
    if (advDlg_) { advDlg_->close(); advDlg_.reset(); }
    if (manualDlg_) { manualDlg_->close(); manualDlg_.reset(); }
    if (deleteDlg_) { deleteDlg_->close(); deleteDlg_.reset(); }
    if (dictDlg_) { dictDlg_->close(); dictDlg_.reset(); }
}

void SettingsWindow::close() {
    closeAllChildDialogs();
    if (modelMgr_) modelMgr_->setProgressObserver(nullptr);
    if (dictDownloader_) dictDownloader_->setProgressObserver(nullptr);
    if (mailbox_) {
        mailbox_->cancelled.store(true, std::memory_order_release);
        mailbox_->hwnd.store(nullptr, std::memory_order_release);
        mailbox_.reset();
    }
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    surface_.releaseBackBuffer();
    if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
}

void SettingsWindow::selectTab(int tabIndex) {
    if (tabIndex < 0 || tabIndex > 3) return;
    if (activeTab_ == Tab::AiSetup) {
        if (activeProvider_ == AiProvider::ExternalLocal) saveExternalEditsToConfig();
        else if (activeProvider_ == AiProvider::CloudApi) saveCloudEditsToConfig();
    }
    activeTab_ = static_cast<Tab>(tabIndex);
    activeDropdown_ = DropdownKind::None;
    scrollY_ = 0.0f;
    if (activeTab_ == Tab::Library) refreshInstalledModels();
    if (hwnd_) {
        computeLayout();
        positionNativeEdits();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::selectProviderForQa(int providerIndex) {
    if (providerIndex < 0 || providerIndex > 3) return;
    ClickTarget ct;
    ct.kind = ACT_SELECT_PROVIDER;
    ct.index = providerIndex;
    handleClickTarget(ct);
}

void SettingsWindow::selectLibrarySubTabForQa(int subTab) {
    if (subTab < 0 || subTab > 2) return;
    librarySubTab_ = subTab;
    scrollY_ = 0.0f;
    if (hwnd_) {
        computeLayout();
        positionNativeEdits();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::openAdvancedModalForQa(bool open) {
    if (open) openAdvancedDialog();
    else if (advDlg_) { advDlg_->close(); advDlg_.reset(); }
}

void SettingsWindow::openDictCatalogModalForQa(bool open) {
    if (open) openDictCatalogDialog();
    else if (dictDlg_) { dictDlg_->close(); dictDlg_.reset(); }
}

bool SettingsWindow::clickSaveForQa() {
    if (!hasPendingChanges()) return false;
    ClickTarget ct;
    ct.kind = ACT_SAVE;
    handleClickTarget(ct);
    return true;
}

void SettingsWindow::toggleAutoReadForQa() {
    ClickTarget ct;
    ct.kind = ACT_TOGGLE_AUTOREAD;
    handleClickTarget(ct);
}

void SettingsWindow::toggleLaunchAtStartupForQa() {
    ClickTarget ct;
    ct.kind = ACT_TOGGLE_LAUNCH_STARTUP;
    handleClickTarget(ct);
}

void SettingsWindow::toggleStartMinimizedForQa() {
    ClickTarget ct;
    ct.kind = ACT_TOGGLE_START_MINIMIZED;
    handleClickTarget(ct);
}

void SettingsWindow::updateThemeVisuals() {
    std::string pref = (themeIdx_ == 1) ? "dark" : (themeIdx_ == 2 ? "light" : "auto");
    dark_ = ui::resolveDarkTheme(pref);
    const auto pal = ui::getPalette(dark_);
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    editBgBrush_ = CreateSolidBrush(pal.inputBgRef);

    if (hwnd_) {
        ui::applyWindowTheme(hwnd_, dark_);
        HWND allEdits[] = {
            edHoldMs_, edExtEndpoint_, edExtModel_, edExtTransEp_, edExtTransModel_, edExtApiKey_,
            edCloudEndpoint_, edCloudModel_, edCloudApiKey_, edMarketQuery_
        };
        for (HWND e : allEdits) {
            if (e) InvalidateRect(e, nullptr, TRUE);
        }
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
                          OpenOnboardingCallback onOpenOnboarding) {
    if (hwnd_) {
        if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
        SetForegroundWindow(hwnd_);
        return;
    }

    hInst_ = hInst;
    savedCfg_ = currentCfg;
    workingCfg_ = currentCfg;
    uiLang_ = resolveUiLanguage(currentCfg.uiLanguage);
    onApply_ = std::move(onApply);
    onBeforeDelete_ = std::move(onBeforeDelete);
    dictDownloader_ = dictDownloader;
    onOpenOnboarding_ = std::move(onOpenOnboarding);
    if (dictDownloader_) dictDlSnap_ = dictDownloader_->downloadState();
    else dictDlSnap_ = {};
    if (modelMgr) {
        modelMgr_ = modelMgr;
        ownedModelMgr_.reset();
    } else {
        ownedModelMgr_ = std::make_unique<ModelManager>();
        modelMgr_ = ownedModelMgr_.get();
    }

    activeTab_ = Tab::AiSetup;
    librarySubTab_ = 0;
    activeDropdown_ = DropdownKind::None;
    catalogFilter_ = 0;
    scrollY_ = 0.0f;
    hoveredTargetIdx_ = -1;
    dropHoverIdx_ = -1;
    trackingMouseLeave_ = false;
    chrome_.clearCaptionHover(true);
    builtinStatusText_.clear();  builtinStatusKind_ = 0;
    externalStatusText_.clear(); externalStatusKind_ = 0;
    cloudStatusText_.clear();    cloudStatusKind_ = 0;
    marketBusy_ = false;
    marketStatus_.clear();       marketStatusKind_ = 0;
    marketSearchHits_.clear();
    marketInspect_ = {};
    footerNotice_.clear();       footerNoticeKind_ = 0;
    suppressEditChange_ = false;
    deletedActiveModel_ = false;
    hwInv_ = {};
    dlSnap_ = modelMgr_->downloadState();

    if (!surface_.init(uiLang_)) return;
    surface_.setUiLanguage(uiLang_);
    if (!appIcons_.bigIcon && !appIcons_.smallIcon) appIcons_.load(hInst_);

    mailbox_ = std::make_shared<AsyncMailbox>();
    auto mb = mailbox_;
    modelMgr_->setProgressObserver([mb](const DownloadStateSnapshot& snap) {
        if (!mb || mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::DownloadUpdate;
        m.ok = snap.ok;
        m.dlSnap = snap;
        {
            std::lock_guard<std::mutex> lock(mb->mu);
            if (!mb->items.empty() && mb->items.back().type == AsyncMsg::Type::DownloadUpdate &&
                mb->items.back().dlSnap.active && snap.active) {
                mb->items.back() = std::move(m);
            } else {
                mb->items.push_back(std::move(m));
            }
        }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    });
    rebindDictDownloaderObserver();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSettingsClass;
    applyAppIconToWndClass(wc, hInst);
    RegisterClassExW(&wc);

    POINT pt{};
    GetCursorPos(&pt);
    HMONITOR hMon = owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
                          : MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    UINT sysDpi = GetDpiForSystem();
    if (sysDpi < 96) sysDpi = 96;
    float scale = static_cast<float>(sysDpi) / 96.0f;
    int monW = mi.rcWork.right - mi.rcWork.left;
    int monH = mi.rcWork.bottom - mi.rcWork.top;
    int clientW = std::min(static_cast<int>(std::round(980.0f * scale)), std::max(720, monW - 72));
    int clientH = std::min(static_cast<int>(std::round(772.0f * scale)), std::max(580, monH - 64));

    DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    SIZE outer = ui::CustomWindowChrome::outerSizeForClient(clientW, clientH, sysDpi);
    int w = outer.cx;
    int h = outer.cy;
    int sx = mi.rcWork.left + std::max<int>(0, (monW - w) / 2);
    int sy = mi.rcWork.top + std::max<int>(0, (monH - h) / 2);

    std::wstring wndTitle = trW(uiLang_, StrId::SetWindowTitle);
    // Pass nullptr as hWndParent so Settings behaves as a normal independent top-level window
    // (can freely move behind or in front of MainWindow and has its own taskbar presence).
    hwnd_ = CreateWindowExW(
        0, kSettingsClass, wndTitle.c_str(), style,
        sx, sy, w, h, nullptr, nullptr, hInst, this);

    if (hwnd_) {
        if (mailbox_) mailbox_->hwnd.store(hwnd_, std::memory_order_release);
        appIcons_.applyTo(hwnd_);
        chrome_.attach(hwnd_);
        updateThemeVisuals();
        computeLayout();
        positionNativeEdits();
        ShowWindow(hwnd_, SW_SHOW);
        InvalidateRect(hwnd_, nullptr, FALSE);
        SetForegroundWindow(hwnd_);
        startHardwareProbe();
    }
}

void SettingsWindow::createEditControls() {
    auto makeEdit = [&](int id, DWORD extraStyle, const wchar_t* cue) -> HWND {
        HWND h = CreateWindowExW(
            0, L"EDIT", L"", WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL | extraStyle,
            0, 0, 100, 22, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst_, nullptr);
        if (h) {
            if (cue && *cue) SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue));
            SetWindowSubclass(h, editSubProc, 1, reinterpret_cast<DWORD_PTR>(this));
        }
        return h;
    };

    edHoldMs_        = makeEdit(IDE_HOLD_MS,         ES_NUMBER,   L"200");
    edExtEndpoint_   = makeEdit(IDE_EXT_ENDPOINT,    0,           L"http://127.0.0.1:11434/v1/chat/completions");
    edExtModel_      = makeEdit(IDE_EXT_MODEL,       0,           L"e.g. qwen2.5vl:3b");
    edExtTransEp_    = makeEdit(IDE_EXT_TRANS_EP,    0,           L"");
    edExtTransModel_ = makeEdit(IDE_EXT_TRANS_MODEL, 0,           L"");
    edExtApiKey_     = makeEdit(IDE_EXT_KEY,         ES_PASSWORD, L"");
    edCloudEndpoint_ = makeEdit(IDE_CLOUD_ENDPOINT,  0,           L"https://api.openai.com/v1/chat/completions");
    edCloudModel_    = makeEdit(IDE_CLOUD_MODEL,     0,           L"gpt-4o-mini");
    edCloudApiKey_   = makeEdit(IDE_CLOUD_KEY,       ES_PASSWORD, L"sk-...");
    edMarketQuery_   = makeEdit(IDE_MARKET_QUERY,    0,           L"");
    updateEditCueBanners();
}

void SettingsWindow::updateEditCueBanners() {
    auto setCue = [](HWND h, const std::wstring& s) {
        if (h) SendMessageW(h, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(s.c_str()));
    };
    setCue(edExtTransEp_,    trW(uiLang_, StrId::CueExtTransEp));
    setCue(edExtTransModel_, trW(uiLang_, StrId::CueExtTransModel));
    setCue(edExtApiKey_,     trW(uiLang_, StrId::CueOptional));
    setCue(edMarketQuery_,   trW(uiLang_, StrId::CueMarketQuery));
}

void SettingsWindow::destroyEditControls() {
    HWND allEdits[] = {
        edHoldMs_, edExtEndpoint_, edExtModel_, edExtTransEp_, edExtTransModel_, edExtApiKey_,
        edCloudEndpoint_, edCloudModel_, edCloudApiKey_, edMarketQuery_
    };
    for (HWND e : allEdits) {
        if (e) RemoveWindowSubclass(e, editSubProc, 1);
    }
    edHoldMs_ = edExtEndpoint_ = edExtModel_ = edExtTransEp_ = edExtTransModel_ = edExtApiKey_ = nullptr;
    edCloudEndpoint_ = edCloudModel_ = edCloudApiKey_ = edMarketQuery_ = nullptr;
}

// =============================================================================
// Shared target helpers
// =============================================================================

void SettingsWindow::addTarget(int kind, const RectF& r, bool sticky, int idx, std::string arg) {
    targets_.push_back({ kind, idx, std::move(arg), r, sticky });
}

bool SettingsWindow::isTargetEnabled(const ClickTarget& ct) const {
    if (ct.kind == ACT_SAVE) return hasPendingChanges();
    return true;
}

bool SettingsWindow::isTargetHovered(int kind, int idx, const std::string& arg) const {
    if (hoveredTargetIdx_ < 0 || hoveredTargetIdx_ >= static_cast<int>(targets_.size())) return false;
    const auto& t = targets_[hoveredTargetIdx_];
    if (t.kind != kind) return false;
    if (idx >= 0 && t.index != idx) return false;
    if (!arg.empty() && t.strArg != arg) return false;
    return true;
}

std::vector<ui::SegmentItem> SettingsWindow::collectSegments(int actionKind, int count) const {
    std::vector<ui::SegmentItem> items(static_cast<size_t>(std::max(0, count)));
    for (const auto& t : targets_) {
        if (t.kind == actionKind && t.index >= 0 && t.index < count) {
            items[t.index].rect = t.rect;
            items[t.index].hovered = isTargetHovered(actionKind, t.index);
        }
    }
    return items;
}

float SettingsWindow::measureTextW(const std::wstring& s, ui::TextStyle style, float maxW) const {
    IDWriteFactory* dw = surface_.dwrite();
    IDWriteTextFormat* tf = surface_.formats().get(style);
    if (!dw || !tf || s.empty()) return 0.0f;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> tl;
    if (SUCCEEDED(dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), tf,
                                       std::max(1.0f, maxW), 40.0f, &tl)) && tl) {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        return std::ceil(tm.width);
    }
    return 0.0f;
}

float SettingsWindow::measureBtnW(const std::wstring& s, float minW, float padX) const {
    float w = measureTextW(s, ui::text::controlLabel(), 360.0f);
    return std::max(minW, std::ceil(w + padX * 2.0f));
}

float SettingsWindow::measureBtnW(StrId sid, float minW, float padX) const {
    return measureBtnW(trW(uiLang_, sid), minW, padX);
}

// =============================================================================
// Native child modal dialogs
// =============================================================================

void SettingsWindow::openAdvancedDialog() {
    closeDropdown();
    if (!hwnd_) return;
    if (advDlg_ && advDlg_->isOpen()) { SetForegroundWindow(advDlg_->hwnd()); return; }

    if (activeProvider_ == AiProvider::ExternalLocal) saveExternalEditsToConfig();
    else if (activeProvider_ == AiProvider::CloudApi) saveCloudEditsToConfig();

    AppConfig preview = buildFinalConfig();
    AdvancedSettingsDraft draft;
    draft.accelMode = accelIdxToMode(accelIdx_);
    draft.accelDevice = workingCfg_.ai.managedLlama.accelDevice;
    draft.flashAttn = workingCfg_.ai.managedLlama.flashAttn;
    draft.gpuLayers = workingCfg_.ai.managedLlama.gpuLayers;
    draft.ctxSize = workingCfg_.ai.managedLlama.ctxSize;
    draft.port = workingCfg_.ai.managedLlama.port;
    draft.translatePort = workingCfg_.ai.managedLlama.translatePort;
    draft.cpuThreads = workingCfg_.ai.managedLlama.cpuThreads;
    draft.serverExe = workingCfg_.ai.managedLlama.serverExe.empty()
        ? "runtime/llama-server.exe" : workingCfg_.ai.managedLlama.serverExe;

    draft.visionEnabled = (activeProvider_ == AiProvider::CloudApi) ? workingCfg_.ai.cloudVisionEnabled
                        : (activeProvider_ == AiProvider::ExternalLocal ? workingCfg_.ai.externalVisionEnabled
                                                                        : workingCfg_.ai.visionEnabled);
    draft.timeoutMs = workingCfg_.ai.timeoutMs;
    draft.hfMirrorUrl = workingCfg_.ai.hfMirrorUrl;
    draft.hfToken = workingCfg_.ai.hfToken;

    draft.activeProvider = activeProvider_;
    draft.activeProviderLabel = wideToUtf8(providerDisplayNameLocalized(uiLang_, activeProvider_));
    draft.testEndpoint = preview.ai.effectivePrimaryEndpoint();
    draft.testModel = preview.ai.effectivePrimaryModel();
    draft.testApiKey = preview.ai.effectivePrimaryApiKey();

    const bool initialVision = draft.visionEnabled;
    advDlg_ = std::make_unique<AdvancedSettingsDialog>();
    advDlg_->show(
        hInst_, hwnd_, dark_, draft, hwInv_,
        [this, initialVision](const AdvancedSettingsDraft& res) {
            std::string curExe = workingCfg_.ai.managedLlama.serverExe.empty()
                ? "runtime/llama-server.exe" : workingCfg_.ai.managedLlama.serverExe;
            std::string newExe = res.serverExe.empty()
                ? "runtime/llama-server.exe" : res.serverExe;
            bool exeChanged = (newExe != curExe);
            workingCfg_.ai.managedLlama.accelMode = res.accelMode;
            workingCfg_.ai.managedLlama.accelDevice = res.accelDevice;
            workingCfg_.ai.managedLlama.flashAttn = res.flashAttn;
            workingCfg_.ai.managedLlama.gpuLayers = res.gpuLayers;
            workingCfg_.ai.managedLlama.ctxSize = res.ctxSize;
            workingCfg_.ai.managedLlama.port = res.port;
            workingCfg_.ai.managedLlama.translatePort = res.translatePort;
            workingCfg_.ai.managedLlama.cpuThreads = res.cpuThreads;
            workingCfg_.ai.managedLlama.serverExe = res.serverExe;
            if (res.visionEnabled != initialVision) {
                workingCfg_.ai.visionEnabled = res.visionEnabled;
                workingCfg_.ai.externalVisionEnabled = res.visionEnabled;
                workingCfg_.ai.cloudVisionEnabled = res.visionEnabled;
            }
            workingCfg_.ai.timeoutMs = res.timeoutMs;
            workingCfg_.ai.hfMirrorUrl = res.hfMirrorUrl;
            workingCfg_.ai.hfToken = res.hfToken;

            accelIdx_ = accelModeToIdx(res.accelMode);
            if (activeProvider_ == AiProvider::BuiltinLocal) applyBuiltinSelectionToWorkingConfig();
            if (exeChanged) { hwInv_ = {}; startHardwareProbe(); }
            footerNotice_.clear();
            computeLayout();
            positionNativeEdits();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        },
        [this]() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); },
        uiLang_);
}

void SettingsWindow::openAddManualDialog() {
    closeDropdown();
    if (!hwnd_) return;
    if (manualDlg_ && manualDlg_->isOpen()) { SetForegroundWindow(manualDlg_->hwnd()); return; }

    manualDlg_ = std::make_unique<AddManualModelDialog>();
    manualDlg_->show(
        hInst_, hwnd_, dark_,
        [this](const std::string& name, const std::string& mp, const std::string& mm,
               ModelRole role, bool isDedicatedMt, std::string& outErr) -> bool {
            if (!modelMgr_) { outErr = "Model manager unavailable"; return false; }
            std::string newId;
            if (!modelMgr_->addManualModel(name, mp, mm, role, isDedicatedMt, newId, outErr)) return false;
            refreshInstalledModels();
            footerNotice_ = trW(uiLang_, StrId::SetFooterAddedManual);
            footerNoticeKind_ = 2;
            computeLayout();
            positionNativeEdits();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        },
        nullptr,
        uiLang_);
}

void SettingsWindow::openConfirmDeleteDialog(const InstalledModel& model) {
    closeDropdown();
    if (!hwnd_) return;
    if (deleteDlg_ && deleteDlg_->isOpen()) { SetForegroundWindow(deleteDlg_->hwnd()); return; }

    deleteDlg_ = std::make_unique<ConfirmDeleteDialog>();
    deleteDlg_->show(
        hInst_, hwnd_, dark_, model,
        [this, model](bool deleteFilesOnDisk, std::string& outErr) -> bool {
            if (!modelMgr_) { outErr = "Model manager unavailable"; return false; }
            if (deleteBusy_) { outErr = "Another model deletion is already in progress"; return false; }
            startAsyncModelDelete(model, deleteFilesOnDisk);
            return true;
        },
        nullptr,
        uiLang_);
}

void SettingsWindow::rebindDictDownloaderObserver() {
    if (!dictDownloader_ || !mailbox_) return;
    auto mb = mailbox_;
    dictDownloader_->setProgressObserver([mb](const DictDownloadSnapshot& snap) {
        if (!mb || mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::DictDownloadUpdate;
        m.ok = snap.ok;
        m.dictDlSnap = snap;
        {
            std::lock_guard<std::mutex> lock(mb->mu);
            if (!mb->items.empty() && mb->items.back().type == AsyncMsg::Type::DictDownloadUpdate &&
                mb->items.back().dictDlSnap.active && snap.active) {
                mb->items.back() = std::move(m);
            } else {
                mb->items.push_back(std::move(m));
            }
        }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_SETTINGS_ASYNC, 0, 0);
    });
}

void SettingsWindow::openDictCatalogDialog() {
    closeDropdown();
    if (!hwnd_ || !dictDownloader_) return;
    if (dictDlg_ && dictDlg_->isOpen()) { SetForegroundWindow(dictDlg_->hwnd()); return; }

    std::string initSrc = sourceLanguages_.empty() ? "en" : normalizeSourceLanguageCode(sourceLanguages_[0]);
    std::string initTgt;
    const auto& langs = targetLangPresets();
    if (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size())) {
        initTgt = targetLanguageNameToShortCode(langs[targetLangIdx_].value);
    }

    dictDlg_ = std::make_unique<DictCatalogDialog>();
    dictDlg_->show(
        hInst_, hwnd_, dark_, uiLang_, dictDownloader_, dictList_, initSrc, initTgt,
        [this](const std::string& storedPath) {
            if (storedPath.empty()) return;
            std::string norm = storedPath;
            std::replace(norm.begin(), norm.end(), '\\', '/');
            bool exists = false;
            for (const auto& d : dictList_) {
                std::string dn = d;
                std::replace(dn.begin(), dn.end(), '\\', '/');
                if (toLowerAscii(dn) == toLowerAscii(norm)) { exists = true; break; }
            }
            if (!exists) {
                dictList_.push_back(norm);
                refreshDictFileSizes();
                if (selectedDictIdx_ < 0) selectedDictIdx_ = 0;
            }
            footerNotice_ = L"\x2713 " + utf8ToWide(norm);
            footerNoticeKind_ = 2;
            computeLayout();
            positionNativeEdits();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        },
        [this]() {
            rebindDictDownloaderObserver();
            if (dictDownloader_) dictDlSnap_ = dictDownloader_->downloadState();
            computeLayout();
            positionNativeEdits();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        });
}

// =============================================================================
// Action dispatch & Win32 message loop
// =============================================================================

void SettingsWindow::handleClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_NAV_TAB:
            if (ct.index >= 0 && ct.index <= 3) selectTab(ct.index);
            return;
        case ACT_SIDEBAR_STORAGE:
            selectTab(1);
            return;
        case ACT_OPEN_ADVANCED:
            openAdvancedDialog();
            return;
        case ACT_OPEN_ADD_MANUAL:
            openAddManualDialog();
            return;
        case ACT_OPEN_DICT_CATALOG:
            openDictCatalogDialog();
            return;
        case ACT_OPEN_MODELS_FOLDER:
            if (modelMgr_) {
                std::wstring dir = modelMgr_->modelsDir();
                CreateDirectoryW(dir.c_str(), nullptr);
                ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            return;
        case ACT_SAVE: {
            if (!hasPendingChanges()) return;
            closeDropdown();
            AppConfig updated = buildFinalConfig();
            savedCfg_ = updated;
            workingCfg_ = updated;
            deletedActiveModel_ = false;
            if (edHoldMs_) {
                std::string holdStr = std::to_string(updated.holdMs);
                if (ui::getEditTextUtf8(edHoldMs_) != holdStr) {
                    bool prevSuppress = suppressEditChange_;
                    suppressEditChange_ = true;
                    ui::setEditTextUtf8(edHoldMs_, holdStr);
                    suppressEditChange_ = prevSuppress;
                }
            }
            if (onApply_) onApply_(updated);
            footerNotice_ = L"\x2713 " + trW(uiLang_, StrId::SetFooterSaved);
            footerNoticeKind_ = 2;
            hoveredTargetIdx_ = -1;
            computeLayout();
            positionNativeEdits();
            if (hwnd_) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return;
        }
        case ACT_CANCEL:
            closeAllChildDialogs();
            DestroyWindow(hwnd_);
            return;
        default:
            break;
    }

    if (handleAiSetupAction(ct)) return;
    if (handleLibraryAction(ct)) return;
    handleGeneralOrDictAction(ct);
}

LRESULT CALLBACK SettingsWindow::editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                             UINT_PTR, DWORD_PTR refData) {
    auto* self = reinterpret_cast<SettingsWindow*>(refData);
    if (msg == WM_KEYDOWN && wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_RETURN && self && hwnd == self->edMarketQuery_) {
        self->startMarketLookup();
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE && self && self->hwnd_) {
        DestroyWindow(self->hwnd_);
        return 0;
    }
    if ((msg == WM_SETFOCUS || msg == WM_KILLFOCUS) && self && self->hwnd_) {
        InvalidateRect(self->hwnd_, nullptr, FALSE);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK SettingsWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SettingsWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SettingsWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    {
        LRESULT chromeRes = 0;
        if (msg == WM_NCMOUSEMOVE && (hoveredTargetIdx_ >= 0 || dropHoverIdx_ >= 0)) {
            hoveredTargetIdx_ = -1;
            dropHoverIdx_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        auto isTitleInteractive = [this](float xDip, float yDip) -> bool {
            return activeDropdown_ != DropdownKind::None && dropRect_.contains(xDip, yDip);
        };
        if (chrome_.handleMessage(hwnd_, msg, wParam, lParam, dpiScale_, isTitleInteractive, chromeRes)) {
            return chromeRes;
        }
    }

    switch (msg) {
        case WM_CREATE:
            createEditControls();
            populateFromConfig(workingCfg_);
            return 0;

        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE && LOWORD(wParam) != IDE_MARKET_QUERY) {
                if (activeTab_ == Tab::AiSetup || activeTab_ == Tab::General) {
                    if (!suppressEditChange_) footerNotice_.clear();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi) {
                float sc = std::max(1.0f, dpiScale_);
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::round(680.0f * sc));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::round(540.0f * sc));
            }
            return 0;
        }

        case WM_SIZE:
            closeDropdown();
            computeLayout();
            positionNativeEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            computeLayout();
            positionNativeEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            const auto pal = ui::getPalette(dark_);
            SetTextColor(hdc, pal.inputFgRef);
            SetBkColor(hdc, pal.inputBgRef);
            return reinterpret_cast<LRESULT>(editBgBrush_ ? editBgBrush_ : GetStockObject(BLACK_BRUSH));
        }

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (activeDropdown_ != DropdownKind::None) {
                if (dropMaxScrollY_ > 0.5f) {
                    dropScrollY_ = std::max(0.0f, std::min(dropMaxScrollY_, dropScrollY_ - delta * (36.0f / 120.0f)));
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            float next = std::max(0.0f, std::min(maxScrollY_, scrollY_ - delta * (48.0f / 120.0f)));
            if (std::fabs(next - scrollY_) > 0.25f) {
                scrollY_ = next;
                positionNativeEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (activeDropdown_ != DropdownKind::None) closeDropdown();
                else DestroyWindow(hwnd_);
                return 0;
            }
            break;

        case WM_MOUSEMOVE: {
            bool chromeDirty = chrome_.clearCaptionHover(false);
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd_;
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            float ys = y + scrollY_;
            int nextDrop = -1, nextTarget = -1;

            if (activeDropdown_ != DropdownKind::None) {
                if (dropRect_.contains(x, y)) {
                    bool tallItem = (activeDropdown_ == DropdownKind::VisionModel || activeDropdown_ == DropdownKind::TranslateModel);
                    float itemH = tallItem ? kDropItemH : kDropItemCompactH;
                    int idx = static_cast<int>((y + dropScrollY_ - (dropRect_.top + 5.0f)) / itemH);
                    if (idx >= 0 && idx < static_cast<int>(dropItems_.size())) nextDrop = idx;
                }
            } else {
                for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                    const auto& t = targets_[i];
                    if (t.sticky) {
                        if (t.rect.contains(x, y)) {
                            if (isTargetEnabled(t)) nextTarget = i;
                            break;
                        }
                    } else if (x >= sidebarW_ && y > kHeaderH && y < clientH_ - kFooterH) {
                        if (t.rect.contains(x, ys)) {
                            if (isTargetEnabled(t)) nextTarget = i;
                            break;
                        }
                    }
                }
            }

            if (chromeDirty || nextTarget != hoveredTargetIdx_ || nextDrop != dropHoverIdx_) {
                hoveredTargetIdx_ = nextTarget;
                dropHoverIdx_ = nextDrop;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            if (hoveredTargetIdx_ >= 0 || dropHoverIdx_ >= 0) {
                hoveredTargetIdx_ = -1;
                dropHoverIdx_ = -1;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                bool hand = (dropHoverIdx_ >= 0) ||
                            (hoveredTargetIdx_ >= 0 &&
                             hoveredTargetIdx_ < static_cast<int>(targets_.size()) &&
                             isTargetEnabled(targets_[hoveredTargetIdx_]));
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_LBUTTONUP: {
            if (chrome_.clearCaptionHover(true)) {
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            float ys = y + scrollY_;

            if (activeDropdown_ != DropdownKind::None) {
                if (dropRect_.contains(x, y)) {
                    bool tallItem = (activeDropdown_ == DropdownKind::VisionModel || activeDropdown_ == DropdownKind::TranslateModel);
                    float itemH = tallItem ? kDropItemH : kDropItemCompactH;
                    handleDropdownPick(static_cast<int>((y + dropScrollY_ - (dropRect_.top + 5.0f)) / itemH));
                } else {
                    closeDropdown();
                }
                return 0;
            }

            for (int i = static_cast<int>(targets_.size()) - 1; i >= 0; --i) {
                const auto& t = targets_[i];
                if (t.sticky) {
                    if (t.rect.contains(x, y)) {
                        if (isTargetEnabled(t)) { ClickTarget copy = t; handleClickTarget(copy); }
                        return 0;
                    }
                } else if (x >= sidebarW_ && y > kHeaderH && y < clientH_ - kFooterH) {
                    if (t.rect.contains(x, ys)) {
                        if (isTargetEnabled(t)) { ClickTarget copy = t; handleClickTarget(copy); }
                        return 0;
                    }
                }
            }

            auto tryFocusDoc = [&](const RectF& r, HWND e) -> bool {
                if (!r.empty() && e && IsWindowVisible(e) && r.contains(x, ys)) { SetFocus(e); return true; }
                return false;
            };
            tryFocusDoc(rEdHoldMs_, edHoldMs_) || tryFocusDoc(rEdExtEndpoint_, edExtEndpoint_) ||
            tryFocusDoc(rEdExtModel_, edExtModel_) || tryFocusDoc(rEdExtTransEp_, edExtTransEp_) ||
            tryFocusDoc(rEdExtTransModel_, edExtTransModel_) || tryFocusDoc(rEdExtApiKey_, edExtApiKey_) ||
            tryFocusDoc(rEdCloudEndpoint_, edCloudEndpoint_) || tryFocusDoc(rEdCloudModel_, edCloudModel_) ||
            tryFocusDoc(rEdCloudApiKey_, edCloudApiKey_) || tryFocusDoc(rEdMarketQuery_, edMarketQuery_);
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
            closeAllChildDialogs();
            if (modelMgr_) modelMgr_->setProgressObserver(nullptr);
            if (dictDownloader_) dictDownloader_->setProgressObserver(nullptr);
            if (mailbox_) {
                mailbox_->cancelled.store(true, std::memory_order_release);
                mailbox_->hwnd.store(nullptr, std::memory_order_release);
                mailbox_.reset();
            }
            destroyEditControls();
            hwnd_ = nullptr;
            surface_.releaseBackBuffer();
            if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
            if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
