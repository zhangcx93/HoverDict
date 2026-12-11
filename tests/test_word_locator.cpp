#include "test_harness.h"

#include "ai/ai_client.h"
#include "common/types.h"
#include "common/utf8.h"
#include "ocr/sentence_extractor.h"
#include "ui/word_highlight_core.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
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

using namespace hoverdict;

namespace {

void fillBoxBgra(CapturedImage& img, int l, int t, int r, int b, uint8_t cr, uint8_t cg, uint8_t cb) {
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

struct RenderedGlyphSpan {
    std::string text;
    RectI screenRect;
};

// Draws a realistic proportional mixed-script line (tight 1-2px intra-word gaps, realistic CJK/Latin widths,
// ascenders/descenders/umlaut dots, and configurable word spaces) and returns exact per-glyph screen rects.
std::vector<RenderedGlyphSpan> drawRealisticLine(CapturedImage& img,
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
            // Outer square frame + inner cross strokes mimicking dense CJK character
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
            const bool hasDots = (cp == 0x00FC || cp == 0x00F6 || cp == 0x00E4 || cp == 'i' || cp == 'j'); // ü ö ä i j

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

RectI unionSpans(const std::vector<RenderedGlyphSpan>& spans, size_t a, size_t b) {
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
// Renders real ClearType Windows text (Segoe UI / Microsoft YaHei) into a CapturedImage and returns
// exact ground-truth pixel bounding boxes for each requested slice along the line.
bool renderRealFontLineWin(const std::wstring& fontName,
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
    bmi.bmiHeader.biHeight = -imgH; // top-down BGRA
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
#endif

} // namespace

void testLlmWordHighlightRefinementAndRealFonts() {
    // 1) shouldRefineHighlightRectForCorrection: precision triggers without same-width jitter
    {
        const RectI box{ 1410, 1213, 1474, 1232 };
        // Must trigger: truncated prefixes/suffixes/infixes, CJK expansion/shrink, garbled tails, empty rect
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("Autogef", "Autogef\xC3\xBChl", box));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("Autogef\xC3\xBC", "Autogef\xC3\xBChl", box));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("Autogef\xC3\xBC" "h", "Autogef\xC3\xBChl", box));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("Autogef\xE8\xA8\x83", "Autogef\xC3\xBChl", box));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("Proten", "Protenix", box));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("facilitat", "facilitating", box));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("ififiPr", "Protenix", box));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("\xE7\xA5\x9E", "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", box, true));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("\xE7\xA5\x9E\xE7\xBB\x8F", "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", box, false));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1", "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", box, false));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("machine", "machine learning", box));
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("Autogef", "Autogef\xC3\xBChl", RectI{}));

        // Must NOT trigger: same-width character substitutions or case-only changes
        EXPECT_TRUE(!shouldRefineHighlightRectForCorrection("reader", "render", box));
        EXPECT_TRUE(!shouldRefineHighlightRectForCorrection("cozumleme", "\xC3\xA7\xC3\xB6z\xC3\xBCmleme", box));
        EXPECT_TRUE(!shouldRefineHighlightRectForCorrection("\xE9\x97\xAB", "\xE9\x97\xBB", box, true));
        EXPECT_TRUE(!shouldRefineHighlightRectForCorrection("protenIx", "Protenix", box));
        EXPECT_TRUE(!shouldRefineHighlightRectForCorrection("Autogef\xC3\xBChl", "Autogef\xC3\xBChl", box));
    }

    // 2) Exact regression test for the real-world bug:
    //    "油管百万博主Autogefühl的主持人Thomas试驾理想L8" (zero spaces around Latin inside CJK!)
    //    OCR hit "Autogef" with "ühl" garbled into "訃《", LLM corrected to "Autogefühl".
    {
        const std::string lineStr =
            "\xE6\xB2\xB9\xE7\xAE\xA1\xE7\x99\xBE\xE4\xB8\x87\xE5\x8D\x9A\xE4\xB8\xBB" // 油管百万博主 (0..5)
            "Autogef\xC3\xBC" "hl"                                                      // Autogefühl  (6..15)
            "\xE7\x9A\x84\xE4\xB8\xBB\xE6\x8C\x81\xE4\xBA\xBA"                          // 的主持人     (16..19)
            "Thomas"                                                                    // Thomas      (20..25)
            "\xE8\xAF\x95\xE9\xA9\xBE\xE7\x90\x86\xE6\x83\xB3L8";                       // 试驾理想L8

        CapturedImage img;
        img.screenX = 1300; img.screenY = 1180; img.width = 560; img.height = 110; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillBoxBgra(img, 0, 0, img.width, img.height, 250, 250, 252);
        // Also draw dense adjacent lines 5px above and below to ensure vertical bounds never bleed!
        drawRealisticLine(img, 20, 14, 18, 5, 22, 24, 28, 250, 250, 252, "Previous dense line directly above target");
        auto spans = drawRealisticLine(img, 20, 38, 18, 5, 18, 20, 24, 250, 250, 252, lineStr);
        drawRealisticLine(img, 20, 62, 18, 5, 22, 24, 28, 250, 250, 252, "Following dense line directly below target");

        const RectI trueAutogef   = unionSpans(spans, 6, 12);  // "Autogef"
        const RectI trueUhl       = unionSpans(spans, 13, 15); // "ühl"
        const RectI trueFull      = unionSpans(spans, 6, 15);  // "Autogefühl"
        const RectI boxZhu        = spans[5].screenRect;       // "主"
        const RectI boxDe         = spans[16].screenRect;      // "的"
        img.cursorX = (trueAutogef.left + trueAutogef.right) / 2 + 8;
        img.cursorY = (trueAutogef.top + trueAutogef.bottom) / 2;

        // Build simulated WinRT OCR line matching the exact log ("油管百万博主Autogef訃《的主持人Thomas...")
        OcrLineBox ocrLine;
        ocrLine.text = lineStr;
        for (size_t i = 0; i <= 5; ++i) ocrLine.words.push_back({ spans[i].text, spans[i].screenRect });
        ocrLine.words.push_back({ "Autogef", trueAutogef });
        ocrLine.words.push_back({ "\xE8\xA8\x83", unionSpans(spans, 13, 14) }); // 訃
        ocrLine.words.push_back({ "\xE3\x80\x8A", spans[15].screenRect });      // 《
        for (size_t i = 16; i <= 19; ++i) ocrLine.words.push_back({ spans[i].text, spans[i].screenRect });
        ocrLine.words.push_back({ "Thomas", unionSpans(spans, 20, 25) });
        ocrLine.screenRect = unionSpans(spans, 0, spans.size() - 1);

        // 2a) Full end-to-end: extractHoveredWordAndSentence -> attachSentenceContextToLocateHint -> locateWordRectAtCursor
        OcrPickupOptions opts;
        opts.sourceLanguages = { "en", "zh" };
        OcrHit hit = extractHoveredWordAndSentence({ ocrLine }, img.cursorX, img.cursorY, 96, nullptr, opts);
        EXPECT_TRUE(hit.found);
        EXPECT_EQ(hit.word, std::string("Autogef"));
        EXPECT_TRUE(hit.lineWords.size() == ocrLine.words.size());

        HighlightedText aiSent = highlightWordInSentence(lineStr, "Autogef\xC3\xBChl");
        WordLocateHint hintFull;
        hintFull.knownCharRect = hit.wordRect;
        hintFull.knownText = hit.word;
        hintFull.lineWords = hit.lineWords;
        attachSentenceContextToLocateHint(aiSent, "Autogef\xC3\xBChl", hintFull);
        hintFull.allowSyntheticFallback = false;

        RectI r2a = locateWordRectAtCursor(img, "Autogef\xC3\xBChl", hintFull);
        EXPECT_TRUE(!r2a.empty());
        EXPECT_TRUE(std::abs(r2a.left - trueFull.left) <= 3);
        EXPECT_TRUE(std::abs(r2a.right - trueFull.right) <= 3);
        EXPECT_TRUE(r2a.left >= boxZhu.right - 1);
        EXPECT_TRUE(r2a.right <= boxDe.left + 1);
        EXPECT_TRUE(r2a.top >= trueFull.top - 2 && r2a.bottom <= trueFull.bottom + 2);

        // 2b) NO lineWords and NO sentence context (ONLY knownCharRect + knownText="Autogef"):
        //     Must STILL expand tightly from "Autogef" to "Autogefühl" without swallowing "博主" or "的主持人"!
        WordLocateHint hintAnchorOnly;
        hintAnchorOnly.knownCharRect = trueAutogef;
        hintAnchorOnly.knownText = "Autogef";
        hintAnchorOnly.allowSyntheticFallback = false;
        RectI r2b = locateWordRectAtCursor(img, "Autogef\xC3\xBChl", hintAnchorOnly);
        EXPECT_TRUE(!r2b.empty());
        EXPECT_TRUE(std::abs(r2b.left - trueFull.left) <= 3);
        EXPECT_TRUE(std::abs(r2b.right - trueFull.right) <= 5);
        EXPECT_TRUE(r2b.right > trueAutogef.right + (trueUhl.width() / 2));
        EXPECT_TRUE(r2b.right <= boxDe.left + 2);

        // 2c) Adversarial garble: OCR misread 'ü' as a FAKE "的" right before the REAL "的主持人"!
        //     Strong multi-char rightContext ("的主持人") must skip the fake single "的" and stop at the real "的".
        WordLocateHint hintAdv = hintFull;
        hintAdv.lineWords[7].text = "\xE7\x9A\x84"; // Fake "的" at "üh"
        RectI r2c = locateWordRectAtCursor(img, "Autogef\xC3\xBChl", hintAdv);
        EXPECT_TRUE(!r2c.empty());
        EXPECT_TRUE(std::abs(r2c.left - trueFull.left) <= 3);
        EXPECT_TRUE(std::abs(r2c.right - trueFull.right) <= 3);

        // 2d) Merged punctuation+CJK OCR box ("《的") immediately after garbled "訃":
        WordLocateHint hintMerged = hintFull;
        hintMerged.lineWords.erase(hintMerged.lineWords.begin() + 8); // remove separate "《"
        hintMerged.lineWords[8].text = "\xE3\x80\x8A\xE7\x9A\x84";    // "《的"
        hintMerged.lineWords[8].screenRect = unionSpans(spans, 15, 16);
        RectI r2d = locateWordRectAtCursor(img, "Autogef\xC3\xBChl", hintMerged);
        EXPECT_TRUE(!r2d.empty());
        EXPECT_TRUE(std::abs(r2d.left - trueFull.left) <= 3);
        EXPECT_TRUE(std::abs(r2d.right - trueFull.right) <= 5);

        // 2e) Pure Vision fallback (NO knownCharRect, NO lineWords) on unspaced CJK+Latin line:
        //     Must NOT explode to the 450px line width!
        WordLocateHint hintNone;
        hintNone.allowSyntheticFallback = false;
        RectI r2e = locateWordRectAtCursor(img, "Autogef\xC3\xBChl", hintNone);
        EXPECT_TRUE(!r2e.empty());
        EXPECT_TRUE(r2e.width() >= trueFull.width() * 65 / 100);
        EXPECT_TRUE(r2e.width() <= trueFull.width() * 145 / 100);
        EXPECT_TRUE(r2e.contains(img.cursorX, img.cursorY, 6, 4));
    }

    // 3) Tightly-spaced English prose (realistic 5px spaces on 16px font — old intraGap merged words!)
    {
        const std::string sent = "Tools facilitating rapid learning.";
        CapturedImage img;
        img.screenX = 200; img.screenY = 300; img.width = 420; img.height = 90; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillBoxBgra(img, 0, 0, img.width, img.height, 248, 250, 252);
        auto spans = drawRealisticLine(img, 24, 34, 16, 5, 20, 24, 30, 248, 250, 252, sent);

        // "Tools"(0..4), "facilitating"(5..16), "rapid"(17..21), "learning."(22..30)
        const RectI rTools = unionSpans(spans, 0, 4);
        const RectI rFacil = unionSpans(spans, 5, 9);   // "facil"
        const RectI rFull  = unionSpans(spans, 5, 16);  // "facilitating"
        const RectI rSuf   = unionSpans(spans, 11, 16); // "tating"
        const RectI rRapid = unionSpans(spans, 17, 21); // "rapid"
        img.cursorX = (rFull.left + rFull.right) / 2;
        img.cursorY = (rFull.top + rFull.bottom) / 2;

        // 3a) Pure Vision fallback on tightly spaced English word
        RectI rVis = locateWordRectAtCursor(img, "facilitating");
        EXPECT_TRUE(!rVis.empty());
        EXPECT_TRUE(std::abs(rVis.left - rFull.left) <= 2);
        EXPECT_TRUE(std::abs(rVis.right - rFull.right) <= 2);
        EXPECT_TRUE(rVis.left > rTools.right && rVis.right < rRapid.left);

        // 3b) Prefix OCR ("facil") -> "facilitating" WITHOUT lineWords (must snap to real word space, never clip 'g'!)
        WordLocateHint hPref;
        hPref.knownCharRect = rFacil;
        hPref.knownText = "facil";
        hPref.allowSyntheticFallback = false;
        img.cursorX = (rFacil.left + rFacil.right) / 2;
        RectI rPref = locateWordRectAtCursor(img, "facilitating", hPref);
        EXPECT_TRUE(!rPref.empty());
        EXPECT_TRUE(std::abs(rPref.left - rFull.left) <= 2);
        EXPECT_TRUE(std::abs(rPref.right - rFull.right) <= 3);

        // 3c) Suffix OCR ("tating") -> "facilitating" WITHOUT lineWords (expands LEFT cleanly to 'f')
        WordLocateHint hSuf;
        hSuf.knownCharRect = rSuf;
        hSuf.knownText = "tating";
        hSuf.allowSyntheticFallback = false;
        img.cursorX = (rSuf.left + rSuf.right) / 2;
        RectI rSufOut = locateWordRectAtCursor(img, "facilitating", hSuf);
        EXPECT_TRUE(!rSufOut.empty());
        EXPECT_TRUE(std::abs(rSufOut.left - rFull.left) <= 3);
        EXPECT_TRUE(std::abs(rSufOut.right - rFull.right) <= 2);

        // 3d) Split OCR boxes ("facil" + "itating") in lineWords -> exact contiguous match!
        WordLocateHint hSplit;
        hSplit.knownCharRect = rFacil;
        hSplit.knownText = "facil";
        hSplit.lineWords = {
            { "Tools", rTools },
            { "facil", rFacil },
            { "itating", unionSpans(spans, 10, 16) },
            { "rapid", rRapid }
        };
        img.cursorX = (rFacil.left + rFacil.right) / 2;
        RectI rSplit = locateWordRectAtCursor(img, "facilitating", hSplit);
        EXPECT_TRUE(!rSplit.empty());
        EXPECT_TRUE(std::abs(rSplit.left - rFull.left) <= 2);
        EXPECT_TRUE(std::abs(rSplit.right - rFull.right) <= 2);
    }

    // 4) Repeated word on the same line: must pick ONLY the hovered 2nd occurrence!
    {
        const std::string sent = "The dog near the dog saw the dog.";
        CapturedImage img;
        img.screenX = 100; img.screenY = 100; img.width = 440; img.height = 80; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillBoxBgra(img, 0, 0, img.width, img.height, 250, 250, 250);
        auto spans = drawRealisticLine(img, 20, 30, 16, 5, 20, 20, 24, 250, 250, 250, sent);

        // Non-space indices: The(0..2) dog(3..5) near(6..9) the(10..12) dog(13..15) saw(16..18) the(19..21) dog.(22..25)
        const RectI dog1 = unionSpans(spans, 3, 5);
        const RectI dog2 = unionSpans(spans, 13, 15);
        const RectI do2  = unionSpans(spans, 13, 14);
        const RectI dog3 = unionSpans(spans, 22, 24);
        img.cursorX = (do2.left + do2.right) / 2;
        img.cursorY = (do2.top + do2.bottom) / 2;

        WordLocateHint hRep;
        hRep.knownCharRect = do2;
        hRep.knownText = "do";
        hRep.lineWords = {
            { "The", unionSpans(spans, 0, 2) },
            { "dog", dog1 },
            { "near", unionSpans(spans, 6, 9) },
            { "the", unionSpans(spans, 10, 12) },
            { "do", do2 },
            { "g", spans[15].screenRect },
            { "saw", unionSpans(spans, 16, 18) },
            { "the", unionSpans(spans, 19, 21) },
            { "dog.", unionSpans(spans, 22, 25) }
        };
        hRep.leftContext = "The dog near the ";
        hRep.rightContext = " saw the dog.";
        RectI rRep = locateWordRectAtCursor(img, "dog", hRep);
        EXPECT_TRUE(!rRep.empty());
        EXPECT_TRUE(std::abs(rRep.left - dog2.left) <= 2);
        EXPECT_TRUE(std::abs(rRep.right - dog2.right) <= 2);
        EXPECT_TRUE(rRep.left > dog1.right + 10 && rRep.right < dog3.left - 10);
    }

    // 5) Multi-char CJK compound expansion ("神经" -> "神经网络") and shrink ("神经网络建模" -> "神经网络")
    {
        const std::string sent = "\xE5\x9C\xA8\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1\xE4\xB8\xAD"; // 在神经网络建模中
        CapturedImage img;
        img.screenX = 50; img.screenY = 50; img.width = 340; img.height = 80; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillBoxBgra(img, 0, 0, img.width, img.height, 248, 248, 250);
        auto spans = drawRealisticLine(img, 24, 28, 18, 5, 22, 24, 28, 248, 248, 250, sent);

        // 在(0) 神(1) 经(2) 网(3) 络(4) 建(5) 模(6) 中(7)
        const RectI rShenJing = unionSpans(spans, 1, 2);
        const RectI rTarget   = unionSpans(spans, 1, 4); // 神经网络
        const RectI rOver     = unionSpans(spans, 1, 6); // 神经网络建模

        // 5a) Expand 2-char "神经" -> 4-char "神经网络" WITHOUT lineWords
        img.cursorX = (rShenJing.left + rShenJing.right) / 2;
        img.cursorY = (rShenJing.top + rShenJing.bottom) / 2;
        WordLocateHint hExp;
        hExp.knownCharRect = rShenJing;
        hExp.knownText = "\xE7\xA5\x9E\xE7\xBB\x8F";
        hExp.allowSyntheticFallback = false;
        RectI rExp = locateWordRectAtCursor(img, "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", hExp);
        EXPECT_TRUE(!rExp.empty());
        EXPECT_TRUE(std::abs(rExp.left - rTarget.left) <= 3);
        EXPECT_TRUE(std::abs(rExp.right - rTarget.right) <= 4);

        // 5b) Shrink over-captured 6-char "神经网络建模" -> 4-char "神经网络" WITHOUT lineWords
        img.cursorX = (rTarget.left + rTarget.right) / 2;
        WordLocateHint hShrink;
        hShrink.knownCharRect = rOver;
        hShrink.knownText = "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1";
        hShrink.allowSyntheticFallback = false;
        RectI rShrink = locateWordRectAtCursor(img, "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", hShrink);
        EXPECT_TRUE(!rShrink.empty());
        EXPECT_TRUE(std::abs(rShrink.left - rTarget.left) <= 3);
        EXPECT_TRUE(std::abs(rShrink.right - rTarget.right) <= 4);

        // 5c) Garbled middle CJK char ("冈" instead of "网") with context brackets "在" .. "建模"
        WordLocateHint hGarb;
        hGarb.knownCharRect = spans[1].screenRect;
        hGarb.knownText = "\xE7\xA5\x9E";
        hGarb.leftContext = "\xE5\x9C\xA8";
        hGarb.rightContext = "\xE5\xBB\xBA\xE6\xA8\xA1\xE4\xB8\xAD";
        for (size_t i = 0; i < spans.size(); ++i) {
            std::string t = (i == 3) ? "\xE5\x86\x88" : spans[i].text;
            hGarb.lineWords.push_back({ t, spans[i].screenRect });
        }
        img.cursorX = (spans[1].screenRect.left + spans[1].screenRect.right) / 2;
        RectI rGarb = locateWordRectAtCursor(img, "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", hGarb);
        EXPECT_TRUE(!rGarb.empty());
        EXPECT_TRUE(std::abs(rGarb.left - rTarget.left) <= 3);
        EXPECT_TRUE(std::abs(rGarb.right - rTarget.right) <= 3);
    }

    // 6) Dark-mode & Retina 2x mixed CJK+Latin ("源的Protenix之上。")
    {
        const std::string sent = "\xE6\xBA\x90\xE7\x9A\x84Protenix\xE4\xB9\x8B\xE4\xB8\x8A\xE3\x80\x82"; // 源的Protenix之上。
        CapturedImage ret;
        ret.screenX = 100; ret.screenY = 200; ret.dpi = 96; ret.pixelScale = 2.0f;
        ret.width = 560; ret.height = 140; // 280x70 screen pts
        ret.bgra.assign(static_cast<size_t>(ret.width) * ret.height * 4, 255);
        fillBoxBgra(ret, 0, 0, ret.width, ret.height, 16, 18, 24); // dark theme
        auto spans = drawRealisticLine(ret, 24, 26, 16, 5, 236, 240, 248, 16, 18, 24, sent);

        // 源(0) 的(1) P..x(2..9) 之(10) 上(11) 。(12)
        const RectI rProt = unionSpans(spans, 2, 9);
        const RectI rPr   = unionSpans(spans, 2, 6); // "Prote"
        ret.cursorX = (rPr.left + rPr.right) / 2;
        ret.cursorY = (rPr.top + rPr.bottom) / 2;

        WordLocateHint hRet;
        hRet.knownCharRect = rPr;
        hRet.knownText = "Prote";
        hRet.allowSyntheticFallback = false;
        RectI rOut = locateWordRectAtCursor(ret, "Protenix", hRet);
        EXPECT_TRUE(!rOut.empty());
        EXPECT_TRUE(std::abs(rOut.left - rProt.left) <= 3);
        EXPECT_TRUE(std::abs(rOut.right - rProt.right) <= 4);
    }

    // 7) Multi-word phrase expansion ("machine" -> "machine learning") via OCR lineWords
    {
        const std::string sent = "Deep machine learning models work.";
        CapturedImage img;
        img.screenX = 0; img.screenY = 0; img.width = 420; img.height = 80; img.dpi = 96;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillBoxBgra(img, 0, 0, img.width, img.height, 250, 250, 250);
        auto spans = drawRealisticLine(img, 20, 30, 16, 6, 22, 24, 28, 250, 250, 250, sent);

        // Deep(0..3) machine(4..10) learning(11..18) models(19..24) work.(25..29)
        const RectI rMach = unionSpans(spans, 4, 10);
        const RectI rLearn = unionSpans(spans, 11, 18);
        const RectI rPhrase = unionSpans(spans, 4, 18);
        img.cursorX = (rMach.left + rMach.right) / 2;
        img.cursorY = (rMach.top + rMach.bottom) / 2;

        WordLocateHint hPhr;
        hPhr.knownCharRect = rMach;
        hPhr.knownText = "machine";
        hPhr.lineWords = {
            { "Deep", unionSpans(spans, 0, 3) },
            { "machine", rMach },
            { "learning", rLearn },
            { "models", unionSpans(spans, 19, 24) }
        };
        RectI rPhr = locateWordRectAtCursor(img, "machine learning", hPhr);
        EXPECT_TRUE(!rPhr.empty());
        EXPECT_TRUE(std::abs(rPhr.left - rPhrase.left) <= 2);
        EXPECT_TRUE(std::abs(rPhr.right - rPhrase.right) <= 2);
    }

