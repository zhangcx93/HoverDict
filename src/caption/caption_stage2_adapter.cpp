#include "caption/caption_stage2_adapter.h"
#include "caption/caption_context.h"
#include "caption/caption_reconciler.h"
#include "caption/caption_stream_align.h"
#include "caption/realtime_caption_session.h"
#include "common/json_lite.h"
#include "common/utf8.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <utility>

namespace hoverdict {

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

bool looksLikeUnparsedJsonOrProtocolLeak(const std::string& s) {
    const std::string t = trimAscii(s);
    if (t.empty()) return false;
    if (t.compare(0, 3, "```") == 0) return true;
    if (t.find('{') != std::string::npos &&
        (t.find("\"c\"") != std::string::npos || t.find("\"completed\"") != std::string::npos ||
         t.find("\"lines\"") != std::string::npos || t.find("\"live_op\"") != std::string::npos ||
         t.find("\"live_t\"") != std::string::npos || t.find("\"merge_prev\"") != std::string::npos ||
         t.find("\"op\"") != std::string::npos || t.find("\"same_lang\"") != std::string::npos)) return true;
    const std::string lo = toLowerAscii(t);
    if (lo == "p" || lo == "p:" || lo == "k" || lo == "k:" || lo == "s" || lo == "s:" ||
        lo == "o" || lo == "o:" || lo == "a" || lo == "a:" || lo == "r" || lo == "r:" ||
        lo == "t" || lo == "t:") return true;
    if (t.size() >= 2 && (t[1] == ':' || (t.size() >= 4 && t.compare(1, 3, "\xEF\xBC\x9A") == 0))) {
        const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(t[0])));
        if (ch == 'O' || ch == 'P' || ch == 'K' || ch == 'S' || ch == 'A' || ch == 'R' || ch == 'T') return true;
    }
    return t.size() >= 2 && (t[0] == 'P' || t[0] == 'p') && (t[1] == '\n' || t[1] == '\r');
}

bool mightStillBeSameSentinelPrefix(const std::string& raw) {
    const std::string t = trimAscii(raw);
    if (t.empty()) return true;
    if (t[0] != '[') return false;
    const std::string lo = toLowerAscii(t);
    return lo.size() <= 6 && std::string("[same]").compare(0, lo.size(), lo) == 0;
}

