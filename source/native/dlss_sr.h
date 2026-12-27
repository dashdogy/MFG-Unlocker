#pragma once

#include "dlss_memory.h"
#include "dlss_sr_policy.h"

#include <Windows.h>
#include <d3d12.h>
#include <nvsdk_ngx.h>

#include <cstddef>
#include <cstdint>

// DLSS Super Resolution and Ray Reconstruction detection and live preset
// switching on the NGX runtime D3D12, Vulkan and D3D11 routes (see dlss_sr_policy.h).
// ampere_backend's runtime-route Create/Evaluate/Release thunks call in here
// for SuperSampling and RayReconstruction features only.
namespace dlss_sr
{
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
    const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
// NVSDK_NGX_VULKAN_CreateFeature (VkCommandBuffer) and _CreateFeature1
// (VkDevice, VkCommandBuffer); the Vulkan handles stay opaque here.
using VkCreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(void*, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*,
    NVSDK_NGX_Handle**);
using VkCreate1Fn = NVSDK_NGX_Result(NVSDK_CONV*)(void*, void*, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*,
    NVSDK_NGX_Handle**);
// dlss11preset.1: NVSDK_NGX_D3D11_CreateFeature.
using D3D11CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, NVSDK_NGX_Feature,
    const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);

// A runtime route's D3D11 features are tracked under its index plus this: its D3D12 entries serve the scene feed in the
// same process.
inline constexpr size_t kD3D11Routes = 64;

// One route's Create entries on the game's own recording.
// D3D12 uses `d3d12` with an ID3D12GraphicsCommandList; Vulkan uses `vulkan`
// (CreateFeature) or `vulkan1` (CreateFeature1, with `device`) with a
// VkCommandBuffer; D3D11 uses `d3d11` with the game's ID3D11DeviceContext.
// `api` names the entry of a Create; for an Evaluate it names the API, and the
// re-create enters the entry the game's own Create used.
struct CreateCall
{
    CreateApi api = CreateApi::eD3D12;
    CreateFn d3d12 = nullptr;
    VkCreateFn vulkan = nullptr;
    VkCreate1Fn vulkan1 = nullptr;
    void* device = nullptr;
    void* command = nullptr;
    D3D11CreateFn d3d11 = nullptr;
    bool known = false;   // first.1: D3D12, and each evaluation of the feature will be in a dlss_memory::Scope
};
using LogCallback = void (*)(const wchar_t*);
// Installs the NvAPI DRS read hook for the game's D3D12 device (null on
// Vulkan, whose VkPhysicalDevice already selected the GPU); true once it is in place.
using DrsHookInstaller = bool (*)(ID3D12Device* device) noexcept;
using RuntimeEligibilityProbe = bool (*)() noexcept;

// SR: 0 = game/driver, 10..13 = presets J..M. RR: 0 = game/driver, 4..6 =
// presets D..F. Any other value selects 0.
void SetRequested(uint32_t preset) noexcept;
uint32_t Requested() noexcept;
void SetRequestedRr(uint32_t preset) noexcept;
uint32_t RequestedRr() noexcept;
uint32_t RequestedFor(Kind kind) noexcept;
// Reads the saved selections when NGX or a Create comes before the control
// worker published them. Called at most until SetRequested* runs, outside every lock.
using InitialSelectionLoader = uint32_t (*)() noexcept;
void SetInitialSelectionLoader(InitialSelectionLoader loader) noexcept;
void SetInitialRrSelectionLoader(InitialSelectionLoader loader) noexcept;
void SetLogCallback(LogCallback callback) noexcept;
void SetDrsHookInstaller(DrsHookInstaller installer) noexcept;
void SetRuntimeEligibilityProbe(RuntimeEligibilityProbe probe) noexcept;

// The providers read their DRS preset keys when NGX initializes them, so the
// read hook must be in place before NVSDK_NGX_D3D12_Init: call this from that
// boundary with the game's device (Creates call it again, for a later NGX
// initialization). Idempotent; outside every lock.
void PrepareForDevice(ID3D12Device* device) noexcept;
// The same before NVSDK_NGX_VULKAN_Init*, once the host's verified
// VkPhysicalDevice has selected the GPU family (the installer gets no device).
void PrepareForVulkan() noexcept;

// Any SR/RR feature or replaced handle is tracked (cheap, lock-free).
bool Active() noexcept;

constexpr bool Handles(NVSDK_NGX_Feature feature) noexcept
{
    return feature == NVSDK_NGX_Feature_SuperSampling || feature == NVSDK_NGX_Feature_RayReconstruction;
}

// A runtime-route Create of SR or RR through `call` (its entry and recording).
NVSDK_NGX_Result Create(size_t route, const CreateCall& call, NVSDK_NGX_Feature feature,
    const NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** output) noexcept;

