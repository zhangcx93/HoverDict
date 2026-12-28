#pragma once

#include "test_harness.h"

#include "common/types.h"
#include "common/utf8.h"
#include "ui/word_highlight_core.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace hoverdict::test_ocr {

inline void fillBoxBgra(CapturedImage& img, int l, int t, int r, int b, uint8_t cr, uint8_t cg, uint8_t cb) {
    for (int y = std::max(0, t); y < std::min(img.height, b); ++y) {
        for (int x = std::max(0, l); x < std::min(img.width, r); ++x) {
            const size_t idx = (static_cast<size_t>(y) * img.width + x) * 4;
            img.bgra[idx + 0] = cb;
            img.bgra[idx + 1] = cg;
            img.bgra[idx + 2] = cr;
            img.bgra[idx + 3] = 255;
        }
    }
}

// Compact 1-line OcrLineBox constructor eliminating repetitive manual coordinate blocks.
inline OcrLineBox makeOcrLine(int left,
                              int top,
                              int height,
                              const std::vector<std::string>& wordTokens,
                              int spacePx = 6,
                              int charPx = 9,
                              const std::string& joinSep = " ") {
    OcrLineBox line;
    int curX = left;
    for (size_t i = 0; i < wordTokens.size(); ++i) {
        if (i > 0) {
            line.text += joinSep;
            curX += spacePx;
        }
        const auto& tok = wordTokens[i];
        line.text += tok;
        size_t units = 0;
        for (size_t p = 0; p < tok.size(); ) {
            const uint32_t cp = decodeUtf8Codepoint(tok, p);
            units += (isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp)) ? 2u : 1u;
        }
        const int w = std::max(charPx, static_cast<int>(units) * charPx);
        line.words.push_back({ tok, { curX, top, curX + w, top + height } });
        curX += w;
    }
    line.screenRect = { left, top, std::max(left + 1, curX), top + height };
    return line;
}

struct RenderedGlyphSpan {
    std::string text;
    RectI screenRect;
};

