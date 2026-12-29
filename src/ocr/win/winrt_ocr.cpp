#include "ocr/win/winrt_ocr.h"
#include "ocr/win/uia_word_picker.h"
#include "ocr/ocr_game_preprocess.h"
#include "ocr/ocr_internal.h"
#include "ocr/sentence_extractor.h"
#include "common/i18n.h"
#include "common/log.h"
#include "common/utf8.h"

#include <windows.h>
#include <MemoryBuffer.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <vector>

using namespace winrt;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Globalization;
using namespace winrt::Windows::Graphics::Imaging;
using namespace winrt::Windows::Media::Ocr;

namespace hoverdict {

struct WinrtOcrEngine::Impl {
    struct CachedEngine {
        std::string tag;       // Original BCP-47 tag (e.g. "en-US", "zh-Hans-CN", "tr-TR")
        std::string lowerTag;  // Lowercased tag
        bool isCjk = false;
        bool isLatin = false;
        OcrEngine engine{ nullptr };
    };

    std::mutex mu;
    std::vector<CachedEngine> engines;
    int maxImageDim = 4096;
    bool initTried = false;

    static int tagScoreForSourceCode(const std::string& lowTag, const std::string& srcCode) {
        if (srcCode == "en") {
            if (lowTag == "en-us") return 100;
            if (lowTag.rfind("en-", 0) == 0 || lowTag == "en") return 90;
            return 0;
        }
        if (srcCode == "zh") {
            if (lowTag.rfind("zh-hans", 0) == 0 || lowTag == "zh-cn" || lowTag == "zh-sg") return 100;
            if (lowTag.rfind("zh", 0) == 0) return 90;
            return 0;
        }
        if (srcCode.size() == 2) {
            if (lowTag == srcCode || lowTag.rfind(srcCode + "-", 0) == 0) return 100;
        }
        return 0;
    }

    bool ensureEngines() {
        if (!engines.empty()) return true;
        if (initTried) return false;
        initTried = true;
        try {
            maxImageDim = std::max(1024, static_cast<int>(OcrEngine::MaxImageDimension()));
            auto avail = OcrEngine::AvailableRecognizerLanguages();
            std::string logList;
            for (const auto& lang : avail) {
                std::string tag = wideToUtf8(std::wstring(lang.LanguageTag().c_str()));
                std::string low = toLowerAscii(tag);
                OcrEngine eng = OcrEngine::TryCreateFromLanguage(lang);
                if (eng) {
                    if (!logList.empty()) logList += ", ";
                    logList += tag;
                    engines.push_back({ tag, low, isCjkLanguageCode(low), isLatinLanguageCode(low), std::move(eng) });
                }
            }
            if (engines.empty()) {
                OcrEngine fb = OcrEngine::TryCreateFromUserProfileLanguages();
                if (fb) {
                    std::string tag = wideToUtf8(std::wstring(fb.RecognizerLanguage().LanguageTag().c_str()));
                    std::string low = toLowerAscii(tag);
                    logList = tag;
                    engines.push_back({ tag, low, isCjkLanguageCode(low), isLatinLanguageCode(low), std::move(fb) });
                }
            }
            if (engines.empty()) {
                logErr("WinRT OcrEngine creation failed: no supported language installed");
                return false;
            }
            logInfo("WinRT OCR packs ready: [" + logList + "]");
        } catch (const hresult_error& e) {
            logErr("WinRT OcrEngine init exception: " + wideToUtf8(std::wstring(e.message().c_str())));
        }
        return !engines.empty();
    }

    // Builds an ordered list of installed engine indices matching `opts.sourceLanguages`.
    // Caps at 4 engines so users reading e.g. EN+ZH+JA+KO can use all installed packs (clean hits short-circuit on engine 0).
    static std::vector<size_t> selectEngineOrderFor(const std::vector<CachedEngine>& engList,
                                                    const OcrPickupOptions& opts) {
        std::vector<size_t> order;
        auto addIdx = [&](size_t idx) {
            if (std::find(order.begin(), order.end(), idx) == order.end() && order.size() < 5) {
                order.push_back(idx);
            }
        };

        auto findBestForCode = [&](const std::string& code) -> int {
            int bestIdx = -1;
            int bestScore = 0;
            for (size_t i = 0; i < engList.size(); ++i) {
                int sc = tagScoreForSourceCode(engList[i].lowerTag, code);
                if (sc > bestScore) {
                    bestScore = sc;
                    bestIdx = static_cast<int>(i);
                }
            }
            return bestIdx;
        };

        bool wantsLatin = false;
        for (const auto& raw : opts.sourceLanguages) {
            std::string code = normalizeSourceLanguageCode(raw);
            if (code.empty()) continue;
            if (isLatinLanguageCode(code)) wantsLatin = true;
            int idx = findBestForCode(code);
            if (idx >= 0) {
                addIdx(static_cast<size_t>(idx));
            }
        }

        if (wantsLatin) {
            bool hasLatinInOrder = false;
            for (size_t idx : order) {
                if (engList[idx].isLatin) { hasLatinInOrder = true; break; }
            }
            if (!hasLatinInOrder) {
                int enIdx = findBestForCode("en");
                if (enIdx >= 0) addIdx(static_cast<size_t>(enIdx));
                else {
                    for (size_t i = 0; i < engList.size(); ++i) {
                        if (engList[i].isLatin) { addIdx(i); break; }
                    }
                }
            }
        }

        // Fill remaining fallback slots with any other installed non-Latin recognizer packs
        // (clean primary hits short-circuit immediately without running fallback engines).
        for (size_t i = 0; i < engList.size(); ++i) {
            if (!engList[i].isLatin) addIdx(i);
        }

        if (order.empty() && !engList.empty()) {
            order.push_back(0);
        }
        return order;
    }

