// SceneFeed Step 0: the read-only D3D12 census (census_d3d12.h). Output format: CENSUS-FORMAT.md beside the Step 0 worktree.
//
// The hooks sit on the function bodies behind the runtime's tables, found from temporary objects when the device is created,
// so views and mappings made long before the first frame are seen. The device and Map hooks run all the time and only keep two
// lookup tables current. Every other hook is a load and an increment until a sample is armed.
//
// A game records the next frame while the last one is presenting, so recording starts one frame before the sampled frame and
// only lists submitted during that frame count:
//   AfterPresent(F)     the schedule picks a sample; lists Reset from here on are tracked
//   AfterPresent(F+1)   the window opens; ExecuteCommandLists from here on belongs to the sampled frame
//   BeforePresent(F+2)  the window closes and the frame is written
// The window opens after Present rather than before it because the menu records and submits between the two.
//
// Nothing here keeps a reference to a game object beyond a call. Resource pointers are identities, and the mapped CPU pointers
// are only read under structured exception handling.
#include "scene_feed/census_d3d12.h"
#include "scene_feed/census_common.h"
#include "scene_feed/census_policy.h"
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <MinHook.h>
#include <array>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <map>
#include <unordered_map>
#include <unordered_set>
#if !defined(MFG_SCENEFEED_TESTING)
#include "overlay_native.h"
#endif

namespace scene_feed::census12
{
namespace
{
using Microsoft::WRL::ComPtr;
using census::Append;
using census::Log;
using census::Seconds;
using census::Writer;
using census_policy::DumpKind;

constexpr UINT kWriteStates = UINT(D3D12_RESOURCE_STATE_RENDER_TARGET) | UINT(D3D12_RESOURCE_STATE_DEPTH_WRITE);
constexpr size_t kMaxReadback = 16;
constexpr UINT64 kMaxReadbackBytes = 512ull * 1024ull * 1024ull;
constexpr size_t kScanBytesPerBinding = 4096;
constexpr int64_t kScanBytesPerFrame = 8 * 1024 * 1024;
constexpr size_t kMatricesKeptWhileScanning = 4096;
constexpr size_t kMatricesPerList = 1024;
constexpr DWORD kFenceWaitMs = 1000;
constexpr size_t kViewShards = 16;
constexpr size_t kMaxViewsPerShard = 32768;
constexpr size_t kMaxMappedRanges = 131072;
constexpr size_t kMaxListStates = 8192;
constexpr uint32_t kMaxDescriptorsCopied = 65536;
constexpr uint32_t kCallFlush = 256;

struct Op { const char* kind = ""; uint32_t destination = 0, source = 0; };
struct ViewInfo { ID3D12Resource* resource = nullptr; DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; };   // identity only

struct Pass
{
    uint32_t rtv[8]{};                 // resource ids by slot, 0 = empty
    void* rtvResource[8]{};            // identity only, never dereferenced
    DXGI_FORMAT rtvFormat[8]{};
    uint32_t dsv = 0;
    void* dsvResource = nullptr;
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t draws = 0, dispatches = 0;
    uint64_t indices = 0;
    bool compute = false, fullscreen = true;
    std::vector<Op> ops;
};

struct Binding
{
    SIZE_T rtvHandle[8]{};
    SIZE_T dsvHandle = 0;
    ViewInfo rtv[8]{};
    ViewInfo dsv{};
};

struct TextureInfo { uint32_t width = 0, height = 0, format = 0, samples = 0, mips = 0, bind = 0, usage = 0; };
struct MatrixRecord { uint32_t buffer = 0, offset = 0; census_policy::MatrixClass kind{}; float values[16]{}; };
struct SkippedDump { uint32_t id = 0; const char* reason = ""; };

struct ReadbackSlot
{
    ComPtr<ID3D12Resource> buffer;
    UINT64 bytes = 0;
    bool inUse = false;        // named by a capture
    bool needsSignal = false;  // given up, but the GPU may still write it until a later Signal passes
    bool quarantined = false;  // submitted on a queue this file has no fence for: never reused
    uint64_t fence = 0;        // reusable once the capture fence reaches this
};

struct PendingCapture
{
    ReadbackSlot* slot = nullptr;
    void* resource = nullptr;      // identity only
    uint32_t id = 0;
    DumpKind kind{};
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    int32_t pass = -1;
    uint32_t width = 0, height = 0, rowPitch = 0;
    uint64_t bytes = 0;
};

struct Counters
{
    uint64_t barriers = 0, renderPasses = 0, enhancedBarriers = 0, indirect = 0, bundles = 0, unmappedRootCbvs = 0;
    void Add(const Counters& other) noexcept
    {
        barriers += other.barriers;
        renderPasses += other.renderPasses;
        enhancedBarriers += other.enhancedBarriers;
        indirect += other.indirect;
        bundles += other.bundles;
        unmappedRootCbvs += other.unmappedRootCbvs;
    }
};

// One per command list, reused for the list's whole life.
struct ListState
{
    SRWLOCK lock = SRWLOCK_INIT;
    std::atomic<bool> ours{false};    // on the observed device; set by each Reset while recording
    bool open = false, closed = false;
    uint64_t epoch = 0;               // the sample run its Reset happened in
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Binding bound{};
    bool bindingCurrent = false;      // the newest pass was made from `bound`
    bool predicated = false;
    D3D12_GPU_VIRTUAL_ADDRESS lastRootCbv = 0;
    Counters counts;
    std::vector<Pass> passes;
    std::vector<MatrixRecord> matrices;
    std::vector<PendingCapture> captures;
    std::vector<SkippedDump> skips;
    std::vector<void*> capturedHere;  // candidates this list has already dealt with
    std::vector<void*> unreliable;    // candidates this list must not capture
};

// What the lists submitted during the window have added up to.
struct FrameLog
{
    std::vector<Pass> passes;
    std::vector<PendingCapture> captures;
    std::vector<SkippedDump> skips;
    std::vector<MatrixRecord> matrices;
    std::unordered_set<uint64_t> matrixKeys;
    std::unordered_set<void*> captured;     // the frame's first capture of a resource is the one kept
    Counters counts;
    uint32_t lists = 0, discardedLists = 0, partialLists = 0;
};

struct OwnObjects
{
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    uint64_t fenceValue = 0;
    uint64_t listBusyUntil = 0;  // the fence value that covers the list's last submission
};

struct ViewShard
{
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<SIZE_T, ViewInfo> views;
};

struct MappedRange { uint64_t end = 0; uint8_t* data = nullptr; ID3D12Resource* resource = nullptr; };

// Everything that allocates, created only once the census is on and never destroyed, so nothing is released from a static
// destructor while the process tears down.
struct Core
{
    std::array<ViewShard, kViewShards> views;
    SRWLOCK mapsLock = SRWLOCK_INIT;
    std::map<uint64_t, MappedRange> maps;     // by GPU address

    SRWLOCK listsLock = SRWLOCK_INIT;
    std::unordered_map<void*, std::unique_ptr<ListState>> lists;

    std::vector<void*> hooks;                 // the hooked function bodies, under gAttachMutex

    // Guards everything below it. Taken after a ListState's lock, never before.
    std::mutex mutex;
    std::unordered_map<void*, uint32_t> resourceIds;
    std::unordered_map<uint32_t, TextureInfo> textures;
    std::unordered_set<void*> refreshed;
    std::unordered_set<uint32_t> backBufferIds;
    FrameLog frame;
    uint32_t discardedBeforeWindow = 0;
    std::vector<std::unique_ptr<ReadbackSlot>> readback;
    std::vector<std::unique_ptr<ReadbackSlot>> parkedReadback;   // deliberately never released
    std::vector<OwnObjects> parkedOwn;
    ID3D12Fence* captureFence = nullptr;
    uint32_t mainDepthId = 0, mainDepthDraws = 0;
    std::array<uint32_t, census_policy::kMaxVelocityCandidates> velocityIds{};

