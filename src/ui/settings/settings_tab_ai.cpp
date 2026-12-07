#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutAiSetupTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // 1) Fixed-height calm Active Pipeline strip (updates only after Save & Apply — zero jump!)
    rEffectiveBanner_ = page.take(42.0f);

    // 2) Card 1: Mutually exclusive 4-provider radio grid
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        rProvSecHdr_ = card.addSectionHeader();

        bool twoCol = (card.body().width() >= 460.0f);
        int cols = twoCol ? 2 : 1;
        const float tileGap = ui::kSpaceMD;
        const float tileH = 64.0f;

        RectF gridSlot = card.body().take(
            ui::Grid(card.body().x(), card.body().nextY(), card.body().width(), cols, tileH, tileGap, tileGap).totalHeight(4));
        ui::Grid grid(gridSlot.left, gridSlot.top, gridSlot.width(), cols, tileH, tileGap, tileGap);
        for (int i = 0; i < 4; ++i) {
            rProviderTiles_[i] = grid.cell(i);
            addTarget(ACT_SELECT_PROVIDER, rProviderTiles_[i], false, i);
        }

        rProviderCard_ = card.finish();
    }

    // 3) Card 2: Exclusive configuration for the selected provider
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceLG);
        rCfgSecHdr_ = card.addSectionHeader();
        auto& body = card.body();

        if (activeProvider_ == AiProvider::BuiltinLocal) {
            bool twoCol = (body.width() >= 470.0f);
            float pickerFieldH = ui::labeledFieldHeight(ui::kPickerTallH);
            if (twoCol) {
                RectF row = body.take(pickerFieldH);
                auto cols = ui::splitColumns(row, 2, ui::kSpaceLG);
                fVisionPicker_    = ui::makeLabeledField(cols[0], ui::kPickerTallH);
                fTranslatePicker_ = ui::makeLabeledField(cols[1], ui::kPickerTallH);
            } else {
                fVisionPicker_    = ui::makeLabeledField(body.take(pickerFieldH), ui::kPickerTallH);
                fTranslatePicker_ = ui::makeLabeledField(body.take(pickerFieldH), ui::kPickerTallH);
            }
            rVisionPicker_ = fVisionPicker_.control;
            rTranslatePicker_ = fTranslatePicker_.control;
            addTarget(ACT_OPEN_VISION_DROP, rVisionPicker_, false);
            addTarget(ACT_OPEN_TRANS_DROP, rTranslatePicker_, false);

            // Hardware Acceleration segmented bar (uses exact same LabeledField rhythm!)
            fAccelSeg_ = ui::makeLabeledField(body.take(ui::labeledFieldHeight(ui::kButtonLgH)), ui::kButtonLgH);
            auto seg = ui::layoutSegmented(fAccelSeg_.control, 4);
            for (int i = 0; i < 4; ++i) {
                addTarget(ACT_ACCEL_SEG, seg.items[i], false, i);
            }
            rAccelHwLine_ = body.take(18.0f, ui::kSpaceSM);

            // Action row: balanced content-measured buttons on left & right
            RectF actRowR = body.take(ui::kControlH, ui::kSpaceLG);
            ui::HStack actRow(actRowR, ui::kSpaceMD);
            float testW = measureBtnW(StrId::SetBtnTestConn, 118.0f, 16.0f);
            float dlW = measureBtnW(StrId::SetBtnDownloadModels, 148.0f, 16.0f);
            addTarget(ACT_BUILTIN_TEST, actRow.takeLeft(testW, ui::kControlH), false);
            addTarget(ACT_GOTO_LIBRARY_CATALOG, actRow.takeRight(dlW, ui::kControlH), false);
        } else if (activeProvider_ == AiProvider::ExternalLocal) {
            RectF presetRowR = body.take(30.0f);
            ui::HStack presetRow(presetRowR, ui::kSpaceSM);
            const auto& ep = externalPresets();
            for (int i = 0; i < static_cast<int>(ep.size()); ++i) {
                float pw = measureBtnW(ep[i].label, 110.0f, 14.0f);
                addTarget(ACT_EXT_PRESET, presetRow.takeLeft(pw, 30.0f), false, i);
            }
            float detW = measureBtnW(StrId::SetBtnAutoDetect, 134.0f, 14.0f);
            addTarget(ACT_EXT_AUTO_DETECT, presetRow.takeRight(detW, 30.0f), false);

            float fieldH = ui::labeledFieldHeight(kInputH);
            auto r1 = ui::splitWeighted(body.take(fieldH), { 0.62f, 0.38f }, 14.0f);
            fExtEndpoint_ = ui::makeLabeledField(r1[0], kInputH);
            fExtModel_    = ui::makeLabeledField(r1[1], kInputH);
            rEdExtEndpoint_ = fExtEndpoint_.control;
            rEdExtModel_    = fExtModel_.control;

            auto r2 = ui::splitWeighted(body.take(fieldH), { 0.62f, 0.38f }, 14.0f);
            fExtTransEp_    = ui::makeLabeledField(r2[0], kInputH);
            fExtTransModel_ = ui::makeLabeledField(r2[1], kInputH);
            rEdExtTransEp_    = fExtTransEp_.control;
            rEdExtTransModel_ = fExtTransModel_.control;

            fExtApiKey_ = ui::makeLabeledField(body.take(fieldH), kInputH);
            rEdExtApiKey_ = fExtApiKey_.control;

            RectF actRowR = body.take(ui::kControlH);
            ui::HStack actRow(actRowR, ui::kSpaceMD);
            addTarget(ACT_EXT_TEST, actRow.takeLeft(measureBtnW(StrId::SetBtnTestConn, 118.0f, 16.0f), ui::kControlH), false);
        } else if (activeProvider_ == AiProvider::CloudApi) {
            RectF presetRowR = body.take(30.0f);
            ui::HStack presetRow(presetRowR, ui::kSpaceSM);
            const auto& cp = cloudPresets();
            for (int i = 0; i < static_cast<int>(cp.size()); ++i) {
                float pw = measureBtnW(cp[i].label, 84.0f, 14.0f);
                addTarget(ACT_CLOUD_PRESET, presetRow.takeLeft(pw, 30.0f), false, i);
            }

            float fieldH = ui::labeledFieldHeight(kInputH);
            fCloudEndpoint_ = ui::makeLabeledField(body.take(fieldH), kInputH);
            rEdCloudEndpoint_ = fCloudEndpoint_.control;

            auto r2 = ui::splitWeighted(body.take(fieldH), { 0.48f, 0.52f }, 14.0f);
            fCloudModel_  = ui::makeLabeledField(r2[0], kInputH);
            fCloudApiKey_ = ui::makeLabeledField(r2[1], kInputH);
            rEdCloudModel_  = fCloudModel_.control;
            rEdCloudApiKey_ = fCloudApiKey_.control;

            RectF actRowR = body.take(ui::kControlH);
            ui::HStack actRow(actRowR, ui::kSpaceMD);
            addTarget(ACT_CLOUD_TEST, actRow.takeLeft(measureBtnW(StrId::SetBtnTestConn, 118.0f, 16.0f), ui::kControlH), false);
        } else {
            rOfflineDesc_ = body.take(40.0f);
        }

        rConfigCard_ = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderAiSetupTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    // 1) Calm, designer-grade Active Pipeline strip (refined neutral surface + emerald dot + soft status pill)
    {
        p.drawCard(rEffectiveBanner_, false, ui::kRadiusInset);
        RectF inner = ui::insetRect(rEffectiveBanner_, 16.0f, 0.0f);
        const float midY = (inner.top + inner.bottom) * 0.5f;

        p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(inner.left + 4.0f, midY), 3.75f, 3.75f), p.br.success.Get());
        float px = inner.left + 15.0f;
        float pw = p.drawPillCenteredY(px, midY, trW(uiLang_, StrId::InEffect),
                                       p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
        p.drawVCentered(utf8ToWide(describePipelineUtf8(savedCfg_)), ui::text::caption(true),
                        { px + pw + 10.0f, inner.top, inner.right, inner.bottom }, p.br.primary.Get());
    }

    // 2) Card 1: Mutually exclusive 4-provider radio grid
    p.drawCard(rProviderCard_);
    p.drawSectionLabel(rProvSecHdr_, trW(uiLang_, StrId::SetSecAiProvider));

    struct ProvMeta {
        AiProvider prov;
        StrId titleId;
        StrId subId;
    };
    static const ProvMeta kProviders[4] = {
        { AiProvider::BuiltinLocal,  StrId::SetProvBuiltinTitle,  StrId::SetProvBuiltinSub },
        { AiProvider::ExternalLocal, StrId::SetProvExternalTitle, StrId::SetProvExternalSub },
        { AiProvider::CloudApi,      StrId::SetProvCloudTitle,    StrId::SetProvCloudSub },
        { AiProvider::Off,           StrId::SetProvOffTitle,      StrId::SetProvOffSub }
    };

    const AiProvider savedProvider = savedCfg_.ai.effectiveProvider();
    std::wstring activeBadge = trW(uiLang_, StrId::Active);
    for (int i = 0; i < 4; ++i) {
        const RectF& tr = rProviderTiles_[i];
        bool sel = (activeProvider_ == kProviders[i].prov);
        bool isSavedActive = (savedProvider == kProviders[i].prov);
        bool hov = isTargetHovered(ACT_SELECT_PROVIDER, i);
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(tr.left, tr.top, tr.right, tr.bottom), ui::kRadiusInset, ui::kRadiusInset);
        p.rt->FillRoundedRectangle(rr, sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.inset.Get()));
        p.rt->DrawRoundedRectangle(rr, sel ? p.br.accent.Get() : p.br.insetBorder.Get(), sel ? 1.35f : 1.0f);

        RectF content = ui::insetRect(tr, 14.0f, 10.0f);
        ui::HStack tileRow(content, 12.0f);
        RectF radioBox = tileRow.takeLeft(16.0f);
        float rCx = (radioBox.left + radioBox.right) * 0.5f;
        float rCy = (radioBox.top + radioBox.bottom) * 0.5f;
        p.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rCx, rCy), 7.25f, 7.25f),
                          sel ? p.br.accent.Get() : p.br.muted.Get(), 1.5f);
        if (sel) {
            p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rCx, rCy), 3.75f, 3.75f), p.br.accent.Get());
        }

        RectF txtCol = tileRow.takeRemaining();
        ui::TwoLineSlot lines = ui::layoutTwoLines(txtCol, 20.0f, 16.0f, 3.0f);
        RectF titleR = lines.line1;
        if (isSavedActive) {
            float bw = p.measureBadgeW(activeBadge);
            float line1Mid = (lines.line1.top + lines.line1.bottom) * 0.5f;
            p.drawPillCenteredY(lines.line1.right - bw, line1Mid, activeBadge,
                                p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
            titleR.right = std::max(titleR.left, lines.line1.right - bw - 8.0f);
        }
        p.drawVCentered(trW(uiLang_, kProviders[i].titleId), ui::text::kTileTitle(sel),
                        titleR, sel ? p.br.primary.Get() : p.br.sec.Get());
        p.drawVCentered(trW(uiLang_, kProviders[i].subId), ui::text::caption(),
                        lines.line2, p.br.muted.Get());
    }

    // 3) Card 2: Exclusive configuration for the selected provider (clean neutral card border)
    p.drawCard(rConfigCard_, false);

    if (activeProvider_ == AiProvider::BuiltinLocal) {
        p.drawSectionLabel(rCfgSecHdr_, trW(uiLang_, StrId::SetSecBuiltinCfg));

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

        std::wstring vLbl = trW(uiLang_, StrId::SetLblVisionModel);
        std::wstring tLbl = trW(uiLang_, StrId::SetLblTranslateModel);
        p.drawLabeledPicker(fVisionPicker_, vLbl.c_str(), vTitle, vSub,
                            activeDropdown_ == DropdownKind::VisionModel, isTargetHovered(ACT_OPEN_VISION_DROP));
        p.drawLabeledPicker(fTranslatePicker_, tLbl.c_str(), tTitle, tSub,
                            activeDropdown_ == DropdownKind::TranslateModel, isTargetHovered(ACT_OPEN_TRANS_DROP));

        p.drawVCentered(trW(uiLang_, StrId::SetLblHwAccel), ui::text::fieldLabel(), fAccelSeg_.label, p.br.sec.Get());
        p.drawSegmented(collectSegments(ACT_ACCEL_SEG, 4), accelIdx_,
                        { trW(uiLang_, StrId::Auto), L"GPU", L"NPU", trW(uiLang_, StrId::SetAccelCpuOnly) });

        std::wstring hwLine = formatHwSummaryLocalized(uiLang_, hwInv_);
        ID2D1Brush* hwBr = p.br.muted.Get();
        if (accelIdx_ == 3) {
            hwLine = trW(uiLang_, StrId::SetHwModeCpuNote);
            hwBr = p.br.sec.Get();
        } else if (accelIdx_ == 2 && hwInv_.probed && !hwInv_.hasRuntimeNpu()) {
            hwLine = formatHwSummaryLocalized(uiLang_, hwInv_) + L" \x00B7 " + trW(uiLang_, StrId::SetHwModeNpuMissing);
            hwBr = p.br.warning.Get();
        } else if (accelIdx_ == 1 && hwInv_.probed && !hwInv_.hasRuntimeGpu()) {
            hwLine = trW(uiLang_, StrId::SetHwModeGpuMissing);
            hwBr = p.br.warning.Get();
        }
        p.drawVCentered(hwLine, ui::text::caption(), rAccelHwLine_, hwBr);

        RectF testR{}, dlR{};
        for (const auto& t : targets_) {
            if (t.kind == ACT_BUILTIN_TEST) testR = t.rect;
            else if (t.kind == ACT_GOTO_LIBRARY_CATALOG) dlR = t.rect;
        }
        if (!testR.empty()) {
            p.drawSecondaryBtn(testR, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_BUILTIN_TEST));
            if (!builtinStatusText_.empty()) {
                ID2D1Brush* sb = (builtinStatusKind_ == 2) ? p.br.success.Get()
                               : ((builtinStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                float rightLim = dlR.empty() ? (m.ix + m.innerW) : (dlR.left - 12.0f);
                p.drawVCentered(builtinStatusText_, ui::text::caption(),
                                { testR.right + 12.0f, testR.top, rightLim, testR.bottom }, sb);
            }
        }
        if (!dlR.empty()) {
            p.drawSecondaryBtn(dlR, trW(uiLang_, StrId::SetBtnDownloadModels),
                               isTargetHovered(ACT_GOTO_LIBRARY_CATALOG), true, false, true);
        }
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        p.drawSectionLabel(rCfgSecHdr_, trW(uiLang_, StrId::SetSecExternalCfg));

        const auto& ep = externalPresets();
        for (const auto& t : targets_) {
            if (t.kind == ACT_EXT_PRESET && t.index >= 0 && t.index < static_cast<int>(ep.size())) {
                p.drawSecondaryBtn(t.rect, ep[t.index].label, isTargetHovered(ACT_EXT_PRESET, t.index));
            } else if (t.kind == ACT_EXT_AUTO_DETECT) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAutoDetect), isTargetHovered(ACT_EXT_AUTO_DETECT), true, false, true);
            }
        }

        std::wstring l1 = trW(uiLang_, StrId::SetLblPrimaryEp);
        std::wstring l2 = trW(uiLang_, StrId::SetLblPrimaryModel);
        std::wstring l3 = trW(uiLang_, StrId::SetLblSplitTransEp);
        std::wstring l4 = trW(uiLang_, StrId::SetLblSplitTransModel);
        std::wstring l5 = trW(uiLang_, StrId::SetLblLocalApiKey);
        p.drawLabeledInput(fExtEndpoint_, edExtEndpoint_, l1.c_str());
        p.drawLabeledInput(fExtModel_, edExtModel_, l2.c_str());
        p.drawLabeledInput(fExtTransEp_, edExtTransEp_, l3.c_str());
        p.drawLabeledInput(fExtTransModel_, edExtTransModel_, l4.c_str());
        p.drawLabeledInput(fExtApiKey_, edExtApiKey_, l5.c_str());

        for (const auto& t : targets_) {
            if (t.kind == ACT_EXT_TEST) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_EXT_TEST));
                if (!externalStatusText_.empty()) {
                    ID2D1Brush* sb = (externalStatusKind_ == 2) ? p.br.success.Get()
                                   : ((externalStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                    p.drawVCentered(externalStatusText_, ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, sb);
                } else {
                    p.drawVCentered(trW(uiLang_, StrId::SetExtStopNote), ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, p.br.muted.Get());
                }
            }
        }
    } else if (activeProvider_ == AiProvider::CloudApi) {
        p.drawSectionLabel(rCfgSecHdr_, trW(uiLang_, StrId::SetSecCloudCfg));

        const auto& cp = cloudPresets();
        for (const auto& t : targets_) {
            if (t.kind == ACT_CLOUD_PRESET && t.index >= 0 && t.index < static_cast<int>(cp.size())) {
                p.drawSecondaryBtn(t.rect, cp[t.index].label, isTargetHovered(ACT_CLOUD_PRESET, t.index));
            }
        }
        std::wstring c1 = trW(uiLang_, StrId::SetLblCloudEp);
        std::wstring c2 = trW(uiLang_, StrId::SetLblModelName);
        std::wstring c3 = trW(uiLang_, StrId::SetLblApiKey);
        p.drawLabeledInput(fCloudEndpoint_, edCloudEndpoint_, c1.c_str());
        p.drawLabeledInput(fCloudModel_, edCloudModel_, c2.c_str());
        p.drawLabeledInput(fCloudApiKey_, edCloudApiKey_, c3.c_str());

        for (const auto& t : targets_) {
            if (t.kind == ACT_CLOUD_TEST) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_CLOUD_TEST));
                if (!cloudStatusText_.empty()) {
                    ID2D1Brush* sb = (cloudStatusKind_ == 2) ? p.br.success.Get()
                                   : ((cloudStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                    p.drawVCentered(cloudStatusText_, ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, sb);
                } else {
                    p.drawVCentered(trW(uiLang_, StrId::SetCloudStopNote), ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, p.br.muted.Get());
                }
            }
        }
    } else {
        p.drawSectionLabel(rCfgSecHdr_, trW(uiLang_, StrId::SetSecOfflineMode));
        p.drawText(trW(uiLang_, StrId::SetOfflineModeDesc), ui::text::captionWrap(), rOfflineDesc_, p.br.muted.Get());
    }
}

