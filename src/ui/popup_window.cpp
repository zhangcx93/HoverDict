#include "ui/popup_window.h"
#include "common/log.h"
#include "common/utf8.h"

#include <wincodec.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <windowsx.h>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr wchar_t kPopupClassName[] = L"HoverDict_PopupCardWnd";
constexpr UINT_PTR kAnimTimerId = 1001;

// Strict 4px spatial rhythm constants
constexpr float kPadX = 18.0f;
constexpr float kPadTop = 16.0f;
constexpr float kPadBottom = 16.0f;

constexpr float kFontHeadword = 21.0f;
constexpr float kFontPhonetic = 12.5f;
constexpr float kFontBadge = 10.5f;
constexpr float kFontMeta = 11.0f;
constexpr float kFontDef = 13.5f;
constexpr float kFontSection = 11.5f;
constexpr float kFontSentEn = 13.5f;
constexpr float kFontSentZh = 13.5f;

constexpr float kLineDef = 21.0f;
constexpr float kLineSentEn = 20.5f;
constexpr float kLineSentZh = 21.5f;

constexpr float kPosPillH = 18.0f;
constexpr float kPosGap = 10.0f;
constexpr float kSenseRowGap = 5.0f;

float getOpticalMidOffset(IDWriteTextLayout* layout, float fontSize, float opticalFactor = 0.35f) {
    if (!layout) return fontSize * 0.55f;
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    if (SUCCEEDED(layout->GetLineMetrics(&lm, 1, &cnt)) && cnt >= 1) {
        return lm.baseline - fontSize * opticalFactor;
    }
    return fontSize * 0.55f;
}

void copyTextToClipboard(HWND owner, const std::string& utf8) {
    std::wstring w = utf8ToWide(utf8);
    if (w.empty()) return;
    if (!OpenClipboard(owner)) return;
    EmptyClipboard();
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
    if (mem) {
        void* dst = GlobalLock(mem);
        if (dst) {
            std::memcpy(dst, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

} // namespace

PopupWindow::PopupWindow() = default;
PopupWindow::~PopupWindow() { destroy(); }

bool PopupWindow::create(HINSTANCE hInst) {
    // Defer D3D11 GPU device creation lazily to first showOffline() for instant non-blocking startup!
    if (!initFactoriesAndFormats()) {
        logErr("PopupWindow: failed to initialize Direct2D/DirectWrite factories");
        return false;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kPopupClassName;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kPopupClassName,
        L"HoverDictPopup",
        WS_POPUP | WS_CLIPSIBLINGS,
        0, 0, 1, 1,
        nullptr, nullptr, hInst, this);
    return hwnd_ != nullptr;
}

void PopupWindow::destroy() {
    stopAnimTimer();
    releaseRenderSurface();
    clipLayer_.Reset();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void PopupWindow::notifyStateChanged(bool isNewShow) {
    if (onStateChanged_) {
        onStateChanged_(visible_, visible_ ? visibleCardScreenRect() : RectI{}, wordRect_, isNewShow);
    }
}

bool PopupWindow::initFactoriesAndFormats() {
    if (!d2dFactory_) {
        D2D1_FACTORY_OPTIONS opts{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                                     &opts, &d2dFactory_))) {
            return false;
        }
    }
    if (!dwrite_) {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) {
            return false;
        }
    }

    if (!textRenderParams_) {
        dwrite_->CreateCustomRenderingParams(
            1.8f, 0.45f, 0.0f,
            DWRITE_PIXEL_GEOMETRY_FLAT,
            DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
            &textRenderParams_);
    }

    if (!fmtHeadword_) {
        std::wstring displayFont = ui::pickLatinFontFamily(dwrite_.Get(), true);
        std::wstring latinFont = ui::pickLatinFontFamily(dwrite_.Get(), false);
        std::wstring cjkFont = ui::pickCjkFontFamily(dwrite_.Get());

        ui::createTextFormat(dwrite_.Get(), displayFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             kFontHeadword, false, 0.0f, fmtHeadword_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_NORMAL,
                             kFontPhonetic, false, 0.0f, fmtPhonetic_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             kFontBadge, false, 0.0f, fmtBadge_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_NORMAL,
                             kFontMeta, false, 0.0f, fmtMeta_);
        ui::createTextFormat(dwrite_.Get(), cjkFont.c_str(), L"zh-cn", DWRITE_FONT_WEIGHT_NORMAL,
                             kFontDef, true, kLineDef, fmtDef_);
        ui::createTextFormat(dwrite_.Get(), cjkFont.c_str(), L"zh-cn", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                             kFontSection, false, 0.0f, fmtSectionLabel_);
        ui::createTextFormat(dwrite_.Get(), latinFont.c_str(), L"en-us", DWRITE_FONT_WEIGHT_NORMAL,
                             kFontSentEn, true, kLineSentEn, fmtSentenceEn_);
        ui::createTextFormat(dwrite_.Get(), cjkFont.c_str(), L"zh-cn", DWRITE_FONT_WEIGHT_NORMAL,
                             kFontSentZh, true, kLineSentZh, fmtSentenceZh_);
    }
    return true;
}

bool PopupWindow::initDeviceResources() {
    clipLayer_.Reset();
    d2dCtx_.Reset();
    d2dDevice_.Reset();
    d3dDevice_.Reset();
    dcRT_.Reset();

    // Create D3D11 + Direct2D 1.1 GPU device for hardware-accelerated layered rendering
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    D3D_FEATURE_LEVEL created{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                   &d3dDevice_, &created, nullptr);
    if (SUCCEEDED(hr)) {
        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(d3dDevice_.As(&dxgiDev)) &&
            SUCCEEDED(d2dFactory_->CreateDevice(dxgiDev.Get(), &d2dDevice_)) &&
            SUCCEEDED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dCtx_))) {
            useDCRenderFallback_ = false;
        } else {
            useDCRenderFallback_ = true;
        }
    } else {
        useDCRenderFallback_ = true;
    }

    if (useDCRenderFallback_) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (FAILED(d2dFactory_->CreateDCRenderTarget(&props, &dcRT_))) {
            return false;
        }
    }
    return true;
}

void PopupWindow::releaseRenderSurface() {
    if (d2dCtx_) d2dCtx_->SetTarget(nullptr);
    d2dTargetBmp_.Reset();
    dxgiSurface_.Reset();
    surfaceTex_.Reset();

    if (memDC_) {
        if (oldBmp_) { SelectObject(memDC_, oldBmp_); oldBmp_ = nullptr; }
        if (dibBmp_) { DeleteObject(dibBmp_); dibBmp_ = nullptr; }
        DeleteDC(memDC_);
        memDC_ = nullptr;
    }
    surfW_ = 0;
    surfH_ = 0;
}

bool PopupWindow::ensureRenderSurface(int widthPx, int heightPx) {
    if (widthPx <= 0 || heightPx <= 0) return false;
    if (surfW_ == widthPx && surfH_ == heightPx &&
        ((!useDCRenderFallback_ && d2dTargetBmp_) || (useDCRenderFallback_ && memDC_))) {
        return true;
    }
    releaseRenderSurface();

    if (!useDCRenderFallback_) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(widthPx);
        td.Height = static_cast<UINT>(heightPx);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;

        if (SUCCEEDED(d3dDevice_->CreateTexture2D(&td, nullptr, &surfaceTex_)) &&
            SUCCEEDED(surfaceTex_.As(&dxgiSurface_))) {
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW | D2D1_BITMAP_OPTIONS_GDI_COMPATIBLE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f * placement_.dpiScale,
                96.0f * placement_.dpiScale);
            if (SUCCEEDED(d2dCtx_->CreateBitmapFromDxgiSurface(dxgiSurface_.Get(), &bp, &d2dTargetBmp_))) {
                surfW_ = widthPx;
                surfH_ = heightPx;
                return true;
            }
        }
        useDCRenderFallback_ = true;
        if (!dcRT_) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(d2dFactory_->CreateDCRenderTarget(&props, &dcRT_))) return false;
        }
    }

    HDC screenDc = GetDC(nullptr);
    memDC_ = CreateCompatibleDC(screenDc);
    ReleaseDC(nullptr, screenDc);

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

void PopupWindow::rebuildEmptyHintLayout() {
    layEmptyHint_.Reset();
    const float contentW = placement_.cardWidthDip - kPadX * 2.0f;
    // Leave 16 DIP on the left for the subtle status indicator dot
    std::wstring msg = aiPending_
        ? L"\x672C\x5730\x8BCD\x5178\x672A\x6536\x5F55\x8BE5\x8BCD\xFF0C\x6B63\x5728\x83B7\x53D6\x8BED\x5883\x91CA\x4E49\x2026"
        : L"\x672C\x5730\x8BCD\x5178\x672A\x6536\x5F55\x8BE5\x8BCD";
    dwrite_->CreateTextLayout(msg.c_str(), static_cast<UINT32>(msg.size()), fmtDef_.Get(),
                              std::max(120.0f, contentW - 18.0f), 80.0f, &layEmptyHint_);
    DWRITE_TEXT_METRICS em{};
    if (layEmptyHint_) layEmptyHint_->GetMetrics(&em);
    emptyHintH_ = std::max(kLineDef, em.height);
}

