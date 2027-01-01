#include "caption/caption_center.h"
#include "common/toon.h"
#include "common/utf8.h"

#include <algorithm>
#include <utility>

namespace hoverdict {

// ===========================================================================
// 1. Shared `ToonWriter` / `ToonDoc` (`src/common/toon.h`) Window Codec
// ===========================================================================

std::string CaptionLlmWindowRequest::focusSource() const {
    for (auto it = pieces.rbegin(); it != pieces.rend(); ++it) {
        if (it->id == focusId) return it->source;
    }
    return {};
}

std::string CaptionLlmWindowRequest::mergeableSource() const {
    if (mergeableId == 0) return {};
    for (const auto& p : pieces) {
        if (p.id == mergeableId) return p.source;
    }
    return {};
}

std::string CaptionLlmWindowRequest::toToon() const {
    ToonWriter w;
    w.setStr("to", targetLanguage);
    w.setUint("focus", focusId);
    if (mergeableId != 0) w.setUint("prev_id", mergeableId);
    else w.setNull("prev_id");

    ToonMutArr arr = w.addArray("pieces");
    for (const auto& p : pieces) {
        ToonMutObj row = arr.addObj();
        row.setUint("id", p.id);
        row.setStr("st", p.isFinal ? "F" : "S");
        row.setStr("s", p.source);
        if (p.hasTranslation) row.setStr("t", p.translation);
        else row.setNull("t");
    }
    return w.encode(ToonDelimiter::Tab, 2);
}

std::string buildCaptionToonSystemPrompt(const std::string& targetLanguage,
                                         const std::string& sceneContextBlock) {
    const std::string dest = targetLanguage.empty() ? "Simplified Chinese" : targetLanguage;
    std::string prompt =
        "Live Caption TOON engine -> " + dest +
        ". Input: to, focus, prev_id, pieces[N\t]{id\tst\ts\tt} (F=final, S=streaming; prior rows=read-only context).\n"
        "CRITICAL: Output raw TOON ONLY starting with `merge: ` (no prose, no fences, NEVER echo `to:` or `pieces`).\n"
        "1) 1 sentence (including comma clauses, or S before 2nd sentence):\n"
        "merge: false\n"
        "translate: <true if foreign, false if already " + dest +
        " (incl. numbers/tech terms like Zen 4, Ryzen 7000, DDR5, LGA, AM5, CPU, CCTV, NAS — never echo/paraphrase " +
        dest + ")>\n"
        "t: <" + dest + " translation of focus s, or null if translate is false>\n"
        "2) Merge (ONLY when prev_id!=null, prev_id s broke mid-phrase without end punctuation, and focus s continues it in same foreign language; add `glue: true` only for no-space mid-token split like 5 + .7G):\n"
        "merge: true\n"
        "translate: true\n"
        "t: <" + dest + " translation of ONLY prev_id s + focus s>\n"
        "3) >=2 sentences separated by . ? ! \xE3\x80\x82 \xEF\xBC\x9F \xEF\xBC\x81 or standalone foreign+" + dest +
        " mix like 'Oh my god.'+" + dest +
        " (NEVER split commas; 1 item/sentence, replace 2 with item count; on S only split completed sentences followed by next sentence words):\n"
        "merge: false\n"
        "splits[2]:\n"
        "  - s: <verbatim sentence 1 from focus s>\n"
        "    translate: <true if foreign, false if " + dest + ">\n"
        "    t: <" + dest + " translation, or null>\n"
        "  - s: <verbatim sentence 2 from focus s>\n"
        "    translate: <true if foreign, false if " + dest + ">\n"
        "    t: <" + dest + " translation, or null>";

    const std::string cleanScene = trimAscii(sceneContextBlock);
    if (!cleanScene.empty()) {
        prompt += "\n" + cleanScene;
    }
    return prompt;
}

bool decodeCaptionToonStreamPreview(const std::string& rawToonPrefix, std::string& outPreview) {
    outPreview.clear();
    ToonDoc doc;
    if (!ToonDoc::parseLlm(rawToonPrefix, doc, nullptr, nullptr, /*allowLineTrimSalvage=*/false)) return false;
    const ToonVal root = doc.root();
    if (!root.isObj()) return false;
    const bool isMerge = root.get("merge").isTrue();
    const bool hasSplits = root.has("splits");
    const bool wantTranslate = root.get("translate").isTrue();
    if (!isMerge && !hasSplits && wantTranslate) {
        outPreview = root.getStr("t");
        if (!outPreview.empty() && outPreview.front() == '"') {
            std::string trimmed = trimAscii(rawToonPrefix);
            if (trimmed.size() >= 3u && trimmed.compare(trimmed.size() - 3u, 3u, "```") == 0) {
                trimmed = trimAscii(trimmed.substr(0, trimmed.size() - 3u));
            }
            if (trimmed.size() > outPreview.size() &&
                trimmed.compare(trimmed.size() - outPreview.size(), outPreview.size(), outPreview) == 0) {
                size_t k = trimmed.size() - outPreview.size();
                while (k > 0 && (trimmed[k - 1u] == ' ' || trimmed[k - 1u] == '\t')) --k;
                if (k > 0 && trimmed[k - 1u] == ':') {
                    std::string unescaped;
                    unescaped.reserve(outPreview.size() - 1u);
                    for (size_t i = 1u; i < outPreview.size(); ++i) {
                        if (outPreview[i] == '\\') {
                            if (i + 1u >= outPreview.size()) break;
                            const char esc = outPreview[++i];
                            switch (esc) {
                                case 'n': unescaped.push_back('\n'); break;
                                case 'r': unescaped.push_back('\r'); break;
                                case 't': unescaped.push_back('\t'); break;
                                case '"': unescaped.push_back('"'); break;
                                case '\\': unescaped.push_back('\\'); break;
                                default: unescaped.push_back(esc); break;
                            }
                        } else {
                            unescaped.push_back(outPreview[i]);
                        }
                    }
                    outPreview = std::move(unescaped);
                }
            }
        }
        return !outPreview.empty();
    }
    return false;
}

bool parseCaptionToonWindowResponse(const std::string& rawToon,
                                    const CaptionLlmEffect& effect,
                                    bool isFinalOverride,
                                    bool hasFinalOverride,
                                    const std::string& model,
                                    uint64_t nowMs,
                                    CaptionLlmProposalCompleted& outEvent) {
    outEvent = CaptionLlmProposalCompleted{};
    ToonDoc doc;
    if (!ToonDoc::parseLlm(rawToon, doc, nullptr, nullptr, /*allowLineTrimSalvage=*/false)) return false;
    const ToonVal root = doc.root();
    if (!root.isObj()) return false;

    const bool isFin = hasFinalOverride ? isFinalOverride : effect.isFinal;
    const bool doMerge = root.get("merge").isTrue();
    const bool validMergeTarget = doMerge && (effect.mergeablePieceId() != 0);
    const std::string sep = root.get("glue").isTrue() ? std::string{} : std::string(" ");

    std::vector<ToonVal> rows;
    const ToonVal rawSplits = root.get("splits");
    if (rawSplits.isArr()) {
        const size_t n = rawSplits.size();
        rows.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            const ToonVal elem = rawSplits.at(i);
            if (elem.isObj()) rows.push_back(elem);
        }
    }

