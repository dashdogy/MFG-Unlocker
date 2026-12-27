#include "single_overlay.h"
#include "overlay_build.h"
#include "overlay_install.h"
#include "overlay_platform.h"
#include "overlay_dxgi_proxy.h"
#include "overlay_vulkan.h"
#include "overlay_native.h"
#include "overlay_application_imports.h"
#include "overlay_adapter_parent.h"
#include "overlay_graphics_api.h"
#include "caller_scoped_import.h"
#include "optiscaler_host.h"
#include "witcher_dots/witcher_dots.h"
#include "witcher_dots/device_handoff.h"
#include "rtx_hair/universal_hair.h"
#include "scene_feed/census_d3d12.h"
#include "scene_feed/live.h"
#include <d3d12.h>
#include <d3d11.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <array>
#include <cstring>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace single_overlay {
namespace {
// Bindings have process lifetime and are published before a gateway escapes.
// A distinct original entry always gets a distinct typed gateway.
// First call through each gateway: which export it binds and who called it.
// Distinguishes application, middleware and scoped-entry routes in game logs.
void LogFirstGatewayCall(const char* api,FARPROC original,void* caller) noexcept {
    std::unique_ptr<wchar_t[]> storage(new(std::nothrow) wchar_t[2*32768+512]);
    if (!storage) return;
    wchar_t* owner=storage.get();
    wchar_t* from=owner+32768;
    wchar_t* line=from+32768;
    auto leaf=[](const void* address,wchar_t* path,uintptr_t& rva) {
        HMODULE module=nullptr;
        rva=0;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(address),&module) || !module) { wcscpy_s(path,32768,L"(none)"); return path; }
        const DWORD n=GetModuleFileNameW(module,path,32768);
        if (!n || n>=32768) { wcscpy_s(path,32768,L"(unnamed)"); return path; }
        rva=reinterpret_cast<uintptr_t>(address)-reinterpret_cast<uintptr_t>(module);
        const wchar_t* separator=wcsrchr(path,L'\\');
        return separator?const_cast<wchar_t*>(separator+1):path;
    };
    uintptr_t ownerRva=0,callerRva=0;
    const wchar_t* ownerLeaf=leaf(reinterpret_cast<const void*>(original),owner,ownerRva);
    const wchar_t* callerLeaf=leaf(caller,from,callerRva);
    swprintf_s(line,512,L"MFG_PROXY_UI factory gateway first call api=%hs entry=%s caller=%s+0x%llX",
        api,ownerLeaf,callerLeaf,static_cast<unsigned long long>(callerRva));
    single_module::Log(line);
}
// noslfactory.2: what a scoped factory relay's foreign handler decided about a call passed on by a detour stacked on
// the entry (the Steam overlay in Elden Ring), logged once per gateway and verdict; a call left native as not the
// game's own up to six times, naming the module above the detour's frame (noslfactory.3).
void LogStackedCall(const char* api,caller_scoped_import::Stacked verdict,HMODULE forwarder,void* caller,
    void* above,std::atomic<unsigned>& logged,std::atomic<unsigned>& notApplication) noexcept {
    if (verdict==caller_scoped_import::Stacked::eNotApplication) {
        if (notApplication.fetch_add(1,std::memory_order_acq_rel)>=6) return;
    } else {
        const unsigned bit=1u<<static_cast<unsigned>(verdict);
        if (logged.fetch_or(bit,std::memory_order_acq_rel)&bit) return;
    }
    std::unique_ptr<wchar_t[]> storage(new(std::nothrow) wchar_t[2*32768+640]);
    if (!storage) return;
    wchar_t* path=storage.get();
    wchar_t* abovePath=path+32768;
    wchar_t* line=abovePath+32768;
    const DWORD count=forwarder?GetModuleFileNameW(forwarder,path,32768):0;
    if (!count||count>=32768) wcscpy_s(path,32768,L"(unnamed)");
    const wchar_t* leaf=wcsrchr(path,L'\\'); leaf=leaf?leaf+1:path;
    const auto rva=forwarder?static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(caller)-reinterpret_cast<uintptr_t>(forwarder)):0ull;
    // The frame above the detour's: which module made the call.
    wchar_t from[600]{};
    if (verdict==caller_scoped_import::Stacked::eNotApplication) {
        HMODULE aboveModule=nullptr;
        if (above && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(above),&aboveModule) && aboveModule) {
            const DWORD n=GetModuleFileNameW(aboveModule,abovePath,32768);
            if (!n||n>=32768) wcscpy_s(abovePath,32768,L"(unnamed)");
            const wchar_t* aboveLeaf=wcsrchr(abovePath,L'\\'); aboveLeaf=aboveLeaf?aboveLeaf+1:abovePath;
            swprintf_s(from,L" from %s+0x%llX",aboveLeaf,static_cast<unsigned long long>(
                reinterpret_cast<uintptr_t>(above)-reinterpret_cast<uintptr_t>(aboveModule)));
        } else if (above) {
            swprintf_s(from,L" from %p (no module)",above);
        } else {
            wcscpy_s(from,L" (the stack past the detour was not read)");
        }
    }
    const wchar_t* what=verdict==caller_scoped_import::Stacked::eApplication
        ?L"the game's call through a detour stacked on this relay is taken"
        :verdict==caller_scoped_import::Stacked::eShapeUnknown
        ?L"left native: the stacked detour has no unwind data"
        :verdict==caller_scoped_import::Stacked::eNotApplication
        ?L"left native: a stacked detour's call, not the game's own"
        :L"left native: an ordinary foreign caller (no detour of it on the entry)";
    swprintf_s(line,640,L"MFG_PROXY_UI factory relay api=%hs forwarder=%s+0x%llX: %s%s",api,leaf,rva,what,from);
    single_module::Log(line);
}
template<class Tag,class Fn> struct Gateways {
    // Keep entry identity separate from a published trampoline. Repeated slInit
    // calls must reuse the same gateway after a scoped entry has been armed.
    inline static std::array<std::atomic<FARPROC>,16> originals{};
    inline static std::array<std::atomic<FARPROC>,16> trampolines{};
    inline static std::array<std::atomic<bool>,16> called{};
    inline static std::array<std::atomic<unsigned>,16> stackedLogged{};
    inline static std::array<std::atomic<unsigned>,16> notApplicationLogged{};
    template<size_t I> static FARPROC Original() noexcept {
        if (const auto trampoline=trampolines[I].load(std::memory_order_acquire)) return trampoline;
        return originals[I].load(std::memory_order_acquire);
    }
    template<size_t I> static HRESULT Call(REFIID iid,void** output,void* caller) {
        if (!called[I].exchange(true,std::memory_order_acq_rel))
            LogFirstGatewayCall(Tag::name,originals[I].load(std::memory_order_acquire),caller);
        return proxy::FactoryCall(reinterpret_cast<proxy::FactoryFn>(Original<I>()),iid,output);
    }
    template<size_t I> static HRESULT Call2(UINT flags,REFIID iid,void** output,void* caller) {
        if (!called[I].exchange(true,std::memory_order_acq_rel))
            LogFirstGatewayCall(Tag::name,originals[I].load(std::memory_order_acquire),caller);
        return proxy::FactoryCall(reinterpret_cast<proxy::Factory2Fn>(Original<I>()),flags,iid,output);
    }
    template<size_t I> static HRESULT WINAPI Factory(REFIID iid,void** output) {
        return Call<I>(iid,output,_ReturnAddress());
    }
    template<size_t I> static HRESULT WINAPI Factory2(UINT flags,REFIID iid,void** output) {
        return Call2<I>(flags,iid,output,_ReturnAddress());
    }
    // noslfactory.2: a scoped relay's caller outside the executable. Only published with a trampoline (ForeignFor).
    template<size_t I> static bool Forwarded(void* caller) noexcept {
        HMODULE forwarder=nullptr;
        void* above=nullptr;
        const auto verdict=caller_scoped_import::StackedApplicationCall(
            reinterpret_cast<void*>(originals[I].load(std::memory_order_acquire)),caller,forwarder,above);
        LogStackedCall(Tag::name,verdict,forwarder,caller,above,stackedLogged[I],notApplicationLogged[I]);
        return verdict==caller_scoped_import::Stacked::eApplication;
    }
    template<size_t I> static HRESULT WINAPI Foreign(REFIID iid,void** output) {
        void* const caller=_ReturnAddress();
        if (Forwarded<I>(caller)) return Call<I>(iid,output,caller);
        return reinterpret_cast<proxy::FactoryFn>(trampolines[I].load(std::memory_order_acquire))(iid,output);
    }
    template<size_t I> static HRESULT WINAPI Foreign2(UINT flags,REFIID iid,void** output) {
        void* const caller=_ReturnAddress();
        if (Forwarded<I>(caller)) return Call2<I>(flags,iid,output,caller);
        return reinterpret_cast<proxy::Factory2Fn>(trampolines[I].load(std::memory_order_acquire))(flags,iid,output);
    }
    template<size_t... I> static auto Entries(std::index_sequence<I...>) {
        if constexpr (std::is_same_v<Fn,proxy::Factory2Fn>) return std::array<FARPROC,sizeof...(I)>{reinterpret_cast<FARPROC>(&Factory2<I>)...};
        else return std::array<FARPROC,sizeof...(I)>{reinterpret_cast<FARPROC>(&Factory<I>)...};
    }
    template<size_t... I> static auto ForeignEntries(std::index_sequence<I...>) {
        if constexpr (std::is_same_v<Fn,proxy::Factory2Fn>) return std::array<void*,sizeof...(I)>{reinterpret_cast<void*>(&Foreign2<I>)...};
        else return std::array<void*,sizeof...(I)>{reinterpret_cast<void*>(&Foreign<I>)...};
    }
    inline static const auto entries=Entries(std::make_index_sequence<16>{});
    inline static const auto foreignEntries=ForeignEntries(std::make_index_sequence<16>{});
    // The foreign handler of the gateway bound to `target`, once its trampoline is published; null otherwise.
    static void* ForeignFor(void* target) noexcept {
        for (size_t i=0;i<originals.size();++i)
            if (originals[i].load(std::memory_order_acquire)==reinterpret_cast<FARPROC>(target))
                return trampolines[i].load(std::memory_order_acquire)?foreignEntries[i]:nullptr;
        return nullptr;
    }
    static bool PublishOriginal(void* target,void* trampoline) noexcept {
        if (!target||!trampoline) return false;
        for (size_t i=0;i<originals.size();++i) if (originals[i].load(std::memory_order_acquire)==reinterpret_cast<FARPROC>(target)) {
            FARPROC expected=nullptr;
            return trampolines[i].compare_exchange_strong(expected,reinterpret_cast<FARPROC>(trampoline),std::memory_order_acq_rel)
                || expected==reinterpret_cast<FARPROC>(trampoline);
        }
        return false;
    }
    static FARPROC Bind(FARPROC target) noexcept {
        for (size_t i=0;i<originals.size();++i) {
            if (entries[i]==target) return target;
            FARPROC expected=nullptr;
            if (originals[i].compare_exchange_strong(expected,target,std::memory_order_acq_rel)||expected==target) return entries[i];
        }
        single_module::Log(L"MFG_PROXY_UI factory gateway capacity exhausted; original entry retained");
        return target;
    }
};
struct Factory0 { static constexpr const char* name="CreateDXGIFactory"; };
struct Factory1 { static constexpr const char* name="CreateDXGIFactory1"; };
struct Factory2 { static constexpr const char* name="CreateDXGIFactory2"; };
using DeviceFn=HRESULT(WINAPI*)(IUnknown*,D3D_FEATURE_LEVEL,REFIID,void**);
struct DeviceGateways {
    inline static std::array<std::atomic<DeviceFn>,8> originals{};
    template<size_t I> static HRESULT WINAPI Create(IUnknown* adapter,D3D_FEATURE_LEVEL level,REFIID iid,void** output) {
        adapter_parent::Observe(adapter);
        if(output)witcher_dots::BeforeDeviceCreate(_ReturnAddress());
        const auto result=originals[I].load(std::memory_order_acquire)(adapter,level,iid,output);
        const DWORD error=GetLastError();
        if(SUCCEEDED(result)&&output&&*output) {
            graphics_api::Note(graphics_api::kD3D12); // dx11menu.1: bookkeeping only
            witcher_dots::ObserveDevice(static_cast<IUnknown*>(*output),_ReturnAddress());
            rtx_hair::universal::ObserveDevice(static_cast<IUnknown*>(*output)); // rtxhair.1 (hairauto.1: on unless turned off)
            scene_feed::census12::OnDevice(static_cast<IUnknown*>(*output)); // SceneFeed Step 0: off unless asked for
            scene_feed::live::OnDeviceD3D12(static_cast<IUnknown*>(*output)); // V1.8: the live feed (scene_feed/live.h)
        }
        SetLastError(error);
        return result;
    }
    template<size_t... I> static auto Entries(std::index_sequence<I...>) {
        return std::array<DeviceFn,sizeof...(I)>{&Create<I>...};
    }
    static bool Owns(void* value) noexcept {
        static const auto entries=Entries(std::make_index_sequence<8>{});
        return std::find(entries.begin(),entries.end(),reinterpret_cast<DeviceFn>(value))!=entries.end();
    }
    static FARPROC Bind(FARPROC entry) noexcept {
        static const auto entries=Entries(std::make_index_sequence<8>{});
        const auto target=reinterpret_cast<DeviceFn>(entry);
        for(size_t i=0;i<originals.size();++i) {
            if(entries[i]==target)return entry;
            DeviceFn expected=nullptr;
            if(originals[i].compare_exchange_strong(expected,target,std::memory_order_acq_rel)||expected==target)
                return reinterpret_cast<FARPROC>(entries[i]);
        }
        return entry;
    }
};
// dx11menu.1: a DirectX 11 game's public device creation. D3D11CreateDevice arms the adapter-parent route from the
// returned device's adapter, so a factory taken through IDXGIDevice -> GetAdapter -> GetParent is the menu's proxy;
// D3D11CreateDeviceAndSwapChain also hands its swapchain to the DirectX 11 menu. Beside OptiScaler, or with the menu
// off, both forward only.
bool D3D11DeviceName(const char* name) noexcept {
    return !strcmp(name,"D3D11CreateDevice")||!strcmp(name,"D3D11CreateDeviceAndSwapChain");
}
// What the executable's import directory links, by DLL and by name or ordinal. d3d12.lib binds D3D12CreateDevice by
// ordinal (#101), which slots::VisitImports does not report. Any import from d3d11.dll counts as D3D11, so a dual-API
// executable keeps the runtime signals (graphics_api). Bounded like VisitImports; no delay imports.
// earlyparent.1: `other` is any link to d3d12.dll or vulkan-1.dll at all, delay imports included (Unreal Engine
// delay-loads d3d12.dll); a delay import that can't be read counts as one.
struct LinkedApis { bool d3d11=false,d3d12=false,vulkan=false,other=false,valid=false; };
LinkedApis ScanLinkedApis(HMODULE image) noexcept {
    LinkedApis linked{};
    if (!image) return linked;
    const auto base=reinterpret_cast<uint8_t*>(image);
    const auto dos=reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic!=IMAGE_DOS_SIGNATURE||dos->e_lfanew<=0||dos->e_lfanew>0x100000) return linked;
    const auto nt=reinterpret_cast<IMAGE_NT_HEADERS64*>(base+dos->e_lfanew);
    if (nt->Signature!=IMAGE_NT_SIGNATURE||nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC) return linked;
    const size_t size=nt->OptionalHeader.SizeOfImage;
    const auto valid=[&](size_t rva,size_t bytes){return rva<size&&bytes<=size-rva;};
    const auto text=[&](size_t rva)->const char*{
        if (!valid(rva,1)) return nullptr;
        const auto* s=reinterpret_cast<const char*>(base+rva);
        return memchr(s,0,(std::min)(size_t(4096),size-rva))?s:nullptr;
    };
    const auto otherApi=[](const char* dll){return !_stricmp(dll,"d3d12.dll")||!_stricmp(dll,"vulkan-1.dll");};
    const auto delay=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (delay.VirtualAddress) {
        if (!valid(delay.VirtualAddress,delay.Size)) linked.other=true;
        else for (size_t i=0;i<delay.Size/sizeof(IMAGE_DELAYLOAD_DESCRIPTOR);++i) {
            const auto& item=reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base+delay.VirtualAddress)[i];
            if (!item.DllNameRVA) break;
            const char* dll=item.Attributes.RvaBased?text(item.DllNameRVA):nullptr;
            if (!dll||otherApi(dll)) linked.other=true;
        }
    }
    const auto dir=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) {linked.valid=true;return linked;}
    if (!valid(dir.VirtualAddress,dir.Size)||dir.Size>1024*sizeof(IMAGE_IMPORT_DESCRIPTOR)) return linked;
    const auto imports=reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base+dir.VirtualAddress);
    for (size_t i=0;i<dir.Size/sizeof(*imports);++i) {
        const auto& imp=imports[i];
        if (!imp.Name) {linked.valid=true;return linked;}
        const char* dll=text(imp.Name);
        if (!dll) return linked;
        const bool d3d11=!_stricmp(dll,"d3d11.dll"),d3d12=!_stricmp(dll,"d3d12.dll");
        linked.d3d11|=d3d11;
        linked.other|=otherApi(dll);
        // Bound slots hold addresses, not names: only the original thunks are read (as VisitImports).
        if (!imp.OriginalFirstThunk) continue;
        const size_t thunks=imp.OriginalFirstThunk;
        for (size_t j=0;j<4096;++j) {
            const size_t rva=thunks+j*sizeof(IMAGE_THUNK_DATA64);
            if (!valid(rva,sizeof(IMAGE_THUNK_DATA64))) return linked;
            const auto value=reinterpret_cast<IMAGE_THUNK_DATA64*>(base+rva)->u1.AddressOfData;
            if (!value) break;
            if (IMAGE_SNAP_BY_ORDINAL64(value)) {
                if (d3d12&&IMAGE_ORDINAL64(value)==101) linked.d3d12=true;
                continue;
            }
            const char* name=text(static_cast<size_t>(value)+2);
            if (!name) return linked;
            if (D3D11DeviceName(name)) linked.d3d11=true;
            else if (!strcmp(name,"D3D12CreateDevice")) linked.d3d12=true;
            else if (!strcmp(name,"vkCreateInstance")) linked.vulkan=true;
        }
    }
    return linked;
}
bool D3D11ProxyWanted() noexcept {
    return optiscaler_host::Detected()?scene_feed::live::OptiUpscaleOnly():single_module::OverlayAllowed();
}
struct D3D11Gateways {
    inline static std::array<std::atomic<PFN_D3D11_CREATE_DEVICE>,8> devices{};
    inline static std::array<std::atomic<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>,8> chains{};
    // packeddx11.1: where a relay on the public entry itself leads on to (as Gateways::trampolines).
    inline static std::array<std::atomic<PFN_D3D11_CREATE_DEVICE>,8> deviceTrampolines{};
    inline static std::array<std::atomic<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>,8> chainTrampolines{};
    template<class Fn> static Fn Original(const std::atomic<Fn>& entry,const std::atomic<Fn>& trampoline) noexcept {
        const Fn relayed=trampoline.load(std::memory_order_acquire);
        return relayed?relayed:entry.load(std::memory_order_acquire);
    }
    template<class Fn,size_t N> static bool Publish(const std::array<std::atomic<Fn>,N>& entries,
        std::array<std::atomic<Fn>,N>& trampolines,void* target,void* trampoline) noexcept {
        if(!target||!trampoline)return false;
        for(size_t i=0;i<N;++i)if(entries[i].load(std::memory_order_acquire)==reinterpret_cast<Fn>(target)) {
            Fn expected=nullptr;
            return trampolines[i].compare_exchange_strong(expected,reinterpret_cast<Fn>(trampoline),std::memory_order_acq_rel)
                ||expected==reinterpret_cast<Fn>(trampoline);
        }
        return false;
    }
    static bool PublishOriginal(const char* name,void* target,void* trampoline) noexcept {
        return !strcmp(name,"D3D11CreateDevice")?Publish(devices,deviceTrampolines,target,trampoline)
            :Publish(chains,chainTrampolines,target,trampoline);
    }
    template<size_t I> static HRESULT WINAPI CreateDevice(IDXGIAdapter* adapter,D3D_DRIVER_TYPE type,HMODULE software,
        UINT flags,const D3D_FEATURE_LEVEL* levels,UINT count,UINT sdk,ID3D11Device** device,D3D_FEATURE_LEVEL* level,
        ID3D11DeviceContext** context) {
        const auto result=Original(devices[I],deviceTrampolines[I])(adapter,type,software,flags,levels,count,sdk,
            device,level,context);
        const DWORD error=GetLastError();
        if(SUCCEEDED(result)&&device&&*device) {
            graphics_api::Note(graphics_api::kD3D11);
            if(D3D11ProxyWanted())adapter_parent::ObserveD3D11(*device);
        }
        SetLastError(error);
        return result;
    }
    template<size_t I> static HRESULT WINAPI CreateDeviceAndSwapChain(IDXGIAdapter* adapter,D3D_DRIVER_TYPE type,
        HMODULE software,UINT flags,const D3D_FEATURE_LEVEL* levels,UINT count,UINT sdk,const DXGI_SWAP_CHAIN_DESC* desc,
        IDXGISwapChain** chain,ID3D11Device** device,D3D_FEATURE_LEVEL* level,ID3D11DeviceContext** context) {
        const auto original=Original(chains[I],chainTrampolines[I]);
        if(!D3D11ProxyWanted())return original(adapter,type,software,flags,levels,count,sdk,desc,chain,device,level,context);
        const auto result=proxy::D3D11ChainCall(original,_ReturnAddress(),adapter,type,software,flags,levels,count,sdk,
            desc,chain,device,level,context);
        const DWORD error=GetLastError();
        if(SUCCEEDED(result)&&((device&&*device)||(chain&&*chain)))graphics_api::Note(graphics_api::kD3D11);
        if(SUCCEEDED(result)&&device&&*device)adapter_parent::ObserveD3D11(*device);
        SetLastError(error);
        return result;
    }
    template<size_t... I> static auto DeviceEntries(std::index_sequence<I...>) {
        return std::array<PFN_D3D11_CREATE_DEVICE,sizeof...(I)>{&CreateDevice<I>...};
    }
    template<size_t... I> static auto ChainEntries(std::index_sequence<I...>) {
        return std::array<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN,sizeof...(I)>{&CreateDeviceAndSwapChain<I>...};
    }
    template<class Fn,size_t N> static FARPROC Bind(std::array<std::atomic<Fn>,N>& originals,const std::array<Fn,N>& entries,
        FARPROC entry) noexcept {
        const auto target=reinterpret_cast<Fn>(entry);
        for(size_t i=0;i<N;++i) {
            if(entries[i]==target)return entry;
            Fn expected=nullptr;
            if(originals[i].compare_exchange_strong(expected,target,std::memory_order_acq_rel)||expected==target)
                return reinterpret_cast<FARPROC>(entries[i]);
        }
        return entry;
    }
    static FARPROC Bind(const char* name,FARPROC entry) noexcept {
        static const auto deviceEntries=DeviceEntries(std::make_index_sequence<8>{});
        static const auto chainEntries=ChainEntries(std::make_index_sequence<8>{});
        return !strcmp(name,"D3D11CreateDevice")?Bind(devices,deviceEntries,entry):Bind(chains,chainEntries,entry);
    }
};
bool PublishFactoryOriginal(const char* name,void* target,void* trampoline) noexcept {
    if (D3D11DeviceName(name)) return D3D11Gateways::PublishOriginal(name,target,trampoline);
    if (!strcmp(name,"CreateDXGIFactory")) return Gateways<Factory0,proxy::FactoryFn>::PublishOriginal(target,trampoline);
    if (!strcmp(name,"CreateDXGIFactory1")) return Gateways<Factory1,proxy::FactoryFn>::PublishOriginal(target,trampoline);
    if (!strcmp(name,"CreateDXGIFactory2")) return Gateways<Factory2,proxy::Factory2Fn>::PublishOriginal(target,trampoline);
    return false;
}
// noslfactory.2: the foreign handler for a scoped factory relay on `target` (null for anything else).
void* FactoryForeign(const char* name,void* target) noexcept {
    if (!strcmp(name,"CreateDXGIFactory")) return Gateways<Factory0,proxy::FactoryFn>::ForeignFor(target);
    if (!strcmp(name,"CreateDXGIFactory1")) return Gateways<Factory1,proxy::FactoryFn>::ForeignFor(target);
    if (!strcmp(name,"CreateDXGIFactory2")) return Gateways<Factory2,proxy::Factory2Fn>::ForeignFor(target);
    return nullptr;
}
bool Eligible(HMODULE module,LPCSTR name,FARPROC original) noexcept {
    // Factory resolution may be called from small-stack engine workers too.
    std::unique_ptr<wchar_t[]> storage(new(std::nothrow) wchar_t[32768]);
    if (!storage) return false;
    wchar_t* path=storage.get();
    wchar_t system[MAX_PATH]{};
    const DWORD count=module?GetModuleFileNameW(module,path,32768):0;
    if (!count||count>=32768||!slots::ImageEntry(module,reinterpret_cast<void*>(original))) return false;
    const wchar_t* leaf=wcsrchr(path,L'\\'); leaf=leaf?leaf+1:path;
    bool eligible=false;
    if (!_wcsicmp(leaf,L"dxgi.dll")) {
        if (!GetSystemDirectoryW(system,MAX_PATH)||wcscat_s(system,L"\\dxgi.dll")) return false;
        eligible=!_wcsicmp(path,system);
        if (!eligible) eligible=slots::ReShadeFactoryExports(module);
        // dxginame.1: this module when it is named dxgi.dll. The game's imports and lookups then reach its forwarding
        // exports, never System32's (Mirror's Edge Catalyst: no menu, no scene feed). Only the export itself: a gateway
        // is this image's code too, and stays as it is.
        if (!eligible) eligible=module==single_module::Self()&&single_module::OwnExport(name,reinterpret_cast<const void*>(original));
    } else if (!_wcsicmp(leaf,L"d3d12.dll")) {
        if (!GetSystemDirectoryW(system,MAX_PATH)||wcscat_s(system,L"\\d3d12.dll")) return false;
        eligible=!_wcsicmp(path,system)
            && GetProcAddress(module,"D3D12CreateDevice")==original;
        if (!eligible && witcher_dots::GameProcess()) {
            // Witcher DOTS must observe the renderer's device even through a
            // local ReShade d3d12.dll (same public ABI); it resolves the native
            // device behind the returned wrapper itself.
            eligible=GetProcAddress(module,"D3D12CreateDevice")==original;
            for (const char* name:{"ReShadeRegisterAddon","ReShadeUnregisterAddon"})
                eligible=slots::ImageEntry(module,reinterpret_cast<void*>(GetProcAddress(module,name)))&&eligible;
        }
    } else if (!_wcsicmp(leaf,L"sl.interposer.dll")) {
        // Establish the expected public interposer export family in this exact
        // loaded image. Never bind a shared/private Streamline COM method.
        eligible=true;
        for (const char* name:{"slInit","slSetD3DDevice","CreateDXGIFactory1","CreateDXGIFactory2"})
            eligible=slots::ImageEntry(module,reinterpret_cast<void*>(GetProcAddress(module,name)))&&eligible;
    }
    HMODULE pinned=nullptr;
    return eligible&&GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(original),&pinned)&&pinned==module;
}
// dx11menu.1: the D3D11 device entries' owners. System32 d3d11.dll; also a local ReShade d3d11.dll and this module
// when it is named d3d11.dll (its d3d11 proxy family), which forward the same public ABI. The entry must be that
// exact image's own export, pinned for the process lifetime.
bool EligibleD3D11(HMODULE module,LPCSTR name,FARPROC original) noexcept {
    std::unique_ptr<wchar_t[]> storage(new(std::nothrow) wchar_t[32768]);
    if (!storage) return false;
    wchar_t* path=storage.get();
    wchar_t system[MAX_PATH]{};
    const DWORD count=module?GetModuleFileNameW(module,path,32768):0;
    if (!count||count>=32768||!slots::ImageEntry(module,reinterpret_cast<void*>(original))
        ||GetProcAddress(module,name)!=original) return false;
    const wchar_t* leaf=wcsrchr(path,L'\\'); leaf=leaf?leaf+1:path;
    if (_wcsicmp(leaf,L"d3d11.dll")||!GetSystemDirectoryW(system,MAX_PATH)||wcscat_s(system,L"\\d3d11.dll")) return false;
    bool eligible=!_wcsicmp(path,system);
    if (!eligible) {
        eligible=true;
        for (const char* entry:{"D3D11CreateDevice","D3D11CreateDeviceAndSwapChain"})
            eligible=slots::ImageEntry(module,reinterpret_cast<void*>(GetProcAddress(module,entry)))&&eligible;
        if (module!=single_module::Self())
            for (const char* entry:{"ReShadeRegisterAddon","ReShadeUnregisterAddon"})
                eligible=slots::ImageEntry(module,reinterpret_cast<void*>(GetProcAddress(module,entry)))&&eligible;
    }
    HMODULE pinned=nullptr;
    return eligible&&GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(original),&pinned)&&pinned==module;
}
// Where Winds Meet's packed executable resolves the interposer's factory
// exports itself: no import slot or GetProcAddress call reaches us, so only
// Streamline's swapchain is created. Route main-executable callers of this
// interposer's public factory entries through the same typed gateways.
// Streamline, middleware and RTXMFG callers keep the original entry.
void ArmInterposerFactories() noexcept {
    const HMODULE interposer=GetModuleHandleW(L"sl.interposer.dll");
    if (!interposer) return;
    for (const char* name:{"CreateDXGIFactory","CreateDXGIFactory1","CreateDXGIFactory2"}) {
        const FARPROC entry=GetProcAddress(interposer,name);
        if (!entry) continue;
        const FARPROC replacement=ResolveProc(interposer,name,entry);
        if (replacement==entry) continue;
        void* trampoline=nullptr;
        if (!caller_scoped_import::PrepareInterposerEntry(reinterpret_cast<void*>(entry),reinterpret_cast<void*>(replacement),name,trampoline)
            || !PublishFactoryOriginal(name,reinterpret_cast<void*>(entry),trampoline)
            || !caller_scoped_import::Activate(reinterpret_cast<void*>(entry),reinterpret_cast<void*>(replacement))) {
            wchar_t line[160]{};
            swprintf_s(line,L"MFG_PROXY_UI interposer-entry inactive symbol=%hs; other factory routes retained",name);
            single_module::Log(line);
        }
    }
}
}
FARPROC ResolveProc(HMODULE module,LPCSTR name,FARPROC original) noexcept {
    if (gInsideOverlay||!single_module::OwnsBackend()||!original||!name||reinterpret_cast<uintptr_t>(name)<=0xffff) return original;
#if MFG_UNLOCK_DIAGNOSTIC_NO_SINGLE_OVERLAY
    return original;
#else
    if (!strcmp(name,"D3D12CreateDevice")) {
        if (!Eligible(module,name,original)||GetProcAddress(module,name)!=original) return original;
        return DeviceGateways::Bind(original);
    }
    // A plugin-only UI still needs the game's factory for standalone SR.
    // Before OptiPluginInit only bind existing imports. Recheck at actual use.
    const bool factory=!strcmp(name,"CreateDXGIFactory")||!strcmp(name,"CreateDXGIFactory1")||!strcmp(name,"CreateDXGIFactory2");
    const bool sr=(factory||D3D11DeviceName(name)) && optiscaler_host::Detected()
        && (native::InsideLoader() ? scene_feed::live::Config().optiUpscaleOnly : scene_feed::live::OptiUpscaleOnly());
    if (!single_module::OverlayAllowed()&&!sr) {
#if MFG_UNLOCK_OVERLAY_MENU_DRAW
        // vkprov.2: except the Vulkan instance and device lifecycle the XeMFG DLSS-G provider records into, while it
        // is installed (checked there); RTXMFG's menu stays off.
        if (name[0]=='v' && name[1]=='k') return vulkan::ResolveLifecycle(module,name,original);
#endif
        return original;
    }
    if (factory) {
        if (sr&&optiscaler_host::IsHostModule(module)) {
            HMODULE pinned=nullptr;
            if (GetProcAddress(module,name)!=original||!slots::ImageEntry(module,reinterpret_cast<void*>(original))
                ||!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
                    reinterpret_cast<LPCWSTR>(original),&pinned)||pinned!=module) return original;
        } else if (!Eligible(module,name,original)) return original;
        if (!strcmp(name,"CreateDXGIFactory")) return Gateways<Factory0,proxy::FactoryFn>::Bind(original);
        if (!strcmp(name,"CreateDXGIFactory1")) return Gateways<Factory1,proxy::FactoryFn>::Bind(original);
        return Gateways<Factory2,proxy::Factory2Fn>::Bind(original);
    }
    // D3D12 and Vulkan applications keep their D3D11 entries untouched.
    // Beside OptiScaler only standalone upscaling needs the D3D11 gateway.
    if (D3D11DeviceName(name)) {
        if ((optiscaler_host::Detected()&&!sr)||!graphics_api::D3D11Game()||!EligibleD3D11(module,name,original))
            return original;
        return D3D11Gateways::Bind(name,original);
    }
