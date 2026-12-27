// SceneFeed live: the DirectX 12 observer on a real (WARP) device, so its detours actually run.
//
// A small renderer plays the game. Each frame: a shadow pass into a square depth target, which has the most draws and
// is not the scene's; then the scene pass, depth cleared to 0 (reversed) beside an R16G16_FLOAT velocity target whose
// view reached its descriptor through a copy; then barriers that leave both readable, as a game leaves them for its
// post-processing. A second list plays the feed's: Capture records on it, it is executed, EndFrame closes the frame.
//
// After those frames come the frames of the sub-pixel jitter (SetJitter). They draw one rectangle whose right and
// bottom edges sit an eighth of a pixel from a column and a row of pixel centres, into the scene's depth and into a
// second depth target the way a pass after the scene's would, and read both back: with the offset off, on, changed
// between two lists of one frame, off again, and with the chain detached while a list still holds a moved viewport.
// The scene's rectangle has to move by exactly the offset, and the other one never.
//
// With --debug-layer the device is made with the Direct3D debug layer (exit 77 where it is not installed) and any
// error the layer stores fails the run. That is the check that every barrier the observer recorded named the state
// its texture was really in, and so that the game's textures end where they were found. WARP alone does not notice.
#include "scene_feed/live_d3d12.h"
#include "scene_feed/edge_lines.h"
#include "scene_feed/live.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/mip_bias_policy.h"
#include "single_module.h"
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace live12 = scene_feed::live12;

namespace
{
std::atomic<int> gFirstSubmits{0};
}

// What the observer calls outside itself.
namespace single_module
{
void Log(const wchar_t* text) noexcept { std::printf("%ls\n", text); }
}
namespace scene_feed::live
{
bool Wanted() noexcept { return true; }
void FirstSubmit() noexcept { gFirstSubmits.fetch_add(1, std::memory_order_relaxed); }
}

namespace
{
constexpr UINT kWidth = 640, kHeight = 360, kShadowSize = 512;
constexpr int kFrames = 6, kSceneDraws = 24, kShadowDraws = 40;
constexpr DXGI_FORMAT kVelocityFormat = DXGI_FORMAT_R16G16_FLOAT;
static_assert(kSceneDraws >= int(scene_feed::live_policy::kMinSceneDraws) && kShadowDraws > kSceneDraws);

// The jitter cases' rectangle runs from the target's top left corner to (kEdgeX, kEdgeY) pixels. A pixel is drawn when
// its centre is inside, and each edge is an eighth of a pixel from the centres it decides about, so a quarter of a
// pixel carries it across them:
//   as the game draws it      x < 100.375, y < 50.625   column 99 (centre 99.5) is in, column 100 (100.5) is out;
//                                                       rows 49 and 50 (centres 49.5, 50.5) are in
//   moved by (+0.25, -0.25)   x < 100.625, y < 50.375   column 100 is in as well, row 50 is out
//   moved by (-0.25, -0.25)   x < 100.125, y < 50.375   column 99 and row 49 only
// Corner() reads the pixels (99, 49), (100, 49), (99, 50), (100, 50) as bits 0 to 3: set where the rectangle is.
constexpr float kEdgeX = 100.375f, kEdgeY = 50.625f;
constexpr float kEdgeDepth = 0.5f, kSecondDepth = 0.75f;   // what the rectangle writes; a second list's, drawn over it
constexpr float kJitterX = 0.25f, kJitterY = -0.25f;
constexpr UINT kCornerX = 99, kCornerY = 49;
constexpr unsigned kCornerOwn = 0b0101, kCornerMoved = 0b0011;
// Two lists in one frame, the first moved by (+0.25, -0.25) and the second, drawn over it at its own depth, by
// (-0.25, -0.25): (99, 49) is the second's, (100, 49) is still the first's, and row 50 is neither's.
constexpr unsigned kCornerFirst = 0b0010, kCornerSecond = 0b0001;

const char kShaders[] = R"(
cbuffer Frame : register(b0) { float4 params; };
float4 SceneVS(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, params.x, 1.0);
}
float2 ScenePS(float4 position : SV_Position) : SV_Target
{
    return params.yz;
}
// Six vertices: the rectangle from the target's top left corner to the point params.zw, at depth params.x.
float4 DisplayPS(float4 position : SV_Position) : SV_Target
{
    return float4(params.yz,0,1);
}

float4 EdgeVS(uint id : SV_VertexID) : SV_Position
{
    uint corner = id < 3 ? id : 6 - id;
    float2 p = float2(corner & 1, corner >> 1);
    return float4(lerp(-1.0, params.z, p.x), lerp(1.0, params.w, p.y), params.x, 1.0);
}
)";

ID3D12InfoQueue* gInfoQueue = nullptr;   // the debug layer's, in a --debug-layer run

// Prints the errors the debug layer stored since the last call and returns how many there were.
int LayerErrors()
{
    if (!gInfoQueue) return 0;
    int errors = 0;
    const UINT64 count = gInfoQueue->GetNumStoredMessages();
    for (UINT64 index = 0; index < count; ++index)
    {
        SIZE_T length = 0;
        if (FAILED(gInfoQueue->GetMessage(index, nullptr, &length)) || !length) continue;
        std::vector<uint8_t> storage(length);
        D3D12_MESSAGE* const message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (FAILED(gInfoQueue->GetMessage(index, message, &length))) continue;
        if (message->Severity != D3D12_MESSAGE_SEVERITY_CORRUPTION && message->Severity != D3D12_MESSAGE_SEVERITY_ERROR) continue;
        std::printf("debug layer: %s\n", message->pDescription);
        ++errors;
    }
    gInfoQueue->ClearStoredMessages();
    return errors;
}

int Fail(const char* what)
{
    LayerErrors();   // whatever the layer has to say about it comes first
    std::printf("FAILED: %s\n", what);
    return 1;
}

int Skip(const char* what)
{
    std::printf("SKIPPED: %s\n", what);
    return 77;
}

ComPtr<ID3DBlob> Compile(const char* entry, const char* target)
{
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors)))
    {
        std::printf("shader %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return nullptr;
    }
    return code;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

ULONG References(IUnknown* object)
{
    object->AddRef();
    return object->Release();
}

struct Readback
{
    ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes = 0;
};

// Records the copy of a texture's first subresource into a buffer the CPU can read, between barriers out of `state`
// and back to it.
bool RecordReadback(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D12Resource* texture, D3D12_RESOURCE_STATES state, Readback& out, UINT sub = 0)
{
    const D3D12_RESOURCE_DESC desc = texture->GetDesc();
    device->GetCopyableFootprints(&desc, sub, 1, 0, &out.footprint, nullptr, nullptr, &out.bytes);
    if (!out.bytes || out.bytes == UINT64_MAX) return false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = out.bytes;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&out.buffer))))
        return false;
    auto leaving = Transition(texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    leaving.Transition.Subresource = sub;
    list->ResourceBarrier(1, &leaving);
    D3D12_TEXTURE_COPY_LOCATION destination{}, source{};
    destination.pResource = out.buffer.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = out.footprint;
    source.pResource = texture;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = sub;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    auto returning = Transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    returning.Transition.Subresource = sub;
    list->ResourceBarrier(1, &returning);
    return true;
}

// The texels of a readback of a format with four bytes a texel, rows packed.
bool Texels(const Readback& readback, std::vector<uint8_t>& texels)
{
    const UINT width = readback.footprint.Footprint.Width, height = readback.footprint.Footprint.Height;
    const size_t rowBytes = size_t(width) * 4;
    if (width != kWidth || height != kHeight || readback.footprint.Footprint.RowPitch < rowBytes) return false;
    void* mapped = nullptr;
    const D3D12_RANGE whole{0, SIZE_T(readback.bytes)};
    if (FAILED(readback.buffer->Map(0, &whole, &mapped)) || !mapped) return false;
    texels.resize(rowBytes * height);
    for (UINT y = 0; y < height; ++y)
        std::memcpy(texels.data() + rowBytes * y,
            static_cast<const uint8_t*>(mapped) + readback.footprint.Offset + size_t(y) * readback.footprint.Footprint.RowPitch, rowBytes);
    const D3D12_RANGE none{0, 0};
    readback.buffer->Unmap(0, &none);
    return true;
}

// The four pixels at the jitter cases' corner in a depth readback, as bits: set where the depth is `depth`.
unsigned Corner(const std::vector<uint8_t>& texels, float depth = kEdgeDepth)
{
    unsigned mask = 0;
    for (unsigned bit = 0; bit < 4; ++bit)
    {
        const size_t x = kCornerX + (bit & 1), y = kCornerY + (bit >> 1);
        float value = 0.0f;
        std::memcpy(&value, texels.data() + (y * kWidth + x) * 4, sizeof(value));
        if (std::fabs(value - depth) < 1e-4f) mask |= 1u << bit;
    }
    return mask;
}

// reshadedepth.1: ReShade's way with a DirectX 12 device. GetDevice on every texture (its slot written over in the class's
// table) answers with a wrapper that has an identity of its own. This one is an older ReShade's: no call hands out the wrapped
// device, private data goes through to it. Every other method refuses, so the observer is held to that one.
struct DeviceWrapper
{
    void* const* table = nullptr;
    ID3D12Device* device = nullptr;
    bool passes = true;             // false: a wrapper that says nothing of what is beneath it
    std::atomic<ULONG> references{1};
    static HRESULT STDMETHODCALLTYPE Query(DeviceWrapper* self, REFIID iid, void** result)
    {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D12Object) && iid != __uuidof(ID3D12Device)) return E_NOINTERFACE;
        ++self->references;
        *result = self;
        return S_OK;
    }
    static ULONG STDMETHODCALLTYPE AddReference(DeviceWrapper* self) { return ++self->references; }
    static ULONG STDMETHODCALLTYPE ReleaseReference(DeviceWrapper* self) { return --self->references; }
    static HRESULT STDMETHODCALLTYPE PrivateData(DeviceWrapper* self, REFGUID guid, UINT* size, void* data)
    {
        return self->passes ? self->device->GetPrivateData(guid, size, data) : DXGI_ERROR_NOT_FOUND;
    }
    static HRESULT STDMETHODCALLTYPE Refused() { return E_NOTIMPL; }
    // IUnknown's three, ID3D12Object's four and ID3D12Device's thirty-seven.
    static void* const* Table()
    {
        static void* entries[44]{};
        for (void*& entry : entries) entry = reinterpret_cast<void*>(&Refused);
        entries[0] = reinterpret_cast<void*>(&Query);
        entries[1] = reinterpret_cast<void*>(&AddReference);
        entries[2] = reinterpret_cast<void*>(&ReleaseReference);
        entries[3] = reinterpret_cast<void*>(&PrivateData);
        return entries;
    }
};
using GetDeviceCall = HRESULT(STDMETHODCALLTYPE*)(ID3D12Resource*, REFIID, void**);
GetDeviceCall gGetDevice = nullptr;    // the slot's own function while ReportWrapper stands there
DeviceWrapper* gReported = nullptr;    // what every texture names meanwhile
std::atomic<int> gReports{0};
HRESULT STDMETHODCALLTYPE ReportWrapper(ID3D12Resource* resource, REFIID iid, void** device)
{
    if (!gReported || iid != __uuidof(ID3D12Device)) return gGetDevice(resource, iid, device);
    ++gReports;
    return DeviceWrapper::Query(gReported, iid, device);
}
bool WriteGetDevice(ID3D12Resource* texture, bool wrapped)
{
    void** const slot = *reinterpret_cast<void***>(texture) + 7;   // after IUnknown's three and ID3D12Object's four
    DWORD before = 0, ignored = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &before)) return false;
    if (wrapped) gGetDevice = reinterpret_cast<GetDeviceCall>(*slot);
    *slot = wrapped ? reinterpret_cast<void*>(&ReportWrapper) : reinterpret_cast<void*>(gGetDevice);
    return VirtualProtect(slot, sizeof(*slot), before, &ignored) != FALSE;
}

