#include "ui/settings/dict_catalog_dialog.h"
#include "ai/model_manager.h"
#include "common/config.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <thread>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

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

std::string toStoredDictPath(const std::string& absPathUtf8) {
    std::error_code ec;
    fs::path base(utf8ToWide(getExeDirUtf8()));
    fs::path p(utf8ToWide(absPathUtf8));
    fs::path rel = fs::relative(p, base, ec);
    if (!ec && !rel.empty()) {
        std::string s = wideToUtf8(rel.wstring());
        if (s.rfind("..", 0) != 0) {
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        }
    }
    std::string s = absPathUtf8;
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

std::wstring upperCodeW(const std::string& c) {
    std::string u = c;
    for (char& ch : u) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return utf8ToWide(u);
}

std::wstring localizeStageText(UiLang lang, const std::string& raw) {
    std::string low = toLowerAscii(raw);
    if (low.find("extract") != std::string::npos) return trW(lang, StrId::DictStageExtracting);
    if (low.find("index") != std::string::npos || low.find("build") != std::string::npos ||
        low.find("pack") != std::string::npos) {
        return trW(lang, StrId::DictStageIndexing);
    }
    if (low.find("download") != std::string::npos) return trW(lang, StrId::DictStageDownloading);
    return utf8ToWide(raw);
}

} // namespace

DictCatalogDialog::~DictCatalogDialog() {
    if (mailbox_) {
        mailbox_->cancelled.store(true, std::memory_order_release);
        mailbox_->hwnd.store(nullptr, std::memory_order_release);
        mailbox_.reset();
    }
    close();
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
    uiLang_ = uiLang;
    downloader_ = downloader;
    existingDicts_ = existingDictPaths;
    onDictAdded_ = std::move(onDictAdded);
    onClosed_ = std::move(onClosed);

    fullCatalog_ = getOfficialDictCatalog();
    sourceFilter_ = toLowerAscii(trimAscii(initialSourceLang));
    targetFilter_ = toLowerAscii(trimAscii(initialTargetLang));
    if (sourceFilter_ == "all") sourceFilter_.clear();
    if (targetFilter_ == "all") targetFilter_.clear();
    searchQuery_.clear();
    noticeText_.clear();
    noticeKind_ = 0;
    scrollY_ = 0.0f;
    activeDrop_ = DropKind::None;
    catalogLoading_ = true;
    liveCatalogLoaded_ = false;
    dlSnap_ = downloader_ ? downloader_->downloadState() : DictDownloadSnapshot{};

    // If the initial pair happens to have 0 curated entries (e.g. TR -> ZH), keep target as All
    // initially or show the filtered view cleanly once live catalog arrives.
    rebuildFilteredList();

    mailbox_ = std::make_shared<Mailbox>();
    std::wstring dlgTitle = trW(uiLang_, StrId::DlgDictTitle);
    bool ok = createModalWindow(hInst, owner,
                                L"HoverDict_DictCatalogDlg",
                                dlgTitle.c_str(),
                                716.0f, 598.0f, dark, uiLang_);
    if (ok && mailbox_) {
        mailbox_->hwnd.store(hwnd_, std::memory_order_release);
        if (downloader_) {
            auto mb = mailbox_;
            downloader_->setProgressObserver([mb](const DictDownloadSnapshot& snap) {
                if (!mb || mb->cancelled.load(std::memory_order_acquire)) return;
                AsyncMsg m;
                m.type = AsyncMsg::Type::DownloadUpdate;
                m.ok = snap.ok;
                m.dlSnap = snap;
                {
                    std::lock_guard<std::mutex> lock(mb->mu);
                    if (!mb->items.empty() && mb->items.back().type == AsyncMsg::Type::DownloadUpdate &&
                        mb->items.back().dlSnap.active && snap.active) {
                        mb->items.back() = std::move(m);
                    } else {
                        mb->items.push_back(std::move(m));
                    }
                }
                HWND h = mb->hwnd.load(std::memory_order_acquire);
                if (h) PostMessageW(h, WM_APP_MODAL_DIALOG_ASYNC, 0, 0);
            });
        }
        startLiveCatalogFetch();
    }
    return ok;
}

