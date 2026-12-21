#pragma once
#include "menu_input_gate_policy.h"

namespace menu_input_gate
{
// Render thread, at each menu opening. On a thread of its own, the first opening puts the gate on the process's raw
// input reads (user32 GetRawInputData and GetRawInputBuffer) and its pointer moves and clips (SetCursorPos and
// ClipCursor, menucursor.1), and the first opening after the process loaded
// System32 dinput8.dll puts it on DirectInput's device reads (GetDeviceState and GetDeviceData of the mouse and
// keyboard tables, ANSI and Unicode). The hooks stay for the process's lifetime and hold nothing while the menu does
// not hold input.
void Arm() noexcept;
// Render thread, at each menu closing: logs what the gate kept from the game while the menu was open.
void ReportClosed() noexcept;
}

namespace single_overlay
{
// What the menu holds now (overlay_platform.cpp). Called on the game's input threads, inside its DirectInput and raw
// input reads: lock-free, and nothing at all while the menu is closed.
menu_input_gate::Holding MenuInputHolding() noexcept;
// menucursor.1: a cursor clip asked for while the menu holds the mouse, put back when the menu closes
// (overlay_platform.cpp, the same record the executable's ClipCursor import keeps).
void MenuRecordClip(const RECT& clip) noexcept;
}
