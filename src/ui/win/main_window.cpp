#include "ui/win/main_window.h"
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
constexpr float kTitleBarH = ui::kTitleBarH;
constexpr float kHeaderH = 96.0f;
constexpr float kPadX = ui::kSpace2XL;

constexpr ui::DictFontSizes kMainFontSizes{
    26.0f, 13.5f, 11.0f, 11.5f, 11.5f, 12.0f,
    14.0f, 22.0f, 12.0f, 12.5f,
    14.0f, 21.5f, 14.0f, 22.0f
};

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
                         fam.isCjkPrimary ? 13.0f : 12.5f, true, 0.0f, fmtSmall_);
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
    setToolRect(kTipIdHoverPill, hoverPillRect_,
                trW(uiLang, cfg_.enabled ? StrId::MainTipHoverActive : StrId::MainTipHoverPaused).c_str());
}

std::wstring MainWindow::formatHoverPillText() const {
    UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    if (!cfg_.enabled) return trW(uiLang, StrId::MainHoverPaused);
    return trFmtW(uiLang, StrId::MainHoverActiveFmt,
                  utf8ToWide(formatShortcut(cfg_.shortcutVks)),
                  std::to_wstring(cfg_.holdMs));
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
    const float gearTop = (kTitleBarH - 28.0f) * 0.5f;
    settingsBtnRect_ = { sepX - 38.0f, gearTop, sepX - 6.0f, gearTop + 28.0f };

    float hoverPillW = std::max(80.0f, measureW(formatHoverPillText(), dictFmt_.badge.Get(), 300.0f) + 32.0f);
    if (hoverPillW <= 80.5f) hoverPillW = 186.0f;
    const float pillTop = (kTitleBarH - 26.0f) * 0.5f;
    hoverPillRect_ = { settingsBtnRect_.left - 8.0f - hoverPillW, pillTop, settingsBtnRect_.left - 8.0f, pillTop + 26.0f };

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

bool MainWindow::create(HINSTANCE hInst, const AppConfig& cfg, size_t totalDictEntries, Callbacks cbs) {
    hInst_ = hInst;
    cfg_ = cfg;
    totalDictEntries_ = totalDictEntries;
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
        static_cast<int>(std::round(760 * sc)), static_cast<int>(std::round(544 * sc)), sysDpi);
    POINT pos = ui::centerWindowOnCursorMonitor(outer.cx, outer.cy, false);

    hwnd_ = CreateWindowExW(0, kMainWndClass, L"HoverDict", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                            pos.x, pos.y, outer.cx, outer.cy, nullptr, nullptr, hInst_, this);
    if (!hwnd_) return false;

    appIcons_.applyTo(hwnd_);
    chrome_.attach(hwnd_);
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
    rebuildTextFormats();
    if (searchEdit_) {
        std::wstring cue = trW(resolveUiLanguage(cfg_.uiLanguage), StrId::MainSearchCue);
        SendMessageW(searchEdit_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue.c_str()));
    }
    updateThemeAndTitlebar();
    updateSearchEditFontAndLayout();
    if (!currentQuery_.empty() && cbs_.onOfflineLookup && currentQuery_.find(' ') == std::string::npos) {
        dict_ = cbs_.onOfflineLookup(currentQuery_);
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
    if (ai_.ok && !currentQuery_.empty() && currentQuery_.find(' ') == std::string::npos) {
        if (dict_.headword.empty()) dict_.headword = dict_.queriedWord = currentQuery_;
        applyAiDictionaryGaps(dict_, ai_, cfg_.targetLanguage, cbs_.onOfflineLookup);
    }
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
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
    if (hwnd_ && IsWindowVisible(hwnd_)) showAndFocus();
}

void MainWindow::setQueryAndTrigger(const std::string& query, bool runAi) {
    if (!searchEdit_) return;
    ui::setEditTextUtf8(searchEdit_, query);
    onSearchTextChanged();
    if (runAi) onSubmitQuery();
}

void MainWindow::addHistory(const std::string& word) {
    std::string w = trimAscii(word);
    if (w.empty() || w.size() > 40) return;
    history_.erase(std::remove(history_.begin(), history_.end(), w), history_.end());
    history_.push_front(w);
    if (history_.size() > 8) history_.pop_back();
}