bool SettingsWindow::handleAiSetupAction(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_SELECT_PROVIDER:
            if (ct.index >= 0 && ct.index <= 3) {
                AiProvider next = static_cast<AiProvider>(ct.index);
                if (next != activeProvider_) {
                    if (activeProvider_ == AiProvider::ExternalLocal) saveExternalEditsToConfig();
                    else if (activeProvider_ == AiProvider::CloudApi) saveCloudEditsToConfig();

                    activeProvider_ = next;
                    if (activeProvider_ == AiProvider::ExternalLocal) syncExternalEditsFromConfig();
                    else if (activeProvider_ == AiProvider::CloudApi) syncCloudEditsFromConfig();

                    closeDropdown();
                    footerNotice_.clear();
                    computeLayout();
                    positionNativeEdits();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return true;

        case ACT_OPEN_VISION_DROP:
            openDropdown(DropdownKind::VisionModel, rVisionPicker_);
            return true;

        case ACT_OPEN_TRANS_DROP:
            openDropdown(DropdownKind::TranslateModel, rTranslatePicker_);
            return true;

        case ACT_ACCEL_SEG:
            if (ct.index >= 0 && ct.index <= 3 && ct.index != accelIdx_) {
                accelIdx_ = ct.index;
                workingCfg_.ai.managedLlama.accelMode = accelIdxToMode(accelIdx_);
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;

        case ACT_GOTO_LIBRARY_CATALOG:
            activeTab_ = Tab::Library;
            librarySubTab_ = 1;
            closeDropdown();
            scrollY_ = 0.0f;
            refreshInstalledModels();
            computeLayout();
            positionNativeEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;

        case ACT_BUILTIN_TEST:
        case ACT_EXT_TEST:
        case ACT_CLOUD_TEST:
            triggerProviderTestConnection();
            return true;

        case ACT_EXT_PRESET: {
            const auto& ep = externalPresets();
            if (ct.index >= 0 && ct.index < static_cast<int>(ep.size())) {
                ui::setEditTextUtf8(edExtEndpoint_, ep[ct.index].endpoint);
                if (ep[ct.index].model[0] != '\0') ui::setEditTextUtf8(edExtModel_, ep[ct.index].model);
                saveExternalEditsToConfig();
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        }

        case ACT_EXT_AUTO_DETECT:
            triggerExternalAutoDetect();
            return true;

        case ACT_CLOUD_PRESET: {
            const auto& cp = cloudPresets();
            if (ct.index >= 0 && ct.index < static_cast<int>(cp.size())) {
                ui::setEditTextUtf8(edCloudEndpoint_, cp[ct.index].endpoint);
                ui::setEditTextUtf8(edCloudModel_, cp[ct.index].model);
                saveCloudEditsToConfig();
                footerNotice_.clear();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        }

        default:
            return false;
    }
}

} // namespace hoverdict