    // Only the presenting thread, and Attach and Detach.
    OwnObjects own;
};

class SrwExclusive
{
public:
    explicit SrwExclusive(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~SrwExclusive() { ReleaseSRWLockExclusive(&lock_); }
    SrwExclusive(const SrwExclusive&) = delete;
    SrwExclusive& operator=(const SrwExclusive&) = delete;
private:
    SRWLOCK& lock_;
};

class SrwShared
{
public:
    explicit SrwShared(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockShared(&lock_); }
    ~SrwShared() { ReleaseSRWLockShared(&lock_); }
    SrwShared(const SrwShared&) = delete;
    SrwShared& operator=(const SrwShared&) = delete;
private:
    SRWLOCK& lock_;
};

// ---- shared with the game's rendering threads ----
std::atomic<bool> gRecording{false};       // lists Reset now are tracked
std::atomic<bool> gWindow{false};          // submissions now belong to the sampled frame
std::atomic<bool> gCaptureArmed{false};    // this run is a burst: candidates are copied
std::atomic<int32_t> gOutstanding{0};      // captures a list still holds; Reset and submit keep being watched for them
std::atomic<uint64_t> gEpoch{0};
std::atomic<uint64_t> gCalls{0};
std::atomic<int64_t> gScanBudget{0};
std::atomic<IDXGISwapChain*> gChain{nullptr};
std::atomic<ID3D12Device*> gDevice{nullptr};
std::atomic<ID3D12CommandQueue*> gQueue{nullptr};
std::atomic<UINT> gRtvIncrement{0}, gDsvIncrement{0};
thread_local int tInside = 0;
thread_local uint32_t tCalls = 0;

// Set once before any hook can run, and the same pointer after that.
Core* gCore = nullptr;

// Identity only. Changed only while nothing is being recorded, so a capture never sees a half-updated candidate set.
std::atomic<void*> gMainDepth{nullptr};
std::atomic<uint32_t> gMainDepthFormat{0};
std::array<std::atomic<void*>, census_policy::kMaxVelocityCandidates> gVelocity{};
std::array<std::atomic<uint32_t>, census_policy::kMaxVelocityCandidates> gVelocityFormat{};

// ---- only the presenting thread, or under gAttachMutex ----
enum class Phase { eIdle, eLeadIn, eWindow };
std::mutex gAttachMutex;
Writer* gWriter = nullptr;
bool gHooksInstalled = false, gRefused = false, gProofLogged = false;
census_policy::Schedule gSchedule;
Phase gPhase = Phase::eIdle;
bool gRunBurst = false;
uint32_t gRunFramesLeft = 0;
uint64_t gFrame = 0, gNextTimeline = 0;
uint32_t gTimelines = 0, gBursts = 0, gBurstNumber = 0, gBurstIndex = 0;
double gAttachTime = 0.0, gNextBurst = 0.0, gStatsTime = 0.0, gFastPathNs = 0.0;
uint64_t gStatsFrame = 0, gStatsCalls = 0;
uint64_t gSampledFrames = 0, gDiscardedLists = 0, gPartialLists = 0, gFenceTimeouts = 0;
Counters gTotals;

#if defined(MFG_SCENEFEED_TESTING)
testing::Options gForcedOptions;
#endif

struct InsideScope
{
    InsideScope() noexcept { ++tInside; }
    ~InsideScope() { --tInside; }
    InsideScope(const InsideScope&) = delete;
    InsideScope& operator=(const InsideScope&) = delete;
};

// Per thread, because recording threads hammering one shared counter would cost more than the rest of the fast path.
inline void CountCall() noexcept
{
    if (++tCalls == kCallFlush)
    {
        tCalls = 0;
        gCalls.fetch_add(kCallFlush, std::memory_order_relaxed);
    }
}

inline bool Active() noexcept
{
    CountCall();
    return gRecording.load(std::memory_order_acquire) && tInside == 0;
}

// Reset and submit also matter while a list still holds a capture from a run that has ended.
inline bool Tracking() noexcept
{
    CountCall();
    return (gRecording.load(std::memory_order_acquire) || gOutstanding.load(std::memory_order_acquire) != 0) && tInside == 0;
}

// ---- the always-on tables ----
size_t ShardOf(SIZE_T handle) noexcept { return size_t((handle >> 5) ^ (handle >> 9)) & (kViewShards - 1); }

void NoteView(SIZE_T handle, const ViewInfo& view) noexcept
try
{
    if (!handle) return;
    ViewShard& shard = gCore->views[ShardOf(handle)];
    SrwExclusive guard(shard.lock);
    if (!view.resource) { shard.views.erase(handle); return; }
    if (shard.views.size() >= kMaxViewsPerShard && !shard.views.count(handle)) return;
    shard.views[handle] = view;
}
catch (...) {}

bool LookupView(SIZE_T handle, ViewInfo& view) noexcept
try
{
    if (!handle) return false;
    ViewShard& shard = gCore->views[ShardOf(handle)];
    SrwShared guard(shard.lock);
    const auto found = shard.views.find(handle);
    if (found == shard.views.end()) return false;
    view = found->second;
    return true;
}
catch (...) { return false; }

template<class Desc>
void OnViewCreated(ID3D12Resource* resource, const Desc* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
try
{
    CountCall();
    ViewInfo view{};
    view.resource = resource;
    view.format = desc ? desc->Format : DXGI_FORMAT_UNKNOWN;
    if (resource && view.format == DXGI_FORMAT_UNKNOWN) view.format = resource->GetDesc().Format;
    NoteView(handle.ptr, view);
}
catch (...) {}

void CopyOneView(SIZE_T destination, SIZE_T source) noexcept
{
    ViewInfo view{};
    LookupView(source, view);
    NoteView(destination, view);   // an unknown source makes the destination unknown too
}

UINT IncrementOf(D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    return type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? gRtvIncrement.load(std::memory_order_relaxed) : gDsvIncrement.load(std::memory_order_relaxed);
}

void OnCopyDescriptors(UINT destinationRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* destinationStarts, const UINT* destinationSizes,
    UINT sourceRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts, const UINT* sourceSizes, UINT increment) noexcept
{
    if (!destinationStarts || !sourceStarts || !increment) return;
    UINT destination = 0, source = 0, destinationOffset = 0, sourceOffset = 0;
    for (uint32_t step = 0; step < kMaxDescriptorsCopied && destination < destinationRanges && source < sourceRanges; ++step)
    {
        const UINT destinationSize = destinationSizes ? destinationSizes[destination] : 1;
        const UINT sourceSize = sourceSizes ? sourceSizes[source] : 1;
        if (destinationOffset >= destinationSize) { ++destination; destinationOffset = 0; continue; }
        if (sourceOffset >= sourceSize) { ++source; sourceOffset = 0; continue; }
        CopyOneView(destinationStarts[destination].ptr + SIZE_T(destinationOffset) * increment, sourceStarts[source].ptr + SIZE_T(sourceOffset) * increment);
        ++destinationOffset;
        ++sourceOffset;
    }
}

void NoteMap(ID3D12Resource* resource, void* data) noexcept
try
{
    const D3D12_GPU_VIRTUAL_ADDRESS start = resource->GetGPUVirtualAddress();
    if (!start) return;   // a texture has none
    Core& core = *gCore;
    {
        // Most Maps are the same buffer again.
        SrwShared guard(core.mapsLock);
        const auto found = core.maps.find(start);
        if (found != core.maps.end() && found->second.data == data && found->second.resource == resource) return;
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !desc.Width) return;
    const uint64_t end = start + desc.Width;
    SrwExclusive guard(core.mapsLock);
    // Whatever else covered this range has gone: live buffers don't overlap.
    auto next = core.maps.lower_bound(start);
    if (next != core.maps.begin())
    {
        const auto previous = std::prev(next);
        if (previous->second.end > start) core.maps.erase(previous);
    }
    while (next != core.maps.end() && next->first < end) next = core.maps.erase(next);
    if (core.maps.size() >= kMaxMappedRanges) return;
    core.maps[start] = MappedRange{end, static_cast<uint8_t*>(data), resource};
}
catch (...) {}

bool ResolveAddress(uint64_t address, const uint8_t*& data, size_t& bytes, uint64_t& base, ID3D12Resource*& owner) noexcept
try
{
    Core& core = *gCore;
    SrwShared guard(core.mapsLock);
    auto found = core.maps.upper_bound(address);
    if (found == core.maps.begin()) return false;
    --found;
    if (address >= found->second.end) return false;
    base = found->first;
    owner = found->second.resource;
    data = found->second.data + (address - found->first);
    bytes = size_t(found->second.end - address);
    return true;
}
catch (...) { return false; }

// ---- per-list state ----
ListState* StateOf(const void* list) noexcept
try
{
    Core& core = *gCore;
    SrwShared guard(core.listsLock);
    const auto found = core.lists.find(const_cast<void*>(list));
    if (found == core.lists.end()) return nullptr;
    return found->second->ours.load(std::memory_order_relaxed) ? found->second.get() : nullptr;
}
catch (...) { return nullptr; }

ListState* EnsureState(ID3D12GraphicsCommandList* list)
{
    Core& core = *gCore;
    void* const key = list;
    {
        SrwShared guard(core.listsLock);
        const auto found = core.lists.find(key);
        if (found != core.lists.end()) return found->second.get();
    }
    auto fresh = std::make_unique<ListState>();
    SrwExclusive guard(core.listsLock);
    if (core.lists.size() >= kMaxListStates && !core.lists.count(key)) return nullptr;
    return core.lists.try_emplace(key, std::move(fresh)).first->second.get();
}

// Under the core mutex.
uint32_t ResourceIdLocked(void* resource)
{
    Core& core = *gCore;
    return core.resourceIds.try_emplace(resource, uint32_t(core.resourceIds.size() + 1)).first->second;
}

// Separate because a resource pointer from a stale table entry could in principle be gone: structured exception handling
// can't share a function with objects that need unwinding.
bool SafeDescribe(ID3D12Resource* resource, D3D12_RESOURCE_DESC& desc, D3D12_HEAP_PROPERTIES* heap) noexcept
{
    __try
    {
        desc = resource->GetDesc();
        if (heap && FAILED(resource->GetHeapProperties(heap, nullptr))) heap->Type = D3D12_HEAP_TYPE(0);   // a reserved resource has none
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

uint32_t IdOf(ID3D12Resource* resource)
{
    if (!resource) return 0;
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    const uint32_t id = ResourceIdLocked(resource);
    if (core.refreshed.insert(resource).second)
    {
        D3D12_RESOURCE_DESC desc{};
        D3D12_HEAP_PROPERTIES heap{};
        if (SafeDescribe(resource, desc, &heap) && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
            core.textures[id] = TextureInfo{uint32_t(desc.Width), desc.Height, uint32_t(desc.Format), desc.SampleDesc.Count, desc.MipLevels,
                uint32_t(desc.Flags), uint32_t(heap.Type)};
    }
    return id;
}

bool CandidateOf(const void* resource, DumpKind& kind, DXGI_FORMAT& viewFormat) noexcept
{
    if (!resource) return false;
    if (resource == gMainDepth.load(std::memory_order_relaxed))
    {
        kind = DumpKind::eDepth;
        viewFormat = DXGI_FORMAT(gMainDepthFormat.load(std::memory_order_relaxed));
        return true;
    }
    for (size_t index = 0; index < gVelocity.size(); ++index)
        if (resource == gVelocity[index].load(std::memory_order_relaxed))
        {
            kind = DumpKind::eRg;
            viewFormat = DXGI_FORMAT(gVelocityFormat[index].load(std::memory_order_relaxed));
            return true;
        }
    return false;
}

// Under the core mutex. The GPU may still be copying into the slot, or may yet (the list could be submitted again).
void RetireLocked(const PendingCapture& capture) noexcept
{
    capture.slot->inUse = false;
    capture.slot->needsSignal = true;
    gOutstanding.fetch_sub(1, std::memory_order_acq_rel);
}

// With the list's lock held.
void RetireCaptures(ListState& state)
{
    if (state.captures.empty()) return;
    std::lock_guard lock(gCore->mutex);
    for (const PendingCapture& capture : state.captures) RetireLocked(capture);
    state.captures.clear();
}

ReadbackSlot* AcquireReadback(UINT64 bytes)
{
    if (bytes > kMaxReadbackBytes) return nullptr;
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    ID3D12Device* const device = gDevice.load(std::memory_order_acquire);
    if (!device) return nullptr;
    const uint64_t completed = core.captureFence ? core.captureFence->GetCompletedValue() : 0;
    ReadbackSlot* best = nullptr;
    for (const auto& slot : core.readback)
        if (!slot->inUse && !slot->needsSignal && !slot->quarantined && slot->fence <= completed && slot->bytes >= bytes
            && (!best || slot->bytes < best->bytes))
            best = slot.get();
    if (!best)
    {
        if (core.readback.size() >= kMaxReadback) return nullptr;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> buffer;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer))))
            return nullptr;
        auto fresh = std::make_unique<ReadbackSlot>();
        fresh->buffer = std::move(buffer);
        fresh->bytes = bytes;
        best = fresh.get();
        core.readback.push_back(std::move(fresh));
    }
    best->inUse = true;
    gOutstanding.fetch_add(1, std::memory_order_acq_rel);
    return best;
}

// The object beneath any ReShade or Streamline wrapper, which is what the detours see. In a test build, the object itself.
template<class T> bool Native(IUnknown* input, ComPtr<T>& output) noexcept
{
    output.Reset();
#if !defined(MFG_SCENEFEED_TESTING)
    if (single_overlay::native::Unwrap(input, output) && output) return true;
    output.Reset();
#endif
    return input && SUCCEEDED(input->QueryInterface(IID_PPV_ARGS(&output))) && output;
}

// Whatever the runtime names the depth plane of a D24 format, its texels are 24-bit depth in the low bytes of 32 bits.
DXGI_FORMAT PlaneFormat(DXGI_FORMAT resource, DXGI_FORMAT footprint) noexcept
{
    switch (resource)
    {
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    default:
        return footprint;
    }
}

// The footprint's format when the policy can read it for this kind (depth plane 0 has its own). Otherwise a typeless colour
// target's view says what its bytes are, when the layout matches.
DXGI_FORMAT ReadFormat(DumpKind kind, DXGI_FORMAT footprint, DXGI_FORMAT view) noexcept
{
    const uint32_t texelBytes = census_policy::TexelBytes(footprint);
    if (texelBytes && census_policy::SupportsKind(kind, footprint)) return footprint;
    if (texelBytes && view != DXGI_FORMAT_UNKNOWN && census_policy::TexelBytes(view) == texelBytes && census_policy::SupportsKind(kind, view)) return view;
    return DXGI_FORMAT_UNKNOWN;
}

void MarkUnreliable(ListState& state, ID3D12Resource* resource, const char* reason)
{
    if (std::find(state.unreliable.begin(), state.unreliable.end(), resource) != state.unreliable.end()) return;
    state.unreliable.push_back(resource);
    state.skips.push_back(SkippedDump{IdOf(resource), reason});
}

// Right after the game's own barrier, on the game's list: from the state the game just put it in, to copy source, copy
// subresource 0 into a readback buffer, and back. Only barriers and a copy.
void CaptureOnList(ID3D12GraphicsCommandList* list, ListState& state, ID3D12Resource* resource, D3D12_RESOURCE_STATES after, DumpKind kind, DXGI_FORMAT view)
{
    if (std::find(state.capturedHere.begin(), state.capturedHere.end(), resource) != state.capturedHere.end()) return;
    state.capturedHere.push_back(resource);
    if (std::find(state.unreliable.begin(), state.unreliable.end(), resource) != state.unreliable.end()) return;
    const uint32_t id = IdOf(resource);
    if (state.predicated) { state.skips.push_back(SkippedDump{id, "predicated"}); return; }
    D3D12_RESOURCE_DESC desc{};
    if (!SafeDescribe(resource, desc, nullptr) || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
    if (desc.SampleDesc.Count > 1) { state.skips.push_back(SkippedDump{id, "msaa"}); return; }
    ID3D12Device* const device = gDevice.load(std::memory_order_acquire);
    if (!device) return;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 total = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &total);
    const DXGI_FORMAT format = ReadFormat(kind, PlaneFormat(desc.Format, layout.Footprint.Format), view);
    if (format == DXGI_FORMAT_UNKNOWN || !total || total == UINT64_MAX
        || uint64_t(layout.Footprint.RowPitch) < uint64_t(layout.Footprint.Width) * census_policy::TexelBytes(format))
    {
        state.skips.push_back(SkippedDump{id, "format"});
        return;
    }
    ReadbackSlot* const slot = AcquireReadback(total);
    if (!slot) { state.skips.push_back(SkippedDump{id, "capacity"}); return; }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = 0;
    barrier.Transition.StateBefore = after;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    // A read state that already includes copy source (GENERIC_READ, say) needs no transition.
    const bool transition = (UINT(after) & UINT(D3D12_RESOURCE_STATE_COPY_SOURCE)) == 0;
    if (transition) list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = slot->buffer.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = layout;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = resource;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    if (transition)
    {
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter = after;
        list->ResourceBarrier(1, &barrier);
    }

    PendingCapture capture{};
    capture.slot = slot;
    capture.resource = resource;
    capture.id = id;
    capture.kind = kind;
    capture.format = format;
    capture.pass = int32_t(state.passes.size()) - 1;
    capture.width = layout.Footprint.Width;
    capture.height = layout.Footprint.Height;
    capture.rowPitch = layout.Footprint.RowPitch;
    capture.bytes = total;
    state.captures.push_back(capture);
}

void OnBarriers(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state || !barriers) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (!state->open) return;
    state->counts.barriers += count;
    if (!gCaptureArmed.load(std::memory_order_acquire) || state->type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    for (UINT index = 0; index < count; ++index)
    {
        const D3D12_RESOURCE_BARRIER& barrier = barriers[index];
        if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || (barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) continue;
        const D3D12_RESOURCE_TRANSITION_BARRIER& transition = barrier.Transition;
        if (!(UINT(transition.StateBefore) & kWriteStates) || (UINT(transition.StateAfter) & kWriteStates)) continue;
        if (transition.Subresource != 0 && transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) continue;
        DumpKind kind{};
        DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;
        if (!CandidateOf(transition.pResource, kind, view)) continue;
        // A later barrier in the same call moves it on, so this entry's state isn't the one left behind.
        bool superseded = false;
        for (UINT later = index + 1; later < count && !superseded; ++later)
            superseded = barriers[later].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && barriers[later].Transition.pResource == transition.pResource;
        if (superseded) continue;
        CaptureOnList(list, *state, transition.pResource, transition.StateAfter, kind, view);
    }
}
catch (...) {}

void OnRenderPassBegin(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* targets,
    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (!state->open) return;
    ++state->counts.renderPasses;
    Binding next{};
    const UINT limit = targets ? std::min<UINT>(count, 8) : 0;
    const bool armed = gCaptureArmed.load(std::memory_order_acquire);
    // A target that ends in anything but preserve (or no access) has undefined contents afterwards.
    const auto keeps = [](D3D12_RENDER_PASS_ENDING_ACCESS_TYPE type) noexcept {
        return type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE || type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
    };
    const auto judge = [&](const ViewInfo& view, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE ending) {
        DumpKind kind{};
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        if (armed && !keeps(ending) && CandidateOf(view.resource, kind, format)) MarkUnreliable(*state, view.resource, "render_pass");
    };
    for (UINT slot = 0; slot < limit; ++slot)
    {
        next.rtvHandle[slot] = targets[slot].cpuDescriptor.ptr;
        LookupView(next.rtvHandle[slot], next.rtv[slot]);
        judge(next.rtv[slot], targets[slot].EndingAccess.Type);
    }
    if (depth)
    {
        next.dsvHandle = depth->cpuDescriptor.ptr;
        LookupView(next.dsvHandle, next.dsv);
        judge(next.dsv, depth->DepthEndingAccess.Type);
    }
    state->bound = next;
    state->bindingCurrent = false;
}
catch (...) {}

void OnRenderPassEnd(ID3D12GraphicsCommandList* list) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (!state->open) return;
    state->bound = Binding{};
    state->bindingCurrent = false;
}
catch (...) {}

// Enhanced barriers leave no legacy state to base a capture on. They are counted, and a candidate they touch isn't captured.
void OnEnhancedBarrier(ID3D12GraphicsCommandList* list, UINT32 groups, const D3D12_BARRIER_GROUP* barriers) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state || !barriers) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (!state->open) return;
    const bool armed = gCaptureArmed.load(std::memory_order_acquire);
    for (UINT32 group = 0; group < groups; ++group)
    {
        state->counts.enhancedBarriers += barriers[group].NumBarriers;
        if (!armed || barriers[group].Type != D3D12_BARRIER_TYPE_TEXTURE || !barriers[group].pTextureBarriers) continue;
        for (UINT32 index = 0; index < barriers[group].NumBarriers; ++index)
        {
            ID3D12Resource* const resource = barriers[group].pTextureBarriers[index].pResource;
            DumpKind kind{};
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            if (CandidateOf(resource, kind, format)) MarkUnreliable(*state, resource, "enhanced_barrier");
        }
    }
}
catch (...) {}

