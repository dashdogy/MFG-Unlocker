// Run the native product as the exact local test entry point. Static PE
// inspection cannot catch a proxy rejected during process attachment.
#include "single_module_status.h"

#include <bit>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string_view>

namespace
{
bool Selected(HMODULE module,const char* name,WORD ordinal,bool present)
{
    const auto address = GetProcAddress(module,name);
    if (present ? address && address == GetProcAddress(module,MAKEINTRESOURCEA(ordinal)) : !address) return true;
    std::printf("unexpected proxy entry %s (alias of %u expected=%d)\n",name,unsigned(ordinal),int(present));
    return false;
}

HMODULE LoadFromTab(const std::filesystem::path& path, bool restarted)
{
    const auto host = std::filesystem::current_path() / L"OptiScaler.dll";
    if (!SetEnvironmentVariableW(L"RTXMFG_TEST_OPTISCALER_PLUGIN", path.c_str())
        || !SetEnvironmentVariableW(L"RTXMFG_TEST_OPTISCALER_API", L"upstream")) return nullptr;
    const auto module = LoadLibraryExW(host.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    using Tab = int(__cdecl*)(char*, size_t, int, char*, size_t, int*, int*, int*);
    const auto draw = module ? std::bit_cast<Tab>(GetProcAddress(module, "OptiFixtureMenuTab")) : nullptr;
    if (!draw) return nullptr;
    char text[16384]{};
    int bad = 0, calls = 0, accepted = 0;
    for (int tries = 0; tries < 40; ++tries) {
        if (draw(nullptr, 0, 1, text, sizeof(text), &calls, &bad, &accepted) && calls && accepted == 1 && !bad
            && std::strstr(text, "Upscaling only (restart required)") && !std::strstr(text, "Waiting for DLSS")
            && std::strstr(text, restarted ? "Upscaling only is enabled. Waiting for a supported game swap chain."
                                          : "Restart the game to apply this change."))
            return GetModuleHandleW(path.filename().c_str());
        if (bad) break;
        Sleep(50);
    }
    std::printf("host accepted=%d calls=%d bad=%d\n%s\n", accepted, calls, bad, text);
    return nullptr;
}
}

int wmain(int argc,wchar_t** argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (argc != 3) return 2;
    const std::wstring_view route = argv[1];
    const bool winmm = route == L"winmm";
    const bool input = route == L"dinput8";
    const bool tab = route == L"optitab" || route == L"optirestart";
    if (!winmm && !input && !tab && route != L"asi") return 2;
    const std::filesystem::path path(argv[2]);
    if (!path.is_absolute()) return 2;
    // The import hosts must have resolved the staged proxy before wmain.
    const HMODULE module = winmm ? GetModuleHandleW(L"winmm.dll") : input ? GetModuleHandleW(L"dinput8.dll")
        : tab ? LoadFromTab(path, route == L"optirestart")
        : LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    const DWORD status = module ? ERROR_SUCCESS : GetLastError();
    wchar_t loaded[32768]{};
    const DWORD size = module ? GetModuleFileNameW(module,loaded,32768) : 0;
    std::error_code error;
    if (!size || size >= 32768 || !std::filesystem::equivalent(path,loaded,error) || error) {
        std::printf("wrong staged file, error %lu, got %ls\n",status,loaded);
        return 1;
    }
    bool ok = Selected(module,"timeGetTime",141,winmm);
    ok &= Selected(module,"DirectInput8Create",1,input);
    ok &= Selected(module,"XInputGetState",4,false);
    ok &= Selected(module,"MfgUnlockSingleModuleQuery",4098,true);
    ok &= Selected(module,"InitializeASI",4099,true);
    ok &= Selected(module,"OptiPluginInit",4101,true);
    const auto query = std::bit_cast<MfgSingleModuleQueryFn>(GetProcAddress(module,"MfgUnlockSingleModuleQuery"));
    MfgSingleModuleStatus value{};
    value.size = sizeof(value);
    const bool got = query && query(&value);
    // Report directly to the test pipe. The DLL has its own logging and
    // loader shutdown may race the C runtime's buffered console flush.
    static wchar_t description[33000]{};
    const int length = swprintf_s(description,L"scene startup %ls, loaded %ls, status v%u, owner=%u, duplicate=%u\n",
        argv[1],loaded,value.version,value.backendOwner,value.duplicateSuppressed);
    static char utf8[sizeof(description)*2]{};
    const int bytes = length > 0 ? WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,description,length,
        utf8,int(sizeof(utf8)),nullptr,nullptr) : 0;
    DWORD written = 0;
    if (!bytes || !WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),utf8,DWORD(bytes),&written,nullptr)
        || written != DWORD(bytes)) return 3;
    return ok && got && value.version == 3 && value.backendOwner && !value.duplicateSuppressed ? 0 : 1;
}
