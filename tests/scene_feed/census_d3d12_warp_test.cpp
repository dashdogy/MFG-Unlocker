// SceneFeed Step 0: the D3D12 census on a real (WARP) device, so its detours actually run. hudfind.1 passed its tests with its
// detours never exercised and then saw nothing in a game; this test exists so that can't repeat.
// Each frame: a geometry pass into colour, an R16G16_FLOAT velocity target and depth, with barriers out of RENDER_TARGET and
// DEPTH_WRITE, a copy, a dispatch, then a full-screen pass into the back buffer. Called the way the proxy will call it.
#include "scene_feed/census_d3d12.h"
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace census12 = scene_feed::census12;

namespace
{
constexpr UINT kWidth = 640, kHeight = 360;
constexpr int kFrames = 40, kDrawsPerFrame = 60;
constexpr DXGI_FORMAT kBackBufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kVelocityFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;

const char kShaders[] = R"(
cbuffer Frame : register(b0) { float4 shift; row_major float4x4 viewProjection; };
struct VOut { float4 position : SV_Position; float2 uv : TEXCOORD0; };
VOut SceneVS(uint id : SV_VertexID)
{
    VOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.uv = p;
    o.position = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.25 + 0.5 * shift.y, 1.0);
    return o;
}
struct POut { float4 color : SV_Target0; float2 velocity : SV_Target1; };
POut ScenePS(VOut i)
{
    POut o;
    float2 q = frac((i.uv + shift.xx) * 16.0);
    float v = ((q.x < 0.5) != (q.y < 0.5)) ? 0.9 : 0.1;
    o.color = float4(v, v, v, 1.0);
    o.velocity = float2(shift.x * 16.0, 0.0);
    return o;
}
float4 PostPS(float4 position : SV_Position) : SV_Target
{
    uint2 c = uint2(position.xy) / 16;
    float v = ((c.x + c.y) & 1) ? 0.9 : 0.1;
    return float4(v, v, v, 1.0);
}
[numthreads(1, 1, 1)] void NopCS() {}
)";

struct Frame { float shift[4]; float viewProjection[16]; };

