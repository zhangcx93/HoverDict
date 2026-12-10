#include "ui/win/settings/model_library_dialog.h"
#include "ui/settings_presets.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <thread>

namespace hoverdict {

namespace {

enum ModelLibAct : int {
    MLACT_ADD_LOCAL = 1,
    MLACT_OPEN_FOLDER,
    MLACT_SUBTAB,
    MLACT_MIRROR_SEG,
    MLACT_INSTALLED_DELETE,
    MLACT_CATALOG_FILTER,
    MLACT_CATALOG_DOWNLOAD,
    MLACT_CATALOG_CANCEL_DL,
    MLACT_MARKET_LOOKUP,
    MLACT_MARKET_INSPECT_HIT,
    MLACT_MARKET_SELECT_QUANT,
    MLACT_MARKET_DOWNLOAD,
    MLACT_DONE
};

} // namespace

ModelLibraryDialog::~ModelLibraryDialog() {
    close();
    waitForBackgroundTasks();
}

void ModelLibraryDialog::waitForBackgroundTasks() {
    if (deleteThread_.joinable()) deleteThread_.join();
}

void ModelLibraryDialog::selectSubTabForQa(int subTab) {
    if (subTab < 0 || subTab > 2) return;
    subTab_ = subTab;
    scrollY_ = 0.0f;
    if (subTab_ == 0) refreshInstalledModels();
    relayoutAndRepaint();
}

bool ModelLibraryDialog::show(HINSTANCE hInst,
                              HWND owner,
                              bool dark,
                              UiLang uiLang,
                              ModelManager* modelMgr,
                              const AppConfig& savedCfg,
                              const std::string& hfMirrorUrl,
                              const std::string& hfToken,
                              ModelsChangedCallback onModelsChanged,
                              MirrorChangedCallback onMirrorChanged,
                              BeforeDeleteCallback onBeforeDelete,
                              ClosedCallback onClosed,
                              ModelsChangedCallback onBackgroundDeleteDone) {
    modelMgr_ = modelMgr;
    savedCfg_ = savedCfg;
    hfMirrorUrl_ = hfMirrorUrl.empty() ? "https://huggingface.co" : hfMirrorUrl;
    hfToken_ = hfToken;
    mirrorIdx_ = (toLowerAscii(hfMirrorUrl_).find("hf-mirror.com") != std::string::npos) ? 1 : 0;

    onModelsChanged_ = std::move(onModelsChanged);
    onMirrorChanged_ = std::move(onMirrorChanged);
    onBeforeDelete_ = std::move(onBeforeDelete);
    onBackgroundDeleteDone_ = std::move(onBackgroundDeleteDone);

    subTab_ = 0;
    catalogFilter_ = 0;
    scrollY_ = 0.0f;
    marketBusy_ = false;
    marketStatus_.clear();
    marketStatusKind_ = 0;
    marketSearchHits_.clear();
    marketInspect_ = {};
    selectedQuantIdx_ = 0;
    noticeText_.clear();
    noticeKind_ = 0;

    refreshInstalledModels();
    dlSnap_ = modelMgr_ ? modelMgr_->downloadState() : DownloadStateSnapshot{};

    mailbox_ = std::make_shared<settings_ui::AsyncMailbox<AsyncMsg>>(WM_APP_MODAL_DIALOG_ASYNC);
    std::wstring dlgTitle = trW(uiLang, StrId::SetTabModelLibrary);
    bool ok = createModalWindow(hInst, owner, L"HoverDict_ModelLibraryDlg", dlgTitle.c_str(),
                                780.0f, 620.0f, dark, uiLang, std::move(onClosed));
    if (ok && mailbox_) {
        mailbox_->attach(hwnd_);
        if (modelMgr_) {
            auto mb = mailbox_;
            modelMgr_->setProgressObserver([mb](const DownloadStateSnapshot& snap) {
                AsyncMsg m;
                m.type = AsyncMsg::Type::DownloadUpdate;
                m.ok = snap.ok;
                m.dlSnap = snap;
                mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
                    return prev.type == AsyncMsg::Type::DownloadUpdate && prev.dlSnap.active && snap.active;
                });
            });
        }
    }
    return ok;
}