void PopupWindow::buildOfflineLayouts() {
    senseLayouts_.clear();
    layHeadword_.Reset();
    layLemma_.Reset();
    layPhonetic_.Reset();
    layTags_.Reset();
    layEmptyHint_.Reset();
    lemmaChipRect_ = {};
    hasOfflineContent_ = false;
    posColW_ = 0.0f;

    const float contentW = placement_.cardWidthDip - kPadX * 2.0f;
    std::wstring hw = utf8ToWide(dict_.headword.empty() ? dict_.queriedWord : dict_.headword);
    if (hw.empty()) hw = L"...";

    // Measure optional right-aligned tags / source first so headword width never collides
    float rightTagsW = 0.0f;
    std::string metaStr = dict_.tags;
    if (metaStr.empty() && !dict_.source.empty() && dict_.found) {
        metaStr = dict_.source;
    }
    if (!metaStr.empty()) {
        std::wstring tw = utf8ToWide(metaStr);
        dwrite_->CreateTextLayout(tw.c_str(), static_cast<UINT32>(tw.size()), fmtBadge_.Get(),
                                  136.0f, 20.0f, &layTags_);
        if (layTags_) {
            DWRITE_TEXT_METRICS tm{};
            layTags_->GetMetrics(&tm);
            rightTagsW = tm.width + 18.0f;
        }
    }

    float maxHwW = std::max(140.0f, contentW - std::max(36.0f, rightTagsW + 12.0f));
    dwrite_->CreateTextLayout(hw.c_str(), static_cast<UINT32>(hw.size()), fmtHeadword_.Get(),
                              maxHwW, 36.0f, &layHeadword_);
    DWRITE_TEXT_METRICS hwM{};
    if (layHeadword_) layHeadword_->GetMetrics(&hwM);

    float y = kPadTop;
    headwordRect_ = { kPadX, y, kPadX + hwM.width, y + hwM.height };
    headwordMidY_ = y + getOpticalMidOffset(layHeadword_.Get(), kFontHeadword, 0.34f);

    // Optional lemma chip ("← representation") or return chip ("↩ representations" when viewing lemma).
    // If it fits on Row 1 beside the headword without colliding with tags, place it inline;
    // otherwise wrap it cleanly onto Row 2 beside phonetic/speaker so it is NEVER silently dropped!
    constexpr float kLemmaPillH = 18.5f;
    float lemmaPillW = 0.0f;
    bool lemmaPlacedInline = false;
    {
        std::string chipWord;
        std::wstring chipPrefix;
        if (viewingLemma_) {
            chipWord = preLemmaDict_.headword.empty() ? preLemmaDict_.queriedWord : preLemmaDict_.headword;
            chipPrefix = L"\x21A9 "; // "↩ "
        } else if (!dict_.lemma.empty() && toLowerAscii(dict_.lemma) != toLowerAscii(dict_.headword)) {
            chipWord = dict_.lemma;
            chipPrefix = L"\x2190 "; // "← "
        }
        if (!chipWord.empty()) {
            std::wstring lem = chipPrefix + utf8ToWide(chipWord);
            dwrite_->CreateTextLayout(lem.c_str(), static_cast<UINT32>(lem.size()), fmtBadge_.Get(),
                                      std::max(140.0f, contentW - 24.0f), 20.0f, &layLemma_);
            if (layLemma_) {
                DWRITE_TEXT_METRICS lm{};
                layLemma_->GetMetrics(&lm);
                lemmaPillW = lm.width + 11.0f;
            }
        }
    }

    float afterHwX = headwordRect_.right + 8.0f;
    const float row1RightLimit = placement_.cardWidthDip - kPadX - rightTagsW - 6.0f;
    if (layLemma_ && afterHwX + lemmaPillW <= row1RightLimit) {
        lemmaChipRect_ = {
            afterHwX, headwordMidY_ - kLemmaPillH * 0.5f,
            afterHwX + lemmaPillW, headwordMidY_ + kLemmaPillH * 0.5f
        };
        lemmaPlacedInline = true;
        afterHwX = lemmaChipRect_.right + 8.0f;
    }

    y += std::max(25.0f, hwM.height);

    // Phonetic + speaker button + overflow lemma chip row:
    // If IPA phonetic exists, place IPA + speaker tightly beneath headword.
    // If no IPA (e.g. unknown word or inflected entry without IPA), place speaker gracefully inline with headword.
    if (!dict_.phonetic.empty()) {
        y += 3.0f;
        phoneticY_ = y;
        std::wstring ph = L"/" + utf8ToWide(dict_.phonetic) + L"/";
        dwrite_->CreateTextLayout(ph.c_str(), static_cast<UINT32>(ph.size()), fmtPhonetic_.Get(),
                                  contentW - 34.0f, 22.0f, &layPhonetic_);
        DWRITE_TEXT_METRICS pm{};
        if (layPhonetic_) layPhonetic_->GetMetrics(&pm);
        float phMidY = phoneticY_ + getOpticalMidOffset(layPhonetic_.Get(), kFontPhonetic, 0.34f);
        float speakerX = kPadX + pm.width + 7.0f;
        wordSpeakerBtn_ = { speakerX, phMidY - 11.0f, speakerX + 22.0f, phMidY + 11.0f };
        y += std::max(20.0f, pm.height);

        if (layLemma_ && !lemmaPlacedInline) {
            float lx = wordSpeakerBtn_.right + 8.0f;
            if (lx + lemmaPillW <= placement_.cardWidthDip - kPadX) {
                lemmaChipRect_ = {
                    lx, phMidY - kLemmaPillH * 0.5f,
                    lx + lemmaPillW, phMidY + kLemmaPillH * 0.5f
                };
            } else {
                y += 4.0f;
                lemmaChipRect_ = { kPadX, y, kPadX + lemmaPillW, y + kLemmaPillH };
                y += kLemmaPillH;
            }
        }
    } else {
        phoneticY_ = kPadTop;
        float inlineX = afterHwX;
        float maxInlineX = placement_.cardWidthDip - kPadX - rightTagsW - 26.0f;
        bool speakerInline = (inlineX <= maxInlineX);
        if (speakerInline) {
            wordSpeakerBtn_ = { inlineX, headwordMidY_ - 11.0f, inlineX + 22.0f, headwordMidY_ + 11.0f };
            if (layLemma_ && !lemmaPlacedInline) {
                y += 4.0f;
                lemmaChipRect_ = { kPadX, y, kPadX + lemmaPillW, y + kLemmaPillH };
                y += kLemmaPillH;
            }
        } else {
            y += 4.0f;
            wordSpeakerBtn_ = { kPadX, y, kPadX + 22.0f, y + 22.0f };
            float rowMidY = y + 11.0f;
            y += 22.0f;
            if (layLemma_ && !lemmaPlacedInline) {
                float lx = wordSpeakerBtn_.right + 8.0f;
                if (lx + lemmaPillW <= placement_.cardWidthDip - kPadX) {
                    lemmaChipRect_ = {
                        lx, rowMidY - kLemmaPillH * 0.5f,
                        lx + lemmaPillW, rowMidY + kLemmaPillH * 0.5f
                    };
                } else {
                    y += 4.0f;
                    lemmaChipRect_ = { kPadX, y, kPadX + lemmaPillW, y + kLemmaPillH };
                    y += kLemmaPillH;
                }
            }
        }
    }

    // Gap between Lexical Header and Definitions body
    y += 10.0f;

    if (!dict_.senses.empty()) {
        hasOfflineContent_ = true;
        size_t maxSenses = std::min<size_t>(dict_.senses.size(), 8);

        // Compute tight dynamic POS column width based on the widest POS badge in this entry
        float widestPos = 0.0f;
        std::vector<ComPtr<IDWriteTextLayout>> posLays(maxSenses);
        for (size_t i = 0; i < maxSenses; ++i) {
            if (!dict_.senses[i].pos.empty()) {
                std::wstring pw = utf8ToWide(dict_.senses[i].pos);
                dwrite_->CreateTextLayout(pw.c_str(), static_cast<UINT32>(pw.size()), fmtBadge_.Get(),
                                          52.0f, 20.0f, &posLays[i]);
                if (posLays[i]) {
                    DWRITE_TEXT_METRICS pm{};
                    posLays[i]->GetMetrics(&pm);
                    widestPos = std::max(widestPos, std::ceil(pm.width) + 11.0f);
                }
            }
        }
        posColW_ = (widestPos > 0.0f) ? std::max(24.0f, std::min(46.0f, widestPos)) : 0.0f;
        const float defColW = (posColW_ > 0.0f) ? (contentW - posColW_ - kPosGap) : contentW;

        for (size_t i = 0; i < maxSenses; ++i) {
            const auto& s = dict_.senses[i];
            SenseLayout sl;
            sl.pos = s.pos;
            sl.y = y;
            sl.posLayout = posLays[i];

            std::wstring dw = utf8ToWide(s.zh);
            dwrite_->CreateTextLayout(dw.c_str(), static_cast<UINT32>(dw.size()), fmtDef_.Get(),
                                      defColW, 600.0f, &sl.defLayout);
            DWRITE_TEXT_METRICS dm{};
            if (sl.defLayout) sl.defLayout->GetMetrics(&dm);
            sl.height = std::max(kLineDef, dm.height);
            y += sl.height + kSenseRowGap;
            senseLayouts_.push_back(std::move(sl));
        }
        y -= kSenseRowGap; // Remove trailing row gap for exact symmetric bottom padding
        offlineContentH_ = y + kPadBottom;
        onlineStartY_ = y + 12.0f;
    } else if (!dict_.rawFallback.empty()) {
        hasOfflineContent_ = true;
        SenseLayout sl;
        sl.y = y;
        std::wstring rw = utf8ToWide(dict_.rawFallback);
        dwrite_->CreateTextLayout(rw.c_str(), static_cast<UINT32>(rw.size()), fmtDef_.Get(),
                                  contentW, 800.0f, &sl.defLayout);
        DWRITE_TEXT_METRICS dm{};
        if (sl.defLayout) sl.defLayout->GetMetrics(&dm);
        sl.height = std::max(kLineDef, dm.height);
        y += sl.height;
        senseLayouts_.push_back(std::move(sl));
        offlineContentH_ = y + kPadBottom;
        onlineStartY_ = y + 12.0f;
    } else {
        hasOfflineContent_ = false;
        emptyHintY_ = y;
        rebuildEmptyHintLayout();
        offlineContentH_ = emptyHintY_ + emptyHintH_ + kPadBottom;
        // When slow AI arrives, it cleanly replaces the empty hint slot with symmetric 12px/12px divider spacing!
        onlineStartY_ = emptyHintY_ + 2.0f;
    }

    totalContentH_ = offlineContentH_;
}

