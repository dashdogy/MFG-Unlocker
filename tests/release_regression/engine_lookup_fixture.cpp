#include <Windows.h>
#include <dxgi1_2.h>
#include <d3d11.h>
// enginedll.1: a game's rendering DLL as Kingdom Come: Deliverance's WHGame.dll is one (GitHub issue 251). It imports no
// graphics entry: it loads dxgi.dll and d3d11.dll itself and resolves their creation entries with GetProcAddress, so
// their names are strings in its data.
//   EngineLookupFixture   that DLL
//   EngineLinkedFixture   links D3D11CreateDevice and holds no name to look up: only its import table names an entry. It
//                         takes its factory from the device's adapter, as Titanfall 2's renderer does (linkeddx11.1)
//   EngineWrapperFixture  the first one, exporting CreateDXGIFactory1 itself, as a DXGI wrapper does
//   EngineHiddenFixture   links dxgi.dll and d3d11.dll and calls them through its import table, which the tests take out
//                         of the PE header as a protector does (hiddenimports.1, engine_hidden_fixture.h)
#ifndef FIXTURE_LINKS_D3D11
#define FIXTURE_LINKS_D3D11 0
#endif
#ifndef FIXTURE_EXPORTS_FACTORY
#define FIXTURE_EXPORTS_FACTORY 0
#endif
#ifndef FIXTURE_HIDES_IMPORTS
#define FIXTURE_HIDES_IMPORTS 0
#endif

// What the executable asks its engine DLL for.
extern "C" __declspec(dllexport) int WINAPI EngineStart() { return 251; }

// GetProcAddress as this image calls it, for a name the caller gives.
extern "C" __declspec(dllexport) FARPROC WINAPI EngineLookup(HMODULE module, LPCSTR name)
{
    FARPROC volatile entry = GetProcAddress(module, name); // No tail call out of this image.
    return entry;
}

#if FIXTURE_HIDES_IMPORTS
#include "engine_hidden_fixture.h"
extern "C" IMAGE_DOS_HEADER __ImageBase;
extern "C"
{
// The slots themselves. The calls below go through this image's jumps to them, as Far Cry 5's do.
extern void* __imp_CreateDXGIFactory1;
extern void* __imp_D3D11CreateDevice;
extern void* __imp_D3D11CreateDeviceAndSwapChain;
extern void* __imp_GetSystemMetrics;
}
extern "C" __declspec(dllexport) HiddenTable EngineTable = {{"MFG_HIDDEN_TABL"}, 0, Protection::eNone, {}};

// 0 the DXGI factory, 1 the D3D11 device, 2 the device with its swap chain, 3 an import that is no DirectX.
extern "C" __declspec(dllexport) void** WINAPI EngineSlot(unsigned which)
{
    void** const slots[] = {&__imp_CreateDXGIFactory1, &__imp_D3D11CreateDevice, &__imp_D3D11CreateDeviceAndSwapChain,
        &__imp_GetSystemMetrics};
    return which < 4 ? slots[which] : nullptr;
}
extern "C" __declspec(dllexport) FARPROC WINAPI EngineEntry(unsigned which)
{
    if (which == 0) return reinterpret_cast<FARPROC>(&CreateDXGIFactory1);
    if (which == 1) return reinterpret_cast<FARPROC>(&D3D11CreateDevice);
    return which == 2 ? reinterpret_cast<FARPROC>(&D3D11CreateDeviceAndSwapChain) : nullptr;
}

namespace
{
HRESULT WINAPI OwnFactory(REFIID, void**) { return E_NOTIMPL; }

void Write(void** slot, void* value, bool executable)
{
    DWORD before = 0, ignored = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &before)) return;
    *slot = value;
    VirtualProtect(slot, sizeof(*slot), executable ? PAGE_EXECUTE_READWRITE : before, &ignored);
}

// The protector's part: every row but KERNEL32.dll's, which Windows filled by the header's table.
void FillTable()
{
    const volatile HiddenTable& hidden = EngineTable;
    const Protection protection = hidden.protection;
    if (protection == Protection::eNone || protection == Protection::eNotFilled) return;
    auto* const base = reinterpret_cast<unsigned char*>(&__ImageBase);
    for (auto* row = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + hidden.table); row->Name; ++row)
    {
        const char* const library = reinterpret_cast<const char*>(base + row->Name);
        if (!_stricmp(library, "KERNEL32.dll")) continue;
        HMODULE module = GetModuleHandleA(library);
        if (!module) module = LoadLibraryA(library);
        const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + row->OriginalFirstThunk);
        auto** slot = reinterpret_cast<void**>(base + row->FirstThunk);
        for (; module && name->u1.AddressOfData; ++name, ++slot)
        {
            const char* const entry = IMAGE_SNAP_BY_ORDINAL64(name->u1.Ordinal)
                ? reinterpret_cast<const char*>(IMAGE_ORDINAL64(name->u1.Ordinal))
                : reinterpret_cast<const char*>(base + name->u1.AddressOfData + 2);
            Write(slot, reinterpret_cast<void*>(GetProcAddress(module, entry)), protection == Protection::eExecutablePage);
        }
    }
    if (protection == Protection::eOwnStub)
        Write(&__imp_CreateDXGIFactory1, reinterpret_cast<void*>(&OwnFactory), false);
}
}
#elif FIXTURE_LINKS_D3D11
extern "C" void* __imp_D3D11CreateDevice;
extern "C" __declspec(dllexport) void** WINAPI EngineSlot(unsigned which)
{
    return which == 1 ? &__imp_D3D11CreateDevice : nullptr;
}
// 1 the D3D11 device, through this image's jump to its import. It has no other entry.
extern "C" __declspec(dllexport) FARPROC WINAPI EngineEntry(unsigned which)
{
    return which == 1 ? reinterpret_cast<FARPROC>(&D3D11CreateDevice) : nullptr;
}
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
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
#if FIXTURE_HIDES_IMPORTS
    if (reason == DLL_PROCESS_ATTACH) FillTable();
#else
    (void)reason;
#endif
    return TRUE;
}
