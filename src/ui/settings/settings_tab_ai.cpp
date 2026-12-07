#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutAiSetupTab(const LayoutMetrics& m, float y) {
    // Fixed-height IN EFFECT banner (updates only after Save & Apply — zero layout jump!)
    rEffectiveBanner_ = { m.cardLeft, y, m.cardLeft + m.cardW, y + 38.0f };
    y = rEffectiveBanner_.bottom + 12.0f;

    // Card 1: Mutually exclusive 4-provider radio grid
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 22.0f;
        bool twoCol = (m.innerW >= 460.0f);
        float tileGap = 10.0f;
        float tileW = twoCol ? std::floor((m.innerW - tileGap) * 0.5f) : m.innerW;
        float tileH = 58.0f;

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
        float cy = cTop + kCardPadY + 24.0f;

        if (activeProvider_ == AiProvider::BuiltinLocal) {
            bool twoCol = (m.innerW >= 470.0f);
            float colGap = 14.0f;
            float colW = twoCol ? std::floor((m.innerW - colGap) * 0.5f) : m.innerW;

            cy += 17.0f;
            rVisionPicker_ = { m.ix, cy, m.ix + colW, cy + 38.0f };
            addTarget(ACT_OPEN_VISION_DROP, rVisionPicker_, false);

            if (twoCol) {
                rTranslatePicker_ = { m.ix + colW + colGap, cy, m.ix + m.innerW, cy + 38.0f };
                cy += 38.0f + 16.0f;
            } else {
                cy += 38.0f + 10.0f + 17.0f;
                rTranslatePicker_ = { m.ix, cy, m.ix + m.innerW, cy + 38.0f };
                cy += 38.0f + 16.0f;
            }
            addTarget(ACT_OPEN_TRANS_DROP, rTranslatePicker_, false);

            rAccelSection_ = { m.ix, cy, m.ix + m.innerW, cy + 78.0f };
            float segY = cy + 18.0f;
            float segH = 30.0f;
            float sw = (m.innerW - 6.0f) / 4.0f;
            for (int i = 0; i < 4; ++i) {
                addTarget(ACT_ACCEL_SEG, { m.ix + 3.0f + i * sw, segY + 3.0f, m.ix + 3.0f + (i + 1) * sw, segY + segH - 3.0f }, false, i);
            }
            cy += 84.0f;

            addTarget(ACT_BUILTIN_TEST, { m.ix, cy, m.ix + 132.0f, cy + 30.0f }, false);
            addTarget(ACT_GOTO_LIBRARY_CATALOG, { m.ix + m.innerW - 188.0f, cy, m.ix + m.innerW, cy + 30.0f }, false);
            cy += 32.0f;
        } else if (activeProvider_ == AiProvider::ExternalLocal) {
            const auto& ep = externalPresets();
            float px = m.ix;
            for (int i = 0; i < static_cast<int>(ep.size()); ++i) {
                float pw = 122.0f;
                addTarget(ACT_EXT_PRESET, { px, cy, px + pw, cy + 28.0f }, false, i);
                px += pw + 8.0f;
            }
            addTarget(ACT_EXT_AUTO_DETECT, { m.ix + m.innerW - 154.0f, cy, m.ix + m.innerW, cy + 28.0f }, false);
            cy += 28.0f + 10.0f;

            float gap = 12.0f;
            float epW = std::floor((m.innerW - gap) * 0.62f);

            cy += 16.0f;
            rEdExtEndpoint_ = { m.ix, cy, m.ix + epW, cy + kInputH };
            rEdExtModel_    = { m.ix + epW + gap, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 8.0f;

            cy += 16.0f;
            rEdExtTransEp_    = { m.ix, cy, m.ix + epW, cy + kInputH };
            rEdExtTransModel_ = { m.ix + epW + gap, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 8.0f;

            cy += 16.0f;
            rEdExtApiKey_ = { m.ix, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 10.0f;

            addTarget(ACT_EXT_TEST, { m.ix, cy, m.ix + 132.0f, cy + 30.0f }, false);
            cy += 30.0f;
        } else if (activeProvider_ == AiProvider::CloudApi) {
            const auto& cp = cloudPresets();
            float px = m.ix;
            for (int i = 0; i < static_cast<int>(cp.size()); ++i) {
                float pw = 88.0f;
                addTarget(ACT_CLOUD_PRESET, { px, cy, px + pw, cy + 28.0f }, false, i);
                px += pw + 8.0f;
            }
            cy += 28.0f + 14.0f;

            cy += 16.0f;
            rEdCloudEndpoint_ = { m.ix, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 12.0f;

            cy += 16.0f;
            float gap = 12.0f;
            float mw = std::floor((m.innerW - gap) * 0.48f);
            rEdCloudModel_  = { m.ix, cy, m.ix + mw, cy + kInputH };
            rEdCloudApiKey_ = { m.ix + mw + gap, cy, m.ix + m.innerW, cy + kInputH };
            cy += kInputH + 14.0f;

            addTarget(ACT_CLOUD_TEST, { m.ix, cy, m.ix + 132.0f, cy + 30.0f }, false);
            cy += 32.0f;
        } else {
            cy += 42.0f;
        }

        rConfigCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rConfigCard_.bottom + 18.0f;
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

        float bx = rEffectiveBanner_.left + 14.0f;
        float by = rEffectiveBanner_.top + 9.0f;
        float pw = p.drawPill(bx, by, L"IN EFFECT", p.br.success.Get(), nullptr, p.br.onAccent.Get());
        p.drawVCentered(utf8ToWide(describePipelineUtf8(savedCfg_)), p.fmt.badge.Get(),
                        { bx + pw + 10.0f, by, rEffectiveBanner_.right - 14.0f, by + 20.0f }, p.br.primary.Get());
    }

    // Card 1: Mutually exclusive 4-provider radio grid
    p.drawCard(rProviderCard_);
    p.drawText(L"AI PROVIDER (EXCLUSIVELY ONE ACTIVE AT A TIME)", p.fmt.section.Get(),
               D2D1::RectF(m.ix, rProviderCard_.top + kCardPadY, m.ix + m.innerW, rProviderCard_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());

    struct ProvMeta {
        AiProvider prov;
        const wchar_t* title;
        const wchar_t* sub;
    };
    static const ProvMeta kProviders[4] = {
        { AiProvider::BuiltinLocal,  L"Built-in Local (llama.cpp)",          L"Official HoverDict engine \x00B7 runs Model Library GGUFs" },
        { AiProvider::ExternalLocal, L"External Local (Ollama / LM Studio)", L"Use your own local Ollama (11434) or LM Studio server" },
        { AiProvider::CloudApi,      L"Custom / Cloud API",                  L"OpenAI, Gemini, DeepSeek, or custom API link" },
        { AiProvider::Off,           L"Offline Only",                        L"Instant offline dictionaries only \x00B7 0 AI overhead" }
    };

    const AiProvider savedProvider = savedCfg_.ai.effectiveProvider();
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

        float pillReserve = isSavedActive ? 68.0f : 10.0f;
        p.drawText(kProviders[i].title, p.fmt.badge.Get(),
                   D2D1::RectF(tr.left + 34.0f, tr.top + 10.0f, tr.right - pillReserve, tr.top + 28.0f),
                   sel ? p.br.primary.Get() : p.br.sec.Get());
        p.drawText(kProviders[i].sub, p.fmt.smallNoWrap.Get(),
                   D2D1::RectF(tr.left + 34.0f, tr.top + 30.0f, tr.right - 10.0f, tr.bottom - 8.0f),
                   p.br.muted.Get());

        if (isSavedActive) {
            float bw = p.measureBadgeW(L"ACTIVE");
            p.drawPill(tr.right - 10.0f - bw, tr.top + 9.0f, L"ACTIVE",
                       p.br.successSoft.Get(), p.br.success.Get(), p.br.success.Get());
        }
    }

    // Card 2: Exclusive configuration for the selected provider
    p.drawCard(rConfigCard_, true);

    if (activeProvider_ == AiProvider::BuiltinLocal) {
        p.drawText(L"BUILT-IN LOCAL (LLAMA.CPP) CONFIGURATION", p.fmt.section.Get(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY, m.ix + m.innerW, rConfigCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());

        const InstalledModel* vm = findInstalledById(selectedVisionId_);
        const InstalledModel* tm = findInstalledById(selectedTranslateId_);

        std::wstring vTitle = vm ? utf8ToWide(vm->displayName) : L"No Vision model installed";
        std::wstring vSub = vm ? utf8ToWide(formatBytesHuman(vm->totalBytes) + " · Local VLM")
                               : L"Download a Vision model from Model Library";
        std::wstring tTitle = tm ? utf8ToWide(tm->displayName) : L"Same as Vision Model (All-in-One)";
        std::wstring tSub = tm
            ? utf8ToWide(formatBytesHuman(tm->totalBytes) + (tm->isDedicatedMt ? " · Dedicated MT (Split)" : " · Split Translator"))
            : L"Single model does detection & translation";

        p.drawPickerBox(rVisionPicker_, L"Word & Sentence Detection (Vision)", vTitle, vSub,
                        activeDropdown_ == DropdownKind::VisionModel, isTargetHovered(ACT_OPEN_VISION_DROP));
        p.drawPickerBox(rTranslatePicker_, L"Translation Model", tTitle, tSub,
                        activeDropdown_ == DropdownKind::TranslateModel, isTargetHovered(ACT_OPEN_TRANS_DROP));

        p.drawText(L"Hardware Acceleration", p.fmt.label.Get(),
                   D2D1::RectF(rAccelSection_.left + 1.0f, rAccelSection_.top, rAccelSection_.right, rAccelSection_.top + 16.0f),
                   p.br.sec.Get());
        p.drawSegmented(collectSegments(ACT_ACCEL_SEG, 4), accelIdx_, { L"Auto", L"GPU", L"NPU", L"CPU Only" });

        float hwY = rAccelSection_.top + 52.0f;
        std::wstring hwLine = utf8ToWide(hwInv_.summaryLine());
        ID2D1Brush* hwBr = p.br.muted.Get();
        if (accelIdx_ == 3) {
            hwLine = L"Pure CPU mode (--device none -ngl 0 --no-mmproj-offload) \x00B7 0 VRAM used";
            hwBr = p.br.sec.Get();
        } else if (accelIdx_ == 2 && hwInv_.probed && !hwInv_.hasRuntimeNpu()) {
            hwLine = utf8ToWide(hwInv_.summaryLine()) + L"  \x00B7  No NPU backend in current runtime (safe CPU fallback; set NPU runtime in Advanced)";
            hwBr = p.br.warning.Get();
        } else if (accelIdx_ == 1 && hwInv_.probed && !hwInv_.hasRuntimeGpu()) {
            hwLine = L"No GPU device reported by current llama-server (safe CPU fallback)";
            hwBr = p.br.warning.Get();
        }
        p.drawText(hwLine, p.fmt.smallNoWrap.Get(),
                   D2D1::RectF(rAccelSection_.left, hwY, rAccelSection_.right, hwY + 20.0f), hwBr);

        for (const auto& t : targets_) {
            if (t.kind == ACT_BUILTIN_TEST) {
                p.drawSecondaryBtn(t.rect, L"Test Connection", isTargetHovered(ACT_BUILTIN_TEST));
                if (!builtinStatusText_.empty()) {
                    ID2D1Brush* sb = (builtinStatusKind_ == 2) ? p.br.success.Get()
                                   : ((builtinStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                    p.drawVCentered(builtinStatusText_, p.fmt.smallNoWrap.Get(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW - 196.0f, t.rect.bottom }, sb);
                }
            } else if (t.kind == ACT_GOTO_LIBRARY_CATALOG) {
                p.drawSecondaryBtn(t.rect, L"Download Models \x2192", isTargetHovered(ACT_GOTO_LIBRARY_CATALOG), true, false, true);
            }
        }
    } else if (activeProvider_ == AiProvider::ExternalLocal) {
        p.drawText(L"EXTERNAL LOCAL SERVER (OLLAMA / LM STUDIO / CUSTOM LOCAL)", p.fmt.section.Get(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY, m.ix + m.innerW, rConfigCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());

        const auto& ep = externalPresets();
        for (const auto& t : targets_) {
            if (t.kind == ACT_EXT_PRESET && t.index >= 0 && t.index < static_cast<int>(ep.size())) {
                p.drawSecondaryBtn(t.rect, ep[t.index].label, isTargetHovered(ACT_EXT_PRESET, t.index));
            } else if (t.kind == ACT_EXT_AUTO_DETECT) {
                p.drawSecondaryBtn(t.rect, L"Auto-Detect Running", isTargetHovered(ACT_EXT_AUTO_DETECT), true, false, true);
            }
        }

        p.drawInputFrame(rEdExtEndpoint_, edExtEndpoint_, L"Primary Endpoint URL (OpenAI-compatible /v1/chat/completions)");
        p.drawInputFrame(rEdExtModel_, edExtModel_, L"Primary Model Name");
        p.drawInputFrame(rEdExtTransEp_, edExtTransEp_, L"Split Translator Endpoint URL (Optional)");
        p.drawInputFrame(rEdExtTransModel_, edExtTransModel_, L"Split Translator Model (Optional)");
        p.drawInputFrame(rEdExtApiKey_, edExtApiKey_, L"Local API Key (Optional)");

        for (const auto& t : targets_) {
            if (t.kind == ACT_EXT_TEST) {
                p.drawSecondaryBtn(t.rect, L"Test Connection", isTargetHovered(ACT_EXT_TEST));
                if (!externalStatusText_.empty()) {
                    ID2D1Brush* sb = (externalStatusKind_ == 2) ? p.br.success.Get()
                                   : ((externalStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                    p.drawVCentered(externalStatusText_, p.fmt.smallNoWrap.Get(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, sb);
                } else {
                    p.drawVCentered(L"Built-in llama-server stops automatically when External Local is active",
                                    p.fmt.smallNoWrap.Get(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, p.br.muted.Get());
                }
            }
        }
    } else if (activeProvider_ == AiProvider::CloudApi) {
        p.drawText(L"CUSTOM / CLOUD API CONFIGURATION (OPENAI-COMPATIBLE)", p.fmt.section.Get(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY, m.ix + m.innerW, rConfigCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());

        const auto& cp = cloudPresets();
        for (const auto& t : targets_) {
            if (t.kind == ACT_CLOUD_PRESET && t.index >= 0 && t.index < static_cast<int>(cp.size())) {
                p.drawSecondaryBtn(t.rect, cp[t.index].label, isTargetHovered(ACT_CLOUD_PRESET, t.index));
            }
        }
        p.drawInputFrame(rEdCloudEndpoint_, edCloudEndpoint_, L"Custom / Cloud API Endpoint URL");
        p.drawInputFrame(rEdCloudModel_, edCloudModel_, L"Model Name");
        p.drawInputFrame(rEdCloudApiKey_, edCloudApiKey_, L"API Key");

        for (const auto& t : targets_) {
            if (t.kind == ACT_CLOUD_TEST) {
                p.drawSecondaryBtn(t.rect, L"Test Connection", isTargetHovered(ACT_CLOUD_TEST));
                if (!cloudStatusText_.empty()) {
                    ID2D1Brush* sb = (cloudStatusKind_ == 2) ? p.br.success.Get()
                                   : ((cloudStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                    p.drawVCentered(cloudStatusText_, p.fmt.smallNoWrap.Get(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, sb);
                } else {
                    p.drawVCentered(L"Built-in llama-server stops automatically when Custom / Cloud API is active",
                                    p.fmt.smallNoWrap.Get(),
                                    { t.rect.right + 12.0f, t.rect.top, m.ix + m.innerW, t.rect.bottom }, p.br.muted.Get());
                }
            }
        }
    } else {
        p.drawText(L"OFFLINE DICTIONARY MODE", p.fmt.section.Get(),
                   D2D1::RectF(m.ix, rConfigCard_.top + kCardPadY, m.ix + m.innerW, rConfigCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());
        p.drawText(L"AI context extraction and sentence translation are disabled. HoverDict uses your offline dictionaries only with zero GPU, NPU, or network usage.",
                   p.fmt.smallWrap.Get(),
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
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        }

        default:
            return false;
    }
}

} // namespace hoverdict
