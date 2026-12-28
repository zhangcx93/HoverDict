#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/caption_text_format.h"
#include "caption/caption_translator.h"
#include "ai/ai_chat_transport.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace hoverdict {

void CaptionReconciler::finishNonActiveStreamingSegments() {
    for (auto& s : segments_) {
        if (!isOpenTurnUnfinalizedSegment(s.id)) {
            if (s.streaming) s.translation.clear();
            s.streaming = false;
        }
    }
}

bool CaptionReconciler::updateSegmentTranslation(uint64_t segId,
                                                 const std::string& translationText,
                                                 bool isFinalTranslation,
                                                 uint64_t nowMs,
                                                 bool allowShorterReplacement,
                                                 bool isStreamingPartial,
                                                 uint64_t revision) {
    CaptionSegment* seg = findById(segId);
    if (!seg || translationText.empty()) return false;

    // Monotonic revision guard: an OS-preempted older callback can never overwrite a newer translation!
    if (revision != 0 && seg->transRevision != 0 && revision < seg->transRevision) {
        return false;
    }

    const bool openUnfinalized = isOpenTurnUnfinalizedSegment(segId);

    // A late speculative (!isFinalTranslation) update must never reopen a finalized turn or overwrite
    // a turn whose latest ASR frame was OriginalOnly / confirmed same-language. When a Stage-2-confirmed
    // `sameLanguage` interim is held visually bold while Stage-2 re-evaluates extended text,
    // `openTurnHadNonExpectOrConfirmedSame_` is false so a real translation can atomically land.
    if (!isFinalTranslation && (!openUnfinalized || (seg->sameLanguage && openTurnHadNonExpectOrConfirmedSame_))) {
        return false;
    }

    // Hold old translation steady during divergent SSE partials so text never flickers/replaces
    // mid-stream; allow strictly clean prefix extensions and punctuation refinements only.
    const bool holdShortPartial = isStreamingPartial || (!isFinalTranslation && !allowShorterReplacement);
    if (holdShortPartial && !seg->translation.empty()) {
        const std::string nOld = normalizeCaptionCompareKey(seg->translation);
        const std::string nNew = normalizeCaptionCompareKey(translationText);
        const bool sameNormPunctUpdate = (!nOld.empty() && nNew == nOld && translationText != seg->translation);
        const bool extendsPrefix = nOld.empty()
            ? !nNew.empty()
            : (nNew.size() > nOld.size() && nNew.compare(0, nOld.size(), nOld) == 0);
        if (!extendsPrefix && !sameNormPunctUpdate) {
            return false;
        }
    }

    const bool textChanged = (seg->translation != translationText);
    const bool nextStreaming = (isFinalTranslation && !isStreamingPartial) ? openUnfinalized : true;
    const bool streamChanged = (seg->streaming != nextStreaming);
    seg->translation = translationText;
    seg->sameLanguage = false;
    seg->streaming = nextStreaming;
    if (revision > seg->transRevision) seg->transRevision = revision;
    seg->updatedAtMs = nowMs;
    lastActivityMs_ = nowMs;
    return textChanged || streamChanged;
}

void CaptionReconciler::markSegmentTranslationDone(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (seg && !isOpenTurnUnfinalizedSegment(segId)) seg->streaming = false;
}

void CaptionReconciler::markSegmentStreaming(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (seg && !seg->sameLanguage) seg->streaming = true;
}

void CaptionReconciler::clearSegmentTranslationAndFinish(uint64_t segId) {
    CaptionSegment* seg = findById(segId);
    if (!seg) return;
    seg->translation.clear();
    seg->sameLanguage = true;
    if (!isOpenTurnUnfinalizedSegment(segId)) seg->streaming = false;
}

std::string CaptionReconciler::segmentOriginal(uint64_t segId) const {
    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (it->id == segId) return it->original;
    }
    return {};
}

