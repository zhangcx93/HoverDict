#include "ocr/win/uia_word_picker.h"
#include "ocr/selectable_text_picker.h"
#include "common/utf8.h"
#include "platform/win/win32_window_utils.h"

#include <windows.h>
#include <ole2.h>
#include <UIAutomation.h>
#include <oleacc.h>
#include <richedit.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hoverdict {

namespace {

struct ScopedBstr {
    BSTR b = nullptr;
    ~ScopedBstr() { if (b) SysFreeString(b); }
    UINT len() const { return b ? SysStringLen(b) : 0u; }
};

struct ScopedSafeArray {
    SAFEARRAY* psa = nullptr;
    ~ScopedSafeArray() { if (psa) SafeArrayDestroy(psa); }
};

struct UiaThreadContext {
    bool comOwned = false;
    bool initAttempted = false;
    ComPtr<IUIAutomation> uia;
    ComPtr<IUIAutomationTreeWalker> rawWalker;

    bool ensure() {
        if (uia) return true;
        if (initAttempted) return false;
        initAttempted = true;

        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hrCo == S_OK || hrCo == S_FALSE) {
            comOwned = true;
        } else if (hrCo != RPC_E_CHANGED_MODE) {
            return false;
        }

        HRESULT hr = CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(uia.GetAddressOf()));
        if (FAILED(hr) || !uia) {
            hr = CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(uia.GetAddressOf()));
        }
        if (FAILED(hr) || !uia) return false;

        ComPtr<IUIAutomation2> uia2;
        if (SUCCEEDED(uia.As(&uia2)) && uia2) {
            uia2->put_ConnectionTimeout(100);
            uia2->put_TransactionTimeout(150);
        }
        uia->get_RawViewWalker(rawWalker.GetAddressOf());
        return true;
    }

    ~UiaThreadContext() {
        rawWalker.Reset();
        uia.Reset();
        if (comOwned) {
            CoUninitialize();
        }
    }
};

struct Utf16DecodedChar {
    uint32_t cp = 0;
    size_t u16Pos = 0;
    size_t u16Len = 1;
};

std::vector<Utf16DecodedChar> decodeWideWithPositions(const wchar_t* w, size_t n, std::vector<uint32_t>& outCps) {
    std::vector<Utf16DecodedChar> chars;
    chars.reserve(n);
    outCps.clear();
    outCps.reserve(n);
    for (size_t i = 0; i < n; ) {
        const uint16_t u0 = static_cast<uint16_t>(w[i]);
        uint32_t cp = u0;
        size_t len = 1;
        if (u0 >= 0xD800 && u0 <= 0xDBFF && i + 1 < n) {
            const uint16_t u1 = static_cast<uint16_t>(w[i + 1]);
            if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
                cp = 0x10000u + ((static_cast<uint32_t>(u0 - 0xD800) << 10) | static_cast<uint32_t>(u1 - 0xDC00));
                len = 2;
            }
        }
        chars.push_back({ cp, i, len });
        outCps.push_back(cp);
        i += len;
    }
    return chars;
}