int Run(bool checked)
{
    if (checked)
    {
        ComPtr<ID3D12Debug> debug;
        if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) || !debug) return Skip("the Direct3D debug layer is not installed");
        debug->EnableDebugLayer();
    }
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return Skip("no DXGI factory");
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) return Skip("no WARP adapter");
    // The settings pass precedes the runtime. A later enumeration must still observe device creation
    // before the game can cache its root signatures, pipelines or views. A repeated enumeration is harmless.
    live12::testing::WatchBeforeRuntime();
    if (live12::testing::HooksPlaced()) return Fail("observed a device before loading the runtime");
    SetLastError(ERROR_RETRY);
    live12::WatchDeviceCreation();
    if (GetLastError() != ERROR_RETRY) return Fail("the device watch changed the caller's last error");
    live12::WatchDeviceCreation();
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return Skip("no Direct3D 12 device on WARP");
    if (!live12::testing::HooksPlaced()) return Fail("the early enumeration lost the D3D12 device watch");

    ComPtr<ID3D12InfoQueue> infoQueue;
    struct InfoQueueScope { ~InfoQueueScope() { gInfoQueue = nullptr; } } infoQueueScope;
    if (checked)
    {
        if (FAILED(device.As(&infoQueue)) || !infoQueue) return Skip("the debug layer gave the device no info queue");
        // Only errors are kept, so nothing else can push one out of the queue.
        D3D12_MESSAGE_SEVERITY quiet[] = {D3D12_MESSAGE_SEVERITY_WARNING, D3D12_MESSAGE_SEVERITY_INFO, D3D12_MESSAGE_SEVERITY_MESSAGE};
        D3D12_INFO_QUEUE_FILTER filter{};
        filter.DenyList.NumSeverities = UINT(std::size(quiet));
        filter.DenyList.pSeverityList = quiet;
        infoQueue->PushStorageFilter(&filter);
        gInfoQueue = infoQueue.Get();
    }

    // The gateway's call, with the hooks already in: it has to be harmless.
    live12::OnDevice(device.Get());
    if (live12::Attached()) return Fail("attached before Attach");

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) return Fail("queue");

    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameter.Constants.ShaderRegister = 0;
    parameter.Constants.Num32BitValues = 4;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 1;
    rootDesc.pParameters = &parameter;
    ComPtr<ID3DBlob> rootBlob, rootErrors;
    ComPtr<ID3D12RootSignature> rootSignature;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &rootErrors))
        || FAILED(device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(&rootSignature))))
        return Fail("root signature");

    const auto sceneVs = Compile("SceneVS", "vs_5_0"), scenePs = Compile("ScenePS", "ps_5_0"), edgeVs = Compile("EdgeVS", "vs_5_0");
    if (!sceneVs || !scenePs || !edgeVs) return Fail("shaders");

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = rootSignature.Get();
    pipeline.VS = {sceneVs->GetBufferPointer(), sceneVs->GetBufferSize()};
    for (D3D12_RENDER_TARGET_BLEND_DESC& blend : pipeline.BlendState.RenderTarget)
    {
        blend.SrcBlend = D3D12_BLEND_ONE;
        blend.DestBlend = D3D12_BLEND_ZERO;
        blend.BlendOp = D3D12_BLEND_OP_ADD;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_ZERO;
        blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    pipeline.SampleMask = UINT_MAX;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.DepthStencilState.DepthEnable = TRUE;
    pipeline.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pipeline.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    pipeline.DepthStencilState.BackFace = pipeline.DepthStencilState.FrontFace;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pipeline.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> shadowPipeline, scenePipeline;
    // The shadow pass writes depth and nothing else.
    if (FAILED(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&shadowPipeline)))) return Fail("shadow pipeline");
    pipeline.PS = {scenePs->GetBufferPointer(), scenePs->GetBufferSize()};
    pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pipeline.NumRenderTargets = 1;
    pipeline.RTVFormats[0] = kVelocityFormat;
    if (FAILED(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&scenePipeline)))) return Fail("scene pipeline");
    // The jitter cases' rectangle: depth only, written wherever it lands, so a readback shows exactly what it covered.
    ComPtr<ID3D12PipelineState> edgePipeline;
    pipeline.VS = {edgeVs->GetBufferPointer(), edgeVs->GetBufferSize()};
    pipeline.PS = {};
    pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipeline.NumRenderTargets = 0;
    pipeline.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    if (FAILED(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&edgePipeline)))) return Fail("edge pipeline");

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const auto texture = [&](UINT wide, UINT high, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial,
                             const D3D12_CLEAR_VALUE* clear, ComPtr<ID3D12Resource>& made) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = wide;
        desc.Height = high;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, initial, clear, IID_PPV_ARGS(&made)));
    };
    D3D12_CLEAR_VALUE farReversed{}, farForward{};
    farReversed.Format = DXGI_FORMAT_D32_FLOAT;
    farReversed.DepthStencil.Depth = 0.0f;
    farForward.Format = DXGI_FORMAT_D32_FLOAT;
    farForward.DepthStencil.Depth = 1.0f;
    // Typeless like a game's: the copies have to take the family from the texture and the format from the view.
    ComPtr<ID3D12Resource> sceneDepth, velocity, shadow;
    if (!texture(kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &farReversed, sceneDepth)
        || !texture(kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, velocity)
        || !texture(kShadowSize, kShadowSize, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &farForward, shadow))
        return Fail("targets");
    // For the jitter cases: a second depth target the size of the scene's, which a pass after the scene's draws to.
    // Nothing touches it in the frames before them.
    ComPtr<ID3D12Resource> otherDepth;
    if (!texture(kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &farForward, otherDepth))
        return Fail("second depth target");

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeapDesc.NumDescriptors = 2;
    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvHeapDesc.NumDescriptors = 3;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    if (FAILED(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap))) || FAILED(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap))))
        return Fail("descriptor heaps");
    const UINT rtvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT dsvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const D3D12_CPU_DESCRIPTOR_HANDLE velocityRtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE stagingRtv{velocityRtv.ptr + rtvIncrement};
    const D3D12_CPU_DESCRIPTOR_HANDLE sceneDsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE shadowDsv{sceneDsv.ptr + dsvIncrement};
    const D3D12_CPU_DESCRIPTOR_HANDLE otherDsv{shadowDsv.ptr + dsvIncrement};

    // Views are made long before the first frame, while no chain is attached: only the device hooks see them. The
    // velocity view reaches the slot it is bound from by a descriptor copy, which the observer has to follow.
    D3D12_RENDER_TARGET_VIEW_DESC velocityView{};
    velocityView.Format = kVelocityFormat;
    velocityView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(velocity.Get(), &velocityView, stagingRtv);
    device->CopyDescriptorsSimple(1, velocityRtv, stagingRtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_DEPTH_STENCIL_VIEW_DESC sceneView{};
    sceneView.Format = DXGI_FORMAT_D32_FLOAT;
    sceneView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(sceneDepth.Get(), &sceneView, sceneDsv);
    device->CreateDepthStencilView(shadow.Get(), nullptr, shadowDsv);
    device->CreateDepthStencilView(otherDepth.Get(), &sceneView, otherDsv);

    ComPtr<ID3D12CommandAllocator> allocator, feedAllocator;
    ComPtr<ID3D12GraphicsCommandList> list, feedList;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(list->Close())
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&feedAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, feedAllocator.Get(), nullptr, IID_PPV_ARGS(&feedList)))
        || FAILED(feedList->Close())
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return Fail("lists and fence");
    const HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent) return Fail("event");
    UINT64 fenceValue = 0;
    const auto drain = [&]() {
        if (FAILED(queue->Signal(fence.Get(), ++fenceValue))) return false;
        if (fence->GetCompletedValue() >= fenceValue) return true;
        return SUCCEEDED(fence->SetEventOnCompletion(fenceValue, fenceEvent)) && WaitForSingleObject(fenceEvent, 10000) == WAIT_OBJECT_0;
    };

    const ULONG depthReferences = References(sceneDepth.Get()), velocityReferences = References(velocity.Get());
    // The chain is the feed's business: the observer is given it and never calls it.
    static void* chainStub[1] = {};
    IDXGISwapChain* const chain = reinterpret_cast<IDXGISwapChain*>(chainStub);
    if (!live12::Attach(chain, queue.Get(), kWidth, kHeight)) return Fail("Attach");
    if (!live12::Attached()) return Fail("not attached after Attach");
    ComPtr<ID3D12CommandQueue> nextQueue;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&nextQueue)))
        || live12::UseQueue(nullptr) || !live12::UseQueue(nextQueue.Get()) || !live12::UseQueue(queue.Get()))
        return Fail("the observer could not follow a replacement direct queue");
    char line[640]{};
    live12::Describe(line, sizeof(line));
    if (!line[0]) return Fail("Describe is empty before the first frame");
    std::printf("%s\n", line);

    D3D12_VIEWPORT sceneViewport{}, shadowViewport{};
    sceneViewport.Width = float(kWidth);
    sceneViewport.Height = float(kHeight);
    sceneViewport.MaxDepth = 1.0f;
    shadowViewport.Width = float(kShadowSize);
    shadowViewport.Height = float(kShadowSize);
    shadowViewport.MaxDepth = 1.0f;
    const D3D12_RECT sceneScissor{0, 0, LONG(kWidth), LONG(kHeight)};
    const D3D12_RECT shadowScissor{0, 0, LONG(kShadowSize), LONG(kShadowSize)};
    const D3D12_RESOURCE_STATES depthResting = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES velocityResting = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    scene_feed::live::SceneCapture capture;
    int freshDepth = 0, freshVelocity = 0;
    for (int index = 0; index < kFrames; ++index)
    {
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), shadowPipeline.Get()))) return Fail("reset");
        if (index > 0)
        {
            const D3D12_RESOURCE_BARRIER entering[2] = {
                Transition(sceneDepth.Get(), depthResting, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                Transition(velocity.Get(), velocityResting, D3D12_RESOURCE_STATE_RENDER_TARGET)};
            list->ResourceBarrier(2, entering);
        }
        list->SetGraphicsRootSignature(rootSignature.Get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        // The decoy: more draws than the scene has, into a depth target that is not the scene's size.
        const float shadowParams[4] = {0.5f, 0.0f, 0.0f, 0.0f};
        list->SetGraphicsRoot32BitConstants(0, 4, shadowParams, 0);
        list->RSSetViewports(1, &shadowViewport);
        list->RSSetScissorRects(1, &shadowScissor);
        list->OMSetRenderTargets(0, nullptr, FALSE, &shadowDsv);
        list->ClearDepthStencilView(shadowDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        for (int draw = 0; draw < kShadowDraws; ++draw) list->DrawInstanced(3, 1, 0, 0);

        // The scene: reversed depth, a different value every frame, and a constant velocity.
        const float sceneParams[4] = {0.25f + 0.01f * float(index), 0.5f, -0.25f, 0.0f};
        list->SetPipelineState(scenePipeline.Get());
        list->SetGraphicsRoot32BitConstants(0, 4, sceneParams, 0);
        list->RSSetViewports(1, &sceneViewport);
        list->RSSetScissorRects(1, &sceneScissor);
        list->OMSetRenderTargets(1, &velocityRtv, FALSE, &sceneDsv);
        list->ClearDepthStencilView(sceneDsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
        for (int draw = 0; draw < kSceneDraws; ++draw) list->DrawInstanced(3, 1, 0, 0);

        const D3D12_RESOURCE_BARRIER leaving[2] = {
            Transition(sceneDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, depthResting),
            Transition(velocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, velocityResting)};
        list->ResourceBarrier(2, leaving);
        if (FAILED(list->Close())) return Fail("close");
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);

        // The feed's part of the frame, as live.cpp does it at Present.
        if (FAILED(feedAllocator->Reset()) || FAILED(feedList->Reset(feedAllocator.Get(), nullptr))) return Fail("feed reset");
        const bool kept = live12::Capture(feedList.Get(), capture);
        if (FAILED(feedList->Close())) return Fail("feed close");
        ID3D12CommandList* const feedLists[] = {feedList.Get()};
        queue->ExecuteCommandLists(1, feedLists);
        live12::EndFrame();
        if (!drain()) return Fail("GPU wait");
        if (kept != (capture.depth || capture.velocity)) return Fail("Capture's return value does not match what it filled");
        if (capture.depthFresh) ++freshDepth;
        if (capture.velocityFresh) ++freshVelocity;
    }

    // The picks are made at the end of the first frame, so every frame after it has copies.
    if (gFirstSubmits.load() != kFrames) return Fail("FirstSubmit did not come once per frame");
    if (freshDepth < kFrames - 2 || freshVelocity < kFrames - 2) return Fail("the picks were not copied on most frames");
    if (!capture.depth || !capture.depthFresh) return Fail("no depth copy on the last frame");
    if (capture.depth == sceneDepth.Get() || capture.depth == shadow.Get()) return Fail("the depth handed over is the game's own texture");
    if (capture.depthWidth != kWidth || capture.depthHeight != kHeight) return Fail("the shadow map was picked, or the depth copy has the wrong size");
    if (capture.depthRead != DXGI_FORMAT_R32_FLOAT) return Fail("the depth read format");
    if (!capture.reversedKnown || !capture.reversed) return Fail("reversed depth was not recognised from the clear to 0");
    if (capture.depthDraws != uint32_t(kSceneDraws) || !capture.depthKey) return Fail("the depth pick's draws or key");
    if (capture.depthTargets != 1) return Fail("the count of scene-sized depth targets");
    if (!capture.velocity || !capture.velocityFresh) return Fail("no velocity copy on the last frame");
    if (capture.velocity == velocity.Get()) return Fail("the velocity handed over is the game's own texture");
    if (capture.velocityWidth != kWidth || capture.velocityHeight != kHeight || capture.velocityFormat != kVelocityFormat)
        return Fail("the velocity copy's size or format");
    if (capture.velocityDraws != uint32_t(kSceneDraws) || !capture.velocityKey || capture.velocityKey == capture.depthKey)
        return Fail("the velocity pick's draws or key");
    if (capture.velocityCandidates != 1) return Fail("the count of velocity candidates");
    if (capture.jittered || capture.jitterMixed || capture.jitterX != 0.0f || capture.jitterY != 0.0f) return Fail("a frame nobody jittered reports an offset");
    const D3D12_RESOURCE_DESC depthCopyDesc = capture.depth->GetDesc();
    const UINT depthCopyFlags = UINT(depthCopyDesc.Flags);
    if (depthCopyDesc.Format != DXGI_FORMAT_R32_TYPELESS || !(depthCopyFlags & UINT(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        || (depthCopyFlags & UINT(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)))
        return Fail("the depth copy is not a readable depth texture of the typeless family");

    // The line for the log: the picks with their draws and clears, the states the game left them in, and the decoy.
    live12::Describe(line, sizeof(line));
    std::printf("%s\n", line);
    if (!line[0]) return Fail("Describe is empty");
    char expected[96]{};
    std::snprintf(expected, sizeof(expected), "draws=%d clears=1 tail=%d state=0x%X rev=1", kSceneDraws, kSceneDraws, UINT(depthResting));
    if (!std::strstr(line, expected)) return Fail("Describe: the depth pick's draws, clears, state or direction");
    std::snprintf(expected, sizeof(expected), "R16G16_FLOAT draws=%d state=0x%X", kSceneDraws, UINT(velocityResting));
    if (!std::strstr(line, expected)) return Fail("Describe: the velocity pick's format, draws or state");
    std::snprintf(expected, sizeof(expected), "other=%ux%u:%d", kShadowSize, kShadowSize, kShadowDraws);
    if (!std::strstr(line, expected)) return Fail("Describe: the shadow map is not named as the busiest depth target of another size");
    if (!std::strstr(line, "skip=-/-") || !std::strstr(line, "unseen=0")) return Fail("Describe reports a skip or a list that was not seen");

    // The copies against the game's textures, read back while the observer still owns them.
    if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return Fail("readback reset");
    Readback depthSource, depthCopy, velocitySource, velocityCopy;
    if (!RecordReadback(device.Get(), list.Get(), sceneDepth.Get(), depthResting, depthSource)
        || !RecordReadback(device.Get(), list.Get(), capture.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, depthCopy)
        || !RecordReadback(device.Get(), list.Get(), velocity.Get(), velocityResting, velocitySource)
        || !RecordReadback(device.Get(), list.Get(), capture.velocity, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, velocityCopy))
        return Fail("readback");
    if (FAILED(list->Close())) return Fail("readback close");
    ID3D12CommandList* const readbackLists[] = {list.Get()};
    queue->ExecuteCommandLists(1, readbackLists);
    if (!drain()) return Fail("GPU wait for the readback");

    std::vector<uint8_t> sourceTexels, copyTexels;
    if (!Texels(depthSource, sourceTexels) || !Texels(depthCopy, copyTexels)) return Fail("depth readback");
    if (sourceTexels != copyTexels) return Fail("the depth copy differs from the game's depth");
    const float expectedDepth = 0.25f + 0.01f * float(kFrames - 1);
    for (const size_t texel : {size_t(0), size_t(kHeight / 2) * kWidth + kWidth / 2, size_t(kWidth) * kHeight - 1})
    {
        float value = 0.0f;
        std::memcpy(&value, copyTexels.data() + texel * 4, sizeof(value));
        if (std::fabs(value - expectedDepth) > 1e-4f) return Fail("the depth copy does not hold the depth the last frame drew");
    }
    if (!Texels(velocitySource, sourceTexels) || !Texels(velocityCopy, copyTexels)) return Fail("velocity readback");
    if (sourceTexels != copyTexels) return Fail("the velocity copy differs from the game's velocity");
    for (const size_t texel : {size_t(0), size_t(kHeight / 2) * kWidth + kWidth / 2, size_t(kWidth) * kHeight - 1})
    {
        // 0.5 and -0.25 as half floats.
        uint16_t halves[2]{};
        std::memcpy(halves, copyTexels.data() + texel * 4, sizeof(halves));
        if (halves[0] != 0x3800 || halves[1] != 0xB400) return Fail("the velocity copy does not hold the velocity the scene drew");
    }

    // Both attachments are destroyed before this list is submitted. The
    // output descriptor is overwritten after binding and before drawing.
    // All three retained resources must describe this execution only.
    {
        live12::SetGameEffects(true,false);
        auto display = pipeline;
        const auto displayShader = Compile("DisplayPS","ps_5_0");
        if (!displayShader) return Fail("display PS");
        display.DepthStencilState.DepthEnable = FALSE;
        display.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        display.DSVFormat = DXGI_FORMAT_UNKNOWN;
        display.VS = {sceneVs->GetBufferPointer(),sceneVs->GetBufferSize()};
        display.PS = {displayShader->GetBufferPointer(),displayShader->GetBufferSize()};
        display.NumRenderTargets = 1;
        display.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        ComPtr<ID3D12PipelineState> opaque, alpha;
        if (FAILED(device->CreateGraphicsPipelineState(&display,IID_PPV_ARGS(&opaque)))) return Fail("opaque output pipeline");
        display.BlendState.RenderTarget[0].BlendEnable = TRUE;
        display.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        if (FAILED(device->CreateGraphicsPipelineState(&display,IID_PPV_ARGS(&alpha)))) return Fail("alpha output pipeline");
        ComPtr<ID3D12Resource> output;
        if (!texture(kWidth,kHeight,display.RTVFormats[0],D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,nullptr,output)) return Fail("screen layer texture");
        live12::PresentedTexture(output.Get());
        for (unsigned index = 0; index < 5; ++index) {
            const UINT x = index == 3 ? 92u : index == 4 ? 56u : 0u;
            const UINT y = index == 3 ? 50u : index == 4 ? 38u : 0u;
            const UINT width = index == 3 ? 320u : index == 4 ? 480u : kWidth;
            const UINT height = index == 3 ? 180u : index == 4 ? 270u : kHeight;
            const D3D12_VIEWPORT region{float(x),float(y),float(width),float(height),0,1};
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),scenePipeline.Get()))) return Fail("preclear reset");
            D3D12_RESOURCE_BARRIER entering[] = {
                Transition(sceneDepth.Get(),depthResting,D3D12_RESOURCE_STATE_DEPTH_WRITE),
                Transition(velocity.Get(),velocityResting,D3D12_RESOURCE_STATE_RENDER_TARGET),
                Transition(output.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET)};
            list->ResourceBarrier(3,entering);
            const float clear[4] = {};
            const float sceneData[] = {0.375f+0.125f*float(index),0.5f,-0.25f,1.0f};
            list->SetGraphicsRootSignature(rootSignature.Get());
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->RSSetViewports(1,&region);
            list->RSSetScissorRects(1,&sceneScissor);
            list->SetGraphicsRoot32BitConstants(0,4,sceneData,0);
            list->OMSetRenderTargets(1,&velocityRtv,FALSE,&sceneDsv);
            list->ClearDepthStencilView(sceneDsv,D3D12_CLEAR_FLAG_DEPTH,0.f,0,0,nullptr);
            if (x) list->ClearRenderTargetView(velocityRtv,clear,0,nullptr);
            for (int draw = 0; draw < kSceneDraws; ++draw) list->DrawInstanced(3,1,0,0);
            list->OMSetRenderTargets(0,nullptr,FALSE,nullptr);
            // An unrelated later viewport must not change the segment we kept.
            list->RSSetViewports(1,&sceneViewport);
            list->ClearDepthStencilView(sceneDsv,D3D12_CLEAR_FLAG_DEPTH,0.f,0,0,nullptr);
            list->ClearRenderTargetView(velocityRtv,clear,0,nullptr);
            device->CreateRenderTargetView(output.Get(),nullptr,stagingRtv);
            list->OMSetRenderTargets(1,&stagingRtv,FALSE,nullptr);
            device->CreateRenderTargetView(velocity.Get(),&velocityView,stagingRtv);
            list->SetPipelineState(opaque.Get());
            list->DrawInstanced(3,1,0,0);
            const float overlayData[] = {0.5f,0.875f,0.5f,1.f};
            list->SetGraphicsRoot32BitConstants(0,4,overlayData,0);
            list->SetPipelineState(alpha.Get());
            list->DrawInstanced(6,1,0,0);
            if (index == 1) {
                list->SetPipelineState(opaque.Get());
                list->DrawInstanced(3,1,0,0);
            }
            for (auto& item : entering) std::swap(item.Transition.StateBefore,item.Transition.StateAfter);
            list->ResourceBarrier(3,entering);
            if (FAILED(list->Close())) return Fail("preclear close");
            ID3D12CommandList* execute[] = {list.Get()};
            queue->ExecuteCommandLists(1,execute);
            live12::PresentedTexture(index >= 2 ? nullptr : output.Get());
            if (FAILED(feedAllocator->Reset()) || FAILED(feedList->Reset(feedAllocator.Get(),nullptr))) return Fail("preclear observer");
            live12::Capture(feedList.Get(),capture);
            live12::Describe(line,sizeof(line));
            std::printf("DX12 preclear frame %u: depth %d, motion %d, layer %d, %s\n",index,
                int(capture.depthFresh),int(capture.velocityFresh),int(capture.beforeUi!=nullptr),line);
            if (!capture.depthFresh || !capture.velocityFresh || !capture.reversedKnown || !capture.reversed
                || capture.depthDraws != kSceneDraws || capture.velocityDraws != kSceneDraws) return Fail("preclear attachments");
            if (capture.depthLeft != x || capture.depthTop != y || capture.depthWidth != width || capture.depthHeight != height
                || capture.velocityLeft != x || capture.velocityTop != y || capture.velocityWidth != width || capture.velocityHeight != height)
                return Fail("wrong surviving DX12 depth or velocity region");
            if (bool(capture.beforeUi) != (index == 0)) return Fail("display identity or opacity");
            Readback beforeDepth,beforeMotion,beforeOverlay,actual,afterDepth,afterMotion;
            constexpr auto readable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!RecordReadback(device.Get(),feedList.Get(),capture.depth,readable,beforeDepth)
                || !RecordReadback(device.Get(),feedList.Get(),capture.velocity,readable,beforeMotion)
                || !RecordReadback(device.Get(),feedList.Get(),sceneDepth.Get(),depthResting,afterDepth)
                || !RecordReadback(device.Get(),feedList.Get(),velocity.Get(),velocityResting,afterMotion)
                || (capture.beforeUi && !RecordReadback(device.Get(),feedList.Get(),capture.beforeUi,readable,beforeOverlay))
                || !RecordReadback(device.Get(),feedList.Get(),output.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,actual))
                return Fail("preclear readbacks");
            if (FAILED(feedList->Close())) return Fail("preclear observer close");
            execute[0] = feedList.Get();
            queue->ExecuteCommandLists(1,execute);
            live12::EndFrame();
            if (!drain()) return Fail("preclear drain");
            std::vector<uint8_t> depthBytes, vectorBytes, before, after, zeroDepth, zeroMotion;
            if (!Texels(beforeDepth,depthBytes) || !Texels(beforeMotion,vectorBytes) || !Texels(actual,after)
                || !Texels(afterDepth,zeroDepth) || !Texels(afterMotion,zeroMotion)
                || (!index && !Texels(beforeOverlay,before))) return Fail("preclear map");
            for (size_t p = 0; p < depthBytes.size(); p+=4) {
                const uint16_t expected[] = {0x3800,0xB400};
                const auto column = (p / 4) % kWidth, row = (p / 4) / kWidth;
                const bool inside = column >= x && column < x+width && row >= y && row < y+height;
                if (std::memcmp(depthBytes.data()+p,inside ? sceneData : clear,4)
                    || (inside ? std::memcmp(vectorBytes.data()+p,expected,4) : std::memcmp(vectorBytes.data()+p,clear,4))
                    || std::memcmp(zeroDepth.data()+p,clear,4) || std::memcmp(zeroMotion.data()+p,clear,4)
                    || after[p] != 223 || (!index && before[p] != 128)) return Fail("preclear texel or display boundary");
            }
        }
        std::printf("DX12 before HUD and destructive clear: %u pixels per surface, five executions, CPU descriptor reused\n",kWidth*kHeight);
        std::printf("DX12 dynamic regions: depth and motion at 320x180+92+50 and 480x270+56+38, padding unchanged\n");
        live12::SetGameEffects(false,false);
    }

    // ---- the sub-pixel jitter (SetJitter) ----
    // From here on a frame is the rectangle described at kEdgeX, depth only: into the scene's depth, and into the
    // other depth target as a pass after the scene's draws it. The scene's depth stays the pick through frames with
    // this few draws (the picker only changes its mind for a busier target), so its viewport is the one to move.
    ComPtr<ID3D12CommandAllocator> allocator2;
    ComPtr<ID3D12GraphicsCommandList> list2;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator2)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator2.Get(), nullptr, IID_PPV_ARGS(&list2)))
        || FAILED(list2->Close()))
        return Fail("second list");
    const float edgeParams[4] = {kEdgeDepth, 0.0f, 2.0f * kEdgeX / float(kWidth) - 1.0f, 1.0f - 2.0f * kEdgeY / float(kHeight)};
    // What a list needs set before it can draw the rectangle: at its start, and again after a ClearState.
    const auto prepare = [&](ID3D12GraphicsCommandList* to) {
        to->SetGraphicsRootSignature(rootSignature.Get());
        to->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        to->SetGraphicsRoot32BitConstants(0, 4, edgeParams, 0);
        to->RSSetScissorRects(1, &sceneScissor);
    };
    // A list of the game's opens. `enter`: it is the frame's first, and makes the scene's depth writable.
    const auto openList = [&](ID3D12GraphicsCommandList* to, ID3D12CommandAllocator* from, bool enter) {
        if (FAILED(from->Reset()) || FAILED(to->Reset(from, edgePipeline.Get()))) return false;
        if (enter)
        {
            const D3D12_RESOURCE_BARRIER entering = Transition(sceneDepth.Get(), depthResting, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            to->ResourceBarrier(1, &entering);
        }
        prepare(to);
        return true;
    };
    // The rectangle into the scene's depth. `bindFirst`: the targets are bound before the viewport is set.
    const auto scenePass = [&](ID3D12GraphicsCommandList* to, bool bindFirst, bool clear) {
        if (bindFirst) to->OMSetRenderTargets(0, nullptr, FALSE, &sceneDsv);
        to->RSSetViewports(1, &sceneViewport);
        if (!bindFirst) to->OMSetRenderTargets(0, nullptr, FALSE, &sceneDsv);
        if (clear) to->ClearDepthStencilView(sceneDsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
        to->DrawInstanced(6, 1, 0, 0);
    };
    // The same rectangle into the other depth target. `viewport`: the pass sets one of its own once its target is
    // bound; without one it draws through whatever the list holds by then.
    const auto otherPass = [&](ID3D12GraphicsCommandList* to, const D3D12_VIEWPORT* viewport) {
        to->OMSetRenderTargets(0, nullptr, FALSE, &otherDsv);
        if (viewport) to->RSSetViewports(1, viewport);
        to->ClearDepthStencilView(otherDsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        to->DrawInstanced(6, 1, 0, 0);
    };
    // The frame's last list leaves the scene's depth readable, as the frames above do.
    const auto restScene = [&](ID3D12GraphicsCommandList* to) {
        const D3D12_RESOURCE_BARRIER leaving = Transition(sceneDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, depthResting);
        to->ResourceBarrier(1, &leaving);
    };
    // Closes and submits the game's lists in the order given, then does the feed's part of the frame.
    const auto present = [&](std::initializer_list<ID3D12GraphicsCommandList*> recorded) {
        ID3D12CommandList* submitted[2]{};
        UINT count = 0;
        for (ID3D12GraphicsCommandList* const one : recorded)
        {
            if (count == std::size(submitted) || FAILED(one->Close())) return false;
            submitted[count++] = one;
        }
        queue->ExecuteCommandLists(count, submitted);
        if (FAILED(feedAllocator->Reset()) || FAILED(feedList->Reset(feedAllocator.Get(), nullptr))) return false;
        live12::Capture(feedList.Get(), capture);
        if (FAILED(feedList->Close())) return false;
        ID3D12CommandList* const feedLists[] = {feedList.Get()};
        queue->ExecuteCommandLists(1, feedLists);
        live12::EndFrame();
        return drain();
    };
    // A depth texture that rests in `state`, read back on the game's list once the frame is over.
    const auto texelsOf = [&](ID3D12Resource* source, D3D12_RESOURCE_STATES state, std::vector<uint8_t>& into) {
        Readback readback;
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))
            || !RecordReadback(device.Get(), list.Get(), source, state, readback) || FAILED(list->Close()))
            return false;
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        return drain() && Texels(readback, into);
    };
    // The corner as the frame left it: in the scene's depth, in the copy the capture handed over, and in the other
    // target. False as well when the capture has no fresh depth.
    std::vector<uint8_t> texels;
    unsigned scene = 0, copy = 0, other = 0;
    const auto readCorners = [&]() {
        if (!capture.depth || !capture.depthFresh) return false;
        if (!texelsOf(sceneDepth.Get(), depthResting, texels)) return false;
        scene = Corner(texels);
        if (!texelsOf(capture.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, texels)) return false;
        copy = Corner(texels);
        if (!texelsOf(otherDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, texels)) return false;
        other = Corner(texels);
        return true;
    };
    // A frame of one list: the scene pass with its viewport set first, then the pass into the other target.
    const auto plainFrame = [&](const D3D12_VIEWPORT* otherViewport) {
        if (!openList(list.Get(), allocator.Get(), true)) return false;
        scenePass(list.Get(), false, true);
        otherPass(list.Get(), otherViewport);
        restScene(list.Get());
        return present({list.Get()}) && readCorners();
    };
    const auto report = [&](const char* name) {
        std::printf("jitter, %s: corner scene=0x%X copy=0x%X other=0x%X, capture jittered=%d mixed=%d offset=(%.3f, %.3f)\n", name, scene, copy, other,
            int(capture.jittered), int(capture.jitterMixed), double(capture.jitterX), double(capture.jitterY));
    };

    // Off, and the control beside it: the same rectangle into the other target through a viewport the game itself
    // put at the offset used below. Its pixels are the proof that this rasteriser honours a viewport origin that is
    // not a whole pixel. Where it does not, no offset can be shown by any means and the run is skipped.
    live12::SetJitter(0.0f, 0.0f);
    D3D12_VIEWPORT fractional = sceneViewport;
    fractional.TopLeftX = kJitterX;
    fractional.TopLeftY = kJitterY;
    if (!plainFrame(&fractional)) return Fail("jitter off: the frame or its readback");
    report("off");
    if (scene != kCornerOwn || copy != kCornerOwn) return Fail("jitter off: the rectangle is not where the game drew it");
    if (other == kCornerOwn) return Skip("WARP does not honour a viewport origin that is not a whole pixel: no jitter can be shown on it");
    if (other != kCornerMoved) return Fail("the rectangle through a viewport the game moved itself is not where the offset puts it");
    if (capture.jittered || capture.jitterMixed || capture.jitterX != 0.0f || capture.jitterY != 0.0f) return Fail("jitter off: the capture reports an offset");
    live12::Describe(line, sizeof(line));
    if (!std::strstr(line, " jit=0@0.000,0.000") || std::strstr(line, "mixed")) return Fail("Describe: no move and no offset while the jitter is off");

    // On, as live.cpp turns it on: after a present, for what is recorded from then on. The game sets its viewport
    // and then binds the scene's depth, so the moved copy goes on at the bind. The pass after it binds the other
    // target and sets no viewport of its own: what it draws through has to be the game's own again.
    live12::SetJitter(kJitterX, kJitterY);
    if (!plainFrame(nullptr)) return Fail("jitter on: the frame or its readback");
    report("on");
    if (scene != kCornerMoved) return Fail("jitter on: the scene's rectangle was not moved by the offset");
    if (copy != kCornerMoved) return Fail("jitter on: the depth handed over is not the depth that was drawn");
    if (other != kCornerOwn) return Fail("jitter on: a draw to another depth target after the scene pass was moved");
    if (!capture.jittered || capture.jitterMixed || capture.jitterX != kJitterX || capture.jitterY != kJitterY)
        return Fail("jitter on: the capture does not report the offset its depth was drawn with");
    live12::Describe(line, sizeof(line));
    std::printf("%s\n", line);
    std::snprintf(expected, sizeof(expected), " jit=1@%.3f,%.3f", double(kJitterX), double(kJitterY));
    if (!std::strstr(line, expected) || std::strstr(line, "mixed")) return Fail("Describe: one move, by the offset");

    // Targets first, then the viewport: the moved copy goes on in place of the game's call. A ClearState after the
    // pass takes the viewports and the targets with it. The pass after that sets the scene's viewport again with the
    // other target bound, and that one is nobody's to move.
    if (!openList(list.Get(), allocator.Get(), true)) return Fail("jitter on, targets first: reset");
    scenePass(list.Get(), true, true);
    list->ClearState(edgePipeline.Get());
    prepare(list.Get());
    otherPass(list.Get(), &sceneViewport);
    restScene(list.Get());
    if (!present({list.Get()}) || !readCorners()) return Fail("jitter on, targets first: the frame or its readback");
    report("on, targets first");
    if (scene != kCornerMoved || copy != kCornerMoved) return Fail("jitter on, targets first: the scene's rectangle was not moved by the offset");
    if (other != kCornerOwn) return Fail("jitter on: a viewport set while another depth target is bound was moved");
    if (!capture.jittered || capture.jitterMixed || capture.jitterX != kJitterX || capture.jitterY != kJitterY)
        return Fail("jitter on, targets first: the capture does not report the offset its depth was drawn with");

    // Two lists in one frame, recorded on either side of a change of the offset. Each is moved by the offset it was
    // recorded under, and the depth they share has no single jitter, which the capture has to say. The second list
    // draws its own depth over the first's, so the pixels say whose rectangle reached them last (kCornerFirst).
    if (!openList(list.Get(), allocator.Get(), true)) return Fail("two offsets: reset");
    scenePass(list.Get(), false, true);
    live12::SetJitter(-kJitterX, kJitterY);
    if (!openList(list2.Get(), allocator2.Get(), false)) return Fail("two offsets: the second list's reset");
    list2->SetGraphicsRoot32BitConstants(0, 1, &kSecondDepth, 0);
    scenePass(list2.Get(), false, false);
    restScene(list2.Get());
    if (!present({list.Get(), list2.Get()}) || !capture.depth || !capture.depthFresh) return Fail("two offsets: the frame");
    live12::Describe(line, sizeof(line));
    std::printf("%s\n", line);
    if (!capture.jittered || !capture.jitterMixed) return Fail("two offsets in one frame: the capture does not call the depth's jitter mixed");
    if (!std::strstr(line, " jit=2@") || !std::strstr(line, ",mixed")) return Fail("Describe: two moves, mixed");
    if (!texelsOf(sceneDepth.Get(), depthResting, texels)) return Fail("two offsets: readback");
    std::printf("jitter, two offsets: corner first=0x%X second=0x%X\n", Corner(texels, kEdgeDepth), Corner(texels, kSecondDepth));
    if (Corner(texels, kEdgeDepth) != kCornerFirst || Corner(texels, kSecondDepth) != kCornerSecond)
        return Fail("two offsets in one frame: a list's rectangle is not where the offset it was recorded under puts it");

    // A viewport that does not cover the target (a picture in a corner of the screen) stays where the game put it,
    // even with the scene's depth bound. Its draw shares the depth with the moved one: mixed again.
    live12::SetJitter(kJitterX, kJitterY);
    D3D12_VIEWPORT quarter = sceneViewport;
    quarter.Width *= 0.5f;
    quarter.Height *= 0.5f;
    if (!openList(list.Get(), allocator.Get(), true)) return Fail("part viewport: reset");
    scenePass(list.Get(), false, true);
    list->RSSetViewports(1, &quarter);
    list->DrawInstanced(6, 1, 0, 0);
    restScene(list.Get());
    if (!present({list.Get()}) || !readCorners()) return Fail("part viewport: the frame or its readback");
    report("part viewport");
    if (scene != kCornerMoved) return Fail("part viewport: the scene's rectangle was not moved by the offset");
    if (!capture.jittered || !capture.jitterMixed) return Fail("a viewport that does not cover the target was moved, or its draw was counted as moved");

    // Off again: the next frame is the game's own in every pixel looked at, and the capture says so.
    live12::SetJitter(0.0f, 0.0f);
    if (!plainFrame(nullptr)) return Fail("jitter off again: the frame or its readback");
    report("off again");
    if (scene != kCornerOwn || copy != kCornerOwn || other != kCornerOwn) return Fail("jitter off again: something is still moved");
    if (capture.jittered || capture.jitterMixed || capture.jitterX != 0.0f || capture.jitterY != 0.0f) return Fail("jitter off again: the capture still reports an offset");
    live12::Describe(line, sizeof(line));
    if (!std::strstr(line, " jit=0@0.000,0.000") || std::strstr(line, "mixed")) return Fail("Describe: no move and no offset once the jitter is off again");

    // Half a pixel is not a sub-pixel offset: refused, and refused is off.
    live12::SetJitter(0.5f, kJitterY);
    if (!plainFrame(nullptr)) return Fail("refused offset: the frame or its readback");
    report("refused");
    if (scene != kCornerOwn || other != kCornerOwn || capture.jittered) return Fail("an offset of half a pixel was not refused");

    // jitteredge.1: a scene that covers its whole target, with a picture beside its depth. Moved left or up by any part of a
    // pixel the viewport ends short of the target, and the picture's last column or row keeps what it was cleared to. With
    // EdgeLines on the picture, as the feed records it before DLSS reads it, every pixel is the scene's again.
    {
        scene_feed::EdgeLines lines;
        // `drawn`: the pixels the scissor lets the scene reach. `picture`: what EdgeLines is told of it.
        struct EdgeCase
        {
            const char* name;
            float x, y;
            D3D12_RECT drawn;
            UINT left, top, width, height;
            bool mirrored;
            UINT undrawn;   // pixels of the picture the scene does not reach
        };
        constexpr LONG wide = LONG(kWidth), high = LONG(kHeight);
        const EdgeCase cases[] = {
            {"moved left and up", -0.25f, -0.25f, {0, 0, wide, high}, 0, 0, kWidth, kHeight, false, kWidth + kHeight - 1},
            {"moved left by a twentieth", -0.05f, 0.25f, {0, 0, wide, high}, 0, 0, kWidth, kHeight, false, kHeight},
            {"moved up by a twentieth", 0.25f, -0.05f, {0, 0, wide, high}, 0, 0, kWidth, kHeight, false, kWidth},
            {"moved right and down", 0.25f, 0.25f, {0, 0, wide, high}, 0, 0, kWidth, kHeight, false, 0},
            // The scissor in the viewport's place: a picture whose rows are mirrored, and one that is a part of its texture.
            {"the first row of a mirrored picture", 0.0f, 0.0f, {0, 1, wide - 1, high}, 0, 0, kWidth, kHeight, true, kWidth + kHeight - 1},
            {"a part of a texture", 0.0f, 0.0f, {8, 4, 8 + 99, 4 + 49}, 8, 4, 100, 50, false, 100 + 50 - 1},
        };
        const uint8_t scenePixel[4] = {0x00, 0x38, 0x00, 0xB4}, clearedPixel[4] = {};   // (0.5, -0.25) in halves, as ScenePS writes it
        for (const EdgeCase& test : cases)
        {
            live12::SetJitter(test.x, test.y);
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), scenePipeline.Get()))) return Fail("edge lines: reset");
            const D3D12_RESOURCE_BARRIER entering[2] = {
                Transition(sceneDepth.Get(), depthResting, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                Transition(velocity.Get(), velocityResting, D3D12_RESOURCE_STATE_RENDER_TARGET)};
            list->ResourceBarrier(2, entering);
            const float params[4] = {kEdgeDepth, 0.5f, -0.25f, 0.0f}, nothing[4] = {};
            list->SetGraphicsRootSignature(rootSignature.Get());
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->SetGraphicsRoot32BitConstants(0, 4, params, 0);
            list->OMSetRenderTargets(1, &velocityRtv, FALSE, &sceneDsv);
            list->RSSetViewports(1, &sceneViewport);
            list->RSSetScissorRects(1, &test.drawn);
            list->ClearDepthStencilView(sceneDsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
            list->ClearRenderTargetView(velocityRtv, nothing, 0, nullptr);
            list->DrawInstanced(3, 1, 0, 0);
            const D3D12_RESOURCE_BARRIER leaving[2] = {
                Transition(sceneDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, depthResting),
                Transition(velocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, velocityResting)};
            list->ResourceBarrier(2, leaving);
            if (!present({list.Get()})) return Fail("edge lines: the frame");
            const bool jittered = test.x != 0.0f || test.y != 0.0f;
            if (!capture.depthFresh || capture.jitterX != test.x || capture.jitterY != test.y
                || scene_feed::live_policy::OwnJitter(capture) != jittered)
                return Fail("edge lines: the capture does not say the frame was drawn with that offset of ours");

            // The pixels of the picture the scene did not reach, and whether anything outside the picture was touched.
            const auto count = [&](UINT& missing, UINT& elsewhere) {
                if (!texelsOf(velocity.Get(), velocityResting, texels)) return false;
                missing = elsewhere = 0;
                for (UINT y = 0; y < kHeight; ++y)
                    for (UINT x = 0; x < kWidth; ++x)
                    {
                        const uint8_t* const pixel = texels.data() + (size_t(y) * kWidth + x) * 4;
                        const bool inside = x >= test.left && x < test.left + test.width && y >= test.top && y < test.top + test.height;
                        if (inside && std::memcmp(pixel, scenePixel, 4)) ++missing;
                        if (!inside && std::memcmp(pixel, clearedPixel, 4)) ++elsewhere;
                    }
                return true;
            };
            UINT before = 0, after = 0, outside = 0;
            if (!count(before, outside)) return Fail("edge lines: readback of the scene");
            const scene_feed::EdgeLines::Picture picture{velocity.Get(), velocityResting, test.left, test.top, test.width, test.height,
                test.mirrored};
            if (!scene_feed::EdgeLines::Takes(picture)) return Fail("edge lines: the picture is not taken");
            // The queue was drained by the readback, so the textures of the case before can go.
            if (!lines.Fits(picture) && (FAILED(lines.Make(device.Get(), picture)) || !lines.Fits(picture))) return Fail("edge lines: Make");
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return Fail("edge lines: list");
            lines.Record(list.Get(), picture);
            if (FAILED(list->Close())) return Fail("edge lines: close");
            ID3D12CommandList* const filling[] = {list.Get()};
            queue->ExecuteCommandLists(1, filling);
            if (!drain() || !count(after, outside)) return Fail("edge lines: readback of the filled picture");
            std::printf("edge lines, %s: %u pixels undrawn, %u after, %u touched outside\n", test.name, before, after, outside);
            if (before != test.undrawn) return Fail("the scene left other pixels undrawn than the lines named");
            if (after) return Fail("the picture still has pixels the scene did not draw");
            if (outside) return Fail("the lines were written outside the picture");
        }
        // A part that does not lie in its texture, and one too small to have a line beside its last, are left alone.
        if (scene_feed::EdgeLines::Takes({velocity.Get(), velocityResting, 1, 0, kWidth, kHeight, false})
            || scene_feed::EdgeLines::Takes({velocity.Get(), velocityResting, 0, 0, 3, kHeight, false}) || scene_feed::EdgeLines::Takes({}))
            return Fail("edge lines: a picture that cannot be filled was taken");
    }

    // The chain goes while a list of the game's holds a moved viewport. That list is followed until it has the game's
    // own back, so what it draws after the scene pass is not moved for want of an observer.
    live12::SetJitter(0.0f, 0.0f);
    // A producer signal alone is insufficient. Submit the private capture list
    // only after the wait in both cases so the negative control is race free.
    ComPtr<ID3D12Fence> producer;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&producer)))) return Fail("producer fence");
    for (UINT64 i = 1; i <= 2; ++i) {
        if (FAILED(nextQueue->Wait(fence.Get(), fenceValue)) || !openList(list.Get(), allocator.Get(), true))
            return Fail("start second queue");
        scenePass(list.Get(), false, true);
        restScene(list.Get());
        if (FAILED(list->Close())) return Fail("end second queue");
        ID3D12CommandList* const work[] = { list.Get() };
        nextQueue->ExecuteCommandLists(1,work);
        if (FAILED(nextQueue->Signal(producer.Get(),i))) return Fail("signal the other queue");
        if (i == 2 && FAILED(queue->Wait(producer.Get(),i))) return Fail("order second queue");
        if (FAILED(feedAllocator->Reset()) || FAILED(feedList->Reset(feedAllocator.Get(),nullptr))) return Fail("two queues feed");
        live12::Capture(feedList.Get(),capture);
        const bool ok = capture.depthFresh == (i == 2);
        if (i == 1 && FAILED(queue->Wait(producer.Get(),i))) return Fail("late queue wait");
        if (FAILED(feedList->Close())) return Fail("two queues close");
        ID3D12CommandList* const copyLists[] = { feedList.Get() };
        queue->ExecuteCommandLists(1,copyLists);
        live12::EndFrame();
        if (!drain()) return Fail("two queues drain");
        live12::Describe(line,sizeof(line));
        std::printf("second queue wait before capture=%d fresh=%d %s\n",int(i == 2),int(capture.depthFresh),line);
        if (!ok) return Fail("cross-queue evidence");
    }

    // V1.8.1: an aliasing barrier that names only the texture coming in, as Unreal Engine 5's transient allocator records
    // them, takes what shares that texture's memory. The scene's depth has memory of its own and keeps its contents, even
    // past a barrier that names no texture at all.
    {
        D3D12_HEAP_DESC heapDesc{};
        heapDesc.SizeInBytes = 4ull << 20;
        heapDesc.Properties = defaultHeap;
        heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
        D3D12_RESOURCE_DESC smallDesc{};
        smallDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        smallDesc.Width = smallDesc.Height = 64;
        smallDesc.DepthOrArraySize = 1;
        smallDesc.MipLevels = 1;
        smallDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        smallDesc.SampleDesc.Count = 1;
        smallDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Heap> transient;
        ComPtr<ID3D12Resource> incoming;
        if (FAILED(device->CreateHeap(&heapDesc, IID_PPV_ARGS(&transient))) || FAILED(device->CreatePlacedResource(transient.Get(), 0, &smallDesc,
                D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&incoming))))
            return Fail("aliasing: a placed texture");
        for (int named = 1; named >= 0; --named) {
            if (!openList(list.Get(), allocator.Get(), true)) return Fail("aliasing: reset");
            scenePass(list.Get(), false, true);
            restScene(list.Get());
            D3D12_RESOURCE_BARRIER alias{};
            alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            alias.Aliasing.pResourceAfter = named ? incoming.Get() : nullptr;
            list->ResourceBarrier(1, &alias);
            if (!present({list.Get()})) return Fail("aliasing: the frame");
            live12::Describe(line, sizeof(line));
            std::printf("aliasing barrier, texture coming in named=%d fresh=%d %s\n", named, int(capture.depthFresh), line);
            if (!capture.depthFresh) return Fail("aliasing: the scene's depth");
            if (!std::strstr(line, " alias=1/0")) return Fail("Describe: aliasing barriers");
        }
        if (!plainFrame(nullptr) || !capture.depthFresh) return Fail("aliasing: the frame after");
    }

    // ue5turns.1 (GitHub 270): the scene drawn into two depth textures in turns, as Unreal Engine 5's transient allocator
    // hands them out, with one draw a frame into the other one. Until the turns are known a frame in two lacks its depth;
    // from then on each frame's own is copied and goes by one name, also when the game discards it before the present.
    {
        constexpr int kTurnFrames = 72, kKnown = 32, kDiscarded = 48;
        ComPtr<ID3D12Resource> turns[2];
        ComPtr<ID3D12DescriptorHeap> turnHeap;
        D3D12_DESCRIPTOR_HEAP_DESC turnHeapDesc = dsvHeapDesc;
        turnHeapDesc.NumDescriptors = 2;
        if (FAILED(device->CreateDescriptorHeap(&turnHeapDesc, IID_PPV_ARGS(&turnHeap)))) return Fail("turns: views");
        D3D12_CPU_DESCRIPTOR_HANDLE turnDsv[2]{};
        for (int which = 0; which < 2; ++which)
        {
            turnDsv[which].ptr = turnHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(which) * dsvIncrement;
            if (!texture(kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_COMMON,
                    &farReversed, turns[which])) return Fail("turns: textures");
            device->CreateDepthStencilView(turns[which].Get(), &sceneView, turnDsv[which]);
        }
        // One frame of a scene of kSceneDraws draws into `into`, which rests in `resting` between frames. `rest`: a view
        // that gets a single draw first; its texture is `idle`.
        const auto sceneFrame = [&](ID3D12Resource* into, D3D12_CPU_DESCRIPTOR_HANDLE view, D3D12_RESOURCE_STATES resting, float value,
                                    ID3D12Resource* idle, const D3D12_CPU_DESCRIPTOR_HANDLE* rest, bool discard) {
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), scenePipeline.Get()))) return false;
            D3D12_RESOURCE_BARRIER moves[3] = {
                Transition(velocity.Get(), velocityResting, D3D12_RESOURCE_STATE_RENDER_TARGET),
                Transition(into, resting, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                Transition(idle ? idle : into, resting, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
            const UINT moved = idle ? 3u : 2u;
            list->ResourceBarrier(moved, moves);
            const float sceneData[4] = {value, 0.5f, -0.25f, 0.0f};
            list->SetGraphicsRootSignature(rootSignature.Get());
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->RSSetViewports(1, &sceneViewport);
            list->RSSetScissorRects(1, &sceneScissor);
            list->SetGraphicsRoot32BitConstants(0, 4, sceneData, 0);
            if (rest)
            {
                list->OMSetRenderTargets(1, &velocityRtv, FALSE, rest);
                list->ClearDepthStencilView(*rest, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
                list->DrawInstanced(3, 1, 0, 0);
            }
            list->OMSetRenderTargets(1, &velocityRtv, FALSE, &view);
            list->ClearDepthStencilView(view, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
            for (int draw = 0; draw < kSceneDraws; ++draw) list->DrawInstanced(3, 1, 0, 0);
            if (discard)
            {
                list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
                list->DiscardResource(into, nullptr);
            }
            for (UINT index = 0; index < moved; ++index)
                std::swap(moves[index].Transition.StateBefore, moves[index].Transition.StateAfter);
            list->ResourceBarrier(moved, moves);
            return present({list.Get()});
        };
        int missing = 0;
        uint64_t name = 0;
        for (int index = 0; index < kTurnFrames; ++index)
        {
            if (index == kDiscarded) live12::SetGameEffects(true, false);
            const int which = index & 1;
            const float value = 0.25f + 0.01f * float(index % 32);
            if (!sceneFrame(turns[which].Get(), turnDsv[which], D3D12_RESOURCE_STATE_COMMON, value, turns[which ^ 1].Get(),
                    &turnDsv[which ^ 1], index >= kDiscarded)) return Fail("turns: the frame");
            // The picker leaves the scene's old texture after a few frames; from there to the turns being known.
            // A copy of the other texture, with its single draw, is not the scene's depth either.
            if (index >= 8 && index < 16 && (!capture.depthFresh || capture.depthDraws != uint32_t(kSceneDraws))) ++missing;
            if (index < kKnown) continue;
            if (!capture.depth || !capture.depthFresh)
            {
                live12::Describe(line, sizeof(line));
                std::printf("turns: frame %d %s\n", index, line);
                return Fail("turns: a frame without its depth");
            }
            if (!name) name = capture.depthKey;
            if (!name || capture.depthKey != name) return Fail("turns: the scene's depth goes by one name");
            if (capture.depthDraws != uint32_t(kSceneDraws)) return Fail("turns: the copy is not of the scene's draws");
            if (!texelsOf(capture.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, texels)) return Fail("turns: readback");
            for (const size_t texel : {size_t(0), size_t(kHeight / 2) * kWidth + kWidth / 2, size_t(kWidth) * kHeight - 1})
            {
                float held = 0.0f;
                std::memcpy(&held, texels.data() + texel * 4, sizeof(held));
                if (std::fabs(held - value) > 1e-4f) return Fail("turns: the depth handed over is another frame's");
            }
        }
        std::printf("scene drawn into two depth textures in turns: %d of 8 frames without the scene's depth before that is known, none of %d after\n",
            missing, kTurnFrames - kKnown);
        if (missing != 4) return Fail("turns: the control, a frame in two without the scene's depth");
        live12::SetGameEffects(false, false);

        // outputaddress.1: a texture is shown and released, and the scene's depth is made where it was. It is not the screen:
        // it is kept before the game discards it like any other. One of the two above met such an address in one run in ten.
        // Textures are made and held until one gets the address; a run in which none does says so and checks nothing here.
        {
            ComPtr<ID3D12Resource> shown, again;
            if (!texture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON,
                    nullptr, shown)) return Fail("a shown texture's address: the texture");
            live12::PresentedTexture(shown.Get());
            const ID3D12Resource* const address = shown.Get();
            shown.Reset();
            std::vector<ComPtr<ID3D12Resource>> others;
            for (int tries = 0; tries < 128 && !again; ++tries)
            {
                ComPtr<ID3D12Resource> made;
                if (!texture(kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_COMMON,
                        &farReversed, made)) return Fail("a shown texture's address: a depth texture");
                if (made.Get() == address) again = made;
                else others.push_back(made);
            }
            std::printf("a depth texture at a shown one's address: %s after %zu others\n", again ? "met" : "NOT MET, nothing checked", others.size());
            others.clear();
            if (again)
            {
                device->CreateDepthStencilView(again.Get(), &sceneView, turnDsv[0]);
                for (int index = 0; index < 14; ++index)
                {
                    if (index == 10) live12::SetGameEffects(true, false);
                    if (!sceneFrame(again.Get(), turnDsv[0], D3D12_RESOURCE_STATE_COMMON, 0.5f, nullptr, nullptr, index >= 10))
                        return Fail("a shown texture's address: the frame");
                    if (index < 9 || (capture.depthFresh && capture.depthDraws == uint32_t(kSceneDraws))) continue;
                    live12::Describe(line, sizeof(line));
                    std::printf("a shown texture's address: frame %d %s\n", index, line);
                    return Fail("a depth texture where a shown one was: a frame without its depth");
                }
                live12::SetGameEffects(false, false);
            }
        }
        // Back to one texture, which the cases below count on.
        for (int index = 0; index < 8; ++index)
            if (!sceneFrame(sceneDepth.Get(), sceneDsv, depthResting, 0.5f, nullptr, nullptr, false)) return Fail("turns: the way back");
        if (!capture.depthFresh || capture.depthKey == name) return Fail("turns: one texture again");
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options{};
    ComPtr<ID3D12GraphicsCommandList7> enhanced;
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12,&options,sizeof(options)))
        && options.EnhancedBarriersSupported && SUCCEEDED(list.As(&enhanced))) {
        if (!openList(list.Get(),allocator.Get(),true)) return Fail("enhanced open");
        scenePass(list.Get(),false,true);
        auto common = Transition(sceneDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1,&common);
        D3D12_TEXTURE_BARRIER b{};
        b.pResource = sceneDepth.Get();
        b.Subresources = {0,1,0,1,0,1};
        b.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON;
        b.LayoutAfter = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ;
        b.AccessBefore = D3D12_BARRIER_ACCESS_COMMON;
        b.AccessAfter = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
        b.SyncBefore = D3D12_BARRIER_SYNC_ALL;
        b.SyncAfter = D3D12_BARRIER_SYNC_DEPTH_STENCIL;
        D3D12_BARRIER_GROUP group{};
        group.Type = D3D12_BARRIER_TYPE_TEXTURE;
        group.NumBarriers = 1;
        group.pTextureBarriers = &b;
        enhanced->Barrier(1,&group);
        if (!present({list.Get()}) || !capture.depthFresh) return Fail("enhanced capture");
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr))) return Fail("enhanced restore");
        b.LayoutBefore = b.LayoutAfter;
        b.LayoutAfter = D3D12_BARRIER_LAYOUT_COMMON;
        b.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
        b.AccessAfter = D3D12_BARRIER_ACCESS_COMMON;
        b.SyncBefore = D3D12_BARRIER_SYNC_NONE;
        b.SyncAfter = D3D12_BARRIER_SYNC_ALL;
        enhanced->Barrier(1,&group);
        auto resting = Transition(sceneDepth.Get(),D3D12_RESOURCE_STATE_COMMON,depthResting);
        list->ResourceBarrier(1,&resting);
        if (FAILED(list->Close())) return Fail("enhanced end");
        ID3D12CommandList* const work[] = { list.Get() };
        queue->ExecuteCommandLists(1,work);
        if (!drain() || !readCorners() || scene != copy) return Fail("enhanced copy or restore");
        std::printf("enhanced layout restored, original and copy corner=0x%X\n",scene);
    } else std::printf("enhanced layouts unavailable on this WARP device, policy only\n");

    live12::SetJitter(kJitterX, kJitterY);
    if (!openList(list.Get(), allocator.Get(), true)) return Fail("detach with a moved viewport: reset");
    scenePass(list.Get(), false, true);

    live12::Detach();
    if (live12::Attached()) return Fail("still attached after Detach");
    if (References(sceneDepth.Get()) != depthReferences || References(velocity.Get()) != velocityReferences)
        return Fail("the observer kept a reference to a game texture");
    live12::Describe(line, sizeof(line));
    if (!line[0]) return Fail("Describe is empty after Detach");

    otherPass(list.Get(), nullptr);
    restScene(list.Get());
    if (FAILED(list->Close())) return Fail("detach with a moved viewport: close");
    ID3D12CommandList* const orphaned[] = {list.Get()};
    queue->ExecuteCommandLists(1, orphaned);
    if (!drain()) return Fail("detach with a moved viewport: GPU wait");
    if (!texelsOf(sceneDepth.Get(), depthResting, texels) || Corner(texels) != kCornerMoved)
        return Fail("detach with a moved viewport: the scene pass recorded before it was not moved");
    if (!texelsOf(otherDepth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, texels) || Corner(texels) != kCornerOwn)
        return Fail("a list that held a moved viewport when the chain went was not given the game's own back");
    // Another chain is served after the first.
    if (!live12::Attach(chain, queue.Get(), kWidth, kHeight) || !live12::Attached()) return Fail("Attach after Detach");

    // reshadedepth.1: the game's textures name a wrapper of the device the observer is attached to. The depth is copied where
    // the wrapper passes the observer's mark on, and stays refused where nothing says the two are one device.
    live12::SetJitter(0.0f, 0.0f);
    for (const bool passes : {true, false})
    {
        live12::Detach();
        DeviceWrapper wrapper;
        wrapper.table = DeviceWrapper::Table();
        wrapper.device = device.Get();
        wrapper.passes = passes;
        gReported = &wrapper;
        gReports = 0;
        if (!WriteGetDevice(sceneDepth.Get(), true)) return Fail("wrapped device: the texture's table");
        bool drawn = live12::Attach(chain, queue.Get(), kWidth, kHeight);
        bool fresh = false;
        for (int index = 0; drawn && index < kFrames; ++index)
        {
            drawn = openList(list.Get(), allocator.Get(), true);
            if (!drawn) break;
            scenePass(list.Get(), false, true);
            for (int more = 1; more < kSceneDraws; ++more) list->DrawInstanced(6, 1, 0, 0);
            restScene(list.Get());
            drawn = present({list.Get()});
            fresh = capture.depth && capture.depthFresh;
        }
        live12::Describe(line, sizeof(line));
        // The copy is read back while the wrapper still stands: nothing of the observer's may call into it but GetPrivateData.
        const bool copied = fresh && texelsOf(capture.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, texels)
            && Corner(texels) == kCornerOwn;
        live12::Detach();
        const bool restored = WriteGetDevice(sceneDepth.Get(), false);
        gReported = nullptr;
        std::printf("wrapped device, private data passed on=%d: fresh=%d copied=%d reports=%d references left=%lu %s\n", int(passes),
            int(fresh), int(copied), gReports.load(), wrapper.references.load(), line);
        if (!restored || !drawn) return Fail("wrapped device: the frames");
        if (!gReports.load()) return Fail("wrapped device: no texture was asked for its device");
        if (wrapper.references.load() != 1) return Fail("wrapped device: a reference to the wrapper was kept");
        if (passes && !copied) return Fail("wrapped device: the scene's depth was refused");
        if (!passes && (fresh || !std::strstr(line, "skip=device"))) return Fail("wrapped device: a texture of an unknown device was taken");
    }
    if (!live12::Attach(chain, queue.Get(), kWidth, kHeight)) return Fail("Attach after the wrapped device");

    // Two views of one resource in different states. The scene is on slice
    // one, mip one. The other slice is cleared *after* the scene draw.
    {
        live12::SetGameEffects(true,false);
        D3D12_RESOURCE_DESC bank{};
        bank.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        bank.Width = kWidth*2;
        bank.Height = kHeight*2;
        bank.DepthOrArraySize = 2;
        bank.MipLevels = 2;
        bank.SampleDesc.Count = 1;
        bank.Format = DXGI_FORMAT_R32_TYPELESS;
        bank.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        ComPtr<ID3D12Resource> ds, mv;
        if (FAILED(device->CreateCommittedResource(&defaultHeap,D3D12_HEAP_FLAG_NONE,&bank,
            D3D12_RESOURCE_STATE_DEPTH_WRITE,&farReversed,IID_PPV_ARGS(&ds)))) return Fail("array depth");
        bank.Format = DXGI_FORMAT_R16G16_TYPELESS;
        bank.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(device->CreateCommittedResource(&defaultHeap,D3D12_HEAP_FLAG_NONE,&bank,
            D3D12_RESOURCE_STATE_RENDER_TARGET,nullptr,IID_PPV_ARGS(&mv)))) return Fail("array vectors");
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.Texture2DArray = {1,1,1};
        device->CreateDepthStencilView(ds.Get(),&dsv,sceneDsv);
        dsv.Texture2DArray.FirstArraySlice = 0;
        device->CreateDepthStencilView(ds.Get(),&dsv,otherDsv);
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        rtv.Format = kVelocityFormat;
        rtv.Texture2DArray = {1,1,1,0};
        device->CreateRenderTargetView(mv.Get(),&rtv,velocityRtv);
        rtv.Texture2DArray.FirstArraySlice = 0;
        device->CreateRenderTargetView(mv.Get(),&rtv,stagingRtv);
        constexpr UINT sub = 3, neighbour = 1;
        const bool useEnhanced = enhanced && options.EnhancedBarriersSupported;
        for (unsigned i = 0; i < 7; ++i) {
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),scenePipeline.Get())))
                return Fail("array frame reset");
            D3D12_RESOURCE_BARRIER barriers[] = {Transition(ds.Get(),D3D12_RESOURCE_STATE_DEPTH_WRITE,depthResting),
                Transition(mv.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,velocityResting)};
            for (auto& barrier : barriers) barrier.Transition.Subresource = sub;
            if (i) {
                auto back = barriers[0], motion = barriers[1];
                std::swap(back.Transition.StateBefore,back.Transition.StateAfter);
                std::swap(motion.Transition.StateBefore,motion.Transition.StateAfter);
                list->ResourceBarrier(1,&back);
                list->ResourceBarrier(1,&motion);
            }
            const float values[4] = {0.5f,0.5f,-0.25f,0};
            prepare(list.Get());
            list->SetGraphicsRoot32BitConstants(0,4,values,0);
            list->RSSetViewports(1,&sceneViewport);
            list->OMSetRenderTargets(1,&velocityRtv,FALSE,&sceneDsv);
            list->ClearDepthStencilView(sceneDsv,D3D12_CLEAR_FLAG_DEPTH,0.0f,0,0,nullptr);
            for (int draw = 0; draw < kSceneDraws; ++draw) list->DrawInstanced(3,1,0,0);
            const bool use = i == 6 && useEnhanced;
            if (use) barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            list->ResourceBarrier(2,barriers);
            D3D12_TEXTURE_BARRIER b{};
            D3D12_BARRIER_GROUP group{};
            if (use) {
                b.pResource = ds.Get();
                b.Subresources = {1,1,1,1,0,1};
                b.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON;
                b.LayoutAfter = D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ;
                b.AccessBefore = D3D12_BARRIER_ACCESS_COMMON;
                b.AccessAfter = D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
                b.SyncBefore = D3D12_BARRIER_SYNC_ALL;
                b.SyncAfter = D3D12_BARRIER_SYNC_DEPTH_STENCIL;
                group.Type = D3D12_BARRIER_TYPE_TEXTURE;
                group.NumBarriers = 1;
                group.pTextureBarriers = &b;
                enhanced->Barrier(1,&group);
            }
            const float blank[4]{};
            list->ClearDepthStencilView(otherDsv,D3D12_CLEAR_FLAG_DEPTH,0,0,0,nullptr);
            list->ClearRenderTargetView(stagingRtv,blank,0,nullptr);
            if (!present({list.Get()})) return Fail("present array view");
            if (i < 4) continue;
            if (!capture.depthFresh || !capture.velocityFresh || capture.depthWidth != kWidth
                || capture.depthHeight != kHeight || capture.velocityWidth != kWidth || capture.velocityHeight != kHeight) {
                live12::Describe(line,sizeof(line));
                std::printf("array frame %u: %s\n",i,line);
                return Fail("exact array subresource selection");
            }
            if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(),nullptr))) return Fail("array readback reset");
            if (use) {
                b.LayoutBefore = b.LayoutAfter;
                b.LayoutAfter = D3D12_BARRIER_LAYOUT_COMMON;
                b.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
                b.AccessAfter = D3D12_BARRIER_ACCESS_COMMON;
                b.SyncBefore = D3D12_BARRIER_SYNC_NONE;
                b.SyncAfter = D3D12_BARRIER_SYNC_ALL;
                enhanced->Barrier(1,&group);
                auto rest = Transition(ds.Get(),D3D12_RESOURCE_STATE_COMMON,depthResting);
                rest.Transition.Subresource = sub;
                list->ResourceBarrier(1,&rest);
            }
            Readback buffers[6];
            constexpr auto sampled = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!RecordReadback(device.Get(),list.Get(),ds.Get(),depthResting,buffers[0],sub)
                || !RecordReadback(device.Get(),list.Get(),capture.depth,sampled,buffers[1])
                || !RecordReadback(device.Get(),list.Get(),mv.Get(),velocityResting,buffers[2],sub)
                || !RecordReadback(device.Get(),list.Get(),capture.velocity,sampled,buffers[3])
                || !RecordReadback(device.Get(),list.Get(),ds.Get(),D3D12_RESOURCE_STATE_DEPTH_WRITE,buffers[4],neighbour)
                || !RecordReadback(device.Get(),list.Get(),mv.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,buffers[5],neighbour)
                || FAILED(list->Close())) return Fail("array readback");
            ID3D12CommandList* const readLists[]{list.Get()};
            queue->ExecuteCommandLists(1,readLists);
            if (!drain()) return Fail("array drain");
            std::vector<uint8_t> pixels[6];
            for (unsigned j=0; j<6; ++j) if (!Texels(buffers[j],pixels[j])) return Fail("array map");
            if (pixels[0] != pixels[1] || pixels[2] != pixels[3]) return Fail("array copy mismatch");
            for (size_t offset=0; offset<pixels[0].size(); offset+=4) {
                uint32_t a=0, v=0, n=0, m=0;
                std::memcpy(&a,pixels[0].data()+offset,4);
                std::memcpy(&v,pixels[2].data()+offset,4);
                std::memcpy(&n,pixels[4].data()+offset,4);
                std::memcpy(&m,pixels[5].data()+offset,4);
                if (a != 0x3F000000u || v != 0xB4003800u || n || m) return Fail("array content or neighbour changed");
            }
            std::printf("DX12 slice 1 mip 1: %u texels per plane, sibling untouched, enhanced=%d\n",kWidth*kHeight,int(use));
        }
        live12::SetGameEffects(false,false);
        live12::testing::Reset();
    }
    if (live12::Attached()) return Fail("still attached after Reset");

    if (device->GetDeviceRemovedReason() != S_OK) return Fail("the device was removed");
    if (checked)
    {
        if (LayerErrors()) return Fail("the debug layer reported errors");
        std::printf("the debug layer stored no error: every barrier named the state its texture was in\n");
    }
    else std::printf("resource states were not checked by the runtime in this run (--debug-layer does that)\n");
    CloseHandle(fenceEvent);
    std::printf("live D3D12 observer on WARP: passed\n");
    return 0;
}
}