std::vector<RealtimeSegmentAction> CaptionReconciler::collectUntranslatedRecent(size_t maxCount) const {
    std::vector<RealtimeSegmentAction> out;
    for (auto it = segments_.rbegin(); it != segments_.rend() && out.size() < maxCount; ++it) {
        if (!it->original.empty() && it->translation.empty() && !it->sameLanguage) {
            const bool isFin = !isOpenTurnUnfinalizedSegment(it->id);
            out.push_back(RealtimeSegmentAction{
                it->id, it->original, {}, {}, isFin, false, /*forceSpeculative=*/!isFin
            });
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::vector<RealtimeSegmentAction> CaptionReconciler::prepareTargetLanguageRetranslate(size_t maxCount,
                                                                                       bool markStreaming) {
    for (auto& s : segments_) {
        s.translation.clear();
        s.sameLanguage = false;
        s.transRevision = 0;
        if (!isOpenTurnUnfinalizedSegment(s.id)) s.streaming = false;
    }
    std::vector<RealtimeSegmentAction> out;
    for (auto it = segments_.rbegin(); it != segments_.rend() && out.size() < maxCount; ++it) {
        if (it->original.empty()) continue;
        if (markStreaming) it->streaming = true;
        const bool isFin = !isOpenTurnUnfinalizedSegment(it->id);
        out.push_back(RealtimeSegmentAction{
            it->id, it->original, {}, {}, isFin, false, /*forceSpeculative=*/!isFin
        });
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string CaptionReconciler::buildRollingContextBlock(size_t maxTurns,
                                                        size_t maxBytes,
                                                        uint64_t excludeSegId) const {
    const std::string body = buildPriorDialogueContext(excludeSegId, maxTurns, maxBytes, 0, 0, /*includeTranslations=*/false);
    if (body.empty()) return {};
    return "[Prior completed sentence (read-only terminology reference — NEVER repeat or continue)]\n" + body + "\n";
}

std::string CaptionReconciler::buildAsrContinuationPrompt(size_t maxBytes,
                                                          uint64_t excludeSegId,
                                                          uint64_t nowMs,
                                                          uint64_t maxAgeMs) const {
    if (segments_.empty() || maxBytes == 0) return {};
    std::string joined;
    uint64_t refTs = nowMs;

    for (auto it = segments_.rbegin(); it != segments_.rend(); ++it) {
        if (it->original.empty()) continue;
        if (it->id == excludeSegId || isOpenTurnSegment(it->id)) continue;
        if (maxAgeMs > 0 && it->updatedAtMs > 0) {
            if (refTs > 0 && refTs > it->updatedAtMs + maxAgeMs) break;
            refTs = it->updatedAtMs;
        }
        std::string cand = joined.empty() ? it->original : (it->original + " " + joined);
        if (cand.size() > maxBytes) {
            if (joined.empty()) {
                size_t start = cand.size() - maxBytes;
                while (start < cand.size() && (static_cast<unsigned char>(cand[start]) & 0xC0u) == 0x80u) ++start;
                joined = cand.substr(start);
            }
            break;
        }
        joined = std::move(cand);
    }
    return joined;
}

namespace {

std::string clipContextBulletTail(const std::string& line, size_t maxBytes) {
    const std::string body = line.size() > 2u ? line.substr(2u) : line;
    const size_t budget = (maxBytes > 2u) ? (maxBytes - 2u) : maxBytes;
    if (body.size() <= budget) return truncateUtf8Bytes(line, maxBytes);
    size_t start = body.size() - budget;
    while (start < body.size() && (static_cast<unsigned char>(body[start]) & 0xC0u) == 0x80u) ++start;
    if (start > 0 && start < body.size() && static_cast<unsigned char>(body[start]) < 0x80u && body[start] != ' ') {
        const size_t sp = body.find(' ', start);
        if (sp != std::string::npos && sp + 1u < body.size() && (body.size() - (sp + 1u)) >= 16u) start = sp + 1u;
    }
    return "- " + trimAscii(body.substr(start));
}

// Walks strictly backwards in chronological `segments_` order starting BEFORE `excludeSegId`
// (never comparing `it->id >= excludeSegId`, which silently drops post-hoc split rows with higher IDs!).
size_t findWalkStartIndex(const std::deque<CaptionSegment>& segments, uint64_t excludeSegId) {
    if (excludeSegId == 0) return segments.size();
    for (size_t i = segments.size(); i > 0; --i) {
        if (segments[i - 1].id == excludeSegId) return i - 1;
    }
    return segments.size();
}

} // namespace

std::string CaptionReconciler::buildPriorDialogueContext(uint64_t excludeSegId,
                                                         size_t maxTurns,
                                                         size_t maxBytes,
                                                         uint64_t nowMs,
                                                         uint64_t maxAgeMs,
                                                         bool includeTranslations) const {
    if (segments_.empty() || maxTurns == 0 || maxBytes == 0) return {};
    std::vector<std::string> lines;
    size_t usedBytes = 0;
    uint64_t prevTurnTs = nowMs;

    const size_t startIdx = findWalkStartIndex(segments_, excludeSegId);
    for (size_t i = startIdx; i > 0 && lines.size() < maxTurns; --i) {
        const auto& seg = segments_[i - 1];
        if (excludeSegId == 0 && isOpenTurnUnfinalizedSegment(seg.id)) continue;
        if (seg.original.empty()) continue;

        if (nowMs > 0 && maxAgeMs > 0 && seg.updatedAtMs > 0) {
            if (nowMs >= seg.updatedAtMs && (nowMs - seg.updatedAtMs) > maxAgeMs) break;
            if (prevTurnTs >= seg.updatedAtMs && (prevTurnTs - seg.updatedAtMs) > maxAgeMs) break;
            prevTurnTs = seg.updatedAtMs;
        }

        std::string line = "- " + seg.original;
        if (includeTranslations && !seg.streaming && !seg.translation.empty() && !seg.sameLanguage) {
            line += " => " + seg.translation;
        }
        if (usedBytes + line.size() + 1 > maxBytes) {
            if (!lines.empty()) break;
            line = clipContextBulletTail(line, maxBytes);
        }
        usedBytes += line.size() + 1;
        lines.push_back(std::move(line));
    }
    if (lines.empty()) return {};
    std::reverse(lines.begin(), lines.end());
    std::string out;
    out.reserve(usedBytes);
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out += lines[i];
    }
    return out;
}

std::vector<CaptionCommittedLine> CaptionReconciler::collectRecentFinalizedPairs(uint64_t excludeSegId,
                                                                                 size_t maxTurns,
                                                                                 uint64_t nowMs,
                                                                                 uint64_t maxAgeMs) const {
    std::vector<CaptionCommittedLine> out;
    if (maxTurns == 0 || segments_.empty()) return out;
    const size_t startIdx = findWalkStartIndex(segments_, excludeSegId);
    for (size_t i = startIdx; i > 0 && out.size() < maxTurns; --i) {
        const auto& seg = segments_[i - 1];
        if (seg.streaming || seg.sameLanguage || seg.original.empty() || seg.translation.empty()) continue;
        if (nowMs > 0 && maxAgeMs > 0 && seg.updatedAtMs > 0 &&
            nowMs > seg.updatedAtMs && (nowMs - seg.updatedAtMs) > maxAgeMs) {
            break;
        }
        out.push_back(CaptionCommittedLine{ trimAscii(seg.original), trimAscii(seg.translation) });
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string CaptionReconciler::buildContextReasonerTranscript(size_t maxTurns,
                                                              size_t maxBytes) const {
    return buildPriorDialogueContext(/*excludeSegId=*/0, maxTurns, maxBytes, 0, 0, /*includeTranslations=*/false);
}

namespace {

bool decodePartialJsonStringValue(const std::string& s, size_t openQuote, std::string& out, bool& outClosed) {
    out.clear();
    outClosed = false;
    if (openQuote >= s.size() || s[openQuote] != '"') return false;
    size_t i = openQuote + 1;
    while (i < s.size()) {
        const char c = s[i++];
        if (c == '"') { outClosed = true; return true; }
        if (c != '\\') { out.push_back(c); continue; }
        if (i >= s.size()) return true;
        const char e = s[i++];
        if (e == '"' || e == '\\' || e == '/') out.push_back(e);
        else if (e == 'n') out.push_back('\n');
        else if (e == 't') out.push_back(' ');
        else if (e == 'r') {}
        else if (e == 'u') {
            auto parseHex4 = [&](size_t pos, uint32_t& outHex) -> bool {
                if (pos + 4 > s.size()) return false;
                uint32_t v = 0;
                for (int k = 0; k < 4; ++k) {
                    const char h = s[pos + k];
                    v <<= 4;
                    if (h >= '0' && h <= '9') v |= static_cast<uint32_t>(h - '0');
                    else if (h >= 'a' && h <= 'f') v |= static_cast<uint32_t>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') v |= static_cast<uint32_t>(h - 'A' + 10);
                    else return false;
                }
                outHex = v;
                return true;
            };
            if (i + 4 > s.size()) return true;
            uint32_t cp = 0;
            if (!parseHex4(i, cp)) continue;
            i += 4;
            if (cp >= 0xD800u && cp <= 0xDBFFu) {
                if (i >= s.size() || (s[i] == '\\' && i + 6 > s.size())) return true;
                uint32_t low = 0;
                if (i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u' &&
                    parseHex4(i + 2, low) && low >= 0xDC00u && low <= 0xDFFFu) {
                    encodeUtf8Codepoint(0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u)), out);
                    i += 6;
                } else {
                    encodeUtf8Codepoint(0xFFFDu, out);
                }
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                encodeUtf8Codepoint(0xFFFDu, out);
            } else {
                encodeUtf8Codepoint(cp, out);
            }
        }
    }
    return true;
}

// Proper string-aware top-level JSON key value locator (never matches keys inside string values!).
size_t findTopLevelJsonKeyValueStart(const std::string& raw, size_t objStart, const char* targetKey) {
    const size_t keyLen = std::strlen(targetKey);
    size_t i = objStart;
    int depth = 0;
    while (i < raw.size()) {
        const char c = raw[i];
        if (c == '{' || c == '[') { ++depth; ++i; continue; }
        if (c == '}' || c == ']') { if (depth > 0) --depth; ++i; continue; }
        if (c != '"') { ++i; continue; }
        const size_t strStart = i;
        ++i;
        while (i < raw.size()) {
            if (raw[i] == '\\') { i += 2; continue; }
            if (raw[i] == '"') { ++i; break; }
            ++i;
        }
        if (depth == 1 && i <= raw.size() && (i - strStart) == keyLen + 2 &&
            raw.compare(strStart + 1, keyLen, targetKey) == 0) {
            size_t p = i;
            while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t' || raw[p] == '\r' || raw[p] == '\n')) ++p;
            if (p < raw.size() && raw[p] == ':') {
                ++p;
                while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t' || raw[p] == '\r' || raw[p] == '\n')) ++p;
                return p;
            }
        }
    }
    return std::string::npos;
}

std::string joinPrevAndCurSource(const std::string& prev, const std::string& cur) {
    std::string a = trimAscii(prev);
    const std::string b = trimAscii(cur);
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == '.' && (a.size() < 2 || a[a.size() - 2] != '.')) {
        a.pop_back();
        a = trimAscii(a);
    } else if (a.size() >= 3 && a.compare(a.size() - 3, 3, "\xE3\x80\x82") == 0) {
        a.erase(a.size() - 3);
        a = trimAscii(a);
    }
    return sanitizeCaptionTranscript(isUnspacedCjkUtf8(b) ? (a + b) : (a + " " + b), /*streamingPartial=*/false);
}

bool isWordCharLocalCp(uint32_t cp) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
           (cp >= '0' && cp <= '9') || (cp >= 0x0080u && isUnicodeLetterCp(cp));
}

std::string joinCaptionLinesInline(const std::string& a, const std::string& b) {
    const std::string ta = trimAscii(a), tb = trimAscii(b);
    if (ta.empty()) return tb;
    if (tb.empty()) return ta;
    return isUnspacedCjkUtf8(tb) ? (ta + tb) : (ta + " " + tb);
}

// Preserves at most one leading space on `A: world` / `"live_t": " world"` for spaced scripts
// while stripping accidental space before punctuation/CJK and collapsing whitespace/markdown.
std::string cleanAppendDeltaValue(const std::string& rawAfterColon, bool streamingPartial) {
    const bool wantLeadSpace = !rawAfterColon.empty() && (rawAfterColon[0] == ' ' || rawAfterColon[0] == '\t');
    std::string body = sanitizeCaptionTranscript(rawAfterColon, streamingPartial, /*isTranslation=*/true);
    if (body.empty()) return {};
    if (wantLeadSpace) {
        const unsigned char first = static_cast<unsigned char>(body[0]);
        const bool dropLead = (first == ',' || first == '.' || first == '!' || first == '?' ||
                               first == ';' || first == ':' || first == ')') ||
                              (first >= 0x80u && isUnspacedCjkUtf8(body));
        if (!dropLead) return " " + body;
    }
    return body;
}

std::string stripOptionalMarkdownFence(std::string s) {
    s = trimAscii(std::move(s));
    if (s.compare(0, 3, "```") != 0) return s;
    const size_t nl = s.find('\n');
    if (nl == std::string::npos) return {};
    s = trimAscii(s.substr(nl + 1));
    if (s.size() >= 3 && s.compare(s.size() - 3, 3, "```") == 0) {
        s = trimAscii(s.substr(0, s.size() - 3));
    }
    return s;
}

// Matches Helium line tags (`P`, `K`, `S`, `O:`, `T:`, `A:`, `R:`) even with optional bullets,
// `**bold**` wrappers, 0-2 spaces before `:`, or fullwidth `：` (`\xEF\xBC\x9A`).
bool matchHeliumLineTag(const std::string& rawLine, char& outTag, std::string& outRawAfterColon, bool& outHasColon) {
    outTag = 0;
    outRawAfterColon.clear();
    outHasColon = false;
    size_t i = 0;
    while (i < rawLine.size() && (rawLine[i] == ' ' || rawLine[i] == '\t')) ++i;
    if (i + 1 < rawLine.size() && (rawLine[i] == '-' || rawLine[i] == '*') && rawLine[i + 1] == ' ') i += 2;
    else if (i + 4 <= rawLine.size() && rawLine.compare(i, 4, "\xE2\x80\xA2 ") == 0) i += 4;
    while (i < rawLine.size() && (rawLine[i] == ' ' || rawLine[i] == '\t')) ++i;
    auto skipWrap = [&]() {
        while (i < rawLine.size()) {
            if (rawLine[i] == '`') { ++i; continue; }
            if (i + 1 < rawLine.size() && ((rawLine[i] == '*' && rawLine[i + 1] == '*') ||
                                           (rawLine[i] == '_' && rawLine[i + 1] == '_'))) { i += 2; continue; }
            break;
        }
    };
    skipWrap();
    if (i >= rawLine.size()) return false;
    const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(rawLine[i])));
    if (ch != 'P' && ch != 'K' && ch != 'S' && ch != 'O' && ch != 'T' && ch != 'A' && ch != 'R') return false;
    ++i;
    skipWrap();
    size_t sp = 0;
    while (i < rawLine.size() && (rawLine[i] == ' ' || rawLine[i] == '\t') && sp < 2u) { ++i; ++sp; }
    if (i < rawLine.size() && rawLine[i] == ':') {
        outHasColon = true;
        ++i;
    } else if (i + 3 <= rawLine.size() && rawLine.compare(i, 3, "\xEF\xBC\x9A") == 0) {
        outHasColon = true;
        i += 3;
    } else {
        skipWrap();
        while (i < rawLine.size() && (rawLine[i] == ' ' || rawLine[i] == '\t')) ++i;
        if (i == rawLine.size() && (ch == 'P' || ch == 'K' || ch == 'S')) {
            outTag = ch;
            return true;
        }
        return false;
    }
    skipWrap();
    outTag = ch;
    outRawAfterColon = rawLine.substr(i);
    return true;
}

// Deduplicated helper: when `mergePrev` is set, auto-prepend `fallbackPrevOrig` onto `completed[0]`
// if the model emitted only the current speech span, or fold a live `replace` onto `<prev>+cur`.
bool applyMergePrevAutoPrepend(CaptionLiveDeltaParsed& out,
                               const std::string& fallbackOrig,
                               const std::string& fallbackPrevOrig,
                               const std::string& liveReplaceText) {
    if (!out.mergePrev || fallbackPrevOrig.empty()) return false;
    if (!out.completed.empty()) {
        if (!doesLineCoverPrevPrefix(fallbackPrevOrig, out.completed[0].orig) &&
            !fallbackOrig.empty() && areCommittedLinesGroundedInSource(fallbackOrig, { out.completed[0] })) {
            out.completed[0].orig = joinPrevAndCurSource(fallbackPrevOrig, out.completed[0].orig);
        }
        return false;
    }
    if (!liveReplaceText.empty() && !fallbackOrig.empty()) {
        out.completed.push_back(CaptionCommittedLine{ joinPrevAndCurSource(fallbackPrevOrig, fallbackOrig), liveReplaceText });
        out.liveOp = "keep";
        out.liveText.clear();
        return true;
    }
    return false;
}

std::string extractLeadingSliceBeforeNextLine(const std::string& curOrig, const std::string& nextLineOrig) {
    const std::string curNorm = normalizeCaptionCompareKey(curOrig);
    const std::string nextNorm = normalizeCaptionCompareKey(nextLineOrig);
    if (curNorm.empty() || nextNorm.empty()) return {};
    std::vector<size_t> nextBytes;
    for (size_t bi = 0; bi < nextNorm.size(); ) { nextBytes.push_back(bi); decodeUtf8Codepoint(nextNorm, bi); }
    const size_t ancLen = std::min<size_t>(10u, nextBytes.size());
    const std::string anc = (ancLen < nextBytes.size()) ? nextNorm.substr(0, nextBytes[ancLen]) : nextNorm;
    const size_t found = curNorm.find(anc);
    if (found == std::string::npos || found == 0) return {};
    const size_t targetCps = countUtf8Codepoints(curNorm.substr(0, found));
    size_t i = 0, seen = 0;
    while (i < curOrig.size() && seen < targetCps) {
        if (isWordCharLocalCp(decodeUtf8Codepoint(curOrig, i))) ++seen;
    }
    while (i < curOrig.size()) {
        size_t probe = i;
        const uint32_t cp = decodeUtf8Codepoint(curOrig, probe);
        if (isWordCharLocalCp(cp) || cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == 0x3000u ||
            cp == '(' || cp == '[' || cp == '"' || cp == 0x201Cu || cp == 0x300Cu || cp == 0xFF08u) break;
        i = probe;
    }
    return trimAscii(curOrig.substr(0, i));
}

bool parseHeliumTaggedLines(const std::string& s,
                            CaptionLiveDeltaParsed& out,
                            const std::string& fallbackOrig,
                            const std::string& fallbackPrevOrig,
                            bool isFinal) {
    out = CaptionLiveDeltaParsed{};
    bool sawAnyTag = false, sawO = false, sawSingleT = false;
    char curField = 0;
    std::string pendingO, singleT;

    for (size_t pos = 0; pos < s.size(); ) {
        size_t eol = s.find('\n', pos);
        if (eol == std::string::npos) eol = s.size();
        std::string rawLine = s.substr(pos, eol - pos);
        pos = eol + 1;
        while (!rawLine.empty() && rawLine.back() == '\r') rawLine.pop_back();
        const std::string line = trimAscii(rawLine);
        if (line.empty()) continue;

        char tag = 0;
        std::string afterColon;
        bool hasColon = false;
        if (isSameLanguageCaptionSentinel(line)) {
            sawAnyTag = true;
            curField = 0;
            if (sawO && !pendingO.empty()) {
                out.completed.push_back(CaptionCommittedLine{ std::move(pendingO), {} });
                pendingO.clear();
            } else {
                out.liveOp = "already_target_lang";
            }
            continue;
        }
        if (matchHeliumLineTag(rawLine, tag, afterColon, hasColon)) {
            const std::string trimVal = trimAscii(afterColon);
            const std::string lowVal = toLowerAscii(trimVal);
            if (tag == 'P') {
                sawAnyTag = true;
                curField = 0;
                const bool explicitFalse = hasColon && (lowVal == "0" || lowVal == "false" || lowVal == "no");
                out.mergePrev = !explicitFalse && !fallbackPrevOrig.empty();
            } else if (tag == 'K') {
                sawAnyTag = true;
                curField = 0;
                out.liveOp = "keep";
            } else if (tag == 'S') {
                sawAnyTag = true;
                curField = 0;
                if (sawO && !pendingO.empty()) {
                    out.completed.push_back(CaptionCommittedLine{ std::move(pendingO), {} });
                    pendingO.clear();
                } else {
                    out.liveOp = "already_target_lang";
                }
            } else if (tag == 'O') {
                sawAnyTag = true;
                sawO = true;
                curField = 'O';
                // Never commit an unclosed prior `pendingO` with empty `trans` (which falsely sets `sameLanguage=true`!).
                pendingO = sanitizeCaptionTranscript(trimVal, /*streamingPartial=*/false);
            } else if (tag == 'T') {
                sawAnyTag = true;
                curField = 'T';
                const bool explicitSame = (trimVal == "S" || trimVal == "s" || isSameLanguageCaptionSentinel(trimVal));
                std::string tVal = explicitSame ? std::string{}
                    : sanitizeCaptionTranscript(trimVal, /*streamingPartial=*/false, /*isTranslation=*/true);
                if (!pendingO.empty()) {
                    out.completed.push_back(CaptionCommittedLine{ std::move(pendingO), std::move(tVal) });
                    pendingO.clear();
                    curField = 'C';
                } else {
                    sawSingleT = true;
                    singleT = singleT.empty() ? std::move(tVal) : joinCaptionLinesInline(singleT, tVal);
                }
            } else if (tag == 'A') {
                sawAnyTag = true;
                curField = 'A';
                out.liveOp = "append";
                out.liveText = cleanAppendDeltaValue(afterColon, /*streamingPartial=*/false);
            } else if (tag == 'R') {
                sawAnyTag = true;
                curField = 'R';
                if (trimVal == "S" || trimVal == "s" || isSameLanguageCaptionSentinel(trimVal)) {
                    out.liveOp = "already_target_lang";
                    out.liveText.clear();
                    curField = 0;
                } else {
                    out.liveOp = "replace";
                    const std::string rClean = sanitizeCaptionTranscript(trimVal, /*streamingPartial=*/false, /*isTranslation=*/true);
                    out.liveText = (out.liveOp == "replace" && !out.liveText.empty())
                        ? joinCaptionLinesInline(out.liveText, rClean) : rClean;
                }
            }
        } else if (sawAnyTag && curField != 0) {
            // Multi-line continuation under an active tag.
            if (curField == 'O') {
                pendingO = joinCaptionLinesInline(pendingO, sanitizeCaptionTranscript(line, false));
            } else if (curField == 'C' && !out.completed.empty()) {
                out.completed.back().trans = joinCaptionLinesInline(
                    out.completed.back().trans, sanitizeCaptionTranscript(line, false, true));
            } else if (curField == 'T') {
                singleT = joinCaptionLinesInline(singleT, sanitizeCaptionTranscript(line, false, true));
            } else if (curField == 'R' || curField == 'A') {
                out.liveText = joinCaptionLinesInline(out.liveText, sanitizeCaptionTranscript(line, false, true));
            }
        }
    }
    // NOTE: An unclosed trailing `pendingO` at EOF (missing `T:` / `S`) is truncated — do NOT push `{pendingO, ""}`!
    if (!sawAnyTag) return false;
    if (fallbackPrevOrig.empty()) out.mergePrev = false;

    if (sawSingleT && out.completed.empty()) {
        if (singleT.empty() && !out.mergePrev) {
            out.liveOp = "already_target_lang";
        } else if (!isFinal && !out.mergePrev) {
            out.liveOp = "replace"; out.liveText = singleT;
        } else {
            const std::string synth = (out.mergePrev && !fallbackPrevOrig.empty())
                ? joinPrevAndCurSource(fallbackPrevOrig, fallbackOrig)
                : sanitizeCaptionTranscript(fallbackOrig, /*streamingPartial=*/false);
            if (!synth.empty()) out.completed.push_back(CaptionCommittedLine{ synth, singleT });
            else { out.liveOp = "replace"; out.liveText = singleT; }
        }
    } else if (sawSingleT && !out.completed.empty() && !singleT.empty()) {
        const std::string leadCur = extractLeadingSliceBeforeNextLine(fallbackOrig, out.completed[0].orig);
        if (!leadCur.empty()) {
            const std::string synth0 = (out.mergePrev && !fallbackPrevOrig.empty())
                ? joinPrevAndCurSource(fallbackPrevOrig, leadCur) : leadCur;
            out.completed.insert(out.completed.begin(), CaptionCommittedLine{ synth0, singleT });
        }
    }
    if (applyMergePrevAutoPrepend(out, fallbackOrig, fallbackPrevOrig,
                                  (out.liveOp == "replace") ? out.liveText : std::string{})) {
        return true;
    }
    if (out.liveOp.empty() && !out.completed.empty()) out.liveOp = "keep";
    if (out.completed.empty() && out.liveOp.empty()) {
        // If `O:` contained only `[SILENCE]` (empty after sanitize) without any translation, hold as no-op!
        if (!sawO || !pendingO.empty()) return false;
        out.liveOp = "keep";
    }
    return true;
}

} // namespace

