#include "ui/design_system.h"
#include "ui/resource_ids.h"
#include "common/utf8.h"

#include <dwmapi.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace hoverdict {
namespace ui {

namespace {

constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaBorderColor = 34;
constexpr DWORD kDwmwaCaptionColor = 35;

bool hasFontFamily(IDWriteFontCollection* coll, const wchar_t* name) {
    if (!coll || !name) return false;
    UINT32 idx = 0;
    BOOL exists = FALSE;
    return SUCCEEDED(coll->FindFamilyName(name, &idx, &exists)) && exists != FALSE;
}

bool hasFontFamily(IDWriteFactory* dwrite, const wchar_t* name) {
    if (!dwrite || !name) return false;
    ComPtr<IDWriteFontCollection> coll;
    if (FAILED(dwrite->GetSystemFontCollection(&coll)) || !coll) return false;
    return hasFontFamily(coll.Get(), name);
}

struct CachedIconImage {
    UINT width = 0;
    UINT height = 0;
    std::vector<uint8_t> pbgra;
};

// Decodes the exact optical-size PNG frame from the embedded IDI_APP_ICON resource
// without allocating any GDI or USER HICON handles, cached by RT_ICON resource ID.
const CachedIconImage* getCachedAppIconFrame(int targetPx) {
    static std::mutex mu;
    static std::map<int, CachedIconImage> cache;

    // Pick the smallest embedded optical frame >= targetPx (app.ico contains 16,20,24,32,40,48,64,128,256)
    static constexpr int kSizes[] = { 16, 20, 24, 32, 40, 48, 64, 128, 256 };
    int chosenPx = 256;
    for (int s : kSizes) {
        if (s >= targetPx) {
            chosenPx = s;
            break;
        }
    }

    std::lock_guard<std::mutex> lock(mu);
    auto it = cache.find(chosenPx);
    if (it != cache.end()) {
        return it->second.pbgra.empty() ? nullptr : &it->second;
    }

    CachedIconImage img;
    HMODULE hMod = GetModuleHandleW(nullptr);
    HRSRC hGrp = FindResourceW(hMod, MAKEINTRESOURCEW(IDI_APP_ICON), RT_GROUP_ICON);
    if (hGrp) {
        HGLOBAL hGrpMem = LoadResource(hMod, hGrp);
        if (hGrpMem) {
            auto* dirBytes = static_cast<PBYTE>(LockResource(hGrpMem));
            if (dirBytes) {
                int iconId = LookupIconIdFromDirectoryEx(dirBytes, TRUE, chosenPx, chosenPx, LR_DEFAULTCOLOR);
                if (iconId > 0) {
                    HRSRC hIco = FindResourceW(hMod, MAKEINTRESOURCEW(iconId), RT_ICON);
                    if (hIco) {
                        DWORD icoSz = SizeofResource(hMod, hIco);
                        HGLOBAL hIcoMem = LoadResource(hMod, hIco);
                        auto* icoBytes = hIcoMem ? static_cast<const uint8_t*>(LockResource(hIcoMem)) : nullptr;
                        if (icoBytes && icoSz >= 8 &&
                            icoBytes[0] == 0x89 && icoBytes[1] == 0x50 &&
                            icoBytes[2] == 0x4E && icoBytes[3] == 0x47) {
                            // PNG-encoded RT_ICON frame (e.g. 256x256)
                            ComPtr<IWICImagingFactory> wic;
                            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                                           CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) && wic) {
                                ComPtr<IWICStream> stream;
                                ComPtr<IWICBitmapDecoder> dec;
                                ComPtr<IWICBitmapFrameDecode> frame;
                                ComPtr<IWICFormatConverter> conv;
                                if (SUCCEEDED(wic->CreateStream(&stream)) &&
                                    SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(icoBytes), icoSz)) &&
                                    SUCCEEDED(wic->CreateDecoderFromStream(stream.Get(), nullptr,
                                                                           WICDecodeMetadataCacheOnLoad, &dec)) &&
                                    SUCCEEDED(dec->GetFrame(0, &frame)) &&
                                    SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
                                    SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                                               WICBitmapDitherTypeNone, nullptr, 0.0,
                                                               WICBitmapPaletteTypeCustom))) {
                                    UINT w = 0, h = 0;
                                    if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0) {
                                        std::vector<uint8_t> buf(static_cast<size_t>(w) * h * 4);
                                        if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4,
                                                                       static_cast<UINT>(buf.size()), buf.data()))) {
                                            img.width = w;
                                            img.height = h;
                                            img.pbgra = std::move(buf);
                                        }
                                    }
                                }
                            }
                        } else if (icoBytes && icoSz >= sizeof(BITMAPINFOHEADER)) {
                            // Standard Win32 32bpp BGRA DIB RT_ICON frame (16..128px):
                            // bottom-up straight BGRA pixels -> top-down premultiplied PBGRA.
                            BITMAPINFOHEADER bih{};
                            std::memcpy(&bih, icoBytes, sizeof(bih));
                            if (bih.biSize >= sizeof(BITMAPINFOHEADER) &&
                                bih.biBitCount == 32 &&
                                bih.biCompression == BI_RGB &&
                                bih.biWidth > 0 && bih.biHeight != 0) {
                                const UINT w = static_cast<UINT>(bih.biWidth);
                                const bool topDown = (bih.biHeight < 0);
                                const UINT rawH = static_cast<UINT>(topDown ? -bih.biHeight : bih.biHeight);
                                // ICO DIBs store biHeight = 2 * iconHeight (XOR + AND mask)
                                const UINT h = (rawH == w * 2) ? w : (rawH / 2);
                                const size_t pixelOffset = bih.biSize;
                                const size_t xorBytes = static_cast<size_t>(w) * h * 4;
                                if (h > 0 && pixelOffset + xorBytes <= icoSz) {
                                    const uint8_t* src = icoBytes + pixelOffset;
                                    std::vector<uint8_t> buf(xorBytes);
                                    for (UINT y = 0; y < h; ++y) {
                                        const UINT srcY = topDown ? y : (h - 1 - y);
                                        const uint8_t* sRow = src + static_cast<size_t>(srcY) * w * 4;
                                        uint8_t* dRow = buf.data() + static_cast<size_t>(y) * w * 4;
                                        for (UINT x = 0; x < w; ++x) {
                                            const uint8_t b = sRow[x * 4 + 0];
                                            const uint8_t g = sRow[x * 4 + 1];
                                            const uint8_t r = sRow[x * 4 + 2];
                                            const uint8_t a = sRow[x * 4 + 3];
                                            dRow[x * 4 + 0] = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127) / 255);
                                            dRow[x * 4 + 1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127) / 255);
                                            dRow[x * 4 + 2] = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127) / 255);
                                            dRow[x * 4 + 3] = a;
                                        }
                                    }
                                    img.width = w;
                                    img.height = h;
                                    img.pbgra = std::move(buf);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    auto res = cache.emplace(chosenPx, std::move(img));
    return res.first->second.pbgra.empty() ? nullptr : &res.first->second;
}

} // namespace

