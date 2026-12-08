#pragma once

#include "common/types.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <vector>

namespace hoverdict {
namespace ui {

// Unified 4px-grid spatial, radius, and component rhythm tokens
constexpr float kSpaceSM   = 8.0f;
constexpr float kSpaceMD   = 12.0f;
constexpr float kSpaceLG   = 16.0f;
constexpr float kSpaceXL   = 20.0f;
constexpr float kSpace2XL  = 24.0f;
constexpr float kSpace3XL  = 28.0f;

constexpr float kRadiusCard      = 12.0f;
constexpr float kRadiusInset     = 8.0f;
constexpr float kRadiusControl   = 6.0f;
constexpr float kRadiusSegThumb  = 4.0f;
constexpr float kRadiusPill      = 5.0f;
constexpr float kRadiusHighlight = 3.5f;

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

enum class VAlign { Top, Center, Bottom };

inline RectF insetRect(const RectF& r, float dx, float dy) {
    float l = r.left + dx, t = r.top + dy;
    return { l, t, std::max(l, r.right - dx), std::max(t, r.bottom - dy) };
}

inline RectF alignV(const RectF& container, float height, VAlign align = VAlign::Center) {
    float h = std::max(0.0f, height);
    float top = container.top;
    if (align == VAlign::Center) top = container.top + (container.height() - h) * 0.5f;
    else if (align == VAlign::Bottom) top = container.bottom - h;
    return { container.left, top, container.right, top + h };
}

// Vertical flow stack: inserts gap only between adjacent items.
class VStack {
public:
    VStack() = default;
    VStack(float x, float topY, float width, float defaultGap = kSpaceMD)
        : x_(x), topY_(topY), curY_(topY), width_(std::max(0.0f, width)), gap_(defaultGap) {}
    VStack(const RectF& area, float defaultGap = kSpaceMD)
        : x_(area.left), topY_(area.top), curY_(area.top),
          width_(std::max(0.0f, area.width())), gap_(defaultGap) {}

    RectF take(float height) { return take(height, gap_); }
    RectF take(float height, float gapBefore) {
        if (count_ > 0) curY_ += gapBefore;
        float top = curY_;
        curY_ = top + std::max(0.0f, height);
        ++count_;
        return { x_, top, x_ + width_, curY_ };
    }

    float nextY(float gapBefore) const { return count_ > 0 ? (curY_ + gapBefore) : curY_; }
    float nextY() const { return nextY(gap_); }
    float x() const { return x_; }
    float right() const { return x_ + width_; }
    float width() const { return width_; }
    float bottom() const { return curY_; }
    float height() const { return std::max(0.0f, curY_ - topY_); }
    float defaultGap() const { return gap_; }

private:
    float x_ = 0.0f, topY_ = 0.0f, curY_ = 0.0f, width_ = 0.0f, gap_ = kSpaceMD;
    int count_ = 0;
};

// Horizontal row allocator: claim fixed items from left/right, then remaining middle width.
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

private:
    RectF row_{};
    float left_ = 0.0f, right_ = 0.0f, gap_ = kSpaceSM;
};

inline std::vector<RectF> splitColumns(const RectF& row, int cols, float gap) {
    std::vector<RectF> out;
    if (cols <= 0) return out;
    out.reserve(static_cast<size_t>(cols));
    float availW = std::max(0.0f, row.width() - gap * static_cast<float>(cols - 1));
    float baseW = std::floor(availW / static_cast<float>(cols));
    float rem = availW - baseW * static_cast<float>(cols);
    float x = row.left;
    for (int i = 0; i < cols; ++i) {
        float w = (i == cols - 1) ? std::max(0.0f, row.right - x)
                                  : (baseW + (rem >= 1.0f ? (rem -= 1.0f, 1.0f) : 0.0f));
        out.push_back({ x, row.top, x + w, row.bottom });
        x += w + gap;
    }
    return out;
}

inline std::vector<RectF> splitWeighted(const RectF& row, std::initializer_list<float> weights, float gap) {
    std::vector<RectF> out;
    const size_t n = weights.size();
    if (n == 0) return out;
    out.reserve(n);
    float sum = 0.0f;
    for (float w : weights) sum += std::max(0.0f, w);
    if (sum <= 0.0f) return splitColumns(row, static_cast<int>(n), gap);

    float availW = std::max(0.0f, row.width() - gap * static_cast<float>(n - 1));
    float x = row.left;
    size_t idx = 0;
    for (float wt : weights) {
        float cw = (++idx == n) ? std::max(0.0f, row.right - x)
                                : std::floor(availW * (std::max(0.0f, wt) / sum));
        out.push_back({ x, row.top, x + cw, row.bottom });
        x += cw + gap;
    }
    return out;
}

class Grid {
public:
    Grid(float x, float y, float totalWidth, int cols, float rowH, float gapX, float gapY)
        : y_(y), cols_(std::max(1, cols)), rowH_(rowH), gapY_(gapY) {
        colRects_ = splitColumns({ x, y, x + std::max(0.0f, totalWidth), y + rowH }, cols_, gapX);
    }

    RectF cell(int index) const {
        if (index < 0 || colRects_.empty()) return {};
        const RectF& cr = colRects_[static_cast<size_t>(index % cols_)];
        float top = y_ + static_cast<float>(index / cols_) * (rowH_ + gapY_);
        return { cr.left, top, cr.right, top + rowH_ };
    }

    int rowCount(int itemCount) const { return itemCount <= 0 ? 0 : (itemCount + cols_ - 1) / cols_; }

    float totalHeight(int itemCount) const {
        int rows = rowCount(itemCount);
        return rows <= 0 ? 0.0f : (static_cast<float>(rows) * rowH_ + static_cast<float>(rows - 1) * gapY_);
    }

private:
    float y_ = 0.0f;
    int cols_ = 1;
    float rowH_ = 32.0f, gapY_ = kSpaceSM;
    std::vector<RectF> colRects_;
};

class CardBuilder {
public:
    CardBuilder(VStack& parent,
                float padX = kSpaceXL,
                float padY = kSpaceLG,
                float itemGap = kSpaceMD,
                float gapBeforeCard = -1.0f)
        : parent_(parent),
          padY_(padY),
          gapBefore_(gapBeforeCard >= 0.0f ? gapBeforeCard : parent.defaultGap()),
          body_(parent.x() + padX, parent.nextY(gapBefore_) + padY,
                std::max(0.0f, parent.width() - padX * 2.0f), itemGap) {}

    VStack& body() { return body_; }
    const VStack& body() const { return body_; }
    RectF addSectionHeader(float height = kSectionH) { return body_.take(height); }
    RectF finish() { return parent_.take(padY_ * 2.0f + body_.height(), gapBefore_); }

private:
    VStack& parent_;
    float padY_ = kSpaceLG, gapBefore_ = kSpaceLG;
    VStack body_;
};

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
    float ct = slot.top + labelH + labelGap;
    return {
        { slot.left, slot.top, slot.right, slot.top + labelH },
        { slot.left, ct, slot.right, ct + controlH },
        { slot.left, slot.top, slot.right, ct + controlH }
    };
}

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

struct SegmentedLayout {
    RectF track{};
    std::vector<RectF> items;
};

inline SegmentedLayout layoutSegmented(const RectF& trackRect, int count,
                                       float trackInset = kSegInset, float itemGap = 2.0f) {
    return { trackRect, splitColumns(insetRect(trackRect, trackInset, trackInset), count, itemGap) };
}

} // namespace ui
} // namespace hoverdict
