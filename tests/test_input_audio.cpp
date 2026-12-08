#include "test_harness.h"

#include "common/types.h"
#include "input/hotkey_monitor.h"
#include "ui/speaker_controller.h"

#include <array>
#include <string>
#include <vector>

using namespace hoverdict;

void testHotkeyMonitorReliability() {
    struct MockEnv {
        uint64_t nowMs = 1000;
        std::array<bool, 256> physDown{};
        POINT cursor{ 500, 400 };
        bool timerActive = false;
        int timerSetCount = 0;
        struct Ev { UINT msg; int x; int y; };
        std::vector<Ev> events;

        int countMsg(UINT msg) const {
            int n = 0;
            for (const auto& e : events) if (e.msg == msg) ++n;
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
        h.getCursorPos = [](void* c) -> POINT { return static_cast<MockEnv*>(c)->cursor; };
        h.postEvent = [](void* c, UINT msg, WPARAM wp, LPARAM lp) {
            static_cast<MockEnv*>(c)->events.push_back({
                msg, static_cast<int>(static_cast<intptr_t>(wp)), static_cast<int>(static_cast<intptr_t>(lp))
            });
        };
        h.setHoldTimer = [](void* c, UINT) { auto* e = static_cast<MockEnv*>(c); e->timerActive = true; ++e->timerSetCount; };
        h.killHoldTimer = [](void* c) { static_cast<MockEnv*>(c)->timerActive = false; };
        return h;
    };

    auto pressChord = [](HotkeyMonitor& hm, MockEnv& env) {
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL); env.physDown[VK_CONTROL] = true; env.nowMs += 10;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LSHIFT);   env.physDown[VK_SHIFT] = true;   env.nowMs += 10;
        hm.feedKeyForTest(WM_SYSKEYDOWN, VK_LMENU); env.physDown[VK_MENU] = true;
    };
    auto releaseChord = [](HotkeyMonitor& hm, MockEnv& env) {
        env.physDown[VK_MENU] = false;    hm.feedKeyForTest(WM_SYSKEYUP, VK_LMENU); env.nowMs += 10;
        env.physDown[VK_SHIFT] = false;   hm.feedKeyForTest(WM_KEYUP, VK_LSHIFT);   env.nowMs += 10;
        env.physDown[VK_CONTROL] = false; hm.feedKeyForTest(WM_KEYUP, VK_LCONTROL);
    };

    // 1) Idle middle-click & mouse Back/Forward buttons must not poison contaminated_
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedMouseForTest(WM_MBUTTONDOWN, env.cursor); env.nowMs += 40;
        hm.feedMouseForTest(WM_MBUTTONUP, env.cursor);   env.nowMs += 500;
        hm.feedMouseForTest(WM_XBUTTONDOWN, env.cursor, MAKEWPARAM(0, XBUTTON1)); env.nowMs += 40;
        hm.feedMouseForTest(WM_XBUTTONUP, env.cursor, MAKEWPARAM(0, XBUTTON1));   env.nowMs += 10000;

        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_PREFETCH), 1);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);
    }

    // 2) Missed KEYUP of non-target key (Win+L) must not block next combo
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedKeyForTest(WM_KEYDOWN, VK_LWIN); env.physDown[VK_LWIN] = true; env.nowMs += 15;
        hm.feedKeyForTest(WM_KEYDOWN, 'L');     env.physDown['L'] = true;
        env.physDown[VK_LWIN] = false; env.physDown['L'] = false; env.nowMs += 60000;

        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_PREFETCH), 1);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);
    }

    // 3) Missed KEYUP of target key itself recovers on next press
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        pressChord(hm, env); env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);

        env.physDown[VK_MENU] = false;  hm.feedKeyForTest(WM_SYSKEYUP, VK_LMENU);
        env.physDown[VK_SHIFT] = false; hm.feedKeyForTest(WM_KEYUP, VK_LSHIFT);
        env.physDown[VK_CONTROL] = false;
        env.nowMs += 5000; env.clearEvents();

        env.physDown[VK_CONTROL] = true; hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL); env.nowMs += 10;
        env.physDown[VK_SHIFT] = true;   hm.feedKeyForTest(WM_KEYDOWN, VK_LSHIFT);   env.nowMs += 10;
        env.physDown[VK_MENU] = true;    hm.feedKeyForTest(WM_SYSKEYDOWN, VK_LMENU);
        EXPECT_TRUE(env.timerActive);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_PREFETCH), 1);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);
    }

    // 4) Genuine Ctrl+C and Ctrl+MiddleClick must not misfire while Ctrl stays held
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; cfg.shortcutVks = { VK_CONTROL }; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL); env.physDown[VK_CONTROL] = true; env.nowMs += 40;
        hm.feedKeyForTest(WM_KEYDOWN, 'C');         env.physDown['C'] = true;        env.nowMs += 40;
        env.physDown['C'] = false; hm.feedKeyForTest(WM_KEYUP, 'C');
        EXPECT_TRUE(!env.timerActive);
        env.nowMs += 300; hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL);
        EXPECT_TRUE(!env.timerActive);

        env.physDown[VK_CONTROL] = false; hm.feedKeyForTest(WM_KEYUP, VK_LCONTROL); env.nowMs += 100;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL); env.physDown[VK_CONTROL] = true;
        EXPECT_TRUE(env.timerActive);
        hm.feedMouseForTest(WM_MBUTTONDOWN, env.cursor);
        EXPECT_TRUE(!env.timerActive);
        env.physDown[VK_CONTROL] = false; hm.feedKeyForTest(WM_KEYUP, VK_LCONTROL);

        env.nowMs += 50;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL); env.physDown[VK_CONTROL] = true;
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
    }

    // 5) Auxiliary/IME/vendor keys must never poison combo state
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedKeyForTest(WM_KEYDOWN, 0xFF);
        hm.feedKeyForTest(WM_KEYDOWN, VK_PACKET);
        hm.feedKeyForTest(WM_KEYDOWN, VK_PROCESSKEY);
        env.nowMs += 50;
        pressChord(hm, env);
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);
    }

    // 6) Cursor glides >64px while starting chord, then settles -> restarts hold & triggers
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        env.cursor = { 400, 400 };
        pressChord(hm, env);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_PREFETCH), 1);
        int setsBeforeMove = env.timerSetCount;

        env.nowMs += 40; env.cursor = { 500, 400 };
        hm.feedMouseForTest(WM_MOUSEMOVE, env.cursor);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_CANCEL_PREFETCH), 1);
        EXPECT_TRUE(env.timerActive && env.timerSetCount > setsBeforeMove);

        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        EXPECT_EQ(env.events.back().x, 500);
        EXPECT_EQ(env.events.back().y, 400);
        releaseChord(hm, env);
    }

    // 7) Paired L/R modifier + replacement popup generation bump
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL); env.physDown[VK_CONTROL] = true;
        hm.feedKeyForTest(WM_KEYDOWN, VK_LSHIFT);   env.physDown[VK_SHIFT] = true;
        hm.feedKeyForTest(WM_KEYDOWN, VK_RSHIFT);
        hm.feedKeyForTest(WM_KEYUP, VK_RSHIFT);
        hm.feedKeyForTest(WM_SYSKEYDOWN, VK_LMENU); env.physDown[VK_MENU] = true;
        EXPECT_TRUE(env.timerActive);
        env.nowMs += 200; hm.fireHoldTimerForTest();
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_TRIGGER), 1);
        releaseChord(hm, env);

        hm.updatePopupState(true, { 100, 100, 300, 250 }, { 120, 80, 180, 100 }, true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 800, 800 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 1);
        hm.updatePopupState(true, { 400, 400, 600, 550 }, { 420, 380, 480, 400 }, true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 10, 10 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 2);
    }
}

