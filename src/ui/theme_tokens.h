#pragma once

#include "platform/platform.h"

#include <cstdint>
#include <string>

namespace hoverdict {
namespace ui {

// Platform-neutral sRGB color (shared across Windows Direct2D and macOS AppKit/CoreGraphics).
struct RgbaColor {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;

    constexpr RgbaColor() = default;
    constexpr RgbaColor(float r_, float g_, float b_, float a_ = 1.0f)
        : r(r_), g(g_), b(b_), a(a_) {}

    static constexpr RgbaColor fromRgb8(uint8_t r8, uint8_t g8, uint8_t b8, float a_ = 1.0f) {
        return { r8 / 255.0f, g8 / 255.0f, b8 / 255.0f, a_ };
    }

    constexpr RgbaColor withAlpha(float scale) const {
        return { r, g, b, a * scale };
    }

    constexpr uint8_t r8() const { return static_cast<uint8_t>(r * 255.0f + 0.5f); }
    constexpr uint8_t g8() const { return static_cast<uint8_t>(g * 255.0f + 0.5f); }
    constexpr uint8_t b8() const { return static_cast<uint8_t>(b * 255.0f + 0.5f); }
};

struct ThemePalette {
    // Canvases & architectural surfaces (derived directly from HoverDict icon)
    RgbaColor canvasBg;
    RgbaColor windowBorder;
    RgbaColor sidebarBg;
    RgbaColor surface;
    RgbaColor popupBg;
    RgbaColor surfaceBorder;
    RgbaColor popupBorder;
    RgbaColor topSpecular;
    RgbaColor divider;

    // Inset / recessed containers
    RgbaColor insetBg;
    RgbaColor insetBorder;

    // Inputs & interactive controls
    RgbaColor inputBg;
    RgbaColor inputBgDisabled;
    RgbaColor inputFg;
    RgbaColor inputFgDisabled;
    RgbaColor inputBorder;
    RgbaColor controlBg;
    RgbaColor controlHover;
    RgbaColor toggleOffBg;
    RgbaColor toggleOffHoverBg;
    RgbaColor captionHoverBg;
    RgbaColor captionPressBg;
    RgbaColor segTrackBg;
    RgbaColor segActiveBg;
    RgbaColor segActiveBorder;

    // Typography
    RgbaColor textPrimary;
    RgbaColor textSecondary;
    RgbaColor textMuted;
    RgbaColor textDisabled;

    // Brand accent
    RgbaColor accent;
    RgbaColor accentHover;
    RgbaColor accentSoft;
    RgbaColor accentBorder;
    RgbaColor accentText;
    RgbaColor accentGlow;
    RgbaColor onAccent;

    // Semantic status
    RgbaColor success;
    RgbaColor successSoft;
    RgbaColor successBorder;
    RgbaColor warning;
    RgbaColor warningSoft;
    RgbaColor warningBorder;
    RgbaColor danger;
    RgbaColor dangerSoft;
    RgbaColor dangerBorder;

    // Editorial word highlight (default selected word)
    RgbaColor hlBg;
    RgbaColor hlUnderline;
    RgbaColor hlText;

    // Interactive hover word-pair highlight (warm amber/gold)
    RgbaColor hlHoverBg;
    RgbaColor hlHoverUnderline;
    RgbaColor hlHoverText;

    // Subtle context-matched dictionary sense highlight (cool sapphire wash + left margin indicator; non-yellow)
    RgbaColor senseMatchBg;
    RgbaColor senseMatchBar;

    // Lemma chip & tag pill
    RgbaColor lemmaBg;
    RgbaColor lemmaBorder;
    RgbaColor lemmaText;
    RgbaColor tagBg;
    RgbaColor tagBorder;

