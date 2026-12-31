#include "ui/win/settings/dict_catalog_dialog.h"
#include "ai/model_manager.h"
#include "common/config.h"
#include "common/fs_utils.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <thread>

namespace hoverdict {

namespace {

enum DictDlgAct : int {
    DACT_SOURCE_DROP = 1,
    DACT_TARGET_DROP,
    DACT_SWAP_LANGS,
    DACT_SHOW_ALL,
    DACT_DOWNLOAD_ROW,
    DACT_CANCEL_ROW,
    DACT_IMPORT_LOCAL,
    DACT_DONE
};

constexpr float kRowH = 68.0f;
constexpr float kRowGap = 10.0f;
constexpr float kDropItemH = 31.0f;

std::wstring upperCodeW(const std::string& c) {
    std::string u = c;
    for (char& ch : u) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return utf8ToWide(u);
}

std::wstring localizeStageText(UiLang lang, const std::string& raw) {
    std::string low = toLowerAscii(raw);
    if (low.find("extract") != std::string::npos) return trW(lang, StrId::DictStageExtracting);
    if (low.find("index") != std::string::npos || low.find("build") != std::string::npos ||
        low.find("pack") != std::string::npos) return trW(lang, StrId::DictStageIndexing);
    if (low.find("download") != std::string::npos) return trW(lang, StrId::DictStageDownloading);
    return utf8ToWide(raw);
}

} // namespace

DictCatalogDialog::~DictCatalogDialog() {
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    close();
    waitForBackgroundTasks();
}

void DictCatalogDialog::waitForBackgroundTasks() {
    asyncTasks_.joinAll();
}

bool DictCatalogDialog::show(HINSTANCE hInst,
                             HWND owner,
                             bool dark,
                             UiLang uiLang,
                             DictDownloader* downloader,
                             const std::vector<std::string>& existingDictPaths,
                             const std::string& initialSourceLang,
                             const std::string& initialTargetLang,
                             DictAddedCallback onDictAdded,
                             ClosedCallback onClosed) {
    downloader_ = downloader;
    existingDicts_ = existingDictPaths;
    onDictAdded_ = std::move(onDictAdded);

    fullCatalog_ = getOfficialDictCatalog();
    sourceFilter_ = toLowerAscii(trimAscii(initialSourceLang));
    targetFilter_ = toLowerAscii(trimAscii(initialTargetLang));
    if (sourceFilter_ == "all") sourceFilter_.clear();
    if (targetFilter_ == "all") targetFilter_.clear();
    searchQuery_.clear();
    noticeText_.clear();
    noticeKind_ = 0;
    scrollY_ = 0.0f;
    dropdown_.close();
    catalogLoading_ = true;
    liveCatalogLoaded_ = false;
    dlSnap_ = downloader_ ? downloader_->downloadState() : DictDownloadSnapshot{};
    mailbox_ = std::make_shared<settings_ui::AsyncMailbox<AsyncMsg>>(WM_APP_MODAL_DIALOG_ASYNC);
    refreshInstalledSpecs();
    rebuildFilteredList();

    std::wstring dlgTitle = trW(uiLang, StrId::DlgDictTitle);
    bool ok = createModalWindow(hInst, owner, L"HoverDict_DictCatalogDlg", dlgTitle.c_str(),
                                716.0f, 598.0f, dark, uiLang, std::move(onClosed));
    if (ok && mailbox_) {
        mailbox_->attach(hwnd_);
        if (downloader_) {
            if (dictObsToken_ != 0) downloader_->removeProgressObserver(dictObsToken_);
            auto mb = mailbox_;
            dictObsToken_ = downloader_->addProgressObserver([mb](const DictDownloadSnapshot& snap) {
                AsyncMsg m{ AsyncMsg::Type::DownloadUpdate, snap.ok, {}, {}, snap };
                mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
                    return prev.type == AsyncMsg::Type::DownloadUpdate && prev.dlSnap.active && snap.active;
                });
            });
        }
        startLiveCatalogFetch();
    }
    return ok;
}

