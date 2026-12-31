#pragma once

#include "caption/caption_types.h"
#include "common/config.h"
#include "common/types.h"
#include "ui/caption_layout.h"

#include <functional>
#include <memory>
#include <string>

namespace hoverdict {

class MacCaptionPanel {
public:
    struct Callbacks {
        std::function<void()> onCloseRequested;
        std::function<void(bool paused)> onTogglePause;
        std::function<void()> onClearTranscript;
        std::function<void()> onRetryError;
        std::function<void()> onOpenAiSettings;
        std::function<void()> onDismissError;
        std::function<void(AudioCaptureSource source)> onChangeSource;
        std::function<void(CaptionDisplayMode mode)> onChangeDisplayMode;
        std::function<void(bool transparent)> onToggleTransparent;
        std::function<void(bool alwaysOnTop)> onToggleAlwaysOnTop;
        std::function<void(int fontSizePt)> onChangeFontSize;
        std::function<void(int xPts, int yPts, int widthPts, int heightPts)> onGeometryChanged;
        std::function<float()> queryLiveMeter;
        std::function<void()> onVisibilityChanged;
    };

    using DictContainsFn = std::function<bool(const std::string& word)>;

    MacCaptionPanel();
    ~MacCaptionPanel();

    MacCaptionPanel(const MacCaptionPanel&) = delete;
    MacCaptionPanel& operator=(const MacCaptionPanel&) = delete;

    void setCallbacks(Callbacks cbs);
    void show(const AppConfig& cfg, const CaptionViewSnapshot& initialSnap);
    void hide();
    void minimize();
    void restore();
    void bringToFront();
    void applyConfig(const AppConfig& cfg);
    void applySnapshot(const CaptionViewSnapshot& snap);

    void setHoverLookupFreeze(bool frozen);
    void setClickThroughLocked(bool locked);
    bool isClickThroughLocked() const;
    void setAlwaysOnTop(bool alwaysOnTop);
    bool isAlwaysOnTop() const;
    bool isTransparentMode() const;
    int fontSizePt() const;
    AudioCaptureSource currentSource() const;
    CaptionDisplayMode currentDisplayMode() const;
    bool isVisible() const;
    bool isMinimized() const;
    uint32_t windowNumber() const;

    bool tryResolveWordAtScreenPoint(int screenX,
                                     int screenY,
                                     const DictContainsFn& dictContains,
                                     OcrHit& outHit,
                                     bool checkWindowOcclusion = false) const;

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
