// SceneFeed Step 0: the read-only D3D11 census (census_d3d11.h). Output format: CENSUS-FORMAT.md beside the Step 0 worktree.
//
// The hooks sit on the context's function bodies, one set per distinct vtable (the immediate context's and a deferred
// context's can differ), so a wrapper layer above the native context changes nothing. Everything a sampled frame needs is
// read with the API's getters at the moment of each draw or dispatch, so no state has to be shadowed across unsampled frames.
#include "scene_feed/census_d3d11.h"
#include "scene_feed/census_common.h"
#include "scene_feed/census_policy.h"
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <MinHook.h>
#include <array>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#if !defined(MFG_SCENEFEED_TESTING)
#include "overlay_native.h"
#endif

namespace scene_feed::census
{
namespace
{
using Microsoft::WRL::ComPtr;
using census_policy::DumpKind;

struct Op { const char* kind = ""; uint32_t destination = 0, source = 0; };

struct Pass
{
    uint32_t rtv[8]{};                 // resource ids by slot, 0 = empty
    void* rtvResource[8]{};            // identity only, never dereferenced
    DXGI_FORMAT rtvFormat[8]{};
    uint32_t dsv = 0;
    void* dsvResource = nullptr;
    uint32_t draws = 0, dispatches = 0;
    uint64_t indices = 0;
    int32_t vs = -1, ps = -1, cs = -1;
    bool compute = false, fullscreen = true, deferred = false;
    std::vector<std::pair<uint32_t, uint32_t>> psrv, csrv;
    std::vector<uint32_t> uav;
    std::vector<Op> ops;
};

struct MappedBuffer { void* data = nullptr; UINT bytes = 0; };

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

struct ContextState
{
    SRWLOCK lock = SRWLOCK_INIT;
    bool ours = false;
    std::vector<Pass> passes;
    ID3D11RenderTargetView* boundRtv[8]{};    // identity only
    ID3D11DepthStencilView* boundDsv = nullptr;
    bool boundValid = false;
    std::unordered_map<ID3D11Resource*, MappedBuffer> maps;
};

struct TextureInfo { uint32_t width = 0, height = 0, format = 0, samples = 0, mips = 0, bind = 0, usage = 0; };
struct MatrixRecord { uint32_t buffer = 0, offset = 0; census_policy::MatrixClass kind{}; float values[16]{}; };

struct PendingDump
{
    ComPtr<ID3D11Texture2D> staging;
    uint32_t id = 0;
    DumpKind kind{};
    DXGI_FORMAT format{};
    const char* when = "";
    int32_t pass = -1;
    uint32_t width = 0, height = 0;
};
struct SkippedDump { uint32_t id = 0; const char* reason = ""; };
struct LiveTarget { ComPtr<ID3D11Resource> resource; DXGI_FORMAT format{}; DumpKind kind{}; };
struct StagingEntry { ComPtr<ID3D11Texture2D> texture; UINT width = 0, height = 0; DXGI_FORMAT format{}; bool used = false; };

constexpr size_t kMaxStaging = 16;
constexpr size_t kScanBytesPerBuffer = 4096;
constexpr int64_t kScanBytesPerFrame = 8 * 1024 * 1024;
constexpr size_t kMatricesKeptWhileScanning = 4096;

// ---- shared between the game's rendering threads ----
std::atomic<bool> gSampling{false};
std::atomic<bool> gBurstThisFrame{false};
std::atomic<uint64_t> gCalls{0};
std::atomic<int64_t> gScanBudget{0};
std::atomic<IDXGISwapChain*> gChain{nullptr};
std::atomic<ID3D11Device*> gDevice{nullptr};
std::atomic<ID3D11DeviceContext*> gImmediate{nullptr};
thread_local int tInside = 0;

SRWLOCK gContextsLock = SRWLOCK_INIT;
std::unordered_map<ID3D11DeviceContext*, std::unique_ptr<ContextState>> gContexts;
std::vector<std::unique_ptr<ContextState>> gRetiredContexts;   // a racing thread may still hold one
ContextState gImmediateState;

// Guards everything below it. Taken after a ContextState's lock, never before.
std::mutex gMutex;
std::unordered_map<void*, uint32_t> gResourceIds;
std::unordered_map<void*, uint32_t> gShaderIds;
std::unordered_map<uint32_t, TextureInfo> gTextures;
std::unordered_set<void*> gRefreshed;
std::vector<MatrixRecord> gMatrices;
std::unordered_set<uint64_t> gMatrixKeys;
std::unordered_map<ID3D11CommandList*, std::vector<Pass>> gLists;
uint32_t gDeferredListsThisFrame = 0;
std::unordered_set<void*> gFirstRead;
std::unordered_map<void*, LiveTarget> gFrameLive;
std::vector<PendingDump> gPending;
std::vector<SkippedDump> gSkipped;
std::vector<StagingEntry> gStaging;
// Identity only, updated while nothing is being sampled.
void* gMainDepth = nullptr;
uint32_t gMainDepthId = 0, gMainDepthDraws = 0;
std::array<void*, census_policy::kMaxVelocityCandidates> gVelocity{};
std::array<uint32_t, census_policy::kMaxVelocityCandidates> gVelocityIds{};

// ---- only the presenting thread ----
std::mutex gAttachMutex;
Writer* gWriter = nullptr;
bool gHooksInstalled = false, gRefused = false;
census_policy::Schedule gSchedule;
uint64_t gFrame = 0, gNextTimeline = 0;
uint32_t gTimelines = 0, gBursts = 0, gBurstNumber = 0, gBurstFramesLeft = 0, gBurstIndex = 0;
double gAttachTime = 0.0, gNextBurst = 0.0, gStatsTime = 0.0, gFastPathNs = 0.0;
uint64_t gStatsFrame = 0, gStatsCalls = 0;
uint64_t gDeferredTotal = 0, gSampledFrames = 0;
void* gBackBuffer = nullptr;
uint32_t gBackBufferId = 0;
ComPtr<ID3D11Texture2D> gResolve;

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

inline bool Active() noexcept
{
    gCalls.fetch_add(1, std::memory_order_relaxed);
    return gSampling.load(std::memory_order_acquire) && tInside == 0;
}

ContextState* StateOf(ID3D11DeviceContext* context)
{
    if (context == gImmediate.load(std::memory_order_acquire)) return &gImmediateState;
    AcquireSRWLockShared(&gContextsLock);
    const auto found = gContexts.find(context);
    ContextState* const known = found != gContexts.end() ? found->second.get() : nullptr;
    ReleaseSRWLockShared(&gContextsLock);
    if (known) return known->ours ? known : nullptr;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    auto fresh = std::make_unique<ContextState>();
    fresh->ours = device.Get() == gDevice.load(std::memory_order_acquire);
    AcquireSRWLockExclusive(&gContextsLock);
    ContextState* const stored = gContexts.try_emplace(context, std::move(fresh)).first->second.get();
    ReleaseSRWLockExclusive(&gContextsLock);
    return stored->ours ? stored : nullptr;
}

void ResetState(ContextState& state)
{
    SrwExclusive guard(state.lock);
    state.passes.clear();
    state.maps.clear();
    state.boundValid = false;
}

uint32_t ResourceIdLocked(void* resource)
{
    return gResourceIds.try_emplace(resource, uint32_t(gResourceIds.size() + 1)).first->second;
}

uint32_t IdOf(ID3D11Resource* resource)
{
    if (!resource) return 0;
    std::lock_guard lock(gMutex);
    const uint32_t id = ResourceIdLocked(resource);
    if (gRefreshed.insert(resource).second)
    {
        D3D11_RESOURCE_DIMENSION dimension{};
        resource->GetType(&dimension);
        if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        {
            D3D11_TEXTURE2D_DESC desc{};
            static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
            gTextures[id] = TextureInfo{desc.Width, desc.Height, uint32_t(desc.Format), desc.SampleDesc.Count, desc.MipLevels,
                desc.BindFlags, uint32_t(desc.Usage)};
        }
    }
    return id;
}

int32_t ShaderIdOf(void* shader)
{
    if (!shader) return -1;
    std::lock_guard lock(gMutex);
    return int32_t(gShaderIds.try_emplace(shader, uint32_t(gShaderIds.size() + 1)).first->second);
}

Pass& NewPass(ContextState& state)
{
    state.passes.emplace_back();
    state.boundValid = false;
    return state.passes.back();
}

bool CandidateKind(const void* resource, DumpKind& kind) noexcept
{
    // Only read while sampling, and written only while not (FinishSample), so it needs no lock.
    if (resource == gMainDepth) { kind = DumpKind::eDepth; return true; }
    for (const void* candidate : gVelocity)
        if (candidate && candidate == resource) { kind = DumpKind::eRg; return true; }
    return false;
}

void Skip(uint32_t id, const char* reason)
{
    std::lock_guard lock(gMutex);
    gSkipped.push_back(SkippedDump{id, reason});
}

ID3D11Texture2D* AcquireStaging(const D3D11_TEXTURE2D_DESC& source)
{
    std::lock_guard lock(gMutex);
    for (auto& entry : gStaging)
        if (!entry.used && entry.width == source.Width && entry.height == source.Height && entry.format == source.Format)
        {
            entry.used = true;
            return entry.texture.Get();
        }
    if (gStaging.size() >= kMaxStaging) return nullptr;
    ID3D11Device* const device = gDevice.load(std::memory_order_acquire);
    if (!device) return nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = source.Width;
    desc.Height = source.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = source.Format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture))) return nullptr;
    gStaging.push_back(StagingEntry{texture, source.Width, source.Height, source.Format, true});
    return texture.Get();
}