#if MFG_UNLOCK_OVERLAY_MENU_DRAW
    if (name[0]=='v' && name[1]=='k') return vulkan::Resolve(module,name,original);
    return ResolveBoundedInput(module,name,original);
#else
    return original;
#endif
#endif
}
bool OwnsInterface(void* object) noexcept {
    return object&&!gInsideOverlay&&proxy::Owned(static_cast<IUnknown*>(object));
}
void DescribeInterface(void* object,wchar_t* text,size_t count) noexcept {
    if (!text||!count) return;
    if (gInsideOverlay) { swprintf_s(text,count,L"%p (overlay call)",object); return; }
    proxy::Describe(static_cast<IUnknown*>(object),text,count);
}
bool WrapUpgradedInterface(void** output) noexcept {
    if (gInsideOverlay||!single_module::OverlayAllowed()) return false;
#if MFG_UNLOCK_DIAGNOSTIC_NO_SINGLE_OVERLAY
    (void)output;
    return false;
#else
    return proxy::WrapUpgraded(output);
#endif
}
namespace {
// noslfactory.1 (Elden Ring). Under the loader lock the factory imports in non-image slots wait for the public-entry
// relays, which need MinHook outside the loader (eldenring.exe and MSFS 2024 keep their imports four bytes off an
// eight-byte boundary). slInit was their only later boundary, and a game without Streamline never calls it: no
// factory proxy, no menu and no SceneFeed seat. Now the first boundary outside the loader takes them, the
// executable's own GetProcAddress call or the patch worker's start. A game whose own Streamline is loaded or sits
// beside the executable keeps slInit, as before.
enum class Deferred : unsigned { eNone, ePending, eRunning, eDone };
std::atomic<Deferred> gDeferred{Deferred::eNone};
// noslfactory.3: set when the retry armed them (no Streamline), read by DeferredFactoryRouteArmed.
std::atomic<bool> gDeferredArmed{false};
// earlyparent.1: the executable's part of EarlyD3D11ParentRoute, judged once, at the first publication. Later the
// feed may have loaded an sl.interposer.dll of its own, which must not pass for the game's.
std::atomic<bool> gLinksD3D11Only{false};
// One publication at a time. Outside the loader a second caller waits for it, so slInit's caller and the
// executable's resolver call return with every factory route armed. Under the loader it returns at once, as before,
// and so does a nested call on the publishing thread.
SRWLOCK gPublicationLock=SRWLOCK_INIT;
std::atomic<DWORD> gPublisher{0};
struct Publication {
    bool entered=false;
    Publication() noexcept {
        const DWORD self=GetCurrentThreadId();
        if (gPublisher.load(std::memory_order_acquire)==self) return;
        if (native::InsideLoader()) { if (!TryAcquireSRWLockExclusive(&gPublicationLock)) return; }
        else AcquireSRWLockExclusive(&gPublicationLock);
        gPublisher.store(self,std::memory_order_release);
        entered=true;
    }
    ~Publication() {
        if (!entered) return;
        gPublisher.store(0,std::memory_order_release);
        ReleaseSRWLockExclusive(&gPublicationLock);
    }
    Publication(const Publication&)=delete;
    Publication& operator=(const Publication&)=delete;
};
// The game's own Streamline: loaded, or sl.interposer.dll beside the executable (MSFS 2024 keeps it there and loads
// it itself). Unknown counts as present, which keeps the existing boundary.
bool GameStreamlinePresent() noexcept {
    if (GetModuleHandleW(L"sl.interposer.dll")) return true;
    std::unique_ptr<wchar_t[]> path(new(std::nothrow) wchar_t[32768]);
    if (!path) return true;
    const DWORD count=GetModuleFileNameW(nullptr,path.get(),32768);
    if (!count||count>=32768) return true;
    wchar_t* slash=wcsrchr(path.get(),L'\\');
    if (!slash||wcscpy_s(slash+1,32768-static_cast<size_t>(slash+1-path.get()),L"sl.interposer.dll")) return true;
    return GetFileAttributesW(path.get())!=INVALID_FILE_ATTRIBUTES;
}
namespace handoff = witcher_dots::handoff;
handoff::Once gWitcherHandoff;

// CWSO and other early ASIs can already own the import. Observe it only:
// the loader's symbol describes the original API, not the current target.
handoff::Sample WitcherDeviceImport(HMODULE game) noexcept {
    using handoff::Route;
    handoff::Sample sample{};
    const bool scanned=slots::VisitImports<true>(game,[&](const char* library,const char* name,void** slot) {
        if (strcmp(name,"D3D12CreateDevice")) return true;
        if (sample.route!=Route::Missing) { sample={Route::Ambiguous}; return true; }
        sample.route=Route::Invalid;
        if (_stricmp(library,"d3d12.dll")||!slots::ImageSlot(game,slot)) return true;
        void* target=protected_pointer::ReadPointer(reinterpret_cast<uintptr_t>(slot));
        HMODULE owner=nullptr;
        if (!target||!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(target),&owner)||!slots::ImageEntry(owner,target)) return true;
        sample.slot=reinterpret_cast<uintptr_t>(slot);
        sample.target=reinterpret_cast<uintptr_t>(target);
        sample.owner=reinterpret_cast<uintptr_t>(owner);
        if (DeviceGateways::Owns(target)) sample.route=Route::Gateway;
        else if (owner!=game&&owner!=single_module::Self()) sample.route=Route::Foreign;
        return true;
    });
    return scanned?sample:handoff::Sample{Route::Invalid};
}
void CheckWitcherImport(const void* caller) noexcept {
    if (!single_module::OwnsBackend()||native::InsideLoader()||!witcher_dots::GameProcess()) return;
    HMODULE game=GetModuleHandleW(nullptr);
    if (!slots::ImageEntry(game,const_cast<void*>(caller))) return;
    const auto sample=WitcherDeviceImport(game);
    if (!gWitcherHandoff.Arm(sample)) return;
    wchar_t path[512]{},line[768]{};
    const auto size=sample.owner?GetModuleFileNameW(reinterpret_cast<HMODULE>(sample.owner),path,_countof(path)):0;
    const auto leaf=wcsrchr(path,L'\\');
    swprintf_s(line,L"RTX_HAIR Witcher device import owner=%s gateway=%u reason=%s slDeviceFallback=%u",
        size&&size<_countof(path)?(leaf?leaf+1:path):L"unknown",
        unsigned(sample.route==handoff::Route::Gateway),handoff::Reason(sample.route),unsigned(sample.Candidate()));
    single_module::Log(line);
}
void PublishFactoryGateway() noexcept {
    HMODULE executable=GetModuleHandleW(nullptr);
    slots::Batch batch;
    // packeddx11.1: relays on the D3D11 device entries. On their own, so that one that can't be placed takes no factory
    // route back with it, and off the stack: this may run in a small-stack worker of the game's.
    std::unique_ptr<slots::Batch> devices;
    const bool loaderCallout=native::InsideLoader();
    const bool dotsDevice=witcher_dots::GameProcess();
    size_t deferred=0;
    // noslfactory.2: the factory imports in this batch, for their relays' foreign handlers once published.
    struct ScopedFactory { const char* name=nullptr; void* expected=nullptr; void* replacement=nullptr; };
    std::array<ScopedFactory,8> factories{};
    size_t factoryCount=0;
    // dx11menu.1: an executable linking D3D12 or Vulkan creation and no D3D11 creation gets no DirectX 11 menu.
    {
        const LinkedApis apis=ScanLinkedApis(executable);
        const uint32_t linked=!apis.valid||apis.d3d11?0u
            :(apis.d3d12?graphics_api::kD3D12Linked:0u)|(apis.vulkan?graphics_api::kVulkanLinked:0u);
        if (linked&&!(graphics_api::Seen()&linked)) {
            graphics_api::Note(linked);
            single_module::Log(L"MFG_PROXY_UI executable links D3D12 or Vulkan creation and no D3D11 creation: no DirectX 11 menu or D3D11 gateway (step=application_api)");
        }
        static std::atomic<bool> judged{false};
        if (!judged.exchange(true,std::memory_order_acq_rel))
            gLinksD3D11Only.store(apis.valid&&apis.d3d11&&!apis.d3d12&&!apis.vulkan&&!apis.other&&!GameStreamlinePresent(),
                std::memory_order_release);
    }
    const bool inspected=slots::VisitImports(executable,[&](const char* name,void** slot) {
        if (strcmp(name,"CreateDXGIFactory")&&strcmp(name,"CreateDXGIFactory1")&&strcmp(name,"CreateDXGIFactory2")
            && !(dotsDevice&&!strcmp(name,"D3D12CreateDevice"))
            && !D3D11DeviceName(name)
            && !(name[0]=='v'&&name[1]=='k')) return true;
        void* value=protected_pointer::ReadPointer(reinterpret_cast<uintptr_t>(slot));
        HMODULE owner=nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(value),&owner)) return true;
        const auto original=reinterpret_cast<FARPROC>(value);
        const auto replacement=ResolveProc(owner,name,original);
        if (original==replacement) return true;
        const bool factory=strcmp(name,"D3D12CreateDevice") && !D3D11DeviceName(name)
            && !(name[0]=='v' && name[1]=='k');
        // packeddx11.1 (GitHub 269): only where the executable links D3D11 and neither D3D12, Vulkan nor Streamline.
        const bool device11=D3D11DeviceName(name) && gLinksD3D11Only.load(std::memory_order_acquire);
        const bool dataSlot=slots::ImageSlot(executable,slot);
        // DllMain retains only aligned data publication. Public-entry fallback
        // is retried synchronously at slInit, before application graphics calls,
        // or in a game without Streamline at ArmDeferredFactoryImports' boundary.
        if (!dataSlot && (loaderCallout || !(factory || device11))) {
            if (factory || device11) ++deferred;
            return true;
        }
        const bool relayedDevice=device11 && !dataSlot;
        if (relayedDevice && !devices) devices.reset(new(std::nothrow) slots::Batch);
        slots::Batch* const into=relayedDevice?devices.get():&batch;
        if (!into || !into->Add(executable,slot,value,reinterpret_cast<void*>(replacement),
                name,factory||device11?&PublishFactoryOriginal:nullptr)) {
            static std::atomic<unsigned> refused{0};
            if (!loaderCallout && refused.fetch_add(1,std::memory_order_relaxed)<8) {
                const char* const reason=dataSlot?"data_slot_not_published"
                    :caller_scoped_import::Refusal(executable,slot,value,name);
                MEMORY_BASIC_INFORMATION page{};
                VirtualQuery(slot,&page,sizeof(page));
                const auto address=reinterpret_cast<uintptr_t>(slot);
                wchar_t line[320]{};
                swprintf_s(line,L"MFG_PROXY_UI graphics import refused symbol=%hs reason=%hs slotRva=0x%llX offset=%u"
                    L" protection=0x%lX; other imports retained",name,reason?reason:"no_room",
                    static_cast<unsigned long long>(address-reinterpret_cast<uintptr_t>(executable)),
                    static_cast<unsigned>(address%8),page.Protect);
                single_module::Log(line);
            }
        } else if (factory && factoryCount<factories.size()) {
            factories[factoryCount++]={name,value,reinterpret_cast<void*>(replacement)};
        }
        return true;
    });
    const bool published=inspected&&batch.Publish();
    if (!published) single_module::Log(L"MFG_PROXY_UI application graphics import publication unavailable; dynamic gateways remain available");
    if (inspected && devices && devices->count && !devices->Publish())
        single_module::Log(L"MFG_PROXY_UI D3D11 device relays unavailable; other graphics routes retained");
    // noslfactory.2: a public-entry factory relay also takes the game's calls that reach it through a detour stacked
    // on it later (when the game starts Steam, the Steam overlay follows dxgi's factory entries into these relays and
    // detours them). Aligned slots publish no trampoline and get no handler.
    size_t foreign=0;
    if (published)
        for (size_t i=0;i<factoryCount;++i)
            if (void* handler=FactoryForeign(factories[i].name,factories[i].expected))
                foreign+=caller_scoped_import::SetForeign(factories[i].expected,factories[i].replacement,handler)?1:0;
    static std::atomic<bool> foreignLogged{false};
    if (foreign && !foreignLogged.exchange(true,std::memory_order_acq_rel)) {
        wchar_t line[200]{};
        swprintf_s(line,L"MFG_PROXY_UI factory relays=%zu also take the game's calls passed on by a detour stacked on"
            L" them later",foreign);
        single_module::Log(line);
    }
    wchar_t line[160]{};
    swprintf_s(line,L"MFG_PROXY_UI armed mainGraphicsImports=%zu graphicsProbes=0 nativeTableWrites=0",
        batch.published+(devices?devices->published:0));
    single_module::Log(line);
    if (deferred) {
        single_module::Log(L"MFG_PROXY_UI unaligned graphics imports deferred to the first boundary outside the loader"
            L" (the executable's GetProcAddress, the worker's start, or slInit when the game has Streamline)");
        Deferred none=Deferred::eNone;
        gDeferred.compare_exchange_strong(none,Deferred::ePending,std::memory_order_acq_rel);
    }
    // Entry relays need MinHook; never from a loader callout (DllMain).
    if (!loaderCallout) ArmInterposerFactories();
    application_imports::ArmStartupDependencies();
}
}
void ArmFactoryGateway() noexcept {
    Publication publication;
    if (!publication.entered) return;
    PublishFactoryGateway();
}
void ArmDeferredFactoryImports(const wchar_t* boundary) noexcept {
    const Deferred state=gDeferred.load(std::memory_order_acquire);
    if ((state!=Deferred::ePending&&state!=Deferred::eRunning)||native::InsideLoader()) return;
    // Waits while another boundary publishes, so this caller too returns with the routes armed.
    Publication publication;
    if (!publication.entered) return;
    Deferred pending=Deferred::ePending;
    if (!gDeferred.compare_exchange_strong(pending,Deferred::eRunning,std::memory_order_acq_rel)) return;
    struct Done {~Done(){gDeferred.store(Deferred::eDone,std::memory_order_release);}} done;
    wchar_t line[256]{};
    if (GameStreamlinePresent()) {
        swprintf_s(line,L"MFG_PROXY_UI deferred factory imports stay with slInit: the game's Streamline is loaded or"
            L" beside the executable (boundary=%s)",boundary?boundary:L"unknown");
        single_module::Log(line);
        return;
    }
    swprintf_s(line,L"MFG_PROXY_UI deferred factory imports armed outside the loader: no Streamline (boundary=%s)",
        boundary?boundary:L"unknown");
    single_module::Log(line);
    gDeferredArmed.store(true,std::memory_order_release);
    PublishFactoryGateway();
}
bool DeferredFactoryRouteArmed() noexcept {
    return gDeferredArmed.load(std::memory_order_acquire);
}
bool EarlyD3D11ParentRoute() noexcept {
    return gLinksD3D11Only.load(std::memory_order_acquire)&&single_module::OverlayAllowed()&&!optiscaler_host::Detected()
        &&graphics_api::D3D11Application();
}
void InstallKnownModules() noexcept {
    if (single_module::OwnsBackend()) install::RequestInstall();
}
void AfterStreamlineDevice(const void* caller,void* device,bool accepted,bool verified) noexcept {
    if (!gWitcherHandoff.Ready()||!device||!single_module::OwnsBackend()||native::InsideLoader()) return;
    const HMODULE game=GetModuleHandleW(nullptr);
    const bool renderer=slots::ImageEntry(game,const_cast<void*>(caller));
    const auto result=gWitcherHandoff.Take(WitcherDeviceImport(game),renderer,accepted,verified);
    if (result==handoff::Once::Result::Changed)
        single_module::Log(L"RTX_HAIR Witcher slSetD3DDevice skipped: device import changed");
    if (result!=handoff::Once::Result::Observe||!rtx_hair::universal::Requested()) return;
    // This is the renderer's accepted D3D12 device before the first LSS
    // query in #247. The normal native-device, adapter and DXR checks apply.
    // Never synthesize a CreateDevice caller for profiled DOTS or late DRED.
    single_module::Log(L"RTX_HAIR Witcher slSetD3DDevice handoff to universal hair");
    rtx_hair::universal::ObserveDevice(static_cast<IUnknown*>(device));
}
void BeforeStreamlineInit(const void* caller) noexcept {
    // Existing early boundary: aligned application imports or caller-scoped
    // public DXGI entries. No graphics creation or native COM table mutation.
    ArmFactoryGateway();
#if !MFG_UNLOCK_DIAGNOSTIC_NO_SINGLE_OVERLAY
    CheckWitcherImport(caller);
    // Dying Light 2 / The Beast: the renderer DLL (rd3d12_x64_rwdi.dll) imports
    // slInit and resolves the interposer's factory exports itself, before this
    // boundary, so no import or resolver gateway sees them. Scope the relays to
    // that verified host as well. Published even if a relay was armed earlier.
    const HMODULE interposer=GetModuleHandleW(L"sl.interposer.dll");
    // OptiScaler UI-delegated mode wraps no factories, so no menu host is needed.
    if (!interposer || !single_module::OwnsBackend() || !single_module::OverlayAllowed()) return;
    HMODULE owner=nullptr;
    if (!caller || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(caller),&owner) || owner==GetModuleHandleW(nullptr)) return;
    const HMODULE host=application_imports::StreamlineHost(caller,interposer);
    const bool published=host && caller_scoped_import::SetInterposerHost(host);
    std::unique_ptr<wchar_t[]> path(new(std::nothrow) wchar_t[32768]);
    if (!path) return;
    const DWORD count=owner?GetModuleFileNameW(owner,path.get(),32768):0;
    if (!count || count>=32768) wcscpy_s(path.get(),32768,L"(unknown)");
    std::unique_ptr<wchar_t[]> line(new(std::nothrow) wchar_t[33000]);
    if (!line) return;
    swprintf_s(line.get(),33000,L"MFG_PROXY_UI interposer-entry host=%s caller=slInit path=%s",
        published?L"published":host?L"conflict":L"rejected",path.get());
    single_module::Log(line.get());
#else
    (void)caller;
#endif
}
}
