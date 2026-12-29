#include "ui/dict_view_model.h"

#include "common/utf8.h"
#include "dict/phonetic_utils.h"

#include <algorithm>

namespace hoverdict {
namespace ui {

namespace {

bool isAppendixHeadingName(const std::string& h) {
    return h == "PHRASES" || h == "PHRASAL VERBS" || h == "DERIVATIVES" ||
           h == "ORIGIN" || h == "USAGE" || h == "WORD LINKS" || h == "NOTES";
}

std::string localizeDictSourceLabel(const std::string& rawSource, UiLang uiLang) {
    if (rawSource == "macOS Dictionary") {
        return std::string(trUtf8(uiLang, StrId::SetMacSystemDictLabel));
    }
    return rawSource;
}

DictLineKind classifyFullLine(const std::string& line) {
    if (line.rfind("\xE2\x96\xB8 ", 0) == 0) return DictLineKind::Example;  // ▸
    if (line.rfind("\xE2\x80\xA2 ", 0) == 0) return DictLineKind::SubSense; // •
    return DictLineKind::Definition;
}

bool isCjkOrFullwidthLeadCp(uint32_t cp) {
    return isCjkIdeographCp(cp) || isKanaCp(cp) || isHangulCp(cp) ||
           cp == 0xFF08 || cp == 0x300C || cp == 0x300A || cp == 0x3010; // （「《【
}

bool isRedundantGrammarQualifier(const std::string& rawTag, const std::string& activePos) {
    std::string tag = toLowerAscii(trimAscii(rawTag));
    std::string pos = toLowerAscii(trimAscii(activePos));
    if (tag.empty()) return true;
    if (tag == pos) return true;
    if (!pos.empty() && tag + "." == pos) return true;
    if ((pos == "v." || pos == "verb") &&
        (tag == "vt., vi." || tag == "vi., vt." || tag == "vt. & vi." ||
         tag == "vt./vi." || tag == "vi./vt." || tag == "vt, vi" ||
         tag == "with or without object")) {
        return true;
    }
    if ((pos == "n." || pos == "noun") &&
        (tag == "c, u" || tag == "u, c" || tag == "c/u" || tag == "u/c" ||
         tag == "countable and uncountable" || tag == "uncountable and countable")) {
        return true;
    }
    return false;
}

std::string replaceAllSubstr(std::string s, const std::string& needle, const std::string& repl) {
    size_t pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos) {
        s.replace(pos, needle.size(), repl);
        pos += repl.size();
    }
    return s;
}

// Normalizes raw dictionary lines from any backend (semantic MDX, generic HTML/XDXF, StarDict, hdict,
// macOS Oxford/System Dictionary) into structured editorial fields (senseNum, text, secondaryText, metaTag).
DictViewLine parseStructuredDictLine(DictLineKind kind,
                                     std::string inlinePos,
                                     const std::string& activePos,
                                     const std::string& rawLine) {
    DictViewLine out;
    out.kind = kind;
    out.pos = std::move(inlinePos);
    std::string s = trimAscii(rawLine);
    if (s.empty()) return out;

    if (kind == DictLineKind::AppendixHeading || kind == DictLineKind::MetaNote) {
        out.text = std::move(s);
        return out;
    }

    if (kind == DictLineKind::Example) {
        if (s.rfind("\xE2\x96\xB8 ", 0) == 0) s = trimAscii(s.substr(4));
        else if (s.rfind("\xE2\x96\xB8", 0) == 0) s = trimAscii(s.substr(3));

        // 1) Explicit double-space bilingual example separator ("record an album  录制专辑")
        size_t dbl = s.find("  ");
        if (dbl != std::string::npos) {
            std::string left = trimAscii(s.substr(0, dbl));
            std::string right = trimAscii(s.substr(dbl + 2));
            if (!left.empty() && !right.empty()) {
                const auto ls = countScriptsUtf8(left);
                const auto rs = countScriptsUtf8(right);
                if ((ls.cjkAll() == 0 && rs.cjkAll() > 0) || (ls.cjkAll() > 0 && rs.cjkAll() == 0)) {
                    out.text = std::move(left);
                    out.secondaryText = std::move(right);
                    return out;
                }
            }
        }
        // 2) Single-space Latin -> CJK example transition ("keep a record 作记录" in Oxford EN-ZH)
        int latinSeen = 0;
        bool cjkSeen = false;
        size_t idx = 0;
        while (idx < s.size()) {
            size_t cur = idx;
            uint32_t cp = decodeUtf8Codepoint(s, idx);
            if (isCjkOrFullwidthLeadCp(cp)) { cjkSeen = true; break; }
            if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) ++latinSeen;
            if (cp == ' ' && !cjkSeen && latinSeen >= 2) {
                size_t look = idx;
                while (look < s.size() && s[look] == ' ') ++look;
                if (look < s.size()) {
                    size_t probe = look;
                    uint32_t nextCp = decodeUtf8Codepoint(s, probe);
                    if (isCjkOrFullwidthLeadCp(nextCp)) {
                        out.text = trimAscii(s.substr(0, cur));
                        out.secondaryText = trimAscii(s.substr(look));
                        return out;
                    }
                }
            }
        }
        out.text = std::move(s);
        return out;
    }