void testParagraphDragAndSnipHotkeys() {
    struct MockEnv {
        uint64_t nowMs = 1000;
        uint32_t dpi = 96;
        std::array<bool, 256> physDown{};
        POINT cursor{ 300, 300 };
        bool timerActive = false;
        struct Ev { UINT msg; WPARAM wp; LPARAM lp; };
        std::vector<Ev> events;
        std::vector<int> replayedButtons;

        int countMsg(UINT msg) const {
            int n = 0;
            for (const auto& e : events) if (e.msg == msg) ++n;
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
        h.getCursorPos = [](void* c) -> POINT { return static_cast<MockEnv*>(c)->cursor; };
        h.postEvent = [](void* c, UINT msg, WPARAM wp, LPARAM lp) {
            static_cast<MockEnv*>(c)->events.push_back({ msg, wp, lp });
        };
        h.setHoldTimer = [](void* c, UINT) { static_cast<MockEnv*>(c)->timerActive = true; };
        h.killHoldTimer = [](void* c) { static_cast<MockEnv*>(c)->timerActive = false; };
        h.getDpiAtPoint = [](void* c, POINT) -> uint32_t { return static_cast<MockEnv*>(c)->dpi; };
        h.replayMouseClick = [](void* c, int vk) { static_cast<MockEnv*>(c)->replayedButtons.push_back(vk); };
        return h;
    };

    // 1) Box intention heuristic unit checks (96 DPI and 144 DPI)
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 100, 100 }, 96, 60));
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 114, 108 }, 96, 80));  // shaky click
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 260, 112 }, 96, 150)); // 1D horizontal swipe
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 114, 240 }, 96, 150)); // 1D vertical sliver
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 150, 125 }, 96, 55));  // ultra-fast tiny drift
    EXPECT_TRUE(HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 240, 124 }, 96, 200));  // single-line box
    EXPECT_TRUE(HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 520, 280 }, 96, 350));  // full paragraph box
    EXPECT_TRUE(HotkeyStateMachine::isIntentionalCropBox({ 100, 100, 420, 210 }, 96, 55));   // fast huge box
    // At 150% DPI (144), 45x24 physical px is only 30x16 DIP -> not a box; 120x36 px = 80x24 DIP -> valid box
    EXPECT_TRUE(!HotkeyStateMachine::isIntentionalCropBox({ 0, 0, 45, 24 }, 144, 200));
    EXPECT_TRUE(HotkeyStateMachine::isIntentionalCropBox({ 0, 0, 120, 36 }, 144, 200));

    // 2) Short Mouse5 click (no box) -> swallows raw hook events, does NOT show popup, REPLAYS Forward (VK_XBUTTON2)
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        LRESULT rDown = hm.feedMouseForTest(WM_XBUTTONDOWN, { 400, 300 }, MAKEWPARAM(0, XBUTTON2));
        EXPECT_EQ(rDown, static_cast<LRESULT>(1));
        env.nowMs += 30;
        hm.feedMouseForTest(WM_MOUSEMOVE, { 407, 303 }); // 7x3 tiny hand tremor
        env.nowMs += 30;
        LRESULT rUp = hm.feedMouseForTest(WM_XBUTTONUP, { 407, 303 }, MAKEWPARAM(0, XBUTTON2));
        EXPECT_EQ(rUp, static_cast<LRESULT>(1));

        EXPECT_EQ(env.countMsg(WM_APP_HOOK_REGION_UPDATE), 0);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_REGION_COMMIT), 0);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(1));
        EXPECT_EQ(env.replayedButtons[0], VK_XBUTTON2);
        EXPECT_TRUE(!env.timerActive);
    }

    // 3) Horizontal mouse swipe during Mouse5 click -> still NOT a box -> REPLAYS Forward!
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedMouseForTest(WM_XBUTTONDOWN, { 400, 300 }, MAKEWPARAM(0, XBUTTON2));
        env.nowMs += 40;
        hm.feedMouseForTest(WM_MOUSEMOVE, { 540, 306 });
        env.nowMs += 40;
        hm.feedMouseForTest(WM_XBUTTONUP, { 540, 306 }, MAKEWPARAM(0, XBUTTON2));

        EXPECT_EQ(env.countMsg(WM_APP_HOOK_REGION_COMMIT), 0);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(1));
        EXPECT_EQ(env.replayedButtons[0], VK_XBUTTON2);
    }

    // 4) Intentional Mouse5 box drag (even quick 90ms < 200ms holdMs!) -> commits IMMEDIATELY with 0ms delay, NO Forward replay!
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; cfg.holdMs = 500; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        // Include negative multi-monitor coordinates to verify lossless rect packing!
        LRESULT rDown = hm.feedMouseForTest(WM_XBUTTONDOWN, { -800, 200 }, MAKEWPARAM(0, XBUTTON2));
        EXPECT_EQ(rDown, static_cast<LRESULT>(1));
        env.nowMs += 45;
        hm.feedMouseForTest(WM_MOUSEMOVE, { -420, 360 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_REGION_UPDATE), 1);
        env.nowMs += 45;
        LRESULT rUp = hm.feedMouseForTest(WM_XBUTTONUP, { -420, 360 }, MAKEWPARAM(0, XBUTTON2));
        EXPECT_EQ(rUp, static_cast<LRESULT>(1));

        EXPECT_TRUE(!env.timerActive); // Completely unaffected by holdMs!
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(0)); // Original Forward stopped!
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_REGION_COMMIT), 1);
        RectI committed = unpackHookRect(env.events.back().wp, env.events.back().lp);
        EXPECT_EQ(committed.left, -800);
        EXPECT_EQ(committed.top, 200);
        EXPECT_EQ(committed.right, -420);
        EXPECT_EQ(committed.bottom, 360);
    }

    // 5) Escape while dragging Mouse5 cancels cleanly (no commit, no Forward replay)
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);
        hm.feedMouseForTest(WM_XBUTTONDOWN, { 100, 100 }, MAKEWPARAM(0, XBUTTON2));
        env.nowMs += 50;
        hm.feedMouseForTest(WM_MOUSEMOVE, { 400, 260 });
        LRESULT rEsc = hm.feedKeyForTest(WM_KEYDOWN, VK_ESCAPE);
        EXPECT_EQ(rEsc, static_cast<LRESULT>(1));
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_REGION_CANCEL), 1);
        hm.feedMouseForTest(WM_XBUTTONUP, { 400, 260 }, MAKEWPARAM(0, XBUTTON2));
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_REGION_COMMIT), 0);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(0));
    }

    // 6) Alt + Right-Click Drag preset: normal right-click passes through untouched; Alt+Right-Drag commits box
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg;
        cfg.paragraphDragVks = { VK_MENU, VK_RBUTTON };
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        // Plain right-click without Alt must pass straight through (return 0)
        EXPECT_EQ(hm.feedMouseForTest(WM_RBUTTONDOWN, { 200, 200 }), static_cast<LRESULT>(0));
        EXPECT_EQ(hm.feedMouseForTest(WM_RBUTTONUP,   { 200, 200 }), static_cast<LRESULT>(0));

        // Hold Alt + Right-Drag box -> commits cleanly
        env.physDown[VK_MENU] = true; hm.feedKeyForTest(WM_SYSKEYDOWN, VK_LMENU);
        EXPECT_EQ(hm.feedMouseForTest(WM_RBUTTONDOWN, { 200, 200 }), static_cast<LRESULT>(1));
        env.nowMs += 80;
        hm.feedMouseForTest(WM_MOUSEMOVE, { 520, 340 });
        env.nowMs += 80;
        EXPECT_EQ(hm.feedMouseForTest(WM_RBUTTONUP, { 520, 340 }), static_cast<LRESULT>(1));
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_REGION_COMMIT), 1);
        EXPECT_EQ(env.replayedButtons.size(), static_cast<size_t>(0));
    }

    // 7) Keyboard snip shortcut (Ctrl+Shift+Q) fires immediately (0ms delay), swallows 'Q', ignores auto-repeat
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg;
        cfg.shortcutVks = { VK_CONTROL, VK_SHIFT }; // Even when Ctrl+Shift is hover shortcut!
        cfg.paragraphShortcutVks = { VK_CONTROL, VK_SHIFT, 'Q' };
        HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        env.physDown[VK_CONTROL] = true; hm.feedKeyForTest(WM_KEYDOWN, VK_LCONTROL); env.nowMs += 15;
        env.physDown[VK_SHIFT] = true;   hm.feedKeyForTest(WM_KEYDOWN, VK_LSHIFT);   env.nowMs += 15;
        EXPECT_TRUE(env.timerActive); // Hover hold timer started for Ctrl+Shift

        env.physDown['Q'] = true;
        LRESULT rQDown = hm.feedKeyForTest(WM_KEYDOWN, 'Q');
        EXPECT_EQ(rQDown, static_cast<LRESULT>(1));       // Swallowed so app doesn't type 'Q'
        EXPECT_TRUE(!env.timerActive);                    // Hover hold timer cancelled immediately!
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_SNIP_START), 1);

        // Auto-repeat 'Q' must not re-fire
        env.nowMs += 30;
        EXPECT_EQ(hm.feedKeyForTest(WM_KEYDOWN, 'Q'), static_cast<LRESULT>(1));
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_SNIP_START), 1);

        // Matching 'Q' keyup swallowed cleanly
        env.physDown['Q'] = false;
        EXPECT_EQ(hm.feedKeyForTest(WM_KEYUP, 'Q'), static_cast<LRESULT>(1));
    }

    // 8) Box-drag popup must NOT auto-hide on mouse move until cursor enters popup first
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        const RectI draggedBox{ 200, 200, 700, 440 };
        RectI cardRect{ 712, 200, 1108, 320 };
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);

        // Cursor starts at bottom-right of dragged box and moves far away -> MUST NOT dismiss!
        hm.feedMouseForTest(WM_MOUSEMOVE, { 700, 440 });
        hm.feedMouseForTest(WM_MOUSEMOVE, { 400, 600 });
        hm.feedMouseForTest(WM_MOUSEMOVE, { 50, 900 });
        hm.feedMouseForTest(WM_MOUSEMOVE, { 1600, 50 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 0);

        // Popup grows smoothly while streaming (same generation) -> still must NOT dismiss outside!
        cardRect.bottom = 460;
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/false,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 100, 100 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 0);

        // Cursor enters popup card -> arms auto-leave, stays open inside card and within 44px grace
        hm.feedMouseForTest(WM_MOUSEMOVE, { 850, 280 });
        hm.feedMouseForTest(WM_MOUSEMOVE, { 1140, 280 }); // 32px past right edge (< 44px grace)
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 0);

        // Cursor leaves popup card beyond 44px grace -> now auto-hides cleanly
        hm.feedMouseForTest(WM_MOUSEMOVE, { 500, 280 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 1);
        EXPECT_EQ(env.events.back().wp, static_cast<WPARAM>(DismissReason::AutoLeave));

        // Second box-drag popup (new generation) resets entry requirement; clicking outside or Escape still dismisses unpinned
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 50, 50 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 1);
        hm.feedMouseForTest(WM_LBUTTONDOWN, { 50, 50 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 2);
        EXPECT_EQ(env.events.back().wp, static_cast<WPARAM>(DismissReason::ClickOutside));

        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedKeyForTest(WM_KEYDOWN, VK_ESCAPE);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 3);
        EXPECT_EQ(env.events.back().wp, static_cast<WPARAM>(DismissReason::Escape));
    }

    // 9) Pinned popup never dismisses on mouse leave, click outside, or Escape until unpinned
    {
        MockEnv env; auto hooks = makeHooks(env); AppConfig cfg; HotkeyMonitor hm;
        hm.attachTestHooks(&hooks, cfg);

        const RectI cardRect{ 400, 200, 796, 460 };
        const RectI wordRect{ 420, 170, 500, 192 };
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/false);

        // Pin the popup (same generation)
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false,
                            /*pinned=*/true, /*requireEnterBeforeAutoLeave=*/false);

        hm.feedMouseForTest(WM_MOUSEMOVE, { 50, 50 });
        hm.feedMouseForTest(WM_LBUTTONDOWN, { 50, 50 });
        hm.feedMouseForTest(WM_RBUTTONDOWN, { 50, 50 });
        hm.feedKeyForTest(WM_KEYDOWN, VK_ESCAPE);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 0);

        // Wheel inside pinned popup still scrolls popup; wheel outside passes through
        EXPECT_EQ(hm.feedMouseForTest(WM_MOUSEWHEEL, { 500, 300 }, MAKEWPARAM(0, -120)), static_cast<LRESULT>(1));
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_WHEEL), 1);
        EXPECT_EQ(hm.feedMouseForTest(WM_MOUSEWHEEL, { 50, 50 }, MAKEWPARAM(0, -120)), static_cast<LRESULT>(0));
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 0);

        // Unpin -> moving away now dismisses cleanly
        hm.updatePopupState(true, cardRect, wordRect, /*isNewShow=*/false,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/false);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 50, 50 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 1);

        // Box-drag popup pinned after entering -> stays open until unpinned, then auto-hides on leave
        const RectI draggedBox{ 100, 200, 380, 420 };
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/true,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 770, 220 }); // Enter popup to click Pin
        hm.feedMouseForTest(WM_LBUTTONDOWN, { 770, 220 });
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/false,
                            /*pinned=*/true, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 20, 20 });
        hm.feedMouseForTest(WM_LBUTTONDOWN, { 20, 20 });
        hm.feedKeyForTest(WM_KEYDOWN, VK_ESCAPE);
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 1);

        // Unpin -> moving outside now dismisses cleanly
        hm.updatePopupState(true, cardRect, draggedBox, /*isNewShow=*/false,
                            /*pinned=*/false, /*requireEnterBeforeAutoLeave=*/true);
        hm.feedMouseForTest(WM_MOUSEMOVE, { 20, 20 });
        EXPECT_EQ(env.countMsg(WM_APP_HOOK_DISMISS), 2);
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
