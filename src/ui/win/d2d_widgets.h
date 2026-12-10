#pragma once

#include "common/types.h"
#include "ui/win/d2d_surface.h"
#include "ui/win/design_system.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {
namespace ui {

// Shared Win32 EDIT / file-dialog / formatting helpers
std::string getEditTextUtf8(HWND h);
void setEditTextUtf8(HWND h, const std::string& utf8);
std::string browseForFile(HWND owner, const wchar_t* filter, const wchar_t* title);
uint64_t getFileSize64Utf8(const std::string& pathUtf8);
std::wstring formatVramEst(float gb);
std::wstring formatSpeed(double bps);
std::wstring formatDownloadsCompact(uint64_t dl);
bool rectsOverlap(const RectF& a, const RectF& b);

// Pre-created per-frame brush palette shared by all windows and modal dialogs
struct UiBrushes {
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> canvas, sidebar, surface, border, div, inset, insetBorder;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> input, inputDisabled, inputBorder;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> ctrl, ctrlHover, segTrack, segActive, segActiveBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> toggleOff, toggleOffHover;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> primary, sec, muted, disabled;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accent, accentHover, accentSoft, accentBd, accentTxt, onAccent;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> success, successSoft, successBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> warning, warningSoft, warningBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> danger, dangerSoft, dangerBd;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> lemmaBg, lemmaBd, lemmaTxt;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> tagBg, tagBd, scrollThumb, hlTxt;

    void init(ID2D1RenderTarget* rt, const UiPalette& pal);
};

struct SegmentItem {
    RectF rect{};
    bool hovered = false;
};

// Stateless Direct2D widget painter with font-metric optical alignment.
struct UiPainter {
    ID2D1RenderTarget* rt = nullptr;
    IDWriteFactory* dwrite = nullptr;
    const UiPalette& pal;
    const UiTextFormats& fmt;
    const UiBrushes& br;
    bool dark = true;

    float measureTextW(const std::wstring& text, TextStyle style, float maxW = 480.0f) const;
    float measureTextH(const std::wstring& text, TextStyle style, float maxW) const;
    float measureBadgeW(const std::wstring& text) const;
    float measureButtonW(const std::wstring& text, float minW = 76.0f, float padX = 16.0f) const;

    void drawBox(const RectF& r, float radius, ID2D1Brush* fill,
                 ID2D1Brush* border = nullptr, float strokeW = 1.0f) const;
    ID2D1Brush* statusBrush(int level) const; // 1=success, 2=danger, else muted

    void drawText(const std::wstring& s, TextStyle style, const D2D1_RECT_F& r, ID2D1Brush* b) const;
    void drawText(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b) const {
        drawText(s, style, D2D1::RectF(r.left, r.top, r.right, r.bottom), b);
    }

    void drawCentered(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b) const;
    void drawVCentered(const std::wstring& s, TextStyle style, const RectF& r, ID2D1Brush* b,
                       DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) const;
    void drawAtBaseline(const std::wstring& s, TextStyle style, float x, float baselineY,
                        float maxW, ID2D1Brush* b,
                        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) const;

    void drawHeaderBrand(const RectF& titleBarRect,
                         const std::wstring& title,
                         const std::wstring& subtitle,
                         float dpiScale,
                         bool windowActive,
                         float leftPad = kSpaceLG) const;

    void drawSectionLabel(const RectF& r, const std::wstring& text, bool accentTint = false) const;
    void drawCard(const RectF& r, bool accentHighlight = false, float radius = kRadiusCard) const;
    float drawPillCenteredY(float x, float midY, const std::wstring& text, ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg,
                            float height = kBadgeH) const;

    void drawPrimaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled = true) const;
    void drawSecondaryBtn(const RectF& r, const std::wstring& text, bool hovered, bool enabled = true,
                          bool dangerHover = false, bool accentTint = false) const;

    void drawLabeledInput(const LabeledField& field, HWND editHwnd, const wchar_t* label,
                          bool enabled = true, const wchar_t* suffix = nullptr) const;
    void drawLabeledInput(const LabeledField& field, HWND editHwnd, const std::wstring& label,
                          bool enabled = true, const wchar_t* suffix = nullptr) const {
        drawLabeledInput(field, editHwnd, label.c_str(), enabled, suffix);
    }
    void drawInputFrame(const RectF& r, HWND editHwnd, const wchar_t* label,
                        bool enabled = true, const wchar_t* suffix = nullptr) const;

    void drawToggle(const RectF& rowR, bool on, bool hovered, const wchar_t* title, const wchar_t* sub = nullptr) const;
    void drawToggle(const RectF& rowR, bool on, bool hovered, const std::wstring& title, const std::wstring& sub = {}) const {
        drawToggle(rowR, on, hovered, title.c_str(), sub.empty() ? nullptr : sub.c_str());
    }

    void drawLabeledPicker(const LabeledField& field, const wchar_t* label, const std::wstring& value,
                           const std::wstring& sub, bool open, bool hovered) const;
    void drawLabeledPicker(const LabeledField& field, const std::wstring& label, const std::wstring& value,
                           const std::wstring& sub, bool open, bool hovered) const {
        drawLabeledPicker(field, label.c_str(), value, sub, open, hovered);
    }
    void drawPickerBox(const RectF& r, const wchar_t* label, const std::wstring& value,
                       const std::wstring& sub, bool open, bool hovered) const;

    void drawSegmented(const std::vector<SegmentItem>& items, int activeIdx,
                       const std::vector<std::wstring>& labels) const;
    void drawMeterDots(float x, float y, int filled, int total, ID2D1Brush* activeBr) const;
    void drawProgressBar(const RectF& r, float frac) const;
    void drawScrollbar(const RectF& viewportRect, float scrollY, float maxScrollY, float contentH) const;
};

} // namespace ui
} // namespace hoverdict
