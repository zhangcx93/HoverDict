#include "test_harness.h"

#include "audio/audio_codec.h"
#include "common/config.h"
#include "common/key_codes.h"
#include "common/types.h"
#include "input/hotkey_monitor.h"
#include "input/touchpad_gesture.h"
#include "platform/platform.h"
#include "ui/speaker_controller.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

using namespace hoverdict;

namespace {

KeyEvent keyDown(int kc) { return { kc, true }; }
KeyEvent keyUp(int kc)   { return { kc, false }; }
MouseEvent mouseMove(PointI pt) { return { MouseEventKind::Move, MouseButton::None, pt, 0 }; }
MouseEvent mouseDown(MouseButton btn, PointI pt) { return { MouseEventKind::ButtonDown, btn, pt, 0 }; }
MouseEvent mouseUp(MouseButton btn, PointI pt)   { return { MouseEventKind::ButtonUp, btn, pt, 0 }; }
MouseEvent mouseWheel(PointI pt, int delta)      { return { MouseEventKind::Wheel, MouseButton::None, pt, delta }; }

struct HotkeyTestHarness {
    uint64_t nowMs = 1000;
    uint32_t dpi = 96;
    std::array<bool, 256> physDown{};
    PointI cursor{ 500, 400 };
    bool timerActive = false;
    int timerSetCount = 0;
    bool dismissTimerActive = false;
    uint32_t lastDismissDelayMs = 0;
    bool cursorVisible = true;
    bool fullscreenGameActive = false;
    bool cursorCenterWarp = false;
    bool snipActive = false;
    std::vector<HookEvent> events;
    std::vector<int> replayedButtons;
    HotkeyMonitor::TestHooks hooks{};
    HotkeyMonitor hm;

    HotkeyTestHarness(const HotkeyTestHarness&) = delete;
    HotkeyTestHarness& operator=(const HotkeyTestHarness&) = delete;

    explicit HotkeyTestHarness(const AppConfig& cfg = AppConfig{}) {
        hooks.ctx = this;
        hooks.nowTickMs = [](void* c) -> uint64_t { return static_cast<HotkeyTestHarness*>(c)->nowMs; };
        hooks.isVkPhysicallyDown = [](void* c, int vk) -> bool {
            return (vk >= 0 && vk < 256) ? static_cast<HotkeyTestHarness*>(c)->physDown[static_cast<size_t>(vk)] : false;
        };
        hooks.getCursorPos = [](void* c) -> PointI { return static_cast<HotkeyTestHarness*>(c)->cursor; };
        hooks.postEvent = [](void* c, const HookEvent& ev) {
            static_cast<HotkeyTestHarness*>(c)->events.push_back(ev);
        };
        hooks.setHoldTimer = [](void* c, uint32_t) {
            auto* self = static_cast<HotkeyTestHarness*>(c);
            self->timerActive = true;
            ++self->timerSetCount;
        };
        hooks.killHoldTimer = [](void* c) { static_cast<HotkeyTestHarness*>(c)->timerActive = false; };
        hooks.setDismissTimer = [](void* c, uint32_t ms) {
            auto* self = static_cast<HotkeyTestHarness*>(c);
            self->dismissTimerActive = true;
            self->lastDismissDelayMs = ms;
        };
        hooks.killDismissTimer = [](void* c) { static_cast<HotkeyTestHarness*>(c)->dismissTimerActive = false; };
        hooks.getDpiAtPoint = [](void* c, PointI) -> uint32_t { return static_cast<HotkeyTestHarness*>(c)->dpi; };
        hooks.replayMouseClick = [](void* c, int vk) {
            static_cast<HotkeyTestHarness*>(c)->replayedButtons.push_back(vk);
        };
        hooks.isCursorVisible = [](void* c) -> bool { return static_cast<HotkeyTestHarness*>(c)->cursorVisible; };
        hooks.isFullscreenGameActive = [](void* c) -> bool { return static_cast<HotkeyTestHarness*>(c)->fullscreenGameActive; };
        hooks.isCursorCenterWarp = [](void* c, PointI) -> bool { return static_cast<HotkeyTestHarness*>(c)->cursorCenterWarp; };
        hooks.isSnipActive = [](void* c) -> bool { return static_cast<HotkeyTestHarness*>(c)->snipActive; };
        hm.attachTestHooks(&hooks, cfg);
    }

    void pressChord() {
        hm.feedKeyForTest(keyDown(KeyCode::LControl)); physDown[KeyCode::Control] = true; nowMs += 10;
        hm.feedKeyForTest(keyDown(KeyCode::LShift));   physDown[KeyCode::Shift] = true;   nowMs += 10;
        hm.feedKeyForTest(keyDown(KeyCode::LAlt));     physDown[KeyCode::Alt] = true;
    }

    void releaseChord() {
        physDown[KeyCode::Alt] = false;     hm.feedKeyForTest(keyUp(KeyCode::LAlt));     nowMs += 10;
        physDown[KeyCode::Shift] = false;   hm.feedKeyForTest(keyUp(KeyCode::LShift));   nowMs += 10;
        physDown[KeyCode::Control] = false; hm.feedKeyForTest(keyUp(KeyCode::LControl));
    }

    int countKind(HookEventKind kind) const {
        int n = 0;
        for (const auto& e : events) {
            if (e.kind == kind) ++n;
        }
        return n;
    }

    void clear() {
        events.clear();
        replayedButtons.clear();
    }
};

} // namespace

