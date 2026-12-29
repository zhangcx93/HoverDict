#include "ui/win/main_window.h"
#include "ai/ai_client.h"
#include "audio/tts_lang.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ui/dict_sense_match.h"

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

void drawCopyGlyph(ID2D1RenderTarget* rt, const RectF& r, bool hovered, bool copied, const ui::UiBrushes& br) {
    if (!rt || r.empty()) return;
    if (copied || hovered) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), ui::kRadiusControl, ui::kRadiusControl);
        rt->FillRoundedRectangle(rr, copied ? br.successSoft.Get() : br.ctrlHover.Get());
    }
    float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
    if (copied) {
        ID2D1Brush* fg = br.success.Get();
        rt->DrawLine(D2D1::Point2F(cx - 4.2f, cy + 0.2f), D2D1::Point2F(cx - 1.2f, cy + 3.2f), fg, 1.6f);
        rt->DrawLine(D2D1::Point2F(cx - 1.2f, cy + 3.2f), D2D1::Point2F(cx + 4.4f, cy - 3.2f), fg, 1.6f);
        return;
    }
    ID2D1Brush* fg = hovered ? br.accentTxt.Get() : br.muted.Get();
    D2D1_ROUNDED_RECT backR = D2D1::RoundedRect(D2D1::RectF(cx - 4.8f, cy - 5.2f, cx + 1.8f, cy + 2.2f), 1.4f, 1.4f);
    D2D1_ROUNDED_RECT frontR = D2D1::RoundedRect(D2D1::RectF(cx - 1.8f, cy - 2.2f, cx + 4.8f, cy + 5.2f), 1.4f, 1.4f);
    rt->DrawRoundedRectangle(backR, fg, 1.2f);
    rt->FillRoundedRectangle(frontR, hovered ? br.ctrlHover.Get() : br.surface.Get());
    rt->DrawRoundedRectangle(frontR, fg, 1.2f);
}

void drawSnipTitleGlyph(ID2D1RenderTarget* rt, const RectF& r, bool hovered, bool winActive, const ui::UiBrushes& br) {
    if (!rt || r.empty()) return;
    if (hovered) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), ui::kRadiusControl, ui::kRadiusControl);
        rt->FillRoundedRectangle(rr, br.ctrlHover.Get());
    }
    ID2D1Brush* fg = hovered ? br.accentTxt.Get() : (winActive ? br.sec.Get() : br.muted.Get());
    float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
    const float o = 5.5f, arm = 3.2f;
    for (float sx : { -1.0f, 1.0f }) {
        for (float sy : { -1.0f, 1.0f }) {
            rt->DrawLine(D2D1::Point2F(cx + sx * o, cy + sy * o), D2D1::Point2F(cx + sx * (o - arm), cy + sy * o), fg, 1.3f);
            rt->DrawLine(D2D1::Point2F(cx + sx * o, cy + sy * o), D2D1::Point2F(cx + sx * o, cy + sy * (o - arm)), fg, 1.3f);
        }
    }
}

} // namespace