bool isStreamingVerbatimPrefix(const std::string& src, const std::string& partialTr) {
    if (src.empty() || partialTr.empty()) return false;
    const std::string ns = normalizeCaptionCompareKey(src), np = normalizeCaptionCompareKey(partialTr);
    return !np.empty() && ns.size() >= np.size() && ns.compare(0, np.size(), np) == 0;
}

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
                size_t inlineT = trimVal.find(" T:");
                if (inlineT == std::string::npos) inlineT = trimVal.find("\tT:");
                if (inlineT != std::string::npos) {
                    std::string oPart = sanitizeCaptionTranscript(trimAscii(trimVal.substr(0, inlineT)), false);
                    std::string tRaw = trimAscii(trimVal.substr(inlineT + 3u));
                    const bool explicitSame = (tRaw == "S" || tRaw == "s" || isSameLanguageCaptionSentinel(tRaw));
                    std::string tPart = explicitSame ? std::string{}
                        : sanitizeCaptionTranscript(tRaw, false, /*isTranslation=*/true);
                    if (!oPart.empty()) {
                        out.completed.push_back(CaptionCommittedLine{ std::move(oPart), std::move(tPart) });
                        pendingO.clear();
                        curField = 'C';
                    } else {
                        curField = 'O';
                        pendingO = sanitizeCaptionTranscript(trimVal, /*streamingPartial=*/false);
                    }
                } else {
                    curField = 'O';
                    pendingO = sanitizeCaptionTranscript(trimVal, /*streamingPartial=*/false);
                }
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
                    const std::string rClean = sanitizeCaptionTranscript(trimVal, /*streamingPartial=*/false, /*isTranslation=*/true);
                    out.liveText = (out.liveOp == "replace" && !out.liveText.empty())
                        ? joinCaptionLinesInline(out.liveText, rClean) : rClean;
                    out.liveOp = "replace";
                }
            }
        } else if (sawAnyTag && curField != 0) {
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
    if (!sawAnyTag) return false;
    if (fallbackPrevOrig.empty()) out.mergePrev = false;

    if (sawSingleT && out.completed.empty()) {
        if (singleT.empty() && !out.mergePrev) {
            out.liveOp = "already_target_lang";
        } else if (!isFinal && !out.mergePrev) {
            out.liveOp = "replace"; out.liveText = singleT;
        } else {
            const std::string synth = (out.mergePrev && !fallbackPrevOrig.empty())
                ? joinCaptionPrevAndCurSource(fallbackPrevOrig, fallbackOrig)
                : sanitizeCaptionTranscript(fallbackOrig, /*streamingPartial=*/false);
            if (!synth.empty()) out.completed.push_back(CaptionCommittedLine{ synth, singleT });
            else { out.liveOp = "replace"; out.liveText = singleT; }
        }
    } else if (sawSingleT && !out.completed.empty() && !singleT.empty()) {
        const std::string leadCur = extractLeadingSliceBeforeNextLine(fallbackOrig, out.completed[0].orig);
        if (!leadCur.empty()) {
            const std::string synth0 = (out.mergePrev && !fallbackPrevOrig.empty())
                ? joinCaptionPrevAndCurSource(fallbackPrevOrig, leadCur) : leadCur;
            out.completed.insert(out.completed.begin(), CaptionCommittedLine{ synth0, singleT });
        }
    }
    if (applyCaptionMergePrevAutoPrepend(out.mergePrev, out.completed, fallbackOrig, fallbackPrevOrig,
                                         (out.liveOp == "replace") ? out.liveText : std::string{},
                                         &out.liveOp, &out.liveText)) {
        return true;
    }
    if (out.liveOp.empty() && !out.completed.empty()) out.liveOp = "keep";
    if (out.completed.empty() && out.liveOp.empty()) {
        if (!sawO || !pendingO.empty()) return false;
        out.liveOp = "keep";
    }
    return true;
}

std::string dumpLocalLinesHistoryAssistant(const std::vector<CaptionCommittedLine>& lines) {
    JsonValue arr = JsonValue::array();
    for (const auto& p : lines) {
        JsonValue ln = JsonValue::object();
        ln["o"] = p.orig;
        ln["t"] = p.trans;
        arr.asArrayMut().push_back(std::move(ln));
    }
    JsonValue obj = JsonValue::object();
    obj["same_lang"] = false;
    obj["merge_prev"] = false;
    obj["lines"] = std::move(arr);
    return obj.dump();
}

