#include "ui/win/main_window.h"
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
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr wchar_t kMainWndClass[] = L"HoverDict_MainWindow";
constexpr int IDC_MAIN_SEARCH_EDIT = 5001;
constexpr UINT_PTR kTipIdSettings = 1;
constexpr UINT_PTR kTipIdHoverPill = 2;
constexpr UINT_PTR kTipIdPreviewTop = 3;
constexpr UINT_PTR kTipIdSnipTop = 4;
constexpr UINT_PTR kTipIdHistPill = 5;
constexpr UINT kCtxCmdRemove = 6101;
constexpr UINT kCtxCmdClear = 6102;
constexpr UINT_PTR kTimerCopiedToast = 7101;
constexpr UINT_PTR kTimerPillDeleteReveal = 7102;
constexpr UINT kPillDeleteRevealDelayMs = 260;
constexpr float kTitleBarH = ui::kTitleBarH;
constexpr float kHeaderH = 94.0f;
constexpr float kRailH = 40.0f;
constexpr float kStatusBarH = 28.0f;
constexpr float kPadX = ui::kSpace2XL;

constexpr ui::DictFontSizes kMainFontSizes{
    26.0f, 13.5f, 11.0f, 11.5f, 11.5f, 12.0f,
    14.0f, 22.0f, 12.0f, 12.5f,
    14.0f, 21.5f, 14.0f, 22.0f
};

std::wstring buildPillTooltipW(const LookupHistoryItem& item, int64_t nowMs, UiLang lang) {
    std::string out;
    if (item.origin == LookupOrigin::HoverPick) {
        std::string loc = LookupHistoryStore::formatPickLocation(item);
        if (!loc.empty()) out = trFmtUtf8(lang, StrId::MainPickedFromFmt, loc);
    } else {
        out = trUtf8(lang, StrId::MainManualSearchTag);
    }
    std::string rel = LookupHistoryStore::formatRelativeTime(item.timestampMs, nowMs, lang);
    if (!rel.empty()) {
        if (!out.empty()) out += " \xC2\xB7 ";
        out += rel;
    }
    if (!item.summaryPreview.empty()) {
        if (!out.empty()) out += "\n";
        out += item.summaryPreview;
    }
    return utf8ToWide(out);
}

} // namespace

MainWindow::~MainWindow() { destroy(); }

bool MainWindow::initD2D() {
    if (!surf_.initMinimal(true)) return false;
    rebuildTextFormats();
    return surf_.ensureRenderTarget();
}

