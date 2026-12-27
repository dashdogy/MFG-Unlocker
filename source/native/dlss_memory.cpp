#include "dlss_memory.h"
#include "dlss_memory_resize.generated.h"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <vector>

namespace dlss_memory
{
namespace
{
using Microsoft::WRL::ComPtr;

// On a piece of ours: that it is one, and the heap it lies in, which stays as long as the piece does.
constexpr GUID kOurs{0x7c1f0b52, 0x3d0e, 0x4c5a, {0x9b, 0x1e, 0x52, 0x0d, 0x6f, 0x2a, 0x91, 0x04}};
constexpr GUID kHeap{0x7c1f0b52, 0x3d0e, 0x4c5a, {0x9b, 0x1e, 0x52, 0x0d, 0x6f, 0x2a, 0x91, 0x05}};
// With the memory full a frame took a second (The Witcher 3): then the GPU can still be at work with what was used that long ago.
constexpr uint64_t kLateMs = 3000, kRestMs = 1000, kSurelyMs = 5000, kSurelyEvaluations = 8;
constexpr size_t kTiny = 4, kFirstSized = 3;   // the places from this one on are of the render size

struct Picture { ComPtr<ID3D12Heap> heap; D3D12_RESOURCE_DESC desc{}; };
struct Network
{
    bool used = false;
    uintptr_t handle = 0;   // 0: its Create is under way
    Order order{};
    ComPtr<ID3D12Device> device;
    std::array<ComPtr<ID3D12Heap>, kOwnSlots + kSharedSlots> heaps;
    std::array<Picture, kOwnSlots> pictures;   // what it knows of the frames before
    std::array<Picture, kTiny> tiny;           // and what is a pixel or so of that, in its order
    size_t tinyCount = 0;
    bool tinyLost = false;
    // It writes its two large pictures in turns, and the two tiny ones: which one is next goes by the number of its evaluations, and starting
    // over does not change that.
    uint32_t evaluations = 0, sinceSize = 0;
    uint64_t restsMs = 0, restsAt = 0;   // when it began to rest, and after how many evaluations of all of them; 0: it does not
    bool low = false;       // full.1: Windows takes its memory off the card before any other
    bool away = false;      // its memory did not come back: the GPU must not come near it
    uint32_t placed = 0, others = 0;
};
struct Late { IUnknown* resource = nullptr; uint64_t ms = 0, at = 0; };
struct Resizer
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> plain, isSigned;
    ComPtr<ID3D12DescriptorHeap> heap;
    static constexpr UINT kTables = 48;   // three for a hand-over: the first ones are used again sixteen changes later
    UINT next = 0, step = 0;
};

std::mutex gMoveMutex;   // full.1: a network's memory is given back and asked for again by one at a time; taken before gMutex
std::mutex gMutex;
std::array<Network, 12> gNetworks;   // guarded by gMutex, as is the rest
std::vector<Late> gLate;
Resizer gResizer;
uint64_t gPlaced = 0, gOthers = 0, gEvaluated = 0;
uint32_t gHandOvers = 0;
std::atomic<uint32_t> gUsed{0};
std::atomic<void*> gBefore{nullptr}, gBeforeRelease{nullptr};   // the last callbacks that were not ours, for a call outside of a Scope
// first.1: NVIDIA's runtime asked a callback of ours at some time, and whether it is of no use to keep networks for a hand-over.
std::atomic<bool> gAsked{false}, gRefuses{false};
std::atomic<bool> gWanted{true};   // stock.1: Want
std::atomic<LogCallback> gLog{nullptr};

struct Call { size_t network = 0; void* allocate = nullptr; void* release = nullptr; bool creates = false; };
thread_local Call* tCall = nullptr;

#if defined(MFG_DLSS_MEMORY_TESTING)
std::atomic<testing::Clock> gClock{nullptr};
std::atomic<testing::Rest> gRest{testing::Rest::ePull};
std::atomic<bool> gPlain{false};
testing::Rest HowToRest() noexcept { return gRest.load(std::memory_order_acquire); }
bool Plain() noexcept { return gPlain.load(std::memory_order_acquire); }
#else
enum class Rest { eNot, eLow, ePull, eEvict };
constexpr Rest HowToRest() noexcept { return Rest::ePull; }
constexpr bool Plain() noexcept { return false; }
#endif
#if defined(MFG_DLSS_MEMORY_TESTING)
using testing::Rest;
#endif
uint64_t NowMs() noexcept
{
#if defined(MFG_DLSS_MEMORY_TESTING)
    if (const auto clock = gClock.load(std::memory_order_acquire)) return clock();
#endif
    return GetTickCount64();
}
void Log(const wchar_t* text) noexcept
{
    if (const LogCallback log = gLog.load(std::memory_order_acquire)) log(text);
}
// Under gMutex: whether the GPU is done with what was used last at `ms`, after `at` evaluations.
bool Passed(uint64_t ms, uint64_t at, uint64_t now, uint64_t least) noexcept
{ return now - ms >= least && (gEvaluated - at >= kSurelyEvaluations || now - ms >= kSurelyMs); }
// Under gMutex: released some seconds later, when the GPU is done with it.
void Later(IUnknown* resource) noexcept
{
    try { gLate.push_back({resource, NowMs(), gEvaluated}); }
    catch (...) {}   // kept for good rather than taken away too soon
}

// full.1: which memory stays on the card when there is too little of it. Windows keeps pictures that shaders write to for longer than others, but a heap
// does not say what will lie in it, and counts as one of the others. So the networks' pieces were the first to go, and Ray Reconstruction took 55 ms in
// place of 5 (The Witcher 3, 26 Dec 2026). `low`: those of a network that rests, which may go before anything else.
void Rank(ID3D12Device* device, ID3D12Pageable* const* pages, const uint64_t* bytes, UINT count, bool low) noexcept
{
    ComPtr<ID3D12Device1> ranks;
    std::array<D3D12_RESIDENCY_PRIORITY, kOwnSlots + kSharedSlots + kTiny> wanted{};
    if (!count || count > wanted.size() || Plain() || FAILED(device->QueryInterface(IID_PPV_ARGS(&ranks)))) return;
    // As Windows ranks such a picture by itself: the larger ones a little higher.
    for (UINT i = 0; i != count; ++i) wanted[i] = low ? D3D12_RESIDENCY_PRIORITY_MINIMUM
        : static_cast<D3D12_RESIDENCY_PRIORITY>(static_cast<UINT>(D3D12_RESIDENCY_PRIORITY_HIGH) + static_cast<UINT>((std::min<uint64_t>)(bytes[i] / (10 * kMegabyte), 0xFFFF)));
    ranks->SetResidencyPriority(count, pages, wanted.data());
}
// Under gMutex. A heap that has room for this and is not made for something much larger.
ID3D12Heap* Room(ComPtr<ID3D12Heap>& heap, ID3D12Device* device, const Place& place, uint64_t bytes, bool buffer) noexcept
{
    if (heap)
    {
        const uint64_t size = heap->GetDesc().SizeInBytes;
        if (size >= bytes && size <= bytes * 2 + kMegabyte) return heap.Get();
        heap.Reset();   // the pieces in it hold it
    }
    D3D12_HEAP_DESC desc{};
    desc.SizeInBytes = RoomOf(place, bytes, 0, 0);
    desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    desc.Flags = buffer ? D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    // It is ranked before it gets its memory. The other way round it began off the card, and the first seconds of a network took 220 ms a picture
    // (RrPicture with the memory full, 26 Dec 2026). Windows before 1903 does not know the flag.
    const D3D12_HEAP_FLAGS flags = desc.Flags;
    for (const bool later : {true, false})
    {
        if (later && Plain()) continue;
        desc.Flags = later ? flags | D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT : flags;
        if (FAILED(device->CreateHeap(&desc, IID_PPV_ARGS(&heap)))) { heap.Reset(); continue; }
        ID3D12Pageable* const page = heap.Get();
        Rank(device, &page, &desc.SizeInBytes, 1, false);
        if (!later || SUCCEEDED(device->MakeResident(1, &page))) return heap.Get();
        heap.Reset();
    }
    return nullptr;
}

// The piece in its place; null: it has none.
ID3D12Resource* Placed(size_t entry, bool creates, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state) noexcept
{
    std::lock_guard lock(gMutex);
    Network& network = gNetworks[entry - 1];
    if (!network.used || !network.device) return nullptr;
    const D3D12_RESOURCE_ALLOCATION_INFO info = network.device->GetResourceAllocationInfo(0, 1, &desc);
    if (info.SizeInBytes == UINT64_MAX) return nullptr;
    const bool buffer = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER, large = info.SizeInBytes >= kMegabyte;
    const Place place = network.order.Next({buffer, desc.Width, desc.Height, static_cast<uint32_t>(desc.Format), info.SizeInBytes});
    constexpr D3D12_RESOURCE_FLAGS kNot = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
        | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    const bool fits = !(desc.Flags & kNot) && info.Alignment <= D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    const bool tiny = !buffer && !large;
    if (tiny && (!creates || !fits || network.tinyCount == kTiny)) network.tinyLost = true;
    if ((place.kind == Place::Kind::eNone && (!tiny || network.tinyLost)) || !fits)
    {
        network.others += large;
        gOthers += large;
        return nullptr;
    }
    ComPtr<ID3D12Heap> alone;
    ComPtr<ID3D12Heap>& heap = tiny ? alone : network.heaps[place.kind == Place::Kind::eOwn ? place.slot : kOwnSlots + place.slot];
    ID3D12Heap* const room = Room(heap, network.device.Get(), place, info.SizeInBytes, buffer);
    ID3D12Resource* resource = nullptr;
    if (!room || FAILED(network.device->CreatePlacedResource(room, 0, &desc, state, nullptr, IID_PPV_ARGS(&resource))) || !resource)
    {
        network.tinyLost |= tiny;
        return nullptr;
    }
    constexpr BYTE one = 1;
    if (FAILED(resource->SetPrivateDataInterface(kHeap, room)) || FAILED(resource->SetPrivateData(kOurs, sizeof(one), &one)))
    {
        resource->Release();
        network.tinyLost |= tiny;
        return nullptr;
    }
    if (tiny) network.tiny[network.tinyCount++] = {room, desc};
    else if (place.kind == Place::Kind::eOwn)
    {
        network.pictures[place.slot] = {room, desc};
        if (place.slot >= kFirstSized) network.sinceSize = 0;
    }
    ++network.placed;
    ++gPlaced;
    return resource;
}

using AllocateFn = PFN_NVSDK_NGX_D3D12_ResourceAllocCallback;
using ReleaseFn = PFN_NVSDK_NGX_ResourceReleaseCallback;

void NVSDK_CONV Allocate(D3D12_RESOURCE_DESC* desc, int state, CD3DX12_HEAP_PROPERTIES* given, ID3D12Resource** out)
{
    gAsked.store(true, std::memory_order_release);
    if (!out) return;
    *out = nullptr;
    if (!desc || !given) return;
    const Call* const call = tCall;
    const auto* const properties = reinterpret_cast<const D3D12_HEAP_PROPERTIES*>(given);
    if (call && call->network && properties->Type == D3D12_HEAP_TYPE_DEFAULT)
        if ((*out = Placed(call->network, call->creates, *desc, static_cast<D3D12_RESOURCE_STATES>(state))) != nullptr) return;
    if (void* const before = call ? call->allocate : gBefore.load(std::memory_order_acquire))
    {
        reinterpret_cast<AllocateFn>(before)(desc, state, given, out);
        return;
    }
    // Nobody else has a say: as NVIDIA's runtime would do it, but known as ours, for its release.
    ComPtr<ID3D12Device> device;
    {
        std::lock_guard lock(gMutex);
        if (call && call->network) device = gNetworks[call->network - 1].device;
        else for (const Network& network : gNetworks) if (network.used) { device = network.device; break; }
    }
    if (!device || FAILED(device->CreateCommittedResource(properties, D3D12_HEAP_FLAG_NONE, desc, static_cast<D3D12_RESOURCE_STATES>(state), nullptr,
            IID_PPV_ARGS(out))) || !*out) return;
    constexpr BYTE one = 1;
    (*out)->SetPrivateData(kOurs, sizeof(one), &one);
}

bool IsOurs(IUnknown* resource) noexcept
{
    ComPtr<ID3D12Object> object;
    BYTE one = 0;
    UINT size = sizeof(one);
    return SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&object))) && SUCCEEDED(object->GetPrivateData(kOurs, &size, &one)) && one == 1;
}

