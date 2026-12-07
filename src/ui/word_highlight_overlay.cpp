#include "ui/word_highlight_overlay.h"
#include "ui/design_system.h"
#include "ui/popup_layout.h"
#include "common/log.h"

#include <dwmapi.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr wchar_t kWordHighlightClassName[] = L"HoverDict_WordHighlightWnd";
constexpr DWORD kWdaExcludeFromCapture = 0x00000011u;

bool isHoverDictClass(const wchar_t* cls) {
    return wcscmp(cls, L"HoverDict_PopupCardWnd") == 0 ||
           wcscmp(cls, L"HoverDict_WordHighlightWnd") == 0 ||
           wcscmp(cls, L"HoverDict_ControllerWnd") == 0;
}

bool isHoverDictWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[96]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    return isHoverDictClass(cls);
}

bool isWindowCloakedWin32(HWND hwnd) {
    if (!hwnd) return false;
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

bool queryRawWindowRect(HWND hwnd, RECT& outRc) {
    if (!hwnd) return false;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &outRc, sizeof(outRc)))) {
        return true;
    }
    return GetWindowRect(hwnd, &outRc) != FALSE;
}

bool isDesktopOrTaskbarClass(const wchar_t* cls) {
    return wcscmp(cls, L"Progman") == 0 ||
           wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0 ||
           wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
           wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0;
}

HWND findTargetRootWindowAtPoint(POINT pt) {
    HWND hHit = WindowFromPoint(pt);
    HWND hRoot = hHit ? GetAncestor(hHit, GA_ROOT) : nullptr;
    if (!hRoot) hRoot = hHit;

    if (hRoot && isHoverDictWindow(hRoot)) {
        HWND walk = GetWindow(hRoot, GW_HWNDNEXT);
        HWND found = nullptr;
        while (walk) {
            if (IsWindowVisible(walk) && !IsIconic(walk) && !isWindowCloakedWin32(walk) && !isHoverDictWindow(walk)) {
                LONG_PTR ex = GetWindowLongPtrW(walk, GWL_EXSTYLE);
                if (!((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED))) {
                    RECT wr{};
                    if (queryRawWindowRect(walk, wr) && PtInRect(&wr, pt)) {
                        found = walk;
                        break;
                    }
                }
            }
            walk = GetWindow(walk, GW_HWNDNEXT);
        }
        hRoot = found;
    }
    if (!hRoot) return nullptr;
    wchar_t cls[96]{};
    GetClassNameW(hRoot, cls, static_cast<int>(std::size(cls)));
    if (isDesktopOrTaskbarClass(cls)) return nullptr;
    return hRoot;
}

inline float easeOutQuad(float t) {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    float inv = 1.0f - t;
    return 1.0f - inv * inv;
}

PointF evalCubicBezier(PointF p0, PointF p1, PointF p2, PointF p3, float t) {
    float u = 1.0f - t;
    float tt = t * t;
    float uu = u * u;
    float uuu = uu * u;
    float ttt = tt * t;
    return {
        uuu * p0.x + 3.0f * uu * t * p1.x + 3.0f * u * tt * p2.x + ttt * p3.x,
        uuu * p0.y + 3.0f * uu * t * p1.y + 3.0f * u * tt * p2.y + ttt * p3.y
    };
}

PointF evalCubicBezierTangent(PointF p0, PointF p1, PointF p2, PointF p3, float t) {
    float u = 1.0f - t;
    return {
        3.0f * u * u * (p1.x - p0.x) + 6.0f * u * t * (p2.x - p1.x) + 3.0f * t * t * (p3.x - p2.x),
        3.0f * u * u * (p1.y - p0.y) + 6.0f * u * t * (p2.y - p1.y) + 3.0f * t * t * (p3.y - p2.y)
    };
}

ComPtr<ID2D1PathGeometry> buildOrganicBodyPath(ID2D1Factory* factory,
                                               const NaturalStrokeSpec& spec,
                                               float expandDip,
                                               float verticalBiasDip = 0.0f) {
    ComPtr<ID2D1PathGeometry> geo;
    if (!factory || FAILED(factory->CreatePathGeometry(&geo)) || !geo) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink)) || !sink) return nullptr;

    auto pt = [](float x, float y) { return D2D1::Point2F(x, y); };
    const float ex = expandDip;
    const float ey = expandDip * 0.82f;
    const float hDip = std::max(8.0f, spec.botStart.y - spec.topStart.y);
    const float wDip = std::max(8.0f, spec.topEnd.x - spec.topStart.x);

    // Smoothly rounded brush-tip corner insets so all 4 corners flow organically (zero sharp box vertices!)
    const float cX = std::min(wDip * 0.22f, std::max(3.2f, hDip * 0.22f));
    const float cY = std::min(hDip * 0.34f, std::max(2.6f, hDip * 0.26f));

    const float tlX = spec.topStart.x - ex * 0.50f;
    const float tlY = spec.topStart.y - ey + verticalBiasDip;
    const float trX = spec.topEnd.x   + ex * 0.50f;
    const float trY = spec.topEnd.y   - ey + verticalBiasDip;
    const float brX = spec.botEnd.x   + ex * 0.50f;
    const float brY = spec.botEnd.y   + ey + verticalBiasDip;
    const float blX = spec.botStart.x - ex * 0.50f;
    const float blY = spec.botStart.y + ey + verticalBiasDip;

    // Gentle chisel-rounded left & right ends with C1-like soft tangent curves
    const float endPull = std::max(1.2f, std::min(3.2f, hDip * 0.12f)) + ex * 0.55f;

    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    // Start slightly past top-left corner along top edge
    sink->BeginFigure(pt(tlX + cX, tlY), D2D1_FIGURE_BEGIN_FILLED);

    // Top organic hand-drawn edge
    sink->AddBezier(D2D1::BezierSegment(
        pt(spec.topCtrl1.x, spec.topCtrl1.y - ey + verticalBiasDip),
        pt(spec.topCtrl2.x, spec.topCtrl2.y - ey + verticalBiasDip),
        pt(trX - cX, trY)));

    // Smooth rounded chisel right end (top-right -> right belly -> bottom-right)
    sink->AddBezier(D2D1::BezierSegment(
        pt(trX + endPull * 0.45f, trY),
        pt(trX + endPull, trY + cY),
        pt((trX + brX) * 0.5f + endPull * 0.85f, (trY + brY) * 0.5f)));
    sink->AddBezier(D2D1::BezierSegment(
        pt(brX + endPull, brY - cY),
        pt(brX + endPull * 0.45f, brY),
        pt(brX - cX, brY)));

    // Bottom organic hand-drawn edge
    sink->AddBezier(D2D1::BezierSegment(
        pt(spec.botCtrl1.x, spec.botCtrl1.y + ey + verticalBiasDip),
        pt(spec.botCtrl2.x, spec.botCtrl2.y + ey + verticalBiasDip),
        pt(blX + cX, blY)));

    // Smooth rounded chisel left end (bottom-left -> left belly -> top-left)
    sink->AddBezier(D2D1::BezierSegment(
        pt(blX - endPull * 0.45f, blY),
        pt(blX - endPull, blY - cY),
        pt((tlX + blX) * 0.5f - endPull * 0.85f, (tlY + blY) * 0.5f)));
    sink->AddBezier(D2D1::BezierSegment(
        pt(tlX - endPull, tlY + cY),
        pt(tlX - endPull * 0.45f, tlY),
        pt(tlX + cX, tlY)));

    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return nullptr;
    return geo;
}

