#include "ui/win/onboarding_window.h"
#include "ui/settings_presets.h"
#include "ai/ai_client.h"
#include "ai/ai_decision.h"
#include "platform/platform.h"
#include "platform/win/win32_window_utils.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/log.h"
#include "common/utf8.h"

#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace fs = std::filesystem;

namespace hoverdict {

namespace {

constexpr wchar_t kOnbClassName[] = L"HoverDict_OnboardingWnd";
constexpr UINT WM_APP_ONB_ASYNC = WM_APP + 141;
constexpr UINT WM_APP_ONB_VSYNC = WM_APP + 142;
constexpr UINT_PTR kOnbFallbackAnimTimerId = 1142;
constexpr int kOnbCloudKeyEditId = 4301;
constexpr float kTitleBarH = ui::kTitleBarH;
constexpr float kStepperH = 52.0f;
constexpr float kFooterH = ui::kFooterH;

} // namespace

OnboardingWindow::OnboardingWindow() = default;
OnboardingWindow::~OnboardingWindow() {
    close();
    asyncTasks_.joinAll();
}

bool OnboardingWindow::isHov(HitKind k, int idx, const std::string& id) const {
    return hoverKind_ == k && hoverIndex_ == idx && hoverId_ == id;
}

bool OnboardingWindow::show(HINSTANCE hInst, const AppConfig& currentCfg,
                            DictDownloader* dictDownloader, ModelManager* modelManager,
                            CompleteCallback onComplete) {
    if (hwnd_ && IsWindow(hwnd_)) {
        syncRuntimeState(currentCfg);
        ShowWindow(hwnd_, SW_RESTORE);
        SetForegroundWindow(hwnd_);
        return true;
    }

    hInst_ = hInst;
    workingCfg_ = currentCfg;
    syncCloudProfilesOnLoad(workingCfg_);
    if (workingCfg_.sourceLanguages.empty()) workingCfg_.sourceLanguages = defaultSourceLanguagesForUiLang(detectSystemUiLanguage());
    if (workingCfg_.targetLanguage.empty()) workingCfg_.targetLanguage = defaultTargetLanguageForUiLang(detectSystemUiLanguage());
    uiLang_ = resolveUiLanguage(workingCfg_.uiLanguage);
    dark_ = ui::resolveDarkTheme(workingCfg_.theme);
    hasTouchpad_ = platform::detectTouchpadCapabilities().hasTouchpad;
    dictDownloader_ = dictDownloader;
    modelManager_ = modelManager;
    onComplete_ = std::move(onComplete);
    completedFired_ = openSettingsAfter_ = targetDropOpen_ = false;
    step_ = 0;
    scroll_.reset();
    statusNotice_.clear();
    cloudTestStatus_.clear();
    cloudTestStatusKind_ = 0;
    cloudKeyFieldRect_ = {};
    {
        CloudApiMode inferred = inferCloudApiMode(workingCfg_.ai);
        cloudOfficialMode_ = (inferred == CloudApiMode::OpenAiOfficial)
            ? CloudApiMode::OpenAiOfficial
            : (inferred == CloudApiMode::BailianOfficial ? CloudApiMode::BailianOfficial : CloudApiMode::GeminiOfficial);
    }
    installedModels_.clear();
    installedDictIds_.clear();
    discoveredDictPaths_.clear();

    if (dictDownloader_) dictDlSnap_ = dictDownloader_->downloadState();
    if (modelManager_) modelDlSnap_ = modelManager_->downloadState();
    if (!surf_.init(uiLang_)) {
        logErr("OnboardingWindow: failed to init D2DSurface");
        return false;
    }
    surf_.setUiLanguage(uiLang_);
    mailbox_ = std::make_shared<settings_ui::AsyncMailbox<AsyncMsg>>(WM_APP_ONB_ASYNC);
    refreshInstalledAssetsAsync();

    WNDCLASSEXW wc{ sizeof(wc), 0,
                    ui::windowThunk<OnboardingWindow, &OnboardingWindow::hwnd_, &OnboardingWindow::handleMessage>,
                    0, 0, hInst_, nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kOnbClassName, nullptr };
    applyAppIconToWndClass(wc, hInst_);
    RegisterClassExW(&wc);

    HMONITOR hMon = ui::monitorForCursor(true);
    UINT dpi = std::max<UINT>(96, platform::win32::queryMonitorDpi(hMon));
    dpiScale_ = ui::dpiToScale(dpi);
    SIZE outer = ui::CustomWindowChrome::outerSizeForClient(
        static_cast<int>(std::round(700.0f * dpiScale_)),
        static_cast<int>(std::round(580.0f * dpiScale_)), dpi);
    POINT pos = ui::centerWindowOnMonitor(hMon, outer.cx, outer.cy);

    std::wstring title = trW(uiLang_, StrId::OnbWindowTitle);
    hwnd_ = CreateWindowExW(0, kOnbClassName, title.c_str(),
                            (WS_OVERLAPPEDWINDOW & ~(WS_MAXIMIZEBOX | WS_THICKFRAME)) | WS_CLIPCHILDREN,
                            pos.x, pos.y, outer.cx, outer.cy, nullptr, nullptr, hInst_, this);
    if (!hwnd_) return false;

    frameDriver_.attach(hwnd_, WM_APP_ONB_VSYNC, 0, kOnbFallbackAnimTimerId, true);
    frameDriver_.updateTargetMonitor();
    appIcons_.load(hInst_);
    appIcons_.applyTo(hwnd_);
    ui::applyWindowTheme(hwnd_, dark_);

    if (mailbox_) mailbox_->attach(hwnd_);
    rebindDictDownloaderObserver();
    if (modelManager_ && mailbox_) {
        if (modelObsToken_ != 0) modelManager_->removeProgressObserver(modelObsToken_);
        auto mb = mailbox_;
        modelObsToken_ = modelManager_->addProgressObserver([mb](const DownloadStateSnapshot& snap) {
            AsyncMsg m;
            m.type = AsyncMsg::Type::ModelProgress;
            m.modelSnap = snap;
            mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
                return prev.type == AsyncMsg::Type::ModelProgress && prev.modelSnap.active && snap.active;
            });
        });
    }

    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    UpdateWindow(hwnd_);
    return true;
}

