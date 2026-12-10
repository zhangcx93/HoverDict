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
    SpaciousMain = 1, // Spacious summary mode: 5 primary lines before collapsing giant entries
    FullExpand   = 2, // Main window detail pane: fully expanded by default with zero collapsing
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
    std::string pos;   // Optional inline POS badge (e.g. "n.", "adj.", "adv.", "vt.") — shares the line!
    std::string text;  // Clean UTF-8 text
};

struct DictViewBlock {
    size_t blockIndex = 0;
    std::string sourceLabel;   // Localized dictionary name (e.g. "牛津英汉汉英词典", "Oxford Dictionary of English", "ECDICT Core")
    std::string altHeadword;   // Non-empty only when distinct from top headword (e.g. "Apple Inc.", "run")
    std::string altPhonetic;   // Non-empty only when distinct from top formatted phonetic
    bool canExpand = false;    // True when expanded content has more details than collapsed view
    bool expanded = false;     // Current expand state for this block
    size_t hiddenLineCount = 0;
    std::string toggleLabel;   // Localized "More" / "Show less" ("更多" / "收起")
    std::vector<DictViewLine> lines;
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

// Cross-platform builder transforming a raw DictEntry (single or multi-dictionary, concise or full-section)
// into a compact, uniform, expandable view model shared identically across macOS and Windows UIs.
DictCardModel buildDictCardModel(const DictEntry& entry,
                                 const std::string& targetLang,
                                 UiLang uiLang,
                                 const std::vector<bool>& expandedBlocks,
                                 DictCollapsePolicy policy = DictCollapsePolicy::CompactPopup);

// Helper formatting the compact inline source + optional alternate headword/phonetic caption.
std::string formatDictBlockMeta(const DictViewBlock& block);

} // namespace ui
} // namespace hoverdict
