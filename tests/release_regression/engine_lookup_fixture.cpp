#include <Windows.h>
#include <dxgi1_2.h>
#include <d3d11.h>
// enginedll.1: a game's rendering DLL as Kingdom Come: Deliverance's WHGame.dll is one (GitHub issue 251). It imports no
// graphics entry: it loads dxgi.dll and d3d11.dll itself and resolves their creation entries with GetProcAddress, so
// their names are strings in its data.
//   EngineLookupFixture   that DLL
//   EngineLinkedFixture   links D3D11CreateDevice and holds no name to look up: only its import table names an entry
//   EngineWrapperFixture  the first one, exporting CreateDXGIFactory1 itself, as a DXGI wrapper does
#ifndef FIXTURE_LINKS_D3D11
#define FIXTURE_LINKS_D3D11 0
#endif
#ifndef FIXTURE_EXPORTS_FACTORY
#define FIXTURE_EXPORTS_FACTORY 0
#endif

// What the executable asks its engine DLL for.
extern "C" __declspec(dllexport) int WINAPI EngineStart() { return 251; }

// GetProcAddress as this image calls it, for a name the caller gives.
extern "C" __declspec(dllexport) FARPROC WINAPI EngineLookup(HMODULE module, LPCSTR name)
{
    FARPROC volatile entry = GetProcAddress(module, name); // No tail call out of this image.
    return entry;
}

#if FIXTURE_LINKS_D3D11
extern "C" __declspec(dllexport) HRESULT WINAPI EngineLinkedDevice(ID3D11Device** device)
{
    return D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, device, nullptr, nullptr);
}
#else
// 0 the DXGI factory, 1 the D3D11 device, 2 the device with its swap chain.
extern "C" __declspec(dllexport) FARPROC WINAPI EngineEntry(unsigned which)
{
    FARPROC volatile entry = nullptr;
    if (which == 0) entry = GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory1");
    if (which == 1) entry = GetProcAddress(LoadLibraryA("d3d11.dll"), "D3D11CreateDevice");
    if (which == 2) entry = GetProcAddress(LoadLibraryA("d3d11.dll"), "D3D11CreateDeviceAndSwapChain");
    return entry;
}
#endif

// The factory of the device's adapter, asked for by this image.
extern "C" __declspec(dllexport) HRESULT WINAPI EngineParentFactory(IUnknown* device, REFIID iid, void** factory)
{
    IDXGIDevice* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    HRESULT result = device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi));
    if (SUCCEEDED(result)) result = dxgi->GetAdapter(&adapter);
    if (SUCCEEDED(result)) result = adapter->GetParent(iid, factory);
    if (adapter) adapter->Release();
    if (dxgi) dxgi->Release();
    return result;
}

#if FIXTURE_EXPORTS_FACTORY
#pragma comment(linker, "/EXPORT:CreateDXGIFactory1=EngineStart")
#endif
BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
