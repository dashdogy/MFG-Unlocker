// menuinput.1: what the game reads while the menu holds input (menu_input_gate_policy.h).
#include "menu_input_gate_policy.h"
#include <cstdio>
#include <vector>
using namespace menu_input_gate;

namespace
{
RAWINPUT MousePacket(USHORT flags, LONG x, LONG y, USHORT buttons, USHORT data = 0)
{
    RAWINPUT input{};
    input.header.dwType = RIM_TYPEMOUSE;
    input.header.dwSize = static_cast<DWORD>(offsetof(RAWINPUT, data) + sizeof(RAWMOUSE));
    input.data.mouse.usFlags = flags;
    input.data.mouse.lLastX = x;
    input.data.mouse.lLastY = y;
    input.data.mouse.usButtonFlags = buttons;
    input.data.mouse.usButtonData = data;
    return input;
}

RAWINPUT KeyPacket(USHORT vkey, bool up, UINT message)
{
    RAWINPUT input{};
    input.header.dwType = RIM_TYPEKEYBOARD;
    input.header.dwSize = static_cast<DWORD>(offsetof(RAWINPUT, data) + sizeof(RAWKEYBOARD));
    input.data.keyboard.VKey = vkey;
    input.data.keyboard.MakeCode = static_cast<USHORT>(MapVirtualKeyW(vkey, MAPVK_VK_TO_VSC));
    input.data.keyboard.Flags = up ? RI_KEY_BREAK : RI_KEY_MAKE;
    input.data.keyboard.Message = message;
    return input;
}

DIDEVICEOBJECTDATA Event(DWORD offset, DWORD data, DWORD sequence)
{
    DIDEVICEOBJECTDATA event{};
    event.dwOfs = offset;
    event.dwData = data;
    event.dwSequence = sequence;
    return event;
}
}