    if (kind == DictLineKind::SubSense) {
        if (s.rfind("\xE2\x80\xA2 ", 0) == 0) s = trimAscii(s.substr(4));
        else if (s.rfind("\xE2\x80\xA2", 0) == 0) s = trimAscii(s.substr(3));
        s = replaceAllSubstr(std::move(s), "  \xC2\xB7  ", ",  ");

        size_t dash = s.find(" \xE2\x80\x94 "); // " — "
        if (dash != std::string::npos) {
            std::string head = trimAscii(s.substr(0, dash));
            std::string gloss = trimAscii(s.substr(dash + 5));
            // Strip noisy raw pattern formula like "keep a record [v + n]"
            if (!head.empty() && head.back() == ']') {
                size_t lb = head.rfind(" [");
                if (lb != std::string::npos && head.find('+', lb) != std::string::npos) {
                    head = trimAscii(head.substr(0, lb));
                }
            }
            if (!head.empty() && !gloss.empty()) {
                out.text = std::move(head);
                out.secondaryText = std::move(gloss);
                return out;
            }
        }

        size_t colon = s.find(": ");
        if (colon != std::string::npos && colon > 0 && colon <= 16 &&
            s.find(' ', 0) > colon) {
            std::string lbl = trimAscii(s.substr(0, colon));
            std::string rest = trimAscii(s.substr(colon + 2));
            if (!lbl.empty() && !rest.empty()) {
                out.metaTag = std::move(lbl);
                out.text = std::move(rest);
                return out;
            }
        }

        out.text = std::move(s);
        return out;
    }

    // DictLineKind::Definition:
    // 1) Extract leading circled numeral ①..⑳ or tabular number "1. " / "2. "
    if (s.size() >= 3 &&
        static_cast<unsigned char>(s[0]) == 0xE2 &&
        static_cast<unsigned char>(s[1]) == 0x91 &&
        static_cast<unsigned char>(s[2]) >= 0xA0 &&
        static_cast<unsigned char>(s[2]) <= 0xB3) {
        int num = static_cast<int>(static_cast<unsigned char>(s[2]) - 0xA0) + 1;
        std::string rest = trimAscii(s.substr(3));
        if (!rest.empty()) {
            out.senseNum = std::to_string(num);
            s = std::move(rest);
        }
    } else {
        size_t dEnd = 0;
        while (dEnd < s.size() && dEnd < 2 && s[dEnd] >= '0' && s[dEnd] <= '9') ++dEnd;
        if (dEnd > 0 && dEnd + 1 < s.size() && (s[dEnd] == '.' || s[dEnd] == ')') && s[dEnd + 1] == ' ') {
            std::string rest = trimAscii(s.substr(dEnd + 2));
            if (!rest.empty()) {
                out.senseNum = s.substr(0, dEnd);
                s = std::move(rest);
            }
        }
    }

