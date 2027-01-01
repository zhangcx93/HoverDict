#include "ui/win/settings_window.h"
#include "ui/settings_presets.h"
#include "input/touchpad_gesture.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace hoverdict {

using namespace settings_ui;

namespace {

void drawSidebarIcon(ID2D1RenderTarget* rt, int tabIdx, float cx, float cy, ID2D1Brush* br) {
    if (tabIdx == 0) {
        // General: sliders
        rt->DrawLine(D2D1::Point2F(cx - 6.0f, cy - 3.5f), D2D1::Point2F(cx + 6.0f, cy - 3.5f), br, 1.3f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 2.0f, cy - 3.5f), 2.1f, 2.1f), br);
        rt->DrawLine(D2D1::Point2F(cx - 6.0f, cy + 3.5f), D2D1::Point2F(cx + 6.0f, cy + 3.5f), br, 1.3f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 2.5f, cy + 3.5f), 2.1f, 2.1f), br);
    } else if (tabIdx == 1) {
        // Languages: globe
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.0f, 6.0f), br, 1.25f);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.8f, 6.0f), br, 1.1f);
        rt->DrawLine(D2D1::Point2F(cx - 5.8f, cy), D2D1::Point2F(cx + 5.8f, cy), br, 1.1f);
    } else if (tabIdx == 2) {
        // AI Setup: spark/node
        rt->DrawLine(D2D1::Point2F(cx, cy - 6.0f), D2D1::Point2F(cx, cy + 6.0f), br, 1.4f);
        rt->DrawLine(D2D1::Point2F(cx - 6.0f, cy), D2D1::Point2F(cx + 6.0f, cy), br, 1.4f);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.0f, 3.0f), br, 1.25f);
    } else if (tabIdx == 3) {
        // Offline Dictionaries: book
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 5.5f, cy - 6.0f, cx + 5.5f, cy + 6.0f), 1.8f, 1.8f), br, 1.3f);
        rt->DrawLine(D2D1::Point2F(cx - 2.2f, cy - 6.0f), D2D1::Point2F(cx - 2.2f, cy + 6.0f), br, 1.2f);
    } else {
        // About: info circle
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.0f, 6.0f), br, 1.25f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 2.6f), 1.0f, 1.0f), br);
        rt->DrawLine(D2D1::Point2F(cx, cy - 0.5f), D2D1::Point2F(cx, cy + 3.4f), br, 1.35f);
    }
}

} // namespace

// =============================================================================
// Dropdown overlay state & selection
// =============================================================================

