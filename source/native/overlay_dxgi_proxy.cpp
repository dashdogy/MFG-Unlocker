// DXGI interface signatures follow the public Windows API. Architecture was
// informed by ReShade 6.8.0 (Patrick Mours, BSD-3-Clause OR MIT): create first,
// then own a proxy with an explicit lifetime. No ReShade code is linked.
#include "overlay_dxgi_proxy.h"
#include "overlay_adapter_parent.h"
#include "overlay_native.h"
#include "single_overlay.h"
#include "fromsoft_fps.h"
#include "fromsoft_fps_policy.h"
#include "overlay_dx12.h"
#include "ampere_flip_metering.h"
#include "ampere_presentation.h"
#include "ampere_provider_arch.h"
#include "overlay_dx11.h"
#include "overlay_graphics_api.h"
#include "overlay_install.h"
#include "overlay_stage.h"
#include "overlay_platform.h"
#include "optiscaler_host.h"
#include "vsync_control.h"
#include "latency_probe.h"
#include "latency_probe_ring.h"
#include "mod_folder.h"
#include "scene_feed/camera_only_present.h"
#include "scene_feed/census_d3d11.h"
#include "scene_feed/census_d3d12.h"
#include "scene_feed/live.h"
#include "scene_feed/live_host.h"
#include "scene_feed/seat_dlssg.h"
#include <d3d12.h>
#include <intrin.h>
#include <mutex>
#if MFG_UNLOCK_XESS
#include "overlay_back_buffers.h"
#include "scene_feed/fullscreen_policy.h"
#include "scene_feed/output_gamma.h"
#include "scene_feed/closing_window.h"
#include "scene_feed/fromsoft_screen.h"
#include "scene_feed/discovery.h"
#include "scene_feed/opti_factory.h"
#include "xess/xess_mod.h"
#include "xess/d3d12_host.h"
#include "xess/live_move_policy.h"
#include <chrono>
#include <cstring>
#endif
#include <atomic>
#include <climits>
#include <new>
#include <array>
#include <string>
#include <vector>

namespace single_overlay::proxy {
using Microsoft::WRL::ComPtr;
namespace {
std::atomic<uint64_t> factories{0}, chains{0}, calls{0}, skipped{0};
std::atomic<uint32_t> liveFactories{0}, liveChains{0};
struct Capacity {
    std::atomic<uint32_t>& live;
    bool held=false;
    explicit Capacity(std::atomic<uint32_t>& value):live(value) {
        uint32_t count=live.load(std::memory_order_relaxed);
        while(count<64)if(live.compare_exchange_weak(count,count+1,std::memory_order_acq_rel)){held=true;break;}
    }
    ~Capacity(){if(held)--live;}
    void Transfer(){held=false;}
};
thread_local uint32_t creationDepth = 0;
struct Creation {
    bool outer = creationDepth++ == 0 && !gInsideOverlay && !native::InsideLoader();
    ~Creation() { --creationDepth; }
};
// A swapchain creation through a factory proxy, whose return gets
// the menu; a frame generator's output chain created inside it does not.
thread_local uint32_t swapchainCreations = 0;
struct SwapchainCreation : Creation {
    SwapchainCreation() { if (outer) ++swapchainCreations; }
    ~SwapchainCreation() { if (outer) --swapchainCreations; }
};
template<class T> struct Lease {
    T* object;
    explicit Lease(T* p) noexcept : object(p) { object->AddRef(); }
    ~Lease() { object->Release(); }
};
// eldenfps.2 (FromSoftware's engine only: fromsoft_fps::FullscreenRefresh is 0 anywhere else). A 60 Hz or unspecified refresh
// in the fullscreen mode the game asks for gets the display's own rate, and each fullscreen change is logged with
// the display's resulting mode, a dozen lines at most.
std::atomic<unsigned> fullscreenLines{0};
bool FullscreenLine() noexcept { return fullscreenLines.fetch_add(1,std::memory_order_relaxed)<12; }
bool RaiseFullscreenRate(DXGI_RATIONAL& rate) noexcept {
    const unsigned hertz=fromsoft_fps::FullscreenRefresh();
    if (!fromsoft_fps::RaiseRefresh(rate.Numerator,rate.Denominator,hertz)) return false;
    rate.Numerator=hertz; rate.Denominator=1;
    return true;
}
void DisplayMode(HWND window,wchar_t* text,size_t count) noexcept {
    const HMONITOR monitor=window?MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST)
        :MonitorFromWindow(nullptr,MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW info{}; info.cbSize=sizeof(info);
    DEVMODEW mode{}; mode.dmSize=sizeof(mode);
    if (!monitor||!GetMonitorInfoW(monitor,&info)||!EnumDisplaySettingsW(info.szDevice,ENUM_CURRENT_SETTINGS,&mode)) {
        swprintf_s(text,count,L"unknown"); return;
    }
    swprintf_s(text,count,L"%lux%lu @ %lu Hz",mode.dmPelsWidth,mode.dmPelsHeight,mode.dmDisplayFrequency);
}
#if MFG_UNLOCK_XESS
// d3d12dlss.1 (scene_feed/live_policy.h PlanOutput): the size of the mode `window`'s display is in.
bool DisplaySize(HWND window,UINT& width,UINT& height) noexcept {
    width=height=0;
    const HMONITOR monitor=window?MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST):nullptr;
    MONITORINFOEXW info{}; info.cbSize=sizeof(info);
    DEVMODEW mode{}; mode.dmSize=sizeof(mode);
    if (!monitor||!GetMonitorInfoW(monitor,&info)||!EnumDisplaySettingsW(info.szDevice,ENUM_CURRENT_SETTINGS,&mode)) return false;
    width=mode.dmPelsWidth; height=mode.dmPelsHeight;
    return width&&height;
}
// A game window in fullscreen: its chain in exclusive fullscreen, or a top-level window without a caption (the popup a
// game makes for fullscreen). A window with a caption is windowed: its chain stays the game's size.
bool FullscreenWindow(HWND window,bool exclusive) noexcept {
    if (exclusive) return true;
    if (!window) return false;
    const LONG_PTR style=GetWindowLongPtrW(window,GWL_STYLE);
    return !(style&WS_CHILD)&&(style&WS_CAPTION)!=WS_CAPTION;
}
// What SceneFeed's DLSS-G chain presents at for the game's size: the display's where PlanOutput scales, else the game's.
scene_feed::live_policy::OutputPlan SceneOutput(bool capable,HWND window,bool exclusive,UINT width,UINT height) noexcept {
    UINT displayWidth=0,displayHeight=0;
    const bool allowed=capable&&FullscreenWindow(window,exclusive)&&DisplaySize(window,displayWidth,displayHeight);
    return scene_feed::live_policy::PlanOutput(allowed,width,height,displayWidth,displayHeight);
}
// fromsoftres.1: a borderless game window whose chain presents at its display's size covers the display (a game that sized
// its window to its own resolution would otherwise show the display-sized chain shrunk into it). Exclusive fullscreen is
// DXGI's to size. Posted to the window's thread (SWP_ASYNCWINDOWPOS): the game's resize may run on a thread that thread
// waits for.
void CoverDisplay(HWND window,bool exclusive) noexcept {
    if (exclusive||!window||!IsWindow(window)) return;
    const HMONITOR monitor=MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{}; info.cbSize=sizeof(info);
    RECT now{};
    if (!monitor||!GetMonitorInfoW(monitor,&info)||!GetWindowRect(window,&now)) return;
    const RECT& display=info.rcMonitor;
    if (now.left==display.left&&now.top==display.top&&now.right==display.right&&now.bottom==display.bottom) return;
    const BOOL moved=SetWindowPos(window,nullptr,display.left,display.top,display.right-display.left,display.bottom-display.top,
        SWP_NOZORDER|SWP_NOACTIVATE|SWP_ASYNCWINDOWPOS);
    static std::atomic<unsigned> lines{0};
    if (lines.fetch_add(1)<8) {
        wchar_t line[220]{};
        swprintf_s(line,L"MFG_PROXY_UI SceneFeed DLSS-G chain at the display's size: the borderless window %ldx%ld covers the display %ldx%ld (asked=%d)",
            now.right-now.left,now.bottom-now.top,display.right-display.left,display.bottom-display.top,int(moved));
        single_module::Log(line);
    }
}
#endif
constexpr GUID factoryId = {0x95f71528,0xa89b,0x4d8a,{0xa3,0x15,0x60,0xca,0x09,0x12,0x10,0x01}};
constexpr GUID chainId = {0x95f71528,0xa89b,0x4d8a,{0xa3,0x15,0x60,0xca,0x09,0x12,0x10,0x02}};
constexpr IID factoryIids[] = {__uuidof(IDXGIFactory),__uuidof(IDXGIFactory1),__uuidof(IDXGIFactory2),
    __uuidof(IDXGIFactory3),__uuidof(IDXGIFactory4),__uuidof(IDXGIFactory5),__uuidof(IDXGIFactory6),__uuidof(IDXGIFactory7)};
constexpr IID chainIids[] = {__uuidof(IDXGISwapChain),__uuidof(IDXGISwapChain1),__uuidof(IDXGISwapChain2),
    __uuidof(IDXGISwapChain3),__uuidof(IDXGISwapChain4)};
constexpr size_t factoryLast[] = {11,13,24,25,27,28,29,31};
constexpr size_t chainLast[] = {17,28,35,39,40};
template<size_t N> int Version(REFIID iid, const IID (&known)[N]) noexcept {
    for (size_t i=0;i<N;++i) if (iid == known[i]) return static_cast<int>(i);
    return -1;
}

// Cache only interfaces actually requested by the application. Querying every
// factory revision speculatively can itself replace a native table after an
// existing overlay has initialized it. Each published interface owns a stable
// reference and is never changed while proxy methods can access it.
template<class Base,size_t N> class InterfaceCache {
    Base* root;
    const unsigned rootVersion;
    std::array<std::atomic<Base*>,N> values{};
public:
    InterfaceCache(Base* p,unsigned v):root(p),rootVersion(v){values[v].store(p);}
    ~InterfaceCache(){Clear();}
    // xemfglive.1: a moved chain's object (owned by the proxy's `original`, as the first root).
    void Rebase(Base* p) noexcept {Clear();root=p;values[rootVersion].store(p);}
    void Clear() noexcept {
        for(size_t i=0;i<N;++i){auto* p=values[i].exchange(nullptr);if(p&&i!=rootVersion)p->Release();}
    }
    Base* Find(unsigned v) const noexcept {
        for(size_t i=v;i<N;++i)if(auto* p=values[i].load(std::memory_order_acquire))return p;
        return nullptr;
    }
    bool Acquire(unsigned v,REFIID iid,size_t last) noexcept {
        if(Find(v))return true;
        void* queried=nullptr;
        const HRESULT hr=root->QueryInterface(iid,&queried);
        if(hr!=S_OK||!queried){if(queried)static_cast<IUnknown*>(queried)->Release();return false;}
        auto* pointer=static_cast<Base*>(queried);
        if(!native::PinInterface(pointer,last)){pointer->Release();return false;}
        Base* expected=nullptr;
        if(!values[v].compare_exchange_strong(expected,pointer,std::memory_order_acq_rel))pointer->Release();
        return true;
    }
    template<class T> T* As(unsigned version) const noexcept {return static_cast<T*>(Find(version));}
};
template<class T> bool AlreadyWrapped(T* object, REFIID iid) noexcept {
    ComPtr<IUnknown> own;
    return object->QueryInterface(iid, reinterpret_cast<void**>(own.GetAddressOf())) == S_OK && own;
}
// Which layers a swap-chain creation passed through. "name+0xRVA"
// for an address inside a module image, "(none)" outside one.
void ModuleAt(const void* address,wchar_t* text,size_t count) noexcept {
    HMODULE module=nullptr;
    if (!address||!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address),&module)||!module) { swprintf_s(text,count,L"(none)"); return; }
    wchar_t path[1024]{};
    const DWORD n=GetModuleFileNameW(module,path,1024);
    const wchar_t* leaf=n&&n<1024?wcsrchr(path,L'\\'):nullptr;
    swprintf_s(text,count,L"%s+0x%llX",leaf?leaf+1:L"(unnamed)",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address)-reinterpret_cast<uintptr_t>(module)));
}
std::atomic<uint64_t> creationsLogged{0};
constexpr uint64_t kCreationLines=16;
void LogSwapchainCreation(const char* method,void* caller,IUnknown* below,HRESULT hr,IUnknown* chain,bool outer) noexcept {
    stage::Note(stage::eSwapchainCreations);
    const uint64_t line=creationsLogged.fetch_add(1,std::memory_order_relaxed)+1;
    if (line>kCreationLines) return;
    wchar_t from[160]{},factory[224]{},created[224]{},text[900]{};
    ModuleAt(caller,from,160);
    Describe(below,factory,224);
    if (SUCCEEDED(hr)) Describe(chain,created,224); else swprintf_s(created,224,L"(failed)");
    swprintf_s(text,L"MFG_PROXY_UI swapchain creation %llu: method=%hs hr=0x%08lX outer=%u caller=%s factoryBelow={%s} chain={%s}",
        static_cast<unsigned long long>(line),method,static_cast<unsigned long>(hr),static_cast<unsigned>(outer),from,factory,created);
    single_module::Log(text);
}

void WrapSwapchain(IDXGISwapChain** result, IUnknown* queue, IDXGIFactory* parent) noexcept;
void WrapStreamlineBase(IDXGISwapChain** result, IUnknown* queue) noexcept;
#if MFG_UNLOCK_XESS
bool WrapHostSwapchain(IDXGISwapChain** result, IUnknown* queue, IDXGIFactory* parent) noexcept;
bool WrapSceneSeatSwapchain(IDXGISwapChain** result, IUnknown* queue, IDXGIFactory* parent) noexcept;
// xemfgseat.1 (scene_feed/fullscreen_policy.h): the proxy WrapHostSwapchain made is SceneFeed's XeMFG seat: V-Sync Off
// while unchosen, and with `emulate` it answers the game's fullscreen calls (and tears, with `tearing`).
void SceneHostChain(IDXGISwapChain* wrapped, bool emulate, bool startFullscreen, IDXGIOutput* output, bool tearing) noexcept;
// d3d12dlss.1: the proxy WrapSceneSeatSwapchain made may present at its display's size (`capable`); `game`, when the chain
// was created at the display's size for a game that renders at game->Width x game->Height.
// optigaps.1: `hdr10`, the chain was made R10G10B10A2 for a game asking for FP16: the game gets FP16 buffers of its own
// (`game`), each Present encodes them as HDR10.
void SceneSeatOutput(IDXGISwapChain* wrapped, bool capable, const DXGI_SWAP_CHAIN_DESC1* game, bool hdr10 = false) noexcept;
// fromsoftres.6 (scene_feed/fullscreen_policy.h EmulateSeat): that proxy answers the game's fullscreen calls with a
// borderless window; `startFullscreen`, the game asked for the chain in fullscreen.
void SceneSeatFullscreen(IDXGISwapChain* wrapped, bool startFullscreen, IDXGIOutput* output) noexcept;
// optigaps.1: a DirectX 12 game asking for FP16 (scRGB) gets an HDR10 chain where a frame generator presents it (the
// DLSS-G seat's chain, OptiScaler's on its FG input route): DLSS-G and XeFG generate nothing on FP16. [SceneFeed] Hdr10.
bool Hdr10Chain(DXGI_FORMAT gameFormat) noexcept;
// optigaps.1: OptiScaler's chain asked for in FP16 on this thread and made R10G10B10A2 (the factory's creation), for
// WrapSwapchain's proxy; the game's own description.
thread_local bool tOptiHdr10 = false;
#endif
// The API of a swapchain creation's device argument; anything unknown takes the D3D12 session (dx11menu.1).
enum class CreationApi { eOther, eD3D12, eD3D11, eD3D10 };
CreationApi DeviceApi(IUnknown* queue) noexcept;
#if MFG_UNLOCK_XESS
void ObserveOptiFactory(IDXGIFactory* factory, unsigned version) noexcept;
#endif
class FactoryProxy final : public IDXGIFactory7 {
public:
    ComPtr<IDXGIFactory> original;
    InterfaceCache<IDXGIFactory,8> interfaces;
    const unsigned version;
    std::atomic<ULONG> refs{1};
    // menuout.1: the factory Streamline's proxy wraps (UnderStreamline).
    bool streamlineBase = false;
    FactoryProxy(ComPtr<IDXGIFactory>&& base, unsigned v) noexcept : original(std::move(base)),interfaces(original.Get(),v),version(v) {
        ++factories;
    }
    ~FactoryProxy() { --liveFactories; }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1,std::memory_order_relaxed)+1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left=refs.fetch_sub(1,std::memory_order_acq_rel)-1;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void** output) override {
        if (!output) return E_POINTER;
        Lease lease(this);
        const int v=Version(iid,factoryIids);
        if (iid==__uuidof(IUnknown)||iid==__uuidof(IDXGIObject)||iid==factoryId||(v>=0&&interfaces.Acquire(unsigned(v),iid,factoryLast[v]))) {
#if MFG_UNLOCK_XESS
            if (v >= 2 && !gInsideOverlay && !native::InsideLoader())
                ObserveOptiFactory(interfaces.As<IDXGIFactory>(unsigned(v)), unsigned(v));
#endif
            *output=static_cast<IDXGIFactory7*>(this); AddRef(); return S_OK;
        }
        // Preserve unknown extension contracts. Only supported DXGI interfaces
        // are advertised by the proxy; no private object layouts are inferred.
        return original->QueryInterface(iid,output);
    }
    // The game's creation gets the menu on what it returns; beneath Streamline,
    // every chain Streamline or DLSS-G creates here inside the game's creation.
    void Wrap(const Creation& creation,IDXGISwapChain** out,IUnknown* q) noexcept {
        if (streamlineBase) { if (!gInsideOverlay) WrapStreamlineBase(out,q); }
        else if (creation.outer) WrapSwapchain(out,q,this);
    }
    template<class T> T* Revision(unsigned v) noexcept {
        // Witcher 3 calls newer methods on its IDXGIFactory creation pointer
        // without QueryInterface. Acquire only the revision actually used;
        // never assume the root pointer exposes that revision's vtable.
        return interfaces.Acquire(v,factoryIids[v],factoryLast[v])?interfaces.As<T>(v):nullptr;
    }
#if MFG_UNLOCK_XESS
    // XeMFG standalone: the host creates the game's chain on XeFG. The menu's proxy must wrap it (its presents and
    // release are the host's frames and teardown), else the host gives it up and the chain is created natively.
    // xemfgseat.1: `sceneSeat`, SceneFeed gave the chain the XeMFG seat: exclusive fullscreen is emulated on it
    // (scene_feed/fullscreen_policy.h), so a chain the game asks for in fullscreen is created windowed.
    // With the emulation the chain also tears where the system supports it (fullscreen_policy.h Tearing).
    bool HostCreate(IUnknown* q,HWND w,const DXGI_SWAP_CHAIN_DESC1& d,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* f,
        IDXGIOutput* o,void* caller,IDXGISwapChain** out,HRESULT& hr,bool sceneSeat=false) noexcept {
        if (scene_feed::live::OptiUpscaleOnly()) return false;
        namespace fp=scene_feed::fullscreen_policy;
        const bool emulate=sceneSeat&&fp::Emulate(scene_feed::live::Config().emulateFullscreen,true,true);
        const auto creation=fp::AtCreation(emulate,!f||f->Windowed);
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC windowed{};
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* given=f;
        if (f&&creation.windowed&&!f->Windowed) { windowed=*f; windowed.Windowed=TRUE; given=&windowed; }
        bool tearing=fp::Tearing(emulate,emulate&&TearingSupported(),
            w?static_cast<uint32_t>(GetWindowLongPtrW(w,GWL_STYLE)):fp::kChild);
        DXGI_SWAP_CHAIN_DESC1 chainDesc=d;
        chainDesc.Flags=fp::ChainFlags(tearing,d.Flags);
        IDXGISwapChain1* created=nullptr;
        // Asked while off as well: the host notes a chain created before the switch (restart needed).
        bool made=xess_d3d12::CreateSwapChain(q,w,&chainDesc,given,o,caller,&created,hr)&&created;
        if (!made&&tearing&&xess_d3d12::Enabled()) {
            // Without tearing then: XeMFG in a window still generates, at most at the display's refresh.
            single_module::Log(L"MFG_PROXY_UI SceneFeed XeMFG seat: XeFG's chain with tearing was refused; created again without it");
            if (created) { created->Release(); created=nullptr; }
            tearing=false;
            made=xess_d3d12::CreateSwapChain(q,w,&d,given,o,caller,&created,hr)&&created;
        }
        if (!made) return false;
        IDXGISwapChain* chain=created;
        if (!WrapHostSwapchain(&chain,q,this)) { xess_d3d12::Abandon(created); return false; }
        if (sceneSeat) SceneHostChain(chain,emulate,creation.startFullscreen,o,tearing);
        *out=chain;
        return true;
    }
    // Whether the system presents with tearing (IDXGIFactory5's DXGI_FEATURE_PRESENT_ALLOW_TEARING).
    bool TearingSupported() noexcept {
        InternalScope internal;
        ComPtr<IDXGIFactory5> factory5;
        BOOL allowed=FALSE;
        return SUCCEEDED(original.As(&factory5))&&factory5
            &&SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,&allowed,sizeof(allowed)))&&allowed;
    }
    // V1.8 SceneFeed (scene_feed/live.h), DLSS-G seat: the game's chain is created through the private Streamline.
    // A factory proxy of ours goes beneath Streamline, as under a Streamline game, so the chain DLSS-G presents on
    // gets the menu on every output frame (WrapStreamlineBase); Streamline's chain for the game gets a proxy that
    // carries the feed's present calls. Anything refused leaves the creation to the routes that follow.
    bool SeatCreate(IUnknown* q,HWND w,const DXGI_SWAP_CHAIN_DESC1& d,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* f,
        IDXGIOutput* o,IDXGISwapChain** out,HRESULT& hr) noexcept {
        const auto refuse=[](const wchar_t* step,HRESULT code) {
            wchar_t line[160]{};
            swprintf_s(line,L"MFG_PROXY_UI SceneFeed DLSS-G chain not created: %s (0x%08lX)",step,static_cast<unsigned long>(code));
            single_module::Log(line); return false;
        };
        if (native::InsideLoader()) return refuse(L"loader_lock",S_OK);
        ComPtr<IDXGIFactory2> streamline;
        {
            Capacity capacity(liveFactories); if(!capacity.held) return refuse(L"factory_capacity",S_OK);
            ComPtr<IDXGIFactory> root=original;
            auto* lower=new(std::nothrow) FactoryProxy(std::move(root),version);
            if (!lower) return refuse(L"allocation",S_OK);
            lower->streamlineBase=true;
            capacity.Transfer();
            IDXGIFactory2* const ours=static_cast<IDXGIFactory7*>(lower);
            IDXGIFactory2* upgraded=ours;
            const bool placed=scene_feed::seat_dlssg::UpgradeFactory(&upgraded)&&upgraded&&upgraded!=ours;
            lower->Release();   // Streamline's proxy keeps ours; refused, ours goes
            if (!placed) return refuse(L"upgrade_factory",S_OK);
            ComPtr<IUnknown> proxy; proxy.Attach(upgraded);
            if (FAILED(proxy.As(&streamline))||!streamline) return refuse(L"factory2",S_OK);
        }
        IDXGISwapChain1* created=nullptr;
        // eldenfps.2: the game's fullscreen mode at the display's rate rather than 60 Hz (Elden Ring only).
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* creationFullscreen=f;
        if (f&&fromsoft_fps::FullscreenRefresh()) {
            fullscreen=*f;
            const DXGI_RATIONAL asked=fullscreen.RefreshRate;
            if (RaiseFullscreenRate(fullscreen.RefreshRate)) creationFullscreen=&fullscreen;
            if (FullscreenLine()) {
                wchar_t line[200]{};
                swprintf_s(line,L"MFG_PROXY_UI fullscreen mode at the game's chain creation: windowed=%d %ux%u refresh %u/%u -> %u/%u",
                    static_cast<int>(f->Windowed),d.Width,d.Height,asked.Numerator,asked.Denominator,
                    creationFullscreen->RefreshRate.Numerator,creationFullscreen->RefreshRate.Denominator);
                single_module::Log(line);
            }
        }
        // fromsoftres.6: FromSoftware's engine gets a borderless window for its exclusive fullscreen here too.
        namespace fp=scene_feed::fullscreen_policy;
        const bool emulate=fp::EmulateSeat(scene_feed::live::Config().emulateFullscreen,scene_feed::fromsoft_screen::DetectCs());
        const auto creation=fp::AtCreation(emulate,!f||f->Windowed);
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC windowed{};
        if (creationFullscreen&&creation.windowed&&!creationFullscreen->Windowed) {
            windowed=*creationFullscreen;
            windowed.Windowed=TRUE;
            creationFullscreen=&windowed;
        }
        // d3d12dlss.1: a game in fullscreen set below its display's size: the chain has the display's size and the game
        // renders into buffers of its own (scene_feed/live_policy.h PlanOutput).
        const char* dlssWhy="";
        const bool capable=scene_feed::live::Config().scaleOutput&&scene_feed::live::Config().dlss
            &&scene_feed::seat_dlssg::DlssAvailable(dlssWhy);
        const auto output=SceneOutput(capable,w,f&&!f->Windowed,d.Width,d.Height);
        DXGI_SWAP_CHAIN_DESC1 chainDesc=d;
        if (output.scaled) { chainDesc.Width=output.width; chainDesc.Height=output.height; }
        // optigaps.1: an FP16 game's chain in HDR10 (the bridge's conversion, for DirectX 12).
        const bool hdr10=Hdr10Chain(d.Format);
        if (hdr10) chainDesc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
        // Streamline creates on our factory beneath it; gInsideOverlay stays clear so that chain gets its menu.
        hr=streamline->CreateSwapChainForHwnd(scene_feed::seat_dlssg::CreationQueue(q),w,&chainDesc,creationFullscreen,o,&created);
        if (FAILED(hr)||!created) { if (created) created->Release(); return refuse(L"create",hr); }
        IDXGISwapChain* chain=created;
        IDXGISwapChain* const streamlineChain=created;
        if (!WrapSceneSeatSwapchain(&chain,q,this)) { created->Release(); return refuse(L"wrap",S_OK); }
        SceneSeatOutput(chain,capable,output.scaled||hdr10?&d:nullptr,hdr10);
        if (emulate) SceneSeatFullscreen(chain,creation.startFullscreen,o);
        DXGI_SWAP_CHAIN_DESC1 actual{};
        {
            InternalScope internal;
            if (FAILED(created->GetDesc1(&actual))) actual=d;
        }
        scene_feed::seat_dlssg::ChainCreated(streamlineChain,actual.Width,actual.Height);
        xess_d3d12::SceneSeatChain();   // xemfgseat.1: XeMFG, when on, runs behind this Streamline
        single_module::Log(L"MFG_PROXY_UI SceneFeed DLSS-G chain created through the private Streamline");
        *out=chain;
        hr=S_OK;
        return true;
    }
    // fromsoftres.7: a window hidden when its last chain went (closing_window.h) is wanted after all.
    static void ShowClosingWindow(HWND w) noexcept {
        if (scene_feed::closing_window::ShowAgain(w))
            single_module::Log(L"MFG_PROXY_UI the game makes another chain for its hidden window: shown again");
    }
    // V1.8 SceneFeed: a DirectX 11 game's chain goes through the DirectX 12 bridge (scene_feed/live_bridge.h), and a
    // DirectX 12 game's chain through the private Streamline when DLSS-G is its seat. False: created as before
    // (the XeMFG seat is the XeMFG host's own takeover below; `seat` says it is SceneFeed's).
    bool SceneCreate(IUnknown* q,HWND w,const DXGI_SWAP_CHAIN_DESC1& d,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* f,
        IDXGIOutput* o,IDXGISwapChain** out,HRESULT& hr,scene_feed::live_policy::Seat& seat) noexcept {
        seat=scene_feed::live_policy::Seat::eNone;
        if (!q||!scene_feed::live::Wanted()) return false;
        const auto api=DeviceApi(q);
        if (api==CreationApi::eD3D11) return scene_feed::live::CreateD3D11(original.Get(),q,w,d,f,out,hr);
        if (api!=CreationApi::eD3D12) return false;
        seat=scene_feed::live::SeatForD3D12(q,w,d);
        if (seat!=scene_feed::live_policy::Seat::eDlssg) return false;
        return SeatCreate(q,w,d,f,o,out,hr);
    }
    // xemfglive.1: a native chain for a moving proxy, through the layers beneath this factory, with no menu proxy.
    HRESULT CreateNative(IUnknown* q,HWND w,const DXGI_SWAP_CHAIN_DESC1& d,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* f,
        IDXGISwapChain1** out) noexcept {
        Lease lease(this); SwapchainCreation creation;
        auto* target=Revision<IDXGIFactory2>(2);
        if (!target||!out) return E_NOINTERFACE;
        const HRESULT hr=target->CreateSwapChainForHwnd(q,w,&d,f,nullptr,out);
        LogSwapchainCreation("CreateSwapChainForHwnd (XeMFG live move)",_ReturnAddress(),target,hr,out?*out:nullptr,creation.outer);
        return hr;
    }
    // optigaps.1: OptiScaler's chain on its FG input route for a DirectX 12 game asking for FP16 (scRGB) is made
    // R10G10B10A2: OptiScaler's XeFG and DLSSG generate nothing on FP16. WrapSwapchain's proxy gives the game FP16 buffers
    // of its own and encodes each frame as HDR10 (OptiHdr10Chain). On this thread until the creation returns.
    bool OptiHdr10(IUnknown* q,DXGI_FORMAT format) noexcept {
        return q&&Hdr10Chain(format)&&optiscaler_host::Detected()&&scene_feed::live::opti::Route()&&DeviceApi(q)==CreationApi::eD3D12;
    }
