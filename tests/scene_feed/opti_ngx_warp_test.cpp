// A host with the public D3D12 NGX exports and no FG provider. Exercise export
// resolution, handle ownership, the real fallback shader and resource states.
#include "scene_feed/opti_ngx.h"
#include "scene_feed/live_opti.h"
#include "optiscaler_host.h"
#include "optiscaler_plugin.h"
#include "single_module.h"
#include <nvsdk_ngx.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;
namespace ngx = scene_feed::opti_ngx;
namespace single_module
{
HMODULE LoadSystemModule(const wchar_t* name) noexcept { return LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); }
void Log(const wchar_t* text) noexcept { std::wprintf(L"%ls\n", text); }
}
extern "C" BOOL WINAPI MfgUnlockSampleFrameTelemetry() { return FALSE; }
namespace optiscaler_host
{
bool plugin = true;
HMODULE Module() noexcept { return GetModuleHandleW(nullptr); }
Route CurrentRoute() noexcept { return plugin ? Route::Plugin : Route::Proxy; }
bool IsOptiScalerImage(HMODULE module) noexcept { return module == Module(); }
}
namespace scene_feed::live_opti
{
bool SameObject(IUnknown* a, IUnknown* b) noexcept
{
    ComPtr<IUnknown> x, y;
    return a && b && SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&x))) && SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&y))) && x == y;
}
}

namespace
{
struct Map : NVSDK_NGX_Parameter
{
    unsigned width = 0, outWidth = 0;
    int flags = 0, reset = 0, quality = -1;
    float jitter = 0.0f;
    ID3D12Resource* output = nullptr;
    void Set(const char* key, unsigned value) override {
        if (!std::strcmp(key,NVSDK_NGX_Parameter_Width)) width = value;
        if (!std::strcmp(key,NVSDK_NGX_Parameter_OutWidth)) outWidth = value;
    }
    void Set(const char* key, int value) override {
        if (!std::strcmp(key,NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags)) flags = value;
        if (!std::strcmp(key,NVSDK_NGX_Parameter_Reset)) reset = value;
        if (!std::strcmp(key,NVSDK_NGX_Parameter_PerfQualityValue)) quality = value;
    }
    void Set(const char* key, float value) override {
        if (!std::strcmp(key,NVSDK_NGX_Parameter_Jitter_Offset_X)) jitter = value;
    }
    void Set(const char* key, ID3D12Resource* value) override {
        if (!std::strcmp(key,NVSDK_NGX_Parameter_Output)) output = value;
    }
    void Set(const char*, unsigned long long) override {}
    void Set(const char*, double) override {}
    void Set(const char*, void*) override {}
    void Set(const char*, ID3D11Resource*) override {}
#define UNUSED_GET(T) NVSDK_NGX_Result Get(const char*, T*) const override { return NVSDK_NGX_Result_Fail; }
    UNUSED_GET(unsigned long long)
    UNUSED_GET(unsigned)
    UNUSED_GET(int)
    UNUSED_GET(float)
    UNUSED_GET(double)
    UNUSED_GET(ID3D11Resource*)
    UNUSED_GET(ID3D12Resource*)
    UNUSED_GET(void*)
#undef UNUSED_GET
    void Reset() override {}
} params;
// The SDK leaves handles opaque. Only compare the identity the mock handed out.
uintptr_t token{};
NVSDK_NGX_Handle* const handle = reinterpret_cast<NVSDK_NGX_Handle*>(&token);
int inits = 0, creates = 0, evaluations = 0, releases = 0, destroys = 0;
bool fail = false;
}

extern "C" NVSDK_NGX_Result NVSDK_CONV FakeInit(unsigned long long, const wchar_t*, ID3D12Device* device,
    NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*)
{
    ++inits;
    return device && ngx::inside ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}
extern "C" NVSDK_NGX_Result NVSDK_CONV FakeParameters(NVSDK_NGX_Parameter** out)
{
    *out = &params;
    return NVSDK_NGX_Result_Success;
}
extern "C" NVSDK_NGX_Result NVSDK_CONV FakeCreate(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature feature,
    const NVSDK_NGX_Parameter* p, NVSDK_NGX_Handle** out)
{
    if (feature != NVSDK_NGX_Feature_SuperSampling || p != &params || params.width != 16 || params.outWidth != 32
        || !(params.flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) || !(params.flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted)
        || params.quality != NVSDK_NGX_PerfQuality_Value_MaxPerf) return NVSDK_NGX_Result_Fail;
    ++creates;
    ngx::NoteGameUpscale();
    *out = handle;
    return NVSDK_NGX_Result_Success;
}
extern "C" NVSDK_NGX_Result NVSDK_CONV FakeEvaluate(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle* h,
    const NVSDK_NGX_Parameter* p, PFN_NVSDK_NGX_ProgressCallback)
{
    if (h != handle || p != &params || !params.output || params.jitter != 0.25f) return NVSDK_NGX_Result_Fail;
    ++evaluations;
    return fail ? NVSDK_NGX_Result_Fail : NVSDK_NGX_Result_Success; // deliberately no writes
}
extern "C" NVSDK_NGX_Result NVSDK_CONV FakeRelease(NVSDK_NGX_Handle* h)
{
    ++releases;
    return h == handle ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}
