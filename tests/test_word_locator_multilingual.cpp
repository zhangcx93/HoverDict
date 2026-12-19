#include "test_harness.h"

#include "ai/ai_client.h"
#include "ai/ai_pipeline.h"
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

void fillRectBgra(CapturedImage& img, int l, int t, int r, int b, uint8_t cr, uint8_t cg, uint8_t cb) {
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

#ifdef _WIN32
// Renders real Windows ClearType text (supporting Regular/Bold/Italic, RTL Arabic/Hebrew,
// Cyrillic, Greek, Hangul, Devanagari, Thai, CJK, and European scripts) and measures each
// segment's EXACT tight ink bounding box on screen so accuracy assertions check real pixels.
bool renderRealFontWordsWin(const std::wstring& fontName,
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
        // Render visual right-to-left words explicitly so each word's exact pixel span is known
        // while Uniscribe shapes every Arabic/Hebrew word naturally inside ExtTextOutW.
        SIZE sepSz{};
        if (!sep.empty()) GetTextExtentPoint32W(memDc, sep.c_str(), static_cast<int>(sep.size()), &sepSz);
        int curRight = imgW - 40;
        for (size_t i = 0; i < words.size(); ++i) {
            SIZE wSz{};
            GetTextExtentPoint32W(memDc, words[i].c_str(), static_cast<int>(words[i].size()), &wSz);
            int wLeft = curRight - wSz.cx;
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

    // Measure exact tight ink bounds inside each rendered word advance box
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

void verifyWordAtPositions(const char* label,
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
        if (!ok) {
            std::cerr << "[FAIL] Multilingual locator [" << label << "] word='" << utf8Word
                      << "' frac=" << f
                      << " expected=(" << truthRect.left << "," << truthRect.top << ")-("
                      << truthRect.right << "," << truthRect.bottom << ") w=" << truthRect.width()
                      << " got=(" << got.left << "," << got.top << ")-("
                      << got.right << "," << got.bottom << ") w=" << got.width()
                      << " dL=" << (got.left - truthRect.left)
                      << " dR=" << (got.right - truthRect.right) << "\n";
            ++gFailures;
        }
    }
}
#endif

} // namespace

void testMultilingualOcrMojibakeAndHighlightOffsets() {
    // =========================================================================
    // 1) Cross-script Cyrillic-as-Latin mojibake detection & vision/AI guards
    //    (Exact real-world regression from Zelenskyy / President of Ukraine X profile)
    // =========================================================================
    {
        const char* cyrillicMojibake[] = {
            "3eneHcbKMii", "eneHcbKMii", "BonoAhMVIP", "BOJIOA'.IMMP",
            "npe3'.ueHT", "YKpaiH1,1", "npMBeT", "yKpaMHa", "npe3MAeHT"
        };
        for (const char* tok : cyrillicMojibake) {
            if (!looksLikeMojibakeToken(tok)) {
                std::cerr << "[FAIL] Expected mojibake=true for '" << tok << "'\n";
                ++gFailures;
            }
        }

        // Real code, scientific IDs, units, and formatted numbers must NEVER false-positive!
        const char* validTokens[] = {
            "iGluSnFR3", "jRGECO1a", "GCaMP6s", "jGCaMP8m", "pAAV9",
            "base64Encode", "utf8ToWide", "isResilientNode", "queryOver1ayWindowIds()",
            "WinHttpGetDefau1tProxyConfiguration", "executeChatComp1etionStream",
            "mCherry", "eGFP", "mRNA", "cDNA", "dCas9", "iPhone16", "PyTorch",
            "3D", "4K", "5G", "1080p", "30fps", "100ms", "3mA", "10kHz", "100MHz", "3DMark",
            "1,000", "12,345", "std::unordered_map<std::string,int>",
            "getHTTP", "toJSON", "isOK", "NON-LINEAR", "CI-CD", "HWND", "UTF-8",
            "Volodymyr", "Zelenskyy", "President", "Ukraine", "don't", "config.json"
        };
        for (const char* tok : validTokens) {
            if (looksLikeMojibakeToken(tok)) {
                std::cerr << "[FAIL] False-positive mojibake=true for valid token '" << tok << "'\n";
                ++gFailures;
            }
        }

        auto ecdictMock = [](const std::string& w) {
            std::string lo = toLowerAscii(w);
            return lo == "ene" || lo == "president" || lo == "of" || lo == "ukraine" ||
                   lo == "follow" || lo == "others" || lo == "and";
        };

        // Exact line from log: "Volodymyr Zelenskyy / BonoAhMVIP 3eneHcbKMii"
        // Hovering garbled Cyrillic boxes must NOT emit "ene" (which is in ECDICT!) — must defer to Vision fallback!
        OcrLineBox zelLine{
            "Volodymyr Zelenskyy / BonoAhMVIP 3eneHcbKMii",
            {
                { "Volodymyr",   { 100, 100, 210, 121 } },
                { "Zelenskyy",   { 218, 100, 325, 121 } },
                { "/",           { 333, 100, 342, 121 } },
                { "BonoAhMVIP",  { 350, 100, 476, 121 } },
                { "3eneHcbKMii", { 484, 100, 610, 121 } }
            },
            { 100, 100, 610, 121 }
        };
        OcrPickupOptions opts{ { "en", "zh" } };
        EXPECT_TRUE(!extractHoveredWordAndSentence({ zelLine }, 515, 110, 96, ecdictMock, opts).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ zelLine }, 410, 110, 96, ecdictMock, opts).found);
        // Hovering valid English names on the same mixed/partially-garbled line picks them up cleanly!
        EXPECT_EQ(extractHoveredWordAndSentence({ zelLine }, 155, 110, 96, ecdictMock, opts).word, std::string("Volodymyr"));
        EXPECT_EQ(extractHoveredWordAndSentence({ zelLine }, 270, 110, 96, ecdictMock, opts).word, std::string("Zelenskyy"));
        OcrLineBox cleanEnLine{
            "Volodymyr Zelenskyy / President of Ukraine",
            {
                { "Volodymyr", { 100, 100, 210, 121 } },
                { "Zelenskyy", { 218, 100, 325, 121 } },
                { "/",         { 333, 100, 342, 121 } },
                { "President", { 350, 100, 445, 121 } },
                { "of",        { 453, 100, 475, 121 } },
                { "Ukraine",   { 483, 100, 560, 121 } }
            },
            { 100, 100, 560, 121 }
        };
        EXPECT_EQ(extractHoveredWordAndSentence({ cleanEnLine }, 155, 110, 96, ecdictMock, opts).word, std::string("Volodymyr"));

        // Exact line from log: "President of Ukraine / npe3'.ueHT YKpaiH1,1"
        OcrLineBox presLine{
            "President of Ukraine / npe3'.ueHT YKpaiH1,1",
            {
                { "President",  { 100, 140, 195, 161 } },
                { "of",         { 203, 140, 224, 161 } },
                { "Ukraine",    { 232, 140, 308, 161 } },
                { "/",          { 316, 140, 325, 161 } },
                { "npe3'.ueHT", { 334, 140, 442, 161 } },
                { "YKpaiH1,1",  { 449, 140, 535, 161 } }
            },
            { 100, 140, 535, 161 }
        };
        EXPECT_TRUE(!extractHoveredWordAndSentence({ presLine }, 415, 150, 96, ecdictMock, opts).found);
        EXPECT_TRUE(!extractHoveredWordAndSentence({ presLine }, 490, 150, 96, ecdictMock, opts).found);

        // Defense-in-depth 1: Even if a digit-glued non-code rawToken were sliced into a known word like "ene",
        // shouldAttachVisionForCloudLookup MUST attach Vision!
        OcrHit slicedHit;
        slicedHit.found = true;
        slicedHit.word = "ene";
        slicedHit.rawToken = "3eneHcbKMii";
        slicedHit.hasSentenceContext = true;
        slicedHit.sentence = "Volodymyr Zelenskyy / BonoAhMVIP 3eneHcbKMii";
        EXPECT_TRUE(shouldAttachVisionForCloudLookup(slicedHit, /*offlineDictFound=*/true, ScreenContext{}));

        OcrHit genericDigitSlice;
        genericDigitSlice.found = true;
        genericDigitSlice.word = "bar";
        genericDigitSlice.rawToken = "3barFooBaz";
        genericDigitSlice.hasSentenceContext = true;
        genericDigitSlice.sentence = "Some clean English words here 3barFooBaz.";
        EXPECT_TRUE(shouldAttachVisionForCloudLookup(genericDigitSlice, /*offlineDictFound=*/true, ScreenContext{}));

        // Defense-in-depth 2: AI must NEVER replace an OCR word with a mojibake token like "eneHcbKMii"
        DictEntry eneDict; eneDict.found = true; eneDict.headword = "ene";
        EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("ene", eneDict, "eneHcbKMii", "Volodymyr eneHcbKMii"));
        EXPECT_TRUE(!shouldReplaceOcrWordWithAiWord("ene", DictEntry{}, "eneHcbKMii", "Volodymyr eneHcbKMii"));
        // Valid Cyrillic correction MUST still be accepted!
        EXPECT_TRUE(shouldReplaceOcrWordWithAiWord("ene", eneDict, "\xD0\x97\xD0\xB5\xD0\xBB\xD0\xB5\xD0\xBD\xD1\x81\xD1\x8C\xD0\xBA\xD0\xB8\xD0\xB9",
                                                   "\xD0\x92\xD0\xBE\xD0\xBB\xD0\xBE\xD0\xB4\xD0\xB8\xD0\xBC\xD0\xB8\xD1\x80 \xD0\x97\xD0\xB5\xD0\xBB\xD0\xB5\xD0\xBD\xD1\x81\xD1\x8C\xD0\xBA\xD0\xB8\xD0\xB9"));

        // Defense-in-depth 3: Cross-script corrections MUST ALWAYS refine highlight rect (fixes YKpaiH1 -> України!)
        const RectI box{ 449, 140, 520, 161 };
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("YKpaiH1", "\xD0\xA3\xD0\xBA\xD1\x80\xD0\xB0\xD1\x97\xD0\xBD\xD0\xB8", box)); // України
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("ueHT", "\xD0\x9F\xD1\x80\xD0\xB5\xD0\xB7\xD0\xB8\xD0\xB4\xD0\xB5\xD0\xBD\xD1\x82", box)); // Президент
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("BOJIOA", "\xD0\x92\xD0\xBE\xD0\xBB\xD0\xBE\xD0\xB4\xD0\xB8\xD0\xBC\xD0\xB8\xD1\x80", box)); // Володимир
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("ISj", "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1", box)); // الذكاء
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("oH", "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4", box)); // 한국어
        EXPECT_TRUE(shouldRefineHighlightRectForCorrection("EOvIKo", "\xCE\x95\xCE\xB8\xCE\xBD\xCE\xB9\xCE\xBA\xCF\x8C", box)); // Εθνικό

        // Defense-in-depth 4: Japanese tweet misread by Chinese-only OCR pack (no ja-JP installed)
        // Exact OCR sentence from log: "ShOW translation @尚題a + b + c = 10 時abc 最大求乙机数学初級者匕中級者分乇"
        const std::string jpByZhExact =
            "ShOW translation @\xE5\xB0\x9A\xE9\xA1\x8C" "a + b + c = 10 \xE6\x99\x82" "abc \xE6\x9C\x80\xE5\xA4\xA7\xE6\xB1\x82"
            "\xE4\xB9\x99\xE6\x9C\xBA\xE6\x95\xB0\xE5\xAD\xA6\xE5\x88\x9D\xE7\xB4\x9A\xE8\x80\x85\xE5\x8C\x95\xE4\xB8\xAD\xE7\xB4\x9A\xE8\x80\x85\xE5\x88\x86\xE4\xB9\x87";
        const std::string jpNoRad =
            "\xE4\xB9\x99\xE6\x9C\xBA\xE6\x95\xB0\xE5\xAD\xA6\xE5\x88\x9D\xE7\xB4\x9A\xE8\x80\x85\xE4\xB8\xAD\xE7\xB4\x9A\xE8\x80\x85\xE5\x88\x86"; // 乙机数学初級者中級者分
        const std::string jpShinjitaiOnly =
            "\xE6\x97\xA5\xE6\x9C\xAC\xE7\xB5\x8C\xE6\xB8\x88\xE6\x88\x90\xE9\x95\xB7\xE8\xAD\xB0\xE8\xAB\x96"; // 日本経済成長議論

        auto makeCjkHit = [](const std::string& w, const std::string& sent, bool direct = false) {
            OcrHit h;
            h.found = true;
            h.fromDirectText = direct;
            h.word = w;
            h.rawToken = w;
            h.hasSentenceContext = true;
            h.sentence = sent;
            return h;
        };
        EXPECT_TRUE(shouldAttachVisionForCloudLookup(makeCjkHit("\xE5\x88\x9D\xE7\xB4\x9A", jpByZhExact), true, ScreenContext{}));
        EXPECT_TRUE(shouldAttachVisionForCloudLookup(makeCjkHit("\xE5\x88\x9D\xE7\xB4\x9A", jpNoRad), true, ScreenContext{}));
        EXPECT_TRUE(shouldAttachVisionForCloudLookup(makeCjkHit("\xE6\x97\xA5\xE6\x9C\xAC", jpShinjitaiOnly), true, ScreenContext{}));
        // Exact OS selectable text never wastes Vision when sentence context is already present
        EXPECT_TRUE(!shouldAttachVisionForCloudLookup(makeCjkHit("\xE5\x88\x9D\xE7\xB4\x9A", jpNoRad, true), true, ScreenContext{}));

        // Zero false positives on valid Simplified Chinese, valid Traditional Chinese, valid Japanese WITH kana, and 匕首/图穷匕见!
        EXPECT_TRUE(!looksLikeGarbledOcrText("\xE4\xBB\x96\xE6\x8B\xBF\xE7\x9D\x80\xE4\xB8\x80\xE6\x8A\x8A\xE5\x8C\x95\xE9\xA6\x96\xE3\x80\x82")); // 他拿着一把匕首。
        EXPECT_TRUE(!looksLikeGarbledOcrText("\xE5\x9B\xBE\xE7\xA9\xB7\xE5\x8C\x95\xE8\xA7\x81\xE6\x98\xAF\xE6\x88\x90\xE8\xAF\xAD\xE3\x80\x82")); // 图穷匕见是成语。
        EXPECT_TRUE(!shouldAttachVisionForCloudLookup(makeCjkHit("\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", "\xE6\xB7\xB1\xE5\xBA\xA6\xE5\xAD\xA6\xE4\xB9\xA0\xE4\xB8\xAD\xE7\x9A\x84\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C\xE5\xBB\xBA\xE6\xA8\xA1\xE5\xA4\xA7\xE5\xB9\x85\xE6\x8F\x90\xE5\x8D\x87\xE4\xBA\x86\xE7\xBF\xBB\xE8\xAF\x91\xE8\xB4\xA8\xE9\x87\x8F\xE3\x80\x82"), true, ScreenContext{})); // Pure Simplified Chinese
        EXPECT_TRUE(!shouldAttachVisionForCloudLookup(makeCjkHit("\xE7\xA5\x9E\xE7\xB6\x93\xE7\xB6\xB2\xE8\xB7\xAF", "\xE6\xB7\xB1\xE5\xBA\xA6\xE5\xAD\xB8\xE7\xBF\x92\xE4\xB8\xAD\xE7\x9A\x84\xE7\xA5\x9E\xE7\xB6\x93\xE7\xB6\xB2\xE8\xB7\xAF\xE5\xBB\xBA\xE6\xA8\xA1\xE5\xA4\xA7\xE5\xB9\x85\xE6\x8F\x90\xE5\x8D\x87\xE4\xBA\x86\xE7\xBF\xBB\xE8\xAD\xAF\xE5\x93\x81\xE8\xB3\xAA\xE3\x80\x82"), true, ScreenContext{})); // Pure Traditional Chinese
        EXPECT_TRUE(!shouldAttachVisionForCloudLookup(makeCjkHit("\xE5\x88\x9D\xE7\xB4\x9A", "\xE3\x81\x93\xE3\x82\x8C\xE3\x81\x8C\xE6\x95\xB0\xE5\xAD\xA6\xE3\x81\xAE\xE5\x88\x9D\xE7\xB4\x9A\xE8\x80\x85\xE3\x81\xA8\xE4\xB8\xAD\xE7\xB4\x9A\xE8\x80\x85\xE3\x82\x92\xE5\x88\x86\xE3\x81\x91\xE3\x81\x9D\xE3\x81\x86"), true, ScreenContext{})); // Clean Japanese WITH kana
    }

    // =========================================================================
    // 2) Cross-platform synthetic regression: exact Chrome Twitter Cyrillic geometry
    //    Reproduces "П" + 4px kerning gap + "резидент" + 6px space + "України"
    //    where fixed intraGap=3 previously chopped off "П"!
    // =========================================================================
    {
        CapturedImage img;
        img.screenX = 1500; img.screenY = 1500; img.width = 420; img.height = 90; img.dpi = 144; img.pixelScale = 1.0f;
        img.bgra.assign(static_cast<size_t>(img.width) * img.height * 4, 255);
        fillRectBgra(img, 0, 0, img.width, img.height, 255, 255, 255);

        const int yTop = 30, yBot = 51; // 21px ink height matching screenshot
        // Draw "/" at x=20..26, then 9px space, then "Президент" with П(36..47) + 4px gap + 8 glyphs(52..143),
        // then 6px space, then "України" (150..226)
        fillRectBgra(img, 20, yTop, 27, yBot, 20, 24, 30);
        // "П" = 36..47
        fillRectBgra(img, 36, yTop, 48, yBot, 20, 24, 30);
        // 4px gap (48..51), then "р е з и д е н т" with 1-2px gaps
        const int presRuns[][2] = {
            {52,62}, {64,73}, {76,84}, {87,96}, {98,109}, {112,120}, {123,132}, {135,142}
        };
        for (const auto& r : presRuns) fillRectBgra(img, r[0], yTop + 4, r[1] + 1, yBot, 20, 24, 30);
        // 6px space (143..148), then "України" (149..226)
        const int ukrRuns[][2] = {
            {149,160}, {163,171}, {174,183}, {186,195}, {198,202}, {205,214}, {217,226}
        };
        for (const auto& r : ukrRuns) fillRectBgra(img, r[0], yTop, r[1] + 1, yBot, 20, 24, 30);

        const RectI truePres{ img.screenX + 36, img.screenY + yTop, img.screenX + 143, img.screenY + yBot };
        const RectI trueUkr{ img.screenX + 149, img.screenY + yTop, img.screenX + 227, img.screenY + yBot };

        // (a) Pure Vision fallback hovering on the RIGHT half ("дент") — must include "П" (x=36)!
        img.cursorX = img.screenX + 115;
        img.cursorY = img.screenY + 40;
        RectI rVis = locateWordRectAtCursor(img, "\xD0\x9F\xD1\x80\xD0\xB5\xD0\xB7\xD0\xB8\xD0\xB4\xD0\xB5\xD0\xBD\xD1\x82");
        EXPECT_TRUE(!rVis.empty());
        EXPECT_TRUE(std::abs(rVis.left - truePres.left) <= 2);
        EXPECT_TRUE(std::abs(rVis.right - truePres.right) <= 2);

        // (b) Cross-script partial x-height OCR hint ("ueHT" covering only right 40% & x-height!)
        WordLocateHint hCross;
        hCross.knownCharRect = { img.screenX + 98, img.screenY + yTop + 4, img.screenX + 143, img.screenY + yBot - 4 };
        hCross.knownText = "ueHT";
        hCross.allowSyntheticFallback = false;
        RectI rCross = locateWordRectAtCursor(img, "\xD0\x9F\xD1\x80\xD0\xB5\xD0\xB7\xD0\xB8\xD0\xB4\xD0\xB5\xD0\xBD\xD1\x82", hCross);
        EXPECT_TRUE(!rCross.empty());
        EXPECT_TRUE(std::abs(rCross.left - truePres.left) <= 2);
        EXPECT_TRUE(std::abs(rCross.right - truePres.right) <= 2);
        EXPECT_TRUE(std::abs(rCross.top - truePres.top) <= 2);

        // (c) With standalone "/" separator box in lineWords + sentence context ("President / [[Президент]] України"):
        //     must NOT swallow "/" into the highlight!
        WordLocateHint hSlash = hCross;
        hSlash.leftContext = "Ukraine / ";
        hSlash.rightContext = " \xD0\xA3\xD0\xBA\xD1\x80\xD0\xB0\xD1\x97\xD0\xBD\xD0\xB8";
        hSlash.lineWords = {
            { "Ukraine", { img.screenX + 2, img.screenY + yTop, img.screenX + 12, img.screenY + yBot } },
            { "/",       { img.screenX + 20, img.screenY + yTop, img.screenX + 27, img.screenY + yBot } },
            { "npe3'.ueHT", truePres },
            { "\xD0\xA3\xD0\xBA\xD1\x80\xD0\xB0\xD1\x97\xD0\xBD\xD0\xB8", trueUkr }
        };
        RectI rSlash = locateWordRectAtCursor(img, "\xD0\x9F\xD1\x80\xD0\xB5\xD0\xB7\xD0\xB8\xD0\xB4\xD0\xB5\xD0\xBD\xD1\x82", hSlash);
        EXPECT_TRUE(!rSlash.empty());
        EXPECT_TRUE(std::abs(rSlash.left - truePres.left) <= 2);
        EXPECT_TRUE(std::abs(rSlash.right - truePres.right) <= 2);

        // (d) macOS Retina 2x (pixelScale = 2.0f) synthetic Cyrillic regression:
        //     Ensures effScale and screen<->pixel conversion work identically on Retina displays.
        CapturedImage retImg;
        retImg.screenX = 800; retImg.screenY = 600;
        retImg.width = 760; retImg.height = 180;
        retImg.dpi = 96; retImg.pixelScale = 2.0f;
        retImg.bgra.assign(static_cast<size_t>(retImg.width) * retImg.height * 4, 255);
        fillRectBgra(retImg, 0, 0, retImg.width, retImg.height, 255, 255, 255);
        const int rYTop = 60, rYBot = 102; // 42px backing = 21pt screen
        auto drawStrokedGlyph = [&](int gl, int gt, int gr, int gb) {
            const int st = 4; // 2pt stroke width at 2x Retina
            fillRectBgra(retImg, gl, gt, gl + st, gb, 20, 24, 30);
            fillRectBgra(retImg, gr - st, gt, gr, gb, 20, 24, 30);
            fillRectBgra(retImg, gl, gt, gr, gt + st, 20, 24, 30);
            fillRectBgra(retImg, gl, gb - st, gr, gb, 20, 24, 30);
        };
        // "П" (72..95) + 8px backing (4pt) gap + 8 letters (104..285) + 14px backing (7pt) space + "України" (300..452)
        drawStrokedGlyph(72, rYTop, 96, rYBot);
        for (const auto& r : presRuns) drawStrokedGlyph(r[0] * 2, rYTop + 8, (r[1] + 1) * 2, rYBot);
        for (const auto& r : ukrRuns) drawStrokedGlyph(r[0] * 2 + 2, rYTop, (r[1] + 1) * 2 + 2, rYBot);
        // Tight adjacent text lines 10px backing (5pt) above & below (realistic stroked glyphs)
        for (int gx = 40; gx < 480; gx += 22) {
            drawStrokedGlyph(gx, 20, gx + 14, 50);
            drawStrokedGlyph(gx, 112, gx + 14, 142);
        }
        retImg.cursorX = retImg.screenX + 115;
        retImg.cursorY = retImg.screenY + 40;
        RectI rRet = locateWordRectAtCursor(retImg, "\xD0\x9F\xD1\x80\xD0\xB5\xD0\xB7\xD0\xB8\xD0\xB4\xD0\xB5\xD0\xBD\xD1\x82");
        EXPECT_TRUE(!rRet.empty());
        EXPECT_TRUE(std::abs(rRet.left - (retImg.screenX + 36)) <= 2);
        EXPECT_TRUE(std::abs(rRet.right - (retImg.screenX + 143)) <= 2);
        EXPECT_TRUE(rRet.top >= retImg.screenY + 28 && rRet.bottom <= retImg.screenY + 53);
    }