void ModelLibraryDialog::refreshInstalledModels() {
    if (!modelMgr_) return;
    installedModels_ = modelMgr_->scanInstalledModels();
    totalStorageBytes_ = modelMgr_->totalManagedStorageBytes(installedModels_);

    freeDiskBytes_ = 0;
    ULARGE_INTEGER avail{};
    std::wstring dir = modelMgr_->modelsDir();
    if ((!dir.empty() && GetDiskFreeSpaceExW(dir.c_str(), &avail, nullptr, nullptr)) ||
        GetDiskFreeSpaceExW(utf8ToWide(getExeDirUtf8()).c_str(), &avail, nullptr, nullptr)) {
        freeDiskBytes_ = avail.QuadPart;
    }
}

const InstalledModel* ModelLibraryDialog::findInstalledById(const std::string& id) const {
    if (id.empty()) return nullptr;
    for (const auto& m : installedModels_) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

void ModelLibraryDialog::onCreateControls() {
    std::wstring cue = trW(uiLang_, StrId::CueMarketQuery);
    edMarketQuery_ = makeEdit(4701, 0, cue.c_str());
}

void ModelLibraryDialog::onDestroyControls() {
    if (manualDlg_) { manualDlg_->close(); manualDlg_.reset(); }
    if (deleteDlg_) { deleteDlg_->close(); deleteDlg_.reset(); }
    if (modelMgr_) modelMgr_->setProgressObserver(nullptr);
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    edMarketQuery_ = nullptr;
}

void ModelLibraryDialog::addBodyTarget(int kind, const RectF& r, int idx) {
    if (r.bottom <= rBodyView_.top || r.top >= rBodyView_.bottom) return;
    RectF clipped{
        r.left,
        std::max(r.top, rBodyView_.top),
        r.right,
        std::min(r.bottom, rBodyView_.bottom)
    };
    if (clipped.bottom > clipped.top && clipped.right > clipped.left) {
        addTarget(kind, clipped, idx);
    }
}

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
        rMirrorSeg_ = nav.takeRight(mirrorSegW, ui::kControlH, ui::VAlign::Center);
        auto mSeg = ui::layoutSegmented(rMirrorSeg_, 2);
        addTarget(MLACT_MIRROR_SEG, mSeg.items[0], 0);
        addTarget(MLACT_MIRROR_SEG, mSeg.items[1], 1);

        rSubTabs_ = nav.takeRemaining(ui::kButtonLgH);
        auto sSeg = ui::layoutSegmented(rSubTabs_, 3);
        for (int i = 0; i < 3; ++i) addTarget(MLACT_SUBTAB, sSeg.items[i], i);
    }

    const float footTop = clientH_ - kModalDlgFooterH;
    rBodyView_ = { padX, top.bottom() + 12.0f, clientW_ - padX, footTop - 10.0f };
    const float viewH = std::max(80.0f, rBodyView_.height());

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

        const bool savedBuiltin = (savedCfg_.ai.effectiveProvider() == AiProvider::BuiltinLocal);
        const std::string savedVid = modelMgr_ ? modelMgr_->matchActiveVisionId(savedCfg_, installedModels_) : savedCfg_.ai.activeVisionModelId;
        const std::string savedTid = modelMgr_ ? modelMgr_->matchActiveTranslateId(savedCfg_, installedModels_) : savedCfg_.ai.activeTranslateModelId;

        if (subTab_ == 0) {
            ui::CardBuilder card(page, 18.0f, 16.0f, ui::kSpaceMD);
            rInstalledSecRow_ = card.addSectionHeader(18.0f);
            rInstalledNote_ = savedBuiltin ? RectF{} : card.body().take(18.0f, ui::kSpaceSM);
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
                            savedBuiltin && !savedTid.empty() && savedTid == inst.id
                        });
                    }
                }
            }
            rInstalledCard_ = card.finish();
        } else if (subTab_ == 1) {
            RectF hdrSlot = page.take(36.0f, ui::kSpaceMD);
            const float filterW = 290.0f;
            RectF segR;
            if (hdrSlot.width() >= 500.0f) {
                ui::HStack hdr(hdrSlot, ui::kSpaceMD);
                segR = hdr.takeRight(filterW, ui::kControlH, ui::VAlign::Center);
                rCatalogHdrRow_ = hdr.takeRemaining();
            } else {
                rCatalogHdrRow_ = hdrSlot;
                RectF r = page.take(ui::kControlH, ui::kSpaceSM);
                segR = { r.left, r.top, r.left + std::min(filterW, r.width()), r.bottom };
            }
            rCatalogFilterSeg_ = segR;
            if (emitTargets) {
                auto seg = ui::layoutSegmented(segR, 3);
                for (int i = 0; i < 3; ++i) addBodyTarget(MLACT_CATALOG_FILTER, seg.items[i], i);
            }

            const auto& catalog = getOfficialModelCatalog();
            std::vector<int> visibleIdx;
            for (int i = 0; i < static_cast<int>(catalog.size()); ++i) {
                if (catalogFilter_ == 1 && catalog[i].role != ModelRole::VisionAndTranslate) continue;
                if (catalogFilter_ == 2 && catalog[i].role != ModelRole::TranslatorOnly) continue;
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
                bool inUse = rl.isInUseVision || rl.isInUseTranslate;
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
                                   isTargetHovered(MLACT_INSTALLED_DELETE, rl.installedIdx), true, true, false);
            }
        }
    } else if (subTab_ == 1) {
        ui::TwoLineSlot catHdr = ui::layoutTwoLines(rCatalogHdrRow_, 16.0f, 16.0f, 2.0f);
        p.drawSectionLabel(catHdr.line1, trW(uiLang_, StrId::SetSecOfficialCatalog));
        p.drawVCentered(trW(uiLang_, StrId::SetOfficialCatalogSub), ui::text::caption(), catHdr.line2, p.br.muted.Get());
        if (!rCatalogFilterSeg_.empty()) {
            auto seg = ui::layoutSegmented(rCatalogFilterSeg_, 3);
            std::vector<ui::SegmentItem> filterSegs(3);
            for (int i = 0; i < 3; ++i) {
                filterSegs[static_cast<size_t>(i)] = { seg.items[i], isTargetHovered(MLACT_CATALOG_FILTER, i) };
            }
            p.drawSegmented(filterSegs, catalogFilter_,
                            { trW(uiLang_, StrId::SetFilterAll), trW(uiLang_, StrId::SetFilterVision), trW(uiLang_, StrId::SetFilterTranslators) });
        }

        const auto& catalog = getOfficialModelCatalog();
        for (const auto& cl : catalogCards_) {
            if (cl.cardRect.bottom < rBodyView_.top || cl.cardRect.top > rBodyView_.bottom) continue;
            const auto& spec = catalog[cl.catalogIdx];
            bool inUse = cl.isInUseVision || cl.isInUseTranslate;
            p.drawCard(cl.cardRect, inUse);

            RectF inner = ui::insetRect(cl.cardRect, 16.0f, 14.0f);
            ui::VStack cs(inner, 8.0f);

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
                p.drawPrimaryBtn(cl.actionBtnRect, dlBtn, !busy && isTargetHovered(MLACT_CATALOG_DOWNLOAD, cl.catalogIdx), !busy);
            }
        }
    } else {
        p.drawCard(rMarketCard_);
        p.drawSectionLabel(rMarketSec_, trW(uiLang_, StrId::SetSecHfMarket));
        p.drawVCentered(trW(uiLang_, StrId::SetHfMarketSub), ui::text::caption(), rMarketSub_, p.br.muted.Get());
        p.drawInputFrame(rEdMarketQuery_, edMarketQuery_, nullptr);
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

void ModelLibraryDialog::openAddManualDialog() {
    if (!hwnd_) return;
    if (manualDlg_ && manualDlg_->isOpen()) { SetForegroundWindow(manualDlg_->hwnd()); return; }

    manualDlg_ = std::make_unique<AddManualModelDialog>();
    manualDlg_->show(
        hInst_, hwnd_, dark_,
        [this](const std::string& name, const std::string& mp, const std::string& mm,
               ModelRole role, bool isDedicatedMt, std::string& outErr) -> bool {
            if (!modelMgr_) { outErr = "Model manager unavailable"; return false; }
            std::string newId;
            if (!modelMgr_->addManualModel(name, mp, mm, role, isDedicatedMt, newId, outErr)) return false;
            refreshInstalledModels();
            if (onModelsChanged_) onModelsChanged_("");
            noticeText_ = trW(uiLang_, StrId::SetFooterAddedManual);
            noticeKind_ = 2;
            relayoutAndRepaint();
            return true;
        },
        nullptr, uiLang_);
}

void ModelLibraryDialog::openConfirmDeleteDialog(const InstalledModel& model) {
    if (!hwnd_) return;
    if (deleteDlg_ && deleteDlg_->isOpen()) { SetForegroundWindow(deleteDlg_->hwnd()); return; }

    deleteDlg_ = std::make_unique<ConfirmDeleteDialog>();
    deleteDlg_->show(
        hInst_, hwnd_, dark_, model,
        [this, model](bool deleteFilesOnDisk, std::string& outErr) -> bool {
            if (!modelMgr_) { outErr = "Model manager unavailable"; return false; }
            if (deleteBusy_.load(std::memory_order_acquire)) {
                outErr = "Another model deletion is already in progress";
                return false;
            }
            startAsyncModelDelete(model, deleteFilesOnDisk);
            return true;
        },
        nullptr, uiLang_);
}

void ModelLibraryDialog::startAsyncModelDelete(const InstalledModel& model, bool deleteFilesOnDisk) {
    if (!modelMgr_ || deleteBusy_.exchange(true, std::memory_order_acq_rel)) return;
    if (deleteThread_.joinable()) deleteThread_.join();
    noticeText_ = trFmtW(uiLang_, StrId::SetFooterRemovingFmt, utf8ToWide(model.displayName));
    noticeKind_ = 1;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);

    auto mb = mailbox_;
    ModelManager* mgr = modelMgr_;
    auto beforeDel = onBeforeDelete_;
    auto bgDelDone = onBackgroundDeleteDone_;
    deleteThread_ = std::thread([this, mb, mgr, beforeDel, bgDelDone, model, deleteFilesOnDisk]() {
        if (beforeDel) beforeDel(model);
        uint64_t freed = 0;
        std::string err;
        bool ok = mgr->deleteModel(model.id, deleteFilesOnDisk, &freed, err);
        deleteBusy_.store(false, std::memory_order_release);
        if (!mb || mb->isCancelled()) {
            if (ok && bgDelDone) bgDelDone(model.id);
            return;
        }
        AsyncMsg m;
        m.type = AsyncMsg::Type::DeleteDone;
        m.ok = ok;
        m.text = err;
        m.deletedModelId = model.id;
        m.deletedDisplayName = model.displayName;
        m.freedBytes = freed;
        m.deletedFilesOnDisk = deleteFilesOnDisk;
        mb->post(std::move(m));
    });
}