    outEvent.epoch = effect.epoch;
    outEvent.jobId = effect.jobId;
    outEvent.pieceId = effect.pieceId;
    outEvent.basedOnSourceRev = effect.basedOnSourceRev;
    outEvent.sentSource = effect.sourceText();
    outEvent.ok = true;
    outEvent.isFinalJob = isFin;
    outEvent.mergePrev = doMerge;
    outEvent.mergeSep = sep;
    outEvent.prevPieceId = validMergeTarget ? effect.mergeablePieceId() : 0ULL;
    outEvent.prevSourceRev = validMergeTarget ? effect.mergeableSourceRev() : 0ULL;
    outEvent.sentPrevSource = validMergeTarget ? effect.mergeableSourceText() : std::string{};
    outEvent.targetLanguage = effect.targetLanguage();
    outEvent.model = model;
    outEvent.nowMs = nowMs;

    if (rows.size() >= 2u) {
        std::vector<CaptionTranslatedSegment> prefixSegs;
        prefixSegs.reserve(rows.size() - 1u);
        bool validPrefix = true;
        for (size_t i = 0; i + 1u < rows.size(); ++i) {
            const std::string sVal = rows[i].getStr("s");
            if (sVal.empty()) {
                validPrefix = false;
                break;
            }
            const bool itSame = rows[i].get("translate").isFalse();
            const std::string itTr = itSame ? std::string{} : rows[i].getStr("t");
            prefixSegs.push_back(CaptionTranslatedSegment{ sVal, itTr, itSame });
        }
        if (validPrefix && !prefixSegs.empty()) {
            const ToonVal& tailItem = rows.back();
            const bool tailSame = tailItem.get("translate").isFalse();
            outEvent.segments = std::move(prefixSegs);
            outEvent.tailSameLanguage = tailSame;
            outEvent.tailTranslation = tailSame ? std::string{} : tailItem.getStr("t");
            return true;
        }
    }

