#pragma once

#include "common/types.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <vector>

namespace hoverdict {
namespace ui {

// =============================================================================
// Unified 4px-grid spatial, radius, and component rhythm tokens
// =============================================================================

constexpr float kSpaceXS   = 4.0f;
constexpr float kSpaceSM   = 8.0f;
constexpr float kSpaceMD   = 12.0f;
constexpr float kSpaceLG   = 16.0f;
constexpr float kSpaceXL   = 20.0f;
constexpr float kSpace2XL  = 24.0f;
constexpr float kSpace3XL  = 28.0f;

// Concentric Fluent 2 corner radii:
//   Card (12) -> nested Inset (8)
//   Segmented Track (6) with 2px inset -> Segment Thumb (4)
//   Buttons / Inputs / Pickers (6)
//   Micro-badges / POS pills (5)
//   Inline word highlight (3.5)
constexpr float kRadiusCard      = 12.0f;
constexpr float kRadiusInset     = 8.0f;
constexpr float kRadiusControl   = 6.0f;
constexpr float kRadiusSegThumb  = 4.0f;
constexpr float kRadiusPill      = 5.0f;
constexpr float kRadiusHighlight = 3.5f;

// Standard component heights (DIP)
constexpr float kTitleBarH   = 40.0f;
constexpr float kFooterH     = 60.0f;
constexpr float kControlH    = 32.0f;
constexpr float kButtonLgH   = 34.0f;
constexpr float kInputH      = 34.0f;
constexpr float kPickerTallH = 48.0f;
constexpr float kBadgeH      = 20.0f;
constexpr float kSectionH    = 16.0f;
constexpr float kLabelH      = 16.0f;
constexpr float kLabelGap    = 6.0f;
constexpr float kSegInset    = 3.0f;

// =============================================================================
// Principled Pure-Geometry Layout Engine (zero hand-calibrated magic offsets)
// =============================================================================

struct Insets {
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;
    float left = 0.0f;

    static constexpr Insets all(float v) { return { v, v, v, v }; }
    static constexpr Insets xy(float x, float y) { return { y, x, y, x }; }
};

enum class VAlign { Top, Center, Bottom };
enum class HAlign { Left, Center, Right };

inline float snapDip(float v) {
    return std::round(v);
}

inline RectF insetRect(const RectF& r, Insets pad) {
    float l = r.left + pad.left;
    float t = r.top + pad.top;
    float ri = std::max(l, r.right - pad.right);
    float b = std::max(t, r.bottom - pad.bottom);
    return { l, t, ri, b };
}

inline RectF insetRect(const RectF& r, float dx, float dy) {
    return insetRect(r, Insets::xy(dx, dy));
}

inline RectF alignV(const RectF& container, float height, VAlign align = VAlign::Center) {
    float h = std::max(0.0f, height);
    float top = container.top;
    if (align == VAlign::Center) {
        top = container.top + (container.height() - h) * 0.5f;
    } else if (align == VAlign::Bottom) {
        top = container.bottom - h;
    }
    return { container.left, top, container.right, top + h };
}

inline RectF alignH(const RectF& container, float width, HAlign align = HAlign::Left) {
    float w = std::max(0.0f, width);
    float left = container.left;
    if (align == HAlign::Center) {
        left = container.left + (container.width() - w) * 0.5f;
    } else if (align == HAlign::Right) {
        left = container.right - w;
    }
    return { left, container.top, left + w, container.bottom };
}

inline RectF centerRect(const RectF& container, float width, float height) {
    float left = container.left + (container.width() - width) * 0.5f;
    float top = container.top + (container.height() - height) * 0.5f;
    return { left, top, left + width, top + height };
}

// Vertical flow stack: automatically inserts gap ONLY between adjacent items,
// never before the first item and never leaving a dangling trailing gap.
class VStack {
public:
    VStack() = default;
    VStack(float x, float topY, float width, float defaultGap = kSpaceMD)
        : x_(x), topY_(topY), curY_(topY), width_(std::max(0.0f, width)), gap_(defaultGap) {}
    VStack(const RectF& area, float defaultGap = kSpaceMD)
        : x_(area.left), topY_(area.top), curY_(area.top),
          width_(std::max(0.0f, area.width())), gap_(defaultGap) {}

    RectF take(float height) {
        return take(height, gap_);
    }

    RectF take(float height, float gapBefore) {
        if (count_ > 0) {
            curY_ += gapBefore;
        }
        float top = curY_;
        float h = std::max(0.0f, height);
        curY_ = top + h;
        ++count_;
        return { x_, top, x_ + width_, curY_ };
    }

    // Reserve explicit breathing room before the next item (without adding a phantom item).
    void space(float extraGap) {
        if (count_ > 0) {
            curY_ += extraGap;
        } else {
            curY_ += extraGap;
        }
    }