void DictCatalogDialog::startLiveCatalogFetch() {
    auto mb = mailbox_;
    if (!mb) return;
    std::thread([mb]() {
        std::vector<OfficialDictSpec> merged;
        std::string err;
        bool ok = fetchLiveFreeDictCatalog(merged, err, &mb->cancelled);
        if (mb->cancelled.load(std::memory_order_acquire)) return;
        AsyncMsg m;
        m.type = AsyncMsg::Type::CatalogLoaded;
        m.ok = ok;
        m.catalog = std::move(merged);
        {
            std::lock_guard<std::mutex> lock(mb->mu);
            mb->items.push_back(std::move(m));
        }
        HWND h = mb->hwnd.load(std::memory_order_acquire);
        if (h) PostMessageW(h, WM_APP_MODAL_DIALOG_ASYNC, 0, 0);
    }).detach();
}

bool DictCatalogDialog::isSpecInstalled(const OfficialDictSpec& spec) const {
    if (downloader_ && !downloader_->findInstalledPath(spec).empty()) return true;
    std::string hintLow = toLowerAscii(spec.installedHintRelPath);
    for (const auto& d : existingDicts_) {
        std::string dn = toLowerAscii(d);
        std::replace(dn.begin(), dn.end(), '\\', '/');
        if (!hintLow.empty() && dn.find(hintLow) != std::string::npos) return true;
    }
    return false;
}

void DictCatalogDialog::rebuildFilteredList() {
    filtered_ = filterDictCatalog(fullCatalog_, sourceFilter_, targetFilter_, searchQuery_);
    scrollY_ = 0.0f;
}

void DictCatalogDialog::onCreateControls() {
    std::wstring cue = trW(uiLang_, StrId::DlgDictSearchCue);
    edSearch_ = makeEdit(4601, 0, cue.c_str());
}

void DictCatalogDialog::onDestroyControls() {
    if (downloader_) {
        downloader_->setProgressObserver(nullptr);
    }
    if (mailbox_) {
        mailbox_->cancelled.store(true, std::memory_order_release);
        mailbox_->hwnd.store(nullptr, std::memory_order_release);
        mailbox_.reset();
    }
    cleanupEditSubclasses({ edSearch_ });
    edSearch_ = nullptr;
}