inline std::vector<RenderedGlyphSpan> drawRealisticLine(CapturedImage& img,
                                                        int startX,
                                                        int baseTopY,
                                                        int fontH,
                                                        int latinSpacePx,
                                                        uint8_t fgR, uint8_t fgG, uint8_t fgB,
                                                        uint8_t bgR, uint8_t bgG, uint8_t bgB,
                                                        const std::string& utf8Text) {
    std::vector<RenderedGlyphSpan> spans;
    const float pxScale = std::max(1.0f, img.pixelScale);
    int curPx = static_cast<int>(std::lround(startX * pxScale));
    const int topPx = static_cast<int>(std::lround(baseTopY * pxScale));
    const int hPx = std::max(8, static_cast<int>(std::lround(fontH * pxScale)));
    const int xHeightTop = topPx + (hPx * 3) / 10;
    const int baseBot = topPx + (hPx * 82) / 100;
    const int descBot = topPx + hPx;
    const int gapPx = std::max(1, static_cast<int>(std::lround(1.5f * pxScale)));
    const int spacePx = std::max(2, static_cast<int>(std::lround(latinSpacePx * pxScale)));

    for (size_t pos = 0; pos < utf8Text.size(); ) {
        const size_t b0 = pos;
        const uint32_t cp = decodeUtf8Codepoint(utf8Text, pos);
        std::string ch = utf8Text.substr(b0, pos - b0);
        if (cp == ' ') {
            curPx += spacePx;
            continue;
        }

        const bool isCjk = isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp) || (cp >= 0x3001 && cp <= 0x303F);
        int gw = 0;
        int gt = topPx;
        int gb = baseBot;

        if (isCjk) {
            gw = std::max(6, static_cast<int>(std::lround(hPx * 0.90f)));
            gt = topPx + std::max(1, hPx / 12);
            gb = topPx + static_cast<int>(std::lround(hPx * 0.92f));
            fillBoxBgra(img, curPx, gt, curPx + gw, gb, fgR, fgG, fgB);
            const int inset = std::max(2, gw / 5);
            fillBoxBgra(img, curPx + inset, gt + inset, curPx + gw - inset, gb - inset, bgR, bgG, bgB);
            fillBoxBgra(img, curPx + gw / 2 - 1, gt, curPx + gw / 2 + 1, gb, fgR, fgG, fgB);
            fillBoxBgra(img, curPx, (gt + gb) / 2 - 1, curPx + gw, (gt + gb) / 2 + 1, fgR, fgG, fgB);
        } else {
            const bool isNarrow = (cp == 'i' || cp == 'l' || cp == 'I' || cp == 't' || cp == 'f' || cp == 'r' || cp == '1');
            const bool isWide = (cp == 'm' || cp == 'w' || cp == 'M' || cp == 'W');
            const bool isUpper = isUnicodeUpperCp(cp);
            const bool isAsc = isUpper || cp == 't' || cp == 'f' || cp == 'h' || cp == 'l' || cp == 'b' || cp == 'd' || cp == 'k';
            const bool isDesc = (cp == 'g' || cp == 'p' || cp == 'q' || cp == 'y' || cp == 'j');
            const bool hasDots = (cp == 0x00FC || cp == 0x00F6 || cp == 0x00E4 || cp == 'i' || cp == 'j');

            const float wf = isNarrow ? 0.28f : (isWide ? 0.76f : (isUpper ? 0.62f : 0.50f));
            gw = std::max(2, static_cast<int>(std::lround(hPx * wf)));
            gt = isAsc ? topPx : xHeightTop;
            gb = isDesc ? descBot : baseBot;

            const int stroke = std::max(1, static_cast<int>(std::lround(1.8f * pxScale)));
            if (gw >= stroke * 2 + 1) {
                fillBoxBgra(img, curPx, gt, curPx + stroke, gb, fgR, fgG, fgB);
                fillBoxBgra(img, curPx + gw - stroke, gt, curPx + gw, gb, fgR, fgG, fgB);
                fillBoxBgra(img, curPx, gt, curPx + gw, gt + stroke, fgR, fgG, fgB);
                fillBoxBgra(img, curPx, gb - stroke, curPx + gw, gb, fgR, fgG, fgB);
            } else {
                fillBoxBgra(img, curPx, gt, curPx + gw, gb, fgR, fgG, fgB);
            }
            if (hasDots) {
                const int dotTop = std::max(topPx, xHeightTop - std::max(3, hPx / 5));
                const int dotH = std::max(2, static_cast<int>(std::lround(1.6f * pxScale)));
                fillBoxBgra(img, curPx, dotTop, curPx + std::max(2, gw / 3), dotTop + dotH, fgR, fgG, fgB);
                if (gw >= 5) {
                    fillBoxBgra(img, curPx + gw - std::max(2, gw / 3), dotTop, curPx + gw, dotTop + dotH, fgR, fgG, fgB);
                }
                gt = std::min(gt, dotTop);
            }
        }

        RectI sr{
            img.screenX + static_cast<int>(std::floor(curPx / pxScale)),
            img.screenY + static_cast<int>(std::floor(gt / pxScale)),
            img.screenX + static_cast<int>(std::ceil((curPx + gw) / pxScale)),
            img.screenY + static_cast<int>(std::ceil(gb / pxScale))
        };
        spans.push_back({ ch, sr });
        curPx += gw + gapPx;
    }
    return spans;
}

inline RectI unionSpans(const std::vector<RenderedGlyphSpan>& spans, size_t a, size_t b) {
    RectI u = spans[a].screenRect;
    for (size_t i = a + 1; i <= b; ++i) {
        u.left = std::min(u.left, spans[i].screenRect.left);
        u.top = std::min(u.top, spans[i].screenRect.top);
        u.right = std::max(u.right, spans[i].screenRect.right);
        u.bottom = std::max(u.bottom, spans[i].screenRect.bottom);
    }
    return u;
}

#ifdef _WIN32
inline bool hasGdiCjkFont(const wchar_t* faceName) {
    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) return false;
    HFONT hf = CreateFontW(-24, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, faceName);
    if (!hf) {
        DeleteDC(hdc);
        return false;
    }
    HGDIOBJ old = SelectObject(hdc, hf);
    const wchar_t sample = L'\x82F6';
    WORD gid = 0;
    const bool ok = (GetGlyphIndicesW(hdc, &sample, 1, &gid, GGI_MARK_NONEXISTING_GLYPHS) == 1 && gid != 0xFFFF);
    SelectObject(hdc, old);
    DeleteObject(hf);
    DeleteDC(hdc);
    return ok;
}