bool parseCaptionLiveDeltaJson(const std::string& raw,
                               CaptionLiveDeltaParsed& out,
                               const std::string& fallbackOrig,
                               const std::string& fallbackPrevOrig,
                               bool isFinal) {
    out = CaptionLiveDeltaParsed{};
    const std::string s = stripOptionalMarkdownFence(ai_detail::stripThinkBlocks(raw));
    if (s.empty()) return false;

    // 1. Native Helium flat line-tagged protocol (`P` / `O:` / `T:` / `A:` / `R:` / `K` / `S`)
    if (s.front() != '{' && parseHeliumTaggedLines(s, out, fallbackOrig, fallbackPrevOrig, isFinal)) {
        return true;
    }

    // 2. Schema-enforced Gemini JSON (`CaptionLiveDelta`, parsed with fault-tolerant `parseLlmJsonObject`)
    JsonValue obj;
    if (!ai_detail::parseLlmJsonObject(s, obj) || !obj.isObject()) return false;

    const bool compactMerge = obj.has("p") &&
        (obj.get("p").isBool() ? obj.get("p").asBool(false) : (obj.get("p").asInt(0) != 0));
    out.mergePrev = !fallbackPrevOrig.empty() &&
        (obj.has("merge_prev") ? obj.get("merge_prev").asBool(false) : compactMerge);

    const std::string opStr = obj.has("live_op") ? obj.get("live_op").asString() : obj.get("op").asString();
    const std::string txtStr = obj.has("live_t") ? obj.get("live_t").asString()
        : (obj.has("t") ? obj.get("t").asString() : obj.get("text").asString());
    std::string opNorm = toLowerAscii(trimAscii(opStr));
    if (opNorm == "a") opNorm = "append";
    else if (opNorm == "r") opNorm = "replace";
    else if (opNorm == "k") opNorm = "keep";
    else if (opNorm == "s") opNorm = "already_target_lang";
    const std::string cleanLiveText = (opNorm == "append")
        ? cleanAppendDeltaValue(txtStr, /*streamingPartial=*/false)
        : sanitizeCaptionTranscript(txtStr, /*streamingPartial=*/false, /*isTranslation=*/true);

    std::vector<std::string> bareStrings;
    const JsonValue* compArr = (obj.has("completed") && obj.get("completed").isArray()) ? &obj.get("completed")
        : ((obj.has("c") && obj.get("c").isArray()) ? &obj.get("c") : nullptr);
    if (compArr) {
        for (const auto& item : compArr->asArray()) {
            std::string o, t;
            if (item.isObject()) {
                o = sanitizeCaptionTranscript(item.get("o").asString(), /*streamingPartial=*/false);
                t = sanitizeCaptionTranscript(item.get("t").asString(), /*streamingPartial=*/false, /*isTranslation=*/true);
            } else if (item.isArray() && item.asArray().size() >= 2u) {
                o = sanitizeCaptionTranscript(item.asArray()[0].asString(), /*streamingPartial=*/false);
                t = sanitizeCaptionTranscript(item.asArray()[1].asString(), /*streamingPartial=*/false, /*isTranslation=*/true);
            } else if (item.isString()) {
                bareStrings.push_back(item.asString());
            }
            if (!o.empty()) out.completed.push_back(CaptionCommittedLine{ std::move(o), std::move(t) });
        }
    }

    if (out.completed.empty() && !bareStrings.empty()) {
        std::string joined;
        for (const auto& rawStr : bareStrings) {
            const std::string p = sanitizeCaptionTranscript(rawStr, /*streamingPartial=*/false, /*isTranslation=*/true);
            if (p.empty()) continue;
            if (!joined.empty() && !isUnspacedCjkUtf8(p)) joined.push_back(' ');
            joined += p;
        }
        if (!isFinal && !out.mergePrev) {
            out.liveOp = "replace";
            out.liveText = joined;
            return !out.liveText.empty();
        }
        const std::string synth = (out.mergePrev && !fallbackPrevOrig.empty())
            ? joinPrevAndCurSource(fallbackPrevOrig, fallbackOrig)
            : sanitizeCaptionTranscript(fallbackOrig, /*streamingPartial=*/false);
        if (!synth.empty()) out.completed.push_back(CaptionCommittedLine{ synth, std::move(joined) });
    }

    if (applyMergePrevAutoPrepend(out, fallbackOrig, fallbackPrevOrig,
                                  (opNorm == "replace") ? cleanLiveText : std::string{})) {
        return true;
    }

    out.liveOp = std::move(opNorm);
    if (out.liveOp != "append" && out.liveOp != "replace" && out.liveOp != "keep" && out.liveOp != "already_target_lang") {
        if (out.completed.empty() && !obj.asObject().empty()) return false;
        out.liveOp = "keep";
    }
    out.liveText = cleanLiveText;
    return true;
}