ComPtr<ID2D1PathGeometry> buildTaperedUnderlinePath(ID2D1Factory* factory,
                                                    const NaturalStrokeSpec& spec) {
    ComPtr<ID2D1PathGeometry> geo;
    if (!factory || FAILED(factory->CreatePathGeometry(&geo)) || !geo) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink)) || !sink) return nullptr;

    constexpr int kSteps = 16;
    std::vector<D2D1_POINT_2F> upper;
    std::vector<D2D1_POINT_2F> lower;
    upper.reserve(kSteps + 1);
    lower.reserve(kSteps + 1);

    const float maxHalfW = spec.underlineThicknessDip * 0.5f;
    for (int i = 0; i <= kSteps; ++i) {
        float t = static_cast<float>(i) / static_cast<float>(kSteps);
        PointF c = evalCubicBezier(spec.underlineStart, spec.underlineCtrl1,
                                   spec.underlineCtrl2, spec.underlineEnd, t);
        PointF tan = evalCubicBezierTangent(spec.underlineStart, spec.underlineCtrl1,
                                            spec.underlineCtrl2, spec.underlineEnd, t);
        float len = std::sqrt(tan.x * tan.x + tan.y * tan.y);
        float nx = 0.0f;
        float ny = 1.0f;
        if (len > 1e-4f) {
            nx = -tan.y / len;
            ny = tan.x / len;
        }
        // Taper gracefully at entry & exit like a hand-drawn brush stroke
        float sinProfile = std::sin(3.14159265f * t);
        float taper = 0.24f + 0.76f * std::pow(std::max(0.0f, sinProfile), 0.55f);
        float hw = maxHalfW * taper;
        upper.push_back(D2D1::Point2F(c.x - nx * hw, c.y - ny * hw));
        lower.push_back(D2D1::Point2F(c.x + nx * hw, c.y + ny * hw));
    }

    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(upper.front(), D2D1_FIGURE_BEGIN_FILLED);
    for (size_t i = 1; i < upper.size(); ++i) {
        sink->AddLine(upper[i]);
    }
    for (size_t i = lower.size(); i > 0; --i) {
        sink->AddLine(lower[i - 1]);
    }
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return nullptr;
    return geo;
}

struct HighlightInkPalette {
    D2D1_COLOR_F fill;
    D2D1_COLOR_F bleed;
    D2D1_COLOR_F underline;
};

HighlightInkPalette resolveHighlightInkPalette(const WordBackdropStyle& bg) {
    if (bg.isBlueTintedBackdrop) {
        // Luminous warm ivory-gold wash (stays bright & clean over cobalt/blue UI buttons — never muddy!)
        return {
            ui::rgba(255, 236, 168, 0.28f),
            ui::rgba(255, 226, 136, 0.11f),
            ui::rgba(255, 212, 78,  0.92f)
        };
    }
    if (!bg.isDarkBackdrop) {
        // Light backdrop (PDFs, articles, docs, light IDEs): airy HoverDict sky-azure marker wash
        return {
            ui::rgba(56, 178, 255, 0.23f),
            ui::rgba(56, 178, 255, 0.085f),
            ui::rgba(26, 128, 226, 0.78f)
        };
    }
    // Dark backdrop (games, dark IDEs, movies, dark apps): luminous HoverDict electric-cyan marker wash
    return {
        ui::rgba(71, 224, 255, 0.21f),
        ui::rgba(71, 224, 255, 0.080f),
        ui::rgba(71, 230, 255, 0.85f)
    };
}

// Lightweight PrintWindow patch fallback (used ONLY when both GDI BitBlt and DXGI fail,
// e.g. restricted desktop/sandbox or PrintWindow-only surfaces).
bool captureWindowPatchPrintWindow(HWND targetRootHwnd, const RectI& sampleRect, CapturedImage& outPatch) {
    if (!targetRootHwnd || !IsWindow(targetRootHwnd) || sampleRect.empty()) return false;
    RECT wr{};
    if (!GetWindowRect(targetRootHwnd, &wr)) return false;
    int ww = wr.right - wr.left;
    int wh = wr.bottom - wr.top;
    if (ww <= 0 || wh <= 0 || ww > 8192 || wh > 8192) return false;

    int cl = std::max<int>(wr.left, sampleRect.left);
    int ct = std::max<int>(wr.top, sampleRect.top);
    int cr = std::min<int>(wr.right, sampleRect.right);
    int cb = std::min<int>(wr.bottom, sampleRect.bottom);
    if (cr <= cl || cb <= ct) return false;

    HDC sdc = GetDC(nullptr);
    if (!sdc) return false;
    HDC mdc = CreateCompatibleDC(sdc);
    if (!mdc) { ReleaseDC(nullptr, sdc); return false; }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = ww;
    bmi.bmiHeader.biHeight = -wh;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ old = SelectObject(mdc, bmp);
        BOOL prOk = PrintWindow(targetRootHwnd, mdc, PW_RENDERFULLCONTENT);
        if (!prOk) prOk = PrintWindow(targetRootHwnd, mdc, 0);
        if (prOk) {
            int cw = cr - cl;
            int ch = cb - ct;
            int ox = cl - wr.left;
            int oy = ct - wr.top;
            outPatch.width = cw;
            outPatch.height = ch;
            outPatch.screenX = cl;
            outPatch.screenY = ct;
            outPatch.bgra.resize(static_cast<size_t>(cw) * ch * 4);
            const auto* src = static_cast<const uint8_t*>(bits);
            for (int y = 0; y < ch; ++y) {
                const uint8_t* sRow = src + (static_cast<size_t>(oy + y) * ww + ox) * 4;
                uint8_t* dRow = outPatch.bgra.data() + static_cast<size_t>(y) * cw * 4;
                std::memcpy(dRow, sRow, static_cast<size_t>(cw) * 4);
                for (int x = 0; x < cw; ++x) dRow[x * 4 + 3] = 255;
            }
            ok = true;
        }
        SelectObject(mdc, old);
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(nullptr, sdc);
    return ok;
}