    static bool hasMissingRequestedNonLatinEngine(const std::vector<CachedEngine>& engList,
                                                  const OcrPickupOptions& opts) {
        for (const auto& raw : opts.sourceLanguages) {
            const std::string code = normalizeSourceLanguageCode(raw);
            if (code.empty() || isLatinLanguageCode(code)) continue;
            bool matched = false;
            for (const auto& e : engList) {
                if (tagScoreForSourceCode(e.lowerTag, code) > 0) {
                    matched = true;
                    break;
                }
            }
            if (!matched) return true;
        }
        return false;
    }

    template <typename T>
    struct ScopeClose {
        T& obj;
        ~ScopeClose() { if (obj) { try { obj.Close(); } catch (...) {} } }
    };

    static RectI computeOcrSubRect(const CapturedImage& img) {
        const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f);
        const int halfW = static_cast<int>(std::round(840.0f * dpiScale));
        const int halfH = static_cast<int>(std::round(240.0f * dpiScale));
        return clampAndRebalanceRect(img.cursorX - img.screenX, img.cursorY - img.screenY,
                                     halfW, halfH, { 0, 0, img.width, img.height });
    }

    static SoftwareBitmap buildSoftwareBitmap(const CapturedImage& img,
                                              const RectI& subRect,
                                              int requestedScale,
                                              bool invertContrast,
                                              int maxDim,
                                              double& outScaleX,
                                              double& outScaleY) {
        const int fullW = img.width;
        const int subX = subRect.left;
        const int subY = subRect.top;
        const int srcW = std::max(1, subRect.width());
        const int srcH = std::max(1, subRect.height());
        const int safeMax = std::max(512, maxDim);
        int scaleFactor = requestedScale;
        if (scaleFactor > 1 && (srcW * scaleFactor > safeMax || srcH * scaleFactor > safeMax)) {
            scaleFactor = 1;
        }
        int dstW = srcW * scaleFactor;
        int dstH = srcH * scaleFactor;
        bool downscale = false;
        if (dstW > safeMax || dstH > safeMax) {
            const double fit = std::min(static_cast<double>(safeMax) / srcW,
                                        static_cast<double>(safeMax) / srcH);
            dstW = std::clamp(static_cast<int>(std::floor(srcW * fit)), 1, safeMax);
            dstH = std::clamp(static_cast<int>(std::floor(srcH * fit)), 1, safeMax);
            downscale = true;
        }
        outScaleX = static_cast<double>(dstW) / static_cast<double>(srcW);
        outScaleY = static_cast<double>(dstH) / static_cast<double>(srcH);

        SoftwareBitmap bmp(BitmapPixelFormat::Bgra8, dstW, dstH, BitmapAlphaMode::Ignore);
        BitmapBuffer lock = bmp.LockBuffer(BitmapBufferAccessMode::Write);
        ScopeClose<BitmapBuffer> lockGuard{ lock };
        IMemoryBufferReference ref = lock.CreateReference();
        ScopeClose<IMemoryBufferReference> refGuard{ ref };

        uint8_t* dstBase = nullptr;
        uint32_t capacity = 0;
        ref.as<::Windows::Foundation::IMemoryBufferByteAccess>()->GetBuffer(&dstBase, &capacity);

        BitmapPlaneDescription desc = lock.GetPlaneDescription(0);
        const int dstStride = desc.Stride;
        const uint8_t* src = img.bgra.data();

        auto mapChannel = [invertContrast](int v) -> uint8_t {
            if (invertContrast) {
                v = 255 - v;
                v = ((v - 128) * 145) / 100 + 128;
            }
            if (v < 0) return 0;
            if (v > 255) return 255;
            return static_cast<uint8_t>(v);
        };

        if (downscale) {
            for (int y = 0; y < dstH; ++y) {
                const double sy = (y + 0.5) / outScaleY - 0.5;
                const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, srcH - 1);
                const int y1 = std::min(srcH - 1, y0 + 1);
                const int wy = static_cast<int>(std::round(std::clamp(sy - y0, 0.0, 1.0) * 256.0));
                const uint8_t* r0 = src + (static_cast<size_t>(subY + y0) * fullW + subX) * 4;
                const uint8_t* r1 = src + (static_cast<size_t>(subY + y1) * fullW + subX) * 4;
                uint8_t* dRow = dstBase + static_cast<size_t>(y) * dstStride;
                for (int x = 0; x < dstW; ++x) {
                    const double sx = (x + 0.5) / outScaleX - 0.5;
                    const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, srcW - 1);
                    const int x1 = std::min(srcW - 1, x0 + 1);
                    const int wx = static_cast<int>(std::round(std::clamp(sx - x0, 0.0, 1.0) * 256.0));
                    const uint8_t* p00 = r0 + x0 * 4;
                    const uint8_t* p10 = r0 + x1 * 4;
                    const uint8_t* p01 = r1 + x0 * 4;
                    const uint8_t* p11 = r1 + x1 * 4;
                    for (int c = 0; c < 3; ++c) {
                        const int top = p00[c] * (256 - wx) + p10[c] * wx;
                        const int bot = p01[c] * (256 - wx) + p11[c] * wx;
                        const int v = (top * (256 - wy) + bot * wy + 32768) >> 16;
                        dRow[x * 4 + c] = mapChannel(v);
                    }
                    dRow[x * 4 + 3] = 255;
                }
            }
        } else if (scaleFactor == 1) {
            for (int y = 0; y < srcH; ++y) {
                const uint8_t* sRow = src + (static_cast<size_t>(subY + y) * fullW + subX) * 4;
                uint8_t* dRow = dstBase + static_cast<size_t>(y) * dstStride;
                if (!invertContrast) {
                    std::memcpy(dRow, sRow, static_cast<size_t>(srcW) * 4);
                } else {
                    for (int x = 0; x < srcW; ++x) {
                        dRow[x * 4 + 0] = mapChannel(sRow[x * 4 + 0]);
                        dRow[x * 4 + 1] = mapChannel(sRow[x * 4 + 1]);
                        dRow[x * 4 + 2] = mapChannel(sRow[x * 4 + 2]);
                        dRow[x * 4 + 3] = 255;
                    }
                }
            }
        } else {
            // Symmetric centered 2x bilinear (9:3:3:1 weights, zero subpixel phase shift).
            // Avoids alternating nearest/blend striping that collapses thin inner strokes on small CJK glyphs (e.g. 闻->闫).
            for (int y = 0; y < dstH; ++y) {
                int yc = y >> 1;
                int yn = (y & 1) ? std::min(srcH - 1, yc + 1) : std::max(0, yc - 1);
                const uint8_t* rc = src + (static_cast<size_t>(subY + yc) * fullW + subX) * 4;
                const uint8_t* rn = src + (static_cast<size_t>(subY + yn) * fullW + subX) * 4;
                uint8_t* dRow = dstBase + static_cast<size_t>(y) * dstStride;

                for (int x = 0; x < dstW; ++x) {
                    int xc = x >> 1;
                    int xn = (x & 1) ? std::min(srcW - 1, xc + 1) : std::max(0, xc - 1);

                    const uint8_t* pcc = rc + xc * 4;
                    const uint8_t* pcn = rc + xn * 4;
                    const uint8_t* pnc = rn + xc * 4;
                    const uint8_t* pnn = rn + xn * 4;

                    int b = (9 * pcc[0] + 3 * pcn[0] + 3 * pnc[0] + pnn[0] + 8) >> 4;
                    int g = (9 * pcc[1] + 3 * pcn[1] + 3 * pnc[1] + pnn[1] + 8) >> 4;
                    int r = (9 * pcc[2] + 3 * pcn[2] + 3 * pnc[2] + pnn[2] + 8) >> 4;

                    dRow[x * 4 + 0] = mapChannel(b);
                    dRow[x * 4 + 1] = mapChannel(g);
                    dRow[x * 4 + 2] = mapChannel(r);
                    dRow[x * 4 + 3] = 255;
                }
            }
        }

        return bmp;
    }

    static std::vector<OcrLineBox> extractLines(OcrResult const& res,
                                                int originScreenX,
                                                int originScreenY,
                                                double scaleX,
                                                double scaleY) {
        std::vector<OcrLineBox> lines;
        auto winLines = res.Lines();
        lines.reserve(winLines.Size());

        const double invScaleX = 1.0 / std::max(1e-6, scaleX);
        const double invScaleY = 1.0 / std::max(1e-6, scaleY);

        for (const auto& wl : winLines) {
            OcrLineBox lb;
            lb.text = wideToUtf8(std::wstring(wl.Text().c_str()));
            bool firstWord = true;

            for (const auto& ww : wl.Words()) {
                Rect br = ww.BoundingRect();
                OcrWordBox wb;
                wb.text = wideToUtf8(std::wstring(ww.Text().c_str()));
                wb.screenRect.left   = originScreenX + static_cast<int>(std::floor(br.X * invScaleX));
                wb.screenRect.top    = originScreenY + static_cast<int>(std::floor(br.Y * invScaleY));
                wb.screenRect.right  = originScreenX + static_cast<int>(std::ceil((br.X + br.Width) * invScaleX));
                wb.screenRect.bottom = originScreenY + static_cast<int>(std::ceil((br.Y + br.Height) * invScaleY));

                if (firstWord) {
                    lb.screenRect = wb.screenRect;
                    firstWord = false;
                } else {
                    lb.screenRect.left   = std::min(lb.screenRect.left,   wb.screenRect.left);
                    lb.screenRect.top    = std::min(lb.screenRect.top,    wb.screenRect.top);
                    lb.screenRect.right  = std::max(lb.screenRect.right,  wb.screenRect.right);
                    lb.screenRect.bottom = std::max(lb.screenRect.bottom, wb.screenRect.bottom);
                }
                lb.words.push_back(std::move(wb));
            }
            if (!lb.words.empty()) {
                lines.push_back(std::move(lb));
            }
        }
        return lines;
    }

    static bool hasGarbledLineInRadius(const std::vector<OcrLineBox>& lines,
                                       int cursorX,
                                       int cursorY,
                                       uint32_t dpi,
                                       float dipRadiusX,
                                       float dipRadiusY) {
        const float scale = static_cast<float>(dpi) / 96.0f;
        const int radiusY = static_cast<int>(std::round(dipRadiusY * scale));
        const int radiusX = static_cast<int>(std::round(dipRadiusX * scale));
        for (const auto& line : lines) {
            if (line.screenRect.bottom < cursorY - radiusY ||
                line.screenRect.top > cursorY + radiusY) {
                continue;
            }
            if (line.screenRect.right < cursorX - radiusX ||
                line.screenRect.left > cursorX + radiusX) {
                continue;
            }
            if (isGarbledOcrLine(line)) return true;
        }
        return false;
    }

    static bool hasGarbledLineNearCursor(const std::vector<OcrLineBox>& lines,
                                         int cursorX,
                                         int cursorY,
                                         uint32_t dpi) {
        return hasGarbledLineInRadius(lines, cursorX, cursorY, dpi, 360.0f, 140.0f);
    }

    static bool hasGarbledLineAtCursorRow(const std::vector<OcrLineBox>& lines,
                                          int cursorX,
                                          int cursorY,
                                          uint32_t dpi) {
        return hasGarbledLineInRadius(lines, cursorX, cursorY, dpi, 180.0f, 36.0f);
    }

    static OcrHit runEngineOnBitmap(const CachedEngine& ce,
                                    SoftwareBitmap const& bmp,
                                    const CapturedImage& img,
                                    const RectI& subRect,
                                    double scaleX,
                                    double scaleY,
                                    const WordExistsFn& isKnownWord,
                                    const OcrPickupOptions& opts,
                                    std::vector<OcrLineBox>* outLines = nullptr) {
        OcrHit hit;
        try {
            OcrResult res = ce.engine.RecognizeAsync(bmp).get();
            std::vector<OcrLineBox> lines = extractLines(
                res, img.screenX + subRect.left, img.screenY + subRect.top, scaleX, scaleY);
            mergeTightSplitAsciiWords(lines, isKnownWord);
            hit = extractHoveredWordAndSentence(lines, img.cursorX, img.cursorY, img.dpi, isKnownWord, opts);
            if (outLines) *outLines = std::move(lines);
        } catch (const hresult_error& e) {
            logWarn("WinRT OCR pass exception (" + ce.tag + "): " + wideToUtf8(std::wstring(e.message().c_str())));
        }
        return hit;
    }

    struct PassDiagnostics {
        bool sawBoxAtCursor = false;
        bool sawGarbledNearCursor = false;
        bool sawGarbledAtCursorRow = false;
        bool sawAnyLines = false;
    };

    static bool hasWordBoxAtCursor(const std::vector<OcrLineBox>& lines,
                                   int cursorX,
                                   int cursorY,
                                   uint32_t dpi) {
        const float scale = static_cast<float>(dpi) / 96.0f;
        const int padX = static_cast<int>(std::round(24.0f * scale));
        const int padY = static_cast<int>(std::round(18.0f * scale));
        for (const auto& line : lines) {
            for (const auto& w : line.words) {
                if (cursorX >= w.screenRect.left - padX && cursorX <= w.screenRect.right + padX &&
                    cursorY >= w.screenRect.top - padY && cursorY <= w.screenRect.bottom + padY) {
                    return true;
                }
            }
        }
        return false;
    }

    static bool isCleanLatinWordFromCjkRescue(const std::string& w, const WordExistsFn& isKnownWord) {
        if (w.empty()) return false;
        if (isCjkDominantUtf8(w)) return true;
        if (isKnownWord && isKnownWord(w)) return true;
        if (w.size() < 4) return false;
        bool hasLower = false;
        for (unsigned char c : w) {
            if (c >= 'a' && c <= 'z') {
                hasLower = true;
            } else if (!(c >= 'A' && c <= 'Z')) {
                return false;
            }
        }
        return hasLower;
    }

    static OcrHit runPass(const std::vector<CachedEngine>& engList,
                          int maxDim,
                          const CapturedImage& img,
                          const RectI& subRect,
                          int scaleFactor,
                          bool invertContrast,
                          const WordExistsFn& isKnownWord,
                          const OcrPickupOptions& opts,
                          const std::vector<size_t>& order,
                          PassDiagnostics* outDiag = nullptr) {
        OcrHit hit;
        PassDiagnostics diag;
        if (order.empty()) {
            if (outDiag) *outDiag = diag;
            return hit;
        }
        try {
            double sx = 1.0, sy = 1.0;
            SoftwareBitmap bmp = buildSoftwareBitmap(img, subRect, scaleFactor, invertContrast, maxDim, sx, sy);
            ScopeClose<SoftwareBitmap> bmpGuard{ bmp };

            std::vector<OcrLineBox> primaryLines;
            size_t activeEngIdx = order[0];
            hit = runEngineOnBitmap(engList[activeEngIdx], bmp, img, subRect, sx, sy, isKnownWord, opts, &primaryLines);
            if (!primaryLines.empty()) diag.sawAnyLines = true;
            const bool primarySawGarbled = hasGarbledLineNearCursor(primaryLines, img.cursorX, img.cursorY, img.dpi);
            bool activeSawGarbled = primarySawGarbled;
            if (primarySawGarbled) diag.sawGarbledNearCursor = true;
            if (hasGarbledLineAtCursorRow(primaryLines, img.cursorX, img.cursorY, img.dpi)) diag.sawGarbledAtCursorRow = true;
            if (hasWordBoxAtCursor(primaryLines, img.cursorX, img.cursorY, img.dpi)) diag.sawBoxAtCursor = true;

            for (size_t k = 1; k < order.size(); ++k) {
                if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) break;
                bool needNext = !hit.found;
                if (!needNext) {
                    const bool knownActive = isKnownWord ? isKnownWord(hit.word) : false;
                    const size_t wordCps = countUtf8Codepoints(hit.word);
                    const auto& activeEng = engList[activeEngIdx];
                    const auto& nextEng = engList[order[k]];
                    const bool nextIsJa = (nextEng.lowerTag == "ja" || nextEng.lowerTag.rfind("ja-", 0) == 0);
                    const bool activeIsJa = (activeEng.lowerTag == "ja" || activeEng.lowerTag.rfind("ja-", 0) == 0);
                    const ScriptCounts sentSc = countScriptsUtf8(hit.sentence);

                    if (looksLikeGarbledOcrText(hit.sentence)) {
                        needNext = true;
                    } else if (activeSawGarbled) {
                        needNext = true;
                    } else if (!hit.hasSentenceContext && activeEng.isLatin && nextEng.isCjk) {
                        // Embedded English token inside a Japanese/Chinese sentence (e.g. "Python" in
                        // "最新のPythonライブラリ..."): Latin OCR sees isolated "Python" with no sentence;
                        // let CJK/JA OCR recover the full surrounding sentence!
                        needNext = true;
                    } else if (!activeIsJa && nextIsJa && sentSc.cjk > 0 && sentSc.kana == 0) {
                        // Chinese OCR on a Kanji word inside a Japanese line strips/mangles Kana even when
                        // the hovered Kanji happens to exist in CC-CEDICT; let `ja` OCR verify Kana context.
                        needNext = true;
                    } else if (wordCps <= 3 && activeEng.isLatin && nextEng.isCjk && !hit.lineWords.empty()) {
                        // A tiny 1-3 char ASCII hit ("in", "on", "AI") whose own visual line has no >=4-letter
                        // clean Latin prose word may sit inside or misread a CJK/Japanese line — verify with CJK/JA!
                        bool lineHasLongLatin = false;
                        for (const auto& lw : hit.lineWords) {
                            std::string cl = cleanLookupToken(lw.text);
                            if (cl.size() >= 4 && ocr_detail::isPureLatinWordToken(cl)) { lineHasLongLatin = true; break; }
                        }
                        if (!lineHasLongLatin) needNext = true;
                    } else if (isKnownWord && !knownActive) {
                        if (wordCps <= 3 || (!hit.hasSentenceContext && activeEng.isLatin)) {
                            needNext = true;
                        }
                    }
                }
                if (!needNext) break;

                std::vector<OcrLineBox> nextLines;
                OcrHit nextHit = runEngineOnBitmap(engList[order[k]], bmp, img, subRect, sx, sy, isKnownWord, opts, &nextLines);
                if (!nextLines.empty()) diag.sawAnyLines = true;
                const bool nextSawGarbled = hasGarbledLineNearCursor(nextLines, img.cursorX, img.cursorY, img.dpi);
                if (nextSawGarbled) diag.sawGarbledNearCursor = true;
                if (hasGarbledLineAtCursorRow(nextLines, img.cursorX, img.cursorY, img.dpi)) diag.sawGarbledAtCursorRow = true;
                if (hasWordBoxAtCursor(nextLines, img.cursorX, img.cursorY, img.dpi)) diag.sawBoxAtCursor = true;

                if (!hit.found && nextHit.found &&
                    engList[order[0]].isLatin && engList[order[k]].isCjk &&
                    primarySawGarbled &&
                    !isCleanLatinWordFromCjkRescue(nextHit.word, isKnownWord)) {
                    nextHit = OcrHit{};
                }

                const std::string prevWord = hit.word;
                const std::string prevSent = hit.sentence;
                const bool wasFound = hit.found;
                hit = chooseBetterOcrHit(hit, nextHit, isKnownWord);
                if (nextHit.found && (!wasFound || hit.word != prevWord || hit.sentence != prevSent)) {
                    activeEngIdx = order[k];
                    activeSawGarbled = nextSawGarbled;
                }
            }
        } catch (const hresult_error& e) {
            logWarn("WinRT OCR pass exception: " + wideToUtf8(std::wstring(e.message().c_str())));
        }
        if (outDiag) *outDiag = diag;
        return hit;
    }

    struct CursorLocalStats {
        double avgLum = 255.0;
        int contrast = 0;
    };

    static CursorLocalStats estimateCursorLocalStats(const CapturedImage& img) {
        CursorLocalStats st;
        if (!img.valid()) return st;
        const int cx = img.cursorX - img.screenX;
        const int cy = img.cursorY - img.screenY;
        const int halfW = 90;
        const int halfH = 45;
        const int x0 = std::max(0, cx - halfW);
        const int y0 = std::max(0, cy - halfH);
        const int x1 = std::min(img.width, cx + halfW);
        const int y1 = std::min(img.height, cy + halfH);
        if (x1 <= x0 || y1 <= y0) return st;

        uint64_t sum = 0;
        uint64_t count = 0;
        int minL = 255;
        int maxL = 0;
        for (int y = y0; y < y1; y += 2) {
            const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
            for (int x = x0; x < x1; x += 2) {
                const uint8_t* p = row + x * 4;
                int lum = static_cast<int>((static_cast<uint64_t>(p[2]) * 77 +
                                            static_cast<uint64_t>(p[1]) * 150 +
                                            static_cast<uint64_t>(p[0]) * 29) >> 8);
                sum += static_cast<uint64_t>(lum);
                if (lum < minL) minL = lum;
                if (lum > maxL) maxL = lum;
                ++count;
            }
        }
        if (count > 0) {
            st.avgLum = static_cast<double>(sum) / static_cast<double>(count);
            st.contrast = maxL - minL;
        }
        return st;
    }
};

