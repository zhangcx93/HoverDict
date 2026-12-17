#include "ui/win/settings_window.h"
#include "ui/settings_presets.h"
#include "common/utf8.h"
#include "common/version.h"
#include "platform/platform.h"

#include <algorithm>
#include <cmath>

namespace hoverdict {

using namespace settings_ui;

namespace {

std::wstring formatUpdateStatusLine(UiLang lang, const UpdateSnapshot& s) {
    switch (s.phase) {
        case UpdatePhase::Checking:
            return trW(lang, StrId::SetAboutStatusChecking);
        case UpdatePhase::UpToDate:
            return trFmtW(lang, StrId::SetAboutStatusUpToDateFmt, utf8ToWide(s.installedVersion));
        case UpdatePhase::UpdateAvailable:
            if (s.canSelfUpdate && s.updatePkg.valid()) {
                std::wstring sz = s.updatePkg.sizeBytes > 0
                    ? utf8ToWide(formatBytesHuman(s.updatePkg.sizeBytes))
                    : L"minimal";
                return trFmtW(lang, StrId::SetAboutStatusAvailableFmt, utf8ToWide(s.latestVersion), sz);
            }
            return trFmtW(lang, StrId::SetAboutStatusAvailableFullFmt, utf8ToWide(s.latestVersion));
        case UpdatePhase::Downloading: {
            float pct = calcProgressFrac(s.downloadedBytes, s.totalBytes);
            std::wstring txt = trFmtW(lang, StrId::SetAboutStatusDownloadingFmt,
                                      utf8ToWide(s.latestVersion),
                                      std::to_wstring(static_cast<int>(std::round(pct * 100.0f))));
            std::wstring spd = ui::formatSpeed(s.bytesPerSec);
            if (!spd.empty()) txt += L" \x00B7 " + spd;
            return txt;
        }
        case UpdatePhase::Verifying:
            return trW(lang, StrId::SetAboutStatusVerifying);
        case UpdatePhase::Extracting:
            return trW(lang, StrId::SetAboutStatusExtracting);
        case UpdatePhase::ReadyToInstall:
            return trFmtW(lang, StrId::SetAboutStatusReadyFmt, utf8ToWide(s.latestVersion));
        case UpdatePhase::Error:
            return trFmtW(lang, StrId::SetAboutStatusErrorFmt, utf8ToWide(s.error));
        case UpdatePhase::Idle:
        default:
            return trW(lang, StrId::SetAboutStatusIdle);
    }
}

std::wstring primaryUpdateBtnLabel(UiLang lang, const UpdateSnapshot& s) {
    if (s.phase == UpdatePhase::ReadyToInstall) {
        return trW(lang, StrId::SetAboutBtnRestartApply);
    }
    if (s.phase == UpdatePhase::UpdateAvailable && s.canSelfUpdate && s.updatePkg.valid()) {
        if (s.updatePkg.sizeBytes > 0) {
            return trFmtW(lang, StrId::SetAboutBtnDownloadUpdateFmt,
                          utf8ToWide(s.latestVersion),
                          utf8ToWide(formatBytesHuman(s.updatePkg.sizeBytes)));
        }
        return trW(lang, StrId::SetAboutBtnDownloadUpdate);
    }
    return trW(lang, StrId::SetAboutBtnCheckUpdates);
}

int primaryUpdateActionKind(const UpdateSnapshot& s) {
    if (s.phase == UpdatePhase::ReadyToInstall) return ACT_ABOUT_RESTART_UPDATE;
    if (s.phase == UpdatePhase::UpdateAvailable && s.canSelfUpdate && s.updatePkg.valid()) {
        return ACT_ABOUT_DOWNLOAD_UPDATE;
    }
    return ACT_ABOUT_CHECK_UPDATES;
}

} // namespace

// =============================================================================
// Tab 4: About & Updates
// =============================================================================

float SettingsWindow::layoutAboutTab(const LayoutMetrics& m, float y) {
    ui::VStack page(m.cardLeft, y, m.cardW, kCardGap);

    // Card 1: Version, Update Check, Minimal Self-Update & Full Download
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        aboutLay_.secVer = card.addSectionHeader();
        auto& body = card.body();

        // App icon + Title/Version + Build/Platform metadata
        RectF hero = body.take(44.0f, 6.0f);
        aboutLay_.iconRect = { hero.left, hero.top + 2.0f, hero.left + 40.0f, hero.top + 42.0f };
        aboutLay_.titleRect = { hero.left + 52.0f, hero.top, hero.right, hero.top + 24.0f };
        aboutLay_.metaRect = { hero.left + 52.0f, hero.top + 24.0f, hero.right, hero.bottom };

        // Status banner or active download progress bar
        const bool isWorkingTransfer =
            (updateSnap_.phase == UpdatePhase::Downloading ||
             updateSnap_.phase == UpdatePhase::Verifying ||
             updateSnap_.phase == UpdatePhase::Extracting);
        if (isWorkingTransfer) {
            ui::HStack h(body.take(36.0f, ui::kSpaceMD), 12.0f);
            if (updateSnap_.phase == UpdatePhase::Downloading) {
                float cw = measureBtnW(StrId::Cancel, 84.0f, 14.0f);
                addTarget(ACT_ABOUT_CANCEL_UPDATE, h.takeRight(cw, ui::kControlH, ui::VAlign::Center), false);
            }
            aboutLay_.progressArea = h.takeRemaining();
        } else {
            std::wstring statusTxt = formatUpdateStatusLine(uiLang_, updateSnap_);
            float statusH = std::max(22.0f, std::ceil(surface_.measureTextH(statusTxt, ui::text::captionWrap(), body.width()) + 4.0f));
            aboutLay_.statusRect = body.take(statusH, ui::kSpaceMD);
        }

        // Action buttons row (Primary Check/Update/Restart + GitHub Releases)
        {
            const int primKind = primaryUpdateActionKind(updateSnap_);
            const std::wstring primLbl = primaryUpdateBtnLabel(uiLang_, updateSnap_);
            const std::wstring relLbl  = trW(uiLang_, StrId::SetAboutBtnReleasesPage);

            const float primW = measureBtnW(primLbl, 146.0f, 18.0f);
            const float relW  = measureBtnW(relLbl, 124.0f, 16.0f);
            const float gap = 10.0f;

            RectF row1 = body.take(ui::kButtonLgH, ui::kSpaceMD);
            float x = row1.left;
            if (!isWorkingTransfer) {
                addTarget(primKind, { x, row1.top, std::min(row1.right, x + primW), row1.bottom }, false);
                x += primW + gap;
            }
            if (x + relW <= row1.right + 1.0f) {
                addTarget(ACT_ABOUT_OPEN_RELEASES, { x, row1.top, std::min(row1.right, x + relW), row1.bottom }, false);
            } else {
                RectF row2 = body.take(ui::kButtonLgH, 8.0f);
                addTarget(ACT_ABOUT_OPEN_RELEASES, { row2.left, row2.top, std::min(row2.right, row2.left + relW), row2.bottom }, false);
            }
        }

        // Auto-check toggle
        addTarget(ACT_TOGGLE_AUTO_CHECK_UPDATES, body.take(44.0f, ui::kSpaceMD), false);

        aboutLay_.cardVer = card.finish();
    }

