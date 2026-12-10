#include "ui/dict_view_model.h"

#include "common/utf8.h"
#include "dict/phonetic_utils.h"

#include <algorithm>

namespace hoverdict {
namespace ui {

namespace {

bool isAppendixHeadingName(const std::string& h) {
    return h == "PHRASES" || h == "PHRASAL VERBS" || h == "DERIVATIVES" ||
           h == "ORIGIN" || h == "USAGE" || h == "WORD LINKS";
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

// UTF-8 safe clean preview truncation with ellipsis for collapsed long paragraphs.
std::string truncatePreviewUtf8(const std::string& s, size_t maxBytes, bool& outTruncated) {
    outTruncated = false;
    if (s.size() <= maxBytes) return s;
    outTruncated = true;
    size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;

    // Prefer breaking cleanly at a clause/sentence separator or space near the end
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

// Flattens a DictSourceBlock into its complete untruncated line list (inline POS, never taking its own line!).
std::vector<DictViewLine> buildFullLinesForBlock(const DictSourceBlock& blk,
                                                 bool preferZh,
                                                 const std::string& altHeadword) {
    std::vector<DictViewLine> full;
    if (!blk.fullSections.empty()) {
        for (const auto& sec : blk.fullSections) {
            if (sec.lines.empty()) continue;
            const bool isAppendix = isAppendixHeadingName(sec.heading);
            if (isAppendix) {
                full.push_back({ DictLineKind::AppendixHeading, "", sec.heading });
                for (const auto& line : sec.lines) {
                    DictLineKind k = classifyFullLine(line);
                    if (k == DictLineKind::Definition) k = DictLineKind::SubSense;
                    full.push_back({ k, "", line });
                }
            } else {
                const bool isNoteOnly = sec.heading.empty() && sec.lines.size() == 1 &&
                                        !sec.lines[0].empty() && sec.lines[0].front() == '(' && sec.lines[0].back() == ')';
                for (size_t li = 0; li < sec.lines.size(); ++li) {
                    DictLineKind k = isNoteOnly ? DictLineKind::MetaNote : classifyFullLine(sec.lines[li]);
                    // Attach POS inline on the FIRST line of its section so POS never burns an extra row!
                    std::string inlinePos = (li == 0 && !sec.heading.empty()) ? sec.heading : std::string{};
                    full.push_back({ k, std::move(inlinePos), sec.lines[li] });
                }
            }
        }
    } else {
        const auto& senses = (!preferZh && !blk.enSenses.empty()) ? blk.enSenses : blk.senses;
        for (const auto& s : senses) {
            std::string txt = preferZh ? (!s.zh.empty() ? s.zh : s.en) : (!s.en.empty() ? s.en : s.zh);
            if (txt.empty()) continue;
            full.push_back({ DictLineKind::Definition, s.pos, std::move(txt) });
        }
        if (full.empty() && !blk.rawFallback.empty()) {
            full.push_back({ DictLineKind::Definition, "", blk.rawFallback });
        }
    }

    // If this block has a distinct headword (e.g. "Apple Inc." in Apple Dictionary) and the first line
    // doesn't already begin with it, fold it cleanly inline so it doesn't waste an extra header row.
    if (!altHeadword.empty() && !full.empty() && full[0].kind == DictLineKind::Definition) {
        std::string lowAlt = toLowerUtf8(altHeadword, false);
        std::string lowFirst = toLowerUtf8(full[0].text, false);
        if (lowFirst.rfind(lowAlt, 0) != 0 && full[0].pos.empty()) {
            full[0].text = altHeadword + " \xE2\x80\x94 " + full[0].text; // em-dash inline
        }
    }
    return full;
}

// Builds the compact collapsed preview lines for a block, returning whether anything was hidden/truncated.
std::vector<DictViewLine> buildCollapsedLines(const std::vector<DictViewLine>& full,
                                              DictCollapsePolicy policy,
                                              bool isSecondaryInMultiPopup,
                                              bool& outTruncated) {
    outTruncated = false;
    const size_t maxPrimaryLines = (policy == DictCollapsePolicy::CompactPopup)
        ? (isSecondaryInMultiPopup ? 1 : 2)
        : 5;
    const size_t maxLineBytes = (policy == DictCollapsePolicy::CompactPopup)
        ? (isSecondaryInMultiPopup ? 116 : 148)
        : 260;

    std::vector<DictViewLine> compact;
    bool hitAppendix = false;
    for (const auto& ln : full) {
        if (ln.kind == DictLineKind::AppendixHeading) {
            hitAppendix = true;
            break;
        }
        // In compact popup mode, skip examples (▸), sub-senses (•), and parenthetical variant notes
        // when collapsed so every dictionary shows a crisp, scannable definition summary first.
        if (policy == DictCollapsePolicy::CompactPopup) {
            if (ln.kind == DictLineKind::Example || ln.kind == DictLineKind::SubSense ||
                ln.kind == DictLineKind::MetaNote) {
                continue;
            }
        } else {
            // In spacious main mode, allow concise lines up to the limit, still deferring appendix blocks
            if (ln.kind == DictLineKind::MetaNote && !compact.empty()) continue;
        }

        if (compact.size() >= maxPrimaryLines) break;

        DictViewLine copy = ln;
        bool lineTrunc = false;
        copy.text = truncatePreviewUtf8(copy.text, maxLineBytes, lineTrunc);
        if (lineTrunc) outTruncated = true;
        compact.push_back(std::move(copy));
    }

    // Fallback: if all lines were examples/sub-senses/notes, keep at least the first line
    if (compact.empty() && !full.empty()) {
        DictViewLine copy = full[0];
        bool lineTrunc = false;
        copy.text = truncatePreviewUtf8(copy.text, maxLineBytes, lineTrunc);
        if (lineTrunc) outTruncated = true;
        compact.push_back(std::move(copy));
    }
    (void)hitAppendix;
    return compact;
}

} // namespace

DictCardModel buildDictCardModel(const DictEntry& entry,
                                 const std::string& targetLang,
                                 UiLang uiLang,
                                 const std::vector<bool>& expandedBlocks,
                                 DictCollapsePolicy policy) {
    DictCardModel model;
    model.headword = !entry.headword.empty() ? entry.headword : entry.queriedWord;
    model.phonetic = formatPhoneticForDisplay(model.headword, entry.phonetic);
    model.tags = entry.tags;
    model.lemma = entry.lemma;

    const bool preferZh = isChineseTargetLanguage(targetLang);
    const std::string topHwLow = toLowerUtf8(model.headword, false);

    // Normalize input into a uniform vector of DictSourceBlock (backward-compatible with entries lacking dictBlocks)
    std::vector<DictSourceBlock> normalized;
    if (!entry.dictBlocks.empty()) {
        normalized = entry.dictBlocks;
    } else if (!entry.senses.empty() || !entry.enSenses.empty() || !entry.rawFallback.empty()) {
        DictSourceBlock single;
        single.source = entry.source;
        single.headword = model.headword;
        single.phonetic = entry.phonetic;
        single.tags = entry.tags;
        single.senses = entry.senses;
        single.enSenses = entry.enSenses;
        single.rawFallback = entry.rawFallback;
        normalized.push_back(std::move(single));
    }

    const std::string moreLbl = trUtf8(uiLang, StrId::PopupDictMore);
    const std::string lessLbl = trUtf8(uiLang, StrId::PopupDictLess);

    model.fullExpanded = (policy == DictCollapsePolicy::FullExpand);

    for (size_t i = 0; i < normalized.size(); ++i) {
        const auto& srcBlk = normalized[i];
        DictViewBlock vb;
        vb.blockIndex = i;
        vb.sourceLabel = localizeDictSourceLabel(srcBlk.source, uiLang);

        if (!srcBlk.headword.empty() && toLowerUtf8(srcBlk.headword, false) != topHwLow) {
            vb.altHeadword = srcBlk.headword;
        }
        std::string blkPh = formatPhoneticForDisplay(
            srcBlk.headword.empty() ? model.headword : srcBlk.headword, srcBlk.phonetic);
        if (!blkPh.empty() && blkPh != model.phonetic) {
            vb.altPhonetic = std::move(blkPh);
        }

        auto fullLines = buildFullLinesForBlock(srcBlk, preferZh, vb.altHeadword);
        if (fullLines.empty()) continue;

        if (policy == DictCollapsePolicy::FullExpand) {
            vb.canExpand = false;
            vb.hiddenLineCount = 0;
            vb.expanded = true;
            vb.toggleLabel.clear();
            vb.lines = std::move(fullLines);
        } else {
            bool truncated = false;
            const bool isSecondaryMulti = (policy == DictCollapsePolicy::CompactPopup) &&
                                          (normalized.size() > 1) && (i > 0);
            auto collapsedLines = buildCollapsedLines(fullLines, policy, isSecondaryMulti, truncated);

            vb.canExpand = truncated || (fullLines.size() > collapsedLines.size());
            vb.hiddenLineCount = (fullLines.size() > collapsedLines.size())
                ? (fullLines.size() - collapsedLines.size()) : 0;
            vb.expanded = vb.canExpand && (i < expandedBlocks.size()) && expandedBlocks[i];
            vb.toggleLabel = vb.expanded ? lessLbl : moreLbl;
            vb.lines = (vb.expanded || !vb.canExpand) ? std::move(fullLines) : std::move(collapsedLines);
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