void NVSDK_CONV Release(IUnknown* resource)
{
    if (!resource) return;
    const Call* const call = tCall;
    void* const before = call && call->release ? call->release : gBeforeRelease.load(std::memory_order_acquire);
    if (before && !IsOurs(resource)) { reinterpret_cast<ReleaseFn>(before)(resource); return; }
    // The GPU may still be at work with it.
    std::lock_guard lock(gMutex);
    Later(resource);
}

void* GetPointer(const NVSDK_NGX_Parameter* parameters, const char* name) noexcept
{
    void* value = nullptr;
    __try { if (NVSDK_NGX_FAILED(parameters->Get(name, &value))) value = nullptr; }
    __except (EXCEPTION_EXECUTE_HANDLER) { value = nullptr; }
    return value;
}
bool SetPointer(const NVSDK_NGX_Parameter* parameters, const char* name, void* value) noexcept
{
    __try { const_cast<NVSDK_NGX_Parameter*>(parameters)->Set(name, value); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The device of a command list; null: it is not one.
ID3D12Device* DeviceOf(ID3D12GraphicsCommandList* command) noexcept
{
    ID3D12Device* device = nullptr;
    __try { if (FAILED(command->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device)))) device = nullptr; }
    __except (EXCEPTION_EXECUTE_HANDLER) { device = nullptr; }
    return device;
}