void testHotkeyChordStateMachine() {
    // 1. Idle middle-click & mouse side buttons must not poison contaminated_
    {
        HotkeyTestHarness h;
        h.hm.feedMouseForTest(mouseDown(MouseButton::Middle, h.cursor)); h.nowMs += 40;
        h.hm.feedMouseForTest(mouseUp(MouseButton::Middle, h.cursor));   h.nowMs += 500;
        h.hm.feedMouseForTest(mouseDown(MouseButton::X1, h.cursor));     h.nowMs += 40;
        h.hm.feedMouseForTest(mouseUp(MouseButton::X1, h.cursor));       h.nowMs += 10000;

        h.pressChord();
        EXPECT_TRUE(h.timerActive);
        EXPECT_EQ(h.countKind(HookEventKind::Prefetch), 1);
        h.nowMs += 200; h.hm.fireHoldTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Trigger), 1);
        h.releaseChord();
    }

    // 2. Missed KEYUP of non-target key (Super+L lock screen) must not block subsequent chord
    {
        HotkeyTestHarness h;
        h.hm.feedKeyForTest(keyDown(KeyCode::Super)); h.physDown[KeyCode::Super] = true; h.nowMs += 15;
        h.hm.feedKeyForTest(keyDown('L'));            h.physDown['L'] = true;
        h.physDown[KeyCode::Super] = false; h.physDown['L'] = false; h.nowMs += 60000;

        h.pressChord();
        EXPECT_TRUE(h.timerActive);
        EXPECT_EQ(h.countKind(HookEventKind::Prefetch), 1);
        h.nowMs += 200; h.hm.fireHoldTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Trigger), 1);
        h.releaseChord();
    }

    // 3. Missed KEYUP of target modifier itself self-heals on next press
    {
        HotkeyTestHarness h;
        h.pressChord(); h.nowMs += 200; h.hm.fireHoldTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Trigger), 1);

        h.physDown[KeyCode::Alt] = false;   h.hm.feedKeyForTest(keyUp(KeyCode::LAlt));
        h.physDown[KeyCode::Shift] = false; h.hm.feedKeyForTest(keyUp(KeyCode::LShift));
        h.physDown[KeyCode::Control] = false; // Intentionally drop LControl KEYUP
        h.nowMs += 5000; h.clear();

        h.physDown[KeyCode::Control] = true; h.hm.feedKeyForTest(keyDown(KeyCode::LControl)); h.nowMs += 10;
        h.physDown[KeyCode::Shift] = true;   h.hm.feedKeyForTest(keyDown(KeyCode::LShift));   h.nowMs += 10;
        h.physDown[KeyCode::Alt] = true;     h.hm.feedKeyForTest(keyDown(KeyCode::LAlt));
        EXPECT_TRUE(h.timerActive);
        EXPECT_EQ(h.countKind(HookEventKind::Prefetch), 1);
        h.nowMs += 200; h.hm.fireHoldTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Trigger), 1);
        h.releaseChord();
    }

    // 4. Genuine Ctrl+C and Ctrl+MiddleClick contaminate single-key Ctrl hold until full release
    {
        AppConfig cfg;
        cfg.shortcutVks = { KeyCode::Control };
        HotkeyTestHarness h(cfg);
        h.hm.feedKeyForTest(keyDown(KeyCode::LControl)); h.physDown[KeyCode::Control] = true; h.nowMs += 40;
        h.hm.feedKeyForTest(keyDown('C'));               h.physDown['C'] = true;              h.nowMs += 40;
        h.physDown['C'] = false; h.hm.feedKeyForTest(keyUp('C'));
        EXPECT_FALSE(h.timerActive);
        h.nowMs += 300; h.hm.feedKeyForTest(keyDown(KeyCode::LControl));
        EXPECT_FALSE(h.timerActive);

        h.physDown[KeyCode::Control] = false; h.hm.feedKeyForTest(keyUp(KeyCode::LControl)); h.nowMs += 100;
        h.hm.feedKeyForTest(keyDown(KeyCode::LControl)); h.physDown[KeyCode::Control] = true;
        EXPECT_TRUE(h.timerActive);
        h.hm.feedMouseForTest(mouseDown(MouseButton::Middle, h.cursor));
        EXPECT_FALSE(h.timerActive);
        h.physDown[KeyCode::Control] = false; h.hm.feedKeyForTest(keyUp(KeyCode::LControl));

        h.nowMs += 50;
        h.hm.feedKeyForTest(keyDown(KeyCode::LControl)); h.physDown[KeyCode::Control] = true;
        EXPECT_TRUE(h.timerActive);
        h.nowMs += 200; h.hm.fireHoldTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Trigger), 1);
    }

    // 5. Auxiliary/IME/vendor keys never poison chord state
    {
        HotkeyTestHarness h;
        for (int vk : { KeyCode::VendorMax, KeyCode::Packet, KeyCode::ProcessKey }) {
            h.hm.feedKeyForTest(keyDown(vk));
        }
        h.nowMs += 50;
        h.pressChord();
        EXPECT_TRUE(h.timerActive);
        h.nowMs += 200; h.hm.fireHoldTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Trigger), 1);
        h.releaseChord();
    }

    // 6. Cursor glides >64px while starting chord -> cancels prefetch, restarts hold timer, triggers at settled point
    {
        HotkeyTestHarness h;
        h.cursor = { 400, 400 };
        h.pressChord();
        EXPECT_EQ(h.countKind(HookEventKind::Prefetch), 1);
        const int setsBeforeMove = h.timerSetCount;

        h.nowMs += 40; h.cursor = { 500, 400 };
        h.hm.feedMouseForTest(mouseMove(h.cursor));
        EXPECT_EQ(h.countKind(HookEventKind::CancelPrefetch), 1);
        EXPECT_TRUE(h.timerActive && h.timerSetCount > setsBeforeMove);

        h.nowMs += 200; h.hm.fireHoldTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Trigger), 1);
        EXPECT_EQ(h.events.back().point.x, 500);
        EXPECT_EQ(h.events.back().point.y, 400);
        h.releaseChord();
    }

    // 7. Paired L/R modifier tracking + replacement popup generation bump
    {
        HotkeyTestHarness h;
        h.hm.feedKeyForTest(keyDown(KeyCode::LControl)); h.physDown[KeyCode::Control] = true;
        h.hm.feedKeyForTest(keyDown(KeyCode::LShift));   h.physDown[KeyCode::Shift] = true;
        h.hm.feedKeyForTest(keyDown(KeyCode::RShift));
        h.hm.feedKeyForTest(keyUp(KeyCode::RShift));
        h.hm.feedKeyForTest(keyDown(KeyCode::LAlt));     h.physDown[KeyCode::Alt] = true;
        EXPECT_TRUE(h.timerActive);
        h.nowMs += 200; h.hm.fireHoldTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Trigger), 1);
        h.releaseChord();

        h.hm.updatePopupState(true, { 100, 100, 300, 250 }, { 120, 80, 180, 100 }, true);
        h.hm.feedMouseForTest(mouseMove({ 800, 800 }));
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 1);
        h.hm.updatePopupState(true, { 400, 400, 600, 550 }, { 420, 380, 480, 400 }, true);
        h.hm.feedMouseForTest(mouseMove({ 10, 10 }));
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 2);
    }
}

