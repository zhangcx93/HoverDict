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

bool UiTextFormats::init(IDWriteFactory* dwrite) {
    if (!dwrite) return false;
    if (title) return true;

    std::wstring displayFont = pickLatinFontFamily(dwrite, true);
    std::wstring latinFont = pickLatinFontFamily(dwrite, false);
    std::wstring cjkFont = pickCjkFontFamily(dwrite);

    createTextFormat(dwrite, displayFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD, 17.0f, false, 0.0f, title);
    createTextFormat(dwrite, latinFont.c_str(),   L"en-us", DWRITE_FONT_WEIGHT_NORMAL,    12.0f, false, 0.0f, subtitle);
    createTextFormat(dwrite, latinFont.c_str(),   L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD, 10.5f, false, 0.0f, section);
    createTextFormat(dwrite, displayFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.0f, false, 0.0f, cardTitle);
    createTextFormat(dwrite, latinFont.c_str(),   L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.5f, false, 0.0f, label);
    createTextFormat(dwrite, cjkFont.c_str(),     L"zh-cn", DWRITE_FONT_WEIGHT_NORMAL,    12.5f, false, 0.0f, body);
    createTextFormat(dwrite, cjkFont.c_str(),     L"zh-cn", DWRITE_FONT_WEIGHT_NORMAL,    12.5f, true,  17.5f, bodyWrap);
    createTextFormat(dwrite, latinFont.c_str(),   L"en-us", DWRITE_FONT_WEIGHT_NORMAL,    11.5f, true,  16.0f, smallWrap);
    createTextFormat(dwrite, latinFont.c_str(),   L"en-us", DWRITE_FONT_WEIGHT_NORMAL,    11.5f, false, 0.0f, smallNoWrap);
    createTextFormat(dwrite, latinFont.c_str(),   L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD, 11.5f, false, 0.0f, badge);
    createTextFormat(dwrite, displayFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD, 22.0f, false, 0.0f, bigMetric);

    applyEllipsisTrimming(dwrite, title.Get());
    applyEllipsisTrimming(dwrite, subtitle.Get());
    applyEllipsisTrimming(dwrite, cardTitle.Get());
    applyEllipsisTrimming(dwrite, body.Get());
    applyEllipsisTrimming(dwrite, smallNoWrap.Get());
    applyEllipsisTrimming(dwrite, badge.Get());
    return title != nullptr;
}

void UiTextFormats::reset() {
    title.Reset();
    subtitle.Reset();
    section.Reset();
    cardTitle.Reset();
    label.Reset();
    body.Reset();
    bodyWrap.Reset();
    smallWrap.Reset();
    smallNoWrap.Reset();
    badge.Reset();
    bigMetric.Reset();
}

// =============================================================================
// D2DSurface
// =============================================================================

bool D2DSurface::init() {
    if (!d2dFactory_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf()))) return false;
    }
    if (!dwrite_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) return false;
    }
    if (!formats_.init(dwrite_.Get())) return false;

    if (!rt_) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(d2dFactory_->CreateDCRenderTarget(&props, &rt_))) return false;
    }
    return true;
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

void D2DSurface::releaseTargetOnly() {
    rt_.Reset();
    if (backDc_) {
        if (backOldBmp_) { SelectObject(backDc_, backOldBmp_); backOldBmp_ = nullptr; }
        if (backBmp_) { DeleteObject(backBmp_); backBmp_ = nullptr; }
        DeleteDC(backDc_);
        backDc_ = nullptr;
    }
    backW_ = 0;
    backH_ = 0;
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

void UiBrushes::init(ID2D1RenderTarget* rt, const UiPalette& pal, bool dark) {
    rt->CreateSolidColorBrush(dark ? rgba(12, 14, 20) : rgba(236, 240, 248), &sidebar);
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
    rt->CreateSolidColorBrush(pal.segTrackBg, &segTrack);
    rt->CreateSolidColorBrush(pal.segActiveBg, &segActive);
    rt->CreateSolidColorBrush(pal.segActiveBorder, &segActiveBd);
    rt->CreateSolidColorBrush(pal.textPrimary, &primary);
    rt->CreateSolidColorBrush(pal.textSecondary, &sec);
    rt->CreateSolidColorBrush(pal.textMuted, &muted);
    rt->CreateSolidColorBrush(pal.textDisabled, &disabled);
    rt->CreateSolidColorBrush(pal.accent, &accent);
    rt->CreateSolidColorBrush(pal.accentHover, &accentHover);
    rt->CreateSolidColorBrush(pal.accentSoft, &accentSoft);
    rt->CreateSolidColorBrush(pal.accentBorder, &accentBd);
    rt->CreateSolidColorBrush(pal.accentText, &accentTxt);
    rt->CreateSolidColorBrush(pal.onAccent, &onAccent);
    rt->CreateSolidColorBrush(pal.success, &success);
    rt->CreateSolidColorBrush(pal.successSoft, &successSoft);
    rt->CreateSolidColorBrush(pal.warning, &warning);
    rt->CreateSolidColorBrush(pal.warningSoft, &warningSoft);
    rt->CreateSolidColorBrush(pal.danger, &danger);
    rt->CreateSolidColorBrush(pal.dangerSoft, &dangerSoft);
    rt->CreateSolidColorBrush(pal.lemmaBg, &lemmaBg);
    rt->CreateSolidColorBrush(pal.lemmaBorder, &lemmaBd);
    rt->CreateSolidColorBrush(pal.lemmaText, &lemmaTxt);
}

// =============================================================================
// UiPainter
// =============================================================================

float UiPainter::measureTextW(const std::wstring& text, IDWriteTextFormat* tf, float maxW) const {
    if (!dwrite || !tf || text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (SUCCEEDED(dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), tf, maxW, 24.0f, &tl)) && tl) {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        return std::ceil(tm.width);
    }
    return 0.0f;
}

