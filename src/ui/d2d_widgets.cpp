#include "ui/d2d_widgets.h"
#include "common/utf8.h"

#include <commdlg.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

namespace {

void applyEllipsisTrimming(IDWriteFactory* dwrite, IDWriteTextFormat* fmt) {
    if (!dwrite || !fmt) return;
    ComPtr<IDWriteInlineObject> sign;
    if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(fmt, &sign)) && sign) {
        DWRITE_TRIMMING tr{};
        tr.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        fmt->SetTrimming(&tr, sign.Get());
    }
}

} // namespace

// =============================================================================
// Shared Win32 & formatting helpers
// =============================================================================

std::string getEditTextUtf8(HWND h) {
    if (!h) return {};
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len), L'\0');
    GetWindowTextW(h, buf.data(), len + 1);
    return trimAscii(wideToUtf8(buf));
}

void setEditTextUtf8(HWND h, const std::string& utf8) {
    if (!h) return;
    std::wstring w = utf8ToWide(utf8);
    SetWindowTextW(h, w.c_str());
}

std::string browseForFile(HWND owner, const wchar_t* filter, const wchar_t* title) {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrTitle = title;
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        return wideToUtf8(fileBuf);
    }
    return {};
}

uint64_t getFileSize64Utf8(const std::string& pathUtf8) {
    std::wstring w = resolvePathW(pathUtf8);
    if (w.empty()) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &fad)) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    LARGE_INTEGER li{};
    li.LowPart = fad.nFileSizeLow;
    li.HighPart = static_cast<LONG>(fad.nFileSizeHigh);
    return li.QuadPart > 0 ? static_cast<uint64_t>(li.QuadPart) : 0;
}

std::wstring formatVramEst(float gb) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"~%.1f GB VRAM", gb);
    return buf;
}

std::wstring formatSpeed(double bps) {
    if (bps <= 1.0) return L"";
    wchar_t buf[40]{};
    if (bps >= 1024.0 * 1024.0) {
        swprintf_s(buf, L"%.1f MB/s", bps / (1024.0 * 1024.0));
    } else {
        swprintf_s(buf, L"%.0f KB/s", bps / 1024.0);
    }
    return buf;
}

std::wstring formatDownloadsCompact(uint64_t dl) {
    wchar_t buf[32]{};
    if (dl >= 1000000ULL) swprintf_s(buf, L"%.1fM dl", dl / 1000000.0);
    else if (dl >= 1000ULL) swprintf_s(buf, L"%.0fK dl", dl / 1000.0);
    else swprintf_s(buf, L"%llu dl", static_cast<unsigned long long>(dl));
    return buf;
}

bool rectsOverlap(const RectF& a, const RectF& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

// =============================================================================
// UiTextFormats
// =============================================================================

bool UiTextFormats::init(IDWriteFactory* dwrite, UiLang uiLang) {
    if (!dwrite) return false;
    if (initialized_ && uiLang_ == uiLang) return true;

    ResolvedFontFamilies families = resolveFontFamilies(dwrite, uiLang);

    for (size_t r = 0; r < kTextRoleCount; ++r) {
        const TextRoleSpec& spec = kTextRoleSpecs[r];
        for (size_t w = 0; w < kTextWeightCount; ++w) {
            TextWeight weight = static_cast<TextWeight>(w);
            if (!createTextFormatForRole(dwrite, families, spec, weight,
                                         formats_[r][w], &metrics_[r][w])) {
                reset();
                return false;
            }
            if (spec.ellipsis) {
                applyEllipsisTrimming(dwrite, formats_[r][w].Get());
            }
        }
    }
    uiLang_ = uiLang;
    initialized_ = true;
    return true;
}

bool UiTextFormats::setUiLanguage(IDWriteFactory* dwrite, UiLang uiLang) {
    if (!dwrite) return false;
    if (initialized_ && uiLang_ == uiLang) return true;
    return init(dwrite, uiLang);
}

void UiTextFormats::reset() {
    for (auto& roleRow : formats_) {
        for (auto& slot : roleRow) {
            slot.Reset();
        }
    }
    initialized_ = false;
}

IDWriteTextFormat* UiTextFormats::get(TextRole role, TextWeight weight) const {
    size_t rIdx = static_cast<size_t>(role);
    size_t wIdx = static_cast<size_t>(weight);
    if (rIdx >= kTextRoleCount) rIdx = static_cast<size_t>(TextRole::Body);
    if (wIdx >= kTextWeightCount) wIdx = static_cast<size_t>(TextWeight::Regular);
    return formats_[rIdx][wIdx].Get();
}

const FontMetricsDip& UiTextFormats::metrics(TextRole role, TextWeight weight) const {
    size_t rIdx = static_cast<size_t>(role);
    size_t wIdx = static_cast<size_t>(weight);
    if (rIdx >= kTextRoleCount) rIdx = static_cast<size_t>(TextRole::Body);
    if (wIdx >= kTextWeightCount) wIdx = static_cast<size_t>(TextWeight::Regular);
    return metrics_[rIdx][wIdx];
}

// =============================================================================
// D2DSurface
// =============================================================================

bool D2DSurface::init(UiLang uiLang) {
    if (!d2dFactory_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf()))) return false;
    }
    if (!dwrite_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) return false;
    }
    if (!formats_.init(dwrite_.Get(), uiLang)) return false;

    if (!rt_) {
        if (!createUiDCRenderTarget(d2dFactory_.Get(), rt_)) return false;
    }
    return true;
}