void PopupWindow::buildOnlineLayouts() {
    layAiHeader_.Reset();
    layAiProvider_.Reset();
    layContextMeaning_.Reset();
    laySentenceEn_.Reset();
    laySentenceZh_.Reset();
    enHighlights_.clear();
    zhHighlights_.clear();
    sentenceSpeakerBtn_ = {};
    sentenceBoxH_ = 0.0f;

    if (!hasAi_ || !ai_.ok) {
        totalContentH_ = offlineContentH_;
        return;
    }

    const float contentW = placement_.cardWidthDip - kPadX * 2.0f;
    float y = onlineStartY_ + 12.0f; // Symmetrical 12px breathing room below hairline divider

    // Section title + right-aligned muted provider meta (sentence speaker lives inside the sentence box!)
    aiHeaderY_ = y;
    std::wstring hdr = L"\x8BED\x5883\x4E0E\x6574\x53E5\x7FFB\x8BD1"; // "语境与整句翻译"
    dwrite_->CreateTextLayout(hdr.c_str(), static_cast<UINT32>(hdr.size()), fmtSectionLabel_.Get(),
                              160.0f, 20.0f, &layAiHeader_);
    DWRITE_TEXT_METRICS hdrM{};
    if (layAiHeader_) layAiHeader_->GetMetrics(&hdrM);
    aiHeaderMidY_ = aiHeaderY_ + getOpticalMidOffset(layAiHeader_.Get(), kFontSection, 0.35f);

    if (!ai_.providerLabel.empty()) {
        std::wstring prov = utf8ToWide(ai_.providerLabel);
        dwrite_->CreateTextLayout(prov.c_str(), static_cast<UINT32>(prov.size()), fmtMeta_.Get(),
                                  180.0f, 20.0f, &layAiProvider_);
    }

    y += std::max(18.0f, hdrM.height) + 8.0f;

    // Contextual meaning gloss
    if (!ai_.contextMeaning.empty()) {
        contextMeaningY_ = y;
        std::wstring cm = utf8ToWide(ai_.contextMeaning);
        dwrite_->CreateTextLayout(cm.c_str(), static_cast<UINT32>(cm.size()), fmtDef_.Get(),
                                  contentW, 240.0f, &layContextMeaning_);
        DWRITE_TEXT_METRICS m{};
        if (layContextMeaning_) layContextMeaning_->GetMetrics(&m);
        y += m.height + 12.0f;
    }

    // Inset bilingual sentence card (with English sentence speaker button anchored top-right beside line 0!)
    const float boxPadX = 14.0f;
    const float boxPadY = 12.0f;
    const float innerW = contentW - boxPadX * 2.0f;
    const float textX = kPadX + boxPadX;
    sentenceBoxY_ = y;
    float innerY = y + boxPadY;
    bool hasEn = !ai_.sentence.text.empty();
    bool hasZh = !ai_.translation.text.empty();

    if (hasEn) {
        sentenceEnY_ = innerY;
        const float spkRight = placement_.cardWidthDip - kPadX - 9.0f;
        const float spkLeft = spkRight - 22.0f;
        const float enMaxW = std::max(120.0f, (spkLeft - 6.0f) - textX);

        std::wstring enW = utf8ToWide(ai_.sentence.text);
        dwrite_->CreateTextLayout(enW.c_str(), static_cast<UINT32>(enW.size()), fmtSentenceEn_.Get(),
                                  enMaxW, 600.0f, &laySentenceEn_);
        enHighlights_ = ui::buildCleanHighlightRanges16(ai_.sentence.text, ai_.sentence.highlights);
        float enH = kLineSentEn;
        if (laySentenceEn_) {
            for (const auto& r : enHighlights_) {
                laySentenceEn_->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
            }
            DWRITE_TEXT_METRICS m{};
            laySentenceEn_->GetMetrics(&m);
            enH = m.height;
        }
        float enMidY = sentenceEnY_ + getOpticalMidOffset(laySentenceEn_.Get(), kFontSentEn, 0.35f);
        sentenceSpeakerBtn_ = { spkLeft, enMidY - 11.0f, spkRight, enMidY + 11.0f };
        innerY = std::max(sentenceEnY_ + enH, sentenceSpeakerBtn_.bottom);
        if (hasZh) innerY += 10.0f; // Clear inter-language separation > inter-line spacing
    }

    if (hasZh) {
        sentenceZhY_ = innerY;
        std::wstring zhW = utf8ToWide(ai_.translation.text);
        dwrite_->CreateTextLayout(zhW.c_str(), static_cast<UINT32>(zhW.size()), fmtSentenceZh_.Get(),
                                  innerW, 600.0f, &laySentenceZh_);
        zhHighlights_ = ui::buildCleanHighlightRanges16(ai_.translation.text, ai_.translation.highlights);
        if (laySentenceZh_) {
            for (const auto& r : zhHighlights_) {
                laySentenceZh_->SetFontWeight(DWRITE_FONT_WEIGHT_SEMI_BOLD, { r.start, r.length });
            }
            DWRITE_TEXT_METRICS m{};
            laySentenceZh_->GetMetrics(&m);
            innerY += m.height;
        }
    }

    if (hasEn || hasZh) {
        sentenceBoxH_ = (innerY - sentenceBoxY_) + boxPadY;
        totalContentH_ = sentenceBoxY_ + sentenceBoxH_ + kPadBottom;
    } else {
        sentenceBoxH_ = 0.0f;
        totalContentH_ = y + kPadBottom - 4.0f;
    }
}

