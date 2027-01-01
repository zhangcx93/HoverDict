#include "ui/win/popup_window.h"
#include "common/log.h"
#include "common/utf8.h"
#include "dict/phonetic_utils.h"
#include "ui/dict_sense_match.h"
#include "ui/theme_tokens.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr float kPadX = 18.0f, kPadTop = 16.0f, kPadBottom = 16.0f;
constexpr float kFontHeadword = 21.0f, kFontPhonetic = 12.5f, kFontBadge = 10.5f;
constexpr float kFontMeta = 11.0f, kFontDef = 13.5f, kFontSection = 11.5f;
constexpr float kFontSentEn = 13.5f, kFontSentZh = 13.5f;
constexpr float kLineDef = 21.0f, kLineSentEn = 20.5f, kLineSentZh = 21.5f;
constexpr float kPosPillH = 18.0f, kPosGap = 10.0f, kSenseRowGap = 5.0f;
constexpr float kPinBtnSize = 22.0f, kPinGap = 6.0f;

size_t countUtf8CodepointsRange(const std::string& s, size_t start) {
    size_t n = 0;
    for (size_t i = start; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

size_t advanceUtf8ByCodepoints(const std::string& s, size_t start, size_t maxCps) {
    size_t i = start, cps = 0;
    while (i < s.size() && cps < maxCps) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = ((c & 0x80u) == 0x00u) ? 1 : (((c & 0xE0u) == 0xC0u) ? 2 : (((c & 0xF0u) == 0xE0u) ? 3 : 4));
        if (i + len > s.size()) { i = s.size(); break; }
        i += len;
        ++cps;
    }
    return i;
}

} // namespace

void PopupWindow::updateParagraphHeightTarget() {
    float desiredH = std::min(placement_.maxExpandHeightDip, std::max(minHeightDip_, totalContentH_));
    animTargetH_ = desiredH;
    scroll_.syncMax(std::max(0.0f, totalContentH_ - desiredH), true);
    if (std::fabs(animTargetH_ - currentCardH_) > 0.35f) {
        streamingHeightLerp_ = true;
    }
}

bool PopupWindow::advanceParagraphReveal(float dt) {
    if (!paragraphMode_ || paraDisplayedUtf8_.size() >= paraReceivedUtf8_.size()) return false;
    const size_t remCps = countUtf8CodepointsRange(paraReceivedUtf8_, paraDisplayedUtf8_.size());
    if (remCps == 0) {
        paraDisplayedUtf8_ = paraReceivedUtf8_;
        updateParagraphBodyLayout();
        updateParagraphHeightTarget();
        return true;
    }
    const double cpsPerSec = paraStreamDone_
        ? std::max(220.0, static_cast<double>(remCps) * 16.0)
        : std::max(95.0, static_cast<double>(remCps) * 10.5);
    paraRevealBudget_ += cpsPerSec * static_cast<double>(dt);
    size_t stepCps = static_cast<size_t>(std::floor(paraRevealBudget_));
    if (stepCps == 0) return false;
    paraRevealBudget_ -= static_cast<double>(stepCps);
    stepCps = std::min(stepCps, remCps);
    size_t nextEnd = advanceUtf8ByCodepoints(paraReceivedUtf8_, paraDisplayedUtf8_.size(), stepCps);
    if (nextEnd > paraDisplayedUtf8_.size()) {
        paraDisplayedUtf8_.assign(paraReceivedUtf8_, 0, nextEnd);
        updateParagraphBodyLayout();
        updateParagraphHeightTarget();
        return true;
    }
    return false;
}

void PopupWindow::invalidateOnlineMemos() {
    senseMatchMemo_.invalidate();
    aiHeaderMemo_.invalidate();
    aiProviderMemo_.invalidate();
    aiContextMemo_.invalidate();
    aiErrorMemo_.invalidate();
}

void PopupWindow::releaseCachedLayoutsAndSurface() {
    senseBlock_.clear();
    sentenceBlock_.clear();
    layHeadword_.Reset(); layLemma_.Reset(); layPhonetic_.Reset(); layTags_.Reset(); layEmptyHint_.Reset();
    layAiHeader_.Reset(); layAiProvider_.Reset(); layContextMeaning_.Reset(); layAiError_.Reset();
    layParaTitle_.Reset(); layParaProvider_.Reset(); layParaCopy_.Reset(); layParaCopied_.Reset();
    layParaBody_.Reset(); layParaStatus_.Reset();
    scratchBrush_.Reset();
    scratchBrushRt_ = nullptr;
    invalidateOnlineMemos();
    hasPresentedFrame_ = false;
    surf_.releaseBackBuffer();
}

void PopupWindow::rebuildEmptyHintLayout() {
    layEmptyHint_.Reset();
    const float contentW = placement_.cardWidthDip - kPadX * 2.0f;
    std::wstring msg;
    if (!aiPending_ && !aiErrorText_.empty()) {
        msg = trFmtW(uiLang_, StrId::PopupAiErrorFmt, utf8ToWide(aiErrorText_));
    } else {
        StrId sid = visionFallbackPending_
            ? (aiPending_ ? StrId::PopupFallbackLoading : StrId::PopupFallbackFailed)
            : (aiPending_ ? StrId::PopupNotFoundFetching : StrId::PopupNotFound);
        msg = trW(uiLang_, sid);
    }
    surf_.dwrite()->CreateTextLayout(msg.c_str(), static_cast<UINT32>(msg.size()), dictFmt_.def.Get(),
                                     std::max(120.0f, contentW - 18.0f), 80.0f, &layEmptyHint_);
    DWRITE_TEXT_METRICS em{};
    if (layEmptyHint_) layEmptyHint_->GetMetrics(&em);
    emptyHintH_ = std::max(kLineDef, em.height);
    if (!hasOfflineContent_ && !hasAi_) {
        offlineContentH_ = totalContentH_ = emptyHintY_ + emptyHintH_ + kPadBottom;
    }
}