// Lightweight reusable GDI scratch buffer used exclusively by the background content-loss thread.
// Freed whenever watching stops so idle GDI handle count stays strictly 0.
struct ScratchBitBltBuffer {
    HDC memDc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    void* bits = nullptr;
    int width = 0;
    int height = 0;

    ~ScratchBitBltBuffer() { release(); }

    void release() {
        if (memDc) {
            if (oldBmp) { SelectObject(memDc, oldBmp); oldBmp = nullptr; }
            if (bmp) { DeleteObject(bmp); bmp = nullptr; }
            DeleteDC(memDc);
            memDc = nullptr;
        }
        bits = nullptr;
        width = 0;
        height = 0;
    }

    bool ensure(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (memDc && bmp && bits && width == w && height == h) return true;
        release();

        HDC screenDc = GetDC(nullptr);
        if (!screenDc) return false;
        memDc = CreateCompatibleDC(screenDc);
        ReleaseDC(nullptr, screenDc);
        if (!memDc) return false;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        bmp = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits) {
            release();
            return false;
        }
        oldBmp = SelectObject(memDc, bmp);
        width = w;
        height = h;
        return true;
    }

    bool capturePatch(const RectI& r, bool& outAllBlack) {
        outAllBlack = false;
        int w = r.width();
        int h = r.height();
        if (!ensure(w, h)) return false;

        HDC screenDc = GetDC(nullptr);
        if (!screenDc) return false;
        BOOL ok = BitBlt(memDc, 0, 0, w, h, screenDc, r.left, r.top, SRCCOPY | CAPTUREBLT);
        if (!ok) {
            ok = BitBlt(memDc, 0, 0, w, h, screenDc, r.left, r.top, SRCCOPY);
        }
        ReleaseDC(nullptr, screenDc);
        if (!ok) return false;

        const auto* px = static_cast<const uint8_t*>(bits);
        const size_t totalBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
        bool allBlack = true;
        for (size_t i = 0; i + 3 < totalBytes; i += 4) {
            if ((px[i] | px[i + 1] | px[i + 2]) != 0) {
                allBlack = false;
                break;
            }
        }
        outAllBlack = allBlack;
        return true;
    }
};

} // namespace

WordHighlightAnchor captureWordHighlightAnchor(const CapturedImage& capInfo, const RectI& wordRect) {
    WordHighlightAnchor a;
    a.isFullscreenApp = capInfo.isFullscreenApp;
    a.initialForegroundHwnd = reinterpret_cast<HWND>(capInfo.foregroundHwnd);
    if (!a.initialForegroundHwnd) {
        a.initialForegroundHwnd = GetForegroundWindow();
    }
    a.preferDxgiWatch = (capInfo.capturedHdr || (capInfo.isFullscreenApp && capInfo.capturedViaDxgi));
    a.enableContentWatch = true;

    HWND root = reinterpret_cast<HWND>(capInfo.targetRootHwnd);
    if (!wordRect.empty()) {
        POINT center{ (wordRect.left + wordRect.right) / 2, (wordRect.top + wordRect.bottom) / 2 };
        HWND atWord = findTargetRootWindowAtPoint(center);
        if (atWord) root = atWord;
    }
    if (root && IsWindow(root)) {
        a.targetRootHwnd = root;
        a.hasInitialWindowRect = queryRawWindowRect(root, a.initialWindowRect);
    }
    return a;
}

WordHighlightOverlay::WordHighlightOverlay() = default;
WordHighlightOverlay::~WordHighlightOverlay() { destroy(); }

bool WordHighlightOverlay::create(HINSTANCE hInst, ScreenCapture* capture) {
    capture_ = capture;

    if (!d2dFactory_) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf()))) {
            logErr("WordHighlightOverlay: failed to create Direct2D factory");
            return false;
        }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kWordHighlightClassName;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kWordHighlightClassName,
        L"HoverDictWordHighlight",
        WS_POPUP,
        0, 0, 1, 1,
        nullptr, nullptr, hInst, this);
    if (!hwnd_) {
        logErr("WordHighlightOverlay: CreateWindowExW failed");
        return false;
    }

    // Exclude the highlight overlay from DWM screen capture (Win10 2004+ / Win11) so:
    //  1) Re-triggering OCR/VLM never captures our translucent tint over letters, AND
    //  2) Tier-2 content-loss checks sample the true underlying word pixels cleanly with 0 flicker!
    excludedFromCapture_ = (SetWindowDisplayAffinity(hwnd_, kWdaExcludeFromCapture) != FALSE);
    if (!excludedFromCapture_) {
        logWarn("WordHighlightOverlay: WDA_EXCLUDEFROMCAPTURE unavailable; using structural watch fallback");
    }

    watchShutdown_.store(false, std::memory_order_release);
    watchThread_ = std::thread([this]() { watchWorkerLoop(); });
    return true;
}

void WordHighlightOverlay::destroy() {
    stopAnimTimer();
    stopWatchTimer();
    stopBgWatch();

    watchShutdown_.store(true, std::memory_order_release);
    watchCv_.notify_all();
    if (watchThread_.joinable()) {
        watchThread_.join();
    }

    strokeBodyGeo_.Reset();
    strokeOuterGeo_.Reset();
    underlineRibbonGeo_.Reset();
    sweepLayer_.Reset();
    dcRT_.Reset();
    releaseRenderSurface();

    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    phase_ = AnimPhase::Hidden;
    alpha_ = 0.0f;
}

bool WordHighlightOverlay::initDeviceResources() {
    sweepLayer_.Reset();
    dcRT_.Reset();
    return ui::createUiDCRenderTarget(d2dFactory_.Get(), dcRT_);
}

void WordHighlightOverlay::releaseRenderSurface() {
    if (memDC_) {
        if (oldBmp_) { SelectObject(memDC_, oldBmp_); oldBmp_ = nullptr; }
        if (dibBmp_) { DeleteObject(dibBmp_); dibBmp_ = nullptr; }
        DeleteDC(memDC_);
        memDC_ = nullptr;
    }
    surfW_ = 0;
    surfH_ = 0;
}