    // 1b) Extract inline single-character Chinese POS marker ("名 ", "动 ", "形 ", ...) in Chinese dictionaries
    if (s.size() > 4 && s[3] == ' ') {
        static constexpr std::pair<const char*, const char*> kCjkPos[] = {
            { "\xE5\x90\x8D", "n." },    // 名
            { "\xE5\x8B\x95", "v." },    // 動
            { "\xE5\x8A\xA8", "v." },    // 动
            { "\xE5\xBD\xA2", "adj." },  // 形
            { "\xE5\x89\xAF", "adv." },  // 副
            { "\xE9\x87\x8F", "mw." },   // 量
            { "\xE4\xBB\xA3", "pron." }, // 代
            { "\xE4\xBB\x8B", "prep." }, // 介
            { "\xE8\xBF\x9E", "conj." }, // 连
            { "\xE9\x80\xA3", "conj." }, // 連
            { "\xE5\x8A\xA9", "aux." },  // 助
            { "\xE5\x8F\xB9", "int." },  // 叹
            { "\xE6\x95\xB0", "num." },  // 数
        };
        for (const auto& kv : kCjkPos) {
            if (s.compare(0, 3, kv.first, 3) == 0) {
                std::string rest = trimAscii(s.substr(4));
                if (!rest.empty()) {
                    if (out.pos.empty()) out.pos = kv.second;
                    s = std::move(rest);
                }
                break;
            }
        }
    }

    // 2) Split bilingual primary gloss vs secondary defining gloss ("zhDef  ·  enDef")
    std::string headBody = s;
    size_t midDot = s.find("  \xC2\xB7  ");
    if (midDot != std::string::npos) {
        std::string left = trimAscii(s.substr(0, midDot));
        std::string right = trimAscii(s.substr(midDot + 6));
        if (!left.empty() && !right.empty()) {
            headBody = std::move(left);
            out.secondaryText = std::move(right);
        }
    }

    // 3) Extract leading heteronym "/ipa/" and square-bracketed grammar/register tags ("[C]", "[vt.]", "[正式]")
    std::vector<std::string> metaParts;
    while (!headBody.empty()) {
        if (headBody[0] == '/') {
            size_t closeSlash = headBody.find("/ ", 1);
            if (closeSlash != std::string::npos && closeSlash <= 42) {
                std::string ipaTok = trimAscii(headBody.substr(0, closeSlash + 1));
                std::string rem = trimAscii(headBody.substr(closeSlash + 2));
                if (!rem.empty() && ipaTok.find(' ') == std::string::npos) {
                    metaParts.push_back(std::move(ipaTok));
                    headBody = std::move(rem);
                    continue;
                }
            }
        }
        if (headBody[0] == '[') {
            size_t closeBr = headBody.find(']', 1);
            if (closeBr != std::string::npos && closeBr <= 36) {
                std::string inner = trimAscii(headBody.substr(1, closeBr - 1));
                std::string rem = trimAscii(headBody.substr(closeBr + 1));
                if (!rem.empty()) {
                    if (!isRedundantGrammarQualifier(inner, activePos)) {
                        metaParts.push_back(std::move(inner));
                    }
                    headBody = std::move(rem);
                    continue;
                }
            }
        }
        break;
    }

