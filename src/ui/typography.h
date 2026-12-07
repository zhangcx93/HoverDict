#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace hoverdict {
namespace ui {

// Logical font family slots resolved once against DirectWrite system fonts
enum class FontSlot : uint8_t {
    Display = 0, // Segoe UI Variable Display (fallback: Segoe UI Variable Text / Segoe UI)
    Ui,          // Segoe UI Variable Text (fallback: Segoe UI); DWrite handles CJK fallback
    Cjk,         // Microsoft YaHei UI (fallback: Microsoft YaHei) for CJK-primary content
};

// Orthogonal weight axis shared across every TextRole
enum class TextWeight : uint8_t {
    Regular = 0,
    Semibold,
    Count
};

constexpr size_t kTextWeightCount = static_cast<size_t>(TextWeight::Count);

// Semantic typographic roles defining immutable metrics (family, size, wrap, line spacing, trimming).
// Every role generates both Regular and Semibold formats from the same TextRoleSpec so toggling
// weight on state changes (e.g. selected/active) can never alter font size or font family.
enum class TextRole : uint8_t {
    BigMetric = 0,
    Title,
    CardTitle,
    Body,
    BodyWrap,
    Subtitle,
    Caption,
    CaptionWrap,
    Section,
    Count
};

constexpr size_t kTextRoleCount = static_cast<size_t>(TextRole::Count);

struct TextRoleSpec {
    TextRole role;
    FontSlot font;
    float sizeDip;
    bool wrap;
    float lineSpacingDip;
    bool ellipsis;
    TextWeight defaultWeight;
};

inline constexpr std::array<TextRoleSpec, kTextRoleCount> kTextRoleSpecs = {{
    { TextRole::BigMetric, FontSlot::Display, 22.0f, false,  0.0f, false, TextWeight::Semibold },
    { TextRole::Title,     FontSlot::Display, 17.0f, false,  0.0f, true,  TextWeight::Semibold },
    { TextRole::CardTitle, FontSlot::Display, 14.0f, false,  0.0f, true,  TextWeight::Semibold },
    { TextRole::Body,      FontSlot::Ui,      12.5f, false,  0.0f, true,  TextWeight::Regular  },
    { TextRole::BodyWrap,  FontSlot::Ui,      12.5f, true,  17.5f, false, TextWeight::Regular  },
    { TextRole::Subtitle,    FontSlot::Ui,      12.0f, false,  0.0f, true,  TextWeight::Regular  },
    { TextRole::Caption,     FontSlot::Ui,      11.5f, false,  0.0f, true,  TextWeight::Regular  },
    { TextRole::CaptionWrap, FontSlot::Ui,      11.5f, true,  16.0f, false, TextWeight::Regular  },
    { TextRole::Section,     FontSlot::Ui,      10.5f, false,  0.0f, true,  TextWeight::Semibold },
}};

namespace detail {

constexpr bool validateTextRoleSpecs() {
    for (size_t i = 0; i < kTextRoleCount; ++i) {
        const auto& s = kTextRoleSpecs[i];
        if (static_cast<size_t>(s.role) != i) return false;
        if (s.sizeDip <= 0.0f) return false;
        if (!s.wrap && s.lineSpacingDip != 0.0f) return false;
        if (s.wrap && s.lineSpacingDip > 0.0f && s.lineSpacingDip <= s.sizeDip) return false;
    }
    return true;
}

static_assert(validateTextRoleSpecs(), "kTextRoleSpecs order or metrics invariant violated");

} // namespace detail

constexpr const TextRoleSpec& textRoleSpec(TextRole role) {
    size_t idx = static_cast<size_t>(role);
    return kTextRoleSpecs[idx < kTextRoleCount ? idx : static_cast<size_t>(TextRole::Body)];
}

// Concrete (role, weight) style passed to UiPainter draw/measure calls
struct TextStyle {
    TextRole role = TextRole::Body;
    TextWeight weight = TextWeight::Regular;