inline CapturedImage renderTestTextBitmap(int w, int h, COLORREF bg, COLORREF fg,
                                          const wchar_t* fontName, int fontPx, int weight,
                                          const std::wstring& text, bool darkOutline,
                                          uint32_t dpi = 96) {
    CapturedImage img;
    img.width = w;
    img.height = h;
    img.dpi = dpi;
    img.bgra.resize(static_cast<size_t>(w) * h * 4, 255);

    HDC hdc = CreateCompatibleDC(nullptr);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hbmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = SelectObject(hdc, hbmp);

    HBRUSH br = CreateSolidBrush(bg);
    RECT rc{ 0, 0, w, h };
    FillRect(hdc, &rc, br);
    DeleteObject(br);

    HFONT hf = CreateFontW(-fontPx, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, fontName);
    HGDIOBJ oldFont = SelectObject(hdc, hf);
    SetBkMode(hdc, TRANSPARENT);

    SIZE sz{};
    GetTextExtentPoint32W(hdc, text.c_str(), static_cast<int>(text.size()), &sz);
    const int x0 = (w - sz.cx) / 2;
    const int y0 = (h - sz.cy) / 2;

    if (darkOutline) {
        SetTextColor(hdc, RGB(12, 12, 12));
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                if (dx * dx + dy * dy > 10) continue;
                TextOutW(hdc, x0 + dx, y0 + dy, text.c_str(), static_cast<int>(text.size()));
            }
        }
    }
    SetTextColor(hdc, fg);
    TextOutW(hdc, x0, y0, text.c_str(), static_cast<int>(text.size()));
    GdiFlush();

    std::memcpy(img.bgra.data(), bits, img.bgra.size());
    for (size_t i = 3; i < img.bgra.size(); i += 4) img.bgra[i] = 255;

    SelectObject(hdc, oldFont);
    DeleteObject(hf);
    SelectObject(hdc, oldBmp);
    DeleteObject(hbmp);
    DeleteDC(hdc);
    return img;
}

inline bool renderRealFontLineWin(const std::wstring& fontName,
                                  int fontPx,
                                  uint32_t dpi,
                                  COLORREF bgColor,
                                  COLORREF fgColor,
                                  const std::vector<std::wstring>& segments,
                                  CapturedImage& outImg,
                                  std::vector<RectI>& outSegRects,
                                  const std::wstring& cjkFontName = L"") {
    outSegRects.clear();
    const int imgW = 920;
    const int imgH = 110;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = imgW;
    bmi.bmiHeader.biHeight = -imgH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }
    HGDIOBJ oldBmp = SelectObject(memDc, dib);

    HBRUSH bgBr = CreateSolidBrush(bgColor);
    RECT fullRc{ 0, 0, imgW, imgH };
    FillRect(memDc, &fullRc, bgBr);
    DeleteObject(bgBr);

    HFONT font = CreateFontW(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, fontName.c_str());
    HFONT cjkFont = cjkFontName.empty() ? nullptr :
                    CreateFontW(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, cjkFontName.c_str());
    HGDIOBJ oldFont = SelectObject(memDc, font);
    SetBkMode(memDc, TRANSPARENT);
    SetTextColor(memDc, fgColor);

    const int textX = 36;
    const int textY = 38;
    TEXTMETRICW tm{};
    GetTextMetricsW(memDc, &tm);
    const int lineTop = textY + std::max(0, static_cast<int>(tm.tmInternalLeading) / 2);
    const int lineBot = textY + static_cast<int>(tm.tmHeight);

    outImg = CapturedImage{};
    outImg.screenX = 1200;
    outImg.screenY = 1180;
    outImg.width = imgW;
    outImg.height = imgH;
    outImg.dpi = dpi;
    outImg.pixelScale = 1.0f;

    if (!cjkFont) {
        std::wstring fullLine;
        for (const auto& s : segments) fullLine += s;
        TextOutW(memDc, textX, textY, fullLine.c_str(), static_cast<int>(fullLine.size()));
        GdiFlush();
        std::wstring prefix;
        int prevRight = 0;
        for (const auto& seg : segments) {
            prefix += seg;
            SIZE sz{};
            GetTextExtentPoint32W(memDc, prefix.c_str(), static_cast<int>(prefix.size()), &sz);
            outSegRects.push_back({
                outImg.screenX + textX + prevRight,
                outImg.screenY + lineTop,
                outImg.screenX + textX + sz.cx,
                outImg.screenY + lineBot
            });
            prevRight = sz.cx;
        }
    } else {
        auto segHasCjk = [](const std::wstring& s) {
            for (wchar_t ch : s) if (ch >= 0x3000) return true;
            return false;
        };
        int curX = textX;
        for (const auto& seg : segments) {
            SelectObject(memDc, segHasCjk(seg) ? cjkFont : font);
            TextOutW(memDc, curX, textY, seg.c_str(), static_cast<int>(seg.size()));
            SIZE sz{};
            GetTextExtentPoint32W(memDc, seg.c_str(), static_cast<int>(seg.size()), &sz);
            outSegRects.push_back({
                outImg.screenX + curX,
                outImg.screenY + lineTop,
                outImg.screenX + curX + sz.cx,
                outImg.screenY + lineBot
            });
            curX += sz.cx;
        }
        GdiFlush();
    }

    outImg.bgra.resize(static_cast<size_t>(imgW) * imgH * 4);
    std::memcpy(outImg.bgra.data(), bits, outImg.bgra.size());

    SelectObject(memDc, oldFont);
    DeleteObject(font);
    if (cjkFont) DeleteObject(cjkFont);
    SelectObject(memDc, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return true;
}