#ifdef _WIN32
    // 8) REAL Windows ClearType Font Rendering Tests (Segoe UI & Microsoft YaHei, Light + Dark, 100% + 150% DPI)
    {
        struct RealFontCase {
            const wchar_t* fontName;
            const wchar_t* cjkFontName;
            int fontPx;
            uint32_t dpi;
            COLORREF bg;
            COLORREF fg;
        };
        const RealFontCase cases[] = {
            { L"Microsoft YaHei UI", L"",             16, 96,  RGB(255, 255, 255), RGB(15, 20, 25) },   // X/Chrome Light 100%
            { L"Microsoft YaHei UI", L"",             22, 144, RGB(0, 0, 0),       RGB(231, 233, 234) }, // X/Chrome Dark 150%
            { L"Segoe UI",           L"",             18, 96,  RGB(24, 28, 36),    RGB(236, 240, 248) }, // Dark Segoe UI
            { L"Segoe UI",           L"MS UI Gothic", 18, 96,  RGB(24, 28, 36),    RGB(236, 240, 248) }, // EN-US Windows FontLink
            { L"Segoe UI",           L"SimSun",       18, 96,  RGB(24, 28, 36),    RGB(236, 240, 248) }, // SimSun CJK fallback
            { L"Arial",              L"SimSun",       22, 144, RGB(0, 0, 0),       RGB(231, 233, 234) }, // Arial + SimSun 150%
        };

        for (const auto& fc : cases) {
            CapturedImage img;
            std::vector<RectI> segs;
            // Segments: [0]="油管百万博主", [1]="Autogef", [2]="ühl", [3]="的主持人", [4]="Thomas试驾理想L8"
            const bool ok = renderRealFontLineWin(
                fc.fontName, fc.fontPx, fc.dpi, fc.bg, fc.fg,
                { L"\x6CB9\x7BA1\x767E\x4E07\x535A\x4E3B", L"Autogef", L"\x00FChl",
                  L"\x7684\x4E3B\x6301\x4EBA", L"Thomas\x8BD5\x9A7E\x7406\x60F3L8" },
                img, segs, fc.cjkFontName);
            EXPECT_TRUE(ok && segs.size() == 5);
            if (!ok || segs.size() != 5) continue;

            const RectI rPre  = segs[0]; // 油管百万博主
            const RectI rOcr  = segs[1]; // Autogef
            const RectI rTail = segs[2]; // ühl
            const RectI rPost = segs[3]; // 的主持人
            const RectI rTrue{ rOcr.left, std::min(rOcr.top, rTail.top), rTail.right, std::max(rOcr.bottom, rTail.bottom) };

            img.cursorX = (rOcr.left + rOcr.right) / 2;
            img.cursorY = (rOcr.top + rOcr.bottom) / 2;

            // (a) With OCR lineWords + sentence context (exact simulation of WinRT OCR garbling ühl -> 訃《)
            WordLocateHint hFull;
            hFull.knownCharRect = rOcr;
            hFull.knownText = "Autogef";
            hFull.leftContext = "\xE6\xB2\xB9\xE7\xAE\xA1\xE7\x99\xBE\xE4\xB8\x87\xE5\x8D\x9A\xE4\xB8\xBB";
            hFull.rightContext = "\xE7\x9A\x84\xE4\xB8\xBB\xE6\x8C\x81\xE4\xBA\xBAThomas";
            hFull.lineWords = {
                { "\xE6\xB2\xB9\xE7\xAE\xA1\xE7\x99\xBE\xE4\xB8\x87\xE5\x8D\x9A\xE4\xB8\xBB", rPre },
                { "Autogef", rOcr },
                { "\xE8\xA8\x83\xE3\x80\x8A", rTail },
                { "\xE7\x9A\x84\xE4\xB8\xBB\xE6\x8C\x81\xE4\xBA\xBA", rPost },
                { "Thomas", segs[4] }
            };
            hFull.allowSyntheticFallback = false;
            RectI rA = locateWordRectAtCursor(img, "Autogef\xC3\xBChl", hFull);
            EXPECT_TRUE(!rA.empty());
            EXPECT_TRUE(std::abs(rA.left - rTrue.left) <= 5);
            EXPECT_TRUE(std::abs(rA.right - rTrue.right) <= 5);
            EXPECT_TRUE(rA.right <= rPost.left + 2);

            // (b) Anchor-only (NO lineWords, NO sentence context) on REAL ClearType pixels!
            WordLocateHint hAnch;
            hAnch.knownCharRect = rOcr;
            hAnch.knownText = "Autogef";
            hAnch.allowSyntheticFallback = false;
            RectI rB = locateWordRectAtCursor(img, "Autogef\xC3\xBChl", hAnch);
            EXPECT_TRUE(!rB.empty());
            EXPECT_TRUE(std::abs(rB.left - rTrue.left) <= 5);
            EXPECT_TRUE(std::abs(rB.right - rTrue.right) <= 7);
            EXPECT_TRUE(rB.right > rOcr.right + (rTail.width() / 2));
            EXPECT_TRUE(rB.right <= rPost.left + 4);

            // (c) Pure Vision fallback (NO OCR hints at all) on REAL ClearType unspaced CJK+Latin line!
            //     Must never blow up to the full line width.
            img.cursorX = (rTrue.left + rTrue.right) / 2;
            WordLocateHint hNone;
            hNone.allowSyntheticFallback = false;
            RectI rC = locateWordRectAtCursor(img, "Autogef\xC3\xBChl", hNone);
            EXPECT_TRUE(!rC.empty());
            EXPECT_TRUE(rC.width() >= rTrue.width() * 65 / 100);
            EXPECT_TRUE(rC.width() <= rTrue.width() * 145 / 100);
        }

        // Real Segoe UI 13px & 16px English + Turkish prose
        for (int sz : { 13, 16 }) {
            CapturedImage img;
            std::vector<RectI> segs;
            const bool ok = renderRealFontLineWin(
                L"Segoe UI", sz, 96, RGB(255, 255, 255), RGB(20, 24, 30),
                { L"Tools ", L"facil", L"itating", L" rapid learning." },
                img, segs);
            EXPECT_TRUE(ok && segs.size() == 4);
            if (ok && segs.size() == 4) {
                const RectI rOcr = segs[1];
                const RectI rFull{ segs[1].left, segs[1].top, segs[2].right, segs[1].bottom };
                img.cursorX = (rFull.left + rFull.right) / 2;
                img.cursorY = (rFull.top + rFull.bottom) / 2;

                // Pure Vision fallback on real ClearType Segoe UI (3-5px word spaces!)
                RectI rVis = locateWordRectAtCursor(img, "facilitating");
                EXPECT_TRUE(!rVis.empty());
                EXPECT_TRUE(std::abs(rVis.left - rFull.left) <= 4);
                EXPECT_TRUE(std::abs(rVis.right - rFull.right) <= 4);

                // Prefix anchor "facil" -> "facilitating" without lineWords
                WordLocateHint hP;
                hP.knownCharRect = rOcr;
                hP.knownText = "facil";
                hP.allowSyntheticFallback = false;
                img.cursorX = (rOcr.left + rOcr.right) / 2;
                RectI rP = locateWordRectAtCursor(img, "facilitating", hP);
                EXPECT_TRUE(!rP.empty());
                EXPECT_TRUE(std::abs(rP.left - rFull.left) <= 4);
                EXPECT_TRUE(std::abs(rP.right - rFull.right) <= 5);
            }
        }

        // Real ClearType Turkish diacritic expansion ("cozum" -> "çözümleme")
        {
            CapturedImage img;
            std::vector<RectI> segs;
            const bool ok = renderRealFontLineWin(
                L"Segoe UI", 16, 96, RGB(255, 255, 255), RGB(20, 24, 30),
                { L"Bu algoritma ", L"\x00E7\x00F6z\x00FCm", L"leme", L" yapar." },
                img, segs);
            EXPECT_TRUE(ok && segs.size() == 4);
            if (ok && segs.size() == 4) {
                const RectI rOcr = segs[1];
                const RectI rFull{ segs[1].left, segs[1].top, segs[2].right, segs[1].bottom };
                img.cursorX = (rOcr.left + rOcr.right) / 2;
                img.cursorY = (rOcr.top + rOcr.bottom) / 2;
                WordLocateHint hTr;
                hTr.knownCharRect = rOcr;
                hTr.knownText = "cozum"; // ASCII OCR missed Turkish diacritics!
                hTr.allowSyntheticFallback = false;
                RectI rTr = locateWordRectAtCursor(img, "\xC3\xA7\xC3\xB6z\xC3\xBCmleme", hTr);
                EXPECT_TRUE(!rTr.empty());
                EXPECT_TRUE(std::abs(rTr.left - rFull.left) <= 4);
                EXPECT_TRUE(std::abs(rTr.right - rFull.right) <= 5);
            }
        }

        // Real ClearType Microsoft YaHei UI Chinese compound expansion & shrink ("深度学习中的神经网络建模")
        {
            CapturedImage img;
            std::vector<RectI> segs;
            const bool ok = renderRealFontLineWin(
                L"Microsoft YaHei UI", 18, 96, RGB(24, 28, 36), RGB(236, 240, 248),
                { L"\x6DF1\x5EA6\x5B66\x4E60\x4E2D\x7684", L"\x795E\x7ECF", L"\x7F51\x7EDC", L"\x5EFA\x6A21\x5927\x5E45\x63D0\x5347" },
                img, segs);
            EXPECT_TRUE(ok && segs.size() == 4);
            if (ok && segs.size() == 4) {
                const RectI rPre  = segs[1]; // 神经
                const RectI rFull{ segs[1].left, segs[1].top, segs[2].right, segs[1].bottom }; // 神经网络
                img.cursorX = (rPre.left + rPre.right) / 2;
                img.cursorY = (rPre.top + rPre.bottom) / 2;

                WordLocateHint hZh;
                hZh.knownCharRect = rPre;
                hZh.knownText = "\xE7\xA5\x9E\xE7\xBB\x8F";
                hZh.allowSyntheticFallback = false;
                RectI rZh = locateWordRectAtCursor(img, "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", hZh);
                EXPECT_TRUE(!rZh.empty());
                EXPECT_TRUE(std::abs(rZh.left - rFull.left) <= 5);
                EXPECT_TRUE(std::abs(rZh.right - rFull.right) <= 6);
            }
        }
    }
#endif
}