void PopupWindow::buildOfflineLayouts() {
    senseBlock_.clear();
    layHeadword_.Reset(); layLemma_.Reset(); layPhonetic_.Reset(); layTags_.Reset(); layEmptyHint_.Reset();
    lemmaChipRect_ = wordSpeakerBtn_ = pinBtn_ = {};
    hasOfflineContent_ = false;

    IDWriteFactory* dw = surf_.dwrite();
    const float contentW = placement_.cardWidthDip - kPadX * 2.0f;
    const float pinRight = placement_.cardWidthDip - kPadX;
    const float rightPinW = kPinBtnSize + kPinGap;
    if (visionFallbackPending_) {
        std::wstring title = trW(uiLang_, StrId::PopupFallbackTitle);
        dw->CreateTextLayout(title.c_str(), static_cast<UINT32>(title.size()), dictFmt_.headword.Get(),
                             std::max(120.0f, contentW - rightPinW), 36.0f, &layHeadword_);
        DWRITE_TEXT_METRICS hwM{};
        if (layHeadword_) layHeadword_->GetMetrics(&hwM);
        headwordRect_ = {};
        headwordMidY_ = kPadTop + ui::getOpticalMidOffset(layHeadword_.Get(), kFontHeadword, 0.34f);
        pinBtn_ = { pinRight - kPinBtnSize, headwordMidY_ - kPinBtnSize * 0.5f,
                    pinRight, headwordMidY_ + kPinBtnSize * 0.5f };
        phoneticY_ = kPadTop;
        emptyHintY_ = kPadTop + std::max(25.0f, hwM.height) + 8.0f;
        stickyHeaderH_ = emptyHintY_ - 2.0f;
        rebuildEmptyHintLayout();
        offlineContentH_ = totalContentH_ = emptyHintY_ + emptyHintH_ + kPadBottom;
        onlineStartY_ = emptyHintY_ + 2.0f;
        return;
    }

    std::wstring hw = utf8ToWide(displayedHeadword());
    if (hw.empty()) hw = L"...";

    float rightTagsW = 0.0f;
    std::string metaStr = !dict_.tags.empty() ? dict_.tags : (dict_.found ? dict_.source : "");
    if (!metaStr.empty()) {
        std::wstring tw = utf8ToWide(metaStr);
        dw->CreateTextLayout(tw.c_str(), static_cast<UINT32>(tw.size()), dictFmt_.badge.Get(), 136.0f, 20.0f, &layTags_);
        if (layTags_) { DWRITE_TEXT_METRICS tm{}; layTags_->GetMetrics(&tm); rightTagsW = tm.width + 18.0f; }
    }

    const float rightReserveW = rightPinW + rightTagsW;
    float maxHwW = std::max(120.0f, contentW - std::max(36.0f, rightReserveW + 10.0f));
    dw->CreateTextLayout(hw.c_str(), static_cast<UINT32>(hw.size()), dictFmt_.headword.Get(), maxHwW, 36.0f, &layHeadword_);
    DWRITE_TEXT_METRICS hwM{};
    if (layHeadword_) layHeadword_->GetMetrics(&hwM);

    float y = kPadTop;
    headwordRect_ = { kPadX, y, kPadX + hwM.width, y + hwM.height };
    headwordMidY_ = y + ui::getOpticalMidOffset(layHeadword_.Get(), kFontHeadword, 0.34f);
    pinBtn_ = { pinRight - kPinBtnSize, headwordMidY_ - kPinBtnSize * 0.5f,
                pinRight, headwordMidY_ + kPinBtnSize * 0.5f };

    constexpr float kLemmaPillH = ui::kBadgeH;
    float lemmaPillW = 0.0f;
    bool lemmaPlacedInline = false;
    lemmaChipWord_.clear();
    lemmaChipClickable_ = false;
    lemmaChipIsTypo_ = false;
    if (!viewingLemma_ && !dict_.typoOriginal.empty() &&
        toLowerUtf8(dict_.typoOriginal) != toLowerUtf8(displayedHeadword())) {
        lemmaChipIsTypo_ = true;
        lemmaChipWord_ = trFmtW(uiLang_, StrId::PopupTypoChipFmt, utf8ToWide(dict_.typoOriginal));
        dw->CreateTextLayout(lemmaChipWord_.c_str(), static_cast<UINT32>(lemmaChipWord_.size()),
                             dictFmt_.badge.Get(), std::max(120.0f, contentW - 44.0f), 20.0f, &layLemma_);
        if (layLemma_) lemmaPillW = ui::measureLemmaChipWidth(layLemma_.Get());
    } else {
        std::string chipWord = viewingLemma_
            ? (preLemmaDict_.headword.empty() ? preLemmaDict_.queriedWord : preLemmaDict_.headword)
            : ((!dict_.lemma.empty() && toLowerUtf8(dict_.lemma) != toLowerUtf8(dict_.headword)) ? dict_.lemma : "");
        if (!chipWord.empty()) {
            lemmaChipWord_ = utf8ToWide(chipWord);
            lemmaChipClickable_ = viewingLemma_ ||
                (onContains_ ? onContains_(chipWord) : (onLookup_ != nullptr && onLookup_(chipWord).found));
            dw->CreateTextLayout(lemmaChipWord_.c_str(), static_cast<UINT32>(lemmaChipWord_.size()),
                                 dictFmt_.badge.Get(), std::max(120.0f, contentW - 44.0f), 20.0f, &layLemma_);
            if (layLemma_) lemmaPillW = ui::measureLemmaChipWidth(layLemma_.Get());
        }
    }

    float afterHwX = headwordRect_.right + 8.0f;
    if (layLemma_ && afterHwX + lemmaPillW <= placement_.cardWidthDip - kPadX - rightReserveW - 6.0f) {
        lemmaChipRect_ = { afterHwX, headwordMidY_ - kLemmaPillH * 0.5f, afterHwX + lemmaPillW, headwordMidY_ + kLemmaPillH * 0.5f };
        lemmaPlacedInline = true;
        afterHwX = lemmaChipRect_.right + 8.0f;
    }
    y += std::max(25.0f, hwM.height);

    auto placeOverflowLemma = [&](float rowRightX, float rowMidY) {
        if (!layLemma_ || lemmaPlacedInline) return;
        float lx = rowRightX + 8.0f;
        if (lx + lemmaPillW <= placement_.cardWidthDip - kPadX) {
            lemmaChipRect_ = { lx, rowMidY - kLemmaPillH * 0.5f, lx + lemmaPillW, rowMidY + kLemmaPillH * 0.5f };
        } else {
            y += 4.0f;
            lemmaChipRect_ = { kPadX, y, kPadX + lemmaPillW, y + kLemmaPillH };
            y += kLemmaPillH;
        }
    };

    std::string dispPh = formatPhoneticForDisplay(displayedHeadword(), dict_.phonetic);
    if (!dispPh.empty()) {
        y += 3.0f;
        phoneticY_ = y;
        std::wstring ph = utf8ToWide(dispPh);
        const float maxPhW = std::max(80.0f, contentW - 34.0f);
        dw->CreateTextLayout(ph.c_str(), static_cast<UINT32>(ph.size()), dictFmt_.phonetic.Get(), maxPhW, 22.0f, &layPhonetic_);
        DWRITE_TEXT_METRICS pm{};
        if (layPhonetic_) {
            ui::applyEllipsisTrimming(dw, dictFmt_.phonetic.Get(), layPhonetic_.Get());
            layPhonetic_->GetMetrics(&pm);
        }
        float phMidY = phoneticY_ + ui::getOpticalMidOffset(layPhonetic_.Get(), kFontPhonetic, 0.34f);
        float spkLeft = std::min(kPadX + pm.width + 7.0f, placement_.cardWidthDip - kPadX - 22.0f);
        wordSpeakerBtn_ = { spkLeft, phMidY - 11.0f, spkLeft + 22.0f, phMidY + 11.0f };
        y += std::max(20.0f, pm.height);
        placeOverflowLemma(wordSpeakerBtn_.right, phMidY);
    } else {
        phoneticY_ = kPadTop;
        if (afterHwX <= placement_.cardWidthDip - kPadX - rightReserveW - 26.0f) {
            wordSpeakerBtn_ = { afterHwX, headwordMidY_ - 11.0f, afterHwX + 22.0f, headwordMidY_ + 11.0f };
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
            placeOverflowLemma(wordSpeakerBtn_.right, rowMidY);
        }
    }

    stickyHeaderH_ = y + 8.0f;
    y += 10.0f;
    ui::DictCardModel model = ui::buildDictCardModel(
        dict_, targetLang_, uiLang_, expandedBlocks_, ui::DictCollapsePolicy::CompactPopup);
    if (expandedBlocks_.size() < model.blocks.size()) expandedBlocks_.resize(model.blocks.size(), false);
    if (hasAi_ && ai_.ok) {
        ui::applyAiSenseMatchesToCardModel(model, dict_, ai_, targetLang_);
    }
    if (senseBlock_.buildFromModel(dw, model, dictFmt_.badge.Get(), dictFmt_.def.Get(), dictFmt_.meta.Get(),
                                   contentW, kPosGap, kSenseRowGap, kLineDef, 24.0f, 46.0f, 11.0f)) {
        hasOfflineContent_ = true;
        senseBlock_.offsetY(y); // Store card-local Y directly
        float endY = y + senseBlock_.totalH;
        offlineContentH_ = endY + kPadBottom;
        onlineStartY_ = endY + 12.0f;
    } else {
        hasOfflineContent_ = false;
        emptyHintY_ = y;
        rebuildEmptyHintLayout();
        offlineContentH_ = emptyHintY_ + emptyHintH_ + kPadBottom;
        onlineStartY_ = emptyHintY_ + 2.0f;
    }
    totalContentH_ = offlineContentH_;
    ++offlineLayoutVer_;
    senseMatchMemo_.reconcile(
        SenseMatchKey{ offlineLayoutVer_, hasAi_ && ai_.ok, (hasAi_ && ai_.ok) ? ai_.contextMeaning : std::string{}, targetLang_ },
        [](uint8_t&) {});
}

