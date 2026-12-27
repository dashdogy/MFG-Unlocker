// SceneFeed live, OptiScaler FG input (live_opti.cpp, V1.8 optiinput.1), on a real DirectX 11 device and a real
// DirectX 12 device (both WARP), so the shared fence and the observer textures really cross over. Everything outside
// live_opti.cpp is a stub: the observer hands over textures the test makes, and the feed's OptiScaler entry points
// (live::opti) only count their calls.
//
// 1. The provider's entry points: the seven names OptiScaler asks for, nothing for other names, and a struct whose
//    size does not cover the fields never reaches the feed.
// 2. A frame across: a shared R32_FLOAT texture cleared on DirectX 11 before FrameEnd11; Capture11 makes OptiScaler's
//    queue wait for the fence and opens it; a copy on that queue reads the cleared value back. A second Capture11
//    without a FrameEnd11 has nothing. A new texture (generation) is opened again and read with its own value.
// 3. Detach11 lets go of the observer, and Capture11 has nothing after it.
// optiupscale.1:
// 1b. An attach that ends before the upscaling fields is still the FG input, with no upscaler; one whose upscale is null
//     offers none either. The call OptiScaler's upscale gets: flags, states, sizes, quality, jitter, near/far swapped for
//     an inverted depth; its three answers counted; refused before the call when the depth is not at the render size or
//     the quality is none. Release reaches OptiScaler once, and not after Forget.
// 2b. The scene event with an upscaler: the handler gets a target at the back buffer's size, writes it on DirectX 12;
//     with the camera in the back buffer the game's context waits for the queue and copies it over the back buffer (read
//     back on DirectX 11), from a render texture the redirect opens on (camera, upscaled, back buffer). A handler that
//     does not upscale opens nothing, and without an upscaler the target is null.
// reshadescale.1: the same passes while the textures name a wrapper of the device (ReShade), and one over another device.
//
// Exit codes: 0 passed, 77 skipped (WARP does not share between the two APIs on this machine), 1 failed.
#include "scene_feed/live_opti.h"
#include "scene_feed/camera_matrix.h"
#include "scene_feed/live.h"
#include "scene_feed/live_d3d11.h"
#include "optiscaler_plugin.h"
#include "overlay_native.h"
#include "single_module.h"
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <utility>

using Microsoft::WRL::ComPtr;
namespace opti_ = scene_feed::live_opti;
namespace live11 = scene_feed::live11;

namespace
{
int gAttaches = 0, gDetaches = 0, gCaptures = 0, gEndFrames = 0;
live11::SharedTexture gDepth{};       // what the observer's stub hands over as the frame's depth
int gFrames = 0, gAvailable = 0, gAttach = 0, gFrameEnds = 0, gPresented = 0, gResizes = 0, gDetach = 0;
uint64_t gPresentedId = 0;
int32_t gPresentResult = 0;
// optiupscale.1: the camera the observer's stub says the scene finished in, and the redirects opened.
ID3D11Texture2D* gCamera = nullptr;
DXGI_FORMAT gCameraFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
int gRedirects = 0;
ID3D11Texture2D* gRedirectCamera = nullptr;
ID3D11Texture2D* gRedirectUpscaled = nullptr;
ID3D11Texture2D* gRedirectTarget = nullptr;
}

// ---------------------------------------------------------------- stubs for everything outside live_opti.cpp
namespace single_module
{
void Log(const wchar_t* text) noexcept { std::printf("%ls\n", text); }
}

namespace scene_feed::live11
{
bool Attach(ID3D11Device*, ID3D11DeviceContext*, uint32_t, uint32_t) noexcept { ++gAttaches; return true; }
void Detach() noexcept { ++gDetaches; }
void Resized(uint32_t, uint32_t) noexcept {}
bool Attached() noexcept { return gAttaches > gDetaches; }
bool CaptureFrame(Capture& out) noexcept
{
    out = Capture{};
    out.depth = gDepth;
    out.depthFresh = gDepth.handle != nullptr;
    out.reversedKnown = true;
    out.reversed = true;
    ++gCaptures;
    return true;
}
void EndFrame() noexcept { ++gEndFrames; }
void Describe(char* text, size_t count) noexcept { std::snprintf(text, count, "observer stub"); }
bool LastColourTarget(ColourTarget& out) noexcept
{
    out = ColourTarget{};
    if (!gCamera) return false;
    D3D11_TEXTURE2D_DESC desc{};
    gCamera->GetDesc(&desc);
    gCamera->AddRef();   // the caller owns the reference, as the observer's
    out.texture = gCamera;
    out.width = desc.Width;
    out.height = desc.Height;
    out.format = desc.Format;
    out.viewFormat = gCameraFormat;
    return true;
}
// optigaps.1: Unreal's anti-aliasing pass goes to live_opti's handler on OptiScaler's route; Detach11 takes it back.
void SetTaaHandler(TaaHandler) noexcept {}
void PresentedTexture(ID3D11Texture2D*,Capture*) noexcept {}
ID3D11Texture2D* verifiedNative = nullptr;
ID3D11Texture2D* verifiedBack = nullptr;
bool ScaleIntermediate(ID3D11Texture2D* output, ID3D11Texture2D* back) noexcept
{
    return output && output == verifiedNative && back && back == verifiedBack;
}
bool OpenRedirect(ID3D11Texture2D* camera, ID3D11Texture2D* upscaled, ID3D11Texture2D* target) noexcept
{
    ++gRedirects;
    gRedirectCamera = camera;
    gRedirectUpscaled = upscaled;
    gRedirectTarget = target;
    return true;
}
}

namespace scene_feed::live::opti
{
bool Available(bool, char* why, size_t whySize) noexcept
{
    ++gAvailable;
    if (why && whySize) std::snprintf(why, whySize, "stub");
    return true;
}
bool Attach(const OptiFgAttach&) noexcept { ++gAttach; return true; }
void FrameEnd() noexcept { ++gFrameEnds; }
bool Frame(const OptiFgPresent&, OptiFgFrame&) noexcept { ++gFrames; return true; }
void Presented(const OptiFgPresent* present, int32_t result) noexcept
{
    ++gPresented;
    gPresentedId = present ? present->presentId : 0;
    gPresentResult = result;
}
void Resize(bool, int32_t) noexcept { ++gResizes; }
void Detach(uint32_t) noexcept { ++gDetach; }
bool Route() noexcept { return true; }
uint32_t Options() noexcept { return OptiFgOption_OutputAtWindow; }
}

namespace
{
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

constexpr UINT kSize = 64;

// A texture the observer would hand over: DirectX 11, shared by NT handle, cleared to `value`.
struct Shared
{
    ComPtr<ID3D11Texture2D> texture;
    HANDLE handle = nullptr;
    ~Shared() { if (handle) CloseHandle(handle); }
};
bool MakeShared(ID3D11Device* device, ID3D11DeviceContext* context, float value, Shared& out)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = kSize;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<IDXGIResource1> resource;
    ComPtr<ID3D11RenderTargetView> view;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &out.texture)) || FAILED(out.texture.As(&resource))
        || FAILED(resource->CreateSharedHandle(nullptr, DWORD(DXGI_SHARED_RESOURCE_READ) | DWORD(DXGI_SHARED_RESOURCE_WRITE), nullptr,
            &out.handle))
        || FAILED(device->CreateRenderTargetView(out.texture.Get(), nullptr, &view)))
        return false;
    const float colour[4] = {value, 0.0f, 0.0f, 0.0f};
    context->ClearRenderTargetView(view.Get(), colour);
    return true;
}