void DictCatalogDialog::onComputeLayout() {
    if (!hwnd_) return;
    UINT dpi = GetDpiForWindow(hwnd_);
    dpiScale_ = std::max(1.0f, static_cast<float>(dpi ? dpi : 96) / 96.0f);

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    clientW_ = static_cast<float>(rc.right - rc.left) / dpiScale_;
    clientH_ = static_cast<float>(rc.bottom - rc.top) / dpiScale_;

    targets_.clear();
    rows_.clear();
    auto addT = [&](int k, const RectF& r, int idx = -1) { targets_.push_back({ k, idx, r }); };

    const float padX = 22.0f;
    ui::VStack page(padX, 14.0f, clientW_ - padX * 2.0f, 14.0f);

    // Header subtitle + catalog count badge row
    rHeaderRow_ = page.take(24.0f);

    // Filter Card (Source picker <-> Target picker + Search input)
    {
        ui::CardBuilder card(page, 18.0f, 16.0f, 12.0f);
        auto& body = card.body();

        float pickFieldH = ui::labeledFieldHeight(ui::kInputH);
        RectF row1 = body.take(pickFieldH);
        const float swapW = 36.0f;
        const float gap = 12.0f;
        float pickW = std::floor((row1.width() - swapW - gap * 2.0f) * 0.5f);
        RectF srcSlot{ row1.left, row1.top, row1.left + pickW, row1.bottom };
        RectF tgtSlot{ row1.left + pickW + gap + swapW + gap, row1.top, row1.right, row1.bottom };
        fSourcePicker_ = ui::makeLabeledField(srcSlot, ui::kInputH);
        fTargetPicker_ = ui::makeLabeledField(tgtSlot, ui::kInputH);
        rSourcePicker_ = fSourcePicker_.control;
        rTargetPicker_ = fTargetPicker_.control;
        rSwapBtn_ = { rSourcePicker_.right + gap, rSourcePicker_.top,
                      rSourcePicker_.right + gap + swapW, rSourcePicker_.bottom };
        addT(DACT_SOURCE_DROP, rSourcePicker_);
        addT(DACT_SWAP_LANGS,  rSwapBtn_);
        addT(DACT_TARGET_DROP, rTargetPicker_);

        RectF row2 = body.take(ui::kControlH);
        ui::HStack sRow(row2, 10.0f);
        float showAllW = measureBtnW(trW(uiLang_, StrId::DlgDictShowAllBtn), 92.0f, 14.0f);
        rShowAllBtn_ = sRow.takeRight(showAllW, ui::kControlH);
        rEdSearch_ = sRow.takeRemaining(ui::kControlH);
        addT(DACT_SHOW_ALL, rShowAllBtn_);

        rFilterCard_ = card.finish();
    }

    // Scrollable dictionary list viewport
    float footTop = clientH_ - kModalDlgFooterH;
    rListView_ = { padX, page.bottom() + 14.0f, clientW_ - padX, footTop - 12.0f };

    float viewH = std::max(60.0f, rListView_.height());
    if (filtered_.empty()) {
        listContentH_ = viewH;
        maxScrollY_ = 0.0f;
        scrollY_ = 0.0f;
        float bw = measureBtnW(trW(uiLang_, StrId::DlgDictShowAllBtn), 118.0f, 16.0f);
        float cx = (rListView_.left + rListView_.right) * 0.5f;
        float by = rListView_.top + viewH * 0.5f + 26.0f;
        addT(DACT_SHOW_ALL, { cx - bw * 0.5f, by, cx + bw * 0.5f, by + 30.0f });
    } else {
        float totalH = static_cast<float>(filtered_.size()) * (kRowH + kRowGap) - kRowGap + 4.0f;
        listContentH_ = totalH;
        maxScrollY_ = std::max(0.0f, listContentH_ - viewH);
        scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_));

        float sbReserve = (maxScrollY_ > 1.0f) ? 10.0f : 0.0f;
        float actionBtnW = std::max({
            measureBtnW(trW(uiLang_, StrId::Download), 98.0f, 14.0f),
            measureBtnW(trW(uiLang_, StrId::Cancel), 84.0f, 14.0f)
        });
        float ry = rListView_.top + 2.0f - scrollY_;
        for (int i = 0; i < static_cast<int>(filtered_.size()); ++i) {
            const auto& spec = filtered_[i];
            RectF rr{ rListView_.left, ry, rListView_.right - sbReserve, ry + kRowH };
            RowLayout rl;
            rl.filteredIdx = i;
            rl.rowRect = rr;
            rl.isDownloading = (dlSnap_.active && dlSnap_.dictId == spec.id);
            rl.isInstalled = isSpecInstalled(spec);

            RectF inner = ui::insetRect(rr, 14.0f, 0.0f);
            ui::HStack rh(inner, 14.0f);
            rl.btnRect = rh.takeRight(actionBtnW, 30.0f, ui::VAlign::Center);
            if (rl.isDownloading) {
                rl.barRect = { inner.left, rr.bottom - 14.0f, rl.btnRect.left - 14.0f, rr.bottom - 7.0f };
            }

            if (rr.bottom > rListView_.top && rr.top < rListView_.bottom) {
                RectF clippedBtn = rl.btnRect;
                clippedBtn.top = std::max(clippedBtn.top, rListView_.top);
                clippedBtn.bottom = std::min(clippedBtn.bottom, rListView_.bottom);
                if (clippedBtn.bottom > clippedBtn.top) {
                    if (rl.isDownloading) addT(DACT_CANCEL_ROW, clippedBtn, i);
                    else if (!rl.isInstalled) addT(DACT_DOWNLOAD_ROW, clippedBtn, i);
                }
            }

            rows_.push_back(rl);
            ry += kRowH + kRowGap;
        }
    }

    // Footer buttons via HStack
    ui::HStack foot({ padX, footTop, clientW_ - padX, clientH_ }, 12.0f);
    float importW = measureBtnW(trW(uiLang_, StrId::DlgDictImportLocalBtn), 136.0f, 16.0f);
    float doneW = measureBtnW(trW(uiLang_, StrId::Done), 92.0f, 18.0f);
    addT(DACT_IMPORT_LOCAL, foot.takeLeft(importW, ui::kButtonLgH, ui::VAlign::Center));
    addT(DACT_DONE,         foot.takeRight(doneW, ui::kButtonLgH, ui::VAlign::Center));
    rFooterNotice_ = foot.takeRemaining();
}

