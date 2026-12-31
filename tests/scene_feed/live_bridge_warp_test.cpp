// SceneFeed live: the DirectX 11 bridge between a real DirectX 11 device and a real DirectX 12 device (both WARP), so
// its shared texture, its shared fence and its copies really run. Everything outside live_bridge.cpp is a stub here:
// the menu's DXGI layer creates plain swap chains, the observer captures nothing, and there is no seat.
//
// A window that is never shown, a DISCARD R8G8B8A8_UNORM chain through bridge::Create; the back buffer is cleared to
// a known colour and presented, and the presentation chain's buffer is read back on the bridge's own device and queue.
// Then the same after ResizeTarget and ResizeBuffers(0, 0), emulated fullscreen and back, the interfaces the chain
// answers for, the one-bridge rule, and the final release.
//
// Then Request::outputAtWindow, each case with a bridge and a frameless window of its own. A window larger than the
// back buffer: the presentation chain has the window's size and shows the game's image stretched over it, the game
// still sees its own size, and the bridge hands the image over at that size from inside the presentation chain's
// Present (an object of the test's sits in front of that chain to ask). The presentation chain then follows a
// ResizeBuffers of the game's, a window resized without one, and emulated fullscreen. A window no larger than the
// back buffer: everything is as without the request.
//
// Then how many frames may wait (bridgequeue.1): whose limit the bridge goes by, and that a present waits for the frame
// that many presents back. The bridge's queue is stopped on a fence of the test's for it. Once with the wait asked for
// from inside the presentation chain's Present, as the feed does, and once without.
//
// Before those, a back buffer the game writes from compute shaders (Frostbite, usage 0x430): it takes an unordered
// access view, also after a ResizeBuffers, and what is written through the view is what is presented.
//
// Last, behind a stand-in for the DLSS-G seat (urpdirect.1): the draw with which Unity's Universal pipeline stretches its
// scaled camera image over the back buffer gets a view of the handler's image to read, in the format of the game's own
// view; every draw that is not that one is left alone.
//
// Exit codes: 0 passed, 77 skipped (WARP does not share between the two APIs on this machine), 1 failed.
#include "scene_feed/live_bridge.h"
#include "scene_feed/live_d3d11.h"
#include "scene_feed/live_host.h"
#include "scene_feed/output_gamma.h"
#include "scene_feed/seat_dlssg.h"
#include "scene_feed/window_size.h"
#include "single_module.h"
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <new>
#include <thread>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
#ifdef MFG_OWNER_TEST
static HWND testHidden=nullptr;
#endif
namespace bridge = scene_feed::bridge;

namespace
{
// What the bridge presents through. Not owned: the bridge's own reference keeps it alive.
IDXGISwapChain1* gPresentChain = nullptr;
int gAttaches = 0, gDetaches = 0, gCaptures = 0, gEndFrames = 0;
uint32_t gObserverWidth = 0, gObserverHeight = 0;
// What the observer's stub reports as the frame's jitter: the bridge has to carry it across as it is.
float gJitterX = 0.0f, gJitterY = 0.0f;
bool gJittered = false, gJitterMixed = false;
// And the game's own upscaler call it took (dlss11input.1; game_inputs::Runtime, 0: none).
uint32_t gGameInput = 0;
// sharedread.1: a depth texture of the observer's, and the feed that reads it on the bridge's queue, not before gGate has let it.
scene_feed::SharedTexture gDepth;
struct Reader
{
    ComPtr<ID3D12Fence> gate, done;
    ComPtr<ID3D12Resource> read[2];
    ComPtr<ID3D12CommandAllocator> allocators[2];
    ComPtr<ID3D12GraphicsCommandList> lists[2];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    int next = -1;                               // -1: nobody reads
    bool failed = false;
};
Reader gReader;
// The scaling draw (urpdirect.1): the one target of the game's the observer has seen reach the screen, and whether it
// missed the last present.
ID3D11Texture2D* gIntermediate = nullptr;
bool gScaleLost = false;
// Seat::eDlssg is played by plain DirectX 12 on the bridge's own device while gSeat is on.
bool gSeat = false;
ID3D12Device* gSeatDevice = nullptr;

// The outputAtWindow cases put a PresentProbe between the bridge and the presentation chain. What it saw at the
// last Present of that chain:
bool gProbe = false;
struct Probed
{
    int presents = 0;
    UINT index = 0;                              // the buffer being presented
    bool captured = false, coloured = false;     // what bridge::Capture and bridge::Color answered
    scene_feed::live::SceneCapture scene{};
    scene_feed::live::SceneColor color{};
    D3D12_RESOURCE_DESC colorDesc{};             // of color.texture, read while it was valid
};
Probed gProbed;

// The presentation chain as the bridge holds it: the real chain behind an object whose Present first asks the
// bridge what a feed asks it, from where a feed asks (inside the presentation chain's Present).
class PresentProbe final : public IDXGISwapChain4
{
public:
    explicit PresentProbe(IDXGISwapChain4* real) noexcept : real_(real) {}

    // ---- IUnknown
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --refs_;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDXGIObject) || iid == __uuidof(IDXGIDeviceSubObject)
            || iid == __uuidof(IDXGISwapChain) || iid == __uuidof(IDXGISwapChain1) || iid == __uuidof(IDXGISwapChain2)
            || iid == __uuidof(IDXGISwapChain3) || iid == __uuidof(IDXGISwapChain4)) {
            *object = static_cast<IDXGISwapChain4*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    // ---- IDXGIObject, IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override { return real_->SetPrivateData(name, size, data); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* unknown) override { return real_->SetPrivateDataInterface(name, unknown); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override { return real_->GetPrivateData(name, size, data); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID iid, void** parent) override { return real_->GetParent(iid, parent); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** device) override { return real_->GetDevice(iid, device); }

    // ---- IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override
    {
        Ask();
        const HRESULT hr = real_->Present(sync, flags);
        // As the feed does after the seat's chain presented (live::AfterPresent).
        bridge::HoldQueue(hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT buffer, REFIID iid, void** surface) override { return real_->GetBuffer(buffer, iid, surface); }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override { return real_->SetFullscreenState(fullscreen, target); }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override { return real_->GetFullscreenState(fullscreen, target); }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override { return real_->GetDesc(desc); }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override
    {
        return real_->ResizeBuffers(count, width, height, format, flags);
    }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* mode) override { return real_->ResizeTarget(mode); }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** output) override { return real_->GetContainingOutput(output); }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* statistics) override { return real_->GetFrameStatistics(statistics); }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override { return real_->GetLastPresentCount(count); }

    // ---- IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override { return real_->GetDesc1(desc); }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override { return real_->GetFullscreenDesc(desc); }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override { return real_->GetHwnd(window); }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID iid, void** unknown) override { return real_->GetCoreWindow(iid, unknown); }
    HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) override
    {
        Ask();
        return real_->Present1(sync, flags, parameters);
    }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return real_->IsTemporaryMonoSupported(); }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override { return real_->GetRestrictToOutput(output); }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* colour) override { return real_->SetBackgroundColor(colour); }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* colour) override { return real_->GetBackgroundColor(colour); }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override { return real_->SetRotation(rotation); }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override { return real_->GetRotation(rotation); }

    // ---- IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override { return real_->SetSourceSize(width, height); }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override { return real_->GetSourceSize(width, height); }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override { return real_->SetMaximumFrameLatency(latency); }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override { return real_->GetMaximumFrameLatency(latency); }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return real_->GetFrameLatencyWaitableObject(); }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override { return real_->SetMatrixTransform(matrix); }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override { return real_->GetMatrixTransform(matrix); }

    // ---- IDXGISwapChain3
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return real_->GetCurrentBackBufferIndex(); }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE space, UINT* support) override { return real_->CheckColorSpaceSupport(space, support); }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE space) override { return real_->SetColorSpace1(space); }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* masks,
        IUnknown* const* queues) override
    {
        return real_->ResizeBuffers1(count, width, height, format, flags, masks, queues);
    }

    // ---- IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* data) override { return real_->SetHDRMetaData(type, size, data); }

private:
    ~PresentProbe() = default;

    void Ask() noexcept
    {
        ++gProbed.presents;
        gProbed.index = real_->GetCurrentBackBufferIndex();
        gProbed.captured = bridge::Capture(gProbed.scene);
        gProbed.coloured = bridge::Color(gProbed.color);
        gProbed.colorDesc = gProbed.coloured && gProbed.color.texture ? gProbed.color.texture->GetDesc() : D3D12_RESOURCE_DESC{};
        if (gReader.next >= 0 && gReader.next < 2) Read(gReader.next++);
    }
    // As the feed: its list on the queue, then word that it is there.
    void Read(int index) noexcept
    {
        ID3D12GraphicsCommandList* const list = gReader.lists[index].Get();
        ID3D12Resource* const depth = gProbed.scene.depth;
        if (!depth || FAILED(gReader.allocators[index]->Reset()) || FAILED(list->Reset(gReader.allocators[index].Get(), nullptr))) {
            gReader.failed = true;
            return;
        }
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = depth;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = gReader.read[index].Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = gReader.footprint;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        ID3D12CommandList* const lists[] = {list};
        gReader.failed = gReader.failed || FAILED(list->Close()) || (!index && FAILED(bridge::Queue()->Wait(gReader.gate.Get(), 1)));
        bridge::Queue()->ExecuteCommandLists(1, lists);
        bridge::ReadDone();
        gReader.failed = gReader.failed || FAILED(bridge::Queue()->Signal(gReader.done.Get(), UINT64(index) + 1));
    }

    ComPtr<IDXGISwapChain4> real_;
    ULONG refs_ = 1;
};
}

// ---------------------------------------------------------------- stubs for everything outside live_bridge.cpp
namespace single_module
{
void Log(const wchar_t* text) noexcept { std::printf("%ls\n", text); }
// hostgamma.2: none for dxgi.dll, as beside an OptiScaler of that name, which answers the load with itself (Titanfall 2, RX 6700,
// 27 Dec 2026: "NOT answered for in full (no dxgi.dll)", and the game crashed as before).
HMODULE LoadSystemModule(const wchar_t* basename) noexcept
{
    return _wcsicmp(basename, L"dxgi.dll") ? LoadLibraryExW(basename, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) : nullptr;
}
}

namespace scene_feed::live_host
{
HRESULT CreatePresentChain(IDXGIFactory2* factory, IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGISwapChain1** chain) noexcept
{
    const HRESULT hr = factory->CreateSwapChainForHwnd(queue, window, &desc, fullscreen, nullptr, chain);
    gPresentChain = SUCCEEDED(hr) ? *chain : nullptr;
    if (FAILED(hr) || !gProbe) return hr;
    // The bridge gets the probe. The test keeps looking at the real chain, which the probe keeps alive.
    ComPtr<IDXGISwapChain4> real;
    PresentProbe* probe = nullptr;
    if (SUCCEEDED((*chain)->QueryInterface(IID_PPV_ARGS(&real))) && real) probe = new (std::nothrow) PresentProbe(real.Get());
    (*chain)->Release();
    *chain = probe;
    if (!probe) gPresentChain = nullptr;
    return probe ? S_OK : E_NOINTERFACE;
}
HRESULT CreateHiddenChain(IDXGIFactory2* factory, IUnknown* device, HWND hidden, const DXGI_SWAP_CHAIN_DESC1& desc,
    IDXGISwapChain1** chain) noexcept
{
#ifdef MFG_OWNER_TEST
    testHidden=hidden;
    std::printf("created hidden hwnd=%p thread=%lu\n",static_cast<void*>(hidden),GetWindowThreadProcessId(hidden,nullptr));
#endif
    return factory->CreateSwapChainForHwnd(device, hidden, &desc, nullptr, nullptr, chain);
}
}

