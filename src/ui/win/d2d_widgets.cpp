#include "ui/win/d2d_widgets.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <commdlg.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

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
    return GetOpenFileNameW(&ofn) ? wideToUtf8(fileBuf) : std::string{};
}

uint64_t getFileSize64Utf8(const std::string& pathUtf8) {
    return getFileSize64W(resolvePathW(pathUtf8));
}

std::wstring formatVramEst(float gb) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"~%.1f GB VRAM", gb);
    return buf;
}

std::wstring formatSpeed(double bps) {
    if (bps <= 1.0) return L"";
    wchar_t buf[40]{};
    if (bps >= 1024.0 * 1024.0) swprintf_s(buf, L"%.1f MB/s", bps / (1024.0 * 1024.0));
    else swprintf_s(buf, L"%.0f KB/s", bps / 1024.0);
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
// UiBrushes
// =============================================================================

void UiBrushes::init(ID2D1RenderTarget* rt, const UiPalette& pal) {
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
    rt->CreateSolidColorBrush(pal.accentSoft, &accentSoft);
    rt->CreateSolidColorBrush(pal.accentBorder, &accentBd);
    rt->CreateSolidColorBrush(pal.accentText, &accentTxt);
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
    rt->CreateSolidColorBrush(pal.hlText, &hlTxt);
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
            if (inkW > 0.5f && inkW < w) w = std::max(inkW, tm.width * 0.72f);
        }
        return (w > 0.0f) ? (std::ceil(w) + 14.0f) : 48.0f;
    }
    return 48.0f;
}

float UiPainter::measureButtonW(const std::wstring& text, float minW, float padX) const {
    return std::max(minW, std::ceil(measureTextW(text, text::controlLabel(), 420.0f) + padX * 2.0f));
}

void UiPainter::drawBox(const RectF& r, float radius, ID2D1Brush* fill,
                        ID2D1Brush* border, float strokeW) const {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), radius, radius);
    if (fill) rt->FillRoundedRectangle(rr, fill);
    if (border) rt->DrawRoundedRectangle(rr, border, strokeW);
}