// ---- d3d12taa.1: the game's anti-aliasing pass ----
// A second game on a device of its own. Each frame its scene pass draws the vectors and the picture (two targets) with
// the depth, and a compute pass reads the vectors, the depth, the picture and last frame's history, and writes its
// image and this frame's history: an anti-aliasing pass as live_policy::JudgeComputeEffect knows one. Its camera offset
// is in its root constants and repeats every 8 frames. The observer has to find the pass and the offset while it
// watches; leave the pass out with the picture copied over its outputs; and hand the pass to the TAA handler, putting
// the list's bindings back afterwards, which a pass after it relies on.
const char kTaaShaders[] = R"(
cbuffer Frame : register(b0) { float4 params; };
float4 SceneVS(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, params.x, 1.0);
}
struct SceneOut { float2 velocity : SV_Target0; float4 colour : SV_Target1; };
SceneOut ScenePS(float4 position : SV_Position)
{
    SceneOut result;
    result.velocity = params.yz;
    result.colour = float4(0.5, 0.25, 0.125, 1.0);
    return result;
}
Texture2D<float2> velocity : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> picture : register(t2);
Texture2D<float4> history : register(t3);
RWTexture2D<float4> nextHistory : register(u0);
RWTexture2D<float4> output : register(u1);
cbuffer Jitter : register(b0) { float4 jitter; };
[numthreads(16, 8, 1)]
void TaaCS(uint3 id : SV_DispatchThreadID)
{
    float4 value = lerp(picture[id.xy], history[id.xy], 0.5);
    value.w += (velocity[id.xy].x + depth[id.xy] + jitter.x) * 1e-30;
    output[id.xy] = value + float4(0.125, 0.0, 0.0, 0.0);
    nextHistory[id.xy] = float4(value.xyz, 0.25);
}
[numthreads(8, 8, 1)]
void SideCS(uint3 id : SV_DispatchThreadID)
{
    float4 value = lerp(picture[id.xy], history[id.xy], 0.5);
    value.w += (velocity[id.xy].x + depth[id.xy] + jitter.x) * 1e-30;
    output[id.xy] = float4(0.875, value.yzw);
    nextHistory[id.xy] = value;
}
[numthreads(8, 8, 1)]
void HalfCS(uint3 id : SV_DispatchThreadID)
{
    const uint2 full = id.xy * 2;
    float4 value = lerp(picture[full], history[id.xy], 0.5);
    value.w += (velocity[full].x + depth[full]) * 1e-30;
    nextHistory[id.xy] = value;
}
[numthreads(8, 8, 1)]
void DepthCS(uint3 id : SV_DispatchThreadID)
{
    nextHistory[id.xy] = depth[id.xy].xxxx;
}
[numthreads(8, 8, 1)]
void PostCS(uint3 id : SV_DispatchThreadID)
{
    nextHistory[id.xy] = jitter;
}
Texture2D<float4> shown : register(t4);
float4 ScreenPS(float4 position : SV_Position) : SV_Target0
{
    return shown[uint2(position.xy)];
}
)";
constexpr int kTaaFrames = 200;
constexpr UINT kTaaGroupsX = kWidth / 8, kTaaGroupsY = kHeight / 8;
// The game's camera offset in pixels, frame by frame: every axis moves every frame, and the pair repeats every 8.
constexpr float kTaaJitterX[8] = {0.25f, -0.25f, 0.125f, -0.375f, 0.375f, -0.125f, 0.0625f, -0.0625f};
constexpr float kTaaJitterY[8] = {-0.125f, 0.375f, -0.375f, 0.125f, -0.25f, 0.25f, -0.0625f, 0.0625f};