namespace scene_feed::live11
{
bool Attach(ID3D11Device*, ID3D11DeviceContext*, uint32_t width, uint32_t height) noexcept
{
    ++gAttaches;
    gObserverWidth = width;
    gObserverHeight = height;
    return true;
}
void Detach() noexcept { ++gDetaches; }
void Resized(uint32_t width, uint32_t height) noexcept
{
    gObserverWidth = width;
    gObserverHeight = height;
}
bool Attached() noexcept { return gAttaches > gDetaches; }
bool CaptureFrame(Capture& out) noexcept
{
    out = Capture{};
    out.jitterX = gJitterX;
    out.jitterY = gJitterY;
    out.jittered = gJittered;
    out.jitterMixed = gJitterMixed;
    out.depth = gDepth;
    out.depthFresh = gDepth.handle != nullptr;
    if (gGameInput) {
        out.gameInput = gGameInput;
        out.gameScaleX = -320.0f;
        out.gameScaleY = 180.0f;
        out.jitterDeclared = out.gameReset = true;
    }
    ++gCaptures;
    return true;
}
void EndFrame() noexcept { ++gEndFrames; }
void Describe(char* text, size_t count) noexcept { std::snprintf(text, count, "observer stub"); }
// The scene event's (this test has no seat, so no scene event goes past the seat check).
bool LastColourTarget(ColourTarget& out) noexcept
{
    out = ColourTarget{};
    return false;
}
bool OpenRedirect(ID3D11Texture2D*, ID3D11Texture2D*, ID3D11Texture2D*) noexcept { return false; }
void CloseRedirect() noexcept {}
// The TAA event (alpha.29): the bridge hands the observer its handler; this test never runs one.
void SetTaaHandler(TaaHandler) noexcept {}
void NoteTaaMiss(const char*) noexcept {}
void PresentedTexture(ID3D11Texture2D*,Capture* present) noexcept
{
    if (present) present->scaleLost = gScaleLost;
}
bool ScaleIntermediate(ID3D11Texture2D* output, ID3D11Texture2D* back) noexcept { return output && back && output == gIntermediate; }
}

// Never reached with Seat::eNone. The bridge keeps the device a seat was started on for the process.
namespace scene_feed::seat_dlssg
{
bool Start(ID3D12Device* device, bool, const char*& why) noexcept
{
    why = "test_stub";
    if (!gSeat) return false;
    gSeatDevice = device;
    return true;
}
bool Started() noexcept { return gSeatDevice != nullptr; }
ID3D12Device* Device() noexcept { return gSeatDevice; }
HRESULT CreateQueue(const D3D12_COMMAND_QUEUE_DESC& desc, ID3D12CommandQueue** native) noexcept
{
    if (!native) return E_POINTER;
    *native = nullptr;
    return gSeatDevice ? gSeatDevice->CreateCommandQueue(&desc, IID_PPV_ARGS(native)) : E_NOTIMPL;
}
}

namespace
{
constexpr UINT kWidth = 640, kHeight = 360, kResizedWidth = 800, kResizedHeight = 450;
constexpr DWORD kGpuWaitMs = 20000;
constexpr wchar_t kWindowClass[] = L"SceneFeedBridgeWarpTestWindow";

int Fail(const char* what)
{
    std::printf("FAILED: %s\n", what);
    return 1;
}
int Skip(const char* what)
{
    std::printf("SKIPPED: %s\n", what);
    return 77;
}

// The presentation chain's buffer `index`, copied out on the bridge's own device and queue: the copy runs after
// everything the bridge submitted for the frame. `pixels` is `width` x `height` texels of four bytes, rows from the
// top.
bool ReadPresented(UINT index, std::vector<uint8_t>& pixels, UINT& width, UINT& height, const char*& what)
{
    ID3D12Device* const device = bridge::Device();
    ID3D12CommandQueue* const queue = bridge::Queue();
    if (!device || !queue || !gPresentChain) { what = "no bridge device, queue or presentation chain"; return false; }
    ComPtr<ID3D12Resource> buffer, readback;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(gPresentChain->GetBuffer(index, IID_PPV_ARGS(&buffer))) || !buffer) { what = "the presentation chain's GetBuffer"; return false; }
    const D3D12_RESOURCE_DESC desc = buffer->GetDesc();
    if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) { what = "the presentation chain is not R8G8B8A8_UNORM"; return false; }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = bytes;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&readback)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        what = "the readback's DirectX 12 objects";
        return false;
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = buffer.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = buffer.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    to.pResource = readback.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    if (FAILED(list->Close())) { what = "the readback list"; return false; }
    ID3D12CommandList* const lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);

    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool finished = event && SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event))
        && WaitForSingleObject(event, kGpuWaitMs) == WAIT_OBJECT_0;
    if (event) CloseHandle(event);
    if (!finished) {
        // The objects above may still be in use: the test ends here, and the process with it.
        what = "the bridge queue did not finish (the shared fence never arrived, or a device was lost)";
        return false;
    }
    if (device->GetDeviceRemovedReason() != S_OK) { what = "the bridge's DirectX 12 device was removed"; return false; }

    void* mapped = nullptr;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
    if (FAILED(readback->Map(0, &range, &mapped)) || !mapped) { what = "the readback's Map"; return false; }
    width = footprint.Footprint.Width;
    height = footprint.Footprint.Height;
    pixels.resize(static_cast<size_t>(width) * height * 4);
    const uint8_t* const rows = static_cast<const uint8_t*>(mapped) + footprint.Offset;
    for (UINT row = 0; row < height; ++row)
        std::memcpy(pixels.data() + static_cast<size_t>(row) * width * 4, rows + static_cast<size_t>(row) * footprint.Footprint.RowPitch,
            static_cast<size_t>(width) * 4);
    const D3D12_RANGE nothing{0, 0};
    readback->Unmap(0, &nothing);
    return true;
}
const uint8_t* TexelAt(const std::vector<uint8_t>& pixels, UINT width, UINT x, UINT y)
{
    return pixels.data() + (static_cast<size_t>(y) * width + x) * 4;
}
bool Near(const uint8_t texel[4], const uint8_t expected[4], int tolerance)
{
    for (int channel = 0; channel < 4; ++channel)
        if (std::abs(int(texel[channel]) - int(expected[channel])) > tolerance) return false;
    return true;
}

// What the game left in buffer 0 presented, and `expected` found in the presentation chain's buffer.
int Shown(IDXGISwapChain1* chain, const uint8_t expected[4], const char* name)
{
    UINT index = 0;
    {
        ComPtr<IDXGISwapChain3> present3;
        if (!gPresentChain || FAILED(gPresentChain->QueryInterface(IID_PPV_ARGS(&present3)))) return Fail("the presentation chain");
        index = present3->GetCurrentBackBufferIndex();
    }
    const int captures = gCaptures, ends = gEndFrames;
    const HRESULT hr = chain->Present(0, 0);
    if (FAILED(hr)) {
        std::printf("Present (%s): 0x%08X\n", name, static_cast<unsigned>(hr));
        return Fail("Present");
    }
    if (gCaptures != captures + 1 || gEndFrames != ends + 1) return Fail("a present did not drive the observer once (CaptureFrame, EndFrame)");

    std::vector<uint8_t> pixels;
    UINT width = 0, height = 0;
    const char* what = "";
    if (!ReadPresented(index, pixels, width, height, what)) return Fail(what);
    const uint8_t* const texel = TexelAt(pixels, width, width / 2, height / 2);
    std::printf("%s: presented %u,%u,%u,%u, expected %u,%u,%u,%u\n", name, texel[0], texel[1], texel[2], texel[3], expected[0], expected[1],
        expected[2], expected[3]);
    if (!Near(texel, expected, 1)) return Fail("the presentation chain does not show the game's back buffer");
    return 0;
}

// The game's frame: buffer 0 cleared to `colour`, presented, and found in the presentation chain's buffer.
int Frame(IDXGISwapChain1* chain, ID3D11Device* device, ID3D11DeviceContext* context, const FLOAT colour[4], const uint8_t expected[4],
    const char* name)
{
    {
        ComPtr<ID3D11Texture2D> back;
        ComPtr<ID3D11RenderTargetView> view;
        if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back))) || !back) return Fail("GetBuffer(0) as a DirectX 11 texture");
        if (FAILED(device->CreateRenderTargetView(back.Get(), nullptr, &view))) return Fail("a render target view of the back buffer");
        context->ClearRenderTargetView(view.Get(), colour);
        // Nothing of the chain's is held past the frame: a resize follows.
    }
    return Shown(chain, expected, name);
}

// ---------------------------------------------------------------- Request::outputAtWindow
constexpr UINT kGameWidth = 320, kGameHeight = 180, kWindowWidth = 640, kWindowHeight = 360;
constexpr UINT kSmallWidth = 160, kSmallHeight = 90, kDraggedWidth = 800, kDraggedHeight = 450;
// The test image: one colour per quarter of the back buffer, red and blue above green and white.
constexpr uint8_t kRed[4] = {255, 0, 0, 255}, kBlue[4] = {0, 0, 255, 255}, kGreen[4] = {0, 255, 0, 255}, kWhite[4] = {255, 255, 255, 255};
// The bridge looks at the window about four times a second: after this long its next present has looked.
constexpr DWORD kFollowWaitMs = 400;

// A window without a frame, so its client area is exactly the size asked for. Never shown.
HWND PlainWindow(HINSTANCE instance, UINT width, UINT height)
{
    return CreateWindowExW(0, kWindowClass, L"SceneFeed bridge test", WS_POPUP, 64, 64, int(width), int(height), nullptr, nullptr, instance,
        nullptr);
}
bool ClientIs(HWND window, UINT width, UINT height)
{
    RECT client{};
    return GetClientRect(window, &client) && client.right - client.left == LONG(width) && client.bottom - client.top == LONG(height);
}
bool SizeWindow(HWND window, UINT width, UINT height)
{
    return SetWindowPos(window, nullptr, 0, 0, int(width), int(height), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE)
        && ClientIs(window, width, height);
}
bridge::Request Asked(IDXGIFactory2* factory, ID3D11Device* device, HWND window, UINT width, UINT height)
{
    bridge::Request request;
    request.factory = factory;
    request.device = device;
    request.window = window;
    request.desc.Width = width;
    request.desc.Height = height;
    request.desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    request.desc.SampleDesc.Count = 1;
    request.desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    request.desc.BufferCount = 1;
    request.desc.Scaling = DXGI_SCALING_STRETCH;
    request.desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    request.seat = scene_feed::live_policy::Seat::eNone;
    request.outputAtWindow = true;
    request.tellSize = true;
    return request;
}
bool PresentChainIs(UINT width, UINT height)
{
    DXGI_SWAP_CHAIN_DESC1 desc{};
    return gPresentChain && SUCCEEDED(gPresentChain->GetDesc1(&desc)) && desc.Width == width && desc.Height == height
        && desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM && desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD;
}
bool GameChainIs(IDXGISwapChain1* chain, UINT width, UINT height)
{
    DXGI_SWAP_CHAIN_DESC1 desc{};
    DXGI_SWAP_CHAIN_DESC legacy{};
    return SUCCEEDED(chain->GetDesc1(&desc)) && desc.Width == width && desc.Height == height && SUCCEEDED(chain->GetDesc(&legacy))
        && legacy.BufferDesc.Width == width && legacy.BufferDesc.Height == height && gObserverWidth == width && gObserverHeight == height;
}
// What the bridge answered a feed at the last present: the image at the game's size, as a texture of that size that
// rests in COMMON.
bool HandedOver(UINT width, UINT height)
{
    return gProbed.coloured && gProbed.color.texture && gProbed.color.width == width && gProbed.color.height == height
        && gProbed.color.format == DXGI_FORMAT_R8G8B8A8_UNORM && gProbed.color.state == D3D12_RESOURCE_STATE_COMMON
        && gProbed.colorDesc.Width == width && gProbed.colorDesc.Height == height && gProbed.colorDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
}
bool NothingHandedOver()
{
    scene_feed::live::SceneColor outside{};
    return !gProbed.coloured && !gProbed.color.texture && !bridge::Color(outside) && !outside.texture;
}