#endif
    HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown* q,DXGI_SWAP_CHAIN_DESC* d,IDXGISwapChain** out) override {
        Lease lease(this); SwapchainCreation creation;
#if MFG_UNLOCK_XESS
        if (creation.outer&&!streamlineBase&&d&&out) {
            ShowClosingWindow(d->OutputWindow);
            DXGI_SWAP_CHAIN_DESC1 d1{d->BufferDesc.Width,d->BufferDesc.Height,d->BufferDesc.Format,FALSE,d->SampleDesc,
                d->BufferUsage,d->BufferCount,DXGI_SCALING_STRETCH,d->SwapEffect,DXGI_ALPHA_MODE_UNSPECIFIED,d->Flags};
            DXGI_SWAP_CHAIN_FULLSCREEN_DESC f{d->BufferDesc.RefreshRate,d->BufferDesc.ScanlineOrdering,d->BufferDesc.Scaling,d->Windowed};
            HRESULT hr=E_FAIL;
            auto seat=scene_feed::live_policy::Seat::eNone;
            if (SceneCreate(q,d->OutputWindow,d1,&f,nullptr,out,hr,seat)) return hr;
            if (HostCreate(q,d->OutputWindow,d1,&f,nullptr,_ReturnAddress(),out,hr,seat==scene_feed::live_policy::Seat::eXemfg)) return hr;
        }
#endif
#if MFG_UNLOCK_XESS
        DXGI_SWAP_CHAIN_DESC hdr10Desc{};
        DXGI_SWAP_CHAIN_DESC* const asked=d;
        if (creation.outer&&!streamlineBase&&d&&out&&OptiHdr10(q,d->BufferDesc.Format)) {   // optigaps.1
            hdr10Desc=*d;
            hdr10Desc.BufferDesc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
            d=&hdr10Desc;
            tOptiHdr10=true;
        }
#endif
        HRESULT hr=original->CreateSwapChain(q,d,out);
#if MFG_UNLOCK_XESS
        if (tOptiHdr10&&FAILED(hr)) { tOptiHdr10=false; d=asked; hr=original->CreateSwapChain(q,d,out); }   // as the game asked
#endif
        LogSwapchainCreation("CreateSwapChain",_ReturnAddress(),original.Get(),hr,out?*out:nullptr,creation.outer);
        if (SUCCEEDED(hr)&&out&&*out) Wrap(creation,out,q);
#if MFG_UNLOCK_XESS
        // A chain made HDR10 that no proxy took (WrapSwapchain refused it) goes back to the game's FP16 before the game
        // holds a buffer of it.
        if (tOptiHdr10&&SUCCEEDED(hr)&&out&&*out) {
            const HRESULT back=(*out)->ResizeBuffers(0,0,0,asked->BufferDesc.Format,asked->Flags);
            wchar_t line[160]{}; swprintf_s(line,L"MFG_PROXY_UI OptiScaler's chain made HDR10 was not wrapped: back to FP16, hr=0x%08lX",static_cast<unsigned long>(back));
            single_module::Log(line);
        }
        tOptiHdr10=false;
#endif
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* q,HWND w,const DXGI_SWAP_CHAIN_DESC1* d,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* f,IDXGIOutput* o,IDXGISwapChain1** out) override {
        Lease lease(this); SwapchainCreation creation;
        auto* target=Revision<IDXGIFactory2>(2);
        if (!target) return E_NOINTERFACE;
#if MFG_UNLOCK_XESS
        if (creation.outer&&!streamlineBase&&d&&out) {
            ShowClosingWindow(w);
            HRESULT hr=E_FAIL;
            auto seat=scene_feed::live_policy::Seat::eNone;
            if (SceneCreate(q,w,*d,f,o,reinterpret_cast<IDXGISwapChain**>(out),hr,seat)) return hr;
            if (HostCreate(q,w,*d,f,o,_ReturnAddress(),reinterpret_cast<IDXGISwapChain**>(out),hr,
                seat==scene_feed::live_policy::Seat::eXemfg)) return hr;
        }
#endif
#if MFG_UNLOCK_XESS
        DXGI_SWAP_CHAIN_DESC1 hdr10Desc{};
        const DXGI_SWAP_CHAIN_DESC1* const asked=d;
        if (creation.outer&&!streamlineBase&&d&&out&&OptiHdr10(q,d->Format)) {   // optigaps.1
            hdr10Desc=*d;
            hdr10Desc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
            d=&hdr10Desc;
            tOptiHdr10=true;
        }
#endif
        HRESULT hr=target->CreateSwapChainForHwnd(q,w,d,f,o,out);
#if MFG_UNLOCK_XESS
        if (tOptiHdr10&&FAILED(hr)) { tOptiHdr10=false; d=asked; hr=target->CreateSwapChainForHwnd(q,w,d,f,o,out); }   // as the game asked
#endif
        LogSwapchainCreation("CreateSwapChainForHwnd",_ReturnAddress(),target,hr,out?*out:nullptr,creation.outer);
        if (SUCCEEDED(hr)&&out&&*out) Wrap(creation,reinterpret_cast<IDXGISwapChain**>(out),q);
#if MFG_UNLOCK_XESS
        // A chain made HDR10 that no proxy took (WrapSwapchain refused it) goes back to the game's FP16 before the game
        // holds a buffer of it.
        if (tOptiHdr10&&SUCCEEDED(hr)&&out&&*out) {
            const HRESULT back=(*out)->ResizeBuffers(0,0,0,asked->Format,asked->Flags);
            wchar_t line[160]{}; swprintf_s(line,L"MFG_PROXY_UI OptiScaler's chain made HDR10 was not wrapped: back to FP16, hr=0x%08lX",static_cast<unsigned long>(back));
            single_module::Log(line);
        }
        tOptiHdr10=false;
#endif
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown* q,IUnknown* w,const DXGI_SWAP_CHAIN_DESC1* d,
        IDXGIOutput* o,IDXGISwapChain1** out) override {
        Lease lease(this); SwapchainCreation creation;
        auto* target=Revision<IDXGIFactory2>(2);
        if (!target) return E_NOINTERFACE;
        const HRESULT hr=target->CreateSwapChainForCoreWindow(q,w,d,o,out);
        LogSwapchainCreation("CreateSwapChainForCoreWindow",_ReturnAddress(),target,hr,out?*out:nullptr,creation.outer);
        if (SUCCEEDED(hr)&&out&&*out) Wrap(creation,reinterpret_cast<IDXGISwapChain**>(out),q);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown* q,const DXGI_SWAP_CHAIN_DESC1* d,
        IDXGIOutput* o,IDXGISwapChain1** out) override {
        Lease lease(this); SwapchainCreation creation;
        auto* target=Revision<IDXGIFactory2>(2);
        if (!target) return E_NOINTERFACE;
        const HRESULT hr=target->CreateSwapChainForComposition(q,d,o,out);
        LogSwapchainCreation("CreateSwapChainForComposition",_ReturnAddress(),target,hr,out?*out:nullptr,creation.outer);
        if (SUCCEEDED(hr)&&out&&*out) Wrap(creation,reinterpret_cast<IDXGISwapChain**>(out),q);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) override { Lease lease(this); return interfaces.As<IDXGIFactory>(0)->SetPrivateData(Name,DataSize,pData); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) override { Lease lease(this); return interfaces.As<IDXGIFactory>(0)->SetPrivateDataInterface(Name,pUnknown); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) override { Lease lease(this); return interfaces.As<IDXGIFactory>(0)->GetPrivateData(Name,pDataSize,pData); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void **ppParent) override { Lease lease(this); return interfaces.As<IDXGIFactory>(0)->GetParent(riid,ppParent); }
    // noslfactory.3: an adapter this proxy gives a main-executable caller arms the adapter-parent route in a game
    // whose D3D12CreateDevice no gateway sees (adapter_parent::ObserveEnumerated). The adapter itself is returned as is.
    static HRESULT Enumerated(HRESULT hr,void* adapter,void* caller) noexcept {
        const bool deferred=DeferredFactoryRouteArmed();
        const bool earlyParent=optiscaler_host::RunningUnderWine() && graphics_api::D3D11Application()
            && scene_feed::live::OptiUpscaleOnly();
        if (SUCCEEDED(hr)&&adapter&&(deferred||earlyParent)&&slots::ImageEntry(GetModuleHandleW(nullptr),caller)) {
            adapter_parent::ObserveEnumerated(static_cast<IUnknown*>(adapter));
            if (deferred) scene_feed::live::OnAdapterEnumerated(); // d3d12taa.1: the DirectX 12 observer watches for the device
        } else if (SUCCEEDED(hr)&&adapter&&EarlyD3D11ParentRoute()&&slots::ImageEntry(GetModuleHandleW(nullptr),caller)) {
            adapter_parent::ObserveEnumeratedD3D11(static_cast<IUnknown*>(adapter)); // earlyparent.1
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE EnumAdapters(UINT Adapter, IDXGIAdapter **ppAdapter) override { Lease lease(this); const HRESULT hr=interfaces.As<IDXGIFactory>(0)->EnumAdapters(Adapter,ppAdapter); return Enumerated(hr,ppAdapter?*ppAdapter:nullptr,_ReturnAddress()); }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND WindowHandle, UINT Flags) override { Lease lease(this); return interfaces.As<IDXGIFactory>(0)->MakeWindowAssociation(WindowHandle,Flags); }
    HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND *pWindowHandle) override { Lease lease(this); return interfaces.As<IDXGIFactory>(0)->GetWindowAssociation(pWindowHandle); }
    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE Module, IDXGIAdapter **ppAdapter) override { Lease lease(this); return interfaces.As<IDXGIFactory>(0)->CreateSoftwareAdapter(Module,ppAdapter); }
    HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT Adapter, IDXGIAdapter1 **ppAdapter) override { Lease lease(this); auto* target=Revision<IDXGIFactory1>(1); const HRESULT hr=target?target->EnumAdapters1(Adapter,ppAdapter):E_NOINTERFACE; return Enumerated(hr,ppAdapter?*ppAdapter:nullptr,_ReturnAddress()); }
    BOOL STDMETHODCALLTYPE IsCurrent() override { Lease lease(this); auto* target=Revision<IDXGIFactory1>(1); return target?target->IsCurrent():FALSE; }
    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { Lease lease(this); auto* target=Revision<IDXGIFactory2>(2); return target?target->IsWindowedStereoEnabled():FALSE; }
    HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE hResource, LUID *pLuid) override { Lease lease(this); auto* target=Revision<IDXGIFactory2>(2); return target?target->GetSharedResourceAdapterLuid(hResource,pLuid):E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND WindowHandle, UINT wMsg, DWORD *pdwCookie) override { Lease lease(this); auto* target=Revision<IDXGIFactory2>(2); return target?target->RegisterStereoStatusWindow(WindowHandle,wMsg,pdwCookie):E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE hEvent, DWORD *pdwCookie) override { Lease lease(this); auto* target=Revision<IDXGIFactory2>(2); return target?target->RegisterStereoStatusEvent(hEvent,pdwCookie):E_NOINTERFACE; }
    void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD dwCookie) override { Lease lease(this); auto* target=Revision<IDXGIFactory2>(2); if(target)target->UnregisterStereoStatus(dwCookie); }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND WindowHandle, UINT wMsg, DWORD *pdwCookie) override { Lease lease(this); auto* target=Revision<IDXGIFactory2>(2); return target?target->RegisterOcclusionStatusWindow(WindowHandle,wMsg,pdwCookie):E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE hEvent, DWORD *pdwCookie) override { Lease lease(this); auto* target=Revision<IDXGIFactory2>(2); return target?target->RegisterOcclusionStatusEvent(hEvent,pdwCookie):E_NOINTERFACE; }
    void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD dwCookie) override { Lease lease(this); auto* target=Revision<IDXGIFactory2>(2); if(target)target->UnregisterOcclusionStatus(dwCookie); }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { Lease lease(this); auto* target=Revision<IDXGIFactory3>(3); return target?target->GetCreationFlags():0; }
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID AdapterLuid, REFIID riid, void **ppvAdapter) override { Lease lease(this); auto* target=Revision<IDXGIFactory4>(4); const HRESULT hr=target?target->EnumAdapterByLuid(AdapterLuid,riid,ppvAdapter):E_NOINTERFACE; return Enumerated(hr,ppvAdapter?*ppvAdapter:nullptr,_ReturnAddress()); }
    HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID riid, void **ppvAdapter) override { Lease lease(this); auto* target=Revision<IDXGIFactory4>(4); const HRESULT hr=target?target->EnumWarpAdapter(riid,ppvAdapter):E_NOINTERFACE; return Enumerated(hr,ppvAdapter?*ppvAdapter:nullptr,_ReturnAddress()); }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(DXGI_FEATURE Feature, void *pFeatureSupportData, UINT FeatureSupportDataSize) override { Lease lease(this); auto* target=Revision<IDXGIFactory5>(5); return target?target->CheckFeatureSupport(Feature,pFeatureSupportData,FeatureSupportDataSize):E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(UINT Adapter, DXGI_GPU_PREFERENCE GpuPreference, REFIID riid, void **ppvAdapter) override { Lease lease(this); auto* target=Revision<IDXGIFactory6>(6); const HRESULT hr=target?target->EnumAdapterByGpuPreference(Adapter,GpuPreference,riid,ppvAdapter):E_NOINTERFACE; return Enumerated(hr,ppvAdapter?*ppvAdapter:nullptr,_ReturnAddress()); }
    HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE hEvent, DWORD *pdwCookie) override { Lease lease(this); auto* target=Revision<IDXGIFactory7>(7); return target?target->RegisterAdaptersChangedEvent(hEvent,pdwCookie):E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD dwCookie) override { Lease lease(this); auto* target=Revision<IDXGIFactory7>(7); return target?target->UnregisterAdaptersChangedEvent(dwCookie):E_NOINTERFACE; }
};

#if MFG_UNLOCK_XESS
// xemfglive.2: the latency waitable a game takes from a movable chain is the proxy's own semaphore. The bridge waits on
// the current chain's waitable and releases the game's semaphore once per frame that chain lets through, so the wait
// survives moves; DXGI's own handle is wait-only and nothing could signal it once its chain is gone.
class LatencyBridge {
    HANDLE thread_=nullptr,stop_=nullptr,from_=nullptr,to_=nullptr;
    static DWORD WINAPI Run(void* raw) {
        auto* self=static_cast<LatencyBridge*>(raw);
        const HANDLE waits[2]={self->stop_,self->from_};
        for (;;) {
            if (WaitForMultipleObjects(2,waits,FALSE,INFINITE)!=WAIT_OBJECT_0+1) break;
            // Over the game's maximum the release fails harmlessly; anything else ends the bridge.
            if (!ReleaseSemaphore(self->to_,1,nullptr)&&GetLastError()!=ERROR_TOO_MANY_POSTS) break;
        }
        return 0;
    }
public:
    // Takes both handles when it starts (Stop closes them); on false they stay the caller's.
    bool Start(HANDLE from,HANDLE to) noexcept {
        Stop();
        if (!from||!to) return false;
        stop_=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        from_=from; to_=to;
        thread_=stop_?CreateThread(nullptr,0,Run,this,0,nullptr):nullptr;
        // The game waits on the far side of this thread every frame: it wakes before the game's other work.
        if (thread_) { SetThreadPriority(thread_,THREAD_PRIORITY_HIGHEST); return true; }
        from_=to_=nullptr;
        Stop();
        return false;
    }
    void Stop() noexcept {
        if (thread_) { SetEvent(stop_); WaitForSingleObject(thread_,INFINITE); CloseHandle(thread_); thread_=nullptr; }
        for (HANDLE* handle:{&stop_,&from_,&to_}) if (*handle) { CloseHandle(*handle); *handle=nullptr; }
    }
    ~LatencyBridge(){Stop();}
};
bool SameObject(IUnknown* a,IUnknown* b) noexcept {
    if (!a||!b) return false;
    ComPtr<IUnknown> left,right;
    return SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&left)))&&SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&right)))&&left==right;
}
HANDLE DuplicateOwn(HANDLE handle) noexcept {
    HANDLE copy=nullptr;
    return handle&&DuplicateHandle(GetCurrentProcess(),handle,GetCurrentProcess(),&copy,0,FALSE,DUPLICATE_SAME_ACCESS)?copy:nullptr;
}
constexpr LONG kWaitableMaximum=DXGI_MAX_SWAP_CHAIN_BUFFERS;
// xemfglive.3/.6: a move at a Present waits this long for the game's DLSS-G to be Off and its feature released.
constexpr uint64_t kDlssgOffWaitMs=5000;
// xemfglive.9: Streamline frees DLSS-G's released buffers (about 1 GB at 4K) only in its own Present bookkeeping, a few
// frames late, and XeFG's chain bypasses Streamline, so the native chain presents this many frames after the release.
constexpr uint32_t kStreamlineCollectPresents=12;
constexpr uint64_t kMoveVramLogDelayMs=3000;
// takeover.1: milliseconds between a live move's steps (xess_d3d12::MoveTimes).
struct MoveClock {
    std::chrono::steady_clock::time_point last=std::chrono::steady_clock::now();
    uint32_t Lap() noexcept {
        const auto now=std::chrono::steady_clock::now();
        const auto passed=std::chrono::duration_cast<std::chrono::milliseconds>(now-last).count();
        last=now;
        return static_cast<uint32_t>(passed);
    }
};
// takeover.1: what a game may have set on its chain besides the latency, colour space and HDR metadata the proxy
// records: read from the old chain before it goes, set on the new one.
struct CarriedState {
    bool sourceSize=false,rotation=false,background=false,matrix=false;
    UINT width=0,height=0;
    DXGI_MODE_ROTATION mode=DXGI_MODE_ROTATION_UNSPECIFIED;
    DXGI_RGBA color{};
    DXGI_MATRIX_3X2_F transform{};
};
#endif
class SwapchainProxy;
struct PresentCall {
    SwapchainProxy* object;
    PresentCall* previous;
    bool outer=true;
    static thread_local PresentCall* current;
    explicit PresentCall(SwapchainProxy* p) : object(p),previous(current) {
        for (auto* call=previous;call;call=call->previous) if(call->object==p) outer=false;
        current=this;
    }
    ~PresentCall(){current=previous;}
};
thread_local PresentCall* PresentCall::current=nullptr;