void OnReset(ID3D12GraphicsCommandList* list) noexcept
try
{
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    const bool armed = gRecording.load(std::memory_order_acquire);
    ListState* const state = armed ? EnsureState(list) : StateOf(list);
    if (!state) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    RetireCaptures(*state);    // never submitted, or submitted and finished with
    state->passes.clear();
    state->matrices.clear();
    state->skips.clear();
    state->capturedHere.clear();
    state->unreliable.clear();
    state->counts = Counters{};
    state->bound = Binding{};
    state->bindingCurrent = false;
    state->predicated = false;
    state->lastRootCbv = 0;
    state->closed = false;
    state->open = armed;
    state->type = type;
    state->epoch = gEpoch.load(std::memory_order_acquire);
    if (armed)
    {
        ComPtr<ID3D12Device> device;
        state->ours.store(SUCCEEDED(list->GetDevice(IID_PPV_ARGS(&device))) && device.Get() == gDevice.load(std::memory_order_acquire), std::memory_order_relaxed);
    }
}
catch (...) {}

void OnClose(ID3D12GraphicsCommandList* list) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state) return;
    SrwExclusive guard(state->lock);
    if (state->open)
    {
        state->open = false;
        state->closed = true;
    }
}
catch (...) {}

void OnBind(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles, BOOL singleRange,
    const D3D12_CPU_DESCRIPTOR_HANDLE* depth) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (!state->open) return;
    Binding next{};
    const UINT limit = handles ? std::min<UINT>(count, 8) : 0;
    const SIZE_T increment = gRtvIncrement.load(std::memory_order_relaxed);
    for (UINT slot = 0; slot < limit; ++slot)
    {
        next.rtvHandle[slot] = singleRange ? handles[0].ptr + SIZE_T(slot) * increment : handles[slot].ptr;
        LookupView(next.rtvHandle[slot], next.rtv[slot]);
    }
    if (depth)
    {
        next.dsvHandle = depth->ptr;
        LookupView(next.dsvHandle, next.dsv);
    }
    if (!std::memcmp(next.rtvHandle, state->bound.rtvHandle, sizeof(next.rtvHandle)) && next.dsvHandle == state->bound.dsvHandle) return;
    state->bound = next;
    state->bindingCurrent = false;
}
catch (...) {}

Pass& NewPass(ListState& state)
{
    state.passes.emplace_back();
    state.bindingCurrent = false;
    return state.passes.back();
}

void FillBinding(Pass& pass, const Binding& bound)
{
    for (int slot = 0; slot < 8; ++slot)
    {
        if (!bound.rtv[slot].resource) continue;
        pass.rtv[slot] = IdOf(bound.rtv[slot].resource);
        pass.rtvResource[slot] = bound.rtv[slot].resource;
        pass.rtvFormat[slot] = bound.rtv[slot].format;
    }
    if (bound.dsv.resource)
    {
        pass.dsv = IdOf(bound.dsv.resource);
        pass.dsvResource = bound.dsv.resource;
        pass.dsvFormat = bound.dsv.format;
    }
}

enum class Work { eDraw, eDispatch, eIndirect, eBundle };

void OnWork(ID3D12GraphicsCommandList* list, Work work, UINT count, UINT instances, UINT calls) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (!state->open) return;
    bool compute = work == Work::eDispatch;
    if (work == Work::eIndirect)
    {
        // Whether it draws or dispatches is in its command signature, which isn't tracked: a bound target is the best evidence.
        ++state->counts.indirect;
        bool targets = state->bound.dsvHandle != 0;
        for (const SIZE_T handle : state->bound.rtvHandle) targets = targets || handle != 0;
        compute = !targets;
    }
    else if (work == Work::eBundle) ++state->counts.bundles;

    Pass* pass = state->passes.empty() ? nullptr : &state->passes.back();
    if (compute)
    {
        if (!pass || !pass->compute)
        {
            pass = &NewPass(*state);
            pass->compute = true;
            pass->fullscreen = false;
        }
        pass->dispatches += calls;
        return;
    }
    if (!pass || pass->compute || !state->bindingCurrent)
    {
        pass = &NewPass(*state);
        FillBinding(*pass, state->bound);
        state->bindingCurrent = true;
    }
    pass->draws += calls;
    pass->indices += uint64_t(count) * instances;
    if (work != Work::eDraw || !census_policy::FullscreenDraw(count, instances)) pass->fullscreen = false;
}
catch (...) {}

void OnOp(ID3D12GraphicsCommandList* list, const char* kind, ID3D12Resource* destination, ID3D12Resource* source) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (!state->open) return;
    if (state->passes.empty()) NewPass(*state);
    state->passes.back().ops.push_back(Op{kind, IdOf(destination), IdOf(source)});
}
catch (...) {}

void OnClear(ID3D12GraphicsCommandList* list, const char* kind, D3D12_CPU_DESCRIPTOR_HANDLE handle) noexcept
{
    ViewInfo view{};
    if (LookupView(handle.ptr, view)) OnOp(list, kind, view.resource, nullptr);
}

void OnPredication(ID3D12GraphicsCommandList* list, bool predicated) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state) return;
    SrwExclusive guard(state->lock);
    state->predicated = predicated;
}
catch (...) {}

struct MatrixHit { uint32_t offset; census_policy::MatrixClass kind; float values[16]; };