void SettingsWindow::openDropdown(DropdownKind kind, const RectF& anchorDocRect) {
    int tag = static_cast<int>(kind);
    if (dropdown_.isOpen() && dropdown_.tag() == tag) { closeDropdown(); return; }

    std::vector<DropdownItem> items;
    if (kind == DropdownKind::VisionModel) {
        for (const auto& m : installedModels_) {
            if (!m.hasVision()) continue;
            std::wstring sub = utf8ToWide(formatBytesHuman(m.totalBytes)) + L" \x00B7 " + trW(uiLang_, StrId::SetDropVisionTranslateTag);
            if (!m.mmprojPath.empty()) {
                size_t sl = m.mmprojPath.find_last_of("\\/");
                sub += L" \x00B7 " + utf8ToWide((sl == std::string::npos) ? m.mmprojPath : m.mmprojPath.substr(sl + 1));
            }
            items.push_back({ m.id, utf8ToWide(m.displayName), sub, m.id == selectedVisionId_ });
        }
        if (items.empty()) {
            items.push_back({ "", trW(uiLang_, StrId::SetDropNoVlmTitle), trW(uiLang_, StrId::SetDropNoVlmSub), false });
        }
    } else if (kind == DropdownKind::TranslateModel) {
        items.push_back({ "", trW(uiLang_, StrId::SetSameAsVision),
            trW(uiLang_, StrId::SetDropSameAsVisionSub), selectedTranslateId_.empty() });
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& m : installedModels_) {
                if (m.role == ModelRole::SpeechRecognition || m.role == ModelRole::TextToSpeech) continue;
                bool isTransOnly = (m.role == ModelRole::TranslatorOnly);
                if ((pass == 0 && !isTransOnly) || (pass == 1 && isTransOnly) || m.id == selectedVisionId_) continue;
                StrId tagId = m.isDedicatedMt ? StrId::SetDropDedicatedMtSplit
                            : (isTransOnly ? StrId::SetDropTextLlmSplit : StrId::SetDropVlmSplit);
                items.push_back({ m.id, utf8ToWide(m.displayName),
                    utf8ToWide(formatBytesHuman(m.totalBytes)) + L" \x00B7 " + trW(uiLang_, tagId),
                    m.id == selectedTranslateId_ });
            }
        }
    } else if (kind == DropdownKind::SpeechModel) {
        items.push_back({ "", trW(uiLang_, StrId::SetPickerAutoSpeech),
            trW(uiLang_, StrId::SetDownloadFromLibHint), selectedSpeechId_.empty() });
        for (const auto& m : installedModels_) {
            if (m.role != ModelRole::SpeechRecognition) continue;
            items.push_back({ m.id, utf8ToWide(m.displayName),
                utf8ToWide(formatBytesHuman(m.totalBytes)) + L" \x00B7 " + trW(uiLang_, StrId::SetRoleSpeech),
                m.id == selectedSpeechId_ });
        }
    } else if (kind == DropdownKind::TtsModel) {
        items.push_back({ "", trW(uiLang_, StrId::SetPickerSystemTts),
            trW(uiLang_, StrId::SetPickerSystemTtsSub), selectedTtsId_.empty() });
        for (const auto& m : installedModels_) {
            if (m.role != ModelRole::TextToSpeech) continue;
            items.push_back({ m.id, utf8ToWide(m.displayName),
                utf8ToWide(formatBytesHuman(m.totalBytes)) + L" \x00B7 " + trW(uiLang_, StrId::SetRoleTts),
                m.id == selectedTtsId_ });
        }
    } else if (kind == DropdownKind::GeminiTransModel) {
        const auto& gOpts = officialCloudTranslateOptions(cloudApiMode_);
        for (int i = 0; i < static_cast<int>(gOpts.size()); ++i) {
            items.push_back({ std::to_string(i),
                              utf8ToWide(gOpts[static_cast<size_t>(i)].displayName),
                              trW(uiLang_, cloudTranslateOptionSubId(cloudApiMode_, i)),
                              i == geminiTransIdx_ });
        }
    } else if (kind == DropdownKind::TouchpadGesture) {
        const auto curMode = parseTouchpadLookupMode(trackpadLookupGesture_);
        items.push_back({
            "quicklook",
            trW(uiLang_, touchpadCaps_.supportsForceClick
                ? StrId::SetTrackpadQuickLook : StrId::SetTrackpadThreeFingerTap),
            trW(uiLang_, StrId::SetTrackpadThreeFingerTapSub),
            curMode == TouchpadLookupMode::ThreeFingerOrForce
        });
        if (touchpadCaps_.supportsForceClick) {
            items.push_back({
                "force_click",
                trW(uiLang_, StrId::SetTrackpadForceClick),
                L"",
                curMode == TouchpadLookupMode::ForceClickOnly
            });
        }
        items.push_back({
            "off",
            trW(uiLang_, StrId::SetTrackpadOff),
            trW(uiLang_, StrId::SetTrackpadOffSub),
            curMode == TouchpadLookupMode::Off ||
                (curMode == TouchpadLookupMode::ForceClickOnly && !touchpadCaps_.supportsForceClick)
        });
    } else if (kind == DropdownKind::Shortcut) {
        const auto& presets = shortcutPresets();
        for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
            items.push_back({ std::to_string(i), presets[i].label, L"", i == shortcutIdx_ });
        }
    } else if (kind == DropdownKind::ParaDrag) {
        const auto& presets = paraDragPresets();
        for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
            items.push_back({ std::to_string(i), trW(uiLang_, presets[i].titleId),
                              trW(uiLang_, presets[i].subId), i == paraDragIdx_ });
        }
    } else if (kind == DropdownKind::ParaShortcut) {
        const auto& presets = paraShortcutPresets();
        for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
            std::wstring lbl = presets[i].label ? std::wstring(presets[i].label) : trW(uiLang_, StrId::SetParaTriggerOff);
            items.push_back({ std::to_string(i), lbl, L"", i == paraShortcutIdx_ });
        }
    } else if (kind == DropdownKind::CaptionShortcut) {
        const auto& presets = captionShortcutPresets();
        for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
            std::wstring lbl = presets[i].label ? std::wstring(presets[i].label) : trW(uiLang_, StrId::SetParaTriggerOff);
            items.push_back({ std::to_string(i), lbl, L"", i == captionShortcutIdx_ });
        }
    } else if (kind == DropdownKind::TargetLang) {
        const auto& langs = targetLanguagePresets();
        for (int i = 0; i < static_cast<int>(langs.size()); ++i) {
            items.push_back({ std::to_string(i), langs[i].label, L"", i == targetLangIdx_ });
        }
    } else if (kind == DropdownKind::UiLang) {
        const auto& uiLangs = uiLanguagePresets();
        for (int i = 0; i < static_cast<int>(uiLangs.size()); ++i) {
            std::wstring lbl = (std::string(uiLangs[i].code) == "auto")
                ? localizedUiLangAutoLabel(uiLang_) : std::wstring(uiLangs[i].nativeLabel);
            items.push_back({ std::to_string(i), lbl, L"", i == uiLangIdx_ });
        }
    }

    bool tall = (kind == DropdownKind::VisionModel || kind == DropdownKind::TranslateModel ||
                 kind == DropdownKind::SpeechModel || kind == DropdownKind::TtsModel ||
                 kind == DropdownKind::GeminiTransModel ||
                 kind == DropdownKind::ParaDrag || kind == DropdownKind::TouchpadGesture);
    const float effScrollY = scroll_.snappedDip(dpiScale_);
    RectF anchorWin{ anchorDocRect.left, anchorDocRect.top - effScrollY, anchorDocRect.right, anchorDocRect.bottom - effScrollY };
    dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
    dropdown_.open(tag, std::move(items), anchorWin,
                   sidebarW_ + 10.0f, clientW_ - 14.0f, kHeaderH, clientH_ - kFooterH - 6.0f,
                   tall ? kDropItemH : kDropItemCompactH, tall, 280.0f, 240.0f);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::closeDropdown() {
    previewErrorText_.clear();
    if (!dropdown_.close()) return;
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::handleDropdownPick(int idx) {
    const auto& items = dropdown_.items();
    if (idx < 0 || idx >= static_cast<int>(items.size())) { closeDropdown(); return; }
    const auto it = items[idx];
    const auto kind = static_cast<DropdownKind>(dropdown_.tag());

    auto pickPresetIdx = [&](int& slot, size_t count) {
        int picked = std::atoi(it.id.c_str());
        if (picked >= 0 && picked < static_cast<int>(count)) {
            slot = picked;
            footerNotice_.clear();
        }
    };

    if (kind == DropdownKind::VisionModel) {
        if (!it.id.empty()) {
            userPickedBuiltinModel_ = true;
            selectedVisionId_ = it.id;
            if (selectedTranslateId_ == selectedVisionId_) selectedTranslateId_.clear();
            applyBuiltinSelectionToWorkingConfig();
            footerNotice_.clear();
        }
    } else if (kind == DropdownKind::TranslateModel) {
        userPickedBuiltinModel_ = true;
        selectedTranslateId_ = it.id;
        applyBuiltinSelectionToWorkingConfig();
        footerNotice_.clear();
    } else if (kind == DropdownKind::SpeechModel) {
        userPickedBuiltinModel_ = true;
        selectedSpeechId_ = it.id;
        workingCfg_.ai.activeSpeechModelId = selectedSpeechId_;
        footerNotice_.clear();
    } else if (kind == DropdownKind::TtsModel) {
        stopVoicePreview();
        userPickedBuiltinModel_ = true;
        selectedTtsId_ = it.id;
        workingCfg_.ai.activeTtsModelId = selectedTtsId_;
        footerNotice_.clear();
    } else if (kind == DropdownKind::GeminiTransModel) {
        int picked = std::atoi(it.id.c_str());
        const auto& gOpts = officialCloudTranslateOptions(cloudApiMode_);
        if (picked >= 0 && picked < static_cast<int>(gOpts.size())) {
            geminiTransIdx_ = picked;
            applyOfficialCloudTranslateOption(workingCfg_, cloudApiMode_, geminiTransIdx_);
            cloudStatusText_.clear();
            cloudStatusKind_ = 0;
            footerNotice_.clear();
        }
    } else if (kind == DropdownKind::TtsSpeed) {
        const auto& presets = ttsSpeedPresets();
        int picked = std::atoi(it.id.c_str());
        if (picked >= 0 && picked < static_cast<int>(presets.size())) {
            stopVoicePreview();
            setConfiguredTtsSpeed(workingCfg_, activeVoicePlatform(), presets[static_cast<size_t>(picked)]);
            footerNotice_.clear();
        }
    } else if (kind == DropdownKind::TtsStyle) {
        const auto& presets = ttsStylePresets();
        int picked = std::atoi(it.id.c_str());
        if (picked >= 0 && picked < static_cast<int>(presets.size())) {
            stopVoicePreview();
            setConfiguredTtsStyle(workingCfg_, activeVoicePlatform(), presets[static_cast<size_t>(picked)]);
            footerNotice_.clear();
        }
    } else if (kind == DropdownKind::TouchpadGesture) {
        if (!it.id.empty()) {
            trackpadLookupGesture_ = it.id;
            footerNotice_.clear();
        }
    } else if (kind == DropdownKind::Shortcut) {
        pickPresetIdx(shortcutIdx_, shortcutPresets().size());
    } else if (kind == DropdownKind::ParaDrag) {
        pickPresetIdx(paraDragIdx_, paraDragPresets().size());
    } else if (kind == DropdownKind::ParaShortcut) {
        pickPresetIdx(paraShortcutIdx_, paraShortcutPresets().size());
    } else if (kind == DropdownKind::CaptionShortcut) {
        pickPresetIdx(captionShortcutIdx_, captionShortcutPresets().size());
    } else if (kind == DropdownKind::TargetLang) {
        pickPresetIdx(targetLangIdx_, targetLanguagePresets().size());
        activeDemoLangCode_.clear();
    } else if (kind == DropdownKind::UiLang) {
        int uIdx = std::atoi(it.id.c_str());
        const auto& uiLangs = uiLanguagePresets();
        if (uIdx >= 0 && uIdx < static_cast<int>(uiLangs.size())) {
            uiLangIdx_ = uIdx;
            workingCfg_.uiLanguage = uiLangs[uIdx].code;
            uiLang_ = resolveUiLanguage(workingCfg_.uiLanguage);
            surface_.setUiLanguage(uiLang_);
            dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
            updateEditCueBanners();
            if (hwnd_) SetWindowTextW(hwnd_, trW(uiLang_, StrId::SetWindowTitle).c_str());
            footerNotice_.clear();
        }
    }
    dropdown_.close();
    invalidateDirtyCache();
    relayoutAndRepaint();
}

// =============================================================================
// Frame layout & native EDIT positioning
// =============================================================================

SettingsWindow::LayoutMetrics SettingsWindow::computeMetrics() const {
    LayoutMetrics m;
    m.contentX = sidebarW_;
    float contentW = std::max(360.0f, clientW_ - m.contentX);
    m.cardLeft = m.contentX + kBodyPadX;
    m.cardW = std::max(310.0f, contentW - kBodyPadX * 2.0f);
    m.ix = m.cardLeft + kCardPadX;
    m.innerW = m.cardW - kCardPadX * 2.0f;
    m.footerTop = clientH_ - kFooterH;
    return m;
}

void SettingsWindow::computeLayout() {
    if (!hwnd_) return;
    if (!inDpiChange_) {
        dpiScale_ = ui::queryWindowDpiScale(hwnd_);
    }

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;
    sidebarW_ = (clientW_ >= 820.0f) ? 212.0f : 180.0f;
    chrome_.updateLayout(clientW_);

    LayoutMetrics m = computeMetrics();
    targets_.clear();
    aiLay_ = {};
    genLay_ = {};
    langLay_ = {};
    dictLay_ = {};
    aboutLay_ = {};

    // 1) Sidebar navigation stack (General, Languages, AI Setup, Dictionaries, About)
    {
        ui::VStack navStack(12.0f, kTitleBarH + 16.0f, sidebarW_ - 24.0f, 4.0f);
        for (int i = 0; i < 5; ++i) addTarget(ACT_NAV_TAB, navStack.take(36.0f), true, i);
    }

    // 2) Header row
    {
        ui::HStack hdrRow({ m.cardLeft, kTitleBarH, clientW_ - kBodyPadX, kHeaderH }, 10.0f);
        if (activeTab_ == Tab::Dictionaries) {
            if (dictDownloader_) {
                addTarget(ACT_OPEN_DICT_CATALOG, hdrRow.takeRight(measureBtnW(StrId::SetBtnBrowseDicts, 136.0f, 16.0f), ui::kControlH, ui::VAlign::Center), true, 0);
                addTarget(ACT_DICT_ADD, hdrRow.takeRight(measureBtnW(StrId::SetBtnAddDict, 108.0f, 16.0f), ui::kControlH, ui::VAlign::Center), true, 0);
            } else {
                addTarget(ACT_DICT_ADD, hdrRow.takeRight(measureBtnW(StrId::SetBtnAddDict, 118.0f, 16.0f), ui::kControlH, ui::VAlign::Center), true, 0);
            }
        }
        rHeaderTitleArea_ = hdrRow.takeRemaining();
    }

    // 3) Sticky footer row (Windows Save & Apply / Cancel convention)
    {
        ui::HStack footRow({ m.cardLeft, m.footerTop, clientW_ - kBodyPadX, clientH_ }, 10.0f);
        float saveW = measureBtnW(StrId::SaveAndApply, 114.0f, 18.0f);
        float cancelW = std::max(measureBtnW(StrId::Cancel, 80.0f, 16.0f), measureBtnW(StrId::Close, 80.0f, 16.0f));
        addTarget(ACT_SAVE,   footRow.takeRight(saveW, ui::kButtonLgH, ui::VAlign::Center), true);
        addTarget(ACT_CANCEL, footRow.takeRight(cancelW, ui::kButtonLgH, ui::VAlign::Center), true);
        rFooterTextArea_ = footRow.takeRemaining();
    }

    // 4) Tab scrollable body
    float y = kHeaderH + ui::kSpaceXL;
    if (activeTab_ == Tab::General)             y = layoutGeneralTab(m, y);
    else if (activeTab_ == Tab::Languages)      y = layoutLanguagesTab(m, y);
    else if (activeTab_ == Tab::AiSetup)        y = layoutAiSetupTab(m, y);
    else if (activeTab_ == Tab::Dictionaries)   y = layoutDictionariesTab(m, y);
    else                                        y = layoutAboutTab(m, y);

    bodyContentH_ = std::max(0.0f, y - kHeaderH);
    float viewH = std::max(80.0f, m.footerTop - kHeaderH);
    scroll_.syncMax(std::max(0.0f, bodyContentH_ - viewH), frameDriver_.isAnimating());
}

void SettingsWindow::positionNativeEdits() {
    if (!hwnd_) return;
    editHost_.ensureFont(dpiScale_, uiLang_);

    const float viewTop = kHeaderH + 2.0f;
    const float viewBot = clientH_ - kFooterH - 2.0f;
    const float effScrollY = scroll_.snappedDip(dpiScale_);

    auto placeDoc = [&](HWND h, const RectF& r, bool vis, float rightReserve = 10.0f) {
        editHost_.place(h, r, dpiScale_, vis, true, rightReserve, effScrollY, viewTop, viewBot);
    };

    bool extVis = (activeTab_ == Tab::AiSetup && activeProvider_ == AiProvider::ExternalLocal);
    bool extAsrApiVis = extVis && (extAsrModeIdx_ == 1);
    bool extTtsApiVis = extVis && (extTtsModeIdx_ == 2);
    bool cloudVis = (activeTab_ == Tab::AiSetup && activeProvider_ == AiProvider::CloudApi);
    bool cloudCustomVis = cloudVis && (cloudApiMode_ == CloudApiMode::Custom);
    bool cloudFastVis = cloudCustomVis && cloudFastPipeline_;
    bool ttsCloudVis = cloudVis && (ttsProviderIdx_ == 1);
    bool ttsCloudModelVis = ttsCloudVis && !isOfficialCloudTtsAuto();
    bool ttsCloudVoiceVis = ttsCloudVis && !isOfficialCloudTtsAuto();

    editHost_.beginBatch();
    placeDoc(edHoldMs_,             genLay_.fHoldMs.control,              activeTab_ == Tab::General, 32.0f);
    placeDoc(edExtEndpoint_,        aiLay_.fExtEndpoint.control,          extVis);
    placeDoc(edExtModel_,           aiLay_.fExtModel.control,             extVis);
    placeDoc(edExtTransEp_,         aiLay_.fExtTransEp.control,           extVis);
    placeDoc(edExtTransModel_,      aiLay_.fExtTransModel.control,        extVis);
    placeDoc(edExtApiKey_,          aiLay_.fExtApiKey.control,            extVis);
    placeDoc(edExtAsrEp_,           aiLay_.fExtAsrEp.control,             extAsrApiVis);
    placeDoc(edExtAsrModel_,        aiLay_.fExtAsrModel.control,          extAsrApiVis);
    placeDoc(edExtTtsEp_,           aiLay_.fExtTtsEp.control,             extTtsApiVis);
    placeDoc(edExtTtsModel_,        aiLay_.fExtTtsModel.control,          extTtsApiVis);
    placeDoc(edExtTtsVoice_,        aiLay_.fExtTtsVoice.control,          extTtsApiVis);
    placeDoc(edCloudEndpoint_,      aiLay_.fCloudEndpoint.control,        cloudCustomVis);
    placeDoc(edCloudModel_,         aiLay_.fCloudModel.control,           cloudCustomVis);
    placeDoc(edCloudApiKey_,        aiLay_.fCloudApiKey.control,          cloudVis);
    placeDoc(edCloudTransModel_,    aiLay_.fCloudTransModel.control,      cloudFastVis);
    placeDoc(edCloudDecisionModel_, aiLay_.fCloudDecisionModel.control,   cloudFastVis);
    placeDoc(edTtsCloudModel_,      aiLay_.fTtsCloudModel.control,        ttsCloudModelVis);
    placeDoc(edTtsCloudVoice_,      aiLay_.fTtsCloudVoice.control,        ttsCloudVoiceVis);
    editHost_.endBatch();
}

// =============================================================================
// Direct2D frame composition
// =============================================================================

void SettingsWindow::renderToDC(HDC targetDc) {
    if (!hwnd_ || !targetDc) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left, hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0 || !surface_.beginDraw(wPx, hPx, dpiScale_, false, nullptr, true)) return;

    const auto pal = ui::getPalette(dark_);
    const ui::UiBrushes& br = surface_.brushes(pal, dark_);
    ui::UiPainter p{ surface_.rt(), surface_.dwrite(), pal, surface_.formats(), br, dark_ };
    LayoutMetrics m = computeMetrics();
    const float effScrollY = scroll_.snappedDip(dpiScale_);

    p.rt->Clear(pal.canvasBg);
    renderSidebar(p);
    renderHeader(p, m);
    chrome_.renderCaptionButtons(hwnd_, surface_.rt(), pal, dpiScale_);

    p.rt->PushAxisAlignedClip(D2D1::RectF(m.contentX + 1.0f, kHeaderH + 1.0f, clientW_, m.footerTop),
                              D2D1_ANTIALIAS_MODE_ALIASED);
    p.rt->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, -effScrollY));
    if (activeTab_ == Tab::General)             renderGeneralTab(p, m);
    else if (activeTab_ == Tab::Languages)      renderLanguagesTab(p, m);
    else if (activeTab_ == Tab::AiSetup)        renderAiSetupTab(p, m);
    else if (activeTab_ == Tab::Dictionaries)   renderDictionariesTab(p, m);
    else                                        renderAboutTab(p, m);
    p.rt->SetTransform(D2D1::Matrix3x2F::Identity());
    p.rt->PopAxisAlignedClip();

    p.drawScrollbar({ m.contentX, kHeaderH, clientW_, m.footerTop }, effScrollY, scroll_.maxScroll, bodyContentH_);
    renderFooter(p, m);
    dropdown_.renderShadowOnParent(p);
    surface_.endDrawAndBlit(targetDc, wPx, hPx);
}