void DictCatalogDialog::startLiveCatalogFetch() {
    auto mb = mailbox_;
    if (!mb) return;
    DictDownloader* dl = downloader_;
    std::vector<std::string> existingSnap = existingDicts_;
    asyncTasks_.spawn([mb, dl, existingSnap = std::move(existingSnap)]() {
        std::vector<OfficialDictSpec> merged;
        std::string err;
        bool ok = fetchLiveFreeDictCatalog(merged, err, mb->cancelFlag());
        if (mb->isCancelled()) return;
        std::unordered_set<std::string> instIds;
        if (!merged.empty()) {
            instIds = settings_ui::scanInstalledDictsOnWorker(dl, merged, existingSnap).installedSpecIds;
        }
        if (mb->isCancelled()) return;
        mb->post({ AsyncMsg::Type::CatalogLoaded, ok, std::move(merged), std::move(instIds), {} });
    });
}

void DictCatalogDialog::refreshInstalledSpecs() {
    installedSpecIds_.clear();
    std::vector<std::string> normExisting;
    normExisting.reserve(existingDicts_.size());
    for (const auto& d : existingDicts_) {
        std::string dn = toLowerAscii(d);
        std::replace(dn.begin(), dn.end(), '\\', '/');
        normExisting.push_back(std::move(dn));
    }
    for (const auto& spec : fullCatalog_) {
        std::string hintLow = toLowerAscii(spec.installedHintRelPath);
        if (!hintLow.empty()) {
            for (const auto& dn : normExisting) {
                if (dn.find(hintLow) != std::string::npos) {
                    installedSpecIds_.insert(spec.id);
                    break;
                }
            }
        }
    }
    auto mb = mailbox_;
    if (!mb || !downloader_) return;
    DictDownloader* dl = downloader_;
    std::vector<OfficialDictSpec> catSnap = fullCatalog_;
    std::vector<std::string> existingSnap = existingDicts_;
    asyncTasks_.spawn([mb, dl, catSnap = std::move(catSnap), existingSnap = std::move(existingSnap)]() {
        auto res = settings_ui::scanInstalledDictsOnWorker(dl, catSnap, existingSnap);
        if (mb->isCancelled()) return;
        mb->post({ AsyncMsg::Type::InstalledSpecsScanned, true, {}, std::move(res.installedSpecIds), {} });
    });
}

bool DictCatalogDialog::isSpecInstalled(const OfficialDictSpec& spec) const {
    return installedSpecIds_.find(spec.id) != installedSpecIds_.end();
}

void DictCatalogDialog::rebuildFilteredList() {
    filtered_ = filterDictCatalog(fullCatalog_, sourceFilter_, targetFilter_, searchQuery_);
    scrollY_ = 0.0f;
}

void DictCatalogDialog::onCreateControls() {
    std::wstring cue = trW(uiLang_, StrId::DlgDictSearchCue);
    edSearch_ = makeEdit(4601, 0, cue.c_str());
    dropdown_.attach(hwnd_, hInst_, {
        [this](int, const settings_ui::DropdownHit& hit) {
            if (hit.kind == settings_ui::DropdownHit::Kind::SelectItem && hit.index >= 0) {
                pickDropItem(hit.index);
            }
        }
    });
    dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
}

void DictCatalogDialog::onDestroyControls() {
    dropdown_.destroy();
    if (downloader_ && dictObsToken_ != 0) {
        downloader_->removeProgressObserver(dictObsToken_);
        dictObsToken_ = 0;
    }
    if (mailbox_) { mailbox_->cancel(); mailbox_.reset(); }
    edSearch_ = nullptr;
}

