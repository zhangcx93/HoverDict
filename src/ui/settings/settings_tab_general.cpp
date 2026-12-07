#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutGeneralTab(const LayoutMetrics& m, float y) {
    // Card 1: Hover Trigger
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 30.0f + 22.0f;
        float gap = 16.0f;
        float delayW = 148.0f;
        float shortW = m.innerW - delayW - gap;
        rShortcutBtn_ = { m.ix, cy, m.ix + shortW, cy + kInputH };
        rEdHoldMs_    = { m.ix + shortW + gap, cy, m.ix + m.innerW, cy + kInputH };
        addTarget(ACT_SHORTCUT_DROP, rShortcutBtn_, false);
        cy += kInputH + 20.0f;

        addTarget(ACT_TOGGLE_PREFETCH, { m.ix, cy, m.ix + m.innerW, cy + 40.0f }, false);
        cy += 42.0f;

        rGeneralCard1_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rGeneralCard1_.bottom + kCardGap;
    }

    // Card 2: Appearance & Language (Theme, UI Language, Prioritized Lookup Languages, Translate To, Auto-hide)
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 32.0f;

        // Row 1: Appearance Theme
        float segW = 246.0f;
        float segX = m.ix + m.innerW - segW;
        float segH = 32.0f;
        float eachW = (segW - 6.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            addTarget(ACT_THEME_SEG, { segX + 3.0f + i * eachW, cy + 3.0f, segX + 3.0f + (i + 1) * eachW, cy + segH - 3.0f }, false, i);
        }
        cy += segH + 16.0f;

        // Row 2: Interface (UI) Language (configured in Settings, NOT onboarding!)
        float langW = std::min(280.0f, m.innerW * 0.56f);
        rUiLangBtn_ = { m.ix + m.innerW - langW, cy, m.ix + m.innerW, cy + kInputH };
        addTarget(ACT_UI_LANG_DROP, rUiLangBtn_, false);
        cy += kInputH + 16.0f;

        // Row 3: Target Translation Language
        rTargetLangBtn_ = { m.ix + m.innerW - langW, cy, m.ix + m.innerW, cy + kInputH };
        addTarget(ACT_TARGET_LANG_DROP, rTargetLangBtn_, false);
        cy += kInputH + 22.0f;

        // Row 4: Prioritized Source / Lookup Languages (multi-select chips)
        const auto& sources = sourceLanguagePresets();
        const int cols = (m.innerW >= 480.0f) ? 4 : 3;
        const float chipGapX = 10.0f;
        const float chipGapY = 10.0f;
        const float chipW = std::floor((m.innerW - chipGapX * (cols - 1)) / cols);
        const float chipH = 32.0f;
        const int rows = static_cast<int>((sources.size() + cols - 1) / cols);
        float chipsTop = cy + 46.0f;
        for (int i = 0; i < static_cast<int>(sources.size()); ++i) {
            int r = i / cols;
            int c = i % cols;
            RectF cr{ m.ix + c * (chipW + chipGapX), chipsTop + r * (chipH + chipGapY),
                      m.ix + c * (chipW + chipGapX) + chipW, chipsTop + r * (chipH + chipGapY) + chipH };
            addTarget(ACT_SOURCE_LANG_CHIP, cr, false, i, sources[i].code);
        }
        float chipsBottom = chipsTop + rows * chipH + (rows - 1) * chipGapY;
        rSourceLangsBox_ = { m.ix, cy, m.ix + m.innerW, chipsBottom };
        cy = chipsBottom + 20.0f;

        // Row 5: Auto-hide toggle
        addTarget(ACT_TOGGLE_AUTODISMISS, { m.ix, cy, m.ix + m.innerW, cy + 28.0f }, false);
        cy += 30.0f;

        rGeneralCard2_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rGeneralCard2_.bottom + kCardGap;
    }

    // Card 3: Pronunciation / TTS + Setup Guide button
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 32.0f;
        addTarget(ACT_TOGGLE_AUTOREAD, { m.ix, cy, m.ix + m.innerW, cy + 28.0f }, false);
        cy += 42.0f;

        float segW = 212.0f;
        float segX = m.ix + m.innerW - segW;
        float segH = 32.0f;
        float eachW = (segW - 6.0f) / 2.0f;
        for (int i = 0; i < 2; ++i) {
            addTarget(ACT_TTS_ACCENT_SEG, { segX + 3.0f + i * eachW, cy + 3.0f, segX + 3.0f + (i + 1) * eachW, cy + segH - 3.0f }, false, i);
        }
        cy += segH + 18.0f;

        rSetupGuideBtn_ = {};
        if (onOpenOnboarding_) {
            rSetupGuideBtn_ = { m.ix, cy, m.ix + 196.0f, cy + 32.0f };
            addTarget(ACT_RUN_SETUP_GUIDE, rSetupGuideBtn_, false);
            cy += 36.0f;
        }

        rGeneralCard3_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rGeneralCard3_.bottom + 24.0f;
    }
    return y;
}

