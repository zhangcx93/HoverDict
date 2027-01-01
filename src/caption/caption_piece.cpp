#include "caption/caption_center.h"
#include "common/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace hoverdict {

namespace {

bool isCaptionWhitespaceCp(uint32_t cp) {
    return cp <= 0x20u || cp == 0x0085u || cp == 0x00A0u || cp == 0x1680u ||
           (cp >= 0x2000u && cp <= 0x200Au) || cp == 0x2028u || cp == 0x2029u ||
           cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u;
}

struct CpMatchBlock {
    size_t a = 0;
    size_t b = 0;
    size_t size = 0;
};

void decodeUtf8WithByteBounds(const std::string& s,
                              std::vector<uint32_t>& outCps,
                              std::vector<size_t>& outBytes) {
    outCps.clear();
    outBytes.clear();
    outCps.reserve(s.size());
    outBytes.reserve(s.size() + 1u);
    size_t i = 0;
    while (i < s.size()) {
        outBytes.push_back(i);
        outCps.push_back(decodeUtf8Codepoint(s, i));
    }
    outBytes.push_back(s.size());
}

// Iterative Ratcliff/Obershelp matching blocks equivalent to Python
// `SequenceMatcher(None, old_cps, new_cps, autojunk=False).get_matching_blocks()`.
std::vector<CpMatchBlock> computeCpMatchingBlocks(const std::vector<uint32_t>& a,
                                                  const std::vector<uint32_t>& b) {
    std::unordered_map<uint32_t, std::vector<size_t>> b2j;
    b2j.reserve(b.size());
    for (size_t j = 0; j < b.size(); ++j) b2j[b[j]].push_back(j);

    struct Range { size_t alo, ahi, blo, bhi; };
    std::vector<Range> queue{ Range{ 0, a.size(), 0, b.size() } };
    std::vector<CpMatchBlock> rawBlocks;
    std::vector<size_t> j2len(b.size(), 0), nextJ2len(b.size(), 0), touchedPrev, touchedNext;

    while (!queue.empty()) {
        const Range r = queue.back();
        queue.pop_back();
        if (r.alo >= r.ahi || r.blo >= r.bhi) continue;

        size_t bestI = r.alo, bestJ = r.blo, bestSize = 0;
        for (size_t idx : touchedPrev) j2len[idx] = 0;
        touchedPrev.clear();

        for (size_t i = r.alo; i < r.ahi; ++i) {
            auto it = b2j.find(a[i]);
            if (it != b2j.end()) {
                const auto& js = it->second;
                for (auto jit = std::lower_bound(js.begin(), js.end(), r.blo);
                     jit != js.end() && *jit < r.bhi; ++jit) {
                    const size_t j = *jit;
                    const size_t k = ((j > r.blo) ? j2len[j - 1u] : 0u) + 1u;
                    nextJ2len[j] = k;
                    touchedNext.push_back(j);
                    if (k > bestSize) {
                        bestI = i + 1u - k;
                        bestJ = j + 1u - k;
                        bestSize = k;
                    }
                }
            }
            for (size_t idx : touchedPrev) j2len[idx] = 0;
            touchedPrev.clear();
            for (size_t idx : touchedNext) {
                j2len[idx] = nextJ2len[idx];
                nextJ2len[idx] = 0;
                touchedPrev.push_back(idx);
            }
            touchedNext.clear();
        }

        if (bestSize > 0) {
            rawBlocks.push_back(CpMatchBlock{ bestI, bestJ, bestSize });
            if (r.alo < bestI && r.blo < bestJ) queue.push_back(Range{ r.alo, bestI, r.blo, bestJ });
            if (bestI + bestSize < r.ahi && bestJ + bestSize < r.bhi) {
                queue.push_back(Range{ bestI + bestSize, r.ahi, bestJ + bestSize, r.bhi });
            }
        }
    }

    std::sort(rawBlocks.begin(), rawBlocks.end(), [](const CpMatchBlock& x, const CpMatchBlock& y) {
        return (x.a != y.a) ? (x.a < y.a) : (x.b < y.b);
    });

    std::vector<CpMatchBlock> merged;
    merged.reserve(rawBlocks.size() + 1u);
    for (const auto& blk : rawBlocks) {
        if (!merged.empty() &&
            merged.back().a + merged.back().size == blk.a &&
            merged.back().b + merged.back().size == blk.b) {
            merged.back().size += blk.size;
        } else {
            merged.push_back(blk);
        }
    }
    merged.push_back(CpMatchBlock{ a.size(), b.size(), 0 });
    return merged;
}

bool matchVerbatimSliceUtf8(const std::string& haystack,
                            size_t startByte,
                            const std::string& needle,
                            size_t& outEndByte) {
    size_t i = skipCaptionWhitespace(haystack, startByte);
    size_t j = skipCaptionWhitespace(needle, 0);
    if (j >= needle.size()) return false;
    while (j < needle.size()) {
        size_t nextJ = j;
        const uint32_t ncp = decodeUtf8Codepoint(needle, nextJ);
        if (isCaptionWhitespaceCp(ncp)) {
            j = skipCaptionWhitespace(needle, nextJ);
            i = skipCaptionWhitespace(haystack, i);
            continue;
        }
        i = skipCaptionWhitespace(haystack, i);
        if (i >= haystack.size()) return false;
        size_t nextI = i;
        const uint32_t hcp = decodeUtf8Codepoint(haystack, nextI);
        if (hcp != ncp) return false;
        i = nextI;
        j = nextJ;
    }
    outEndByte = i;
    return true;
}

} // namespace

