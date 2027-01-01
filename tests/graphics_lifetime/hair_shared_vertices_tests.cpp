// hairshare.1 (GitHub 271): the hair of one queue converted into one vertex buffer, on WARP. The stand-in for NVAPI's
// build reads the vertices it is given with a compute pass, where a real build reads them: each has to find its own,
// although the next conversion goes over them.
#include "rtx_hair/dots_builder.h"

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace rtx_hair;

namespace {
constexpr int kSkipped = 77;
constexpr UINT kSlots = 64;
constexpr uint64_t kOwnStep = 64ull << 10, kSharedStep = 4ull << 20, kVertexBytes = 216;
constexpr uint64_t Rounded(uint64_t primitives, uint64_t step) { return (primitives * kVertexBytes + step - 1) / step * step; }

// Every primitive's 216 bytes start with the BLAS's primitive count, which tells the BLASes of this test apart.
constexpr char kConverter[] = "cbuffer C : register(b0) { uint4 c[4]; } RWByteAddressBuffer o : register(u0);"
    "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { if (id.x < c[0].x) o.Store(c[3].w + id.x * 216, c[0].x); }";
// First and last primitive of what the build was given.
constexpr char kReader[] = "cbuffer C : register(b0) { uint slot; uint last; } ByteAddressBuffer v : register(t0);"
    "RWByteAddressBuffer o : register(u0); [numthreads(1, 1, 1)] void main() { o.Store2(slot * 8, uint2(v.Load(0), v.Load(last * 216))); }";

struct Given { D3D12_GPU_VIRTUAL_ADDRESS vertices{}; uint32_t primitives{}; };
std::vector<Given> gGiven;
ComPtr<ID3D12RootSignature> gReaderRoot;
ComPtr<ID3D12PipelineState> gReader;
ComPtr<ID3D12Resource> gFound;
int gFailures = 0;

void Check(bool condition, const char* what)
{
    if (condition) return;
    ++gFailures;
    std::printf("FAIL %s\n", what);
}

nvapi::Status __cdecl StandInPrebuild(ID3D12Device5*, nvapi::PrebuildParams*) { return nvapi::kOk; }

nvapi::Status __cdecl StandInBuild(ID3D12GraphicsCommandList4* list, const nvapi::BuildParams* params)
{
    const auto& triangles = params->pDesc->inputs.pGeometryDescs[0].triangles;
    const Given given{triangles.VertexBuffer.StartAddress, triangles.VertexCount / 18};
    if (gGiven.size() >= kSlots) return nvapi::kError;
    const UINT constants[2] = {UINT(gGiven.size()), given.primitives - 1};
    gGiven.push_back(given);
    list->SetComputeRootSignature(gReaderRoot.Get());
    list->SetPipelineState(gReader.Get());
    list->SetComputeRoot32BitConstants(0, 2, constants, 0);
    list->SetComputeRootShaderResourceView(1, given.vertices);
    list->SetComputeRootUnorderedAccessView(2, gFound->GetGPUVirtualAddress());
    list->Dispatch(1, 1, 1);
    return nvapi::kOk;
}

ComPtr<ID3DBlob> Compile(const char* source, size_t bytes)
{
    ComPtr<ID3DBlob> code, messages;
    if (FAILED(D3DCompile(source, bytes, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &messages)))
        std::printf("%s\n", messages ? static_cast<const char*>(messages->GetBufferPointer()) : "shader");
    return code;
}

nvapi::Status Hair(DotsBuilder& builder, ID3D12GraphicsCommandList4* list, uint64_t blas, uint32_t primitives, const VertexUse& recording)
{
    nvapi::GeometryDescEx geometry{};
    geometry.type = nvapi::kGeometryLss;
    geometry.lss.primitiveCount = primitives;
    nvapi::BuildDescEx desc{};
    desc.destAccelerationStructureData = blas;
    desc.inputs.type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    desc.inputs.numDescs = 1;
    desc.inputs.descsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    desc.inputs.geometryDescStrideInBytes = sizeof(geometry);
    desc.inputs.pGeometryDescs = &geometry;
    nvapi::BuildParams params{};
    params.version = nvapi::kBuildParamsVersion;
    params.pDesc = &desc;
    return builder.Build(list, params, {}, nullptr, recording);
}
}

