#include <Windows.h>
#include <guiddef.h>
// packeddx11.1 (GitHub 269): a ReShade beside the game as dxgi.dll, for what the menu tells it by: a local dxgi.dll with
// the three factories and the add-on exports. Everything goes on to Windows' own.
namespace {
FARPROC System(const char* name)
{
    wchar_t path[MAX_PATH]{};
    if (!GetSystemDirectoryW(path, MAX_PATH) || wcscat_s(path, L"\\dxgi.dll")) return nullptr;
    const HMODULE dxgi = LoadLibraryW(path);
    return dxgi ? GetProcAddress(dxgi, name) : nullptr;
}
using Factory = HRESULT (WINAPI*)(REFIID, void**);
using FlaggedFactory = HRESULT (WINAPI*)(UINT, REFIID, void**);
}
extern "C" HRESULT WINAPI FixtureFactory(REFIID iid, void** factory)
{
    const auto entry = reinterpret_cast<Factory>(System("CreateDXGIFactory"));
    return entry ? entry(iid, factory) : E_FAIL;
}
extern "C" HRESULT WINAPI FixtureFactory1(REFIID iid, void** factory)
{
    const auto entry = reinterpret_cast<Factory>(System("CreateDXGIFactory1"));
    return entry ? entry(iid, factory) : E_FAIL;
}
extern "C" HRESULT WINAPI FixtureFactory2(UINT flags, REFIID iid, void** factory)
{
    const auto entry = reinterpret_cast<FlaggedFactory>(System("CreateDXGIFactory2"));
    return entry ? entry(flags, iid, factory) : E_FAIL;
}
extern "C" HRESULT WINAPI FixtureDebugInterface(UINT flags, REFIID iid, void** debug)
{
    const auto entry = reinterpret_cast<FlaggedFactory>(System("DXGIGetDebugInterface1"));
    return entry ? entry(flags, iid, debug) : E_FAIL;
}
// Direct3D 11's debug layer looks this one up in the dxgi.dll it finds by name and calls it unchecked.
extern "C" BOOL WINAPI FixtureCompatValue(LPCSTR name, UINT64* value)
{
    const auto entry = reinterpret_cast<BOOL (WINAPI*)(LPCSTR, UINT64*)>(System("CompatValue"));
    return entry ? entry(name, value) : FALSE;
}
extern "C" BOOL WINAPI FixtureAddon(HMODULE, UINT) { return FALSE; }
#pragma comment(linker, "/EXPORT:CreateDXGIFactory=FixtureFactory")
#pragma comment(linker, "/EXPORT:CreateDXGIFactory1=FixtureFactory1")
#pragma comment(linker, "/EXPORT:CreateDXGIFactory2=FixtureFactory2")
#pragma comment(linker, "/EXPORT:DXGIGetDebugInterface1=FixtureDebugInterface")
#pragma comment(linker, "/EXPORT:CompatValue=FixtureCompatValue")
#pragma comment(linker, "/EXPORT:ReShadeRegisterAddon=FixtureAddon")
#pragma comment(linker, "/EXPORT:ReShadeUnregisterAddon=FixtureAddon")
BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