// ===========================================================================
// 1. BCP-47 Metadata Subtag Matching & Sequence Primitives
// ===========================================================================

size_t skipCaptionWhitespace(const std::string& text, size_t bytePos) {
    size_t pos = std::min(bytePos, text.size());
    while (pos < text.size()) {
        size_t next = pos;
        if (!isCaptionWhitespaceCp(decodeUtf8Codepoint(text, next))) break;
        pos = next;
    }
    return pos;
}

std::string trimCaptionWhitespace(const std::string& text) {
    const size_t start = skipCaptionWhitespace(text, 0);
    if (start >= text.size()) return {};
    size_t i = start, lastNonWsEnd = start;
    while (i < text.size()) {
        const uint32_t cp = decodeUtf8Codepoint(text, i);
        if (!isCaptionWhitespaceCp(cp)) lastNonWsEnd = i;
    }
    return text.substr(start, lastNonWsEnd - start);
}

std::string canonicalizeCaptionLanguageTag(const std::string& tagOrName) {
    std::string cleaned = toLowerAscii(trimCaptionWhitespace(tagOrName));
    if (cleaned.empty()) return {};
    for (char& c : cleaned) if (c == '_') c = '-';

    struct NameEntry { const char* name; const char* bcp; };
    static constexpr NameEntry kLanguageNames[] = {
        { "simplified chinese", "zh-hans" }, { "traditional chinese", "zh-hant" },
        { "chinese", "zh-hans" }, { "mandarin", "zh-hans" }, { "cantonese", "yue" },
        { "english", "en" }, { "japanese", "ja" }, { "korean", "ko" },
        { "spanish", "es" }, { "french", "fr" }, { "german", "de" },
        { "russian", "ru" }, { "arabic", "ar" }, { "portuguese", "pt" },
        { "italian", "it" }, { "turkish", "tr" }, { "vietnamese", "vi" },
        { "thai", "th" }, { "hindi", "hi" }, { "indonesian", "id" }, { "malay", "ms" },
        { "\xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87", "zh-hans" },
        { "\xE4\xB8\xAD\xE6\x96\x87", "zh-hans" },
        { "\xE7\xB9\x81\xE9\xAB\x94\xE4\xB8\xAD\xE6\x96\x87", "zh-hant" },
        { "\xE7\xB9\x81\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87", "zh-hant" },
        { "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", "ja" },
        { "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4", "ko" },
    };
    for (const auto& entry : kLanguageNames) {
        if (cleaned == entry.name) return entry.bcp;
    }

    std::vector<std::string> subtags;
    for (size_t start = 0; start <= cleaned.size(); ) {
        const size_t dash = cleaned.find('-', start);
        const size_t end = (dash == std::string::npos) ? cleaned.size() : dash;
        if (end > start) subtags.push_back(cleaned.substr(start, end - start));
        if (dash == std::string::npos) break;
        start = dash + 1u;
    }
    if (subtags.empty()) return {};
    const std::string primary = (subtags[0] == "cmn") ? std::string("zh") : subtags[0];
    if (primary == "zh") {
        for (size_t i = 1; i < subtags.size(); ++i) {
            const std::string& st = subtags[i];
            if (st == "hant" || st == "tw" || st == "hk" || st == "mo") return "zh-hant";
        }
        return "zh-hans";
    }
    return primary;
}

bool captionLanguageTagsMatch(const std::string& langA, const std::string& langB) {
    const std::string ca = canonicalizeCaptionLanguageTag(langA);
    const std::string cb = canonicalizeCaptionLanguageTag(langB);
    return !ca.empty() && ca == cb;
}

