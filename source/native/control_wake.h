#pragma once
// dlssquality.7: the menu saved the control file. The worker in patcher.cpp reads it at once instead of at its next look
// 100 ms later. A menu without the worker in its DLL signals an event nobody waits for.
#include <Windows.h>

namespace control_wake
{
inline HANDLE Event() noexcept
{
    static const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return event;
}
inline void Saved() noexcept { if (const HANDLE event = Event()) SetEvent(event); }
inline void Wait(DWORD milliseconds) noexcept
{
    const HANDLE event = Event();
    if (!event || WaitForSingleObject(event, milliseconds) == WAIT_FAILED) Sleep(milliseconds);
}
}
