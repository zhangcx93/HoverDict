#include "ui/win/main_window.h"
#include "ui/win/caption_window.h"
#include "input/touchpad_gesture.h"
#include "ai/ai_client.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr float kFontTitle = 14.0f, kFontHeadword = 26.0f, kFontPhonetic = 13.5f;
constexpr float kFontBadge = 11.0f, kFontMeta = 11.5f, kFontDef = 14.0f;
constexpr float kFontSection = 12.0f, kFontSentEn = 14.0f, kFontSmall = 12.0f, kFontPill = 12.0f;
constexpr float kLineBody = 22.0f, kPosPillH = 19.0f;

constexpr ui::DictFontSizes kMainFontSizes{
    kFontHeadword, kFontPhonetic, kFontBadge, kFontMeta, kFontMeta, kFontSection,
    kFontDef, kLineBody, kFontSection, 12.5f,
    kFontSentEn, 21.5f, kFontDef, kLineBody
};

void drawCenteredText(ID2D1RenderTarget* rt, IDWriteFactory* dw, const std::wstring& s,
                      IDWriteTextFormat* fmt, float fontSize, const RectF& r, ID2D1Brush* br,
                      DWRITE_TEXT_ALIGNMENT hAlign = DWRITE_TEXT_ALIGNMENT_CENTER,
                      bool ellipsisTrim = false) {
    if (!rt || !dw || !fmt || s.empty() || r.width() <= 0.5f) return;
    ComPtr<IDWriteTextLayout> tl;
    if (FAILED(dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt,
                                    std::max(1.0f, r.width()), std::max(fontSize + 8.0f, r.height()), &tl)) || !tl) return;
    tl->SetTextAlignment(hAlign);
    if (ellipsisTrim) ui::applyEllipsisTrimming(dw, fmt, tl.Get());
    float midY = (r.top + r.bottom) * 0.5f;
    rt->DrawTextLayout(D2D1::Point2F(r.left, midY - ui::getOpticalMidOffset(tl.Get(), fontSize, 0.35f)),
                       tl.Get(), br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void drawRoundedBox(ID2D1RenderTarget* rt, const RectF& r, float rad,
                    ID2D1Brush* fill, ID2D1Brush* border = nullptr, float sw = 1.0f) {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), rad, rad);
    if (fill) rt->FillRoundedRectangle(rr, fill);
    if (border) rt->DrawRoundedRectangle(rr, border, sw);
}

void drawCopyGlyph(ID2D1RenderTarget* rt, const RectF& r, bool hovered, bool copied,
                   const ui::UiBrushes& br) {
    if (!rt || r.empty()) return;
    if (copied) {
        drawRoundedBox(rt, r, ui::kRadiusControl, br.successSoft.Get());
    } else if (hovered) {
        drawRoundedBox(rt, r, ui::kRadiusControl, br.ctrlHover.Get());
    }
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    if (copied) {
        ID2D1Brush* fg = br.success.Get();
        rt->DrawLine(D2D1::Point2F(cx - 4.2f, cy + 0.2f), D2D1::Point2F(cx - 1.2f, cy + 3.2f), fg, 1.6f);
        rt->DrawLine(D2D1::Point2F(cx - 1.2f, cy + 3.2f), D2D1::Point2F(cx + 4.4f, cy - 3.2f), fg, 1.6f);
        return;
    }
    ID2D1Brush* fg = hovered ? br.accentTxt.Get() : br.muted.Get();
    D2D1_ROUNDED_RECT backR = D2D1::RoundedRect(D2D1::RectF(cx - 4.8f, cy - 5.2f, cx + 1.8f, cy + 2.2f), 1.4f, 1.4f);
    rt->DrawRoundedRectangle(backR, fg, 1.2f);
    D2D1_ROUNDED_RECT frontR = D2D1::RoundedRect(D2D1::RectF(cx - 1.8f, cy - 2.2f, cx + 4.8f, cy + 5.2f), 1.4f, 1.4f);
    rt->FillRoundedRectangle(frontR, hovered ? br.ctrlHover.Get() : br.surface.Get());
    rt->DrawRoundedRectangle(frontR, fg, 1.2f);
}

void drawSnipTitleGlyph(ID2D1RenderTarget* rt, const RectF& r, bool hovered, bool winActive,
                        const ui::UiBrushes& br) {
    if (!rt || r.empty()) return;
    if (hovered) drawRoundedBox(rt, r, ui::kRadiusControl, br.ctrlHover.Get());
    ID2D1Brush* fg = hovered ? br.accentTxt.Get() : (winActive ? br.sec.Get() : br.muted.Get());
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    const float o = 5.5f, arm = 3.2f;
    rt->DrawLine(D2D1::Point2F(cx - o, cy - o), D2D1::Point2F(cx - o + arm, cy - o), fg, 1.3f);
    rt->DrawLine(D2D1::Point2F(cx - o, cy - o), D2D1::Point2F(cx - o, cy - o + arm), fg, 1.3f);
    rt->DrawLine(D2D1::Point2F(cx + o, cy - o), D2D1::Point2F(cx + o - arm, cy - o), fg, 1.3f);
    rt->DrawLine(D2D1::Point2F(cx + o, cy - o), D2D1::Point2F(cx + o, cy - o + arm), fg, 1.3f);
    rt->DrawLine(D2D1::Point2F(cx - o, cy + o), D2D1::Point2F(cx - o + arm, cy + o), fg, 1.3f);
    rt->DrawLine(D2D1::Point2F(cx - o, cy + o), D2D1::Point2F(cx - o, cy + o - arm), fg, 1.3f);
    rt->DrawLine(D2D1::Point2F(cx + o, cy + o), D2D1::Point2F(cx + o - arm, cy + o), fg, 1.3f);
    rt->DrawLine(D2D1::Point2F(cx + o, cy + o), D2D1::Point2F(cx + o, cy + o - arm), fg, 1.3f);
}

void drawEdgeFade(ID2D1RenderTarget* rt, const RectF& r, const D2D1_COLOR_F& bgCol, bool fadeToRight) {
    D2D1_GRADIENT_STOP stops[2] = {
        { 0.0f, fadeToRight ? bgCol : D2D1::ColorF(bgCol.r, bgCol.g, bgCol.b, 0.0f) },
        { 1.0f, fadeToRight ? D2D1::ColorF(bgCol.r, bgCol.g, bgCol.b, 0.0f) : bgCol }
    };
    if (auto grad = ui::makeLinearGradientBrush(rt, D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.top), stops, 2)) {
        rt->FillRectangle(D2D1::RectF(r.left, r.top, r.right, r.bottom), grad.Get());
    }
}

} // namespace

void MainWindow::rebuildTextFormats() {
    IDWriteFactory* dw = surf_.dwrite();
    if (!dw) return;
    UiLang lang = resolveUiLanguage(cfg_.uiLanguage);
    if (dictFmt_.built && dictFmt_.builtLang == lang) return;
    for (auto& p : pillSnapshots_) p.widthDip = 0.0f;

    dictFmt_.rebuild(dw, lang, kMainFontSizes);
    ui::ResolvedFontFamilies fam = ui::resolveFontFamilies(dw, lang);
    ui::createTextFormat(dw, fam.display.c_str(), fam.uiLocale.c_str(), DWRITE_FONT_WEIGHT_SEMI_BOLD,
                         kFontTitle, false, 0.0f, fmtTitle_);
    ui::createTextFormat(dw, fam.ui.c_str(), fam.uiLocale.c_str(), DWRITE_FONT_WEIGHT_NORMAL,
                         fam.isCjkPrimary ? 12.5f : kFontSmall, true, 0.0f, fmtSmall_);
    ui::createTextFormat(dw, fam.ui.c_str(), fam.uiLocale.c_str(), DWRITE_FONT_WEIGHT_MEDIUM,
                         fam.isCjkPrimary ? 12.5f : kFontPill, false, 0.0f, fmtPill_);
}