    const ToonVal srcItem = (rows.size() == 1u) ? rows[0] : root;
    const bool hasKnownKey = srcItem.has("translate") || srcItem.has("t") || root.has("merge");
    if (!hasKnownKey) return false;

    const bool isSame = srcItem.get("translate").isFalse();
    outEvent.sameLanguage = isSame;
    outEvent.translation = isSame ? std::string{} : srcItem.getStr("t");
    return true;
}

// ===========================================================================
// 2. Reactive `LlmTranslationWatcher`
// ===========================================================================

LlmTranslationWatcher::LlmTranslationWatcher(CaptionCenter& center,
                                             CaptionPacingPolicy policy,
                                             bool isStructuredBackend)
    : center_(center)
    , policy_(policy)
    , isStructuredBackend_(isStructuredBackend)
    , observedEpoch_(center.epoch()) {
    subId_ = center_.subscribe([this](const CaptionCenterState& st) { onStateChanged(st); },
                               /*includePreviewDeltas=*/false);
}

LlmTranslationWatcher::~LlmTranslationWatcher() {
    if (subId_ != 0) center_.unsubscribe(subId_);
}

std::vector<CaptionLlmEffect> LlmTranslationWatcher::drainEffects() {
    std::vector<CaptionLlmEffect> items;
    items.swap(outbox_);
    return items;
}

uint64_t LlmTranslationWatcher::computeSlotDueMs(const PieceWatchSlot& slot, bool& outHasDue) const {
    outHasDue = false;
    if (slot.inFlightJobId != 0 || !slot.hasPendingDirty) return 0;
    outHasDue = true;
    if (slot.lastSubmitMs == 0) return slot.dirtySinceMs + policy_.firstDelayMs;
    uint64_t due = slot.lastSubmitMs + policy_.cadenceMs;
    if (policy_.postCompleteDwellMs > 0 && slot.lastCompleteMs > 0) {
        due = std::max(due, slot.lastCompleteMs + policy_.postCompleteDwellMs);
    }
    return due;
}

uint64_t LlmTranslationWatcher::nextDueMs() const {
    uint64_t best = 0;
    for (const auto& kv : slots_) {
        bool hasDue = false;
        const uint64_t d = computeSlotDueMs(kv.second, hasDue);
        if (hasDue && (best == 0 || d < best)) {
            best = (d == 0) ? 1ULL : d;
        }
    }
    return best;
}

std::vector<CaptionLlmEffect> LlmTranslationWatcher::tick(uint64_t nowMs) {
    reconcile(center_.state(), nowMs);
    return drainEffects();
}

void LlmTranslationWatcher::resetInFlight() {
    const uint64_t ep = center_.epoch();
    for (auto& kv : slots_) {
        auto& slot = kv.second;
        if (slot.inFlightJobId != 0) {
            outbox_.push_back(CaptionLlmEffect{
                CaptionLlmEffectKind::Cancel, ep, slot.inFlightJobId, slot.pieceId
            });
            slot.inFlightJobId = 0;
            slot.inFlightIsFinal = false;
        }
        slot.lastSubmittedRev = 0;
        slot.lastSubmitMs = 0;
        slot.hasPendingDirty = false;
    }
}

void LlmTranslationWatcher::reconcileNow(uint64_t nowMs) {
    const auto& st = center_.state();
    reconcile(st, nowMs > 0 ? nowMs : st.lastActivityMs);
}

void LlmTranslationWatcher::onStateChanged(const CaptionCenterState& state) {
    reconcile(state, state.lastActivityMs);
}