void SettingsWindow::renderSidebar(const ui::UiPainter& p) const {
    p.rt->FillRectangle(D2D1::RectF(0, 0, sidebarW_, clientH_), p.br.sidebar.Get());
    p.rt->DrawLine(D2D1::Point2F(sidebarW_, 0), D2D1::Point2F(sidebarW_, clientH_), p.br.div.Get(), 1.0f);
    p.drawHeaderBrand({ 0.0f, 0.0f, sidebarW_, kTitleBarH },
                      L"HoverDict", trW(uiLang_, StrId::Settings), dpiScale_, chrome_.isActive(), 16.0f);

    static const StrId kNavIds[5] = {
        StrId::SetTabGeneral, StrId::SetTabLanguages, StrId::SetTabAiSetup, StrId::SetTabDictionaries, StrId::SetTabAbout
    };
    for (const auto& t : targets_) {
        if (!t.sticky || t.kind != ACT_NAV_TAB || t.index < 0 || t.index > 4) continue;
        const RectF& nr = t.rect;
        bool sel = (static_cast<int>(activeTab_) == t.index);
        bool hov = isTargetHovered(ACT_NAV_TAB, t.index);
        if (sel || hov) {
            p.drawBox(nr, ui::kRadiusControl, sel ? p.br.accentSoft.Get() : p.br.ctrlHover.Get());
            if (sel) {
                float indTop = (nr.top + nr.bottom - 16.0f) * 0.5f;
                p.drawBox({ nr.left + 4.0f, indTop, nr.left + 7.0f, indTop + 16.0f }, 1.5f, p.br.accent.Get());
            }
        }
        drawSidebarIcon(p.rt, t.index, nr.left + 21.0f, (nr.top + nr.bottom) * 0.5f,
                        sel ? p.br.accentTxt.Get() : p.br.muted.Get());
        p.drawVCentered(trW(uiLang_, kNavIds[t.index]), ui::text::kNavItem(sel),
                        { nr.left + 38.0f, nr.top, nr.right - 20.0f, nr.bottom },
                        sel ? p.br.primary.Get() : p.br.sec.Get());
        if (t.index == 4 && (updateSnap_.updateAvailable || updateSnap_.readyToInstall)) {
            p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(nr.right - 12.0f, (nr.top + nr.bottom) * 0.5f), 3.5f, 3.5f),
                              p.br.success.Get());
        }
    }
}