bool D2DSurface::setUiLanguage(UiLang uiLang) {
    if (!dwrite_) return init(uiLang);
    return formats_.setUiLanguage(dwrite_.Get(), uiLang);
}

bool D2DSurface::ensureBackBuffer(int wPx, int hPx) {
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

bool D2DSurface::beginDraw(int wPx, int hPx, float dpiScale) {
    if ((!rt_ && !init()) || !ensureBackBuffer(wPx, hPx)) return false;
    RECT bindRc{ 0, 0, wPx, hPx };
    if (FAILED(rt_->BindDC(backDc_, &bindRc))) return false;
    rt_->SetDpi(96.0f * dpiScale, 96.0f * dpiScale);
    rt_->BeginDraw();
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    rt_->SetTransform(D2D1::Matrix3x2F::Identity());
    return true;
}

bool D2DSurface::endDrawAndBlit(HDC targetDc, int wPx, int hPx) {
    if (!rt_) return false;
    HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        releaseTargetOnly();
        return false;
    }
    if (targetDc && backDc_) {
        BitBlt(targetDc, 0, 0, wPx, hPx, backDc_, 0, 0, SRCCOPY);
    }
    return SUCCEEDED(hr);
}

void D2DSurface::releaseBackBuffer() {
    if (backDc_) {
        if (backOldBmp_) { SelectObject(backDc_, backOldBmp_); backOldBmp_ = nullptr; }
        if (backBmp_) { DeleteObject(backBmp_); backBmp_ = nullptr; }
        DeleteDC(backDc_);
        backDc_ = nullptr;
    }
    backW_ = 0;
    backH_ = 0;
}

void D2DSurface::releaseTargetOnly() {
    rt_.Reset();
    releaseBackBuffer();
}

void D2DSurface::release() {
    releaseTargetOnly();
    formats_.reset();
    dwrite_.Reset();
    d2dFactory_.Reset();
}

// =============================================================================
// UiBrushes
// =============================================================================