int Fail(const char* what)
{
    std::printf("FAILED: %s\n", what);
    return 1;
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

// A row-vector view-projection: the fourth column's XYZ is the camera's unit forward axis.
void ViewProjection(float angle, float (&out)[16])
{
    const float c = std::cos(angle), s = std::sin(angle);
    const float view[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 3, -2, 9, 1};
    const float projection[16] = {1.2f, 0, 0, 0, 0, 2.1f, 0, 0, 0, 0, 1.001f, 1, 0, 0, -0.1f, 0};
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += view[row * 4 + k] * projection[k * 4 + column];
            out[row * 4 + column] = sum;
        }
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

size_t Count(const std::string& text, const char* what)
{
    size_t count = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++count;
    return count;
}

// `"key":[` followed by a number somewhere in the text.
bool HasFilledList(const std::string& text, const char* key)
{
    const size_t keyLength = std::strlen(key);
    for (size_t at = text.find(key); at != std::string::npos; at = text.find(key, at + 1))
    {
        const char next = at + keyLength < text.size() ? text[at + keyLength] : ']';
        if (next >= '0' && next <= '9') return true;
    }
    return false;
}

// Every occurrence of `key` in the text is followed by the number 0.
bool AllZero(const std::string& text, const char* key)
{
    const size_t keyLength = std::strlen(key);
    for (size_t at = text.find(key); at != std::string::npos; at = text.find(key, at + 1))
        if (at + keyLength + 1 >= text.size() || text[at + keyLength] != '0' || (text[at + keyLength + 1] != ',' && text[at + keyLength + 1] != '}')) return false;
    return true;
}

int CheckOutput(const std::filesystem::path& folder)
{
    std::ifstream stream(folder / "census.jsonl", std::ios::binary);
    if (!stream) return Fail("no census.jsonl");
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    std::printf("census.jsonl: %zu bytes, %zu timelines, %zu bursts\n", text.size(), Count(text, "\"type\":\"timeline\""), Count(text, "\"type\":\"burst\""));
    if (Count(text, "\"type\":\"session\"") != 1) return Fail("session line");
    if (!Count(text, "\"api\":\"d3d12\"")) return Fail("api");
    if (!Count(text, "\"type\":\"timeline\"")) return Fail("no timeline: the list hooks never ran");
    if (Count(text, "\"type\":\"burst\"") < 3) return Fail("fewer than one burst");
    if (!HasFilledList(text, "\"rtv\":[")) return Fail("no pass named a render target: the view hooks or OMSetRenderTargets never ran");
    if (!Count(text, "\"draws\":60")) return Fail("the 60 draws of the geometry pass are missing");
    if (!Count(text, "\"dispatches\":1")) return Fail("the dispatch is missing");
    if (!Count(text, "\"backbuffer\":true")) return Fail("the back buffer is not marked in resources");
    if (!Count(text, "\"op\":\"copy\"")) return Fail("the copy is missing from ops");
    if (!Count(text, "\"op\":\"clear_rtv\"") || !Count(text, "\"op\":\"clear_dsv\"")) return Fail("the clears are missing from ops");
    if (!Count(text, "\"class\":\"viewproj\"")) return Fail("the view-projection was not found (Map or root CBV hooks)");
    if (!Count(text, "\"offset\":16,")) return Fail("the matrix offset is not relative to the Map's base");
    if (!Count(text, "\"kind\":\"luma\"")) return Fail("no luma dump");
    if (!Count(text, "\"kind\":\"depth\"")) return Fail("no depth dump");
    if (!Count(text, "\"kind\":\"rg\"")) return Fail("no velocity dump");
    if (!Count(text, "\"when\":\"first_read\"")) return Fail("no first_read capture");
    if (!Count(text, "\"when\":\"present\"")) return Fail("no present capture");
    if (!Count(text, "\"src_format\":34,")) return Fail("the velocity dump does not use the view's format");
    if (Count(text, "\"skipped\"")) return Fail("a capture was skipped");
    if (!AllZero(text, "\"partial_lists\":")) return Fail("a list in the window was only partly seen");
    if (AllZero(text, "\"discarded_lists\":")) return Fail("no list was discarded: the lead-in frame's list should have been");

    size_t files = 0;
    const std::string key = "\"file\":\"";
    for (size_t at = text.find(key); at != std::string::npos; at = text.find(key, at + 1))
    {
        const size_t start = at + key.size(), end = text.find('"', start);
        const std::string name = text.substr(start, end - start);
        std::ifstream dump(folder / name, std::ios::binary);
        if (!dump) return Fail("a listed dump is missing");
        const std::vector<char> bytes((std::istreambuf_iterator<char>(dump)), std::istreambuf_iterator<char>());
        if (bytes.size() < 64 || std::memcmp(bytes.data(), "SFDUMP1\0", 8)) return Fail("bad dump header");
        uint32_t kind = 0, width = 0, height = 0;
        std::memcpy(&kind, bytes.data() + 8, 4);
        std::memcpy(&width, bytes.data() + 12, 4);
        std::memcpy(&height, bytes.data() + 16, 4);
        const size_t texel = kind == 0 ? 1 : kind == 1 ? 4 : 8;
        if (bytes.size() != 64 + size_t(width) * height * texel) return Fail("dump size");
        if (width != kWidth || height != kHeight) return Fail("dump dimensions");   // 640 wide: no decimation
        if (kind == 0)
        {
            bool varies = false;
            for (size_t index = 65; index < bytes.size() && !varies; ++index) varies = bytes[index] != bytes[64];
            if (!varies) return Fail("luma dump is flat: the copy happened before the frame was drawn or read nothing");
        }
        if (kind == 1)
        {
            float value = 0.0f;
            std::memcpy(&value, bytes.data() + 64, 4);
            if (std::fabs(value - 0.30f) > 0.01f) return Fail("depth dump does not hold the depth the draws wrote");
        }
        if (kind == 2)
        {
            float first = 0.0f;
            bool nonzero = false;
            for (size_t index = 64; index + 8 <= bytes.size() && !nonzero; index += 8)
            {
                std::memcpy(&first, bytes.data() + index, 4);
                nonzero = first != 0.0f;
            }
            if (!nonzero) return Fail("velocity dump is all zero");
        }
        ++files;
    }
    if (files < 9) return Fail("expected at least three dumps per burst frame");
    std::printf("%zu dumps verified\n", files);
    return 0;
}

int Run()
{
    const std::filesystem::path root = std::filesystem::temp_directory_path() / (L"scenefeed-census12-test-" + std::to_wstring(GetCurrentProcessId()));
    census12::testing::Options options;
    options.root = root.wstring();
    census12::testing::Force(options);

    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return Fail("factory");
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) return Fail("WARP adapter");
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return Fail("D3D12CreateDevice on WARP");

    // As the gateway does: before the game has made anything.
    census12::OnDevice(device.Get());

    const HWND window = CreateWindowExW(0, L"STATIC", L"census12 test", WS_POPUP, 0, 0, int(kWidth), int(kHeight), nullptr, nullptr, nullptr, nullptr);
    if (!window) return Fail("window");

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) return Fail("queue");

    DXGI_SWAP_CHAIN_DESC1 swapDesc{};
    swapDesc.Width = kWidth;
    swapDesc.Height = kHeight;
    swapDesc.Format = kBackBufferFormat;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.BufferCount = 2;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> chain1;
    ComPtr<IDXGISwapChain3> chain;
    if (FAILED(factory->CreateSwapChainForHwnd(queue.Get(), window, &swapDesc, nullptr, nullptr, &chain1)) || FAILED(chain1.As(&chain)))
        return Fail("swap chain");

    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 1;
    rootDesc.pParameters = &parameter;
    ComPtr<ID3DBlob> rootBlob, rootErrors;
    ComPtr<ID3D12RootSignature> rootSignature;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rootBlob, &rootErrors))
        || FAILED(device->CreateRootSignature(0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(&rootSignature))))
        return Fail("root signature");

    const auto sceneVs = Compile("SceneVS", "vs_5_0"), scenePs = Compile("ScenePS", "ps_5_0"), postPs = Compile("PostPS", "ps_5_0"), nopCs = Compile("NopCS", "cs_5_0");
    if (!sceneVs || !scenePs || !postPs || !nopCs) return 1;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = rootSignature.Get();
    pipeline.VS = {sceneVs->GetBufferPointer(), sceneVs->GetBufferSize()};
    pipeline.PS = {scenePs->GetBufferPointer(), scenePs->GetBufferSize()};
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
    pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pipeline.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    pipeline.DepthStencilState.BackFace = pipeline.DepthStencilState.FrontFace;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.NumRenderTargets = 2;
    pipeline.RTVFormats[0] = kColorFormat;
    pipeline.RTVFormats[1] = kVelocityFormat;
    pipeline.DSVFormat = kDepthFormat;
    pipeline.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> scenePipeline, postPipeline, computePipeline;
    if (FAILED(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&scenePipeline)))) return Fail("scene pipeline");
    pipeline.PS = {postPs->GetBufferPointer(), postPs->GetBufferSize()};
    pipeline.DepthStencilState.DepthEnable = FALSE;
    pipeline.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipeline.NumRenderTargets = 1;
    pipeline.RTVFormats[0] = kBackBufferFormat;
    pipeline.RTVFormats[1] = DXGI_FORMAT_UNKNOWN;
    pipeline.DSVFormat = DXGI_FORMAT_UNKNOWN;
    if (FAILED(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&postPipeline)))) return Fail("post pipeline");
    D3D12_COMPUTE_PIPELINE_STATE_DESC computeDesc{};
    computeDesc.pRootSignature = rootSignature.Get();
    computeDesc.CS = {nopCs->GetBufferPointer(), nopCs->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&computeDesc, IID_PPV_ARGS(&computePipeline)))) return Fail("compute pipeline");

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const auto texture = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = kWidth;
        desc.Height = kHeight;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = flags;
        return SUCCEEDED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)));
    };
    // Typeless like a game's: the velocity dump has to take its format from the view, and the depth from plane 0's footprint.
    ComPtr<ID3D12Resource> color, velocity, depth, history;
    if (!texture(kColorFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, color)
        || !texture(DXGI_FORMAT_R16G16_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, velocity)
        || !texture(DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, depth)
        || !texture(kColorFormat, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, history))
        return Fail("targets");

    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeapDesc.NumDescriptors = 8;
    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvHeapDesc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    if (FAILED(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap))) || FAILED(device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&dsvHeap))))
        return Fail("descriptor heaps");
    const UINT rtvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtvStart = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    const auto rtvAt = [&](UINT index) { return D3D12_CPU_DESCRIPTOR_HANDLE{rtvStart.ptr + SIZE_T(index) * rtvIncrement}; };
    const D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = dsvHeap->GetCPUDescriptorHandleForHeapStart();

    device->CreateRenderTargetView(color.Get(), nullptr, rtvAt(0));
    // The velocity view reaches slot 1 by a descriptor copy, which the census has to follow.
    D3D12_RENDER_TARGET_VIEW_DESC velocityView{};
    velocityView.Format = kVelocityFormat;
    velocityView.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(velocity.Get(), &velocityView, rtvAt(4));
    device->CopyDescriptorsSimple(1, rtvAt(1), rtvAt(4), D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_DEPTH_STENCIL_VIEW_DESC depthView{};
    depthView.Format = kDepthFormat;
    depthView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(depth.Get(), &depthView, dsvHandle);
    ComPtr<ID3D12Resource> backBuffers[2];
    for (UINT index = 0; index < 2; ++index)
    {
        if (FAILED(chain->GetBuffer(index, IID_PPV_ARGS(&backBuffers[index])))) return Fail("back buffer");
        device->CreateRenderTargetView(backBuffers[index].Get(), nullptr, rtvAt(2 + index));
    }

    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = 256;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> constants;
    if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&constants))))
        return Fail("constant buffer");
    void* mappedConstants = nullptr;
    if (FAILED(constants->Map(0, nullptr, &mappedConstants)) || !mappedConstants) return Fail("map");
    const D3D12_GPU_VIRTUAL_ADDRESS constantsAddress = constants->GetGPUVirtualAddress();

    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
        || FAILED(list->Close())
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return Fail("list and fence");
    const HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!fenceEvent) return Fail("event");
    uint64_t fenceValue = 0;

    census12::Attach(chain.Get(), queue.Get());
    const std::filesystem::path folder = census12::testing::OutputFolder();
    if (folder.empty()) return Fail("the census never attached");

    D3D12_VIEWPORT viewport{};
    viewport.Width = float(kWidth);
    viewport.Height = float(kHeight);
    viewport.MaxDepth = 1.0f;
    const D3D12_RECT scissor{0, 0, LONG(kWidth), LONG(kHeight)};
    const FLOAT black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const D3D12_RESOURCE_STATES depthRead = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    for (int index = 0; index < kFrames; ++index)
    {
        Frame frame{};
        frame.shift[0] = float(index) * 0.01f;
        frame.shift[1] = 0.1f;
        ViewProjection(0.5f + float(index) * 0.02f, frame.viewProjection);
        std::memcpy(mappedConstants, &frame, sizeof(frame));

        const UINT backIndex = chain->GetCurrentBackBufferIndex();
        ID3D12Resource* const backBuffer = backBuffers[backIndex].Get();
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), scenePipeline.Get()))) return Fail("reset");

        list->SetGraphicsRootSignature(rootSignature.Get());
        list->SetGraphicsRootConstantBufferView(0, constantsAddress);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->ClearRenderTargetView(rtvAt(0), black, 0, nullptr);
        list->ClearRenderTargetView(rtvAt(1), black, 0, nullptr);
        list->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        const D3D12_CPU_DESCRIPTOR_HANDLE firstTarget = rtvAt(0);
        list->OMSetRenderTargets(2, &firstTarget, TRUE, &dsvHandle);
        for (int draw = 0; draw < kDrawsPerFrame; ++draw) list->DrawInstanced(3, 1, 0, 0);

        // The census captures velocity and depth here, right after this barrier, on this list.
        const D3D12_RESOURCE_BARRIER leaving[3] = {
            Transition(color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
            Transition(velocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            Transition(depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, depthRead)};
        list->ResourceBarrier(3, leaving);
        list->CopyResource(history.Get(), color.Get());

        list->SetComputeRootSignature(rootSignature.Get());
        list->SetPipelineState(computePipeline.Get());
        list->SetComputeRootConstantBufferView(0, constantsAddress);
        list->Dispatch(1, 1, 1);

        const D3D12_RESOURCE_BARRIER toTarget = Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(1, &toTarget);
        const D3D12_CPU_DESCRIPTOR_HANDLE backBufferHandle = rtvAt(2 + backIndex);
        list->OMSetRenderTargets(1, &backBufferHandle, FALSE, nullptr);
        list->SetPipelineState(postPipeline.Get());
        list->DrawInstanced(3, 1, 0, 0);

        const D3D12_RESOURCE_BARRIER closing[4] = {
            Transition(backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT),
            Transition(color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            Transition(velocity.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
            Transition(depth.Get(), depthRead, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
        list->ResourceBarrier(4, closing);
        if (FAILED(list->Close())) return Fail("close");
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);

        census12::BeforePresent(chain.Get());
        if (FAILED(chain->Present(0, 0))) return Fail("Present");
        census12::AfterPresent(chain.Get());

        if (FAILED(queue->Signal(fence.Get(), ++fenceValue))) return Fail("signal");
        if (fence->GetCompletedValue() < fenceValue)
        {
            if (FAILED(fence->SetEventOnCompletion(fenceValue, fenceEvent)) || WaitForSingleObject(fenceEvent, 10000) != WAIT_OBJECT_0) return Fail("GPU wait");
        }
    }
    census12::testing::WaitForWriter();
    census12::Detach(chain.Get());
    CloseHandle(fenceEvent);
    const int result = CheckOutput(folder);
    if (!result)
    {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        std::printf("census D3D12 on WARP: passed\n");
    }
    else std::printf("output kept at %ls\n", folder.c_str());
    DestroyWindow(window);
    return result;
}
}

int main()
{
    return Run();
}