    // Card 2: Localized Changelog ("What's New")
    {
        ui::CardBuilder card(page, kCardPadX, kCardPadY, ui::kSpaceMD);
        aboutLay_.secLog = card.addSectionHeader();
        auto& body = card.body();

        std::string notesUtf8 = formatLocalizedChangelogUtf8(updateSnap_.changelogs, uiLang_);
        aboutLay_.changelogText = notesUtf8.empty()
            ? trW(uiLang_, StrId::SetAboutChangelogEmpty)
            : utf8ToWide(notesUtf8);

        const float padX = 14.0f, padY = 12.0f;
        const float textW = std::max(120.0f, body.width() - padX * 2.0f);
        const float textH = std::max(56.0f, std::ceil(surface_.measureTextH(aboutLay_.changelogText, ui::text::bodyWrap(), textW) + 6.0f));
        aboutLay_.logBox = body.take(textH + padY * 2.0f, 6.0f);
        aboutLay_.logTextRect = {
            aboutLay_.logBox.left + padX, aboutLay_.logBox.top + padY,
            aboutLay_.logBox.right - padX, aboutLay_.logBox.bottom - padY
        };
        aboutLay_.cardLog = card.finish();
    }

    return page.bottom() + ui::kSpace2XL;
}

void SettingsWindow::renderAboutTab(const ui::UiPainter& p, const LayoutMetrics&) const {
    const auto& vinfo = appVersionInfo();

    // Card 1: Version & Updates
    p.drawCard(aboutLay_.cardVer, updateSnap_.updateAvailable || updateSnap_.readyToInstall);
    p.drawSectionLabel(aboutLay_.secVer, trW(uiLang_, StrId::SetSecAboutVersion),
                       updateSnap_.updateAvailable || updateSnap_.readyToInstall);

    ui::drawAppIcon(p.rt, aboutLay_.iconRect, dpiScale_, 1.0f);

    const std::wstring appName = L"HoverDict";
    p.drawVCentered(appName, ui::text::cardTitle(), aboutLay_.titleRect, p.br.primary.Get());
    float nameW = p.measureTextW(appName, ui::text::cardTitle(), 220.0f);
    std::wstring verBadge = L"v" + utf8ToWide(vinfo.version);
    float badgeMidY = (aboutLay_.titleRect.top + aboutLay_.titleRect.bottom) * 0.5f;
    float badgeW = p.drawPillCenteredY(aboutLay_.titleRect.left + nameW + 10.0f, badgeMidY, verBadge,
                                       p.br.accentSoft.Get(), p.br.accentBd.Get(), p.br.accentTxt.Get());
    if (updateSnap_.updateAvailable && !updateSnap_.latestVersion.empty()) {
        std::wstring newBadge = L"\x2192 v" + utf8ToWide(updateSnap_.latestVersion);
        p.drawPillCenteredY(aboutLay_.titleRect.left + nameW + 10.0f + badgeW + 6.0f, badgeMidY, newBadge,
                            p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
    }

    std::wstring meta = trFmtW(uiLang_, StrId::SetAboutBuildMetaFmt,
                               utf8ToWide(vinfo.version),
                               utf8ToWide(vinfo.gitCommit),
                               utf8ToWide(platformDisplayName(vinfo.platformId)));
    p.drawVCentered(meta, ui::text::caption(), aboutLay_.metaRect, p.br.muted.Get());

    const bool isWorkingTransfer =
        (updateSnap_.phase == UpdatePhase::Downloading ||
         updateSnap_.phase == UpdatePhase::Verifying ||
         updateSnap_.phase == UpdatePhase::Extracting);
    if (isWorkingTransfer) {
        float pct = (updateSnap_.phase == UpdatePhase::Downloading)
            ? calcProgressFrac(updateSnap_.downloadedBytes, updateSnap_.totalBytes, 0.08f)
            : 1.0f;
        ui::TwoLineSlot lines = ui::layoutTwoLines(aboutLay_.progressArea, 18.0f, 7.0f, 6.0f);
        p.drawVCentered(formatUpdateStatusLine(uiLang_, updateSnap_), ui::text::caption(), lines.line1, p.br.accentTxt.Get());
        p.drawProgressBar(lines.line2, pct);
    } else if (!aboutLay_.statusRect.empty()) {
        ID2D1Brush* stBr = p.br.muted.Get();
        if (updateSnap_.phase == UpdatePhase::UpToDate || updateSnap_.phase == UpdatePhase::ReadyToInstall) {
            stBr = p.br.success.Get();
        } else if (updateSnap_.phase == UpdatePhase::UpdateAvailable || updateSnap_.phase == UpdatePhase::Checking) {
            stBr = p.br.accentTxt.Get();
        } else if (updateSnap_.phase == UpdatePhase::Error) {
            stBr = p.br.warning.Get();
        }
        p.drawText(formatUpdateStatusLine(uiLang_, updateSnap_), ui::text::captionWrap(), aboutLay_.statusRect, stBr);
    }

    const int primKind = primaryUpdateActionKind(updateSnap_);
    const std::wstring primLbl = primaryUpdateBtnLabel(uiLang_, updateSnap_);
    const bool checkEnabled = (updateSnap_.phase != UpdatePhase::Checking && !updateSnap_.busy);
    for (const auto& t : targets_) {
        if (t.sticky) continue;
        if (t.kind == primKind) {
            p.drawPrimaryBtn(t.rect, primLbl, checkEnabled && isTargetHovered(t.kind), checkEnabled);
        } else if (t.kind == ACT_ABOUT_CANCEL_UPDATE) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::Cancel), isTargetHovered(t.kind), true, true);
        } else if (t.kind == ACT_ABOUT_OPEN_RELEASES) {
            p.drawSecondaryBtn(t.rect, trW(uiLang_, StrId::SetAboutBtnReleasesPage), isTargetHovered(t.kind));
        } else if (t.kind == ACT_TOGGLE_AUTO_CHECK_UPDATES) {
            p.drawToggle(t.rect, autoCheckUpdates_, isTargetHovered(t.kind),
                         trW(uiLang_, StrId::SetToggleAutoCheckUpdatesTitle),
                         trW(uiLang_, StrId::SetToggleAutoCheckUpdatesSub));
        }
    }

    // Card 2: Localized Changelog
    p.drawCard(aboutLay_.cardLog);
    p.drawSectionLabel(aboutLay_.secLog, trW(uiLang_, StrId::SetSecAboutChangelog));
    p.drawBox(aboutLay_.logBox, ui::kRadiusInset, p.br.inset.Get(), p.br.insetBorder.Get());
    p.drawText(aboutLay_.changelogText, ui::text::bodyWrap(), aboutLay_.logTextRect,
               updateSnap_.changelogs.empty() ? p.br.muted.Get() : p.br.primary.Get());
}