    // Peek where the next item with `gapBefore` will start.
    float nextY(float gapBefore) const {
        return count_ > 0 ? (curY_ + gapBefore) : curY_;
    }
    float nextY() const { return nextY(gap_); }

    float x() const { return x_; }
    float right() const { return x_ + width_; }
    float width() const { return width_; }
    float top() const { return topY_; }
    float bottom() const { return curY_; }
    float height() const { return std::max(0.0f, curY_ - topY_); }
    int count() const { return count_; }
    float defaultGap() const { return gap_; }
    RectF bounds() const { return { x_, topY_, x_ + width_, curY_ }; }

private:
    float x_ = 0.0f;
    float topY_ = 0.0f;
    float curY_ = 0.0f;
    float width_ = 0.0f;
    float gap_ = kSpaceMD;
    int count_ = 0;
};

// Horizontal row allocator: allocate fixed items from left and/or right, then claim
// exact remaining middle width with zero manual subtraction.
class HStack {
public:
    explicit HStack(const RectF& row, float gap = kSpaceSM)
        : row_(row), left_(row.left), right_(row.right), gap_(gap) {}

    RectF takeLeft(float width, float height = -1.0f, VAlign va = VAlign::Center) {
        float w = std::max(0.0f, std::min(width, std::max(0.0f, right_ - left_)));
        RectF slot{ left_, row_.top, left_ + w, row_.bottom };
        left_ = std::min(right_, left_ + w + gap_);
        return (height > 0.0f) ? alignV(slot, height, va) : slot;
    }

    RectF takeRight(float width, float height = -1.0f, VAlign va = VAlign::Center) {
        float w = std::max(0.0f, std::min(width, std::max(0.0f, right_ - left_)));
        RectF slot{ right_ - w, row_.top, right_, row_.bottom };
        right_ = std::max(left_, right_ - w - gap_);
        return (height > 0.0f) ? alignV(slot, height, va) : slot;
    }

    RectF takeRemaining(float height = -1.0f, VAlign va = VAlign::Center) {
        RectF slot{ left_, row_.top, std::max(left_, right_), row_.bottom };
        left_ = right_;
        return (height > 0.0f) ? alignV(slot, height, va) : slot;
    }

    float remainingWidth() const { return std::max(0.0f, right_ - left_); }
    RectF remainingRect() const { return { left_, row_.top, std::max(left_, right_), row_.bottom }; }

private:
    RectF row_{};
    float left_ = 0.0f;
    float right_ = 0.0f;
    float gap_ = kSpaceSM;
};

// Equal-column horizontal split with exact pixel-distributed widths:
// guarantees result.front().left == row.left and result.back().right == row.right.
inline std::vector<RectF> splitColumns(const RectF& row, int cols, float gap) {
    std::vector<RectF> out;
    if (cols <= 0) return out;
    out.reserve(static_cast<size_t>(cols));
    float totalGap = gap * static_cast<float>(cols - 1);
    float availW = std::max(0.0f, row.width() - totalGap);
    float baseW = std::floor(availW / static_cast<float>(cols));
    float rem = availW - baseW * static_cast<float>(cols);

    float x = row.left;
    for (int i = 0; i < cols; ++i) {
        float w = baseW;
        if (i == cols - 1) {
            w = std::max(0.0f, row.right - x);
        } else if (rem >= 1.0f) {
            w += 1.0f;
            rem -= 1.0f;
        }
        out.push_back({ x, row.top, x + w, row.bottom });
        x += w + gap;
    }
    return out;
}

// Weighted-column horizontal split with exact left/right boundary lock.
inline std::vector<RectF> splitWeighted(const RectF& row, std::initializer_list<float> weights, float gap) {
    std::vector<RectF> out;
    const size_t n = weights.size();
    if (n == 0) return out;
    out.reserve(n);
    float sum = 0.0f;
    for (float w : weights) sum += std::max(0.0f, w);
    if (sum <= 0.0f) return splitColumns(row, static_cast<int>(n), gap);

    float totalGap = gap * static_cast<float>(n - 1);
    float availW = std::max(0.0f, row.width() - totalGap);
    float x = row.left;
    size_t idx = 0;
    for (float wt : weights) {
        float cw = (idx + 1 == n)
            ? std::max(0.0f, row.right - x)
            : std::floor(availW * (std::max(0.0f, wt) / sum));
        out.push_back({ x, row.top, x + cw, row.bottom });
        x += cw + gap;
        ++idx;
    }
    return out;
}

// Uniform multi-row, multi-column grid with exact outer right-edge alignment.
class Grid {
public:
    Grid(float x, float y, float totalWidth, int cols, float rowH, float gapX, float gapY)
        : y_(y), cols_(std::max(1, cols)), rowH_(rowH), gapY_(gapY) {
        colRects_ = splitColumns({ x, y, x + std::max(0.0f, totalWidth), y + rowH }, cols_, gapX);
    }