int main()
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device5> device;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))
        || FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        std::printf("SKIPPED: no Direct3D 12 device on WARP\n");
        return kSkipped;
    }
    const auto fail = [](const char* what) { std::printf("FAIL %s\n", what); return 1; };
    const auto converter = Compile(kConverter, sizeof(kConverter) - 1), reader = Compile(kReader, sizeof(kReader) - 1);
    if (!converter || !reader) return fail("shaders");

    D3D12_ROOT_PARAMETER parameters[3]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = 2;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_ROOT_SIGNATURE_DESC rootDesc{};
    rootDesc.NumParameters = 3;
    rootDesc.pParameters = parameters;
    ComPtr<ID3DBlob> serialized, messages;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &messages))
        || FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&gReaderRoot))))
        return fail("reader root signature");
    pipeline.pRootSignature = gReaderRoot.Get();
    pipeline.CS = {reader->GetBufferPointer(), reader->GetBufferSize()};
    if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&gReader)))) return fail("reader pipeline");

    D3D12_HEAP_PROPERTIES local{}, back{};
    local.Type = D3D12_HEAP_TYPE_DEFAULT;
    back.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = kSlots * 8;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    if (FAILED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))))
        return fail("readback");
    buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&gFound))))
        return fail("results");

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocators[2];
    ComPtr<ID3D12GraphicsCommandList4> lists[2]; // DIRECT, COMPUTE
    ComPtr<ID3D12Fence> fence;
    const D3D12_COMMAND_LIST_TYPE types[2] = {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE};
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return fail("queue");
    for (int i = 0; i < 2; ++i)
        if (FAILED(device->CreateCommandAllocator(types[i], IID_PPV_ARGS(&allocators[i])))
            || FAILED(device->CreateCommandList(0, types[i], allocators[i].Get(), nullptr, IID_PPV_ARGS(&lists[i])))) return fail("lists");

    DotsBuilder builder;
    std::string error;
    if (!builder.Initialize(device.Get(), StandInPrebuild, StandInBuild,
            std::span(static_cast<const std::byte*>(converter->GetBufferPointer()), converter->GetBufferSize()), error))
        return fail(error.c_str());

    // Five hair BLASes of different sizes. Until thirty recordings were seen on one queue, each has a buffer of its own.
    const auto completed = [](void* value) noexcept { return *static_cast<uint64_t*>(value); };
    uint64_t firstQueue = 0, secondQueue = 0;
    const auto over = [&](const VertexUse& use, uint64_t& queueFence, uint64_t value) {
        use->Submit(&queueFence, completed);
        use->Finish(value, true);
        use->Detach();
    };
    const uint32_t sizes[] = {1000, 5000, 40000, 3000, 39999};
    const auto five = [&](const VertexUse& use) {
        for (uint32_t i = 0; i < 5; ++i)
            Check(Hair(builder, lists[0].Get(), 0x10000ull * (i + 1), sizes[i], use) == nvapi::kOk, "a hair build");
    };
    auto recording = std::make_shared<VertexRecording>();
    five(recording);
    over(recording, firstQueue, 1);
    auto stats = builder.Stats();
    Check(stats.poolBuffers == 5 && !stats.sharedBytes && !stats.shareRefused, "a buffer for each BLAS before the queue is known");
    for (uint32_t seen = 1; seen < OneQueue::kRecordings; ++seen) {
        recording = std::make_shared<VertexRecording>();
        Check(Hair(builder, lists[0].Get(), 0x10000, sizes[0], recording) == nvapi::kOk, "a hair build");
        over(recording, firstQueue, 1);
    }
    Check(builder.Stats().poolBuffers == 5 && !builder.Stats().sharedBytes, "still one for each");

    // From the next build on they take turns with the largest of those five.
    recording = std::make_shared<VertexRecording>();
    const size_t turns = gGiven.size();
    five(recording);
    stats = builder.Stats();
    std::printf("five hair BLASes: %llu buffer(s), %.1f MiB held, %.1f MiB retiring, %.1f MiB of vertices in all\n",
        static_cast<unsigned long long>(stats.poolBuffers), double(stats.poolBytes) / 1048576.0, double(stats.retiredBytes) / 1048576.0,
        double(stats.neededBytes) / 1048576.0);
    Check(stats.poolBuffers == 1 && stats.sharedBytes == Rounded(40000, kOwnStep) && stats.poolBytes == stats.sharedBytes, "one buffer, the largest there was");
    Check(stats.merged == 4 && stats.retiredBuffers == 4 && !stats.growths, "the other four stay until their lists are done, and no new one was made");
    Check(gGiven.size() == turns + 5 && gGiven[turns + 2].vertices == gGiven[turns + 3].vertices && gGiven[turns + 3].vertices == gGiven[turns + 4].vertices,
        "the builds read the shared buffer");
    // Hair that needs more: a larger one, in steps of 4 MB.
    Check(Hair(builder, lists[0].Get(), 0x30000, 41000, recording) == nvapi::kOk, "a hair build");
    stats = builder.Stats();
    Check(stats.sharedBytes == Rounded(41000, kSharedStep) && stats.poolBuffers == 1 && stats.growths == 1 && stats.retiredBuffers == 5, "the shared buffer grew once");

    // Each build found its own vertices, on the GPU, before the next conversion went over them.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {gFound.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    lists[0]->ResourceBarrier(1, &barrier);
    lists[0]->CopyResource(readback.Get(), gFound.Get());
    if (FAILED(lists[0]->Close())) return fail("close");
    ID3D12CommandList* const submitted[] = {lists[0].Get()};
    queue->ExecuteCommandLists(1, submitted);
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event || FAILED(queue->Signal(fence.Get(), 1)) || FAILED(fence->SetEventOnCompletion(1, event)) || WaitForSingleObject(event, 20000) != WAIT_OBJECT_0)
        return fail("GPU wait");
    CloseHandle(event);
    void* mapped = nullptr;
    if (FAILED(readback->Map(0, nullptr, &mapped)) || !mapped) return fail("map");
    uint32_t found[kSlots * 2]{};
    std::memcpy(found, mapped, sizeof(found));
    readback->Unmap(0, nullptr);
    for (size_t i = 0; i < gGiven.size(); ++i) {
        const uint32_t wanted = gGiven[i].primitives;
        if (found[i * 2] == wanted && found[i * 2 + 1] == wanted) continue;
        std::printf("build %zu of %u primitives read %u and %u\n", i, wanted, found[i * 2], found[i * 2 + 1]);
        Check(false, "a build read another BLAS's vertices");
    }
    over(recording, firstQueue, 1);
    firstQueue = 1;
    builder.Collect(GetTickCount64());
    stats = builder.Stats();
    Check(stats.poolBuffers == 1 && !stats.retiredBuffers && stats.releases == 5, "the buffers that are not needed any more go once their lists are done");

    // The lists below are only recorded. COMPUTE lists run on another queue: a buffer of their own.
    if (FAILED(allocators[0]->Reset()) || FAILED(lists[0]->Reset(allocators[0].Get(), nullptr))) return fail("reset");
    auto direct = std::make_shared<VertexRecording>(), compute = std::make_shared<VertexRecording>();
    const size_t before = gGiven.size();
    Check(Hair(builder, lists[0].Get(), 0x10000, 1000, direct) == nvapi::kOk && Hair(builder, lists[1].Get(), 0x20000, 1000, compute) == nvapi::kOk,
        "hair on both kinds of list");
    Check(builder.Stats().poolBuffers == 2 && gGiven[before].vertices != gGiven[before + 1].vertices, "a buffer for each kind of queue");
    direct->Submit(&firstQueue, completed);

    // A list that goes to a second DIRECT queue: from here on each BLAS has its own again, for good.
    auto other = std::make_shared<VertexRecording>(), last = std::make_shared<VertexRecording>();
    Hair(builder, lists[0].Get(), 0x30000, 1000, other);
    other->Submit(&secondQueue, completed);
    const size_t apart = gGiven.size();
    Hair(builder, lists[0].Get(), 0x10000, 1000, last);
    Hair(builder, lists[0].Get(), 0x30000, 1000, last);
    stats = builder.Stats();
    Check(gGiven.size() == apart + 2 && gGiven[apart].vertices != gGiven[apart + 1].vertices && gGiven[apart].vertices != gGiven[before].vertices
        && gGiven[apart + 1].vertices != gGiven[before].vertices, "two DIRECT queues: a buffer for each BLAS");
    Check(stats.poolBuffers == 3 && !stats.sharedBytes && stats.shareRefused, "and none that is shared");

    // After a close-up (#271) the same models keep building, so their private buffers never go idle.
    DotsBuilder privatePool;
    privatePool.SetSharing(false);
    if (!privatePool.Initialize(device.Get(), StandInPrebuild, StandInBuild,
            std::span(static_cast<const std::byte*>(converter->GetBufferPointer()), converter->GetBufferSize()), error))
        return fail(error.c_str());
    uint64_t privateQueue = 0;
    auto zoomed = std::make_shared<VertexRecording>();
    for (uint64_t address : {0x10000ull, 0x20000ull, 0x30000ull})
        if (Hair(privatePool, lists[0].Get(), address, 40000, zoomed) != nvapi::kOk) return fail("private close-up");
    over(zoomed, privateQueue, 1);
    auto distant = std::make_shared<VertexRecording>();
    if (Hair(privatePool, lists[0].Get(), 0x10000, 1000, distant) != nvapi::kOk
        || Hair(privatePool, lists[0].Get(), 0x20000, 23000, distant) != nvapi::kOk
        || Hair(privatePool, lists[0].Get(), 0x30000, 1000, {}) != nvapi::kOk) return fail("private zoom out");
    over(distant, privateQueue, 2);
    privateQueue = 1;
    // Replay ten seconds of collector samples ending at the latest build, without sleeping.
    const auto now = GetTickCount64();
    const auto since = now > 10000 ? now - 10000 : 1;
    privatePool.Collect(0);
    privatePool.Collect(since + 10000);
    privatePool.Collect(since);
    Check(privatePool.Stats().poolBuffers == 3, "a backward clock restarts the interval");
    privatePool.Collect(since + 10000);
    Check(privatePool.Stats().poolBuffers == 3, "a brief zoom out keeps the buffers");
    auto spike = std::make_shared<VertexRecording>();
    if (Hair(privatePool, lists[0].Get(), 0x10000, 40000, spike) != nvapi::kOk
        || Hair(privatePool, lists[0].Get(), 0x10000, 1000, spike) != nvapi::kOk) return fail("private close-up between samples");
    over(spike, privateQueue, 3);
    privatePool.Collect(since + 10001);
    Check(privatePool.Stats().poolBuffers == 3, "a large build between samples restarts the interval");
    privatePool.Collect(since);
    privatePool.Collect(since + 10001);
    const auto large = Rounded(40000, kOwnStep);
    auto trimmed = privatePool.Stats();
    Check(trimmed.models == 3 && trimmed.poolBytes == 2 * large && trimmed.retiredBytes == large,
        "trim only the oversized private buffer with tracked readers");
    auto next = std::make_shared<VertexRecording>();
    if (Hair(privatePool, lists[0].Get(), 0x10000, 1000, next) != nvapi::kOk) return fail("private reallocation");
    over(next, privateQueue, 4);
    privateQueue = 2;
    privatePool.Collect(GetTickCount64());
    Check(privatePool.Stats().retiredBytes == large, "one more reader still owns the old private buffer");
    privateQueue = 3;
    privatePool.Collect(GetTickCount64());
    trimmed = privatePool.Stats();
    Check(trimmed.poolBytes == 2 * large + Rounded(1000, kOwnStep) && !trimmed.retiredBytes && trimmed.releases == 1,
        "the next build fits the smaller model and the old buffer leaves after its last reader");

    // Nothing built for five seconds and all of it done: nothing held.
    direct->Finish(2, true); direct->Detach();
    other->Finish(2, true); other->Detach();
    for (const auto& use : {compute, last}) over(use, firstQueue, 2);
    firstQueue = secondQueue = 2;
    builder.Collect(GetTickCount64() + 6000);
    stats = builder.Stats();
    Check(!stats.poolBuffers && !stats.poolBytes && !stats.retiredBuffers && !stats.retiredBytes, "idle hair holds no memory");
    std::printf("%s\n", gFailures ? "failed" : "passed");
    return gFailures ? 1 : 0;
}
