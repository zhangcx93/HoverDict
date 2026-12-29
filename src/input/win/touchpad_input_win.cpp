#include "input/win/touchpad_input_win.h"
#include "platform/win/cursor_state_win.h"

extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}

#include <algorithm>

namespace hoverdict {

namespace {

constexpr USAGE kPageGenericDesktop = 0x01;
constexpr USAGE kPageButton         = 0x09;
constexpr USAGE kPageDigitizer      = 0x0D;

constexpr USAGE kUsageX             = 0x30;
constexpr USAGE kUsageY             = 0x31;
constexpr USAGE kUsageTouchPad      = 0x05;
constexpr USAGE kUsageTipSwitch     = 0x42;
constexpr USAGE kUsageConfidence    = 0x47;
constexpr USAGE kUsageContactId     = 0x51;
constexpr USAGE kUsageContactCount  = 0x54;
constexpr USAGE kUsageScanTime      = 0x56;

bool usageMatchesCap(const HIDP_BUTTON_CAPS& cap, USAGE page, USAGE usage) {
    if (cap.UsagePage != page) return false;
    return cap.IsRange ? (usage >= cap.Range.UsageMin && usage <= cap.Range.UsageMax)
                       : (cap.NotRange.Usage == usage);
}

bool usageMatchesCap(const HIDP_VALUE_CAPS& cap, USAGE page, USAGE usage) {
    if (cap.UsagePage != page) return false;
    return cap.IsRange ? (usage >= cap.Range.UsageMin && usage <= cap.Range.UsageMax)
                       : (cap.NotRange.Usage == usage);
}

float normalizeAxisValue(LONG val, LONG lo, LONG hi) {
    if (hi <= lo) return 0.0f;
    const float t = static_cast<float>(val - lo) / static_cast<float>(hi - lo);
    return std::clamp(t, 0.0f, 1.0f);
}

bool readAxisValue(PHIDP_PREPARSED_DATA ppd, USAGE usage, USHORT linkCol,
                   PCHAR report, ULONG reportLen, LONG logicalMin, LONG& outVal) {
    if (logicalMin < 0) {
        return HidP_GetScaledUsageValue(HidP_Input, kPageGenericDesktop, linkCol, usage,
                                        &outVal, ppd, report, reportLen) == HIDP_STATUS_SUCCESS;
    }
    ULONG uVal = 0;
    if (HidP_GetUsageValue(HidP_Input, kPageGenericDesktop, linkCol, usage,
                           &uVal, ppd, report, reportLen) != HIDP_STATUS_SUCCESS) {
        return false;
    }
    outVal = static_cast<LONG>(uVal);
    return true;
}

} // namespace

bool WinPrecisionTouchpadInput::setEnabled(HWND hwnd, bool enabled) {
    if (enabled == registered_) return true;
    if (enabled) {
        if (!hwnd) return false;
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = kPageDigitizer;
        rid.usUsage = kUsageTouchPad;
        rid.dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
        rid.hwndTarget = hwnd;
        if (RegisterRawInputDevices(&rid, 1, sizeof(rid)) == FALSE) {
            return false;
        }
        registered_ = true;
        recognizer_.reset();
        return true;
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = kPageDigitizer;
    rid.usUsage = kUsageTouchPad;
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));
    registered_ = false;
    deviceCaps_.clear();
    recognizer_.reset();
    return true;
}

void WinPrecisionTouchpadInput::onDeviceChange() {
    deviceCaps_.clear();
    recognizer_.reset();
}

void WinPrecisionTouchpadInput::reset() {
    recognizer_.reset();
}