#ifdef _WIN32
    // =========================================================================
    // 3) Comprehensive REAL Windows ClearType Font Matrix across 14 Languages,
    //    Multiple Fonts, Regular/Bold/Italic, 100%/150%/200% DPI, Light & Dark,
    //    testing Left (18%), Center (50%), and Right (82%) cursor hover positions!
    // =========================================================================
    {
        struct StyleSpec {
            const char* tag;
            const wchar_t* font;
            int px;
            int weight;
            bool italic;
            uint32_t dpi;
            COLORREF bg;
            COLORREF fg;
        };

        // (A) Ukrainian & Russian across Regular, Bold, Italic, 100%, 150%, 200% DPI, Light & Dark
        const StyleSpec cyrStyles[] = {
            { "UK-Segoe16-Light-100%", L"Segoe UI", 16, FW_NORMAL, false, 96,  RGB(255, 255, 255), RGB(15, 20, 25) },
            { "UK-Segoe21B-Light-150%",L"Segoe UI", 21, FW_BOLD,   false, 144, RGB(255, 255, 255), RGB(15, 20, 25) },
            { "UK-Segoe21-Dark-150%",  L"Segoe UI", 21, FW_NORMAL, false, 144, RGB(20, 24, 32),    RGB(235, 238, 242) },
            { "UK-Arial24B-Dark-200%", L"Arial",    24, FW_BOLD,   false, 192, RGB(15, 18, 24),    RGB(240, 242, 245) },
            { "UK-Segoe18I-Light",     L"Segoe UI", 18, FW_NORMAL, true,  96,  RGB(250, 250, 252), RGB(20, 24, 30) },
        };
        for (const auto& st : cyrStyles) {
            // Line 1: "Volodymyr Zelenskyy / Володимир Зеленський"
            {
                CapturedImage img;
                std::vector<RectI> rects;
                const std::vector<std::wstring> words = {
                    L"Volodymyr", L"Zelenskyy", L"/",
                    L"\x0412\x043E\x043B\x043E\x0434\x0438\x043C\x0438\x0440",             // Володимир
                    L"\x0417\x0435\x043B\x0435\x043D\x0441\x044C\x043A\x0438\x0439"         // Зеленський
                };
                EXPECT_TRUE(renderRealFontWordsWin(st.font, st.px, st.weight, st.italic, st.dpi, st.bg, st.fg,
                                                   words, L" ", img, rects));
                const int tol = (st.dpi >= 192) ? 6 : 5;
                verifyWordAtPositions(st.tag, img, "\xD0\x92\xD0\xBE\xD0\xBB\xD0\xBE\xD0\xB4\xD0\xB8\xD0\xBC\xD0\xB8\xD1\x80", rects[3], tol);
                verifyWordAtPositions(st.tag, img, "\xD0\x97\xD0\xB5\xD0\xBB\xD0\xB5\xD0\xBD\xD1\x81\xD1\x8C\xD0\xBA\xD0\xB8\xD0\xB9", rects[4], tol);

                // Also test with partial cross-script garbled OCR hint ("BOJIOA" left half, "ene" left third)
                WordLocateHint hBoj;
                hBoj.knownCharRect = { rects[3].left, rects[3].top + 2, rects[3].left + rects[3].width() * 52 / 100, rects[3].bottom - 2 };
                hBoj.knownText = "BOJIOA";
                verifyWordAtPositions("UK-BOJIOA-hint", img, "\xD0\x92\xD0\xBE\xD0\xBB\xD0\xBE\xD0\xB4\xD0\xB8\xD0\xBC\xD0\xB8\xD1\x80", rects[3], tol, hBoj);

                WordLocateHint hEne;
                hEne.knownCharRect = { rects[4].left + 10, rects[4].top + 3, rects[4].left + rects[4].width() * 38 / 100, rects[4].bottom - 2 };
                hEne.knownText = "ene";
                verifyWordAtPositions("UK-ene-hint", img, "\xD0\x97\xD0\xB5\xD0\xBB\xD0\xB5\xD0\xBD\xD1\x81\xD1\x8C\xD0\xBA\xD0\xB8\xD0\xB9", rects[4], tol, hEne);
            }
            // Line 2: "President of Ukraine / Президент України"
            {
                CapturedImage img;
                std::vector<RectI> rects;
                const std::vector<std::wstring> words = {
                    L"President", L"of", L"Ukraine", L"/",
                    L"\x041F\x0440\x0435\x0437\x0438\x0434\x0435\x043D\x0442", // Президент
                    L"\x0423\x043A\x0440\x0430\x0457\x043D\x0438"              // України
                };
                EXPECT_TRUE(renderRealFontWordsWin(st.font, st.px, st.weight, st.italic, st.dpi, st.bg, st.fg,
                                                   words, L" ", img, rects));
                const int tol = (st.dpi >= 192) ? 6 : 5;
                verifyWordAtPositions(st.tag, img, "\xD0\x9F\xD1\x80\xD0\xB5\xD0\xB7\xD0\xB8\xD0\xB4\xD0\xB5\xD0\xBD\xD1\x82", rects[4], tol);
                verifyWordAtPositions(st.tag, img, "\xD0\xA3\xD0\xBA\xD1\x80\xD0\xB0\xD1\x97\xD0\xBD\xD0\xB8", rects[5], tol);

                // Partial right-half cross-script hint ("ueHT" -> "Президент") & clipped hint ("YKpaiH1" -> "України")
                WordLocateHint hUeht;
                hUeht.knownCharRect = { rects[4].left + rects[4].width() * 55 / 100, rects[4].top + 2, rects[4].right, rects[4].bottom - 2 };
                hUeht.knownText = "ueHT";
                verifyWordAtPositions("UK-ueHT-hint", img, "\xD0\x9F\xD1\x80\xD0\xB5\xD0\xB7\xD0\xB8\xD0\xB4\xD0\xB5\xD0\xBD\xD1\x82", rects[4], tol, hUeht);

                WordLocateHint hUkr;
                hUkr.knownCharRect = { rects[5].left, rects[5].top, rects[5].left + rects[5].width() * 78 / 100, rects[5].bottom };
                hUkr.knownText = "YKpaiH1";
                verifyWordAtPositions("UK-YKpaiH1-hint", img, "\xD0\xA3\xD0\xBA\xD1\x80\xD0\xB0\xD1\x97\xD0\xBD\xD0\xB8", rects[5], tol, hUkr);
            }
        }

        // (B) Russian prose with long words & trailing period
        {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = {
                L"\x0421\x043E\x0432\x0440\x0435\x043C\x0435\x043D\x043D\x043E\x0435",                                     // Современное
                L"\x043F\x0440\x043E\x0433\x0440\x0430\x043C\x043C\x0438\x0440\x043E\x0432\x0430\x043D\x0438\x0435",         // программирование
                L"\x043C\x0435\x043D\x044F\x0435\x0442",                                                                   // меняет
                L"\x0433\x043E\x0441\x0443\x0434\x0430\x0440\x0441\x0442\x0432\x043E."                                     // государство.
            };
            EXPECT_TRUE(renderRealFontWordsWin(L"Segoe UI", 18, FW_NORMAL, false, 96,
                                               RGB(255, 255, 255), RGB(20, 24, 30), words, L" ", img, rects));
            verifyWordAtPositions("RU-prose", img, "\xD0\xA1\xD0\xBE\xD0\xB2\xD1\x80\xD0\xB5\xD0\xBC\xD0\xB5\xD0\xBD\xD0\xBD\xD0\xBE\xD0\xB5", rects[0], 5);
            verifyWordAtPositions("RU-prose", img, "\xD0\xBF\xD1\x80\xD0\xBE\xD0\xB3\xD1\x80\xD0\xB0\xD0\xBC\xD0\xBC\xD0\xB8\xD1\x80\xD0\xBE\xD0\xB2\xD0\xB0\xD0\xBD\xD0\xB8\xD0\xB5", rects[1], 5);
            verifyWordAtPositions("RU-prose", img, "\xD0\xBC\xD0\xB5\xD0\xBD\xD1\x8F\xD0\xB5\xD1\x82", rects[2], 5);
            // Trailing '.' trimmed cleanly when target word is "государство"
            RectI noDot = rects[3];
            noDot.right -= 4;
            verifyWordAtPositions("RU-prose-dot", img, "\xD0\xB3\xD0\xBE\xD1\x81\xD1\x83\xD0\xB4\xD0\xB0\xD1\x80\xD1\x81\xD1\x82\xD0\xB2\xD0\xBE", noDot, 5);
        }

        // (C) English: tight 13px, 16px, 21px Bold, plus hyphenated words ("well-off", "non-interactive")
        for (int px : { 13, 16, 21 }) {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = { L"This", L"well-off", L"non-interactive", L"overlay." };
            EXPECT_TRUE(renderRealFontWordsWin(L"Segoe UI", px, px == 21 ? FW_BOLD : FW_NORMAL, false,
                                               px == 21 ? 144 : 96, RGB(255, 255, 255), RGB(20, 24, 30),
                                               words, L" ", img, rects));
            verifyWordAtPositions("EN-hyphen", img, "well-off", rects[1], 5);
            verifyWordAtPositions("EN-hyphen", img, "non-interactive", rects[2], 5);
        }

        // (D) German, French, Spanish, Turkish, Polish, Vietnamese
        {
            struct LatinCase { const char* tag; std::vector<std::wstring> words; size_t idx; std::string utf8; };
            const LatinCase cases[] = {
                { "DE", { L"\x00DC" L"berraschung", L"und", L"Fu\x00DF" L"ball", L"auf", L"Stra\x00DF" L"e" }, 0, "\xC3\x9C" "berraschung" },
                { "DE", { L"\x00DC" L"berraschung", L"und", L"Fu\x00DF" L"ball", L"auf", L"Stra\x00DF" L"e" }, 2, "Fu\xC3\x9F" "ball" },
                { "FR", { L"L'intelligence", L"artificielle", L"r\x00E9volutionne", L"l'\x00E9" L"conomie" }, 1, "artificielle" },
                { "FR", { L"L'intelligence", L"artificielle", L"r\x00E9volutionne", L"l'\x00E9" L"conomie" }, 2, "r\xC3\xA9volutionne" },
                { "ES", { L"La", L"programaci\x00F3n", L"cient\x00ED" L"fica", L"r\x00E1pidamente" }, 1, "programaci\xC3\xB3n" },
                { "ES", { L"La", L"programaci\x00F3n", L"cient\x00ED" L"fica", L"r\x00E1pidamente" }, 3, "r\xC3\xA1pidamente" },
                { "TR", { L"Modern", L"yapay", L"algoritmalar\x0131", L"h\x0131zla", L"\x00E7\x00F6z\x00FCmleyebilir" }, 2, "algoritmalar\xC4\xB1" },
                { "TR", { L"Modern", L"yapay", L"algoritmalar\x0131", L"h\x0131zla", L"\x00E7\x00F6z\x00FCmleyebilir" }, 4, "\xC3\xA7\xC3\xB6z\xC3\xBCmleyebilir" },
                { "PL", { L"\x0141" L"atwo", L"zauwa\x017C" L"y\x0107", L"ma\x0142y", L"b\x0142\x0105" L"d" }, 0, "\xC5\x81" "atwo" },
                { "PL", { L"\x0141" L"atwo", L"zauwa\x017C" L"y\x0107", L"ma\x0142y", L"b\x0142\x0105" L"d" }, 1, "zauwa\xC5\xBCy\xC4\x87" },
                { "VI", { L"Tr\x00ED", L"tu\x1EC7", L"nh\x00E2n", L"t\x1EA1o", L"thay", L"\x0111\x1ED5i" }, 1, "tu\xE1\xBB\x87" },
                { "VI", { L"Tr\x00ED", L"tu\x1EC7", L"nh\x00E2n", L"t\x1EA1o", L"thay", L"\x0111\x1ED5i" }, 5, "\xC4\x91\xE1\xBB\x95i" },
            };
            for (const auto& c : cases) {
                CapturedImage img;
                std::vector<RectI> rects;
                EXPECT_TRUE(renderRealFontWordsWin(L"Segoe UI", 17, FW_NORMAL, false, 96,
                                                   RGB(255, 255, 255), RGB(20, 24, 30), c.words, L" ", img, rects));
                verifyWordAtPositions(c.tag, img, c.utf8, rects[c.idx], 5);
            }
        }

        // (E) Greek (regular & bold)
        {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = {
                L"\x0397",                                                 // Η
                L"\x03C4\x03B5\x03C7\x03BD\x03B7\x03C4\x03AE",             // τεχνητή
                L"\x03BD\x03BF\x03B7\x03BC\x03BF\x03C3\x03CD\x03BD\x03B7", // νοημοσύνη
                L"\x03B1\x03BB\x03BB\x03AC\x03B6\x03B5\x03B9",             // αλλάζει
                L"\x03BA\x03CC\x03C3\x03BC\x03BF"                          // κόσμο
            };
            EXPECT_TRUE(renderRealFontWordsWin(L"Segoe UI", 18, FW_NORMAL, false, 96,
                                               RGB(24, 28, 36), RGB(236, 240, 248), words, L" ", img, rects));
            verifyWordAtPositions("GR", img, "\xCF\x84\xCE\xB5\xCF\x87\xCE\xBD\xCE\xB7\xCF\x84\xCE\xAE", rects[1], 5);
            verifyWordAtPositions("GR", img, "\xCE\xBD\xCE\xBF\xCE\xB7\xCE\xBC\xCE\xBF\xCF\x83\xCF\x8D\xCE\xBD\xCE\xB7", rects[2], 5);
            verifyWordAtPositions("GR", img, "\xCE\xB1\xCE\xBB\xCE\xBB\xCE\xAC\xCE\xB6\xCE\xB5\xCE\xB9", rects[3], 5);
            verifyWordAtPositions("GR", img, "\xCE\xBA\xCF\x8C\xCF\x83\xCE\xBC\xCE\xBF", rects[4], 5);
        }

        // (F) Korean (Malgun Gothic — spaced Hangul syllables, light & dark, 100% & 150% DPI)
        for (int dpi : { 96, 144 }) {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = {
                L"\xD604\xB300",                               // 현대
                L"\xC778\xACF5\xC9C0\xB2A5",                   // 인공지능
                L"\xC54C\xACE0\xB9AC\xC998\xC744",             // 알고리즘을
                L"\xBD84\xC11D\xD569\xB2C8\xB2E4"              // 분석합니다
            };
            const int px = (dpi == 144) ? 22 : 16;
            EXPECT_TRUE(renderRealFontWordsWin(L"Malgun Gothic", px, FW_NORMAL, false, static_cast<uint32_t>(dpi),
                                               RGB(255, 255, 255), RGB(20, 24, 30), words, L" ", img, rects));
            const int tol = (dpi == 144) ? 6 : 5;
            verifyWordAtPositions("KO", img, "\xED\x98\x84\xEB\x8C\x80", rects[0], tol);
            verifyWordAtPositions("KO", img, "\xEC\x9D\xB8\xEA\xB3\xB5\xEC\xA7\x80\xEB\x8A\xA5", rects[1], tol);
            verifyWordAtPositions("KO", img, "\xEC\x95\x8C\xEA\xB3\xA0\xEB\xA6\xAC\xEC\xA6\x98\xEC\x9D\x84", rects[2], tol);
            verifyWordAtPositions("KO", img, "\xEB\xB6\x84\xEC\x84\x9D\xED\x95\xA9\xEB\x8B\x88\xEB\x8B\xA4", rects[3], tol);
        }

        // (G) Arabic (RTL shaped with Segoe UI & Arial — disconnected letters inside single Arabic words)
        for (const wchar_t* arFont : { L"Segoe UI", L"Arial" }) {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = {
                L"\x0627\x0644\x0630\x0643\x0627\x0621",                         // الذكاء
                L"\x0627\x0644\x0627\x0635\x0637\x0646\x0627\x0639\x064A",       // الاصطناعي
                L"\x064A\x063A\x064A\x0631",                                     // يغير
                L"\x0627\x0644\x0639\x0627\x0644\x0645"                          // العالم
            };
            EXPECT_TRUE(renderRealFontWordsWin(arFont, 20, FW_NORMAL, false, 96,
                                               RGB(255, 255, 255), RGB(20, 24, 30), words, L" ", img, rects, /*rtlOrder=*/true));
            verifyWordAtPositions("AR", img, "\xD8\xA7\xD9\x84\xD8\xB0\xD9\x83\xD8\xA7\xD8\xA1", rects[0], 6);
            verifyWordAtPositions("AR", img, "\xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A", rects[1], 6);
            verifyWordAtPositions("AR", img, "\xD9\x8A\xD8\xBA\xD9\x8A\xD8\xB1", rects[2], 6);
            verifyWordAtPositions("AR", img, "\xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85", rects[3], 6);
        }

        // (H) Hebrew (RTL square script)
        {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = {
                L"\x05D1\x05D9\x05E0\x05D4",                                     // בינה
                L"\x05DE\x05DC\x05D0\x05DB\x05D5\x05EA\x05D9\x05EA",             // מלאכותית
                L"\x05DE\x05E9\x05E0\x05D4",                                     // משנה
                L"\x05D4\x05E2\x05D5\x05DC\x05DD"                                // העולם
            };
            EXPECT_TRUE(renderRealFontWordsWin(L"Segoe UI", 18, FW_NORMAL, false, 96,
                                               RGB(255, 255, 255), RGB(20, 24, 30), words, L" ", img, rects, /*rtlOrder=*/true));
            verifyWordAtPositions("HE", img, "\xD7\x91\xD7\x99\xD7\xA0\xD7\x94", rects[0], 5);
            verifyWordAtPositions("HE", img, "\xD7\x9E\xD7\x9C\xD7\x90\xD7\x9B\xD7\x95\xD7\xAA\xD7\x99\xD7\xAA", rects[1], 5);
            verifyWordAtPositions("HE", img, "\xD7\x9E\xD7\xA9\xD7\xA0\xD7\x94", rects[2], 5);
            verifyWordAtPositions("HE", img, "\xD7\x94\xD7\xA2\xD7\x95\xD7\x9C\xD7\x9D", rects[3], 5);
        }

        // (I) Hindi / Devanagari (Nirmala UI with top shirorekha bar & combining matras)
        {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = {
                L"\x0906\x0927\x0941\x0928\x093F\x0915",                                     // आधुनिक
                L"\x0915\x0943\x0924\x094D\x0930\x093F\x092E",                               // कृत्रिम
                L"\x0926\x0941\x0928\x093F\x092F\x093E",                                     // दुनिया
                L"\x092C\x0926\x0932\x0924\x0940"                                            // बदलती
            };
            EXPECT_TRUE(renderRealFontWordsWin(L"Nirmala UI", 20, FW_NORMAL, false, 96,
                                               RGB(255, 255, 255), RGB(20, 24, 30), words, L" ", img, rects));
            verifyWordAtPositions("HI", img, "\xE0\xA4\x86\xE0\xA4\xA7\xE0\xA5\x81\xE0\xA4\xA8\xE0\xA4\xBF\xE0\xA4\x95", rects[0], 6);
            verifyWordAtPositions("HI", img, "\xE0\xA4\x95\xE0\xA5\x83\xE0\xA4\xA4\xE0\xA5\x8D\xE0\xA4\xB0\xE0\xA4\xBF\xE0\xA4\xAE", rects[1], 6);
            verifyWordAtPositions("HI", img, "\xE0\xA4\xA6\xE0\xA5\x81\xE0\xA4\xA8\xE0\xA4\xBF\xE0\xA4\xAF\xE0\xA4\xBE", rects[2], 6);
            verifyWordAtPositions("HI", img, "\xE0\xA4\xAC\xE0\xA4\xA6\xE0\xA4\xB2\xE0\xA4\xA4\xE0\xA5\x80", rects[3], 6);
        }

        // (J) Thai (unspaced Brahmic — must isolate reasonable word width, never exploding to full line!)
        {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> segs = {
                L"\x0E04\x0E27\x0E32\x0E21\x0E15\x0E48\x0E32\x0E07\x0E02\x0E2D\x0E07\x0E41\x0E15\x0E48\x0E25\x0E48\x0E30",
                L"\x0E40\x0E0A\x0E37\x0E49\x0E2D\x0E0A\x0E32\x0E15\x0E34", // เชื้อชาติ
                L"\x0E2A\x0E38\x0E14\x0E46"
            };
            EXPECT_TRUE(renderRealFontWordsWin(L"Leelawadee UI", 20, FW_NORMAL, false, 96,
                                               RGB(255, 255, 255), RGB(20, 24, 30), segs, L"", img, rects));
            const RectI rThai = rects[1];
            img.cursorX = (rThai.left + rThai.right) / 2;
            img.cursorY = (rThai.top + rThai.bottom) / 2;
            WordLocateHint hTh; hTh.allowSyntheticFallback = false;
            RectI got = locateWordRectAtCursor(img, "\xE0\xB9\x80\xE0\xB8\x8A\xE0\xB8\xB7\xE0\xB9\x89\xE0\xB8\xAD\xE0\xB8\x8A\xE0\xB8\xB2\xE0\xB8\x95\xE0\xB8\xB4", hTh);
            EXPECT_TRUE(!got.empty());
            EXPECT_TRUE(got.width() >= rThai.width() * 60 / 100 && got.width() <= rThai.width() * 145 / 100);
            EXPECT_TRUE(got.contains(img.cursorX, img.cursorY, 6, 4));
        }

        // (K) Isolated single-word UI buttons / headings (NO spaces anywhere on the line!)
        //     Includes pure x-height Russian/Ukrainian/Hebrew/English words where lineH == x-height!
        {
            struct SoloCase {
                const char* tag;
                const wchar_t* font;
                int px;
                std::wstring wword;
                std::string utf8;
                bool rtl;
            };
            const SoloCase soloCases[] = {
                { "SOLO-RU-xheight", L"Segoe UI",      18, L"\x043C\x0435\x043D\x044F\x0435\x0442",                         "\xD0\xBC\xD0\xB5\xD0\xBD\xD1\x8F\xD0\xB5\xD1\x82",                         false }, // меняет
                { "SOLO-UK-xheight", L"Segoe UI",      18, L"\x0441\x043B\x043E\x0432\x043E",                               "\xD1\x81\xD0\xBB\xD0\xBE\xD0\xB2\xD0\xBE",                                 false }, // слово
                { "SOLO-UK-cap",     L"Segoe UI",      18, L"\x0417\x0435\x043B\x0435\x043D\x0441\x044C\x043A\x0438\x0439", "\xD0\x97\xD0\xB5\xD0\xBB\xD0\xB5\xD0\xBD\xD1\x81\xD1\x8C\xD0\xBA\xD0\xB8\xD0\xB9", false }, // Зеленський
                { "SOLO-EN-xheight", L"Segoe UI",      16, L"common",                                                       "common",                                                                    false },
                { "SOLO-HE-xheight", L"Segoe UI",      18, L"\x05DE\x05E9\x05E0\x05D4",                                     "\xD7\x9E\xD7\xA9\xD7\xA0\xD7\x94",                                         true  }, // משנה
                { "SOLO-AR",         L"Segoe UI",      20, L"\x0627\x0644\x0627\x0635\x0637\x0646\x0627\x0639\x064A",       "\xD8\xA7\xD9\x84\xD8\xA7\xD8\xB5\xD8\xB7\xD9\x86\xD8\xA7\xD8\xB9\xD9\x8A", true  }, // الاصطناعي
                { "SOLO-KO",         L"Malgun Gothic", 18, L"\xC778\xACF5\xC9C0\xB2A5",                                     "\xEC\x9D\xB8\xEA\xB3\xB5\xEC\xA7\x80\xEB\x8A\xA5",                         false }, // 인공지능
                { "SOLO-HI",         L"Nirmala UI",    20, L"\x0906\x0927\x0941\x0928\x093F\x0915",                         "\xE0\xA4\x86\xE0\xA4\xA7\xE0\xA5\x81\xE0\xA4\xA8\xE0\xA4\xBF\xE0\xA4\x95", false }, // आधुनिक
            };
            for (const auto& sc : soloCases) {
                CapturedImage img;
                std::vector<RectI> rects;
                EXPECT_TRUE(renderRealFontWordsWin(sc.font, sc.px, FW_NORMAL, false, 96,
                                                   RGB(255, 255, 255), RGB(20, 24, 30),
                                                   { sc.wword }, L" ", img, rects, sc.rtl));
                verifyWordAtPositions(sc.tag, img, sc.utf8, rects[0], 6);
            }
        }

        // (L) 1-character words ("и", "в", "a") and mixed Korean+English prose
        {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = {
                L"\x043C\x0438\x0440", L"\x0438", L"\x0432", L"a", L"model"
            };
            EXPECT_TRUE(renderRealFontWordsWin(L"Segoe UI", 18, FW_NORMAL, false, 96,
                                               RGB(255, 255, 255), RGB(20, 24, 30), words, L" ", img, rects));
            verifyWordAtPositions("SHORT-RU-i", img, "\xD0\xB8", rects[1], 4);
            verifyWordAtPositions("SHORT-RU-v", img, "\xD0\xB2", rects[2], 4);
            verifyWordAtPositions("SHORT-EN-a", img, "a", rects[3], 4);
        }
        {
            CapturedImage img;
            std::vector<RectI> rects;
            const std::vector<std::wstring> words = {
                L"Python", L"\xD55C\xAD6D\xC5B4", L"\xBAA8\xB378" // Python 한국어 모델
            };
            EXPECT_TRUE(renderRealFontWordsWin(L"Malgun Gothic", 18, FW_NORMAL, false, 96,
                                               RGB(255, 255, 255), RGB(20, 24, 30), words, L" ", img, rects));
            verifyWordAtPositions("MIX-EN-KO", img, "Python", rects[0], 5);
            verifyWordAtPositions("MIX-KO-word", img, "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4", rects[1], 5);
            verifyWordAtPositions("MIX-KO-model", img, "\xEB\xAA\xA8\xEB\x8D\xB8", rects[2], 5);
        }
    }
#endif
}