std::vector<size_t> projectCaptionOffsets(const std::string& oldText,
                                          const std::string& newText,
                                          const std::vector<size_t>& byteOffsets) {
    if (byteOffsets.empty()) return {};
    if (oldText == newText) {
        std::vector<size_t> same;
        same.reserve(byteOffsets.size());
        for (size_t off : byteOffsets) {
            size_t clamped = std::min(newText.size(), off);
            if (!same.empty() && clamped < same.back()) clamped = same.back();
            same.push_back(clamped);
        }
        return same;
    }
    if (oldText.empty() || newText.empty()) return std::vector<size_t>(byteOffsets.size(), 0);

    std::vector<uint32_t> oldCps, newCps;
    std::vector<size_t> oldBytes, newBytes;
    decodeUtf8WithByteBounds(oldText, oldCps, oldBytes);
    decodeUtf8WithByteBounds(newText, newCps, newBytes);

    const auto blocks = computeCpMatchingBlocks(oldCps, newCps);
    std::vector<size_t> projected;
    projected.reserve(byteOffsets.size());

    for (size_t rawByteOff : byteOffsets) {
        const size_t clampedByte = std::min(oldText.size(), rawByteOff);
        auto ub = std::upper_bound(oldBytes.begin(), oldBytes.end(), clampedByte);
        const size_t pos = (ub == oldBytes.begin()) ? 0u : static_cast<size_t>((ub - oldBytes.begin()) - 1);

        size_t mappedCp = newCps.size(), prevOldEnd = 0, prevNewEnd = 0;
        for (const auto& blk : blocks) {
            if (pos < blk.a) {
                const size_t spanOld = blk.a - prevOldEnd, spanNew = blk.b - prevNewEnd;
                if (spanOld == 0) mappedCp = prevNewEnd;
                else {
                    const double frac = static_cast<double>(pos - prevOldEnd) / static_cast<double>(spanOld);
                    mappedCp = prevNewEnd + static_cast<size_t>(std::llround(frac * static_cast<double>(spanNew)));
                }
                break;
            }
            if (pos <= blk.a + blk.size && blk.size > 0) {
                mappedCp = blk.b + (pos - blk.a);
                break;
            }
            prevOldEnd = blk.a + blk.size;
            prevNewEnd = blk.b + blk.size;
        }

        size_t mappedByte = newBytes[std::min(newCps.size(), mappedCp)];
        if (!projected.empty() && mappedByte < projected.back()) mappedByte = projected.back();
        projected.push_back(mappedByte);
    }
    return projected;
}

bool locateCaptionSegmentCuts(const std::string& sourceText,
                              const std::vector<CaptionTranslatedSegment>& segments,
                              std::vector<size_t>& outByteCuts) {
    outByteCuts.clear();
    if (segments.empty()) return false;
    size_t cursor = 0;
    outByteCuts.reserve(segments.size());

    for (const auto& seg : segments) {
        const std::string needle = trimCaptionWhitespace(seg.source);
        cursor = skipCaptionWhitespace(sourceText, cursor);
        if (needle.empty() || cursor >= sourceText.size()) { outByteCuts.clear(); return false; }
        size_t endPos = 0;
        if (!matchVerbatimSliceUtf8(sourceText, cursor, needle, endPos)) { outByteCuts.clear(); return false; }
        const size_t nextCursor = skipCaptionWhitespace(sourceText, endPos);
        if (nextCursor <= cursor) { outByteCuts.clear(); return false; }
        outByteCuts.push_back(nextCursor);
        cursor = nextCursor;
    }
    return true;
}

// ===========================================================================
// 2. Snapshots & `CaptionPieceObj` Domain Methods
// ===========================================================================

std::string CaptionPieceSnapshot::effectiveTranslation(CaptionDisplayMode mode) const {
    return (mode == CaptionDisplayMode::OriginalOnly || sameLanguage()) ? std::string{} : translation.text;
}

bool CaptionPieceSnapshot::isStreaming(CaptionDisplayMode mode, bool canTranslate) const {
    if (source.isReserved()) return false;
    if (!source.isFinal()) return true;
    if (mode == CaptionDisplayMode::OriginalOnly || sameLanguage()) return false;
    if (!canTranslate && !source.hasNativeTranslation) return false;
    return !translation.isSettledOrSkipped();
}

