#include "ui/onboarding_window.h"
#include "common/config.h"
#include "common/log.h"
#include "common/utf8.h"
#include "ui/settings/settings_presets.h"

#include <wincodec.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace hoverdict {

namespace {

constexpr wchar_t kOnbClassName[] = L"HoverDict_OnboardingWnd";
constexpr UINT WM_APP_ONB_DICT_PROGRESS = WM_APP + 141;
constexpr UINT WM_APP_ONB_MODEL_PROGRESS = WM_APP + 142;

constexpr float kTitleBarH = 42.0f;
constexpr float kStepperH = 54.0f;
constexpr float kFooterH = 62.0f;
constexpr float kPadX = 28.0f;

std::string toStoredDictPath(const std::string& absPathUtf8) {
    std::error_code ec;
    fs::path base(utf8ToWide(getExeDirUtf8()));
    fs::path p(utf8ToWide(absPathUtf8));
    fs::path rel = fs::relative(p, base, ec);
    if (!ec && !rel.empty()) {
        std::string s = wideToUtf8(rel.wstring());
        if (s.rfind("..", 0) != 0) {
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        }
    }
    std::string s = absPathUtf8;
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

std::wstring shortcutLabelForConfig(const AppConfig& cfg) {
    return utf8ToWide(formatShortcut(cfg.shortcutVks));
}

} // namespace

OnboardingWindow::OnboardingWindow() = default;
OnboardingWindow::~OnboardingWindow() { close(); }

bool OnboardingWindow::show(HINSTANCE hInst,
                            const AppConfig& currentCfg,
                            DictDownloader* dictDownloader,
                            ModelManager* modelManager,
                            CompleteCallback onComplete) {
    if (hwnd_ && IsWindow(hwnd_)) {
        ShowWindow(hwnd_, SW_RESTORE);
        SetForegroundWindow(hwnd_);
        return true;
    }

    hInst_ = hInst;
    workingCfg_ = currentCfg;
    if (workingCfg_.sourceLanguages.empty()) {
        workingCfg_.sourceLanguages = defaultSourceLanguagesForUiLang(detectSystemUiLanguage());
    }
    if (workingCfg_.targetLanguage.empty()) {
        workingCfg_.targetLanguage = defaultTargetLanguageForUiLang(detectSystemUiLanguage());
    }
    uiLang_ = resolveUiLanguage(workingCfg_.uiLanguage);
    dark_ = ui::resolveDarkTheme(workingCfg_.theme);
    dictDownloader_ = dictDownloader;
    modelManager_ = modelManager;
    onComplete_ = std::move(onComplete);
    completedFired_ = false;
    openSettingsAfter_ = false;
    step_ = 0;
    scrollY_ = 0.0f;
    targetDropOpen_ = false;
    statusNotice_.clear();

    refreshInstalledModels();
    if (dictDownloader_) dictDlSnap_ = dictDownloader_->downloadState();
    if (modelManager_) modelDlSnap_ = modelManager_->downloadState();

    if (!surf_.init(uiLang_)) {
        logErr("OnboardingWindow: failed to init D2DSurface");
        return false;
    }
    surf_.setUiLanguage(uiLang_);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kOnbClassName;
    RegisterClassExW(&wc);

    POINT pt{};
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    UINT dpi = 96;
    if (HMODULE hUser = GetModuleHandleW(L"user32.dll")) {
        using GetDpiForSystemFn = UINT(WINAPI*)();
        if (auto fn = reinterpret_cast<GetDpiForSystemFn>(GetProcAddress(hUser, "GetDpiForSystem"))) {
            dpi = fn();
        }
    }
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi) / 96.0f);

    int cwPx = static_cast<int>(std::round(700.0f * dpiScale_));
    int chPx = static_cast<int>(std::round(580.0f * dpiScale_));
    SIZE outer = ui::CustomWindowChrome::outerSizeForClient(cwPx, chPx, dpi);
    int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - outer.cx) / 2;
    int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - outer.cy) / 2;

    std::wstring title = trW(uiLang_, StrId::OnbWindowTitle);
    hwnd_ = CreateWindowExW(
        0,
        kOnbClassName,
        title.c_str(),
        WS_OVERLAPPEDWINDOW & ~(WS_MAXIMIZEBOX | WS_THICKFRAME),
        x, y, outer.cx, outer.cy,
        nullptr, nullptr, hInst_, this);

    if (!hwnd_) return false;

    rebindDictDownloaderObserver();
    if (modelManager_) {
        HWND target = hwnd_;
        modelManager_->setProgressObserver([target](const DownloadStateSnapshot&) {
            if (IsWindow(target)) PostMessageW(target, WM_APP_ONB_MODEL_PROGRESS, 0, 0);
        });
    }

    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    UpdateWindow(hwnd_);
    return true;
}