    for (size_t mi = 0; mi < metaParts.size(); ++mi) {
        if (mi > 0) out.metaTag += " \xC2\xB7 ";
        out.metaTag += metaParts[mi];
    }
    out.text = std::move(headBody);
    return out;
}

// UTF-8 safe clean preview truncation with ellipsis for collapsed long paragraphs.
std::string truncatePreviewUtf8(const std::string& s, size_t maxBytes, bool& outTruncated) {
    outTruncated = false;
    if (s.size() <= maxBytes) return s;
    outTruncated = true;
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;

    size_t best = std::string::npos;
    for (const char* sep : { "；", "。", "; ", ". ", ", ", " " }) {
        size_t pos = s.rfind(sep, cut);
        if (pos != std::string::npos && pos >= maxBytes / 2) {
            best = pos;
            break;
        }
    }
    if (best != std::string::npos) cut = best;
    std::string out = trimAscii(s.substr(0, cut));
    while (!out.empty() && (out.back() == ',' || out.back() == ';' || out.back() == ':' || out.back() == '-')) {
        out.pop_back();
        out = trimAscii(out);
    }
    return out + "\xE2\x80\xA6"; // …
}

// Builds both the initial collapsed preview lines (1-2 lines) and the full collapsed sense-reel
// of primary Definition lines (before appendices) so the collapsed viewport can smoothly scroll
// to any context-matched sense with strictly zero layout jump.
void buildCollapsedAndReelLines(const std::vector<DictViewLine>& full,
                                bool isSecondaryInMultiPopup,
                                std::vector<DictViewLine>& outCollapsed,
                                std::vector<DictViewLine>& outReel,
                                std::vector<size_t>& outReelFullIndices,
                                bool& outTruncated) {
    outCollapsed.clear();
    outReel.clear();
    outReelFullIndices.clear();
    outTruncated = false;

    const size_t maxPrimaryLines = isSecondaryInMultiPopup ? 1 : 2;
    const size_t approxWrapThresholdBytes = isSecondaryInMultiPopup ? 72 : 96;
    constexpr size_t kMaxSingleLinePreviewBytes = 320;

    std::string activePos;
    for (size_t fi = 0; fi < full.size(); ++fi) {
        const auto& ln = full[fi];
        if (ln.kind == DictLineKind::AppendixHeading) break;
        if (!ln.pos.empty()) activePos = ln.pos;
        if (ln.kind == DictLineKind::Example || ln.kind == DictLineKind::SubSense ||
            ln.kind == DictLineKind::MetaNote) {
            continue;
        }

        bool capTrunc1 = false;
        bool capTrunc2 = false;
        std::string previewPrimary = truncatePreviewUtf8(ln.text, kMaxSingleLinePreviewBytes, capTrunc1);
        std::string previewSecondary = truncatePreviewUtf8(ln.secondaryText, kMaxSingleLinePreviewBytes, capTrunc2);
        const bool likelyTrimmedOn1Line = capTrunc1 || capTrunc2 || !ln.metaTag.empty() ||
            ((ln.text.size() + ln.secondaryText.size()) > approxWrapThresholdBytes);

        if (outCollapsed.size() < maxPrimaryLines) {
            if (likelyTrimmedOn1Line) outTruncated = true;
            DictViewLine c = ln;
            c.text = previewPrimary;
            c.secondaryText = previewSecondary;
            c.metaTag.clear(); // Keep collapsed quick-peek 100% pure meaning without grammar sub-codes
            outCollapsed.push_back(c);
            outReel.push_back(std::move(c));
        } else {
            // Rows beyond the initial collapsed window carry their enclosing section's POS badge
            // so scrolling the viewport down to a later sense always displays its POS pill cleanly.
            DictViewLine r = ln;
            if (r.pos.empty() && !activePos.empty()) r.pos = activePos;
            r.text = std::move(previewPrimary);
            r.secondaryText = std::move(previewSecondary);
            r.metaTag.clear();
            outReel.push_back(std::move(r));
        }
        outReelFullIndices.push_back(fi);
    }

    if (outCollapsed.empty() && !full.empty()) {
        DictViewLine copy = full[0];
        bool capTrunc1 = false, capTrunc2 = false;
        copy.text = truncatePreviewUtf8(copy.text, kMaxSingleLinePreviewBytes, capTrunc1);
        copy.secondaryText = truncatePreviewUtf8(copy.secondaryText, kMaxSingleLinePreviewBytes, capTrunc2);
        copy.metaTag.clear();
        if (capTrunc1 || capTrunc2 || !full[0].metaTag.empty() ||
            (full[0].text.size() + full[0].secondaryText.size()) > approxWrapThresholdBytes) {
            outTruncated = true;
        }
        outCollapsed.push_back(copy);
        outReel.push_back(std::move(copy));
        outReelFullIndices.push_back(0);
    }
}

} // namespace