int main()
{
    unsigned checks = 0, failures = 0;
    auto check = [&](bool passed, const char* reason) {
        ++checks;
        std::printf("%s %s\n", passed ? "PASS" : "FAIL", reason);
        if (!passed) ++failures;
    };

    // When the gate holds.
    const Holding both = Decide(true, true, true, 0);
    const Holding mouseOnly = Decide(true, true, false, 0);
    check(!Decide(false, true, true, VK_INSERT).Any(),
        "a closed menu, a game in the background or the module's own read holds nothing");
    check(both.mouse && both.keyboard && !both.passKey, "the open menu holds the mouse and the keyboard");
    check(mouseOnly.mouse && !mouseOnly.keyboard, "each device follows the menu's own want flag");
    check(Decide(true, true, true, VK_INSERT).passKey == VK_INSERT && !Decide(true, true, false, VK_INSERT).passKey
        && !Decide(true, true, true, -1).passKey && !Decide(true, true, true, 0x1FF).passKey,
        "OptiScaler's menu key passes only while the keyboard is held, and only a real key");

    // DirectInput devices: the menu takes the mouse and the keyboard, never a controller.
    check(Kind(DI8DEVTYPE_MOUSE | (DI8DEVTYPEMOUSE_UNKNOWN << 8)) == Device::eMouse
        && Kind(DI8DEVTYPE_SCREENPOINTER) == Device::eMouse, "a mouse and a screen pointer are the menu's mouse");
    check(Kind(DI8DEVTYPE_KEYBOARD | (DI8DEVTYPEKEYBOARD_PCENH << 8)) == Device::eKeyboard,
        "a keyboard is the menu's keyboard");
    check(Kind(DI8DEVTYPE_GAMEPAD) == Device::eOther && Kind(DI8DEVTYPE_JOYSTICK) == Device::eOther
        && Kind(DI8DEVTYPE_DRIVING) == Device::eOther && Kind(DI8DEVTYPE_1STPERSON) == Device::eOther,
        "gamepads, joysticks and wheels are never held");
    check(Holds(both, Device::eMouse) && Holds(both, Device::eKeyboard) && !Holds(both, Device::eOther),
        "the open menu holds DirectInput's mouse and keyboard, not its controllers");
    check(!Holds(mouseOnly, Device::eKeyboard) && !Holds(Holding{}, Device::eMouse),
        "a device the menu does not take reads unchanged");

    // GetDeviceState.
    DIMOUSESTATE2 mouseState{};
    mouseState.lX = 12; mouseState.lY = -7; mouseState.lZ = 120; mouseState.rgbButtons[0] = 0x80;
    NeutralState(&mouseState, sizeof(mouseState));
    bool still = !mouseState.lX && !mouseState.lY && !mouseState.lZ;
    for (BYTE button : mouseState.rgbButtons) still = still && !button;
    check(still, "a held DirectInput mouse state has no motion, wheel or button");
    BYTE keys[256]{};
    keys[DIK_W] = keys[DIK_SPACE] = keys[DIK_LSHIFT] = 0x80;
    NeutralState(keys, sizeof(keys));
    bool up = true;
    for (BYTE key : keys) up = up && !key;
    check(up, "a held DirectInput keyboard state has every key up (W held as the menu opened is up)");

    // GetDeviceData: only releases, in order, at the call's stride.
    std::vector<DIDEVICEOBJECTDATA> events{Event(DIMOFS_X, 5, 1), Event(DIMOFS_BUTTON0, 0x80, 2),
        Event(DIMOFS_Y, DWORD(-3), 3), Event(DIMOFS_BUTTON1, 0, 4), Event(DIMOFS_Z, 120, 5),
        Event(DIMOFS_BUTTON0, 0, 6)};
    DWORD kept = KeepReleases(events.data(), static_cast<DWORD>(events.size()), sizeof(DIDEVICEOBJECTDATA));
    check(kept == 2 && events[0].dwOfs == DIMOFS_BUTTON1 && events[0].dwSequence == 4
        && events[1].dwOfs == DIMOFS_BUTTON0 && events[1].dwSequence == 6,
        "held buffered mouse data keeps the two releases in order: no motion, wheel or press");
    std::vector<DIDEVICEOBJECTDATA> keyEvents{Event(DIK_W, 0, 1), Event(DIK_E, 0x80, 2), Event(DIK_E, 0, 3)};
    kept = KeepReleases(keyEvents.data(), static_cast<DWORD>(keyEvents.size()), sizeof(DIDEVICEOBJECTDATA));
    check(kept == 2 && keyEvents[0].dwOfs == DIK_W && keyEvents[1].dwOfs == DIK_E && keyEvents[1].dwSequence == 3,
        "a key held before the menu opened is still released in the game; a press in the menu is not seen");
    struct Dx3 { DWORD offset, data, time, sequence; };
    Dx3 old[3]{{DIMOFS_BUTTON0, 0x80, 0, 1}, {DIMOFS_BUTTON0, 0, 0, 2}, {DIMOFS_X, 4, 0, 3}};
    kept = KeepReleases(old, 3, sizeof(Dx3));
    check(kept == 1 && old[0].sequence == 2, "DirectInput 3's 16-byte events are read at their own stride");
    check(KeepReleases(events.data(), 2, 6) == 0, "a stride without dwData keeps nothing");
    check(KeepReleases(events.data(), 0, sizeof(DIDEVICEOBJECTDATA)) == 0, "an empty read stays empty");

    // Raw input packets.
    RAWINPUT packet = MousePacket(MOUSE_MOVE_RELATIVE, 9, -4,
        RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_UP | RI_MOUSE_WHEEL, 120);
    check(NeutralPacket(&packet, packet.header.dwSize, both) == Held::eMouse
        && !packet.data.mouse.lLastX && !packet.data.mouse.lLastY
        && packet.data.mouse.usButtonFlags == RI_MOUSE_RIGHT_BUTTON_UP && !packet.data.mouse.usButtonData,
        "a held raw mouse packet keeps its release and loses its motion, press and wheel");
    packet = MousePacket(MOUSE_MOVE_ABSOLUTE | MOUSE_VIRTUAL_DESKTOP, 30000, 20000, 0);
    check(NeutralPacket(&packet, packet.header.dwSize, both) == Held::eMouse
        && packet.data.mouse.usFlags == MOUSE_MOVE_RELATIVE && !packet.data.mouse.lLastX,
        "an absolute packet (tablet, remote desktop) becomes no motion rather than a jump to 0, 0");
    packet = MousePacket(MOUSE_MOVE_RELATIVE, 0, 0, RI_MOUSE_BUTTON_4_UP);
    check(NeutralPacket(&packet, packet.header.dwSize, both) == Held::eNothing
        && packet.data.mouse.usButtonFlags == RI_MOUSE_BUTTON_4_UP, "a release alone passes unchanged");
    packet = MousePacket(MOUSE_MOVE_RELATIVE, 9, -4, RI_MOUSE_LEFT_BUTTON_DOWN);
    check(NeutralPacket(&packet, packet.header.dwSize, Decide(true, false, true, 0)) == Held::eNothing
        && packet.data.mouse.lLastX == 9 && packet.data.mouse.usButtonFlags == RI_MOUSE_LEFT_BUTTON_DOWN,
        "the mouse reads unchanged while the menu does not take it");

    packet = KeyPacket('W', false, WM_KEYDOWN);
    check(NeutralPacket(&packet, packet.header.dwSize, both) == Held::eKey
        && (packet.data.keyboard.Flags & RI_KEY_BREAK) && packet.data.keyboard.Message == WM_KEYUP
        && packet.data.keyboard.VKey == 'W', "a held key press reaches the game as that key's release");
    packet = KeyPacket(VK_MENU, false, WM_SYSKEYDOWN);
    packet.data.keyboard.Flags |= RI_KEY_E0;
    check(NeutralPacket(&packet, packet.header.dwSize, both) == Held::eKey
        && packet.data.keyboard.Message == WM_SYSKEYUP && packet.data.keyboard.Flags == (RI_KEY_BREAK | RI_KEY_E0),
        "a system key press becomes its system release and keeps its extended flag");
    packet = KeyPacket('W', true, WM_KEYUP);
    check(NeutralPacket(&packet, packet.header.dwSize, both) == Held::eNothing
        && packet.data.keyboard.Message == WM_KEYUP, "a key release passes unchanged");
    packet = KeyPacket(VK_INSERT, false, WM_KEYDOWN);
    check(NeutralPacket(&packet, packet.header.dwSize, Decide(true, true, true, VK_INSERT)) == Held::eNothing
        && !(packet.data.keyboard.Flags & RI_KEY_BREAK), "OptiScaler's menu key press still reaches OptiScaler");
    packet = KeyPacket('W', false, WM_KEYDOWN);
    check(NeutralPacket(&packet, packet.header.dwSize, Holding{}) == Held::eNothing
        && !(packet.data.keyboard.Flags & RI_KEY_BREAK), "nothing changes once the menu closed");

    RAWINPUT hid{};
    hid.header.dwType = RIM_TYPEHID;
    hid.header.dwSize = sizeof(RAWINPUTHEADER) + 16;
    hid.data.hid.dwSizeHid = 8;
    hid.data.hid.dwCount = 1;
    hid.data.hid.bRawData[0] = 0x5A;
    check(NeutralPacket(&hid, hid.header.dwSize, both) == Held::eNothing && hid.data.hid.bRawData[0] == 0x5A,
        "a game controller's packet is never held");
    packet = MousePacket(MOUSE_MOVE_RELATIVE, 9, -4, 0);
    check(NeutralPacket(&packet, sizeof(RAWINPUTHEADER) + 4, both) == Held::eNothing && packet.data.mouse.lLastX == 9
        && NeutralPacket(nullptr, 64, both) == Held::eNothing,
        "a packet shorter than its data is left alone");

    // GetRawInputBuffer: packets on 8-byte boundaries, bounded by the buffer.
    alignas(8) unsigned char buffer[512]{};
    const RAWINPUT parts[3]{MousePacket(MOUSE_MOVE_RELATIVE, 3, 3, RI_MOUSE_LEFT_BUTTON_DOWN),
        KeyPacket('A', false, WM_KEYDOWN), MousePacket(MOUSE_MOVE_RELATIVE, 0, 0, RI_MOUSE_LEFT_BUTTON_UP)};
    size_t offsets[3]{};
    size_t at = 0;
    for (size_t index = 0; index < 3; ++index)
    {
        offsets[index] = at;
        std::memcpy(buffer + at, &parts[index], parts[index].header.dwSize);
        at = (at + parts[index].header.dwSize + 7) & ~size_t(7);
    }
    BufferHeld held = NeutralBuffer(buffer, sizeof(buffer), 3, both);
    RAWINPUT first{}, second{}, third{};
    std::memcpy(&first, buffer + offsets[0], parts[0].header.dwSize);
    std::memcpy(&second, buffer + offsets[1], parts[1].header.dwSize);
    std::memcpy(&third, buffer + offsets[2], parts[2].header.dwSize);
    check(held.mouse == 1 && held.keys == 1 && !first.data.mouse.lLastX && !first.data.mouse.usButtonFlags
        && (second.data.keyboard.Flags & RI_KEY_BREAK) && third.data.mouse.usButtonFlags == RI_MOUSE_LEFT_BUTTON_UP,
        "a held raw input buffer: every packet found at its boundary, presses and motion gone, the release kept");
    for (size_t index = 0; index < 3; ++index)
        std::memcpy(buffer + offsets[index], &parts[index], parts[index].header.dwSize);
    held = NeutralBuffer(buffer, offsets[1] + 8, 3, both);
    std::memcpy(&second, buffer + offsets[1], parts[1].header.dwSize);
    check(held.mouse == 1 && !held.keys && second.data.keyboard.Flags == RI_KEY_MAKE,
        "a packet that does not fit the buffer ends the walk untouched");
    check(!NeutralBuffer(nullptr, 512, 3, both).mouse && !NeutralBuffer(buffer, 512, 0, both).mouse,
        "no buffer or no packets: nothing held");

    // menucursor.1: the pointer a game or DirectInput holds. A 3840x2160 client at the screen's origin.
    const RECT client{0, 0, 3840, 2160};
    check(Parked(POINT{3839, 2159}, client, 2) && Parked(POINT{0, 900}, client, 2) && Parked(POINT{5000, 10}, client, 2)
        && Parked(POINT{-1, -1}, client, 2), "a pointer at a corner, on an edge or outside the client is parked");
    check(!Parked(POINT{1920, 1080}, client, 2) && !Parked(POINT{2, 2}, client, 2) && !Parked(POINT{3837, 2157}, client, 2),
        "a pointer inside the client, clear of its edge, is where the player left it");
    const POINT middle = Centre(client);
    const POINT offsetMiddle = Centre(RECT{100, 50, 1380, 770});
    check(middle.x == 1920 && middle.y == 1080 && offsetMiddle.x == 740 && offsetMiddle.y == 410,
        "the first move of a parked pointer starts from the client's centre, wherever the window is");
    check(ClipHolds(RECT{3839, 2159, 3840, 2160}, client) && ClipHolds(RECT{1919, 1079, 1920, 1080}, client),
        "a one-pixel clip (DirectInput's exclusive mouse) holds the pointer");
    check(!ClipHolds(RECT{0, 0, 3840, 2160}, client) && !ClipHolds(RECT{-3840, 0, 7680, 2160}, client),
        "a clip to the game's window, or no clip (the whole desktop), leaves the menu its pointer");
    check(ClipHolds(RECT{0, 0, 3072, 1728}, client),
        "a clip to part of the client (a DPI-scaled rectangle) holds the pointer");

    std::printf("%s menu-input-gate checks=%u failures=%u\n", failures ? "FAILED" : "COMPLETE", checks, failures);
    return failures ? 10 : 0;
}