bool WordHighlightOverlay::ensureRenderSurface(int widthPx, int heightPx) {
    if (widthPx <= 0 || heightPx <= 0) return false;
    if (surfW_ == widthPx && surfH_ == heightPx && memDC_ && dibBmp_) {
        return true;
    }
    releaseRenderSurface();

    HDC screenDc = GetDC(nullptr);
    memDC_ = CreateCompatibleDC(screenDc);
    ReleaseDC(nullptr, screenDc);
    if (!memDC_) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = widthPx;
    bmi.bmiHeader.biHeight = -heightPx;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    dibBmp_ = CreateDIBSection(memDC_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dibBmp_) {
        releaseRenderSurface();
        return false;
    }
    oldBmp_ = SelectObject(memDC_, dibBmp_);
    surfW_ = widthPx;
    surfH_ = heightPx;
    return true;
}

void WordHighlightOverlay::rebuildStrokeGeometries() {
    strokeBodyGeo_.Reset();
    strokeOuterGeo_.Reset();
    underlineRibbonGeo_.Reset();
    if (!d2dFactory_ || !spec_.valid) return;

    strokeBodyGeo_ = buildOrganicBodyPath(d2dFactory_.Get(), spec_, 0.0f);
    strokeOuterGeo_ = buildOrganicBodyPath(d2dFactory_.Get(), spec_, 1.75f);
    underlineRibbonGeo_ = buildTaperedUnderlinePath(d2dFactory_.Get(), spec_);
}

void WordHighlightOverlay::showWord(uint64_t requestId,
                                    const RectI& wordRect,
                                    uint32_t dpi,
                                    const RectI& monitorRect,
                                    const WordBackdropStyle& backdrop,
                                    const WordContentSignature& signature,
                                    const WordHighlightAnchor& anchor,
                                    float fadeInMs,
                                    bool armed) {
    if (!hwnd_) return;

    NaturalStrokeSpec nextSpec = buildNaturalStrokeSpec(wordRect, monitorRect, dpi);
    if (!nextSpec.valid) {
        hideImmediate();
        return;
    }

    activeReqId_ = requestId;
    uint64_t sessionId = ++watchSessionId_;
    armed_ = armed;
    contentLost_ = false;
    localFallbackMisses_ = 0;
    wordRect_ = wordRect;
    backdrop_ = backdrop;
    refSig_ = signature;
    anchor_ = anchor;
    spec_ = nextSpec;

    fadeInDurationMs_ = std::max(50.0f, std::min(2000.0f, fadeInMs));
    phase_ = AnimPhase::FadingIn;
    phaseStart_ = std::chrono::steady_clock::now();
    fadeStartAlpha_ = 0.0f;
    alpha_ = 0.04f;
    sweepProgress_ = 0.04f;

    rebuildStrokeGeometries();

    if (!dcRT_ && !initDeviceResources()) return;
    if (!ensureRenderSurface(spec_.surfaceWidthPx, spec_.surfaceHeightPx)) return;

    SetWindowPos(hwnd_, HWND_TOPMOST,
                 spec_.surfaceLeftPx, spec_.surfaceTopPx,
                 spec_.surfaceWidthPx, spec_.surfaceHeightPx,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);

    renderFrame();
    startAnimTimer();

    if (anchor_.enableContentWatch) {
        startWatchTimer();
        if (excludedFromCapture_ && signature.valid) {
            startBgWatch(sessionId, signature, anchor_);
        } else {
            stopBgWatch();
        }
    } else {
        stopWatchTimer();
        stopBgWatch();
    }
}

bool WordHighlightOverlay::promoteOrAcknowledgeArmed(uint64_t requestId) {
    if (requestId == 0 || activeReqId_ != requestId) return false;
    armed_ = true;
    // If content was already lost during the hold wait, keep it dismissed rather than resurrecting it.
    if (contentLost_ || phase_ == AnimPhase::Hidden || phase_ == AnimPhase::FadingOut) {
        return true;
    }
    if (phase_ == AnimPhase::PostDismissHold) {
        phase_ = AnimPhase::Steady;
    }
    return true;
}

void WordHighlightOverlay::cancelUnarmed(uint64_t requestId) {
    if (phase_ == AnimPhase::Hidden) return;
    if (armed_) return;
    if (requestId != 0 && activeReqId_ != requestId) return;

    ++watchSessionId_;
    stopBgWatch();
    stopWatchTimer();
    startFadeOut(100.0f);
}

void WordHighlightOverlay::onPopupDismissed(bool quickFade) {
    if (phase_ == AnimPhase::Hidden || phase_ == AnimPhase::FadingOut) return;

    if (quickFade) {
        ++watchSessionId_;
        stopBgWatch();
        stopWatchTimer();
        startFadeOut(110.0f);
        return;
    }

    // Gentle reading-reacquisition hold so the user's eye returns effortlessly to the picked word
    // right after dismissing the popup; content-loss watch stays fully active during this hold!
    phase_ = AnimPhase::PostDismissHold;
    phaseStart_ = std::chrono::steady_clock::now();
    postDismissHoldMs_ = 650.0f;
    if (alpha_ < 0.85f) {
        alpha_ = 1.0f;
        sweepProgress_ = 1.0f;
        renderFrame();
    }
    stopAnimTimer();
    startWatchTimer();
}

void WordHighlightOverlay::hideImmediate() {
    ++watchSessionId_;
    stopAnimTimer();
    stopWatchTimer();
    stopBgWatch();
    phase_ = AnimPhase::Hidden;
    armed_ = false;
    alpha_ = 0.0f;
    sweepProgress_ = 0.0f;
    if (hwnd_) {
        ShowWindow(hwnd_, SW_HIDE);
    }
}

void WordHighlightOverlay::handleDisplayOrDpiChange() {
    hideImmediate();
    strokeBodyGeo_.Reset();
    strokeOuterGeo_.Reset();
    underlineRibbonGeo_.Reset();
    sweepLayer_.Reset();
    dcRT_.Reset();
    releaseRenderSurface();
}

void WordHighlightOverlay::finishAnimationsNow() {
    if (phase_ == AnimPhase::Hidden) return;
    if (phase_ == AnimPhase::FadingIn) {
        alpha_ = 1.0f;
        sweepProgress_ = 1.0f;
        phase_ = AnimPhase::Steady;
        stopAnimTimer();
        renderFrame();
    } else if (phase_ == AnimPhase::FadingOut) {
        hideImmediate();
    }
}