void UiBrushes::init(ID2D1RenderTarget* rt, const UiPalette& pal, bool) {
    rt->CreateSolidColorBrush(pal.canvasBg, &canvas);
    rt->CreateSolidColorBrush(pal.sidebarBg, &sidebar);
    rt->CreateSolidColorBrush(pal.surface, &surface);
    rt->CreateSolidColorBrush(pal.surfaceBorder, &border);
    rt->CreateSolidColorBrush(pal.divider, &div);
    rt->CreateSolidColorBrush(pal.insetBg, &inset);
    rt->CreateSolidColorBrush(pal.insetBorder, &insetBorder);
    rt->CreateSolidColorBrush(pal.inputBg, &input);
    rt->CreateSolidColorBrush(pal.inputBgDisabled, &inputDisabled);
    rt->CreateSolidColorBrush(pal.inputBorder, &inputBorder);
    rt->CreateSolidColorBrush(pal.controlBg, &ctrl);
    rt->CreateSolidColorBrush(pal.controlHover, &ctrlHover);
    rt->CreateSolidColorBrush(pal.controlPressed, &ctrlPressed);
    rt->CreateSolidColorBrush(pal.toggleOffBg, &toggleOff);
    rt->CreateSolidColorBrush(pal.toggleOffHoverBg, &toggleOffHover);
    rt->CreateSolidColorBrush(pal.segTrackBg, &segTrack);
    rt->CreateSolidColorBrush(pal.segActiveBg, &segActive);
    rt->CreateSolidColorBrush(pal.segActiveBorder, &segActiveBd);
    rt->CreateSolidColorBrush(pal.textPrimary, &primary);
    rt->CreateSolidColorBrush(pal.textSecondary, &sec);
    rt->CreateSolidColorBrush(pal.textMuted, &muted);
    rt->CreateSolidColorBrush(pal.textDisabled, &disabled);
    rt->CreateSolidColorBrush(pal.accent, &accent);
    rt->CreateSolidColorBrush(pal.accentHover, &accentHover);
    rt->CreateSolidColorBrush(pal.accentPressed, &accentPressed);
    rt->CreateSolidColorBrush(pal.accentSoft, &accentSoft);
    rt->CreateSolidColorBrush(pal.accentBorder, &accentBd);
    rt->CreateSolidColorBrush(pal.accentText, &accentTxt);
    rt->CreateSolidColorBrush(pal.accentGlow, &accentGlow);
    rt->CreateSolidColorBrush(pal.onAccent, &onAccent);
    rt->CreateSolidColorBrush(pal.success, &success);
    rt->CreateSolidColorBrush(pal.successSoft, &successSoft);
    rt->CreateSolidColorBrush(pal.successBorder, &successBd);
    rt->CreateSolidColorBrush(pal.warning, &warning);
    rt->CreateSolidColorBrush(pal.warningSoft, &warningSoft);
    rt->CreateSolidColorBrush(pal.warningBorder, &warningBd);
    rt->CreateSolidColorBrush(pal.danger, &danger);
    rt->CreateSolidColorBrush(pal.dangerSoft, &dangerSoft);
    rt->CreateSolidColorBrush(pal.dangerBorder, &dangerBd);
    rt->CreateSolidColorBrush(pal.lemmaBg, &lemmaBg);
    rt->CreateSolidColorBrush(pal.lemmaBorder, &lemmaBd);
    rt->CreateSolidColorBrush(pal.lemmaText, &lemmaTxt);
    rt->CreateSolidColorBrush(pal.tagBg, &tagBg);
    rt->CreateSolidColorBrush(pal.tagBorder, &tagBd);
    rt->CreateSolidColorBrush(pal.scrollThumb, &scrollThumb);
}

// =============================================================================
// UiPainter
// =============================================================================

float UiPainter::measureTextW(const std::wstring& text, TextStyle style, float maxW) const {
    IDWriteTextFormat* tf = fmt.get(style);
    if (!dwrite || !tf || text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (SUCCEEDED(dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), tf,
                                           std::max(1.0f, maxW), 40.0f, &tl)) && tl) {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        return std::ceil(tm.width);
    }
    return 0.0f;
}

float UiPainter::measureTextH(const std::wstring& text, TextStyle style, float maxW) const {
    IDWriteTextFormat* tf = fmt.get(style);
    if (!dwrite || !tf || text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (SUCCEEDED(dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), tf,
                                           std::max(1.0f, maxW), 600.0f, &tl)) && tl) {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        return std::ceil(tm.height);
    }
    return fmt.metrics(style).lineHeight;
}

float UiPainter::measureBadgeW(const std::wstring& text) const {
    IDWriteTextFormat* tf = fmt.get(text::badge());
    if (!dwrite || !tf || text.empty()) return 48.0f;
    constexpr float kMaxW = 260.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (SUCCEEDED(dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), tf,
                                           kMaxW, 40.0f, &tl)) && tl) {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        float w = tm.width;
        DWRITE_OVERHANG_METRICS oh{};
        if (tm.lineCount == 1 && SUCCEEDED(tl->GetOverhangMetrics(&oh)) && oh.left <= 0.5f && oh.right <= 0.5f) {
            float inkW = kMaxW + oh.right + oh.left;
            if (inkW > 0.5f && inkW < w) {
                // Trim asymmetric glyph whitespace (e.g. CJK fullwidth closing parens) safely.
                w = std::max(inkW, tm.width * 0.72f);
            }
        }
        return (w > 0.0f) ? (std::ceil(w) + 14.0f) : 48.0f;
    }
    return 48.0f;
}