bool resolveDarkTheme(const std::string& themePref) {
    if (themePref == "dark") return true;
    if (themePref == "light") return false;
    DWORD val = 0;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val == 0;
    }
    return true;
}

UiPalette getPalette(bool dark) {
    if (dark) {
        UiPalette p{};
        // Icon-derived Dark Mode: deep oceanic slate-navy canvas + crisp lifted slate cards
        p.canvasBg          = rgba(17, 25, 38);             // #111926
        p.canvasBgRef       = RGB(17, 25, 38);
        p.windowBorderRef   = RGB(38, 53, 73);              // #263549
        p.sidebarBg         = rgba(13, 20, 31);             // #0D141F
        p.surface           = rgba(24, 34, 50);             // #182232
        p.popupBg           = rgba(24, 34, 50, 0.985f);
        p.surfaceBorder     = rgba(38, 53, 73);             // #263549
        p.popupBorder       = rgba(47, 66, 92);             // #2F425C
        p.topSpecular       = rgba(117, 184, 255, 0.16f);   // Subtle #75B8FF icon rim echo
        p.divider           = rgba(33, 47, 67);             // #212F43

        p.insetBg           = rgba(30, 43, 62);             // #1E2B3E (Context Block)
        p.insetBorder       = rgba(42, 59, 83);             // #2A3B53

        p.inputBg           = rgba(19, 28, 42);             // #131C2A
        p.inputBgDisabled   = rgba(21, 31, 46);             // #151F2E
        p.inputBgRef        = RGB(19, 28, 42);
        p.inputBgDisabledRef= RGB(21, 31, 46);
        p.inputFgRef        = RGB(241, 245, 250);
        p.inputFgDisabledRef= RGB(76, 96, 121);
        p.inputBorder       = rgba(44, 62, 86);             // #2C3E56
        p.controlBg         = rgba(241, 245, 250, 0.052f);
        p.controlHover      = rgba(241, 245, 250, 0.095f);
        p.controlPressed    = rgba(241, 245, 250, 0.14f);
        p.toggleOffBg       = rgba(241, 245, 250, 0.09f);
        p.toggleOffHoverBg  = rgba(241, 245, 250, 0.14f);
        p.captionHoverBg    = rgba(241, 245, 250, 0.075f);
        p.captionPressBg    = rgba(241, 245, 250, 0.125f);
        p.segTrackBg        = rgba(15, 22, 34);             // #0F1622
        p.segActiveBg       = rgba(34, 49, 71);             // #223147
        p.segActiveBorder   = rgba(49, 69, 99);             // #314563

        p.textPrimary       = rgba(241, 245, 250);          // #F1F5FA
        p.textSecondary     = rgba(186, 200, 218);          // #BAC8DA
        p.textMuted         = rgba(125, 147, 174);          // #7D93AE
        p.textDisabled      = rgba(76, 96, 121);            // #4C6079

        // Icon Fluent Cobalt (#226CE8 button fill -> 4.85:1 WCAG AA with white; #338FFF luminous azure)
        p.accent            = rgba(34, 108, 232);           // #226CE8
        p.accentHover       = rgba(51, 143, 255);           // #338FFF
        p.accentPressed     = rgba(26, 95, 226);            // #1A5FE2
        p.accentSoft        = rgba(51, 143, 255, 0.13f);
        p.accentBorder      = rgba(51, 143, 255, 0.34f);
        p.accentText        = rgba(102, 173, 255);          // #66ADFF (>7.8:1 on #182232)
        p.accentGlow        = rgba(71, 230, 255);           // #47E6FF (icon cyan accent bar)
        p.onAccent          = rgba(255, 255, 255);

        p.success           = rgba(52, 211, 153);           // #34D399
        p.successSoft       = rgba(52, 211, 153, 0.11f);
        p.successBorder     = rgba(52, 211, 153, 0.28f);
        p.warning           = rgba(251, 191, 36);           // #FBBF24
        p.warningSoft       = rgba(251, 191, 36, 0.12f);
        p.warningBorder     = rgba(251, 191, 36, 0.30f);
        p.danger            = rgba(248, 113, 113);          // #F87171
        p.dangerSoft        = rgba(248, 113, 113, 0.13f);
        p.dangerBorder      = rgba(248, 113, 113, 0.32f);

        // Icon-derived Word Highlight: electric cyan glow (#47E6FF)
        p.hlBg              = rgba(71, 230, 255, 0.16f);
        p.hlUnderline       = rgba(71, 230, 255, 0.78f);
        p.hlText            = rgba(71, 230, 255);           // #47E6FF

        p.lemmaBg           = rgba(51, 143, 255, 0.12f);
        p.lemmaBorder       = rgba(51, 143, 255, 0.28f);
        p.lemmaText         = rgba(122, 192, 255);

        p.tagBg             = rgba(241, 245, 250, 0.055f);
        p.tagBorder         = rgba(241, 245, 250, 0.10f);

        p.scrollThumb       = rgba(241, 245, 250, 0.22f);
        p.shadowColor       = rgba(4, 12, 28, 0.34f);
        return p;
    }

    UiPalette p{};
    // Icon-derived Light Mode: cool alabaster canvas (#F8FAFD) + pure crisp cards (#FFFFFF)
    p.canvasBg          = rgba(248, 250, 253);              // #F8FAFD
    p.canvasBgRef       = RGB(248, 250, 253);
    p.windowBorderRef   = RGB(205, 221, 240);               // #CDDDF0
    p.sidebarBg         = rgba(241, 246, 252);              // #F1F6FC
    p.surface           = rgba(255, 255, 255);              // #FFFFFF
    p.popupBg           = rgba(255, 255, 255, 0.99f);
    p.surfaceBorder     = rgba(220, 231, 245);              // #DCE7F5
    p.popupBorder       = rgba(201, 218, 238);              // #C9DAEE
    p.topSpecular       = rgba(255, 255, 255, 0.95f);
    p.divider           = rgba(226, 236, 247);              // #E2ECF7

    p.insetBg           = rgba(238, 245, 252);              // #EEF5FC (Context Block)
    p.insetBorder       = rgba(217, 230, 245);              // #D9E6F5

    p.inputBg           = rgba(255, 255, 255);
    p.inputBgDisabled   = rgba(243, 247, 252);
    p.inputBgRef        = RGB(255, 255, 255);
    p.inputBgDisabledRef= RGB(243, 247, 252);
    p.inputFgRef        = RGB(19, 38, 62);                  // #13263E
    p.inputFgDisabledRef= RGB(155, 176, 199);
    p.inputBorder       = rgba(200, 217, 236);              // #C8D9EC
    p.controlBg         = rgba(241, 246, 252);              // #F1F6FC
    p.controlHover      = rgba(230, 239, 250);              // #E6EFFA
    p.controlPressed    = rgba(218, 231, 247);              // #DAE7F7
    p.toggleOffBg       = rgba(19, 38, 62, 0.14f);
    p.toggleOffHoverBg  = rgba(19, 38, 62, 0.22f);
    p.captionHoverBg    = rgba(19, 38, 62, 0.055f);
    p.captionPressBg    = rgba(19, 38, 62, 0.10f);
    p.segTrackBg        = rgba(234, 241, 250);              // #EAF1FA
    p.segActiveBg       = rgba(255, 255, 255);
    p.segActiveBorder   = rgba(206, 221, 240);              // #CEDDF0

    p.textPrimary       = rgba(19, 38, 62);                 // #13263E (exact icon ink!)
    p.textSecondary     = rgba(59, 81, 107);                // #3B516B
    p.textMuted         = rgba(100, 122, 148);              // #647A94
    p.textDisabled      = rgba(155, 176, 199);              // #9BB0C7

    // Icon Fluent Cobalt (#1A5FE2 -> 5.5:1 WCAG AA with pure white)
    p.accent            = rgba(26, 95, 226);                // #1A5FE2
    p.accentHover       = rgba(21, 82, 199);                // #1552C7
    p.accentPressed     = rgba(17, 65, 173);                // #1141AD
    p.accentSoft        = rgba(26, 95, 226, 0.085f);
    p.accentBorder      = rgba(26, 95, 226, 0.26f);
    p.accentText        = rgba(21, 82, 199);                // #1552C7
    p.accentGlow        = rgba(51, 143, 255);               // #338FFF
    p.onAccent          = rgba(255, 255, 255);

    p.success           = rgba(15, 138, 101);               // #0F8A65 (calm editorial emerald)
    p.successSoft       = rgba(15, 138, 101, 0.09f);
    p.successBorder     = rgba(15, 138, 101, 0.25f);
    p.warning           = rgba(184, 107, 9);                // #B86B09
    p.warningSoft       = rgba(217, 119, 6, 0.10f);
    p.warningBorder     = rgba(217, 119, 6, 0.28f);
    p.danger            = rgba(200, 50, 50);                // #C83232
    p.dangerSoft        = rgba(200, 50, 50, 0.09f);
    p.dangerBorder      = rgba(200, 50, 50, 0.28f);

    // Icon-derived Word Highlight: sky fill (#CEEBFB) + ocean navy ink (#0F3A68)
    p.hlBg              = rgba(206, 235, 251);              // #CEEBFB
    p.hlUnderline       = rgba(34, 146, 228, 0.85f);        // #2292E4
    p.hlText            = rgba(15, 58, 104);                // #0F3A68

    p.lemmaBg           = rgba(234, 244, 253);              // #EAF4FD
    p.lemmaBorder       = rgba(189, 217, 244);              // #BDD9F4
    p.lemmaText         = rgba(21, 82, 199);                // #1552C7

    p.tagBg             = rgba(238, 244, 251);              // #EEF4FB
    p.tagBorder         = rgba(214, 227, 242);              // #D6E3F2

    p.scrollThumb       = rgba(19, 38, 62, 0.20f);
    p.shadowColor       = rgba(11, 34, 77, 0.12f);          // Navy shadow matching icon SVG
    return p;
}

