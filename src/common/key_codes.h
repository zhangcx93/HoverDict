#pragma once

namespace hoverdict {

// Platform-neutral virtual key codes used by config.json, HotkeyStateMachine, and UI presets.
// Numeric values match Windows VK_* codes for 100% config backwards compatibility on Windows;
// macOS translates Carbon/CGKeyCode + mouse buttons into these codes at the CGEventTap boundary.
namespace KeyCode {
    constexpr int None        = 0x00;
    constexpr int LButton     = 0x01;
    constexpr int RButton     = 0x02;
    constexpr int MButton     = 0x04;
    constexpr int XButton1    = 0x05;
    constexpr int XButton2    = 0x06;
    constexpr int Tab         = 0x09;
    constexpr int Shift       = 0x10;
    constexpr int Control     = 0x11;
    constexpr int Alt         = 0x12; // Windows Alt (VK_MENU) / macOS Option
    constexpr int CapsLock    = 0x14;
    constexpr int Kana        = 0x15;
    constexpr int ImeOn       = 0x16;
    constexpr int Junja       = 0x17;
    constexpr int Final       = 0x18;
    constexpr int Kanji       = 0x19;
    constexpr int ImeOff      = 0x1A;
    constexpr int Escape      = 0x1B;
    constexpr int Convert     = 0x1C;
    constexpr int NonConvert  = 0x1D;
    constexpr int Accept      = 0x1E;
    constexpr int ModeChange  = 0x1F;
    constexpr int Space       = 0x20;
    constexpr int Super       = 0x5B; // Windows Left Win / macOS Left Command (⌘)
    constexpr int RSuper      = 0x5C; // Windows Right Win / macOS Right Command
    constexpr int F1          = 0x70;
    constexpr int F7          = 0x76;
    constexpr int F8          = 0x77;
    constexpr int F9          = 0x78;
    constexpr int F12         = 0x7B;
    constexpr int LShift      = 0xA0;
    constexpr int RShift      = 0xA1;
    constexpr int LControl    = 0xA2;
    constexpr int RControl    = 0xA3;
    constexpr int LAlt        = 0xA4;
    constexpr int RAlt        = 0xA5;
    constexpr int Grave       = 0xC0; // ` / ~
    constexpr int ProcessKey  = 0xE5;
    constexpr int Packet      = 0xE7;
    constexpr int NoName      = 0xFC;
    constexpr int VendorMax   = 0xFF;
} // namespace KeyCode

} // namespace hoverdict