void OnboardingWindow::syncRuntimeState(const AppConfig& liveCfg) {
    syncRuntimeOverlayState(workingCfg_, liveCfg);
}

void OnboardingWindow::close() {
    cloudTestSlot_.cancel();
    if (dictDlg_) {
        dictDlg_->close();
        asyncTasks_.adoptFrom(dictDlg_->taskGroup());
        dictDlg_.reset();
    }
    if (dictDownloader_ && dictObsToken_ != 0) {
        dictDownloader_->removeProgressObserver(dictObsToken_);
        dictObsToken_ = 0;
    }
    if (modelManager_ && modelObsToken_ != 0) {
        modelManager_->removeProgressObserver(modelObsToken_);
        modelObsToken_ = 0;
    }
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    asyncTasks_.reapFinished();
    frameDriver_.reset();
    if (hwnd_ && IsWindow(hwnd_)) DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    edCloudKey_ = nullptr;
    editHost_.resetResources();
    appIcons_.reset();
    surf_.release();
}

void OnboardingWindow::rebindDictDownloaderObserver() {
    if (!dictDownloader_) return;
    if (dictObsToken_ != 0) {
        dictDownloader_->removeProgressObserver(dictObsToken_);
        dictObsToken_ = 0;
    }
    if (!mailbox_) return;
    auto mb = mailbox_;
    dictObsToken_ = dictDownloader_->addProgressObserver([mb](const DictDownloadSnapshot& snap) {
        AsyncMsg m;
        m.type = AsyncMsg::Type::DictProgress;
        m.dictSnap = snap;
        mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
            return prev.type == AsyncMsg::Type::DictProgress && prev.dictSnap.active && snap.active;
        });
    });
}

void OnboardingWindow::openDictCatalogDialog() {
    if (!hwnd_ || !dictDownloader_) return;
    if (dictDlg_ && dictDlg_->isOpen()) { SetForegroundWindow(dictDlg_->hwnd()); return; }
    if (dictDlg_) {
        dictDlg_->close();
        asyncTasks_.adoptFrom(dictDlg_->taskGroup());
        dictDlg_.reset();
    }

    std::string initSrc = workingCfg_.sourceLanguages.empty() ? "en" : normalizeSourceLanguageCode(workingCfg_.sourceLanguages[0]);
    std::string initTgt = targetLanguageNameToShortCode(workingCfg_.targetLanguage);

    dictDlg_ = std::make_unique<DictCatalogDialog>();
    dictDlg_->show(
        hInst_, hwnd_, dark_, uiLang_, dictDownloader_, workingCfg_.dictionaries, initSrc, initTgt,
        [this](const std::string& storedPath) {
            if (!storedPath.empty()) {
                addDictPathUnique(storedPath);
                statusNotice_ = L"\x2713 " + utf8ToWide(storedPath);
                refreshInstalledAssetsAsync();
            }
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        },
        [this]() {
            rebindDictDownloaderObserver();
            if (dictDownloader_) dictDlSnap_ = dictDownloader_->downloadState();
            refreshInstalledAssetsAsync();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        });
}