bool WordHighlightOverlay::saveSnapshotPng(const std::wstring& path, uint32_t backdropRgb) const {
    if (phase_ == AnimPhase::Hidden || surfW_ <= 0 || surfH_ <= 0 || !memDC_ || !dibBmp_) return false;

    DIBSECTION ds{};
    if (!GetObjectW(dibBmp_, sizeof(ds), &ds) || !ds.dsBm.bmBits) return false;

    std::vector<uint8_t> bgra(static_cast<size_t>(surfW_) * surfH_ * 4);
    std::memcpy(bgra.data(), ds.dsBm.bmBits, bgra.size());

    const float scaleA = std::max(0.0f, std::min(1.0f, alpha_));
    const uint8_t bgR = static_cast<uint8_t>((backdropRgb >> 16) & 0xFF);
    const uint8_t bgG = static_cast<uint8_t>((backdropRgb >> 8) & 0xFF);
    const uint8_t bgB = static_cast<uint8_t>(backdropRgb & 0xFF);

    for (size_t i = 0; i < bgra.size(); i += 4) {
        float srcB = bgra[i + 0] * scaleA;
        float srcG = bgra[i + 1] * scaleA;
        float srcR = bgra[i + 2] * scaleA;
        float srcA = (bgra[i + 3] / 255.0f) * scaleA;
        float invA = 1.0f - srcA;
        bgra[i + 0] = static_cast<uint8_t>(std::min(255.0f, srcB + bgB * invA));
        bgra[i + 1] = static_cast<uint8_t>(std::min(255.0f, srcG + bgG * invA));
        bgra[i + 2] = static_cast<uint8_t>(std::min(255.0f, srcR + bgR * invA));
        bgra[i + 3] = 255;
    }

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(surfW_), static_cast<UINT>(surfH_)))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pf))) return false;
    if (FAILED(frame->WritePixels(static_cast<UINT>(surfH_), static_cast<UINT>(surfW_ * 4),
                                  static_cast<UINT>(bgra.size()), bgra.data()))) return false;
    if (FAILED(frame->Commit())) return false;
    return SUCCEEDED(enc->Commit());
}

bool WordHighlightOverlay::saveCompositeOnImagePng(const std::wstring& path, const CapturedImage& bgImg) const {
    if (phase_ == AnimPhase::Hidden || surfW_ <= 0 || surfH_ <= 0 || !memDC_ || !dibBmp_ || !bgImg.valid()) {
        return false;
    }

    DIBSECTION ds{};
    if (!GetObjectW(dibBmp_, sizeof(ds), &ds) || !ds.dsBm.bmBits) return false;

    const auto* hlSrc = static_cast<const uint8_t*>(ds.dsBm.bmBits);
    const float scaleA = std::max(0.0f, std::min(1.0f, alpha_));
    std::vector<uint8_t> out(static_cast<size_t>(surfW_) * surfH_ * 4, 0);

    for (int y = 0; y < surfH_; ++y) {
        int sy = (spec_.surfaceTopPx + y) - bgImg.screenY;
        int cy = std::max(0, std::min(bgImg.height - 1, sy));
        for (int x = 0; x < surfW_; ++x) {
            int sx = (spec_.surfaceLeftPx + x) - bgImg.screenX;
            int cx = std::max(0, std::min(bgImg.width - 1, sx));
            const size_t bgIdx = (static_cast<size_t>(cy) * bgImg.width + cx) * 4;
            const size_t hlIdx = (static_cast<size_t>(y) * surfW_ + x) * 4;

            float srcB = hlSrc[hlIdx + 0] * scaleA;
            float srcG = hlSrc[hlIdx + 1] * scaleA;
            float srcR = hlSrc[hlIdx + 2] * scaleA;
            float srcA = (hlSrc[hlIdx + 3] / 255.0f) * scaleA;
            float invA = 1.0f - srcA;

            out[hlIdx + 0] = static_cast<uint8_t>(std::min(255.0f, srcB + bgImg.bgra[bgIdx + 0] * invA));
            out[hlIdx + 1] = static_cast<uint8_t>(std::min(255.0f, srcG + bgImg.bgra[bgIdx + 1] * invA));
            out[hlIdx + 2] = static_cast<uint8_t>(std::min(255.0f, srcR + bgImg.bgra[bgIdx + 2] * invA));
            out[hlIdx + 3] = 255;
        }
    }

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(surfW_), static_cast<UINT>(surfH_)))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pf))) return false;
    if (FAILED(frame->WritePixels(static_cast<UINT>(surfH_), static_cast<UINT>(surfW_ * 4),
                                  static_cast<UINT>(out.size()), out.data()))) return false;
    if (FAILED(frame->Commit())) return false;
    return SUCCEEDED(enc->Commit());
}

void WordHighlightOverlay::startAnimTimer() {
    if (!animTimerRunning_ && hwnd_) {
        SetTimer(hwnd_, kAnimTimerId, 8, nullptr);
        animTimerRunning_ = true;
    }
}

void WordHighlightOverlay::stopAnimTimer() {
    if (animTimerRunning_ && hwnd_) {
        KillTimer(hwnd_, kAnimTimerId);
        animTimerRunning_ = false;
    }
}

void WordHighlightOverlay::startWatchTimer() {
    if (!watchTimerRunning_ && hwnd_) {
        SetTimer(hwnd_, kWatchTimerId, 75, nullptr);
        watchTimerRunning_ = true;
    }
}

void WordHighlightOverlay::stopWatchTimer() {
    if (watchTimerRunning_ && hwnd_) {
        KillTimer(hwnd_, kWatchTimerId);
        watchTimerRunning_ = false;
    }
}

void WordHighlightOverlay::startFadeOut(float durationMs) {
    if (phase_ == AnimPhase::Hidden) return;
    if (alpha_ <= 0.01f) {
        hideImmediate();
        return;
    }
    phase_ = AnimPhase::FadingOut;
    phaseStart_ = std::chrono::steady_clock::now();
    fadeStartAlpha_ = alpha_;
    fadeOutDurationMs_ = std::max(50.0f, durationMs);
    startAnimTimer();
}

void WordHighlightOverlay::onContentLost(uint64_t sessionId) {
    if (sessionId != watchSessionId_ || phase_ == AnimPhase::Hidden) return;
    contentLost_ = true;
    ++watchSessionId_;
    stopBgWatch();
    stopWatchTimer();
    startFadeOut(120.0f);
}

