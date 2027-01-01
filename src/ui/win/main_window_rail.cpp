#include "ui/win/main_window.h"
#include "ai/ai_client.h"
#include "input/touchpad_gesture.h"
#include "common/config.h"
#include "common/i18n.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

constexpr UINT kCtxCmdRemove = 6101;
constexpr UINT kCtxCmdClear = 6102;
constexpr float kFontBadge = 11.0f;
constexpr float kFontMeta = 11.5f;
constexpr float kFontPill = 12.0f;
constexpr float kLineBody = 22.0f;

void drawRailEdgeFade(ID2D1RenderTarget* rt, const RectF& r, const D2D1_COLOR_F& bgCol, bool fadeToRight) {
    D2D1_GRADIENT_STOP stops[2] = {
        { 0.0f, fadeToRight ? bgCol : D2D1::ColorF(bgCol.r, bgCol.g, bgCol.b, 0.0f) },
        { 1.0f, fadeToRight ? D2D1::ColorF(bgCol.r, bgCol.g, bgCol.b, 0.0f) : bgCol }
    };
    if (auto grad = ui::makeLinearGradientBrush(rt, D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.top), stops, 2)) {
        rt->FillRectangle(D2D1::RectF(r.left, r.top, r.right, r.bottom), grad.Get());
    }
}

} // namespace

void MainWindow::resetPillHoverState() {
    hoveredPillIdx_ = -1;
    hoveredPillDelete_ = false;
    syncPillDeleteRevealTimer(-1);
}

void MainWindow::scrollHistoryRailBy(float delta) {
    targetHistoryScrollX_ = std::clamp(targetHistoryScrollX_ + delta, 0.0f, historyMaxScrollX_);
    if (frameDriver_.isVsyncReady()) {
        frameDriver_.requestAnimation();
    } else {
        historyScrollX_ = targetHistoryScrollX_;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        refreshHoverAtCursor();
    }
}

void MainWindow::syncHistoryPills() {
    if (!cfg_.historyEnabled || !history_ || history_->empty()) {
        pillSnapshots_.clear();
        historyScrollX_ = 0.0f;
        targetHistoryScrollX_ = 0.0f;
        historyMaxScrollX_ = 0.0f;
        return;
    }
    std::unordered_map<uint64_t, PillSnapshot> prevById;
    prevById.reserve(pillSnapshots_.size());
    for (auto& old : pillSnapshots_) prevById.emplace(old.id, std::move(old));

    pillSnapshots_.clear();
    const auto& items = history_->items();
    pillSnapshots_.reserve(items.size());
    for (const auto& it : items) {
        std::wstring lbl = utf8ToWide(it.query);
        float cachedW = 0.0f;
        auto pit = prevById.find(it.id);
        if (pit != prevById.end() && pit->second.label == lbl) {
            cachedW = pit->second.widthDip;
        }
        pillSnapshots_.push_back({ it.id, std::move(lbl), cachedW });
    }
}

bool MainWindow::isPointInHistoryRail(float x, float y) const {
    return !pillSnapshots_.empty() &&
           x >= kPadX - 4.0f && x <= clientW_ - kPadX + 4.0f &&
           y >= kHeaderH && y <= kHeaderH + kRailH;
}

void MainWindow::syncPillDeleteRevealTimer(int nextPillIdx) {
    uint64_t nextId = (nextPillIdx >= 0 && nextPillIdx < static_cast<int>(histPills_.size()))
        ? histPills_[static_cast<size_t>(nextPillIdx)].id : 0;
    if (nextId == pillRevealTargetId_) return;
    frameDriver_.disarmDeadline(kDeadlinePillDeleteReveal);
    pillRevealTargetId_ = nextId;
    pillDeleteRevealed_ = false;
    if (nextId != 0 && hwnd_ && !railDragging_) {
        frameDriver_.armDeadlineAfter(kDeadlinePillDeleteReveal, kPillDeleteRevealDelayMs);
    }
}