void OnboardingWindow::setStep(int step) {
    step_ = std::max(0, std::min(3, step));
    frameDriver_.cancelAnimation();
    editHost_.blurActive();
    scroll_.reset();
    targetDropOpen_ = false;
    if (step_ != 2) cloudKeyFieldRect_ = {};
    positionNativeEdits();
    if (hwnd_ && IsWindow(hwnd_)) { InvalidateRect(hwnd_, nullptr, FALSE); UpdateWindow(hwnd_); }
}

void OnboardingWindow::createCloudKeyEdit() {
    edCloudKey_ = editHost_.createEdit(kOnbCloudKeyEditId, ES_PASSWORD, L"");
    updateCloudKeyCue();
    const std::string initKey = cloudApiKeyForMode(workingCfg_.ai, cloudOfficialMode_);
    if (edCloudKey_ && !initKey.empty()) {
        suppressKeyChange_ = true;
        ui::setEditTextUtf8(edCloudKey_, initKey);
        suppressKeyChange_ = false;
    }
}

void OnboardingWindow::updateCloudKeyCue() {
    if (!edCloudKey_) return;
    editHost_.setCue(edCloudKey_, trW(uiLang_, settings_ui::onboardingCloudKeyCueId(cloudOfficialMode_)));
}

void OnboardingWindow::positionNativeEdits() {
    if (!hwnd_ || !edCloudKey_) return;
    editHost_.ensureFont(dpiScale_, uiLang_);
    const float bodyTop = kTitleBarH + kStepperH;
    const float bodyBottom = clientH_ - kFooterH;
    const bool showKey = (step_ == 2 && !cloudKeyFieldRect_.empty());
    RectF docRect{};
    if (showKey) {
        docRect = { cloudKeyFieldRect_.left, bodyTop + cloudKeyFieldRect_.top,
                    cloudKeyFieldRect_.right, bodyTop + cloudKeyFieldRect_.bottom };
    }
    editHost_.beginBatch();
    editHost_.place(edCloudKey_, docRect, dpiScale_, showKey, true, 10.0f,
                    scroll_.snappedDip(dpiScale_), bodyTop + 2.0f, bodyBottom - 2.0f);
    editHost_.endBatch();
}

void OnboardingWindow::applyOfficialCloudKeyFromEdit() {
    if (!edCloudKey_) return;
    const std::string key = trimAscii(ui::getEditTextUtf8(edCloudKey_));
    cloudTestSlot_.cancel();
    cloudTestStatus_.clear();
    cloudTestStatusKind_ = 0;
    setCloudApiKeyForMode(workingCfg_.ai, cloudOfficialMode_, key);
    if (!key.empty()) {
        workingCfg_.ai.enabled = true;
        workingCfg_.ai.provider = aiProviderToString(AiProvider::CloudApi);
        workingCfg_.ai.mode = "openai_api";
        workingCfg_.ai.cloudVisionEnabled = true;
        workingCfg_.ai.managedLlama.autoStart = false;
        workingCfg_.ai.managedLlama.translateAutoStart = false;
        activateCloudProfile(workingCfg_, cloudOfficialMode_);
        openSettingsAfter_ = false;
        statusNotice_ = trW(uiLang_, settings_ui::onboardingCloudReadyId(cloudOfficialMode_));
    } else {
        const CloudApiMode kModes[3] = {
            CloudApiMode::GeminiOfficial, CloudApiMode::BailianOfficial, CloudApiMode::OpenAiOfficial
        };
        bool fallbackActivated = false;
        for (CloudApiMode alt : kModes) {
            if (alt != cloudOfficialMode_ && !trimAscii(cloudApiKeyForMode(workingCfg_.ai, alt)).empty()) {
                workingCfg_.ai.enabled = true;
                workingCfg_.ai.provider = aiProviderToString(AiProvider::CloudApi);
                workingCfg_.ai.mode = "openai_api";
                activateCloudProfile(workingCfg_, alt);
                fallbackActivated = true;
                break;
            }
        }
        if (!fallbackActivated &&
            workingCfg_.ai.effectiveProvider() == AiProvider::CloudApi &&
            workingCfg_.ai.isExplicitOfficialCloudMode()) {
            workingCfg_.ai.cloudApiKey.clear();
            workingCfg_.ai.provider = aiProviderToString(AiProvider::BuiltinLocal);
            workingCfg_.ai.mode = "local_vlm";
        }
        statusNotice_.clear();
    }
}