inline bool renderRealFontWordsWin(const std::wstring& fontName,
                                   int fontPx,
                                   int weight,
                                   bool italic,
                                   uint32_t dpi,
                                   COLORREF bgColor,
                                   COLORREF fgColor,
                                   const std::vector<std::wstring>& words,
                                   const std::wstring& sep,
                                   CapturedImage& outImg,
                                   std::vector<RectI>& outInkRects,
                                   bool rtlOrder = false) {
    outInkRects.clear();
    const int imgW = 1120;
    const int imgH = 120;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = imgW;
    bmi.bmiHeader.biHeight = -imgH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }
    HGDIOBJ oldBmp = SelectObject(memDc, dib);

    HBRUSH bgBr = CreateSolidBrush(bgColor);
    RECT fullRc{ 0, 0, imgW, imgH };
    FillRect(memDc, &fullRc, bgBr);
    DeleteObject(bgBr);

    HFONT font = CreateFontW(-fontPx, 0, 0, 0, weight, italic ? TRUE : FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, fontName.c_str());
    HGDIOBJ oldFont = SelectObject(memDc, font);
    SetBkMode(memDc, TRANSPARENT);
    SetTextColor(memDc, fgColor);

    const int textX = 40;
    const int textY = 36;
    const int bgR = GetRValue(bgColor), bgG = GetGValue(bgColor), bgB = GetBValue(bgColor);

    std::vector<int> segX0, segX1;
    segX0.reserve(words.size());
    segX1.reserve(words.size());

    if (!rtlOrder) {
        std::wstring full;
        for (size_t i = 0; i < words.size(); ++i) {
            if (i > 0) full += sep;
            SIZE s0{};
            if (!full.empty()) GetTextExtentPoint32W(memDc, full.c_str(), static_cast<int>(full.size()), &s0);
            full += words[i];
            SIZE s1{};
            GetTextExtentPoint32W(memDc, full.c_str(), static_cast<int>(full.size()), &s1);
            segX0.push_back(textX + s0.cx);
            segX1.push_back(textX + s1.cx);
        }
        TextOutW(memDc, textX, textY, full.c_str(), static_cast<int>(full.size()));
    } else {
        SIZE sepSz{};
        if (!sep.empty()) GetTextExtentPoint32W(memDc, sep.c_str(), static_cast<int>(sep.size()), &sepSz);
        int curRight = imgW - 40;
        for (size_t i = 0; i < words.size(); ++i) {
            SIZE wSz{};
            GetTextExtentPoint32W(memDc, words[i].c_str(), static_cast<int>(words[i].size()), &wSz);
            const int wLeft = curRight - wSz.cx;
            ExtTextOutW(memDc, wLeft, textY, ETO_RTLREADING, nullptr,
                        words[i].c_str(), static_cast<UINT>(words[i].size()), nullptr);
            segX0.push_back(wLeft);
            segX1.push_back(curRight);
            curRight = wLeft - std::max(4, static_cast<int>(sepSz.cx));
        }
    }
    GdiFlush();

    outImg = CapturedImage{};
    outImg.screenX = 500;
    outImg.screenY = 400;
    outImg.width = imgW;
    outImg.height = imgH;
    outImg.dpi = dpi;
    outImg.pixelScale = 1.0f;
    outImg.bgra.resize(static_cast<size_t>(imgW) * imgH * 4);
    std::memcpy(outImg.bgra.data(), bits, outImg.bgra.size());

    for (size_t i = 0; i < words.size(); ++i) {
        const int xLo = std::max(0, segX0[i] - 2);
        const int xHi = std::min(imgW - 1, segX1[i] + 2);
        int minX = imgW, maxX = -1, minY = imgH, maxY = -1;
        for (int y = 8; y < imgH - 8; ++y) {
            const uint8_t* row = outImg.bgra.data() + static_cast<size_t>(y) * imgW * 4;
            for (int x = xLo; x <= xHi; ++x) {
                const int db = std::abs(static_cast<int>(row[x * 4 + 0]) - bgB);
                const int dg = std::abs(static_cast<int>(row[x * 4 + 1]) - bgG);
                const int dr = std::abs(static_cast<int>(row[x * 4 + 2]) - bgR);
                if (dr + dg + db >= 90) {
                    if (x < minX) minX = x;
                    if (x > maxX) maxX = x;
                    if (y < minY) minY = y;
                    if (y > maxY) maxY = y;
                }
            }
        }
        if (maxX >= minX && maxY >= minY) {
            outInkRects.push_back({
                outImg.screenX + minX, outImg.screenY + minY,
                outImg.screenX + maxX + 1, outImg.screenY + maxY + 1
            });
        } else {
            outInkRects.push_back({});
        }
    }

    SelectObject(memDc, oldFont);
    DeleteObject(font);
    SelectObject(memDc, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return true;
}