ID2D1Brush* UiPainter::statusBrush(int level) const {
    if (level == 1) return br.success.Get();
    if (level == 2) return br.danger.Get();
    return br.muted.Get();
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
    if (FAILED(dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), tf, maxW, maxH, &tl)) || !tl) return;
    tl->SetTextAlignment(align);

    float originX = r.left, originY = r.top;
    if (!spec.wrap) {
        float opticalMid = fm.opticalMidOffset;
        DWRITE_LINE_METRICS lm{};
        UINT32 cnt = 0;
        if (SUCCEEDED(tl->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) opticalMid = lm.baseline - fm.capHeight * 0.5f;
        originY = (r.top + r.bottom) * 0.5f - opticalMid;

        if (align == DWRITE_TEXT_ALIGNMENT_CENTER) {
            DWRITE_TEXT_METRICS tm{};
            DWRITE_OVERHANG_METRICS oh{};
            if (SUCCEEDED(tl->GetMetrics(&tm)) && tm.lineCount == 1 &&
                SUCCEEDED(tl->GetOverhangMetrics(&oh)) && oh.left <= 0.5f && oh.right <= 0.5f &&
                (maxW + oh.right) > (-oh.left + 0.5f)) {
                originX = r.left - std::max(-8.0f, std::min(8.0f, (oh.right - oh.left) * 0.5f));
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
                               float maxW, ID2D1Brush* b, DWRITE_TEXT_ALIGNMENT align) const {
    IDWriteTextFormat* tf = fmt.get(style);
    if (!rt || !dwrite || !tf || s.empty() || maxW <= 0.5f) return;

    const FontMetricsDip& fm = fmt.metrics(style);
    ComPtr<IDWriteTextLayout> tl;
    if (FAILED(dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), tf,
                                        std::max(1.0f, maxW), fm.lineHeight + 8.0f, &tl)) || !tl) return;
    tl->SetTextAlignment(align);
    float base = fm.baseline;
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    if (SUCCEEDED(tl->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) base = lm.baseline;
    rt->DrawTextLayout(D2D1::Point2F(x, baselineY - base), tl.Get(), b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void UiPainter::drawHeaderBrand(const RectF& titleBarRect, const std::wstring& title,
                                const std::wstring& subtitle, float dpiScale,
                                bool windowActive, float leftPad) const {
    if (!rt) return;
    constexpr float kIconSz = 20.0f;
    const float midY = (titleBarRect.top + titleBarRect.bottom) * 0.5f;
    RectF iconR{ titleBarRect.left + leftPad, midY - kIconSz * 0.5f,
                 titleBarRect.left + leftPad + kIconSz, midY + kIconSz * 0.5f };
    drawAppIcon(rt, iconR, dpiScale, windowActive ? 1.0f : 0.62f);

    const TextStyle titleStyle = text::cardTitle();
    const float titleBaselineY = midY + fmt.metrics(titleStyle).capHeight * 0.5f;
    float tx = iconR.right + 9.0f;
    float maxRight = std::max(tx + 20.0f, titleBarRect.right - 8.0f);
    float titleW = measureTextW(title, titleStyle, maxRight - tx);
    drawAtBaseline(title, titleStyle, tx, titleBaselineY, maxRight - tx,
                   windowActive ? br.primary.Get() : br.muted.Get());

    if (!subtitle.empty()) {
        float subX = tx + titleW + 7.0f;
        if (subX + 24.0f < maxRight) {
            drawAtBaseline(subtitle, text::caption(), subX, titleBaselineY, maxRight - subX, br.muted.Get());
        }
    }
}

void UiPainter::drawSectionLabel(const RectF& r, const std::wstring& text, bool accentTint) const {
    drawVCentered(text, text::section(), r, accentTint ? br.accentTxt.Get() : br.muted.Get());
}

void UiPainter::drawCard(const RectF& r, bool accentHighlight, float radius) const {
    drawBox(r, radius, br.surface.Get(), accentHighlight ? br.accentBd.Get() : br.border.Get(),
            accentHighlight ? 1.25f : 1.0f);
}

float UiPainter::drawPillCenteredY(float x, float midY, const std::wstring& text,
                                   ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg, float height) const {
    float w = measureBadgeW(text);
    float y = std::round((midY - height * 0.5f) * 2.0f) * 0.5f;
    RectF pr{ x, y, x + w, y + height };
    drawBox(pr, kRadiusPill, bg, bd, 0.75f);
    drawCentered(text, text::badge(), pr, fg);
    return w;
}

void UiPainter::drawPrimaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled) const {
    if (!enabled) {
        drawBox(r, kRadiusControl, br.ctrl.Get(), br.border.Get());
        drawCentered(text, text::controlLabel(), r, br.disabled.Get());
        return;
    }
    drawBox(r, kRadiusControl, hovered ? br.accentHover.Get() : br.accent.Get());
    drawCentered(text, text::controlLabel(), r, br.onAccent.Get());
}

void UiPainter::drawSecondaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled,
                                 bool dangerHover, bool accentTint) const {
    ID2D1Brush* bg = accentTint ? br.accentSoft.Get() : br.ctrl.Get();
    ID2D1Brush* bd = accentTint ? br.accentBd.Get() : br.border.Get();
    ID2D1Brush* fg = accentTint ? br.accentTxt.Get() : br.primary.Get();
    if (!enabled) {
        bg = br.inset.Get(); bd = br.div.Get(); fg = br.disabled.Get();
    } else if (hovered) {
        if (dangerHover) {
            bg = br.dangerSoft.Get(); bd = br.dangerBd.Get(); fg = br.danger.Get();
        } else {
            bg = accentTint ? br.accent.Get() : br.ctrlHover.Get();
            bd = accentTint ? br.accent.Get() : br.inputBorder.Get();
            fg = accentTint ? br.onAccent.Get() : br.primary.Get();
        }
    }
    drawBox(r, kRadiusControl, bg, bd);
    drawCentered(text, text::controlLabel(), r, fg);
}

void UiPainter::drawLabeledInput(const LabeledField& field, HWND editHwnd, const wchar_t* label,
                                 bool enabled, const wchar_t* suffix) const {
    if (label && *label && !field.label.empty()) {
        drawVCentered(label, text::fieldLabel(), field.label, enabled ? br.sec.Get() : br.disabled.Get());
    }
    drawInputFrame(field.control, editHwnd, nullptr, enabled, suffix);
}

void UiPainter::drawInputFrame(const RectF& r, HWND editHwnd, const wchar_t* label,
                               bool enabled, const wchar_t* suffix) const {
    if (label && *label) {
        drawVCentered(label, text::fieldLabel(), { r.left, r.top - kLabelGap - kLabelH, r.right, r.top - kLabelGap },
                      enabled ? br.sec.Get() : br.disabled.Get());
    }
    bool focused = (enabled && editHwnd && GetFocus() == editHwnd);
    drawBox(r, kRadiusControl, enabled ? br.input.Get() : br.inputDisabled.Get(),
            focused ? br.accent.Get() : (enabled ? br.inputBorder.Get() : br.div.Get()),
            focused ? 1.5f : 1.0f);
    if (suffix && *suffix) {
        drawVCentered(suffix, text::caption(), { r.right - 34.0f, r.top, r.right - 10.0f, r.bottom },
                      br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
}

void UiPainter::drawToggle(const RectF& rowR, bool on, bool hovered, const wchar_t* title, const wchar_t* sub) const {
    constexpr float swW = 38.0f, swH = 20.0f;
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

    drawBox(swR, swH * 0.5f,
            on ? (hovered ? br.accentHover.Get() : br.accent.Get())
               : (hovered ? br.toggleOffHover.Get() : br.toggleOff.Get()),
            on ? nullptr : br.inputBorder.Get(), 0.75f);

    float knobCx = on ? (swR.right - 10.0f) : (swR.left + 10.0f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, (swR.top + swR.bottom) * 0.5f), 7.0f, 7.0f),
                    on ? br.onAccent.Get() : (dark ? br.sec.Get() : br.surface.Get()));
}

void UiPainter::drawLabeledPicker(const LabeledField& field, const wchar_t* label, const std::wstring& value,
                                  const std::wstring& sub, bool open, bool hovered) const {
    if (label && *label && !field.label.empty()) drawVCentered(label, text::fieldLabel(), field.label, br.sec.Get());
    drawPickerBox(field.control, nullptr, value, sub, open, hovered);
}

void UiPainter::drawPickerBox(const RectF& r, const wchar_t* label, const std::wstring& value,
                              const std::wstring& sub, bool open, bool hovered) const {
    if (label && *label) {
        drawVCentered(label, text::fieldLabel(), { r.left, r.top - kLabelGap - kLabelH, r.right, r.top - kLabelGap },
                      br.sec.Get());
    }
    drawBox(r, kRadiusControl, (hovered && !open) ? br.ctrl.Get() : br.input.Get(),
            open ? br.accent.Get() : br.inputBorder.Get(), open ? 1.5f : 1.0f);

    RectF textBox{ r.left + 12.0f, r.top, r.right - 30.0f, r.bottom };
    if (!sub.empty()) {
        TwoLineSlot lines = layoutTwoLines(textBox, 17.0f, 15.0f, 2.0f);
        drawVCentered(value, text::caption(true), lines.line1, br.primary.Get());
        drawVCentered(sub, text::caption(), lines.line2, br.muted.Get());
    } else {
        drawVCentered(value, text::body(), textBox, br.primary.Get());
    }

    float cx = r.right - 15.0f, cy = (r.top + r.bottom) * 0.5f, dir = open ? -1.0f : 1.0f;
    rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 2.0f * dir), D2D1::Point2F(cx, cy + 2.0f * dir), br.muted.Get(), 1.4f);
    rt->DrawLine(D2D1::Point2F(cx, cy + 2.0f * dir), D2D1::Point2F(cx + 4.0f, cy - 2.0f * dir), br.muted.Get(), 1.4f);
}

