#pragma once
#include <Windows.h>

namespace single_overlay::application_imports {
// Loaded application renderer DLLs only. No loading, graphics creation, entry
// patching, waiting, or work in loader-notification callbacks.
// `asked`: the game's own code uses this DLL (its executable resolved an entry from it, or links it). Such a DLL is also
// armed when it looks DirectX up itself (enginedll.1, engine_module.h); without that, only when it imports a graphics
// entry or has a rule of its own (UnityPlayer.dll, EA's Activation64.dll, DXVK).
void ArmModule(HMODULE module, bool asked = false) noexcept;
// Whether this DLL's own GetProcAddress goes through the menu's gateways.
bool Armed(HMODULE module) noexcept;
// Whether `address` is code of an armed DLL that looks DirectX up itself: a call from it is the game's own.
bool EngineCaller(const void* address) noexcept;
void ArmStartupDependencies() noexcept;
// The local application DLL containing an slInit call site, when it statically
// imports slInit from this exact interposer image (a renderer DLL that hosts
// Streamline and resolves its factory exports itself). Pinned for the process
// lifetime before it is returned; nullptr for the executable or anything else.
HMODULE StreamlineHost(const void* caller, HMODULE interposer) noexcept;
}
