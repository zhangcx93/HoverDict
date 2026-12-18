#include "ui/win/settings_window.h"
#include "ui/settings_presets.h"
#include "input/touchpad_gesture.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace hoverdict {

using namespace settings_ui;

// =============================================================================
// Tab 0: General (Common Settings)
// =============================================================================

float SettingsWindow::layoutGeneralTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // Card 1: Hover Trigger
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        genLay_.sec1 = card.addSectionHeader();
        if (touchpadCaps_.hasTouchpad) {
            genLay_.fTouchpadGesture = ui::makeLabeledField(card.body().take(ui::labeledFieldHeight(kInputH)), kInputH);
            addTarget(ACT_TOUCHPAD_GESTURE_DROP, genLay_.fTouchpadGesture.control, false);
        }
        ui::HStack row1Split(card.body().take(ui::labeledFieldHeight(kInputH)), ui::kSpaceLG);
        RectF delaySlot = row1Split.takeRight(148.0f);
        genLay_.fShortcut = ui::makeLabeledField(row1Split.takeRemaining(), kInputH);
        genLay_.fHoldMs   = ui::makeLabeledField(delaySlot, kInputH);
        addTarget(ACT_SHORTCUT_DROP, genLay_.fShortcut.control, false);
        addTarget(ACT_TOGGLE_AUTODISMISS, card.body().take(28.0f), false);
        addTarget(ACT_TOGGLE_HIGHLIGHT_WORD, card.body().take(28.0f, ui::kSpaceMD), false);
        genLay_.card1 = card.finish();
    }

    // Card 2: Paragraph Translation (Region Box)
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        genLay_.secPara = card.addSectionHeader();
        addTarget(ACT_TOGGLE_PARA_ENABLED, card.body().take(40.0f), false);

        auto cols = ui::splitColumns(card.body().take(ui::labeledFieldHeight(kInputH)), 2, ui::kSpaceLG);
        genLay_.fParaDrag        = ui::makeLabeledField(cols[0], kInputH);
        genLay_.fParaShortcut    = ui::makeLabeledField(cols[1], kInputH);
        genLay_.fCaptionShortcut = ui::makeLabeledField(card.body().take(ui::labeledFieldHeight(kInputH)), kInputH);
        addTarget(ACT_PARA_DRAG_DROP,        genLay_.fParaDrag.control, false);
        addTarget(ACT_PARA_SHORTCUT_DROP,    genLay_.fParaShortcut.control, false);
        addTarget(ACT_CAPTION_SHORTCUT_DROP, genLay_.fCaptionShortcut.control, false);

        float noteH = (card.body().width() >= 560.0f) ? 20.0f : 36.0f;
        genLay_.paraNote = card.body().take(noteH, 4.0f);
        genLay_.cardPara = card.finish();
    }

    // Card 3: Appearance & History
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        genLay_.secAppear = card.addSectionHeader();
        auto& body = card.body();
        const float ctrlW = std::min(316.0f, body.width() * 0.56f);
        {
            ui::HStack h(body.take(ui::kButtonLgH), ui::kSpaceMD);
            RectF segR = h.takeRight(ctrlW, ui::kButtonLgH, ui::VAlign::Center);
            genLay_.themeRow = h.takeRemaining();
            auto seg = ui::layoutSegmented(segR, 3);
            for (int i = 0; i < 3; ++i) addTarget(ACT_THEME_SEG, seg.items[i], false, i);
        }
        {
            ui::HStack h(body.take(ui::kButtonLgH), ui::kSpaceMD);
            RectF segR = h.takeRight(ctrlW, ui::kButtonLgH, ui::VAlign::Center);
            genLay_.capTransFontRow = h.takeRemaining();
            auto seg = ui::layoutSegmented(segR, 4);
            for (int i = 0; i < 4; ++i) addTarget(ACT_CAP_TRANS_FONT_SEG, seg.items[i], false, i);
        }
        {
            ui::HStack h(body.take(ui::kButtonLgH), ui::kSpaceMD);
            RectF segR = h.takeRight(ctrlW, ui::kButtonLgH, ui::VAlign::Center);
            genLay_.capTransBgRow = h.takeRemaining();
            auto seg = ui::layoutSegmented(segR, 3);
            for (int i = 0; i < 3; ++i) addTarget(ACT_CAP_TRANS_BG_SEG, seg.items[i], false, i);
        }
        addTarget(ACT_TOGGLE_HISTORY, body.take(44.0f), false);
        genLay_.cardAppear = card.finish();
    }

    // Card 4: Startup & Setup Guide
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        genLay_.secStartup = card.addSectionHeader();
        auto& body = card.body();
        addTarget(ACT_TOGGLE_LAUNCH_STARTUP, body.take(40.0f), false);
        addTarget(ACT_TOGGLE_START_MINIMIZED, body.take(40.0f), false);
        if (onOpenOnboarding_) {
            RectF row = body.take(ui::kControlH);
            float btnW = measureBtnW(StrId::SetBtnRunSetupGuide, 168.0f, 16.0f);
            genLay_.setupGuideBtn = { row.left, row.top, std::min(row.right, row.left + btnW), row.bottom };
            addTarget(ACT_RUN_SETUP_GUIDE, genLay_.setupGuideBtn, false);
        }
        genLay_.cardStartup = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderGeneralTab(const ui::UiPainter& p, const LayoutMetrics&) const {
    // Card 1: Hover Trigger
    p.drawCard(genLay_.card1);
    p.drawSectionLabel(genLay_.sec1, trW(uiLang_, StrId::SetSecHoverTrigger));
    if (touchpadCaps_.hasTouchpad) {
        const auto mode = parseTouchpadLookupMode(trackpadLookupGesture_);
        std::wstring curTp = trW(uiLang_, StrId::SetTrackpadOff);
        if (mode == TouchpadLookupMode::ThreeFingerOrForce) {
            curTp = trW(uiLang_, touchpadCaps_.supportsForceClick
                ? StrId::SetTrackpadQuickLook : StrId::SetTrackpadThreeFingerTap);
        } else if (mode == TouchpadLookupMode::ForceClickOnly && touchpadCaps_.supportsForceClick) {
            curTp = trW(uiLang_, StrId::SetTrackpadForceClick);
        }
        p.drawLabeledPicker(genLay_.fTouchpadGesture, trW(uiLang_, StrId::SetLblTrackpadGesture), curTp, L"",
                            isDropdownOpen(DropdownKind::TouchpadGesture), isTargetHovered(ACT_TOUCHPAD_GESTURE_DROP));
    }
    const auto& presets = shortcutPresets();
    std::wstring curShort = (shortcutIdx_ >= 0 && shortcutIdx_ < static_cast<int>(presets.size()))
        ? presets[shortcutIdx_].label : L"Ctrl + Shift + Alt";
    p.drawLabeledPicker(genLay_.fShortcut, trW(uiLang_, StrId::SetLblHoldShortcut), curShort, L"",
                        isDropdownOpen(DropdownKind::Shortcut), isTargetHovered(ACT_SHORTCUT_DROP));
    p.drawLabeledInput(genLay_.fHoldMs, edHoldMs_, trW(uiLang_, StrId::SetLblHoldDelay), true, L"ms");

    // Card 2: Paragraph Translation (Region Box)
    p.drawCard(genLay_.cardPara);
    p.drawSectionLabel(genLay_.secPara, trW(uiLang_, StrId::SetSecParagraphTranslate));
    {
        const auto& dragPresets = paraDragPresets();
        std::wstring curDrag = (paraDragIdx_ >= 0 && paraDragIdx_ < static_cast<int>(dragPresets.size()))
            ? trW(uiLang_, dragPresets[paraDragIdx_].titleId) : trW(uiLang_, StrId::SetParaDragMouse5);
        p.drawLabeledPicker(genLay_.fParaDrag, trW(uiLang_, StrId::SetLblParaDragTrigger), curDrag, L"",
                            isDropdownOpen(DropdownKind::ParaDrag), isTargetHovered(ACT_PARA_DRAG_DROP));

        const auto& shortPresets = paraShortcutPresets();
        std::wstring curParaShort = trW(uiLang_, StrId::SetParaTriggerOff);
        if (paraShortcutIdx_ >= 0 && paraShortcutIdx_ < static_cast<int>(shortPresets.size()) &&
            shortPresets[paraShortcutIdx_].label) {
            curParaShort = shortPresets[paraShortcutIdx_].label;
        }
        p.drawLabeledPicker(genLay_.fParaShortcut, trW(uiLang_, StrId::SetLblParaShortcut), curParaShort, L"",
                            isDropdownOpen(DropdownKind::ParaShortcut), isTargetHovered(ACT_PARA_SHORTCUT_DROP));

        const auto& capPresets = captionShortcutPresets();
        std::wstring curCapShort = trW(uiLang_, StrId::SetParaTriggerOff);
        if (captionShortcutIdx_ >= 0 && captionShortcutIdx_ < static_cast<int>(capPresets.size()) &&
            capPresets[captionShortcutIdx_].label) {
            curCapShort = capPresets[captionShortcutIdx_].label;
        }
        p.drawLabeledPicker(genLay_.fCaptionShortcut, trW(uiLang_, StrId::SetLblCaptionShortcut), curCapShort, L"",
                            isDropdownOpen(DropdownKind::CaptionShortcut), isTargetHovered(ACT_CAPTION_SHORTCUT_DROP));

        p.drawText(trW(uiLang_, StrId::SetParaTriggerNote), ui::text::captionWrap(),
                   genLay_.paraNote, p.br.muted.Get());
    }

    // Card 3: Appearance & History
    p.drawCard(genLay_.cardAppear);
    p.drawSectionLabel(genLay_.secAppear, trW(uiLang_, StrId::SetSecAppearanceHistory));
    p.drawVCentered(trW(uiLang_, StrId::SetLblTheme), ui::text::body(), genLay_.themeRow, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_THEME_SEG, 3), themeIdx_,
                    { trW(uiLang_, StrId::Auto), trW(uiLang_, StrId::Dark), trW(uiLang_, StrId::Light) });
    p.drawVCentered(trW(uiLang_, StrId::SetLblCapTransFont), ui::text::body(), genLay_.capTransFontRow, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_CAP_TRANS_FONT_SEG, 4), capTransFontIdx_,
                    { trW(uiLang_, StrId::CapColorWhite), trW(uiLang_, StrId::CapColorYellow),
                      trW(uiLang_, StrId::CapColorCyan),  trW(uiLang_, StrId::CapColorGreen) });
    p.drawVCentered(trW(uiLang_, StrId::SetLblCapTransBg), ui::text::body(), genLay_.capTransBgRow, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_CAP_TRANS_BG_SEG, 3), capTransBgIdx_,
                    { trW(uiLang_, StrId::CapBgOutline), trW(uiLang_, StrId::CapBgStrip), trW(uiLang_, StrId::CapBgShadow) });

    // Card 4: Startup
    p.drawCard(genLay_.cardStartup);
    p.drawSectionLabel(genLay_.secStartup, trW(uiLang_, StrId::SetSecStartup));
    if (!genLay_.setupGuideBtn.empty()) {
        p.drawSecondaryBtn(genLay_.setupGuideBtn, trW(uiLang_, StrId::SetBtnRunSetupGuide),
                           isTargetHovered(ACT_RUN_SETUP_GUIDE), true, false, true);
    }

    // Toggles
    struct ToggleRowSpec { int act; bool value; StrId titleId; StrId subId; };
    const ToggleRowSpec toggles[] = {
        { ACT_TOGGLE_AUTODISMISS,     autoDismiss_,     StrId::SetToggleAutoDismiss,         StrId::Count },
        { ACT_TOGGLE_HIGHLIGHT_WORD,  highlightWord_,   StrId::SetToggleHighlightWord,       StrId::Count },
        { ACT_TOGGLE_PARA_ENABLED,    paraEnabled_,     StrId::SetToggleParaEnabledTitle,    StrId::SetToggleParaEnabledSub },
        { ACT_TOGGLE_HISTORY,         historyEnabled_,  StrId::SetToggleHistoryTitle,        StrId::SetToggleHistorySub },
        { ACT_TOGGLE_LAUNCH_STARTUP,  launchAtStartup_, StrId::SetToggleLaunchStartupTitle,  StrId::SetToggleLaunchStartupSub },
        { ACT_TOGGLE_START_MINIMIZED, startMinimized_,  StrId::SetToggleStartMinimizedTitle, StrId::SetToggleStartMinimizedSub },
    };
    for (const auto& t : targets_) {
        if (t.sticky) continue;
        for (const auto& spec : toggles) {
            if (t.kind == spec.act) {
                p.drawToggle(t.rect, spec.value, isTargetHovered(spec.act), trW(uiLang_, spec.titleId),
                             spec.subId == StrId::Count ? std::wstring{} : trW(uiLang_, spec.subId));
                break;
            }
        }
    }
}

