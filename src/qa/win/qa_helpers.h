#pragma once

#include "app/hover_lookup_pipeline.h"
#include "qa/win/qa_runner.h"

#include <windows.h>
#include <cstdint>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace hoverdict {
namespace qa {

class Reporter {
public:
    void check(const std::string& name, bool ok, const std::string& detail = "");
    bool allPass() const { return allPass_; }
    std::string str() const { return rep_.str(); }

private:
    std::ostringstream rep_;
    bool allPass_ = true;
};

struct ResourceSnapshot {
    size_t privateKB = 0;
    DWORD gdiObjects = 0;
    DWORD userObjects = 0;
    DWORD handles = 0;
};

struct LiveSamples {
    CapturedImage img;
    OcrHit ocr;
    DictEntry dict;
    AiExplainResult ai;
};

struct TextWindowSpec {
    int x = 160, y = 140, w = 960, h = 220;
    int padL = 40, padT = 44, padR = 40, padB = 36;
    COLORREF bg = RGB(24, 28, 38);
    COLORREF fg = RGB(236, 240, 248);
    int fontPx = 28;
    const wchar_t* fontName = L"Segoe UI";
    const wchar_t* title = L"HoverDict QA";
    DWORD extraExStyle = 0;
};

// Reusable RAII Win32 GDI text window for live ScreenCapture + OCR + VLM QA scenes.
class TextWindow {
public:
    TextWindow() = default;
    ~TextWindow();
    TextWindow(const TextWindow&) = delete;
    TextWindow& operator=(const TextWindow&) = delete;

    bool create(HINSTANCE hInst, const TextWindowSpec& spec, const std::wstring& initialText = L"");
    void setText(const std::wstring& text, DWORD settleMs = 120);
    void destroy();

    HWND hwnd() const { return hwnd_; }
    std::pair<int, int> measureWordCenter(int lineIdx, const std::wstring& prefix, const std::wstring& word) const;
    std::pair<int, int> measureRtlWordCenter(const std::wstring& fullLine, const std::wstring& word) const;

private:
    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l);
    void paint(HDC dc) const;

    HWND hwnd_ = nullptr;
    TextWindowSpec spec_{};
    std::wstring text_;
};

void pumpMessages(DWORD ms);
bool saveHwndToPng(HWND hwnd, const std::wstring& path);
ResourceSnapshot captureProcessResources();
bool qaSectionEnabled(const QaAppContext& ctx, const char* sectionTag, bool inSmokeByDefault);
void runLiveInteractionSmokeQa(QaAppContext& ctx, Reporter& rep, const std::wstring& outDir);

// Runs HoverDict's real capture -> OCR -> hover lookup pipeline (offline dict, Vision gating,
// Smart Cloud Pipeline vs Unified AI, CJK glyph matcher, typo/word replacement, dict gap-fill,
// and Phase-2 word alignments) at screen coordinates (screenX, screenY).
HoverLookupOutcome runHoverLookupForQa(QaAppContext& ctx,
                                       int screenX, int screenY,
                                       const std::vector<std::string>& srcLangs,
                                       const std::string& targetLang,
                                       bool runAi,
                                       CapturedImage& outImg);

// Runs the exact same real hover lookup pipeline starting from a pre-captured image + OcrHit
// (for deterministic OCR-edge scenarios such as poisoned look-alikes, noisy X posts, or typos).
HoverLookupOutcome runHoverLookupOnHitForQa(QaAppContext& ctx,
                                            const CapturedImage& img,
                                            const OcrHit& hit,
                                            const std::vector<std::string>& srcLangs,
                                            const std::string& targetLang,
                                            bool runAi);

void snapshotPopup(QaAppContext& ctx,
                   uint64_t reqId,
                   const DictEntry& entry,
                   const OcrHit& hit,
                   const CapturedImage& img,
                   const AiExplainResult& ai,
                   const AppConfig& cfg,
                   const std::wstring& pngPath,
                   uint32_t bgRgb,
                   const DictEntry* overrideDict = nullptr);

// OCR, capture, multilingual, VLM, word-highlight visual & content-loss QA suite (qa_ocr_vision.cpp).
LiveSamples runOcrAndVisionQa(QaAppContext& ctx, Reporter& rep, const std::wstring& outDir, bool healthy);

// Live 60-FPS focal-point continuity & real-world Gemini WebSocket + Stage-2 streaming QA (qa_caption_live.cpp).
void runLiveCaptionStreamingAndFocusQa(QaAppContext& ctx,
                                       Reporter& rep,
                                       const std::wstring& outDir,
                                       const AppConfig& baseDarkCfg);

} // namespace qa
} // namespace hoverdict