HWND findDeepestChildAtScreenPoint(HWND root, POINT ptScreen) {
    HWND cur = root;
    for (int depth = 0; depth < 16 && cur; ++depth) {
        POINT ptClient = ptScreen;
        if (!ScreenToClient(cur, &ptClient)) break;
        HWND child = ChildWindowFromPointEx(
            cur, ptClient, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
        if (!child || child == cur) break;
        cur = child;
    }
    return cur;
}

bool isBrowserClassNeedingAxWake(HWND hRoot, HWND hChild) {
    wchar_t cls[96]{};
    auto check = [&](HWND h) {
        if (!h || GetClassNameW(h, cls, static_cast<int>(std::size(cls))) <= 0) return false;
        return wcscmp(cls, L"Chrome_WidgetWin_1") == 0 ||
               wcscmp(cls, L"Chrome_RenderWidgetHostHWND") == 0 ||
               wcscmp(cls, L"MozillaWindowClass") == 0;
    };
    return check(hChild) || check(hRoot);
}

// Thread-safe 64-entry cache of browser PIDs whose renderer accessibility tree has already been
// poked asynchronously via `AccessibleObjectFromWindow(OBJID_CLIENT)`. Avoids redundant MSAA wake
// messages on already-awake pages while allowing a single re-poke after 30s if a renderer restarted.
bool tryClaimBrowserAxWakeSlot(DWORD pid, uint64_t nowTickMs) {
    if (pid == 0) return false;
    struct WokenEntry {
        DWORD pid = 0;
        uint64_t tickMs = 0;
    };
    static std::mutex sMu;
    static std::array<WokenEntry, 64> sEntries{};
    constexpr uint64_t kRewakeCooldownMs = 30000ULL;

    std::lock_guard<std::mutex> lk(sMu);
    size_t victimIdx = 0;
    uint64_t oldestTick = UINT64_MAX;
    for (size_t i = 0; i < sEntries.size(); ++i) {
        if (sEntries[i].pid == pid) {
            if (nowTickMs >= sEntries[i].tickMs && (nowTickMs - sEntries[i].tickMs) < kRewakeCooldownMs) {
                return false;
            }
            sEntries[i].tickMs = nowTickMs;
            return true;
        }
        if (sEntries[i].pid == 0) {
            victimIdx = i;
            oldestTick = 0;
        } else if (sEntries[i].tickMs < oldestTick) {
            oldestTick = sEntries[i].tickMs;
            victimIdx = i;
        }
    }
    sEntries[victimIdx] = { pid, nowTickMs };
    return true;
}

bool extractRowRectsFromSafeArray(SAFEARRAY* psa, std::vector<RectI>& outRows) {
    outRows.clear();
    if (!psa || SafeArrayGetDim(psa) != 1) return false;
    LONG lb = 0, ub = -1;
    if (FAILED(SafeArrayGetLBound(psa, 1, &lb)) || FAILED(SafeArrayGetUBound(psa, 1, &ub))) return false;
    const LONG count = ub - lb + 1;
    if (count < 4) return false;

    double* vals = nullptr;
    if (FAILED(SafeArrayAccessData(psa, reinterpret_cast<void**>(&vals))) || !vals) return false;

    std::vector<RectI> rects;
    for (LONG i = 0; i + 3 < count; i += 4) {
        const double x = vals[i], y = vals[i + 1], w = vals[i + 2], h = vals[i + 3];
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h)) continue;
        if (w <= 0.5 || h <= 0.5) continue;
        const int l = static_cast<int>(std::floor(x));
        const int t = static_cast<int>(std::floor(y));
        const int r = std::max(l + 1, static_cast<int>(std::ceil(x + w)));
        const int b = std::max(t + 1, static_cast<int>(std::ceil(y + h)));
        rects.push_back({ l, t, r, b });
    }
    SafeArrayUnaccessData(psa);
    if (rects.empty()) return false;

    // Group raw rectangles into distinct visual Y-rows so inline superscripts/subscripts
    // (e.g. "Ca2+", "neurons47") stay merged on one row while soft-wrapped lines separate cleanly.
    for (const auto& r : rects) {
        bool merged = false;
        for (auto& row : outRows) {
            const int minH = std::max(4, std::min(row.height(), r.height()));
            const int ovY = std::min(row.bottom, r.bottom) - std::max(row.top, r.top);
            const int cyDiff2 = std::abs((row.top + row.bottom) - (r.top + r.bottom));
            if (ovY * 100 >= minH * 35 || cyDiff2 <= std::max(10, minH)) {
                row.left = std::min(row.left, r.left);
                row.top = std::min(row.top, r.top);
                row.right = std::max(row.right, r.right);
                row.bottom = std::max(row.bottom, r.bottom);
                merged = true;
                break;
            }
        }
        if (!merged) outRows.push_back(r);
    }
    std::sort(outRows.begin(), outRows.end(), [](const RectI& a, const RectI& b) {
        if (a.top != b.top) return a.top < b.top;
        return a.left < b.left;
    });
    return !outRows.empty();
}

bool pickRowRectForCursorY(const std::vector<RectI>& rows, int cursorY, RectI& outRect) {
    outRect = {};
    if (rows.empty()) return false;
    if (rows.size() == 1) {
        outRect = rows[0];
        return true;
    }
    int bestIdx = -1;
    int bestDy = 1000000;
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        const auto& r = rows[static_cast<size_t>(i)];
        const int dy = (cursorY < r.top) ? (r.top - cursorY) : (cursorY > r.bottom ? (cursorY - r.bottom) : 0);
        if (dy < bestDy) {
            bestDy = dy;
            bestIdx = i;
        }
    }
    outRect = rows[static_cast<size_t>(std::max(0, bestIdx))];
    return !outRect.empty();
}

