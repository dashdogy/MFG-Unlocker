#pragma once
#include <Windows.h>
#include <cstdint>
#include "single_module_status.h"

namespace single_module
{
HMODULE Self() noexcept;
// dxginame.1: whether `entry` is this module's forwarding export of `name`: the one GetProcAddress gives, or the one
// Windows bound the game's static imports to before the export table was chosen for this file name.
bool OwnExport(const char* name, const void* entry) noexcept;
bool OwnsBackend() noexcept;
bool OverlayAllowed() noexcept;
// displayscaling.1/.2: tells Windows, once and for good, that the game knows display scaling, unless it says so itself or
// [SceneFeed] RealPixels=0. Without it a game that says nothing is told of a smaller screen: at 125 % Titanfall 2 takes a
// 3840x2160 one for 3072x1728 and offers no resolution above 2560x1440. Before the game asks for the screen's size or
// makes its window; logs nothing, so the loader lock may be held. LogGameRealPixels: its line, once.
void GiveGameRealPixels() noexcept;
void LogGameRealPixels() noexcept;
HMODULE LoadSystemModule(const wchar_t* basename) noexcept;
void Log(const wchar_t* text) noexcept;
void DrainLog(void (*sink)(const wchar_t*)) noexcept;
bool TryDrainLog(void (*sink)(const wchar_t*)) noexcept;
}

extern "C" BOOL WINAPI MfgUnlockCoreEntry(HINSTANCE, DWORD, LPVOID);
extern "C" __declspec(dllexport) BOOL WINAPI MfgUnlockSampleFrameTelemetry();