PosStyle getPosStyle(const std::string& pos, bool dark) {
    std::string p = toLowerAscii(pos);
    if (p.rfind("n", 0) == 0) {
        // Noun: harmonized Cobalt Blue
        return dark
            ? PosStyle{ rgba(51, 143, 255, 0.14f), rgba(51, 143, 255, 0.28f), rgba(122, 192, 255) }
            : PosStyle{ rgba(26, 95, 226, 0.08f),  rgba(26, 95, 226, 0.20f),  rgba(21, 82, 199) };
    }
    if (p.rfind("v", 0) == 0) {
        // Verb: calm editorial Teal
        return dark
            ? PosStyle{ rgba(45, 212, 191, 0.13f), rgba(45, 212, 191, 0.26f), rgba(94, 234, 212) }
            : PosStyle{ rgba(13, 148, 136, 0.085f), rgba(13, 148, 136, 0.20f), rgba(15, 118, 110) };
    }
    if (p.rfind("a", 0) == 0) {
        // Adj / Adv: desaturated editorial Ochre
        return dark
            ? PosStyle{ rgba(245, 158, 11, 0.13f), rgba(251, 191, 36, 0.25f), rgba(252, 211, 77) }
            : PosStyle{ rgba(184, 107, 9, 0.085f), rgba(184, 107, 9, 0.20f),  rgba(154, 86, 8) };
    }
    return dark
        ? PosStyle{ rgba(148, 163, 184, 0.13f), rgba(148, 163, 184, 0.24f), rgba(186, 200, 218) }
        : PosStyle{ rgba(100, 122, 148, 0.09f), rgba(100, 122, 148, 0.20f), rgba(59, 81, 107) };
}

