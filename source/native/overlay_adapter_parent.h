#pragma once
#include <unknwn.h>
namespace single_overlay::adapter_parent {
// Observe the exact adapter supplied to a public D3D12CreateDevice call.
// The adapter pointer and all native interface tables remain unchanged.
void Observe(IUnknown*) noexcept;
// dx11menu.1: the same for the adapter of a device a public D3D11CreateDevice or D3D11CreateDeviceAndSwapChain
// call returned (IDXGIDevice::GetAdapter), so the factory the game takes from it is the menu's proxy.
void ObserveD3D11(IUnknown* device) noexcept;
// noslfactory.3 (Elden Ring): the same for an adapter the menu's factory proxy gave a main-executable caller, in a
// game whose D3D12CreateDevice no gateway sees (single_overlay::DeferredFactoryRouteArmed). Such a game may take its
// swap chain's factory from the adapter's GetParent, which is then the menu's proxy.
void ObserveEnumerated(IUnknown* adapter) noexcept;
// earlyparent.1 (God of War): the same in a DirectX 11 game that asks such an adapter for its factory before it creates
// its device (single_overlay::EarlyD3D11ParentRoute). ObserveD3D11 then finds the entry armed and leaves it.
void ObserveEnumeratedD3D11(IUnknown* adapter) noexcept;
}