void WordHighlightOverlay::sampleSameProcessFallbackOnUiThread(uint64_t sessionId) {
    if (sessionId != watchSessionId_ || phase_ == AnimPhase::Hidden) return;
    if (!refSig_.valid || !anchor_.targetRootHwnd || !IsWindow(anchor_.targetRootHwnd)) return;

    CapturedImage patch;
    if (!captureWindowPatchPrintWindow(anchor_.targetRootHwnd, refSig_.sampleRect, patch) || !patch.valid()) {
        return;
    }
    WordContentSignature curSig = extractWordContentSignature(
        patch.bgra.data(), patch.width, patch.height,
        patch.screenX, patch.screenY, refSig_.sampleRect);
    if (!curSig.valid) return;

    WordContentMatchResult match = evaluateWordContentMatch(refSig_, curSig);
    if (match.verdict == ContentMatchVerdict::Intact) {
        localFallbackMisses_ = 0;
    } else if (match.verdict == ContentMatchVerdict::Uncertain) {
        ++localFallbackMisses_;
    } else {
        localFallbackMisses_ = 2;
    }
    if (localFallbackMisses_ >= 2) {
        onContentLost(sessionId);
    }
}

bool WordHighlightOverlay::checkStructuralIntact() const {
    if (!anchor_.enableContentWatch) return true;

    if (anchor_.isFullscreenApp) {
        HWND fg = GetForegroundWindow();
        if (anchor_.initialForegroundHwnd && fg && fg != anchor_.initialForegroundHwnd && !isHoverDictWindow(fg)) {
            return false;
        }
    }

    if (anchor_.targetRootHwnd != nullptr) {
        HWND root = anchor_.targetRootHwnd;
        if (!IsWindow(root) || !IsWindowVisible(root) || IsIconic(root) || isWindowCloakedWin32(root)) {
            return false;
        }
        RECT curRc{};
        if (!queryRawWindowRect(root, curRc)) return false;

        if (anchor_.hasInitialWindowRect) {
            if (std::abs(curRc.left - anchor_.initialWindowRect.left) >= 2 ||
                std::abs(curRc.top  - anchor_.initialWindowRect.top)  >= 2) {
                return false;
            }
        }

        if (wordRect_.right <= curRc.left || wordRect_.left >= curRc.right ||
            wordRect_.bottom <= curRc.top || wordRect_.top >= curRc.bottom) {
            return false;
        }

        // Z-order occlusion guard at the center of the highlighted word
        POINT center{ (wordRect_.left + wordRect_.right) / 2, (wordRect_.top + wordRect_.bottom) / 2 };
        HWND walk = GetTopWindow(nullptr);
        while (walk) {
            if (walk == root) break;
            if (IsWindowVisible(walk) && !IsIconic(walk) && !isWindowCloakedWin32(walk) && !isHoverDictWindow(walk)) {
                LONG_PTR ex = GetWindowLongPtrW(walk, GWL_EXSTYLE);
                bool clickThroughOverlay = ((ex & WS_EX_TRANSPARENT) != 0) && ((ex & WS_EX_LAYERED) != 0);
                if (!clickThroughOverlay) {
                    bool invisibleLayered = false;
                    if ((ex & WS_EX_LAYERED) != 0) {
                        BYTE bAlpha = 255;
                        DWORD dwFlags = 0;
                        if (GetLayeredWindowAttributes(walk, nullptr, &bAlpha, &dwFlags) &&
                            (dwFlags & LWA_ALPHA) != 0 && bAlpha < 20) {
                            invisibleLayered = true;
                        }
                    }
                    if (!invisibleLayered) {
                        RECT wr{};
                        if (queryRawWindowRect(walk, wr) && PtInRect(&wr, center)) {
                            return false;
                        }
                    }
                }
            }
            walk = GetWindow(walk, GW_HWNDNEXT);
        }
    }

    return true;
}

void WordHighlightOverlay::tickStructuralWatch() {
    if (phase_ == AnimPhase::Hidden) {
        stopWatchTimer();
        return;
    }

    if (anchor_.enableContentWatch && !checkStructuralIntact()) {
        onContentLost(watchSessionId_);
        return;
    }

    if (phase_ == AnimPhase::PostDismissHold) {
        auto now = std::chrono::steady_clock::now();
        float elapsedMs = std::chrono::duration<float, std::milli>(now - phaseStart_).count();
        if (elapsedMs >= postDismissHoldMs_) {
            startFadeOut(420.0f);
        }
    }
}

void WordHighlightOverlay::tickAnimation() {
    if (phase_ == AnimPhase::Hidden) {
        stopAnimTimer();
        return;
    }

    auto now = std::chrono::steady_clock::now();
    float elapsedMs = std::chrono::duration<float, std::milli>(now - phaseStart_).count();

    if (phase_ == AnimPhase::FadingIn) {
        float t = std::max(0.0f, std::min(1.0f, elapsedMs / fadeInDurationMs_));
        alpha_ = std::max(0.04f, easeOutCubic(t));
        sweepProgress_ = std::min(1.0f, easeOutQuad(std::min(1.0f, t * 1.08f)));
        renderFrame();
        if (t >= 1.0f) {
            alpha_ = 1.0f;
            sweepProgress_ = 1.0f;
            phase_ = AnimPhase::Steady;
            renderFrame();
            stopAnimTimer(); // Zero render CPU once settled!
        }
        return;
    }

    if (phase_ == AnimPhase::FadingOut) {
        float t = std::max(0.0f, std::min(1.0f, elapsedMs / fadeOutDurationMs_));
        alpha_ = fadeStartAlpha_ * (1.0f - easeOutCubic(t));
        if (t >= 1.0f || alpha_ <= 0.005f) {
            hideImmediate();
            return;
        }
        renderFrame();
        return;
    }

    stopAnimTimer();
}