void UiPainter::drawSegmented(const std::vector<SegmentItem>& items, int activeIdx,
                              const std::vector<std::wstring>& labels) const {
    if (items.empty() || items.size() != labels.size()) return;
    RectF track{ items.front().rect.left - kSegInset, items.front().rect.top - kSegInset,
                 items.back().rect.right + kSegInset, items.back().rect.bottom + kSegInset };
    drawBox(track, kRadiusControl, br.segTrack.Get(), br.border.Get(), 0.75f);

    for (size_t i = 0; i < items.size(); ++i) {
        bool sel = (static_cast<int>(i) == activeIdx);
        if (sel) drawBox(items[i].rect, kRadiusSegThumb, br.segActive.Get(), br.segActiveBd.Get(), 0.85f);
        else if (items[i].hovered) drawBox(items[i].rect, kRadiusSegThumb, br.ctrlHover.Get());
        drawCentered(labels[i], text::kSegmentItem(sel), items[i].rect, sel ? br.primary.Get() : br.muted.Get());
    }
}

void UiPainter::drawMeterDots(float x, float y, int filled, int total, ID2D1Brush* activeBr) const {
    for (int i = 0; i < total; ++i) {
        drawBox({ x + i * 7.5f, y, x + i * 7.5f + 5.0f, y + 5.0f }, 2.5f, (i < filled) ? activeBr : br.div.Get());
    }
}

void UiPainter::drawProgressBar(const RectF& r, float frac) const {
    frac = std::max(0.0f, std::min(1.0f, frac));
    float rad = r.height() * 0.5f;
    drawBox(r, rad, br.segTrack.Get());
    if (frac > 0.005f) {
        float fw = std::max(r.height(), r.width() * frac);
        drawBox({ r.left, r.top, std::min(r.right, r.left + fw), r.bottom }, rad, br.accent.Get());
    }
}

void UiPainter::drawScrollbar(const RectF& viewportRect, float scrollY, float maxScrollY, float contentH) const {
    if (!rt || maxScrollY <= 1.0f) return;
    float viewH = std::max(1.0f, viewportRect.height());
    float trackTop = viewportRect.top + 8.0f;
    float trackH = std::max(24.0f, viewH - 16.0f);
    float thumbH = std::max(28.0f, trackH * (viewH / std::max(viewH, contentH)));
    float thumbY = trackTop + (scrollY / maxScrollY) * (trackH - thumbH);
    drawBox({ viewportRect.right - 7.5f, thumbY, viewportRect.right - 3.5f, thumbY + thumbH }, 2.0f, br.scrollThumb.Get());
}

} // namespace ui
} // namespace hoverdict
