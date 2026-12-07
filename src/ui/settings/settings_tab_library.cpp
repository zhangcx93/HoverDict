#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutLibraryTab(const LayoutMetrics& m, float y) {
    // Card 1: Compact Storage Overview (no meaningless 100% bar)
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 50.0f;
        rStorageCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rStorageCard_.bottom + kCardGap;
    }

    // Sub-tab segmented bar: Installed (N) | Official Catalog | Hugging Face
    {
        float segH = 34.0f;
        rLibrarySubTabs_ = { m.cardLeft, y, m.cardLeft + m.cardW, y + segH };
        float sw = (m.cardW - 6.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            addTarget(ACT_LIB_SUBTAB, { m.cardLeft + 3.0f + i * sw, y + 3.0f, m.cardLeft + 3.0f + (i + 1) * sw, y + segH - 3.0f }, false, i);
        }
        y += segH + 20.0f;
    }

    // In Use status reflects the SAVED/EFFECTIVE config, not uncommitted selections
    const bool savedBuiltinActive = (savedCfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal);
    const std::string savedVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_)
                                           : savedCfg_.ai.activeVisionModelId;
    const std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
                                           : savedCfg_.ai.activeTranslateModelId;

    if (librarySubTab_ == 0) {
        // Installed Models (storage & deletion only — no redundant activation buttons)
        float cTop = y;
        float cy = cTop + kCardPadY + 32.0f;
        if (!savedBuiltinActive) {
            cy += 26.0f;
        }
        if (installedModels_.empty()) {
            cy += 64.0f;
        } else {
            for (int i = 0; i < static_cast<int>(installedModels_.size()); ++i) {
                const auto& inst = installedModels_[i];
                float rowH = 68.0f;
                InstalledRowLayout rl;
                rl.installedIdx = i;
                rl.rowRect = { m.ix, cy, m.ix + m.innerW, cy + rowH };
                rl.isInUseVision = (savedBuiltinActive && savedVid == inst.id);
                rl.isInUseTranslate = (savedBuiltinActive && !savedTid.empty() && savedTid == inst.id);

                float btnY = cy + (rowH - 30.0f) * 0.5f;
                rl.deleteBtnRect = { m.ix + m.innerW - 78.0f, btnY, m.ix + m.innerW - 10.0f, btnY + 30.0f };
                addTarget(ACT_INSTALLED_DELETE, rl.deleteBtnRect, false, i, inst.id);

                installedRows_.push_back(rl);
                cy += rowH + 12.0f;
            }
            cy -= 6.0f;
        }
        rInstalledCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rInstalledCard_.bottom + 24.0f;
    } else if (librarySubTab_ == 1) {
        // Official Recommended Pareto Catalog (downloads only — read-only Installed / In Use pills)
        float filterW = 304.0f;
        float fx = m.cardLeft + m.cardW - filterW;
        if (fx < m.cardLeft + 210.0f) {
            y += 34.0f;
            fx = m.cardLeft;
        }
        float fEach = (filterW - 6.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            addTarget(ACT_CATALOG_FILTER, { fx + 3.0f + i * fEach, y + 3.0f, fx + 3.0f + (i + 1) * fEach, y + 29.0f }, false, i);
        }
        y += 48.0f;

        const auto& catalog = getOfficialModelCatalog();
        std::vector<int> visibleIdx;
        for (int i = 0; i < static_cast<int>(catalog.size()); ++i) {
            if (catalogFilter_ == 1 && catalog[i].role != ModelRole::VisionAndTranslate) continue;
            if (catalogFilter_ == 2 && catalog[i].role != ModelRole::TranslatorOnly) continue;
            visibleIdx.push_back(i);
        }

        bool twoCols = (m.cardW >= 576.0f);
        float gridGap = 16.0f;
        float colW = twoCols ? std::floor((m.cardW - gridGap) * 0.5f) : m.cardW;
        float cardH = 166.0f;

        for (size_t k = 0; k < visibleIdx.size(); ++k) {
            int cIdx = visibleIdx[k];
            const auto& spec = catalog[cIdx];
            int col = twoCols ? static_cast<int>(k % 2) : 0;
            int row = twoCols ? static_cast<int>(k / 2) : static_cast<int>(k);

            float cx = m.cardLeft + col * (colW + gridGap);
            float cy0 = y + row * (cardH + gridGap);

            CatalogCardLayout cl;
            cl.catalogIdx = cIdx;
            cl.cardRect = { cx, cy0, cx + colW, cy0 + cardH };

            const InstalledModel* inst = findInstalledById(spec.id);
            cl.isInstalled = (inst != nullptr);
            cl.installedBytes = inst ? inst->totalBytes : 0;
            cl.isDownloading = (dlSnap_.active && dlSnap_.modelId == spec.id);
            cl.isInUseVision = (savedBuiltinActive && savedVid == spec.id);
            cl.isInUseTranslate = (savedBuiltinActive && !savedTid.empty() && savedTid == spec.id);

            float footY = cl.cardRect.bottom - 44.0f;
            if (cl.isDownloading) {
                cl.actionBtnRect = { cl.cardRect.right - 18.0f - 74.0f, footY, cl.cardRect.right - 18.0f, footY + 30.0f };
                cl.progressBarRect = { cl.cardRect.left + 18.0f, footY + 15.0f, cl.actionBtnRect.left - 12.0f, footY + 23.0f };
                addTarget(ACT_CATALOG_CANCEL_DL, cl.actionBtnRect, false, cIdx, spec.id);
            } else if (!cl.isInstalled) {
                float bw = 136.0f;
                cl.actionBtnRect = { cl.cardRect.right - 18.0f - bw, footY, cl.cardRect.right - 18.0f, footY + 30.0f };
                addTarget(ACT_CATALOG_DOWNLOAD, cl.actionBtnRect, false, cIdx, spec.id);
            }

            catalogCards_.push_back(cl);
        }

        int totalRows = twoCols ? static_cast<int>((visibleIdx.size() + 1) / 2) : static_cast<int>(visibleIdx.size());
        if (totalRows > 0) {
            y += totalRows * cardH + (totalRows - 1) * gridGap + 24.0f;
        }
    } else {
        // Hugging Face Market Download
        float cTop = y;
        float cy = cTop + kCardPadY + 46.0f;

        float btnW = 118.0f;
        rEdMarketQuery_ = { m.ix, cy, m.ix + m.innerW - btnW - 12.0f, cy + kInputH };
        addTarget(ACT_MARKET_LOOKUP, { m.ix + m.innerW - btnW, cy, m.ix + m.innerW, cy + kInputH }, false);
        cy += kInputH + 14.0f;

        if (!marketStatus_.empty()) cy += 24.0f;

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            cy += 28.0f;
            if (!marketInspect_.mmprojFiles.empty()) {
                rMarketVisionToggle_ = { m.ix, cy, m.ix + m.innerW, cy + 28.0f };
                addTarget(ACT_MARKET_TOGGLE_VISION, rMarketVisionToggle_, false);
                cy += 34.0f;
            }
            rMarketMtToggle_ = { m.ix, cy, m.ix + m.innerW, cy + 28.0f };
            addTarget(ACT_MARKET_TOGGLE_MT, rMarketMtToggle_, false);
            cy += 36.0f;

            int showN = std::min<int>(static_cast<int>(marketInspect_.modelFiles.size()), 8);
            for (int i = 0; i < showN; ++i) {
                RectF rr{ m.ix, cy, m.ix + m.innerW, cy + 36.0f };
                marketQuantRows_.push_back({ i, rr, rr });
                addTarget(ACT_MARKET_SELECT_QUANT, rr, false, i);
                cy += 42.0f;
            }
            cy += 8.0f;

            rMarketDownloadBtn_ = { m.ix, cy, m.ix + 224.0f, cy + 34.0f };
            if (dlSnap_.active) {
                addTarget(ACT_CATALOG_CANCEL_DL, { m.ix + m.innerW - 88.0f, cy, m.ix + m.innerW, cy + 34.0f }, false);
            } else {
                addTarget(ACT_MARKET_DOWNLOAD, rMarketDownloadBtn_, false);
            }
            cy += 36.0f;
        } else if (!marketSearchHits_.empty()) {
            int showN = std::min<int>(static_cast<int>(marketSearchHits_.size()), 8);
            for (int i = 0; i < showN; ++i) {
                RectF rr{ m.ix, cy, m.ix + m.innerW, cy + 40.0f };
                RectF br{ m.ix + m.innerW - 88.0f, cy + 5.0f, m.ix + m.innerW - 6.0f, cy + 35.0f };
                marketHitRows_.push_back({ i, rr, br });
                addTarget(ACT_MARKET_INSPECT_HIT, rr, false, i, marketSearchHits_[i].repoId);
                cy += 46.0f;
            }
        }

        rMarketCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rMarketCard_.bottom + 24.0f;
    }

    return y;
}

