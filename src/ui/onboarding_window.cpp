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

constexpr float kTitleBarH = ui::kTitleBarH;
constexpr float kStepperH = 52.0f;
constexpr float kFooterH = ui::kFooterH;
constexpr float kPadX = ui::kSpace3XL;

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
    applyAppIconToWndClass(wc, hInst_);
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

    appIcons_.load(hInst_);
    appIcons_.applyTo(hwnd_);
    ui::applyWindowTheme(hwnd_, dark_);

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
    appIcons_.reset();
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
        RectF brandBar{ 0.0f, 0.0f, clientW_ - chrome_.captionButtonsTotalWidth() - 10.0f, kTitleBarH };
        p.drawHeaderBrand(brandBar, trW(uiLang_, StrId::OnbWelcomeTitle), L"",
                          dpiScale_, chrome_.isActive(), kPadX);
        chrome_.renderCaptionButtons(hwnd_, rt, pal, dark_, dpiScale_);
        rt->DrawLine(D2D1::Point2F(0.0f, kTitleBarH), D2D1::Point2F(clientW_, kTitleBarH), br.div.Get(), 1.0f);
    }

    // ---- 2) STEPPER BAR (4 EQUAL SYMMETRIC STEPS) ----
    const float stepperTop = kTitleBarH;
    {
        rt->FillRectangle(D2D1::RectF(0.0f, stepperTop, clientW_, stepperTop + kStepperH), br.sidebar.Get());
        const StrId stepNames[4] = {
            StrId::OnbStep1Name, StrId::OnbStep2Name, StrId::OnbStep3Name, StrId::OnbStep4Name
        };
        RectF stepStrip{ kPadX, stepperTop + 8.0f, clientW_ - kPadX, stepperTop + kStepperH - 8.0f };
        auto cells = ui::splitColumns(stepStrip, 4, 8.0f);
        for (int i = 0; i < 4; ++i) {
            const RectF& cell = cells[static_cast<size_t>(i)];
            bool active = (i == step_);
            bool done = (i < step_);
            bool hov = isHov(HitKind::StepPill, i);
            hits_.push_back({ cell, HitKind::StepPill, i, "", true });

            if (active || hov) {
                D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(
                    D2D1::RectF(cell.left, cell.top, cell.right, cell.bottom),
                    ui::kRadiusControl, ui::kRadiusControl);
                rt->FillRoundedRectangle(crr, active ? br.accentSoft.Get() : br.ctrlHover.Get());
                if (active) {
                    rt->DrawRoundedRectangle(crr, br.accentBd.Get(), 1.0f);
                }
            }

            float cy = (cell.top + cell.bottom) * 0.5f;
            float cx = cell.left + 16.0f;
            ID2D1Brush* dotBg = active ? br.accent.Get() : (done ? br.success.Get() : br.surface.Get());
            ID2D1Brush* dotFg = (active || done) ? br.onAccent.Get() : br.muted.Get();
            D2D1_ELLIPSE dotEll = D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.5f, 9.5f);
            rt->FillEllipse(dotEll, dotBg);
            if (!active && !done) {
                rt->DrawEllipse(dotEll, br.border.Get(), 1.0f);
            }
            std::wstring numStr = done ? L"\x2713" : std::to_wstring(i + 1);
            p.drawCentered(numStr, ui::text::badge(), { cx - 9.5f, cy - 9.5f, cx + 9.5f, cy + 9.5f }, dotFg);

            std::wstring stepLbl = trW(uiLang_, stepNames[i]);
            if (stepLbl.size() >= 3 && stepLbl[0] >= L'1' && stepLbl[0] <= L'9' &&
                stepLbl[1] == L'.' && stepLbl[2] == L' ') {
                stepLbl.erase(0, 3);
            }
            p.drawVCentered(stepLbl,
                            ui::text::kNavItem(active),
                            { cx + 15.0f, cell.top, cell.right - 8.0f, cell.bottom },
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

    ui::VStack page(kPadX, 18.0f, contentW, 12.0f);

    if (step_ == 0) {
        // ---- STEP 1: LANGUAGES (fits comfortably with ZERO scrollbar!) ----
        p.drawVCentered(trW(uiLang_, StrId::OnbStep1Title), ui::text::title(), page.take(22.0f), br.primary.Get());
        std::wstring sub1 = trW(uiLang_, StrId::OnbStep1Sub);
        float sub1H = std::max(18.0f, p.measureTextH(sub1, ui::text::captionWrap(), contentW));
        p.drawText(sub1, ui::text::captionWrap(), page.take(sub1H, 4.0f), br.sec.Get());

        // Card 1: Source languages multi-select grid
        {
            ui::CardBuilder card(page, 18.0f, 14.0f, 10.0f, 14.0f);
            auto& body = card.body();
            RectF hdrR = body.take(18.0f);

            const auto& sources = sourceLanguagePresets();
            const int cols = 4;
            const float chipGap = 8.0f;
            const float chipH = 32.0f;
            float gridH = ui::Grid(body.x(), body.nextY(10.0f), body.width(), cols, chipH, chipGap, chipGap)
                .totalHeight(static_cast<int>(sources.size()));
            RectF gridR = body.take(gridH, 10.0f);

            std::wstring hint = trW(uiLang_, StrId::OnbStep1SourceHint);
            float hintH = std::max(16.0f, p.measureTextH(hint, ui::text::captionWrap(), body.width()));
            RectF hintR = body.take(hintH, 10.0f);

            RectF cardR = card.finish();
            p.drawCard(cardR);
            p.drawVCentered(trW(uiLang_, StrId::OnbStep1SourceLbl), ui::text::body(true), hdrR, br.primary.Get());

            ui::Grid grid(gridR.left, gridR.top, gridR.width(), cols, chipH, chipGap, chipGap);
            for (int i = 0; i < static_cast<int>(sources.size()); ++i) {
                RectF cr = grid.cell(i);
                bool sel = isSourceLangSelected(sources[i].code);
                bool hov = isHov(HitKind::SourceLangChip, i, sources[i].code);
                hits_.push_back({ cr, HitKind::SourceLangChip, i, sources[i].code, false });

                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                    D2D1::RectF(cr.left, cr.top, cr.right, cr.bottom), ui::kRadiusControl, ui::kRadiusControl);
                rt->FillRoundedRectangle(rr, sel ? br.accentSoft.Get() : (hov ? br.ctrlHover.Get() : br.ctrl.Get()));
                rt->DrawRoundedRectangle(rr, sel ? br.accentBd.Get() : br.border.Get(), sel ? 1.15f : 0.9f);

                std::wstring lbl = sel ? (std::wstring(L"\x2713 ") + sources[i].nativeLabel) : sources[i].nativeLabel;
                p.drawCentered(lbl, ui::text::caption(sel), cr, sel ? br.accentTxt.Get() : br.primary.Get());
            }
            p.drawText(hint, ui::text::captionWrap(), hintR, br.muted.Get());
        }

        // Card 2: Translate To single-select picker
        {
            ui::CardBuilder card(page, 18.0f, 14.0f, 8.0f, 12.0f);
            auto& body = card.body();
            ui::LabeledField fTarget = ui::makeLabeledField(body.take(ui::labeledFieldHeight(ui::kInputH)), ui::kInputH);
            RectF hintR = body.take(16.0f, 8.0f);
            RectF cardR = card.finish();

            p.drawCard(cardR);
            std::wstring curTargetLabel = utf8ToWide(workingCfg_.targetLanguage);
            for (const auto& tp : targetLanguagePresets()) {
                if (toLowerAscii(tp.value) == toLowerAscii(workingCfg_.targetLanguage)) {
                    curTargetLabel = tp.label;
                    break;
                }
            }
            std::wstring targetLbl = trW(uiLang_, StrId::OnbStep1TargetLbl);
            p.drawLabeledPicker(fTarget, targetLbl.c_str(), curTargetLabel, L"", targetDropOpen_,
                                isHov(HitKind::TargetLangPicker));
            hits_.push_back({ fTarget.control, HitKind::TargetLangPicker, -1, "", false });

            float dropW = fTarget.control.width();
            float dropH = 220.0f;
            float anchorBotWin = bodyTop + fTarget.control.bottom - scrollY_;
            float anchorTopWin = bodyTop + fTarget.control.top - scrollY_;
            float dropTop = anchorBotWin + 4.0f;
            if (dropTop + dropH > bodyBottom - 4.0f && anchorTopWin - 4.0f - dropH > bodyTop) {
                dropTop = anchorTopWin - 4.0f - dropH;
            }
            targetDropRect_ = { fTarget.control.left, dropTop, fTarget.control.left + dropW, dropTop + dropH };
            p.drawVCentered(trW(uiLang_, StrId::OnbStep1TargetHint), ui::text::caption(), hintR, br.muted.Get());
        }

    } else if (step_ == 1) {
        // ---- STEP 2: OFFLINE DICTIONARY ----
        p.drawVCentered(trW(uiLang_, StrId::OnbStep2Title), ui::text::title(), page.take(22.0f), br.primary.Get());
        std::wstring sub2 = trW(uiLang_, StrId::OnbStep2Sub);
        float sub2H = std::max(18.0f, p.measureTextH(sub2, ui::text::captionWrap(), contentW));
        p.drawText(sub2, ui::text::captionWrap(), page.take(sub2H, 4.0f), br.sec.Get());

        // Active download progress banner
        if (dictDlSnap_.active || (!dictDlSnap_.stageText.empty() && dictDlSnap_.finished)) {
            RectF banner = page.take(dictDlSnap_.active ? 64.0f : 42.0f, 14.0f);
            p.drawCard(banner, dictDlSnap_.active);
            RectF inner = ui::insetRect(banner, 14.0f, 10.0f);
            std::wstring st = utf8ToWide(dictDlSnap_.stageText);
            if (dictDlSnap_.active && dictDlSnap_.totalBytes > 0) {
                int pct = static_cast<int>(std::min<uint64_t>(100, (dictDlSnap_.downloadedBytes * 100ULL) / dictDlSnap_.totalBytes));
                st += L" " + std::to_wstring(pct) + L"% (" + ui::formatSpeed(dictDlSnap_.bytesPerSec) + L")";
            }
            ID2D1Brush* stBr = dictDlSnap_.ok ? br.success.Get() : (dictDlSnap_.active ? br.accentTxt.Get() : br.danger.Get());
            if (dictDlSnap_.active) {
                ui::HStack topRow({ inner.left, inner.top, inner.right, inner.top + 26.0f }, 12.0f);
                RectF cancelR = topRow.takeRight(p.measureButtonW(trW(uiLang_, StrId::Cancel), 74.0f, 12.0f), 26.0f);
                p.drawVCentered(st, ui::text::body(true), topRow.takeRemaining(), stBr);
                p.drawSecondaryBtn(cancelR, trW(uiLang_, StrId::Cancel), isHov(HitKind::DictCancelBtn), true, true);
                hits_.push_back({ cancelR, HitKind::DictCancelBtn, -1, "", false });
                float frac = (dictDlSnap_.totalBytes > 0)
                    ? static_cast<float>(dictDlSnap_.downloadedBytes) / static_cast<float>(dictDlSnap_.totalBytes)
                    : 0.15f;
                p.drawProgressBar({ inner.left, inner.bottom - 8.0f, inner.right, inner.bottom }, frac);
            } else {
                p.drawVCentered(st, ui::text::body(true), inner, stBr);
            }
        }

        // Action row: content-measured primary + secondary button cleanly side by side
        {
            RectF actRowR = page.take(ui::kControlH, 14.0f);
            ui::HStack actRow(actRowR, 10.0f);
            std::wstring browseLbl = trW(uiLang_, StrId::OnbStep2BrowseAllBtn);
            std::wstring importLbl = trW(uiLang_, StrId::OnbStep2ImportBtn);
            RectF browseR = actRow.takeLeft(p.measureButtonW(browseLbl, 180.0f, 18.0f), ui::kControlH);
            RectF importR = actRow.takeLeft(p.measureButtonW(importLbl, 140.0f, 16.0f), ui::kControlH);
            p.drawPrimaryBtn(browseR, browseLbl, isHov(HitKind::DictBrowseAllBtn), dictDownloader_ != nullptr);
            if (dictDownloader_) hits_.push_back({ browseR, HitKind::DictBrowseAllBtn, -1, "", false });
            p.drawSecondaryBtn(importR, importLbl, isHov(HitKind::DictImportBtn));
            hits_.push_back({ importR, HitKind::DictImportBtn, -1, "", false });
        }

        p.drawSectionLabel(page.take(ui::kSectionH, 16.0f), trW(uiLang_, StrId::OnbStep2RecommendedTitle));

        auto recIds = recommendedDictIdsForConfig(workingCfg_.sourceLanguages, workingCfg_.targetLanguage);
        size_t maxQuick = std::min<size_t>(3, recIds.size());
        float dlBtnW = std::max(p.measureButtonW(trW(uiLang_, StrId::Download), 98.0f, 16.0f),
                                p.measureButtonW(trW(uiLang_, StrId::Downloading), 98.0f, 16.0f));
        for (size_t i = 0; i < maxQuick; ++i) {
            const OfficialDictSpec* spec = findOfficialDictById(recIds[i]);
            if (!spec) continue;
            bool installed = isDictConfiguredOrInstalled(*spec);
            bool busy = dictDlSnap_.active;
            bool thisBusy = busy && dictDlSnap_.dictId == spec->id;

            RectF card = page.take(72.0f, i == 0 ? 8.0f : 10.0f);
            p.drawCard(card, false);

            RectF inner = ui::insetRect(card, 16.0f, 10.0f);
            ui::HStack row(inner, 14.0f);
            RectF rightSlot = row.takeRight(dlBtnW, 30.0f, ui::VAlign::Center);
            RectF leftArea = row.takeRemaining();

            ui::TwoLineSlot lines = ui::layoutTwoLines(leftArea, 20.0f, 18.0f, 5.0f);
            float line1Mid = (lines.line1.top + lines.line1.bottom) * 0.5f;
            float rowMid = (card.top + card.bottom) * 0.5f;

            std::wstring nameW = utf8ToWide(spec->displayName);
            std::wstring meta = localizedDictWordsLabel(uiLang_, spec->approxHeadwords, spec->approxEntriesLabel) +
                                L" \x00B7 " + utf8ToWide(formatBytesHuman(spec->approxDownloadBytes));
            float metaW = p.measureBadgeW(meta);
            float maxNameW = std::max(80.0f, lines.line1.width() - metaW - 10.0f);
            float nameWpx = std::min(maxNameW, p.measureTextW(nameW, ui::text::body(true), maxNameW));
            p.drawVCentered(nameW, ui::text::body(true),
                            { lines.line1.left, lines.line1.top, lines.line1.left + nameWpx + 2.0f, lines.line1.bottom }, br.primary.Get());
            if (lines.line1.left + nameWpx + 8.0f + metaW <= lines.line1.right) {
                p.drawPillCenteredY(lines.line1.left + nameWpx + 8.0f, line1Mid, meta,
                                    br.ctrl.Get(), br.border.Get(), br.muted.Get());
            }
            p.drawVCentered(localizedDictSummary(uiLang_, spec->id, spec->approxHeadwords, spec->summary),
                            ui::text::caption(), lines.line2, br.muted.Get());

            if (installed) {
                std::wstring badge = std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Installed);
                float bw = p.measureBadgeW(badge);
                p.drawPillCenteredY(rightSlot.right - bw, rowMid, badge,
                                    br.successSoft.Get(), br.successBd.Get(), br.success.Get());
            } else {
                std::wstring btnTxt = thisBusy ? trW(uiLang_, StrId::Downloading) : trW(uiLang_, StrId::Download);
                bool hov = isHov(HitKind::DictDownloadBtn, static_cast<int>(i), spec->id);
                if (i == 0) p.drawPrimaryBtn(rightSlot, btnTxt, hov, !busy);
                else p.drawSecondaryBtn(rightSlot, btnTxt, hov, !busy, false, true);
                if (!busy) hits_.push_back({ rightSlot, HitKind::DictDownloadBtn, static_cast<int>(i), spec->id, false });
            }
        }

        if (workingCfg_.dictionaries.empty()) {
            std::wstring tip = trW(uiLang_, StrId::OnbStep2NoDictTip);
            float tipH = std::max(18.0f, p.measureTextH(tip, ui::text::captionWrap(), contentW));
            p.drawText(tip, ui::text::captionWrap(), page.take(tipH, 10.0f), br.muted.Get());
        }

    } else if (step_ == 2) {
        // ---- STEP 3: AI MODEL ----
        p.drawVCentered(trW(uiLang_, StrId::OnbStep3Title), ui::text::title(), page.take(22.0f), br.primary.Get());
        std::wstring sub3 = trW(uiLang_, StrId::OnbStep3Sub);
        float sub3H = std::max(18.0f, p.measureTextH(sub3, ui::text::captionWrap(), contentW));
        p.drawText(sub3, ui::text::captionWrap(), page.take(sub3H, 4.0f), br.sec.Get());

        if (modelDlSnap_.active || (!modelDlSnap_.stageText.empty() && modelDlSnap_.finished)) {
            RectF banner = page.take(modelDlSnap_.active ? 64.0f : 42.0f, 14.0f);
            p.drawCard(banner, modelDlSnap_.active);
            RectF inner = ui::insetRect(banner, 14.0f, 10.0f);
            std::wstring st = utf8ToWide(modelDlSnap_.stageText);
            if (modelDlSnap_.active && modelDlSnap_.totalBytes > 0) {
                int pct = static_cast<int>(std::min<uint64_t>(100, (modelDlSnap_.downloadedBytes * 100ULL) / modelDlSnap_.totalBytes));
                st += L" " + std::to_wstring(pct) + L"% (" + ui::formatSpeed(modelDlSnap_.bytesPerSec) + L")";
            }
            ID2D1Brush* stBr = modelDlSnap_.ok ? br.success.Get() : (modelDlSnap_.active ? br.accentTxt.Get() : br.danger.Get());
            if (modelDlSnap_.active) {
                ui::HStack topRow({ inner.left, inner.top, inner.right, inner.top + 26.0f }, 12.0f);
                RectF cancelR = topRow.takeRight(p.measureButtonW(trW(uiLang_, StrId::Cancel), 74.0f, 12.0f), 26.0f);
                p.drawVCentered(st, ui::text::body(true), topRow.takeRemaining(), stBr);
                p.drawSecondaryBtn(cancelR, trW(uiLang_, StrId::Cancel), isHov(HitKind::ModelCancelBtn), true, true);
                hits_.push_back({ cancelR, HitKind::ModelCancelBtn, -1, "", false });
                float frac = (modelDlSnap_.totalBytes > 0)
                    ? static_cast<float>(modelDlSnap_.downloadedBytes) / static_cast<float>(modelDlSnap_.totalBytes)
                    : 0.08f;
                p.drawProgressBar({ inner.left, inner.bottom - 8.0f, inner.right, inner.bottom }, frac);
            } else {
                p.drawVCentered(st, ui::text::body(true), inner, stBr);
            }
        }

        if (!installedModels_.empty()) {
            p.drawSectionLabel(page.take(ui::kSectionH, 14.0f), trW(uiLang_, StrId::OnbStep3InstalledTitle));
            bool firstInst = true;
            for (const auto& m : installedModels_) {
                if (!m.hasVision()) continue;
                RectF card = page.take(46.0f, firstInst ? 8.0f : 8.0f);
                firstInst = false;
                p.drawCard(card, false);
                RectF inner = ui::insetRect(card, 16.0f, 0.0f);
                std::wstring badge = std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Installed);
                float bw = p.measureBadgeW(badge);
                float midY = (card.top + card.bottom) * 0.5f;
                p.drawVCentered(utf8ToWide(m.displayName + " (" + formatBytesHuman(m.totalBytes) + ")"),
                                ui::text::body(true),
                                { inner.left, inner.top, inner.right - bw - 10.0f, inner.bottom }, br.primary.Get());
                p.drawPillCenteredY(inner.right - bw, midY, badge,
                                    br.successSoft.Get(), br.successBd.Get(), br.success.Get());
            }
        }

        p.drawSectionLabel(page.take(ui::kSectionH, 14.0f), trW(uiLang_, StrId::OnbStep3RecommendedTitle));

        int shown = 0;
        const auto& catalog = getOfficialModelCatalog();
        float dlBtnW = std::max(p.measureButtonW(trW(uiLang_, StrId::Download), 98.0f, 16.0f),
                                p.measureButtonW(trW(uiLang_, StrId::Downloading), 98.0f, 16.0f));
        for (size_t i = 0; i < catalog.size() && shown < 3; ++i) {
            const auto& spec = catalog[i];
            if (spec.role != ModelRole::VisionAndTranslate) continue;
            bool installed = isModelInstalled(spec.id);
            bool busy = modelDlSnap_.active;
            bool thisBusy = busy && modelDlSnap_.modelId == spec.id;

            RectF card = page.take(74.0f, shown == 0 ? 8.0f : 10.0f);
            p.drawCard(card, false);

            RectF inner = ui::insetRect(card, 16.0f, 10.0f);
            ui::HStack row(inner, 14.0f);
            RectF rightSlot = row.takeRight(dlBtnW, 30.0f, ui::VAlign::Center);
            RectF leftArea = row.takeRemaining();

            ui::TwoLineSlot lines = ui::layoutTwoLines(leftArea, 20.0f, 18.0f, 5.0f);
            float line1Mid = (lines.line1.top + lines.line1.bottom) * 0.5f;
            float rowMid = (card.top + card.bottom) * 0.5f;

            std::wstring nameW = utf8ToWide(spec.displayName);
            std::wstring meta = utf8ToWide(formatBytesHuman(spec.approxStorageBytes) + " \xC2\xB7 " + spec.hardwareHint);
            float metaW = p.measureBadgeW(meta);
            float maxNameW = std::max(80.0f, lines.line1.width() - metaW - 10.0f);
            float nameWpx = std::min(maxNameW, p.measureTextW(nameW, ui::text::body(true), maxNameW));
            p.drawVCentered(nameW, ui::text::body(true),
                            { lines.line1.left, lines.line1.top, lines.line1.left + nameWpx + 2.0f, lines.line1.bottom }, br.primary.Get());
            if (lines.line1.left + nameWpx + 8.0f + metaW <= lines.line1.right) {
                p.drawPillCenteredY(lines.line1.left + nameWpx + 8.0f, line1Mid, meta,
                                    br.ctrl.Get(), br.border.Get(), br.muted.Get());
            }
            p.drawVCentered(localizedModelSummary(uiLang_, spec.id, spec.summary),
                            ui::text::caption(), lines.line2, br.muted.Get());

            if (installed) {
                std::wstring badge = std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Installed);
                float bw = p.measureBadgeW(badge);
                p.drawPillCenteredY(rightSlot.right - bw, rowMid, badge,
                                    br.successSoft.Get(), br.successBd.Get(), br.success.Get());
            } else {
                std::wstring btnTxt = thisBusy ? trW(uiLang_, StrId::Downloading) : trW(uiLang_, StrId::Download);
                bool hov = isHov(HitKind::ModelDownloadBtn, static_cast<int>(i), spec.id);
                if (shown == 0) p.drawPrimaryBtn(rightSlot, btnTxt, hov, !busy);
                else p.drawSecondaryBtn(rightSlot, btnTxt, hov, !busy, false, true);
                if (!busy) hits_.push_back({ rightSlot, HitKind::ModelDownloadBtn, static_cast<int>(i), spec.id, false });
            }
            ++shown;
        }

        // Alternative AI setup options
        p.drawVCentered(trW(uiLang_, StrId::OnbStep3AltTitle), ui::text::caption(), page.take(18.0f, 14.0f), br.muted.Get());
        auto altCols = ui::splitColumns(page.take(ui::kButtonLgH, 6.0f), 2, 12.0f);
        p.drawSecondaryBtn(altCols[0], trW(uiLang_, StrId::OnbStep3UseCloudOrOllama),
                           isHov(HitKind::ModelAltCloudBtn), true, false, openSettingsAfter_);
        p.drawSecondaryBtn(altCols[1], trW(uiLang_, StrId::OnbStep3UseOfflineOnly),
                           isHov(HitKind::ModelAltOfflineBtn), true, false,
                           workingCfg_.ai.effectiveProvider() == AiProvider::Off);
        hits_.push_back({ altCols[0], HitKind::ModelAltCloudBtn, -1, "", false });
        hits_.push_back({ altCols[1], HitKind::ModelAltOfflineBtn, -1, "", false });

    } else {
        // ---- STEP 4: QUICK TUTORIAL & READY ----
        p.drawVCentered(trW(uiLang_, StrId::OnbStep4Title), ui::text::title(), page.take(22.0f), br.primary.Get());
        p.drawVCentered(trW(uiLang_, StrId::OnbStep4Sub), ui::text::subtitle(), page.take(18.0f, 4.0f), br.sec.Get());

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
            RectF card = page.take(70.0f, i == 0 ? 14.0f : 10.0f);
            p.drawCard(card, false);

            RectF inner = ui::insetRect(card, 16.0f, 10.0f);
            ui::HStack row(inner, 14.0f);
            RectF badgeSlot = row.takeLeft(26.0f);
            float cx = (badgeSlot.left + badgeSlot.right) * 0.5f;
            float cy = (badgeSlot.top + badgeSlot.bottom) * 0.5f;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13.0f, 13.0f), br.accentSoft.Get());
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13.0f, 13.0f), br.accentBd.Get(), 1.0f);
            p.drawCentered(std::to_wstring(i + 1), ui::text::body(true),
                           { cx - 13.0f, cy - 13.0f, cx + 13.0f, cy + 13.0f }, br.accentTxt.Get());

            RectF txtCol = row.takeRemaining();
            ui::TwoLineSlot lines = ui::layoutTwoLines(txtCol, 19.0f, 18.0f, 4.0f);
            p.drawVCentered(tips[i].title, ui::text::body(true), lines.line1, br.primary.Get());
            p.drawVCentered(tips[i].body, ui::text::caption(), lines.line2, br.sec.Get());
        }

        // Compact configuration summary strip
        RectF sumCard = page.take(46.0f, 12.0f);
        p.drawCard(sumCard);
        std::wstring summary =
            formatSourceLanguagesSummary(workingCfg_.sourceLanguages) + L"  \x2192  " +
            utf8ToWide(workingCfg_.targetLanguage) + L"  \x00B7  " +
            std::to_wstring(workingCfg_.dictionaries.size()) + L" " + trW(uiLang_, StrId::SetTabDictionaries) +
            L"  \x00B7  " + std::to_wstring(installedModels_.size()) + L" " +
            trW(uiLang_, installedModels_.size() == 1 ? StrId::SetModelSingular : StrId::SetModelPlural);
        p.drawVCentered(summary, ui::text::caption(), ui::insetRect(sumCard, 16.0f, 0.0f), br.muted.Get());
    }

    docHeight_ = page.bottom() + 18.0f;
    updateScrollBounds();

    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->PopAxisAlignedClip();

    p.drawScrollbar({ 0.0f, bodyTop, clientW_, bodyBottom }, scrollY_, maxScrollY_, docHeight_);

    // ---- 4) FOOTER BAR ----
    {
        float fy = clientH_ - kFooterH;
        rt->FillRectangle(D2D1::RectF(0.0f, fy, clientW_, clientH_), br.sidebar.Get());
        rt->DrawLine(D2D1::Point2F(0.0f, fy), D2D1::Point2F(clientW_, fy), br.div.Get(), 1.0f);

        ui::HStack foot({ kPadX, fy, clientW_ - kPadX, clientH_ }, 10.0f);
        if (step_ > 0) {
            std::wstring backLbl = trW(uiLang_, StrId::Back);
            RectF backR = foot.takeLeft(p.measureButtonW(backLbl, 86.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center);
            p.drawSecondaryBtn(backR, backLbl, isHov(HitKind::BackBtn));
            hits_.push_back({ backR, HitKind::BackBtn, -1, "", true });
        }

        std::wstring nextTxt = (step_ == 3) ? trW(uiLang_, StrId::OnbBtnStart) : trW(uiLang_, StrId::Next);
        RectF nextR = foot.takeRight(p.measureButtonW(nextTxt, step_ == 3 ? 168.0f : 108.0f, 20.0f),
                                     ui::kButtonLgH, ui::VAlign::Center);
        p.drawPrimaryBtn(nextR, nextTxt, isHov(HitKind::NextOrFinishBtn));
        hits_.push_back({ nextR, HitKind::NextOrFinishBtn, -1, "", true });

        if (step_ == 1 || step_ == 2) {
            std::wstring skipLbl = trW(uiLang_, StrId::SkipForNow);
            RectF skipR = foot.takeRight(p.measureButtonW(skipLbl, 102.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center);
            p.drawSecondaryBtn(skipR, skipLbl, isHov(HitKind::SkipBtn));
            hits_.push_back({ skipR, HitKind::SkipBtn, -1, "", true });
        }

        if (!statusNotice_.empty()) {
            p.drawVCentered(statusNotice_, ui::text::caption(), foot.takeRemaining(), br.accentTxt.Get());
        }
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
            ui::kRadiusInset, ui::kRadiusInset);
        rt->FillRoundedRectangle(drr, br.surface.Get());
        rt->DrawRoundedRectangle(drr, br.border.Get(), 1.0f);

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
                rt->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(ir.left, ir.top + 1.0f, ir.right, ir.bottom - 1.0f),
                                      ui::kRadiusControl, ui::kRadiusControl),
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