bool SettingsWindow::handleAboutAction(const ClickTarget& ct) {
    switch (ct.kind) {
        case ACT_ABOUT_CHECK_UPDATES:
            if (updateMgr_ && !updateMgr_->isBusy()) {
                updateMgr_->checkForUpdatesAsync(/*silentIfOffline=*/false);
                updateSnap_ = updateMgr_->snapshot();
                relayoutAndRepaint();
            }
            return true;
        case ACT_ABOUT_DOWNLOAD_UPDATE:
            if (updateMgr_ && !updateMgr_->isBusy()) {
                updateMgr_->startDownloadAndStageUpdate();
                updateSnap_ = updateMgr_->snapshot();
                relayoutAndRepaint();
            }
            return true;
        case ACT_ABOUT_CANCEL_UPDATE:
            if (updateMgr_) {
                updateMgr_->cancelActive();
            }
            return true;
        case ACT_ABOUT_RESTART_UPDATE:
            if (onApplyUpdateAndRestart_) {
                auto cb = onApplyUpdateAndRestart_;
                closeAllChildDialogs();
                DestroyWindow(hwnd_);
                cb();
            }
            return true;
        case ACT_ABOUT_OPEN_RELEASES:
            platform::openUrlInBrowser(!updateSnap_.releaseUrl.empty() ? updateSnap_.releaseUrl : appVersionInfo().releasesPageUrl);
            return true;
        case ACT_TOGGLE_AUTO_CHECK_UPDATES:
            autoCheckUpdates_ = !autoCheckUpdates_;
            footerNotice_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return true;
        default:
            return false;
    }
}

void SettingsWindow::rebindUpdateManagerObserver() {
    if (!updateMgr_) return;
    if (updateObsToken_ != 0) {
        updateMgr_->removeObserver(updateObsToken_);
        updateObsToken_ = 0;
    }
    if (!mailbox_) return;
    auto mb = mailbox_;
    updateObsToken_ = updateMgr_->addObserver([mb](const UpdateSnapshot& snap) {
        AsyncMsg m;
        m.type = AsyncMsg::Type::UpdateState;
        m.ok = (snap.phase != UpdatePhase::Error);
        m.updateSnap = snap;
        mb->postCoalesced(std::move(m), [&](const AsyncMsg& prev) {
            return prev.type == AsyncMsg::Type::UpdateState &&
                   prev.updateSnap.phase == UpdatePhase::Downloading &&
                   snap.phase == UpdatePhase::Downloading;
        });
    });
}

} // namespace hoverdict