void MainWindow::drawCenteredText(ID2D1RenderTarget* rt, IDWriteFactory* dw, const std::wstring& s,
                                  IDWriteTextFormat* fmt, float fontSize, const RectF& r, ID2D1Brush* br,
                                  DWRITE_TEXT_ALIGNMENT hAlign, bool ellipsisTrim) {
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

void MainWindow::drawRoundedBox(ID2D1RenderTarget* rt, const RectF& r, float rad,
                                ID2D1Brush* fill, ID2D1Brush* border, float sw) {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), rad, rad);
    if (fill) rt->FillRoundedRectangle(rr, fill);
    if (border) rt->DrawRoundedRectangle(rr, border, sw);
}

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
    if (!inDpiChange_) dpiScale_ = ui::queryWindowDpiScale(hwnd_);
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;
    chrome_.updateLayout(clientW_);

    const float sepX = clientW_ - chrome_.captionButtonsTotalWidth() - 5.0f;
    const float btnTop = (kTitleBarH - 28.0f) * 0.5f;
    settingsBtnRect_ = { sepX - 36.0f, btnTop, sepX - 6.0f, btnTop + 28.0f };
    float rightEdge = settingsBtnRect_.left;
    snipBtnRect_ = cbs_.onStartSnip ? RectF{ rightEdge - 34.0f, btnTop, rightEdge - 4.0f, btnTop + 28.0f } : RectF{};
    if (!snipBtnRect_.empty()) rightEdge = snipBtnRect_.left;
    captionBtnRect_ = cbs_.onToggleLiveCaption ? RectF{ rightEdge - 34.0f, btnTop, rightEdge - 4.0f, btnTop + 28.0f } : RectF{};
    if (!captionBtnRect_.empty()) rightEdge = captionBtnRect_.left;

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
    if (std::fabs(clientW_ - lastContentLayoutW_) > 0.5f) {
        rebuildContentLayouts();
    }
}