void ModelLibraryDialog::startOfficialDownload(const OfficialModelSpec& spec) {
    if (!modelMgr_ || modelMgr_->isDownloading()) return;
    if (modelMgr_->startDownloadOfficial(spec, hfMirrorUrl_, hfToken_)) {
        dlSnap_ = modelMgr_->downloadState();
        noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(spec.displayName), L"0");
        noticeKind_ = 1;
        relayoutAndRepaint();
    }
}

void ModelLibraryDialog::startMarketLookup() {
    if (marketBusy_) return;
    std::string repoOrQuery, quantHint;
    parseMarketInput(ui::getEditTextUtf8(edMarketQuery_), repoOrQuery, quantHint);
    if (repoOrQuery.empty()) {
        marketStatus_ = trW(uiLang_, StrId::SetMarketEnterRepoHint);
        marketStatusKind_ = 3;
        relayoutAndRepaint();
        return;
    }
    if (repoOrQuery.find('/') != std::string::npos) {
        startMarketInspect(repoOrQuery, quantHint);
        return;
    }

    marketBusy_ = true;
    marketSearchHits_.clear();
    marketInspect_ = {};
    marketStatus_ = trW(uiLang_, StrId::SetMarketSearching);
    marketStatusKind_ = 1;
    relayoutAndRepaint();

    auto mb = mailbox_;
    if (!mb) return;
    std::string hfBase = hfMirrorUrl_, hfTok = hfToken_;
    UiLang langSnap = uiLang_;
    std::thread([mb, repoOrQuery, hfBase, hfTok, langSnap]() {
        std::vector<MarketSearchHit> hits;
        std::string err;
        bool ok = ModelManager::searchMarketRepos(repoOrQuery, hfBase, hfTok, hits, err, mb->cancelFlag());
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketSearch;
        m.ok = ok;
        m.text = ok ? wideToUtf8(trFmtW(langSnap, StrId::SetMarketFoundReposFmt, std::to_wstring(hits.size()))) : err;
        m.searchHits = std::move(hits);
        mb->post(std::move(m));
    }).detach();
}

