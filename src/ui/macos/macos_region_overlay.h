#pragma once

#include "common/i18n.h"
#include "common/types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace hoverdict {

// Native macOS translucent selection box overlay for both:
// - Instant mouse-drag box preview (Option+LeftDrag / Mouse5 / Option+RightDrag) via HookEventKind::RegionUpdate
// - Interactive full-display crosshair snip mode (Option+Shift+Q / Ctrl+Shift+Q) via HookEventKind::SnipStart
class MacRegionSelectionOverlay {
public:
    using CommitCallback = std::function<void(const RectI& regionRect)>;

    MacRegionSelectionOverlay();
    ~MacRegionSelectionOverlay();

    void setCommitCallback(CommitCallback cb);
    void setHiddenCallback(std::function<void()> cb);
    void updateDragRect(const RectI& screenRect, bool dark);
    void startSnipMode(UiLang lang, bool dark);
    void hideImmediate();
    bool isSnipActive() const;
    std::vector<uint32_t> windowNumbers() const;

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