void testRegionDragAndPopupDismissPolicy() {
    // 1. Box intention heuristic table across 96 DPI & 144 DPI
    struct BoxCase { RectI rect; uint32_t dpi; uint64_t durMs; bool expected; };
    const BoxCase kBoxCases[] = {
        { { 100, 100, 100, 100 }, 96,  60, false },
        { { 100, 100, 114, 108 }, 96,  80, false },
        { { 100, 100, 260, 112 }, 96, 150, false },
        { { 100, 100, 114, 240 }, 96, 150, false },
        { { 100, 100, 150, 125 }, 96,  55, false },
        { { 100, 100, 240, 124 }, 96, 200, true  },
        { { 100, 100, 520, 280 }, 96, 350, true  },
        { { 100, 100, 420, 210 }, 96,  55, true  },
        { {   0,   0,  45,  24 }, 144, 200, false },
        { {   0,   0, 120,  36 }, 144, 200, true  },
    };
    for (const auto& bc : kBoxCases) {
        EXPECT_EQ(HotkeyStateMachine::isIntentionalCropBox(bc.rect, bc.dpi, bc.durMs), bc.expected);
    }

    // 2. XButton2 short click & horizontal swipe table: swallows raw hook, zero commit, replays XButton2
    const PointI kReplayTargets[] = { { 407, 303 }, { 540, 306 } };
    for (const PointI& endPt : kReplayTargets) {
        HotkeyTestHarness h;
        EXPECT_TRUE(h.hm.feedMouseForTest(mouseDown(MouseButton::X2, { 400, 300 })));
        h.nowMs += 35;
        h.hm.feedMouseForTest(mouseMove(endPt));
        h.nowMs += 35;
        EXPECT_TRUE(h.hm.feedMouseForTest(mouseUp(MouseButton::X2, endPt)));
        EXPECT_EQ(h.countKind(HookEventKind::RegionCommit), 0);
        EXPECT_EQ(h.replayedButtons, std::vector<int>{ KeyCode::XButton2 });
        EXPECT_FALSE(h.timerActive);
    }

    // 3. Negative-monitor instant Mouse5 box commit (90ms < 500ms holdMs) + Escape drag cancel + Alt+Right drag
    {
        AppConfig cfg; cfg.holdMs = 500;
        HotkeyTestHarness h(cfg);
        EXPECT_TRUE(h.hm.feedMouseForTest(mouseDown(MouseButton::X2, { -800, 200 })));
        h.nowMs += 45; h.hm.feedMouseForTest(mouseMove({ -420, 360 }));
        EXPECT_EQ(h.countKind(HookEventKind::RegionUpdate), 1);
        h.nowMs += 45; EXPECT_TRUE(h.hm.feedMouseForTest(mouseUp(MouseButton::X2, { -420, 360 })));
        EXPECT_TRUE(h.replayedButtons.empty() && !h.timerActive);
        EXPECT_EQ(h.countKind(HookEventKind::RegionCommit), 1);
        const RectI r = h.events.back().rect;
        EXPECT_TRUE(r.left == -800 && r.top == 200 && r.right == -420 && r.bottom == 360);

        h.clear();
        h.hm.feedMouseForTest(mouseDown(MouseButton::X2, { 100, 100 }));
        h.nowMs += 50; h.hm.feedMouseForTest(mouseMove({ 400, 260 }));
        EXPECT_TRUE(h.hm.feedKeyForTest(keyDown(KeyCode::Escape)));
        EXPECT_EQ(h.countKind(HookEventKind::RegionCancel), 1);
        h.hm.feedMouseForTest(mouseUp(MouseButton::X2, { 400, 260 }));
        EXPECT_TRUE(h.countKind(HookEventKind::RegionCommit) == 0 && h.replayedButtons.empty());
    }
    {
        AppConfig cfg; cfg.paragraphDragVks = { KeyCode::Alt, KeyCode::RButton };
        HotkeyTestHarness h(cfg);
        EXPECT_FALSE(h.hm.feedMouseForTest(mouseDown(MouseButton::Right, { 200, 200 })));
        EXPECT_FALSE(h.hm.feedMouseForTest(mouseUp(MouseButton::Right,   { 200, 200 })));
        h.physDown[KeyCode::Alt] = true; h.hm.feedKeyForTest(keyDown(KeyCode::LAlt));
        EXPECT_TRUE(h.hm.feedMouseForTest(mouseDown(MouseButton::Right, { 200, 200 })));
        h.nowMs += 80; h.hm.feedMouseForTest(mouseMove({ 520, 340 }));
        h.nowMs += 80; EXPECT_TRUE(h.hm.feedMouseForTest(mouseUp(MouseButton::Right, { 520, 340 })));
        EXPECT_TRUE(h.countKind(HookEventKind::RegionCommit) == 1 && h.replayedButtons.empty());
    }

    // 4. Ctrl+Shift+Q snip preemption + auto-repeat suppression, and Alt+LButton drag/replay/bare-LButton guard
    {
        AppConfig cfg;
        cfg.shortcutVks = { KeyCode::Control, KeyCode::Shift };
        cfg.paragraphShortcutVks = { KeyCode::Control, KeyCode::Shift, 'Q' };
        HotkeyTestHarness h(cfg);
        h.physDown[KeyCode::Control] = true; h.hm.feedKeyForTest(keyDown(KeyCode::LControl)); h.nowMs += 15;
        h.physDown[KeyCode::Shift] = true;   h.hm.feedKeyForTest(keyDown(KeyCode::LShift));   h.nowMs += 15;
        EXPECT_TRUE(h.timerActive);
        h.physDown['Q'] = true;
        EXPECT_TRUE(h.hm.feedKeyForTest(keyDown('Q')));
        EXPECT_FALSE(h.timerActive);
        EXPECT_EQ(h.countKind(HookEventKind::SnipStart), 1);
        h.nowMs += 30;
        EXPECT_TRUE(h.hm.feedKeyForTest(keyDown('Q'))); // Auto-repeat swallowed without second SnipStart
        EXPECT_EQ(h.countKind(HookEventKind::SnipStart), 1);
        h.physDown['Q'] = false;
        EXPECT_TRUE(h.hm.feedKeyForTest(keyUp('Q')));
    }
    {
        AppConfig cfg;
        cfg.shortcutVks = { KeyCode::Alt };
        cfg.paragraphDragVks = { KeyCode::Alt, KeyCode::LButton };
        HotkeyTestHarness h(cfg);
        EXPECT_FALSE(h.hm.feedMouseForTest(mouseDown(MouseButton::Left, { 100, 100 })));
        EXPECT_FALSE(h.hm.feedMouseForTest(mouseUp(MouseButton::Left,   { 100, 100 })));

        h.physDown[KeyCode::Alt] = true; h.hm.feedKeyForTest(keyDown(KeyCode::LAlt));
        EXPECT_TRUE(h.timerActive);
        h.nowMs += 40; EXPECT_TRUE(h.hm.feedMouseForTest(mouseDown(MouseButton::Left, { 100, 100 })));
        EXPECT_FALSE(h.timerActive);
        h.nowMs += 120; h.hm.feedMouseForTest(mouseMove({ 340, 220 }));
        EXPECT_TRUE(h.hm.feedMouseForTest(mouseUp(MouseButton::Left, { 340, 220 })));
        EXPECT_EQ(h.countKind(HookEventKind::RegionCommit), 1);

        h.nowMs += 100; EXPECT_TRUE(h.hm.feedMouseForTest(mouseDown(MouseButton::Left, { 200, 200 })));
        h.nowMs += 30;  EXPECT_TRUE(h.hm.feedMouseForTest(mouseUp(MouseButton::Left,   { 203, 202 })));
        EXPECT_EQ(h.replayedButtons, std::vector<int>{ KeyCode::LButton });

        AppConfig bareLeft; bareLeft.paragraphDragVks = { KeyCode::LButton };
        EXPECT_EQ(HotkeyStateMachine::buildHookConfig(bareLeft).paraDragBtnVk, static_cast<uint8_t>(0));
    }

    // 5. requireEnterBeforeAutoLeave + pinned popup dismiss lock & wheel routing
    {
        HotkeyTestHarness h;
        const RectI draggedBox{ 200, 200, 700, 440 };
        RectI cardRect{ 712, 200, 1108, 320 };
        h.hm.updatePopupState(true, cardRect, draggedBox, true, false, /*requireEnterBeforeAutoLeave=*/true);
        for (PointI p : { PointI{ 700, 440 }, PointI{ 50, 900 }, PointI{ 1600, 50 } }) {
            h.hm.feedMouseForTest(mouseMove(p));
        }
        cardRect.bottom = 460;
        h.hm.updatePopupState(true, cardRect, draggedBox, false, false, true);
        h.hm.feedMouseForTest(mouseMove({ 100, 100 }));
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 0);

        h.hm.feedMouseForTest(mouseMove({ 850, 280 }));  // Enter card
        h.hm.feedMouseForTest(mouseMove({ 1140, 280 })); // Within 44px grace
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 0);
        h.hm.feedMouseForTest(mouseMove({ 500, 280 }));  // Leave card -> AutoLeave
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 1);
        EXPECT_EQ(h.events.back().dismissReason, DismissReason::AutoLeave);

        h.hm.updatePopupState(true, cardRect, draggedBox, true, false, true);
        h.hm.feedMouseForTest(mouseDown(MouseButton::Left, { 50, 50 }));
        EXPECT_EQ(h.events.back().dismissReason, DismissReason::ClickOutside);
        h.hm.updatePopupState(true, cardRect, draggedBox, true, false, true);
        h.hm.feedKeyForTest(keyDown(KeyCode::Escape));
        EXPECT_EQ(h.events.back().dismissReason, DismissReason::Escape);

        // Pinned lock + wheel routing inside vs outside
        h.clear();
        const RectI pinCard{ 400, 200, 796, 460 }, wordRect{ 420, 170, 500, 192 };
        h.hm.updatePopupState(true, pinCard, wordRect, true, true, false);
        h.hm.feedMouseForTest(mouseMove({ 50, 50 }));
        h.hm.feedMouseForTest(mouseDown(MouseButton::Left, { 50, 50 }));
        h.hm.feedKeyForTest(keyDown(KeyCode::Escape));
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 0);
        EXPECT_TRUE(h.hm.feedMouseForTest(mouseWheel({ 500, 300 }, -120)));
        EXPECT_EQ(h.countKind(HookEventKind::Wheel), 1);
        EXPECT_FALSE(h.hm.feedMouseForTest(mouseWheel({ 50, 50 }, -120)));

        h.hm.updatePopupState(true, pinCard, wordRect, false, false, false);
        h.hm.feedMouseForTest(mouseMove({ 50, 50 }));
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 1);

        // Post-collapse / in-card shrink safe corridor: clicking Collapse inside an expanded card
        // and shrinking cardRect above the cursor must NOT auto-dismiss on rest/jitter or while moving
        // back into the shrunk card, yet still auto-dismiss when moving further away.
        h.clear();
        const RectI expandedCard{ 400, 200, 796, 560 };
        const RectI collapsedCard{ 400, 200, 796, 360 };
        const PointI collapseBtnPt{ 750, 535 };
        h.hm.updatePopupState(true, expandedCard, wordRect, true, false, false);
        h.hm.feedMouseForTest(mouseMove(collapseBtnPt));
        h.hm.feedMouseForTest(mouseDown(MouseButton::Left, collapseBtnPt));
        h.hm.feedMouseForTest(MouseEvent{ MouseEventKind::ButtonUp, MouseButton::Left, collapseBtnPt, 0 });
        // Card collapses back to 200..360 while cursor remains at y=535 (175px below collapsedCard.bottom!)
        h.hm.updatePopupState(true, collapsedCard, wordRect, false, false, false);
        h.hm.feedMouseForTest(mouseMove({ 754, 542 })); // Hand jitter outside shrunk card -> stays open!
        h.hm.feedMouseForTest(mouseMove({ 745, 460 })); // Moving upward toward shrunk card -> ratchets inward!
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 0);
        h.hm.feedMouseForTest(mouseMove({ 720, 320 })); // Re-enters shrunk card -> clears post-shrink bridge
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 0);
        h.hm.feedMouseForTest(mouseMove({ 720, 480 })); // Now leaving shrunk card normally (> 360+44) dismisses!
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 1);
        EXPECT_EQ(h.events.back().dismissReason, DismissReason::AutoLeave);

        // Moving further away directly after collapsing (without returning to card) also auto-dismisses cleanly
        h.clear();
        h.hm.updatePopupState(true, expandedCard, wordRect, true, false, false);
        h.hm.feedMouseForTest(mouseDown(MouseButton::Left, collapseBtnPt));
        h.hm.feedMouseForTest(MouseEvent{ MouseEventKind::ButtonUp, MouseButton::Left, collapseBtnPt, 0 });
        h.hm.updatePopupState(true, collapsedCard, wordRect, false, false, false);
        h.hm.feedMouseForTest(mouseMove({ 750, 590 })); // > 535 + 44 away from both card and collapse click
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 1);
    }

    // 6. Sentence TTS auto-leave hold + 1000ms grace transitions (11a..11f)
    {
        HotkeyTestHarness h;
        const RectI card{ 400, 200, 796, 460 }, word{ 420, 170, 500, 192 };
        const PointI inPt{ 520, 300 }, out1{ 50, 50 }, out2{ 75, 65 };
        auto armTtsGraceOutside = [&]() {
            h.clear();
            h.cursor = inPt;
            h.hm.updatePopupState(true, card, word, true, false, false, /*ttsHoldAutoLeave=*/true);
            h.cursor = out1;
            h.hm.feedMouseForTest(mouseMove(out1));
            EXPECT_TRUE(h.countKind(HookEventKind::Dismiss) == 0 && !h.dismissTimerActive);
            h.hm.updatePopupState(true, card, word, false, false, false, /*ttsHoldAutoLeave=*/false);
            EXPECT_TRUE(h.dismissTimerActive && h.lastDismissDelayMs == HotkeyStateMachine::kTtsAutoLeaveDelayMs);
        };

        // 11a: Outside nudge during 1s grace stays open; timer fire dismisses with AutoLeave
        armTtsGraceOutside();
        h.cursor = out2; h.hm.feedMouseForTest(mouseMove(out2));
        EXPECT_TRUE(h.countKind(HookEventKind::Dismiss) == 0 && h.dismissTimerActive);
        h.hm.fireDismissTimerForTest();
        EXPECT_TRUE(!h.dismissTimerActive && h.countKind(HookEventKind::Dismiss) == 1);
        EXPECT_EQ(h.events.back().dismissReason, DismissReason::AutoLeave);

        // 11b: Returning inside during 1s grace cancels timer; subsequent leave dismisses immediately
        armTtsGraceOutside();
        h.cursor = inPt; h.hm.feedMouseForTest(mouseMove(inPt));
        EXPECT_FALSE(h.dismissTimerActive);
        h.hm.fireDismissTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 0);
        h.cursor = out1; h.hm.feedMouseForTest(mouseMove(out1));
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 1);

        // 11c: Returning inside BEFORE TTS ends arms no timer when TTS finishes
        h.clear(); h.cursor = inPt;
        h.hm.updatePopupState(true, card, word, true, false, false, true);
        h.cursor = out1; h.hm.feedMouseForTest(mouseMove(out1));
        h.cursor = inPt; h.hm.feedMouseForTest(mouseMove(inPt));
        h.hm.updatePopupState(true, card, word, false, false, false, false);
        EXPECT_TRUE(!h.dismissTimerActive && h.countKind(HookEventKind::Dismiss) == 0);

        // 11d: ClickOutside & Escape dismiss immediately even while TTS hold is active
        h.clear(); h.hm.updatePopupState(true, card, word, true, false, false, true);
        h.hm.feedMouseForTest(mouseDown(MouseButton::Left, out1));
        EXPECT_EQ(h.events.back().dismissReason, DismissReason::ClickOutside);
        h.hm.updatePopupState(true, card, word, true, false, false, true);
        h.hm.feedKeyForTest(keyDown(KeyCode::Escape));
        EXPECT_EQ(h.events.back().dismissReason, DismissReason::Escape);

        // 11e & 11f: Pinning or replacing with a new popup during 1s grace cancels old timer
        armTtsGraceOutside();
        h.hm.updatePopupState(true, card, word, false, /*pinned=*/true, false, false);
        EXPECT_FALSE(h.dismissTimerActive);
        armTtsGraceOutside();
        h.hm.updatePopupState(true, card, word, /*isNewShow=*/true, false, false, false);
        EXPECT_FALSE(h.dismissTimerActive);
        h.hm.fireDismissTimerForTest();
        EXPECT_EQ(h.countKind(HookEventKind::Dismiss), 0);
    }
}