// Separate because a mapped pointer can be write-combined or, in principle, gone: structured exception handling can't share a
// function with objects that need unwinding.
size_t ScanMatrices(const uint8_t* data, size_t bytes, MatrixHit* hits, size_t capacity) noexcept
{
    size_t count = 0;
    __try
    {
        for (size_t offset = 0; offset + 64 <= bytes && count < capacity; offset += 16)
        {
            float values[16];
            std::memcpy(values, data + offset, sizeof(values));
            const auto kind = census_policy::ClassifyMatrix(values);
            if (kind == census_policy::MatrixClass::eNone) continue;
            hits[count].offset = uint32_t(offset);
            hits[count].kind = kind;
            std::memcpy(hits[count].values, values, sizeof(values));
            ++count;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return count;
}

void OnRootCbv(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS address) noexcept
try
{
    ListState* const state = StateOf(list);
    if (!state || !address) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (!state->open || address == state->lastRootCbv || state->matrices.size() >= kMatricesPerList) return;
    state->lastRootCbv = address;
    const uint8_t* data = nullptr;
    size_t bytes = 0;
    uint64_t base = 0;
    ID3D12Resource* owner = nullptr;
    if (!ResolveAddress(address, data, bytes, base, owner))
    {
        ++state->counts.unmappedRootCbvs;
        return;
    }
    bytes = std::min(bytes, kScanBytesPerBinding);
    if (bytes < 64 || gScanBudget.fetch_sub(int64_t(bytes), std::memory_order_relaxed) < int64_t(bytes)) return;
    MatrixHit hits[64];
    const size_t count = ScanMatrices(data, bytes, hits, std::size(hits));
    if (!count) return;
    uint32_t id = 0;
    {
        std::lock_guard lock(gCore->mutex);
        id = ResourceIdLocked(owner);
    }
    const uint32_t offsetInMap = uint32_t(address - base);
    for (size_t index = 0; index < count && state->matrices.size() < kMatricesPerList; ++index)
    {
        MatrixRecord record{};
        record.buffer = id;
        record.offset = offsetInMap + hits[index].offset;
        record.kind = hits[index].kind;
        std::memcpy(record.values, hits[index].values, sizeof(record.values));
        state->matrices.push_back(record);
    }
}
catch (...) {}

// Both locks held. Moves what the list recorded into the frame, in submission order.
void TakeListLocked(ListState& state, bool presentingQueue)
{
    FrameLog& frame = gCore->frame;
    const int32_t base = int32_t(frame.passes.size());
    for (PendingCapture& capture : state.captures)
    {
        if (!presentingQueue)
        {
            // The capture fence is on the presenting queue, so nothing could say when this copy has finished.
            capture.slot->quarantined = true;
            capture.slot->inUse = false;
            gOutstanding.fetch_sub(1, std::memory_order_acq_rel);
            frame.skips.push_back(SkippedDump{capture.id, "queue"});
            continue;
        }
        capture.pass = capture.pass < 0 ? (base > 0 ? base - 1 : -1) : base + capture.pass;
        if (frame.captured.insert(capture.resource).second) frame.captures.push_back(capture);
        else RetireLocked(capture);
    }
    state.captures.clear();
    frame.passes.insert(frame.passes.end(), std::make_move_iterator(state.passes.begin()), std::make_move_iterator(state.passes.end()));
    state.passes.clear();
    frame.skips.insert(frame.skips.end(), state.skips.begin(), state.skips.end());
    state.skips.clear();
    for (const MatrixRecord& record : state.matrices)
    {
        if (frame.matrices.size() >= kMatricesKeptWhileScanning) break;
        if (frame.matrixKeys.insert((uint64_t(record.buffer) << 32) | record.offset).second) frame.matrices.push_back(record);
    }
    state.matrices.clear();
    frame.counts.Add(state.counts);
    state.counts = Counters{};
    ++frame.lists;
}

void OnSubmit(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) noexcept
try
{
    if (!lists) return;
    Core& core = *gCore;
    const bool armed = gRecording.load(std::memory_order_acquire);
    const bool window = gWindow.load(std::memory_order_acquire);
    const uint64_t epoch = gEpoch.load(std::memory_order_acquire);
    const bool presentingQueue = queue == gQueue.load(std::memory_order_acquire);
    InsideScope inside;
    for (UINT index = 0; index < count; ++index)
    {
        ID3D12CommandList* const raw = lists[index];
        if (!raw) continue;
        ListState* const state = StateOf(raw);
        if (!state)
        {
            if (window)
            {
                const D3D12_COMMAND_LIST_TYPE type = raw->GetType();
                if (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_COMPUTE)
                {
                    std::lock_guard lock(core.mutex);
                    ++core.frame.partialLists;
                }
            }
            continue;
        }
        SrwExclusive guard(state->lock);
        if (window && armed && state->closed && state->epoch == epoch)
        {
            std::lock_guard lock(core.mutex);
            TakeListLocked(*state, presentingQueue);
            continue;
        }
        RetireCaptures(*state);
        state->passes.clear();
        state->matrices.clear();
        state->skips.clear();
        state->counts = Counters{};
        if (armed)
        {
            std::lock_guard lock(core.mutex);
            if (window) ++core.frame.partialLists;
            else ++core.discardedBeforeWindow;
        }
    }
}
catch (...) {}

// ---- hooks ----
// From the Windows SDK's ID3D12GraphicsCommandList(Vtbl), ...4, ...7, ID3D12DeviceVtbl, ID3D12CommandQueueVtbl, ID3D12ResourceVtbl.
enum ListMethod : int
{
    kClose = 9, kReset = 10, kDrawInstanced = 12, kDrawIndexedInstanced = 13, kDispatch = 14, kCopyBufferRegion = 15,
    kCopyTextureRegion = 16, kCopyResource = 17, kResolveSubresource = 19, kResourceBarrier = 26, kExecuteBundle = 27,
    kSetComputeRootCbv = 37, kSetGraphicsRootCbv = 38, kOMSetRenderTargets = 46, kClearDepthStencilView = 47,
    kClearRenderTargetView = 48, kSetPredication = 55, kExecuteIndirect = 59, kBeginRenderPass = 68, kEndRenderPass = 69, kBarrier = 80,
};
enum OtherMethod : int
{
    kCreateRenderTargetView = 20, kCreateDepthStencilView = 21, kCopyDescriptors = 23, kCopyDescriptorsSimple = 24,
    kExecuteCommandLists = 10, kMap = 8,
};

// `Which` is the vtable: 0 the direct list, 1 the compute list when it has its own function bodies, 2 the device, queue and
// resource methods, whose indices don't collide.
template<int Which, int Index> void* gTrampoline = nullptr;
template<class Fn, int Which, int Index> Fn Original() noexcept { return reinterpret_cast<Fn>(gTrampoline<Which, Index>); }

using List = ID3D12GraphicsCommandList;
using List4 = ID3D12GraphicsCommandList4;
using List7 = ID3D12GraphicsCommandList7;
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(List*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(List*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT, INT, UINT);
using DispatchFn = void(STDMETHODCALLTYPE*)(List*, UINT, UINT, UINT);
using CopyBufferRegionFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
using CopyTextureRegionFn = void(STDMETHODCALLTYPE*)(List*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, ID3D12Resource*);
using ResolveFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT, ID3D12Resource*, UINT, DXGI_FORMAT);
using ResourceBarrierFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_RESOURCE_BARRIER*);
using ExecuteBundleFn = void(STDMETHODCALLTYPE*)(List*, ID3D12GraphicsCommandList*);
using RootCbvFn = void(STDMETHODCALLTYPE*)(List*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using TargetsFn = void(STDMETHODCALLTYPE*)(List*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(List*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
using PredicationFn = void(STDMETHODCALLTYPE*)(List*, ID3D12Resource*, UINT64, D3D12_PREDICATION_OP);
using ExecuteIndirectFn = void(STDMETHODCALLTYPE*)(List*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
using BeginRenderPassFn = void(STDMETHODCALLTYPE*)(List4*, UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
using EndRenderPassFn = void(STDMETHODCALLTYPE*)(List4*);
using EnhancedBarrierFn = void(STDMETHODCALLTYPE*)(List7*, UINT32, const D3D12_BARRIER_GROUP*);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateDsvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescriptorsFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyDescriptorsSimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using ExecuteCommandListsFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*, void**);

template<int W> HRESULT STDMETHODCALLTYPE HookClose(List* list)
{
    if (Active()) OnClose(list);
    return Original<CloseFn, W, kClose>()(list);
}
template<int W> HRESULT STDMETHODCALLTYPE HookReset(List* list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pipeline)
{
    const HRESULT result = Original<ResetFn, W, kReset>()(list, allocator, pipeline);
    if (Tracking() && SUCCEEDED(result)) OnReset(list);
    return result;
}
template<int W> void STDMETHODCALLTYPE HookDrawInstanced(List* list, UINT vertices, UINT instances, UINT startVertex, UINT startInstance)
{
    if (Active()) OnWork(list, Work::eDraw, vertices, instances, 1);
    Original<DrawInstancedFn, W, kDrawInstanced>()(list, vertices, instances, startVertex, startInstance);
}
template<int W> void STDMETHODCALLTYPE HookDrawIndexedInstanced(List* list, UINT indices, UINT instances, UINT startIndex, INT baseVertex, UINT startInstance)
{
    if (Active()) OnWork(list, Work::eDraw, indices, instances, 1);
    Original<DrawIndexedInstancedFn, W, kDrawIndexedInstanced>()(list, indices, instances, startIndex, baseVertex, startInstance);
}
template<int W> void STDMETHODCALLTYPE HookDispatch(List* list, UINT x, UINT y, UINT z)
{
    if (Active()) OnWork(list, Work::eDispatch, 0, 1, 1);
    Original<DispatchFn, W, kDispatch>()(list, x, y, z);
}
template<int W> void STDMETHODCALLTYPE HookCopyBufferRegion(List* list, ID3D12Resource* destination, UINT64 destinationOffset, ID3D12Resource* source, UINT64 sourceOffset, UINT64 bytes)
{
    if (Active()) OnOp(list, "copy", destination, source);
    Original<CopyBufferRegionFn, W, kCopyBufferRegion>()(list, destination, destinationOffset, source, sourceOffset, bytes);
}
template<int W> void STDMETHODCALLTYPE HookCopyTextureRegion(List* list, const D3D12_TEXTURE_COPY_LOCATION* destination, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* source, const D3D12_BOX* box)
{
    if (Active() && destination && source) OnOp(list, "copy", destination->pResource, source->pResource);
    Original<CopyTextureRegionFn, W, kCopyTextureRegion>()(list, destination, x, y, z, source, box);
}
template<int W> void STDMETHODCALLTYPE HookCopyResource(List* list, ID3D12Resource* destination, ID3D12Resource* source)
{
    if (Active()) OnOp(list, "copy", destination, source);
    Original<CopyResourceFn, W, kCopyResource>()(list, destination, source);
}
template<int W> void STDMETHODCALLTYPE HookResolveSubresource(List* list, ID3D12Resource* destination, UINT destinationSub, ID3D12Resource* source, UINT sourceSub, DXGI_FORMAT format)
{
    if (Active()) OnOp(list, "resolve", destination, source);
    Original<ResolveFn, W, kResolveSubresource>()(list, destination, destinationSub, source, sourceSub, format);
}
template<int W> void STDMETHODCALLTYPE HookResourceBarrier(List* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    Original<ResourceBarrierFn, W, kResourceBarrier>()(list, count, barriers);
    if (Active()) OnBarriers(list, count, barriers);   // after the original: a capture needs the state it left
}
template<int W> void STDMETHODCALLTYPE HookExecuteBundle(List* list, ID3D12GraphicsCommandList* bundle)
{
    if (Active()) OnWork(list, Work::eBundle, 0, 1, 1);
    Original<ExecuteBundleFn, W, kExecuteBundle>()(list, bundle);
}
template<int W> void STDMETHODCALLTYPE HookSetGraphicsRootCbv(List* list, UINT parameter, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    if (Active()) OnRootCbv(list, address);
    Original<RootCbvFn, W, kSetGraphicsRootCbv>()(list, parameter, address);
}
template<int W> void STDMETHODCALLTYPE HookSetComputeRootCbv(List* list, UINT parameter, D3D12_GPU_VIRTUAL_ADDRESS address)
{
    if (Active()) OnRootCbv(list, address);
    Original<RootCbvFn, W, kSetComputeRootCbv>()(list, parameter, address);
}
template<int W> void STDMETHODCALLTYPE HookOMSetRenderTargets(List* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles, BOOL singleRange, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    if (Active()) OnBind(list, count, handles, singleRange, depth);
    Original<TargetsFn, W, kOMSetRenderTargets>()(list, count, handles, singleRange, depth);
}
template<int W> void STDMETHODCALLTYPE HookClearDepthStencilView(List* list, D3D12_CPU_DESCRIPTOR_HANDLE handle, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT rects, const D3D12_RECT* rect)
{
    if (Active()) OnClear(list, "clear_dsv", handle);
    Original<ClearDsvFn, W, kClearDepthStencilView>()(list, handle, flags, depth, stencil, rects, rect);
}
template<int W> void STDMETHODCALLTYPE HookClearRenderTargetView(List* list, D3D12_CPU_DESCRIPTOR_HANDLE handle, const FLOAT* color, UINT rects, const D3D12_RECT* rect)
{
    if (Active()) OnClear(list, "clear_rtv", handle);
    Original<ClearRtvFn, W, kClearRenderTargetView>()(list, handle, color, rects, rect);
}
template<int W> void STDMETHODCALLTYPE HookSetPredication(List* list, ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP operation)
{
    if (Active()) OnPredication(list, buffer != nullptr);
    Original<PredicationFn, W, kSetPredication>()(list, buffer, offset, operation);
}
template<int W> void STDMETHODCALLTYPE HookExecuteIndirect(List* list, ID3D12CommandSignature* signature, UINT maxCount, ID3D12Resource* arguments, UINT64 argumentOffset, ID3D12Resource* counts, UINT64 countOffset)
{
    if (Active()) OnWork(list, Work::eIndirect, 0, 1, counts ? 1 : maxCount);
    Original<ExecuteIndirectFn, W, kExecuteIndirect>()(list, signature, maxCount, arguments, argumentOffset, counts, countOffset);
}
template<int W> void STDMETHODCALLTYPE HookBeginRenderPass(List4* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* targets, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth, D3D12_RENDER_PASS_FLAGS flags)
{
    if (Active()) OnRenderPassBegin(list, count, targets, depth);
    Original<BeginRenderPassFn, W, kBeginRenderPass>()(list, count, targets, depth, flags);
}
template<int W> void STDMETHODCALLTYPE HookEndRenderPass(List4* list)
{
    if (Active()) OnRenderPassEnd(list);
    Original<EndRenderPassFn, W, kEndRenderPass>()(list);
}
template<int W> void STDMETHODCALLTYPE HookEnhancedBarrier(List7* list, UINT32 groups, const D3D12_BARRIER_GROUP* barriers)
{
    Original<EnhancedBarrierFn, W, kBarrier>()(list, groups, barriers);
    if (Active()) OnEnhancedBarrier(list, groups, barriers);
}

// The device and Map hooks always run. Heap types other than RTV and DSV, the overwhelmingly common copies, leave after one compare.
void STDMETHODCALLTYPE HookCreateRtv(ID3D12Device* device, ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    Original<CreateRtvFn, 2, kCreateRenderTargetView>()(device, resource, desc, handle);
    OnViewCreated(resource, desc, handle);
}
void STDMETHODCALLTYPE HookCreateDsv(ID3D12Device* device, ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    Original<CreateDsvFn, 2, kCreateDepthStencilView>()(device, resource, desc, handle);
    OnViewCreated(resource, desc, handle);
}
void STDMETHODCALLTYPE HookCopyDescriptors(ID3D12Device* device, UINT destinationRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* destinationStarts, const UINT* destinationSizes,
    UINT sourceRanges, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts, const UINT* sourceSizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    Original<CopyDescriptorsFn, 2, kCopyDescriptors>()(device, destinationRanges, destinationStarts, destinationSizes, sourceRanges, sourceStarts, sourceSizes, type);
    CountCall();
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)
        OnCopyDescriptors(destinationRanges, destinationStarts, destinationSizes, sourceRanges, sourceStarts, sourceSizes, IncrementOf(type));
}
void STDMETHODCALLTYPE HookCopyDescriptorsSimple(ID3D12Device* device, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    Original<CopyDescriptorsSimpleFn, 2, kCopyDescriptorsSimple>()(device, count, destination, source, type);
    CountCall();
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return;
    const UINT increment = IncrementOf(type);
    for (UINT index = 0; index < count && index < kMaxDescriptorsCopied; ++index)
        CopyOneView(destination.ptr + SIZE_T(index) * increment, source.ptr + SIZE_T(index) * increment);
}
void STDMETHODCALLTYPE HookExecuteCommandLists(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists)
{
    if (Tracking()) OnSubmit(queue, count, lists);
    Original<ExecuteCommandListsFn, 2, kExecuteCommandLists>()(queue, count, lists);
}
HRESULT STDMETHODCALLTYPE HookMap(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* range, void** data)
{
    const HRESULT result = Original<MapFn, 2, kMap>()(resource, subresource, range, data);
    CountCall();
    if (SUCCEEDED(result) && data && *data && subresource == 0 && tInside == 0) NoteMap(resource, *data);
    return result;
}

struct HookEntry { int index; void* detour; void** trampoline; };

template<int W, int Index, class Detour> HookEntry Entry(Detour detour) noexcept
{
    return HookEntry{Index, reinterpret_cast<void*>(detour), &gTrampoline<W, Index>};
}

template<int W> std::array<HookEntry, 18> DirectEntries() noexcept
{
    return {{
        Entry<W, kClose>(&HookClose<W>), Entry<W, kReset>(&HookReset<W>), Entry<W, kDrawInstanced>(&HookDrawInstanced<W>),
        Entry<W, kDrawIndexedInstanced>(&HookDrawIndexedInstanced<W>), Entry<W, kDispatch>(&HookDispatch<W>),
        Entry<W, kCopyBufferRegion>(&HookCopyBufferRegion<W>), Entry<W, kCopyTextureRegion>(&HookCopyTextureRegion<W>),
        Entry<W, kCopyResource>(&HookCopyResource<W>), Entry<W, kResolveSubresource>(&HookResolveSubresource<W>),
        Entry<W, kResourceBarrier>(&HookResourceBarrier<W>), Entry<W, kExecuteBundle>(&HookExecuteBundle<W>),
        Entry<W, kSetGraphicsRootCbv>(&HookSetGraphicsRootCbv<W>), Entry<W, kSetComputeRootCbv>(&HookSetComputeRootCbv<W>),
        Entry<W, kOMSetRenderTargets>(&HookOMSetRenderTargets<W>), Entry<W, kClearDepthStencilView>(&HookClearDepthStencilView<W>),
        Entry<W, kClearRenderTargetView>(&HookClearRenderTargetView<W>), Entry<W, kSetPredication>(&HookSetPredication<W>),
        Entry<W, kExecuteIndirect>(&HookExecuteIndirect<W>),
    }};
}

// Only what a compute list can legally call: the rest of its table may be shared error stubs.
template<int W> std::array<HookEntry, 10> ComputeEntries() noexcept
{
    return {{
        Entry<W, kClose>(&HookClose<W>), Entry<W, kReset>(&HookReset<W>), Entry<W, kDispatch>(&HookDispatch<W>),
        Entry<W, kCopyBufferRegion>(&HookCopyBufferRegion<W>), Entry<W, kCopyTextureRegion>(&HookCopyTextureRegion<W>),
        Entry<W, kCopyResource>(&HookCopyResource<W>), Entry<W, kResourceBarrier>(&HookResourceBarrier<W>),
        Entry<W, kSetComputeRootCbv>(&HookSetComputeRootCbv<W>), Entry<W, kSetPredication>(&HookSetPredication<W>),
        Entry<W, kExecuteIndirect>(&HookExecuteIndirect<W>),
    }};
}

template<int W> std::array<HookEntry, 2> RenderPassEntries() noexcept
{
    return {{Entry<W, kBeginRenderPass>(&HookBeginRenderPass<W>), Entry<W, kEndRenderPass>(&HookEndRenderPass<W>)}};
}

template<int W> std::array<HookEntry, 1> EnhancedBarrierEntries() noexcept
{
    return {{Entry<W, kBarrier>(&HookEnhancedBarrier<W>)}};
}

// Code in a loaded image (the runtime), pinned for the process before it is hooked.
bool Pinned(void* target) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    HMODULE module = nullptr;
    return target && VirtualQuery(target, &memory, sizeof(memory)) == sizeof(memory) && memory.Type == MEM_IMAGE && memory.AllocationBase
        && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, static_cast<LPCWSTR>(target), &module)
        && module == static_cast<HMODULE>(memory.AllocationBase);
}

bool AddHook(std::vector<void*>& created, void* target, void* detour, void** trampoline, const wchar_t* table, int index)
{
    // One body, one detour. Slots of one table share a body only when they have the same signature, and both tables' lists
    // reach the first detour with the right trampoline.
    if (std::find(created.begin(), created.end(), target) != created.end()) return true;
    wchar_t text[200]{};
    if (!Pinned(target))
    {
        swprintf_s(text, L"MFG_SCENEFEED census12: %ls[%d] is not code in a loaded image", table, index);
        Log(text);
        return false;
    }
    const MH_STATUS status = MH_CreateHook(target, detour, trampoline);
    if (status != MH_OK || !*trampoline)
    {
        swprintf_s(text, L"MFG_SCENEFEED census12: %ls[%d] can't be hooked (MinHook status %d)", table, index, int(status));
        Log(text);
        return false;
    }
    created.push_back(target);
    return true;
}

template<size_t N> bool AddTable(std::vector<void*>& created, void** table, const std::array<HookEntry, N>& entries, const wchar_t* name)
{
    for (const HookEntry& entry : entries)
        if (!AddHook(created, table[entry.index], entry.detour, entry.trampoline, name, entry.index)) return false;
    return true;
}

bool InstallHooks(ID3D12Device* device)
{
    const MH_STATUS initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) return false;

    ComPtr<ID3D12CommandAllocator> directAllocator, computeAllocator;
    ComPtr<ID3D12GraphicsCommandList> direct, compute;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&directAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, directAllocator.Get(), nullptr, IID_PPV_ARGS(&direct)))
        || FAILED(direct->Close()))
        return false;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&computeAllocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, computeAllocator.Get(), nullptr, IID_PPV_ARGS(&compute)))
        || FAILED(compute->Close()))
        compute.Reset();
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)))) return false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = 256;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buffer;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer))))
        return false;

    const auto tableOf = [](void* object) noexcept { return *static_cast<void***>(object); };
    std::vector<void*> created;
    void** const directTable = tableOf(direct.Get());
    bool placed = AddTable(created, directTable, DirectEntries<0>(), L"direct list");
    // A runtime without these interfaces has no game that uses them.
    ComPtr<ID3D12GraphicsCommandList4> list4;
    ComPtr<ID3D12GraphicsCommandList7> list7;
    if (SUCCEEDED(direct.As(&list4)) && list4 && placed) placed = AddTable(created, tableOf(list4.Get()), RenderPassEntries<0>(), L"direct list4");
    if (SUCCEEDED(direct.As(&list7)) && list7 && placed) placed = AddTable(created, tableOf(list7.Get()), EnhancedBarrierEntries<0>(), L"direct list7");
    if (placed && compute && tableOf(compute.Get()) != directTable)
    {
        placed = AddTable(created, tableOf(compute.Get()), ComputeEntries<1>(), L"compute list");
        ComPtr<ID3D12GraphicsCommandList7> compute7;
        if (placed && SUCCEEDED(compute.As(&compute7)) && compute7) placed = AddTable(created, tableOf(compute7.Get()), EnhancedBarrierEntries<1>(), L"compute list7");
    }
    if (placed)
    {
        void** const deviceTable = tableOf(device);
        placed = AddHook(created, deviceTable[kCreateRenderTargetView], reinterpret_cast<void*>(&HookCreateRtv), &gTrampoline<2, kCreateRenderTargetView>, L"device", kCreateRenderTargetView)
            && AddHook(created, deviceTable[kCreateDepthStencilView], reinterpret_cast<void*>(&HookCreateDsv), &gTrampoline<2, kCreateDepthStencilView>, L"device", kCreateDepthStencilView)
            && AddHook(created, deviceTable[kCopyDescriptors], reinterpret_cast<void*>(&HookCopyDescriptors), &gTrampoline<2, kCopyDescriptors>, L"device", kCopyDescriptors)
            && AddHook(created, deviceTable[kCopyDescriptorsSimple], reinterpret_cast<void*>(&HookCopyDescriptorsSimple), &gTrampoline<2, kCopyDescriptorsSimple>, L"device", kCopyDescriptorsSimple)
            && AddHook(created, tableOf(queue.Get())[kExecuteCommandLists], reinterpret_cast<void*>(&HookExecuteCommandLists), &gTrampoline<2, kExecuteCommandLists>, L"queue", kExecuteCommandLists)
            && AddHook(created, tableOf(buffer.Get())[kMap], reinterpret_cast<void*>(&HookMap), &gTrampoline<2, kMap>, L"resource", kMap);
    }
    for (size_t index = 0; placed && index < created.size(); ++index) placed = MH_QueueEnableHook(created[index]) == MH_OK;
    if (placed) placed = MH_ApplyQueued() == MH_OK;
    if (!placed)
    {
        for (void* target : created) MH_RemoveHook(target);
        return false;
    }
    gCore->hooks = std::move(created);
    return true;
}

