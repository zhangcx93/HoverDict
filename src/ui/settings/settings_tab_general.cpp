#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <utility>

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutGeneralTab(const LayoutMetrics& m, float y) {
    // Card 1: Hover Trigger
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 24.0f + 16.0f;
        float gap = 14.0f;
        float delayW = 144.0f;
        float shortW = m.innerW - delayW - gap;
        rShortcutBtn_ = { m.ix, cy, m.ix + shortW, cy + kInputH };
        rEdHoldMs_    = { m.ix + shortW + gap, cy, m.ix + m.innerW, cy + kInputH };
        addTarget(ACT_SHORTCUT_DROP, rShortcutBtn_, false);
        cy += kInputH + 14.0f;

        addTarget(ACT_TOGGLE_PREFETCH, { m.ix, cy, m.ix + m.innerW, cy + 34.0f }, false);
        cy += 36.0f;

        rGeneralCard1_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rGeneralCard1_.bottom + kCardGap;
    }

    // Card 2: Appearance & Language
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 26.0f;

        float segW = 234.0f;
        float segX = m.ix + m.innerW - segW;
        float segH = 29.0f;
        float eachW = (segW - 6.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            addTarget(ACT_THEME_SEG, { segX + 3.0f + i * eachW, cy + 3.0f, segX + 3.0f + (i + 1) * eachW, cy + segH - 3.0f }, false, i);
        }
        cy += segH + 14.0f;

        float langW = std::min(260.0f, m.innerW * 0.55f);
        rTargetLangBtn_ = { m.ix + m.innerW - langW, cy, m.ix + m.innerW, cy + kInputH };
        addTarget(ACT_TARGET_LANG_DROP, rTargetLangBtn_, false);
        cy += kInputH + 14.0f;

        addTarget(ACT_TOGGLE_AUTODISMISS, { m.ix, cy, m.ix + m.innerW, cy + 26.0f }, false);
        cy += 28.0f;

        rGeneralCard2_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rGeneralCard2_.bottom + kCardGap;
    }

    // Card 3: Pronunciation / TTS
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 26.0f;
        addTarget(ACT_TOGGLE_AUTOREAD, { m.ix, cy, m.ix + m.innerW, cy + 26.0f }, false);
        cy += 34.0f;

        float segW = 200.0f;
        float segX = m.ix + m.innerW - segW;
        float segH = 29.0f;
        float eachW = (segW - 6.0f) / 2.0f;
        for (int i = 0; i < 2; ++i) {
            addTarget(ACT_TTS_ACCENT_SEG, { segX + 3.0f + i * eachW, cy + 3.0f, segX + 3.0f + (i + 1) * eachW, cy + segH - 3.0f }, false, i);
        }
        cy += segH + 4.0f;

        rGeneralCard3_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rGeneralCard3_.bottom + 18.0f;
    }
    return y;
}

void SettingsWindow::renderGeneralTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    p.drawCard(rGeneralCard1_);
    p.drawText(L"HOVER TRIGGER", ui::text::section(),
               D2D1::RectF(m.ix, rGeneralCard1_.top + kCardPadY, m.ix + 240.0f, rGeneralCard1_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());
    const auto& presets = shortcutPresets();
    std::wstring curShort = (shortcutIdx_ >= 0 && shortcutIdx_ < static_cast<int>(presets.size()))
        ? presets[shortcutIdx_].label : L"Ctrl + Shift + Alt";
    p.drawPickerBox(rShortcutBtn_, L"Hold Shortcut", curShort, L"",
                    activeDropdown_ == DropdownKind::Shortcut, isTargetHovered(ACT_SHORTCUT_DROP));
    p.drawInputFrame(rEdHoldMs_, edHoldMs_, L"Hold Delay", true, L"ms");
    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_PREFETCH) {
            p.drawToggle(t.rect, prefetchOn_, isTargetHovered(ACT_TOGGLE_PREFETCH),
                         L"Pre-lookup on key press",
                         L"Capture silently while holding multi-key combo for 0ms popup latency");
        }
    }

    p.drawCard(rGeneralCard2_);
    p.drawText(L"APPEARANCE & LANGUAGE", ui::text::section(),
               D2D1::RectF(m.ix, rGeneralCard2_.top + kCardPadY, m.ix + 240.0f, rGeneralCard2_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());

    float row1Y = rGeneralCard2_.top + kCardPadY + 26.0f;
    p.drawVCentered(L"Appearance Theme", ui::text::body(), { m.ix, row1Y, m.ix + m.innerW - 244.0f, row1Y + 29.0f }, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_THEME_SEG, 3), themeIdx_, { L"Auto", L"Dark", L"Light" });

    p.drawVCentered(L"Target Translation Language", ui::text::body(),
                    { m.ix, rTargetLangBtn_.top, rTargetLangBtn_.left - 12.0f, rTargetLangBtn_.bottom }, p.br.primary.Get());
    const auto& langs = targetLangPresets();
    std::wstring curLang = (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size()))
        ? langs[targetLangIdx_].label : L"Simplified Chinese";
    p.drawPickerBox(rTargetLangBtn_, nullptr, curLang, L"",
                    activeDropdown_ == DropdownKind::TargetLang, isTargetHovered(ACT_TARGET_LANG_DROP));

    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_AUTODISMISS) {
            p.drawToggle(t.rect, autoDismiss_, isTargetHovered(ACT_TOGGLE_AUTODISMISS),
                         L"Auto-hide popup when cursor leaves");
        }
    }

    p.drawCard(rGeneralCard3_);
    p.drawText(L"PRONUNCIATION (TTS)", ui::text::section(),
               D2D1::RectF(m.ix, rGeneralCard3_.top + kCardPadY, m.ix + 240.0f, rGeneralCard3_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());
    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_AUTOREAD) {
            p.drawToggle(t.rect, autoRead_, isTargetHovered(ACT_TOGGLE_AUTOREAD),
                         L"Auto-read word pronunciation on hover");
        }
    }
    float ttsRowY = rGeneralCard3_.top + kCardPadY + 60.0f;
    p.drawVCentered(L"Voice Accent", ui::text::body(), { m.ix, ttsRowY, m.ix + m.innerW - 210.0f, ttsRowY + 29.0f }, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_TTS_ACCENT_SEG, 2), ttsAccentIdx_, { L"US English", L"UK English" });
}