void MainWindow::updateSearchEditFontAndLayout() {
    if (!hwnd_) return;
    if (!inDpiChange_) {
        dpiScale_ = ui::queryWindowDpiScale(hwnd_);
    }

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;
    chrome_.updateLayout(clientW_);

    const float sepX = clientW_ - chrome_.captionButtonsTotalWidth() - 5.0f;
    const float btnTop = (kTitleBarH - 28.0f) * 0.5f;
    settingsBtnRect_ = { sepX - 36.0f, btnTop, sepX - 6.0f, btnTop + 28.0f };
    float rightEdge = settingsBtnRect_.left;
    if (cbs_.onStartSnip) {
        snipBtnRect_ = { rightEdge - 34.0f, btnTop, rightEdge - 4.0f, btnTop + 28.0f };
        rightEdge = snipBtnRect_.left;
    } else {
        snipBtnRect_ = {};
    }
    if (cbs_.onToggleLiveCaption) {
        captionBtnRect_ = { rightEdge - 34.0f, btnTop, rightEdge - 4.0f, btnTop + 28.0f };
        rightEdge = captionBtnRect_.left;
    } else {
        captionBtnRect_ = {};
    }

    float hoverPillW = std::max(80.0f, ui::measureTextWidth(surf_.dwrite(), dictFmt_.badge.Get(), formatHoverPillText(), 300.0f) + 32.0f);
    if (hoverPillW <= 80.5f) hoverPillW = 186.0f;
    const float pillTop = (kTitleBarH - 26.0f) * 0.5f;
    hoverPillRect_ = { rightEdge - 8.0f - hoverPillW, pillTop, rightEdge - 8.0f, pillTop + 26.0f };

    const float searchH = 38.0f;
    const float searchY = kTitleBarH + (kHeaderH - kTitleBarH - searchH) * 0.5f;
    const UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    float submitW = std::max({ 96.0f,
                               ui::measureTextWidth(surf_.dwrite(), dictFmt_.section.Get(), trW(uiLang, StrId::Lookup), 220.0f) + 34.0f,
                               ui::measureTextWidth(surf_.dwrite(), dictFmt_.section.Get(), trW(uiLang, StrId::Translate), 220.0f) + 34.0f });
    ui::HStack searchRow({ kPadX, searchY, clientW_ - kPadX, searchY + searchH }, 10.0f);
    translateBtnRect_ = searchRow.takeRight(submitW, searchH);
    searchBoxRect_ = searchRow.takeRemaining(searchH);
    clearBtnRect_ = ui::alignV({ searchBoxRect_.right - 32.0f, searchBoxRect_.top,
                                 searchBoxRect_.right - 8.0f, searchBoxRect_.bottom }, 24.0f);
    updateTooltips();

    if (searchEdit_) {
        if (!editFont_ || std::fabs(editFontDpi_ - dpiScale_) > 0.01f || editFontLang_ != uiLang) {
            if (HFONT newFont = CreateFontW(-static_cast<int>(std::round(15.0f * dpiScale_)), 0, 0, 0, FW_NORMAL,
                                            FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                            ui::preferredEditFontForUiLang(uiLang))) {
                SendMessageW(searchEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(newFont), FALSE);
                if (editFont_) DeleteObject(editFont_);
                editFont_ = newFont;
                editFontDpi_ = dpiScale_;
                editFontLang_ = uiLang;

                HDC dc = GetDC(searchEdit_);
                HGDIOBJ old = SelectObject(dc, editFont_);
                TEXTMETRICW tm{};
                GetTextMetricsW(dc, &tm);
                SelectObject(dc, old);
                ReleaseDC(searchEdit_, dc);
                editHeightPx_ = std::max(18, static_cast<int>(tm.tmHeight + 2));
            }
        }
        int boxTopPx = static_cast<int>(std::round(searchBoxRect_.top * dpiScale_));
        int boxHPx = static_cast<int>(std::round(searchH * dpiScale_));
        MoveWindow(searchEdit_,
                   static_cast<int>(std::round((searchBoxRect_.left + 14.0f) * dpiScale_)),
                   boxTopPx + (boxHPx - editHeightPx_) / 2,
                   std::max(60, static_cast<int>(std::round((searchBoxRect_.width() - 50.0f) * dpiScale_))),
                   editHeightPx_, TRUE);
    }
    rebuildContentLayouts();
}

void MainWindow::rebuildContentLayouts() {
    senseBlock_.clear();
    sentenceBlock_.clear();
    wordEncounters_.clear();
    hoveredEncounterIdx_ = -1;
    hoveredEncounterSpeakerIdx_ = -1;
    sentenceHover_ = {};
    if (!surf_.dwrite()) return;
    const float contentW = std::max(280.0f, clientW_ - kPadX * 2.0f);
    const float innerW = std::max(220.0f, contentW - 40.0f);

    if (hasDisplay_ && !displayIsSentence_ &&
        (dict_.found || !dict_.senses.empty() || !dict_.enSenses.empty() || !dict_.rawFallback.empty() || !dict_.dictBlocks.empty())) {
        ui::DictCardModel model = ui::buildDictCardModel(
            dict_, cfg_.targetLanguage, resolveUiLanguage(cfg_.uiLanguage), {}, ui::DictCollapsePolicy::FullExpand);
        senseBlock_.buildFromModel(surf_.dwrite(), model,
                                   dictFmt_.badge.Get(), dictFmt_.def.Get(), dictFmt_.meta.Get(),
                                   innerW, 10.0f, 6.0f, kLineBody, 26.0f, 52.0f, 12.0f);
    }
    if (hasDisplay_ && displayIsSentence_) {
        if (hasAi_ && ai_.ok) {
            HighlightedText src = ai_.sentence.text.empty() ? HighlightedText{ currentQuery_, {} } : ai_.sentence;
            sentenceBlock_.build(surf_.dwrite(), src, ai_.translation,
                                 dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                                 kFontSentEn, 21.5f, kLineBody, innerW, 24.0f, 10.0f, 4.0f, ai_.alignments);
        }
        return;
    }
    if (!hasDisplay_) return;

    const std::string hw = !dict_.headword.empty() ? dict_.headword : currentQuery_;
    std::vector<LookupContextEntry> sourceList = currentContexts_;
    if (sourceList.empty() && hasAi_ && ai_.ok) {
        sourceList.push_back({ currentTimestampMs_, ai_.sentence.text, true, ai_ });
    }
    wordEncounters_.reserve(sourceList.size());
    for (const auto& ce : sourceList) {
        WordEncounterLayout el;
        el.timestampMs = ce.timestampMs;
        if (ce.hasAi && ce.ai.ok) {
            el.hasAi = true;
            el.providerLabel = ce.ai.providerLabel;
            el.contextMeaning = ce.ai.contextMeaning;
            el.hasTranslation = !ce.ai.translation.text.empty();
            if (ce.ai.hasSentence()) {
                el.sentBlock.build(surf_.dwrite(), ce.ai.sentence, ce.ai.translation,
                                   dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                                   kFontSentEn, 21.5f, kLineBody, innerW, 24.0f, 10.0f, 4.0f, ce.ai.alignments);
                el.speakText = !ce.ai.sentence.text.empty() ? ce.ai.sentence.text : ce.sourceSentence;
            }
        } else if (!ce.sourceSentence.empty()) {
            HighlightedText srcOnly = highlightWordInSentence(ce.sourceSentence, hw);
            el.sentBlock.build(surf_.dwrite(), srcOnly, {},
                               dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                               kFontSentEn, 21.5f, kLineBody, innerW, 24.0f, 10.0f, 4.0f, {});
            el.speakText = ce.sourceSentence;
        }
        if (!el.contextMeaning.empty() || el.sentBlock.boxH > 4.0f) {
            wordEncounters_.push_back(std::move(el));
        }
    }
}