WinrtOcrEngine::WinrtOcrEngine() : impl_(new Impl()) {}
WinrtOcrEngine::~WinrtOcrEngine() { delete impl_; }

OcrHit WinrtOcrEngine::recognizeAtCursor(const CapturedImage& img,
                                         const WordExistsFn& isKnownWord,
                                         const OcrPickupOptions& opts) {
    auto t0 = std::chrono::steady_clock::now();
    OcrHit hit;
    if (!img.valid()) return hit;

    // Tier-0: Zero-mistake Windows UI Automation / Win32 Edit selectable-text pickup (<2-15ms).
    if (img.targetRootHwnd != 0) {
        OcrHit uiaHit = tryUiaWordPickupAtPoint(
            img.cursorX, img.cursorY, img.dpi, isKnownWord, opts, img.targetRootHwnd);
        if (uiaHit.found) {
            uiaHit.elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
            return uiaHit;
        }
    }

    std::vector<Impl::CachedEngine> engSnap;
    int maxDim = 4096;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (!impl_->ensureEngines()) return hit;
        engSnap = impl_->engines;
        maxDim = impl_->maxImageDim;
    }

    std::vector<size_t> order = Impl::selectEngineOrderFor(engSnap, opts);
    const RectI subRect = Impl::computeOcrSubRect(img);
    const int scale = (img.dpi <= 120 && subRect.width() <= 1920 && subRect.height() <= 900) ? 2 : 1;
    Impl::PassDiagnostics pass1Diag;
    hit = Impl::runPass(engSnap, maxDim, img, subRect, scale, false, isKnownWord, opts, order, &pass1Diag);

    // On HiDPI screens (scale == 1, including 120 DPI / 125% and 144 DPI / 150% 4K), small fonts
    // (<=18 DIPs) can suffer interior-stroke collapse on CJK glyphs (e.g. 闻->闫) or miss entirely at 1x.
    // Do not let distant HUD garble outside the cursor box block the tight 2x cursor strip retry.
    if (scale == 1 && !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
        const float dpiScale = std::max(1.0f, static_cast<float>(img.dpi) / 96.0f);
        const int smallGlyphMaxPx = std::max(20, static_cast<int>(std::round(18.0f * dpiScale)));
        const bool needSmallGlyph2x =
            hit.found && !hit.wordRect.empty() && hit.wordRect.height() <= smallGlyphMaxPx &&
            (hit.isProvisionalCjkChar || (isKnownWord && !isKnownWord(hit.word)));
        // Allow tight 2x cursor strip when distant HUD elements were garbled, while still skipping 2x
        // when the cursor's own text row already produced uninstalled-script mojibake (e.g. Arabic/Thai).
        const bool needMiss2x = !hit.found && !pass1Diag.sawBoxAtCursor && !pass1Diag.sawGarbledAtCursorRow;
        if (needSmallGlyph2x || needMiss2x) {
            const RectI focusRect = clampAndRebalanceRect(
                img.cursorX - img.screenX, img.cursorY - img.screenY,
                static_cast<int>(std::round(480.0f * dpiScale)),
                static_cast<int>(std::round(96.0f * dpiScale)),
                { 0, 0, img.width, img.height });
            if (focusRect.width() <= 1920 && focusRect.height() <= 600) {
                OcrHit hiHit = Impl::runPass(engSnap, maxDim, img, focusRect, 2, false, isKnownWord, opts, order);
                if (hiHit.found) {
                    if (!hit.found) {
                        hit = std::move(hiHit);
                    } else if (hit.isProvisionalCjkChar && !looksLikeGarbledOcrText(hiHit.sentence)) {
                        hit = std::move(hiHit);
                    } else {
                        hit = chooseBetterOcrHit(hit, hiHit, isKnownWord);
                    }
                }
            }
        }
    }

    // Outlined game subtitle / HUD rescue: isolate bright/colored strokes enclosed by dark outlines
    // over bright or busy 3D backgrounds onto clean white paper and run a fast 2x strip pass.
    if (!hit.found && !pass1Diag.sawGarbledAtCursorRow &&
        !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
        CapturedImage outlinedStrip;
        if (tryBuildOutlinedSubtitleStrip(img, outlinedStrip)) {
            const RectI stripLocal{ 0, 0, outlinedStrip.width, outlinedStrip.height };
            OcrHit outHit = Impl::runPass(engSnap, maxDim, outlinedStrip, stripLocal, 2, false, isKnownWord, opts, order);
            if (outHit.found) {
                hit = std::move(outHit);
            }
        }
    }

    if (!hit.found && !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
        const Impl::CursorLocalStats localStats = Impl::estimateCursorLocalStats(img);
        const bool rejectedHighContrastScript =
            ((pass1Diag.sawBoxAtCursor || pass1Diag.sawGarbledNearCursor) && localStats.contrast >= 110) ||
            (pass1Diag.sawAnyLines && localStats.contrast >= 140);
        if (localStats.avgLum < 145.0 && !rejectedHighContrastScript) {
            OcrHit retry = Impl::runPass(engSnap, maxDim, img, subRect, scale, true, isKnownWord, opts, order);
            if (retry.found) {
                hit = std::move(retry);
            }
        }
    }

    hit.hasUninstalledRequestedScript = Impl::hasMissingRequestedNonLatinEngine(engSnap, opts);
    auto t1 = std::chrono::steady_clock::now();
    hit.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return hit;
}

