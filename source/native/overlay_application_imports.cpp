#include "overlay_application_imports.h"
#include "single_overlay.h"
#include "overlay_build.h"
#include "overlay_slots.h"
#include "overlay_native.h"
#include "overlay_platform.h"
#include "single_module.h"
#include "optiscaler_host.h"
#include "dxvk_module.h"
#include "engine_module.h"
#include "xess/xess_mod.h"
#include "scene_feed/census_common.h"
#include "scene_feed/live.h"
#include <intrin.h>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

namespace single_overlay::application_imports {
namespace {
using Resolver = FARPROC (WINAPI*)(HMODULE,LPCSTR);
struct Binding {
    std::atomic<HMODULE> importer{nullptr}; // Pinned before IAT publication; never reused.
    std::atomic<Resolver> original{nullptr};
    std::atomic<bool> complete{false};
    std::atomic<bool> engine{false};        // enginedll.1: the game's rendering DLL, by what it looks up.
};
std::array<Binding,32> bindings{};
std::atomic_flag publishing = ATOMIC_FLAG_INIT;

bool FactoryName(const char* name) noexcept {
    return !strcmp(name,"CreateDXGIFactory") || !strcmp(name,"CreateDXGIFactory1")
        || !strcmp(name,"CreateDXGIFactory2");
}
bool GraphicsEntry(const char* name) noexcept {
    return (name[0]=='v' && name[1]=='k') || FactoryName(name);
}
template<size_t I> __declspec(noinline) FARPROC WINAPI Resolve(HMODULE module,LPCSTR name) {
    const auto original=bindings[I].original.load(std::memory_order_acquire);
    if (!original) return nullptr;
    FARPROC result=nullptr;
    if (!xess_mod::ResolveNativeSdkCreate(bindings[I].importer.load(std::memory_order_acquire),
            _ReturnAddress(),module,name,result)) result=original(module,name);
    const DWORD error=GetLastError();
    if (result && name && reinterpret_cast<uintptr_t>(name)>0xffff) {
        // Arm the renderer and use the same verified graphics gateways as
        // the main executable for exports which it resolves dynamically.
        const bool engine=bindings[I].engine.load(std::memory_order_acquire);
        ArmModule(module,engine);
        // An engine DLL gets the executable's D3D11 gateways too: it may make its device and swap chain in one call, or
        // take the factory from the device's adapter.
        const bool device11=(!strcmp(name,"D3D11CreateDevice")||!strcmp(name,"D3D11CreateDeviceAndSwapChain"))
            && (engine || scene_feed::live::OptiUpscaleOnly());
        // An engine DLL that takes its factory from Streamline's interposer keeps Streamline's entry: the relays armed at
        // slInit serve that renderer (Dying Light 2, single_overlay.cpp ArmInterposerFactories).
        const bool streamline=engine && GetProcAddress(module,"slInit");
        if ((GraphicsEntry(name)||device11) && !streamline && GetProcAddress(module,name)==result)
            result=single_overlay::ResolveProc(module,name,result);
    }
    SetLastError(error);
    return result;
}
template<size_t... I> auto Entries(std::index_sequence<I...>) {
    return std::array<Resolver,sizeof...(I)>{&Resolve<I>...};
}
const auto resolvers=Entries(std::make_index_sequence<32>{});

struct Reference {
    HMODULE module=nullptr;
    explicit Reference(HMODULE candidate) noexcept {
        if (!candidate || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(candidate),&module) || module!=candidate) {
            if (module) FreeLibrary(module);
            module=nullptr;
        }
    }
    ~Reference() { if (module) FreeLibrary(module); }
};
// Resolver interception runs on game-owned worker threads, including threads
// with small stack reservations. Long-path storage must not live on that stack.
struct ModulePaths { wchar_t module[32768]; wchar_t application[32768]; };
bool LocalApplicationDll(HMODULE module,ModulePaths& paths) noexcept {
    if (!module || module==GetModuleHandleW(nullptr)) return false;
    auto& path=paths.module;
    auto& application=paths.application;
    const DWORD n=GetModuleFileNameW(module,path,_countof(path));
    const DWORD m=GetModuleFileNameW(nullptr,application,_countof(application));
    if (!n || n>=_countof(path) || !m || m>=_countof(application)) return false;
    auto* separator=wcsrchr(application,L'\\');
    if (!separator) return false;
    const size_t root=separator-application+1;
    if (n<=root || _wcsnicmp(application,path,root)) return false;
    const auto* leaf=wcsrchr(path,L'\\'); leaf=leaf?leaf+1:path;
    const size_t length=wcslen(leaf);
    if (length<5 || _wcsicmp(leaf+length-4,L".dll")) return false;
    // These modules own middleware/native implementation paths, not application
    // factory calls. Export checks also reject renamed providers and overlays.
    if (!_wcsnicmp(leaf,L"sl.",3) || !_wcsnicmp(leaf,L"nvngx",5)
        || !_wcsnicmp(leaf,L"_nvngx",6) || !_wcsnicmp(leaf,L"nvapi",5)
        // DXVK's dxgi.dll is a Vulkan renderer, not a DXGI factory of ours to leave alone (V1.8.1).
        || (!_wcsicmp(leaf,L"dxgi.dll") && !dxvk_module::Is(module,leaf)) || !_wcsicmp(leaf,L"d3d12.dll")
        || !_wcsicmp(leaf,L"d3d12core.dll")) return false;
    for (const char* name : {"slInit","slOnPluginStartup","NVSDK_NGX_D3D12_CreateFeature",
            "NVSDK_NGX_D3D12_EvaluateFeature","ReShadeRegisterAddon","MfgUnlockSingleModuleQuery"})
        if (GetProcAddress(module,name)) return false;
    return true;
}
bool SystemExport(void* entry,const wchar_t* leaf,const char* symbol) noexcept {
    const HMODULE module=GetModuleHandleW(leaf);
    wchar_t actual[MAX_PATH]{},expected[MAX_PATH]{};
    const DWORD count=module?GetModuleFileNameW(module,actual,_countof(actual)):0;
    return count && count<_countof(actual) && GetSystemDirectoryW(expected,_countof(expected))
        && !wcscat_s(expected,L"\\") && !wcscat_s(expected,leaf)
        && !_wcsicmp(actual,expected)
        && reinterpret_cast<void*>(GetProcAddress(module,symbol))==entry;
}
FARPROC GraphicsReplacement(const char* name,void* value) noexcept {
    if (!value) return nullptr;
    HMODULE owner=nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(value),&owner)) return nullptr;
    FARPROC replacement=nullptr;
    // dxginame.1: an import Windows bound to this module holds a thunk GetProcAddress no longer gives.
    if (slots::ImageEntry(owner,value) && (reinterpret_cast<void*>(GetProcAddress(owner,name))==value
            || (owner==single_module::Self() && single_module::OwnExport(name,value)))) {
        const auto result=single_overlay::ResolveProc(owner,name,reinterpret_cast<FARPROC>(value));
        if (result!=reinterpret_cast<FARPROC>(value)) replacement=result;
    }
    FreeLibrary(owner);
    return replacement;
}
bool Inspect(HMODULE module,size_t index,slots::Batch& batch,bool& graphics) noexcept {
    return slots::VisitImports(module,[&](const char* name,void** slot) {
        void* value=protected_pointer::ReadPointer(reinterpret_cast<uintptr_t>(slot));
        if (!strcmp(name,"D3D12CreateDevice") && SystemExport(value,L"d3d12.dll",name)) graphics=true;
        // A renderer can import the combined D3D11 creation function instead
        // of resolving it dynamically. Only the opted-in route needs it here.
        const bool device11=(!strcmp(name,"D3D11CreateDevice")||!strcmp(name,"D3D11CreateDeviceAndSwapChain"))
            && optiscaler_host::Detected() && scene_feed::live::Config().optiUpscaleOnly;
        if (GraphicsEntry(name)||device11) {
            if (const auto replacement=GraphicsReplacement(name,value)) {
                graphics=true;
                return batch.Add(module,slot,value,reinterpret_cast<void*>(replacement));
            }
        } else if (!strcmp(name,"GetProcAddress") && SystemExport(value,L"kernel32.dll",name)) {
            const auto previous=bindings[index].original.load(std::memory_order_acquire);
            if (previous && previous!=reinterpret_cast<Resolver>(value)) return false;
            bindings[index].original.store(reinterpret_cast<Resolver>(value),std::memory_order_release);
            return batch.Add(module,slot,value,reinterpret_cast<void*>(resolvers[index]));
        }
        return true;
    });
}
bool SafeInspect(HMODULE module,size_t index,slots::Batch& batch,bool& graphics) noexcept {
    __try { return Inspect(module,index,batch,graphics); }
    __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// A declared slInit import whose bound slot holds the interposer's own entry.
bool ImportsInit(HMODULE module,void* entry,bool& imported) noexcept {
    return slots::VisitImports(module,[&](const char* name,void** slot) {
        if (!strcmp(name,"slInit")
            && protected_pointer::ReadPointer(reinterpret_cast<uintptr_t>(slot))==entry) imported=true;
        return true;
    });
}
bool SafeImportsInit(HMODULE module,void* entry,bool& imported) noexcept {
    __try { return ImportsInit(module,entry,imported); }
    __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void Log(const wchar_t* result,const wchar_t* path,const slots::Batch& batch) noexcept {
    std::unique_ptr<wchar_t[]> line(new(std::nothrow) wchar_t[33000]);
    if (!line) return;
    swprintf_s(line.get(),33000,L"MFG_PROXY_UI renderer-imports result=%s imports=%zu published=%zu rollbackVerified=%d path=%s",
        result,batch.count,batch.published,batch.rollbackVerified,path);
    single_module::Log(line.get());
}

// Enumerate only declared, already loaded dependencies; never enumerate the
// process or load a module from DllMain. A bounded breadth-first walk covers
// renderer DLLs called through a statically imported game/engine entry.
bool Dependencies(HMODULE module,std::array<HMODULE,64>& queue,size_t& count,ModulePaths& paths) noexcept {
    __try {
        const auto* base=reinterpret_cast<const unsigned char*>(module);
        const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic!=IMAGE_DOS_SIGNATURE || dos->e_lfanew<=0 || dos->e_lfanew>0x100000) return false;
        const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS64*>(base+dos->e_lfanew);
        if (nt->Signature!=IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
        const size_t size=nt->OptionalHeader.SizeOfImage;
        const auto dir=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress) return true;
        if (dir.VirtualAddress>=size || dir.Size>size-dir.VirtualAddress || dir.Size>1024*sizeof(IMAGE_IMPORT_DESCRIPTOR)) return false;
        const auto* imports=reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base+dir.VirtualAddress);
        for(size_t i=0;i<dir.Size/sizeof(*imports);++i) {
            const auto rva=imports[i].Name;
            if (!rva) return true;
            if (rva>=size || !memchr(base+rva,0,(std::min)(size_t(512),size-rva))) return false;
            const char* const name=reinterpret_cast<const char*>(base+rva);
            auto child=GetModuleHandleA(name);
            // An import named with a folder ("Core/Activation64.dll", EA's OOA wrapper) is found by its file name.
            if (!child) {
                const char* leaf=name;
                for (const char* at=name;*at;++at) if (*at=='/'||*at=='\\') leaf=at+1;
                if (leaf!=name && *leaf) child=GetModuleHandleA(leaf);
            }
            if (!child) continue;
            if (!LocalApplicationDll(child,paths)) continue;
            bool seen=false;
            for(size_t j=0;j<count;++j) seen|=queue[j]==child;
            if (!seen && count<queue.size()) queue[count++]=child;
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
    return false;
}
// Whether the main executable's import directory names a module whose file name is `leaf` (with or without a folder
// in front, as EA's OOA wrapper writes "Core/Activation64.dll").
bool ExecutableImports(const char* leaf) noexcept {
    __try {
        const auto* base=reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
        if (!base) return false;
        const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic!=IMAGE_DOS_SIGNATURE || dos->e_lfanew<=0 || dos->e_lfanew>0x100000) return false;
        const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS64*>(base+dos->e_lfanew);
        if (nt->Signature!=IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
        const size_t size=nt->OptionalHeader.SizeOfImage;
        const auto dir=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress || dir.VirtualAddress>=size || dir.Size>size-dir.VirtualAddress) return false;
        const auto* imports=reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base+dir.VirtualAddress);
        for(size_t i=0;i<dir.Size/sizeof(*imports);++i) {
            const auto rva=imports[i].Name;
            if (!rva) return false;
            if (rva>=size || !memchr(base+rva,0,(std::min)(size_t(512),size-rva))) return false;
            const char* name=reinterpret_cast<const char*>(base+rva);
            for (const char* at=name;*at;++at) if (*at=='/'||*at=='\\') name=at+1;
            if (!_stricmp(name,leaf)) return true;
        }
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
    return false;
}
#if !MFG_UNLOCK_DIAGNOSTIC_NO_SINGLE_OVERLAY
bool Complete(HMODULE module) noexcept {
    for (const auto& binding:bindings)
        if (binding.importer.load(std::memory_order_acquire)==module && binding.complete.load(std::memory_order_acquire)) return true;
    return false;
}

// enginedll.1: the DLLs the game's own code uses, and whether each is the game's rendering DLL that looks DirectX up
// itself. Kept by image, since Windows gives a new DLL an unloaded one's address. A full table drops its oldest entry,
// which is looked at again when the game next asks for something from it.
struct UsedDll {
    HMODULE module=nullptr;
    uint64_t image=0;
    bool decided=false;
    bool engine=false;
    bool reported=false;
};
std::array<UsedDll,128> usedDlls{};
size_t usedDllNext=0;
// Never held over a loader call, so a thread inside the loader can wait for it.
SRWLOCK usedDllLock=SRWLOCK_INIT;
struct UsedDllGuard {
    UsedDllGuard() noexcept { AcquireSRWLockExclusive(&usedDllLock); }
    ~UsedDllGuard() { ReleaseSRWLockExclusive(&usedDllLock); }
    UsedDllGuard(const UsedDllGuard&)=delete;
    UsedDllGuard& operator=(const UsedDllGuard&)=delete;
};
UsedDll* FindUsed(HMODULE module,uint64_t image) noexcept {
    for (auto& used:usedDlls) if (used.module==module && used.image==image) return &used;
    return nullptr;
}
// Which image is loaded there: its link time and size.
uint64_t ImageId(HMODULE module) noexcept {
    __try {
        const auto* base=reinterpret_cast<const unsigned char*>(module);
        const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic!=IMAGE_DOS_SIGNATURE || dos->e_lfanew<=0 || dos->e_lfanew>0x100000) return 0;
        const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS64*>(base+dos->e_lfanew);
        if (nt->Signature!=IMAGE_NT_SIGNATURE) return 0;
        return (uint64_t(nt->FileHeader.TimeDateStamp)<<32)|nt->OptionalHeader.SizeOfImage;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// Once per image: an engine DLL that stays native names its reason, since without it the log of a game with no menu shows
// nothing at all (GitHub issue 251).
void ReportUnarmed(HMODULE module,const wchar_t* path,const wchar_t* reason) noexcept {
    const uint64_t image=ImageId(module);
    {
        UsedDllGuard guard;
        UsedDll* used=FindUsed(module,image);
        if (!used || used->reported) return;
        used->reported=true;
    }
    std::unique_ptr<wchar_t[]> line(new(std::nothrow) wchar_t[33000]);
    if (!line) return;
    swprintf_s(line.get(),33000,L"MFG_PROXY_UI renderer-imports result=left-native reason=%s path=%s",reason,path);
    single_module::Log(line.get());
}
// Whether the menu's gateways should answer this DLL's own lookups (engine_module.h). The game's code has to use the DLL:
// `asked` now, or in an earlier call. The answer needs the DLL's data pages, so a call inside the loader only notes the
// use, and the worker's next pass over the loaded modules decides.
bool EngineDllNow(HMODULE module,const wchar_t* path,const wchar_t* leaf,bool asked) noexcept {
    const uint64_t image=ImageId(module);
    if (!image) return false;
    {
        UsedDllGuard guard;
        const UsedDll* used=FindUsed(module,image);
        if (used && used->decided) return used->engine;
        if (!used) {
            if (!asked) return false;
            usedDlls[usedDllNext++%usedDlls.size()]={module,image};
        }
    }
    // Without the menu (OptiScaler's own is up) no gateway answers this DLL. Not decided: the menu may come back.
    if (native::InsideLoader() || !single_module::OverlayAllowed()) return false;
    const bool looksUp=!engine_module::Middleware(leaf) && !optiscaler_host::IsHostModule(module)
        && engine_module::LooksUpDirectX(module);
    const wchar_t* const wrapper=!looksUp?nullptr:engine_module::WindowsName(leaf)?L"named_as_a_windows_dll"
        :engine_module::ExportsDirectX(module)?L"exports_directx_itself":nullptr;
    const bool engine=looksUp&&!wrapper;
    {
        UsedDllGuard guard;
        if (UsedDll* used=FindUsed(module,image)) { used->decided=true; used->engine=engine; }
    }
    if (wrapper) ReportUnarmed(module,path,wrapper);
    return engine;
}

// True: `module` is a DXVK runtime this call looked at, armed or not (one armed earlier answers false).
bool ArmOne(HMODULE module,bool asked) noexcept {
    if (gInsideOverlay || !single_module::OwnsBackend()) return false;
    Reference retained(module);
    if (!retained.module || Complete(module)) return false;
    std::unique_ptr<ModulePaths> paths(new(std::nothrow) ModulePaths);
    if (!paths || !LocalApplicationDll(module,*paths)) return false;
    const wchar_t* const leaf=wcsrchr(paths->module,L'\\');
    // DXVK (V1.8.1) imports no graphics entry either: it loads vulkan-1.dll and resolves vkGetInstanceProcAddr from
    // it, so its resolver is the only way to its device and swap chain, for the menu as well as the feed.
    const bool dxvk=leaf&&dxvk_module::Is(module,leaf+1);
    const bool unity=leaf&&!_wcsicmp(leaf+1,L"UnityPlayer.dll");
    const bool activation=leaf&&!_wcsicmp(leaf+1,L"Activation64.dll");
    // Before the guard: the first look at a DLL reads its data, and a second thread must not be turned away meanwhile.
    const bool looksUp=leaf&&!dxvk&&!unity&&!activation&&EngineDllNow(module,paths->module,leaf+1,asked);
    // Nonblocking even when startup and the existing inventory worker meet.
    if (publishing.test_and_set(std::memory_order_acquire)) return false;
    struct Unlock { ~Unlock(){publishing.clear(std::memory_order_release);} } unlock;
    if (Complete(module)) return false;
    size_t index=bindings.size();
    for(size_t i=0;i<bindings.size();++i) {
        const auto importer=bindings[i].importer.load(std::memory_order_acquire);
        if (importer==module) { index=i; break; }
        if (!importer && index==bindings.size()) index=i;
    }
    if (index==bindings.size()) return dxvk;
    slots::Batch batch;
    bool graphics=false;
    const bool inspected=SafeInspect(module,index,batch,graphics);
    // SceneFeed: Unity's player imports no graphics entry and resolves d3d11 and dxgi with GetProcAddress, so its
    // resolver is the only way to its swap chain: for the census, and for the live feed (V1.8), whose DirectX 12
    // bridge takes the chain at creation. EA's OOA wrapper is the same case one step further: the executable's only
    // import is its activation module (Core/Activation64.dll), which decrypts the game and resolves the game's own
    // imports, d3d11 and dxgi among them, through its GetProcAddress (STAR WARS Jedi: Fallen Order, 24 Nov: nothing of
    // the game's DirectX reached the menu or the feed). Only the activation module the executable imports qualifies.
    // With the census and the live feed both off, these and every other module stay as they were.
    if (!graphics)
        graphics=(unity||(activation&&ExecutableImports("Activation64.dll")))
            &&(scene_feed::census::Enabled()||scene_feed::live::Config().enabled);
    // enginedll.1: the same case under any name, told by the DLL's own data: CryEngine's renderer in Kingdom Come:
    // Deliverance's WHGame.dll. The menu needs it whether or not the feed is on. A DLL that qualified by an import above
    // keeps the rule it had.
    const bool engine=looksUp&&!graphics&&!dxvk;
    graphics|=dxvk||engine;
    if (!graphics) return false; // A generic plugin's resolver is not eligible.
    if (!inspected) { Log(L"inspection-rejected",paths->module,batch); return dxvk; }
    if (!batch.count) {
        if (engine) ReportUnarmed(module,paths->module,L"its_GetProcAddress_import_is_not_kernel32s");
        return dxvk;
    }
    HMODULE pinned=nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(module),&pinned) || pinned!=module) return dxvk;
    bindings[index].engine.store(engine,std::memory_order_release);
    bindings[index].importer.store(module,std::memory_order_release);
    // Failed slots retain their original target; this binding is never recycled.
    const bool complete=batch.Publish();
    bindings[index].complete.store(complete,std::memory_order_release);
    Log(!complete?L"publication-rejected":dxvk?L"armed (dxvk)":engine?L"armed (engine)":L"armed",paths->module,batch);
    return dxvk;
}
#endif
}