void MainWindow::renderToDC(HDC targetDc) {
    if (!hwnd_ || !targetDc) return;
    if (!surf_.rt() && !initD2D()) return;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left, hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0 || !surf_.beginDraw(wPx, hPx, dpiScale_)) return;

    ID2D1RenderTarget* rt = surf_.rt();
    IDWriteFactory* dw = surf_.dwrite();
    const auto pal = ui::getPalette(dark_);
    const UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    const float W = clientW_, H = clientH_;
    const float bodyTop = currentBodyTopY();
    const float bodyBottom = std::max(bodyTop + 40.0f, H - kStatusBarH);
    const float contentW = std::max(280.0f, W - kPadX * 2.0f);
    if (copiedToast_ && GetTickCount64() > copiedToastEndTick_) copiedToast_ = false;

    rt->Clear(pal.canvasBg);
    ui::UiBrushes br;
    br.init(rt, pal);

    // ---- 1) INTEGRATED CUSTOM TITLE BAR (y = 0..40) ----
    {
        const bool winActive = chrome_.isActive();
        float midY = kTitleBarH * 0.5f;
        RectF iconR{ kPadX, midY - 10.0f, kPadX + 20.0f, midY + 10.0f };
        ui::drawAppIcon(rt, iconR, dpiScale_, winActive ? 1.0f : 0.62f);
        drawCenteredText(rt, dw, L"HoverDict", fmtTitle_.Get(), kFontTitle,
                         { iconR.right + 9.0f, 0.0f, hoverPillRect_.left - 12.0f, kTitleBarH },
                         winActive ? br.primary.Get() : br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);

        drawRoundedBox(rt, hoverPillRect_, hoverPillRect_.height() * 0.5f,
                       hoveredCtrl_ == CtrlHoverPill ? br.ctrlHover.Get() : br.ctrl.Get(), br.border.Get());
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(hoverPillRect_.left + 12.0f,
                                                    (hoverPillRect_.top + hoverPillRect_.bottom) * 0.5f), 3.5f, 3.5f),
                        cfg_.enabled ? br.success.Get() : br.warning.Get());
        drawCenteredText(rt, dw, formatHoverPillText(), dictFmt_.badge.Get(), kFontBadge,
                         { hoverPillRect_.left + 21.0f, hoverPillRect_.top, hoverPillRect_.right - 9.0f, hoverPillRect_.bottom },
                         winActive ? br.sec.Get() : br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);

        if (!captionBtnRect_.empty()) {
            ui::drawLiveCaptionTitleGlyph(rt, surf_.factory(), captionBtnRect_,
                                          liveCaptionActive_, hoveredCtrl_ == CtrlLiveCaptionTop, pal);
        }
        if (!snipBtnRect_.empty()) {
            drawSnipTitleGlyph(rt, snipBtnRect_, hoveredCtrl_ == CtrlSnipTop, winActive, br);
        }
        ui::drawGearGlyph(surf_.factory(), rt, settingsBtnRect_, hoveredCtrl_ == CtrlSettings, winActive, pal);

        float sepX = clientW_ - chrome_.captionButtonsTotalWidth() - 5.0f;
        rt->DrawLine(D2D1::Point2F(sepX, 12.0f), D2D1::Point2F(sepX, kTitleBarH - 12.0f), br.div.Get(), 1.0f);
        chrome_.renderCaptionButtons(hwnd_, rt, pal, dpiScale_);
    }

    // ---- 2) FULL-WIDTH SEARCH BAR + SUBMIT BUTTON ----
    {
        bool focused = (GetFocus() == searchEdit_);
        drawRoundedBox(rt, searchBoxRect_, ui::kRadiusInset, br.input.Get(),
                       focused ? br.accent.Get() : br.inputBorder.Get(), focused ? 1.5f : 1.0f);
        if (!searchText_.empty()) {
            if (hoveredCtrl_ == CtrlClearSearch) drawRoundedBox(rt, clearBtnRect_, ui::kRadiusControl, br.ctrlHover.Get());
            float cx = (clearBtnRect_.left + clearBtnRect_.right) * 0.5f;
            float cy = (clearBtnRect_.top + clearBtnRect_.bottom) * 0.5f;
            ID2D1Brush* xBr = (hoveredCtrl_ == CtrlClearSearch) ? br.primary.Get() : br.muted.Get();
            rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 4.0f), D2D1::Point2F(cx + 4.0f, cy + 4.0f), xBr, 1.3f);
            rt->DrawLine(D2D1::Point2F(cx + 4.0f, cy - 4.0f), D2D1::Point2F(cx - 4.0f, cy + 4.0f), xBr, 1.3f);
        }

        drawRoundedBox(rt, translateBtnRect_, ui::kRadiusInset,
                       hoveredCtrl_ == CtrlSubmit ? br.accentHover.Get() : br.accent.Get());
        std::wstring lbl = trW(uiLang, (searchText_.find(' ') != std::string::npos) ? StrId::Translate : StrId::Lookup);
        drawCenteredText(rt, dw, lbl, dictFmt_.section.Get(), kFontSection, translateBtnRect_, br.onAccent.Get());
    }

    // ---- 3) MINIMALIST HORIZONTAL SLIDING HISTORY PILL RAIL (auto-hidden when empty!) ----
    histPills_.clear();
    if (!pillSnapshots_.empty()) {
        drawHistoryRail(rt, pal, br, uiLang, kHeaderH, W);
    } else {
        historyScrollX_ = 0.0f;
        historyMaxScrollX_ = 0.0f;
    }
    rt->DrawLine(D2D1::Point2F(0.0f, bodyTop), D2D1::Point2F(W, bodyTop), br.div.Get(), 1.0f);

    // ---- 4) FULL-WIDTH SCROLLABLE DETAIL PANE ----
    rt->PushAxisAlignedClip(D2D1::RectF(0.0f, bodyTop + 1.0f, W, bodyBottom), D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -scrollY_));

    lemmaChipRect_ = wordSpeakerRect_ = copyResultRect_ = sentSpeakerRect_ =
        setupGuideBtnRect_ = generateAiBtnRect_ = {};
    sentenceBoxX_ = sentenceBoxY_ = 0.0f;

    float y = bodyTop + 16.0f;

    // Optional compact Setup Guide banner (when dictionary or local model not yet configured)
    bool needsSetupBanner = (totalDictEntries_ == 0) ||
        (cfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal && !aiReady_ &&
         (aiStatusText_.find("No ") != std::string::npos || aiStatusText_.find("missing") != std::string::npos));
    if (needsSetupBanner && cbs_.onOpenOnboarding) {
        ui::VStack bannerStack(kPadX, y, contentW, ui::kSpaceMD);
        std::wstring bTitle = trW(uiLang, StrId::MainSetupBannerTitle);
        std::wstring bBtn = trW(uiLang, StrId::MainOpenSetupBtn);
        float btnW = std::max(108.0f, ui::measureTextWidth(dw, dictFmt_.badge.Get(), bBtn, 180.0f) + 24.0f);

        ui::CardBuilder card(bannerStack, 16.0f, 11.0f, 4.0f);
        RectF rowR = card.body().take(30.0f);
        drawRoundedBox(rt, card.finish(), ui::kRadiusInset, br.accentSoft.Get(), br.accentBd.Get());
        ui::HStack row(rowR, 12.0f);
        setupGuideBtnRect_ = row.takeRight(btnW, 28.0f, ui::VAlign::Center);
        drawCenteredText(rt, dw, bTitle, dictFmt_.section.Get(), kFontSection, row.takeRemaining(),
                         br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
        drawRoundedBox(rt, setupGuideBtnRect_, ui::kRadiusControl,
                       hoveredCtrl_ == CtrlSetupGuide ? br.accentHover.Get() : br.accent.Get());
        drawCenteredText(rt, dw, bBtn, dictFmt_.badge.Get(), kFontBadge, setupGuideBtnRect_, br.onAccent.Get());
        y = bannerStack.bottom() + 14.0f;
    }

    y = hasDisplay_
        ? drawResultView(rt, pal, br, uiLang, kPadX, y, contentW)
        : drawWelcomeView(rt, pal, br, uiLang, kPadX, y, contentW);

    const float contentBottomY = y + 14.0f;
    float viewH = std::max(1.0f, bodyBottom - bodyTop);
    maxScrollY_ = std::max(0.0f, (contentBottomY - bodyTop) - viewH);
    if (scrollY_ > maxScrollY_) scrollY_ = maxScrollY_;

    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->PopAxisAlignedClip();

    if (maxScrollY_ > 1.0f) {
        float trackTop = bodyTop + 8.0f, trackH = std::max(24.0f, viewH - 16.0f);
        float thumbH = std::max(28.0f, trackH * (viewH / (contentBottomY - bodyTop)));
        float thumbY = trackTop + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        drawRoundedBox(rt, { W - 7.5f, thumbY, W - 3.5f, thumbY + thumbH }, 2.0f, br.scrollThumb.Get());
    }

    // ---- 5) BOTTOM STATUS BAR ----
    drawStatusBar(rt, pal, br, uiLang, bodyBottom, W, H);

    surf_.endDrawAndBlit(targetDc, wPx, hPx);
}