void ModelLibraryDialog::startMarketInspect(const std::string& repoId, const std::string& quantHint) {
    if (marketBusy_) return;
    marketBusy_ = true;
    marketInspect_ = {};
    marketStatus_ = trFmtW(uiLang_, StrId::SetMarketFetchingFilesFmt, utf8ToWide(repoId));
    marketStatusKind_ = 1;
    relayoutAndRepaint();

    auto mb = mailbox_;
    if (!mb) return;
    std::string hfBase = hfMirrorUrl_, hfTok = hfToken_;
    UiLang langSnap = uiLang_;
    std::thread([mb, repoId, quantHint, hfBase, hfTok, langSnap]() {
        MarketRepoInspect insp = ModelManager::inspectMarketRepo(repoId, quantHint, hfBase, hfTok, mb->cancelFlag());
        if (mb->isCancelled()) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::MarketInspect;
        m.ok = insp.ok;
        m.text = insp.ok ? wideToUtf8(trFmtW(langSnap, StrId::SetMarketFoundQuantsFmt, std::to_wstring(insp.modelFiles.size()))) : insp.error;
        m.inspect = std::move(insp);
        mb->post(std::move(m));
    }).detach();
}

void ModelLibraryDialog::startMarketDownload() {
    if (!modelMgr_ || modelMgr_->isDownloading() || !marketInspect_.ok || marketInspect_.modelFiles.empty()) return;
    int qi = std::max(0, std::min<int>(selectedQuantIdx_, static_cast<int>(marketInspect_.modelFiles.size()) - 1));
    const auto& mf = marketInspect_.modelFiles[qi];

    // Automatically include mmproj when available and auto-detect dedicated MT models.
    std::string mmFile;
    uint64_t total = mf.sizeBytes;
    if (!marketInspect_.mmprojFiles.empty()) {
        int mi = std::max(0, std::min<int>(marketInspect_.defaultMmprojIdx, static_cast<int>(marketInspect_.mmprojFiles.size()) - 1));
        mmFile = marketInspect_.mmprojFiles[mi].filename;
        total += marketInspect_.mmprojFiles[mi].sizeBytes;
    }
    ModelRole role = mmFile.empty() ? ModelRole::TranslatorOnly : ModelRole::VisionAndTranslate;
    if (modelMgr_->startDownloadCustom(marketInspect_.repoId, "", mf.filename, mmFile, total,
                                       role, marketInspect_.suggestedDedicatedMt, hfMirrorUrl_, hfToken_)) {
        dlSnap_ = modelMgr_->downloadState();
        noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(dlSnap_.displayName), L"0");
        noticeKind_ = 1;
        relayoutAndRepaint();
    }
}