std::vector<DictSourceBlock> normalizeDictSourceBlocks(const DictEntry& entry) {
    std::vector<DictSourceBlock> normalized;
    const std::string topHw = !entry.headword.empty() ? entry.headword : entry.queriedWord;
    if (!entry.dictBlocks.empty()) {
        normalized = entry.dictBlocks;
    } else if (!entry.senses.empty() || !entry.enSenses.empty() || !entry.rawFallback.empty()) {
        DictSourceBlock single;
        single.source = entry.source;
        single.headword = topHw;
        single.phonetic = entry.phonetic;
        single.tags = entry.tags;
        single.senses = entry.senses;
        single.enSenses = entry.enSenses;
        single.rawFallback = entry.rawFallback;
        normalized.push_back(std::move(single));
    }
    return normalized;
}

std::vector<DictViewLine> buildFullLinesForDictBlock(const DictSourceBlock& blk,
                                                     const std::string& altHeadword) {
    std::vector<DictViewLine> full;
    if (!blk.fullSections.empty()) {
        for (const auto& sec : blk.fullSections) {
            if (sec.lines.empty()) continue;
            const bool isAppendix = sec.isAppendix || isAppendixHeadingName(sec.heading);
            if (isAppendix) {
                if (!sec.heading.empty()) {
                    DictViewLine hdr;
                    hdr.kind = DictLineKind::AppendixHeading;
                    hdr.text = sec.heading;
                    full.push_back(std::move(hdr));
                }
                for (const auto& line : sec.lines) {
                    DictLineKind k = classifyFullLine(line);
                    if (k == DictLineKind::Definition) k = DictLineKind::SubSense;
                    full.push_back(parseStructuredDictLine(k, "", "", line));
                }
            } else {
                const bool isNoteOnly = sec.heading.empty() && sec.lines.size() == 1 &&
                                        !sec.lines[0].empty() && sec.lines[0].front() == '(' && sec.lines[0].back() == ')';
                for (size_t li = 0; li < sec.lines.size(); ++li) {
                    DictLineKind k = isNoteOnly ? DictLineKind::MetaNote : classifyFullLine(sec.lines[li]);
                    std::string inlinePos = (li == 0 && !sec.heading.empty()) ? sec.heading : std::string{};
                    full.push_back(parseStructuredDictLine(k, std::move(inlinePos), sec.heading, sec.lines[li]));
                }
            }
        }
    } else {
        // Offline dictionary content is rendered complete as authored by the chosen dictionary
        // (independent of AI targetLanguage): always display primary `senses`, falling back to `enSenses`
        // only when `senses` is empty.
        const auto& senses = !blk.senses.empty() ? blk.senses : blk.enSenses;
        for (const auto& s : senses) {
            std::string txt = !s.zh.empty() ? s.zh : s.en;
            if (txt.empty()) continue;
            full.push_back(parseStructuredDictLine(DictLineKind::Definition, s.pos, s.pos, txt));
        }
        if (full.empty() && !blk.rawFallback.empty()) {
            full.push_back(parseStructuredDictLine(DictLineKind::Definition, "", "", blk.rawFallback));
        }
    }

    if (!altHeadword.empty() && !full.empty() && full[0].kind == DictLineKind::Definition) {
        std::string lowAlt = toLowerUtf8(altHeadword, false);
        std::string lowFirst = toLowerUtf8(full[0].text, false);
        if (lowFirst.rfind(lowAlt, 0) != 0 && full[0].pos.empty()) {
            full[0].text = altHeadword + " \xE2\x80\x94 " + full[0].text;
        }
    }
    return full;
}