void SettingsWindow::renderLibraryTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    // Card 1: Compact Storage Overview (used storage + real disk free space)
    p.drawCard(rStorageCard_);
    p.drawText(trW(uiLang_, StrId::SetSecLocalModelStorage), ui::text::section(),
               D2D1::RectF(m.ix, rStorageCard_.top + kCardPadY, m.ix + 280.0f, rStorageCard_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());

    float sy = rStorageCard_.top + kCardPadY + 18.0f;
    std::wstring usedLbl = utf8ToWide(formatBytesHuman(totalStorageBytes_));
    p.drawText(usedLbl, ui::text::bigMetric(),
               D2D1::RectF(m.ix, sy, m.ix + 160.0f, sy + 28.0f), p.br.primary.Get());
    float usedW = p.measureTextW(usedLbl, ui::text::bigMetric(), 160.0f);

    float metaRight = m.ix + m.innerW;
    if (freeDiskBytes_ > 0) {
        std::wstring freePill = trFmtW(uiLang_, StrId::SetLibFreeDiskFmt, utf8ToWide(formatBytesHuman(freeDiskBytes_)));
        float pw = p.measureBadgeW(freePill);
        p.drawPill(m.ix + m.innerW - pw, sy + 5.0f, freePill, p.br.ctrl.Get(), p.br.border.Get(), p.br.sec.Get());
        metaRight = m.ix + m.innerW - pw - 10.0f;
    }

    std::wstring stMeta = trFmtW(uiLang_, StrId::SetLibAcrossModelsFmt, std::to_wstring(installedModels_.size())) +
                          L"  \x00B7  " + utf8ToWide(modelMgr_ ? modelMgr_->modelsDirUtf8() : "models");
    p.drawVCentered(stMeta, ui::text::caption(),
                    { m.ix + std::max(88.0f, usedW + 14.0f), sy + 4.0f, metaRight, sy + 26.0f }, p.br.muted.Get());

    // Sub-tab segmented bar
    std::wstring instTabLbl = trFmtW(uiLang_, StrId::SetSubTabInstalledFmt, std::to_wstring(installedModels_.size()));
    p.drawSegmented(collectSegments(ACT_LIB_SUBTAB, 3), librarySubTab_,
                    { instTabLbl, trW(uiLang_, StrId::SetSubTabOfficial), trW(uiLang_, StrId::SetSubTabHuggingFace) });

    if (librarySubTab_ == 0) {
        // Installed Models
        p.drawCard(rInstalledCard_);
        p.drawText(trW(uiLang_, StrId::SetSecInstalledModels), ui::text::section(),
                   D2D1::RectF(m.ix, rInstalledCard_.top + kCardPadY, m.ix + 260.0f, rInstalledCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());
        p.drawVCentered(trW(uiLang_, StrId::SetSelectActiveHint), ui::text::caption(),
                        { m.ix + 200.0f, rInstalledCard_.top + kCardPadY - 1.0f, m.ix + m.innerW, rInstalledCard_.top + kCardPadY + 16.0f },
                        p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);

        const AiProvider savedProvLib = savedCfg_.ai.effectiveProvider();
        const std::string savedTidLib = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
                                                  : savedCfg_.ai.activeTranslateModelId;
        if (savedProvLib != AiProvider::BuiltinLocal) {
            std::wstring note = trW(uiLang_, StrId::SetProvBuiltinTitle) + L" (" +
                                providerDisplayNameLocalized(uiLang_, savedProvLib) + L")";
            p.drawText(note, ui::text::caption(),
                       D2D1::RectF(m.ix, rInstalledCard_.top + kCardPadY + 20.0f, m.ix + m.innerW, rInstalledCard_.top + kCardPadY + 38.0f),
                       p.br.warning.Get());
        }

        if (installedModels_.empty()) {
            p.drawCentered(trW(uiLang_, StrId::SetNoModelsInstalled),
                           ui::text::captionWrap(),
                           { m.ix, rInstalledCard_.top + 40.0f, m.ix + m.innerW, rInstalledCard_.bottom - 10.0f }, p.br.muted.Get());
        } else {
            for (const auto& rl : installedRows_) {
                const auto& inst = installedModels_[rl.installedIdx];
                bool inUse = rl.isInUseVision || rl.isInUseTranslate;
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                    D2D1::RectF(rl.rowRect.left, rl.rowRect.top, rl.rowRect.right, rl.rowRect.bottom),
                    ui::kRadiusInset, ui::kRadiusInset);
                p.rt->FillRoundedRectangle(rr, inUse ? p.br.accentSoft.Get() : p.br.inset.Get());
                p.rt->DrawRoundedRectangle(rr, inUse ? p.br.accentBd.Get() : p.br.insetBorder.Get(), 1.0f);

                float lx = rl.rowRect.left + 14.0f;
                float ly = rl.rowRect.top + 11.0f;
                float textRight = rl.deleteBtnRect.left - 86.0f;

                std::wstring nm = utf8ToWide(inst.displayName);
                p.drawText(nm, ui::text::cardTitle(),
                           D2D1::RectF(lx, ly, std::max(lx + 110.0f, textRight - 140.0f), ly + 21.0f), p.br.primary.Get());

                float titleW = p.measureTextW(nm, ui::text::cardTitle(), 260.0f);
                float bx = (titleW > 0.0f) ? (lx + std::min(220.0f, titleW) + 10.0f) : lx;
                if (bx + 54.0f < textRight) {
                    bx += p.drawPill(bx, ly + 1.0f, trW(uiLang_, inst.hasVision() ? StrId::SetLibRoleVlm : StrId::SetLibRoleTranslator),
                                     inst.hasVision() ? p.br.ctrl.Get() : p.br.lemmaBg.Get(),
                                     inst.hasVision() ? p.br.border.Get() : p.br.lemmaBd.Get(),
                                     inst.hasVision() ? p.br.sec.Get() : p.br.lemmaTxt.Get()) + 6.0f;
                }
                if (rl.isInUseVision && bx + 92.0f < textRight) {
                    std::wstring uLbl = trW(uiLang_, savedTidLib.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision);
                    bx += p.drawPill(bx, ly + 1.0f, uLbl, p.br.successSoft.Get(), p.br.success.Get(), p.br.success.Get()) + 6.0f;
                }
                if (rl.isInUseTranslate && bx + 104.0f < textRight) {
                    bx += p.drawPill(bx, ly + 1.0f, trW(uiLang_, StrId::SetLibInUseTranslator), p.br.successSoft.Get(), p.br.success.Get(), p.br.success.Get()) + 6.0f;
                }

                std::wstring detail = utf8ToWide(inst.modelPath);
                if (!inst.mmprojPath.empty()) {
                    size_t sl = inst.mmprojPath.find_last_of("\\/");
                    std::string mmName = (sl == std::string::npos) ? inst.mmprojPath : inst.mmprojPath.substr(sl + 1);
                    detail += L"  +  " + utf8ToWide(mmName) + L" (" +
                              utf8ToWide(formatBytesHuman(inst.mmprojBytes)) + L" " + trW(uiLang_, StrId::SetLibVisionTag) + L")";
                }
                p.drawText(detail, ui::text::caption(),
                           D2D1::RectF(lx, ly + 29.0f, textRight, rl.rowRect.bottom - 8.0f), p.br.muted.Get());

                p.drawVCentered(utf8ToWide(formatBytesHuman(inst.totalBytes)), ui::text::caption(true),
                                { textRight + 4.0f, rl.rowRect.top, rl.deleteBtnRect.left - 12.0f, rl.rowRect.bottom },
                                p.br.primary.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);

                p.drawSecondaryBtn(rl.deleteBtnRect, trW(uiLang_, StrId::Delete),
                                   isTargetHovered(ACT_INSTALLED_DELETE, rl.installedIdx, inst.id), true, true, false);
            }
        }
    } else if (librarySubTab_ == 1) {
        // Official Recommended Pareto Catalog
        float secY = rLibrarySubTabs_.bottom + 20.0f;
        p.drawText(trW(uiLang_, StrId::SetSecOfficialCatalog), ui::text::section(),
                   D2D1::RectF(m.cardLeft + 2.0f, secY, m.cardLeft + 280.0f, secY + 17.0f), p.br.accentTxt.Get());
        p.drawText(trW(uiLang_, StrId::SetOfficialCatalogSub),
                   ui::text::caption(),
                   D2D1::RectF(m.cardLeft + 2.0f, secY + 19.0f, m.cardLeft + m.cardW - 314.0f, secY + 37.0f), p.br.muted.Get());

        p.drawSegmented(collectSegments(ACT_CATALOG_FILTER, 3), catalogFilter_,
                        { trW(uiLang_, StrId::SetFilterAll), trW(uiLang_, StrId::SetFilterVision), trW(uiLang_, StrId::SetFilterTranslators) });

        const auto& catalog = getOfficialModelCatalog();
        const std::string savedTidCat = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
                                                  : savedCfg_.ai.activeTranslateModelId;
        for (const auto& cl : catalogCards_) {
            const auto& spec = catalog[cl.catalogIdx];
            bool inUse = cl.isInUseVision || cl.isInUseTranslate;
            p.drawCard(cl.cardRect, inUse || spec.isFeatured);

            float x = cl.cardRect.left + 18.0f;
            float rEdge = cl.cardRect.right - 18.0f;
            float y0 = cl.cardRect.top + 16.0f;

            p.drawText(utf8ToWide(spec.displayName), ui::text::cardTitle(),
                       D2D1::RectF(x, y0, rEdge - 148.0f, y0 + 22.0f), p.br.primary.Get());

            float px = rEdge;
            std::wstring roleLbl = trW(uiLang_, (spec.role == ModelRole::TranslatorOnly) ? StrId::SetLibRoleTranslator : StrId::SetLibRoleVlm);
            float roleW = p.measureBadgeW(roleLbl);
            px -= roleW;
            p.drawPill(px, y0 + 1.0f, roleLbl,
                       spec.role == ModelRole::TranslatorOnly ? p.br.lemmaBg.Get() : p.br.ctrl.Get(),
                       spec.role == ModelRole::TranslatorOnly ? p.br.lemmaBd.Get() : p.br.border.Get(),
                       spec.role == ModelRole::TranslatorOnly ? p.br.lemmaTxt.Get() : p.br.sec.Get());

            if (!spec.tierBadge.empty()) {
                std::wstring tb = localizedModelTierBadge(uiLang_, spec.id, spec.tierBadge);
                float bw = p.measureBadgeW(tb);
                px -= (bw + 6.0f);
                bool greenBadge = (spec.role == ModelRole::TranslatorOnly && spec.isFeatured);
                p.drawPill(px, y0 + 1.0f, tb,
                           greenBadge ? p.br.successSoft.Get() : (spec.isFeatured ? p.br.accentSoft.Get() : p.br.inset.Get()),
                           greenBadge ? p.br.success.Get() : (spec.isFeatured ? p.br.accentBd.Get() : p.br.div.Get()),
                           greenBadge ? p.br.success.Get() : (spec.isFeatured ? p.br.accentTxt.Get() : p.br.muted.Get()));
            }

            float y1 = y0 + 30.0f;
            std::wstring specsLine = utf8ToWide(formatBytesHuman(spec.approxStorageBytes)) + L" " +
                                     trW(uiLang_, StrId::SetLibDiskUnit) + L" \x00B7 " +
                                     ui::formatVramEst(spec.estVramGb);
            p.drawText(specsLine, ui::text::caption(), D2D1::RectF(x, y1, rEdge - 134.0f, y1 + 17.0f), p.br.sec.Get());

            float qx = rEdge - 132.0f;
            p.drawText(trW(uiLang_, StrId::SetLibQualShort), ui::text::caption(), D2D1::RectF(qx, y1, qx + 28.0f, y1 + 17.0f), p.br.muted.Get());
            p.drawMeterDots(qx + 29.0f, y1 + 6.0f, spec.qualityStars, 5, p.br.accent.Get());
            p.drawText(trW(uiLang_, StrId::SetLibSpdShort), ui::text::caption(), D2D1::RectF(qx + 68.0f, y1, qx + 96.0f, y1 + 17.0f), p.br.muted.Get());
            p.drawMeterDots(qx + 97.0f, y1 + 6.0f, spec.speedStars, 5, p.br.success.Get());

            float y2 = y1 + 25.0f;
            p.drawText(localizedModelSummary(uiLang_, spec.id, spec.summary), ui::text::captionWrap(),
                       D2D1::RectF(x, y2, rEdge, cl.cardRect.bottom - 50.0f), p.br.muted.Get());

            float fy = cl.cardRect.bottom - 44.0f;
            if (cl.isDownloading) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.0f;
                int pctInt = static_cast<int>(std::round(pct * 100.0f));
                std::wstring dlInfo = std::to_wstring(pctInt) + L"%  \x00B7  " +
                                      utf8ToWide(formatBytesHuman(dlSnap_.downloadedBytes));
                std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
                if (!spd.empty()) dlInfo += L"  \x00B7  " + spd;
                p.drawText(dlInfo, ui::text::caption(),
                           D2D1::RectF(x, fy - 2.0f, cl.actionBtnRect.left - 10.0f, fy + 14.0f), p.br.accentTxt.Get());
                p.drawProgressBar(cl.progressBarRect, pct);
                p.drawSecondaryBtn(cl.actionBtnRect, trW(uiLang_, StrId::Cancel),
                                   isTargetHovered(ACT_CATALOG_CANCEL_DL, cl.catalogIdx, spec.id), true, true);
            } else if (cl.isInstalled) {
                p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 4.5f, fy + 14.0f), 3.5f, 3.5f), p.br.success.Get());
                std::wstring instLbl = trFmtW(uiLang_, StrId::SetLibOnDiskFmt, utf8ToWide(formatBytesHuman(cl.installedBytes)));
                p.drawVCentered(instLbl, ui::text::caption(),
                                { x + 13.0f, fy, rEdge - 118.0f, fy + 28.0f }, p.br.muted.Get());

                std::wstring statusBadge = cl.isInUseVision
                    ? trW(uiLang_, savedTidCat.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision)
                    : trW(uiLang_, cl.isInUseTranslate ? StrId::SetLibInUseMt : StrId::SetDictInstalledBadge);
                float bw = p.measureBadgeW(statusBadge);
                p.drawPill(rEdge - bw, fy + 4.0f, statusBadge,
                           inUse ? p.br.successSoft.Get() : p.br.inset.Get(),
                           inUse ? p.br.success.Get() : p.br.insetBorder.Get(),
                           inUse ? p.br.success.Get() : p.br.sec.Get());
            } else {
                p.drawVCentered(utf8ToWide(spec.hardwareHint), ui::text::caption(),
                                { x, fy, cl.actionBtnRect.left - 8.0f, fy + 28.0f }, p.br.muted.Get());
                bool busy = dlSnap_.active;
                bool hov = !busy && isTargetHovered(ACT_CATALOG_DOWNLOAD, cl.catalogIdx, spec.id);
                std::wstring dlBtn = busy
                    ? trW(uiLang_, StrId::Busy)
                    : (trW(uiLang_, StrId::Download) + L" \x00B7 " + utf8ToWide(formatBytesHuman(spec.approxStorageBytes)));
                p.drawPrimaryBtn(cl.actionBtnRect, dlBtn, hov, !busy);
            }
        }
    } else {
        // Hugging Face Market Download
        p.drawCard(rMarketCard_);
        p.drawText(trW(uiLang_, StrId::SetSecHfMarket), ui::text::section(),
                   D2D1::RectF(m.ix, rMarketCard_.top + kCardPadY, m.ix + 340.0f, rMarketCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());
        p.drawText(trW(uiLang_, StrId::SetHfMarketSub),
                   ui::text::caption(),
                   D2D1::RectF(m.ix, rMarketCard_.top + kCardPadY + 16.0f, m.ix + m.innerW, rMarketCard_.top + kCardPadY + 34.0f),
                   p.br.muted.Get());

        p.drawInputFrame(rEdMarketQuery_, edMarketQuery_, nullptr);
        for (const auto& t : targets_) {
            if (t.kind == ACT_MARKET_LOOKUP) {
                p.drawPrimaryBtn(t.rect, trW(uiLang_, marketBusy_ ? StrId::SetBtnLookingUp : StrId::SetBtnLookup),
                                 !marketBusy_ && isTargetHovered(ACT_MARKET_LOOKUP), !marketBusy_);
            }
        }

        if (!marketStatus_.empty()) {
            ID2D1Brush* sb = (marketStatusKind_ == 2) ? p.br.success.Get()
                           : ((marketStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
            p.drawText(marketStatus_, ui::text::caption(),
                       D2D1::RectF(m.ix, rEdMarketQuery_.bottom + 8.0f, m.ix + m.innerW, rEdMarketQuery_.bottom + 26.0f), sb);
        }

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            float ry = rEdMarketQuery_.bottom + (marketStatus_.empty() ? 10.0f : 32.0f);
            std::wstring rHead = utf8ToWide(marketInspect_.repoId) + L"  \x00B7  " +
                                 ui::formatDownloadsCompact(marketInspect_.downloads);
            p.drawText(rHead, ui::text::caption(true), D2D1::RectF(m.ix, ry, m.ix + m.innerW, ry + 20.0f), p.br.primary.Get());

            if (!rMarketVisionToggle_.empty()) {
                const auto& mm = marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)];
                std::wstring vLbl = trFmtW(uiLang_, StrId::SetLibIncludeVisionFmt,
                                           utf8ToWide(mm.filename), utf8ToWide(formatBytesHuman(mm.sizeBytes)));
                p.drawToggle(rMarketVisionToggle_, marketIncludeVision_, isTargetHovered(ACT_MARKET_TOGGLE_VISION), vLbl.c_str());
            }
            if (!rMarketMtToggle_.empty()) {
                std::wstring mtLbl = trW(uiLang_, StrId::SetToggleDedicatedMt);
                p.drawToggle(rMarketMtToggle_, marketDedicatedMt_, isTargetHovered(ACT_MARKET_TOGGLE_MT),
                             mtLbl.c_str());
            }

            for (const auto& qr : marketQuantRows_) {
                const auto& opt = marketInspect_.modelFiles[qr.index];
                bool sel = (qr.index == selectedQuantIdx_);
                bool hov = isTargetHovered(ACT_MARKET_SELECT_QUANT, qr.index);
                D2D1_ROUNDED_RECT qrr = D2D1::RoundedRect(
                    D2D1::RectF(qr.rowRect.left, qr.rowRect.top, qr.rowRect.right, qr.rowRect.bottom), 7.0f, 7.0f);
                p.rt->FillRoundedRectangle(qrr, sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrl.Get() : p.br.inset.Get()));
                p.rt->DrawRoundedRectangle(qrr, sel ? p.br.accentBd.Get() : p.br.insetBorder.Get(), 1.0f);

                p.drawVCentered(utf8ToWide(opt.quantLabel), ui::text::caption(true),
                                { qr.rowRect.left + 12.0f, qr.rowRect.top, qr.rowRect.left + 130.0f, qr.rowRect.bottom },
                                sel ? p.br.accentTxt.Get() : p.br.primary.Get());
                p.drawVCentered(utf8ToWide(opt.filename), ui::text::caption(),
                                { qr.rowRect.left + 132.0f, qr.rowRect.top, qr.rowRect.right - 92.0f, qr.rowRect.bottom },
                                p.br.muted.Get());
                p.drawVCentered(utf8ToWide(formatBytesHuman(opt.sizeBytes)), ui::text::caption(true),
                                { qr.rowRect.right - 90.0f, qr.rowRect.top, qr.rowRect.right - 12.0f, qr.rowRect.bottom },
                                p.br.sec.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }

            if (dlSnap_.active) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.0f;
                std::wstring dlTxt = utf8ToWide(dlSnap_.stageText) + L" (" + std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%)";
                p.drawText(dlTxt, ui::text::caption(),
                           D2D1::RectF(m.ix, rMarketDownloadBtn_.top, m.ix + m.innerW - 96.0f, rMarketDownloadBtn_.top + 16.0f),
                           p.br.accentTxt.Get());
                p.drawProgressBar({ m.ix, rMarketDownloadBtn_.top + 20.0f, m.ix + m.innerW - 96.0f, rMarketDownloadBtn_.top + 28.0f }, pct);
                p.drawSecondaryBtn({ m.ix + m.innerW - 84.0f, rMarketDownloadBtn_.top, m.ix + m.innerW, rMarketDownloadBtn_.bottom },
                                   trW(uiLang_, StrId::Cancel), isTargetHovered(ACT_CATALOG_CANCEL_DL), true, true);
            } else if (!rMarketDownloadBtn_.empty()) {
                int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
                uint64_t tot = marketInspect_.modelFiles[qi].sizeBytes;
                if (marketIncludeVision_ && !marketInspect_.mmprojFiles.empty()) {
                    tot += marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)].sizeBytes;
                }
                std::wstring btnTxt = trFmtW(uiLang_, StrId::SetBtnDownloadSelectedFmt, utf8ToWide(formatBytesHuman(tot)));
                p.drawPrimaryBtn(rMarketDownloadBtn_, btnTxt, isTargetHovered(ACT_MARKET_DOWNLOAD));
            }
        } else if (!marketSearchHits_.empty()) {
            for (const auto& hr : marketHitRows_) {
                const auto& h = marketSearchHits_[hr.index];
                bool hov = isTargetHovered(ACT_MARKET_INSPECT_HIT, hr.index, h.repoId);
                D2D1_ROUNDED_RECT hrr = D2D1::RoundedRect(
                    D2D1::RectF(hr.rowRect.left, hr.rowRect.top, hr.rowRect.right, hr.rowRect.bottom), 7.0f, 7.0f);
                p.rt->FillRoundedRectangle(hrr, hov ? p.br.ctrl.Get() : p.br.inset.Get());
                p.rt->DrawRoundedRectangle(hrr, p.br.insetBorder.Get(), 1.0f);

                p.drawVCentered(utf8ToWide(h.repoId), ui::text::body(),
                                { hr.rowRect.left + 12.0f, hr.rowRect.top, hr.btnRect.left - 88.0f, hr.rowRect.bottom }, p.br.primary.Get());
                p.drawVCentered(ui::formatDownloadsCompact(h.downloads), ui::text::caption(),
                                { hr.btnRect.left - 84.0f, hr.rowRect.top, hr.btnRect.left - 10.0f, hr.rowRect.bottom },
                                p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
                p.drawSecondaryBtn(hr.btnRect, trW(uiLang_, StrId::Select), hov, true, false, true);
            }
        }
    }
}