void PopupWindow::showOffline(uint64_t requestId,
                              const DictEntry& entry,
                              const OcrHit& ocrHit,
                              const CapturedImage& capInfo,
                              const AppConfig& cfg,
                              bool aiPending) {
    if (!hwnd_) return;

    activeRequestId_ = requestId;
    dict_ = entry;
    preLemmaDict_ = DictEntry{};
    viewingLemma_ = false;
    ocrHit_ = ocrHit;
    ai_ = AiExplainResult{};
    hasAi_ = false;
    aiPending_ = aiPending;
    replacingEmptyHint_ = false;
    aiRevealProgress_ = 1.0f;
    speaker_.reset();
    dark_ = ui::resolveDarkTheme(cfg.theme);
    wordRect_ = ocrHit.wordRect;
    if (wordRect_.empty()) {
        wordRect_ = { capInfo.cursorX - 2, capInfo.cursorY - 10, capInfo.cursorX + 2, capInfo.cursorY + 10 };
    }

    // 1) Measure offline content BEFORE showing the window so initial geometry is 100% locked
    minHeightDip_ = static_cast<float>(cfg.popupMinHeight);
    placement_.cardWidthDip = static_cast<float>(cfg.popupWidth);
    placement_.dpiScale = std::max(1.0f, static_cast<float>(capInfo.dpi) / 96.0f);
    buildOfflineLayouts();

    // 2) Compute optimal placement + fixed pre-allocated layered surface dimensions
    placement_ = computePopupPlacement(
        wordRect_,
        capInfo.monitorRect,
        capInfo.workRect,
        capInfo.isFullscreenApp,
        capInfo.dpi,
        static_cast<float>(cfg.popupWidth),
        static_cast<float>(cfg.popupMinHeight),
        static_cast<float>(cfg.popupMaxHeight),
        offlineContentH_);

    currentCardH_ = placement_.initialHeightDip;
    animStartH_ = currentCardH_;
    animTargetH_ = currentCardH_;
    animatingHeight_ = false;
    scrollY_ = 0.0f;
    targetScrollY_ = 0.0f;
    maxScrollY_ = std::max(0.0f, offlineContentH_ - currentCardH_);
    scrollCueAlpha_ = (maxScrollY_ > 1.0f) ? 1.0f : 0.0f;
    fadeAlpha_ = 0.0f;
    shimmerPhase_ = 0.0f;
    hoverWordSpeaker_ = false;
    hoverSentenceSpeaker_ = false;
    hoverHeadword_ = false;
    hoverLemma_ = false;
    copiedToastActive_ = false;
    showTime_ = std::chrono::steady_clock::now();
    lastTick_ = showTime_;

    // 3) Lazily recreate GPU device if invalidated on WM_DISPLAYCHANGE, then allocate fixed surface
    if ((!useDCRenderFallback_ && !d2dCtx_) || (useDCRenderFallback_ && !dcRT_)) {
        if (!initDeviceResources()) return;
    }
    if (!ensureRenderSurface(placement_.surfaceWidthPx, placement_.surfaceHeightPx)) {
        return;
    }

    SetWindowPos(hwnd_, HWND_TOPMOST,
                 placement_.surfaceLeftPx, placement_.surfaceTopPx,
                 placement_.surfaceWidthPx, placement_.surfaceHeightPx,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    visible_ = true;
    notifyStateChanged(true);

    renderFrame();
    startAnimTimer();
}

void PopupWindow::applyAiResult(uint64_t requestId,
                                const AiExplainResult& ai,
                                const DictEntry* correctedDict) {
    if (!visible_ || requestId != activeRequestId_) return;
    const bool wasShowingEmptyHint = (!hasOfflineContent_ && layEmptyHint_ != nullptr);

    ai_ = ai;
    hasAi_ = ai.ok;
    aiPending_ = false;

    if (!hasAi_) {
        if (!hasOfflineContent_) {
            rebuildEmptyHintLayout();
        }
        renderFrame();
        return;
    }

    bool wordReplaced = false;
    if (correctedDict != nullptr) {
        dict_ = *correctedDict;
        preLemmaDict_ = DictEntry{};
        viewingLemma_ = false;
        if (!ai.word.empty()) {
            ocrHit_.word = ai.word;
        }
        buildOfflineLayouts();
        wordReplaced = true;
        hoverHeadword_ = false;
        hoverLemma_ = false;
        hoverWordSpeaker_ = false;
        copiedToastActive_ = false;
        scrollY_ = 0.0f;
        targetScrollY_ = 0.0f;
    } else if (!ai.word.empty() && !hasOfflineContent_) {
        std::string curHw = dict_.headword.empty() ? dict_.queriedWord : dict_.headword;
        if (curHw != ai.word) {
            if (onLookup_) {
                DictEntry resolved = onLookup_(ai.word);
                if (!resolved.found) {
                    resolved.headword = ai.word;
                    resolved.queriedWord = ai.word;
                }
                dict_ = std::move(resolved);
            } else {
                dict_.headword = ai.word;
                dict_.queriedWord = ai.word;
            }
            preLemmaDict_ = DictEntry{};
            viewingLemma_ = false;
            ocrHit_.word = ai.word;
            buildOfflineLayouts();
            wordReplaced = true;
            hoverHeadword_ = false;
            hoverLemma_ = false;
            hoverWordSpeaker_ = false;
            copiedToastActive_ = false;
        }
    }

    // If offline dictionary missed the word, smoothly crossfade out the error hint
    // and replace it in-place with the AI explanation. If we previously showed a wrong
    // offline entry and the corrected word has no offline entry, drop the hint immediately
    // so it never overlaps the AI section.
    if (!hasOfflineContent_) {
        if (wasShowingEmptyHint) {
            replacingEmptyHint_ = true;
        } else {
            replacingEmptyHint_ = false;
            layEmptyHint_.Reset();
        }
    } else {
        replacingEmptyHint_ = false;
        layEmptyHint_.Reset();
    }

    aiRevealProgress_ = 0.0f;
    aiRevealStart_ = std::chrono::steady_clock::now();

    buildOnlineLayouts();

    auto decision = decideOnlineTransition(placement_, currentCardH_, totalContentH_);
    if (wordReplaced && !decision.shouldAnimateExpand) {
        float desiredH = std::min(placement_.maxExpandHeightDip, std::max(minHeightDip_, totalContentH_));
        if (std::fabs(desiredH - currentCardH_) > 0.5f) {
            decision.shouldAnimateExpand = true;
            decision.targetHeightDip = desiredH;
            decision.maxScrollDip = std::max(0.0f, totalContentH_ - desiredH);
        }
    }
    maxScrollY_ = decision.maxScrollDip;
    if (scrollY_ > maxScrollY_) scrollY_ = maxScrollY_;
    if (targetScrollY_ > maxScrollY_) targetScrollY_ = maxScrollY_;

    if (decision.shouldAnimateExpand) {
        animStartH_ = currentCardH_;
        animTargetH_ = decision.targetHeightDip;
        animatingHeight_ = true;
        heightAnimStart_ = std::chrono::steady_clock::now();
    } else {
        animatingHeight_ = false;
    }

    startAnimTimer();
    renderFrame();
}

void PopupWindow::toggleLemmaView() {
    if (!visible_) return;
    if (viewingLemma_) {
        dict_ = preLemmaDict_;
        preLemmaDict_ = DictEntry{};
        viewingLemma_ = false;
    } else {
        if (dict_.lemma.empty() || !onLookup_) return;
        DictEntry base = onLookup_(dict_.lemma);
        if (!base.found) return;
        preLemmaDict_ = dict_;
        dict_ = std::move(base);
        viewingLemma_ = true;
    }

    hoverHeadword_ = false;
    hoverLemma_ = false;
    hoverWordSpeaker_ = false;
    copiedToastActive_ = false;

    buildOfflineLayouts();
    if (hasAi_ && ai_.ok) {
        if (!hasOfflineContent_) layEmptyHint_.Reset();
        buildOnlineLayouts();
    }

    float desiredH = std::min(placement_.maxExpandHeightDip, std::max(minHeightDip_, totalContentH_));
    maxScrollY_ = std::max(0.0f, totalContentH_ - desiredH);
    if (scrollY_ > maxScrollY_) scrollY_ = maxScrollY_;
    if (targetScrollY_ > maxScrollY_) targetScrollY_ = maxScrollY_;

    if (std::fabs(desiredH - currentCardH_) > 0.5f) {
        animStartH_ = currentCardH_;
        animTargetH_ = desiredH;
        animatingHeight_ = true;
        heightAnimStart_ = std::chrono::steady_clock::now();
        startAnimTimer();
    }
    renderFrame();
}

void PopupWindow::finishAiPending(uint64_t requestId) {
    if (!visible_ || requestId != activeRequestId_) return;
    aiPending_ = false;
    if (!hasOfflineContent_ && !hasAi_) {
        rebuildEmptyHintLayout();
    }
    renderFrame();
}

void PopupWindow::setSpeaking(uint64_t gen, bool speaking) {
    if (!speaker_.onTtsState(gen, speaking)) return;
    if (visible_) {
        if (speaker_.speaking) startAnimTimer();
        renderFrame();
    }
}

void PopupWindow::speakWord() {
    if (!visible_ || !onSpeak_) return;
    std::string word = !dict_.headword.empty() ? dict_.headword
                     : (!dict_.queriedWord.empty() ? dict_.queriedWord : ocrHit_.word);
    speaker_.clickWord(word, onSpeak_);
    renderFrame();
}

void PopupWindow::toggleSentenceSpeak() {
    if (!visible_) return;
    speaker_.clickSentence(
        ai_.sentence.text,
        [this](const std::string& text) -> uint64_t {
            return onSpeak_ ? onSpeak_(text) : 0;
        },
        [this]() {
            if (onStopSpeak_) onStopSpeak_();
        });
    renderFrame();
}

void PopupWindow::hide() {
    if (!visible_) return;
    visible_ = false;
    aiPending_ = false;
    speaker_.reset();
    stopAnimTimer();
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
    notifyStateChanged();
}

void PopupWindow::handleDisplayOrDpiChange() {
    hide();
    releaseRenderSurface();
    // Defer GPU device recreation lazily until next showOffline() so WM_DISPLAYCHANGE never stalls UI!
    clipLayer_.Reset();
    d2dCtx_.Reset();
    d2dDevice_.Reset();
    if (d3dDevice_) {
        ComPtr<ID3D11DeviceContext> ctx;
        d3dDevice_->GetImmediateContext(&ctx);
        if (ctx) { ctx->ClearState(); ctx->Flush(); }
    }
    d3dDevice_.Reset();
    dcRT_.Reset();
}

RectI PopupWindow::visibleCardScreenRect() const {
    if (!visible_) return {};
    int wPx = static_cast<int>(std::round(placement_.cardWidthDip * placement_.dpiScale));
    int hPx = static_cast<int>(std::round(currentCardH_ * placement_.dpiScale));
    int topPx = placement_.placedBelow
        ? placement_.cardTopPx
        : (placement_.anchorBottomPx - hPx);
    return {
        placement_.cardLeftPx,
        topPx,
        placement_.cardLeftPx + wPx,
        topPx + hPx
    };
}

float PopupWindow::cardTopLocalDip() const {
    if (placement_.placedBelow) {
        return placement_.shadowPadDip;
    }
    return placement_.shadowPadDip + std::max(0.0f, placement_.maxExpandHeightDip - currentCardH_);
}

void PopupWindow::handleWheelDelta(int wheelDelta) {
    if (!visible_ || maxScrollY_ <= 0.5f) return;
    float step = -static_cast<float>(wheelDelta) * (46.0f / 120.0f);
    targetScrollY_ = std::max(0.0f, std::min(maxScrollY_, targetScrollY_ + step));
    startAnimTimer();
}

void PopupWindow::finishAnimationsNow() {
    fadeAlpha_ = 1.0f;
    if (animatingHeight_) {
        currentCardH_ = animTargetH_;
        animatingHeight_ = false;
        notifyStateChanged();
    }
    aiRevealProgress_ = 1.0f;
    scrollY_ = targetScrollY_;
    scrollCueAlpha_ = (maxScrollY_ > 1.0f && scrollY_ < maxScrollY_ - 4.0f) ? 1.0f : 0.0f;
    stopAnimTimer();
    renderFrame();
}

void PopupWindow::setScrollImmediate(float scrollDip) {
    targetScrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollDip));
    scrollY_ = targetScrollY_;
    scrollCueAlpha_ = (maxScrollY_ > 1.0f && scrollY_ < maxScrollY_ - 4.0f) ? 1.0f : 0.0f;
    renderFrame();
}

