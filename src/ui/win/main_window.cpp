#include "ui/win/main_window.h"
#include "platform/platform.h"
#include "platform/win/win32_window_utils.h"
#include "ai/ai_client.h"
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
constexpr UINT kCtxCmdRemove = 6101;
constexpr UINT kCtxCmdClear = 6102;
constexpr UINT_PTR kTimerCopiedToast = 7101;
constexpr UINT_PTR kTimerPillDeleteReveal = 7102;
constexpr UINT kPillDeleteRevealDelayMs = 260;

} // namespace

MainWindow::~MainWindow() { destroy(); }

bool MainWindow::initD2D() {
    if (!surf_.initMinimal(true)) return false;
    rebuildTextFormats();
    return surf_.ensureRenderTarget();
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
    if (!hwnd_ || !tooltip_) return;
    TOOLINFOW probe{ sizeof(probe), 0, hwnd_, id };
    BOOL exists = static_cast<BOOL>(SendMessageW(tooltip_, TTM_GETTOOLINFOW, 0, reinterpret_cast<LPARAM>(&probe)));
    TOOLINFOW ti{ sizeof(ti), TTF_SUBCLASS, hwnd_, id };
    ti.rect = { static_cast<LONG>(std::round(rDip.left * dpiScale_)),
                static_cast<LONG>(std::round(rDip.top * dpiScale_)),
                static_cast<LONG>(std::round(rDip.right * dpiScale_)),
                static_cast<LONG>(std::round(rDip.bottom * dpiScale_)) };
    ti.lpszText = const_cast<wchar_t*>(text);
    if (!exists) {
        SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    } else {
        SendMessageW(tooltip_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
        SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
}

void MainWindow::updateTooltips() {
    if (!hwnd_ || !tooltip_) return;
    UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    upsertTooltipRect(kTipIdSettings, settingsBtnRect_, trW(uiLang, StrId::Settings).c_str());
    if (!snipBtnRect_.empty()) {
        upsertTooltipRect(kTipIdSnipTop, snipBtnRect_, trW(uiLang, StrId::MainSnipRegion).c_str());
    }
    if (!captionBtnRect_.empty()) {
        upsertTooltipRect(kTipIdLiveCaptionTop, captionBtnRect_,
                          trW(uiLang, liveCaptionActive_ ? StrId::MainLiveCaptionActive : StrId::MainLiveCaption).c_str());
    }
    upsertTooltipRect(kTipIdHoverPill, hoverPillRect_,
                      trW(uiLang, cfg_.enabled ? StrId::MainTipHoverActive : StrId::MainTipHoverPaused).c_str());
}

void MainWindow::clampWindowToWorkArea(UINT extraFlags) {
    if (!hwnd_ || IsZoomed(hwnd_)) return;
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    HMONITOR hMon = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return;
    int w = std::min<int>(wr.right - wr.left, mi.rcWork.right - mi.rcWork.left - 24);
    int h = std::min<int>(wr.bottom - wr.top, mi.rcWork.bottom - mi.rcWork.top - 24);
    int x = wr.left, y = wr.top;
    ui::clampRectToMonitorWorkArea(x, y, w, h, hMon, 12);
    SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER | extraFlags);
}

void MainWindow::clearSearchEditSilently(bool onlyIfNonEmpty) {
    if (onlyIfNonEmpty && searchText_.empty()) return;
    if (searchEdit_) {
        suppressEditChange_ = true;
        SetWindowTextW(searchEdit_, L"");
        suppressEditChange_ = false;
    }
    searchText_.clear();
}

void MainWindow::resetPillHoverState() {
    hoveredPillIdx_ = -1;
    hoveredPillDelete_ = false;
    syncPillDeleteRevealTimer(-1);
}

void MainWindow::clearHoverState() {
    if (hoveredCtrl_ != CtrlNone || hoveredPillIdx_ >= 0 || hoveredPillDelete_ ||
        hoveredEncounterIdx_ >= 0 || hoveredEncounterSpeakerIdx_ >= 0 || sentenceHover_.active()) {
        hoveredCtrl_ = CtrlNone;
        hoveredPillIdx_ = -1;
        hoveredPillDelete_ = false;
        hoveredEncounterIdx_ = -1;
        hoveredEncounterSpeakerIdx_ = -1;
        sentenceHover_ = {};
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::populateWordDict(bool applyAiGaps) {
    if (displayIsSentence_ || currentQuery_.empty() || !cbs_.onOfflineLookup) return;
    dict_ = cbs_.onOfflineLookup(currentQuery_);
    if (applyAiGaps && hasAi_ && ai_.ok) {
        if (dict_.headword.empty()) dict_.headword = dict_.queriedWord = currentQuery_;
        applyAiDictionaryGaps(dict_, ai_, cfg_.targetLanguage, cbs_.onOfflineLookup);
    }
}

void MainWindow::scrollHistoryRailBy(float delta) {
    historyScrollX_ = std::max(0.0f, std::min(historyMaxScrollX_, historyScrollX_ + delta));
    InvalidateRect(hwnd_, nullptr, FALSE);
    UpdateWindow(hwnd_);
    refreshHoverAtCursor();
}

void MainWindow::speakSentenceText(const std::string& text) {
    speaker_.clickSentence(text,
        [this](const std::string& t) { return cbs_.onSpeak ? cbs_.onSpeak(t) : 0ULL; },
        [this]() { if (cbs_.onStopSpeak) cbs_.onStopSpeak(); });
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
    scrollY_ = 0.0f;
    dict_ = DictEntry{};
    if (!displayIsSentence_ && cbs_.onOfflineLookup) {
        dict_ = cbs_.onOfflineLookup(q);
    }
}

std::wstring MainWindow::formatHoverPillText() const {
    UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    if (!cfg_.enabled) return trW(uiLang, StrId::MainHoverPaused);
    return trFmtW(uiLang, StrId::MainHoverActiveFmt,
                  utf8ToWide(formatShortcut(cfg_.shortcutVks)),
                  std::to_wstring(cfg_.holdMs));
}

void MainWindow::syncHistoryPills() {
    if (!cfg_.historyEnabled || !history_ || history_->empty()) {
        pillSnapshots_.clear();
        historyScrollX_ = 0.0f;
        historyMaxScrollX_ = 0.0f;
        return;
    }
    std::unordered_map<uint64_t, PillSnapshot> prevById;
    prevById.reserve(pillSnapshots_.size());
    for (auto& old : pillSnapshots_) prevById.emplace(old.id, std::move(old));

    pillSnapshots_.clear();
    const auto& items = history_->items();
    pillSnapshots_.reserve(items.size());
    for (const auto& it : items) {
        std::wstring lbl = utf8ToWide(it.query);
        float cachedW = 0.0f;
        auto pit = prevById.find(it.id);
        if (pit != prevById.end() && pit->second.label == lbl) {
            cachedW = pit->second.widthDip;
        }
        pillSnapshots_.push_back({ it.id, std::move(lbl), cachedW });
    }
}

float MainWindow::currentBodyTopY() const {
    return !pillSnapshots_.empty() ? (kHeaderH + kRailH) : kHeaderH;
}

bool MainWindow::isPointInHistoryRail(float x, float y) const {
    return !pillSnapshots_.empty() &&
           x >= kPadX - 4.0f && x <= clientW_ - kPadX + 4.0f &&
           y >= kHeaderH && y <= kHeaderH + kRailH;
}

bool MainWindow::create(HINSTANCE hInst, const AppConfig& cfg, size_t totalDictEntries,
                        const LookupHistoryStore* history, Callbacks cbs) {
    hInst_ = hInst;
    cfg_ = cfg;
    totalDictEntries_ = totalDictEntries;
    hasTouchpad_ = platform::detectTouchpadCapabilities().hasTouchpad;
    history_ = history;
    cbs_ = std::move(cbs);
    if (!initD2D()) return false;

    appIcons_.load(hInst_);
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

    appIcons_.applyTo(hwnd_);
    chrome_.attach(hwnd_);
    syncHistoryPills();
    updateThemeAndTitlebar();
    updateSearchEditFontAndLayout();
    return true;
}

void MainWindow::destroy() {
    surf_.releaseTargetOnly();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    appIcons_.reset();
}

void MainWindow::showAndFocus() {
    if (!hwnd_) return;
    if (!isVisible()) {
        clearSearchEditSilently();
        clearDisplayState();
        syncHistoryPills();
        historyScrollX_ = 0.0f;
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
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    surf_.releaseBackBuffer();
}

void MainWindow::updateConfig(const AppConfig& cfg, size_t totalDictEntries) {
    cfg_ = cfg;
    totalDictEntries_ = totalDictEntries;
    hasTouchpad_ = platform::detectTouchpadCapabilities().hasTouchpad;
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
    if (wordReplaced) historyScrollX_ = 0.0f;
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::onHistoryUpdated(uint64_t affectedId, bool scrollRailToStart) {
    if (!history_) return;
    // Adding to history only updates the pill rail — never hijacks the welcome page or current view.
    // If the user already opened this exact item while its background AI/alignment was finishing, refresh it.
    syncHistoryPills();
    if (scrollRailToStart) historyScrollX_ = 0.0f;
    if (affectedId != 0 && selectedHistoryId_ == affectedId && hasDisplay_) {
        selectHistoryItem(affectedId, false);
        return;
    }
    if (hwnd_ && IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::setSpeaking(uint64_t gen, bool speaking) {
    if (speaker_.onTtsState(gen, speaking) && hwnd_ && IsWindowVisible(hwnd_)) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::handleDisplayOrThemeChange() {
    surf_.releaseTargetOnly();
    updateThemeAndTitlebar();
    updateSearchEditFontAndLayout();
    if (hwnd_ && IsWindowVisible(hwnd_)) {
        clampWindowToWorkArea(SWP_NOACTIVATE);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::setQueryAndTrigger(const std::string& query, bool runAi) {
    if (!searchEdit_) return;
    ui::setEditTextUtf8(searchEdit_, query);
    onSearchTextChanged();
    if (runAi) onSubmitQuery();
}

void MainWindow::clearDisplayState() {
    selectedHistoryId_ = 0;
    activeReqId_ = 0;
    hasDisplay_ = false;
    displayIsSentence_ = false;
    aiLoading_ = false;
    hasAi_ = false;
    currentQuery_.clear();
    dict_ = DictEntry{};
    ai_ = AiExplainResult{};
    currentOrigin_ = LookupOrigin::ManualSearch;
    currentLookupCount_ = 0;
    currentContexts_.clear();
    currentTimestampMs_ = 0;
    scrollY_ = 0.0f;
    activeEncounterSpeakerIdx_ = -1;
    speaker_.reset();
    rebuildContentLayouts();
}

void MainWindow::selectHistoryItem(uint64_t id, bool resetScroll) {
    const LookupHistoryItem* item = history_ ? history_->findById(id) : nullptr;
    if (!item) {
        clearDisplayState();
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    selectedHistoryId_ = item->id;
    activeReqId_ = 0; // Never regenerate LLM when selecting cached history!
    aiLoading_ = false;
    hasDisplay_ = true;
    displayIsSentence_ = item->isSentence;
    currentQuery_ = item->query;
    currentOrigin_ = item->origin;
    currentLookupCount_ = std::max(1, item->lookupCount);
    currentContexts_ = item->contexts;
    currentTimestampMs_ = item->timestampMs;
    hasAi_ = item->hasAi && item->ai.ok;
    ai_ = hasAi_ ? item->ai : AiExplainResult{};
    dict_ = DictEntry{};
    if (resetScroll) scrollY_ = 0.0f;
    copiedToast_ = false;
    activeEncounterSpeakerIdx_ = -1;
    speaker_.reset();

    populateWordDict(true);
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::deleteHistoryItem(uint64_t id) {
    if (!cbs_.onDeleteHistory || !history_) return;
    bool wasSelected = (selectedHistoryId_ == id);
    cbs_.onDeleteHistory(id);

    if (wasSelected) {
        clearSearchEditSilently(true);
        clearDisplayState();
    }
    syncHistoryPills();
    resetPillHoverState();
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
        refreshHoverAtCursor();
    }
}

void MainWindow::clearAllHistory() {
    if (!cbs_.onClearHistory) return;
    cbs_.onClearHistory();
    clearSearchEditSilently();
    clearDisplayState();
    syncHistoryPills();
    historyScrollX_ = 0.0f;
    resetPillHoverState();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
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

void MainWindow::showPillContextMenu(uint64_t itemId, int screenX, int screenY) {
    if (!hwnd_) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    UiLang lang = resolveUiLanguage(cfg_.uiLanguage);
    AppendMenuW(menu, MF_STRING, kCtxCmdRemove, trW(lang, StrId::MainHistoryDeleteTip).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCtxCmdClear, trW(lang, StrId::MainHistoryClear).c_str());
    UINT cmd = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenX, screenY, 0, hwnd_, nullptr));
    DestroyMenu(menu);
    if (cmd == kCtxCmdRemove) deleteHistoryItem(itemId);
    else if (cmd == kCtxCmdClear) clearAllHistory();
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

void MainWindow::syncPillDeleteRevealTimer(int nextPillIdx) {
    uint64_t nextId = (nextPillIdx >= 0 && nextPillIdx < static_cast<int>(histPills_.size()))
        ? histPills_[static_cast<size_t>(nextPillIdx)].id : 0;
    if (nextId == pillRevealTargetId_) return;
    if (hwnd_) KillTimer(hwnd_, kTimerPillDeleteReveal);
    pillRevealTargetId_ = nextId;
    pillDeleteRevealed_ = false;
    if (nextId != 0 && hwnd_ && !railDragging_) {
        SetTimer(hwnd_, kTimerPillDeleteReveal, kPillDeleteRevealDelayMs, nullptr);
    }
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
        } else if (!displayIsSentence_) {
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
    if (forceRepaint || nextCtrl != hoveredCtrl_ || nextPill != hoveredPillIdx_ ||
        nextPillDel != hoveredPillDelete_ || nextEncIdx != hoveredEncounterIdx_ ||
        nextEncSpk != hoveredEncounterSpeakerIdx_ || nextSentHover != sentenceHover_) {
        hoveredCtrl_ = nextCtrl;
        hoveredPillIdx_ = nextPill;
        hoveredPillDelete_ = nextPillDel;
        hoveredEncounterIdx_ = nextEncIdx;
        hoveredEncounterSpeakerIdx_ = nextEncSpk;
        sentenceHover_ = std::move(nextSentHover);
        InvalidateRect(hwnd_, nullptr, FALSE);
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
            updateSearchEditFontAndLayout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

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
                    scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_ - stepDip));
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            break;
        }

        case WM_LBUTTONDOWN: {
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            railDownPillId_ = 0;
            railDownPillDel_ = false;
            if (isPointInHistoryRail(x, y)) {
                int ctrl = 0, pill = -1, encSpk = -1;
                bool pillDel = false;
                hitTest(x, y, ctrl, pill, pillDel, encSpk);
                if (pill >= 0 && pill < static_cast<int>(histPills_.size())) {
                    railDownPillId_ = histPills_[static_cast<size_t>(pill)].id;
                    railDownPillDel_ = pillDel;
                }
                if (!pillDel && historyMaxScrollX_ > 0.5f) {
                    railPointerDown_ = true;
                    railDragging_ = false;
                    railDragStartX_ = x;
                    railDragStartScrollX_ = historyScrollX_;
                    SetCapture(hwnd_);
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            bool chromeDirty = chrome_.clearCaptionHover(false);
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            lastMouseX_ = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            lastMouseY_ = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;

            if (railPointerDown_) {
                float dx = lastMouseX_ - railDragStartX_;
                if (!railDragging_ && std::fabs(dx) > 5.0f) railDragging_ = true;
                if (railDragging_) {
                    historyScrollX_ = std::max(0.0f, std::min(historyMaxScrollX_, railDragStartScrollX_ - dx));
                    hoveredPillIdx_ = -1;
                    hoveredPillDelete_ = false;
                    syncPillDeleteRevealTimer(-1);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
            }
            refreshHoverAtCursor(chromeDirty);
            return 0;
        }

        case WM_CAPTURECHANGED:
            railPointerDown_ = false;
            railDragging_ = false;
            railDownPillId_ = 0;
            railDownPillDel_ = false;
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
            bool wasDragging = railDragging_;
            uint64_t downPillId = railDownPillId_;
            bool downPillDel = railDownPillDel_;
            railDownPillId_ = 0;
            railDownPillDel_ = false;
            if (railPointerDown_) {
                railPointerDown_ = false;
                railDragging_ = false;
                if (GetCapture() == hwnd_) ReleaseCapture();
            }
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
            else if (ctrl == CtrlGenerateAi) requestOnDemandAi();
            else if (ctrl == CtrlWordSpeaker && cbs_.onSpeak) {
                activeEncounterSpeakerIdx_ = -1;
                speaker_.clickWord((dict_.found && !dict_.headword.empty()) ? dict_.headword : currentQuery_, cbs_.onSpeak);
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ctrl == CtrlSentSpeaker) {
                activeEncounterSpeakerIdx_ = -1;
                speakSentenceText(!ai_.sentence.text.empty() ? ai_.sentence.text : currentQuery_);
            } else if (ctrl == CtrlEncounterSpeaker && encSpk >= 0 && encSpk < static_cast<int>(wordEncounters_.size())) {
                activeEncounterSpeakerIdx_ = encSpk;
                speakSentenceText(wordEncounters_[static_cast<size_t>(encSpk)].speakText);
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
                if (displayIsSentence_ && hasAi_ && ai_.ok && sentenceBlock_.boxH > 4.0f) {
                    hit = sentenceBlock_.hitTest(x - sentenceBoxX_, ys - sentenceBoxY_);
                } else if (!displayIsSentence_) {
                    for (const auto& enc : wordEncounters_) {
                        if (enc.sentBlock.boxH <= 4.0f) continue;
                        auto h = enc.sentBlock.hitTest(x - enc.boxX, ys - enc.boxY);
                        if (h.active()) { hit = std::move(h); break; }
                    }
                }
                if (hit.hasSpeakText()) {
                    speaker_.clickInlineWord(hit.speakText, cbs_.onSpeak);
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
            renderToDC(dc);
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