// The source's first mip into a staging texture of ours, on the context that holds the current contents. A copy changes no
// pipeline state. `idOverride` names the dump after another resource (a resolved back buffer).
void Capture(ID3D11DeviceContext* context, ID3D11Resource* resource, DXGI_FORMAT format, DumpKind kind, const char* when,
    int32_t pass, uint32_t idOverride = 0)
{
    D3D11_RESOURCE_DIMENSION dimension{};
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return;
    D3D11_TEXTURE2D_DESC desc{};
    static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
    const uint32_t id = idOverride ? idOverride : IdOf(resource);
    if (desc.SampleDesc.Count > 1) { Skip(id, "msaa"); return; }
    if (!census_policy::TexelBytes(format) || !census_policy::SupportsKind(kind, format)) { Skip(id, "format"); return; }
    ID3D11Predicate* predicate = nullptr;
    context->GetPredication(&predicate, nullptr);
    if (predicate) { predicate->Release(); Skip(id, "predicated"); return; }
    ID3D11Texture2D* const staging = AcquireStaging(desc);
    if (!staging) { Skip(id, "capacity"); return; }
    context->CopySubresourceRegion(staging, 0, 0, 0, 0, resource, 0, nullptr);
    std::lock_guard lock(gMutex);
    gPending.push_back(PendingDump{staging, id, kind, format, when, pass, desc.Width, desc.Height});
}

void NoteTarget(ID3D11Resource* resource, DXGI_FORMAT format)
{
    DumpKind kind{};
    if (!gBurstThisFrame.load(std::memory_order_acquire) || !CandidateKind(resource, kind)) return;
    std::lock_guard lock(gMutex);
    gFrameLive.try_emplace(resource, LiveTarget{resource, format, kind});
}

void FillBinding(Pass& pass, ID3D11RenderTargetView* const (&views)[8], ID3D11DepthStencilView* depth)
{
    for (int slot = 0; slot < 8; ++slot)
    {
        if (!views[slot]) continue;
        ComPtr<ID3D11Resource> resource;
        views[slot]->GetResource(&resource);
        D3D11_RENDER_TARGET_VIEW_DESC desc{};
        views[slot]->GetDesc(&desc);
        pass.rtv[slot] = IdOf(resource.Get());
        pass.rtvResource[slot] = resource.Get();
        pass.rtvFormat[slot] = desc.Format;
        NoteTarget(resource.Get(), desc.Format);
    }
    if (depth)
    {
        ComPtr<ID3D11Resource> resource;
        depth->GetResource(&resource);
        D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
        depth->GetDesc(&desc);
        pass.dsv = IdOf(resource.Get());
        pass.dsvResource = resource.Get();
        NoteTarget(resource.Get(), desc.Format);
    }
}