void DictCatalogDialog::onComputeLayout() {
    if (!beginLayout()) return;
    rows_.clear();

    const float padX = 22.0f;
    ui::VStack page(padX, 14.0f, clientW_ - padX * 2.0f, 14.0f);
    rHeaderRow_ = page.take(24.0f);

    // Filter Card (Source picker <-> Target picker + Search input)
    {
        ui::CardBuilder card(page, 18.0f, 16.0f, 12.0f);
        auto& body = card.body();

        RectF row1 = body.take(ui::labeledFieldHeight(ui::kInputH));
        const float swapW = 36.0f, gap = 12.0f;
        float pickW = std::floor((row1.width() - swapW - gap * 2.0f) * 0.5f);
        fSourcePicker_ = ui::makeLabeledField({ row1.left, row1.top, row1.left + pickW, row1.bottom }, ui::kInputH);
        fTargetPicker_ = ui::makeLabeledField({ row1.left + pickW + gap + swapW + gap, row1.top, row1.right, row1.bottom }, ui::kInputH);
        rSwapBtn_ = { fSourcePicker_.control.right + gap, fSourcePicker_.control.top,
                      fSourcePicker_.control.right + gap + swapW, fSourcePicker_.control.bottom };
        addTarget(DACT_SOURCE_DROP, fSourcePicker_.control);
        addTarget(DACT_SWAP_LANGS,  rSwapBtn_);
        addTarget(DACT_TARGET_DROP, fTargetPicker_.control);

        ui::HStack sRow(body.take(ui::kControlH), 10.0f);
        rShowAllBtn_ = sRow.takeRight(measureBtnW(trW(uiLang_, StrId::DlgDictShowAllBtn), 92.0f, 14.0f), ui::kControlH);
        rEdSearch_ = sRow.takeRemaining(ui::kControlH);
        addTarget(DACT_SHOW_ALL, rShowAllBtn_);
        rFilterCard_ = card.finish();
    }

    // Scrollable dictionary list viewport
    float footTop = clientH_ - kModalDlgFooterH;
    rListView_ = { padX, page.bottom() + 14.0f, clientW_ - padX, footTop - 12.0f };

    float viewH = std::max(60.0f, rListView_.height());
    if (filtered_.empty()) {
        listContentH_ = viewH;
        maxScrollY_ = scrollY_ = 0.0f;
        float bw = measureBtnW(trW(uiLang_, StrId::DlgDictShowAllBtn), 118.0f, 16.0f);
        float cx = (rListView_.left + rListView_.right) * 0.5f;
        float by = rListView_.top + viewH * 0.5f + 26.0f;
        addTarget(DACT_SHOW_ALL, { cx - bw * 0.5f, by, cx + bw * 0.5f, by + 30.0f });
    } else {
        listContentH_ = static_cast<float>(filtered_.size()) * (kRowH + kRowGap) - kRowGap + 4.0f;
        maxScrollY_ = std::max(0.0f, listContentH_ - viewH);
        scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_));

        float sbReserve = (maxScrollY_ > 1.0f) ? 10.0f : 0.0f;
        float actionBtnW = std::max(measureBtnW(trW(uiLang_, StrId::Download), 98.0f, 14.0f),
                                    measureBtnW(trW(uiLang_, StrId::Cancel), 84.0f, 14.0f));
        float ry = rListView_.top + 2.0f - scrollY_;
        for (int i = 0; i < static_cast<int>(filtered_.size()); ++i) {
            const auto& spec = filtered_[i];
            RectF rr{ rListView_.left, ry, rListView_.right - sbReserve, ry + kRowH };
            RowLayout rl{ i, rr, {}, {}, isSpecInstalled(spec), dlSnap_.active && dlSnap_.dictId == spec.id };

            RectF inner = ui::insetRect(rr, 14.0f, 0.0f);
            ui::HStack rh(inner, 14.0f);
            rl.btnRect = rh.takeRight(actionBtnW, 30.0f, ui::VAlign::Center);
            if (rl.isDownloading) {
                rl.barRect = { inner.left, rr.bottom - 14.0f, rl.btnRect.left - 14.0f, rr.bottom - 7.0f };
            }
            if (rl.isDownloading) addClippedTarget(DACT_CANCEL_ROW, rl.btnRect, rListView_, i);
            else if (!rl.isInstalled) addClippedTarget(DACT_DOWNLOAD_ROW, rl.btnRect, rListView_, i);
            rows_.push_back(rl);
            ry += kRowH + kRowGap;
        }
    }

    // Footer
    ui::HStack foot({ padX, footTop, clientW_ - padX, clientH_ }, 12.0f);
    addTarget(DACT_IMPORT_LOCAL, foot.takeLeft(measureBtnW(trW(uiLang_, StrId::DlgDictImportLocalBtn), 136.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center));
    addTarget(DACT_DONE,         foot.takeRight(measureBtnW(trW(uiLang_, StrId::Done), 92.0f, 18.0f), ui::kButtonLgH, ui::VAlign::Center));
    rFooterNotice_ = foot.takeRemaining();
}