class SwapchainProxy final : public IDXGISwapChain4 {
public:
    ComPtr<IDXGISwapChain> original;
    InterfaceCache<IDXGISwapChain,5> interfaces;
    ComPtr<IDXGIFactory> parent;
    dx12::Session* renderer;
    // dx11menu.1: a DirectX 11 swapchain's menu session (renderer is null then).
    dx11::Session* renderer11 = nullptr;
    const unsigned version;
    std::atomic<ULONG> refs{1};
    // XeSS provider swapchains retire with their FG context; other chains
    // never set a provider generation and never retire early.
    std::mutex methodMutex;
    ComPtr<IDXGISwapChain> providerChain;
    uint64_t providerGeneration = 0;
    uint32_t activeMethods = 0;
    bool providerRetired = false;
    // XeFG's native output chain under OptiScaler (generation =
    // its context's): the menu only, XeFG's sync intervals unchanged.
    bool outputLayer = false;
    // menuout.1: also an output layer, DLSS-G's chain beneath Streamline.
    bool streamlineBase = false;
#if MFG_UNLOCK_XESS
    // XeFG's proxy chain of the XeMFG standalone host (xess/d3d12_host.h).
    bool xemfgHost = false;
    // V1.8 SceneFeed: the private Streamline's chain for the game (WrapSceneSeatSwapchain). Never moved.
    bool sceneSeat = false;
    bool ngxOnly = false;
    // d3d12dlss.1 (scene_feed/live_policy.h PlanOutput): that chain may present at its display's size while the game
    // renders smaller. Then the game's buffers are backBuffers' (scaled) and the chain has the display's size.
    bool scaleOutput = false;
    // fromsoftres.5: the WM_SIZE the game's window is owed when that chain's display keeps its size (TellSize).
    scene_feed::live_policy::SizeNotice sizeNotice;
    // optigaps.1: OptiScaler's chain on its FG input route (OptiScaledChain): scaled the same way, the feed upscaling
    // inside OptiScaler's present.
    bool optiScaled = false;
    // optigaps.1: the chain is R10G10B10A2 in HDR10 while the game renders FP16 (scRGB) into backBuffers' (Hdr10Chain);
    // the colour space the game set is its own, the chain keeps G2084_NONE_P2020.
    bool hdr10 = false;
    DXGI_COLOR_SPACE_TYPE gameColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
    // xemfglive.1 (xess/d3d12_host.h Move): what moving the game's D3D12 chain to XeFG or back needs. `moving` refuses
    // other calls meanwhile; without ownWaitable (xemfglive.2), a game that took the chain's own waitable pins it.
    ComPtr<IUnknown> creationQueue;
    bool queueReassigned = false;   // an accepted ResizeBuffers1 left this queue
    bool buffersInUse = false;      // under methodMutex, for the duration of an outer Present or resize
    HWND window = nullptr;
    uint32_t askedGeneration = 0;
    bool moving = false;
    bool colorSpaceSet = false;
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool hdrSet = false;
    DXGI_HDR_METADATA_TYPE hdrType = DXGI_HDR_METADATA_TYPE_NONE;
    std::vector<uint8_t> hdrData;
    UINT maxLatency = 0;
    HANDLE ownWaitable = nullptr;    // the proxy's semaphore; games get duplicates of it
    bool forwardedWaitable = false;  // a game took the chain's own waitable (no ownWaitable)
    HANDLE presentRelease = nullptr; // ours, of ownWaitable, released after each Present
    LatencyBridge bridge;
    // xemfglive.3: the proxy's own back buffers, and a move pending for a later Present (MoveAtPresent).
    BackBuffers backBuffers;
    bool presentMove = false;
    uint64_t presentMoveStart = 0;
    // xemfglive.9: native Presents since DLSS-G's release; when video memory is logged again (0: not due).
    uint32_t collectPresents = 0;
    uint64_t vramLogAt = 0;
    // takeover.1 (xess/live_move_policy.h): a move at a Present that was refused for a moment: its first refusal, when
    // it tries next (0: the next Present), its refusals and those for a held chain. A move in the game's resize: the
    // window's nudges for this position of the switch, and when it is nudged again (0: not).
    uint64_t firstRefusal = 0, retryAt = 0;
    uint32_t moveTries = 0, sharedTries = 0;
    uint32_t resizeAsks = 0;
    uint64_t reaskAt = 0;
    // xemfgseat.1 (scene_feed/fullscreen_policy.h): the game's exclusive fullscreen is emulated on this chain (a SceneFeed
    // chain on the XeMFG host's takeover seat). The state the game is told, under fullscreenMutex (never held while the
    // window is changed: its thread may ask for the state meanwhile); the window's style and place before it, for the
    // way back.
    // A SceneFeed chain on the XeMFG seat (V-Sync Off while unchosen, as the DLSS-G seat's), and one created with
    // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING by the mod (kept on its resizes; its Presents at interval 0 tear).
    bool sceneHost = false;
    bool tearing = false;
    bool emulateFullscreen = false;
    std::mutex fullscreenMutex;
    bool emulatedFullscreen = false;
    ComPtr<IDXGIOutput> emulatedOutput;
    bool windowSaved = false;
    LONG_PTR savedStyle = 0, savedExStyle = 0;
    RECT savedRect{};
    // fromsoftres.7 (scene_feed/closing_window.h): the window of a game on FromSoftware's engine, hidden once the game
    // has let go of this chain.
    HWND closingWindow = nullptr;
#endif
    struct Method {
        SwapchainProxy* object;
        bool valid;
#if MFG_UNLOCK_XESS
        bool usesBuffers = false;
        // Pair and PresentImage borrow textures and a fence until this call ends. A concurrent
        // resize must not retire them in the gap between taking a snapshot and submitting it.
        bool UseBuffers() noexcept {
            if (!object->creationQueue) return true;
            std::lock_guard lock(object->methodMutex);
            if (object->buffersInUse) return false;
            usesBuffers=object->buffersInUse=true;
            return true;
        }
#endif
        explicit Method(SwapchainProxy* p) : object(p) {
            object->AddRef();
            std::lock_guard lock(object->methodMutex);
            valid = !object->providerRetired;
#if MFG_UNLOCK_XESS
            valid = valid && !object->moving;
#endif
            if (valid) ++object->activeMethods;
        }
        ~Method() {
            if (valid) {
                std::lock_guard lock(object->methodMutex);
#if MFG_UNLOCK_XESS
                if (usesBuffers) object->buffersInUse=false;
#endif
                --object->activeMethods;
            }
            object->Release();
        }
    };
    bool RetireProvider(uint64_t generation) noexcept {
        {
            std::lock_guard lock(methodMutex);
            if (!generation || generation != providerGeneration || providerRetired || activeMethods) return false;
            // Never wait for a method which may be acquiring the XeSS context
            // lock held by this destroy caller. Reserve against every new call.
            providerRetired = true;
        }
        if (!dx12::RetireSession(renderer)) {
            std::lock_guard lock(methodMutex);
            providerRetired = false;
            return false;
        }
        dx12::DestroySession(renderer); renderer = nullptr;
        interfaces.Clear(); original.Reset(); parent.Reset(); providerChain.Reset();
        return true;
    }
    // XeFG's output chain loses its menu before XeFG's destruction,
    // which releases this chain as its last user; until then it keeps
    // forwarding. New methods wait on the lock while the session retires.
    bool RetireRenderer(uint64_t generation) noexcept {
        std::lock_guard lock(methodMutex);
        if (!outputLayer || !generation || generation != providerGeneration || providerRetired || activeMethods) return false;
        if (!renderer) return true;
        if (!dx12::RetireSession(renderer)) return false;
        dx12::DestroySession(renderer); renderer = nullptr;
        return true;
    }
    SwapchainProxy(ComPtr<IDXGISwapChain>&& base,IDXGIFactory* factory,dx12::Session* session,unsigned v) noexcept
        : original(std::move(base)),interfaces(original.Get(),v),parent(factory),renderer(session),version(v) {
        ++chains; stage::Note(stage::eChainsWrapped);
    }
    ~SwapchainProxy() {
#if MFG_UNLOCK_XESS
        if (optiScaled) scene_feed::live::ScaledChain(original.Get(),false);   // optigaps.1
#endif
        scene_feed::census::Detach(original.Get());
        scene_feed::census12::Detach(original.Get());
        scene_feed::live::Detach(original.Get());
        dx12::DestroySession(renderer);
        dx11::DestroySession(renderer11);
#if MFG_UNLOCK_XESS
        IDXGISwapChain* const host = xemfgHost ? original.Get() : nullptr;   // identity only after the Reset
        bridge.Stop();
        backBuffers.Destroy();   // its copies finish first; it lets go of the chain's buffers before the chain goes
        if (presentRelease) CloseHandle(presentRelease);
        if (ownWaitable) CloseHandle(ownWaitable);
#endif
        // No proxy/renderer locks are held while the existing chain executes
        // its final Release and any nested Steam/Streamline callbacks.
        interfaces.Clear(); original.Reset(); parent.Reset(); --liveChains;
#if MFG_UNLOCK_XESS
        if (host) xess_d3d12::ChainReleased(host);
        // Last: the window's messages reach the game, whose chain is gone by now.
        if (scene_feed::closing_window::Hide(closingWindow))
            single_module::Log(L"MFG_PROXY_UI the game let go of its chain: its window is hidden while it closes");
        else if (closingWindow&&IsWindowVisible(closingWindow))
            single_module::Log(L"MFG_PROXY_UI the game let go of its chain on a thread that does not own its window: the window stays");
#endif
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return refs.fetch_add(1,std::memory_order_relaxed)+1; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left=refs.fetch_sub(1,std::memory_order_acq_rel)-1;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        Method lease(this);
        if (!lease.valid) {
            // The inert shell still has ordinary COM identity and can release
            // safely after SDK teardown; it never touches the retired provider.
            if (iid == __uuidof(IUnknown) || iid == chainId) {
                *output = static_cast<IDXGISwapChain4*>(this); AddRef(); return S_OK;
            }
            return E_NOINTERFACE;
        }
        const int v=Version(iid,chainIids);
        if (iid==__uuidof(IUnknown)||iid==__uuidof(IDXGIObject)||iid==__uuidof(IDXGIDeviceSubObject)
            ||iid==chainId||(v>=0&&interfaces.Acquire(unsigned(v),iid,chainLast[v]))) {
            *output=static_cast<IDXGISwapChain4*>(this); AddRef(); return S_OK;
        }
        return original->QueryInterface(iid,output);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID iid,void** output) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        return parent ? parent->QueryInterface(iid,output) : original->GetParent(iid,output);
    }
    // The optional V-Sync Off override applies to the application's own
    // top-level Presents only; nested calls and DirectX 11 games keep theirs.
    vsync_control::Submission AdjustSync(const PresentCall& call,UINT sync,UINT flags) noexcept {
        if (!call.outer || outputLayer || renderer11) { vsync_control::Submission same{}; same.interval=same.originalInterval=sync; return same; }
#if MFG_UNLOCK_XESS
        if (ngxOnly) { vsync_control::Submission same{}; same.interval=same.originalInterval=sync; return same; }
        // vsyncdefault.1: SceneFeed's seat adds this chain's frame generation; an unchosen Game is Off here.
        // xemfgseat.1: the XeMFG seat's chain too; either one is the game's own output, so it reports the status.
        const bool added=sceneSeat||sceneHost;
#else
        const bool added=false;
#endif
        return vsync_control::BeforeApplicationPresent(sync,flags,dx12::IsPrincipal(renderer)||added,added);
    }
    // xemfgseat.1 (scene_feed/fullscreen_policy.h): a chain the mod made with tearing keeps it on every resize, and
    // its Presents at interval 0 tear.
    UINT ChainFlags(UINT flags) const noexcept {
#if MFG_UNLOCK_XESS
        return scene_feed::fullscreen_policy::ChainFlags(tearing,flags);
#else
        return flags;
#endif
    }
    UINT PresentFlags(UINT interval,UINT flags) const noexcept {
#if MFG_UNLOCK_XESS
        return scene_feed::fullscreen_policy::PresentFlags(tearing,interval,flags);
#else
        (void)interval;
        return flags;
#endif
    }
    // eldenfps.2: which chain a fullscreen log line is about (the SceneFeed seat exists only in XeSS builds).
    const wchar_t* ChainLabel() const noexcept {
#if MFG_UNLOCK_XESS
        if (sceneSeat) return L"game's";
        if (xemfgHost) return L"XeFG's";   // xemfgseat.1: the XeMFG host's chain for the game
#endif
        return outputLayer||streamlineBase?L"Streamline's":L"menu";
    }
    // latmon.1/.3: the latency monitor (latency_probe.h) times this chain's Presents.
    uint16_t ProbeRole(const PresentCall& call) const noexcept {
        uint16_t role=0;
        if (streamlineBase) role|=latency_probe::kRoleStreamlineBase;
        else if (outputLayer) role|=latency_probe::kRoleXefgOutput;
#if MFG_UNLOCK_XESS
        if (xemfgHost) role|=latency_probe::kRoleXemfgHost;
#endif
        if (providerChain) role|=latency_probe::kRoleProvider;
        if (renderer11) role|=latency_probe::kRoleD3D11;
        if (!call.outer) role|=latency_probe::kRoleNested;
        return role;
    }
    static void NoteReturned(ampere_flip_metering::Present delivery,HRESULT hr) noexcept {
        using ampere_flip_metering::Outcome;
        ampere_flip_metering::gPresentation.Returned(delivery,hr==S_OK?Outcome::Success:
            hr==DXGI_STATUS_OCCLUDED?Outcome::Occluded:FAILED(hr)?Outcome::Failure:Outcome::Other,hr);
    }
    // After this Present's own work, so the probe's reads never delay the code around the call it timed.
    void ProbePresent(const PresentCall& call,int64_t entry,int64_t returned,HRESULT hr,UINT sync,UINT flags,
        ampere_flip_metering::Present delivery) noexcept {
        latency_probe::DisplaySample sample{};
        if (outputLayer) sample=latency_probe::OutputPresent(this,original.Get(),entry,returned,hr,sync,flags,ProbeRole(call));
        else {
            latency_probe::GamePresent(this,entry,returned,hr,sync,flags,ProbeRole(call));
            if (delivery.generation&&hr==S_OK) sample=latency_probe::DisplayStatistics(original.Get());
        }
        ampere_flip_metering::gPresentation.Statistics(delivery,sample.valid,sample.disjoint,sample.presentCount);
    }
#if MFG_UNLOCK_XESS
    // xemfglive.3: the game's frame into the chain's current buffer, before DLSS 5 and the menu; UINT_MAX: nothing.
    UINT CopyGameFrame(bool outer,UINT flags,const DXGI_PRESENT_PARAMETERS* update=nullptr) noexcept {
        if (!outer||(flags&DXGI_PRESENT_TEST)||!backBuffers.Active()) return UINT_MAX;
        auto* chain3=interfaces.As<IDXGISwapChain3>(3);
        if (!chain3) return UINT_MAX;
        const UINT before=chain3->GetCurrentBackBufferIndex();
        if (!backBuffers.Copy(chain3,update)&&update) return UINT_MAX;
        return before;
    }
    void GameFramePresented(UINT before,HRESULT hr) noexcept {
        if (before==UINT_MAX) return;
        if (auto* chain3=interfaces.As<IDXGISwapChain3>(3)) backBuffers.Presented(before,chain3->GetCurrentBackBufferIndex());
    }
#endif
    // SceneFeed Step 0: the game's own Present only, never a chain beneath Streamline. Before the menu draws.
    bool SceneFeedPresent(const PresentCall& call,UINT flags) const noexcept {
        return call.outer&&!streamlineBase&&!outputLayer&&!(flags & DXGI_PRESENT_TEST);
    }
    void SceneFeedBefore(bool partial=false) noexcept {
        scene_feed::census::BeforePresent(original.Get());
        scene_feed::census12::BeforePresent(original.Get());
        if (partial) {
            scene_feed::live::PartialPresent(original.Get());
            return;
        }
        scene_feed::camera_only::BeforePresent();
#if MFG_UNLOCK_XESS
        // V1.8: the live feed serves a DirectX 12 chain a generator presents (the XeMFG host's, or the private
        // Streamline's), and lets go of one that is plain again.
        ScaledImage();   // d3d12dlss.1: the game's own frame, when it renders smaller than the chain presents
        if (creationQueue&&!queueReassigned) scene_feed::live::BeforePresent(original.Get(),creationQueue.Get(),
            ngxOnly?scene_feed::live_policy::Seat::eOptiScaler:xemfgHost?scene_feed::live_policy::Seat::eXemfg:sceneSeat?scene_feed::live_policy::Seat::eDlssg
            :scene_feed::live_policy::Seat::eNone);
#endif
    }
    void SceneFeedAfter(HRESULT hr) noexcept {
        scene_feed::census::AfterPresent(original.Get());
        scene_feed::census12::AfterPresent(original.Get());
        scene_feed::live::AfterPresent(original.Get(),hr);
    }
    HRESULT STDMETHODCALLTYPE Present(UINT sync,UINT flags) override {
        const bool probe=!(flags & DXGI_PRESENT_TEST)&&latency_probe::Recording();
        const int64_t probeEntry=probe?latency_probe::Now():0;
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; PresentCall call(this);
        if (call.outer && !(flags & DXGI_PRESENT_TEST)) stage::Note(stage::ePresents);
#if MFG_UNLOCK_XESS
        if (call.outer && !(flags&DXGI_PRESENT_TEST) && xemfgHost)
            if (const HRESULT lost=xess_d3d12::RemovedPresentResult(); FAILED(lost)) return lost;
        if (call.outer&&!(flags&DXGI_PRESENT_TEST)&&!lease.UseBuffers()) return DXGI_ERROR_WAS_STILL_DRAWING;
        if (call.outer && providerChain && !(flags & DXGI_PRESENT_TEST))
            xess_mod::PreparePresent(providerChain.Get(), providerGeneration);
        const UINT chainBefore=CopyGameFrame(call.outer,flags);
#endif
        const bool sceneFeed=SceneFeedPresent(call,flags);
        if (sceneFeed) SceneFeedBefore();
        uint64_t presentationOwner=0;
        const bool entered=call.outer&&dx12::BeginPresent(renderer,flags,false,presentationOwner);
        const bool entered11=call.outer&&dx11::BeginPresent(renderer11,flags,false);
        const auto vsync=AdjustSync(call,sync,flags);
#if MFG_UNLOCK_XESS
        const bool host=xemfgHost&&call.outer&&!(flags & DXGI_PRESENT_TEST);
        const auto ticket=host?xess_d3d12::BeforePresent(original.Get()):xess_d3d12::PresentTicket{};
#endif
        const auto delivery=ampere_flip_metering::gPresentation.Forward(presentationOwner);
        const HRESULT hr=original->Present(vsync.interval,PresentFlags(vsync.interval,flags));
        NoteReturned(delivery,hr);
        if (sceneFeed) SceneFeedAfter(hr);
        const int64_t probeReturn=probe?latency_probe::Now():0;
#if MFG_UNLOCK_XESS
        if (host) xess_d3d12::AfterPresent(original.Get(),hr,ticket);
        GameFramePresented(chainBefore,hr);
        if (call.outer&&!(flags & DXGI_PRESENT_TEST)) { if (presentRelease) ReleaseSemaphore(presentRelease,1,nullptr); AskMove(); }
#endif
        vsync_control::AfterApplicationPresent(vsync,hr);
        if (entered) dx12::EndPresent(renderer,hr,flags);
        if (entered11) dx11::EndPresent(renderer11,hr,flags);
#if MFG_UNLOCK_XESS
        if (call.outer&&!(flags & DXGI_PRESENT_TEST)&&SUCCEEDED(hr)) MoveAtPresent();
#endif
        if (probe) ProbePresent(call,probeEntry,probeReturn,hr,vsync.interval,flags,delivery);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT sync,UINT flags,const DXGI_PRESENT_PARAMETERS* params) override {
        const bool probe=!(flags & DXGI_PRESENT_TEST)&&latency_probe::Recording();
        const int64_t probeEntry=probe?latency_probe::Now():0;
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; PresentCall call(this);
        const bool presenting=call.outer&&!(flags & DXGI_PRESENT_TEST);
        if (presenting) stage::Note(stage::ePresents);
        bool partial=params&&(params->DirtyRectsCount||params->pScrollRect||params->pScrollOffset);
#if MFG_UNLOCK_XESS
        if (presenting && xemfgHost)
            if (const HRESULT lost=xess_d3d12::RemovedPresentResult(); FAILED(lost)) return lost;
        if (presenting&&!lease.UseBuffers()) return DXGI_ERROR_WAS_STILL_DRAWING;
        BackBuffers::Update update;
        if (presenting&&partial&&backBuffers.Active()) {
            const HRESULT mapped=backBuffers.MapUpdate(interfaces.As<IDXGISwapChain3>(3),*params,update);
            if (FAILED(mapped)) return mapped;
            params=&update.params;
        }
#endif
        // Some engines use a single full-screen dirty rectangle for every frame.
        if (presenting&&partial&&params->DirtyRectsCount==1&&params->pDirtyRects&&!params->pScrollRect&&!params->pScrollOffset) {
            const RECT& r=params->pDirtyRects[0];
            DXGI_SWAP_CHAIN_DESC1 desc{};
            if (!r.left&&!r.top&&r.right>0&&r.bottom>0&&SUCCEEDED(interfaces.As<IDXGISwapChain1>(1)->GetDesc1(&desc))
                &&UINT(r.right)==desc.Width&&UINT(r.bottom)==desc.Height) partial=false;
        }
#if MFG_UNLOCK_XESS
        if (presenting&&providerChain) xess_mod::PreparePresent(providerChain.Get(), providerGeneration);
        const UINT chainBefore=CopyGameFrame(call.outer,flags,partial?params:nullptr);
        if (presenting&&partial&&backBuffers.Active()&&chainBefore==UINT_MAX) {
            if (SceneFeedPresent(call,flags)) {
                scene_feed::live::PartialPresent(original.Get());
                scene_feed::live::AfterPresent(original.Get(),DXGI_ERROR_WAS_STILL_DRAWING);
            }
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
#endif
        const bool sceneFeed=SceneFeedPresent(call,flags);
        if (sceneFeed) SceneFeedBefore(partial);
        uint64_t presentationOwner=0;
        const bool entered=call.outer&&dx12::BeginPresent(renderer,flags,partial,presentationOwner);
        const bool entered11=call.outer&&dx11::BeginPresent(renderer11,flags,partial);
        const auto vsync=AdjustSync(call,sync,flags);
#if MFG_UNLOCK_XESS
        const bool host=xemfgHost&&call.outer&&!(flags & DXGI_PRESENT_TEST);
        const auto ticket=host?xess_d3d12::BeforePresent(original.Get(),partial):xess_d3d12::PresentTicket{};
#endif
        const auto delivery=ampere_flip_metering::gPresentation.Forward(presentationOwner);
        const HRESULT hr=interfaces.As<IDXGISwapChain1>(1)->Present1(vsync.interval,PresentFlags(vsync.interval,flags),params);
        NoteReturned(delivery,hr);
        if (sceneFeed) SceneFeedAfter(hr);
        const int64_t probeReturn=probe?latency_probe::Now():0;
#if MFG_UNLOCK_XESS
        if (host) xess_d3d12::AfterPresent(original.Get(),hr,ticket);
        GameFramePresented(chainBefore,hr);
        if (call.outer&&!(flags & DXGI_PRESENT_TEST)) { if (presentRelease) ReleaseSemaphore(presentRelease,1,nullptr); AskMove(); }
#endif
        vsync_control::AfterApplicationPresent(vsync,hr);
        if (entered) dx12::EndPresent(renderer,hr,flags);
        if (entered11) dx11::EndPresent(renderer11,hr,flags);
#if MFG_UNLOCK_XESS
        if (call.outer&&!(flags & DXGI_PRESENT_TEST)&&SUCCEEDED(hr)) MoveAtPresent();
#endif
        if (probe) ProbePresent(call,probeEntry,probeReturn,hr,vsync.interval,flags,delivery);
        return hr;
    }
    // dx11menu.1: the DirectX 11 session's BeginResize only refuses while one of its Presents is in flight.
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count,UINT w,UINT h,DXGI_FORMAT format,UINT flags) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        flags=ChainFlags(flags);   // xemfgseat.1: a chain made with tearing keeps it
#if MFG_UNLOCK_XESS
        if (!lease.UseBuffers()) return DXGI_ERROR_WAS_STILL_DRAWING;
        HRESULT scaled=S_OK;
        if (ResizeScene(count,w,h,format,flags,nullptr,nullptr,scaled)) return scaled;   // d3d12dlss.1
        if (backBuffers.Active()) return ResizeProxied(count,w,h,format,flags,nullptr,nullptr);
        HRESULT moved=S_OK;
        if (MoveOnResize(count,w,h,format,flags,nullptr,nullptr,moved)) return moved;