void NoteShaderResources(ID3D11DeviceContext* context, std::vector<std::pair<uint32_t, uint32_t>>& list,
    ID3D11ShaderResourceView* const (&views)[16], int32_t passIndex)
{
    const bool burst = gBurstThisFrame.load(std::memory_order_acquire);
    for (uint32_t slot = 0; slot < 16; ++slot)
    {
        if (!views[slot]) continue;
        ComPtr<ID3D11Resource> resource;
        views[slot]->GetResource(&resource);
        const uint32_t id = IdOf(resource.Get());
        const std::pair<uint32_t, uint32_t> entry{slot, id};
        if (std::find(list.begin(), list.end(), entry) == list.end()) list.push_back(entry);
        DumpKind kind{};
        if (!burst || !CandidateKind(resource.Get(), kind)) continue;
        {
            std::lock_guard lock(gMutex);
            if (!gFirstRead.insert(resource.Get()).second) continue;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        views[slot]->GetDesc(&desc);
        Capture(context, resource.Get(), desc.Format, kind, "first_read", passIndex);
    }
}

void OnWork(ID3D11DeviceContext* context, bool compute, UINT count, UINT instances, bool indirect) noexcept
try
{
    ContextState* const state = StateOf(context);
    if (!state) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    Pass* pass = state->passes.empty() ? nullptr : &state->passes.back();
    if (compute)
    {
        if (!pass || !pass->compute) { pass = &NewPass(*state); pass->compute = true; pass->fullscreen = false; }
    }
    else
    {
        ID3D11RenderTargetView* views[8]{};
        ID3D11DepthStencilView* depth = nullptr;
        context->OMGetRenderTargets(8, views, &depth);
        const bool same = pass && !pass->compute && state->boundValid && !std::memcmp(views, state->boundRtv, sizeof(views))
            && depth == state->boundDsv;
        if (!same)
        {
            pass = &NewPass(*state);
            FillBinding(*pass, views, depth);
            std::memcpy(state->boundRtv, views, sizeof(views));
            state->boundDsv = depth;
            state->boundValid = true;
        }
        for (ID3D11RenderTargetView* view : views) if (view) view->Release();
        if (depth) depth->Release();
    }
    const bool first = pass->draws + pass->dispatches == 0;
    if (compute) ++pass->dispatches;
    else
    {
        ++pass->draws;
        pass->indices += uint64_t(count) * instances;
        if (indirect || !census_policy::FullscreenDraw(count, instances)) pass->fullscreen = false;
    }
    if (first)
    {
        if (compute)
        {
            ID3D11ComputeShader* shader = nullptr;
            context->CSGetShader(&shader, nullptr, nullptr);
            pass->cs = ShaderIdOf(shader);
            if (shader) shader->Release();
        }
        else
        {
            ID3D11VertexShader* vertex = nullptr;
            ID3D11PixelShader* pixel = nullptr;
            context->VSGetShader(&vertex, nullptr, nullptr);
            context->PSGetShader(&pixel, nullptr, nullptr);
            pass->vs = ShaderIdOf(vertex);
            pass->ps = ShaderIdOf(pixel);
            if (vertex) vertex->Release();
            if (pixel) pixel->Release();
        }
    }
    const int32_t passIndex = int32_t(state->passes.size()) - 1;
    ID3D11ShaderResourceView* views[16]{};
    if (compute) context->CSGetShaderResources(0, 16, views);
    else context->PSGetShaderResources(0, 16, views);
    NoteShaderResources(context, compute ? pass->csrv : pass->psrv, views, passIndex);
    for (ID3D11ShaderResourceView* view : views) if (view) view->Release();
    if (compute)
    {
        ID3D11UnorderedAccessView* unordered[8]{};
        context->CSGetUnorderedAccessViews(0, 8, unordered);
        for (ID3D11UnorderedAccessView* view : unordered)
        {
            if (!view) continue;
            ComPtr<ID3D11Resource> resource;
            view->GetResource(&resource);
            const uint32_t id = IdOf(resource.Get());
            if (std::find(pass->uav.begin(), pass->uav.end(), id) == pass->uav.end()) pass->uav.push_back(id);
            view->Release();
        }
    }
}
catch (...) {}

// A game that copies a finished target and reads only the copy never binds it as a shader resource, and by Present the target
// can hold anything (Unity's depth does this: every dump taken at Present in Subnautica was one flat value). The copy is its first
// read, so it is captured here, just before the game's copy runs.
void NoteCopiedFrom(ID3D11DeviceContext* context, ID3D11Resource* source, int32_t passIndex)
{
    DumpKind kind{};
    if (!CandidateKind(source, kind)) return;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    {
        std::lock_guard lock(gMutex);
        const auto live = gFrameLive.find(source);
        if (live == gFrameLive.end() || !gFirstRead.insert(source).second) return;
        format = live->second.format;
    }
    Capture(context, source, format, kind, "first_read", passIndex);
}

void OnOp(ID3D11DeviceContext* context, const char* kind, ID3D11Resource* destination, ID3D11Resource* source) noexcept
try
{
    ContextState* const state = StateOf(context);
    if (!state) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    if (state->passes.empty()) NewPass(*state);
    state->passes.back().ops.push_back(Op{kind, IdOf(destination), IdOf(source)});
    if (source && gBurstThisFrame.load(std::memory_order_acquire))
        NoteCopiedFrom(context, source, int32_t(state->passes.size()) - 1);
}
catch (...) {}

template<class View>
void OnClear(ID3D11DeviceContext* context, const char* kind, View* view) noexcept
try
{
    if (!view) return;
    ComPtr<ID3D11Resource> resource;
    view->GetResource(&resource);
    OnOp(context, kind, resource.Get(), nullptr);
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

void ScanBuffer(ID3D11Resource* buffer, const void* data, size_t bytes, uint32_t baseOffset)
{
    if (!data || bytes < 64) return;
    bytes = std::min(bytes, kScanBytesPerBuffer);
    if (gScanBudget.fetch_sub(int64_t(bytes), std::memory_order_relaxed) < int64_t(bytes)) return;
    MatrixHit hits[64];
    const size_t count = ScanMatrices(static_cast<const uint8_t*>(data), bytes, hits, std::size(hits));
    if (!count) return;
    std::lock_guard lock(gMutex);
    const uint32_t id = ResourceIdLocked(buffer);
    for (size_t index = 0; index < count && gMatrices.size() < kMatricesKeptWhileScanning; ++index)
    {
        const uint32_t offset = baseOffset + hits[index].offset;
        if (!gMatrixKeys.insert((uint64_t(id) << 32) | offset).second) continue;
        MatrixRecord record{};
        record.buffer = id;
        record.offset = offset;
        record.kind = hits[index].kind;
        std::memcpy(record.values, hits[index].values, sizeof(record.values));
        gMatrices.push_back(record);
    }
}

bool IsConstantBuffer(ID3D11Resource* resource, UINT& bytes) noexcept
{
    D3D11_RESOURCE_DIMENSION dimension{};
    resource->GetType(&dimension);
    if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    D3D11_BUFFER_DESC desc{};
    static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
    bytes = desc.ByteWidth;
    return (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
}

void OnMapped(ID3D11DeviceContext* context, ID3D11Resource* resource, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE* mapped) noexcept
try
{
    if (!resource || !mapped || !mapped->pData || type == D3D11_MAP_READ || type == D3D11_MAP_READ_WRITE) return;
    UINT bytes = 0;
    if (!IsConstantBuffer(resource, bytes)) return;
    ContextState* const state = StateOf(context);
    if (!state) return;
    SrwExclusive guard(state->lock);
    state->maps[resource] = MappedBuffer{mapped->pData, bytes};
}
catch (...) {}

void OnUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource) noexcept
try
{
    ContextState* const state = StateOf(context);
    if (!state || !resource) return;
    InsideScope inside;
    MappedBuffer mapped;
    {
        SrwExclusive guard(state->lock);
        const auto found = state->maps.find(resource);
        if (found == state->maps.end()) return;
        mapped = found->second;
        state->maps.erase(found);
    }
    ScanBuffer(resource, mapped.data, mapped.bytes, 0);
}
catch (...) {}

void OnUpdate(ID3D11Resource* resource, const D3D11_BOX* box, const void* data) noexcept
try
{
    if (!resource || !data) return;
    UINT bytes = 0;
    if (!IsConstantBuffer(resource, bytes)) return;
    InsideScope inside;
    if (box && box->right > box->left) ScanBuffer(resource, data, box->right - box->left, box->left);
    else ScanBuffer(resource, data, bytes, 0);
}
catch (...) {}

void OnFinishList(ID3D11DeviceContext* context, ID3D11CommandList* list) noexcept
try
{
    ContextState* const state = StateOf(context);
    if (!state || !list) return;
    InsideScope inside;
    SrwExclusive guard(state->lock);
    std::vector<Pass> passes;
    passes.swap(state->passes);
    state->boundValid = false;
    std::lock_guard lock(gMutex);
    gLists[list] = std::move(passes);
}
catch (...) {}

void OnExecuteList(ID3D11DeviceContext* context, ID3D11CommandList* list) noexcept
try
{
    ContextState* const state = StateOf(context);
    if (!state) return;
    InsideScope inside;
    std::vector<Pass> passes;
    {
        std::lock_guard lock(gMutex);
        ++gDeferredListsThisFrame;
        const auto found = gLists.find(list);
        if (found == gLists.end()) return;
        passes = std::move(found->second);
        gLists.erase(found);
    }
    SrwExclusive guard(state->lock);
    for (Pass& pass : passes)
    {
        pass.deferred = true;
        state->passes.push_back(std::move(pass));
    }
    state->boundValid = false;
}
catch (...) {}

// ---- hooks ----
// From the Windows SDK's ID3D11DeviceContextVtbl.
enum Method : int
{
    kDrawIndexed = 12, kDraw = 13, kMap = 14, kUnmap = 15, kDrawIndexedInstanced = 20, kDrawInstanced = 21, kDrawAuto = 38,
    kDrawIndexedInstancedIndirect = 39, kDrawInstancedIndirect = 40, kDispatch = 41, kDispatchIndirect = 42,
    kCopySubresourceRegion = 46, kCopyResource = 47, kUpdateSubresource = 48, kClearRenderTargetView = 50,
    kClearDepthStencilView = 53, kResolveSubresource = 57, kExecuteCommandList = 58, kFinishCommandList = 114,
};

// `Which` is the vtable (0 immediate, 1 deferred when it has its own function bodies), so each hook has its own trampoline.
template<int Which, int Index> void* gTrampoline = nullptr;
template<class Fn, int Which, int Index> Fn Original() noexcept { return reinterpret_cast<Fn>(gTrampoline<Which, Index>); }

using C = ID3D11DeviceContext;
using DrawFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, INT);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, UINT, INT, UINT);
using DrawAutoFn = void(STDMETHODCALLTYPE*)(C*);
using DrawIndirectFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Buffer*, UINT);
using DispatchFn = void(STDMETHODCALLTYPE*)(C*, UINT, UINT, UINT);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(C*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Resource*, UINT);
using CopySubresourceRegionFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Resource*, ID3D11Resource*);
using UpdateSubresourceFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(C*, ID3D11RenderTargetView*, const FLOAT*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(C*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using ResolveFn = void(STDMETHODCALLTYPE*)(C*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);
using ExecuteFn = void(STDMETHODCALLTYPE*)(C*, ID3D11CommandList*, BOOL);
using FinishFn = HRESULT(STDMETHODCALLTYPE*)(C*, BOOL, ID3D11CommandList**);

template<int W> void STDMETHODCALLTYPE HookDraw(C* c, UINT count, UINT start)
{
    if (Active()) OnWork(c, false, count, 1, false);
    Original<DrawFn, W, kDraw>()(c, count, start);
}
template<int W> void STDMETHODCALLTYPE HookDrawIndexed(C* c, UINT count, UINT start, INT base)
{
    if (Active()) OnWork(c, false, count, 1, false);
    Original<DrawIndexedFn, W, kDrawIndexed>()(c, count, start, base);
}
template<int W> void STDMETHODCALLTYPE HookDrawInstanced(C* c, UINT count, UINT instances, UINT start, UINT firstInstance)
{
    if (Active()) OnWork(c, false, count, instances, false);
    Original<DrawInstancedFn, W, kDrawInstanced>()(c, count, instances, start, firstInstance);
}
template<int W> void STDMETHODCALLTYPE HookDrawIndexedInstanced(C* c, UINT count, UINT instances, UINT start, INT base, UINT firstInstance)
{
    if (Active()) OnWork(c, false, count, instances, false);
    Original<DrawIndexedInstancedFn, W, kDrawIndexedInstanced>()(c, count, instances, start, base, firstInstance);
}
template<int W> void STDMETHODCALLTYPE HookDrawAuto(C* c)
{
    if (Active()) OnWork(c, false, 0, 1, true);
    Original<DrawAutoFn, W, kDrawAuto>()(c);
}
template<int W> void STDMETHODCALLTYPE HookDrawIndexedInstancedIndirect(C* c, ID3D11Buffer* buffer, UINT offset)
{
    if (Active()) OnWork(c, false, 0, 1, true);
    Original<DrawIndirectFn, W, kDrawIndexedInstancedIndirect>()(c, buffer, offset);
}
template<int W> void STDMETHODCALLTYPE HookDrawInstancedIndirect(C* c, ID3D11Buffer* buffer, UINT offset)
{
    if (Active()) OnWork(c, false, 0, 1, true);
    Original<DrawIndirectFn, W, kDrawInstancedIndirect>()(c, buffer, offset);
}
template<int W> void STDMETHODCALLTYPE HookDispatch(C* c, UINT x, UINT y, UINT z)
{
    if (Active()) OnWork(c, true, 0, 1, false);
    Original<DispatchFn, W, kDispatch>()(c, x, y, z);
}
template<int W> void STDMETHODCALLTYPE HookDispatchIndirect(C* c, ID3D11Buffer* buffer, UINT offset)
{
    if (Active()) OnWork(c, true, 0, 1, true);
    Original<DrawIndirectFn, W, kDispatchIndirect>()(c, buffer, offset);
}
template<int W> HRESULT STDMETHODCALLTYPE HookMap(C* c, ID3D11Resource* resource, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* mapped)
{
    const HRESULT result = Original<MapFn, W, kMap>()(c, resource, sub, type, flags, mapped);
    if (Active() && SUCCEEDED(result)) OnMapped(c, resource, type, mapped);
    return result;
}
template<int W> void STDMETHODCALLTYPE HookUnmap(C* c, ID3D11Resource* resource, UINT sub)
{
    if (Active()) OnUnmap(c, resource);   // before the original: the pointer dies with it
    Original<UnmapFn, W, kUnmap>()(c, resource, sub);
}
template<int W> void STDMETHODCALLTYPE HookCopySubresourceRegion(C* c, ID3D11Resource* destination, UINT dstSub, UINT x, UINT y, UINT z,
    ID3D11Resource* source, UINT srcSub, const D3D11_BOX* box)
{
    if (Active()) OnOp(c, "copy", destination, source);
    Original<CopySubresourceRegionFn, W, kCopySubresourceRegion>()(c, destination, dstSub, x, y, z, source, srcSub, box);
}
template<int W> void STDMETHODCALLTYPE HookCopyResource(C* c, ID3D11Resource* destination, ID3D11Resource* source)
{
    if (Active()) OnOp(c, "copy", destination, source);
    Original<CopyResourceFn, W, kCopyResource>()(c, destination, source);
}
template<int W> void STDMETHODCALLTYPE HookUpdateSubresource(C* c, ID3D11Resource* destination, UINT sub, const D3D11_BOX* box, const void* data, UINT row, UINT depth)
{
    if (Active()) OnUpdate(destination, box, data);
    Original<UpdateSubresourceFn, W, kUpdateSubresource>()(c, destination, sub, box, data, row, depth);
}
template<int W> void STDMETHODCALLTYPE HookClearRenderTargetView(C* c, ID3D11RenderTargetView* view, const FLOAT* color)
{
    if (Active()) OnClear(c, "clear_rtv", view);
    Original<ClearRtvFn, W, kClearRenderTargetView>()(c, view, color);
}
template<int W> void STDMETHODCALLTYPE HookClearDepthStencilView(C* c, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil)
{
    if (Active()) OnClear(c, "clear_dsv", view);
    Original<ClearDsvFn, W, kClearDepthStencilView>()(c, view, flags, depth, stencil);
}
template<int W> void STDMETHODCALLTYPE HookResolveSubresource(C* c, ID3D11Resource* destination, UINT dstSub, ID3D11Resource* source, UINT srcSub, DXGI_FORMAT format)
{
    if (Active()) OnOp(c, "resolve", destination, source);
    Original<ResolveFn, W, kResolveSubresource>()(c, destination, dstSub, source, srcSub, format);
}
template<int W> void STDMETHODCALLTYPE HookExecuteCommandList(C* c, ID3D11CommandList* list, BOOL restore)
{
    if (Active()) OnExecuteList(c, list);
    Original<ExecuteFn, W, kExecuteCommandList>()(c, list, restore);
}
template<int W> HRESULT STDMETHODCALLTYPE HookFinishCommandList(C* c, BOOL restore, ID3D11CommandList** list)
{
    const HRESULT result = Original<FinishFn, W, kFinishCommandList>()(c, restore, list);
    if (Active() && SUCCEEDED(result) && list) OnFinishList(c, *list);
    return result;
}

struct HookEntry { int index; void* detour; void** trampoline; };

template<int W, int Index, class Detour> HookEntry Entry(Detour detour) noexcept
{
    return HookEntry{Index, reinterpret_cast<void*>(detour), &gTrampoline<W, Index>};
}

template<int W> std::array<HookEntry, 19> Entries() noexcept
{
    return {{
        Entry<W, kDraw>(&HookDraw<W>), Entry<W, kDrawIndexed>(&HookDrawIndexed<W>), Entry<W, kDrawInstanced>(&HookDrawInstanced<W>),
        Entry<W, kDrawIndexedInstanced>(&HookDrawIndexedInstanced<W>), Entry<W, kDrawAuto>(&HookDrawAuto<W>),
        Entry<W, kDrawIndexedInstancedIndirect>(&HookDrawIndexedInstancedIndirect<W>),
        Entry<W, kDrawInstancedIndirect>(&HookDrawInstancedIndirect<W>), Entry<W, kDispatch>(&HookDispatch<W>),
        Entry<W, kDispatchIndirect>(&HookDispatchIndirect<W>), Entry<W, kMap>(&HookMap<W>), Entry<W, kUnmap>(&HookUnmap<W>),
        Entry<W, kCopySubresourceRegion>(&HookCopySubresourceRegion<W>), Entry<W, kCopyResource>(&HookCopyResource<W>),
        Entry<W, kUpdateSubresource>(&HookUpdateSubresource<W>), Entry<W, kClearRenderTargetView>(&HookClearRenderTargetView<W>),
        Entry<W, kClearDepthStencilView>(&HookClearDepthStencilView<W>), Entry<W, kResolveSubresource>(&HookResolveSubresource<W>),
        Entry<W, kExecuteCommandList>(&HookExecuteCommandList<W>), Entry<W, kFinishCommandList>(&HookFinishCommandList<W>),
    }};
}

template<int W> bool InstallTable(void** table, void** skip, std::vector<void*>& created) noexcept
{
    for (const HookEntry& entry : Entries<W>())
    {
        void* const target = table[entry.index];
        if (skip && skip[entry.index] == target) continue;   // the same function body as the other vtable: already hooked
        const MH_STATUS status = MH_CreateHook(target, entry.detour, entry.trampoline);
        if (status == MH_ERROR_ALREADY_CREATED) continue;   // two slots with one body: the first slot's detour serves both
        if (status != MH_OK) return false;
        created.push_back(target);
        if (MH_EnableHook(target) != MH_OK) return false;
    }
    return true;
}

bool InstallHooks(ID3D11Device* device, ID3D11DeviceContext* immediate)
{
    const MH_STATUS initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) return false;
    void** const first = *reinterpret_cast<void***>(immediate);
    ComPtr<ID3D11DeviceContext> deferred;
    // A single-threaded device has no deferred contexts, so nothing can arrive through a second vtable.
    void** const second = SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred
        ? *reinterpret_cast<void***>(deferred.Get()) : nullptr;
    std::vector<void*> created;
    bool installed = InstallTable<0>(first, nullptr, created);
    if (installed && second && second != first) installed = InstallTable<1>(second, first, created);
    if (!installed)
        for (void* target : created) { MH_DisableHook(target); MH_RemoveHook(target); }
    return installed;
}

// ---- once per frame, on the presenting thread ----
void ReleaseFrameTargets()
{
    std::lock_guard lock(gMutex);
    gFrameLive.clear();
    gFirstRead.clear();
    for (StagingEntry& entry : gStaging) entry.used = false;
}

std::string CollectBurst(IDXGISwapChain* chain, ID3D11DeviceContext* context, uint64_t frame)
{
    // Targets the frame rendered that may never be read by a shader.
    std::vector<LiveTarget> live;
    {
        std::lock_guard lock(gMutex);
        for (const auto& item : gFrameLive) live.push_back(item.second);
    }
    for (const LiveTarget& target : live)
    {
        bool capture = target.kind == DumpKind::eDepth;
        if (!capture)
        {
            std::lock_guard lock(gMutex);
            capture = !gFirstRead.count(target.resource.Get());
        }
        if (capture) Capture(context, target.resource.Get(), target.format, target.kind, "present", -1);
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    if (SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer)
    {
        D3D11_TEXTURE2D_DESC desc{};
        backBuffer->GetDesc(&desc);
        const uint32_t id = IdOf(backBuffer.Get());
        gBackBuffer = backBuffer.Get();
        gBackBufferId = id;
        if (desc.SampleDesc.Count <= 1) Capture(context, backBuffer.Get(), desc.Format, DumpKind::eLuma, "present", -1);
        else
        {
            D3D11_TEXTURE2D_DESC resolved = desc;
            resolved.SampleDesc.Count = 1;
            resolved.SampleDesc.Quality = 0;
            resolved.BindFlags = 0;
            resolved.MiscFlags = 0;
            D3D11_TEXTURE2D_DESC current{};
            if (gResolve) gResolve->GetDesc(&current);
            if (!gResolve || current.Width != desc.Width || current.Height != desc.Height || current.Format != desc.Format)
            {
                gResolve.Reset();
                ComPtr<ID3D11Device> device;
                context->GetDevice(&device);
                if (FAILED(device->CreateTexture2D(&resolved, nullptr, &gResolve))) gResolve.Reset();
            }
            if (gResolve)
            {
                context->ResolveSubresource(gResolve.Get(), 0, backBuffer.Get(), 0, desc.Format);
                Capture(context, gResolve.Get(), desc.Format, DumpKind::eLuma, "present", -1, id);
            }
            else Skip(id, "msaa");
        }
    }

    std::vector<PendingDump> pending;
    std::vector<SkippedDump> skipped;
    {
        std::lock_guard lock(gMutex);
        pending.swap(gPending);
        skipped.swap(gSkipped);
    }
    std::string dumps;
    const auto separator = [&dumps] { if (!dumps.empty()) dumps += ','; };
    for (const PendingDump& dump : pending)
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(dump.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
        {
            skipped.push_back(SkippedDump{dump.id, "map"});
            continue;
        }
        const uint32_t decimation = census_policy::Decimation(dump.width);
        std::vector<uint8_t> pixels;
        uint32_t width = 0, height = 0;
        const bool decimated = census_policy::Decimate(dump.kind, static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch,
            dump.width, dump.height, dump.format, decimation, pixels, width, height);
        context->Unmap(dump.staging.Get(), 0);
        if (!decimated) { skipped.push_back(SkippedDump{dump.id, "format"}); continue; }
        char name[96]{};
        snprintf(name, sizeof(name), "b%04u-f%u-%s-r%u-%s.bin", gBurstNumber, gBurstIndex, census_policy::DumpKindName(dump.kind), dump.id, dump.when);
        gWriter->File(std::wstring(name, name + strlen(name)), census_policy::BuildDump(dump.kind, width, height, dump.width, dump.height,
            uint32_t(dump.format), decimation, dump.pass, frame, dump.id, pixels));
        separator();
        Append(dumps, "{\"file\":\"%s\",\"kind\":\"%s\",\"resource\":%u,\"when\":\"%s\",\"w\":%u,\"h\":%u,\"src_w\":%u,\"src_h\":%u,\"src_format\":%u,\"decimation\":%u,\"pass\":%d}",
            name, census_policy::DumpKindName(dump.kind), dump.id, dump.when, width, height, dump.width, dump.height, uint32_t(dump.format), decimation, dump.pass);
    }
    for (const SkippedDump& skip : skipped)
    {
        separator();
        Append(dumps, "{\"resource\":%u,\"skipped\":\"%s\"}", skip.id, skip.reason);
    }
    return dumps;
}

void WriteIdList(std::string& out, const std::vector<uint32_t>& ids)
{
    out += '[';
    for (size_t index = 0; index < ids.size(); ++index) Append(out, index ? ",%u" : "%u", ids[index]);
    out += ']';
}

void WritePairs(std::string& out, const std::vector<std::pair<uint32_t, uint32_t>>& pairs)
{
    out += '[';
    for (size_t index = 0; index < pairs.size(); ++index) Append(out, index ? ",[%u,%u]" : "[%u,%u]", pairs[index].first, pairs[index].second);
    out += ']';
}

void WriteTimeline(uint64_t frame, int burst, int burstIndex, const std::vector<Pass>& passes, uint32_t deferredLists)
{
    uint64_t draws = 0, dispatches = 0;
    std::unordered_set<uint32_t> referenced;
    const auto note = [&referenced](uint32_t id) { if (id) referenced.insert(id); };
    for (const Pass& pass : passes)
    {
        draws += pass.draws;
        dispatches += pass.dispatches;
        for (const uint32_t id : pass.rtv) note(id);
        note(pass.dsv);
        for (const auto& entry : pass.psrv) note(entry.second);
        for (const auto& entry : pass.csrv) note(entry.second);
        for (const uint32_t id : pass.uav) note(id);
        for (const Op& op : pass.ops) { note(op.destination); note(op.source); }
    }

    std::string out;
    out.reserve(4096 + passes.size() * 256);
    Append(out, "{\"type\":\"timeline\",\"frame\":%llu,\"burst\":%d,\"burst_index\":%d,\"draws\":%llu,\"dispatches\":%llu,\"deferred_lists\":%u,\"resources\":[",
        static_cast<unsigned long long>(frame), burst, burstIndex, static_cast<unsigned long long>(draws), static_cast<unsigned long long>(dispatches), deferredLists);

    std::vector<MatrixRecord> matrices;
    {
        std::lock_guard lock(gMutex);
        bool first = true;
        for (const uint32_t id : referenced)
        {
            const auto found = gTextures.find(id);
            if (found == gTextures.end()) continue;
            const TextureInfo& info = found->second;
            Append(out, "%s{\"id\":%u,\"w\":%u,\"h\":%u,\"format\":%u,\"samples\":%u,\"mips\":%u,\"bind\":%u,\"usage\":%u,\"backbuffer\":%s}",
                first ? "" : ",", id, info.width, info.height, info.format, info.samples, info.mips, info.bind, info.usage,
                id == gBackBufferId ? "true" : "false");
            first = false;
        }
        matrices.swap(gMatrices);
        gMatrixKeys.clear();
    }

    out += "],\"passes\":[";
    for (size_t index = 0; index < passes.size(); ++index)
    {
        const Pass& pass = passes[index];
        std::vector<uint32_t> targets;
        for (const uint32_t id : pass.rtv) if (id) targets.push_back(id);
        Append(out, "%s{\"i\":%zu,\"rtv\":", index ? "," : "", index);
        WriteIdList(out, targets);
        Append(out, ",\"dsv\":%d,\"draws\":%u,\"dispatches\":%u,\"indices\":%llu,\"vs\":%d,\"ps\":%d,\"cs\":%d,\"psrv\":",
            pass.dsv ? int(pass.dsv) : -1, pass.draws, pass.dispatches, static_cast<unsigned long long>(pass.indices), pass.vs, pass.ps, pass.cs);
        WritePairs(out, pass.psrv);
        out += ",\"csrv\":";
        WritePairs(out, pass.csrv);
        out += ",\"uav\":";
        WriteIdList(out, pass.uav);
        Append(out, ",\"fullscreen\":%s,\"deferred\":%s,\"ops\":[", pass.fullscreen && pass.draws ? "true" : "false", pass.deferred ? "true" : "false");
        for (size_t opIndex = 0; opIndex < pass.ops.size(); ++opIndex)
        {
            const Op& op = pass.ops[opIndex];
            Append(out, "%s{\"op\":\"%s\",\"dst\":%u", opIndex ? "," : "", op.kind, op.destination);
            if (op.source) Append(out, ",\"src\":%u", op.source);
            out += '}';
        }
        out += "]}";
    }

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

// Runs while nothing is being sampled, so the candidates can change without a lock against readers.
void UpdateCandidates(IDXGISwapChain* chain, const std::vector<Pass>& passes)
{
    DXGI_SWAP_CHAIN_DESC swapDesc{};
    if (FAILED(chain->GetDesc(&swapDesc))) return;
    const uint32_t outputWidth = swapDesc.BufferDesc.Width, outputHeight = swapDesc.BufferDesc.Height;

    std::unordered_map<void*, std::pair<uint32_t, uint32_t>> depthDraws;   // resource -> id, draws
    for (const Pass& pass : passes)
        if (pass.dsvResource)
        {
            auto& entry = depthDraws[pass.dsvResource];
            entry.first = pass.dsv;
            entry.second += pass.draws;
        }

    std::lock_guard lock(gMutex);
    const auto usable = [&](uint32_t id) {
        const auto found = gTextures.find(id);
        return found != gTextures.end() && census_policy::AspectMatches(found->second.width, found->second.height, outputWidth, outputHeight)
            && census_policy::LargeEnough(found->second.width, outputWidth);
    };
    void* best = nullptr;
    uint32_t bestId = 0, bestDraws = 0;
    for (const auto& item : depthDraws)
        if (item.second.second > bestDraws && usable(item.second.first))
        {
            best = item.first;
            bestId = item.second.first;
            bestDraws = item.second.second;
        }
    gMainDepth = best;
    gMainDepthId = bestId;
    gMainDepthDraws = bestDraws;

    gVelocity.fill(nullptr);
    gVelocityIds.fill(0);
    size_t count = 0;
    // Two-channel targets first, then the RGBA16F ones.
    for (const bool twoChannel : {true, false})
        for (const Pass& pass : passes)
            for (uint32_t slot = 0; slot < 8 && count < gVelocity.size(); ++slot)
            {
                void* const resource = pass.rtvResource[slot];
                if (!resource || census_policy::IsTwoChannelFormat(pass.rtvFormat[slot]) != twoChannel) continue;
                if (!census_policy::IsVelocityCandidate(pass.rtvFormat[slot], slot, pass.draws) || !usable(pass.rtv[slot])) continue;
                if (std::find(gVelocity.begin(), gVelocity.begin() + count, resource) != gVelocity.begin() + count) continue;
                gVelocity[count] = resource;
                gVelocityIds[count] = pass.rtv[slot];
                ++count;
            }
}

void FinishSample(IDXGISwapChain* chain, uint64_t frame)
{
    ID3D11DeviceContext* const context = gImmediate.load(std::memory_order_acquire);
    if (!context) return;
    std::vector<Pass> passes;
    {
        SrwExclusive guard(gImmediateState.lock);
        passes.swap(gImmediateState.passes);
    }
    uint32_t deferredLists = 0;
    {
        std::lock_guard lock(gMutex);
        deferredLists = gDeferredListsThisFrame;
        gDeferredListsThisFrame = 0;
        gLists.clear();
    }
    gDeferredTotal += deferredLists;
    ++gSampledFrames;

    const bool burst = gBurstThisFrame.exchange(false, std::memory_order_acq_rel);
    std::string dumps;
    if (burst) dumps = CollectBurst(chain, context, frame);
    else
    {
        ComPtr<ID3D11Texture2D> backBuffer;
        if (SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) gBackBufferId = IdOf(backBuffer.Get());
    }
    WriteTimeline(frame, burst ? int(gBurstNumber) : -1, burst ? int(gBurstIndex) : -1, passes, deferredLists);
    if (burst)
    {
        std::string line;
        Append(line, "{\"type\":\"burst\",\"burst\":%u,\"index\":%u,\"frame\":%llu,\"dumps\":[", gBurstNumber, gBurstIndex, static_cast<unsigned long long>(frame));
        line += dumps;
        line += "]}";
        gWriter->Line(std::move(line));
    }
    ReleaseFrameTargets();
    UpdateCandidates(chain, passes);
}

void WriteStats(uint64_t frame)
{
    const double now = Seconds();
    if (now - gStatsTime < 15.0) return;
    const uint64_t calls = gCalls.load(std::memory_order_relaxed);
    const uint64_t frames = frame - gStatsFrame;
    if (frames)
    {
        const double callsPerFrame = double(calls - gStatsCalls) / double(frames);
        uint32_t mainDepth = 0;
        std::array<uint32_t, census_policy::kMaxVelocityCandidates> velocity{};
        {
            std::lock_guard lock(gMutex);
            mainDepth = gMainDepthId;
            velocity = gVelocityIds;
        }
        std::string line;
        Append(line, "{\"type\":\"stats\",\"frame\":%llu,\"t\":%.3f,\"fps\":%.3f,\"hook_calls_per_frame\":%.1f,\"cost_us_per_frame\":%.3f,\"sampled_frames\":%llu,\"bursts\":%u,\"deferred_lists_per_frame\":%.3f,\"dropped_writes\":%llu,\"main_depth\":%u,\"velocity_candidates\":[",
            static_cast<unsigned long long>(frame), now - gAttachTime, double(frames) / (now - gStatsTime), callsPerFrame, callsPerFrame * gFastPathNs / 1000.0,
            static_cast<unsigned long long>(gSampledFrames), gBursts, gSampledFrames ? double(gDeferredTotal) / double(gSampledFrames) : 0.0,
            static_cast<unsigned long long>(gWriter->Dropped()), mainDepth);
        bool first = true;
        for (const uint32_t id : velocity)
            if (id) { Append(line, first ? "%u" : ",%u", id); first = false; }
        line += "]}";
        gWriter->Line(std::move(line));
        wchar_t text[200]{};
        swprintf_s(text, L"MFG_SCENEFEED census frame=%llu hook_calls_per_frame=%.0f sampled=%llu bursts=%u main_depth=%u draws=%u",
            static_cast<unsigned long long>(frame), callsPerFrame, static_cast<unsigned long long>(gSampledFrames), gBursts, mainDepth, gMainDepthDraws);
        Log(text);
    }
    gStatsTime = now;
    gStatsFrame = frame;
    gStatsCalls = calls;
}

void BeginSample(bool burst)
{
    ResetState(gImmediateState);
    AcquireSRWLockShared(&gContextsLock);
    for (const auto& item : gContexts) ResetState(*item.second);
    ReleaseSRWLockShared(&gContextsLock);
    {
        std::lock_guard lock(gMutex);
        gRefreshed.clear();
        gMatrices.clear();
        gMatrixKeys.clear();
        gLists.clear();
        gDeferredListsThisFrame = 0;
        gPending.clear();
        gSkipped.clear();
    }
    gScanBudget.store(kScanBytesPerFrame, std::memory_order_relaxed);
    gBurstThisFrame.store(burst, std::memory_order_release);
    gSampling.store(true, std::memory_order_release);
}

std::string WriteSession(IDXGISwapChain* chain, ID3D11Device* device)
{
    std::string adapterJson = "{}";
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)))
    {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc)))
        {
            adapterJson = AdapterJson(desc);
        }
    }

    DXGI_SWAP_CHAIN_DESC swapDesc{};
    chain->GetDesc(&swapDesc);
    ComPtr<ID3D11Texture2D> backBuffer;
    uint32_t backBufferId = 0;
    if (SUCCEEDED(chain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) backBufferId = IdOf(backBuffer.Get());
    gBackBufferId = backBufferId;

    std::string line = SessionPrefix("d3d11");
    line += ",\"adapter\":";
    line += adapterJson;
    Append(line, ",\"feature_level\":%u,\"device_flags\":%u,\"backbuffer\":{\"id\":%u,\"w\":%u,\"h\":%u,\"format\":%u,\"samples\":%u,\"buffers\":%u,\"swap_effect\":%u}}",
        unsigned(device->GetFeatureLevel()), device->GetCreationFlags(), backBufferId, swapDesc.BufferDesc.Width, swapDesc.BufferDesc.Height,
        unsigned(swapDesc.BufferDesc.Format), swapDesc.SampleDesc.Count, swapDesc.BufferCount, unsigned(swapDesc.SwapEffect));
    return line;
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
}