bool tryExtractCaptionLiveDeltaPartial(const std::string& raw, std::string& outOp, std::string& outText) {
    outOp.clear();
    outText.clear();
    std::string stripped = ai_detail::stripThinkBlocks(raw);
    size_t i = 0;
    while (i < stripped.size() && (stripped[i] == ' ' || stripped[i] == '\t' || stripped[i] == '\r' || stripped[i] == '\n')) ++i;
    if (i + 3 <= stripped.size() && stripped.compare(i, 3, "```") == 0) {
        const size_t fnl = stripped.find('\n', i + 3);
        if (fnl == std::string::npos) return false;
        i = fnl + 1;
        while (i < stripped.size() && (stripped[i] == ' ' || stripped[i] == '\t' || stripped[i] == '\r' || stripped[i] == '\n')) ++i;
    }
    if (i >= stripped.size()) return false;

    // 1. Flat line-tagged Helium protocol: streams from token #2 on BOTH live (`A:`/`R:`) AND 1-line finals (`T:`)!
    // Holds cleanly if output begins with `P` (merge_prev), `O:` (multi-line split), `K`, or `S`.
    if (stripped[i] != '{') {
        const size_t nl = stripped.find('\n', i);
        if (nl != std::string::npos) {
            const std::string rest = trimAscii(stripped.substr(nl + 1));
            if (!rest.empty() && rest != "```") return false;
        }
        const std::string firstLine = stripped.substr(i, (nl == std::string::npos) ? std::string::npos : (nl - i));
        char tag = 0;
        std::string body;
        bool hasColon = false;
        if (!matchHeliumLineTag(firstLine, tag, body, hasColon) || !hasColon) return false;
        if (tag != 'A' && tag != 'R' && tag != 'T') return false;
        if (tag == 'A') {
            outOp = "append";
            outText = cleanAppendDeltaValue(body, /*streamingPartial=*/true);
        } else {
            const std::string trimmedBody = trimAscii(body);
            // Suppress 1-frame flash of `"S"` / `"[SA"` / `"[SI"` sentinels while streaming `"Same"` from token `"Sa"`!
            if (trimmedBody.empty() || trimmedBody == "S" || trimmedBody == "s" ||
                isSameLanguageCaptionSentinel(trimmedBody) || toLowerAscii(trimmedBody) == "[silence]" ||
                (trimmedBody.front() == '[' && trimmedBody.find(']') == std::string::npos && trimmedBody.size() <= 16u)) {
                return false;
            }
            outOp = "replace";
            outText = sanitizeCaptionTranscript(trimmedBody, /*streamingPartial=*/true, /*isTranslation=*/true);
        }
        return !outText.empty();
    }

    // 2. JSON `CaptionLiveDelta` (proper string-aware top-level key lookup!)
    auto isFieldFalseOrAbsent = [&](const char* key) -> bool {
        const size_t p = findTopLevelJsonKeyValueStart(stripped, i, key);
        if (p == std::string::npos) return true;
        return stripped.compare(p, 5, "false") == 0 || stripped[p] == '0';
    };
    if (!isFieldFalseOrAbsent("merge_prev") || !isFieldFalseOrAbsent("p")) return false;

    auto isArrayEmptyOrAbsent = [&](const char* key) -> bool {
        size_t p = findTopLevelJsonKeyValueStart(stripped, i, key);
        if (p == std::string::npos) return true;
        if (stripped[p] != '[') return false;
        ++p;
        while (p < stripped.size() && (stripped[p] == ' ' || stripped[p] == '\t' || stripped[p] == '\r' || stripped[p] == '\n')) ++p;
        return p < stripped.size() && stripped[p] == ']';
    };
    if (!isArrayEmptyOrAbsent("completed") || !isArrayEmptyOrAbsent("c")) return false;

    size_t opQ = findTopLevelJsonKeyValueStart(stripped, i, "live_op");
    if (opQ == std::string::npos) opQ = findTopLevelJsonKeyValueStart(stripped, i, "op");
    if (opQ == std::string::npos || opQ >= stripped.size() || stripped[opQ] != '"') return false;
    bool opClosed = false;
    if (!decodePartialJsonStringValue(stripped, opQ, outOp, opClosed) || !opClosed) return false;
    outOp = toLowerAscii(trimAscii(outOp));
    if (outOp == "a") outOp = "append";
    else if (outOp == "r") outOp = "replace";
    if (outOp != "append" && outOp != "replace") return false;

    size_t txtQ = findTopLevelJsonKeyValueStart(stripped, i, "live_t");
    if (txtQ == std::string::npos) txtQ = findTopLevelJsonKeyValueStart(stripped, i, "t");
    if (txtQ == std::string::npos) txtQ = findTopLevelJsonKeyValueStart(stripped, i, "text");
    if (txtQ == std::string::npos || txtQ >= stripped.size() || stripped[txtQ] != '"') return false;
    bool txtClosed = false;
    decodePartialJsonStringValue(stripped, txtQ, outText, txtClosed);
    if (outOp == "append") {
        outText = cleanAppendDeltaValue(outText, /*streamingPartial=*/!txtClosed);
    } else {
        outText = sanitizeCaptionTranscript(std::move(outText), /*streamingPartial=*/!txtClosed, /*isTranslation=*/true);
    }
    return !outText.empty();
}

