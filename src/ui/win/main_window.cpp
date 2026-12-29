#include "ui/win/main_window.h"
#include "platform/platform.h"
#include "platform/win/win32_window_utils.h"
#include "ai/ai_client.h"
#include "audio/tts_lang.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"

#include <commctrl.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr wchar_t kMainWndClass[] = L"HoverDict_MainWindow";
constexpr int IDC_MAIN_SEARCH_EDIT = 5001;
constexpr UINT_PTR kTipIdSettings = 1;
constexpr UINT_PTR kTipIdHoverPill = 2;
constexpr UINT_PTR kTipIdSnipTop = 3;
constexpr UINT_PTR kTipIdLiveCaptionTop = 4;

} // namespace

MainWindow::~MainWindow() { destroy(); }

bool MainWindow::initD2D() {
    if (!surf_.initMinimal(true)) return false;
    rebuildTextFormats();
    return surf_.ensureRenderTarget();
}

void MainWindow::refreshElevatedGameBanner() {
    if (platform::win32::isCurrentProcessElevated() ||
        platform::win32::hasCurrentProcessUiAccess()) {
        elevatedGameDetected_ = false;
        return;
    }
    if (!elevatedGameDetected_ && platform::win32::hasRunningElevatedGameWindow()) {
        elevatedGameDetected_ = true;
    }
}

void MainWindow::updateThemeAndTitlebar() {
    dark_ = ui::resolveDarkTheme(cfg_.theme);
    const auto pal = ui::getPalette(dark_);
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    editBgBrush_ = CreateSolidBrush(pal.inputBgRef);
    if (hwnd_) {
        ui::applyWindowTheme(hwnd_, dark_);
        if (tooltip_) SetWindowTheme(tooltip_, dark_ ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        if (searchEdit_) InvalidateRect(searchEdit_, nullptr, TRUE);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::upsertTooltipRect(UINT_PTR id, const RectF& rDip, const wchar_t* text) {
    if (!hwnd_ || !tooltip_ || id < 1 || id > cachedTips_.size()) return;
    RECT rectPx{ static_cast<LONG>(std::round(rDip.left * dpiScale_)),
                 static_cast<LONG>(std::round(rDip.top * dpiScale_)),
                 static_cast<LONG>(std::round(rDip.right * dpiScale_)),
                 static_cast<LONG>(std::round(rDip.bottom * dpiScale_)) };
    const wchar_t* safeText = text ? text : L"";
    auto& slot = cachedTips_[id - 1];
    const bool rectSame = slot.added &&
        slot.rectPx.left == rectPx.left && slot.rectPx.top == rectPx.top &&
        slot.rectPx.right == rectPx.right && slot.rectPx.bottom == rectPx.bottom;
    const bool textSame = slot.added && slot.text == safeText;
    if (rectSame && textSame) return;

    TOOLINFOW ti{ sizeof(ti), TTF_SUBCLASS, hwnd_, id };
    ti.rect = rectPx;
    ti.lpszText = const_cast<wchar_t*>(safeText);
    if (!slot.added) {
        SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        slot = { id, true, rectPx, safeText };
    } else {
        if (!rectSame) { SendMessageW(tooltip_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti)); slot.rectPx = rectPx; }
        if (!textSame) { SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti)); slot.text = safeText; }
    }
}

void MainWindow::updateTooltips() {
    if (!hwnd_ || !tooltip_) return;
    UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    upsertTooltipRect(kTipIdSettings, settingsBtnRect_, trW(uiLang, StrId::Settings).c_str());
    if (!snipBtnRect_.empty()) upsertTooltipRect(kTipIdSnipTop, snipBtnRect_, trW(uiLang, StrId::MainSnipRegion).c_str());
    if (!captionBtnRect_.empty()) {
        upsertTooltipRect(kTipIdLiveCaptionTop, captionBtnRect_,
                          trW(uiLang, liveCaptionActive_ ? StrId::MainLiveCaptionActive : StrId::MainLiveCaption).c_str());
    }
    upsertTooltipRect(kTipIdHoverPill, hoverPillRect_,
                      trW(uiLang, cfg_.enabled ? StrId::MainTipHoverActive : StrId::MainTipHoverPaused).c_str());
}

void MainWindow::populateWordDict(bool applyAiGaps) {
    if (displayIsSentence_ || currentQuery_.empty() || !cbs_.onOfflineLookup) return;
    dict_ = cbs_.onOfflineLookup(currentQuery_);
    if (applyAiGaps && hasAi_ && ai_.ok) {
        if (dict_.headword.empty()) dict_.headword = dict_.queriedWord = currentQuery_;
        applyAiDictionaryGaps(dict_, ai_, cfg_.targetLanguage, cbs_.onOfflineLookup);
    }
}

std::string MainWindow::activeSourceLang() const {
    if (hasAi_ && !ai_.sourceLang.empty()) return ai_.sourceLang;
    if (!wordEncounters_.empty() && !wordEncounters_.front().sourceLang.empty()) {
        return wordEncounters_.front().sourceLang;
    }
    const std::string hw = displayedHeadword();
    const std::string& sent = !ai_.sentence.text.empty() ? ai_.sentence.text : currentQuery_;
    return inferContextualSourceLanguage(hw, sent, dict_.phonetic, cfg_.sourceLanguages);
}