ComPtr<ID3DBlob> CompileTaa(const char* entry, const char* target)
{
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(kTaaShaders, sizeof(kTaaShaders) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors)))
    {
        std::printf("shader %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return nullptr;
    }
    return code;
}

// The TAA handler's stand-in for DLSS: its "image" (a texture of one colour, resting in COPY_SOURCE) copied over the
// pass's output on the game's list, and other bindings left on the list, as DLSS leaves its own.
struct TaaHandled
{
    int calls = 0;
    live12::TaaPass pass{};
    ID3D12Resource* image = nullptr;
    ID3D12RootSignature* otherRoot = nullptr;
    ID3D12PipelineState* otherPipeline = nullptr;
    ID3D12DescriptorHeap* otherHeap = nullptr;
};
TaaHandled gTaaHandled;

live12::TaaAnswer TaaHandler(const live12::TaaPass& pass) noexcept
{
    ++gTaaHandled.calls;
    gTaaHandled.pass = pass;
    D3D12_RESOURCE_BARRIER barrier = Transition(pass.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    pass.list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION destination{}, source{};
    destination.pResource = pass.output;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.pResource = gTaaHandled.image;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    pass.list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    barrier = Transition(pass.output, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    pass.list->ResourceBarrier(1, &barrier);
    ID3D12DescriptorHeap* const heaps[] = {gTaaHandled.otherHeap};
    pass.list->SetDescriptorHeaps(1, heaps);
    pass.list->SetComputeRootSignature(gTaaHandled.otherRoot);
    pass.list->SetGraphicsRootSignature(gTaaHandled.otherRoot);
    pass.list->SetPipelineState(gTaaHandled.otherPipeline);
    return live12::TaaAnswer::eDone;
}

// Half floats at (x, y) of an R16G16B16A16 readback.
bool HalfTexel(const Readback& readback, UINT x, UINT y, uint16_t (&texel)[4])
{
    void* mapped = nullptr;
    const D3D12_RANGE whole{0, SIZE_T(readback.bytes)};
    if (FAILED(readback.buffer->Map(0, &whole, &mapped)) || !mapped) return false;
    std::memcpy(texel, static_cast<const uint8_t*>(mapped) + readback.footprint.Offset + size_t(y) * readback.footprint.Footprint.RowPitch
        + size_t(x) * 8, sizeof(texel));
    const D3D12_RANGE none{0, 0};
    readback.buffer->Unmap(0, &none);
    return true;
}

int RunTaa(bool checked)
{
    live12::testing::Reset();
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return Skip("TAA: no DXGI factory");
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) return Skip("TAA: no WARP adapter");
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return Skip("TAA: no Direct3D 12 device on WARP");
    ComPtr<ID3D12InfoQueue> infoQueue;
    struct InfoQueueScope { ~InfoQueueScope() { gInfoQueue = nullptr; } } infoQueueScope;
    if (checked && SUCCEEDED(device.As(&infoQueue)) && infoQueue)
    {
        D3D12_MESSAGE_SEVERITY quiet[] = {D3D12_MESSAGE_SEVERITY_WARNING, D3D12_MESSAGE_SEVERITY_INFO, D3D12_MESSAGE_SEVERITY_MESSAGE};
        D3D12_INFO_QUEUE_FILTER filter{};
        filter.DenyList.NumSeverities = UINT(std::size(quiet));
        filter.DenyList.pSeverityList = quiet;
        infoQueue->PushStorageFilter(&filter);
        gInfoQueue = infoQueue.Get();
    }
    if (!live12::testing::Force(device.Get())) return Fail("TAA: the hooks");
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) return Fail("TAA: queue");

    // Root signatures, as the game makes them while the hooks watch: the scene's (four root constants) and the
    // anti-aliasing pass's (a table of four shader resources and two unordered-access views, and its constants).
    const auto rootSignature = [&](const D3D12_ROOT_SIGNATURE_DESC& desc, ComPtr<ID3D12RootSignature>& made) {
        ComPtr<ID3DBlob> blob, errors;
        return SUCCEEDED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))
            && SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&made)));
    };
    D3D12_ROOT_PARAMETER sceneParameter{};
    sceneParameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    sceneParameter.Constants.Num32BitValues = 4;
    D3D12_ROOT_SIGNATURE_DESC sceneRootDesc{};
    sceneRootDesc.NumParameters = 1;
    sceneRootDesc.pParameters = &sceneParameter;
    // mipbias.2: a material's sampler built into it, which the menu has a note about.
    D3D12_STATIC_SAMPLER_DESC built{};
    built.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    built.AddressU = built.AddressV = built.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    built.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    built.MaxLOD = D3D12_FLOAT32_MAX;
    built.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    sceneRootDesc.NumStaticSamplers = 1;
    sceneRootDesc.pStaticSamplers = &built;
    D3D12_DESCRIPTOR_RANGE taaRanges[2]{};
    taaRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    taaRanges[0].NumDescriptors = 4;
    taaRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    taaRanges[1].NumDescriptors = 2;
    taaRanges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER taaParameters[2]{};
    taaParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    taaParameters[0].DescriptorTable.NumDescriptorRanges = 2;
    taaParameters[0].DescriptorTable.pDescriptorRanges = taaRanges;
    taaParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    taaParameters[1].Constants.Num32BitValues = 4;
    D3D12_ROOT_SIGNATURE_DESC taaRootDesc{};
    taaRootDesc.NumParameters = 2;
    taaRootDesc.pParameters = taaParameters;
    D3D12_ROOT_SIGNATURE_DESC emptyRootDesc{};
    ComPtr<ID3D12RootSignature> sceneRoot, taaRoot, otherRoot;
    if (!rootSignature(sceneRootDesc, sceneRoot) || !rootSignature(taaRootDesc, taaRoot) || !rootSignature(emptyRootDesc, otherRoot))
        return Fail("TAA: root signatures");

    const auto sceneVs = CompileTaa("SceneVS", "vs_5_0"), scenePs = CompileTaa("ScenePS", "ps_5_0");
    const auto fullCs = CompileTaa("TaaCS", "cs_5_0"), postCs = CompileTaa("PostCS", "cs_5_0"), screenPs = CompileTaa("ScreenPS", "ps_5_0");
    if (!sceneVs || !scenePs || !fullCs || !postCs || !screenPs) return Fail("TAA: shaders");
    // V1.8.1: without its reflection, as Unreal Engine's shaders are.
    ComPtr<ID3DBlob> taaCs;
    if (FAILED(D3DStripShader(fullCs->GetBufferPointer(), fullCs->GetBufferSize(),
            D3DCOMPILER_STRIP_REFLECTION_DATA | D3DCOMPILER_STRIP_DEBUG_INFO, &taaCs)))
        return Fail("TAA: a shader without its reflection");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC scene{};
    scene.pRootSignature = sceneRoot.Get();
    scene.VS = {sceneVs->GetBufferPointer(), sceneVs->GetBufferSize()};
    scene.PS = {scenePs->GetBufferPointer(), scenePs->GetBufferSize()};
    for (D3D12_RENDER_TARGET_BLEND_DESC& blend : scene.BlendState.RenderTarget)
    {
        blend.SrcBlend = D3D12_BLEND_ONE;
        blend.DestBlend = D3D12_BLEND_ZERO;
        blend.BlendOp = D3D12_BLEND_OP_ADD;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_ZERO;
        blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    scene.SampleMask = UINT_MAX;
    scene.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    scene.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    scene.RasterizerState.DepthClipEnable = TRUE;
    scene.DepthStencilState.DepthEnable = TRUE;
    scene.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    scene.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    scene.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    scene.DepthStencilState.BackFace = scene.DepthStencilState.FrontFace;
    scene.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    scene.NumRenderTargets = 2;
    scene.RTVFormats[0] = kVelocityFormat;
    scene.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    scene.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    scene.SampleDesc.Count = 1;
    D3D12_COMPUTE_PIPELINE_STATE_DESC taa{}, post{};
    taa.pRootSignature = taaRoot.Get();
    taa.CS = {taaCs->GetBufferPointer(), taaCs->GetBufferSize()};
    post.pRootSignature = taaRoot.Get();
    post.CS = {postCs->GetBufferPointer(), postCs->GetBufferSize()};
    ComPtr<ID3D12PipelineState> scenePipeline, taaPipeline, postPipeline;
    if (FAILED(device->CreateGraphicsPipelineState(&scene, IID_PPV_ARGS(&scenePipeline))) || FAILED(device->CreateComputePipelineState(&taa, IID_PPV_ARGS(&taaPipeline)))
        || FAILED(device->CreateComputePipelineState(&post, IID_PPV_ARGS(&postPipeline))))
        return Fail("TAA: pipelines");
    if (!live12::testing::Reflected(taaPipeline.Get(), true)) return Fail("TAA: legacy compute reflection");
    // V1.8.1: the pass that brings the image to the screen, drawn from an index buffer as Unreal Engine draws its own.
    D3D12_DESCRIPTOR_RANGE screenRange{};
    screenRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    screenRange.NumDescriptors = 1;
    screenRange.BaseShaderRegister = 4;
    D3D12_ROOT_PARAMETER screenParameters[2]{};
    screenParameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    screenParameters[0].DescriptorTable.NumDescriptorRanges = 1;
    screenParameters[0].DescriptorTable.pDescriptorRanges = &screenRange;
    screenParameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    screenParameters[1].Constants.Num32BitValues = 4;
    D3D12_ROOT_SIGNATURE_DESC screenRootDesc{};
    screenRootDesc.NumParameters = 2;
    screenRootDesc.pParameters = screenParameters;
    ComPtr<ID3D12RootSignature> screenRoot;
    if (!rootSignature(screenRootDesc, screenRoot)) return Fail("TAA: the screen pass's root signature");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC screenDesc = scene;
    screenDesc.pRootSignature = screenRoot.Get();
    screenDesc.PS = {screenPs->GetBufferPointer(), screenPs->GetBufferSize()};
    screenDesc.DepthStencilState.DepthEnable = FALSE;
    screenDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    screenDesc.DSVFormat = DXGI_FORMAT_UNKNOWN;
    screenDesc.NumRenderTargets = 1;
    screenDesc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    screenDesc.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12PipelineState> screenPipeline;
    if (FAILED(device->CreateGraphicsPipelineState(&screenDesc, IID_PPV_ARGS(&screenPipeline)))) return Fail("TAA: the screen pass's pipeline");
    // unrealup.3: the half-size effect, and the draw that adds it to the picture.
    const auto halfCs = CompileTaa("HalfCS", "cs_5_0");
    if (!halfCs) return Fail("TAA: the half-size effect's shader");
    D3D12_COMPUTE_PIPELINE_STATE_DESC halfDesc = taa;
    halfDesc.CS = {halfCs->GetBufferPointer(), halfCs->GetBufferSize()};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC addedDesc = screenDesc;
    addedDesc.BlendState.RenderTarget[0].BlendEnable = TRUE;
    addedDesc.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ONE;
    addedDesc.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ONE;
    ComPtr<ID3D12PipelineState> halfPipeline, addedPipeline;
    if (FAILED(device->CreateComputePipelineState(&halfDesc, IID_PPV_ARGS(&halfPipeline)))
        || FAILED(device->CreateGraphicsPipelineState(&addedDesc, IID_PPV_ARGS(&addedPipeline))))
        return Fail("TAA: the half-size effect's pipelines");
    ComPtr<ID3D12Resource> indexBuffer;
    {
        D3D12_HEAP_PROPERTIES upload{};
        upload.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 256;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* data = nullptr;
        if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(&indexBuffer))) || FAILED(indexBuffer->Map(0, nullptr, &data)) || !data)
            return Fail("TAA: an index buffer");
        const uint32_t indices[3] = {0, 1, 2};
        std::memcpy(data, indices, sizeof(indices));
        indexBuffer->Unmap(0, nullptr);
    }
    const auto sideCs = CompileTaa("SideCS", "cs_5_0");
    if (!sideCs) return Fail("TAA: secondary view shader");
    D3D12_COMPUTE_PIPELINE_STATE_DESC side = taa;
    side.CS = {sideCs->GetBufferPointer(), sideCs->GetBufferSize()};
    ComPtr<ID3D12PipelineState> sidePipeline;
    if (FAILED(device->CreateComputePipelineState(&side, IID_PPV_ARGS(&sidePipeline))) ||
        !live12::testing::Reflected(sidePipeline.Get(), true)) return Fail("TAA: secondary view pipeline");

    // A successful stream creation must work before a swap chain exists. Keep
    // the streamed PSO for the actual TAA replacement and restoration sequence.
    struct Stream
    {
        struct Root { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; ID3D12RootSignature* root; } root;
        struct Shader { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; D3D12_SHADER_BYTECODE cs; } shader;
    } stream{{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, taa.pRootSignature},
        {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, taa.CS}};
    D3D12_PIPELINE_STATE_STREAM_DESC streamDesc{sizeof(stream), &stream};
    ComPtr<ID3D12Device2> device2;
    if (SUCCEEDED(device.As(&device2)) && device2)
    {
        ComPtr<ID3D12PipelineState> streamed;
        if (FAILED(device2->CreatePipelineState(&streamDesc, IID_PPV_ARGS(&streamed)))
            || !live12::testing::Reflected(streamed.Get(), true)) return Fail("TAA: stream reflection");
        // Same address, unreadable description. Never use the old declarations.
        auto truncated = streamDesc;
        --truncated.SizeInBytes;
        live12::testing::ObserveStream(streamed.Get(), truncated);
        if (live12::testing::Reflected(streamed.Get(), true)) return Fail("TAA: stale stream reflection");
        live12::testing::ObserveStream(streamed.Get(), streamDesc);
        taaPipeline = streamed;
    }
    D3D12_FEATURE_DATA_SHADER_CACHE cache{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &cache, sizeof(cache)))
        && (cache.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY))
    {
        ComPtr<ID3D12Device1> device1;
        ComPtr<ID3D12PipelineLibrary> library;
        if (FAILED(device.As(&device1)) || FAILED(device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library)))
            || FAILED(library->StorePipeline(L"post", postPipeline.Get()))
            || FAILED(library->StorePipeline(L"scene", scenePipeline.Get()))) return Fail("TAA: pipeline library");
        // Clear any previously observed entry to exercise the cache-hit path
        // even when the runtime returns the exact object it stored.
        live12::testing::ObserveStream(postPipeline.Get(), {});
        live12::testing::ObserveStream(scenePipeline.Get(), {});
        ComPtr<ID3D12PipelineState> loadedPost, loadedScene;
        if (FAILED(library->LoadComputePipeline(L"post", &post, IID_PPV_ARGS(&loadedPost)))
            || !live12::testing::Reflected(loadedPost.Get(), true)) return Fail("TAA: cached compute reflection");
        if (FAILED(library->LoadGraphicsPipeline(L"scene", &scene, IID_PPV_ARGS(&loadedScene)))
            || !live12::testing::Reflected(loadedScene.Get(), false)) return Fail("TAA: cached graphics reflection");
        postPipeline = loadedPost;
        scenePipeline = loadedScene;
        ComPtr<ID3D12PipelineLibrary1> library1;
        if (device2 && SUCCEEDED(library.As(&library1)) && library1)
        {
            if (FAILED(library1->StorePipeline(L"taa", taaPipeline.Get()))) return Fail("TAA: cache stream");
            live12::testing::ObserveStream(taaPipeline.Get(), {});
            ComPtr<ID3D12PipelineState> loaded;
            if (FAILED(library1->LoadPipeline(L"taa", &streamDesc, IID_PPV_ARGS(&loaded)))
                || !live12::testing::Reflected(loaded.Get(), true)) return Fail("TAA: cached stream reflection");
            taaPipeline = loaded;
        }
        std::printf("TAA: pipeline library supported and checked\n");
    }
    else std::printf("TAA: runtime has no pipeline library support\n");

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const auto texture = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE* clear,
                             ComPtr<ID3D12Resource>& made, UINT reduced = 1) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kWidth / reduced;
        desc.Height = kHeight / reduced;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, initial, clear, IID_PPV_ARGS(&made)));
    };
    D3D12_CLEAR_VALUE farReversed{};
    farReversed.Format = DXGI_FORMAT_D32_FLOAT;
    farReversed.DepthStencil.Depth = 0.0f;
    ComPtr<ID3D12Resource> depth, velocity, picture, output, image, history[2];
    const D3D12_RESOURCE_FLAGS stored = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // The depth in a heap of its own, as engines place theirs: only such a texture can lose its memory to another.
    ComPtr<ID3D12Heap> depthMemory;
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_HEAP_DESC heap{};
        heap.SizeInBytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        heap.Properties = defaultHeap;
        heap.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
        if (FAILED(device->CreateHeap(&heap, IID_PPV_ARGS(&depthMemory))) || FAILED(device->CreatePlacedResource(depthMemory.Get(), 0, &desc,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &farReversed, IID_PPV_ARGS(&depth)))) return Fail("TAA: a placed depth");
    }
    if (!texture(DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, velocity)
        || !texture(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, picture)
        || !texture(DXGI_FORMAT_R16G16B16A16_FLOAT, stored, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, output)
        || !texture(DXGI_FORMAT_R16G16B16A16_FLOAT, stored, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, history[0])
        || !texture(DXGI_FORMAT_R16G16B16A16_FLOAT, stored, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, history[1])
        || !texture(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, image))
        return Fail("TAA: textures");
    ComPtr<ID3D12Resource> screen;
    if (!texture(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, screen))
        return Fail("TAA: the screen");
    ComPtr<ID3D12Resource> sideOutput, sideHistory;
    if (!texture(DXGI_FORMAT_R16G16B16A16_FLOAT, stored, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, sideOutput)
        || !texture(DXGI_FORMAT_R16G16B16A16_FLOAT, stored, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, sideHistory))
        return Fail("TAA: secondary view targets");
    // unrealup.3: an effect that smooths itself over time at half size, added to the picture before the anti-aliasing.
    ComPtr<ID3D12Resource> half[2];
    for (auto& made : half)
        if (!texture(DXGI_FORMAT_R16G16B16A16_FLOAT, stored, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, made, 2))
            return Fail("TAA: the half-size effect's targets");

    // Views: render targets and depth as before; the pass's table in a CPU heap first, copied to the shader-visible
    // heap as games do. Two tables, one per history in turn.
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 4;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap, staging, visible, otherHeap;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvHeap)))) return Fail("TAA: heaps");
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    heapDesc.NumDescriptors = 1;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&dsvHeap)))) return Fail("TAA: heaps");
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    constexpr UINT kHalfViews = 13, kHalfShown = kHalfViews + 12, kViews = kHalfShown + 2;
    heapDesc.NumDescriptors = kViews;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&staging)))) return Fail("TAA: heaps");
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&visible))) || FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&otherHeap))))
        return Fail("TAA: heaps");
    const UINT rtvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT viewIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE targets = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE imageRtv{targets.ptr + 2 * rtvIncrement};
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC velocityView{};
    velocityView.Format = kVelocityFormat;
    velocityView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(velocity.Get(), &velocityView, targets);
    device->CreateRenderTargetView(picture.Get(), nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{targets.ptr + rtvIncrement});
    device->CreateRenderTargetView(image.Get(), nullptr, imageRtv);
    const D3D12_CPU_DESCRIPTOR_HANDLE screenRtv{targets.ptr + 3 * rtvIncrement};
    device->CreateRenderTargetView(screen.Get(), nullptr, screenRtv);
    D3D12_DEPTH_STENCIL_VIEW_DESC depthView{};
    depthView.Format = DXGI_FORMAT_D32_FLOAT;
    depthView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(depth.Get(), &depthView, dsv);
    const D3D12_CPU_DESCRIPTOR_HANDLE stagingStart = staging->GetCPUDescriptorHandleForHeapStart();
    const auto slot = [&](UINT index) { return D3D12_CPU_DESCRIPTOR_HANDLE{stagingStart.ptr + SIZE_T(index) * viewIncrement}; };
    for (UINT set = 0; set < 2; ++set)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC read{};
        read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        read.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        read.Texture2D.MipLevels = 1;
        for (const UINT table : {set * 6, kHalfViews + set * 6})
        {
            read.Format = kVelocityFormat;
            device->CreateShaderResourceView(velocity.Get(), &read, slot(table + 0));
            read.Format = DXGI_FORMAT_R32_FLOAT;
            device->CreateShaderResourceView(depth.Get(), &read, slot(table + 1));
            read.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            device->CreateShaderResourceView(picture.Get(), &read, slot(table + 2));
        }
        device->CreateShaderResourceView(history[set ^ 1].Get(), &read, slot(set * 6 + 3));
        device->CreateUnorderedAccessView(history[set].Get(), nullptr, nullptr, slot(set * 6 + 4));
        device->CreateUnorderedAccessView(output.Get(), nullptr, nullptr, slot(set * 6 + 5));
    }
    device->CreateShaderResourceView(output.Get(), nullptr, slot(12));
    for (UINT set = 0; set < 2; ++set)
    {
        device->CreateShaderResourceView(half[set ^ 1].Get(), nullptr, slot(kHalfViews + set * 6 + 3));
        device->CreateUnorderedAccessView(half[set].Get(), nullptr, nullptr, slot(kHalfViews + set * 6 + 4));
        device->CreateUnorderedAccessView(half[set].Get(), nullptr, nullptr, slot(kHalfViews + set * 6 + 5));
        device->CreateShaderResourceView(half[set].Get(), nullptr, slot(kHalfShown + set));
    }
    // V1.8.1: far more copies than the observer has places for them, from here to there. The views above were made once
    // and are copied again below and later on: they have to outlast this.
    {
        constexpr UINT kBlock = 65536, kBlocks = 5;
        D3D12_DESCRIPTOR_HEAP_DESC many{};
        many.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        many.NumDescriptors = kBlock;
        ComPtr<ID3D12DescriptorHeap> from, ring;
        if (FAILED(device->CreateDescriptorHeap(&many, IID_PPV_ARGS(&from)))) return Fail("TAA: a heap of many views");
        many.NumDescriptors = kBlock * kBlocks;
        if (FAILED(device->CreateDescriptorHeap(&many, IID_PPV_ARGS(&ring)))) return Fail("TAA: a ring of many views");
        D3D12_UNORDERED_ACCESS_VIEW_DESC nothing{};
        nothing.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        nothing.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        const SIZE_T first = from->GetCPUDescriptorHandleForHeapStart().ptr, into = ring->GetCPUDescriptorHandleForHeapStart().ptr;
        for (UINT i = 0; i < kBlock; ++i)
            device->CreateUnorderedAccessView(nullptr, nullptr, &nothing, D3D12_CPU_DESCRIPTOR_HANDLE{first + SIZE_T(i) * viewIncrement});
        for (UINT block = 0; block < kBlocks; ++block)
            device->CopyDescriptorsSimple(kBlock, D3D12_CPU_DESCRIPTOR_HANDLE{into + SIZE_T(block) * kBlock * viewIncrement},
                D3D12_CPU_DESCRIPTOR_HANDLE{first}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    device->CopyDescriptorsSimple(kViews, visible->GetCPUDescriptorHandleForHeapStart(), stagingStart, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_GPU_DESCRIPTOR_HANDLE tables = visible->GetGPUDescriptorHandleForHeapStart();
    device->CopyDescriptorsSimple(12, otherHeap->GetCPUDescriptorHandleForHeapStart(), stagingStart,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto otherSlot = [&](UINT i) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{otherHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * viewIncrement};
    };
    for (UINT set = 0; set < 2; ++set)
    {
        device->CreateUnorderedAccessView(sideHistory.Get(), nullptr, nullptr, otherSlot(set * 6 + 4));
        device->CreateUnorderedAccessView(sideOutput.Get(), nullptr, nullptr, otherSlot(set * 6 + 5));
    }

    ComPtr<ID3D12CommandAllocator> allocator, feedAllocator;
    ComPtr<ID3D12GraphicsCommandList> list, feedList;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&feedAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, feedAllocator.Get(), nullptr, IID_PPV_ARGS(&feedList)))
        || FAILED(feedList->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return Fail("TAA: lists and fence");
    const HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent) return Fail("TAA: event");
    struct EventScope { HANDLE handle; ~EventScope() { CloseHandle(handle); } } eventScope{fenceEvent};
    UINT64 fenceValue = 0;
    const auto drain = [&]() {
        if (FAILED(queue->Signal(fence.Get(), ++fenceValue))) return false;
        if (fence->GetCompletedValue() >= fenceValue) return true;
        return SUCCEEDED(fence->SetEventOnCompletion(fenceValue, fenceEvent)) && WaitForSingleObject(fenceEvent, 10000) == WAIT_OBJECT_0;
    };
    // The handler's image: one colour, then resting in COPY_SOURCE.
    const float imageColour[4] = {0.75f, 0.5f, 0.25f, 1.0f};
    list->ClearRenderTargetView(imageRtv, imageColour, 0, nullptr);
    const D3D12_RESOURCE_BARRIER imageRests = Transition(image.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &imageRests);
    if (FAILED(list->Close())) return Fail("TAA: setup close");
    ID3D12CommandList* const setup[] = {list.Get()};
    queue->ExecuteCommandLists(1, setup);
    if (!drain()) return Fail("TAA: setup wait");
    gTaaHandled = TaaHandled{};
    gTaaHandled.image = image.Get();
    gTaaHandled.otherRoot = otherRoot.Get();
    gTaaHandled.otherPipeline = scenePipeline.Get();
    gTaaHandled.otherHeap = otherHeap.Get();

    static void* chainStub[1] = {};
    IDXGISwapChain* const chain = reinterpret_cast<IDXGISwapChain*>(chainStub);
    if (!live12::Attach(chain, queue.Get(), kWidth, kHeight)) return Fail("TAA: Attach");
    live12::SetGameEffects(true, false);
    // The same shader, dimensions and jitter can also describe a secondary view.
    // Prove the prior output reached Present and is the history this call reads.
    constexpr int unpresented = 149, partialFrame = 176, copiedFrame = 184, foreignFrame = 192;
    // V1.8.1: a view a few rows short of its targets, which Unreal Engine 5 rounds up to whole blocks of pixels.
    constexpr int roundedFrame = 180;
    constexpr int shortDispatch = 188;
    // takeover.2: a frame of the game's without its anti-aliasing, but with the other pass that has a history, once the camera offset
    // is known (it takes 160 frames in a row). The pass is left out again after it, with the offset still known: the cases from
    // kTaaFrames on.
    constexpr int passlessFrame = 194;
    ComPtr<ID3D12Resource> unrelated;
    if (!texture(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, unrelated)) return Fail("TAA: unrelated history");

    D3D12_VIEWPORT viewport{};
    viewport.Width = float(kWidth);
    viewport.Height = float(kHeight);
    viewport.MaxDepth = 1.0f;
    const D3D12_RECT scissor{0, 0, LONG(kWidth), LONG(kHeight)};
    const D3D12_RESOURCE_STATES depthResting = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    scene_feed::live::SceneCapture capture;
    // One frame of the game: `post`, a pass after the anti-aliasing one that sets only its pipeline and relies on the
    // root signature, table and constants the anti-aliasing pass was given.
    // V1.8.1: every frame starts with an aliasing barrier that names only the texture coming in (Unreal Engine 5's
    // transient allocator). The trace the pass is found by has to survive it.
    ComPtr<ID3D12Heap> transientHeap;
    ComPtr<ID3D12Resource> transient;
    {
        D3D12_HEAP_DESC heapDesc{};
        heapDesc.SizeInBytes = 4ull << 20;
        heapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        heapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
        D3D12_RESOURCE_DESC smallDesc{};
        smallDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        smallDesc.Width = smallDesc.Height = 64;
        smallDesc.DepthOrArraySize = 1;
        smallDesc.MipLevels = 1;
        smallDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        smallDesc.SampleDesc.Count = 1;
        smallDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(device->CreateHeap(&heapDesc, IID_PPV_ARGS(&transientHeap))) || FAILED(device->CreatePlacedResource(transientHeap.Get(), 0,
                &smallDesc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&transient))))
            return Fail("TAA: a placed texture");
    }
    bool screened = false;   // the image reaches the screen through a pass of its own
    bool halved = false;     // unrealup.3: the half-size effect runs
    // V1.8.1: the depth read by the game's compute queue and, with no fence between the two, by its direct queue again, as
    // Unreal Engine 5 does. `joined`: the direct queue waits for the compute queue before the frame is presented.
    D3D12_COMMAND_QUEUE_DESC asyncDesc{};
    asyncDesc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    ComPtr<ID3D12CommandQueue> asyncQueue;
    ComPtr<ID3D12CommandAllocator> asyncAllocator, lateAllocator;
    ComPtr<ID3D12GraphicsCommandList> asyncList, lateList;
    ComPtr<ID3D12Fence> drawnFence, readFence;
    ComPtr<ID3D12PipelineState> depthPipeline;
    const auto depthCs = CompileTaa("DepthCS", "cs_5_0");
    if (!depthCs) return Fail("TAA: the shader that reads the depth");
    D3D12_COMPUTE_PIPELINE_STATE_DESC depthRead = taa;
    depthRead.CS = {depthCs->GetBufferPointer(), depthCs->GetBufferSize()};
    if (FAILED(device->CreateCommandQueue(&asyncDesc, IID_PPV_ARGS(&asyncQueue)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&asyncAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, asyncAllocator.Get(), nullptr, IID_PPV_ARGS(&asyncList)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&lateAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, lateAllocator.Get(), nullptr, IID_PPV_ARGS(&lateList)))
        || FAILED(asyncList->Close()) || FAILED(lateList->Close())
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&drawnFence)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&readFence)))
        || FAILED(device->CreateComputePipelineState(&depthRead, IID_PPV_ARGS(&depthPipeline))))
        return Fail("TAA: a compute queue");
    // Two tables of the pass's layout that hold the depth alone and one output each: the second view's textures, which
    // nothing else uses by then.
    ComPtr<ID3D12DescriptorHeap> depthHeap;
    D3D12_DESCRIPTOR_HEAP_DESC depthHeapDesc{};
    depthHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    depthHeapDesc.NumDescriptors = 12;
    depthHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&depthHeapDesc, IID_PPV_ARGS(&depthHeap)))) return Fail("TAA: a heap for the depth");
    for (UINT i = 0; i < 12; ++i)
    {
        const D3D12_CPU_DESCRIPTOR_HANDLE place{depthHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * viewIncrement};
        D3D12_SHADER_RESOURCE_VIEW_DESC read{};
        read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        read.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        read.Texture2D.MipLevels = 1;
        read.Format = DXGI_FORMAT_R32_FLOAT;
        if (i % 6 < 4) device->CreateShaderResourceView(depth.Get(), &read, place);
        else device->CreateUnorderedAccessView(i < 6 ? sideHistory.Get() : sideOutput.Get(), nullptr, nullptr, place);
    }
    int sharing = 0;         // 1: read on both queues, 2: and joined before the present
    UINT64 shared = 0;
    const auto readDepthTwice = [&](bool joined) {
        const auto record = [&](ID3D12CommandAllocator* memory, ID3D12GraphicsCommandList* to, UINT table) {
            if (FAILED(memory->Reset()) || FAILED(to->Reset(memory, nullptr))) return false;
            ID3D12DescriptorHeap* const heap[] = {depthHeap.Get()};
            to->SetDescriptorHeaps(1, heap);
            to->SetComputeRootSignature(taaRoot.Get());
            to->SetPipelineState(depthPipeline.Get());
            to->SetComputeRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{
                depthHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(table) * viewIncrement});
            const float nothing[4] = {};
            to->SetComputeRoot32BitConstants(1, 4, nothing, 0);
            // DLSS-G's own compute lists hold aliasing barriers that name nothing: the scene's depth is still there.
            D3D12_RESOURCE_BARRIER nameless{};
            nameless.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            if (to == asyncList.Get()) to->ResourceBarrier(1, &nameless);
            to->Dispatch(kTaaGroupsX, kTaaGroupsY, 1);
            return SUCCEEDED(to->Close());
        };
        if (!record(asyncAllocator.Get(), asyncList.Get(), 0) || !record(lateAllocator.Get(), lateList.Get(), 6)) return false;
        ++shared;
        if (FAILED(queue->Signal(drawnFence.Get(), shared)) || FAILED(asyncQueue->Wait(drawnFence.Get(), shared))) return false;
        ID3D12CommandList* const reads[] = {asyncList.Get()};
        asyncQueue->ExecuteCommandLists(1, reads);
        ID3D12CommandList* const later[] = {lateList.Get()};
        queue->ExecuteCommandLists(1, later);
        if (FAILED(asyncQueue->Signal(readFence.Get(), shared)) || (joined && FAILED(queue->Wait(readFence.Get(), shared)))) return false;
        // The compute queue is through before anything of it is used again, seen by the CPU alone.
        return readFence->GetCompletedValue() >= shared || (SUCCEEDED(readFence->SetEventOnCompletion(shared, fenceEvent))
            && WaitForSingleObject(fenceEvent, 10000) == WAIT_OBJECT_0);
    };
    const auto frame = [&](int index, bool postPass) {
        const UINT turn = UINT(index) & 1;
        if (index == copiedFrame || index == foreignFrame)
            device->CreateShaderResourceView(unrelated.Get(), nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{
                visible->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(turn * 6 + 3) * viewIncrement});
        if (index == copiedFrame + 2 || index == foreignFrame + 2)
            device->CopyDescriptorsSimple(12, visible->GetCPUDescriptorHandleForHeapStart(), stagingStart,
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return false;
        D3D12_RESOURCE_BARRIER incoming{};
        incoming.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        incoming.Aliasing.pResourceAfter = transient.Get();
        list->ResourceBarrier(1, &incoming);
        if (index > 0)
        {
            const D3D12_RESOURCE_BARRIER entering[3] = {
                Transition(velocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                Transition(picture.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                Transition(depth.Get(), depthResting, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
            list->ResourceBarrier(3, entering);
        }
        const float sceneParams[4] = {0.5f, 0.5f, -0.25f, 0.0f};
        list->SetGraphicsRootSignature(sceneRoot.Get());
        list->SetPipelineState(scenePipeline.Get());
        list->SetGraphicsRoot32BitConstants(0, 4, sceneParams, 0);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT inset{92.f, 50.f, 320.f, 180.f, 0.f, 1.f};
        const D3D12_VIEWPORT rounded{0.f, 0.f, float(kWidth), float(kHeight - 3), 0.f, 1.f};
        list->RSSetViewports(1, index == partialFrame ? &inset : index == roundedFrame ? &rounded : &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(2, &targets, TRUE, &dsv);
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
        for (int draw = 0; draw < kSceneDraws; ++draw) list->DrawInstanced(3, 1, 0, 0);
        const D3D12_RESOURCE_BARRIER reading[4] = {
            Transition(velocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            Transition(picture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            Transition(depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, depthResting),
            Transition(history[turn ^ 1].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
        list->ResourceBarrier(4, reading);
        if (halved)
        {
            ID3D12Resource* const before = half[turn ^ 1].Get();
            ID3D12Resource* const now = half[turn].Get();
            const auto read = Transition(before, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &read);
            ID3D12DescriptorHeap* const heap[] = {visible.Get()};
            list->SetDescriptorHeaps(1, heap);
            list->SetComputeRootSignature(taaRoot.Get());
            list->SetPipelineState(halfPipeline.Get());
            list->SetComputeRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{tables.ptr + UINT64(kHalfViews + turn * 6) * viewIncrement});
            const float unused[4] = {};
            list->SetComputeRoot32BitConstants(1, 4, unused, 0);
            list->Dispatch((kWidth / 2 + 7) / 8, (kHeight / 2 + 7) / 8, 1);
            const D3D12_RESOURCE_BARRIER adding[3] = {
                Transition(before, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                Transition(now, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                Transition(picture.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
            list->ResourceBarrier(3, adding);
            list->SetGraphicsRootSignature(screenRoot.Get());
            list->SetPipelineState(addedPipeline.Get());
            list->SetGraphicsRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{tables.ptr + UINT64(kHalfShown + turn) * viewIncrement});
            list->SetGraphicsRoot32BitConstants(1, 4, sceneParams, 0);
            const D3D12_CPU_DESCRIPTOR_HANDLE pictureRtv{targets.ptr + rtvIncrement};
            list->OMSetRenderTargets(1, &pictureRtv, FALSE, nullptr);
            const D3D12_INDEX_BUFFER_VIEW indices{indexBuffer->GetGPUVirtualAddress(), 12, DXGI_FORMAT_R32_UINT};
            list->IASetIndexBuffer(&indices);
            list->DrawIndexedInstanced(3, 1, 0, 0, 0);
            const D3D12_RESOURCE_BARRIER added[2] = {
                Transition(now, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                Transition(picture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
            list->ResourceBarrier(2, added);
        }
        // An offscreen pass consumes the same scene and history, first. It
        // must neither displace the displayed pass nor supply its jitter.
        const bool swapped = index >= kTaaFrames + 2;
        if (index >= 112 && !swapped)
        {
            ID3D12DescriptorHeap* const secondary[] = {otherHeap.Get()};
            list->SetDescriptorHeaps(1, secondary);
            list->SetComputeRootSignature(taaRoot.Get());
            list->SetPipelineState(sidePipeline.Get());
            list->SetComputeRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{
                otherHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(turn) * 6 * viewIncrement});
            const float fixed[4] = {};
            list->SetComputeRoot32BitConstants(1, 4, fixed, 0);
            list->Dispatch(kTaaGroupsX, kTaaGroupsY, 1);
        }
        ID3D12DescriptorHeap* const heaps[] = {visible.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(taaRoot.Get());
        list->SetPipelineState(swapped ? sidePipeline.Get() : taaPipeline.Get());
        list->SetComputeRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{tables.ptr + UINT64(turn) * 6 * viewIncrement});
        const float jitter[4] = {kTaaJitterX[index % 8], kTaaJitterY[index % 8], float(index), 0.0f};
        list->SetComputeRoot32BitConstants(1, 4, jitter, 0);
        const UINT groupsX = swapped ? kTaaGroupsX : kWidth / 16;
        if (index != passlessFrame) list->Dispatch(groupsX - UINT(index == shortDispatch), kTaaGroupsY, 1);
        if (postPass)
        {
            list->SetPipelineState(postPipeline.Get());
            list->Dispatch(kTaaGroupsX, kTaaGroupsY, 1);
        }
        const D3D12_RESOURCE_BARRIER back = Transition(history[turn ^ 1].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &back);
        if (index == copiedFrame - 1 || index == foreignFrame - 1)
        {
            const bool fromHistory = index == copiedFrame - 1;
            auto* from = fromHistory ? history[turn].Get() : picture.Get();
            const auto state = fromHistory ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            if (!fromHistory)
            {
                const auto reuse = Transition(unrelated.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                list->ResourceBarrier(1, &reuse);
            }
            const auto src = Transition(from, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1, &src);
            list->CopyResource(unrelated.Get(), from);
            const D3D12_RESOURCE_BARRIER restored[] = {
                Transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, state),
                Transition(unrelated.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
            list->ResourceBarrier(2, restored);
        }
        if (screened)
        {
            const auto shown = Transition(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &shown);
            list->SetGraphicsRootSignature(screenRoot.Get());
            list->SetPipelineState(screenPipeline.Get());
            list->SetGraphicsRootDescriptorTable(0, D3D12_GPU_DESCRIPTOR_HANDLE{tables.ptr + UINT64(12) * viewIncrement});
            list->SetGraphicsRoot32BitConstants(1, 4, sceneParams, 0);
            list->OMSetRenderTargets(1, &screenRtv, FALSE, nullptr);
            const D3D12_INDEX_BUFFER_VIEW indices{indexBuffer->GetGPUVirtualAddress(), 12, DXGI_FORMAT_R32_UINT};
            list->IASetIndexBuffer(&indices);
            list->DrawIndexedInstanced(3, 1, 0, 0, 0);
            const auto written = Transition(output.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &written);
        }
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (sharing && !readDepthTwice(sharing > 1)) return false;
        live12::PresentedTexture(index < 12 || index == unpresented ? nullptr : screened ? screen.Get() : output.Get());
        if (FAILED(feedAllocator->Reset()) || FAILED(feedList->Reset(feedAllocator.Get(), nullptr))) return false;
        live12::Capture(feedList.Get(), capture);
        if (FAILED(feedList->Close())) return false;
        ID3D12CommandList* const feedLists[] = {feedList.Get()};
        queue->ExecuteCommandLists(1, feedLists);
        live12::EndFrame();
        return drain();
    };
    // A texel of an R16G16B16A16 texture that rests in `state`, once the frame is over.
    const auto texelOf = [&](ID3D12Resource* source, D3D12_RESOURCE_STATES state, uint16_t (&texel)[4]) {
        Readback readback;
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)) || !RecordReadback(device.Get(), list.Get(), source, state, readback)
            || FAILED(list->Close()))
            return false;
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        return drain() && HalfTexel(readback, kWidth / 2, kHeight / 2, texel);
    };
    char line[640]{};

    // Watching: the pass is found every frame and kept (its camera offset not known yet), until the offset is found.
    int index = 0;
    live12::SetTaaHandler(&TaaHandler);
    for (; index < kTaaFrames; ++index)
    {
        const bool reject = index == unpresented + 1 || index == foreignFrame || index == shortDispatch;
        live12::SetGameEffects(true, reject || index == copiedFrame);
        live12::SetTaaEvent(index == partialFrame || index == roundedFrame);
        if (!frame(index, false)) return Fail("TAA: a watched frame");
        if (index < 12 && live12::PassLayout()) return Fail("TAA: learned a pass without a displayed target");
        if (index == passlessFrame && (capture.taaKept || capture.taaLeftOut)) return Fail("TAA: a pass in the frame without one");
        // Four frames on: the first after it reads a history the frame without the pass left as it was.
        if (index == passlessFrame + 4 && !capture.taaKept) return Fail("TAA: the pass was not found again after the frame without it");
        if (reject || index == copiedFrame)
        {
            uint16_t pixel[4]{};
            if (!texelOf(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, pixel)) return Fail("TAA: provenance readback");
            std::printf("TAA history %d: kept=%d left_out=%d red=%04X layout=%llx\n", index, int(capture.taaKept),
                int(capture.taaLeftOut), pixel[0], (unsigned long long)live12::PassLayout());
            if (index == foreignFrame && pixel[0] != 0x3900) return Fail("TAA: foreign view did not render the game's own shader");
            if (index == shortDispatch && pixel[0] == 0x3800) return Fail("TAA: replaced a partial 16x8 dispatch");
            if (index == copiedFrame && (capture.taaKept || !capture.taaLeftOut || pixel[0] != 0x3800))
                return Fail("TAA: a complete copy of the presented history was not recognized");
        }
        if (reject && (!capture.taaKept || capture.taaLeftOut))
            return Fail("TAA: changed a pass without proven coverage and presented history");
        if (index == partialFrame)
        {
            const auto& offered = gTaaHandled.pass;
            std::printf("TAA offset: %d call(s), %ux%u+%u+%u to %ux%u, layout=%llx, kept=%d\n",
                gTaaHandled.calls, offered.width, offered.height, offered.left, offered.top, offered.outputWidth,
                offered.outputHeight, (unsigned long long)live12::PassLayout(), int(capture.taaKept));
            if (gTaaHandled.calls != 1 || !capture.taaLeftOut || offered.left != 92 || offered.top != 50 ||
                offered.width != 320 || offered.height != 180 || offered.depthWidth != 320 || offered.depthHeight != 180 ||
                offered.velocityWidth != 320 || offered.velocityHeight != 180 || offered.outputWidth != kWidth ||
                offered.outputHeight != kHeight || offered.output != output.Get())
                return Fail("TAA: did not offer the active input rectangle and displayed output");
            uint16_t pixel[4]{};
            if (!texelOf(history[UINT(index) & 1].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, pixel) ||
                pixel[3] != 0x3400) return Fail("TAA: the DLSS event lost the game's history");
        }
        if (index == roundedFrame)
        {
            const auto& offered = gTaaHandled.pass;
            std::printf("TAA rounded targets: %d call(s), %ux%u+%u+%u to %ux%u, kept=%d\n", gTaaHandled.calls, offered.width, offered.height,
                offered.left, offered.top, offered.outputWidth, offered.outputHeight, int(capture.taaKept));
            if (gTaaHandled.calls != 2 || !capture.taaLeftOut || offered.left || offered.top || offered.width != kWidth ||
                offered.height != kHeight - 3 || offered.depthHeight != kHeight - 3 || offered.velocityHeight != kHeight - 3 ||
                offered.outputHeight != kHeight) return Fail("TAA: did not offer the view in targets rounded up");
        }
    }
    if (!live12::PassLayout() || gTaaHandled.calls != 2) return Fail("TAA: missing proven history or extra event");
    std::printf("TAA provenance: copied history accepted, missing Present and unrelated prior texture both kept\n");
    gTaaHandled.calls = 0;
    live12::Describe(line, sizeof(line));
    std::printf("%s\n", line);
    if (!capture.taaKept || capture.taaLeftOut) return Fail("TAA: the pass was not found, or not kept while nothing was asked of it");
    // unrealup.1: what the pass works on and writes is told whether it is kept or left out.
    const auto sized = [&]() {
        return capture.taaWidth == kWidth && capture.taaHeight == kHeight && capture.taaOutputWidth == kWidth
            && capture.taaOutputHeight == kHeight;
    };
    if (!sized()) return Fail("TAA: the sizes of the kept pass");
    if (capture.gameJitterPeriod != 8 || !std::strstr(line, "jit_period=8")) return Fail("TAA: the camera offset was not found in the pass's root constants");
    uint16_t texel[4]{};
    if (!texelOf(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, texel)) return Fail("TAA: readback of the pass's image");
    std::printf("TAA kept: output texel %04X %04X %04X %04X\n", texel[0], texel[1], texel[2], texel[3]);
    if (texel[0] == 0x3800) return Fail("TAA: the pass's own image looks like the picture: the case cannot tell them apart");

    // Replace the displayed output alone. The original shader must still write the history.
    live12::SetGameEffects(true, true);
    if (!frame(index, false)) return Fail("TAA: the frame that leaves the pass out");
    std::printf("TAA left out: capture left_out=%d kept=%d offset=(%.4f, %.4f) period=%u\n", int(capture.taaLeftOut), int(capture.taaKept),
        double(capture.gameJitterX), double(capture.gameJitterY), capture.gameJitterPeriod);
    if (!capture.taaLeftOut || capture.taaKept) return Fail("TAA: the pass was not left out");
    if (!sized()) return Fail("TAA: the sizes of the pass left out");
    if (capture.gameJitterX != kTaaJitterX[index % 8] || capture.gameJitterY != kTaaJitterY[index % 8])
        return Fail("TAA: the capture's camera offset is not the one the frame was drawn with");
    if (!texelOf(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, texel)) return Fail("TAA: readback of the output");
    if (texel[0] != 0x3800 || texel[1] != 0x3400 || texel[2] != 0x3000 || texel[3] != 0x3C00) return Fail("TAA: the output does not hold the picture");
    if (!texelOf(history[UINT(index) & 1].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, texel)
        || texel[0] != 0x3800 || texel[3] != 0x3400)
        return Fail("TAA: the history does not hold the game's result");
    std::printf("TAA outputs: display u1 replaced, history u0 preserved alpha %04X\n", texel[3]);
    ++index;

    // The TAA event: the handler's image in the output, history preserved, and the pass after it working with the
    // bindings the game gave the anti-aliasing pass (the handler left others on the list).
    live12::SetGameEffects(true, false);
    live12::SetTaaHandler(&TaaHandler);
    live12::SetTaaEvent(true);
    if (!frame(index, true)) return Fail("TAA: the frame of the event");
    live12::SetTaaEvent(false);
    std::printf("TAA event: %d call(s), capture left_out=%d offset=(%.4f, %.4f)\n", gTaaHandled.calls, int(capture.taaLeftOut),
        double(capture.gameJitterX), double(capture.gameJitterY));
    if (gTaaHandled.calls != 1) return Fail("TAA: the handler was not offered the pass once");
    const live12::TaaPass& offered = gTaaHandled.pass;
    if (offered.picture != picture.Get() || offered.output != output.Get() || offered.depth != depth.Get() || offered.velocity != velocity.Get())
        return Fail("TAA: the handler was not given the pass's picture, output, depth and vectors");
    if (offered.pictureFormat != DXGI_FORMAT_R16G16B16A16_FLOAT || offered.outputViewFormat != DXGI_FORMAT_R16G16B16A16_FLOAT
        || offered.velocityFormat != kVelocityFormat || offered.width != kWidth || offered.outputWidth != kWidth || !offered.reversedKnown || !offered.reversed)
        return Fail("TAA: the formats, sizes or depth direction the handler was given");
    if (offered.jitterX != kTaaJitterX[index % 8] || offered.jitterY != kTaaJitterY[index % 8] || offered.period != 8)
        return Fail("TAA: the camera offset the handler was given");
    if (!capture.taaLeftOut || capture.taaKept) return Fail("TAA: the event's frame is not reported as left out");
    if (!texelOf(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, texel)) return Fail("TAA: readback of the output after the event");
    if (texel[0] != 0x3A00 || texel[1] != 0x3800 || texel[2] != 0x3400) return Fail("TAA: the output does not hold the handler's image");
    // The pass after it wrote the root constants the game set for the anti-aliasing pass into this frame's history
    // through the game's table.
    if (!texelOf(history[UINT(index) & 1].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, texel)) return Fail("TAA: readback of the history after the event");
    std::printf("TAA event: history texel %04X %04X %04X %04X\n", texel[0], texel[1], texel[2], texel[3]);
    const uint16_t halves[8] = {0x3400, 0xB400, 0x3000, 0xB600, 0x3600, 0xB000, 0x2C00, 0xAC00};
    const uint16_t halvesY[8] = {0xB000, 0x3600, 0xB600, 0x3000, 0xB400, 0x3400, 0xAC00, 0x2C00};
    if (texel[0] != halves[index % 8] || texel[1] != halvesY[index % 8])
        return Fail("TAA: the pass after the event did not find the game's bindings put back");
    if (!texelOf(sideOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, texel) || texel[0] != 0x3B00)
        return Fail("TAA: the secondary pass lost its image");
    live12::SetGameEffects(true, true);
    for (int i = 0; i < 6; ++i)
    {
        if (!frame(++index, false)) return Fail("TAA: switched pipeline frame");
        if (capture.taaLeftOut) return Fail("TAA: inherited another pipeline's jitter");
    }
    if (!capture.taaKept || capture.gameJitterPeriod || !live12::PassLayout() ||
        !texelOf(output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, texel) || texel[0] != 0x3B00)
        return Fail("TAA: switched pipeline did not keep its own output while relearning");
    std::printf("TAA views: secondary kept, displayed chosen, new pipeline red=%04X period=%u\n",
        texel[0], capture.gameJitterPeriod);

    // V1.8.1: one pass more between the image and the screen, drawn from an index buffer. It has to be followed.
    screened = true;
    for (int i = 0; i < 6; ++i)
        if (!frame(++index, false)) return Fail("TAA: a frame shown through a pass of its own");
    if (!live12::PassLayout()) return Fail("TAA: an indexed full-screen pass was not followed back from the screen");
    if (!texelOf(screen.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, texel) || texel[0] != 0x3B00)
        return Fail("TAA: the screen does not hold the image");
    std::printf("TAA screen: followed through an indexed draw, layout=%llx\n", (unsigned long long)live12::PassLayout());

    // unrealup.3: an effect with a history of its own at half size, on the way to the screen before the anti-aliasing
    // (Grounded). The trace meets it, and it is not counted against the one pass that can be replaced.
    halved = true;
    for (int i = 0; i < 6; ++i)
        if (!frame(++index, false)) return Fail("TAA: a frame with a half-size effect");
    halved = false;
    const auto traced = live12::testing::Traced();
    std::printf("TAA half-size effect: anti-aliasing passes %u, others %u, layout=%llx\n", traced.temporal, traced.others,
        (unsigned long long)live12::PassLayout());
    if (!traced.others) return Fail("TAA: the half-size effect was not met on the way back from the screen");
    if (traced.temporal != 1 || !live12::PassLayout()) return Fail("TAA: a half-size effect was taken for a second anti-aliasing pass");

    // V1.8.1: the scene's depth stays usable while both queues read it at once. Also where nothing says
    // that the presenting queue comes after the compute queue's read (RE Engine): it is read by a shader, in its state.
    if (!capture.depthFresh) return Fail("TAA: no depth before the second queue");
    const auto sameDepth = [&] {
        Readback game, copy;
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))
            || !RecordReadback(device.Get(), list.Get(), depth.Get(), depthResting, game)
            || !RecordReadback(device.Get(), list.Get(), capture.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, copy)
            || FAILED(list->Close())) return false;
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        std::vector<uint8_t> a, b;
        if (!drain() || !Texels(game, a) || !Texels(copy, b) || a.size() != b.size()) return false;
        return a == b && std::any_of(a.begin(), a.end(), [](uint8_t value) { return value != 0; });
    };
    for (const int step : {2, 2, 1, 1, 2, 1})
    {
        sharing = step;
        const bool ran = frame(++index, false);
        sharing = 0;
        live12::Describe(line, sizeof(line));
        std::printf("TAA depth on two queues: joined=%d fresh=%d %s\n", int(step == 2), int(capture.depthFresh), line);
        if (!ran) return Fail("TAA: a frame whose depth two queues read");
        if (!capture.depthFresh || !sameDepth()) return Fail("TAA: the depth two queues read");
    }

    if (!live12::MipBiasFixed()) return Fail("TAA: the sampler built into the scene's root signature was not seen");
    live12::Detach();
    live12::testing::Reset();
    if (device->GetDeviceRemovedReason() != S_OK) return Fail("TAA: the device was removed");
    if (checked && LayerErrors()) return Fail("TAA: the debug layer reported errors");
    std::printf("live D3D12 observer, the game's anti-aliasing pass on WARP: passed\n");
    return 0;
}

// mipbias.2: samplers the game set up once take a new bias where they are, read back through a shader. The image's mip levels each
// hold their own number, and it is read at level 2: a bias of -1 reads 1.
const char kSamplerShader[] = R"(
Texture2D<float> image : register(t0);
SamplerState made : register(s0);
SamplerState copied : register(s1);
SamplerState clamped : register(s2);
SamplerState built : register(s3);
RWByteAddressBuffer result : register(u0);
[numthreads(1, 1, 1)] void SamplersCS()
{
    float2 at = 0.5, across = float2(0.25, 0), down = float2(0, 0.25);
    result.Store4(0, asuint(float4(image.SampleGrad(made, at, across, down), image.SampleGrad(copied, at, across, down),
        image.SampleGrad(clamped, at, across, down), image.SampleGrad(built, at, across, down))));
}
)";

// queueshare.1: DLSS 5's place at the queues' submissions (live12::ShareSubmit).
std::atomic<uint32_t> gSharedSubmissions{0};
live12::SubmitFn gSharedRuntime = nullptr;
void STDMETHODCALLTYPE SharedSubmission(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    gSharedSubmissions.fetch_add(1);
    gSharedRuntime(queue, count, lists);
}
void STDMETHODCALLTYPE OtherSubmission(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    gSharedRuntime(queue, count, lists);
}

int RunSamplers(bool checked)
{
    using scene_feed::mip_bias::Renewal;
    live12::testing::Reset();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))
        || FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return Skip("samplers: no Direct3D 12 device on WARP");
    ComPtr<ID3D12InfoQueue> infoQueue;
    struct InfoQueueScope { ~InfoQueueScope() { gInfoQueue = nullptr; } } infoQueueScope;
    if (checked && SUCCEEDED(device.As(&infoQueue)) && infoQueue) gInfoQueue = infoQueue.Get();
    if (!live12::testing::Force(device.Get())) return Fail("samplers: the hooks");
    if (!live12::MipBiasHooked()) return Fail("samplers: the samplers' hooks");
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence, gate;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)))) return Fail("samplers: queue, list and fences");
    UINT64 fenceValue = 0;
    const auto drain = [&]() {
        // No event: the wait returns once the fence is there.
        return SUCCEEDED(queue->Signal(fence.Get(), ++fenceValue)) && SUCCEEDED(fence->SetEventOnCompletion(fenceValue, nullptr));
    };
    // queueshare.1: one other is called in the runtime's place from here on, once a submission; every case after this runs so.
    void* const submit = (*reinterpret_cast<void***>(queue.Get()))[10];
    live12::SubmitFn runtime = nullptr;
    if (live12::ShareSubmit(reinterpret_cast<void*>(&SharedSubmission), &SharedSubmission, &runtime) || runtime)
        return Fail("samplers: a method the observer did not hook was shared");
    if (!live12::ShareSubmit(submit, &SharedSubmission, &gSharedRuntime) || !gSharedRuntime
        || reinterpret_cast<void*>(gSharedRuntime) == submit) return Fail("samplers: the submissions were not shared");
    if (live12::ShareSubmit(submit, &OtherSubmission, &runtime) || runtime) return Fail("samplers: the submissions were shared twice");
    ID3D12CommandList* const empty[] = {list.Get()};
    if (FAILED(list->Close())) return Fail("samplers: the empty list");
    const uint32_t submissions = gSharedSubmissions.load();
    queue->ExecuteCommandLists(1, empty);
    if (!drain() || gSharedSubmissions.load() != submissions + 1) return Fail("samplers: a submission did not come through once");
    if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return Fail("samplers: the empty list again");

    D3D12_STATIC_SAMPLER_DESC built{};
    built.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    built.AddressU = built.AddressV = built.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    built.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    built.MaxLOD = D3D12_FLOAT32_MAX;
    built.ShaderRegister = 3;
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    ranges[1].NumDescriptors = 3;
    D3D12_ROOT_PARAMETER parameters[3]{};
    for (UINT index = 0; index < 2; ++index) {
        parameters[index].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[index].DescriptorTable.NumDescriptorRanges = 1;
        parameters[index].DescriptorTable.pDescriptorRanges = &ranges[index];
    }
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 3;
    rootDesc.pParameters = parameters;
    rootDesc.NumStaticSamplers = 1;
    rootDesc.pStaticSamplers = &built;
    ComPtr<ID3DBlob> blob, errors, code;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))
        || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) return Fail("samplers: root signature");
    if (FAILED(D3DCompile(kSamplerShader, sizeof(kSamplerShader) - 1, nullptr, nullptr, nullptr, "SamplersCS", "cs_5_0", 0, 0, &code, &errors)))
        return Fail(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "samplers: shader");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineDesc{};
    pipelineDesc.pRootSignature = root.Get();
    pipelineDesc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pipeline;
    if (FAILED(device->CreateComputePipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)))) return Fail("samplers: pipeline");

    // The image: 16 x 16, five levels, each full of its own number.
    constexpr UINT kSide = 16, kLevels = 5;
    D3D12_HEAP_PROPERTIES local{}, upload{}, back{};
    local.Type = D3D12_HEAP_TYPE_DEFAULT;
    upload.Type = D3D12_HEAP_TYPE_UPLOAD;
    back.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC imageDesc{};
    imageDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    imageDesc.Width = imageDesc.Height = kSide;
    imageDesc.DepthOrArraySize = 1;
    imageDesc.MipLevels = UINT16(kLevels);
    imageDesc.Format = DXGI_FORMAT_R16_FLOAT;
    imageDesc.SampleDesc.Count = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT places[kLevels]{};
    UINT64 bytes = 0;
    device->GetCopyableFootprints(&imageDesc, 0, kLevels, 0, places, nullptr, nullptr, &bytes);
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = bytes;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_RESOURCE_DESC resultDesc = bufferDesc;
    resultDesc.Width = 256;
    D3D12_RESOURCE_DESC writtenDesc = resultDesc;
    writtenDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> image, source, result, readback;
    if (FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &imageDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&image)))
        || FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&source)))
        || FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &writtenDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&result)))
        || FAILED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &resultDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))))
        return Fail("samplers: resources");
    const uint16_t halves[kLevels] = {0x0000, 0x3C00, 0x4000, 0x4200, 0x4400};   // 0 to 4
    uint8_t* mapped = nullptr;
    if (FAILED(source->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return Fail("samplers: the image's upload");
    for (UINT level = 0; level < kLevels; ++level)
        for (UINT y = 0; y < places[level].Footprint.Height; ++y)
            for (UINT x = 0; x < places[level].Footprint.Width; ++x)
                std::memcpy(mapped + places[level].Offset + size_t(y) * places[level].Footprint.RowPitch + size_t(x) * 2, &halves[level], 2);
    source->Unmap(0, nullptr);
    for (UINT level = 0; level < kLevels; ++level) {
        D3D12_TEXTURE_COPY_LOCATION to{}, from{};
        to.pResource = image.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.SubresourceIndex = level;
        from.pResource = source.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint = places[level];
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    const auto readable = Transition(image.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    list->ResourceBarrier(1, &readable);
    ID3D12CommandList* const lists[] = {list.Get()};
    if (FAILED(list->Close())) return Fail("samplers: the image's list");
    queue->ExecuteCommandLists(1, lists);
    if (!drain()) return Fail("samplers: the image");

    // The game's heaps: the image's view, its samplers' (drawn with) and one it only copies from. All of it before DLSS upscales.
    const auto heapOf = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, bool drawn, ComPtr<ID3D12DescriptorHeap>& out) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = type;
        desc.NumDescriptors = 4;
        desc.Flags = drawn ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        return SUCCEEDED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&out)));
    };
    ComPtr<ID3D12DescriptorHeap> views, samplers, staging;
    if (!heapOf(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, true, views) || !heapOf(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, true, samplers)
        || !heapOf(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, false, staging)) return Fail("samplers: heaps");
    device->CreateShaderResourceView(image.Get(), nullptr, views->GetCPUDescriptorHandleForHeapStart());
    const UINT step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const auto slot = [&](UINT index) { return D3D12_CPU_DESCRIPTOR_HANDLE{samplers->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * step}; };
    D3D12_SAMPLER_DESC material{};
    material.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    material.AddressU = material.AddressV = material.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    material.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    material.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_SAMPLER_DESC pass = material;
    pass.AddressU = pass.AddressV = pass.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    device->CreateSampler(&material, slot(0));
    device->CreateSampler(&material, staging->GetCPUDescriptorHandleForHeapStart());
    device->CopyDescriptorsSimple(1, slot(1), staging->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    device->CreateSampler(&pass, slot(2));

    alignas(void*) char chainStub[64]{};
    if (!live12::Attach(reinterpret_cast<IDXGISwapChain*>(chainStub), queue.Get(), kWidth, kHeight)) return Fail("samplers: Attach");
    float values[4]{};
    // What the four samplers read, on a list of the game's.
    const auto look = [&](float first, float second, float third, float fourth, const char* what) {
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pipeline.Get()))) return false;
        ID3D12DescriptorHeap* const heaps[] = {views.Get(), samplers.Get()};
        list->SetDescriptorHeaps(2, heaps);
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRootDescriptorTable(0, views->GetGPUDescriptorHandleForHeapStart());
        list->SetComputeRootDescriptorTable(1, samplers->GetGPUDescriptorHandleForHeapStart());
        list->SetComputeRootUnorderedAccessView(2, result->GetGPUVirtualAddress());
        const auto writing = Transition(result.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &writing);
        list->Dispatch(1, 1, 1);
        const auto copying = Transition(result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &copying);
        list->CopyBufferRegion(readback.Get(), 0, result.Get(), 0, sizeof(values));
        const auto resting = Transition(result.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &resting);
        if (FAILED(list->Close())) return false;
        queue->ExecuteCommandLists(1, lists);
        live12::EndFrame();
        void* data = nullptr;
        if (!drain() || FAILED(readback->Map(0, nullptr, &data))) return false;
        std::memcpy(values, data, sizeof(values));
        const D3D12_RANGE none{0, 0};
        readback->Unmap(0, &none);
        std::printf("samplers, %s: made %.2f copied %.2f clamped %.2f built %.2f\n", what, double(values[0]), double(values[1]), double(values[2]), double(values[3]));
        const float wanted[4] = {first, second, third, fourth};
        for (int index = 0; index < 4; ++index) if (std::fabs(values[index] - wanted[index]) > 0.05f) return false;
        return true;
    };
    const auto frames = [](int32_t centi, uint32_t count) { for (uint32_t frame = 0; frame < count; ++frame) live12::SetMipBias(centi); };
    char line[512]{};
    const auto says = [&](const char* text) {
        live12::DescribeMipBias(line, sizeof(line));
        if (std::strstr(line, text)) return true;
        std::printf("%s\n", line);
        return false;
    };

    frames(0, 5);
    if (!look(2, 2, 2, 2, "before DLSS")) return Fail("samplers: before DLSS");
    if (!says("heaps=1 ")) return Fail("samplers: the heap drawn with was not seen");
    frames(-100, Renewal::kWaitFrames);
    if (!look(2, 2, 2, 2, "while the game has its frames")) return Fail("samplers: written before the game had its frames");
    // A queue that does not come to rest: nothing is written, nothing hangs, and it is tried again.
    if (FAILED(queue->Wait(gate.Get(), 1))) return Fail("samplers: the queue's wait");
    const ULONGLONG start = GetTickCount64();
    frames(-100, 1);
    const ULONGLONG took = GetTickCount64() - start;
    std::printf("samplers, a queue at work: %llu ms\n", static_cast<unsigned long long>(took));
    if (took > 2000 || !says("in_place=0 ")) return Fail("samplers: a queue at work was not left alone");
    if (FAILED(gate->Signal(1))) return Fail("samplers: the queue's release");
    if (!look(2, 2, 2, 2, "after a wait in vain")) return Fail("samplers: after a wait in vain");
    frames(-100, Renewal::kRetryFrames + 1);
    if (!look(1, 1, 2, 2, "while DLSS upscales")) return Fail("samplers: not written again in place");
    if (!says("in_place=2 ")) return Fail("samplers: how many were written again");
    // Back to the game's own, not before the GPU had its rest.
    frames(0, Renewal::kRestFrames - 1);
    if (!look(1, 1, 2, 2, "at rest")) return Fail("samplers: the GPU was waited for again too soon");
    frames(0, 1);
    if (!look(2, 2, 2, 2, "without DLSS")) return Fail("samplers: the game's own bias was not put back");
    // The game's own copy takes a bias at once, and a sampler it puts another kind over is not written over.
    frames(-100, 1);
    device->CopyDescriptorsSimple(1, slot(1), staging->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    if (!look(2, 1, 2, 2, "copied by the game")) return Fail("samplers: the game's copy did not take the bias at once");
    device->CreateSampler(&pass, slot(0));
    frames(-100, Renewal::kRestFrames + Renewal::kWaitFrames);
    if (!look(2, 1, 2, 2, "another kind in its place")) return Fail("samplers: a sampler of another kind was written over");
    if (live12::MipBiasFixed()) return Fail("samplers: a compute pass's own sampler counted as the scene's");
    // A heap the game gives back is let go.
    samplers.Reset();
    frames(-100, 130);
    if (!says("heaps=0 ")) return Fail("samplers: a heap the game gave back was held");
    live12::Detach();
    live12::testing::Reset();
    if (device->GetDeviceRemovedReason() != S_OK) return Fail("samplers: the device was removed");
    if (checked && LayerErrors()) return Fail("samplers: the debug layer reported errors");
    std::printf("live D3D12 observer, the game's samplers on WARP: passed\n");
    return 0;
}

