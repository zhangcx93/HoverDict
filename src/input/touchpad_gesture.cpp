#include "input/touchpad_gesture.h"
#include "common/utf8.h"

#include <algorithm>

namespace hoverdict {

TouchpadLookupMode parseTouchpadLookupMode(const std::string& mode) {
    const std::string low = toLowerAscii(trimAscii(mode));
    if (low == "off") return TouchpadLookupMode::Off;
    if (low == "force_click") return TouchpadLookupMode::ForceClickOnly;
    return TouchpadLookupMode::ThreeFingerOrForce; // "quicklook" or "three_finger_tap"
}

std::string touchpadLookupModeToString(TouchpadLookupMode mode) {
    switch (mode) {
        case TouchpadLookupMode::Off: return "off";
        case TouchpadLookupMode::ForceClickOnly: return "force_click";
        case TouchpadLookupMode::ThreeFingerOrForce: return "quicklook";
    }
    return "quicklook";
}

void TouchpadGestureRecognizer::resetSession() {
    sessionActive_ = false;
    sessionStartMs_ = 0;
    peakConfidentFingers_ = 0;
    uniqueContacts_ = 0;
    invalidated_ = false;
    for (auto& tc : tracked_) tc = TrackedContact{};
}

void TouchpadGestureRecognizer::reset() {
    resetSession();
    lastTriggerMs_ = 0;
    pendingExpected_ = 0;
    pendingScanTime_ = 0;
    pendingFrame_ = TouchpadFrame{};
}

TouchpadGestureEvent TouchpadGestureRecognizer::processFrame(const TouchpadFrame& frame) {
    int activeConfident = 0;
    int activeUnconfident = 0;
    for (const auto& c : frame.contacts) {
        if (!c.tipDown) continue;
        if (c.confident) ++activeConfident;
        else ++activeUnconfident;
    }

    if (activeConfident == 0) {
        if (!sessionActive_) return TouchpadGestureEvent::None;
        const uint64_t durMs = (frame.timestampMs >= sessionStartMs_) ? (frame.timestampMs - sessionStartMs_) : 0ULL;
        const bool cooldownOk = (lastTriggerMs_ == 0) ||
            (frame.timestampMs >= lastTriggerMs_ && (frame.timestampMs - lastTriggerMs_) >= kTapCooldownMs);
        const bool matched = !invalidated_ &&
                             peakConfidentFingers_ == 3 &&
                             uniqueContacts_ == 3 &&
                             durMs <= kMaxTapDurationMs &&
                             cooldownOk;
        resetSession();
        if (matched) {
            lastTriggerMs_ = frame.timestampMs;
            return TouchpadGestureEvent::ThreeFingerTap;
        }
        return TouchpadGestureEvent::None;
    }

    if (!sessionActive_) {
        resetSession();
        sessionActive_ = true;
        sessionStartMs_ = frame.timestampMs;
    }

    if (frame.physicalButtonDown || activeUnconfident > 0) {
        invalidated_ = true;
    }
    if (activeConfident > peakConfidentFingers_) {
        peakConfidentFingers_ = activeConfident;
    }
    if (peakConfidentFingers_ > 3) {
        invalidated_ = true;
    }
    if (frame.timestampMs >= sessionStartMs_ && (frame.timestampMs - sessionStartMs_) > (kMaxTapDurationMs + 40ULL)) {
        invalidated_ = true;
    }
    if (invalidated_) {
        return TouchpadGestureEvent::None;
    }

    constexpr float kMaxMoveSq = kMaxTapMoveNorm * kMaxTapMoveNorm;
    for (const auto& c : frame.contacts) {
        if (!c.tipDown || !c.confident) continue;
        TrackedContact* slot = nullptr;
        for (auto& tc : tracked_) {
            if (tc.used && tc.id == c.id) { slot = &tc; break; }
        }
        if (!slot) {
            ++uniqueContacts_;
            if (uniqueContacts_ > 3) {
                invalidated_ = true;
            }
            for (auto& tc : tracked_) {
                if (!tc.used) {
                    tc.used = true;
                    tc.id = c.id;
                    tc.startX = c.normX;
                    tc.startY = c.normY;
                    break;
                }
            }
        } else {
            const float dx = c.normX - slot->startX;
            const float dy = c.normY - slot->startY;
            if (dx * dx + dy * dy > kMaxMoveSq) {
                invalidated_ = true;
            }
        }
    }

    return TouchpadGestureEvent::None;
}

TouchpadGestureEvent TouchpadGestureRecognizer::processPacket(
    uint64_t timestampMs,
    uint32_t scanTime,
    uint8_t reportContactCount,
    bool physicalButtonDown,
    const std::vector<TouchpadContact>& packetContacts) {
    TouchpadGestureEvent emitted = TouchpadGestureEvent::None;

    if (reportContactCount > 0) {
        // Flush any stale incomplete hybrid frame before starting this new logical frame.
        if (pendingExpected_ > 0 && !pendingFrame_.contacts.empty()) {
            emitted = processFrame(pendingFrame_);
            pendingFrame_.contacts.clear();
            pendingExpected_ = 0;
        }
        pendingExpected_ = reportContactCount;
        pendingScanTime_ = scanTime;
        pendingFrame_.timestampMs = timestampMs;
        pendingFrame_.physicalButtonDown = physicalButtonDown;
        pendingFrame_.contacts.clear();

        const size_t take = std::min(packetContacts.size(), static_cast<size_t>(pendingExpected_));
        pendingFrame_.contacts.insert(pendingFrame_.contacts.end(),
                                      packetContacts.begin(),
                                      packetContacts.begin() + static_cast<ptrdiff_t>(take));
        if (pendingFrame_.contacts.size() >= static_cast<size_t>(pendingExpected_)) {
            TouchpadGestureEvent ev = processFrame(pendingFrame_);
            if (ev != TouchpadGestureEvent::None) emitted = ev;
            pendingFrame_.contacts.clear();
            pendingExpected_ = 0;
        }
        return emitted;
    }

    // Continuation packet (reportContactCount == 0) in hybrid mode, or an empty all-up report.
    if (pendingExpected_ > 0 && (scanTime == 0 || pendingScanTime_ == 0 || scanTime == pendingScanTime_)) {
        pendingFrame_.timestampMs = timestampMs;
        pendingFrame_.physicalButtonDown = pendingFrame_.physicalButtonDown || physicalButtonDown;
        const size_t remaining = static_cast<size_t>(pendingExpected_) - pendingFrame_.contacts.size();
        const size_t take = std::min(packetContacts.size(), remaining);
        pendingFrame_.contacts.insert(pendingFrame_.contacts.end(),
                                      packetContacts.begin(),
                                      packetContacts.begin() + static_cast<ptrdiff_t>(take));
        if (pendingFrame_.contacts.size() >= static_cast<size_t>(pendingExpected_)) {
            emitted = processFrame(pendingFrame_);
            pendingFrame_.contacts.clear();
            pendingExpected_ = 0;
        }
        return emitted;
    }

    // Standalone zero-contact frame (e.g., all fingers lifted report with contactCount == 0).
    TouchpadFrame emptyFrame;
    emptyFrame.timestampMs = timestampMs;
    emptyFrame.physicalButtonDown = physicalButtonDown;
    emptyFrame.contacts = packetContacts;
    return processFrame(emptyFrame);
}

} // namespace hoverdict