void ModelLibraryDialog::onClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case MLACT_ADD_LOCAL:
            openAddManualDialog();
            break;
        case MLACT_OPEN_FOLDER:
            if (modelMgr_) {
                std::wstring dir = modelMgr_->modelsDir();
                CreateDirectoryW(dir.c_str(), nullptr);
                ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        case MLACT_SUBTAB:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != subTab_) {
                subTab_ = ct.index;
                scrollY_ = 0.0f;
                if (subTab_ == 0) refreshInstalledModels();
                relayoutAndRepaint();
            }
            break;
        case MLACT_MIRROR_SEG:
            if ((ct.index == 0 || ct.index == 1) && ct.index != mirrorIdx_) {
                mirrorIdx_ = ct.index;
                hfMirrorUrl_ = (mirrorIdx_ == 1) ? "https://hf-mirror.com" : "https://huggingface.co";
                if (onMirrorChanged_) onMirrorChanged_(hfMirrorUrl_);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case MLACT_INSTALLED_DELETE:
            if (ct.index >= 0 && ct.index < static_cast<int>(installedModels_.size())) {
                openConfirmDeleteDialog(installedModels_[ct.index]);
            }
            break;
        case MLACT_CATALOG_FILTER:
            if (ct.index >= 0 && ct.index <= 2 && ct.index != catalogFilter_) {
                catalogFilter_ = ct.index;
                scrollY_ = 0.0f;
                relayoutAndRepaint();
            }
            break;
        case MLACT_CATALOG_DOWNLOAD: {
            const auto& cat = getOfficialModelCatalog();
            if (ct.index >= 0 && ct.index < static_cast<int>(cat.size())) {
                startOfficialDownload(cat[ct.index]);
            }
            break;
        }
        case MLACT_CATALOG_CANCEL_DL:
            if (modelMgr_) modelMgr_->cancelDownload();
            dlSnap_ = modelMgr_ ? modelMgr_->downloadState() : DownloadStateSnapshot{};
            relayoutAndRepaint();
            break;
        case MLACT_MARKET_LOOKUP:
            startMarketLookup();
            break;
        case MLACT_MARKET_INSPECT_HIT:
            if (ct.index >= 0 && ct.index < static_cast<int>(marketSearchHits_.size())) {
                startMarketInspect(marketSearchHits_[ct.index].repoId, "");
            }
            break;
        case MLACT_MARKET_SELECT_QUANT:
            if (ct.index >= 0 && ct.index < static_cast<int>(marketInspect_.modelFiles.size())) {
                selectedQuantIdx_ = ct.index;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case MLACT_MARKET_DOWNLOAD:
            startMarketDownload();
            break;
        case MLACT_DONE:
            close();
            break;
        default:
            break;
    }
}

