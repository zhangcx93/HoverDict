#include "ui/win/onboarding_window.h"
#include "ui/settings_presets.h"
#include "common/config.h"
#include "common/utf8.h"
#include "input/touchpad_gesture.h"

#include <algorithm>

namespace hoverdict {

namespace {

constexpr float kTitleBarH = ui::kTitleBarH;
constexpr float kStepperH = 52.0f;
constexpr float kFooterH = ui::kFooterH;
constexpr float kPadX = ui::kSpace3XL;

} // namespace

void OnboardingWindow::drawDownloadBanner(ui::VStack& page, const ui::UiPainter& p,
                                          bool active, bool finished, bool ok,
                                          const std::string& stageText, uint64_t downloaded, uint64_t total,
                                          double bps, float fallbackFrac, HitKind cancelHit) {
    if (!active && (stageText.empty() || !finished)) return;
    RectF banner = page.take(active ? 64.0f : 42.0f, 14.0f);
    p.drawCard(banner, active);
    RectF inner = ui::insetRect(banner, 14.0f, 10.0f);
    std::wstring st = utf8ToWide(stageText);
    if (active && total > 0) {
        int pct = static_cast<int>(std::min<uint64_t>(100, (downloaded * 100ULL) / total));
        st += L" " + std::to_wstring(pct) + L"% (" + ui::formatSpeed(bps) + L")";
    }
    ID2D1Brush* stBr = ok ? p.br.success.Get() : (active ? p.br.accentTxt.Get() : p.br.danger.Get());
    if (active) {
        ui::HStack topRow({ inner.left, inner.top, inner.right, inner.top + 26.0f }, 12.0f);
        RectF cancelR = topRow.takeRight(p.measureButtonW(trW(uiLang_, StrId::Cancel), 74.0f, 12.0f), 26.0f);
        p.drawVCentered(st, ui::text::body(true), topRow.takeRemaining(), stBr);
        p.drawSecondaryBtn(cancelR, trW(uiLang_, StrId::Cancel), isHov(cancelHit), true, true);
        hits_.push_back({ cancelR, cancelHit, -1, "", false });
        float frac = (total > 0) ? (static_cast<float>(downloaded) / static_cast<float>(total)) : fallbackFrac;
        p.drawProgressBar({ inner.left, inner.bottom - 8.0f, inner.right, inner.bottom }, frac);
    } else {
        p.drawVCentered(st, ui::text::body(true), inner, stBr);
    }
}

void OnboardingWindow::drawCatalogActionCard(ui::VStack& page, const ui::UiPainter& p,
                                             float cardH, float gapBefore, float dlBtnW,
                                             const std::wstring& nameW, const std::wstring& meta,
                                             const std::wstring& summary, bool installed,
                                             bool busy, bool thisBusy, bool primaryBtn,
                                             HitKind dlKind, int hitIdx, const std::string& itemId) {
    RectF card = page.take(cardH, gapBefore);
    p.drawCard(card, false);
    ui::HStack row(ui::insetRect(card, 16.0f, 10.0f), 14.0f);
    RectF rightSlot = row.takeRight(dlBtnW, 30.0f, ui::VAlign::Center);
    auto lines = ui::layoutTwoLines(row.takeRemaining(), 20.0f, 18.0f, 5.0f);
    float line1Mid = (lines.line1.top + lines.line1.bottom) * 0.5f;
    float rowMid = (card.top + card.bottom) * 0.5f;

    float metaW = p.measureBadgeW(meta);
    float maxNameW = std::max(80.0f, lines.line1.width() - metaW - 10.0f);
    float nameWpx = std::min(maxNameW, p.measureTextW(nameW, ui::text::body(true), maxNameW));
    p.drawVCentered(nameW, ui::text::body(true),
                    { lines.line1.left, lines.line1.top, lines.line1.left + nameWpx + 2.0f, lines.line1.bottom }, p.br.primary.Get());
    if (lines.line1.left + nameWpx + 8.0f + metaW <= lines.line1.right) {
        p.drawPillCenteredY(lines.line1.left + nameWpx + 8.0f, line1Mid, meta,
                            p.br.ctrl.Get(), p.br.border.Get(), p.br.muted.Get());
    }
    p.drawVCentered(summary, ui::text::caption(), lines.line2, p.br.muted.Get());

    if (installed) {
        std::wstring badge = std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Installed);
        p.drawPillCenteredY(rightSlot.right - p.measureBadgeW(badge), rowMid, badge,
                            p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
    } else {
        std::wstring btnTxt = trW(uiLang_, thisBusy ? StrId::Downloading : StrId::Download);
        bool hov = isHov(dlKind, hitIdx, itemId);
        if (primaryBtn) p.drawPrimaryBtn(rightSlot, btnTxt, hov, !busy);
        else p.drawSecondaryBtn(rightSlot, btnTxt, hov, !busy, false, true);
        if (!busy) hits_.push_back({ rightSlot, dlKind, hitIdx, itemId, false });
    }
}

void OnboardingWindow::renderStepLanguages(ui::VStack& page, const ui::UiPainter& p,
                                           float contentW, float bodyTop, float bodyBottom) {
    p.drawVCentered(trW(uiLang_, StrId::OnbStep1Title), ui::text::title(), page.take(22.0f), p.br.primary.Get());
    std::wstring sub1 = trW(uiLang_, StrId::OnbStep1Sub);
    p.drawText(sub1, ui::text::captionWrap(), page.take(std::max(18.0f, p.measureTextH(sub1, ui::text::captionWrap(), contentW)), 4.0f), p.br.sec.Get());

    // Source languages grid card
    {
        ui::CardBuilder card(page, 18.0f, 14.0f, 10.0f, 14.0f);
        auto& body = card.body();
        RectF hdrR = body.take(18.0f);
        const auto& sources = sourceLanguagePresets();
        float gridH = ui::Grid(body.x(), body.nextY(10.0f), body.width(), 4, 32.0f, 8.0f, 8.0f)
            .totalHeight(static_cast<int>(sources.size()));
        RectF gridR = body.take(gridH, 10.0f);
        std::wstring hint = trW(uiLang_, StrId::OnbStep1SourceHint);
        RectF hintR = body.take(std::max(16.0f, p.measureTextH(hint, ui::text::captionWrap(), body.width())), 10.0f);

        p.drawCard(card.finish());
        p.drawVCentered(trW(uiLang_, StrId::OnbStep1SourceLbl), ui::text::body(true), hdrR, p.br.primary.Get());
        ui::Grid grid(gridR.left, gridR.top, gridR.width(), 4, 32.0f, 8.0f, 8.0f);
        for (int i = 0; i < static_cast<int>(sources.size()); ++i) {
            RectF cr = grid.cell(i);
            bool sel = isSourceLangSelected(sources[i].code);
            bool hov = isHov(HitKind::SourceLangChip, i, sources[i].code);
            hits_.push_back({ cr, HitKind::SourceLangChip, i, sources[i].code, false });
            p.drawBox(cr, ui::kRadiusControl, sel ? p.br.accentSoft.Get() : (hov ? p.br.ctrlHover.Get() : p.br.ctrl.Get()),
                      sel ? p.br.accentBd.Get() : p.br.border.Get(), sel ? 1.15f : 0.9f);
            p.drawCentered(sel ? (std::wstring(L"\x2713 ") + sources[i].nativeLabel) : sources[i].nativeLabel,
                           ui::text::caption(sel), cr, sel ? p.br.accentTxt.Get() : p.br.primary.Get());
        }
        p.drawText(hint, ui::text::captionWrap(), hintR, p.br.muted.Get());
    }

    // Target language picker card
    {
        ui::CardBuilder card(page, 18.0f, 14.0f, 8.0f, 12.0f);
        auto& body = card.body();
        ui::LabeledField fTarget = ui::makeLabeledField(body.take(ui::labeledFieldHeight(ui::kInputH)), ui::kInputH);
        RectF hintR = body.take(16.0f, 8.0f);
        p.drawCard(card.finish());

        std::wstring curLabel = utf8ToWide(workingCfg_.targetLanguage);
        for (const auto& tp : targetLanguagePresets()) {
            if (toLowerAscii(tp.value) == toLowerAscii(workingCfg_.targetLanguage)) { curLabel = tp.label; break; }
        }
        p.drawLabeledPicker(fTarget, trW(uiLang_, StrId::OnbStep1TargetLbl), curLabel, L"",
                            targetDropOpen_, isHov(HitKind::TargetLangPicker));
        hits_.push_back({ fTarget.control, HitKind::TargetLangPicker, -1, "", false });

        const float effScrollY = scroll_.snappedDip(dpiScale_);
        float dropH = 220.0f, anchorBotWin = bodyTop + fTarget.control.bottom - effScrollY;
        float anchorTopWin = bodyTop + fTarget.control.top - effScrollY;
        float dropTop = anchorBotWin + 4.0f;
        if (dropTop + dropH > bodyBottom - 4.0f && anchorTopWin - 4.0f - dropH > bodyTop) dropTop = anchorTopWin - 4.0f - dropH;
        targetDropRect_ = { fTarget.control.left, dropTop, fTarget.control.right, dropTop + dropH };
        p.drawVCentered(trW(uiLang_, StrId::OnbStep1TargetHint), ui::text::caption(), hintR, p.br.muted.Get());
    }
}

void OnboardingWindow::renderStepDicts(ui::VStack& page, const ui::UiPainter& p, float contentW) {
    p.drawVCentered(trW(uiLang_, StrId::OnbStep2Title), ui::text::title(), page.take(22.0f), p.br.primary.Get());
    std::wstring sub2 = trW(uiLang_, StrId::OnbStep2Sub);
    p.drawText(sub2, ui::text::captionWrap(), page.take(std::max(18.0f, p.measureTextH(sub2, ui::text::captionWrap(), contentW)), 4.0f), p.br.sec.Get());

    drawDownloadBanner(page, p, dictDlSnap_.active, dictDlSnap_.finished, dictDlSnap_.ok,
                       dictDlSnap_.stageText, dictDlSnap_.downloadedBytes, dictDlSnap_.totalBytes,
                       dictDlSnap_.bytesPerSec, 0.15f, HitKind::DictCancelBtn);

    ui::HStack actRow(page.take(ui::kControlH, 14.0f), 10.0f);
    std::wstring browseLbl = trW(uiLang_, StrId::OnbStep2BrowseAllBtn), importLbl = trW(uiLang_, StrId::OnbStep2ImportBtn);
    RectF browseR = actRow.takeLeft(p.measureButtonW(browseLbl, 180.0f, 18.0f), ui::kControlH);
    RectF importR = actRow.takeLeft(p.measureButtonW(importLbl, 140.0f, 16.0f), ui::kControlH);
    p.drawPrimaryBtn(browseR, browseLbl, isHov(HitKind::DictBrowseAllBtn), dictDownloader_ != nullptr);
    if (dictDownloader_) hits_.push_back({ browseR, HitKind::DictBrowseAllBtn, -1, "", false });
    p.drawSecondaryBtn(importR, importLbl, isHov(HitKind::DictImportBtn));
    hits_.push_back({ importR, HitKind::DictImportBtn, -1, "", false });

    p.drawSectionLabel(page.take(ui::kSectionH, 16.0f), trW(uiLang_, StrId::OnbStep2RecommendedTitle));
    auto recIds = recommendedDictIdsForConfig(workingCfg_.sourceLanguages, workingCfg_.targetLanguage);
    float dlBtnW = std::max(p.measureButtonW(trW(uiLang_, StrId::Download), 98.0f, 16.0f),
                            p.measureButtonW(trW(uiLang_, StrId::Downloading), 98.0f, 16.0f));
    for (size_t i = 0; i < std::min<size_t>(3, recIds.size()); ++i) {
        const auto* spec = findOfficialDictById(recIds[i]);
        if (!spec) continue;
        std::wstring meta = localizedDictWordsLabel(uiLang_, spec->approxHeadwords, spec->approxEntriesLabel) +
                            L" \x00B7 " + utf8ToWide(formatBytesHuman(spec->approxDownloadBytes));
        drawCatalogActionCard(page, p, 72.0f, i == 0 ? 8.0f : 10.0f, dlBtnW,
                              utf8ToWide(spec->displayName), meta,
                              localizedDictSummary(uiLang_, spec->id, spec->approxHeadwords, spec->summary),
                              isDictConfiguredOrInstalled(*spec), dictDlSnap_.active,
                              dictDlSnap_.active && dictDlSnap_.dictId == spec->id,
                              i == 0, HitKind::DictDownloadBtn, static_cast<int>(i), spec->id);
    }

    if (workingCfg_.dictionaries.empty()) {
        std::wstring tip = trW(uiLang_, StrId::OnbStep2NoDictTip);
        p.drawText(tip, ui::text::captionWrap(), page.take(std::max(18.0f, p.measureTextH(tip, ui::text::captionWrap(), contentW)), 10.0f), p.br.muted.Get());
    }
}

void OnboardingWindow::renderStepModels(ui::VStack& page, const ui::UiPainter& p, float contentW) {
    p.drawVCentered(trW(uiLang_, StrId::OnbStep3Title), ui::text::title(), page.take(22.0f), p.br.primary.Get());
    std::wstring sub3 = trW(uiLang_, StrId::OnbStep3Sub);
    p.drawText(sub3, ui::text::captionWrap(), page.take(std::max(18.0f, p.measureTextH(sub3, ui::text::captionWrap(), contentW)), 4.0f), p.br.sec.Get());

    // Quick Official Cloud API card (Gemini / Bailian / OpenAI — paste key only, zero model/endpoint typing!)
    {
        const bool cloudReady = (workingCfg_.ai.effectiveProvider() == AiProvider::CloudApi &&
                                 inferCloudApiMode(workingCfg_.ai) == cloudOfficialMode_ &&
                                 !trimAscii(workingCfg_.ai.cloudApiKey).empty());
        const std::wstring hintTxt = !cloudTestStatus_.empty()
            ? cloudTestStatus_
            : trW(uiLang_, settings_ui::officialCloudDescId(cloudOfficialMode_));

        ui::CardBuilder card(page, 16.0f, 12.0f, 8.0f, 12.0f);
        auto& body = card.body();
        RectF hdrR = body.take(22.0f);
        RectF segTrack = body.take(32.0f, 8.0f);
        auto seg = ui::layoutSegmented(segTrack, 3);

        ui::HStack keyRow(body.take(ui::kInputH, 8.0f), 10.0f);
        RectF testBtnR = keyRow.takeRight(p.measureButtonW(trW(uiLang_, StrId::SetBtnTestConn), 112.0f, 14.0f), ui::kInputH);
        cloudKeyFieldRect_ = keyRow.takeRemaining(ui::kInputH);

        float hintH = std::max(16.0f, p.measureTextH(hintTxt, ui::text::captionWrap(), body.width()));
        RectF hintR = body.take(hintH, 6.0f);

        p.drawCard(card.finish(), cloudReady);

        // Header + ACTIVE pill when configured
        if (cloudReady) {
            std::wstring badge = std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Active);
            float bw = p.measureBadgeW(badge);
            p.drawPillCenteredY(hdrR.right - bw, (hdrR.top + hdrR.bottom) * 0.5f, badge,
                                p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
            hdrR.right = std::max(hdrR.left, hdrR.right - bw - 8.0f);
        }
        p.drawVCentered(trW(uiLang_, StrId::OnbCloudCardTitle), ui::text::body(true), hdrR, p.br.primary.Get());

        // 3-way Official Service Segmented Control: Gemini | Bailian | OpenAI
        const int selIdx = (cloudOfficialMode_ == CloudApiMode::GeminiOfficial) ? 0
                         : ((cloudOfficialMode_ == CloudApiMode::BailianOfficial) ? 1 : 2);
        p.drawSegmented(
            { { seg.items[0], isHov(HitKind::CloudModeGemini) },
              { seg.items[1], isHov(HitKind::CloudModeBailian) },
              { seg.items[2], isHov(HitKind::CloudModeOpenAi) } },
            selIdx,
            { trW(uiLang_, StrId::SetCloudModeGemini),
              trW(uiLang_, StrId::SetCloudModeBailian),
              trW(uiLang_, StrId::SetCloudModeOpenAi) });
        hits_.push_back({ seg.items[0], HitKind::CloudModeGemini, -1, "", false });
        hits_.push_back({ seg.items[1], HitKind::CloudModeBailian, -1, "", false });
        hits_.push_back({ seg.items[2], HitKind::CloudModeOpenAi, -1, "", false });

        // API Key Input Frame + Test Connection Button
        p.drawInputFrame(cloudKeyFieldRect_, edCloudKey_);
        p.drawSecondaryBtn(testBtnR, trW(uiLang_, StrId::SetBtnTestConn), isHov(HitKind::CloudTestBtn));
        hits_.push_back({ testBtnR, HitKind::CloudTestBtn, -1, "", false });

        ID2D1Brush* hintBr = !cloudTestStatus_.empty()
            ? settings_ui::noticeBrush(p, cloudTestStatusKind_) : p.br.muted.Get();
        p.drawText(hintTxt, ui::text::captionWrap(), hintR, hintBr);
    }

    drawDownloadBanner(page, p, modelDlSnap_.active, modelDlSnap_.finished, modelDlSnap_.ok,
                       modelDlSnap_.stageText, modelDlSnap_.downloadedBytes, modelDlSnap_.totalBytes,
                       modelDlSnap_.bytesPerSec, 0.08f, HitKind::ModelCancelBtn);

    if (!installedModels_.empty()) {
        p.drawSectionLabel(page.take(ui::kSectionH, 14.0f), trW(uiLang_, StrId::OnbStep3InstalledTitle));
        for (const auto& m : installedModels_) {
            if (!m.hasVision()) continue;
            RectF card = page.take(46.0f, 8.0f);
            p.drawCard(card, false);
            RectF inner = ui::insetRect(card, 16.0f, 0.0f);
            std::wstring badge = std::wstring(L"\x2713 ") + trW(uiLang_, StrId::Installed);
            float bw = p.measureBadgeW(badge);
            p.drawVCentered(utf8ToWide(m.displayName + " (" + formatBytesHuman(m.totalBytes) + ")"),
                            ui::text::body(true), { inner.left, inner.top, inner.right - bw - 10.0f, inner.bottom }, p.br.primary.Get());
            p.drawPillCenteredY(inner.right - bw, (card.top + card.bottom) * 0.5f, badge,
                                p.br.successSoft.Get(), p.br.successBd.Get(), p.br.success.Get());
        }
    }

    p.drawSectionLabel(page.take(ui::kSectionH, 14.0f), trW(uiLang_, StrId::OnbStep3RecommendedTitle));
    const auto& catalog = getOfficialModelCatalog();
    float dlBtnW = std::max(p.measureButtonW(trW(uiLang_, StrId::Download), 98.0f, 16.0f),
                            p.measureButtonW(trW(uiLang_, StrId::Downloading), 98.0f, 16.0f));
    int shown = 0;
    for (size_t i = 0; i < catalog.size() && shown < 3; ++i) {
        const auto& spec = catalog[i];
        if (spec.role != ModelRole::VisionAndTranslate) continue;
        std::wstring meta = utf8ToWide(formatBytesHuman(spec.approxStorageBytes) + " \xC2\xB7 " + spec.hardwareHint);
        drawCatalogActionCard(page, p, 74.0f, shown == 0 ? 8.0f : 10.0f, dlBtnW,
                              utf8ToWide(spec.displayName), meta,
                              localizedModelSummary(uiLang_, spec.id, spec.summary),
                              isModelInstalled(spec.id), modelDlSnap_.active,
                              modelDlSnap_.active && modelDlSnap_.modelId == spec.id,
                              shown == 0, HitKind::ModelDownloadBtn, static_cast<int>(i), spec.id);
        ++shown;
    }

    p.drawVCentered(trW(uiLang_, StrId::OnbStep3AltTitle), ui::text::caption(), page.take(18.0f, 14.0f), p.br.muted.Get());
    auto altCols = ui::splitColumns(page.take(ui::kButtonLgH, 6.0f), 2, 12.0f);
    p.drawSecondaryBtn(altCols[0], trW(uiLang_, StrId::OnbStep3UseCloudOrOllama), isHov(HitKind::ModelAltCloudBtn), true, false, openSettingsAfter_);
    p.drawSecondaryBtn(altCols[1], trW(uiLang_, StrId::OnbStep3UseOfflineOnly), isHov(HitKind::ModelAltOfflineBtn), true, false,
                       workingCfg_.ai.effectiveProvider() == AiProvider::Off);
    hits_.push_back({ altCols[0], HitKind::ModelAltCloudBtn, -1, "", false });
    hits_.push_back({ altCols[1], HitKind::ModelAltOfflineBtn, -1, "", false });
}

void OnboardingWindow::renderStepReady(ui::VStack& page, const ui::UiPainter& p) {
    p.drawVCentered(trW(uiLang_, StrId::OnbStep4Title), ui::text::title(), page.take(22.0f), p.br.primary.Get());
    p.drawVCentered(trW(uiLang_, StrId::OnbStep4Sub), ui::text::subtitle(), page.take(18.0f, 4.0f), p.br.sec.Get());

    const bool touchpadTapOn = hasTouchpad_ &&
        parseTouchpadLookupMode(workingCfg_.trackpadLookupGesture) == TouchpadLookupMode::ThreeFingerOrForce;
    const std::pair<std::wstring, std::wstring> tips[3] = {
        { trW(uiLang_, touchpadTapOn ? StrId::OnbTip1TouchpadTitle : StrId::OnbTip1Title),
          trFmtW(uiLang_, touchpadTapOn ? StrId::OnbTip1TouchpadBodyFmt : StrId::OnbTip1BodyFmt,
                 utf8ToWide(formatShortcut(workingCfg_.shortcutVks)), std::to_wstring(workingCfg_.holdMs)) },
        { trW(uiLang_, StrId::OnbTip2Title), trW(uiLang_, StrId::OnbTip2Body) },
        { trW(uiLang_, StrId::OnbTip3Title), trW(uiLang_, StrId::OnbTip3Body) }
    };
    for (int i = 0; i < 3; ++i) {
        RectF card = page.take(70.0f, i == 0 ? 14.0f : 10.0f);
        p.drawCard(card, false);
        ui::HStack row(ui::insetRect(card, 16.0f, 10.0f), 14.0f);
        RectF badgeSlot = row.takeLeft(26.0f);
        float cx = (badgeSlot.left + badgeSlot.right) * 0.5f, cy = (badgeSlot.top + badgeSlot.bottom) * 0.5f;
        p.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13.0f, 13.0f), p.br.accentSoft.Get());
        p.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 13.0f, 13.0f), p.br.accentBd.Get(), 1.0f);
        p.drawCentered(std::to_wstring(i + 1), ui::text::body(true), { cx - 13.0f, cy - 13.0f, cx + 13.0f, cy + 13.0f }, p.br.accentTxt.Get());
        auto lines = ui::layoutTwoLines(row.takeRemaining(), 19.0f, 18.0f, 4.0f);
        p.drawVCentered(tips[i].first, ui::text::body(true), lines.line1, p.br.primary.Get());
        p.drawVCentered(tips[i].second, ui::text::caption(), lines.line2, p.br.sec.Get());
    }

    RectF sumCard = page.take(46.0f, 12.0f);
    p.drawCard(sumCard);
    std::wstring aiSum;
    const AiProvider effProv = workingCfg_.ai.effectiveProvider();
    if (effProv == AiProvider::CloudApi) {
        const CloudApiMode cm = inferCloudApiMode(workingCfg_.ai);
        aiSum = trW(uiLang_, cm != CloudApiMode::Custom
            ? settings_ui::officialCloudModeLabelId(cm) : StrId::SetProvCloudTitle);
    } else if (effProv == AiProvider::Off) {
        aiSum = trW(uiLang_, StrId::SetProvOffTitle);
    } else {
        aiSum = std::to_wstring(installedModels_.size()) + L" " +
            trW(uiLang_, installedModels_.size() == 1 ? StrId::SetModelSingular : StrId::SetModelPlural);
    }
    std::wstring summary = formatSourceLanguagesSummary(workingCfg_.sourceLanguages) + L"  \x2192  " +
        utf8ToWide(workingCfg_.targetLanguage) + L"  \x00B7  " +
        std::to_wstring(workingCfg_.dictionaries.size()) + L" " + trW(uiLang_, StrId::SetTabDictionaries) +
        L"  \x00B7  " + aiSum;
    p.drawVCentered(summary, ui::text::caption(), ui::insetRect(sumCard, 16.0f, 0.0f), p.br.muted.Get());
}

