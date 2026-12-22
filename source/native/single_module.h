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
HMODULE LoadSystemModule(const wchar_t* basename) noexcept;
void Log(const wchar_t* text) noexcept;
void DrainLog(void (*sink)(const wchar_t*)) noexcept;
bool TryDrainLog(void (*sink)(const wchar_t*)) noexcept;
}

extern "C" BOOL WINAPI MfgUnlockCoreEntry(HINSTANCE, DWORD, LPVOID);
extern "C" __declspec(dllexport) BOOL WINAPI MfgUnlockSampleFrameTelemetry();
