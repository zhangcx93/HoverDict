#include "ui/win/settings_window.h"
#include "ui/win/settings/advanced_settings_dialog.h"
#include "ui/win/settings/dict_catalog_dialog.h"
#include "ui/win/settings/model_dialogs.h"
#include "ui/settings_presets.h"
#include "common/utf8.h"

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

SettingsWindow::SettingsWindow() = default;

SettingsWindow::~SettingsWindow() {
    close();
    waitForBackgroundTasks();
    appIcons_.reset();
}

void SettingsWindow::waitForBackgroundTasks() {
    if (deleteThread_.joinable()) deleteThread_.join();
}

HWND SettingsWindow::advancedDialogHwnd() const { return advDlg_ ? advDlg_->hwnd() : nullptr; }
HWND SettingsWindow::dictCatalogDialogHwnd() const { return dictDlg_ ? dictDlg_->hwnd() : nullptr; }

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
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    surface_.releaseBackBuffer();
    editHost_.resetResources();
}

void SettingsWindow::relayoutAndRepaint() {
    if (!hwnd_) return;
    computeLayout();
    positionNativeEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::selectTab(int tabIndex) {
    if (tabIndex < 0 || tabIndex > 3) return;
    if (activeTab_ == Tab::AiSetup) {
        if (activeProvider_ == AiProvider::ExternalLocal) saveExternalEditsToConfig();
        else if (activeProvider_ == AiProvider::CloudApi) saveCloudEditsToConfig();
    }
    activeTab_ = static_cast<Tab>(tabIndex);
    dropdown_.close();
    scrollY_ = 0.0f;
    if (activeTab_ == Tab::Library) refreshInstalledModels();
    relayoutAndRepaint();
}

void SettingsWindow::selectProviderForQa(int providerIndex) {
    if (providerIndex >= 0 && providerIndex <= 3) {
        handleClickTarget({ ACT_SELECT_PROVIDER, providerIndex });
    }
}

void SettingsWindow::selectLibrarySubTabForQa(int subTab) {
    if (subTab < 0 || subTab > 2) return;
    librarySubTab_ = subTab;
    scrollY_ = 0.0f;
    relayoutAndRepaint();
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
    handleClickTarget({ ACT_SAVE });
    return true;
}

void SettingsWindow::toggleAutoReadForQa() { handleClickTarget({ ACT_TOGGLE_AUTOREAD }); }
void SettingsWindow::toggleLaunchAtStartupForQa() { handleClickTarget({ ACT_TOGGLE_LAUNCH_STARTUP }); }
void SettingsWindow::toggleStartMinimizedForQa() { handleClickTarget({ ACT_TOGGLE_START_MINIMIZED }); }

void SettingsWindow::updateThemeVisuals() {
    std::string pref = (themeIdx_ == 1) ? "dark" : (themeIdx_ == 2 ? "light" : "auto");
    dark_ = ui::resolveDarkTheme(pref);
    editHost_.updateTheme(dark_);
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
                          OpenOnboardingCallback onOpenOnboarding) {
    if (hwnd_) {
        if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
        SetForegroundWindow(hwnd_);
        return;
    }

    hInst_ = hInst;
    savedCfg_ = workingCfg_ = currentCfg;
    uiLang_ = resolveUiLanguage(currentCfg.uiLanguage);
    onApply_ = std::move(onApply);
    onBeforeDelete_ = std::move(onBeforeDelete);
    dictDownloader_ = dictDownloader;
    onOpenOnboarding_ = std::move(onOpenOnboarding);
    dictDlSnap_ = dictDownloader_ ? dictDownloader_->downloadState() : DictDownloadSnapshot{};

    if (modelMgr) {
        modelMgr_ = modelMgr;
        ownedModelMgr_.reset();
    } else {
        ownedModelMgr_ = std::make_unique<ModelManager>();
        modelMgr_ = ownedModelMgr_.get();
    }

    activeTab_ = Tab::AiSetup;
    librarySubTab_ = 0;
    dropdown_.close();
    catalogFilter_ = 0;
    scrollY_ = 0.0f;
    hoveredTargetIdx_ = -1;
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

    mailbox_ = std::make_shared<AsyncMailbox<AsyncMsg>>(WM_APP_SETTINGS_ASYNC);
    auto mb = mailbox_;
    modelMgr_->setProgressObserver([mb](const DownloadStateSnapshot& snap) {
        AsyncMsg m;
        m.type = AsyncMsg::Type::DownloadUpdate;
        m.ok = snap.ok;
        m.dlSnap = snap;
        mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
            return prev.type == AsyncMsg::Type::DownloadUpdate && prev.dlSnap.active && snap.active;
        });
    });
    rebindDictDownloaderObserver();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = ui::windowThunk<SettingsWindow, &SettingsWindow::hwnd_, &SettingsWindow::handleMessage>;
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

    UINT sysDpi = std::max<UINT>(96, GetDpiForSystem());
    float scale = static_cast<float>(sysDpi) / 96.0f;
    int monW = mi.rcWork.right - mi.rcWork.left;
    int monH = mi.rcWork.bottom - mi.rcWork.top;
    int clientW = std::min(static_cast<int>(std::round(980.0f * scale)), std::max(720, monW - 72));
    int clientH = std::min(static_cast<int>(std::round(772.0f * scale)), std::max(580, monH - 64));

    SIZE outer = ui::CustomWindowChrome::outerSizeForClient(clientW, clientH, sysDpi);
    int sx = mi.rcWork.left + std::max<int>(0, (monW - outer.cx) / 2);
    int sy = mi.rcWork.top + std::max<int>(0, (monH - outer.cy) / 2);

    std::wstring wndTitle = trW(uiLang_, StrId::SetWindowTitle);
    hwnd_ = CreateWindowExW(0, kSettingsClass, wndTitle.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                            sx, sy, outer.cx, outer.cy, nullptr, nullptr, hInst, this);
    if (hwnd_) {
        if (mailbox_) mailbox_->attach(hwnd_);
        appIcons_.applyTo(hwnd_);
        chrome_.attach(hwnd_);
        updateThemeVisuals();
        relayoutAndRepaint();
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
        startHardwareProbe();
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
        { &edCloudEndpoint_, IDE_CLOUD_ENDPOINT,  0,           L"https://api.openai.com/v1/chat/completions" },
        { &edCloudModel_,    IDE_CLOUD_MODEL,     0,           L"gpt-4o-mini" },
        { &edCloudApiKey_,   IDE_CLOUD_KEY,       ES_PASSWORD, L"sk-..." },
        { &edMarketQuery_,   IDE_MARKET_QUERY,    0,           L"" }
    };
    for (const auto& s : specs) *s.slot = editHost_.createEdit(s.id, s.style, s.cue);
    updateEditCueBanners();
}