// camerasubmit.1: a game that writes its camera into a constant buffer after it recorded the draws that read it, and before it
// submits them, in three places in turns (Elden Ring). The camera of each frame is the one submitted with it, in order.
int RunCamera(bool checked)
{
    live12::testing::Reset();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))
        || FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return Skip("camera: no Direct3D 12 device on WARP");
    ComPtr<ID3D12InfoQueue> infoQueue;
    struct InfoQueueScope { ~InfoQueueScope() { gInfoQueue = nullptr; } } infoQueueScope;
    if (checked && SUCCEEDED(device.As(&infoQueue)) && infoQueue) gInfoQueue = infoQueue.Get();
    if (!live12::testing::Force(device.Get())) return Fail("camera: the hooks");
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator, feedAllocator;
    ComPtr<ID3D12GraphicsCommandList> list, feedList;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&feedAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) || FAILED(list->Close())
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, feedAllocator.Get(), nullptr, IID_PPV_ARGS(&feedList))) || FAILED(feedList->Close())
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return Fail("camera: queue, lists and fence");
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 1;
    rootDesc.pParameters = &parameter;
    ComPtr<ID3DBlob> blob, errors;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))
        || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) return Fail("camera: root signature");
    const auto sceneVs = Compile("SceneVS", "vs_5_0");   // its depth is the buffer's first number, 0.97 here
    if (!sceneVs) return Fail("camera: shader");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDesc{};
    pipelineDesc.pRootSignature = root.Get();
    pipelineDesc.VS = {sceneVs->GetBufferPointer(), sceneVs->GetBufferSize()};
    pipelineDesc.SampleMask = UINT_MAX;
    pipelineDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipelineDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipelineDesc.RasterizerState.DepthClipEnable = TRUE;
    pipelineDesc.DepthStencilState.DepthEnable = TRUE;
    pipelineDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pipelineDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    pipelineDesc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    pipelineDesc.DepthStencilState.BackFace = pipelineDesc.DepthStencilState.FrontFace;
    pipelineDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipelineDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pipelineDesc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pipeline;
    if (FAILED(device->CreateGraphicsPipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline)))) return Fail("camera: pipeline");

    D3D12_HEAP_PROPERTIES local{}, upload{};
    local.Type = D3D12_HEAP_TYPE_DEFAULT;
    upload.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC depthDesc{};
    depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    depthDesc.Width = kWidth;
    depthDesc.Height = kHeight;
    depthDesc.DepthOrArraySize = 1;
    depthDesc.MipLevels = 1;
    depthDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    depthDesc.SampleDesc.Count = 1;
    depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cleared{};
    cleared.Format = DXGI_FORMAT_D32_FLOAT;
    constexpr UINT kPlaces = 3, kPlaceBytes = 65536;   // further apart than the search reads
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = UINT64(kPlaces) * kPlaceBytes;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    heapDesc.NumDescriptors = 1;
    ComPtr<ID3D12Resource> depth, constants;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    uint8_t* mapped = nullptr;
    if (FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cleared, IID_PPV_ARGS(&depth)))
        || FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&constants)))
        || FAILED(constants->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))
        || FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&dsvHeap)))) return Fail("camera: targets");
    std::memset(mapped, 0, size_t(bufferDesc.Width));
    D3D12_DEPTH_STENCIL_VIEW_DESC viewDesc{};
    viewDesc.Format = DXGI_FORMAT_D32_FLOAT;
    viewDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    device->CreateDepthStencilView(depth.Get(), &viewDesc, dsv);

    alignas(void*) char chainStub[64]{};
    if (!live12::Attach(reinterpret_cast<IDXGISwapChain*>(chainStub), queue.Get(), kWidth, kHeight)) return Fail("camera: Attach");
    live12::SetCameraRead(true);
    live12::SetCameraTrusted(true);
    // Its offsets, in pixels: a cycle of eight, and the first of them again at the end.
    constexpr float kOffsets[8][2] = {{0.0f, -0.167f}, {-0.25f, 0.167f}, {0.25f, -0.389f}, {-0.375f, -0.056f}, {0.125f, 0.278f},
        {-0.125f, -0.278f}, {0.375f, 0.056f}, {-0.4375f, 0.389f}};
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, float(kWidth), float(kHeight), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(kWidth), LONG(kHeight)};
    scene_feed::live::SceneCapture capture;
    UINT64 fenceValue = 0;
    const auto frame = [&](int index, bool scene) {
        const UINT place = UINT(index) % kPlaces;
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), pipeline.Get()))) return false;
        list->SetGraphicsRootSignature(root.Get());
        list->SetGraphicsRootConstantBufferView(0, constants->GetGPUVirtualAddress() + UINT64(place) * kPlaceBytes);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
        for (int draw = 0; scene && draw < kSceneDraws; ++draw) list->DrawInstanced(3, 1, 0, 0);
        if (FAILED(list->Close())) return false;
        // Only now: the camera, by rows, its projection times its view. It turns and moves a little in every frame.
        const float angle = 0.002f * float(index), sine = std::sin(angle), cosine = std::cos(angle);
        const float focalY = 1.732f, focalX = focalY * float(kHeight) / float(kWidth), along = 3.0f + 0.01f * float(index), up = -1.5f, away = 12.0f;
        const float shiftX = 2.0f * kOffsets[index % 8][0] / float(kWidth), shiftY = -2.0f * kOffsets[index % 8][1] / float(kHeight);
        const float camera[16] = {focalX * cosine - shiftX * sine, 0.0f, focalX * sine + shiftX * cosine, focalX * along + shiftX * away,
            -shiftY * sine, focalY, shiftY * cosine, focalY * up + shiftY * away, 0.0f, 0.0f, 0.0f, 0.1f, -sine, 0.0f, cosine, away};
        std::memcpy(mapped + size_t(place) * kPlaceBytes, camera, sizeof(camera));
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (FAILED(feedAllocator->Reset()) || FAILED(feedList->Reset(feedAllocator.Get(), nullptr))) return false;
        live12::Capture(feedList.Get(), capture);
        if (FAILED(feedList->Close())) return false;
        ID3D12CommandList* const feedLists[] = {feedList.Get()};
        queue->ExecuteCommandLists(1, feedLists);
        live12::EndFrame();
        // No event: the wait returns once the fence is there.
        return SUCCEEDED(queue->Signal(fence.Get(), ++fenceValue)) && SUCCEEDED(fence->SetEventOnCompletion(fenceValue, nullptr));
    };
    int index = 0;
    for (; index < 60; ++index) if (!frame(index, true)) return Fail("camera: a frame");
    char line[704]{};
    live12::DescribeCamera(line, sizeof(line));
    std::printf("%s\n", line);
    const char* at = std::strstr(line, " offsets=");
    if (!at || !std::strstr(line, "place=found")) return Fail("camera: not found");
    at += 9;
    for (int back = 8; back > 0; --back) {
        float x = 0.0f, y = 0.0f;
        if (sscanf_s(at, "%f/%f", &x, &y) != 2) return Fail("camera: fewer than eight offsets");
        const float* const drawn = kOffsets[(index - back) % 8];
        if (std::fabs(x - drawn[0]) > 0.01f || std::fabs(y - drawn[1]) > 0.01f) {
            std::printf("camera, %d frame(s) back: read (%.3f, %.3f), drawn with (%.3f, %.3f)\n", back, double(x), double(y), double(drawn[0]), double(drawn[1]));
            return Fail("camera: not the one each frame was submitted with");
        }
        at = std::strchr(at, ',');
        if (at) ++at;
        else if (back > 1) return Fail("camera: fewer than eight offsets");
    }
    if (!capture.gameCameraKnown || !capture.gameCameraJitters) return Fail("camera: the capture has no camera, or not that it is offset");
    // A loading screen: no scene, and still no place for an offset of the feed's.
    for (int empty = 0; empty < 20; ++empty) if (!frame(index++, false)) return Fail("camera: a frame without a scene");
    if (!capture.gameCameraJitters) return Fail("camera: forgotten in frames without a scene");
    live12::Detach();
    live12::SetCameraRead(false);
    live12::testing::Reset();
    if (device->GetDeviceRemovedReason() != S_OK) return Fail("camera: the device was removed");
    if (checked && LayerErrors()) return Fail("camera: the debug layer reported errors");
    std::printf("live D3D12 observer, a camera written after the draws on WARP: passed\n");
    return 0;
}

