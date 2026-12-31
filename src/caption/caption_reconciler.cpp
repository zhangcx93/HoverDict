#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "ai/ai_chat_transport.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace hoverdict {

namespace {

bool isPureAcousticNoiseOrEmpty(const std::string& trimmed, bool isTranslation) {
    if (trimmed.empty()) return true;
    if (!isTranslation && isExplicitAcousticNoiseTag(trimmed)) return true;
    return !hasCaptionSpokenToken(trimmed);
}

std::vector<std::string> splitSpaceWords(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && s[i] == ' ') ++i;
        size_t j = i;
        while (j < s.size() && s[j] != ' ') ++j;
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

bool isCjkUnspacedScriptCp(uint32_t cp) {
    return isCjkIdeographCp(cp) || isKanaCp(cp) || cp == 0x30FCu;
}

bool isCjkFullwidthPunctCp(uint32_t cp) {
    return (cp >= 0x3001u && cp <= 0x301Fu) ||
           (cp >= 0xFF01u && cp <= 0xFF0Fu) ||
           (cp >= 0xFF1Au && cp <= 0xFF20u) ||
           (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
           (cp >= 0xFF5Bu && cp <= 0xFF65u);
}

std::string stripSpuriousCjkSpaces(const std::string& s) {
    if (s.find(' ') == std::string::npos && s.find("\xE3\x80\x80") == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    uint32_t prevCp = 0;
    size_t i = 0;
    while (i < s.size()) {
        size_t next = i;
        const uint32_t cp = decodeUtf8Codepoint(s, next);
        if (cp == ' ' || cp == 0x3000u) {
            size_t j = next;
            uint32_t afterCp = 0;
            while (j < s.size()) {
                size_t probe = j;
                const uint32_t c = decodeUtf8Codepoint(s, probe);
                if (c != ' ' && c != 0x3000u) { afterCp = c; break; }
                j = probe;
            }
            const bool dropSpace =
                (prevCp == 0 || afterCp == 0) ||
                (isCjkUnspacedScriptCp(prevCp) && isCjkUnspacedScriptCp(afterCp)) ||
                (isCjkUnspacedScriptCp(prevCp) && isCjkFullwidthPunctCp(afterCp)) ||
                (isCjkFullwidthPunctCp(prevCp) && isCjkUnspacedScriptCp(afterCp)) ||
                (isCjkFullwidthPunctCp(prevCp) && isCjkFullwidthPunctCp(afterCp));
            if (!dropSpace) out.push_back(' ');
            i = j;
            continue;
        }
        out.append(s, i, next - i);
        prevCp = cp;
        i = next;
    }
    return out;
}

} // namespace

bool isExplicitAcousticNoiseTag(const std::string& raw) {
    const std::string low = toLowerAscii(trimAscii(raw));
    if (low.empty()) return false;
    static constexpr const char* kAcousticTags[] = {
        "[silence]", "(silence)", "[music]", "(music)", "[applause]", "(applause)",
        "[blank_audio]", "[inaudible]", "(inaudible)", "[noise]", "(noise)",
        "(laughter)", "[laughter]", "(laughing)", "[laughing]"
    };
    for (const char* tag : kAcousticTags) {
        if (low == tag) return true;
    }
    return false;
}

std::string sanitizeCaptionTranscript(std::string raw, bool streamingPartial, bool isTranslation, bool preserveNewlines) {
    if (raw.empty()) return {};
    raw = ai_detail::stripThinkBlocks(std::move(raw));

    const size_t openThink = raw.find("<think>");
    if (openThink != std::string::npos) {
        raw.erase(openThink);
    }

    auto sanitizeSingleLine = [&](const std::string& lineRaw) -> std::string {
        if (!isTranslation && stripWireProtocolArtifacts(lineRaw).empty() &&
            lineRaw.find("**") != std::string::npos) {
            return {};
        }
        std::string clean;
        clean.reserve(lineRaw.size());
        bool prevSpace = false;
        for (char c : lineRaw) {
            if (c == '\r' || c == '\n' || c == '\t') {
                if (!clean.empty() && !prevSpace) {
                    clean.push_back(' ');
                    prevSpace = true;
                }
            } else {
                clean.push_back(c);
                prevSpace = (c == ' ');
            }
        }
        if (!isTranslation) clean = stripWireProtocolArtifacts(clean);
        clean = normalizeCaptionRichText(trimAscii(clean), streamingPartial);
        return stripSpuriousCjkSpaces(clean);
    };

    if (!preserveNewlines || (raw.find('\n') == std::string::npos && raw.find('\r') == std::string::npos)) {
        std::string clean = sanitizeSingleLine(raw);
        if (isPureAcousticNoiseOrEmpty(clean, isTranslation)) return {};
        return clean;
    }

    std::string multi;
    multi.reserve(raw.size());
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t eol = raw.find('\n', pos);
        if (eol == std::string::npos) eol = raw.size();
        std::string line = sanitizeSingleLine(raw.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || isPureAcousticNoiseOrEmpty(line, isTranslation)) continue;
        if (!multi.empty()) multi.push_back('\n');
        multi += line;
    }
    if (isPureAcousticNoiseOrEmpty(multi, isTranslation)) return {};
    return multi;
}

std::string joinOverlapDedupedTranscript(const std::string& existingPrefix, const std::string& newSlice) {
    const std::string a = trimAscii(existingPrefix);
    const std::string b = trimAscii(newSlice);
    if (a.empty()) return b;
    if (b.empty()) return a;

    const std::string normA = normalizeCaptionCompareKey(a);
    const std::string normB = normalizeCaptionCompareKey(b);
    if (normB.empty()) return a;
    if (normA == normB) return (b.size() >= a.size()) ? b : a;
    const bool cjkMode = isUnspacedCjkUtf8(a) || isUnspacedCjkUtf8(b);
    if (cjkMode && normB.size() > normA.size() && normB.compare(0, normA.size(), normA) == 0) {
        return b;
    }

    if (!cjkMode) {
        auto wa = splitSpaceWords(a);
        auto wb = splitSpaceWords(b);
        if (!wa.empty() && wb.size() >= wa.size()) {
            bool prefixOk = true;
            for (size_t k = 0; k + 1u < wa.size(); ++k) {
                if (normalizeCaptionCompareKey(wa[k]) != normalizeCaptionCompareKey(wb[k])) {
                    prefixOk = false;
                    break;
                }
            }
            if (prefixOk) {
                const std::string nLastA = normalizeCaptionCompareKey(wa.back());
                const std::string nLastB = normalizeCaptionCompareKey(wb[wa.size() - 1u]);
                const bool exactLead = (nLastA == nLastB && wb.size() > wa.size());
                const bool stemCompletion =
                    (wa.size() >= 2u && countUtf8Codepoints(nLastA) >= 3u &&
                     nLastB.size() > nLastA.size() && nLastB.compare(0, nLastA.size(), nLastA) == 0);
                if (exactLead || stemCompletion) return b;
            }
        }
        const size_t maxK = std::min<size_t>({ 5, wa.size(), wb.size() });
        size_t overlapWords = 0;
        for (size_t k = maxK; k >= 1; --k) {
            bool match = true;
            for (size_t j = 0; j < k; ++j) {
                if (normalizeCaptionCompareKey(wa[wa.size() - k + j]) != normalizeCaptionCompareKey(wb[j])) {
                    match = false;
                    break;
                }
            }
            if (match) { overlapWords = k; break; }
        }
        std::string joined = a;
        while (joined.size() >= 3 && joined.compare(joined.size() - 3, 3, "...") == 0) {
            joined.erase(joined.size() - 3);
        }
        joined = trimAscii(joined);
        if (!joined.empty() && joined.back() == '.' &&
            (joined.size() < 2 || joined[joined.size() - 2] != '.') &&
            overlapWords < wb.size() && !wb[overlapWords].empty() &&
            wb[overlapWords][0] >= 'a' && wb[overlapWords][0] <= 'z') {
            joined.pop_back();
            joined = trimAscii(joined);
        }
        for (size_t j = overlapWords; j < wb.size(); ++j) {
            if (!joined.empty()) joined.push_back(' ');
            joined += wb[j];
        }
        return joined;
    }

    std::vector<size_t> bOffsets;
    for (size_t pos = 0; pos < b.size(); ) {
        bOffsets.push_back(pos);
        decodeUtf8Codepoint(b, pos);
    }
    bOffsets.push_back(b.size());
    const size_t maxChars = std::min<size_t>(6, bOffsets.size() > 0 ? bOffsets.size() - 1 : 0);
    const size_t minChars = (countUtf8Codepoints(normA) >= 2u && countUtf8Codepoints(normB) >= 2u) ? 2u : 1u;
    size_t skipBytesInB = 0;
    for (size_t k = maxChars; k >= minChars; --k) {
        const std::string bHeadNorm = normalizeCaptionCompareKey(b.substr(0, bOffsets[k]));
        if (!bHeadNorm.empty() && normA.size() >= bHeadNorm.size() &&
            normA.compare(normA.size() - bHeadNorm.size(), bHeadNorm.size(), bHeadNorm) == 0) {
            skipBytesInB = bOffsets[k];
            break;
        }
    }
    return a + b.substr(skipBytesInB);
}

ParsedCaptionTurn reconcileExtendedSentenceTurn(const std::string& prevOrig,
                                                const std::string& prevTrans,
                                                const ParsedCaptionTurn& incoming,
                                                bool isFinal) {
    if (incoming.explicitlyEmpty || prevOrig.empty()) return incoming;

    ParsedCaptionTurn out = incoming;
    const std::string normPrev = normalizeCaptionCompareKey(prevOrig);
    const std::string normInc  = normalizeCaptionCompareKey(incoming.original);

    if (incoming.original.empty()) {
        out.original = prevOrig;
    } else if (!normPrev.empty() && !normInc.empty()) {
        size_t ia = 0, ib = 0, commonLeadCps = 0;
        const size_t prevCps = countUtf8Codepoints(normPrev);
        const size_t incCps = countUtf8Codepoints(normInc);
        while (commonLeadCps < prevCps && ia < normPrev.size() && ib < normInc.size()) {
            if (decodeUtf8Codepoint(normPrev, ia) != decodeUtf8Codepoint(normInc, ib)) break;
            ++commonLeadCps;
        }
        if (!isFinal && incCps <= prevCps && commonLeadCps == incCps) {
            out.original = prevOrig;
        } else {
            out.original = joinOverlapDedupedTranscript(prevOrig, incoming.original);
        }
    }

    if (incoming.translation.empty()) {
        out.translation = prevTrans;
    } else if (!isFinal && !prevTrans.empty()) {
        const std::string normPrevT = normalizeCaptionCompareKey(prevTrans);
        const std::string normIncT  = normalizeCaptionCompareKey(incoming.translation);
        const bool extendsPrevT = !normPrevT.empty() && normIncT.size() > normPrevT.size() &&
                                  normIncT.compare(0, normPrevT.size(), normPrevT) == 0;
        if (!extendsPrevT) {
            out.translation = prevTrans;
        }
    }
    return out;
}

bool isPlausibleSpeechForAudioDuration(const std::string& candidateOrig,
                                       const std::string& priorPrefixOrig,
                                       double clipDurationSec) {
    if (candidateOrig.empty()) return false;
    const std::string normCand = normalizeCaptionCompareKey(candidateOrig);
    if (normCand.empty()) return false;

    const size_t candCps = countUtf8Codepoints(normCand);
    const size_t priorCps = countUtf8Codepoints(normalizeCaptionCompareKey(priorPrefixOrig));
    const size_t addedCps = (candCps > priorCps) ? (candCps - priorCps) : 0;
    if (addedCps == 0 && !priorPrefixOrig.empty()) return true;

    // Reject only physically impossible hallucination floods on tiny noise clips (never cap fast Kana or real repeats).
    const double sec = std::max(0.25, clipDurationSec);
    const size_t maxAllowedCps = static_cast<size_t>(sec * 65.0 + 24.0);
    return addedCps <= maxAllowedCps;
}

ParsedCaptionTurn parseCaptionProtocolText(const std::string& rawAcc,
                                           CaptionDisplayMode mode,
                                           bool streamingPartial) {
    ParsedCaptionTurn out;
    std::string cleaned = ai_detail::stripThinkBlocks(rawAcc);
    if (size_t openThink = cleaned.find("<think>"); openThink != std::string::npos) {
        cleaned.erase(openThink);
    }
    if (trimAscii(cleaned).empty()) return out;

    enum class Field { None, Orig, Trans };
    Field curField = Field::None;
    bool sawOrigTag = false;
    bool sawTransTag = false;
    bool rawOrigNonEmpty = false;
    std::string plainFallback;

    size_t pos = 0;
    while (pos < cleaned.size()) {
        size_t eol = cleaned.find('\n', pos);
        if (eol == std::string::npos) eol = cleaned.size();
        std::string line = trimAscii(cleaned.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty()) continue;

        if (asciiStartsWithIgnoreCase(line, "O:")) {
            out.sawStructuredTag = true;
            sawOrigTag = true;
            curField = Field::Orig;
            std::string val = trimAscii(line.substr(2));
            if (!val.empty()) rawOrigNonEmpty = true;
            if (toLowerAscii(val) == "[silence]" || toLowerAscii(val) == "none") {
                out.explicitlyEmpty = true;
                out.original.clear();
            } else if (!val.empty()) {
                if (!out.original.empty()) out.original.push_back('\n');
                out.original += val;
            }
        } else if (asciiStartsWithIgnoreCase(line, "T:")) {
            out.sawStructuredTag = true;
            sawTransTag = true;
            curField = Field::Trans;
            std::string val = trimAscii(line.substr(2));
            if (val == "S" || val == "s" || isSameLanguageCaptionSentinel(val)) {
                if (out.translation.empty()) out.explicitSameLanguage = true;
            } else if (!val.empty() && toLowerAscii(val) != "[silence]" && toLowerAscii(val) != "none") {
                out.explicitSameLanguage = false;
                if (!out.translation.empty()) out.translation.push_back('\n');
                out.translation += val;
            }
        } else if (toLowerAscii(line) == "[silence]") {
            out.explicitlyEmpty = true;
        } else if (out.sawStructuredTag) {
            if (curField == Field::Orig) {
                if (!out.original.empty()) out.original.push_back('\n');
                out.original += line;
            } else if (curField == Field::Trans) {
                if (!out.translation.empty()) out.translation.push_back('\n');
                out.translation += line;
            }
        } else {
            if (!plainFallback.empty()) plainFallback.push_back('\n');
            plainFallback += line;
        }
    }

    if (!out.sawStructuredTag && !plainFallback.empty()) {
        if (plainFallback == "O" || plainFallback == "T") return out;
        if (mode == CaptionDisplayMode::OriginalOnly) out.original = std::move(plainFallback);
        else out.translation = std::move(plainFallback);
    }

    out.original = sanitizeCaptionTranscript(std::move(out.original), streamingPartial, /*isTranslation=*/false, /*preserveNewlines=*/true);
    out.translation = sanitizeCaptionTranscript(std::move(out.translation), streamingPartial, /*isTranslation=*/true, /*preserveNewlines=*/true);
    if (!streamingPartial && mode != CaptionDisplayMode::OriginalOnly &&
        sawTransTag && !out.original.empty() && out.translation.empty()) {
        out.explicitSameLanguage = true;
    }
    if (out.original.empty() && out.translation.empty()) {
        if ((sawOrigTag && sawTransTag) || (sawOrigTag && rawOrigNonEmpty)) {
            out.explicitlyEmpty = true;
        }
    }
    return out;
}

std::vector<CaptionSegment> splitModelNewlineSegments(const CaptionSegment& seg) {
    auto splitLines = [](const std::string& s) {
        std::vector<std::string> lines;
        size_t pos = 0;
        while (pos < s.size()) {
            size_t eol = s.find('\n', pos);
            if (eol == std::string::npos) eol = s.size();
            std::string piece = trimAscii(s.substr(pos, eol - pos));
            pos = eol + 1;
            if (!piece.empty()) lines.push_back(std::move(piece));
        }
        return lines;
    };

    const auto origLines = splitLines(seg.original);
    const auto transLines = splitLines(seg.translation);
    if (origLines.size() <= 1u && transLines.size() <= 1u) return { seg };

    std::vector<CaptionSegment> parts;
    if (!origLines.empty() && origLines.size() == transLines.size()) {
        parts.reserve(origLines.size());
        for (size_t k = 0; k < origLines.size(); ++k) {
            CaptionSegment p = seg;
            p.original = origLines[k];
            p.translation = transLines[k];
            p.streaming = false;
            p.isContinuation = (k > 0) ? true : seg.isContinuation;
            parts.push_back(std::move(p));
        }
        return parts;
    }
    if (transLines.empty() && origLines.size() >= 2u) {
        parts.reserve(origLines.size());
        for (size_t k = 0; k < origLines.size(); ++k) {
            CaptionSegment p = seg;
            p.original = origLines[k];
            p.streaming = false;
            p.isContinuation = (k > 0) ? true : seg.isContinuation;
            parts.push_back(std::move(p));
        }
        return parts;
    }
    if (origLines.empty() && transLines.size() >= 2u) {
        parts.reserve(transLines.size());
        for (size_t k = 0; k < transLines.size(); ++k) {
            CaptionSegment p = seg;
            p.translation = transLines[k];
            p.streaming = false;
            p.isContinuation = (k > 0) ? true : seg.isContinuation;
            parts.push_back(std::move(p));
        }
        return parts;
    }
    return { seg };
}

void CaptionReconciler::clear() {
    segments_.clear();
    splitSegIds_.clear();
    splitOriginPairs_.clear();
    lastActivityMs_ = lastObservedTurnId_ = lastObservedTurnStartMs_ = 0;
    resetOpenTurnState();
}

CaptionSegment* CaptionReconciler::findById(uint64_t segId) {
    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (it->id == segId) return &(*it);
    }
    return nullptr;
}

