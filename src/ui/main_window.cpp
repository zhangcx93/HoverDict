#include "ui/main_window.h"
#include "ui/tray_icon.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"

#include <commctrl.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstring>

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

constexpr float kFontTitle = 14.0f;
constexpr float kFontHeadword = 26.0f;
constexpr float kFontPhonetic = 13.5f;
constexpr float kFontBadge = 11.0f;
constexpr float kFontMeta = 11.5f;
constexpr float kFontDef = 14.0f;
constexpr float kFontSection = 12.0f;
constexpr float kFontSentEn = 14.0f;
constexpr float kFontBody = 14.0f;
constexpr float kFontSmall = 12.5f;

constexpr float kLineDef = 22.0f;
constexpr float kLineSentEn = 21.5f;
constexpr float kLineBody = 22.0f;

constexpr float kPosPillH = 19.0f;
constexpr float kPosGap = 10.0f;
constexpr float kSenseRowGap = 6.0f;

float getOpticalMidOffset(IDWriteTextLayout* layout, float fontSize, float factor = 0.35f) {
    if (!layout) return fontSize * 0.55f;
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    if (SUCCEEDED(layout->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) {
        return lm.baseline - fontSize * factor;
    }
    return fontSize * 0.55f;
}

void copyUtf8ToClipboard(HWND owner, const std::string& utf8) {
    std::wstring w = utf8ToWide(utf8);
    if (w.empty() || !OpenClipboard(owner)) return;
    EmptyClipboard();
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
    if (mem) {
        if (void* dst = GlobalLock(mem)) {
            std::memcpy(dst, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

} // namespace

MainWindow::~MainWindow() {
    destroy();
}

bool MainWindow::initD2D() {
    if (!d2dFactory_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf()))) return false;
    }
    if (!dwrite_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) return false;
    }

    rebuildTextFormats();

    if (!rt_) {
        if (!ui::createUiDCRenderTarget(d2dFactory_.Get(), rt_)) return false;
    }
    return true;
}

void MainWindow::rebuildTextFormats() {
    if (!dwrite_) return;
    UiLang lang = resolveUiLanguage(cfg_.uiLanguage);
    if (formatsBuilt_ && formatsUiLang_ == lang) return;

    ui::ResolvedFontFamilies fam = ui::resolveFontFamilies(dwrite_.Get(), lang);
    std::wstring latinFont = ui::pickLatinFontFamily(dwrite_.Get(), false);
    const wchar_t* uiFam = fam.ui.c_str();
    const wchar_t* dispFam = fam.display.c_str();
    const wchar_t* cjkFam = fam.cjk.c_str();
    const wchar_t* uiLoc = fam.uiLocale.c_str();
    const wchar_t* cjkLoc = fam.cjkLocale.c_str();

    ui::createTextFormat(dwrite_.Get(), dispFam, uiLoc, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                         kFontTitle, false, 0.0f, fmtTitle_);
    ui::createTextFormat(dwrite_.Get(), dispFam, uiLoc, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                         kFontHeadword, false, 0.0f, fmtHeadword_);
    ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_NORMAL,
                         kFontPhonetic, false, 0.0f, fmtPhonetic_);
    ui::createTextFormat(dwrite_.Get(), uiFam, uiLoc, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                         fam.isCjkPrimary ? 11.5f : kFontBadge, false, 0.0f, fmtBadge_);
    ui::createTextFormat(dwrite_.Get(), uiFam, uiLoc, DWRITE_FONT_WEIGHT_NORMAL,
                         fam.isCjkPrimary ? 12.0f : kFontMeta, false, 0.0f, fmtMeta_);
    ui::createTextFormat(dwrite_.Get(), cjkFam, cjkLoc, DWRITE_FONT_WEIGHT_NORMAL,
                         kFontDef, true, kLineDef, fmtDef_);
    ui::createTextFormat(dwrite_.Get(), uiFam, uiLoc, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                         fam.isCjkPrimary ? 12.5f : kFontSection, false, 0.0f, fmtSection_);
    ui::createTextFormat(dwrite_.Get(), fam.isCjkPrimary ? uiFam : latinFont.c_str(), uiLoc, DWRITE_FONT_WEIGHT_NORMAL,
                         kFontSentEn, true, kLineSentEn, fmtSentEn_);
    ui::createTextFormat(dwrite_.Get(), cjkFam, cjkLoc, DWRITE_FONT_WEIGHT_NORMAL,
                         kFontBody, true, kLineBody, fmtBody_);
    ui::createTextFormat(dwrite_.Get(), uiFam, uiLoc, DWRITE_FONT_WEIGHT_NORMAL,
                         fam.isCjkPrimary ? 13.0f : kFontSmall, true, 0.0f, fmtSmall_);

    formatsUiLang_ = lang;
    formatsBuilt_ = true;
}