// offscreenhud.2: a game that finishes its picture in a texture of its own, draws its interface there and puts that on the screen last,
// on one list or on several, with a copy, a draw, or a draw that turns red over.
const char kOffscreenShaders[] = R"(
Texture2D<float4> picture : register(t0);
float4 FullVS(uint id : SV_VertexID) : SV_Position
{
    const float2 p = float2((id << 1) & 2, id & 2);
    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}
float4 CopyPS(float4 position : SV_Position) : SV_Target { return float4(picture.Load(int3(position.xy, 0)).rgb, 1.0); }
float4 CurvePS(float4 position : SV_Position) : SV_Target
{
    const float4 shown = picture.Load(int3(position.xy, 0));
    return float4(1.0 - shown.r, shown.gb, 1.0);
}
float4 PanelPS(float4 position : SV_Position) : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }
)";

int RunOffscreen(bool checked)
{
    live12::testing::Reset();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))
        || FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return Skip("offscreen interface: no Direct3D 12 device on WARP");
    ComPtr<ID3D12InfoQueue> infoQueue;
    struct InfoQueueScope { ~InfoQueueScope() { gInfoQueue = nullptr; } } infoQueueScope;
    if (checked && SUCCEEDED(device.As(&infoQueue)) && infoQueue) gInfoQueue = infoQueue.Get();
    if (!live12::testing::Force(device.Get())) return Fail("offscreen interface: the hooks");
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> allocators[4];
    ComPtr<ID3D12GraphicsCommandList> lists[4];          // three of the game's, and the feed's
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return Fail("offscreen interface: queue and fence");
    for (int index = 0; index < 4; ++index)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[index])))
            || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[index].Get(), nullptr, IID_PPV_ARGS(&lists[index])))
            || FAILED(lists[index]->Close())) return Fail("offscreen interface: lists");
    ID3D12GraphicsCommandList* const feed = lists[3].Get();

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 1;
    rootDesc.pParameters = &parameter;
    ComPtr<ID3DBlob> blob, errors;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))
        || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))))
        return Fail("offscreen interface: root signature");
    constexpr DXGI_FORMAT kShown = DXGI_FORMAT_R8G8B8A8_UNORM;
    const auto compile = [](const char* entry, const char* target) {
        ComPtr<ID3DBlob> code, said;
        if (FAILED(D3DCompile(kOffscreenShaders, sizeof(kOffscreenShaders) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &said)))
            std::printf("shader %s: %s\n", entry, said ? static_cast<const char*>(said->GetBufferPointer()) : "");
        return code;
    };
    const auto fullVs = compile("FullVS", "vs_5_0");
    if (!fullVs) return Fail("offscreen interface: vertex shader");
    const auto pipeline = [&](const char* entry, D3D12_BLEND over, ComPtr<ID3D12PipelineState>& made) {
        const auto code = compile(entry, "ps_5_0");
        if (!code) return false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.VS = {fullVs->GetBufferPointer(), fullVs->GetBufferSize()};
        desc.PS = {code->GetBufferPointer(), code->GetBufferSize()};
        auto& blend = desc.BlendState.RenderTarget[0];
        blend.BlendEnable = over != D3D12_BLEND_ZERO;
        blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlend = blend.DestBlendAlpha = over;
        blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = kShown;
        desc.SampleDesc.Count = 1;
        return SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&made)));
    };
    ComPtr<ID3D12PipelineState> plain, curve, panel;
    if (!pipeline("CopyPS", D3D12_BLEND_ZERO, plain) || !pipeline("CurvePS", D3D12_BLEND_ZERO, curve)
        || !pipeline("PanelPS", D3D12_BLEND_INV_SRC_ALPHA, panel)) return Fail("offscreen interface: pipelines");

    constexpr auto kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr auto kTarget = D3D12_RESOURCE_STATE_RENDER_TARGET;
    const auto texture = [&](DXGI_FORMAT format, ComPtr<ID3D12Resource>& made) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kRead, nullptr, IID_PPV_ARGS(&made)));
    };
    ComPtr<ID3D12Resource> world, finished, screen;
    ComPtr<ID3D12DescriptorHeap> targets, reads;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 3;
    if (!texture(DXGI_FORMAT_R16G16B16A16_FLOAT, world) || !texture(kShown, finished) || !texture(kShown, screen)
        || FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&targets)))) return Fail("offscreen interface: textures");
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = 2;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&reads)))) return Fail("offscreen interface: views");
    const auto target = [&](UINT index) {
        auto handle = targets->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(index) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return handle;
    };
    const UINT readBytes = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto read = [&](UINT index) {
        auto handle = reads->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += UINT64(index) * readBytes;
        return handle;
    };
    device->CreateRenderTargetView(world.Get(), nullptr, target(0));
    device->CreateRenderTargetView(finished.Get(), nullptr, target(1));
    device->CreateRenderTargetView(screen.Get(), nullptr, target(2));
    auto into = reads->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(world.Get(), nullptr, into);
    into.ptr += readBytes;
    device->CreateShaderResourceView(finished.Get(), nullptr, into);

    alignas(void*) char chainStub[64]{};
    if (!live12::Attach(reinterpret_cast<IDXGISwapChain*>(chainStub), queue.Get(), kWidth, kHeight)) return Fail("offscreen interface: Attach");
    live12::SetGameEffects(true, false);
    live12::PresentedTexture(screen.Get());
    const D3D12_VIEWPORT whole{0.0f, 0.0f, float(kWidth), float(kHeight), 0.0f, 1.0f}, part{4.0f, 4.0f, float(kWidth / 4), float(kHeight / 4), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(kWidth), LONG(kHeight)};
    enum : unsigned { eHud = 1, eSecondHud = 2, eCurve = 4, eCopy = 8, eMore = 16, eRedraw = 32 };
    const struct { const char* name; int count; unsigned what; const char* said; bool kept, raw, nothing; int red; } frames[] = {
        {"the first copy", 1, eHud, "=no_last_copy_seen", false, false, false, 0},
        {"an interface, all on one list", 1, eHud, "=yes_offscreen", true, true, false, 64},
        {"it is hidden", 1, 0, "=yes_nothing_over_it", false, false, true, 0},
        {"an interface on the second list, with the copy", 2, eHud, "=yes_offscreen", true, true, false, 64},
        {"an interface on the second of three lists", 3, eHud, "=yes_offscreen", true, true, false, 64},
        {"an interface on two lists", 3, eHud | eSecondHud, "=offscreen_not_copied", false, false, false, 0},
        {"copied with a copy", 1, eHud | eCopy, "=yes_offscreen", true, true, false, 64},
        {"a copy that turns red over", 1, eHud | eCurve | eRedraw, "=yes_offscreen_drawn_again", true, false, false, 191},
        {"the same on two lists, at first", 2, eHud | eCurve, "=offscreen_image_lost", false, false, false, 0},
        {"the same on two lists", 2, eHud | eCurve, "=yes_offscreen_drawn_again", true, false, false, 191},
        {"the same without an interface", 2, eCurve, "=yes_nothing_over_it", false, false, true, 0},
        {"and more over the screen", 1, eHud | eCurve | eMore, "=yes_offscreen_drawn_again", true, false, false, 191}};
    UINT64 fenceValue = 0;
    for (const auto& frame : frames) {
        if (frame.what & eRedraw) live12::RedrawLastCopy();
        for (int index = 0; index < frame.count; ++index) {
            ID3D12GraphicsCommandList* const list = lists[index].Get();
            if (FAILED(allocators[index]->Reset()) || FAILED(list->Reset(allocators[index].Get(), nullptr))) return Fail("offscreen interface: reset");
            ID3D12DescriptorHeap* const heaps[] = {reads.Get()};
            list->SetDescriptorHeaps(1, heaps);
            list->SetGraphicsRootSignature(root.Get());
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->RSSetViewports(1, &whole);
            list->RSSetScissorRects(1, &scissor);
            const auto change = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                const D3D12_RESOURCE_BARRIER barrier = Transition(resource, from, to);
                list->ResourceBarrier(1, &barrier);
            };
            const auto bind = [&](UINT which) {
                const auto handle = target(which);
                list->OMSetRenderTargets(1, &handle, FALSE, nullptr);
            };
            const auto hud = [&] {
                list->SetPipelineState(panel.Get());
                list->RSSetViewports(1, &part);
                list->DrawInstanced(6, 1, 0, 0);
                list->DrawInstanced(6, 1, 0, 0);
                list->RSSetViewports(1, &whole);
            };
            list->SetGraphicsRootDescriptorTable(0, read(0));
            if (!index) {
                const float colour[4] = {0.25f, 0.25f, 0.5f, 1.0f};
                change(world.Get(), kRead, kTarget);
                list->ClearRenderTargetView(target(0), colour, 0, nullptr);
                change(world.Get(), kTarget, kRead);
                change(finished.Get(), kRead, kTarget);
                bind(1);
                list->SetPipelineState(plain.Get());
                list->DrawInstanced(3, 1, 0, 0);
            } else bind(1);                                  // it is a render target since the list before
            if ((frame.what & eHud) && index == (frame.count > 1 ? 1 : 0)) hud();
            if ((frame.what & eSecondHud) && index == frame.count - 1) hud();
            if (index == frame.count - 1) {
                if (frame.what & eCopy) {
                    change(finished.Get(), kTarget, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    change(screen.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
                    list->CopyResource(screen.Get(), finished.Get());
                    change(finished.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kRead);
                    change(screen.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
                } else {
                    change(finished.Get(), kTarget, kRead);
                    change(screen.Get(), kRead, kTarget);
                    bind(2);
                    list->SetPipelineState(frame.what & eCurve ? curve.Get() : plain.Get());
                    list->SetGraphicsRootDescriptorTable(0, read(1));
                    list->DrawInstanced(3, 1, 0, 0);
                    if (frame.what & eMore) {
                        // Without another bind: what the game had bound is bound again after the second copy.
                        list->SetPipelineState(panel.Get());
                        list->DrawInstanced(6, 1, 0, 0);
                    }
                    change(screen.Get(), kTarget, kRead);
                }
            }
            if (FAILED(list->Close())) return Fail("offscreen interface: close");
        }
        ID3D12CommandList* game[3] = {lists[0].Get(), lists[1].Get(), lists[2].Get()};
        queue->ExecuteCommandLists(UINT(frame.count), game);
        live12::PresentedTexture(screen.Get());
        scene_feed::live::SceneCapture capture;
        if (FAILED(allocators[3]->Reset()) || FAILED(feed->Reset(allocators[3].Get(), nullptr))) return Fail("offscreen interface: feed");
        live12::Capture(feed, capture);
        Readback clean, shown, own;
        if ((capture.beforeUi && !RecordReadback(device.Get(), feed, capture.beforeUi, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, clean))
            || !RecordReadback(device.Get(), feed, screen.Get(), kRead, shown)
            || !RecordReadback(device.Get(), feed, finished.Get(), kRead, own)) return Fail("offscreen interface: readbacks");
        if (FAILED(feed->Close())) return Fail("offscreen interface: feed close");
        ID3D12CommandList* const feedLists[] = {feed};
        queue->ExecuteCommandLists(1, feedLists);
        if (FAILED(queue->Signal(fence.Get(), ++fenceValue)) || FAILED(fence->SetEventOnCompletion(fenceValue, nullptr))) return Fail("offscreen interface: wait");
        live12::EndFrame();
        char line[1400]{};
        live12::Describe(line, sizeof(line));
        const char* const said = std::strstr(line, " before_interface=");
        std::printf("DX12 interface in a texture of the game's own, %s: %s\n", frame.name, said ? said + 1 : "not described");
        if (!said || std::strcmp(said + 17, frame.said) || bool(capture.beforeUi) != frame.kept || capture.beforeUiRaw != frame.raw
            || capture.nothingOver != frame.nothing) return Fail("offscreen interface: whether the picture before it was kept");
        std::vector<uint8_t> screenTexels, ownTexels, cleanTexels;
        if (!Texels(shown, screenTexels) || !Texels(own, ownTexels) || (frame.kept && !Texels(clean, cleanTexels))) return Fail("offscreen interface: map");
        const auto near8 = [](int a, int b) { return std::abs(a - b) <= 1; };
        // The game's own pictures are what they are without the mod: the panel in both, and red turned over by the last copy alone.
        const size_t inside = (size_t(10) * kWidth + 10) * 4, outside = (size_t(kHeight - 10) * kWidth + kWidth - 10) * 4;
        const bool turned = (frame.what & eCurve) != 0, covered = (frame.what & eMore) != 0;
        const int red = turned ? 191 : 64;
        if (!near8(ownTexels[outside], 64) || !near8(ownTexels[inside + 1], frame.what & eHud ? 255 : 64)
            || !near8(screenTexels[outside], covered ? 0 : red) || !near8(screenTexels[outside + 1], covered ? 255 : 64)
            || !near8(screenTexels[inside + 1], covered || (frame.what & eHud) ? 255 : 64)) return Fail("offscreen interface: the game's own pictures");
        for (size_t at = 0; at < cleanTexels.size(); at += 4)
            if (!near8(cleanTexels[at], frame.red) || !near8(cleanTexels[at + 1], 64) || !near8(cleanTexels[at + 2], 128)) {
                std::printf("texel %zu is %u %u %u\n", at / 4, cleanTexels[at], cleanTexels[at + 1], cleanTexels[at + 2]);
                return Fail("offscreen interface: the picture before it");
            }
    }
    live12::SetGameEffects(false, false);
    live12::Detach();
    live12::testing::Reset();
    if (device->GetDeviceRemovedReason() != S_OK) return Fail("offscreen interface: the device was removed");
    if (checked && LayerErrors()) return Fail("offscreen interface: the debug layer reported errors");
    std::printf("live D3D12 observer, an interface in a texture of the game's own on WARP: passed\n");
    return 0;
}

// apartlayer.1: a game that draws its interface into a texture of its own and lays it over the scene in the pass that fills the screen,
// or a texture the last copy reads. On one list or two. The pass turns red over, so that only drawing it again gives the right picture,
// and its pipeline, made either way, asks for a depth test it has no buffer for and for a blend that keeps nothing.
const char kApartShaders[] = R"(
Texture2D<float4> scene : register(t0);
Texture2D<float4> over : register(t1);
float4 FullVS(uint id : SV_VertexID) : SV_Position
{
    const float2 p = float2(id & 1, id >> 1);
    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}
float4 JoinPS(float4 position : SV_Position) : SV_Target
{
    const float4 s = scene.Load(int3(position.xy, 0)), o = over.Load(int3(position.xy, 0));
    return float4(float3(1.0 - s.r, s.gb) * (1.0 - o.a) + o.rgb, 1.0);
}
float4 CopyPS(float4 position : SV_Position) : SV_Target { return float4(scene.Load(int3(position.xy, 0)).rgb, 1.0); }
float4 PanelPS(float4 position : SV_Position) : SV_Target { return float4(0.0, 1.0, 0.0, 1.0); }
)";