void DictCatalogDialog::onPositionEdits() {
    ensureEditFont();
    bool dropCoversSearch = (activeDrop_ != DropKind::None && ui::rectsOverlap(rEdSearch_, dropRect_));
    placeEdit(edSearch_, rEdSearch_, !dropCoversSearch, true);
}

void DictCatalogDialog::onRender(const ui::UiPainter& p) {
    // Header subtitle + catalog count badge optically centered on shared row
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
    std::wstring srcLbl = trW(uiLang_, StrId::DlgDictSourceLang);
    std::wstring tgtLbl = trW(uiLang_, StrId::DlgDictTargetLang);
    p.drawLabeledPicker(fSourcePicker_, srcLbl.c_str(),
                        localizedDictLanguageName(uiLang_, sourceFilter_), L"",
                        activeDrop_ == DropKind::Source, isTargetHovered(DACT_SOURCE_DROP));
    p.drawSecondaryBtn(rSwapBtn_, L"\x21C4", isTargetHovered(DACT_SWAP_LANGS));
    p.drawLabeledPicker(fTargetPicker_, tgtLbl.c_str(),
                        localizedDictLanguageName(uiLang_, targetFilter_), L"",
                        activeDrop_ == DropKind::Target, isTargetHovered(DACT_TARGET_DROP));

    p.drawInputFrame(rEdSearch_, edSearch_, nullptr);
    bool anyFilter = (!sourceFilter_.empty() || !targetFilter_.empty() || !searchQuery_.empty());
    p.drawSecondaryBtn(rShowAllBtn_, trW(uiLang_, StrId::DlgDictShowAllBtn),
                       anyFilter && isTargetHovered(DACT_SHOW_ALL), anyFilter);

    // Dictionary list area
    p.rt->PushAxisAlignedClip(
        D2D1::RectF(rListView_.left, rListView_.top, rListView_.right, rListView_.bottom),
        D2D1_ANTIALIAS_MODE_ALIASED);

    if (filtered_.empty()) {
        float midY = rListView_.top + rListView_.height() * 0.5f;
        p.drawCentered(trW(uiLang_, StrId::DlgDictEmptyTitle), ui::text::body(true),
                       { rListView_.left + 20.0f, midY - 46.0f, rListView_.right - 20.0f, midY - 22.0f },
                       p.br.primary.Get());
        p.drawCentered(trW(uiLang_, StrId::DlgDictEmptyHint), ui::text::captionWrap(),
                       { rListView_.left + 32.0f, midY - 20.0f, rListView_.right - 32.0f, midY + 20.0f },
                       p.br.muted.Get());
        for (const auto& t : targets_) {
            if (t.kind == DACT_SHOW_ALL && t.rect.top >= rListView_.top) {
                p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::DlgDictShowAllBtn), isTargetHovered(DACT_SHOW_ALL));
            }
        }
    } else {
        for (const auto& rl : rows_) {
            if (rl.rowRect.bottom < rListView_.top || rl.rowRect.top > rListView_.bottom) continue;
            const auto& spec = filtered_[rl.filteredIdx];

            D2D1_ROUNDED_RECT rrr = D2D1::RoundedRect(
                D2D1::RectF(rl.rowRect.left, rl.rowRect.top, rl.rowRect.right, rl.rowRect.bottom),
                ui::kRadiusInset, ui::kRadiusInset);
            p.rt->FillRoundedRectangle(rrr, rl.isDownloading ? p.br.accentSoft.Get() : p.br.surface.Get());
            p.rt->DrawRoundedRectangle(rrr, rl.isDownloading ? p.br.accentBd.Get() : p.br.border.Get(), 1.0f);

            RectF inner = ui::insetRect(rl.rowRect, 14.0f, 10.0f);
            float textRight = rl.btnRect.left - 14.0f;
            RectF leftArea{ inner.left, inner.top, textRight, inner.bottom };
            ui::TwoLineSlot lines = ui::layoutTwoLines(leftArea, 20.0f, 16.0f, 5.0f);
            float line1Mid = (lines.line1.top + lines.line1.bottom) * 0.5f;
            float rowMid = (rl.rowRect.top + rl.rowRect.bottom) * 0.5f;

            // Line 1: [EN -> ZH/EN] badge + Name + [meta pill], all optically aligned on line1Mid!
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
            p.drawVCentered(nameW, ui::text::body(true),
                            { nameX, lines.line1.top, nameX + nameWpx + 2.0f, lines.line1.bottom }, p.br.primary.Get());

            float pillX = nameX + nameWpx + 8.0f;
            if (pillX + metaW <= lines.line1.right) {
                p.drawPillCenteredY(pillX, line1Mid, meta, p.br.ctrl.Get(), p.br.border.Get(), p.br.muted.Get());
            }

            if (rl.isDownloading) {
                float pct = (dlSnap_.totalBytes > 0)
                    ? static_cast<float>(static_cast<double>(dlSnap_.downloadedBytes) / static_cast<double>(dlSnap_.totalBytes))
                    : 0.1f;
                std::wstring st = localizeStageText(uiLang_, dlSnap_.stageText) + L" " +
                                  std::to_wstring(static_cast<int>(std::round(pct * 100.0f))) + L"%";
                std::wstring spd = ui::formatSpeed(dlSnap_.bytesPerSec);
                if (!spd.empty()) st += L" \x00B7 " + spd;
                p.drawVCentered(st, ui::text::caption(), lines.line2, p.br.accentTxt.Get());
                p.drawProgressBar(rl.barRect, pct);
                p.drawSecondaryBtn(rl.btnRect, trW(uiLang_, StrId::Cancel),
                                   isTargetHovered(DACT_CANCEL_ROW, rl.filteredIdx), true, true);
            } else if (rl.isInstalled) {
                p.drawVCentered(localizedDictSummary(uiLang_, spec.id, spec.approxHeadwords, spec.summary),
                                ui::text::caption(), lines.line2, p.br.muted.Get());
                std::wstring badge = trW(uiLang_, StrId::SetDictInstalledBadge);
                float bw = p.measureBadgeW(badge);
                p.drawPillCenteredY(rl.btnRect.right - bw, rowMid, badge,
                                    p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
            } else {
                p.drawVCentered(localizedDictSummary(uiLang_, spec.id, spec.approxHeadwords, spec.summary),
                                ui::text::caption(), lines.line2, p.br.muted.Get());
                bool busy = dlSnap_.active;
                bool hov = !busy && isTargetHovered(DACT_DOWNLOAD_ROW, rl.filteredIdx);
                p.drawPrimaryBtn(rl.btnRect, busy ? trW(uiLang_, StrId::Busy) : trW(uiLang_, StrId::Download), hov, !busy);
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
                ID2D1Brush* nb = (noticeKind_ == 2) ? p.br.success.Get()
                               : ((noticeKind_ == 3) ? p.br.warning.Get() : p.br.accentTxt.Get());
                p.drawVCentered(noticeText_, ui::text::caption(), rFooterNotice_, nb);
            }
        } else if (t.kind == DACT_DONE) {
            p.drawPrimaryBtn(t.rect, trW(uiLang_, StrId::Done), isTargetHovered(DACT_DONE));
        }
    }

    renderDropOverlay(p);
}

