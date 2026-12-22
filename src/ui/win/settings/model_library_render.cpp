#include "ui/win/settings/model_library_dialog.h"
#include "ui/settings_presets.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

void ModelLibraryDialog::onComputeLayout() {
    if (!beginLayout()) return;
    installedRows_.clear();
    catalogCards_.clear();
    marketHitRows_.clear();
    marketQuantRows_.clear();
    rInstalledCard_ = rInstalledSecRow_ = rInstalledNote_ = rInstalledEmpty_ = {};
    rCatalogHdrRow_ = rCatalogFilterSeg_ = {};
    rMarketCard_ = rMarketSec_ = rMarketSub_ = rEdMarketQuery_ = rMarketStatus_ = {};
    rMarketInspectHdr_ = rMarketDownloadBtn_ = rMarketLookupBtn_ = rMarketCancelDlBtn_ = {};

    const float padX = 22.0f;
    ui::VStack top(padX, 14.0f, clientW_ - padX * 2.0f, 12.0f);

    // Row 1: Storage summary + [+ Add Local...] + [Open Folder]
    {
        ui::HStack row(top.take(ui::kControlH), 8.0f);
        addTarget(MLACT_ADD_LOCAL,
                  row.takeRight(measureBtnW(trW(uiLang_, StrId::SetBtnAddLocal), 104.0f, 14.0f), ui::kControlH, ui::VAlign::Center));
        addTarget(MLACT_OPEN_FOLDER,
                  row.takeRight(measureBtnW(trW(uiLang_, StrId::SetBtnOpenFolder), 94.0f, 14.0f), ui::kControlH, ui::VAlign::Center));
        rHeaderStorage_ = row.takeRemaining();
    }

    // Row 2: Sub-tabs (Installed / Official / Hugging Face) + Download Source toggle
    {
        ui::HStack nav(top.take(ui::kButtonLgH), 12.0f);
        float halfMirrorW = std::max(
            measureBtnW(L"Hugging Face", 96.0f, 12.0f),
            measureBtnW(trW(uiLang_, StrId::SetLibSourceMirror), 120.0f, 12.0f));
        float mirrorSegW = std::min(halfMirrorW * 2.0f + 10.0f, clientW_ * 0.48f);
        auto mSeg = ui::layoutSegmented(nav.takeRight(mirrorSegW, ui::kControlH, ui::VAlign::Center), 2);
        addTarget(MLACT_MIRROR_SEG, mSeg.items[0], 0);
        addTarget(MLACT_MIRROR_SEG, mSeg.items[1], 1);

        auto sSeg = ui::layoutSegmented(nav.takeRemaining(ui::kButtonLgH), 3);
        for (int i = 0; i < 3; ++i) addTarget(MLACT_SUBTAB, sSeg.items[i], i);
    }

    const float footTop = clientH_ - kModalDlgFooterH;
    rBodyView_ = { padX, top.bottom() + 12.0f, clientW_ - padX, footTop - 10.0f };
    const float viewH = std::max(80.0f, rBodyView_.height());
    auto addBodyTarget = [&](int kind, const RectF& r, int idx = -1) {
        addClippedTarget(kind, r, rBodyView_, idx);
    };

    // Compute scrollable content in two-pass clamp so scrollY_ stays within [0, maxScrollY_].
    const auto computeBody = [&](float scY, bool emitTargets) -> float {
        if (emitTargets) {
            installedRows_.clear();
            catalogCards_.clear();
            marketHitRows_.clear();
            marketQuantRows_.clear();
        }
        const float sbReserve = (maxScrollY_ > 1.0f) ? 10.0f : 0.0f;
        const float contentW = std::max(300.0f, rBodyView_.width() - sbReserve);
        ui::VStack page(rBodyView_.left, rBodyView_.top + 4.0f - scY, contentW, settings_ui::kCardGap);

        const AiProvider savedProv = savedCfg_.ai.effectiveProvider();
        const bool savedBuiltin = (savedProv == AiProvider::BuiltinLocal);
        const bool savedUsesLocalSpeech = savedBuiltin ||
            (savedProv == AiProvider::ExternalLocal &&
             toLowerAscii(trimAscii(savedCfg_.ai.externalAsrMode)) != "external");
        const bool savedUsesLocalTts = savedBuiltin ||
            (savedProv == AiProvider::ExternalLocal &&
             toLowerAscii(trimAscii(savedCfg_.ai.externalTtsMode)) == "builtin");
        const std::string savedVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_) : savedCfg_.ai.activeVisionModelId;
        const std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;
        const std::string savedTtsId = savedCfg_.ai.activeTtsModelId;
        std::string savedSpeechId = savedCfg_.ai.activeSpeechModelId;
        if (savedSpeechId.empty() && savedUsesLocalSpeech) {
            const InstalledModel* bestSm = nullptr;
            for (const auto& inst : installedModels_) {
                if (inst.role == ModelRole::SpeechRecognition && (!bestSm || inst.totalBytes > bestSm->totalBytes)) bestSm = &inst;
            }
            if (bestSm) savedSpeechId = bestSm->id;
        }

        if (subTab_ == 0) {
            ui::CardBuilder card(page, 18.0f, 16.0f, ui::kSpaceMD);
            rInstalledSecRow_ = card.addSectionHeader(18.0f);
            rInstalledNote_ = (savedBuiltin || savedUsesLocalSpeech || savedUsesLocalTts) ? RectF{} : card.body().take(18.0f, ui::kSpaceSM);
            if (installedModels_.empty()) {
                rInstalledEmpty_ = card.body().take(68.0f);
            } else {
                rInstalledEmpty_ = {};
                float delW = measureBtnW(trW(uiLang_, StrId::Delete), 68.0f, 14.0f);
                for (int i = 0; i < static_cast<int>(installedModels_.size()); ++i) {
                    const auto& inst = installedModels_[i];
                    RectF rowR = card.body().take(64.0f, i == 0 ? ui::kSpaceMD : 10.0f);
                    ui::HStack rowH(ui::insetRect(rowR, 14.0f, 0.0f), 12.0f);
                    RectF delBtn = rowH.takeRight(delW, 30.0f, ui::VAlign::Center);
                    if (emitTargets) {
                        addBodyTarget(MLACT_INSTALLED_DELETE, delBtn, i);
                        installedRows_.push_back({
                            i, rowR, delBtn,
                            savedBuiltin && savedVid == inst.id,
                            savedBuiltin && !savedTid.empty() && savedTid == inst.id,
                            savedUsesLocalSpeech && !savedSpeechId.empty() && savedSpeechId == inst.id,
                            savedUsesLocalTts && !savedTtsId.empty() && savedTtsId == inst.id
                        });
                    }
                }
            }
            rInstalledCard_ = card.finish();
        } else if (subTab_ == 1) {
            rCatalogHdrRow_ = page.take(36.0f, ui::kSpaceMD);
            RectF filterRow = page.take(ui::kControlH, ui::kSpaceSM);
            RectF segR = filterRow;
            rCatalogFilterSeg_ = segR;
            if (emitTargets) {
                auto seg = ui::layoutSegmented(segR, 5);
                for (int i = 0; i < 5; ++i) addBodyTarget(MLACT_CATALOG_FILTER, seg.items[i], i);
            }

            const auto& catalog = getOfficialModelCatalog();
            std::vector<int> visibleIdx;
            for (int i = 0; i < static_cast<int>(catalog.size()); ++i) {
                if (catalogFilter_ == 1 && catalog[i].role != ModelRole::VisionAndTranslate) continue;
                if (catalogFilter_ == 2 && catalog[i].role != ModelRole::TranslatorOnly) continue;
                if (catalogFilter_ == 3 && catalog[i].role != ModelRole::SpeechRecognition) continue;
                if (catalogFilter_ == 4 && catalog[i].role != ModelRole::TextToSpeech) continue;
                visibleIdx.push_back(i);
            }

            const int cols = (contentW >= 570.0f) ? 2 : 1;
            const float gridGap = ui::kSpaceMD, cardH = 162.0f;
            float gridH = ui::Grid(page.x(), page.nextY(), page.width(), cols, cardH, gridGap, gridGap)
                              .totalHeight(static_cast<int>(visibleIdx.size()));
            RectF gridBounds = page.take(gridH);
            ui::Grid grid(gridBounds.left, gridBounds.top, gridBounds.width(), cols, cardH, gridGap, gridGap);

            if (emitTargets) {
                for (size_t k = 0; k < visibleIdx.size(); ++k) {
                    int cIdx = visibleIdx[k];
                    const auto& spec = catalog[cIdx];
                    const InstalledModel* inst = findInstalledById(spec.id);
                    CatalogCardLayout cl{
                        cIdx, grid.cell(static_cast<int>(k)), {}, {},
                        inst != nullptr, dlSnap_.active && dlSnap_.modelId == spec.id,
                        savedBuiltin && savedVid == spec.id,
                        savedBuiltin && !savedTid.empty() && savedTid == spec.id,
                        savedUsesLocalSpeech && !savedSpeechId.empty() && savedSpeechId == spec.id,
                        savedUsesLocalTts && !savedTtsId.empty() && savedTtsId == spec.id,
                        inst ? inst->totalBytes : 0
                    };

                    ui::HStack foot({ cl.cardRect.left + 16.0f, cl.cardRect.bottom - 44.0f,
                                      cl.cardRect.right - 16.0f, cl.cardRect.bottom - 14.0f }, 10.0f);
                    if (cl.isDownloading) {
                        cl.actionBtnRect = foot.takeRight(measureBtnW(trW(uiLang_, StrId::Cancel), 72.0f, 12.0f), 30.0f);
                        RectF bar = foot.takeRemaining();
                        cl.progressBarRect = { bar.left, bar.bottom - 8.0f, bar.right, bar.bottom - 1.0f };
                        addBodyTarget(MLACT_CATALOG_CANCEL_DL, cl.actionBtnRect, cIdx);
                    } else if (!cl.isInstalled) {
                        std::wstring dlBtn = dlSnap_.active
                            ? trW(uiLang_, StrId::Busy)
                            : (trW(uiLang_, StrId::Download) + L" \x00B7 " + utf8ToWide(formatBytesHuman(spec.approxStorageBytes)));
                        cl.actionBtnRect = foot.takeRight(measureBtnW(dlBtn, 122.0f, 14.0f), 30.0f);
                        addBodyTarget(MLACT_CATALOG_DOWNLOAD, cl.actionBtnRect, cIdx);
                    }
                    catalogCards_.push_back(cl);
                }
            }
        } else {
            ui::CardBuilder card(page, 18.0f, 16.0f, ui::kSpaceMD);
            rMarketSec_ = card.addSectionHeader();
            rMarketSub_ = card.body().take(18.0f, 4.0f);

            ui::HStack searchRow(card.body().take(settings_ui::kInputH, ui::kSpaceMD), 10.0f);
            float lookupW = measureBtnW(trW(uiLang_, marketBusy_ ? StrId::SetBtnLookingUp : StrId::SetBtnLookup), 100.0f, 16.0f);
            rMarketLookupBtn_ = searchRow.takeRight(lookupW, settings_ui::kInputH);
            rEdMarketQuery_ = searchRow.takeRemaining(settings_ui::kInputH);
            if (emitTargets) addBodyTarget(MLACT_MARKET_LOOKUP, rMarketLookupBtn_);

            rMarketStatus_ = marketStatus_.empty() ? RectF{} : card.body().take(18.0f, ui::kSpaceSM);

            if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
                rMarketInspectHdr_ = card.body().take(20.0f, ui::kSpaceMD);
                int showN = std::min<int>(static_cast<int>(marketInspect_.modelFiles.size()), 8);
                for (int i = 0; i < showN; ++i) {
                    RectF rr = card.body().take(36.0f, i == 0 ? ui::kSpaceSM : 6.0f);
                    if (emitTargets) {
                        marketQuantRows_.push_back({ i, rr, rr });
                        addBodyTarget(MLACT_MARKET_SELECT_QUANT, rr, i);
                    }
                }
                ui::HStack actRow(card.body().take(ui::kButtonLgH, ui::kSpaceLG), 12.0f);
                if (dlSnap_.active) {
                    rMarketCancelDlBtn_ = actRow.takeRight(measureBtnW(trW(uiLang_, StrId::Cancel), 84.0f, 14.0f), ui::kButtonLgH);
                    rMarketDownloadBtn_ = actRow.takeRemaining(ui::kButtonLgH);
                    if (emitTargets) addBodyTarget(MLACT_CATALOG_CANCEL_DL, rMarketCancelDlBtn_);
                } else {
                    rMarketDownloadBtn_ = actRow.takeLeft(228.0f, ui::kButtonLgH);
                    if (emitTargets) addBodyTarget(MLACT_MARKET_DOWNLOAD, rMarketDownloadBtn_);
                }
            } else if (!marketSearchHits_.empty()) {
                int showN = std::min<int>(static_cast<int>(marketSearchHits_.size()), 8);
                float selW = measureBtnW(trW(uiLang_, StrId::Select), 76.0f, 14.0f);
                for (int i = 0; i < showN; ++i) {
                    RectF rr = card.body().take(42.0f, i == 0 ? ui::kSpaceMD : 6.0f);
                    ui::HStack hr(ui::insetRect(rr, 12.0f, 0.0f), 10.0f);
                    RectF selBtn = hr.takeRight(selW, 28.0f, ui::VAlign::Center);
                    if (emitTargets) {
                        marketHitRows_.push_back({ i, rr, selBtn });
                        addBodyTarget(MLACT_MARKET_INSPECT_HIT, rr, i);
                    }
                }
            }
            rMarketCard_ = card.finish();
        }
        return (page.bottom() + scY) - rBodyView_.top + 8.0f;
    };

    bodyContentH_ = std::max(0.0f, computeBody(0.0f, false));
    maxScrollY_ = std::max(0.0f, bodyContentH_ - viewH);
    scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_));
    computeBody(scrollY_, true);

    // Footer
    ui::HStack foot({ padX, footTop, clientW_ - padX, clientH_ }, 12.0f);
    addTarget(MLACT_DONE, foot.takeRight(measureBtnW(trW(uiLang_, StrId::Done), 92.0f, 18.0f), ui::kButtonLgH, ui::VAlign::Center));
    rFooterNotice_ = foot.takeRemaining();
}

