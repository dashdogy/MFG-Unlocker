// The factory belongs to this fixture. No system DXGI methods or live game.
// Use overlay_slots.h's test implementation of Fault(point) in this standalone
// translation unit. The factory's image ownership checks do not call it.
#define MFG_UNLOCK_OVERLAY_TEST_FAULTS 1
#include "scene_feed/opti_factory.h"
#include <dxgi1_2.h>
#include <cstdio>
#include <cstdint>

namespace
{
using namespace scene_feed::opti_factory;
unsigned legacyCalls, windowCalls, wrapped;
bool application = true, outer = true, independent = true, d3d11Only = true;
using Legacy = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using Window = HRESULT (STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
Method<Legacy,10> legacy;
Method<Window,15> windowed;

__declspec(noinline) HRESULT STDMETHODCALLTYPE Create(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** chain)
{
    ++legacyCalls;
    if (!d || !chain || d->BufferCount != 2) return E_INVALIDARG;
    *chain = reinterpret_cast<IDXGISwapChain*>(d);
    return S_OK;
}
__declspec(noinline) HRESULT STDMETHODCALLTYPE CreateFixtureChainForHwnd(IDXGIFactory2*, IUnknown*, HWND h, const DXGI_SWAP_CHAIN_DESC1* d,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1** chain)
{
    ++windowCalls;
    if (!d || !h || !chain || d->BufferCount != 3) return E_FAIL;
    *chain = reinterpret_cast<IDXGISwapChain1*>(h);
    return S_OK;
}
HRESULT STDMETHODCALLTYPE Observed(IDXGIFactory* f, IUnknown* device, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out)
{
    HRESULT hr = legacy.Original()(f,device,d,out);
    if (SUCCEEDED(hr) && Direct(outer,application,independent,d3d11Only,legacy.Matches(*reinterpret_cast<void***>(f)))) ++wrapped;
    return hr;
}
HRESULT STDMETHODCALLTYPE ObservedWindow(IDXGIFactory2* f,IUnknown* device,HWND h,const DXGI_SWAP_CHAIN_DESC1* d,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* full,IDXGIOutput* monitor,IDXGISwapChain1** out)
{
    HRESULT hr = windowed.Original()(f,device,h,d,full,monitor,out);
    if (SUCCEEDED(hr) && Direct(outer,application,independent,d3d11Only,windowed.Matches(*reinterpret_cast<void***>(f)))) ++wrapped;
    return hr;
}
void* fixtureMethods[16]{};
void* other[16]{};
#define CHECK(x) do { if (!(x)) {std::printf("opti factory line %d: %s\n",__LINE__,#x);return 1;} } while (false)
}

int main()
{
    fixtureMethods[10] = other[10] = reinterpret_cast<void*>(&Create);
    fixtureMethods[15] = reinterpret_cast<void*>(&CreateFixtureChainForHwnd);
    void** object = fixtureMethods;
    auto* factory = reinterpret_cast<IDXGIFactory2*>(&object);
    auto* hwnd = reinterpret_cast<HWND>(&fixtureMethods);
    HMODULE host = GetModuleHandleW(nullptr);
    DXGI_SWAP_CHAIN_DESC d{};
    d.BufferCount = 2;
    DXGI_SWAP_CHAIN_DESC1 d1{};
    d1.BufferCount = 3;
    IDXGISwapChain* chain = nullptr;
    IDXGISwapChain1* chain1 = nullptr;
    void* stack[16]{};
    stack[10] = fixtureMethods[10];
    CHECK(!legacy.Observe(GetModuleHandleW(L"ntdll.dll"),fixtureMethods,&Observed));
    CHECK(!legacy.Observe(host,stack,&Observed));
    CHECK(legacy.Observe(host,fixtureMethods,&Observed));
    CHECK(legacy.Observe(host,fixtureMethods,&Observed));
    CHECK(!legacy.Observe(host,other,&Observed));
    CHECK(windowed.Observe(host,fixtureMethods,&ObservedWindow));
    CHECK(factory->CreateSwapChain(nullptr,&d,&chain)==S_OK && chain==reinterpret_cast<IDXGISwapChain*>(&d));
    CHECK(factory->CreateSwapChainForHwnd(nullptr,hwnd,&d1,nullptr,nullptr,&chain1)==S_OK
        && chain1==reinterpret_cast<IDXGISwapChain1*>(hwnd));
    CHECK(wrapped==2 && legacyCalls==1 && windowCalls==1);
    CHECK(factory->CreateSwapChain(nullptr,nullptr,&chain)==E_INVALIDARG);
    CHECK(factory->CreateSwapChainForHwnd(nullptr,nullptr,&d1,nullptr,nullptr,&chain1)==E_FAIL);
    for (bool* guard : {&outer,&application,&independent,&d3d11Only}) {
        *guard=false;
        CHECK(factory->CreateSwapChain(nullptr,&d,&chain)==S_OK);
        *guard=true;
    }
    object=other;
    CHECK(factory->CreateSwapChain(nullptr,&d,&chain)==S_OK);
    CHECK(wrapped==2 && legacyCalls==7 && windowCalls==2);
    CHECK(fixtureMethods[10]==reinterpret_cast<void*>(&Create) && fixtureMethods[15]==reinterpret_cast<void*>(&CreateFixtureChainForHwnd));
    std::puts("OptiScaler direct parent factory legacy/HWND, exact forwarding, nested and foreign refusals passed");
    return 0;
}