// Texel (0, 0) of `texture` (in COMMON on `queue`'s device), copied on `queue` and read back.
bool ReadBack(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* texture, float& value)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * kSize;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&buffer)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = texture;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION target{};
    target.pResource = buffer.Get();
    target.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    target.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
    target.PlacedFootprint.Footprint.Width = kSize;
    target.PlacedFootprint.Footprint.Height = kSize;
    target.PlacedFootprint.Footprint.Depth = 1;
    target.PlacedFootprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    // A shared texture rests in COMMON and is promoted to a copy source.
    list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* const lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 1))) return false;
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return false;
    fence->SetEventOnCompletion(1, event);
    const DWORD waited = WaitForSingleObject(event, 10000);
    CloseHandle(event);
    if (waited != WAIT_OBJECT_0) return false;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, sizeof(float)};
    if (FAILED(buffer->Map(0, &range, &mapped)) || !mapped) return false;
    std::memcpy(&value, mapped, sizeof(value));
    const D3D12_RANGE none{0, 0};
    buffer->Unmap(0, &none);
    return true;
}

// Relative past 1: an absolute 1e-6 vanishes against a large value in float (10000 - 1e-6 is 10000), and a value then
// never counts as near itself (optiupscale.1 attempt 1, the far plane).
bool Near(float a, float b) { return std::fabs(a - b) <= 1e-6f * (std::max)(1.0f, std::fabs(b)); }

// ---------------------------------------------------------------- optiupscale.1: OptiScaler's upscale stand-in
int gUpscaleContext = 0;
int gUpscales = 0, gReleases = 0;
OptiUpscale gLastCall{};
void* gLastContext = nullptr;
uint32_t gAnswer = OptiUpscaleResult_Evaluated;
const char* gAnswerWhy = "";
uint32_t FakeUpscale(void* context, const OptiUpscale* upscale, OptiUpscaleInfo* info)
{
    ++gUpscales;
    gLastContext = context;
    gLastCall = upscale ? *upscale : OptiUpscale{};
    if (info && info->size >= sizeof(OptiUpscaleInfo)) {
        std::snprintf(info->upscaler, sizeof(info->upscaler), "TestUpscaler 1.2.3");
        std::snprintf(info->why, sizeof(info->why), "%s", gAnswerWhy);
    }
    return gAnswer;
}
void FakeRelease(void* context)
{
    gLastContext = context;
    ++gReleases;
}
// optiupscale.3: OptiScaler's menu ratio, and the quality it was asked for.
uint32_t gRatioQuality = UINT32_MAX;
float gRatioAnswer = 1.5f;
float FakeRatio(void* context, uint32_t quality)
{
    gLastContext = context;
    gRatioQuality = quality;
    return gRatioAnswer;
}
// Stand-ins for resources the call only carries.
template <typename T> T* Token(uintptr_t value) { return reinterpret_cast<T*>(value); }

// Distinct controlling IUnknowns. Only a public, AddRef'd base identifies the device.
class DeviceLayer final : public IUnknown
{
public:
    explicit DeviceLayer(IUnknown* value) : base(value) {}
    IUnknown* base;
    ULONG refs = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid == __uuidof(IUnknown)) *result = static_cast<IUnknown*>(this);
        else if (iid == single_overlay::native::kStreamlineBase && base) *result = base;
        else return E_NOINTERFACE;
        static_cast<IUnknown*>(*result)->AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
};

// reshadescale.1: ReShade's way with a DirectX 11 device: GetDevice on the game's textures (its slot written over in the
// class's table) answers with a wrapper that has an identity of its own. This one is an older ReShade's: no call hands out
// the wrapped device, private data goes through to it. Everything else refuses, so the feed is held to that one call.
class DeviceWrapper final : public ID3D11Device
{
public:
    explicit DeviceWrapper(ID3D11Device* device) : device_(device) {}
    ULONG refs = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) override
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D11Device)) return E_NOINTERFACE;
        AddRef();
        *result = static_cast<ID3D11Device*>(this);
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*,
        ID3D11Buffer**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC*, const D3D11_SUBRESOURCE_DATA*,
        ID3D11Texture1D**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*,
        ID3D11Texture2D**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*,
        ID3D11Texture3D**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*,
        ID3D11ShaderResourceView**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*,
        ID3D11UnorderedAccessView**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*,
        ID3D11RenderTargetView**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*,
        ID3D11DepthStencilView**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T,
        ID3D11InputLayout**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const void*, SIZE_T, ID3D11ClassLinkage*,
        ID3D11VertexShader**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void*, SIZE_T, ID3D11ClassLinkage*,
        ID3D11GeometryShader**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void*, SIZE_T, const D3D11_SO_DECLARATION_ENTRY*,
        UINT, const UINT*, UINT, UINT, ID3D11ClassLinkage*, ID3D11GeometryShader**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void*, SIZE_T, ID3D11ClassLinkage*,
        ID3D11PixelShader**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateHullShader(const void*, SIZE_T, ID3D11ClassLinkage*,
        ID3D11HullShader**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDomainShader(const void*, SIZE_T, ID3D11ClassLinkage*,
        ID3D11DomainShader**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateComputeShader(const void*, SIZE_T, ID3D11ClassLinkage*,
        ID3D11ComputeShader**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC*, ID3D11BlendState**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC*,
        ID3D11DepthStencilState**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC*,
        ID3D11RasterizerState**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC*,
        ID3D11SamplerState**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC*, ID3D11Query**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC*, ID3D11Predicate**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC*, ID3D11Counter**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT, ID3D11DeviceContext**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT, UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT, UINT, UINT*) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO*) override {}
    HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC*, D3D11_COUNTER_TYPE*, UINT*, LPSTR, UINT*, LPSTR,
        UINT*, LPSTR, UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE, void*, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override
    {
        return device_->GetPrivateData(guid, size, data);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return D3D_FEATURE_LEVEL_11_0; }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return 0; }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext**) override {}
    HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT) override { return E_NOTIMPL; }
    UINT STDMETHODCALLTYPE GetExceptionMode() override { return 0; }
private:
    ID3D11Device* device_;
};
using GetDeviceCall = void(STDMETHODCALLTYPE*)(ID3D11DeviceChild*, ID3D11Device**);
GetDeviceCall gGetDevice = nullptr;    // the slot's own function while ReportWrapper stands there
ID3D11Device* gReported = nullptr;     // the device every texture names meanwhile
void STDMETHODCALLTYPE ReportWrapper(ID3D11DeviceChild* child, ID3D11Device** device)
{
    if (!gReported) {
        gGetDevice(child, device);
        return;
    }
    gReported->AddRef();
    *device = gReported;
}
bool WriteGetDevice(ID3D11Texture2D* texture, bool wrapped)
{
    void** const slot = *reinterpret_cast<void***>(texture) + 3;   // after IUnknown's three: ID3D11DeviceChild::GetDevice
    DWORD before = 0, ignored = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &before)) return false;
    if (wrapped) gGetDevice = reinterpret_cast<GetDeviceCall>(*slot);
    *slot = wrapped ? reinterpret_cast<void*>(&ReportWrapper) : reinterpret_cast<void*>(gGetDevice);
    return VirtualProtect(slot, sizeof(*slot), before, &ignored) != FALSE;
}