bool createUiDCRenderTarget(ID2D1Factory* factory,
                            ComPtr<ID2D1DCRenderTarget>& out) {
    out.Reset();
    if (!factory) return false;
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    return SUCCEEDED(factory->CreateDCRenderTarget(&props, &out)) && out != nullptr;
}

void applyWindowTheme(HWND hwnd, bool dark) {
    if (!hwnd) return;
    BOOL useDark = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &useDark, sizeof(useDark));

    const UiPalette pal = getPalette(dark);
    COLORREF captionCol = pal.canvasBgRef;
    DwmSetWindowAttribute(hwnd, kDwmwaCaptionColor, &captionCol, sizeof(captionCol));
    COLORREF borderCol = pal.windowBorderRef;
    DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &borderCol, sizeof(borderCol));
}

void drawAppIcon(ID2D1RenderTarget* rt,
                 const RectF& destRect,
                 float dpiScale,
                 float opacity) {
    if (!rt || destRect.empty()) return;
    int targetPx = std::max(16, static_cast<int>(std::ceil(std::max(destRect.width(), destRect.height()) * std::max(1.0f, dpiScale))));
    const CachedIconImage* img = getCachedAppIconFrame(targetPx);
    if (!img || img->width == 0 || img->height == 0 || img->pbgra.empty()) return;

    D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1Bitmap> bmp;
    if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(img->width, img->height),
                                   img->pbgra.data(), img->width * 4,
                                   bmpProps, &bmp)) && bmp) {
        rt->DrawBitmap(bmp.Get(),
                       D2D1::RectF(destRect.left, destRect.top, destRect.right, destRect.bottom),
                       opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
}

std::wstring pickLatinFontFamily(IDWriteFactory* dwrite, bool display) {
    if (display && hasFontFamily(dwrite, L"Segoe UI Variable Display")) {
        return L"Segoe UI Variable Display";
    }
    if (hasFontFamily(dwrite, L"Segoe UI Variable Text")) {
        return L"Segoe UI Variable Text";
    }
    return L"Segoe UI";
}

std::wstring pickCjkFontFamily(IDWriteFactory* dwrite, UiLang uiLang) {
    ComPtr<IDWriteFontCollection> coll;
    if (dwrite) dwrite->GetSystemFontCollection(&coll);
    auto pickFirst = [&](std::initializer_list<const wchar_t*> names) -> std::wstring {
        for (const wchar_t* n : names) {
            if (hasFontFamily(coll.Get(), n)) return n;
        }
        return L"Microsoft YaHei UI";
    };
    switch (uiLang) {
        case UiLang::ZhHant:
            return pickFirst({ L"Microsoft JhengHei UI", L"Microsoft JhengHei", L"Microsoft YaHei UI", L"Microsoft YaHei" });
        case UiLang::Ja:
            return pickFirst({ L"Yu Gothic UI", L"Meiryo UI", L"Yu Gothic", L"Microsoft YaHei UI" });
        case UiLang::Ko:
            return pickFirst({ L"Malgun Gothic", L"Microsoft YaHei UI" });
        default:
            return pickFirst({ L"Microsoft YaHei UI", L"Microsoft YaHei" });
    }
}

const wchar_t* preferredEditFontForUiLang(UiLang uiLang) {
    switch (uiLang) {
        case UiLang::ZhHans: return L"Microsoft YaHei UI";
        case UiLang::ZhHant: return L"Microsoft JhengHei UI";
        case UiLang::Ja:     return L"Yu Gothic UI";
        case UiLang::Ko:     return L"Malgun Gothic";
        default:             return L"Segoe UI";
    }
}

const wchar_t* ResolvedFontFamilies::familyFor(FontSlot slot) const {
    switch (slot) {
        case FontSlot::Display: return display.c_str();
        case FontSlot::Cjk:     return cjk.c_str();
        case FontSlot::Ui:
        default:                return ui.c_str();
    }
}

const wchar_t* ResolvedFontFamilies::localeFor(FontSlot slot) const {
    return (slot == FontSlot::Cjk) ? cjkLocale.c_str() : uiLocale.c_str();
}

ResolvedFontFamilies resolveFontFamilies(IDWriteFactory* dwrite, UiLang uiLang) {
    ResolvedFontFamilies f;
    ComPtr<IDWriteFontCollection> coll;
    if (dwrite) {
        dwrite->GetSystemFontCollection(&coll);
    }

    const bool cjkPrimary = (uiLang == UiLang::ZhHans || uiLang == UiLang::ZhHant ||
                             uiLang == UiLang::Ja || uiLang == UiLang::Ko);
    f.isCjkPrimary = cjkPrimary;
    f.uiLocale = preferredLocaleForUiLang(uiLang);
    f.cjk = pickCjkFontFamily(dwrite, cjkPrimary ? uiLang : UiLang::ZhHans);
    f.cjkLocale = cjkPrimary ? f.uiLocale : L"zh-cn";

    if (cjkPrimary) {
        f.display = f.cjk;
        f.ui = f.cjk;
    } else if (uiLang == UiLang::Ar) {
        f.display = hasFontFamily(coll.Get(), L"Segoe UI") ? L"Segoe UI" : L"Segoe UI Variable Text";
        f.ui = f.display;
    } else {
        const bool hasVarText = hasFontFamily(coll.Get(), L"Segoe UI Variable Text");
        f.display = hasFontFamily(coll.Get(), L"Segoe UI Variable Display")
            ? L"Segoe UI Variable Display"
            : (hasVarText ? L"Segoe UI Variable Text" : L"Segoe UI");
        f.ui = hasVarText ? L"Segoe UI Variable Text" : L"Segoe UI";
    }
    return f;
}

DWRITE_FONT_WEIGHT toDWriteWeight(TextWeight weight) {
    return (weight == TextWeight::Semibold) ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
}

FontMetricsDip queryFontMetricsDip(IDWriteFactory* dwrite,
                                   const wchar_t* family,
                                   DWRITE_FONT_WEIGHT weight,
                                   float fontSize,
                                   float lineSpacingDip) {
    FontMetricsDip out{};
    out.fontSize = fontSize;
    out.ascent = fontSize * 0.85f;
    out.descent = fontSize * 0.22f;
    out.capHeight = fontSize * 0.70f;
    out.xHeight = fontSize * 0.52f;

    if (dwrite && family) {
        ComPtr<IDWriteFontCollection> coll;
        if (SUCCEEDED(dwrite->GetSystemFontCollection(&coll)) && coll) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(coll->FindFamilyName(family, &idx, &exists)) && exists) {
                ComPtr<IDWriteFontFamily> fam;
                if (SUCCEEDED(coll->GetFontFamily(idx, &fam)) && fam) {
                    ComPtr<IDWriteFont> font;
                    if (SUCCEEDED(fam->GetFirstMatchingFont(weight, DWRITE_FONT_STRETCH_NORMAL,
                                                            DWRITE_FONT_STYLE_NORMAL, &font)) && font) {
                        DWRITE_FONT_METRICS fm{};
                        font->GetMetrics(&fm);
                        if (fm.designUnitsPerEm > 0) {
                            float scale = fontSize / static_cast<float>(fm.designUnitsPerEm);
                            out.ascent = fm.ascent * scale;
                            out.descent = fm.descent * scale;
                            out.capHeight = (fm.capHeight > 0) ? (fm.capHeight * scale) : (fontSize * 0.70f);
                            out.xHeight = (fm.xHeight > 0) ? (fm.xHeight * scale) : (out.capHeight * 0.74f);
                        }
                    }
                }
            }
        }
    }

    float naturalH = out.ascent + out.descent;
    if (lineSpacingDip > 0.0f) {
        float halfLead = std::max(0.0f, (lineSpacingDip - naturalH) * 0.5f);
        out.lineHeight = lineSpacingDip;
        out.baseline = out.ascent + halfLead;
    } else {
        out.lineHeight = naturalH;
        out.baseline = out.ascent;
    }
    out.opticalMidOffset = out.baseline - out.capHeight * 0.5f;
    return out;
}