bool ModelLibraryDialog::onClickEditFrame(float x, float y) {
    if (subTab_ != 2 || y < rBodyView_.top || y > rBodyView_.bottom) return false;
    return editHost_.focusAt({ { rEdMarketQuery_, edMarketQuery_ } }, x, y);
}

void ModelLibraryDialog::onEditEnter(HWND editHwnd) {
    if (editHwnd == edMarketQuery_) startMarketLookup();
}

void ModelLibraryDialog::onMouseWheel(int delta) {
    if (maxScrollY_ > 0.5f) {
        scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_ - delta * (48.0f / 120.0f)));
        relayoutAndRepaint();
    }
}

void ModelLibraryDialog::onAsyncWake() {
    if (!mailbox_) return;
    auto batch = mailbox_->drain();
    bool needLayout = false;
    for (auto& m : batch) {
        switch (m.type) {
            case AsyncMsg::Type::MarketSearch:
                marketBusy_ = false;
                marketSearchHits_ = std::move(m.searchHits);
                marketStatus_ = utf8ToWide(m.text);
                marketStatusKind_ = m.ok ? 2 : 3;
                needLayout = true;
                break;

            case AsyncMsg::Type::MarketInspect:
                marketBusy_ = false;
                marketInspect_ = std::move(m.inspect);
                selectedQuantIdx_ = std::max(0, marketInspect_.defaultModelIdx);
                marketStatus_ = utf8ToWide(m.text);
                marketStatusKind_ = m.ok ? 2 : 3;
                needLayout = true;
                break;

            case AsyncMsg::Type::DownloadUpdate: {
                bool wasActive = dlSnap_.active;
                dlSnap_ = m.dlSnap;
                if (wasActive && !dlSnap_.active && dlSnap_.finished) {
                    refreshInstalledModels();
                    if (onModelsChanged_) onModelsChanged_("");
                    if (dlSnap_.ok) {
                        noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadedModelFmt, utf8ToWide(dlSnap_.displayName));
                        noticeKind_ = 2;
                    } else if (dlSnap_.cancelled) {
                        noticeText_ = trW(uiLang_, StrId::SetFooterDownloadCancelled);
                        noticeKind_ = 0;
                    } else {
                        noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadFailedFmt, utf8ToWide(dlSnap_.error));
                        noticeKind_ = 3;
                    }
                    needLayout = true;
                }
                break;
            }

            case AsyncMsg::Type::DeleteDone:
                if (m.ok) {
                    refreshInstalledModels();
                    if (onModelsChanged_) onModelsChanged_(m.deletedModelId);
                    noticeText_ = m.deletedFilesOnDisk
                        ? trFmtW(uiLang_, StrId::SetFooterDeletedFreedFmt, utf8ToWide(m.deletedDisplayName), utf8ToWide(formatBytesHuman(m.freedBytes)))
                        : trFmtW(uiLang_, StrId::SetFooterRemovedFromLibFmt, utf8ToWide(m.deletedDisplayName));
                    noticeKind_ = 2;
                    needLayout = true;
                } else {
                    noticeText_ = trFmtW(uiLang_, StrId::SetFooterDeleteFailedFmt,
                                         utf8ToWide(m.text.empty() ? "Could not remove model files" : m.text));
                    noticeKind_ = 3;
                }
                break;
        }
    }
    if (needLayout) {
        hoveredTargetIdx_ = -1;
        onComputeLayout();
        onPositionEdits();
    }
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

} // namespace hoverdict
