#pragma once
// displayscaling.1: Windows' display scaling and a game that does not say it knows of it (Skyrim Special Edition, 26 Dec
// 2026, at 125 %). Windows tells such a program of smaller windows and stretches them. In a full screen of its own nothing
// is stretched, but the DirectX 11 bridge imitates full screen with a window: Skyrim, drawing 3840x2160, was told of a
// window of 3072x1728, and its last pass drew the whole scene into that corner of the screen. What the setting "High DPI
// scaling override: Application" does for a program, done for the game before it makes its window.
#include <Windows.h>

namespace display_scaling
{
using SetContextFn = HANDLE(WINAPI*)(HANDLE);
inline const HANDLE kPerMonitorV2 = reinterpret_cast<HANDLE>(LONG_PTR(-4)), kPerMonitor = reinterpret_cast<HANDLE>(LONG_PTR(-3));

template<class Fn> Fn User32(const char* name) noexcept
{
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    return user32 ? reinterpret_cast<Fn>(GetProcAddress(user32, name)) : nullptr;
}

// What this thread is told: 0 scaled sizes, 1 the main monitor's, 2 real pixels everywhere, -1 not known (before Windows
// 10 1607). In a thread that asked for nothing it is the process's.
inline int Awareness() noexcept
{
    static const auto context = User32<HANDLE(WINAPI*)()>("GetThreadDpiAwarenessContext");
    static const auto awareness = User32<int(WINAPI*)(HANDLE)>("GetAwarenessFromDpiAwarenessContext");
    return context && awareness ? awareness(context()) : -1;
}

// Real pixels for this thread for as long as this lives. Not only where a thread starts: Windows calls a low-level mouse
// hook with the process's setting, whatever the thread that set the hook asked for.
class RealPixels
{
public:
    RealPixels() noexcept
    {
        if (!Set()) return;
        previous_ = Set()(kPerMonitorV2);
        if (!previous_) previous_ = Set()(kPerMonitor);
    }
    ~RealPixels() { if (previous_) Set()(previous_); }
    RealPixels(const RealPixels&) = delete;
    RealPixels& operator=(const RealPixels&) = delete;

private:
    static SetContextFn Set() noexcept
    {
        static const auto set = User32<SetContextFn>("SetThreadDpiAwarenessContext");
        return set;
    }
    HANDLE previous_ = nullptr;
};

enum class Told { eKnown, eGiven, eRefused, eUnavailable };
// The whole process, for good. Before its first window: Windows takes it once. eKnown: the game, its manifest or a
// compatibility setting has said so already (Fallout 4's installer sets one).
inline Told GiveRealPixels() noexcept
{
    const int before = Awareness();
    if (before < 0) return Told::eUnavailable;
    if (before > 0) return Told::eKnown;
    const auto set = User32<BOOL(WINAPI*)(HANDLE)>("SetProcessDpiAwarenessContext");
    if (!set) return Told::eUnavailable;
    return set(kPerMonitor) && Awareness() == 2 ? Told::eGiven : Told::eRefused;
}
}