float computeCenteredBaseline(IDWriteFactory* dwrite,
                              const wchar_t* family,
                              DWRITE_FONT_WEIGHT weight,
                              float fontSize,
                              float lineSpacingDip) {
    return queryFontMetricsDip(dwrite, family, weight, fontSize, lineSpacingDip).baseline;
}

bool createTextFormat(IDWriteFactory* dwrite,
                      const wchar_t* family,
                      const wchar_t* locale,
                      DWRITE_FONT_WEIGHT weight,
                      float fontSize,
                      bool wrap,
                      float lineSpacingDip,
                      ComPtr<IDWriteTextFormat>& out) {
    out.Reset();
    if (!dwrite) return false;
    HRESULT hr = dwrite->CreateTextFormat(
        family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, fontSize, locale ? locale : L"en-us", &out);
    if (FAILED(hr) || !out) return false;

    out->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (lineSpacingDip > 0.0f) {
        float baseline = computeCenteredBaseline(dwrite, family, weight, fontSize, lineSpacingDip);
        out->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineSpacingDip, baseline);
    }
    return true;
}

bool createTextFormatForRole(IDWriteFactory* dwrite,
                             const ResolvedFontFamilies& families,
                             const TextRoleSpec& spec,
                             TextWeight weight,
                             ComPtr<IDWriteTextFormat>& out,
                             FontMetricsDip* outMetrics) {
    float fontSize = spec.sizeDip;
    float lineSpacing = spec.lineSpacingDip;
    if (families.isCjkPrimary) {
        if (spec.role == TextRole::Section) {
            fontSize = 11.5f;
        } else if (spec.role == TextRole::Caption || spec.role == TextRole::CaptionWrap) {
            fontSize = 12.0f;
            if (lineSpacing > 0.0f) lineSpacing = 17.5f;
        } else if (spec.role == TextRole::Subtitle) {
            fontSize = 12.5f;
        } else if (spec.role == TextRole::Body || spec.role == TextRole::BodyWrap) {
            fontSize = 13.0f;
            if (lineSpacing > 0.0f) lineSpacing = 19.0f;
        }
    }
    const wchar_t* fam = families.familyFor(spec.font);
    const DWRITE_FONT_WEIGHT dw = toDWriteWeight(weight);
    if (outMetrics) {
        *outMetrics = queryFontMetricsDip(dwrite, fam, dw, fontSize, lineSpacing);
    }
    return createTextFormat(dwrite,
                            fam,
                            families.localeFor(spec.font),
                            dw,
                            fontSize,
                            spec.wrap,
                            lineSpacing,
                            out);
}