uint64_t CaptionReconciler::effectiveOrderId(uint64_t segId) const {
    for (auto it = splitOriginPairs_.rbegin(); it != splitOriginPairs_.rend(); ++it) {
        if (it->first == segId) return it->second;
    }
    return segId;
}

void CaptionReconciler::recordSplitChildOrigin(uint64_t childId, uint64_t parentId) {
    if (childId == 0 || parentId == 0 || childId == parentId) return;
    const uint64_t rootId = effectiveOrderId(parentId);
    splitOriginPairs_.emplace_back(childId, rootId);
    if (splitOriginPairs_.size() > kMaxSegments * 2u) {
        splitOriginPairs_.erase(splitOriginPairs_.begin(),
                                splitOriginPairs_.begin() + static_cast<std::ptrdiff_t>(kMaxSegments));
    }
}

bool CaptionReconciler::hasAlreadySplitSegment(uint64_t segId) const {
    return std::find(splitSegIds_.begin(), splitSegIds_.end(), segId) != splitSegIds_.end();
}

void CaptionReconciler::markSegmentAsSplit(uint64_t segId) {
    if (segId == 0 || hasAlreadySplitSegment(segId)) return;
    splitSegIds_.push_back(segId);
    if (splitSegIds_.size() > kMaxSegments * 2u) {
        splitSegIds_.erase(splitSegIds_.begin(),
                           splitSegIds_.begin() + static_cast<std::ptrdiff_t>(kMaxSegments));
    }
}