int RunApart(bool checked)
{
    live12::testing::Reset();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))
        || FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return Skip("interface apart: no Direct3D 12 device on WARP");
    ComPtr<ID3D12InfoQueue> infoQueue;
    struct InfoQueueScope { ~InfoQueueScope() { gInfoQueue = nullptr; } } infoQueueScope;
    if (checked && SUCCEEDED(device.As(&infoQueue)) && infoQueue) gInfoQueue = infoQueue.Get();
    if (!live12::testing::Force(device.Get())) return Fail("interface apart: the hooks");
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12CommandAllocator> allocators[3];
    ComPtr<ID3D12GraphicsCommandList> lists[3];          // two of the game's, and the feed's
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return Fail("interface apart: queue and fence");
    for (int index = 0; index < 3; ++index)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[index])))
            || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[index].Get(), nullptr, IID_PPV_ARGS(&lists[index])))
            || FAILED(lists[index]->Close())) return Fail("interface apart: lists");
    ID3D12GraphicsCommandList* const feed = lists[2].Get();

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 2;
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 1;
    rootDesc.pParameters = &parameter;
    ComPtr<ID3DBlob> blob, errors;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))
        || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))))
        return Fail("interface apart: root signature");
    const auto compile = [](const char* entry, const char* target) {
        ComPtr<ID3DBlob> code, said;
        if (FAILED(D3DCompile(kApartShaders, sizeof(kApartShaders) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &said)))
            std::printf("shader %s: %s\n", entry, said ? static_cast<const char*>(said->GetBufferPointer()) : "");
        return code;
    };
    const auto fullVs = compile("FullVS", "vs_5_0");
    if (!fullVs) return Fail("interface apart: vertex shader");
    constexpr DXGI_FORMAT kShown = DXGI_FORMAT_R8G8B8A8_UNORM, kScene = DXGI_FORMAT_R10G10B10A2_UNORM;
    ComPtr<ID3D12Device2> device2;
    device.As(&device2);
    const auto pipeline = [&](const char* entry, bool over, bool tested, bool stream, ComPtr<ID3D12PipelineState>& made) {
        const auto code = compile(entry, "ps_5_0");
        if (!code) return false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.VS = {fullVs->GetBufferPointer(), fullVs->GetBufferSize()};
        desc.PS = {code->GetBufferPointer(), code->GetBufferSize()};
        auto& blend = desc.BlendState.RenderTarget[0];
        blend.BlendEnable = over || tested;
        blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlend = blend.DestBlendAlpha = over ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO;
        blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        desc.SampleMask = UINT_MAX;
        desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        desc.RasterizerState.DepthClipEnable = TRUE;
        desc.DepthStencilState.DepthEnable = tested && !checked;   // the debug layer may have something to say about it
        desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        desc.NumRenderTargets = 1;
        desc.RTVFormats[0] = kShown;
        desc.SampleDesc.Count = 1;
        if (!stream || !device2) return SUCCEEDED(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&made)));
        struct alignas(void*) Root { UINT tag; ID3D12RootSignature* value; };
        struct alignas(void*) Stage { UINT tag; D3D12_SHADER_BYTECODE value; };
        struct alignas(void*) Raster { UINT tag; D3D12_RASTERIZER_DESC value; };
        struct alignas(void*) Depth { UINT tag; D3D12_DEPTH_STENCIL_DESC value; };
        struct alignas(void*) Formats { UINT tag; D3D12_RT_FORMAT_ARRAY value; };
        struct alignas(void*) Topology { UINT tag; D3D12_PRIMITIVE_TOPOLOGY_TYPE value; };
        // Its blend is left out: nothing is blended then.
        struct { Root root; Stage vs, ps; Raster raster; Depth depth; Formats formats; Topology topology; } parts{};
        parts.root = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root.Get()};
        parts.vs = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, desc.VS};
        parts.ps = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, desc.PS};
        parts.raster = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, desc.RasterizerState};
        parts.depth = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, desc.DepthStencilState};
        parts.formats.tag = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
        parts.formats.value.NumRenderTargets = 1;
        parts.formats.value.RTFormats[0] = kShown;
        parts.topology = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, desc.PrimitiveTopologyType};
        const D3D12_PIPELINE_STATE_STREAM_DESC streamed{sizeof(parts), &parts};
        return SUCCEEDED(device2->CreatePipelineState(&streamed, IID_PPV_ARGS(&made)));
    };
    ComPtr<ID3D12PipelineState> join, streamJoin, plain, panel;
    if (!pipeline("JoinPS", false, true, false, join) || !pipeline("JoinPS", false, true, true, streamJoin) || !pipeline("CopyPS", false, false, false, plain)
        || !pipeline("PanelPS", true, false, false, panel)) return Fail("interface apart: pipelines");

    constexpr auto kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    constexpr auto kTarget = D3D12_RESOURCE_STATE_RENDER_TARGET;
    const auto texture = [&](DXGI_FORMAT format, ComPtr<ID3D12Resource>& made) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kRead, nullptr, IID_PPV_ARGS(&made)));
    };
    ComPtr<ID3D12Resource> images[4];                    // the scene, the interface, a finished picture of the game's own, the screen
    ComPtr<ID3D12DescriptorHeap> targets, reads;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 4;
    if (!texture(kScene, images[0]) || !texture(kShown, images[1]) || !texture(kShown, images[2]) || !texture(kShown, images[3])
        || FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&targets)))) return Fail("interface apart: textures");
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&reads)))) return Fail("interface apart: views");
    const auto target = [&](UINT index) {
        auto handle = targets->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(index) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return handle;
    };
    const UINT readBytes = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto read = [&](UINT index) {
        auto handle = reads->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += UINT64(index) * readBytes;
        return handle;
    };
    for (UINT index = 0; index < 4; ++index) device->CreateRenderTargetView(images[index].Get(), nullptr, target(index));
    // Two tables: the scene and the interface, and the finished picture twice.
    for (UINT index = 0; index < 4; ++index) {
        auto into = reads->GetCPUDescriptorHandleForHeapStart();
        into.ptr += SIZE_T(index) * readBytes;
        device->CreateShaderResourceView(images[index < 2 ? index : 2].Get(), nullptr, into);
    }

    alignas(void*) char chainStub[64]{};
    ID3D12Resource* const screen = images[3].Get();
    if (!live12::Attach(reinterpret_cast<IDXGISwapChain*>(chainStub), queue.Get(), kWidth, kHeight)) return Fail("interface apart: Attach");
    live12::SetGameEffects(true, false);
    live12::PresentedTexture(screen);
    const D3D12_VIEWPORT whole{0.0f, 0.0f, float(kWidth), float(kHeight), 0.0f, 1.0f}, part{4.0f, 4.0f, float(kWidth / 4), float(kHeight / 4), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(kWidth), LONG(kHeight)};
    enum : unsigned { eHud = 1, eStream = 2, eInside = 4, eMore = 8 };
    const struct { const char* name; int count; unsigned what; const char* said; bool kept; } frames[] = {
        {"the first pass", 1, eHud, "=several_pictures_joined", false},
        {"the second", 1, eHud, "=several_pictures_joined", false},
        {"the third", 1, eHud, "=several_pictures_joined", false},
        {"known by what is done to it", 1, eHud, "=yes_drawn_without_it", true},
        {"nothing in it", 1, 0, "=yes_drawn_without_it", true},
        {"drawn on another list", 2, eHud, "=yes_drawn_without_it", true},
        {"a pipeline made from a stream", 1, eHud | eStream, "=yes_drawn_without_it", true},
        {"more over the screen", 1, eHud | eMore, "=yes_drawn_without_it", true},
        {"joined in a texture, whose copy is new", 1, eHud | eInside, "=no_last_copy_seen", false},
        {"joined in a texture", 1, eHud | eInside, "=yes_offscreen", true},
        {"on another list", 2, eHud | eInside, "=yes_offscreen", true}};
    UINT64 fenceValue = 0;
    for (const auto& frame : frames) {
        for (int index = 0; index < frame.count; ++index) {
            ID3D12GraphicsCommandList* const list = lists[index].Get();
            if (FAILED(allocators[index]->Reset()) || FAILED(list->Reset(allocators[index].Get(), nullptr))) return Fail("interface apart: reset");
            ID3D12DescriptorHeap* const heaps[] = {reads.Get()};
            list->SetDescriptorHeaps(1, heaps);
            list->SetGraphicsRootSignature(root.Get());
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            list->RSSetViewports(1, &whole);
            list->RSSetScissorRects(1, &scissor);
            const auto change = [&](UINT which, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                const D3D12_RESOURCE_BARRIER barrier = Transition(images[which].Get(), from, to);
                list->ResourceBarrier(1, &barrier);
            };
            const auto bind = [&](UINT which) {
                const auto handle = target(which);
                list->OMSetRenderTargets(1, &handle, FALSE, nullptr);
            };
            if (!index) {
                const float colour[4] = {0.25f, 0.25f, 0.5f, 1.0f}, nothing[4]{};
                change(0, kRead, kTarget);
                list->ClearRenderTargetView(target(0), colour, 0, nullptr);
                change(0, kTarget, kRead);
                change(1, kRead, kTarget);
                list->ClearRenderTargetView(target(1), nothing, 0, nullptr);
                bind(1);
                if (frame.what & eHud) {
                    list->SetPipelineState(panel.Get());
                    list->RSSetViewports(1, &part);
                    list->DrawInstanced(4, 1, 0, 0);
                    list->DrawInstanced(4, 1, 0, 0);
                    list->RSSetViewports(1, &whole);
                }
                change(1, kTarget, kRead);
            }
            if (index == frame.count - 1) {
                const UINT into = frame.what & eInside ? 2 : 3;
                change(into, kRead, kTarget);
                bind(into);
                list->SetPipelineState(frame.what & eStream ? streamJoin.Get() : join.Get());
                list->SetGraphicsRootDescriptorTable(0, read(0));
                list->DrawInstanced(4, 1, 0, 0);
                if (frame.what & eMore) {
                    // Without another bind: what the game had bound is bound again after the second pass.
                    list->SetPipelineState(panel.Get());
                    list->RSSetViewports(1, &part);
                    list->DrawInstanced(4, 1, 0, 0);
                    list->RSSetViewports(1, &whole);
                }
                change(into, kTarget, kRead);
                if (frame.what & eInside) {
                    change(3, kRead, kTarget);
                    bind(3);
                    list->SetPipelineState(plain.Get());
                    list->SetGraphicsRootDescriptorTable(0, read(2));
                    list->DrawInstanced(4, 1, 0, 0);
                    change(3, kTarget, kRead);
                }
            }
            if (FAILED(list->Close())) return Fail("interface apart: close");
        }
        ID3D12CommandList* game[2] = {lists[0].Get(), lists[1].Get()};
        queue->ExecuteCommandLists(UINT(frame.count), game);
        live12::PresentedTexture(screen);
        scene_feed::live::SceneCapture capture;
        if (FAILED(allocators[2]->Reset()) || FAILED(feed->Reset(allocators[2].Get(), nullptr))) return Fail("interface apart: feed");
        live12::Capture(feed, capture);
        Readback clean, shown, own;
        if ((capture.beforeUi && !RecordReadback(device.Get(), feed, capture.beforeUi, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, clean))
            || !RecordReadback(device.Get(), feed, screen, kRead, shown)
            || !RecordReadback(device.Get(), feed, images[1].Get(), kRead, own)) return Fail("interface apart: readbacks");
        if (FAILED(feed->Close())) return Fail("interface apart: feed close");
        ID3D12CommandList* const feedLists[] = {feed};
        queue->ExecuteCommandLists(1, feedLists);
        if (FAILED(queue->Signal(fence.Get(), ++fenceValue)) || FAILED(fence->SetEventOnCompletion(fenceValue, nullptr))) return Fail("interface apart: wait");
        live12::EndFrame();
        char line[1400]{};
        live12::Describe(line, sizeof(line));
        const char* const said = std::strstr(line, " before_interface=");
        std::printf("DX12 interface in a texture of its own, %s: %s\n", frame.name, said ? said + 1 : "not described");
        if (!said || std::strcmp(said + 17, frame.said) || bool(capture.beforeUi) != frame.kept || capture.nothingOver)
            return Fail("interface apart: whether the picture without it was made");
        std::vector<uint8_t> screenTexels, ownTexels, cleanTexels;
        if (!Texels(shown, screenTexels) || !Texels(own, ownTexels) || (frame.kept && !Texels(clean, cleanTexels))) return Fail("interface apart: map");
        const auto near8 = [](int a, int b) { return std::abs(a - b) <= 1; };
        // The game's own pictures are what they are without the mod: the panel on the screen, and in its own texture still.
        const size_t inside = (size_t(10) * kWidth + 10) * 4, outside = (size_t(kHeight - 10) * kWidth + kWidth - 10) * 4;
        const bool hud = (frame.what & eHud) != 0;
        if (ownTexels[outside + 3] || ownTexels[inside + 1] != (hud ? 255 : 0) || ownTexels[inside + 3] != (hud ? 255 : 0)
            || !near8(screenTexels[outside], 191) || !near8(screenTexels[outside + 1], 64) || !near8(screenTexels[inside], hud ? 0 : 191)
            || !near8(screenTexels[inside + 1], hud ? 255 : 64)) return Fail("interface apart: the game's own pictures");
        for (size_t at = 0; at < cleanTexels.size(); at += 4)
            if (!near8(cleanTexels[at], 191) || !near8(cleanTexels[at + 1], 64) || !near8(cleanTexels[at + 2], 128)) {
                std::printf("texel %zu is %u %u %u\n", at / 4, cleanTexels[at], cleanTexels[at + 1], cleanTexels[at + 2]);
                return Fail("interface apart: the picture without it");
            }
    }
    live12::SetGameEffects(false, false);
    live12::Detach();
    live12::testing::Reset();
    if (device->GetDeviceRemovedReason() != S_OK) return Fail("interface apart: the device was removed");
    if (checked && LayerErrors()) return Fail("interface apart: the debug layer reported errors");
    std::printf("live D3D12 observer, an interface in a texture of its own on WARP: passed\n");
    return 0;
}