std::vector<HighlightRange16> buildCleanHighlightRanges16(const std::string& utf8Text,
                                                          const std::vector<TextSpan>& utf8Spans) {
    std::vector<HighlightRange16> out;
    if (utf8Text.empty() || utf8Spans.empty()) return out;

    std::wstring wide = utf8ToWide(utf8Text);
    for (const auto& sp : utf8Spans) {
        uint32_t s16 = 0, l16 = 0;
        utf8SpanToUtf16Span(utf8Text, sp.start, sp.length, s16, l16);
        if (l16 == 0 || s16 >= wide.size()) continue;
        uint32_t e16 = std::min<uint32_t>(static_cast<uint32_t>(wide.size()), s16 + l16);

        while (s16 < e16 && (std::iswspace(wide[s16]) || wide[s16] == 0x3000 || wide[s16] == 0x00A0)) {
            ++s16;
        }
        while (e16 > s16 && (std::iswspace(wide[e16 - 1]) || wide[e16 - 1] == 0x3000 || wide[e16 - 1] == 0x00A0)) {
            --e16;
        }
        if (e16 > s16) {
            out.push_back({ s16, e16 - s16 });
        }
    }
    return out;
}

void drawAlignedPosBadge(ID2D1RenderTarget* rt,
                         const std::string& pos,
                         IDWriteTextLayout* posLayout,
                         float posFontSize,
                         IDWriteTextLayout* defLayout,
                         float defFontSize,
                         float x,
                         float defY,
                         float pillW,
                         float pillH,
                         bool dark,
                         float alpha) {
    if (!rt || !posLayout || pos.empty()) return;

    float defBaseline = defFontSize * 1.12f;
    if (defLayout) {
        DWRITE_LINE_METRICS dl{};
        UINT32 cnt = 0;
        if (SUCCEEDED(defLayout->GetLineMetrics(&dl, 1, &cnt)) && cnt >= 1) {
            defBaseline = dl.baseline;
        }
    }
    float defOpticalMidY = defY + defBaseline - defFontSize * 0.35f;

    float pillTop = std::round((defOpticalMidY - pillH * 0.5f) * 2.0f) * 0.5f;
    float pillBot = pillTop + pillH;

    DWRITE_TEXT_METRICS pm{};
    posLayout->GetMetrics(&pm);
    float posBaseline = posFontSize * 0.85f;
    {
        DWRITE_LINE_METRICS pl{};
        UINT32 cnt = 0;
        if (SUCCEEDED(posLayout->GetLineMetrics(&pl, 1, &cnt)) && cnt >= 1) {
            posBaseline = pl.baseline;
        }
    }
    float posTextOriginY = (pillTop + pillH * 0.5f) - (posBaseline - posFontSize * 0.31f);
    float posTextOriginX = x + (pillW - pm.width) * 0.5f;

    PosStyle st = getPosStyle(pos, dark);
    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, fgBr;
    rt->CreateSolidColorBrush(withAlpha(st.bg, alpha), &bgBr);
    rt->CreateSolidColorBrush(withAlpha(st.border, alpha), &bdBr);
    rt->CreateSolidColorBrush(withAlpha(st.fg, alpha), &fgBr);

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(x, pillTop, x + pillW, pillBot), kRadiusPill, kRadiusPill);
    rt->FillRoundedRectangle(rr, bgBr.Get());
    rt->DrawRoundedRectangle(rr, bdBr.Get(), 0.75f);
    rt->DrawTextLayout(D2D1::Point2F(posTextOriginX, posTextOriginY), posLayout, fgBr.Get());
}

