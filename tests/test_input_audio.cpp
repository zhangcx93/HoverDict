#include "test_harness.h"

#include "app/lookup_orchestrator.h"
#include "audio/audio_codec.h"
#include "common/config.h"
#include "common/key_codes.h"
#include "common/types.h"
#include "input/hotkey_monitor.h"
#include "input/touchpad_gesture.h"
#include "platform/platform.h"
#include "ui/speaker_controller.h"

#include <array>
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

} // namespace

void testHotkeyMonitorReliability() {
    struct MockEnv {
        uint64_t nowMs = 1000;
        std::array<bool, 256> physDown{};
        PointI cursor{ 500, 400 };
        bool timerActive = false;
        int timerSetCount = 0;
        std::vector<HookEvent> events;

        int countKind(HookEventKind kind) const {
            int n = 0;
            for (const auto& e : events) if (e.kind == kind) ++n;
            return n;
        }
        void clearEvents() { events.clear(); }
    };

    auto makeHooks = [](MockEnv& env) {
        HotkeyMonitor::TestHooks h{};
        h.ctx = &env;
        h.nowTickMs = [](void* c) -> uint64_t { return static_cast<MockEnv*>(c)->nowMs; };
        h.isVkPhysicallyDown = [](void* c, int vk) -> bool {
            return (vk >= 0 && vk < 256) ? static_cast<MockEnv*>(c)->physDown[vk] : false;
        };
        h.getCursorPos = [](void* c) -> PointI { return static_cast<MockEnv*>(c)->cursor; };
        h.postEvent = [](void* c, const HookEvent& ev) {
            static_cast<MockEnv*>(c)->events.push_back(ev);
        };
        h.setHoldTimer = [](void* c, uint32_t) { auto* e = static_cast<MockEnv*>(c); e->timerActive = true; ++e->timerSetCount; };
        h.killHoldTimer = [](void* c) { static_cast<MockEnv*>(c)->timerActive = false; };
        return h;
    };

    auto pressChord = [](HotkeyMonitor& hm, MockEnv& env) {
        hm.feedKeyForTest(keyDown(KeyCode::LControl)); env.physDown[KeyCode::Control] = true; env.nowMs += 10;
        hm.feedKeyForTest(keyDown(KeyCode::LShift));   env.physDown[KeyCode::Shift] = true;   env.nowMs += 10;
        hm.feedKeyForTest(keyDown(KeyCode::LAlt));     env.physDown[KeyCode::Alt] = true;
    };
    auto releaseChord = [](HotkeyMonitor& hm, MockEnv& env) {
        env.physDown[KeyCode::Alt] = false;     hm.feedKeyForTest(keyUp(KeyCode::LAlt));     env.nowMs += 10;
        env.physDown[KeyCode::Shift] = false;   hm.feedKeyForTest(keyUp(KeyCode::LShift));   env.nowMs += 10;
        env.physDown[KeyCode::Control] = false; hm.feedKeyForTest(keyUp(KeyCode::LControl));
    };

    // 1) Idle middle-click & mouse Back/Forward buttons must not poison contaminated_
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedMouseForTest(mouseDown(MouseButton::Middle, env.cursor)); env.nowMs += 40;
        hm.feedMouseForTest(mouseUp(MouseButton::Middle, env.cursor));   env.nowMs += 500;
        hm.feedMouseForTest(mouseDown(MouseButton::X1, env.cursor));     env.nowMs += 40;
        hm.feedMouseForTest(mouseUp(MouseButton::X1, env.cursor));       env.nowMs += 10000;

        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countKind(HookEventKind::Prefetch), 1);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Trigger), 1);
        releaseChord(hm, env);
    }

    // 2) Missed KEYUP of non-target key (Super+L) must not block next combo
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedKeyForTest(keyDown(KeyCode::Super)); env.physDown[KeyCode::Super] = true; env.nowMs += 15;
        hm.feedKeyForTest(keyDown('L'));            env.physDown['L'] = true;
        env.physDown[KeyCode::Super] = false; env.physDown['L'] = false; env.nowMs += 60000;

        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countKind(HookEventKind::Prefetch), 1);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Trigger), 1);
        releaseChord(hm, env);
    }

    // 3) Missed KEYUP of target key itself recovers on next press
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        pressChord(hm, env); env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Trigger), 1);

        env.physDown[KeyCode::Alt] = false;     hm.feedKeyForTest(keyUp(KeyCode::LAlt));
        env.physDown[KeyCode::Shift] = false;   hm.feedKeyForTest(keyUp(KeyCode::LShift));
        env.physDown[KeyCode::Control] = false;
        env.nowMs += 5000; env.clearEvents();

        env.physDown[KeyCode::Control] = true; hm.feedKeyForTest(keyDown(KeyCode::LControl)); env.nowMs += 10;
        env.physDown[KeyCode::Shift] = true;   hm.feedKeyForTest(keyDown(KeyCode::LShift));   env.nowMs += 10;
        env.physDown[KeyCode::Alt] = true;     hm.feedKeyForTest(keyDown(KeyCode::LAlt));
        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countKind(HookEventKind::Prefetch), 1);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Trigger), 1);
        releaseChord(hm, env);
    }

    // 4) Genuine Ctrl+C and Ctrl+MiddleClick must not misfire while Ctrl stays held
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; cfg.shortcutVks = { KeyCode::Control }; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedKeyForTest(keyDown(KeyCode::LControl)); env.physDown[KeyCode::Control] = true; env.nowMs += 40;
        hm.feedKeyForTest(keyDown('C'));               env.physDown['C'] = true;              env.nowMs += 40;
        env.physDown['C'] = false; hm.feedKeyForTest(keyUp('C'));
        EXPECT_TRUE(!env.timerActive);
        env.nowMs += 300; hm.feedKeyForTest(keyDown(KeyCode::LControl));
        EXPECT_TRUE(!env.timerActive);

        env.physDown[KeyCode::Control] = false; hm.feedKeyForTest(keyUp(KeyCode::LControl)); env.nowMs += 100;
        hm.feedKeyForTest(keyDown(KeyCode::LControl)); env.physDown[KeyCode::Control] = true;
        EXPECT_TRUE(env.timerActive);
        hm.feedMouseForTest(mouseDown(MouseButton::Middle, env.cursor));
        EXPECT_TRUE(!env.timerActive);
        env.physDown[KeyCode::Control] = false; hm.feedKeyForTest(keyUp(KeyCode::LControl));

        env.nowMs += 50;
        hm.feedKeyForTest(keyDown(KeyCode::LControl)); env.physDown[KeyCode::Control] = true;
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Trigger), 1);
    }

    // 5) Auxiliary/IME/vendor keys must never poison combo state
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedKeyForTest(keyDown(KeyCode::VendorMax));
        hm.feedKeyForTest(keyDown(KeyCode::Packet));
        hm.feedKeyForTest(keyDown(KeyCode::ProcessKey));
        env.nowMs += 50;
        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Trigger), 1);
        releaseChord(hm, env);
    }

    // 6) Cursor glides >64px while starting chord, then settles -> restarts hold & triggers
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        env.cursor = { 400, 400 };
        pressChord(hm, env);
        EXPECT_EQ(env.countKind(HookEventKind::Prefetch), 1);
        int setsBeforeMove = env.timerSetCount;

        env.nowMs += 40; env.cursor = { 500, 400 };
        hm.feedMouseForTest(mouseMove(env.cursor));
        EXPECT_EQ(env.countKind(HookEventKind::CancelPrefetch), 1);
        EXPECT_TRUE(env.timerActive && env.timerSetCount > setsBeforeMove);

        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Trigger), 1);
        EXPECT_EQ(env.events.back().point.x, 500);
        EXPECT_EQ(env.events.back().point.y, 400);
        releaseChord(hm, env);
    }

    // 7) Paired L/R modifier + replacement popup generation bump
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedKeyForTest(keyDown(KeyCode::LControl)); env.physDown[KeyCode::Control] = true;
        hm.feedKeyForTest(keyDown(KeyCode::LShift));   env.physDown[KeyCode::Shift] = true;
        hm.feedKeyForTest(keyDown(KeyCode::RShift));
        hm.feedKeyForTest(keyUp(KeyCode::RShift));
        hm.feedKeyForTest(keyDown(KeyCode::LAlt));     env.physDown[KeyCode::Alt] = true;
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Trigger), 1);
        releaseChord(hm, env);

        hm.updatePopupState(true, { 100, 100, 300, 250 }, { 120, 80, 180, 100 }, true);
        hm.feedMouseForTest(mouseMove({ 800, 800 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);
        hm.updatePopupState(true, { 400, 400, 600, 550 }, { 420, 380, 480, 400 }, true);
        hm.feedMouseForTest(mouseMove({ 10, 10 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 2);
    }
}

void testParagraphDragAndSnipHotkeys() {
    struct MockEnv {
        uint64_t nowMs = 1000;
        uint32_t dpi = 96;
        std::array<bool, 256> physDown{};
        PointI cursor{ 300, 300 };
        bool timerActive = false;
        bool dismissTimerActive = false;
        uint32_t lastDismissDelayMs = 0;
        int dismissTimerSetCount = 0;
        std::vector<HookEvent> events;
        std::vector<int> replayedButtons;

        int countKind(HookEventKind kind) const {
            int n = 0;
            for (const auto& e : events) if (e.kind == kind) ++n;
            return n;
        }
        void clear() { events.clear(); replayedButtons.clear(); }
    };

    auto makeHooks = [](MockEnv& env) {
        HotkeyMonitor::TestHooks h{};
        h.ctx = &env;
        h.nowTickMs = [](void* c) -> uint64_t { return static_cast<MockEnv*>(c)->nowMs; };
        h.isVkPhysicallyDown = [](void* c, int vk) -> bool {
            return (vk >= 0 && vk < 256) ? static_cast<MockEnv*>(c)->physDown[vk] : false;
        };
        h.getCursorPos = [](void* c) -> PointI { return static_cast<MockEnv*>(c)->cursor; };
        h.postEvent = [](void* c, const HookEvent& ev) {
            static_cast<MockEnv*>(c)->events.push_back(ev);
        };
        h.setHoldTimer = [](void* c, uint32_t) { static_cast<MockEnv*>(c)->timerActive = true; };
        h.killHoldTimer = [](void* c) { static_cast<MockEnv*>(c)->timerActive = false; };
        h.setDismissTimer = [](void* c, uint32_t ms) {
            auto* e = static_cast<MockEnv*>(c);
            e->dismissTimerActive = true;
            e->lastDismissDelayMs = ms;
            ++e->dismissTimerSetCount;
        };
        h.killDismissTimer = [](void* c) { static_cast<MockEnv*>(c)->dismissTimerActive = false; };
        h.getDpiAtPoint = [](void* c, PointI) -> uint32_t { return static_cast<MockEnv*>(c)->dpi; };
        h.replayMouseClick = [](void* c, int vk) { static_cast<MockEnv*>(c)->replayedButtons.push_back(vk); };
        return h;
    };

    // 1) Box intention heuristic unit checks (96 DPI and 144 DPI)
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 100, 100 }, 96, 60));
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 114, 108 }, 96, 80));
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 260, 112 }, 96, 150));
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 114, 240 }, 96, 150));
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 150, 125 }, 96, 55));
    EXPECT_TRUE(HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 240, 124 }, 96, 200));
    EXPECT_TRUE(HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 520, 280 }, 96, 350));
    EXPECT_TRUE(HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 420, 210 }, 96, 55));
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 0, 0, 45, 24 }, 144, 200));
    EXPECT_TRUE(HotkeyStateMachine::isIntentionalCropBox({ 0, 0, 120, 36 }, 144, 200));

    // 2) Short Mouse5 click (no box) -> swallows raw hook events, does NOT show popup, REPLAYS Forward
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        EXPECT_TRUE(hm.feedMouseForTest(mouseDown(MouseButton::X2, { 400, 300 })));
        env.nowMs += 30;
        hm.feedMouseForTest(mouseMove({ 407, 303 }));
        env.nowMs += 30;
        EXPECT_TRUE(hm.feedMouseForTest(mouseUp(MouseButton::X2, { 407, 303 })));

        EXPECT_EQ(env.countKind(HookEventKind::RegionUpdate), 0);
        EXPECT_EQ(env.countKind(HookEventKind::RegionCommit), 0);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(1));
        EXPECT_EQ(env.replayedButtons[0], KeyCode::XButton2);
        EXPECT_TRUE(!env.timerActive);
    }

    // 3) Horizontal mouse swipe during Mouse5 click -> still NOT a box -> REPLAYS Forward!
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedMouseForTest(mouseDown(MouseButton::X2, { 400, 300 }));
        env.nowMs += 40;
        hm.feedMouseForTest(mouseMove({ 540, 306 }));
        env.nowMs += 40;
        hm.feedMouseForTest(mouseUp(MouseButton::X2, { 540, 306 }));

        EXPECT_EQ(env.countKind(HookEventKind::RegionCommit), 0);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(1));
        EXPECT_EQ(env.replayedButtons[0], KeyCode::XButton2);
    }

    // 4) Intentional Mouse5 box drag (even quick 90ms < 500ms holdMs!) -> commits IMMEDIATELY with negative coords!
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; cfg.holdMs = 500; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        EXPECT_TRUE(hm.feedMouseForTest(mouseDown(MouseButton::X2, { -800, 200 })));
        env.nowMs += 45;
        hm.feedMouseForTest(mouseMove({ -420, 360 }));
        EXPECT_EQ(env.countKind(HookEventKind::RegionUpdate), 1);
        env.nowMs += 45;
        EXPECT_TRUE(hm.feedMouseForTest(mouseUp(MouseButton::X2, { -420, 360 })));

        EXPECT_TRUE(!env.timerActive);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(0));
        EXPECT_EQ(env.countKind(HookEventKind::RegionCommit), 1);
        RectI committed = env.events.back().rect;
        EXPECT_EQ(committed.left, -800);
        EXPECT_EQ(committed.top, 200);
        EXPECT_EQ(committed.right, -420);
        EXPECT_EQ(committed.bottom, 360);
    }

    // 5) Escape while dragging Mouse5 cancels cleanly (no commit, no Forward replay)
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedMouseForTest(mouseDown(MouseButton::X2, { 100, 100 }));
        env.nowMs += 50;
        hm.feedMouseForTest(mouseMove({ 400, 260 }));
        EXPECT_TRUE(hm.feedKeyForTest(keyDown(KeyCode::Escape)));
        EXPECT_EQ(env.countKind(HookEventKind::RegionCancel), 1);
        hm.feedMouseForTest(mouseUp(MouseButton::X2, { 400, 260 }));
        EXPECT_EQ(env.countKind(HookEventKind::RegionCommit), 0);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(0));
    }

    // 6) Alt + Right-Click Drag preset
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg;
        cfg.paragraphDragVks = { KeyCode::Alt, KeyCode::RButton };
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        EXPECT_TRUE(!hm.feedMouseForTest(mouseDown(MouseButton::Right, { 200, 200 })));
        EXPECT_TRUE(!hm.feedMouseForTest(mouseUp(MouseButton::Right,   { 200, 200 })));

        env.physDown[KeyCode::Alt] = true; hm.feedKeyForTest(keyDown(KeyCode::LAlt));
        EXPECT_TRUE(hm.feedMouseForTest(mouseDown(MouseButton::Right, { 200, 200 })));
        env.nowMs += 80;
        hm.feedMouseForTest(mouseMove({ 520, 340 }));
        env.nowMs += 80;
        EXPECT_TRUE(hm.feedMouseForTest(mouseUp(MouseButton::Right, { 520, 340 })));
        EXPECT_EQ(env.countKind(HookEventKind::RegionCommit), 1);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(0));
    }

    // 7) Keyboard snip shortcut (Ctrl+Shift+Q) fires immediately, swallows 'Q', ignores auto-repeat
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg;
        cfg.shortcutVks = { KeyCode::Control, KeyCode::Shift };
        cfg.paragraphShortcutVks = { KeyCode::Control, KeyCode::Shift, 'Q' };
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        env.physDown[KeyCode::Control] = true; hm.feedKeyForTest(keyDown(KeyCode::LControl)); env.nowMs += 15;
        env.physDown[KeyCode::Shift] = true;   hm.feedKeyForTest(keyDown(KeyCode::LShift));   env.nowMs += 15;
        EXPECT_TRUE(env.timerActive);

        env.physDown['Q'] = true;
        EXPECT_TRUE(hm.feedKeyForTest(keyDown('Q')));
        EXPECT_TRUE(!env.timerActive);
        EXPECT_EQ(env.countKind(HookEventKind::SnipStart), 1);

        env.nowMs += 30;
        EXPECT_TRUE(hm.feedKeyForTest(keyDown('Q')));
        EXPECT_EQ(env.countKind(HookEventKind::SnipStart), 1);

        env.physDown['Q'] = false;
        EXPECT_TRUE(hm.feedKeyForTest(keyUp('Q')));
    }

    // 8) Box-drag popup must NOT auto-hide on mouse move until cursor enters popup first
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        const RectI draggedBox{ 200, 200, 700, 440 };
        RectI cardRect{ 712, 200, 1108, 320 };
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);

        hm.feedMouseForTest(mouseMove({ 700, 440 }));
        hm.feedMouseForTest(mouseMove({ 400, 600 }));
        hm.feedMouseForTest(mouseMove({ 50, 900 }));
        hm.feedMouseForTest(mouseMove({ 1600, 50 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);

        cardRect.bottom = 460;
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/false,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(mouseMove({ 100, 100 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);

        hm.feedMouseForTest(mouseMove({ 850, 280 }));
        hm.feedMouseForTest(mouseMove({ 1140, 280 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);

        hm.feedMouseForTest(mouseMove({ 500, 280 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);
        EXPECT_EQ(env.events.back().dismissReason, DismissReason::AutoLeave);

        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(mouseMove({ 50, 50 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);
        hm.feedMouseForTest(mouseDown(MouseButton::Left, { 50, 50 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 2);
        EXPECT_EQ(env.events.back().dismissReason, DismissReason::ClickOutside);

        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedKeyForTest(keyDown(KeyCode::Escape));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 3);
        EXPECT_EQ(env.events.back().dismissReason, DismissReason::Escape);
    }

    // 9) Pinned popup never dismisses on mouse leave, click outside, or Escape until unpinned
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        const RectI cardRect{ 400, 200, 796, 460 };
        const RectI wordRect{ 420, 170, 500, 192 };
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/false);

        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false,
                            /*pinned=*/true, /*requireEnterBeforeAutoLeave=*/false);

        hm.feedMouseForTest(mouseMove({ 50, 50 }));
        hm.feedMouseForTest(mouseDown(MouseButton::Left, { 50, 50 }));
        hm.feedMouseForTest(mouseDown(MouseButton::Right, { 50, 50 }));
        hm.feedKeyForTest(keyDown(KeyCode::Escape));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);

        EXPECT_TRUE(hm.feedMouseForTest(mouseWheel({ 500, 300 }, -120)));
        EXPECT_EQ(env.countKind(HookEventKind::Wheel), 1);
        EXPECT_TRUE(!hm.feedMouseForTest(mouseWheel({ 50, 50 }, -120)));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);

        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/false);
        hm.feedMouseForTest(mouseMove({ 50, 50 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);

        const RectI draggedBox{ 100, 200, 380, 420 };
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(mouseMove({ 770, 220 }));
        hm.feedMouseForTest(mouseDown(MouseButton::Left, { 770, 220 }));
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/false,
                            /*pinned=*/true, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(mouseMove({ 20, 20 }));
        hm.feedMouseForTest(mouseDown(MouseButton::Left, { 20, 20 }));
        hm.feedKeyForTest(keyDown(KeyCode::Escape));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);

        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/false,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(mouseMove({ 20, 20 }));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 2);
    }

    // 10) Mac trackpad Option (Alt) + Left-Click Drag box commit, short-click replay, and bare LButton guard
    {
        MockEnv env; auto hooks = makeHooks(env);
        AppConfig cfg;
        cfg.shortcutVks = { KeyCode::Alt };
        cfg.paragraphTranslateEnabled = true;
        cfg.paragraphDragVks = { KeyCode::Alt, KeyCode::LButton };
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        // Bare Left-Click without Alt must NEVER be swallowed
        EXPECT_TRUE(!hm.feedMouseForTest(mouseDown(MouseButton::Left, { 100, 100 })));
        EXPECT_TRUE(!hm.feedMouseForTest(mouseUp(MouseButton::Left, { 100, 100 })));
        EXPECT_EQ(env.countKind(HookEventKind::RegionCommit), 0);

        // Hold Option + Left-Click Drag -> cancels Option hold timer & commits region cleanly
        env.physDown[KeyCode::Alt] = true;
        hm.feedKeyForTest(keyDown(KeyCode::LAlt));
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 40;
        EXPECT_TRUE(hm.feedMouseForTest(mouseDown(MouseButton::Left, { 100, 100 })));
        EXPECT_TRUE(!env.timerActive);
        env.nowMs += 120;
        hm.feedMouseForTest(mouseMove({ 340, 220 }));
        EXPECT_TRUE(env.countKind(HookEventKind::RegionUpdate) >= 1);
        EXPECT_TRUE(hm.feedMouseForTest(mouseUp(MouseButton::Left, { 340, 220 })));
        EXPECT_EQ(env.countKind(HookEventKind::RegionCommit), 1);

        // Short Option + Left-Click -> replays Left-Click instead of committing tiny box
        env.nowMs += 100;
        EXPECT_TRUE(hm.feedMouseForTest(mouseDown(MouseButton::Left, { 200, 200 })));
        env.nowMs += 30;
        EXPECT_TRUE(hm.feedMouseForTest(mouseUp(MouseButton::Left, { 203, 202 })));
        EXPECT_EQ(env.countKind(HookEventKind::RegionCommit), 1);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(1));
        EXPECT_EQ(env.replayedButtons[0], KeyCode::LButton);

        // Bare LButton in paragraphDragVks (without modifier) MUST be rejected by buildHookConfig
        AppConfig bareLeftCfg;
        bareLeftCfg.paragraphDragVks = { KeyCode::LButton };
        HookConfig hcBare = HotkeyStateMachine::buildHookConfig(bareLeftCfg);
        EXPECT_EQ(hcBare.paraDragBtnVk, static_cast<uint8_t>(0));
    }

    // 11) Sentence TTS auto-leave hold + 1s grace delay + instant normal recovery when cursor returns
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; cfg.autoDismissOnLeave = true; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        const RectI cardRect{ 400, 200, 796, 460 };
        const RectI wordRect{ 420, 170, 500, 192 };
        const PointI insidePt{ 520, 300 };
        const PointI outsidePt1{ 50, 50 };
        const PointI outsidePt2{ 75, 65 };

        // 11a) Cursor leaves while sentence TTS is active -> held open until TTS finishes + 1000ms delay
        env.cursor = insidePt;
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true, /*pinned=*/false,
                            /*requireEnterBeforeAutoLeave=*/false, /*ttsHoldAutoLeave=*/false);
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false, false, false, /*ttsHoldAutoLeave=*/true);

        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);
        EXPECT_TRUE(!env.dismissTimerActive);

        // Moving around outside during TTS keeps popup visible
        env.cursor = outsidePt2;
        hm.feedMouseForTest(mouseMove(outsidePt2));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);
        EXPECT_TRUE(!env.dismissTimerActive);

        // TTS finishes while cursor is still outside -> arms 1000ms grace timer
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false, false, false, /*ttsHoldAutoLeave=*/false);
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);
        EXPECT_TRUE(env.dismissTimerActive);
        EXPECT_EQ(env.lastDismissDelayMs, HotkeyStateMachine::kTtsAutoLeaveDelayMs);

        // Mouse nudge outside during the 1s delay must NOT dismiss early
        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);
        EXPECT_TRUE(env.dismissTimerActive);

        // 1s timer fires while cursor is still outside -> dismisses cleanly
        hm.fireDismissTimerForTest();
        EXPECT_TRUE(!env.dismissTimerActive);
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);
        EXPECT_EQ(env.events.back().dismissReason, DismissReason::AutoLeave);

        // 11b) Cursor returns back inside DURING the 1s grace delay -> cancels timer and acts normally
        env.clear();
        env.cursor = insidePt;
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true, false, false, true);
        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false, false, false, false);
        EXPECT_TRUE(env.dismissTimerActive);

        // User moves cursor back inside popup during 1s delay -> cancels timer
        env.cursor = insidePt;
        hm.feedMouseForTest(mouseMove(insidePt));
        EXPECT_TRUE(!env.dismissTimerActive);
        hm.fireDismissTimerForTest(); // Stale timer wakeup must be a no-op
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);

        // Now acts completely normally: moving out again dismisses immediately
        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);
        EXPECT_EQ(env.events.back().dismissReason, DismissReason::AutoLeave);

        // 11c) Cursor leaves during TTS, then returns inside BEFORE TTS finishes -> no timer when TTS ends
        env.clear();
        env.cursor = insidePt;
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true, false, false, true);
        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        env.cursor = insidePt;
        hm.feedMouseForTest(mouseMove(insidePt));
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false, false, false, false);
        EXPECT_TRUE(!env.dismissTimerActive);
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);

        // Moving out afterwards dismisses immediately as normal
        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);

        // 11d) Explicit Escape or ClickOutside still dismisses immediately even while sentence TTS is active
        env.clear();
        env.cursor = insidePt;
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true, false, false, true);
        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        hm.feedMouseForTest(mouseDown(MouseButton::Left, outsidePt1));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 1);
        EXPECT_EQ(env.events.back().dismissReason, DismissReason::ClickOutside);

        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true, false, false, true);
        hm.feedKeyForTest(keyDown(KeyCode::Escape));
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 2);
        EXPECT_EQ(env.events.back().dismissReason, DismissReason::Escape);

        // 11e) Pinning popup during 1s grace delay cancels the timer
        env.clear();
        env.cursor = insidePt;
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true, false, false, true);
        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false, false, false, false);
        EXPECT_TRUE(env.dismissTimerActive);
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false, /*pinned=*/true, false, false);
        EXPECT_TRUE(!env.dismissTimerActive);
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);

        // 11f) Replacing with a new popup during 1s grace delay cancels old timer
        env.clear();
        env.cursor = insidePt;
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true, false, false, true);
        env.cursor = outsidePt1;
        hm.feedMouseForTest(mouseMove(outsidePt1));
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false, false, false, false);
        EXPECT_TRUE(env.dismissTimerActive);
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true, false, false, false);
        EXPECT_TRUE(!env.dismissTimerActive);
        hm.fireDismissTimerForTest();
        EXPECT_EQ(env.countKind(HookEventKind::Dismiss), 0);
    }
}