// =============================================================================
// Tab 1: Languages & Pronunciation
// =============================================================================

float SettingsWindow::layoutLanguagesTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // Card 1: Interface & Translation
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        langLay_.secDisplay = card.addSectionHeader();
        auto& body = card.body();
        const float ctrlW = std::min(280.0f, body.width() * 0.54f);
        {
            ui::HStack h(body.take(kInputH), ui::kSpaceMD);
            langLay_.uiLangBtn = h.takeRight(ctrlW, kInputH, ui::VAlign::Center);
            langLay_.uiLangRow = h.takeRemaining();
            addTarget(ACT_UI_LANG_DROP, langLay_.uiLangBtn, false);
        }
        {
            ui::HStack h(body.take(kInputH), ui::kSpaceMD);
            langLay_.targetLangBtn = h.takeRight(ctrlW, kInputH, ui::VAlign::Center);
            langLay_.targetLangRow = h.takeRemaining();
            addTarget(ACT_TARGET_LANG_DROP, langLay_.targetLangBtn, false);
        }
        langLay_.cardDisplay = card.finish();
    }

    // Card 2: Prioritized Lookup Languages
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        langLay_.secLookup = card.addSectionHeader();
        auto& body = card.body();
        langLay_.sourceLangsHint = body.take(18.0f, 4.0f);
        const auto& sources = sourceLanguagePresets();
        const int cols = (body.width() >= 480.0f) ? 4 : 3;
        const float chipGap = 10.0f, chipH = ui::kControlH;
        float gridH = ui::Grid(body.x(), body.nextY(10.0f), body.width(), cols, chipH, chipGap, chipGap)
                          .totalHeight(static_cast<int>(sources.size()));
        RectF sourceLangsBox = body.take(gridH, 10.0f);
        ui::Grid grid(sourceLangsBox.left, sourceLangsBox.top, sourceLangsBox.width(),
                      cols, chipH, chipGap, chipGap);
        for (int i = 0; i < static_cast<int>(sources.size()); ++i) {
            addTarget(ACT_SOURCE_LANG_CHIP, grid.cell(i), false, i, sources[i].code);
        }
        langLay_.cardLookup = card.finish();
    }

    // Card 3: Pronunciation (TTS)
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        langLay_.secTts = card.addSectionHeader();
        auto& body = card.body();
        addTarget(ACT_TOGGLE_AUTOREAD, body.take(28.0f), false);
        {
            ui::HStack h(body.take(ui::kButtonLgH), ui::kSpaceMD);
            RectF segR = h.takeRight(260.0f, ui::kButtonLgH, ui::VAlign::Center);
            langLay_.ttsAccentRow = h.takeRemaining();
            auto seg = ui::layoutSegmented(segR, 2);
            for (int i = 0; i < 2; ++i) addTarget(ACT_TTS_ACCENT_SEG, seg.items[i], false, i);
        }
        {
            ui::HStack h(body.take(ui::kButtonLgH), ui::kSpaceMD);
            RectF segR = h.takeRight(260.0f, ui::kButtonLgH, ui::VAlign::Center);
            langLay_.ttsEngineRow = h.takeRemaining();
            auto seg = ui::layoutSegmented(segR, 2);
            for (int i = 0; i < 2; ++i) addTarget(ACT_TTS_PROVIDER_SEG, seg.items[i], false, i);
        }
        if (ttsProviderIdx_ == 1) {
            if (isOfficialCloudTtsAuto()) {
                langLay_.fTtsCloudVoice = ui::makeLabeledField(body.take(ui::labeledFieldHeight(kInputH)), kInputH);
            } else {
                auto cols = ui::splitWeighted(body.take(ui::labeledFieldHeight(kInputH)), { 0.65f, 0.35f }, 14.0f);
                langLay_.fTtsCloudModel = ui::makeLabeledField(cols[0], kInputH);
                langLay_.fTtsCloudVoice = ui::makeLabeledField(cols[1], kInputH);
            }
            float hintH = (body.width() >= 540.0f) ? 20.0f : 34.0f;
            langLay_.ttsCloudHint = body.take(hintH, 4.0f);
        }
        langLay_.cardTts = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderLanguagesTab(const ui::UiPainter& p, const LayoutMetrics&) const {
    // Card 1: Interface & Translation
    p.drawCard(langLay_.cardDisplay);
    p.drawSectionLabel(langLay_.secDisplay, trW(uiLang_, StrId::SetSecLangDisplay));

    p.drawVCentered(trW(uiLang_, StrId::SetLblUiLanguage), ui::text::body(), langLay_.uiLangRow, p.br.primary.Get());
    const auto& uiLangs = uiLanguagePresets();
    std::wstring curUiLang = localizedUiLangAutoLabel(uiLang_);
    if (uiLangIdx_ >= 0 && uiLangIdx_ < static_cast<int>(uiLangs.size()) &&
        std::string(uiLangs[uiLangIdx_].code) != "auto") {
        curUiLang = uiLangs[uiLangIdx_].nativeLabel;
    }
    p.drawPickerBox(langLay_.uiLangBtn, curUiLang, L"",
                    isDropdownOpen(DropdownKind::UiLang), isTargetHovered(ACT_UI_LANG_DROP));

    p.drawVCentered(trW(uiLang_, StrId::SetLblTargetLanguage), ui::text::body(), langLay_.targetLangRow, p.br.primary.Get());
    const auto& langs = targetLanguagePresets();
    std::wstring curLang = (targetLangIdx_ >= 0 && targetLangIdx_ < static_cast<int>(langs.size()))
        ? langs[targetLangIdx_].label : L"Simplified Chinese";
    p.drawPickerBox(langLay_.targetLangBtn, curLang, L"",
                    isDropdownOpen(DropdownKind::TargetLang), isTargetHovered(ACT_TARGET_LANG_DROP));

    // Card 2: Prioritized Lookup Languages
    p.drawCard(langLay_.cardLookup);
    p.drawSectionLabel(langLay_.secLookup, trW(uiLang_, StrId::SetSecLangLookup));
    p.drawVCentered(trW(uiLang_, StrId::SetSourceLangHint), ui::text::caption(), langLay_.sourceLangsHint, p.br.muted.Get());

    // Card 3: Pronunciation (TTS)
    p.drawCard(langLay_.cardTts);
    p.drawSectionLabel(langLay_.secTts, trW(uiLang_, StrId::SetSecPronunciation));
    p.drawVCentered(trW(uiLang_, StrId::SetLblVoiceAccent), ui::text::body(), langLay_.ttsAccentRow, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_TTS_ACCENT_SEG, 2), ttsAccentIdx_,
                    { trW(uiLang_, StrId::SetAccentUs), trW(uiLang_, StrId::SetAccentUk) });
    p.drawVCentered(trW(uiLang_, StrId::SetLblTtsEngine), ui::text::body(), langLay_.ttsEngineRow, p.br.primary.Get());
    p.drawSegmented(collectSegments(ACT_TTS_PROVIDER_SEG, 2), ttsProviderIdx_,
                    { trW(uiLang_, StrId::SetTtsEngineSystem), trW(uiLang_, StrId::SetTtsEngineCloud) });
    if (ttsProviderIdx_ == 1) {
        if (!isOfficialCloudTtsAuto()) {
            p.drawLabeledInput(langLay_.fTtsCloudModel, edTtsCloudModel_, trW(uiLang_, StrId::SetLblTtsCloudModel));
        }
        p.drawLabeledInput(langLay_.fTtsCloudVoice, edTtsCloudVoice_, trW(uiLang_, StrId::SetLblTtsCloudVoice));
        p.drawText(trW(uiLang_, StrId::SetTtsCloudHint), ui::text::captionWrap(), langLay_.ttsCloudHint, p.br.muted.Get());
    }

    // Chips & TTS toggle
    const auto& sources = sourceLanguagePresets();
    for (const auto& t : targets_) {
        if (t.sticky) continue;
        if (t.kind == ACT_TOGGLE_AUTOREAD) {
            p.drawToggle(t.rect, autoRead_, isTargetHovered(ACT_TOGGLE_AUTOREAD), trW(uiLang_, StrId::SetToggleAutoRead));
        } else if (t.kind == ACT_SOURCE_LANG_CHIP && t.index >= 0 && t.index < static_cast<int>(sources.size())) {
            bool sel = std::find(sourceLanguages_.begin(), sourceLanguages_.end(), sources[t.index].code) != sourceLanguages_.end();
            bool hov = isTargetHovered(ACT_SOURCE_LANG_CHIP, t.index, sources[t.index].code);
            p.drawBox(t.rect, ui::kRadiusControl,
                      sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.ctrl.Get()),
                      sel ? p.br.accentBd.Get() : p.br.border.Get(), sel ? 1.15f : 0.9f);
            std::wstring lbl = sel ? (std::wstring(L"\x2713 ") + sources[t.index].nativeLabel) : sources[t.index].nativeLabel;
            p.drawCentered(lbl, ui::text::caption(sel), t.rect, sel ? p.br.accentTxt.Get() : p.br.primary.Get());
        }
    }
}