void Attach(IDXGISwapChain* chain, IUnknown* device) noexcept
try
{
    if (!Enabled() || !chain) return;
    std::lock_guard attach(gAttachMutex);
    if (gRefused) return;
    if (gChain.load(std::memory_order_acquire))
    {
        Log(L"MFG_SCENEFEED census: another DirectX 11 swap chain is already observed; this one is left alone");
        return;
    }

    std::wstring detail;
    if (AntiCheatRunning(detail))
    {
        gRefused = true;
        if (Writer* const writer = SharedWriter(nullptr))
            writer->Line("{\"type\":\"refused\",\"reason\":\"anti_cheat\",\"detail\":\"" + JsonEscape(Narrow(detail)) + "\"}");
        const std::wstring text = L"MFG_SCENEFEED census refused: anti-cheat is running (" + detail + L")";
        Log(text.c_str());
        return;
    }

    ComPtr<ID3D11Device> d3d;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&d3d))) || !d3d)
        if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&d3d))) || !d3d)
        {
            Log(L"MFG_SCENEFEED census: no ID3D11Device behind the swap chain");
            return;
        }
#if !defined(MFG_SCENEFEED_TESTING)
    // A ReShade-style wrapper's own context would hide the native function bodies from the hooks.
    ComPtr<ID3D11Device> unwrapped;
    if (single_overlay::native::Unwrap(d3d.Get(), unwrapped) && unwrapped) d3d = unwrapped;