void MainWindow::rebuildContentLayouts() {
    lastContentLayoutW_ = clientW_;
    senseBlock_.clear();
    sentenceBlock_.clear();
    wordEncounters_.clear();
    layHeadword_.Reset();
    layTags_.Reset();
    layTypoChip_.Reset();
    layLemmaChip_.Reset();
    layPhonetic_.Reset();
    layMissingHint_.Reset();
    laySentenceQuery_.Reset();
    laySentenceNote_.Reset();
    typoChipText_.clear();
    lemmaChipText_.clear();
    headwordWidthDip_ = 0.0f;
    headwordHeightDip_ = 30.0f;
    headwordOptMidDip_ = 13.0f;
    rightTagsReserveDip_ = 0.0f;
    typoChipWidthDip_ = 0.0f;
    lemmaChipWidthDip_ = 0.0f;
    phoneticWidthDip_ = 0.0f;
    phoneticOptMidDip_ = 10.0f;
    sentenceQueryHeightDip_ = 22.0f;
    sentenceNoteHeightDip_ = 20.0f;
    hoveredEncounterIdx_ = -1;
    hoveredEncounterSpeakerIdx_ = -1;
    sentenceHover_ = {};

    IDWriteFactory* dw = surf_.dwrite();
    if (!dw || !hasDisplay_) return;
    const UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    const float contentW = std::max(280.0f, clientW_ - kPadX * 2.0f);
    const float innerW = std::max(220.0f, contentW - 40.0f);

    if (displayIsSentence_) {
        if (!aiLoading_ && hasAi_ && ai_.ok) {
            HighlightedText src = ai_.sentence.text.empty() ? HighlightedText{ currentQuery_, {} } : ai_.sentence;
            sentenceBlock_.build(dw, src, ai_.translation,
                                 dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                                 kFontSentEn, 21.5f, kLineBody, innerW, 24.0f, 10.0f, 4.0f, ai_.alignments);
            if (!ai_.contextMeaning.empty()) {
                std::wstring cw = trW(uiLang, StrId::MainNotePrefix) + utf8ToWide(ai_.contextMeaning);
                dw->CreateTextLayout(cw.c_str(), static_cast<UINT32>(cw.size()), dictFmt_.sentZh.Get(), innerW, 300.0f, &laySentenceNote_);
                DWRITE_TEXT_METRICS nm{};
                if (laySentenceNote_ && SUCCEEDED(laySentenceNote_->GetMetrics(&nm))) {
                    sentenceNoteHeightDip_ = std::max(20.0f, nm.height);
                }
            }
        } else {
            std::wstring qw = utf8ToWide(currentQuery_);
            dw->CreateTextLayout(qw.c_str(), static_cast<UINT32>(qw.size()), dictFmt_.sentZh.Get(), innerW, 240.0f, &laySentenceQuery_);
            DWRITE_TEXT_METRICS qm{};
            if (laySentenceQuery_ && SUCCEEDED(laySentenceQuery_->GetMetrics(&qm))) {
                sentenceQueryHeightDip_ = std::max(22.0f, qm.height);
            }
        }
        return;
    }

    const std::string hwUtf8 = !dict_.headword.empty() ? dict_.headword : currentQuery_;
    std::wstring hw = utf8ToWide(hwUtf8);
    dw->CreateTextLayout(hw.c_str(), static_cast<UINT32>(hw.size()), dictFmt_.headword.Get(),
                         std::max(120.0f, innerW - 140.0f), 44.0f, &layHeadword_);
    if (layHeadword_) {
        DWRITE_TEXT_METRICS hwm{};
        layHeadword_->GetMetrics(&hwm);
        headwordWidthDip_ = hwm.width;
        headwordHeightDip_ = std::max(30.0f, hwm.height);
        headwordOptMidDip_ = ui::getOpticalMidOffset(layHeadword_.Get(), kFontHeadword, 0.34f);
    }

    if (dict_.found && !dict_.tags.empty()) {
        std::wstring tg = utf8ToWide(dict_.tags);
        dw->CreateTextLayout(tg.c_str(), static_cast<UINT32>(tg.size()), dictFmt_.badge.Get(), 200.0f, 22.0f, &layTags_);
        if (layTags_) {
            DWRITE_TEXT_METRICS tgm{};
            layTags_->GetMetrics(&tgm);
            rightTagsReserveDip_ = std::ceil(tgm.width) + 24.0f;
        }
    }
    if (!dict_.typoOriginal.empty() && toLowerUtf8(dict_.typoOriginal) != toLowerUtf8(hwUtf8)) {
        typoChipText_ = trFmtW(uiLang, StrId::PopupTypoChipFmt, utf8ToWide(dict_.typoOriginal));
        dw->CreateTextLayout(typoChipText_.c_str(), static_cast<UINT32>(typoChipText_.size()),
                             dictFmt_.badge.Get(), 240.0f, 22.0f, &layTypoChip_);
        if (layTypoChip_) typoChipWidthDip_ = ui::measureLemmaChipWidth(layTypoChip_.Get());
    }
    if (!dict_.lemma.empty() && toLowerUtf8(dict_.lemma) != toLowerUtf8(hwUtf8)) {
        lemmaChipText_ = utf8ToWide(dict_.lemma);
        dw->CreateTextLayout(lemmaChipText_.c_str(), static_cast<UINT32>(lemmaChipText_.size()),
                             dictFmt_.badge.Get(), 200.0f, 22.0f, &layLemmaChip_);
        if (layLemmaChip_) lemmaChipWidthDip_ = ui::measureLemmaChipWidth(layLemmaChip_.Get());
    }
    std::string dispPh = formatPhoneticForDisplay(hwUtf8, dict_.phonetic);
    if (!dispPh.empty()) {
        std::wstring ph = utf8ToWide(dispPh);
        dw->CreateTextLayout(ph.c_str(), static_cast<UINT32>(ph.size()), dictFmt_.phonetic.Get(),
                             std::max(100.0f, innerW - 120.0f), 24.0f, &layPhonetic_);
        if (layPhonetic_) {
            ui::applyEllipsisTrimming(dw, dictFmt_.phonetic.Get(), layPhonetic_.Get());
            DWRITE_TEXT_METRICS pm{};
            layPhonetic_->GetMetrics(&pm);
            phoneticWidthDip_ = pm.width;
            phoneticOptMidDip_ = ui::getOpticalMidOffset(layPhonetic_.Get(), kFontPhonetic, 0.34f);
        }
    }

    if (dict_.found || !dict_.senses.empty() || !dict_.enSenses.empty() || !dict_.rawFallback.empty() || !dict_.dictBlocks.empty()) {
        ui::DictCardModel model = ui::buildDictCardModel(
            dict_, cfg_.targetLanguage, uiLang, {}, ui::DictCollapsePolicy::FullExpand);
        const AiExplainResult* matchAi = (hasAi_ && ai_.ok) ? &ai_ : nullptr;
        if (!matchAi) {
            for (const auto& ce : currentContexts_) {
                if (ce.hasAi && ce.ai.ok) { matchAi = &ce.ai; break; }
            }
        }
        if (matchAi) {
            ui::applyAiSenseMatchesToCardModel(model, dict_, *matchAi, cfg_.targetLanguage);
        }
        senseBlock_.buildFromModel(dw, model,
                                   dictFmt_.badge.Get(), dictFmt_.def.Get(), dictFmt_.meta.Get(),
                                   innerW, 10.0f, 6.0f, kLineBody, 26.0f, 52.0f, 12.0f);
    }
    if (senseBlock_.empty() && !(!dict_.found && hasAi_ && ai_.ok)) {
        std::wstring hint = trW(uiLang, aiLoading_ ? StrId::MainWordMissingLoading : StrId::PopupNotFound);
        dw->CreateTextLayout(hint.c_str(), static_cast<UINT32>(hint.size()), dictFmt_.sentZh.Get(),
                             innerW - 20.0f, 48.0f, &layMissingHint_);
    }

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
            el.sourceLang = ce.ai.sourceLang;
            el.hasTranslation = !ce.ai.translation.text.empty();
            if (!el.contextMeaning.empty()) {
                std::wstring cw = utf8ToWide(el.contextMeaning);
                dw->CreateTextLayout(cw.c_str(), static_cast<UINT32>(cw.size()), dictFmt_.sentZh.Get(), innerW, 400.0f, &el.ctxLay);
                DWRITE_TEXT_METRICS cm{};
                if (el.ctxLay && SUCCEEDED(el.ctxLay->GetMetrics(&cm))) el.ctxHeightDip = cm.height;
            }
            if (ce.ai.hasSentence()) {
                el.sentBlock.build(dw, ce.ai.sentence, ce.ai.translation,
                                   dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                                   kFontSentEn, 21.5f, kLineBody, innerW, 24.0f, 10.0f, 4.0f, ce.ai.alignments);
                el.speakText = !ce.ai.sentence.text.empty() ? ce.ai.sentence.text : ce.sourceSentence;
            }
        } else if (!ce.sourceSentence.empty()) {
            HighlightedText srcOnly = highlightWordInSentence(ce.sourceSentence, hwUtf8);
            el.sentBlock.build(dw, srcOnly, {},
                               dictFmt_.sentEn.Get(), dictFmt_.def.Get(),
                               kFontSentEn, 21.5f, kLineBody, innerW, 24.0f, 10.0f, 4.0f, {});
            el.speakText = ce.sourceSentence;
        }
        if (el.sourceLang.empty() && !el.speakText.empty()) {
            el.sourceLang = inferContextualSourceLanguage(hwUtf8, el.speakText, dict_.phonetic, cfg_.sourceLanguages);
        }
        if (!el.contextMeaning.empty() || el.sentBlock.boxH > 4.0f) {
            wordEncounters_.push_back(std::move(el));
        }
    }
}