void SettingsWindow::renderGeneralTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    // Card 1: Hover Trigger
    p.drawCard(rGeneralCard1_);
    p.drawText(trW(uiLang_, StrId::SetSecHoverTrigger), ui::text::section(),
               D2D1::RectF(m.ix, rGeneralCard1_.top + kCardPadY, m.ix + 300.0f, rGeneralCard1_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());
    const auto& presets = shortcutPresets();
    std::wstring curShort = (shortcutIdx_ >= 0 && shortcutIdx_ < static_cast<int>(presets.size()))
        ? presets[shortcutIdx_].label : L"Ctrl + Shift + Alt";
    std::wstring lblShort = trW(uiLang_, StrId::SetLblHoldShortcut);
    std::wstring lblDelay = trW(uiLang_, StrId::SetLblHoldDelay);
    p.drawPickerBox(rShortcutBtn_, lblShort.c_str(), curShort, L"",
                    activeDropdown_ == DropdownKind::Shortcut, isTargetHovered(ACT_SHORTCUT_DROP));
    p.drawInputFrame(rEdHoldMs_, edHoldMs_, lblDelay.c_str(), true, L"ms");
    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_PREFETCH) {
            std::wstring pt = trW(uiLang_, StrId::SetTogglePrefetchTitle);
            std::wstring ps = trW(uiLang_, StrId::SetTogglePrefetchSub);
            p.drawToggle(t.rect, prefetchOn_, isTargetHovered(ACT_TOGGLE_PREFETCH), pt.c_str(), ps.c_str());
        }
    }

    // Card 2: Appearance & Language
    p.drawCard(rGeneralCard2_);
    p.drawText(trW(uiLang_, StrId::SetSecAppearanceLang), ui::text::section(),
               D2D1::RectF(m.ix, rGeneralCard2_.top + kCardPadY, m.ix + 320.0f, rGeneralCard2_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());

    float row1Y = rGeneralCard2_.top + kCardPadY + 32.0f;
    p.drawVCentered(trW(uiLang_, StrId::SetLblTheme), ui::text::body(),
                    { m.ix, row1Y, m.ix + m.innerW - 256.0f, row1Y + 32.0f }, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_THEME_SEG, 3), themeIdx_,
                    { trW(uiLang_, StrId::Auto), trW(uiLang_, StrId::Dark), trW(uiLang_, StrId::Light) });

    // UI Language picker
    p.drawVCentered(trW(uiLang_, StrId::SetLblUiLanguage), ui::text::body(),
                    { m.ix, rUiLangBtn_.top, rUiLangBtn_.left - 12.0f, rUiLangBtn_.bottom }, p.br.primary.Get());
    const auto& uiLangs = uiLanguagePresets();
    std::wstring curUiLang = localizedUiLangAutoLabel(uiLang_);
    if (uiLangIdx_ >= 0 && uiLangIdx_ < static_cast<int>(uiLangs.size())) {
        curUiLang = (std::string(uiLangs[uiLangIdx_].code) == "auto")
            ? localizedUiLangAutoLabel(uiLang_)
            : std::wstring(uiLangs[uiLangIdx_].nativeLabel);
    }
    p.drawPickerBox(rUiLangBtn_, nullptr, curUiLang, L"",
                    activeDropdown_ == DropdownKind::UiLang, isTargetHovered(ACT_UI_LANG_DROP));

    // Target Translation Language picker
    p.drawVCentered(trW(uiLang_, StrId::SetLblTargetLanguage), ui::text::body(),
                    { m.ix, rTargetLangBtn_.top, rTargetLangBtn_.left - 12.0f, rTargetLangBtn_.bottom }, p.br.primary.Get());
    const auto& langs = targetLangPresets();
    std::wstring curLang = (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size()))
        ? langs[targetLangIdx_].label : L"Simplified Chinese";
    p.drawPickerBox(rTargetLangBtn_, nullptr, curLang, L"",
                    activeDropdown_ == DropdownKind::TargetLang, isTargetHovered(ACT_TARGET_LANG_DROP));

    // Prioritized Source / Lookup Languages chip grid
    p.drawText(trW(uiLang_, StrId::SetLblSourceLanguages), ui::text::body(true),
               D2D1::RectF(rSourceLangsBox_.left, rSourceLangsBox_.top, rSourceLangsBox_.right, rSourceLangsBox_.top + 20.0f),
               p.br.primary.Get());
    p.drawText(trW(uiLang_, StrId::SetSourceLangHint), ui::text::caption(),
               D2D1::RectF(rSourceLangsBox_.left, rSourceLangsBox_.top + 22.0f, rSourceLangsBox_.right, rSourceLangsBox_.top + 40.0f),
               p.br.muted.Get());

    const auto& sources = sourceLanguagePresets();
    for (const auto& t : targets_) {
        if (t.kind != ACT_SOURCE_LANG_CHIP || t.index < 0 || t.index >= static_cast<int>(sources.size())) continue;
        bool sel = std::find(sourceLanguages_.begin(), sourceLanguages_.end(), sources[t.index].code) != sourceLanguages_.end();
        bool hov = isTargetHovered(ACT_SOURCE_LANG_CHIP, t.index, sources[t.index].code);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(t.rect.left, t.rect.top, t.rect.right, t.rect.bottom), 7.0f, 7.0f);
        p.rt->FillRoundedRectangle(rr, sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.ctrl.Get()));
        p.rt->DrawRoundedRectangle(rr, sel ? p.br.accentBd.Get() : p.br.border.Get(), sel ? 1.1f : 0.9f);
        std::wstring lbl = sel ? (std::wstring(L"\x2713 ") + sources[t.index].nativeLabel) : sources[t.index].nativeLabel;
        p.drawCentered(lbl, ui::text::caption(sel), t.rect, sel ? p.br.accentTxt.Get() : p.br.primary.Get());
    }

    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_AUTODISMISS) {
            std::wstring ad = trW(uiLang_, StrId::SetToggleAutoDismiss);
            p.drawToggle(t.rect, autoDismiss_, isTargetHovered(ACT_TOGGLE_AUTODISMISS), ad.c_str());
        }
    }

    // Card 3: Pronunciation / TTS
    p.drawCard(rGeneralCard3_);
    p.drawText(trW(uiLang_, StrId::SetSecPronunciation), ui::text::section(),
               D2D1::RectF(m.ix, rGeneralCard3_.top + kCardPadY, m.ix + 300.0f, rGeneralCard3_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());
    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_AUTOREAD) {
            std::wstring ar = trW(uiLang_, StrId::SetToggleAutoRead);
            p.drawToggle(t.rect, autoRead_, isTargetHovered(ACT_TOGGLE_AUTOREAD), ar.c_str());
        }
    }
    float ttsRowY = rGeneralCard3_.top + kCardPadY + 74.0f;
    p.drawVCentered(trW(uiLang_, StrId::SetLblVoiceAccent), ui::text::body(),
                    { m.ix, ttsRowY, m.ix + m.innerW - 222.0f, ttsRowY + 32.0f }, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_TTS_ACCENT_SEG, 2), ttsAccentIdx_,
                    { trW(uiLang_, StrId::SetAccentUs), trW(uiLang_, StrId::SetAccentUk) });

    if (!rSetupGuideBtn_.empty()) {
        p.drawSecondaryBtn(rSetupGuideBtn_, trW(uiLang_, StrId::SetBtnRunSetupGuide),
                           isTargetHovered(ACT_RUN_SETUP_GUIDE), true, false, true);
    }
}