float UiPainter::measureBadgeW(const std::wstring& text) const {
    float w = measureTextW(text, fmt.badge.Get(), 240.0f);
    return (w > 0.0f) ? (w + 14.0f) : 52.0f;
}

void UiPainter::drawText(const std::wstring& s, IDWriteTextFormat* tf, const D2D1_RECT_F& r, ID2D1Brush* b) const {
    if (!rt || !tf || s.empty()) return;
    rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), tf, r, b);
}

void UiPainter::drawCentered(const std::wstring& s, IDWriteTextFormat* tf, const RectF& r, ID2D1Brush* b) const {
    if (!rt || !tf || s.empty()) return;
    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), tf, D2D1::RectF(r.left, r.top, r.right, r.bottom), b);
    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
}

void UiPainter::drawVCentered(const std::wstring& s, IDWriteTextFormat* tf, const RectF& r, ID2D1Brush* b,
                              DWRITE_TEXT_ALIGNMENT align) const {
    if (!rt || !tf || s.empty()) return;
    tf->SetTextAlignment(align);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), tf, D2D1::RectF(r.left, r.top, r.right, r.bottom), b);
    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
}

void UiPainter::drawCard(const RectF& r, bool accentHighlight, float radius) const {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), radius, radius);
    rt->FillRoundedRectangle(rr, br.surface.Get());
    rt->DrawRoundedRectangle(rr, accentHighlight ? br.accentBd.Get() : br.border.Get(), accentHighlight ? 1.25f : 1.0f);
}

float UiPainter::drawPill(float x, float y, const std::wstring& text, ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg) const {
    float w = measureBadgeW(text);
    RectF pr{ x, y, x + w, y + 20.0f };
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(pr.left, pr.top, pr.right, pr.bottom), 5.0f, 5.0f);
    rt->FillRoundedRectangle(rr, bg);
    if (bd) rt->DrawRoundedRectangle(rr, bd, 0.75f);
    drawCentered(text, fmt.badge.Get(), pr, fg);
    return w;
}

void UiPainter::drawPrimaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled) const {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), kRadiusControl, kRadiusControl);
    rt->FillRoundedRectangle(rr, !enabled ? br.ctrl.Get() : (hovered ? br.accentHover.Get() : br.accent.Get()));
    drawCentered(text, fmt.badge.Get(), r, enabled ? br.onAccent.Get() : br.disabled.Get());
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
            bd = br.danger.Get();
            fg = br.danger.Get();
        } else {
            bg = accentTint ? br.accent.Get() : br.ctrlHover.Get();
            fg = accentTint ? br.onAccent.Get() : br.primary.Get();
        }
    }
    rt->FillRoundedRectangle(rr, bg);
    rt->DrawRoundedRectangle(rr, bd, 1.0f);
    drawCentered(text, fmt.badge.Get(), r, fg);
}

