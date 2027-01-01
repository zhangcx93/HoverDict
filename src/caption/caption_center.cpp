#include "caption/caption_center.h"
#include "common/utf8.h"

#include <algorithm>
#include <utility>

namespace hoverdict {

CaptionCenter::CaptionCenter(const std::string& targetLanguage,
                             CaptionDisplayMode displayMode,
                             bool canTranslate)
    : targetLanguage_(targetLanguage.empty() ? "Simplified Chinese" : targetLanguage)
    , displayMode_(displayMode)
    , canTranslate_(canTranslate) {}

bool CaptionCenter::empty() const {
    for (const auto& p : pieces_) {
        if (p && !p->source.isReserved() && (!p->source.text.empty() || !p->translation.text.empty())) {
            return false;
        }
    }
    return true;
}

const CaptionCenterState& CaptionCenter::state() const {
    if (!cacheValid_) {
        cachedState_.epoch = epoch_;
        cachedState_.version = version_;
        cachedState_.targetLanguage = targetLanguage_;
        cachedState_.displayMode = displayMode_;
        cachedState_.canTranslate = canTranslate();
        cachedState_.lastActivityMs = lastActivityMs_;
        cachedState_.pieces.clear();
        cachedState_.pieces.reserve(pieces_.size());
        for (const auto& p : pieces_) {
            if (p) cachedState_.pieces.push_back(p->snapshot());
        }
        cacheValid_ = true;
    }
    return cachedState_;
}

uint64_t CaptionCenter::subscribe(StateSubscriber subscriber, bool includePreviewDeltas) {
    const uint64_t id = nextSubId_++;
    subscribers_.push_back(SubEntry{ id, includePreviewDeltas, std::move(subscriber) });
    return id;
}

void CaptionCenter::unsubscribe(uint64_t subId) {
    subscribers_.erase(std::remove_if(subscribers_.begin(), subscribers_.end(),
                                      [subId](const SubEntry& e) { return e.id == subId; }),
                       subscribers_.end());
}

const CaptionCenterState& CaptionCenter::notify(uint64_t nowMs) {
    ++version_;
    if (nowMs > 0) lastActivityMs_ = nowMs;
    cacheValid_ = false;
    if (!subscribers_.empty()) {
        const CaptionCenterState snap = state();
        const auto subsCopy = subscribers_;
        for (const auto& sub : subsCopy) {
            if (sub.fn) sub.fn(snap);
        }
    }
    return state();
}

const CaptionCenterState& CaptionCenter::notifyPreviewDelta(const CaptionPieceObj& updatedPiece, uint64_t nowMs) {
    ++version_;
    if (nowMs > 0) lastActivityMs_ = nowMs;
    if (cacheValid_ && cachedState_.pieces.size() == pieces_.size()) {
        cachedState_.version = version_;
        cachedState_.lastActivityMs = lastActivityMs_;
        bool patched = false;
        for (size_t i = cachedState_.pieces.size(); i > 0; --i) {
            if (cachedState_.pieces[i - 1u].id == updatedPiece.id) {
                cachedState_.pieces[i - 1u].translation = updatedPiece.translation;
                patched = true;
                break;
            }
        }
        if (!patched) cacheValid_ = false;
    } else {
        cacheValid_ = false;
    }

    bool anyPreviewSub = false;
    for (const auto& sub : subscribers_) {
        if (sub.includePreviewDeltas && sub.fn) {
            anyPreviewSub = true;
            break;
        }
    }
    if (anyPreviewSub) {
        const CaptionCenterState snap = state();
        const auto subsCopy = subscribers_;
        for (const auto& sub : subsCopy) {
            if (sub.includePreviewDeltas && sub.fn) sub.fn(snap);
        }
    }
    return state();
}

CaptionPieceObj* CaptionCenter::findPiecePtr(uint64_t pieceId) const {
    auto it = pieceById_.find(pieceId);
    return (it != pieceById_.end()) ? it->second : nullptr;
}

bool CaptionCenter::findPiece(uint64_t pieceId, CaptionPieceSnapshot& outSnap) const {
    const CaptionPieceObj* p = findPiecePtr(pieceId);
    if (!p) return false;
    outSnap = p->snapshot();
    return true;
}

int CaptionCenter::indexOf(uint64_t pieceId) const {
    for (size_t i = 0; i < pieces_.size(); ++i) {
        if (pieces_[i] && pieces_[i]->id == pieceId) return static_cast<int>(i);
    }
    return -1;
}

bool CaptionCenter::isOpenTailOfTurn(uint64_t pieceId) const {
    const CaptionPieceObj* p = findPiecePtr(pieceId);
    if (!p || p->source.isFinal()) return false;
    auto tit = turns_.find(p->turnId);
    return tit != turns_.end() && tit->second.isOpenTail(pieceId);
}

bool CaptionCenter::mergeCandidateFor(uint64_t pieceId,
                                      CaptionPieceSnapshot& outPrev,
                                      uint64_t nowMs,
                                      uint64_t maxPauseGapMs) const {
    const int idx = indexOf(pieceId);
    if (idx <= 0) return false;
    const CaptionPieceObj* cur = pieces_[static_cast<size_t>(idx)].get();
    const CaptionPieceObj* prev = pieces_[static_cast<size_t>(idx - 1)].get();
    if (!cur || !prev) return false;
    if (cur->mergeDisallowed() || cur->translation.sameLanguage()) return false;
    if (!prev->source.isFinal() || prev->source.text.empty() ||
        prev->translation.sameLanguage() || prev->source.hasNativeTranslation) {
        return false;
    }
    const uint64_t curOnset = (cur->source.createdAtMs != 0) ? cur->source.createdAtMs : nowMs;
    const uint64_t prevEnd = (prev->source.updatedAtMs != 0) ? prev->source.updatedAtMs : prev->updatedAtMs();
    if (curOnset > 0 && prevEnd > 0 && curOnset > prevEnd && (curOnset - prevEnd) > maxPauseGapMs) {
        return false;
    }
    outPrev = prev->snapshot();
    return true;
}

CaptionLlmWindowRequest CaptionCenter::buildLlmWindow(uint64_t pieceId,
                                                      uint64_t nowMs,
                                                      size_t maxContextPieces,
                                                      uint64_t maxPauseGapMs,
                                                      uint64_t maxAgeMs) const {
    CaptionLlmWindowRequest req;
    const CaptionPieceObj* focusP = findPiecePtr(pieceId);
    if (!focusP || focusP->source.isReserved() || focusP->source.text.empty()) return req;

    CaptionPieceSnapshot mergeCand;
    const bool hasMerge = mergeCandidateFor(pieceId, mergeCand, nowMs, maxPauseGapMs);
    const uint64_t anchorId = hasMerge ? mergeCand.id : pieceId;

    std::vector<const CaptionPieceObj*> vis;
    vis.reserve(pieces_.size());
    for (const auto& p : pieces_) {
        if (p && !p->source.isReserved() && !p->source.text.empty()) vis.push_back(p.get());
    }
    size_t anchorIdx = vis.size();
    for (size_t i = vis.size(); i > 0; --i) {
        if (vis[i - 1u]->id == anchorId) { anchorIdx = i - 1u; break; }
    }

    std::vector<CaptionLlmPieceView> rows;
    for (size_t i = anchorIdx; i > 0 && rows.size() < maxContextPieces; --i) {
        const CaptionPieceObj* cp = vis[i - 1u];
        if (!cp->source.isFinal()) continue;
        if (!cp->translation.sameLanguage() && cp->translation.text.empty()) continue;
        const uint64_t cpUpd = cp->updatedAtMs();
        if (nowMs > 0 && maxAgeMs > 0 && cpUpd > 0 && nowMs > cpUpd + maxAgeMs) break;
        const bool hasTr = !cp->translation.sameLanguage() && !cp->translation.text.empty();
        rows.push_back(CaptionLlmPieceView{
            cp->id, true, cp->source.text, hasTr, hasTr ? cp->translation.text : std::string{}
        });
    }
    std::reverse(rows.begin(), rows.end());

    if (hasMerge) {
        const bool hasMergeTr = !mergeCand.sameLanguage() && !mergeCand.translation.text.empty();
        rows.push_back(CaptionLlmPieceView{
            mergeCand.id, true, mergeCand.source.text, hasMergeTr,
            hasMergeTr ? mergeCand.translation.text : std::string{}
        });
    }

    rows.push_back(CaptionLlmPieceView{
        focusP->id, focusP->source.isFinal(), focusP->source.text, false, std::string{}
    });

    req.targetLanguage = targetLanguage_;
    req.focusId = focusP->id;
    req.focusSourceRev = focusP->source.rev;
    req.focusIsFinal = focusP->source.isFinal();
    req.mergeableId = hasMerge ? mergeCand.id : 0ULL;
    req.mergeableSourceRev = hasMerge ? mergeCand.source.rev : 0ULL;
    req.pieces = std::move(rows);
    return req;
}

void CaptionCenter::configure(const std::string& targetLanguage,
                              CaptionDisplayMode displayMode,
                              bool canTranslateFlag,
                              uint64_t nowMs) {
    const std::string effLang = targetLanguage.empty() ? "Simplified Chinese" : targetLanguage;
    if (!pieces_.empty()) {
        if (effLang != targetLanguage_) setTargetLanguage(effLang, nowMs);
        if (canTranslate_ != canTranslateFlag) setRouteCapability(canTranslateFlag, nowMs);
        if (displayMode != displayMode_) setDisplayMode(displayMode, nowMs);
        return;
    }
    const bool changed = (targetLanguage_ != effLang || displayMode_ != displayMode || canTranslate_ != canTranslateFlag);
    targetLanguage_ = effLang;
    displayMode_ = displayMode;
    canTranslate_ = canTranslateFlag;
    if (changed) notify(nowMs);
}

const CaptionCenterState& CaptionCenter::clear() {
    ++epoch_;
    pieces_.clear();
    pieceById_.clear();
    turns_.clear();
    activeSyntheticTurnId_ = 0;
    lastActivityMs_ = 0;
    return notify();
}

const CaptionCenterState& CaptionCenter::setDisplayMode(CaptionDisplayMode mode, uint64_t nowMs, size_t maxBackfill) {
    if (mode == displayMode_) return state();
    const CaptionDisplayMode prevMode = displayMode_;
    displayMode_ = mode;
    if (mode == CaptionDisplayMode::OriginalOnly) {
        for (auto& p : pieces_) {
            if (p && !p->source.isReserved() && !isOpenTailOfTurn(p->id)) p->seal(nowMs, false);
        }
    } else if (prevMode == CaptionDisplayMode::OriginalOnly) {
        std::vector<CaptionPieceObj*> cands;
        for (auto& p : pieces_) {
            if (p && !p->source.isReserved() && !p->source.text.empty() &&
                !p->translation.sameLanguage() && p->translation.text.empty() && !p->source.hasNativeTranslation) {
                cands.push_back(p.get());
            }
        }
        const size_t keepFrom = (maxBackfill > 0 && cands.size() > maxBackfill)
            ? (cands.size() - maxBackfill) : (maxBackfill == 0 ? cands.size() : 0u);
        for (size_t i = 0; i < keepFrom; ++i) cands[i]->markTranslationSkipped(nowMs);
    }
    return notify(nowMs);
}

const CaptionCenterState& CaptionCenter::setTargetLanguage(const std::string& newTargetLanguage,
                                                           uint64_t nowMs,
                                                           size_t maxRetranslate) {
    const std::string effLang = newTargetLanguage.empty() ? "Simplified Chinese" : newTargetLanguage;
    if (effLang == targetLanguage_) return state();
    ++epoch_;
    targetLanguage_ = effLang;
    std::vector<CaptionPieceObj*> cands;
    for (auto& p : pieces_) {
        if (!p || p->source.isReserved()) continue;
        p->retargetLanguage(effLang, nowMs);
        if (!p->source.text.empty() && !p->translation.sameLanguage() && !p->source.hasNativeTranslation) {
            cands.push_back(p.get());
        }
    }
    const size_t keepFrom = (maxRetranslate > 0 && cands.size() > maxRetranslate)
        ? (cands.size() - maxRetranslate) : (maxRetranslate == 0 ? cands.size() : 0u);
    for (size_t i = 0; i < keepFrom; ++i) cands[i]->markTranslationSkipped(nowMs);
    return notify(nowMs);
}

const CaptionCenterState& CaptionCenter::setRouteCapability(bool canTranslateFlag, uint64_t nowMs) {
    if (canTranslate_ == canTranslateFlag) return state();
    canTranslate_ = canTranslateFlag;
    return notify(nowMs);
}

const CaptionCenterState& CaptionCenter::sealOpenTurns(uint64_t nowMs) {
    bool changed = false;
    std::vector<uint64_t> turnIds;
    turnIds.reserve(turns_.size());
    for (const auto& kv : turns_) turnIds.push_back(kv.first);
    for (uint64_t tid : turnIds) if (sealTurn(tid, nowMs, false)) changed = true;
    turns_.clear();
    activeSyntheticTurnId_ = 0;
    return changed ? notify(nowMs) : state();
}

const CaptionCenterState& CaptionCenter::sealForStop(uint64_t nowMs) {
    bool changed = false;
    std::vector<uint64_t> turnIds;
    turnIds.reserve(turns_.size());
    for (const auto& kv : turns_) turnIds.push_back(kv.first);
    for (uint64_t tid : turnIds) if (sealTurn(tid, nowMs, true)) changed = true;
    turns_.clear();
    activeSyntheticTurnId_ = 0;
    for (auto& p : pieces_) if (p && p->seal(nowMs, true)) changed = true;
    return changed ? notify(nowMs) : state();
}

const CaptionCenterState& CaptionCenter::reopenFailedTranslations(size_t maxRecent, uint64_t nowMs) {
    std::vector<CaptionPieceObj*> failed;
    for (auto& p : pieces_) {
        if (!p || p->source.isReserved() || p->source.text.empty() || p->source.hasNativeTranslation) continue;
        if (p->translation.sameLanguage() || !p->translation.text.empty()) continue;
        if (p->translation.status == CaptionTrackStatus::Final || p->translation.status == CaptionTrackStatus::Skipped) {
            failed.push_back(p.get());
        }
    }
    if (failed.empty()) return state();
    const size_t start = (maxRecent > 0 && failed.size() > maxRecent) ? (failed.size() - maxRecent) : 0u;
    bool changed = false;
    for (size_t i = start; i < failed.size(); ++i) {
        failed[i]->translation.status = CaptionTrackStatus::Idle;
        failed[i]->translation.basedOnSourceRev = 0;
        if (nowMs > 0) failed[i]->translation.updatedAtMs = nowMs;
        changed = true;
    }
    return changed ? notify(nowMs) : state();
}

CaptionTurnReservation CaptionCenter::reserveTurn(bool isContinuation,
                                                  uint64_t nowMs,
                                                  bool allowExtendTail,
                                                  bool allowExtendStreamingTail) {
    const CaptionPieceObj* visTail = nullptr;
    for (auto it = pieces_.rbegin(); it != pieces_.rend(); ++it) {
        if (*it && !(*it)->source.isReserved() && !(*it)->source.text.empty()) { visTail = it->get(); break; }
    }
    if (isContinuation && allowExtendTail && visTail) {
        const bool tailStreaming = visTail->snapshot().isStreaming(displayMode_, canTranslate());
        if ((!tailStreaming || allowExtendStreamingTail) && turns_.find(visTail->turnId) == turns_.end()) {
            return CaptionTurnReservation{
                visTail->turnId, visTail->id, true, visTail->source.text,
                visTail->translation.sameLanguage() ? std::string{} : visTail->translation.text
            };
        }
    }

    const uint64_t tid = ++syntheticTurnSeq_;
    const uint64_t pid = allocPieceId();
    insertPiece(pieces_.size(), std::make_unique<CaptionPieceObj>(
        pid, tid, nowMs, targetLanguage_, CaptionTrackStatus::Reserved, isContinuation));
    turns_.emplace(tid, CaptionAsrTurn(tid, nowMs, { pid }));
    return CaptionTurnReservation{ tid, pid, false, {}, {} };
}

const CaptionCenterState& CaptionCenter::discardReservedPiece(uint64_t pieceId, uint64_t nowMs) {
    const CaptionPieceObj* p = findPiecePtr(pieceId);
    if (!p) return state();
    const uint64_t tid = p->turnId;
    bool wasVis = false;
    removePiece(pieceId, &wasVis);
    auto tit = turns_.find(tid);
    if (tit != turns_.end()) {
        tit->second.detachEvictedPiece(pieceId);
        if (tit->second.pieceIds().empty()) turns_.erase(tit);
    }
    return wasVis ? notify(nowMs) : state();
}

const CaptionCenterState& CaptionCenter::onAsrRetracted(const CaptionAsrTurnRetracted& ev) {
    const uint64_t tid = resolveTurnId(ev.turnId);
    const bool changed = retractTurn(tid, ev.retractCommitted, ev.nowMs);
    if (ev.retractCommitted && tid == activeSyntheticTurnId_) activeSyntheticTurnId_ = 0;
    return changed ? notify(ev.nowMs) : state();
}

const CaptionCenterState& CaptionCenter::onAsrUpdated(const CaptionAsrTurnUpdated& ev) {
    const uint64_t tid = resolveTurnId(ev.turnId);
    if (trimCaptionWhitespace(ev.text).empty()) {
        bool changed = false;
        auto tit = turns_.find(tid);
        if (ev.isFinal && tit != turns_.end()) {
            changed = tit->second.hasSplits() ? sealTurn(tid, ev.nowMs, false) : retractTurn(tid, true, ev.nowMs);
            turns_.erase(tid);
        }
        if (ev.isFinal && tid == activeSyntheticTurnId_) activeSyntheticTurnId_ = 0;
        return changed ? notify(ev.nowMs) : state();
    }

    bool changed = false;
    CaptionAsrTurn& turn = getOrCreateTurn(tid, ev.nowMs, changed);

    auto allocTail = [&]() -> CaptionPieceObj* {
        const int anchorIdx = (turn.tailPieceId() != 0) ? indexOf(turn.tailPieceId()) : -1;
        const size_t insPos = (anchorIdx < 0) ? pieces_.size() : static_cast<size_t>(anchorIdx + 1);
        return insertPiece(insPos, std::make_unique<CaptionPieceObj>(
            allocPieceId(), tid, ev.nowMs, targetLanguage_,
            ev.isFinal ? CaptionTrackStatus::Final : CaptionTrackStatus::Streaming));
    };

    std::vector<uint64_t> droppedIds;
    if (turn.applyAsrFrame(ev, pieceById_, allocTail, targetLanguage_, droppedIds)) changed = true;
    for (uint64_t deadId : droppedIds) removePiece(deadId);
    if (trimToLimit()) changed = true;
    if (turn.isComplete()) {
        turns_.erase(tid);
        if (tid == activeSyntheticTurnId_) activeSyntheticTurnId_ = 0;
    }
    return changed ? notify(ev.nowMs) : state();
}

const CaptionCenterState& CaptionCenter::onNativeTurnUpdated(const CaptionNativeTurnUpdated& ev) {
    const uint64_t tid = resolveTurnId(ev.turnId);
    if (ev.segments.empty() && trimCaptionWhitespace(ev.sourceText).empty()) {
        bool changed = false;
        if (ev.sourceFinal) {
            auto tit = turns_.find(tid);
            if (ev.preserveOnEmpty && tit != turns_.end() && !tit->second.pieceIds().empty()) {
                const auto pids = tit->second.pieceIds();
                for (uint64_t pid : pids) {
                    CaptionPieceObj* p = findPiecePtr(pid);
                    if (p && !p->source.isReserved() && !p->source.text.empty()) changed = p->seal(ev.nowMs, true) || changed;
                    else if (p) { removePiece(pid); changed = true; }
                }
            } else {
                changed = retractTurn(tid, true, ev.nowMs);
            }
            turns_.erase(tid);
            if (tid == activeSyntheticTurnId_) activeSyntheticTurnId_ = 0;
        }
        return changed ? notify(ev.nowMs) : state();
    }

    auto tit = turns_.find(tid);
    if (tit == turns_.end()) {
        std::vector<uint64_t> initIds;
        for (const auto& p : pieces_) if (p && p->turnId == tid) initIds.push_back(p->id);
        tit = turns_.emplace(tid, CaptionAsrTurn(tid, ev.nowMs, initIds)).first;
    }
    CaptionAsrTurn& turn = tit->second;

    auto allocNative = [&](uint64_t splitParentId, uint64_t insertAfterId) -> CaptionPieceObj* {
        auto obj = std::make_unique<CaptionPieceObj>(
            allocPieceId(), tid, ev.nowMs, targetLanguage_,
            CaptionTrackStatus::Streaming, splitParentId == 0 ? ev.isContinuation : false, splitParentId);
        if (splitParentId == 0 || insertAfterId == 0) return insertPiece(pieces_.size(), std::move(obj));
        const int idx = indexOf(insertAfterId);
        return insertPiece(idx < 0 ? pieces_.size() : static_cast<size_t>(idx + 1), std::move(obj));
    };

    std::vector<uint64_t> droppedIds;
    bool changed = turn.applyNativeFrame(ev, pieceById_, allocNative, targetLanguage_, droppedIds);
    for (uint64_t deadId : droppedIds) removePiece(deadId);
    if (trimToLimit()) changed = true;
    if (turn.isComplete()) {
        turns_.erase(tid);
        if (tid == activeSyntheticTurnId_) activeSyntheticTurnId_ = 0;
    }
    return changed ? notify(ev.nowMs) : state();
}

const CaptionCenterState& CaptionCenter::onLlmStreamDelta(const CaptionLlmStreamDelta& ev) {
    if (ev.epoch != epoch_) return state();
    CaptionPieceObj* p = findPiecePtr(ev.pieceId);
    if (!p) return state();
    return p->onLlmStream(ev.jobId, ev.deltaPreview, ev.isFinalJob, isOpenTailOfTurn(p->id), ev.nowMs)
        ? notifyPreviewDelta(*p, ev.nowMs) : state();
}

const CaptionCenterState& CaptionCenter::onLlmProposalCompleted(const CaptionLlmProposalCompleted& ev) {
    if (ev.epoch != epoch_) return state();
    CaptionPieceObj* p = findPiecePtr(ev.pieceId);
    if (!p || !p->acceptsJob(ev.jobId)) return state();

    const std::string effTarget = ev.targetLanguage.empty() ? targetLanguage_ : ev.targetLanguage;
    if (!ev.ok) {
        return p->onLlmFailed(ev.jobId, ev.basedOnSourceRev, ev.isFinalJob, ev.nowMs)
            ? notify(ev.nowMs) : state();
    }

    if (ev.mergePrev) {
        if (ev.prevPieceId != 0 && tryApplyMergePrev(*p, ev, effTarget)) {
            trimToLimit();
            return notify(ev.nowMs);
        }
        p->rejectMergeAttempt(ev.jobId, ev.isFinalJob, ev.nowMs);
        return notify(ev.nowMs);
    }

    if (!ev.segments.empty()) {
        const std::string effSent = ev.sentSource.empty() ? p->source.text : ev.sentSource;
        if (tryApplySegmentsOnPiece(*p, ev.jobId, ev.basedOnSourceRev, effSent,
                                    ev.segments, ev.tailTranslation, ev.tailSameLanguage,
                                    ev.isFinalJob, effTarget, ev.model, ev.nowMs)) {
            trimToLimit();
            return notify(ev.nowMs);
        }
        return p->onLlmSettled(ev.jobId, ev.basedOnSourceRev, ev.sentSource,
                               {}, false, /*noOp=*/true, ev.isFinalJob,
                               isOpenTailOfTurn(p->id), effTarget, ev.model, ev.nowMs)
            ? notify(ev.nowMs) : state();
    }

    return p->onLlmSettled(ev.jobId, ev.basedOnSourceRev, ev.sentSource,
                           ev.translation, ev.sameLanguage, ev.noOp,
                           ev.isFinalJob, isOpenTailOfTurn(p->id),
                           effTarget, ev.model, ev.nowMs)
        ? notify(ev.nowMs) : state();
}

const CaptionCenterState& CaptionCenter::applyTurnUpdate(const CaptionTurnUpdate& upd, uint64_t nowMs) {
    const bool inFin = upd.hasDualTrackFinality ? upd.inputFinalized : upd.isFinal;
    const bool outFin = upd.hasDualTrackFinality ? upd.outputFinalized : upd.isFinal;

    if (upd.retractOpenTurn) {
        return onAsrRetracted(CaptionAsrTurnRetracted{ upd.turnId, inFin, nowMs });
    }
    if (upd.hasNativeTranslation) {
        CaptionNativeTurnUpdated ev;
        ev.turnId = upd.turnId;
        ev.sourceText = upd.fullText;
        ev.translationText = upd.nativeTranslation;
        ev.stablePrefix = upd.stablePrefix;
        ev.language = upd.detectedLanguageCode;
        ev.sameLanguage = !upd.detectedLanguageCode.empty() &&
                          captionLanguageTagsMatch(upd.detectedLanguageCode, targetLanguage_);
        ev.sourceFinal = inFin;
        ev.translationFinal = outFin;
        ev.nowMs = nowMs;
        return onNativeTurnUpdated(ev);
    }

    CaptionAsrTurnUpdated ev;
    ev.turnId = upd.turnId;
    ev.text = upd.fullText;
    ev.isFinal = inFin;
    ev.stablePrefix = upd.stablePrefix;
    ev.language = upd.detectedLanguageCode;
    ev.speakerPaused = upd.speakerPaused;
    ev.nowMs = nowMs;
    return onAsrUpdated(ev);
}

std::vector<CaptionSegment> CaptionCenter::segments() const {
    const auto& st = state();
    std::vector<CaptionSegment> out;
    out.reserve(st.pieces.size());
    for (const auto& p : st.pieces) if (p.isVisible()) out.push_back(p.toSegment(st.displayMode, st.canTranslate));
    return out;
}

void CaptionCenter::populateViewSnapshot(CaptionViewSnapshot& ioSnap) const {
    const auto& st = state();
    ioSnap.epoch = st.epoch;
    ioSnap.version = st.version;
    ioSnap.lastSpeechMs = st.lastActivityMs;
    ioSnap.segments.clear();
    ioSnap.segments.reserve(st.pieces.size());
    for (const auto& p : st.pieces) {
        if (p.isVisible()) ioSnap.segments.push_back(p.toSegment(ioSnap.displayMode, st.canTranslate));
    }
}

std::string CaptionCenter::buildContextReasonerTranscript(size_t maxTurns, size_t maxBytes) const {
    if (maxTurns == 0 || maxBytes == 0) return {};
    std::vector<std::string> lines;
    for (auto it = pieces_.rbegin(); it != pieces_.rend() && lines.size() < maxTurns; ++it) {
        const CaptionPieceObj* p = it->get();
        if (!p || p->source.isReserved() || p->source.text.empty() || !p->source.isFinal()) continue;
        std::string line = p->source.text;
        if (!p->translation.sameLanguage() && !p->translation.text.empty()) line += " -> " + p->translation.text;
        lines.push_back(std::move(line));
    }
    std::reverse(lines.begin(), lines.end());
    std::string out;
    size_t used = 0;
    for (size_t i = lines.size(); i > 0; --i) {
        const size_t add = lines[i - 1u].size() + (out.empty() ? 0u : 1u);
        if (!out.empty() && used + add > maxBytes) break;
        out = out.empty() ? lines[i - 1u] : (lines[i - 1u] + "\n" + out);
        used += add;
    }
    if (out.size() > maxBytes) out = truncateUtf8Bytes(out, maxBytes);
    return out;
}

std::string CaptionCenter::buildRecentFinalizedSourcePrompt(size_t maxTurns,
                                                            size_t maxBytes,
                                                            uint64_t excludePieceId,
                                                            uint64_t nowMs,
                                                            uint64_t maxAgeMs) const {
    if (maxTurns == 0 || maxBytes == 0) return {};
    std::vector<std::string> parts;
    for (auto it = pieces_.rbegin(); it != pieces_.rend() && parts.size() < maxTurns; ++it) {
        const CaptionPieceObj* p = it->get();
        if (!p || p->id == excludePieceId || p->source.isReserved() || !p->source.isFinal() || p->source.text.empty()) {
            continue;
        }
        if (nowMs > 0 && maxAgeMs > 0 && p->source.updatedAtMs > 0 && nowMs > p->source.updatedAtMs + maxAgeMs) break;
        parts.push_back(p->source.text);
    }
    std::reverse(parts.begin(), parts.end());
    std::string joined;
    for (const auto& s : parts) {
        if (!joined.empty()) joined.push_back(' ');
        joined += s;
    }
    if (joined.size() <= maxBytes) return joined;
    size_t cut = joined.size() - maxBytes;
    while (cut < joined.size() && (static_cast<unsigned char>(joined[cut]) & 0xC0u) == 0x80u) ++cut;
    return trimCaptionWhitespace(joined.substr(cut));
}

uint64_t CaptionCenter::resolveTurnId(uint64_t turnId) {
    if (turnId != 0) return turnId;
    if (activeSyntheticTurnId_ == 0) activeSyntheticTurnId_ = ++syntheticTurnSeq_;
    return activeSyntheticTurnId_;
}

CaptionPieceObj* CaptionCenter::insertPiece(size_t index, std::unique_ptr<CaptionPieceObj> piece) {
    CaptionPieceObj* raw = piece.get();
    pieceById_[raw->id] = raw;
    const size_t pos = std::min(index, pieces_.size());
    pieces_.insert(pieces_.begin() + static_cast<std::ptrdiff_t>(pos), std::move(piece));
    return raw;
}

bool CaptionCenter::removePiece(uint64_t pieceId, bool* outWasVisible) {
    if (outWasVisible) *outWasVisible = false;
    auto it = pieceById_.find(pieceId);
    if (it == pieceById_.end()) return false;
    if (outWasVisible && it->second) *outWasVisible = !it->second->source.isReserved();
    pieceById_.erase(it);
    const int idx = indexOf(pieceId);
    if (idx >= 0) pieces_.erase(pieces_.begin() + idx);
    return true;
}

bool CaptionCenter::trimToLimit() {
    bool changed = false;
    size_t visibleCount = 0;
    for (const auto& p : pieces_) if (p && !p->source.isReserved()) ++visibleCount;
    while (visibleCount > kMaxPieces && !pieces_.empty()) {
        std::unique_ptr<CaptionPieceObj> removed = std::move(pieces_.front());
        pieces_.erase(pieces_.begin());
        if (!removed) continue;
        pieceById_.erase(removed->id);
        auto tit = turns_.find(removed->turnId);
        if (tit != turns_.end()) tit->second.detachEvictedPiece(removed->id);
        if (!removed->source.isReserved()) { --visibleCount; changed = true; }
    }
    return changed;
}

CaptionAsrTurn& CaptionCenter::getOrCreateTurn(uint64_t turnId, uint64_t nowMs, bool& outEvictedChanged) {
    auto it = turns_.find(turnId);
    if (it != turns_.end()) return it->second;
    if (turns_.size() >= kMaxActiveTurns) {
        uint64_t oldestTid = turns_.begin()->first;
        uint64_t oldestMs = turns_.begin()->second.lastUpdateMs;
        for (const auto& kv : turns_) {
            if (kv.second.lastUpdateMs < oldestMs) { oldestMs = kv.second.lastUpdateMs; oldestTid = kv.first; }
        }
        if (sealTurn(oldestTid, nowMs, false)) outEvictedChanged = true;
        turns_.erase(oldestTid);
    }
    return turns_.emplace(turnId, CaptionAsrTurn(turnId, nowMs)).first->second;
}

bool CaptionCenter::sealTurn(uint64_t turnId, uint64_t nowMs, bool forceTranslationFinal) {
    auto tit = turns_.find(turnId);
    if (tit == turns_.end()) return false;
    bool changed = false;
    const auto pids = tit->second.pieceIds();
    for (uint64_t pid : pids) {
        CaptionPieceObj* p = findPiecePtr(pid);
        if (!p) continue;
        if (p->source.isReserved() && p->source.text.empty()) removePiece(pid);
        else if (p->seal(nowMs, forceTranslationFinal || !canTranslate())) changed = true;
    }
    return changed;
}

bool CaptionCenter::retractTurn(uint64_t turnId, bool retractCommitted, uint64_t nowMs) {
    auto tit = turns_.find(turnId);
    if (tit == turns_.end()) return false;
    std::vector<uint64_t> removeIds;
    bool turnDone = false;
    bool changed = tit->second.retract(retractCommitted, pieceById_, nowMs, removeIds, turnDone);
    for (uint64_t pid : removeIds) {
        bool wasVis = false;
        if (removePiece(pid, &wasVis) && wasVis) changed = true;
    }
    if (turnDone) turns_.erase(turnId);
    return changed;
}

bool CaptionCenter::tryApplySegmentsOnPiece(CaptionPieceObj& p,
                                            uint64_t jobId,
                                            uint64_t basedOnSourceRev,
                                            const std::string& sentSource,
                                            const std::vector<CaptionTranslatedSegment>& segments,
                                            const std::string& tailTranslation,
                                            bool tailSameLanguage,
                                            bool isFinalJob,
                                            const std::string& targetLanguage,
                                            const std::string& model,
                                            uint64_t nowMs) {
    const std::string curSrc = p.source.text;
    if (curSrc.empty() || segments.empty()) return false;

    const bool isOpenTail = isOpenTailOfTurn(p.id) && !isFinalJob && !p.source.isFinal();
    const std::string cleanSent = trimCaptionWhitespace(sentSource);
    const bool coversCurrent = (basedOnSourceRev >= p.source.rev) || (!cleanSent.empty() && cleanSent == curSrc);
    if (!isOpenTail && (!coversCurrent || p.translation.isFinal())) return false;

    std::vector<CaptionTranslatedSegment> workSegments = segments;
    std::string effTailTr = trimCaptionWhitespace(tailTranslation);
    bool effTailSame = tailSameLanguage;

    if (isOpenTail && !cleanSent.empty()) {
        std::vector<size_t> sentCuts;
        if (locateCaptionSegmentCuts(cleanSent, workSegments, sentCuts) && sentCuts.back() >= cleanSent.size()) {
            CaptionTranslatedSegment lastSeg = std::move(workSegments.back());
            workSegments.pop_back();
            if (effTailTr.empty() && !effTailSame) {
                effTailSame = lastSeg.sameLanguage;
                effTailTr = effTailSame ? std::string{} : trimCaptionWhitespace(lastSeg.translation);
            }
            if (workSegments.empty()) {
                p.onLlmSettled(jobId, basedOnSourceRev, sentSource,
                               effTailSame ? std::string{} : effTailTr, effTailSame,
                               !effTailSame && effTailTr.empty(),
                               false, true, targetLanguage, model, nowMs);
                return true;
            }
        }
    }

    std::vector<size_t> sentCutsForExact;
    const bool hasSentCuts = !cleanSent.empty() && locateCaptionSegmentCuts(cleanSent, workSegments, sentCutsForExact);

    std::vector<size_t> cuts;
    if (!locateCaptionSegmentCuts(curSrc, workSegments, cuts)) {
        if (!cleanSent.empty() && cleanSent != curSrc && hasSentCuts) {
            cuts = projectCaptionOffsets(cleanSent, curSrc, sentCutsForExact);
        }
        if (cuts.empty()) return false;
    }

    const int pIdx = indexOf(p.id);
    if (pIdx < 0) return false;

    size_t lastCut = cuts.back();
    std::string remainder = (lastCut < curSrc.size()) ? trimCaptionWhitespace(curSrc.substr(lastCut)) : std::string{};
    if (isOpenTail && remainder.empty()) {
        if (workSegments.size() == 1u) {
            const auto& seg0 = workSegments[0];
            p.onLlmSettled(jobId, basedOnSourceRev, sentSource,
                           seg0.sameLanguage ? std::string{} : seg0.translation,
                           seg0.sameLanguage, false, false, true, targetLanguage, model, nowMs);
            return true;
        }
        CaptionTranslatedSegment tailSeg = std::move(workSegments.back());
        workSegments.pop_back();
        effTailSame = tailSeg.sameLanguage;
        effTailTr = effTailSame ? std::string{} : trimCaptionWhitespace(tailSeg.translation);
        cuts.pop_back();
        lastCut = cuts.back();
        remainder = (lastCut < curSrc.size()) ? trimCaptionWhitespace(curSrc.substr(lastCut)) : std::string{};
    }

    if (workSegments.size() == 1u && remainder.empty() && !isOpenTail) {
        p.commitSegment(curSrc, workSegments[0], jobId, targetLanguage, model, nowMs);
        return true;
    }

    const size_t parentConfirmedBytes = p.source.confirmedBytes;
    p.commitSegment(curSrc.substr(0, std::min(cuts[0], curSrc.size())),
                    workSegments[0], jobId, targetLanguage, model, nowMs);

    size_t insIdx = static_cast<size_t>(pIdx + 1);
    std::vector<uint64_t> replacementIds{ p.id };
    std::vector<size_t> localCuts;

    for (size_t idx = 1; idx < workSegments.size(); ++idx) {
        const size_t s0 = std::min(cuts[idx - 1u], curSrc.size());
        const size_t s1 = std::min(cuts[idx], curSrc.size());
        const std::string segSlice = (s1 > s0) ? trimCaptionWhitespace(curSrc.substr(s0, s1 - s0)) : std::string{};
        if (segSlice.empty()) continue;
        localCuts.push_back(s0);
        CaptionPieceObj childVal = p.spawnCommittedChild(
            allocPieceId(), segSlice, workSegments[idx], jobId, targetLanguage, model, nowMs);
        CaptionPieceObj* inserted = insertPiece(insIdx++, std::make_unique<CaptionPieceObj>(std::move(childVal)));
        replacementIds.push_back(inserted->id);
    }

    if (!remainder.empty()) {
        localCuts.push_back(lastCut);
        const bool tailIsFinal = !isOpenTail;
        std::string sentRem;
        if (hasSentCuts && workSegments.size() <= sentCutsForExact.size()) {
            const size_t sc = sentCutsForExact[workSegments.size() - 1u];
            if (sc < cleanSent.size()) sentRem = trimCaptionWhitespace(cleanSent.substr(sc));
        }
        const bool exactRem = !sentRem.empty() && (sentRem == remainder);
        const size_t tailConf = (parentConfirmedBytes > lastCut) ? (parentConfirmedBytes - lastCut) : 0u;
        CaptionPieceObj tailVal = p.spawnTailChild(
            allocPieceId(), remainder, tailConf, tailIsFinal, exactRem,
            effTailTr, effTailSame, jobId, targetLanguage, model, nowMs);
        CaptionPieceObj* insertedTail = insertPiece(insIdx, std::make_unique<CaptionPieceObj>(std::move(tailVal)));
        replacementIds.push_back(insertedTail->id);
    }

    auto tit = turns_.find(p.turnId);
    if (tit != turns_.end()) {
        tit->second.recordPieceSplit(p.id, replacementIds, localCuts);
        if (tit->second.isComplete()) turns_.erase(tit);
    }
    return true;
}

bool CaptionCenter::tryApplyMergePrev(CaptionPieceObj& cur,
                                      const CaptionLlmProposalCompleted& ev,
                                      const std::string& targetLanguage) {
    if (cur.mergeDisallowed()) return false;
    const int curIdx = indexOf(cur.id);
    if (curIdx <= 0) return false;
    CaptionPieceObj* prev = pieces_[static_cast<size_t>(curIdx - 1)].get();
    if (!prev || prev->id != ev.prevPieceId) return false;
    if (!prev->source.isFinal() || prev->translation.sameLanguage() || !prev->acceptsJob(ev.jobId)) return false;
    if ((ev.prevSourceRev != 0 && prev->source.rev != ev.prevSourceRev) ||
        (!ev.sentPrevSource.empty() && prev->source.text != trimCaptionWhitespace(ev.sentPrevSource))) {
        return false;
    }

    const bool isOpenTail = isOpenTailOfTurn(cur.id) && !ev.isFinalJob && !cur.source.isFinal();
    if (!ev.isFinalJob && !isOpenTail) return false;

    const std::string sep = ev.mergeSep.empty() ? std::string{} : std::string(" ");
    const std::string sentCur = trimCaptionWhitespace(ev.sentSource.empty() ? cur.source.text : ev.sentSource);
    const std::string mergedSent = trimCaptionWhitespace(prev->source.text + sep + sentCur);
    const std::string mergedCur = trimCaptionWhitespace(prev->source.text + sep + cur.source.text);

    if (ev.segments.empty()) {
        if (trimCaptionWhitespace(ev.translation).empty() && !ev.sameLanguage) return false;
        foldNeighborIntoPrev(*prev, cur, sep, mergedCur, isOpenTail, ev.nowMs);
        const bool exact = (mergedSent == mergedCur);
        prev->onLlmSettled(ev.jobId, exact ? prev->source.rev : 0ULL, mergedSent,
                           ev.translation, ev.sameLanguage, false,
                           (!isOpenTail) && exact, isOpenTail, targetLanguage, ev.model, ev.nowMs);
        return true;
    }

    std::vector<size_t> cutsInSent;
    const bool hasTail = !trimCaptionWhitespace(ev.tailTranslation).empty() || ev.tailSameLanguage;
    if (!locateCaptionSegmentCuts(mergedSent, ev.segments, cutsInSent) ||
        (cutsInSent[0] <= prev->source.text.size() && ev.segments.size() < 2u && !hasTail)) {
        return false;
    }

    foldNeighborIntoPrev(*prev, cur, sep, mergedCur, isOpenTail, ev.nowMs);
    return tryApplySegmentsOnPiece(*prev, ev.jobId, prev->source.rev, mergedSent, ev.segments,
                                   ev.tailTranslation, ev.tailSameLanguage,
                                   ev.isFinalJob || !isOpenTail, targetLanguage, ev.model, ev.nowMs);
}

void CaptionCenter::foldNeighborIntoPrev(CaptionPieceObj& prev,
                                         CaptionPieceObj& cur,
                                         const std::string& sep,
                                         const std::string& mergedCur,
                                         bool isOpenTail,
                                         uint64_t nowMs) {
    const uint64_t absorbedId = cur.id;
    const size_t curConfirmed = cur.source.confirmedBytes;
    const uint64_t curTurnId = cur.turnId;
    const size_t prevOrigLen = prev.source.text.size();
    removePiece(absorbedId);

    auto tit = turns_.find(curTurnId);
    const bool hasTurn = (tit != turns_.end());
    if (hasTurn && isOpenTail) {
        tit->second.adoptMergedPredecessor(prev, sep, mergedCur, /*captureRollback=*/true);
    } else if (hasTurn) {
        turns_.erase(tit);
    }

    const size_t mergedConf = !isOpenTail ? mergedCur.size() : (prevOrigLen + sep.size() + curConfirmed);
    prev.absorbMergedNeighbor(absorbedId, (hasTurn && isOpenTail) ? curTurnId : prev.turnId,
                              mergedCur, isOpenTail, mergedConf, nowMs);
}

} // namespace hoverdict
