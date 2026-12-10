#pragma once

#include "input/touchpad_gesture.h"

#include <windows.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace hoverdict {

// Parses global Windows Precision Touchpad Raw Input (HID UsagePage 0x0D / Usage 0x05)
// on the hook thread and feeds normalized multi-contact frames into TouchpadGestureRecognizer.
class WinPrecisionTouchpadInput {
public:
    bool setEnabled(HWND hwnd, bool enabled);
    bool isRegistered() const { return registered_; }
    void onDeviceChange();
    void reset();

    TouchpadGestureEvent handleRawInput(HRAWINPUT hRawInput, uint64_t timestampMs);

private:
    struct ContactSlotCaps {
        USHORT linkCollection = 0;
        bool hasConfidence = false;
        bool hasContactId = false;
        LONG xMin = 0;
        LONG xMax = 1;
        LONG yMin = 0;
        LONG yMax = 1;
    };

    struct DeviceCaps {
        bool valid = false;
        bool hasContactCount = false;
        bool hasScanTime = false;
        bool hasClickButton = false;
        std::vector<uint8_t> preparsedData;
        std::vector<ContactSlotCaps> slots;
    };

    const DeviceCaps* getOrParseDeviceCaps(HANDLE hDevice);

    bool registered_ = false;
    TouchpadGestureRecognizer recognizer_;
    std::unordered_map<HANDLE, DeviceCaps> deviceCaps_;
    std::vector<uint8_t> rawBuf_;
    std::vector<TouchpadContact> packetContacts_;
};

} // namespace hoverdict
