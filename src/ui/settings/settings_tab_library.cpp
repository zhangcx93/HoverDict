#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutLibraryTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // Card 1: Compact Storage Overview (exact symmetric padding + baseline-aligned metric row)
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceSM);
        rStorageSec_ = card.addSectionHeader();
        rStorageMetricRow_ = card.body().take(30.0f);
        rStorageCard_ = card.finish();
    }

    // Sub-tab segmented bar: Installed (N) | Official Catalog | Hugging Face
    {
        rLibrarySubTabs_ = page.take(ui::kButtonLgH);
        auto seg = ui::layoutSegmented(rLibrarySubTabs_, 3);
        for (int i = 0; i < 3; ++i) {
            addTarget(ACT_LIB_SUBTAB, seg.items[i], false, i);
        }
    }

    const bool savedBuiltinActive = (savedCfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal);
    const std::string savedVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_)
                                           : savedCfg_.ai.activeVisionModelId;
    const std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
                                           : savedCfg_.ai.activeTranslateModelId;

    if (librarySubTab_ == 0) {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        rInstalledSecRow_ = card.addSectionHeader(18.0f);
        rInstalledNote_ = {};
        rInstalledEmpty_ = {};

        if (!savedBuiltinActive) {
            rInstalledNote_ = card.body().take(18.0f, ui::kSpaceSM);
        }
        if (installedModels_.empty()) {
            rInstalledEmpty_ = card.body().take(64.0f);
        } else {
            float delW = measureBtnW(StrId::Delete, 68.0f, 14.0f);
            for (int i = 0; i < static_cast<int>(installedModels_.size()); ++i) {
                const auto& inst = installedModels_[i];
                RectF rowR = card.body().take(66.0f, i == 0 ? ui::kSpaceMD : 10.0f);
                InstalledRowLayout rl;
                rl.installedIdx = i;
                rl.rowRect = rowR;
                rl.isInUseVision = (savedBuiltinActive && savedVid == inst.id);
                rl.isInUseTranslate = (savedBuiltinActive && !savedTid.empty() && savedTid == inst.id);

                RectF inner = ui::insetRect(rowR, 14.0f, 0.0f);
                ui::HStack rowH(inner, 12.0f);
                rl.deleteBtnRect = rowH.takeRight(delW, 30.0f, ui::VAlign::Center);
                addTarget(ACT_INSTALLED_DELETE, rl.deleteBtnRect, false, i, inst.id);
                installedRows_.push_back(rl);
            }
        }
        rInstalledCard_ = card.finish();
    } else if (librarySubTab_ == 1) {
        // Official Recommended Pareto Catalog
        RectF hdrSlot = page.take(36.0f, ui::kSpaceLG);
        float filterW = 300.0f;
        if (hdrSlot.width() >= 530.0f) {
            ui::HStack hdr(hdrSlot, ui::kSpaceMD);
            RectF segR = hdr.takeRight(filterW, ui::kControlH, ui::VAlign::Center);
            rCatalogHdrRow_ = hdr.takeRemaining();
            auto seg = ui::layoutSegmented(segR, 3);
            for (int i = 0; i < 3; ++i) addTarget(ACT_CATALOG_FILTER, seg.items[i], false, i);
        } else {
            rCatalogHdrRow_ = hdrSlot;
            RectF segR = page.take(ui::kControlH, ui::kSpaceSM);
            auto seg = ui::layoutSegmented({ segR.left, segR.top, segR.left + std::min(filterW, segR.width()), segR.bottom }, 3);
            for (int i = 0; i < 3; ++i) addTarget(ACT_CATALOG_FILTER, seg.items[i], false, i);
        }

        const auto& catalog = getOfficialModelCatalog();
        std::vector<int> visibleIdx;
        for (int i = 0; i < static_cast<int>(catalog.size()); ++i) {
            if (catalogFilter_ == 1 && catalog[i].role != ModelRole::VisionAndTranslate) continue;
            if (catalogFilter_ == 2 && catalog[i].role != ModelRole::TranslatorOnly) continue;
            visibleIdx.push_back(i);
        }

        bool twoCols = (m.cardW >= 576.0f);
        int cols = twoCols ? 2 : 1;
        const float gridGap = ui::kSpaceLG;
        const float cardH = 166.0f;
        float gridH = ui::Grid(page.x(), page.nextY(), page.width(), cols, cardH, gridGap, gridGap)
            .totalHeight(static_cast<int>(visibleIdx.size()));
        RectF gridBounds = page.take(gridH);
        ui::Grid grid(gridBounds.left, gridBounds.top, gridBounds.width(), cols, cardH, gridGap, gridGap);

        for (size_t k = 0; k < visibleIdx.size(); ++k) {
            int cIdx = visibleIdx[k];
            const auto& spec = catalog[cIdx];

            CatalogCardLayout cl;
            cl.catalogIdx = cIdx;
            cl.cardRect = grid.cell(static_cast<int>(k));

            const InstalledModel* inst = findInstalledById(spec.id);
            cl.isInstalled = (inst != nullptr);
            cl.installedBytes = inst ? inst->totalBytes : 0;
            cl.isDownloading = (dlSnap_.active && dlSnap_.modelId == spec.id);
            cl.isInUseVision = (savedBuiltinActive && savedVid == spec.id);
            cl.isInUseTranslate = (savedBuiltinActive && !savedTid.empty() && savedTid == spec.id);

            RectF footRow{ cl.cardRect.left + 18.0f, cl.cardRect.bottom - 16.0f - 30.0f,
                           cl.cardRect.right - 18.0f, cl.cardRect.bottom - 16.0f };
            ui::HStack foot(footRow, 12.0f);
            if (cl.isDownloading) {
                cl.actionBtnRect = foot.takeRight(measureBtnW(StrId::Cancel, 72.0f, 12.0f), 30.0f);
                RectF barArea = foot.takeRemaining();
                cl.progressBarRect = { barArea.left, barArea.bottom - 8.0f, barArea.right, barArea.bottom - 1.0f };
                addTarget(ACT_CATALOG_CANCEL_DL, cl.actionBtnRect, false, cIdx, spec.id);
            } else if (!cl.isInstalled) {
                std::wstring dlBtn = dlSnap_.active
                    ? trW(uiLang_, StrId::Busy)
                    : (trW(uiLang_, StrId::Download) + L" \x00B7 " + utf8ToWide(formatBytesHuman(spec.approxStorageBytes)));
                cl.actionBtnRect = foot.takeRight(measureBtnW(dlBtn, 126.0f, 14.0f), 30.0f);
                addTarget(ACT_CATALOG_DOWNLOAD, cl.actionBtnRect, false, cIdx, spec.id);
            }

            catalogCards_.push_back(cl);
        }
    } else {
        // Hugging Face Market Download
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        rMarketSec_ = card.addSectionHeader();
        rMarketSub_ = card.body().take(18.0f, 4.0f);

        RectF searchRowR = card.body().take(kInputH, ui::kSpaceMD);
        ui::HStack searchRow(searchRowR, 10.0f);
        float lookupW = measureBtnW(marketBusy_ ? StrId::SetBtnLookingUp : StrId::SetBtnLookup, 104.0f, 16.0f);
        addTarget(ACT_MARKET_LOOKUP, searchRow.takeRight(lookupW, kInputH), false);
        rEdMarketQuery_ = searchRow.takeRemaining(kInputH);

        rMarketStatus_ = {};
        if (!marketStatus_.empty()) {
            rMarketStatus_ = card.body().take(18.0f, ui::kSpaceSM);
        }

        rMarketInspectHdr_ = {};
        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            rMarketInspectHdr_ = card.body().take(20.0f, ui::kSpaceMD);
            if (!marketInspect_.mmprojFiles.empty()) {
                rMarketVisionToggle_ = card.body().take(28.0f, ui::kSpaceSM);
                addTarget(ACT_MARKET_TOGGLE_VISION, rMarketVisionToggle_, false);
            }
            rMarketMtToggle_ = card.body().take(28.0f, ui::kSpaceSM);
            addTarget(ACT_MARKET_TOGGLE_MT, rMarketMtToggle_, false);

            int showN = std::min<int>(static_cast<int>(marketInspect_.modelFiles.size()), 8);
            for (int i = 0; i < showN; ++i) {
                RectF rr = card.body().take(36.0f, i == 0 ? ui::kSpaceMD : 6.0f);
                marketQuantRows_.push_back({ i, rr, rr });
                addTarget(ACT_MARKET_SELECT_QUANT, rr, false, i);
            }

            RectF actRowR = card.body().take(ui::kButtonLgH, ui::kSpaceLG);
            ui::HStack actRow(actRowR, 12.0f);
            if (dlSnap_.active) {
                addTarget(ACT_CATALOG_CANCEL_DL, actRow.takeRight(measureBtnW(StrId::Cancel, 84.0f, 14.0f), ui::kButtonLgH), false);
                rMarketDownloadBtn_ = actRow.takeRemaining(ui::kButtonLgH);
            } else {
                rMarketDownloadBtn_ = actRow.takeLeft(228.0f, ui::kButtonLgH);
                addTarget(ACT_MARKET_DOWNLOAD, rMarketDownloadBtn_, false);
            }
        } else if (!marketSearchHits_.empty()) {
            int showN = std::min<int>(static_cast<int>(marketSearchHits_.size()), 8);
            float selW = measureBtnW(StrId::Select, 76.0f, 14.0f);
            for (int i = 0; i < showN; ++i) {
                RectF rr = card.body().take(42.0f, i == 0 ? ui::kSpaceMD : 6.0f);
                RectF inner = ui::insetRect(rr, 12.0f, 0.0f);
                ui::HStack hr(inner, 10.0f);
                RectF br = hr.takeRight(selW, 28.0f, ui::VAlign::Center);
                marketHitRows_.push_back({ i, rr, br });
                addTarget(ACT_MARKET_INSPECT_HIT, rr, false, i, marketSearchHits_[i].repoId);
            }
        }

        rMarketCard_ = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderLibraryTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    // 1) Compact Storage Overview — TRUE baseline alignment between BigMetric & metadata!
    p.drawCard(rStorageCard_);
    p.drawSectionLabel(rStorageSec_, trW(uiLang_, StrId::SetSecLocalModelStorage));

    {
        const float midY = (rStorageMetricRow_.top + rStorageMetricRow_.bottom) * 0.5f;
        const auto& bigM = p.fmt.metrics(ui::text::bigMetric());
        const float sharedBaselineY = midY + bigM.capHeight * 0.5f;

        std::wstring usedLbl = utf8ToWide(formatBytesHuman(totalStorageBytes_));
        float usedW = p.measureTextW(usedLbl, ui::text::bigMetric(), 180.0f);
        p.drawAtBaseline(usedLbl, ui::text::bigMetric(), rStorageMetricRow_.left, sharedBaselineY,
                         180.0f, p.br.primary.Get());

        float metaRight = rStorageMetricRow_.right;
        if (freeDiskBytes_ > 0) {
            std::wstring freePill = trFmtW(uiLang_, StrId::SetLibFreeDiskFmt, utf8ToWide(formatBytesHuman(freeDiskBytes_)));
            float pw = p.measureBadgeW(freePill);
            p.drawPillCenteredY(rStorageMetricRow_.right - pw, midY, freePill,
                                p.br.ctrl.Get(), p.br.border.Get(), p.br.sec.Get());
            metaRight = rStorageMetricRow_.right - pw - 12.0f;
        }

        std::wstring stMeta = trFmtW(uiLang_, StrId::SetLibAcrossModelsFmt, std::to_wstring(installedModels_.size())) +
                              L"  \x00B7  " + utf8ToWide(modelMgr_ ? modelMgr_->modelsDirUtf8() : "models");
        float metaX = rStorageMetricRow_.left + usedW + 14.0f;
        if (metaX + 20.0f < metaRight) {
            p.drawAtBaseline(stMeta, ui::text::caption(), metaX, sharedBaselineY,
                             metaRight - metaX, p.br.muted.Get());
        }
    }

    // 2) Sub-tab segmented bar
    std::wstring instTabLbl = trFmtW(uiLang_, StrId::SetSubTabInstalledFmt, std::to_wstring(installedModels_.size()));
    p.drawSegmented(collectSegments(ACT_LIB_SUBTAB, 3), librarySubTab_,
                    { instTabLbl, trW(uiLang_, StrId::SetSubTabOfficial), trW(uiLang_, StrId::SetSubTabHuggingFace) });

    if (librarySubTab_ == 0) {
        p.drawCard(rInstalledCard_);
        {
            ui::HStack hdr(rInstalledSecRow_, 12.0f);
            std::wstring hint = trW(uiLang_, StrId::SetSelectActiveHint);
            float hintW = std::min(260.0f, p.measureTextW(hint, ui::text::caption(), 260.0f) + 2.0f);
            RectF hintR = hdr.takeRight(hintW);
            p.drawSectionLabel(hdr.takeRemaining(), trW(uiLang_, StrId::SetSecInstalledModels));
            p.drawVCentered(hint, ui::text::caption(), hintR, p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }

        const AiProvider savedProvLib = savedCfg_.ai.effectiveProvider();
        const std::string savedTidLib = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
                                                  : savedCfg_.ai.activeTranslateModelId;
        if (!rInstalledNote_.empty() && savedProvLib != AiProvider::BuiltinLocal) {
            std::wstring note = trW(uiLang_, StrId::SetProvBuiltinTitle) + L" (" +
                                providerDisplayNameLocalized(uiLang_, savedProvLib) + L")";
            p.drawVCentered(note, ui::text::caption(), rInstalledNote_, p.br.warning.Get());
        }

        if (installedModels_.empty()) {
            p.drawCentered(trW(uiLang_, StrId::SetNoModelsInstalled), ui::text::captionWrap(),
                           rInstalledEmpty_, p.br.muted.Get());
        } else {
            for (const auto& rl : installedRows_) {
                const auto& inst = installedModels_[rl.installedIdx];
                bool inUse = rl.isInUseVision || rl.isInUseTranslate;
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                    D2D1::RectF(rl.rowRect.left, rl.rowRect.top, rl.rowRect.right, rl.rowRect.bottom),
                    ui::kRadiusInset, ui::kRadiusInset);
                p.rt->FillRoundedRectangle(rr, inUse ? p.br.accentSoft.Get() : p.br.inset.Get());
                p.rt->DrawRoundedRectangle(rr, inUse ? p.br.accentBd.Get() : p.br.insetBorder.Get(), 1.0f);

                RectF inner = ui::insetRect(rl.rowRect, 14.0f, 10.0f);
                ui::HStack row(inner, 12.0f);
                row.takeRight(rl.deleteBtnRect.width()); // matches rl.deleteBtnRect
                std::wstring szStr = utf8ToWide(formatBytesHuman(inst.totalBytes));
                RectF szR = row.takeRight(std::max(56.0f, p.measureTextW(szStr, ui::text::caption(true), 90.0f) + 4.0f));
                RectF leftCol = row.takeRemaining();

                ui::TwoLineSlot lines = ui::layoutTwoLines(leftCol, 20.0f, 16.0f, 5.0f);
                float line1Mid = (lines.line1.top + lines.line1.bottom) * 0.5f;

                std::wstring nm = utf8ToWide(inst.displayName);
                float titleW = std::min(220.0f, p.measureTextW(nm, ui::text::cardTitle(), 240.0f));
                p.drawVCentered(nm, ui::text::cardTitle(),
                                { lines.line1.left, lines.line1.top, std::min(lines.line1.right, lines.line1.left + titleW + 4.0f), lines.line1.bottom },
                                p.br.primary.Get());

                float bx = lines.line1.left + titleW + 10.0f;
                std::wstring roleTxt = trW(uiLang_, inst.hasVision() ? StrId::SetLibRoleVlm : StrId::SetLibRoleTranslator);
                float roleW = p.measureBadgeW(roleTxt);
                if (bx + roleW <= lines.line1.right) {
                    bx += p.drawPillCenteredY(bx, line1Mid, roleTxt,
                                              inst.hasVision() ? p.br.ctrl.Get() : p.br.lemmaBg.Get(),
                                              inst.hasVision() ? p.br.border.Get() : p.br.lemmaBd.Get(),
                                              inst.hasVision() ? p.br.sec.Get() : p.br.lemmaTxt.Get()) + 6.0f;
                }
                if (rl.isInUseVision) {
                    std::wstring uLbl = trW(uiLang_, savedTidLib.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision);
                    float uw = p.measureBadgeW(uLbl);
                    if (bx + uw <= lines.line1.right) {
                        bx += p.drawPillCenteredY(bx, line1Mid, uLbl,
                                                  p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get()) + 6.0f;
                    }
                }
                if (rl.isInUseTranslate) {
                    std::wstring uLbl = trW(uiLang_, StrId::SetLibInUseTranslator);
                    float uw = p.measureBadgeW(uLbl);
                    if (bx + uw <= lines.line1.right) {
                        p.drawPillCenteredY(bx, line1Mid, uLbl,
                                            p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
                    }
                }

                std::wstring detail = utf8ToWide(inst.modelPath);
                if (!inst.mmprojPath.empty()) {
                    size_t sl = inst.mmprojPath.find_last_of("\\/");
                    std::string mmName = (sl == std::string::npos) ? inst.mmprojPath : inst.mmprojPath.substr(sl + 1);
                    detail += L" + " + utf8ToWide(mmName) + L" (" +
                              utf8ToWide(formatBytesHuman(inst.mmprojBytes)) + L" " + trW(uiLang_, StrId::SetLibVisionTag) + L")";
                }
                p.drawVCentered(detail, ui::text::caption(), lines.line2, p.br.muted.Get());

                p.drawVCentered(szStr, ui::text::caption(true), szR, p.br.primary.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
                p.drawSecondaryBtn(rl.deleteBtnRect, trW(uiLang_, StrId::Delete),
                                   isTargetHovered(ACT_INSTALLED_DELETE, rl.installedIdx, inst.id), true, true, false);
            }
        }
    } else if (librarySubTab_ == 1) {
        ui::TwoLineSlot catHdr = ui::layoutTwoLines(rCatalogHdrRow_, 16.0f, 16.0f, 2.0f);
        p.drawSectionLabel(catHdr.line1, trW(uiLang_, StrId::SetSecOfficialCatalog));
        p.drawVCentered(trW(uiLang_, StrId::SetOfficialCatalogSub), ui::text::caption(), catHdr.line2, p.br.muted.Get());

        p.drawSegmented(collectSegments(ACT_CATALOG_FILTER, 3), catalogFilter_,
                        { trW(uiLang_, StrId::SetFilterAll), trW(uiLang_, StrId::SetFilterVision), trW(uiLang_, StrId::SetFilterTranslators) });

        const auto& catalog = getOfficialModelCatalog();
        const std::string savedTidCat = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
                                                  : savedCfg_.ai.activeTranslateModelId;
        for (const auto& cl : catalogCards_) {
            const auto& spec = catalog[cl.catalogIdx];
            bool inUse = cl.isInUseVision || cl.isInUseTranslate;
            p.drawCard(cl.cardRect, inUse);

            RectF inner = ui::insetRect(cl.cardRect, 18.0f, 16.0f);
            ui::VStack cs(inner, 8.0f);

            // Row 1: Title + Role/Tier pills optically centered on shared row
            RectF rTitle = cs.take(22.0f);
            float titleMid = (rTitle.top + rTitle.bottom) * 0.5f;
            float px = rTitle.right;
            std::wstring roleLbl = trW(uiLang_, (spec.role == ModelRole::TranslatorOnly) ? StrId::SetLibRoleTranslator : StrId::SetLibRoleVlm);
            float roleW = p.measureBadgeW(roleLbl);
            px -= roleW;
            p.drawPillCenteredY(px, titleMid, roleLbl,
                                spec.role == ModelRole::TranslatorOnly ? p.br.lemmaBg.Get() : p.br.ctrl.Get(),
                                spec.role == ModelRole::TranslatorOnly ? p.br.lemmaBd.Get() : p.br.border.Get(),
                                spec.role == ModelRole::TranslatorOnly ? p.br.lemmaTxt.Get() : p.br.sec.Get());

            if (!spec.tierBadge.empty()) {
                std::wstring tb = localizedModelTierBadge(uiLang_, spec.id, spec.tierBadge);
                float bw = p.measureBadgeW(tb);
                px -= (bw + 6.0f);
                bool greenBadge = (spec.role == ModelRole::TranslatorOnly && spec.isFeatured);
                p.drawPillCenteredY(px, titleMid, tb,
                                    greenBadge ? p.br.successSoft.Get() : (spec.isFeatured ? p.br.accentSoft.Get() : p.br.inset.Get()),
                                    greenBadge ? p.br.successBd.Get() : (spec.isFeatured ? p.br.accentBd.Get() : p.br.div.Get()),
                                    greenBadge ? p.br.success.Get() : (spec.isFeatured ? p.br.accentTxt.Get() : p.br.muted.Get()));
            }
            p.drawVCentered(utf8ToWide(spec.displayName), ui::text::cardTitle(),
                            { rTitle.left, rTitle.top, std::max(rTitle.left + 60.0f, px - 8.0f), rTitle.bottom },
                            p.br.primary.Get());

            // Row 2: Specs + Quality/Speed dots
            RectF rSpecs = cs.take(18.0f, 6.0f);
            float specsMid = (rSpecs.top + rSpecs.bottom) * 0.5f;
            std::wstring specsLine = utf8ToWide(formatBytesHuman(spec.approxStorageBytes)) + L" " +
                                     trW(uiLang_, StrId::SetLibDiskUnit) + L" \x00B7 " +
                                     ui::formatVramEst(spec.estVramGb);
            p.drawVCentered(specsLine, ui::text::caption(),
                            { rSpecs.left, rSpecs.top, rSpecs.right - 134.0f, rSpecs.bottom }, p.br.sec.Get());
            float qx = rSpecs.right - 132.0f;
            p.drawVCentered(trW(uiLang_, StrId::SetLibQualShort), ui::text::caption(),
                            { qx, rSpecs.top, qx + 28.0f, rSpecs.bottom }, p.br.muted.Get());
            p.drawMeterDots(qx + 29.0f, specsMid - 2.5f, spec.qualityStars, 5, p.br.accent.Get());
            p.drawVCentered(trW(uiLang_, StrId::SetLibSpdShort), ui::text::caption(),
                            { qx + 68.0f, rSpecs.top, qx + 96.0f, rSpecs.bottom }, p.br.muted.Get());
            p.drawMeterDots(qx + 97.0f, specsMid - 2.5f, spec.speedStars, 5, p.br.success.Get());

            // Row 3: Wrapped description
            RectF rDesc{ inner.left, cs.nextY(8.0f), inner.right, inner.bottom - 36.0f };
            p.drawText(localizedModelSummary(uiLang_, spec.id, spec.summary), ui::text::captionWrap(), rDesc, p.br.muted.Get());

            // Row 4: Footer action / status
            RectF footRow{ inner.left, inner.bottom - 30.0f, inner.right, inner.bottom };
            float footMid = (footRow.top + footRow.bottom) * 0.5f;
            if (cl.isDownloading) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.0f;
                int pctInt = static_cast<int>(std::round(pct * 100.0f));
                std::wstring dlInfo = std::to_wstring(pctInt) + L"% \x00B7 " +
                                      utf8ToWide(formatBytesHuman(dlSnap_.downloadedBytes));
                std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
                if (!spd.empty()) dlInfo += L" \x00B7 " + spd;
                p.drawVCentered(dlInfo, ui::text::caption(),
                                { footRow.left, footRow.top, cl.actionBtnRect.left - 12.0f, footRow.top + 16.0f },
                                p.br.accentTxt.Get());
                p.drawProgressBar(cl.progressBarRect, pct);
                p.drawSecondaryBtn(cl.actionBtnRect, trW(uiLang_, StrId::Cancel),
                                   isTargetHovered(ACT_CATALOG_CANCEL_DL, cl.catalogIdx, spec.id), true, true);
            } else if (cl.isInstalled) {
                p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(footRow.left + 4.0f, footMid), 3.5f, 3.5f), p.br.success.Get());
                std::wstring statusBadge = cl.isInUseVision
                    ? trW(uiLang_, savedTidCat.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision)
                    : trW(uiLang_, cl.isInUseTranslate ? StrId::SetLibInUseMt : StrId::SetDictInstalledBadge);
                float bw = p.measureBadgeW(statusBadge);
                std::wstring instLbl = trFmtW(uiLang_, StrId::SetLibOnDiskFmt, utf8ToWide(formatBytesHuman(cl.installedBytes)));
                p.drawVCentered(instLbl, ui::text::caption(),
                                { footRow.left + 13.0f, footRow.top, footRow.right - bw - 10.0f, footRow.bottom }, p.br.muted.Get());
                p.drawPillCenteredY(footRow.right - bw, footMid, statusBadge,
                                    inUse ? p.br.successSoft.Get() : p.br.inset.Get(),
                                    inUse ? p.br.successBd.Get() : p.br.insetBorder.Get(),
                                    inUse ? p.br.success.Get() : p.br.sec.Get());
            } else {
                p.drawVCentered(utf8ToWide(spec.hardwareHint), ui::text::caption(),
                                { footRow.left, footRow.top, cl.actionBtnRect.left - 10.0f, footRow.bottom }, p.br.muted.Get());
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
        p.drawSectionLabel(rMarketSec_, trW(uiLang_, StrId::SetSecHfMarket));
        p.drawVCentered(trW(uiLang_, StrId::SetHfMarketSub), ui::text::caption(), rMarketSub_, p.br.muted.Get());

        p.drawInputFrame(rEdMarketQuery_, edMarketQuery_, nullptr);
        for (const auto& t : targets_) {
            if (t.kind == ACT_MARKET_LOOKUP) {
                p.drawPrimaryBtn(t.rect, trW(uiLang_, marketBusy_ ? StrId::SetBtnLookingUp : StrId::SetBtnLookup),
                                 !marketBusy_ && isTargetHovered(ACT_MARKET_LOOKUP), !marketBusy_);
            }
        }

        if (!marketStatus_.empty() && !rMarketStatus_.empty()) {
            ID2D1Brush* sb = (marketStatusKind_ == 2) ? p.br.success.Get()
                           : ((marketStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
            p.drawVCentered(marketStatus_, ui::text::caption(), rMarketStatus_, sb);
        }

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            std::wstring rHead = utf8ToWide(marketInspect_.repoId) + L" \x00B7 " +
                                 ui::formatDownloadsCompact(marketInspect_.downloads);
            p.drawVCentered(rHead, ui::text::caption(true), rMarketInspectHdr_, p.br.primary.Get());

            if (!rMarketVisionToggle_.empty()) {
                const auto& mm = marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)];
                std::wstring vLbl = trFmtW(uiLang_, StrId::SetLibIncludeVisionFmt,
                                           utf8ToWide(mm.filename), utf8ToWide(formatBytesHuman(mm.sizeBytes)));
                p.drawToggle(rMarketVisionToggle_, marketIncludeVision_, isTargetHovered(ACT_MARKET_TOGGLE_VISION), vLbl.c_str());
            }
            if (!rMarketMtToggle_.empty()) {
                std::wstring mtLbl = trW(uiLang_, StrId::SetToggleDedicatedMt);
                p.drawToggle(rMarketMtToggle_, marketDedicatedMt_, isTargetHovered(ACT_MARKET_TOGGLE_MT), mtLbl.c_str());
            }

            for (const auto& qr : marketQuantRows_) {
                const auto& opt = marketInspect_.modelFiles[qr.index];
                bool sel = (qr.index == selectedQuantIdx_);
                bool hov = isTargetHovered(ACT_MARKET_SELECT_QUANT, qr.index);
                D2D1_ROUNDED_RECT qrr = D2D1::RoundedRect(
                    D2D1::RectF(qr.rowRect.left, qr.rowRect.top, qr.rowRect.right, qr.rowRect.bottom),
                    ui::kRadiusControl, ui::kRadiusControl);
                p.rt->FillRoundedRectangle(qrr, sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.inset.Get()));
                p.rt->DrawRoundedRectangle(qrr, sel ? p.br.accentBd.Get() : p.br.insetBorder.Get(), 1.0f);

                ui::HStack qRow(ui::insetRect(qr.rowRect, 12.0f, 0.0f), 10.0f);
                RectF qLblR = qRow.takeLeft(116.0f);
                RectF qSzR = qRow.takeRight(76.0f);
                RectF qFileR = qRow.takeRemaining();
                p.drawVCentered(utf8ToWide(opt.quantLabel), ui::text::caption(true), qLblR,
                                sel ? p.br.accentTxt.Get() : p.br.primary.Get());
                p.drawVCentered(utf8ToWide(opt.filename), ui::text::caption(), qFileR, p.br.muted.Get());
                p.drawVCentered(utf8ToWide(formatBytesHuman(opt.sizeBytes)), ui::text::caption(true), qSzR,
                                p.br.sec.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }

            if (dlSnap_.active) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.0f;
                std::wstring dlTxt = utf8ToWide(dlSnap_.stageText) + L" (" + std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%)";
                ui::TwoLineSlot dlLines = ui::layoutTwoLines(rMarketDownloadBtn_, 16.0f, 7.0f, 5.0f);
                p.drawVCentered(dlTxt, ui::text::caption(), dlLines.line1, p.br.accentTxt.Get());
                p.drawProgressBar(dlLines.line2, pct);
                for (const auto& t : targets_) {
                    if (t.kind == ACT_CATALOG_CANCEL_DL) {
                        p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), isTargetHovered(ACT_CATALOG_CANCEL_DL), true, true);
                    }
                }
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
                    D2D1::RectF(hr.rowRect.left, hr.rowRect.top, hr.rowRect.right, hr.rowRect.bottom),
                    ui::kRadiusControl, ui::kRadiusControl);
                p.rt->FillRoundedRectangle(hrr, hov ? p.br.ctrlHover.Get() : p.br.inset.Get());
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