// The game's frame: buffer 0, which has to be the game's size, in four quarters.
int Quarters(IDXGISwapChain1* chain, ID3D11Device* device, ID3D11DeviceContext* context, UINT width, UINT height)
{
    ComPtr<ID3D11Texture2D> back, image;
    D3D11_TEXTURE2D_DESC desc{};
    if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back))) || !back) return Fail("GetBuffer(0) as a DirectX 11 texture");
    back->GetDesc(&desc);
    if (desc.Width != width || desc.Height != height) return Fail("the game's back buffer is not the game's size");
    std::vector<uint8_t> texels(static_cast<size_t>(width) * height * 4);
    for (UINT y = 0; y < height; ++y)
        for (UINT x = 0; x < width; ++x) {
            const uint8_t* const colour = y < height / 2 ? (x < width / 2 ? kRed : kBlue) : (x < width / 2 ? kGreen : kWhite);
            std::memcpy(texels.data() + (static_cast<size_t>(y) * width + x) * 4, colour, 4);
        }
    D3D11_TEXTURE2D_DESC imageDesc{};
    imageDesc.Width = width;
    imageDesc.Height = height;
    imageDesc.MipLevels = 1;
    imageDesc.ArraySize = 1;
    imageDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    imageDesc.SampleDesc.Count = 1;
    imageDesc.Usage = D3D11_USAGE_DEFAULT;
    imageDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = texels.data();
    data.SysMemPitch = width * 4;
    if (FAILED(device->CreateTexture2D(&imageDesc, &data, &image)) || !image) return Fail("the test image");
    context->CopyResource(back.Get(), image.Get());
    // Nothing of the chain's is held past the frame: a resize follows.
    return 0;
}

// A present behind the probe, and what the presentation chain's buffer then holds. The buffer read is the one the
// probe saw being presented, so a presentation chain the bridge resized inside this present is read correctly.
int Presented(IDXGISwapChain1* chain, std::vector<uint8_t>& pixels, UINT& width, UINT& height, const char* name)
{
    const int presents = gProbed.presents;
    const HRESULT hr = chain->Present(0, 0);
    if (FAILED(hr)) {
        std::printf("Present (%s): 0x%08X\n", name, static_cast<unsigned>(hr));
        return Fail("Present");
    }
    if (gProbed.presents != presents + 1) return Fail("a present did not present the presentation chain once");
    const char* what = "";
    if (!ReadPresented(gProbed.index, pixels, width, height, what)) return Fail(what);
    std::printf("%s: the presentation chain's buffer is %ux%u\n", name, width, height);
    return 0;
}

// The four quarters in a presentation chain's buffer of any size. The stretch reads, for the middle of buffer texel
// x, the image at (x + 0.5) * w / W - 0.5 (w the image's width, W the buffer's; the same down the rows). At the
// middle of a quarter and in the buffer's four corners that lies between texels of one quarter, so the colour is
// that quarter's exactly, filtered or copied:
//   255,0,0,255 top left      0,0,255,255 top right
//   0,255,0,255 bottom left   255,255,255,255 bottom right
int CheckQuarters(const std::vector<uint8_t>& pixels, UINT width, UINT height, const char* name)
{
    struct Place
    {
        UINT x, y;
        const uint8_t* expected;
    };
    const Place places[] = {
        {width / 4, height / 4, kRed}, {width * 3 / 4, height / 4, kBlue}, {width / 4, height * 3 / 4, kGreen},
        {width * 3 / 4, height * 3 / 4, kWhite}, {0, 0, kRed}, {width - 1, 0, kBlue}, {0, height - 1, kGreen},
        {width - 1, height - 1, kWhite},
    };
    for (const Place& place : places) {
        const uint8_t* const texel = TexelAt(pixels, width, place.x, place.y);
        if (Near(texel, place.expected, 1)) continue;
        std::printf("%s: texel %u,%u is %u,%u,%u,%u, expected %u,%u,%u,%u\n", name, place.x, place.y, texel[0], texel[1], texel[2], texel[3],
            place.expected[0], place.expected[1], place.expected[2], place.expected[3]);
        return Fail("the presentation chain does not show the game's image over the whole of its buffer");
    }
    return 0;
}

// One frame of the four quarters at the game's size, found over the whole of a presentation chain of the size given.
int QuartersFrame(IDXGISwapChain1* chain, ID3D11Device* device, ID3D11DeviceContext* context, UINT gameWidth, UINT gameHeight,
    UINT outputWidth, UINT outputHeight, std::vector<uint8_t>& pixels, const char* name)
{
    UINT width = 0, height = 0;
    if (const int result = Quarters(chain, device, context, gameWidth, gameHeight)) return result;
    if (const int result = Presented(chain, pixels, width, height, name)) return result;
    if (width != outputWidth || height != outputHeight || !PresentChainIs(outputWidth, outputHeight)) {
        std::printf("%s: expected a presentation chain of %ux%u\n", name, outputWidth, outputHeight);
        return Fail("the presentation chain does not have the size the window and the game's back buffer give it");
    }
    if (!GameChainIs(chain, gameWidth, gameHeight)) return Fail("the game does not see its own size (GetDesc1, GetDesc, the observer)");
    return CheckQuarters(pixels, width, height, name);
}