void drawEditorialHighlights(ID2D1RenderTarget* rt,
                             IDWriteTextLayout* layout,
                             float originX,
                             float originY,
                             const std::vector<HighlightRange16>& ranges,
                             const UiPalette& pal,
                             float fontSize,
                             bool isCjk,
                             float alpha) {
    if (!rt || !layout || ranges.empty() || alpha <= 0.01f) return;

    UINT32 lineCount = 0;
    layout->GetLineMetrics(nullptr, 0, &lineCount);
    std::vector<DWRITE_LINE_METRICS> lineMetrics(lineCount);
    if (lineCount > 0) {
        layout->GetLineMetrics(lineMetrics.data(), lineCount, &lineCount);
    }
    struct LineBand {
        float top;
        float bottom;
        float baseline;
    };
    std::vector<LineBand> bands;
    bands.reserve(lineCount);
    float curY = originY;
    for (UINT32 i = 0; i < lineCount; ++i) {
        bands.push_back({ curY, curY + lineMetrics[i].height, curY + lineMetrics[i].baseline });
        curY += lineMetrics[i].height;
    }

    auto findBaselineForMetric = [&](const DWRITE_HIT_TEST_METRICS& m) -> float {
        float midY = m.top + m.height * 0.5f;
        for (const auto& b : bands) {
            if (midY >= b.top - 0.5f && midY <= b.bottom + 0.5f) {
                return b.baseline;
            }
        }
        return m.top + fontSize * 1.05f;
    };

    ComPtr<ID2D1SolidColorBrush> bgBr, ulBr;
    rt->CreateSolidColorBrush(withAlpha(pal.hlBg, alpha), &bgBr);
    rt->CreateSolidColorBrush(withAlpha(pal.hlUnderline, alpha), &ulBr);
    if (!bgBr || !ulBr) return;

    const float padX = isCjk ? 1.2f : 1.6f;

    for (const auto& r : ranges) {
        if (r.length == 0) continue;
        UINT32 count = 0;
        layout->HitTestTextRange(r.start, r.length, originX, originY, nullptr, 0, &count);
        if (count == 0) continue;
        std::vector<DWRITE_HIT_TEST_METRICS> metrics(count);
        if (FAILED(layout->HitTestTextRange(r.start, r.length, originX, originY,
                                            metrics.data(), count, &count))) {
            continue;
        }
        for (UINT32 i = 0; i < count; ++i) {
            const auto& m = metrics[i];
            if (m.width <= 0.5f) continue;

            float baseline = findBaselineForMetric(m);
            float top = isCjk
                ? (baseline - fontSize * 0.90f)
                : (baseline - fontSize * 0.84f);
            float bot = baseline + fontSize * 0.28f;

            float left = std::max(originX - 1.5f, m.left - padX);
            float right = m.left + m.width + padX;

            D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
                D2D1::RectF(left, top, right, bot), kRadiusHighlight, kRadiusHighlight);
            rt->FillRoundedRectangle(pill, bgBr.Get());

            float ulInset = std::min(2.0f, (right - left) * 0.12f);
            float ulH = 1.4f;
            D2D1_ROUNDED_RECT ul = D2D1::RoundedRect(
                D2D1::RectF(left + ulInset, bot - ulH, right - ulInset, bot),
                0.7f, 0.7f);
            rt->FillRoundedRectangle(ul, ulBr.Get());
        }
    }
}

void drawSpeakerGlyph(ID2D1Factory* factory,
                      ID2D1RenderTarget* rt,
                      const RectF& btnRect,
                      bool hovered,
                      bool pulsing,
                      float pulsePhase,
                      const UiPalette& pal) {
    if (!factory || !rt) return;

    ComPtr<ID2D1SolidColorBrush> br;
    if (hovered || pulsing) {
        rt->CreateSolidColorBrush(
            pulsing ? pal.accentSoft : pal.controlHover, &br);
        D2D1_ROUNDED_RECT bg = D2D1::RoundedRect(
            D2D1::RectF(btnRect.left, btnRect.top, btnRect.right, btnRect.bottom), kRadiusControl, kRadiusControl);
        rt->FillRoundedRectangle(bg, br.Get());
    }

    D2D1_COLOR_F iconCol = (hovered || pulsing) ? pal.accentText : pal.textMuted;
    rt->CreateSolidColorBrush(iconCol, &br);

    float cx = (btnRect.left + btnRect.right) * 0.5f;
    float cy = (btnRect.top + btnRect.bottom) * 0.5f;

    ComPtr<ID2D1PathGeometry> cone;
    if (SUCCEEDED(factory->CreatePathGeometry(&cone))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(cone->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx - 5.2f, cy - 2.0f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(cx - 2.8f, cy - 2.0f));
            sink->AddLine(D2D1::Point2F(cx + 0.3f, cy - 4.7f));
            sink->AddLine(D2D1::Point2F(cx + 0.3f, cy + 4.7f));
            sink->AddLine(D2D1::Point2F(cx - 2.8f, cy + 2.0f));
            sink->AddLine(D2D1::Point2F(cx - 5.2f, cy + 2.0f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->FillGeometry(cone.Get(), br.Get());
        }
    }

    auto drawArc = [&](float radius, float alphaMul) {
        ComPtr<ID2D1SolidColorBrush> arcBr;
        rt->CreateSolidColorBrush(withAlpha(iconCol, alphaMul), &arcBr);
        ComPtr<ID2D1PathGeometry> arc;
        if (SUCCEEDED(factory->CreatePathGeometry(&arc))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(arc->Open(&sink))) {
                float dy = radius * 0.68f;
                float dx = radius * 0.72f;
                sink->BeginFigure(D2D1::Point2F(cx + 0.9f + dx * 0.4f, cy - dy), D2D1_FIGURE_BEGIN_HOLLOW);
                D2D1_ARC_SEGMENT seg{};
                seg.point = D2D1::Point2F(cx + 0.9f + dx * 0.4f, cy + dy);
                seg.size = D2D1::SizeF(radius, radius);
                seg.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
                seg.arcSize = D2D1_ARC_SIZE_SMALL;
                sink->AddArc(seg);
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(arc.Get(), arcBr.Get(), 1.35f);
            }
        }
    };

    float w1 = pulsing ? (0.45f + 0.55f * std::sin(pulsePhase * 6.28318f)) : 0.88f;
    float w2 = pulsing ? (0.45f + 0.55f * std::sin((pulsePhase - 0.25f) * 6.28318f)) : 0.55f;
    drawArc(3.3f, w1);
    drawArc(5.8f, w2);
}

namespace {
constexpr float kLemmaChipPadL   = 7.0f;
constexpr float kLemmaArrowW     = 8.0f;
constexpr float kLemmaArrowGap   = 4.5f;
constexpr float kLemmaChipPadR   = 7.5f;
} // namespace

float measureLemmaChipWidth(IDWriteTextLayout* wordLayout) {
    if (!wordLayout) return 0.0f;
    DWRITE_TEXT_METRICS tm{};
    wordLayout->GetMetrics(&tm);
    return std::ceil(kLemmaChipPadL + kLemmaArrowW + kLemmaArrowGap + tm.width + kLemmaChipPadR);
}