class MissingOwner final : public ID3D12Resource
{
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** out) override { *out = nullptr; return E_FAIL; }
    HRESULT STDMETHODCALLTYPE Map(UINT, const D3D12_RANGE*, void**) override { return E_NOTIMPL; }
    void STDMETHODCALLTYPE Unmap(UINT, const D3D12_RANGE*) override {}
    D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override { return {}; }
    D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return 0; }
    HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT, const D3D12_BOX*, const void*, UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ReadFromSubresource(void*, UINT, UINT, UINT, const D3D12_BOX*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS*) override { return E_NOTIMPL; }
};

// The chain the game holds: buffer 0 is the back buffer; nothing else is asked of it here.
class FakeChain final : public IDXGISwapChain
{
public:
    explicit FakeChain(ID3D11Texture2D* back) : back_(back) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** object) override
    {
        if (object) *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Present(UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT buffer, REFIID iid, void** surface) override
    {
        if (!surface) return E_POINTER;
        *surface = nullptr;
        if (buffer != 0 || !back_) return DXGI_ERROR_INVALID_CALL;
        return back_->QueryInterface(iid, surface);
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL*, IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT*) override { return E_NOTIMPL; }
private:
    ID3D11Texture2D* back_ = nullptr;
};

// A DirectX 11 colour texture of kSize x kSize (or `side`), RGBA8, render target and shader resource.
bool MakeColour(ID3D11Device* device, UINT side, ComPtr<ID3D11Texture2D>& out,
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = side;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    return SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &out));
}

// Texel (0, 0) of a DirectX 11 RGBA8 texture, read back on the immediate context (after everything recorded on it).
bool ReadBack11(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture, uint32_t& value)
{
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) return false;
    std::memcpy(&value, mapped.pData, sizeof(value));
    context->Unmap(staging.Get(), 0);
    return true;
}