float SettingsWindow::layoutDictionariesTab(const LayoutMetrics& m, float y) {
    // Card 1: Priority Order List
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 34.0f;
        float btnW = 108.0f;
        float listW = m.innerW - btnW - 16.0f;
        float listH = std::max(160.0f, static_cast<float>(dictList_.size()) * 40.0f + 16.0f);
        rDictBox_ = { m.ix, cy, m.ix + listW, cy + listH };

        for (int i = 0; i < static_cast<int>(dictList_.size()); ++i) {
            RectF rr{ rDictBox_.left + 8.0f, rDictBox_.top + 8.0f + i * 40.0f, rDictBox_.right - 8.0f, rDictBox_.top + 42.0f + i * 40.0f };
            addTarget(ACT_DICT_SELECT, rr, false, i);
        }

        float bx = m.ix + listW + 16.0f;
        addTarget(ACT_DICT_UP,     { bx, cy,          bx + btnW, cy + 32.0f }, false);
        addTarget(ACT_DICT_DOWN,   { bx, cy + 42.0f,  bx + btnW, cy + 74.0f }, false);
        addTarget(ACT_DICT_REMOVE, { bx, cy + 84.0f,  bx + btnW, cy + 116.0f }, false);

        rDictCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + listH + kCardPadY };
        y = rDictCard_.bottom + kCardGap;
    }

    // Card 2: Online Dictionary Catalog Launcher (opens Source -> Target modal selector popup)
    dictCatalogRows_.clear();
    if (dictDownloader_) {
        float cTop = y;
        float cy = cTop + kCardPadY + 54.0f;
        if (dictDlSnap_.active) {
            addTarget(ACT_DICT_CANCEL_DL, { m.ix + m.innerW - 90.0f, cy, m.ix + m.innerW, cy + 32.0f }, false);
            cy += 42.0f;
        } else {
            addTarget(ACT_OPEN_DICT_CATALOG, { m.ix, cy, m.ix + 236.0f, cy + 34.0f }, false, 1);
            cy += 36.0f;
        }
        rDictDownloadCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rDictDownloadCard_.bottom + 24.0f;
    } else {
        rDictDownloadCard_ = {};
        y += 6.0f;
    }
    return y;
}