void SettingsWindow::updateEditCueBanners() {
    editHost_.setCue(edExtTransEp_,    trW(uiLang_, StrId::CueExtTransEp));
    editHost_.setCue(edExtTransModel_, trW(uiLang_, StrId::CueExtTransModel));
    editHost_.setCue(edExtApiKey_,     trW(uiLang_, StrId::CueOptional));
    editHost_.setCue(edMarketQuery_,   trW(uiLang_, StrId::CueMarketQuery));
}

void SettingsWindow::destroyEditControls() {
    editHost_.destroyEdits();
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

void SettingsWindow::openAdvancedDialog() {
    closeDropdown();
    if (!hwnd_) return;
    if (advDlg_ && advDlg_->isOpen()) { SetForegroundWindow(advDlg_->hwnd()); return; }

    if (activeProvider_ == AiProvider::ExternalLocal) saveExternalEditsToConfig();
    else if (activeProvider_ == AiProvider::CloudApi) saveCloudEditsToConfig();

    AppConfig preview = buildFinalConfig();
    AdvancedSettingsDraft draft;
    draft.llama = workingCfg_.ai.managedLlama;
    draft.llama.accelMode = accelIdxToMode(accelIdx_);
    if (draft.llama.serverExe.empty()) draft.llama.serverExe = "runtime/llama-server.exe";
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
            auto normExe = [](const std::string& s) { return s.empty() ? std::string("runtime/llama-server.exe") : s; };
            bool exeChanged = (normExe(res.llama.serverExe) != normExe(workingCfg_.ai.managedLlama.serverExe));
            workingCfg_.ai.managedLlama = res.llama;
            if (res.visionEnabled != initialVision) {
                if (activeProvider_ == AiProvider::CloudApi) workingCfg_.ai.cloudVisionEnabled = res.visionEnabled;
                else if (activeProvider_ == AiProvider::ExternalLocal) workingCfg_.ai.externalVisionEnabled = res.visionEnabled;
                else workingCfg_.ai.visionEnabled = res.visionEnabled;
            }
            workingCfg_.ai.timeoutMs = res.timeoutMs;
            workingCfg_.ai.hfMirrorUrl = res.hfMirrorUrl;
            workingCfg_.ai.hfToken = res.hfToken;

            accelIdx_ = accelModeToIdx(res.llama.accelMode);
            if (activeProvider_ == AiProvider::BuiltinLocal) applyBuiltinSelectionToWorkingConfig();
            if (exeChanged) { hwInv_ = {}; startHardwareProbe(); }
            footerNotice_.clear();
            relayoutAndRepaint();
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
            relayoutAndRepaint();
            return true;
        },
        nullptr, uiLang_);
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
        nullptr, uiLang_);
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
            if (ct.index >= 0 && ct.index <= 3) selectTab(ct.index);
            return;
        case ACT_SIDEBAR_STORAGE: selectTab(1); return;
        case ACT_OPEN_ADVANCED: openAdvancedDialog(); return;
        case ACT_OPEN_ADD_MANUAL: openAddManualDialog(); return;
        case ACT_OPEN_DICT_CATALOG: openDictCatalogDialog(); return;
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
            savedCfg_ = workingCfg_ = updated;
            deletedActiveModel_ = false;
            if (edHoldMs_) {
                std::string holdStr = std::to_string(updated.holdMs);
                if (ui::getEditTextUtf8(edHoldMs_) != holdStr) {
                    bool prev = suppressEditChange_;
                    suppressEditChange_ = true;
                    ui::setEditTextUtf8(edHoldMs_, holdStr);
                    suppressEditChange_ = prev;
                }
            }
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

    if (handleAiSetupAction(ct)) return;
    if (handleLibraryAction(ct)) return;
    handleGeneralOrDictAction(ct);
}

