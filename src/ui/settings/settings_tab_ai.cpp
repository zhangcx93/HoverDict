#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutAiSetupTab(const LayoutMetrics& m, float y) {
    // Fixed-height IN EFFECT banner (updates only after Save & Apply — zero layout jump!)
    rEffectiveBanner_ = { m.cardLeft, y, m.cardLeft + m.cardW, y + 42.0f };
    y = rEffectiveBanner_.bottom + kCardGap;

    // Card 1: Mutually exclusive 4-provider radio grid
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 28.0f;
        bool twoCol = (m.innerW >= 460.0f);
        float tileGap = 12.0f;
        float tileW = twoCol ? std::floor((m.innerW - tileGap) * 0.5f) : m.innerW;
        float tileH = 64.0f;

        for (int i = 0; i < 4; ++i) {
            int col = twoCol ? (i % 2) : 0;
            int row = twoCol ? (i / 2) : i;
            float tx = m.ix + col * (tileW + tileGap);
            float ty = cy + row * (tileH + tileGap);
            rProviderTiles_[i] = { tx, ty, tx + tileW, ty + tileH };
            addTarget(ACT_SELECT_PROVIDER, rProviderTiles_[i], false, i);
        }
        int rows = twoCol ? 2 : 4;
        cy += rows * tileH + (rows - 1) * tileGap;
        rProviderCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rProviderCard_.bottom + kCardGap;
    }

    // Card 2: Exclusive configuration for the selected provider
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 30.0f;

        if (activeProvider_ == AiProvider::BuiltinLocal) {
            bool twoCol = (m.innerW >= 470.0f);
            float colGap = 16.0f;
            float colW = twoCol ? std::floor((m.innerW - colGap) * 0.5f) : m.innerW;

            cy += 22.0f;
            rVisionPicker_ = { m.ix, cy, m.ix + colW, cy + 44.0f };
            addTarget(ACT_OPEN_VISION_DROP, rVisionPicker_, false);

            if (twoCol) {
                rTranslatePicker_ = { m.ix + colW + colGap, cy, m.ix + m.innerW, cy + 44.0f };
                cy += 44.0f + 22.0f;
            } else {
                cy += 44.0f + 14.0f + 22.0f;
                rTranslatePicker_ = { m.ix, cy, m.ix + m.innerW, cy + 44.0f };
                cy += 44.0f + 22.0f;
            }
            addTarget(ACT_OPEN_TRANS_DROP, rTranslatePicker_, false);

            rAccelSection_ = { m.ix, cy, m.ix + m.innerW, cy + 88.0f };
            float segY = cy + 23.0f;
            float segH = 32.0f;
            float sw = (m.innerW - 6.0f) / 4.0f;
            for (int i = 0; i < 4; ++i) {
                addTarget(ACT_ACCEL_SEG, { m.ix + 3.0f + i * sw, segY + 3.0f, m.ix + 3.0f + (i + 1) * sw, segY + segH - 3.0f }, false, i);
            }
            cy += 94.0f;

            addTarget(ACT_BUILTIN_TEST, { m.ix, cy, m.ix + 136.0f, cy + 32.0f }, false);
            addTarget(ACT_GOTO_LIBRARY_CATALOG, { m.ix + m.innerW - 192.0f, cy, m.ix + m.innerW, cy + 32.0f }, false);
            cy += 34.0f;
        } else if (activeProvider_ == AiProvider::ExternalLocal) {
            const auto& ep = externalPresets();
            float px = m.ix;
            for (int i = 0; i < static_cast<int>(ep.size()); ++i) {
                float pw = 126.0f;
                addTarget(ACT_EXT_PRESET, { px, cy, px + pw, cy + 30.0f }, false, i);
                px += pw + 10.0f;
            }
            addTarget(ACT_EXT_AUTO_DETECT, { m.ix + m.innerW - 158.0f, cy, m.ix + m.innerW, cy + 30.0f }, false);
            cy += 30.0f + 16.0f;

            float gap = 14.0f;
            float epW = std::floor((m.innerW - gap) * 0.62f);

            cy += 22.0f;
            rEdExtEndpoint_ = { m.ix, cy, m.ix + epW, cy + kInputH };
            rEdExtModel_    = { m.ix + epW + gap, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 14.0f;

            cy += 22.0f;
            rEdExtTransEp_    = { m.ix, cy, m.ix + epW, cy + kInputH };
            rEdExtTransModel_ = { m.ix + epW + gap, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 14.0f;

            cy += 22.0f;
            rEdExtApiKey_ = { m.ix, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 16.0f;

            addTarget(ACT_EXT_TEST, { m.ix, cy, m.ix + 136.0f, cy + 32.0f }, false);
            cy += 32.0f;
        } else if (activeProvider_ == AiProvider::CloudApi) {
            const auto& cp = cloudPresets();
            float px = m.ix;
            for (int i = 0; i < static_cast<int>(cp.size()); ++i) {
                float pw = 92.0f;
                addTarget(ACT_CLOUD_PRESET, { px, cy, px + pw, cy + 30.0f }, false, i);
                px += pw + 10.0f;
            }
            cy += 30.0f + 18.0f;

            cy += 22.0f;
            rEdCloudEndpoint_ = { m.ix, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 16.0f;

            cy += 22.0f;
            float gap = 14.0f;
            float mw = std::floor((m.innerW - gap) * 0.48f);
            rEdCloudModel_  = { m.ix, cy, m.ix + mw, cy + kInputH };
            rEdCloudApiKey_ = { m.ix + mw + gap, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 18.0f;

            addTarget(ACT_CLOUD_TEST, { m.ix, cy, m.ix + 136.0f, cy + 32.0f }, false);
            cy += 34.0f;
        } else {
            cy += 48.0f;
        }

        rConfigCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rConfigCard_.bottom + 24.0f;
    }

    return y;
}

void SettingsWindow::renderAiSetupTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    // Fixed IN EFFECT banner (updates exclusively on Save & Apply)
    {
        D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(
            D2D1::RectF(rEffectiveBanner_.left, rEffectiveBanner_.top, rEffectiveBanner_.right, rEffectiveBanner_.bottom),
            10.0f, 10.0f);
        p.rt->FillRoundedRectangle(brr, p.br.successSoft.Get());
        p.rt->DrawRoundedRectangle(brr, p.br.success.Get(), 0.9f);

        float bx = rEffectiveBanner_.left + 16.0f;
        float by = rEffectiveBanner_.top + 11.0f;
        float pw = p.drawPill(bx, by, trW(uiLang_, StrId::InEffect), p.br.success.Get(), nullptr, p.br.onAccent.Get());
        p.drawVCentered(utf8ToWide(describePipelineUtf8(savedCfg_)), ui::text::caption(true),
                        { bx + pw + 12.0f, by, rEffectiveBanner_.right - 16.0f, by + 20.0f }, p.br.primary.Get());
    }

    // Card 1: Mutually exclusive 4-provider radio grid
    p.drawCard(rProviderCard_);
    p.drawText(trW(uiLang_, StrId::SetSecAiProvider), ui::text::section(),
               D2D1::RectF(m.ix, rProviderCard_.top + kCardPadY, m.ix + m.innerW, rProviderCard_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());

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
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(tr.left, tr.top, tr.right, tr.bottom), 10.0f, 10.0f);
        p.rt->FillRoundedRectangle(rr, sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrl.Get() : p.br.inset.Get()));
        p.rt->DrawRoundedRectangle(rr, sel ? p.br.accent.Get() : p.br.insetBorder.Get(), sel ? 1.5f : 1.0f);

        float rCx = tr.left + 18.0f;
        float rCy = (tr.top + tr.bottom) * 0.5f;
        p.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(rCx, rCy), 7.5f, 7.5f),
                          sel ? p.br.accent.Get() : p.br.muted.Get(), 1.6f);
        if (sel) {
            p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rCx, rCy), 4.0f, 4.0f), p.br.accent.Get());
        }

        float pillReserve = isSavedActive ? 74.0f : 12.0f;
        p.drawText(trW(uiLang_, kProviders[i].titleId), ui::text::kTileTitle(sel),
                   D2D1::RectF(tr.left + 36.0f, tr.top + 12.0f, tr.right - pillReserve, tr.top + 31.0f),
                   sel ? p.br.primary.Get() : p.br.sec.Get());
        p.drawText(trW(uiLang_, kProviders[i].subId), ui::text::caption(),
                   D2D1::RectF(tr.left + 36.0f, tr.top + 34.0f, tr.right - 12.0f, tr.bottom - 10.0f),
                   p.br.muted.Get());

        if (isSavedActive) {
            float bw = p.measureBadgeW(activeBadge);
            p.drawPill(tr.right - 12.0f - bw, tr.top + 11.0f, activeBadge,
                       p.br.successSoft.Get(), p.br.success.Get(), p.br.success.Get());
        }
    }

    // Card 2: Exclusive configuration for the selected provider
    p.drawCard(rConfigCard_, true);

    if (activeProvider_ == AiProvider::BuiltinLocal) {
        p.drawText(trW(uiLang_, StrId::SetSecBuiltinCfg), ui::text::section(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY, m.ix + m.innerW, rConfigCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());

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
        p.drawPickerBox(rVisionPicker_, vLbl.c_str(), vTitle, vSub,
                        activeDropdown_ == DropdownKind::VisionModel, isTargetHovered(ACT_OPEN_VISION_DROP));
        p.drawPickerBox(rTranslatePicker_, tLbl.c_str(), tTitle, tSub,
                        activeDropdown_ == DropdownKind::TranslateModel, isTargetHovered(ACT_OPEN_TRANS_DROP));

        p.drawText(trW(uiLang_, StrId::SetLblHwAccel), ui::text::fieldLabel(),
                   D2D1::RectF(rAccelSection_.left + 1.0f, rAccelSection_.top, rAccelSection_.right, rAccelSection_.top + 16.0f),
                   p.br.sec.Get());
        p.drawSegmented(collectSegments(ACT_ACCEL_SEG, 4), accelIdx_,
                        { trW(uiLang_, StrId::Auto), L"GPU", L"NPU", trW(uiLang_, StrId::SetAccelCpuOnly) });

        float hwY = rAccelSection_.top + 64.0f;
        std::wstring hwLine = formatHwSummaryLocalized(uiLang_, hwInv_);
        ID2D1Brush* hwBr = p.br.muted.Get();
        if (accelIdx_ == 3) {
            hwLine = trW(uiLang_, StrId::SetHwModeCpuNote);
            hwBr = p.br.sec.Get();
        } else if (accelIdx_ == 2 && hwInv_.probed && !hwInv_.hasRuntimeNpu()) {
            hwLine = formatHwSummaryLocalized(uiLang_, hwInv_) + L"  \x00B7  " + trW(uiLang_, StrId::SetHwModeNpuMissing);
            hwBr = p.br.warning.Get();
        } else if (accelIdx_ == 1 && hwInv_.probed && !hwInv_.hasRuntimeGpu()) {
            hwLine = trW(uiLang_, StrId::SetHwModeGpuMissing);
            hwBr = p.br.warning.Get();
        }
        p.drawText(hwLine, ui::text::caption(),
                   D2D1::RectF(rAccelSection_.left, hwY, rAccelSection_.right, hwY + 20.0f), hwBr);

        for (const auto& t : targets_) {
            if (t.kind == ACT_BUILTIN_TEST) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_BUILTIN_TEST));
                if (!builtinStatusText_.empty()) {
                    ID2D1Brush* sb = (builtinStatusKind_ == 2) ? p.br.success.Get()
                                   : ((builtinStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                    p.drawVCentered(builtinStatusText_, ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW - 196.0f, t.rect.bottom }, sb);
                }
            } else if (t.kind == ACT_GOTO_LIBRARY_CATALOG) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnDownloadModels), isTargetHovered(ACT_GOTO_LIBRARY_CATALOG), true, false, true);
            }
        }
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        p.drawText(trW(uiLang_, StrId::SetSecExternalCfg), ui::text::section(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY, m.ix + m.innerW, rConfigCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());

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
        p.drawInputFrame(rEdExtEndpoint_, edExtEndpoint_, l1.c_str());
        p.drawInputFrame(rEdExtModel_, edExtModel_, l2.c_str());
        p.drawInputFrame(rEdExtTransEp_, edExtTransEp_, l3.c_str());
        p.drawInputFrame(rEdExtTransModel_, edExtTransModel_, l4.c_str());
        p.drawInputFrame(rEdExtApiKey_, edExtApiKey_, l5.c_str());

        for (const auto& t : targets_) {
            if (t.kind == ACT_EXT_TEST) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_EXT_TEST));
                if (!externalStatusText_.empty()) {
                    ID2D1Brush* sb = (externalStatusKind_ == 2) ? p.br.success.Get()
                                   : ((externalStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                    p.drawVCentered(externalStatusText_, ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, sb);
                } else {
                    p.drawVCentered(trW(uiLang_, StrId::SetExtStopNote),
                                    ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, p.br.muted.Get());
                }
            }
        }
    } else if (activeProvider_ == AiProvider::CloudApi) {
        p.drawText(trW(uiLang_, StrId::SetSecCloudCfg), ui::text::section(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY, m.ix + m.innerW, rConfigCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());

        const auto& cp = cloudPresets();
        for (const auto& t : targets_) {
            if (t.kind == ACT_CLOUD_PRESET && t.index >= 0 && t.index < static_cast<int>(cp.size())) {
                p.drawSecondaryBtn(t.rect, cp[t.index].label, isTargetHovered(ACT_CLOUD_PRESET, t.index));
            }
        }
        std::wstring c1 = trW(uiLang_, StrId::SetLblCloudEp);
        std::wstring c2 = trW(uiLang_, StrId::SetLblModelName);
        std::wstring c3 = trW(uiLang_, StrId::SetLblApiKey);
        p.drawInputFrame(rEdCloudEndpoint_, edCloudEndpoint_, c1.c_str());
        p.drawInputFrame(rEdCloudModel_, edCloudModel_, c2.c_str());
        p.drawInputFrame(rEdCloudApiKey_, edCloudApiKey_, c3.c_str());

        for (const auto& t : targets_) {
            if (t.kind == ACT_CLOUD_TEST) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnTestConn), isTargetHovered(ACT_CLOUD_TEST));
                if (!cloudStatusText_.empty()) {
                    ID2D1Brush* sb = (cloudStatusKind_ == 2) ? p.br.success.Get()
                                   : ((cloudStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                    p.drawVCentered(cloudStatusText_, ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, sb);
                } else {
                    p.drawVCentered(trW(uiLang_, StrId::SetCloudStopNote),
                                    ui::text::caption(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, p.br.muted.Get());
                }
            }
        }
    } else {
        p.drawText(trW(uiLang_, StrId::SetSecOfflineMode), ui::text::section(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY, m.ix + m.innerW, rConfigCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());
        p.drawText(trW(uiLang_, StrId::SetOfflineModeDesc),
                   ui::text::captionWrap(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY + 24.0f, m.ix + m.innerW, rConfigCard_.bottom - 10.0f),
                   p.br.muted.Get());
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