DictCardModel buildDictCardModel(const DictEntry& entry,
                                 const std::string& /*targetLang*/,
                                 UiLang uiLang,
                                 const std::vector<bool>& expandedBlocks,
                                 DictCollapsePolicy policy) {
    DictCardModel model;
    model.headword = !entry.headword.empty() ? entry.headword : entry.queriedWord;
    model.phonetic = formatPhoneticForDisplay(model.headword, entry.phonetic);
    model.tags = entry.tags;
    model.lemma = entry.lemma;

    const std::string topHwLow = toLowerUtf8(model.headword, false);
    const std::string topLemmaLow = toLowerUtf8(model.lemma, false);
    std::vector<DictSourceBlock> normalized = normalizeDictSourceBlocks(entry);

    const std::string moreLbl = trUtf8(uiLang, StrId::PopupDictMore);
    const std::string lessLbl = trUtf8(uiLang, StrId::PopupDictLess);

    model.fullExpanded = (policy == DictCollapsePolicy::FullExpand);

    for (size_t i = 0; i < normalized.size(); ++i) {
        const auto& srcBlk = normalized[i];
        DictViewBlock vb;
        vb.blockIndex = i;
        vb.sourceLabel = localizeDictSourceLabel(srcBlk.source, uiLang);

        if (!srcBlk.headword.empty()) {
            const std::string blkHwLow = toLowerUtf8(srcBlk.headword, false);
            if (blkHwLow != topHwLow && (topLemmaLow.empty() || blkHwLow != topLemmaLow)) {
                vb.altHeadword = srcBlk.headword;
            }
        }
        std::string blkPh = formatPhoneticForDisplay(
            srcBlk.headword.empty() ? model.headword : srcBlk.headword, srcBlk.phonetic);
        if (!blkPh.empty() && blkPh != model.phonetic) {
            vb.altPhonetic = std::move(blkPh);
        }

        auto fullLines = buildFullLinesForDictBlock(srcBlk, vb.altHeadword);
        if (fullLines.empty()) continue;

        if (policy == DictCollapsePolicy::FullExpand) {
            vb.canExpand = false;
            vb.hiddenLineCount = 0;
            vb.expanded = true;
            vb.toggleLabel.clear();
            vb.lines = std::move(fullLines);
        } else {
            bool truncated = false;
            const bool isSecondaryMulti = (normalized.size() > 1) && (i > 0);
            std::vector<DictViewLine> collapsedLines;
            std::vector<DictViewLine> reelLines;
            std::vector<size_t> reelIndices;
            buildCollapsedAndReelLines(fullLines, isSecondaryMulti,
                                       collapsedLines, reelLines, reelIndices, truncated);

            vb.canExpand = truncated || (fullLines.size() > collapsedLines.size());
            vb.hiddenLineCount = (fullLines.size() > collapsedLines.size())
                ? (fullLines.size() - collapsedLines.size()) : 0;
            vb.expanded = vb.canExpand && (i < expandedBlocks.size()) && expandedBlocks[i];
            vb.toggleLabel = vb.expanded ? lessLbl : moreLbl;
            if (vb.expanded || !vb.canExpand) {
                vb.lines = std::move(fullLines);
            } else {
                vb.lines = std::move(collapsedLines);
                vb.reelLines = std::move(reelLines);
                vb.reelFullLineIndices = std::move(reelIndices);
            }
        }
        for (const auto& ln : vb.lines) {
            if (!ln.senseNum.empty()) { vb.hasSenseNumbers = true; break; }
        }
        if (!vb.hasSenseNumbers) {
            for (const auto& ln : vb.reelLines) {
                if (!ln.senseNum.empty()) { vb.hasSenseNumbers = true; break; }
            }
        }

        model.blocks.push_back(std::move(vb));
    }

    model.hasMultipleDicts = (model.blocks.size() > 1);
    return model;
}

std::string formatDictBlockMeta(const DictViewBlock& block) {
    std::string out = block.sourceLabel;
    if (!block.altPhonetic.empty()) {
        if (!out.empty()) out += " \xC2\xB7 ";
        out += block.altPhonetic;
    }
    return out;
}

} // namespace ui
} // namespace hoverdict