inline void verifyWordAtPositions(const char* label,
                                  const CapturedImage& baseImg,
                                  const std::string& utf8Word,
                                  const RectI& truthRect,
                                  int tolX,
                                  const WordLocateHint& hint = {},
                                  bool checkEdges = true) {
    if (truthRect.empty()) return;
    const float fracs3[3] = { 0.18f, 0.50f, 0.82f };
    const int nPos = checkEdges ? 3 : 1;
    for (int k = 0; k < nPos; ++k) {
        const float f = checkEdges ? fracs3[k] : 0.50f;
        CapturedImage img = baseImg;
        img.cursorX = truthRect.left + static_cast<int>(std::lround(truthRect.width() * f));
        img.cursorY = (truthRect.top + truthRect.bottom) / 2;

        WordLocateHint h = hint;
        h.allowSyntheticFallback = false;
        const RectI got = locateWordRectAtCursor(img, utf8Word, h);
        const bool ok = !got.empty() &&
                        std::abs(got.left - truthRect.left) <= tolX &&
                        std::abs(got.right - truthRect.right) <= tolX &&
                        got.top <= truthRect.top + 5 && got.bottom >= truthRect.bottom - 5;
        ++gAssertions;
        if (!ok) {
            std::cerr << "[FAIL] Multilingual locator [" << label << "] word='" << utf8Word
                      << "' frac=" << f
                      << " expected=(" << truthRect.left << "," << truthRect.top << ")-("
                      << truthRect.right << "," << truthRect.bottom << ")"
                      << " got=(" << got.left << "," << got.top << ")-("
                      << got.right << "," << got.bottom << ")\n";
            ++gFailures;
        }
    }
}
#endif

} // namespace hoverdict::test_ocr