void LlmTranslationWatcher::reconcile(const CaptionCenterState& state, uint64_t nowMs) {
    if (state.epoch != observedEpoch_) {
        for (const auto& kv : slots_) {
            if (kv.second.inFlightJobId != 0) {
                outbox_.push_back(CaptionLlmEffect{
                    CaptionLlmEffectKind::Cancel, observedEpoch_, kv.second.inFlightJobId, kv.second.pieceId
                });
            }
        }
        slots_.clear();
        observedEpoch_ = state.epoch;
    }

    std::unordered_map<uint64_t, const CaptionPieceSnapshot*> byId;
    byId.reserve(state.pieces.size());
    for (const auto& p : state.pieces) byId[p.id] = &p;

    for (auto it = slots_.begin(); it != slots_.end(); ) {
        const uint64_t pid = it->first;
        PieceWatchSlot& slot = it->second;
        auto pit = byId.find(pid);
        if (pit == byId.end()) {
            if (slot.inFlightJobId != 0) {
                outbox_.push_back(CaptionLlmEffect{
                    CaptionLlmEffectKind::Cancel, state.epoch, slot.inFlightJobId, pid
                });
            }
            it = slots_.erase(it);
            continue;
        }

        const CaptionPieceSnapshot& p = *pit->second;
        if (slot.inFlightJobId != 0) {
            if (p.translation.appliedJobId >= slot.inFlightJobId || p.translation.isSettledOrSkipped()) {
                if (!slot.inFlightIsFinal && p.translation.appliedJobId >= slot.inFlightJobId && nowMs > 0) {
                    slot.lastCompleteMs = nowMs;
                }
                slot.inFlightJobId = 0;
                slot.inFlightIsFinal = false;
            }
        }

        if (!p.needsLlmTranslation(state.displayMode, state.targetLanguage, state.canTranslate)) {
            if (slot.inFlightJobId != 0) {
                outbox_.push_back(CaptionLlmEffect{
                    CaptionLlmEffectKind::Cancel, state.epoch, slot.inFlightJobId, pid
                });
                slot.inFlightJobId = 0;
                slot.inFlightIsFinal = false;
            }
            slot.hasPendingDirty = false;
        }
        ++it;
    }

    if (!state.canTranslate) return;

    for (const auto& p : state.pieces) {
        if (!p.needsLlmTranslation(state.displayMode, state.targetLanguage, state.canTranslate)) continue;
        PieceWatchSlot& slot = slots_[p.id];
        slot.pieceId = p.id;

        if (p.source.isFinal()) {
            slot.hasPendingDirty = false;
            if (slot.inFlightJobId != 0) {
                if (slot.inFlightIsFinal && slot.inFlightSourceRev == p.source.rev) continue;
                if (!slot.inFlightIsFinal && isStructuredBackend_ && slot.inFlightSourceText == p.source.text) {
                    slot.inFlightIsFinal = true;
                    slot.inFlightSourceRev = p.source.rev;
                    outbox_.push_back(CaptionLlmEffect{
                        CaptionLlmEffectKind::PromoteToFinal,
                        state.epoch,
                        slot.inFlightJobId,
                        p.id,
                        p.source.rev,
                        true,
                        {}
                    });
                    continue;
                }
                outbox_.push_back(CaptionLlmEffect{
                    CaptionLlmEffectKind::Cancel, state.epoch, slot.inFlightJobId, p.id
                });
                slot.inFlightJobId = 0;
                slot.inFlightIsFinal = false;
            }
            submitForPiece(state, p, slot, /*isFinal=*/true, nowMs);
            continue;
        }

        if (slot.inFlightJobId != 0) {
            if (p.source.rev > slot.lastSubmittedRev) {
                if (!slot.hasPendingDirty) slot.dirtySinceMs = nowMs;
                slot.hasPendingDirty = true;
            }
            continue;
        }

        if (p.source.rev == slot.lastSubmittedRev && slot.lastSubmitMs != 0) {
            slot.hasPendingDirty = false;
            continue;
        }

        if (!slot.hasPendingDirty) {
            slot.dirtySinceMs = nowMs;
            slot.hasPendingDirty = true;
        }
        bool hasDue = false;
        const uint64_t dueMs = computeSlotDueMs(slot, hasDue);
        const bool immediate = p.source.speakerPaused || (p.splitFromId != 0 && slot.lastSubmitMs == 0);
        if (!immediate && hasDue && nowMs < dueMs) continue;
        submitForPiece(state, p, slot, /*isFinal=*/false, nowMs);
    }
}

void LlmTranslationWatcher::submitForPiece(const CaptionCenterState& state,
                                           const CaptionPieceSnapshot& p,
                                           PieceWatchSlot& slot,
                                           bool isFinal,
                                           uint64_t nowMs) {
    CaptionLlmWindowRequest window = center_.buildLlmWindow(
        p.id, nowMs, policy_.contextMaxPairs, policy_.mergeMaxPauseGapMs);
    if (!window.valid()) return;

    const uint64_t jobId = allocJobId();
    slot.lastSubmitMs = nowMs;
    slot.lastSubmittedRev = p.source.rev;
    slot.hasPendingDirty = false;
    slot.inFlightJobId = jobId;
    slot.inFlightIsFinal = isFinal;
    slot.inFlightSourceRev = p.source.rev;
    slot.inFlightSourceText = p.source.text;

    outbox_.push_back(CaptionLlmEffect{
        CaptionLlmEffectKind::Submit,
        state.epoch,
        jobId,
        p.id,
        p.source.rev,
        isFinal,
        std::move(window)
    });
}

} // namespace hoverdict
