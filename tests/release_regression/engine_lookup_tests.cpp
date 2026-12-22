#include "common.h"
#include <cstdint>
using namespace harness;
// enginedll.1: a game whose executable only loads an engine DLL, which looks DirectX up itself (engine_lookup_fixture.cpp).
// The candidate has to answer that DLL's lookups with the menu's gateways from the moment the executable asks it for an
// entry, and has to leave every DLL the game's code does not use, and every wrapper and library, with the native ones.
namespace
{
using Start = int (WINAPI*)();
using Entry = FARPROC (WINAPI*)(unsigned);
using Lookup = FARPROC (WINAPI*)(HMODULE, LPCSTR);
using Factory = HRESULT (WINAPI*)(REFIID, void**);

HMODULE LoadAs(const wchar_t* fixture, const wchar_t* folder, const wchar_t* name)
{
    wchar_t relative[MAX_PATH]{}, path[MAX_PATH]{};
    CreateDirectoryW(folder, nullptr);
    swprintf_s(relative, L"%s\\%s", folder, name);
    if (!CopyFileW(fixture, relative, FALSE) || !GetFullPathNameW(relative, MAX_PATH, path, nullptr)) return nullptr;
    return LoadLibraryExW(path, nullptr, 0);   // by full path: Windows' own DLL of that name may be loaded as well
}

// An export read by hand. This executable's GetProcAddress is how the candidate learns that the game uses a DLL.
template<class Fn> Fn ByHand(HMODULE module, const char* name)
{
    const auto* base = reinterpret_cast<const unsigned char*>(module);
    if (!base) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(
        base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress);
    const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
    for (DWORD i = 0; i < exports->NumberOfNames; ++i)
        if (!strcmp(reinterpret_cast<const char*>(base + names[i]), name))
            return reinterpret_cast<Fn>(const_cast<unsigned char*>(base + functions[ordinals[i]]));
    return nullptr;
}

bool Uses(HMODULE module)
{
    const auto start = module ? reinterpret_cast<Start>(GetProcAddress(module, "EngineStart")) : nullptr;
    return start && start() == 251;
}
}

int wmain(int argc, wchar_t** argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc != 3) return 2;
    const HMODULE dxgi = SystemModule(L"dxgi.dll"), d3d11 = SystemModule(L"d3d11.dll");
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    // Read before the candidate loads: afterwards this executable's own resolver answers with gateways too.
    const FARPROC native[3] = {GetProcAddress(dxgi, "CreateDXGIFactory1"), GetProcAddress(d3d11, "D3D11CreateDevice"),
        GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain")};
    const FARPROC tick = GetProcAddress(kernel, "GetTickCount64");
    if (!Check(native[0] && native[1] && native[2] && tick, "Windows' own entries read")) return 1;
    // Loaded before the candidate, and used by nobody yet.
    const HMODULE early = LoadAs(L"EngineLookupFixture.dll", L"early", L"EarlyEngine.dll");
    const HMODULE candidate = LoadCandidate(argv[2]);
    if (!Check(candidate != nullptr, "exact candidate loads")) return 1;

    // The executable's hook is in place when the candidate's DllMain returns, so nothing here waits for its worker.
    const HMODULE engine = LoadAs(L"EngineLookupFixture.dll", L"engine", L"GameEngine.dll");
    if (!Check(Uses(engine), "the executable starts its engine DLL")) return 1;
    const auto entry = ByHand<Entry>(engine, "EngineEntry");
    const auto lookup = ByHand<Lookup>(engine, "EngineLookup");
    if (!Check(entry && lookup, "the engine's exports read")) return 1;
    const FARPROC factory = entry(0);
    Check(factory && factory != native[0], "the engine's CreateDXGIFactory1 lookup gets the menu's gateway");
    Check(entry(1) && entry(1) != native[1], "its D3D11CreateDevice lookup gets the menu's gateway");
    Check(entry(2) && entry(2) != native[2], "its D3D11CreateDeviceAndSwapChain lookup gets the menu's gateway");
    Check(entry(0) == factory, "a second lookup gives the same gateway");
    Check(lookup(kernel, "GetTickCount64") == tick, "an unrelated lookup keeps its result");
    SetLastError(0);
    Check(lookup(kernel, "MfgMissingExportForRegression") == nullptr && GetLastError() == ERROR_PROC_NOT_FOUND,
        "a missing entry keeps its null result and last error");
    const auto before = Status(candidate).factoryWrappersCreated;
    ComPtr<IDXGIFactory1> created;
    Check(factory && SUCCEEDED(reinterpret_cast<Factory>(factory)(IID_PPV_ARGS(&created))) && created
        && Status(candidate).factoryWrappersCreated == before + 1, "the engine's factory is the menu's proxy");

    // One that was loaded first, and one the game never asks: both hold the names, and neither is the game's yet.
    const HMODULE plugin = LoadAs(L"EngineLookupFixture.dll", L"plugins", L"Plugin.dll");
    const auto pluginEntry = ByHand<Entry>(plugin, "EngineEntry");
    const auto earlyEntry = ByHand<Entry>(early, "EngineEntry");
    if (!Check(pluginEntry && earlyEntry, "the unused DLLs' exports read")) return 1;
    Sleep(1500);   // several passes of the candidate's worker over the loaded modules
    Check(pluginEntry(0) == native[0] && pluginEntry(1) == native[1], "a DLL the game's code never uses stays native");
    Check(earlyEntry(0) == native[0], "so does one loaded before the candidate");
    Check(Uses(early) && earlyEntry(0) && earlyEntry(0) != native[0], "it gets the gateways once the executable uses it");

    const auto stays = [&](HMODULE module, const char* name) {
        const auto own = ByHand<Entry>(module, "EngineEntry");
        Check(Uses(module) && own && own(0) == native[0] && own(1) == native[1], name);
    };
    stays(LoadAs(L"EngineLookupFixture.dll", L"mods", L"version.dll"), "a DLL named as one of Windows' own stays native");
    stays(LoadAs(L"EngineLookupFixture.dll", L"mods", L"SDL2.dll"), "a known library that makes its own devices stays native");
    stays(LoadAs(L"EngineWrapperFixture.dll", L"mods", L"Wrapper.dll"), "a wrapper that exports a factory itself stays native");
    const HMODULE linked = LoadAs(L"EngineLinkedFixture.dll", L"linked", L"Linked.dll");
    const auto linkedLookup = ByHand<Lookup>(linked, "EngineLookup");
    Check(Uses(linked) && linkedLookup && linkedLookup(dxgi, "CreateDXGIFactory1") == native[0],
        "a name in the import table alone is no lookup");
    Sleep(500);   // the candidate's worker writes the lines run.py looks for
    return gFailures ? 1 : 0;
}