CaptionSegment* CaptionReconciler::insertSegmentOrdered(CaptionSegment&& seg) {
    const uint64_t id = seg.id;
    const uint64_t orderId = effectiveOrderId(id);
    auto pos = segments_.end();
    while (pos != segments_.begin()) {
        auto prev = std::prev(pos);
        if (effectiveOrderId(prev->id) <= orderId) break;
        pos = prev;
    }
    segments_.insert(pos, std::move(seg));
    trimToLimit();
    return findById(id);
}

void CaptionReconciler::trimToLimit() {
    while (segments_.size() > kMaxSegments) {
        segments_.pop_front();
    }
}

uint64_t CaptionReconciler::beginSegment(bool isContinuation, uint64_t nowMs) {
    CaptionSegment seg;
    seg.id = nextId_++;
    seg.streaming = true;
    seg.isContinuation = isContinuation;
    seg.createdAtMs = nowMs;
    seg.sourceUpdatedAtMs = nowMs;
    seg.updatedAtMs = nowMs;
    const uint64_t id = seg.id;
    insertSegmentOrdered(std::move(seg));
    lastActivityMs_ = nowMs;
    return id;
}

PreparedCaptionTurn CaptionReconciler::prepareTurnContext(bool chunkIsContinuation,
                                                          uint64_t nowMs,
                                                          bool allowExtendTail,
                                                          bool allowExtendStreamingTail) {
    PreparedCaptionTurn prep;
    const bool contextFresh = (lastActivityMs_ != 0 && nowMs >= lastActivityMs_ && (nowMs - lastActivityMs_) <= 8000ULL);

    if (allowExtendTail && !segments_.empty() && contextFresh) {
        const CaptionSegment& tail = segments_.back();
        const bool noNewerAllocated = (tail.id + 1 == nextId_);
        if (noNewerAllocated && (!tail.streaming || allowExtendStreamingTail)) {
            const uint64_t tailSrcMs = tail.sourceUpdatedAtMs ? tail.sourceUpdatedAtMs : tail.updatedAtMs;
            const uint64_t gapMs = (nowMs >= tailSrcMs) ? (nowMs - tailSrcMs) : 0;
            const bool cjk = isUnspacedCjkUtf8(tail.original);
            const size_t curUnits = countUtf8Codepoints(tail.original);
            const size_t maxGrowUnits = cjk ? 46 : 124;
            const bool sentenceOpen = !tail.original.empty() && !endsWithSentenceTerminalPunct(tail.original);

            if (gapMs <= 4200ULL && curUnits < maxGrowUnits && (sentenceOpen || chunkIsContinuation)) {
                prep.targetSegmentId = tail.id;
                prep.extendingExistingSegment = true;
                prep.activeOriginalPrefix = tail.original;
                prep.activeTranslationPrefix = tail.translation;
                prep.rollingContextBlock = buildRollingContextBlock(2, 180, tail.id);
                prep.asrContinuationPrompt = buildAsrContinuationPrompt(180, 0, nowMs);
                return prep;
            }
        }
    }

    prep.targetSegmentId = allocatePendingSegmentId();
    prep.extendingExistingSegment = false;
    if (contextFresh) {
        prep.rollingContextBlock = buildRollingContextBlock(2, 180, 0);
        prep.asrContinuationPrompt = buildAsrContinuationPrompt(180, 0, nowMs);
    }
    return prep;
}