void MainWindow::onHistoryUpdated(uint64_t affectedId, bool scrollRailToStart) {
    if (!history_) return;
    syncHistoryPills();
    if (scrollRailToStart) {
        historyScrollX_ = 0.0f;
        targetHistoryScrollX_ = 0.0f;
    }
    if (affectedId != 0 && selectedHistoryId_ == affectedId && hasDisplay_) {
        selectHistoryItem(affectedId, false);
        return;
    }
    if (hwnd_ && IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::clearDisplayState() {
    selectedHistoryId_ = 0;
    activeReqId_ = 0;
    hasDisplay_ = false;
    displayIsSentence_ = false;
    aiLoading_ = false;
    hasAi_ = false;
    currentQuery_.clear();
    dict_ = DictEntry{};
    ai_ = AiExplainResult{};
    currentOrigin_ = LookupOrigin::ManualSearch;
    currentLookupCount_ = 0;
    currentContexts_.clear();
    currentTimestampMs_ = 0;
    scrollY_ = 0.0f;
    targetScrollY_ = 0.0f;
    activeEncounterSpeakerIdx_ = -1;
    speaker_.reset();
    rebuildContentLayouts();
}

void MainWindow::selectHistoryItem(uint64_t id, bool resetScroll) {
    const LookupHistoryItem* item = history_ ? history_->findById(id) : nullptr;
    if (!item) {
        clearDisplayState();
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    selectedHistoryId_ = item->id;
    activeReqId_ = 0;
    aiLoading_ = false;
    hasDisplay_ = true;
    displayIsSentence_ = item->isSentence;
    currentQuery_ = item->query;
    currentOrigin_ = item->origin;
    currentLookupCount_ = std::max(1, item->lookupCount);
    currentContexts_ = item->contexts;
    currentTimestampMs_ = item->timestampMs;
    hasAi_ = item->hasAi && item->ai.ok;
    ai_ = hasAi_ ? item->ai : AiExplainResult{};
    dict_ = DictEntry{};
    if (resetScroll) {
        scrollY_ = 0.0f;
        targetScrollY_ = 0.0f;
    }
    copiedToast_ = false;
    frameDriver_.disarmDeadline(kDeadlineCopiedToast);
    activeEncounterSpeakerIdx_ = -1;
    speaker_.reset();

    populateWordDict(true);
    rebuildContentLayouts();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::deleteHistoryItem(uint64_t id) {
    if (!cbs_.onDeleteHistory || !history_) return;
    bool wasSelected = (selectedHistoryId_ == id);
    cbs_.onDeleteHistory(id);

    if (wasSelected) {
        clearSearchEditSilently(true);
        clearDisplayState();
    }
    syncHistoryPills();
    resetPillHoverState();
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
        refreshHoverAtCursor();
    }
}

void MainWindow::clearAllHistory() {
    if (!cbs_.onClearHistory) return;
    cbs_.onClearHistory();
    clearSearchEditSilently();
    clearDisplayState();
    syncHistoryPills();
    historyScrollX_ = 0.0f;
    targetHistoryScrollX_ = 0.0f;
    resetPillHoverState();
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void MainWindow::showPillContextMenu(uint64_t itemId, int screenX, int screenY) {
    if (!hwnd_) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    UiLang lang = resolveUiLanguage(cfg_.uiLanguage);
    AppendMenuW(menu, MF_STRING, kCtxCmdRemove, trW(lang, StrId::MainHistoryDeleteTip).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCtxCmdClear, trW(lang, StrId::MainHistoryClear).c_str());
    UINT cmd = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenX, screenY, 0, hwnd_, nullptr));
    DestroyMenu(menu);
    if (cmd == kCtxCmdRemove) deleteHistoryItem(itemId);
    else if (cmd == kCtxCmdClear) clearAllHistory();
}

void MainWindow::handleRailMouseDown(float x, float y) {
    railDownPillId_ = 0;
    railDownPillDel_ = false;
    if (!isPointInHistoryRail(x, y)) return;
    int ctrl = 0, pill = -1, encSpk = -1;
    bool pillDel = false;
    hitTest(x, y, ctrl, pill, pillDel, encSpk);
    if (pill >= 0 && pill < static_cast<int>(histPills_.size())) {
        railDownPillId_ = histPills_[static_cast<size_t>(pill)].id;
        railDownPillDel_ = pillDel;
    }
    if (!pillDel && historyMaxScrollX_ > 0.5f) {
        railPointerDown_ = true;
        railDragging_ = false;
        railDragStartX_ = x;
        railDragStartScrollX_ = historyScrollX_;
        SetCapture(hwnd_);
    }
}

bool MainWindow::handleRailMouseMove(float x) {
    if (!railPointerDown_) return false;
    float dx = x - railDragStartX_;
    if (!railDragging_ && std::fabs(dx) > 5.0f) railDragging_ = true;
    if (!railDragging_) return false;

    historyScrollX_ = std::clamp(railDragStartScrollX_ - dx, 0.0f, historyMaxScrollX_);
    targetHistoryScrollX_ = historyScrollX_;
    hoveredPillIdx_ = -1;
    hoveredPillDelete_ = false;
    syncPillDeleteRevealTimer(-1);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

void MainWindow::handleRailMouseUp(bool& outWasDragging, uint64_t& outDownPillId, bool& outDownPillDel) {
    outWasDragging = railDragging_;
    outDownPillId = railDownPillId_;
    outDownPillDel = railDownPillDel_;
    railDownPillId_ = 0;
    railDownPillDel_ = false;
    if (railPointerDown_) {
        railPointerDown_ = false;
        railDragging_ = false;
        if (GetCapture() == hwnd_) ReleaseCapture();
    }
}

void MainWindow::drawHistoryRail(ID2D1RenderTarget* rt, const ui::UiPalette& pal, const ui::UiBrushes& br,
                                 UiLang, float topY, float W) {
    if (pillSnapshots_.empty()) return;
    IDWriteFactory* dw = surf_.dwrite();
    const float railLeft = kPadX;
    const float railRight = W - kPadX;
    const float railW = std::max(80.0f, railRight - railLeft);
    const float pillH = 28.0f;
    const float pillTop = topY + (kRailH - pillH) * 0.5f - 1.0f;
    constexpr float kPillGap = 7.0f;

    float totalW = 0.0f;
    for (size_t i = 0; i < pillSnapshots_.size(); ++i) {
        if (pillSnapshots_[i].widthDip <= 0.0f) {
            float tw = ui::measureTextWidth(dw, fmtPill_.Get(), pillSnapshots_[i].label, 160.0f);
            pillSnapshots_[i].widthDip = std::clamp(tw + 26.0f, 48.0f, 184.0f);
        }
        if (i > 0) totalW += kPillGap;
        totalW += pillSnapshots_[i].widthDip;
    }

    historyMaxScrollX_ = std::max(0.0f, totalW - railW);
    if (historyScrollX_ > historyMaxScrollX_) historyScrollX_ = historyMaxScrollX_;
    if (targetHistoryScrollX_ > historyMaxScrollX_) targetHistoryScrollX_ = historyMaxScrollX_;

    rt->PushAxisAlignedClip(D2D1::RectF(railLeft, topY, railRight, topY + kRailH), D2D1_ANTIALIAS_MODE_ALIASED);

    float x = railLeft - historyScrollX_;
    for (size_t i = 0; i < pillSnapshots_.size(); ++i) {
        const auto& p = pillSnapshots_[i];
        const float pw = p.widthDip;
        RectF r{ x, pillTop, x + pw, pillTop + pillH };
        RectF delR{ r.right - 22.0f, r.top + 5.0f, r.right - 4.0f, r.top + 23.0f };

        if (r.right >= railLeft - 4.0f && r.left <= railRight + 4.0f) {
            const int hitIdx = static_cast<int>(histPills_.size());
            histPills_.push_back({ p.id, r, delR });

            const bool selected = (selectedHistoryId_ == p.id);
            const bool hovered = (hoveredPillIdx_ == hitIdx);
            const bool showDel = hovered && pillDeleteRevealed_ && pillRevealTargetId_ == p.id;

            ID2D1Brush* fillBr = selected ? br.accentSoft.Get()
                                          : (hovered ? br.ctrlHover.Get() : br.ctrl.Get());
            ID2D1Brush* bdBr = (selected || hovered) ? br.accentBd.Get() : br.border.Get();
            ID2D1Brush* fgBr = selected ? br.accentTxt.Get()
                                        : (hovered ? br.primary.Get() : br.sec.Get());
            drawRoundedBox(rt, r, pillH * 0.5f, fillBr, bdBr, 0.85f);

            RectF textR{ r.left + 12.0f, r.top, r.right - 12.0f, r.bottom };
            drawCenteredText(rt, dw, p.label, fmtPill_.Get(), kFontPill, textR, fgBr,
                             DWRITE_TEXT_ALIGNMENT_CENTER, true);

            if (showDel) {
                auto blendOver = [](const D2D1_COLOR_F& bg, const D2D1_COLOR_F& fg) {
                    float a = std::clamp(fg.a, 0.0f, 1.0f);
                    return D2D1::ColorF(fg.r * a + bg.r * (1.0f - a),
                                        fg.g * a + bg.g * (1.0f - a),
                                        fg.b * a + bg.b * (1.0f - a), 1.0f);
                };
                D2D1_COLOR_F pillOpaque = blendOver(pal.canvasBg, selected ? pal.accentSoft : pal.controlHover);
                drawRailEdgeFade(rt, { std::max(r.left + 8.0f, delR.left - 12.0f), r.top + 1.0f, delR.left + 2.0f, r.bottom - 1.0f },
                                 pillOpaque, false);
                ComPtr<ID2D1SolidColorBrush> coverBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(pillOpaque, &coverBr)) && coverBr) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(
                        D2D1::RectF(delR.left - 1.0f, r.top + 1.0f, r.right - 1.0f, r.bottom - 1.0f),
                        pillH * 0.5f - 1.0f, pillH * 0.5f - 1.0f), coverBr.Get());
                }

                const bool delHov = hoveredPillDelete_;
                drawRoundedBox(rt, delR, 9.0f, delHov ? br.dangerSoft.Get() : br.surface.Get());
                float cx = (delR.left + delR.right) * 0.5f;
                float cy = (delR.top + delR.bottom) * 0.5f;
                ID2D1Brush* xBr = delHov ? br.danger.Get() : br.muted.Get();
                rt->DrawLine(D2D1::Point2F(cx - 3.0f, cy - 3.0f), D2D1::Point2F(cx + 3.0f, cy + 3.0f), xBr, 1.35f);
                rt->DrawLine(D2D1::Point2F(cx + 3.0f, cy - 3.0f), D2D1::Point2F(cx - 3.0f, cy + 3.0f), xBr, 1.35f);
            }
        }
        x += pw + kPillGap;
    }

    if (historyScrollX_ > 1.5f) {
        drawRailEdgeFade(rt, { railLeft, topY, railLeft + 22.0f, topY + kRailH }, pal.canvasBg, true);
    }
    if (historyScrollX_ < historyMaxScrollX_ - 1.5f) {
        drawRailEdgeFade(rt, { railRight - 26.0f, topY, railRight, topY + kRailH }, pal.canvasBg, false);
    }

    rt->PopAxisAlignedClip();
}