    constexpr TextStyle withWeight(TextWeight w) const { return { role, w }; }
    constexpr TextStyle emphasized(bool strong = true) const {
        return { role, strong ? TextWeight::Semibold : TextWeight::Regular };
    }
    constexpr bool operator==(const TextStyle& o) const {
        return role == o.role && weight == o.weight;
    }
    constexpr bool operator!=(const TextStyle& o) const { return !(*this == o); }
};

// Interactive component text token locked to a single TextRole across rest/active states.
// Structurally prevents selection or hover transitions from altering font size, family, or wrapping.
struct StatefulText {
    TextRole role = TextRole::Body;
    TextWeight restWeight = TextWeight::Regular;
    TextWeight activeWeight = TextWeight::Semibold;

    constexpr TextStyle resolve(bool active) const {
        return { role, active ? activeWeight : restWeight };
    }
    constexpr TextStyle operator()(bool active) const { return resolve(active); }
};

constexpr bool sameMetrics(TextStyle a, TextStyle b) {
    const auto& sa = textRoleSpec(a.role);
    const auto& sb = textRoleSpec(b.role);
    return sa.font == sb.font &&
           sa.sizeDip == sb.sizeDip &&
           sa.wrap == sb.wrap &&
           sa.lineSpacingDip == sb.lineSpacingDip;
}

namespace text {

// Scale tokens
constexpr TextStyle bigMetric() { return { TextRole::BigMetric, TextWeight::Semibold }; }
constexpr TextStyle title()     { return { TextRole::Title,     TextWeight::Semibold }; }
constexpr TextStyle cardTitle() { return { TextRole::CardTitle, TextWeight::Semibold }; }
constexpr TextStyle subtitle()  { return { TextRole::Subtitle,  TextWeight::Regular  }; }
constexpr TextStyle section()   { return { TextRole::Section,   TextWeight::Semibold }; }

constexpr TextStyle body(bool emphasized = false) {
    return { TextRole::Body, emphasized ? TextWeight::Semibold : TextWeight::Regular };
}
constexpr TextStyle bodyWrap(bool emphasized = false) {
    return { TextRole::BodyWrap, emphasized ? TextWeight::Semibold : TextWeight::Regular };
}
constexpr TextStyle caption(bool emphasized = false) {
    return { TextRole::Caption, emphasized ? TextWeight::Semibold : TextWeight::Regular };
}
constexpr TextStyle captionWrap(bool emphasized = false) {
    return { TextRole::CaptionWrap, emphasized ? TextWeight::Semibold : TextWeight::Regular };
}

// Component semantic tokens
constexpr TextStyle fieldLabel()   { return caption(true); }
constexpr TextStyle controlLabel() { return caption(true); }
constexpr TextStyle badge()        { return caption(true); }

// Interactive stateful tokens (rest -> active always shares one locked TextRole)
inline constexpr StatefulText kNavItem      { TextRole::Body,    TextWeight::Regular,  TextWeight::Semibold };
inline constexpr StatefulText kListItem     { TextRole::Body,    TextWeight::Regular,  TextWeight::Semibold };
inline constexpr StatefulText kDropdownItem { TextRole::Body,    TextWeight::Regular,  TextWeight::Semibold };
inline constexpr StatefulText kSegmentItem  { TextRole::Caption, TextWeight::Semibold, TextWeight::Semibold };
inline constexpr StatefulText kTileTitle    { TextRole::Caption, TextWeight::Semibold, TextWeight::Semibold };

static_assert(sameMetrics(kNavItem(false),      kNavItem(true)),      "NavItem metrics must not change on selection");
static_assert(sameMetrics(kListItem(false),     kListItem(true)),     "ListItem metrics must not change on selection");
static_assert(sameMetrics(kDropdownItem(false), kDropdownItem(true)), "DropdownItem metrics must not change on selection");
static_assert(sameMetrics(kSegmentItem(false),  kSegmentItem(true)),  "SegmentItem metrics must not change on selection");
static_assert(sameMetrics(kTileTitle(false),    kTileTitle(true)),    "TileTitle metrics must not change on selection");

} // namespace text

} // namespace ui
} // namespace hoverdict