#endif
        if (!dx12::BeginResize(renderer)) return DXGI_ERROR_WAS_STILL_DRAWING;
        if (!dx11::BeginResize(renderer11)) {
            dx12::EndResize(renderer,DXGI_ERROR_WAS_STILL_DRAWING);
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        if (!scene_feed::live::Resizing(original.Get())) {
            dx12::EndResize(renderer,DXGI_ERROR_WAS_STILL_DRAWING);
            dx11::EndResize(renderer11,DXGI_ERROR_WAS_STILL_DRAWING);
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        const HRESULT hr=original->ResizeBuffers(count,w,h,format,flags);
        scene_feed::live::Resized(original.Get(),hr);
#if MFG_UNLOCK_XESS
        if (xemfgHost && SUCCEEDED(hr)) xess_d3d12::ChainResized(original.Get()); // pacerfix.1
#endif
        dx12::EndResize(renderer,hr); dx11::EndResize(renderer11,hr); return hr;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count,UINT w,UINT h,DXGI_FORMAT format,UINT flags,
        const UINT* masks,IUnknown* const* queues) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        flags=ChainFlags(flags);   // xemfgseat.1: a chain made with tearing keeps it
#if MFG_UNLOCK_XESS
        if (!lease.UseBuffers()) return DXGI_ERROR_WAS_STILL_DRAWING;
        const bool changing=creationQueue&&!queueReassigned&&!SingleQueue(count,masks,queues);
        if (!changing) {
            HRESULT scaled=S_OK;
            if (ResizeScene(count,w,h,format,flags,masks,queues,scaled)) return scaled;
            if (backBuffers.Active()) return ResizeProxied(count,w,h,format,flags,masks,queues);
            HRESULT moved=S_OK;
            if (MoveOnResize(count,w,h,format,flags,masks,queues,moved)) return moved;
        } else if (backBuffers.Active()) {
            // Pass the game's size and format to DXGI, including the FP16 behind an HDR10 chain.
            // On failure the original queue and the game's virtual buffers remain valid.
            if (!backBuffers.Released()) return DXGI_ERROR_INVALID_CALL;
            if (!backBuffers.Drain()) return DXGI_ERROR_WAS_STILL_DRAWING;
            if (Scaled()) {
                const auto game=backBuffers.Desc();
                if (!w) w=game.Width;
                if (!h) h=game.Height;
                if (format==DXGI_FORMAT_UNKNOWN) format=game.Format;
            }
            backBuffers.ForgetChain();
        }
#endif
        if (!dx12::BeginResize(renderer)) return DXGI_ERROR_WAS_STILL_DRAWING;
        if (!dx11::BeginResize(renderer11)) {
            dx12::EndResize(renderer,DXGI_ERROR_WAS_STILL_DRAWING);
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        if (!scene_feed::live::Resizing(original.Get())) {
            dx12::EndResize(renderer,DXGI_ERROR_WAS_STILL_DRAWING);
            dx11::EndResize(renderer11,DXGI_ERROR_WAS_STILL_DRAWING);
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        const HRESULT hr=interfaces.As<IDXGISwapChain3>(3)->ResizeBuffers1(count,w,h,format,flags,masks,queues);
        scene_feed::live::Resized(original.Get(),hr);
        if (SUCCEEDED(hr)) dx12::VerifyResizeQueues(renderer,count,queues);
#if MFG_UNLOCK_XESS
        if (SUCCEEDED(hr)&&changing) RetirePresentationQueue();
        if (xemfgHost && SUCCEEDED(hr)) xess_d3d12::ChainResized(original.Get(),!queueReassigned); // pacerfix.1
#endif
        dx12::EndResize(renderer,hr); dx11::EndResize(renderer11,hr); return hr;
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE color) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
#if MFG_UNLOCK_XESS
        // optigaps.1: the game's scRGB is its FP16 buffers'; the chain stays HDR10.
        if (Encoding()) {
            gameColorSpace=color;
            Hdr10ColorSpace();
            return S_OK;
        }
#endif
        const HRESULT hr=interfaces.As<IDXGISwapChain3>(3)->SetColorSpace1(color);
        if (SUCCEEDED(hr)) { dx12::ObserveColorSpace(renderer,color); dx11::ObserveColorSpace(renderer11,color); }
        if (SUCCEEDED(hr)) scene_feed::live::ColorSpace(original.Get(),color);   // layerview.1: the view's colours in the chain's encoding
#if MFG_UNLOCK_XESS
        if (SUCCEEDED(hr)) { colorSpaceSet=true; colorSpace=color; }   // a moved chain gets it again
#endif
        return hr;
    }

#if MFG_UNLOCK_XESS
    // ---- xemfglive.1: live moves (xess/d3d12_host.h Move)
    // A game-created D3D12 chain notes its queue, window and switch generation (it asks to move only when that changes).
    void PrepareMoves(IUnknown* queue) noexcept {
        creationQueue=queue;
        HWND hwnd=nullptr;
        auto* chain1=interfaces.As<IDXGISwapChain1>(1);
        if (chain1&&SUCCEEDED(chain1->GetHwnd(&hwnd))) window=hwnd;
        askedGeneration=xess_d3d12::SwitchGeneration();
        PrepareBackBuffers(queue);
        // xemfglive.2: a waitable chain that could move gets the proxy's own latency semaphore before the game asks.
        DXGI_SWAP_CHAIN_DESC1 desc{};
        if (!window||!chain1||FAILED(chain1->GetDesc1(&desc))||!(desc.Flags&DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
            ||!xess_d3d12::Ready()) return;
        auto* chain2=interfaces.As<IDXGISwapChain2>(2);
        HANDLE source=chain2?chain2->GetFrameLatencyWaitableObject():nullptr;
        HANDLE own=source?CreateSemaphoreW(nullptr,0,kWaitableMaximum,nullptr):nullptr;
        HANDLE to=DuplicateOwn(own);
        if (to&&bridge.Start(source,to)) { ownWaitable=own; source=to=own=nullptr; }
        for (HANDLE handle:{source,to,own}) if (handle) CloseHandle(handle);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            single_module::Log(ownWaitable ? L"MFG_PROXY_UI latency waitable: the game's is the proxy's own, bridged from the chain's (XeMFG live moves)"
                : L"MFG_PROXY_UI latency waitable: the proxy's own could not be set up; the game gets the chain's (it cannot move once taken)");
    }
    // xemfglive.3: the proxy's own back buffers before the game asks for any, so a switch moves at a Present.
    void PrepareBackBuffers(IUnknown* queue) noexcept {
        auto* chain1=interfaces.As<IDXGISwapChain1>(1);
        if (!window||!chain1||!queue||!(xemfgHost||MovableNative())||!xess_d3d12::Ready()) return;
        static std::atomic<uint32_t> told{0};
        const BackBufferChoice choice=ChooseBackBuffers();
        // genswap.1: behind the game's Streamline no swap chain moves, so a game known to ignore window size changes
        // needs no copy per frame either. [XeMFG] ProxyBackBuffers=1 still asks for the buffers.
        if (choice==BackBufferChoice::eKnownGame&&xess_d3d12::BehindStreamline()) {
            if (told.fetch_add(1)==0)
                single_module::Log(L"MFG_PROXY_UI XeMFG live switching: XeMFG runs behind the game's Streamline, where no swap chain moves; the game keeps the swap chain's own buffers");
            return;
        }
        wchar_t line[400]{};
        if (!BackBuffersChosen(choice)) {
            if (told.fetch_add(1)==0) {
                swprintf_s(line,L"MFG_PROXY_UI XeMFG live switching: the game keeps the swap chain's own buffers (%ls); a switch waits for the game's resize",
                    ChoiceText(choice));
                single_module::Log(line);
            }
            return;
        }
        std::string why;
        const bool made=backBuffers.Create(chain1,queue,why);
        if (told.fetch_add(1)>=4) return;
        const DXGI_SWAP_CHAIN_DESC1 desc=backBuffers.Desc();
        if (made)
            swprintf_s(line,L"MFG_PROXY_UI XeMFG live switching: the game renders into the proxy's own %u back buffers (%ux%u, format %d%ls; %ls), copied to the swap chain at each Present",
                desc.BufferCount,desc.Width,desc.Height,int(desc.Format),xemfgHost?L", XeFG's chain":L"",ChoiceText(choice));
        else
            swprintf_s(line,L"MFG_PROXY_UI XeMFG live switching: the game keeps the swap chain's own buffers (%hs); a switch waits for the game's resize",
                why.c_str());
        single_module::Log(line);
    }
    bool MovableNative() const noexcept {
        return renderer && !renderer11 && !outputLayer && !streamlineBase && !providerChain;
    }
    // What can be checked before anything is released.
    bool MovePreflight(xess_d3d12::Move move,std::string& refused) noexcept {
        BOOL fullscreen=FALSE;
        if (SUCCEEDED(interfaces.As<IDXGISwapChain>(0)->GetFullscreenState(&fullscreen,nullptr))&&fullscreen) {
            refused="fullscreen_exclusive"; return false;
        }
        DXGI_SWAP_CHAIN_DESC1 desc{};
        if (FAILED(interfaces.As<IDXGISwapChain1>(1)->GetDesc1(&desc))) { refused="chain_desc"; return false; }
        return move!=xess_d3d12::Move::eToXefg||xess_d3d12::LivePreflight(window,desc,refused);
    }
    // xemfgseat.1: SceneFeed's DLSS-G seat chain never moves. When the switch changes, XeFG's provider prepares behind
    // the seat's Streamline (patcher.cpp then swaps the generator), or the menu says why it cannot run there.
    void AskSceneRoute() noexcept {
        if (!creationQueue) return;
        const uint32_t generation=xess_d3d12::SwitchGeneration();
        if (generation==askedGeneration) return;
        askedGeneration=generation;
        xess_d3d12::SceneSeatSwitched(creationQueue.Get());
    }
    // After the game's Present: once per switch generation, the game's main chain asks for the resize it moves in.
    void AskMove() noexcept {
        if (queueReassigned||ngxOnly) return;
        if (sceneSeat) { AskSceneRoute(); return; }
        if (!creationQueue||!window) return;
        const uint32_t generation=xess_d3d12::SwitchGeneration();
        if (generation==askedGeneration) { AskAgain(generation); return; }
        askedGeneration=generation;
        presentMove=false;   // a move still waiting belongs to the switch's previous position
        resizeAsks=0; reaskAt=0;
        // genswap.1: behind the game's Streamline no chain moves; XeFG's provider prepares now (a refusal there ends
        // the route, and the move below takes the chain over as before).
        if (!xemfgHost) xess_d3d12::PrepareRoute(creationQueue.Get());
        const auto move=xess_d3d12::WantedMove(xemfgHost);
        if (move==xess_d3d12::Move::eNone) return;
        if (!xemfgHost&&(!MovableNative()||!dx12::IsPrincipal(renderer))) return;
        std::string refused;
        if (!MovePreflight(move,refused)) { xess_d3d12::MoveResult(move,refused.c_str()); return; }
        // takeover.1: XeFG's context (and the player's pair) is made on a worker from now, while the game presents.
        if (move==xess_d3d12::Move::eToXefg) xess_d3d12::BeginLivePrepare(creationQueue.Get());
        // xemfglive.6: the game's DLSS-G on this native chain is released exactly before the chain goes to XeFG.
        if (move==xess_d3d12::Move::eToXefg&&!xemfgHost&&xess_d3d12::DlssgEverApplied())
            xess_d3d12::WantDlssgRelease(true);
        presentMoveStart=GetTickCount64();
        // xemfglive.3: the game holds none of the chain's buffers, so the chain moves at a coming Present.
        if (backBuffers.Active()) {
            presentMove=true;
            collectPresents=0;
            firstRefusal=retryAt=0; moveTries=sharedTries=0;
            xess_d3d12::HoldForMove(generation,true);
            return;
        }
        resizeAsks=1;
        xess_d3d12::RequestResize(window,generation);
    }
    // takeover.1: a move in the game's resize was refused for a moment (MoveOnResize): the window is nudged once more.
    void AskAgain(uint32_t generation) noexcept {
        if (!reaskAt||GetTickCount64()<reaskAt) return;
        if (xess_d3d12::WantedMove(xemfgHost)==xess_d3d12::Move::eNone||backBuffers.Active()) { reaskAt=0; return; }
        if (!xess_d3d12::RequestResizeAgain(window,generation)) return;   // the last nudge still runs: the next Present asks
        reaskAt=0;
        ++resizeAsks;
    }
    // takeover.1: a move at a Present was refused. One that passes by itself is tried again at the game's next
    // Presents (xess/live_move_policy.h); any other is the move's result.
    void RefusedAtPresent(xess_d3d12::Move move,const char* reason) noexcept {
        const uint64_t now=GetTickCount64();
        if (!moveTries) firstRefusal=now;
        ++moveTries;
        if (!strcmp(reason,"chain_shared")) ++sharedTries;
        const auto retry=xess_live_move::AtPresent(reason,now-firstRefusal,sharedTries);
        if (!retry.again) { presentMove=false; xess_d3d12::MoveResult(move,reason); return; }
        retryAt=retry.waitMs?now+retry.waitMs:0;
        xess_d3d12::MoveRetry(move,reason,moveTries,askedGeneration);
    }
    // takeover.1: the same for a move in the game's resize: the window is nudged again (AskAgain) a few times.
    void RefusedInResize(xess_d3d12::Move move,const char* reason) noexcept {
        const auto retry=xess_live_move::InResize(reason,resizeAsks);
        if (!retry.again) { xess_d3d12::MoveResult(move,reason); return; }
        reaskAt=GetTickCount64()+retry.waitMs;
        xess_d3d12::MoveRetry(move,reason,resizeAsks?resizeAsks:1,xess_d3d12::SwitchGeneration());
    }
    // xemfglive.3: the move AskMove started, after the game's Present. It waits while the game's DLSS-G is On and gives
    // up after kDlssgOffWaitMs. xemfglive.6/.9: to XeFG it also waits for DLSS-G's exact feature release (on timeout
    // the move goes ahead and DLSS-G stays held until a restart), then kStreamlineCollectPresents more native frames.
    void MoveAtPresent() noexcept {
        if (queueReassigned) return;
        using xess_d3d12::Move;
        if (vramLogAt&&GetTickCount64()>=vramLogAt) {
            vramLogAt=0;
            xess_d3d12::LogVideoMemory(creationQueue.Get(),"after_move_3s");
        }
        if (!presentMove) return;
        const Move move=xess_d3d12::WantedMove(xemfgHost);
        if (move==Move::eNone||askedGeneration!=xess_d3d12::SwitchGeneration()||!backBuffers.Active()) { presentMove=false; return; }
        // xemfglive.8: either way the game's DLSS-G is Off at the provider first, so it never stays On through a move.
        const uint64_t now=GetTickCount64();
        const bool expired=now-presentMoveStart>kDlssgOffWaitMs;
        if (xess_d3d12::DlssgOn()) {
            if (expired) {
                presentMove=false;
                xess_d3d12::MoveResult(move,"dlssg_still_on");
                return;
            }
            xess_d3d12::HoldForMove(askedGeneration,false);
            return;
        }
        if (move==Move::eToXefg&&!xemfgHost&&xess_d3d12::DlssgEverApplied()&&!xess_d3d12::DlssgReleased()&&!expired) {
            xess_d3d12::HoldForMove(askedGeneration,false);
            return;
        }
        if (move==Move::eToXefg&&!xemfgHost&&xess_d3d12::DlssgEverApplied()&&collectPresents<kStreamlineCollectPresents
            &&!expired) {
            if (collectPresents++==0) xess_d3d12::LogVideoMemory(creationQueue.Get(),"dlssg_released");
            xess_d3d12::HoldForMove(askedGeneration,false);
            return;
        }
        // takeover.1: XeFG's context is still being made on its worker: the game presents until it is.
        if (move==Move::eToXefg&&xess_d3d12::LivePrepareRunning()&&now-presentMoveStart<=xess_live_move::kPrepareHoldMs) {
            xess_d3d12::HoldForMove(askedGeneration,false);
            return;
        }
        // takeover.1: a move refused for a moment waits for its next try (RefusedAtPresent).
        if (retryAt&&now<retryAt) { xess_d3d12::HoldForMove(askedGeneration,false); return; }
        std::string refused;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
        MovePreflight(move,refused);
        if (refused.empty()&&FAILED(interfaces.As<IDXGISwapChain1>(1)->GetDesc1(&desc))) refused="chain_desc";
        const bool hasFullscreen=refused.empty()&&SUCCEEDED(interfaces.As<IDXGISwapChain1>(1)->GetFullscreenDesc(&fullscreen));
        if (refused.empty()&&(desc.Flags&DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)&&!ownWaitable&&forwardedWaitable)
            refused="waitable_forwarded";
        if (refused.empty()) {
            std::lock_guard lock(methodMutex);
            if (activeMethods!=1||providerRetired) refused="concurrent_call"; else moving=true;
        }
        if (!refused.empty()) { RefusedAtPresent(move,refused.c_str()); return; }
        MovingScope guard{this};
        xess_d3d12::MoveTimes times;
        times.waited=static_cast<uint32_t>(now-presentMoveStart);
        MoveClock clock;
        if (!backBuffers.Drain()) { RefusedAtPresent(move,"gpu_drain"); return; }
        times.drained=clock.Lap();
        backBuffers.ForgetChain();
        HRESULT result=S_OK;
        if (const char* again=ReplaceChain(move,desc,hasFullscreen?&fullscreen:nullptr,L"at a Present","present",times,clock,result)) {
            RefusedAtPresent(move,again);
            return;
        }
        presentMove=false;
    }
    // xemfglive.3: the game resizes the proxy's back buffers: they are let go, the chain resizes (or moves) beneath them,
    // and they are made again. On failure, or other queues than the chain's, the game gets the chain's own from then on.
    HRESULT ResizeProxied(UINT count,UINT width,UINT height,DXGI_FORMAT format,UINT flags,const UINT* masks,
        IUnknown* const* queues) noexcept {
        if (!backBuffers.Released()) return DXGI_ERROR_INVALID_CALL;
        if (!backBuffers.Drain()) return DXGI_ERROR_WAS_STILL_DRAWING;
        backBuffers.ForgetChain();
        HRESULT result=S_OK;
        if (!MoveOnResize(count,width,height,format,flags,masks,queues,result)) {
            if (!dx12::BeginResize(renderer)) return DXGI_ERROR_WAS_STILL_DRAWING;
            if (!scene_feed::live::Resizing(original.Get())) {
                dx12::EndResize(renderer,DXGI_ERROR_WAS_STILL_DRAWING);
                return DXGI_ERROR_WAS_STILL_DRAWING;
            }
            result=(masks||queues)?interfaces.As<IDXGISwapChain3>(3)->ResizeBuffers1(count,width,height,format,flags,masks,queues)
                :original->ResizeBuffers(count,width,height,format,flags);
            scene_feed::live::Resized(original.Get(),result);
            if (SUCCEEDED(result)&&queues) dx12::VerifyResizeQueues(renderer,count,queues);
            // pacerfix.1: XeFG's chain was resized in place.
            if (xemfgHost && SUCCEEDED(result)) xess_d3d12::ChainResized(original.Get());
            dx12::EndResize(renderer,result);
        }
        if (FAILED(result)) return result;   // the game's buffers stay as they were, as a chain's do
        std::string why;
        auto* chain1=interfaces.As<IDXGISwapChain1>(1);
        if (!SingleQueue(count,masks,queues)) why="resize_queues";
        else if (!chain1) why="chain1";
        else if (backBuffers.Recreate(chain1,why)) return result;
        backBuffers.Destroy();
        wchar_t line[200]{};
        swprintf_s(line,L"MFG_PROXY_UI XeMFG live switching: back buffers off after the game's resize (%hs); the game gets the swap chain's own",
            why.c_str());
        single_module::Log(line);
        return result;
    }
    struct MovingScope {
        SwapchainProxy* proxy;
        ~MovingScope() { std::lock_guard lock(proxy->methodMutex); proxy->moving=false; }
    };
    // A successful queue reassignment is permanent for this chain. The game continues to
    // present on DXGI's new queues. Our private queues and generator bindings require recreation.
    void RetirePresentationQueue() noexcept {
        queueReassigned=true;
        if (presentMove||resizeAsks) {
            const auto move=xess_d3d12::WantedMove(xemfgHost);
            if (move!=xess_d3d12::Move::eNone&&askedGeneration==xess_d3d12::SwitchGeneration())
                xess_d3d12::MoveResult(move,"resize_queues");
        }
        presentMove=false;
        resizeAsks=0;
        if (optiScaled) scene_feed::live::ScaledChain(original.Get(),false);
        scene_feed::live::Detach(original.Get());
        if (backBuffers.Active()) backBuffers.Destroy();
        if (hdr10) {
            InternalScope internal;
            interfaces.As<IDXGISwapChain3>(3)->SetColorSpace1(gameColorSpace);
        }
        hdr10=optiScaled=scaleOutput=false;
        single_module::Log(L"MFG_PROXY_UI ResizeBuffers1 changed presentation queues, proxy copies and SceneFeed on the original queue stopped until chain recreation");
    }
    // ResizeBuffers1's queues, when given, are all the creation queue on one node.
    bool SingleQueue(UINT count,const UINT* masks,IUnknown* const* queues) noexcept {
        if (!masks&&!queues) return true;
        if (!count) {
            DXGI_SWAP_CHAIN_DESC1 desc{};
            auto* chain1=interfaces.As<IDXGISwapChain1>(1);
            if (!chain1||FAILED(chain1->GetDesc1(&desc))) return false;
            count=desc.BufferCount;
        }
        return scene_feed::live_policy::KeepsPresentationQueue(count,DXGI_MAX_SWAP_CHAIN_BUFFERS,masks,queues!=nullptr,
            [&](UINT i) {
                if (SameObject(queues[i],creationQueue.Get())) return true;
                // A wrapped and unwrapped interface can refer to the same native queue.
                ComPtr<ID3D12CommandQueue> supplied,expected;
                return queues[i]&&native::Unwrap(queues[i],supplied)&&native::Unwrap(creationQueue.Get(),expected)
                    &&SameObject(supplied.Get(),expected.Get());
            });
    }
    // A native chain from the factory this one came from (a window just released by its old chain may take a moment).
    // takeover.1: `forMs` more of trying, every 50 ms, when nothing else is left for the game's window.
    bool CreateNativeChain(const DXGI_SWAP_CHAIN_DESC1& desc,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,
        ComPtr<IDXGISwapChain1>& created,std::string& reason,uint64_t forMs=0) noexcept {
        ComPtr<IUnknown> own;
        if (!parent||parent->QueryInterface(factoryId,reinterpret_cast<void**>(own.GetAddressOf()))!=S_OK||!own) {
            reason="native_factory"; return false;
        }
        auto* factory=static_cast<FactoryProxy*>(own.Get());
        HRESULT hr=E_FAIL;
        for (int attempt=0;attempt<4;++attempt) {
            if (attempt) Sleep(16);
            hr=factory->CreateNative(creationQueue.Get(),window,desc,fullscreen,created.ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr)&&created) return true;
        }
        for (const uint64_t until=GetTickCount64()+forMs;forMs&&GetTickCount64()<until;) {
            Sleep(50);
            hr=factory->CreateNative(creationQueue.Get(),window,desc,fullscreen,created.ReleaseAndGetAddressOf());
            if (SUCCEEDED(hr)&&created) return true;
        }
        char text[48]{};
        sprintf_s(text,"native_create_0x%08lX",static_cast<unsigned long>(hr));
        reason=text;
        return false;
    }
    // The new chain becomes this proxy's; a native one gets a menu session of its own.
    bool Adopt(IDXGISwapChain1* created,bool host) noexcept {
        ComPtr<IDXGISwapChain3> chain3;
        if (!created||!native::PinInterface(created,2)||FAILED(created->QueryInterface(IID_PPV_ARGS(&chain3)))||!chain3
            ||!native::PinInterface(chain3.Get(),chainLast[3])) return false;
        original=chain3;
        interfaces.Rebase(original.Get());
        xemfgHost=host;
        if (!host&&install::PrepareInput()) renderer=dx12::CreateSession(original.Get(),creationQueue.Get());
        return true;
    }
    // takeover.1: what the chain itself can still tell before it goes. The source size counts when it is not the whole
    // buffer, the rotation when it is one, the matrix when it is not the identity (only composition chains have one).
    CarriedState ReadCarriedState(const DXGI_SWAP_CHAIN_DESC1& desc) noexcept {
        CarriedState state;
        if (auto* chain1=interfaces.As<IDXGISwapChain1>(1)) {
            state.rotation=SUCCEEDED(chain1->GetRotation(&state.mode))&&state.mode!=DXGI_MODE_ROTATION_UNSPECIFIED
                &&state.mode!=DXGI_MODE_ROTATION_IDENTITY;
            state.background=SUCCEEDED(chain1->GetBackgroundColor(&state.color));
        }
        if (auto* chain2=interfaces.As<IDXGISwapChain2>(2)) {
            state.sourceSize=SUCCEEDED(chain2->GetSourceSize(&state.width,&state.height))&&state.width&&state.height
                &&(state.width!=desc.Width||state.height!=desc.Height)&&state.width<=desc.Width&&state.height<=desc.Height;
            const DXGI_MATRIX_3X2_F& m=state.transform;
            state.matrix=SUCCEEDED(chain2->GetMatrixTransform(&state.transform))
                &&!(m._11==1.0f&&m._12==0.0f&&m._21==0.0f&&m._22==1.0f&&m._31==0.0f&&m._32==0.0f);
        }
        return state;
    }
    void ReplayState(const CarriedState& carried) noexcept {
        if (maxLatency) if (auto* chain2=interfaces.As<IDXGISwapChain2>(2)) chain2->SetMaximumFrameLatency(maxLatency);
        if (colorSpaceSet) if (auto* chain3=interfaces.As<IDXGISwapChain3>(3))
            if (SUCCEEDED(chain3->SetColorSpace1(colorSpace))) dx12::ObserveColorSpace(renderer,colorSpace);
        if (hdrSet&&interfaces.Acquire(4,chainIids[4],chainLast[4]))
            if (auto* chain4=interfaces.As<IDXGISwapChain4>(4))
                chain4->SetHDRMetaData(hdrType,static_cast<UINT>(hdrData.size()),hdrData.empty()?nullptr:hdrData.data());
        // takeover.1: the rest, as the old chain had it. The background colour is set quietly (every chain has one).
        HRESULT source=S_FALSE,rotated=S_FALSE,transformed=S_FALSE;
        auto* chain1=interfaces.As<IDXGISwapChain1>(1);
        auto* chain2=interfaces.As<IDXGISwapChain2>(2);
        if (carried.background&&chain1) chain1->SetBackgroundColor(&carried.color);
        if (carried.rotation&&chain1) rotated=chain1->SetRotation(carried.mode);
        if (carried.sourceSize&&chain2) source=chain2->SetSourceSize(carried.width,carried.height);
        if (carried.matrix&&chain2) transformed=chain2->SetMatrixTransform(&carried.transform);
        if (!carried.sourceSize&&!carried.rotation&&!carried.matrix) return;
        wchar_t line[360]{};
        swprintf_s(line,L"MFG_PROXY_UI XeMFG live move: carried to the new chain: source size %ux%u (0x%08lX), rotation %d (0x%08lX), matrix transform %d (0x%08lX); 0x00000001 = not set on the old chain",
            carried.sourceSize?carried.width:0,carried.sourceSize?carried.height:0,static_cast<unsigned long>(source),
            carried.rotation?int(carried.mode):0,static_cast<unsigned long>(rotated),carried.matrix?1:0,
            static_cast<unsigned long>(transformed));
        single_module::Log(line);
    }
    // Inside the game's ResizeBuffers: the real resize runs first (DXGI refuses it while anyone holds the chain's
    // buffers, so success proves the game let them go), then ReplaceChain. True when handled here (`result`).
    bool MoveOnResize(UINT count,UINT width,UINT height,DXGI_FORMAT format,UINT flags,const UINT* masks,
        IUnknown* const* queues,HRESULT& result) noexcept {
        using xess_d3d12::Move;
        if (!creationQueue||!window||queueReassigned) return false;
        const Move move=xess_d3d12::WantedMove(xemfgHost);
        if (move==Move::eNone||(!xemfgHost&&!MovableNative())) return false;
        xess_d3d12::MoveAttempt();
        std::string refused;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen{};
        if (!SingleQueue(count,masks,queues)) refused="resize_queues";
        else MovePreflight(move,refused);
        if (refused.empty()&&FAILED(interfaces.As<IDXGISwapChain1>(1)->GetDesc1(&desc))) refused="chain_desc";
        const bool hasFullscreen=refused.empty()&&SUCCEEDED(interfaces.As<IDXGISwapChain1>(1)->GetFullscreenDesc(&fullscreen));
        // The game waits on the chain's own semaphore, which nothing signals once the chain is gone.
        if (refused.empty()&&(desc.Flags&DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)&&!ownWaitable&&forwardedWaitable)
            refused="waitable_forwarded";
        if (refused.empty()) {
            std::lock_guard lock(methodMutex);
            if (activeMethods!=1||providerRetired) refused="concurrent_call"; else moving=true;
        }
        // takeover.1: a refusal that passes by itself has the window nudged again (RefusedInResize).
        const auto fail=[&](const char* why) { RefusedInResize(move,why); };
        if (!refused.empty()) { fail(refused.c_str()); return false; }   // the game's resize runs as always
        MovingScope guard{this};
        xess_d3d12::MoveTimes times;
        const uint64_t asked=GetTickCount64()-presentMoveStart;
        if (resizeAsks&&asked<10000) times.waited=static_cast<uint32_t>(asked);   // else the game's own resize, later
        MoveClock clock;
        if (!dx12::BeginResize(renderer)) { fail("menu_drawing"); result=DXGI_ERROR_WAS_STILL_DRAWING; return true; }
        result=(masks||queues)?interfaces.As<IDXGISwapChain3>(3)->ResizeBuffers1(count,width,height,format,flags,masks,queues)
            :original->ResizeBuffers(count,width,height,format,flags);
        if (SUCCEEDED(result)&&queues) dx12::VerifyResizeQueues(renderer,count,queues);
        dx12::EndResize(renderer,result);
        if (FAILED(result)) { fail("resize_failed"); return true; }
        // The chain as resized (a zero size or count kept its own).
        if (FAILED(interfaces.As<IDXGISwapChain1>(1)->GetDesc1(&desc))) { fail("chain_desc"); return true; }
        times.drained=clock.Lap();   // here: the game's own resize of the old chain
        if (const char* again=ReplaceChain(move,desc,hasFullscreen?&fullscreen:nullptr,L"in the game's resize","resize",times,clock,result))
            fail(again);
        return true;
    }
    // The move itself (`moving` set, no one but the menu holding the chain's buffers): a native chain must be ours alone
    // and goes first, then the new one is created on the same window; if that fails, one of the old kind is. `result`
    // becomes S_OK, or DXGI_ERROR_DEVICE_REMOVED when no chain could be created (the proxy is an inert shell then).
    // takeover.1: returns a refusal that left everything as it was and passes by itself (the menu was busy, the chain
    // was held): the caller tries the move again. Null once the move ended, either way (its result is reported here).
    // XeFG's context is made before anything is released, so what can fail there leaves the game its chain. `times`
    // (with `clock`, at the last step the caller measured) is logged as d3d12_live_move_timing.
    const char* ReplaceChain(xess_d3d12::Move move,const DXGI_SWAP_CHAIN_DESC1& desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc,const wchar_t* when,const char* route,
        xess_d3d12::MoveTimes& times,MoveClock& clock,HRESULT& result) noexcept {
        using xess_d3d12::Move;
        const auto fail=[&](const char* why) { xess_d3d12::MoveResult(move,why); };
        if (move==Move::eToXefg) {
            std::string unprepared;
            if (!xess_d3d12::EnsureLivePrepared(creationQueue.Get(),unprepared)) { fail(unprepared.c_str()); return nullptr; }
            times.prepared=clock.Lap();
        }
        xess_d3d12::LogVideoMemory(creationQueue.Get(),"before_move");   // xemfglive.9
        scene_feed::live::Detach(original.Get());   // V1.8: the feed holds nothing of a chain that is about to go
        IDXGISwapChain* const oldHost=xemfgHost?original.Get():nullptr;   // identity only after the Reset
        const CarriedState carried=ReadCarriedState(desc);
        if (!xemfgHost) {
            if (!dx12::RetireSession(renderer)) return "menu_busy";
            dx12::DestroySession(renderer); renderer=nullptr;
            interfaces.Clear();
            original->AddRef();
            if (original->Release()!=1) {   // another holder keeps the chain (and the window): it stays, with its menu
                interfaces.Rebase(original.Get());
                if (install::PrepareInput()) renderer=dx12::CreateSession(original.Get(),creationQueue.Get());
                return "chain_shared";
            }
        } else {
            interfaces.Clear();
        }
        bridge.Stop();
        if (presentRelease) { CloseHandle(presentRelease); presentRelease=nullptr; }
        original.Reset();   // the window is free: the native chain is gone, or XeFG's goes with its context
        if (oldHost) xess_d3d12::ChainReleased(oldHost,"live_move");
        else xess_d3d12::NativeChainReleased();   // xemfglive.5: the game's DLSS-G may be held until a restart
        times.released=clock.Lap();
        ComPtr<IDXGISwapChain1> created;
        std::string reason;
        bool host=false,retried=false;
        if (move==Move::eToXefg) {
            host=xess_d3d12::CreateSwapChainLive(creationQueue.Get(),window,desc,fullscreenDesc,false,created.GetAddressOf(),reason);
            if (!host) { retried=true; std::string nativeReason; CreateNativeChain(desc,fullscreenDesc,created,nativeReason); }
        } else if (!CreateNativeChain(desc,fullscreenDesc,created,reason)) {
            retried=true;
            std::string xefg;
            host=xess_d3d12::CreateSwapChainLive(creationQueue.Get(),window,desc,fullscreenDesc,true,created.GetAddressOf(),xefg);
        }
        if (!created) {
            // takeover.1: neither kind could be created on the freed window. Before the game is told its device is
            // gone, a native chain is tried for a second more (a window can take that long to be let go).
            std::string last;
            if (CreateNativeChain(desc,fullscreenDesc,created,last,xess_live_move::kLastChainMs)) {
                host=false;
                retried=move!=Move::eToNative;   // back to native after all: the move it was asked for
                if (!retried) reason.clear();
                single_module::Log(L"MFG_PROXY_UI XeMFG live move: a native chain could be created after a wait");
            }
        }
        times.created=clock.Lap();
        if (!created||!Adopt(created.Get(),host)) {
            if (created&&host) { IDXGISwapChain1* const raw=created.Detach(); xess_d3d12::Abandon(raw); }
            created.Reset();
            {
                std::lock_guard lock(methodMutex);
                providerRetired=true;   // an inert shell from here: the game's calls fail instead of reaching no chain
            }
            reason="recreate_failed"+(reason.empty()?std::string():":"+reason);
            fail(reason.c_str());
            xess_d3d12::MoveTiming(move,route,times,false);
            single_module::Log(L"MFG_PROXY_UI XeMFG live move: no chain could be created for the game's window");
            result=DXGI_ERROR_DEVICE_REMOVED;
            return nullptr;
        }
        ReplayState(carried);
        if (ownWaitable) {
            // The game keeps waiting on the proxy's semaphore; the bridge now follows the new chain's.
            HANDLE source=(desc.Flags&DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
                ?interfaces.As<IDXGISwapChain2>(2)->GetFrameLatencyWaitableObject():nullptr;
            HANDLE to=DuplicateOwn(ownWaitable);
            if (!bridge.Start(source,to)) { if (source) CloseHandle(source); presentRelease=to; }
        }
        times.adopted=clock.Lap();
        result=S_OK;
        xess_d3d12::MoveResult(move,retried?(reason.empty()?"recreated":reason.c_str()):nullptr,retried);
        xess_d3d12::MoveTiming(move,route,times,!retried);
        xess_d3d12::LogVideoMemory(creationQueue.Get(),"after_move");   // xemfglive.9
        vramLogAt=GetTickCount64()+kMoveVramLogDelayMs;
        wchar_t line[200]{};
        swprintf_s(line,L"MFG_PROXY_UI XeMFG live move %ls: the game's chain is now %ls%ls",when,host?L"XeFG's":L"native",
            retried?L" (the wanted kind failed)":L"");
        single_module::Log(line);
        return nullptr;
    }

    // ---- xemfgseat.1: emulated exclusive fullscreen (scene_feed/fullscreen_policy.h)
    HWND GameWindow() noexcept {
        if (window) return window;
        HWND hwnd=nullptr;
        if (auto* chain1=interfaces.As<IDXGISwapChain1>(1)) chain1->GetHwnd(&hwnd);
        return hwnd;
    }
    // The display the game asked for (its output, else the chain's, else the window's) as a desktop rectangle.
    bool DisplayRect(HWND hwnd,IDXGIOutput* target,ComPtr<IDXGIOutput>& output,RECT& rect) noexcept {
        output=target;
        if (!output) interfaces.As<IDXGISwapChain>(0)->GetContainingOutput(output.ReleaseAndGetAddressOf());
        DXGI_OUTPUT_DESC desc{};
        if (output&&SUCCEEDED(output->GetDesc(&desc))) { rect=desc.DesktopCoordinates; return true; }
        MONITORINFO info{}; info.cbSize=sizeof(info);
        const HMONITOR monitor=MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST);
        if (!monitor||!GetMonitorInfoW(monitor,&info)) return false;
        rect=info.rcMonitor;
        return true;
    }
    // The game's window as a borderless window over `display`. On the calling thread, as DXGI's own fullscreen change
    // is: a window of another thread is changed through its messages.
    scene_feed::fullscreen_policy::Placement PlaceBorderless(HWND hwnd,const RECT& display) noexcept {
        namespace fp=scene_feed::fullscreen_policy;
        const fp::Style current{static_cast<uint32_t>(GetWindowLongPtrW(hwnd,GWL_STYLE)),
            static_cast<uint32_t>(GetWindowLongPtrW(hwnd,GWL_EXSTYLE))};
        RECT now{};
        GetWindowRect(hwnd,&now);
        const fp::Placement placement=fp::Place(current,{now.left,now.top,now.right,now.bottom},
            {display.left,display.top,display.right,display.bottom});
        if (placement.restyle) {
            const fp::Style borderless=fp::Borderless(current);
            SetWindowLongPtrW(hwnd,GWL_STYLE,static_cast<LONG_PTR>(static_cast<LONG>(borderless.style)));
            SetWindowLongPtrW(hwnd,GWL_EXSTYLE,static_cast<LONG_PTR>(static_cast<LONG>(borderless.exStyle)));
        }
        if (placement.restyle||placement.move)
            SetWindowPos(hwnd,HWND_TOP,display.left,display.top,display.right-display.left,display.bottom-display.top,
                SWP_NOACTIVATE|SWP_FRAMECHANGED);
        return placement;
    }
    const wchar_t* SeatName() const noexcept { return sceneSeat?L"DLSS-G":L"XeMFG"; }
    bool EmulatedFullscreen(ComPtr<IDXGIOutput>* output=nullptr) noexcept {
        std::lock_guard lock(fullscreenMutex);
        if (output) {
            if (emulatedFullscreen) *output=emulatedOutput;
            else output->Reset();
        }
        return emulatedFullscreen;
    }
    // The game's SetFullscreenState: the window becomes the display's borderless window (or what it was before), the
    // chain stays windowed, and the game is told what it asked for.
    HRESULT EmulateFullscreen(BOOL fullscreen,IDXGIOutput* target) noexcept {
        namespace fp=scene_feed::fullscreen_policy;
        const HWND hwnd=GameWindow();
        if (!hwnd||!IsWindow(hwnd)) return DXGI_ERROR_INVALID_CALL;
        static std::atomic<unsigned> lines{0};
        wchar_t line[300]{};
        if (!fp::Placeable(static_cast<uint32_t>(GetWindowLongPtrW(hwnd,GWL_STYLE)))) {
            if (lines.fetch_add(1)<12) single_module::Log(L"MFG_PROXY_UI SceneFeed seat: a child window's fullscreen change goes to DXGI");
            return interfaces.As<IDXGISwapChain>(0)->SetFullscreenState(fullscreen,target);
        }
        if (fullscreen) {
            ComPtr<IDXGIOutput> output;
            RECT display{};
            if (!DisplayRect(hwnd,target,output,display)) return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
            if (!windowSaved) {
                savedStyle=GetWindowLongPtrW(hwnd,GWL_STYLE);
                savedExStyle=GetWindowLongPtrW(hwnd,GWL_EXSTYLE);
                windowSaved=GetWindowRect(hwnd,&savedRect)!=FALSE;
            }
            // gammaramp.1: before the game can see that it is in fullscreen.
            scene_feed::output_gamma::StandIn(scene_feed::output_gamma::Owner::eProxy,true,output.Get());
            const fp::Placement placement=PlaceBorderless(hwnd,display);
            {
                std::lock_guard lock(fullscreenMutex);
                emulatedOutput=output;
                emulatedFullscreen=true;
            }
            swprintf_s(line,L"MFG_PROXY_UI SceneFeed %ls seat: exclusive fullscreen emulated: a borderless window over the display at (%ld,%ld) %ldx%ld (restyled=%d moved=%d); the chain stays windowed",
                SeatName(),display.left,display.top,display.right-display.left,display.bottom-display.top,int(placement.restyle),int(placement.move));
        } else {
            {
                std::lock_guard lock(fullscreenMutex);
                emulatedOutput.Reset();
                emulatedFullscreen=false;
            }
            scene_feed::output_gamma::StandIn(scene_feed::output_gamma::Owner::eProxy,false,nullptr);
            const bool restored=windowSaved;
            if (windowSaved) {
                SetWindowLongPtrW(hwnd,GWL_STYLE,savedStyle);
                SetWindowLongPtrW(hwnd,GWL_EXSTYLE,savedExStyle);
                SetWindowPos(hwnd,nullptr,savedRect.left,savedRect.top,savedRect.right-savedRect.left,savedRect.bottom-savedRect.top,
                    SWP_NOZORDER|SWP_NOACTIVATE|SWP_FRAMECHANGED);
                windowSaved=false;
            }
            swprintf_s(line,L"MFG_PROXY_UI SceneFeed %ls seat: emulated fullscreen left (window restored=%d)",SeatName(),int(restored));
        }
        if (lines.fetch_add(1)<12) single_module::Log(line);
        return S_OK;
    }
    // The game's ResizeTarget in emulated fullscreen: the display keeps its mode; the window covers it again.
    HRESULT EmulateResizeTarget() noexcept {
        const HWND hwnd=GameWindow();
        ComPtr<IDXGIOutput> asked;
        EmulatedFullscreen(&asked);
        ComPtr<IDXGIOutput> output;
        RECT display{};
        if (hwnd&&IsWindow(hwnd)&&DisplayRect(hwnd,asked.Get(),output,display)) PlaceBorderless(hwnd,display);
        return S_OK;
    }

    // ---- d3d12dlss.1: SceneFeed's DLSS-G chain at its display's size while the game renders smaller (PlanOutput)
    bool Scaled() const noexcept { return OwnBuffers()&&backBuffers.Active()&&backBuffers.Scaled(); }
    // The game may be given buffers of the proxy's: a scaled chain (d3d12dlss.1, optigaps.1 on OptiScaler's), or an FP16
    // game's HDR10 chain on either (optigaps.1).
    bool OwnBuffers() const noexcept { return ((sceneSeat||optiScaled)&&scaleOutput)||hdr10; }
    // optigaps.1: each Present encodes the game's FP16 frame into the HDR10 chain.
    bool Encoding() const noexcept { return hdr10&&backBuffers.Active()&&backBuffers.Encodes(); }
    // The chain's colour space while encoding: HDR10 from the first Present.
    void Hdr10ColorSpace() noexcept {
        auto* chain3=interfaces.As<IDXGISwapChain3>(3);
        if (!chain3) return;
        HRESULT hr=E_FAIL;
        {
            InternalScope internal;
            hr=chain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
        }
        if (SUCCEEDED(hr)) {
            dx12::ObserveColorSpace(renderer,DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);   // the menu draws in HDR10
            scene_feed::live::ColorSpace(original.Get(),DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            colorSpaceSet=true;
            colorSpace=DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        }
        static std::atomic<unsigned> lines{0};
        if (lines.fetch_add(1)<4) {
            wchar_t line[200]{};
            swprintf_s(line,L"MFG_PROXY_UI the game's FP16 (scRGB) frames are encoded into the %s chain in HDR10 (R10G10B10A2, G2084 P2020): hr=0x%08lX",
                ChainLabel(),static_cast<unsigned long>(hr));
            single_module::Log(line);
        }
    }
    // optigaps.1: OptiScaler's chain made R10G10B10A2 for the game's FP16 (the factory's creation on this thread): the
    // game's buffers are FP16 at the chain's size.
    void OptiHdr10Chain() noexcept {
        if (!tOptiHdr10||!creationQueue) return;
        tOptiHdr10=false;
        auto* chain1=interfaces.As<IDXGISwapChain1>(1);
        DXGI_SWAP_CHAIN_DESC1 game{};
        if (!chain1||FAILED(chain1->GetDesc1(&game))) return;
        game.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
        hdr10=true;
        StartScaled(game);
    }
    // optigaps.1: OptiScaler's DirectX 12 chain on its FG input route, under this proxy: the game may render below its
    // display's size while the chain keeps it, as on the DLSS-G seat's chain (the feed's DLSS runs inside OptiScaler's
    // present and upscales over the stretch). Needs [SceneFeed] ScaleOutput and Dlss, and the game's queue.
    void OptiScaledChain() noexcept {
        if (!optiscaler_host::Detected()||(!ngxOnly&&!scene_feed::live::opti::Route())||!creationQueue) return;
        const auto& settings=scene_feed::live::Config();
        if (!settings.scaleOutput||!settings.dlss) return;
        optiScaled=true;
        scaleOutput=true;
        scene_feed::live::ScaledChain(original.Get(),true);
        single_module::Log(L"MFG_PROXY_UI OptiScaler's DirectX 12 chain: a game set below its display renders into buffers of its own size, the chain keeps the display's");
    }
    void LogScaled(const wchar_t* what,UINT gameWidth,UINT gameHeight,UINT chainWidth,UINT chainHeight,const char* why) noexcept {
        static std::atomic<unsigned> lines{0};
        if (lines.fetch_add(1)>=16) return;
        wchar_t line[300]{};
        swprintf_s(line,L"MFG_PROXY_UI SceneFeed DLSS-G chain %ls: the game renders %ux%u, the chain presents %ux%u%hs%hs",what,
            gameWidth,gameHeight,chainWidth,chainHeight,why&&*why?"; ":"",why?why:"");
        single_module::Log(line);
    }
    // At the chain's creation at the display's size: the game's buffers. Refused, the chain takes the game's size (nobody
    // holds its buffers yet).
    void StartScaled(const DXGI_SWAP_CHAIN_DESC1& asked) noexcept {
        auto* chain1=interfaces.As<IDXGISwapChain1>(1);
        DXGI_SWAP_CHAIN_DESC1 chainDesc{};
        if (!chain1||FAILED(chain1->GetDesc1(&chainDesc))) return;
        // optigaps.1: a creation that left the size to the window (0) has the chain's.
        DXGI_SWAP_CHAIN_DESC1 game=asked;
        if (!game.Width||!game.Height) { game.Width=chainDesc.Width; game.Height=chainDesc.Height; }
        if (!game.BufferCount) game.BufferCount=chainDesc.BufferCount;
        std::string why;
        if (creationQueue&&backBuffers.CreateScaled(chain1,creationQueue.Get(),game,why)) {
            LogScaled(L"created",game.Width,game.Height,chainDesc.Width,chainDesc.Height,
                hdr10?"its FP16 frame is encoded as HDR10 (and upscaled by DLSS where smaller)":"DLSS upscales the game's frame (stretched until it runs)");
            if (hdr10) Hdr10ColorSpace();
            // fromsoftres.1: a chain larger than the game's buffers covers the display (an HDR10 chain of the game's own
            // size leaves the window as it is).
            if (game.Width==chainDesc.Width&&game.Height==chainDesc.Height) return;
            HWND hwnd=nullptr;
            chain1->GetHwnd(&hwnd);
            BOOL exclusive=FALSE;
            interfaces.As<IDXGISwapChain>(0)->GetFullscreenState(&exclusive,nullptr);
            CoverDisplay(hwnd,exclusive!=FALSE);
            return;
        }
        // optigaps.1: an HDR10 chain goes back to the game's FP16 too (the game renders into the chain's own buffers).
        const HRESULT hr=original->ResizeBuffers(0,game.Width,game.Height,hdr10?game.Format:DXGI_FORMAT_UNKNOWN,chainDesc.Flags);
        hdr10=false;
        why+=SUCCEEDED(hr)?", the chain takes the game's size":", the chain could not take the game's size";
        LogScaled(L"not scaled",game.Width,game.Height,SUCCEEDED(hr)?game.Width:chainDesc.Width,SUCCEEDED(hr)?game.Height:chainDesc.Height,why.c_str());
    }
    // The game's ResizeBuffers / ResizeBuffers1: the chain takes the display's size (PlanOutput for the size asked) or the
    // game's, and the game's buffers follow. A zero size keeps the game's while scaled (the window has the display's).
    // False: not such a chain, or scaled neither before nor after (the resize goes on as before).
    bool ResizeScene(UINT count,UINT width,UINT height,DXGI_FORMAT format,UINT flags,const UINT* masks,
        IUnknown* const* queues,HRESULT& result) noexcept {
        if (!OwnBuffers()) return false;
        auto* chain1=interfaces.As<IDXGISwapChain1>(1);
        DXGI_SWAP_CHAIN_DESC1 chainDesc{};
        if (!chain1||FAILED(chain1->GetDesc1(&chainDesc))) return false;
        const bool active=backBuffers.Active();
        DXGI_SWAP_CHAIN_DESC1 game=active?backBuffers.Desc():chainDesc;
        const UINT gameWidth=width?width:active?game.Width:0, gameHeight=height?height:active?game.Height:0;
        if (!gameWidth||!gameHeight) return false;
        // optigaps.1: the game's format from here on (UNKNOWN keeps its own), and whether that is FP16 on an HDR10 chain.
        const DXGI_FORMAT gameFormat=format!=DXGI_FORMAT_UNKNOWN?format:active?game.Format:chainDesc.Format;
        const bool encode=Hdr10Chain(gameFormat);
        HWND hwnd=nullptr;
        chain1->GetHwnd(&hwnd);
        BOOL exclusive=FALSE;
        interfaces.As<IDXGISwapChain>(0)->GetFullscreenState(&exclusive,nullptr);
        const auto output=SceneOutput(scaleOutput,hwnd,exclusive!=FALSE,gameWidth,gameHeight);
        const bool own=output.scaled||encode;   // the game renders into buffers of the proxy's
        if (!active&&!own) return false;
        // The chain's format: HDR10 for an FP16 game, else the game's.
        format=encode?DXGI_FORMAT_R10G10B10A2_UNORM:format!=DXGI_FORMAT_UNKNOWN?format:hdr10?gameFormat:DXGI_FORMAT_UNKNOWN;
        if (active) {
            // fromsoftres.6: the feed and the generator hold the game's frame (its image, Streamline's tags) until they are
            // told of a resize. They were told only after this check, which so refused every change of size while DLSS-G
            // ran, without a word (Elden Ring, 22 Dec 2026).
            if (!scene_feed::live::Resizing(original.Get())||!backBuffers.Drain()) {
                LogScaled(L"not resized",gameWidth,gameHeight,chainDesc.Width,chainDesc.Height,"its GPU work is outstanding");
                result=DXGI_ERROR_WAS_STILL_DRAWING;
                return true;
            }
            // These buffers are the proxy's own textures, not DXGI's: one still held stays alive with its holder, and the
            // game gets new ones.
            if (!backBuffers.Released())
                LogScaled(L"about to resize",gameWidth,gameHeight,chainDesc.Width,chainDesc.Height,"an old buffer of the game's is still held");
            backBuffers.ForgetChain();
        }
        const auto resize=[&](UINT chainWidth,UINT chainHeight) {
            // optigaps.1: OptiScaler's chain may carry the menu's session (the seat's chain has none).
            if (!dx12::BeginResize(renderer)) return HRESULT(DXGI_ERROR_WAS_STILL_DRAWING);
            if (!scene_feed::live::Resizing(original.Get())) {
                dx12::EndResize(renderer,DXGI_ERROR_WAS_STILL_DRAWING);
                return HRESULT(DXGI_ERROR_WAS_STILL_DRAWING);
            }
            const HRESULT hr=(masks||queues)
                ?interfaces.As<IDXGISwapChain3>(3)->ResizeBuffers1(count,chainWidth,chainHeight,format,flags,masks,queues)
                :original->ResizeBuffers(count,chainWidth,chainHeight,format,flags);
            scene_feed::live::Resized(original.Get(),hr);
            if (SUCCEEDED(hr)&&queues) dx12::VerifyResizeQueues(renderer,count,queues);
            dx12::EndResize(renderer,hr);
            return hr;
        };
        result=resize(output.width,output.height);
        if (FAILED(result)) {   // the game's buffers stay as they were, as a chain's do
            char refused[64]{};
            sprintf_s(refused,"the resize was refused with 0x%08lX",static_cast<unsigned long>(result));
            LogScaled(L"not resized",gameWidth,gameHeight,output.width,output.height,refused);
            return true;
        }
        sizeNotice.Followed(gameWidth,gameHeight);   // fromsoftres.5
        const bool wasHdr10=hdr10;
        hdr10=encode;
        if (!own) {
            backBuffers.Destroy();
            LogScaled(L"back at the game's size",gameWidth,gameHeight,output.width,output.height,"");
            // optigaps.1: the game's own colour space again on a chain that left HDR10.
            if (wasHdr10) if (auto* chain3=interfaces.As<IDXGISwapChain3>(3)) { InternalScope internal; chain3->SetColorSpace1(gameColorSpace); }
            return true;
        }
        DXGI_SWAP_CHAIN_DESC1 resized{};
        if (FAILED(chain1->GetDesc1(&resized))) resized=chainDesc;
        game.Width=gameWidth;
        game.Height=gameHeight;
        game.Format=encode?gameFormat:resized.Format;
        game.BufferCount=resized.BufferCount;
        game.Flags=resized.Flags;
        std::string why;
        if (active?backBuffers.RecreateScaled(chain1,game,why):backBuffers.CreateScaled(chain1,creationQueue.Get(),game,why)) {
            LogScaled(L"resized",gameWidth,gameHeight,resized.Width,resized.Height,encode?"its FP16 frame is encoded as HDR10":"");
            if (output.scaled) CoverDisplay(hwnd,exclusive!=FALSE);   // fromsoftres.1
            if (encode) Hdr10ColorSpace();
            return true;
        }
        // Refused: the chain takes the game's size and format, and the game its buffers.
        backBuffers.Destroy();
        hdr10=false;
        format=gameFormat;
        result=resize(gameWidth,gameHeight);
        why+=", the chain takes the game's size";
        LogScaled(L"not scaled",gameWidth,gameHeight,gameWidth,gameHeight,why.c_str());
        return true;
    }
    // The size and format the game sees while scaled (GetDesc, GetDesc1); optigaps.1: its FP16 while encoding.
    bool ScaledDesc(DXGI_SWAP_CHAIN_DESC1& game) noexcept {
        if (!Scaled()) return false;
        game=backBuffers.Desc();
        return true;
    }
    // fromsoftres.5: after a fullscreen game's ResizeTarget to `width` x `height`, with the window's client size before it:
    // the WM_SIZE a display mode change brings, where the display kept its size and the game's buffers have another
    // (live_policy.h SizeNotice). Posted: the window's thread may be waiting for this one.
    void TellSize(HWND hwnd,const RECT& before,UINT width,UINT height) noexcept {
        RECT after{};
        if (!IsWindow(hwnd)||IsIconic(hwnd)||!GetClientRect(hwnd,&after)) return;
        DXGI_SWAP_CHAIN_DESC1 game{};
        if (!ScaledDesc(game)) {
            auto* chain1=interfaces.As<IDXGISwapChain1>(1);
            if (!chain1||FAILED(chain1->GetDesc1(&game))) return;
        }
        const bool changed=after.right!=before.right||after.bottom!=before.bottom;
        if (!sizeNotice.Due(width,height,game.Width,game.Height,changed,GetTickCount64())) return;
        const BOOL posted=PostMessageW(hwnd,WM_SIZE,SIZE_RESTORED,MAKELPARAM(width,height));
        static std::atomic<unsigned> lines{0};
        if (lines.fetch_add(1,std::memory_order_relaxed)>=16) return;
        wchar_t line[260]{};
        swprintf_s(line,L"MFG_PROXY_UI WM_SIZE %ux%u posted to the game's window (posted=%d): it asked for that mode, the window stays %ldx%ld and the game's buffers are %ux%u",
            width,height,int(posted),after.right,after.bottom,game.Width,game.Height);
        single_module::Log(line);
    }
    // Before the feed's present: the game's frame while scaled, else none.
    void ScaledImage() noexcept {
        if (!OwnBuffers()) return;
        scene_feed::live::SceneColor image{};
        ID3D12Resource* texture=nullptr;
        DXGI_SWAP_CHAIN_DESC1 game{};
        // optigaps.1: not an FP16 frame drawn into an HDR10 chain: DLSS's image would go into it unencoded. The feed
        // works on the chain's own (encoded) buffer then, as behind the bridge.
        const bool copied=Scaled();
        if (copied&&backBuffers.Current(texture,game,image.ready,image.readyValue)&&!Encoding()) {
            image.texture=texture;
            image.state=D3D12_RESOURCE_STATE_PRESENT;
            image.width=game.Width;
            image.height=game.Height;
            image.format=game.Format;
        }
        // Even when encoding, another queue must wait for the proxy's draw. A failed
        // copy sends an empty image, which blocks the feed for this present.
        scene_feed::live::PresentImage(original.Get(),copied?&image:nullptr);
    }
#endif

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void *pData) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain>(0)->SetPrivateData(Name,DataSize,pData); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown *pUnknown) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain>(0)->SetPrivateDataInterface(Name,pUnknown); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT *pDataSize, void *pData) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain>(0)->GetPrivateData(Name,pDataSize,pData); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void **ppDevice) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain>(0)->GetDevice(riid,ppDevice); }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void **ppSurface) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
#if MFG_UNLOCK_XESS
        if (backBuffers.Active()) return backBuffers.Get(Buffer,riid,ppSurface);   // xemfglive.3: the proxy's own