void PopupWindow::syncOfflineSenseMatches(bool snapImmediate) {
    if (!hasOfflineContent_ || senseBlock_.empty()) return;
    const bool curHasAi = hasAi_ && ai_.ok;
    const SenseMatchKey key{ offlineLayoutVer_, curHasAi, curHasAi ? ai_.contextMeaning : std::string{}, targetLang_ };
    if (!senseMatchMemo_.reconcile(key, [&](uint8_t&) {
            ui::DictCardModel model = ui::buildDictCardModel(
                dict_, targetLang_, uiLang_, expandedBlocks_, ui::DictCollapsePolicy::CompactPopup);
            if (curHasAi) ui::applyAiSenseMatchesToCardModel(model, dict_, ai_, targetLang_);
            senseBlock_.applySenseMatches(model, snapImmediate);
        }) && snapImmediate) {
        senseBlock_.snapReelScrollToTarget();
    }
}

void PopupWindow::buildOnlineLayouts() {
    auto reconcileLay = [&](ui::MemoCell<TextMemoKey, float>& memo, ComPtr<IDWriteTextLayout>& lay,
                            bool present, const TextMemoKey& key, IDWriteTextFormat* fmt,
                            float maxW, float maxH, float minH, const std::function<std::wstring()>& makeText) {
        if (!present) { if (lay || memo.valid()) { lay.Reset(); memo.invalidate(); } return; }
        memo.reconcile(key, [&](float& h) {
            lay.Reset();
            const std::wstring w = makeText();
            surf_.dwrite()->CreateTextLayout(w.c_str(), static_cast<UINT32>(w.size()), fmt, maxW, maxH, &lay);
            DWRITE_TEXT_METRICS m{};
            if (lay) lay->GetMetrics(&m);
            h = std::max(minH, m.height);
        });
    };

    if (!hasAi_ || !ai_.ok) {
        reconcileLay(aiHeaderMemo_, layAiHeader_, false, {}, nullptr, 0, 0, 0, {});
        reconcileLay(aiProviderMemo_, layAiProvider_, false, {}, nullptr, 0, 0, 0, {});
        reconcileLay(aiContextMemo_, layContextMeaning_, false, {}, nullptr, 0, 0, 0, {});
        sentenceBlock_.clear(); lastSentenceAlignmentCount_ = 0; sentenceSpeakerBtn_ = {}; sentenceBoxY_ = 0.0f;
        totalContentH_ = offlineContentH_;
        return;
    }

    const float contentW = placement_.cardWidthDip - kPadX * 2.0f;
    float y = onlineStartY_ + 12.0f;
    const bool hasSentenceBlock = !ai_.sentence.text.empty() || !ai_.translation.text.empty();
    const bool hasTranslation = !ai_.translation.text.empty() || (ai_.isPartial && !ai_.sentence.text.empty());

    aiHeaderY_ = y;
    reconcileLay(aiHeaderMemo_, layAiHeader_, true, TextMemoKey{ "", ui::quantizeDipKey(210.0f), uiLang_, hasTranslation },
                 dictFmt_.section.Get(), 210.0f, 20.0f, 18.0f,
                 [&]() { return trW(uiLang_, hasTranslation ? StrId::PopupAiHeader : StrId::PopupAiContextHeader); });
    aiHeaderMidY_ = aiHeaderY_ + ui::getOpticalMidOffset(layAiHeader_.Get(), kFontSection, 0.35f);
    reconcileLay(aiProviderMemo_, layAiProvider_, !ai_.providerLabel.empty(),
                 TextMemoKey{ ai_.providerLabel, ui::quantizeDipKey(180.0f), uiLang_, false },
                 dictFmt_.meta.Get(), 180.0f, 20.0f, 0.0f, [&]() { return utf8ToWide(ai_.providerLabel); });
    y += aiHeaderMemo_.value() + 8.0f;

    float ctxBottomY = y;
    reconcileLay(aiContextMemo_, layContextMeaning_, !ai_.contextMeaning.empty(),
                 TextMemoKey{ ai_.contextMeaning, ui::quantizeDipKey(contentW), uiLang_, false },
                 dictFmt_.def.Get(), contentW, 240.0f, kLineDef, [&]() { return utf8ToWide(ai_.contextMeaning); });
    if (!ai_.contextMeaning.empty()) {
        contextMeaningY_ = y;
        ctxBottomY = y + aiContextMemo_.value();
        y = ctxBottomY + (hasSentenceBlock ? 12.0f : 0.0f);
    }
    if (!hasSentenceBlock) {
        sentenceBlock_.clear(); lastSentenceAlignmentCount_ = 0; sentenceSpeakerBtn_ = {}; sentenceBoxY_ = 0.0f;
        totalContentH_ = ctxBottomY + kPadBottom;
        return;
    }

    sentenceBoxY_ = y;
    sentenceBlock_.build(surf_.dwrite(), ai_.sentence, ai_.translation, dictFmt_.sentEn.Get(), dictFmt_.sentZh.Get(),
                         kFontSentEn, kLineSentEn, kLineSentZh, contentW, 22.0f, 9.0f, 6.0f, ai_.alignments);
    lastSentenceAlignmentCount_ = sentenceBlock_.alignRanges.size();
    sentenceSpeakerBtn_ = sentenceBlock_.speakerRelRect.empty() ? RectF{}
        : RectF{ kPadX + sentenceBlock_.speakerRelRect.left, sentenceBoxY_ + sentenceBlock_.speakerRelRect.top,
                 kPadX + sentenceBlock_.speakerRelRect.right, sentenceBoxY_ + sentenceBlock_.speakerRelRect.bottom };
    totalContentH_ = sentenceBoxY_ + sentenceBlock_.boxH + kPadBottom;
}

