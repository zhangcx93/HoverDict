#pragma once

#include "common/i18n.h"
#include "common/types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {
namespace ui {

// Controls how aggressively long dictionary blocks collapse behind a "More" toggle.
enum class DictCollapsePolicy : uint8_t {
    CompactPopup = 0, // Compact hover popup: 2 concise primary lines per dictionary by default
    FullExpand   = 1, // Main window detail pane: fully expanded by default with zero collapsing
};

enum class DictLineKind : uint8_t {
    Definition = 0,  // Primary lexical sense / definition (primary text color)
    Example,         // Example sentence or idiom (▸ ..., indented secondary color)
    SubSense,        // Sub-sense or phrase item (• ..., indented secondary color)
    AppendixHeading, // PHRASES / DERIVATIVES / ORIGIN / USAGE / PHRASAL VERBS / WORD LINKS
    MetaNote,        // Variant or grammar note (muted)
};

struct DictViewLine {
    DictLineKind kind = DictLineKind::Definition;
    std::string pos;           // Optional inline POS badge (e.g. "n.", "adj.", "adv.", "vt.")
    std::string senseNum;      // Optional sense index in tabular column ("1", "2", "3", ...)
    std::string text;          // Primary text (head gloss, example phrase, or sub-sense lead)
    std::string secondaryText; // Optional secondary tier (English defining gloss, example translation, or phrase gloss)
    std::string metaTag;       // Optional quiet unbracketed qualifier ("C", "vt.", "正式", "/rɪˈkɔːrd/", "同义")
};

struct DictViewBlock {
    size_t blockIndex = 0;
    std::string sourceLabel;   // Localized dictionary name (e.g. "牛津英汉汉英词典", "Oxford Dictionary of English", "ECDICT Core")
    std::string altHeadword;   // Non-empty only when distinct from top headword & lemma (e.g. "Apple Inc.")
    std::string altPhonetic;   // Non-empty only when distinct from top formatted phonetic
    bool canExpand = false;    // True when expanded content has more details than collapsed view
    bool expanded = false;     // Current expand state for this block
    bool hasSenseNumbers = false; // True when any row in this block carries a tabular senseNum ("1", "2", ...)
    size_t hiddenLineCount = 0;
    std::string toggleLabel;   // Localized "More" / "Show less" ("更多" / "收起")
    std::vector<DictViewLine> lines;

    // Collapsed sense-reel & LLM context-matched sense indices:
    // - When `!expanded && canExpand`, `reelLines` holds all preview-truncated primary Definition rows
    //   before appendices (`reelFullLineIndices` maps each reel row to its index in untruncated full lines),
    //   enabling zero-layout-jump smooth scrolling to `matchedReelIdx` once the LLM result arrives.
    // - `matchedLineIdx` indexes the context-matched row directly inside `lines` (for expanded & single-view blocks).
    std::vector<DictViewLine> reelLines;
    std::vector<size_t> reelFullLineIndices;
    int matchedLineIdx = -1;
    int matchedReelIdx = -1;
};

struct DictCardModel {
    std::string headword;
    std::string phonetic;
    std::string tags;
    std::string lemma;
    bool hasMultipleDicts = false;
    bool fullExpanded = false;
    std::vector<DictViewBlock> blocks;
};

// Normalizes any DictEntry (single-block or multi-dictionary) into a uniform list of DictSourceBlocks.
std::vector<DictSourceBlock> normalizeDictSourceBlocks(const DictEntry& entry);

// Flattens a DictSourceBlock into its complete, target-language-independent untruncated line list.
std::vector<DictViewLine> buildFullLinesForDictBlock(const DictSourceBlock& blk,
                                                     const std::string& altHeadword);

// Cross-platform builder transforming a raw DictEntry (single or multi-dictionary, concise or full-section)
// into a compact, uniform, expandable view model shared identically across macOS and Windows UIs.
// Offline dictionary content is rendered complete as authored by the dictionary (independent of targetLang).
DictCardModel buildDictCardModel(const DictEntry& entry,
                                 const std::string& targetLang,
                                 UiLang uiLang,
                                 const std::vector<bool>& expandedBlocks,
                                 DictCollapsePolicy policy = DictCollapsePolicy::CompactPopup);

// Helper formatting the compact inline source + optional alternate headword/phonetic caption.
std::string formatDictBlockMeta(const DictViewBlock& block);

} // namespace ui
} // namespace hoverdict
