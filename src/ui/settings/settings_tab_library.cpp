#include "ui/settings_window.h"
#include "ui/settings/settings_presets.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

using namespace settings_ui;

float SettingsWindow::layoutLibraryTab(const LayoutMetrics& m, float y) {
    // Card 1: Compact Storage Overview
    {
        float cTop = y;
        float cy = cTop + kCardPadY + 64.0f;
        rStorageCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rStorageCard_.bottom + 12.0f;
    }

    // Sub-tab segmented bar: Installed (N) | Official Catalog | Hugging Face
    {
        float segH = 32.0f;
        rLibrarySubTabs_ = { m.cardLeft, y, m.cardLeft + m.cardW, y + segH };
        float sw = (m.cardW - 6.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            addTarget(ACT_LIB_SUBTAB, { m.cardLeft + 3.0f + i * sw, y + 3.0f, m.cardLeft + 3.0f + (i + 1) * sw, y + segH - 3.0f }, false, i);
        }
        y += segH + 14.0f;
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
        float cy = cTop + kCardPadY + 26.0f;
        if (!savedBuiltinActive) {
            cy += 22.0f;
        }
        if (installedModels_.empty()) {
            cy += 56.0f;
        } else {
            for (int i = 0; i < static_cast<int>(installedModels_.size()); ++i) {
                const auto& inst = installedModels_[i];
                float rowH = 60.0f;
                InstalledRowLayout rl;
                rl.installedIdx = i;
                rl.rowRect = { m.ix, cy, m.ix + m.innerW, cy + rowH };
                rl.isInUseVision = (savedBuiltinActive && savedVid == inst.id);
                rl.isInUseTranslate = (savedBuiltinActive && !savedTid.empty() && savedTid == inst.id);

                float btnY = cy + (rowH - 28.0f) * 0.5f;
                rl.deleteBtnRect = { m.ix + m.innerW - 76.0f, btnY, m.ix + m.innerW - 8.0f, btnY + 28.0f };
                addTarget(ACT_INSTALLED_DELETE, rl.deleteBtnRect, false, i, inst.id);

                installedRows_.push_back(rl);
                cy += rowH + 8.0f;
            }
            cy -= 2.0f;
        }
        rInstalledCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rInstalledCard_.bottom + 18.0f;
    } else if (librarySubTab_ == 1) {
        // Official Recommended Pareto Catalog (downloads only — read-only Installed / In Use pills)
        float filterW = 294.0f;
        float fx = m.cardLeft + m.cardW - filterW;
        if (fx < m.cardLeft + 210.0f) {
            y += 32.0f;
            fx = m.cardLeft;
        }
        float fEach = (filterW - 6.0f) / 3.0f;
        for (int i = 0; i < 3; ++i) {
            addTarget(ACT_CATALOG_FILTER, { fx + 3.0f + i * fEach, y + 3.0f, fx + 3.0f + (i + 1) * fEach, y + 27.0f }, false, i);
        }
        y += 38.0f;

        const auto& catalog = getOfficialModelCatalog();
        std::vector<int> visibleIdx;
        for (int i = 0; i < static_cast<int>(catalog.size()); ++i) {
            if (catalogFilter_ == 1 && catalog[i].role != ModelRole::VisionAndTranslate) continue;
            if (catalogFilter_ == 2 && catalog[i].role != ModelRole::TranslatorOnly) continue;
            visibleIdx.push_back(i);
        }

        bool twoCols = (m.cardW >= 576.0f);
        float gridGap = 12.0f;
        float colW = twoCols ? std::floor((m.cardW - gridGap) * 0.5f) : m.cardW;
        float cardH = 146.0f;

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

            float footY = cl.cardRect.bottom - 40.0f;
            if (cl.isDownloading) {
                cl.actionBtnRect = { cl.cardRect.right - 14.0f - 72.0f, footY, cl.cardRect.right - 14.0f, footY + 28.0f };
                cl.progressBarRect = { cl.cardRect.left + 14.0f, footY + 14.0f, cl.actionBtnRect.left - 12.0f, footY + 22.0f };
                addTarget(ACT_CATALOG_CANCEL_DL, cl.actionBtnRect, false, cIdx, spec.id);
            } else if (!cl.isInstalled) {
                float bw = 132.0f;
                cl.actionBtnRect = { cl.cardRect.right - 14.0f - bw, footY, cl.cardRect.right - 14.0f, footY + 28.0f };
                addTarget(ACT_CATALOG_DOWNLOAD, cl.actionBtnRect, false, cIdx, spec.id);
            }

            catalogCards_.push_back(cl);
        }

        int totalRows = twoCols ? static_cast<int>((visibleIdx.size() + 1) / 2) : static_cast<int>(visibleIdx.size());
        if (totalRows > 0) {
            y += totalRows * cardH + (totalRows - 1) * gridGap + 18.0f;
        }
    } else {
        // Hugging Face Market Download
        float cTop = y;
        float cy = cTop + kCardPadY + 38.0f;

        float btnW = 114.0f;
        rEdMarketQuery_ = { m.ix, cy, m.ix + m.innerW - btnW - 10.0f, cy + kInputH };
        addTarget(ACT_MARKET_LOOKUP, { m.ix + m.innerW - btnW, cy, m.ix + m.innerW, cy + kInputH }, false);
        cy += kInputH + 10.0f;

        if (!marketStatus_.empty()) cy += 22.0f;

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            cy += 26.0f;
            if (!marketInspect_.mmprojFiles.empty()) {
                rMarketVisionToggle_ = { m.ix, cy, m.ix + m.innerW, cy + 24.0f };
                addTarget(ACT_MARKET_TOGGLE_VISION, rMarketVisionToggle_, false);
                cy += 28.0f;
            }
            rMarketMtToggle_ = { m.ix, cy, m.ix + m.innerW, cy + 24.0f };
            addTarget(ACT_MARKET_TOGGLE_MT, rMarketMtToggle_, false);
            cy += 30.0f;

            int showN = std::min<int>(static_cast<int>(marketInspect_.modelFiles.size()), 8);
            for (int i = 0; i < showN; ++i) {
                RectF rr{ m.ix, cy, m.ix + m.innerW, cy + 32.0f };
                marketQuantRows_.push_back({ i, rr, rr });
                addTarget(ACT_MARKET_SELECT_QUANT, rr, false, i);
                cy += 36.0f;
            }
            cy += 6.0f;

            rMarketDownloadBtn_ = { m.ix, cy, m.ix + 216.0f, cy + 32.0f };
            if (dlSnap_.active) {
                addTarget(ACT_CATALOG_CANCEL_DL, { m.ix + m.innerW - 84.0f, cy, m.ix + m.innerW, cy + 32.0f }, false);
            } else {
                addTarget(ACT_MARKET_DOWNLOAD, rMarketDownloadBtn_, false);
            }
            cy += 34.0f;
        } else if (!marketSearchHits_.empty()) {
            int showN = std::min<int>(static_cast<int>(marketSearchHits_.size()), 8);
            for (int i = 0; i < showN; ++i) {
                RectF rr{ m.ix, cy, m.ix + m.innerW, cy + 36.0f };
                RectF br{ m.ix + m.innerW - 84.0f, cy + 4.0f, m.ix + m.innerW - 6.0f, cy + 32.0f };
                marketHitRows_.push_back({ i, rr, br });
                addTarget(ACT_MARKET_INSPECT_HIT, rr, false, i, marketSearchHits_[i].repoId);
                cy += 40.0f;
            }
        }

        rMarketCard_ = { m.cardLeft, cTop, m.cardLeft + m.cardW, cy + kCardPadY };
        y = rMarketCard_.bottom + 18.0f;
    }

    return y;
}