bool CaptionReconciler::upsertStreamingSegment(uint64_t segId,
                                               bool isContinuation,
                                               const ParsedCaptionTurn& parsed,
                                               uint64_t nowMs) {
    if (parsed.explicitlyEmpty) return false;
    CaptionSegment* seg = findById(segId);
    if (!seg) {
        if (parsed.original.empty() && parsed.translation.empty()) return false;
        CaptionSegment created;
        created.id = segId;
        created.streaming = true;
        created.isContinuation = isContinuation;
        created.createdAtMs = nowMs;
        created.sourceUpdatedAtMs = nowMs;
        created.updatedAtMs = nowMs;
        insertSegmentOrdered(std::move(created));
    } else {
        seg->streaming = true;
    }
    updateStreamingSegment(segId, parsed, nowMs);
    return true;
}

void CaptionReconciler::updateStreamingSegment(uint64_t segId,
                                               const ParsedCaptionTurn& parsed,
                                               uint64_t nowMs) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    if (!parsed.original.empty()) {
        seg->original = parsed.original;
        seg->sourceUpdatedAtMs = nowMs;
    }
    if (!parsed.translation.empty()) seg->translation = parsed.translation;
    seg->updatedAtMs = nowMs;
    if (!seg->empty()) lastActivityMs_ = nowMs;
}