// A window larger than the back buffer.
int Upscaled(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIFactory2* factory, HINSTANCE instance)
{
    const HWND window = PlainWindow(instance, kWindowWidth, kWindowHeight);
    if (!window || !ClientIs(window, kWindowWidth, kWindowHeight)) return Fail("the 640x360 window");
    const bridge::Request request = Asked(factory, device, window, kGameWidth, kGameHeight);
    const int attaches = gAttaches, detaches = gDetaches;
    gProbed = Probed{};
    IDXGISwapChain1* chain = nullptr;
    const char* why = "";
    if (!bridge::Create(request, &chain, why) || !chain) {
        std::printf("bridge::Create refused: step=%s\n", why ? why : "");
        return Fail("bridge::Create with outputAtWindow");
    }
    if (!gPresentChain) return Fail("the presentation chain was not created through live_host");

    // The presentation chain has the window's size; everything the game sees has the game's.
    if (!PresentChainIs(kWindowWidth, kWindowHeight)) return Fail("the presentation chain does not have the window's client size");
    if (gAttaches != attaches + 1 || !GameChainIs(chain, kGameWidth, kGameHeight)) return Fail("the game's chain is not the game's size");
    {
        ComPtr<IDXGISwapChain2> chain2;
        UINT sourceWidth = 0, sourceHeight = 0;
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain2))) || FAILED(chain2->GetSourceSize(&sourceWidth, &sourceHeight))
            || sourceWidth != kGameWidth || sourceHeight != kGameHeight)
            return Fail("GetSourceSize is not the game's size");
    }
    char text[320]{};
    bridge::Describe(text, std::size(text));
    std::printf("%s\n", text);
    if (!std::strstr(text, "bridge 320x180 out=640x360 fmt=28->28 msaa=1 swap=discard")) return Fail("Describe does not name the output size");
    scene_feed::live::SceneColor outside{};
    if (bridge::Color(outside) || outside.texture) return Fail("Color answered outside a present");

    // A frame: stretched over the window-sized buffer, handed over at the game's size, with the observer's jitter.
    gJitterX = 0.25f;
    gJitterY = -0.125f;
    gJittered = true;
    gJitterMixed = false;
    std::vector<uint8_t> pixels;
    if (const int result = QuartersFrame(chain, device, context, kGameWidth, kGameHeight, kWindowWidth, kWindowHeight, pixels,
            "320x180 in a 640x360 window"))
        return result;
    // The buffer is twice the image's width, so the middle of buffer texel 319 reads the image at 159.25: a quarter
    // of the way from the last red texel (159) to the first blue one (160). A linear filter gives 0.75 red + 0.25
    // blue = 191,0,64,255; the nearest texel alone would give 255,0,0,255.
    const uint8_t seam[4] = {191, 0, 64, 255};
    const uint8_t* const blended = TexelAt(pixels, kWindowWidth, kWindowWidth / 2 - 1, kWindowHeight / 4);
    std::printf("the seam: %u,%u,%u,%u, expected %u,%u,%u,%u\n", blended[0], blended[1], blended[2], blended[3], seam[0], seam[1], seam[2],
        seam[3]);
    if (!Near(blended, seam, 3)) return Fail("the stretch does not filter the game's image");
    if (!HandedOver(kGameWidth, kGameHeight)) return Fail("Color did not hand over the game-sized image inside the presentation chain's Present");
    if (!gProbed.captured || gProbed.scene.jitterX != 0.25f || gProbed.scene.jitterY != -0.125f || !gProbed.scene.jittered
        || gProbed.scene.jitterMixed)
        return Fail("Capture did not carry the observer's jitter across");
    if (gProbed.scene.gameInput || gProbed.scene.jitterDeclared || gProbed.scene.gameReset || gProbed.scene.gameScaleX != 1.0f)
        return Fail("a game without an upscaler of its own was given one");
    if (bridge::Color(outside) || outside.texture) return Fail("Color answered after the present");

    // The game resizes its buffers under the same window: only the game's side changes.
    gJitterX = gJitterY = 0.0f;
    gJittered = false;
    gJitterMixed = true;
    gGameInput = 6;   // the game's own DLSS
    if (FAILED(chain->ResizeBuffers(0, kSmallWidth, kSmallHeight, DXGI_FORMAT_UNKNOWN, 0))) return Fail("ResizeBuffers to 160x90");
    if (!PresentChainIs(kWindowWidth, kWindowHeight)) return Fail("the presentation chain left the window's size at a ResizeBuffers of the game's");
    if (const int result = QuartersFrame(chain, device, context, kSmallWidth, kSmallHeight, kWindowWidth, kWindowHeight, pixels,
            "160x90 in a 640x360 window"))
        return result;
    if (!HandedOver(kSmallWidth, kSmallHeight)) return Fail("Color did not follow the game's ResizeBuffers");
    if (!gProbed.captured || gProbed.scene.jitterX != 0.0f || gProbed.scene.jitterY != 0.0f || gProbed.scene.jittered
        || !gProbed.scene.jitterMixed)
        return Fail("Capture did not carry the observer's mixed jitter across");
    if (gProbed.scene.gameInput != 6 || gProbed.scene.gameScaleX != -320.0f || gProbed.scene.gameScaleY != 180.0f
        || !gProbed.scene.jitterDeclared || !gProbed.scene.gameReset)
        return Fail("Capture did not carry the game's own DLSS call across");
    gGameInput = 0;

    // The game takes the window's size (a resize to zero): the two are the same, the image is copied, and nothing
    // is handed over.
    if (FAILED(chain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0))) return Fail("ResizeBuffers to the window's size");
    if (const int result = QuartersFrame(chain, device, context, kWindowWidth, kWindowHeight, kWindowWidth, kWindowHeight, pixels,
            "640x360 in a 640x360 window"))
        return result;
    if (!NothingHandedOver()) return Fail("Color handed over an image although the presentation chain is the game's size");
    bridge::Describe(text, std::size(text));
    if (!std::strstr(text, "bridge 640x360 fmt=28->28 msaa=1 swap=discard") || std::strstr(text, "out="))
        return Fail("Describe names an output size although it is the game's");
    if (FAILED(chain->ResizeBuffers(0, kGameWidth, kGameHeight, DXGI_FORMAT_UNKNOWN, 0))) return Fail("ResizeBuffers back to 320x180");
    if (!PresentChainIs(kWindowWidth, kWindowHeight)) return Fail("the presentation chain did not keep the window's size");

    // The window grows and the game resizes nothing: the presentation chain follows at a present.
    if (!SizeWindow(window, kDraggedWidth, kDraggedHeight)) return Fail("the 800x450 window");
    Sleep(kFollowWaitMs);
    if (const int result = QuartersFrame(chain, device, context, kGameWidth, kGameHeight, kDraggedWidth, kDraggedHeight, pixels,
            "320x180 in a window grown to 800x450"))
        return result;
    if (!HandedOver(kGameWidth, kGameHeight)) return Fail("Color did not hand over the game-sized image after the window grew");

    // The window becomes smaller than the back buffer: the presentation chain is the game's size, as without the
    // request, and nothing is handed over.
    if (!SizeWindow(window, 200, 100)) return Fail("the 200x100 window");
    Sleep(kFollowWaitMs);
    if (const int result = QuartersFrame(chain, device, context, kGameWidth, kGameHeight, kGameWidth, kGameHeight, pixels,
            "320x180 in a window shrunk to 200x100"))
        return result;
    if (!NothingHandedOver()) return Fail("Color handed over an image under a window smaller than the back buffer");
    if (!SizeWindow(window, kWindowWidth, kWindowHeight)) return Fail("the 640x360 window again");
    Sleep(kFollowWaitMs);
    if (const int result = QuartersFrame(chain, device, context, kGameWidth, kGameHeight, kWindowWidth, kWindowHeight, pixels,
            "320x180 in a window back at 640x360"))
        return result;

    // Emulated fullscreen makes the window cover its monitor and the game resizes nothing: the very next present
    // follows, and again when the window has its place back.
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (FAILED(chain->SetFullscreenState(TRUE, nullptr)) || !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor))
        return Fail("SetFullscreenState(TRUE) under outputAtWindow");
    const UINT monitorWidth = UINT(monitor.rcMonitor.right - monitor.rcMonitor.left);
    const UINT monitorHeight = UINT(monitor.rcMonitor.bottom - monitor.rcMonitor.top);
    if (!ClientIs(window, monitorWidth, monitorHeight)) return Fail("emulated fullscreen does not cover the monitor (outputAtWindow)");
    // A monitor is larger than 320x180; should one not be, the rule gives the game's size.
    const bool larger = monitorWidth >= kGameWidth && monitorHeight >= kGameHeight && (monitorWidth > kGameWidth || monitorHeight > kGameHeight);
    if (const int result = QuartersFrame(chain, device, context, kGameWidth, kGameHeight, larger ? monitorWidth : kGameWidth,
            larger ? monitorHeight : kGameHeight, pixels, "320x180 in emulated fullscreen"))
        return result;
    if (larger && !HandedOver(kGameWidth, kGameHeight)) return Fail("Color did not hand over the game-sized image in emulated fullscreen");
    // sekirores.1: a mode the game asks for there is told it by a WM_SIZE, once in a while, and the window stays.
    MSG message{};
    while (PeekMessageW(&message, window, WM_SIZE, WM_SIZE, PM_REMOVE)) {}
    DXGI_MODE_DESC smaller{};
    smaller.Width = kGameWidth * 2;
    smaller.Height = kGameHeight * 2;
    if (FAILED(chain->ResizeTarget(&smaller)) || FAILED(chain->ResizeTarget(&smaller))) return Fail("ResizeTarget in emulated fullscreen");
    if (!PeekMessageW(&message, window, WM_SIZE, WM_SIZE, PM_REMOVE) || LOWORD(message.lParam) != smaller.Width || HIWORD(message.lParam) != smaller.Height)
        return Fail("the game was not told the size it asked for in emulated fullscreen");
    if (PeekMessageW(&message, window, WM_SIZE, WM_SIZE, PM_REMOVE)) return Fail("the game was told the size twice at once");
    if (!ClientIs(window, monitorWidth, monitorHeight)) return Fail("ResizeTarget moved the window out of emulated fullscreen");
    if (FAILED(chain->SetFullscreenState(FALSE, nullptr)) || !ClientIs(window, kWindowWidth, kWindowHeight))
        return Fail("SetFullscreenState(FALSE) under outputAtWindow");
    if (const int result = QuartersFrame(chain, device, context, kGameWidth, kGameHeight, kWindowWidth, kWindowHeight, pixels,
            "320x180 after emulated fullscreen"))
        return result;

    gPresentChain = nullptr;
    if (chain->Release() != 0) return Fail("the test's reference was not the last (outputAtWindow)");
    if (bridge::Active() || bridge::Device() || bridge::Queue()) return Fail("the bridge is still active after its final release (outputAtWindow)");
    if (gDetaches != detaches + 1) return Fail("the observer was not detached (outputAtWindow)");
    DestroyWindow(window);
    return 0;
}

// A window no larger than the back buffer: everything is as without the request.
int NotLarger(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIFactory2* factory, HINSTANCE instance)
{
    const HWND window = PlainWindow(instance, kGameWidth, kGameHeight);
    if (!window || !ClientIs(window, kGameWidth, kGameHeight)) return Fail("the 320x180 window");
    const bridge::Request request = Asked(factory, device, window, kWindowWidth, kWindowHeight);
    const int attaches = gAttaches, detaches = gDetaches;
    gProbed = Probed{};
    IDXGISwapChain1* chain = nullptr;
    const char* why = "";
    if (!bridge::Create(request, &chain, why) || !chain) {
        std::printf("bridge::Create refused: step=%s\n", why ? why : "");
        return Fail("bridge::Create with outputAtWindow under a smaller window");
    }

    // A smaller window: the presentation chain is a flip chain of the game's size, and the frame is copied into it.
    if (!PresentChainIs(kWindowWidth, kWindowHeight)) return Fail("the presentation chain is not the game's size under a smaller window");
    if (gAttaches != attaches + 1 || !GameChainIs(chain, kWindowWidth, kWindowHeight)) return Fail("the game's chain is not the game's size under a smaller window");
    char text[320]{};
    bridge::Describe(text, std::size(text));
    std::printf("%s\n", text);
    if (!std::strstr(text, "bridge 640x360 fmt=28->28 msaa=1 swap=discard") || !std::strstr(text, "fs=0 wait=fence | observer stub")
        || std::strstr(text, "out="))
        return Fail("Describe under a smaller window");
    const FLOAT first[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    const uint8_t firstBytes[4] = {64, 128, 191, 255};
    if (const int result = Frame(chain, device, context, first, firstBytes, "640x360 in a 320x180 window")) return result;
    if (gProbed.presents != 1 || !gProbed.captured || !NothingHandedOver()) return Fail("Color handed over an image under a smaller window");
    if (!PresentChainIs(kWindowWidth, kWindowHeight)) return Fail("a present changed the presentation chain under a smaller window");

    // The same size both ways (a resize to zero takes the window's) is not larger either.
    if (FAILED(chain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0))) return Fail("ResizeBuffers to the 320x180 window");
    if (!PresentChainIs(kGameWidth, kGameHeight) || !GameChainIs(chain, kGameWidth, kGameHeight))
        return Fail("the presentation chain did not follow the game to the window's size");
    const FLOAT second[4] = {0.75f, 0.25f, 0.5f, 1.0f};
    const uint8_t secondBytes[4] = {191, 64, 128, 255};
    if (const int result = Frame(chain, device, context, second, secondBytes, "320x180 in a 320x180 window")) return result;
    if (!NothingHandedOver()) return Fail("Color handed over an image under a window of the back buffer's size");

    // Wider and less high is not larger: the rule wants both ways.
    if (!SizeWindow(window, 400, 100)) return Fail("the 400x100 window");
    Sleep(kFollowWaitMs);
    if (const int result = Frame(chain, device, context, first, firstBytes, "320x180 in a 400x100 window")) return result;
    if (!PresentChainIs(kGameWidth, kGameHeight) || !NothingHandedOver()) return Fail("a wider, less high window changed the presentation chain");

    gPresentChain = nullptr;
    if (chain->Release() != 0) return Fail("the test's reference was not the last (smaller window)");
    if (bridge::Active() || bridge::Device() || bridge::Queue()) return Fail("the bridge is still active after its final release (smaller window)");
    if (gDetaches != detaches + 1) return Fail("the observer was not detached (smaller window)");
    DestroyWindow(window);
    return 0;
}

// A game that writes its back buffer from compute shaders, as Mirror's Edge Catalyst asks for it: usage 0x430 and three
// DISCARD buffers.
int ComputeWritten(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIFactory2* factory, HINSTANCE instance)
{
    const HWND window = PlainWindow(instance, kGameWidth, kGameHeight);
    if (!window) return Fail("the compute-written window");
    bridge::Request request = Asked(factory, device, window, kGameWidth, kGameHeight);
    request.outputAtWindow = false;
    request.desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT | DXGI_USAGE_UNORDERED_ACCESS;
    request.desc.BufferCount = 3;
    const int detaches = gDetaches;
    IDXGISwapChain1* chain = nullptr;
    const char* why = "";
    if (!bridge::Create(request, &chain, why) || !chain) {
        std::printf("bridge::Create refused: step=%s\n", why ? why : "");
        return Fail("bridge::Create for a back buffer with unordered access");
    }
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if (FAILED(chain->GetDesc1(&desc)) || desc.BufferUsage != request.desc.BufferUsage)
        return Fail("GetDesc1 does not give back the usage the game asked for");
    const FLOAT colours[2][4] = {{0.25f, 0.5f, 0.75f, 1.0f}, {0.75f, 0.25f, 0.5f, 1.0f}};
    const uint8_t bytes[2][4] = {{64, 128, 191, 255}, {191, 64, 128, 255}};
    for (int pass = 0; pass < 2; ++pass) {
        if (pass && FAILED(chain->ResizeBuffers(0, kSmallWidth, kSmallHeight, DXGI_FORMAT_UNKNOWN, 0)))
            return Fail("ResizeBuffers of a back buffer with unordered access");
        {
            ComPtr<ID3D11Texture2D> back;
            ComPtr<ID3D11UnorderedAccessView> view;
            if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back))) || !back) return Fail("GetBuffer(0) as a DirectX 11 texture");
            if (FAILED(device->CreateUnorderedAccessView(back.Get(), nullptr, &view)))
                return Fail("an unordered access view of the back buffer");
            context->ClearUnorderedAccessViewFloat(view.Get(), colours[pass]);
        }
        if (const int result = Shown(chain, bytes[pass], pass ? "compute-written after a resize" : "compute-written")) return result;
    }
    gPresentChain = nullptr;
    if (chain->Release() != 0) return Fail("the test's reference was not the last (unordered access)");
    if (bridge::Active() || gDetaches != detaches + 1) return Fail("the bridge did not end at its final release (unordered access)");
    DestroyWindow(window);
    return 0;
}

