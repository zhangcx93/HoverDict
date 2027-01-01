#include "ui/win/settings_window.h"
#include "ui/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutAiSetupTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);
    aiLay_.effectiveBanner = page.take(42.0f);

    // Card 1: Mutually exclusive 4-provider radio grid
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        aiLay_.provSecHdr = card.addSectionHeader();
        int cols = (card.body().width() >= 460.0f) ? 2 : 1;
        const float tileGap = ui::kSpaceMD, tileH = 64.0f;
        float gridH = ui::Grid(card.body().x(), card.body().nextY(), card.body().width(), cols, tileH, tileGap, tileGap).totalHeight(4);
        RectF gridSlot = card.body().take(gridH);
        ui::Grid grid(gridSlot.left, gridSlot.top, gridSlot.width(), cols, tileH, tileGap, tileGap);
        for (int i = 0; i < 4; ++i) {
            aiLay_.providerTiles[i] = grid.cell(i);
            addTarget(ACT_SELECT_PROVIDER, aiLay_.providerTiles[i], false, i);
        }
        aiLay_.providerCard = card.finish();
    }

    // Card 2: Exclusive configuration for the selected provider
    {
        const bool compactExt = (activeProvider_ == AiProvider::ExternalLocal);
        const bool compactCloud = (activeProvider_ == AiProvider::CloudApi);
        const float cardPadY = (compactExt || compactCloud) ? 14.0f : kCardPadY;
        const float cardGapY = compactExt ? 10.0f : (compactCloud ? 11.0f : ui::kSpaceLG);
        ui::CardBuilder card(page, kCardPadX, cardPadY, cardGapY);
        aiLay_.cfgSecHdr = card.addSectionHeader();
        auto& body = card.body();
        float fieldH = ui::labeledFieldHeight(kInputH);

        if (activeProvider_ == AiProvider::BuiltinLocal) {
            float pickerFieldH = ui::labeledFieldHeight(ui::kPickerTallH);
            if (body.width() >= 470.0f) {
                auto cols = ui::splitColumns(body.take(pickerFieldH), 2, ui::kSpaceLG);
                aiLay_.fVisionPicker    = ui::makeLabeledField(cols[0], ui::kPickerTallH);
                aiLay_.fTranslatePicker = ui::makeLabeledField(cols[1], ui::kPickerTallH);
                auto cols2 = ui::splitColumns(body.take(pickerFieldH), 2, ui::kSpaceLG);
                aiLay_.fSpeechPicker    = ui::makeLabeledField(cols2[0], ui::kPickerTallH);
                aiLay_.fTtsPicker       = ui::makeLabeledField(cols2[1], ui::kPickerTallH);
            } else {
                aiLay_.fVisionPicker    = ui::makeLabeledField(body.take(pickerFieldH), ui::kPickerTallH);
                aiLay_.fTranslatePicker = ui::makeLabeledField(body.take(pickerFieldH), ui::kPickerTallH);
                aiLay_.fSpeechPicker    = ui::makeLabeledField(body.take(pickerFieldH), ui::kPickerTallH);
                aiLay_.fTtsPicker       = ui::makeLabeledField(body.take(pickerFieldH), ui::kPickerTallH);
            }
            addTarget(ACT_OPEN_VISION_DROP, aiLay_.fVisionPicker.control, false);
            addTarget(ACT_OPEN_TRANS_DROP, aiLay_.fTranslatePicker.control, false);
            addTarget(ACT_OPEN_SPEECH_DROP, aiLay_.fSpeechPicker.control, false);
            addTarget(ACT_OPEN_TTS_DROP, aiLay_.fTtsPicker.control, false);

            // Platform-aware TTS Voice selector + Demo Language + Trial Play
            layoutVoiceSelectorRow(body, aiLay_.voiceBar, false, nullptr, 6.0f);

            // Model Library inset launcher row
            aiLay_.modelLibBox = body.take(62.0f);
            ui::HStack libH(ui::insetRect(aiLay_.modelLibBox, 14.0f, 0.0f), 12.0f);
            aiLay_.modelLibBtn = libH.takeRight(
                measureBtnW(StrId::SetBtnOpenModelLibrary, 142.0f, 18.0f),
                ui::kControlH, ui::VAlign::Center);
            addTarget(ACT_OPEN_MODEL_LIBRARY, aiLay_.modelLibBtn, false);

            // Friendly automatic runtime line (no confusing llama.cpp parameters)
            aiLay_.autoRuntimeLine = body.take(18.0f, ui::kSpaceSM);

            ui::HStack actRow(body.take(ui::kControlH, ui::kSpaceMD), ui::kSpaceMD);
            addTarget(ACT_BUILTIN_TEST, actRow.takeLeft(measureBtnW(StrId::SetBtnTestConn, 118.0f, 16.0f), ui::kControlH), false);
        } else if (activeProvider_ == AiProvider::ExternalLocal) {
            const float extInH = ui::kControlH;
            const float extFieldH = ui::labeledFieldHeight(extInH);
            ui::HStack presetRow(body.take(28.0f), ui::kSpaceSM);
            const auto& ep = externalPresets();
            for (int i = 0; i < static_cast<int>(ep.size()); ++i) {
                addTarget(ACT_EXT_PRESET, presetRow.takeLeft(measureBtnW(ep[i].label, 110.0f, 14.0f), 28.0f), false, i);
            }
            addTarget(ACT_EXT_AUTO_DETECT, presetRow.takeRight(measureBtnW(StrId::SetBtnAutoDetect, 134.0f, 14.0f), 28.0f), false);

            auto r1 = ui::splitWeighted(body.take(extFieldH), { 0.62f, 0.38f }, 14.0f);
            aiLay_.fExtEndpoint = ui::makeLabeledField(r1[0], extInH);
            aiLay_.fExtModel    = ui::makeLabeledField(r1[1], extInH);

            auto r2 = ui::splitWeighted(body.take(extFieldH), { 0.62f, 0.38f }, 14.0f);
            aiLay_.fExtTransEp    = ui::makeLabeledField(r2[0], extInH);
            aiLay_.fExtTransModel = ui::makeLabeledField(r2[1], extInH);

            aiLay_.fExtApiKey = ui::makeLabeledField(body.take(extFieldH), extInH);
            addTarget(ACT_TOGGLE_EXT_VISION, body.take(28.0f, ui::kSpaceSM), false);

            // Live Caption Speech (ASR): Local Neural (On-Demand) | External API
            {
                ui::HStack h(body.take(ui::kButtonLgH, ui::kSpaceSM), ui::kSpaceMD);
                RectF segR = h.takeRight(248.0f, ui::kButtonLgH, ui::VAlign::Center);
                aiLay_.extAsrEngineRow = h.takeRemaining();
                auto seg = ui::layoutSegmented(segR, 2);
                for (int i = 0; i < 2; ++i) addTarget(ACT_EXT_ASR_MODE_SEG, seg.items[i], false, i);
            }
            const float pickerFieldH = ui::labeledFieldHeight(ui::kPickerTallH);
            if (extAsrModeIdx_ == 0) {
                aiLay_.fSpeechPicker = ui::makeLabeledField(body.take(pickerFieldH, 6.0f), ui::kPickerTallH);
                addTarget(ACT_OPEN_SPEECH_DROP, aiLay_.fSpeechPicker.control, false);
            } else {
                auto ra = ui::splitWeighted(body.take(extFieldH, 6.0f), { 0.62f, 0.38f }, 14.0f);
                aiLay_.fExtAsrEp    = ui::makeLabeledField(ra[0], extInH);
                aiLay_.fExtAsrModel = ui::makeLabeledField(ra[1], extInH);
            }

            // Pronunciation Voice (TTS): System | Local Neural | External API
            {
                ui::HStack h(body.take(ui::kButtonLgH, ui::kSpaceSM), ui::kSpaceMD);
                RectF segR = h.takeRight(316.0f, ui::kButtonLgH, ui::VAlign::Center);
                aiLay_.extTtsEngineRow = h.takeRemaining();
                auto seg = ui::layoutSegmented(segR, 3);
                for (int i = 0; i < 3; ++i) addTarget(ACT_EXT_TTS_MODE_SEG, seg.items[i], false, i);
            }
            if (extTtsModeIdx_ == 0) {
                layoutVoiceSelectorRow(body, aiLay_.voiceBar, false, nullptr, 6.0f);
            } else if (extTtsModeIdx_ == 1) {
                aiLay_.fTtsPicker = ui::makeLabeledField(body.take(pickerFieldH, 6.0f), ui::kPickerTallH);
                addTarget(ACT_OPEN_TTS_DROP, aiLay_.fTtsPicker.control, false);
                layoutVoiceSelectorRow(body, aiLay_.voiceBar, false, nullptr, 6.0f);
            } else if (extTtsModeIdx_ == 2) {
                auto rt = ui::splitWeighted(body.take(extFieldH, 6.0f), { 0.56f, 0.44f }, 14.0f);
                aiLay_.fExtTtsEp    = ui::makeLabeledField(rt[0], extInH);
                aiLay_.fExtTtsModel = ui::makeLabeledField(rt[1], extInH);
                layoutVoiceSelectorRow(body, aiLay_.voiceBar, true, &aiLay_.fExtTtsVoice, 6.0f);
            }

            // Model Library launcher whenever Local Neural ASR or Local Neural TTS is active
            if (extAsrModeIdx_ == 0 || extTtsModeIdx_ == 1) {
                aiLay_.modelLibBox = body.take(62.0f, ui::kSpaceSM);
                ui::HStack libH(ui::insetRect(aiLay_.modelLibBox, 14.0f, 0.0f), 12.0f);
                aiLay_.modelLibBtn = libH.takeRight(
                    measureBtnW(StrId::SetBtnOpenModelLibrary, 142.0f, 18.0f),
                    ui::kControlH, ui::VAlign::Center);
                addTarget(ACT_OPEN_MODEL_LIBRARY, aiLay_.modelLibBtn, false);
            }

            ui::HStack actRow(body.take(ui::kControlH, 10.0f), ui::kSpaceMD);
            addTarget(ACT_EXT_TEST, actRow.takeLeft(measureBtnW(StrId::SetBtnTestConn, 118.0f, 16.0f), ui::kControlH), false);
        } else if (activeProvider_ == AiProvider::CloudApi) {
            aiLay_.cloudServiceLbl = body.take(16.0f);
            auto modeSeg = ui::layoutSegmented(body.take(ui::kButtonLgH, 5.0f), 4);
            for (int i = 0; i < 4; ++i) addTarget(ACT_CLOUD_MODE_SEG, modeSeg.items[i], false, i);

            if (cloudApiMode_ != CloudApiMode::Custom) {
                aiLay_.fCloudApiKey = ui::makeLabeledField(body.take(fieldH), kInputH);
                if (officialCloudModeHasTranslateOptions(cloudApiMode_)) {
                    const float pickerFieldH = ui::labeledFieldHeight(ui::kPickerTallH);
                    aiLay_.fGeminiTransPicker = ui::makeLabeledField(body.take(pickerFieldH, 6.0f), ui::kPickerTallH);
                    addTarget(ACT_OPEN_GEMINI_TRANS_DROP, aiLay_.fGeminiTransPicker.control, false);
                }
                aiLay_.cloudOfficialCard = body.take(62.0f, ui::kSpaceSM);
                addTarget(ACT_TOGGLE_CLOUD_VISION, body.take(28.0f, ui::kSpaceSM), false);
            } else {
                const auto& cp = cloudPresets();
                ui::HStack presetRow(body.take(30.0f), ui::kSpaceSM);
                float remW = body.width();
                for (int i = 0; i < static_cast<int>(cp.size()); ++i) {
                    const float bw = measureBtnW(cp[i].label, 72.0f, 12.0f);
                    if (i > 0 && bw > remW) {
                        presetRow = ui::HStack(body.take(30.0f, 6.0f), ui::kSpaceSM);
                        remW = body.width();
                    }
                    addTarget(ACT_CLOUD_PRESET, presetRow.takeLeft(bw, 30.0f), false, i);
                    remW = std::max(0.0f, remW - bw - ui::kSpaceSM);
                }
                aiLay_.fCloudEndpoint = ui::makeLabeledField(body.take(fieldH), kInputH);
                auto r2 = ui::splitWeighted(body.take(fieldH), { 0.48f, 0.52f }, 14.0f);
                aiLay_.fCloudModel  = ui::makeLabeledField(r2[0], kInputH);
                aiLay_.fCloudApiKey = ui::makeLabeledField(r2[1], kInputH);

                addTarget(ACT_TOGGLE_CLOUD_VISION, body.take(28.0f, ui::kSpaceSM), false);
                addTarget(ACT_TOGGLE_CLOUD_FAST, body.take(40.0f, 6.0f), false);
                if (cloudFastPipeline_) {
                    auto r3 = ui::splitWeighted(body.take(fieldH), { 0.50f, 0.50f }, 14.0f);
                    aiLay_.fCloudTransModel    = ui::makeLabeledField(r3[0], kInputH);
                    aiLay_.fCloudDecisionModel = ui::makeLabeledField(r3[1], kInputH);
                }
            }
            {
                ui::HStack h(body.take(ui::kButtonLgH, ui::kSpaceSM), ui::kSpaceMD);
                RectF segR = h.takeRight(248.0f, ui::kButtonLgH, ui::VAlign::Center);
                aiLay_.ttsEngineRow = h.takeRemaining();
                auto seg = ui::layoutSegmented(segR, 2);
                for (int i = 0; i < 2; ++i) addTarget(ACT_TTS_PROVIDER_SEG, seg.items[i], false, i);
            }
            if (ttsProviderIdx_ == 0) {
                layoutVoiceSelectorRow(body, aiLay_.voiceBar, false, nullptr, 6.0f);
            } else if (ttsProviderIdx_ == 1) {
                if (isOfficialCloudTtsAuto()) {
                    layoutVoiceSelectorRow(body, aiLay_.voiceBar, false, nullptr, 6.0f);
                } else {
                    aiLay_.fTtsCloudModel = ui::makeLabeledField(body.take(fieldH, 6.0f), kInputH);
                    layoutVoiceSelectorRow(body, aiLay_.voiceBar, true, &aiLay_.fTtsCloudVoice, 6.0f);
                }
                float hintH = (body.width() >= 540.0f) ? 18.0f : 32.0f;
                aiLay_.ttsCloudHint = body.take(hintH, 4.0f);
            }
            ui::HStack actRow(body.take(ui::kControlH, ui::kSpaceSM), ui::kSpaceMD);
            addTarget(ACT_CLOUD_TEST, actRow.takeLeft(measureBtnW(StrId::SetBtnTestConn, 118.0f, 16.0f), ui::kControlH), false);
        } else {
            aiLay_.offlineDesc = body.take(40.0f);
        }
        aiLay_.configCard = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderAiSetupTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    // 1) Active Pipeline strip
    {
        p.drawCard(aiLay_.effectiveBanner, false, ui::kRadiusInset);
        RectF inner = ui::insetRect(aiLay_.effectiveBanner, 16.0f, 0.0f);
        const float midY = (inner.top + inner.bottom) * 0.5f;
        p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(inner.left + 4.0f, midY), 3.75f, 3.75f), p.br.success.Get());
        float px = inner.left + 15.0f;
        float pw = p.drawPillCenteredY(px, midY, trW(uiLang_, StrId::InEffect),
                                       p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
        p.drawVCentered(savedPipelineSummaryW(), ui::text::caption(true),
                        { px + pw + 10.0f, inner.top, inner.right, inner.bottom }, p.br.primary.Get());
    }

    // 2) Card 1: 4-provider radio grid
    p.drawCard(aiLay_.providerCard);
    p.drawSectionLabel(aiLay_.provSecHdr, trW(uiLang_, StrId::SetSecAiProvider));

    struct ProvMeta { AiProvider prov; StrId titleId, subId; };
    static const ProvMeta kProviders[4] = {
        { AiProvider::BuiltinLocal,  StrId::SetProvBuiltinTitle,  StrId::SetProvBuiltinSub },
        { AiProvider::ExternalLocal, StrId::SetProvExternalTitle, StrId::SetProvExternalSub },
        { AiProvider::CloudApi,      StrId::SetProvCloudTitle,    StrId::SetProvCloudSub },
        { AiProvider::Off,           StrId::SetProvOffTitle,      StrId::SetProvOffSub }
    };
    const AiProvider savedProvider = savedCfg_.ai.effectiveProvider();
    std::wstring activeBadge = trW(uiLang_, StrId::Active);

    for (int i = 0; i < 4; ++i) {
        const RectF& tr = aiLay_.providerTiles[i];
        bool sel = (activeProvider_ == kProviders[i].prov);
        bool hov = isTargetHovered(ACT_SELECT_PROVIDER, i);
        p.drawBox(tr, ui::kRadiusInset,
                  sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.inset.Get()),
                  sel ? p.br.accent.Get() : p.br.insetBorder.Get(), sel ? 1.35f : 1.0f);

        ui::HStack tileRow(ui::insetRect(tr, 14.0f, 10.0f), 12.0f);
        RectF radioBox = tileRow.takeLeft(16.0f);
        float rCx = (radioBox.left + radioBox.right) * 0.5f, rCy = (radioBox.top + radioBox.bottom) * 0.5f;
        p.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rCx, rCy), 7.25f, 7.25f),
                          sel ? p.br.accent.Get() : p.br.muted.Get(), 1.5f);
        if (sel) p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rCx, rCy), 3.75f, 3.75f), p.br.accent.Get());

        ui::TwoLineSlot lines = ui::layoutTwoLines(tileRow.takeRemaining(), 20.0f, 16.0f, 3.0f);
        RectF titleR = lines.line1;
        if (savedProvider == kProviders[i].prov) {
            float bw = p.measureBadgeW(activeBadge);
            p.drawPillCenteredY(lines.line1.right - bw, (lines.line1.top + lines.line1.bottom) * 0.5f, activeBadge,
                                p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
            titleR.right = std::max(titleR.left, lines.line1.right - bw - 8.0f);
        }
        p.drawVCentered(trW(uiLang_, kProviders[i].titleId), ui::text::kTileTitle(sel),
                        titleR, sel ? p.br.primary.Get() : p.br.sec.Get());
        p.drawVCentered(trW(uiLang_, kProviders[i].subId), ui::text::caption(), lines.line2, p.br.muted.Get());
    }

    // 3) Card 2: Provider-specific configuration
    p.drawCard(aiLay_.configCard, false);

    auto drawSpeechPickerField = [&]() {
        const InstalledModel* sm = findInstalledById(selectedSpeechId_);
        if (!sm) {
            for (const auto& inst : installedModels_) {
                if (inst.role == ModelRole::SpeechRecognition && (!sm || inst.totalBytes > sm->totalBytes)) sm = &inst;
            }
        }
        std::wstring sTitle = sm
            ? (selectedSpeechId_.empty() ? (trW(uiLang_, StrId::Auto) + L" (" + utf8ToWide(sm->displayName) + L")")
                                         : utf8ToWide(sm->displayName))
            : trW(uiLang_, activeProvider_ == AiProvider::ExternalLocal ? StrId::SetPickerAutoSpeech : StrId::SetPickerNoSpeech);
        std::wstring sSub = sm
            ? (utf8ToWide(formatBytesHuman(sm->totalBytes)) + L" \x00B7 " + trW(uiLang_, StrId::SetRoleSpeech))
            : (trW(uiLang_, StrId::SetTabModelLibrary) + L" \x00B7 Qwen3-ASR 1.7B / 0.6B");
        p.drawLabeledPicker(aiLay_.fSpeechPicker, trW(uiLang_, StrId::SetLblSpeechPicker), sTitle, sSub,
                            isDropdownOpen(DropdownKind::SpeechModel), isTargetHovered(ACT_OPEN_SPEECH_DROP));
    };

    auto drawTtsPickerField = [&]() {
        const InstalledModel* ttsm = findInstalledById(selectedTtsId_);
        if (ttsm && ttsm->role != ModelRole::TextToSpeech) ttsm = nullptr;
        std::wstring ttsTitle = ttsm ? utf8ToWide(ttsm->displayName) : trW(uiLang_, StrId::SetPickerSystemTts);
        std::wstring ttsSub = ttsm
            ? (utf8ToWide(formatBytesHuman(ttsm->totalBytes)) + L" \x00B7 " + trW(uiLang_, StrId::SetRoleTts))
            : trW(uiLang_, StrId::SetPickerSystemTtsSub);
        p.drawLabeledPicker(aiLay_.fTtsPicker, trW(uiLang_, StrId::SetLblTtsPicker), ttsTitle, ttsSub,
                            isDropdownOpen(DropdownKind::TtsModel), isTargetHovered(ACT_OPEN_TTS_DROP));
    };

    auto drawModelLibLauncherRow = [&]() {
        p.drawBox(aiLay_.modelLibBox, ui::kRadiusInset, p.br.inset.Get(), p.br.insetBorder.Get());
        RectF libTextR{ aiLay_.modelLibBox.left + 14.0f, aiLay_.modelLibBox.top + 10.0f,
                        aiLay_.modelLibBtn.left - 12.0f, aiLay_.modelLibBox.bottom - 10.0f };
        ui::TwoLineSlot libLines = ui::layoutTwoLines(libTextR, 20.0f, 16.0f, 3.0f);
        p.drawVCentered(trW(uiLang_, StrId::SetTabModelLibrary), ui::text::cardTitle(), libLines.line1, p.br.primary.Get());
        std::wstring libSub = installedModels_.empty()
            ? trW(uiLang_, StrId::SetModelLibRowSubEmpty)
            : trFmtW(uiLang_, StrId::SetModelLibRowSubFmt,
                     std::to_wstring(installedModels_.size()),
                     utf8ToWide(formatBytesHuman(totalStorageBytes_)));
        p.drawVCentered(libSub, ui::text::caption(), libLines.line2, p.br.muted.Get());
        p.drawPrimaryBtn(aiLay_.modelLibBtn, trW(uiLang_, StrId::SetBtnOpenModelLibrary),
                         isTargetHovered(ACT_OPEN_MODEL_LIBRARY));
    };

    if (activeProvider_ == AiProvider::BuiltinLocal) {
        p.drawSectionLabel(aiLay_.cfgSecHdr, trW(uiLang_, StrId::SetSecBuiltinCfg));
        const InstalledModel* vm = findInstalledById(selectedVisionId_);
        const InstalledModel* tm = findInstalledById(selectedTranslateId_);

        std::wstring vTitle = vm ? utf8ToWide(vm->displayName) : trW(uiLang_, StrId::SetNoVisionInstalled);
        std::wstring vSub = vm ? (utf8ToWide(formatBytesHuman(vm->totalBytes)) + L" \x00B7 " + trW(uiLang_, StrId::SetTagLocalVlm))
                               : trW(uiLang_, StrId::SetDownloadFromLibHint);
        std::wstring tTitle = tm ? utf8ToWide(tm->displayName) : trW(uiLang_, StrId::SetSameAsVision);
        std::wstring tSub = tm
            ? (utf8ToWide(formatBytesHuman(tm->totalBytes)) + L" \x00B7 " +
               trW(uiLang_, tm->isDedicatedMt ? StrId::SetDropDedicatedMtSplit : StrId::SetTagSplitTranslator))
            : trW(uiLang_, StrId::SetSingleModelSub);

        p.drawLabeledPicker(aiLay_.fVisionPicker, trW(uiLang_, StrId::SetLblVisionModel), vTitle, vSub,
                            isDropdownOpen(DropdownKind::VisionModel), isTargetHovered(ACT_OPEN_VISION_DROP));
        p.drawLabeledPicker(aiLay_.fTranslatePicker, trW(uiLang_, StrId::SetLblTranslateModel), tTitle, tSub,
                            isDropdownOpen(DropdownKind::TranslateModel), isTargetHovered(ACT_OPEN_TRANS_DROP));
        drawSpeechPickerField();
        drawTtsPickerField();
        renderVoiceSelectorRow(p, aiLay_.voiceBar, false, nullptr, nullptr);
        drawModelLibLauncherRow();

        // Automatic hardware & runtime summary
        p.drawVCentered(formatAutoHwSummaryLocalized(uiLang_, hwInv_), ui::text::caption(),
                        aiLay_.autoRuntimeLine, p.br.muted.Get());

        for (const auto& t : targets_) {
            if (t.kind == ACT_BUILTIN_TEST) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_BUILTIN_TEST));
                if (!builtinStatusText_.empty()) {
                    p.drawVCentered(builtinStatusText_, ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom },
                                    noticeBrush(p, builtinStatusKind_));
                }
            }
        }
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        p.drawSectionLabel(aiLay_.cfgSecHdr, trW(uiLang_, StrId::SetSecExternalCfg));
        const auto& ep = externalPresets();
        for (const auto& t : targets_) {
            if (t.kind == ACT_EXT_PRESET && t.index >= 0 && t.index < static_cast<int>(ep.size())) {
                p.drawSecondaryBtn(t.rect, ep[t.index].label, isTargetHovered(ACT_EXT_PRESET, t.index));
            } else if (t.kind == ACT_EXT_AUTO_DETECT) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAutoDetect), isTargetHovered(ACT_EXT_AUTO_DETECT), true, false, true);
            } else if (t.kind == ACT_TOGGLE_EXT_VISION) {
                p.drawToggle(t.rect, extVisionOn_, isTargetHovered(ACT_TOGGLE_EXT_VISION), trW(uiLang_, StrId::DlgAdvToggleVision));
            } else if (t.kind == ACT_EXT_TEST) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_EXT_TEST));
                const bool hasSt = !externalStatusText_.empty();
                p.drawVCentered(hasSt ? externalStatusText_ : trW(uiLang_, StrId::SetExtStopNote), ui::text::caption(),
                                { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom },
                                hasSt ? noticeBrush(p, externalStatusKind_) : p.br.muted.Get());
            }
        }
        p.drawLabeledInput(aiLay_.fExtEndpoint, edExtEndpoint_, trW(uiLang_, StrId::SetLblPrimaryEp));
        p.drawLabeledInput(aiLay_.fExtModel, edExtModel_, trW(uiLang_, StrId::SetLblPrimaryModel));
        p.drawLabeledInput(aiLay_.fExtTransEp, edExtTransEp_, trW(uiLang_, StrId::SetLblSplitTransEp));
        p.drawLabeledInput(aiLay_.fExtTransModel, edExtTransModel_, trW(uiLang_, StrId::SetLblSplitTransModel));
        p.drawLabeledInput(aiLay_.fExtApiKey, edExtApiKey_, trW(uiLang_, StrId::SetLblLocalApiKey));

        p.drawVCentered(trW(uiLang_, StrId::SetLblExtAsrEngine), ui::text::body(), aiLay_.extAsrEngineRow, p.br.primary.Get());
        p.drawSegmented(collectSegments(ACT_EXT_ASR_MODE_SEG, 2), extAsrModeIdx_,
                        { trW(uiLang_, StrId::SetExtEngineBuiltin), trW(uiLang_, StrId::SetExtEngineApi) });
        if (extAsrModeIdx_ == 0) {
            drawSpeechPickerField();
        } else {
            p.drawLabeledInput(aiLay_.fExtAsrEp, edExtAsrEp_, trW(uiLang_, StrId::SetLblExtAsrEp));
            p.drawLabeledInput(aiLay_.fExtAsrModel, edExtAsrModel_, trW(uiLang_, StrId::SetLblExtAsrModel));
        }

        p.drawVCentered(trW(uiLang_, StrId::SetLblTtsEngine), ui::text::body(), aiLay_.extTtsEngineRow, p.br.primary.Get());
        p.drawSegmented(collectSegments(ACT_EXT_TTS_MODE_SEG, 3), extTtsModeIdx_,
                        { trW(uiLang_, StrId::SetTtsEngineSystem),
                          trW(uiLang_, StrId::SetExtEngineBuiltin),
                          trW(uiLang_, StrId::SetExtEngineApi) });
        if (extTtsModeIdx_ == 0) {
            renderVoiceSelectorRow(p, aiLay_.voiceBar, false, nullptr, nullptr);
        } else if (extTtsModeIdx_ == 1) {
            drawTtsPickerField();
            renderVoiceSelectorRow(p, aiLay_.voiceBar, false, nullptr, nullptr);
        } else if (extTtsModeIdx_ == 2) {
            p.drawLabeledInput(aiLay_.fExtTtsEp, edExtTtsEp_, trW(uiLang_, StrId::SetLblExtTtsEp));
            p.drawLabeledInput(aiLay_.fExtTtsModel, edExtTtsModel_, trW(uiLang_, StrId::SetLblTtsCloudModel));
            renderVoiceSelectorRow(p, aiLay_.voiceBar, true, &aiLay_.fExtTtsVoice, edExtTtsVoice_);
        }

        if (extAsrModeIdx_ == 0 || extTtsModeIdx_ == 1) {
            drawModelLibLauncherRow();
        }
    } else if (activeProvider_ == AiProvider::CloudApi) {
        p.drawSectionLabel(aiLay_.cfgSecHdr, trW(uiLang_, StrId::SetSecCloudCfg));
        p.drawVCentered(trW(uiLang_, StrId::SetLblCloudService), ui::text::fieldLabel(), aiLay_.cloudServiceLbl, p.br.sec.Get());
        p.drawSegmented(collectSegments(ACT_CLOUD_MODE_SEG, 4), static_cast<int>(cloudApiMode_), {
            trW(uiLang_, StrId::SetCloudModeGemini),
            trW(uiLang_, StrId::SetCloudModeBailian),
            trW(uiLang_, StrId::SetCloudModeOpenAi),
            trW(uiLang_, StrId::SetCloudModeCustom)
        });

        const auto& cp = cloudPresets();
        for (const auto& t : targets_) {
            if (t.kind == ACT_CLOUD_PRESET && t.index >= 0 && t.index < static_cast<int>(cp.size())) {
                p.drawSecondaryBtn(t.rect, cp[t.index].label, isTargetHovered(ACT_CLOUD_PRESET, t.index));
            } else if (t.kind == ACT_TOGGLE_CLOUD_VISION) {
                p.drawToggle(t.rect, cloudVisionOn_, isTargetHovered(ACT_TOGGLE_CLOUD_VISION), trW(uiLang_, StrId::DlgAdvToggleVision));
            } else if (t.kind == ACT_TOGGLE_CLOUD_FAST) {
                p.drawToggle(t.rect, cloudFastPipeline_, isTargetHovered(ACT_TOGGLE_CLOUD_FAST),
                             trW(uiLang_, StrId::SetToggleCloudFastTitle), trW(uiLang_, StrId::SetToggleCloudFastSub));
            } else if (t.kind == ACT_CLOUD_TEST) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_CLOUD_TEST));
                const bool hasSt = !cloudStatusText_.empty();
                p.drawVCentered(hasSt ? cloudStatusText_ : trW(uiLang_, StrId::SetCloudStopNote), ui::text::caption(),
                                { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom },
                                hasSt ? noticeBrush(p, cloudStatusKind_) : p.br.muted.Get());
            }
        }

        if (cloudApiMode_ != CloudApiMode::Custom) {
            p.drawLabeledInput(aiLay_.fCloudApiKey, edCloudApiKey_,
                               trW(uiLang_, officialCloudKeyLabelId(cloudApiMode_)));
            if (officialCloudModeHasTranslateOptions(cloudApiMode_)) {
                const auto& gOpts = officialCloudTranslateOptions(cloudApiMode_);
                const int gi = (geminiTransIdx_ >= 0 && geminiTransIdx_ < static_cast<int>(gOpts.size()))
                    ? geminiTransIdx_ : 0;
                p.drawLabeledPicker(aiLay_.fGeminiTransPicker, trW(uiLang_, StrId::SetLblGeminiTransModel),
                                    utf8ToWide(gOpts[static_cast<size_t>(gi)].displayName),
                                    trW(uiLang_, cloudTranslateOptionSubId(cloudApiMode_, gi)),
                                    isDropdownOpen(DropdownKind::GeminiTransModel),
                                    isTargetHovered(ACT_OPEN_GEMINI_TRANS_DROP));
            }
            p.drawBox(aiLay_.cloudOfficialCard, ui::kRadiusInset, p.br.inset.Get(), p.br.insetBorder.Get());
            RectF inner = ui::insetRect(aiLay_.cloudOfficialCard, 14.0f, 10.0f);
            p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(inner.left + 4.0f, inner.top + 9.0f), 3.75f, 3.75f),
                              p.br.success.Get());
            RectF titleR{ inner.left + 14.0f, inner.top, inner.right, inner.top + 18.0f };
            RectF descR{ inner.left + 14.0f, inner.top + 20.0f, inner.right, inner.bottom };
            p.drawVCentered(trW(uiLang_, officialCloudTitleId(cloudApiMode_)),
                            ui::text::caption(true), titleR, p.br.primary.Get());
            p.drawText(trW(uiLang_, officialCloudDescId(cloudApiMode_)),
                       ui::text::captionWrap(), descR, p.br.muted.Get());
        } else {
            p.drawLabeledInput(aiLay_.fCloudEndpoint, edCloudEndpoint_, trW(uiLang_, StrId::SetLblCloudEp));
            p.drawLabeledInput(aiLay_.fCloudModel, edCloudModel_, trW(uiLang_, StrId::SetLblModelName));
            p.drawLabeledInput(aiLay_.fCloudApiKey, edCloudApiKey_, trW(uiLang_, StrId::SetLblApiKey));
            if (cloudFastPipeline_) {
                p.drawLabeledInput(aiLay_.fCloudTransModel, edCloudTransModel_, trW(uiLang_, StrId::SetLblCloudTransModel));
                p.drawLabeledInput(aiLay_.fCloudDecisionModel, edCloudDecisionModel_, trW(uiLang_, StrId::SetLblCloudDecisionModel));
            }
        }
        p.drawVCentered(trW(uiLang_, StrId::SetLblTtsEngine), ui::text::body(), aiLay_.ttsEngineRow, p.br.primary.Get());
        p.drawSegmented(collectSegments(ACT_TTS_PROVIDER_SEG, 2), ttsProviderIdx_,
                        { trW(uiLang_, StrId::SetTtsEngineSystem), trW(uiLang_, StrId::SetTtsEngineCloud) });
        if (ttsProviderIdx_ == 0) {
            renderVoiceSelectorRow(p, aiLay_.voiceBar, false, nullptr, nullptr);
        } else if (ttsProviderIdx_ == 1) {
            if (!isOfficialCloudTtsAuto()) {
                p.drawLabeledInput(aiLay_.fTtsCloudModel, edTtsCloudModel_, trW(uiLang_, StrId::SetLblTtsCloudModel));
                renderVoiceSelectorRow(p, aiLay_.voiceBar, true, &aiLay_.fTtsCloudVoice, edTtsCloudVoice_);
            } else {
                renderVoiceSelectorRow(p, aiLay_.voiceBar, false, nullptr, nullptr);
            }
            p.drawText(trW(uiLang_, StrId::SetTtsCloudHint), ui::text::captionWrap(), aiLay_.ttsCloudHint, p.br.muted.Get());
        }
    } else {
        p.drawSectionLabel(aiLay_.cfgSecHdr, trW(uiLang_, StrId::SetSecOfflineMode));
        p.drawText(trW(uiLang_, StrId::SetOfflineModeDesc), ui::text::captionWrap(), aiLay_.offlineDesc, p.br.muted.Get());
    }
}