float SettingsWindow::layoutDictionariesTab(const LayoutMetrics& m, float y) {
    float cTop = y;
    float cy = cTop + kCardPadY + 28.0f;
    float btnW = 104.0f;
    float listW = m.innerW - btnW - 14.0f;
    float listH = std::max(180.0f, static_cast<float>(dictList_.size()) * 36.0f + 16.0f);
    rDictBox_ = { m.ix, cy, m.ix + listW, cy + listH };

    for (int i = 0; i < static_cast<int>(dictList_.size()); ++i) {
        RectF rr{ rDictBox_.left + 6.0f, rDictBox_.top + 6.0f + i * 36.0f, rDictBox_.right - 6.0f, rDictBox_.top + 38.0f + i * 36.0f };
        addTarget(ACT_DICT_SELECT, rr, false, i);
    }

    float bx = m.ix + listW + 14.0f;
    addTarget(ACT_DICT_UP,     { bx, cy,          bx + btnW, cy + 30.0f }, false);
    addTarget(ACT_DICT_DOWN,   { bx, cy + 38.0f,  bx + btnW, cy + 68.0f }, false);
    addTarget(ACT_DICT_REMOVE, { bx, cy + 76.0f,  bx + btnW, cy + 106.0f }, false);

    rDictCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + listH + kCardPadY };
    return rDictCard_.bottom + 18.0f;
}

void SettingsWindow::renderDictionariesTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    p.drawCard(rDictCard_);
    p.drawText(L"PRIORITY ORDER (TOP TO BOTTOM)", ui::text::section(),
               D2D1::RectF(m.ix, rDictCard_.top + kCardPadY, m.ix + m.innerW, rDictCard_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());

    D2D1_ROUNDED_RECT listRR = D2D1::RoundedRect(
        D2D1::RectF(rDictBox_.left, rDictBox_.top, rDictBox_.right, rDictBox_.bottom), ui::kRadiusInset, ui::kRadiusInset);
    p.rt->FillRoundedRectangle(listRR, p.br.inset.Get());
    p.rt->DrawRoundedRectangle(listRR, p.br.insetBorder.Get(), 1.0f);

    if (dictList_.empty()) {
        p.drawCentered(L"No dictionaries configured", ui::text::captionWrap(), rDictBox_, p.br.muted.Get());
    } else {
        for (const auto& t : targets_) {
            if (t.kind != ACT_DICT_SELECT || t.index < 0 || t.index >= static_cast<int>(dictList_.size())) continue;
            bool sel = (t.index == selectedDictIdx_);
            bool hov = isTargetHovered(ACT_DICT_SELECT, t.index);
            if (sel || hov) {
                D2D1_ROUNDED_RECT rrr = D2D1::RoundedRect(D2D1::RectF(t.rect.left, t.rect.top, t.rect.right, t.rect.bottom), 6.0f, 6.0f);
                p.rt->FillRoundedRectangle(rrr, sel ? p.br.accentSoft.Get() : p.br.ctrl.Get());
                if (sel) p.rt->DrawRoundedRectangle(rrr, p.br.accentBd.Get(), 0.75f);
            }
            float midY = (t.rect.top + t.rect.bottom) * 0.5f;
            p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(t.rect.left + 12.0f, midY), 3.0f, 3.0f),
                              sel ? p.br.accent.Get() : p.br.muted.Get());
            p.drawVCentered(utf8ToWide(dictList_[t.index]), ui::text::kListItem(sel),
                            { t.rect.left + 24.0f, t.rect.top, t.rect.right - 78.0f, t.rect.bottom },
                            sel ? p.br.accentTxt.Get() : p.br.primary.Get());
            uint64_t dsz = (static_cast<size_t>(t.index) < dictFileSizes_.size()) ? dictFileSizes_[t.index] : 0;
            if (dsz > 0) {
                p.drawVCentered(utf8ToWide(formatBytesHuman(dsz)), ui::text::caption(),
                                { t.rect.right - 76.0f, t.rect.top, t.rect.right - 10.0f, t.rect.bottom },
                                p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        }
    }

    bool hasSel = (selectedDictIdx_ >= 0 && selectedDictIdx_ < static_cast<int>(dictList_.size()));
    for (const auto& t : targets_) {
        if (t.sticky) continue;
        if (t.kind == ACT_DICT_UP) p.drawSecondaryBtn(t.rect, L"Move Up", isTargetHovered(ACT_DICT_UP), hasSel && selectedDictIdx_ > 0);
        else if (t.kind == ACT_DICT_DOWN) p.drawSecondaryBtn(t.rect, L"Move Down", isTargetHovered(ACT_DICT_DOWN), hasSel && selectedDictIdx_ + 1 < static_cast<int>(dictList_.size()));
        else if (t.kind == ACT_DICT_REMOVE) p.drawSecondaryBtn(t.rect, L"Remove", isTargetHovered(ACT_DICT_REMOVE), hasSel, true);
    }
}