void testStandbyHookPredicatesAndSnapshotStore() {
    // 1. PopupSnapshotStore seqlock & geometry-frame wakeup suppression
    PopupSnapshotStore store;
    PopupSnapshot snap{};
    EXPECT_TRUE(store.readLockFree(snap));
    EXPECT_TRUE(!snap.visible && !snap.pinned && snap.showGeneration == 0);

    const RectI card1{ 100, 100, 420, 260 }, cardGrow{ 100, 100, 420, 340 }, word1{ 120, 80, 180, 96 };
    EXPECT_TRUE(store.update(true, card1, word1, true, false, false));
    EXPECT_TRUE(store.readLockFree(snap) && snap.visible && !snap.pinned && snap.showGeneration == 1);
    EXPECT_FALSE(store.update(true, cardGrow, word1, false, false, false)); // Geometry-only animation frame
    EXPECT_TRUE(store.readLockFree(snap) && snap.cardRect.bottom == 340 && snap.showGeneration == 1);
    EXPECT_TRUE(store.update(true, cardGrow, word1, false, true, false));   // Pin toggle
    EXPECT_TRUE(store.readLockFree(snap) && snap.pinned);
    EXPECT_TRUE(store.update(true, cardGrow, word1, false, false, false, true)); // TTS hold on
    EXPECT_FALSE(store.update(true, cardGrow, word1, false, false, false, true));
    EXPECT_TRUE(store.update(false, {}, {}, false, true, false, true));     // Hide clears pinned & ttsHold
    EXPECT_TRUE(store.readLockFree(snap) && !snap.visible && !snap.pinned && !snap.ttsHoldAutoLeave);
    EXPECT_FALSE(store.update(false, {}, {}, false, false, false));

    // 2. 7-row HotkeyStateMachine standby predicate truth table
    AppConfig kbOnly;
    kbOnly.enabled = true;
    kbOnly.shortcutVks = { KeyCode::Control, KeyCode::Shift, 'D' };
    kbOnly.paragraphTranslateEnabled = false;
    kbOnly.paragraphDragVks.clear();
    kbOnly.autoDismissOnLeave = true;

    AppConfig holdAlt = kbOnly;     holdAlt.shortcutVks = { KeyCode::Alt };
    AppConfig noAutoLeave = kbOnly; noAutoLeave.autoDismissOnLeave = false;
    AppConfig mouseDrag = kbOnly;   mouseDrag.paragraphTranslateEnabled = true; mouseDrag.paragraphDragVks = { KeyCode::XButton2 };
    AppConfig paused = mouseDrag;   paused.enabled = false;

    PopupSnapshot hidden{}, visUnpinned{}, visPinned{};
    visUnpinned.visible = true;
    visPinned.visible = true; visPinned.pinned = true;

    struct Row {
        AppConfig cfg;
        bool pressAlt;
        PopupSnapshot snap;
        bool wantEnabled;
        bool wantMouseTrig;
        bool wantHook;
        bool wantMove;
    };
    const Row kRows[7] = {
        { kbOnly,      false, hidden,      true,  false, false, false },
        { kbOnly,      false, visUnpinned, true,  false, true,  true  },
        { kbOnly,      false, visPinned,   true,  false, true,  false },
        { holdAlt,     true,  hidden,      true,  false, true,  true  },
        { noAutoLeave, false, visUnpinned, true,  false, true,  false },
        { mouseDrag,   false, hidden,      true,  true,  true,  false },
        { paused,      false, visUnpinned, false, false, false, false },
    };

    HotkeyOps noopOps{};
    noopOps.nowTickMs = [](void*) -> uint64_t { return 1000ULL; };
    noopOps.isVkPhysicallyDown = [](void*, int vk) -> bool {
        return vk != KeyCode::LButton && vk != KeyCode::RButton;
    };

    for (const auto& row : kRows) {
        HotkeyStateMachine sm;
        sm.reset(HotkeyStateMachine::buildHookConfig(row.cfg), true);
        if (row.pressAlt) sm.handleKey(keyDown(KeyCode::LAlt), noopOps);
        EXPECT_EQ(sm.isEnabled(), row.wantEnabled);
        EXPECT_EQ(sm.hasMouseTriggerConfigured(), row.wantMouseTrig);
        EXPECT_EQ(sm.needsMouseHook(row.snap), row.wantHook);
        EXPECT_EQ(sm.needsMouseMoveTracking(row.snap), row.wantMove);
        if (row.pressAlt) {
            sm.handleKey(keyUp(KeyCode::LAlt), noopOps);
            EXPECT_TRUE(!sm.isHoldPending() && !sm.needsMouseHook(row.snap) && !sm.needsMouseMoveTracking(row.snap));
        }
    }

    // 2b. Modifier-gated mouse drag & mouse chord keep WH_MOUSE_LL unhooked while modifier is up
    {
        AppConfig modDrag = kbOnly;
        modDrag.paragraphTranslateEnabled = true;
        modDrag.paragraphDragVks = { KeyCode::Alt, KeyCode::LButton };
        HotkeyStateMachine dSm;
        dSm.reset(HotkeyStateMachine::buildHookConfig(modDrag), true);
        EXPECT_TRUE(dSm.hasMouseTriggerConfigured());
        EXPECT_TRUE(!dSm.needsMouseHook(hidden) && !dSm.needsMouseMoveTracking(hidden));

        dSm.handleKey(keyDown(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(dSm.needsMouseHook(hidden) && !dSm.needsMouseMoveTracking(hidden));
        EXPECT_TRUE(dSm.handleMouse(mouseDown(MouseButton::Left, { 300, 300 }), noopOps));
        EXPECT_TRUE(dSm.isRegionDragActive() && dSm.needsMouseHook(hidden) && dSm.needsMouseMoveTracking(hidden));
        EXPECT_TRUE(dSm.handleMouse(mouseUp(MouseButton::Left, { 380, 360 }), noopOps));
        dSm.handleKey(keyUp(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(!dSm.isRegionDragActive() && !dSm.needsMouseHook(hidden) && !dSm.needsMouseMoveTracking(hidden));

        AppConfig modMouseLookup = kbOnly;
        modMouseLookup.shortcutVks = { KeyCode::Alt, KeyCode::XButton1 };
        HotkeyStateMachine lSm;
        lSm.reset(HotkeyStateMachine::buildHookConfig(modMouseLookup), true);
        EXPECT_FALSE(lSm.needsMouseHook(hidden));
        lSm.handleKey(keyDown(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(lSm.needsMouseHook(hidden));
        lSm.handleKey(keyUp(KeyCode::LAlt), noopOps);
        EXPECT_FALSE(lSm.needsMouseHook(hidden));
    }

    // 3. Game-mode invariants: visible-cursor gating, Alt+Grave multi-pickup, pre-held Alt+F8, Mouse5 unhook, center-warp immunity & Snip Esc
    {
        AppConfig altGraveCfg;
        altGraveCfg.shortcutVks = { KeyCode::Alt, KeyCode::Grave };
        altGraveCfg.captionShortcutVks = { KeyCode::Control, KeyCode::Shift, KeyCode::F1 + 6 };
        HotkeyTestHarness gh(altGraveCfg);
        gh.fullscreenGameActive = true;
        gh.cursorVisible = false;

        // Hidden game cursor suppresses lookup trigger & key swallowing, while CaptionToggle still works
        EXPECT_FALSE(gh.hm.feedKeyForTest(keyDown(KeyCode::LAlt)));
        gh.physDown[KeyCode::Alt] = true; gh.nowMs += 20;
        EXPECT_FALSE(gh.hm.feedKeyForTest(keyDown(KeyCode::Grave)));
        EXPECT_FALSE(gh.hm.feedKeyForTest(keyUp(KeyCode::Grave)));
        EXPECT_EQ(gh.countKind(HookEventKind::Trigger), 0);

        // Once game reveals cursor (e.g. holding Left Alt in Genshin), tapping ` fires 0ms multi-word pickups
        // while keeping Left Alt passed through to the game untouched
        gh.cursorVisible = true; gh.nowMs += 30;
        EXPECT_TRUE(gh.hm.feedKeyForTest(keyDown(KeyCode::Grave)));
        EXPECT_EQ(gh.countKind(HookEventKind::Trigger), 1);
        EXPECT_TRUE(gh.hm.feedKeyForTest(keyUp(KeyCode::Grave)));
        gh.nowMs += 50;
        EXPECT_TRUE(gh.hm.feedKeyForTest(keyDown(KeyCode::Grave)));
        EXPECT_EQ(gh.countKind(HookEventKind::Trigger), 2);
        EXPECT_TRUE(gh.hm.feedKeyForTest(keyUp(KeyCode::Grave)));
        gh.physDown[KeyCode::Alt] = false;
        EXPECT_FALSE(gh.hm.feedKeyForTest(keyUp(KeyCode::LAlt)));

        // Pre-held game keys (Tab scoreboard / F1 ability overlay) do not block Alt + `
        gh.clear();
        gh.physDown[KeyCode::Tab] = true; gh.hm.feedKeyForTest(keyDown(KeyCode::Tab)); gh.nowMs += 30;
        gh.physDown[KeyCode::Alt] = true; EXPECT_FALSE(gh.hm.feedKeyForTest(keyDown(KeyCode::LAlt))); gh.nowMs += 20;
        EXPECT_TRUE(gh.hm.feedKeyForTest(keyDown(KeyCode::Grave)));
        EXPECT_EQ(gh.countKind(HookEventKind::Trigger), 1);
        EXPECT_TRUE(gh.hm.feedKeyForTest(keyUp(KeyCode::Grave)));
        gh.physDown[KeyCode::Alt] = false; gh.hm.feedKeyForTest(keyUp(KeyCode::LAlt));
        gh.physDown[KeyCode::Tab] = false; gh.hm.feedKeyForTest(keyUp(KeyCode::Tab));

        // Pre-held Left Alt cursor-unlock + F8 works in fullscreen games, but Alt+F8 stays untouched on desktop
        AppConfig f8Cfg;
        f8Cfg.shortcutVks = { KeyCode::F8 };
        HotkeyTestHarness f8h(f8Cfg);
        f8h.fullscreenGameActive = false; f8h.cursorVisible = true;
        f8h.physDown[KeyCode::Alt] = true; f8h.hm.feedKeyForTest(keyDown(KeyCode::LAlt)); f8h.nowMs += 20;
        EXPECT_FALSE(f8h.hm.feedKeyForTest(keyDown(KeyCode::F8)));
        f8h.hm.feedKeyForTest(keyUp(KeyCode::F8));
        EXPECT_EQ(f8h.countKind(HookEventKind::Trigger), 0);

        f8h.fullscreenGameActive = true; f8h.nowMs += 30;
        EXPECT_TRUE(f8h.hm.feedKeyForTest(keyDown(KeyCode::F8)));
        EXPECT_EQ(f8h.countKind(HookEventKind::Trigger), 1);
        EXPECT_TRUE(f8h.hm.feedKeyForTest(keyUp(KeyCode::F8)));
        f8h.physDown[KeyCode::Alt] = false; f8h.hm.feedKeyForTest(keyUp(KeyCode::LAlt));

        // Bare Mouse5 drag auto-suspends & unhooks WH_MOUSE_LL in fullscreen games
        HotkeyStateMachine mSm;
        mSm.reset(HotkeyStateMachine::buildHookConfig(mouseDrag), true);
        HotkeyOps gameOps = noopOps;
        gameOps.isFullscreenGameActive = [](void*) -> bool { return true; };
        gameOps.isCursorVisible = [](void*) -> bool { return true; };
        EXPECT_FALSE(mSm.needsMouseHook(hidden, &gameOps));
        EXPECT_FALSE(mSm.handleMouse(mouseDown(MouseButton::X2, { 400, 400 }), gameOps));

        // Center-warp & hidden-cursor AutoLeave immunity + non-activating Snip Mode Esc cancel
        f8h.clear();
        f8h.hm.updatePopupState(true, { 200, 200, 420, 340 }, { 220, 180, 280, 198 }, true, false, false);
        f8h.cursorVisible = false;
        f8h.hm.feedMouseForTest(mouseMove({ 960, 540 }));
        EXPECT_EQ(f8h.countKind(HookEventKind::Dismiss), 0);
        f8h.cursorVisible = true; f8h.cursorCenterWarp = true;
        f8h.hm.feedMouseForTest(mouseMove({ 960, 540 }));
        EXPECT_EQ(f8h.countKind(HookEventKind::Dismiss), 0);
        f8h.cursorCenterWarp = false;
        f8h.hm.feedMouseForTest(mouseMove({ 960, 540 }));
        EXPECT_EQ(f8h.countKind(HookEventKind::Dismiss), 1);

        f8h.snipActive = true;
        EXPECT_TRUE(f8h.hm.feedKeyForTest(keyDown(KeyCode::Escape)));
        EXPECT_EQ(f8h.countKind(HookEventKind::RegionCancel), 1);

        // Single-key Hold Alt must NOT arm when pressed from 3D mouselook (hidden cursor) to unlock
        // Genshin's cursor, while Ctrl+Shift+Q Snip Mode works even with Left Alt pre-held in game
        AppConfig bareAltCfg;
        bareAltCfg.shortcutVks = { KeyCode::Alt };
        HotkeyTestHarness bah(bareAltCfg);
        bah.fullscreenGameActive = true; bah.cursorVisible = false;
        bah.physDown[KeyCode::Alt] = true;
        EXPECT_FALSE(bah.hm.feedKeyForTest(keyDown(KeyCode::LAlt)));
        EXPECT_FALSE(bah.timerActive);
        bah.cursorVisible = true; bah.nowMs += 220;
        bah.hm.fireHoldTimerForTest();
        EXPECT_EQ(bah.countKind(HookEventKind::Trigger), 0);
        // Pressing Ctrl+Shift+Q while Left Alt is still held in fullscreen game fires SnipStart
        bah.physDown[KeyCode::Control] = true; bah.hm.feedKeyForTest(keyDown(KeyCode::LControl));
        bah.physDown[KeyCode::Shift] = true;   bah.hm.feedKeyForTest(keyDown(KeyCode::LShift));
        bah.physDown['Q'] = true;
        EXPECT_TRUE(bah.hm.feedKeyForTest(keyDown('Q')));
        EXPECT_EQ(bah.countKind(HookEventKind::SnipStart), 1);
    }

    // 4. Demand-gated key/mouse tap predicates, stuck-mouse-VK release order, paired Escape swallow & pre-held mouse guard
    {
        AppConfig optCfg;
        optCfg.enabled = true; optCfg.shortcutVks = { KeyCode::Alt };
        optCfg.paragraphTranslateEnabled = true; optCfg.paragraphDragVks = { KeyCode::Alt, KeyCode::LButton };
        optCfg.paragraphShortcutVks = { KeyCode::Alt, KeyCode::Shift, 'Q' };
        optCfg.captionShortcutVks = { KeyCode::Control, KeyCode::Shift, KeyCode::F7 };

        HotkeyStateMachine sm;
        sm.reset(HotkeyStateMachine::buildHookConfig(optCfg), true);
        EXPECT_TRUE(!sm.hasActiveState() && !sm.needsKeyDownUpTap(hidden, false) && sm.needsKeyDownUpTap(hidden, true));
        EXPECT_TRUE(sm.needsKeyDownUpTap(visUnpinned, false) && !sm.needsKeyDownUpTap(visPinned, false));
        EXPECT_TRUE(sm.needsMouseHook(visUnpinned) && sm.needsMouseButtonTapMac(visUnpinned));
        EXPECT_TRUE(sm.needsMouseHook(visPinned) && !sm.needsMouseButtonTapMac(visPinned));

        sm.handleKey(keyDown(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(sm.hasActiveState() && sm.needsKeyDownUpTap(hidden, false) && sm.needsMouseButtonTapMac(visPinned));
        sm.handleKey(keyUp(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(!sm.hasActiveState() && !sm.needsKeyDownUpTap(hidden, false) && !sm.needsMouseButtonTapMac(visPinned));

        // Bare non-modifier key chord (0 modifiers, >= 1 non-mouse key) keeps keyTap enabled at idle
        AppConfig bareF8 = optCfg; bareF8.shortcutVks = { KeyCode::F8 };
        sm.reset(HotkeyStateMachine::buildHookConfig(bareF8), true);
        EXPECT_TRUE(sm.needsKeyDownUpTap(hidden, false));
        EXPECT_TRUE(sm.handleKey(keyDown(KeyCode::F8), noopOps) && sm.hasActiveState() && sm.needsKeyDownUpTap(hidden, false));
        EXPECT_TRUE(sm.handleKey(keyUp(KeyCode::F8), noopOps) && !sm.hasActiveState());

        AppConfig bareParaF9 = optCfg; bareParaF9.paragraphShortcutVks = { KeyCode::F9 };
        sm.reset(HotkeyStateMachine::buildHookConfig(bareParaF9), true);
        EXPECT_TRUE(sm.needsKeyDownUpTap(hidden, false));
        bareParaF9.paragraphTranslateEnabled = false;
        sm.reset(HotkeyStateMachine::buildHookConfig(bareParaF9), true);
        EXPECT_FALSE(sm.needsKeyDownUpTap(hidden, false));

        AppConfig bareCapF7 = optCfg; bareCapF7.captionShortcutVks = { KeyCode::F7 };
        sm.reset(HotkeyStateMachine::buildHookConfig(bareCapF7), true);
        EXPECT_TRUE(sm.needsKeyDownUpTap(hidden, false));

        AppConfig mouseOnly = optCfg; mouseOnly.shortcutVks = { KeyCode::XButton2 };
        sm.reset(HotkeyStateMachine::buildHookConfig(mouseOnly), true);
        EXPECT_FALSE(sm.needsKeyDownUpTap(hidden, false));

        AppConfig disabledF8 = bareF8; disabledF8.enabled = false;
        sm.reset(HotkeyStateMachine::buildHookConfig(disabledF8), true);
        EXPECT_TRUE(!sm.needsKeyDownUpTap(visUnpinned, true) && !sm.needsMouseButtonTapMac(visUnpinned));

        // Releasing modifier BEFORE mouse button in Alt+XButton2 must keep mouse hook active until XButton2 ButtonUp
        AppConfig altMouse5 = kbOnly; altMouse5.shortcutVks = { KeyCode::Alt, KeyCode::XButton2 };
        sm.reset(HotkeyStateMachine::buildHookConfig(altMouse5), true);
        EXPECT_TRUE(!sm.needsMouseHook(hidden) && !sm.needsMouseButtonTapMac(hidden));
        sm.handleKey(keyDown(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(sm.needsMouseHook(hidden) && sm.needsMouseButtonTapMac(hidden));
        sm.handleMouse(mouseDown(MouseButton::X2, { 300, 300 }), noopOps);
        EXPECT_TRUE(sm.isHoldPending() && sm.needsMouseHook(hidden) && sm.needsMouseButtonTapMac(hidden));
        sm.handleKey(keyUp(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(!sm.isHoldPending() && sm.hasActiveState() && sm.needsMouseHook(hidden) && sm.needsMouseButtonTapMac(hidden));
        sm.handleMouse(mouseUp(MouseButton::X2, { 300, 300 }), noopOps);
        EXPECT_TRUE(!sm.hasActiveState() && !sm.needsMouseHook(hidden) && !sm.needsMouseButtonTapMac(hidden));

        // Paired Escape KeyUp swallow during snipActive & regionDragActive
        bool snipFlag = true;
        HotkeyOps snipOps = noopOps; snipOps.ctx = &snipFlag;
        snipOps.isSnipActive = [](void* c) -> bool { return *static_cast<bool*>(c); };
        sm.reset(HotkeyStateMachine::buildHookConfig(optCfg), true);
        EXPECT_TRUE(!sm.handleKey(keyUp(KeyCode::Escape), snipOps) && sm.handleKey(keyDown(KeyCode::Escape), snipOps));
        snipFlag = false;
        EXPECT_TRUE(sm.hasActiveState() && sm.needsKeyDownUpTap(hidden, false));
        EXPECT_TRUE(sm.handleKey(keyDown(KeyCode::Escape), snipOps) && sm.handleKey(keyUp(KeyCode::Escape), snipOps));
        EXPECT_TRUE(!sm.hasActiveState() && !sm.needsKeyDownUpTap(hidden, false));

        AppConfig dragM5 = optCfg; dragM5.paragraphDragVks = { KeyCode::XButton2 };
        sm.reset(HotkeyStateMachine::buildHookConfig(dragM5), true);
        EXPECT_TRUE(sm.handleMouse(mouseDown(MouseButton::X2, { 100, 100 }), noopOps));
        sm.handleMouse(mouseMove({ 300, 240 }), noopOps);
        EXPECT_TRUE(sm.handleKey(keyDown(KeyCode::Escape), noopOps) && sm.handleMouse(mouseUp(MouseButton::X2, { 300, 240 }), noopOps));
        EXPECT_TRUE(sm.hasActiveState() && sm.needsKeyDownUpTap(hidden, false));
        EXPECT_TRUE(sm.handleKey(keyUp(KeyCode::Escape), noopOps) && !sm.hasActiveState() && !sm.needsKeyDownUpTap(hidden, false));

        // Pre-held LButton / RButton guard blocks modifier-only hold arming & firing (Finder mid-drag Option)
        AppConfig prefOptCfg = optCfg;
        prefOptCfg.prefetchMode = "on";
        HotkeyTestHarness dh(prefOptCfg);
        for (int heldBtn : { KeyCode::LButton, KeyCode::RButton }) {
            dh.physDown[static_cast<size_t>(heldBtn)] = true;
            dh.physDown[KeyCode::Alt] = true; dh.hm.feedKeyForTest(keyDown(KeyCode::LAlt));
            EXPECT_TRUE(!dh.timerActive && dh.countKind(HookEventKind::Prefetch) == 0);
            dh.physDown[KeyCode::Alt] = false; dh.hm.feedKeyForTest(keyUp(KeyCode::LAlt));
            dh.physDown[static_cast<size_t>(heldBtn)] = false;
        }
        dh.physDown[KeyCode::Alt] = true; dh.hm.feedKeyForTest(keyDown(KeyCode::LAlt));
        EXPECT_TRUE(dh.timerActive && dh.countKind(HookEventKind::Prefetch) == 1);
        dh.physDown[KeyCode::LButton] = true; dh.nowMs += 210; dh.hm.fireHoldTimerForTest();
        EXPECT_TRUE(dh.countKind(HookEventKind::Trigger) == 0 && dh.countKind(HookEventKind::CancelPrefetch) == 1);
        dh.physDown[KeyCode::LButton] = false; dh.physDown[KeyCode::Alt] = false; dh.hm.feedKeyForTest(keyUp(KeyCode::LAlt));

        dh.clear();
        dh.physDown[KeyCode::Alt] = true; dh.hm.feedKeyForTest(keyDown(KeyCode::LAlt));
        dh.nowMs += 210; dh.hm.fireHoldTimerForTest();
        EXPECT_EQ(dh.countKind(HookEventKind::Trigger), 1);
    }
}

void testTouchpadGestureRecognizer() {
    EXPECT_EQ(parseTouchpadLookupMode("off"), TouchpadLookupMode::Off);
    EXPECT_EQ(parseTouchpadLookupMode("force_click"), TouchpadLookupMode::ForceClickOnly);
    EXPECT_EQ(parseTouchpadLookupMode("quicklook"), TouchpadLookupMode::ThreeFingerOrForce);
    EXPECT_EQ(parseTouchpadLookupMode("three_finger_tap"), TouchpadLookupMode::ThreeFingerOrForce);
    EXPECT_EQ(touchpadLookupModeToString(TouchpadLookupMode::Off), std::string("off"));
    EXPECT_EQ(touchpadLookupModeToString(TouchpadLookupMode::ForceClickOnly), std::string("force_click"));
    EXPECT_EQ(touchpadLookupModeToString(TouchpadLookupMode::ThreeFingerOrForce), std::string("quicklook"));

    TouchpadGestureRecognizer rec;
    auto mk = [](uint32_t id, bool tip, bool conf, float x, float y) {
        return TouchpadContact{ id, tip, conf, x, y };
    };

    // 1. Staggered 3-finger tap -> ThreeFingerTap + 260ms cooldown suppression
    EXPECT_EQ(rec.processFrame({ 1000, false, { mk(1, true, true, 0.30f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1015, false, { mk(1, true, true, 0.30f, 0.50f), mk(2, true, true, 0.50f, 0.50f), mk(3, true, true, 0.70f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1070, false, { mk(1, true, true, 0.31f, 0.51f), mk(2, true, true, 0.50f, 0.51f), mk(3, true, true, 0.69f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1090, false, { mk(1, false, true, 0.31f, 0.51f), mk(2, true, true, 0.50f, 0.51f), mk(3, false, true, 0.69f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1105, false, { mk(2, false, true, 0.50f, 0.51f) } }), TouchpadGestureEvent::ThreeFingerTap);

    EXPECT_EQ(rec.processFrame({ 1180, false, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1220, false, {} }), TouchpadGestureEvent::None);

    // 2. Hybrid multi-packet Windows Precision Touchpad report (2 + 1 contacts)
    EXPECT_EQ(rec.processPacket(1500, 100, 3, false, { mk(10, true, true, 0.25f, 0.45f), mk(11, true, true, 0.45f, 0.45f) }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processPacket(1501, 100, 0, false, { mk(12, true, true, 0.65f, 0.45f) }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processPacket(1580, 180, 3, false, { mk(10, false, true, 0.25f, 0.45f), mk(11, false, true, 0.45f, 0.45f) }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processPacket(1581, 180, 0, false, { mk(12, false, true, 0.65f, 0.45f) }), TouchpadGestureEvent::ThreeFingerTap);

    // 3. Reject 3-finger swipe, 4-finger tap, 2-finger tap, clickpad press, palm, and >340ms rest
    EXPECT_EQ(rec.processFrame({ 2000, false, { mk(1, true, true, 0.30f, 0.50f), mk(2, true, true, 0.50f, 0.50f), mk(3, true, true, 0.70f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 2060, false, { mk(1, true, true, 0.30f, 0.35f), mk(2, true, true, 0.50f, 0.35f), mk(3, true, true, 0.70f, 0.35f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 2090, false, {} }), TouchpadGestureEvent::None);

    EXPECT_EQ(rec.processFrame({ 2500, false, { mk(1, true, true, 0.2f, 0.5f), mk(2, true, true, 0.4f, 0.5f), mk(3, true, true, 0.6f, 0.5f), mk(4, true, true, 0.8f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 2560, false, {} }), TouchpadGestureEvent::None);

    EXPECT_EQ(rec.processFrame({ 3000, false, { mk(1, true, true, 0.4f, 0.5f), mk(2, true, true, 0.6f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 3050, false, {} }), TouchpadGestureEvent::None);

    EXPECT_EQ(rec.processFrame({ 3500, true, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 3560, false, {} }), TouchpadGestureEvent::None);

    EXPECT_EQ(rec.processFrame({ 4000, false, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f), mk(4, true, false, 0.1f, 0.9f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 4060, false, {} }), TouchpadGestureEvent::None);

    EXPECT_EQ(rec.processFrame({ 4500, false, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 4920, false, {} }), TouchpadGestureEvent::None);

    // 3b. 1-finger cursor glide enters invalidated fast-path, tolerates tip-only frames, and resets cleanly on lift-off
    EXPECT_FALSE(rec.isSessionActiveAndInvalidated());
    EXPECT_EQ(rec.processFrame({ 5100, false, { mk(0, true, true, 0.40f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_FALSE(rec.isSessionActiveAndInvalidated());
    EXPECT_EQ(rec.processFrame({ 5120, false, { mk(0, true, true, 0.50f, 0.55f) } }), TouchpadGestureEvent::None);
    EXPECT_TRUE(rec.isSessionActiveAndInvalidated());
    EXPECT_EQ(rec.processFrame({ 5140, false, { mk(0, true, true, 0.0f, 0.0f) } }), TouchpadGestureEvent::None);
    EXPECT_TRUE(rec.isSessionActiveAndInvalidated());
    EXPECT_EQ(rec.processFrame({ 5160, false, { mk(0, false, true, 0.0f, 0.0f) } }), TouchpadGestureEvent::None);
    EXPECT_FALSE(rec.isSessionActiveAndInvalidated());
    EXPECT_EQ(rec.processFrame({ 5500, false, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 5560, false, {} }), TouchpadGestureEvent::ThreeFingerTap);

    // 4. First-run touchpad defaults & live capability probe self-consistency
    AppConfig tpCfg, deskCfg;
    applyFreshInstallTouchpadDefaults(tpCfg, platform::TouchpadCapabilities{ true, true, false });
    EXPECT_EQ(tpCfg.trackpadLookupGesture, std::string("quicklook"));
    EXPECT_EQ(tpCfg.paragraphDragVks, (std::vector<int>{ KeyCode::Alt, KeyCode::LButton }));

    applyFreshInstallTouchpadDefaults(deskCfg, platform::TouchpadCapabilities{ false, false, false });
    EXPECT_EQ(deskCfg.trackpadLookupGesture, std::string("off"));
    EXPECT_EQ(deskCfg.paragraphDragVks, (std::vector<int>{ KeyCode::XButton2 }));

    const auto liveCaps = platform::detectTouchpadCapabilities();
    if (!liveCaps.hasTouchpad) {
        EXPECT_TRUE(!liveCaps.supportsThreeFingerTap && !liveCaps.supportsForceClick);
    }
}

void testSpeakerControllerBehavior() {
    uint64_t nextGen = 0;
    std::vector<std::string> spoken;
    int stopCount = 0;
    auto mockSpeak = [&](const std::string& text) -> uint64_t { spoken.push_back(text); return ++nextGen; };
    auto mockStop = [&]() { ++stopCount; };
    const std::string kWord = "ephemeral", kSentence = "The ephemeral beauty fades within days.";

    // 1. Sentence toggle: start -> speaking -> stop -> stale end fenced -> restart
    {
        SpeakerController sc;
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t g1 = sc.activeGen;
        EXPECT_TRUE(g1 == 1 && spoken.back() == kSentence && sc.isSentenceActive() && !sc.isSentencePulsing());
        EXPECT_TRUE(sc.onTtsState(g1, true) && sc.isSentencePulsing() && !sc.isWordPulsing());

        EXPECT_FALSE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        EXPECT_TRUE(stopCount == 1 && !sc.isSentenceActive() && !sc.isSentencePulsing());
        EXPECT_FALSE(sc.onTtsState(g1, false));

        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t g2 = sc.activeGen;
        EXPECT_TRUE(g2 > g1 && !sc.onTtsState(g1, false) && sc.onTtsState(g2, true) && sc.isSentencePulsing());
        EXPECT_TRUE(sc.onTtsState(g2, false) && !sc.isSentenceActive() && !sc.isSentencePulsing());
    }

    // 2. Sentence click during pre-audio synthesis stops cleanly
    {
        SpeakerController sc;
        const int prevStops = stopCount;
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gSynth = sc.activeGen;
        EXPECT_TRUE(sc.isSentenceActive() && !sc.isSentencePulsing());
        EXPECT_FALSE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        EXPECT_TRUE(stopCount == prevStops + 1 && !sc.isSentenceActive() && !sc.onTtsState(gSynth, false));
    }

    // 3. Word speaker re-speaks on second click; switching word <-> sentence <-> inline word fences stale ends
    {
        SpeakerController sc;
        const int prevStops = stopCount;
        EXPECT_TRUE(sc.clickWord(kWord, mockSpeak));
        const uint64_t gw1 = sc.activeGen;
        EXPECT_TRUE(sc.onTtsState(gw1, true) && sc.isWordPulsing());

        EXPECT_TRUE(sc.clickWord(kWord, mockSpeak));
        const uint64_t gw2 = sc.activeGen;
        EXPECT_TRUE(gw2 > gw1 && stopCount == prevStops && !sc.onTtsState(gw1, false) && sc.onTtsState(gw2, true));

        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gs = sc.activeGen;
        EXPECT_TRUE(!sc.onTtsState(gw2, false) && sc.onTtsState(gs, true) && sc.isSentencePulsing());

        EXPECT_TRUE(sc.clickInlineWord("cherry blossoms", mockSpeak));
        const uint64_t gi = sc.activeGen;
        EXPECT_TRUE(gi > gs && !sc.isSentenceActive() && !sc.onTtsState(gs, false));
        EXPECT_TRUE(sc.onTtsState(gi, true) && sc.isInlineWordPulsing() && !sc.isWordPulsing() && !sc.isSentencePulsing());
        EXPECT_TRUE(sc.onTtsState(gi, false) && !sc.isInlineWordPulsing());
    }

    // 4. Cross-window controller generation isolation
    {
        SpeakerController popupSc, mainSc;
        EXPECT_TRUE(popupSc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gp = popupSc.activeGen;
        EXPECT_TRUE(popupSc.onTtsState(gp, true) && !mainSc.onTtsState(gp, true));
        EXPECT_TRUE(mainSc.clickWord(kWord, mockSpeak));
        const uint64_t gm = mainSc.activeGen;
        EXPECT_TRUE(popupSc.onTtsState(gp, false) && !mainSc.onTtsState(gp, false));
        EXPECT_TRUE(!popupSc.onTtsState(gm, true) && mainSc.onTtsState(gm, true) && mainSc.isWordPulsing());
    }
}

void testAudioMixerAndResamplerInvariants() {
    // 1. DualStreamAudioMixer16k lock-step cadence alignment + >=32ms skew 0-pad flush
    DualStreamAudioMixer16k mixer;
    const std::vector<int16_t> sys20ms(320, 4000); // 20ms @ 16 kHz
    const std::vector<int16_t> mic10ms(160, 2000); // 10ms @ 16 kHz
    std::vector<int16_t> out;

    mixer.pushSystem(sys20ms.data(), sys20ms.size(), 100);
    mixer.pushMic(mic10ms.data(), mic10ms.size(), 100);
    mixer.drainReady(100, true, true, out);
    EXPECT_EQ(out.size(), static_cast<size_t>(160));
    for (int16_t s : out) EXPECT_EQ(s, static_cast<int16_t>(6000));

    mixer.pushMic(mic10ms.data(), mic10ms.size(), 110);
    mixer.drainReady(110, true, true, out);
    EXPECT_EQ(out.size(), static_cast<size_t>(160));
    for (int16_t s : out) EXPECT_EQ(s, static_cast<int16_t>(6000));

    mixer.pushMic(mic10ms.data(), mic10ms.size(), 125);
    mixer.drainReady(125, true, true, out);
    EXPECT_TRUE(out.empty()); // < 32ms skew hold

    mixer.pushMic(mic10ms.data(), mic10ms.size(), 145);
    mixer.drainReady(145, true, true, out);
    EXPECT_EQ(out.size(), static_cast<size_t>(320));
    for (int16_t s : out) EXPECT_EQ(s, static_cast<int16_t>(2000));

    // 2. IdleSilencePacer16k 1.0x real-time silence pacing across 16ms polling ticks & 100ms packet zero-gap coverage
    IdleSilencePacer16k pacer;
    pacer.onRealSamples(1000);
    size_t totalSil = 0;
    for (uint64_t t = 1016; t <= 1496; t += 16) {
        totalSil += pacer.pollSilenceSamples(t);
    }
    EXPECT_TRUE(totalSil >= 7600u && totalSil <= 8000u);

    IdleSilencePacer16k pacer100ms;
    pacer100ms.onRealSamples(1000, 1600); // 100ms packet covers [1000, 1100)
    for (uint64_t t = 1016; t <= 1120; t += 16) {
        EXPECT_EQ(pacer100ms.pollSilenceSamples(t), static_cast<size_t>(0));
    }
    EXPECT_TRUE(pacer100ms.pollSilenceSamples(1144) > 0u);

    // 2b. DualStreamAudioMixer16k asymmetric 100ms (1600-sample) System + 10ms (160-sample) Mic cadence without zero holes
    DualStreamAudioMixer16k asymMixer;
    const std::vector<int16_t> sys100ms(1600, 4000);
    size_t asymTotal = 0;
    for (int step = 0; step < 20; ++step) {
        const uint64_t tMs = 2000ULL + static_cast<uint64_t>(step) * 10ULL;
        if (step % 10 == 0) asymMixer.pushSystem(sys100ms.data(), sys100ms.size(), tMs);
        asymMixer.pushMic(mic10ms.data(), mic10ms.size(), tMs);
        asymMixer.drainReady(tMs, true, true, out);
        EXPECT_EQ(out.size(), static_cast<size_t>(160));
        for (int16_t s : out) EXPECT_EQ(s, static_cast<int16_t>(6000));
        asymTotal += out.size();
    }
    EXPECT_EQ(asymTotal, static_cast<size_t>(3200));

    // 3. StreamingResampler16k fractional 44.1->16kHz phase continuity & 48kHz 256-frame boundary safety
    StreamingResampler16k rs;
    std::vector<int16_t> silOut;
    for (int pkt = 0; pkt < 100; ++pkt) {
        rs.processSilence(441, 44100, silOut);
    }
    EXPECT_TRUE(silOut.size() >= 15999u && silOut.size() <= 16001u);

    StreamingResampler16k rs48;
    std::vector<int16_t> sil48;
    rs48.processSilence(256, 48000, sil48);
    EXPECT_EQ(sil48.size(), static_cast<size_t>(86));
    for (int16_t s : sil48) EXPECT_EQ(s, static_cast<int16_t>(0));
}