void OnboardingWindow::triggerOfficialCloudTest() {
    const std::string key = edCloudKey_ ? trimAscii(ui::getEditTextUtf8(edCloudKey_)) : std::string{};
    if (key.empty()) {
        cloudTestStatus_ = trW(uiLang_, StrId::SetStatusNeedApiKey);
        cloudTestStatusKind_ = 3;
        if (edCloudKey_) editHost_.focus(edCloudKey_);
        return;
    }
    applyOfficialCloudKeyFromEdit();
    cloudTestStatus_ = trW(uiLang_, StrId::SetStatusTestingCloud);
    cloudTestStatusKind_ = 1;

    auto mb = mailbox_;
    if (!mb) return;
    const auto& spec = officialCloudApiSpec(cloudOfficialMode_);
    const std::string ep = spec.endpoint;
    const std::string md = spec.primaryModel;
    const std::string trMd = spec.fastPipeline ? std::string(spec.translateModel) : std::string{};
    const std::string decMd = spec.fastPipeline ? std::string(spec.decisionModel) : std::string{};
    auto lease = cloudTestSlot_.restart(mb->cancelFlag());
    asyncTasks_.spawn([mb, lease, ep, md, key, trMd, decMd]() {
        std::string msgStr;
        bool ok = AiClient::testConnection(ep, md, key, msgStr, lease.flag(), 15000);
        if (ok && !trMd.empty() && trMd != md && !lease.isCancelled()) {
            std::string trMsg;
            if (!AiClient::testConnection(ep, trMd, key, trMsg, lease.flag(), 15000)) {
                ok = false; msgStr = "Primary OK, translator " + trMsg;
            } else msgStr += " \xC2\xB7 Translate OK";
        }
        const bool distinctDec = !decMd.empty() &&
            (isGeminiDecisionsTarget(ep, decMd) || isBailianDecisionsTarget(ep, decMd) ||
             (decMd != md && decMd != trMd));
        if (ok && distinctDec && !lease.isCancelled()) {
            std::string decMsg;
            if (!testDecisionConnection(ep, decMd, key, decMsg, lease.flag(), 10000)) {
                ok = false; msgStr = "Primary OK, decision " + decMsg;
            } else msgStr += " \xC2\xB7 Decision OK";
        }
        if (lease.isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::CloudTest;
        m.ok = ok;
        m.reqGen = lease.gen;
        m.text = std::move(msgStr);
        mb->post(std::move(m));
    });
}

void OnboardingWindow::refreshInstalledAssetsAsync() {
    auto mb = mailbox_;
    if (!mb) return;
    ModelManager* mgr = modelManager_;
    DictDownloader* dl = dictDownloader_;
    std::vector<std::string> existingSnap = workingCfg_.dictionaries;
    asyncTasks_.spawn([mb, mgr, dl, existingSnap = std::move(existingSnap)]() {
        auto mScan = settings_ui::scanModelsOnWorker(mgr, false);
        auto dScan = settings_ui::scanInstalledDictsOnWorker(dl, getOfficialDictCatalog(), existingSnap);
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::StorageScan;
        m.models = std::move(mScan.models);
        m.installedDictIds = std::move(dScan.installedSpecIds);
        m.discoveredDictPaths = std::move(dScan.installedPaths);
        mb->post(std::move(m));
    });
}

void OnboardingWindow::drainAsyncMailbox() {
    if (!mailbox_) return;
    auto batch = mailbox_->drain();
    for (auto& m : batch) {
        if (m.type == AsyncMsg::Type::StorageScan) {
            installedModels_ = std::move(m.models);
            installedDictIds_ = std::move(m.installedDictIds);
            discoveredDictPaths_ = std::move(m.discoveredDictPaths);
            if (modelDlSnap_.finished && modelDlSnap_.ok) {
                for (const auto& inst : installedModels_) {
                    if (inst.id == modelDlSnap_.modelId && inst.hasVision()) {
                        ModelManager::applyLocalModelSelection(workingCfg_, &inst, nullptr);
                        break;
                    }
                }
            }
        } else if (m.type == AsyncMsg::Type::DictProgress) {
            dictDlSnap_ = std::move(m.dictSnap);
            if (dictDlSnap_.finished && dictDlSnap_.ok) {
                if (!dictDlSnap_.installedPath.empty()) addDictPathUnique(dictDlSnap_.installedPath);
                if (!dictDlSnap_.dictId.empty()) installedDictIds_.insert(dictDlSnap_.dictId);
                refreshInstalledAssetsAsync();
            }
        } else if (m.type == AsyncMsg::Type::ModelProgress) {
            modelDlSnap_ = std::move(m.modelSnap);
            if (modelDlSnap_.finished && modelDlSnap_.ok) {
                refreshInstalledAssetsAsync();
            }
        } else if (m.type == AsyncMsg::Type::CloudTest) {
            if (cloudTestSlot_.isCurrent(m.reqGen)) {
                cloudTestStatus_ = utf8ToWide(m.text);
                cloudTestStatusKind_ = m.ok ? 2 : 3;
            }
        }
    }
    asyncTasks_.reapFinished();
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

bool OnboardingWindow::isSourceLangSelected(const std::string& code) const {
    return std::any_of(workingCfg_.sourceLanguages.begin(), workingCfg_.sourceLanguages.end(),
                       [&](const std::string& c) { return normalizeSourceLanguageCode(c) == code; });
}

void OnboardingWindow::toggleSourceLang(const std::string& code) {
    auto it = std::find_if(workingCfg_.sourceLanguages.begin(), workingCfg_.sourceLanguages.end(),
                           [&](const std::string& s) { return normalizeSourceLanguageCode(s) == code; });
    if (it != workingCfg_.sourceLanguages.end()) {
        if (workingCfg_.sourceLanguages.size() > 1) workingCfg_.sourceLanguages.erase(it);
    } else {
        workingCfg_.sourceLanguages.push_back(code);
    }
}

void OnboardingWindow::addDictPathUnique(const std::string& storedPath) {
    if (storedPath.empty()) return;
    std::string norm = storedPath;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    std::string lowNorm = toLowerAscii(norm);
    for (const auto& d : workingCfg_.dictionaries) {
        std::string dn = toLowerAscii(d);
        std::replace(dn.begin(), dn.end(), '\\', '/');
        if (dn == lowNorm) return;
    }
    workingCfg_.dictionaries.push_back(norm);
}

bool OnboardingWindow::isDictConfiguredOrInstalled(const OfficialDictSpec& spec) const {
    if (installedDictIds_.find(spec.id) != installedDictIds_.end()) return true;
    std::string hintLow = toLowerAscii(spec.installedHintRelPath);
    if (!hintLow.empty()) {
        for (const auto& d : workingCfg_.dictionaries) {
            std::string dn = toLowerAscii(d);
            std::replace(dn.begin(), dn.end(), '\\', '/');
            if (dn.find(hintLow) != std::string::npos) return true;
        }
    }
    return false;
}

bool OnboardingWindow::isModelInstalled(const std::string& modelId) const {
    return std::any_of(installedModels_.begin(), installedModels_.end(),
                       [&](const InstalledModel& m) { return m.id == modelId; });
}

void OnboardingWindow::finishWizard(bool openSettingsAfter) {
    if (completedFired_) return;
    completedFired_ = true;
    openSettingsAfter_ = openSettingsAfter;
    workingCfg_.onboardingCompleted = true;

    if (modelManager_ && workingCfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal) {
        if (modelManager_->matchActiveVisionId(workingCfg_, installedModels_).empty()) {
            for (const auto& m : installedModels_) {
                if (m.hasVision()) { ModelManager::applyLocalModelSelection(workingCfg_, &m, nullptr); break; }
            }
        }
    }
    for (const auto& p : discoveredDictPaths_) {
        addDictPathUnique(p);
    }

    auto cb = std::move(onComplete_);
    AppConfig finalCfg = workingCfg_;
    close();
    if (cb) cb(finalCfg, openSettingsAfter_);
}

void OnboardingWindow::syncMetricsFromWindow() {
    if (!hwnd_) return;
    if (!inDpiChange_) {
        dpiScale_ = ui::queryWindowDpiScale(hwnd_);
    }
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;
    chrome_.updateLayout(clientW_);
}

void OnboardingWindow::updateScrollBounds() {
    float viewH = std::max(100.0f, clientH_ - (kTitleBarH + kStepperH) - kFooterH);
    scroll_.syncMax(std::max(0.0f, docHeight_ - viewH), frameDriver_.isAnimating());
}

bool OnboardingWindow::tickAnimation(const ui::FrameTime& ft) {
    if (!hwnd_ || IsIconic(hwnd_)) return false;
    const bool keepRunning = scroll_.step(ft.dt, dpiScale_);
    RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOCHILDREN);
    return keepRunning;
}

bool OnboardingWindow::saveSnapshotPng(const std::wstring& path) {
    if (!hwnd_ || !IsWindow(hwnd_)) return false;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    ui::DibBuffer dib;
    if (!dib.ensure(w, h)) return false;

    render(dib.dc(), true);
    if (edCloudKey_ && IsWindowVisible(edCloudKey_)) {
        RECT er{};
        GetWindowRect(edCloudKey_, &er);
        MapWindowPoints(HWND_DESKTOP, hwnd_, reinterpret_cast<POINT*>(&er), 2);
        POINT oldOrg{};
        OffsetViewportOrgEx(dib.dc(), er.left, er.top, &oldOrg);
        SendMessageW(edCloudKey_, WM_PRINT, reinterpret_cast<WPARAM>(dib.dc()),
                     PRF_CLIENT | PRF_ERASEBKGND);
        SetViewportOrgEx(dib.dc(), oldOrg.x, oldOrg.y, nullptr);
    }

    const auto* src = static_cast<const uint8_t*>(dib.bits());
    const size_t srcStride = dib.strideBytes();
    std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        uint8_t* dstRow = bgra.data() + static_cast<size_t>(y) * w * 4;
        std::memcpy(dstRow, src + static_cast<size_t>(y) * srcStride, static_cast<size_t>(w) * 4);
    }
    for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;
    return ui::saveBgraPng(path, bgra.data(), w, h);
}