// Under gMutex.
size_t Find(uintptr_t handle) noexcept
{
    for (size_t i = 0; handle && i != gNetworks.size(); ++i) if (gNetworks[i].used && gNetworks[i].handle == handle) return i + 1;
    return 0;
}
void Drop(size_t entry) noexcept
{
    gNetworks[entry - 1] = {};
    gUsed.fetch_sub(1, std::memory_order_acq_rel);
}
bool Whole(const Network& network) noexcept
{
    for (const Picture& picture : network.pictures) if (!picture.heap) return false;
    return network.used && network.handle && network.order.Known() && !network.tinyLost;
}
// The heaps of a network, for Windows.
struct Pages
{
    std::array<ComPtr<ID3D12Heap>, kOwnSlots + kSharedSlots + kTiny> held;
    std::array<ID3D12Pageable*, kOwnSlots + kSharedSlots + kTiny> pages{};
    std::array<uint64_t, kOwnSlots + kSharedSlots + kTiny> bytes{};
    UINT count = 0;
};
Pages PagesOf(const Network& network) noexcept
{
    Pages all;
    const auto add = [&](const ComPtr<ID3D12Heap>& heap)
    {
        if (!heap) return;
        all.held[all.count] = heap;
        all.bytes[all.count] = heap->GetDesc().SizeInBytes;
        all.pages[all.count++] = heap.Get();
    };
    for (const auto& heap : network.heaps) add(heap);
    for (const Picture& picture : network.tiny) add(picture.heap);
    return all;
}
// Under gMutex.
bool OpenResizer(ID3D12Device* device) noexcept
{
    if (gResizer.device.Get() == device && gResizer.heap) return true;
    if (gResizer.heap) Later(gResizer.heap.Detach());
    gResizer = {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) || !options.TypedUAVLoadAdditionalFormats) return false;
    Resizer made;
    made.device = device;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Resizer::kTables * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateRootSignature(0, kResize, sizeof(kResize), IID_PPV_ARGS(&made.root)))) return false;
    desc.pRootSignature = made.root.Get();
    desc.CS = {kResize, sizeof(kResize)};
    if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&made.plain)))) return false;
    desc.CS = {kResizeSigned, sizeof(kResizeSigned)};
    if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&made.isSigned)))
        || FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&made.heap)))) return false;
    made.step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    gResizer = std::move(made);
    return true;
}
void Turn(ID3D12GraphicsCommandList* command) noexcept
{
    D3D12_RESOURCE_BARRIER turns[2]{};
    turns[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    turns[1].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    command->ResourceBarrier(2, turns);
}
ComPtr<ID3D12Resource> SeenAs(ID3D12Device* device, const Picture& picture, D3D12_RESOURCE_STATES state) noexcept
{
    ComPtr<ID3D12Resource> seen;
    if (!picture.heap || FAILED(device->CreatePlacedResource(picture.heap.Get(), 0, &picture.desc, state, nullptr, IID_PPV_ARGS(&seen)))) return {};
    seen->SetPrivateDataInterface(kHeap, picture.heap.Get());
    return seen;
}
bool SameShape(const Picture& one, const Picture& other) noexcept
{ return one.desc.Width == other.desc.Width && one.desc.Height == other.desc.Height && one.desc.Format == other.desc.Format; }

// Blank pictures of any size, without memory: whatever is read from them is zero, and what is written goes nowhere.
struct Blanks
{
    ComPtr<ID3D12Device> device;
    uint32_t width = 0, height = 0, outputWidth = 0, outputHeight = 0;
    ComPtr<ID3D12Resource> color, depth, motion, output;
};
std::mutex gBlankMutex;
Blanks gBlanks;   // guarded by gBlankMutex
bool OpenBlanks(ID3D12Device* device, uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight) noexcept
{
    if (gBlanks.device.Get() == device && gBlanks.width >= width && gBlanks.height >= height && gBlanks.outputWidth == outputWidth
        && gBlanks.outputHeight == outputHeight) return true;
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) || options.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_2)
        return false;
    Blanks made;
    made.device = device;
    made.width = outputWidth;
    made.height = outputHeight;
    made.outputWidth = outputWidth;
    made.outputHeight = outputHeight;
    const auto make = [&](DXGI_FORMAT format, bool written, ComPtr<ID3D12Resource>& out)
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = outputWidth;
        desc.Height = outputHeight;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        desc.Flags = written ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        return SUCCEEDED(device->CreateReservedResource(&desc, written ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            nullptr, IID_PPV_ARGS(&out)));
    };
    if (width > outputWidth || height > outputHeight || !make(DXGI_FORMAT_R16G16B16A16_FLOAT, false, made.color) || !make(DXGI_FORMAT_R32_FLOAT, false, made.depth)
        || !make(DXGI_FORMAT_R16G16_FLOAT, false, made.motion) || !make(DXGI_FORMAT_R16G16B16A16_FLOAT, true, made.output)) return false;
    gBlanks = std::move(made);   // the caller waits for the GPU after each warm-up: nothing uses the ones before
    return true;
}
}