void OnboardingWindow::close() {
    if (dictDlg_) { dictDlg_->close(); dictDlg_.reset(); }
    if (dictDownloader_) dictDownloader_->setProgressObserver(nullptr);
    if (modelManager_) modelManager_->setProgressObserver(nullptr);
    if (hwnd_ && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
    surf_.release();
}

void OnboardingWindow::rebindDictDownloaderObserver() {
    if (!dictDownloader_ || !hwnd_) return;
    HWND target = hwnd_;
    dictDownloader_->setProgressObserver([target](const DictDownloadSnapshot&) {
        if (IsWindow(target)) PostMessageW(target, WM_APP_ONB_DICT_PROGRESS, 0, 0);
    });
}

void OnboardingWindow::openDictCatalogDialog() {
    if (!hwnd_ || !dictDownloader_) return;
    if (dictDlg_ && dictDlg_->isOpen()) { SetForegroundWindow(dictDlg_->hwnd()); return; }

    std::string initSrc = workingCfg_.sourceLanguages.empty() ? "en" : normalizeSourceLanguageCode(workingCfg_.sourceLanguages[0]);
    std::string initTgt = targetLanguageNameToShortCode(workingCfg_.targetLanguage);

    dictDlg_ = std::make_unique<DictCatalogDialog>();
    dictDlg_->show(
        hInst_, hwnd_, dark_, uiLang_, dictDownloader_, workingCfg_.dictionaries, initSrc, initTgt,
        [this](const std::string& storedPath) {
            if (!storedPath.empty()) {
                addDictPathUnique(storedPath);
                statusNotice_ = L"\x2713 " + utf8ToWide(storedPath);
            }
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        },
        [this]() {
            rebindDictDownloaderObserver();
            if (dictDownloader_) dictDlSnap_ = dictDownloader_->downloadState();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        });
}

void OnboardingWindow::setStep(int step) {
    step_ = std::max(0, std::min(3, step));
    scrollY_ = 0.0f;
    targetDropOpen_ = false;
    if (hwnd_ && IsWindow(hwnd_)) {
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
    }
}

void OnboardingWindow::refreshInstalledModels() {
    installedModels_.clear();
    if (modelManager_) {
        installedModels_ = modelManager_->scanInstalledModels();
    }
}

bool OnboardingWindow::isSourceLangSelected(const std::string& code) const {
    for (const auto& c : workingCfg_.sourceLanguages) {
        if (normalizeSourceLanguageCode(c) == code) return true;
    }
    return false;
}

void OnboardingWindow::toggleSourceLang(const std::string& code) {
    auto it = std::find_if(workingCfg_.sourceLanguages.begin(), workingCfg_.sourceLanguages.end(),
                           [&](const std::string& s) { return normalizeSourceLanguageCode(s) == code; });
    if (it != workingCfg_.sourceLanguages.end()) {
        if (workingCfg_.sourceLanguages.size() > 1) {
            workingCfg_.sourceLanguages.erase(it);
        }
    } else {
        workingCfg_.sourceLanguages.push_back(code);
    }
}

void OnboardingWindow::addDictPathUnique(const std::string& storedPath) {
    if (storedPath.empty()) return;
    std::string norm = storedPath;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    for (const auto& d : workingCfg_.dictionaries) {
        std::string dn = d;
        std::replace(dn.begin(), dn.end(), '\\', '/');
        if (toLowerAscii(dn) == toLowerAscii(norm)) return;
    }
    workingCfg_.dictionaries.push_back(norm);
}

bool OnboardingWindow::isDictConfiguredOrInstalled(const OfficialDictSpec& spec) const {
    if (dictDownloader_ && !dictDownloader_->findInstalledPath(spec).empty()) return true;
    std::string hintLow = toLowerAscii(spec.installedHintRelPath);
    for (const auto& d : workingCfg_.dictionaries) {
        std::string dn = toLowerAscii(d);
        std::replace(dn.begin(), dn.end(), '\\', '/');
        if (dn.find(hintLow) != std::string::npos) return true;
    }
    return false;
}

bool OnboardingWindow::isModelInstalled(const std::string& modelId) const {
    for (const auto& m : installedModels_) {
        if (m.id == modelId) return true;
    }
    return false;
}

void OnboardingWindow::finishWizard(bool openSettingsAfter) {
    if (completedFired_) return;
    completedFired_ = true;
    openSettingsAfter_ = openSettingsAfter;
    workingCfg_.onboardingCompleted = true;

    // Auto-select first installed VLM if user downloaded one during Step 3 and BuiltinLocal has no model selected yet
    if (modelManager_ && workingCfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal) {
        refreshInstalledModels();
        std::string matched = modelManager_->matchActiveVisionId(workingCfg_, installedModels_);
        if (matched.empty()) {
            for (const auto& m : installedModels_) {
                if (m.hasVision()) {
                    ModelManager::applyLocalModelSelection(workingCfg_, &m, nullptr);
                    break;
                }
            }
        }
    }

    // Ensure any already-present recommended dictionary on disk is registered if user's list is empty
    if (dictDownloader_) {
        for (const auto& spec : getOfficialDictCatalog()) {
            std::string p = dictDownloader_->findInstalledPath(spec);
            if (!p.empty()) addDictPathUnique(p);
        }
    }

    auto cb = std::move(onComplete_);
    AppConfig finalCfg = workingCfg_;
    close();
    if (cb) cb(finalCfg, openSettingsAfter_);
}

void OnboardingWindow::updateScrollBounds() {
    float viewH = std::max(100.0f, clientH_ - (kTitleBarH + kStepperH) - kFooterH);
    maxScrollY_ = std::max(0.0f, docHeight_ - viewH);
    scrollY_ = std::max(0.0f, std::min(scrollY_, maxScrollY_));
}

bool OnboardingWindow::saveSnapshotPng(const std::wstring& path) {
    if (!hwnd_ || !IsWindow(hwnd_)) return false;
    render();
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return false;

    HDC wndDc = GetDC(hwnd_);
    HDC memDc = CreateCompatibleDC(wndDc);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(memDc, bmp);
    BitBlt(memDc, 0, 0, w, h, wndDc, 0, 0, SRCCOPY);
    ReleaseDC(hwnd_, wndDc);

    bool ok = false;
    if (bits) {
        std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
        std::memcpy(bgra.data(), bits, bgra.size());
        for (size_t i = 3; i < bgra.size(); i += 4) bgra[i] = 255;

        ComPtr<IWICImagingFactory> wic;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
            ComPtr<IWICStream> stream;
            ComPtr<IWICBitmapEncoder> enc;
            ComPtr<IWICBitmapFrameEncode> frame;
            if (SUCCEEDED(wic->CreateStream(&stream)) &&
                SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
                SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
                SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) &&
                SUCCEEDED(frame->Initialize(nullptr)) &&
                SUCCEEDED(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h)))) {
                WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
                if (SUCCEEDED(frame->SetPixelFormat(&pf)) &&
                    SUCCEEDED(frame->WritePixels(static_cast<UINT>(h), static_cast<UINT>(w * 4),
                                                 static_cast<UINT>(bgra.size()), bgra.data())) &&
                    SUCCEEDED(frame->Commit()) &&
                    SUCCEEDED(enc->Commit())) {
                    ok = true;
                }
            }
        }
    }
    SelectObject(memDc, old);
    DeleteObject(bmp);
    DeleteDC(memDc);
    return ok;
}