void SettingsWindow::renderLibraryTab(const ui::UiPainter& p, const LayoutMetrics& m) const {
    // Card 1: Storage Overview
    p.drawCard(rStorageCard_);
    p.drawText(L"LOCAL MODEL STORAGE", p.fmt.section.Get(),
               D2D1::RectF(m.ix, rStorageCard_.top + kCardPadY, m.ix + 240.0f, rStorageCard_.top + kCardPadY + 16.0f),
               p.br.accentTxt.Get());

    float sy = rStorageCard_.top + kCardPadY + 18.0f;
    p.drawText(utf8ToWide(formatBytesHuman(totalStorageBytes_)), p.fmt.bigMetric.Get(),
               D2D1::RectF(m.ix, sy, m.ix + 160.0f, sy + 28.0f), p.br.primary.Get());
    std::wstring stMeta = L"across " + std::to_wstring(installedModels_.size()) +
                          (installedModels_.size() == 1 ? L" installed model" : L" installed models") +
                          L"  \x00B7  " + utf8ToWide(modelMgr_ ? modelMgr_->modelsDirUtf8() : "models");
    p.drawVCentered(stMeta, p.fmt.smallNoWrap.Get(),
                    { m.ix + 106.0f, sy + 4.0f, m.ix + m.innerW, sy + 26.0f }, p.br.muted.Get());

    RectF barR{ m.ix, sy + 33.0f, m.ix + m.innerW, sy + 43.0f };
    p.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barR.left, barR.top, barR.right, barR.bottom), 5.0f, 5.0f),
                               p.br.segTrack.Get());
    if (totalStorageBytes_ > 0 && !installedModels_.empty()) {
        D2D1_COLOR_F segCols[5] = { p.pal.accent, p.pal.success, p.pal.warning, p.pal.lemmaText, p.pal.danger };
        float curX = barR.left;
        for (size_t i = 0; i < installedModels_.size(); ++i) {
            float frac = static_cast<float>(static_cast<double>(installedModels_[i].totalBytes) /
                                            static_cast<double>(totalStorageBytes_));
            float sw = std::max(6.0f, barR.width() * frac);
            float endX = (i + 1 == installedModels_.size()) ? barR.right : std::min(barR.right, curX + sw - 2.0f);
            if (endX > curX) {
                ComPtr<ID2D1SolidColorBrush> sb;
                p.rt->CreateSolidColorBrush(segCols[i % 5], &sb);
                p.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(curX, barR.top, endX, barR.bottom), 4.0f, 4.0f),
                                           sb.Get());
            }
            curX += sw;
        }
    }

    // Sub-tab segmented bar
    std::wstring instTabLbl = L"Installed (" + std::to_wstring(installedModels_.size()) + L")";
    p.drawSegmented(collectSegments(ACT_LIB_SUBTAB, 3), librarySubTab_, { instTabLbl, L"Official Catalog", L"Hugging Face" });

    if (librarySubTab_ == 0) {
        // Installed Models
        p.drawCard(rInstalledCard_);
        p.drawText(L"INSTALLED GGUF MODELS", p.fmt.section.Get(),
                   D2D1::RectF(m.ix, rInstalledCard_.top + kCardPadY, m.ix + 240.0f, rInstalledCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());
        p.drawVCentered(L"Select active models in AI Setup", p.fmt.smallNoWrap.Get(),
                        { m.ix + 200.0f, rInstalledCard_.top + kCardPadY - 1.0f, m.ix + m.innerW, rInstalledCard_.top + kCardPadY + 16.0f },
                        p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);

        const AiProvider savedProvLib = savedCfg_.ai.effectiveProvider();
        const std::string savedTidLib = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
                                                  : savedCfg_.ai.activeTranslateModelId;
        if (savedProvLib != AiProvider::BuiltinLocal) {
            std::wstring note = L"Built-in Local engine is currently inactive (active provider: " +
                                std::wstring(providerDisplayNameW(savedProvLib)) + L").";
            p.drawText(note, p.fmt.smallNoWrap.Get(),
                       D2D1::RectF(m.ix, rInstalledCard_.top + kCardPadY + 20.0f, m.ix + m.innerW, rInstalledCard_.top + kCardPadY + 38.0f),
                       p.br.warning.Get());
        }

        if (installedModels_.empty()) {
            p.drawCentered(L"No local GGUF models installed yet. Switch to Official Catalog or Hugging Face above to download.",
                           p.fmt.smallWrap.Get(),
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

                float lx = rl.rowRect.left + 12.0f;
                float ly = rl.rowRect.top + 8.0f;
                float textRight = rl.deleteBtnRect.left - 86.0f;

                std::wstring nm = utf8ToWide(inst.displayName);
                p.drawText(nm, p.fmt.cardTitle.Get(),
                           D2D1::RectF(lx, ly, std::max(lx + 110.0f, textRight - 140.0f), ly + 21.0f), p.br.primary.Get());

                float titleW = p.measureTextW(nm, p.fmt.cardTitle.Get(), 260.0f);
                float bx = (titleW > 0.0f) ? (lx + std::min(220.0f, titleW) + 10.0f) : lx;
                if (bx + 54.0f < textRight) {
                    bx += p.drawPill(bx, ly + 1.0f, inst.hasVision() ? L"VLM" : L"Translator",
                                     inst.hasVision() ? p.br.ctrl.Get() : p.br.lemmaBg.Get(),
                                     inst.hasVision() ? p.br.border.Get() : p.br.lemmaBd.Get(),
                                     inst.hasVision() ? p.br.sec.Get() : p.br.lemmaTxt.Get()) + 6.0f;
                }
                if (rl.isInUseVision && bx + 92.0f < textRight) {
                    std::wstring uLbl = savedTidLib.empty() ? L"In Use (Active)" : L"In Use (Vision)";
                    bx += p.drawPill(bx, ly + 1.0f, uLbl, p.br.successSoft.Get(), p.br.success.Get(), p.br.success.Get()) + 6.0f;
                }
                if (rl.isInUseTranslate && bx + 104.0f < textRight) {
                    bx += p.drawPill(bx, ly + 1.0f, L"In Use (Translator)", p.br.successSoft.Get(), p.br.success.Get(), p.br.success.Get()) + 6.0f;
                }

                std::string detail = inst.modelPath;
                if (inst.mmprojBytes > 0) {
                    detail += "  (" + formatBytesHuman(inst.modelBytes) + " + " + formatBytesHuman(inst.mmprojBytes) + " vision)";
                }
                p.drawText(utf8ToWide(detail), p.fmt.smallNoWrap.Get(),
                           D2D1::RectF(lx, ly + 26.0f, textRight, rl.rowRect.bottom - 6.0f), p.br.muted.Get());

                p.drawVCentered(utf8ToWide(formatBytesHuman(inst.totalBytes)), p.fmt.badge.Get(),
                                { textRight + 4.0f, rl.rowRect.top, rl.deleteBtnRect.left - 12.0f, rl.rowRect.bottom },
                                p.br.primary.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);

                p.drawSecondaryBtn(rl.deleteBtnRect, L"Delete",
                                   isTargetHovered(ACT_INSTALLED_DELETE, rl.installedIdx, inst.id), true, true, false);
            }
        }
    } else if (librarySubTab_ == 1) {
        // Official Recommended Pareto Catalog
        float secY = rLibrarySubTabs_.bottom + 14.0f;
        p.drawText(L"OFFICIAL RECOMMENDED MODELS", p.fmt.section.Get(),
                   D2D1::RectF(m.cardLeft + 2.0f, secY, m.cardLeft + 260.0f, secY + 16.0f), p.br.accentTxt.Get());
        p.drawText(L"Curated GGUF models for Built-in llama.cpp (select active model in AI Setup)",
                   p.fmt.smallNoWrap.Get(),
                   D2D1::RectF(m.cardLeft + 2.0f, secY + 15.0f, m.cardLeft + m.cardW - 304.0f, secY + 32.0f), p.br.muted.Get());

        p.drawSegmented(collectSegments(ACT_CATALOG_FILTER, 3), catalogFilter_, { L"All Models", L"Vision (VLM)", L"Translators" });

        const auto& catalog = getOfficialModelCatalog();
        const std::string savedTidCat = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_)
                                                  : savedCfg_.ai.activeTranslateModelId;
        for (const auto& cl : catalogCards_) {
            const auto& spec = catalog[cl.catalogIdx];
            bool inUse = cl.isInUseVision || cl.isInUseTranslate;
            p.drawCard(cl.cardRect, inUse || spec.isFeatured);

            float x = cl.cardRect.left + 14.0f;
            float rEdge = cl.cardRect.right - 14.0f;
            float y0 = cl.cardRect.top + 12.0f;

            p.drawText(utf8ToWide(spec.displayName), p.fmt.cardTitle.Get(),
                       D2D1::RectF(x, y0, rEdge - 148.0f, y0 + 22.0f), p.br.primary.Get());

            float px = rEdge;
            std::wstring roleLbl = (spec.role == ModelRole::TranslatorOnly) ? L"Translator" : L"VLM";
            float roleW = (spec.role == ModelRole::TranslatorOnly) ? 70.0f : 42.0f;
            px -= roleW;
            p.drawPill(px, y0 + 1.0f, roleLbl,
                       spec.role == ModelRole::TranslatorOnly ? p.br.lemmaBg.Get() : p.br.ctrl.Get(),
                       spec.role == ModelRole::TranslatorOnly ? p.br.lemmaBd.Get() : p.br.border.Get(),
                       spec.role == ModelRole::TranslatorOnly ? p.br.lemmaTxt.Get() : p.br.sec.Get());

            if (!spec.tierBadge.empty()) {
                std::wstring tb = utf8ToWide(spec.tierBadge);
                float bw = p.measureBadgeW(tb);
                px -= (bw + 6.0f);
                bool greenBadge = (spec.role == ModelRole::TranslatorOnly && spec.isFeatured);
                p.drawPill(px, y0 + 1.0f, tb,
                           greenBadge ? p.br.successSoft.Get() : (spec.isFeatured ? p.br.accentSoft.Get() : p.br.inset.Get()),
                           greenBadge ? p.br.success.Get() : (spec.isFeatured ? p.br.accentBd.Get() : p.br.div.Get()),
                           greenBadge ? p.br.success.Get() : (spec.isFeatured ? p.br.accentTxt.Get() : p.br.muted.Get()));
            }

            float y1 = y0 + 27.0f;
            std::wstring specsLine = utf8ToWide(formatBytesHuman(spec.approxStorageBytes)) + L" disk  \x00B7  " +
                                     ui::formatVramEst(spec.estVramGb);
            p.drawText(specsLine, p.fmt.smallNoWrap.Get(), D2D1::RectF(x, y1, rEdge - 140.0f, y1 + 16.0f), p.br.sec.Get());

            float qx = rEdge - 134.0f;
            p.drawText(L"Qual", p.fmt.smallNoWrap.Get(), D2D1::RectF(qx, y1, qx + 28.0f, y1 + 16.0f), p.br.muted.Get());
            p.drawMeterDots(qx + 29.0f, y1 + 5.0f, spec.qualityStars, 5, p.br.accent.Get());
            p.drawText(L"Spd", p.fmt.smallNoWrap.Get(), D2D1::RectF(qx + 71.0f, y1, qx + 95.0f, y1 + 16.0f), p.br.muted.Get());
            p.drawMeterDots(qx + 96.0f, y1 + 5.0f, spec.speedStars, 5, p.br.success.Get());

            float y2 = y1 + 21.0f;
            p.drawText(utf8ToWide(spec.summary), p.fmt.smallWrap.Get(),
                       D2D1::RectF(x, y2, rEdge, cl.cardRect.bottom - 44.0f), p.br.muted.Get());

            float fy = cl.cardRect.bottom - 40.0f;
            if (cl.isDownloading) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.0f;
                int pctInt = static_cast<int>(std::round(pct * 100.0f));
                std::wstring dlInfo = std::to_wstring(pctInt) + L"%  \x00B7  " +
                                      utf8ToWide(formatBytesHuman(dlSnap_.downloadedBytes));
                std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
                if (!spd.empty()) dlInfo += L"  \x00B7  " + spd;
                p.drawText(dlInfo, p.fmt.smallNoWrap.Get(),
                           D2D1::RectF(x, fy - 2.0f, cl.actionBtnRect.left - 10.0f, fy + 14.0f), p.br.accentTxt.Get());
                p.drawProgressBar(cl.progressBarRect, pct);
                p.drawSecondaryBtn(cl.actionBtnRect, L"Cancel",
                                   isTargetHovered(ACT_CATALOG_CANCEL_DL, cl.catalogIdx, spec.id), true, true);
            } else if (cl.isInstalled) {
                p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 4.5f, fy + 14.0f), 3.5f, 3.5f), p.br.success.Get());
                std::wstring instLbl = L"Installed (" + utf8ToWide(formatBytesHuman(cl.installedBytes)) + L")";
                p.drawVCentered(instLbl, p.fmt.smallNoWrap.Get(),
                                { x + 13.0f, fy, rEdge - 100.0f, fy + 28.0f }, p.br.success.Get());

                std::wstring statusBadge = cl.isInUseVision
                    ? (savedTidCat.empty() ? L"In Use (Active)" : L"In Use (Vision)")
                    : (cl.isInUseTranslate ? L"In Use (MT)" : L"Installed \x2713");
                float bw = p.measureBadgeW(statusBadge);
                p.drawPill(rEdge - bw, fy + 4.0f, statusBadge,
                           inUse ? p.br.successSoft.Get() : p.br.inset.Get(),
                           inUse ? p.br.success.Get() : p.br.insetBorder.Get(),
                           inUse ? p.br.success.Get() : p.br.sec.Get());
            } else {
                p.drawVCentered(utf8ToWide(spec.hardwareHint), p.fmt.smallNoWrap.Get(),
                                { x, fy, cl.actionBtnRect.left - 8.0f, fy + 28.0f }, p.br.muted.Get());
                bool busy = dlSnap_.active;
                bool hov = !busy && isTargetHovered(ACT_CATALOG_DOWNLOAD, cl.catalogIdx, spec.id);
                std::wstring dlBtn = busy
                    ? L"Busy..."
                    : (L"Download \x00B7 " + utf8ToWide(formatBytesHuman(spec.approxStorageBytes)));
                p.drawPrimaryBtn(cl.actionBtnRect, dlBtn, hov, !busy);
            }
        }
    } else {
        // Hugging Face Market Download
        p.drawCard(rMarketCard_);
        p.drawText(L"DOWNLOAD FROM HUGGING FACE MARKET", p.fmt.section.Get(),
                   D2D1::RectF(m.ix, rMarketCard_.top + kCardPadY, m.ix + 340.0f, rMarketCard_.top + kCardPadY + 16.0f),
                   p.br.accentTxt.Get());
        p.drawText(L"Type any repo ID (owner/repo or owner/repo:Q4_K_M), paste a Hugging Face URL, or search by keyword",
                   p.fmt.smallNoWrap.Get(),
                   D2D1::RectF(m.ix, rMarketCard_.top + kCardPadY + 16.0f, m.ix + m.innerW, rMarketCard_.top + kCardPadY + 34.0f),
                   p.br.muted.Get());

        p.drawInputFrame(rEdMarketQuery_, edMarketQuery_, nullptr);
        for (const auto& t : targets_) {
            if (t.kind == ACT_MARKET_LOOKUP) {
                p.drawPrimaryBtn(t.rect, marketBusy_ ? L"Looking up..." : L"Lookup",
                                 !marketBusy_ && isTargetHovered(ACT_MARKET_LOOKUP), !marketBusy_);
            }
        }

        if (!marketStatus_.empty()) {
            ID2D1Brush* sb = (marketStatusKind_ == 2) ? p.br.success.Get()
                           : ((marketStatusKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
            p.drawText(marketStatus_, p.fmt.smallNoWrap.Get(),
                       D2D1::RectF(m.ix, rEdMarketQuery_.bottom + 8.0f, m.ix + m.innerW, rEdMarketQuery_.bottom + 26.0f), sb);
        }

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            float ry = rEdMarketQuery_.bottom + (marketStatus_.empty() ? 10.0f : 32.0f);
            std::wstring rHead = utf8ToWide(marketInspect_.repoId) + L"  \x00B7  " +
                                 ui::formatDownloadsCompact(marketInspect_.downloads);
            p.drawText(rHead, p.fmt.badge.Get(), D2D1::RectF(m.ix, ry, m.ix + m.innerW, ry + 20.0f), p.br.primary.Get());

            if (!rMarketVisionToggle_.empty()) {
                const auto& mm = marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)];
                std::wstring vLbl = L"Include Vision projector (" + utf8ToWide(mm.filename) + L" \x00B7 " +
                                    utf8ToWide(formatBytesHuman(mm.sizeBytes)) + L")";
                p.drawToggle(rMarketVisionToggle_, marketIncludeVision_, isTargetHovered(ACT_MARKET_TOGGLE_VISION), vLbl.c_str());
            }
            if (!rMarketMtToggle_.empty()) {
                p.drawToggle(rMarketMtToggle_, marketDedicatedMt_, isTargetHovered(ACT_MARKET_TOGGLE_MT),
                             L"Use Dedicated Translator prompt mode (recommended for Hy-MT / TranslateGemma)");
            }

            for (const auto& qr : marketQuantRows_) {
                const auto& opt = marketInspect_.modelFiles[qr.index];
                bool sel = (qr.index == selectedQuantIdx_);
                bool hov = isTargetHovered(ACT_MARKET_SELECT_QUANT, qr.index);
                D2D1_ROUNDED_RECT qrr = D2D1::RoundedRect(
                    D2D1::RectF(qr.rowRect.left, qr.rowRect.top, qr.rowRect.right, qr.rowRect.bottom), 7.0f, 7.0f);
                p.rt->FillRoundedRectangle(qrr, sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrl.Get() : p.br.inset.Get()));
                p.rt->DrawRoundedRectangle(qrr, sel ? p.br.accentBd.Get() : p.br.insetBorder.Get(), 1.0f);

                p.drawVCentered(utf8ToWide(opt.quantLabel), p.fmt.badge.Get(),
                                { qr.rowRect.left + 12.0f, qr.rowRect.top, qr.rowRect.left + 130.0f, qr.rowRect.bottom },
                                sel ? p.br.accentTxt.Get() : p.br.primary.Get());
                p.drawVCentered(utf8ToWide(opt.filename), p.fmt.smallNoWrap.Get(),
                                { qr.rowRect.left + 132.0f, qr.rowRect.top, qr.rowRect.right - 92.0f, qr.rowRect.bottom },
                                p.br.muted.Get());
                p.drawVCentered(utf8ToWide(formatBytesHuman(opt.sizeBytes)), p.fmt.badge.Get(),
                                { qr.rowRect.right - 90.0f, qr.rowRect.top, qr.rowRect.right - 12.0f, qr.rowRect.bottom },
                                p.br.sec.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
            }

            if (dlSnap_.active) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.0f;
                std::wstring dlTxt = utf8ToWide(dlSnap_.stageText) + L" (" + std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%)";
                p.drawText(dlTxt, p.fmt.smallNoWrap.Get(),
                           D2D1::RectF(m.ix, rMarketDownloadBtn_.top, m.ix + m.innerW - 96.0f, rMarketDownloadBtn_.top + 16.0f),
                           p.br.accentTxt.Get());
                p.drawProgressBar({ m.ix, rMarketDownloadBtn_.top + 20.0f, m.ix + m.innerW - 96.0f, rMarketDownloadBtn_.top + 28.0f }, pct);
                p.drawSecondaryBtn({ m.ix + m.innerW - 84.0f, rMarketDownloadBtn_.top, m.ix + m.innerW, rMarketDownloadBtn_.bottom },
                                   L"Cancel", isTargetHovered(ACT_CATALOG_CANCEL_DL), true, true);
            } else if (!rMarketDownloadBtn_.empty()) {
                int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
                uint64_t tot = marketInspect_.modelFiles[qi].sizeBytes;
                if (marketIncludeVision_ && !marketInspect_.mmprojFiles.empty()) {
                    tot += marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)].sizeBytes;
                }
                std::wstring btnTxt = L"Download Selected (" + utf8ToWide(formatBytesHuman(tot)) + L")";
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

                p.drawVCentered(utf8ToWide(h.repoId), p.fmt.body.Get(),
                                { hr.rowRect.left + 12.0f, hr.rowRect.top, hr.btnRect.left - 88.0f, hr.rowRect.bottom }, p.br.primary.Get());
                p.drawVCentered(ui::formatDownloadsCompact(h.downloads), p.fmt.smallNoWrap.Get(),
                                { hr.btnRect.left - 84.0f, hr.rowRect.top, hr.btnRect.left - 10.0f, hr.rowRect.bottom },
                                p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
                p.drawSecondaryBtn(hr.btnRect, L"Select", hov, true, false, true);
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