bool SettingsWindow::handleGeneralOrDictAction(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_SHORTCUT_DROP:
            openDropdown(DropdownKind::Shortcut, rShortcutBtn_);
            return true;
        case ACT_TARGET_LANG_DROP:
            openDropdown(DropdownKind::TargetLang, rTargetLangBtn_);
            return true;
        case ACT_THEME_SEG:
            if (ct.index >= 0 && ct.index <= 2) { themeIdx_ = ct.index; updateThemeVisuals(); }
            return true;
        case ACT_TTS_ACCENT_SEG:
            if (ct.index == 0 || ct.index == 1) { ttsAccentIdx_ = ct.index; InvalidateRect(hwnd_, nullptr, FALSE); }
            return true;
        case ACT_TOGGLE_PREFETCH:
            prefetchOn_ = !prefetchOn_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_TOGGLE_AUTOREAD:
            autoRead_ = !autoRead_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_TOGGLE_AUTODISMISS:
            autoDismiss_ = !autoDismiss_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_DICT_SELECT:
            selectedDictIdx_ = ct.index;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_DICT_ADD: {
            std::string p = ui::browseForFile(
                hwnd_,
                L"Dictionaries (*.hdict;*.ifo;*.mdx)\0*.hdict;*.ifo;*.mdx\0All Files (*.*)\0*.*\0",
                L"Add Offline Dictionary");
            if (!p.empty()) {
                uint64_t sz = ui::getFileSize64Utf8(p);
                dictList_.push_back(std::move(p));
                dictFileSizes_.push_back(sz);
                selectedDictIdx_ = static_cast<int>(dictList_.size()) - 1;
                computeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        }
        case ACT_DICT_REMOVE:
            if (selectedDictIdx_ >= 0 && selectedDictIdx_ < static_cast<int>(dictList_.size())) {
                dictList_.erase(dictList_.begin() + selectedDictIdx_);
                if (selectedDictIdx_ < static_cast<int>(dictFileSizes_.size())) {
                    dictFileSizes_.erase(dictFileSizes_.begin() + selectedDictIdx_);
                }
                if (selectedDictIdx_ >= static_cast<int>(dictList_.size())) {
                    selectedDictIdx_ = static_cast<int>(dictList_.size()) - 1;
                }
                computeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_DICT_UP:
            if (selectedDictIdx_ > 0 && selectedDictIdx_ < static_cast<int>(dictList_.size())) {
                std::swap(dictList_[selectedDictIdx_], dictList_[selectedDictIdx_ - 1]);
                if (selectedDictIdx_ < static_cast<int>(dictFileSizes_.size())) {
                    std::swap(dictFileSizes_[selectedDictIdx_], dictFileSizes_[selectedDictIdx_ - 1]);
                }
                --selectedDictIdx_;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_DICT_DOWN:
            if (selectedDictIdx_ >= 0 && selectedDictIdx_ + 1 < static_cast<int>(dictList_.size())) {
                std::swap(dictList_[selectedDictIdx_], dictList_[selectedDictIdx_ + 1]);
                if (selectedDictIdx_ + 1 < static_cast<int>(dictFileSizes_.size())) {
                    std::swap(dictFileSizes_[selectedDictIdx_], dictFileSizes_[selectedDictIdx_ + 1]);
                }
                ++selectedDictIdx_;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        default:
            return false;
    }
}

} // namespace hoverdict
