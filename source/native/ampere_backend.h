#pragma once
#include "ampere_gpu.h"
#include "entry_detour.h"
#include "ampere_diagnostics.h"
#include "fg_lifetime_tracker.h"
#include "gpu_pass_timer.h"

namespace ampere_backend
{
using LogCallback = ampere_gpu::LogCallback;
enum class FeatureLifetimePhase : uint32_t
{
    eCreated = 1,
    eReleased = 2,
};
struct FeatureLifetimeEvent
{
    FeatureLifetimePhase phase{};
    uintptr_t handle = 0;
    uint64_t lifetime = 0;
    uintptr_t runtime = 0;
    uint64_t runtimeGeneration = 0;
    uintptr_t provider = 0;
    uint64_t providerGeneration = 0;
    uintptr_t wrapper = 0;
    uint64_t wrapperGeneration = 0;
    uint64_t publication = 0;
    uint64_t adapterLuid = 0;
    uint32_t generatedFrameCapacity = 0;
    // Token supplied by the exact pre-Create callback and retained with the
    // successful feature. It is never sampled later during event delivery.
    uint64_t createAttemptToken = 0;
    // GraphicsApi of the NGX entries that created the feature.
    uint32_t api = 0;
};
// The NGX entry family an RTX 30 feature was created through. One process uses
// one family; its runtime and provider Create entries must stay current.
enum class GraphicsApi : uint32_t { eNone = 0, eD3D12 = 1, eVulkan = 2 };
using FeatureLifetimeCallback = void(*)(const FeatureLifetimeEvent&) noexcept;
using PreparationBoundaryResolver = ampere_gpu::PreparationBoundary(*)(HMODULE, uint64_t) noexcept;
void SetPreparationBoundaryResolver(PreparationBoundaryResolver) noexcept;
void SetLogCallback(LogCallback) noexcept;
// Notifications are immutable snapshots queued in native mutation order and
// delivered by the calling threads after gCalls is released. A release can
// therefore be nested inside an outer Streamline free call without reordering
// Created/Released delivery or requiring a permanent dispatch worker.
void SetFeatureLifetimeCallback(FeatureLifetimeCallback) noexcept;
// Valid only for the current thread's in-progress FG Create callback.
void SetCurrentFeatureCreateAttemptToken(uint64_t token) noexcept;
enum class FeatureCreatePendingState : uint8_t { eNone, eCurrent, eReadBusy, eInvalid };
// Read-only and nonblocking. Busy defers control until a later snapshot; it
// never certifies a feature. None still requires all retained-feature checks.
FeatureCreatePendingState FeatureCreatePendingStatus(uint64_t token) noexcept;
bool FeatureCreatePendingCurrent(uint64_t token) noexcept;
// Frame-generation feature lifetime on the NGX runtime D3D12 route, RTX 40 and
// RTX 30 (live preset switching), and its Vulkan route (RTX 20-50). A live
// feature keeps the preset it was created with, so a new selection may be
// latched only while no FG Create is in flight and no FG feature lives. The
// tracker is inexact for the process once a successful Create cannot be
// recorded or a provider FG Create runs outside a tracked runtime Create.
fg_lifetime::Snapshot ReadFrameGenerationLiveness() noexcept;
// Nonblocking: no FG Create in flight, no tracked live FG feature, tracker exact.
bool FrameGenerationQuiescent() noexcept;
// nvngxcap.1: OptiScaler holds a live FG feature that NVIDIA's runtime did not make: one of its Nvngx replacements
// (DLSS Enabler, Nukem's, FSR FG, a custom DLL) generates. False until OptiScaler's NGX exports are hooked.
bool AnotherGeneratorLive() noexcept;
// dlssquality.9: frame generation went off for another preset or to start anew, and was asked for again: the log gets how
// long it was away, step by step, with its first generated frame.
void GenerationOff() noexcept;
void GenerationOn() noexcept;
// dlssquality.9: the GPU time of the game's DLSS and DLSS-G calls (D3D12, RTX 40 and 50), since the last call.
void TimeGpuPasses(bool on) noexcept;
gpu_pass_timer::Totals TakeGpuPasses() noexcept;
bool ObserveD3D12Device(void*) noexcept;
// RTX 30 Vulkan hosts: the VkPhysicalDevice selects and verifies the adapter
// (CUDA LUID and compute capability 8.6, as for a D3D12 device). The VkDevice
// the host created on it is the identity NVSDK_NGX_VULKAN_CreateFeature1 must
// carry; a startup observation replaces it, an NGX Init only fills it.
bool ObserveVulkanPhysicalDevice(void*) noexcept;
void ObserveVulkanDevice(void* device, bool startup) noexcept;
// The API whose device confirmed the adapter (eNone before any confirmation).
GraphicsApi DeviceApi() noexcept;
bool PatchProvider(HMODULE, const wchar_t*) noexcept;
bool AdapterVerified() noexcept;
bool Ready() noexcept;
uint32_t FailureCode() noexcept;
ampere_diagnostics::Snapshot Diagnostics() noexcept;
bool EarlyInitObserved() noexcept;
// A finished startup failed admission, or the boundary is fatal, so
// every FrameGeneration Create is refused (120) before the provider.
bool AdmissionUnavailable() noexcept;
uint64_t PresetQueries() noexcept;
// The prepared provider whose DLSS-G preset read (or legacy
// Create) this route recorded last; null before one. Prepared providers stay
// pinned for the process, so the status may read it after the feature ends.
HMODULE PresetProvider() noexcept;
// Current retained provider exposes only the legacy preset value 1. This is
// capability evidence; a real successful Create records the observed value.
bool LegacySinglePreset() noexcept;
uint64_t Evaluations() noexcept;
uint64_t Rejections() noexcept;
uint32_t NativeMaximumGeneratedFrames() noexcept;
uint32_t NativeMaximumReadResult() noexcept;
uint32_t StartupMaximumGeneratedFrames() noexcept;
uint32_t PresentationBuffers() noexcept;
uint32_t CertifiedMaximumGeneratedFrames() noexcept;
// Generated frames of the ring the last accepted Create certified on
// the active wrapper generation (0 = none yet). It caps what the game is offered.
uint32_t RingMaximumGeneratedFrames() noexcept;
// genswap30.1: XeFG can stand in for the translated program's frame generation feature behind the game's Streamline
// (xess/streamline_provider_policy.h TranslatedRoute): RTX 30/20, startup admission complete, a wrapper ring of 6x.
bool XefgStandInAvailable() noexcept;
// genswap30.1: the generated frames the wrapper's ring holds for XeFG's feature on RTX 30/20: what XeFG's last Create
// read, else the startup maximum (0 when neither is known, and on every other GPU).
uint32_t XefgRingMaximum() noexcept;
// xemfgcold.1: DLSS-G's fields in the capability parameters the NGX runtime's D3D12 entry last handed out (Streamline's
// sl.common asks for them before its plug-ins start; ngx_capability_policy.h says what each case means). Every GPU.
struct CapabilityEvidence
{
    uint32_t calls = 0;            // successful calls read
    bool readable = false;
    int32_t availableResult = 0;   // FrameGeneration.Available (NGX's runtime writes it)
    uint32_t available = 0;
    int32_t maximumResult = 0;     // DLSSG.MultiFrameCountMax (the DLSS-G provider writes it)
    uint32_t maximum = 0;
    int32_t modelResult = 0;       // DLSSG.ModelVersion (the provider writes it first)
    uint32_t model = 0;
    uint32_t refusedByMod = 0;     // calls the mod answered NotInitialized (its runtime entry was not current)
};
CapabilityEvidence ReadCapabilityEvidence() noexcept;
void ObserveActiveWrapper(HMODULE, uint64_t generation) noexcept;
int32_t LastCreateCount() noexcept;
uint64_t CreatedFeatures() noexcept;
uint64_t SubmittedBatches() noexcept;
uint64_t FailedBatches() noexcept;
uint64_t RecoveredBatches() noexcept;
uint64_t OutputReuseLatches() noexcept;

// All module work occurs on loader return or ordinary calls, never from the
// loader notification callback. Startup is serialized with feature creation.
void BeginStartup() noexcept;
void ObserveEarlyInit() noexcept;
void BeginInit() noexcept;
void EndInit() noexcept;
bool BeginNativePreparation() noexcept;
void EndNativePreparation() noexcept;
bool BeforeFirstFeatureCreate() noexcept;
void EndStartup(bool accepted) noexcept;
void ObserveModule(HMODULE, const wchar_t*, uint64_t generation,
    bool wrapper, bool provider, bool runtime) noexcept;
// slshutdown.2: before the host's slShutdown. Releases the loader references
// the backend holds on a Streamline DLSS-G wrapper (its layout and availability
// patch) and takes no new one; returns the references released.
size_t RetireWrapper(HMODULE) noexcept;
// After the host's slShutdown. stillMapped (kept loaded by another reference):
// the references come back. Otherwise the wrapper's routes forget the image.
void ReturnWrapper(HMODULE, bool stillMapped) noexcept;
bool InstallRoute(HMODULE, const wchar_t*, uint64_t generation, bool runtime,
    entry_detour::ForwardPreCall beforeCreate,
    entry_detour::ForwardPreCall beforeEvaluate) noexcept;
// nrouter.1: OptiScaler's own D3D12 NGX Create/Evaluate/Release exports (the caller identified the module as the
// OptiScaler host). DLSS 5 then runs on the game's DLSS calls into OptiScaler, after OptiScaler returns, so outside
// OptiScaler's upscaler timer; the runtime route under such a call skips it. Waits (installs nothing) until NVIDIA's
// D3D12 NGX runtime route is ours, whose entries DLSS 5 uses for its own feature.
enum class OptiScalerNgxRoute : uint8_t { eWaiting, eInstalled, eFailed };
OptiScalerNgxRoute InstallOptiScalerNgxRoute(HMODULE optiscaler) noexcept;

// One patcher-owned NGX Vulkan Create/Create1/Evaluate forwarding entry. For a
// runtime entry the rejected target becomes this route's thunk: the patcher's
// gate returns false on RTX 30 to divert there, and the thunk rejects every
// call (FeatureNotSupported, as `rejected`) when RTX 30 is not selected, except
// the RTX 40/50 calls DivertNativeVulkanCall armed.
// A provider entry keeps `rejected`; its RTX 30 half is VulkanProviderGate.
bool InstallVulkanEntry(HMODULE owner, uint64_t generation, bool runtime, entry_detour::Kind kind,
    void* target, entry_detour::ForwardPreCall preCall, entry_detour::ForwardGate gate, void* rejected,
    const entry_detour::InstallOptions& options, entry_detour::Handle* handle) noexcept;
// RTX 30 systems only (ampere_provider_arch::Armed): NVSDK_NGX_VULKAN_ReleaseFeature
// on the provider and runtime, and the runtime's Vulkan requirements and
// capability-parameter thunks. Returns whether every present export is covered.
// With RTX 40 or RTX 50 selected, the runtime's Vulkan
// Release only (native pass-through that records FG and SR/RR releases).
bool InstallVulkanRoute(HMODULE, const wchar_t*, uint64_t generation, bool runtime) noexcept;
// RTX 40/50: whether the patcher's gate should divert this runtime
// Vulkan Create/Create1 (FG, SR or RR) or Evaluate (while SR/RR is tracked) to
// its route's thunk instead of forwarding. That needs the route's own Vulkan
// Release, so every handle a diverted Create returns has its release recorded.
// True arms the thunk for this one call on this thread; a thunk entered without
// it keeps refusing (the entry's rejected target).
bool DivertNativeVulkanCall(entry_detour::Handle entry, bool create, uintptr_t feature) noexcept;
// GitHub issue 164: the entry is a Vulkan runtime Create/Create1/Evaluate of a game-local NGX intermediary (legacy
// sl.common 2.7.30 embeds NGX's exports), not of NVIDIA's installed runtime. On RTX 30 it forwards natively: the
// intermediary calls the driver's runtime, whose route admits the feature.
bool VulkanRuntimeIntermediary(entry_detour::Handle entry) noexcept;
// A provider-entry FG Create on RTX 40/50 (the Vulkan one, from the patcher's
// gate): outside a tracked runtime Create it makes the lifetime tracker inexact.
void ObserveProviderFrameGenerationCreate() noexcept;
// Logs, once per entry kind, an entry another hook's jump covers
// (entry_detour::Snapshot::overlaid) and the module that jump leads to.
void ReportOverlaidEntry(const entry_detour::Snapshot& state) noexcept;
// FG features created through the runtime's Vulkan entries are
// tracked: its Vulkan Release hook and one Create entry are current (RTX 30,
// RTX 40 and RTX 50). D3D12 needs no such check: its route hooks all three.
bool VulkanLifetimeCovered() noexcept;
// The provider half of an RTX 30 Vulkan Create/Create1/Evaluate, called by the
// patcher's gate only while RTX 30 is selected; the relay then runs the
// patcher's own pre-call. Admits only a call nested in a tracked runtime call.
bool WINAPI VulkanProviderGate(void*, uintptr_t, const void*, void*, uintptr_t, uintptr_t,
    entry_detour::Handle, const void* caller) noexcept;
// The provider's SM86 program is prepared and its Vulkan entries are current.
bool VulkanProviderPrepared(HMODULE) noexcept;
}