// ---------------------------------------------------------------- the queue behind the screen (bridgequeue.1)
constexpr DWORD kLatencyMs = 400;     // after this long the next present has asked the device for its latency again
constexpr int kStuckMs = 20;          // the bridge's queue is let go this long into the present that has to wait
constexpr int kReleaseMs = 1000;      // or after this long, where the present must not wait for it

bool QueueIs(const char* expected)
{
    char text[640]{};
    bridge::Describe(text, std::size(text));
    if (std::strstr(text, expected)) return true;
    std::printf("expected \"%s\" in: %s\n", expected, text);
    return false;
}

// Two presents with the bridge's queue stopped before the first: `released` whether the second one came back only after
// the queue was let go, `ms` how long it took.
int Stuck(IDXGISwapChain1* chain, int releaseMs, bool& released, double& ms)
{
    ComPtr<ID3D12Fence> fence;
    if (FAILED(bridge::Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return Fail("the fence that stops the queue");
    // Everything before is done, so the first present has nothing to wait for.
    std::vector<uint8_t> pixels;
    UINT width = 0, height = 0;
    const char* what = "";
    if (FAILED(chain->Present(0, 0)) || !ReadPresented(0, pixels, width, height, what)) return Fail("the presents before the queue is stopped");
    if (FAILED(bridge::Queue()->Wait(fence.Get(), 1))) return Fail("the bridge queue's wait for the test's fence");
    if (FAILED(chain->Present(0, 0))) { fence->Signal(1); return Fail("the first present of a stopped queue"); }
    std::atomic<bool> signalled{false};
    std::thread release([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(releaseMs));
        signalled = true;
        fence->Signal(1);
    });
    const auto began = std::chrono::steady_clock::now();
    const HRESULT hr = chain->Present(0, 0);
    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    released = signalled;
    release.join();
    if (FAILED(hr)) return Fail("the second present of a stopped queue");
    // The queue has run dry before the fence goes.
    if (!ReadPresented(0, pixels, width, height, what)) return Fail(what);
    return 0;
}

int Queue(ID3D11Device* device, IDXGIFactory2* factory, HINSTANCE instance)
{
    const HWND window = PlainWindow(instance, kGameWidth, kGameHeight);
    if (!window) return Fail("the queue's window");
    ComPtr<IDXGIDevice1> latency;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&latency)))) return Fail("the device's IDXGIDevice1");
    bridge::Request request = Asked(factory, device, window, kGameWidth, kGameHeight);
    request.outputAtWindow = false;
    IDXGISwapChain1* chain = nullptr;
    const char* why = "";
    if (!bridge::Create(request, &chain, why) || !chain) return Fail("bridge::Create for the queue");

    // Whose limit: none, the device's, the setting's, and none again.
    if (FAILED(chain->Present(0, 0)) || !QueueIs(" queue=1/none ")) return Fail("a game without a limit is not held to one frame");
    if (FAILED(latency->SetMaximumFrameLatency(2))) return Fail("the device's SetMaximumFrameLatency");
    Sleep(kLatencyMs);
    if (FAILED(chain->Present(0, 0)) || !QueueIs(" queue=2/device ")) return Fail("the device's limit does not count");
    bridge::SetFrameQueue(3);
    if (FAILED(chain->Present(0, 0)) || !QueueIs(" queue=3/setting ")) return Fail("[SceneFeed] FrameQueue does not count");
    bool released = false;
    double ms = 0;
    if (const int result = Stuck(chain, kReleaseMs, released, ms)) return result;
    std::printf("three frames: the second present took %.1f ms with the queue stopped%s\n", ms, released ? ", and waited for it" : "");
    if (released) return Fail("a present waited for the frame before it although three may be out");
    bridge::SetFrameQueue(0);
    if (FAILED(latency->SetMaximumFrameLatency(0))) return Fail("the device's latency back to its default");
    Sleep(kLatencyMs);
    if (FAILED(chain->Present(0, 0)) || !QueueIs(" queue=1/none ")) return Fail("the limit did not go with the device's");
    if (const int result = Stuck(chain, kStuckMs, released, ms)) return result;
    std::printf("one frame: the second present took %.1f ms with the queue stopped%s\n", ms, released ? ", and waited for it" : "");
    if (!released) return Fail("a present did not wait for the frame before it");
    gPresentChain = nullptr;
    if (chain->Release() != 0 || bridge::Active()) return Fail("the bridge did not end at its final release (queue)");

    // A waitable chain: its own limit, and a handle that is signalled once per present.
    request.desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    request.desc.BufferCount = 2;
    request.desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (!bridge::Create(request, &chain, why) || !chain) return Fail("bridge::Create for a waitable chain");
    HANDLE waitable = nullptr;
    {
        ComPtr<IDXGISwapChain2> chain2;
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain2)))) return Fail("the waitable chain's IDXGISwapChain2");
        waitable = chain2->GetFrameLatencyWaitableObject();
        if (!waitable) return Fail("GetFrameLatencyWaitableObject");
        if (WaitForSingleObject(waitable, 1000) != WAIT_OBJECT_0 || WaitForSingleObject(waitable, 0) != WAIT_TIMEOUT)
            return Fail("a waitable chain does not start with one frame");
        if (FAILED(chain->Present(0, 0)) || !QueueIs(" queue=1/chain ")) return Fail("a waitable chain's own limit does not count");
        if (WaitForSingleObject(waitable, 1000) != WAIT_OBJECT_0) return Fail("a present did not signal the waitable object");
        if (FAILED(chain2->SetMaximumFrameLatency(2)) || FAILED(chain->Present(0, 0)) || !QueueIs(" queue=2/chain "))
            return Fail("a waitable chain's new limit does not count");
    }
    CloseHandle(waitable);
    gPresentChain = nullptr;
    if (chain->Release() != 0 || bridge::Active()) return Fail("the bridge did not end at its final release (waitable)");
    DestroyWindow(window);
    return 0;
}

// sharedread.1: a game a frame ahead of the graphics card. Its next frame has its depth drawn while the queue has not read this
// one's yet: each of the two has to read its own.
int NextFrameEarly(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIFactory2* factory, HINSTANCE instance)
{
    const HWND window = PlainWindow(instance, kGameWidth, kGameHeight);
    if (!window) return Fail("the window of a game that runs ahead");
    bridge::Request request = Asked(factory, device, window, kGameWidth, kGameHeight);
    gProbe = true;
    IDXGISwapChain1* chain = nullptr;
    const char* why = "";
    if (!bridge::Create(request, &chain, why) || !chain) return Fail("bridge::Create for a game that runs ahead");
    if (FAILED(chain->Present(0, 0))) return Fail("the first present of a game that runs ahead");

    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11RenderTargetView> view;
    ComPtr<IDXGIResource1> resource;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kGameWidth;
    desc.Height = kGameHeight;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    HANDLE handle = nullptr;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &depth)) || FAILED(device->CreateRenderTargetView(depth.Get(), nullptr, &view))
        || FAILED(depth.As(&resource))
        || FAILED(resource->CreateSharedHandle(nullptr, DWORD(DXGI_SHARED_RESOURCE_READ) | DWORD(DXGI_SHARED_RESOURCE_WRITE), nullptr, &handle)))
        return Fail("the shared depth of a game that runs ahead");
    ID3D12Device* const device12 = bridge::Device();
    gReader = Reader{};
    D3D12_RESOURCE_DESC of{};
    of.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    of.Width = kGameWidth;
    of.Height = kGameHeight;
    of.DepthOrArraySize = of.MipLevels = 1;
    of.Format = DXGI_FORMAT_R32_FLOAT;
    of.SampleDesc.Count = 1;
    UINT64 bytes = 0;
    device12->GetCopyableFootprints(&of, 0, 1, 0, &gReader.footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bool made = SUCCEEDED(device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gReader.gate)))
        && SUCCEEDED(device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gReader.done)));
    for (int index = 0; index < 2; ++index)
        made = made && SUCCEEDED(device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&gReader.read[index])))
            && SUCCEEDED(device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gReader.allocators[index])))
            && SUCCEEDED(device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gReader.allocators[index].Get(), nullptr,
                IID_PPV_ARGS(&gReader.lists[index])))
            && SUCCEEDED(gReader.lists[index]->Close());
    if (!made) return Fail("the reader's DirectX 12 objects");
    gDepth.handle = handle;
    gDepth.generation = 1;
    gDepth.width = kGameWidth;
    gDepth.height = kGameHeight;
    gDepth.format = DXGI_FORMAT_R32_FLOAT;

    const auto draw = [&](float value) {
        const FLOAT colour[4] = {value, value, value, value};
        context->ClearRenderTargetView(view.Get(), colour);
        context->Flush();
    };
    gReader.next = 0;
    draw(0.25f);
    if (FAILED(chain->Present(0, 0))) return Fail("the present whose reader is held");
    draw(0.75f);                                  // the next frame, already drawn while the queue still stands before the read
    Sleep(200);
    gReader.gate->Signal(1);
    if (FAILED(chain->Present(0, 0))) return Fail("the present of the frame after");
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool finished = event && SUCCEEDED(gReader.done->SetEventOnCompletion(2, event)) && WaitForSingleObject(event, kGpuWaitMs) == WAIT_OBJECT_0;
    if (event) CloseHandle(event);
    if (!finished || gReader.failed) return Fail("the two readers did not run");
    float found[2]{};
    for (int index = 0; index < 2; ++index) {
        void* mapped = nullptr;
        if (FAILED(gReader.read[index]->Map(0, nullptr, &mapped)) || !mapped) return Fail("the reader's Map");
        std::memcpy(&found[index], static_cast<const uint8_t*>(mapped) + gReader.footprint.Offset, sizeof(float));
        gReader.read[index]->Unmap(0, nullptr);
    }
    std::printf("a game a frame ahead: its frames had the depths 0.25 and 0.75, and %.2f and %.2f were read for them\n", double(found[0]), double(found[1]));
    gReader = Reader{};
    gDepth = {};
    if (found[0] != 0.25f || found[1] != 0.75f) return Fail("a frame's depth was read from the one after it");
    if (FAILED(chain->Present(0, 0))) return Fail("the present after the readers");
    gPresentChain = nullptr;
    if (chain->Release() != 0 || bridge::Active()) return Fail("the bridge did not end at its final release (a game that runs ahead)");
    CloseHandle(handle);
    gProbe = false;
    DestroyWindow(window);
    return 0;
}