// The scene event's handler: what it was given, and (when asked to) `kUpscaled` written over all of `target` on the
// queue, the way DLSS's output would be: COMMON -> COPY_DEST -> COMMON, submitted before it returns.
constexpr uint32_t kUpscaled = 0x11223344u;
ID3D12Device* gDevice12 = nullptr;
ID3D12CommandQueue* gQueue12 = nullptr;
bool gHandlerUpscales = true;
int gHandled = 0;
ID3D12Resource* gHandlerTarget = nullptr;
scene_feed::live::SceneColor gHandlerScene{};
bool gHandlerWrote = false;
bool WriteTarget(ID3D12Resource* target)
{
    const D3D12_RESOURCE_DESC targetDesc = target->GetDesc();
    const UINT width = UINT(targetDesc.Width), height = targetDesc.Height;
    const UINT bytes = targetDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
    const UINT pitch = (width * bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PITCH_ALIGNMENT
        * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = UINT64(pitch) * height;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> upload;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(gDevice12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(&upload)))
        || FAILED(gDevice12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(gDevice12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(gDevice12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;
    void* mapped = nullptr;
    if (FAILED(upload->Map(0, nullptr, &mapped)) || !mapped) return false;
    for (UINT y = 0; y < height; ++y)
        for (UINT x = 0; x < width * (bytes / 4); ++x)
            std::memcpy(static_cast<uint8_t*>(mapped) + size_t(y) * pitch + size_t(x) * 4, &kUpscaled, 4);
    upload->Unmap(0, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = target;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = target;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = upload.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint.Footprint.Format = targetDesc.Format;
    source.PlacedFootprint.Footprint.Width = width;
    source.PlacedFootprint.Footprint.Height = height;
    source.PlacedFootprint.Footprint.Depth = 1;
    source.PlacedFootprint.Footprint.RowPitch = pitch;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* const lists[] = {list.Get()};
    gQueue12->ExecuteCommandLists(1, lists);
    // The upload buffer must outlive the copy: wait for it here (SceneEvent11's own signal comes after this one).
    if (FAILED(gQueue12->Signal(fence.Get(), 1))) return false;
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return false;
    fence->SetEventOnCompletion(1, event);
    const DWORD waited = WaitForSingleObject(event, 10000);
    CloseHandle(event);
    return waited == WAIT_OBJECT_0;
}
bool OnScene(const scene_feed::live::SceneColor& scene, ID3D12Resource* target) noexcept
{
    ++gHandled;
    gHandlerScene = scene;
    gHandlerTarget = target;
    gHandlerWrote = false;
    if (!gHandlerUpscales || !target) return false;
    gHandlerWrote = WriteTarget(target);
    return gHandlerWrote;
}
} // namespace

int main()
{
    // ---- 1. the entry points
    const char* const names[] = {OPTI_FGINPUT_AVAILABLE, OPTI_FGINPUT_ATTACH, OPTI_FGINPUT_FRAME_END, OPTI_FGINPUT_FRAME,
        OPTI_FGINPUT_PRESENTED, OPTI_FGINPUT_RESIZE, OPTI_FGINPUT_DETACH, OPTI_FGINPUT_OPTIONS};
    for (const char* name : names)
        if (!opti_::GetProc(nullptr, name)) return Fail("an entry point OptiScaler asks for is missing");
    if (opti_::GetProc(nullptr, "ffxCreateContext") || opti_::GetProc(nullptr, nullptr)) return Fail("an entry point for another name");
    const auto frame = reinterpret_cast<PFN_OptiFgInput_Frame>(opti_::GetProc(nullptr, OPTI_FGINPUT_FRAME));
    const auto attach = reinterpret_cast<PFN_OptiFgInput_Attach>(opti_::GetProc(nullptr, OPTI_FGINPUT_ATTACH));
    const auto available = reinterpret_cast<PFN_OptiFgInput_Available>(opti_::GetProc(nullptr, OPTI_FGINPUT_AVAILABLE));
    // optigaps.1: the options OptiScaler asks for when it makes or resizes its swap chain are the feed's.
    const auto options = reinterpret_cast<PFN_OptiFgInput_Options>(opti_::GetProc(nullptr, OPTI_FGINPUT_OPTIONS));
    if (options(nullptr) != uint32_t(OptiFgOption_OutputAtWindow)) return Fail("the options entry did not answer the feed's");
    OptiFgPresent present{};
    OptiFgFrame out{};
    present.size = sizeof(present);
    out.size = sizeof(out) - 4;   // an OptiScaler whose frame ends before the last field
    if (frame(nullptr, &present, &out) || gFrames) return Fail("a frame too small for the fields reached the feed");
    out.size = sizeof(out);
    present.size = 8;
    if (frame(nullptr, &present, &out) || gFrames) return Fail("a present too small for the fields reached the feed");
    present.size = sizeof(present);
    if (!frame(nullptr, &present, &out) || gFrames != 1) return Fail("a frame did not reach the feed");
    const auto complete = reinterpret_cast<PFN_OptiFgInput_Presented>(opti_::GetProc(nullptr, OPTI_FGINPUT_PRESENTED));
    present.presentId = 0x100000013ull;
    complete(nullptr, &present, DXGI_STATUS_OCCLUDED);
    if (gPresented != 1 || gPresentedId != present.presentId || gPresentResult != DXGI_STATUS_OCCLUDED)
        return Fail("Presented lost the full present id or the result");
    present.size = 8;
    complete(nullptr, &present, S_OK);
    if (gPresented != 2 || gPresentedId != 0) return Fail("a short completion retained real-frame evidence");
    complete(nullptr, nullptr, E_FAIL);
    if (gPresented != 3 || gPresentedId != 0 || gPresentResult != E_FAIL) return Fail("missing present was trusted");
    present.size = sizeof(present);
    // Not `small`: rpcndr.h defines it as char.
    OptiFgAttach shortAttach{};
    shortAttach.size = uint32_t(offsetof(OptiFgAttach, output));   // ends before its last base field
    if (attach(nullptr, &shortAttach) || gAttach) return Fail("an attach too small for the fields reached the feed");
    // optiupscale.1: an OptiScaler without upscaling ends the struct before upscaleContext; still the FG input.
    OptiFgAttach baseAttach{};
    baseAttach.size = uint32_t(offsetof(OptiFgAttach, upscaleContext));
    if (!attach(nullptr, &baseAttach) || gAttach != 1) return Fail("an attach without the upscaling fields was refused");
    char why[32]{};
    if (!available(nullptr, OptiFgApi_Dx11, why, sizeof(why)) || gAvailable != 1 || std::strcmp(why, "stub"))
        return Fail("Available did not reach the feed");
    baseAttach.api = 0xFF;
    if (available(nullptr, baseAttach.api, why, sizeof(why)) || gAvailable != 1 || attach(nullptr, &baseAttach) || gAttach != 1)
        return Fail("an unknown graphics API reached the feed");
    out.flags = OptiFgFrame_Generate;
    out.depth.resource = &out;
    if (!opti_::HoldFrame(out) || out.size != sizeof(out) || out.flags != OptiFgFrame_Reset || out.depth.resource)
        return Fail("a held frame kept generating or kept old textures");
    opti_::NoteRegistered();
    if (!opti_::Registered()) return Fail("the registration is not kept");

    // ---- 1b. optiupscale.1: OptiScaler's upscaler
    const char* missing = "";
    opti_::NoteUpscaler(baseAttach);
    if (opti_::UpscalerOffered(missing) || std::strcmp(missing, "optiscaler_without_upscaling"))
        return Fail("an attach without the upscaling fields offered an upscaler");
    OptiFgAttach full{};
    full.size = sizeof(full);
    full.upscaleContext = &gUpscaleContext;
    full.upscale = &FakeUpscale;
    full.upscaleRelease = &FakeRelease;
    OptiFgAttach noUpscale = full;
    noUpscale.upscale = nullptr;
    opti_::NoteUpscaler(noUpscale);
    if (opti_::UpscalerOffered(missing) || std::strcmp(missing, "optiscaler_offers_no_upscaler"))
        return Fail("an attach with a null upscale offered an upscaler");
    opti_::NoteUpscaler(full);
    if (!opti_::UpscalerOffered(missing) || *missing) return Fail("the attach's upscaler was not taken");
    // optigaps.1: the attach's features, read only where its struct has them.
    if (opti_::Features() != 0) return Fail("features from an attach that offers none");
    OptiFgAttach featured = full;
    featured.features = OptiFgFeature_OutputAtWindow | OptiFgFeature_GameUpscales;
    opti_::NoteUpscaler(featured);
    if (opti_::Features() != featured.features) return Fail("the attach's features were not kept");
    OptiFgAttach noFeatures = featured;
    noFeatures.size = uint32_t(offsetof(OptiFgAttach, features));
    opti_::NoteUpscaler(noFeatures);
    if (opti_::Features() != 0 || !opti_::UpscalerOffered(missing)) return Fail("features read past an attach that ends before them");
    opti_::ForgetUpscaler();
    if (opti_::Features() != 0 || opti_::UpscalerOffered(missing)) return Fail("ForgetUpscaler kept the features or the upscaler");
    opti_::NoteUpscaler(full);

    // optiupscale.3: the ratio OptiScaler's menu asks for. Without the call (an OptiScaler whose struct ends before it,
    // a null entry, or an answer of 0), the pick's own: DLAA for the game's resolution.
    {
        using scene_feed::live_policy::DlssMode;
        const auto sameRatio = [](double a, double b) { return std::fabs(a - b) <= 1e-9 * (std::max)(1.0, std::fabs(b)); };
        if (!sameRatio(opti_::UpscalerRatio(DlssMode::eGame), 1.0) || !sameRatio(opti_::UpscalerRatio(DlssMode::ePerformance), 2.0))
            return Fail("an attach with a null ratio call");
        OptiFgAttach oldRatio = full;
        oldRatio.size = uint32_t(offsetof(OptiFgAttach, upscaleRatio));
        oldRatio.upscaleRatio = &FakeRatio;
        opti_::NoteUpscaler(oldRatio);
        if (!opti_::UpscalerOffered(missing) || !sameRatio(opti_::UpscalerRatio(DlssMode::eGame), 1.0)
            || !sameRatio(opti_::UpscalerRatio(DlssMode::eQuality), 1.5) || gRatioQuality != UINT32_MAX)
            return Fail("an attach that ends before the ratio call");
        OptiFgAttach withRatio = full;
        withRatio.upscaleRatio = &FakeRatio;
        opti_::NoteUpscaler(withRatio);
        if (!sameRatio(opti_::UpscalerRatio(DlssMode::eGame), 1.5) || gRatioQuality != OptiUpscaleQuality_Native
            || gLastContext != &gUpscaleContext)
            return Fail("the menu's ratio for the game's resolution");
        if (!sameRatio(opti_::UpscalerRatio(DlssMode::eBalanced), 1.5) || gRatioQuality != OptiUpscaleQuality_Balanced)
            return Fail("the menu's ratio for a picked quality");
        if (!sameRatio(opti_::UpscalerRatio(DlssMode::eUltraPerformance), 1.5) || gRatioQuality != OptiUpscaleQuality_UltraPerformance)
            return Fail("the menu's ratio for Ultra Performance");
        gRatioAnswer = 0.0f;
        if (!sameRatio(opti_::UpscalerRatio(DlssMode::ePerformance), 2.0) || !sameRatio(opti_::UpscalerRatio(DlssMode::eGame), 1.0))
            return Fail("a ratio of 0 from OptiScaler");
        gRatioAnswer = 1.5f;
        opti_::NoteUpscaler(full);
        if (!opti_::UpscalerOffered(missing) || *missing) return Fail("the attach's upscaler was not taken again");
    }

    // A frame as the composer leaves it, at the render size; the picture at 1280x720 for a 1920x1080 output.
    scene_feed::live::FeedFrame feedFrame{};
    feedFrame.depth = Token<ID3D12Resource>(0x1000);
    feedFrame.motion = Token<ID3D12Resource>(0x2000);
    feedFrame.width = 1280;
    feedFrame.height = 720;
    feedFrame.reversedKnown = feedFrame.reversed = true;
    feedFrame.jitterX = 0.25f;
    feedFrame.jitterY = -0.125f;
    feedFrame.reset = true;
    opti_::Upscale upscale;
    upscale.color = Token<ID3D12Resource>(0x3000);
    upscale.colorState = uint32_t(D3D12_RESOURCE_STATE_COMMON);
    upscale.renderWidth = 1280;
    upscale.renderHeight = 720;
    upscale.output = Token<ID3D12Resource>(0x4000);
    upscale.outputWidth = 1920;
    upscale.outputHeight = 1080;
    upscale.quality = scene_feed::live_policy::DlssQuality::eQuality;
    upscale.frameTimeMs = 16.5f;
    ID3D12GraphicsCommandList* const listToken = Token<ID3D12GraphicsCommandList>(0x5000);

    if (opti_::RunUpscaler(listToken, feedFrame, upscale) != opti_::Upscaled::eEvaluated || gUpscales != 1)
        return Fail("an evaluated upscale was not answered as one");
    const OptiUpscale& call = gLastCall;
    const uint32_t read = uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (gLastContext != &gUpscaleContext || call.size != sizeof(OptiUpscale) || call.commandList != listToken)
        return Fail("the call's context, size or list");
    if (call.flags != (OptiUpscale_AutoExposure | OptiUpscale_Reset | OptiUpscale_InvertedDepth))
        return Fail("the call's flags (auto exposure, reset, inverted depth; vectors not jittered, not HDR)");
    if (call.color.resource != upscale.color || call.color.state != upscale.colorState || call.color.width != 1280
        || call.color.height != 720)
        return Fail("the call's picture");
    if (call.depth.resource != feedFrame.depth || call.depth.state != read || call.depth.width != 1280
        || call.motion.resource != feedFrame.motion || call.motion.state != read || call.motion.height != 720)
        return Fail("the call's depth or vectors");
    if (call.output.resource != upscale.output || call.output.state != uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        || call.output.width != 1920 || call.output.height != 1080 || call.exposure.resource)
        return Fail("the call's output or exposure");
    if (call.renderWidth != 1280 || call.renderHeight != 720 || call.quality != OptiUpscaleQuality_Quality)
        return Fail("the call's render size or quality");
    if (!Near(call.motionScaleX, 1.0f) || !Near(call.motionScaleY, 1.0f) || !Near(call.jitterX, 0.25f)
        || !Near(call.jitterY, -0.125f) || !Near(call.preExposure, 1.0f) || !Near(call.frameTimeMs, 16.5f))
        return Fail("the call's vector scale, jitter, exposure or frame time");
    // FSR's convention for an inverted depth: near and far swapped; the stand-in's field of view.
    if (!Near(call.cameraNear, scene_feed::camera_matrix::kFar) || !Near(call.cameraFar, scene_feed::camera_matrix::kNear)
        || !Near(call.cameraVerticalFov, scene_feed::camera_matrix::kVerticalFov))
        return Fail("the call's near, far or field of view");
    if (std::strcmp(opti_::UpscalerName(), "TestUpscaler 1.2.3")) return Fail("what OptiScaler upscales with is not kept");

    gAnswer = OptiUpscaleResult_Skipped;
    gAnswerWhy = "busy";
    if (opti_::RunUpscaler(listToken, feedFrame, upscale) != opti_::Upscaled::eSkipped
        || std::strcmp(opti_::UpscalerWhy(), "busy"))
        return Fail("a skipped frame was not answered as one");
    gAnswer = OptiUpscaleResult_Failed;
    gAnswerWhy = "broken";
    if (opti_::RunUpscaler(listToken, feedFrame, upscale) != opti_::Upscaled::eFailed)
        return Fail("a failure was not answered as one");
    gAnswer = OptiUpscaleResult_Evaluated;
    gAnswerWhy = "";
    // Refused before OptiScaler is called: depth not at the render size, no quality.
    const int calls = gUpscales;
    feedFrame.width = 1920;
    if (opti_::RunUpscaler(listToken, feedFrame, upscale) != opti_::Upscaled::eFailed || gUpscales != calls
        || std::strcmp(opti_::UpscalerWhy(), "depth_not_at_render_size"))
        return Fail("a depth larger than the render size reached OptiScaler");
    feedFrame.width = 1280;
    upscale.quality = scene_feed::live_policy::DlssQuality::eNone;
    if (opti_::RunUpscaler(listToken, feedFrame, upscale) != opti_::Upscaled::eFailed || gUpscales != calls
        || std::strcmp(opti_::UpscalerWhy(), "quality"))
        return Fail("a frame without a quality reached OptiScaler");
    upscale.quality = scene_feed::live_policy::DlssQuality::eQuality;
    // Upright depth: near and far as they are.
    feedFrame.reversed = false;
    if (opti_::RunUpscaler(listToken, feedFrame, upscale) != opti_::Upscaled::eEvaluated
        || (gLastCall.flags & OptiUpscale_InvertedDepth) || !Near(gLastCall.cameraNear, scene_feed::camera_matrix::kNear))
        return Fail("an upright depth's call");
    const opti_::UpscaleCounts counts = opti_::UpscalerCounts();
    if (counts.evaluated != 2 || counts.skipped != 1 || counts.failed != 3) return Fail("the upscaler's counts");
    opti_::ReleaseUpscaler();
    if (gReleases != 1 || gLastContext != &gUpscaleContext) return Fail("the release did not reach OptiScaler");
    opti_::ForgetUpscaler();
    opti_::ReleaseUpscaler();
    if (gReleases != 1 || opti_::UpscalerOffered(missing)) return Fail("the upscaler outlived Forget");

    // ---- 2. a frame across
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, UINT(std::size(levels)), D3D11_SDK_VERSION,
            &device11, nullptr, &context)))
        return Skip("no WARP DirectX 11 device");
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(device11.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&adapter))) return Fail("the DirectX 11 device's adapter");
    ComPtr<ID3D12Device> device12;
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12)))) return Skip("no WARP DirectX 12 device");
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device12->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) return Fail("the DirectX 12 queue");
    gDevice12 = device12.Get();
    gQueue12 = queue.Get();
    // The game's back buffer, behind the chain it holds (2b).
    ComPtr<ID3D11Texture2D> back;
    if (!MakeColour(device11.Get(), kSize, back)) return Fail("the back buffer");
    FakeChain chain(back.Get());

    if (!opti_::Attach11(device11.Get(), context.Get(), &chain, device12.Get(), queue.Get(), kSize, kSize)) {
        ComPtr<ID3D11Device5> device5;
        if (FAILED(device11.As(&device5))) return Skip("WARP's DirectX 11 device has no shared fences here");
        return Skip("WARP does not share a fence between DirectX 11 and DirectX 12 on this machine");
    }
    if (gAttaches != 1) return Fail("the observer was not attached");

    scene_feed::live::SceneCapture capture{};
    if (opti_::Capture11(capture) || capture.depth) return Fail("a capture before any FrameEnd11");

    Shared first;
    if (!MakeShared(device11.Get(), context.Get(), 0.25f, first)) return Fail("the first shared texture");
    gDepth = {first.handle, 1, kSize, kSize, DXGI_FORMAT_R32_FLOAT};
    opti_::FrameEnd11(0, 0);
    if (gCaptures != 1) return Fail("FrameEnd11 did not finish the observer's frame");
    if (!opti_::Capture11(capture) || !capture.depth) {
        ComPtr<ID3D12Resource> probe;
        if (FAILED(device12->OpenSharedHandle(first.handle, IID_PPV_ARGS(&probe))))
            return Skip("WARP does not share textures between DirectX 11 and DirectX 12 on this machine");
        return Fail("Capture11 after FrameEnd11 has no depth");
    }
    if (capture.depthRead != DXGI_FORMAT_R32_FLOAT || !capture.depthFresh || capture.depthWidth != kSize || !capture.reversedKnown
        || !capture.reversed)
        return Fail("the capture does not carry the observer's description");
    float value = 0.0f;
    if (!ReadBack(device12.Get(), queue.Get(), capture.depth, value)) return Fail("reading the first texture back");
    if (!Near(value, 0.25f)) {
        std::printf("read %f\n", value);
        return Fail("the queue read the texture before DirectX 11 cleared it");
    }
    ID3D12Resource* const firstOpened = capture.depth;
    scene_feed::live::SceneCapture again{};
    if (opti_::Capture11(again)) return Fail("a second capture without a FrameEnd11");

    // The same texture again: the one already open.
    opti_::FrameEnd11(0, 0);
    if (!opti_::Capture11(capture) || capture.depth != firstOpened) return Fail("the same texture was opened again");

    // A changed FG context on the same device. The old queue has waited for the first texture above.
    // The new queue has to wait behind it, then carry all later interop waits and retirements.
    ComPtr<ID3D12CommandQueue> replacement, copyQueue;
    ComPtr<ID3D12Fence> handoff;
    if (FAILED(device12->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&replacement)))
        || FAILED(device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&handoff)))) return Fail("queue change fixture");
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (FAILED(device12->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&copyQueue)))) return Fail("copy queue fixture");
    uint64_t fenceValue = 0;
    DeviceLayer proxy(device12.Get()), outer(&proxy), peerProxy(device12.Get()), cycle(nullptr), unknown(nullptr);
    opti_::QueueDevice identity(device12.Get());
    opti_::PresentCheck result;
    const bool& changed = result.changed;
    const auto check = [&]() {
        return opti_::CheckPresent(present, identity, queue.Get(), handoff.Get(), fenceValue, result);
    };
    present.d3d12Queue = queue.Get();
    if (!check()) return Fail("accepted a missing back buffer");
    present.backBuffer = firstOpened;
    present.backBufferState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (!check()) return Fail("accepted a buffer in the wrong state");
    present.backBufferState = D3D12_RESOURCE_STATE_PRESENT;
    if (check() || changed || result.viaBase || fenceValue) return Fail("an unchanged queue required a handoff");
    {
        cycle.base = &cycle;
        bool viaBase = false;
        if (!identity.Matches(&outer, viaBase) || !viaBase) return Fail("wrapped buffer device");
        identity = opti_::QueueDevice(&outer);
        viaBase = false;
        if (!identity.Matches(&peerProxy, viaBase) || !viaBase) return Fail("different wrappers over one device");
        if (check() || !result.viaBase || changed || fenceValue) return Fail("wrapped queue and native back buffer");
        if (identity.Matches(&unknown, viaBase) || identity.Matches(&cycle, viaBase)
            || identity.Matches(queue.Get(), viaBase) || identity.Matches(nullptr, viaBase))
            return Fail("unverified owner or same-adapter non-device was accepted");
        identity = opti_::QueueDevice(&cycle);
        if (!check() || changed || fenceValue) return Fail("cyclic attachment");
        identity = opti_::QueueDevice(device12.Get());
        if (cycle.refs != 1 || outer.refs != 1 || proxy.refs != 1 || peerProxy.refs != 1 || unknown.refs != 1)
            return Fail("device identity reference leaked");
        MissingOwner missing;
        present.backBuffer = &missing;
        if (!check() || result.ownerResult != E_FAIL || changed || fenceValue) return Fail("unknown buffer owner");
        present.backBuffer = firstOpened;
        auto node = queue->GetDesc();
        node.NodeMask = 2;
        if (opti_::DirectNode(node, 1)) return Fail("node outside the adapter");
        node.NodeMask = 3;
        if (opti_::DirectNode(node, 2)) return Fail("multiple queue nodes");
        std::printf("OptiScaler device identity: public bases, cycles, missing owner and node checks passed\n");
    }
    present.d3d12Queue = nullptr;
    if (!check()) return Fail("accepted a missing queue");
    present.d3d12Queue = copyQueue.Get();
    if (!check() || changed || fenceValue) return Fail("moved to a copy queue");
    present.d3d12Queue = replacement.Get();
    identity = opti_::QueueDevice(&proxy);
    if (check() || !result.viaBase || !changed || fenceValue != 1 || !opti_::UseQueue11(replacement.Get()))
        return Fail("wrapped queue handoff");
    identity = opti_::QueueDevice(device12.Get());
    queue = replacement;
    gQueue12 = queue.Get();
    if (!ReadBack(device12.Get(), queue.Get(), firstOpened, value) || !Near(value, 0.25f)
        || handoff->GetCompletedValue() != fenceValue) return Fail("the replacement queue did not follow the first");
    if (check() || changed || fenceValue != 1) return Fail("repeated the queue handoff");

    // The observer made its texture again (a resize): a new generation is opened anew.
    Shared second;
    if (!MakeShared(device11.Get(), context.Get(), 0.75f, second)) return Fail("the second shared texture");
    gDepth = {second.handle, 2, kSize, kSize, DXGI_FORMAT_R32_FLOAT};
    opti_::FrameEnd11(0, 0);
    if (!opti_::Capture11(capture) || !capture.depth) return Fail("Capture11 after the second FrameEnd11");
    if (!ReadBack(device12.Get(), queue.Get(), capture.depth, value) || !Near(value, 0.75f))
        return Fail("the second texture's value");
    opti_::EndFrame11();
    if (gEndFrames != 1) return Fail("EndFrame11 did not reach the observer");
    opti_::FrameEnd11(0, 0);
    opti_::EndFrame11();   // the feed declined that present
    if (opti_::Capture11(again)) return Fail("a skipped present leaked its capture into the next frame");
    char line[600]{};
    opti_::Describe11(line, std::size(line));
    if (!std::strstr(line, "observer stub")) return Fail("Describe11 has no observer part");

    // ---- 2b. optiupscale.1: the scene event with OptiScaler's upscaler
    opti_::NoteUpscaler(full);
    // The camera finished in the back buffer: the target has its size, and the upscaled scene comes back over it.
    gCamera = back.Get();
    opti_::SceneEvent11(&OnScene);
    if (gHandled != 1) return Fail("the scene event did not reach the handler");
    if (!gHandlerWrote) return Fail("the handler could not write the target on DirectX 12");
    if (!gHandlerTarget || gHandlerScene.upsideDown || gHandlerScene.width != kSize)
        return Fail("the in-place event's target or scene");
    const D3D12_RESOURCE_DESC targetDesc = gHandlerTarget->GetDesc();
    if (targetDesc.Width != kSize || targetDesc.Height != kSize || targetDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
        return Fail("the target is not at the back buffer's size and the camera's format");
    if (std::strcmp(opti_::SceneWhy(), "in_place") || gRedirects)
        return Fail("the in-place event did not copy over the back buffer");
    uint32_t texel = 0;
    if (!ReadBack11(device11.Get(), context.Get(), back.Get(), texel)) return Fail("reading the back buffer back");
    if (texel != kUpscaled) {
        std::printf("read 0x%08X\n", texel);
        return Fail("the back buffer does not hold what the queue wrote");
    }
    // A render texture of the window's shape: the redirect opens on it, with the upscaled scene and the back buffer.
    ComPtr<ID3D11Texture2D> camera;
    if (!MakeColour(device11.Get(), kSize / 2, camera)) return Fail("the camera's render texture");
    gCamera = camera.Get();
    opti_::SceneEvent11(&OnScene);
    if (gHandled != 2 || !gHandlerScene.upsideDown || gHandlerScene.width != kSize / 2 || !gHandlerTarget)
        return Fail("the render texture's event");
    if (std::strcmp(opti_::SceneWhy(), "upscaled") || gRedirects != 1 || gRedirectCamera != camera.Get()
        || gRedirectTarget != back.Get() || !gRedirectUpscaled)
        return Fail("the redirect did not open on the camera, the upscaled scene and the back buffer");
    // A handler that did not upscale: nothing opens.
    gHandlerUpscales = false;
    opti_::SceneEvent11(&OnScene);
    if (std::strcmp(opti_::SceneWhy(), "prepared_render_texture") || gRedirects != 1)
        return Fail("an event without an upscale opened a redirect");
    // Without an upscaler the handler gets no target.
    gHandlerUpscales = true;
    opti_::ForgetUpscaler();
    opti_::SceneEvent11(&OnScene);
    if (gHandled != 4 || gHandlerTarget || gRedirects != 1) return Fail("an event without an upscaler had a target");
    gCamera = nullptr;

    // The scriptable pipeline's final draw gets a view. It still owns the
    // destination, and an offscreen pass of the same size must be ignored.
    opti_::NoteUpscaler(full);
    live11::ColourPass scale{};
    scale.picture = camera.Get();
    scale.width = scale.height = kSize / 2;
    scale.outputWidth = scale.outputHeight = kSize;
    scale.format = scale.outputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    ComPtr<ID3D11Texture2D> other;
    if (!MakeColour(device11.Get(), kSize, other)) return Fail("offscreen target");
    scale.output = other.Get();
    ComPtr<ID3D11ShaderResourceView> view;
    if (opti_::ScaleEvent11(scale, &OnScene, &view) || view || gHandled != 4) return Fail("offscreen scale");
    scale.output = back.Get();
    gHandlerUpscales = false;
    if (opti_::ScaleEvent11(scale, &OnScene, &view) || view) return Fail("failed scale replaced source");
    gHandlerUpscales = true;
    if (!opti_::ScaleEvent11(scale, &OnScene, &view) || !view || !gHandlerScene.upsideDown
        || std::strcmp(opti_::SceneWhy(), "unity_scale_draw")) return Fail("scale draw handoff");
    ComPtr<ID3D11Resource> scaledImage;
    view->GetResource(&scaledImage);
    ComPtr<ID3D11Texture2D> scaledTexture;
    if (FAILED(scaledImage.As(&scaledTexture)) || scaledTexture.Get() == back.Get()
        || !ReadBack11(device11.Get(), context.Get(), scaledTexture.Get(), texel) || texel != kUpscaled)
        return Fail("scale draw color");
    D3D11_TEXTURE2D_DESC nativeDesc{};
    scaledTexture->GetDesc(&nativeDesc);
    if (!gHandlerTarget || nativeDesc.Width != kSize || nativeDesc.Height != kSize || gHandlerScene.width != kSize / 2
        || gHandlerScene.height != kSize / 2 || gHandlerTarget->GetDesc().Width != kSize
        || gHandlerTarget->GetDesc().Height != kSize)
        return Fail("native overlay output and scaled URP scene were conflated");

    // The Unreal pixel pass reads packed HDR and writes FP16. A copy of
    // the packed source is never a substitute for the provider's typed output.
    ComPtr<ID3D11Texture2D> hdr, fp16;
    if (!MakeColour(device11.Get(), kSize, hdr, DXGI_FORMAT_R11G11B10_FLOAT)
        || !MakeColour(device11.Get(), kSize, fp16, DXGI_FORMAT_R16G16B16A16_FLOAT)) return Fail("HDR pair");
    live11::TaaPass taa{};
    taa.width = taa.height = taa.outputWidth = taa.outputHeight = kSize;
    taa.format = DXGI_FORMAT_R11G11B10_FLOAT;
    taa.picture = hdr.Get();
    taa.outputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    taa.output = other.Get();
    const int beforeTaa = gHandled;
    if (opti_::TaaEvent11(taa, &OnScene) || gHandled != beforeTaa) return Fail("unsupported mixed TAA target");
    taa.outputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    taa.output = fp16.Get();
    if (!opti_::TaaEvent11(taa, &OnScene) || !gHandlerWrote || gHandlerScene.upsideDown
        || gHandlerScene.format != taa.format || gHandlerTarget->GetDesc().Format != taa.outputFormat
        || !ReadBack11(device11.Get(), context.Get(), fp16.Get(), texel) || texel != kUpscaled)
        return Fail("mixed HDR TAA result did not reach the game texture");
    --taa.width;
    if (opti_::TaaEvent11(taa, &OnScene)) return Fail("partial mixed TAA pass");
    ++taa.width;

    // reshadescale.1: both passes with the textures naming a wrapper of the attached device, then one over another device.
    ComPtr<ID3D11Device> elsewhere;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &elsewhere, nullptr,
            nullptr)))
        return Fail("second DirectX 11 device");
    DeviceWrapper ours(device11.Get()), theirs(elsewhere.Get());
    const uint32_t noImage[kSize * kSize * 2] = {};
    context->UpdateSubresource(fp16.Get(), 0, nullptr, noImage, kSize * 8, 0);
    view.Reset();
    const int beforeWrapper = gHandled;
    if (!WriteGetDevice(camera.Get(), true)) return Fail("GetDevice's slot could not be written");
    gReported = &ours;
    ComPtr<ID3D11Device> named;
    fp16->GetDevice(&named);
    const bool stands = named.Get() == &ours;
    named.Reset();
    const bool taaTaken = opti_::TaaEvent11(taa, &OnScene) && gHandlerWrote && !std::strcmp(opti_::SceneWhy(), "taa");
    const bool scaleTaken = opti_::ScaleEvent11(scale, &OnScene, &view) && view && gHandlerWrote
        && !std::strcmp(opti_::SceneWhy(), "unity_scale_draw");
    const int whileOurs = gHandled;
    view.Reset();
    gReported = &theirs;
    const bool taaRefused = !opti_::TaaEvent11(taa, &OnScene) && !std::strcmp(opti_::SceneWhy(), "pass_device");
    const bool scaleRefused = !opti_::ScaleEvent11(scale, &OnScene, &view) && !view
        && !std::strcmp(opti_::SceneWhy(), "pass_device");
    gReported = nullptr;
    if (!WriteGetDevice(camera.Get(), false)) return Fail("GetDevice's slot could not be put back");
    if (!stands) return Fail("the textures did not name the wrapper");
    if (!taaTaken || !scaleTaken || whileOurs != beforeWrapper + 2) return Fail("a wrapper of the attached device was refused");
    if (!ReadBack11(device11.Get(), context.Get(), fp16.Get(), texel) || texel != kUpscaled)
        return Fail("the image did not reach the game's texture under a wrapper");
    if (!taaRefused || !scaleRefused || gHandled != whileOurs) return Fail("a wrapper over another device was accepted");
    if (ours.refs != 1 || theirs.refs != 1) return Fail("a wrapper's reference was kept");
    std::printf("wrapped DirectX 11 device passed\n");

    // taatone.1: a finished 8-bit picture, typeless as Prey's, whose pass writes floats. The picture crosses as stored,
    // the image comes back in the output's format, and the feed is told when it goes out of sRGB.
    ComPtr<ID3D11Texture2D> finished;
    if (!MakeColour(device11.Get(), kSize, finished, DXGI_FORMAT_R8G8B8A8_TYPELESS)) return Fail("typeless picture");
    taa.picture = finished.Get();
    taa.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    for (const bool decoded : {false, true}) {
        taa.decodedOutput = decoded;
        const uint32_t cleared[kSize * kSize * 2] = {};
        context->UpdateSubresource(fp16.Get(), 0, nullptr, cleared, kSize * 8, 0);
        if (!opti_::TaaEvent11(taa, &OnScene) || !gHandlerWrote || gHandlerScene.format != DXGI_FORMAT_R8G8B8A8_UNORM
            || gHandlerScene.decodeOutput != decoded || gHandlerTarget->GetDesc().Format != DXGI_FORMAT_R16G16B16A16_FLOAT
            || !ReadBack11(device11.Get(), context.Get(), fp16.Get(), texel) || texel != kUpscaled)
            return Fail("8-bit picture into a float TAA output");
    }
    // One format through: nothing to decode, whatever the pass says.
    ComPtr<ID3D11Texture2D> plain;
    if (!MakeColour(device11.Get(), kSize, plain, DXGI_FORMAT_R8G8B8A8_TYPELESS)) return Fail("typeless output");
    taa.output = plain.Get();
    taa.outputFormat = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    if (!opti_::TaaEvent11(taa, &OnScene) || gHandlerScene.decodeOutput || gHandlerTarget->GetDesc().Format != DXGI_FORMAT_R8G8B8A8_UNORM)
        return Fail("typeless pair of one family");
    taa.outputFormat = DXGI_FORMAT_R11G11B10_FLOAT;
    if (opti_::TaaEvent11(taa, &OnScene)) return Fail("8-bit picture into packed floats");

    // optistretch.1: a pass that writes a mask beside its picture (Titanfall 2) is drawn by the game, and DLSS's image is handed
    // out to go over it. Picture and output are typeless, and the pass names their plain format. The route refused every such
    // pass, and DLSS ran on the finished picture with the interface in it.
    ComPtr<ID3D11Texture2D> sceneHdr, maskedOutput;
    if (!MakeColour(device11.Get(), kSize, sceneHdr, DXGI_FORMAT_R16G16B16A16_TYPELESS)
        || !MakeColour(device11.Get(), kSize, maskedOutput, DXGI_FORMAT_R16G16B16A16_TYPELESS)) return Fail("typeless HDR pair");
    const uint32_t untouched[kSize * kSize * 2] = {};
    context->UpdateSubresource(maskedOutput.Get(), 0, nullptr, untouched, kSize * 8, 0);
    ComPtr<ID3D11ShaderResourceView> over;
    live11::TaaPass masked{};
    masked.width = masked.height = masked.outputWidth = masked.outputHeight = kSize;
    masked.picture = sceneHdr.Get();
    masked.output = maskedOutput.Get();
    masked.format = masked.outputFormat = masked.imageFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    masked.stretched = masked.beside = true;
    const int beforeMasked = gHandled;
    if (opti_::TaaEvent11(masked, &OnScene) || gHandled != beforeMasked || std::strcmp(opti_::SceneWhy(), "stretched"))
        return Fail("a pass with nowhere for the image to go was taken");
    masked.image = over.GetAddressOf();
    gHandlerUpscales = false;
    if (opti_::TaaEvent11(masked, &OnScene) || over) return Fail("an image was handed out for a pass DLSS did not run at");
    gHandlerUpscales = true;
    // At the full size, then with the scene in the picture's corner, as below DLAA.
    for (const UINT side : {kSize, kSize / 2}) {
        over.Reset();
        masked.width = masked.height = side;
        if (!opti_::TaaEvent11(masked, &OnScene) || !over || !gHandlerWrote || std::strcmp(opti_::SceneWhy(), "taa_stretched"))
            return Fail("a pass with a mask beside its picture was refused");
        ComPtr<ID3D11Resource> overImage;
        over->GetResource(&overImage);
        ComPtr<ID3D11Texture2D> overTexture;
        if (gHandlerScene.upsideDown || gHandlerScene.display || gHandlerScene.width != side || gHandlerScene.height != side
            || gHandlerScene.format != DXGI_FORMAT_R16G16B16A16_FLOAT || gHandlerTarget->GetDesc().Width != kSize
            || gHandlerTarget->GetDesc().Format != DXGI_FORMAT_R16G16B16A16_FLOAT || FAILED(overImage.As(&overTexture))
            || !ReadBack11(device11.Get(), context.Get(), overTexture.Get(), texel) || texel != kUpscaled)
            return Fail("the image handed out for a pass with a mask");
        if (!ReadBack11(device11.Get(), context.Get(), maskedOutput.Get(), texel) || texel)
            return Fail("the output of a pass the game draws itself was written");
    }
    // A pass smaller than the screen, stretched by a draw after it (Dunia): its output has the scene's size.
    ComPtr<ID3D11Texture2D> smallOutput;
    if (!MakeColour(device11.Get(), kSize / 2, smallOutput, DXGI_FORMAT_R16G16B16A16_FLOAT)) return Fail("small HDR output");
    masked.output = smallOutput.Get();
    over.Reset();
    if (opti_::TaaEvent11(masked, &OnScene) || over || std::strcmp(opti_::SceneWhy(), "pass_resource"))
        return Fail("a smaller output passed for one of the screen's size");
    masked.beside = false;
    if (!opti_::TaaEvent11(masked, &OnScene) || !over || !gHandlerWrote || gHandlerTarget->GetDesc().Width != kSize)
        return Fail("a pass the game stretches afterwards was refused");
    // Unity's draw after it still gets its own kind of image.
    view.Reset();
    if (!opti_::ScaleEvent11(scale, &OnScene, &view) || !view || !gHandlerScene.upsideDown
        || std::strcmp(opti_::SceneWhy(), "unity_scale_draw")) return Fail("Unity's scale draw after a stretched pass");
    std::printf("stretched anti-aliasing passes passed\n");
    opti_::ForgetUpscaler();

    // No host attach or FG callbacks. A write on the side queue may reach
    // the real back buffer only for a completed, current frame.
    opti_::NoteNgx();
    if (!opti_::UpscalerOffered(missing) || *missing || opti_::Features() != 0) return Fail("NGX-only capability");
    scale.output = other.Get();
    view.Reset();
    live11::verifiedNative = other.Get();
    live11::verifiedBack = camera.Get();
    if (opti_::ScaleEvent11(scale, &OnScene, &view) || view) return Fail("stale URP display accepted");
    live11::verifiedBack = back.Get();
    if (!opti_::ScaleEvent11(scale, &OnScene, &view) || !view || !gHandlerWrote
        || gHandlerScene.width != kSize / 2 || gHandlerTarget->GetDesc().Width != kSize)
        return Fail("verified URP intermediate via NGX-only route");
    live11::verifiedNative = live11::verifiedBack = nullptr;
    std::printf("URP independent NGX scaled scene and verified native target passed\n");
    scene_feed::live::SceneColor input{};
    const uint32_t original[kSize * kSize] = {0x8899aabbu};
    context->UpdateSubresource(back.Get(), 0, nullptr, original, kSize * 4, 0);
    if (!opti_::BeginPresent11(input) || !input.texture || input.width != kSize || input.height != kSize
        || !WriteTarget(input.texture) || !opti_::FinishPresent11(true)
        || !ReadBack11(device11.Get(), context.Get(), back.Get(), texel) || texel != kUpscaled)
        return Fail("independent NGX image did not cross back");
    opti_::EndFrame11();
    context->UpdateSubresource(back.Get(), 0, nullptr, original, kSize * 4, 0);
    if (!opti_::BeginPresent11(input) || !WriteTarget(input.texture) || !opti_::FinishPresent11(false)
        || !ReadBack11(device11.Get(), context.Get(), back.Get(), texel) || texel != original[0])
        return Fail("independent bypass changed the game's image");
    opti_::EndFrame11();
    opti_::ForgetUpscaler();
    if (opti_::UpscalerOffered(missing)) return Fail("independent NGX outlived detach");
    // ---- 3. detach
    opti_::Detach11();
    if (gDetaches != 1) return Fail("Detach11 did not let go of the observer");
    opti_::FrameEnd11(0, 0);
    if (opti_::Capture11(capture) || capture.depth) return Fail("a capture after Detach11");

    std::printf("live opti: all passed\n");
    return 0;
}