float MainWindow::drawWelcomeView(ID2D1RenderTarget* rt, const ui::UiPalette&, const ui::UiBrushes& br,
                                  UiLang uiLang, float startX, float startY, float contentW) {
    IDWriteFactory* dw = surf_.dwrite();
    ui::VStack page(startX, startY, contentW, ui::kSpaceLG);

    auto hasSrc = [&](const char* code) {
        for (const auto& s : cfg_.sourceLanguages) if (normalizeSourceLanguageCode(s) == code) return true;
        return false;
    };

    std::vector<std::wstring> paragraphs;
    if (hasSrc("en") || cfg_.sourceLanguages.empty()) {
        paragraphs.push_back(
            L"In modern cloud computing, high-speed fiber networks have become ubiquitous across major cities. "
            L"Meanwhile, the ephemeral beauty of spring blossoms reminds engineers to build resilient, responsive software.");
    }
    if (hasSrc("zh")) {
        paragraphs.push_back(L"\x6DF1\x5EA6\x5B66\x4E60\x4E2D\x7684\x795E\x7ECF\x7F51\x7EDC\x5EFA\x6A21\x5927\x5E45\x63D0\x5347\x4E86\x8DE8\x8BED\x8A00\x7FFB\x8BD1\x4E0E\x7406\x89E3\x80FD\x529B\x3002");
    }
    if (hasSrc("tr")) {
        paragraphs.push_back(L"Modern yapay zeka algoritmalar\x0131, karma\x015F\x0131k metinleri ve \x00E7\x00F6z\x00FCmlemeleri h\x0131zla anlayabilir.");
    }
    if (paragraphs.empty()) {
        paragraphs.push_back(L"Hover over any word in any language, code snippet, or equation to see instant dictionary definitions and AI context.");
    }

    ui::CardBuilder card(page, ui::kSpaceXL, ui::kSpaceLG, ui::kSpaceMD);
    RectF hdrR = card.addSectionHeader(ui::kSectionH);
    struct ParaItem { ComPtr<IDWriteTextLayout> lay; RectF rect; };
    std::vector<ParaItem> paraItems;
    for (size_t i = 0; i < paragraphs.size(); ++i) {
        ComPtr<IDWriteTextLayout> lay;
        dw->CreateTextLayout(paragraphs[i].c_str(), static_cast<UINT32>(paragraphs[i].size()),
                             dictFmt_.sentZh.Get(), card.body().width(), 320.0f, &lay);
        DWRITE_TEXT_METRICS pm{};
        if (lay) lay->GetMetrics(&pm);
        paraItems.push_back({ lay, card.body().take(std::max(kLineBody, std::ceil(pm.height)), i == 0 ? ui::kSpaceMD : 10.0f) });
    }

    const bool touchpadTapOn = hasTouchpad_ &&
        parseTouchpadLookupMode(cfg_.trackpadLookupGesture) == TouchpadLookupMode::ThreeFingerOrForce;
    std::wstring holdTip = trFmtW(uiLang, touchpadTapOn ? StrId::MainStatusHoldTouchpadFmt : StrId::MainStatusHoldFmt,
                                  utf8ToWide(formatShortcut(cfg_.shortcutVks)), std::to_wstring(cfg_.holdMs));
    ComPtr<IDWriteTextLayout> tipLay;
    dw->CreateTextLayout(holdTip.c_str(), static_cast<UINT32>(holdTip.size()), dictFmt_.meta.Get(),
                         std::max(140.0f, card.body().width()), 64.0f, &tipLay);
    DWRITE_TEXT_METRICS tm{};
    if (tipLay) tipLay->GetMetrics(&tm);
    RectF footR = card.body().take(std::max(20.0f, std::ceil(tm.height) + 4.0f), 14.0f);

    drawRoundedBox(rt, card.finish(), ui::kRadiusCard, br.surface.Get(), br.border.Get());
    drawCenteredText(rt, dw, trFmtW(uiLang, StrId::MainSandboxHeaderFmt, utf8ToWide(formatShortcut(cfg_.shortcutVks))),
                     dictFmt_.badge.Get(), kFontBadge, hdrR, br.accentTxt.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
    for (const auto& pi : paraItems) {
        if (pi.lay) rt->DrawTextLayout(D2D1::Point2F(pi.rect.left, pi.rect.top), pi.lay.Get(), br.primary.Get());
    }
    rt->DrawLine(D2D1::Point2F(footR.left, footR.top - 7.0f), D2D1::Point2F(footR.right, footR.top - 7.0f), br.div.Get(), 1.0f);
    if (tipLay) rt->DrawTextLayout(D2D1::Point2F(footR.left, footR.top + 2.0f), tipLay.Get(), br.muted.Get());

    return page.bottom() + ui::kSpaceMD;
}

void MainWindow::clampWindowToWorkArea(UINT extraFlags) {
    if (!hwnd_ || IsZoomed(hwnd_)) return;
    RECT wr{};
    GetWindowRect(hwnd_, &wr);
    HMONITOR hMon = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(hMon, &mi)) return;
    int w = std::min<int>(wr.right - wr.left, mi.rcWork.right - mi.rcWork.left - 24);
    int h = std::min<int>(wr.bottom - wr.top, mi.rcWork.bottom - mi.rcWork.top - 24);
    int x = wr.left, y = wr.top;
    ui::clampRectToMonitorWorkArea(x, y, w, h, hMon, 12);
    SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER | extraFlags);
}

