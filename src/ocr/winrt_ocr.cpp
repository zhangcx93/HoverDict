#include "ocr/winrt_ocr.h"
#include "ocr/sentence_extractor.h"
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
    std::mutex mu;
    OcrEngine enEngine{ nullptr };
    OcrEngine cjkEngine{ nullptr };
    bool primaryIsCjk = false;
    std::string primaryTag;
    std::string secondaryTag;
    bool initTried = false;

    static int cjkPriority(const std::string& lowerTag) {
        if (lowerTag.rfind("zh-hans", 0) == 0 || lowerTag == "zh-cn" || lowerTag == "zh-sg") return 1;
        if (lowerTag.rfind("zh", 0) == 0) return 2;
        if (lowerTag.rfind("ja", 0) == 0) return 3;
        if (lowerTag.rfind("ko", 0) == 0) return 4;
        return 0;
    }

    bool ensureEngine() {
        if (enEngine) return true;
        if (initTried) return false;
        initTried = true;
        try {
            Language en(L"en-US");
            if (OcrEngine::IsLanguageSupported(en)) {
                enEngine = OcrEngine::TryCreateFromLanguage(en);
            }
            auto avail = OcrEngine::AvailableRecognizerLanguages();
            if (!enEngine) {
                for (const auto& lang : avail) {
                    std::string tag = toLowerAscii(wideToUtf8(std::wstring(lang.LanguageTag().c_str())));
                    if (tag.rfind("en", 0) == 0) {
                        enEngine = OcrEngine::TryCreateFromLanguage(lang);
                        if (enEngine) break;
                    }
                }
            }
            if (!enEngine) {
                enEngine = OcrEngine::TryCreateFromUserProfileLanguages();
            }
            if (!enEngine) {
                logErr("WinRT OcrEngine creation failed: no supported language installed");
                return false;
            }

            primaryTag = wideToUtf8(std::wstring(enEngine.RecognizerLanguage().LanguageTag().c_str()));
            std::string primLow = toLowerAscii(primaryTag);
            primaryIsCjk = (cjkPriority(primLow) > 0);

            // Lazily initialize a secondary CJK recognizer (e.g. zh-Hans-CN) when installed so
            // mixed Chinese+English text (like "6.3 Astra建模...") is recognized accurately without
            // adding any overhead to clean English-only lookups.
            if (!primaryIsCjk) {
                int bestPrio = 999;
                Language bestLang{ nullptr };
                for (const auto& lang : avail) {
                    std::string tag = wideToUtf8(std::wstring(lang.LanguageTag().c_str()));
                    std::string low = toLowerAscii(tag);
                    int prio = cjkPriority(low);
                    if (prio > 0 && prio < bestPrio && low != primLow) {
                        bestPrio = prio;
                        bestLang = lang;
                        secondaryTag = tag;
                    }
                }
                if (bestLang) {
                    cjkEngine = OcrEngine::TryCreateFromLanguage(bestLang);
                    if (!cjkEngine) secondaryTag.clear();
                }
            }

            logInfo("WinRT OCR ready: primary=" + primaryTag +
                    (cjkEngine ? (", secondary=" + secondaryTag) : " (no CJK pack installed)"));
        } catch (const hresult_error& e) {
            logErr("WinRT OcrEngine init exception: " + wideToUtf8(std::wstring(e.message().c_str())));
        }
        return static_cast<bool>(enEngine);
    }

    template <typename T>
    struct ScopeClose {
        T& obj;
        bool active = true;
        ~ScopeClose() {
            if (active && obj) {
                try { obj.Close(); } catch (...) {}
            }
        }
    };

    // Fast 2x bilinear upscale of BGRA buffer (optionally inverted + contrast-boosted for dark game UI)
    static SoftwareBitmap buildSoftwareBitmap(const CapturedImage& img, int scaleFactor, bool invertContrast) {
        const int srcW = img.width;
        const int srcH = img.height;
        const int dstW = srcW * scaleFactor;
        const int dstH = srcH * scaleFactor;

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
                // Invert and apply mild contrast stretch around mid-tones
                v = 255 - v;
                v = ((v - 128) * 145) / 100 + 128;
            }
            if (v < 0) return 0;
            if (v > 255) return 255;
            return static_cast<uint8_t>(v);
        };

        if (scaleFactor == 1) {
            for (int y = 0; y < srcH; ++y) {
                const uint8_t* sRow = src + static_cast<size_t>(y) * srcW * 4;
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
            // Fast 2x bilinear upscale (scaleFactor == 2)
            for (int y = 0; y < dstH; ++y) {
                int sy0 = y >> 1;
                int sy1 = (y & 1) ? std::min(srcH - 1, sy0 + 1) : sy0;
                const uint8_t* r0 = src + static_cast<size_t>(sy0) * srcW * 4;
                const uint8_t* r1 = src + static_cast<size_t>(sy1) * srcW * 4;
                uint8_t* dRow = dstBase + static_cast<size_t>(y) * dstStride;

                for (int x = 0; x < dstW; ++x) {
                    int sx0 = x >> 1;
                    int sx1 = (x & 1) ? std::min(srcW - 1, sx0 + 1) : sx0;

                    const uint8_t* p00 = r0 + sx0 * 4;
                    const uint8_t* p10 = r0 + sx1 * 4;
                    const uint8_t* p01 = r1 + sx0 * 4;
                    const uint8_t* p11 = r1 + sx1 * 4;

                    int b = (p00[0] + p10[0] + p01[0] + p11[0] + 2) >> 2;
                    int g = (p00[1] + p10[1] + p01[1] + p11[1] + 2) >> 2;
                    int r = (p00[2] + p10[2] + p01[2] + p11[2] + 2) >> 2;

                    dRow[x * 4 + 0] = mapChannel(b);
                    dRow[x * 4 + 1] = mapChannel(g);
                    dRow[x * 4 + 2] = mapChannel(r);
                    dRow[x * 4 + 3] = 255;
                }
            }
        }

        refGuard.active = false;
        lockGuard.active = false;
        ref.Close();
        lock.Close();
        return bmp;
    }

    static std::vector<OcrLineBox> extractLines(OcrResult const& res,
                                                const CapturedImage& img,
                                                int scaleFactor) {
        std::vector<OcrLineBox> lines;
        auto winLines = res.Lines();
        lines.reserve(winLines.Size());

        const double invScale = 1.0 / static_cast<double>(scaleFactor);

        for (const auto& wl : winLines) {
            OcrLineBox lb;
            lb.text = wideToUtf8(std::wstring(wl.Text().c_str()));
            bool firstWord = true;

            for (const auto& ww : wl.Words()) {
                Rect br = ww.BoundingRect();
                OcrWordBox wb;
                wb.text = wideToUtf8(std::wstring(ww.Text().c_str()));
                wb.screenRect.left   = img.screenX + static_cast<int>(std::floor(br.X * invScale));
                wb.screenRect.top    = img.screenY + static_cast<int>(std::floor(br.Y * invScale));
                wb.screenRect.right  = img.screenX + static_cast<int>(std::ceil((br.X + br.Width) * invScale));
                wb.screenRect.bottom = img.screenY + static_cast<int>(std::ceil((br.Y + br.Height) * invScale));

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

    static bool hasGarbledLineNearCursor(const std::vector<OcrLineBox>& lines,
                                         int cursorX,
                                         int cursorY,
                                         uint32_t dpi) {
        const float scale = static_cast<float>(dpi) / 96.0f;
        const int radiusY = static_cast<int>(std::round(140.0f * scale));
        const int radiusX = static_cast<int>(std::round(360.0f * scale));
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

    OcrHit runEngineOnBitmap(OcrEngine& eng,
                             bool isCjk,
                             SoftwareBitmap const& bmp,
                             const CapturedImage& img,
                             int scaleFactor,
                             const WordExistsFn& isKnownWord,
                             std::vector<OcrLineBox>* outLines = nullptr) {
        OcrHit hit;
        try {
            OcrResult res = eng.RecognizeAsync(bmp).get();
            std::vector<OcrLineBox> lines = extractLines(res, img, scaleFactor);
            if (isCjk) {
                mergeTightSplitAsciiWords(lines, isKnownWord);
            }
            hit = extractHoveredWordAndSentence(lines, img.cursorX, img.cursorY, img.dpi, isKnownWord);
            if (outLines) *outLines = std::move(lines);
        } catch (const hresult_error& e) {
            logWarn("WinRT OCR pass exception: " + wideToUtf8(std::wstring(e.message().c_str())));
        }
        return hit;
    }

    OcrHit runPass(const CapturedImage& img, int scaleFactor, bool invertContrast,
                   const WordExistsFn& isKnownWord) {
        OcrHit hit;
        try {
            SoftwareBitmap bmp = buildSoftwareBitmap(img, scaleFactor, invertContrast);
            ScopeClose<SoftwareBitmap> bmpGuard{ bmp };

            std::vector<OcrLineBox> primaryLines;
            hit = runEngineOnBitmap(enEngine, primaryIsCjk, bmp, img, scaleFactor, isKnownWord, &primaryLines);

            if (cjkEngine) {
                bool needSecondary = !hit.found;
                if (!needSecondary) {
                    if (looksLikeGarbledOcrText(hit.sentence)) {
                        needSecondary = true;
                    } else if (isKnownWord && !isKnownWord(hit.word)) {
                        if (hit.word.size() <= 2 ||
                            hasGarbledLineNearCursor(primaryLines, img.cursorX, img.cursorY, img.dpi)) {
                            needSecondary = true;
                        }
                    }
                }
                if (needSecondary) {
                    OcrHit cjkHit = runEngineOnBitmap(cjkEngine, true, bmp, img, scaleFactor, isKnownWord);
                    hit = chooseBetterOcrHit(hit, cjkHit, isKnownWord);
                }
            }

            bmpGuard.active = false;
            bmp.Close();
        } catch (const hresult_error& e) {
            logWarn("WinRT OCR pass exception: " + wideToUtf8(std::wstring(e.message().c_str())));
        }
        return hit;
    }
    static double estimateCursorLocalLuminance(const CapturedImage& img) {
        if (!img.valid()) return 255.0;
        const int cx = img.cursorX - img.screenX;
        const int cy = img.cursorY - img.screenY;
        const int halfW = 90;
        const int halfH = 45;
        const int x0 = std::max(0, cx - halfW);
        const int y0 = std::max(0, cy - halfH);
        const int x1 = std::min(img.width, cx + halfW);
        const int y1 = std::min(img.height, cy + halfH);
        if (x1 <= x0 || y1 <= y0) return 255.0;

        uint64_t sum = 0;
        uint64_t count = 0;
        for (int y = y0; y < y1; y += 2) {
            const uint8_t* row = img.bgra.data() + static_cast<size_t>(y) * img.width * 4;
            for (int x = x0; x < x1; x += 2) {
                const uint8_t* p = row + x * 4;
                // Fast Rec.601 integer luma approximation (BGRA)
                sum += (static_cast<uint64_t>(p[2]) * 77 +
                        static_cast<uint64_t>(p[1]) * 150 +
                        static_cast<uint64_t>(p[0]) * 29) >> 8;
                ++count;
            }
        }
        return count > 0 ? static_cast<double>(sum) / static_cast<double>(count) : 255.0;
    }
};

WinrtOcrEngine::WinrtOcrEngine() : impl_(new Impl()) {}
WinrtOcrEngine::~WinrtOcrEngine() { delete impl_; }

OcrHit WinrtOcrEngine::recognizeAtCursor(const CapturedImage& img, const WordExistsFn& isKnownWord) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto t0 = std::chrono::steady_clock::now();
    OcrHit hit;
    if (!img.valid() || !impl_->ensureEngine()) {
        return hit;
    }

    // 2x upscale dramatically improves WinRT OCR accuracy on low-DPI (96-120 DPI) UI, PDF & game text;
    // HiDPI displays (>=144 DPI) already render text at 1.5x-2x physical resolution.
    const int scale = (img.dpi <= 120 && img.width <= 1920 && img.height <= 900) ? 2 : 1;
    hit = impl_->runPass(img, scale, false, isKnownWord);

    // If pass 1 missed the hovered word on a DARK surface (e.g. bright stylized text on dark game HUD),
    // automatically retry once with inverted + contrast-stretched preprocessing!
    // Skip inversion on bright light-mode backgrounds where it degrades dark-on-light text/icons.
    if (!hit.found && Impl::estimateCursorLocalLuminance(img) < 145.0) {
        OcrHit retry = impl_->runPass(img, scale, true, isKnownWord);
        if (retry.found) {
            hit = std::move(retry);
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    hit.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return hit;
}

} // namespace hoverdict