LRESULT SettingsWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    {
        LRESULT chromeRes = 0;
        if (msg == WM_NCMOUSEMOVE && (hoveredTargetIdx_ >= 0 || dropdown_.hoverIdx() >= 0)) {
            hoveredTargetIdx_ = -1;
            dropdown_.clearHover();
            InvalidateRect(hwnd_, nullptr, FALSE);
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
            editHost_.attach(hwnd_, hInst_, {
                [this](HWND e) { if (e == edMarketQuery_) startMarketLookup(); },
                [this]() { if (dropdown_.isOpen()) closeDropdown(); else if (hwnd_) DestroyWindow(hwnd_); },
                [this]() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); }
            });
            createEditControls();
            populateFromConfig(workingCfg_);
            return 0;

        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE && LOWORD(wParam) != IDE_MARKET_QUERY &&
                (activeTab_ == Tab::AiSetup || activeTab_ == Tab::General)) {
                if (!suppressEditChange_) {
                    footerNotice_.clear();
                    int id = LOWORD(wParam);
                    if (id >= IDE_EXT_ENDPOINT && id <= IDE_EXT_KEY) {
                        externalStatusText_.clear();
                        externalStatusKind_ = 0;
                    } else if (id >= IDE_CLOUD_ENDPOINT && id <= IDE_CLOUD_KEY) {
                        cloudStatusText_.clear();
                        cloudStatusKind_ = 0;
                    }
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_GETMINMAXINFO:
            if (auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam)) {
                float sc = std::max(1.0f, dpiScale_);
                mmi->ptMinTrackSize.x = static_cast<LONG>(std::round(680.0f * sc));
                mmi->ptMinTrackSize.y = static_cast<LONG>(std::round(540.0f * sc));
            }
            return 0;

        case WM_SIZE:
            closeDropdown();
            relayoutAndRepaint();
            return 0;

        case WM_DPICHANGED:
            if (const auto* s = reinterpret_cast<const RECT*>(lParam)) {
                SetWindowPos(hwnd_, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            relayoutAndRepaint();
            return 0;

        case WM_CTLCOLOREDIT:
            return editHost_.handleCtlColor(reinterpret_cast<HDC>(wParam), reinterpret_cast<HWND>(lParam), dark_);

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (dropdown_.isOpen()) {
                if (dropdown_.handleWheel(delta)) InvalidateRect(hwnd_, nullptr, FALSE);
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
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            float ys = y + scrollY_;

            bool dropDirty = false;
            int nextTarget = -1;
            if (dropdown_.isOpen()) {
                dropDirty = dropdown_.handleMouseMove(x, y);
            } else {
                dropDirty = dropdown_.clearHover();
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
            if (chromeDirty || dropDirty || nextTarget != hoveredTargetIdx_) {
                hoveredTargetIdx_ = nextTarget;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            if (hoveredTargetIdx_ >= 0 || dropdown_.clearHover()) {
                hoveredTargetIdx_ = -1;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                bool hand = (dropdown_.hoverIdx() >= 0) ||
                            (hoveredTargetIdx_ >= 0 &&
                             hoveredTargetIdx_ < static_cast<int>(targets_.size()) &&
                             isTargetEnabled(targets_[hoveredTargetIdx_]));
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
                int idx = dropdown_.hitTest(x, y);
                if (idx >= 0) handleDropdownPick(idx);
                else closeDropdown();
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
                { aiLay_.fCloudEndpoint.control, edCloudEndpoint_ },
                { aiLay_.fCloudModel.control, edCloudModel_ },
                { aiLay_.fCloudApiKey.control, edCloudApiKey_ },
                { libLay_.edMarketQuery, edMarketQuery_ }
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
            closeAllChildDialogs();
            if (modelMgr_) modelMgr_->setProgressObserver(nullptr);
            if (dictDownloader_) dictDownloader_->setProgressObserver(nullptr);
            if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
            destroyEditControls();
            hwnd_ = nullptr;
            surface_.releaseBackBuffer();
            editHost_.resetResources();
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