bool CaptionReconciler::upsertSegmentOriginalDraft(uint64_t segId,
                                                   bool isContinuation,
                                                   const std::string& origDraft,
                                                   bool stillStreaming,
                                                   uint64_t nowMs) {
    const std::string clean = sanitizeCaptionTranscript(origDraft);
    if (clean.empty()) return false;
    CaptionSegment* seg = findById(segId);
    if (!seg) {
        CaptionSegment created;
        created.id = segId;
        created.streaming = stillStreaming;
        created.sourceFinalized = !stillStreaming;
        created.isContinuation = isContinuation;
        created.original = clean;
        created.createdAtMs = nowMs;
        created.sourceUpdatedAtMs = nowMs;
        created.updatedAtMs = nowMs;
        insertSegmentOrdered(std::move(created));
        lastActivityMs_ = nowMs;
        return true;
    }
    seg->original = clean;
    seg->streaming = stillStreaming;
    if (!stillStreaming) seg->sourceFinalized = true;
    seg->sourceUpdatedAtMs = nowMs;
    seg->updatedAtMs = nowMs;
    lastActivityMs_ = nowMs;
    return true;
}

void CaptionReconciler::finalizeSegment(uint64_t segId,
                                        const ParsedCaptionTurn& finalParsed,
                                        uint64_t nowMs,
                                        bool isContinuation,
                                        bool allowPostHocSplit,
                                        bool preserveExistingOnSilence) {
    if (finalParsed.explicitlyEmpty && preserveExistingOnSilence) {
        if (CaptionSegment* existing = findById(segId)) {
            existing->streaming = false;
            existing->sourceFinalized = true;
        }
        return;
    }

    if (!finalParsed.explicitlyEmpty && (!finalParsed.original.empty() || !finalParsed.translation.empty())) {
        upsertStreamingSegment(segId, isContinuation, finalParsed, nowMs);
    } else {
        updateStreamingSegment(segId, finalParsed, nowMs);
    }

    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id != segId) continue;
        it->streaming = false;
        it->sourceFinalized = true;
        if (!it->original.empty() && it->translation.empty() && finalParsed.explicitSameLanguage) {
            it->sameLanguage = true;
        }
        it->sourceUpdatedAtMs = nowMs;
        it->updatedAtMs = nowMs;
        if (finalParsed.explicitlyEmpty || it->empty()) {
            if (!preserveExistingOnSilence || it->empty()) segments_.erase(it);
            return;
        }

        lastActivityMs_ = nowMs;
        if (!allowPostHocSplit) return;

        auto parts = splitModelNewlineSegments(*it);
        if (parts.size() >= 2) {
            markSegmentAsSplit(segId);
            const uint64_t origCreatedMs = it->createdAtMs ? it->createdAtMs : nowMs;
            parts[0].id = segId;
            parts[0].streaming = false;
            parts[0].sourceFinalized = true;
            parts[0].createdAtMs = origCreatedMs;
            parts[0].sourceUpdatedAtMs = nowMs;
            parts[0].updatedAtMs = nowMs;
            *it = std::move(parts[0]);

            auto insertPos = std::next(it);
            for (size_t k = 1; k < parts.size(); ++k) {
                parts[k].id = nextId_++;
                parts[k].streaming = false;
                parts[k].sourceFinalized = true;
                parts[k].createdAtMs = nowMs;
                parts[k].sourceUpdatedAtMs = nowMs;
                parts[k].updatedAtMs = nowMs;
                recordSplitChildOrigin(parts[k].id, segId);
                insertPos = std::next(segments_.insert(insertPos, std::move(parts[k])));
            }
            trimToLimit();
        }
        return;
    }
}

void CaptionReconciler::discardSegment(uint64_t segId) {
    for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
        if (openTurnSegIds_[i] == segId) {
            openTurnSegIds_.erase(openTurnSegIds_.begin() + static_cast<std::ptrdiff_t>(i));
            if (i < openTurnSegFinalized_.size()) {
                openTurnSegFinalized_.erase(openTurnSegFinalized_.begin() + static_cast<std::ptrdiff_t>(i));
            }
            break;
        }
    }
    openTurnCommittedSegIds_.erase(
        std::remove(openTurnCommittedSegIds_.begin(), openTurnCommittedSegIds_.end(), segId),
        openTurnCommittedSegIds_.end());
    openTurnCommittedSpans_.erase(
        std::remove_if(openTurnCommittedSpans_.begin(), openTurnCommittedSpans_.end(),
                       [segId](const CommittedRowSpan& sp) { return sp.segId == segId; }),
        openTurnCommittedSpans_.end());
    for (auto it = segments_.begin(); it != segments_.end(); ++it) {
        if (it->id == segId) {
            segments_.erase(it);
            return;
        }
    }
}