bool MainWindow::ensureBackBuffer(int wPx, int hPx) {
    if (wPx <= 0 || hPx <= 0) return false;
    if (backDc_ && backBmp_ && backW_ == wPx && backH_ == hPx) return true;

    if (backDc_) {
        if (backOldBmp_) { SelectObject(backDc_, backOldBmp_); backOldBmp_ = nullptr; }
        if (backBmp_) { DeleteObject(backBmp_); backBmp_ = nullptr; }
        DeleteDC(backDc_);
        backDc_ = nullptr;
    }
    backW_ = 0;
    backH_ = 0;

    HDC sdc = GetDC(nullptr);
    backDc_ = CreateCompatibleDC(sdc);
    ReleaseDC(nullptr, sdc);
    if (!backDc_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = wPx;
    bmi.bmiHeader.biHeight = -hPx;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    backBmp_ = CreateDIBSection(backDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!backBmp_) {
        DeleteDC(backDc_);
        backDc_ = nullptr;
        return false;
    }
    backOldBmp_ = SelectObject(backDc_, backBmp_);
    backW_ = wPx;
    backH_ = hPx;
    return true;
}

void MainWindow::releaseBackBuffer() {
    if (backDc_) {
        if (backOldBmp_) { SelectObject(backDc_, backOldBmp_); backOldBmp_ = nullptr; }
        if (backBmp_) { DeleteObject(backBmp_); backBmp_ = nullptr; }
        DeleteDC(backDc_);
        backDc_ = nullptr;
    }
    backW_ = 0;
    backH_ = 0;
}

void MainWindow::releaseRenderTarget() {
    rt_.Reset();
    releaseBackBuffer();
}

void MainWindow::updateThemeAndTitlebar() {
    dark_ = ui::resolveDarkTheme(cfg_.theme);
    const auto pal = ui::getPalette(dark_);
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    editBgBrush_ = CreateSolidBrush(pal.inputBgRef);

    if (hwnd_) {
        ui::applyWindowTheme(hwnd_, dark_);
        if (tooltip_) {
            SetWindowTheme(tooltip_, dark_ ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        }
        if (searchEdit_) InvalidateRect(searchEdit_, nullptr, TRUE);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void MainWindow::updateTooltips() {
    if (!hwnd_ || !tooltip_) return;

    auto setToolRect = [&](UINT_PTR id, const RectF& rDip, const wchar_t* text) {
        TOOLINFOW probe{};
        probe.cbSize = sizeof(probe);
        probe.hwnd = hwnd_;
        probe.uId = id;
        probe.lpszText = nullptr;
        BOOL exists = static_cast<BOOL>(SendMessageW(tooltip_, TTM_GETTOOLINFOW, 0, reinterpret_cast<LPARAM>(&probe)));

        TOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.hwnd = hwnd_;
        ti.uId = id;
        ti.uFlags = TTF_SUBCLASS;
        ti.rect.left   = static_cast<LONG>(std::round(rDip.left * dpiScale_));
        ti.rect.top    = static_cast<LONG>(std::round(rDip.top * dpiScale_));
        ti.rect.right  = static_cast<LONG>(std::round(rDip.right * dpiScale_));
        ti.rect.bottom = static_cast<LONG>(std::round(rDip.bottom * dpiScale_));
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

    // Integrated custom title bar (y = 0..40): brand on left, hover status + Settings icon + caption buttons on right
    const float capLeft = clientW_ - chrome_.captionButtonsTotalWidth();
    const float sepX = capLeft - 5.0f;
    const float gearW = 32.0f;
    const float gearH = 28.0f;
    const float gearTop = (kTitleBarH - gearH) * 0.5f;
    settingsBtnRect_ = { sepX - 6.0f - gearW, gearTop, sepX - 6.0f, gearTop + gearH };

    float hoverPillW = 186.0f;
    if (dwrite_ && fmtBadge_) {
        std::wstring lbl = formatHoverPillText();
        ComPtr<IDWriteTextLayout> hl;
        dwrite_->CreateTextLayout(lbl.c_str(), static_cast<UINT32>(lbl.size()), fmtBadge_.Get(), 300.0f, 24.0f, &hl);
        if (hl) {
            DWRITE_TEXT_METRICS hm{};
            hl->GetMetrics(&hm);
            hoverPillW = std::ceil(hm.width) + 32.0f; // 11px left pad + 7px dot + 6px gap + 10px right pad
        }
    }
    const float pillH = 26.0f;
    const float pillTop = (kTitleBarH - pillH) * 0.5f;
    hoverPillRect_ = { settingsBtnRect_.left - 8.0f - hoverPillW, pillTop, settingsBtnRect_.left - 8.0f, pillTop + pillH };

    // Search row directly below title bar: balanced 38px height, crisp 8px inset radius.
    // Size the action button to the wider of Lookup / Translate so typing a space never shifts the input width.
    const float searchH = 38.0f;
    const float searchY = kTitleBarH + (kHeaderH - kTitleBarH - searchH) * 0.5f;
    const UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    float submitW = 96.0f;
    if (dwrite_ && fmtSection_) {
        auto measBtn = [&](StrId sid) {
            std::wstring s = trW(uiLang, sid);
            ComPtr<IDWriteTextLayout> sl;
            if (SUCCEEDED(dwrite_->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()),
                                                    fmtSection_.Get(), 220.0f, 24.0f, &sl)) && sl) {
                DWRITE_TEXT_METRICS sm{};
                sl->GetMetrics(&sm);
                submitW = std::max(submitW, std::ceil(sm.width) + 34.0f);
            }
        };
        measBtn(StrId::Lookup);
        measBtn(StrId::Translate);
    }
    ui::HStack searchRow({ kPadX, searchY, clientW_ - kPadX, searchY + searchH }, 10.0f);
    translateBtnRect_ = searchRow.takeRight(submitW, searchH);
    searchBoxRect_ = searchRow.takeRemaining(searchH);
    clearBtnRect_ = ui::alignV({ searchBoxRect_.right - 32.0f, searchBoxRect_.top, searchBoxRect_.right - 8.0f, searchBoxRect_.bottom }, 24.0f);

    updateTooltips();

    if (searchEdit_) {
        UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
        if (!editFont_ || std::fabs(editFontDpi_ - dpiScale_) > 0.01f || editFontLang_ != uiLang) {
            int fontPx = -static_cast<int>(std::round(15.0f * dpiScale_));
            HFONT newFont = CreateFontW(fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                        DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                        ui::preferredEditFontForUiLang(uiLang));
            if (newFont) {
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
        int ey = boxTopPx + (boxHPx - editHeightPx_) / 2;
        int ex = static_cast<int>(std::round((searchBoxRect_.left + 14.0f) * dpiScale_));
        int ew = static_cast<int>(std::round((searchBoxRect_.width() - 50.0f) * dpiScale_));
        MoveWindow(searchEdit_, ex, ey, std::max(60, ew), editHeightPx_, TRUE);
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

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kMainWndClass;
    applyAppIconToWndClass(wc, hInst_);
    RegisterClassExW(&wc);

    POINT pt{};
    GetCursorPos(&pt);
    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    UINT sysDpi = GetDpiForSystem();
    if (sysDpi < 96) sysDpi = 96;
    float sc = static_cast<float>(sysDpi) / 96.0f;
    int desiredClientW = static_cast<int>(std::round(760 * sc));
    int desiredClientH = static_cast<int>(std::round(544 * sc));
    SIZE outer = ui::CustomWindowChrome::outerSizeForClient(desiredClientW, desiredClientH, sysDpi);
    int w = outer.cx;
    int h = outer.cy;
    int monW = mi.rcWork.right - mi.rcWork.left;
    int monH = mi.rcWork.bottom - mi.rcWork.top;
    int x = mi.rcWork.left + std::max(0, (monW - w) / 2);
    int y = mi.rcWork.top + std::max(0, (monH - h) / 2);

    hwnd_ = CreateWindowExW(
        0,
        kMainWndClass,
        L"HoverDict",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        x, y, w, h,
        nullptr, nullptr, hInst_, this);

    if (!hwnd_) return false;

    appIcons_.applyTo(hwnd_);
    chrome_.attach(hwnd_);
    updateThemeAndTitlebar();
    updateSearchEditFontAndLayout();
    return true;
}

void MainWindow::destroy() {
    releaseRenderTarget();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (editFont_) { DeleteObject(editFont_); editFont_ = nullptr; editFontDpi_ = 0.0f; }
    if (editBgBrush_) { DeleteObject(editBgBrush_); editBgBrush_ = nullptr; }
    appIcons_.reset();
}

void MainWindow::showAndFocus() {
    if (!hwnd_) return;
    if (!IsZoomed(hwnd_)) {
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        HMONITOR hMon = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hMon, &mi)) {
            int w = std::min<int>(wr.right - wr.left, mi.rcWork.right - mi.rcWork.left - 24);
            int h = std::min<int>(wr.bottom - wr.top, mi.rcWork.bottom - mi.rcWork.top - 24);
            int x = std::max<int>(mi.rcWork.left + 12, std::min<int>(mi.rcWork.right - w - 12, wr.left));
            int y = std::max<int>(mi.rcWork.top + 12, std::min<int>(mi.rcWork.bottom - h - 12, wr.top));
            SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER);
        }
    }

    if (IsIconic(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
    else ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    if (searchEdit_) {
        SetFocus(searchEdit_);
        SendMessageW(searchEdit_, EM_SETSEL, 0, -1);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::hide() {
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    releaseBackBuffer(); // Free ~7MB DIB surface while hidden in system tray!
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
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::setSpeaking(uint64_t gen, bool speaking) {
    if (!speaker_.onTtsState(gen, speaking)) return;
    if (hwnd_ && IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::handleDisplayOrThemeChange() {
    releaseRenderTarget();
    updateThemeAndTitlebar();
    updateSearchEditFontAndLayout();
    if (hwnd_ && IsWindowVisible(hwnd_)) {
        showAndFocus();
    }
}

void MainWindow::setQueryAndTrigger(const std::string& query, bool runAi) {
    if (!searchEdit_) return;
    std::wstring w = utf8ToWide(query);
    SetWindowTextW(searchEdit_, w.c_str());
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
    int len = GetWindowTextLengthW(searchEdit_);
    std::wstring w(static_cast<size_t>(std::max(0, len)), L'\0');
    if (len > 0) GetWindowTextW(searchEdit_, w.data(), len + 1);
    std::string q = trimAscii(wideToUtf8(w));
    if (q == currentQuery_) return;

    currentQuery_ = q;
    scrollY_ = 0.0f;
    hasAi_ = false;
    aiLoading_ = false;
    ai_ = AiExplainResult{};
    dict_ = DictEntry{};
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
    senseRows_.clear();
    posColW_ = 0.0f;
    if (!dwrite_) return;

    const float contentW = std::max(260.0f, clientW_ - kPadX * 2.0f);
    const bool preferEn = !isChineseTargetLanguage(cfg_.targetLanguage) && !dict_.enSenses.empty();
    const auto& activeSenses = preferEn ? dict_.enSenses : dict_.senses;
    if (dict_.found && !activeSenses.empty()) {
        size_t cnt = std::min<size_t>(activeSenses.size(), 12);
        float widest = 0.0f;
        std::vector<ComPtr<IDWriteTextLayout>> posLays(cnt);
        for (size_t i = 0; i < cnt; ++i) {
            if (!activeSenses[i].pos.empty()) {
                std::wstring pw = utf8ToWide(activeSenses[i].pos);
                dwrite_->CreateTextLayout(pw.c_str(), static_cast<UINT32>(pw.size()), fmtBadge_.Get(),
                                          56.0f, 22.0f, &posLays[i]);
                if (posLays[i]) {
                    DWRITE_TEXT_METRICS m{};
                    posLays[i]->GetMetrics(&m);
                    widest = std::max(widest, std::ceil(m.width) + 12.0f);
                }
            }
        }
        posColW_ = widest > 0.0f ? std::max(26.0f, std::min(48.0f, widest)) : 0.0f;
        const float defW = posColW_ > 0.0f ? (contentW - 40.0f - posColW_ - kPosGap) : (contentW - 40.0f);
        for (size_t i = 0; i < cnt; ++i) {
            SenseRow r;
            r.pos = activeSenses[i].pos;
            r.posLay = posLays[i];
            std::wstring dw = utf8ToWide(activeSenses[i].zh);
            dwrite_->CreateTextLayout(dw.c_str(), static_cast<UINT32>(dw.size()), fmtDef_.Get(),
                                      defW, 600.0f, &r.defLay);
            DWRITE_TEXT_METRICS m{};
            if (r.defLay) r.defLay->GetMetrics(&m);
            r.h = std::max(kLineDef, m.height);
            senseRows_.push_back(std::move(r));
        }
    }
}

void MainWindow::renderToDC(HDC targetDc) {
    if (!hwnd_ || !targetDc) return;
    if (!rt_ && !initD2D()) return;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left;
    int hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0 || !ensureBackBuffer(wPx, hPx)) return;

    RECT bindRc{ 0, 0, wPx, hPx };
    if (FAILED(rt_->BindDC(backDc_, &bindRc))) return;
    rt_->SetDpi(96.0f * dpiScale_, 96.0f * dpiScale_);

    const auto pal = ui::getPalette(dark_);
    const UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    const float W = clientW_;
    const float H = clientH_;
    const float contentW = std::max(260.0f, W - kPadX * 2.0f);

    if (copiedToast_ && GetTickCount64() > copiedToastEndTick_) {
        copiedToast_ = false;
    }

    rt_->BeginDraw();
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    rt_->Clear(pal.canvasBg);

    ComPtr<ID2D1SolidColorBrush> brSurface, brBorder, brInput, brInputBorder, brPrimary, brSec, brMuted;
    ComPtr<ID2D1SolidColorBrush> brAccent, brAccentHover, brAccentSoft, brAccentBorder, brAccentTxt, brOnAccent;
    ComPtr<ID2D1SolidColorBrush> brDiv, brCtrl, brCtrlHov, brInset, brInsetBorder, brHlTxt;
    rt_->CreateSolidColorBrush(pal.surface, &brSurface);
    rt_->CreateSolidColorBrush(pal.surfaceBorder, &brBorder);
    rt_->CreateSolidColorBrush(pal.inputBg, &brInput);
    rt_->CreateSolidColorBrush(pal.inputBorder, &brInputBorder);
    rt_->CreateSolidColorBrush(pal.textPrimary, &brPrimary);
    rt_->CreateSolidColorBrush(pal.textSecondary, &brSec);
    rt_->CreateSolidColorBrush(pal.textMuted, &brMuted);
    rt_->CreateSolidColorBrush(pal.accent, &brAccent);
    rt_->CreateSolidColorBrush(pal.accentHover, &brAccentHover);
    rt_->CreateSolidColorBrush(pal.accentSoft, &brAccentSoft);
    rt_->CreateSolidColorBrush(pal.accentBorder, &brAccentBorder);
    rt_->CreateSolidColorBrush(pal.accentText, &brAccentTxt);
    rt_->CreateSolidColorBrush(pal.onAccent, &brOnAccent);
    rt_->CreateSolidColorBrush(pal.divider, &brDiv);
    rt_->CreateSolidColorBrush(pal.controlBg, &brCtrl);
    rt_->CreateSolidColorBrush(pal.controlHover, &brCtrlHov);
    rt_->CreateSolidColorBrush(pal.insetBg, &brInset);
    rt_->CreateSolidColorBrush(pal.insetBorder, &brInsetBorder);
    rt_->CreateSolidColorBrush(pal.hlText, &brHlTxt);

    auto drawText = [&](const std::wstring& s, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, ID2D1Brush* br) {
        rt_->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt, r, br);
    };

    auto drawCenteredText = [&](const std::wstring& s, IDWriteTextFormat* fmt, float fontSize, const RectF& r, ID2D1Brush* br,
                                DWRITE_TEXT_ALIGNMENT hAlign = DWRITE_TEXT_ALIGNMENT_CENTER) {
        if (!fmt || !dwrite_ || s.empty() || r.width() <= 0.5f) return;
        ComPtr<IDWriteTextLayout> tl;
        if (FAILED(dwrite_->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt,
                                             std::max(1.0f, r.width()), std::max(fontSize + 8.0f, r.height()), &tl)) || !tl) {
            return;
        }
        tl->SetTextAlignment(hAlign);
        float midY = (r.top + r.bottom) * 0.5f;
        float optMid = getOpticalMidOffset(tl.Get(), fontSize, 0.35f);
        rt_->DrawTextLayout(D2D1::Point2F(r.left, midY - optMid), tl.Get(), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    // ---- INTEGRATED CUSTOM TITLE BAR (y = 0..40) ----
    {
        const bool winActive = chrome_.isActive();
        constexpr float kIconSz = 20.0f;
        float midY = kTitleBarH * 0.5f;
        RectF iconR{ kPadX, midY - kIconSz * 0.5f, kPadX + kIconSz, midY + kIconSz * 0.5f };
        ui::drawAppIcon(rt_.Get(), iconR, dpiScale_, winActive ? 1.0f : 0.62f);

        drawCenteredText(L"HoverDict", fmtTitle_.Get(), kFontTitle,
                         { iconR.right + 9.0f, 0.0f, hoverPillRect_.left - 12.0f, kTitleBarH },
                         winActive ? brPrimary.Get() : brMuted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    // Dynamic-width hover status pill button (in title bar)
    {
        float rad = hoverPillRect_.height() * 0.5f;
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(hoverPillRect_.left, hoverPillRect_.top, hoverPillRect_.right, hoverPillRect_.bottom), rad, rad);
        rt_->FillRoundedRectangle(rr, hoveredCtrl_ == 3 ? brCtrlHov.Get() : brCtrl.Get());
        rt_->DrawRoundedRectangle(rr, brBorder.Get(), 1.0f);

        ComPtr<ID2D1SolidColorBrush> dotBr;
        rt_->CreateSolidColorBrush(cfg_.enabled ? pal.success : pal.warning, &dotBr);
        float midY = (hoverPillRect_.top + hoverPillRect_.bottom) * 0.5f;
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(hoverPillRect_.left + 12.0f, midY), 3.5f, 3.5f), dotBr.Get());

        std::wstring lbl = formatHoverPillText();
        drawCenteredText(lbl, fmtBadge_.Get(), kFontBadge,
                         { hoverPillRect_.left + 21.0f, hoverPillRect_.top, hoverPillRect_.right - 9.0f, hoverPillRect_.bottom },
                         chrome_.isActive() ? brSec.Get() : brMuted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    // Settings gear icon button directly beside Minimize / Maximize / Close
    ui::drawGearGlyph(d2dFactory_.Get(), rt_.Get(), settingsBtnRect_,
                      hoveredCtrl_ == 4, chrome_.isActive(), pal);

    // Subtle vertical divider separating app actions from standard window caption controls
    {
        float sepX = clientW_ - chrome_.captionButtonsTotalWidth() - 5.0f;
        rt_->DrawLine(D2D1::Point2F(sepX, 12.0f), D2D1::Point2F(sepX, kTitleBarH - 12.0f), brDiv.Get(), 1.0f);
    }

    // Standard Windows 11 Minimize / Maximize-or-Restore / Close caption buttons
    chrome_.renderCaptionButtons(hwnd_, rt_.Get(), pal, dark_, dpiScale_);

    // Rounded Search Bar Container
    {
        bool focused = (GetFocus() == searchEdit_);
        D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(
            D2D1::RectF(searchBoxRect_.left, searchBoxRect_.top, searchBoxRect_.right, searchBoxRect_.bottom),
            ui::kRadiusInset, ui::kRadiusInset);
        rt_->FillRoundedRectangle(srr, brInput.Get());
        rt_->DrawRoundedRectangle(srr, focused ? brAccent.Get() : brInputBorder.Get(), focused ? 1.5f : 1.0f);

        if (!currentQuery_.empty()) {
            D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(
                D2D1::RectF(clearBtnRect_.left, clearBtnRect_.top, clearBtnRect_.right, clearBtnRect_.bottom),
                ui::kRadiusControl, ui::kRadiusControl);
            if (hoveredCtrl_ == 1) rt_->FillRoundedRectangle(crr, brCtrlHov.Get());
            float cx = (clearBtnRect_.left + clearBtnRect_.right) * 0.5f;
            float cy = (clearBtnRect_.top + clearBtnRect_.bottom) * 0.5f;
            float d = 4.0f;
            ID2D1Brush* xBr = (hoveredCtrl_ == 1) ? brPrimary.Get() : brMuted.Get();
            rt_->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), xBr, 1.3f);
            rt_->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), xBr, 1.3f);
        }
    }

    // Primary Translate / Lookup button with hover state
    {
        D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(
            D2D1::RectF(translateBtnRect_.left, translateBtnRect_.top, translateBtnRect_.right, translateBtnRect_.bottom),
            ui::kRadiusInset, ui::kRadiusInset);
        rt_->FillRoundedRectangle(trr, hoveredCtrl_ == 2 ? brAccentHover.Get() : brAccent.Get());
        std::wstring lbl = (currentQuery_.find(' ') != std::string::npos)
            ? trW(uiLang, StrId::Translate)
            : trW(uiLang, StrId::Lookup);
        drawCenteredText(lbl, fmtSection_.Get(), kFontSection, translateBtnRect_, brOnAccent.Get());
    }

    // Header bottom divider
    rt_->DrawLine(D2D1::Point2F(0, kHeaderH), D2D1::Point2F(W, kHeaderH), brDiv.Get(), 1.0f);

    // ---- SCROLLABLE MAIN BODY ----
    rt_->PushAxisAlignedClip(D2D1::RectF(0, kHeaderH + 1.0f, W, H), D2D1_ANTIALIAS_MODE_ALIASED);
    rt_->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -scrollY_));

    lemmaChipRect_ = {};
    wordSpeakerRect_ = {};
    sentSpeakerRect_ = {};
    copyAiBtnRect_ = {};
    previewBtnRect_ = {};
    setupGuideBtnRect_ = {};
    sampleChips_.clear();
    historyChips_.clear();

    float y = kHeaderH + 20.0f;

    // Reusable helper: render inset bilingual sentence card with unified editorial highlights
    // and top-right sentence speaker button aligned with line 0.
    auto drawInsetSentenceBox = [&](float boxX, float boxY, float boxW,
                                    IDWriteTextLayout* enLay, const std::vector<ui::HighlightRange16>& enHl, float enRelY, bool srcCjk,
                                    IDWriteTextLayout* zhLay, const std::vector<ui::HighlightRange16>& zhHl, float zhRelY, bool trCjk,
                                    float boxH) {
        D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(
            D2D1::RectF(boxX, boxY, boxX + boxW, boxY + boxH), ui::kRadiusInset, ui::kRadiusInset);
        rt_->FillRoundedRectangle(srr, brInset.Get());
        rt_->DrawRoundedRectangle(srr, brInsetBorder.Get(), 1.0f);

        const float tx = boxX + 14.0f;
        if (enLay) {
            ui::drawEditorialHighlights(rt_.Get(), enLay, tx, boxY + enRelY, enHl, pal, kFontSentEn, srcCjk, 1.0f);
            for (const auto& r : enHl) enLay->SetDrawingEffect(brHlTxt.Get(), { r.start, r.length });
            rt_->DrawTextLayout(D2D1::Point2F(tx, boxY + enRelY), enLay, brSec.Get());
            if (!enHl.empty()) enLay->SetDrawingEffect(nullptr, { 0, 0xFFFFFFFFu });

            float enMidY = boxY + enRelY + getOpticalMidOffset(enLay, kFontSentEn, 0.35f);
            float spkRight = boxX + boxW - 10.0f;
            sentSpeakerRect_ = { spkRight - 24.0f, enMidY - 12.0f, spkRight, enMidY + 12.0f };
            ui::drawSpeakerGlyph(d2dFactory_.Get(), rt_.Get(), sentSpeakerRect_,
                                 hoveredCtrl_ == 7, speaker_.isSentencePulsing(), 0.0f, pal);
        }
        if (zhLay) {
            ui::drawEditorialHighlights(rt_.Get(), zhLay, tx, boxY + zhRelY, zhHl, pal, kFontDef, trCjk, 1.0f);
            for (const auto& r : zhHl) zhLay->SetDrawingEffect(brHlTxt.Get(), { r.start, r.length });
            rt_->DrawTextLayout(D2D1::Point2F(tx, boxY + zhRelY), zhLay, brPrimary.Get());
            if (!zhHl.empty()) zhLay->SetDrawingEffect(nullptr, { 0, 0xFFFFFFFFu });
        }
    };

    auto measureLayoutW = [&](const std::wstring& s, IDWriteTextFormat* fmt, float maxW = 360.0f) -> float {
        if (!dwrite_ || !fmt || s.empty()) return 0.0f;
        ComPtr<IDWriteTextLayout> tl;
        if (SUCCEEDED(dwrite_->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, maxW, 32.0f, &tl)) && tl) {
            DWRITE_TEXT_METRICS tm{};
            tl->GetMetrics(&tm);
            return std::ceil(tm.width);
        }
        return 0.0f;
    };

    if (currentQuery_.empty()) {
        // ---- WELCOME & LIVE HOVER SANDBOX ----
        ui::VStack page(kPadX, y, contentW, ui::kSpaceLG);

        // Optional Setup Guide banner when no offline dictionary or local AI model is ready yet
        bool needsSetupBanner = (totalDictEntries_ == 0) ||
            (cfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal && !aiReady_ &&
             (aiStatusText_.find("No ") != std::string::npos || aiStatusText_.find("missing") != std::string::npos));
        if (needsSetupBanner && cbs_.onOpenOnboarding) {
            std::wstring bTitle = trW(uiLang, StrId::MainSetupBannerTitle);
            std::wstring bBody = trW(uiLang, StrId::MainSetupBannerBody);
            std::wstring bBtn = trW(uiLang, StrId::MainOpenSetupBtn);
            float btnW = std::max(128.0f, measureLayoutW(bBtn, fmtBadge_.Get(), 220.0f) + 28.0f);

            ui::CardBuilder card(page, ui::kSpaceXL, ui::kSpaceLG, ui::kSpaceSM);
            float textAreaW = std::max(160.0f, card.body().width() - btnW - ui::kSpaceLG);
            ComPtr<IDWriteTextLayout> bLay;
            dwrite_->CreateTextLayout(bBody.c_str(), static_cast<UINT32>(bBody.size()),
                                      fmtMeta_.Get(), textAreaW, 80.0f, &bLay);
            DWRITE_TEXT_METRICS bm{};
            if (bLay) bLay->GetMetrics(&bm);
            float rowH = std::max(38.0f, 18.0f + 4.0f + std::ceil(bm.height));
            RectF rowR = card.body().take(rowH);
            RectF cardR = card.finish();

            ui::HStack row(rowR, ui::kSpaceLG);
            setupGuideBtnRect_ = row.takeRight(btnW, ui::kControlH, ui::VAlign::Center);
            RectF txtR = row.takeRemaining();
            ui::TwoLineSlot lines = ui::layoutTwoLines(txtR, 18.0f, std::max(16.0f, std::ceil(bm.height)), 4.0f);

            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(cardR.left, cardR.top, cardR.right, cardR.bottom), ui::kRadiusCard, ui::kRadiusCard);
            rt_->FillRoundedRectangle(rr, brAccentSoft.Get());
            rt_->DrawRoundedRectangle(rr, brAccentBorder.Get(), 1.0f);

            drawCenteredText(bTitle, fmtSection_.Get(), kFontSection, lines.line1, brAccentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
            if (bLay) rt_->DrawTextLayout(D2D1::Point2F(lines.line2.left, lines.line2.top), bLay.Get(), brSec.Get());

            D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(
                D2D1::RectF(setupGuideBtnRect_.left, setupGuideBtnRect_.top, setupGuideBtnRect_.right, setupGuideBtnRect_.bottom),
                ui::kRadiusControl, ui::kRadiusControl);
            rt_->FillRoundedRectangle(brr, hoveredCtrl_ == 10 ? brAccentHover.Get() : brAccent.Get());
            drawCenteredText(bBtn, fmtBadge_.Get(), kFontBadge, setupGuideBtnRect_, brOnAccent.Get());
        }

        // System Status & Preview Card
        {
            std::wstring line1 = trFmtW(uiLang, StrId::MainStatusDictFmt,
                                        ui::formatNumberWithCommas(totalDictEntries_),
                                        utf8ToWide(aiStatusText_));
            std::wstring line2 = trFmtW(uiLang, StrId::MainStatusHoldFmt,
                                        utf8ToWide(formatShortcut(cfg_.shortcutVks)),
                                        std::to_wstring(cfg_.holdMs));
            std::wstring prevLbl = trW(uiLang, StrId::MainPreviewPopup);
            float btnW = std::max(114.0f, measureLayoutW(prevLbl, fmtBadge_.Get(), 200.0f) + 28.0f);

            ui::CardBuilder card(page, ui::kSpaceXL, ui::kSpaceLG, ui::kSpaceSM);
            float textAreaW = std::max(160.0f, card.body().width() - btnW - ui::kSpaceLG);
            ComPtr<IDWriteTextLayout> l2Lay;
            dwrite_->CreateTextLayout(line2.c_str(), static_cast<UINT32>(line2.size()),
                                      fmtMeta_.Get(), textAreaW, 80.0f, &l2Lay);
            DWRITE_TEXT_METRICS l2m{};
            if (l2Lay) l2Lay->GetMetrics(&l2m);
            float l2H = std::max(16.0f, std::ceil(l2m.height));
            RectF rowR = card.body().take(std::max(38.0f, 18.0f + 5.0f + l2H));
            RectF cardR = card.finish();

            ui::HStack row(rowR, ui::kSpaceLG);
            previewBtnRect_ = row.takeRight(btnW, ui::kControlH, ui::VAlign::Center);
            RectF txtR = row.takeRemaining();
            ui::TwoLineSlot lines = ui::layoutTwoLines(txtR, 18.0f, l2H, 5.0f);

            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(cardR.left, cardR.top, cardR.right, cardR.bottom), ui::kRadiusCard, ui::kRadiusCard);
            rt_->FillRoundedRectangle(rr, brSurface.Get());
            rt_->DrawRoundedRectangle(rr, brBorder.Get(), 1.0f);

            ComPtr<ID2D1SolidColorBrush> dotBr;
            rt_->CreateSolidColorBrush(aiReady_ ? pal.success : pal.warning, &dotBr);
            float dotMidY = (lines.line1.top + lines.line1.bottom) * 0.5f;
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(lines.line1.left + 4.0f, dotMidY), 3.75f, 3.75f), dotBr.Get());

            drawCenteredText(line1, fmtSection_.Get(), kFontSection,
                             { lines.line1.left + 15.0f, lines.line1.top, lines.line1.right, lines.line1.bottom },
                             brPrimary.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
            if (l2Lay) {
                rt_->DrawTextLayout(D2D1::Point2F(lines.line2.left, lines.line2.top), l2Lay.Get(), brMuted.Get());
            }

            D2D1_ROUNDED_RECT prr = D2D1::RoundedRect(
                D2D1::RectF(previewBtnRect_.left, previewBtnRect_.top, previewBtnRect_.right, previewBtnRect_.bottom),
                ui::kRadiusControl, ui::kRadiusControl);
            rt_->FillRoundedRectangle(prr, hoveredCtrl_ == 5 ? brCtrlHov.Get() : brCtrl.Get());
            rt_->DrawRoundedRectangle(prr, hoveredCtrl_ == 5 ? brAccentBorder.Get() : brBorder.Get(), 1.0f);
            drawCenteredText(prevLbl, fmtBadge_.Get(), kFontBadge, previewBtnRect_,
                             hoveredCtrl_ == 5 ? brAccentTxt.Get() : brPrimary.Get());
        }

        // Interactive Hover Sandbox Card (separate spaced paragraphs per language!)
        {
            auto hasSrc = [&](const char* code) {
                for (const auto& s : cfg_.sourceLanguages) {
                    if (normalizeSourceLanguageCode(s) == code) return true;
                }
                return false;
            };
            std::vector<std::wstring> paragraphs;
            if (hasSrc("en") || cfg_.sourceLanguages.empty()) {
                paragraphs.push_back(
                    L"In modern cloud computing, high-speed fiber networks have become ubiquitous across major cities. "
                    L"Meanwhile, the ephemeral beauty of spring blossoms reminds engineers to build resilient, responsive software.");
            }
            if (hasSrc("zh")) {
                paragraphs.push_back(
                    L"\x6DF1\x5EA6\x5B66\x4E60\x4E2D\x7684\x795E\x7ECF\x7F51\x7EDC\x5EFA\x6A21\x5927\x5E45\x63D0\x5347\x4E86\x8DE8\x8BED\x8A00\x7FFB\x8BD1\x4E0E\x7406\x89E3\x80FD\x529B\x3002");
            }
            if (hasSrc("tr")) {
                paragraphs.push_back(
                    L"Modern yapay zeka algoritmalar\x0131, karma\x015F\x0131k metinleri ve \x00E7\x00F6z\x00FCmlemeleri h\x0131zla anlayabilir.");
            }
            if (paragraphs.empty()) {
                paragraphs.push_back(
                    L"Hover over any word in any language, code snippet, or equation to see instant dictionary definitions and AI context.");
            }

            ui::CardBuilder card(page, ui::kSpaceXL, ui::kSpaceLG, ui::kSpaceMD);
            RectF hdrR = card.addSectionHeader(ui::kSectionH);

            struct ParaItem {
                ComPtr<IDWriteTextLayout> lay;
                RectF rect;
            };
            std::vector<ParaItem> paraItems;
            paraItems.reserve(paragraphs.size());
            for (size_t i = 0; i < paragraphs.size(); ++i) {
                ComPtr<IDWriteTextLayout> lay;
                dwrite_->CreateTextLayout(paragraphs[i].c_str(), static_cast<UINT32>(paragraphs[i].size()),
                                          fmtBody_.Get(), card.body().width(), 320.0f, &lay);
                DWRITE_TEXT_METRICS pm{};
                if (lay) lay->GetMetrics(&pm);
                float gapBefore = (i == 0) ? ui::kSpaceMD : 10.0f;
                RectF pr = card.body().take(std::max(kLineBody, std::ceil(pm.height)), gapBefore);
                paraItems.push_back({ lay, pr });
            }
            RectF cardR = card.finish();

            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(cardR.left, cardR.top, cardR.right, cardR.bottom), ui::kRadiusCard, ui::kRadiusCard);
            rt_->FillRoundedRectangle(rr, brSurface.Get());
            rt_->DrawRoundedRectangle(rr, brBorder.Get(), 1.0f);

            std::wstring hdr = trFmtW(uiLang, StrId::MainSandboxHeaderFmt, utf8ToWide(formatShortcut(cfg_.shortcutVks)));
            drawCenteredText(hdr, fmtBadge_.Get(), kFontBadge, hdrR, brMuted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
            for (const auto& pi : paraItems) {
                if (pi.lay) rt_->DrawTextLayout(D2D1::Point2F(pi.rect.left, pi.rect.top), pi.lay.Get(), brPrimary.Get());
            }
        }

        // Quick-click example word chips (crisp 6px Fluent tactile chips)
        {
            RectF secR = page.take(ui::kSectionH, ui::kSpaceXL);
            drawCenteredText(trW(uiLang, StrId::MainQuickExamples), fmtBadge_.Get(), kFontBadge,
                             secR, brMuted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);

            std::vector<std::string> samples;
            auto hasSrc = [&](const char* code) {
                for (const auto& s : cfg_.sourceLanguages) {
                    if (normalizeSourceLanguageCode(s) == code) return true;
                }
                return false;
            };
            if (hasSrc("en") || cfg_.sourceLanguages.empty()) {
                samples.push_back("ephemeral");
                samples.push_back("ubiquitous");
                samples.push_back("resilient");
            }
            if (hasSrc("zh")) {
                samples.push_back("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C");
                samples.push_back("\xE5\xBB\xBA\xE6\xA8\xA1");
            }
            if (hasSrc("tr")) {
                samples.push_back("dayan\xC4\xB1kl\xC4\xB1");
                samples.push_back("\xC3\xA7\xC3\xB6z\xC3\xBCmleme");
            }
            if (samples.size() < 4) {
                samples.push_back("serendipity");
                samples.push_back("pragmatic");
            }

            float chipY = page.nextY(ui::kSpaceSM);
            float cx = kPadX;
            const float chipH = 30.0f;
            for (int i = 0; i < static_cast<int>(samples.size()); ++i) {
                std::string s = samples[i];
                std::wstring ws = utf8ToWide(s);
                float cw = measureLayoutW(ws, fmtSmall_.Get(), 220.0f) + 24.0f;
                if (cx > kPadX && cx + cw > kPadX + contentW) { cx = kPadX; chipY += chipH + ui::kSpaceSM; }
                RectF r{ cx, chipY, cx + cw, chipY + chipH };
                bool hov = (!hoveredChipIsHist_ && hoveredChipIdx_ == i);
                D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), ui::kRadiusControl, ui::kRadiusControl);
                rt_->FillRoundedRectangle(crr, hov ? brAccentSoft.Get() : brSurface.Get());
                rt_->DrawRoundedRectangle(crr, hov ? brAccentBorder.Get() : brBorder.Get(), 1.0f);
                drawCenteredText(ws, fmtSmall_.Get(), kFontSmall, r, hov ? brAccentTxt.Get() : brPrimary.Get());
                sampleChips_.push_back({ s, r });
                cx += cw + ui::kSpaceSM;
            }
            page.take((chipY + chipH) - page.nextY(ui::kSpaceSM), ui::kSpaceSM);
        }

        // Recent lookup history
        if (!history_.empty()) {
            RectF secR = page.take(ui::kSectionH, ui::kSpaceXL);
            drawCenteredText(trW(uiLang, StrId::MainRecent), fmtBadge_.Get(), kFontBadge,
                             secR, brMuted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);

            float chipY = page.nextY(ui::kSpaceSM);
            float cx = kPadX;
            const float chipH = 28.0f;
            for (int i = 0; i < static_cast<int>(history_.size()); ++i) {
                std::wstring ws = utf8ToWide(history_[i]);
                float cw = measureLayoutW(ws, fmtSmall_.Get(), 220.0f) + 22.0f;
                if (cx > kPadX && cx + cw > kPadX + contentW) { cx = kPadX; chipY += chipH + ui::kSpaceSM; }
                RectF r{ cx, chipY, cx + cw, chipY + chipH };
                bool hov = (hoveredChipIsHist_ && hoveredChipIdx_ == i);
                D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), ui::kRadiusControl, ui::kRadiusControl);
                rt_->FillRoundedRectangle(crr, hov ? brCtrlHov.Get() : brCtrl.Get());
                rt_->DrawRoundedRectangle(crr, hov ? brAccentBorder.Get() : brBorder.Get(), 0.75f);
                drawCenteredText(ws, fmtSmall_.Get(), kFontSmall, r, hov ? brPrimary.Get() : brSec.Get());
                historyChips_.push_back({ history_[i], r });
                cx += cw + ui::kSpaceSM;
            }
            page.take((chipY + chipH) - page.nextY(ui::kSpaceSM), ui::kSpaceSM);
        }

        y = page.bottom() + ui::kSpaceMD;
    } else {
        // ---- LOOKUP / TRANSLATION RESULT CARDS ----
        bool isSingleWord = (currentQuery_.find(' ') == std::string::npos);
        bool wordMissingReplacedByAi = isSingleWord && !dict_.found && hasAi_ && ai_.ok;

        // 1) Offline Dictionary Card (for single-word lookup)
        if (isSingleWord) {
            float cardTop = y;
            float innerY = cardTop + 18.0f;

            std::wstring hw = utf8ToWide(dict_.found && !dict_.headword.empty() ? dict_.headword : currentQuery_);
            ComPtr<IDWriteTextLayout> hwLay;
            dwrite_->CreateTextLayout(hw.c_str(), static_cast<UINT32>(hw.size()), fmtHeadword_.Get(), contentW - 160.0f, 44.0f, &hwLay);
            DWRITE_TEXT_METRICS hwm{};
            if (hwLay) hwLay->GetMetrics(&hwm);
            float hwMidY = innerY + getOpticalMidOffset(hwLay.Get(), kFontHeadword, 0.34f);

            bool hasPhonetic = dict_.found && !dict_.phonetic.empty();
            float phRowY = innerY + std::max(30.0f, hwm.height) + 4.0f;
            float defStartY = hasPhonetic ? (phRowY + 28.0f) : (innerY + std::max(30.0f, hwm.height) + 12.0f);

            float defsH = 0.0f;
            if (dict_.found && !senseRows_.empty()) {
                for (size_t i = 0; i < senseRows_.size(); ++i) {
                    defsH += senseRows_[i].h;
                    if (i + 1 < senseRows_.size()) defsH += kSenseRowGap;
                }
            } else if (!wordMissingReplacedByAi) {
                defsH = kLineBody;
            }

            float cardH = wordMissingReplacedByAi
                ? (defStartY - cardTop + 4.0f)
                : ((defStartY - cardTop) + defsH + 18.0f);

            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(kPadX, cardTop, kPadX + contentW, cardTop + cardH), ui::kRadiusCard, ui::kRadiusCard);
            rt_->FillRoundedRectangle(rr, brSurface.Get());
            rt_->DrawRoundedRectangle(rr, brBorder.Get(), 1.0f);

            if (hwLay) rt_->DrawTextLayout(D2D1::Point2F(kPadX + 20.0f, innerY), hwLay.Get(), brPrimary.Get());

            // Lemma badge optically centered on headword (clickable to jump to lemma entry)
            float afterHwX = kPadX + 20.0f + hwm.width + 10.0f;
            if (dict_.found && !dict_.lemma.empty() && toLowerUtf8(dict_.lemma) != toLowerUtf8(dict_.headword)) {
                std::wstring lw = utf8ToWide(dict_.lemma);
                ComPtr<IDWriteTextLayout> ll;
                dwrite_->CreateTextLayout(lw.c_str(), static_cast<UINT32>(lw.size()), fmtBadge_.Get(), 220.0f, 22.0f, &ll);
                if (ll) {
                    float pillH = ui::kBadgeH;
                    float pillW = ui::measureLemmaChipWidth(ll.Get());
                    float pillTop = hwMidY - pillH * 0.5f;
                    lemmaChipRect_ = { afterHwX, pillTop, afterHwX + pillW, pillTop + pillH };
                    ui::drawLemmaChip(d2dFactory_.Get(), rt_.Get(), dwrite_.Get(), lemmaChipRect_,
                                      ll.Get(), lw, false, hoveredCtrl_ == 9, pal, dark_, 1.0f);
                    afterHwX += pillW + 8.0f;
                }
            }

            // Right-aligned tags micro-pill (or AI badge if unknown word explained by AI)
            if (dict_.found && (!dict_.tags.empty() || !dict_.source.empty())) {
                std::wstring tg = utf8ToWide(!dict_.tags.empty() ? dict_.tags : dict_.source);
                ComPtr<IDWriteTextLayout> tl;
                dwrite_->CreateTextLayout(tg.c_str(), static_cast<UINT32>(tg.size()), fmtBadge_.Get(), 220.0f, 22.0f, &tl);
                if (tl) {
                    DWRITE_TEXT_METRICS tm{};
                    tl->GetMetrics(&tm);
                    float pillH = 20.0f;
                    float pillW = tm.width + 14.0f;
                    float tx = kPadX + contentW - 20.0f - pillW;
                    float py = hwMidY - pillH * 0.5f;
                    ComPtr<ID2D1SolidColorBrush> tbg, tbd;
                    rt_->CreateSolidColorBrush(pal.tagBg, &tbg);
                    rt_->CreateSolidColorBrush(pal.tagBorder, &tbd);
                    D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(D2D1::RectF(tx, py, tx + pillW, py + pillH), ui::kRadiusPill, ui::kRadiusPill);
                    rt_->FillRoundedRectangle(trr, tbg.Get());
                    rt_->DrawRoundedRectangle(trr, tbd.Get(), 0.75f);
                    float ty = hwMidY - getOpticalMidOffset(tl.Get(), kFontBadge, 0.35f);
                    rt_->DrawTextLayout(D2D1::Point2F(tx + 7.0f, ty), tl.Get(), brMuted.Get());
                }
            } else if (wordMissingReplacedByAi) {
                std::wstring tg = trW(uiLang, StrId::MainWordAiBadge);
                ComPtr<IDWriteTextLayout> tl;
                dwrite_->CreateTextLayout(tg.c_str(), static_cast<UINT32>(tg.size()), fmtBadge_.Get(), 100.0f, 22.0f, &tl);
                if (tl) {
                    DWRITE_TEXT_METRICS tm{};
                    tl->GetMetrics(&tm);
                    float pillH = 20.0f;
                    float pillW = tm.width + 14.0f;
                    float tx = kPadX + contentW - 20.0f - pillW;
                    float py = hwMidY - pillH * 0.5f;
                    D2D1_ROUNDED_RECT trr = D2D1::RoundedRect(D2D1::RectF(tx, py, tx + pillW, py + pillH), ui::kRadiusPill, ui::kRadiusPill);
                    rt_->FillRoundedRectangle(trr, brAccentSoft.Get());
                    rt_->DrawRoundedRectangle(trr, brAccentBorder.Get(), 0.75f);
                    float ty = hwMidY - getOpticalMidOffset(tl.Get(), kFontBadge, 0.35f);
                    rt_->DrawTextLayout(D2D1::Point2F(tx + 7.0f, ty), tl.Get(), brAccentTxt.Get());
                }
            }

            // Phonetic + Speaker button (inline when no phonetic!)
            if (hasPhonetic) {
                std::wstring ph = L"/" + utf8ToWide(dict_.phonetic) + L"/";
                ComPtr<IDWriteTextLayout> pl;
                dwrite_->CreateTextLayout(ph.c_str(), static_cast<UINT32>(ph.size()), fmtPhonetic_.Get(), contentW - 80.0f, 24.0f, &pl);
                float spkX = kPadX + 20.0f;
                float phMidY = phRowY + 10.0f;
                if (pl) {
                    DWRITE_TEXT_METRICS pm{};
                    pl->GetMetrics(&pm);
                    phMidY = phRowY + getOpticalMidOffset(pl.Get(), kFontPhonetic, 0.34f);
                    rt_->DrawTextLayout(D2D1::Point2F(spkX, phRowY), pl.Get(), brMuted.Get());
                    spkX += pm.width + 8.0f;
                }
                wordSpeakerRect_ = { spkX, phMidY - 12.0f, spkX + 24.0f, phMidY + 12.0f };
            } else {
                wordSpeakerRect_ = { afterHwX, hwMidY - 12.0f, afterHwX + 24.0f, hwMidY + 12.0f };
            }
            ui::drawSpeakerGlyph(d2dFactory_.Get(), rt_.Get(), wordSpeakerRect_,
                                 hoveredCtrl_ == 6, speaker_.isWordPulsing(), 0.0f, pal);

            // Definitions (unified vertical rail + optically aligned POS pill)
            float dy = defStartY;
            if (dict_.found && !senseRows_.empty()) {
                const float defRailX = (posColW_ > 0.0f) ? (kPadX + 20.0f + posColW_ + kPosGap) : (kPadX + 20.0f);
                for (const auto& sr : senseRows_) {
                    if (!sr.pos.empty() && sr.posLay) {
                        DWRITE_TEXT_METRICS pm{};
                        sr.posLay->GetMetrics(&pm);
                        float pw = std::min(posColW_, std::max(26.0f, std::ceil(pm.width) + 12.0f));
                        ui::drawAlignedPosBadge(
                            rt_.Get(), sr.pos, sr.posLay.Get(), kFontBadge,
                            sr.defLay.Get(), kFontDef,
                            kPadX + 20.0f, dy, pw, kPosPillH, dark_, 1.0f);
                    }
                    if (sr.defLay) rt_->DrawTextLayout(D2D1::Point2F(defRailX, dy), sr.defLay.Get(), brPrimary.Get());
                    dy += sr.h + kSenseRowGap;
                }
            } else if (!wordMissingReplacedByAi) {
                std::wstring hint = trW(uiLang, aiLoading_ ? StrId::MainWordMissingLoading : StrId::MainWordMissingHint);
                ComPtr<IDWriteTextLayout> hl;
                dwrite_->CreateTextLayout(hint.c_str(), static_cast<UINT32>(hint.size()), fmtBody_.Get(), contentW - 56.0f, 48.0f, &hl);
                if (hl) {
                    float dotCy = dy + getOpticalMidOffset(hl.Get(), kFontBody, 0.35f);
                    ComPtr<ID2D1SolidColorBrush> dotBr;
                    rt_->CreateSolidColorBrush(aiLoading_ ? pal.accent : pal.textMuted, &dotBr);
                    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kPadX + 24.0f, dotCy), 3.0f, 3.0f), dotBr.Get());
                    rt_->DrawTextLayout(D2D1::Point2F(kPadX + 35.0f, dy), hl.Get(), brMuted.Get());
                }
            }

            y = cardTop + cardH + 16.0f;
        }

        // 2) AI Translation / Contextual Explanation Card
        if (aiLoading_ || hasAi_ || !isSingleWord) {
            float cardTop = y;
            float innerW = contentW - 40.0f;

            if (aiLoading_) {
                float cardH = 76.0f;
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(kPadX, cardTop, kPadX + contentW, cardTop + cardH), ui::kRadiusCard, ui::kRadiusCard);
                rt_->FillRoundedRectangle(rr, brSurface.Get());
                rt_->DrawRoundedRectangle(rr, brBorder.Get(), 1.0f);
                drawText(trW(uiLang, StrId::MainAiCardLoadingTitle), fmtSection_.Get(), D2D1::RectF(kPadX + 20.0f, cardTop + 16.0f, kPadX + 300.0f, cardTop + 36.0f), brAccentTxt.Get());
                std::string effModel = cfg_.ai.effectivePrimaryModel();
                drawText(trFmtW(uiLang, StrId::MainAiAnalyzingFmt, utf8ToWide(effModel.empty() ? "AI" : effModel)),
                         fmtBody_.Get(), D2D1::RectF(kPadX + 20.0f, cardTop + 40.0f, kPadX + contentW - 20.0f, cardTop + 64.0f), brMuted.Get());
                y = cardTop + cardH + 16.0f;
            } else if (hasAi_ && ai_.ok) {
                ComPtr<IDWriteTextLayout> ctxLay, enLay, zhLay;
                std::vector<ui::HighlightRange16> enHl, zhHl;
                const bool srcIsCjk = isCjkDominantUtf8(ai_.sentence.text);
                const bool trIsCjk = isCjkDominantUtf8(ai_.translation.text);

                const float boxPadX = 14.0f;
                const float boxPadY = 12.0f;
                const float boxInnerW = innerW - boxPadX * 2.0f;

                if (!ai_.contextMeaning.empty()) {
                    std::wstring cw = isSingleWord
                        ? utf8ToWide(ai_.contextMeaning)
                        : (trW(uiLang, StrId::MainNotePrefix) + utf8ToWide(ai_.contextMeaning));
                    dwrite_->CreateTextLayout(cw.c_str(), static_cast<UINT32>(cw.size()), fmtBody_.Get(), innerW, 300.0f, &ctxLay);
                }

                float enRelY = boxPadY;
                float zhRelY = boxPadY;
                float boxInnerH = boxPadY;
                bool hasEn = !ai_.sentence.text.empty();
                bool hasZh = !ai_.translation.text.empty();

                if (hasEn) {
                    std::wstring ew = utf8ToWide(ai_.sentence.text);
                    const float enMaxW = std::max(140.0f, boxInnerW - 28.0f);
                    dwrite_->CreateTextLayout(ew.c_str(), static_cast<UINT32>(ew.size()),
                                              srcIsCjk ? fmtDef_.Get() : fmtSentEn_.Get(), enMaxW, 500.0f, &enLay);
                    enHl = ui::buildCleanHighlightRanges16(ai_.sentence.text, ai_.sentence.highlights);
                    if (enLay) {
                        for (const auto& r : enHl) enLay->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
                        DWRITE_TEXT_METRICS m{};
                        enLay->GetMetrics(&m);
                        enRelY = boxInnerH;
                        boxInnerH += std::max(24.0f, m.height);
                    }
                    if (hasZh) boxInnerH += 10.0f;
                }
                if (hasZh) {
                    std::wstring zw = utf8ToWide(ai_.translation.text);
                    dwrite_->CreateTextLayout(zw.c_str(), static_cast<UINT32>(zw.size()),
                                              trIsCjk ? fmtDef_.Get() : fmtSentEn_.Get(), boxInnerW, 500.0f, &zhLay);
                    zhHl = ui::buildCleanHighlightRanges16(ai_.translation.text, ai_.translation.highlights);
                    if (zhLay) {
                        for (const auto& r : zhHl) zhLay->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
                        DWRITE_TEXT_METRICS m{};
                        zhLay->GetMetrics(&m);
                        zhRelY = boxInnerH;
                        boxInnerH += m.height;
                    }
                }
                float sentenceBoxH = (hasEn || hasZh) ? (boxInnerH + boxPadY) : 0.0f;

                float cy = cardTop + 48.0f;
                float ctxY = 0.0f;
                float boxY = 0.0f;
                DWRITE_TEXT_METRICS ctxM{};
                if (ctxLay) ctxLay->GetMetrics(&ctxM);

                if (isSingleWord) {
                    if (ctxLay) {
                        ctxY = cy;
                        cy += ctxM.height + (sentenceBoxH > 0.0f ? 12.0f : 0.0f);
                    }
                    if (sentenceBoxH > 0.0f) {
                        boxY = cy;
                        cy += sentenceBoxH;
                    }
                } else {
                    if (sentenceBoxH > 0.0f) {
                        boxY = cy;
                        cy += sentenceBoxH + (ctxLay ? 12.0f : 0.0f);
                    }
                    if (ctxLay) {
                        ctxY = cy;
                        cy += ctxM.height;
                    }
                }

                float cardH = (cy - cardTop) + 18.0f;
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(kPadX, cardTop, kPadX + contentW, cardTop + cardH), ui::kRadiusCard, ui::kRadiusCard);
                rt_->FillRoundedRectangle(rr, brSurface.Get());
                rt_->DrawRoundedRectangle(rr, brBorder.Get(), 1.0f);

                // Card header row (HStack: optically aligned left title + right provider + Copy button)
                RectF hdrRowR{ kPadX + 20.0f, cardTop + 14.0f, kPadX + contentW - 20.0f, cardTop + 40.0f };
                ui::HStack hdrRow(hdrRowR, 10.0f);
                std::wstring copyLbl = trW(uiLang, copiedToast_ ? StrId::Copied : StrId::Copy);
                float copyW = std::max(58.0f, measureLayoutW(copyLbl, fmtBadge_.Get(), 120.0f) + 24.0f);
                copyAiBtnRect_ = hdrRow.takeRight(copyW, 24.0f, ui::VAlign::Center);

                D2D1_ROUNDED_RECT cbrr = D2D1::RoundedRect(
                    D2D1::RectF(copyAiBtnRect_.left, copyAiBtnRect_.top, copyAiBtnRect_.right, copyAiBtnRect_.bottom),
                    ui::kRadiusControl, ui::kRadiusControl);
                rt_->FillRoundedRectangle(cbrr, copiedToast_ ? brAccentSoft.Get() : (hoveredCtrl_ == 8 ? brCtrlHov.Get() : brCtrl.Get()));
                rt_->DrawRoundedRectangle(cbrr, copiedToast_ ? brAccentBorder.Get() : brBorder.Get(), 0.85f);
                drawCenteredText(copyLbl, fmtBadge_.Get(), kFontBadge, copyAiBtnRect_,
                                 copiedToast_ ? brAccentTxt.Get() : brSec.Get());

                if (!ai_.providerLabel.empty()) {
                    std::wstring pl = utf8ToWide(ai_.providerLabel) + L" \x00B7 " + std::to_wstring(static_cast<int>(ai_.elapsedMs)) + L"ms";
                    float pw = std::min(260.0f, measureLayoutW(pl, fmtMeta_.Get(), 260.0f) + 2.0f);
                    RectF provR = hdrRow.takeRight(pw, 24.0f, ui::VAlign::Center);
                    drawCenteredText(pl, fmtMeta_.Get(), kFontMeta, provR, brMuted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
                }

                std::wstring title = trW(uiLang, isSingleWord ? StrId::MainAiWordHeader : StrId::MainAiSentenceHeader);
                RectF titleR = hdrRow.takeRemaining(24.0f, ui::VAlign::Center);
                drawCenteredText(title, fmtSection_.Get(), kFontSection, titleR, brAccentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);

                if (isSingleWord) {
                    if (ctxLay) rt_->DrawTextLayout(D2D1::Point2F(kPadX + 20.0f, ctxY), ctxLay.Get(), brPrimary.Get());
                    if (sentenceBoxH > 0.0f) {
                        drawInsetSentenceBox(kPadX + 20.0f, boxY, innerW, enLay.Get(), enHl, enRelY, srcIsCjk, zhLay.Get(), zhHl, zhRelY, trIsCjk, sentenceBoxH);
                    }
                } else {
                    if (sentenceBoxH > 0.0f) {
                        drawInsetSentenceBox(kPadX + 20.0f, boxY, innerW, enLay.Get(), enHl, enRelY, srcIsCjk, zhLay.Get(), zhHl, zhRelY, trIsCjk, sentenceBoxH);
                    }
                    if (ctxLay) rt_->DrawTextLayout(D2D1::Point2F(kPadX + 20.0f, ctxY), ctxLay.Get(), brSec.Get());
                }

                y = cardTop + cardH + 16.0f;
            } else if (hasAi_ && !ai_.ok) {
                float cardH = 72.0f;
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(kPadX, cardTop, kPadX + contentW, cardTop + cardH), ui::kRadiusCard, ui::kRadiusCard);
                rt_->FillRoundedRectangle(rr, brSurface.Get());
                rt_->DrawRoundedRectangle(rr, brBorder.Get(), 1.0f);
                drawText(trW(uiLang, StrId::MainAiUnavailable), fmtSection_.Get(), D2D1::RectF(kPadX + 20.0f, cardTop + 16.0f, kPadX + 320.0f, cardTop + 36.0f), brMuted.Get());
                drawText(utf8ToWide(ai_.errorMessage), fmtSmall_.Get(), D2D1::RectF(kPadX + 20.0f, cardTop + 40.0f, kPadX + contentW - 20.0f, cardTop + 60.0f), brMuted.Get());
                y = cardTop + cardH + 16.0f;
            } else if (!isSingleWord) {
                drawText(trW(uiLang, StrId::MainSentencePressEnter),
                         fmtBody_.Get(), D2D1::RectF(kPadX + 4.0f, cardTop + 6.0f, kPadX + contentW, cardTop + 32.0f), brMuted.Get());
                y = cardTop + 40.0f;
            }
        }
    }

    contentBottomY_ = y + 12.0f;
    float viewH = std::max(1.0f, H - kHeaderH);
    maxScrollY_ = std::max(0.0f, (contentBottomY_ - kHeaderH) - viewH);
    if (scrollY_ > maxScrollY_) scrollY_ = maxScrollY_;

    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    rt_->PopAxisAlignedClip();

    // Minimal pill scrollbar when scrollable
    if (maxScrollY_ > 1.0f) {
        float trackTop = kHeaderH + 8.0f;
        float trackH = std::max(24.0f, H - kHeaderH - 16.0f);
        float totalH = contentBottomY_ - kHeaderH;
        float thumbH = std::max(28.0f, trackH * (viewH / totalH));
        float thumbY = trackTop + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        ComPtr<ID2D1SolidColorBrush> sbBr;
        rt_->CreateSolidColorBrush(pal.scrollThumb, &sbBr);
        rt_->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(W - 8.0f, thumbY, W - 4.0f, thumbY + thumbH), 2.0f, 2.0f),
            sbBr.Get());
    }

    HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        releaseRenderTarget();
        return;
    }

    BitBlt(targetDc, 0, 0, wPx, hPx, backDc_, 0, 0, SRCCOPY);
}

