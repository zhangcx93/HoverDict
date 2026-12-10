#include "ui/win/main_window.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr float kTitleBarH = ui::kTitleBarH;
constexpr float kHeaderH = 96.0f;
constexpr float kPadX = ui::kSpace2XL;
constexpr float kFontTitle = 14.0f, kFontHeadword = 26.0f, kFontPhonetic = 13.5f;
constexpr float kFontBadge = 11.0f, kFontMeta = 11.5f, kFontDef = 14.0f;
constexpr float kFontSection = 12.0f, kFontSentEn = 14.0f, kFontSmall = 12.5f;
constexpr float kLineBody = 22.0f, kLineSentEn = 21.5f, kPosPillH = 19.0f;

float measureW(IDWriteFactory* dw, const std::wstring& s, IDWriteTextFormat* fmt, float maxW = 360.0f) {
    if (!dw || !fmt || s.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> tl;
    if (SUCCEEDED(dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, maxW, 32.0f, &tl)) && tl) {
        DWRITE_TEXT_METRICS tm{};
        tl->GetMetrics(&tm);
        return std::ceil(tm.width);
    }
    return 0.0f;
}

void drawCenteredText(ID2D1RenderTarget* rt, IDWriteFactory* dw, const std::wstring& s,
                      IDWriteTextFormat* fmt, float fontSize, const RectF& r, ID2D1Brush* br,
                      DWRITE_TEXT_ALIGNMENT hAlign = DWRITE_TEXT_ALIGNMENT_CENTER) {
    if (!rt || !dw || !fmt || s.empty() || r.width() <= 0.5f) return;
    ComPtr<IDWriteTextLayout> tl;
    if (FAILED(dw->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt,
                                    std::max(1.0f, r.width()), std::max(fontSize + 8.0f, r.height()), &tl)) || !tl) return;
    tl->SetTextAlignment(hAlign);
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

} // namespace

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
    const float contentW = std::max(260.0f, W - kPadX * 2.0f);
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
                       hoveredCtrl_ == 3 ? br.ctrlHover.Get() : br.ctrl.Get(), br.border.Get());
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(hoverPillRect_.left + 12.0f,
                                                    (hoverPillRect_.top + hoverPillRect_.bottom) * 0.5f), 3.5f, 3.5f),
                        cfg_.enabled ? br.success.Get() : br.warning.Get());
        drawCenteredText(rt, dw, formatHoverPillText(), dictFmt_.badge.Get(), kFontBadge,
                         { hoverPillRect_.left + 21.0f, hoverPillRect_.top, hoverPillRect_.right - 9.0f, hoverPillRect_.bottom },
                         winActive ? br.sec.Get() : br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);

        ui::drawGearGlyph(surf_.factory(), rt, settingsBtnRect_, hoveredCtrl_ == 4, winActive, pal);
        float sepX = clientW_ - chrome_.captionButtonsTotalWidth() - 5.0f;
        rt->DrawLine(D2D1::Point2F(sepX, 12.0f), D2D1::Point2F(sepX, kTitleBarH - 12.0f), br.div.Get(), 1.0f);
        chrome_.renderCaptionButtons(hwnd_, rt, pal, dpiScale_);
    }

    // ---- 2) SEARCH BAR + SUBMIT BUTTON ----
    {
        bool focused = (GetFocus() == searchEdit_);
        drawRoundedBox(rt, searchBoxRect_, ui::kRadiusInset, br.input.Get(),
                       focused ? br.accent.Get() : br.inputBorder.Get(), focused ? 1.5f : 1.0f);
        if (!currentQuery_.empty()) {
            if (hoveredCtrl_ == 1) drawRoundedBox(rt, clearBtnRect_, ui::kRadiusControl, br.ctrlHover.Get());
            float cx = (clearBtnRect_.left + clearBtnRect_.right) * 0.5f;
            float cy = (clearBtnRect_.top + clearBtnRect_.bottom) * 0.5f;
            ID2D1Brush* xBr = (hoveredCtrl_ == 1) ? br.primary.Get() : br.muted.Get();
            rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 4.0f), D2D1::Point2F(cx + 4.0f, cy + 4.0f), xBr, 1.3f);
            rt->DrawLine(D2D1::Point2F(cx + 4.0f, cy - 4.0f), D2D1::Point2F(cx - 4.0f, cy + 4.0f), xBr, 1.3f);
        }

        drawRoundedBox(rt, translateBtnRect_, ui::kRadiusInset,
                       hoveredCtrl_ == 2 ? br.accentHover.Get() : br.accent.Get());
        std::wstring lbl = trW(uiLang, (currentQuery_.find(' ') != std::string::npos) ? StrId::Translate : StrId::Lookup);
        drawCenteredText(rt, dw, lbl, dictFmt_.section.Get(), kFontSection, translateBtnRect_, br.onAccent.Get());
        rt->DrawLine(D2D1::Point2F(0, kHeaderH), D2D1::Point2F(W, kHeaderH), br.div.Get(), 1.0f);
    }

    // ---- 3) SCROLLABLE MAIN BODY ----
    rt->PushAxisAlignedClip(D2D1::RectF(0, kHeaderH + 1.0f, W, H), D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -scrollY_));

    lemmaChipRect_ = wordSpeakerRect_ = sentSpeakerRect_ = copyAiBtnRect_ = previewBtnRect_ = setupGuideBtnRect_ = {};
    sentenceBoxX_ = sentenceBoxY_ = 0.0f;
    sampleChips_.clear();
    historyChips_.clear();

    float y = currentQuery_.empty()
        ? drawWelcomeView(rt, pal, br, uiLang, kHeaderH + 20.0f, contentW)
        : drawResultView(rt, pal, br, uiLang, kHeaderH + 20.0f, contentW);

    contentBottomY_ = y + 12.0f;
    float viewH = std::max(1.0f, H - kHeaderH);
    maxScrollY_ = std::max(0.0f, (contentBottomY_ - kHeaderH) - viewH);
    if (scrollY_ > maxScrollY_) scrollY_ = maxScrollY_;

    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->PopAxisAlignedClip();

    if (maxScrollY_ > 1.0f) {
        float trackTop = kHeaderH + 8.0f, trackH = std::max(24.0f, H - kHeaderH - 16.0f);
        float thumbH = std::max(28.0f, trackH * (viewH / (contentBottomY_ - kHeaderH)));
        float thumbY = trackTop + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        drawRoundedBox(rt, { W - 8.0f, thumbY, W - 4.0f, thumbY + thumbH }, 2.0f, br.scrollThumb.Get());
    }
    surf_.endDrawAndBlit(targetDc, wPx, hPx);
}