void MainWindow::rebuildTextFormats() {
    IDWriteFactory* dw = surf_.dwrite();
    if (!dw) return;
    UiLang lang = resolveUiLanguage(cfg_.uiLanguage);
    if (dictFmt_.built && dictFmt_.builtLang == lang) return;

    dictFmt_.rebuild(dw, lang, kMainFontSizes);
    ui::ResolvedFontFamilies fam = ui::resolveFontFamilies(dw, lang);
    ui::createTextFormat(dw, fam.display.c_str(), fam.uiLocale.c_str(), DWRITE_FONT_WEIGHT_SEMI_BOLD,
                         14.0f, false, 0.0f, fmtTitle_);
    ui::createTextFormat(dw, fam.ui.c_str(), fam.uiLocale.c_str(), DWRITE_FONT_WEIGHT_NORMAL,
                         fam.isCjkPrimary ? 12.5f : 12.0f, true, 0.0f, fmtSmall_);
    ui::createTextFormat(dw, fam.ui.c_str(), fam.uiLocale.c_str(), DWRITE_FONT_WEIGHT_MEDIUM,
                         fam.isCjkPrimary ? 12.5f : 12.0f, false, 0.0f, fmtPill_);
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

void MainWindow::updateTooltips() {
    if (!hwnd_ || !tooltip_) return;
    auto setToolRect = [&](UINT_PTR id, const RectF& rDip, const wchar_t* text) {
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
    };
    UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    setToolRect(kTipIdSettings, settingsBtnRect_, trW(uiLang, StrId::Settings).c_str());
    setToolRect(kTipIdPreviewTop, previewTopBtnRect_, trW(uiLang, StrId::MainPreviewPopup).c_str());
    if (!snipBtnRect_.empty()) {
        setToolRect(kTipIdSnipTop, snipBtnRect_, trW(uiLang, StrId::MainSnipRegion).c_str());
    }
    setToolRect(kTipIdHoverPill, hoverPillRect_,
                trW(uiLang, cfg_.enabled ? StrId::MainTipHoverActive : StrId::MainTipHoverPaused).c_str());
}

void MainWindow::updateHistoryPillTooltip() {
    if (!hwnd_ || !tooltip_) return;
    uint64_t nextId = (hoveredPillIdx_ >= 0 && hoveredPillIdx_ < static_cast<int>(histPills_.size()))
        ? histPills_[static_cast<size_t>(hoveredPillIdx_)].id : 0;
    if (nextId == lastTooltipPillId_) return;
    lastTooltipPillId_ = nextId;

    TOOLINFOW probe{ sizeof(probe), 0, hwnd_, kTipIdHistPill };
    BOOL exists = static_cast<BOOL>(SendMessageW(tooltip_, TTM_GETTOOLINFOW, 0, reinterpret_cast<LPARAM>(&probe)));
    if (nextId == 0) {
        if (exists) {
            TOOLINFOW emptyTi{ sizeof(emptyTi), TTF_SUBCLASS, hwnd_, kTipIdHistPill };
            emptyTi.rect = { 0, 0, 0, 0 };
            emptyTi.lpszText = const_cast<wchar_t*>(L"");
            SendMessageW(tooltip_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&emptyTi));
        }
        return;
    }
    const auto& hp = histPills_[static_cast<size_t>(hoveredPillIdx_)];
    TOOLINFOW ti{ sizeof(ti), TTF_SUBCLASS, hwnd_, kTipIdHistPill };
    ti.rect = { static_cast<LONG>(std::round(hp.pillRect.left * dpiScale_)),
                static_cast<LONG>(std::round(hp.pillRect.top * dpiScale_)),
                static_cast<LONG>(std::round(hp.pillRect.right * dpiScale_)),
                static_cast<LONG>(std::round(hp.pillRect.bottom * dpiScale_)) };
    ti.lpszText = const_cast<wchar_t*>(hp.tooltipText.c_str());
    if (!exists) {
        SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    } else {
        SendMessageW(tooltip_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
        SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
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
    pillSnapshots_.clear();
    if (!cfg_.historyEnabled || !history_ || history_->empty()) {
        historyScrollX_ = 0.0f;
        historyMaxScrollX_ = 0.0f;
        return;
    }
    const UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    const int64_t nowMs = LookupHistoryStore::nowEpochMs();
    const auto& items = history_->items();

    std::unordered_map<std::string, int> queryCounts;
    for (const auto& it : items) {
        queryCounts[toLowerUtf8(it.query, false)]++;
    }
    pillSnapshots_.reserve(items.size());
    for (const auto& it : items) {
        std::string lbl = it.query;
        if (queryCounts[toLowerUtf8(it.query, false)] > 1 && !it.sourceApp.empty()) {
            lbl += " \xC2\xB7 " + LookupHistoryStore::cleanSourceAppName(it.sourceApp);
        }
        pillSnapshots_.push_back({ it.id, utf8ToWide(lbl), buildPillTooltipW(it, nowMs, uiLang) });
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

void MainWindow::updateSearchEditFontAndLayout() {
    if (!hwnd_) return;
    UINT dpi = GetDpiForWindow(hwnd_);
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi ? dpi : 96) / 96.0f);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;
    chrome_.updateLayout(clientW_);

    auto measureW = [&](const std::wstring& s, IDWriteTextFormat* fmt, float maxW) -> float {
        if (!surf_.dwrite() || !fmt || s.empty()) return 0.0f;
        ComPtr<IDWriteTextLayout> tl;
        if (SUCCEEDED(surf_.dwrite()->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, maxW, 24.0f, &tl)) && tl) {
            DWRITE_TEXT_METRICS tm{};
            tl->GetMetrics(&tm);
            return std::ceil(tm.width);
        }
        return 0.0f;
    };

    const float sepX = clientW_ - chrome_.captionButtonsTotalWidth() - 5.0f;
    const float btnTop = (kTitleBarH - 28.0f) * 0.5f;
    settingsBtnRect_ = { sepX - 36.0f, btnTop, sepX - 6.0f, btnTop + 28.0f };
    previewTopBtnRect_ = { settingsBtnRect_.left - 34.0f, btnTop, settingsBtnRect_.left - 4.0f, btnTop + 28.0f };
    float rightEdge = previewTopBtnRect_.left;
    if (cbs_.onStartSnip) {
        snipBtnRect_ = { rightEdge - 34.0f, btnTop, rightEdge - 4.0f, btnTop + 28.0f };
        rightEdge = snipBtnRect_.left;
    } else {
        snipBtnRect_ = {};
    }

    float hoverPillW = std::max(80.0f, measureW(formatHoverPillText(), dictFmt_.badge.Get(), 300.0f) + 32.0f);
    if (hoverPillW <= 80.5f) hoverPillW = 186.0f;
    const float pillTop = (kTitleBarH - 26.0f) * 0.5f;
    hoverPillRect_ = { rightEdge - 8.0f - hoverPillW, pillTop, rightEdge - 8.0f, pillTop + 26.0f };

    const float searchH = 38.0f;
    const float searchY = kTitleBarH + (kHeaderH - kTitleBarH - searchH) * 0.5f;
    const UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    float submitW = std::max({ 96.0f,
                               measureW(trW(uiLang, StrId::Lookup), dictFmt_.section.Get(), 220.0f) + 34.0f,
                               measureW(trW(uiLang, StrId::Translate), dictFmt_.section.Get(), 220.0f) + 34.0f });
    ui::HStack searchRow({ kPadX, searchY, clientW_ - kPadX, searchY + searchH }, 10.0f);
    translateBtnRect_ = searchRow.takeRight(submitW, searchH);
    searchBoxRect_ = searchRow.takeRemaining(searchH);
    clearBtnRect_ = ui::alignV({ searchBoxRect_.right - 32.0f, searchBoxRect_.top,
                                 searchBoxRect_.right - 8.0f, searchBoxRect_.bottom }, 24.0f);
    updateTooltips();

    if (searchEdit_) {
        if (!editFont_ || std::fabs(editFontDpi_ - dpiScale_) > 0.01f || editFontLang_ != uiLang) {
            if (HFONT newFont = CreateFontW(-static_cast<int>(std::round(15.0f * dpiScale_)), 0, 0, 0, FW_NORMAL,
                                            FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                            ui::preferredEditFontForUiLang(uiLang))) {
                SendMessageW(searchEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(newFont), FALSE);
                if (editFont_) DeleteObject(editFont_);
                editFont_ = newFont;
                editFontDpi_ = dpiScale_;
                editFontLang_ = uiLang;

                HDC dc = GetDC(searchEdit_);
                HGDIOBJ old = SelectObject(dc, editFont_);
                TEXTMETRICW tm{};
                GetTextMetricsW(dc, &tm);
                SelectObject(dc, old);
                ReleaseDC(searchEdit_, dc);
                editHeightPx_ = std::max(18, static_cast<int>(tm.tmHeight + 2));
            }
        }
        int boxTopPx = static_cast<int>(std::round(searchBoxRect_.top * dpiScale_));
        int boxHPx = static_cast<int>(std::round(searchH * dpiScale_));
        MoveWindow(searchEdit_,
                   static_cast<int>(std::round((searchBoxRect_.left + 14.0f) * dpiScale_)),
                   boxTopPx + (boxHPx - editHeightPx_) / 2,
                   std::max(60, static_cast<int>(std::round((searchBoxRect_.width() - 50.0f) * dpiScale_))),
                   editHeightPx_, TRUE);
    }
    rebuildContentLayouts();
}

bool MainWindow::create(HINSTANCE hInst, const AppConfig& cfg, size_t totalDictEntries,
                        const LookupHistoryStore* history, Callbacks cbs) {
    hInst_ = hInst;
    cfg_ = cfg;
    totalDictEntries_ = totalDictEntries;
    history_ = history;
    cbs_ = std::move(cbs);
    if (!initD2D()) return false;

    appIcons_.load(hInst_);
    WNDCLASSEXW wc{ sizeof(wc), CS_HREDRAW | CS_VREDRAW,
                    ui::windowThunk<MainWindow, &MainWindow::hwnd_, &MainWindow::handleMessage>,
                    0, 0, hInst_, nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, kMainWndClass, nullptr };
    applyAppIconToWndClass(wc, hInst_);
    RegisterClassExW(&wc);

    UINT sysDpi = std::max<UINT>(96, GetDpiForSystem());
    float sc = static_cast<float>(sysDpi) / 96.0f;
    SIZE outer = ui::CustomWindowChrome::outerSizeForClient(
        static_cast<int>(std::round(780 * sc)), static_cast<int>(std::round(588 * sc)), sysDpi);
    POINT pos = ui::centerWindowOnCursorMonitor(outer.cx, outer.cy, false);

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
        if (searchEdit_) {
            suppressEditChange_ = true;
            SetWindowTextW(searchEdit_, L"");
            suppressEditChange_ = false;
        }
        searchText_.clear();
        clearDisplayState();
        syncHistoryPills();
        historyScrollX_ = 0.0f;
    }
    if (!IsZoomed(hwnd_)) {
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST), &mi)) {
            int w = std::min<int>(wr.right - wr.left, mi.rcWork.right - mi.rcWork.left - 24);
            int h = std::min<int>(wr.bottom - wr.top, mi.rcWork.bottom - mi.rcWork.top - 24);
            int x = std::max<int>(mi.rcWork.left + 12, std::min<int>(mi.rcWork.right - w - 12, wr.left));
            int y = std::max<int>(mi.rcWork.top + 12, std::min<int>(mi.rcWork.bottom - h - 12, wr.top));
            SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER);
        }
    }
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
    if (hasDisplay_ && !displayIsSentence_ && !currentQuery_.empty() && cbs_.onOfflineLookup) {
        dict_ = cbs_.onOfflineLookup(currentQuery_);
        if (hasAi_ && ai_.ok) {
            if (dict_.headword.empty()) dict_.headword = dict_.queriedWord = currentQuery_;
            applyAiDictionaryGaps(dict_, ai_, cfg_.targetLanguage, cbs_.onOfflineLookup);
        }
    }
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::setAiServerStatus(const std::string& statusText, bool ready) {
    aiStatusText_ = statusText;
    aiReady_ = ready;
    if (hwnd_ && IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::applyAiResult(uint64_t reqId, const AiExplainResult& ai) {
    if (reqId != activeReqId_) return;
    aiLoading_ = false;
    ai_ = ai;
    hasAi_ = true;
    if (ai_.ok && !displayIsSentence_ && !currentQuery_.empty()) {
        if (dict_.headword.empty()) dict_.headword = dict_.queriedWord = currentQuery_;
        applyAiDictionaryGaps(dict_, ai_, cfg_.targetLanguage, cbs_.onOfflineLookup);
    }
    syncHistoryPills();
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
        if (!IsZoomed(hwnd_)) {
            RECT wr{};
            GetWindowRect(hwnd_, &wr);
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST), &mi)) {
                int w = std::min<int>(wr.right - wr.left, mi.rcWork.right - mi.rcWork.left - 24);
                int h = std::min<int>(wr.bottom - wr.top, mi.rcWork.bottom - mi.rcWork.top - 24);
                int x = std::max<int>(mi.rcWork.left + 12, std::min<int>(mi.rcWork.right - w - 12, wr.left));
                int y = std::max<int>(mi.rcWork.top + 12, std::min<int>(mi.rcWork.bottom - h - 12, wr.top));
                SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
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
    currentPickLocation_.clear();
    currentSourceSentence_.clear();
    currentTimestampMs_ = 0;
    scrollY_ = 0.0f;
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
    currentPickLocation_ = LookupHistoryStore::formatPickLocation(*item);
    currentSourceSentence_ = item->sourceSentence;
    currentTimestampMs_ = item->timestampMs;
    hasAi_ = item->hasAi && item->ai.ok;
    ai_ = hasAi_ ? item->ai : AiExplainResult{};
    dict_ = DictEntry{};
    if (resetScroll) scrollY_ = 0.0f;
    copiedToast_ = false;
    speaker_.reset();

    if (!displayIsSentence_ && cbs_.onOfflineLookup) {
        dict_ = cbs_.onOfflineLookup(currentQuery_);
        if (hasAi_) {
            if (dict_.headword.empty()) dict_.headword = dict_.queriedWord = currentQuery_;
            applyAiDictionaryGaps(dict_, ai_, cfg_.targetLanguage, cbs_.onOfflineLookup);
        }
    }
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::deleteHistoryItem(uint64_t id) {
    if (!cbs_.onDeleteHistory || !history_) return;
    bool wasSelected = (selectedHistoryId_ == id);
    cbs_.onDeleteHistory(id);

    if (wasSelected) {
        if (searchEdit_ && !searchText_.empty()) {
            suppressEditChange_ = true;
            SetWindowTextW(searchEdit_, L"");
            suppressEditChange_ = false;
            searchText_.clear();
        }
        clearDisplayState();
    }
    syncHistoryPills();
    hoveredPillIdx_ = -1;
    hoveredPillDelete_ = false;
    syncPillDeleteRevealTimer(-1);
    lastTooltipPillId_ = 0;
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
        refreshHoverAtCursor();
    }
}

void MainWindow::clearAllHistory() {
    if (!cbs_.onClearHistory) return;
    cbs_.onClearHistory();
    if (searchEdit_) {
        suppressEditChange_ = true;
        SetWindowTextW(searchEdit_, L"");
        suppressEditChange_ = false;
    }
    searchText_.clear();
    clearDisplayState();
    syncHistoryPills();
    historyScrollX_ = 0.0f;
    hoveredPillIdx_ = -1;
    hoveredPillDelete_ = false;
    syncPillDeleteRevealTimer(-1);
    lastTooltipPillId_ = 0;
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
    searchText_ = q;

    if (searchText_.empty()) {
        clearDisplayState();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    selectedHistoryId_ = 0;
    activeReqId_ = 0;
    hasDisplay_ = true;
    displayIsSentence_ = (searchText_.find(' ') != std::string::npos || searchText_.size() > 40);
    currentQuery_ = searchText_;
    currentOrigin_ = LookupOrigin::ManualSearch;
    currentPickLocation_.clear();
    currentSourceSentence_.clear();
    currentTimestampMs_ = 0;
    scrollY_ = 0.0f;
    hasAi_ = false;
    aiLoading_ = false;
    ai_ = AiExplainResult{};
    dict_ = DictEntry{};
    speaker_.reset();
    if (!displayIsSentence_ && cbs_.onOfflineLookup) {
        dict_ = cbs_.onOfflineLookup(currentQuery_);
    }
    rebuildContentLayouts();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::onSubmitQuery() {
    std::string q = trimAscii(searchEdit_ ? ui::getEditTextUtf8(searchEdit_) : searchText_);
    if (q.empty()) return;
    searchText_ = q;
    currentQuery_ = q;
    hasDisplay_ = true;
    displayIsSentence_ = (q.find(' ') != std::string::npos || q.size() > 40);
    currentOrigin_ = LookupOrigin::ManualSearch;
    currentPickLocation_.clear();
    currentSourceSentence_.clear();
    currentTimestampMs_ = LookupHistoryStore::nowEpochMs();
    scrollY_ = 0.0f;
    historyScrollX_ = 0.0f;
    dict_ = DictEntry{};
    if (!displayIsSentence_ && cbs_.onOfflineLookup) {
        dict_ = cbs_.onOfflineLookup(q);
    }

    uint64_t reqId = 0;
    if (isAiEffectivelyConfigured(cfg_) && cbs_.onAiQuery) {
        reqId = ++nextReqId_;
        activeReqId_ = reqId;
        aiLoading_ = true;
        hasAi_ = false;
        ai_ = AiExplainResult{};
    } else {
        activeReqId_ = 0;
        aiLoading_ = false;
        hasAi_ = false;
        ai_ = AiExplainResult{};
    }

    if (cfg_.historyEnabled && cbs_.onRecordManualSearch) {
        selectedHistoryId_ = cbs_.onRecordManualSearch(reqId, q, displayIsSentence_, displayIsSentence_ ? nullptr : &dict_);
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

void MainWindow::rebuildContentLayouts() {
    senseBlock_.clear();
    sentenceBlock_.clear();
    capturedSentBlock_.clear();
    sentenceHover_ = {};
    if (!surf_.dwrite()) return;
    const float contentW = std::max(280.0f, clientW_ - kPadX * 2.0f);
    const float innerW = std::max(220.0f, contentW - 40.0f);

    if (hasDisplay_ && !displayIsSentence_ &&
        (dict_.found || !dict_.senses.empty() || !dict_.enSenses.empty() || !dict_.rawFallback.empty() || !dict_.dictBlocks.empty())) {
        ui::DictCardModel model = ui::buildDictCardModel(
            dict_, cfg_.targetLanguage, resolveUiLanguage(cfg_.uiLanguage), {}, ui::DictCollapsePolicy::FullExpand);
        senseBlock_.buildFromModel(surf_.dwrite(), model,
                                   dictFmt_.badge.Get(), dictFmt_.def.Get(), dictFmt_.meta.Get(),
                                   innerW, 10.0f, 6.0f, 22.0f, 26.0f, 52.0f, 12.0f);
    }
    if (hasDisplay_ && hasAi_ && ai_.ok && (ai_.hasSentence() || displayIsSentence_)) {
        HighlightedText src = ai_.sentence.text.empty() && displayIsSentence_
            ? HighlightedText{ currentQuery_, {} } : ai_.sentence;
        sentenceBlock_.build(surf_.dwrite(), src, ai_.translation,
                             dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                             14.0f, 21.5f, 22.0f, innerW, 24.0f, 10.0f, 4.0f, ai_.alignments);
    } else if (hasDisplay_ && !displayIsSentence_ && !currentSourceSentence_.empty()) {
        std::string hw = !dict_.headword.empty() ? dict_.headword : currentQuery_;
        HighlightedText srcOnly = highlightWordInSentence(currentSourceSentence_, hw);
        capturedSentBlock_.build(surf_.dwrite(), srcOnly, {},
                                 dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                                 14.0f, 21.5f, 22.0f, innerW, 24.0f, 10.0f, 4.0f, {});
    }
}

void MainWindow::hitTest(float x, float y, int& outCtrl, int& outPillIdx, bool& outPillDel) const {
    outCtrl = 0; outPillIdx = -1; outPillDel = false;
    if (!searchText_.empty() && clearBtnRect_.contains(x, y)) { outCtrl = 1; return; }
    if (translateBtnRect_.contains(x, y)) { outCtrl = 2; return; }
    if (hoverPillRect_.contains(x, y)) { outCtrl = 3; return; }
    if (settingsBtnRect_.contains(x, y)) { outCtrl = 4; return; }
    if (previewTopBtnRect_.contains(x, y)) { outCtrl = 12; return; }
    if (!snipBtnRect_.empty() && snipBtnRect_.contains(x, y)) { outCtrl = 13; return; }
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
    if (!previewBtnRect_.empty() && previewBtnRect_.contains(x, ys)) { outCtrl = 5; return; }
    if (!setupGuideBtnRect_.empty() && setupGuideBtnRect_.contains(x, ys)) { outCtrl = 10; return; }
    if (!wordSpeakerRect_.empty() && wordSpeakerRect_.contains(x, ys)) { outCtrl = 6; return; }
    if (!sentSpeakerRect_.empty() && sentSpeakerRect_.contains(x, ys)) { outCtrl = 7; return; }
    if (!copyResultRect_.empty() && copyResultRect_.contains(x, ys)) { outCtrl = 8; return; }
    if (!lemmaChipRect_.empty() && lemmaChipRect_.contains(x, ys)) { outCtrl = 9; return; }
    if (!generateAiBtnRect_.empty() && generateAiBtnRect_.contains(x, ys)) { outCtrl = 14; return; }
    if (!capturedSpeakerRect_.empty() && capturedSpeakerRect_.contains(x, ys)) { outCtrl = 15; return; }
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

void MainWindow::refreshHoverAtCursor() {
    if (!hwnd_ || lastMouseX_ < 0.0f || lastMouseY_ < 0.0f) return;
    int nextCtrl = 0, nextPill = -1;
    bool nextPillDel = false;
    hitTest(lastMouseX_, lastMouseY_, nextCtrl, nextPill, nextPillDel);
    syncPillDeleteRevealTimer(nextPill);
    if (!pillDeleteRevealed_) nextPillDel = false;
    ui::SentenceWordHover nextSentHover{};
    const float bodyTop = currentBodyTopY();
    if (nextCtrl == 0 && nextPill < 0 && hasDisplay_ && hasAi_ && ai_.ok &&
        sentenceBlock_.boxH > 4.0f && lastMouseY_ > bodyTop && lastMouseY_ < clientH_ - kStatusBarH) {
        nextSentHover = sentenceBlock_.hitTest(lastMouseX_ - sentenceBoxX_, (lastMouseY_ + scrollY_) - sentenceBoxY_);
    }
    if (nextCtrl != hoveredCtrl_ || nextPill != hoveredPillIdx_ ||
        nextPillDel != hoveredPillDelete_ || nextSentHover != sentenceHover_) {
        hoveredCtrl_ = nextCtrl;
        hoveredPillIdx_ = nextPill;
        hoveredPillDelete_ = nextPillDel;
        sentenceHover_ = std::move(nextSentHover);
        updateHistoryPillTooltip();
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
        if (msg == WM_NCMOUSEMOVE && (hoveredCtrl_ != 0 || hoveredPillIdx_ >= 0 || sentenceHover_.active())) {
            hoveredCtrl_ = 0; hoveredPillIdx_ = -1; hoveredPillDelete_ = false; sentenceHover_ = {};
            syncPillDeleteRevealTimer(-1);
            updateHistoryPillTooltip();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        if (chrome_.handleMessage(hwnd_, msg, wParam, lParam, dpiScale_,
                                  [this](float x, float y) {
                                      return hoverPillRect_.contains(x, y) || settingsBtnRect_.contains(x, y) ||
                                             previewTopBtnRect_.contains(x, y) ||
                                             (!snipBtnRect_.empty() && snipBtnRect_.contains(x, y));
                                  },
                                  chromeRes)) {
            return chromeRes;
        }
    }

    switch (msg) {
        case WM_CREATE:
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

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize = { static_cast<LONG>(std::round(600 * dpiScale_)),
                                    static_cast<LONG>(std::round(440 * dpiScale_)) };
            return 0;
        }
        case WM_SIZE:
            updateSearchEditFontAndLayout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_DPICHANGED:
            if (const auto* s = reinterpret_cast<const RECT*>(lParam)) {
                SetWindowPos(hwnd_, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            updateSearchEditFontAndLayout();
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

        case WM_MOUSEWHEEL: {
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd_, &pt);
            float mx = static_cast<float>(pt.x) / dpiScale_;
            float my = static_cast<float>(pt.y) / dpiScale_;
            float delta = GET_WHEEL_DELTA_WPARAM(wParam) * (48.0f / 120.0f);
            if (isPointInHistoryRail(mx, my) && historyMaxScrollX_ > 0.5f) {
                historyScrollX_ = std::max(0.0f, std::min(historyMaxScrollX_, historyScrollX_ - delta));
                InvalidateRect(hwnd_, nullptr, FALSE);
                UpdateWindow(hwnd_);
                refreshHoverAtCursor();
            } else {
                if (maxScrollY_ > 0.5f) sentenceHover_ = {};
                scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_ - delta));
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSEHWHEEL: {
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd_, &pt);
            float mx = static_cast<float>(pt.x) / dpiScale_;
            float my = static_cast<float>(pt.y) / dpiScale_;
            if (isPointInHistoryRail(mx, my) && historyMaxScrollX_ > 0.5f) {
                float delta = GET_WHEEL_DELTA_WPARAM(wParam) * (48.0f / 120.0f);
                historyScrollX_ = std::max(0.0f, std::min(historyMaxScrollX_, historyScrollX_ + delta));
                InvalidateRect(hwnd_, nullptr, FALSE);
                UpdateWindow(hwnd_);
                refreshHoverAtCursor();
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
                int ctrl = 0, pill = -1;
                bool pillDel = false;
                hitTest(x, y, ctrl, pill, pillDel);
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

            int nextCtrl = 0, nextPill = -1;
            bool nextPillDel = false;
            hitTest(lastMouseX_, lastMouseY_, nextCtrl, nextPill, nextPillDel);
            syncPillDeleteRevealTimer(nextPill);
            if (!pillDeleteRevealed_) nextPillDel = false;
            ui::SentenceWordHover nextSentHover{};
            const float bodyTop = currentBodyTopY();
            if (nextCtrl == 0 && nextPill < 0 && hasDisplay_ && hasAi_ && ai_.ok &&
                sentenceBlock_.boxH > 4.0f && lastMouseY_ > bodyTop && lastMouseY_ < clientH_ - kStatusBarH) {
                nextSentHover = sentenceBlock_.hitTest(lastMouseX_ - sentenceBoxX_, (lastMouseY_ + scrollY_) - sentenceBoxY_);
            }
            if (chromeDirty || nextCtrl != hoveredCtrl_ || nextPill != hoveredPillIdx_ ||
                nextPillDel != hoveredPillDelete_ || nextSentHover != sentenceHover_) {
                hoveredCtrl_ = nextCtrl;
                hoveredPillIdx_ = nextPill;
                hoveredPillDelete_ = nextPillDel;
                sentenceHover_ = std::move(nextSentHover);
                updateHistoryPillTooltip();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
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
            if (hoveredCtrl_ != 0 || hoveredPillIdx_ >= 0 || hoveredPillDelete_ || sentenceHover_.active()) {
                hoveredCtrl_ = 0; hoveredPillIdx_ = -1; hoveredPillDelete_ = false; sentenceHover_ = {};
                updateHistoryPillTooltip();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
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
            int ctrl = 0, pill = -1;
            bool pillDel = false;
            hitTest(x, y, ctrl, pill, pillDel);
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
            int ctrl = 0, pill = -1;
            bool pillDel = false;
            hitTest(x, y, ctrl, pill, pillDel);

            if (ctrl == 1) { SetWindowTextW(searchEdit_, L""); SetFocus(searchEdit_); }
            else if (ctrl == 2) onSubmitQuery();
            else if (ctrl == 3) { if (cbs_.onToggleHoverEnabled) cbs_.onToggleHoverEnabled(); }
            else if (ctrl == 4) { if (cbs_.onOpenSettings) cbs_.onOpenSettings(); }
            else if (ctrl == 5 || ctrl == 12) { if (cbs_.onPreviewPopup) cbs_.onPreviewPopup(); }
            else if (ctrl == 13) { if (cbs_.onStartSnip) cbs_.onStartSnip(); }
            else if (ctrl == 10) { if (cbs_.onOpenOnboarding) cbs_.onOpenOnboarding(); }
            else if (ctrl == 14) requestOnDemandAi();
            else if (ctrl == 6 && cbs_.onSpeak) {
                speaker_.clickWord((dict_.found && !dict_.headword.empty()) ? dict_.headword : currentQuery_, cbs_.onSpeak);
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ctrl == 7) {
                std::string st = !ai_.sentence.text.empty() ? ai_.sentence.text : currentQuery_;
                speaker_.clickSentence(st,
                    [this](const std::string& t) { return cbs_.onSpeak ? cbs_.onSpeak(t) : 0ULL; },
                    [this]() { if (cbs_.onStopSpeak) cbs_.onStopSpeak(); });
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ctrl == 15 && !currentSourceSentence_.empty()) {
                speaker_.clickSentence(currentSourceSentence_,
                    [this](const std::string& t) { return cbs_.onSpeak ? cbs_.onSpeak(t) : 0ULL; },
                    [this]() { if (cbs_.onStopSpeak) cbs_.onStopSpeak(); });
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ctrl == 8 && hasDisplay_) {
                std::string text = LookupHistoryStore::formatPlainTextForCopy(
                    currentQuery_, displayIsSentence_, dict_, hasAi_ ? &ai_ : nullptr, cfg_.targetLanguage);
                if (!text.empty()) {
                    ui::copyUtf8ToClipboard(hwnd_, text);
                    copiedToast_ = true;
                    copiedToastEndTick_ = GetTickCount64() + 1100ULL;
                    SetTimer(hwnd_, kTimerCopiedToast, 1150, nullptr);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else if (ctrl == 9 && !dict_.lemma.empty()) {
                setQueryAndTrigger(dict_.lemma, isAiEffectivelyConfigured(cfg_));
            } else if (pill >= 0 && pill < static_cast<int>(histPills_.size())) {
                uint64_t id = histPills_[static_cast<size_t>(pill)].id;
                if (pillDel && downPillDel && downPillId == id) {
                    deleteHistoryItem(id);
                } else if (!downPillDel) {
                    if (searchEdit_ && !searchText_.empty()) {
                        suppressEditChange_ = true;
                        SetWindowTextW(searchEdit_, L"");
                        suppressEditChange_ = false;
                        searchText_.clear();
                    }
                    if (selectedHistoryId_ == id && hasDisplay_) {
                        clearDisplayState();
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    } else {
                        selectHistoryItem(id, true);
                    }
                }
            } else if (hasDisplay_ && hasAi_ && ai_.ok && sentenceBlock_.boxH > 4.0f &&
                       y > currentBodyTopY() && y < clientH_ - kStatusBarH && cbs_.onSpeak) {
                auto hit = sentenceBlock_.hitTest(x - sentenceBoxX_, (y + scrollY_) - sentenceBoxY_);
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