void PopupWindow::buildAiErrorLayout() {
    const bool showLoading = hasOfflineContent_ && !hasAi_ && aiPending_;
    const bool showError = hasOfflineContent_ && !hasAi_ && !aiPending_ && !aiErrorText_.empty();
    if (!showLoading && !showError) {
        layAiError_.Reset(); aiErrorMemo_.invalidate(); aiErrorY_ = 0.0f;
        totalContentH_ = offlineContentH_;
        return;
    }
    const float contentW = placement_.cardWidthDip - kPadX * 2.0f;
    aiErrorY_ = onlineStartY_ + 10.0f;
    aiErrorMemo_.reconcile(TextMemoKey{ showLoading ? std::string{} : aiErrorText_, ui::quantizeDipKey(contentW), uiLang_, showLoading }, [&](float& h) {
        layAiError_.Reset();
        std::wstring msg = showLoading ? trW(uiLang_, StrId::PopupAiLoading)
                                       : trFmtW(uiLang_, StrId::PopupAiErrorFmt, utf8ToWide(aiErrorText_));
        surf_.dwrite()->CreateTextLayout(msg.c_str(), static_cast<UINT32>(msg.size()), dictFmt_.meta.Get(),
                                         std::max(120.0f, contentW - 16.0f), 64.0f, &layAiError_);
        DWRITE_TEXT_METRICS m{};
        if (layAiError_) layAiError_->GetMetrics(&m);
        h = std::max(16.0f, m.height);
    });
    totalContentH_ = aiErrorY_ + aiErrorMemo_.value() + kPadBottom;
}

void PopupWindow::buildParagraphLayouts() {
    layParaTitle_.Reset();
    layParaProvider_.Reset();
    layParaCopy_.Reset();
    layParaCopied_.Reset();
    paraCopyBtn_ = {};
    pinBtn_ = {};

    IDWriteFactory* dw = surf_.dwrite();
    if (!dw) return;
    const float cardW = placement_.cardWidthDip;
    float y = kPadTop - 2.0f;

    // Header: Title on left, optional Provider label + optional Copy pill + Pin button on right
    std::wstring title = trW(uiLang_, StrId::PopupParagraphTitle);
    dw->CreateTextLayout(title.c_str(), static_cast<UINT32>(title.size()), dictFmt_.section.Get(), 170.0f, 20.0f, &layParaTitle_);
    DWRITE_TEXT_METRICS tm{};
    if (layParaTitle_) layParaTitle_->GetMetrics(&tm);
    paraHeaderMidY_ = y + ui::getOpticalMidOffset(layParaTitle_.Get(), kFontSection, 0.35f);

    float rightEdge = cardW - kPadX;
    pinBtn_ = { rightEdge - kPinBtnSize, paraHeaderMidY_ - kPinBtnSize * 0.5f,
                rightEdge, paraHeaderMidY_ + kPinBtnSize * 0.5f };
    rightEdge = pinBtn_.left - kPinGap;

    if (!paraReceivedUtf8_.empty()) {
        std::wstring cpLbl = trW(uiLang_, StrId::Copy);
        dw->CreateTextLayout(cpLbl.c_str(), static_cast<UINT32>(cpLbl.size()), dictFmt_.badge.Get(), 80.0f, 18.0f, &layParaCopy_);
        std::wstring cpdLbl = trW(uiLang_, StrId::Copied);
        dw->CreateTextLayout(cpdLbl.c_str(), static_cast<UINT32>(cpdLbl.size()), dictFmt_.badge.Get(), 80.0f, 18.0f, &layParaCopied_);
        if (layParaCopy_) {
            DWRITE_TEXT_METRICS cm{};
            layParaCopy_->GetMetrics(&cm);
            float pillW = std::ceil(cm.width) + 12.0f;
            constexpr float kCopyH = 19.0f;
            paraCopyBtn_ = { rightEdge - pillW, paraHeaderMidY_ - kCopyH * 0.5f, rightEdge, paraHeaderMidY_ + kCopyH * 0.5f };
            rightEdge = paraCopyBtn_.left - 8.0f;
        }
    }

    if (!paraProviderLabel_.empty()) {
        float availProvW = rightEdge - (kPadX + tm.width + 10.0f);
        if (availProvW >= 54.0f) {
            std::wstring prov = utf8ToWide(paraProviderLabel_);
            dw->CreateTextLayout(prov.c_str(), static_cast<UINT32>(prov.size()), dictFmt_.meta.Get(), availProvW, 18.0f, &layParaProvider_);
            ui::applyEllipsisTrimming(dw, dictFmt_.meta.Get(), layParaProvider_.Get());
        }
    }

    y += std::max(20.0f, tm.height) + 10.0f;
    stickyHeaderH_ = y - 2.0f;
    paraBoxTopY_ = y;

    updateParagraphBodyLayout();
}