void SettingsWindow::renderDictionariesTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    p.drawCard(rDictCard_);
    p.drawText(trW(uiLang_, StrId::SetSecDictPriority), ui::text::section(),
               D2D1::RectF(m.ix, rDictCard_.top + kCardPadY, m.ix + m.innerW, rDictCard_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());

    D2D1_ROUNDED_RECT listRR = D2D1::RoundedRect(
        D2D1::RectF(rDictBox_.left, rDictBox_.top, rDictBox_.right, rDictBox_.bottom), ui::kRadiusInset, ui::kRadiusInset);
    p.rt->FillRoundedRectangle(listRR, p.br.inset.Get());
    p.rt->DrawRoundedRectangle(listRR, p.br.insetBorder.Get(), 1.0f);

    if (dictList_.empty()) {
        p.drawCentered(trW(uiLang_, StrId::SetNoDictsConfigured), ui::text::captionWrap(), rDictBox_, p.br.muted.Get());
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
        if (t.kind == ACT_DICT_UP) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnMoveUp), isTargetHovered(ACT_DICT_UP), hasSel && selectedDictIdx_ > 0);
        else if (t.kind == ACT_DICT_DOWN) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnMoveDown), isTargetHovered(ACT_DICT_DOWN), hasSel && selectedDictIdx_ + 1 < static_cast<int>(dictList_.size()));
        else if (t.kind == ACT_DICT_REMOVE) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Remove), isTargetHovered(ACT_DICT_REMOVE), hasSel, true);
    }

    // Card 2: Download Offline Dictionaries (opens Source -> Target selector popup)
    if (!rDictDownloadCard_.empty() && dictDownloader_) {
        p.drawCard(rDictDownloadCard_);
        p.drawText(trW(uiLang_, StrId::SetSecDictDownload), ui::text::section(),
                   D2D1::RectF(m.ix, rDictDownloadCard_.top + kCardPadY, m.ix + m.innerW, rDictDownloadCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());
        p.drawText(trW(uiLang_, StrId::SetDictBrowseCardSub), ui::text::captionWrap(),
                   D2D1::RectF(m.ix, rDictDownloadCard_.top + kCardPadY + 22.0f, m.ix + m.innerW, rDictDownloadCard_.top + kCardPadY + 48.0f),
                   p.br.muted.Get());

        if (dictDlSnap_.active) {
            float cy = rDictDownloadCard_.top + kCardPadY + 54.0f;
            float pct = (dictDlSnap_.totalBytes > 0)
                ? static_cast<float>(static_cast<double>(dictDlSnap_.downloadedBytes) / static_cast<double>(dictDlSnap_.totalBytes))
                : 0.1f;
            std::wstring st = utf8ToWide(dictDlSnap_.displayName) + L" \x00B7 " +
                              std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%";
            p.drawText(st, ui::text::caption(), D2D1::RectF(m.ix, cy, m.ix + m.innerW - 100.0f, cy + 16.0f), p.br.accentTxt.Get());
            p.drawProgressBar({ m.ix, cy + 20.0f, m.ix + m.innerW - 100.0f, cy + 28.0f }, pct);
            for (const auto& t : targets_) {
                if (t.kind == ACT_DICT_CANCEL_DL) {
                    p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), isTargetHovered(ACT_DICT_CANCEL_DL), true, true);
                }
            }
        } else {
            for (const auto& t : targets_) {
                if (!t.sticky && t.kind == ACT_OPEN_DICT_CATALOG) {
                    p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SetBtnBrowseDicts), isTargetHovered(ACT_OPEN_DICT_CATALOG, t.index));
                }
            }
        }
    }
}