// ---------------------------------------------------------------- the scaling draw (urpdirect.1)
// The feed's handler: what it was handed, and `kScaleColour` cleared over `target` on the bridge's queue, as DLSS's image
// would be written there: from COMMON and back, submitted before it returns.
constexpr FLOAT kScaleColour[4] = {0.2f, 0.4f, 0.6f, 1.0f};
constexpr uint8_t kScaleBytes[4] = {51, 102, 153, 255};
int gHandled = 0;
bool gHandlerRuns = true, gHandlerCaptured = false;
scene_feed::live::SceneColor gHandedScene{};
D3D12_RESOURCE_DESC gHandedSceneDesc{}, gHandedTargetDesc{};
bool OnScene(const scene_feed::live::SceneColor& scene, ID3D12Resource* target) noexcept
{
    ++gHandled;
    gHandedScene = scene;
    gHandedSceneDesc = scene.texture ? scene.texture->GetDesc() : D3D12_RESOURCE_DESC{};
    gHandedTargetDesc = target ? target->GetDesc() : D3D12_RESOURCE_DESC{};
    scene_feed::live::SceneCapture capture{};
    gHandlerCaptured = bridge::Capture(capture);
    if (!gHandlerRuns || !target) return false;
    ID3D12Device* const device = bridge::Device();
    ID3D12CommandQueue* const queue = bridge::Queue();
    if (!device || !queue) return false;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;
    const D3D12_CPU_DESCRIPTOR_HANDLE view = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target, nullptr, view);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = target;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    list->ResourceBarrier(1, &barrier);
    list->ClearRenderTargetView(view, kScaleColour, 0, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* const lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    // The list's objects go with this call, so its work is waited for here.
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool finished = event && SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event))
        && WaitForSingleObject(event, kGpuWaitMs) == WAIT_OBJECT_0;
    if (event) CloseHandle(event);
    return finished;
}

// A picture of the game's: a render target its shaders read.
bool Picture(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT format, ComPtr<ID3D11Texture2D>& out)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, out.ReleaseAndGetAddressOf()));
}

// The middle texel of the texture behind `view`, read back on the game's context, and that texture's size.
bool ReadView(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11ShaderResourceView* view, uint8_t texel[4], UINT& width, UINT& height)
{
    ComPtr<ID3D11Resource> resource;
    ComPtr<ID3D11Texture2D> texture, staging;
    view->GetResource(&resource);
    if (FAILED(resource.As(&texture))) return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    width = desc.Width;
    height = desc.Height;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    context->CopyResource(staging.Get(), texture.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) return false;
    std::memcpy(texel, static_cast<const uint8_t*>(mapped.pData) + size_t(height / 2) * mapped.RowPitch + size_t(width / 2) * 4, 4);
    context->Unmap(staging.Get(), 0);
    return true;
}

int ScaleDraw(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIFactory2* factory, HINSTANCE instance)
{
    const HWND window = PlainWindow(instance, kWindowWidth, kWindowHeight);
    if (!window) return Fail("the scaling draw's window");
    bridge::Request request = Asked(factory, device, window, kWindowWidth, kWindowHeight);
    request.outputAtWindow = false;
    request.seat = scene_feed::live_policy::Seat::eDlssg;
    gSeat = true;
    IDXGISwapChain1* chain = nullptr;
    const char* why = "";
    if (!bridge::Create(request, &chain, why) || !chain) {
        std::printf("bridge::Create refused: step=%s\n", why ? why : "");
        return Fail("bridge::Create behind the stand-in seat");
    }
    ComPtr<ID3D11Texture2D> back, camera, other;
    if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back))) || !back) return Fail("GetBuffer(0) for the scaling draw");
    if (!Picture(device, kGameWidth, kGameHeight, DXGI_FORMAT_R8G8B8A8_TYPELESS, camera)
        || !Picture(device, kWindowWidth, kWindowHeight, DXGI_FORMAT_R8G8B8A8_UNORM, other)) return Fail("the game's pictures");

    scene_feed::live11::ColourPass pass{};
    pass.picture = camera.Get();
    pass.width = kGameWidth;
    pass.height = kGameHeight;
    pass.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    pass.output = back.Get();
    pass.outputWidth = kWindowWidth;
    pass.outputHeight = kWindowHeight;
    pass.outputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D11ShaderResourceView> view;
    const auto refused = [&](const scene_feed::live11::ColourPass& asked, const char* reason) {
        const int handled = gHandled;
        view.Reset();
        const bool taken = bridge::ScaleEvent(asked, &view);
        const bool same = !std::strcmp(bridge::SceneWhy(), reason);
        if (!same) std::printf("expected %s, the bridge says %s\n", reason, bridge::SceneWhy());
        return !taken && !view && same && (gHandled == handled || !std::strcmp(reason, "dlss_not_run"));
    };
    if (!refused(pass, "no_feed")) return Fail("a scaling draw was taken without a feed");
    bridge::SetSceneHandler(&OnScene);
    // What is not that draw: a target nobody saw reach the screen, a part of the picture, another shape, no upscale.
    auto wrong = pass;
    wrong.output = other.Get();
    if (!refused(wrong, "scale_offscreen")) return Fail("an offscreen target of the window's size");
    wrong = pass;
    wrong.x = 1;
    wrong.width = kGameWidth - 1;
    if (!refused(wrong, "scale_shape")) return Fail("a part of the picture");
    wrong = pass;
    wrong.width = kGameWidth / 2;
    if (!refused(wrong, "scale_shape")) return Fail("a picture of another shape");
    wrong = pass;
    wrong.picture = other.Get();
    wrong.width = kWindowWidth;
    wrong.height = kWindowHeight;
    if (!refused(wrong, "scale_shape")) return Fail("a draw that scales nothing");
    // DLSS did not run on it: the game's own picture is drawn.
    gHandlerRuns = false;
    if (!refused(pass, "dlss_not_run")) return Fail("a frame without DLSS replaced the game's picture");
    gHandlerRuns = true;

    // The draw itself, for a linear and for an sRGB view of the same picture. An sRGB view gets the same bytes back under
    // an sRGB format, so the game's shader decodes them as it does its own.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB}) {
        pass.format = format;
        const int handled = gHandled;
        view.Reset();
        if (!bridge::ScaleEvent(pass, &view) || !view || gHandled != handled + 1 || std::strcmp(bridge::SceneWhy(), "unity_scale_draw")) {
            std::printf("format %u: %s\n", unsigned(format), bridge::SceneWhy());
            return Fail("the scaling draw was not taken");
        }
        if (!gHandlerCaptured || !gHandedScene.upsideDown || gHandedScene.width != kGameWidth || gHandedScene.height != kGameHeight
            || gHandedScene.format != DXGI_FORMAT_R8G8B8A8_UNORM || gHandedSceneDesc.Width != kGameWidth || gHandedSceneDesc.Height != kGameHeight
            || gHandedTargetDesc.Width != kWindowWidth || gHandedTargetDesc.Height != kWindowHeight)
            return Fail("the handler was not given the camera's picture and a target of the window's size");
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        view->GetDesc(&desc);
        uint8_t texel[4]{};
        UINT width = 0, height = 0;
        if (desc.Format != format || !ReadView(device, context, view.Get(), texel, width, height) || width != kWindowWidth
            || height != kWindowHeight || !Near(texel, kScaleBytes, 1)) {
            std::printf("view format %u, %ux%u, %u,%u,%u,%u\n", unsigned(desc.Format), width, height, texel[0], texel[1], texel[2], texel[3]);
            return Fail("the view does not show the handler's image in the game's format");
        }
    }
    // URP's HDR camera image, and its own intermediate target in the back buffer's place once the observer vouches for it.
    ComPtr<ID3D11Texture2D> hdr;
    if (!Picture(device, kGameWidth, kGameHeight, DXGI_FORMAT_R11G11B10_FLOAT, hdr)) return Fail("the HDR picture");
    auto packed = pass;
    packed.picture = hdr.Get();
    packed.format = DXGI_FORMAT_R11G11B10_FLOAT;
    packed.output = other.Get();
    gIntermediate = other.Get();
    view.Reset();
    if (!bridge::ScaleEvent(packed, &view) || !view || gHandedScene.format != DXGI_FORMAT_R11G11B10_FLOAT) {
        std::printf("the bridge says %s\n", bridge::SceneWhy());
        return Fail("an HDR picture drawn into URP's own native target");
    }
    // indiefix.2: an anti-aliasing pass that reads that format and writes R16G16B16A16_FLOAT (Unreal Engine 5.4): the image
    // is made in the output's format and copied over it. An output of another format is no place for it.
    {
        ComPtr<ID3D11Texture2D> wide, narrow;
        if (!Picture(device, kWindowWidth, kWindowHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, wide)
            || !Picture(device, kWindowWidth, kWindowHeight, DXGI_FORMAT_R8G8B8A8_UNORM, narrow)) return Fail("the pass's outputs");
        scene_feed::live11::TaaPass taa{};
        static_cast<scene_feed::live11::ColourPass&>(taa) = packed;
        taa.output = wide.Get();
        taa.outputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (!bridge::GameUpscale(taa) || std::strcmp(bridge::SceneWhy(), "taa") || gHandedScene.format != DXGI_FORMAT_R11G11B10_FLOAT
            || gHandedScene.upsideDown || gHandedTargetDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT
            || gHandedTargetDesc.Width != kWindowWidth || gHandedTargetDesc.Height != kWindowHeight) {
            std::printf("the bridge says %s, target format %u\n", bridge::SceneWhy(), unsigned(gHandedTargetDesc.Format));
            return Fail("a packed picture into a float output");
        }
        taa.output = narrow.Get();
        taa.outputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        const int handled = gHandled;
        if (bridge::GameUpscale(taa) || std::strcmp(bridge::SceneWhy(), "taa_format") || gHandled != handled)
            return Fail("a packed picture into an output of eight bits");
        view.Reset();
        if (!bridge::ScaleEvent(packed, &view) || !view || gHandedTargetDesc.Format != DXGI_FORMAT_R11G11B10_FLOAT)
            return Fail("the scaling draw after a pass of another format");
    }
    // stretchdraw.1: a pass that writes the scene's size, stretched over the screen by a draw after it: the image is handed out
    // in the format asked for, the right way up, and the pass's output is left alone. With no place for it nothing is taken.
    {
        ComPtr<ID3D11Texture2D> written;
        if (!Picture(device, kGameWidth, kGameHeight, DXGI_FORMAT_R8G8B8A8_TYPELESS, written)) return Fail("the pass's small output");
        scene_feed::live11::TaaPass taa{};
        static_cast<scene_feed::live11::ColourPass&>(taa) = pass;
        taa.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        taa.output = written.Get();
        taa.outputFormat = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        taa.stretched = true;
        const int handled = gHandled;
        if (bridge::GameUpscale(taa) || std::strcmp(bridge::SceneWhy(), "stretched") || gHandled != handled)
            return Fail("a stretched pass without a place for the image");
        for (const DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB}) {
            taa.imageFormat = format;
            view.Reset();
            taa.image = view.GetAddressOf();
            D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
            uint8_t shown[4]{};
            UINT shownWidth = 0, shownHeight = 0;
            if (!bridge::GameUpscale(taa) || !view || std::strcmp(bridge::SceneWhy(), "taa_stretched") || gHandedScene.upsideDown
                || gHandedScene.width != kGameWidth || gHandedScene.height != kGameHeight || gHandedTargetDesc.Width != kWindowWidth
                || gHandedTargetDesc.Height != kWindowHeight) {
                std::printf("format %u: the bridge says %s\n", unsigned(format), bridge::SceneWhy());
                return Fail("a stretched pass was not taken");
            }
            view->GetDesc(&desc);
            if (desc.Format != format || !ReadView(device, context, view.Get(), shown, shownWidth, shownHeight) || shownWidth != kWindowWidth
                || shownHeight != kWindowHeight || !Near(shown, kScaleBytes, 1)) return Fail("a stretched pass's image");
        }
    }
    // That target did not reach the screen after all: the feed is told at the present.
    gScaleLost = true;
    if (FAILED(chain->Present(0, 0)) || std::strcmp(bridge::SceneWhy(), "unity_scale_not_presented"))
        return Fail("a present without the scaled target was not reported");
    gScaleLost = false;
    gIntermediate = nullptr;

    // The game resizes its buffers: the next view is of the new size, not one kept from before.
    view.Reset();
    back.Reset();
    pass.output = nullptr;
    pass.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(chain->ResizeBuffers(0, kDraggedWidth, kDraggedHeight, DXGI_FORMAT_UNKNOWN, 0))
        || FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back))) || !back) return Fail("ResizeBuffers under the scaling draw");
    pass.output = back.Get();
    pass.outputWidth = kDraggedWidth;
    pass.outputHeight = kDraggedHeight;
    uint8_t texel[4]{};
    UINT width = 0, height = 0;
    if (!bridge::ScaleEvent(pass, &view) || !view || !ReadView(device, context, view.Get(), texel, width, height)
        || width != kDraggedWidth || height != kDraggedHeight || !Near(texel, kScaleBytes, 1)) return Fail("the view after a resize");

    view.Reset();
    back.Reset();
    bridge::SetSceneHandler(nullptr);
    gPresentChain = nullptr;
    if (chain->Release() != 0) return Fail("the test's reference was not the last (scaling draw)");
    if (bridge::Active()) return Fail("the bridge is still active after its final release (scaling draw)");
    pass.output = other.Get();
    if (!refused(pass, "no_bridge")) return Fail("a scaling draw was taken without a bridge");
    DestroyWindow(window);
    std::printf("the scaling draw reads the handler's image: passed\n");
    return 0;
}