void DictCatalogDialog::openDrop(DropKind kind, const RectF& anchor) {
    if (activeDrop_ == kind) { closeDrop(); return; }
    dropOpts_.clear();
    dropHoverIdx_ = -1;

    const std::string& curVal = (kind == DropKind::Source) ? sourceFilter_ : targetFilter_;
    dropOpts_.push_back({ "", trW(uiLang_, StrId::DlgDictAllLanguages), curVal.empty() });

    std::vector<std::string> codes = collectDictCatalogLanguages(fullCatalog_, kind == DropKind::Source);
    for (const auto& code : codes) {
        dropOpts_.push_back({ code, localizedDictLanguageName(uiLang_, code), code == curVal });
    }

    float fullH = static_cast<float>(dropOpts_.size()) * kDropItemH + 10.0f;
    float dropH = std::min(290.0f, fullH);
    dropScrollY_ = 0.0f;
    dropMaxScrollY_ = std::max(0.0f, fullH - dropH);
    float dropW = std::max(anchor.width(), 220.0f);
    float left = anchor.left;
    if (left + dropW > clientW_ - 14.0f) left = std::max(14.0f, clientW_ - 14.0f - dropW);
    float top = anchor.bottom + 4.0f;
    dropRect_ = { left, top, left + dropW, top + dropH };
    activeDrop_ = kind;
    onPositionEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void DictCatalogDialog::closeDrop() {
    if (activeDrop_ == DropKind::None) return;
    activeDrop_ = DropKind::None;
    dropHoverIdx_ = -1;
    onPositionEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void DictCatalogDialog::pickDropItem(int idx) {
    if (idx < 0 || idx >= static_cast<int>(dropOpts_.size())) { closeDrop(); return; }
    if (activeDrop_ == DropKind::Source) {
        sourceFilter_ = dropOpts_[idx].code;
    } else if (activeDrop_ == DropKind::Target) {
        targetFilter_ = dropOpts_[idx].code;
    }
    closeDrop();
    rebuildFilteredList();
    onComputeLayout();
    onPositionEdits();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void DictCatalogDialog::renderDropOverlay(const ui::UiPainter& p) const {
    if (activeDrop_ == DropKind::None || dropOpts_.empty()) return;

    ComPtr<ID2D1SolidColorBrush> shBr;
    p.rt->CreateSolidColorBrush(ui::withAlpha(p.pal.shadowColor, 0.50f), &shBr);
    p.rt->FillRoundedRectangle(D2D1::RoundedRect(
        D2D1::RectF(dropRect_.left - 3.0f, dropRect_.top - 1.0f, dropRect_.right + 3.0f, dropRect_.bottom + 6.0f),
        ui::kRadiusInset + 2.0f, ui::kRadiusInset + 2.0f), shBr.Get());

    D2D1_ROUNDED_RECT drr = D2D1::RoundedRect(
        D2D1::RectF(dropRect_.left, dropRect_.top, dropRect_.right, dropRect_.bottom), ui::kRadiusInset, ui::kRadiusInset);
    p.rt->FillRoundedRectangle(drr, p.br.surface.Get());
    p.rt->DrawRoundedRectangle(drr, p.br.border.Get(), 1.0f);

    p.rt->PushAxisAlignedClip(
        D2D1::RectF(dropRect_.left + 2.0f, dropRect_.top + 3.0f, dropRect_.right - 2.0f, dropRect_.bottom - 3.0f),
        D2D1_ANTIALIAS_MODE_ALIASED);
    float iy = dropRect_.top + 5.0f - dropScrollY_;
    for (int i = 0; i < static_cast<int>(dropOpts_.size()); ++i) {
        const auto& it = dropOpts_[i];
        RectF ir{ dropRect_.left + 5.0f, iy, dropRect_.right - (dropMaxScrollY_ > 1.0f ? 12.0f : 5.0f), iy + kDropItemH };
        if (ir.bottom < dropRect_.top || ir.top > dropRect_.bottom) {
            iy += kDropItemH;
            continue;
        }
        bool hov = (i == dropHoverIdx_);
        if (it.selected || hov) {
            p.rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ir.left, ir.top, ir.right, ir.bottom), 6.0f, 6.0f),
                                       it.selected ? p.br.accentSoft.Get() : p.br.ctrlHover.Get());
        }
        p.drawVCentered(it.label, ui::text::kDropdownItem(it.selected), { ir.left + 10.0f, ir.top, ir.right - 24.0f, ir.bottom },
                        it.selected ? p.br.accentTxt.Get() : p.br.primary.Get());
        if (it.selected) {
            float cx = ir.right - 14.0f, cy = (ir.top + ir.bottom) * 0.5f;
            p.rt->DrawLine(D2D1::Point2F(cx - 4.0f, cy), D2D1::Point2F(cx - 1.0f, cy + 3.0f), p.br.accent.Get(), 1.7f);
            p.rt->DrawLine(D2D1::Point2F(cx - 1.0f, cy + 3.0f), D2D1::Point2F(cx + 4.5f, cy - 3.5f), p.br.accent.Get(), 1.7f);
        }
        iy += kDropItemH;
    }
    p.rt->PopAxisAlignedClip();

    if (dropMaxScrollY_ > 1.0f) {
        float trackTop = dropRect_.top + 6.0f;
        float trackH = std::max(24.0f, dropRect_.height() - 12.0f);
        float fullH = dropRect_.height() + dropMaxScrollY_;
        float thumbH = std::max(24.0f, trackH * (dropRect_.height() / fullH));
        float thumbY = trackTop + (dropScrollY_ / dropMaxScrollY_) * (trackH - thumbH);
        ComPtr<ID2D1SolidColorBrush> sbBr;
        p.rt->CreateSolidColorBrush(p.pal.scrollThumb, &sbBr);
        p.rt->FillRoundedRectangle(D2D1::RoundedRect(
            D2D1::RectF(dropRect_.right - 7.5f, thumbY, dropRect_.right - 3.5f, thumbY + thumbH), 2.0f, 2.0f), sbBr.Get());
    }
}