bool PopupWindow::saveCardSnapshotPng(const std::wstring& path, uint32_t backdropRgb) const {
    if (!visible_ || surfW_ <= 0 || surfH_ <= 0) return false;

    int cropTop = std::max(0, static_cast<int>(std::floor((cardTopLocalDip() - placement_.shadowPadDip) * placement_.dpiScale)));
    int cropH = std::min(surfH_ - cropTop,
        static_cast<int>(std::ceil((currentCardH_ + placement_.shadowPadDip * 2.0f) * placement_.dpiScale)));
    if (cropH <= 0) return false;

    std::vector<uint8_t> bgra(static_cast<size_t>(surfW_) * cropH * 4, 0);

    if (!useDCRenderFallback_ && d3dDevice_ && surfaceTex_) {
        ComPtr<ID3D11DeviceContext> ctx;
        d3dDevice_->GetImmediateContext(&ctx);
        D3D11_TEXTURE2D_DESC td{};
        surfaceTex_->GetDesc(&td);
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.MiscFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        if (FAILED(d3dDevice_->CreateTexture2D(&td, nullptr, &staging))) return false;
        ctx->CopyResource(staging.Get(), surfaceTex_.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return false;
        const auto* src = static_cast<const uint8_t*>(map.pData);
        for (int y = 0; y < cropH; ++y) {
            std::memcpy(bgra.data() + static_cast<size_t>(y) * surfW_ * 4,
                        src + static_cast<size_t>(cropTop + y) * map.RowPitch,
                        static_cast<size_t>(surfW_) * 4);
        }
        ctx->Unmap(staging.Get(), 0);
    } else if (memDC_ && dibBmp_) {
        DIBSECTION ds{};
        if (GetObjectW(dibBmp_, sizeof(ds), &ds) && ds.dsBm.bmBits) {
            const auto* src = static_cast<const uint8_t*>(ds.dsBm.bmBits);
            std::memcpy(bgra.data(), src + static_cast<size_t>(cropTop) * surfW_ * 4, bgra.size());
        }
    } else {
        return false;
    }

    uint8_t bgR = static_cast<uint8_t>((backdropRgb >> 16) & 0xFF);
    uint8_t bgG = static_cast<uint8_t>((backdropRgb >> 8) & 0xFF);
    uint8_t bgB = static_cast<uint8_t>(backdropRgb & 0xFF);
    for (size_t i = 0; i < bgra.size(); i += 4) {
        float invA = 1.0f - (bgra[i + 3] / 255.0f);
        bgra[i + 0] = static_cast<uint8_t>(std::min(255.0f, bgra[i + 0] + bgB * invA));
        bgra[i + 1] = static_cast<uint8_t>(std::min(255.0f, bgra[i + 1] + bgG * invA));
        bgra[i + 2] = static_cast<uint8_t>(std::min(255.0f, bgra[i + 2] + bgR * invA));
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
    if (FAILED(frame->SetSize(static_cast<UINT>(surfW_), static_cast<UINT>(cropH)))) return false;
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&pf))) return false;
    if (FAILED(frame->WritePixels(static_cast<UINT>(cropH), static_cast<UINT>(surfW_ * 4),
                                  static_cast<UINT>(bgra.size()), bgra.data()))) return false;
    if (FAILED(frame->Commit())) return false;
    return SUCCEEDED(enc->Commit());
}

void PopupWindow::startAnimTimer() {
    if (!animTimerRunning_ && hwnd_) {
        lastTick_ = std::chrono::steady_clock::now();
        SetTimer(hwnd_, kAnimTimerId, 8, nullptr); // ~120Hz smooth animation pacing
        animTimerRunning_ = true;
    }
}

void PopupWindow::stopAnimTimer() {
    if (animTimerRunning_ && hwnd_) {
        KillTimer(hwnd_, kAnimTimerId);
        animTimerRunning_ = false;
    }
}

void PopupWindow::tickAnimation() {
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - lastTick_).count();
    dt = std::max(0.001f, std::min(0.05f, dt));
    lastTick_ = now;

    bool keepRunning = false;

    // 1) Crisp 95ms fade-in on initial appear
    if (fadeAlpha_ < 1.0f) {
        float elapsedMs = std::chrono::duration<float, std::milli>(now - showTime_).count();
        fadeAlpha_ = std::min(1.0f, easeOutCubic(elapsedMs / 95.0f));
        if (fadeAlpha_ < 1.0f) keepRunning = true;
    }

    // 2) Smooth height expansion animation when AI result arrives
    if (animatingHeight_) {
        float elapsedMs = std::chrono::duration<float, std::milli>(now - heightAnimStart_).count();
        float t = std::min(1.0f, elapsedMs / kExpandDurationMs);
        currentCardH_ = animStartH_ + (animTargetH_ - animStartH_) * easeOutCubic(t);
        if (t >= 1.0f) {
            currentCardH_ = animTargetH_;
            animatingHeight_ = false;
        } else {
            keepRunning = true;
        }
        notifyStateChanged();
    }

    // 3) Smooth crossfade / glide reveal for arriving AI content (and replacing not-found hint)
    if (hasAi_ && aiRevealProgress_ < 1.0f) {
        float elapsedMs = std::chrono::duration<float, std::milli>(now - aiRevealStart_).count();
        aiRevealProgress_ = std::min(1.0f, elapsedMs / kAiRevealDurationMs);
        if (aiRevealProgress_ < 1.0f) keepRunning = true;
    }

    // 4) Smooth inertial wheel scrolling
    if (std::fabs(targetScrollY_ - scrollY_) > 0.25f) {
        float alpha = 1.0f - std::exp(-18.0f * dt);
        scrollY_ += (targetScrollY_ - scrollY_) * alpha;
        keepRunning = true;
    } else if (scrollY_ != targetScrollY_) {
        scrollY_ = targetScrollY_;
    }

    // 5) Gentle scroll-cue fade in when scrollable content becomes ready
    float desiredCue = (maxScrollY_ > 1.0f && scrollY_ < maxScrollY_ - 4.0f) ? 1.0f : 0.0f;
    if (std::fabs(desiredCue - scrollCueAlpha_) > 0.02f) {
        scrollCueAlpha_ += (desiredCue - scrollCueAlpha_) * std::min(1.0f, dt * 10.0f);
        keepRunning = true;
    } else {
        scrollCueAlpha_ = desiredCue;
    }

    // 6) Whisper-thin bottom shimmer while AI is fetching
    if (aiPending_) {
        shimmerPhase_ = std::fmod(shimmerPhase_ + dt * 1.35f, 1.0f);
        keepRunning = true;
    }

    // 7) Speaker wave pulse while speaking
    if (speaker_.speaking) {
        speakPulse_ = std::fmod(speakPulse_ + dt * 2.5f, 1.0f);
        keepRunning = true;
    }

    // 8) Brief "Copied" badge timeout
    if (copiedToastActive_) {
        float ms = std::chrono::duration<float, std::milli>(now - copiedToastStart_).count();
        if (ms > 900.0f) copiedToastActive_ = false;
        else keepRunning = true;
    }

    renderFrame();
    if (!keepRunning) {
        stopAnimTimer();
    }
}