#ifdef MFG_OWNER_TEST
int RunGPU(bool temporary)
{
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DefWindowProcW;
    wc.hInstance = instance;
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) return Fail("window class");
    const HWND window = PlainWindow(instance, 1920, 1061);
    if (!window || !ClientIs(window,1920,1061)) return Fail("client size");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
        &device, nullptr, &context))) return Fail("D3D11 hardware device");
    ComPtr<IDXGIDevice> dx;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(device.As(&dx)) || FAILED(dx->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc))
        || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return Fail("adapter");
    std::printf("GPU=%ls mode=%s\n",desc.Description, temporary ? "temporary" : "persistent");
    if (desc.VendorId != 0x10de) return Fail("Select NVIDIA GPU for this test in Windows Graphics settings");
    auto request = Asked(factory.Get(),device.Get(),window,1920,1061);
    request.desc.BufferCount = 2;
    request.desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    request.desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    request.tellSize = false;
    request.outputAtWindow = false;
    request.ownHiddenWindow = temporary;
    gProbe = true;
    const char* why = "";
    ComPtr<IDXGISwapChain1> chain;
    bool created=false;
    const auto create = [&] {
        std::printf("create thread=%lu\n",GetCurrentThreadId());
        created=bridge::Create(request,chain.GetAddressOf(),why);
    };
    if (temporary) {
        std::thread setup(create);
        // Allow DXGI messages to reach the real test window during creation.
        HANDLE handle=setup.native_handle();
        for (;;) {
            DWORD r=MsgWaitForMultipleObjects(1,&handle,FALSE,30000,QS_ALLINPUT);
            if (r==WAIT_OBJECT_0) break;
            if (r!=WAIT_OBJECT_0+1) {std::puts("startup wait failed"); std::_Exit(3);}
            MSG msg{};
            while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        setup.join();
    } else create();
    if (!created || !chain) return Fail(why ? why : "Create");
    if (!IsWindow(testHidden)) return Fail("hidden HWND lost after creation");
    std::printf("before first frame: hidden valid=%d owner=%lu main=%lu\n",
        IsWindow(testHidden),GetWindowThreadProcessId(testHidden,nullptr),GetCurrentThreadId());

    std::vector<uint8_t> pixels;
    struct Extent { UINT w,h; };
    constexpr Extent sequence[] = {{1920,1061},{1936,1100},{1920,1080},{1904,1041},{1920,1061}};
    unsigned serial = 0;
    const auto draw = [&](Extent size) -> int {
        const bool red = (++serial % 2) != 0;
        const FLOAT color[4]={red ? 1.f : 0.f,0.f,red ? 0.f : 1.f,1.f};
        {
            ComPtr<ID3D11Texture2D> back;
            ComPtr<ID3D11RenderTargetView> view;
            const HRESULT hr = chain->GetBuffer(0,IID_PPV_ARGS(&back));
            if (FAILED(hr) || !back) {
                std::printf("game GetBuffer 0x%08X\n",unsigned(hr));
                return Fail("game GetBuffer");
            }
            if (FAILED(device->CreateRenderTargetView(back.Get(),nullptr,&view))) return Fail("view");
            context->ClearRenderTargetView(view.Get(),color);
        }
        UINT w=0,h=0;
        if (const int rc=Presented(chain.Get(),pixels,w,h,"GPU")) return rc;
        if (w!=size.w || h!=size.h || !GameChainIs(chain.Get(),size.w,size.h)) return Fail("size");
        if (!Near(TexelAt(pixels,w,w/2,h/2),red ? kRed : kBlue,1)) return Fail("stale pixel");
        return 0;
    };
    if (const int rc=draw(sequence[0])) return rc;
    for (unsigned cycle=0;cycle<3;++cycle) {
        for (unsigned step=1;step<std::size(sequence);++step) {
            const Extent size=sequence[step];
            std::printf("cycle=%u step=%u target=%ux%u\n",cycle+1,step,size.w,size.h);
            if (!SizeWindow(window,size.w,size.h)) return Fail("client size rejected");
            const HRESULT hr=chain->ResizeBuffers(0,size.w,size.h,DXGI_FORMAT_UNKNOWN,request.desc.Flags);
            std::printf("ResizeBuffers=0x%08X hiddenValid=%d\n",unsigned(hr),IsWindow(testHidden));
            if (FAILED(hr)) {
                ComPtr<ID3D11Texture2D> back;
                const HRESULT got=chain->GetBuffer(0,IID_PPV_ARGS(&back));
                std::printf("post-failure GetBuffer=0x%08X deviceRemoved=0x%08X\n", unsigned(got),unsigned(device->GetDeviceRemovedReason()));
                back.Reset();
                if (const int rc=draw(sequence[step-1])) return rc;
                return Fail("resize refused but previous frame size still works");
            }
            for (unsigned frame=0;frame<3;++frame) if (const int rc=draw(size)) return rc;
        }
    }
    chain.Reset();
    for (unsigned i = 0; i < 200 && IsWindow(testHidden); ++i) Sleep(10);
    if (IsWindow(testHidden)) return Fail("hidden HWND still alive");
    DestroyWindow(window);
    std::printf("PASS 3 cycles %u checked frames\n",serial);
    return 0;
}
}
int main(int argc, char**)
{
    std::setvbuf(stdout,nullptr,_IONBF,0);
    // The sizes below are pixels, on a scaled display too.
    using SetContext = HANDLE(WINAPI*)(HANDLE);
    if (const auto set = reinterpret_cast<SetContext>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext")))
        set(reinterpret_cast<HANDLE>(intptr_t(-4)));
    std::thread([] {
        Sleep(60000);
        std::puts("TIMEOUT 60s in this test process");
        std::_Exit(124);
    }).detach();
    return RunGPU(argc > 1);
}
#else
int Run()
{
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &DefWindowProcW;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&windowClass)) return Fail("the window class");
    // Never shown: the test takes no focus and covers nothing.
    const HWND window = CreateWindowExW(0, kWindowClass, L"SceneFeed bridge test", WS_OVERLAPPEDWINDOW, 64, 64, 720, 480, nullptr, nullptr,
        instance, nullptr);
    if (!window) return Fail("the window");

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, UINT(std::size(levels)), D3D11_SDK_VERSION, &device, nullptr,
            &context)))
        return Skip("no WARP DirectX 11 device");
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    if (FAILED(device.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
        return Fail("the DirectX 11 device's DXGI factory");

    bridge::Request request;
    request.factory = factory.Get();
    request.device = device.Get();
    request.window = window;
    request.desc.Width = kWidth;
    request.desc.Height = kHeight;
    request.desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    request.desc.SampleDesc.Count = 1;
    request.desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    request.desc.BufferCount = 1;
    request.desc.Scaling = DXGI_SCALING_STRETCH;
    request.desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    request.seat = scene_feed::live_policy::Seat::eNone;

    if (bridge::Active() || bridge::Device() || bridge::Queue()) return Fail("a bridge before any was created");
    IDXGISwapChain1* chain = nullptr;
    const char* why = "";
    if (!bridge::Create(request, &chain, why) || !chain) {
        std::printf("bridge::Create refused: step=%s\n", why ? why : "");
        if (chain || bridge::Active() || bridge::Device() || bridge::Queue()) return Fail("a refused creation left something behind");
        for (const char* sharing : {"no_fence_support", "d3d12_device", "adapter", "shared_fence", "shared_colour"})
            if (why && !std::strcmp(why, sharing)) return Skip("WARP does not share between DirectX 11 and DirectX 12 on this machine");
        return Fail("bridge::Create");
    }
    if (!bridge::Active() || !bridge::Device() || !bridge::Queue()) return Fail("the bridge's device and queue are not published");
    if (!gPresentChain) return Fail("the presentation chain was not created through live_host");
    if (gAttaches != 1 || gObserverWidth != kWidth || gObserverHeight != kHeight) return Fail("the observer was not attached at the back buffer's size");

    // The game's view of its chain.
    DXGI_SWAP_CHAIN_DESC1 desc{};
    DXGI_SWAP_CHAIN_DESC legacy{};
    HWND reported = nullptr;
    if (FAILED(chain->GetDesc1(&desc)) || desc.Width != kWidth || desc.Height != kHeight || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM
        || desc.SwapEffect != DXGI_SWAP_EFFECT_DISCARD || desc.SampleDesc.Count != 1)
        return Fail("GetDesc1 is not the game's description");
    if (FAILED(chain->GetDesc(&legacy)) || legacy.OutputWindow != window || !legacy.Windowed || legacy.BufferDesc.Width != kWidth)
        return Fail("GetDesc is not the game's view");
    if (FAILED(chain->GetHwnd(&reported)) || reported != window) return Fail("GetHwnd is not the game's window");
    DXGI_SWAP_CHAIN_DESC1 presentDesc{};
    if (FAILED(gPresentChain->GetDesc1(&presentDesc)) || presentDesc.Width != kWidth || presentDesc.Height != kHeight
        || presentDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || presentDesc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD)
        return Fail("the presentation chain is not a flip chain of the game's size");

    // Only the interfaces the chain implements, and it stays the outermost object.
    {
        ComPtr<IDXGISwapChain4> chain4;
        ComPtr<IUnknown> unknown;
        void* other = chain;   // anything but null: a refused query clears it
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain4))) || chain4.Get() != chain) return Fail("QueryInterface(IDXGISwapChain4)");
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&unknown))) || unknown.Get() != static_cast<IUnknown*>(chain)) return Fail("QueryInterface(IUnknown)");
        if (chain->QueryInterface(__uuidof(ID3D11Device), &other) != E_NOINTERFACE || other) return Fail("an interface the chain does not implement was answered");
        ComPtr<ID3D11Texture2D> beyond;
        if (SUCCEEDED(chain->GetBuffer(1, IID_PPV_ARGS(&beyond)))) return Fail("GetBuffer(1) of a one-buffer chain succeeded");
    }

    // Outside a present there is no capture; a test present does no work.
    scene_feed::live::SceneCapture capture{};
    if (bridge::Capture(capture)) return Fail("Capture answered outside a present");
    if (chain->Present(0, DXGI_PRESENT_TEST) != S_OK || gCaptures != 0) return Fail("a test present did work");
    char text[320]{};
    bridge::Describe(text, std::size(text));
    std::printf("%s\n", text);
    if (!std::strstr(text, "bridge 640x360 fmt=28->28 msaa=1 swap=discard") || !std::strstr(text, "fs=0 wait=fence | observer stub"))
        return Fail("Describe");

    // A frame at the first size.
    const FLOAT first[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    const uint8_t firstBytes[4] = {64, 128, 191, 255};
    if (const int result = Frame(chain, device.Get(), context.Get(), first, firstBytes, "640x360")) return result;

    // The window takes the mode's client size, and a resize to zero takes the window's.
    DXGI_MODE_DESC mode{};
    mode.Width = kResizedWidth;
    mode.Height = kResizedHeight;
    RECT client{};
    if (FAILED(chain->ResizeTarget(&mode)) || !GetClientRect(window, &client) || client.right != LONG(kResizedWidth)
        || client.bottom != LONG(kResizedHeight))
        return Fail("ResizeTarget did not give the game's window the mode's client size");
    if (FAILED(chain->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0))) return Fail("ResizeBuffers");
    if (FAILED(chain->GetDesc1(&desc)) || desc.Width != kResizedWidth || desc.Height != kResizedHeight) return Fail("GetDesc1 after the resize");
    if (FAILED(gPresentChain->GetDesc1(&presentDesc)) || presentDesc.Width != kResizedWidth || presentDesc.Height != kResizedHeight)
        return Fail("the presentation chain did not follow the resize");
    if (gObserverWidth != kResizedWidth || gObserverHeight != kResizedHeight) return Fail("the observer was not told the new size");
    const FLOAT second[4] = {0.75f, 0.25f, 0.5f, 1.0f};
    const uint8_t secondBytes[4] = {191, 64, 128, 255};
    if (const int result = Frame(chain, device.Get(), context.Get(), second, secondBytes, "800x450")) return result;

    // hostgamma.2: the display's functions are hooked once a process, here as beside OptiScaler, which hands over no display.
    scene_feed::output_gamma::StandIn(scene_feed::output_gamma::Owner::eHost, true, nullptr);
    scene_feed::output_gamma::StandIn(scene_feed::output_gamma::Owner::eHost, false, nullptr);

    // Exclusive fullscreen is the window borderless over its monitor, and back.
    RECT before{}, covered{}, after{};
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    BOOL fullscreen = FALSE;
    const LONG_PTR styleBefore = GetWindowLongPtrW(window, GWL_STYLE);
    GetWindowRect(window, &before);
    if (FAILED(chain->SetFullscreenState(TRUE, nullptr)) || FAILED(chain->GetFullscreenState(&fullscreen, nullptr)) || !fullscreen)
        return Fail("SetFullscreenState(TRUE)");
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) || !GetWindowRect(window, &covered)
        || !EqualRect(&covered, &monitor.rcMonitor))
        return Fail("emulated fullscreen does not cover the monitor");
    if (GetWindowLongPtrW(window, GWL_STYLE) & WS_THICKFRAME) return Fail("emulated fullscreen kept the window's frame");
    if (FAILED(chain->GetDesc(&legacy)) || legacy.Windowed) return Fail("GetDesc still says windowed");
    // gammaramp.1: a game in fullscreen asks its display for the points of its brightness curve and sets one (Titanfall 2, which
    // counted them from what was on its stack where Windows refused). While the chain stands in, it gets the answers it would.
    {
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIOutput> display;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return Fail("a factory to look for a display with");
        for (UINT at = 0; at < 16 && !display; ++at) {
            ComPtr<IDXGIAdapter> adapter;
            if (factory->EnumAdapters(at, &adapter) != S_OK) break;
            if (adapter->EnumOutputs(0, &display) != S_OK) display.Reset();
        }
        if (!display) return Fail("no display: whether its gamma controls are answered for cannot be told here");
        const auto points = std::make_unique<DXGI_GAMMA_CONTROL_CAPABILITIES>();
        const auto curve = std::make_unique<DXGI_GAMMA_CONTROL>(), back = std::make_unique<DXGI_GAMMA_CONTROL>();
        std::memset(points.get(), 0xCD, sizeof(*points));
        if (FAILED(display->GetGammaControlCapabilities(points.get())) || points->NumGammaControlPoints < 2 || points->NumGammaControlPoints > 1025
            || points->MinConvertedValue != 0.0f || !(points->MaxConvertedValue >= 1.0f)) return Fail("the display's gamma capabilities in emulated fullscreen");
        for (UINT at = 1; at < points->NumGammaControlPoints; ++at)
            if (!(points->ControlPointPositions[at] > points->ControlPointPositions[at - 1])) return Fail("the points of the gamma curve do not rise");
        if (FAILED(display->GetGammaControl(back.get())) || back->GammaCurve[0].Red != 0.0f || back->GammaCurve[1024].Green != 1.0f)
            return Fail("the curve before the game set one");
        curve->Scale = {1.0f, 1.0f, 1.0f};
        for (UINT at = 0; at < 1025; ++at) curve->GammaCurve[at] = {float(at) / 2048.0f, float(at) / 1024.0f, float(at) / 1024.0f};
        if (FAILED(display->SetGammaControl(curve.get())) || FAILED(display->GetGammaControl(back.get()))
            || std::memcmp(curve.get(), back.get(), sizeof(*curve))) return Fail("the curve the game set does not come back");
        // Out of fullscreen Windows' own answer stands again: a refusal, with nothing written.
        if (FAILED(chain->SetFullscreenState(FALSE, nullptr))) return Fail("leaving emulated fullscreen for the gamma controls");
        std::memset(points.get(), 0xCD, sizeof(*points));
        if (SUCCEEDED(display->GetGammaControlCapabilities(points.get())) || points->NumGammaControlPoints != 0xCDCDCDCDu)
            return Fail("the gamma controls are answered for outside of fullscreen");
        // hostgamma.1: but for a game whose frames OptiScaler shows through a chain of its own, which the mod does not see. The
        // bridge's own coming and going leaves that alone.
        namespace answers = scene_feed::output_gamma;
        answers::StandIn(answers::Owner::eHost, true, nullptr);
        const HRESULT hosted = display->GetGammaControlCapabilities(points.get());
        if (FAILED(chain->SetFullscreenState(TRUE, nullptr)) || FAILED(chain->SetFullscreenState(FALSE, nullptr)))
            return Fail("fullscreen beside a host's chain");
        const UINT asked = points->NumGammaControlPoints;
        std::memset(points.get(), 0xCD, sizeof(*points));
        const bool stands = SUCCEEDED(display->GetGammaControlCapabilities(points.get())) && points->NumGammaControlPoints == asked;
        answers::StandIn(answers::Owner::eHost, false, nullptr);
        if (FAILED(hosted) || asked < 2 || asked > 1025 || !stands) return Fail("the gamma controls beside a host's chain");
        if (SUCCEEDED(display->GetGammaControlCapabilities(points.get()))) return Fail("the host's stand-in stayed");
        if (FAILED(chain->SetFullscreenState(TRUE, nullptr))) return Fail("emulated fullscreen again");
        std::printf("a display's gamma controls: answered for in emulated fullscreen and beside a host's chain, and only there\n");
    }
    if (FAILED(chain->SetFullscreenState(FALSE, nullptr)) || FAILED(chain->GetFullscreenState(&fullscreen, nullptr)) || fullscreen)
        return Fail("SetFullscreenState(FALSE)");
    if (!GetWindowRect(window, &after) || !EqualRect(&before, &after)) return Fail("leaving fullscreen did not restore the window's rectangle");
    if (GetWindowLongPtrW(window, GWL_STYLE) != styleBefore) return Fail("leaving fullscreen did not restore the window's style");

    // One bridge per process.
    IDXGISwapChain1* another = nullptr;
    const char* refused = "";
    if (bridge::Create(request, &another, refused) || another || std::strcmp(refused, "second_bridge")) return Fail("a second bridge was not refused");
    if (!bridge::Active() || !bridge::Device()) return Fail("the refused second bridge disturbed the first");

    // The last reference.
    gPresentChain = nullptr;
    if (chain->Release() != 0) return Fail("the test's reference was not the last");
    if (bridge::Active() || bridge::Device() || bridge::Queue()) return Fail("the bridge is still active after its final release");
    if (gDetaches != 1) return Fail("the observer was not detached");
    bridge::Describe(text, std::size(text));
    if (std::strcmp(text, "bridge none")) return Fail("Describe after the final release");

    DestroyWindow(window);

    if (const int result = ComputeWritten(device.Get(), context.Get(), factory.Get(), instance)) return result;
    if (const int result = Queue(device.Get(), factory.Get(), instance)) return result;
    if (const int result = NextFrameEarly(device.Get(), context.Get(), factory.Get(), instance)) return result;

    // Request::outputAtWindow: a bridge and a window per case, the presentation chain behind the probe.
    gProbe = true;
    if (const int result = Queue(device.Get(), factory.Get(), instance)) return result;
    if (const int result = Upscaled(device.Get(), context.Get(), factory.Get(), instance)) return result;
    if (const int result = NotLarger(device.Get(), context.Get(), factory.Get(), instance)) return result;
    if (const int result = ScaleDraw(device.Get(), context.Get(), factory.Get(), instance)) return result;
    std::printf("SceneFeed DirectX 11 bridge on WARP: passed\n");
    return 0;
}
}