bool tryUiaTextPatternPickup(UiaThreadContext& ctx,
                             HWND hRoot,
                             HWND hChild,
                             int cursorX,
                             int cursorY,
                             uint32_t dpi,
                             const WordExistsFn& isKnownWord,
                             const OcrPickupOptions& opts,
                             std::chrono::steady_clock::time_point t0,
                             bool& outSawAwakeDomNode,
                             OcrHit& outHit) {
    outSawAwakeDomNode = false;
    auto isCancelled = [&]() -> bool {
        return opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire);
    };
    if (isCancelled()) return false;

    const POINT pt{ cursorX, cursorY };
    HWND targetHwnd = hChild ? hChild : hRoot;
    ComPtr<IUIAutomationElement> elem;
    UIA_HWND elemHwnd = nullptr;
    if (FAILED(ctx.uia->ElementFromPoint(pt, elem.GetAddressOf())) || !elem) {
        if (!targetHwnd || FAILED(ctx.uia->ElementFromHandle(targetHwnd, elem.GetAddressOf())) || !elem) {
            return false;
        }
        elemHwnd = reinterpret_cast<UIA_HWND>(targetHwnd);
    } else if (SUCCEEDED(elem->get_CurrentNativeWindowHandle(&elemHwnd)) && elemHwnd) {
        HWND nh = reinterpret_cast<HWND>(elemHwnd);
        HWND nhRoot = GetAncestor(nh, GA_ROOT);
        if (!nhRoot) nhRoot = nh;
        if (platform::win32::isHoverDictOverlayWindow(nh) ||
            platform::win32::isHoverDictOverlayWindow(nhRoot) ||
            (hRoot && nhRoot != hRoot)) {
            elem.Reset();
            elemHwnd = nullptr;
            if (!targetHwnd || FAILED(ctx.uia->ElementFromHandle(targetHwnd, elem.GetAddressOf())) || !elem) {
                return false;
            }
            elemHwnd = reinterpret_cast<UIA_HWND>(targetHwnd);
        }
    }

    CONTROLTYPEID ctrlType = 0;
    if (SUCCEEDED(elem->get_CurrentControlType(&ctrlType))) {
        if (elemHwnd == nullptr &&
            (ctrlType == UIA_ImageControlTypeId || ctrlType == UIA_CustomControlTypeId)) {
            outSawAwakeDomNode = true;
        }
        // Fast-skip non-text chrome and image nodes before walking 32 parent levels.
        if (ctrlType == UIA_ImageControlTypeId ||
            ctrlType == UIA_ScrollBarControlTypeId ||
            ctrlType == UIA_TitleBarControlTypeId ||
            ctrlType == UIA_ThumbControlTypeId ||
            ctrlType == UIA_SeparatorControlTypeId) {
            return false;
        }
    }

    auto isInteractiveControlType = [](CONTROLTYPEID ct) {
        return ct == UIA_ButtonControlTypeId || ct == UIA_MenuItemControlTypeId ||
               ct == UIA_TabItemControlTypeId || ct == UIA_CheckBoxControlTypeId ||
               ct == UIA_RadioButtonControlTypeId || ct == UIA_SplitButtonControlTypeId;
    };
    auto isConciseControlLabel = [](IUIAutomationElement* e) -> bool {
        if (!e) return false;
        ScopedBstr nm;
        if (FAILED(e->get_CurrentName(&nm.b)) || nm.len() == 0) return true;
        const std::string u8 = wideToUtf8(std::wstring(nm.b, nm.len()));
        if (u8.size() > 64) return false;
        int words = 0;
        bool inW = false;
        for (unsigned char c : u8) {
            if (c == '.' || c == '?' || c == '!' || c == ';') return false;
            if (c <= ' ') inW = false;
            else if (!inW) { inW = true; ++words; }
        }
        return words <= 6;
    };

    bool isStandaloneUiControl = false;
    ComPtr<IUIAutomationTextPattern> textPat;
    ComPtr<IUIAutomationElement> cur = elem;
    for (int depth = 0; depth < 32 && cur; ++depth) {
        if (isCancelled()) return false;
        CONTROLTYPEID curType = 0;
        const bool hasType = SUCCEEDED(cur->get_CurrentControlType(&curType));
        if (depth <= 2 && hasType && isInteractiveControlType(curType) && isConciseControlLabel(cur.Get())) {
            isStandaloneUiControl = true;
        }
        ComPtr<IUIAutomationTextPattern> candPat;
        if (SUCCEEDED(cur->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(candPat.GetAddressOf()))) && candPat) {
            textPat = std::move(candPat);
            if (hasType && (curType == UIA_DocumentControlTypeId || curType == UIA_EditControlTypeId)) {
                break;
            }
        }
        if (!ctx.rawWalker) break;
        ComPtr<IUIAutomationElement> parent;
        if (FAILED(ctx.rawWalker->GetParentElement(cur.Get(), parent.GetAddressOf())) || !parent) break;
        UIA_HWND ph = nullptr;
        if (SUCCEEDED(parent->get_CurrentNativeWindowHandle(&ph)) && ph) {
            HWND pRoot = GetAncestor(reinterpret_cast<HWND>(ph), GA_ROOT);
            if (pRoot && hRoot && pRoot != hRoot) break;
        }
        cur = std::move(parent);
    }
    if (!textPat) return false;

    ComPtr<IUIAutomationTextRange> ptRange;
    if (FAILED(textPat->RangeFromPoint(pt, ptRange.GetAddressOf())) || !ptRange) return false;

    // Collapse ptRange to a clean 0-length anchor at its Start endpoint
    ptRange->MoveEndpointByRange(TextPatternRangeEndpoint_End, ptRange.Get(), TextPatternRangeEndpoint_Start);

    ComPtr<IUIAutomationTextRange> winRange;
    if (FAILED(ptRange->Clone(winRange.GetAddressOf())) || !winRange) return false;
    int movedBack = 0, movedFwd = 0;
    winRange->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character, -260, &movedBack);
    winRange->MoveEndpointByUnit(TextPatternRangeEndpoint_End, TextUnit_Character, 260, &movedFwd);

    ScopedBstr bstrWin;
    if (FAILED(winRange->GetText(640, &bstrWin.b)) || bstrWin.len() == 0) return false;
    outSawAwakeDomNode = true;

    ComPtr<IUIAutomationTextRange> prefixRange;
    if (FAILED(winRange->Clone(prefixRange.GetAddressOf())) || !prefixRange) return false;
    if (FAILED(prefixRange->MoveEndpointByRange(
            TextPatternRangeEndpoint_End, ptRange.Get(), TextPatternRangeEndpoint_Start))) {
        return false;
    }
    ScopedBstr bstrPre;
    if (FAILED(prefixRange->GetText(640, &bstrPre.b))) return false;
    const size_t targetU16 = std::min<size_t>(bstrPre.len(), bstrWin.len());

    std::vector<uint32_t> cps;
    const auto chars = decodeWideWithPositions(bstrWin.b, bstrWin.len(), cps);
    if (chars.empty()) return false;

    size_t pointCpIdx = chars.size();
    for (size_t i = 0; i < chars.size(); ++i) {
        if (targetU16 >= chars[i].u16Pos && targetU16 < chars[i].u16Pos + chars[i].u16Len) {
            pointCpIdx = i;
            break;
        }
    }
    if (pointCpIdx >= chars.size()) pointCpIdx = chars.size() - 1;

    auto sliceExpectedWide = [&](size_t cpStart, size_t cpEnd) -> std::wstring {
        if (cpStart >= cpEnd || cpEnd > chars.size()) return {};
        const size_t u0 = chars[cpStart].u16Pos;
        const size_t u1 = chars[cpEnd - 1].u16Pos + chars[cpEnd - 1].u16Len;
        return std::wstring(bstrWin.b + u0, u1 - u0);
    };

    auto countGraphemeUnits = [&](size_t fromIdx, size_t toIdx) -> int {
        if (fromIdx == toIdx) return 0;
        const size_t lo = std::min(fromIdx, toIdx);
        const size_t hi = std::min(chars.size(), std::max(fromIdx, toIdx));
        int count = 0;
        for (size_t i = lo; i < hi; ++i) {
            if (!isUnicodeCombiningMarkCp(cps[i])) ++count;
        }
        return (toIdx >= fromIdx) ? count : -count;
    };

    size_t boundQueryCount = 0;
    const auto tQuery0 = std::chrono::steady_clock::now();
    bool hasLastBase = false;
    size_t lastBaseCp = 0;
    ComPtr<IUIAutomationTextRange> lastBaseRange;

    auto queryRowRects = [&](size_t cpStart, size_t cpEnd, std::vector<RectI>& outRows) -> bool {
        outRows.clear();
        if (isCancelled() || cpStart >= cpEnd || cpEnd > chars.size()) return false;
        // Always allow initial disambiguation + primary wordRect queries; cap optional
        // neighbor-box & line-wrap repair UIA IPCs to 35ms of query time (excluding cold
        // ElementFromPoint/GetText startup) so sluggish hosts never stall hovers or starve splits.
        if (boundQueryCount >= 3) {
            const double elapsedMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - tQuery0).count();
            if (elapsedMs > 35.0) return false;
        }
        ++boundQueryCount;
        const std::wstring expected = sliceExpectedWide(cpStart, cpEnd);
        const int graphemeDelta = countGraphemeUnits(pointCpIdx, cpStart);
        const int graphemeLen = std::max(1, countGraphemeUnits(cpStart, cpEnd));
        const int cpDelta = static_cast<int>(cpStart) - static_cast<int>(pointCpIdx);
        const int cpLen = static_cast<int>(cpEnd - cpStart);

        auto buildFromBase = [&](IUIAutomationTextRange* baseRng, int delta, int lenUnits,
                                 ComPtr<IUIAutomationTextRange>& outRng, std::wstring& outGot) -> bool {
            outRng.Reset();
            if (!baseRng || FAILED(baseRng->Clone(outRng.GetAddressOf())) || !outRng) return false;
            outRng->MoveEndpointByRange(TextPatternRangeEndpoint_End, outRng.Get(), TextPatternRangeEndpoint_Start);
            int mv = 0;
            if (delta < 0) {
                outRng->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character, delta, &mv);
                outRng->MoveEndpointByRange(TextPatternRangeEndpoint_End, outRng.Get(), TextPatternRangeEndpoint_Start);
            } else if (delta > 0) {
                outRng->MoveEndpointByUnit(TextPatternRangeEndpoint_End, TextUnit_Character, delta, &mv);
                outRng->MoveEndpointByRange(TextPatternRangeEndpoint_Start, outRng.Get(), TextPatternRangeEndpoint_End);
            }
            outRng->MoveEndpointByUnit(TextPatternRangeEndpoint_End, TextUnit_Character, std::max(1, lenUnits), &mv);
            ScopedBstr bChk;
            if (SUCCEEDED(outRng->GetText(128, &bChk.b)) && bChk.b) {
                outGot.assign(bChk.b, bChk.len());
            } else {
                outGot.clear();
            }
            return true;
        };

        ComPtr<IUIAutomationTextRange> subRange;
        std::wstring got;
        bool matchedExpected = false;

        // Fast path 0: prefix/subspan anchored on the last matched range (O(1) zero-drift binary search!)
        if (hasLastBase && lastBaseRange && cpStart == lastBaseCp) {
            if (buildFromBase(lastBaseRange.Get(), 0, graphemeLen, subRange, got) &&
                (expected.empty() || got == expected)) {
                matchedExpected = true;
            } else if (cpLen != graphemeLen &&
                       buildFromBase(lastBaseRange.Get(), 0, cpLen, subRange, got) &&
                       got == expected) {
                matchedExpected = true;
            }
        }

        // Fast path 1: distant multi-char tokens (e.g. surrounding sentence line-wrap repair)
        // jump straight to directional FindText instead of burning 12 character-move nudges across spans.
        auto tryDirectionalFindText = [&]() -> bool {
            if (expected.empty()) return false;
            ComPtr<IUIAutomationTextRange> searchBox;
            if (FAILED(ptRange->Clone(searchBox.GetAddressOf())) || !searchBox) return false;
            int mv0 = 0, mv1 = 0;
            const int rad = std::max(28, std::abs(cpDelta) + cpLen + 28);
            if (cpDelta < 0) {
                searchBox->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character, -rad, &mv0);
                searchBox->MoveEndpointByUnit(TextPatternRangeEndpoint_End, TextUnit_Character, std::max(6, cpLen + 4), &mv1);
            } else {
                searchBox->MoveEndpointByUnit(TextPatternRangeEndpoint_Start, TextUnit_Character, -6, &mv0);
                searchBox->MoveEndpointByUnit(TextPatternRangeEndpoint_End, TextUnit_Character, rad, &mv1);
            }
            ScopedBstr bExp;
            bExp.b = SysAllocStringLen(expected.data(), static_cast<UINT>(expected.size()));
            ComPtr<IUIAutomationTextRange> foundRng;
            if (bExp.b &&
                SUCCEEDED(searchBox->FindText(bExp.b, cpDelta < 0 ? TRUE : FALSE, FALSE, foundRng.GetAddressOf())) &&
                foundRng) {
                subRange = std::move(foundRng);
                return true;
            }
            return false;
        };

        if (!matchedExpected && std::abs(cpDelta) > 16 && expected.size() >= 3) {
            matchedExpected = tryDirectionalFindText();
        }

        if (!matchedExpected) {
            if (!buildFromBase(ptRange.Get(), graphemeDelta, graphemeLen, subRange, got)) return false;
            matchedExpected = expected.empty() || got == expected;
            if (!matchedExpected && (cpDelta != graphemeDelta || cpLen != graphemeLen)) {
                ComPtr<IUIAutomationTextRange> cand;
                std::wstring candTxt;
                if (buildFromBase(ptRange.Get(), cpDelta, cpLen, cand, candTxt) && candTxt == expected) {
                    subRange = std::move(cand);
                    matchedExpected = true;
                }
            }
            if (!matchedExpected) {
                static constexpr int kNudges[] = { -1, 1, -2, 2, -3, 3 };
                for (int nd : kNudges) {
                    ComPtr<IUIAutomationTextRange> cand;
                    std::wstring candTxt;
                    if (buildFromBase(ptRange.Get(), graphemeDelta + nd, graphemeLen, cand, candTxt) && candTxt == expected) {
                        subRange = std::move(cand);
                        matchedExpected = true;
                        break;
                    }
                    if (cpLen != graphemeLen &&
                        buildFromBase(ptRange.Get(), cpDelta + nd, cpLen, cand, candTxt) && candTxt == expected) {
                        subRange = std::move(cand);
                        matchedExpected = true;
                        break;
                    }
                }
            }
            if (!matchedExpected) {
                matchedExpected = tryDirectionalFindText();
            }
        }
        if (!matchedExpected || !subRange) return false;

        lastBaseCp = cpStart;
        lastBaseRange = subRange;
        hasLastBase = true;

        ScopedSafeArray sa;
        if (FAILED(subRange->GetBoundingRectangles(&sa.psa)) || !sa.psa) return false;
        return extractRowRectsFromSafeArray(sa.psa, outRows);
    };
    auto queryBounds = [&](size_t cpStart, size_t cpEnd, RectI& outRect) -> bool {
        std::vector<RectI> rows;
        return queryRowRects(cpStart, cpEnd, rows) && pickRowRectForCursorY(rows, cursorY, outRect);
    };

    outHit = resolveSelectableTextHit(cps, pointCpIdx, cursorX, cursorY, dpi, isKnownWord, opts, queryBounds, queryRowRects);
    if (outHit.found && isStandaloneUiControl) {
        outHit.hasSentenceContext = false;
        outHit.sentence.clear();
        outHit.sentenceLines.clear();
        outHit.paragraphContext.clear();
        outHit.hoveredLine.clear();
        outHit.spatialLinesContext.clear();
        outHit.wordOffsetInSentence = std::string::npos;
        outHit.wordLenInSentence = 0;
        outHit.wordOffsetInParagraph = std::string::npos;
        outHit.wordLenInParagraph = 0;
        outHit.wordOffsetInLine = std::string::npos;
        outHit.wordLenInLine = 0;
    }
    return outHit.found;
}

