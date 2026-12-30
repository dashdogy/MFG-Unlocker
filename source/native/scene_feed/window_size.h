#pragma once
// A window's client area in the display's own pixels, whatever the process knows of display scaling.
//
// sekirores.1: Windows measures for a process that does not know of display scaling in units of its own. At 125 % a
// window over a 3840 x 2160 display is 3072 x 1728 to it (Sekiro, 26 Dec 2026), while its swap chain has 3840 x 2160
// pixels. Compared with the chain's size, the game did not seem to fill its window: no DLSS mode was ever asked of it,
// and an upscaled picture would have been made 3072 x 1728. The measuring thread is made aware of the scaling of each
// monitor for this one call.
#include <Windows.h>
#include <cstdint>

namespace scene_feed
{
inline bool ClientPixels(HWND window, uint32_t& width, uint32_t& height) noexcept
{
    // By name: Windows 10 1607 and later. DPI_AWARENESS_CONTEXT is a handle; -4 and -3 are the two per-monitor ones.
    using SetContext = HANDLE(WINAPI*)(HANDLE);
    static const SetContext set = []() noexcept -> SetContext {
        const HMODULE user32 = GetModuleHandleW(L"user32.dll");
        return user32 ? reinterpret_cast<SetContext>(GetProcAddress(user32, "SetThreadDpiAwarenessContext")) : nullptr;
    }();
    width = height = 0;
    if (!window) return false;
    HANDLE before = set ? set(reinterpret_cast<HANDLE>(intptr_t(-4))) : nullptr;
    if (set && !before) before = set(reinterpret_cast<HANDLE>(intptr_t(-3)));
    RECT client{};
    const bool read = GetClientRect(window, &client) != FALSE;
    if (before) set(before);
    if (!read || client.right <= client.left || client.bottom <= client.top) return false;
    width = uint32_t(client.right - client.left);
    height = uint32_t(client.bottom - client.top);
    return true;
}

// Some Vulkan applications (PPSSPP, #279) draw the entire game in a child of the main window.
// Keep the chain on that child. Do not take a launcher pane, a nested control or a foreign host's window.
inline bool VulkanDisplayChild(HWND window, uint32_t width, uint32_t height) noexcept
{
    const HWND parent = GetAncestor(window, GA_PARENT);
    if (!parent || parent != GetAncestor(window, GA_ROOT) || !(GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE))
        return false;
    DWORD childPid = 0, parentPid = 0;
    if (!GetWindowThreadProcessId(window, &childPid) || !GetWindowThreadProcessId(parent, &parentPid)
        || childPid != GetCurrentProcessId() || parentPid != childPid) return false;
    POINT childOrigin{}, parentOrigin{};
    uint32_t childWidth, childHeight, parentWidth, parentHeight;
    return ClientToScreen(window, &childOrigin) && ClientToScreen(parent, &parentOrigin)
        && childOrigin.x == parentOrigin.x && childOrigin.y == parentOrigin.y
        && ClientPixels(window, childWidth, childHeight) && ClientPixels(parent, parentWidth, parentHeight)
        && childWidth == width && childHeight == height && parentWidth == width && parentHeight == height;
}
}