void ArmModule(HMODULE module,bool asked) noexcept {
#if !MFG_UNLOCK_DIAGNOSTIC_NO_SINGLE_OVERLAY
    if (!ArmOne(module,asked)) return;
    // DXVK is up to three DLLs, each with a Vulkan loader of its own, and a game resolves only the first by name:
    // d3d8 draws through d3d9, d3d10core through d3d11, d3d11 through dxgi. What the first brought in is armed here,
    // before the game's creation call can reach Vulkan through it. By full path, beside the first: Windows' own copy
    // of the same name may be loaded as well.
    constexpr DWORD kPath=32768;
    std::unique_ptr<wchar_t[]> path(new(std::nothrow) wchar_t[kPath]);
    const DWORD length=path?GetModuleFileNameW(module,path.get(),kPath):0;
    if (!length || length>=kPath) return;
    wchar_t* const separator=wcsrchr(path.get(),L'\\');
    if (!separator) return;
    for (const wchar_t* name : {L"d3d9.dll",L"d3d11.dll",L"dxgi.dll"}) {
        if (wcscpy_s(separator+1,kPath-size_t(separator+1-path.get()),name)) return;
        if (const HMODULE next=GetModuleHandleW(path.get()); next && next!=module) ArmOne(next,false);
    }
#else
    (void)module;(void)asked;
#endif
}
bool Armed(HMODULE module) noexcept {
#if !MFG_UNLOCK_DIAGNOSTIC_NO_SINGLE_OVERLAY
    return module && Complete(module);
#else
    (void)module;
    return false;
#endif
}
bool EngineCaller(const void* address) noexcept {
    for (const auto& binding:bindings)
        if (binding.engine.load(std::memory_order_acquire) && binding.complete.load(std::memory_order_acquire)
            && slots::ImageEntry(binding.importer.load(std::memory_order_acquire),const_cast<void*>(address))) return true;
    return false;
}
HMODULE StreamlineHost(const void* caller,HMODULE interposer) noexcept {
#if MFG_UNLOCK_DIAGNOSTIC_NO_SINGLE_OVERLAY
    (void)caller;(void)interposer;
    return nullptr;
#else
    if (!caller || !interposer || !single_module::OwnsBackend()) return nullptr;
    void* const entry=reinterpret_cast<void*>(GetProcAddress(interposer,"slInit"));
    if (!entry || !slots::ImageEntry(interposer,entry)) return nullptr;
    HMODULE candidate=nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(caller),&candidate)) return nullptr;
    Reference retained(candidate);
    if (!retained.module || retained.module==interposer) return nullptr;
    std::unique_ptr<ModulePaths> paths(new(std::nothrow) ModulePaths);
    if (!paths || !LocalApplicationDll(retained.module,*paths)) return nullptr;
    bool imported=false;
    if (!SafeImportsInit(retained.module,entry,imported) || !imported) return nullptr;
    HMODULE pinned=nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(retained.module),&pinned) || pinned!=retained.module) return nullptr;
    return pinned;
#endif
}
void ArmStartupDependencies() noexcept {
#if !MFG_UNLOCK_DIAGNOSTIC_NO_SINGLE_OVERLAY
    if (!single_module::OwnsBackend()) return;
    std::unique_ptr<ModulePaths> paths(new(std::nothrow) ModulePaths);
    if (!paths) return;
    std::array<HMODULE,64> queue{};
    size_t count=1;
    queue[0]=GetModuleHandleW(nullptr);
    for(size_t i=0;i<count;++i) {
        Reference retained(queue[i]);
        if (!retained.module) continue;
        if (i && !LocalApplicationDll(retained.module,*paths)) continue;
        // The executable links it, itself or through a DLL it links.
        if (i) ArmModule(retained.module,true);
        Dependencies(retained.module,queue,count,*paths);
    }
#endif
}
}