    RectF cell(int index) const {
        if (index < 0 || colRects_.empty()) return {};
        int r = index / cols_;
        int c = index % cols_;
        const RectF& cr = colRects_[static_cast<size_t>(c)];
        float top = y_ + static_cast<float>(r) * (rowH_ + gapY_);
        return { cr.left, top, cr.right, top + rowH_ };
    }

    int rowCount(int itemCount) const {
        if (itemCount <= 0) return 0;
        return (itemCount + cols_ - 1) / cols_;
    }

    float totalHeight(int itemCount) const {
        int rows = rowCount(itemCount);
        if (rows <= 0) return 0.0f;
        return static_cast<float>(rows) * rowH_ + static_cast<float>(rows - 1) * gapY_;
    }

private:
    float y_ = 0.0f;
    int cols_ = 1;
    float rowH_ = 32.0f;
    float gapY_ = kSpaceSM;
    std::vector<RectF> colRects_;
};

// Scoped card builder that guarantees exact symmetric padding on all 4 sides
// and consistent spacing between section headers and card body children.
class CardBuilder {
public:
    CardBuilder(VStack& parent,
                float padX = kSpaceXL,
                float padY = kSpaceLG,
                float itemGap = kSpaceMD,
                float gapBeforeCard = -1.0f)
        : parent_(parent),
          padX_(padX),
          padY_(padY),
          gapBefore_(gapBeforeCard >= 0.0f ? gapBeforeCard : parent.defaultGap()),
          cardTop_(parent.nextY(gapBeforeCard >= 0.0f ? gapBeforeCard : parent.defaultGap())),
          body_(parent.x() + padX, cardTop_ + padY, std::max(0.0f, parent.width() - padX * 2.0f), itemGap) {}

    VStack& body() { return body_; }
    const VStack& body() const { return body_; }
    float cardTop() const { return cardTop_; }

    // Places a standard card section header row at the top of the card.
    RectF addSectionHeader(float height = kSectionH) {
        return body_.take(height);
    }

    // Commits the card into the parent VStack with symmetric bottom padding == top padding.
    RectF finish() {
        float contentH = body_.height();
        float totalH = padY_ * 2.0f + contentH;
        return parent_.take(totalH, gapBefore_);
    }

private:
    VStack& parent_;
    float padX_ = kSpaceXL;
    float padY_ = kSpaceLG;
    float gapBefore_ = kSpaceLG;
    float cardTop_ = 0.0f;
    VStack body_;
};

// Explicit label + control field pair (eliminates secret negative `r.top - 21` offsets!).
struct LabeledField {
    RectF label{};
    RectF control{};
    RectF bounds{};
};

constexpr float labeledFieldHeight(float controlH, float labelH = kLabelH, float labelGap = kLabelGap) {
    return labelH + labelGap + controlH;
}

inline LabeledField makeLabeledField(const RectF& slot,
                                     float controlH,
                                     float labelH = kLabelH,
                                     float labelGap = kLabelGap) {
    LabeledField f;
    f.label   = { slot.left, slot.top, slot.right, slot.top + labelH };
    float ct  = f.label.bottom + labelGap;
    f.control = { slot.left, ct, slot.right, ct + controlH };
    f.bounds  = { slot.left, slot.top, slot.right, f.control.bottom };
    return f;
}

// Optically centered two-line title + subtitle slot inside any fixed-height row or card.
struct TwoLineSlot {
    RectF line1{};
    RectF line2{};
};

inline TwoLineSlot layoutTwoLines(const RectF& container, float line1H, float line2H, float gap = 2.0f) {
    float totalH = line1H + gap + line2H;
    float y0 = container.top + (container.height() - totalH) * 0.5f;
    return {
        { container.left, y0, container.right, y0 + line1H },
        { container.left, y0 + line1H + gap, container.right, y0 + totalH }
    };
}

// Concentric segmented-control layout: track outer rect + equal inner segment item rects.
struct SegmentedLayout {
    RectF track{};
    std::vector<RectF> items;
};

inline SegmentedLayout layoutSegmented(const RectF& trackRect, int count,
                                       float trackInset = kSegInset, float itemGap = 2.0f) {
    SegmentedLayout out;
    out.track = trackRect;
    RectF inner = insetRect(trackRect, trackInset, trackInset);
    out.items = splitColumns(inner, count, itemGap);
    return out;
}

} // namespace ui
} // namespace hoverdict