void OnboardingWindow::render(HDC targetDc) {
    if (!hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left;
    int hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0) return;

    clientW_ = static_cast<float>(wPx) / dpiScale_;
    clientH_ = static_cast<float>(hPx) / dpiScale_;
    chrome_.updateLayout(clientW_);

    if (!surf_.beginDraw(wPx, hPx, dpiScale_)) return;

    ID2D1RenderTarget* rt = surf_.rt();
    const ui::UiPalette pal = ui::getPalette(dark_);
    ui::UiBrushes br;
    br.init(rt, pal, dark_);
    ui::UiPainter p{ rt, surf_.dwrite(), pal, surf_.formats(), br, dark_ };

    hits_.clear();
    auto isHov = [&](HitKind k, int idx = -1, const std::string& id = "") {
        return hoverKind_ == k && hoverIndex_ == idx && hoverId_ == id;
    };

    rt->Clear(pal.canvasBg);

    // ---- 1) CUSTOM TITLE BAR ----
    {
        float brandX = 18.0f;
        float brandY = kTitleBarH * 0.5f;
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(brandX, brandY - 9.0f, brandX + 18.0f, brandY + 9.0f), 5.0f, 5.0f),
            br.accent.Get());
        p.drawCentered(L"H", ui::text::badge(), { brandX, brandY - 9.0f, brandX + 18.0f, brandY + 9.0f }, br.onAccent.Get());
        p.drawVCentered(trW(uiLang_, StrId::OnbWelcomeTitle), ui::text::cardTitle(),
                        { brandX + 26.0f, 0.0f, clientW_ - chrome_.captionButtonsTotalWidth() - 12.0f, kTitleBarH },
                        br.primary.Get());
        chrome_.renderCaptionButtons(hwnd_, rt, pal, dark_, dpiScale_);
        rt->DrawLine(D2D1::Point2F(0.0f, kTitleBarH), D2D1::Point2F(clientW_, kTitleBarH), br.div.Get(), 1.0f);
    }

    // ---- 2) STEPPER BAR (4 STEPS) ----
    const float stepperTop = kTitleBarH;
    {
        rt->FillRectangle(D2D1::RectF(0.0f, stepperTop, clientW_, stepperTop + kStepperH), br.sidebar.Get());
        const StrId stepNames[4] = {
            StrId::OnbStep1Name, StrId::OnbStep2Name, StrId::OnbStep3Name, StrId::OnbStep4Name
        };
        const float usableW = clientW_ - kPadX * 2.0f;
        const float colW = usableW / 4.0f;
        for (int i = 0; i < 4; ++i) {
            RectF cell{ kPadX + colW * i, stepperTop + 9.0f, kPadX + colW * (i + 1) - 8.0f, stepperTop + kStepperH - 9.0f };
            bool active = (i == step_);
            bool done = (i < step_);
            bool hov = isHov(HitKind::StepPill, i);
            hits_.push_back({ cell, HitKind::StepPill, i, "", true });

            if (active || hov) {
                rt->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(cell.left, cell.top, cell.right, cell.bottom), 8.0f, 8.0f),
                    active ? br.accentSoft.Get() : br.ctrlHover.Get());
                if (active) {
                    rt->DrawRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(cell.left, cell.top, cell.right, cell.bottom), 8.0f, 8.0f),
                        br.accentBd.Get(), 1.0f);
                }
            }

            float cy = (cell.top + cell.bottom) * 0.5f;
            float cx = cell.left + 16.0f;
            ID2D1Brush* dotBg = active ? br.accent.Get() : (done ? br.success.Get() : br.ctrl.Get());
            ID2D1Brush* dotFg = (active || done) ? br.onAccent.Get() : br.muted.Get();
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.5f, 9.5f), dotBg);
            std::wstring numStr = done ? L"\x2713" : std::to_wstring(i + 1);
            p.drawCentered(numStr, ui::text::badge(), { cx - 9.5f, cy - 9.5f, cx + 9.5f, cy + 9.5f }, dotFg);

            std::wstring stepLbl = trW(uiLang_, stepNames[i]);
            if (stepLbl.size() >= 3 && stepLbl[0] >= L'1' && stepLbl[0] <= L'9' &&
                stepLbl[1] == L'.' && stepLbl[2] == L' ') {
                stepLbl.erase(0, 3);
            }
            p.drawVCentered(stepLbl,
                            ui::text::kNavItem(active),
                            { cx + 15.0f, cell.top, cell.right - 6.0f, cell.bottom },
                            active ? br.accentTxt.Get() : (done ? br.primary.Get() : br.muted.Get()));
        }
        rt->DrawLine(D2D1::Point2F(0.0f, stepperTop + kStepperH), D2D1::Point2F(clientW_, stepperTop + kStepperH), br.div.Get(), 1.0f);
    }

    // ---- 3) SCROLLABLE CONTENT BODY ----
    const float bodyTop = stepperTop + kStepperH;
    const float bodyBottom = clientH_ - kFooterH;
    const float contentW = clientW_ - kPadX * 2.0f;

    rt->PushAxisAlignedClip(D2D1::RectF(0.0f, bodyTop, clientW_, bodyBottom), D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, bodyTop - scrollY_));

    float y = 20.0f;
    if (step_ == 0) {
        // ---- STEP 1: LANGUAGES (NO UI LANGUAGE PICKER HERE!) ----
        p.drawText(trW(uiLang_, StrId::OnbStep1Title), ui::text::title(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 32.0f), br.primary.Get());
        y += 28.0f;
        p.drawText(trW(uiLang_, StrId::OnbStep1Sub), ui::text::captionWrap(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 38.0f), br.sec.Get());
        y += 40.0f;

        // Card 1: Source languages multi-select chips
        const auto& sources = sourceLanguagePresets();
        const int cols = 4;
        const float chipGapX = 10.0f;
        const float chipGapY = 10.0f;
        const float innerPad = 16.0f;
        const float chipW = (contentW - innerPad * 2.0f - chipGapX * (cols - 1)) / cols;
        const float chipH = 34.0f;
        const int rows = static_cast<int>((sources.size() + cols - 1) / cols);
        const float card1H = 44.0f + rows * chipH + (rows - 1) * chipGapY + 46.0f;

        RectF card1{ kPadX, y, kPadX + contentW, y + card1H };
        p.drawCard(card1);
        p.drawText(trW(uiLang_, StrId::OnbStep1SourceLbl), ui::text::body(true),
                   D2D1::RectF(card1.left + innerPad, card1.top + 14.0f, card1.right - innerPad, card1.top + 36.0f),
                   br.primary.Get());

        float cy = card1.top + 42.0f;
        for (int i = 0; i < static_cast<int>(sources.size()); ++i) {
            int r = i / cols;
            int c = i % cols;
            float cx = card1.left + innerPad + c * (chipW + chipGapX);
            float ry = cy + r * (chipH + chipGapY);
            RectF cr{ cx, ry, cx + chipW, ry + chipH };
            bool sel = isSourceLangSelected(sources[i].code);
            bool hov = isHov(HitKind::SourceLangChip, i, sources[i].code);
            hits_.push_back({ cr, HitKind::SourceLangChip, i, sources[i].code, false });

            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(cr.left, cr.top, cr.right, cr.bottom), 8.0f, 8.0f);
            rt->FillRoundedRectangle(rr, sel ? br.accentSoft.Get() : (hov ? br.ctrlHover.Get() : br.ctrl.Get()));
            rt->DrawRoundedRectangle(rr, sel ? br.accentBd.Get() : br.border.Get(), sel ? 1.2f : 1.0f);

            std::wstring lbl = sel ? (std::wstring(L"\x2713 ") + sources[i].nativeLabel) : sources[i].nativeLabel;
            p.drawCentered(lbl, ui::text::kListItem(sel), cr,
                           sel ? br.accentTxt.Get() : br.primary.Get());
        }

        float hintY = cy + rows * chipH + (rows - 1) * chipGapY + 10.0f;
        p.drawText(trW(uiLang_, StrId::OnbStep1SourceHint), ui::text::captionWrap(),
                   D2D1::RectF(card1.left + innerPad, hintY, card1.right - innerPad, card1.bottom - 6.0f),
                   br.muted.Get());
        y += card1H + 14.0f;

        // Card 2: Translate To single-select picker
        RectF card2{ kPadX, y, kPadX + contentW, y + 106.0f };
        p.drawCard(card2);
        std::wstring curTargetLabel = utf8ToWide(workingCfg_.targetLanguage);
        for (const auto& tp : targetLanguagePresets()) {
            if (toLowerAscii(tp.value) == toLowerAscii(workingCfg_.targetLanguage)) {
                curTargetLabel = tp.label;
                break;
            }
        }
        RectF pickerR{ card2.left + innerPad, card2.top + 34.0f, card2.right - innerPad, card2.top + 72.0f };
        std::wstring targetLbl = trW(uiLang_, StrId::OnbStep1TargetLbl);
        p.drawPickerBox(pickerR, targetLbl.c_str(), curTargetLabel, L"", targetDropOpen_,
                        isHov(HitKind::TargetLangPicker));
        hits_.push_back({ pickerR, HitKind::TargetLangPicker, -1, "", false });

        // Compute dropdown anchor in viewport coordinates
        float dropW = pickerR.width();
        float dropH = 220.0f;
        float anchorBotWin = bodyTop + pickerR.bottom - scrollY_;
        float anchorTopWin = bodyTop + pickerR.top - scrollY_;
        float dropTop = anchorBotWin + 4.0f;
        if (dropTop + dropH > bodyBottom - 4.0f && anchorTopWin - 4.0f - dropH > bodyTop) {
            dropTop = anchorTopWin - 4.0f - dropH;
        }
        targetDropRect_ = { pickerR.left, dropTop, pickerR.left + dropW, dropTop + dropH };

        p.drawText(trW(uiLang_, StrId::OnbStep1TargetHint), ui::text::caption(),
                   D2D1::RectF(card2.left + innerPad, card2.top + 80.0f, card2.right - innerPad, card2.bottom - 8.0f),
                   br.muted.Get());
        y += 120.0f;

    } else if (step_ == 1) {
        // ---- STEP 2: OFFLINE DICTIONARY ----
        p.drawText(trW(uiLang_, StrId::OnbStep2Title), ui::text::title(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 32.0f), br.primary.Get());
        y += 28.0f;
        p.drawText(trW(uiLang_, StrId::OnbStep2Sub), ui::text::captionWrap(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 38.0f), br.sec.Get());
        y += 42.0f;

        // Active download progress banner (if downloading)
        if (dictDlSnap_.active || (!dictDlSnap_.stageText.empty() && dictDlSnap_.finished)) {
            RectF banner{ kPadX, y, kPadX + contentW, y + (dictDlSnap_.active ? 68.0f : 42.0f) };
            p.drawCard(banner, dictDlSnap_.active);
            std::wstring st = utf8ToWide(dictDlSnap_.stageText);
            if (dictDlSnap_.active && dictDlSnap_.totalBytes > 0) {
                int pct = static_cast<int>(std::min<uint64_t>(100, (dictDlSnap_.downloadedBytes * 100ULL) / dictDlSnap_.totalBytes));
                st += L"  " + std::to_wstring(pct) + L"%  (" + ui::formatSpeed(dictDlSnap_.bytesPerSec) + L")";
            }
            p.drawVCentered(st, ui::text::body(true),
                            { banner.left + 14.0f, banner.top + 8.0f, banner.right - 96.0f, banner.top + 32.0f },
                            dictDlSnap_.ok ? br.success.Get() : (dictDlSnap_.active ? br.accentTxt.Get() : br.danger.Get()));
            if (dictDlSnap_.active) {
                float frac = (dictDlSnap_.totalBytes > 0)
                    ? static_cast<float>(dictDlSnap_.downloadedBytes) / static_cast<float>(dictDlSnap_.totalBytes)
                    : 0.15f;
                p.drawProgressBar({ banner.left + 14.0f, banner.top + 42.0f, banner.right - 14.0f, banner.top + 52.0f }, frac);
                RectF cancelR{ banner.right - 84.0f, banner.top + 10.0f, banner.right - 14.0f, banner.top + 34.0f };
                p.drawSecondaryBtn(cancelR, trW(uiLang_, StrId::Cancel), isHov(HitKind::DictCancelBtn), true, true);
                hits_.push_back({ cancelR, HitKind::DictCancelBtn, -1, "", false });
            }
            y += banner.height() + 12.0f;
        }

        // Primary action row: Browse All Dictionaries (Source -> Target popup) + Import Local
        {
            float browseW = 290.0f;
            float importW = 174.0f;
            RectF browseR{ kPadX, y, kPadX + browseW, y + 32.0f };
            RectF importR{ kPadX + contentW - importW, y, kPadX + contentW, y + 32.0f };
            p.drawPrimaryBtn(browseR, trW(uiLang_, StrId::OnbStep2BrowseAllBtn), isHov(HitKind::DictBrowseAllBtn), dictDownloader_ != nullptr);
            if (dictDownloader_) {
                hits_.push_back({ browseR, HitKind::DictBrowseAllBtn, -1, "", false });
            }
            p.drawSecondaryBtn(importR, trW(uiLang_, StrId::OnbStep2ImportBtn), isHov(HitKind::DictImportBtn), true, false, false);
            hits_.push_back({ importR, HitKind::DictImportBtn, -1, "", false });
            y += 44.0f;
        }

        // Top 3 quick recommended picks for the user's Step 1 language selection
        p.drawVCentered(trW(uiLang_, StrId::OnbStep2RecommendedTitle), ui::text::section(),
                        { kPadX, y, kPadX + contentW, y + 22.0f }, br.sec.Get());
        y += 28.0f;

        auto recIds = recommendedDictIdsForConfig(workingCfg_.sourceLanguages, workingCfg_.targetLanguage);
        size_t maxQuick = std::min<size_t>(3, recIds.size());
        for (size_t i = 0; i < maxQuick; ++i) {
            const OfficialDictSpec* spec = findOfficialDictById(recIds[i]);
            if (!spec) continue;
            bool installed = isDictConfiguredOrInstalled(*spec);
            bool busy = dictDlSnap_.active;
            bool thisBusy = busy && dictDlSnap_.dictId == spec->id;

            RectF card{ kPadX, y, kPadX + contentW, y + 74.0f };
            p.drawCard(card, i == 0 && !installed);

            float lx = card.left + 16.0f;
            std::wstring nameW = utf8ToWide(spec->displayName);
            p.drawText(nameW, ui::text::body(true),
                       D2D1::RectF(lx, card.top + 12.0f, card.right - 132.0f, card.top + 32.0f), br.primary.Get());

            float badgeX = lx + p.measureTextW(nameW, ui::text::body(true), 340.0f) + 10.0f;
            std::wstring meta = localizedDictWordsLabel(uiLang_, spec->approxHeadwords, spec->approxEntriesLabel) +
                                L" \x00B7 " + utf8ToWide(formatBytesHuman(spec->approxDownloadBytes));
            if (badgeX + 120.0f < card.right - 120.0f) {
                p.drawPill(badgeX, card.top + 11.0f, meta, br.ctrl.Get(), br.border.Get(), br.muted.Get());
            }

            p.drawText(localizedDictSummary(uiLang_, spec->id, spec->approxHeadwords, spec->summary), ui::text::captionWrap(),
                       D2D1::RectF(lx, card.top + 35.0f, card.right - 132.0f, card.bottom - 6.0f), br.muted.Get());

            RectF btnR{ card.right - 116.0f, card.top + 22.0f, card.right - 14.0f, card.top + 52.0f };
            if (installed) {
                p.drawPill(btnR.left + 12.0f, card.top + 26.0f,
                           std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Installed),
                           br.successSoft.Get(), br.success.Get(), br.success.Get());
            } else {
                std::wstring btnTxt = thisBusy ? trW(uiLang_, StrId::Downloading) : trW(uiLang_, StrId::Download);
                bool hov = isHov(HitKind::DictDownloadBtn, static_cast<int>(i), spec->id);
                if (i == 0) {
                    p.drawPrimaryBtn(btnR, btnTxt, hov, !busy);
                } else {
                    p.drawSecondaryBtn(btnR, btnTxt, hov, !busy, false, true);
                }
                if (!busy) {
                    hits_.push_back({ btnR, HitKind::DictDownloadBtn, static_cast<int>(i), spec->id, false });
                }
            }
            y += 84.0f;
        }

        if (workingCfg_.dictionaries.empty()) {
            p.drawText(trW(uiLang_, StrId::OnbStep2NoDictTip), ui::text::captionWrap(),
                       D2D1::RectF(kPadX, y + 4.0f, kPadX + contentW, y + 40.0f), br.muted.Get());
            y += 42.0f;
        }

    } else if (step_ == 2) {
        // ---- STEP 3: AI MODEL ----
        p.drawText(trW(uiLang_, StrId::OnbStep3Title), ui::text::title(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 32.0f), br.primary.Get());
        y += 28.0f;
        p.drawText(trW(uiLang_, StrId::OnbStep3Sub), ui::text::captionWrap(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 40.0f), br.sec.Get());
        y += 44.0f;

        // Active model download banner
        if (modelDlSnap_.active || (!modelDlSnap_.stageText.empty() && modelDlSnap_.finished)) {
            RectF banner{ kPadX, y, kPadX + contentW, y + (modelDlSnap_.active ? 68.0f : 42.0f) };
            p.drawCard(banner, modelDlSnap_.active);
            std::wstring st = utf8ToWide(modelDlSnap_.stageText);
            if (modelDlSnap_.active && modelDlSnap_.totalBytes > 0) {
                int pct = static_cast<int>(std::min<uint64_t>(100, (modelDlSnap_.downloadedBytes * 100ULL) / modelDlSnap_.totalBytes));
                st += L"  " + std::to_wstring(pct) + L"%  (" + ui::formatSpeed(modelDlSnap_.bytesPerSec) + L")";
            }
            p.drawVCentered(st, ui::text::body(true),
                            { banner.left + 14.0f, banner.top + 8.0f, banner.right - 96.0f, banner.top + 32.0f },
                            modelDlSnap_.ok ? br.success.Get() : (modelDlSnap_.active ? br.accentTxt.Get() : br.danger.Get()));
            if (modelDlSnap_.active) {
                float frac = (modelDlSnap_.totalBytes > 0)
                    ? static_cast<float>(modelDlSnap_.downloadedBytes) / static_cast<float>(modelDlSnap_.totalBytes)
                    : 0.08f;
                p.drawProgressBar({ banner.left + 14.0f, banner.top + 42.0f, banner.right - 14.0f, banner.top + 52.0f }, frac);
                RectF cancelR{ banner.right - 84.0f, banner.top + 10.0f, banner.right - 14.0f, banner.top + 34.0f };
                p.drawSecondaryBtn(cancelR, trW(uiLang_, StrId::Cancel), isHov(HitKind::ModelCancelBtn), true, true);
                hits_.push_back({ cancelR, HitKind::ModelCancelBtn, -1, "", false });
            }
            y += banner.height() + 12.0f;
        }

        // Show already-installed local VLM models if any
        if (!installedModels_.empty()) {
            p.drawText(trW(uiLang_, StrId::OnbStep3InstalledTitle), ui::text::section(),
                       D2D1::RectF(kPadX, y, kPadX + contentW, y + 22.0f), br.success.Get());
            y += 24.0f;
            for (const auto& m : installedModels_) {
                if (!m.hasVision()) continue;
                RectF card{ kPadX, y, kPadX + contentW, y + 48.0f };
                p.drawCard(card, true);
                p.drawVCentered(utf8ToWide(m.displayName + "  (" + formatBytesHuman(m.totalBytes) + ")"),
                                ui::text::body(true),
                                { card.left + 16.0f, card.top, card.right - 120.0f, card.bottom }, br.primary.Get());
                p.drawPill(card.right - 106.0f, card.top + 14.0f,
                           std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Installed),
                           br.successSoft.Get(), br.success.Get(), br.success.Get());
                y += 56.0f;
            }
            y += 4.0f;
        }

        // Recommended built-in Vision LLMs
        p.drawText(trW(uiLang_, StrId::OnbStep3RecommendedTitle), ui::text::section(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 22.0f), br.sec.Get());
        y += 26.0f;

        int shown = 0;
        const auto& catalog = getOfficialModelCatalog();
        for (size_t i = 0; i < catalog.size() && shown < 3; ++i) {
            const auto& spec = catalog[i];
            if (spec.role != ModelRole::VisionAndTranslate) continue;
            bool installed = isModelInstalled(spec.id);
            bool busy = modelDlSnap_.active;
            bool thisBusy = busy && modelDlSnap_.modelId == spec.id;

            RectF card{ kPadX, y, kPadX + contentW, y + 78.0f };
            p.drawCard(card, shown == 0 && !installed);

            float lx = card.left + 16.0f;
            std::wstring nameW = utf8ToWide(spec.displayName);
            p.drawText(nameW, ui::text::body(true),
                       D2D1::RectF(lx, card.top + 12.0f, card.right - 132.0f, card.top + 32.0f), br.primary.Get());

            float bx = lx + p.measureTextW(nameW, ui::text::body(true), 280.0f) + 10.0f;
            std::wstring meta = utf8ToWide(formatBytesHuman(spec.approxStorageBytes) + " · " + spec.hardwareHint);
            if (bx + 120.0f < card.right - 124.0f) {
                p.drawPill(bx, card.top + 11.0f, meta, br.ctrl.Get(), br.border.Get(), br.muted.Get());
            }

            p.drawText(localizedModelSummary(uiLang_, spec.id, spec.summary), ui::text::captionWrap(),
                       D2D1::RectF(lx, card.top + 35.0f, card.right - 132.0f, card.bottom - 6.0f), br.muted.Get());

            RectF btnR{ card.right - 116.0f, card.top + 23.0f, card.right - 14.0f, card.top + 53.0f };
            if (installed) {
                p.drawPill(btnR.left + 12.0f, card.top + 28.0f,
                           std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Installed),
                           br.successSoft.Get(), br.success.Get(), br.success.Get());
            } else {
                std::wstring btnTxt = thisBusy ? trW(uiLang_, StrId::Downloading) : trW(uiLang_, StrId::Download);
                bool hov = isHov(HitKind::ModelDownloadBtn, static_cast<int>(i), spec.id);
                if (shown == 0) {
                    p.drawPrimaryBtn(btnR, btnTxt, hov, !busy);
                } else {
                    p.drawSecondaryBtn(btnR, btnTxt, hov, !busy, false, true);
                }
                if (!busy) {
                    hits_.push_back({ btnR, HitKind::ModelDownloadBtn, static_cast<int>(i), spec.id, false });
                }
            }
            y += 88.0f;
            ++shown;
        }

        // Alternative AI setup options (Cloud API / Ollama or Offline Only)
        y += 4.0f;
        p.drawText(trW(uiLang_, StrId::OnbStep3AltTitle), ui::text::caption(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 20.0f), br.muted.Get());
        y += 22.0f;
        float altW = (contentW - 12.0f) * 0.5f;
        RectF altCloud{ kPadX, y, kPadX + altW, y + 34.0f };
        RectF altOffline{ kPadX + altW + 12.0f, y, kPadX + contentW, y + 34.0f };
        p.drawSecondaryBtn(altCloud, trW(uiLang_, StrId::OnbStep3UseCloudOrOllama),
                           isHov(HitKind::ModelAltCloudBtn), true, false, openSettingsAfter_);
        p.drawSecondaryBtn(altOffline, trW(uiLang_, StrId::OnbStep3UseOfflineOnly),
                           isHov(HitKind::ModelAltOfflineBtn), true, false,
                           workingCfg_.ai.effectiveProvider() == AiProvider::Off);
        hits_.push_back({ altCloud, HitKind::ModelAltCloudBtn, -1, "", false });
        hits_.push_back({ altOffline, HitKind::ModelAltOfflineBtn, -1, "", false });
        y += 48.0f;

    } else {
        // ---- STEP 4: QUICK TUTORIAL & READY ----
        p.drawText(trW(uiLang_, StrId::OnbStep4Title), ui::text::title(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 32.0f), br.primary.Get());
        y += 28.0f;
        p.drawText(trW(uiLang_, StrId::OnbStep4Sub), ui::text::subtitle(),
                   D2D1::RectF(kPadX, y, kPadX + contentW, y + 28.0f), br.sec.Get());
        y += 36.0f;

        struct TipCard { std::wstring title; std::wstring body; };
        std::vector<TipCard> tips = {
            {
                trW(uiLang_, StrId::OnbTip1Title),
                trFmtW(uiLang_, StrId::OnbTip1BodyFmt,
                       shortcutLabelForConfig(workingCfg_),
                       std::to_wstring(workingCfg_.holdMs))
            },
            {
                trW(uiLang_, StrId::OnbTip2Title),
                trW(uiLang_, StrId::OnbTip2Body)
            },
            {
                trW(uiLang_, StrId::OnbTip3Title),
                trW(uiLang_, StrId::OnbTip3Body)
            }
        };

        for (size_t i = 0; i < tips.size(); ++i) {
            RectF card{ kPadX, y, kPadX + contentW, y + 76.0f };
            p.drawCard(card, i == 0);
            float cx = card.left + 26.0f;
            float cy = (card.top + card.bottom) * 0.5f;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13.0f, 13.0f), br.accentSoft.Get());
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13.0f, 13.0f), br.accentBd.Get(), 1.0f);
            p.drawCentered(std::to_wstring(i + 1), ui::text::body(true),
                           { cx - 13.0f, cy - 13.0f, cx + 13.0f, cy + 13.0f }, br.accentTxt.Get());

            p.drawText(tips[i].title, ui::text::body(true),
                       D2D1::RectF(card.left + 52.0f, card.top + 12.0f, card.right - 16.0f, card.top + 32.0f),
                       br.primary.Get());
            p.drawText(tips[i].body, ui::text::captionWrap(),
                       D2D1::RectF(card.left + 52.0f, card.top + 34.0f, card.right - 16.0f, card.bottom - 6.0f),
                       br.sec.Get());
            y += 86.0f;
        }

        // Compact configuration summary strip
        RectF sumCard{ kPadX, y + 4.0f, kPadX + contentW, y + 54.0f };
        p.drawCard(sumCard);
        std::wstring summary =
            formatSourceLanguagesSummary(workingCfg_.sourceLanguages) + L"  \x2192  " +
            utf8ToWide(workingCfg_.targetLanguage) + L"   \x00B7   " +
            std::to_wstring(workingCfg_.dictionaries.size()) + L" " + trW(uiLang_, StrId::SetTabDictionaries) +
            L"   \x00B7   " + std::to_wstring(installedModels_.size()) + L" " + trW(uiLang_, StrId::SetModelPlural);
        p.drawVCentered(summary, ui::text::caption(),
                        { sumCard.left + 16.0f, sumCard.top, sumCard.right - 16.0f, sumCard.bottom },
                        br.muted.Get());
        y += 66.0f;
    }

    docHeight_ = y + 12.0f;
    updateScrollBounds();

    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->PopAxisAlignedClip();

    if (maxScrollY_ > 1.0f) {
        float viewH = std::max(1.0f, bodyBottom - bodyTop);
        float trackTop = bodyTop + 8.0f;
        float trackH = std::max(24.0f, viewH - 16.0f);
        float thumbH = std::max(28.0f, trackH * (viewH / std::max(viewH, docHeight_)));
        float thumbY = trackTop + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        ComPtr<ID2D1SolidColorBrush> sbBr;
        rt->CreateSolidColorBrush(pal.scrollThumb, &sbBr);
        rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(clientW_ - 8.0f, thumbY, clientW_ - 4.0f, thumbY + thumbH), 2.0f, 2.0f), sbBr.Get());
    }

    // ---- 4) FOOTER BAR ----
    {
        float fy = clientH_ - kFooterH;
        rt->FillRectangle(D2D1::RectF(0.0f, fy, clientW_, clientH_), br.sidebar.Get());
        rt->DrawLine(D2D1::Point2F(0.0f, fy), D2D1::Point2F(clientW_, fy), br.div.Get(), 1.0f);

        if (step_ > 0) {
            RectF backR{ kPadX, fy + 14.0f, kPadX + 94.0f, fy + 48.0f };
            p.drawSecondaryBtn(backR, trW(uiLang_, StrId::Back), isHov(HitKind::BackBtn));
            hits_.push_back({ backR, HitKind::BackBtn, -1, "", true });
        }

        if (!statusNotice_.empty()) {
            float sx = (step_ > 0) ? (kPadX + 108.0f) : kPadX;
            p.drawVCentered(statusNotice_, ui::text::caption(),
                            { sx, fy, clientW_ - 260.0f, clientH_ }, br.accentTxt.Get());
        }

        if (step_ == 1 || step_ == 2) {
            RectF skipR{ clientW_ - kPadX - 246.0f, fy + 14.0f, clientW_ - kPadX - 134.0f, fy + 48.0f };
            p.drawSecondaryBtn(skipR, trW(uiLang_, StrId::SkipForNow), isHov(HitKind::SkipBtn));
            hits_.push_back({ skipR, HitKind::SkipBtn, -1, "", true });
        }

        float primaryW = (step_ == 3) ? 186.0f : 122.0f;
        RectF nextR{ clientW_ - kPadX - primaryW, fy + 14.0f, clientW_ - kPadX, fy + 48.0f };
        std::wstring nextTxt = (step_ == 3) ? trW(uiLang_, StrId::OnbBtnStart) : trW(uiLang_, StrId::Next);
        p.drawPrimaryBtn(nextR, nextTxt, isHov(HitKind::NextOrFinishBtn));
        hits_.push_back({ nextR, HitKind::NextOrFinishBtn, -1, "", true });
    }

    // ---- 5) DROPDOWN OVERLAY FOR STEP 1 "TRANSLATE TO" ----
    if (step_ == 0 && targetDropOpen_) {
        const auto& targets = targetLanguagePresets();
        const float itemH = 28.0f;
        const int cols = 2;
        const int rows = static_cast<int>((targets.size() + cols - 1) / cols);
        const float colW = (targetDropRect_.width() - 12.0f) / cols;
        const float listH = rows * itemH + 8.0f;
        targetDropRect_.bottom = targetDropRect_.top + listH;
        if (targetDropRect_.bottom > clientH_ - kFooterH - 4.0f) {
            targetDropRect_.bottom = clientH_ - kFooterH - 4.0f;
            targetDropRect_.top = targetDropRect_.bottom - listH;
        }

        D2D1_ROUNDED_RECT drr = D2D1::RoundedRect(
            D2D1::RectF(targetDropRect_.left, targetDropRect_.top, targetDropRect_.right, targetDropRect_.bottom),
            8.0f, 8.0f);
        rt->FillRoundedRectangle(drr, br.surface.Get());
        rt->DrawRoundedRectangle(drr, br.accentBd.Get(), 1.1f);

        for (int i = 0; i < static_cast<int>(targets.size()); ++i) {
            int r = i / cols;
            int c = i % cols;
            RectF ir{
                targetDropRect_.left + 6.0f + c * colW,
                targetDropRect_.top + 4.0f + r * itemH,
                targetDropRect_.left + 6.0f + (c + 1) * colW - 2.0f,
                targetDropRect_.top + 4.0f + (r + 1) * itemH
            };
            bool sel = (toLowerAscii(targets[i].value) == toLowerAscii(workingCfg_.targetLanguage));
            bool hov = (i == targetDropHover_);
            if (sel || hov) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ir.left, ir.top + 1.0f, ir.right, ir.bottom - 1.0f), 5.0f, 5.0f),
                                         sel ? br.accentSoft.Get() : br.ctrlHover.Get());
            }
            p.drawVCentered(targets[i].label, ui::text::kDropdownItem(sel),
                            { ir.left + 8.0f, ir.top, ir.right - 6.0f, ir.bottom },
                            sel ? br.accentTxt.Get() : br.primary.Get());
            hits_.push_back({ ir, HitKind::TargetLangItem, i, targets[i].value, true });
        }
    }

    HDC dc = targetDc ? targetDc : GetDC(hwnd_);
    surf_.endDrawAndBlit(dc, wPx, hPx);
    if (!targetDc) ReleaseDC(hwnd_, dc);
}