// Disabled, not removed: a detour that is running keeps a working trampoline to return through.
void DisableHooks() noexcept
{
    if (!gCore) return;
    for (void* target : gCore->hooks) MH_DisableHook(target);
}

bool RefuseIfAntiCheat()
{
    std::wstring detail;
    if (!census::AntiCheatRunning(detail)) return false;
    gRefused = true;
    DisableHooks();
    if (Writer* const writer = census::SharedWriter(nullptr))
        writer->Line("{\"type\":\"refused\",\"reason\":\"anti_cheat\",\"detail\":\"" + census::JsonEscape(census::Narrow(detail)) + "\"}");
    const std::wstring text = L"MFG_SCENEFEED census12 refused: anti-cheat is running (" + detail + L")";
    Log(text.c_str());
    return true;
}

// The always-on part of every hook, timed once, so the stats can report what a frame with no sampling pays.
double MeasureFastPathNs() noexcept
{
    constexpr int kLoops = 1000000;
    const double start = Seconds();
    volatile int sink = 0;
    for (int index = 0; index < kLoops; ++index) sink = sink + (Active() ? 1 : 0);
    return (Seconds() - start) * 1e9 / double(kLoops);
}

// Under gAttachMutex.
bool PlaceHooks(ID3D12Device* device)
{
    if (gHooksInstalled) return true;
    if (RefuseIfAntiCheat()) return false;
    if (!gCore) gCore = new Core();
    gRtvIncrement.store(device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV), std::memory_order_relaxed);
    gDsvIncrement.store(device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV), std::memory_order_relaxed);
    gFastPathNs = MeasureFastPathNs();
    if (!InstallHooks(device))
    {
        gRefused = true;
        Log(L"MFG_SCENEFEED census12: hooks could not be placed; nothing is observed");
        return false;
    }
    gHooksInstalled = true;
    Log(L"MFG_SCENEFEED census12: hooks placed");
    return true;
}