bool SettingsWindow::handleGeneralOrDictAction(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_SHORTCUT_DROP:
            openDropdown(DropdownKind::Shortcut, rShortcutBtn_);
            return true;
        case ACT_UI_LANG_DROP:
            openDropdown(DropdownKind::UiLang, rUiLangBtn_);
            return true;
        case ACT_TARGET_LANG_DROP:
            openDropdown(DropdownKind::TargetLang, rTargetLangBtn_);
            return true;
        case ACT_SOURCE_LANG_CHIP: {
            if (!ct.strArg.empty()) {
                bool changed = false;
                auto it = std::find(sourceLanguages_.begin(), sourceLanguages_.end(), ct.strArg);
                if (it != sourceLanguages_.end()) {
                    if (sourceLanguages_.size() > 1) { sourceLanguages_.erase(it); changed = true; }
                } else {
                    sourceLanguages_.push_back(ct.strArg);
                    changed = true;
                }
                if (changed) {
                    footerNotice_.clear();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return true;
        }
        case ACT_THEME_SEG:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != themeIdx_) {
                themeIdx_ = ct.index;
                footerNotice_.clear();
                updateThemeVisuals();
            }
            return true;
        case ACT_TTS_ACCENT_SEG:
            if ((ct.index == 0 || ct.index == 1) && ct.index != ttsAccentIdx_) {
                ttsAccentIdx_ = ct.index;
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_TOGGLE_PREFETCH:
            prefetchOn_ = !prefetchOn_;
            footerNotice_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_TOGGLE_AUTOREAD:
            autoRead_ = !autoRead_;
            footerNotice_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_TOGGLE_AUTODISMISS:
            autoDismiss_ = !autoDismiss_;
            footerNotice_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_RUN_SETUP_GUIDE: {
            auto cb = onOpenOnboarding_;
            closeAllChildDialogs();
            DestroyWindow(hwnd_);
            if (cb) cb();
            return true;
        }
        case ACT_DICT_SELECT:
            selectedDictIdx_ = ct.index;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_DICT_ADD: {
            std::wstring bt = trW(uiLang_, StrId::BrowseTitleDict);
            std::string p = ui::browseForFile(
                hwnd_,
                L"Dictionaries (*.hdict;*.ifo;*.mdx)\0*.hdict;*.ifo;*.mdx\0All Files (*.*)\0*.*\0",
                bt.c_str());
            if (!p.empty()) {
                uint64_t sz = ui::getFileSize64Utf8(p);
                dictList_.push_back(std::move(p));
                dictFileSizes_.push_back(sz);
                selectedDictIdx_ = static_cast<int>(dictList_.size()) - 1;
                footerNotice_.clear();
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
                footerNotice_.clear();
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
                footerNotice_.clear();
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
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_DICT_DOWNLOAD: {
            if (dictDownloader_ && !dictDownloader_->isDownloading()) {
                if (const OfficialDictSpec* spec = findOfficialDictById(ct.strArg)) {
                    dictDownloader_->startDownload(*spec);
                    dictDlSnap_ = dictDownloader_->downloadState();
                    computeLayout();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return true;
        }
        case ACT_DICT_CANCEL_DL:
            if (dictDownloader_) {
                dictDownloader_->cancelDownload();
                dictDlSnap_ = dictDownloader_->downloadState();
                computeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        default:
            return false;
    }
}

} // namespace hoverdict