void drawLemmaChip(ID2D1Factory* factory,
                   ID2D1RenderTarget* rt,
                   IDWriteFactory* dwrite,
                   const RectF& chipRect,
                   IDWriteTextLayout* wordLayout,
                   const std::wstring& wordText,
                   bool isReturnArrow,
                   bool hovered,
                   const UiPalette& pal,
                   bool dark,
                   float alpha) {
    if (!rt || !wordLayout || chipRect.empty() || alpha <= 0.01f) return;

    D2D1_COLOR_F bgCol = hovered ? withAlpha(pal.lemmaText, (dark ? 0.22f : 0.16f) * alpha) : withAlpha(pal.lemmaBg, alpha);
    D2D1_COLOR_F bdCol = hovered ? withAlpha(pal.lemmaText, (dark ? 0.55f : 0.45f) * alpha) : withAlpha(pal.lemmaBorder, alpha);
    D2D1_COLOR_F fgCol = withAlpha(pal.lemmaText, alpha);

    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, fgBr;
    rt->CreateSolidColorBrush(bgCol, &bgBr);
    rt->CreateSolidColorBrush(bdCol, &bdBr);
    rt->CreateSolidColorBrush(fgCol, &fgBr);

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(chipRect.left, chipRect.top, chipRect.right, chipRect.bottom),
        kRadiusPill, kRadiusPill);
    rt->FillRoundedRectangle(rr, bgBr.Get());
    rt->DrawRoundedRectangle(rr, bdBr.Get(), 0.75f);

    const float midY = (chipRect.top + chipRect.bottom) * 0.5f;
    const float ax0 = chipRect.left + kLemmaChipPadL;
    const float ax1 = ax0 + kLemmaArrowW;

    // Draw crisp rounded vector arrow mathematically centered on pill centerline `midY`
    if (factory) {
        ComPtr<ID2D1StrokeStyle> stroke;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND);
        factory->CreateStrokeStyle(sp, nullptr, 0, &stroke);

        if (!isReturnArrow) {
            // Clean left arrow (←) centered symmetrically on midY
            rt->DrawLine(D2D1::Point2F(ax0 + 1.0f, midY), D2D1::Point2F(ax1 - 0.5f, midY),
                         fgBr.Get(), 1.25f, stroke.Get());
            ComPtr<ID2D1PathGeometry> head;
            if (SUCCEEDED(factory->CreatePathGeometry(&head))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(head->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(ax0 + 3.6f, midY - 2.65f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(D2D1::Point2F(ax0 + 0.7f, midY));
                    sink->AddLine(D2D1::Point2F(ax0 + 3.6f, midY + 2.65f));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    rt->DrawGeometry(head.Get(), fgBr.Get(), 1.25f, stroke.Get());
                }
            }
        } else {
            // Clean return hook arrow (↩) centered symmetrically on midY
            const float topY = midY - 1.6f;
            const float botY = midY + 2.4f;
            ComPtr<ID2D1PathGeometry> hook;
            if (SUCCEEDED(factory->CreatePathGeometry(&hook))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(hook->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(ax0 + 1.8f, botY), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(D2D1::Point2F(ax1 - 2.3f, botY));
                    D2D1_ARC_SEGMENT arc{};
                    arc.point = D2D1::Point2F(ax1 - 2.3f, topY);
                    arc.size = D2D1::SizeF(2.0f, (botY - topY) * 0.5f);
                    arc.sweepDirection = D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE;
                    arc.arcSize = D2D1_ARC_SIZE_SMALL;
                    sink->AddArc(arc);
                    sink->AddLine(D2D1::Point2F(ax0 + 1.0f, topY));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    rt->DrawGeometry(hook.Get(), fgBr.Get(), 1.2f, stroke.Get());
                }
            }
            ComPtr<ID2D1PathGeometry> head;
            if (SUCCEEDED(factory->CreatePathGeometry(&head))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(head->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(ax0 + 3.2f, topY - 2.1f), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(D2D1::Point2F(ax0 + 0.8f, topY));
                    sink->AddLine(D2D1::Point2F(ax0 + 3.2f, topY + 2.1f));
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                    sink->Close();
                    rt->DrawGeometry(head.Get(), fgBr.Get(), 1.2f, stroke.Get());
                }
            }
        }
    }

    // Center the word optically on the exact same `midY` using physical DirectWrite font metrics
    float fontSize = wordLayout->GetFontSize();
    if (fontSize <= 1.0f) fontSize = 11.0f;
    wchar_t famBuf[128]{};
    wordLayout->GetFontFamilyName(famBuf, 128);
    FontMetricsDip fm = queryFontMetricsDip(dwrite, famBuf[0] ? famBuf : L"Segoe UI",
                                            wordLayout->GetFontWeight(), fontSize);
    float baseline = fm.baseline;
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    if (SUCCEEDED(wordLayout->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) {
        baseline = lm.baseline;
    }

    bool hasUpperOrWide = false;
    for (wchar_t ch : wordText) {
        if (ch > 0x024F || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9')) {
            hasUpperOrWide = true;
            break;
        }
    }
    const float opticalH = hasUpperOrWide ? fm.capHeight : fm.xHeight;
    const float textX = ax1 + kLemmaArrowGap;
    const float textY = midY - (baseline - opticalH * 0.5f);
    rt->DrawTextLayout(D2D1::Point2F(textX, textY), wordLayout, fgBr.Get());
}

std::wstring formatNumberWithCommas(size_t value) {
    std::wstring s = std::to_wstring(value);
    if (s.size() <= 3) return s;
    std::wstring out;
    out.reserve(s.size() + s.size() / 3);
    size_t rem = s.size() % 3;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i > 0 && ((i - rem) % 3 == 0)) out.push_back(L',');
        out.push_back(s[i]);
    }
    return out;
}

} // namespace ui
} // namespace hoverdict