#endif
        return interfaces.As<IDXGISwapChain>(0)->GetBuffer(Buffer,riid,ppSurface);
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput *pTarget) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        if (!scene_feed::live::Resizing(original.Get())) return DXGI_ERROR_WAS_STILL_DRAWING;
#if MFG_UNLOCK_XESS
        // xemfgseat.1: never XeFG's own SetFullscreenState (it switches generation off); the window instead.
        if (emulateFullscreen) {
            const HRESULT emulated=EmulateFullscreen(Fullscreen,pTarget);
            scene_feed::live::Resized(original.Get(),emulated);
            return emulated;
        }
#endif
        const HRESULT hr=interfaces.As<IDXGISwapChain>(0)->SetFullscreenState(Fullscreen,pTarget);
        scene_feed::live::Resized(original.Get(),hr);
        // eldenfps.2: which mode the display is in after the game's fullscreen change (Elden Ring only).
        if (fromsoft_fps::FullscreenRefresh()&&FullscreenLine()) {
            DXGI_SWAP_CHAIN_DESC desc{};
            const HWND window=SUCCEEDED(interfaces.As<IDXGISwapChain>(0)->GetDesc(&desc))?desc.OutputWindow:nullptr;
            wchar_t mode[80]{},line[260]{};
            DisplayMode(window,mode,std::size(mode));
            swprintf_s(line,L"MFG_PROXY_UI SetFullscreenState(%d) on the %s chain: hr=0x%08lX; display now %s",
                static_cast<int>(Fullscreen),ChainLabel(),static_cast<unsigned long>(hr),mode);
            single_module::Log(line);
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *pFullscreen, IDXGIOutput **ppTarget) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
#if MFG_UNLOCK_XESS
        if (emulateFullscreen) {   // xemfgseat.1: what the game asked for, not the windowed chain's state
            ComPtr<IDXGIOutput> output;
            const bool fullscreen=EmulatedFullscreen(&output);
            if (pFullscreen) *pFullscreen=fullscreen?TRUE:FALSE;
            if (ppTarget) *ppTarget=output.Detach();
            return S_OK;
        }
