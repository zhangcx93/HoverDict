#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutGeneralTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // Card 1: Hover Trigger
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        rGenSec1_ = card.addSectionHeader();

        RectF row1 = card.body().take(ui::labeledFieldHeight(kInputH));
        ui::HStack row1Split(row1, ui::kSpaceLG);
        RectF delaySlot = row1Split.takeRight(148.0f);
        RectF shortSlot = row1Split.takeRemaining();
        fShortcut_ = ui::makeLabeledField(shortSlot, kInputH);
        fHoldMs_   = ui::makeLabeledField(delaySlot, kInputH);
        rShortcutBtn_ = fShortcut_.control;
        rEdHoldMs_    = fHoldMs_.control;
        addTarget(ACT_SHORTCUT_DROP, rShortcutBtn_, false);

        addTarget(ACT_TOGGLE_PREFETCH, card.body().take(40.0f), false);
        rGeneralCard1_ = card.finish();
    }

    // Card 2: Startup
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        rGenSecStartup_ = card.addSectionHeader();
        addTarget(ACT_TOGGLE_LAUNCH_STARTUP, card.body().take(40.0f), false);
        addTarget(ACT_TOGGLE_START_MINIMIZED, card.body().take(40.0f), false);
        rGeneralCardStartup_ = card.finish();
    }

    // Card 3: Appearance & Languages
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        rGenSec2_ = card.addSectionHeader();
        auto& body = card.body();

        const float ctrlW = std::min(280.0f, body.width() * 0.54f);

        // Row 1: Theme segmented control
        {
            RectF row = body.take(ui::kButtonLgH);
            ui::HStack h(row, ui::kSpaceMD);
            RectF segR = h.takeRight(ctrlW, ui::kButtonLgH, ui::VAlign::Center);
            rThemeRow_ = h.takeRemaining();
            auto seg = ui::layoutSegmented(segR, 3);
            for (int i = 0; i < 3; ++i) addTarget(ACT_THEME_SEG, seg.items[i], false, i);
        }

        // Row 2: Interface Language
        {
            RectF row = body.take(kInputH);
            ui::HStack h(row, ui::kSpaceMD);
            rUiLangBtn_ = h.takeRight(ctrlW, kInputH, ui::VAlign::Center);
            rUiLangRow_ = h.takeRemaining();
            addTarget(ACT_UI_LANG_DROP, rUiLangBtn_, false);
        }

        // Row 3: Translate To Language
        {
            RectF row = body.take(kInputH);
            ui::HStack h(row, ui::kSpaceMD);
            rTargetLangBtn_ = h.takeRight(ctrlW, kInputH, ui::VAlign::Center);
            rTargetLangRow_ = h.takeRemaining();
            addTarget(ACT_TARGET_LANG_DROP, rTargetLangBtn_, false);
        }

        // Row 4: Prioritized Source Languages multi-select grid (exact right edge alignment!)
        {
            rSourceLangsHdr_ = body.take(18.0f, ui::kSpaceXL);
            rSourceLangsHint_ = body.take(16.0f, 3.0f);

            const auto& sources = sourceLanguagePresets();
            const int cols = (body.width() >= 480.0f) ? 4 : 3;
            const float chipGap = 10.0f;
            const float chipH = ui::kControlH;
            float gridH = ui::Grid(body.x(), body.nextY(10.0f), body.width(), cols, chipH, chipGap, chipGap)
                .totalHeight(static_cast<int>(sources.size()));
            rSourceLangsBox_ = body.take(gridH, 10.0f);
            ui::Grid grid(rSourceLangsBox_.left, rSourceLangsBox_.top, rSourceLangsBox_.width(),
                          cols, chipH, chipGap, chipGap);
            for (int i = 0; i < static_cast<int>(sources.size()); ++i) {
                addTarget(ACT_SOURCE_LANG_CHIP, grid.cell(i), false, i, sources[i].code);
            }
        }

        // Row 5: Auto-hide toggle
        addTarget(ACT_TOGGLE_AUTODISMISS, body.take(28.0f, ui::kSpaceLG), false);
        rGeneralCard2_ = card.finish();
    }

    // Card 3: Pronunciation / TTS + Setup Guide
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        rGenSec3_ = card.addSectionHeader();
        auto& body = card.body();

        addTarget(ACT_TOGGLE_AUTOREAD, body.take(28.0f), false);

        {
            RectF row = body.take(ui::kButtonLgH);
            ui::HStack h(row, ui::kSpaceMD);
            RectF segR = h.takeRight(216.0f, ui::kButtonLgH, ui::VAlign::Center);
            rTtsAccentRow_ = h.takeRemaining();
            auto seg = ui::layoutSegmented(segR, 2);
            for (int i = 0; i < 2; ++i) addTarget(ACT_TTS_ACCENT_SEG, seg.items[i], false, i);
        }

        rSetupGuideBtn_ = {};
        if (onOpenOnboarding_) {
            RectF row = body.take(ui::kControlH);
            float btnW = measureBtnW(StrId::SetBtnRunSetupGuide, 168.0f, 16.0f);
            rSetupGuideBtn_ = { row.left, row.top, std::min(row.right, row.left + btnW), row.bottom };
            addTarget(ACT_RUN_SETUP_GUIDE, rSetupGuideBtn_, false);
        }

        rGeneralCard3_ = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderGeneralTab(const ui::UiPainter& p, const LayoutMetrics&) const {
    // Card 1: Hover Trigger
    p.drawCard(rGeneralCard1_);
    p.drawSectionLabel(rGenSec1_, trW(uiLang_, StrId::SetSecHoverTrigger));

    const auto& presets = shortcutPresets();
    std::wstring curShort = (shortcutIdx_ >= 0 && shortcutIdx_ < static_cast<int>(presets.size()))
        ? presets[shortcutIdx_].label : L"Ctrl + Shift + Alt";
    std::wstring lblShort = trW(uiLang_, StrId::SetLblHoldShortcut);
    std::wstring lblDelay = trW(uiLang_, StrId::SetLblHoldDelay);
    p.drawLabeledPicker(fShortcut_, lblShort.c_str(), curShort, L"",
                        activeDropdown_ == DropdownKind::Shortcut, isTargetHovered(ACT_SHORTCUT_DROP));
    p.drawLabeledInput(fHoldMs_, edHoldMs_, lblDelay.c_str(), true, L"ms");
    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_PREFETCH) {
            std::wstring pt = trW(uiLang_, StrId::SetTogglePrefetchTitle);
            std::wstring ps = trW(uiLang_, StrId::SetTogglePrefetchSub);
            p.drawToggle(t.rect, prefetchOn_, isTargetHovered(ACT_TOGGLE_PREFETCH), pt.c_str(), ps.c_str());
        }
    }

    // Card 2: Startup
    p.drawCard(rGeneralCardStartup_);
    p.drawSectionLabel(rGenSecStartup_, trW(uiLang_, StrId::SetSecStartup));
    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_LAUNCH_STARTUP) {
            std::wstring lt = trW(uiLang_, StrId::SetToggleLaunchStartupTitle);
            std::wstring ls = trW(uiLang_, StrId::SetToggleLaunchStartupSub);
            p.drawToggle(t.rect, launchAtStartup_, isTargetHovered(ACT_TOGGLE_LAUNCH_STARTUP), lt.c_str(), ls.c_str());
        } else if (t.kind == ACT_TOGGLE_START_MINIMIZED) {
            std::wstring mt = trW(uiLang_, StrId::SetToggleStartMinimizedTitle);
            std::wstring ms = trW(uiLang_, StrId::SetToggleStartMinimizedSub);
            p.drawToggle(t.rect, startMinimized_, isTargetHovered(ACT_TOGGLE_START_MINIMIZED), mt.c_str(), ms.c_str());
        }
    }

    // Card 3: Appearance & Languages (every rect directly from layoutGeneralTab — zero drift!)
    p.drawCard(rGeneralCard2_);
    p.drawSectionLabel(rGenSec2_, trW(uiLang_, StrId::SetSecAppearanceLang));

    p.drawVCentered(trW(uiLang_, StrId::SetLblTheme), ui::text::body(), rThemeRow_, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_THEME_SEG, 3), themeIdx_,
                    { trW(uiLang_, StrId::Auto), trW(uiLang_, StrId::Dark), trW(uiLang_, StrId::Light) });

    p.drawVCentered(trW(uiLang_, StrId::SetLblUiLanguage), ui::text::body(), rUiLangRow_, p.br.primary.Get());
    const auto& uiLangs = uiLanguagePresets();
    std::wstring curUiLang = localizedUiLangAutoLabel(uiLang_);
    if (uiLangIdx_ >= 0 && uiLangIdx_ < static_cast<int>(uiLangs.size())) {
        curUiLang = (std::string(uiLangs[uiLangIdx_].code) == "auto")
            ? localizedUiLangAutoLabel(uiLang_)
            : std::wstring(uiLangs[uiLangIdx_].nativeLabel);
    }
    p.drawPickerBox(rUiLangBtn_, nullptr, curUiLang, L"",
                    activeDropdown_ == DropdownKind::UiLang, isTargetHovered(ACT_UI_LANG_DROP));

    p.drawVCentered(trW(uiLang_, StrId::SetLblTargetLanguage), ui::text::body(), rTargetLangRow_, p.br.primary.Get());
    const auto& langs = targetLangPresets();
    std::wstring curLang = (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size()))
        ? langs[targetLangIdx_].label : L"Simplified Chinese";
    p.drawPickerBox(rTargetLangBtn_, nullptr, curLang, L"",
                    activeDropdown_ == DropdownKind::TargetLang, isTargetHovered(ACT_TARGET_LANG_DROP));

    p.drawVCentered(trW(uiLang_, StrId::SetLblSourceLanguages), ui::text::body(true), rSourceLangsHdr_, p.br.primary.Get());
    p.drawVCentered(trW(uiLang_, StrId::SetSourceLangHint), ui::text::caption(), rSourceLangsHint_, p.br.muted.Get());

    const auto& sources = sourceLanguagePresets();
    for (const auto& t : targets_) {
        if (t.kind != ACT_SOURCE_LANG_CHIP || t.index < 0 || t.index >= static_cast<int>(sources.size())) continue;
        bool sel = std::find(sourceLanguages_.begin(), sourceLanguages_.end(), sources[t.index].code) != sourceLanguages_.end();
        bool hov = isTargetHovered(ACT_SOURCE_LANG_CHIP, t.index, sources[t.index].code);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(t.rect.left, t.rect.top, t.rect.right, t.rect.bottom), ui::kRadiusControl, ui::kRadiusControl);
        p.rt->FillRoundedRectangle(rr, sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.ctrl.Get()));
        p.rt->DrawRoundedRectangle(rr, sel ? p.br.accentBd.Get() : p.br.border.Get(), sel ? 1.15f : 0.9f);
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
    p.drawSectionLabel(rGenSec3_, trW(uiLang_, StrId::SetSecPronunciation));
    for (const auto& t : targets_) {
        if (t.kind == ACT_TOGGLE_AUTOREAD) {
            std::wstring ar = trW(uiLang_, StrId::SetToggleAutoRead);
            p.drawToggle(t.rect, autoRead_, isTargetHovered(ACT_TOGGLE_AUTOREAD), ar.c_str());
        }
    }
    p.drawVCentered(trW(uiLang_, StrId::SetLblVoiceAccent), ui::text::body(), rTtsAccentRow_, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_TTS_ACCENT_SEG, 2), ttsAccentIdx_,
                    { trW(uiLang_, StrId::SetAccentUs), trW(uiLang_, StrId::SetAccentUk) });

    if (!rSetupGuideBtn_.empty()) {
        p.drawSecondaryBtn(rSetupGuideBtn_, trW(uiLang_, StrId::SetBtnRunSetupGuide),
                           isTargetHovered(ACT_RUN_SETUP_GUIDE), true, false, true);
    }
}