// =============================================================================
// Tab 3: Offline Dictionaries
// =============================================================================

float SettingsWindow::layoutDictionariesTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // Card 1: Priority Order List
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        dictLay_.sec1 = card.addSectionHeader();
        float btnW = std::max({
            measureBtnW(StrId::SetBtnMoveUp, 100.0f, 14.0f),
            measureBtnW(StrId::SetBtnMoveDown, 100.0f, 14.0f),
            measureBtnW(StrId::Remove, 100.0f, 14.0f)
        });
        float listH = std::max(156.0f, static_cast<float>(dicts_.size()) * 40.0f + 16.0f);
        ui::HStack split(card.body().take(listH), ui::kSpaceLG);
        RectF btnCol = split.takeRight(btnW, listH, ui::VAlign::Top);
        dictLay_.box = split.takeRemaining(listH, ui::VAlign::Top);

        ui::VStack listItems(ui::insetRect(dictLay_.box, 8.0f, 8.0f), 6.0f);
        for (int i = 0; i < static_cast<int>(dicts_.size()); ++i) {
            addTarget(ACT_DICT_SELECT, listItems.take(34.0f), false, i);
        }
        ui::VStack btnStack(btnCol, 10.0f);
        addTarget(ACT_DICT_UP,     btnStack.take(ui::kControlH), false);
        addTarget(ACT_DICT_DOWN,   btnStack.take(ui::kControlH), false);
        addTarget(ACT_DICT_REMOVE, btnStack.take(ui::kControlH), false);
        dictLay_.card = card.finish();
    }

    // Card 2: Online Dictionary Catalog Launcher
    if (dictDownloader_) {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        dictLay_.sec2 = card.addSectionHeader();
        dictLay_.desc2 = card.body().take(20.0f, 6.0f);
        if (dictDlSnap_.active) {
            ui::HStack h(card.body().take(34.0f, ui::kSpaceMD), 12.0f);
            addTarget(ACT_DICT_CANCEL_DL, h.takeRight(measureBtnW(StrId::Cancel, 84.0f, 14.0f), ui::kControlH, ui::VAlign::Center), false);
            dictLay_.dlArea = h.takeRemaining();
        } else {
            RectF btnRow = card.body().take(ui::kButtonLgH, ui::kSpaceMD);
            float bw = measureBtnW(StrId::SetBtnBrowseDicts, 176.0f, 18.0f);
            addTarget(ACT_OPEN_DICT_CATALOG, { btnRow.left, btnRow.top, std::min(btnRow.right, btnRow.left + bw), btnRow.bottom }, false, 1);
        }
        dictLay_.downloadCard = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderDictionariesTab(const ui::UiPainter& p, const LayoutMetrics&) const {
    p.drawCard(dictLay_.card);
    p.drawSectionLabel(dictLay_.sec1, trW(uiLang_, StrId::SetSecDictPriority));
    p.drawBox(dictLay_.box, ui::kRadiusInset, p.br.inset.Get(), p.br.insetBorder.Get());

    if (dicts_.empty()) {
        p.drawCentered(trW(uiLang_, StrId::SetNoDictsConfigured), ui::text::captionWrap(), dictLay_.box, p.br.muted.Get());
    } else {
        for (const auto& t : targets_) {
            if (t.kind != ACT_DICT_SELECT || t.index < 0 || t.index >= static_cast<int>(dicts_.size())) continue;
            bool sel = (t.index == selectedDictIdx_), hov = isTargetHovered(ACT_DICT_SELECT, t.index);
            if (sel || hov) {
                p.drawBox(t.rect, ui::kRadiusControl, sel ? p.br.accentSoft.Get() : p.br.ctrlHover.Get(),
                          sel ? p.br.accentBd.Get() : nullptr, 0.85f);
            }
            float midY = (t.rect.top + t.rect.bottom) * 0.5f;
            p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(t.rect.left + 12.0f, midY), 3.0f, 3.0f),
                              sel ? p.br.accent.Get() : p.br.muted.Get());
            p.drawVCentered(utf8ToWide(dicts_[t.index].path), ui::text::kListItem(sel),
                            { t.rect.left + 24.0f, t.rect.top, t.rect.right - 78.0f, t.rect.bottom },
                            sel ? p.br.accentTxt.Get() : p.br.primary.Get());
            if (dicts_[t.index].sizeBytes > 0) {
                p.drawVCentered(utf8ToWide(formatBytesHuman(dicts_[t.index].sizeBytes)), ui::text::caption(),
                                { t.rect.right - 76.0f, t.rect.top, t.rect.right - 10.0f, t.rect.bottom },
                                p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        }
    }

    bool hasSel = (selectedDictIdx_ >= 0 && selectedDictIdx_ < static_cast<int>(dicts_.size()));
    for (const auto& t : targets_) {
        if (t.sticky) continue;
        if (t.kind == ACT_DICT_UP) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnMoveUp), isTargetHovered(ACT_DICT_UP), hasSel && selectedDictIdx_ > 0);
        else if (t.kind == ACT_DICT_DOWN) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnMoveDown), isTargetHovered(ACT_DICT_DOWN), hasSel && selectedDictIdx_ + 1 < static_cast<int>(dicts_.size()));
        else if (t.kind == ACT_DICT_REMOVE) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Remove), isTargetHovered(ACT_DICT_REMOVE), hasSel, true);
    }

    if (!dictLay_.downloadCard.empty() && dictDownloader_) {
        p.drawCard(dictLay_.downloadCard);
        p.drawSectionLabel(dictLay_.sec2, trW(uiLang_, StrId::SetSecDictDownload));
        p.drawVCentered(trW(uiLang_, StrId::SetDictBrowseCardSub), ui::text::caption(), dictLay_.desc2, p.br.muted.Get());
        if (dictDlSnap_.active) {
            float pct = calcProgressFrac(dictDlSnap_.downloadedBytes, dictDlSnap_.totalBytes, 0.1f);
            std::wstring st = utf8ToWide(dictDlSnap_.displayName) + L" \x00B7 " +
                              std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%";
            ui::TwoLineSlot dlLines = ui::layoutTwoLines(dictLay_.dlArea, 16.0f, 7.0f, 5.0f);
            p.drawVCentered(st, ui::text::caption(), dlLines.line1, p.br.accentTxt.Get());
            p.drawProgressBar(dlLines.line2, pct);
            for (const auto& t : targets_) {
                if (t.kind == ACT_DICT_CANCEL_DL) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), isTargetHovered(ACT_DICT_CANCEL_DL), true, true);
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

bool SettingsWindow::handleGeneralLangOrDictAction(const ClickTarget& ct) {
    auto flipBool = [&](bool& v) {
        v = !v;
        footerNotice_.clear();
        InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    };

    switch (ct.kind) {
        case ACT_TOUCHPAD_GESTURE_DROP: openDropdown(DropdownKind::TouchpadGesture, genLay_.fTouchpadGesture.control); return true;
        case ACT_SHORTCUT_DROP:         openDropdown(DropdownKind::Shortcut, genLay_.fShortcut.control); return true;
        case ACT_PARA_DRAG_DROP:        openDropdown(DropdownKind::ParaDrag, genLay_.fParaDrag.control); return true;
        case ACT_PARA_SHORTCUT_DROP:    openDropdown(DropdownKind::ParaShortcut, genLay_.fParaShortcut.control); return true;
        case ACT_CAPTION_SHORTCUT_DROP: openDropdown(DropdownKind::CaptionShortcut, genLay_.fCaptionShortcut.control); return true;
        case ACT_UI_LANG_DROP:       openDropdown(DropdownKind::UiLang, langLay_.uiLangBtn); return true;
        case ACT_TARGET_LANG_DROP:   openDropdown(DropdownKind::TargetLang, langLay_.targetLangBtn); return true;
        case ACT_SOURCE_LANG_CHIP:
            if (!ct.strArg.empty()) {
                bool changed = false;
                auto it = std::find(sourceLanguages_.begin(), sourceLanguages_.end(), ct.strArg);
                if (it != sourceLanguages_.end()) {
                    if (sourceLanguages_.size() > 1) { sourceLanguages_.erase(it); changed = true; }
                } else {
                    sourceLanguages_.push_back(ct.strArg);
                    changed = true;
                }
                if (changed) { footerNotice_.clear(); InvalidateRect(hwnd_, nullptr, FALSE); }
            }
            return true;
        case ACT_THEME_SEG:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != themeIdx_) {
                themeIdx_ = ct.index;
                footerNotice_.clear();
                updateThemeVisuals();
            }
            return true;
        case ACT_CAP_TRANS_FONT_SEG:
            if (ct.index >= 0 && ct.index <= 3 && ct.index != capTransFontIdx_) {
                capTransFontIdx_ = ct.index;
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_CAP_TRANS_BG_SEG:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != capTransBgIdx_) {
                capTransBgIdx_ = ct.index;
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_TTS_ACCENT_SEG:
            if ((ct.index == 0 || ct.index == 1) && ct.index != ttsAccentIdx_) {
                ttsAccentIdx_ = ct.index;
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_TTS_PROVIDER_SEG:
            if ((ct.index == 0 || ct.index == 1) && ct.index != ttsProviderIdx_) {
                ttsProviderIdx_ = ct.index;
                footerNotice_.clear();
                relayoutAndRepaint();
            }
            return true;
        case ACT_TOGGLE_PARA_ENABLED:    return flipBool(paraEnabled_);
        case ACT_TOGGLE_HISTORY:         return flipBool(historyEnabled_);
        case ACT_TOGGLE_HIGHLIGHT_WORD:  return flipBool(highlightWord_);
        case ACT_TOGGLE_LAUNCH_STARTUP:  return flipBool(launchAtStartup_);
        case ACT_TOGGLE_START_MINIMIZED: return flipBool(startMinimized_);
        case ACT_TOGGLE_AUTOREAD:        return flipBool(autoRead_);
        case ACT_TOGGLE_AUTODISMISS:     return flipBool(autoDismiss_);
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
            std::string p = ui::browseForDictionaryFile(hwnd_, uiLang_);
            if (!p.empty()) {
                if (addDictionaryPath(toStoredPathUtf8(utf8ToWide(p)))) {
                    selectedDictIdx_ = static_cast<int>(dicts_.size()) - 1;
                }
                footerNotice_.clear();
                hoveredTargetIdx_ = -1;
                computeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        }
        case ACT_DICT_REMOVE:
            if (selectedDictIdx_ >= 0 && selectedDictIdx_ < static_cast<int>(dicts_.size())) {
                dicts_.erase(dicts_.begin() + selectedDictIdx_);
                if (selectedDictIdx_ >= static_cast<int>(dicts_.size())) selectedDictIdx_ = static_cast<int>(dicts_.size()) - 1;
                footerNotice_.clear();
                hoveredTargetIdx_ = -1;
                computeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_DICT_UP:
            if (selectedDictIdx_ > 0 && selectedDictIdx_ < static_cast<int>(dicts_.size())) {
                std::swap(dicts_[selectedDictIdx_], dicts_[selectedDictIdx_ - 1]);
                --selectedDictIdx_;
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_DICT_DOWN:
            if (selectedDictIdx_ >= 0 && selectedDictIdx_ + 1 < static_cast<int>(dicts_.size())) {
                std::swap(dicts_[selectedDictIdx_], dicts_[selectedDictIdx_ + 1]);
                ++selectedDictIdx_;
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_DICT_CANCEL_DL:
            if (dictDownloader_) {
                dictDownloader_->cancelDownload();
                dictDlSnap_ = dictDownloader_->downloadState();
                hoveredTargetIdx_ = -1;
                computeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        default: return false;
    }
}

} // namespace hoverdict