void DictCatalogDialog::onPositionEdits() {
    ensureEditFont();
    placeEdit(edSearch_, rEdSearch_, true, true);
}

void DictCatalogDialog::onRender(const ui::UiPainter& p) {
    // Header subtitle + catalog count badge
    {
        std::wstring badgeTxt = catalogLoading_
            ? trW(uiLang_, StrId::DlgDictLoadingMore)
            : trFmtW(uiLang_, StrId::DlgDictCatalogCountFmt, std::to_wstring(fullCatalog_.size()));
        float badgeW = p.measureBadgeW(badgeTxt);
        float hdrMid = (rHeaderRow_.top + rHeaderRow_.bottom) * 0.5f;
        p.drawVCentered(trW(uiLang_, StrId::DlgDictSub), ui::text::caption(),
                        { rHeaderRow_.left, rHeaderRow_.top, rHeaderRow_.right - badgeW - 12.0f, rHeaderRow_.bottom },
                        p.br.sec.Get());
        p.drawPillCenteredY(rHeaderRow_.right - badgeW, hdrMid, badgeTxt,
                            liveCatalogLoaded_ ? p.br.accentSoft.Get() : p.br.ctrl.Get(),
                            liveCatalogLoaded_ ? p.br.accentBd.Get() : p.br.border.Get(),
                            liveCatalogLoaded_ ? p.br.accentTxt.Get() : p.br.muted.Get());
    }

    // Filter card
    p.drawCard(rFilterCard_);
    p.drawLabeledPicker(fSourcePicker_, trW(uiLang_, StrId::DlgDictSourceLang),
                        localizedDictLanguageName(uiLang_, sourceFilter_), L"",
                        dropdown_.isOpen() && dropdown_.tag() == static_cast<int>(DropKind::Source),
                        isTargetHovered(DACT_SOURCE_DROP));
    p.drawSecondaryBtn(rSwapBtn_, L"\x21C4", isTargetHovered(DACT_SWAP_LANGS));
    p.drawLabeledPicker(fTargetPicker_, trW(uiLang_, StrId::DlgDictTargetLang),
                        localizedDictLanguageName(uiLang_, targetFilter_), L"",
                        dropdown_.isOpen() && dropdown_.tag() == static_cast<int>(DropKind::Target),
                        isTargetHovered(DACT_TARGET_DROP));

    p.drawInputFrame(rEdSearch_, edSearch_);
    bool anyFilter = (!sourceFilter_.empty() || !targetFilter_.empty() || !searchQuery_.empty());
    p.drawSecondaryBtn(rShowAllBtn_, trW(uiLang_, StrId::DlgDictShowAllBtn),
                       anyFilter && isTargetHovered(DACT_SHOW_ALL), anyFilter);

    // Dictionary list area
    p.rt->PushAxisAlignedClip(D2D1::RectF(rListView_.left, rListView_.top, rListView_.right, rListView_.bottom),
                              D2D1_ANTIALIAS_MODE_ALIASED);
    if (filtered_.empty()) {
        float midY = rListView_.top + rListView_.height() * 0.5f;
        p.drawCentered(trW(uiLang_, StrId::DlgDictEmptyTitle), ui::text::body(true),
                       { rListView_.left + 20.0f, midY - 46.0f, rListView_.right - 20.0f, midY - 22.0f }, p.br.primary.Get());
        p.drawCentered(trW(uiLang_, StrId::DlgDictEmptyHint), ui::text::captionWrap(),
                       { rListView_.left + 32.0f, midY - 20.0f, rListView_.right - 32.0f, midY + 20.0f }, p.br.muted.Get());
        for (const auto& t : targets_) {
            if (t.kind == DACT_SHOW_ALL && t.rect.top >= rListView_.top) {
                p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::DlgDictShowAllBtn), isTargetHovered(DACT_SHOW_ALL));
            }
        }
    } else {
        for (const auto& rl : rows_) {
            if (rl.rowRect.bottom < rListView_.top || rl.rowRect.top > rListView_.bottom) continue;
            const auto& spec = filtered_[rl.filteredIdx];
            p.drawBox(rl.rowRect, ui::kRadiusInset,
                      rl.isDownloading ? p.br.accentSoft.Get() : p.br.surface.Get(),
                      rl.isDownloading ? p.br.accentBd.Get() : p.br.border.Get());

            RectF inner = ui::insetRect(rl.rowRect, 14.0f, 10.0f);
            ui::TwoLineSlot lines = ui::layoutTwoLines({ inner.left, inner.top, rl.btnRect.left - 14.0f, inner.bottom }, 20.0f, 16.0f, 5.0f);
            float line1Mid = (lines.line1.top + lines.line1.bottom) * 0.5f;
            float rowMid = (rl.rowRect.top + rl.rowRect.bottom) * 0.5f;

            std::wstring pairBadge = upperCodeW(spec.sourceLang) + L" \x2192 " + upperCodeW(spec.targetLang);
            if (!spec.altTargetLang.empty()) pairBadge += L"/" + upperCodeW(spec.altTargetLang);
            float pairW = p.drawPillCenteredY(lines.line1.left, line1Mid, pairBadge,
                                              p.br.lemmaBg.Get(), p.br.lemmaBd.Get(), p.br.lemmaTxt.Get());

            float nameX = lines.line1.left + pairW + 8.0f;
            std::wstring nameW = utf8ToWide(spec.displayName);
            std::wstring meta = localizedDictWordsLabel(uiLang_, spec.approxHeadwords, spec.approxEntriesLabel) +
                                L" \x00B7 " + utf8ToWide(formatBytesHuman(spec.approxDownloadBytes));
            float metaW = p.measureBadgeW(meta);
            float maxNameW = std::max(80.0f, lines.line1.right - nameX - metaW - 10.0f);
            float nameWpx = std::min(maxNameW, p.measureTextW(nameW, ui::text::body(true), maxNameW));
            p.drawVCentered(nameW, ui::text::body(true), { nameX, lines.line1.top, nameX + nameWpx + 2.0f, lines.line1.bottom }, p.br.primary.Get());
            if (nameX + nameWpx + 8.0f + metaW <= lines.line1.right) {
                p.drawPillCenteredY(nameX + nameWpx + 8.0f, line1Mid, meta, p.br.ctrl.Get(), p.br.border.Get(), p.br.muted.Get());
            }

            if (rl.isDownloading) {
                float pct = settings_ui::calcProgressFrac(dlSnap_.downloadedBytes, dlSnap_.totalBytes, 0.1f);
                std::wstring st = localizeStageText(uiLang_, dlSnap_.stageText) + L" " +
                                  std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%";
                std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
                if (!spd.empty()) st += L" \x00B7 " + spd;
                p.drawVCentered(st, ui::text::caption(), lines.line2, p.br.accentTxt.Get());
                p.drawProgressBar(rl.barRect, pct);
                p.drawSecondaryBtn(rl.btnRect, trW(uiLang_, StrId::Cancel),
                                   isTargetHovered(DACT_CANCEL_ROW, rl.filteredIdx), true, true);
            } else {
                p.drawVCentered(localizedDictSummary(uiLang_, spec.id, spec.approxHeadwords, spec.summary),
                                ui::text::caption(), lines.line2, p.br.muted.Get());
                if (rl.isInstalled) {
                    std::wstring badge = trW(uiLang_, StrId::SetDictInstalledBadge);
                    p.drawPillCenteredY(rl.btnRect.right - p.measureBadgeW(badge), rowMid, badge,
                                        p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
                } else {
                    bool busy = dlSnap_.active;
                    p.drawPrimaryBtn(rl.btnRect, trW(uiLang_, busy ? StrId::Busy : StrId::Download),
                                     !busy && isTargetHovered(DACT_DOWNLOAD_ROW, rl.filteredIdx), !busy);
                }
            }
        }
    }
    p.rt->PopAxisAlignedClip();
    p.drawScrollbar(rListView_, scrollY_, maxScrollY_, listContentH_);

    // Footer
    float footTop = clientH_ - kModalDlgFooterH;
    p.rt->DrawLine(D2D1::Point2F(0.0f, footTop), D2D1::Point2F(clientW_, footTop), p.br.div.Get(), 1.0f);
    for (const auto& t : targets_) {
        if (t.kind == DACT_IMPORT_LOCAL) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::DlgDictImportLocalBtn), isTargetHovered(DACT_IMPORT_LOCAL));
            if (!noticeText_.empty()) {
                p.drawVCentered(noticeText_, ui::text::caption(), rFooterNotice_,
                                settings_ui::noticeBrush(p, noticeKind_));
            }
        } else if (t.kind == DACT_DONE) {
            p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::Done), isTargetHovered(DACT_DONE));
        }
    }
    dropdown_.renderShadowOnParent(p);
}