const WinPrecisionTouchpadInput::DeviceCaps* WinPrecisionTouchpadInput::getOrParseDeviceCaps(HANDLE hDevice) {
    auto it = deviceCaps_.find(hDevice);
    if (it != deviceCaps_.end()) {
        return it->second.valid ? &it->second : nullptr;
    }

    DeviceCaps parsed{};
    UINT cbPreparsed = 0;
    if (GetRawInputDeviceInfoW(hDevice, RIDI_PREPARSEDDATA, nullptr, &cbPreparsed) == 0 && cbPreparsed > 0) {
        parsed.preparsedData.resize(cbPreparsed);
        if (GetRawInputDeviceInfoW(hDevice, RIDI_PREPARSEDDATA, parsed.preparsedData.data(), &cbPreparsed) != static_cast<UINT>(-1)) {
            auto* ppd = reinterpret_cast<PHIDP_PREPARSED_DATA>(parsed.preparsedData.data());
            HIDP_CAPS hidCaps{};
            if (HidP_GetCaps(ppd, &hidCaps) == HIDP_STATUS_SUCCESS &&
                hidCaps.UsagePage == kPageDigitizer && hidCaps.Usage == kUsageTouchPad) {

                struct SlotBuilder {
                    bool hasTip = false;
                    bool hasConf = false;
                    bool hasId = false;
                    bool hasX = false;
                    bool hasY = false;
                    LONG xMin = 0, xMax = 1;
                    LONG yMin = 0, yMax = 1;
                };
                std::unordered_map<USHORT, SlotBuilder> slotMap;

                if (hidCaps.NumberInputButtonCaps > 0) {
                    USHORT nBtn = hidCaps.NumberInputButtonCaps;
                    std::vector<HIDP_BUTTON_CAPS> btnCaps(nBtn);
                    if (HidP_GetButtonCaps(HidP_Input, btnCaps.data(), &nBtn, ppd) == HIDP_STATUS_SUCCESS) {
                        for (USHORT i = 0; i < nBtn; ++i) {
                            const auto& bc = btnCaps[i];
                            if (bc.LinkCollection == 0) {
                                if (usageMatchesCap(bc, kPageButton, 0x01)) parsed.hasClickButton = true;
                            } else {
                                if (usageMatchesCap(bc, kPageDigitizer, kUsageTipSwitch)) {
                                    slotMap[bc.LinkCollection].hasTip = true;
                                }
                                if (usageMatchesCap(bc, kPageDigitizer, kUsageConfidence)) {
                                    slotMap[bc.LinkCollection].hasConf = true;
                                }
                            }
                        }
                    }
                }

                if (hidCaps.NumberInputValueCaps > 0) {
                    USHORT nVal = hidCaps.NumberInputValueCaps;
                    std::vector<HIDP_VALUE_CAPS> valCaps(nVal);
                    if (HidP_GetValueCaps(HidP_Input, valCaps.data(), &nVal, ppd) == HIDP_STATUS_SUCCESS) {
                        for (USHORT i = 0; i < nVal; ++i) {
                            const auto& vc = valCaps[i];
                            if (vc.LinkCollection == 0) {
                                if (usageMatchesCap(vc, kPageDigitizer, kUsageContactCount)) parsed.hasContactCount = true;
                                if (usageMatchesCap(vc, kPageDigitizer, kUsageScanTime)) parsed.hasScanTime = true;
                            } else {
                                if (usageMatchesCap(vc, kPageDigitizer, kUsageContactId)) {
                                    slotMap[vc.LinkCollection].hasId = true;
                                }
                                if (usageMatchesCap(vc, kPageGenericDesktop, kUsageX)) {
                                    auto& sb = slotMap[vc.LinkCollection];
                                    sb.hasX = true;
                                    sb.xMin = vc.LogicalMin;
                                    sb.xMax = (vc.LogicalMax > vc.LogicalMin) ? vc.LogicalMax : (vc.LogicalMin + 1);
                                }
                                if (usageMatchesCap(vc, kPageGenericDesktop, kUsageY)) {
                                    auto& sb = slotMap[vc.LinkCollection];
                                    sb.hasY = true;
                                    sb.yMin = vc.LogicalMin;
                                    sb.yMax = (vc.LogicalMax > vc.LogicalMin) ? vc.LogicalMax : (vc.LogicalMin + 1);
                                }
                            }
                        }
                    }
                }

                for (const auto& kv : slotMap) {
                    const auto& sb = kv.second;
                    if (sb.hasTip && sb.hasX && sb.hasY) {
                        parsed.slots.push_back({
                            kv.first, sb.hasConf, sb.hasId,
                            sb.xMin, sb.xMax, sb.yMin, sb.yMax
                        });
                    }
                }
                std::sort(parsed.slots.begin(), parsed.slots.end(),
                          [](const ContactSlotCaps& a, const ContactSlotCaps& b) {
                              return a.linkCollection < b.linkCollection;
                          });
                parsed.valid = !parsed.slots.empty();
            }
        }
    }

    auto [insIt, _] = deviceCaps_.emplace(hDevice, std::move(parsed));
    return insIt->second.valid ? &insIt->second : nullptr;
}