#endif
        return interfaces.As<IDXGISwapChain>(0)->GetFullscreenState(pFullscreen,ppTarget);
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *pDesc) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        const HRESULT hr=interfaces.As<IDXGISwapChain>(0)->GetDesc(pDesc);
#if MFG_UNLOCK_XESS
        if (SUCCEEDED(hr)&&pDesc&&emulateFullscreen)   // xemfgseat.1
            pDesc->Windowed=scene_feed::fullscreen_policy::ReportedWindowed(true,EmulatedFullscreen(),pDesc->Windowed!=FALSE);
        DXGI_SWAP_CHAIN_DESC1 game{};
        if (SUCCEEDED(hr)&&pDesc&&ScaledDesc(game)) {   // d3d12dlss.1: the game's own size
            pDesc->BufferDesc.Width=game.Width;
            pDesc->BufferDesc.Height=game.Height;
            pDesc->BufferDesc.Format=game.Format;   // optigaps.1: FP16 while encoding
        }
#endif
        return hr;
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *pNewTargetParameters) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
#if MFG_UNLOCK_XESS
        if (emulateFullscreen&&EmulatedFullscreen()) {   // xemfgseat.1: no display mode change
            const HWND hwnd=GameWindow();
            RECT before{};
            const bool tell=pNewTargetParameters&&(sceneSeat||optiScaled)&&scaleOutput&&hwnd&&GetClientRect(hwnd,&before);
            const HRESULT emulated=EmulateResizeTarget();
            // fromsoftres.6: the window keeps the display's size here too.
            if (tell&&SUCCEEDED(emulated)) TellSize(hwnd,before,pNewTargetParameters->Width,pNewTargetParameters->Height);
            return emulated;
        }
        // d3d12dlss.1: a mode below the display's that the game renders at while its chain presents at the display's
        // size (PlanOutput): the display keeps its size.
        DXGI_MODE_DESC kept{};
        HWND told=nullptr;   // fromsoftres.5: the fullscreen window TellSize is for, its client size, the size asked
        RECT toldBefore{};
        UINT toldWidth=0,toldHeight=0;
        if (pNewTargetParameters&&(sceneSeat||optiScaled)&&scaleOutput) {
            HWND hwnd=nullptr;
            if (auto* chain1=interfaces.As<IDXGISwapChain1>(1)) chain1->GetHwnd(&hwnd);
            BOOL exclusive=FALSE;
            interfaces.As<IDXGISwapChain>(0)->GetFullscreenState(&exclusive,nullptr);
            if (hwnd&&FullscreenWindow(hwnd,exclusive!=FALSE)&&GetClientRect(hwnd,&toldBefore)) {
                told=hwnd;
                toldWidth=pNewTargetParameters->Width;
                toldHeight=pNewTargetParameters->Height;
            }
            const auto output=SceneOutput(true,hwnd,exclusive!=FALSE,pNewTargetParameters->Width,pNewTargetParameters->Height);
            if (output.scaled) {
                kept=*pNewTargetParameters;
                kept.Width=output.width;
                kept.Height=output.height;
                if (FullscreenLine()) {
                    wchar_t line[200]{};
                    swprintf_s(line,L"MFG_PROXY_UI ResizeTarget %ux%u on SceneFeed's DLSS-G chain: the display keeps %ux%u (the game's frame is upscaled to it)",
                        pNewTargetParameters->Width,pNewTargetParameters->Height,kept.Width,kept.Height);
                    single_module::Log(line);
                }
                pNewTargetParameters=&kept;
            }
        }
        const auto done=[&](HRESULT result) {
            if (told&&SUCCEEDED(result)) TellSize(told,toldBefore,toldWidth,toldHeight);
            return result;
        };
#else
        const auto done=[](HRESULT result) { return result; };
#endif
        // eldenfps.2: a 60 Hz or unspecified target mode gets the display's rate (Elden Ring only), logged.
        if (!pNewTargetParameters||!fromsoft_fps::FullscreenRefresh())
            return done(interfaces.As<IDXGISwapChain>(0)->ResizeTarget(pNewTargetParameters));
        DXGI_MODE_DESC mode=*pNewTargetParameters;
        const bool raised=RaiseFullscreenRate(mode.RefreshRate);
        const HRESULT hr=interfaces.As<IDXGISwapChain>(0)->ResizeTarget(raised?&mode:pNewTargetParameters);
        if (FullscreenLine()) {
            DXGI_SWAP_CHAIN_DESC desc{};
            const HWND window=SUCCEEDED(interfaces.As<IDXGISwapChain>(0)->GetDesc(&desc))?desc.OutputWindow:nullptr;
            wchar_t display[80]{},line[300]{};
            DisplayMode(window,display,std::size(display));
            swprintf_s(line,L"MFG_PROXY_UI ResizeTarget on the %s chain: %ux%u refresh %u/%u -> %u/%u hr=0x%08lX; display now %s",
                ChainLabel(),
                pNewTargetParameters->Width,pNewTargetParameters->Height,pNewTargetParameters->RefreshRate.Numerator,
                pNewTargetParameters->RefreshRate.Denominator,mode.RefreshRate.Numerator,mode.RefreshRate.Denominator,
                static_cast<unsigned long>(hr),display);
            single_module::Log(line);
        }
        return done(hr);
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **ppOutput) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain>(0)->GetContainingOutput(ppOutput); }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *pStats) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain>(0)->GetFrameStatistics(pStats); }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *pLastPresentCount) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain>(0)->GetLastPresentCount(pLastPresentCount); }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *pDesc) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        const HRESULT hr=interfaces.As<IDXGISwapChain1>(1)->GetDesc1(pDesc);
#if MFG_UNLOCK_XESS
        DXGI_SWAP_CHAIN_DESC1 game{};
        if (SUCCEEDED(hr)&&pDesc&&ScaledDesc(game)) {   // d3d12dlss.1: the game's own size
            pDesc->Width=game.Width;
            pDesc->Height=game.Height;
            pDesc->Format=game.Format;   // optigaps.1: FP16 while encoding
        }
#endif
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pDesc) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        const HRESULT hr=interfaces.As<IDXGISwapChain1>(1)->GetFullscreenDesc(pDesc);
#if MFG_UNLOCK_XESS
        if (SUCCEEDED(hr)&&pDesc&&emulateFullscreen)   // xemfgseat.1
            pDesc->Windowed=scene_feed::fullscreen_policy::ReportedWindowed(true,EmulatedFullscreen(),pDesc->Windowed!=FALSE);
#endif
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND *pHwnd) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain1>(1)->GetHwnd(pHwnd); }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void **ppUnk) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain1>(1)->GetCoreWindow(refiid,ppUnk); }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { Method lease(this); if (!lease.valid) return 0; return interfaces.As<IDXGISwapChain1>(1)->IsTemporaryMonoSupported(); }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **ppRestrictToOutput) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain1>(1)->GetRestrictToOutput(ppRestrictToOutput); }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *pColor) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain1>(1)->SetBackgroundColor(pColor); }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *pColor) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain1>(1)->GetBackgroundColor(pColor); }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain1>(1)->SetRotation(Rotation); }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *pRotation) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain1>(1)->GetRotation(pRotation); }
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain2>(2)->SetSourceSize(Width,Height); }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *pWidth, UINT *pHeight) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain2>(2)->GetSourceSize(pWidth,pHeight); }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        const HRESULT hr=interfaces.As<IDXGISwapChain2>(2)->SetMaximumFrameLatency(MaxLatency);
#if MFG_UNLOCK_XESS
        if (SUCCEEDED(hr)) maxLatency=MaxLatency;   // a moved chain gets it again
#endif
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *pMaxLatency) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain2>(2)->GetMaximumFrameLatency(pMaxLatency); }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override {
        Method lease(this); if (!lease.valid) return nullptr;
#if MFG_UNLOCK_XESS
        if (ownWaitable) return DuplicateOwn(ownWaitable);   // xemfglive.2: the proxy's semaphore, which moves keep signalled
#endif
        const HANDLE handle=interfaces.As<IDXGISwapChain2>(2)->GetFrameLatencyWaitableObject();
#if MFG_UNLOCK_XESS
        if (handle) forwardedWaitable=true;
#endif
        return handle;
    }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *pMatrix) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain2>(2)->SetMatrixTransform(pMatrix); }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *pMatrix) override { Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL; return interfaces.As<IDXGISwapChain2>(2)->GetMatrixTransform(pMatrix); }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override {
        Method lease(this); if (!lease.valid) return 0;
#if MFG_UNLOCK_XESS
        if (backBuffers.Active()) return backBuffers.Index();   // xemfglive.3: the proxy's own buffers' index
#endif
        return interfaces.As<IDXGISwapChain3>(3)->GetCurrentBackBufferIndex();
    }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT *pColorSpaceSupport) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
#if MFG_UNLOCK_XESS
        // optigaps.1: scRGB is presented (encoded as HDR10) while the game's FP16 frames go into the HDR10 chain.
        if (Encoding()&&ColorSpace==DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709&&pColorSpaceSupport) {
            *pColorSpaceSupport=DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT;
            return S_OK;
        }
#endif
        return interfaces.As<IDXGISwapChain3>(3)->CheckColorSpaceSupport(ColorSpace,pColorSpaceSupport);
    }
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void *pMetaData) override {
        Method lease(this); if (!lease.valid) return DXGI_ERROR_INVALID_CALL;
        // GTA may call this method on the creation-return pointer before it
        // requests revision 4 from our proxy. Acquire that public interface on
        // first use, retaining the exact owning layer and normal cache lifetime.
        // Never assume a revision-3 pointer provides revision-4 methods.
        if (!interfaces.Acquire(4,chainIids[4],chainLast[4])) return E_NOINTERFACE;
        auto* target=interfaces.As<IDXGISwapChain4>(4);
        const HRESULT hr=target?target->SetHDRMetaData(Type,Size,pMetaData):E_NOINTERFACE;
#if MFG_UNLOCK_XESS
        if (SUCCEEDED(hr)&&Size<=4096&&(pMetaData||!Size)) {   // a moved chain gets it again
            try {
                const auto* bytes=static_cast<const uint8_t*>(pMetaData);
                hdrData.assign(bytes,bytes+Size);
                hdrType=Type; hdrSet=true;
            } catch (...) { hdrSet=false; }
        }
#endif
        return hr;
    }
};

// Ours, or a layer that forwards our IID to ours. Streamline's proxy over one
// of our base proxies (menuout.1) forwards it too, and still gets our layer.
bool Wrapped(IUnknown* object,REFIID iid) noexcept {
    ComPtr<IUnknown> own;
    if (object->QueryInterface(iid,reinterpret_cast<void**>(own.GetAddressOf()))!=S_OK||!own) return false;
    const bool base=iid==factoryId?static_cast<FactoryProxy*>(own.Get())->streamlineBase
        :static_cast<SwapchainProxy*>(own.Get())->streamlineBase;
    return !base||own.Get()==object;
}

CreationApi DeviceApi(IUnknown* queue) noexcept {
    static constexpr GUID kD3D11Device{0xdb6f6ddb,0xac77,0x4e88,{0x82,0x53,0x81,0x9d,0xf9,0xbb,0xf1,0x40}};
    static constexpr GUID kD3D10Device{0x9b7e4c0f,0x342c,0x4106,{0xa1,0x9f,0x4f,0x27,0x04,0xf6,0x89,0xf0}};
    ComPtr<ID3D12CommandQueue> d3d12;
    if (SUCCEEDED(queue->QueryInterface(IID_PPV_ARGS(&d3d12)))) return CreationApi::eD3D12;
    ComPtr<IUnknown> device;
    if (SUCCEEDED(queue->QueryInterface(kD3D11Device,reinterpret_cast<void**>(device.GetAddressOf())))) return CreationApi::eD3D11;
    if (SUCCEEDED(queue->QueryInterface(kD3D10Device,reinterpret_cast<void**>(device.ReleaseAndGetAddressOf())))) return CreationApi::eD3D10;
    return CreationApi::eOther;
}

