#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace hoverdict {

enum class TouchpadLookupMode : uint8_t {
    Off = 0,
    ThreeFingerOrForce = 1, // "quicklook" / "three_finger_tap": Three-Finger Tap (+ Force Click where supported)
    ForceClickOnly = 2      // "force_click": Force Click only (Force-Touch hardware)
};

TouchpadLookupMode parseTouchpadLookupMode(const std::string& mode);
std::string touchpadLookupModeToString(TouchpadLookupMode mode);

struct TouchpadContact {
    uint32_t id = 0;
    bool tipDown = false;
    bool confident = true;
    float normX = 0.0f; // Normalized [0..1] across touchpad width
    float normY = 0.0f; // Normalized [0..1] across touchpad height
};

struct TouchpadFrame {
    uint64_t timestampMs = 0;
    bool physicalButtonDown = false;
    std::vector<TouchpadContact> contacts;
};

enum class TouchpadGestureEvent : uint8_t {
    None = 0,
    ThreeFingerTap = 1
};

// Pure cross-platform multi-finger touchpad gesture recognizer (supports both single-packet
// parallel HID reports and multi-packet hybrid Windows Precision Touchpad reports).
class TouchpadGestureRecognizer {
public:
    static constexpr uint64_t kMaxTapDurationMs = 340ULL;
    static constexpr uint64_t kTapCooldownMs = 260ULL;
    static constexpr float kMaxTapMoveNorm = 0.055f;

    void reset();

    // True when an active single-packet touch gesture has already been ruled out (e.g. normal
    // 1-finger cursor movement), allowing HID callers to skip X/Y/ID/button extraction until lift-off.
    bool isSessionActiveAndInvalidated() const {
        return sessionActive_ && invalidated_ && pendingExpected_ == 0;
    }

    // Processes one complete logical contact frame.
    TouchpadGestureEvent processFrame(const TouchpadFrame& frame);

    // Reassembles parallel or hybrid HID touchpad packets into logical frames and runs recognition.
    TouchpadGestureEvent processPacket(uint64_t timestampMs,
                                       uint32_t scanTime,
                                       uint8_t reportContactCount,
                                       bool physicalButtonDown,
                                       const std::vector<TouchpadContact>& packetContacts);

private:
    struct TrackedContact {
        uint32_t id = 0;
        float startX = 0.0f;
        float startY = 0.0f;
        bool used = false;
    };

    void resetSession();

    // Gesture session state
    bool sessionActive_ = false;
    uint64_t sessionStartMs_ = 0;
    int peakConfidentFingers_ = 0;
    int uniqueContacts_ = 0;
    bool invalidated_ = false;
    std::array<TrackedContact, 8> tracked_{};
    uint64_t lastTriggerMs_ = 0;

    // Hybrid multi-packet frame reassembly state
    uint8_t pendingExpected_ = 0;
    uint32_t pendingScanTime_ = 0;
    TouchpadFrame pendingFrame_{};
};

} // namespace hoverdict
