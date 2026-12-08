#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutLibraryTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // Card 1: Storage Overview
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceSM);
        libLay_.storageSec = card.addSectionHeader();
        libLay_.storageMetricRow = card.body().take(30.0f);
        libLay_.storageCard = card.finish();
    }

    // Sub-tab segmented bar
    {
        libLay_.subTabs = page.take(ui::kButtonLgH);
        auto seg = ui::layoutSegmented(libLay_.subTabs, 3);
        for (int i = 0; i < 3; ++i) addTarget(ACT_LIB_SUBTAB, seg.items[i], false, i);
    }

    const bool savedBuiltin = (savedCfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal);
    const std::string savedVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_) : savedCfg_.ai.activeVisionModelId;
    const std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;

    if (librarySubTab_ == 0) {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        libLay_.installedSecRow = card.addSectionHeader(18.0f);
        if (!savedBuiltin) libLay_.installedNote = card.body().take(18.0f, ui::kSpaceSM);
        if (installedModels_.empty()) {
            libLay_.installedEmpty = card.body().take(64.0f);
        } else {
            float delW = measureBtnW(StrId::Delete, 68.0f, 14.0f);
            for (int i = 0; i < static_cast<int>(installedModels_.size()); ++i) {
                const auto& inst = installedModels_[i];
                RectF rowR = card.body().take(66.0f, i == 0 ? ui::kSpaceMD : 10.0f);
                ui::HStack rowH(ui::insetRect(rowR, 14.0f, 0.0f), 12.0f);
                RectF delBtn = rowH.takeRight(delW, 30.0f, ui::VAlign::Center);
                addTarget(ACT_INSTALLED_DELETE, delBtn, false, i, inst.id);
                libLay_.installedRows.push_back({
                    i, rowR, delBtn,
                    savedBuiltin && savedVid == inst.id,
                    savedBuiltin && !savedTid.empty() && savedTid == inst.id
                });
            }
        }
        libLay_.installedCard = card.finish();
    } else if (librarySubTab_ == 1) {
        RectF hdrSlot = page.take(36.0f, ui::kSpaceLG);
        const float filterW = 300.0f;
        RectF segR;
        if (hdrSlot.width() >= 530.0f) {
            ui::HStack hdr(hdrSlot, ui::kSpaceMD);
            segR = hdr.takeRight(filterW, ui::kControlH, ui::VAlign::Center);
            libLay_.catalogHdrRow = hdr.takeRemaining();
        } else {
            libLay_.catalogHdrRow = hdrSlot;
            RectF r = page.take(ui::kControlH, ui::kSpaceSM);
            segR = { r.left, r.top, r.left + std::min(filterW, r.width()), r.bottom };
        }
        auto seg = ui::layoutSegmented(segR, 3);
        for (int i = 0; i < 3; ++i) addTarget(ACT_CATALOG_FILTER, seg.items[i], false, i);

        const auto& catalog = getOfficialModelCatalog();
        std::vector<int> visibleIdx;
        for (int i = 0; i < static_cast<int>(catalog.size()); ++i) {
            if (catalogFilter_ == 1 && catalog[i].role != ModelRole::VisionAndTranslate) continue;
            if (catalogFilter_ == 2 && catalog[i].role != ModelRole::TranslatorOnly) continue;
            visibleIdx.push_back(i);
        }

        int cols = (m.cardW >= 576.0f) ? 2 : 1;
        const float gridGap = ui::kSpaceLG, cardH = 166.0f;
        float gridH = ui::Grid(page.x(), page.nextY(), page.width(), cols, cardH, gridGap, gridGap)
                          .totalHeight(static_cast<int>(visibleIdx.size()));
        RectF gridBounds = page.take(gridH);
        ui::Grid grid(gridBounds.left, gridBounds.top, gridBounds.width(), cols, cardH, gridGap, gridGap);

        for (size_t k = 0; k < visibleIdx.size(); ++k) {
            int cIdx = visibleIdx[k];
            const auto& spec = catalog[cIdx];
            const InstalledModel* inst = findInstalledById(spec.id);
            CatalogCardLayout cl{
                cIdx, grid.cell(static_cast<int>(k)), {}, {},
                inst != nullptr, dlSnap_.active && dlSnap_.modelId == spec.id,
                savedBuiltin && savedVid == spec.id,
                savedBuiltin && !savedTid.empty() && savedTid == spec.id,
                inst ? inst->totalBytes : 0
            };

            ui::HStack foot({ cl.cardRect.left + 18.0f, cl.cardRect.bottom - 46.0f,
                              cl.cardRect.right - 18.0f, cl.cardRect.bottom - 16.0f }, 12.0f);
            if (cl.isDownloading) {
                cl.actionBtnRect = foot.takeRight(measureBtnW(StrId::Cancel, 72.0f, 12.0f), 30.0f);
                RectF bar = foot.takeRemaining();
                cl.progressBarRect = { bar.left, bar.bottom - 8.0f, bar.right, bar.bottom - 1.0f };
                addTarget(ACT_CATALOG_CANCEL_DL, cl.actionBtnRect, false, cIdx, spec.id);
            } else if (!cl.isInstalled) {
                std::wstring dlBtn = dlSnap_.active
                    ? trW(uiLang_, StrId::Busy)
                    : (trW(uiLang_, StrId::Download) + L" \x00B7 " + utf8ToWide(formatBytesHuman(spec.approxStorageBytes)));
                cl.actionBtnRect = foot.takeRight(measureBtnW(dlBtn, 126.0f, 14.0f), 30.0f);
                addTarget(ACT_CATALOG_DOWNLOAD, cl.actionBtnRect, false, cIdx, spec.id);
            }
            libLay_.catalogCards.push_back(cl);
        }
    } else {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        libLay_.marketSec = card.addSectionHeader();
        libLay_.marketSub = card.body().take(18.0f, 4.0f);

        ui::HStack searchRow(card.body().take(kInputH, ui::kSpaceMD), 10.0f);
        float lookupW = measureBtnW(marketBusy_ ? StrId::SetBtnLookingUp : StrId::SetBtnLookup, 104.0f, 16.0f);
        addTarget(ACT_MARKET_LOOKUP, searchRow.takeRight(lookupW, kInputH), false);
        libLay_.edMarketQuery = searchRow.takeRemaining(kInputH);

        if (!marketStatus_.empty()) libLay_.marketStatus = card.body().take(18.0f, ui::kSpaceSM);

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            libLay_.marketInspectHdr = card.body().take(20.0f, ui::kSpaceMD);
            if (!marketInspect_.mmprojFiles.empty()) {
                libLay_.marketVisionToggle = card.body().take(28.0f, ui::kSpaceSM);
                addTarget(ACT_MARKET_TOGGLE_VISION, libLay_.marketVisionToggle, false);
            }
            libLay_.marketMtToggle = card.body().take(28.0f, ui::kSpaceSM);
            addTarget(ACT_MARKET_TOGGLE_MT, libLay_.marketMtToggle, false);

            int showN = std::min<int>(static_cast<int>(marketInspect_.modelFiles.size()), 8);
            for (int i = 0; i < showN; ++i) {
                RectF rr = card.body().take(36.0f, i == 0 ? ui::kSpaceMD : 6.0f);
                libLay_.marketQuantRows.push_back({ i, rr, rr });
                addTarget(ACT_MARKET_SELECT_QUANT, rr, false, i);
            }

            ui::HStack actRow(card.body().take(ui::kButtonLgH, ui::kSpaceLG), 12.0f);
            if (dlSnap_.active) {
                addTarget(ACT_CATALOG_CANCEL_DL, actRow.takeRight(measureBtnW(StrId::Cancel, 84.0f, 14.0f), ui::kButtonLgH), false);
                libLay_.marketDownloadBtn = actRow.takeRemaining(ui::kButtonLgH);
            } else {
                libLay_.marketDownloadBtn = actRow.takeLeft(228.0f, ui::kButtonLgH);
                addTarget(ACT_MARKET_DOWNLOAD, libLay_.marketDownloadBtn, false);
            }
        } else if (!marketSearchHits_.empty()) {
            int showN = std::min<int>(static_cast<int>(marketSearchHits_.size()), 8);
            float selW = measureBtnW(StrId::Select, 76.0f, 14.0f);
            for (int i = 0; i < showN; ++i) {
                RectF rr = card.body().take(42.0f, i == 0 ? ui::kSpaceMD : 6.0f);
                ui::HStack hr(ui::insetRect(rr, 12.0f, 0.0f), 10.0f);
                libLay_.marketHitRows.push_back({ i, rr, hr.takeRight(selW, 28.0f, ui::VAlign::Center) });
                addTarget(ACT_MARKET_INSPECT_HIT, rr, false, i, marketSearchHits_[i].repoId);
            }
        }
        libLay_.marketCard = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderLibraryTab(const ui::UiPainter& p, const LayoutMetrics&) const {
    // 1) Storage Overview
    p.drawCard(libLay_.storageCard);
    p.drawSectionLabel(libLay_.storageSec, trW(uiLang_, StrId::SetSecLocalModelStorage));
    {
        const RectF& row = libLay_.storageMetricRow;
        const float midY = (row.top + row.bottom) * 0.5f;
        const float baselineY = midY + p.fmt.metrics(ui::text::bigMetric()).capHeight * 0.5f;

        std::wstring usedLbl = utf8ToWide(formatBytesHuman(totalStorageBytes_));
        float usedW = p.measureTextW(usedLbl, ui::text::bigMetric(), 180.0f);
        p.drawAtBaseline(usedLbl, ui::text::bigMetric(), row.left, baselineY, 180.0f, p.br.primary.Get());

        float metaRight = row.right;
        if (freeDiskBytes_ > 0) {
            std::wstring freePill = trFmtW(uiLang_, StrId::SetLibFreeDiskFmt, utf8ToWide(formatBytesHuman(freeDiskBytes_)));
            float pw = p.measureBadgeW(freePill);
            p.drawPillCenteredY(row.right - pw, midY, freePill, p.br.ctrl.Get(), p.br.border.Get(), p.br.sec.Get());
            metaRight = row.right - pw - 12.0f;
        }
        std::wstring stMeta = trFmtW(uiLang_, StrId::SetLibAcrossModelsFmt, std::to_wstring(installedModels_.size())) +
                              L"  \x00B7  " + utf8ToWide(modelMgr_ ? modelMgr_->modelsDirUtf8() : "models");
        float metaX = row.left + usedW + 14.0f;
        if (metaX + 20.0f < metaRight) {
            p.drawAtBaseline(stMeta, ui::text::caption(), metaX, baselineY, metaRight - metaX, p.br.muted.Get());
        }
    }

    // 2) Sub-tab segmented bar
    p.drawSegmented(collectSegments(ACT_LIB_SUBTAB, 3), librarySubTab_, {
        trFmtW(uiLang_, StrId::SetSubTabInstalledFmt, std::to_wstring(installedModels_.size())),
        trW(uiLang_, StrId::SetSubTabOfficial),
        trW(uiLang_, StrId::SetSubTabHuggingFace)
    });

    const std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;

    if (librarySubTab_ == 0) {
        p.drawCard(libLay_.installedCard);
        {
            ui::HStack hdr(libLay_.installedSecRow, 12.0f);
            std::wstring hint = trW(uiLang_, StrId::SetSelectActiveHint);
            RectF hintR = hdr.takeRight(std::min(260.0f, p.measureTextW(hint, ui::text::caption(), 260.0f) + 2.0f));
            p.drawSectionLabel(hdr.takeRemaining(), trW(uiLang_, StrId::SetSecInstalledModels));
            p.drawVCentered(hint, ui::text::caption(), hintR, p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        const AiProvider savedProv = savedCfg_.ai.effectiveProvider();
        if (!libLay_.installedNote.empty() && savedProv != AiProvider::BuiltinLocal) {
            std::wstring note = trW(uiLang_, StrId::SetProvBuiltinTitle) + L" (" +
                                providerDisplayNameLocalized(uiLang_, savedProv) + L")";
            p.drawVCentered(note, ui::text::caption(), libLay_.installedNote, p.br.warning.Get());
        }
        if (installedModels_.empty()) {
            p.drawCentered(trW(uiLang_, StrId::SetNoModelsInstalled), ui::text::captionWrap(), libLay_.installedEmpty, p.br.muted.Get());
        } else {
            for (const auto& rl : libLay_.installedRows) {
                const auto& inst = installedModels_[rl.installedIdx];
                bool inUse = rl.isInUseVision || rl.isInUseTranslate;
                p.drawBox(rl.rowRect, ui::kRadiusInset,
                          inUse ? p.br.accentSoft.Get() : p.br.inset.Get(),
                          inUse ? p.br.accentBd.Get() : p.br.insetBorder.Get());

                ui::HStack row(ui::insetRect(rl.rowRect, 14.0f, 10.0f), 12.0f);
                row.takeRight(rl.deleteBtnRect.width());
                std::wstring szStr = utf8ToWide(formatBytesHuman(inst.totalBytes));
                RectF szR = row.takeRight(std::max(56.0f, p.measureTextW(szStr, ui::text::caption(true), 90.0f) + 4.0f));
                ui::TwoLineSlot lines = ui::layoutTwoLines(row.takeRemaining(), 20.0f, 16.0f, 5.0f);
                float line1Mid = (lines.line1.top + lines.line1.bottom) * 0.5f;

                std::wstring nm = utf8ToWide(inst.displayName);
                float titleW = std::min(220.0f, p.measureTextW(nm, ui::text::cardTitle(), 240.0f));
                p.drawVCentered(nm, ui::text::cardTitle(),
                                { lines.line1.left, lines.line1.top, std::min(lines.line1.right, lines.line1.left + titleW + 4.0f), lines.line1.bottom },
                                p.br.primary.Get());

                float bx = lines.line1.left + titleW + 10.0f;
                auto tryPill = [&](const std::wstring& txt, ID2D1Brush* bg, ID2D1Brush* bd, ID2D1Brush* fg) {
                    if (bx + p.measureBadgeW(txt) <= lines.line1.right) {
                        bx += p.drawPillCenteredY(bx, line1Mid, txt, bg, bd, fg) + 6.0f;
                    }
                };
                tryPill(trW(uiLang_, inst.hasVision() ? StrId::SetLibRoleVlm : StrId::SetLibRoleTranslator),
                        inst.hasVision() ? p.br.ctrl.Get() : p.br.lemmaBg.Get(),
                        inst.hasVision() ? p.br.border.Get() : p.br.lemmaBd.Get(),
                        inst.hasVision() ? p.br.sec.Get() : p.br.lemmaTxt.Get());
                if (rl.isInUseVision) {
                    tryPill(trW(uiLang_, savedTid.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision),
                            p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
                }
                if (rl.isInUseTranslate) {
                    tryPill(trW(uiLang_, StrId::SetLibInUseTranslator),
                            p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
                }

                std::wstring detail = utf8ToWide(inst.modelPath);
                if (!inst.mmprojPath.empty()) {
                    size_t sl = inst.mmprojPath.find_last_of("\\/");
                    detail += L" + " + utf8ToWide((sl == std::string::npos) ? inst.mmprojPath : inst.mmprojPath.substr(sl + 1)) +
                              L" (" + utf8ToWide(formatBytesHuman(inst.mmprojBytes)) + L" " + trW(uiLang_, StrId::SetLibVisionTag) + L")";
                }
                p.drawVCentered(detail, ui::text::caption(), lines.line2, p.br.muted.Get());
                p.drawVCentered(szStr, ui::text::caption(true), szR, p.br.primary.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
                p.drawSecondaryBtn(rl.deleteBtnRect, trW(uiLang_, StrId::Delete),
                                   isTargetHovered(ACT_INSTALLED_DELETE, rl.installedIdx, inst.id), true, true, false);
            }
        }
    } else if (librarySubTab_ == 1) {
        ui::TwoLineSlot catHdr = ui::layoutTwoLines(libLay_.catalogHdrRow, 16.0f, 16.0f, 2.0f);
        p.drawSectionLabel(catHdr.line1, trW(uiLang_, StrId::SetSecOfficialCatalog));
        p.drawVCentered(trW(uiLang_, StrId::SetOfficialCatalogSub), ui::text::caption(), catHdr.line2, p.br.muted.Get());
        p.drawSegmented(collectSegments(ACT_CATALOG_FILTER, 3), catalogFilter_,
                        { trW(uiLang_, StrId::SetFilterAll), trW(uiLang_, StrId::SetFilterVision), trW(uiLang_, StrId::SetFilterTranslators) });

        const auto& catalog = getOfficialModelCatalog();
        for (const auto& cl : libLay_.catalogCards) {
            const auto& spec = catalog[cl.catalogIdx];
            bool inUse = cl.isInUseVision || cl.isInUseTranslate;
            p.drawCard(cl.cardRect, inUse);

            RectF inner = ui::insetRect(cl.cardRect, 18.0f, 16.0f);
            ui::VStack cs(inner, 8.0f);

            // Row 1: Title + Role/Tier pills
            RectF rTitle = cs.take(22.0f);
            float titleMid = (rTitle.top + rTitle.bottom) * 0.5f;
            std::wstring roleLbl = trW(uiLang_, spec.role == ModelRole::TranslatorOnly ? StrId::SetLibRoleTranslator : StrId::SetLibRoleVlm);
            float px = rTitle.right - p.measureBadgeW(roleLbl);
            p.drawPillCenteredY(px, titleMid, roleLbl,
                                spec.role == ModelRole::TranslatorOnly ? p.br.lemmaBg.Get() : p.br.ctrl.Get(),
                                spec.role == ModelRole::TranslatorOnly ? p.br.lemmaBd.Get() : p.br.border.Get(),
                                spec.role == ModelRole::TranslatorOnly ? p.br.lemmaTxt.Get() : p.br.sec.Get());
            if (!spec.tierBadge.empty()) {
                std::wstring tb = localizedModelTierBadge(uiLang_, spec.id, spec.tierBadge);
                px -= (p.measureBadgeW(tb) + 6.0f);
                bool green = (spec.role == ModelRole::TranslatorOnly && spec.isFeatured);
                p.drawPillCenteredY(px, titleMid, tb,
                                    green ? p.br.successSoft.Get() : (spec.isFeatured ? p.br.accentSoft.Get() : p.br.inset.Get()),
                                    green ? p.br.successBd.Get() : (spec.isFeatured ? p.br.accentBd.Get() : p.br.div.Get()),
                                    green ? p.br.success.Get() : (spec.isFeatured ? p.br.accentTxt.Get() : p.br.muted.Get()));
            }
            p.drawVCentered(utf8ToWide(spec.displayName), ui::text::cardTitle(),
                            { rTitle.left, rTitle.top, std::max(rTitle.left + 60.0f, px - 8.0f), rTitle.bottom }, p.br.primary.Get());

            // Row 2: Specs + Quality/Speed dots
            RectF rSpecs = cs.take(18.0f, 6.0f);
            float specsMid = (rSpecs.top + rSpecs.bottom) * 0.5f;
            std::wstring specsLine = utf8ToWide(formatBytesHuman(spec.approxStorageBytes)) + L" " +
                                     trW(uiLang_, StrId::SetLibDiskUnit) + L" \x00B7 " + ui::formatVramEst(spec.estVramGb);
            p.drawVCentered(specsLine, ui::text::caption(), { rSpecs.left, rSpecs.top, rSpecs.right - 134.0f, rSpecs.bottom }, p.br.sec.Get());
            float qx = rSpecs.right - 132.0f;
            p.drawVCentered(trW(uiLang_, StrId::SetLibQualShort), ui::text::caption(), { qx, rSpecs.top, qx + 28.0f, rSpecs.bottom }, p.br.muted.Get());
            p.drawMeterDots(qx + 29.0f, specsMid - 2.5f, spec.qualityStars, 5, p.br.accent.Get());
            p.drawVCentered(trW(uiLang_, StrId::SetLibSpdShort), ui::text::caption(), { qx + 68.0f, rSpecs.top, qx + 96.0f, rSpecs.bottom }, p.br.muted.Get());
            p.drawMeterDots(qx + 97.0f, specsMid - 2.5f, spec.speedStars, 5, p.br.success.Get());

            // Row 3: Wrapped description
            p.drawText(localizedModelSummary(uiLang_, spec.id, spec.summary), ui::text::captionWrap(),
                       RectF{ inner.left, cs.nextY(8.0f), inner.right, inner.bottom - 36.0f }, p.br.muted.Get());

            // Row 4: Footer action / status
            RectF footRow{ inner.left, inner.bottom - 30.0f, inner.right, inner.bottom };
            float footMid = (footRow.top + footRow.bottom) * 0.5f;
            if (cl.isDownloading) {
                float pct = calcProgressFrac(dlSnap_.downloadedBytes, dlSnap_.totalBytes);
                std::wstring dlInfo = std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"% \x00B7 " +
                                      utf8ToWide(formatBytesHuman(dlSnap_.downloadedBytes));
                std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
                if (!spd.empty()) dlInfo += L" \x00B7 " + spd;
                p.drawVCentered(dlInfo, ui::text::caption(), { footRow.left, footRow.top, cl.actionBtnRect.left - 12.0f, footRow.top + 16.0f }, p.br.accentTxt.Get());
                p.drawProgressBar(cl.progressBarRect, pct);
                p.drawSecondaryBtn(cl.actionBtnRect, trW(uiLang_, StrId::Cancel),
                                   isTargetHovered(ACT_CATALOG_CANCEL_DL, cl.catalogIdx, spec.id), true, true);
            } else if (cl.isInstalled) {
                p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(footRow.left + 4.0f, footMid), 3.5f, 3.5f), p.br.success.Get());
                std::wstring statusBadge = cl.isInUseVision
                    ? trW(uiLang_, savedTid.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision)
                    : trW(uiLang_, cl.isInUseTranslate ? StrId::SetLibInUseMt : StrId::SetDictInstalledBadge);
                float bw = p.measureBadgeW(statusBadge);
                p.drawVCentered(trFmtW(uiLang_, StrId::SetLibOnDiskFmt, utf8ToWide(formatBytesHuman(cl.installedBytes))),
                                ui::text::caption(), { footRow.left + 13.0f, footRow.top, footRow.right - bw - 10.0f, footRow.bottom }, p.br.muted.Get());
                p.drawPillCenteredY(footRow.right - bw, footMid, statusBadge,
                                    inUse ? p.br.successSoft.Get() : p.br.inset.Get(),
                                    inUse ? p.br.successBd.Get() : p.br.insetBorder.Get(),
                                    inUse ? p.br.success.Get() : p.br.sec.Get());
            } else {
                p.drawVCentered(utf8ToWide(spec.hardwareHint), ui::text::caption(),
                                { footRow.left, footRow.top, cl.actionBtnRect.left - 10.0f, footRow.bottom }, p.br.muted.Get());
                bool busy = dlSnap_.active;
                std::wstring dlBtn = busy ? trW(uiLang_, StrId::Busy)
                                          : (trW(uiLang_, StrId::Download) + L" \x00B7 " + utf8ToWide(formatBytesHuman(spec.approxStorageBytes)));
                p.drawPrimaryBtn(cl.actionBtnRect, dlBtn, !busy && isTargetHovered(ACT_CATALOG_DOWNLOAD, cl.catalogIdx, spec.id), !busy);
            }
        }
    } else {
        // Hugging Face Market Download
        p.drawCard(libLay_.marketCard);
        p.drawSectionLabel(libLay_.marketSec, trW(uiLang_, StrId::SetSecHfMarket));
        p.drawVCentered(trW(uiLang_, StrId::SetHfMarketSub), ui::text::caption(), libLay_.marketSub, p.br.muted.Get());
        p.drawInputFrame(libLay_.edMarketQuery, edMarketQuery_, nullptr);

        for (const auto& t : targets_) {
            if (t.kind == ACT_MARKET_LOOKUP) {
                p.drawPrimaryBtn(t.rect, trW(uiLang_, marketBusy_ ? StrId::SetBtnLookingUp : StrId::SetBtnLookup),
                                 !marketBusy_ && isTargetHovered(ACT_MARKET_LOOKUP), !marketBusy_);
            }
        }
        if (!marketStatus_.empty() && !libLay_.marketStatus.empty()) {
            p.drawVCentered(marketStatus_, ui::text::caption(), libLay_.marketStatus, noticeBrush(p, marketStatusKind_));
        }

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            std::wstring rHead = utf8ToWide(marketInspect_.repoId) + L" \x00B7 " + ui::formatDownloadsCompact(marketInspect_.downloads);
            p.drawVCentered(rHead, ui::text::caption(true), libLay_.marketInspectHdr, p.br.primary.Get());
            if (!libLay_.marketVisionToggle.empty()) {
                const auto& mm = marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)];
                p.drawToggle(libLay_.marketVisionToggle, marketIncludeVision_, isTargetHovered(ACT_MARKET_TOGGLE_VISION),
                             trFmtW(uiLang_, StrId::SetLibIncludeVisionFmt, utf8ToWide(mm.filename), utf8ToWide(formatBytesHuman(mm.sizeBytes))));
            }
            if (!libLay_.marketMtToggle.empty()) {
                p.drawToggle(libLay_.marketMtToggle, marketDedicatedMt_, isTargetHovered(ACT_MARKET_TOGGLE_MT),
                             trW(uiLang_, StrId::SetToggleDedicatedMt));
            }
            for (const auto& qr : libLay_.marketQuantRows) {
                const auto& opt = marketInspect_.modelFiles[qr.index];
                bool sel = (qr.index == selectedQuantIdx_), hov = isTargetHovered(ACT_MARKET_SELECT_QUANT, qr.index);
                p.drawBox(qr.rowRect, ui::kRadiusControl,
                          sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.inset.Get()),
                          sel ? p.br.accentBd.Get() : p.br.insetBorder.Get());
                ui::HStack qRow(ui::insetRect(qr.rowRect, 12.0f, 0.0f), 10.0f);
                RectF qLblR = qRow.takeLeft(116.0f), qSzR = qRow.takeRight(76.0f), qFileR = qRow.takeRemaining();
                p.drawVCentered(utf8ToWide(opt.quantLabel), ui::text::caption(true), qLblR, sel ? p.br.accentTxt.Get() : p.br.primary.Get());
                p.drawVCentered(utf8ToWide(opt.filename), ui::text::caption(), qFileR, p.br.muted.Get());
                p.drawVCentered(utf8ToWide(formatBytesHuman(opt.sizeBytes)), ui::text::caption(true), qSzR, p.br.sec.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
            if (dlSnap_.active) {
                float pct = calcProgressFrac(dlSnap_.downloadedBytes, dlSnap_.totalBytes);
                std::wstring dlTxt = utf8ToWide(dlSnap_.stageText) + L" (" + std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%)";
                ui::TwoLineSlot dlLines = ui::layoutTwoLines(libLay_.marketDownloadBtn, 16.0f, 7.0f, 5.0f);
                p.drawVCentered(dlTxt, ui::text::caption(), dlLines.line1, p.br.accentTxt.Get());
                p.drawProgressBar(dlLines.line2, pct);
                for (const auto& t : targets_) {
                    if (t.kind == ACT_CATALOG_CANCEL_DL) p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), isTargetHovered(ACT_CATALOG_CANCEL_DL), true, true);
                }
            } else if (!libLay_.marketDownloadBtn.empty()) {
                int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
                uint64_t tot = marketInspect_.modelFiles[qi].sizeBytes;
                if (marketIncludeVision_ && !marketInspect_.mmprojFiles.empty()) {
                    tot += marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)].sizeBytes;
                }
                p.drawPrimaryBtn(libLay_.marketDownloadBtn,
                                 trFmtW(uiLang_, StrId::SetBtnDownloadSelectedFmt, utf8ToWide(formatBytesHuman(tot))),
                                 isTargetHovered(ACT_MARKET_DOWNLOAD));
            }
        } else if (!marketSearchHits_.empty()) {
            for (const auto& hr : libLay_.marketHitRows) {
                const auto& h = marketSearchHits_[hr.index];
                bool hov = isTargetHovered(ACT_MARKET_INSPECT_HIT, hr.index, h.repoId);
                p.drawBox(hr.rowRect, ui::kRadiusControl, hov ? p.br.ctrlHover.Get() : p.br.inset.Get(), p.br.insetBorder.Get());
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
                relayoutAndRepaint();
            }
            return true;

        case ACT_CATALOG_FILTER:
            if (ct.index >= 0 && ct.index <= 2) {
                catalogFilter_ = ct.index;
                relayoutAndRepaint();
            }
            return true;

        case ACT_CATALOG_DOWNLOAD: {
            const auto& cat = getOfficialModelCatalog();
            if (ct.index >= 0 && ct.index < static_cast<int>(cat.size())) startOfficialDownload(cat[ct.index]);
            return true;
        }

        case ACT_CATALOG_CANCEL_DL:
            if (modelMgr_) modelMgr_->cancelDownload();
            dlSnap_ = modelMgr_ ? modelMgr_->downloadState() : DownloadStateSnapshot{};
            computeLayout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;

        case ACT_INSTALLED_DELETE:
            if (const InstalledModel* inst = findInstalledById(ct.strArg)) openConfirmDeleteDialog(*inst);
            return true;

        case ACT_MARKET_LOOKUP: startMarketLookup(); return true;
        case ACT_MARKET_INSPECT_HIT:
            if (!ct.strArg.empty()) startMarketInspect(ct.strArg, "");
            return true;
        case ACT_MARKET_SELECT_QUANT:
            if (ct.index >= 0 && ct.index < static_cast<int>(marketInspect_.modelFiles.size())) {
                selectedQuantIdx_ = ct.index;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return true;
        case ACT_MARKET_TOGGLE_VISION: marketIncludeVision_ = !marketIncludeVision_; InvalidateRect(hwnd_, nullptr, FALSE); return true;
        case ACT_MARKET_TOGGLE_MT:     marketDedicatedMt_ = !marketDedicatedMt_;     InvalidateRect(hwnd_, nullptr, FALSE); return true;
        case ACT_MARKET_DOWNLOAD:      startMarketDownload(); return true;
        default: return false;
    }
}

} // namespace hoverdict