TouchpadGestureEvent WinPrecisionTouchpadInput::handleRawInput(HRAWINPUT hRawInput, uint64_t timestampMs) {
    if (!registered_ || !hRawInput) return TouchpadGestureEvent::None;

    if (rawBuf_.size() < 256) rawBuf_.resize(256);
    UINT cbSize = static_cast<UINT>(rawBuf_.size());
    UINT copied = GetRawInputData(hRawInput, RID_INPUT, rawBuf_.data(), &cbSize, sizeof(RAWINPUTHEADER));
    if (copied == static_cast<UINT>(-1)) {
        cbSize = 0;
        if (GetRawInputData(hRawInput, RID_INPUT, nullptr, &cbSize, sizeof(RAWINPUTHEADER)) != 0 ||
            cbSize < sizeof(RAWINPUTHEADER)) {
            return TouchpadGestureEvent::None;
        }
        rawBuf_.resize(cbSize);
        copied = GetRawInputData(hRawInput, RID_INPUT, rawBuf_.data(), &cbSize, sizeof(RAWINPUTHEADER));
    }
    if (copied < sizeof(RAWINPUTHEADER) || copied == static_cast<UINT>(-1)) {
        return TouchpadGestureEvent::None;
    }

    const auto* raw = reinterpret_cast<const RAWINPUT*>(rawBuf_.data());
    if (raw->header.dwType != RIM_TYPEHID || raw->data.hid.dwCount == 0 || raw->data.hid.dwSizeHid == 0) {
        return TouchpadGestureEvent::None;
    }

    const DeviceCaps* caps = getOrParseDeviceCaps(raw->header.hDevice);
    if (!caps || caps->slots.empty()) return TouchpadGestureEvent::None;

    auto* ppd = reinterpret_cast<PHIDP_PREPARSED_DATA>(const_cast<uint8_t*>(caps->preparsedData.data()));
    TouchpadGestureEvent emitted = TouchpadGestureEvent::None;

    for (DWORD r = 0; r < raw->data.hid.dwCount; ++r) {
        PCHAR rep = reinterpret_cast<PCHAR>(
            const_cast<BYTE*>(raw->data.hid.bRawData) + static_cast<size_t>(r) * raw->data.hid.dwSizeHid);
        const ULONG repLen = raw->data.hid.dwSizeHid;

        ULONG contactCount = 0;
        if (caps->hasContactCount) {
            HidP_GetUsageValue(HidP_Input, kPageDigitizer, 0, kUsageContactCount, &contactCount, ppd, rep, repLen);
        }
        const bool skipCoords = recognizer_.isSessionActiveAndInvalidated() &&
            (!caps->hasContactCount || contactCount <= caps->slots.size());
        ULONG scanTime = 0;
        if (!skipCoords && caps->hasScanTime) {
            HidP_GetUsageValue(HidP_Input, kPageDigitizer, 0, kUsageScanTime, &scanTime, ppd, rep, repLen);
        }
        bool buttonDown = false;
        if (!skipCoords && caps->hasClickButton) {
            USAGE btnUsages[8]{};
            ULONG btnLen = 8;
            if (HidP_GetUsages(HidP_Input, kPageButton, 0, btnUsages, &btnLen, ppd, rep, repLen) == HIDP_STATUS_SUCCESS) {
                for (ULONG b = 0; b < btnLen; ++b) {
                    if (btnUsages[b] == 0x01) { buttonDown = true; break; }
                }
            }
        }

        packetContacts_.clear();
        packetContacts_.reserve(caps->slots.size());
        int activeConfident = 0;
        for (size_t si = 0; si < caps->slots.size(); ++si) {
            const auto& slot = caps->slots[si];
            USAGE digUsages[16]{};
            ULONG digLen = 16;
            bool tipDown = false;
            bool confident = !slot.hasConfidence;
            if (HidP_GetUsages(HidP_Input, kPageDigitizer, slot.linkCollection, digUsages, &digLen, ppd, rep, repLen) == HIDP_STATUS_SUCCESS) {
                for (ULONG u = 0; u < digLen; ++u) {
                    if (digUsages[u] == kUsageTipSwitch) tipDown = true;
                    else if (digUsages[u] == kUsageConfidence) confident = true;
                }
            }

            if (skipCoords) {
                if (tipDown && confident) {
                    TouchpadContact c{};
                    c.id = static_cast<uint32_t>(si);
                    c.tipDown = true;
                    c.confident = true;
                    packetContacts_.push_back(c);
                    activeConfident = 1;
                    break;
                }
                continue;
            }

            TouchpadContact c{};
            c.id = static_cast<uint32_t>(si);
            c.tipDown = tipDown;
            c.confident = confident;
            if (tipDown) {
                if (confident) ++activeConfident;
                ULONG cid = static_cast<ULONG>(si);
                if (slot.hasContactId) {
                    HidP_GetUsageValue(HidP_Input, kPageDigitizer, slot.linkCollection, kUsageContactId, &cid, ppd, rep, repLen);
                }
                LONG xVal = slot.xMin, yVal = slot.yMin;
                readAxisValue(ppd, kUsageX, slot.linkCollection, rep, repLen, slot.xMin, xVal);
                readAxisValue(ppd, kUsageY, slot.linkCollection, rep, repLen, slot.yMin, yVal);
                c.id = static_cast<uint32_t>(cid);
                c.normX = normalizeAxisValue(xVal, slot.xMin, slot.xMax);
                c.normY = normalizeAxisValue(yVal, slot.yMin, slot.yMax);
            }
            packetContacts_.push_back(c);
        }

        if (activeConfident >= 2 || (caps->hasContactCount && contactCount >= 2)) {
            platform::win32::cursorState().notifyHighlightInputActivity();
        }

        const uint8_t reportCnt = skipCoords
            ? static_cast<uint8_t>(activeConfident)
            : (caps->hasContactCount
                ? static_cast<uint8_t>(std::min<ULONG>(contactCount, 255))
                : static_cast<uint8_t>(packetContacts_.size()));
        TouchpadGestureEvent ev = recognizer_.processPacket(
            timestampMs, static_cast<uint32_t>(scanTime), reportCnt, buttonDown, packetContacts_);
        if (ev != TouchpadGestureEvent::None) emitted = ev;
    }

    return emitted;
}

} // namespace hoverdict