extern "C" NVSDK_NGX_Result NVSDK_CONV FakeDestroy(NVSDK_NGX_Parameter* p)
{
    ++destroys;
    return p == &params && releases == destroys ? NVSDK_NGX_Result_Success : NVSDK_NGX_Result_Fail;
}

#define REQUIRE(expr) do { if (!(expr)) { std::printf("NGX-only test failed at %d: %s\n", __LINE__, #expr); return 1; } } while (0)
int main()
{
    optiscaler_host::plugin = false;
    REQUIRE(!ngx::Available());
    optiscaler_host::plugin = true;
    REQUIRE(ngx::Available());
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)))
        || FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return 77;
    auto* session = ngx::Open(device.Get());
    REQUIRE(session);
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC q{};
    REQUIRE(SUCCEEDED(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))));
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    REQUIRE(SUCCEEDED(device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device->CreateCommandList(0, q.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = desc.Height = 16;
    desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> color, depth, motion, output, readback;
    const auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
    const auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, rt, nullptr, IID_PPV_ARGS(&color))));
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, read, nullptr, IID_PPV_ARGS(&depth))));
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, read, nullptr, IID_PPV_ARGS(&motion))));
    desc.Width = desc.Height = 32;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, uav, nullptr, IID_PPV_ARGS(&output))));
    ComPtr<ID3D12DescriptorHeap> targets;
    D3D12_DESCRIPTOR_HEAP_DESC rtv{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    REQUIRE(SUCCEEDED(device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(&targets))));
    const auto target = targets->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color.Get(), nullptr, target);
    const float magenta[4] = {1,0,1,1};
    list->ClearRenderTargetView(target, magenta, 0, nullptr);
    OptiUpscale input{};
    input.size = sizeof(input);
    input.commandList = list.Get();
    input.quality = OptiUpscaleQuality_Performance;
    input.flags = OptiUpscale_InvertedDepth | OptiUpscale_AutoExposure;
    input.renderWidth = input.renderHeight = 16;
    input.jitterX = 0.25f;
    input.color = {color.Get(), rt, 16,16};
    input.depth = {depth.Get(), read, 16,16};
    input.motion = {motion.Get(), read, 16,16};
    input.output = {output.Get(), uav, 32,32};
    REQUIRE(ngx::Evaluate(*session, input, ngx::kSlots, desc.Format) && !creates);
    --input.motion.width;
    REQUIRE(ngx::Evaluate(*session, input, 0, desc.Format) && !creates);
    ++input.motion.width;
    REQUIRE(!ngx::Evaluate(*session, input, 0, desc.Format) && params.reset == 1);
    REQUIRE(!ngx::inside && !ngx::gameUpscaling && evaluations == 1 && creates == 1);
    input.flags |= OptiUpscale_Reset;
    REQUIRE(!ngx::Changing(*session, input));
    input.flags &= ~uint32_t(OptiUpscale_Reset);
    input.quality = OptiUpscaleQuality_Balanced;
    REQUIRE(ngx::Changing(*session, input) && ngx::Evaluate(*session, input, 1, desc.Format));
    input.quality = OptiUpscaleQuality_Performance;
    fail = true;
    REQUIRE(ngx::Evaluate(*session, input, 1, desc.Format) && evaluations == 2 && !params.reset);
    fail = false;
    REQUIRE(!ngx::Evaluate(*session, input, 2, desc.Format) && params.reset && evaluations == 3 && creates == 1);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {output.Get(), 0, uav, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = output.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&desc,0,1,0,&to.PlacedFootprint,nullptr,nullptr,&bytes);
    const auto pitch = to.PlacedFootprint.Footprint.RowPitch;
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr,IID_PPV_ARGS(&readback))));
    to.pResource = readback.Get();
    list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
    REQUIRE(SUCCEEDED(list->Close()));
    ID3D12CommandList* work[] = {list.Get()};
    queue->ExecuteCommandLists(1,work);
    ComPtr<ID3D12Fence> fence;
    REQUIRE(SUCCEEDED(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence))));
    HANDLE event = CreateEventW(nullptr,FALSE,FALSE,nullptr);
    REQUIRE(event && SUCCEEDED(queue->Signal(fence.Get(),1)) && SUCCEEDED(fence->SetEventOnCompletion(1,event))
        && WaitForSingleObject(event,5000) == WAIT_OBJECT_0 && fence->GetCompletedValue() == 1);
    CloseHandle(event);
    void* pixels = nullptr;
    REQUIRE(SUCCEEDED(readback->Map(0,nullptr,&pixels)));
    for (UINT y=0; y<32; ++y) for (UINT x=0; x<32; ++x)
        REQUIRE(reinterpret_cast<const UINT*>(static_cast<const BYTE*>(pixels)+pitch*y)[x] == 0xffff00ffu);
    readback->Unmap(0,nullptr);
    REQUIRE(ngx::Release(*session));
    ngx::Close(session);
    REQUIRE(!session && releases == 1 && destroys == 1 && inits == 1);
    ngx::NoteGameUpscale();
    REQUIRE(!ngx::Available() && !ngx::Open(device.Get()));
    std::puts("OptiScaler NGX-only WARP passed");
    return 0;
}