bool parseCaptionLocalLinesJson(const std::string& raw, CaptionLocalLinesParsed& out) {
    out = CaptionLocalLinesParsed{};
    const std::string s = trimAscii(ai_detail::stripThinkBlocks(raw));
    JsonValue obj;
    if (!ai_detail::parseLlmJsonObject(s, obj) || !obj.isObject()) return false;
    if (!obj.has("lines") && !obj.has("same_lang")) return false;

    out.sameLang = obj.get("same_lang").asBool(false);
    out.mergePrev = obj.get("merge_prev").asBool(false);
    bool anyNonEmptyTrans = false;
    if (obj.has("lines") && obj.get("lines").isArray()) {
        for (const auto& item : obj.get("lines").asArray()) {
            if (!item.isObject()) continue;
            const std::string o = sanitizeCaptionTranscript(item.get("o").asString(), /*streamingPartial=*/false);
            std::string rawT = trimAscii(item.get("t").asString());
            std::string t = isSameLanguageCaptionSentinel(rawT) ? std::string{}
                : sanitizeCaptionTranscript(std::move(rawT), /*streamingPartial=*/false, /*isTranslation=*/true);
            if (!o.empty()) {
                if (!t.empty()) anyNonEmptyTrans = true;
                out.lines.push_back(CaptionCommittedLine{ o, std::move(t) });
            }
        }
    }
    if (!out.lines.empty() && !anyNonEmptyTrans && !out.mergePrev) {
        out.sameLang = true;
        out.lines.clear();
    }
    return out.sameLang || !out.lines.empty();
}