float UiPainter::measureButtonW(const std::wstring& text, float minW, float padX) const {
    float w = measureTextW(text, text::controlLabel(), 420.0f);
    return std::max(minW, std::ceil(w + padX * 2.0f));
}

void UiPainter::drawText(const std::wstring& s, TextStyle style, const D2D1_RECT_F& r, ID2D1Brush* b) const {
    IDWriteTextFormat* tf = fmt.get(style);
    if (!rt || !tf || s.empty()) return;
    rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), tf, r, b);
}

void UiPainter::drawCentered(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b) const {
    drawVCentered(s, style, r, b, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void UiPainter::drawVCentered(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b,
                              DWRITE_TEXT_ALIGNMENT align) const {
    IDWriteTextFormat* tf = fmt.get(style);
    if (!rt || !tf || s.empty() || r.width() <= 0.5f || r.height() <= 0.5f) return;

    if (!dwrite) {
        tf->SetTextAlignment(align);
        tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), tf, D2D1::RectF(r.left, r.top, r.right, r.bottom), b);
        tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        return;
    }

    const TextRoleSpec& spec = textRoleSpec(style.role);
    const FontMetricsDip& fm = fmt.metrics(style);
    const float maxW = std::max(1.0f, r.width());
    const float maxH = spec.wrap ? std::max(fm.lineHeight, r.height()) : std::max(fm.lineHeight + 4.0f, r.height());

    ComPtr<IDWriteTextLayout> tl;
    if (FAILED(dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), tf, maxW, maxH, &tl)) || !tl) {
        return;
    }
    tl->SetTextAlignment(align);

    float originX = r.left;
    float originY = r.top;
    if (!spec.wrap) {
        // True cap-height optical centering: places uppercase/CJK visual midline exactly on rect centerline.
        float opticalMid = fm.opticalMidOffset;
        DWRITE_LINE_METRICS lm{};
        UINT32 cnt = 0;
        if (SUCCEEDED(tl->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) {
            opticalMid = lm.baseline - fm.capHeight * 0.5f;
        }
        originY = (r.top + r.bottom) * 0.5f - opticalMid;

        // True horizontal ink centering for centered single-line labels (badges, buttons, step circles):
        // compensates for asymmetric glyph sidebearings such as CJK fullwidth punctuation or narrow digits.
        if (align == DWRITE_TEXT_ALIGNMENT_CENTER) {
            DWRITE_TEXT_METRICS tm{};
            DWRITE_OVERHANG_METRICS oh{};
            if (SUCCEEDED(tl->GetMetrics(&tm)) && tm.lineCount == 1 &&
                SUCCEEDED(tl->GetOverhangMetrics(&oh)) && oh.left <= 0.5f && oh.right <= 0.5f) {
                float inkLeft = -oh.left;
                float inkRight = maxW + oh.right;
                if (inkRight > inkLeft + 0.5f) {
                    float delta = (oh.right - oh.left) * 0.5f;
                    delta = std::max(-8.0f, std::min(8.0f, delta));
                    originX = r.left - delta;
                }
            }
        }
    } else {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        originY = r.top + (r.height() - tm.height) * 0.5f;
    }

    rt->DrawTextLayout(D2D1::Point2F(originX, originY), tl.Get(), b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void UiPainter::drawAtBaseline(const std::wstring& s, TextStyle style, float x, float baselineY,
                               float maxW, ID2D1Brush* b,
                               DWRITE_TEXT_ALIGNMENT align) const {
    IDWriteTextFormat* tf = fmt.get(style);
    if (!rt || !dwrite || !tf || s.empty() || maxW <= 0.5f) return;

    const FontMetricsDip& fm = fmt.metrics(style);
    ComPtr<IDWriteTextLayout> tl;
    if (FAILED(dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), tf,
                                        std::max(1.0f, maxW), fm.lineHeight + 8.0f, &tl)) || !tl) {
        return;
    }
    tl->SetTextAlignment(align);

    float base = fm.baseline;
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    if (SUCCEEDED(tl->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) {
        base = lm.baseline;
    }
    rt->DrawTextLayout(D2D1::Point2F(x, baselineY - base), tl.Get(), b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void UiPainter::drawHeaderBrand(const RectF& titleBarRect,
                                const std::wstring& title,
                                const std::wstring& subtitle,
                                float dpiScale,
                                bool windowActive,
                                float leftPad) const {
    if (!rt) return;
    constexpr float kIconSz = 20.0f;
    const float midY = (titleBarRect.top + titleBarRect.bottom) * 0.5f;
    RectF iconR{
        titleBarRect.left + leftPad,
        midY - kIconSz * 0.5f,
        titleBarRect.left + leftPad + kIconSz,
        midY + kIconSz * 0.5f
    };
    drawAppIcon(rt, iconR, dpiScale, windowActive ? 1.0f : 0.62f);

    const TextStyle titleStyle = text::cardTitle();
    const FontMetricsDip& tfm = fmt.metrics(titleStyle);
    const float titleBaselineY = midY + tfm.capHeight * 0.5f;

    float tx = iconR.right + 9.0f;
    float maxRight = std::max(tx + 20.0f, titleBarRect.right - 8.0f);
    float titleW = measureTextW(title, titleStyle, maxRight - tx);
    drawAtBaseline(title, titleStyle, tx, titleBaselineY, maxRight - tx,
                   windowActive ? br.primary.Get() : br.muted.Get());

    if (!subtitle.empty()) {
        float subX = tx + titleW + 7.0f;
        if (subX + 24.0f < maxRight) {
            drawAtBaseline(subtitle, text::caption(), subX, titleBaselineY,
                           maxRight - subX, br.muted.Get());
        }
    }
}

void UiPainter::drawSectionLabel(const RectF& r, const std::wstring& text, bool accentTint) const {
    drawVCentered(text, text::section(), r, accentTint ? br.accentTxt.Get() : br.muted.Get());
}

void UiPainter::drawCard(const RectF& r, bool accentHighlight, float radius) const {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), radius, radius);
    rt->FillRoundedRectangle(rr, br.surface.Get());
    rt->DrawRoundedRectangle(rr, accentHighlight ? br.accentBd.Get() : br.border.Get(),
                             accentHighlight ? 1.25f : 1.0f);
}

float UiPainter::drawPill(float x, float y, const std::wstring& text, ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg,
                          float height) const {
    float w = measureBadgeW(text);
    RectF pr{ x, y, x + w, y + height };
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(pr.left, pr.top, pr.right, pr.bottom), kRadiusPill, kRadiusPill);
    rt->FillRoundedRectangle(rr, bg);
    if (bd) rt->DrawRoundedRectangle(rr, bd, 0.75f);
    drawCentered(text, text::badge(), pr, fg);
    return w;
}