    // Scrollbar & ambient shadow
    RgbaColor scrollThumb;
    RgbaColor shadowColor;
};

inline bool resolveDarkTheme(const std::string& themePref) {
    if (themePref == "dark") return true;
    if (themePref == "light") return false;
    return platform::isSystemDarkMode();
}

inline ThemePalette getThemePalette(bool dark) {
    constexpr auto rgb = [](uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
        return RgbaColor::fromRgb8(r, g, b, a);
    };
    ThemePalette p{};
    if (dark) {
        p.canvasBg          = rgb(17, 25, 38);
        p.windowBorder      = rgb(38, 53, 73);
        p.sidebarBg         = rgb(13, 20, 31);
        p.surface           = rgb(24, 34, 50);
        p.popupBg           = rgb(24, 34, 50, 0.985f);
        p.surfaceBorder     = rgb(38, 53, 73);
        p.popupBorder       = rgb(47, 66, 92);
        p.topSpecular       = rgb(117, 184, 255, 0.16f);
        p.divider           = rgb(33, 47, 67);
        p.insetBg           = rgb(30, 43, 62);
        p.insetBorder       = rgb(42, 59, 83);
        p.inputBg           = rgb(19, 28, 42);
        p.inputBgDisabled   = rgb(21, 31, 46);
        p.inputFg           = rgb(241, 245, 250);
        p.inputFgDisabled   = rgb(76, 96, 121);
        p.inputBorder       = rgb(44, 62, 86);
        p.controlBg         = rgb(241, 245, 250, 0.052f);
        p.controlHover      = rgb(241, 245, 250, 0.095f);
        p.toggleOffBg       = rgb(241, 245, 250, 0.09f);
        p.toggleOffHoverBg  = rgb(241, 245, 250, 0.14f);
        p.captionHoverBg    = rgb(241, 245, 250, 0.075f);
        p.captionPressBg    = rgb(241, 245, 250, 0.125f);
        p.segTrackBg        = rgb(15, 22, 34);
        p.segActiveBg       = rgb(34, 49, 71);
        p.segActiveBorder   = rgb(49, 69, 99);
        p.textPrimary       = rgb(241, 245, 250);
        p.textSecondary     = rgb(186, 200, 218);
        p.textMuted         = rgb(125, 147, 174);
        p.textDisabled      = rgb(76, 96, 121);
        p.accent            = rgb(34, 108, 232);
        p.accentHover       = rgb(51, 143, 255);
        p.accentSoft        = rgb(51, 143, 255, 0.13f);
        p.accentBorder      = rgb(51, 143, 255, 0.34f);
        p.accentText        = rgb(102, 173, 255);
        p.accentGlow        = rgb(71, 230, 255);
        p.onAccent          = rgb(255, 255, 255);
        p.success           = rgb(52, 211, 153);
        p.successSoft       = rgb(52, 211, 153, 0.11f);
        p.successBorder     = rgb(52, 211, 153, 0.28f);
        p.warning           = rgb(251, 191, 36);
        p.warningSoft       = rgb(251, 191, 36, 0.12f);
        p.warningBorder     = rgb(251, 191, 36, 0.30f);
        p.danger            = rgb(248, 113, 113);
        p.dangerSoft        = rgb(248, 113, 113, 0.13f);
        p.dangerBorder      = rgb(248, 113, 113, 0.32f);
        p.hlBg              = rgb(71, 230, 255, 0.16f);
        p.hlUnderline       = rgb(71, 230, 255, 0.78f);
        p.hlText            = rgb(71, 230, 255);
        p.hlHoverBg         = rgb(251, 191, 36, 0.20f);
        p.hlHoverUnderline  = rgb(251, 191, 36, 0.88f);
        p.hlHoverText       = rgb(253, 224, 116);
        p.senseMatchBg      = rgb(56, 152, 255, 0.075f);
        p.senseMatchBar     = rgb(82, 178, 255, 0.76f);
        p.lemmaBg           = rgb(51, 143, 255, 0.12f);
        p.lemmaBorder       = rgb(51, 143, 255, 0.28f);
        p.lemmaText         = rgb(122, 192, 255);
        p.tagBg             = rgb(241, 245, 250, 0.055f);
        p.tagBorder         = rgb(241, 245, 250, 0.10f);
        p.scrollThumb       = rgb(241, 245, 250, 0.22f);
        p.shadowColor       = rgb(4, 12, 28, 0.34f);
        return p;
    }

    p.canvasBg          = rgb(248, 250, 253);
    p.windowBorder      = rgb(205, 221, 240);
    p.sidebarBg         = rgb(241, 246, 252);
    p.surface           = rgb(255, 255, 255);
    p.popupBg           = rgb(255, 255, 255, 0.99f);
    p.surfaceBorder     = rgb(220, 231, 245);
    p.popupBorder       = rgb(201, 218, 238);
    p.topSpecular       = rgb(255, 255, 255, 0.95f);
    p.divider           = rgb(226, 236, 247);
    p.insetBg           = rgb(238, 245, 252);
    p.insetBorder       = rgb(217, 230, 245);
    p.inputBg           = rgb(255, 255, 255);
    p.inputBgDisabled   = rgb(243, 247, 252);
    p.inputFg           = rgb(19, 38, 62);
    p.inputFgDisabled   = rgb(155, 176, 199);
    p.inputBorder       = rgb(200, 217, 236);
    p.controlBg         = rgb(241, 246, 252);
    p.controlHover      = rgb(230, 239, 250);
    p.toggleOffBg       = rgb(19, 38, 62, 0.14f);
    p.toggleOffHoverBg  = rgb(19, 38, 62, 0.22f);
    p.captionHoverBg    = rgb(19, 38, 62, 0.055f);
    p.captionPressBg    = rgb(19, 38, 62, 0.10f);
    p.segTrackBg        = rgb(234, 241, 250);
    p.segActiveBg       = rgb(255, 255, 255);
    p.segActiveBorder   = rgb(206, 221, 240);
    p.textPrimary       = rgb(19, 38, 62);
    p.textSecondary     = rgb(59, 81, 107);
    p.textMuted         = rgb(100, 122, 148);
    p.textDisabled      = rgb(155, 176, 199);
    p.accent            = rgb(26, 95, 226);
    p.accentHover       = rgb(21, 82, 199);
    p.accentSoft        = rgb(26, 95, 226, 0.085f);
    p.accentBorder      = rgb(26, 95, 226, 0.26f);
    p.accentText        = rgb(21, 82, 199);
    p.accentGlow        = rgb(51, 143, 255);
    p.onAccent          = rgb(255, 255, 255);
    p.success           = rgb(15, 138, 101);
    p.successSoft       = rgb(15, 138, 101, 0.09f);
    p.successBorder     = rgb(15, 138, 101, 0.25f);
    p.warning           = rgb(184, 107, 9);
    p.warningSoft       = rgb(217, 119, 6, 0.10f);
    p.warningBorder     = rgb(217, 119, 6, 0.28f);
    p.danger            = rgb(200, 50, 50);
    p.dangerSoft        = rgb(200, 50, 50, 0.09f);
    p.dangerBorder      = rgb(200, 50, 50, 0.28f);
    p.hlBg              = rgb(206, 235, 251);
    p.hlUnderline       = rgb(34, 146, 228, 0.85f);
    p.hlText            = rgb(15, 58, 104);
    p.hlHoverBg         = rgb(254, 232, 174);
    p.hlHoverUnderline  = rgb(217, 119, 6, 0.85f);
    p.hlHoverText       = rgb(124, 58, 4);
    p.senseMatchBg      = rgb(26, 95, 226, 0.056f);
    p.senseMatchBar     = rgb(26, 95, 226, 0.68f);
    p.lemmaBg           = rgb(234, 244, 253);
    p.lemmaBorder       = rgb(189, 217, 244);
    p.lemmaText         = rgb(21, 82, 199);
    p.tagBg             = rgb(238, 244, 251);
    p.tagBorder         = rgb(214, 227, 242);
    p.scrollThumb       = rgb(19, 38, 62, 0.20f);
    p.shadowColor       = rgb(11, 34, 77, 0.12f);
    return p;
}

struct PosBadgeColors {
    RgbaColor bg, border, fg;
};

inline PosBadgeColors posBadgeColors(const std::string& pos, bool dark) {
    char c = pos.empty() ? '\0' : static_cast<char>(pos[0] >= 'A' && pos[0] <= 'Z' ? (pos[0] + 32) : pos[0]);
    if (c == 'n') {
        return dark ? PosBadgeColors{ RgbaColor::fromRgb8(51, 143, 255, 0.14f), RgbaColor::fromRgb8(51, 143, 255, 0.28f), RgbaColor::fromRgb8(122, 192, 255) }
                    : PosBadgeColors{ RgbaColor::fromRgb8(26, 95, 226, 0.08f),  RgbaColor::fromRgb8(26, 95, 226, 0.20f),  RgbaColor::fromRgb8(21, 82, 199) };
    }
    if (c == 'v') {
        return dark ? PosBadgeColors{ RgbaColor::fromRgb8(45, 212, 191, 0.13f), RgbaColor::fromRgb8(45, 212, 191, 0.26f), RgbaColor::fromRgb8(94, 234, 212) }
                    : PosBadgeColors{ RgbaColor::fromRgb8(13, 148, 136, 0.085f), RgbaColor::fromRgb8(13, 148, 136, 0.20f), RgbaColor::fromRgb8(15, 118, 110) };
    }
    if (c == 'a') {
        return dark ? PosBadgeColors{ RgbaColor::fromRgb8(245, 158, 11, 0.13f), RgbaColor::fromRgb8(251, 191, 36, 0.25f), RgbaColor::fromRgb8(252, 211, 77) }
                    : PosBadgeColors{ RgbaColor::fromRgb8(184, 107, 9, 0.085f), RgbaColor::fromRgb8(184, 107, 9, 0.20f),  RgbaColor::fromRgb8(154, 86, 8) };
    }
    return dark ? PosBadgeColors{ RgbaColor::fromRgb8(148, 163, 184, 0.13f), RgbaColor::fromRgb8(148, 163, 184, 0.24f), RgbaColor::fromRgb8(186, 200, 218) }
                : PosBadgeColors{ RgbaColor::fromRgb8(100, 122, 148, 0.09f), RgbaColor::fromRgb8(100, 122, 148, 0.20f), RgbaColor::fromRgb8(59, 81, 107) };
}

struct HighlightInkColors {
    RgbaColor fill, bleed, underline;
};

inline HighlightInkColors highlightInkColors(bool isDarkBackdrop, bool isBlueTintedBackdrop) {
    if (isBlueTintedBackdrop) {
        return { RgbaColor::fromRgb8(255, 236, 168, 0.28f), RgbaColor::fromRgb8(255, 226, 136, 0.11f), RgbaColor::fromRgb8(255, 212, 78, 0.92f) };
    }
    if (!isDarkBackdrop) {
        return { RgbaColor::fromRgb8(56, 178, 255, 0.23f), RgbaColor::fromRgb8(56, 178, 255, 0.085f), RgbaColor::fromRgb8(26, 128, 226, 0.78f) };
    }
    return { RgbaColor::fromRgb8(71, 224, 255, 0.21f), RgbaColor::fromRgb8(71, 224, 255, 0.080f), RgbaColor::fromRgb8(71, 230, 255, 0.85f) };
}

struct RegionBoxColors {
    RgbaColor fill, halo, border, draftFill, draftDash;
};

inline RegionBoxColors regionBoxColors(bool dark) {
    return {
        dark ? RgbaColor::fromRgb8(62, 178, 255, 0.12f)  : RgbaColor::fromRgb8(26, 118, 232, 0.10f),
        RgbaColor::fromRgb8(8, 12, 22, 0.40f),
        dark ? RgbaColor::fromRgb8(86, 206, 255, 0.96f)  : RgbaColor::fromRgb8(26, 118, 232, 0.94f),
        RgbaColor::fromRgb8(148, 172, 204, 0.05f),
        dark ? RgbaColor::fromRgb8(180, 204, 232, 0.62f) : RgbaColor::fromRgb8(64, 92, 130, 0.62f)
    };
}

// Calibrated backdrop veil & concentric 1-device-pixel dual-rim bezel for translucent floating
// dictionary popups (macOS NSVisualEffectView behindWindow material). Guarantees crisp edge
// separation and WCAG AA/AAA text legibility over both pure #000000 black and #FFFFFF white.
struct PopupBackdropSpec {
    RgbaColor surfaceVeil;
    RgbaColor outerRim;
    RgbaColor innerRim;
};

inline PopupBackdropSpec getPopupBackdropSpec(bool dark,
                                              bool highContrast = false,
                                              bool reduceTransparency = false) {
    constexpr auto rgb = [](uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
        return RgbaColor::fromRgb8(r, g, b, a);
    };
    if (dark) {
        const RgbaColor veil = reduceTransparency
            ? rgb(26, 33, 45, 1.0f)
            : rgb(28, 36, 48, highContrast ? 0.68f : 0.58f);
        return {
            veil,
            RgbaColor{ 0.0f, 0.0f, 0.0f, highContrast ? 0.84f : 0.56f },
            RgbaColor{ 1.0f, 1.0f, 1.0f, highContrast ? 0.40f : 0.21f }
        };
    }
    const RgbaColor veil = reduceTransparency
        ? rgb(247, 249, 252, 1.0f)
        : rgb(250, 252, 255, highContrast ? 0.74f : 0.62f);
    return {
        veil,
        RgbaColor{ 0.0f, 0.0f, 0.0f, highContrast ? 0.34f : 0.14f },
        RgbaColor{ 1.0f, 1.0f, 1.0f, highContrast ? 0.88f : 0.72f }
    };
}

// Translucent-surface popup palette: replaces opaque white-preblended fills with true alpha-tinted
// fills so pills, lemma chips, word highlights, dividers, and hover states never appear as opaque
// rectangular patches over dark/black desktop backgrounds, while keeping WCAG AA/AAA text contrast.
inline ThemePalette getTranslucentPopupPalette(bool dark, bool highContrast = false) {
    constexpr auto rgb = [](uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
        return RgbaColor::fromRgb8(r, g, b, a);
    };
    ThemePalette p = getThemePalette(dark);
    if (dark) {
        p.textPrimary      = rgb(245, 248, 252);
        p.textSecondary    = highContrast ? rgb(218, 227, 240) : rgb(203, 214, 229);
        p.textMuted        = highContrast ? rgb(182, 198, 218) : rgb(162, 180, 204);
        p.accent           = rgb(56, 139, 255);
        p.accentHover      = rgb(82, 160, 255);
        p.accentSoft       = rgb(64, 156, 255, highContrast ? 0.24f : 0.19f);
        p.accentBorder     = rgb(92, 174, 255, highContrast ? 0.52f : 0.40f);
        p.accentText       = highContrast ? rgb(148, 206, 255) : rgb(122, 190, 255);
        p.accentGlow       = rgb(88, 228, 255);
        p.controlBg        = rgb(245, 248, 252, 0.072f);
        p.controlHover     = rgb(245, 248, 252, highContrast ? 0.16f : 0.125f);
        p.divider          = RgbaColor{ 1.0f, 1.0f, 1.0f, highContrast ? 0.22f : 0.125f };
        p.insetBg          = RgbaColor{ 1.0f, 1.0f, 1.0f, highContrast ? 0.082f : 0.062f };
        p.insetBorder      = RgbaColor{ 1.0f, 1.0f, 1.0f, highContrast ? 0.18f : 0.095f };
        p.tagBg            = rgb(245, 248, 252, highContrast ? 0.11f : 0.082f);
        p.tagBorder        = rgb(245, 248, 252, highContrast ? 0.22f : 0.15f);
        p.lemmaBg          = rgb(64, 156, 255, highContrast ? 0.21f : 0.16f);
        p.lemmaBorder      = rgb(92, 174, 255, highContrast ? 0.44f : 0.34f);
        p.lemmaText        = highContrast ? rgb(156, 210, 255) : rgb(138, 199, 255);
        p.hlBg             = rgb(71, 226, 255, highContrast ? 0.24f : 0.19f);
        p.hlUnderline      = rgb(71, 230, 255, 0.86f);
        p.hlHoverBg        = rgb(251, 191, 36, highContrast ? 0.28f : 0.23f);
        p.hlHoverUnderline = rgb(251, 191, 36, 0.90f);
        p.senseMatchBg     = rgb(64, 156, 255, 0.11f);
        p.senseMatchBar    = rgb(92, 184, 255, 0.82f);
        return p;
    }

    p.textPrimary      = rgb(14, 27, 46);
    p.textSecondary    = highContrast ? rgb(28, 44, 66) : rgb(42, 60, 84);
    p.textMuted        = highContrast ? rgb(50, 68, 92) : rgb(68, 88, 114);
    p.accent           = rgb(18, 88, 218);
    p.accentHover      = rgb(15, 74, 190);
    p.accentSoft       = rgb(21, 92, 218, highContrast ? 0.17f : 0.13f);
    p.accentBorder     = rgb(21, 92, 218, highContrast ? 0.42f : 0.32f);
    p.accentText       = highContrast ? rgb(12, 62, 168) : rgb(15, 74, 190);
    p.accentGlow       = rgb(51, 143, 255);
    p.controlBg        = rgb(15, 34, 60, 0.056f);
    p.controlHover     = rgb(15, 34, 60, highContrast ? 0.13f : 0.095f);
    p.divider          = rgb(15, 34, 60, highContrast ? 0.20f : 0.11f);
    p.insetBg          = rgb(15, 34, 60, highContrast ? 0.062f : 0.045f);
    p.insetBorder      = rgb(15, 34, 60, highContrast ? 0.16f : 0.085f);
    p.tagBg            = rgb(15, 34, 60, highContrast ? 0.095f : 0.068f);
    p.tagBorder        = rgb(15, 34, 60, highContrast ? 0.21f : 0.14f);
    p.lemmaBg          = rgb(21, 92, 218, highContrast ? 0.14f : 0.105f);
    p.lemmaBorder      = rgb(21, 92, 218, highContrast ? 0.34f : 0.25f);
    p.lemmaText        = highContrast ? rgb(12, 62, 168) : rgb(15, 74, 190);
    p.hlBg             = rgb(14, 132, 224, highContrast ? 0.22f : 0.17f);
    p.hlUnderline      = rgb(14, 122, 214, 0.86f);
    p.hlHoverBg        = rgb(230, 146, 10, highContrast ? 0.28f : 0.23f);
    p.hlHoverUnderline = rgb(196, 104, 6, 0.88f);
    p.senseMatchBg     = rgb(21, 92, 218, 0.085f);
    p.senseMatchBar    = rgb(18, 88, 218, 0.74f);
    p.warning          = rgb(158, 86, 4);
    p.warningSoft      = rgb(204, 112, 6, 0.12f);
    p.warningBorder    = rgb(196, 104, 6, 0.30f);
    return p;
}

inline PosBadgeColors translucentPopupPosBadgeColors(const std::string& pos,
                                                     bool dark,
                                                     bool highContrast = false) {
    constexpr auto rgb = [](uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
        return RgbaColor::fromRgb8(r, g, b, a);
    };
    const char c = pos.empty() ? '\0' : static_cast<char>(pos[0] >= 'A' && pos[0] <= 'Z' ? (pos[0] + 32) : pos[0]);
    const float bgBoost = highContrast ? 1.25f : 1.0f;
    const float bdBoost = highContrast ? 1.30f : 1.0f;
    if (c == 'n') {
        return dark
            ? PosBadgeColors{ rgb(56, 148, 255, 0.15f * bgBoost), rgb(72, 160, 255, 0.30f * bdBoost), rgb(136, 198, 255) }
            : PosBadgeColors{ rgb(21, 92, 218, 0.10f * bgBoost),  rgb(21, 92, 218, 0.23f * bdBoost),  rgb(14, 70, 182) };
    }
    if (c == 'v') {
        return dark
            ? PosBadgeColors{ rgb(45, 212, 191, 0.14f * bgBoost), rgb(45, 212, 191, 0.28f * bdBoost), rgb(104, 238, 218) }
            : PosBadgeColors{ rgb(13, 148, 136, 0.10f * bgBoost), rgb(13, 148, 136, 0.23f * bdBoost), rgb(8, 96, 90) };
    }
    if (c == 'a') {
        return dark
            ? PosBadgeColors{ rgb(245, 158, 11, 0.14f * bgBoost), rgb(251, 191, 36, 0.28f * bdBoost), rgb(253, 214, 88) }
            : PosBadgeColors{ rgb(184, 107, 9, 0.10f * bgBoost),  rgb(184, 107, 9, 0.23f * bdBoost),  rgb(128, 68, 4) };
    }
    return dark
        ? PosBadgeColors{ rgb(162, 180, 204, 0.14f * bgBoost), rgb(162, 180, 204, 0.26f * bdBoost), rgb(203, 214, 229) }
        : PosBadgeColors{ rgb(59, 81, 107, 0.10f * bgBoost),   rgb(59, 81, 107, 0.22f * bdBoost),   rgb(42, 60, 84) };
}

} // namespace ui
} // namespace hoverdict