LRESULT CALLBACK MainWindow::editSubProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                         UINT_PTR, DWORD_PTR refData) {
    auto* self = reinterpret_cast<MainWindow*>(refData);
    if (msg == WM_KEYDOWN && wParam == VK_RETURN && self) {
        self->onSubmitQuery();
        return 0;
    }
    if (msg == WM_CHAR && wParam == '\r') {
        return 0;
    }
    if (msg == WM_KEYDOWN && wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
        if (self && self->hwnd_) InvalidateRect(self->hwnd_, nullptr, FALSE);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK MainWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT MainWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    {
        LRESULT chromeRes = 0;
        if (msg == WM_NCMOUSEMOVE && (hoveredCtrl_ != 0 || hoveredChipIdx_ >= 0)) {
            hoveredCtrl_ = 0;
            hoveredChipIdx_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        auto isTitleInteractive = [this](float xDip, float yDip) -> bool {
            return hoverPillRect_.contains(xDip, yDip) || settingsBtnRect_.contains(xDip, yDip);
        };
        if (chrome_.handleMessage(hwnd_, msg, wParam, lParam, dpiScale_, isTitleInteractive, chromeRes)) {
            return chromeRes;
        }
    }

    switch (msg) {
        case WM_CREATE:
            searchEdit_ = CreateWindowExW(
                0, L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                0, 0, 200, 24,
                hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_MAIN_SEARCH_EDIT)),
                hInst_, nullptr);
            if (searchEdit_) {
                std::wstring cue = trW(resolveUiLanguage(cfg_.uiLanguage), StrId::MainSearchCue);
                SendMessageW(searchEdit_, EM_SETCUEBANNER, TRUE,
                             reinterpret_cast<LPARAM>(cue.c_str()));
                SetWindowSubclass(searchEdit_, editSubProc, 1, reinterpret_cast<DWORD_PTR>(this));
            }
            tooltip_ = CreateWindowExW(
                WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                hwnd_, nullptr, hInst_, nullptr);
            if (tooltip_) {
                SendMessageW(tooltip_, TTM_SETDELAYTIME, TTDT_INITIAL, 350);
            }
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = static_cast<LONG>(std::round(560 * dpiScale_));
            mmi->ptMinTrackSize.y = static_cast<LONG>(std::round(420 * dpiScale_));
            return 0;
        }

        case WM_SIZE:
            updateSearchEditFontAndLayout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                SetWindowPos(hwnd_, nullptr,
                             suggested->left, suggested->top,
                             suggested->right - suggested->left, suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            updateSearchEditFontAndLayout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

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
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_ - delta * (48.0f / 120.0f)));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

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

            int nextCtrl = 0;
            int nextChip = -1;
            bool nextHist = false;

            if (!currentQuery_.empty() && clearBtnRect_.contains(x, y)) nextCtrl = 1;
            else if (translateBtnRect_.contains(x, y)) nextCtrl = 2;
            else if (hoverPillRect_.contains(x, y)) nextCtrl = 3;
            else if (settingsBtnRect_.contains(x, y)) nextCtrl = 4;
            else if (y > kHeaderH) {
                if (!previewBtnRect_.empty() && previewBtnRect_.contains(x, ys)) nextCtrl = 5;
                else if (!setupGuideBtnRect_.empty() && setupGuideBtnRect_.contains(x, ys)) nextCtrl = 10;
                else if (!wordSpeakerRect_.empty() && wordSpeakerRect_.contains(x, ys)) nextCtrl = 6;
                else if (!sentSpeakerRect_.empty() && sentSpeakerRect_.contains(x, ys)) nextCtrl = 7;
                else if (!copyAiBtnRect_.empty() && copyAiBtnRect_.contains(x, ys)) nextCtrl = 8;
                else if (!lemmaChipRect_.empty() && lemmaChipRect_.contains(x, ys)) nextCtrl = 9;
                else {
                    for (int i = 0; i < static_cast<int>(sampleChips_.size()); ++i) {
                        if (sampleChips_[i].rect.contains(x, ys)) { nextChip = i; nextHist = false; break; }
                    }
                    if (nextChip < 0) {
                        for (int i = 0; i < static_cast<int>(historyChips_.size()); ++i) {
                            if (historyChips_[i].rect.contains(x, ys)) { nextChip = i; nextHist = true; break; }
                        }
                    }
                }
            }

            if (chromeDirty || nextCtrl != hoveredCtrl_ || nextChip != hoveredChipIdx_ || nextHist != hoveredChipIsHist_) {
                hoveredCtrl_ = nextCtrl;
                hoveredChipIdx_ = nextChip;
                hoveredChipIsHist_ = nextHist;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            if (hoveredCtrl_ != 0 || hoveredChipIdx_ >= 0) {
                hoveredCtrl_ = 0;
                hoveredChipIdx_ = -1;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                bool hand = (hoveredCtrl_ != 0 || hoveredChipIdx_ >= 0);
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

            if (!currentQuery_.empty() && clearBtnRect_.contains(x, y)) {
                SetWindowTextW(searchEdit_, L"");
                SetFocus(searchEdit_);
            } else if (translateBtnRect_.contains(x, y)) {
                onSubmitQuery();
            } else if (hoverPillRect_.contains(x, y)) {
                if (cbs_.onToggleHoverEnabled) cbs_.onToggleHoverEnabled();
            } else if (settingsBtnRect_.contains(x, y)) {
                if (cbs_.onOpenSettings) cbs_.onOpenSettings();
            } else if (searchBoxRect_.contains(x, y) && searchEdit_) {
                SetFocus(searchEdit_);
            } else if (y > kHeaderH) {
                if (!previewBtnRect_.empty() && previewBtnRect_.contains(x, ys)) {
                    if (cbs_.onPreviewPopup) cbs_.onPreviewPopup();
                } else if (!setupGuideBtnRect_.empty() && setupGuideBtnRect_.contains(x, ys)) {
                    if (cbs_.onOpenOnboarding) cbs_.onOpenOnboarding();
                } else if (!wordSpeakerRect_.empty() && wordSpeakerRect_.contains(x, ys)) {
                    if (cbs_.onSpeak) {
                        std::string word = (dict_.found && !dict_.headword.empty()) ? dict_.headword : currentQuery_;
                        speaker_.clickWord(word, cbs_.onSpeak);
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                } else if (!sentSpeakerRect_.empty() && sentSpeakerRect_.contains(x, ys)) {
                    speaker_.clickSentence(
                        ai_.sentence.text,
                        [this](const std::string& text) -> uint64_t {
                            return cbs_.onSpeak ? cbs_.onSpeak(text) : 0;
                        },
                        [this]() {
                            if (cbs_.onStopSpeak) cbs_.onStopSpeak();
                        });
                    InvalidateRect(hwnd_, nullptr, FALSE);
                } else if (!lemmaChipRect_.empty() && lemmaChipRect_.contains(x, ys)) {
                    if (!dict_.lemma.empty()) setQueryAndTrigger(dict_.lemma, false);
                } else if (!copyAiBtnRect_.empty() && copyAiBtnRect_.contains(x, ys)) {
                    if (!ai_.translation.text.empty()) {
                        copyUtf8ToClipboard(hwnd_, ai_.translation.text);
                        copiedToast_ = true;
                        copiedToastEndTick_ = GetTickCount64() + 1000ULL;
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                } else {
                    for (const auto& c : sampleChips_) {
                        if (c.rect.contains(x, ys)) { setQueryAndTrigger(c.label, true); return 0; }
                    }
                    for (const auto& c : historyChips_) {
                        if (c.rect.contains(x, ys)) { setQueryAndTrigger(c.label, true); return 0; }
                    }
                }
            }
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            renderToDC(dc);
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_PRINTCLIENT: {
            renderToDC(reinterpret_cast<HDC>(wParam));
            return 0;
        }

        case WM_CLOSE:
            ShowWindow(hwnd_, SW_HIDE);
            releaseBackBuffer();
            return 0;

        case WM_DESTROY:
            if (searchEdit_) {
                RemoveWindowSubclass(searchEdit_, editSubProc, 1);
                searchEdit_ = nullptr;
            }
            tooltip_ = nullptr;
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
