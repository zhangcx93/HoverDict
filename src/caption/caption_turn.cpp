#include "caption/caption_center.h"

#include <algorithm>
#include <utility>

namespace hoverdict {

CaptionAsrTurn::CaptionAsrTurn(uint64_t id, uint64_t startTimestampMs, const std::vector<uint64_t>& initialPieceIds)
    : turnId(id)
    , startMs(startTimestampMs)
    , lastUpdateMs(startTimestampMs)
    , pieceIds_(initialPieceIds) {}

void CaptionAsrTurn::detachEvictedPiece(uint64_t pieceId) {
    auto it = std::find(pieceIds_.begin(), pieceIds_.end(), pieceId);
    if (it == pieceIds_.end()) return;
    const size_t idx = static_cast<size_t>(it - pieceIds_.begin());
    pieceIds_.erase(it);
    if (idx < internalCuts_.size()) {
        internalCuts_.erase(internalCuts_.begin() + static_cast<std::ptrdiff_t>(idx));
    } else if (!internalCuts_.empty()) {
        internalCuts_.pop_back();
    }
}

size_t CaptionAsrTurn::baseDocOffsetFor(uint64_t pieceId) const {
    auto it = std::find(pieceIds_.begin(), pieceIds_.end(), pieceId);
    if (it == pieceIds_.end()) return 0;
    const size_t idx = static_cast<size_t>(it - pieceIds_.begin());
    return skipCaptionWhitespace(documentText_, idx == 0 ? 0u : internalCuts_[idx - 1u]);
}

void CaptionAsrTurn::recordPieceSplit(uint64_t parentPieceId,
                                      const std::vector<uint64_t>& replacementPieceIds,
                                      const std::vector<size_t>& localCutOffsets) {
    auto it = std::find(pieceIds_.begin(), pieceIds_.end(), parentPieceId);
    if (it == pieceIds_.end()) return;
    const size_t idx = static_cast<size_t>(it - pieceIds_.begin());
    const size_t base = baseDocOffsetFor(parentPieceId);

    pieceIds_.erase(it);
    pieceIds_.insert(pieceIds_.begin() + static_cast<std::ptrdiff_t>(idx),
                     replacementPieceIds.begin(), replacementPieceIds.end());

    std::vector<size_t> globalCuts;
    globalCuts.reserve(localCutOffsets.size());
    for (size_t off : localCutOffsets) globalCuts.push_back(base + off);
    internalCuts_.insert(internalCuts_.begin() + static_cast<std::ptrdiff_t>(idx),
                         globalCuts.begin(), globalCuts.end());
}

void CaptionAsrTurn::adoptMergedPredecessor(const CaptionPieceObj& prevPiece,
                                            const std::string& joiner,
                                            const std::string& combinedDocText,
                                            bool captureRollback) {
    if (captureRollback && !mergeCheckpoint_.active) {
        mergeCheckpoint_ = prevPiece.captureCheckpoint();
    }
    mergedPrefix_ = prevPiece.source.text;
    mergedJoiner_ = joiner.empty() ? std::string{} : std::string(" ");
    documentText_ = combinedDocText;
    pieceIds_.assign(1u, prevPiece.id);
    internalCuts_.clear();
}

bool CaptionAsrTurn::applyAsrFrame(const CaptionAsrTurnUpdated& ev,
                                   std::unordered_map<uint64_t, CaptionPieceObj*>& piecesById,
                                   const std::function<CaptionPieceObj*()>& allocTailPiece,
                                   const std::string& targetLanguage,
                                   std::vector<uint64_t>& outDroppedIds) {
    outDroppedIds.clear();
    lastUpdateMs = ev.nowMs;
    if (!ev.language.empty()) language_ = ev.language;

    const std::string cleanRaw = trimCaptionWhitespace(ev.text);
    const std::string newDoc = (!mergedPrefix_.empty() && !cleanRaw.empty())
        ? (mergedPrefix_ + mergedJoiner_ + cleanRaw)
        : (!mergedPrefix_.empty() ? mergedPrefix_ : cleanRaw);

    size_t confirmedDocBytes = 0;
    if (ev.isFinal || ev.speakerPaused) {
        confirmedDocBytes = newDoc.size();
    } else {
        const size_t prefixOff = (!mergedPrefix_.empty() && !cleanRaw.empty())
            ? (mergedPrefix_.size() + mergedJoiner_.size())
            : mergedPrefix_.size();
        size_t rawConf = (ev.confirmedBytes < 0)
            ? 0u : std::min(cleanRaw.size(), static_cast<size_t>(ev.confirmedBytes));
        const std::string cleanStable = trimCaptionWhitespace(ev.stablePrefix);
        if (!cleanStable.empty() && cleanRaw.size() >= cleanStable.size() &&
            cleanRaw.compare(0, cleanStable.size(), cleanStable) == 0) {
            rawConf = std::max(rawConf, cleanStable.size());
        }
        confirmedDocBytes = (rawConf == 0 && !mergedPrefix_.empty())
            ? mergedPrefix_.size()
            : std::min(newDoc.size(), rawConf > 0 ? (prefixOff + rawConf) : 0u);
    }

    sourceFinal_ = ev.isFinal;
    if (!internalCuts_.empty() && newDoc != documentText_) {
        internalCuts_ = projectCaptionOffsets(documentText_, newDoc, internalCuts_);
    }
    documentText_ = newDoc;

    bool changed = false;
    if (pieceIds_.empty()) {
        pieceIds_.push_back(allocTailPiece()->id);
        changed = true;
    }

    size_t idx = 0;
    while (idx < pieceIds_.size()) {
        const uint64_t pid = pieceIds_[idx];
        auto pit = piecesById.find(pid);
        if (pit == piecesById.end() || !pit->second) { ++idx; continue; }
        CaptionPieceObj* p = pit->second;
        const size_t start = (idx == 0) ? 0u : internalCuts_[idx - 1u];
        const size_t end = (idx >= internalCuts_.size()) ? documentText_.size() : internalCuts_[idx];
        const bool isTail = (idx + 1u == pieceIds_.size());
        const std::string sliceText = (end > start && start < documentText_.size())
            ? trimCaptionWhitespace(documentText_.substr(start, std::min(end, documentText_.size()) - start))
            : std::string{};

        if (sliceText.empty() && pieceIds_.size() > 1u) {
            if (!isTail) {
                pieceIds_.erase(pieceIds_.begin() + static_cast<std::ptrdiff_t>(idx));
                if (idx < internalCuts_.size()) {
                    internalCuts_.erase(internalCuts_.begin() + static_cast<std::ptrdiff_t>(idx));
                }
                outDroppedIds.push_back(pid);
                changed = true;
                continue;
            }
            if (ev.isFinal) {
                pieceIds_.pop_back();
                if (!internalCuts_.empty()) internalCuts_.pop_back();
                outDroppedIds.push_back(pid);
                changed = true;
                break;
            }
            ++idx;
            continue;
        }

        const size_t localConf = (confirmedDocBytes > start)
            ? std::min(sliceText.size(), confirmedDocBytes - start) : 0u;
        const bool wasReserved = p->source.isReserved();
        if (p->onSourceFrame(sliceText, localConf, ev.isFinal || !isTail, language_,
                             isTail ? ev.speakerPaused : false, targetLanguage, ev.nowMs) || wasReserved) {
            changed = true;
        }
        ++idx;
    }
    return changed;
}

bool CaptionAsrTurn::applyNativeFrame(
    const CaptionNativeTurnUpdated& ev,
    std::unordered_map<uint64_t, CaptionPieceObj*>& piecesById,
    const std::function<CaptionPieceObj*(uint64_t splitParentId, uint64_t insertAfterId)>& allocPiece,
    const std::string& targetLanguage,
    std::vector<uint64_t>& outDroppedIds) {
    outDroppedIds.clear();
    lastUpdateMs = ev.nowMs;
    hasNativeTranslation_ = true;
    sourceFinal_ = ev.sourceFinal;
    translationFinal_ = ev.translationFinal;
    if (!ev.language.empty()) language_ = ev.language;

    std::vector<CaptionTranslatedSegment> segs = ev.segments;
    if (segs.empty()) {
        segs.push_back(CaptionTranslatedSegment{
            trimCaptionWhitespace(ev.sourceText),
            trimCaptionWhitespace(ev.translationText),
            ev.sameLanguage
        });
    }

    bool changed = false;
    if (pieceIds_.empty()) {
        pieceIds_.push_back(allocPiece(0, 0)->id);
        changed = true;
    }

    const uint64_t p0Id = pieceIds_[0];
    uint64_t prevId = p0Id;
    for (size_t k = 0; k < segs.size(); ++k) {
        CaptionPieceObj* pk = nullptr;
        if (k < pieceIds_.size()) {
            auto it = piecesById.find(pieceIds_[k]);
            pk = (it != piecesById.end()) ? it->second : nullptr;
            if (pk) prevId = pk->id;
        }
        if (!pk) {
            pk = allocPiece(p0Id, prevId);
            prevId = pk->id;
            if (k < pieceIds_.size()) pieceIds_[k] = pk->id;
            else pieceIds_.push_back(pk->id);
            changed = true;
        }

        const std::string cleanSegSrc = trimCaptionWhitespace(segs[k].source);
        const size_t conf = ev.sourceFinal
            ? cleanSegSrc.size()
            : (ev.confirmedBytes >= 0
                ? std::min(cleanSegSrc.size(), static_cast<size_t>(ev.confirmedBytes))
                : std::min(cleanSegSrc.size(), trimCaptionWhitespace(ev.stablePrefix).size()));
        if (pk->onSourceFrame(segs[k].source, conf, ev.sourceFinal, language_, false,
                              targetLanguage, ev.nowMs, /*hasNativeTranslation=*/true)) {
            changed = true;
        }
        if (pk->onNativeTranslation(segs[k].translation, ev.translationFinal,
                                    segs[k].sameLanguage || ev.sameLanguage,
                                    targetLanguage, ev.nowMs)) {
            changed = true;
        }
    }

    while (pieceIds_.size() > segs.size()) {
        outDroppedIds.push_back(pieceIds_.back());
        pieceIds_.pop_back();
        changed = true;
    }
    return changed;
}

bool CaptionAsrTurn::retract(bool retractCommitted,
                             std::unordered_map<uint64_t, CaptionPieceObj*>& piecesById,
                             uint64_t nowMs,
                             std::vector<uint64_t>& outRemoveIds,
                             bool& outTurnDone) {
    outRemoveIds.clear();
    if (retractCommitted && mergeCheckpoint_.active) {
        for (uint64_t pid : pieceIds_) {
            if (pid != mergeCheckpoint_.pieceId) outRemoveIds.push_back(pid);
        }
        auto it = piecesById.find(mergeCheckpoint_.pieceId);
        CaptionPieceObj* prevP = (it != piecesById.end()) ? it->second : nullptr;
        if (prevP) prevP->restoreCheckpoint(mergeCheckpoint_, nowMs);
        outTurnDone = true;
        return (prevP != nullptr) || !outRemoveIds.empty();
    }

    if (retractCommitted) {
        outRemoveIds = pieceIds_;
        outTurnDone = true;
        return false;
    }

    while (!pieceIds_.empty()) {
        const uint64_t tailId = pieceIds_.back();
        auto it = piecesById.find(tailId);
        if (it != piecesById.end() && it->second && it->second->source.isFinal()) break;
        pieceIds_.pop_back();
        if (internalCuts_.size() >= pieceIds_.size() && !internalCuts_.empty()) {
            internalCuts_.pop_back();
        }
        outRemoveIds.push_back(tailId);
    }
    outTurnDone = pieceIds_.empty();
    return false;
}

} // namespace hoverdict