// An ordinary top-level game chain with no host FG callbacks. No menu session,
// input publication, provider creation or replacement of the host's swap chain.
#if MFG_UNLOCK_XESS
void WrapOptiNgx(IDXGISwapChain** output, IUnknown* creator, IDXGIFactory* parent, bool game11) noexcept {
    if (!output||!*output||!creator||native::InsideLoader()||liveChains.load()>=64) return;
    const auto& settings=scene_feed::live::Config();
    if (game11?(!settings.bridgeD3D11||!graphics_api::D3D11Application()):!settings.takeD3D12) return;
    Capacity capacity(liveChains); if(!capacity.held)return;
    InternalScope internal;
    if (!native::PinInterface(*output,2)||Wrapped(*output,chainId)) return;
    ComPtr<IDXGISwapChain3> chain;
    if (FAILED((*output)->QueryInterface(IID_PPV_ARGS(&chain)))||!chain||!native::PinInterface(chain.Get(),chainLast[3])) return;
    DXGI_SWAP_CHAIN_DESC desc{};
    DWORD pid=0;
    if (FAILED(chain->GetDesc(&desc))||!desc.OutputWindow||!IsWindow(desc.OutputWindow)
        ||!GetWindowThreadProcessId(desc.OutputWindow,&pid)||pid!=GetCurrentProcessId()
        ||(GetWindowLongPtrW(desc.OutputWindow,GWL_STYLE)&WS_CHILD)||desc.SampleDesc.Count!=1
        ||!(desc.BufferUsage&DXGI_USAGE_RENDER_TARGET_OUTPUT)||!desc.BufferCount
        ||(desc.Flags&(DXGI_SWAP_CHAIN_FLAG_HW_PROTECTED|DXGI_SWAP_CHAIN_FLAG_RESTRICTED_CONTENT))) return;
    ComPtr<IDXGISwapChain> base=chain;
    auto* proxy=new(std::nothrow) SwapchainProxy(std::move(base),parent,nullptr,3);
    if (!proxy) return;
    proxy->ngxOnly=true;
    proxy->creationQueue=creator; // a D3D11 device or the actual D3D12 presenting queue
    if (!game11) proxy->OptiScaledChain();
    capacity.Transfer();
    auto* old=*output;
    *output=proxy;
    old->Release();
    single_module::Log(L"MFG_PROXY_UI observing OptiScaler game presents for NGX upscaling only");
}

// DXVK applications can obtain the host's own factory through the adapter
// before our D3D11 device callback. Its CreateSwapChain then bypasses both
// our factory proxy and the native adapter-parent callback. Never reach into
// OptiScaler for a private chain, or replace a native DXGI interface table.
using LegacyCreate = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using WindowCreate = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
scene_feed::opti_factory::Method<LegacyCreate,10> hostLegacy;
scene_feed::opti_factory::Method<WindowCreate,15> hostWindow;

template<class T>
bool DirectApplication(void* caller, IDXGIFactory* factory, const T& binding) noexcept {
    if (!factory || gInsideOverlay || native::InsideLoader() || creationDepth) return false;
    return scene_feed::opti_factory::Direct(!swapchainCreations, slots::ImageEntry(GetModuleHandleW(nullptr),caller),
        scene_feed::live::OptiUpscaleOnly(), graphics_api::Seen()==graphics_api::kD3D11,
        binding.Matches(*reinterpret_cast<void***>(factory)));
}
void ReturnedHostChain(IDXGIFactory* factory, IUnknown* creator, HWND window,
                       IDXGISwapChain** output, void* caller) noexcept {
    if (!window || !creator || !output || !*output || !native::PinInterface(*output,12)
        || !native::PinInterface(creator,2) || DeviceApi(creator)!=CreationApi::eD3D11) return;
    DXGI_SWAP_CHAIN_DESC desc{};
    ComPtr<ID3D11Device> actual;
    if (FAILED((*output)->GetDesc(&desc)) || desc.OutputWindow!=window
        || FAILED((*output)->GetDevice(IID_PPV_ARGS(&actual))) || !actual || !SameObject(actual.Get(),creator)) return;
    LogSwapchainCreation("OptiScaler parent factory",caller,factory,S_OK,*output,true);
    if (scene_feed::live::Config().discovery && scene_feed::live::Wanted()) {
        DXGI_SWAP_CHAIN_DESC1 d{desc.BufferDesc.Width,desc.BufferDesc.Height,desc.BufferDesc.Format,FALSE,
            desc.SampleDesc,desc.BufferUsage,desc.BufferCount,DXGI_SCALING_STRETCH,desc.SwapEffect,DXGI_ALPHA_MODE_UNSPECIFIED,desc.Flags};
        scene_feed::discovery::OnChain("d3d11",window,d);
    }
    WrapOptiNgx(output,creator,factory,true);
}
HRESULT STDMETHODCALLTYPE DirectLegacy(IDXGIFactory* factory,IUnknown* creator,DXGI_SWAP_CHAIN_DESC* desc,IDXGISwapChain** out) {
    const auto original=hostLegacy.Original();
    if (!original) return E_UNEXPECTED;
    void* caller=_ReturnAddress();
    if (!desc || !DirectApplication(caller,factory,hostLegacy))
        return original(factory,creator,desc,out);
    SwapchainCreation creation;
    const HWND window=desc->OutputWindow;
    const HRESULT hr=original(factory,creator,desc,out);
    if (SUCCEEDED(hr) && creation.outer) ReturnedHostChain(factory,creator,window,out,caller);
    return hr;
}
HRESULT STDMETHODCALLTYPE DirectWindow(IDXGIFactory2* factory,IUnknown* creator,HWND window,
    const DXGI_SWAP_CHAIN_DESC1* desc,const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* full,IDXGIOutput* monitor,IDXGISwapChain1** out) {
    const auto original=hostWindow.Original();
    if (!original) return E_UNEXPECTED;
    void* caller=_ReturnAddress();
    if (!desc || !DirectApplication(caller,factory,hostWindow))
        return original(factory,creator,window,desc,full,monitor,out);
    SwapchainCreation creation;
    const HRESULT hr=original(factory,creator,window,desc,full,monitor,out);
    if (SUCCEEDED(hr) && creation.outer && out && *out) {
        IDXGISwapChain* result=*out;
        ReturnedHostChain(factory,creator,window,&result,caller);
        *out=static_cast<IDXGISwapChain1*>(result);
    }
    return hr;
}
void ObserveOptiFactory(IDXGIFactory* factory, unsigned version) noexcept {
    if (!factory || !optiscaler_host::RunningUnderWine()
        || !graphics_api::D3D11Application() || !scene_feed::live::OptiUpscaleOnly()) return;
    auto** methods=*reinterpret_cast<void***>(factory);
    HMODULE host=nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(methods),&host) || !optiscaler_host::IsHostModule(host)) return;
    const bool legacy=hostLegacy.Observe(host,methods,&DirectLegacy);
    const bool hwnd=version>=2 && hostWindow.Observe(host,methods,&DirectWindow);
    static std::atomic<unsigned> reported{0};
    const unsigned report=version>=2 ? 2u : 1u;
    if (!(reported.fetch_or(report)&report)) {
        wchar_t line[160]{};
        swprintf_s(line,L"MFG_PROXY_UI Wine OptiScaler parent factory: revision=%u legacy=%u hwnd=%u",version,unsigned(legacy),unsigned(hwnd));
        single_module::Log(line);
    }
}
#endif

// A DirectX 11 game normally gets the menu's D3D11 session. OptiScaler
// keeps its own menu on both plugin routes.
void WrapD3D11Swapchain(IDXGISwapChain** output,IUnknown* device,IDXGIFactory* parent) noexcept {
    if (optiscaler_host::Detected()) {
#if MFG_UNLOCK_XESS
        if (scene_feed::live::OptiUpscaleOnly()) { WrapOptiNgx(output,device,parent,true); return; }
#endif
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            single_module::Log(L"MFG_PROXY_UI DirectX 11 swap chain beside OptiScaler: left to OptiScaler's own swap chain and menu; no MFG Unlocker menu");
        return;
    }
    // A D3D11 window of a D3D12 or Vulkan game (launcher, video, middleware) gets no menu of its own (graphics_api).
    if (!graphics_api::D3D11Game()) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            wchar_t line[200]{};
            swprintf_s(line,L"MFG_PROXY_UI DirectX 11 swap chain in a D3D12 or Vulkan application: no DirectX 11 menu (step=application_api seen=0x%X first=0x%X)",
                graphics_api::Seen(),graphics_api::First());
            single_module::Log(line);
        }
        return;
    }
    if (graphics_api::D3D12Helper()) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            single_module::Log(L"MFG_PROXY_UI DirectX 11 game with a DirectX 12 device of its own (an upscaler's): it keeps the DirectX 11 menu");
    }
    Capacity capacity(liveChains); if(!capacity.held)return;
    InternalScope internal;
    if (!native::PinInterface(*output,2)||Wrapped(*output,chainId)) return;
    ComPtr<IDXGISwapChain3> chain3;
    if(FAILED((*output)->QueryInterface(IID_PPV_ARGS(&chain3))))return;
    ComPtr<IDXGISwapChain> base=chain3;
    constexpr unsigned version=3;
    if(!native::PinInterface(base.Get(),chainLast[version])||slots::Fault("proxy-chain")) return;
    if (!install::PrepareInput()) return;
    auto* session=dx11::CreateSession(base.Get(),device);
    if (!session) return; // Unknown ownership leaves the original object untouched.
    auto* proxy=new(std::nothrow) SwapchainProxy(std::move(base),parent,nullptr,version);
    if (!proxy) { dx11::DestroySession(session); return; }
    proxy->renderer11=session;
    scene_feed::census::Attach(proxy->original.Get(),device);
    auto* old=*output;
    capacity.Transfer();
    *output=proxy;
    old->Release(); // Transfer only the reference returned by successful creation.
    single_module::Log(L"MFG_PROXY_UI DirectX 11 swapchain proxy attached after existing creation chain completed (menu: DLSS 5 and keys; frame generation and XeMFG need DirectX 12 or Vulkan); nativeTableWrites=0");
}

void WrapSwapchain(IDXGISwapChain** output,IUnknown* queue,IDXGIFactory* parent) noexcept {
    if (!output||!*output||!queue||native::InsideLoader()||liveChains.load()>=64) return;
    const auto api=DeviceApi(queue);
    if (api==CreationApi::eD3D11) { WrapD3D11Swapchain(output,queue,parent); return; }
#if MFG_UNLOCK_XESS
    if (scene_feed::live::OptiUpscaleOnly()) {
        if (api==CreationApi::eD3D12) WrapOptiNgx(output,queue,parent,false);
        return;
    }
#endif
    if (api==CreationApi::eD3D12) graphics_api::Note(graphics_api::kD3D12|graphics_api::kD3D12Chain); // dx11menu.1: bookkeeping only
    static std::atomic<bool> olderApiLogged{false};
    if (api==CreationApi::eD3D10 && !olderApiLogged.exchange(true))
        single_module::Log(L"MFG_PROXY_UI DirectX 10 swap chain: no menu (it draws on DirectX 11, DirectX 12 and Vulkan swap chains)");
    Capacity capacity(liveChains); if(!capacity.held)return;
    InternalScope internal;
    if (!native::PinInterface(*output,2)||Wrapped(*output,chainId)) return;
    ComPtr<IDXGISwapChain3> chain3;
    if(FAILED((*output)->QueryInterface(IID_PPV_ARGS(&chain3))))return;
    ComPtr<IDXGISwapChain> base=chain3;
    constexpr unsigned version=3;
    if(!native::PinInterface(base.Get(),chainLast[version])||slots::Fault("proxy-chain")) return;
    if (!install::PrepareInput()) return;
    auto* session=dx12::CreateSession(base.Get(),queue);
    if (!session) return; // Unknown ownership leaves the original object untouched.
    auto* proxy=new(std::nothrow) SwapchainProxy(std::move(base),parent,session,version);
    if (!proxy) { dx12::DestroySession(session); return; }
#if MFG_UNLOCK_XESS
    if (api==CreationApi::eD3D12) proxy->PrepareMoves(queue);   // xemfglive.1
    if (api==CreationApi::eD3D12) proxy->OptiScaledChain();     // optigaps.1
    if (api==CreationApi::eD3D12) proxy->OptiHdr10Chain();      // optigaps.1
#endif
    if (api==CreationApi::eD3D12) {
        scene_feed::census12::Attach(proxy->original.Get(),queue);
        scene_feed::camera_only::NotePresentQueue(queue);
    }
    auto* old=*output;
    capacity.Transfer();
    *output=proxy;
    old->Release(); // Transfer only the reference returned by successful creation.
    single_module::Log(L"MFG_PROXY_UI swapchain proxy attached after existing creation chain completed; nativeTableWrites=0");
}
// menuout.1: a chain on Streamline's base factory, where DLSS-G presents every
// output frame. Its parent stays its own, so no factory taken from it creates
// beneath Streamline.
void WrapStreamlineBase(IDXGISwapChain** output,IUnknown* queue) noexcept {
    if (!output||!*output||!queue||native::InsideLoader()||liveChains.load()>=64) return;
    // DLSS-G presents on D3D12 only; a DirectX 11 game's chain gets its menu above Streamline (dx11menu.1).
    const auto api=DeviceApi(queue);
    if (api==CreationApi::eD3D11||api==CreationApi::eD3D10) return;
    if (api==CreationApi::eD3D12) graphics_api::Note(graphics_api::kD3D12|graphics_api::kD3D12Chain);
    Capacity capacity(liveChains); if(!capacity.held)return;
    InternalScope internal;
    if (!native::PinInterface(*output,2)||AlreadyWrapped(*output,chainId)) return;
    ComPtr<IDXGISwapChain3> chain3;
    if(FAILED((*output)->QueryInterface(IID_PPV_ARGS(&chain3))))return;
    ComPtr<IDXGISwapChain> base=chain3;
    if(!native::PinInterface(base.Get(),chainLast[3])||!install::PrepareInput()) return;
    auto* session=dx12::CreateSession(base.Get(),queue,nullptr,true,true);
    if (!session) return; // Streamline keeps the chain it created; the menu stays above it.
    auto* proxy=new(std::nothrow) SwapchainProxy(std::move(base),nullptr,session,3);
    if (!proxy) { dx12::DestroySession(session); return; }
    proxy->outputLayer=true;
    proxy->streamlineBase=true;
    auto* old=*output;
    capacity.Transfer();
    *output=proxy;
    old->Release(); // The creation's reference moves to the proxy.
    single_module::Log(L"MFG_PROXY_UI swapchain proxy attached beneath Streamline (every output frame); nativeTableWrites=0");
}
#if MFG_UNLOCK_XESS
// A proxy over the XeMFG host's chain (XeFG's proxy chain) that carries the host's present calls and the
// game's release. No menu session: XeFG's chain is libxess_fg's object, which the renderer never takes; the menu sits
// on XeFG's output chain instead (AttachOutputSwapchain during the takeover).
bool WrapHostSwapchain(IDXGISwapChain** output,IUnknown* queue,IDXGIFactory* parent) noexcept {
    const auto refuse=[](const wchar_t* step) {
        wchar_t line[128]{}; swprintf_s(line,L"MFG_PROXY_UI XeMFG standalone chain not wrapped: %s",step);
        single_module::Log(line); return false;
    };
    if (!output||!*output) return false;
    if (native::InsideLoader()) return refuse(L"loader_lock");
    Capacity capacity(liveChains); if(!capacity.held) return refuse(L"capacity");
    InternalScope internal;
    // No AlreadyWrapped test: XeFG's proxy passes unknown interfaces to its output chain, which carries our menu
    // proxy (AttachOutputSwapchain), and this chain is the one the host just created.
    if (!native::PinInterface(*output,2)) return refuse(L"pin");
    ComPtr<IDXGISwapChain3> chain3;
    if (FAILED((*output)->QueryInterface(IID_PPV_ARGS(&chain3)))||!chain3) return refuse(L"swapchain3");
    ComPtr<IDXGISwapChain> base=chain3;
    if (!native::PinInterface(base.Get(),chainLast[3])) return refuse(L"pin_swapchain3");
    auto* proxy=new(std::nothrow) SwapchainProxy(std::move(base),parent,nullptr,3);
    if (!proxy) return refuse(L"allocation");
    proxy->xemfgHost=true;
    proxy->PrepareMoves(queue);   // xemfglive.1: back to a native chain when switched off
    capacity.Transfer();
    auto* old=*output;
    *output=proxy;
    old->Release(); // The creation's reference moves to the proxy.
    single_module::Log(L"MFG_PROXY_UI XeMFG standalone chain attached");
    return true;
}
void SceneHostChain(IDXGISwapChain* wrapped,bool emulate,bool startFullscreen,IDXGIOutput* output,bool tearing) noexcept {
    if (!wrapped) return;
    auto* proxy=static_cast<SwapchainProxy*>(wrapped);   // WrapHostSwapchain's own proxy
    proxy->sceneHost=true;
    proxy->emulateFullscreen=emulate;
    proxy->tearing=tearing;
    wchar_t line[360]{};
    swprintf_s(line,L"MFG_PROXY_UI SceneFeed XeMFG seat: V-Sync Off unless chosen; exclusive fullscreen %ls (XeFG generates only in a window)%ls; tearing %ls",
        emulate?L"emulated":L"not emulated ([SceneFeed] FullscreenEmulation=0)",
        emulate&&startFullscreen?L", the chain asked for in fullscreen starts as a borderless window over the display":L"",
        tearing?L"on":L"off");
    single_module::Log(line);
    if (emulate&&scene_feed::fromsoft_screen::DetectCs()) proxy->closingWindow=proxy->GameWindow();   // fromsoftres.7
    if (emulate&&startFullscreen) proxy->EmulateFullscreen(TRUE,output);
}
// V1.8 SceneFeed: a proxy over the chain the private Streamline returned for the game's window (scene_feed/
// seat_dlssg.h). It carries the feed's present calls and the game's release. No menu session: the menu sits beneath
// Streamline, on the chain DLSS-G presents every output frame on (WrapStreamlineBase). It never moves to XeMFG.
bool WrapSceneSeatSwapchain(IDXGISwapChain** output,IUnknown* queue,IDXGIFactory* parent) noexcept {
    const auto refuse=[](const wchar_t* step) {
        wchar_t line[128]{}; swprintf_s(line,L"MFG_PROXY_UI SceneFeed DLSS-G chain not wrapped: %s",step);
        single_module::Log(line); return false;
    };
    if (!output||!*output||!queue) return false;
    if (native::InsideLoader()) return refuse(L"loader_lock");
    Capacity capacity(liveChains); if(!capacity.held) return refuse(L"capacity");
    InternalScope internal;
    // No AlreadyWrapped test: Streamline's proxy passes unknown interfaces to its base chain, which carries our
    // menu proxy, and this chain is the one Streamline just returned.
    if (!native::PinInterface(*output,2)) return refuse(L"pin");
    ComPtr<IDXGISwapChain3> chain3;
    if (FAILED((*output)->QueryInterface(IID_PPV_ARGS(&chain3)))||!chain3) return refuse(L"swapchain3");
    ComPtr<IDXGISwapChain> base=chain3;
    if (!native::PinInterface(base.Get(),chainLast[3])) return refuse(L"pin_swapchain3");
    auto* proxy=new(std::nothrow) SwapchainProxy(std::move(base),parent,nullptr,3);
    if (!proxy) return refuse(L"allocation");
    proxy->sceneSeat=true;
    proxy->creationQueue=queue;   // the feed's presenting queue; `window` stays empty, so no live move is ever asked
    // xemfgseat.1: a switch change after this prepares XeFG behind the seat's Streamline instead (AskSceneRoute).
    proxy->askedGeneration=xess_d3d12::SwitchGeneration();
    capacity.Transfer();
    auto* old=*output;
    *output=proxy;
    old->Release(); // The creation's reference moves to the proxy.
    return true;
}
void SceneSeatOutput(IDXGISwapChain* wrapped,bool capable,const DXGI_SWAP_CHAIN_DESC1* game,bool hdr10) noexcept {
    if (!wrapped) return;
    auto* proxy=static_cast<SwapchainProxy*>(wrapped);   // WrapSceneSeatSwapchain's own proxy
    proxy->scaleOutput=capable;
    proxy->hdr10=hdr10;   // optigaps.1
    if ((capable||hdr10)&&game) proxy->StartScaled(*game);
}
void SceneSeatFullscreen(IDXGISwapChain* wrapped,bool startFullscreen,IDXGIOutput* output) noexcept {
    if (!wrapped) return;
    auto* proxy=static_cast<SwapchainProxy*>(wrapped);   // WrapSceneSeatSwapchain's own proxy
    proxy->emulateFullscreen=true;
    proxy->closingWindow=proxy->GameWindow();   // fromsoftres.7
    single_module::Log(L"MFG_PROXY_UI SceneFeed DLSS-G seat: FromSoftware's engine, its exclusive fullscreen is a borderless window over the display ([SceneFeed] FullscreenEmulation=0: the real one)");
    if (startFullscreen) proxy->EmulateFullscreen(TRUE,output);
}
bool Hdr10Chain(DXGI_FORMAT gameFormat) noexcept {
    try { return gameFormat==DXGI_FORMAT_R16G16B16A16_FLOAT&&scene_feed::live::Config().hdr10; } catch (...) { return false; }
}
#endif