void SetLogCallback(LogCallback callback) noexcept { gLog.store(callback, std::memory_order_release); }

void Scope::Enter(const NVSDK_NGX_Parameter* parameters) noexcept
{
    static thread_local Call call;   // a Scope within another one is not entered
    allocate_ = GetPointer(parameters, NVSDK_NGX_Parameter_ResourceAllocCallback);
    release_ = GetPointer(parameters, NVSDK_NGX_Parameter_ResourceReleaseCallback);
    // Another thread's call with the same object: the ones that were there before.
    if (allocate_ == reinterpret_cast<void*>(&Allocate)) allocate_ = gBefore.load(std::memory_order_acquire);
    if (release_ == reinterpret_cast<void*>(&Release)) release_ = gBeforeRelease.load(std::memory_order_acquire);
    if (allocate_) gBefore.store(allocate_, std::memory_order_release);
    if (release_) gBeforeRelease.store(release_, std::memory_order_release);
    const bool set = SetPointer(parameters, NVSDK_NGX_Parameter_ResourceAllocCallback, reinterpret_cast<void*>(&Allocate))
        && SetPointer(parameters, NVSDK_NGX_Parameter_ResourceReleaseCallback, reinterpret_cast<void*>(&Release));
    parameters_ = parameters;
    if (!set) return;
    call = {network_, allocate_, release_, creates_};
    tCall = &call;
}