void testSpeakerControllerBehavior() {
    uint64_t nextGen = 0;
    std::vector<std::string> spoken;
    int stopCount = 0;
    auto mockSpeak = [&](const std::string& text) -> uint64_t { spoken.push_back(text); return ++nextGen; };
    auto mockStop = [&]() { ++stopCount; };
    const std::string kWord = "ephemeral", kSentence = "The ephemeral beauty fades within days.";

    // 1) Clicking sentence speaker while speaking stops cleanly
    {
        SpeakerController sc;
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t g1 = sc.activeGen;
        EXPECT_EQ(g1, static_cast<uint64_t>(1));
        EXPECT_EQ(spoken.size(), static_cast<size_t>(1));
        EXPECT_EQ(spoken.back(), kSentence);
        EXPECT_TRUE(sc.isSentenceActive() && !sc.isSentencePulsing());

        EXPECT_TRUE(sc.onTtsState(g1, true) && sc.isSentencePulsing() && !sc.isWordPulsing());
        EXPECT_TRUE(!sc.clickSentence(kSentence, mockSpeak, mockStop));
        EXPECT_EQ(stopCount, 1);
        EXPECT_EQ(spoken.size(), static_cast<size_t>(1));
        EXPECT_TRUE(!sc.isSentenceActive() && !sc.isSentencePulsing() && !sc.isWordPulsing());
        EXPECT_TRUE(!sc.onTtsState(g1, false));

        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t g2 = sc.activeGen;
        EXPECT_TRUE(g2 > g1 && spoken.size() == 2 && spoken.back() == kSentence);
        EXPECT_TRUE(!sc.onTtsState(g1, false) && sc.onTtsState(g2, true) && sc.isSentencePulsing() && !sc.isWordPulsing());
        EXPECT_TRUE(sc.onTtsState(g2, false) && !sc.isSentenceActive() && !sc.isSentencePulsing());
    }

    // 2) Clicking sentence speaker again during synthesis stops cleanly
    {
        SpeakerController sc;
        const size_t prevSpoken = spoken.size();
        const int prevStops = stopCount;
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gSynth = sc.activeGen;
        EXPECT_TRUE(sc.isSentenceActive() && !sc.isSentencePulsing());
        EXPECT_TRUE(!sc.clickSentence(kSentence, mockSpeak, mockStop));
        EXPECT_EQ(stopCount, prevStops + 1);
        EXPECT_EQ(spoken.size(), prevSpoken + 1);
        EXPECT_TRUE(!sc.isSentenceActive() && !sc.onTtsState(gSynth, false));
    }

    // 3) Word speaker re-speaks on second click; switching word <-> sentence ignores stale ends
    {
        SpeakerController sc;
        const int prevStops = stopCount;
        EXPECT_TRUE(sc.clickWord(kWord, mockSpeak));
        const uint64_t gw1 = sc.activeGen;
        EXPECT_TRUE(sc.onTtsState(gw1, true) && sc.isWordPulsing());

        EXPECT_TRUE(sc.clickWord(kWord, mockSpeak));
        const uint64_t gw2 = sc.activeGen;
        EXPECT_TRUE(gw2 > gw1 && stopCount == prevStops && spoken.back() == kWord);
        EXPECT_TRUE(!sc.onTtsState(gw1, false) && sc.onTtsState(gw2, true) && sc.isWordPulsing() && !sc.isSentencePulsing());

        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gs = sc.activeGen;
        EXPECT_TRUE(!sc.onTtsState(gw2, false) && sc.onTtsState(gs, true) && sc.isSentencePulsing() && !sc.isWordPulsing());

        EXPECT_TRUE(sc.clickWord(kWord, mockSpeak));
        const uint64_t gw3 = sc.activeGen;
        EXPECT_TRUE(!sc.onTtsState(gs, false) && sc.onTtsState(gw3, true) && sc.isWordPulsing() && !sc.isSentencePulsing());
    }

    // 4) Cross-window isolation
    {
        SpeakerController popupSc, mainSc;
        EXPECT_TRUE(popupSc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gp = popupSc.activeGen;
        EXPECT_TRUE(popupSc.onTtsState(gp, true) && !mainSc.onTtsState(gp, true));
        EXPECT_TRUE(popupSc.isSentencePulsing() && !mainSc.isWordPulsing() && !mainSc.isSentencePulsing());

        EXPECT_TRUE(mainSc.clickWord(kWord, mockSpeak));
        const uint64_t gm = mainSc.activeGen;
        EXPECT_TRUE(popupSc.onTtsState(gp, false) && !mainSc.onTtsState(gp, false));
        EXPECT_TRUE(!popupSc.isSentencePulsing() && !popupSc.isSentenceActive());
        EXPECT_TRUE(!popupSc.onTtsState(gm, true) && mainSc.onTtsState(gm, true) && mainSc.isWordPulsing() && !popupSc.isWordPulsing());
    }

    // 5) Inline sentence word click overrides active sentence speaker cleanly and tracks InlineWord state
    {
        SpeakerController sc;
        EXPECT_TRUE(sc.clickSentence(kSentence, mockSpeak, mockStop));
        const uint64_t gs = sc.activeGen;
        EXPECT_TRUE(sc.onTtsState(gs, true) && sc.isSentencePulsing());

        EXPECT_TRUE(sc.clickInlineWord("cherry blossoms", mockSpeak));
        const uint64_t gi = sc.activeGen;
        EXPECT_TRUE(gi > gs && spoken.back() == "cherry blossoms");
        EXPECT_TRUE(!sc.isSentenceActive() && !sc.isSentencePulsing() && !sc.isWordPulsing());
        EXPECT_TRUE(!sc.onTtsState(gs, false));
        EXPECT_TRUE(sc.onTtsState(gi, true) && sc.isInlineWordPulsing() && !sc.isWordPulsing() && !sc.isSentencePulsing());
        EXPECT_TRUE(sc.onTtsState(gi, false) && !sc.isInlineWordPulsing());
    }
}

void testStandbyIdlePredicatesAndSnapshotStore() {
    // 1) PopupSnapshotStore seqlock semantics & visibility/pin change detection
    {
        PopupSnapshotStore store;
        PopupSnapshot snap{};
        EXPECT_TRUE(store.readLockFree(snap));
        EXPECT_TRUE(!snap.visible && !snap.pinned && snap.showGeneration == 0);

        RectI card1{ 100, 100, 420, 260 };
        RectI word1{ 120, 80, 180, 96 };
        // Hidden -> Visible returns true and increments generation
        EXPECT_TRUE(store.update(true, card1, word1, true, false, false));
        EXPECT_TRUE(store.readLockFree(snap));
        EXPECT_TRUE(snap.visible && !snap.pinned && snap.showGeneration == 1);
        EXPECT_EQ(snap.cardRect.right, 420);

        // Geometry-only animation frame (still visible & unpinned) returns false -> no hook thread wakeup!
        RectI cardGrow{ 100, 100, 420, 340 };
        EXPECT_TRUE(!store.update(true, cardGrow, word1, false, false, false));
        EXPECT_TRUE(store.readLockFree(snap));
        EXPECT_EQ(snap.cardRect.bottom, 340);
        EXPECT_EQ(snap.showGeneration, static_cast<uint64_t>(1));

        // Pin toggle returns true
        EXPECT_TRUE(store.update(true, cardGrow, word1, false, true, false));
        EXPECT_TRUE(store.readLockFree(snap));
        EXPECT_TRUE(snap.visible && snap.pinned);

        // TTS auto-leave hold toggle returns true and clears cleanly on hide
        EXPECT_TRUE(store.update(true, cardGrow, word1, false, false, false, true));
        EXPECT_TRUE(store.readLockFree(snap));
        EXPECT_TRUE(snap.visible && !snap.pinned && snap.ttsHoldAutoLeave);
        EXPECT_TRUE(!store.update(true, cardGrow, word1, false, false, false, true));
        EXPECT_TRUE(store.update(true, cardGrow, word1, false, false, false, false));
        EXPECT_TRUE(store.readLockFree(snap));
        EXPECT_TRUE(!snap.ttsHoldAutoLeave);

        // Visible -> Hidden returns true and clears effective pinned & TTS hold state
        EXPECT_TRUE(store.update(false, {}, {}, false, true, false, true));
        EXPECT_TRUE(store.readLockFree(snap));
        EXPECT_TRUE(!snap.visible && !snap.pinned && !snap.ttsHoldAutoLeave);

        // Redundant hide returns false
        EXPECT_TRUE(!store.update(false, {}, {}, false, false, false));
    }

    // 2) HotkeyStateMachine standby predicates for dynamic mouse-hook & move-tap gating
    {
        AppConfig kbOnly;
        kbOnly.enabled = true;
        kbOnly.shortcutVks = { KeyCode::Control, KeyCode::Shift, 'D' };
        kbOnly.paragraphTranslateEnabled = false;
        kbOnly.paragraphDragVks.clear();
        kbOnly.autoDismissOnLeave = true;

        HotkeyStateMachine sm;
        sm.reset(HotkeyStateMachine::buildHookConfig(kbOnly), true);

        PopupSnapshot hidden{};
        PopupSnapshot visibleUnpinned{};
        visibleUnpinned.visible = true;
        visibleUnpinned.pinned = false;
        PopupSnapshot visiblePinned{};
        visiblePinned.visible = true;
        visiblePinned.pinned = true;

        // Keyboard-only idle: neither mouse hook nor mouse-move tracking needed!
        EXPECT_TRUE(sm.isEnabled());
        EXPECT_TRUE(!sm.hasMouseTriggerConfigured());
        EXPECT_TRUE(!sm.needsMouseHook(hidden));
        EXPECT_TRUE(!sm.needsMouseMoveTracking(hidden));

        // Popup visible unpinned: needs both mouse hook (click-outside/wheel) and move tracking (auto-leave)
        EXPECT_TRUE(sm.needsMouseHook(visibleUnpinned));
        EXPECT_TRUE(sm.needsMouseMoveTracking(visibleUnpinned));

        // Popup pinned: still needs mouse hook (wheel scroll), but NOT move tracking
        EXPECT_TRUE(sm.needsMouseHook(visiblePinned));
        EXPECT_TRUE(!sm.needsMouseMoveTracking(visiblePinned));

        // Keyboard hold pending activates both mouse hook and move tracking until released
        HotkeyOps noopOps{};
        noopOps.nowTickMs = [](void*) -> uint64_t { return 1000ULL; };
        noopOps.isVkPhysicallyDown = [](void*, int) -> bool { return true; };
        AppConfig holdCfg = kbOnly;
        holdCfg.shortcutVks = { KeyCode::Alt };
        sm.reset(HotkeyStateMachine::buildHookConfig(holdCfg), true);
        EXPECT_TRUE(!sm.needsMouseHook(hidden));
        sm.handleKey(keyDown(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(sm.isHoldPending());
        EXPECT_TRUE(sm.needsMouseHook(hidden));
        EXPECT_TRUE(sm.needsMouseMoveTracking(hidden));
        sm.handleKey(keyUp(KeyCode::LAlt), noopOps);
        EXPECT_TRUE(!sm.isHoldPending());
        EXPECT_TRUE(!sm.needsMouseHook(hidden));
        EXPECT_TRUE(!sm.needsMouseMoveTracking(hidden));

        // autoDismissOnLeave=false: visible unpinned popup does NOT need move tracking
        AppConfig noAutoLeave = kbOnly;
        noAutoLeave.autoDismissOnLeave = false;
        sm.reset(HotkeyStateMachine::buildHookConfig(noAutoLeave), true);
        EXPECT_TRUE(sm.needsMouseHook(visibleUnpinned));
        EXPECT_TRUE(!sm.needsMouseMoveTracking(visibleUnpinned));

        // Mouse drag trigger configured: needs mouse hook on standby, but NOT mouse-move tracking until drag starts
        AppConfig mouseDrag = kbOnly;
        mouseDrag.paragraphTranslateEnabled = true;
        mouseDrag.paragraphDragVks = { KeyCode::XButton2 };
        sm.reset(HotkeyStateMachine::buildHookConfig(mouseDrag), true);
        EXPECT_TRUE(sm.hasMouseTriggerConfigured());
        EXPECT_TRUE(sm.needsMouseHook(hidden));
        EXPECT_TRUE(!sm.needsMouseMoveTracking(hidden));

        // Paused (enabled=false): ZERO hooks and ZERO move tracking even with popup visible or mouse triggers configured
        AppConfig paused = mouseDrag;
        paused.enabled = false;
        sm.reset(HotkeyStateMachine::buildHookConfig(paused), true);
        EXPECT_TRUE(!sm.isEnabled());
        EXPECT_TRUE(!sm.hasMouseTriggerConfigured());
        EXPECT_TRUE(!sm.needsMouseHook(hidden));
        EXPECT_TRUE(!sm.needsMouseHook(visibleUnpinned));
        EXPECT_TRUE(!sm.needsMouseMoveTracking(visibleUnpinned));
    }
}

void testTouchpadGestureAndCapabilities() {
    // 1) Shared mode parsing & string serialization (cross-platform aliases)
    EXPECT_TRUE(parseTouchpadLookupMode("off") == TouchpadLookupMode::Off);
    EXPECT_TRUE(parseTouchpadLookupMode("force_click") == TouchpadLookupMode::ForceClickOnly);
    EXPECT_TRUE(parseTouchpadLookupMode("quicklook") == TouchpadLookupMode::ThreeFingerOrForce);
    EXPECT_TRUE(parseTouchpadLookupMode("three_finger_tap") == TouchpadLookupMode::ThreeFingerOrForce);
    EXPECT_EQ(touchpadLookupModeToString(TouchpadLookupMode::Off), std::string("off"));
    EXPECT_EQ(touchpadLookupModeToString(TouchpadLookupMode::ForceClickOnly), std::string("force_click"));
    EXPECT_EQ(touchpadLookupModeToString(TouchpadLookupMode::ThreeFingerOrForce), std::string("quicklook"));

    // 2) Parallel single-packet 3-finger tap (staggered touch-down & lift) -> fires ThreeFingerTap
    TouchpadGestureRecognizer rec;
    auto mk = [](uint32_t id, bool tip, bool conf, float x, float y) {
        return TouchpadContact{ id, tip, conf, x, y };
    };
    EXPECT_EQ(rec.processFrame({ 1000, false, { mk(1, true, true, 0.30f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1015, false, { mk(1, true, true, 0.30f, 0.50f), mk(2, true, true, 0.50f, 0.50f), mk(3, true, true, 0.70f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1070, false, { mk(1, true, true, 0.31f, 0.51f), mk(2, true, true, 0.50f, 0.51f), mk(3, true, true, 0.69f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1090, false, { mk(1, false, true, 0.31f, 0.51f), mk(2, true, true, 0.50f, 0.51f), mk(3, false, true, 0.69f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1105, false, { mk(2, false, true, 0.50f, 0.51f) } }), TouchpadGestureEvent::ThreeFingerTap);

    // 3) Cooldown prevents duplicate rapid firing within 260ms, then allows next tap cleanly
    EXPECT_EQ(rec.processFrame({ 1180, false, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 1220, false, {} }), TouchpadGestureEvent::None); // only 115ms since 1105 -> suppressed

    // 4) Hybrid multi-packet Windows Precision Touchpad report (2 slots per HID packet, 3 contacts total)
    EXPECT_EQ(rec.processPacket(1500, 100, 3, false, { mk(10, true, true, 0.25f, 0.45f), mk(11, true, true, 0.45f, 0.45f) }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processPacket(1501, 100, 0, false, { mk(12, true, true, 0.65f, 0.45f) }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processPacket(1580, 180, 3, false, { mk(10, false, true, 0.25f, 0.45f), mk(11, false, true, 0.45f, 0.45f) }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processPacket(1581, 180, 0, false, { mk(12, false, true, 0.65f, 0.45f) }), TouchpadGestureEvent::ThreeFingerTap);

    // 5) Reject 3-finger swipe, 4-finger tap, 2-finger tap, physical clickpad press, palm, and long rest
    // Swipe
    EXPECT_EQ(rec.processFrame({ 2000, false, { mk(1, true, true, 0.30f, 0.50f), mk(2, true, true, 0.50f, 0.50f), mk(3, true, true, 0.70f, 0.50f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 2060, false, { mk(1, true, true, 0.30f, 0.35f), mk(2, true, true, 0.50f, 0.35f), mk(3, true, true, 0.70f, 0.35f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 2090, false, {} }), TouchpadGestureEvent::None);
    // 4-finger tap
    EXPECT_EQ(rec.processFrame({ 2500, false, { mk(1, true, true, 0.2f, 0.5f), mk(2, true, true, 0.4f, 0.5f), mk(3, true, true, 0.6f, 0.5f), mk(4, true, true, 0.8f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 2560, false, {} }), TouchpadGestureEvent::None);
    // 2-finger tap
    EXPECT_EQ(rec.processFrame({ 3000, false, { mk(1, true, true, 0.4f, 0.5f), mk(2, true, true, 0.6f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 3050, false, {} }), TouchpadGestureEvent::None);
    // Physical clickpad press
    EXPECT_EQ(rec.processFrame({ 3500, true, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 3560, false, {} }), TouchpadGestureEvent::None);
    // Palm contact (confident == false)
    EXPECT_EQ(rec.processFrame({ 4000, false, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f), mk(4, true, false, 0.1f, 0.9f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 4060, false, {} }), TouchpadGestureEvent::None);
    // Long rest (> 340ms)
    EXPECT_EQ(rec.processFrame({ 4500, false, { mk(1, true, true, 0.3f, 0.5f), mk(2, true, true, 0.5f, 0.5f), mk(3, true, true, 0.7f, 0.5f) } }), TouchpadGestureEvent::None);
    EXPECT_EQ(rec.processFrame({ 4920, false, {} }), TouchpadGestureEvent::None);

    // 6) First-run touchpad-capable vs mouse-only defaults + live hardware capability probe safety
    AppConfig tpCfg;
    applyFreshInstallTouchpadDefaults(tpCfg, platform::TouchpadCapabilities{ true, true, false });
    EXPECT_EQ(tpCfg.trackpadLookupGesture, std::string("quicklook"));
    EXPECT_EQ(tpCfg.paragraphDragVks.size(), static_cast<size_t>(2));
    EXPECT_EQ(tpCfg.paragraphDragVks[0], KeyCode::Alt);
    EXPECT_EQ(tpCfg.paragraphDragVks[1], KeyCode::LButton);

    AppConfig deskCfg;
    applyFreshInstallTouchpadDefaults(deskCfg, platform::TouchpadCapabilities{ false, false, false });
    EXPECT_EQ(deskCfg.trackpadLookupGesture, std::string("off"));
    EXPECT_EQ(deskCfg.paragraphDragVks.size(), static_cast<size_t>(1));
    EXPECT_EQ(deskCfg.paragraphDragVks[0], KeyCode::XButton2);

    // Config round-trip accepts "three_finger_tap" alias cleanly and normalizes to "quicklook"
    std::wstring cfgPath = tempTestDirW() + L"hoverdict_tp_cfg_test.json";
    tpCfg.trackpadLookupGesture = "three_finger_tap";
    EXPECT_TRUE(saveConfig(cfgPath, tpCfg));
    AppConfig loadedTp;
    EXPECT_TRUE(loadConfig(cfgPath, loadedTp));
    EXPECT_EQ(loadedTp.trackpadLookupGesture, std::string("quicklook"));
    removeFileIfExistsW(cfgPath);

    // Live hardware detection must be safe & self-consistent on any host
    auto liveCaps = platform::detectTouchpadCapabilities();
    if (!liveCaps.hasTouchpad) {
        EXPECT_TRUE(!liveCaps.supportsThreeFingerTap && !liveCaps.supportsForceClick);
    }

    // 7) DualStreamAudioMixer16k & IdleSilencePacer16k behavioral invariants (Both mode + pause heartbeat)
    {
        DualStreamAudioMixer16k mixer;
        std::vector<int16_t> sys20ms(320, 4000);  // 20ms @ 16 kHz
        std::vector<int16_t> mic10ms(160, 2000);  // 10ms @ 16 kHz
        std::vector<int16_t> out;

        // Tick 1 (t=100ms): sys pushes 320 samples, mic pushes 160 -> mixes 160 lock-step (zero mid-speech 0-holes!)
        mixer.pushSystem(sys20ms.data(), sys20ms.size(), 100);
        mixer.pushMic(mic10ms.data(), mic10ms.size(), 100);
        mixer.drainReady(100, true, true, out);
        EXPECT_EQ(out.size(), static_cast<size_t>(160));
        for (int16_t s : out) EXPECT_EQ(s, static_cast<int16_t>(6000));

        // Tick 2 (t=110ms): only mic pushes its second 10ms packet -> mixes remaining 160 sys + 160 mic seamlessly!
        mixer.pushMic(mic10ms.data(), mic10ms.size(), 110);
        mixer.drainReady(110, true, true, out);
        EXPECT_EQ(out.size(), static_cast<size_t>(160));
        for (int16_t s : out) EXPECT_EQ(s, static_cast<int16_t>(6000));

        // Loopback pauses (no more pushSystem), mic keeps pushing at t=125ms & t=145ms (>=32ms since lastSysPush=100ms)
        mixer.pushMic(mic10ms.data(), mic10ms.size(), 125);
        mixer.drainReady(125, true, true, out);
        EXPECT_TRUE(out.empty()); // < 32ms skew wait: holds 10ms briefly in case loopback packet is slightly late
        mixer.pushMic(mic10ms.data(), mic10ms.size(), 145);
        mixer.drainReady(145, true, true, out);
        EXPECT_EQ(out.size(), static_cast<size_t>(320)); // Both mic packets flushed cleanly with 0-padded loopback!
        for (int16_t s : out) EXPECT_EQ(s, static_cast<int16_t>(2000));

        // IdleSilencePacer16k delivers exact 1.0x wall-clock silence across 16ms polling ticks
        IdleSilencePacer16k pacer;
        pacer.onRealSamples(1000);
        size_t totalSil = 0;
        for (uint64_t t = 1016; t <= 1496; t += 16) {
            totalSil += pacer.pollSilenceSamples(t);
        }
        // 496ms elapsed @ 16 samples/ms = 7936 samples (within one 16ms poll tick of 1.0x real-time)
        EXPECT_TRUE(totalSil >= 7600u && totalSil <= 8000u);

        // StreamingResampler16k::processSilence preserves fractional 44.1->16kHz phase across packets
        StreamingResampler16k rs;
        std::vector<int16_t> silOut;
        for (int pkt = 0; pkt < 100; ++pkt) {
            rs.processSilence(441, 44100, silOut); // 100 * 10ms = 1.000s -> 16000 samples
        }
        EXPECT_TRUE(silOut.size() >= 15999u && silOut.size() <= 16001u);

        // Regression: 256-sample chunk @ 48 kHz hits exact boundary `srcPhase == 255.0 == frameCount - 1`
        // (must clamp i1 to frameCount - 1 without reading past mono[255]).
        StreamingResampler16k rs48;
        std::vector<int16_t> sil48;
        rs48.processSilence(256, 48000, sil48);
        EXPECT_EQ(sil48.size(), static_cast<size_t>(86));
        for (int16_t s : sil48) EXPECT_EQ(s, static_cast<int16_t>(0));
    }

    // 8) LookupOrchestrator direct Live Caption hit skips screen capture & notifyPopupHidden unfreezes pinned popup
    {
        struct FailScreenCapture final : IScreenCapture {
            std::atomic<int> captureCalls{ 0 };
            bool captureAroundCursor(int, int, CapturedImage&) override {
                captureCalls.fetch_add(1, std::memory_order_acq_rel);
                return false;
            }
            bool captureRegion(const RectI&, CapturedImage&) override { return false; }
            void invalidate() override {}
        };
        struct DummyOcr final : IOcrEngine {
            OcrHit recognizeAtCursor(const CapturedImage&, const WordExistsFn&, const OcrPickupOptions&) override {
                return {};
            }
            std::string recognizeRegionText(const CapturedImage&, const OcrPickupOptions&) override { return {}; }
        };
        struct FakePopup final : IPopupPresenter {
            bool visible = false;
            bool pinned = false;
            std::string shownWord;
            std::function<void(bool)> onVisChanged;
            void showOffline(uint64_t, const DictEntry& entry, const OcrHit& hit, const CapturedImage&, const AppConfig&, bool) override {
                visible = true;
                shownWord = !hit.word.empty() ? hit.word : entry.headword;
                if (onVisChanged) onVisChanged(true);
            }
            void showVisionFallbackPending(uint64_t, const CapturedImage&, const AppConfig&) override {}
            void applyAiResult(uint64_t, const AiExplainResult&, const DictEntry*) override {}
            void finishAiPending(uint64_t, bool, const std::string&) override {}
            void showParagraphPending(uint64_t, const RectI&, const CapturedImage&, const AppConfig&, const std::string&) override {}
            void appendParagraphStreamChunk(uint64_t, const std::string&) override {}
            void finishParagraphStream(uint64_t, bool, const std::string&, const std::string&) override {}
            void speakWord() override {}
            void hide() override {
                if (visible) {
                    visible = false;
                    pinned = false;
                    if (onVisChanged) onVisChanged(false);
                }
            }
            bool isPinned() const override { return pinned; }
        };
        struct FakeHighlight final : IWordHighlightPresenter {
            void showWord(uint64_t, const RectI&, uint32_t, const RectI&, const WordBackdropStyle&,
                          const WordContentSignature&, const WordHighlightAnchor&, float, bool) override {}
            bool promoteOrAcknowledgeArmed(uint64_t) override { return true; }
            void cancelUnarmed(uint64_t) override {}
            void onPopupDismissed(bool) override {}
            void hideImmediate() override {}
            bool isVisible() const override { return false; }
            uint64_t activeRequestId() const override { return 0; }
        };

        FailScreenCapture failCap;
        DummyOcr dummyOcr;
        DictManager dictMgr;
        FakePopup popup;
        FakeHighlight highlight;
        AppConfig cfg;
        cfg.ai.enabled = false;
        cfg.ai.provider = "off";
        cfg.autoReadOnHover = false;

        std::mutex evMu;
        std::vector<UiEvent> uiEvents;
        bool captionFrozen = false;

        LookupOrchestrator orch;
        popup.onVisChanged = [&](bool vis) {
            if (!vis) orch.notifyPopupHidden();
        };
        orch.attach({
            &failCap, &dummyOcr, nullptr, &dictMgr, &popup, &highlight, &cfg,
            [&](UiEvent ev) {
                std::lock_guard<std::mutex> lk(evMu);
                uiEvents.push_back(std::move(ev));
            },
            nullptr, nullptr, nullptr, nullptr, nullptr,
            [](int cx, int cy, OcrHit& outHit) {
                outHit.found = true;
                outHit.rawToken = "ephemeral";
                outHit.word = "ephemeral";
                outHit.sentence = "Live caption ephemeral subtitle.";
                outHit.hasSentenceContext = true;
                outHit.wordRect = { cx - 20, cy - 8, cx + 20, cy + 8 };
                return true;
            },
            [&](bool frozen) { captionFrozen = frozen; }
        });
        orch.start();

        orch.onHoldTriggeredAt(400, 300);
        EXPECT_TRUE(captionFrozen);

        const uint64_t deadline = platform::monotonicMs() + 2000ULL;
        while (platform::monotonicMs() < deadline) {
            std::vector<UiEvent> batch;
            {
                std::lock_guard<std::mutex> lk(evMu);
                batch.swap(uiEvents);
            }
            for (auto& ev : batch) {
                if (ev.kind == UiEvent::Kind::OfflineReady && ev.offline) {
                    orch.handleOfflineReady(std::move(ev.offline));
                }
            }
            if (popup.visible) break;
            platform::sleepMs(5);
        }
        EXPECT_TRUE(popup.visible);
        EXPECT_EQ(popup.shownWord, std::string("ephemeral"));
        EXPECT_EQ(failCap.captureCalls.load(std::memory_order_acquire), 0); // Zero screen capture calls!

        // Pinning keeps popup open & caption frozen on mouse-leave dismiss, while closing via [X] (popup.hide) unfreezes!
        popup.pinned = true;
        orch.onPopupDismissed(false);
        EXPECT_TRUE(popup.visible);
        EXPECT_TRUE(captionFrozen);

        popup.hide();
        EXPECT_TRUE(!popup.visible);
        EXPECT_TRUE(!captionFrozen);

        orch.stop();
    }
}