void OnboardingWindow::handleClick(const HitRegion& hit) {
    if (hit.kind != HitKind::TargetLangPicker && hit.kind != HitKind::TargetLangItem) {
        targetDropOpen_ = false;
    }

    switch (hit.kind) {
        case HitKind::StepPill:
            if (hit.index >= 0 && hit.index <= 3) {
                step_ = hit.index;
                scrollY_ = 0.0f;
            }
            break;

        case HitKind::SourceLangChip:
            toggleSourceLang(hit.id);
            break;

        case HitKind::TargetLangPicker:
            targetDropOpen_ = !targetDropOpen_;
            targetDropHover_ = -1;
            break;

        case HitKind::TargetLangItem:
            if (!hit.id.empty()) {
                workingCfg_.targetLanguage = hit.id;
            }
            targetDropOpen_ = false;
            break;

        case HitKind::DictDownloadBtn:
            if (dictDownloader_) {
                if (const OfficialDictSpec* spec = findOfficialDictById(hit.id)) {
                    statusNotice_.clear();
                    dictDownloader_->startDownload(*spec);
                    dictDlSnap_ = dictDownloader_->downloadState();
                }
            }
            break;

        case HitKind::DictCancelBtn:
            if (dictDownloader_) dictDownloader_->cancelDownload();
            break;

        case HitKind::DictBrowseAllBtn:
            openDictCatalogDialog();
            break;

        case HitKind::DictImportBtn: {
            std::wstring bt = trW(uiLang_, StrId::BrowseTitleDict);
            std::string picked = ui::browseForFile(
                hwnd_,
                L"Dictionaries (*.hdict;*.ifo;*.mdx)\0*.hdict;*.ifo;*.mdx\0All Files (*.*)\0*.*\0",
                bt.c_str());
            if (!picked.empty()) {
                addDictPathUnique(toStoredDictPath(picked));
                statusNotice_ = L"\x2713 " + utf8ToWide(fs::path(utf8ToWide(picked)).filename().string());
            }
            break;
        }

        case HitKind::ModelDownloadBtn:
            if (modelManager_) {
                if (const OfficialModelSpec* spec = findOfficialModelById(hit.id)) {
                    statusNotice_.clear();
                    workingCfg_.ai.provider = aiProviderToString(AiProvider::BuiltinLocal);
                    workingCfg_.ai.enabled = true;
                    modelManager_->startDownloadOfficial(*spec, workingCfg_.ai.hfMirrorUrl, workingCfg_.ai.hfToken);
                    modelDlSnap_ = modelManager_->downloadState();
                }
            }
            break;

        case HitKind::ModelCancelBtn:
            if (modelManager_) modelManager_->cancelDownload();
            break;

        case HitKind::ModelAltCloudBtn:
            openSettingsAfter_ = !openSettingsAfter_;
            if (openSettingsAfter_) {
                statusNotice_ = trW(uiLang_, StrId::OnbStep3UseCloudOrOllama);
            } else {
                statusNotice_.clear();
            }
            break;

        case HitKind::ModelAltOfflineBtn:
            workingCfg_.ai.provider = aiProviderToString(AiProvider::Off);
            workingCfg_.ai.enabled = false;
            workingCfg_.ai.mode = "off";
            openSettingsAfter_ = false;
            statusNotice_ = trW(uiLang_, StrId::OnbStep3UseOfflineOnly);
            break;

        case HitKind::BackBtn:
            if (step_ > 0) { --step_; scrollY_ = 0.0f; }
            break;

        case HitKind::SkipBtn:
            if (step_ < 3) { ++step_; scrollY_ = 0.0f; }
            break;

        case HitKind::NextOrFinishBtn:
            if (step_ < 3) {
                ++step_;
                scrollY_ = 0.0f;
            } else {
                finishWizard(openSettingsAfter_);
                return;
            }
            break;

        default:
            break;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

LRESULT CALLBACK OnboardingWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    OnboardingWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<OnboardingWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<OnboardingWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT OnboardingWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    LRESULT chromeRes = 0;
    if (chrome_.handleMessage(hwnd_, msg, wParam, lParam, dpiScale_,
                              [](float, float) { return false; }, chromeRes)) {
        return chromeRes;
    }

    switch (msg) {
        case WM_CREATE:
            chrome_.attach(hwnd_);
            return 0;

        case WM_APP_ONB_DICT_PROGRESS:
            if (dictDownloader_) {
                dictDlSnap_ = dictDownloader_->downloadState();
                if (dictDlSnap_.finished && dictDlSnap_.ok && !dictDlSnap_.installedPath.empty()) {
                    addDictPathUnique(dictDlSnap_.installedPath);
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_APP_ONB_MODEL_PROGRESS:
            if (modelManager_) {
                modelDlSnap_ = modelManager_->downloadState();
                if (modelDlSnap_.finished && modelDlSnap_.ok) {
                    refreshInstalledModels();
                    for (const auto& m : installedModels_) {
                        if (m.id == modelDlSnap_.modelId && m.hasVision()) {
                            ModelManager::applyLocalModelSelection(workingCfg_, &m, nullptr);
                            break;
                        }
                    }
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd_, &ps);
            render(dc);
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_SIZE:
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_MOUSEWHEEL: {
            if (maxScrollY_ > 0.5f) {
                int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_ - static_cast<float>(delta) * 0.4f));
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            chrome_.clearCaptionHover();
            if (!trackingMouse_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd_, 0 };
                TrackMouseEvent(&tme);
                trackingMouse_ = true;
            }
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            float docY = y - (kTitleBarH + kStepperH) + scrollY_;

            HitKind nk = HitKind::None;
            int ni = -1;
            std::string nid;
            int dropHov = -1;

            // Check topmost (viewport / dropdown) hits first in reverse paint order
            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                if (targetDropOpen_ && it->kind != HitKind::TargetLangItem && !it->inViewport) continue;
                float ty = it->inViewport ? y : docY;
                if (!it->inViewport && (y < kTitleBarH + kStepperH || y > clientH_ - kFooterH)) continue;
                if (it->rect.contains(x, ty)) {
                    nk = it->kind;
                    ni = it->index;
                    nid = it->id;
                    if (nk == HitKind::TargetLangItem) dropHov = ni;
                    break;
                }
            }

            if (nk != hoverKind_ || ni != hoverIndex_ || nid != hoverId_ || dropHov != targetDropHover_) {
                hoverKind_ = nk;
                hoverIndex_ = ni;
                hoverId_ = nid;
                targetDropHover_ = dropHov;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            SetCursor(LoadCursorW(nullptr, nk != HitKind::None ? IDC_HAND : IDC_ARROW));
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingMouse_ = false;
            if (hoverKind_ != HitKind::None || targetDropHover_ != -1) {
                hoverKind_ = HitKind::None;
                hoverIndex_ = -1;
                hoverId_.clear();
                targetDropHover_ = -1;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;

        case WM_LBUTTONUP: {
            float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpiScale_;
            float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpiScale_;
            float docY = y - (kTitleBarH + kStepperH) + scrollY_;

            for (auto it = hits_.rbegin(); it != hits_.rend(); ++it) {
                float ty = it->inViewport ? y : docY;
                if (!it->inViewport && (y < kTitleBarH + kStepperH || y > clientH_ - kFooterH)) continue;
                if (targetDropOpen_ && it->kind != HitKind::TargetLangItem && it->kind != HitKind::TargetLangPicker) {
                    continue;
                }
                if (it->rect.contains(x, ty)) {
                    HitRegion picked = *it;
                    handleClick(picked);
                    return 0;
                }
            }
            if (targetDropOpen_) {
                targetDropOpen_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (targetDropOpen_) {
                    targetDropOpen_ = false;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                } else {
                    finishWizard(false);
                }
                return 0;
            }
            break;

        case WM_CLOSE:
            finishWizard(false);
            return 0;

        case WM_DESTROY:
            hwnd_ = nullptr;
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