#endif
    ComPtr<ID3D11DeviceContext> immediate;
    d3d->GetImmediateContext(&immediate);
    if (!immediate) return;

    gDevice.store(d3d.Get(), std::memory_order_release);
    gImmediate.store(immediate.Get(), std::memory_order_release);
    gImmediateState.ours = true;

    std::wstring failure;
    gWriter = SharedWriter(&failure);
    if (!gWriter)
    {
        gDevice.store(nullptr, std::memory_order_release);
        gImmediate.store(nullptr, std::memory_order_release);
        const std::wstring text = L"MFG_SCENEFEED census: can't create the output folder " + failure;
        Log(text.c_str());
        return;
    }
    gWriter->Line(WriteSession(chain, d3d.Get()));

    if (!gHooksInstalled)
    {
        gFastPathNs = MeasureFastPathNs();
        if (!InstallHooks(d3d.Get(), immediate.Get()))
        {
            gDevice.store(nullptr, std::memory_order_release);
            gImmediate.store(nullptr, std::memory_order_release);
            Log(L"MFG_SCENEFEED census: hooks could not be placed; nothing is observed");
            gRefused = true;
            return;
        }
        gHooksInstalled = true;
    }

    gSchedule = census_policy::Schedule{};
#if defined(MFG_SCENEFEED_TESTING)
    if (gForcedEnabled.load())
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

    const std::wstring text = L"MFG_SCENEFEED census attached, writing to " + gWriter->Folder();
    Log(text.c_str());
}
catch (...)
{
    gSampling.store(false, std::memory_order_release);
}