void PopupWindow::updateParagraphBodyLayout() {
    layParaBody_.Reset();
    layParaStatus_.Reset();
    hasParaCaret_ = false;
    paraCaretX_ = paraCaretY_ = 0.0f;

    IDWriteFactory* dw = surf_.dwrite();
    if (!dw) return;
    if (!layParaTitle_) {
        buildParagraphLayouts();
        return;
    }

    const float contentW = std::max(160.0f, placement_.cardWidthDip - kPadX * 2.0f);
    constexpr float kBoxPadX = 14.0f, kBoxPadY = 12.0f;
    const float innerW = std::max(120.0f, contentW - kBoxPadX * 2.0f);
    float innerY = kBoxPadY;

    if (!paraDisplayedUtf8_.empty()) {
        paraBodyY_ = paraBoxTopY_ + innerY;
        const bool paraBodyIsCjk = isCjkDominantUtf8(paraDisplayedUtf8_);
        std::wstring bodyW = utf8ToWide(paraDisplayedUtf8_);
        dw->CreateTextLayout(bodyW.c_str(), static_cast<UINT32>(bodyW.size()),
                             paraBodyIsCjk ? dictFmt_.sentZh.Get() : dictFmt_.sentEn.Get(),
                             innerW, 4000.0f, &layParaBody_);
        DWRITE_TEXT_METRICS bm{};
        if (layParaBody_) {
            layParaBody_->GetMetrics(&bm);
            if (!bodyW.empty()) {
                FLOAT hx = 0.0f, hy = 0.0f;
                DWRITE_HIT_TEST_METRICS hm{};
                if (SUCCEEDED(layParaBody_->HitTestTextPosition(static_cast<UINT32>(bodyW.size() - 1), TRUE, &hx, &hy, &hm))) {
                    hasParaCaret_ = true;
                    paraCaretX_ = hx + 2.0f;
                    paraCaretY_ = hy + std::max(1.0f, (hm.height - 14.5f) * 0.5f);
                }
            }
        }
        innerY += std::max(paraBodyIsCjk ? kLineSentZh : kLineSentEn, bm.height);
    }

    // Loading / empty / error status line inside box
    std::wstring statusW;
    if (paraDisplayedUtf8_.empty() && aiPending_) {
        statusW = trW(uiLang_, StrId::PopupParagraphLoading);
    } else if (!paraStatusText_.empty()) {
        statusW = paraError_
            ? trFmtW(uiLang_, StrId::PopupAiErrorFmt, utf8ToWide(paraStatusText_))
            : utf8ToWide(paraStatusText_);
    }

    if (!statusW.empty()) {
        if (!paraDisplayedUtf8_.empty()) innerY += 10.0f;
        paraStatusY_ = paraBoxTopY_ + innerY;
        dw->CreateTextLayout(statusW.c_str(), static_cast<UINT32>(statusW.size()),
                             paraDisplayedUtf8_.empty() ? dictFmt_.def.Get() : dictFmt_.meta.Get(),
                             std::max(100.0f, innerW - 16.0f), 120.0f, &layParaStatus_);
        DWRITE_TEXT_METRICS sm{};
        if (layParaStatus_) layParaStatus_->GetMetrics(&sm);
        innerY += std::max(paraDisplayedUtf8_.empty() ? kLineDef : 16.0f, sm.height);
    }

    paraBoxH_ = innerY + kBoxPadY;
    offlineContentH_ = totalContentH_ = paraBoxTopY_ + paraBoxH_ + kPadBottom;
}

void PopupWindow::renderParagraphContent(ID2D1RenderTarget* rt, IDWriteFactory* dw, const ui::UiPalette& pal,
                                         float pad, float cardTop, float cardW, float cardH,
                                         ID2D1Brush* textPrimaryBr, ID2D1Brush* textMutedBr,
                                         ID2D1Brush* accentTextBr) {
    const float scale = std::max(1.0f, placement_.dpiScale);
    const auto snapPx = [scale](float dip) { return std::round(dip * scale) / scale; };
    const float effStickyH = snapPx(stickyHeaderH_);
    const float effScrollY = scroll_.snappedDip(scale);
    const ui::UiBrushes& br = surf_.brushes(pal, dark_);

    // 1) Scrollable translated paragraph body (pixel-aligned clip strictly below the sticky top header)
    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop));
    rt->PushAxisAlignedClip(D2D1::RectF(0.0f, effStickyH, cardW, cardH), D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop - effScrollY));

    const float boxW = cardW - kPadX * 2.0f;
    D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(
        D2D1::RectF(kPadX, paraBoxTopY_, kPadX + boxW, paraBoxTopY_ + paraBoxH_),
        ui::kRadiusInset, ui::kRadiusInset);
    rt->FillRoundedRectangle(brr, br.inset.Get());
    rt->DrawRoundedRectangle(brr, br.insetBorder.Get(), 1.0f);

    const float tx = kPadX + 14.0f;
    if (layParaBody_) {
        rt->DrawTextLayout(D2D1::Point2F(tx, paraBodyY_), layParaBody_.Get(), textPrimaryBr);

        // Live pulsing streaming caret at end of streamed text while model is generating
        if (isStreamingParagraph() && hasParaCaret_ && scratchBrush_) {
            float caretAlpha = 0.45f + 0.55f * (0.5f + 0.5f * std::sin(shimmerPhase_ * 6.28318f * 1.4f));
            scratchBrush_->SetColor(ui::withAlpha(pal.accent, caretAlpha));
            float cx = tx + paraCaretX_;
            float cyTop = paraBodyY_ + paraCaretY_;
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(cx, cyTop, cx + 2.2f, cyTop + 14.5f), 1.1f, 1.1f),
                scratchBrush_.Get());
        }
    }

    if (layParaStatus_) {
        float dotPulse = aiPending_ ? (0.45f + 0.55f * (0.5f + 0.5f * std::sin(shimmerPhase_ * 6.28318f))) : 0.88f;
        D2D1_COLOR_F dotCol = aiPending_
            ? ui::withAlpha(pal.accent, dotPulse)
            : (paraError_ ? ui::withAlpha(pal.warning, 0.90f) : ui::withAlpha(pal.textMuted, 0.72f));
        float fontSz = paraDisplayedUtf8_.empty() ? kFontDef : kFontMeta;
        ui::drawStatusDotHint(rt, tx, paraStatusY_, layParaStatus_.Get(), fontSz, 3.5f, 13.0f, dotCol, textMutedBr);
    }
    rt->PopAxisAlignedClip();

    // 2) Sticky compact header (always pinned at top, matching hit-test coordinates)
    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop));
    if (layParaTitle_) {
        rt->DrawTextLayout(D2D1::Point2F(kPadX, kPadTop - 2.0f), layParaTitle_.Get(), accentTextBr);
    }
    if (!pinBtn_.empty()) {
        ui::drawPinGlyph(surf_.factory(), rt, pinBtn_, pinned_, hoverPin_, pal);
    }
    const float copyRightEdge = !pinBtn_.empty() ? (pinBtn_.left - kPinGap) : (cardW - kPadX);
    if (!paraCopyBtn_.empty()) {
        if (copiedToastActive_ && layParaCopied_) {
            ui::drawRightAlignedPill(rt, layParaCopied_.Get(), kFontBadge, copyRightEdge, paraHeaderMidY_, 19.0f, 6.0f,
                                     pal.accentSoft, pal.accentBorder, accentTextBr);
        } else if (layParaCopy_) {
            ui::drawRightAlignedPill(rt, layParaCopy_.Get(), kFontBadge, copyRightEdge, paraHeaderMidY_, 19.0f, 6.0f,
                                     hoverParaCopy_ ? pal.accentSoft : pal.tagBg,
                                     hoverParaCopy_ ? pal.accentBorder : pal.tagBorder,
                                     hoverParaCopy_ ? accentTextBr : textMutedBr);
        }
    }
    if (layParaProvider_) {
        DWRITE_TEXT_METRICS pm{};
        layParaProvider_->GetMetrics(&pm);
        float provRight = !paraCopyBtn_.empty() ? (paraCopyBtn_.left - 8.0f) : copyRightEdge;
        rt->DrawTextLayout(D2D1::Point2F(provRight - pm.width,
                                         paraHeaderMidY_ - ui::getOpticalMidOffset(layParaProvider_.Get(), kFontMeta, 0.35f)),
                           layParaProvider_.Get(), textMutedBr);
    }
}