void SettingsWindow::renderHeader(const ui::UiPainter& p, const LayoutMetrics& m) const {
    static const std::pair<StrId, StrId> kTabHdr[5] = {
        { StrId::SetHdrGenTitle,   StrId::SetHdrGenSub },
        { StrId::SetHdrLangTitle,  StrId::SetHdrLangSub },
        { StrId::SetHdrAiTitle,    StrId::SetHdrAiSub },
        { StrId::SetHdrDictTitle,  StrId::SetHdrDictSub },
        { StrId::SetHdrAboutTitle, StrId::SetHdrAboutSub }
    };
    const auto& hdrIds = kTabHdr[static_cast<int>(activeTab_)];
    ui::TwoLineSlot hdrLines = ui::layoutTwoLines(rHeaderTitleArea_, 22.0f, 17.0f, 3.0f);
    p.drawVCentered(trW(uiLang_, hdrIds.first), ui::text::title(), hdrLines.line1, p.br.primary.Get());
    p.drawVCentered(trW(uiLang_, hdrIds.second), ui::text::subtitle(), hdrLines.line2, p.br.muted.Get());

    for (const auto& t : targets_) {
        if (!t.sticky || t.rect.top < kTitleBarH || t.rect.top >= kHeaderH) continue;
        bool hov = isTargetHovered(t.kind, t.index);
        if (t.kind == ACT_OPEN_DICT_CATALOG) p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SetBtnBrowseDicts), hov);
        else if (t.kind == ACT_DICT_ADD) {
            if (dictDownloader_) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAddDict), hov);
            else p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAddDict), hov);
        }
    }
    p.rt->DrawLine(D2D1::Point2F(m.contentX, kHeaderH), D2D1::Point2F(clientW_, kHeaderH), p.br.div.Get(), 1.0f);
}