bool CaptionPieceSnapshot::needsLlmTranslation(CaptionDisplayMode mode,
                                               const std::string& targetLang,
                                               bool canTranslate) const {
    if (mode == CaptionDisplayMode::OriginalOnly || !canTranslate) return false;
    if (source.isReserved() || skipCaptionWhitespace(source.text, 0) >= source.text.size() ||
        source.hasNativeTranslation || translation.status == CaptionTrackStatus::Skipped) {
        return false;
    }
    const bool rawLangMatch = (translation.targetLanguage == targetLang);
    if (sameLanguage() && translation.polarityOrigin == CaptionPolarityOrigin::AsrMetadata) {
        if (rawLangMatch || captionLanguageTagsMatch(translation.targetLanguage, targetLang)) return false;
    }
    if (!rawLangMatch && !captionLanguageTagsMatch(translation.targetLanguage, targetLang)) return true;
    if (sameLanguage() && translation.polarityOrigin == CaptionPolarityOrigin::LlmResponse) {
        return translation.basedOnSourceRev < source.rev;
    }
    return (translation.basedOnSourceRev < source.rev) || (source.isFinal() && !translation.isFinal());
}

CaptionSegment CaptionPieceSnapshot::toSegment(CaptionDisplayMode mode, bool canTranslate) const {
    CaptionSegment seg;
    seg.id = id;
    seg.original = source.text;
    seg.translation = effectiveTranslation(mode);
    seg.streaming = isStreaming(mode, canTranslate);
    seg.isContinuation = isContinuation;
    seg.updatedAtMs = updatedAtMs();
    seg.sameLanguage = sameLanguage();
    seg.createdAtMs = source.createdAtMs;
    seg.transRevision = translation.appliedJobId;
    seg.sourceUpdatedAtMs = source.updatedAtMs;
    seg.sourceFinalized = source.isFinal();
    seg.mergedFromPrev = !mergedFromIds.empty();
    seg.splitTail = (splitFromId != 0);
    seg.asrProvenSame = sameLanguage() && (translation.polarityOrigin == CaptionPolarityOrigin::AsrMetadata);
    seg.splitFromId = splitFromId;
    seg.mergedFromIds = mergedFromIds;
    return seg;
}

std::vector<CaptionPieceSnapshot> CaptionCenterState::visiblePieces() const {
    std::vector<CaptionPieceSnapshot> vis;
    vis.reserve(pieces.size());
    for (const auto& p : pieces) if (p.isVisible()) vis.push_back(p);
    return vis;
}

CaptionPieceObj::CaptionPieceObj(uint64_t pieceId,
                                 uint64_t pTurnId,
                                 uint64_t createdAtMs,
                                 const std::string& targetLanguage,
                                 CaptionTrackStatus status,
                                 bool continuation,
                                 uint64_t splitParentId,
                                 const std::string& language)
    : id(pieceId), turnId(pTurnId), isContinuation(continuation), splitFromId(splitParentId) {
    source.status = status;
    source.language = language;
    source.createdAtMs = source.updatedAtMs = createdAtMs;
    translation.targetLanguage = targetLanguage;
    if (!language.empty()) applyAsrLanguageMetadata(targetLanguage);
}

CaptionPieceSnapshot CaptionPieceObj::snapshot() const {
    return CaptionPieceSnapshot{ id, turnId, source, translation, isContinuation, splitFromId, mergedFromIds };
}

CaptionMergeCheckpoint CaptionPieceObj::captureCheckpoint() const {
    return CaptionMergeCheckpoint{ true, id, turnId, mergedFromIds, source, translation };
}

void CaptionPieceObj::restoreCheckpoint(const CaptionMergeCheckpoint& cp, uint64_t nowMs) {
    const uint64_t newRev = std::max(source.rev + 1ULL, cp.source.rev);
    turnId = cp.turnId;
    mergedFromIds = cp.mergedFromIds;
    source = cp.source;
    source.rev = newRev;
    source.status = CaptionTrackStatus::Final;
    source.confirmedBytes = cp.source.text.size();

    const uint64_t prevApplied = translation.appliedJobId;
    translation = cp.translation;
    translation.basedOnSourceRev = newRev;
    translation.appliedJobId = std::max(prevApplied, cp.translation.appliedJobId);
    translation.updatedAtMs = (nowMs > 0) ? nowMs : cp.translation.updatedAtMs;
}

void CaptionPieceObj::applyAsrLanguageMetadata(const std::string& targetLanguage) {
    if (source.language.empty()) return;
    if (translation.polarityOrigin == CaptionPolarityOrigin::LlmResponse &&
        translation.polarity == CaptionPolarity::Foreign) return;
    if (captionLanguageTagsMatch(source.language, targetLanguage)) {
        translation.polarity = CaptionPolarity::SameLanguage;
        translation.polarityOrigin = CaptionPolarityOrigin::AsrMetadata;
        translation.text.clear();
        translation.targetLanguage = targetLanguage;
        if (source.isFinal()) {
            translation.status = CaptionTrackStatus::Final;
            translation.basedOnSourceRev = source.rev;
        }
    } else {
        const bool flippedFromSame = (translation.polarity == CaptionPolarity::SameLanguage);
        translation.polarity = CaptionPolarity::Foreign;
        translation.polarityOrigin = CaptionPolarityOrigin::AsrMetadata;
        translation.targetLanguage = targetLanguage;
        if (flippedFromSame) {
            translation.status = CaptionTrackStatus::Idle;
            translation.basedOnSourceRev = 0;
        }
    }
}