const OnboardingWindow::HitRegion* OnboardingWindow::findHit(float x, float y, bool forClick) const {
    float docY = y - (kTitleBarH + kStepperH) + scroll_.snappedDip(dpiScale_);
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
        if (!it->inViewport && (y < kTitleBarH + kStepperH || y > clientH_ - kFooterH)) continue;
        if (targetDropOpen_) {
            if (forClick && it->kind != HitKind::TargetLangItem && it->kind != HitKind::TargetLangPicker) continue;
            if (!forClick && it->kind != HitKind::TargetLangItem && !it->inViewport) continue;
        }
        if (it->rect.contains(x, it->inViewport ? y : docY)) return &(*it);
    }
    return nullptr;
}

void OnboardingWindow::handleClick(const HitRegion& hit) {
    if (hit.kind != HitKind::TargetLangPicker && hit.kind != HitKind::TargetLangItem) targetDropOpen_ = false;
    switch (hit.kind) {
        case HitKind::StepPill:
            if (hit.index >= 0 && hit.index <= 3) {
                setStep(hit.index);
                return;
            }
            break;
        case HitKind::SourceLangChip: toggleSourceLang(hit.id); break;
        case HitKind::TargetLangPicker: targetDropOpen_ = !targetDropOpen_; targetDropHover_ = -1; break;
        case HitKind::TargetLangItem:
            if (!hit.id.empty()) workingCfg_.targetLanguage = hit.id;
            targetDropOpen_ = false;
            break;
        case HitKind::DictDownloadBtn:
            if (dictDownloader_) {
                if (const auto* spec = findOfficialDictById(hit.id)) {
                    statusNotice_.clear();
                    dictDownloader_->startDownload(*spec);
                    dictDlSnap_ = dictDownloader_->downloadState();
                }
            }
            break;
        case HitKind::DictCancelBtn: if (dictDownloader_) dictDownloader_->cancelDownload(); break;
        case HitKind::DictBrowseAllBtn: openDictCatalogDialog(); break;
        case HitKind::DictImportBtn: {
            std::string picked = ui::browseForDictionaryFile(hwnd_, uiLang_);
            if (!picked.empty()) {
                addDictPathUnique(toStoredPathUtf8(utf8ToWide(picked)));
                statusNotice_ = L"\x2713 " + utf8ToWide(fs::path(utf8ToWide(picked)).filename().string());
            }
            break;
        }
        case HitKind::CloudModeGemini:
        case HitKind::CloudModeBailian:
        case HitKind::CloudModeOpenAi: {
            const CloudApiMode nextMode = (hit.kind == HitKind::CloudModeGemini)
                ? CloudApiMode::GeminiOfficial
                : (hit.kind == HitKind::CloudModeBailian ? CloudApiMode::BailianOfficial
                                                         : CloudApiMode::OpenAiOfficial);
            if (nextMode != cloudOfficialMode_) {
                cloudTestSlot_.cancel();
                if (edCloudKey_) {
                    setCloudApiKeyForMode(workingCfg_.ai, cloudOfficialMode_, trimAscii(ui::getEditTextUtf8(edCloudKey_)));
                }
                cloudOfficialMode_ = nextMode;
                cloudTestStatus_.clear();
                cloudTestStatusKind_ = 0;
                updateCloudKeyCue();
                const std::string nextKey = cloudApiKeyForMode(workingCfg_.ai, cloudOfficialMode_);
                if (edCloudKey_) {
                    suppressKeyChange_ = true;
                    ui::setEditTextUtf8(edCloudKey_, nextKey);
                    suppressKeyChange_ = false;
                }
                if (!trimAscii(nextKey).empty()) {
                    applyOfficialCloudKeyFromEdit();
                } else {
                    statusNotice_.clear();
                }
            }
            if (edCloudKey_) editHost_.focus(edCloudKey_);
            break;
        }
        case HitKind::CloudTestBtn:
            triggerOfficialCloudTest();
            break;
        case HitKind::ModelDownloadBtn:
            if (modelManager_) {
                if (const auto* spec = findOfficialModelById(hit.id)) {
                    statusNotice_.clear();
                    openSettingsAfter_ = false;
                    workingCfg_.ai.provider = aiProviderToString(AiProvider::BuiltinLocal);
                    workingCfg_.ai.enabled = true;
                    modelManager_->startDownloadOfficial(*spec, workingCfg_.ai.hfMirrorUrl, workingCfg_.ai.hfToken);
                    modelDlSnap_ = modelManager_->downloadState();
                }
            }
            break;
        case HitKind::ModelCancelBtn: if (modelManager_) modelManager_->cancelDownload(); break;
        case HitKind::ModelAltCloudBtn:
            openSettingsAfter_ = !openSettingsAfter_;
            statusNotice_ = openSettingsAfter_ ? trW(uiLang_, StrId::OnbStep3UseCloudOrOllama) : std::wstring{};
            break;
        case HitKind::ModelAltOfflineBtn:
            workingCfg_.ai.provider = aiProviderToString(AiProvider::Off);
            workingCfg_.ai.enabled = false;
            workingCfg_.ai.mode = "off";
            openSettingsAfter_ = false;
            statusNotice_ = trW(uiLang_, StrId::OnbStep3UseOfflineOnly);
            break;
        case HitKind::BackBtn:
            if (step_ > 0) { setStep(step_ - 1); return; }
            break;
        case HitKind::SkipBtn:
            if (step_ < 3) { setStep(step_ + 1); return; }
            break;
        case HitKind::NextOrFinishBtn:
            if (step_ < 3) { setStep(step_ + 1); return; }
            else { finishWizard(openSettingsAfter_); return; }
            break;
        default: break;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

LRESULT OnboardingWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    LRESULT chromeRes = 0;
    if (chrome_.handleMessage(hwnd_, msg, wParam, lParam, dpiScale_, [](float, float) { return false; }, chromeRes)) {
        return chromeRes;
    }
    switch (msg) {
        case WM_CREATE:
            dpiScale_ = ui::queryWindowDpiScale(hwnd_);
            chrome_.attach(hwnd_);
            editHost_.attach(hwnd_, hInst_, {
                [this](HWND) { triggerOfficialCloudTest(); if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); },
                [this]() { finishWizard(false); },
                [this]() { if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE); }
            });
            editHost_.updateTheme(dark_);
            createCloudKeyEdit();
            syncMetricsFromWindow();
            return 0;
        case WM_COMMAND:
            if (HIWORD(wParam) == EN_CHANGE && LOWORD(wParam) == kOnbCloudKeyEditId && !suppressKeyChange_) {
                applyOfficialCloudKeyFromEdit();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        case WM_CTLCOLOREDIT:
            return editHost_.handleCtlColor(reinterpret_cast<HDC>(wParam), reinterpret_cast<HWND>(lParam), dark_);
        case WM_APP_ONB_ASYNC:
            drainAsyncMailbox();
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            render(dc, false);
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_PRINTCLIENT:
            render(reinterpret_cast<HDC>(wParam), true);
            return 0;
        case WM_DPICHANGED:
            targetDropOpen_ = false;
            ui::applyDpiChanged(hwnd_, wParam, lParam, dpiScale_, inDpiChange_,
                                [this]() { syncMetricsFromWindow(); positionNativeEdits(); });
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_SIZE:
            syncMetricsFromWindow();
            positionNativeEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_WINDOWPOSCHANGED: {
            const LRESULT res = DefWindowProcW(hwnd_, msg, wParam, lParam);
            frameDriver_.handleWindowPosChanged(lParam);
            return res;
        }
        case WM_APP_ONB_VSYNC:
            frameDriver_.handleVsync([this](const ui::FrameTime& ft) { return tickAnimation(ft); });
            return 0;
        case WM_TIMER:
            if (frameDriver_.handleTimer(
                    wParam,
                    [this](const ui::FrameTime& ft) { return tickAnimation(ft); },
                    [](size_t) {})) {
                return 0;
            }
            break;
        case WM_MOUSEWHEEL:
            if (scroll_.maxScroll > 0.5f) {
                const float viewH = std::max(100.0f, clientH_ - (kTitleBarH + kStepperH) - kFooterH);
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const float stepDip = platform::win32::querySystemWheelScrollDip(delta, 22.0f, viewH);
                if (scroll_.addStep(-stepDip, delta)) {
                    targetDropOpen_ = false;
                    if (editHost_.hasFocusedEdit()) editHost_.blurActive();
                    frameDriver_.requestAnimation();
                }
            }
            return 0;
        case WM_MOUSEMOVE: {
            bool chromeDirty = chrome_.clearCaptionHover(false);
            if (!trackingMouse_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                TrackMouseEvent(&tme);
                trackingMouse_ = true;
            }
            const HitRegion* hit = findHit(static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_,
                                           static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_, false);
            HitKind nk = hit ? hit->kind : HitKind::None;
            int ni = hit ? hit->index : -1;
            std::string nid = hit ? hit->id : std::string{};
            int dropHov = (nk == HitKind::TargetLangItem) ? ni : -1;
            if (chromeDirty || nk != hoverKind_ || ni != hoverIndex_ || nid != hoverId_ || dropHov != targetDropHover_) {
                hoverKind_ = nk; hoverIndex_ = ni; hoverId_ = nid; targetDropHover_ = dropHov;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                bool hand = (hoverKind_ != HitKind::None);
                bool ibeam = false;
                if (!hand && !targetDropOpen_) {
                    POINT pt{};
                    if (GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt)) {
                        ibeam = (editHost_.hitTestClientPx(pt.x, pt.y) != nullptr);
                    }
                }
                SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : (ibeam ? IDC_IBEAM : IDC_ARROW)));
                return TRUE;
            }
            break;
        case WM_MOUSELEAVE:
            trackingMouse_ = false;
            if (hoverKind_ != HitKind::None || targetDropHover_ != -1) {
                hoverKind_ = HitKind::None; hoverIndex_ = -1; hoverId_.clear(); targetDropHover_ = -1;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            if (!targetDropOpen_ && hoverKind_ == HitKind::None) {
                if (editHost_.handleMouseDownClientPx(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), msg, wParam)) {
                    return 0;
                }
            }
            if (msg == WM_LBUTTONDOWN && !targetDropOpen_) {
                editHost_.blurActive();
            }
            break;
        }
        case WM_LBUTTONUP: {
            const float mx = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            const float my = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            if (const HitRegion* hit = findHit(mx, my, true)) {
                HitRegion picked = *hit;
                handleClick(picked);
            } else if (targetDropOpen_) {
                targetDropOpen_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (targetDropOpen_) { targetDropOpen_ = false; InvalidateRect(hwnd_, nullptr, FALSE); }
                else finishWizard(false);
                return 0;
            }
            break;
        case WM_CLOSE: finishWizard(false); return 0;
        case WM_DESTROY:
            frameDriver_.reset();
            if (dictDownloader_ && dictObsToken_ != 0) {
                dictDownloader_->removeProgressObserver(dictObsToken_);
                dictObsToken_ = 0;
            }
            if (modelManager_ && modelObsToken_ != 0) {
                modelManager_->removeProgressObserver(modelObsToken_);
                modelObsToken_ = 0;
            }
            if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
            editHost_.destroyEdits();
            edCloudKey_ = nullptr;
            editHost_.resetResources();
            hwnd_ = nullptr;
            return 0;
        default: break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