void DictCatalogDialog::onClickTarget(const ClickTarget& ct) {
    switch (ct.kind) {
        case DACT_SOURCE_DROP:
            openDrop(DropKind::Source, rSourcePicker_);
            break;
        case DACT_TARGET_DROP:
            openDrop(DropKind::Target, rTargetPicker_);
            break;
        case DACT_SWAP_LANGS:
            std::swap(sourceFilter_, targetFilter_);
            closeDrop();
            rebuildFilteredList();
            onComputeLayout();
            onPositionEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        case DACT_SHOW_ALL:
            sourceFilter_.clear();
            targetFilter_.clear();
            searchQuery_.clear();
            if (edSearch_) ui::setEditTextUtf8(edSearch_, "");
            closeDrop();
            rebuildFilteredList();
            onComputeLayout();
            onPositionEdits();
            InvalidateRect(hwnd_, nullptr, FALSE);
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
            std::wstring bt = trW(uiLang_, StrId::BrowseTitleDict);
            std::string p = ui::browseForFile(
                hwnd_,
                L"Dictionaries (*.hdict;*.ifo;*.mdx)\0*.hdict;*.ifo;*.mdx\0All Files (*.*)\0*.*\0",
                bt.c_str());
            if (!p.empty()) {
                std::string stored = toStoredDictPath(p);
                existingDicts_.push_back(stored);
                if (onDictAdded_) onDictAdded_(stored);
                noticeText_ = L"\x2713 " + utf8ToWide(stored);
                noticeKind_ = 2;
                onComputeLayout();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }
        case DACT_DONE:
            close();
            break;
        default:
            break;
    }
}

