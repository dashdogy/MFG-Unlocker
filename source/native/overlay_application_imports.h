#pragma once
#include <Windows.h>

namespace single_overlay::application_imports {
// Loaded application renderer DLLs only. No loading, graphics creation, entry
// patching, waiting, or work in loader-notification callbacks.
// `asked`: the game's own code uses this DLL (its executable resolved an entry from it, or links it). Such a DLL is also
// armed when it looks DirectX up itself (enginedll.1, engine_module.h); without that, only when it imports a graphics
// entry or has a rule of its own (UnityPlayer.dll, EA's Activation64.dll, DXVK). The import table a protector hid from
// the DLL's header is armed with it (hiddenimports.1).
void ArmModule(HMODULE module, bool asked = false) noexcept;
// linkeddx11.1: a rendering DLL of the game's that links D3D11 device creation as any program does and takes its factory
// from the device's adapter (Titanfall 2: materialsystem_dx11.dll). Its device creation gets the menu's gateway, and its
// calls count as the game's own (EngineCaller). Another DLL of the game's loads it and may create the device at once, so
// Windows' DLL-loaded notification calls this, with the loader lock held: it waits for nothing and logs nothing.
void ArmLinkedRenderer(HMODULE module) noexcept;
// The log lines for those, once each, from the worker.
void ReportLinkedRenderers() noexcept;
// Whether this DLL's own GetProcAddress goes through the menu's gateways.
bool Armed(HMODULE module) noexcept;
// Whether `address` is code of an armed DLL that looks DirectX up itself, or links it (ArmLinkedRenderer): a call from it
// is the game's own.
bool EngineCaller(const void* address) noexcept;
void ArmStartupDependencies() noexcept;
// Whether the main executable links the DLL of this file name itself.
bool ExecutableLinks(const char* leaf) noexcept;
// The local application DLL containing an slInit call site, when it statically
// imports slInit from this exact interposer image (a renderer DLL that hosts
// Streamline and resolves its factory exports itself). Pinned for the process
// lifetime before it is returned; nullptr for the executable or anything else.
HMODULE StreamlineHost(const void* caller, HMODULE interposer) noexcept;
}