// Fast (<0.5ms) fallback for classic Win32 "Edit" / RichEdit HWNDs when UIA TextPattern bounding boxes are unavailable.
bool tryWin32EditPickup(HWND hEdit,
                        int cursorX,
                        int cursorY,
                        uint32_t dpi,
                        const WordExistsFn& isKnownWord,
                        const OcrPickupOptions& opts,
                        OcrHit& outHit) {
    if (!hEdit || !IsWindow(hEdit)) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hEdit, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    const bool isClassicEdit = (_wcsicmp(cls, L"Edit") == 0);
    const bool isRichEdit = !isClassicEdit && (wcsstr(cls, L"RichEdit") != nullptr || wcsstr(cls, L"RICHEDIT") != nullptr);
    if (!isClassicEdit && !isRichEdit) return false;

    POINT ptClient{ cursorX, cursorY };
    if (!ScreenToClient(hEdit, &ptClient)) return false;
    RECT rcClient{};
    if (!GetClientRect(hEdit, &rcClient) || !PtInRect(&rcClient, ptClient)) return false;

    DWORD_PTR lenRes = 0;
    if (!SendMessageTimeoutW(hEdit, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG, 60, &lenRes)) return false;
    const size_t totalLen = static_cast<size_t>(lenRes);
    if (totalLen == 0 || totalLen > 65536) return false;

    DWORD_PTR chRes = 0;
    if (isRichEdit) {
        POINTL ptl{ ptClient.x, ptClient.y };
        if (!SendMessageTimeoutW(hEdit, EM_CHARFROMPOS, 0, reinterpret_cast<LPARAM>(&ptl), SMTO_ABORTIFHUNG, 60, &chRes)) {
            return false;
        }
    } else {
        const LPARAM packed = MAKELPARAM(ptClient.x, ptClient.y);
        if (!SendMessageTimeoutW(hEdit, EM_CHARFROMPOS, 0, packed, SMTO_ABORTIFHUNG, 60, &chRes)) {
            return false;
        }
        chRes = LOWORD(chRes);
    }
    const size_t hitU16 = static_cast<size_t>(chRes);
    if (hitU16 > totalLen) return false;

    std::wstring buf(totalLen + 2, L'\0');
    if (isRichEdit) {
        // RichEdit EM_CHARFROMPOS / EM_POSFROMCHAR use internal character offsets where paragraph
        // breaks are single '\r' (not '\r\n'); EM_GETTEXTEX with GT_DEFAULT preserves 1-to-1 offsets.
        GETTEXTEX gt{};
        gt.cb = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
        gt.flags = GT_DEFAULT;
        gt.codepage = 1200; // UTF-16LE
        DWORD_PTR copied = 0;
        if (!SendMessageTimeoutW(hEdit, EM_GETTEXTEX, reinterpret_cast<WPARAM>(&gt),
                                 reinterpret_cast<LPARAM>(buf.data()), SMTO_ABORTIFHUNG, 80, &copied) ||
            copied == 0) {
            return false;
        }
        buf.resize(static_cast<size_t>(copied));
    } else {
        DWORD_PTR copied = 0;
        if (!SendMessageTimeoutW(hEdit, WM_GETTEXT, static_cast<WPARAM>(buf.size()),
                                 reinterpret_cast<LPARAM>(buf.data()), SMTO_ABORTIFHUNG, 80, &copied) ||
            copied == 0) {
            return false;
        }
        buf.resize(static_cast<size_t>(copied));
    }
    if (hitU16 > buf.size()) return false;

    const size_t winU16Start = (hitU16 > 260) ? (hitU16 - 260) : 0;
    const size_t winU16End = std::min(buf.size(), hitU16 + 260);
    if (winU16Start >= winU16End) return false;

    std::vector<uint32_t> cps;
    const auto chars = decodeWideWithPositions(buf.data() + winU16Start, winU16End - winU16Start, cps);
    if (chars.empty()) return false;

    const size_t relHitU16 = std::min(hitU16 - winU16Start, winU16End - winU16Start);
    size_t targetCpIdx = chars.size() - 1;
    for (size_t i = 0; i < chars.size(); ++i) {
        if (relHitU16 >= chars[i].u16Pos && relHitU16 < chars[i].u16Pos + chars[i].u16Len) {
            targetCpIdx = i;
            break;
        }
    }

    DWORD_PTR fontRes = 0;
    SendMessageTimeoutW(hEdit, WM_GETFONT, 0, 0, SMTO_ABORTIFHUNG, 40, &fontRes);
    HFONT hFont = reinterpret_cast<HFONT>(fontRes);
    HDC hdc = GetDC(hEdit);
    if (!hdc) return false;
    HGDIOBJ oldFont = hFont ? SelectObject(hdc, hFont) : nullptr;
    TEXTMETRICW tm{};
    GetTextMetricsW(hdc, &tm);
    const int lineH = std::max<int>(10, tm.tmHeight);

    auto queryPosOfU16 = [&](size_t absU16, POINT& outPt) -> bool {
        if (absU16 >= buf.size()) return false;
        if (isRichEdit) {
            POINTL ptl{};
            DWORD_PTR ok = 0;
            if (!SendMessageTimeoutW(hEdit, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&ptl),
                                     static_cast<LPARAM>(absU16), SMTO_ABORTIFHUNG, 40, &ok)) {
                return false;
            }
            outPt = { ptl.x, ptl.y };
            return true;
        }
        DWORD_PTR posPacked = 0;
        if (!SendMessageTimeoutW(hEdit, EM_POSFROMCHAR, static_cast<WPARAM>(absU16), 0,
                                 SMTO_ABORTIFHUNG, 40, &posPacked) ||
            posPacked == static_cast<DWORD_PTR>(-1)) {
            return false;
        }
        outPt = { static_cast<int>( static_cast<short>(LOWORD(posPacked)) ),
                  static_cast<int>( static_cast<short>(HIWORD(posPacked)) ) };
        return true;
    };

    auto queryBounds = [&](size_t cpStart, size_t cpEnd, RectI& outRect) -> bool {
        outRect = {};
        if (cpStart >= cpEnd || cpEnd > chars.size()) return false;
        bool any = false;
        for (size_t i = cpStart; i < cpEnd; ++i) {
            const size_t abs0 = winU16Start + chars[i].u16Pos;
            const size_t len16 = chars[i].u16Len;
            POINT p0{};
            if (!queryPosOfU16(abs0, p0)) continue;
            SIZE sz{};
            if (!GetTextExtentPoint32W(hdc, buf.data() + abs0, static_cast<int>(len16), &sz) || sz.cx <= 0) {
                sz.cx = std::max(4, lineH / 2);
            }
            POINT tl{ p0.x, p0.y };
            POINT br{ p0.x + sz.cx, p0.y + lineH };
            ClientToScreen(hEdit, &tl);
            ClientToScreen(hEdit, &br);
            RectI r{ tl.x, tl.y, std::max(tl.x + 1, br.x), std::max(tl.y + 1, br.y) };
            if (!any) {
                outRect = r;
                any = true;
            } else if (std::abs(((r.top + r.bottom) / 2) - cursorY) <= lineH) {
                outRect.left = std::min(outRect.left, r.left);
                outRect.top = std::min(outRect.top, r.top);
                outRect.right = std::max(outRect.right, r.right);
                outRect.bottom = std::max(outRect.bottom, r.bottom);
            }
        }
        return any && !outRect.empty();
    };

    outHit = resolveSelectableTextHit(cps, targetCpIdx, cursorX, cursorY, dpi, isKnownWord, opts, queryBounds);
    if (oldFont) SelectObject(hdc, oldFont);
    ReleaseDC(hEdit, hdc);
    return outHit.found;
}