std::vector<RealtimeSegmentAction> CaptionReconciler::sealOpenRealtimeTurn(uint64_t nowMs,
                                                                           bool expectTranslation) {
    std::vector<RealtimeSegmentAction> actions;
    if (!openTurnHeldSplit_.empty() && openTurnSegIds_.size() == 1u) {
        openTurnPrevRawText_ = openTurnRawText_;
        releasePendingHeldSplit(nowMs, actions);
    }
    for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
        const uint64_t sid = openTurnSegIds_[i];
        const bool alreadyFinal = (i < openTurnSegFinalized_.size()) && openTurnSegFinalized_[i];
        CaptionSegment* seg = findById(sid);
        if (!seg || !hasCaptionSpokenToken(seg->original)) {
            if (seg) {
                for (auto it = segments_.begin(); it != segments_.end(); ++it) {
                    if (it->id == sid) { segments_.erase(it); break; }
                }
            }
            actions.push_back(RealtimeSegmentAction{ sid, {}, {}, {}, true, /*cancelOnly=*/true });
            continue;
        }
        if (!alreadyFinal) {
            seg->sourceFinalized = true;
            seg->sourceUpdatedAtMs = nowMs;
            if (openTurnHasNativeTranslation_ && (!expectTranslation || !seg->translation.empty() || seg->sameLanguage)) {
                seg->streaming = false;
                if (seg->translation.empty()) seg->sameLanguage = true;
                seg->updatedAtMs = nowMs;
            } else if (seg->sameLanguage && seg->translation.empty()) {
                seg->streaming = false;
                seg->updatedAtMs = nowMs;
            } else {
                seg->streaming = expectTranslation;
                seg->updatedAtMs = nowMs;
                actions.push_back(RealtimeSegmentAction{
                    seg->id, seg->original, {}, seg->translation, /*isFinal=*/true
                });
            }
        }
    }
    resetOpenTurnState();
    return actions;
}

void CaptionReconciler::sealSessionForStop(uint64_t nowMs) {
    if (!openTurnHeldSplit_.empty() && openTurnSegIds_.size() == 1u) {
        std::vector<RealtimeSegmentAction> discardedActions;
        openTurnPrevRawText_ = openTurnRawText_;
        releasePendingHeldSplit(nowMs, discardedActions);
    }
    for (uint64_t sid : openTurnSegIds_) {
        CaptionSegment* seg = findById(sid);
        if (!seg || !hasCaptionSpokenToken(seg->original)) {
            if (seg) {
                for (auto it = segments_.begin(); it != segments_.end(); ++it) {
                    if (it->id == sid) { segments_.erase(it); break; }
                }
            }
        } else {
            seg->streaming = false;
            seg->sourceFinalized = true;
            seg->sourceUpdatedAtMs = nowMs;
            seg->updatedAtMs = nowMs;
        }
    }
    resetOpenTurnState();
    for (auto& s : segments_) {
        s.streaming = false;
        s.sourceFinalized = true;
    }
}

bool CaptionReconciler::queryMergePrevCandidate(uint64_t segId,
                                                uint64_t nowMs,
                                                uint64_t maxAgeMs,
                                                uint64_t& outPrevSegId,
                                                std::string& outPrevOriginal) const {
    outPrevSegId = 0;
    outPrevOriginal.clear();
    if (segId == 0 || segments_.size() < 2u) return false;
    if (isOpenTurnSegment(segId) && (!openTurnAtomic_ || openTurnCommittedNormCps_ > 0 || openTurnMergedFromPrev_)) {
        return false;
    }
    for (size_t i = 1; i < segments_.size(); ++i) {
        if (segments_[i].id != segId) continue;
        const auto& cur = segments_[i];
        const auto& prev = segments_[i - 1];
        if (cur.splitTail || prev.sameLanguage || prev.original.empty() || isOpenTurnSegment(prev.id)) {
            return false;
        }
        const bool prevCjk = isUnspacedCjkUtf8(prev.original);
        const size_t prevCps = countUtf8Codepoints(prev.original);
        // Allow chained merges & weak-period (`.`/`。`, excluding `?`/`!`) re-merges when `prev` is still short,
        // so ASR-injected periods on mid-sentence pauses can still be re-corrected by Stage-2 LLM.
        if (prev.mergedFromPrev && prevCps > (prevCjk ? 20u : 70u)) return false;
        if (endsWithSentenceTerminalPunct(prev.original)) {
            const std::string tPrev = trimAscii(prev.original);
            const bool strongEnd = !tPrev.empty() &&
                (tPrev.back() == '?' || tPrev.back() == '!' ||
                 (tPrev.size() >= 3u && (tPrev.compare(tPrev.size() - 3u, 3u, "\xEF\xBC\x9F") == 0 ||
                                         tPrev.compare(tPrev.size() - 3u, 3u, "\xEF\xBC\x81") == 0)));
            const std::string tCur = trimAscii(cur.original);
            const bool curLowerCont = !tCur.empty() && (tCur[0] >= 'a' && tCur[0] <= 'z');
            const bool tinyPrev = prevCjk ? (prevCps <= 14u) : (splitSpaceWords(tPrev).size() <= 2u && prevCps <= 24u);
            if (strongEnd || (!curLowerCont && !tinyPrev) || prevCps > (prevCjk ? 28u : 95u)) return false;
        } else if (prevCps > (prevCjk ? 48u : 140u)) {
            return false;
        }
        const uint64_t curStartMs = (cur.createdAtMs > 0) ? cur.createdAtMs : nowMs;
        const uint64_t prevSrcMs = (prev.sourceUpdatedAtMs > 0) ? prev.sourceUpdatedAtMs : prev.updatedAtMs;
        const uint64_t pauseGapMs = (prevSrcMs > 0 && curStartMs >= prevSrcMs)
            ? (curStartMs - prevSrcMs) : 0ULL;
        const uint64_t maxGapMs = (maxAgeMs > 0) ? std::min<uint64_t>(maxAgeMs, 3000ULL) : 3000ULL;
        if (pauseGapMs > maxGapMs) {
            return false;
        }
        outPrevSegId = prev.id;
        outPrevOriginal = prev.original;
        return true;
    }
    return false;
}