void MainWindow::drawHistoryRail(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                                 UiLang, float topY, float W) {
    if (pillSnapshots_.empty()) return;
    IDWriteFactory* dw = surf_.dwrite();
    const float railLeft = kPadX;
    const float railRight = W - kPadX;
    const float railW = std::max(80.0f, railRight - railLeft);
    const float pillH = 28.0f;
    const float pillTop = topY + (kRailH - pillH) * 0.5f - 1.0f;
    constexpr float kPillGap = 7.0f;

    float totalW = 0.0f;
    for (size_t i = 0; i < pillSnapshots_.size(); ++i) {
        if (pillSnapshots_[i].widthDip <= 0.0f) {
            float tw = ui::measureTextWidth(dw, fmtPill_.Get(), pillSnapshots_[i].label, 160.0f);
            pillSnapshots_[i].widthDip = std::clamp(tw + 26.0f, 48.0f, 184.0f);
        }
        if (i > 0) totalW += kPillGap;
        totalW += pillSnapshots_[i].widthDip;
    }

    historyMaxScrollX_ = std::max(0.0f, totalW - railW);
    if (historyScrollX_ > historyMaxScrollX_) historyScrollX_ = historyMaxScrollX_;

    rt->PushAxisAlignedClip(D2D1::RectF(railLeft, topY, railRight, topY + kRailH), D2D1_ANTIALIAS_MODE_ALIASED);

    float x = railLeft - historyScrollX_;
    for (size_t i = 0; i < pillSnapshots_.size(); ++i) {
        const auto& p = pillSnapshots_[i];
        const float pw = p.widthDip;
        RectF r{ x, pillTop, x + pw, pillTop + pillH };
        RectF delR{ r.right - 22.0f, r.top + 5.0f, r.right - 4.0f, r.top + 23.0f };

        if (r.right >= railLeft - 4.0f && r.left <= railRight + 4.0f) {
            const int hitIdx = static_cast<int>(histPills_.size());
            histPills_.push_back({ p.id, r, delR });

            const bool selected = (selectedHistoryId_ == p.id);
            const bool hovered = (hoveredPillIdx_ == hitIdx);
            const bool showDel = hovered && pillDeleteRevealed_ && pillRevealTargetId_ == p.id;

            ID2D1Brush* fillBr = selected ? br.accentSoft.Get()
                                          : (hovered ? br.ctrlHover.Get() : br.ctrl.Get());
            ID2D1Brush* bdBr = (selected || hovered) ? br.accentBd.Get() : br.border.Get();
            ID2D1Brush* fgBr = selected ? br.accentTxt.Get()
                                        : (hovered ? br.primary.Get() : br.sec.Get());
            drawRoundedBox(rt, r, pillH * 0.5f, fillBr, bdBr, 0.85f);

            // Keep pill text perfectly centered and rock-steady (never jumps when X reveals after delay)
            RectF textR{ r.left + 12.0f, r.top, r.right - 12.0f, r.bottom };
            drawCenteredText(rt, dw, p.label, fmtPill_.Get(), kFontPill, textR, fgBr,
                             DWRITE_TEXT_ALIGNMENT_CENTER, true);

            if (showDel) {
                auto blendOver = [](const D2D1_COLOR_F& bg, const D2D1_COLOR_F& fg) {
                    float a = std::clamp(fg.a, 0.0f, 1.0f);
                    return D2D1::ColorF(fg.r * a + bg.r * (1.0f - a),
                                        fg.g * a + bg.g * (1.0f - a),
                                        fg.b * a + bg.b * (1.0f - a), 1.0f);
                };
                D2D1_COLOR_F pillOpaque = blendOver(pal.canvasBg, selected ? pal.accentSoft : pal.controlHover);
                drawEdgeFade(rt, { std::max(r.left + 8.0f, delR.left - 12.0f), r.top + 1.0f, delR.left + 2.0f, r.bottom - 1.0f },
                             pillOpaque, false);
                ComPtr<ID2D1SolidColorBrush> coverBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(pillOpaque, &coverBr)) && coverBr) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(
                        D2D1::RectF(delR.left - 1.0f, r.top + 1.0f, r.right - 1.0f, r.bottom - 1.0f),
                        pillH * 0.5f - 1.0f, pillH * 0.5f - 1.0f), coverBr.Get());
                }

                const bool delHov = hoveredPillDelete_;
                drawRoundedBox(rt, delR, 9.0f, delHov ? br.dangerSoft.Get() : br.surface.Get());
                float cx = (delR.left + delR.right) * 0.5f;
                float cy = (delR.top + delR.bottom) * 0.5f;
                ID2D1Brush* xBr = delHov ? br.danger.Get() : br.muted.Get();
                rt->DrawLine(D2D1::Point2F(cx - 3.0f, cy - 3.0f), D2D1::Point2F(cx + 3.0f, cy + 3.0f), xBr, 1.35f);
                rt->DrawLine(D2D1::Point2F(cx + 3.0f, cy - 3.0f), D2D1::Point2F(cx - 3.0f, cy + 3.0f), xBr, 1.35f);
            }
        }
        x += pw + kPillGap;
    }

    // Subtle edge fade gradients signaling smooth horizontal sliding when pills overflow
    if (historyScrollX_ > 1.5f) {
        drawEdgeFade(rt, { railLeft, topY, railLeft + 22.0f, topY + kRailH }, pal.canvasBg, true);
    }
    if (historyScrollX_ < historyMaxScrollX_ - 1.5f) {
        drawEdgeFade(rt, { railRight - 26.0f, topY, railRight, topY + kRailH }, pal.canvasBg, false);
    }

    rt->PopAxisAlignedClip();
}