void DictCatalogDialog::openDrop(DropKind kind, const RectF& anchor) {
    int tag = static_cast<int>(kind);
    if (dropdown_.isOpen() && dropdown_.tag() == tag) { closeDrop(); return; }

    const std::string& curVal = (kind == DropKind::Source) ? sourceFilter_ : targetFilter_;
    std::vector<settings_ui::DropdownItem> items;
    items.push_back({ "", trW(uiLang_, StrId::DlgDictAllLanguages), L"", curVal.empty() });
    for (const auto& code : collectDictCatalogLanguages(fullCatalog_, kind == DropKind::Source)) {
        items.push_back({ code, localizedDictLanguageName(uiLang_, code), L"", code == curVal });
    }
    dropdown_.setAppearance(dark_, uiLang_, dpiScale_);
    dropdown_.open(tag, std::move(items), anchor, 14.0f, clientW_ - 14.0f, 0.0f, clientH_ - 12.0f,
                   kDropItemH, false, 290.0f, 220.0f);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void DictCatalogDialog::closeDrop() {
    if (!dropdown_.close()) return;
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void DictCatalogDialog::pickDropItem(int idx) {
    const auto& items = dropdown_.items();
    if (idx < 0 || idx >= static_cast<int>(items.size())) { closeDrop(); return; }
    if (dropdown_.tag() == static_cast<int>(DropKind::Source)) sourceFilter_ = items[idx].id;
    else if (dropdown_.tag() == static_cast<int>(DropKind::Target)) targetFilter_ = items[idx].id;
    dropdown_.close();
    rebuildFilteredList();
    relayoutAndRepaint();
}

void DictCatalogDialog::onClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case DACT_SOURCE_DROP: openDrop(DropKind::Source, fSourcePicker_.control); break;
        case DACT_TARGET_DROP: openDrop(DropKind::Target, fTargetPicker_.control); break;
        case DACT_SWAP_LANGS:
            std::swap(sourceFilter_, targetFilter_);
            dropdown_.close();
            rebuildFilteredList();
            relayoutAndRepaint();
            break;
        case DACT_SHOW_ALL:
            sourceFilter_.clear();
            targetFilter_.clear();
            searchQuery_.clear();
            if (edSearch_) ui::setEditTextUtf8(edSearch_, "");
            dropdown_.close();
            rebuildFilteredList();
            relayoutAndRepaint();
            break;
        case DACT_DOWNLOAD_ROW:
            if (downloader_ && !downloader_->isDownloading() &&
                ct.index >= 0 && ct.index < static_cast<int>(filtered_.size())) {
                const auto& spec = filtered_[ct.index];
                if (downloader_->startDownload(spec)) {
                    dlSnap_ = downloader_->downloadState();
                    noticeText_ = trFmtW(uiLang_, StrId::SetFooterDownloadingFmt, utf8ToWide(spec.displayName), L"0");
                    noticeKind_ = 1;
                    onComputeLayout();
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            break;
        case DACT_CANCEL_ROW:
            if (downloader_) {
                downloader_->cancelDownload();
                dlSnap_ = downloader_->downloadState();
                onComputeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        case DACT_IMPORT_LOCAL: {
            std::string p = ui::browseForDictionaryFile(hwnd_, uiLang_);
            if (!p.empty()) {
                std::string stored = toStoredPathUtf8(utf8ToWide(p));
                existingDicts_.push_back(stored);
                refreshInstalledSpecs();
                if (onDictAdded_) onDictAdded_(stored);
                noticeText_ = L"\x2713 " + utf8ToWide(stored);
                noticeKind_ = 2;
                onComputeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }
        case DACT_DONE: close(); break;
        default: break;
    }
}

bool DictCatalogDialog::onClickEditFrame(float x, float y) {
    return editHost_.focusAt({ { rEdSearch_, edSearch_ } }, x, y);
}

void DictCatalogDialog::onEditChanged(HWND editHwnd) {
    if (editHwnd != edSearch_) return;
    searchQuery_ = ui::getEditTextUtf8(edSearch_);
    rebuildFilteredList();
    onComputeLayout();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void DictCatalogDialog::onMouseWheel(int delta) {
    if (dropdown_.isOpen()) {
        dropdown_.handleWheel(delta);
        return;
    }
    if (applyScrollWheel(scrollY_, maxScrollY_, delta)) {
        onComputeLayout();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool DictCatalogDialog::onOverlayMouseMove(float, float) {
    return dropdown_.isOpen();
}

bool DictCatalogDialog::onOverlayClick(float, float) {
    if (!dropdown_.isOpen()) return false;
    closeDrop();
    return true;
}

bool DictCatalogDialog::onEscapeKey() {
    if (!dropdown_.isOpen()) return false;
    closeDrop();
    return true;
}

void DictCatalogDialog::onAsyncWake() {
    if (!mailbox_) return;
    auto batch = mailbox_->drain();
    bool needLayout = false;
    for (auto& m : batch) {
        if (m.type == AsyncMsg::Type::CatalogLoaded) {
            catalogLoading_ = false;
            if (!m.catalog.empty()) {
                fullCatalog_ = std::move(m.catalog);
                liveCatalogLoaded_ = m.ok;
                installedSpecIds_ = std::move(m.installedIds);
                rebuildFilteredList();
            }
            needLayout = true;
        } else if (m.type == AsyncMsg::Type::InstalledSpecsScanned) {
            for (const auto& id : m.installedIds) installedSpecIds_.insert(id);
            needLayout = true;
        } else if (m.type == AsyncMsg::Type::DownloadUpdate) {
            bool wasActive = dlSnap_.active;
            dlSnap_ = m.dlSnap;
            if (wasActive && !dlSnap_.active && dlSnap_.finished) {
                if (dlSnap_.ok && !dlSnap_.installedPath.empty()) {
                    existingDicts_.push_back(dlSnap_.installedPath);
                    refreshInstalledSpecs();
                    if (onDictAdded_) onDictAdded_(dlSnap_.installedPath);
                    noticeText_ = L"\x2713 " + utf8ToWide(dlSnap_.displayName);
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
        }
    }
    if (needLayout) {
        onComputeLayout();
        onPositionEdits();
    }
    asyncTasks_.reapFinished();
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

} // namespace hoverdict