bool CaptionPieceObj::onSourceFrame(const std::string& text,
                                    size_t confirmedBytes,
                                    bool isFinal,
                                    const std::string& language,
                                    bool speakerPaused,
                                    const std::string& targetLanguage,
                                    uint64_t nowMs,
                                    bool hasNativeTranslation) {
    const std::string clean = trimCaptionWhitespace(text);
    const CaptionTrackStatus nextStatus = isFinal
        ? CaptionTrackStatus::Final : (!clean.empty() ? CaptionTrackStatus::Streaming : source.status);
    const size_t effConf = (isFinal || speakerPaused) ? clean.size() : std::min(clean.size(), confirmedBytes);
    const std::string cleanLang = trimCaptionWhitespace(language);
    const std::string effLang = cleanLang.empty() ? source.language : cleanLang;

    const bool textChanged = (clean != source.text);
    const bool statusChanged = (nextStatus != source.status);
    const bool langChanged = (effLang != source.language);
    const bool revBump = textChanged || statusChanged;
    if (!revBump && !langChanged && effConf == source.confirmedBytes &&
        speakerPaused == source.speakerPaused && hasNativeTranslation == source.hasNativeTranslation) {
        return false;
    }

    const uint64_t prevRev = source.rev;
    source.text = clean;
    if (revBump) { ++source.rev; source.updatedAtMs = nowMs; }
    source.status = nextStatus;
    source.confirmedBytes = effConf;
    source.language = effLang;
    source.speakerPaused = speakerPaused;
    source.hasNativeTranslation = hasNativeTranslation;

    const bool coveredPrev = (prevRev > 0 && translation.basedOnSourceRev >= prevRev);
    if (revBump && translation.isSettledOrSkipped() && !hasNativeTranslation) {
        translation.status = CaptionTrackStatus::Streaming;
    }
    applyAsrLanguageMetadata(targetLanguage);
    if (source.isFinal() && !textChanged && coveredPrev &&
        translation.sameLanguage() && translation.polarityOrigin == CaptionPolarityOrigin::LlmResponse) {
        translation.status = CaptionTrackStatus::Final;
        translation.basedOnSourceRev = source.rev;
    }
    return true;
}

bool CaptionPieceObj::onNativeTranslation(const std::string& translationText,
                                          bool translationFinal,
                                          bool sameLanguage,
                                          const std::string& targetLanguage,
                                          uint64_t nowMs) {
    source.hasNativeTranslation = true;
    const std::string cleanTr = trimCaptionWhitespace(translationText);
    const std::string prevTxt = translation.text;
    const CaptionTrackStatus prevSt = translation.status;
    const CaptionPolarity prevPol = translation.polarity;
    const bool asrSame = !source.language.empty() && captionLanguageTagsMatch(source.language, targetLanguage);

    CaptionPolarity pol = translation.polarity;
    CaptionPolarityOrigin orig = translation.polarityOrigin;
    std::string txt = translation.text;
    CaptionTrackStatus st = translation.status;

    if (sameLanguage || asrSame) {
        pol = CaptionPolarity::SameLanguage;
        orig = asrSame ? CaptionPolarityOrigin::AsrMetadata : CaptionPolarityOrigin::LlmResponse;
        txt.clear();
        st = (translationFinal || source.isFinal()) ? CaptionTrackStatus::Final : CaptionTrackStatus::Streaming;
    } else if (!cleanTr.empty()) {
        pol = CaptionPolarity::Foreign;
        orig = CaptionPolarityOrigin::LlmResponse;
        txt = cleanTr;
        st = translationFinal ? CaptionTrackStatus::Final : CaptionTrackStatus::Streaming;
    } else {
        st = (translationFinal && source.isFinal())
            ? CaptionTrackStatus::Final : (translationFinal ? CaptionTrackStatus::Streaming : translation.status);
    }

    const bool changed = (txt != prevTxt || st != prevSt || pol != prevPol);
    translation.text = std::move(txt);
    translation.status = st;
    translation.polarity = pol;
    translation.polarityOrigin = orig;
    translation.targetLanguage = targetLanguage;
    translation.basedOnSourceRev = source.rev;
    if (changed) translation.updatedAtMs = nowMs;
    return changed;
}