bool tryExtractCaptionLocalLinesPartial(const std::string& raw,
                                        const std::string& fullInputOrig,
                                        std::string& outPartialTrans) {
    outPartialTrans.clear();
    const std::string stripped = ai_detail::stripThinkBlocks(raw);
    const size_t objStart = stripped.find('{');
    if (objStart == std::string::npos) return false;
    auto requireFalse = [&](const char* key) -> bool {
        const size_t p = findTopLevelJsonKeyValueStart(stripped, objStart, key);
        if (p == std::string::npos) return true;
        return stripped.compare(p, 5, "false") == 0;
    };
    if (!requireFalse("same_lang") || !requireFalse("merge_prev")) return false;
    const size_t linesVal = findTopLevelJsonKeyValueStart(stripped, objStart, "lines");
    if (linesVal == std::string::npos || stripped[linesVal] != '[') return false;
    const size_t obj1 = stripped.find('{', linesVal + 1);
    if (obj1 == std::string::npos) return false;

    const size_t oQ = findTopLevelJsonKeyValueStart(stripped, obj1, "o");
    if (oQ == std::string::npos || oQ >= stripped.size() || stripped[oQ] != '"') return false;
    std::string oVal;
    bool oClosed = false;
    if (!decodePartialJsonStringValue(stripped, oQ, oVal, oClosed) || !oClosed) return false;

    const size_t normOCps = countUtf8Codepoints(normalizeCaptionCompareKey(oVal));
    const size_t normFullCps = countUtf8Codepoints(normalizeCaptionCompareKey(fullInputOrig));
    if (normFullCps > 0 && normOCps + 3u < normFullCps) return false;

    const size_t tQ = findTopLevelJsonKeyValueStart(stripped, obj1, "t");
    if (tQ == std::string::npos || tQ >= stripped.size() || stripped[tQ] != '"') return false;
    std::string tVal;
    bool tClosed = false;
    decodePartialJsonStringValue(stripped, tQ, tVal, tClosed);
    if (tClosed) {
        const size_t obj1End = stripped.find('}', tQ);
        if (obj1End != std::string::npos && stripped.find('{', obj1End + 1) != std::string::npos) return false;
    }
    const std::string tTrim = trimAscii(tVal);
    if (isSameLanguageCaptionSentinel(tTrim) ||
        (!tClosed && !tTrim.empty() && tTrim.front() == '[' && tTrim.size() <= 16u)) {
        return false;
    }
    outPartialTrans = sanitizeCaptionTranscript(std::move(tVal), /*streamingPartial=*/!tClosed, /*isTranslation=*/true);
    return !outPartialTrans.empty();
}

