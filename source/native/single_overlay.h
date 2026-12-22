#pragma once
#include "single_module.h"

namespace single_overlay
{
void ArmFactoryGateway() noexcept;
// noslfactory.1: the factory imports ArmFactoryGateway left under the loader lock (non-image slots), armed once at
// the first boundary outside it that comes before slInit: the executable's GetProcAddress or the worker's start.
// Nothing when nothing was deferred, under the loader, or when the game's own Streamline keeps slInit as the boundary.
void ArmDeferredFactoryImports(const wchar_t* boundary) noexcept;
// noslfactory.3: whether that retry armed them (a game without Streamline whose factory imports are not in image
// slots: Elden Ring). Such a game's D3D12CreateDevice is typically an ordinal import that no device gateway sees, so
// the menu factory's adapters arm the adapter-parent route instead (adapter_parent::ObserveEnumerated).
bool DeferredFactoryRouteArmed() noexcept;
// earlyparent.1: whether an adapter the menu's factory gives the executable arms the adapter-parent route before any
// device exists. God of War (2018) takes its swap chain's factory from the enumerated adapter's GetParent and only then
// calls D3D11CreateDevice, where the route was armed until now. Only in an executable that links D3D11 and neither D3D12
// nor Vulkan, delay imports included, without a Streamline of its own and without OptiScaler.
bool EarlyD3D11ParentRoute() noexcept;
// The existing backend boundary rechecks application imports, and scopes the
// interposer factory relays to a verified renderer DLL that called slInit.
void BeforeStreamlineInit(const void* caller) noexcept;
// Public game-facing slSetD3DDevice only. No callback into another mod.
void AfterStreamlineDevice(const void* caller, void* device, bool accepted, bool verified) noexcept;
void InstallKnownModules() noexcept;
FARPROC ResolveProc(HMODULE module, LPCSTR name, FARPROC original) noexcept;
// Streamline manual hooking (slUpgradeInterface). OwnsInterface: the object
// passed in is already this layer's proxy (checked before the upgrade).
// WrapUpgradedInterface: wraps the upgraded DXGI factory in *output so its
// swapchains get the menu; true when *output was replaced.
bool OwnsInterface(void* object) noexcept;
bool WrapUpgradedInterface(void** output) noexcept;
// Logging only: what an slUpgradeInterface argument is and which
// module implements it.
void DescribeInterface(void* object, wchar_t* text, size_t count) noexcept;
void ReadStatus(MfgSingleModuleStatus& status) noexcept;
}