void CaptionReconciler::resetOpenTurnState() {
    openTurnId_ = openTurnMergedPrevId_ = 0;
    openTurnAtomic_ = openTurnHasNativeTranslation_ = openTurnHadConfirmedSame_ = openTurnHadNonExpectOrConfirmedSame_ = false;
    openTurnMergedFromPrev_ = openTurnHeldLiveSameLang_ = false;
    openTurnCommittedNormCps_ = 0;
    openTurnRawText_.clear(); openTurnPrevRawText_.clear();
    openTurnMergedOrig_.clear(); openTurnMergedPrefix_.clear(); openTurnMergedPrevTrans_.clear();
    openTurnCommittedPrefix_.clear(); openTurnCommittedAnchor_.clear();
    openTurnCommittedSegIds_.clear(); openTurnCommittedSpans_.clear();
    openTurnSegIds_.clear(); openTurnSegFinalized_.clear();
    openTurnHeldSplit_.clear(); openTurnHeldLiveTrans_.clear();
}

bool CaptionReconciler::isOpenTurnSegment(uint64_t segId) const {
    return std::find(openTurnSegIds_.begin(), openTurnSegIds_.end(), segId) != openTurnSegIds_.end() ||
           std::find(openTurnCommittedSegIds_.begin(), openTurnCommittedSegIds_.end(), segId) != openTurnCommittedSegIds_.end();
}

bool CaptionReconciler::isOpenTurnUnfinalizedSegment(uint64_t segId) const {
    for (size_t i = 0; i < openTurnSegIds_.size(); ++i) {
        if (openTurnSegIds_[i] == segId) return (i >= openTurnSegFinalized_.size()) || !openTurnSegFinalized_[i];
    }
    return false;
}

bool CaptionReconciler::rollbackOpenTurn(bool keepCommittedRows,
                                         uint64_t nowMs,
                                         bool emitCancelActions,
                                         std::vector<RealtimeSegmentAction>& outActions) {
    bool changed = false;
    const bool preserveCommitted = keepCommittedRows && !openTurnCommittedSegIds_.empty();
    if (!preserveCommitted && openTurnMergedFromPrev_ && openTurnMergedPrevId_ != 0) {
        if (CaptionSegment* p = findById(openTurnMergedPrevId_)) {
            p->original = !openTurnMergedOrig_.empty() ? openTurnMergedOrig_ : openTurnMergedPrefix_;
            p->translation = openTurnMergedPrevTrans_;
            p->mergedFromPrev = false;
            p->streaming = false;
            p->updatedAtMs = nowMs;
            changed = true;
        }
    }
    const uint64_t keepPrevId = (!preserveCommitted && openTurnMergedFromPrev_) ? openTurnMergedPrevId_ : 0;
    std::vector<uint64_t> turnSegs = preserveCommitted ? std::vector<uint64_t>{} : openTurnCommittedSegIds_;
    for (uint64_t id : openTurnSegIds_) {
        if (preserveCommitted &&
            std::find(openTurnCommittedSegIds_.begin(), openTurnCommittedSegIds_.end(), id) !=
                openTurnCommittedSegIds_.end()) {
            continue;
        }
        if (std::find(turnSegs.begin(), turnSegs.end(), id) == turnSegs.end()) turnSegs.push_back(id);
    }
    for (uint64_t id : turnSegs) {
        if (id == 0 || id == keepPrevId) continue;
        discardSegment(id);
        if (emitCancelActions) {
            outActions.push_back(RealtimeSegmentAction{ id, {}, {}, {}, true, /*cancelOnly=*/true });
        }
        changed = true;
    }
    if (!preserveCommitted) {
        resetOpenTurnState();
    } else {
        openTurnSegIds_.clear();
        openTurnSegFinalized_.clear();
        openTurnHeldSplit_.clear();
        openTurnHeldLiveTrans_.clear();
    }
    return changed;
}

std::string CaptionReconciler::withActiveMergedTurnPrefix(uint64_t turnId, const std::string& probe) const {
    if (openTurnId_ == 0 || (turnId != 0 && turnId != openTurnId_) ||
        !openTurnMergedFromPrev_ || openTurnMergedPrefix_.empty()) {
        return probe;
    }
    const std::string ta = trimAscii(openTurnMergedPrefix_);
    const std::string tb = trimAscii(probe);
    if (ta.empty()) return tb;
    if (tb.empty()) return ta;
    return isUnspacedCjkUtf8(tb) ? (ta + tb) : (ta + " " + tb);
}

std::string CaptionReconciler::sliceOpenTurnUncommitted(const std::string& fullWithMerged) const {
    if (openTurnCommittedNormCps_ == 0 && openTurnCommittedPrefix_.empty()) return fullWithMerged;
    const size_t cut = openTurnCommittedPrefix_.size();
    auto cleanBoundary = [&]() {
        if (cut == 0 || cut >= fullWithMerged.size()) return true;
        const unsigned char p = static_cast<unsigned char>(fullWithMerged[cut - 1]);
        if (p <= 0x20u || p == '.' || p == ',' || p == '?' || p == '!' || p == ';' || p == ':' || p == '"' || p == ')') return true;
        size_t probe = cut;
        const uint32_t nextCp = decodeUtf8Codepoint(fullWithMerged, probe);
        return nextCp <= 0x20u || isUnspacedScriptCp(nextCp) || !isUnicodeLetterCp(nextCp);
    };
    if (cut > 0 && fullWithMerged.size() >= cut &&
        fullWithMerged.compare(0, cut, openTurnCommittedPrefix_) == 0 && cleanBoundary()) {
        size_t extCut = cut;
        const bool splitDecimal = (fullWithMerged[cut - 1] >= '0' && fullWithMerged[cut - 1] <= '9') &&
                                  cut + 1u < fullWithMerged.size() && fullWithMerged[cut] == '.' &&
                                  (fullWithMerged[cut + 1u] >= '0' && fullWithMerged[cut + 1u] <= '9');
        if (!splitDecimal) {
            while (extCut < fullWithMerged.size()) {
                size_t next = extCut;
                const uint32_t cp = decodeUtf8Codepoint(fullWithMerged, next);
                if (cp == '.' || cp == ',' || cp == '?' || cp == '!' || cp == ';' || cp == ':' ||
                    cp == 0x3002u || cp == 0xFF0Cu || cp == 0xFF1Fu || cp == 0xFF01u || cp == 0x3001u || cp == 0xFF1Bu) {
                    extCut = next;
                } else {
                    break;
                }
            }
        }
        return (extCut == fullWithMerged.size()) ? std::string{} : trimAscii(fullWithMerged.substr(extCut));
    }
    std::string hint = (openTurnSegIds_.size() == 1u) ? segmentOriginal(openTurnSegIds_[0]) : std::string{};
    if (hint.empty() && !openTurnCommittedSpans_.empty()) hint = openTurnCommittedSpans_.back().nextHeadHint;
    return sliceUncommittedTurnTail(fullWithMerged, openTurnCommittedNormCps_, openTurnCommittedAnchor_, hint);
}