// ---- once per frame, on the presenting thread ----
bool WaitForCaptureFence(uint64_t value) noexcept
{
    OwnObjects& own = gCore->own;
    if (own.fence->GetCompletedValue() >= value) return true;
    if (FAILED(own.fence->SetEventOnCompletion(value, own.event))) return false;
    WaitForSingleObject(own.event, kFenceWaitMs);
    return own.fence->GetCompletedValue() >= value;
}

// Under no lock; `fence` is 0 when the Signal failed, so a later one has to cover these.
void ReleaseCaptures(const std::vector<PendingCapture>& captures, uint64_t fence)
{
    std::lock_guard lock(gCore->mutex);
    for (const PendingCapture& capture : captures)
    {
        capture.slot->inUse = false;
        capture.slot->needsSignal = fence == 0;
        capture.slot->fence = fence;
        gOutstanding.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void NoteBackBuffer(IDXGISwapChain* chain)
{
    ComPtr<IDXGISwapChain3> chain3;
    ComPtr<ID3D12Resource> backBuffer;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain3))) || FAILED(chain->GetBuffer(chain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backBuffer))) || !backBuffer) return;
    const uint32_t id = IdOf(backBuffer.Get());
    std::lock_guard lock(gCore->mutex);
    gCore->backBufferIds.insert(id);
}

// The back buffer before any menu is drawn, on a list of our own: PRESENT to copy source and back. `submitted` says the list went out.
void RecordBackBuffer(IDXGISwapChain* chain, std::vector<PendingCapture>& pending, std::vector<SkippedDump>& skipped, bool& submitted)
{
    Core& core = *gCore;
    OwnObjects& own = core.own;
    ComPtr<IDXGISwapChain3> chain3;
    ComPtr<ID3D12Resource> backBuffer;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&chain3))) || FAILED(chain->GetBuffer(chain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backBuffer))) || !backBuffer) return;
    const uint32_t id = IdOf(backBuffer.Get());
    {
        std::lock_guard lock(core.mutex);
        core.backBufferIds.insert(id);
    }
    D3D12_RESOURCE_DESC desc = backBuffer->GetDesc();
    if (desc.SampleDesc.Count > 1) { skipped.push_back(SkippedDump{id, "msaa"}); return; }
    if (!census_policy::TexelBytes(desc.Format) || !census_policy::SupportsKind(DumpKind::eLuma, desc.Format)) { skipped.push_back(SkippedDump{id, "format"}); return; }
    ID3D12CommandQueue* const queue = gQueue.load(std::memory_order_acquire);
    ID3D12Device* const device = gDevice.load(std::memory_order_acquire);
    if (!queue || !device) return;
    if (own.fence->GetCompletedValue() < own.listBusyUntil) { skipped.push_back(SkippedDump{id, "busy"}); return; }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 total = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &total);
    if (!total || total == UINT64_MAX) { skipped.push_back(SkippedDump{id, "format"}); return; }
    ReadbackSlot* const slot = AcquireReadback(total);
    if (!slot) { skipped.push_back(SkippedDump{id, "capacity"}); return; }
    PendingCapture capture{};
    capture.slot = slot;
    capture.resource = backBuffer.Get();
    capture.id = id;
    capture.kind = DumpKind::eLuma;
    capture.format = desc.Format;
    capture.pass = -1;
    capture.width = layout.Footprint.Width;
    capture.height = layout.Footprint.Height;
    capture.rowPitch = layout.Footprint.RowPitch;
    capture.bytes = total;
    if (FAILED(own.allocator->Reset()) || FAILED(own.list->Reset(own.allocator.Get(), nullptr)))
    {
        ReleaseCaptures({capture}, 0);
        skipped.push_back(SkippedDump{id, "list"});
        return;
    }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = backBuffer.Get();
    barrier.Transition.Subresource = 0;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    own.list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = slot->buffer.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = layout;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = backBuffer.Get();
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0;
    own.list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    own.list->ResourceBarrier(1, &barrier);
    if (FAILED(own.list->Close()))
    {
        ReleaseCaptures({capture}, 0);
        skipped.push_back(SkippedDump{id, "list"});
        return;
    }
    ID3D12CommandList* const lists[] = {own.list.Get()};
    queue->ExecuteCommandLists(1, lists);
    submitted = true;
    pending.push_back(capture);
}

std::string CollectBurst(IDXGISwapChain* chain, uint64_t frame, FrameLog& log)
{
    Core& core = *gCore;
    OwnObjects& own = core.own;
    std::vector<PendingCapture> pending = std::move(log.captures);
    std::vector<SkippedDump> skipped = std::move(log.skips);
    bool submitted = false;
    try { RecordBackBuffer(chain, pending, skipped, submitted); }
    catch (...) {}

    ID3D12CommandQueue* const queue = gQueue.load(std::memory_order_acquire);
    const uint64_t value = ++own.fenceValue;
    const bool signalled = queue && SUCCEEDED(queue->Signal(own.fence.Get(), value));
    if (signalled && submitted) own.listBusyUntil = value;
    if (signalled)
    {
        std::lock_guard lock(core.mutex);
        for (const auto& slot : core.readback)
            if (slot->needsSignal)
            {
                slot->needsSignal = false;
                slot->fence = value;
            }
    }
    const char* failure = nullptr;
    if (!signalled) failure = "signal";
    else if (!WaitForCaptureFence(value))
    {
        failure = "timeout";
        ++gFenceTimeouts;
    }

    std::string dumps;
    std::unordered_set<uint32_t> written;
    const auto separator = [&dumps] { if (!dumps.empty()) dumps += ','; };
    try
    {
        for (const PendingCapture& dump : pending)
        {
            if (failure) { skipped.push_back(SkippedDump{dump.id, failure}); continue; }
            const D3D12_RANGE readRange{0, SIZE_T(dump.bytes)};
            void* mapped = nullptr;
            if (FAILED(dump.slot->buffer->Map(0, &readRange, &mapped)) || !mapped)
            {
                skipped.push_back(SkippedDump{dump.id, "map"});
                continue;
            }
            const uint32_t decimation = census_policy::Decimation(dump.width);
            std::vector<uint8_t> pixels;
            uint32_t width = 0, height = 0;
            const bool decimated = census_policy::Decimate(dump.kind, static_cast<const uint8_t*>(mapped), dump.rowPitch, dump.width, dump.height,
                dump.format, decimation, pixels, width, height);
            const D3D12_RANGE noWrites{0, 0};
            dump.slot->buffer->Unmap(0, &noWrites);
            if (!decimated)
            {
                skipped.push_back(SkippedDump{dump.id, "format"});
                continue;
            }
            const char* const when = dump.kind == DumpKind::eLuma ? "present" : "first_read";
            char name[96]{};
            snprintf(name, sizeof(name), "b%04u-f%u-%s-r%u-%s.bin", gBurstNumber, gBurstIndex, census_policy::DumpKindName(dump.kind), dump.id, when);
            gWriter->File(std::wstring(name, name + strlen(name)), census_policy::BuildDump(dump.kind, width, height, dump.width, dump.height,
                uint32_t(dump.format), decimation, dump.pass, frame, dump.id, pixels));
            written.insert(dump.id);
            separator();
            Append(dumps, "{\"file\":\"%s\",\"kind\":\"%s\",\"resource\":%u,\"when\":\"%s\",\"w\":%u,\"h\":%u,\"src_w\":%u,\"src_h\":%u,\"src_format\":%u,\"decimation\":%u,\"pass\":%d}",
                name, census_policy::DumpKindName(dump.kind), dump.id, when, width, height, dump.width, dump.height, uint32_t(dump.format), decimation, dump.pass);
        }
    }
    catch (...) {}
    ReleaseCaptures(pending, signalled ? value : 0);

    // Each resource and reason once, and nothing for a resource that did get its dump.
    std::vector<SkippedDump> unique;
    for (const SkippedDump& skip : skipped)
    {
        if (written.count(skip.id)) continue;
        bool repeated = false;
        for (const SkippedDump& kept : unique) repeated = repeated || (kept.id == skip.id && !std::strcmp(kept.reason, skip.reason));
        if (!repeated) unique.push_back(skip);
    }
    for (const SkippedDump& skip : unique)
    {
        separator();
        Append(dumps, "{\"resource\":%u,\"skipped\":\"%s\"}", skip.id, skip.reason);
    }
    return dumps;
}