void MainWindow::renderToDC(HDC targetDc, const RECT* clipPx) {
    if (!hwnd_ || !targetDc) return;
    if (!surf_.rt() && !initD2D()) return;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left, hPx = rc.bottom - rc.top;
    const bool hadFullBackBuffer = (surf_.backBuffer().width() == wPx && surf_.backBuffer().height() == hPx &&
                                    surf_.rt() != nullptr);
    if (wPx <= 0 || hPx <= 0 || !surf_.beginDraw(wPx, hPx, dpiScale_, false, nullptr, true)) return;

    ID2D1RenderTarget* rt = surf_.rt();
    IDWriteFactory* dw = surf_.dwrite();
    const auto pal = ui::getPalette(dark_);
    const UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    const float W = clientW_, H = clientH_;
    const float bodyTop = currentBodyTopY();
    const float bodyBottom = std::max(bodyTop + 40.0f, H - kStatusBarH);
    const float contentW = std::max(280.0f, W - kPadX * 2.0f);
    if (copiedToast_ && GetTickCount64() > copiedToastEndTick_) copiedToast_ = false;

    const float sc = std::max(1.0f, dpiScale_);
    const bool usePartialClip = hadFullBackBuffer && clipPx != nullptr &&
        clipPx->right > clipPx->left && clipPx->bottom > clipPx->top &&
        (clipPx->left > 0 || clipPx->top > 0 || clipPx->right < wPx || clipPx->bottom < hPx);
    if (usePartialClip) {
        rt->PushAxisAlignedClip(
            D2D1::RectF(static_cast<float>(clipPx->left) / sc, static_cast<float>(clipPx->top) / sc,
                        static_cast<float>(clipPx->right) / sc, static_cast<float>(clipPx->bottom) / sc),
            D2D1_ANTIALIAS_MODE_ALIASED);
    }

    rt->Clear(pal.canvasBg);
    const ui::UiBrushes& br = surf_.brushes(pal, dark_);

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
        targetHistoryScrollX_ = 0.0f;
        historyMaxScrollX_ = 0.0f;
    }
    rt->DrawLine(D2D1::Point2F(0.0f, bodyTop), D2D1::Point2F(W, bodyTop), br.div.Get(), 1.0f);

    // ---- 4) FULL-WIDTH SCROLLABLE DETAIL PANE ----
    rt->PushAxisAlignedClip(D2D1::RectF(0.0f, bodyTop + 1.0f, W, bodyBottom), D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -scrollY_));

    lemmaChipRect_ = wordSpeakerRect_ = copyResultRect_ = sentSpeakerRect_ =
        setupGuideBtnRect_ = adminGameBtnRect_ = generateAiBtnRect_ = {};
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

    if (elevatedGameDetected_ && !platform::win32::isCurrentProcessElevated() &&
        !platform::win32::hasCurrentProcessUiAccess() && cbs_.onEnableAdminMode) {
        ui::VStack bannerStack(kPadX, y, contentW, ui::kSpaceMD);
        std::wstring bTitle = trW(uiLang, StrId::MainAdminGameBannerTitle);
        std::wstring bBtn = trW(uiLang, StrId::MainEnableAdminBtn);
        float btnW = std::max(88.0f, ui::measureTextWidth(dw, dictFmt_.badge.Get(), bBtn, 160.0f) + 24.0f);

        ui::CardBuilder card(bannerStack, 16.0f, 11.0f, 4.0f);
        RectF rowR = card.body().take(30.0f);
        drawRoundedBox(rt, card.finish(), ui::kRadiusInset, br.accentSoft.Get(), br.accentBd.Get());
        ui::HStack row(rowR, 12.0f);
        adminGameBtnRect_ = row.takeRight(btnW, 28.0f, ui::VAlign::Center);
        drawCenteredText(rt, dw, bTitle, dictFmt_.section.Get(), kFontSection, row.takeRemaining(),
                         br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
        drawRoundedBox(rt, adminGameBtnRect_, ui::kRadiusControl,
                       hoveredCtrl_ == CtrlEnableAdmin ? br.accentHover.Get() : br.accent.Get());
        drawCenteredText(rt, dw, bBtn, dictFmt_.badge.Get(), kFontBadge, adminGameBtnRect_, br.onAccent.Get());
        y = bannerStack.bottom() + 14.0f;
    }

    y = hasDisplay_
        ? drawResultView(rt, pal, br, uiLang, kPadX, y, contentW)
        : drawWelcomeView(rt, pal, br, uiLang, kPadX, y, contentW);

    const float contentBottomY = y + 14.0f;
    float viewH = std::max(1.0f, bodyBottom - bodyTop);
    maxScrollY_ = std::max(0.0f, (contentBottomY - bodyTop) - viewH);
    if (scrollY_ > maxScrollY_) scrollY_ = maxScrollY_;
    if (targetScrollY_ > maxScrollY_) targetScrollY_ = maxScrollY_;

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

    if (usePartialClip) rt->PopAxisAlignedClip();
    surf_.endDrawAndBlit(targetDc, wPx, hPx);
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
        const float hwY = curY;
        const float hwMidY = hwY + headwordOptMidDip_;
        curY += headwordHeightDip_;

        const bool hasPhonetic = (layPhonetic_ != nullptr);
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
                    if (enc.ctxLay) {
                        pl.ctxY = curY;
                        curY += std::max(20.0f, enc.ctxHeightDip) + (enc.sentBlock.boxH > 4.0f ? 10.0f : 0.0f);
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

        const float chipRightLimit = cardLeft + contentW - 20.0f - rightTagsReserveDip_;

        // Draw Headword + inline Typo chip + inline Lemma chip (from cached layouts)
        if (layHeadword_) rt->DrawTextLayout(D2D1::Point2F(innerLeft, hwY), layHeadword_.Get(), br.primary.Get());
        float afterHwX = innerLeft + headwordWidthDip_ + 10.0f;
        if (layTypoChip_ && afterHwX + typoChipWidthDip_ <= chipRightLimit) {
            RectF typoR{ afterHwX, hwMidY - ui::kBadgeH * 0.5f, afterHwX + typoChipWidthDip_, hwMidY + ui::kBadgeH * 0.5f };
            ui::drawLemmaChip(surf_.factory(), rt, dw, typoR, layTypoChip_.Get(), typoChipText_, false, false, pal, dark_, 1.0f, true);
            afterHwX += typoChipWidthDip_ + 8.0f;
        }
        if (layLemmaChip_ && afterHwX + lemmaChipWidthDip_ <= chipRightLimit) {
            lemmaChipRect_ = { afterHwX, hwMidY - ui::kBadgeH * 0.5f, afterHwX + lemmaChipWidthDip_, hwMidY + ui::kBadgeH * 0.5f };
            ui::drawLemmaChip(surf_.factory(), rt, dw, lemmaChipRect_, layLemmaChip_.Get(), lemmaChipText_,
                              false, hoveredCtrl_ == CtrlLemmaChip, pal, dark_);
            afterHwX += lemmaChipWidthDip_ + 8.0f;
        }
        if (layTags_) {
            ui::drawRightAlignedPill(rt, layTags_.Get(), kFontBadge, cardLeft + contentW - 20.0f, hwMidY, 20.0f, 7.0f,
                                     pal.tagBg, pal.tagBorder, br.muted.Get());
        }

        // Merged inline Speaker + Copy icons (beside phonetic, or beside headword when no phonetic)
        auto drawWordTools = [&](float toolX, float midY) {
            wordSpeakerRect_ = { toolX, midY - 12.0f, toolX + 24.0f, midY + 12.0f };
            copyResultRect_ = { wordSpeakerRect_.right + 3.0f, midY - 12.0f, wordSpeakerRect_.right + 27.0f, midY + 12.0f };
            ui::drawSpeakerGlyph(surf_.factory(), rt, wordSpeakerRect_, hoveredCtrl_ == CtrlWordSpeaker,
                                 speaker_.isWordPulsing(), speakPulse_, pal);
            drawCopyGlyph(rt, copyResultRect_, hoveredCtrl_ == CtrlCopyResult, copiedToast_, br);
        };
        if (hasPhonetic) {
            const float phMidY = subRowY + phoneticOptMidDip_;
            rt->DrawTextLayout(D2D1::Point2F(innerLeft, subRowY), layPhonetic_.Get(), br.muted.Get());
            const float toolX = std::min(innerLeft + phoneticWidthDip_ + 8.0f, cardLeft + contentW - 76.0f);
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

        if (hasSenses) {
            senseBlock_.draw(rt, innerLeft, defStartY, kFontBadge, kFontDef, kPosPillH, 26.0f, 12.0f, dark_, pal, -1);
        } else if (!wordMissingReplacedByAi && layMissingHint_) {
            ui::drawStatusDotHint(rt, innerLeft, defStartY, layMissingHint_.Get(), kFontDef, 4.0f, 15.0f,
                                  aiLoading_ ? pal.accent : pal.textMuted, br.muted.Get());
        }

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
                    if (enc.ctxLay) rt->DrawTextLayout(D2D1::Point2F(innerLeft, pl.ctxY), enc.ctxLay.Get(), br.primary.Get());
                    if (enc.sentBlock.boxH > 4.0f) {
                        enc.boxX = innerLeft;
                        enc.boxY = pl.boxY;
                        const bool spkHov = (hoveredCtrl_ == CtrlEncounterSpeaker && hoveredEncounterSpeakerIdx_ == static_cast<int>(i));
                        const bool spkPulsing = speaker_.isSentencePulsing() && (activeEncounterSpeakerIdx_ == static_cast<int>(i));
                        const ui::SentenceWordHover* hovPtr = (hoveredEncounterIdx_ == static_cast<int>(i)) ? &sentenceHover_ : nullptr;
                        enc.sentBlock.draw(surf_.factory(), rt, enc.boxX, enc.boxY, innerW, kFontSentEn, kFontDef,
                                           pal, 1.0f, spkHov, spkPulsing, speakPulse_, &enc.speakerRect, hovPtr);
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

    float sentBoxY = 0.0f, noteY = 0.0f, qY = 0.0f;
    if (aiLoading_) {
        qY = curY;
        curY += sentenceQueryHeightDip_ + 36.0f;
    } else if (hasAi_ && ai_.ok) {
        if (sentenceBlock_.boxH > 0.0f) {
            sentBoxY = curY;
            curY += sentenceBlock_.boxH;
        }
        if (laySentenceNote_) {
            curY += 12.0f;
            noteY = curY;
            curY += sentenceNoteHeightDip_;
        }
    } else {
        qY = curY;
        curY += sentenceQueryHeightDip_ + 34.0f;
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
        if (laySentenceQuery_) rt->DrawTextLayout(D2D1::Point2F(innerLeft, qY), laySentenceQuery_.Get(), br.primary.Get());
        std::string effModel = cfg_.ai.effectivePrimaryModel();
        drawCenteredText(rt, dw, trFmtW(uiLang, StrId::MainAiAnalyzingFmt, utf8ToWide(effModel.empty() ? "AI" : effModel)),
                         dictFmt_.meta.Get(), kFontMeta,
                         { innerLeft, qY + sentenceQueryHeightDip_ + 10.0f, innerLeft + innerW, qY + sentenceQueryHeightDip_ + 32.0f },
                         br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
    } else if (hasAi_ && ai_.ok) {
        if (sentenceBlock_.boxH > 0.0f) {
            sentenceBoxX_ = innerLeft;
            sentenceBoxY_ = sentBoxY;
            sentenceBlock_.draw(surf_.factory(), rt, sentenceBoxX_, sentenceBoxY_, innerW, kFontSentEn, kFontDef,
                                pal, 1.0f, hoveredCtrl_ == CtrlSentSpeaker, speaker_.isSentencePulsing(), speakPulse_,
                                &sentSpeakerRect_, &sentenceHover_);
        }
        if (laySentenceNote_) rt->DrawTextLayout(D2D1::Point2F(innerLeft, noteY), laySentenceNote_.Get(), br.sec.Get());
    } else {
        if (laySentenceQuery_) rt->DrawTextLayout(D2D1::Point2F(innerLeft, qY), laySentenceQuery_.Get(), br.primary.Get());
        const float msgY = qY + sentenceQueryHeightDip_ + 8.0f;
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

} // namespace hoverdict