float UiPainter::drawPillCenteredY(float x, float midY, const std::wstring& text,
                                   ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg,
                                   float height) const {
    return drawPill(x, std::round((midY - height * 0.5f) * 2.0f) * 0.5f, text, bg, bd, fg, height);
}

void UiPainter::drawPrimaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled) const {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), kRadiusControl, kRadiusControl);
    if (!enabled) {
        rt->FillRoundedRectangle(rr, br.ctrl.Get());
        rt->DrawRoundedRectangle(rr, br.border.Get(), 1.0f);
        drawCentered(text, text::controlLabel(), r, br.disabled.Get());
        return;
    }
    rt->FillRoundedRectangle(rr, hovered ? br.accentHover.Get() : br.accent.Get());
    drawCentered(text, text::controlLabel(), r, br.onAccent.Get());
}

void UiPainter::drawSecondaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled,
                                 bool dangerHover, bool accentTint) const {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), kRadiusControl, kRadiusControl);
    ID2D1Brush* bg = accentTint ? br.accentSoft.Get() : br.ctrl.Get();
    ID2D1Brush* bd = accentTint ? br.accentBd.Get() : br.border.Get();
    ID2D1Brush* fg = accentTint ? br.accentTxt.Get() : br.primary.Get();
    if (!enabled) {
        bg = br.inset.Get();
        bd = br.div.Get();
        fg = br.disabled.Get();
    } else if (hovered) {
        if (dangerHover) {
            bg = br.dangerSoft.Get();
            bd = br.dangerBd.Get();
            fg = br.danger.Get();
        } else {
            bg = accentTint ? br.accent.Get() : br.ctrlHover.Get();
            bd = accentTint ? br.accent.Get() : br.inputBorder.Get();
            fg = accentTint ? br.onAccent.Get() : br.primary.Get();
        }
    }
    rt->FillRoundedRectangle(rr, bg);
    rt->DrawRoundedRectangle(rr, bd, 1.0f);
    drawCentered(text, text::controlLabel(), r, fg);
}

