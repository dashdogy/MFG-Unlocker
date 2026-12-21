#pragma once
// menuinput.1: what the game reads while the menu holds input.
//
// The menu takes the mouse and the keyboard. It never takes the controller (its navigation is keyboard and mouse
// only, ImGuiConfigFlags_NavEnableGamepad stays off), so gamepads, joysticks and XInput are never held. While the
// menu holds a device, the game's own reads of it answer as if nobody touched it:
//  - DirectInput (IDirectInputDevice8 GetDeviceState): no key or button down and no relative motion;
//  - DirectInput buffered data (GetDeviceData): only releases, in their order;
//  - raw input (GetRawInputData, GetRawInputBuffer): mouse packets without motion, wheel or presses, and each key
//    press turned into the release of the same key.
// Releases still reach the game, so a key or button held as the menu opens does not stay down in the game
// (keyrelease.1's rule for window messages). Nothing is stored: as soon as the menu closes, or the game leaves the
// foreground, the gate holds nothing and every read is the device's own again.
#include <Windows.h>
#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace menu_input_gate
{
struct Holding
{
    bool mouse = false;
    bool keyboard = false;
    // A virtual key raw input still delivers while the keyboard is held: OptiScaler's menu key beside its menu,
    // which the menu's window procedure lets through to OptiScaler and the game. 0 = none.
    int passKey = 0;
    bool Any() const noexcept { return mouse || keyboard; }
};

// held: the menu holds input now (open, the game in the foreground, not one of this module's own reads). The want
// flags are the menu's: which devices it takes this frame.
inline Holding Decide(bool held, bool wantMouse, bool wantKeyboard, int passKey) noexcept
{
    if (!held) return {};
    Holding holding;
    holding.mouse = wantMouse;
    holding.keyboard = wantKeyboard;
    holding.passKey = wantKeyboard && passKey > 0 && passKey < 0xFF ? passKey : 0;
    return holding;
}

enum class Device { eOther, eMouse, eKeyboard };

// DIDEVCAPS::dwDevType. A screen pointer (pen, touch screen) moves the menu's cursor like a mouse.
inline Device Kind(DWORD deviceType) noexcept
{
    switch (GET_DIDEVICE_TYPE(deviceType))
    {
    case DI8DEVTYPE_MOUSE: case DI8DEVTYPE_SCREENPOINTER: return Device::eMouse;
    case DI8DEVTYPE_KEYBOARD: return Device::eKeyboard;
    default: return Device::eOther;
    }
}

inline bool Holds(const Holding& holding, Device device) noexcept
{
    return (device == Device::eMouse && holding.mouse) || (device == Device::eKeyboard && holding.keyboard);
}

// GetDeviceState: every key and button up, no relative motion (the default axis mode of a DirectInput mouse).
inline void NeutralState(void* data, size_t bytes) noexcept
{
    if (data && bytes) std::memset(data, 0, bytes);
}

// GetDeviceData: keeps the releases in order and returns how many remain. A key or button reports 0x80 down and 0
// up; DirectInput buffers no motion of 0, so dwData 0 is a release. stride is the call's cbObjectData.
inline DWORD KeepReleases(void* events, DWORD count, DWORD stride) noexcept
{
    constexpr size_t kData = offsetof(DIDEVICEOBJECTDATA, dwData);
    // A layout without dwData shows no release: nothing is kept.
    if (!events || stride < kData + sizeof(DWORD)) return 0;
    auto* base = static_cast<unsigned char*>(events);
    DWORD kept = 0;
    for (DWORD index = 0; index < count; ++index)
    {
        unsigned char* event = base + size_t(index) * stride;
        DWORD data = 0;
        std::memcpy(&data, event + kData, sizeof(data));
        if (data) continue;
        if (kept != index) std::memmove(base + size_t(kept) * stride, event, stride);
        ++kept;
    }
    return kept;
}

constexpr USHORT kRawReleases = RI_MOUSE_BUTTON_1_UP | RI_MOUSE_BUTTON_2_UP | RI_MOUSE_BUTTON_3_UP
    | RI_MOUSE_BUTTON_4_UP | RI_MOUSE_BUTTON_5_UP;

// A raw mouse packet without motion, wheel or presses; its releases stay. True when that changed it.
inline bool NeutralMouse(RAWMOUSE& mouse) noexcept
{
    const bool changed = mouse.lLastX || mouse.lLastY || (mouse.usFlags & MOUSE_MOVE_ABSOLUTE)
        || (mouse.usButtonFlags & ~kRawReleases) || mouse.ulRawButtons;
    // Relative with no motion: an absolute packet (tablet, remote desktop) must not move the cursor to 0, 0.
    mouse.usFlags = MOUSE_MOVE_RELATIVE;
    mouse.lLastX = 0;
    mouse.lLastY = 0;
    mouse.usButtonFlags &= kRawReleases;
    mouse.usButtonData = 0;
    mouse.ulRawButtons = 0;
    return changed;
}

// A key press becomes the release of the same key, so the game sees that key up. True when it was a press.
inline bool NeutralKeyboard(RAWKEYBOARD& keyboard) noexcept
{
    if (keyboard.Flags & RI_KEY_BREAK) return false;
    keyboard.Flags |= RI_KEY_BREAK;
    if (keyboard.Message == WM_KEYDOWN) keyboard.Message = WM_KEYUP;
    else if (keyboard.Message == WM_SYSKEYDOWN) keyboard.Message = WM_SYSKEYUP;
    return true;
}

enum class Held { eNothing, eMouse, eKey };

// One packet of `bytes` (GetRawInputData's result). Game controllers (RIM_TYPEHID) are never held.
inline Held NeutralPacket(void* packet, size_t bytes, const Holding& holding) noexcept
{
    if (!packet || bytes < sizeof(RAWINPUTHEADER)) return Held::eNothing;
    auto& input = *static_cast<RAWINPUT*>(packet);
    const size_t size = bytes < input.header.dwSize ? bytes : input.header.dwSize;
    if (input.header.dwType == RIM_TYPEMOUSE && holding.mouse
        && size >= offsetof(RAWINPUT, data) + sizeof(RAWMOUSE))
        return NeutralMouse(input.data.mouse) ? Held::eMouse : Held::eNothing;
    if (input.header.dwType == RIM_TYPEKEYBOARD && holding.keyboard
        && size >= offsetof(RAWINPUT, data) + sizeof(RAWKEYBOARD)
        && !(holding.passKey && input.data.keyboard.VKey == holding.passKey))
        return NeutralKeyboard(input.data.keyboard) ? Held::eKey : Held::eNothing;
    return Held::eNothing;
}

// menucursor.1: the menu's pointer in a game that holds the hidden pointer. DirectInput's exclusive mouse hides it and
// keeps it in place, as games that park or recentre it do; the menu's arrow then stays wherever it was left, off
// screen at a corner. Screen rectangles and points in the mouse hook's physical pixels; `client` is the game window's
// client area on screen.

// The pointer outside the client area or within `margin` pixels of its edge: parked there by the game or DirectInput.
// The first move of an opening then starts from the client's centre, where the arrow can be seen.
inline bool Parked(POINT cursor, const RECT& client, LONG margin) noexcept
{
    return cursor.x < client.left + margin || cursor.y < client.top + margin
        || cursor.x >= client.right - margin || cursor.y >= client.bottom - margin;
}

inline POINT Centre(const RECT& client) noexcept
{
    return {client.left + (client.right - client.left) / 2, client.top + (client.bottom - client.top) / 2};
}

// A cursor clip that keeps the pointer from reaching all of the client area (DirectInput's exclusive mouse clips it
// to one pixel). A clip that covers the client, such as a game confining the pointer to its window, does not hold it.
inline bool ClipHolds(const RECT& clip, const RECT& client) noexcept
{
    return clip.left > client.left || clip.top > client.top || clip.right < client.right || clip.bottom < client.bottom;
}

struct BufferHeld
{
    uint32_t mouse = 0;
    uint32_t keys = 0;
};

// GetRawInputBuffer: `count` packets in a buffer of `capacity` bytes, each one where NEXTRAWINPUTBLOCK puts it (the
// next 8-byte boundary on x64). Stops at a packet that does not fit the buffer.
inline BufferHeld NeutralBuffer(void* buffer, size_t capacity, UINT count, const Holding& holding) noexcept
{
    BufferHeld held;
    auto* const base = static_cast<unsigned char*>(buffer);
    size_t offset = 0;
    for (UINT index = 0; base && index < count; ++index)
    {
        if (capacity < sizeof(RAWINPUTHEADER) || offset > capacity - sizeof(RAWINPUTHEADER)) break;
        DWORD size = 0;
        std::memcpy(&size, base + offset + offsetof(RAWINPUTHEADER, dwSize), sizeof(size));
        if (size < sizeof(RAWINPUTHEADER) || size > capacity - offset) break;
        switch (NeutralPacket(base + offset, size, holding))
        {
        case Held::eMouse: ++held.mouse; break;
        case Held::eKey: ++held.keys; break;
        default: break;
        }
        const uintptr_t end = reinterpret_cast<uintptr_t>(base + offset) + size;
        offset = ((end + sizeof(uint64_t) - 1) & ~uintptr_t(sizeof(uint64_t) - 1)) - reinterpret_cast<uintptr_t>(base);
    }
    return held;
}
}