void Detach(IDXGISwapChain* chain) noexcept
try
{
    if (!chain || gChain.load(std::memory_order_acquire) != chain) return;
    std::lock_guard attach(gAttachMutex);
    gSampling.store(false, std::memory_order_release);
    gBurstThisFrame.store(false, std::memory_order_release);
    gChain.store(nullptr, std::memory_order_release);
    gDevice.store(nullptr, std::memory_order_release);
    gImmediate.store(nullptr, std::memory_order_release);
    gImmediateState.ours = false;
    AcquireSRWLockExclusive(&gContextsLock);
    for (auto& item : gContexts) gRetiredContexts.push_back(std::move(item.second));
    gContexts.clear();
    ReleaseSRWLockExclusive(&gContextsLock);
    {
        std::lock_guard lock(gMutex);
        gPending.clear();
        gSkipped.clear();
        gFrameLive.clear();
        gFirstRead.clear();
        gStaging.clear();
        gLists.clear();
        gMainDepth = nullptr;
        gMainDepthId = gMainDepthDraws = 0;
        gVelocity.fill(nullptr);
        gVelocityIds.fill(0);
    }
    gResolve.Reset();
    gBackBuffer = nullptr;
}
catch (...) {}

void BeforePresent(IDXGISwapChain* chain) noexcept
try
{
    if (!chain || chain != gChain.load(std::memory_order_acquire)) return;
    const uint64_t frame = ++gFrame;
    WriteStats(frame);
    if (!gSampling.load(std::memory_order_acquire)) return;
    gSampling.store(false, std::memory_order_release);
    InsideScope inside;
    FinishSample(chain, frame);
}
catch (...)
{
    gSampling.store(false, std::memory_order_release);
    gBurstThisFrame.store(false, std::memory_order_release);
}