bool SettingsWindow::handleLibraryAction(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_LIB_SUBTAB:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != librarySubTab_) {
                librarySubTab_ = ct.index;
                scrollY_ = 0.0f;
                if (librarySubTab_ == 0) refreshInstalledModels();
                computeLayout();
                positionNativeEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;

        case ACT_CATALOG_FILTER:
            if (ct.index >= 0 && ct.index <= 2) {
                catalogFilter_ = ct.index;
                computeLayout();
                positionNativeEdits();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;

        case ACT_CATALOG_DOWNLOAD: {
            const auto& cat = getOfficialModelCatalog();
            if (ct.index >= 0 && ct.index < static_cast<int>(cat.size())) {
                startOfficialDownload(cat[ct.index]);
            }
            return true;
        }

        case ACT_CATALOG_CANCEL_DL:
            if (modelMgr_) modelMgr_->cancelDownload();
            dlSnap_ = modelMgr_ ? modelMgr_->downloadState() : DownloadStateSnapshot{};
            computeLayout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;

        case ACT_INSTALLED_DELETE: {
            const InstalledModel* inst = findInstalledById(ct.strArg);
            if (inst) {
                openConfirmDeleteDialog(*inst);
            }
            return true;
        }

        case ACT_MARKET_LOOKUP:
            startMarketLookup();
            return true;

        case ACT_MARKET_INSPECT_HIT:
            if (!ct.strArg.empty()) {
                startMarketInspect(ct.strArg, "");
            }
            return true;

        case ACT_MARKET_SELECT_QUANT:
            if (ct.index >= 0 && ct.index < static_cast<int>(marketInspect_.modelFiles.size())) {
                selectedQuantIdx_ = ct.index;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;

        case ACT_MARKET_TOGGLE_VISION:
            marketIncludeVision_ = !marketIncludeVision_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;

        case ACT_MARKET_TOGGLE_MT:
            marketDedicatedMt_ = !marketDedicatedMt_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;

        case ACT_MARKET_DOWNLOAD:
            startMarketDownload();
            return true;

        default:
            return false;
    }
}

} // namespace hoverdict