float MainWindow::drawWelcomeView(ID2D1RenderTarget* rt, const ui::UiPalette&, const ui::UiBrushes& br,
                                  UiLang uiLang, float startY, float contentW) {
    IDWriteFactory* dw = surf_.dwrite();
    ui::VStack page(kPadX, startY, contentW, ui::kSpaceLG);

    auto hasSrc = [&](const char* code) {
        for (const auto& s : cfg_.sourceLanguages) if (normalizeSourceLanguageCode(s) == code) return true;
        return false;
    };

    // Optional Setup Guide banner
    bool needsSetupBanner = (totalDictEntries_ == 0) ||
        (cfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal && !aiReady_ &&
         (aiStatusText_.find("No ") != std::string::npos || aiStatusText_.find("missing") != std::string::npos));
    if (needsSetupBanner && cbs_.onOpenOnboarding) {
        std::wstring bTitle = trW(uiLang, StrId::MainSetupBannerTitle);
        std::wstring bBody = trW(uiLang, StrId::MainSetupBannerBody);
        std::wstring bBtn = trW(uiLang, StrId::MainOpenSetupBtn);
        float btnW = std::max(128.0f, measureW(dw, bBtn, dictFmt_.badge.Get(), 220.0f) + 28.0f);

        ui::CardBuilder card(page, ui::kSpaceXL, ui::kSpaceLG, ui::kSpaceSM);
        ComPtr<IDWriteTextLayout> bLay;
        dw->CreateTextLayout(bBody.c_str(), static_cast<UINT32>(bBody.size()),
                             dictFmt_.meta.Get(), std::max(160.0f, card.body().width() - btnW - ui::kSpaceLG), 80.0f, &bLay);
        DWRITE_TEXT_METRICS bm{};
        if (bLay) bLay->GetMetrics(&bm);
        RectF rowR = card.body().take(std::max(38.0f, 22.0f + std::ceil(bm.height)));
        drawRoundedBox(rt, card.finish(), ui::kRadiusCard, br.accentSoft.Get(), br.accentBd.Get());

        ui::HStack row(rowR, ui::kSpaceLG);
        setupGuideBtnRect_ = row.takeRight(btnW, ui::kControlH, ui::VAlign::Center);
        auto lines = ui::layoutTwoLines(row.takeRemaining(), 18.0f, std::max(16.0f, std::ceil(bm.height)), 4.0f);
        drawCenteredText(rt, dw, bTitle, dictFmt_.section.Get(), kFontSection, lines.line1, br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
        if (bLay) rt->DrawTextLayout(D2D1::Point2F(lines.line2.left, lines.line2.top), bLay.Get(), br.sec.Get());
        drawRoundedBox(rt, setupGuideBtnRect_, ui::kRadiusControl, hoveredCtrl_ == 10 ? br.accentHover.Get() : br.accent.Get());
        drawCenteredText(rt, dw, bBtn, dictFmt_.badge.Get(), kFontBadge, setupGuideBtnRect_, br.onAccent.Get());
    }

    // System Status & Preview Card
    {
        std::wstring line1 = trFmtW(uiLang, StrId::MainStatusDictFmt,
                                    ui::formatNumberWithCommas(totalDictEntries_), utf8ToWide(aiStatusText_));
        std::wstring line2 = trFmtW(uiLang, StrId::MainStatusHoldFmt,
                                    utf8ToWide(formatShortcut(cfg_.shortcutVks)), std::to_wstring(cfg_.holdMs));
        std::wstring prevLbl = trW(uiLang, StrId::MainPreviewPopup);
        float btnW = std::max(114.0f, measureW(dw, prevLbl, dictFmt_.badge.Get(), 200.0f) + 28.0f);

        ui::CardBuilder card(page, ui::kSpaceXL, ui::kSpaceLG, ui::kSpaceSM);
        ComPtr<IDWriteTextLayout> l2Lay;
        dw->CreateTextLayout(line2.c_str(), static_cast<UINT32>(line2.size()),
                             dictFmt_.meta.Get(), std::max(160.0f, card.body().width() - btnW - ui::kSpaceLG), 80.0f, &l2Lay);
        DWRITE_TEXT_METRICS l2m{};
        if (l2Lay) l2Lay->GetMetrics(&l2m);
        float l2H = std::max(16.0f, std::ceil(l2m.height));
        RectF rowR = card.body().take(std::max(38.0f, 23.0f + l2H));
        drawRoundedBox(rt, card.finish(), ui::kRadiusCard, br.surface.Get(), br.border.Get());

        ui::HStack row(rowR, ui::kSpaceLG);
        previewBtnRect_ = row.takeRight(btnW, ui::kControlH, ui::VAlign::Center);
        auto lines = ui::layoutTwoLines(row.takeRemaining(), 18.0f, l2H, 5.0f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(lines.line1.left + 4.0f, (lines.line1.top + lines.line1.bottom) * 0.5f), 3.75f, 3.75f),
                        aiReady_ ? br.success.Get() : br.warning.Get());
        drawCenteredText(rt, dw, line1, dictFmt_.section.Get(), kFontSection,
                         { lines.line1.left + 15.0f, lines.line1.top, lines.line1.right, lines.line1.bottom },
                         br.primary.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
        if (l2Lay) rt->DrawTextLayout(D2D1::Point2F(lines.line2.left, lines.line2.top), l2Lay.Get(), br.muted.Get());

        drawRoundedBox(rt, previewBtnRect_, ui::kRadiusControl,
                       hoveredCtrl_ == 5 ? br.ctrlHover.Get() : br.ctrl.Get(),
                       hoveredCtrl_ == 5 ? br.accentBd.Get() : br.border.Get());
        drawCenteredText(rt, dw, prevLbl, dictFmt_.badge.Get(), kFontBadge, previewBtnRect_,
                         hoveredCtrl_ == 5 ? br.accentTxt.Get() : br.primary.Get());
    }

    // Interactive Hover Sandbox Card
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
        drawRoundedBox(rt, card.finish(), ui::kRadiusCard, br.surface.Get(), br.border.Get());
        drawCenteredText(rt, dw, trFmtW(uiLang, StrId::MainSandboxHeaderFmt, utf8ToWide(formatShortcut(cfg_.shortcutVks))),
                         dictFmt_.badge.Get(), kFontBadge, hdrR, br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
        for (const auto& pi : paraItems) {
            if (pi.lay) rt->DrawTextLayout(D2D1::Point2F(pi.rect.left, pi.rect.top), pi.lay.Get(), br.primary.Get());
        }
    }

    auto drawChipRow = [&](StrId titleId, const std::vector<std::string>& items, bool isHist,
                           float chipH, float padW, std::vector<ChipBtn>& outChips) {
        RectF secR = page.take(ui::kSectionH, ui::kSpaceXL);
        drawCenteredText(rt, dw, trW(uiLang, titleId), dictFmt_.badge.Get(), kFontBadge, secR, br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
        float chipY = page.nextY(ui::kSpaceSM), cx = kPadX;
        for (int i = 0; i < static_cast<int>(items.size()); ++i) {
            std::wstring ws = utf8ToWide(items[i]);
            float cw = measureW(dw, ws, fmtSmall_.Get(), 220.0f) + padW;
            if (cx > kPadX && cx + cw > kPadX + contentW) { cx = kPadX; chipY += chipH + ui::kSpaceSM; }
            RectF r{ cx, chipY, cx + cw, chipY + chipH };
            bool hov = (hoveredChipIsHist_ == isHist && hoveredChipIdx_ == i);
            ID2D1Brush* bg = isHist ? (hov ? br.ctrlHover.Get() : br.ctrl.Get())
                                    : (hov ? br.accentSoft.Get() : br.surface.Get());
            ID2D1Brush* fg = isHist ? (hov ? br.primary.Get() : br.sec.Get())
                                    : (hov ? br.accentTxt.Get() : br.primary.Get());
            drawRoundedBox(rt, r, ui::kRadiusControl, bg, hov ? br.accentBd.Get() : br.border.Get(), isHist ? 0.75f : 1.0f);
            drawCenteredText(rt, dw, ws, fmtSmall_.Get(), kFontSmall, r, fg);
            outChips.push_back({ items[i], r });
            cx += cw + ui::kSpaceSM;
        }
        page.take((chipY + chipH) - page.nextY(ui::kSpaceSM), ui::kSpaceSM);
    };

    std::vector<std::string> samples;
    if (hasSrc("en") || cfg_.sourceLanguages.empty()) samples.insert(samples.end(), { "ephemeral", "ubiquitous", "resilient" });
    if (hasSrc("zh")) samples.insert(samples.end(), { "\xE7\xA5\x9E\xE7\xBB\x8F\xE7\xBD\x91\xE7\xBB\x9C", "\xE5\xBB\xBA\xE6\xA8\xA1" });
    if (hasSrc("tr")) samples.insert(samples.end(), { "dayan\xC4\xB1kl\xC4\xB1", "\xC3\xA7\xC3\xB6z\xC3\xBCmleme" });
    if (samples.size() < 4) samples.insert(samples.end(), { "serendipity", "pragmatic" });
    drawChipRow(StrId::MainQuickExamples, samples, false, 30.0f, 24.0f, sampleChips_);

    if (!history_.empty()) {
        std::vector<std::string> hist(history_.begin(), history_.end());
        drawChipRow(StrId::MainRecent, hist, true, 28.0f, 22.0f, historyChips_);
    }
    return page.bottom() + ui::kSpaceMD;
}

float MainWindow::drawResultView(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                                 UiLang uiLang, float y, float contentW) {
    IDWriteFactory* dw = surf_.dwrite();
    const bool isSingleWord = (currentQuery_.find(' ') == std::string::npos);
    const bool hasSenses = !senseBlock_.empty();
    const bool wordMissingReplacedByAi = isSingleWord && !dict_.found && !hasSenses && hasAi_ && ai_.ok;

    // 1) Offline Dictionary Card (with LLM gap-filled phonetic / lemma / senses when missing)
    if (isSingleWord) {
        float cardTop = y, innerY = cardTop + 18.0f;
        std::string hwUtf8 = !dict_.headword.empty() ? dict_.headword : currentQuery_;
        std::wstring hw = utf8ToWide(hwUtf8);
        ComPtr<IDWriteTextLayout> hwLay;
        dw->CreateTextLayout(hw.c_str(), static_cast<UINT32>(hw.size()), dictFmt_.headword.Get(), contentW - 160.0f, 44.0f, &hwLay);
        DWRITE_TEXT_METRICS hwm{};
        if (hwLay) hwLay->GetMetrics(&hwm);
        float hwMidY = innerY + ui::getOpticalMidOffset(hwLay.Get(), kFontHeadword, 0.34f);

        std::string dispPh = formatPhoneticForDisplay(hwUtf8, dict_.phonetic);
        bool hasPhonetic = !dispPh.empty();
        float phRowY = innerY + std::max(30.0f, hwm.height) + 4.0f;
        float defStartY = hasPhonetic ? (phRowY + 28.0f) : (innerY + std::max(30.0f, hwm.height) + 12.0f);
        float defsH = hasSenses ? senseBlock_.totalH : (wordMissingReplacedByAi ? 0.0f : kLineBody);
        float cardH = wordMissingReplacedByAi ? (defStartY - cardTop + 4.0f) : ((defStartY - cardTop) + defsH + 18.0f);

        drawRoundedBox(rt, { kPadX, cardTop, kPadX + contentW, cardTop + cardH }, ui::kRadiusCard, br.surface.Get(), br.border.Get());
        if (hwLay) rt->DrawTextLayout(D2D1::Point2F(kPadX + 20.0f, innerY), hwLay.Get(), br.primary.Get());

        float afterHwX = kPadX + 20.0f + hwm.width + 10.0f;
        if (!dict_.lemma.empty() && toLowerUtf8(dict_.lemma) != toLowerUtf8(hwUtf8)) {
            std::wstring lw = utf8ToWide(dict_.lemma);
            ComPtr<IDWriteTextLayout> ll;
            dw->CreateTextLayout(lw.c_str(), static_cast<UINT32>(lw.size()), dictFmt_.badge.Get(), 220.0f, 22.0f, &ll);
            if (ll) {
                float pillW = ui::measureLemmaChipWidth(ll.Get());
                lemmaChipRect_ = { afterHwX, hwMidY - ui::kBadgeH * 0.5f, afterHwX + pillW, hwMidY + ui::kBadgeH * 0.5f };
                ui::drawLemmaChip(surf_.factory(), rt, dw, lemmaChipRect_, ll.Get(), lw, false, hoveredCtrl_ == 9, pal, dark_);
                afterHwX += pillW + 8.0f;
            }
        }

        const bool showOfflineMeta = dict_.found && (!dict_.tags.empty() || !dict_.source.empty());
        if (showOfflineMeta) {
            std::wstring tg = utf8ToWide(!dict_.tags.empty() ? dict_.tags : dict_.source);
            ComPtr<IDWriteTextLayout> tl;
            dw->CreateTextLayout(tg.c_str(), static_cast<UINT32>(tg.size()), dictFmt_.badge.Get(), 220.0f, 22.0f, &tl);
            ui::drawRightAlignedPill(rt, tl.Get(), kFontBadge, kPadX + contentW - 20.0f, hwMidY, 20.0f, 7.0f,
                                     pal.tagBg, pal.tagBorder, br.muted.Get());
        } else if (hasAi_ && ai_.ok) {
            std::wstring tg = trW(uiLang, StrId::MainWordAiBadge);
            ComPtr<IDWriteTextLayout> tl;
            dw->CreateTextLayout(tg.c_str(), static_cast<UINT32>(tg.size()), dictFmt_.badge.Get(), 100.0f, 22.0f, &tl);
            ui::drawRightAlignedPill(rt, tl.Get(), kFontBadge, kPadX + contentW - 20.0f, hwMidY, 20.0f, 7.0f,
                                     pal.accentSoft, pal.accentBorder, br.accentTxt.Get());
        }

        if (hasPhonetic) {
            std::wstring ph = utf8ToWide(dispPh);
            const float maxPhW = std::max(120.0f, contentW - 80.0f);
            ComPtr<IDWriteTextLayout> pl;
            dw->CreateTextLayout(ph.c_str(), static_cast<UINT32>(ph.size()), dictFmt_.phonetic.Get(), maxPhW, 24.0f, &pl);
            float spkX = kPadX + 20.0f, phMidY = phRowY + 10.0f;
            if (pl) {
                ComPtr<IDWriteInlineObject> ellipsis;
                if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(dictFmt_.phonetic.Get(), &ellipsis)) && ellipsis) {
                    DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                    pl->SetTrimming(&trim, ellipsis.Get());
                }
                DWRITE_TEXT_METRICS pm{};
                pl->GetMetrics(&pm);
                phMidY = phRowY + ui::getOpticalMidOffset(pl.Get(), kFontPhonetic, 0.34f);
                rt->DrawTextLayout(D2D1::Point2F(spkX, phRowY), pl.Get(), br.muted.Get());
                spkX = std::min(spkX + pm.width + 8.0f, kPadX + contentW - 44.0f);
            }
            wordSpeakerRect_ = { spkX, phMidY - 12.0f, spkX + 24.0f, phMidY + 12.0f };
        } else {
            wordSpeakerRect_ = { afterHwX, hwMidY - 12.0f, afterHwX + 24.0f, hwMidY + 12.0f };
        }
        ui::drawSpeakerGlyph(surf_.factory(), rt, wordSpeakerRect_, hoveredCtrl_ == 6, speaker_.isWordPulsing(), 0.0f, pal);

        if (hasSenses) {
            senseBlockX_ = kPadX + 20.0f;
            senseBlockY_ = defStartY;
            senseBlock_.draw(rt, senseBlockX_, senseBlockY_, 10.0f, kFontBadge, kFontDef, kPosPillH, 26.0f, 12.0f, dark_, pal, hoveredToggleBlock_);
        } else if (!wordMissingReplacedByAi) {
            std::wstring hint = trW(uiLang, aiLoading_ ? StrId::MainWordMissingLoading : StrId::MainWordMissingHint);
            ComPtr<IDWriteTextLayout> hl;
            dw->CreateTextLayout(hint.c_str(), static_cast<UINT32>(hint.size()), dictFmt_.sentZh.Get(), contentW - 56.0f, 48.0f, &hl);
            ui::drawStatusDotHint(rt, kPadX + 20.0f, defStartY, hl.Get(), kFontDef, 4.0f, 15.0f,
                                  aiLoading_ ? pal.accent : pal.textMuted, br.muted.Get());
        }
        y = cardTop + cardH + 16.0f;
    }

    // 2) AI Translation / Contextual Explanation Card
    if (!aiLoading_ && !hasAi_ && isSingleWord) return y;
    float cardTop = y, innerW = contentW - 40.0f;
    auto drawTxt = [&](const std::wstring& s, IDWriteTextFormat* fmt, const D2D1_RECT_F& r, ID2D1Brush* b) {
        rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt, r, b);
    };

    if (aiLoading_) {
        drawRoundedBox(rt, { kPadX, cardTop, kPadX + contentW, cardTop + 76.0f }, ui::kRadiusCard, br.surface.Get(), br.border.Get());
        drawTxt(trW(uiLang, StrId::MainAiCardLoadingTitle), dictFmt_.section.Get(), D2D1::RectF(kPadX + 20.0f, cardTop + 16.0f, kPadX + 300.0f, cardTop + 36.0f), br.accentTxt.Get());
        std::string effModel = cfg_.ai.effectivePrimaryModel();
        drawTxt(trFmtW(uiLang, StrId::MainAiAnalyzingFmt, utf8ToWide(effModel.empty() ? "AI" : effModel)),
                dictFmt_.sentZh.Get(), D2D1::RectF(kPadX + 20.0f, cardTop + 40.0f, kPadX + contentW - 20.0f, cardTop + 64.0f), br.muted.Get());
        return cardTop + 92.0f;
    }
    if (hasAi_ && ai_.ok) {
        ComPtr<IDWriteTextLayout> ctxLay;
        if (!ai_.contextMeaning.empty()) {
            std::wstring cw = isSingleWord ? utf8ToWide(ai_.contextMeaning)
                                           : (trW(uiLang, StrId::MainNotePrefix) + utf8ToWide(ai_.contextMeaning));
            dw->CreateTextLayout(cw.c_str(), static_cast<UINT32>(cw.size()), dictFmt_.sentZh.Get(), innerW, 300.0f, &ctxLay);
        }
        DWRITE_TEXT_METRICS ctxM{};
        if (ctxLay) ctxLay->GetMetrics(&ctxM);
        float cy = cardTop + 48.0f, ctxY = 0.0f, boxY = 0.0f;
        if (isSingleWord) {
            if (ctxLay) { ctxY = cy; cy += ctxM.height + (sentenceBlock_.boxH > 0.0f ? 12.0f : 0.0f); }
            if (sentenceBlock_.boxH > 0.0f) { boxY = cy; cy += sentenceBlock_.boxH; }
        } else {
            if (sentenceBlock_.boxH > 0.0f) { boxY = cy; cy += sentenceBlock_.boxH + (ctxLay ? 12.0f : 0.0f); }
            if (ctxLay) { ctxY = cy; cy += ctxM.height; }
        }
        float cardH = (cy - cardTop) + 18.0f;
        drawRoundedBox(rt, { kPadX, cardTop, kPadX + contentW, cardTop + cardH }, ui::kRadiusCard, br.surface.Get(), br.border.Get());

        ui::HStack hdrRow({ kPadX + 20.0f, cardTop + 14.0f, kPadX + contentW - 20.0f, cardTop + 40.0f }, 10.0f);
        std::wstring copyLbl = trW(uiLang, copiedToast_ ? StrId::Copied : StrId::Copy);
        copyAiBtnRect_ = hdrRow.takeRight(std::max(58.0f, measureW(dw, copyLbl, dictFmt_.badge.Get(), 120.0f) + 24.0f), 24.0f, ui::VAlign::Center);
        drawRoundedBox(rt, copyAiBtnRect_, ui::kRadiusControl,
                       copiedToast_ ? br.accentSoft.Get() : (hoveredCtrl_ == 8 ? br.ctrlHover.Get() : br.ctrl.Get()),
                       copiedToast_ ? br.accentBd.Get() : br.border.Get(), 0.85f);
        drawCenteredText(rt, dw, copyLbl, dictFmt_.badge.Get(), kFontBadge, copyAiBtnRect_,
                         copiedToast_ ? br.accentTxt.Get() : br.sec.Get());

        if (!ai_.providerLabel.empty()) {
            std::wstring pl = utf8ToWide(ai_.providerLabel) + L" \x00B7 " + std::to_wstring(static_cast<int>(ai_.elapsedMs)) + L"ms";
            RectF provR = hdrRow.takeRight(std::min(260.0f, measureW(dw, pl, dictFmt_.meta.Get(), 260.0f) + 2.0f), 24.0f, ui::VAlign::Center);
            drawCenteredText(rt, dw, pl, dictFmt_.meta.Get(), kFontMeta, provR, br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        drawCenteredText(rt, dw, trW(uiLang, isSingleWord ? StrId::MainAiWordHeader : StrId::MainAiSentenceHeader),
                         dictFmt_.section.Get(), kFontSection, hdrRow.takeRemaining(24.0f, ui::VAlign::Center),
                         br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);

        if (ctxLay) rt->DrawTextLayout(D2D1::Point2F(kPadX + 20.0f, ctxY), ctxLay.Get(), isSingleWord ? br.primary.Get() : br.sec.Get());
        if (sentenceBlock_.boxH > 0.0f) {
            sentenceBoxX_ = kPadX + 20.0f;
            sentenceBoxY_ = boxY;
            sentenceBlock_.draw(surf_.factory(), rt, sentenceBoxX_, sentenceBoxY_, innerW, kFontSentEn, kFontDef,
                                pal, 1.0f, hoveredCtrl_ == 7, speaker_.isSentencePulsing(), 0.0f, &sentSpeakerRect_,
                                &sentenceHover_);
        }
        return cardTop + cardH + 16.0f;
    }
    if (hasAi_ && !ai_.ok) {
        drawRoundedBox(rt, { kPadX, cardTop, kPadX + contentW, cardTop + 72.0f }, ui::kRadiusCard, br.surface.Get(), br.border.Get());
        drawTxt(trW(uiLang, StrId::MainAiUnavailable), dictFmt_.section.Get(), D2D1::RectF(kPadX + 20.0f, cardTop + 16.0f, kPadX + 320.0f, cardTop + 36.0f), br.muted.Get());
        drawTxt(utf8ToWide(ai_.errorMessage), fmtSmall_.Get(), D2D1::RectF(kPadX + 20.0f, cardTop + 40.0f, kPadX + contentW - 20.0f, cardTop + 60.0f), br.muted.Get());
        return cardTop + 88.0f;
    }
    drawTxt(trW(uiLang, StrId::MainSentencePressEnter), dictFmt_.sentZh.Get(),
            D2D1::RectF(kPadX + 4.0f, cardTop + 6.0f, kPadX + contentW, cardTop + 32.0f), br.muted.Get());
    return cardTop + 40.0f;
}

} // namespace hoverdict