void UiPainter::drawLabeledInput(const LabeledField& field, HWND editHwnd, const wchar_t* label,
                                 bool enabled, const wchar_t* suffix) const {
    if (label && *label && !field.label.empty()) {
        drawVCentered(label, text::fieldLabel(), field.label,
                      enabled ? br.sec.Get() : br.disabled.Get());
    }
    drawInputFrame(field.control, editHwnd, nullptr, enabled, suffix);
}

void UiPainter::drawInputFrame(const RectF& r, HWND editHwnd, const wchar_t* label,
                               bool enabled, const wchar_t* suffix) const {
    if (label && *label) {
        RectF lblR{ r.left, r.top - kLabelGap - kLabelH, r.right, r.top - kLabelGap };
        drawVCentered(label, text::fieldLabel(), lblR,
                      enabled ? br.sec.Get() : br.disabled.Get());
    }
    bool focused = (enabled && editHwnd && GetFocus() == editHwnd);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), kRadiusControl, kRadiusControl);
    rt->FillRoundedRectangle(rr, enabled ? br.input.Get() : br.inputDisabled.Get());
    rt->DrawRoundedRectangle(rr, focused ? br.accent.Get() : (enabled ? br.inputBorder.Get() : br.div.Get()),
                             focused ? 1.5f : 1.0f);
    if (suffix && *suffix) {
        drawVCentered(suffix, text::caption(), { r.right - 34.0f, r.top, r.right - 10.0f, r.bottom },
                      br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
}

void UiPainter::drawToggle(const RectF& rowR, bool on, bool hovered, const wchar_t* title, const wchar_t* sub) const {
    constexpr float swW = 38.0f;
    constexpr float swH = 20.0f;
    HStack row(rowR, 14.0f);
    RectF swR = row.takeRight(swW, swH, VAlign::Center);
    RectF txtR = row.takeRemaining();

    if (sub && *sub) {
        TwoLineSlot lines = layoutTwoLines(txtR, 18.0f, 16.0f, 2.0f);
        drawVCentered(title, text::body(), lines.line1, br.primary.Get());
        drawVCentered(sub, text::caption(), lines.line2, br.muted.Get());
    } else {
        drawVCentered(title, text::body(), txtR, br.primary.Get());
    }

    D2D1_ROUNDED_RECT track = D2D1::RoundedRect(
        D2D1::RectF(swR.left, swR.top, swR.right, swR.bottom), swH * 0.5f, swH * 0.5f);
    if (on) {
        rt->FillRoundedRectangle(track, hovered ? br.accentHover.Get() : br.accent.Get());
    } else {
        rt->FillRoundedRectangle(track, hovered ? br.toggleOffHover.Get() : br.toggleOff.Get());
        rt->DrawRoundedRectangle(track, br.inputBorder.Get(), 0.75f);
    }

    float knobCx = on ? (swR.right - 10.0f) : (swR.left + 10.0f);
    float knobCy = (swR.top + swR.bottom) * 0.5f;
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), 7.0f, 7.0f),
                    on ? br.onAccent.Get() : (dark ? br.sec.Get() : br.surface.Get()));
}

void UiPainter::drawLabeledPicker(const LabeledField& field, const wchar_t* label, const std::wstring& value,
                                  const std::wstring& sub, bool open, bool hovered) const {
    if (label && *label && !field.label.empty()) {
        drawVCentered(label, text::fieldLabel(), field.label, br.sec.Get());
    }
    drawPickerBox(field.control, nullptr, value, sub, open, hovered);
}