void WordHighlightOverlay::renderFrame(bool isRetry) {
    if (!hwnd_ || phase_ == AnimPhase::Hidden || !spec_.valid) return;

    if (!dcRT_ || !memDC_) {
        if (!dcRT_ && !initDeviceResources()) return;
        if (!ensureRenderSurface(spec_.surfaceWidthPx, spec_.surfaceHeightPx)) return;
    }

    RECT bindRc{ 0, 0, surfW_, surfH_ };
    dcRT_->BindDC(memDC_, &bindRc);
    dcRT_->SetDpi(96.0f * spec_.dpiScale, 96.0f * spec_.dpiScale);
    ID2D1RenderTarget* rt = dcRT_.Get();

    const HighlightInkPalette ink = resolveHighlightInkPalette(backdrop_);
    const float inkL = spec_.inkLeftDip;
    const float inkR = std::max(inkL + 8.0f, spec_.inkRightDip);

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    // Left-to-right feathered marker-glide sweep mask during fade-in
    bool pushedSweep = false;
    if (phase_ == AnimPhase::FadingIn && sweepProgress_ < 0.995f) {
        const float span = inkR - inkL;
        const float feather = std::max(12.0f, std::min(36.0f, span * 0.28f));
        const float leadX = inkL + (span + feather) * sweepProgress_;
        D2D1_GRADIENT_STOP mStops[2] = {
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> mGsc;
        ComPtr<ID2D1LinearGradientBrush> maskBr;
        if (SUCCEEDED(rt->CreateGradientStopCollection(mStops, 2, &mGsc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(leadX - feather, 0.0f),
                    D2D1::Point2F(leadX, 0.0f)),
                mGsc.Get(), &maskBr))) {
            if (!sweepLayer_) {
                rt->CreateLayer(&sweepLayer_);
            }
            if (sweepLayer_) {
                rt->PushLayer(
                    D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr,
                                          D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                          D2D1::Matrix3x2F::Identity(),
                                          1.0f, maskBr.Get()),
                    sweepLayer_.Get());
                pushedSweep = true;
            }
        }
    }

    // 1) Soft feathered ink-bleed under-pass (organic paper/surface spread — zero boxy wireframe!)
    if (strokeOuterGeo_) {
        ComPtr<ID2D1SolidColorBrush> bleedBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(ink.bleed, &bleedBr))) {
            rt->FillGeometry(strokeOuterGeo_.Get(), bleedBr.Get());
        }
    }

    // 2) Main organic chisel-tip highlighter wash with natural ink pooling at touchdown & lift-off
    //    plus a seamless vertical ink-settling sheen (zero hard internal seams!)
    if (strokeBodyGeo_) {
        D2D1_GRADIENT_STOP stops[4] = {
            { 0.00f, ui::withAlpha(ink.fill, 1.24f) },
            { 0.18f, ui::withAlpha(ink.fill, 0.92f) },
            { 0.82f, ui::withAlpha(ink.fill, 0.96f) },
            { 1.00f, ui::withAlpha(ink.fill, 1.18f) }
        };
        ComPtr<ID2D1GradientStopCollection> gsc;
        ComPtr<ID2D1LinearGradientBrush> fillBr;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 4, &gsc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(inkL, 0.0f), D2D1::Point2F(inkR, 0.0f)),
                gsc.Get(), &fillBr))) {
            rt->FillGeometry(strokeBodyGeo_.Get(), fillBr.Get());
        }

        // Subtle top-to-bottom natural ink density gradient clipped seamlessly to the exact same stroke body
        D2D1_GRADIENT_STOP vStops[3] = {
            { 0.00f, ui::withAlpha(ink.fill, 0.00f) },
            { 0.62f, ui::withAlpha(ink.fill, 0.24f) },
            { 1.00f, ui::withAlpha(ink.fill, 0.36f) }
        };
        ComPtr<ID2D1GradientStopCollection> vgsc;
        ComPtr<ID2D1LinearGradientBrush> vBr;
        if (SUCCEEDED(rt->CreateGradientStopCollection(vStops, 3, &vgsc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(0.0f, spec_.topStart.y),
                    D2D1::Point2F(0.0f, spec_.botStart.y)),
                vgsc.Get(), &vBr))) {
            rt->FillGeometry(strokeBodyGeo_.Get(), vBr.Get());
        }
    }

    // 3) Tapered hand-drawn accent underline stroke hugging beneath the word baseline
    if (underlineRibbonGeo_) {
        D2D1_GRADIENT_STOP uStops[3] = {
            { 0.00f, ui::withAlpha(ink.underline, 0.82f) },
            { 0.45f, ui::withAlpha(ink.underline, 1.00f) },
            { 1.00f, ui::withAlpha(ink.underline, 0.72f) }
        };
        ComPtr<ID2D1GradientStopCollection> uGsc;
        ComPtr<ID2D1LinearGradientBrush> ulBr;
        if (SUCCEEDED(rt->CreateGradientStopCollection(uStops, 3, &uGsc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(spec_.underlineStart.x, 0.0f),
                    D2D1::Point2F(spec_.underlineEnd.x, 0.0f)),
                uGsc.Get(), &ulBr))) {
            rt->FillGeometry(underlineRibbonGeo_.Get(), ulBr.Get());
        }
    }

    if (pushedSweep) {
        rt->PopLayer();
    }

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        releaseRenderSurface();
        if (!isRetry && initDeviceResources() &&
            ensureRenderSurface(spec_.surfaceWidthPx, spec_.surfaceHeightPx)) {
            renderFrame(true);
        }
        return;
    }

    POINT ptDst{ spec_.surfaceLeftPx, spec_.surfaceTopPx };
    SIZE szWnd{ surfW_, surfH_ };
    POINT ptSrc{ 0, 0 };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = static_cast<BYTE>(std::round(255.0f * std::max(0.0f, std::min(1.0f, alpha_))));
    bf.AlphaFormat = AC_SRC_ALPHA;

    if (memDC_) {
        UpdateLayeredWindow(hwnd_, nullptr, &ptDst, &szWnd, memDC_, &ptSrc, 0, &bf, ULW_ALPHA);
    }
}

void WordHighlightOverlay::startBgWatch(uint64_t sessionId,
                                        const WordContentSignature& sig,
                                        const WordHighlightAnchor& anchor) {
    {
        std::lock_guard<std::mutex> lock(watchMu_);
        watchJob_.active = true;
        watchJob_.sessionId = sessionId;
        watchJob_.refSig = sig;
        watchJob_.targetRootHwnd = anchor.targetRootHwnd;
        watchJob_.isFullscreenApp = anchor.isFullscreenApp;
        watchJob_.preferDxgi = anchor.preferDxgiWatch;
    }
    watchCv_.notify_one();
}

void WordHighlightOverlay::stopBgWatch() {
    {
        std::lock_guard<std::mutex> lock(watchMu_);
        watchJob_.active = false;
    }
    watchCv_.notify_one();
}