float SettingsWindow::layoutDictionariesTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // Card 1: Priority Order List
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        rDictSec1_ = card.addSectionHeader();

        float btnW = std::max({
            measureBtnW(StrId::SetBtnMoveUp, 100.0f, 14.0f),
            measureBtnW(StrId::SetBtnMoveDown, 100.0f, 14.0f),
            measureBtnW(StrId::Remove, 100.0f, 14.0f)
        });
        float listH = std::max(156.0f, static_cast<float>(dictList_.size()) * 40.0f + 16.0f);
        RectF splitRow = card.body().take(listH);

        ui::HStack split(splitRow, ui::kSpaceLG);
        RectF btnCol = split.takeRight(btnW, listH, ui::VAlign::Top);
        rDictBox_ = split.takeRemaining(listH, ui::VAlign::Top);

        ui::VStack listItems(ui::insetRect(rDictBox_, 8.0f, 8.0f), 6.0f);
        for (int i = 0; i < static_cast<int>(dictList_.size()); ++i) {
            addTarget(ACT_DICT_SELECT, listItems.take(34.0f), false, i);
        }

        ui::VStack btnStack(btnCol, 10.0f);
        addTarget(ACT_DICT_UP,     btnStack.take(ui::kControlH), false);
        addTarget(ACT_DICT_DOWN,   btnStack.take(ui::kControlH), false);
        addTarget(ACT_DICT_REMOVE, btnStack.take(ui::kControlH), false);

        rDictCard_ = card.finish();
    }

    // Card 2: Online Dictionary Catalog Launcher
    dictCatalogRows_.clear();
    if (dictDownloader_) {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        rDictSec2_ = card.addSectionHeader();
        rDictDesc2_ = card.body().take(20.0f, 6.0f);

        if (dictDlSnap_.active) {
            RectF dlRow = card.body().take(34.0f, ui::kSpaceMD);
            ui::HStack h(dlRow, 12.0f);
            addTarget(ACT_DICT_CANCEL_DL, h.takeRight(measureBtnW(StrId::Cancel, 84.0f, 14.0f), ui::kControlH, ui::VAlign::Center), false);
            rDictDlArea_ = h.takeRemaining();
        } else {
            RectF btnRow = card.body().take(ui::kButtonLgH, ui::kSpaceMD);
            float bw = measureBtnW(StrId::SetBtnBrowseDicts, 176.0f, 18.0f);
            addTarget(ACT_OPEN_DICT_CATALOG, { btnRow.left, btnRow.top, std::min(btnRow.right, btnRow.left + bw), btnRow.bottom }, false, 1);
            rDictDlArea_ = {};
        }
        rDictDownloadCard_ = card.finish();
    } else {
        rDictDownloadCard_ = {};
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderDictionariesTab(const ui::UiPainter& p, const LayoutMetrics&) const {
    p.drawCard(rDictCard_);
    p.drawSectionLabel(rDictSec1_, trW(uiLang_, StrId::SetSecDictPriority));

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
                D2D1_ROUNDED_RECT rrr = D2D1::RoundedRect(
                    D2D1::RectF(t.rect.left, t.rect.top, t.rect.right, t.rect.bottom),
                    ui::kRadiusControl, ui::kRadiusControl);
                p.rt->FillRoundedRectangle(rrr, sel ? p.br.accentSoft.Get() : p.br.ctrlHover.Get());
                if (sel) p.rt->DrawRoundedRectangle(rrr, p.br.accentBd.Get(), 0.85f);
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

    if (!rDictDownloadCard_.empty() && dictDownloader_) {
        p.drawCard(rDictDownloadCard_);
        p.drawSectionLabel(rDictSec2_, trW(uiLang_, StrId::SetSecDictDownload));
        p.drawVCentered(trW(uiLang_, StrId::SetDictBrowseCardSub), ui::text::caption(), rDictDesc2_, p.br.muted.Get());

        if (dictDlSnap_.active) {
            float pct = (dictDlSnap_.totalBytes > 0)
                ? static_cast<float>(static_cast<double>(dictDlSnap_.downloadedBytes) / static_cast<double>(dictDlSnap_.totalBytes))
                : 0.1f;
            std::wstring st = utf8ToWide(dictDlSnap_.displayName) + L" \x00B7 " +
                              std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%";
            ui::TwoLineSlot dlLines = ui::layoutTwoLines(rDictDlArea_, 16.0f, 7.0f, 5.0f);
            p.drawVCentered(st, ui::text::caption(), dlLines.line1, p.br.accentTxt.Get());
            p.drawProgressBar(dlLines.line2, pct);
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
        case ACT_TOGGLE_LAUNCH_STARTUP:
            launchAtStartup_ = !launchAtStartup_;
            footerNotice_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        case ACT_TOGGLE_START_MINIMIZED:
            startMinimized_ = !startMinimized_;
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