// The handle a runtime-route Evaluate passes on: the game's own, or the
// feature of ours that replaced it. May re-create (with the route's own
// Create of the game's entry, on this Evaluate's command list or buffer) or
// release due replaced handles (with this API's own Release) first, on the
// calling render thread. Untracked handles come back unchanged.
// `ahead`: another preset may wait for TakePreset and Prepare after the call instead.
const NVSDK_NGX_Handle* Evaluate(size_t route, const CreateCall& create, ReleaseFn release,
    const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters, bool ahead = false) noexcept;

// The D3D12 forms of Create and Evaluate.
inline NVSDK_NGX_Result Create(size_t route, CreateFn original, ID3D12GraphicsCommandList* command,
    NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** output, bool known = false) noexcept
{
    CreateCall call{};
    call.d3d12 = original;
    call.command = command;
    call.known = known;
    return Create(route, call, feature, parameters, output);
}
inline const NVSDK_NGX_Handle* Evaluate(size_t route, CreateFn create, ReleaseFn release,
    ID3D12GraphicsCommandList* command, const NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* parameters, bool ahead = false) noexcept
{
    CreateCall call{};
    call.d3d12 = create;
    call.command = command;
    return Evaluate(route, call, release, handle, parameters, ahead);
}

// What a runtime-route SR or RR handle was created with. False: not one (another feature's, or never seen at Create).
bool KeysOf(size_t route, const NVSDK_NGX_Handle* handle, CreateKeys& keys) noexcept;

// dlssquality.2: the game's feature is evaluated at another render size from now on; the next Evaluate makes it for that
// size (Tracker::Reshape). D3D12 and Vulkan; before Evaluate, on its thread.
void Reshape(size_t route, const NVSDK_NGX_Handle* handle, uint32_t width, uint32_t height, int32_t quality) noexcept;

// dlssquality.6: a feature for another render size, made on a thread and a command queue of the mod's own while the one
// there is goes on; the Evaluate after Reshape to that size takes it without a Create. Measured with DLSS 310.9.16: DLSS
// serves one call at a time, so a frame's DLSS call waits while a Create runs; started right after such a call, 16 to 60
// ms of Create fit into the time between two of them. D3D12, one at a time. `parameters` is the game's object of this
// Evaluate (read only, before the function returns). `done` comes from the mod's thread, once, when this returned true.
using ParametersFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
struct PrepareCall
{
    CreateFn create = nullptr;
    ReleaseFn release = nullptr;
    ParametersFn allocate = nullptr;   // NVSDK_NGX_D3D12_AllocateParameters of the same runtime
    ID3D12GraphicsCommandList* command = nullptr;   // names the device
    dlss_memory::EvaluateFn evaluate = nullptr;     // router.2: for a feature that is to take over from another one
};
using PreparedFn = void (*)(size_t route, const NVSDK_NGX_Handle* handle, uint32_t width, uint32_t height, int32_t quality,
    bool ready) noexcept;
bool Prepare(size_t route, const PrepareCall& call, const NVSDK_NGX_Handle* handle, uint32_t width, uint32_t height,
    int32_t quality, const NVSDK_NGX_Parameter* parameters, PreparedFn done) noexcept;

// dlssquality.8: after an Evaluate with `ahead`: the size to Prepare a newly picked preset for. NotAhead when that could
// not be started. One is made at a time (Preparing).
bool TakePreset(size_t route, const NVSDK_NGX_Handle* handle, uint32_t& width, uint32_t& height, int32_t& quality) noexcept;
void NotAhead(size_t route, const NVSDK_NGX_Handle* handle) noexcept;
bool Preparing() noexcept;
// The picked preset is not the one of the feature that is evaluated yet.
bool PresetPending(size_t route, const NVSDK_NGX_Handle* handle) noexcept;