bool DictCatalogDialog::onClickEditFrame(float x, float y) {
    if (!rEdSearch_.empty() && edSearch_ && IsWindowVisible(edSearch_) && rEdSearch_.contains(x, y)) {
        SetFocus(edSearch_);
        return true;
    }
    return false;
}

void DictCatalogDialog::onEditChanged(HWND editHwnd) {
    if (editHwnd != edSearch_) return;
    searchQuery_ = ui::getEditTextUtf8(edSearch_);
    rebuildFilteredList();
    onComputeLayout();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void DictCatalogDialog::onMouseWheel(int delta) {
    if (activeDrop_ != DropKind::None) {
        if (dropMaxScrollY_ > 0.5f) {
            dropScrollY_ = std::max(0.0f, std::min(dropMaxScrollY_, dropScrollY_ - delta * (36.0f / 120.0f)));
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }
    if (maxScrollY_ > 0.5f) {
        scrollY_ = std::max(0.0f, std::min(maxScrollY_, scrollY_ - delta * (48.0f / 120.0f)));
        onComputeLayout();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool DictCatalogDialog::onOverlayMouseMove(float x, float y) {
    if (activeDrop_ == DropKind::None) return false;
    int next = -1;
    if (dropRect_.contains(x, y)) {
        int idx = static_cast<int>((y + dropScrollY_ - (dropRect_.top + 5.0f)) / kDropItemH);
        if (idx >= 0 && idx < static_cast<int>(dropOpts_.size())) next = idx;
    }
    if (next != dropHoverIdx_) {
        dropHoverIdx_ = next;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
}

bool DictCatalogDialog::onOverlayClick(float x, float y) {
    if (activeDrop_ == DropKind::None) return false;
    if (dropRect_.contains(x, y)) {
        int idx = static_cast<int>((y + dropScrollY_ - (dropRect_.top + 5.0f)) / kDropItemH);
        pickDropItem(idx);
    } else {
        closeDrop();
    }
    return true;
}

bool DictCatalogDialog::onEscapeKey() {
    if (activeDrop_ != DropKind::None) {
        closeDrop();
        return true;
    }
    return false;
}

void DictCatalogDialog::onAsyncWake() {
    if (!mailbox_) return;
    std::deque<AsyncMsg> batch;
    {
        std::lock_guard<std::mutex> lock(mailbox_->mu);
        batch.swap(mailbox_->items);
    }
    bool needLayout = false;
    for (auto& m : batch) {
        if (m.type == AsyncMsg::Type::CatalogLoaded) {
            catalogLoading_ = false;
            if (!m.catalog.empty()) {
                fullCatalog_ = std::move(m.catalog);
                liveCatalogLoaded_ = m.ok;
                rebuildFilteredList();
            }
            needLayout = true;
        } else if (m.type == AsyncMsg::Type::DownloadUpdate) {
            bool wasActive = dlSnap_.active;
            dlSnap_ = m.dlSnap;
            if (wasActive && !dlSnap_.active && dlSnap_.finished) {
                if (dlSnap_.ok && !dlSnap_.installedPath.empty()) {
                    existingDicts_.push_back(dlSnap_.installedPath);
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
    if (!batch.empty() && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void DictCatalogDialog::onDialogClosed() {
    if (onClosed_) {
        auto cb = std::move(onClosed_);
        cb();
    }
}

} // namespace hoverdict