// FSR 2 built into an engine as shaders of its own: its order of passes and its constants, small. One pass measures the
// picture, the next makes its vectors from the scene's depth and vectors, the third builds the large image, and the last
// one sharpens it into the output.
const char kUpscalerShaders[] = R"(
cbuffer cbFSR2 : register(b0)
{
    int2 renderSize; int2 maxRenderSize; int2 displaySize; int2 colourSize; int2 lumaSize; int lumaMip; int frameIndex;
    float4 deviceToView; float2 jitter; float2 vectorScale; float2 downscale;
};
Texture2D<float> depth : register(t0);
Texture2D<float2> vectors : register(t1);
Texture2D<float4> colour : register(t2);
Texture2D<float2> dilatedIn : register(t3);
Texture2D<float4> accumulatedIn : register(t4);
RWTexture2D<float2> dilated : register(u0);
RWTexture2D<float4> accumulated : register(u1);
RWTexture2D<float4> output : register(u2);
RWTexture2D<float2> exposure : register(u3);
[numthreads(64, 1, 1)] void MeasureCS(uint3 id : SV_DispatchThreadID) { if (!id.x) exposure[uint2(0, 0)] = colour[uint2(0, 0)].xx; }
[numthreads(8, 8, 1)] void DilateCS(uint3 id : SV_DispatchThreadID) { dilated[id.xy] = vectors[id.xy] + depth[id.xy] * 1e-30; }
[numthreads(8, 8, 1)] void AccumulateCS(uint3 id : SV_DispatchThreadID)
{
    const uint2 at = id.xy * uint2(renderSize) / uint2(displaySize);
    accumulated[id.xy] = colour[at] + (accumulatedIn[id.xy] + dilatedIn[at].x + depth[at]) * 1e-30;
}
[numthreads(16, 16, 1)] void SharpenCS(uint3 id : SV_DispatchThreadID) { output[id.xy] = accumulatedIn[id.xy]; }
[numthreads(1, 1, 1)] void AfterCS(uint3 id : SV_DispatchThreadID) { dilated[id.xy] = jitter; }
)";

struct UpscalerHandled
{
    int calls = 0, resets = 0;
    game_inputs::Call call{};
    game_inputs::Answer answer = game_inputs::Answer::eReplaced;
};
UpscalerHandled gUpscalerHandled;

game_inputs::Answer UpscalerHandler(const game_inputs::Call& call) noexcept
{
    ++gUpscalerHandled.calls;
    gUpscalerHandled.resets += int(call.reset);
    gUpscalerHandled.call = call;
    if (gUpscalerHandled.answer != game_inputs::Answer::eReplaced) return gUpscalerHandled.answer;
    // DLSS's stand-in, as TaaHandler: an image over the output, and other bindings left on the list.
    D3D12_RESOURCE_BARRIER barrier = Transition(call.output.resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    call.list->ResourceBarrier(1, &barrier);
    call.list->CopyResource(call.output.resource, gTaaHandled.image);
    barrier = Transition(call.output.resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    call.list->ResourceBarrier(1, &barrier);
    call.list->SetDescriptorHeaps(1, &gTaaHandled.otherHeap);
    call.list->SetComputeRootSignature(gTaaHandled.otherRoot);
    call.list->SetPipelineState(gTaaHandled.otherPipeline);
    return gUpscalerHandled.answer;
}

int RunUpscaler(bool checked)
{
    static constexpr UINT kSceneWidth = kWidth, kSceneHeight = kHeight, kOutWidth = 960, kOutHeight = 540;
    constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, kStored = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    live12::testing::Reset();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))
        || FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return Skip("FSR 2: no Direct3D 12 device on WARP");
    ComPtr<ID3D12InfoQueue> infoQueue;
    struct InfoQueueScope { ~InfoQueueScope() { gInfoQueue = nullptr; } } infoQueueScope;
    if (checked && SUCCEEDED(device.As(&infoQueue)) && infoQueue)
    {
        D3D12_MESSAGE_SEVERITY quiet[] = {D3D12_MESSAGE_SEVERITY_WARNING, D3D12_MESSAGE_SEVERITY_INFO, D3D12_MESSAGE_SEVERITY_MESSAGE};
        D3D12_INFO_QUEUE_FILTER filter{};
        filter.DenyList.NumSeverities = UINT(std::size(quiet));
        filter.DenyList.pSeverityList = quiet;
        infoQueue->PushStorageFilter(&filter);
        gInfoQueue = infoQueue.Get();
    }
    if (!live12::testing::Force(device.Get())) return Fail("FSR 2: the hooks");
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) return Fail("FSR 2: queue");

    const D3D12_DESCRIPTOR_RANGE ranges[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 5}};
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {2, ranges};
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{}, emptyDesc{};
    rootDesc.NumParameters = 2;
    rootDesc.pParameters = parameters;
    ComPtr<ID3D12RootSignature> root, otherRoot;
    const auto rootSignature = [&](const D3D12_ROOT_SIGNATURE_DESC& desc, ComPtr<ID3D12RootSignature>& made) {
        ComPtr<ID3DBlob> blob;
        return SUCCEEDED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr))
            && SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&made)));
    };
    if (!rootSignature(rootDesc, root) || !rootSignature(emptyDesc, otherRoot)) return Fail("FSR 2: root signatures");
    enum Step { eMeasure, eDilate, eAccumulate, eSharpen, eAfter, eSteps };
    const char* const entries[eSteps] = {"MeasureCS", "DilateCS", "AccumulateCS", "SharpenCS", "AfterCS"};
    ComPtr<ID3D12PipelineState> pipelines[eSteps];
    for (int step = 0; step < eSteps; ++step)
    {
        ComPtr<ID3DBlob> code, errors;
        if (FAILED(D3DCompile(kUpscalerShaders, sizeof(kUpscalerShaders) - 1, nullptr, nullptr, nullptr, entries[step], "cs_5_0", 0, 0, &code, &errors)))
        {
            std::printf("shader %s: %s\n", entries[step], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            return Fail("FSR 2: shaders");
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root.Get();
        desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipelines[step])))) return Fail("FSR 2: pipelines");
    }

    const auto texture = [&](DXGI_FORMAT format, UINT width, UINT height, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& made) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&made)));
    };
    constexpr DXGI_FORMAT kPicture = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr D3D12_RESOURCE_FLAGS kUav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kTarget = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> colour, vectors, depth, dilated, accumulated[2], output, exposure, image;
    if (!texture(kPicture, kSceneWidth, kSceneHeight, kTarget, D3D12_RESOURCE_STATE_RENDER_TARGET, colour)
        || !texture(DXGI_FORMAT_R16G16_FLOAT, kSceneWidth, kSceneHeight, kTarget, D3D12_RESOURCE_STATE_RENDER_TARGET, vectors)
        || !texture(DXGI_FORMAT_R32_TYPELESS, kSceneWidth, kSceneHeight, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, depth)
        || !texture(DXGI_FORMAT_R16G16_FLOAT, kSceneWidth, kSceneHeight, kUav, kRead, dilated)
        || !texture(kPicture, kOutWidth, kOutHeight, kUav, kRead, accumulated[0]) || !texture(kPicture, kOutWidth, kOutHeight, kUav, kRead, accumulated[1])
        || !texture(kPicture, kOutWidth, kOutHeight, kUav, kRead, output) || !texture(DXGI_FORMAT_R32G32_FLOAT, 1, 1, kUav, kRead, exposure)
        || !texture(kPicture, kOutWidth, kOutHeight, kTarget, D3D12_RESOURCE_STATE_RENDER_TARGET, image)) return Fail("FSR 2: textures");

    D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heapDesc.NumDescriptors = 3;
    ComPtr<ID3D12DescriptorHeap> rtvs, dsvs, views, otherHeap;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&rtvs)))) return Fail("FSR 2: heaps");
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&dsvs)))) return Fail("FSR 2: heaps");
    // Tables of nine: the frame's passes with one history in turn, and the sharpening of each.
    constexpr UINT kTable = 9;
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = 4 * kTable;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&views))) || FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&otherHeap))))
        return Fail("FSR 2: heaps");
    const UINT rtvStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const UINT viewStep = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto rtv = [&](UINT index) { return D3D12_CPU_DESCRIPTOR_HANDLE{rtvs->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * rtvStep}; };
    device->CreateRenderTargetView(colour.Get(), nullptr, rtv(0));
    device->CreateRenderTargetView(vectors.Get(), nullptr, rtv(1));
    device->CreateRenderTargetView(image.Get(), nullptr, rtv(2));
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(depth.Get(), &dsv, dsvs->GetCPUDescriptorHandleForHeapStart());
    for (UINT table = 0; table < 4; ++table)
    {
        const UINT turn = table / 2;
        const auto place = [&](UINT index) { return D3D12_CPU_DESCRIPTOR_HANDLE{views->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(table * kTable + index) * viewStep}; };
        D3D12_SHADER_RESOURCE_VIEW_DESC read{};
        read.Format = DXGI_FORMAT_R32_FLOAT;
        read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        read.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        read.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(depth.Get(), &read, place(0));
        device->CreateShaderResourceView(vectors.Get(), nullptr, place(1));
        device->CreateShaderResourceView(colour.Get(), nullptr, place(2));
        device->CreateShaderResourceView(dilated.Get(), nullptr, place(3));
        device->CreateShaderResourceView(accumulated[table & 1 ? turn : turn ^ 1].Get(), nullptr, place(4));
        device->CreateUnorderedAccessView(dilated.Get(), nullptr, nullptr, place(5));
        device->CreateUnorderedAccessView(accumulated[turn].Get(), nullptr, nullptr, place(6));
        device->CreateUnorderedAccessView(output.Get(), nullptr, nullptr, place(7));
        device->CreateUnorderedAccessView(exposure.Get(), nullptr, nullptr, place(8));
    }

    ComPtr<ID3D12Resource> constants;
    uint8_t* mapped = nullptr;
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 256;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&constants)))
            || FAILED(constants->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return Fail("FSR 2: constants");
    }
    ComPtr<ID3D12CommandAllocator> allocator, feedAllocator;
    ComPtr<ID3D12GraphicsCommandList> list, feedList;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&feedAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, feedAllocator.Get(), nullptr, IID_PPV_ARGS(&feedList)))
        || FAILED(feedList->Close()) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return Fail("FSR 2: lists and fence");
    UINT64 fenceValue = 0;
    const auto submit = [&](ID3D12GraphicsCommandList* made) {
        if (FAILED(made->Close())) return false;
        ID3D12CommandList* const lists[] = {made};
        queue->ExecuteCommandLists(1, lists);
        return SUCCEEDED(queue->Signal(fence.Get(), ++fenceValue)) && SUCCEEDED(fence->SetEventOnCompletion(fenceValue, nullptr));
    };
    const auto move = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        const D3D12_RESOURCE_BARRIER barrier = Transition(resource, from, to);
        list->ResourceBarrier(1, &barrier);
    };
    const float imageColour[4] = {0.75f, 0.5f, 0.25f, 1.0f}, sceneColour[4] = {0.25f, 0.5f, 0.75f, 1.0f}, still[4] = {};
    list->ClearRenderTargetView(rtv(2), imageColour, 0, nullptr);
    move(image.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (!submit(list.Get())) return Fail("FSR 2: setup");
    gTaaHandled = TaaHandled{};
    gTaaHandled.image = image.Get();
    gTaaHandled.otherRoot = otherRoot.Get();
    gTaaHandled.otherPipeline = pipelines[eMeasure].Get();
    gTaaHandled.otherHeap = otherHeap.Get();

    static void* chainStub[1] = {};
    IDXGISwapChain* const chain = reinterpret_cast<IDXGISwapChain*>(chainStub);
    if (!live12::Attach(chain, queue.Get(), kOutWidth, kOutHeight)) return Fail("FSR 2: Attach");
    live12::SetGameEffects(true, false);
    UINT index = 0;
    uint16_t shown[4]{};
    float after[2]{};
    // One frame of the game. `side`: the pixels a group of the last pass stands for; `display`: the output's width as told
    // in its constants. Reads back the output, and what the pass after it wrote with the bindings it inherited.
    const auto frame = [&](UINT side = 16, int32_t display = int32_t(kOutWidth)) {
        const UINT turn = ++index & 1;
        float values[64]{};
        const int32_t sizes[8] = {kSceneWidth, kSceneHeight, kSceneWidth, kSceneHeight, display, kOutHeight, kSceneWidth, kSceneHeight};
        std::memcpy(values, sizes, sizeof(sizes));
        values[16] = kTaaJitterX[index % 8];
        values[17] = kTaaJitterY[index % 8];
        values[18] = 1.0f;
        values[19] = -1.0f;
        values[20] = float(kSceneWidth) / float(kOutWidth);
        values[21] = float(kSceneHeight) / float(kOutHeight);
        std::memcpy(mapped, values, sizeof(values));
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr))) return false;
        list->ClearRenderTargetView(rtv(0), sceneColour, 0, nullptr);
        list->ClearRenderTargetView(rtv(1), still, 0, nullptr);
        list->ClearDepthStencilView(dsvs->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        move(colour.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kRead);
        move(vectors.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kRead);
        move(depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, kRead);
        list->SetDescriptorHeaps(1, views.GetAddressOf());
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRootConstantBufferView(1, constants->GetGPUVirtualAddress());
        const auto pass = [&](Step step, UINT table, ID3D12Resource* written, UINT x, UINT y) {
            move(written, kRead, kStored);
            list->SetPipelineState(pipelines[step].Get());
            list->SetComputeRootDescriptorTable(0, {views->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(table * kTable) * viewStep});
            list->Dispatch(x, y, 1);
        };
        pass(eMeasure, turn * 2, exposure.Get(), 1, 1);
        move(exposure.Get(), kStored, kRead);
        pass(eDilate, turn * 2, dilated.Get(), (kSceneWidth + 7) / 8, (kSceneHeight + 7) / 8);
        move(dilated.Get(), kStored, kRead);
        pass(eAccumulate, turn * 2, accumulated[turn].Get(), (kOutWidth + 7) / 8, (kOutHeight + 7) / 8);
        move(accumulated[turn].Get(), kStored, kRead);
        pass(eSharpen, turn * 2 + 1, output.Get(), (kOutWidth + side - 1) / side, (kOutHeight + side - 1) / side);
        // Only its pipeline is set: the root signature, the heap, the table and the constants are what the pass before had.
        move(dilated.Get(), kRead, kStored);
        list->SetPipelineState(pipelines[eAfter].Get());
        list->Dispatch(1, 1, 1);
        Readback outputBack, afterBack;
        if (!RecordReadback(device.Get(), list.Get(), output.Get(), kStored, outputBack)
            || !RecordReadback(device.Get(), list.Get(), dilated.Get(), kStored, afterBack)) return false;
        move(output.Get(), kStored, kRead);
        move(dilated.Get(), kStored, kRead);
        move(colour.Get(), kRead, D3D12_RESOURCE_STATE_RENDER_TARGET);
        move(vectors.Get(), kRead, D3D12_RESOURCE_STATE_RENDER_TARGET);
        move(depth.Get(), kRead, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (!submit(list.Get()) || FAILED(feedAllocator->Reset()) || FAILED(feedList->Reset(feedAllocator.Get(), nullptr))) return false;
        scene_feed::live::SceneCapture capture;
        live12::Capture(feedList.Get(), capture);
        if (!submit(feedList.Get())) return false;
        live12::EndFrame();
        std::vector<uint8_t> texels;
        if (!HalfTexel(outputBack, kOutWidth - 1, kOutHeight - 1, shown) || !Texels(afterBack, texels)) return false;
        uint16_t packed[2]{};
        std::memcpy(packed, texels.data(), sizeof(packed));
        for (int axis = 0; axis < 2; ++axis)
            after[axis] = std::ldexp(float((packed[axis] & 0x3FF) | 0x400), int((packed[axis] >> 10) & 31) - 25) * (packed[axis] & 0x8000 ? -1.0f : 1.0f);
        return true;
    };
    const auto own = [&] { return shown[0] == 0x3400 && shown[1] == 0x3800 && shown[2] == 0x3A00; };
    const auto bound = [&] { return after[0] == kTaaJitterX[index % 8] && after[1] == kTaaJitterY[index % 8]; };
    gUpscalerHandled = {};
    for (int i = 0; i < 3; ++i)
    {
        const bool ran = frame();
        if (ran && own() && bound()) continue;
        std::printf("FSR 2 without a handler: ran=%d output %04X %04X %04X after (%.4f, %.4f)\n", int(ran), shown[0], shown[1], shown[2],
            double(after[0]), double(after[1]));
        return Fail("FSR 2: the game's own frame");
    }

    live12::SetUpscalerHandler(&UpscalerHandler);
    for (int i = 0; i < 4; ++i)
    {
        if (!frame()) return Fail("FSR 2: a frame in the handler's place");
        const game_inputs::Call& call = gUpscalerHandled.call;
        std::printf("FSR 2 frame %d: %d call(s), output %04X %04X %04X, jitter (%.4f, %.4f), reset=%d\n", i, gUpscalerHandled.calls, shown[0], shown[1],
            shown[2], double(call.jitterX), double(call.jitterY), int(call.reset));
        if (gUpscalerHandled.calls != i + 1) return Fail("FSR 2: the chain was not recognized once a frame");
        if (call.color.resource != colour.Get() || call.depth.resource != depth.Get() || call.motion.resource != vectors.Get()
            || call.output.resource != output.Get()) return Fail("FSR 2: the textures of the call");
        if (call.runtime != game_inputs::Runtime::eFsr2 || call.color.width != kSceneWidth || call.motion.height != kSceneHeight || call.output.width != kOutWidth
            || call.color.state != uint32_t(kRead) || call.depth.state != uint32_t(kRead) || call.output.state != uint32_t(kStored)) return Fail("FSR 2: sizes or states of the call");
        if (call.jitterX != kTaaJitterX[index % 8] || call.jitterY != kTaaJitterY[index % 8] || call.motionScaleX != float(kSceneWidth)
            || call.motionScaleY != -float(kSceneHeight)) return Fail("FSR 2: the numbers of the call");
        if (shown[0] != 0x3A00 || shown[1] != 0x3800 || shown[2] != 0x3400) return Fail("FSR 2: the output does not hold the handler's image");
        if (!bound()) return Fail("FSR 2: the pass after it did not find the game's bindings");
    }
    if (gUpscalerHandled.resets != 1) return Fail("FSR 2: the history is reset on the first frame alone");

    // Not taken: the game's sharpening runs as it was made, with its own bindings.
    gUpscalerHandled.answer = game_inputs::Answer::eNotTaken;
    if (!frame() || gUpscalerHandled.calls != 5 || !own() || !bound()) return Fail("FSR 2: a call not taken changed the game's frame");
    gUpscalerHandled.answer = game_inputs::Answer::eReplaced;
    // Another pass in the sharpening's place, and constants that are not FSR's: neither is offered.
    if (!frame(8) || gUpscalerHandled.calls != 5 || !own() || !bound()) return Fail("FSR 2: a pass that is not its sharpening was taken");
    if (!frame(16, int32_t(kOutWidth) + 1) || gUpscalerHandled.calls != 5 || !own() || !bound()) return Fail("FSR 2: constants that are not FSR's were taken");
    if (!frame() || gUpscalerHandled.calls != 6 || own() || gUpscalerHandled.resets != 2) return Fail("FSR 2: not taken up again with a reset");

    live12::Detach();
    live12::testing::Reset();
    constants->Unmap(0, nullptr);
    if (device->GetDeviceRemovedReason() != S_OK) return Fail("FSR 2: the device was removed");
    if (checked && LayerErrors()) return Fail("FSR 2: the debug layer reported errors");
    std::printf("live D3D12 observer, FSR 2 built into the engine on WARP: passed\n");
    return 0;
}

int main(int argc, char** argv)
{
    const bool checked = argc > 1 && !std::strcmp(argv[1], "--debug-layer");
    const int observer = Run(checked);
    if (observer == 1) return observer;
    const int samplers = RunSamplers(checked);
    if (samplers != 0) return samplers;
    const int camera = RunCamera(checked);
    if (camera != 0) return camera;
    const int offscreen = RunOffscreen(checked);
    if (offscreen != 0) return offscreen;
    const int apart = RunApart(checked);
    if (apart != 0) return apart;
    const int taa = RunTaa(checked);
    if (taa != 0) return taa;
    const int upscaler = RunUpscaler(checked);
    if (upscaler != 0) return upscaler;
    return observer;
}