void MainWindow::speakSentenceText(const std::string& text, const std::string& langHint) {
    speaker_.clickSentence(text,
        [this](const std::string& t, const std::string& l) { return cbs_.onSpeak ? cbs_.onSpeak(t, l) : 0ULL; },
        [this]() { if (cbs_.onStopSpeak) cbs_.onStopSpeak(); },
        langHint);
    if (speaker_.speaking) startAnimPacer();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::beginManualQuery(const std::string& q, int64_t timestampMs) {
    searchText_ = q;
    currentQuery_ = q;
    hasDisplay_ = true;
    displayIsSentence_ = (q.find(' ') != std::string::npos || q.size() > 40);
    currentOrigin_ = LookupOrigin::ManualSearch;
    currentLookupCount_ = 0;
    currentContexts_.clear();
    currentTimestampMs_ = timestampMs;
    scrollY_ = targetScrollY_ = 0.0f;
    dict_ = (!displayIsSentence_ && cbs_.onOfflineLookup) ? cbs_.onOfflineLookup(q) : DictEntry{};
}

void MainWindow::startAnimPacer() {
    if (!hwnd_ || !vsyncReady_ || animRunning_ || IsIconic(hwnd_)) return;
    lastAnimTick_ = std::chrono::steady_clock::now();
    vsyncPacer_.setActive(true);
    animRunning_ = true;
}

void MainWindow::stopAnimPacer() {
    if (!animRunning_) return;
    vsyncPacer_.setActive(false);
    animRunning_ = false;
}

void MainWindow::tickAnimation() {
    if (!hwnd_ || !IsWindowVisible(hwnd_) || IsIconic(hwnd_)) { stopAnimPacer(); return; }
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::clamp(std::chrono::duration<float>(now - lastAnimTick_).count(), 0.0005f, 0.05f);
    lastAnimTick_ = now;

    const float eps = 0.35f / std::max(1.0f, dpiScale_);
    const float blend = 1.0f - std::exp(-24.0f * dt);
    bool keepRunning = false, railMoved = false;

    targetScrollY_ = std::clamp(targetScrollY_, 0.0f, maxScrollY_);
    if (std::fabs(targetScrollY_ - scrollY_) > eps) {
        scrollY_ += (targetScrollY_ - scrollY_) * blend;
        if (std::fabs(targetScrollY_ - scrollY_) > eps) keepRunning = true;
        else scrollY_ = targetScrollY_;
    } else {
        scrollY_ = targetScrollY_;
    }

    if (!railDragging_) {
        targetHistoryScrollX_ = std::clamp(targetHistoryScrollX_, 0.0f, historyMaxScrollX_);
        if (std::fabs(targetHistoryScrollX_ - historyScrollX_) > eps) {
            historyScrollX_ += (targetHistoryScrollX_ - historyScrollX_) * blend;
            railMoved = true;
            if (std::fabs(targetHistoryScrollX_ - historyScrollX_) > eps) keepRunning = true;
            else historyScrollX_ = targetHistoryScrollX_;
        } else {
            historyScrollX_ = targetHistoryScrollX_;
        }
    }

    if (speaker_.speaking) { speakPulse_ = std::fmod(speakPulse_ + dt * 2.5f, 1.0f); keepRunning = true; }
    else speakPulse_ = 0.0f;

    InvalidateRect(hwnd_, nullptr, FALSE);
    if (railMoved && !keepRunning) refreshHoverAtCursor();
    if (!keepRunning) stopAnimPacer();
}

bool MainWindow::create(HINSTANCE hInst, const AppConfig& cfg, size_t totalDictEntries,
                        const LookupHistoryStore* history, Callbacks cbs) {
    hInst_ = hInst;
    cfg_ = cfg;
    totalDictEntries_ = totalDictEntries;
    dark_ = ui::resolveDarkTheme(cfg_.theme);
    hasTouchpad_ = platform::detectTouchpadCapabilities().hasTouchpad;
    refreshElevatedGameBanner();
    history_ = history;
    cbs_ = std::move(cbs);
    chrome_.updateLayout(clientW_);
    const float sepX = clientW_ - chrome_.captionButtonsTotalWidth() - 5.0f;
    const float btnTop = (kTitleBarH - 28.0f) * 0.5f;
    settingsBtnRect_ = { sepX - 36.0f, btnTop, sepX - 6.0f, btnTop + 28.0f };
    float rightEdge = settingsBtnRect_.left;
    snipBtnRect_ = cbs_.onStartSnip ? RectF{ rightEdge - 34.0f, btnTop, rightEdge - 4.0f, btnTop + 28.0f } : RectF{};
    if (!snipBtnRect_.empty()) rightEdge = snipBtnRect_.left;
    captionBtnRect_ = cbs_.onToggleLiveCaption ? RectF{ rightEdge - 34.0f, btnTop, rightEdge - 4.0f, btnTop + 28.0f } : RectF{};
    syncHistoryPills();
    return true;
}

bool MainWindow::ensureWindowCreated() {
    if (hwnd_) return true;
    if (!hInst_) hInst_ = GetModuleHandleW(nullptr);
    if (!initD2D()) return false;

    if (!appIcons_.bigIcon && !appIcons_.smallIcon) appIcons_.load(hInst_);
    WNDCLASSEXW wc{ sizeof(wc), CS_HREDRAW | CS_VREDRAW,
                    ui::windowThunk<MainWindow, &MainWindow::hwnd_, &MainWindow::handleMessage>,
                    0, 0, hInst_, nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kMainWndClass, nullptr };
    applyAppIconToWndClass(wc, hInst_);
    RegisterClassExW(&wc);

    HMONITOR hMon = ui::monitorForCursor(false);
    UINT monDpi = std::max<UINT>(96, platform::win32::queryMonitorDpi(hMon));
    dpiScale_ = ui::dpiToScale(monDpi);
    SIZE outer = ui::CustomWindowChrome::outerSizeForClient(
        static_cast<int>(std::round(780.0f * dpiScale_)),
        static_cast<int>(std::round(588.0f * dpiScale_)), monDpi);
    POINT pos = ui::centerWindowOnMonitor(hMon, outer.cx, outer.cy);

    hwnd_ = CreateWindowExW(0, kMainWndClass, L"HoverDict", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                            pos.x, pos.y, outer.cx, outer.cy, nullptr, nullptr, hInst_, this);
    if (!hwnd_) return false;

    vsyncReady_ = vsyncPacer_.start(hwnd_, WM_APP_MAIN_VSYNC);
    if (vsyncReady_) vsyncPacer_.updateTargetMonitor(hwnd_);
    appIcons_.applyTo(hwnd_);
    chrome_.attach(hwnd_);
    syncHistoryPills();
    refreshElevatedGameBanner();
    updateThemeAndTitlebar();
    updateSearchEditFontAndLayout();
    rebuildContentLayouts();
    return true;
}

void MainWindow::destroy() {
    stopAnimPacer();
    vsyncPacer_.shutdown();
    vsyncReady_ = false;
    cachedTips_ = {};
    surf_.releaseTargetOnly();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    appIcons_.reset();
}

void MainWindow::showAndFocus() {
    if (!ensureWindowCreated()) return;
    refreshElevatedGameBanner();
    if (!isVisible()) {
        clearSearchEditSilently();
        clearDisplayState();
        syncHistoryPills();
        historyScrollX_ = 0.0f;
        targetHistoryScrollX_ = 0.0f;
    }
    clampWindowToWorkArea();
    ShowWindow(hwnd_, IsIconic(hwnd_) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(hwnd_);
    if (searchEdit_) {
        SetFocus(searchEdit_);
        SendMessageW(searchEdit_, EM_SETSEL, 0, -1);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::hide() {
    stopAnimPacer();
    syncPillDeleteRevealTimer(-1);
    if (hwnd_) KillTimer(hwnd_, kTimerCopiedToast);
    copiedToast_ = false;
    lastMouseClientPx_ = { -99999, -99999 };
    lastMouseX_ = lastMouseY_ = -1.0f;
    trackingMouseLeave_ = false;
    hoveredCtrl_ = CtrlNone;
    hoveredPillIdx_ = -1;
    hoveredPillDelete_ = false;
    hoveredEncounterIdx_ = -1;
    hoveredEncounterSpeakerIdx_ = -1;
    sentenceHover_ = {};
    clearDisplayState();
    historyScrollX_ = targetHistoryScrollX_;
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    surf_.releaseTargetOnly();
}

void MainWindow::updateConfig(const AppConfig& cfg, size_t totalDictEntries) {
    cfg_ = cfg;
    totalDictEntries_ = totalDictEntries;
    dark_ = ui::resolveDarkTheme(cfg_.theme);
    hasTouchpad_ = platform::detectTouchpadCapabilities().hasTouchpad;
    refreshElevatedGameBanner();
    if (!hwnd_) {
        syncHistoryPills();
        return;
    }
    if (!cfg_.historyEnabled && selectedHistoryId_ != 0) {
        clearDisplayState();
    }
    rebuildTextFormats();
    if (searchEdit_) {
        std::wstring cue = trW(resolveUiLanguage(cfg_.uiLanguage), StrId::MainSearchCue);
        SendMessageW(searchEdit_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue.c_str()));
    }
    updateThemeAndTitlebar();
    syncHistoryPills();
    updateSearchEditFontAndLayout();
    if (hasDisplay_) populateWordDict(true);
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::setAiServerStatus(const std::string& statusText, bool ready) {
    aiStatusText_ = statusText;
    aiReady_ = ready;
    if (hwnd_ && IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::setLiveCaptionActive(bool active) {
    if (liveCaptionActive_ == active) return;
    liveCaptionActive_ = active;
    updateTooltips();
    if (hwnd_ && IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::applyAiResult(uint64_t reqId, const AiExplainResult& ai,
                               const DictEntry* correctedDict, uint64_t resolvedHistoryId) {
    if (reqId != activeReqId_) return;
    aiLoading_ = false;
    ai_ = ai;
    hasAi_ = true;
    bool wordReplaced = false;
    if (ai_.ok && !displayIsSentence_) {
        if (correctedDict && !correctedDict->headword.empty()) {
            dict_ = *correctedDict;
            currentQuery_ = dict_.headword;
            wordReplaced = true;
        } else if (!currentQuery_.empty()) {
            if (dict_.headword.empty()) dict_.headword = dict_.queriedWord = currentQuery_;
            applyAiDictionaryGaps(dict_, ai_, cfg_.targetLanguage, cbs_.onOfflineLookup);
        }
    }
    if (resolvedHistoryId != 0) {
        selectedHistoryId_ = resolvedHistoryId;
    }
    if (selectedHistoryId_ != 0 && history_) {
        if (const auto* item = history_->findById(selectedHistoryId_)) {
            currentLookupCount_ = std::max(1, item->lookupCount);
            currentContexts_ = item->contexts;
        }
    } else if (ai_.ok && !displayIsSentence_) {
        LookupContextEntry ce;
        ce.timestampMs = currentTimestampMs_;
        ce.sourceSentence = ai_.sentence.text;
        ce.hasAi = true;
        ce.ai = ai_;
        currentContexts_ = { std::move(ce) };
    }
    syncHistoryPills();
    if (wordReplaced) {
        historyScrollX_ = 0.0f;
        targetHistoryScrollX_ = 0.0f;
    }
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::cancelPendingAiLoading() {
    if (!aiLoading_) return;
    aiLoading_ = false;
    ++activeReqId_;
    const float eps = 0.35f / std::max(1.0f, dpiScale_);
    if (!speaker_.speaking &&
        std::fabs(targetScrollY_ - scrollY_) <= eps &&
        std::fabs(targetHistoryScrollX_ - historyScrollX_) <= eps) {
        stopAnimPacer();
    }
    rebuildContentLayouts();
    if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_)) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::setSpeaking(uint64_t gen, bool speaking) {
    if (speaker_.onTtsState(gen, speaking) && hwnd_ && IsWindowVisible(hwnd_)) {
        if (speaker_.speaking) startAnimPacer();
        else speakPulse_ = 0.0f;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::handleDisplayOrThemeChange() {
    dark_ = ui::resolveDarkTheme(cfg_.theme);
    if (!hwnd_) return;
    surf_.releaseTargetOnly();
    updateThemeAndTitlebar();
    updateSearchEditFontAndLayout();
    if (hwnd_ && IsWindowVisible(hwnd_)) {
        clampWindowToWorkArea(SWP_NOACTIVATE);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::setQueryAndTrigger(const std::string& query, bool runAi) {
    if (!hwnd_ && !ensureWindowCreated()) return;
    if (!searchEdit_) return;
    ui::setEditTextUtf8(searchEdit_, query);
    onSearchTextChanged();
    if (runAi) onSubmitQuery();
}

void MainWindow::requestOnDemandAi() {
    if (!hasDisplay_ || currentQuery_.empty() || aiLoading_ || !isAiEffectivelyConfigured(cfg_) || !cbs_.onAiQuery) return;
    uint64_t reqId = ++nextReqId_;
    activeReqId_ = reqId;
    aiLoading_ = true;
    hasAi_ = false;
    ai_ = AiExplainResult{};
    if (selectedHistoryId_ != 0 && cbs_.onBindManualAiToItem) {
        cbs_.onBindManualAiToItem(reqId, selectedHistoryId_);
    }
    cbs_.onAiQuery(reqId, currentQuery_);
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::onSearchTextChanged() {
    if (!searchEdit_ || suppressEditChange_) return;
    std::string q = trimAscii(ui::getEditTextUtf8(searchEdit_));
    if (q == searchText_) return;

    if (q.empty()) {
        searchText_.clear();
        clearDisplayState();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    selectedHistoryId_ = 0;
    activeReqId_ = 0;
    hasAi_ = false;
    aiLoading_ = false;
    ai_ = AiExplainResult{};
    speaker_.reset();
    beginManualQuery(q, 0);
    rebuildContentLayouts();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::onSubmitQuery() {
    std::string q = trimAscii(searchEdit_ ? ui::getEditTextUtf8(searchEdit_) : searchText_);
    if (q.empty()) return;
    historyScrollX_ = 0.0f;
    targetHistoryScrollX_ = 0.0f;
    beginManualQuery(q, LookupHistoryStore::nowEpochMs());

    uint64_t reqId = 0;
    hasAi_ = false;
    ai_ = AiExplainResult{};
    if (isAiEffectivelyConfigured(cfg_) && cbs_.onAiQuery) {
        reqId = ++nextReqId_;
        activeReqId_ = reqId;
        aiLoading_ = true;
    } else {
        activeReqId_ = 0;
        aiLoading_ = false;
    }

    if (cfg_.historyEnabled && cbs_.onRecordManualSearch) {
        selectedHistoryId_ = cbs_.onRecordManualSearch(reqId, q, displayIsSentence_, displayIsSentence_ ? nullptr : &dict_);
        if (selectedHistoryId_ != 0 && history_) {
            if (const auto* it = history_->findById(selectedHistoryId_)) {
                currentLookupCount_ = std::max(1, it->lookupCount);
                currentContexts_ = it->contexts;
            }
        }
    } else {
        selectedHistoryId_ = 0;
    }
    syncHistoryPills();
    if (reqId != 0 && cbs_.onAiQuery) {
        cbs_.onAiQuery(reqId, q);
    }
    rebuildContentLayouts();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::hitTest(float x, float y, int& outCtrl, int& outPillIdx, bool& outPillDel, int& outEncSpkIdx) const {
    outCtrl = CtrlNone; outPillIdx = -1; outPillDel = false; outEncSpkIdx = -1;
    struct HitEntry { const RectF* rect; int ctrl; bool enabled; };
    const HitEntry headerHits[] = {
        { &clearBtnRect_,      CtrlClearSearch, !searchText_.empty() },
        { &translateBtnRect_,  CtrlSubmit,      true },
        { &hoverPillRect_,     CtrlHoverPill,   true },
        { &settingsBtnRect_,   CtrlSettings,        true },
        { &snipBtnRect_,       CtrlSnipTop,         !snipBtnRect_.empty() },
        { &captionBtnRect_,    CtrlLiveCaptionTop,  !captionBtnRect_.empty() },
    };
    for (const auto& h : headerHits) {
        if (h.enabled && h.rect->contains(x, y)) { outCtrl = h.ctrl; return; }
    }
    if (y <= kHeaderH || y >= clientH_ - kStatusBarH) return;

    // Horizontal sliding history pill rail
    const float bodyTop = currentBodyTopY();
    if (y < bodyTop) {
        if (x >= kPadX && x <= clientW_ - kPadX) {
            for (int i = 0; i < static_cast<int>(histPills_.size()); ++i) {
                const auto& hp = histPills_[static_cast<size_t>(i)];
                if (hp.pillRect.contains(x, y)) {
                    outPillIdx = i;
                    outPillDel = pillDeleteRevealed_ && hp.id == pillRevealTargetId_ &&
                                 !hp.deleteRect.empty() && hp.deleteRect.contains(x, y);
                    return;
                }
            }
        }
        return;
    }

    // Full-width scrollable detail pane
    float ys = y + scrollY_;
    const HitEntry bodyHits[] = {
        { &setupGuideBtnRect_,   CtrlSetupGuide,      !setupGuideBtnRect_.empty() },
        { &adminGameBtnRect_,    CtrlEnableAdmin,     !adminGameBtnRect_.empty() },
        { &wordSpeakerRect_,     CtrlWordSpeaker,     !wordSpeakerRect_.empty() },
        { &sentSpeakerRect_,     CtrlSentSpeaker,     !sentSpeakerRect_.empty() },
        { &copyResultRect_,      CtrlCopyResult,      !copyResultRect_.empty() },
        { &lemmaChipRect_,       CtrlLemmaChip,       !lemmaChipRect_.empty() },
        { &generateAiBtnRect_,   CtrlGenerateAi,      !generateAiBtnRect_.empty() },
    };
    for (const auto& h : bodyHits) {
        if (h.enabled && h.rect->contains(x, ys)) { outCtrl = h.ctrl; return; }
    }
    for (int i = 0; i < static_cast<int>(wordEncounters_.size()); ++i) {
        const auto& enc = wordEncounters_[static_cast<size_t>(i)];
        if (!enc.speakerRect.empty() && enc.speakerRect.contains(x, ys)) {
            outCtrl = CtrlEncounterSpeaker;
            outEncSpkIdx = i;
            return;
        }
    }
}

RectF MainWindow::hoveredRegionDip(int ctrl, int pillIdx, int encIdx, int encSpkIdx,
                                   const ui::SentenceWordHover& sentHov) const {
    auto bodyToClient = [&](const RectF& r) -> RectF {
        return r.empty() ? RectF{} : RectF{ r.left, r.top - scrollY_, r.right, r.bottom - scrollY_ };
    };
    switch (ctrl) {
        case CtrlClearSearch:    return clearBtnRect_;
        case CtrlSubmit:         return translateBtnRect_;
        case CtrlHoverPill:      return hoverPillRect_;
        case CtrlSettings:       return settingsBtnRect_;
        case CtrlSnipTop:        return snipBtnRect_;
        case CtrlLiveCaptionTop: return captionBtnRect_;
        case CtrlSetupGuide:     return bodyToClient(setupGuideBtnRect_);
        case CtrlEnableAdmin:    return bodyToClient(adminGameBtnRect_);
        case CtrlWordSpeaker:    return bodyToClient(wordSpeakerRect_);
        case CtrlSentSpeaker:    return bodyToClient(sentSpeakerRect_);
        case CtrlCopyResult:     return bodyToClient(copyResultRect_);
        case CtrlLemmaChip:      return bodyToClient(lemmaChipRect_);
        case CtrlGenerateAi:     return bodyToClient(generateAiBtnRect_);
        case CtrlEncounterSpeaker:
            if (encSpkIdx >= 0 && encSpkIdx < static_cast<int>(wordEncounters_.size())) {
                return bodyToClient(wordEncounters_[static_cast<size_t>(encSpkIdx)].speakerRect);
            }
            break;
        default: break;
    }
    if (pillIdx >= 0 && pillIdx < static_cast<int>(histPills_.size())) {
        return histPills_[static_cast<size_t>(pillIdx)].pillRect;
    }
    if (sentHov.active()) {
        const float boxW = std::max(180.0f, clientW_ - kPadX * 2.0f - 40.0f);
        if (displayIsSentence_ && sentenceBlock_.boxH > 4.0f) {
            return bodyToClient({ sentenceBoxX_, sentenceBoxY_,
                                  sentenceBoxX_ + boxW, sentenceBoxY_ + sentenceBlock_.boxH });
        }
        if (encIdx >= 0 && encIdx < static_cast<int>(wordEncounters_.size())) {
            const auto& enc = wordEncounters_[static_cast<size_t>(encIdx)];
            return bodyToClient({ enc.boxX, enc.boxY, enc.boxX + boxW, enc.boxY + enc.sentBlock.boxH });
        }
    }
    return {};
}

void MainWindow::invalidateDipRect(const RectF& rDip) {
    if (!hwnd_ || rDip.empty()) return;
    const float sc = std::max(1.0f, dpiScale_);
    RECT rcPx{
        static_cast<LONG>(std::floor((rDip.left - 4.0f) * sc)),
        static_cast<LONG>(std::floor((rDip.top - 4.0f) * sc)),
        static_cast<LONG>(std::ceil((rDip.right + 4.0f) * sc)),
        static_cast<LONG>(std::ceil((rDip.bottom + 4.0f) * sc))
    };
    InvalidateRect(hwnd_, &rcPx, FALSE);
}

void MainWindow::refreshHoverAtCursor(bool forceRepaint) {
    if (!hwnd_ || lastMouseX_ < 0.0f || lastMouseY_ < 0.0f) return;
    int nextCtrl = CtrlNone, nextPill = -1, nextEncSpk = -1;
    bool nextPillDel = false;
    hitTest(lastMouseX_, lastMouseY_, nextCtrl, nextPill, nextPillDel, nextEncSpk);
    syncPillDeleteRevealTimer(nextPill);
    if (!pillDeleteRevealed_) nextPillDel = false;
    ui::SentenceWordHover nextSentHover{};
    int nextEncIdx = -1;
    const float bodyTop = currentBodyTopY();
    if (nextCtrl == CtrlNone && nextPill < 0 && hasDisplay_ &&
        lastMouseY_ > bodyTop && lastMouseY_ < clientH_ - kStatusBarH) {
        const float ys = lastMouseY_ + scrollY_;
        if (displayIsSentence_ && hasAi_ && ai_.ok && sentenceBlock_.boxH > 4.0f) {
            nextSentHover = sentenceBlock_.hitTest(lastMouseX_ - sentenceBoxX_, ys - sentenceBoxY_);
        } else if (!displayIsSentence_ && GetForegroundWindow() == hwnd_) {
            for (int i = 0; i < static_cast<int>(wordEncounters_.size()); ++i) {
                const auto& enc = wordEncounters_[static_cast<size_t>(i)];
                if (enc.sentBlock.boxH <= 4.0f) continue;
                auto h = enc.sentBlock.hitTest(lastMouseX_ - enc.boxX, ys - enc.boxY);
                if (h.active()) {
                    nextEncIdx = i;
                    nextSentHover = std::move(h);
                    break;
                }
            }
        }
    }
    const bool hoverChanged = (nextCtrl != hoveredCtrl_ || nextPill != hoveredPillIdx_ ||
                               nextPillDel != hoveredPillDelete_ || nextEncIdx != hoveredEncounterIdx_ ||
                               nextEncSpk != hoveredEncounterSpeakerIdx_ || nextSentHover != sentenceHover_);
    if (forceRepaint || hoverChanged) {
        const RectF oldR = hoverChanged
            ? hoveredRegionDip(hoveredCtrl_, hoveredPillIdx_, hoveredEncounterIdx_, hoveredEncounterSpeakerIdx_, sentenceHover_)
            : RectF{};
        const RectF newR = hoverChanged
            ? hoveredRegionDip(nextCtrl, nextPill, nextEncIdx, nextEncSpk, nextSentHover)
            : RectF{};
        hoveredCtrl_ = nextCtrl;
        hoveredPillIdx_ = nextPill;
        hoveredPillDelete_ = nextPillDel;
        hoveredEncounterIdx_ = nextEncIdx;
        hoveredEncounterSpeakerIdx_ = nextEncSpk;
        sentenceHover_ = std::move(nextSentHover);
        if (forceRepaint) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else {
            RectF unionR = oldR;
            if (!newR.empty()) {
                unionR = unionR.empty()
                    ? newR
                    : RectF{ std::min(unionR.left, newR.left), std::min(unionR.top, newR.top),
                             std::max(unionR.right, newR.right), std::max(unionR.bottom, newR.bottom) };
            }
            if (!unionR.empty()) invalidateDipRect(unionR);
            else InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
}

LRESULT CALLBACK MainWindow::editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                         UINT_PTR, DWORD_PTR refData) {
    auto* self = reinterpret_cast<MainWindow*>(refData);
    if (msg == WM_KEYDOWN && wParam == VK_RETURN && self) { self->onSubmitQuery(); return 0; }
    if (msg == WM_CHAR && wParam == '\r') return 0;
    if (msg == WM_KEYDOWN && wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if ((msg == WM_SETFOCUS || msg == WM_KILLFOCUS) && self && self->hwnd_) {
        InvalidateRect(self->hwnd_, nullptr, FALSE);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT MainWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    {
        LRESULT chromeRes = 0;
        if (msg == WM_NCMOUSEMOVE) {
            lastMouseClientPx_ = { -99999, -99999 };
            syncPillDeleteRevealTimer(-1);
            clearHoverState();
        }
        if (chrome_.handleMessage(hwnd_, msg, wParam, lParam, dpiScale_,
                                  [this](float x, float y) {
                                      int ctrl = CtrlNone, pill = -1, encSpk = -1;
                                      bool pillDel = false;
                                      hitTest(x, y, ctrl, pill, pillDel, encSpk);
                                      return ctrl != CtrlNone;
                                  },
                                  chromeRes)) {
            return chromeRes;
        }
    }

    switch (msg) {
        case WM_CREATE:
            dpiScale_ = ui::queryWindowDpiScale(hwnd_);
            searchEdit_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                          0, 0, 200, 24, hwnd_,
                                          reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MAIN_SEARCH_EDIT)),
                                          hInst_, nullptr);
            if (searchEdit_) {
                std::wstring cue = trW(resolveUiLanguage(cfg_.uiLanguage), StrId::MainSearchCue);
                SendMessageW(searchEdit_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue.c_str()));
                SetWindowSubclass(searchEdit_, editSubProc, 1, reinterpret_cast<DWORD_PTR>(this));
            }
            tooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                                       WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                       CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                       hwnd_, nullptr, hInst_, nullptr);
            if (tooltip_) {
                SendMessageW(tooltip_, TTM_SETDELAYTIME, TTDT_INITIAL, 350);
                SendMessageW(tooltip_, TTM_SETMAXTIPWIDTH, 0, 320);
            }
            return 0;

        case WM_GETMINMAXINFO:
            if (auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam)) {
                float sc = inDpiChange_ ? std::max(1.0f, dpiScale_) : ui::queryWindowDpiScale(hwnd_);
                mmi->ptMinTrackSize = { static_cast<LONG>(std::round(600.0f * sc)),
                                        static_cast<LONG>(std::round(440.0f * sc)) };
            }
            return 0;
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED) {
                stopAnimPacer();
                syncPillDeleteRevealTimer(-1);
                KillTimer(hwnd_, kTimerCopiedToast);
                copiedToast_ = false;
                scrollY_ = targetScrollY_;
                historyScrollX_ = targetHistoryScrollX_;
                surf_.releaseBackBuffer();
                return 0;
            }
            if (speaker_.speaking) startAnimPacer();
            updateSearchEditFontAndLayout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_WINDOWPOSCHANGED: {
            const LRESULT res = DefWindowProcW(hwnd_, msg, wParam, lParam);
            if (vsyncReady_ && lParam) {
                const auto* wp = reinterpret_cast<const WINDOWPOS*>(lParam);
                if ((wp->flags & SWP_NOMOVE) == 0) vsyncPacer_.updateTargetMonitor(hwnd_);
            }
            return res;
        }

        case WM_MOVE:
            if (vsyncReady_) vsyncPacer_.updateTargetMonitor(hwnd_);
            return 0;

        case WM_APP_MAIN_VSYNC: {
            platform::win32::VsyncFramePacer::ScopedTickAck ack(vsyncPacer_);
            tickAnimation();
            return 0;
        }

        case WM_DPICHANGED:
            ui::applyDpiChanged(hwnd_, wParam, lParam, dpiScale_, inDpiChange_,
                                [this]() { updateSearchEditFontAndLayout(); });
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_DISPLAYCHANGE:
        case WM_SETTINGCHANGE:
            handleDisplayOrThemeChange();
            return 0;

        case WM_CTLCOLOREDIT: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            const auto pal = ui::getPalette(dark_);
            SetTextColor(hdc, pal.inputFgRef);
            SetBkColor(hdc, pal.inputBgRef);
            return reinterpret_cast<LRESULT>(editBgBrush_ ? editBgBrush_ : GetStockObject(BLACK_BRUSH));
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == IDC_MAIN_SEARCH_EDIT && HIWORD(wParam) == EN_CHANGE) {
                onSearchTextChanged();
                return 0;
            }
            break;

        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd_, &pt);
            float mx = static_cast<float>(pt.x) / dpiScale_;
            float my = static_cast<float>(pt.y) / dpiScale_;
            const int rawDelta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (isPointInHistoryRail(mx, my) && historyMaxScrollX_ > 0.5f) {
                const float railStep = (msg == WM_MOUSEHWHEEL)
                    ? platform::win32::querySystemHWheelScrollDip(rawDelta, 22.0f)
                    : -platform::win32::querySystemWheelScrollDip(rawDelta, 22.0f, std::max(120.0f, clientW_ - kPadX * 2.0f));
                if (std::fabs(railStep) > 0.01f) scrollHistoryRailBy(railStep);
                return 0;
            }
            if (msg == WM_MOUSEWHEEL) {
                const float bodyViewH = std::max(22.0f, clientH_ - currentBodyTopY() - kStatusBarH);
                const float stepDip = platform::win32::querySystemWheelScrollDip(rawDelta, 22.0f, bodyViewH);
                if (std::fabs(stepDip) > 0.01f) {
                    if (maxScrollY_ > 0.5f) sentenceHover_ = {};
                    targetScrollY_ = std::clamp(targetScrollY_ - stepDip, 0.0f, maxScrollY_);
                    if (vsyncReady_) startAnimPacer();
                    else { scrollY_ = targetScrollY_; InvalidateRect(hwnd_, nullptr, FALSE); }
                }
                return 0;
            }
            break;
        }
        case WM_LBUTTONDOWN:
            handleRailMouseDown(static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_,
                                static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_);
            return 0;

        case WM_MOUSEMOVE: {
            bool chromeDirty = chrome_.clearCaptionHover(false);
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            const int mxPx = GET_X_LPARAM(lParam);
            const int myPx = GET_Y_LPARAM(lParam);
            if (!chromeDirty && !railPointerDown_ &&
                mxPx == lastMouseClientPx_.x && myPx == lastMouseClientPx_.y) {
                return 0;
            }
            lastMouseClientPx_ = { mxPx, myPx };
            lastMouseX_ = static_cast<float>(mxPx) / dpiScale_;
            lastMouseY_ = static_cast<float>(myPx) / dpiScale_;
            if (handleRailMouseMove(lastMouseX_)) return 0;
            refreshHoverAtCursor(chromeDirty);
            return 0;
        }
        case WM_CAPTURECHANGED:
            railPointerDown_ = railDragging_ = railDownPillDel_ = false;
            railDownPillId_ = 0;
            return 0;

        case WM_TIMER:
            if (wParam == kTimerCopiedToast) {
                KillTimer(hwnd_, kTimerCopiedToast);
                if (copiedToast_) {
                    copiedToast_ = false;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            if (wParam == kTimerPillDeleteReveal) {
                KillTimer(hwnd_, kTimerPillDeleteReveal);
                if (!railDragging_ && hoveredPillIdx_ >= 0 &&
                    hoveredPillIdx_ < static_cast<int>(histPills_.size()) &&
                    histPills_[static_cast<size_t>(hoveredPillIdx_)].id == pillRevealTargetId_) {
                    pillDeleteRevealed_ = true;
                    const auto& hp = histPills_[static_cast<size_t>(hoveredPillIdx_)];
                    hoveredPillDelete_ = !hp.deleteRect.empty() && hp.deleteRect.contains(lastMouseX_, lastMouseY_);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            break;

        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            lastMouseClientPx_ = { -99999, -99999 };
            lastMouseX_ = lastMouseY_ = -1.0f;
            syncPillDeleteRevealTimer(-1);
            clearHoverState();
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr,
                    (hoveredCtrl_ != 0 || hoveredPillIdx_ >= 0 || sentenceHover_.active()) ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_RBUTTONUP: {
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            int ctrl = 0, pill = -1, encSpk = -1;
            bool pillDel = false;
            hitTest(x, y, ctrl, pill, pillDel, encSpk);
            if (pill >= 0 && pill < static_cast<int>(histPills_.size())) {
                POINT sp{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd_, &sp);
                showPillContextMenu(histPills_[static_cast<size_t>(pill)].id, sp.x, sp.y);
                return 0;
            }
            break;
        }

        case WM_LBUTTONUP: {
            bool wasDragging = false;
            uint64_t downPillId = 0;
            bool downPillDel = false;
            handleRailMouseUp(wasDragging, downPillId, downPillDel);
            if (wasDragging) {
                refreshHoverAtCursor();
                return 0;
            }

            if (chrome_.clearCaptionHover(true)) InvalidateRect(hwnd_, nullptr, FALSE);
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            lastMouseX_ = x; lastMouseY_ = y;
            int ctrl = 0, pill = -1, encSpk = -1;
            bool pillDel = false;
            hitTest(x, y, ctrl, pill, pillDel, encSpk);

            if (ctrl == CtrlClearSearch) { SetWindowTextW(searchEdit_, L""); SetFocus(searchEdit_); }
            else if (ctrl == CtrlSubmit) onSubmitQuery();
            else if (ctrl == CtrlHoverPill) { if (cbs_.onToggleHoverEnabled) cbs_.onToggleHoverEnabled(); }
            else if (ctrl == CtrlSettings) { if (cbs_.onOpenSettings) cbs_.onOpenSettings(); }
            else if (ctrl == CtrlSnipTop) { if (cbs_.onStartSnip) cbs_.onStartSnip(); }
            else if (ctrl == CtrlLiveCaptionTop) { if (cbs_.onToggleLiveCaption) cbs_.onToggleLiveCaption(); }
            else if (ctrl == CtrlSetupGuide) { if (cbs_.onOpenOnboarding) cbs_.onOpenOnboarding(); }
            else if (ctrl == CtrlEnableAdmin) { if (cbs_.onEnableAdminMode) cbs_.onEnableAdminMode(); }
            else if (ctrl == CtrlGenerateAi) requestOnDemandAi();
            else if (ctrl == CtrlWordSpeaker && cbs_.onSpeak) {
                activeEncounterSpeakerIdx_ = -1;
                speaker_.clickWord((dict_.found && !dict_.headword.empty()) ? dict_.headword : currentQuery_,
                                   cbs_.onSpeak, activeSourceLang());
                if (speaker_.speaking) startAnimPacer();
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ctrl == CtrlSentSpeaker) {
                activeEncounterSpeakerIdx_ = -1;
                speakSentenceText(!ai_.sentence.text.empty() ? ai_.sentence.text : currentQuery_, activeSourceLang());
            } else if (ctrl == CtrlEncounterSpeaker && encSpk >= 0 && encSpk < static_cast<int>(wordEncounters_.size())) {
                activeEncounterSpeakerIdx_ = encSpk;
                const auto& enc = wordEncounters_[static_cast<size_t>(encSpk)];
                speakSentenceText(enc.speakText, !enc.sourceLang.empty() ? enc.sourceLang : activeSourceLang());
            } else if (ctrl == CtrlCopyResult && hasDisplay_) {
                std::string text = LookupHistoryStore::formatPlainTextForCopy(
                    currentQuery_, displayIsSentence_, dict_, hasAi_ ? &ai_ : nullptr, cfg_.targetLanguage);
                if (!text.empty()) {
                    ui::copyUtf8ToClipboard(hwnd_, text);
                    copiedToast_ = true;
                    copiedToastEndTick_ = GetTickCount64() + 1100ULL;
                    SetTimer(hwnd_, kTimerCopiedToast, 1150, nullptr);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else if (ctrl == CtrlLemmaChip && !dict_.lemma.empty()) {
                setQueryAndTrigger(dict_.lemma, isAiEffectivelyConfigured(cfg_));
            } else if (pill >= 0 && pill < static_cast<int>(histPills_.size())) {
                uint64_t id = histPills_[static_cast<size_t>(pill)].id;
                if (pillDel && downPillDel && downPillId == id) {
                    deleteHistoryItem(id);
                } else if (!downPillDel) {
                    clearSearchEditSilently(true);
                    if (selectedHistoryId_ == id && hasDisplay_) {
                        clearDisplayState();
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    } else {
                        selectHistoryItem(id, true);
                    }
                }
            } else if (hasDisplay_ && y > currentBodyTopY() && y < clientH_ - kStatusBarH && cbs_.onSpeak) {
                const float ys = y + scrollY_;
                ui::SentenceWordHover hit{};
                std::string encSrcLang = activeSourceLang();
                if (displayIsSentence_ && hasAi_ && ai_.ok && sentenceBlock_.boxH > 4.0f) {
                    hit = sentenceBlock_.hitTest(x - sentenceBoxX_, ys - sentenceBoxY_);
                } else if (!displayIsSentence_) {
                    for (const auto& enc : wordEncounters_) {
                        if (enc.sentBlock.boxH <= 4.0f) continue;
                        auto h = enc.sentBlock.hitTest(x - enc.boxX, ys - enc.boxY);
                        if (h.active()) {
                            hit = std::move(h);
                            if (!enc.sourceLang.empty()) encSrcLang = enc.sourceLang;
                            break;
                        }
                    }
                }
                if (hit.hasSpeakText()) {
                    const std::string lang = (hit.side == ui::SentenceSide::Translation)
                        ? normalizeLanguageHintTag(cfg_.targetLanguage)
                        : encSrcLang;
                    speaker_.clickInlineWord(hit.speakText, cbs_.onSpeak, lang);
                    if (speaker_.speaking) startAnimPacer();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else if (searchBoxRect_.contains(x, y) && searchEdit_) {
                SetFocus(searchEdit_);
            }
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            renderToDC(dc, &ps.rcPaint);
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_PRINTCLIENT:
            renderToDC(reinterpret_cast<HDC>(wParam));
            return 0;

        case WM_CLOSE:
            hide();
            return 0;

        case WM_DESTROY:
            stopAnimPacer();
            vsyncPacer_.shutdown();
            vsyncReady_ = false;
            cachedTips_ = {};
            KillTimer(hwnd_, kTimerCopiedToast);
            KillTimer(hwnd_, kTimerPillDeleteReveal);
            if (searchEdit_) { RemoveWindowSubclass(searchEdit_, editSubProc, 1); searchEdit_ = nullptr; }
            tooltip_ = nullptr;
            return 0;

        default: break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