size_t CaptionReconciler::appendCommittedRowSpans(const std::string& fullWithMerged,
                                                  size_t startByte,
                                                  const std::vector<uint64_t>& rowIds,
                                                  const std::vector<CaptionCommittedLine>& rows) {
    size_t curByte = std::min(startByte, fullWithMerged.size());
    const size_t n = std::min(rowIds.size(), rows.size());
    for (size_t k = 0; k < n; ++k) {
        while (curByte < fullWithMerged.size() && static_cast<unsigned char>(fullWithMerged[curByte]) <= 0x20u) ++curByte;
        const std::string rem = (curByte < fullWithMerged.size()) ? fullWithMerged.substr(curByte) : std::string{};
        const std::string nextHint = (k + 1u < n) ? rows[k + 1u].orig : std::string{};
        const std::vector<CaptionCommittedLine> one{ rows[k] };
        const std::string anc = buildCommittedTurnAnchor(one);
        const size_t advCps = rem.empty() ? 0u : advanceCommittedTurnCursor(rem, 0, one);
        const size_t relCut = rem.empty() ? 0u : findUncommittedTurnTailByteOffset(rem, advCps, anc, nextHint);
        const std::string slice = trimAscii(rem.substr(0, relCut));
        const std::string norm = normalizeCaptionCompareKey(slice);
        CommittedRowSpan sp;
        sp.segId = rowIds[k];
        sp.asrSlice = !slice.empty() ? slice : rows[k].orig;
        if (!slice.empty()) {
            if (CaptionSegment* cSeg = findById(sp.segId);
                cSeg && slice.size() > cSeg->original.size() &&
                slice.compare(0, cSeg->original.size(), cSeg->original) == 0 &&
                norm == normalizeCaptionCompareKey(cSeg->original)) {
                cSeg->original = slice;
            }
        }
        sp.asrNormKey = !norm.empty() ? norm : normalizeCaptionCompareKey(rows[k].orig);
        sp.normCps = countUtf8Codepoints(sp.asrNormKey);
        sp.tailAnchor = buildCommittedTurnAnchor({ { sp.asrSlice, {} } });
        sp.nextHeadHint = (relCut < rem.size()) ? trimAscii(rem.substr(relCut)) : nextHint;
        openTurnCommittedSpans_.push_back(std::move(sp));
        curByte = std::min(fullWithMerged.size(), curByte + relCut);
    }
    return curByte;
}

void CaptionReconciler::commitOpenTurnPrefixBytes(const std::string& fullWithMerged, size_t cutByte) {
    const size_t clamped = std::min(cutByte, fullWithMerged.size());
    openTurnCommittedPrefix_ = fullWithMerged.substr(0, clamped);
    openTurnCommittedNormCps_ = countUtf8Codepoints(normalizeCaptionCompareKey(openTurnCommittedPrefix_));
    openTurnCommittedAnchor_ = buildCommittedTurnAnchor({ { openTurnCommittedPrefix_, {} } });
}

bool CaptionReconciler::releasePendingHeldSplit(uint64_t nowMs,
                                                std::vector<RealtimeSegmentAction>& outActions) {
    if (openTurnHeldSplit_.empty() || openTurnSegIds_.size() != 1u) return false;
    auto heldLines = std::move(openTurnHeldSplit_);
    std::string heldTrans = std::move(openTurnHeldLiveTrans_);
    const bool heldSame = openTurnHeldLiveSameLang_;
    openTurnHeldSplit_.clear();
    openTurnHeldLiveTrans_.clear();
    openTurnHeldLiveSameLang_ = false;
    const uint64_t oldSegId = openTurnSegIds_[0];
    uint64_t newLiveId = 0;
    std::string newLiveOrig;
    if (applyModelCommittedSplitAndLive(oldSegId, heldLines, heldTrans, heldSame,
                                        /*isFinalJob=*/false, nowMs, newLiveId, newLiveOrig) &&
        newLiveId != oldSegId) {
        outActions.push_back(RealtimeSegmentAction{ oldSegId, {}, {}, {}, /*isFinal=*/true, /*cancelOnly=*/true });
        return true;
    }
    return false;
}

bool CaptionReconciler::applyRealtimeInterim(const std::string& rawInterim,
                                             uint64_t nowMs,
                                             bool expectTranslation,
                                             std::vector<RealtimeSegmentAction>& outActions) {
    CaptionTurnUpdate ev;
    ev.turnId = openTurnId_;
    ev.fullText = rawInterim;
    ev.isFinal = false;
    return applyTurnUpdate(ev, nowMs, expectTranslation, outActions);
}

std::vector<RealtimeSegmentAction> CaptionReconciler::commitRealtimeFinal(const std::string& rawFinal,
                                                                          uint64_t nowMs,
                                                                          bool expectTranslation) {
    CaptionTurnUpdate ev;
    ev.turnId = openTurnId_;
    ev.stablePrefix = rawFinal;
    ev.fullText = rawFinal;
    ev.isFinal = true;
    std::vector<RealtimeSegmentAction> actions;
    applyTurnUpdate(ev, nowMs, expectTranslation, actions);
    return actions;
}

} // namespace hoverdict
