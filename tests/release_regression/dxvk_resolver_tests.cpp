#include "common.h"
#include <fstream>
#include <iterator>
#include <string>
using namespace harness;
// V1.8.1: a game on DXVK reaches Vulkan only through DXVK's own GetProcAddress calls. The candidate has to give those
// the menu's gateways, for a DXVK runtime under any DirectX name (dxgi.dll included) and for the companion DLLs beside
// it, and has to leave every other DLL of those names with the native entries.
// GitHub issue 122: the candidate rewrites its status file every 30 s; this test polls it, so it asks for every second.
[[maybe_unused]] static const bool kStatusFileEverySecond = SetEnvironmentVariableW(L"RTXMFG_DIAGNOSTIC_STATUS_HEARTBEAT", L"1") != FALSE;
namespace
{
using Lookup = FARPROC (WINAPI*)(const wchar_t*, LPCSTR);

HMODULE LoadAs(const wchar_t* fixture, const wchar_t* folder, const wchar_t* name)
{
    wchar_t relative[MAX_PATH]{}, path[MAX_PATH]{};
    CreateDirectoryW(folder, nullptr);
    swprintf_s(relative, L"%s\\%s", folder, name);
    if (!CopyFileW(fixture, relative, FALSE) || !GetFullPathNameW(relative, MAX_PATH, path, nullptr)) return nullptr;
    return LoadLibraryExW(path, nullptr, 0);   // by full path: Windows' own DLL of that name may be loaded as well
}

// Resolves from this executable first, as a game resolves the runtime's creation entry.
FARPROC Resolved(HMODULE module, const char* name)
{
    const auto lookup = module ? reinterpret_cast<Lookup>(GetProcAddress(module, "RuntimeLookup")) : nullptr;
    return lookup ? lookup(L"vulkan-1.dll", name) : nullptr;
}
}

int wmain(int argc, wchar_t** argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc != 3) return 2;
    const HMODULE vulkan = SystemModule(L"vulkan-1.dll");
    if (!Check(vulkan != nullptr, "the Vulkan loader is installed")) return 1;
    // Read before the candidate loads: afterwards this executable's own resolver answers with gateways too.
    const FARPROC native = GetProcAddress(vulkan, "vkGetInstanceProcAddr");
    const FARPROC nativeVersion = GetProcAddress(vulkan, "vkEnumerateInstanceVersion");
    if (!Check(native && nativeVersion, "the loader's own entries read")) return 1;
    if (!Check(LoadCandidate(argv[2]) != nullptr, "exact candidate loads")) return 1;
    bool ready = false;
    for (unsigned i = 0; i < 200 && !ready; ++i)
    {
        std::ifstream file("MFG-Unlocker\\RTXMFG-Universal.status.json");
        const std::string status{std::istreambuf_iterator<char>(file), {}};
        file.close();
        ready = status.find("\"mainResolverDiscoveryInstalled\":true") != std::string::npos
            && status.find("\"pid\":" + std::to_string(GetCurrentProcessId()) + ",") != std::string::npos;
        if (!ready) Sleep(25);
    }
    if (!Check(ready, "main resolver hook is active before the runtimes load")) return 1;

    const HMODULE d3d9 = LoadAs(L"DxvkRuntimeFixture.dll", L"dxvk9", L"d3d9.dll");
    const FARPROC wrapped = Resolved(d3d9, "vkGetInstanceProcAddr");
    Check(wrapped && wrapped != native, "DXVK's d3d9.dll resolves the menu's Vulkan gateway");
    Check(Resolved(d3d9, "vkEnumerateInstanceVersion") == nativeVersion, "an entry the menu does not take stays native");
    Check(Resolved(d3d9, "vkMfgMissingEntryForRegression") == nullptr, "a missing entry stays missing");

    // DirectX 11 on DXVK: only d3d11.dll is resolved by name; dxgi.dll beside it holds a Vulkan loader of its own.
    const HMODULE dxgi = LoadAs(L"DxvkRuntimeFixture.dll", L"dxvk11", L"dxgi.dll");
    const auto dxgiLookup = [&]() -> Lookup {
        // Read from the export table by hand: GetProcAddress on dxgi.dll would arm it by itself.
        const auto* base = reinterpret_cast<const unsigned char*>(dxgi);
        if (!base) return nullptr;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(
            base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress);
        return exports->NumberOfFunctions == 1 ? reinterpret_cast<Lookup>(const_cast<unsigned char*>(
            base + reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions)[0])) : nullptr;
    }();
    Check(dxgiLookup != nullptr, "the companion's only export read by hand");
    const HMODULE d3d11 = LoadAs(L"DxvkRuntimeFixture.dll", L"dxvk11", L"d3d11.dll");
    const FARPROC wrapped11 = Resolved(d3d11, "vkGetInstanceProcAddr");
    Check(wrapped11 && wrapped11 != native, "DXVK's d3d11.dll resolves the menu's Vulkan gateway");
    const FARPROC companion = dxgiLookup ? dxgiLookup(L"vulkan-1.dll", "vkGetInstanceProcAddr") : nullptr;
    Check(companion && companion != native, "DXVK's dxgi.dll is armed with the d3d11.dll beside it");

    Check(Resolved(LoadAs(L"DxvkImpostorFixture.dll", L"wrapper", L"d3d9.dll"), "vkGetInstanceProcAddr") == native,
        "a d3d9.dll without DXVK's version resource keeps the native entry");
    Check(Resolved(LoadAs(L"DxvkImpostorFixture.dll", L"wrapper", L"dxgi.dll"), "vkGetInstanceProcAddr") == native,
        "a dxgi.dll without DXVK's version resource keeps the native entry");
    Check(Resolved(LoadAs(L"DxvkRuntimeFixture.dll", L"other", L"helper.dll"), "vkGetInstanceProcAddr") == native,
        "DXVK's version resource under another file name is not taken");
    return gFailures ? 1 : 0;
}