void PopupWindow::renderFrame(bool isRetry) {
    if (!hwnd_ || !visible_) return;

    if ((!useDCRenderFallback_ && (!d2dCtx_ || !d2dTargetBmp_)) ||
        (useDCRenderFallback_ && (!dcRT_ || !memDC_))) {
        if ((!useDCRenderFallback_ && !d2dCtx_) || (useDCRenderFallback_ && !dcRT_)) {
            if (!initDeviceResources()) return;
        }
        if (!ensureRenderSurface(placement_.surfaceWidthPx, placement_.surfaceHeightPx)) {
            return;
        }
    }

    ID2D1RenderTarget* rt = nullptr;
    if (!useDCRenderFallback_) {
        d2dCtx_->SetTarget(d2dTargetBmp_.Get());
        d2dCtx_->SetDpi(96.0f * placement_.dpiScale, 96.0f * placement_.dpiScale);
        rt = d2dCtx_.Get();
    } else {
        RECT bindRc{ 0, 0, surfW_, surfH_ };
        dcRT_->BindDC(memDC_, &bindRc);
        dcRT_->SetDpi(96.0f * placement_.dpiScale, 96.0f * placement_.dpiScale);
        rt = dcRT_.Get();
    }

    const ui::UiPalette pal = ui::getPalette(dark_);
    const float pad = placement_.shadowPadDip;
    const float cardTop = cardTopLocalDip();
    const float cardW = placement_.cardWidthDip;
    const float cardH = currentCardH_;

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (textRenderParams_) {
        rt->SetTextRenderingParams(textRenderParams_.Get());
    }
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    // Soft layered ambient drop shadow
    {
        ComPtr<ID2D1SolidColorBrush> shBr;
        static constexpr float kLayers[4][3] = {
            { 9.0f, 5.0f, 0.15f },
            { 5.5f, 3.0f, 0.23f },
            { 2.5f, 1.5f, 0.34f },
            { 1.0f, 0.5f, 0.44f }
        };
        for (const auto& l : kLayers) {
            rt->CreateSolidColorBrush(ui::withAlpha(pal.shadowColor, l[2]), &shBr);
            D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(
                D2D1::RectF(pad - l[0], cardTop - l[0] * 0.45f + l[1],
                            pad + cardW + l[0], cardTop + cardH + l[0] + l[1]),
                ui::kRadiusCard + l[0] * 0.55f, ui::kRadiusCard + l[0] * 0.55f);
            rt->FillRoundedRectangle(sr, shBr.Get());
        }
    }

    // Main rounded card background
    D2D1_ROUNDED_RECT cardRR = D2D1::RoundedRect(
        D2D1::RectF(pad, cardTop, pad + cardW, cardTop + cardH), ui::kRadiusCard, ui::kRadiusCard);

    ComPtr<ID2D1SolidColorBrush> bgBr, borderBr, textPrimaryBr, textSecBr, textMutedBr, accentBr, accentTextBr;
    rt->CreateSolidColorBrush(pal.popupBg, &bgBr);
    rt->CreateSolidColorBrush(pal.popupBorder, &borderBr);
    rt->CreateSolidColorBrush(pal.textPrimary, &textPrimaryBr);
    rt->CreateSolidColorBrush(pal.textSecondary, &textSecBr);
    rt->CreateSolidColorBrush(pal.textMuted, &textMutedBr);
    rt->CreateSolidColorBrush(pal.accent, &accentBr);
    rt->CreateSolidColorBrush(pal.accentText, &accentTextBr);

    rt->FillRoundedRectangle(cardRR, bgBr.Get());

    // Clip inner content strictly to rounded card corners (reusing GPU clipLayer_ across 120Hz frames!)
    ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
    d2dFactory_->CreateRoundedRectangleGeometry(cardRR, &clipGeo);
    if (!clipLayer_) {
        rt->CreateLayer(&clipLayer_);
    }
    rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), clipLayer_.Get());

    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop - scrollY_));

    // ---- 1) LEXICAL HEADER (100% invariant vertical anchor!) ----
    if (layHeadword_) {
        rt->DrawTextLayout(D2D1::Point2F(kPadX, kPadTop), layHeadword_.Get(),
                           hoverHeadword_ ? accentBr.Get() : textPrimaryBr.Get());
    }

    // Optional lemma chip (clickable: switches to lemma entry / returns to inflected word)
    if (layLemma_ && !lemmaChipRect_.empty()) {
        ComPtr<ID2D1SolidColorBrush> lbg, lbd, lfg;
        D2D1_COLOR_F bgCol = hoverLemma_
            ? ui::withAlpha(pal.lemmaText, dark_ ? 0.22f : 0.16f)
            : pal.lemmaBg;
        D2D1_COLOR_F bdCol = hoverLemma_
            ? ui::withAlpha(pal.lemmaText, dark_ ? 0.55f : 0.45f)
            : pal.lemmaBorder;
        rt->CreateSolidColorBrush(bgCol, &lbg);
        rt->CreateSolidColorBrush(bdCol, &lbd);
        rt->CreateSolidColorBrush(pal.lemmaText, &lfg);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(lemmaChipRect_.left, lemmaChipRect_.top, lemmaChipRect_.right, lemmaChipRect_.bottom),
            ui::kRadiusPill, ui::kRadiusPill);
        rt->FillRoundedRectangle(rr, lbg.Get());
        rt->DrawRoundedRectangle(rr, lbd.Get(), 0.75f);
        float midY = (lemmaChipRect_.top + lemmaChipRect_.bottom) * 0.5f;
        float ty = midY - getOpticalMidOffset(layLemma_.Get(), kFontBadge, 0.33f);
        rt->DrawTextLayout(D2D1::Point2F(lemmaChipRect_.left + 5.5f, ty), layLemma_.Get(), lfg.Get());
    }

    // Right-aligned tags micro-pill / "Copied" toast (optically centered with headword)
    if (copiedToastActive_) {
        std::wstring cp = L"Copied";
        ComPtr<IDWriteTextLayout> cpLay;
        dwrite_->CreateTextLayout(cp.c_str(), static_cast<UINT32>(cp.size()), fmtBadge_.Get(), 80.0f, 20.0f, &cpLay);
        if (cpLay) {
            DWRITE_TEXT_METRICS cm{};
            cpLay->GetMetrics(&cm);
            float pillH = 19.0f;
            float pillW = cm.width + 12.0f;
            float tx = cardW - kPadX - pillW;
            float py = headwordMidY_ - pillH * 0.5f;
            ComPtr<ID2D1SolidColorBrush> abg, abd;
            rt->CreateSolidColorBrush(pal.accentSoft, &abg);
            rt->CreateSolidColorBrush(pal.accentBorder, &abd);
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(tx, py, tx + pillW, py + pillH), ui::kRadiusPill, ui::kRadiusPill);
            rt->FillRoundedRectangle(rr, abg.Get());
            rt->DrawRoundedRectangle(rr, abd.Get(), 0.75f);
            float textY = headwordMidY_ - getOpticalMidOffset(cpLay.Get(), kFontBadge, 0.35f);
            rt->DrawTextLayout(D2D1::Point2F(tx + 6.0f, textY), cpLay.Get(), accentTextBr.Get());
        }
    } else if (layTags_) {
        DWRITE_TEXT_METRICS tm{};
        layTags_->GetMetrics(&tm);
        float pillH = 19.0f;
        float pillW = tm.width + 12.0f;
        float tx = cardW - kPadX - pillW;
        float py = headwordMidY_ - pillH * 0.5f;
        ComPtr<ID2D1SolidColorBrush> tbg, tbd;
        rt->CreateSolidColorBrush(pal.tagBg, &tbg);
        rt->CreateSolidColorBrush(pal.tagBorder, &tbd);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(tx, py, tx + pillW, py + pillH), ui::kRadiusPill, ui::kRadiusPill);
        rt->FillRoundedRectangle(rr, tbg.Get());
        rt->DrawRoundedRectangle(rr, tbd.Get(), 0.75f);
        float textY = headwordMidY_ - getOpticalMidOffset(layTags_.Get(), kFontBadge, 0.35f);
        rt->DrawTextLayout(D2D1::Point2F(tx + 6.0f, textY), layTags_.Get(), textMutedBr.Get());
    }

    // Phonetic + Speaker button
    if (layPhonetic_) {
        rt->DrawTextLayout(D2D1::Point2F(kPadX, phoneticY_), layPhonetic_.Get(), textMutedBr.Get());
    }
    const bool wordPulsing = speaker_.isWordPulsing();
    ui::drawSpeakerGlyph(d2dFactory_.Get(), rt, wordSpeakerBtn_, hoverWordSpeaker_,
                         wordPulsing, speakPulse_, pal);

    // ---- 2) OFFLINE DEFINITIONS OR NOT-FOUND STATUS HINT ----
    if (hasOfflineContent_) {
        const float defRailX = (posColW_ > 0.0f) ? (kPadX + posColW_ + kPosGap) : kPadX;
        for (const auto& sl : senseLayouts_) {
            if (!sl.pos.empty() && sl.posLayout) {
                DWRITE_TEXT_METRICS pm{};
                sl.posLayout->GetMetrics(&pm);
                float pillW = std::min(posColW_, std::max(24.0f, std::ceil(pm.width) + 11.0f));
                ui::drawAlignedPosBadge(
                    rt, sl.pos, sl.posLayout.Get(), kFontBadge,
                    sl.defLayout.Get(), kFontDef,
                    kPadX, sl.y, pillW, kPosPillH, dark_, 1.0f);
            }
            if (sl.defLayout) {
                rt->DrawTextLayout(D2D1::Point2F(defRailX, sl.y), sl.defLayout.Get(), textPrimaryBr.Get());
            }
        }
    } else if (layEmptyHint_ && (!hasAi_ || !ai_.ok || replacingEmptyHint_)) {
        // Compute smooth fade-out alpha when AI translation smoothly replaces the not-found hint!
        float hintAlpha = 1.0f;
        float hintSlideY = 0.0f;
        if (hasAi_ && ai_.ok && replacingEmptyHint_) {
            hintAlpha = std::max(0.0f, 1.0f - aiRevealProgress_ * 2.4f);
            hintSlideY = -4.0f * std::min(1.0f, aiRevealProgress_ * 2.0f);
        }
        if (hintAlpha > 0.01f) {
            float hy = emptyHintY_ + hintSlideY;
            float dotCy = hy + getOpticalMidOffset(layEmptyHint_.Get(), kFontDef, 0.35f);
            float dotPulse = aiPending_ ? (0.45f + 0.55f * (0.5f + 0.5f * std::sin(shimmerPhase_ * 6.28318f))) : 0.7f;
            D2D1_COLOR_F dotCol = aiPending_
                ? ui::withAlpha(pal.accent, hintAlpha * dotPulse)
                : ui::withAlpha(pal.textMuted, hintAlpha * 0.65f);
            ComPtr<ID2D1SolidColorBrush> dotBr, hintBr;
            rt->CreateSolidColorBrush(dotCol, &dotBr);
            rt->CreateSolidColorBrush(ui::withAlpha(pal.textMuted, hintAlpha), &hintBr);

            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kPadX + 4.0f, dotCy), 3.0f, 3.0f), dotBr.Get());
            rt->DrawTextLayout(D2D1::Point2F(kPadX + 14.0f, hy), layEmptyHint_.Get(), hintBr.Get());
        }
    }

    // ---- 3) AI CONTEXTUAL EXPLANATION & HIGHLIGHTED SENTENCE SECTION ----
    if (hasAi_ && ai_.ok) {
        // Smooth crossfade + subtle rise transition (especially sleek when replacing the empty hint!)
        float eased = easeOutCubic(aiRevealProgress_);
        float aiAlpha = replacingEmptyHint_
            ? easeOutCubic(std::max(0.0f, std::min(1.0f, (aiRevealProgress_ - 0.14f) / 0.86f)))
            : eased;
        float aiSlideY = replacingEmptyHint_
            ? (6.0f * (1.0f - eased))
            : (3.0f * (1.0f - eased));

        if (aiAlpha > 0.01f) {
            rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop - scrollY_ + aiSlideY));

            ComPtr<ID2D1SolidColorBrush> divBr, aiPrimaryBr, aiSecBr, aiMutedBr, aiAccentTxtBr;
            rt->CreateSolidColorBrush(ui::withAlpha(pal.divider, aiAlpha), &divBr);
            rt->CreateSolidColorBrush(ui::withAlpha(pal.textPrimary, aiAlpha), &aiPrimaryBr);
            rt->CreateSolidColorBrush(ui::withAlpha(pal.textSecondary, aiAlpha), &aiSecBr);
            rt->CreateSolidColorBrush(ui::withAlpha(pal.textMuted, aiAlpha), &aiMutedBr);
            rt->CreateSolidColorBrush(ui::withAlpha(pal.accentText, aiAlpha), &aiAccentTxtBr);

            // Subtle 1px hairline divider
            rt->DrawLine(D2D1::Point2F(kPadX, onlineStartY_),
                         D2D1::Point2F(cardW - kPadX, onlineStartY_), divBr.Get(), 1.0f);

            if (layAiHeader_) {
                rt->DrawTextLayout(D2D1::Point2F(kPadX, aiHeaderY_), layAiHeader_.Get(), aiAccentTxtBr.Get());
            }
            if (layAiProvider_) {
                DWRITE_TEXT_METRICS pm{};
                layAiProvider_->GetMetrics(&pm);
                float rightAnchor = cardW - kPadX;
                float provY = aiHeaderMidY_ - getOpticalMidOffset(layAiProvider_.Get(), kFontMeta, 0.35f);
                rt->DrawTextLayout(D2D1::Point2F(rightAnchor - pm.width, provY),
                                   layAiProvider_.Get(), aiMutedBr.Get());
            }

            if (layContextMeaning_) {
                rt->DrawTextLayout(D2D1::Point2F(kPadX, contextMeaningY_),
                                   layContextMeaning_.Get(), aiPrimaryBr.Get());
            }

            // Inset rounded sentence block
            if (sentenceBoxH_ > 4.0f) {
                ComPtr<ID2D1SolidColorBrush> ibg, ibd, hlTextBr;
                rt->CreateSolidColorBrush(ui::withAlpha(pal.insetBg, aiAlpha), &ibg);
                rt->CreateSolidColorBrush(ui::withAlpha(pal.insetBorder, aiAlpha), &ibd);
                rt->CreateSolidColorBrush(ui::withAlpha(pal.hlText, aiAlpha), &hlTextBr);

                D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(
                    D2D1::RectF(kPadX, sentenceBoxY_, cardW - kPadX, sentenceBoxY_ + sentenceBoxH_),
                    ui::kRadiusInset, ui::kRadiusInset);
                rt->FillRoundedRectangle(srr, ibg.Get());
                rt->DrawRoundedRectangle(srr, ibd.Get(), 1.0f);

                const float textX = kPadX + 14.0f;

                // Source English sentence with space-free editorial highlight + right-aligned speaker button
                if (laySentenceEn_) {
                    ui::drawEditorialHighlights(rt, laySentenceEn_.Get(), textX, sentenceEnY_,
                                                enHighlights_, pal, kFontSentEn, false, aiAlpha);
                    for (const auto& r : enHighlights_) {
                        laySentenceEn_->SetDrawingEffect(hlTextBr.Get(), { r.start, r.length });
                    }
                    rt->DrawTextLayout(D2D1::Point2F(textX, sentenceEnY_), laySentenceEn_.Get(), aiSecBr.Get());
                    if (!enHighlights_.empty()) {
                        laySentenceEn_->SetDrawingEffect(nullptr, { 0, 0xFFFFFFFFu });
                    }
                }
                if (!sentenceSpeakerBtn_.empty() && aiAlpha > 0.15f) {
                    ui::UiPalette fadedPal = pal;
                    fadedPal.textMuted = ui::withAlpha(pal.textMuted, aiAlpha);
                    fadedPal.accent = ui::withAlpha(pal.accent, aiAlpha);
                    fadedPal.controlHover = ui::withAlpha(pal.controlHover, aiAlpha);
                    const bool sentPulsing = speaker_.isSentencePulsing();
                    ui::drawSpeakerGlyph(d2dFactory_.Get(), rt, sentenceSpeakerBtn_,
                                         hoverSentenceSpeaker_, sentPulsing, speakPulse_, fadedPal);
                }

                // Translated Chinese sentence with matching editorial highlight
                if (laySentenceZh_) {
                    ui::drawEditorialHighlights(rt, laySentenceZh_.Get(), textX, sentenceZhY_,
                                                zhHighlights_, pal, kFontSentZh, true, aiAlpha);
                    for (const auto& r : zhHighlights_) {
                        laySentenceZh_->SetDrawingEffect(hlTextBr.Get(), { r.start, r.length });
                    }
                    rt->DrawTextLayout(D2D1::Point2F(textX, sentenceZhY_), laySentenceZh_.Get(), aiPrimaryBr.Get());
                    if (!zhHighlights_.empty()) {
                        laySentenceZh_->SetDrawingEffect(nullptr, { 0, 0xFFFFFFFFu });
                    }
                }
            }
        }
    }

    // Reset transform to viewport-relative coordinates for overlays (fade cues, scrollbar, shimmer)
    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop));

    // Soft top-edge fade mask when scrolled down
    if (scrollY_ > 2.0f) {
        const float topFadeH = 18.0f;
        float topAlpha = std::min(1.0f, scrollY_ / 18.0f);
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, D2D1::ColorF(pal.popupBg.r, pal.popupBg.g, pal.popupBg.b, 0.94f * topAlpha) },
            { 1.0f, D2D1::ColorF(pal.popupBg.r, pal.popupBg.g, pal.popupBg.b, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> gsc;
        ComPtr<ID2D1LinearGradientBrush> grad;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &gsc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, topFadeH)),
                gsc.Get(), &grad))) {
            rt->FillRectangle(D2D1::RectF(0, 0, cardW, topFadeH), grad.Get());
        }
    }

    // Subtle bottom fade cue when more scrollable content exists below the fold
    if (scrollCueAlpha_ > 0.01f && maxScrollY_ > 1.0f) {
        const float fadeH = 26.0f;
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, D2D1::ColorF(pal.popupBg.r, pal.popupBg.g, pal.popupBg.b, 0.0f) },
            { 1.0f, D2D1::ColorF(pal.popupBg.r, pal.popupBg.g, pal.popupBg.b, 0.92f * scrollCueAlpha_) }
        };
        ComPtr<ID2D1GradientStopCollection> gsc;
        ComPtr<ID2D1LinearGradientBrush> grad;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 2, &gsc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, cardH - fadeH), D2D1::Point2F(0, cardH)),
                gsc.Get(), &grad))) {
            rt->FillRectangle(D2D1::RectF(0, cardH - fadeH, cardW, cardH), grad.Get());
        }

        ComPtr<ID2D1SolidColorBrush> chevBr;
        rt->CreateSolidColorBrush(ui::withAlpha(pal.textMuted, 0.7f * scrollCueAlpha_), &chevBr);
        float cx = cardW * 0.5f;
        float cy = cardH - 7.5f;
        rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 2.0f), D2D1::Point2F(cx, cy + 2.0f), chevBr.Get(), 1.4f);
        rt->DrawLine(D2D1::Point2F(cx, cy + 2.0f), D2D1::Point2F(cx + 4.5f, cy - 2.0f), chevBr.Get(), 1.4f);
    }

    // Minimal floating pill scrollbar when scrollable
    if (maxScrollY_ > 1.0f && totalContentH_ > cardH) {
        const float trackTop = 10.0f;
        const float trackH = std::max(24.0f, cardH - 20.0f);
        float thumbH = std::max(24.0f, trackH * (cardH / totalContentH_));
        float ratio = scrollY_ / maxScrollY_;
        float thumbY = trackTop + ratio * (trackH - thumbH);

        ComPtr<ID2D1SolidColorBrush> sbBr;
        rt->CreateSolidColorBrush(pal.scrollThumb, &sbBr);
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cardW - 6.5f, thumbY, cardW - 3.0f, thumbY + thumbH), 1.8f, 1.8f),
            sbBr.Get());
    }

    // Whisper-thin 2px bottom shimmer while AI/online result is loading (0px layout impact!)
    if (aiPending_) {
        float barW = cardW * 0.34f;
        float x0 = -barW + shimmerPhase_ * (cardW + barW);
        D2D1_GRADIENT_STOP stops[3] = {
            { 0.0f, D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.0f) },
            { 0.5f, D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.85f) },
            { 1.0f, D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> gsc;
        ComPtr<ID2D1LinearGradientBrush> grad;
        if (SUCCEEDED(rt->CreateGradientStopCollection(stops, 3, &gsc)) &&
            SUCCEEDED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(x0, 0), D2D1::Point2F(x0 + barW, 0)),
                gsc.Get(), &grad))) {
            rt->FillRectangle(D2D1::RectF(x0, cardH - 2.2f, x0 + barW, cardH), grad.Get());
        }
    }

    rt->PopLayer();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());

    // Crisp outer hairline border + subtle top specular highlight
    rt->DrawRoundedRectangle(cardRR, borderBr.Get(), 1.0f);
    {
        ComPtr<ID2D1SolidColorBrush> topBr;
        rt->CreateSolidColorBrush(pal.topSpecular, &topBr);
        rt->DrawLine(D2D1::Point2F(pad + ui::kRadiusCard, cardTop + 0.5f),
                     D2D1::Point2F(pad + cardW - ui::kRadiusCard, cardTop + 0.5f), topBr.Get(), 0.8f);
    }

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        logWarn("PopupWindow: D2DERR_RECREATE_TARGET — recreating GPU device and surface");
        releaseRenderSurface();
        if (!isRetry && initDeviceResources() &&
            ensureRenderSurface(placement_.surfaceWidthPx, placement_.surfaceHeightPx)) {
            renderFrame(true);
        }
        return;
    }

    // Atomic per-pixel-alpha DWM commit via UpdateLayeredWindow
    POINT ptDst{ placement_.surfaceLeftPx, placement_.surfaceTopPx };
    SIZE szWnd{ surfW_, surfH_ };
    POINT ptSrc{ 0, 0 };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = static_cast<BYTE>(std::round(255.0f * std::max(0.05f, fadeAlpha_)));
    bf.AlphaFormat = AC_SRC_ALPHA;

    if (!useDCRenderFallback_ && dxgiSurface_) {
        HDC surfaceDc = nullptr;
        if (SUCCEEDED(dxgiSurface_->GetDC(FALSE, &surfaceDc))) {
            UpdateLayeredWindow(hwnd_, nullptr, &ptDst, &szWnd, surfaceDc, &ptSrc, 0, &bf, ULW_ALPHA);
            dxgiSurface_->ReleaseDC(nullptr);
        } else if (!isRetry) {
            logWarn("PopupWindow: IDXGISurface1::GetDC failed — recreating GPU device and surface");
            releaseRenderSurface();
            if (initDeviceResources() &&
                ensureRenderSurface(placement_.surfaceWidthPx, placement_.surfaceHeightPx)) {
                renderFrame(true);
            }
        }
    } else if (memDC_) {
        UpdateLayeredWindow(hwnd_, nullptr, &ptDst, &szWnd, memDC_, &ptSrc, 0, &bf, ULW_ALPHA);
    }
}