void OnboardingWindow::render(HDC targetDc, bool isOffscreenCapture) {
    if (!hwnd_) return;
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    int wPx = rc.right - rc.left, hPx = rc.bottom - rc.top;
    if (wPx <= 0 || hPx <= 0) return;

    clientW_ = static_cast<float>(wPx) / dpiScale_;
    clientH_ = static_cast<float>(hPx) / dpiScale_;
    chrome_.updateLayout(clientW_);
    if (!surf_.beginDraw(wPx, hPx, dpiScale_, false, nullptr, true)) return;

    ID2D1RenderTarget* rt = surf_.rt();
    const ui::UiPalette pal = ui::getPalette(dark_);
    const ui::UiBrushes& br = surf_.brushes(pal, dark_);
    ui::UiPainter p{ rt, surf_.dwrite(), pal, surf_.formats(), br, dark_ };
    hits_.clear();
    rt->Clear(pal.canvasBg);

    // 1) Title bar
    p.drawHeaderBrand({ 0.0f, 0.0f, clientW_ - chrome_.captionButtonsTotalWidth() - 10.0f, kTitleBarH },
                      trW(uiLang_, StrId::OnbWelcomeTitle), L"", dpiScale_, chrome_.isActive(), kPadX);
    chrome_.renderCaptionButtons(hwnd_, rt, pal, dpiScale_);
    rt->DrawLine(D2D1::Point2F(0.0f, kTitleBarH), D2D1::Point2F(clientW_, kTitleBarH), br.div.Get(), 1.0f);

    // 2) Stepper bar
    const float stepperTop = kTitleBarH;
    rt->FillRectangle(D2D1::RectF(0.0f, stepperTop, clientW_, stepperTop + kStepperH), br.sidebar.Get());
    static constexpr StrId kStepNames[4] = { StrId::OnbStep1Name, StrId::OnbStep2Name, StrId::OnbStep3Name, StrId::OnbStep4Name };
    auto cells = ui::splitColumns({ kPadX, stepperTop + 8.0f, clientW_ - kPadX, stepperTop + kStepperH - 8.0f }, 4, 8.0f);
    for (int i = 0; i < 4; ++i) {
        const RectF& cell = cells[static_cast<size_t>(i)];
        bool active = (i == step_), done = (i < step_), hov = isHov(HitKind::StepPill, i);
        hits_.push_back({ cell, HitKind::StepPill, i, "", true });
        if (active || hov) p.drawBox(cell, ui::kRadiusControl, active ? br.accentSoft.Get() : br.ctrlHover.Get(), active ? br.accentBd.Get() : nullptr);

        float cy = (cell.top + cell.bottom) * 0.5f, cx = cell.left + 16.0f;
        D2D1_ELLIPSE dot{ D2D1::Point2F(cx, cy), 9.5f, 9.5f };
        rt->FillEllipse(dot, active ? br.accent.Get() : (done ? br.success.Get() : br.surface.Get()));
        if (!active && !done) rt->DrawEllipse(dot, br.border.Get(), 1.0f);
        p.drawCentered(done ? L"\x2713" : std::to_wstring(i + 1), ui::text::badge(),
                       { cx - 9.5f, cy - 9.5f, cx + 9.5f, cy + 9.5f }, (active || done) ? br.onAccent.Get() : br.muted.Get());

        std::wstring lbl = trW(uiLang_, kStepNames[i]);
        if (lbl.size() >= 3 && lbl[0] >= L'1' && lbl[0] <= L'9' && lbl[1] == L'.' && lbl[2] == L' ') lbl.erase(0, 3);
        p.drawVCentered(lbl, ui::text::kNavItem(active), { cx + 15.0f, cell.top, cell.right - 8.0f, cell.bottom },
                        active ? br.accentTxt.Get() : (done ? br.primary.Get() : br.muted.Get()));
    }
    rt->DrawLine(D2D1::Point2F(0.0f, stepperTop + kStepperH), D2D1::Point2F(clientW_, stepperTop + kStepperH), br.div.Get(), 1.0f);

    // 3) Scrollable body
    const float bodyTop = stepperTop + kStepperH, bodyBottom = clientH_ - kFooterH, contentW = clientW_ - kPadX * 2.0f;
    float effScrollY = scroll_.snappedDip(dpiScale_);
    rt->PushAxisAlignedClip(D2D1::RectF(0.0f, bodyTop, clientW_, bodyBottom), D2D1_ANTIALIAS_MODE_ALIASED);
    rt->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, bodyTop - effScrollY));

    ui::VStack page(kPadX, 18.0f, contentW, 12.0f);
    cloudKeyFieldRect_ = {};
    if (step_ == 0) renderStepLanguages(page, p, contentW, bodyTop, bodyBottom);
    else if (step_ == 1) renderStepDicts(page, p, contentW);
    else if (step_ == 2) renderStepModels(page, p, contentW);
    else renderStepReady(page, p);

    docHeight_ = page.bottom() + 18.0f;
    updateScrollBounds();
    effScrollY = scroll_.snappedDip(dpiScale_);
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->PopAxisAlignedClip();
    if (!isOffscreenCapture) positionNativeEdits();
    p.drawScrollbar({ 0.0f, bodyTop, clientW_, bodyBottom }, effScrollY, scroll_.maxScroll, docHeight_);

    // 4) Footer bar
    float fy = clientH_ - kFooterH;
    rt->FillRectangle(D2D1::RectF(0.0f, fy, clientW_, clientH_), br.sidebar.Get());
    rt->DrawLine(D2D1::Point2F(0.0f, fy), D2D1::Point2F(clientW_, fy), br.div.Get(), 1.0f);
    ui::HStack foot({ kPadX, fy, clientW_ - kPadX, clientH_ }, 10.0f);
    if (step_ > 0) {
        std::wstring backLbl = trW(uiLang_, StrId::Back);
        RectF backR = foot.takeLeft(p.measureButtonW(backLbl, 86.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center);
        p.drawSecondaryBtn(backR, backLbl, isHov(HitKind::BackBtn));
        hits_.push_back({ backR, HitKind::BackBtn, -1, "", true });
    }
    std::wstring nextTxt = trW(uiLang_, step_ == 3 ? StrId::OnbBtnStart : StrId::Next);
    RectF nextR = foot.takeRight(p.measureButtonW(nextTxt, step_ == 3 ? 168.0f : 108.0f, 20.0f), ui::kButtonLgH, ui::VAlign::Center);
    p.drawPrimaryBtn(nextR, nextTxt, isHov(HitKind::NextOrFinishBtn));
    hits_.push_back({ nextR, HitKind::NextOrFinishBtn, -1, "", true });
    if (step_ == 1 || step_ == 2) {
        std::wstring skipLbl = trW(uiLang_, StrId::SkipForNow);
        RectF skipR = foot.takeRight(p.measureButtonW(skipLbl, 102.0f, 16.0f), ui::kButtonLgH, ui::VAlign::Center);
        p.drawSecondaryBtn(skipR, skipLbl, isHov(HitKind::SkipBtn));
        hits_.push_back({ skipR, HitKind::SkipBtn, -1, "", true });
    }
    if (!statusNotice_.empty()) p.drawVCentered(statusNotice_, ui::text::caption(), foot.takeRemaining(), br.accentTxt.Get());

    // 5) Dropdown overlay for Step 1 "Translate To"
    if (step_ == 0 && targetDropOpen_) {
        const auto& targets = targetLanguagePresets();
        const float itemH = 28.0f, colW = (targetDropRect_.width() - 12.0f) * 0.5f;
        const float listH = ((targets.size() + 1) / 2) * itemH + 8.0f;
        targetDropRect_.bottom = targetDropRect_.top + listH;
        if (targetDropRect_.bottom > clientH_ - kFooterH - 4.0f) {
            targetDropRect_.bottom = clientH_ - kFooterH - 4.0f;
            targetDropRect_.top = targetDropRect_.bottom - listH;
        }
        p.drawBox(targetDropRect_, ui::kRadiusInset, br.surface.Get(), br.border.Get());
        for (int i = 0; i < static_cast<int>(targets.size()); ++i) {
            RectF ir{ targetDropRect_.left + 6.0f + (i % 2) * colW, targetDropRect_.top + 4.0f + (i / 2) * itemH,
                      targetDropRect_.left + 6.0f + ((i % 2) + 1) * colW - 2.0f, targetDropRect_.top + 4.0f + ((i / 2) + 1) * itemH };
            bool sel = (toLowerAscii(targets[i].value) == toLowerAscii(workingCfg_.targetLanguage));
            if (sel || i == targetDropHover_) {
                p.drawBox({ ir.left, ir.top + 1.0f, ir.right, ir.bottom - 1.0f }, ui::kRadiusControl,
                          sel ? br.accentSoft.Get() : br.ctrlHover.Get());
            }
            p.drawVCentered(targets[i].label, ui::text::kDropdownItem(sel),
                            { ir.left + 8.0f, ir.top, ir.right - 6.0f, ir.bottom }, sel ? br.accentTxt.Get() : br.primary.Get());
            hits_.push_back({ ir, HitKind::TargetLangItem, i, targets[i].value, true });
        }
    }

    HDC dc = targetDc ? targetDc : GetDC(hwnd_);
    surf_.endDrawAndBlit(dc, wPx, hPx);
    if (!targetDc) ReleaseDC(hwnd_, dc);
}

} // namespace hoverdict