Scope::Scope(const NVSDK_NGX_Parameter* parameters, ID3D12GraphicsCommandList* command, bool rayReconstruction, uint32_t outputWidth) noexcept : creates_(true)
{
    if (!parameters || !command || !outputWidth || tCall) return;
    if (!gWanted.load(std::memory_order_acquire))
    {
        // Nothing of it is placed: all of it comes from whoever it would come from without the mod. But the mod is asked first, since NVIDIA's runtime
        // takes nobody else later on. Where nobody has a say it has none yet, and takes the mod then.
        if (rayReconstruction && GetPointer(parameters, NVSDK_NGX_Parameter_ResourceAllocCallback)) Enter(parameters);
        return;
    }
    ComPtr<ID3D12Device> device;
    device.Attach(DeviceOf(command));
    if (!device) return;
    {
        std::lock_guard lock(gMutex);
        for (size_t i = 0; i != gNetworks.size() && !network_; ++i)
        {
            if (gNetworks[i].used) continue;
            Network& network = gNetworks[i];
            network = {};
            network.used = true;
            network.order = Order(rayReconstruction, outputWidth);
            network.device = device;
            gUsed.fetch_add(1, std::memory_order_acq_rel);
            network_ = i + 1;
        }
    }
    if (network_) Enter(parameters);
}

Scope::Scope(const NVSDK_NGX_Parameter* parameters, uintptr_t network) noexcept
{
    if (!parameters || !network || tCall || !gUsed.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lock(gMutex);
        network_ = Find(network);
        if (!network_) return;
    }
    Enter(parameters);
}

Scope::~Scope()
{
    if (parameters_)
    {
        SetPointer(parameters_, NVSDK_NGX_Parameter_ResourceAllocCallback, allocate_);
        SetPointer(parameters_, NVSDK_NGX_Parameter_ResourceReleaseCallback, release_);
        tCall = nullptr;
    }
    if (!creates_ || !network_) return;
    std::lock_guard lock(gMutex);
    Network& network = gNetworks[network_ - 1];
    if (network.used && !network.handle) Drop(network_);   // it was not made
}

void Scope::Made(uintptr_t network) noexcept
{
    if (!creates_ || !network_ || !network) return;
    wchar_t text[240]{};
    bool refuses = false;
    {
        std::lock_guard lock(gMutex);
        // An address that NVIDIA gives out again: the one before is gone.
        if (const size_t before = Find(network)) Drop(before);
        Network& entry = gNetworks[network_ - 1];
        entry.handle = network;
        if (Whole(entry)) gRefuses.store(false, std::memory_order_release);
        else if (!gAsked.load(std::memory_order_acquire)) refuses = !gRefuses.exchange(true, std::memory_order_acq_rel);
        static uint32_t lines = 0;
        if (lines++ < 40)
            swprintf_s(text, L"DLSS memory: handle=%p has %u pieces in places of the mod's own, %u large ones are elsewhere%ls", reinterpret_cast<void*>(network),
                entry.placed, entry.others, Whole(entry) ? L", what it knows can go to another one" : L"; what it knows stays with it");
    }
    if (*text) Log(text);
    if (refuses) Log(L"DLSS memory: NVIDIA's runtime asks another program for its memory and not the mod: Ray Reconstruction starts over at each new size");
}

void Scope::Done(bool good) noexcept
{
    if (creates_ || !network_ || !good) return;
    std::lock_guard lock(gMutex);
    Network& network = gNetworks[network_ - 1];
    if (!network.used) return;
    ++network.evaluations;
    ++network.sinceSize;
    ++gEvaluated;
}