void WrapFactory(REFIID iid,void** output) noexcept {
    if (output&&*output) stage::Note(stage::eFactoryReturns);
    if (!output||!*output||(!single_module::OverlayAllowed()&&!scene_feed::live::OptiUpscaleOnly())
        ||Version(iid,factoryIids)<0||liveFactories.load()>=64) return;
    Capacity capacity(liveFactories); if(!capacity.held)return;
    InternalScope internal;
    auto* returned=static_cast<IUnknown*>(*output);
    if (!native::PinInterface(returned,2)||Wrapped(returned,factoryId)) return;
    const unsigned version=static_cast<unsigned>(Version(iid,factoryIids));
    ComPtr<IDXGIFactory> base=static_cast<IDXGIFactory*>(returned);
    if(!native::PinInterface(base.Get(),factoryLast[version])||slots::Fault("proxy-factory")) return;
#if MFG_UNLOCK_XESS
    ObserveOptiFactory(base.Get(),version);
#endif
    auto* proxy=new(std::nothrow) FactoryProxy(std::move(base),version);
    if (!proxy) return;
    capacity.Transfer();
    *output=static_cast<IDXGIFactory7*>(proxy);
    returned->Release();
    gDxgiHooked.store(true);
    stage::Note(stage::eFactoriesWrapped);
    install::FactoryReady();
}
// V1.8 SceneFeed (scene_feed/live_host.h): the presentation chain of a bridged DirectX 11 game, created as a
// DirectX 12 game's own creation on this factory would be. The bridge runs inside the game's DirectX 11 creation, so
// the creation bookkeeping starts again for the DirectX 12 side: this one is its outer creation.
HRESULT ScenePresentChain(IDXGIFactory2* factory,IUnknown* queue,HWND window,const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,IDXGISwapChain1** chain) noexcept {
    struct Outer {
        const uint32_t depth=creationDepth,chains=swapchainCreations; const bool inside=gInsideOverlay;
        Outer() noexcept { creationDepth=0; swapchainCreations=0; gInsideOverlay=false; }
        ~Outer() { creationDepth=depth; swapchainCreations=chains; gInsideOverlay=inside; }
    } outer;
    void* wrapped=factory;
    factory->AddRef();
    WrapFactory(__uuidof(IDXGIFactory2),&wrapped);
    ComPtr<IDXGIFactory2> owner;
    owner.Attach(static_cast<IDXGIFactory2*>(wrapped));
    // Without the menu's factory proxy no seat and no menu would reach the chain.
    if (wrapped==factory) return E_NOINTERFACE;
    return owner->CreateSwapChainForHwnd(queue,window,&desc,fullscreen,nullptr,chain);
}
// [Overlay] MenuOnOutputFrames=0 in RTX40MFG-UI.ini (MFG-Unlocker\ beside the game) keeps
// the menu above Streamline, on the game's frames.
bool MenuOnOutputFrames() noexcept {
    std::wstring path;
    try { path=mod_folder::Path(L"RTX40MFG-UI.ini"); } catch (...) { return true; }
    if (path.empty()) return true;
    return GetPrivateProfileIntW(L"Overlay",L"MenuOnOutputFrames",1,path.c_str())!=0;
}
// menuout.1: DLSS-G's chain is created on the factory Streamline's proxy wraps, so our proxy goes there through
// Streamline's public calls only (base IID, then slUpgradeInterface); anything unexpected keeps the returned proxy.
// Not beside OptiScaler: its frame generation sits beneath Streamline's base.
void Skipped(unsigned reason,const wchar_t* text,const void* where=nullptr) noexcept {
    static std::array<std::atomic<uint32_t>,9> logged{};
    if (reason>=logged.size()||logged[reason].fetch_add(1,std::memory_order_relaxed)>=3) return;
    wchar_t module[160]{},line[400]{};
    if (where) ModuleAt(where,module,160);
    swprintf_s(line,L"MFG_PROXY_UI factory beneath Streamline skipped: %s%s%s; the menu stays on the game's frames",
        text,where?L" at ":L"",module);
    single_module::Log(line);
}
void UnderStreamline(REFIID iid,void** output,HMODULE manualInterposer=nullptr) noexcept {
    static const bool wanted=MenuOnOutputFrames();
    const HMODULE interposer=manualInterposer?manualInterposer:GetModuleHandleW(L"sl.interposer.dll");
    if (!output||!*output||!interposer||!single_module::OverlayAllowed()) return;
    const int version=Version(iid,factoryIids);
    if (!wanted) return Skipped(0,L"[Overlay] MenuOnOutputFrames=0");
    if (version<0) return Skipped(1,L"the interface asked for is no factory revision");
    if (optiscaler_host::Detected()) return Skipped(2,L"OptiScaler");
    if (native::InsideLoader()) return Skipped(3,L"loader lock");
    InternalScope internal;
    using UpgradeFn=int(*)(void**); // sl::Result slUpgradeInterface(void** baseInterface), eOk = 0
    const auto upgrade=reinterpret_cast<UpgradeFn>(GetProcAddress(interposer,"slUpgradeInterface"));
    if (!upgrade||!slots::ImageEntry(interposer,reinterpret_cast<void*>(upgrade)))
        return Skipped(4,L"slUpgradeInterface export",reinterpret_cast<void*>(upgrade));
    auto* returned=static_cast<IUnknown*>(*output);
    const bool pinned=native::PinInterface(returned,2);
    if (!pinned||!slots::ImageSlot(interposer,*reinterpret_cast<void***>(returned)))
        return Skipped(5,L"the factory returned is not Streamline's proxy",pinned?(*reinterpret_cast<void***>(returned))[0]:nullptr);
    ComPtr<IUnknown> wrapped;
    if (returned->QueryInterface(native::kStreamlineBase,reinterpret_cast<void**>(wrapped.GetAddressOf()))!=S_OK||!wrapped)
        return Skipped(6,L"Streamline's base query");
    // Manual upgrades carry no IID. The highest revision the interposer exposes
    // need not be the interface it originally received. Acquire that revision
    // from the base, never infer its vtable length from the upgraded object.
    if (manualInterposer) {
        ComPtr<IUnknown> revision,originalId,revisionId;
        if (!native::PinInterface(wrapped.Get(),2)
            ||wrapped->QueryInterface(iid,reinterpret_cast<void**>(revision.GetAddressOf()))!=S_OK||!revision
            ||!native::PinInterface(revision.Get(),2)
            ||wrapped.As(&originalId)!=S_OK||!originalId||revision.As(&revisionId)!=S_OK||revisionId.Get()!=originalId.Get())
            return Skipped(7,L"manual factory base revision");
        wrapped=std::move(revision);
    }
    // menuout.2: the base is whatever Streamline wraps; ours only forwards to it.
    void** const baseTable=*reinterpret_cast<void***>(wrapped.Get());
    if (!native::PinInterface(wrapped.Get(),factoryLast[version])||AlreadyWrapped(wrapped.Get(),factoryId))
        return Skipped(7,L"Streamline's base",baseTable);
    const bool systemBase=native::SystemDxgiObject(wrapped.Get(),factoryLast[version]);
    Capacity capacity(liveFactories); if(!capacity.held) return Skipped(8,L"factory capacity");
    // Streamline keeps the revision the game asked for as its base.
    ComPtr<IDXGIFactory> root;
    root.Attach(static_cast<IDXGIFactory*>(wrapped.Detach()));
    auto* lower=new(std::nothrow) FactoryProxy(std::move(root),static_cast<unsigned>(version));
    if (!lower) return;
    lower->streamlineBase=true;
    capacity.Transfer();
    IUnknown* const ours=static_cast<IDXGIFactory7*>(lower);
    void* upgraded=ours;
    const int result=upgrade(&upgraded);
    auto* proxy=static_cast<IUnknown*>(upgraded);
    ComPtr<IUnknown> base,typedBase;
    void* typed=nullptr;
    const bool placed=result==0&&proxy&&proxy!=ours&&native::PinInterface(proxy,2)
        &&slots::ImageSlot(interposer,*reinterpret_cast<void***>(proxy))
        &&proxy->QueryInterface(native::kStreamlineBase,reinterpret_cast<void**>(base.GetAddressOf()))==S_OK&&base.Get()==ours
        &&proxy->QueryInterface(iid,&typed)==S_OK&&typed
        &&(!manualInterposer||typed==proxy||(
            native::PinInterface(static_cast<IUnknown*>(typed),factoryLast[version])
            &&slots::ImageSlot(interposer,*reinterpret_cast<void***>(typed))
            &&static_cast<IUnknown*>(typed)->QueryInterface(native::kStreamlineBase,reinterpret_cast<void**>(typedBase.GetAddressOf()))==S_OK
            &&typedBase.Get()==ours));
    typedBase.Reset();
    base.Reset();
    if (!placed) {
        if (typed) static_cast<IUnknown*>(typed)->Release();
        if (proxy&&proxy!=ours) proxy->Release(); // drops its reference on ours
        lower->Release();
        static std::atomic<bool> refusedLogged{false};
        if (!refusedLogged.exchange(true)) {
            wchar_t line[160]{};
            swprintf_s(line,L"MFG_PROXY_UI factory beneath Streamline refused (slUpgradeInterface=%d); the menu stays on the game's frames",result);
            single_module::Log(line);
        }
        return;
    }
    proxy->Release(); // typed keeps the new proxy; the new proxy keeps ours
    lower->Release();
    *output=typed;
    returned->Release(); // The game's reference moves to the new Streamline proxy.
    static std::atomic<uint32_t> placedLogged{0};
    if (placedLogged.fetch_add(1,std::memory_order_relaxed)<4) {
        wchar_t module[160]{},line[320]{};
        ModuleAt(baseTable,module,160);
        swprintf_s(line,L"MFG_PROXY_UI factory beneath Streamline: Streamline's proxy now wraps ours (slUpgradeInterface) base=%s system=%u; nativeTableWrites=0",
            module,static_cast<unsigned>(systemBase));
        single_module::Log(line);
    }
}
}
HRESULT FactoryCall(FactoryFn original,REFIID iid,void** output) noexcept {
    ++calls; Creation creation;
    const HRESULT hr=original(iid,output);
    if (SUCCEEDED(hr)&&creation.outer) { UnderStreamline(iid,output); WrapFactory(iid,output); }
    else if (!creation.outer) ++skipped;
    return hr;
}
HRESULT FactoryCall(Factory2Fn original,UINT flags,REFIID iid,void** output) noexcept {
    ++calls; Creation creation;
    const HRESULT hr=original(flags,iid,output);
    if (SUCCEEDED(hr)&&creation.outer) { UnderStreamline(iid,output); WrapFactory(iid,output); }
    else if (!creation.outer) ++skipped;
    return hr;
}
void ReadStatus(MfgSingleModuleStatus& status) noexcept {
    status.factoryGatewayCalls=calls.load();
    status.factoryWrappersCreated=factories.load();
    status.swapchainWrappersCreated=chains.load();
    status.liveFactoryWrappers=liveFactories.load();
    status.liveSwapchainWrappers=liveChains.load();
    status.internalFactoryCallsSkipped=skipped.load();
}
HRESULT ParentFactoryCall(ParentFn original,IDXGIObject* object,REFIID iid,void** output) noexcept {
    Creation creation;
    const HRESULT hr=original(object,iid,output);
    if (SUCCEEDED(hr)&&creation.outer) WrapFactory(iid,output);
    return hr;
}
HRESULT D3D11ChainCall(PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN original,void* caller,IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE type,HMODULE software,UINT flags,const D3D_FEATURE_LEVEL* levels,UINT count,UINT sdk,
    const DXGI_SWAP_CHAIN_DESC* desc,IDXGISwapChain** chain,ID3D11Device** device,D3D_FEATURE_LEVEL* level,
    ID3D11DeviceContext** context) noexcept {
    Creation creation;
    HRESULT hr=E_FAIL;
    bool created=false;
    // V1.8 SceneFeed: when the DirectX 12 bridge may take the game's chain, the device is created first and the chain
    // after it: by the bridge, or, refused, on the device's own factory as this call would have made it.
    if (creation.outer&&desc&&chain&&!native::InsideLoader()&&scene_feed::live::WouldBridgeD3D11()) {
        ComPtr<ID3D11Device> made; ComPtr<ID3D11DeviceContext> madeContext; D3D_FEATURE_LEVEL madeLevel{};
        if (SUCCEEDED(original(adapter,type,software,flags,levels,count,sdk,nullptr,nullptr,&made,&madeLevel,&madeContext))&&made) {
            const DXGI_SWAP_CHAIN_DESC1 d1{desc->BufferDesc.Width,desc->BufferDesc.Height,desc->BufferDesc.Format,FALSE,desc->SampleDesc,
                desc->BufferUsage,desc->BufferCount,DXGI_SCALING_STRETCH,desc->SwapEffect,DXGI_ALPHA_MODE_UNSPECIFIED,desc->Flags};
            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC f{desc->BufferDesc.RefreshRate,desc->BufferDesc.ScanlineOrdering,desc->BufferDesc.Scaling,desc->Windowed};
            IDXGISwapChain* made11=nullptr;
            HRESULT chainHr=E_FAIL;
            const bool bridged=scene_feed::live::CreateD3D11(nullptr,made.Get(),desc->OutputWindow,d1,&f,&made11,chainHr)&&made11;
            if (!bridged) {
                InternalScope internal;
                ComPtr<IDXGIDevice> dxgiDevice; ComPtr<IDXGIAdapter> parentAdapter; ComPtr<IDXGIFactory> factory;
                DXGI_SWAP_CHAIN_DESC copy=*desc;
                made11=nullptr;
                chainHr=SUCCEEDED(made.As(&dxgiDevice))&&SUCCEEDED(dxgiDevice->GetAdapter(&parentAdapter))&&parentAdapter
                    &&SUCCEEDED(parentAdapter->GetParent(IID_PPV_ARGS(&factory)))&&factory
                    ?factory->CreateSwapChain(made.Get(),&copy,&made11):E_FAIL;
            }
            if (SUCCEEDED(chainHr)&&made11) {
                *chain=made11;
                if (device) *device=made.Detach();
                if (level) *level=madeLevel;
                if (context) *context=madeContext.Detach();
                if (bridged) { gDxgiHooked.store(true); return S_OK; }   // the bridge's chain is the game's, as it is
                hr=chainHr; created=true;
            } else if (made11) made11->Release();
        }
    }
    if (!created) hr=original(adapter,type,software,flags,levels,count,sdk,desc,chain,device,level,context);
    if (FAILED(hr)||!creation.outer||!chain||!*chain) return hr;
    const DWORD error=GetLastError();
    LogSwapchainCreation("D3D11CreateDeviceAndSwapChain",caller,nullptr,hr,*chain,true);
    // The device as the application holds it; when it asked for none, the one the swapchain reports.
    ComPtr<ID3D11Device> reported;
    IUnknown* creator=device&&*device?static_cast<IUnknown*>(*device):nullptr;
    if (!creator&&!native::InsideLoader()) {
        InternalScope internal;
        if (native::PinInterface(*chain,2)&&SUCCEEDED((*chain)->GetDevice(IID_PPV_ARGS(&reported)))&&reported)
            creator=reported.Get();
    }
    const wchar_t* step=!creator?L"device":native::InsideLoader()?L"loader_lock":liveChains.load()>=64?L"capacity"
        :DeviceApi(creator)!=CreationApi::eD3D11?L"device_api":nullptr;
    if (!step) {
        IDXGISwapChain* const returned=*chain;
        WrapD3D11Swapchain(chain,creator,nullptr); // its own refusals log their step (dx11::CreateSession)
        if (*chain!=returned) {
            gDxgiHooked.store(true);
            install::D3D11Ready();
            // The chain's parent becomes the menu's factory proxy: a chain the game creates again from GetParent
            // (an MSAA or fullscreen change) keeps the menu. If that factory is not wrapped, GetParent stays native.
            auto* proxy=static_cast<SwapchainProxy*>(*chain);
            void* factory=nullptr;
            {
                InternalScope internal;
                if (FAILED(proxy->original->GetParent(__uuidof(IDXGIFactory),&factory))) factory=nullptr;
            }
            void* const native=factory;
            if (factory) WrapFactory(__uuidof(IDXGIFactory),&factory);
            if (factory&&factory!=native) proxy->parent.Attach(static_cast<IDXGIFactory7*>(factory));
            else if (factory) static_cast<IUnknown*>(factory)->Release();
        }
    } else {
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1,std::memory_order_relaxed)<3) {
            wchar_t line[160]{};
            swprintf_s(line,L"MFG_PROXY_UI D3D11CreateDeviceAndSwapChain swap chain left unwrapped (step=%ls)",step);
            single_module::Log(line);
        }
    }
    SetLastError(error);
    return hr;
}
bool Owned(IUnknown* object) noexcept {
    if (!object||!native::PinInterface(object,2)) return false;
    InternalScope internal;
    return AlreadyWrapped(object,factoryId)||AlreadyWrapped(object,chainId);
}
void Describe(IUnknown* object,wchar_t* text,size_t count) noexcept {
    if (!object) { swprintf_s(text,count,L"null"); return; }
    if (native::InsideLoader()) { swprintf_s(text,count,L"%p (loader lock)",static_cast<void*>(object)); return; }
    // The pin checks the table and its first entries before any call.
    if (!native::PinInterface(object,2)) { swprintf_s(text,count,L"%p unreadable-table",static_cast<void*>(object)); return; }
    InternalScope internal;
    const bool ours=AlreadyWrapped(object,factoryId)||AlreadyWrapped(object,chainId);
    struct Kind { IID iid; const char* name; };
    static const Kind kinds[]={{__uuidof(IDXGIFactory),"factory"},{__uuidof(IDXGISwapChain),"swapchain"},
        {__uuidof(ID3D12Device),"d3d12-device"},{__uuidof(ID3D12CommandQueue),"d3d12-queue"},{__uuidof(IDXGIAdapter),"adapter"}};
    const char* kind="other";
    for (const auto& candidate:kinds) {
        void* typed=nullptr;
        const HRESULT hr=object->QueryInterface(candidate.iid,&typed);
        if (typed) static_cast<IUnknown*>(typed)->Release();
        if (hr==S_OK&&typed) { kind=candidate.name; break; }
    }
    wchar_t table[160]{};
    ModuleAt((*reinterpret_cast<void***>(object))[0],table,160);
    swprintf_s(text,count,L"%p %hs ours=%u queryInterface=%s",static_cast<void*>(object),kind,static_cast<unsigned>(ours),table);
}
static bool WrapManualUpgrade(void** output,HMODULE interposer) noexcept {
    if (!output||!*output||gInsideOverlay) return false;
    auto* upgraded=static_cast<IUnknown*>(*output);
    if (!native::PinInterface(upgraded,2)||Owned(upgraded)) return false;
    {
        // A D3D12 swapchain reports its device, never its presentation queue,
        // and the renderer needs that queue. Leave upgraded swapchains alone;
        // Streamline's manual-hooking flow upgrades the factory first.
        InternalScope internal;
        ComPtr<IDXGISwapChain> chain;
        if (SUCCEEDED(upgraded->QueryInterface(IID_PPV_ARGS(&chain)))&&chain) {
            static std::atomic_flag logged=ATOMIC_FLAG_INIT;
            if (!logged.test_and_set())
                single_module::Log(L"MFG_PROXY_UI upgraded swapchain left unwrapped: its presentation queue is not discoverable");
            return false;
        }
    }
    // The application keeps using its pointer at whatever revision it holds,
    // so the proxy's root is the highest revision the upgraded factory has.
    for (int version=7;version>=0;--version) {
        void* typed=nullptr;
        {
            InternalScope internal;
            if (upgraded->QueryInterface(factoryIids[version],&typed)!=S_OK||!typed) {
                if (typed) static_cast<IUnknown*>(typed)->Release();
                continue;
            }
        }
        // The First Descendant upgrades an existing factory. Its application
        // Present surrounds an entire DLSS-G batch. Observe each native output
        // beneath Streamline just as FactoryCall does. The existing placement
        // checks and InternalScope also apply to the nested public upgrade.
        const auto gpu=ampere_provider_arch::Read();
        void* wrapped=typed;
        if (interposer&&!creationDepth&&gpu.armed
            &&ampere_provider_arch::IsAmpereRtx(gpu.gpuArchitecture,gpu.gpuImplementation)
            &&(!ampere_flip_metering::Configured()||ampere_flip_metering::OptIn()))
            UnderStreamline(factoryIids[version],&wrapped,interposer);
        // UnderStreamline can replace and release the temporary QI reference.
        // Keep the game's original until the outer proxy is ready too.
        void* const staged=wrapped;
        WrapFactory(factoryIids[version],&wrapped);
        if (wrapped==staged) { static_cast<IUnknown*>(staged)->Release(); return false; }
        *output=wrapped;
        upgraded->Release(); // The application's reference moves to the proxy.
        return true;
    }
    return false;
}
bool WrapUpgraded(void** output) noexcept {
    if (native::InsideLoader()) return false;
    return WrapManualUpgrade(output,GetModuleHandleW(L"sl.interposer.dll"));
}
}

namespace scene_feed::live_host {
using Microsoft::WRL::ComPtr;
namespace proxy=single_overlay::proxy;
HRESULT CreatePresentChain(IDXGIFactory2* factory,IUnknown* queue,HWND window,const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen,IDXGISwapChain1** chain) noexcept {
    if (!factory||!queue||!chain) return E_INVALIDARG;
    *chain=nullptr;
    return proxy::ScenePresentChain(factory,queue,window,desc,fullscreen,chain);
}
HRESULT CreateHiddenChain(IDXGIFactory2* factory,IUnknown* device,HWND hidden,const DXGI_SWAP_CHAIN_DESC1& desc,
    IDXGISwapChain1** chain) noexcept {
    if (!factory||!device||!hidden||!chain) return E_INVALIDARG;
    *chain=nullptr;
    single_overlay::InternalScope internal;   // beneath every layer of the mod: no menu, no census, no bridge
    return factory->CreateSwapChainForHwnd(device,hidden,&desc,nullptr,nullptr,chain);
}
}

namespace single_overlay::dx12 {
using Microsoft::WRL::ComPtr;
bool AttachProviderSwapchain(IDXGISwapChain* chain, ID3D12CommandQueue* queue,
    HMODULE provider, uint64_t generation, IDXGISwapChain** output) noexcept
{
    if (!output) return false;
    *output = nullptr;
    if (!chain || !queue || !provider || !generation || native::InsideLoader()) return false;
    proxy::Capacity capacity(proxy::liveChains);
    if (!capacity.held) return false;
    InternalScope internal;
    // Only the verified provider's own swapchain can take this route.
    if (!native::PinInterface(chain, 2)) return false;
    ComPtr<IDXGISwapChain3> version3;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&version3)))
        || !native::PinInterface(version3.Get(), 39)
        || !slots::ImageSlot(provider, *reinterpret_cast<void***>(version3.Get()))
        || !slots::ImageEntry(provider, (*reinterpret_cast<void***>(version3.Get()))[8])) return false;
    // OptiScaler mode keeps the provider wrapper for XeSS present preparation
    // (input fixes and UI composition) but creates no menu session or input hooks.
    const bool menu = single_module::OverlayAllowed();
    if (menu && !install::PrepareInput()) return false;
    auto* session = menu ? CreateSession(version3.Get(), queue, provider) : nullptr;
    if (menu && !session) return false;
    ComPtr<IDXGISwapChain> base = version3;
    auto* wrapper = new(std::nothrow) proxy::SwapchainProxy(std::move(base), nullptr, session, 3);
    if (!wrapper) { DestroySession(session); return false; }
    wrapper->providerGeneration = generation;
    wrapper->providerChain = chain;
    capacity.Transfer();
    *output = wrapper;
    single_module::Log(L"MFG_PROXY_UI XeSS provider swapchain attached with exact generation and queue");
    return true;
}
const char* AttachOutputSwapchain(IDXGISwapChain1** chain, IUnknown* queue, HWND window, uint64_t generation,
    IDXGISwapChain** keep) noexcept
{
    if (keep) *keep = nullptr;
    if (!chain || !*chain || !queue || !generation || !keep) return "arguments";
    if (!OutputSwapchainWanted()) return "ui_mode";
    if (native::InsideLoader()) return "loader_lock";
    // The factory route wraps what the game's creation returns:
    // one menu per window, never this chain as well. XeMFG
    // standalone's takeover runs inside the factory route, and its game chain
    // gets no menu (WrapHostSwapchain), so the menu goes here.
#if MFG_UNLOCK_XESS
    if (proxy::swapchainCreations && !xess_d3d12::InsideTakeover()) return "factory_route";
#else
    if (proxy::swapchainCreations) return "factory_route";
#endif
    if (WindowSession(window)) return "window_session";
    proxy::Capacity capacity(proxy::liveChains);
    if (!capacity.held) return "capacity";
    InternalScope internal;
    ComPtr<IDXGISwapChain3> version3;
    if (!native::PinInterface(*chain, 2) || proxy::AlreadyWrapped(*chain, proxy::chainId)
        || FAILED((*chain)->QueryInterface(IID_PPV_ARGS(&version3)))
        || !native::PinInterface(version3.Get(), proxy::chainLast[3])) return "swapchain_interface";
    if (!install::PrepareInput()) return "input_unavailable";
    // Device, queue and LUID identity as for every session.
    auto* session = CreateSession(version3.Get(), queue, nullptr, true);
    if (!session) return "session_refused";
    ComPtr<IDXGISwapChain> base = version3;
    auto* wrapper = new(std::nothrow) proxy::SwapchainProxy(std::move(base), nullptr, session, 3);
    if (!wrapper) { DestroySession(session); return "allocation"; }
    wrapper->providerGeneration = generation;
    wrapper->outputLayer = true;
    capacity.Transfer();
    auto* created = *chain;
    *chain = wrapper; // XeFG's reference moves to the proxy.
    created->Release();
    wrapper->AddRef();
    *keep = wrapper;
    single_module::Log(L"MFG_PROXY_UI XeFG output swapchain attached (OptiScaler host route) with exact generation and queue");
    return nullptr;
}
StreamlineLayer StreamlineLayerOf(IUnknown* chain) noexcept
{
    if (!chain) return StreamlineLayer::None;
    ComPtr<IUnknown> base, owned;
    const HRESULT result = chain->QueryInterface(native::kStreamlineBase, reinterpret_cast<void**>(base.GetAddressOf()));
    if (result == E_NOINTERFACE && !base) return StreamlineLayer::None;
    if (result != S_OK || !base
        || !native::PinInterface(base.Get(), 2)
        || base->QueryInterface(proxy::chainId, reinterpret_cast<void**>(owned.GetAddressOf())) != S_OK || !owned
        || !static_cast<proxy::SwapchainProxy*>(owned.Get())->streamlineBase)
        return StreamlineLayer::Application;
    return StreamlineLayer::AboveOurBase;
}
bool RetireOutputSwapchain(IDXGISwapChain* chain, uint64_t generation) noexcept
{
    if (!chain || !generation) return false;
    ComPtr<IUnknown> owned;
    if (chain->QueryInterface(proxy::chainId, reinterpret_cast<void**>(owned.GetAddressOf())) != S_OK || !owned) return false;
    return static_cast<proxy::SwapchainProxy*>(owned.Get())->RetireRenderer(generation);
}
bool DetachProviderSwapchain(IDXGISwapChain* chain, uint64_t generation) noexcept
{
    if (!chain || !generation) return false;
    ComPtr<IUnknown> owned;
    if (chain->QueryInterface(proxy::chainId, reinterpret_cast<void**>(owned.GetAddressOf())) != S_OK || !owned) return false;
    return static_cast<proxy::SwapchainProxy*>(owned.Get())->RetireProvider(generation);
}
}