void WriteTimeline(uint64_t frame, int burst, int burstIndex, FrameLog& log)
{
    Core& core = *gCore;
    uint64_t draws = 0, dispatches = 0;
    std::unordered_set<uint32_t> referenced;
    const auto note = [&referenced](uint32_t id) { if (id) referenced.insert(id); };
    for (const Pass& pass : log.passes)
    {
        draws += pass.draws;
        dispatches += pass.dispatches;
        for (const uint32_t id : pass.rtv) note(id);
        note(pass.dsv);
        for (const Op& op : pass.ops) { note(op.destination); note(op.source); }
    }

    std::string out;
    out.reserve(4096 + log.passes.size() * 256);
    Append(out, "{\"type\":\"timeline\",\"frame\":%llu,\"burst\":%d,\"burst_index\":%d,\"draws\":%llu,\"dispatches\":%llu,\"deferred_lists\":0,",
        static_cast<unsigned long long>(frame), burst, burstIndex, static_cast<unsigned long long>(draws), static_cast<unsigned long long>(dispatches));
    Append(out, "\"lists\":%u,\"discarded_lists\":%u,\"partial_lists\":%u,\"barriers\":%llu,\"render_passes\":%llu,\"enhanced_barriers\":%llu,\"resources\":[",
        log.lists, log.discardedLists, log.partialLists, static_cast<unsigned long long>(log.counts.barriers),
        static_cast<unsigned long long>(log.counts.renderPasses), static_cast<unsigned long long>(log.counts.enhancedBarriers));
    {
        std::lock_guard lock(core.mutex);
        bool first = true;
        for (const uint32_t id : referenced)
        {
            const auto found = core.textures.find(id);
            if (found == core.textures.end()) continue;
            const TextureInfo& info = found->second;
            Append(out, "%s{\"id\":%u,\"w\":%u,\"h\":%u,\"format\":%u,\"samples\":%u,\"mips\":%u,\"bind\":%u,\"usage\":%u,\"backbuffer\":%s}",
                first ? "" : ",", id, info.width, info.height, info.format, info.samples, info.mips, info.bind, info.usage,
                core.backBufferIds.count(id) ? "true" : "false");
            first = false;
        }
    }

    out += "],\"passes\":[";
    for (size_t index = 0; index < log.passes.size(); ++index)
    {
        const Pass& pass = log.passes[index];
        Append(out, "%s{\"i\":%zu,\"rtv\":[", index ? "," : "", index);
        bool firstTarget = true;
        for (const uint32_t id : pass.rtv)
        {
            if (!id) continue;
            Append(out, firstTarget ? "%u" : ",%u", id);
            firstTarget = false;
        }
        Append(out, "],\"dsv\":%d,\"draws\":%u,\"dispatches\":%u,\"indices\":%llu,\"vs\":-1,\"ps\":-1,\"cs\":-1,\"psrv\":[],\"csrv\":[],\"uav\":[],",
            pass.dsv ? int(pass.dsv) : -1, pass.draws, pass.dispatches, static_cast<unsigned long long>(pass.indices));
        Append(out, "\"fullscreen\":%s,\"deferred\":false,\"ops\":[", pass.fullscreen && pass.draws ? "true" : "false");
        for (size_t opIndex = 0; opIndex < pass.ops.size(); ++opIndex)
        {
            const Op& op = pass.ops[opIndex];
            Append(out, "%s{\"op\":\"%s\",\"dst\":%u", opIndex ? "," : "", op.kind, op.destination);
            if (op.source) Append(out, ",\"src\":%u", op.source);
            out += '}';
        }
        out += "]}";
    }

    std::vector<MatrixRecord> matrices = std::move(log.matrices);
    std::stable_sort(matrices.begin(), matrices.end(), [](const MatrixRecord& a, const MatrixRecord& b) { return uint32_t(a.kind) > uint32_t(b.kind); });
    if (matrices.size() > census_policy::kMaxMatricesPerFrame) matrices.resize(census_policy::kMaxMatricesPerFrame);
    out += "],\"matrices\":[";
    for (size_t index = 0; index < matrices.size(); ++index)
    {
        const MatrixRecord& matrix = matrices[index];
        Append(out, "%s{\"buffer\":%u,\"offset\":%u,\"class\":\"%s\",\"m\":[", index ? "," : "", matrix.buffer, matrix.offset, census_policy::MatrixClassName(matrix.kind));
        for (int value = 0; value < 16; ++value) Append(out, value ? ",%.9g" : "%.9g", double(matrix.values[value]));
        out += "]}";
    }
    out += "]}";
    gWriter->Line(std::move(out));
}

// Runs once a run has ended, so a capture never meets candidates that are changing under it.
void UpdateCandidates(IDXGISwapChain* chain, const std::vector<Pass>& passes)
{
    DXGI_SWAP_CHAIN_DESC swapDesc{};
    if (FAILED(chain->GetDesc(&swapDesc))) return;
    const uint32_t outputWidth = swapDesc.BufferDesc.Width, outputHeight = swapDesc.BufferDesc.Height;

    struct DepthUse { uint32_t id = 0, draws = 0; DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; };
    std::unordered_map<void*, DepthUse> depthUses;
    for (const Pass& pass : passes)
        if (pass.dsvResource)
        {
            DepthUse& use = depthUses[pass.dsvResource];
            use.id = pass.dsv;
            use.draws += pass.draws;
            use.format = pass.dsvFormat;
        }

    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    const auto usable = [&](uint32_t id) {
        const auto found = core.textures.find(id);
        return found != core.textures.end() && census_policy::AspectMatches(found->second.width, found->second.height, outputWidth, outputHeight)
            && census_policy::LargeEnough(found->second.width, outputWidth);
    };
    void* best = nullptr;
    DepthUse bestUse{};
    for (const auto& item : depthUses)
        if (item.second.draws > bestUse.draws && usable(item.second.id))
        {
            best = item.first;
            bestUse = item.second;
        }
    gMainDepth.store(best, std::memory_order_relaxed);
    gMainDepthFormat.store(uint32_t(bestUse.format), std::memory_order_relaxed);
    core.mainDepthId = bestUse.id;
    core.mainDepthDraws = bestUse.draws;

    std::array<void*, census_policy::kMaxVelocityCandidates> velocity{};
    std::array<uint32_t, census_policy::kMaxVelocityCandidates> formats{};
    core.velocityIds.fill(0);
    size_t count = 0;
    // Two-channel targets first, then the RGBA16F ones.
    for (const bool twoChannel : {true, false})
        for (const Pass& pass : passes)
            for (uint32_t slot = 0; slot < 8 && count < velocity.size(); ++slot)
            {
                void* const resource = pass.rtvResource[slot];
                if (!resource || census_policy::IsTwoChannelFormat(pass.rtvFormat[slot]) != twoChannel) continue;
                if (!census_policy::IsVelocityCandidate(pass.rtvFormat[slot], slot, pass.draws) || !usable(pass.rtv[slot])) continue;
                if (std::find(velocity.begin(), velocity.begin() + count, resource) != velocity.begin() + count) continue;
                velocity[count] = resource;
                formats[count] = uint32_t(pass.rtvFormat[slot]);
                core.velocityIds[count] = pass.rtv[slot];
                ++count;
            }
    for (size_t index = 0; index < velocity.size(); ++index)
    {
        gVelocity[index].store(velocity[index], std::memory_order_relaxed);
        gVelocityFormat[index].store(formats[index], std::memory_order_relaxed);
    }
}

void FinishSample(IDXGISwapChain* chain, uint64_t frame, std::vector<Pass>& passes)
{
    Core& core = *gCore;
    FrameLog log;
    {
        std::lock_guard lock(core.mutex);
        log = std::move(core.frame);
        core.frame = FrameLog{};
        log.discardedLists = core.discardedBeforeWindow;
        core.discardedBeforeWindow = 0;
    }
    ++gSampledFrames;
    gDiscardedLists += log.discardedLists;
    gPartialLists += log.partialLists;
    gTotals.Add(log.counts);

    const bool burst = gRunBurst;
    std::string dumps;
    if (burst) dumps = CollectBurst(chain, frame, log);
    else NoteBackBuffer(chain);
    if (!gProofLogged)
    {
        gProofLogged = true;
        uint64_t draws = 0, dispatches = 0;
        std::unordered_set<uint32_t> targets;
        for (const Pass& pass : log.passes)
        {
            draws += pass.draws;
            dispatches += pass.dispatches;
            for (const uint32_t id : pass.rtv) if (id) targets.insert(id);
            if (pass.dsv) targets.insert(pass.dsv);
        }
        wchar_t text[320]{};
        swprintf_s(text, L"MFG_SCENEFEED census12 first sample: frame=%llu lists=%u partial=%u passes=%zu draws=%llu dispatches=%llu targets=%zu barriers=%llu matrices=%zu render_passes=%llu enhanced_barriers=%llu",
            static_cast<unsigned long long>(frame), log.lists, log.partialLists, log.passes.size(), static_cast<unsigned long long>(draws),
            static_cast<unsigned long long>(dispatches), targets.size(), static_cast<unsigned long long>(log.counts.barriers), log.matrices.size(),
            static_cast<unsigned long long>(log.counts.renderPasses), static_cast<unsigned long long>(log.counts.enhancedBarriers));
        Log(text);
    }
    WriteTimeline(frame, burst ? int(gBurstNumber) : -1, burst ? int(gBurstIndex) : -1, log);
    if (burst)
    {
        std::string line;
        Append(line, "{\"type\":\"burst\",\"burst\":%u,\"index\":%u,\"frame\":%llu,\"dumps\":[", gBurstNumber, gBurstIndex, static_cast<unsigned long long>(frame));
        line += dumps;
        line += "]}";
        gWriter->Line(std::move(line));
        ++gBurstIndex;
    }
    passes = std::move(log.passes);
}

void WriteStats(uint64_t frame)
{
    const double now = Seconds();
    if (now - gStatsTime < 15.0) return;
    const uint64_t calls = gCalls.load(std::memory_order_relaxed);
    const uint64_t frames = frame - gStatsFrame;
    if (frames)
    {
        Core& core = *gCore;
        const double callsPerFrame = double(calls - gStatsCalls) / double(frames);
        uint32_t mainDepth = 0, depthDraws = 0;
        std::array<uint32_t, census_policy::kMaxVelocityCandidates> velocity{};
        {
            std::lock_guard lock(core.mutex);
            mainDepth = core.mainDepthId;
            depthDraws = core.mainDepthDraws;
            velocity = core.velocityIds;
        }
        std::string line;
        Append(line, "{\"type\":\"stats\",\"frame\":%llu,\"t\":%.3f,\"fps\":%.3f,\"hook_calls_per_frame\":%.1f,\"cost_us_per_frame\":%.3f,\"sampled_frames\":%llu,\"bursts\":%u,\"deferred_lists_per_frame\":0.0,\"dropped_writes\":%llu,\"main_depth\":%u,\"velocity_candidates\":[",
            static_cast<unsigned long long>(frame), now - gAttachTime, double(frames) / (now - gStatsTime), callsPerFrame, callsPerFrame * gFastPathNs / 1000.0,
            static_cast<unsigned long long>(gSampledFrames), gBursts, static_cast<unsigned long long>(gWriter->Dropped()), mainDepth);
        bool first = true;
        for (const uint32_t id : velocity)
            if (id) { Append(line, first ? "%u" : ",%u", id); first = false; }
        Append(line, "],\"barriers\":%llu,\"render_passes\":%llu,\"enhanced_barriers\":%llu,\"execute_indirect\":%llu,\"execute_bundle\":%llu,",
            static_cast<unsigned long long>(gTotals.barriers), static_cast<unsigned long long>(gTotals.renderPasses), static_cast<unsigned long long>(gTotals.enhancedBarriers),
            static_cast<unsigned long long>(gTotals.indirect), static_cast<unsigned long long>(gTotals.bundles));
        Append(line, "\"unmapped_root_cbvs\":%llu,\"discarded_lists\":%llu,\"partial_lists\":%llu,\"fence_timeouts\":%llu}",
            static_cast<unsigned long long>(gTotals.unmappedRootCbvs), static_cast<unsigned long long>(gDiscardedLists), static_cast<unsigned long long>(gPartialLists),
            static_cast<unsigned long long>(gFenceTimeouts));
        gWriter->Line(std::move(line));
        wchar_t text[240]{};
        swprintf_s(text, L"MFG_SCENEFEED census12 frame=%llu hook_calls_per_frame=%.0f sampled=%llu bursts=%u main_depth=%u draws=%u render_passes=%llu enhanced_barriers=%llu",
            static_cast<unsigned long long>(frame), callsPerFrame, static_cast<unsigned long long>(gSampledFrames), gBursts, mainDepth, depthDraws,
            static_cast<unsigned long long>(gTotals.renderPasses), static_cast<unsigned long long>(gTotals.enhancedBarriers));
        Log(text);
    }
    gStatsTime = now;
    gStatsFrame = frame;
    gStatsCalls = calls;
}