bool CaptionPieceObj::onLlmStream(uint64_t jobId,
                                  const std::string& deltaPreview,
                                  bool isFinalJob,
                                  bool isOpenInTurn,
                                  uint64_t nowMs) {
    const std::string clean = trimCaptionWhitespace(deltaPreview);
    if (clean.empty()) return false;
    if (jobId != 0 && (jobId <= translation.appliedJobId || jobId < translation.streamingJobId)) return false;
    if (translation.sameLanguage()) return false;
    if (!isFinalJob && !isOpenInTurn && source.isFinal()) return false;
    if (!translation.text.empty() &&
        (clean.size() <= translation.text.size() ||
         clean.compare(0, translation.text.size(), translation.text) != 0)) {
        return false;
    }

    const bool changed = (translation.text != clean || translation.polarity != CaptionPolarity::Foreign);
    translation.polarity = CaptionPolarity::Foreign;
    translation.polarityOrigin = CaptionPolarityOrigin::LlmResponse;
    translation.text = clean;
    translation.status = CaptionTrackStatus::Streaming;
    translation.streamingJobId = std::max(translation.streamingJobId, jobId);
    if (changed) translation.updatedAtMs = nowMs;
    return changed;
}

bool CaptionPieceObj::onLlmSettled(uint64_t jobId,
                                   uint64_t basedOnSourceRev,
                                   const std::string& sentSource,
                                   const std::string& translationText,
                                   bool sameLanguage,
                                   bool noOp,
                                   bool isFinalJob,
                                   bool isOpenInTurn,
                                   const std::string& targetLanguage,
                                   const std::string& model,
                                   uint64_t nowMs) {
    if (!acceptsJob(jobId)) return false;
    const uint64_t prevApplied = translation.appliedJobId;
    const uint64_t prevBasedRev = translation.basedOnSourceRev;
    const uint64_t nextJobId = std::max(prevApplied, jobId);
    const std::string sentClean = trimCaptionWhitespace(sentSource);
    const bool coversCurrent = (basedOnSourceRev >= source.rev) || (!sentClean.empty() && sentClean == source.text);

    if (noOp) {
        if (coversCurrent) translation.basedOnSourceRev = std::max(translation.basedOnSourceRev, source.rev);
        const bool sealNow = (isFinalJob || coversCurrent) && source.isFinal() && coversCurrent && !translation.isFinal();
        translation.appliedJobId = nextJobId;
        translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
        if (sealNow) { translation.status = CaptionTrackStatus::Final; translation.updatedAtMs = nowMs; }
        return sealNow || (nextJobId != prevApplied) || (translation.basedOnSourceRev != prevBasedRev);
    }

    const std::string cleanTr = trimCaptionWhitespace(translationText);
    const bool isAsrSame = cleanTr.empty() && translation.sameLanguage() &&
                           translation.polarityOrigin == CaptionPolarityOrigin::AsrMetadata;

    if (sameLanguage || isAsrSame) {
        if (!coversCurrent && !isAsrSame) {
            translation.appliedJobId = nextJobId;
            translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
            return nextJobId != prevApplied;
        }
        if (!isAsrSame && !isFinalJob && !source.isFinal() &&
            translation.polarity == CaptionPolarity::Foreign && !translation.text.empty()) {
            translation.appliedJobId = nextJobId;
            translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
            translation.basedOnSourceRev = coversCurrent
                ? source.rev : std::max(translation.basedOnSourceRev, basedOnSourceRev);
            return (nextJobId != prevApplied) || (translation.basedOnSourceRev != prevBasedRev);
        }
        const CaptionTrackStatus nextSt = ((isFinalJob || source.isFinal()) && coversCurrent)
            ? CaptionTrackStatus::Final : CaptionTrackStatus::Streaming;
        const bool changed = (translation.polarity != CaptionPolarity::SameLanguage ||
                              !translation.text.empty() || translation.status != nextSt);
        translation.polarity = CaptionPolarity::SameLanguage;
        if (!isAsrSame) translation.polarityOrigin = CaptionPolarityOrigin::LlmResponse;
        translation.text.clear();
        translation.appliedJobId = nextJobId;
        translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
        translation.targetLanguage = targetLanguage;
        translation.model = model;
        translation.basedOnSourceRev = coversCurrent ? source.rev : std::max(translation.basedOnSourceRev, basedOnSourceRev);
        translation.status = nextSt;
        if (changed) translation.updatedAtMs = nowMs;
        return changed || (nextJobId != prevApplied) || (translation.basedOnSourceRev != prevBasedRev);
    }

    if (!isFinalJob && !isOpenInTurn && source.isFinal() && !coversCurrent) {
        translation.appliedJobId = nextJobId;
        return nextJobId != prevApplied;
    }

    if (cleanTr.empty()) {
        const bool sealEmpty = (isFinalJob || coversCurrent) && source.isFinal() && coversCurrent;
        translation.appliedJobId = nextJobId;
        translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
        translation.basedOnSourceRev = coversCurrent ? source.rev : std::max(translation.basedOnSourceRev, basedOnSourceRev);
        if (sealEmpty) { translation.status = CaptionTrackStatus::Final; translation.updatedAtMs = nowMs; }
        return sealEmpty || (nextJobId != prevApplied) || (translation.basedOnSourceRev != prevBasedRev);
    }

    if (!coversCurrent && translation.polarity == CaptionPolarity::Unknown && !isOpenInTurn) {
        translation.appliedJobId = nextJobId;
        return nextJobId != prevApplied;
    }

    const CaptionTrackStatus nextSt = (source.isFinal() && coversCurrent)
        ? CaptionTrackStatus::Final : CaptionTrackStatus::Streaming;
    const bool changed = (translation.polarity != CaptionPolarity::Foreign ||
                          translation.text != cleanTr || translation.status != nextSt);
    translation.polarity = CaptionPolarity::Foreign;
    translation.polarityOrigin = CaptionPolarityOrigin::LlmResponse;
    translation.text = cleanTr;
    translation.appliedJobId = nextJobId;
    translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
    translation.targetLanguage = targetLanguage;
    translation.model = model;
    translation.basedOnSourceRev = coversCurrent ? source.rev : std::max(translation.basedOnSourceRev, basedOnSourceRev);
    translation.status = nextSt;
    if (changed) translation.updatedAtMs = nowMs;
    return changed || (nextJobId != prevApplied) || (translation.basedOnSourceRev != prevBasedRev);
}