void ModelLibraryDialog::onPositionEdits() {
    ensureEditFont();
    bool vis = (subTab_ == 2) && !rEdMarketQuery_.empty();
    editHost_.place(edMarketQuery_, rEdMarketQuery_, dpiScale_, vis, true, 10.0f,
                    0.0f, rBodyView_.top + 2.0f, rBodyView_.bottom - 2.0f, nullptr);
}

void ModelLibraryDialog::onRender(const ui::UiPainter& p) {
    // 1) Top storage summary + header action buttons
    {
        std::wstring usedLbl = utf8ToWide(formatBytesHuman(totalStorageBytes_)) + L" \x00B7 " +
                               trFmtW(uiLang_, StrId::SetLibAcrossModelsFmt, std::to_wstring(installedModels_.size()));
        if (freeDiskBytes_ > 0) {
            usedLbl += L" \x00B7 " + trFmtW(uiLang_, StrId::SetLibFreeDiskFmt, utf8ToWide(formatBytesHuman(freeDiskBytes_)));
        }
        p.drawVCentered(usedLbl, ui::text::caption(true), rHeaderStorage_, p.br.sec.Get());

        for (const auto& t : targets_) {
            if (t.kind == MLACT_ADD_LOCAL) {
                p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::SetBtnAddLocal), isTargetHovered(MLACT_ADD_LOCAL));
            } else if (t.kind == MLACT_OPEN_FOLDER) {
                p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetBtnOpenFolder), isTargetHovered(MLACT_OPEN_FOLDER));
            }
        }
    }

    // 2) Sub-tabs + Download source segmented control
    p.drawSegmented(collectSegments(MLACT_SUBTAB, 3), subTab_, {
        trFmtW(uiLang_, StrId::SetSubTabInstalledFmt, std::to_wstring(installedModels_.size())),
        trW(uiLang_, StrId::SetSubTabOfficial),
        trW(uiLang_, StrId::SetSubTabHuggingFace)
    });
    p.drawSegmented(collectSegments(MLACT_MIRROR_SEG, 2), mirrorIdx_, {
        L"Hugging Face",
        trW(uiLang_, StrId::SetLibSourceMirror)
    });

    p.rt->DrawLine(D2D1::Point2F(0.0f, rBodyView_.top - 4.0f),
                   D2D1::Point2F(clientW_, rBodyView_.top - 4.0f), p.br.div.Get(), 1.0f);

    // 3) Scrollable body (clipped to rBodyView_)
    p.rt->PushAxisAlignedClip(D2D1::RectF(rBodyView_.left - 2.0f, rBodyView_.top, rBodyView_.right + 2.0f, rBodyView_.bottom),
                              D2D1_ANTIALIAS_MODE_ALIASED);

    const std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;

    if (subTab_ == 0) {
        p.drawCard(rInstalledCard_);
        {
            ui::HStack hdr(rInstalledSecRow_, 12.0f);
            std::wstring hint = trW(uiLang_, StrId::SetSelectActiveHint);
            RectF hintR = hdr.takeRight(std::min(260.0f, p.measureTextW(hint, ui::text::caption(), 260.0f) + 2.0f));
            p.drawSectionLabel(hdr.takeRemaining(), trW(uiLang_, StrId::SetSecInstalledModels));
            p.drawVCentered(hint, ui::text::caption(), hintR, p.br.muted.Get(), DWRITE_TEXT_ALIGNMENT_TRAILING);
        }
        const AiProvider savedProv = savedCfg_.ai.effectiveProvider();
        if (!rInstalledNote_.empty() && savedProv != AiProvider::BuiltinLocal) {
            std::wstring note = trFmtW(uiLang_, StrId::SetLibInactiveProviderNoteFmt,
                                       settings_ui::providerDisplayNameLocalized(uiLang_, savedProv));
            p.drawVCentered(note, ui::text::caption(), rInstalledNote_, p.br.warning.Get());
        }
        if (installedModels_.empty()) {
            p.drawCentered(trW(uiLang_, StrId::SetNoModelsInstalled), ui::text::captionWrap(), rInstalledEmpty_, p.br.muted.Get());
        } else {
            for (const auto& rl : installedRows_) {
                if (rl.rowRect.bottom < rBodyView_.top || rl.rowRect.top > rBodyView_.bottom) continue;
                const auto& inst = installedModels_[rl.installedIdx];
                bool inUse = rl.isInUseVision || rl.isInUseTranslate || rl.isInUseSpeech || rl.isInUseTts;
                p.drawBox(rl.rowRect, ui::kRadiusInset,
                          inUse ? p.br.accentSoft.Get() : p.br.inset.Get(),
                          inUse ? p.br.accentBd.Get() : p.br.insetBorder.Get());

                ui::HStack row(ui::insetRect(rl.rowRect, 14.0f, 10.0f), 12.0f);
                row.takeRight(rl.deleteBtnRect.width());
                std::wstring szStr = utf8ToWide(formatBytesHuman(inst.totalBytes));
                RectF szR = row.takeRight(std::max(56.0f, p.measureTextW(szStr, ui::text::caption(true), 90.0f) + 4.0f));
                ui::TwoLineSlot lines = ui::layoutTwoLines(row.takeRemaining(), 20.0f, 16.0f, 4.0f);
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
                const StrId instRoleId = (inst.role == ModelRole::TextToSpeech)
                    ? StrId::SetRoleTts
                    : ((inst.role == ModelRole::SpeechRecognition)
                        ? StrId::SetRoleSpeech
                        : (inst.hasVision() ? StrId::SetLibRoleVlm : StrId::SetLibRoleTranslator));
                const bool warmRolePill = (inst.role == ModelRole::TranslatorOnly);
                tryPill(trW(uiLang_, instRoleId),
                        warmRolePill ? p.br.lemmaBg.Get() : p.br.ctrl.Get(),
                        warmRolePill ? p.br.lemmaBd.Get() : p.br.border.Get(),
                        warmRolePill ? p.br.lemmaTxt.Get() : p.br.sec.Get());
                if (rl.isInUseVision) {
                    tryPill(trW(uiLang_, savedTid.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision),
                            p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
                }
                if (rl.isInUseTranslate) {
                    tryPill(trW(uiLang_, StrId::SetLibInUseTranslator),
                            p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
                }
                if (rl.isInUseSpeech) {
                    tryPill(trW(uiLang_, StrId::SetLibInUseSpeech),
                            p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
                }
                if (rl.isInUseTts) {
                    tryPill(trW(uiLang_, StrId::SetLibInUseTts),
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
                                   isTargetHovered(MLACT_INSTALLED_DELETE, rl.installedIdx), true, true, false);
            }
        }
    } else if (subTab_ == 1) {
        ui::TwoLineSlot catHdr = ui::layoutTwoLines(rCatalogHdrRow_, 16.0f, 16.0f, 2.0f);
        p.drawSectionLabel(catHdr.line1, trW(uiLang_, StrId::SetSecOfficialCatalog));
        p.drawVCentered(trW(uiLang_, StrId::SetOfficialCatalogSub), ui::text::caption(), catHdr.line2, p.br.muted.Get());
        if (!rCatalogFilterSeg_.empty()) {
            auto seg = ui::layoutSegmented(rCatalogFilterSeg_, 5);
            std::vector<ui::SegmentItem> filterSegs(5);
            for (int i = 0; i < 5; ++i) {
                filterSegs[static_cast<size_t>(i)] = { seg.items[i], isTargetHovered(MLACT_CATALOG_FILTER, i) };
            }
            p.drawSegmented(filterSegs, catalogFilter_,
                            { trW(uiLang_, StrId::SetFilterAll), trW(uiLang_, StrId::SetFilterVision),
                              trW(uiLang_, StrId::SetFilterTranslators), trW(uiLang_, StrId::SetRoleSpeech),
                              trW(uiLang_, StrId::SetRoleTts) });
        }

        const auto& catalog = getOfficialModelCatalog();
        for (const auto& cl : catalogCards_) {
            if (cl.cardRect.bottom < rBodyView_.top || cl.cardRect.top > rBodyView_.bottom) continue;
            const auto& spec = catalog[cl.catalogIdx];
            bool inUse = cl.isInUseVision || cl.isInUseTranslate || cl.isInUseSpeech || cl.isInUseTts;
            p.drawCard(cl.cardRect, inUse);

            RectF inner = ui::insetRect(cl.cardRect, 16.0f, 14.0f);
            ui::VStack cs(inner, 8.0f);

            RectF rTitle = cs.take(22.0f);
            float titleMid = (rTitle.top + rTitle.bottom) * 0.5f;
            const StrId specRoleId = (spec.role == ModelRole::TextToSpeech)
                ? StrId::SetRoleTts
                : ((spec.role == ModelRole::SpeechRecognition)
                    ? StrId::SetRoleSpeech
                    : (spec.role == ModelRole::TranslatorOnly ? StrId::SetLibRoleTranslator : StrId::SetLibRoleVlm));
            std::wstring roleLbl = trW(uiLang_, specRoleId);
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

            p.drawText(localizedModelSummary(uiLang_, spec.id, spec.summary), ui::text::captionWrap(),
                       RectF{ inner.left, cs.nextY(8.0f), inner.right, inner.bottom - 34.0f }, p.br.muted.Get());

            RectF footRow{ inner.left, inner.bottom - 30.0f, inner.right, inner.bottom };
            float footMid = (footRow.top + footRow.bottom) * 0.5f;
            if (cl.isDownloading) {
                float pct = settings_ui::calcProgressFrac(dlSnap_.downloadedBytes, dlSnap_.totalBytes);
                std::wstring dlInfo = std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"% \x00B7 " +
                                      utf8ToWide(formatBytesHuman(dlSnap_.downloadedBytes));
                std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
                if (!spd.empty()) dlInfo += L" \x00B7 " + spd;
                p.drawVCentered(dlInfo, ui::text::caption(), { footRow.left, footRow.top, cl.actionBtnRect.left - 10.0f, footRow.top + 16.0f }, p.br.accentTxt.Get());
                p.drawProgressBar(cl.progressBarRect, pct);
                p.drawSecondaryBtn(cl.actionBtnRect, trW(uiLang_, StrId::Cancel),
                                   isTargetHovered(MLACT_CATALOG_CANCEL_DL, cl.catalogIdx), true, true);
            } else if (cl.isInstalled) {
                p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(footRow.left + 4.0f, footMid), 3.5f, 3.5f), p.br.success.Get());
                std::wstring statusBadge = cl.isInUseVision
                    ? trW(uiLang_, savedTid.empty() ? StrId::SetLibInUseActive : StrId::SetLibInUseVision)
                    : (cl.isInUseTranslate
                        ? trW(uiLang_, StrId::SetLibInUseMt)
                        : (cl.isInUseSpeech
                            ? trW(uiLang_, StrId::SetLibInUseSpeech)
                            : trW(uiLang_, cl.isInUseTts ? StrId::SetLibInUseTts : StrId::SetDictInstalledBadge)));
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
                p.drawPrimaryBtn(cl.actionBtnRect, dlBtn, !busy && isTargetHovered(MLACT_CATALOG_DOWNLOAD, cl.catalogIdx), !busy);
            }
        }
    } else {
        p.drawCard(rMarketCard_);
        p.drawSectionLabel(rMarketSec_, trW(uiLang_, StrId::SetSecHfMarket));
        p.drawVCentered(trW(uiLang_, StrId::SetHfMarketSub), ui::text::caption(), rMarketSub_, p.br.muted.Get());
        p.drawInputFrame(rEdMarketQuery_, edMarketQuery_);
        p.drawPrimaryBtn(rMarketLookupBtn_, trW(uiLang_, marketBusy_ ? StrId::SetBtnLookingUp : StrId::SetBtnLookup),
                         !marketBusy_ && isTargetHovered(MLACT_MARKET_LOOKUP), !marketBusy_);

        if (!marketStatus_.empty() && !rMarketStatus_.empty()) {
            p.drawVCentered(marketStatus_, ui::text::caption(), rMarketStatus_, settings_ui::noticeBrush(p, marketStatusKind_));
        }

        if (marketInspect_.ok && !marketInspect_.modelFiles.empty()) {
            std::wstring rHead = utf8ToWide(marketInspect_.repoId) + L" \x00B7 " + ui::formatDownloadsCompact(marketInspect_.downloads);
            p.drawVCentered(rHead, ui::text::caption(true), rMarketInspectHdr_, p.br.primary.Get());
            for (const auto& qr : marketQuantRows_) {
                if (qr.rowRect.bottom < rBodyView_.top || qr.rowRect.top > rBodyView_.bottom) continue;
                const auto& opt = marketInspect_.modelFiles[qr.index];
                bool sel = (qr.index == selectedQuantIdx_);
                bool hov = isTargetHovered(MLACT_MARKET_SELECT_QUANT, qr.index);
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
                float pct = settings_ui::calcProgressFrac(dlSnap_.downloadedBytes, dlSnap_.totalBytes);
                std::wstring dlTxt = utf8ToWide(dlSnap_.stageText) + L" (" + std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%)";
                ui::TwoLineSlot dlLines = ui::layoutTwoLines(rMarketDownloadBtn_, 16.0f, 7.0f, 5.0f);
                p.drawVCentered(dlTxt, ui::text::caption(), dlLines.line1, p.br.accentTxt.Get());
                p.drawProgressBar(dlLines.line2, pct);
                p.drawSecondaryBtn(rMarketCancelDlBtn_, trW(uiLang_, StrId::Cancel), isTargetHovered(MLACT_CATALOG_CANCEL_DL), true, true);
            } else if (!rMarketDownloadBtn_.empty()) {
                int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
                uint64_t tot = marketInspect_.modelFiles[qi].sizeBytes;
                if (!marketInspect_.mmprojFiles.empty()) {
                    tot += marketInspect_.mmprojFiles[std::max(0, marketInspect_.defaultMmprojIdx)].sizeBytes;
                }
                p.drawPrimaryBtn(rMarketDownloadBtn_,
                                 trFmtW(uiLang_, StrId::SetBtnDownloadSelectedFmt, utf8ToWide(formatBytesHuman(tot))),
                                 isTargetHovered(MLACT_MARKET_DOWNLOAD));
            }
        } else if (!marketSearchHits_.empty()) {
            for (const auto& hr : marketHitRows_) {
                if (hr.rowRect.bottom < rBodyView_.top || hr.rowRect.top > rBodyView_.bottom) continue;
                const auto& h = marketSearchHits_[hr.index];
                bool hov = isTargetHovered(MLACT_MARKET_INSPECT_HIT, hr.index);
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

    p.rt->PopAxisAlignedClip();
    p.drawScrollbar(rBodyView_, scrollY_, maxScrollY_, bodyContentH_);

    // 4) Footer
    const float footTop = clientH_ - kModalDlgFooterH;
    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);
    if (dlSnap_.active) {
        float pct = settings_ui::calcProgressFrac(dlSnap_.downloadedBytes, dlSnap_.totalBytes);
        std::wstring txt = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt,
                                  utf8ToWide(dlSnap_.displayName),
                                  std::to_wstring(static_cast<int>(std::round(pct * 100.0f))));
        std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
        if (!spd.empty()) txt += L" \x00B7 " + spd;
        ui::TwoLineSlot dlLines = ui::layoutTwoLines(rFooterNotice_, 16.0f, 7.0f, 5.0f);
        p.drawVCentered(txt, ui::text::caption(), dlLines.line1, p.br.accentTxt.Get());
        p.drawProgressBar({ dlLines.line2.left, dlLines.line2.top,
                            std::min(dlLines.line2.right, dlLines.line2.left + 260.0f), dlLines.line2.bottom }, pct);
    } else if (!noticeText_.empty()) {
        p.drawVCentered(noticeText_, ui::text::caption(), rFooterNotice_, settings_ui::noticeBrush(p, noticeKind_));
    }
    for (const auto& t : targets_) {
        if (t.kind == MLACT_DONE) {
            p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::Done), isTargetHovered(MLACT_DONE));
        }
    }
}

} // namespace hoverdict