void SettingsWindow::renderFooter(const ui::UiPainter& p, const LayoutMetrics& m) const {
    p.rt->FillRectangle(D2D1::RectF(m.contentX + 1.0f, m.footerTop, clientW_, clientH_), p.br.canvas.Get());
    p.rt->DrawLine(D2D1::Point2F(m.contentX, m.footerTop), D2D1::Point2F(clientW_, m.footerTop), p.br.div.Get(), 1.0f);

    const bool canSave = hasPendingChanges();
    const RectF& leftArea = rFooterTextArea_;
    const float midY = (leftArea.top + leftArea.bottom) * 0.5f;

    if (dlSnap_.active || dictDlSnap_.active) {
        const bool isModelDl = dlSnap_.active;
        const uint64_t doneB = isModelDl ? dlSnap_.downloadedBytes : dictDlSnap_.downloadedBytes;
        const uint64_t totB  = isModelDl ? dlSnap_.totalBytes      : dictDlSnap_.totalBytes;
        const double   bps   = isModelDl ? dlSnap_.bytesPerSec     : dictDlSnap_.bytesPerSec;
        const std::string& dispName = isModelDl ? dlSnap_.displayName : dictDlSnap_.displayName;
        float pct = calcProgressFrac(doneB, totB);
        std::wstring txt = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt,
                                  utf8ToWide(dispName),
                                  std::to_wstring(static_cast<int>(std::round(pct * 100.0f))));
        std::wstring spd = ui::formatSpeed(bps);
        if (!spd.empty()) txt += L" \x00B7 " + spd;
        ui::TwoLineSlot dlLines = ui::layoutTwoLines(leftArea, 16.0f, 7.0f, 6.0f);
        p.drawVCentered(txt, ui::text::caption(), dlLines.line1, p.br.accentTxt.Get());
        p.drawProgressBar({ dlLines.line2.left, dlLines.line2.top,
                            std::min(dlLines.line2.right, dlLines.line2.left + 260.0f), dlLines.line2.bottom }, pct);
    } else if (!footerNotice_.empty() && footerNoticeKind_ == 3) {
        p.drawVCentered(footerNotice_, ui::text::caption(), leftArea, noticeBrush(p, footerNoticeKind_));
    } else if (hasPendingAiChanges() || canSave) {
        std::wstring pendTxt = hasPendingAiChanges()
            ? trFmtW(uiLang_, StrId::SetPendingFmt, selectedPipelineSummaryW())
            : trW(uiLang_, StrId::SetFooterDefaultTip);
        std::wstring unsavedLbl = trW(uiLang_, StrId::Unsaved);
        float pillW = p.measureBadgeW(unsavedLbl);
        p.drawPillCenteredY(leftArea.left, midY, unsavedLbl, p.br.warningSoft.Get(), p.br.warningBd.Get(), p.br.warning.Get());
        p.drawVCentered(pendTxt, ui::text::caption(),
                        { leftArea.left + pillW + 8.0f, leftArea.top, leftArea.right, leftArea.bottom },
                        p.br.warning.Get());
    } else if (!footerNotice_.empty()) {
        p.drawVCentered(footerNotice_, ui::text::caption(), leftArea, noticeBrush(p, footerNoticeKind_));
    } else if (activeTab_ != Tab::AiSetup) {
        p.drawVCentered(savedPipelineSummaryW(), ui::text::caption(), leftArea, p.br.muted.Get());
    } else {
        p.drawVCentered(trW(uiLang_, StrId::SetFooterDefaultTip), ui::text::caption(), leftArea, p.br.muted.Get());
    }

    for (const auto& t : targets_) {
        if (!t.sticky || t.rect.top < m.footerTop) continue;
        if (t.kind == ACT_CANCEL) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, canSave ? StrId::Cancel : StrId::Close), isTargetHovered(ACT_CANCEL));
        } else if (t.kind == ACT_SAVE) {
            p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SaveAndApply), canSave && isTargetHovered(ACT_SAVE), canSave);
        }
    }
}

} // namespace hoverdict