void WordHighlightOverlay::watchWorkerLoop() {
    ScratchBitBltBuffer scratch;
    uint64_t lastSessionId = 0;
    int consecutiveMisses = 0;
    bool useDxgiForSession = false;

    while (true) {
        WatchJob job;
        {
            std::unique_lock<std::mutex> lock(watchMu_);
            if (!watchJob_.active) {
                scratch.release(); // Strictly 0 idle GDI handles!
                watchCv_.wait(lock, [this]() {
                    return watchShutdown_.load(std::memory_order_acquire) || watchJob_.active;
                });
                if (watchShutdown_.load(std::memory_order_acquire)) break;
            } else {
                // Sleep cleanly between checks (~95ms cadence); wakes immediately on stop/new word/shutdown
                const uint64_t prevId = lastSessionId;
                watchCv_.wait_for(lock, std::chrono::milliseconds(95), [this, prevId]() {
                    return watchShutdown_.load(std::memory_order_acquire) ||
                           !watchJob_.active ||
                           watchJob_.sessionId != prevId;
                });
                if (watchShutdown_.load(std::memory_order_acquire)) break;
                if (!watchJob_.active) continue;
            }
            job = watchJob_;
        }

        if (job.sessionId != lastSessionId) {
            lastSessionId = job.sessionId;
            consecutiveMisses = 0;
            useDxgiForSession = job.preferDxgi;
            // Small initial settle delay when a brand-new session begins so we don't duplicate
            // work within the first 70ms right after captureAroundCursor().
            std::unique_lock<std::mutex> lock(watchMu_);
            watchCv_.wait_for(lock, std::chrono::milliseconds(75), [this, job]() {
                return watchShutdown_.load(std::memory_order_acquire) ||
                       !watchJob_.active ||
                       watchJob_.sessionId != job.sessionId;
            });
            if (watchShutdown_.load(std::memory_order_acquire)) break;
            if (!watchJob_.active || watchJob_.sessionId != job.sessionId) continue;
        }

        if (!job.refSig.valid || job.refSig.sampleRect.empty()) {
            continue;
        }

        WordContentSignature curSig;
        bool haveSample = false;
        bool dxgiUnchanged = false;

        if (!useDxgiForSession) {
            bool allBlack = false;
            if (scratch.capturePatch(job.refSig.sampleRect, allBlack)) {
                if (job.isFullscreenApp && allBlack && capture_ != nullptr) {
                    // Fullscreen exclusive game where GDI BitBlt returns black -> promote to DXGI path!
                    useDxgiForSession = true;
                } else {
                    curSig = extractWordContentSignature(
                        static_cast<const uint8_t*>(scratch.bits),
                        scratch.width, scratch.height,
                        job.refSig.sampleRect.left, job.refSig.sampleRect.top,
                        job.refSig.sampleRect);
                    haveSample = curSig.valid;
                }
            }
        }

        if (useDxgiForSession && capture_ != nullptr) {
            CapturedImage dxgiPatch;
            if (capture_->tryCaptureFreshPatchDxgi(job.refSig.sampleRect, dxgiPatch, dxgiUnchanged)) {
                if (dxgiUnchanged) {
                    consecutiveMisses = 0;
                    continue;
                }
                if (dxgiPatch.valid()) {
                    curSig = extractWordContentSignature(
                        dxgiPatch.bgra.data(), dxgiPatch.width, dxgiPatch.height,
                        dxgiPatch.screenX, dxgiPatch.screenY,
                        job.refSig.sampleRect);
                    haveSample = curSig.valid;
                }
            }
        }

        if (!haveSample && job.targetRootHwnd != nullptr && IsWindow(job.targetRootHwnd)) {
            DWORD winPid = 0;
            GetWindowThreadProcessId(job.targetRootHwnd, &winPid);
            if (winPid == GetCurrentProcessId()) {
                // Same-process PrintWindow fallback: run cleanly on UI thread to guarantee 0 deadlock risk
                if (hwnd_) {
                    PostMessageW(hwnd_, WM_APP_HIGHLIGHT_SAMPLE_LOCAL,
                                 static_cast<WPARAM>(job.sessionId), 0);
                }
                continue;
            }
            // Cross-process PrintWindow fallback (only when both BitBlt & DXGI are unavailable):
            // verify target window is responsive first so a hung app can never stall watchThread_.
            DWORD_PTR pingRes = 0;
            if (SendMessageTimeoutW(job.targetRootHwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 60, &pingRes)) {
                CapturedImage pwPatch;
                if (captureWindowPatchPrintWindow(job.targetRootHwnd, job.refSig.sampleRect, pwPatch) &&
                    pwPatch.valid()) {
                    curSig = extractWordContentSignature(
                        pwPatch.bgra.data(), pwPatch.width, pwPatch.height,
                        pwPatch.screenX, pwPatch.screenY, job.refSig.sampleRect);
                    haveSample = curSig.valid;
                }
            }
        }

        if (!haveSample) {
            continue;
        }

        WordContentMatchResult match = evaluateWordContentMatch(job.refSig, curSig);
        if (match.verdict == ContentMatchVerdict::Intact) {
            consecutiveMisses = 0;
        } else if (match.verdict == ContentMatchVerdict::Uncertain) {
            ++consecutiveMisses;
        } else {
            consecutiveMisses = 2;
        }

        if (consecutiveMisses >= 2) {
            bool stillCurrent = false;
            {
                std::lock_guard<std::mutex> lock(watchMu_);
                if (watchJob_.active && watchJob_.sessionId == job.sessionId) {
                    watchJob_.active = false;
                    stillCurrent = true;
                }
            }
            if (stillCurrent && hwnd_) {
                PostMessageW(hwnd_, WM_APP_HIGHLIGHT_CONTENT_LOST,
                             static_cast<WPARAM>(job.sessionId), 0);
            }
        }
    }

    scratch.release();
}

LRESULT CALLBACK WordHighlightOverlay::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WordHighlightOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<WordHighlightOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<WordHighlightOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WordHighlightOverlay::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_NCHITTEST:
            return HTTRANSPARENT;

        case WM_TIMER:
            if (wParam == kAnimTimerId) {
                tickAnimation();
                return 0;
            }
            if (wParam == kWatchTimerId) {
                tickStructuralWatch();
                return 0;
            }
            break;

        case WM_APP_HIGHLIGHT_CONTENT_LOST:
            onContentLost(static_cast<uint64_t>(wParam));
            return 0;

        case WM_APP_HIGHLIGHT_SAMPLE_LOCAL:
            sampleSameProcessFallbackOnUiThread(static_cast<uint64_t>(wParam));
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict

