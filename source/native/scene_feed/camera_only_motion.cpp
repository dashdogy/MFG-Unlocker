// SceneFeed Step 0, the camera-only motion proof switch (camera_only_motion.h).
#include "camera_only_motion.h"
#include "camera_only_policy.h"
#include "overlay_native.h"
#include "single_module.h"
#include "ui_host.h"
#include "scene_feed_dxbc/camera.h"
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <climits>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace scene_feed::camera_only
{
namespace
{
constexpr DXGI_FORMAT kOutputFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr uint32_t kOutputBytes = 4;
// The state our texture is left in at Present, and the one the rewritten tag declares.
constexpr D3D12_RESOURCE_STATES kTextureState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
    | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr UINT64 kGridBytes = kGridSamples * sizeof(CalibrationSample);
constexpr UINT kRootConstants = 36;
constexpr ULONGLONG kCounterIntervalMs = 15000;

constexpr uint32_t kModeCamera = 0; // camera-only vectors
constexpr uint32_t kModeGame = 1;   // the game's own vectors (its depth never reached this frame)
constexpr uint32_t kModeGrid = 2;   // the calibration grid only

struct ShaderConstants
{
    float clipToPrevClip[16];
    float encodeX, encodeY, uvScaleX, uvScaleY;
    uint32_t motionLeft, motionTop, motionWidth, motionHeight;
    uint32_t depthLeft, depthTop, depthWidth, depthHeight;
    uint32_t motionPitch, depthPitch, outputPitch, mode;
    uint32_t motionBytes, motionFloat32, reserved0, reserved1;
};
static_assert(sizeof(ShaderConstants) == kRootConstants * 4);
static_assert(sizeof(CalibrationSample) == 16);

// A tagged frame: everything recorded for it lives in one slot until its Present.
struct Slot
{
    ComPtr<ID3D12Resource> depth, motionIn, motionOut, grid, readback, texture;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    uint64_t fence{}; // our last submission on this slot
    uint32_t token{};
    uint32_t viewport{UINT32_MAX};
    bool depthCopied{}, motionCopied{}, replaced{}, readbackPending{};
    Area motionArea{}, depthArea{};
    FrameConstants constants{};
    int signX{}, signY{};
    const char* route{""};
};

struct ConstantsEntry
{
    bool valid{};
    bool used{};
    uint32_t token{};
    uint32_t viewport{UINT32_MAX};
    FrameConstants constants{};
};

// The legacy slSetTag's frame: the latest constants this thread delivered (Cyberpunk: constants, then tags, on one
// thread); else the previous token, since an engine may name the next frame before it tags the current one.
thread_local bool tConstantsSeen = false;
thread_local uint32_t tConstantsToken = 0;

void LogLine(const wchar_t* format, ...) noexcept
{
    wchar_t text[768];
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text, _countof(text), _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(text);
}

bool SameShape(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) noexcept
{
    return a.Width == b.Width && a.Height == b.Height && a.Format == b.Format;
}

// The first two components of the formats the shader reads.
bool MotionFormat(DXGI_FORMAT format, uint32_t& bytes, bool& float32) noexcept
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16_FLOAT: bytes = 4; float32 = false; return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: bytes = 8; float32 = false; return true;
    case DXGI_FORMAT_R32G32_FLOAT: bytes = 8; float32 = true; return true;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: bytes = 16; float32 = true; return true;
    default: return false;
    }
}

bool MakeBuffer(ID3D12Device* device, uint64_t bytes, D3D12_HEAP_TYPE heapType, bool unordered,
    D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) noexcept
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heapType;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = unordered ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)));
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = 0;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

// On the game's list: only a barrier to copy source and back, in the tag's own declared state, and the copy of
// subresource 0 (plane 0 of a depth-stencil format).
void CopyToBuffer(ID3D12GraphicsCommandList* list, ID3D12Resource* source, D3D12_RESOURCE_STATES state, ID3D12Resource* buffer,
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint) noexcept
{
    const bool transition = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
    D3D12_RESOURCE_BARRIER barrier = Transition(source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (transition)
        list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = buffer;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = source;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    list->CopyTextureRegion(&destination, 0, 0, 0, &from, nullptr);
    if (transition)
    {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
    }
}

// The game's command list, through Streamline's or ReShade's wrappers.
ComPtr<ID3D12GraphicsCommandList> NativeList(void* list) noexcept
{
    ComPtr<ID3D12GraphicsCommandList> native;
    if (list && !single_overlay::native::Unwrap(static_cast<IUnknown*>(list), native))
        native.Reset();
    return native;
}

// A usable volatile texture tag: its state is the state on the command list the tag came with.
bool TagUsable(const sl::ResourceTag& tag, const char*& reason) noexcept
{
    const sl::Resource* resource = tag.resource;
    if (!resource || !resource->native)
    {
        reason = "no_resource";
        return false;
    }
    if (tag.structType != sl::ResourceTag::s_structType || resource->structType != sl::Resource::s_structType
        || resource->type != sl::ResourceType::eTex2d)
    {
        reason = "tag_identity";
        return false;
    }
    if (resource->state == UINT_MAX)
    {
        reason = "no_resource_state";
        return false;
    }
    if (tag.lifecycle != sl::ResourceLifecycle::eOnlyValidNow && tag.lifecycle != sl::ResourceLifecycle::eValidUntilEvaluate)
    {
        // Streamline's rule: this state is the one at Present, not the one on the tag's command list.
        reason = "lifecycle_until_present";
        return false;
    }
    return true;
}

class Engine
{
public:
    void NoteQueue(IUnknown* queue) noexcept;
    void Constants(const sl::Constants& values, uint32_t token, uint32_t viewport) noexcept;
    const sl::ResourceTag* Rewrite(uint32_t viewport, bool framed, uint32_t token, const sl::ResourceTag* tags, uint32_t count,
        void* commandList, TagStorage& storage) noexcept;
    void Present() noexcept;

private:
    bool ResolveTokenLocked(bool framed, uint32_t token, uint32_t viewport, uint32_t& frame, const char*& route,
        const char*& reason) noexcept;
    ConstantsEntry* FindConstantsLocked(uint32_t token, uint32_t viewport) noexcept;
    bool PipelineLocked(const char*& reason) noexcept;
    bool PrepareLocked(const D3D12_RESOURCE_DESC& motion, const D3D12_RESOURCE_DESC& depth, const char*& reason) noexcept;
    Slot* AcquireLocked(uint32_t token, uint32_t viewport, const char* route, const char*& reason) noexcept;
    void HandleDepthLocked(const sl::ResourceTag& tag, ID3D12GraphicsCommandList* list, uint32_t token, uint32_t viewport,
        const char* route, const char*& reason) noexcept;
    Slot* HandleMotionLocked(const sl::ResourceTag& tag, ID3D12GraphicsCommandList* list, uint32_t token, uint32_t viewport,
        const char* route, const char*& reason) noexcept;
    void SubmitLocked(Slot& slot, uint32_t mode) noexcept;
    void DrainReadbacksLocked() noexcept;
    void LogFirstReplacedLocked(const Slot& slot) noexcept;
    void LogFitLocked() noexcept;
    void NoteReasonLocked(const char* reason) noexcept;
    void CountersLocked() noexcept;

    std::mutex mutex_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Fence> fence_;
    uint64_t fenceValue_{};
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> pipeline_;
    bool pipelineTried_{};
    std::atomic<bool> broken_{false};
    std::atomic<bool> queueNoted_{false};

    std::array<Slot, 4> slots_;
    // Resource sets replaced by a size or format change; released once the GPU is past them.
    std::vector<std::pair<uint64_t, std::array<Slot, 4>>> retired_;
    D3D12_RESOURCE_DESC motionDesc_{}, depthDesc_{}; // the shapes the slots were allocated for
    D3D12_RESOURCE_DESC seenDepth_{};                // the depth shape of the last depth tag
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT motionFootprint_{}, depthFootprint_{}, outputFootprint_{};
    uint32_t motionBytes_{};
    bool motionFloat32_{};
    bool prepared_{};
    uint32_t next_{};
    Slot* current_{}; // the frame being assembled: motion and depth arrive in separate calls, in either order

    std::array<ConstantsEntry, 8> constants_; // [token % 8]
    bool constantsSeen_{};
    uint32_t latestConstantsToken_{};
    uint32_t viewport_{UINT32_MAX}; // the viewport we follow: the first whose motion was processed

    SignCalibrator calibrator_;
    std::array<const char*, 32> reasons_{};
    size_t reasonCount_{};
    bool firstReplacedLogged_{};
    uint64_t replaced_{}, skipped_{}, calibrating_{}, passthrough_{};
    ULONGLONG nextCountersMs_{};
};

Engine* TheEngine() noexcept
{
    // Never destroyed: no GPU waits or COM releases at process exit.
    static Engine* const engine = new (std::nothrow) Engine();
    return engine;
}

ConstantsEntry* Engine::FindConstantsLocked(uint32_t token, uint32_t viewport) noexcept
{
    ConstantsEntry& entry = constants_[token % constants_.size()];
    return entry.valid && entry.token == token && entry.viewport == viewport ? &entry : nullptr;
}

void Engine::NoteReasonLocked(const char* reason) noexcept
{
    if (!reason)
        return;
    for (size_t index = 0; index < reasonCount_; ++index)
        if (!std::strcmp(reasons_[index], reason))
            return;
    if (reasonCount_ < reasons_.size())
        reasons_[reasonCount_++] = reason;
    LogLine(L"MFG_SCENEFEED camera_only skipped reason=%hs", reason);
}

void Engine::NoteQueue(IUnknown* queue) noexcept
{
    try
    {
        ComPtr<ID3D12CommandQueue> native;
        if (!single_overlay::native::Unwrap(queue, native) || !native)
        {
            ComPtr<IUnknown> unknown = queue;
            if (FAILED(unknown.As(&native)) || !native)
                return; // not a D3D12 queue: this switch stays out of D3D11 and Vulkan games
        }
        ComPtr<ID3D12Device> device;
        if (native->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT || FAILED(native->GetDevice(IID_PPV_ARGS(&device))) || !device)
            return;
        std::lock_guard lock(mutex_);
        if (device_ && device_.Get() != device.Get())
        {
            // A new device: nothing of ours carries over, so the game's tags stay the game's for this session.
            broken_ = true;
            NoteReasonLocked("device_changed");
            return;
        }
        if (!queue_)
            LogLine(L"MFG_SCENEFEED camera_only present_queue noted");
        device_ = device;
        queue_ = native;
        queueNoted_.store(true, std::memory_order_release);
    }
    catch (...) {}
}

void Engine::Constants(const sl::Constants& values, uint32_t token, uint32_t viewport) noexcept
{
    try
    {
        FrameConstants frame;
        for (uint32_t row = 0; row < 4; ++row)
        {
            const sl::float4& source = values.clipToPrevClip[row];
            frame.clipToPrevClip[row * 4 + 0] = source.x;
            frame.clipToPrevClip[row * 4 + 1] = source.y;
            frame.clipToPrevClip[row * 4 + 2] = source.z;
            frame.clipToPrevClip[row * 4 + 3] = source.w;
        }
        frame.mvecScaleX = values.mvecScale.x;
        frame.mvecScaleY = values.mvecScale.y;
        frame.reset = values.reset == sl::Boolean::eTrue;
        // As Streamline reads it: only an explicit false says the game's vectors leave the camera out.
        frame.cameraMotionIncluded = values.cameraMotionIncluded != sl::Boolean::eFalse;
        frame.motionVectors3D = values.motionVectors3D == sl::Boolean::eTrue;
        tConstantsSeen = true;
        tConstantsToken = token;

        std::lock_guard lock(mutex_);
        ConstantsEntry& entry = constants_[token % constants_.size()];
        entry.valid = true;
        entry.used = false;
        entry.token = token;
        entry.viewport = viewport;
        entry.constants = frame;
        if (!constantsSeen_ || token > latestConstantsToken_)
            latestConstantsToken_ = token;
        constantsSeen_ = true;
    }
    catch (...) {}
}

bool Engine::ResolveTokenLocked(bool framed, uint32_t token, uint32_t viewport, uint32_t& frame, const char*& route,
    const char*& reason) noexcept
{
    if (framed)
    {
        frame = token;
        route = "framed";
        return true;
    }
    if (tConstantsSeen && FindConstantsLocked(tConstantsToken, viewport))
    {
        frame = tConstantsToken;
        route = "same_thread";
        return true;
    }
    if (!constantsSeen_)
    {
        reason = "no_constants_yet";
        return false;
    }
    // The newest constants came from another thread, and so may name the next frame already (xess/standalone_policy.h
    // LegacyTagToken): the frame being tagged is the one before.
    if (latestConstantsToken_ && FindConstantsLocked(latestConstantsToken_ - 1, viewport))
    {
        frame = latestConstantsToken_ - 1;
        route = "previous_token";
        return true;
    }
    if (FindConstantsLocked(latestConstantsToken_, viewport))
    {
        frame = latestConstantsToken_;
        route = "latest_token";
        return true;
    }
    reason = "constants_missing";
    return false;
}

bool Engine::PipelineLocked(const char*& reason) noexcept
{
    if (pipeline_)
        return true;
    if (pipelineTried_)
    {
        reason = "pipeline_unavailable";
        return false;
    }
    pipelineTried_ = true;
    try
    {
        HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
        if (!d3d12)
            d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        const auto serialize = d3d12 ? reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")) : nullptr;
        if (!serialize)
        {
            reason = "root_serializer_unavailable";
            return false;
        }
        D3D12_ROOT_PARAMETER parameters[5]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[0].Constants = {0, 0, kRootConstants};
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        parameters[1].Descriptor = {0, 0};
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        parameters[2].Descriptor = {1, 0};
        parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        parameters[3].Descriptor = {0, 0};
        parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        parameters[4].Descriptor = {1, 0};
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 5;
        desc.pParameters = parameters;
        ComPtr<ID3DBlob> blob, messages;
        if (FAILED(serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &messages))
            || FAILED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_))))
        {
            reason = "root_signature";
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = root_.Get();
        pso.CS = dxbc::CameraCS;
        if (FAILED(device_->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline_))))
        {
            reason = "pipeline_state";
            return false;
        }
        if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
        {
            pipeline_.Reset();
            reason = "fence";
            return false;
        }
        return true;
    }
    catch (...)
    {
        pipeline_.Reset();
        reason = "pipeline_exception";
        return false;
    }
}

bool Engine::PrepareLocked(const D3D12_RESOURCE_DESC& motion, const D3D12_RESOURCE_DESC& depth, const char*& reason) noexcept
{
    if (prepared_ && SameShape(motion, motionDesc_) && SameShape(depth, depthDesc_))
        return true;
    if (current_ && current_->replaced)
    {
        reason = "frame_overlap"; // the previous frame's tag went out; its Present still reads the old resources
        return false;
    }
    if (motion.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || motion.SampleDesc.Count != 1 || !motion.Width || !motion.Height
        || motion.Width > 8192 || motion.Height > 8192)
    {
        reason = "motion_shape";
        return false;
    }
    uint32_t motionBytes = 0;
    bool motionFloat32 = false;
    if (!MotionFormat(motion.Format, motionBytes, motionFloat32))
    {
        reason = "motion_format";
        return false;
    }
    if (depth.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || depth.SampleDesc.Count != 1 || !depth.Width || !depth.Height
        || (depth.Format != DXGI_FORMAT_R32G8X24_TYPELESS && depth.Format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT
            && depth.Format != DXGI_FORMAT_R32_TYPELESS && depth.Format != DXGI_FORMAT_D32_FLOAT
            && depth.Format != DXGI_FORMAT_R32_FLOAT))
    {
        reason = "depth_shape";
        return false;
    }
    if (!PipelineLocked(reason))
    {
        broken_ = true;
        return false;
    }
    D3D12_RESOURCE_DESC output = motion;
    output.Alignment = 0;
    output.MipLevels = 1;
    output.DepthOrArraySize = 1;
    output.Format = kOutputFormat;
    output.SampleDesc = {1, 0};
    output.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    output.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT motionFootprint{}, depthFootprint{}, outputFootprint{};
    UINT64 motionTotal{}, depthTotal{}, outputTotal{};
    device_->GetCopyableFootprints(&motion, 0, 1, 0, &motionFootprint, nullptr, nullptr, &motionTotal);
    device_->GetCopyableFootprints(&depth, 0, 1, 0, &depthFootprint, nullptr, nullptr, &depthTotal);
    device_->GetCopyableFootprints(&output, 0, 1, 0, &outputFootprint, nullptr, nullptr, &outputTotal);
    // Plane 0 of every accepted depth format is 32-bit rows.
    if (!motionTotal || !depthTotal || !outputTotal || motionTotal > 512ull * 1024 * 1024 || depthTotal > 512ull * 1024 * 1024
        || outputTotal > 512ull * 1024 * 1024 || motionFootprint.Footprint.RowPitch < motion.Width * motionBytes
        || depthFootprint.Footprint.RowPitch < depth.Width * 4 || outputFootprint.Footprint.RowPitch < motion.Width * kOutputBytes)
    {
        reason = "footprint";
        return false;
    }
    std::array<Slot, 4> fresh;
    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    for (Slot& slot : fresh)
    {
        if (!MakeBuffer(device_.Get(), depthTotal, D3D12_HEAP_TYPE_DEFAULT, false, D3D12_RESOURCE_STATE_COMMON, slot.depth)
            || !MakeBuffer(device_.Get(), motionTotal, D3D12_HEAP_TYPE_DEFAULT, false, D3D12_RESOURCE_STATE_COMMON, slot.motionIn)
            || !MakeBuffer(device_.Get(), outputTotal, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON, slot.motionOut)
            || !MakeBuffer(device_.Get(), kGridBytes, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON, slot.grid)
            || !MakeBuffer(device_.Get(), kGridBytes, D3D12_HEAP_TYPE_READBACK, false, D3D12_RESOURCE_STATE_COPY_DEST, slot.readback)
            || FAILED(device_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &output, kTextureState, nullptr,
                IID_PPV_ARGS(&slot.texture)))
            || FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator)))
            || FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
                IID_PPV_ARGS(&slot.list)))
            || FAILED(slot.list->Close()))
        {
            broken_ = true;
            reason = "allocation";
            return false;
        }
    }
    if (prepared_)
        retired_.emplace_back(fenceValue_, std::move(slots_));
    slots_ = std::move(fresh);
    motionDesc_ = motion;
    depthDesc_ = depth;
    motionFootprint_ = motionFootprint;
    depthFootprint_ = depthFootprint;
    outputFootprint_ = outputFootprint;
    motionBytes_ = motionBytes;
    motionFloat32_ = motionFloat32;
    prepared_ = true;
    current_ = nullptr;
    next_ = 0;
    return true;
}

Slot* Engine::AcquireLocked(uint32_t token, uint32_t viewport, const char* route, const char*& reason) noexcept
{
    if (current_ && current_->token == token && current_->viewport == viewport)
        return current_;
    if (current_ && current_->replaced)
    {
        reason = "frame_overlap"; // a new frame before the Present of one whose tag already went out
        return nullptr;
    }
    current_ = nullptr; // an unfinished frame that was never committed (calibration, or depth only) is dropped
    ConstantsEntry* entry = FindConstantsLocked(token, viewport);
    if (!entry)
    {
        reason = "constants_missing";
        return nullptr;
    }
    if (entry->used)
    {
        reason = "constants_reused"; // the game sent no new constants for this frame
        return nullptr;
    }
    if (const char* rejected = ConstantsRejection(entry->constants))
    {
        reason = rejected;
        return nullptr;
    }
    Slot& slot = slots_[next_ % slots_.size()];
    if (fence_->GetCompletedValue() < slot.fence)
    {
        reason = "slot_busy";
        return nullptr;
    }
    if (slot.readbackPending)
        DrainReadbacksLocked(); // its grid is complete: taken before the slot is reused
    entry->used = true;
    slot.token = token;
    slot.viewport = viewport;
    slot.depthCopied = false;
    slot.motionCopied = false;
    slot.replaced = false;
    slot.readbackPending = false;
    slot.constants = entry->constants;
    slot.signX = slot.signY = 0;
    slot.motionArea = {};
    slot.depthArea = {};
    slot.route = route;
    ++next_;
    current_ = &slot;
    return current_;
}