void MainWindow::clearSearchEditSilently(bool onlyIfNonEmpty) {
    if (onlyIfNonEmpty && searchText_.empty()) return;
    if (searchEdit_) {
        suppressEditChange_ = true;
        SetWindowTextW(searchEdit_, L"");
        suppressEditChange_ = false;
    }
    searchText_.clear();
}

void MainWindow::clearHoverState() {
    if (hoveredCtrl_ != CtrlNone || hoveredPillIdx_ >= 0 || hoveredPillDelete_ ||
        hoveredEncounterIdx_ >= 0 || hoveredEncounterSpeakerIdx_ >= 0 || sentenceHover_.active()) {
        const RectF oldR = hoveredRegionDip(
            hoveredCtrl_, hoveredPillIdx_, hoveredEncounterIdx_, hoveredEncounterSpeakerIdx_, sentenceHover_);
        hoveredCtrl_ = CtrlNone;
        hoveredPillIdx_ = -1;
        hoveredPillDelete_ = false;
        hoveredEncounterIdx_ = -1;
        hoveredEncounterSpeakerIdx_ = -1;
        sentenceHover_ = {};
        if (!oldR.empty()) invalidateDipRect(oldR);
        else if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

std::wstring MainWindow::formatHoverPillText() const {
    UiLang uiLang = resolveUiLanguage(cfg_.uiLanguage);
    if (!cfg_.enabled) return trW(uiLang, StrId::MainHoverPaused);
    return trFmtW(uiLang, StrId::MainHoverActiveFmt,
                  utf8ToWide(formatShortcut(cfg_.shortcutVks)), std::to_wstring(cfg_.holdMs));
}

float MainWindow::currentBodyTopY() const {
    return !pillSnapshots_.empty() ? (kHeaderH + kRailH) : kHeaderH;
}

void MainWindow::drawStatusBar(ID2D1RenderTarget* rt, const ui::UiPalette&, const ui::UiBrushes& br,
                               UiLang uiLang, float topY, float W, float H) {
    IDWriteFactory* dw = surf_.dwrite();
    rt->FillRectangle(D2D1::RectF(0.0f, topY, W, H), br.sidebar.Get());
    rt->DrawLine(D2D1::Point2F(0.0f, topY), D2D1::Point2F(W, topY), br.div.Get(), 1.0f);
    float midY = (topY + H) * 0.5f;
    ID2D1Brush* dotBr = !cfg_.enabled ? br.muted.Get()
                        : ((aiReady_ || !isAiEffectivelyConfigured(cfg_)) ? br.success.Get() : br.warning.Get());
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kPadX + 4.0f, midY), 3.5f, 3.5f), dotBr);
    std::wstring status = formatHoverPillText() + L"   \x00B7   " +
        trFmtW(uiLang, StrId::MainStatusDictFmt, ui::formatNumberWithCommas(totalDictEntries_), utf8ToWide(aiStatusText_));
    drawCenteredText(rt, dw, status, dictFmt_.meta.Get(), kFontMeta,
                     { kPadX + 15.0f, topY, W - kPadX, H }, br.muted.Get(), DWRITE_TEXT_ALIGNMENT_LEADING, true);
}

} // namespace hoverdict