void PopupWindow::renderFrame(bool isRetry) {
    if (!hwnd_ || !visible_) return;
    const float scale = std::max(1.0f, placement_.dpiScale);
    const int drawHPx = placement_.placedBelow
        ? std::clamp(static_cast<int>(std::ceil((currentCardH_ + placement_.shadowPadDip * 2.0f + 2.0f) * scale)),
                     1, placement_.surfaceHeightPx)
        : placement_.surfaceHeightPx;
    if (!surf_.beginDraw(placement_.surfaceWidthPx, drawHPx,
                         placement_.dpiScale, true, textRenderParams_.Get(), true, /*preserveCapacity=*/true)) {
        return;
    }

    ID2D1RenderTarget* rt = surf_.rt();
    IDWriteFactory* dw = surf_.dwrite();
    const ui::UiPalette pal = ui::getPalette(dark_);
    const ui::UiBrushes& br = surf_.brushes(pal, dark_);
    if (scratchBrushRt_ != rt || !scratchBrush_) {
        scratchBrush_.Reset();
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &scratchBrush_);
        scratchBrushRt_ = rt;
    }
    if (!scratchBrush_) return;
    auto tempBrush = [&](D2D1_COLOR_F c) -> ID2D1SolidColorBrush* {
        scratchBrush_->SetColor(c);
        return scratchBrush_.Get();
    };

    const ui::PopupBackdropSpec backdrop = ui::getPopupBackdropSpec(dark_, highContrast_, /*reduceTransparency=*/true);
    const auto toD2DCol = [](const ui::RgbaColor& c) { return D2D1::ColorF(c.r, c.g, c.b, c.a); };
    const D2D1_COLOR_F cardVeilCol = toD2DCol(backdrop.surfaceVeil);
    const auto snapPx = [scale](float dip) { return std::round(dip * scale) / scale; };
    const float pad = snapPx(placement_.shadowPadDip);
    const float cardTop = snapPx(cardTopLocalDip());
    const float cardW = snapPx(placement_.cardWidthDip);
    const float cardH = snapPx(currentCardH_);
    const float effStickyH = snapPx(stickyHeaderH_);
    const float effScrollY = scroll_.snappedDip(scale);

    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    // Soft layered ambient drop shadow
    {
        static constexpr float kLayers[4][3] = {
            { 9.0f, 5.0f, 0.15f }, { 5.5f, 3.0f, 0.23f }, { 2.5f, 1.5f, 0.34f }, { 1.0f, 0.5f, 0.44f }
        };
        for (const auto& l : kLayers) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(
                D2D1::RectF(pad - l[0], cardTop - l[0] * 0.45f + l[1],
                            pad + cardW + l[0], cardTop + cardH + l[0] + l[1]),
                ui::kRadiusCard + l[0] * 0.55f, ui::kRadiusCard + l[0] * 0.55f),
                tempBrush(ui::withAlpha(pal.shadowColor, l[2])));
        }
    }

    const D2D1_ROUNDED_RECT cardRR = D2D1::RoundedRect(
        D2D1::RectF(pad, cardTop, pad + cardW, cardTop + cardH), ui::kRadiusCard, ui::kRadiusCard);
    const D2D1_ROUNDED_RECT localCardRR = D2D1::RoundedRect(
        D2D1::RectF(0.0f, 0.0f, cardW, cardH), ui::kRadiusCard, ui::kRadiusCard);

    ID2D1Brush* textPrimaryBr = br.primary.Get();
    ID2D1Brush* textSecBr = br.sec.Get();
    ID2D1Brush* textMutedBr = br.muted.Get();
    ID2D1Brush* accentBr = br.accent.Get();
    ID2D1Brush* accentTextBr = br.accentTxt.Get();
    rt->FillRoundedRectangle(cardRR, tempBrush(cardVeilCol));

    if (paragraphMode_) {
        renderParagraphContent(rt, dw, pal, pad, cardTop, cardW, cardH,
                               textPrimaryBr, textMutedBr, accentTextBr);
    } else {
    // Scrollable body clipped on exact physical pixel boundary below sticky header
    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop));
    rt->PushAxisAlignedClip(D2D1::RectF(0.0f, effStickyH, cardW, cardH), D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop - effScrollY));

    if (hasOfflineContent_) {
        const float matchAlpha = (hasAi_ && ai_.ok) ? easeOutCubic(aiRevealProgress_) : 0.0f;
        senseBlock_.draw(rt, kPadX, 0.0f, kFontBadge, kFontDef, kPosPillH, 24.0f, 11.0f,
                         dark_, pal, hoveredToggleBlock_, matchAlpha);
    } else if (layEmptyHint_ && (!hasAi_ || !ai_.ok || replacingEmptyHint_)) {
        float hintAlpha = (hasAi_ && ai_.ok && replacingEmptyHint_) ? std::max(0.0f, 1.0f - aiRevealProgress_ * 2.4f) : 1.0f;
        float hintSlideY = (hasAi_ && ai_.ok && replacingEmptyHint_) ? snapPx(-4.0f * std::min(1.0f, aiRevealProgress_ * 2.0f)) : 0.0f;
        if (hintAlpha > 0.01f) {
            float dotPulse = aiPending_ ? (0.45f + 0.55f * (0.5f + 0.5f * std::sin(shimmerPhase_ * 6.28318f))) : 0.7f;
            ui::drawStatusDotHint(rt, kPadX, emptyHintY_ + hintSlideY, layEmptyHint_.Get(), kFontDef, 4.0f, 14.0f,
                                  aiPending_ ? ui::withAlpha(pal.accent, hintAlpha * dotPulse)
                                             : (!aiErrorText_.empty() ? ui::withAlpha(pal.warning, hintAlpha * 0.90f)
                                                                      : ui::withAlpha(pal.textMuted, hintAlpha * 0.65f)),
                                  tempBrush(ui::withAlpha(pal.textMuted, hintAlpha)));
        }
    }

    // ---- 3) AI CONTEXTUAL EXPLANATION & HIGHLIGHTED SENTENCE ----
    if (hasAi_ && ai_.ok) {
        float eased = easeOutCubic(aiRevealProgress_);
        float aiAlpha = replacingEmptyHint_
            ? easeOutCubic(std::max(0.0f, std::min(1.0f, (aiRevealProgress_ - 0.14f) / 0.86f))) : eased;
        float aiSlideY = snapPx((replacingEmptyHint_ ? 6.0f : 3.0f) * (1.0f - eased));
        if (aiAlpha > 0.01f) {
            rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop - effScrollY + aiSlideY));
            rt->DrawLine(D2D1::Point2F(kPadX, onlineStartY_), D2D1::Point2F(cardW - kPadX, onlineStartY_),
                         tempBrush(ui::withAlpha(pal.divider, aiAlpha * 0.65f)), 0.75f);
            if (layAiHeader_) rt->DrawTextLayout(D2D1::Point2F(kPadX, aiHeaderY_), layAiHeader_.Get(),
                                                 aiAlpha >= 0.999f ? accentTextBr : tempBrush(ui::withAlpha(pal.accentText, aiAlpha)));
            if (layAiProvider_) {
                DWRITE_TEXT_METRICS pm{};
                layAiProvider_->GetMetrics(&pm);
                rt->DrawTextLayout(D2D1::Point2F(cardW - kPadX - pm.width,
                                                 aiHeaderMidY_ - ui::getOpticalMidOffset(layAiProvider_.Get(), kFontMeta, 0.35f)),
                                   layAiProvider_.Get(),
                                   aiAlpha >= 0.999f ? textMutedBr : tempBrush(ui::withAlpha(pal.textMuted, aiAlpha)));
            }
            if (layContextMeaning_) rt->DrawTextLayout(D2D1::Point2F(kPadX, contextMeaningY_), layContextMeaning_.Get(),
                                                       aiAlpha >= 0.999f ? textPrimaryBr : tempBrush(ui::withAlpha(pal.textPrimary, aiAlpha)));
            if (sentenceBlock_.boxH > 4.0f) {
                sentenceBlock_.draw(surf_.factory(), rt, kPadX, sentenceBoxY_, cardW - kPadX * 2.0f,
                                    kFontSentEn, kFontSentZh, pal, aiAlpha,
                                    hoverSentenceSpeaker_, speaker_.isSentencePulsing(), speakPulse_,
                                    nullptr, &sentenceHover_);
            }
        }
    } else if (hasOfflineContent_ && aiPending_ && layAiError_) {
        float dotPulse = 0.40f + 0.60f * (0.5f + 0.5f * std::sin(shimmerPhase_ * 6.28318f));
        ui::drawStatusDotHint(rt, kPadX, aiErrorY_, layAiError_.Get(), kFontMeta, 3.3f, 12.0f,
                              ui::withAlpha(pal.accent, dotPulse), textMutedBr);
    } else if (hasOfflineContent_ && !aiPending_ && layAiError_) {
        ui::drawStatusDotHint(rt, kPadX, aiErrorY_, layAiError_.Get(), kFontMeta, 3.5f, 12.0f,
                              ui::withAlpha(pal.warning, 0.88f), textMutedBr);
    }
    rt->PopAxisAlignedClip();

    // ---- 1b) STICKY LEXICAL HEADER (always pinned at top while body scrolls underneath) ----
    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop));
    if (layHeadword_) {
        rt->DrawTextLayout(D2D1::Point2F(kPadX, kPadTop), layHeadword_.Get(),
                           visionFallbackPending_ ? textSecBr : (hoverHeadword_ ? accentBr : textPrimaryBr));
    }
    if (layLemma_ && !lemmaChipRect_.empty()) {
        ui::drawLemmaChip(surf_.factory(), rt, dw, lemmaChipRect_, layLemma_.Get(),
                          lemmaChipWord_, viewingLemma_, hoverLemma_, pal, dark_, 1.0f, lemmaChipIsTypo_);
    }
    const float tagRightX = !pinBtn_.empty() ? (pinBtn_.left - kPinGap) : (cardW - kPadX);
    if (copiedToastActive_) {
        std::wstring cp = trW(uiLang_, StrId::Copied);
        ComPtr<IDWriteTextLayout> cpLay;
        dw->CreateTextLayout(cp.c_str(), static_cast<UINT32>(cp.size()), dictFmt_.badge.Get(), 80.0f, 20.0f, &cpLay);
        ui::drawRightAlignedPill(rt, cpLay.Get(), kFontBadge, tagRightX, headwordMidY_, 19.0f, 6.0f,
                                 pal.accentSoft, pal.accentBorder, accentTextBr);
    } else if (layTags_) {
        ui::drawRightAlignedPill(rt, layTags_.Get(), kFontBadge, tagRightX, headwordMidY_, 19.0f, 6.0f,
                                 pal.tagBg, pal.tagBorder, textMutedBr);
    }
    if (!pinBtn_.empty()) {
        ui::drawPinGlyph(surf_.factory(), rt, pinBtn_, pinned_, hoverPin_, pal);
    }
    if (layPhonetic_) rt->DrawTextLayout(D2D1::Point2F(kPadX, phoneticY_), layPhonetic_.Get(), textMutedBr);
    if (!visionFallbackPending_ && !wordSpeakerBtn_.empty()) {
        ui::drawSpeakerGlyph(surf_.factory(), rt, wordSpeakerBtn_, hoverWordSpeaker_, speaker_.isWordPulsing(), speakPulse_, pal);
    }
    } // !paragraphMode_

    // ---- 4) STICKY HEADER DIVIDER, SCROLL FADE CUES, SCROLLBAR & SHIMMER OVERLAY ----
    rt->SetTransform(D2D1::Matrix3x2F::Translation(pad, cardTop));
    if (effScrollY > 1.0f) {
        float a = std::min(1.0f, (effScrollY - 1.0f) / 14.0f);
        rt->DrawLine(D2D1::Point2F(kPadX, effStickyH - 0.5f), D2D1::Point2F(cardW - kPadX, effStickyH - 0.5f),
                     tempBrush(ui::withAlpha(pal.divider, a * 0.75f)), 0.75f);
    }
    const float bodyTopY = std::max(0.0f, std::min(cardH - 20.0f, effStickyH));
    if (effScrollY > 1.0f) {
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, D2D1::ColorF(cardVeilCol.r, cardVeilCol.g, cardVeilCol.b, std::min(1.0f, effScrollY / 16.0f)) },
            { 1.0f, D2D1::ColorF(cardVeilCol.r, cardVeilCol.g, cardVeilCol.b, 0.0f) }
        };
        if (auto grad = ui::makeLinearGradientBrush(rt, D2D1::Point2F(0, bodyTopY), D2D1::Point2F(0, bodyTopY + 18.0f), stops, 2)) {
            rt->FillRectangle(D2D1::RectF(0, bodyTopY, cardW, bodyTopY + 18.0f), grad.Get());
        }
    }
    if (scrollCueAlpha_ > 0.01f && scroll_.maxScroll > 1.0f) {
        const float fadeTop = std::max(0.0f, cardH - 26.0f);
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, D2D1::ColorF(cardVeilCol.r, cardVeilCol.g, cardVeilCol.b, 0.0f) },
            { 1.0f, D2D1::ColorF(cardVeilCol.r, cardVeilCol.g, cardVeilCol.b, scrollCueAlpha_) }
        };
        if (auto grad = ui::makeLinearGradientBrush(rt, D2D1::Point2F(0, fadeTop), D2D1::Point2F(0, cardH), stops, 2)) {
            rt->PushAxisAlignedClip(D2D1::RectF(0.0f, fadeTop, cardW, cardH), D2D1_ANTIALIAS_MODE_ALIASED);
            rt->FillRoundedRectangle(localCardRR, grad.Get());
            rt->PopAxisAlignedClip();
        }
        ID2D1SolidColorBrush* chevBr = tempBrush(ui::withAlpha(pal.textMuted, 0.7f * scrollCueAlpha_));
        float cx = cardW * 0.5f, cy = cardH - 7.5f;
        rt->DrawLine(D2D1::Point2F(cx - 4.5f, cy - 2.0f), D2D1::Point2F(cx, cy + 2.0f), chevBr, 1.4f);
        rt->DrawLine(D2D1::Point2F(cx, cy + 2.0f), D2D1::Point2F(cx + 4.5f, cy - 2.0f), chevBr, 1.4f);
    }
    if (scroll_.maxScroll > 1.0f && totalContentH_ > cardH) {
        const float trackTop = bodyTopY + 6.0f;
        const float trackH = std::max(24.0f, cardH - trackTop - 8.0f);
        const float bodyViewH = std::max(1.0f, cardH - bodyTopY);
        const float bodyContentH = std::max(bodyViewH, totalContentH_ - bodyTopY);
        float thumbH = std::min(trackH, std::max(24.0f, trackH * (bodyViewH / bodyContentH)));
        float thumbY = trackTop + (std::clamp(effScrollY, 0.0f, scroll_.maxScroll) / scroll_.maxScroll) * (trackH - thumbH);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cardW - 6.5f, thumbY, cardW - 3.0f, thumbY + thumbH), 1.8f, 1.8f),
                                 br.scrollThumb.Get());
    }
    if (aiPending_) {
        const float barW = cardW * 0.36f;
        const float x0 = -barW + shimmerPhase_ * (cardW + barW);
        const float xClamped0 = std::max(0.0f, x0);
        const float xClamped1 = std::min(cardW, x0 + barW);
        if (xClamped1 > xClamped0) {
            D2D1_GRADIENT_STOP stops[3] = {
                { 0.0f, D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.0f) },
                { 0.5f, D2D1::ColorF(pal.accentGlow.r, pal.accentGlow.g, pal.accentGlow.b, 0.90f) },
                { 1.0f, D2D1::ColorF(pal.accent.r, pal.accent.g, pal.accent.b, 0.0f) }
            };
            if (auto grad = ui::makeLinearGradientBrush(rt, D2D1::Point2F(x0, 0), D2D1::Point2F(x0 + barW, 0), stops, 3)) {
                rt->PushAxisAlignedClip(D2D1::RectF(xClamped0, std::max(0.0f, cardH - 2.2f), xClamped1, cardH),
                                        D2D1_ANTIALIAS_MODE_ALIASED);
                rt->FillRoundedRectangle(localCardRR, grad.Get());
                rt->PopAxisAlignedClip();
            }
        }
    }

    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    const float pxDip = 1.0f / scale;
    const float halfPx = 0.5f * pxDip;
    const D2D1_ROUNDED_RECT outerRimRR = D2D1::RoundedRect(
        D2D1::RectF(pad - halfPx, cardTop - halfPx, pad + cardW + halfPx, cardTop + cardH + halfPx),
        ui::kRadiusCard + halfPx, ui::kRadiusCard + halfPx);
    const D2D1_ROUNDED_RECT innerRimRR = D2D1::RoundedRect(
        D2D1::RectF(pad + halfPx, cardTop + halfPx, pad + cardW - halfPx, cardTop + cardH - halfPx),
        std::max(1.0f, ui::kRadiusCard - halfPx), std::max(1.0f, ui::kRadiusCard - halfPx));
    rt->DrawRoundedRectangle(outerRimRR, tempBrush(toD2DCol(backdrop.outerRim)), pxDip);
    rt->DrawRoundedRectangle(innerRimRR, pinned_ ? br.accentBd.Get() : tempBrush(toD2DCol(backdrop.innerRim)), pxDip);
    rt->DrawLine(D2D1::Point2F(pad + ui::kRadiusCard, cardTop + halfPx),
                 D2D1::Point2F(pad + cardW - ui::kRadiusCard, cardTop + halfPx),
                 tempBrush(pinned_ ? ui::withAlpha(pal.accent, dark_ ? 0.55f : 0.42f) : pal.topSpecular),
                 pinned_ ? 1.1f : pxDip);

    BYTE alphaByte = static_cast<BYTE>(std::round(255.0f * std::max(0.05f, fadeAlpha_)));
    if (!surf_.endDrawToLayeredWindow(hwnd_, { placement_.surfaceLeftPx, placement_.surfaceTopPx }, alphaByte)) {
        hasPresentedFrame_ = false;
        if (!isRetry) {
            logWarn("PopupWindow: D2DERR_RECREATE_TARGET — recreating surface");
            renderFrame(true);
        }
    } else {
        hasPresentedFrame_ = true;
    }
}

} // namespace hoverdict