CaptionLiveTailOp parseLiveOpString(const std::string& opNorm) {
    if (opNorm == "append") return CaptionLiveTailOp::Append;
    if (opNorm == "replace") return CaptionLiveTailOp::Replace;
    if (opNorm == "keep") return CaptionLiveTailOp::Keep;
    if (opNorm == "already_target_lang") return CaptionLiveTailOp::AlreadyTargetLanguage;
    return CaptionLiveTailOp::None;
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

    if (s.front() != '{' && parseHeliumTaggedLines(s, out, fallbackOrig, fallbackPrevOrig, isFinal)) {
        return true;
    }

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
                std::string rawT = trimAscii(item.get("t").asString());
                t = (rawT == "S" || rawT == "s" || isSameLanguageCaptionSentinel(rawT))
                    ? std::string{}
                    : sanitizeCaptionTranscript(std::move(rawT), /*streamingPartial=*/false, /*isTranslation=*/true);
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
            ? joinCaptionPrevAndCurSource(fallbackPrevOrig, fallbackOrig)
            : sanitizeCaptionTranscript(fallbackOrig, /*streamingPartial=*/false);
        if (!synth.empty()) out.completed.push_back(CaptionCommittedLine{ synth, std::move(joined) });
    }

    if (applyCaptionMergePrevAutoPrepend(out.mergePrev, out.completed, fallbackOrig, fallbackPrevOrig,
                                         (opNorm == "replace") ? cleanLiveText : std::string{},
                                         &out.liveOp, &out.liveText)) {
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
    const std::string s = stripOptionalMarkdownFence(ai_detail::stripThinkBlocks(raw));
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
            std::string t = (rawT == "S" || rawT == "s" || isSameLanguageCaptionSentinel(rawT))
                ? std::string{}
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
    const size_t tQ = findTopLevelJsonKeyValueStart(stripped, obj1, "t");
    if (tQ == std::string::npos || tQ >= stripped.size() || stripped[tQ] != '"') return false;

    if (oQ != std::string::npos && oQ < tQ) {
        if (oQ >= stripped.size() || stripped[oQ] != '"') return false;
        std::string oVal;
        bool oClosed = false;
        if (!decodePartialJsonStringValue(stripped, oQ, oVal, oClosed) || !oClosed) return false;
        const size_t normOCps = countUtf8Codepoints(normalizeCaptionCompareKey(oVal));
        const size_t normFullCps = countUtf8Codepoints(normalizeCaptionCompareKey(fullInputOrig));
        if (normFullCps > 0 && normOCps + 3u < normFullCps) return false;
    }

    std::string tVal;
    bool tClosed = false;
    decodePartialJsonStringValue(stripped, tQ, tVal, tClosed);
    if (tClosed) {
        if (oQ != std::string::npos && oQ > tQ && oQ < stripped.size() && stripped[oQ] == '"') {
            std::string oVal;
            bool oClosed = false;
            if (decodePartialJsonStringValue(stripped, oQ, oVal, oClosed) && oClosed) {
                const size_t normOCps = countUtf8Codepoints(normalizeCaptionCompareKey(oVal));
                const size_t normFullCps = countUtf8Codepoints(normalizeCaptionCompareKey(fullInputOrig));
                if (normFullCps > 0 && normOCps + 3u < normFullCps) return false;
            }
        }
        const size_t afterPos = (oQ != std::string::npos && oQ > tQ) ? oQ : tQ;
        const size_t obj1End = stripped.find('}', afterPos);
        if (obj1End != std::string::npos && stripped.find('{', obj1End + 1) != std::string::npos) return false;
    }
    const std::string tTrim = trimAscii(tVal);
    if (tTrim == "S" || tTrim == "s" || isSameLanguageCaptionSentinel(tTrim) ||
        (!tClosed && !tTrim.empty() && tTrim.front() == '[' && tTrim.size() <= 16u)) {
        return false;
    }
    outPartialTrans = sanitizeCaptionTranscript(std::move(tVal), /*streamingPartial=*/!tClosed, /*isTranslation=*/true);
    return !outPartialTrans.empty();
}

CaptionStage2AdapterKind selectCaptionStage2Adapter(const CaptionTranslateTarget& target,
                                                    const std::string& activeModel,
                                                    bool isFinal,
                                                    uint64_t prevMergeSegId) {
    if (target.isDedicatedMt) return CaptionStage2AdapterKind::DedicatedMtPlain;
    const auto conn = ai_detail::detectCloudConnector(target.endpoint);
    if (conn == ai_detail::CloudConnectorKind::GeminiNative) {
        return ai_detail::isGeminiHeliumModel(activeModel)
            ? CaptionStage2AdapterKind::HeliumTaggedDelta
            : CaptionStage2AdapterKind::CloudJsonDelta;
    }
    if (conn == ai_detail::CloudConnectorKind::Bailian) {
        // Pure protocol-state Stage-2 routing:
        // - Unfinalized standalone live interim (`!isFinal && prevMergeSegId == 0`) -> fast plain `<draft>` streaming.
        // - Authoritative `FINAL` or cross-row `merge_prev` candidate -> structured `LocalStructuredLines`.
        return (!isFinal && prevMergeSegId == 0)
            ? CaptionStage2AdapterKind::GenericCloudPlain
            : CaptionStage2AdapterKind::LocalStructuredLines;
    }
    if (target.useLocalLinesSchema) {
        return CaptionStage2AdapterKind::LocalStructuredLines;
    }
    return CaptionStage2AdapterKind::GenericCloudPlain;
}