void UiPainter::drawInputFrame(const RectF& r, HWND editHwnd, const wchar_t* label,
                               bool enabled, const wchar_t* suffix) const {
    if (label && *label) {
        drawText(label, fmt.label.Get(), D2D1::RectF(r.left + 1.0f, r.top - 16.0f, r.right, r.top - 1.0f),
                 enabled ? br.sec.Get() : br.disabled.Get());
    }
    bool focused = (enabled && editHwnd && GetFocus() == editHwnd);
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), kRadiusControl, kRadiusControl);
    rt->FillRoundedRectangle(rr, enabled ? br.input.Get() : br.inputDisabled.Get());
    rt->DrawRoundedRectangle(rr, focused ? br.accent.Get() : (enabled ? br.inputBorder.Get() : br.div.Get()),
                             focused ? 1.5f : 1.0f);
    if (suffix && *suffix) {
        drawVCentered(suffix, fmt.smallNoWrap.Get(), { r.right - 34.0f, r.top, r.right - 10.0f, r.bottom },
                      br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
}

void UiPainter::drawToggle(const RectF& rowR, bool on, bool hovered, const wchar_t* title, const wchar_t* sub) const {
    float swW = 36.0f, swH = 20.0f;
    float swX = rowR.right - swW;
    float swY = rowR.top + (rowR.height() - swH) * 0.5f;

    if (sub && *sub) {
        drawText(title, fmt.body.Get(), D2D1::RectF(rowR.left, rowR.top, swX - 14.0f, rowR.top + 18.0f), br.primary.Get());
        drawText(sub, fmt.smallNoWrap.Get(), D2D1::RectF(rowR.left, rowR.top + 18.0f, swX - 14.0f, rowR.bottom + 2.0f), br.muted.Get());
    } else {
        drawVCentered(title, fmt.body.Get(), { rowR.left, rowR.top, swX - 14.0f, rowR.bottom }, br.primary.Get());
    }

    D2D1_ROUNDED_RECT track = D2D1::RoundedRect(D2D1::RectF(swX, swY, swX + swW, swY + swH), swH * 0.5f, swH * 0.5f);
    if (on) {
        rt->FillRoundedRectangle(track, hovered ? br.accentHover.Get() : br.accent.Get());
    } else {
        ComPtr<ID2D1SolidColorBrush> offTrack;
        rt->CreateSolidColorBrush(dark ? rgba(255, 255, 255, hovered ? 0.14f : 0.085f)
                                       : rgba(15, 23, 42, hovered ? 0.22f : 0.14f), &offTrack);
        rt->FillRoundedRectangle(track, offTrack.Get());
        rt->DrawRoundedRectangle(track, br.inputBorder.Get(), 0.75f);
    }

    float knobCx = on ? (swX + swW - 10.0f) : (swX + 10.0f);
    float knobCy = swY + swH * 0.5f;
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), 7.0f, 7.0f),
                    on ? br.onAccent.Get() : (dark ? br.sec.Get() : br.surface.Get()));
}

void UiPainter::drawPickerBox(const RectF& r, const wchar_t* label, const std::wstring& value,
                              const std::wstring& sub, bool open, bool hovered) const {
    if (label && *label) {
        drawText(label, fmt.label.Get(), D2D1::RectF(r.left + 1.0f, r.top - 17.0f, r.right, r.top - 2.0f), br.sec.Get());
    }
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), kRadiusControl, kRadiusControl);
    rt->FillRoundedRectangle(rr, (hovered && !open) ? br.ctrl.Get() : br.input.Get());
    rt->DrawRoundedRectangle(rr, open ? br.accent.Get() : br.inputBorder.Get(), open ? 1.5f : 1.0f);

    if (!sub.empty()) {
        drawText(value, fmt.badge.Get(), D2D1::RectF(r.left + 11.0f, r.top + 4.0f, r.right - 28.0f, r.top + 20.0f), br.primary.Get());
        drawText(sub, fmt.smallNoWrap.Get(), D2D1::RectF(r.left + 11.0f, r.top + 20.0f, r.right - 28.0f, r.bottom - 2.0f), br.muted.Get());
    } else {
        drawVCentered(value, fmt.body.Get(), { r.left + 11.0f, r.top, r.right - 28.0f, r.bottom }, br.primary.Get());
    }

    float cx = r.right - 15.0f;
    float cy = (r.top + r.bottom) * 0.5f;
    float dir = open ? -1.0f : 1.0f;
    rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 2.0f * dir), D2D1::Point2F(cx, cy + 2.0f * dir), br.muted.Get(), 1.5f);
    rt->DrawLine(D2D1::Point2F(cx, cy + 2.0f * dir), D2D1::Point2F(cx + 4.0f, cy - 2.0f * dir), br.muted.Get(), 1.5f);
}

void UiPainter::drawSegmented(const std::vector<SegmentItem>& items, int activeIdx,
                              const std::vector<std::wstring>& labels) const {
    if (items.empty() || items.size() != labels.size()) return;
    const RectF& firstR = items.front().rect;
    const RectF& lastR = items.back().rect;

    D2D1_ROUNDED_RECT track = D2D1::RoundedRect(
        D2D1::RectF(firstR.left - 3.0f, firstR.top - 3.0f, lastR.right + 3.0f, lastR.bottom + 3.0f),
        kRadiusControl, kRadiusControl);
    rt->FillRoundedRectangle(track, br.segTrack.Get());
    rt->DrawRoundedRectangle(track, br.div.Get(), 1.0f);

    for (size_t i = 0; i < items.size(); ++i) {
        bool sel = (static_cast<int>(i) == activeIdx);
        D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(
            D2D1::RectF(items[i].rect.left, items[i].rect.top, items[i].rect.right, items[i].rect.bottom), 6.0f, 6.0f);
        if (sel) {
            rt->FillRoundedRectangle(sr, br.segActive.Get());
            rt->DrawRoundedRectangle(sr, br.segActiveBd.Get(), 0.9f);
        } else if (items[i].hovered) {
            rt->FillRoundedRectangle(sr, br.ctrl.Get());
        }
        drawCentered(labels[i], fmt.badge.Get(), items[i].rect, sel ? br.primary.Get() : br.muted.Get());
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

} // namespace ui
} // namespace hoverdict