void Engine::HandleDepthLocked(const sl::ResourceTag& tag, ID3D12GraphicsCommandList* list, uint32_t token, uint32_t viewport,
    const char* route, const char*& reason) noexcept
{
    if (!TagUsable(tag, reason))
        return;
    auto* resource = static_cast<ID3D12Resource*>(tag.resource->native);
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    seenDepth_ = desc; // the motion tag (re)prepares with it
    if (!prepared_ || !SameShape(desc, depthDesc_))
        return;
    Slot* slot = AcquireLocked(token, viewport, route, reason);
    if (!slot)
        return;
    const Area area = ResolveExtent(tag.extent.left, tag.extent.top, tag.extent.width, tag.extent.height,
        static_cast<uint32_t>(desc.Width), desc.Height);
    if (!area.width || !area.height)
    {
        reason = "depth_extent";
        return;
    }
    CopyToBuffer(list, resource, static_cast<D3D12_RESOURCE_STATES>(tag.resource->state), slot->depth.Get(), depthFootprint_);
    slot->depthCopied = true;
    slot->depthArea = area;
}

Slot* Engine::HandleMotionLocked(const sl::ResourceTag& tag, ID3D12GraphicsCommandList* list, uint32_t token, uint32_t viewport,
    const char* route, const char*& reason) noexcept
{
    const FitState fit = calibrator_.State();
    if (fit == FitState::eFailed)
    {
        reason = "calibration_failed";
        return nullptr;
    }
    if (!TagUsable(tag, reason))
        return nullptr;
    auto* resource = static_cast<ID3D12Resource*>(tag.resource->native);
    ComPtr<ID3D12Device> resourceDevice;
    if (FAILED(resource->GetDevice(IID_PPV_ARGS(&resourceDevice))) || resourceDevice.Get() != device_.Get())
    {
        reason = "device_mismatch";
        return nullptr;
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (!seenDepth_.Width)
    {
        reason = "no_depth_seen_yet"; // motion arrives before depth: the shape is known from the next frame on
        return nullptr;
    }
    if (!PrepareLocked(desc, seenDepth_, reason))
        return nullptr;
    Slot* slot = AcquireLocked(token, viewport, route, reason);
    if (!slot)
        return nullptr;
    if (slot->motionCopied)
    {
        if (slot->replaced)
            return slot; // the same frame tagged twice: forward our texture again
        reason = "duplicate_motion_tag";
        return nullptr;
    }
    const Area area = ResolveExtent(tag.extent.left, tag.extent.top, tag.extent.width, tag.extent.height,
        static_cast<uint32_t>(desc.Width), desc.Height);
    if (!area.width || !area.height)
    {
        reason = "motion_extent";
        return nullptr;
    }
    CopyToBuffer(list, resource, static_cast<D3D12_RESOURCE_STATES>(tag.resource->state), slot->motionIn.Get(), motionFootprint_);
    slot->motionCopied = true;
    slot->motionArea = area;
    if (fit != FitState::eLocked)
    {
        ++calibrating_;
        return nullptr; // the game's tag goes on; this frame only feeds the calibration grid
    }
    slot->signX = calibrator_.X().sign;
    slot->signY = calibrator_.Y().sign;
    slot->replaced = true;
    return slot;
}

const sl::ResourceTag* Engine::Rewrite(uint32_t viewport, bool framed, uint32_t token, const sl::ResourceTag* tags, uint32_t count,
    void* commandList, TagStorage& storage) noexcept
{
    const sl::ResourceTag* depthTag = nullptr;
    const sl::ResourceTag* motionTag = nullptr;
    uint32_t motionIndex = 0;
    for (uint32_t index = 0; index < count; ++index)
    {
        const sl::ResourceTag& tag = tags[index];
        if (!tag.resource || !tag.resource->native)
            continue; // a null tag clears a buffer
        if (tag.type == sl::kBufferTypeDepth && !depthTag)
            depthTag = &tag;
        else if (tag.type == sl::kBufferTypeMotionVectors && !motionTag)
        {
            motionTag = &tag;
            motionIndex = index;
        }
    }
    if (!depthTag && !motionTag)
        return tags;

    try
    {
        // Outside the lock (unwrapping queries the module the list's vtable lives in), and only once a D3D12 chain
        // named a queue: in a D3D11 or Vulkan game the list is not a D3D12 object.
        ComPtr<ID3D12GraphicsCommandList> list;
        if (queueNoted_.load(std::memory_order_acquire))
            list = NativeList(commandList);
        std::lock_guard lock(mutex_);
        const char* reason = nullptr;
        const auto skip = [&](const char* why) {
            if (why)
                NoteReasonLocked(why);
            if (motionTag)
                ++skipped_;
            return tags;
        };
        if (broken_.load(std::memory_order_relaxed))
            return skip("broken");
        if (!queue_)
            return skip("no_present_queue");
        if (viewport_ != UINT32_MAX && viewport != viewport_)
            return tags; // another viewport (a secondary view): untouched
        uint32_t frame = 0;
        const char* route = "";
        if (!ResolveTokenLocked(framed, token, viewport, frame, route, reason))
            return skip(reason);
        if (!list)
            return skip(commandList ? "command_list_unwrap" : "no_command_list");
        if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
            return skip("command_list_type");

        if (depthTag)
        {
            reason = nullptr;
            HandleDepthLocked(*depthTag, list.Get(), frame, viewport, route, reason);
            NoteReasonLocked(reason); // a miss here shows at Present as a frame without depth
        }
        if (!motionTag)
            return tags;
        reason = nullptr;
        Slot* slot = HandleMotionLocked(*motionTag, list.Get(), frame, viewport, route, reason);
        if (viewport_ == UINT32_MAX && current_ && current_->viewport == viewport && current_->motionCopied)
            viewport_ = viewport; // the viewport we follow from here on
        if (!slot)
            return reason ? skip(reason) : tags; // no reason: a calibration frame, forwarded as it should be
        storage.tags.assign(tags, tags + count);
        storage.motion.type = sl::ResourceType::eTex2d;
        storage.motion.native = slot->texture.Get();
        storage.motion.state = static_cast<uint32_t>(kTextureState);
        storage.motion.flags = 0;
        sl::ResourceTag& rewritten = storage.tags[motionIndex];
        rewritten.resource = &storage.motion;
        rewritten.lifecycle = sl::ResourceLifecycle::eValidUntilPresent;
        // The game's chained precision info, if any, describes its own encoding, not ours.
        rewritten.next = nullptr;
        return storage.tags.data();
    }
    catch (...)
    {
        return tags;
    }
}

void Engine::SubmitLocked(Slot& slot, uint32_t mode) noexcept
{
    const auto fail = [&](const char* reason) {
        broken_ = true;
        NoteReasonLocked(reason);
    };
    if (FAILED(slot.allocator->Reset()) || FAILED(slot.list->Reset(slot.allocator.Get(), pipeline_.Get())))
        return fail("list_reset");
    ID3D12GraphicsCommandList* list = slot.list.Get();
    const D3D12_RESOURCE_BARRIER begin[4]{
        Transition(slot.depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        Transition(slot.motionIn.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        Transition(slot.motionOut.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        Transition(slot.grid.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    list->ResourceBarrier(4, begin);

    ShaderConstants constants{};
    std::memcpy(constants.clipToPrevClip, slot.constants.clipToPrevClip, sizeof(constants.clipToPrevClip));
    constants.encodeX = EncodeMotion(1.0f, slot.signX ? slot.signX : 1, slot.constants.mvecScaleX);
    constants.encodeY = EncodeMotion(1.0f, slot.signY ? slot.signY : 1, slot.constants.mvecScaleY);
    constants.uvScaleX = slot.constants.mvecScaleX;
    constants.uvScaleY = slot.constants.mvecScaleY;
    constants.motionLeft = slot.motionArea.left;
    constants.motionTop = slot.motionArea.top;
    constants.motionWidth = slot.motionArea.width;
    constants.motionHeight = slot.motionArea.height;
    // A frame without depth is only ever the game's mode, which does not read it.
    constants.depthLeft = slot.depthCopied ? slot.depthArea.left : 0;
    constants.depthTop = slot.depthCopied ? slot.depthArea.top : 0;
    constants.depthWidth = slot.depthCopied ? slot.depthArea.width : 1;
    constants.depthHeight = slot.depthCopied ? slot.depthArea.height : 1;
    constants.motionPitch = motionFootprint_.Footprint.RowPitch;
    constants.depthPitch = depthFootprint_.Footprint.RowPitch;
    constants.outputPitch = outputFootprint_.Footprint.RowPitch;
    constants.mode = mode;
    constants.motionBytes = motionBytes_;
    constants.motionFloat32 = motionFloat32_ ? 1 : 0;

    list->SetComputeRootSignature(root_.Get());
    list->SetComputeRoot32BitConstants(0, kRootConstants, &constants, 0);
    list->SetComputeRootShaderResourceView(1, slot.depth->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, slot.motionIn->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(3, slot.motionOut->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(4, slot.grid->GetGPUVirtualAddress());

    if (mode == kModeGrid)
    {
        list->Dispatch((kGridColumns + 7) / 8, (kGridRows + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER toCopy = Transition(slot.grid.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &toCopy);
        list->CopyBufferRegion(slot.readback.Get(), 0, slot.grid.Get(), 0, kGridBytes);
    }
    else
    {
        list->Dispatch((constants.motionWidth + 7) / 8, (constants.motionHeight + 7) / 8, 1);
        const D3D12_RESOURCE_BARRIER middle[2]{
            Transition(slot.motionOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
            Transition(slot.texture.Get(), kTextureState, D3D12_RESOURCE_STATE_COPY_DEST)};
        list->ResourceBarrier(2, middle);
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = slot.texture.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = slot.motionOut.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = outputFootprint_;
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        D3D12_RESOURCE_BARRIER end = Transition(slot.texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kTextureState);
        list->ResourceBarrier(1, &end);
    }
    if (FAILED(list->Close()))
        return fail("list_close");
    ID3D12CommandList* lists[] = {list};
    queue_->ExecuteCommandLists(1, lists);
    if (FAILED(queue_->Signal(fence_.Get(), ++fenceValue_)))
        return fail("signal");
    slot.fence = fenceValue_;
    slot.readbackPending = mode == kModeGrid;

    // Resource sets replaced by a size change go once the GPU is past them; the consumers read our textures after the
    // Present that follows, so 8 more submits is well past that.
    const uint64_t done = fence_->GetCompletedValue();
    std::erase_if(retired_, [&](const auto& entry) { return entry.first + 8 <= done; });
}

void Engine::DrainReadbacksLocked() noexcept
{
    if (!prepared_ || !fence_)
        return;
    const uint64_t done = fence_->GetCompletedValue();
    for (Slot& slot : slots_)
    {
        if (!slot.readbackPending || done < slot.fence)
            continue;
        slot.readbackPending = false;
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, static_cast<SIZE_T>(kGridBytes)};
        if (FAILED(slot.readback->Map(0, &readRange, &mapped)) || !mapped)
            continue;
        std::array<CalibrationSample, kGridSamples> samples;
        std::memcpy(samples.data(), mapped, static_cast<size_t>(kGridBytes));
        const D3D12_RANGE noWrite{0, 0};
        slot.readback->Unmap(0, &noWrite);

        const FitState before = calibrator_.State();
        const uint32_t windows = calibrator_.Windows();
        calibrator_.AddFrame(samples.data(), samples.size());
        if (calibrator_.State() == FitState::eLocked && before != FitState::eLocked)
            LogFitLocked();
        else if (calibrator_.Windows() != windows || (calibrator_.State() == FitState::eFailed && before != FitState::eFailed))
            LogFitLocked();
    }
}

void Engine::LogFitLocked() noexcept
{
    if (calibrator_.State() == FitState::eLocked)
    {
        LogLine(L"MFG_SCENEFEED camera_only_fit sign_x=%d sign_y=%d slope_x=%.4f slope_y=%.4f samples=%llu frames=%u agreement_x=%.3f agreement_y=%.3f",
            calibrator_.X().sign, calibrator_.Y().sign, static_cast<double>(calibrator_.X().slope),
            static_cast<double>(calibrator_.Y().slope), static_cast<unsigned long long>(calibrator_.Samples()), calibrator_.Frames(),
            static_cast<double>(calibrator_.X().agreement), static_cast<double>(calibrator_.Y().agreement));
        return;
    }
    LogLine(L"MFG_SCENEFEED camera_only_fit refused state=%hs reason=%hs window=%u slope_x=%.4f slope_y=%.4f agreement_x=%.3f agreement_y=%.3f",
        FitStateName(calibrator_.State()), calibrator_.Reason(), calibrator_.Windows(), static_cast<double>(calibrator_.X().slope),
        static_cast<double>(calibrator_.Y().slope), static_cast<double>(calibrator_.X().agreement),
        static_cast<double>(calibrator_.Y().agreement));
}

void Engine::LogFirstReplacedLocked(const Slot& slot) noexcept
{
    if (firstReplacedLogged_)
        return;
    firstReplacedLogged_ = true;
    LogLine(L"MFG_SCENEFEED camera_only first_replaced token=%u route=%hs motion=%llux%u format=%u extent=%u,%u %ux%u "
            L"depth=%llux%u format=%u extent=%u,%u %ux%u output=%llux%u format=%u mvecScale=%g,%g sign=%d,%d",
        slot.token, slot.route, motionDesc_.Width, motionDesc_.Height, static_cast<uint32_t>(motionDesc_.Format),
        slot.motionArea.left, slot.motionArea.top, slot.motionArea.width, slot.motionArea.height,
        depthDesc_.Width, depthDesc_.Height, static_cast<uint32_t>(depthDesc_.Format),
        slot.depthArea.left, slot.depthArea.top, slot.depthArea.width, slot.depthArea.height,
        motionDesc_.Width, motionDesc_.Height, static_cast<uint32_t>(kOutputFormat),
        static_cast<double>(slot.constants.mvecScaleX), static_cast<double>(slot.constants.mvecScaleY), slot.signX, slot.signY);
}

void Engine::CountersLocked() noexcept
{
    const ULONGLONG now = GetTickCount64();
    if (!nextCountersMs_)
        nextCountersMs_ = now + kCounterIntervalMs;
    if (now < nextCountersMs_)
        return;
    nextCountersMs_ = now + kCounterIntervalMs;
    LogLine(L"MFG_SCENEFEED camera_only counters replaced=%llu skipped=%llu calibrating=%llu game_vectors=%llu fit=%hs frames=%u reason=%hs",
        static_cast<unsigned long long>(replaced_), static_cast<unsigned long long>(skipped_),
        static_cast<unsigned long long>(calibrating_), static_cast<unsigned long long>(passthrough_),
        FitStateName(calibrator_.State()), calibrator_.Frames(), calibrator_.Reason());
}

void Engine::Present() noexcept
{
    try
    {
        std::lock_guard lock(mutex_);
        DrainReadbacksLocked();
        CountersLocked();
        if (broken_.load(std::memory_order_relaxed) || !current_)
        {
            current_ = nullptr;
            return;
        }
        Slot& slot = *current_;
        current_ = nullptr;
        uint32_t mode = kModeGrid;
        if (slot.replaced)
        {
            if (slot.depthCopied)
                mode = kModeCamera;
            else
            {
                // Committed at the motion tag, but this frame's depth never came (camera_only_motion.h).
                mode = kModeGame;
                ++skipped_;
                ++passthrough_;
                NoteReasonLocked("no_depth_for_frame");
            }
        }
        else if (!slot.motionCopied || !slot.depthCopied || calibrator_.State() != FitState::eCollecting)
            return;
        SubmitLocked(slot, mode);
        if (mode == kModeCamera && !broken_.load(std::memory_order_relaxed))
        {
            ++replaced_;
            LogFirstReplacedLocked(slot);
        }
    }
    catch (...)
    {
        broken_ = true;
    }
}
}

bool Enabled() noexcept
{
    static const bool enabled = [] {
        try
        {
            wchar_t value[8]{};
            const DWORD length = GetEnvironmentVariableW(L"RTXMFG_SCENEFEED_CAMERA_ONLY", value, 8);
            bool on = length == 1 && value[0] == L'1';
            if (!on)
            {
                enum class Setting { eOff, eOn, eInvalid, eMissing };
                const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
                on = standalone_ui::ReadOnOff(L"SceneFeed", L"CameraOnlyMotion", path.c_str(), Setting::eMissing) == Setting::eOn;
            }
            if (on)
                single_module::Log(L"MFG_SCENEFEED camera_only enabled");
            return on;
        }
        catch (...)
        {
            return false;
        }
    }();
    return enabled;
}

void NotePresentQueue(IUnknown* queue) noexcept
{
    if (!queue || !Enabled())
        return;
    if (Engine* engine = TheEngine())
        engine->NoteQueue(queue);
}

void BeforePresent() noexcept
{
    if (!Enabled())
        return;
    if (Engine* engine = TheEngine())
        engine->Present();
}

void OnConstants(const sl::Constants& values, uint32_t token, uint32_t viewport) noexcept
{
    if (!Enabled())
        return;
    if (Engine* engine = TheEngine())
        engine->Constants(values, token, viewport);
}

const sl::ResourceTag* RewriteTags(uint32_t viewport, bool framed, uint32_t token, const sl::ResourceTag* tags, uint32_t count,
    sl::CommandBuffer* commandList, TagStorage& storage) noexcept
{
    if (!Enabled() || !tags || !count || count > 1024)
        return tags;
    Engine* engine = TheEngine();
    return engine ? engine->Rewrite(viewport, framed, token, tags, count, commandList, storage) : tags;
}
}