bool isNonGameRichUiRootClass(const wchar_t* cls) {
    if (!cls || !*cls) return false;
    return wcscmp(cls, L"Chrome_WidgetWin_1") == 0 ||
           wcscmp(cls, L"MozillaWindowClass") == 0 ||
           wcscmp(cls, L"ApplicationFrameWindow") == 0 ||
           wcsncmp(cls, L"HwndWrapper[", 12) == 0 ||
           wcsncmp(cls, L"WinUIDesktop", 12) == 0 ||
           wcsncmp(cls, L"Qt", 2) == 0;
}

} // namespace

OcrHit tryUiaWordPickupAtPoint(int cursorX,
                               int cursorY,
                               uint32_t dpi,
                               const WordExistsFn& isKnownWord,
                               const OcrPickupOptions& opts,
                               uintptr_t expectedRootHwnd) {
    auto t0 = std::chrono::steady_clock::now();
    OcrHit hit;
    if (opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire)) return hit;

    const POINT pt{ cursorX, cursorY };
    HWND hRoot = platform::win32::findTargetRootWindowAtPoint(pt);
    if (!hRoot) return hit;
    if (expectedRootHwnd != 0 && reinterpret_cast<uintptr_t>(hRoot) != expectedRootHwnd) {
        return hit;
    }

    wchar_t rootCls[96]{};
    GetClassNameW(hRoot, rootCls, static_cast<int>(std::size(rootCls)));
    // Fast-skip 3D game engines & cross-UIPI elevated windows so we never send synchronous
    // WM_GETOBJECT / UIA IPC into game render threads or hit 150ms cross-integrity timeouts.
    if (platform::win32::isKnownGameEngineWindowClass(rootCls)) {
        return hit;
    }
    if (!platform::win32::isCurrentProcessElevated() &&
        !platform::win32::hasCurrentProcessUiAccess() &&
        platform::win32::isWindowProcessElevated(hRoot)) {
        return hit;
    }

    HWND hChild = findDeepestChildAtScreenPoint(hRoot, pt);
    if (hChild == hRoot &&
        platform::win32::isOpaqueFullscreenForegroundApp(hRoot) &&
        !isNonGameRichUiRootClass(rootCls) &&
        GetMenu(hRoot) == nullptr &&
        (GetWindowLongPtrW(hRoot, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME)) == 0) {
        return hit;
    }

    thread_local UiaThreadContext sUiaCtx;
    if (sUiaCtx.ensure()) {
        bool sawAwakeDomNode = false;
        if (tryUiaTextPatternPickup(sUiaCtx, hRoot, hChild, cursorX, cursorY, dpi,
                                    isKnownWord, opts, t0, sawAwakeDomNode, hit)) {
            hit.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            return hit;
        }
        // Zero-sleep browser AX wake: when Chromium/Firefox saw an unpopulated render widget (not an
        // already-awake DOM image/canvas/margin) and this PID has not been woken yet, send OBJID_CLIENT
        // once to wake its AX tree asynchronously and return immediately so pixel OCR handles this hover
        // with 0ms delay while subsequent hovers hit the warm AX tree in <2ms.
        if (!sawAwakeDomNode && isBrowserClassNeedingAxWake(hRoot, hChild) &&
            !(opts.cancelFlag && opts.cancelFlag->load(std::memory_order_acquire))) {
            HWND wakeHwnd = hChild ? hChild : hRoot;
            DWORD browserPid = 0;
            GetWindowThreadProcessId(wakeHwnd, &browserPid);
            if (tryClaimBrowserAxWakeSlot(browserPid, GetTickCount64())) {
                IAccessible* pAcc = nullptr;
                if (SUCCEEDED(AccessibleObjectFromWindow(wakeHwnd, OBJID_CLIENT,
                                                         IID_IAccessible, reinterpret_cast<void**>(&pAcc))) && pAcc) {
                    pAcc->Release();
                }
            }
            return OcrHit{};
        }
    }

    if (tryWin32EditPickup(hChild ? hChild : hRoot, cursorX, cursorY, dpi, isKnownWord, opts, hit)) {
        hit.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        return hit;
    }

    return OcrHit{};
}

} // namespace hoverdict