float MainWindow::drawWelcomeView(ID2D1RenderTarget* rt, const ui::UiPalette&, const ui::UiBrushes& br,
                                  UiLang uiLang, float startX, float startY, float contentW) {
    IDWriteFactory* dw = surf_.dwrite();
    ui::VStack page(startX, startY, contentW, ui::kSpaceLG);

    auto hasSrc = [&](const char* code) {
        for (const auto& s : cfg_.sourceLanguages) if (normalizeSourceLanguageCode(s) == code) return true;
        return false;
    };

    // Full-width Interactive Hover Practice Card (zero static example word chips!)
    {
        std::vector<std::wstring> paragraphs;
        if (hasSrc("en") || cfg_.sourceLanguages.empty()) {
            paragraphs.push_back(
                L"In modern cloud computing, high-speed fiber networks have become ubiquitous across major cities. "
                L"Meanwhile, the ephemeral beauty of spring blossoms reminds engineers to build resilient, responsive software.");
        }
        if (hasSrc("zh")) {
            paragraphs.push_back(L"\x6DF1\x5EA6\x5B66\x4E60\x4E2D\x7684\x795E\x7ECF\x7F51\x7EDC\x5EFA\x6A21\x5927\x5E45\x63D0\x5347\x4E86\x8DE8\x8BED\x8A00\x7FFB\x8BD1\x4E0E\x7406\x89E3\x80FD\x529B\x3002");
        }
        if (hasSrc("tr")) {
            paragraphs.push_back(L"Modern yapay zeka algoritmalar\x0131, karma\x015F\x0131k metinleri ve \x00E7\x00F6z\x00FCmlemeleri h\x0131zla anlayabilir.");
        }
        if (paragraphs.empty()) {
            paragraphs.push_back(L"Hover over any word in any language, code snippet, or equation to see instant dictionary definitions and AI context.");
        }

        ui::CardBuilder card(page, ui::kSpaceXL, ui::kSpaceLG, ui::kSpaceMD);
        RectF hdrR = card.addSectionHeader(ui::kSectionH);
        struct ParaItem { ComPtr<IDWriteTextLayout> lay; RectF rect; };
        std::vector<ParaItem> paraItems;
        for (size_t i = 0; i < paragraphs.size(); ++i) {
            ComPtr<IDWriteTextLayout> lay;
            dw->CreateTextLayout(paragraphs[i].c_str(), static_cast<UINT32>(paragraphs[i].size()),
                                 dictFmt_.sentZh.Get(), card.body().width(), 320.0f, &lay);
            DWRITE_TEXT_METRICS pm{};
            if (lay) lay->GetMetrics(&pm);
            paraItems.push_back({ lay, card.body().take(std::max(kLineBody, std::ceil(pm.height)), i == 0 ? ui::kSpaceMD : 10.0f) });
        }

        const bool touchpadTapOn = hasTouchpad_ &&
            parseTouchpadLookupMode(cfg_.trackpadLookupGesture) == TouchpadLookupMode::ThreeFingerOrForce;
        std::wstring holdTip = trFmtW(uiLang, touchpadTapOn ? StrId::MainStatusHoldTouchpadFmt : StrId::MainStatusHoldFmt,
                                      utf8ToWide(formatShortcut(cfg_.shortcutVks)), std::to_wstring(cfg_.holdMs));
        ComPtr<IDWriteTextLayout> tipLay;
        dw->CreateTextLayout(holdTip.c_str(), static_cast<UINT32>(holdTip.size()), dictFmt_.meta.Get(),
                             std::max(140.0f, card.body().width()), 64.0f, &tipLay);
        DWRITE_TEXT_METRICS tm{};
        if (tipLay) tipLay->GetMetrics(&tm);
        RectF footR = card.body().take(std::max(20.0f, std::ceil(tm.height) + 4.0f), 14.0f);

        drawRoundedBox(rt, card.finish(), ui::kRadiusCard, br.surface.Get(), br.border.Get());
        drawCenteredText(rt, dw, trFmtW(uiLang, StrId::MainSandboxHeaderFmt, utf8ToWide(formatShortcut(cfg_.shortcutVks))),
                         dictFmt_.badge.Get(), kFontBadge, hdrR, br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
        for (const auto& pi : paraItems) {
            if (pi.lay) rt->DrawTextLayout(D2D1::Point2F(pi.rect.left, pi.rect.top), pi.lay.Get(), br.primary.Get());
        }
        rt->DrawLine(D2D1::Point2F(footR.left, footR.top - 7.0f), D2D1::Point2F(footR.right, footR.top - 7.0f), br.div.Get(), 1.0f);
        if (tipLay) rt->DrawTextLayout(D2D1::Point2F(footR.left, footR.top + 2.0f), tipLay.Get(), br.muted.Get());
    }

    return page.bottom() + ui::kSpaceMD;
}

float MainWindow::drawResultView(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                                 UiLang uiLang, float startX, float startY, float contentW) {
    IDWriteFactory* dw = surf_.dwrite();
    const float cardLeft = startX;
    const float innerLeft = cardLeft + 20.0f;
    const float innerW = std::max(180.0f, contentW - 40.0f);

    if (!displayIsSentence_) {
        const bool hasSenses = !senseBlock_.empty();
        const bool wordMissingReplacedByAi = !dict_.found && !hasSenses && hasAi_ && ai_.ok;

        float curY = startY + 18.0f;

        std::string hwUtf8 = !dict_.headword.empty() ? dict_.headword : currentQuery_;
        std::wstring hw = utf8ToWide(hwUtf8);
        ComPtr<IDWriteTextLayout> hwLay;
        dw->CreateTextLayout(hw.c_str(), static_cast<UINT32>(hw.size()), dictFmt_.headword.Get(), std::max(120.0f, innerW - 140.0f), 44.0f, &hwLay);
        DWRITE_TEXT_METRICS hwm{};
        if (hwLay) hwLay->GetMetrics(&hwm);
        const float hwY = curY;
        const float hwMidY = hwY + ui::getOpticalMidOffset(hwLay.Get(), kFontHeadword, 0.34f);
        curY += std::max(30.0f, hwm.height);

        std::string dispPh = formatPhoneticForDisplay(hwUtf8, dict_.phonetic);
        const bool hasPhonetic = !dispPh.empty();
        std::string countCaption;
        if (currentLookupCount_ > 0) {
            countCaption = (currentLookupCount_ == 1)
                ? std::string(trUtf8(uiLang, StrId::MainLookupCountOnce))
                : trFmtUtf8(uiLang, StrId::MainLookupCountFmt, std::to_string(currentLookupCount_));
        }
        const bool hasSubRow = hasPhonetic || !countCaption.empty();
        float subRowY = curY + 4.0f;
        if (hasSubRow) curY = subRowY + 26.0f;
        else curY += 10.0f;

        const float defStartY = curY + 2.0f;
        if (hasSenses) {
            curY = defStartY + senseBlock_.totalH;
        } else if (!wordMissingReplacedByAi) {
            curY = defStartY + kLineBody;
        }

        const bool showAiLoading = aiLoading_;
        const bool hasAnyAiEncounter = [&]() {
            for (const auto& e : wordEncounters_) if (e.hasAi) return true;
            return false;
        }();
        const bool showEncounters = !aiLoading_ && !wordEncounters_.empty();
        const bool showAiErr = !aiLoading_ && !showEncounters && hasAi_ && !ai_.ok && !ai_.errorMessage.empty();
        const bool showGenAiLink = !showAiLoading && !hasAnyAiEncounter && !showAiErr &&
                                   isAiEffectivelyConfigured(cfg_) && static_cast<bool>(cbs_.onAiQuery);
        const bool showLowerSection = showAiLoading || showEncounters || showAiErr || showGenAiLink;

        struct EncounterDrawPlan {
            float sepY = 0.0f;
            float metaY = 0.0f;
            float ctxY = 0.0f;
            float boxY = 0.0f;
            std::wstring metaText;
            ComPtr<IDWriteTextLayout> ctxLay;
        };
        std::vector<EncounterDrawPlan> encPlans;
        float dividerY = 0.0f, aiSecTopY = 0.0f, genLinkY = 0.0f;
        std::wstring genLinkText;
        float genLinkW = 0.0f;
        const int64_t nowMs = LookupHistoryStore::nowEpochMs();

        if (showLowerSection) {
            curY += 14.0f;
            dividerY = curY;
            curY += 14.0f;
            aiSecTopY = curY;

            if (showAiLoading) {
                curY += 48.0f;
            } else if (showEncounters) {
                curY += 24.0f;
                const bool multi = wordEncounters_.size() > 1;
                encPlans.resize(wordEncounters_.size());
                for (size_t i = 0; i < wordEncounters_.size(); ++i) {
                    const auto& enc = wordEncounters_[i];
                    auto& pl = encPlans[i];
                    if (i > 0) {
                        curY += 12.0f;
                        pl.sepY = curY;
                        curY += 12.0f;
                    }
                    if (multi) {
                        std::string rel = LookupHistoryStore::formatRelativeTime(enc.timestampMs, nowMs, uiLang);
                        std::string meta = rel;
                        if (!enc.providerLabel.empty()) {
                            if (!meta.empty()) meta += "  \xC2\xB7  ";
                            meta += enc.providerLabel;
                        }
                        if (!meta.empty()) {
                            pl.metaText = utf8ToWide(meta);
                            pl.metaY = curY;
                            curY += 20.0f;
                        }
                    }
                    if (!enc.contextMeaning.empty()) {
                        std::wstring cw = utf8ToWide(enc.contextMeaning);
                        dw->CreateTextLayout(cw.c_str(), static_cast<UINT32>(cw.size()), dictFmt_.sentZh.Get(), innerW, 400.0f, &pl.ctxLay);
                        DWRITE_TEXT_METRICS cm{};
                        if (pl.ctxLay) pl.ctxLay->GetMetrics(&cm);
                        pl.ctxY = curY;
                        curY += std::max(20.0f, cm.height) + (enc.sentBlock.boxH > 4.0f ? 10.0f : 0.0f);
                    }
                    if (enc.sentBlock.boxH > 4.0f) {
                        pl.boxY = curY;
                        curY += enc.sentBlock.boxH;
                    }
                }
                if (showGenAiLink) {
                    curY += 10.0f;
                    genLinkY = curY;
                    genLinkText = L"\x2728  " + trW(uiLang, StrId::MainGenerateAiBtn);
                    genLinkW = ui::measureTextWidth(dw, dictFmt_.badge.Get(), genLinkText, 260.0f) + 16.0f;
                    curY += 26.0f;
                }
            } else if (showAiErr) {
                curY += 44.0f;
            } else if (showGenAiLink) {
                genLinkY = curY;
                genLinkText = L"\x2728  " + trW(uiLang, StrId::MainGenerateAiBtn);
                genLinkW = ui::measureTextWidth(dw, dictFmt_.badge.Get(), genLinkText, 260.0f) + 16.0f;
                curY += 26.0f;
            }
        }

        const float cardH = (curY - startY) + 18.0f;
        drawRoundedBox(rt, { cardLeft, startY, cardLeft + contentW, startY + cardH },
                       ui::kRadiusCard, br.surface.Get(), br.border.Get());

        // Passive exam/source tag pill at top-right (measure first so inline chips never collide)
        float rightTagsReserve = 0.0f;
        ComPtr<IDWriteTextLayout> tagsLay;
        if (dict_.found && !dict_.tags.empty()) {
            std::wstring tg = utf8ToWide(dict_.tags);
            dw->CreateTextLayout(tg.c_str(), static_cast<UINT32>(tg.size()), dictFmt_.badge.Get(), 200.0f, 22.0f, &tagsLay);
            if (tagsLay) {
                DWRITE_TEXT_METRICS tgm{};
                tagsLay->GetMetrics(&tgm);
                rightTagsReserve = std::ceil(tgm.width) + 24.0f;
            }
        }
        const float chipRightLimit = cardLeft + contentW - 20.0f - rightTagsReserve;

        // Draw Headword + inline Typo chip + inline Lemma chip
        if (hwLay) rt->DrawTextLayout(D2D1::Point2F(innerLeft, hwY), hwLay.Get(), br.primary.Get());
        float afterHwX = innerLeft + hwm.width + 10.0f;
        if (!dict_.typoOriginal.empty() && toLowerUtf8(dict_.typoOriginal) != toLowerUtf8(hwUtf8)) {
            std::wstring tw = trFmtW(uiLang, StrId::PopupTypoChipFmt, utf8ToWide(dict_.typoOriginal));
            ComPtr<IDWriteTextLayout> tl;
            dw->CreateTextLayout(tw.c_str(), static_cast<UINT32>(tw.size()), dictFmt_.badge.Get(), 240.0f, 22.0f, &tl);
            if (tl) {
                float pillW = ui::measureLemmaChipWidth(tl.Get());
                if (afterHwX + pillW <= chipRightLimit) {
                    RectF typoR{ afterHwX, hwMidY - ui::kBadgeH * 0.5f, afterHwX + pillW, hwMidY + ui::kBadgeH * 0.5f };
                    ui::drawLemmaChip(surf_.factory(), rt, dw, typoR, tl.Get(), tw, false, false, pal, dark_, 1.0f, true);
                    afterHwX += pillW + 8.0f;
                }
            }
        }
        if (!dict_.lemma.empty() && toLowerUtf8(dict_.lemma) != toLowerUtf8(hwUtf8)) {
            std::wstring lw = utf8ToWide(dict_.lemma);
            ComPtr<IDWriteTextLayout> ll;
            dw->CreateTextLayout(lw.c_str(), static_cast<UINT32>(lw.size()), dictFmt_.badge.Get(), 200.0f, 22.0f, &ll);
            if (ll) {
                float pillW = ui::measureLemmaChipWidth(ll.Get());
                if (afterHwX + pillW <= chipRightLimit) {
                    lemmaChipRect_ = { afterHwX, hwMidY - ui::kBadgeH * 0.5f, afterHwX + pillW, hwMidY + ui::kBadgeH * 0.5f };
                    ui::drawLemmaChip(surf_.factory(), rt, dw, lemmaChipRect_, ll.Get(), lw, false, hoveredCtrl_ == CtrlLemmaChip, pal, dark_);
                    afterHwX += pillW + 8.0f;
                }
            }
        }

        if (tagsLay) {
            ui::drawRightAlignedPill(rt, tagsLay.Get(), kFontBadge, cardLeft + contentW - 20.0f, hwMidY, 20.0f, 7.0f,
                                     pal.tagBg, pal.tagBorder, br.muted.Get());
        }

        // Merged inline Speaker + Copy icons (beside phonetic, or beside headword when no phonetic)
        auto drawWordTools = [&](float toolX, float midY) {
            wordSpeakerRect_ = { toolX, midY - 12.0f, toolX + 24.0f, midY + 12.0f };
            copyResultRect_ = { wordSpeakerRect_.right + 3.0f, midY - 12.0f, wordSpeakerRect_.right + 27.0f, midY + 12.0f };
            ui::drawSpeakerGlyph(surf_.factory(), rt, wordSpeakerRect_, hoveredCtrl_ == CtrlWordSpeaker, speaker_.isWordPulsing(), 0.0f, pal);
            drawCopyGlyph(rt, copyResultRect_, hoveredCtrl_ == CtrlCopyResult, copiedToast_, br);
        };
        if (hasPhonetic) {
            std::wstring ph = utf8ToWide(dispPh);
            const float maxPhW = std::max(100.0f, innerW - 120.0f);
            ComPtr<IDWriteTextLayout> pl;
            dw->CreateTextLayout(ph.c_str(), static_cast<UINT32>(ph.size()), dictFmt_.phonetic.Get(), maxPhW, 24.0f, &pl);
            float toolX = innerLeft, phMidY = subRowY + 10.0f;
            if (pl) {
                ui::applyEllipsisTrimming(dw, dictFmt_.phonetic.Get(), pl.Get());
                DWRITE_TEXT_METRICS pm{};
                pl->GetMetrics(&pm);
                phMidY = subRowY + ui::getOpticalMidOffset(pl.Get(), kFontPhonetic, 0.34f);
                rt->DrawTextLayout(D2D1::Point2F(toolX, subRowY), pl.Get(), br.muted.Get());
                toolX = std::min(toolX + pm.width + 8.0f, cardLeft + contentW - 76.0f);
            }
            drawWordTools(toolX, phMidY);
            if (!countCaption.empty() && copyResultRect_.right + 40.0f < cardLeft + contentW - 20.0f) {
                std::wstring cw = L"\x00B7  " + utf8ToWide(countCaption);
                drawCenteredText(rt, dw, cw, dictFmt_.meta.Get(), kFontMeta,
                                 { copyResultRect_.right + 10.0f, phMidY - 10.0f, cardLeft + contentW - 20.0f, phMidY + 10.0f },
                                 br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
            }
        } else {
            drawWordTools(std::min(afterHwX, cardLeft + contentW - 76.0f), hwMidY);
            if (!countCaption.empty()) {
                drawCenteredText(rt, dw, utf8ToWide(countCaption), dictFmt_.meta.Get(), kFontMeta,
                                 { innerLeft, subRowY, cardLeft + contentW - 20.0f, subRowY + 20.0f },
                                 br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
            }
        }

        // Draw Full-Expanded Dictionary Senses
        if (hasSenses) {
            senseBlock_.draw(rt, innerLeft, defStartY, kFontBadge, kFontDef, kPosPillH, 26.0f, 12.0f, dark_, pal, -1);
        } else if (!wordMissingReplacedByAi) {
            std::wstring hint = trW(uiLang, aiLoading_ ? StrId::MainWordMissingLoading : StrId::PopupNotFound);
            ComPtr<IDWriteTextLayout> hl;
            dw->CreateTextLayout(hint.c_str(), static_cast<UINT32>(hint.size()), dictFmt_.sentZh.Get(), innerW - 20.0f, 48.0f, &hl);
            ui::drawStatusDotHint(rt, innerLeft, defStartY, hl.Get(), kFontDef, 4.0f, 15.0f,
                                  aiLoading_ ? pal.accent : pal.textMuted, br.muted.Get());
        }

        // Draw Merged Lower Section (Hairline + Chronological Encounter List / Loading / Generate AI)
        if (showLowerSection) {
            rt->DrawLine(D2D1::Point2F(innerLeft, dividerY), D2D1::Point2F(innerLeft + innerW, dividerY), br.div.Get(), 1.0f);

            if (showAiLoading) {
                drawCenteredText(rt, dw, trW(uiLang, StrId::MainAiCardLoadingTitle), dictFmt_.section.Get(), kFontSection,
                                 { innerLeft, aiSecTopY, innerLeft + innerW, aiSecTopY + 20.0f },
                                 br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
                std::string effModel = cfg_.ai.effectivePrimaryModel();
                drawCenteredText(rt, dw, trFmtW(uiLang, StrId::MainAiAnalyzingFmt, utf8ToWide(effModel.empty() ? "AI" : effModel)),
                                 dictFmt_.sentZh.Get(), kFontDef,
                                 { innerLeft, aiSecTopY + 24.0f, innerLeft + innerW, aiSecTopY + 46.0f },
                                 br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
            } else if (showEncounters) {
                const bool anySent = [&]() {
                    for (const auto& e : wordEncounters_) if (e.sentBlock.boxH > 4.0f) return true;
                    return false;
                }();
                StrId hdrId = hasAnyAiEncounter
                    ? (anySent ? StrId::MainAiWordHeader : StrId::PopupAiContextHeader)
                    : StrId::MainCapturedContext;
                std::wstring hdrLbl = trW(uiLang, hdrId);
                float hdrW = ui::measureTextWidth(dw, dictFmt_.section.Get(), hdrLbl, 260.0f);
                drawCenteredText(rt, dw, hdrLbl, dictFmt_.section.Get(), kFontSection,
                                 { innerLeft, aiSecTopY, innerLeft + hdrW + 4.0f, aiSecTopY + 20.0f },
                                 hasAnyAiEncounter ? br.accentTxt.Get() : br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
                if (wordEncounters_.size() == 1) {
                    std::string rightMeta;
                    if (!wordEncounters_[0].providerLabel.empty()) rightMeta = wordEncounters_[0].providerLabel;
                    std::string rel = LookupHistoryStore::formatRelativeTime(wordEncounters_[0].timestampMs, nowMs, uiLang);
                    if (!rel.empty()) {
                        if (!rightMeta.empty()) rightMeta += "  \xC2\xB7  ";
                        rightMeta += rel;
                    }
                    if (!rightMeta.empty()) {
                        std::wstring pl = L"\x00B7  " + utf8ToWide(rightMeta);
                        drawCenteredText(rt, dw, pl, dictFmt_.meta.Get(), kFontMeta,
                                         { innerLeft + hdrW + 10.0f, aiSecTopY, innerLeft + innerW, aiSecTopY + 20.0f },
                                         br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
                    }
                }
                for (size_t i = 0; i < wordEncounters_.size(); ++i) {
                    auto& enc = wordEncounters_[i];
                    const auto& pl = encPlans[i];
                    enc.speakerRect = {};
                    if (pl.sepY > 0.0f) {
                        rt->DrawLine(D2D1::Point2F(innerLeft, pl.sepY), D2D1::Point2F(innerLeft + innerW, pl.sepY), br.div.Get(), 0.75f);
                    }
                    if (!pl.metaText.empty()) {
                        drawCenteredText(rt, dw, pl.metaText, dictFmt_.meta.Get(), kFontMeta,
                                         { innerLeft, pl.metaY, innerLeft + innerW, pl.metaY + 18.0f },
                                         br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
                    }
                    if (pl.ctxLay) rt->DrawTextLayout(D2D1::Point2F(innerLeft, pl.ctxY), pl.ctxLay.Get(), br.primary.Get());
                    if (enc.sentBlock.boxH > 4.0f) {
                        enc.boxX = innerLeft;
                        enc.boxY = pl.boxY;
                        const bool spkHov = (hoveredCtrl_ == CtrlEncounterSpeaker && hoveredEncounterSpeakerIdx_ == static_cast<int>(i));
                        const bool spkPulsing = speaker_.isSentencePulsing() && (activeEncounterSpeakerIdx_ == static_cast<int>(i));
                        const ui::SentenceWordHover* hovPtr = (hoveredEncounterIdx_ == static_cast<int>(i)) ? &sentenceHover_ : nullptr;
                        enc.sentBlock.draw(surf_.factory(), rt, enc.boxX, enc.boxY, innerW, kFontSentEn, kFontDef,
                                           pal, 1.0f, spkHov, spkPulsing, 0.0f, &enc.speakerRect, hovPtr);
                    }
                }
                if (showGenAiLink) {
                    generateAiBtnRect_ = { innerLeft, genLinkY, innerLeft + genLinkW, genLinkY + 26.0f };
                    if (hoveredCtrl_ == CtrlGenerateAi) {
                        drawRoundedBox(rt, generateAiBtnRect_, ui::kRadiusControl, br.accentSoft.Get());
                    }
                    drawCenteredText(rt, dw, genLinkText, dictFmt_.badge.Get(), kFontBadge, generateAiBtnRect_,
                                     br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
                }
            } else if (showAiErr) {
                drawCenteredText(rt, dw, trW(uiLang, StrId::MainAiUnavailable), dictFmt_.section.Get(), kFontSection,
                                 { innerLeft, aiSecTopY, innerLeft + innerW, aiSecTopY + 20.0f },
                                 br.warning.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
                drawCenteredText(rt, dw, utf8ToWide(ai_.errorMessage), fmtSmall_.Get(), kFontSmall,
                                 { innerLeft, aiSecTopY + 22.0f, innerLeft + innerW, aiSecTopY + 42.0f },
                                 br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
            } else if (showGenAiLink) {
                generateAiBtnRect_ = { innerLeft, genLinkY, innerLeft + genLinkW, genLinkY + 26.0f };
                if (hoveredCtrl_ == CtrlGenerateAi) {
                    drawRoundedBox(rt, generateAiBtnRect_, ui::kRadiusControl, br.accentSoft.Get());
                }
                drawCenteredText(rt, dw, genLinkText, dictFmt_.badge.Get(), kFontBadge, generateAiBtnRect_,
                                 br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        return startY + cardH + 12.0f;
    }

    // ---- SENTENCE TRANSLATION UNIFIED CARD ----
    float curY = startY + 16.0f;
    const float hdrY = curY;
    curY += 28.0f;

    ComPtr<IDWriteTextLayout> noteLay, qLay;
    DWRITE_TEXT_METRICS noteM{}, qM{};
    float sentBoxY = 0.0f, noteY = 0.0f, qY = 0.0f;

    if (aiLoading_) {
        std::wstring qw = utf8ToWide(currentQuery_);
        dw->CreateTextLayout(qw.c_str(), static_cast<UINT32>(qw.size()), dictFmt_.sentZh.Get(), innerW, 240.0f, &qLay);
        if (qLay) qLay->GetMetrics(&qM);
        qY = curY;
        curY += std::max(22.0f, qM.height) + 36.0f;
    } else if (hasAi_ && ai_.ok) {
        if (sentenceBlock_.boxH > 0.0f) {
            sentBoxY = curY;
            curY += sentenceBlock_.boxH;
        }
        if (!ai_.contextMeaning.empty()) {
            std::wstring cw = trW(uiLang, StrId::MainNotePrefix) + utf8ToWide(ai_.contextMeaning);
            dw->CreateTextLayout(cw.c_str(), static_cast<UINT32>(cw.size()), dictFmt_.sentZh.Get(), innerW, 300.0f, &noteLay);
            if (noteLay) noteLay->GetMetrics(&noteM);
            curY += 12.0f;
            noteY = curY;
            curY += std::max(20.0f, noteM.height);
        }
    } else {
        std::wstring qw = utf8ToWide(currentQuery_);
        dw->CreateTextLayout(qw.c_str(), static_cast<UINT32>(qw.size()), dictFmt_.sentZh.Get(), innerW, 240.0f, &qLay);
        if (qLay) qLay->GetMetrics(&qM);
        qY = curY;
        curY += std::max(22.0f, qM.height) + 34.0f;
    }

    const float cardH = (curY - startY) + 18.0f;
    drawRoundedBox(rt, { cardLeft, startY, cardLeft + contentW, startY + cardH },
                   ui::kRadiusCard, br.surface.Get(), br.border.Get());

    std::wstring hdrLbl = trW(uiLang, StrId::MainAiSentenceHeader);
    float hdrW = ui::measureTextWidth(dw, dictFmt_.section.Get(), hdrLbl, 240.0f);
    drawCenteredText(rt, dw, hdrLbl, dictFmt_.section.Get(), kFontSection,
                     { innerLeft, hdrY, innerLeft + hdrW + 4.0f, hdrY + 24.0f },
                     br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);

    float afterHdrX = innerLeft + hdrW + 8.0f;
    if (hasAi_ && ai_.ok && !ai_.providerLabel.empty()) {
        std::wstring pl = L"\x00B7  " + utf8ToWide(ai_.providerLabel);
        float pw = std::min(220.0f, ui::measureTextWidth(dw, dictFmt_.meta.Get(), pl, 220.0f) + 4.0f);
        drawCenteredText(rt, dw, pl, dictFmt_.meta.Get(), kFontMeta,
                         { afterHdrX, hdrY, afterHdrX + pw, hdrY + 24.0f },
                         br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
        afterHdrX += pw + 6.0f;
    }

    if (hasAi_ && ai_.ok) {
        copyResultRect_ = { afterHdrX, hdrY, afterHdrX + 24.0f, hdrY + 24.0f };
        drawCopyGlyph(rt, copyResultRect_, hoveredCtrl_ == CtrlCopyResult, copiedToast_, br);
    }

    if (aiLoading_) {
        if (qLay) rt->DrawTextLayout(D2D1::Point2F(innerLeft, qY), qLay.Get(), br.primary.Get());
        std::string effModel = cfg_.ai.effectivePrimaryModel();
        drawCenteredText(rt, dw, trFmtW(uiLang, StrId::MainAiAnalyzingFmt, utf8ToWide(effModel.empty() ? "AI" : effModel)),
                         dictFmt_.meta.Get(), kFontMeta,
                         { innerLeft, qY + std::max(22.0f, qM.height) + 10.0f, innerLeft + innerW, qY + std::max(22.0f, qM.height) + 32.0f },
                         br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
    } else if (hasAi_ && ai_.ok) {
        if (sentenceBlock_.boxH > 0.0f) {
            sentenceBoxX_ = innerLeft;
            sentenceBoxY_ = sentBoxY;
            sentenceBlock_.draw(surf_.factory(), rt, sentenceBoxX_, sentenceBoxY_, innerW, kFontSentEn, kFontDef,
                                pal, 1.0f, hoveredCtrl_ == CtrlSentSpeaker, speaker_.isSentencePulsing(), 0.0f, &sentSpeakerRect_,
                                &sentenceHover_);
        }
        if (noteLay) rt->DrawTextLayout(D2D1::Point2F(innerLeft, noteY), noteLay.Get(), br.sec.Get());
    } else {
        if (qLay) rt->DrawTextLayout(D2D1::Point2F(innerLeft, qY), qLay.Get(), br.primary.Get());
        const float msgY = qY + std::max(22.0f, qM.height) + 8.0f;
        if (hasAi_ && !ai_.ok && !ai_.errorMessage.empty()) {
            drawCenteredText(rt, dw, utf8ToWide(ai_.errorMessage), dictFmt_.meta.Get(), kFontMeta,
                             { innerLeft, msgY, innerLeft + innerW, msgY + 22.0f },
                             br.warning.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
        } else if (selectedHistoryId_ != 0 && isAiEffectivelyConfigured(cfg_) && cbs_.onAiQuery) {
            std::wstring genText = L"\x2728  " + trW(uiLang, StrId::MainGenerateAiBtn);
            float genW = ui::measureTextWidth(dw, dictFmt_.badge.Get(), genText, 260.0f) + 16.0f;
            generateAiBtnRect_ = { innerLeft, msgY - 2.0f, innerLeft + genW, msgY + 24.0f };
            if (hoveredCtrl_ == CtrlGenerateAi) {
                drawRoundedBox(rt, generateAiBtnRect_, ui::kRadiusControl, br.accentSoft.Get());
            }
            drawCenteredText(rt, dw, genText, dictFmt_.badge.Get(), kFontBadge, generateAiBtnRect_,
                             br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            drawCenteredText(rt, dw, trW(uiLang, StrId::MainSentencePressEnter), dictFmt_.meta.Get(), kFontMeta,
                             { innerLeft, msgY, innerLeft + innerW, msgY + 22.0f },
                             br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
        }
    }

    return startY + cardH + 12.0f;
}

void MainWindow::drawStatusBar(ID2D1RenderTarget* rt, const ui::UiPalette&, const ui::UiBrushes& br,
                               UiLang uiLang, float topY, float W, float H) {
    IDWriteFactory* dw = surf_.dwrite();
    rt->FillRectangle(D2D1::RectF(0.0f, topY, W, H), br.sidebar.Get());
    rt->DrawLine(D2D1::Point2F(0.0f, topY), D2D1::Point2F(W, topY), br.div.Get(), 1.0f);

    float midY = (topY + H) * 0.5f;
    ID2D1Brush* dotBr = !cfg_.enabled ? br.muted.Get()
                        : ((aiReady_ || !isAiEffectivelyConfigured(cfg_)) ? br.success.Get() : br.warning.Get());
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kPadX + 4.0f, midY), 3.5f, 3.5f), dotBr);

    std::wstring status = formatHoverPillText() + L"   \x00B7   " +
        trFmtW(uiLang, StrId::MainStatusDictFmt,
               ui::formatNumberWithCommas(totalDictEntries_), utf8ToWide(aiStatusText_));
    drawCenteredText(rt, dw, status, dictFmt_.meta.Get(), kFontMeta,
                     { kPadX + 15.0f, topY, W - kPadX, H }, br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
}

} // namespace hoverdict