bool WarmUp(ID3D12GraphicsCommandList* command, EvaluateFn evaluate, uintptr_t network, NVSDK_NGX_Parameter* parameters, uint32_t width, uint32_t height,
    uint32_t outputWidth, uint32_t outputHeight, uint32_t n) noexcept
{
    if (!command || !evaluate || !parameters || !width || !height) return false;
    ComPtr<ID3D12Device> device;
    {
        std::lock_guard lock(gMutex);
        const size_t entry = Find(network);
        if (!entry || !Whole(gNetworks[entry - 1]) || gNetworks[entry - 1].low || gNetworks[entry - 1].away) return false;
        device = gNetworks[entry - 1].device;
        if (!OpenResizer(device.Get())) return false;   // here, not in the game's frame
    }
    std::lock_guard blank(gBlankMutex);
    if (!OpenBlanks(device.Get(), width, height, outputWidth, outputHeight)) return false;
    static float identity[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    struct Named { const char* name; ID3D12Resource* resource; };
    const Named pictures[]{{NVSDK_NGX_Parameter_Color, gBlanks.color.Get()}, {NVSDK_NGX_Parameter_Depth, gBlanks.depth.Get()}, {NVSDK_NGX_Parameter_MotionVectors, gBlanks.motion.Get()},
        {NVSDK_NGX_Parameter_Output, gBlanks.output.Get()}, {"DLSS.Input.DiffuseAlbedo", gBlanks.color.Get()}, {"DLSS.Input.SpecularAlbedo", gBlanks.color.Get()},
        {NVSDK_NGX_Parameter_GBuffer_Normals, gBlanks.color.Get()}, {NVSDK_NGX_Parameter_GBuffer_Roughness, gBlanks.depth.Get()}};
    for (const Named& each : pictures) parameters->Set(each.name, each.resource);
    parameters->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, width);
    parameters->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, height);
    parameters->Set(NVSDK_NGX_Parameter_Reset, n == 0 ? 1 : 0);
    for (const char* const name : {NVSDK_NGX_Parameter_MV_Scale_X, NVSDK_NGX_Parameter_MV_Scale_Y, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, NVSDK_NGX_Parameter_DLSS_Exposure_Scale})
        parameters->Set(name, 1.0f);
    for (const char* const name : {NVSDK_NGX_Parameter_Jitter_Offset_X, NVSDK_NGX_Parameter_Jitter_Offset_Y, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec}) parameters->Set(name, 0.0f);
    parameters->Set("WorldToViewMatrix", static_cast<void*>(identity));
    parameters->Set("ViewToClipMatrix", static_cast<void*>(identity));
    bool good = false;
    {
        Scope scope(parameters, network);
        good = !NVSDK_NGX_FAILED(evaluate(command, reinterpret_cast<const NVSDK_NGX_Handle*>(network), parameters, nullptr));
        scope.Done(good);
    }
    for (const Named& each : pictures) parameters->Set(each.name, static_cast<ID3D12Resource*>(nullptr));
    return good;
}

bool Known(uintptr_t network) noexcept
{
    std::lock_guard lock(gMutex);
    const size_t entry = Find(network);
    return entry && Whole(gNetworks[entry - 1]);
}

bool GotOthers(uintptr_t network) noexcept
{
    if (!HandsOver()) return false;
    std::lock_guard lock(gMutex);
    const size_t entry = Find(network);
    return entry && !Whole(gNetworks[entry - 1]) && gNetworks[entry - 1].order.Known();
}

void Want(bool on) noexcept { gWanted.store(on, std::memory_order_release); }
bool HandsOver() noexcept { return gWanted.load(std::memory_order_acquire) && !gRefuses.load(std::memory_order_acquire); }
void GiveUp() noexcept
{
    if (gWanted.load(std::memory_order_acquire) && !gRefuses.exchange(true, std::memory_order_acq_rel))
        Log(L"DLSS memory: not all pieces of the new network are known: Ray Reconstruction starts over at each new size, and none are kept for later");
}