// dlssquality.7: gives the graphics memory of every size DLSS ever had back (Tracker::Purge) and goes on with one feature
// of this size. AfterEvaluate, on the game's command list after its DLSS call, has the GPU report that it is done with
// all of them; the next Evaluate waits for that, releases them and makes the new one. D3D12.
// reactive.1: `first`: before the coming Evaluate already, for a frame that no feature there takes. Marks has to have been called for
// the frame before; otherwise the size is changed as any other one.
void Purge(size_t route, const NVSDK_NGX_Handle* handle, uint32_t width, uint32_t height, int32_t quality, bool first = false) noexcept;
void Marks(size_t route, const NVSDK_NGX_Handle* handle) noexcept;
// calm.1: whether `target`, what Evaluate returned, has to start over in this call: nothing had evaluated it for a while. Once for every call.
bool StartsOver(size_t route, const NVSDK_NGX_Handle* target) noexcept;
// router.2: `target` took over in this call from the feature before it: it goes on, and must not be told to start over. Once.
bool HandedOver(const NVSDK_NGX_Handle* target) noexcept;
// Tells DLSS so for as long as this lives: its parameter is then what the game had set.
class Restart
{
public:
    Restart(const NVSDK_NGX_Parameter* parameters, bool wanted) noexcept;
    ~Restart();
    Restart(const Restart&) = delete;
    Restart& operator=(const Restart&) = delete;

private:
    const NVSDK_NGX_Parameter* parameters_ = nullptr;   // null: nothing to put back
    uint32_t value_ = 0;
    bool unsigned_ = false;
};
// calm.1: the feature made ahead for `handle`, for an evaluation of the frame there is before the one that is shown; null: none.
const NVSDK_NGX_Handle* Unseen(size_t route, const NVSDK_NGX_Handle* handle) noexcept;
// The game's own feature goes with the coming Evaluate, when another one has been in its place for a while (Tracker::DropNative).
void Trim(size_t route, const NVSDK_NGX_Handle* handle) noexcept;
// room.1: whether there is graphics memory for Ray Reconstruction's networks of other sizes, which make the next change quick. Without it the one before
// goes as soon as it has handed on. From any thread, about once a second.
void Keep(bool room) noexcept;
void AfterEvaluate(size_t route, const NVSDK_NGX_Handle* handle, ID3D12GraphicsCommandList* command) noexcept;
// The game's own feature is gone and its Release must not reach NVIDIA. Its Evaluate gets null when nothing is there.
bool NativeGone(size_t route, const NVSDK_NGX_Handle* handle) noexcept;

// NVIDIA's functions are not thread safe and leave the order to the caller (nvsdk_ngx.h). The game's own calls for SR
// and RR features hold this for their length; Prepare's Create runs while none does.
bool Tracked(size_t route, const NVSDK_NGX_Handle* handle) noexcept;
class GameCall
{
public:
    explicit GameCall(bool dlss) noexcept;
    ~GameCall();
    GameCall(const GameCall&) = delete;
    GameCall& operator=(const GameCall&) = delete;

private:
    const bool counted_;
};

// dlssquality.4: dlss_quality::Share handed the game this feature for a Create with `parameters`.
void Shared(size_t route, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters) noexcept;

// Around the game's own runtime-route Release: our replacements go first.
void BeforeRelease(size_t route, ReleaseFn release, NVSDK_NGX_Handle* handle) noexcept;
void AfterRelease(size_t route, NVSDK_NGX_Handle* handle, NVSDK_NGX_Result result) noexcept;

// NvAPI DRS_GetSetting filter for the SR and RR preset keys, after the driver
// answered. Acts only on reads made by an NGX feature provider (a module that
// exports NVSDK_NGX_GetSnippetVersion); returns the result the caller receives.
int32_t FilterDrsRead(uint32_t id, int32_t result, dlssg_preset::Setting* setting, bool writable,
    HMODULE caller) noexcept;

// One provider's DRS preset read per session: seen, the driver's (NVIDIA app)
// value, answered "not set" because a preset was selected, and whether that
// value fixes the preset while a verified runtime selector is unavailable.
struct DrsView
{
    bool observed = false;
    bool driverValueValid = false;
    uint32_t driverValue = 0;
    bool suppressed = false;
    bool fixedByDriver = false;
    bool overrideCached = false;
    uint64_t reads = 0;
    uint64_t suppressedReads = 0;
};

struct Snapshot
{
    uint32_t requested = 0;
    uint32_t requestedRr = 0;
    bool detected = false;
    bool rrDetected = false;
    bool running = false;
    bool rayReconstructionRunning = false;
    Counters counters{};
    FeatureView primary{};
    FeatureView rrPrimary{};
    DrsView sr{};
    DrsView rr{};
    // SR/RR preset key reads left alone because they came from no NGX provider
    // or the buffer was not owned.
    uint64_t drsNotProvider = 0;
    uint64_t drsNotWritable = 0;
    // Game Creates DLSS refused with our preset and accepted with the game's own.
    uint64_t createRetries = 0;
    // presetletter.1: the preset DLSS itself took for the feature that is evaluated, 1 (A) to 15 (O), whoever asked for
    // it; 0: its version does not tell.
    uint32_t presetInUse = 0;
    uint32_t rrPresetInUse = 0;
};
Snapshot Read() noexcept;

#if defined(MFG_DLSS_SR_TESTING)
namespace testing
{
using Clock = uint64_t (*)() noexcept;
void SetClock(Clock clock) noexcept;
using ProviderCheck = bool (*)(HMODULE) noexcept;
void SetProviderCheck(ProviderCheck check) noexcept;
void Reset() noexcept;
}
#endif
}