LRESULT CALLBACK PopupWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PopupWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<PopupWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<PopupWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->handleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PopupWindow::handleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_TIMER:
            if (wParam == kAnimTimerId) {
                tickAnimation();
                return 0;
            }
            break;

        case WM_MOUSEWHEEL:
            handleWheelDelta(GET_WHEEL_DELTA_WPARAM(wParam));
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr,
                    (hoverHeadword_ || hoverLemma_ || hoverWordSpeaker_ || hoverSentenceSpeaker_) ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_MOUSEMOVE: {
            float lx = static_cast<float>(GET_X_LPARAM(lParam)) / placement_.dpiScale - placement_.shadowPadDip;
            float vy = static_cast<float>(GET_Y_LPARAM(lParam)) / placement_.dpiScale - cardTopLocalDip();
            bool inCard = (lx >= 0.0f && lx <= placement_.cardWidthDip && vy >= 0.0f && vy <= currentCardH_);
            float ly = vy + scrollY_;
            bool hw = inCard && headwordRect_.contains(lx, ly);
            bool lm = inCard && !lemmaChipRect_.empty() && lemmaChipRect_.contains(lx, ly) && (viewingLemma_ || onLookup_ != nullptr);
            bool ws = inCard && wordSpeakerBtn_.contains(lx, ly);
            bool ss = inCard && !sentenceSpeakerBtn_.empty() && sentenceSpeakerBtn_.contains(lx, ly);
            if (hw != hoverHeadword_ || lm != hoverLemma_ || ws != hoverWordSpeaker_ || ss != hoverSentenceSpeaker_) {
                hoverHeadword_ = hw;
                hoverLemma_ = lm;
                hoverWordSpeaker_ = ws;
                hoverSentenceSpeaker_ = ss;
                SetCursor(LoadCursorW(nullptr, (hw || lm || ws || ss) ? IDC_HAND : IDC_ARROW));
                renderFrame();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            float lx = static_cast<float>(GET_X_LPARAM(lParam)) / placement_.dpiScale - placement_.shadowPadDip;
            float vy = static_cast<float>(GET_Y_LPARAM(lParam)) / placement_.dpiScale - cardTopLocalDip();
            if (lx < 0.0f || lx > placement_.cardWidthDip || vy < 0.0f || vy > currentCardH_) {
                return 0;
            }
            float ly = vy + scrollY_;
            if (wordSpeakerBtn_.contains(lx, ly) && onSpeak_) {
                speakWord();
            } else if (!sentenceSpeakerBtn_.empty() && sentenceSpeakerBtn_.contains(lx, ly) && (onSpeak_ || onStopSpeak_)) {
                toggleSentenceSpeak();
            } else if (!lemmaChipRect_.empty() && lemmaChipRect_.contains(lx, ly) && (viewingLemma_ || onLookup_ != nullptr)) {
                toggleLemmaView();
            } else if (headwordRect_.contains(lx, ly)) {
                std::string word = dict_.headword.empty() ? dict_.queriedWord : dict_.headword;
                copyTextToClipboard(hwnd_, word);
                copiedToastActive_ = true;
                copiedToastStart_ = std::chrono::steady_clock::now();
                startAnimTimer();
                renderFrame();
            }
            return 0;
        }

        default:
            break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace hoverdict