bool CaptionPieceObj::onLlmFailed(uint64_t jobId, uint64_t basedOnSourceRev, bool isFinalJob, uint64_t nowMs) {
    if (!acceptsJob(jobId)) return false;
    const uint64_t prevApplied = translation.appliedJobId;
    const uint64_t prevBasedRev = translation.basedOnSourceRev;
    const uint64_t nextJobId = std::max(prevApplied, jobId);
    const bool sealFail = isFinalJob && source.isFinal() &&
                          (!translation.isFinal() || translation.basedOnSourceRev < source.rev);
    translation.appliedJobId = nextJobId;
    translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
    translation.basedOnSourceRev = sealFail ? source.rev : std::max(translation.basedOnSourceRev, basedOnSourceRev);
    if (sealFail) { translation.status = CaptionTrackStatus::Final; translation.updatedAtMs = nowMs; }
    return sealFail || (nextJobId != prevApplied) || (translation.basedOnSourceRev != prevBasedRev);
}

void CaptionPieceObj::rejectMergeAttempt(uint64_t jobId, bool isFinalJob, uint64_t nowMs) {
    const bool already = translation.mergeDisallowed;
    const uint64_t nextJobId = std::max(translation.appliedJobId, jobId);
    const bool sealDone = isFinalJob && source.isFinal() && already;
    translation.appliedJobId = nextJobId;
    translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
    translation.mergeDisallowed = true;
    if (sealDone) { translation.status = CaptionTrackStatus::Final; translation.basedOnSourceRev = source.rev; }
    if (nowMs > 0) translation.updatedAtMs = nowMs;
}

void CaptionPieceObj::absorbMergedNeighbor(uint64_t absorbedPieceId,
                                           uint64_t newOwnerTurnId,
                                           const std::string& mergedSourceText,
                                           bool isStreaming,
                                           size_t confirmedBytes,
                                           uint64_t nowMs) {
    const std::string clean = trimCaptionWhitespace(mergedSourceText);
    mergedFromIds.push_back(absorbedPieceId);
    turnId = newOwnerTurnId;
    source.text = clean;
    ++source.rev;
    source.status = isStreaming ? CaptionTrackStatus::Streaming : CaptionTrackStatus::Final;
    source.confirmedBytes = std::min(clean.size(), confirmedBytes);
    source.updatedAtMs = nowMs;
    if (translation.isSettledOrSkipped()) translation.status = CaptionTrackStatus::Streaming;
}