void UiPainter::drawPickerBox(const RectF& r, const wchar_t* label, const std::wstring& value,
                              const std::wstring& sub, bool open, bool hovered) const {
    if (label && *label) {
        RectF lblR{ r.left, r.top - kLabelGap - kLabelH, r.right, r.top - kLabelGap };
        drawVCentered(label, text::fieldLabel(), lblR, br.sec.Get());
    }
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), kRadiusControl, kRadiusControl);
    rt->FillRoundedRectangle(rr, (hovered && !open) ? br.ctrl.Get() : br.input.Get());
    rt->DrawRoundedRectangle(rr, open ? br.accent.Get() : br.inputBorder.Get(), open ? 1.5f : 1.0f);

    RectF textBox{ r.left + 12.0f, r.top, r.right - 30.0f, r.bottom };
    if (!sub.empty()) {
        TwoLineSlot lines = layoutTwoLines(textBox, 17.0f, 15.0f, 2.0f);
        drawVCentered(value, text::caption(true), lines.line1, br.primary.Get());
        drawVCentered(sub, text::caption(), lines.line2, br.muted.Get());
    } else {
        drawVCentered(value, text::body(), textBox, br.primary.Get());
    }

    float cx = r.right - 15.0f;
    float cy = (r.top + r.bottom) * 0.5f;
    float dir = open ? -1.0f : 1.0f;
    rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 2.0f * dir), D2D1::Point2F(cx, cy + 2.0f * dir), br.muted.Get(), 1.4f);
    rt->DrawLine(D2D1::Point2F(cx, cy + 2.0f * dir), D2D1::Point2F(cx + 4.0f, cy - 2.0f * dir), br.muted.Get(), 1.4f);
}

void UiPainter::drawSegmented(const std::vector<SegmentItem>& items, int activeIdx,
                              const std::vector<std::wstring>& labels) const {
    if (items.empty() || items.size() != labels.size()) return;
    const RectF& firstR = items.front().rect;
    const RectF& lastR = items.back().rect;

    D2D1_ROUNDED_RECT track = D2D1::RoundedRect(
        D2D1::RectF(firstR.left - kSegInset, firstR.top - kSegInset,
                    lastR.right + kSegInset, lastR.bottom + kSegInset),
        kRadiusControl, kRadiusControl);
    rt->FillRoundedRectangle(track, br.segTrack.Get());
    rt->DrawRoundedRectangle(track, br.border.Get(), 0.75f);

    for (size_t i = 0; i < items.size(); ++i) {
        bool sel = (static_cast<int>(i) == activeIdx);
        D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(
            D2D1::RectF(items[i].rect.left, items[i].rect.top, items[i].rect.right, items[i].rect.bottom),
            kRadiusSegThumb, kRadiusSegThumb);
        if (sel) {
            rt->FillRoundedRectangle(sr, br.segActive.Get());
            rt->DrawRoundedRectangle(sr, br.segActiveBd.Get(), 0.85f);
        } else if (items[i].hovered) {
            rt->FillRoundedRectangle(sr, br.ctrlHover.Get());
        }
        drawCentered(labels[i], text::kSegmentItem(sel), items[i].rect,
                     sel ? br.primary.Get() : br.muted.Get());
    }
}

void UiPainter::drawMeterDots(float x, float y, int filled, int total, ID2D1Brush* activeBr) const {
    for (int i = 0; i < total; ++i) {
        D2D1_ROUNDED_RECT b = D2D1::RoundedRect(
            D2D1::RectF(x + i * 7.5f, y, x + i * 7.5f + 5.0f, y + 5.0f), 2.5f, 2.5f);
        rt->FillRoundedRectangle(b, (i < filled) ? activeBr : br.div.Get());
    }
}

void UiPainter::drawProgressBar(const RectF& r, float frac) const {
    frac = std::max(0.0f, std::min(1.0f, frac));
    float rad = r.height() * 0.5f;
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), rad, rad), br.segTrack.Get());
    float fw = std::max(r.height(), r.width() * frac);
    if (frac > 0.005f) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, r.top, std::min(r.right, r.left + fw), r.bottom), rad, rad), br.accent.Get());
    }
}

void UiPainter::drawScrollbar(const RectF& viewportRect, float scrollY, float maxScrollY, float contentH) const {
    if (!rt || maxScrollY <= 1.0f) return;
    float viewH = std::max(1.0f, viewportRect.height());
    float trackTop = viewportRect.top + 8.0f;
    float trackH = std::max(24.0f, viewH - 16.0f);
    float denom = std::max(viewH, contentH);
    float thumbH = std::max(28.0f, trackH * (viewH / denom));
    float thumbY = trackTop + (scrollY / maxScrollY) * (trackH - thumbH);
    rt->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(viewportRect.right - 7.5f, thumbY, viewportRect.right - 3.5f, thumbY + thumbH), 2.0f, 2.0f),
        br.scrollThumb.Get());
}

} // namespace ui
} // namespace hoverdict