bool SettingsWindow::handleAiSetupAction(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_SELECT_PROVIDER:
            if (ct.index >= 0 && ct.index <= 3) {
                AiProvider next = static_cast<AiProvider>(ct.index);
                if (next != activeProvider_) {
                    stopVoicePreview();
                    aiTestSlot_.cancel();
                    if (activeProvider_ == AiProvider::CloudApi) stashCloudProfile(workingCfg_, cloudApiMode_);
                    activeProvider_ = next;
                    if (activeProvider_ == AiProvider::ExternalLocal) syncExternalEditsFromConfig();
                    else if (activeProvider_ == AiProvider::CloudApi) syncCloudEditsFromConfig();
                    dropdown_.close();
                    footerNotice_.clear();
                    relayoutAndRepaint();
                }
            }
            return true;

        case ACT_OPEN_VISION_DROP: openDropdown(DropdownKind::VisionModel, aiLay_.fVisionPicker.control); return true;
        case ACT_OPEN_TRANS_DROP:  openDropdown(DropdownKind::TranslateModel, aiLay_.fTranslatePicker.control); return true;
        case ACT_OPEN_SPEECH_DROP: openDropdown(DropdownKind::SpeechModel, aiLay_.fSpeechPicker.control); return true;
        case ACT_OPEN_TTS_DROP:    openDropdown(DropdownKind::TtsModel, aiLay_.fTtsPicker.control); return true;
        case ACT_OPEN_GEMINI_TRANS_DROP:
            openDropdown(DropdownKind::GeminiTransModel, aiLay_.fGeminiTransPicker.control);
            return true;

        case ACT_OPEN_VOICE_DROP: {
            const VoiceBarLayout& vb = (activeTab_ == Tab::Languages) ? langLay_.voiceBar : aiLay_.voiceBar;
            openVoiceDropdown(!vb.presetsBtn.empty() ? vb.presetsBtn : vb.picker.control);
            return true;
        }
        case ACT_VOICE_PREVIEW_TOGGLE:
            toggleVoicePreview();
            return true;
        case ACT_OPEN_TTS_SPEED_DROP: {
            const VoiceBarLayout& vb = (activeTab_ == Tab::Languages) ? langLay_.voiceBar : aiLay_.voiceBar;
            openTtsSpeedDropdown(vb.fSpeedPicker.control);
            return true;
        }
        case ACT_OPEN_TTS_STYLE_DROP: {
            const VoiceBarLayout& vb = (activeTab_ == Tab::Languages) ? langLay_.voiceBar : aiLay_.voiceBar;
            openTtsStyleDropdown(vb.fStylePicker.control);
            return true;
        }
        case ACT_TTS_PITCH_SEG:
            handleTtsPitchSelect(ct.index);
            return true;

        case ACT_TTS_PROVIDER_SEG:
            if ((ct.index == 0 || ct.index == 1) && ct.index != ttsProviderIdx_) {
                stopVoicePreview();
                dropdown_.close();
                ttsProviderIdx_ = ct.index;
                footerNotice_.clear();
                invalidateDirtyCache();
                relayoutAndRepaint();
            }
            return true;

        case ACT_EXT_ASR_MODE_SEG:
            if ((ct.index == 0 || ct.index == 1) && ct.index != extAsrModeIdx_) {
                aiTestSlot_.cancel();
                dropdown_.close();
                extAsrModeIdx_ = ct.index;
                workingCfg_.ai.externalAsrMode = (extAsrModeIdx_ == 1) ? "external" : "builtin";
                externalStatusText_.clear();
                externalStatusKind_ = 0;
                footerNotice_.clear();
                invalidateDirtyCache();
                relayoutAndRepaint();
            }
            return true;

        case ACT_EXT_TTS_MODE_SEG:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != extTtsModeIdx_) {
                stopVoicePreview();
                aiTestSlot_.cancel();
                dropdown_.close();
                extTtsModeIdx_ = ct.index;
                workingCfg_.ai.externalTtsMode = (extTtsModeIdx_ == 2) ? "external" : (extTtsModeIdx_ == 1 ? "builtin" : "system");
                externalStatusText_.clear();
                externalStatusKind_ = 0;
                footerNotice_.clear();
                invalidateDirtyCache();
                relayoutAndRepaint();
            }
            return true;

        case ACT_TOGGLE_EXT_VISION:
        case ACT_TOGGLE_CLOUD_VISION:
            dropdown_.close();
            (ct.kind == ACT_TOGGLE_EXT_VISION ? extVisionOn_ : cloudVisionOn_) =
                !(ct.kind == ACT_TOGGLE_EXT_VISION ? extVisionOn_ : cloudVisionOn_);
            footerNotice_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;

        case ACT_CLOUD_MODE_SEG:
            if (ct.index >= 0 && ct.index <= 3) {
                CloudApiMode nextMode = static_cast<CloudApiMode>(ct.index);
                if (nextMode != cloudApiMode_) {
                    stopVoicePreview();
                    aiTestSlot_.cancel();
                    dropdown_.close();
                    switchCloudProfile(workingCfg_, cloudApiMode_, nextMode);
                    cloudApiMode_ = nextMode;
                    geminiTransIdx_ = officialCloudModeHasTranslateOptions(cloudApiMode_)
                        ? findOfficialCloudTranslateOptionIdx(workingCfg_, cloudApiMode_)
                        : 0;
                    cloudFastPipeline_ = workingCfg_.ai.cloudFastPipeline;
                    syncCloudEditsFromConfig();
                    cloudStatusText_.clear();
                    cloudStatusKind_ = 0;
                    footerNotice_.clear();
                    invalidateDirtyCache();
                    relayoutAndRepaint();
                }
            }
            return true;

        case ACT_TOGGLE_CLOUD_FAST:
            dropdown_.close();
            cloudFastPipeline_ = !cloudFastPipeline_;
            workingCfg_.ai.cloudFastPipeline = cloudFastPipeline_;
            if (cloudApiMode_ == CloudApiMode::Custom) workingCfg_.ai.customCloudFastPipeline = cloudFastPipeline_;
            cloudStatusText_.clear();
            cloudStatusKind_ = 0;
            footerNotice_.clear();
            invalidateDirtyCache();
            relayoutAndRepaint();
            return true;

        case ACT_BUILTIN_TEST:
        case ACT_EXT_TEST:
        case ACT_CLOUD_TEST:
            triggerProviderTestConnection();
            return true;

        case ACT_EXT_PRESET:
        case ACT_CLOUD_PRESET: {
            const bool isExt = (ct.kind == ACT_EXT_PRESET);
            const auto& presets = isExt ? externalPresets() : cloudPresets();
            if (ct.index >= 0 && ct.index < static_cast<int>(presets.size())) {
                aiTestSlot_.cancel();
                if (isExt) {
                    applyExternalPreset(workingCfg_.ai, presets[ct.index]);
                    syncExternalEditsFromConfig();
                    externalStatusText_.clear();
                    externalStatusKind_ = 0;
                    footerNotice_.clear();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                } else {
                    applyCloudPreset(workingCfg_.ai, presets[ct.index]);
                    stashCloudProfile(workingCfg_, CloudApiMode::Custom);
                    cloudFastPipeline_ = workingCfg_.ai.cloudFastPipeline;
                    syncCloudEditsFromConfig();
                    cloudStatusText_.clear();
                    cloudStatusKind_ = 0;
                    footerNotice_.clear();
                    invalidateDirtyCache();
                    relayoutAndRepaint();
                }
            }
            return true;
        }

        case ACT_EXT_AUTO_DETECT: triggerExternalAutoDetect(); return true;

        default: return false;
    }
}

} // namespace hoverdict