// Clears anything a submit racing the last window's close left behind.
void ClearFrameLog()
{
    Core& core = *gCore;
    std::lock_guard lock(core.mutex);
    for (const PendingCapture& capture : core.frame.captures) RetireLocked(capture);
    core.frame = FrameLog{};
}

void BeginRun(bool burst, uint32_t frames)
{
    ClearFrameLog();
    {
        std::lock_guard lock(gCore->mutex);
        gCore->refreshed.clear();
        gCore->discardedBeforeWindow = 0;
    }
    gScanBudget.store(kScanBytesPerFrame, std::memory_order_relaxed);
    gEpoch.fetch_add(1, std::memory_order_acq_rel);
    gRunBurst = burst;
    gRunFramesLeft = frames;
    gPhase = Phase::eLeadIn;
    gCaptureArmed.store(burst, std::memory_order_release);
    gRecording.store(true, std::memory_order_release);
}

void OpenWindow()
{
    ClearFrameLog();
    gScanBudget.store(kScanBytesPerFrame, std::memory_order_relaxed);
    gWindow.store(true, std::memory_order_release);
    gPhase = Phase::eWindow;
}

void StopRecording() noexcept
{
    gWindow.store(false, std::memory_order_release);
    gCaptureArmed.store(false, std::memory_order_release);
    gRecording.store(false, std::memory_order_release);
    gPhase = Phase::eIdle;
}

std::string WriteSession(IDXGISwapChain* chain, ID3D12Device* device)
{
    std::string adapterJson = "{}";
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(chain->GetParent(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
    {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc))) adapterJson = census::AdapterJson(desc);
    }

    static const D3D_FEATURE_LEVEL kLevels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D12_FEATURE_DATA_FEATURE_LEVELS levels{};
    levels.NumFeatureLevels = UINT(std::size(kLevels));
    levels.pFeatureLevelsRequested = kLevels;
    const unsigned featureLevel = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels))) ? unsigned(levels.MaxSupportedFeatureLevel) : 0u;

    DXGI_SWAP_CHAIN_DESC swapDesc{};
    chain->GetDesc(&swapDesc);
    uint32_t firstId = 0;
    for (UINT index = 0; index < swapDesc.BufferCount; ++index)
    {
        ComPtr<ID3D12Resource> buffer;
        if (FAILED(chain->GetBuffer(index, IID_PPV_ARGS(&buffer))) || !buffer) continue;
        const uint32_t id = IdOf(buffer.Get());
        if (!firstId) firstId = id;
        std::lock_guard lock(gCore->mutex);
        gCore->backBufferIds.insert(id);
    }

    std::string line = census::SessionPrefix("d3d12");
    line += ",\"adapter\":";
    line += adapterJson;
    Append(line, ",\"feature_level\":%u,\"device_flags\":0,\"backbuffer\":{\"id\":%u,\"w\":%u,\"h\":%u,\"format\":%u,\"samples\":%u,\"buffers\":%u,\"swap_effect\":%u}}",
        featureLevel, firstId, swapDesc.BufferDesc.Width, swapDesc.BufferDesc.Height,
        unsigned(swapDesc.BufferDesc.Format), swapDesc.SampleDesc.Count, swapDesc.BufferCount, unsigned(swapDesc.SwapEffect));
    return line;
}

// Under gAttachMutex.
bool CreateOwnObjects(ID3D12Device* device)
{
    Core& core = *gCore;
    OwnObjects own;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&own.allocator)))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, own.allocator.Get(), nullptr, IID_PPV_ARGS(&own.list)))
        || FAILED(own.list->Close())
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&own.fence))))
        return false;
    own.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!own.event) return false;
    core.own = std::move(own);
    std::lock_guard lock(core.mutex);
    core.captureFence = core.own.fence.Get();
    return true;
}

// Under gAttachMutex, recording stopped. Anything the GPU, or a list not yet submitted, may still use is parked for good
// rather than freed. Otherwise everything goes, so the device isn't kept alive by objects of ours.
void DropCaptureObjects()
{
    Core& core = *gCore;
    OwnObjects& own = core.own;
    ClearFrameLog();
    bool quiet = gOutstanding.load(std::memory_order_acquire) == 0;
    {
        std::lock_guard lock(core.mutex);
        core.captureFence = nullptr;
        for (const auto& slot : core.readback) quiet = quiet && !slot->quarantined;
    }
    ID3D12CommandQueue* const queue = gQueue.load(std::memory_order_acquire);
    if (quiet && own.fence)
    {
        const uint64_t value = ++own.fenceValue;
        quiet = queue && SUCCEEDED(queue->Signal(own.fence.Get(), value)) && WaitForCaptureFence(value);
    }
    {
        std::lock_guard lock(core.mutex);
        if (quiet)
        {
            core.readback.clear();
            if (own.event) CloseHandle(own.event);
            own = OwnObjects{};
        }
        else
        {
            for (auto& slot : core.readback) core.parkedReadback.push_back(std::move(slot));
            core.readback.clear();
            if (own.fence) core.parkedOwn.push_back(std::move(own));
            own = OwnObjects{};
        }
    }
}
}

void OnDevice(IUnknown* device) noexcept
try
{
    if (!census::Enabled() || !device) return;
    std::lock_guard attach(gAttachMutex);
    if (gRefused || gHooksInstalled) return;
    ComPtr<ID3D12Device> d3d;
    if (!Native(device, d3d)) return;
    PlaceHooks(d3d.Get());
}
catch (...) {}

void Attach(IDXGISwapChain* chain, IUnknown* queue) noexcept
try
{
    if (!census::Enabled() || !chain || !queue) return;
    std::lock_guard attach(gAttachMutex);
    if (gRefused) return;
    if (gChain.load(std::memory_order_acquire))
    {
        Log(L"MFG_SCENEFEED census12: another DirectX 12 swap chain is already observed; this one is left alone");
        return;
    }
    if (RefuseIfAntiCheat()) return;   // it can load after the device was made

    ComPtr<ID3D12CommandQueue> d3dQueue;
    ComPtr<ID3D12Device> reported, device;
    if (!Native(queue, d3dQueue) || FAILED(d3dQueue->GetDevice(IID_PPV_ARGS(&reported))) || !reported || !Native(reported.Get(), device))
    {
        Log(L"MFG_SCENEFEED census12: no ID3D12CommandQueue behind the swap chain");
        return;
    }
    if (!gHooksInstalled)
    {
        Log(L"MFG_SCENEFEED census12: no device was seen being created; hooks go in now and views made before this are unknown");
        if (!PlaceHooks(device.Get())) return;
    }

    gDevice.store(device.Get(), std::memory_order_release);
    gQueue.store(d3dQueue.Get(), std::memory_order_release);
    if (!CreateOwnObjects(device.Get()))
    {
        gDevice.store(nullptr, std::memory_order_release);
        gQueue.store(nullptr, std::memory_order_release);
        Log(L"MFG_SCENEFEED census12: can't create its own list and fence; nothing is observed");
        return;
    }

    std::wstring failure;
    gWriter = census::SharedWriter(&failure);
    if (!gWriter)
    {
        gDevice.store(nullptr, std::memory_order_release);
        gQueue.store(nullptr, std::memory_order_release);
        const std::wstring text = L"MFG_SCENEFEED census12: can't create the output folder " + failure;
        Log(text.c_str());
        return;
    }
    gWriter->Line(WriteSession(chain, device.Get()));

    gSchedule = census_policy::Schedule{};
#if defined(MFG_SCENEFEED_TESTING)
    if (census::gForcedEnabled.load())
    {
        gSchedule.timelineEveryFrames = gForcedOptions.timelineEveryFrames;
        gSchedule.firstBurstSeconds = gForcedOptions.firstBurstSeconds;
        gSchedule.burstEverySeconds = gForcedOptions.burstEverySeconds;
        gSchedule.maxBursts = gForcedOptions.maxBursts;
    }
#endif
    gAttachTime = gStatsTime = Seconds();
    gNextBurst = gAttachTime + gSchedule.firstBurstSeconds;
    gNextTimeline = gFrame + 2;   // a first look right away finds the candidates
    gStatsFrame = gFrame;
    gStatsCalls = gCalls.load(std::memory_order_relaxed);
    gChain.store(chain, std::memory_order_release);

    const std::wstring text = L"MFG_SCENEFEED census12 attached, writing to " + gWriter->Folder();
    Log(text.c_str());
}
catch (...)
{
    StopRecording();
}

void Detach(IDXGISwapChain* chain) noexcept
try
{
    if (!chain || gChain.load(std::memory_order_acquire) != chain) return;
    std::lock_guard attach(gAttachMutex);
    StopRecording();
    gChain.store(nullptr, std::memory_order_release);
    DropCaptureObjects();
    gDevice.store(nullptr, std::memory_order_release);
    gQueue.store(nullptr, std::memory_order_release);
    gMainDepth.store(nullptr, std::memory_order_relaxed);
    for (std::atomic<void*>& velocity : gVelocity) velocity.store(nullptr, std::memory_order_relaxed);
    std::lock_guard lock(gCore->mutex);
    gCore->mainDepthId = gCore->mainDepthDraws = 0;
    gCore->velocityIds.fill(0);
    gCore->backBufferIds.clear();
}
catch (...) {}

void BeforePresent(IDXGISwapChain* chain) noexcept
try
{
    if (!chain || chain != gChain.load(std::memory_order_acquire)) return;
    const uint64_t frame = ++gFrame;
    WriteStats(frame);
    if (gPhase != Phase::eWindow) return;
    gWindow.store(false, std::memory_order_release);
    InsideScope inside;
    std::vector<Pass> passes;
    FinishSample(chain, frame, passes);
    if (--gRunFramesLeft) { gPhase = Phase::eLeadIn; return; }
    StopRecording();
    UpdateCandidates(chain, passes);
}
catch (...)
{
    StopRecording();
}

void AfterPresent(IDXGISwapChain* chain) noexcept
try
{
    if (!chain || chain != gChain.load(std::memory_order_acquire) || gPhase == Phase::eWindow) return;
    if (gPhase == Phase::eLeadIn)
    {
        OpenWindow();
        return;
    }
    bool burst = false;
    uint32_t depthDraws = 0;
    {
        std::lock_guard lock(gCore->mutex);
        depthDraws = gCore->mainDepthDraws;
    }
    const double now = Seconds();
    if (gTimelines && depthDraws >= census_policy::kMinDepthDrawsForBurst && gBursts < gSchedule.maxBursts && now >= gNextBurst)
    {
        burst = true;
        gBurstNumber = gBursts++;
        gBurstIndex = 0;
        gNextBurst = now + gSchedule.burstEverySeconds;
    }
    // Recording starts now for the frame after next.
    const bool timeline = !burst && gFrame + 2 >= gNextTimeline && gTimelines < gSchedule.maxTimelines;
    if (!burst && !timeline) return;
    if (timeline)
    {
        ++gTimelines;
        gNextTimeline = gFrame + 2 + gSchedule.timelineEveryFrames;
    }
    BeginRun(burst, burst ? census_policy::kBurstFrames : 1u);
}
catch (...)
{
    StopRecording();
}

#if defined(MFG_SCENEFEED_TESTING)
namespace testing
{
void Force(const Options& options) noexcept
{
    gForcedOptions = options;
    census::gForcedRoot = options.root;
    census::gForcedEnabled.store(true);
}
std::wstring OutputFolder() noexcept
{
    return gWriter ? gWriter->Folder() : std::wstring{};
}
void WaitForWriter() noexcept
{
    if (gWriter) gWriter->Drain();
}
}
#endif
}