namespace
{
// Under gMutex. Null: done; otherwise what is in the way, and nothing was recorded.
const wchar_t* Record(ID3D12GraphicsCommandList* command, uintptr_t from, uintptr_t to) noexcept
{
    if (!command || !from || !to || from == to) return L"no two of them";
    const size_t first = Find(from), second = Find(to);
    if (!first) return L"the one before is not known";
    if (!second) return L"the next one is not known";
    Network &one = gNetworks[first - 1], &other = gNetworks[second - 1];
    if (!Whole(one)) return L"not all pieces of the one before are known";
    if (!Whole(other)) return L"not all pieces of the next one are known";
    if (one.device != other.device) return L"another device";
    if (one.low || other.low || one.away || other.away) return L"the memory of one rests";
    if (!one.evaluations) return L"the one before was never evaluated";
    if (other.sinceSize < kWarmUps) return L"the next one is not warmed up";
    if (one.tinyCount != other.tinyCount) return L"not as many small pieces";
    if (!OpenResizer(one.device.Get())) return L"no shader";
    ID3D12Device* const device = one.device.Get();
    // What `one` wrote last has to be where `other` wrote last: that is what it reads next.
    const bool crossed = ((one.evaluations ^ other.evaluations) & 1u) != 0;
    struct Step { ComPtr<ID3D12Resource> source, target; bool sized = false, isSigned = false; UINT64 fromWidth = 0, toWidth = 0; UINT fromHeight = 0, toHeight = 0; };
    std::array<Step, kOwnSlots + kTiny> steps;
    size_t count = 0;
    const auto add = [&](const Picture& source, const Picture& target, bool mayResize)
    {
        const bool same = SameShape(source, target);
        if (!same && (!mayResize || source.desc.Format != target.desc.Format)) return false;
        Step& step = steps[count];
        step.source = SeenAs(device, source, same ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        step.target = SeenAs(device, target, same ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        step.sized = !same;
        step.isSigned = source.desc.Format == DXGI_FORMAT_R8G8B8A8_SNORM;
        step.fromWidth = source.desc.Width;
        step.fromHeight = source.desc.Height;
        step.toWidth = target.desc.Width;
        step.toHeight = target.desc.Height;
        ++count;
        return step.source && step.target;
    };
    bool good = true;
    for (size_t slot = 0; good && slot != kOwnSlots; ++slot) good = add(one.pictures[slot], other.pictures[slot < 2 && crossed ? 1 - slot : slot], slot >= kFirstSized);
    for (size_t i = 0; good && i != one.tinyCount; ++i) good = add(one.tiny[i], other.tiny[one.tinyCount == 2 && crossed ? 1 - i : i], false);
    if (!good) return L"their pieces do not match";
    Turn(command);
    bool begun = false;
    for (size_t i = 0; i != count; ++i)
    {
        Step& step = steps[i];
        if (!step.sized) command->CopyResource(step.target.Get(), step.source.Get());
        else
        {
            const UINT table = gResizer.next++ % Resizer::kTables;
            D3D12_CPU_DESCRIPTOR_HANDLE at = gResizer.heap->GetCPUDescriptorHandleForHeapStart();
            at.ptr += SIZE_T(gResizer.step) * table * 2;
            device->CreateUnorderedAccessView(step.source.Get(), nullptr, nullptr, at);
            at.ptr += gResizer.step;
            device->CreateUnorderedAccessView(step.target.Get(), nullptr, nullptr, at);
            if (!begun)
            {
                ID3D12DescriptorHeap* const heaps[]{gResizer.heap.Get()};
                command->SetDescriptorHeaps(1, heaps);
                command->SetComputeRootSignature(gResizer.root.Get());
                begun = true;
            }
            command->SetPipelineState(step.isSigned ? gResizer.isSigned.Get() : gResizer.plain.Get());
            const UINT sizes[4]{static_cast<UINT>(step.toWidth), step.toHeight, static_cast<UINT>(step.fromWidth), step.fromHeight};
            command->SetComputeRoot32BitConstants(0, 4, sizes, 0);
            D3D12_GPU_DESCRIPTOR_HANDLE start = gResizer.heap->GetGPUDescriptorHandleForHeapStart();
            start.ptr += UINT64(gResizer.step) * table * 2;
            command->SetComputeRootDescriptorTable(1, start);
            command->Dispatch((sizes[0] + 7) / 8, (sizes[1] + 7) / 8, 1);
        }
        Later(step.source.Detach());
        Later(step.target.Detach());
    }
    Turn(command);
    ++gHandOvers;
    return nullptr;
}
}

bool HandOver(ID3D12GraphicsCommandList* command, uintptr_t from, uintptr_t to) noexcept
{
    const wchar_t* why = nullptr;
    {
        std::lock_guard lock(gMutex);
        why = Record(command, from, to);
    }
    static std::atomic<uint32_t> lines{0};
    if (why && lines.fetch_add(1, std::memory_order_relaxed) < 40)
    {
        wchar_t text[200]{};
        swprintf_s(text, L"DLSS memory: handle=%p does not hand on to %p: %ls", reinterpret_cast<void*>(from), reinterpret_cast<void*>(to), why);
        Log(text);
    }
    return !why;
}

void Rests(uintptr_t network) noexcept
{
    std::lock_guard lock(gMutex);
    const size_t entry = Find(network);
    if (!entry) return;
    Network& one = gNetworks[entry - 1];
    if (one.restsMs) return;
    const uint64_t now = NowMs();
    one.restsMs = now ? now : 1;
    one.restsAt = gEvaluated;
}

bool Wake(uintptr_t network) noexcept
{
    {
        std::lock_guard lock(gMutex);
        const size_t entry = Find(network);
        if (!entry) return false;
        Network& one = gNetworks[entry - 1];
        one.restsMs = 0;
        if (!one.low && !one.away) return true;
    }
    std::lock_guard moving(gMoveMutex);
    Pages pages;
    ComPtr<ID3D12Device> device;
    bool gives = false;
    {
        std::lock_guard lock(gMutex);
        const size_t entry = Find(network);
        if (!entry) return false;
        Network& one = gNetworks[entry - 1];
        if (!one.low && !one.away) return true;
        pages = PagesOf(one);
        device = one.device;
        Rank(device.Get(), pages.pages.data(), pages.bytes.data(), pages.count, false);
        // Windows brings back what it took off the card when it gets to it. Given back and asked for again it does so now. The GPU has been done with it
        // since before it was low, and nothing uses it until this is over.
        gives = one.low && !one.away && HowToRest() == Rest::ePull;
        one.low = false;
        if (!gives && !one.away) return true;
        one.away = true;
    }
    // Not under the lock: Windows may have to make room first.
    if ((!gives || SUCCEEDED(device->Evict(pages.count, pages.pages.data()))) && FAILED(device->MakeResident(pages.count, pages.pages.data()))) return false;
    std::lock_guard lock(gMutex);
    const size_t entry = Find(network);
    if (!entry) return false;
    gNetworks[entry - 1].away = false;
    return true;
}

namespace
{
// Under gMutex.
bool MayLieDown(const Network& network) noexcept
{
    return network.used && network.restsMs && !network.low && !network.away && HowToRest() != Rest::eNot
        && Passed(network.restsMs, network.restsAt, NowMs(), kRestMs);
}
// The memory of a network that rests goes off the card before any other, and is put there now: when the next network needs the room it is there. The
// GPU can reach it all the same. Until orbitdlss.17 it was given back for as long as it rested (Rest::eEvict).
void LieDown(uintptr_t network) noexcept
{
    std::lock_guard moving(gMoveMutex);
    Pages pages;
    ComPtr<ID3D12Device> device;
    {
        std::lock_guard lock(gMutex);
        const size_t entry = Find(network);
        if (!entry || !MayLieDown(gNetworks[entry - 1])) return;
        Network& one = gNetworks[entry - 1];
        pages = PagesOf(one);
        if (!pages.count) return;   // its memory is another program's
        device = one.device;
        Rank(device.Get(), pages.pages.data(), pages.bytes.data(), pages.count, true);
        if (HowToRest() == Rest::eLow) { one.low = true; return; }
        one.away = true;
    }
    const bool given = SUCCEEDED(device->Evict(pages.count, pages.pages.data()));
    if (given && HowToRest() == Rest::eEvict) return;
    const bool there = !given || SUCCEEDED(device->MakeResident(pages.count, pages.pages.data()));
    std::lock_guard lock(gMutex);
    const size_t entry = Find(network);
    if (!entry || !there) return;   // Wake asks once more
    gNetworks[entry - 1].low = true;
    gNetworks[entry - 1].away = false;
}
}

bool Ready(uintptr_t network) noexcept
{
    if (!gUsed.load(std::memory_order_acquire)) return true;
    {
        std::lock_guard lock(gMutex);
        if (!Find(network)) return true;
    }
    return Wake(network);
}

void Released(uintptr_t network) noexcept
{
    if (!gUsed.load(std::memory_order_acquire)) return;
    std::lock_guard moving(gMoveMutex);
    std::lock_guard lock(gMutex);
    const size_t entry = Find(network);
    if (!entry) return;
    // NVIDIA's runtime can give its pieces to the next network, which would find no memory there.
    const Network& one = gNetworks[entry - 1];
    if (one.away)
        if (const Pages pages = PagesOf(one); pages.count) one.device->MakeResident(pages.count, pages.pages.data());
    Drop(entry);
}

void Collect(bool done) noexcept
{
    std::array<IUnknown*, 64> due{};
    size_t count = 0;
    do
    {
        for (size_t i = 0; i != count; ++i) due[i]->Release();
        count = 0;
        std::lock_guard lock(gMutex);
        const uint64_t now = NowMs();
        const auto end = std::remove_if(gLate.begin(), gLate.end(), [&](const Late& late)
        {
            if (count == due.size() || !(done || Passed(late.ms, late.at, now, kLateMs))) return false;
            due[count++] = late.resource;
            return true;
        });
        gLate.erase(end, gLate.end());
    } while (count == due.size());
    for (size_t i = 0; i != count; ++i) due[i]->Release();
    std::array<uintptr_t, std::tuple_size_v<decltype(gNetworks)>> tired{};
    size_t many = 0;
    {
        std::lock_guard lock(gMutex);
        for (const Network& network : gNetworks) if (MayLieDown(network)) tired[many++] = network.handle;
    }
    for (size_t i = 0; i != many; ++i) LieDown(tired[i]);
}

Snapshot Read() noexcept
{
    std::lock_guard lock(gMutex);
    Snapshot snapshot{};
    for (const Network& network : gNetworks)
    {
        snapshot.networks += network.used;
        if (!network.used || !(network.low || network.away)) continue;
        ++snapshot.resting;
        const Pages pages = PagesOf(network);
        for (UINT i = 0; i != pages.count; ++i) snapshot.restingBytes += pages.bytes[i];
    }
    snapshot.waiting = static_cast<uint32_t>(gLate.size());
    snapshot.handOvers = gHandOvers;
    snapshot.placed = gPlaced;
    snapshot.others = gOthers;
    return snapshot;
}

#if defined(MFG_DLSS_MEMORY_TESTING)
namespace testing
{
void SetClock(Clock clock) noexcept { gClock.store(clock, std::memory_order_release); }
void SetRest(Rest rest, bool plain) noexcept { gRest.store(rest, std::memory_order_release); gPlain.store(plain, std::memory_order_release); }
void Reset() noexcept
{
    std::vector<Late> late;
    {
        std::lock_guard lock(gMutex);
        late.swap(gLate);
        for (Network& network : gNetworks) network = {};
        gResizer = {};
        gUsed.store(0);
        gPlaced = gOthers = gEvaluated = 0;
        gHandOvers = 0;
    }
    for (const Late& each : late) each.resource->Release();
    {
        std::lock_guard lock(gBlankMutex);
        gBlanks = {};
    }
    gBefore.store(nullptr);
    gBeforeRelease.store(nullptr);
    gAsked.store(false);
    gRefuses.store(false);
    gWanted.store(true);
}
ID3D12Resource* See(uintptr_t network, size_t index, D3D12_RESOURCE_STATES state) noexcept
{
    std::lock_guard lock(gMutex);
    const size_t entry = Find(network);
    if (!entry || index >= kOwnSlots + kTiny) return nullptr;
    const Network& one = gNetworks[entry - 1];
    return SeenAs(one.device.Get(), index < kOwnSlots ? one.pictures[index] : one.tiny[index - kOwnSlots], state).Detach();
}
}
#endif
}