void buildCaptionStage2AdapterRequest(CaptionStage2AdapterKind adapter,
                                      const CaptionStage2RequestInput& in,
                                      bool includeDraft,
                                      bool permitSame,
                                      ai_detail::ChatCallRequest& ioReq,
                                      bool& outSentDraft) {
    ioReq.systemPrompt.clear();
    ioReq.userText.clear();
    ioReq.historyTurns.clear();
    ioReq.model = in.activeModel;
    outSentDraft = false;

    switch (adapter) {
        case CaptionStage2AdapterKind::HeliumTaggedDelta:
        case CaptionStage2AdapterKind::CloudJsonDelta: {
            const bool isHelium = (adapter == CaptionStage2AdapterKind::HeliumTaggedDelta);
            ioReq.schema = isHelium
                ? ai_detail::AiJsonSchemaKind::None
                : ai_detail::AiJsonSchemaKind::CaptionLiveDelta;
            ioReq.systemPrompt = isHelium
                ? buildGeminiHeliumDeltaSystemPrompt(in.destLang, in.sceneContextBlock)
                : buildGeminiLiveDeltaSystemPrompt(in.destLang, in.sceneContextBlock);
            if (!in.priorContextSentence.empty()) {
                ioReq.userText += "<ctx>\n" + neutralizeCaptionPromptTags(in.priorContextSentence) + "\n</ctx>\n";
            }
            if (!in.prevMergeOriginal.empty()) {
                ioReq.userText += "<prev>\n" + neutralizeCaptionPromptTags(in.prevMergeOriginal) + "\n</prev>\n";
            }
            if (includeDraft && !in.needFinalSplit && !in.prevOrigForDelta.empty() && !in.prevTransForDelta.empty()) {
                ioReq.userText += "Previous speech: " + neutralizeCaptionPromptTags(in.prevOrigForDelta) + "\n";
                ioReq.userText += "Already on screen: " + neutralizeCaptionPromptTags(in.prevTransForDelta) + "\n";
                outSentDraft = true;
            }
            ioReq.userText += "Current speech: " + neutralizeCaptionPromptTags(in.originalText);
            return;
        }

        case CaptionStage2AdapterKind::LocalStructuredLines: {
            ioReq.schema = ai_detail::AiJsonSchemaKind::CaptionLocalLines;
            ioReq.systemPrompt = buildLocalCaptionLinesSystemPrompt(in.destLang, in.sceneContextBlock);

            std::vector<CaptionCommittedLine> validHist;
            for (const auto& p : in.priorDialoguePairs) {
                if (p.orig.empty() || p.trans.empty()) continue;
                const auto oParts = splitCaptionSentences(p.orig);
                const auto tParts = splitCaptionSentences(p.trans);
                if (oParts.size() >= 2u && oParts.size() == tParts.size()) {
                    for (size_t k = 0; k < oParts.size(); ++k) {
                        if (!oParts[k].empty() && !tParts[k].empty()) {
                            validHist.push_back(CaptionCommittedLine{ oParts[k], tParts[k] });
                        }
                    }
                } else {
                    validHist.push_back(p);
                }
            }
            if (validHist.size() >= 2u) {
                const auto& p0 = validHist[validHist.size() - 2u];
                const auto& p1 = validHist[validHist.size() - 1u];
                const std::string combOrig = isUnspacedCjkUtf8(p1.orig)
                    ? (p0.orig + p1.orig) : (p0.orig + " " + p1.orig);
                ioReq.historyTurns.emplace_back(
                    "<speech>\n" + neutralizeCaptionPromptTags(combOrig) + "\n</speech>",
                    dumpLocalLinesHistoryAssistant({ p0, p1 }));
            } else if (validHist.size() == 1u) {
                ioReq.historyTurns.emplace_back(
                    "<speech>\n" + neutralizeCaptionPromptTags(validHist[0].orig) + "\n</speech>",
                    dumpLocalLinesHistoryAssistant({ validHist[0] }));
            }

            if (!in.prevMergeOriginal.empty()) {
                ioReq.userText += "<prev>\n" + neutralizeCaptionPromptTags(in.prevMergeOriginal) + "\n</prev>\n";
            }
            ioReq.userText += "<speech>\n" + neutralizeCaptionPromptTags(in.originalText) + "\n</speech>";
            return;
        }

        case CaptionStage2AdapterKind::DedicatedMtPlain: {
            ioReq.schema = ai_detail::AiJsonSchemaKind::None;
            const bool barePromptOnly = (toLowerAscii(in.activeModel).find("translategemma") != std::string::npos);
            if (!barePromptOnly) {
                if (!in.sceneContextBlock.empty()) ioReq.userText += in.sceneContextBlock + "\n";
                if (!in.priorDialoguePairs.empty()) {
                    for (const auto& p : in.priorDialoguePairs) {
                        if (!p.orig.empty() && !p.trans.empty()) ioReq.historyTurns.emplace_back(p.orig, p.trans);
                    }
                } else if (!in.priorContextSentence.empty()) {
                    ioReq.userText += "<ctx>\n" + neutralizeCaptionPromptTags(in.priorContextSentence) + "\n</ctx>\n";
                }
            }
            std::string notes;
            if (!ioReq.userText.empty()) notes += "use <scene>/<ctx> for terminology and pronouns only; never repeat them";
            if (permitSame) {
                if (!notes.empty()) notes += "; ";
                notes += "if already completely in " + in.destLang + ", output [SAME]; keep any " + in.destLang + " words as-is";
            }
            if (!barePromptOnly) {
                if (!notes.empty()) notes += "; ";
                notes += "omit a trailing period if the sentence is unfinished";
            }
            ioReq.userText += "Translate ONLY the following spoken subtitle into natural " + in.destLang +
                              (notes.empty() ? "" : (" (" + notes + ")")) + ":\n" + in.originalText;
            return;
        }

        case CaptionStage2AdapterKind::GenericCloudPlain:
        default: {
            ioReq.schema = ai_detail::AiJsonSchemaKind::None;
            ioReq.systemPrompt = buildFastCaptionTranslateSystemPrompt(in.destLang, permitSame, in.sceneContextBlock);
            if (!in.priorDialoguePairs.empty()) {
                for (const auto& p : in.priorDialoguePairs) {
                    if (!p.orig.empty() && !p.trans.empty()) ioReq.historyTurns.emplace_back(p.orig, p.trans);
                }
            } else if (!in.priorContextSentence.empty()) {
                ioReq.userText += "<ctx>\n" + neutralizeCaptionPromptTags(in.priorContextSentence) + "\n</ctx>\n";
            }
            if (includeDraft && !in.existingTranslationDraft.empty()) {
                ioReq.userText += "<draft>" + neutralizeCaptionPromptTags(in.existingTranslationDraft) + "</draft>\n";
                outSentDraft = true;
            }
            ioReq.userText += "<text>" + neutralizeCaptionPromptTags(in.originalText) + "</text>";
            return;
        }
    }
}