// sekirores.1: a window of a thread that knows nothing of display scaling, in the display's pixels (window_size.h).
int WindowPixels()
{
    using SetContext = HANDLE(WINAPI*)(HANDLE);
    const auto set = reinterpret_cast<SetContext>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"));
    if (!set) return 0;
    const HANDLE own = set(reinterpret_cast<HANDLE>(intptr_t(-1)));
    const int seenWidth = GetSystemMetrics(SM_CXSCREEN), seenHeight = GetSystemMetrics(SM_CYSCREEN);
    const HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, seenWidth, seenHeight, nullptr, nullptr, nullptr, nullptr);
    uint32_t width = 0, height = 0;
    const bool read = window && scene_feed::ClientPixels(window, width, height);
    RECT after{};
    const bool kept = window && GetClientRect(window, &after) && after.right == seenWidth && after.bottom == seenHeight;
    if (window) DestroyWindow(window);
    set(reinterpret_cast<HANDLE>(intptr_t(-4)));
    const int realWidth = GetSystemMetrics(SM_CXSCREEN), realHeight = GetSystemMetrics(SM_CYSCREEN);
    set(own);
    std::printf("window over the screen: %dx%d to an unaware thread, %ux%u pixels of %dx%d\n", seenWidth, seenHeight, width, height, realWidth, realHeight);
    uint32_t none = 1, nothing = 1;
    if (scene_feed::ClientPixels(nullptr, none, nothing) || none || nothing) return Fail("a window that is none has a size");
    if (!read || std::abs(int(width) - realWidth) > 1 || std::abs(int(height) - realHeight) > 1) return Fail("the window's size in pixels");
    return kept ? 0 : Fail("the thread's own view of the window was not put back");
}

int main()
{
    if (const int pixels = WindowPixels()) return pixels;
    // The sizes below are pixels, on a scaled display too.
    using SetContext = HANDLE(WINAPI*)(HANDLE);
    if (const auto set = reinterpret_cast<SetContext>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext")))
        set(reinterpret_cast<HANDLE>(intptr_t(-4)));
    return Run();
}
#endif