void MainWindow::onSearchTextChanged() {
    if (!searchEdit_) return;
    std::string q = ui::getEditTextUtf8(searchEdit_);
    if (q == currentQuery_) return;

    currentQuery_ = q;
    scrollY_ = 0.0f;
    hasAi_ = false;
    aiLoading_ = false;
    ai_ = AiExplainResult{};
    dict_ = DictEntry{};
    expandedBlocks_.clear();
    hoveredToggleBlock_ = -1;
    speaker_.reset();
    if (!currentQuery_.empty() && currentQuery_.find(' ') == std::string::npos && cbs_.onOfflineLookup) {
        dict_ = cbs_.onOfflineLookup(currentQuery_);
    }
    rebuildContentLayouts();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::onSubmitQuery() {
    if (currentQuery_.empty()) return;
    if (currentQuery_.find(' ') == std::string::npos && cbs_.onOfflineLookup) {
        dict_ = cbs_.onOfflineLookup(currentQuery_);
        addHistory(currentQuery_);
    }
    if (cbs_.onAiQuery) {
        activeReqId_ = ++nextReqId_;
        aiLoading_ = true;
        hasAi_ = false;
        ai_ = AiExplainResult{};
        cbs_.onAiQuery(activeReqId_, currentQuery_);
    }
    rebuildContentLayouts();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::rebuildContentLayouts() {
    senseBlock_.clear();
    sentenceBlock_.clear();
    sentenceHover_ = {};
    if (!surf_.dwrite()) return;
    const float contentW = std::max(260.0f, clientW_ - kPadX * 2.0f);
    if (dict_.found || !dict_.senses.empty() || !dict_.enSenses.empty() || !dict_.rawFallback.empty() || !dict_.dictBlocks.empty()) {
        ui::DictCardModel model = ui::buildDictCardModel(
            dict_, cfg_.targetLanguage, resolveUiLanguage(cfg_.uiLanguage), expandedBlocks_, ui::DictCollapsePolicy::SpaciousMain);
        if (expandedBlocks_.size() < model.blocks.size()) expandedBlocks_.resize(model.blocks.size(), false);
        senseBlock_.buildFromModel(surf_.dwrite(), model,
                                   dictFmt_.badge.Get(), dictFmt_.def.Get(), dictFmt_.meta.Get(),
                                   contentW - 40.0f, 10.0f, 6.0f, 22.0f, 26.0f, 48.0f, 12.0f);
    }
    if (hasAi_ && ai_.ok && ai_.hasSentence()) {
        sentenceBlock_.build(surf_.dwrite(), ai_.sentence, ai_.translation,
                             dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                             14.0f, 21.5f, 22.0f, contentW - 40.0f, 24.0f, 10.0f, 4.0f, ai_.alignments);
    }
}

void MainWindow::hitTest(float x, float y, int& outCtrl, int& outChip, bool& outHist) const {
    outCtrl = 0; outChip = -1; outHist = false;
    float ys = y + scrollY_;
    if (!currentQuery_.empty() && clearBtnRect_.contains(x, y)) { outCtrl = 1; return; }
    if (translateBtnRect_.contains(x, y)) { outCtrl = 2; return; }
    if (hoverPillRect_.contains(x, y)) { outCtrl = 3; return; }
    if (settingsBtnRect_.contains(x, y)) { outCtrl = 4; return; }
    if (y <= kHeaderH) return;

    if (!previewBtnRect_.empty() && previewBtnRect_.contains(x, ys)) { outCtrl = 5; return; }
    if (!setupGuideBtnRect_.empty() && setupGuideBtnRect_.contains(x, ys)) { outCtrl = 10; return; }
    if (!wordSpeakerRect_.empty() && wordSpeakerRect_.contains(x, ys)) { outCtrl = 6; return; }
    if (!sentSpeakerRect_.empty() && sentSpeakerRect_.contains(x, ys)) { outCtrl = 7; return; }
    if (!copyAiBtnRect_.empty() && copyAiBtnRect_.contains(x, ys)) { outCtrl = 8; return; }
    if (!lemmaChipRect_.empty() && lemmaChipRect_.contains(x, ys)) { outCtrl = 9; return; }
    for (int i = 0; i < static_cast<int>(sampleChips_.size()); ++i) {
        if (sampleChips_[i].rect.contains(x, ys)) { outChip = i; outHist = false; return; }
    }
    for (int i = 0; i < static_cast<int>(historyChips_.size()); ++i) {
        if (historyChips_[i].rect.contains(x, ys)) { outChip = i; outHist = true; return; }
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
        if (msg == WM_NCMOUSEMOVE && (hoveredCtrl_ != 0 || hoveredChipIdx_ >= 0 || sentenceHover_.active())) {
            hoveredCtrl_ = 0; hoveredChipIdx_ = -1; sentenceHover_ = {};
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        if (chrome_.handleMessage(hwnd_, msg, wParam, lParam, dpiScale_,
                                  [this](float x, float y) { return hoverPillRect_.contains(x, y) || settingsBtnRect_.contains(x, y); },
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
            if (tooltip_) SendMessageW(tooltip_, TTM_SETDELAYTIME, TTDT_INITIAL, 350);
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize = { static_cast<LONG>(std::round(560 * dpiScale_)),
                                    static_cast<LONG>(std::round(420 * dpiScale_)) };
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

        case WM_MOUSEWHEEL:
            if (maxScrollY_ > 0.5f) sentenceHover_ = {};
            scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_ - GET_WHEEL_DELTA_WPARAM(wParam) * (48.0f / 120.0f)));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_MOUSEMOVE: {
            bool chromeDirty = chrome_.clearCaptionHover(false);
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                if (TrackMouseEvent(&tme)) trackingMouseLeave_ = true;
            }
            float mx = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float my = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            int nextCtrl = 0, nextChip = -1;
            bool nextHist = false;
            hitTest(mx, my, nextCtrl, nextChip, nextHist);
            int nextToggle = -1;
            if (nextCtrl == 0 && nextChip < 0 && !senseBlock_.empty() && my > kHeaderH) {
                nextToggle = senseBlock_.hitTestToggle(mx - senseBlockX_, (my + scrollY_) - senseBlockY_);
            }
            ui::SentenceWordHover nextSentHover{};
            if (nextCtrl == 0 && nextChip < 0 && nextToggle < 0 && hasAi_ && ai_.ok &&
                sentenceBlock_.boxH > 4.0f && my > kHeaderH) {
                nextSentHover = sentenceBlock_.hitTest(mx - sentenceBoxX_, (my + scrollY_) - sentenceBoxY_);
            }
            if (chromeDirty || nextCtrl != hoveredCtrl_ || nextChip != hoveredChipIdx_ ||
                nextHist != hoveredChipIsHist_ || nextToggle != hoveredToggleBlock_ || nextSentHover != sentenceHover_) {
                hoveredCtrl_ = nextCtrl; hoveredChipIdx_ = nextChip; hoveredChipIsHist_ = nextHist;
                hoveredToggleBlock_ = nextToggle;
                sentenceHover_ = std::move(nextSentHover);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            if (hoveredCtrl_ != 0 || hoveredChipIdx_ >= 0 || hoveredToggleBlock_ >= 0 || sentenceHover_.active()) {
                hoveredCtrl_ = 0; hoveredChipIdx_ = -1; hoveredToggleBlock_ = -1; sentenceHover_ = {};
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr,
                    (hoveredCtrl_ != 0 || hoveredChipIdx_ >= 0 || hoveredToggleBlock_ >= 0 || sentenceHover_.active()) ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_LBUTTONUP: {
            if (chrome_.clearCaptionHover(true)) InvalidateRect(hwnd_, nullptr, FALSE);
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            int ctrl = 0, chip = -1;
            bool isHist = false;
            hitTest(x, y, ctrl, chip, isHist);

            if (ctrl == 1) { SetWindowTextW(searchEdit_, L""); SetFocus(searchEdit_); }
            else if (ctrl == 2) onSubmitQuery();
            else if (ctrl == 3) { if (cbs_.onToggleHoverEnabled) cbs_.onToggleHoverEnabled(); }
            else if (ctrl == 4) { if (cbs_.onOpenSettings) cbs_.onOpenSettings(); }
            else if (ctrl == 5) { if (cbs_.onPreviewPopup) cbs_.onPreviewPopup(); }
            else if (ctrl == 10) { if (cbs_.onOpenOnboarding) cbs_.onOpenOnboarding(); }
            else if (ctrl == 6 && cbs_.onSpeak) {
                speaker_.clickWord((dict_.found && !dict_.headword.empty()) ? dict_.headword : currentQuery_, cbs_.onSpeak);
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ctrl == 7) {
                speaker_.clickSentence(ai_.sentence.text,
                    [this](const std::string& t) { return cbs_.onSpeak ? cbs_.onSpeak(t) : 0ULL; },
                    [this]() { if (cbs_.onStopSpeak) cbs_.onStopSpeak(); });
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ctrl == 8 && !ai_.translation.text.empty()) {
                ui::copyUtf8ToClipboard(hwnd_, ai_.translation.text);
                copiedToast_ = true;
                copiedToastEndTick_ = GetTickCount64() + 1000ULL;
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ctrl == 9 && !dict_.lemma.empty()) {
                bool runAi = !cbs_.onOfflineLookup || !cbs_.onOfflineLookup(dict_.lemma).found;
                setQueryAndTrigger(dict_.lemma, runAi);
            } else if (chip >= 0) {
                const auto& vec = isHist ? historyChips_ : sampleChips_;
                if (chip < static_cast<int>(vec.size())) setQueryAndTrigger(vec[chip].label, true);
            } else if (!senseBlock_.empty() && y > kHeaderH && senseBlock_.hitTestToggle(x - senseBlockX_, (y + scrollY_) - senseBlockY_) >= 0) {
                int togIdx = senseBlock_.hitTestToggle(x - senseBlockX_, (y + scrollY_) - senseBlockY_);
                size_t ui = static_cast<size_t>(togIdx);
                if (ui >= expandedBlocks_.size()) expandedBlocks_.resize(ui + 1, false);
                expandedBlocks_[ui] = !expandedBlocks_[ui];
                hoveredToggleBlock_ = -1;
                rebuildContentLayouts();
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (hasAi_ && ai_.ok && sentenceBlock_.boxH > 4.0f && y > kHeaderH && cbs_.onSpeak) {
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
            if (searchEdit_) { RemoveWindowSubclass(searchEdit_, editSubProc, 1); searchEdit_ = nullptr; }
            tooltip_ = nullptr;
            return 0;

        default: break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