bool tryExtractCaptionStage2StreamingPartial(CaptionStage2AdapterKind adapter,
                                             const std::string& rawAcc,
                                             const CaptionStage2RequestInput& in,
                                             bool sentDraft,
                                             std::string& outPartialText) {
    outPartialText.clear();
    switch (adapter) {
        case CaptionStage2AdapterKind::HeliumTaggedDelta:
        case CaptionStage2AdapterKind::CloudJsonDelta: {
            std::string pOp, pTxt;
            if (!tryExtractCaptionLiveDeltaPartial(rawAcc, pOp, pTxt)) return false;
            if (pOp == "append" && sentDraft && !in.prevTransForDelta.empty() &&
                !isUntranslatedCaptionEcho(in.originalText, pTxt, in.destLang)) {
                outPartialText = in.prevTransForDelta + pTxt;
                return !outPartialText.empty();
            }
            if (pOp == "replace" && !isStreamingVerbatimPrefix(in.originalText, pTxt) &&
                !isUntranslatedCaptionEcho(in.originalText, pTxt, in.destLang)) {
                outPartialText = std::move(pTxt);
                return !outPartialText.empty();
            }
            return false;
        }

        case CaptionStage2AdapterKind::LocalStructuredLines: {
            if (rawAcc.find('{') == std::string::npos) return false;
            std::string pTxt;
            if (tryExtractCaptionLocalLinesPartial(rawAcc, in.originalText, pTxt) &&
                !isStreamingVerbatimPrefix(in.originalText, pTxt) &&
                !isUntranslatedCaptionEcho(in.originalText, pTxt, in.destLang)) {
                outPartialText = std::move(pTxt);
                return !outPartialText.empty();
            }
            return false;
        }

        case CaptionStage2AdapterKind::DedicatedMtPlain:
        case CaptionStage2AdapterKind::GenericCloudPlain:
        default: {
            if (mightStillBeSameSentinelPrefix(rawAcc)) return false;
            std::string clean = cleanTranslatedCaptionOutput(rawAcc, /*streamingPartial=*/true);
            if (!clean.empty() && !isUntranslatedCaptionEcho(in.originalText, clean, in.destLang)) {
                outPartialText = std::move(clean);
                return true;
            }
            return false;
        }
    }
}