std::string WinrtOcrEngine::recognizeRegionText(const CapturedImage& img,
                                                const OcrPickupOptions& opts) {
    if (!img.valid()) return {};

    std::vector<Impl::CachedEngine> engSnap;
    int maxDim = 4096;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (!impl_->ensureEngines()) return {};
        engSnap = impl_->engines;
        maxDim = impl_->maxImageDim;
    }

    std::vector<size_t> order = Impl::selectEngineOrderFor(engSnap, opts);
    if (order.empty()) return {};

    const RectI fullRect{ 0, 0, img.width, img.height };
    const int scale = (img.dpi <= 120 && img.width <= 1600 && img.height <= 1200) ? 2 : 1;

    auto joinLinesToParagraphs = [](std::vector<OcrLineBox> lines) -> std::string {
        if (lines.empty()) return {};
        ocr_detail::sortOcrLinesByReadingOrder(lines);

        // Median line height to distinguish wrapped lines vs. paragraph breaks
        std::vector<int> heights;
        heights.reserve(lines.size());
        for (const auto& l : lines) heights.push_back(std::max(8, l.screenRect.height()));
        std::nth_element(heights.begin(), heights.begin() + heights.size() / 2, heights.end());
        const int medH = std::max(10, heights[heights.size() / 2]);

        std::string out;
        int prevBottom = lines[0].screenRect.bottom;
        for (size_t i = 0; i < lines.size(); ++i) {
            std::string lt = trimAscii(lines[i].text);
            if (lt.empty()) continue;
            if (!out.empty()) {
                int gap = lines[i].screenRect.top - prevBottom;
                if (gap > static_cast<int>(medH * 0.85f)) {
                    out += "\n\n";
                } else if (!out.empty() && out.back() == '-' && lt.size() > 1 &&
                           static_cast<unsigned char>(lt[0]) >= 'a' && static_cast<unsigned char>(lt[0]) <= 'z') {
                    out.pop_back(); // Rejoin hyphenated line break
                } else {
                    const bool unspacedJoin = isUnspacedDominantUtf8(lt) && isUnspacedDominantUtf8(out);
                    if (!unspacedJoin) out.push_back(' ');
                }
            }
            out += lt;
            prevBottom = std::max(prevBottom, lines[i].screenRect.bottom);
        }
        return trimAscii(out);
    };

    auto runRegionPass = [&](bool invertContrast) -> std::string {
        std::string best;
        try {
            double sx = 1.0, sy = 1.0;
            SoftwareBitmap bmp = Impl::buildSoftwareBitmap(img, fullRect, scale, invertContrast, maxDim, sx, sy);
            Impl::ScopeClose<SoftwareBitmap> bmpGuard{ bmp };
            for (size_t idx : order) {
                if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) break;
                OcrResult res = engSnap[idx].engine.RecognizeAsync(bmp).get();
                auto lines = Impl::extractLines(res, img.screenX, img.screenY, sx, sy);
                std::string text = joinLinesToParagraphs(std::move(lines));
                if (text.empty()) continue;
                if (best.empty() || (!looksLikeGarbledOcrText(text) && looksLikeGarbledOcrText(best)) ||
                    (looksLikeGarbledOcrText(best) == looksLikeGarbledOcrText(text) && text.size() > best.size() + 8)) {
                    best = std::move(text);
                }
                if (!looksLikeGarbledOcrText(best)) break;
            }
        } catch (const hresult_error& e) {
            logWarn("WinRT region OCR exception: " + wideToUtf8(std::wstring(e.message().c_str())));
        }
        return best;
    };

    std::string text = runRegionPass(false);
    if (text.empty() && !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
        // Compute average luminance across region for dark-UI contrast-inversion retry
        uint64_t sum = 0, cnt = 0;
        const int stepX = std::max(1, img.width / 48);
        const int stepY = std::max(1, img.height / 48);
        for (int y = 0; y < img.height; y += stepY) {
            const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
            for (int x = 0; x < img.width; x += stepX) {
                const uint8_t* p = row + x * 4;
                sum += (static_cast<uint64_t>(p[2]) * 77 + static_cast<uint64_t>(p[1]) * 150 + static_cast<uint64_t>(p[0]) * 29) >> 8;
                ++cnt;
            }
        }
        if (cnt > 0 && (static_cast<double>(sum) / static_cast<double>(cnt)) < 145.0) {
            text = runRegionPass(true);
        }
    }
    return text;
}

} // namespace hoverdict