void AfterPresent(IDXGISwapChain* chain) noexcept
try
{
    if (!chain || chain != gChain.load(std::memory_order_acquire) || gSampling.load(std::memory_order_acquire)) return;
    bool burst = false;
    if (gBurstFramesLeft)
    {
        --gBurstFramesLeft;
        ++gBurstIndex;
        burst = true;
    }
    else
    {
        uint32_t depthDraws = 0;
        {
            std::lock_guard lock(gMutex);
            depthDraws = gMainDepthDraws;
        }
        const double now = Seconds();
        if (gTimelines && depthDraws >= census_policy::kMinDepthDrawsForBurst && gBursts < gSchedule.maxBursts && now >= gNextBurst)
        {
            burst = true;
            gBurstNumber = gBursts++;
            gBurstIndex = 0;
            gBurstFramesLeft = census_policy::kBurstFrames - 1;
            gNextBurst = now + gSchedule.burstEverySeconds;
        }
    }
    const bool timeline = !burst && gFrame + 1 >= gNextTimeline && gTimelines < gSchedule.maxTimelines;
    if (!burst && !timeline) return;
    if (timeline)
    {
        ++gTimelines;
        gNextTimeline = gFrame + 1 + gSchedule.timelineEveryFrames;
    }
    BeginSample(burst);
}
catch (...)
{
    gSampling.store(false, std::memory_order_release);
}

#if defined(MFG_SCENEFEED_TESTING)
namespace testing
{
void Force(const Options& options) noexcept
{
    gForcedOptions = options;
    gForcedRoot = options.root;
    gForcedEnabled.store(true);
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