void parseCaptionStage2WireOutput(CaptionStage2AdapterKind adapter,
                                  const std::string& rawResult,
                                  const CaptionStage2RequestInput& in,
                                  bool isFinalJob,
                                  CaptionStage2WireParsed& outParsed) {
    outParsed = CaptionStage2WireParsed{};
    switch (adapter) {
        case CaptionStage2AdapterKind::HeliumTaggedDelta:
        case CaptionStage2AdapterKind::CloudJsonDelta: {
            CaptionLiveDeltaParsed delta;
            if (parseCaptionLiveDeltaJson(rawResult, delta, in.originalText, in.prevMergeOriginal, isFinalJob)) {
                outParsed.parsedStructured = true;
                outParsed.hasExplicitLiveTail = true;
                outParsed.mergePrev = delta.mergePrev;
                outParsed.lines = std::move(delta.completed);
                outParsed.liveOp = parseLiveOpString(delta.liveOp);
                outParsed.liveText = std::move(delta.liveText);
                outParsed.explicitSameLanguage =
                    outParsed.lines.empty() && !outParsed.mergePrev &&
                    (outParsed.liveOp == CaptionLiveTailOp::AlreadyTargetLanguage);
                return;
            }
            if (isSameLanguageCaptionSentinel(rawResult)) {
                outParsed.explicitSameLanguage = true;
            } else if (!looksLikeUnparsedJsonOrProtocolLeak(rawResult)) {
                outParsed.plainFallbackText = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
            }
            return;
        }

        case CaptionStage2AdapterKind::LocalStructuredLines: {
            CaptionLocalLinesParsed loc;
            if (parseCaptionLocalLinesJson(rawResult, loc)) {
                outParsed.parsedStructured = true;
                outParsed.hasExplicitLiveTail = false;
                outParsed.explicitSameLanguage = loc.sameLang;
                outParsed.mergePrev = loc.mergePrev;
                outParsed.lines = std::move(loc.lines);
                return;
            }
            CaptionLiveDeltaParsed deltaFb;
            if (parseCaptionLiveDeltaJson(rawResult, deltaFb, in.originalText, in.prevMergeOriginal, isFinalJob)) {
                outParsed.parsedStructured = true;
                outParsed.hasExplicitLiveTail = true;
                outParsed.mergePrev = deltaFb.mergePrev;
                outParsed.lines = std::move(deltaFb.completed);
                outParsed.liveOp = parseLiveOpString(deltaFb.liveOp);
                outParsed.liveText = std::move(deltaFb.liveText);
                outParsed.explicitSameLanguage =
                    outParsed.lines.empty() && !outParsed.mergePrev &&
                    (outParsed.liveOp == CaptionLiveTailOp::AlreadyTargetLanguage);
                return;
            }
            if (isSameLanguageCaptionSentinel(rawResult)) {
                outParsed.explicitSameLanguage = true;
            } else if (!looksLikeUnparsedJsonOrProtocolLeak(rawResult)) {
                outParsed.plainFallbackText = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
            }
            return;
        }

        case CaptionStage2AdapterKind::DedicatedMtPlain:
        case CaptionStage2AdapterKind::GenericCloudPlain:
        default: {
            if (isSameLanguageCaptionSentinel(rawResult)) {
                outParsed.explicitSameLanguage = true;
            } else if (!looksLikeUnparsedJsonOrProtocolLeak(rawResult)) {
                outParsed.plainFallbackText = cleanTranslatedCaptionOutput(rawResult, /*streamingPartial=*/false);
            }
            return;
        }
    }
}

} // namespace hoverdict