void CaptionPieceObj::commitSegment(const std::string& sourceSlice,
                                    const CaptionTranslatedSegment& seg,
                                    uint64_t jobId,
                                    const std::string& targetLanguage,
                                    const std::string& model,
                                    uint64_t nowMs) {
    const std::string cleanSrc = trimCaptionWhitespace(sourceSlice);
    const uint64_t newRev = source.rev + 1ULL;
    source.text = cleanSrc;
    source.rev = newRev;
    source.status = CaptionTrackStatus::Final;
    source.confirmedBytes = cleanSrc.size();
    source.updatedAtMs = nowMs;

    const bool asrSame = !source.language.empty() && captionLanguageTagsMatch(source.language, targetLanguage);
    const std::string rawTr = trimCaptionWhitespace(seg.translation);
    const bool isSame = seg.sameLanguage || (asrSame && rawTr.empty());
    const uint64_t nextJobId = std::max(translation.appliedJobId, jobId);

    translation.polarity = isSame ? CaptionPolarity::SameLanguage : CaptionPolarity::Foreign;
    translation.polarityOrigin = (isSame && asrSame && !seg.sameLanguage)
        ? CaptionPolarityOrigin::AsrMetadata : CaptionPolarityOrigin::LlmResponse;
    translation.text = isSame ? std::string{} : rawTr;
    translation.status = CaptionTrackStatus::Final;
    translation.basedOnSourceRev = newRev;
    translation.appliedJobId = nextJobId;
    translation.streamingJobId = std::max(translation.streamingJobId, nextJobId);
    translation.targetLanguage = targetLanguage;
    translation.model = model;
    translation.updatedAtMs = nowMs;
}

CaptionPieceObj CaptionPieceObj::spawnCommittedChild(uint64_t childId,
                                                     const std::string& sourceSlice,
                                                     const CaptionTranslatedSegment& seg,
                                                     uint64_t jobId,
                                                     const std::string& targetLanguage,
                                                     const std::string& model,
                                                     uint64_t nowMs) const {
    CaptionPieceObj child(childId, turnId, nowMs, targetLanguage,
                          CaptionTrackStatus::Final, false, id, source.language);
    child.commitSegment(sourceSlice, seg, jobId, targetLanguage, model, nowMs);
    return child;
}

CaptionPieceObj CaptionPieceObj::spawnTailChild(uint64_t childId,
                                                const std::string& remainderText,
                                                size_t confirmedBytes,
                                                bool isFinal,
                                                bool exactRemainder,
                                                const std::string& tailTranslation,
                                                bool tailSameLanguage,
                                                uint64_t jobId,
                                                const std::string& targetLanguage,
                                                const std::string& model,
                                                uint64_t nowMs) const {
    CaptionPieceObj tail(childId, turnId, nowMs, targetLanguage,
                         isFinal ? CaptionTrackStatus::Final : CaptionTrackStatus::Streaming,
                         false, id, source.language);
    tail.onSourceFrame(remainderText, isFinal ? remainderText.size() : confirmedBytes,
                       isFinal, source.language, false, targetLanguage, nowMs);
    if (tailSameLanguage || !tailTranslation.empty()) {
        tail.onLlmSettled(jobId, exactRemainder ? tail.source.rev : 0ULL,
                          exactRemainder ? remainderText : std::string{},
                          tailSameLanguage ? std::string{} : tailTranslation,
                          tailSameLanguage, false, isFinal && exactRemainder, !isFinal,
                          targetLanguage, model, nowMs);
    }
    return tail;
}

void CaptionPieceObj::markTranslationSkipped(uint64_t nowMs) {
    if (source.isFinal() && !translation.isFinal()) {
        translation.status = CaptionTrackStatus::Skipped;
        if (nowMs > 0) translation.updatedAtMs = nowMs;
    }
}

void CaptionPieceObj::retargetLanguage(const std::string& newTargetLanguage, uint64_t nowMs) {
    translation = CaptionTranslationState{};
    translation.targetLanguage = newTargetLanguage;
    translation.updatedAtMs = nowMs;
    applyAsrLanguageMetadata(newTargetLanguage);
}

bool CaptionPieceObj::seal(uint64_t nowMs, bool forceTranslationFinal) {
    bool changed = false;
    if (!source.isReserved() && !source.isFinal()) {
        source.status = CaptionTrackStatus::Final;
        source.confirmedBytes = source.text.size();
        ++source.rev;
        source.updatedAtMs = nowMs;
        if (translation.isSettledOrSkipped() && !source.hasNativeTranslation) {
            translation.status = CaptionTrackStatus::Streaming;
        }
        applyAsrLanguageMetadata(translation.targetLanguage);
        changed = true;
    }
    const bool sealTrans = forceTranslationFinal || translation.sameLanguage() || source.hasNativeTranslation;
    if (sealTrans && (!translation.isSettledOrSkipped() || translation.basedOnSourceRev < source.rev)) {
        if (!translation.isSettledOrSkipped()) translation.status = CaptionTrackStatus::Final;
        translation.basedOnSourceRev = source.rev;
        if (nowMs > 0) translation.updatedAtMs = nowMs;
        changed = true;
    }
    return changed;
}

} // namespace hoverdict
