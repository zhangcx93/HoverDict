#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef __OBJC__
@class NSStatusBarButton;
#else
struct NSStatusBarButton;
#endif

namespace hoverdict {

struct MacStatusMenuEntry {
    bool isSeparator = false;
    std::string title;
    std::string shortcutHint;
    bool checkable = false;
    bool checked = false;
    std::function<void()> action;

    static MacStatusMenuEntry separator() {
        MacStatusMenuEntry e;
        e.isSeparator = true;
        return e;
    }
};

// Fullscreen-safe native Liquid Glass / vibrancy menu panel for macOS NSStatusItem.
// Allows HoverDict to run with NSApplicationActivationPolicyRegular (so Main/Settings/Onboarding
// remain genuine Desktop-Space windows that never float over fullscreen apps or glitch on
// multi-display drags) while still opening the menu bar dropdown reliably over any fullscreen Space.
class MacStatusMenuPanel {
public:
    MacStatusMenuPanel();
    ~MacStatusMenuPanel();

    MacStatusMenuPanel(const MacStatusMenuPanel&) = delete;
    MacStatusMenuPanel& operator=(const MacStatusMenuPanel&) = delete;

    void toggle(NSStatusBarButton* anchorButton,
                std::vector<MacStatusMenuEntry> entries,
                const std::string& themePref);
    void setHiddenCallback(std::function<void()> cb);
    void hide();
    bool isVisible() const;
    uint32_t windowNumber() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace hoverdict