namespace {

bool isCleanCommittedPrefixCutBoundary(const std::string& fullText, size_t cut) {
    if (cut == 0 || cut >= fullText.size()) return true;
    const unsigned char p = static_cast<unsigned char>(fullText[cut - 1]);
    const bool prevBound = (p <= 0x20u || p == '.' || p == ',' || p == '?' || p == '!' || p == ';' || p == ':' || p == '"' || p == ')');
    size_t probe = cut;
    const uint32_t nextCp = decodeUtf8Codepoint(fullText, probe);
    return prevBound || nextCp <= 0x20u || isUnspacedScriptCp(nextCp) || !isUnicodeLetterCp(nextCp);
}

} // namespace

std::string CaptionReconciler::reconcileCommittedTurnRows(const std::string& fullWithMerged,
                                                          bool isFinal,
                                                          uint64_t nowMs,
                                                          bool& inoutChanged,
                                                          std::vector<RealtimeSegmentAction>& outActions,
                                                          std::string* outPrependedLead,
                                                          uint64_t* outPrependedAnchorSegId,
                                                          size_t* outMatchedSpanIdx) {
    if (outPrependedLead) outPrependedLead->clear();
    if (outPrependedAnchorSegId) *outPrependedAnchorSegId = 0;
    if (outMatchedSpanIdx) *outMatchedSpanIdx = 0;
    if (openTurnCommittedSpans_.empty()) return sliceOpenTurnUncommitted(fullWithMerged);
    const size_t cut = openTurnCommittedPrefix_.size();
    if (cut > 0 && fullWithMerged.size() >= cut &&
        fullWithMerged.compare(0, cut, openTurnCommittedPrefix_) == 0 &&
        isCleanCommittedPrefixCutBoundary(fullWithMerged, cut)) {
        std::string tail = (cut < fullWithMerged.size()) ? trimAscii(fullWithMerged.substr(cut)) : std::string{};
        if (!tail.empty() && openTurnCommittedSpans_.back().nextHeadHint.empty()) {
            openTurnCommittedSpans_.back().nextHeadHint = tail;
        }
        return tail;
    }

    size_t curByte = 0, startSpanIdx = 0;
    const std::string fullNorm = normalizeCaptionCompareKey(fullWithMerged);
    for (size_t k = 0; k < openTurnCommittedSpans_.size(); ++k) {
        const auto& spk = openTurnCommittedSpans_[k];
        if (spk.normCps < 5u) continue;
        size_t spanStartCps = static_cast<size_t>(-1);
        for (size_t hc : { size_t{ 8u }, size_t{ 6u }, size_t{ 5u } }) {
            size_t headBytes = 0, headSeen = 0;
            while (headBytes < spk.asrNormKey.size() && headSeen < hc) { decodeUtf8Codepoint(spk.asrNormKey, headBytes); ++headSeen; }
            if (headSeen < std::min<size_t>(hc, spk.normCps)) continue;
            const std::string headNeedle = spk.asrNormKey.substr(0, headBytes);
            const size_t hit = !headNeedle.empty() ? fullNorm.find(headNeedle) : std::string::npos;
            if (hit != std::string::npos) {
                spanStartCps = (hit > 0) ? countUtf8Codepoints(fullNorm.substr(0, hit)) : 0u;
                break;
            }
        }
        if (spanStartCps == static_cast<size_t>(-1) && !spk.tailAnchor.empty() &&
            countUtf8Codepoints(spk.tailAnchor) >= 6u) {
            const size_t tHit = fullNorm.find(spk.tailAnchor);
            if (tHit != std::string::npos) {
                const size_t endCps = countUtf8Codepoints(fullNorm.substr(0, tHit + spk.tailAnchor.size()));
                spanStartCps = (endCps > spk.normCps + 3u) ? (endCps - spk.normCps) : 0u;
            }
        }
        if (spanStartCps != static_cast<size_t>(-1)) {
            startSpanIdx = k;
            if (outMatchedSpanIdx) *outMatchedSpanIdx = k;
            if (spanStartCps >= 6u) {
                curByte = findUncommittedTurnTailByteOffset(fullWithMerged, spanStartCps);
                if (outPrependedLead && curByte > 0) *outPrependedLead = trimAscii(fullWithMerged.substr(0, curByte));
                if (outPrependedAnchorSegId) *outPrependedAnchorSegId = spk.segId;
            }
            break;
        }
    }

    for (size_t j = startSpanIdx; j < openTurnCommittedSpans_.size(); ++j) {
        while (curByte < fullWithMerged.size() && static_cast<unsigned char>(fullWithMerged[curByte]) <= 0x20u) ++curByte;
        if (curByte >= fullWithMerged.size()) break;
        auto& sp = openTurnCommittedSpans_[j];
        if (!sp.asrSlice.empty() && fullWithMerged.size() >= curByte + sp.asrSlice.size() &&
            fullWithMerged.compare(curByte, sp.asrSlice.size(), sp.asrSlice) == 0 &&
            isCleanCommittedPrefixCutBoundary(fullWithMerged, curByte + sp.asrSlice.size())) {
            curByte += sp.asrSlice.size();
            while (curByte < fullWithMerged.size() && static_cast<unsigned char>(fullWithMerged[curByte]) <= 0x20u) ++curByte;
            continue;
        }
        const std::string rem = fullWithMerged.substr(curByte);
        std::string nextHint = (j + 1u < openTurnCommittedSpans_.size())
            ? (!openTurnCommittedSpans_[j + 1u].asrSlice.empty() ? openTurnCommittedSpans_[j + 1u].asrSlice : sp.nextHeadHint)
            : ((openTurnSegIds_.size() == 1u && !segmentOriginal(openTurnSegIds_[0]).empty())
                   ? segmentOriginal(openTurnSegIds_[0]) : sp.nextHeadHint);

        const size_t relCut = findUncommittedTurnTailByteOffset(rem, sp.normCps, sp.tailAnchor, nextHint);
        const std::string newSlice = trimAscii(rem.substr(0, relCut));
        const std::string newNorm = normalizeCaptionCompareKey(newSlice);
        const size_t newNormCps = countUtf8Codepoints(newNorm);
        const bool unrelated = isUnrelatedTurnRewrite(sp.asrSlice, newSlice);
        CaptionSegment* cSeg = findById(sp.segId);
        const bool wouldSwallowLiveTail = (j + 1u == openTurnCommittedSpans_.size() && !openTurnSegIds_.empty() &&
                                           relCut >= rem.size() && newNormCps <= sp.normCps);
        const bool validRepair = !newNorm.empty() && newNorm != sp.asrNormKey && !wouldSwallowLiveTail &&
                                 !unrelated && newNormCps <= sp.normCps + std::max<size_t>(10u, sp.normCps / 3u);
        if (validRepair) {
            if (cSeg && cSeg->original != newSlice) { cSeg->original = newSlice; cSeg->updatedAtMs = nowMs; inoutChanged = true; }
            sp.asrSlice = newSlice;
            sp.asrNormKey = newNorm;
            sp.normCps = newNormCps;
            sp.tailAnchor = buildCommittedTurnAnchor({ { newSlice, {} } });
        }
        if (!unrelated) curByte = std::min(fullWithMerged.size(), curByte + relCut);
    }

    commitOpenTurnPrefixBytes(fullWithMerged, curByte);
    std::string tail = (curByte < fullWithMerged.size()) ? trimAscii(fullWithMerged.substr(curByte)) : std::string{};
    if (!tail.empty() && !openTurnCommittedSpans_.empty()) openTurnCommittedSpans_.back().nextHeadHint = tail;
    return tail;
}

} // namespace hoverdict
