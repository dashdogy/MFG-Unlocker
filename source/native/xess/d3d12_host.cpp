// XeMFG standalone on D3D12 (d3d12_host.h).
//
// Frame flow on a taken-over chain (XeFG's proxy, wrapped by the menu's proxy):
//  inputs   each source tags its depth and motion vectors on the game's own command list as they arrive, under the
//           frame's id: Streamline's tags with their lifecycle (valid only now: XeFG copies them on that list), an
//           upscaler's inputs just before the upscaler reads them (always copied). The frame's camera, jitter and
//           motion-vector scale go into its record (xess/standalone_policy.h).
//  present  the menu proxy's Present: the frame's constants, XeFG on or off for it, the frame count and its present
//           id go to XeFG, the XeLL markers the game did not send itself, then XeFG's proxy presents and generates.
//           After the present the host sleeps in XeLL for the next frame unless the game slept in Reflex.
#include "d3d12_host.h"
#include "host_xell_binding.h"
#include "streamline_provider.h"
#include "streamline_provider_policy.h"
#include "gpu_dispatch.h"
#include "standalone_policy.h"
#include "runtime_search.h"
#include "xemfg_dynamic.h"
#include "xemfg_window.h"
#include "sdk_pacing.h"
#include "xess_mod.h"
#include "single_module.h"
#include "optiscaler_host.h"
#include "ampere_backend.h"
#include "ampere_provider_arch.h"
#include "overlay_back_buffers.h"
#include "overlay_native.h"
#include "xemfg_host_common.h"
#include "frame_gen_target.h"
#include "module_list.h"
#include "live_move_policy.h"
#include "game_inputs/game_inputs.h"
#include "scene_feed/live_types.h"
#include "vulkan/vk_host.h"
#include <d3d12.h>
#include <xefg_swapchain.h>
#include <xefg_swapchain_d3d12.h>
#include <xell.h>
#include <xell_d3d12.h>
#include <sl.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <MinHook.h>
#include <psapi.h>
#include <wrl/client.h>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace xess_d3d12
{
namespace
{
using Microsoft::WRL::ComPtr;
using xemfg_standalone::Source;
using xemfg_host::Escape, xemfg_host::Narrow, xemfg_host::Log, xemfg_host::Now, xemfg_host::Milliseconds;

std::atomic<bool> gEnabled{false}, gBlockHudless{false};
std::atomic<uint32_t> gFrames{2};
// fgoff.1: the menu's XeMFG Off (frame count 1). XeFG stays disabled, as at Dynamic MFG's 1X, and gFrames keeps the
// last count for when it comes back.
std::atomic<bool> gOff{false};
// The game's DLSS Frame Generation request (Streamline SetOptions) and FSR frame generation switch (ffxConfigure).
std::atomic<bool> gDlssgSeen{false}, gGameFrameGeneration{false}, gFsrFrameGeneration{false};
// A chain the host declined while on (the game keeps it: its DLSS-G is not held then).
std::atomic<bool> gDeclinedWhileOn{false};
// Chains created before the switch was on (restart needed).
std::atomic<bool> gNativeBeforeOn{false};
// The last depth convention an input reported (XeFG's init flag for the next chain; reverse-Z until one did).
std::atomic<bool> gObservedInverted{true};
std::atomic<uint64_t> gBasePresents{0}, gInputFrames{0};
// The menu's FPS limit (presented frames per second; 0 off), applied as XeLL's minimum interval.
std::atomic<uint32_t> gFpsLimit{0};
thread_local bool tInsideHost = false;

// xemfglive.1 (d3d12_host.h WantedMove): the switch's generation, the move a resize was asked for (awaited until the
// deadline, 0 when none or done), ResizeBuffers seen on a proxy whose chain should move (the resize thread waits for
// one), whether Streamline's DLSS-G is applied On, and the generation whose resize was asked for.
std::atomic<uint32_t> gSwitchGeneration{0};
std::atomic<uint64_t> gMoveDeadlineMs{0};
std::atomic<uint64_t> gMoveAttempts{0};
std::atomic<bool> gDlssgApplied{false};
std::atomic<uint32_t> gResizeGeneration{0};
// A move whose new chain failed after the old one was released (the old kind was re-created): not tried again in that
// generation, so each later resize does not repeat it.
std::atomic<uint32_t> gMoveBlockedGeneration{UINT32_MAX};
// How long a move asked for counts as under way (the hold on the game's DLSS-G, the menu's "switching").
constexpr uint64_t kMoveWindowMs = 1500;
// xemfglive.5 / .6 (d3d12_host.h NativeChainReleased): DLSS-G was applied On in this process, it is retired until a
// restart (a native chain was released while its feature may still live: Streamline would create it a second time
// without the exact release the 6x unlock needs before a re-creation, which can hang the GPU), and its exact release
// is wanted (held Off without resource retention until ampere_backend::FrameGenerationQuiescent).
std::atomic<bool> gDlssgEverApplied{false}, gDlssgRetired{false}, gDlssgReleaseWanted{false};
// genswap.1 (d3d12_host.h BehindStreamline): the chains the host owns, the upscaler evaluations seen while the game
// never set DLSS-G options, and whether the route was found in charge since its last announced end.
std::atomic<uint32_t> gChainCount{0};
// All host chains share the very same retained XeLL device (EnsureXell).
// Only admission of another device after the old chains retire clears this.
std::atomic<HRESULT> gRemovedPresent{S_OK};
std::atomic<uint64_t> gUndrivenEvaluations{0};
std::atomic<bool> gBehindAnnounced{false};

// ---------------------------------------------------------------- runtime (the player's libxess_fg + libxell)
struct Runtime
{
    std::once_flag once;
    bool ready = false;
    std::string reason = "not_loaded";
    HMODULE fg = nullptr, ll = nullptr;
    std::wstring folder;
    xess_runtime_search::Result search;   // the folders searched and why the pair was not found
    xess_runtime_search::Outdated outdated; // oldruntime.1: the file short of exports and its version
#define MFG_XEFG_FUNCTIONS(X) \
    X(xefgSwapChainD3D12CreateContext) X(xefgSwapChainSetLatencyReduction) X(xefgSwapChainD3D12InitFromSwapChainDesc) \
    X(xefgSwapChainD3D12GetSwapChainPtr) X(xefgSwapChainSetNumInterpolatedFrames) X(xefgSwapChainSetEnabled) \
    X(xefgSwapChainD3D12TagFrameResource) X(xefgSwapChainTagFrameConstants) X(xefgSwapChainSetPresentId) \
    X(xefgSwapChainGetLastPresentStatus) X(xefgSwapChainDestroy) X(xefgSwapChainSetLoggingCallback)
#define MFG_XELL_FUNCTIONS(X) \
    X(xellD3D12CreateContext) X(xellSetSleepMode) X(xellSleep) X(xellAddMarkerData) X(xellDestroyContext)
#define MFG_FIELD(name) decltype(&::name) name = nullptr;
    MFG_XEFG_FUNCTIONS(MFG_FIELD)
    MFG_XELL_FUNCTIONS(MFG_FIELD)
#undef MFG_FIELD
};
Runtime gRuntime;
std::atomic<bool> gRuntimeTried{false}, gRuntimeFailed{false};

// Never bundled: the pair comes from the player's install. It passes the XeFG route's discovery and instruction
// layout checks (xess_mod::AdoptVulkanHostPair, shared with the Vulkan host) before a single export is called.
Runtime& LoadRuntime()
{
    std::call_once(gRuntime.once, [] {
        Runtime& rt = gRuntime;
        xess_runtime_search::Bases bases;
        try {
            // The RTXMFG-XeSS folders first: a game's own (older) copy beside it stays the game's (runtime_search.h).
            bases = xess_runtime_search::ReadBases(xess_runtime_search::ModulePath(single_module::Self()),
                xess_runtime_search::ModulePath(nullptr));
            rt.search = xess_runtime_search::Find(bases, xess_runtime_search::Order::eD3D12);
            if (rt.search.found != SIZE_MAX) {
                const auto& folder = rt.search.folders[rt.search.found].path;
                const auto fgPath = folder / xess_runtime_search::kFg, llPath = folder / xess_runtime_search::kLl;
                rt.folder = folder.wstring();
                rt.ll = LoadLibraryExW(llPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                rt.fg = rt.ll ? LoadLibraryExW(fgPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) : nullptr;
            }
            if (rt.folder.empty()) rt.reason = rt.search.reason.empty() ? "runtime_not_found" : rt.search.reason;
            else if (!rt.fg || !rt.ll) rt.reason = "runtime_load_failed";
            else if (!xess_mod::AdoptVulkanHostPair(rt.fg, rt.ll)) rt.reason = "runtime_route_rejected";
            else {
                // xellbind.1: XeFG's own lookup of libxell.dll finds this pair's, not a game's copy loaded first.
                xess_host_xell::Bind(rt.fg, rt.ll);
#define MFG_RESOLVE_FG(name) rt.name = reinterpret_cast<decltype(rt.name)>(GetProcAddress(rt.fg, #name)); \
                             if (!rt.name) rt.outdated.Miss(xess_runtime_search::kFg, #name);
#define MFG_RESOLVE_LL(name) rt.name = reinterpret_cast<decltype(rt.name)>(GetProcAddress(rt.ll, #name)); \
                             if (!rt.name) rt.outdated.Miss(xess_runtime_search::kLl, #name);
                MFG_XEFG_FUNCTIONS(MFG_RESOLVE_FG)
                MFG_XELL_FUNCTIONS(MFG_RESOLVE_LL)
#undef MFG_RESOLVE_FG
#undef MFG_RESOLVE_LL
                if (rt.outdated.file) {
                    rt.outdated.version = xess_runtime_search::ModuleVersion(rt.outdated.file == xess_runtime_search::kFg ? rt.fg : rt.ll);
                    rt.reason = "runtime_exports_missing";
                }
                else { rt.ready = true; rt.reason.clear(); }
            }
        } catch (...) {
            rt.reason = "runtime_exception";
        }
        gRuntimeTried = true;
        gRuntimeFailed = !rt.ready;
        std::string searched;
        try { searched = xess_runtime_search::OutdatedJson(rt.outdated) + "," + xess_runtime_search::Json(bases, rt.search); } catch (...) {}
        Log("d3d12_runtime", std::string("\"ready\":") + (rt.ready ? "true" : "false") + ",\"folder\":\"" +
            Escape(Narrow(rt.folder)) + "\"" + (rt.reason.empty() ? "" : ",\"reason\":\"" + rt.reason + "\"") + searched);
    });
    return gRuntime;
}

void XefgLog(const char* message, xefg_swapchain_logging_level_t level, void*)
{
    static std::atomic<int> lines{0};
    if (level >= XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING && lines.fetch_add(1) < 64)
        Log("d3d12_xefg_message", "\"level\":" + std::to_string(int(level)) + ",\"text\":\"" + Escape(message ? message : "") + "\"");
}

// ---------------------------------------------------------------- chains and the host's frame state
struct Chain
{
    std::vector<IDXGISwapChain*> keys;   // XeFG's proxy as returned and its IDXGISwapChain3 (the menu proxy's
                                         // `original`): identities only, never dereferenced or owned
    xefg_swapchain_handle_t fg = nullptr;
    HWND window = nullptr;
    uint32_t width = 0, height = 0;
    bool invertedDepth = true;
    bool queueReassigned = false;
    bool refreshSize = false;
    xemfg_standalone::GenerationControl control;
    // xemfglive.1: moved here while the game's DLSS-G was applied On; generation waits until it is applied Off.
    bool awaitDlssgOff = false;
    uint64_t presents = 0;
    int64_t lastPresent = 0;
    uint32_t presentingId = 0;
    uint64_t generation = 0, sequence = 0;
    uintptr_t queueIdentity = 0; // never dereferenced
    xemfg_standalone::PresentFailures failures{};
    const char* lastWhy = "start";
    bool conventionLogged = false;
    bool generating = false;
    int64_t presentStart = 0;   // when the game's Present entered XeFG's
    xefg_swapchain_present_status_t status{};
    // Dynamic MFG on this chain: its controllers, 1X (generation off, the count kept), whether it ran last
    // frame, the game's last XeFG Present (a wait it counts) and the window's refresh rate (looked up every 2 s).
    xemfg_standalone::DynamicFrames dynamic;
    bool dynamicOff = false, dynamicRan = false;
    double lastPresentMs = 0.0;
    uint32_t refreshHz = 0;
    uint64_t refreshCheckedMs = 0, dynamicLogMs = 0;
};

constexpr size_t kRing = 8;
struct Host
{
    std::mutex mutex;
    std::vector<std::shared_ptr<Chain>> chains;
    uint64_t nextGeneration = 0;
    xell_context_handle_t xell = nullptr;
    ComPtr<ID3D12Device> xellDevice;
    xemfg_standalone::FrameIds ids;
    xemfg_standalone::FrameRing<kRing> ring, constants;
    uint32_t viewport = UINT32_MAX;     // Streamline: the first viewport that tagged depth and motion vectors
    uint32_t latestToken = 0;
    uint64_t streamlineMs = 0;          // the last Streamline depth + motion vectors
    uint64_t markersMs = 0;             // the last game latency marker
    uint64_t sleepMs = 0;               // the last game Reflex sleep that ran
    uint32_t markerPresentId = 0;       // the frame the game's present-start marker named
    // The frame the game's render-submit start named. Not the simulation start: an engine that renders
    // a frame while it simulates the next (Unreal) has already started the next frame's simulation when the current
    // frame's upscaler runs, which would give the inputs the next frame's id.
    uint32_t markerBuildId = 0;
    uint64_t renderMarkersMs = 0;       // the last render-submit start
    Source lastSource = Source::eNone;
    std::string reason;
    // Per log interval (600 presents): the game's markers forwarded to XeLL, the game's Reflex sleeps that
    // XeLL took over, the host's own XeLL sleeps (no game markers), and the time in XeFG's Present and in XeLL sleeps.
    uint64_t markers = 0, reflexSleeps = 0, ownSleeps = 0;
    int64_t presentTicks = 0, sleepTicks = 0;
    uint32_t intervalPresents = 0;
    // The game's and XeFG's frame rates for the menu, and the XeLL interval the FPS limit last set.
    xemfg_standalone::FpsWindow fps;
    uint32_t limitIntervalUs = 0;
    // Logged: Streamline tag/constant calls whose token mapped to a frame already presented (tags that never reach
    // XeFG), with the raw tokens of the game's latest render-submit and present markers to compare.
    uint64_t streamlineRefused = 0, streamlineRefusedLogs = 0;
    uint32_t renderToken = 0, presentToken = 0;
    // idanchor.1: the first times a present-start marker anchored the frame ids again (FrameIds::FromPresentToken).
    uint64_t anchorLogs = 0;
    // tagframe.1: the first legacy (frameless) Streamline tag calls, with the token each was given.
    uint32_t legacyTagLogs = 0;
    // The menu's Dynamic MFG settings (the most frames and the FPS limit are filled in per frame), and the
    // game's XeLL sleep since its last present (Dynamic MFG counts it as waiting).
    xemfg_standalone::DynamicSettings dynamic;
    int64_t frameSleepTicks = 0;
    // xemfglive.1: why the last live move did not happen (the menu's note while the switch waits for a resize).
    std::string moveReason;
};
Host gHost;

// The token offset, source hold and chosen viewport describe the old chain only.
// Keep the XeLL present sequence monotonic across a change of the active chain.
void ResetInputRouteLocked() noexcept
{
    for (const auto& chain : gHost.chains) {
        if (chain->presentingId) {
            gHost.ids.Discarded(chain->presentingId);
            chain->presentingId = 0;
        }
        chain->presentStart = 0;
        chain->generating = chain->dynamicOff = chain->dynamicRan = false;
    }
    gHost.ring.Clear();
    gHost.constants.Clear();
    gHost.ids.LeaveTokens();
    gHost.viewport = UINT32_MAX;
    gHost.latestToken = gHost.renderToken = gHost.presentToken = 0;
    gHost.markerBuildId = gHost.markerPresentId = 0;
    gHost.streamlineMs = gHost.markersMs = gHost.renderMarkersMs = gHost.sleepMs = 0;
    gHost.frameSleepTicks = 0;
    gHost.lastSource = Source::eNone;
}

uint64_t NowMs() noexcept { return GetTickCount64(); }

std::shared_ptr<Chain> FindLocked(IDXGISwapChain* key)
{
    if (!key) return nullptr;
    for (const auto& chain : gHost.chains)
        for (IDXGISwapChain* known : chain->keys) if (known == key) return chain;
    return nullptr;
}

// The chain inputs go to: the newest one (one game window).
std::shared_ptr<Chain> ActiveLocked()
{
    return gHost.chains.empty() || FAILED(gRemovedPresent.load()) ? nullptr : gHost.chains.back();
}

void NoteReason(const std::string& reason)
{
    std::lock_guard lock(gHost.mutex);
    gHost.reason = reason;
}

bool MarkersRecent(uint64_t now) noexcept { return gHost.markersMs && now - gHost.markersMs < 1000; }
bool GameSleeps(uint64_t now) noexcept { return gHost.sleepMs && now - gHost.sleepMs < 1000; }

// Whether frames should carry inputs at all (copies cost GPU time): the switch, no FSR FG, the game's DLSS FG on
// when it drives one.
bool Wanted() noexcept
{
    return gEnabled.load() && !gFsrFrameGeneration.load() && (!gDlssgSeen.load() || gGameFrameGeneration.load())
        && !BehindStreamline();   // genswap.1: Streamline hands XeFG its inputs there
}

// The frame an upscaler evaluation belongs to: the frame the game's latest render-submit start named, else the next.
uint32_t BuildIdLocked(uint64_t now)
{
    const bool renderMarkers = gHost.renderMarkersMs && now - gHost.renderMarkersMs < 1000;
    if (renderMarkers && gHost.markerBuildId > gHost.ids.Last()) return gHost.markerBuildId;
    if (gHost.ids.Tokens() && !MarkersRecent(now) &&
        (!gHost.streamlineMs || now - gHost.streamlineMs >= xemfg_standalone::kStreamlineHoldMs))
        gHost.ids.LeaveTokens();
    return gHost.ids.Next();
}

ComPtr<ID3D12GraphicsCommandList> NativeList(void* list)
{
    ComPtr<ID3D12GraphicsCommandList> native;
    if (list && !single_overlay::native::Unwrap(static_cast<IUnknown*>(list), native)) native.Reset();
    return native;
}

bool Tag(const Chain& chain, ID3D12GraphicsCommandList* list, uint32_t id, xefg_swapchain_resource_type_t type,
    ID3D12Resource* resource, const xemfg_standalone::Area& area, uint32_t state, bool onlyNow)
{
    if (!resource || !area.width || !area.height || (onlyNow && !list) || state == UINT_MAX) return false;
    // The game may render offscreen views on a second device. Never put those
    // resources or a foreign command list into this swap chain's XeFG context.
    ComPtr<ID3D12Device> owner;
    if (!gHost.xellDevice || FAILED(resource->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != gHost.xellDevice.Get())
        return false;
    if (onlyNow) {
        const auto kind = list->GetType();
        if (kind != D3D12_COMMAND_LIST_TYPE_DIRECT && kind != D3D12_COMMAND_LIST_TYPE_COMPUTE) return false;
        ComPtr<ID3D12Device> device;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || device.Get() != owner.Get()) return false;
    }
    const auto desc = resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || desc.DepthOrArraySize != 1
        || uint64_t(area.x) + area.width > desc.Width || uint64_t(area.y) + area.height > desc.Height) return false;
    xefg_swapchain_d3d12_resource_data_t data{};
    data.type = type;
    data.validity = onlyNow ? XEFG_SWAPCHAIN_RV_ONLY_NOW : XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    data.resourceBase = {area.x, area.y};
    data.resourceSize = {area.width, area.height};
    data.pResource = resource;
    data.incomingState = static_cast<D3D12_RESOURCE_STATES>(state);
    xess_mod::VulkanHostCallScope scope;
    return gRuntime.xefgSwapChainD3D12TagFrameResource(chain.fg, onlyNow ? list : nullptr, id, &data) == XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

void LogSource(Source source)
{
    if (source == gHost.lastSource) return;
    gHost.lastSource = source;
    Log("d3d12_input_source", std::string("\"source\":\"") + xemfg_standalone::SourceName(source) + "\"");
}

// An upscaler's depth and motion vectors for the frame being built, tagged before the upscaler reads them.
struct UpscalerFrame
{
    Source source = Source::eNone;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion = nullptr;
    uint32_t depthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    uint32_t motionState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    xemfg_standalone::Area depthArea, motionArea;
    float jitterX = 0, jitterY = 0, motionScaleX = 1, motionScaleY = 1;
    bool reset = false;
    bool invertedKnown = false, inverted = false;
    float cameraNear = 0, cameraFar = 0, cameraVerticalFov = 0, frameTimeMs = 0;
};

void TagUpscalerFrame(const UpscalerFrame& in)
{
    if (!in.list || !in.depth || !in.motion || !Wanted()) return;
    const uint64_t now = NowMs();
    std::lock_guard lock(gHost.mutex);
    if (!xemfg_standalone::SourceAdmitted(in.source, now, gHost.streamlineMs)) return;
    auto chain = ActiveLocked();
    if (!chain || !chain->fg || chain->queueReassigned || chain->control.restart) return;
    const uint32_t id = BuildIdLocked(now);
    auto& record = gHost.ring.At(id);
    if (record.depth && record.motion) return;   // one evaluation per frame
    auto list = NativeList(in.list);
    if (!list || !in.depthArea.width || !in.depthArea.height || !in.motionArea.width || !in.motionArea.height) return;
    if (in.depthArea.width != in.motionArea.width || in.depthArea.height != in.motionArea.height) return;
    if (!xemfg_standalone::Claim(record, in.source)) return;
    record.depthWidth = in.depthArea.width;
    record.depthHeight = in.depthArea.height;
    record.motionWidth = in.motionArea.width;
    record.motionHeight = in.motionArea.height;
    record.depth = Tag(*chain, list.Get(), id, XEFG_SWAPCHAIN_RES_DEPTH, in.depth, in.depthArea, in.depthState, true);
    record.motion = Tag(*chain, list.Get(), id, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, in.motion, in.motionArea, in.motionState, true);
    if (!record.depth && !record.motion) {
        record.source = Source::eNone;   // neither was submitted, leave SceneFeed eligible
        return;
    }
    record.jitterX = in.jitterX;
    record.jitterY = in.jitterY;
    record.motionScaleX = in.motionScaleX;
    record.motionScaleY = in.motionScaleY;
    record.reset = in.reset;
    record.depthInvertedKnown = in.invertedKnown;
    record.depthInverted = in.inverted;
    record.cameraNear = in.cameraNear;
    record.cameraFar = in.cameraFar;
    record.cameraVerticalFov = in.cameraVerticalFov;
    record.frameTimeMs = in.frameTimeMs;
    if (in.invertedKnown) gObservedInverted = in.inverted;
    if (record.depth && record.motion) { ++gInputFrames; LogSource(in.source); }
}

// ---------------------------------------------------------------- the XeLL context of the game's device
bool EnsureXell(ID3D12Device* device, std::string& reason)
{
    if (gHost.xellDevice.Get() == device && FAILED(gRemovedPresent.load())) { reason = "device_removed"; return false; }
    if (gHost.xell && gHost.xellDevice.Get() == device) return true;
    Runtime& rt = gRuntime;
    if (gHost.xell) {
        if (!gHost.chains.empty()) { reason = "second_device"; return false; }
        xess_mod::VulkanHostCallScope scope;
        rt.xellDestroyContext(gHost.xell);
        gHost.xell = nullptr;
        if (SUCCEEDED(gRemovedPresent.load())) gHost.xellDevice.Reset();
    }
    xess_mod::VulkanHostCallScope scope;
    xell_context_handle_t xell = nullptr;
    if (rt.xellD3D12CreateContext(device, &xell) != XELL_RESULT_SUCCESS || !xell) { reason = "xell_create"; return false; }
    // XeFG generates frames only with XeLL's low-latency mode on (vk_host.cpp EnsureLayer).
    xell_sleep_params_t sleep{};
    sleep.bLowLatencyMode = 1;
    if (rt.xellSetSleepMode(xell, &sleep) != XELL_RESULT_SUCCESS) {
        rt.xellDestroyContext(xell);
        reason = "xell_sleep_mode";
        return false;
    }
    gHost.xell = xell;
    gHost.xellDevice = device;
    gRemovedPresent.store(S_OK);
    gHost.limitIntervalUs = 0;
    return true;
}

void Marker(uint32_t id, xell_latency_marker_type_t marker)
{
    if (!gHost.xell || !id || FAILED(gRemovedPresent.load())) return;
    xess_mod::VulkanHostCallScope scope;
    gRuntime.xellAddMarkerData(gHost.xell, id, marker);
}

// Before each XeLL sleep (host lock held). The game's Reflex sleep goes to XeLL while XeMFG generates
// (ReplacesReflexSleep), so the driver's Reflex frame limit does not pace it: the menu's FPS limit becomes XeLL's
// minimum interval, which XeLL holds for the frames XeFG presents (standalone_policy.h LimitIntervalUs).
void ApplyFpsLimitLocked()
{
    if (!gHost.xell || FAILED(gRemovedPresent.load())) return;
    const auto chain = ActiveLocked();
    const uint32_t perBase = chain && chain->generating ? chain->control.frames : 1;
    // Dynamic MFG's "Use target as cap" holds the presented rate at its target instead.
    const double capFps = chain && chain->dynamicRan ? chain->dynamic.CapFps() : 0.0;
    uint32_t fps = capFps > 0.0 ? uint32_t(capFps + 0.5) : gFpsLimit.load();
    // pacerfix.2: with neither, while the flip queue presents with V-Sync, the output rate is held just under the
    // display's refresh (standalone_policy.h AutoCapFps), so the game does not run ahead of the vblanks into the queue.
    const bool automatic = !fps && chain && chain->generating;
    if (automatic) fps = xemfg_standalone::AutoCapFps(sdk_pacing::VsyncRefreshNs());
    const uint32_t interval = xemfg_standalone::LimitIntervalUs(fps);
    if (interval == gHost.limitIntervalUs) return;
    xell_sleep_params_t sleep{};
    sleep.bLowLatencyMode = 1;
    sleep.minimumIntervalUs = interval;
    xess_mod::VulkanHostCallScope scope;
    const auto result = gRuntime.xellSetSleepMode(gHost.xell, &sleep);
    if (result == XELL_RESULT_SUCCESS) gHost.limitIntervalUs = interval;
    Log("d3d12_fps_limit", "\"fps\":" + std::to_string(fps) + ",\"per_base\":" + std::to_string(perBase) +
        ",\"interval_us\":" + std::to_string(interval) + ",\"auto\":" + (automatic && fps ? "true" : "false") +
        ",\"result\":" + std::to_string(int(result)));
}

// ---------------------------------------------------------------- takeover policy
bool SupportedFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

// The game's own XeSS FG creates its chain from inside libxess_fg: that chain stays the game's.
bool FromFrameGenerator(void* caller) noexcept
{
    HMODULE owner = nullptr;
    if (!caller || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                      static_cast<LPCWSTR>(caller), &owner) || !owner)
        return false;
    return GetProcAddress(owner, "xefgSwapChainD3D12InitFromSwapChainDesc") != nullptr;
}

const char* Refusal(HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, void* caller)
{
    if (optiscaler_host::Detected()) return "optiscaler";   // OptiScaler hosts XeFG itself
    if (!xess_mod::Self()) return "xess_route_not_started";
    if (tInsideHost) return "nested";
    if (FromFrameGenerator(caller)) return "game_xefg";
    if (!window || !IsWindow(window)) return "window";
    if (desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD && desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL) return "swap_effect";
    if (desc.SampleDesc.Count != 1 || desc.Stereo) return "swapchain_flags";
    if (!SupportedFormat(desc.Format)) return "swapchain_format";
    if (desc.BufferCount < 2 || desc.BufferCount > 8) return "buffer_count";
    return nullptr;
}

// ---------------------------------------------------------------- takeover.1: XeFG's context before a live move
// The context a live move's takeover starts from (d3d12_host.h BeginLivePrepare): made by a worker, or by the move
// itself, and kept until a takeover on its device takes it or the switch turns off.
struct LivePrepare
{
    enum class State { eNone, eRunning, eReady, eFailed };
    std::mutex mutex;
    std::condition_variable changed;
    State state = State::eNone;
    bool abandoned = false;   // switched off while it was made: the context goes when the making ends
    ComPtr<ID3D12Device> device;
    xefg_swapchain_handle_t fg = nullptr;
    std::string reason;
};
LivePrepare gPrepare;
std::atomic<bool> gPrepareRunning{false};

void DestroyLiveContext(xefg_swapchain_handle_t fg, const char* why) noexcept
{
    if (!fg) return;
    try {
        xefg_swapchain_result_t result;
        {
            xess_mod::VulkanHostCallScope scope;
            result = gRuntime.xefgSwapChainDestroy(fg);
        }
        Log("d3d12_live_prepare_discarded", std::string("\"why\":\"") + why + "\",\"result\":" + std::to_string(int(result)));
    } catch (...) {}
}

// The part of a takeover that needs no window: the player's pair, XeLL's context and XeFG's on the game's device. The
// host's lock is held for XeLL only, so a game thread that asks the host something meanwhile does not wait for XeFG.
bool MakeLiveContext(ID3D12Device* device, xefg_swapchain_handle_t& fg, std::string& reason, uint32_t& runtimeMs,
    uint32_t& contextMs)
{
    fg = nullptr;
    const int64_t start = Now();
    Runtime& rt = LoadRuntime();
    const int64_t loaded = Now();
    runtimeMs = uint32_t(Milliseconds(loaded - start));
    if (!rt.ready) { reason = rt.reason.empty() ? "runtime_not_ready" : rt.reason; return false; }
    xell_context_handle_t xell = nullptr;
    {
        std::lock_guard lock(gHost.mutex);
        if (!EnsureXell(device, reason)) return false;
        xell = gHost.xell;
        // No flip queue and the game's buffer count on this device (xess_mod ConfigureFlipQueue).
        xess_mod::SetStandaloneHostDevice(device);
    }
    {
        xess_mod::VulkanHostCallScope scope;
        if (rt.xefgSwapChainD3D12CreateContext(device, &fg) != XEFG_SWAPCHAIN_RESULT_SUCCESS || !fg) {
            fg = nullptr;
            reason = "xefg_create";
        } else {
            rt.xefgSwapChainSetLoggingCallback(fg, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, XefgLog, nullptr);
            if (rt.xefgSwapChainSetLatencyReduction(fg, xell) != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                rt.xefgSwapChainDestroy(fg);
                fg = nullptr;
                reason = "xefg_latency";
            }
        }
    }
    contextMs = uint32_t(Milliseconds(Now() - loaded));
    return fg != nullptr;
}

// Makes the context and publishes it (gPrepare.state is eRunning for `device` on entry). `worker`: on the worker
// thread, else inside the move.
void RunLivePrepare(ID3D12Device* device, bool worker) noexcept
{
    xefg_swapchain_handle_t fg = nullptr;
    std::string reason;
    uint32_t runtimeMs = 0, contextMs = 0;
    bool made = false;
    try {
        made = MakeLiveContext(device, fg, reason, runtimeMs, contextMs);
    } catch (...) {
        reason = "prepare_exception";
    }
    bool abandoned = false;
    try {
        std::lock_guard lock(gPrepare.mutex);
        abandoned = std::exchange(gPrepare.abandoned, false);
        if (abandoned) {
            gPrepare.state = LivePrepare::State::eNone;
            gPrepare.device.Reset();
            gPrepare.reason = "switched_off";
        } else {
            gPrepare.state = made ? LivePrepare::State::eReady : LivePrepare::State::eFailed;
            gPrepare.fg = fg;
            gPrepare.reason = reason;
        }
    } catch (...) {}
    gPrepareRunning = false;
    gPrepare.changed.notify_all();
    if (abandoned) DestroyLiveContext(fg, "switched_off");
    try {
        Log("d3d12_live_prepare", std::string("\"ready\":") + (made ? "true" : "false") +
            (reason.empty() ? std::string() : ",\"reason\":\"" + Escape(reason) + "\"") +
            ",\"worker\":" + (worker ? "true" : "false") + ",\"runtime_ms\":" + std::to_string(runtimeMs) +
            ",\"context_ms\":" + std::to_string(contextMs) + ",\"abandoned\":" + (abandoned ? "true" : "false") +
            ",\"generation\":" + std::to_string(gSwitchGeneration.load()));
    } catch (...) {}
}

struct PrepareJob
{
    ComPtr<ID3D12Device> device;
    HMODULE self;
};

DWORD WINAPI PrepareThread(void* raw)
{
    HMODULE self = nullptr;
    {
        const std::unique_ptr<PrepareJob> job(static_cast<PrepareJob*>(raw));
        self = job->self;
        RunLivePrepare(job->device.Get(), true);
    }
    if (self) FreeLibraryAndExitThread(self, 0);
    return 0;
}

// The prepared context for a takeover on `device`, which owns it from here; null when there is none.
xefg_swapchain_handle_t TakeLivePrepared(ID3D12Device* device) noexcept
{
    try {
        std::lock_guard lock(gPrepare.mutex);
        if (gPrepare.state != LivePrepare::State::eReady || gPrepare.device.Get() != device) return nullptr;
        gPrepare.state = LivePrepare::State::eNone;
        gPrepare.device.Reset();
        return std::exchange(gPrepare.fg, nullptr);
    } catch (...) {
        return nullptr;
    }
}

// The switch turned off: a context no move used goes (one still being made, when its making ends).
void DiscardLivePrepared(const char* why) noexcept
{
    try {
        xefg_swapchain_handle_t fg = nullptr;
        {
            std::lock_guard lock(gPrepare.mutex);
            if (gPrepare.state == LivePrepare::State::eRunning) { gPrepare.abandoned = true; return; }
            fg = std::exchange(gPrepare.fg, nullptr);
            gPrepare.state = LivePrepare::State::eNone;
            gPrepare.device.Reset();
            gPrepare.reason.clear();
        }
        DestroyLiveContext(fg, why);
    } catch (...) {}
}

// The context could not be made (until the switch turns off): why.
bool LivePrepareFailed(std::string& reason) noexcept
{
    try {
        std::lock_guard lock(gPrepare.mutex);
        if (gPrepare.state != LivePrepare::State::eFailed) return false;
        reason = gPrepare.reason.empty() ? "prepare_failed" : gPrepare.reason;
        return true;
    } catch (...) {
        return false;
    }
}

// Called outside both the host and live-preparation locks. A cached live
// context must not bypass a failure already observed for this device.
bool DeviceUnavailable(ID3D12Device* device)
{
    if (!device || FAILED(device->GetDeviceRemovedReason())) return true;
    if (SUCCEEDED(gRemovedPresent.load())) return false;
    std::lock_guard lock(gHost.mutex);
    return FAILED(gRemovedPresent.load()) && gHost.xellDevice.Get() == device;
}

bool QueueDevice(IUnknown* queue, ComPtr<ID3D12Device>& device) noexcept
{
    ComPtr<ID3D12CommandQueue> native;
    return queue && single_overlay::native::Unwrap(queue, native) && native
        && SUCCEEDED(native->GetDevice(IID_PPV_ARGS(&device))) && device;
}
} // namespace

// ---------------------------------------------------------------- configuration
bool BlockHudless() noexcept
{
    const bool requested = gBlockHudless.load();
    if (!requested) return false;
    return xemfg_standalone::BlockHudless(gEnabled.load(), optiscaler_host::Detected(), requested);
}

void Configure(bool enabled, uint32_t frames, bool blockHudless) noexcept
{
    gBlockHudless.store(blockHudless);
    const bool was = gEnabled.exchange(enabled);
    const bool off = xess_streamline_provider::XemfgOff(frames);
    const bool wasOff = gOff.exchange(off);
    const uint32_t previous = off ? gFrames.load() : gFrames.exchange(std::clamp<uint32_t>(frames ? frames : 2, 2, 6));
    // xemfglive.1: a new generation for the menu proxies (each asks once for the resize that moves its chain), and a
    // move awaited from the last one ends.
    if (was != enabled) {
        gSwitchGeneration.fetch_add(1);
        gMoveDeadlineMs = 0;
        WantDlssgRelease(false);   // xemfglive.6: a move of the new generation asks again
        if (!enabled) DiscardLivePrepared("switched_off");   // takeover.1: a context made for a move that never came
        std::lock_guard lock(gHost.mutex);
        gHost.moveReason.clear();
    }
    if (was != enabled || previous != gFrames.load() || wasOff != off)
        Log("d3d12_config", std::string("\"enabled\":") + (enabled ? "true" : "false") + ",\"frames\":" + std::to_string(gFrames.load()) +
            ",\"off\":" + (off ? "true" : "false") +
            ",\"generation\":" + std::to_string(gSwitchGeneration.load()));
}

bool Enabled() noexcept { return gEnabled.load(); }

bool Ready() noexcept
{
    if (gEnabled.load()) return true;
    if (optiscaler_host::Detected()) return false;
    static std::once_flag once;
    static bool found = false;
    std::call_once(once, [] {
        try {
            const auto bases = xess_runtime_search::ReadBases(xess_runtime_search::ModulePath(single_module::Self()),
                xess_runtime_search::ModulePath(nullptr));
            found = xess_runtime_search::Find(bases, xess_runtime_search::Order::eD3D12).found != SIZE_MAX;
        } catch (...) {
            found = false;
        }
        Log("d3d12_ready", std::string("\"pair_installed\":") + (found ? "true" : "false"));
    });
    return found;
}

void SetFpsLimit(uint32_t fps) noexcept
{
    if (gFpsLimit.exchange(fps) != fps) Log("d3d12_fps_limit_config", "\"fps\":" + std::to_string(fps));
}

void SetDynamic(bool enabled, uint32_t targetFps, int rounding, bool allow1x, bool targetAsCap) noexcept
{
    xemfg_host::ConfigureDynamic(gHost.mutex, gHost.dynamic, "d3d12_dynamic_config", enabled, targetFps, rounding, allow1x,
                                 targetAsCap);
}

bool InsideTakeover() noexcept { return tInsideHost; }

namespace
{
// xemfglive.1: a move asked for is under way (its resize not yet seen, or not yet given up).
bool MovePending() noexcept
{
    const uint64_t deadline = gMoveDeadlineMs.load();
    return deadline && NowMs() < deadline;
}
}

bool ReplacesFrameGeneration() noexcept
{
    if (gDlssgRetired.load()) return true;   // xemfglive.5: until a restart, whatever else happens
    if (gRuntimeFailed.load() || optiscaler_host::Detected()) return false;
    // genswap.1: behind Streamline the game's DLSS-G request is XeMFG's own feature, never held.
    if (BehindStreamline()) return false;
    const bool pending = MovePending();
    std::lock_guard lock(gHost.mutex);
    // xemfglive.1: switched off, the hold stays for as long as XeFG has the chain (not only once its move back is asked
    // for, at the game's next Present), so the game's DLSS-G never starts on XeFG's chain: with no Streamline chain of
    // its own it would stay On through the move and crash in sl.dlss_g's Present. Switched on, it starts with the move
    // asked for; a move that does not happen gives the game its DLSS-G back (gNativeBeforeOn) when the wait ends.
    if (!gEnabled.load()) return !gHost.chains.empty();
    // vkdeclined.1: before any chain, the hold waits for the game's D3D12 chain to be taken or declined. A Vulkan game
    // never creates one: in Arknights: Endfield (V1.7.2) the game's DLSS-G stayed Off for as long as the switch was on
    // while the Vulkan host had declined the device. There the Vulkan host holds DLSS-G for a chain it takes
    // (xess_vulkan::ReplacesFrameGeneration); otherwise the game keeps its own frame generation.
    const bool awaitingChain = !gDeclinedWhileOn.load() && !gNativeBeforeOn.load() && !xess_vulkan::VulkanGame();
    return !gHost.chains.empty() || pending || awaitingChain;
}

void GameFrameGeneration(bool on) noexcept
{
    gDlssgSeen = true;
    if (gGameFrameGeneration.exchange(on) != on)
        Log("d3d12_game_frame_generation", std::string("\"on\":") + (on ? "true" : "false"));
}

// ---------------------------------------------------------------- swap chains
namespace
{
bool TakeOver(ID3D12CommandQueue* native, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, bool live, IDXGISwapChain1** output, std::string& reason) noexcept;
}

bool CreateSwapChain(IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput*, void* caller, IDXGISwapChain1** output,
    HRESULT& hr) noexcept
{
    if (!output || !desc || !queue) return false;
    ComPtr<ID3D12CommandQueue> native;
    if (!single_overlay::native::Unwrap(queue, native) || !native) {   // not a D3D12 chain
        // Said once while XeMFG standalone is on, so a DirectX 11 chain is not refused silently.
        static std::atomic<bool> logged{false};
        if (gEnabled.load() && !logged.exchange(true))
            Log("d3d12_takeover_refused", "\"reason\":\"not_d3d12\",\"width\":" + std::to_string(desc->Width) +
                ",\"height\":" + std::to_string(desc->Height) + ",\"format\":" + std::to_string(int(desc->Format)));
        return false;
    }
    if (!gEnabled.load()) {
        gNativeBeforeOn = true;
        return false;
    }
    // genswap.1: where XeMFG can run as the game's DLSS-G feature, Streamline keeps the chain. The game's device names
    // the GPU family when nothing has yet, and the provider prepares now, while the game still loads; a refusal there
    // leaves the chain to the takeover below.
    if (!tInsideHost && !FromFrameGenerator(caller)) {
        ComPtr<ID3D12Device> device;
        if (SUCCEEDED(native->GetDevice(IID_PPV_ARGS(&device))) && device) {
            if (gpu_dispatch::Selected() == gpu_dispatch::Family::eUnknown) gpu_dispatch::ObserveNativeD3D12Device(device.Get());
            if (BehindStreamline() && xess_streamline_provider::Prewarm(device.Get()) && BehindStreamline()) {
                gNativeBeforeOn = true;   // a native chain: should the route end, it moves live
                Log("d3d12_takeover_declined", "\"reason\":\"streamline_route\",\"width\":" + std::to_string(desc->Width) +
                    ",\"height\":" + std::to_string(desc->Height) + ",\"format\":" + std::to_string(int(desc->Format)));
                return false;
            }
        }
    }
    const char* refused = Refusal(window, *desc, caller);
    if (refused) {
        if (strcmp(refused, "nested") && strcmp(refused, "game_xefg")) gDeclinedWhileOn = true;
        NoteReason(refused);
        Log("d3d12_takeover_refused", std::string("\"reason\":\"") + refused + "\",\"width\":" + std::to_string(desc->Width) +
            ",\"height\":" + std::to_string(desc->Height) + ",\"format\":" + std::to_string(int(desc->Format)));
        return false;
    }
    std::string reason;
    if (!TakeOver(native.Get(), window, desc, fullscreen, false, output, reason)) {
        if (reason != "takeover_exception") {
            gDeclinedWhileOn = true;
            Log("d3d12_takeover_failed", "\"reason\":\"" + Escape(reason) + "\"");
        }
        NoteReason(reason);
        return false;
    }
    hr = S_OK;
    return true;
}

bool CreateSwapChainLive(IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, bool force, IDXGISwapChain1** output, std::string& reason) noexcept
{
    if (output) *output = nullptr;
    try {
        ComPtr<ID3D12CommandQueue> native;
        if (!output || !queue || !single_overlay::native::Unwrap(queue, native) || !native) reason = "not_d3d12";
        else if (!force && !gEnabled.load()) reason = "switched_off";
        else if (const char* refused = Refusal(window, desc, nullptr)) reason = refused;
        else if (TakeOver(native.Get(), window, &desc, fullscreen, true, output, reason)) return true;
        if (reason.empty()) reason = "takeover";
    } catch (...) {
        reason = "takeover_exception";
    }
    return false;
}

namespace
{
// The takeover (CreateSwapChain at the game's creation, CreateSwapChainLive for a running game): XeFG creates the
// real chain on a system factory, and its proxy chain is the result (the caller's reference). `live`: a running game's
// chain, whose game may still apply DLSS-G On (generation waits until it is applied Off).
bool TakeOver(ID3D12CommandQueue* native, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, bool live, IDXGISwapChain1** output, std::string& reason) noexcept
{
    auto chain = std::make_shared<Chain>();
    try {
        tInsideHost = true;
        struct Leave { ~Leave() { tInsideHost = false; } } leave;
        const D3D12_COMMAND_QUEUE_DESC queueDesc = native->GetDesc();
        ComPtr<ID3D12Device> device;
        ComPtr<IDXGIFactory2> factory;
        const int64_t started = Now();   // takeover.1: the d3d12_takeover line's context_ms and init_ms
        Runtime& rt = LoadRuntime();
        if (queueDesc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) reason = "queue_type";
        else if (FAILED(native->GetDevice(IID_PPV_ARGS(&device))) || !device) reason = "device";
        else if (DeviceUnavailable(device.Get())) reason = "device_removed";
        else if (!rt.ready) reason = rt.reason;
        else {
            // XeFG creates the real chain on a system factory: a factory proxy above us (Streamline's) sees the
            // game's chain only, and one present per base frame.
            using CreateFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
            const HMODULE dxgi = single_module::LoadSystemModule(L"dxgi.dll");
            auto create = dxgi ? reinterpret_cast<CreateFactory2>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
            if (!create || FAILED(create(0, IID_PPV_ARGS(&factory))) || !factory) reason = "system_factory";
        }
        // takeover.1: a live move made the context before the game's chain went (EnsureLivePrepared); it is this
        // chain's from here.
        bool prepared = false;
        if (reason.empty() && live) {
            chain->fg = TakeLivePrepared(device.Get());
            prepared = chain->fg != nullptr;
        }
        if (reason.empty() && !prepared) {
            std::lock_guard lock(gHost.mutex);
            if (EnsureXell(device.Get(), reason)) {
                // No flip queue and the game's buffer count on this device (xess_mod ConfigureFlipQueue).
                xess_mod::SetStandaloneHostDevice(device.Get());
                xess_mod::VulkanHostCallScope scope;
                if (rt.xefgSwapChainD3D12CreateContext(device.Get(), &chain->fg) != XEFG_SWAPCHAIN_RESULT_SUCCESS || !chain->fg) {
                    chain->fg = nullptr;
                    reason = "xefg_create";
                } else {
                    rt.xefgSwapChainSetLoggingCallback(chain->fg, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, XefgLog, nullptr);
                    if (rt.xefgSwapChainSetLatencyReduction(chain->fg, gHost.xell) != XEFG_SWAPCHAIN_RESULT_SUCCESS) reason = "xefg_latency";
                }
            }
        }
        const int64_t contextDone = Now();
        ComPtr<IDXGISwapChain1> proxy;
        if (reason.empty()) {
            // The game's depth convention is known only once its inputs arrive: reverse-Z until an input reported
            // one (most engines), the observed one for later chains.
            chain->invertedDepth = gObservedInverted.load();
            xefg_swapchain_d3d12_init_params_t params{};
            params.initFlags = chain->invertedDepth ? XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH : 0;
            params.maxInterpolatedFrames = 5;
            params.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
            xess_mod::VulkanHostCallScope scope;
            auto result = rt.xefgSwapChainD3D12InitFromSwapChainDesc(chain->fg, window, desc, fullscreen, native, factory.Get(), &params);
            if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                // Without the 5-frame allocation (an unlock the route refused leaves XeFG's stock limit).
                params.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
                result = rt.xefgSwapChainD3D12InitFromSwapChainDesc(chain->fg, window, desc, fullscreen, native, factory.Get(), &params);
            }
            const char* menu = nullptr;
            if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) reason = "xefg_init_" + std::to_string(int(result));
            // The game's chain gets no menu here, so a takeover whose output chain did not get it
            // either would leave no menu and no menu key (and the saved switch repeats it every launch). Fail it:
            // the game keeps its native chain with the menu, which shows this reason.
            else if (single_module::OverlayAllowed() && !xess_mod::HostOutputAttached(chain->fg, &menu))
                reason = std::string("menu_") + (menu ? menu : "not_created");
            else if (rt.xefgSwapChainD3D12GetSwapChainPtr(chain->fg, IID_PPV_ARGS(&proxy)) != XEFG_SWAPCHAIN_RESULT_SUCCESS || !proxy)
                reason = "xefg_proxy";
            else {
                const uint32_t frames = gFrames.load();
                if (const char* refused = chain->control.Apply(rt, chain->fg, frames, false, 0,
                        XEFG_SWAPCHAIN_RESULT_SUCCESS, XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT, true))
                    reason = refused;
            }
        }
        if (!reason.empty()) {
            proxy.Reset();
            if (chain->fg) { xess_mod::VulkanHostCallScope scope; rt.xefgSwapChainDestroy(chain->fg); }
            return false;
        }
        chain->queueIdentity = reinterpret_cast<uintptr_t>(native);
        chain->window = window;
        chain->width = desc->Width;
        chain->height = desc->Height;
        if ((!chain->width || !chain->height) && window) {
            RECT client{};
            if (GetClientRect(window, &client)) { chain->width = uint32_t(client.right); chain->height = uint32_t(client.bottom); }
        }
        chain->lastPresent = Now();
        // xemfglive.1: the game's DLSS-G is still applied On until the hold reaches the provider (its next SetOptions).
        chain->awaitDlssgOff = live && gDlssgApplied.load();
        chain->keys.push_back(proxy.Get());
        ComPtr<IDXGISwapChain3> version3;
        if (SUCCEEDED(proxy.As(&version3)) && version3.Get() != static_cast<IDXGISwapChain*>(proxy.Get()))
            chain->keys.push_back(version3.Get());
        {
            std::lock_guard lock(gHost.mutex);
            // A prepared context can outlive a failed Present on the original chain.
            if (gHost.xellDevice.Get() != device.Get() || FAILED(gRemovedPresent.load())) reason = "device_changed_or_removed";
            else {
                chain->generation = ++gHost.nextGeneration;
                gHost.chains.push_back(chain);
                gChainCount.store(uint32_t(gHost.chains.size()));
                ResetInputRouteLocked();
                gHost.reason.clear();
            }
        }
        if (!reason.empty()) {
            proxy.Reset();
            xess_mod::VulkanHostCallScope scope;
            rt.xefgSwapChainDestroy(chain->fg);
            return false;
        }
        Log("d3d12_takeover", "\"width\":" + std::to_string(chain->width) + ",\"height\":" + std::to_string(chain->height) +
            ",\"format\":" + std::to_string(int(desc->Format)) + ",\"buffers\":" + std::to_string(desc->BufferCount) +
            ",\"flags\":" + std::to_string(desc->Flags) + ",\"inverted_depth\":" + (chain->invertedDepth ? "true" : "false") +
            ",\"frames\":" + std::to_string(chain->control.frames) + ",\"live\":" + (live ? "true" : "false") +
            ",\"await_dlssg_off\":" + (chain->awaitDlssgOff ? "true" : "false") +
            ",\"prepared\":" + (prepared ? "true" : "false") +
            ",\"context_ms\":" + std::to_string(uint32_t(Milliseconds(contextDone - started))) +
            ",\"init_ms\":" + std::to_string(uint32_t(Milliseconds(Now() - contextDone))) +
            ",\"runtime\":\"" + Escape(Narrow(gRuntime.folder)) + "\"");
        *output = proxy.Detach();
        return true;
    } catch (...) {
        if (chain->fg) { xess_mod::VulkanHostCallScope scope; gRuntime.xefgSwapChainDestroy(chain->fg); }
        reason = "takeover_exception";
        return false;
    }
}
} // namespace

namespace
{
std::shared_ptr<Chain> Remove(IDXGISwapChain* key)
{
    std::lock_guard lock(gHost.mutex);
    auto chain = FindLocked(key);
    if (chain && chain == ActiveLocked()) ResetInputRouteLocked();
    if (chain) gHost.chains.erase(std::find(gHost.chains.begin(), gHost.chains.end(), chain));
    gChainCount.store(uint32_t(gHost.chains.size()));
    return chain;
}

void Destroy(const std::shared_ptr<Chain>& chain, const char* why)
{
    if (!chain || !chain->fg) return;
    xefg_swapchain_result_t result;
    {
        xess_mod::VulkanHostCallScope scope;
        result = gRuntime.xefgSwapChainDestroy(chain->fg);
    }
    chain->fg = nullptr;
    Log("d3d12_released", std::string("\"why\":\"") + why + "\",\"result\":" + std::to_string(int(result)) +
        ",\"presents\":" + std::to_string(chain->presents));
}
}

void Abandon(IDXGISwapChain* chain) noexcept
{
    try {
        auto record = Remove(chain);
        if (!record) return;
        chain->Release();   // the reference CreateSwapChain returned
        Destroy(record, "menu_proxy_refused");
        gDeclinedWhileOn = true;
        NoteReason("menu_proxy_refused");
    } catch (...) {}
}

bool Owns(IDXGISwapChain* chain) noexcept
{
    std::lock_guard lock(gHost.mutex);
    return FindLocked(chain) != nullptr;
}

void ChainReleased(IDXGISwapChain* chain, const char* why) noexcept
{
    try { Destroy(Remove(chain), why ? why : "game_release"); } catch (...) {}
}

// ---------------------------------------------------------------- live switching (xemfglive.1)
Move WantedMove(bool hostChain) noexcept
{
    if (optiscaler_host::Detected() || (gChainCount.load() && FAILED(gRemovedPresent.load()))) return Move::eNone;
    if (gMoveBlockedGeneration.load() == gSwitchGeneration.load()) return Move::eNone;
    // xemfglive.5: with the game's DLSS-G held until a restart, XeFG keeps the chain when switched off.
    if (hostChain) return gEnabled.load() || gDlssgRetired.load() ? Move::eNone : Move::eToNative;
    // genswap.1: behind Streamline the native chain stays where it is; the switch re-creates the game's DLSS-G feature.
    return gEnabled.load() && !gRuntimeFailed.load() && !BehindStreamline() ? Move::eToXefg : Move::eNone;
}

bool BehindStreamline() noexcept
{
    if (!gEnabled.load()) return false;
    xess_streamline_provider::RouteInputs in;
    in.key = xess_streamline_provider::Key(xess_streamline_provider::KeyValue());
    in.optiScaler = optiscaler_host::Detected();
    in.refused = xess_streamline_provider::Refused();
    in.nativeProgram = gpu_dispatch::UsesNativeProgram();
    in.translatedRoute = ampere_backend::XefgStandInAvailable();   // genswap30.1: RTX 30/20
    in.routeLoaded = xess_streamline_provider::RouteLoaded();
    in.dlssgDriven = gDlssgSeen.load();
    in.undrivenEvaluations = gUndrivenEvaluations.load();
    in.hostOwnsChain = gChainCount.load() != 0;
    in.dlssgRetired = gDlssgRetired.load();
    const bool behind = xess_streamline_provider::BehindStreamline(in);
    if (behind) gBehindAnnounced.store(true);
    return behind;
}

void PrepareRoute(IUnknown* queue) noexcept
{
    try {
        if (!queue || !BehindStreamline()) return;
        ComPtr<ID3D12CommandQueue> native;
        ComPtr<ID3D12Device> device;
        if (!single_overlay::native::Unwrap(queue, native) || !native || FAILED(native->GetDevice(IID_PPV_ARGS(&device)))
            || !device)
            return;
        xess_streamline_provider::Prewarm(device.Get());
    } catch (...) {}
}

bool RouteFitsBehindStreamline(ID3D12Device* device) noexcept
{
    try {
        if (!device || gRuntimeFailed.load()) return false;
        // xemfgcold.1: this runs before the seat's Streamline exists, so it never selects the GPU family (that stays
        // with the seat's slSetD3DDevice, as without XeMFG); NVAPI's inventory stands in until a device has selected it
        // (streamline_provider_policy.h EarlyNativeProgram).
        const bool selected = gpu_dispatch::Selected() != gpu_dispatch::Family::eUnknown;
        bool inventory = false;
        uint32_t inventoryArchitecture = 0;
        if (!selected) {
            if (!ampere_provider_arch::Detected()) ampere_provider_arch::DetectAndArm();
            const auto hardware = ampere_provider_arch::Read();
            inventoryArchitecture = hardware.singleGpuArchitecture;
            inventory = xess_streamline_provider::EarlyNativeProgram(hardware.detected, hardware.physicalGpuCount,
                hardware.singleGpuArchitecture);
        }
        xess_streamline_provider::RouteInputs in;
        in.key = xess_streamline_provider::Key(xess_streamline_provider::KeyValue());
        in.optiScaler = optiscaler_host::Detected();
        in.refused = xess_streamline_provider::Refused();
        in.nativeProgram = selected ? gpu_dispatch::UsesNativeProgram() : inventory;
        in.translatedRoute = ampere_backend::XefgStandInAvailable();   // genswap30.1: RTX 30/20
        // SceneFeed's Streamline loads its DLSS-G plug-in when it starts, and its seat sets DLSS-G options every frame.
        in.routeLoaded = true;
        in.dlssgDriven = true;
        in.hostOwnsChain = gChainCount.load() != 0;
        in.dlssgRetired = gDlssgRetired.load();
        const bool fits = xess_streamline_provider::BehindStreamline(in);
        char family[48]{};
        if (selected) snprintf(family, sizeof(family), "selected");
        else snprintf(family, sizeof(family), "nvapi_inventory_0x%X", inventoryArchitecture);
        Log("d3d12_scenefeed_route", std::string("\"fits\":") + (fits ? "true" : "false") + ",\"native_program\":" +
            (in.nativeProgram ? "true" : "false") + ",\"gpu_family\":\"" + family + "\"" +
            ",\"translated_route\":" + (in.translatedRoute ? "true" : "false") +
            ",\"refused\":" + (in.refused ? "true" : "false") + ",\"key\":" + std::to_string(xess_streamline_provider::KeyValue()));
        return fits;
    } catch (...) {
        return false;
    }
}

bool PrepareBehindStreamline(ID3D12Device* device) noexcept
{
    try {
        const bool prepared = device && BehindStreamline() && xess_streamline_provider::Prewarm(device) && BehindStreamline();
        Log("d3d12_scenefeed_route_prepared", std::string("\"prepared\":") + (prepared ? "true" : "false") +
            ",\"route_loaded\":" + (xess_streamline_provider::RouteLoaded() ? "true" : "false") +
            ",\"refused\":" + (xess_streamline_provider::Refused() ? "true" : "false"));
        return prepared;
    } catch (...) {
        return false;
    }
}

void SceneSeatChain() noexcept
{
    try {
        gNativeBeforeOn = true;   // a chain the host did not take (CreateSwapChain's streamline_route decline does the same)
        if (gEnabled.load())
            Log("d3d12_takeover_declined", std::string("\"reason\":\"scenefeed_streamline_route\",\"behind_streamline\":") +
                (BehindStreamline() ? "true" : "false"));
    } catch (...) {}
}

void SceneSeatSwitched(IUnknown* queue) noexcept
{
    try {
        if (!gEnabled.load()) return;
        PrepareRoute(queue);
        // No chain of SceneFeed's DLSS-G seat moves to XeFG's own swap chain: the menu's restart note says why.
        if (!BehindStreamline() && !optiscaler_host::Detected()) MoveResult(Move::eToXefg, "scenefeed_dlssg_seat");
    } catch (...) {}
}

void RouteChanged(const char* why) noexcept
{
    try {
        if (!gEnabled.load()) return;
        const uint32_t generation = gSwitchGeneration.fetch_add(1) + 1;
        gMoveDeadlineMs = 0;
        Log("d3d12_route_changed", std::string("\"why\":\"") + (why ? why : "") + "\",\"behind_streamline\":" +
            (BehindStreamline() ? "true" : "false") + ",\"generation\":" + std::to_string(generation));
        std::lock_guard lock(gHost.mutex);
        gHost.moveReason.clear();
    } catch (...) {}
}

HMODULE ProviderRuntime(std::string& reason) noexcept
{
    try {
        Runtime& rt = LoadRuntime();
        if (!rt.ready) { reason = rt.reason.empty() ? "not_ready" : rt.reason; return nullptr; }
        return rt.fg;
    } catch (...) {
        reason = "exception";
        return nullptr;
    }
}

uint32_t SwitchGeneration() noexcept { return gSwitchGeneration.load(); }

namespace
{
struct ResizeRequest
{
    HWND window;
    uint32_t generation;
    uint64_t attempts;
    HMODULE self;
    bool again;   // takeover.1: after a refusal that passes by itself (RequestResizeAgain)
};
// takeover.1: resize threads at work (RequestResizeAgain starts none while one still waits for its resize).
std::atomic<uint32_t> gResizeThreads{0};

// Shrinks the game's window by one pixel and restores it, both posted to the window's own thread
// (SWP_ASYNCWINDOWPOS: this thread never waits on the game's message loop). Most games answer the size change with
// ResizeBuffers, in which the chain moves; the restore waits for that resize (or 750 ms) so the two size changes are
// not merged into none.
const char* ResizeWindow(const ResizeRequest& request, int& width, int& height)
{
    const HWND window = request.window;
    if (!IsWindow(window)) return "window_gone";
    if (GetAncestor(window, GA_ROOT) != window) return "child_window";
    if (IsIconic(window)) return "window_minimized";
    RECT rect{};
    if (!GetWindowRect(window, &rect)) return "window_rect";
    width = rect.right - rect.left;
    height = rect.bottom - rect.top;
    if (width < 64 || height < 64) return "window_size";
    constexpr UINT flags = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS;
    if (!SetWindowPos(window, nullptr, 0, 0, width, height - 1, flags)) return "set_window_pos";
    const uint64_t until = NowMs() + 750;
    while (gMoveAttempts.load() == request.attempts && NowMs() < until) Sleep(10);
    const bool resized = gMoveAttempts.load() != request.attempts;
    SetWindowPos(window, nullptr, 0, 0, width, height, flags);
    return resized ? nullptr : "resize_ignored";
}

DWORD WINAPI ResizeThread(void* raw)
{
    const std::unique_ptr<ResizeRequest> request(static_cast<ResizeRequest*>(raw));
    const HMODULE self = request->self;
    try {
        // takeover.1: on the way to XeFG, its context first (BeginLivePrepare's worker), so the resize that answers the
        // nudge finds it made; the move counts as under way meanwhile.
        const uint64_t prepareUntil = NowMs() + xess_live_move::kPrepareHoldMs;
        while (gEnabled.load() && gPrepareRunning.load() && NowMs() < prepareUntil
               && gSwitchGeneration.load() == request->generation) {
            gMoveDeadlineMs = NowMs() + kMoveWindowMs;
            Sleep(10);
        }
        int width = 0, height = 0;
        const char* refused = nullptr;
        bool nudged = false;
        std::string unprepared;
        if (gSwitchGeneration.load() != request->generation) refused = "switch_changed";
        // XeFG's context could not be made: the game keeps its chain, so there is no resize to ask for (and none the
        // game could be remembered for ignoring).
        else if (gEnabled.load() && LivePrepareFailed(unprepared)) refused = unprepared.c_str();
        // The game resized by itself while the context was made: the move was tried in that resize.
        else if (gMoveAttempts.load() == request->attempts) {
            gMoveDeadlineMs = NowMs() + kMoveWindowMs;
            nudged = true;
            refused = ResizeWindow(*request, width, height);
        }
        Log("d3d12_live_resize", "\"generation\":" + std::to_string(request->generation) + ",\"width\":" + std::to_string(width) +
            ",\"height\":" + std::to_string(height) + ",\"resized\":" + (refused ? "false" : "true") +
            ",\"nudged\":" + (nudged ? "true" : "false") + ",\"again\":" + (request->again ? "true" : "false") +
            (refused ? std::string(",\"reason\":\"") + refused + "\"" : std::string()));
        // A game that did not resize keeps its chain: the wait ends now (its DLSS-G hold with it), and the menu says why.
        // xemfglive.3: one that ignored the nudge gets the proxy's back buffers from its next launch (remembered beside
        // it), and the menu says so. takeover.1: not for a nudge asked again, which the game answered the first time.
        if (refused && !strcmp(refused, "resize_ignored") && !request->again && single_overlay::proxy::RememberIgnoredResize())
            refused = "resize_ignored_remembered";
        if (refused && gSwitchGeneration.load() == request->generation) {
            gMoveDeadlineMs = 0;
            WantDlssgRelease(false);   // xemfglive.6: no move comes, the game's own requests are its own again
            // takeover.1: nor is XeFG's context needed (the game's own next resize makes one inside its move).
            if (gEnabled.load()) DiscardLivePrepared("resize_refused");
            std::lock_guard lock(gHost.mutex);
            if (gHost.moveReason.empty()) gHost.moveReason = refused;
        }
    } catch (...) {}
    gResizeThreads.fetch_sub(1);
    if (self) FreeLibraryAndExitThread(self, 0);
    return 0;
}

// The thread that nudges the window for `generation`. False when it could not start (the menu says resize_thread).
bool StartResize(HWND window, uint32_t generation, bool again)
{
    gMoveDeadlineMs = NowMs() + kMoveWindowMs;
    HMODULE self = nullptr;   // the thread's own reference: the module outlives it
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&ResizeThread), &self)) self = nullptr;
    auto* request = new (std::nothrow) ResizeRequest{window, generation, gMoveAttempts.load(), self, again};
    gResizeThreads.fetch_add(1);
    HANDLE thread = request && self ? CreateThread(nullptr, 0, ResizeThread, request, 0, nullptr) : nullptr;
    if (thread) { CloseHandle(thread); return true; }
    gResizeThreads.fetch_sub(1);
    delete request;
    if (self) FreeLibrary(self);
    gMoveDeadlineMs = 0;
    std::lock_guard lock(gHost.mutex);
    gHost.moveReason = "resize_thread";
    return false;
}
}

void RequestResize(HWND window, uint32_t generation) noexcept
{
    try {
        // Once per generation, for the first proxy that asks (the game's main chain).
        uint32_t asked = gResizeGeneration.load();
        if (asked == generation || !gResizeGeneration.compare_exchange_strong(asked, generation)) return;
        if (generation != gSwitchGeneration.load() || !window) return;
        StartResize(window, generation, false);
    } catch (...) {}
}

bool RequestResizeAgain(HWND window, uint32_t generation) noexcept
{
    try {
        if (generation != gSwitchGeneration.load() || !window) return true;   // nothing left to ask for
        if (gResizeThreads.load()) return false;
        StartResize(window, generation, true);
        return true;
    } catch (...) {
        return true;
    }
}

// ---------------------------------------------------------------- takeover.1: the context before the move
void BeginLivePrepare(IUnknown* queue) noexcept
{
    try {
        ComPtr<ID3D12Device> device;
        if (!gEnabled.load() || optiscaler_host::Detected() || !QueueDevice(queue, device)
            || DeviceUnavailable(device.Get())) return;
        xefg_swapchain_handle_t stale = nullptr;
        {
            std::lock_guard lock(gPrepare.mutex);
            if (gPrepare.state == LivePrepare::State::eRunning) return;
            // Made, or refused, for this device: the move reads that.
            if (gPrepare.state != LivePrepare::State::eNone && gPrepare.device.Get() == device.Get()) return;
            stale = std::exchange(gPrepare.fg, nullptr);   // another device's (the game made a new one)
            gPrepare.state = LivePrepare::State::eRunning;
            gPrepare.abandoned = false;
            gPrepare.device = device;
            gPrepare.reason.clear();
        }
        gPrepareRunning = true;
        DestroyLiveContext(stale, "device_changed");
        HMODULE self = nullptr;   // the thread's own reference: the module outlives it
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&PrepareThread), &self)) self = nullptr;
        auto* job = new (std::nothrow) PrepareJob{device, self};
        HANDLE thread = job && self ? CreateThread(nullptr, 0, PrepareThread, job, 0, nullptr) : nullptr;
        if (thread) { CloseHandle(thread); return; }
        delete job;
        if (self) FreeLibrary(self);
        // No worker: the move makes the context itself (EnsureLivePrepared).
        {
            std::lock_guard lock(gPrepare.mutex);
            gPrepare.state = LivePrepare::State::eNone;
            gPrepare.device.Reset();
        }
        gPrepareRunning = false;
        gPrepare.changed.notify_all();
    } catch (...) {}
}

bool LivePrepareRunning() noexcept { return gPrepareRunning.load(); }

bool EnsureLivePrepared(IUnknown* queue, std::string& reason) noexcept
{
    try {
        ComPtr<ID3D12Device> device;
        if (!QueueDevice(queue, device)) { reason = "not_d3d12"; return false; }
        if (DeviceUnavailable(device.Get())) { reason = "device_removed"; return false; }
        xefg_swapchain_handle_t stale = nullptr;
        {
            std::unique_lock lock(gPrepare.mutex);
            // The worker waits on nothing of the game's, so it ends by itself; a move does not outwait it for ever.
            if (!gPrepare.changed.wait_for(lock, std::chrono::milliseconds(xess_live_move::kPrepareJoinMs),
                    [] { return gPrepare.state != LivePrepare::State::eRunning; })) {
                reason = "prepare_timeout";
                return false;
            }
            if (gPrepare.device.Get() == device.Get()) {
                if (gPrepare.state == LivePrepare::State::eReady) return true;
                if (gPrepare.state == LivePrepare::State::eFailed) {
                    reason = gPrepare.reason.empty() ? "prepare_failed" : gPrepare.reason;
                    return false;
                }
            }
            // None, or another device's: made here, on the game's thread, as the takeover itself did before.
            stale = std::exchange(gPrepare.fg, nullptr);
            gPrepare.state = LivePrepare::State::eRunning;
            gPrepare.abandoned = false;
            gPrepare.device = device;
            gPrepare.reason.clear();
        }
        gPrepareRunning = true;
        DestroyLiveContext(stale, "device_changed");
        RunLivePrepare(device.Get(), false);
        std::lock_guard lock(gPrepare.mutex);
        if (gPrepare.state == LivePrepare::State::eReady && gPrepare.device.Get() == device.Get()) return true;
        reason = gPrepare.reason.empty() ? "prepare_failed" : gPrepare.reason;
        return false;
    } catch (...) {
        reason = "prepare_exception";
        return false;
    }
}

void HoldForMove(uint32_t generation, bool first) noexcept
{
    try {
        if (generation != gSwitchGeneration.load()) return;
        gMoveDeadlineMs = NowMs() + kMoveWindowMs;
        if (first) {
            Log("d3d12_live_move_begin", "\"route\":\"back_buffers\",\"generation\":" + std::to_string(generation) +
                ",\"dlssg_on\":" + (gDlssgApplied.load() ? "true" : "false"));
            std::lock_guard lock(gHost.mutex);
            gHost.moveReason.clear();
        }
    } catch (...) {}
}

bool DlssgOn() noexcept { return gDlssgApplied.load(); }

bool LivePreflight(HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, std::string& reason) noexcept
{
    try {
        if (const char* refused = Refusal(window, desc, nullptr)) { reason = refused; return false; }
        // takeover.1: the pair loads on BeginLivePrepare's worker, not in the game's Present. Until that was tried,
        // the prepared context's result (EnsureLivePrepared, before the chain is released) says the same.
        if (!gRuntimeTried.load()) return true;
        Runtime& rt = LoadRuntime();
        if (!rt.ready) { reason = rt.reason; return false; }
        return true;
    } catch (...) {
        reason = "preflight_exception";
        return false;
    }
}

void MoveAttempt() noexcept { gMoveAttempts.fetch_add(1); }

void MoveResult(Move move, const char* refused, bool retried) noexcept
{
    try {
        const char* direction = move == Move::eToXefg ? "to_xefg" : "to_native";
        Log("d3d12_live_move", std::string("\"direction\":\"") + direction + "\",\"moved\":" + (refused ? "false" : "true") +
            (refused ? std::string(",\"reason\":\"") + refused + "\"" : std::string()) +
            (retried ? ",\"recreated\":true" : "") + ",\"generation\":" + std::to_string(gSwitchGeneration.load()));
        if (refused && retried) gMoveBlockedGeneration = gSwitchGeneration.load();
        // A native chain again (moved back, or kept when XeFG's failed): switching on moves it once more.
        if ((move == Move::eToNative) == !refused) gNativeBeforeOn = true;
        gMoveDeadlineMs = 0;
        WantDlssgRelease(false);   // xemfglive.6: the game's own DLSS-G requests keep their retention again
        // takeover.1: no move to XeFG is under way any more, so a context made for one goes (a later move, in the
        // game's own resize, makes its own).
        if (refused && move == Move::eToXefg) DiscardLivePrepared("move_refused");
        std::lock_guard lock(gHost.mutex);
        gHost.moveReason = refused ? refused : "";
    } catch (...) {}
}

void MoveRetry(Move move, const char* refused, uint32_t tries, uint32_t generation) noexcept
{
    try {
        if (generation != gSwitchGeneration.load()) return;
        gMoveDeadlineMs = NowMs() + kMoveWindowMs;   // still "switching", the game's DLSS-G still held
        // The first three refusals and every 30th after them: a busy second is a hundred Presents and more.
        if (tries > 3 && tries % 30) return;
        Log("d3d12_live_move_retry", std::string("\"direction\":\"") + (move == Move::eToXefg ? "to_xefg" : "to_native") +
            "\",\"reason\":\"" + (refused ? refused : "") + "\",\"tries\":" + std::to_string(tries) +
            ",\"generation\":" + std::to_string(generation));
    } catch (...) {}
}

void MoveTiming(Move move, const char* route, const MoveTimes& times, bool moved) noexcept
{
    try {
        const uint32_t inside = times.drained + times.prepared + times.released + times.created + times.adopted;
        Log("d3d12_live_move_timing", std::string("\"direction\":\"") + (move == Move::eToXefg ? "to_xefg" : "to_native") +
            "\",\"route\":\"" + (route ? route : "") + "\",\"moved\":" + (moved ? "true" : "false") +
            ",\"waited_ms\":" + std::to_string(times.waited) + ",\"drained_ms\":" + std::to_string(times.drained) +
            ",\"prepared_ms\":" + std::to_string(times.prepared) + ",\"released_ms\":" + std::to_string(times.released) +
            ",\"created_ms\":" + std::to_string(times.created) + ",\"adopted_ms\":" + std::to_string(times.adopted) +
            ",\"move_ms\":" + std::to_string(inside) + ",\"generation\":" + std::to_string(gSwitchGeneration.load()));
    } catch (...) {}
}

void DlssgApplied(bool on) noexcept
{
    if (on) gDlssgEverApplied = true;
    if (gDlssgApplied.exchange(on) != on) Log("d3d12_dlssg_applied", std::string("\"on\":") + (on ? "true" : "false"));
}

void NativeChainReleased() noexcept
{
    if (!gDlssgEverApplied.load()) return;
    // xemfglive.6: no live feature, exactly: a later On re-creates DLSS-G from that release.
    if (DlssgReleased()) {
        Log("d3d12_dlssg_released", "\"why\":\"live_move\",\"generation\":" + std::to_string(gSwitchGeneration.load()));
        return;
    }
    if (!gDlssgRetired.exchange(true)) {
        const auto liveness = ampere_backend::ReadFrameGenerationLiveness();
        Log("d3d12_dlssg_retired", "\"why\":\"live_move\",\"until\":\"restart\",\"live_features\":" +
            std::to_string(liveness.liveFeatures) + ",\"creates_in_flight\":" + std::to_string(liveness.createsInFlight) +
            ",\"tracker_exact\":" + (liveness.exact ? "true" : "false") + ",\"generation\":" +
            std::to_string(gSwitchGeneration.load()));
    }
}

void WantDlssgRelease(bool want) noexcept
{
    if (gDlssgReleaseWanted.exchange(want) != want)
        Log("d3d12_dlssg_release_wanted", std::string("\"want\":") + (want ? "true" : "false"));
}

bool DlssgReleaseWanted() noexcept { return gDlssgReleaseWanted.load(); }

bool DlssgEverApplied() noexcept { return gDlssgEverApplied.load(); }

bool DlssgReleased() noexcept { return ampere_backend::FrameGenerationQuiescent(); }

void LogVideoMemory(IUnknown* queue, const char* point) noexcept
{
    try {
        ComPtr<ID3D12CommandQueue> native;
        ComPtr<ID3D12Device> device;
        if (!queue || !point || !single_overlay::native::Unwrap(queue, native) || !native
            || FAILED(native->GetDevice(IID_PPV_ARGS(&device))) || !device) return;
        // A system factory, as the takeover's: a factory proxy above us adds nothing to an adapter query.
        using CreateFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
        const HMODULE dxgi = single_module::LoadSystemModule(L"dxgi.dll");
        auto create = dxgi ? reinterpret_cast<CreateFactory2>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter3> adapter;
        if (!create || FAILED(create(0, IID_PPV_ARGS(&factory))) || !factory
            || FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) || !adapter) return;
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
        if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))
            || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal))) return;
        const auto mib = [](UINT64 bytes) { return std::to_string(bytes >> 20); };
        Log("d3d12_live_move_vram", std::string("\"point\":\"") + point + "\",\"local_mib\":" + mib(local.CurrentUsage) +
            ",\"local_budget_mib\":" + mib(local.Budget) + ",\"non_local_mib\":" + mib(nonLocal.CurrentUsage) +
            ",\"dlssg_released\":" + (DlssgReleased() ? "true" : "false") +
            ",\"generation\":" + std::to_string(gSwitchGeneration.load()));
    } catch (...) {}
}

void ChainResized(IDXGISwapChain* key, bool sameQueue) noexcept
{
    try {
        void* fg = nullptr;
        {
            std::lock_guard lock(gHost.mutex);
            auto chain = FindLocked(key);
            if (!chain || FAILED(gRemovedPresent.load())) return;
            // Even a same-size resize replaces the buffers behind previously accepted tags.
            if (chain == ActiveLocked()) ResetInputRouteLocked();
            chain->queueReassigned |= !sameQueue;
            chain->refreshSize = true;
            chain->generating = chain->dynamicOff = chain->dynamicRan = false;
            fg = chain->fg;
        }
        if (fg) sdk_pacing::RecheckCapacity(fg);
    } catch (...) {}
}

HRESULT RemovedPresentResult() noexcept { return gRemovedPresent.load(); }

PresentTicket BeforePresent(IDXGISwapChain* key, bool partial) noexcept
{
    try {
        const uint64_t now = NowMs();
        std::lock_guard lock(gHost.mutex);
        auto chain = FindLocked(key);
        if (!chain || !chain->fg || FAILED(gRemovedPresent.load())) return {};
        Runtime& rt = gRuntime;
        if (chain != ActiveLocked()) {
            // Tags are submitted only to the newest chain. An older window can
            // still present, but must not consume that chain's token or inputs.
            xess_mod::VulkanHostCallScope scope;
            chain->control.Stop(rt, chain->fg, XEFG_SWAPCHAIN_RESULT_SUCCESS);
            return {chain->generation, 0, 0, gSwitchGeneration.load(), false};
        }
        uint32_t pending[kRing]{};
        const size_t count = gHost.ring.Pending(gHost.ids.Last(), pending, kRing);
        const uint32_t id = xemfg_standalone::PresentId(gHost.ids.Last(), gHost.markerPresentId, pending, count);
        gHost.markerPresentId = 0;
        const int64_t ticks = Now();
        const float frameMs = float(Milliseconds(ticks - chain->lastPresent));
        chain->lastPresent = ticks;
        // The output aspect after the game's ResizeBuffers (XeFG's proxy resizes itself).
        if (chain->refreshSize || (chain->presents % 120) == 0) {
            DXGI_SWAP_CHAIN_DESC desc{};
            if (SUCCEEDED(key->GetDesc(&desc)) && desc.BufferDesc.Width && desc.BufferDesc.Height) {
                chain->width = desc.BufferDesc.Width;
                chain->height = desc.BufferDesc.Height;
                chain->refreshSize = false;
            }
        }
        const auto* record = gHost.ring.Find(id);
        xemfg_standalone::GenerationInputs inputs;
        inputs.enabled = gEnabled.load();
        inputs.queueReassigned = chain->queueReassigned;
        inputs.partial = partial;
        inputs.depth = record && record->depth;
        inputs.motion = record && record->motion;
        inputs.sizesMatch = !record || (record->depthWidth == record->motionWidth && record->depthHeight == record->motionHeight);
        inputs.dlssgSeen = gDlssgSeen.load();
        inputs.gameFrameGeneration = gGameFrameGeneration.load();
        inputs.fsrFrameGeneration = gFsrFrameGeneration.load();
        const char* why = xemfg_standalone::WhyNotGenerating(inputs);
        if (!why && chain->refreshSize) why = "resize_dimensions";
        if (!why && record && !xemfg_standalone::OverlaysCurrent(*record, BlockHudless())) why = "withdrawn_overlay";
        if (!why && record && gHost.viewport != UINT32_MAX && !xemfg_standalone::AcceptsView(record, gHost.viewport))
            why = "different_viewport";
        // xemfglive.1: a chain moved while the game's DLSS-G was applied On generates once the hold reached the provider.
        if (chain->awaitDlssgOff && !gDlssgApplied.load()) chain->awaitDlssgOff = false;
        if (!why && chain->awaitDlssgOff) why = "dlssg_still_on";
        bool tagged = false;
        xess_mod::VulkanHostCallScope scope;
        if (!why) {
            const bool inverted = record->depthInvertedKnown ? record->depthInverted : chain->invertedDepth;
            if (record->depthInvertedKnown && record->depthInverted != chain->invertedDepth && !chain->conventionLogged) {
                chain->conventionLogged = true;
                Log("d3d12_depth_convention", std::string("\"inputs_inverted\":") + (record->depthInverted ? "true" : "false") +
                    ",\"chain_inverted\":" + (chain->invertedDepth ? "true" : "false") + ",\"applies\":\"next_chain\"");
            }
            xefg_swapchain_frame_constant_data_t constants{};
            const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            memcpy(constants.viewMatrix, identity, sizeof(identity));
            const float aspect = chain->height ? float(chain->width) / float(chain->height) : 1.0f;
            xemfg_standalone::Projection(aspect, record->cameraNear, record->cameraFar, record->cameraVerticalFov, inverted,
                                         constants.projectionMatrix);
            constants.jitterOffsetX = record->jitterX;
            constants.jitterOffsetY = record->jitterY;
            auto scale = std::make_pair(record->motionScaleX, record->motionScaleY);
            if (record->motionNormalized)
                scale = xemfg_standalone::StreamlineMotionScale(record->motionScaleX, record->motionScaleY, record->motionWidth,
                                                                record->motionHeight);
            constants.motionVectorScaleX = scale.first;
            constants.motionVectorScaleY = scale.second;
            constants.resetHistory = record->reset ? 1 : 0;
            constants.frameRenderTime = record->frameTimeMs > 0 ? record->frameTimeMs : frameMs;
            tagged = rt.xefgSwapChainTagFrameConstants(chain->fg, id, &constants) == XEFG_SWAPCHAIN_RESULT_SUCCESS;
            if (!tagged) why = "constants";
        }
        // Dynamic MFG picks this frame's count, up to the frames set (1 = generation off, 1X: XeFG keeps its
        // count and comes back on in microseconds). It runs while XeFG could generate; when generation comes back
        // (the game's switch, inputs) its averages start over and what it learned stays.
        uint32_t frames = gFrames.load();
        bool dynamicOff = false;
        const double sleepMs = Milliseconds(gHost.frameSleepTicks);
        gHost.frameSleepTicks = 0;
        // fgoff.1: the menu's Off holds XeFG at 1X the way Dynamic's 1X does (its count kept, back on in microseconds).
        const bool fixedOff = gOff.load();
        if (!why && gHost.dynamic.enabled && !fixedOff) {
            if (!chain->dynamicRan) chain->dynamic.Restart();
            if (!chain->refreshCheckedMs || now - chain->refreshCheckedMs >= 2000) {
                chain->refreshCheckedMs = now;
                chain->refreshHz = xemfg_standalone::WindowRefreshHz(chain->window);
            }
            xemfg_standalone::DynamicFrames::Frame frame;
            frame.nowMs = Milliseconds(ticks);
            frame.frameMs = frameMs;
            frame.sleepMs = sleepMs;
            frame.presentMs = chain->lastPresentMs;
            frame.refreshFps = double(chain->refreshHz);
            frame.focus = xemfg_standalone::WindowFocus(chain->window);
            frame.frames = chain->dynamicOff ? 1 : chain->control.frames ? chain->control.frames : frames;
            auto settings = gHost.dynamic;
            settings.maxFrames = frames;
            settings.limitFps = gFpsLimit.load();
            const uint32_t wanted = chain->dynamic.Update(frame, settings);
            if (chain->dynamic.Changed() || now - chain->dynamicLogMs >= 5000) {
                chain->dynamicLogMs = now;
                Log("xemfg_dynamic", "\"api\":\"d3d12\"," + chain->dynamic.Describe(frame.frames, wanted));
            }
            dynamicOff = wanted <= 1;
            if (!dynamicOff) frames = wanted;
            chain->dynamicRan = true;
            // autofps.1: DLSS 5 Auto follows this target while there is one (frame_gen_target.h); 1X counts when allowed.
            frame_gen_target::Publish(frame_gen_target::Source::eXemfg, chain->dynamic.TargetFps() > 0.0, float(chain->dynamic.TargetFps()),
                settings.allow1x && !chain->dynamic.CapActive() ? 1u : 2u, settings.maxFrames);
        } else {
            if (!gHost.dynamic.enabled && chain->dynamic.Active()) chain->dynamic.Reset();
            chain->dynamicRan = false;
            frame_gen_target::Publish(frame_gen_target::Source::eXemfg, false, 0.0f, 0, 0);
            if (!why && fixedOff) dynamicOff = true;
        }
        const char* refused = chain->control.Apply(rt, chain->fg, why || dynamicOff ? 0u : frames, !why && !dynamicOff, id,
            XEFG_SWAPCHAIN_RESULT_SUCCESS, XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT);
        if (refused) {
            why = refused;
            chain->dynamicRan = dynamicOff = false;
            frame_gen_target::Publish(frame_gen_target::Source::eXemfg, false, 0.0f, 0, 0);
        }
        const bool enabled = chain->control.Generating();
        chain->dynamicOff = dynamicOff;
        if (!MarkersRecent(now)) {
            Marker(id, XELL_SIMULATION_END);
            Marker(id, XELL_RENDERSUBMIT_START);
            Marker(id, XELL_RENDERSUBMIT_END);
            Marker(id, XELL_PRESENT_START);
        }
        chain->presentingId = id;
        if (why != chain->lastWhy && (!why || !chain->lastWhy || strcmp(why, chain->lastWhy))) {
            Log("d3d12_generation", std::string("\"frame\":") + std::to_string(id) + ",\"generating\":" + (enabled ? "true" : "false") +
                (why ? std::string(",\"why\":\"") + why + "\"" : std::string()) + ",\"source\":\"" +
                xemfg_standalone::SourceName(record ? record->source : Source::eNone) + "\"");
            chain->lastWhy = why;
        }
        chain->generating = enabled;
        gHost.reason = why ? why : "";
        chain->presentStart = Now();
        // pacerfix.1: the low-latency pacing times the game thread's wait in XeFG's Present (EndGamePresent in AfterPresent).
        // pacerfix.2: on this context, whose flip queue takes the wait as evidence.
        sdk_pacing::BeginGamePresent(chain->fg);
        return {chain->generation, ++chain->sequence, id, gSwitchGeneration.load(), enabled};
    } catch (...) { return {}; }
}

void AfterPresent(IDXGISwapChain* key, HRESULT result, PresentTicket ticket) noexcept
{
    // pacerfix.1: first, before the host's lock (its wait is not the Present's), and before the sleep point below.
    if (ticket.sequence) sdk_pacing::EndGamePresent();
    if (!ticket.chain) return;
    try {
        using xemfg_standalone::ClassifyPresent, xemfg_standalone::PresentOutcome, xemfg_standalone::PresentReason;
        uint32_t next = 0;
        bool sleep = false;
        xell_context_handle_t xell = nullptr;
        {
            const uint64_t now = NowMs();
            std::unique_lock lock(gHost.mutex);
            auto chain = FindLocked(key);
            if (!chain || !chain->fg || chain->generation != ticket.chain) return;
            const bool current = ticket.Current(chain->generation, chain->sequence, chain->presentingId);
            const uint32_t id = ticket.frame;
            const auto outcome = ClassifyPresent(result);
            if (outcome != PresentOutcome::eAccepted) {
                const bool first = chain->failures.Begin(ticket, result);
                const bool query = outcome == PresentOutcome::eFailed || outcome == PresentOutcome::eRemoved;
                // Capture the failed generation before dropping the frame or releasing the lock.
                const auto queue = chain->queueReassigned ? uintptr_t{} : chain->queueIdentity;
                ComPtr<ID3D12Device> device;
                if (query) device = gHost.xellDevice;
                if (outcome == PresentOutcome::eRemoved) {
                    HRESULT good = S_OK;
                    gRemovedPresent.compare_exchange_strong(good, result);
                }
                if (current || outcome == PresentOutcome::eRemoved) {
                    if (current && !query && !MarkersRecent(now)) Marker(id, XELL_PRESENT_END);
                    ResetInputRouteLocked(); // discards the outstanding id exactly once
                    gHost.reason = PresentReason(outcome);
                }
                if (!query) return;
                lock.unlock();
                const HRESULT removal = device ? device->GetDeviceRemovedReason() : S_OK;
                lock.lock();
                const bool lost = chain->failures.Confirm(result, removal, first);
                // No context teardown here. A retired device cannot poison a replacement.
                if (lost && device && gHost.xellDevice.Get() == device.Get()) {
                    HRESULT good = S_OK;
                    gRemovedPresent.compare_exchange_strong(good, result);
                    ResetInputRouteLocked();
                    gHost.fps = {};
                    gHost.reason = "device_removed";
                    frame_gen_target::Publish(frame_gen_target::Source::eXemfg, false, 0.0f, 0, 0);
                }
                lock.unlock();
                if (first || lost)
                    Log("d3d12_present_failure", "\"chain_generation\":" + std::to_string(ticket.chain) +
                        ",\"switch_generation\":" + std::to_string(ticket.move) + ",\"frame\":" + std::to_string(id) +
                        ",\"tick_ms\":" + std::to_string(now) + ",\"queue\":" + std::to_string(queue) +
                        ",\"generating\":" + (ticket.generating ? "true" : "false") +
                        ",\"first\":" + (first ? "true" : "false") + ",\"hresult\":" + std::to_string(result) +
                        ",\"removal_queried\":" + (device ? "true" : "false") +
                        ",\"removal_reason\":" + std::to_string(removal) + ",\"reason\":\"" +
                        PresentReason(ClassifyPresent(result, removal)) + "\"");
                return;
            }
            if (!current || chain != ActiveLocked()) return;
            chain->presentingId = 0;
            const bool markers = MarkersRecent(now);
            if (!markers) Marker(id, XELL_PRESENT_END);
            gHost.ids.Presented(id);
            ++chain->presents;
            ++gBasePresents;
            gHost.fps.Add(now, gBasePresents.load(), sdk_pacing::OutputPresents());
            if (chain->presentStart) {
                gHost.presentTicks += Now() - chain->presentStart;
                chain->lastPresentMs = Milliseconds(Now() - chain->presentStart);   // Dynamic MFG's wait
            }
            chain->presentStart = 0;
            ++gHost.intervalPresents;
            if ((chain->presents & 63) == 1) {
                xess_mod::VulkanHostCallScope scope;
                gRuntime.xefgSwapChainGetLastPresentStatus(chain->fg, &chain->status);
            }
            if (chain->presents == 1 || (chain->presents % 600) == 0) {
                // Where the frame's time goes, per base frame over the interval.
                const double frames = double(std::max<uint32_t>(gHost.intervalPresents, 1));
                char timing[160]{};
                snprintf(timing, sizeof(timing), ",\"present_ms\":%.3f,\"xell_sleep_ms\":%.3f", Milliseconds(gHost.presentTicks) / frames,
                         Milliseconds(gHost.sleepTicks) / frames);
                Log("d3d12_present", "\"presents\":" + std::to_string(chain->presents) + ",\"generating\":" +
                    (chain->generating ? "true" : "false") + ",\"frames_presented\":" + std::to_string(chain->status.framesPresented) +
                    ",\"fg_result\":" + std::to_string(int(chain->status.frameGenResult)) + ",\"hresult\":" + std::to_string(result) +
                    ",\"source\":\"" + xemfg_standalone::SourceName(gHost.lastSource) + "\"" + timing +
                    ",\"game_markers\":" + std::to_string(gHost.markers) + ",\"reflex_sleeps_to_xell\":" + std::to_string(gHost.reflexSleeps) +
                    ",\"own_xell_sleeps\":" + std::to_string(gHost.ownSleeps) + ",\"interval_presents\":" + std::to_string(gHost.intervalPresents) +
                    ",\"game_thread\":" + std::to_string(GetCurrentThreadId()) +   // names a fault's thread
                    ",\"streamline_refused\":" + std::to_string(gHost.streamlineRefused));
                gHost.markers = gHost.reflexSleeps = gHost.ownSleeps = 0;
                gHost.streamlineRefused = 0;
                gHost.presentTicks = gHost.sleepTicks = 0;
                gHost.intervalPresents = 0;
            }
            next = id + 1;
            // The next frame starts here unless the game names its frames itself.
            if (!markers) {
                sleep = !GameSleeps(now);
                xell = gHost.xell;
                if (sleep) ApplyFpsLimitLocked();
            }
        }
        // Never under the host's lock: XeLL's sleep waits for the GPU and other threads keep tagging.
        if (xell && sleep) {
            const int64_t start = Now();
            {
                xess_mod::VulkanHostCallScope scope;
                gRuntime.xellSleep(xell, next);
            }
            std::lock_guard lock(gHost.mutex);
            gHost.sleepTicks += Now() - start;
            gHost.frameSleepTicks += Now() - start;
            ++gHost.ownSleeps;
        }
        // latency.1: the low-latency pacing's sleep, after XeLL's and before the next frame's simulation starts.
        // pacerfix.2: the host's own fallback point, not the game's: sized by the real frame's own hold.
        if (xell && sleep) sdk_pacing::SleepBeforeInput(false);
        if (xell) { std::lock_guard lock(gHost.mutex); Marker(next, XELL_SIMULATION_START); }
    } catch (...) {}
}

// ---------------------------------------------------------------- Streamline inputs
namespace
{
// Logs a Streamline call whose token mapped to no frame (host lock held).
void NoteStreamlineRefusedLocked(const char* call, uint32_t token)
{
    ++gHost.streamlineRefused;
    gHost.ids.Refused(token);
    if (gHost.streamlineRefusedLogs++ >= 8) return;
    Log("d3d12_streamline_refused", std::string("\"call\":\"") + call + "\",\"token\":" + std::to_string(token) +
        ",\"offset\":" + std::to_string(gHost.ids.Offset()) + ",\"last_presented\":" + std::to_string(gHost.ids.Last()) +
        ",\"render_token\":" + std::to_string(gHost.renderToken) + ",\"present_token\":" + std::to_string(gHost.presentToken) +
        ",\"latest_token\":" + std::to_string(gHost.latestToken));
}
// idanchor.1: the id of the frame a present-start marker names (FrameIds::FromPresentToken); logs the first anchors
// (host lock held).
uint32_t PresentIdFromTokenLocked(uint32_t token)
{
    const int64_t offset = gHost.ids.Offset();
    const uint64_t anchors = gHost.ids.Anchors();
    const uint32_t id = gHost.ids.FromPresentToken(token);
    if (gHost.ids.Anchors() != anchors) {
        // Queued Streamline inputs belonged to the old offset. A fallback tagged
        // against the actual next present remains valid.
        gHost.ring.ForgetStreamline();
        gHost.constants.Clear();
        gHost.markerBuildId = 0;
    }
    if (gHost.ids.Anchors() != anchors && gHost.anchorLogs++ < 8)
        Log("d3d12_frame_ids_anchored", std::string("\"token\":") + std::to_string(token) + ",\"offset\":" +
            std::to_string(offset) + ",\"new_offset\":" + std::to_string(gHost.ids.Offset()) + ",\"id\":" + std::to_string(id) +
            ",\"render_token\":" + std::to_string(gHost.renderToken) + ",\"latest_token\":" + std::to_string(gHost.latestToken) +
            ",\"streamline_refused\":" + std::to_string(gHost.streamlineRefused));
    return id;
}
}

namespace
{
bool AcceptViewportLocked(uint32_t viewport) noexcept
{
    if (viewport == UINT32_MAX) return false;
    if (gHost.viewport == UINT32_MAX || gHost.viewport == viewport) return true;
    if (!gHost.ring.ViewDrained(gHost.ids.Last(), NowMs(), gHost.streamlineMs)) return false;
    gHost.viewport = UINT32_MAX;
    gHost.constants.Clear();
    gHost.streamlineMs = 0;
    return true;
}
}

void StreamlineTags(uint32_t viewport, bool framed, uint32_t frame, const sl::ResourceTag* tags, uint32_t count,
    void* commandList) noexcept
{
    if (!tags || !count || count > 1024 || !Wanted()) return;
    try {
        std::lock_guard lock(gHost.mutex);
        auto chain = ActiveLocked();
        if (!chain || !chain->fg || chain->queueReassigned || chain->control.restart) return;
        if (!AcceptViewportLocked(viewport)) return;
        // tagframe.1: a legacy tag belongs to the frame being rendered (standalone_policy.h LegacyTagToken).
        const bool renderMarkers = gHost.renderMarkersMs && NowMs() - gHost.renderMarkersMs < 1000;
        const uint32_t token = framed ? frame
            : xemfg_standalone::LegacyTagToken(gHost.latestToken, gHost.renderToken, renderMarkers);
        if (!framed && gHost.legacyTagLogs < 4 && token) {
            ++gHost.legacyTagLogs;
            Log("d3d12_streamline_legacy_tags", "\"token\":" + std::to_string(token) + ",\"render_token\":" +
                std::to_string(gHost.renderToken) + ",\"latest_token\":" + std::to_string(gHost.latestToken) +
                ",\"route\":\"" + (renderMarkers && gHost.renderToken ? "render_submit" : "latest") + "\"");
        }
        if (!token && !framed) return;
        if (framed && frame > gHost.latestToken) gHost.latestToken = frame;
        const uint32_t id = gHost.ids.FromToken(token);
        if (!id) { NoteStreamlineRefusedLocked("tags", token); return; }
        if (!xemfg_standalone::AcceptsView(gHost.ring.Find(id), viewport)) return;
        using xemfg_standalone::SlInput;
        ComPtr<ID3D12GraphicsCommandList> list;
        bool triedList = false;
        const bool block = BlockHudless();
        // A single slSetTag call can put UI before depth. Establish whose view
        // the motion/depth pair belongs to before adding optional composition.
        // A HUD-only call cannot claim a view or displace an upscaler frame.
        for (int pass = 0; pass < 2; ++pass) {
            for (uint32_t i = 0; i < count; ++i) {
                const auto& tag = tags[i];
                SlInput kind;
                xefg_swapchain_resource_type_t type;
                if (tag.type == sl::kBufferTypeDepth) { kind = SlInput::eDepth; type = XEFG_SWAPCHAIN_RES_DEPTH; }
                else if (tag.type == sl::kBufferTypeMotionVectors) { kind = SlInput::eMotion; type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR; }
                else if (tag.type == sl::kBufferTypeHUDLessColor) { kind = SlInput::eHudless; type = XEFG_SWAPCHAIN_RES_HUDLESS_COLOR; }
                else if (tag.type == sl::kBufferTypeUIColorAndAlpha) { kind = SlInput::eUi; type = XEFG_SWAPCHAIN_RES_UI; }
                else continue;
                const bool overlay = xemfg_standalone::OverlayTag(kind);
                if (overlay != (pass != 0)) continue;
                auto* previous = gHost.ring.Find(id);
                if (overlay && !xemfg_standalone::OverlayView(previous, gHost.viewport, viewport)) continue;
                const auto* resource = tag.resource;
                xemfg_standalone::Area area{};
                const auto submit = [&]() {
                    // Streamline also describes Vulkan handles here. Never treat
                    // those handles or their command buffer as COM interfaces.
                    if ((overlay && block) || !resource || !resource->native || resource->state == UINT_MAX
                        || resource->view || resource->memory || resource->type != sl::ResourceType::eTex2d) return false;
                    ComPtr<ID3D12Resource> native;
                    if (!single_overlay::native::Unwrap(static_cast<IUnknown*>(resource->native), native) || !native) return false;
                    const auto desc = native->GetDesc();
                    if (desc.Width > UINT32_MAX) return false;
                    area = xemfg_standalone::TagArea(tag.extent.left, tag.extent.top, tag.extent.width, tag.extent.height,
                                                    uint32_t(desc.Width), desc.Height);
                    if (!area.width || !area.height) return false;
                    if (overlay && (area.width != chain->width || area.height != chain->height)) return false;
                    const auto validity = xemfg_standalone::StreamlineValidity(uint32_t(tag.lifecycle), commandList != nullptr);
                    if (!triedList && validity == xemfg_standalone::Validity::eOnlyNow) {
                        list = NativeList(commandList);
                        triedList = true;
                    }
                    return validity != xemfg_standalone::Validity::eSkip && Tag(*chain, list.Get(), id, type, native.Get(),
                        area, resource->state, validity == xemfg_standalone::Validity::eOnlyNow);
                };
                if (!submit()) {
                    xemfg_standalone::WithdrawTag(previous, viewport, kind);
                    continue;
                }
                auto& record = gHost.ring.At(id);
                if (overlay) {
                    xemfg_standalone::OverlayResult(record, viewport, kind, true);
                    continue;
                }
                xemfg_standalone::Claim(record, Source::eStreamline);
                record.viewport = viewport;
                if (const auto* constants = gHost.constants.Find(id))
                    xemfg_standalone::SetStreamlineConstants(record, *constants);
                if (kind == SlInput::eDepth) { record.depth = true; record.depthWidth = area.width; record.depthHeight = area.height; }
                else { record.motion = true; record.motionWidth = area.width; record.motionHeight = area.height; }
            }
        }
        const auto* inputs = gHost.ring.Find(id);
        if (inputs && inputs->source == Source::eStreamline && inputs->depth && inputs->motion
            && inputs->depthWidth == inputs->motionWidth && inputs->depthHeight == inputs->motionHeight) {
            if (gHost.viewport == UINT32_MAX) gHost.viewport = viewport;
            if (!gHost.streamlineMs || NowMs() - gHost.streamlineMs >= 1000) ++gInputFrames;
            gHost.streamlineMs = NowMs();
            LogSource(Source::eStreamline);
        }
    } catch (...) {}
}

void StreamlineConstants(const sl::Constants& constants, uint32_t frame, uint32_t viewport) noexcept
{
    if (!Wanted()) return;
    try {
        std::lock_guard lock(gHost.mutex);
        if (!ActiveLocked() || !AcceptViewportLocked(viewport)) return;
        if (frame > gHost.latestToken) gHost.latestToken = frame;
        const uint32_t id = gHost.ids.FromToken(frame);
        if (!id) { NoteStreamlineRefusedLocked("constants", frame); return; }
        auto* inputs = gHost.ring.Find(id);
        if (!xemfg_standalone::AcceptsView(inputs, viewport)) return;
        auto& record = gHost.constants.At(id);
        record = xemfg_standalone::FrameRecord{};
        record.id = id;
        record.viewport = viewport;
        const auto valid = [](float value) { return std::isfinite(value) && std::fabs(value) < 1e30f; };
        record.jitterX = valid(constants.jitterOffset.x) ? constants.jitterOffset.x : 0.0f;
        record.jitterY = valid(constants.jitterOffset.y) ? constants.jitterOffset.y : 0.0f;
        record.motionScaleX = valid(constants.mvecScale.x) ? constants.mvecScale.x : 0.0f;
        record.motionScaleY = valid(constants.mvecScale.y) ? constants.mvecScale.y : 0.0f;
        record.motionNormalized = true;
        record.reset = constants.reset == sl::Boolean::eTrue;
        if (constants.depthInverted != sl::Boolean::eInvalid) {
            record.depthInvertedKnown = true;
            record.depthInverted = constants.depthInverted == sl::Boolean::eTrue;
            gObservedInverted = record.depthInverted;
        }
        record.cameraNear = valid(constants.cameraNear) ? constants.cameraNear : 0.0f;
        record.cameraFar = valid(constants.cameraFar) ? constants.cameraFar : 0.0f;
        record.cameraVerticalFov = valid(constants.cameraFOV) ? constants.cameraFOV : 0.0f;
        if (inputs) xemfg_standalone::SetStreamlineConstants(*inputs, record);
    } catch (...) {}
}

void LatencyMarker(uint32_t marker, uint32_t frame) noexcept
{
    if (marker > XELL_PRESENT_END || !gEnabled.load()) return;
    try {
        std::lock_guard lock(gHost.mutex);
        if (!gHost.xell || !ActiveLocked()) return;
        if (frame > gHost.latestToken) gHost.latestToken = frame;
        const uint32_t id = marker == XELL_PRESENT_START ? PresentIdFromTokenLocked(frame) : gHost.ids.FromToken(frame);
        if (!id) return;
        gHost.markersMs = NowMs();
        ++gHost.markers;
        if (marker == XELL_PRESENT_START) { gHost.markerPresentId = id; gHost.presentToken = frame; }
        if (marker == XELL_RENDERSUBMIT_START) {
            gHost.markerBuildId = std::max(gHost.markerBuildId, id);
            gHost.renderMarkersMs = gHost.markersMs;
            gHost.renderToken = frame;
        }
        Marker(id, static_cast<xell_latency_marker_type_t>(marker));
    } catch (...) {}
}

bool ReplacesReflexSleep() noexcept
{
    if (!gEnabled.load()) return false;
    try {
        std::lock_guard lock(gHost.mutex);
        const auto chain = ActiveLocked();
        // Also at Dynamic MFG's 1X, which XeLL still paces (its FPS limit, the waits Dynamic MFG reads).
        return gHost.xell && chain && chain->fg && (chain->generating || chain->dynamicOff);
    } catch (...) {
        return false;
    }
}

void LatencySleep(uint32_t frame, bool slept) noexcept
{
    if (!gEnabled.load()) return;
    try {
        xell_context_handle_t xell = nullptr;
        uint32_t id = 0;
        {
            std::lock_guard lock(gHost.mutex);
            if (!gHost.xell || !ActiveLocked()) return;
            if (slept) { gHost.sleepMs = NowMs(); return; }
            id = gHost.ids.FromToken(frame);
            xell = gHost.xell;
            gHost.sleepMs = NowMs();   // the game's frames sleep here: the host adds no sleep of its own
            ApplyFpsLimitLocked();
        }
        // The game's Reflex sleep is XeLL's while XeMFG generates (ReplacesReflexSleep), or did not run (no Reflex on
        // this GPU): the frame sleeps in XeLL.
        if (xell && id) {
            const int64_t start = Now();
            {
                xess_mod::VulkanHostCallScope scope;
                gRuntime.xellSleep(xell, id);
            }
            std::lock_guard lock(gHost.mutex);
            gHost.sleepTicks += Now() - start;
            gHost.frameSleepTicks += Now() - start;
            ++gHost.reflexSleeps;
        }
        // latency.1: the low-latency pacing's sleep, after XeLL's (the game's markers follow this sleep).
        // pacerfix.2: the game's own Reflex sleep, before its input: a proven point.
        if (xell && id) sdk_pacing::SleepBeforeInput(true);
    } catch (...) {}
}

// ---------------------------------------------------------------- DLSS Super Resolution (NGX D3D12 evaluate)
// SceneFeed's frame (d3d12_host.h). As TagUpscalerFrame, with the outcome reported: the feed stands down while another
// source delivers. The frame keeps the host's synthetic camera (BeforePresent), as every upscaler-fed frame does.
SceneTag TagSceneFrame(ID3D12GraphicsCommandList* list, const scene_feed::live::FeedFrame& frame, uint64_t& submission) noexcept
{
    submission = 0;
    const bool screen = frame.screenDepth && frame.screenMotion;
    auto* const depth = screen ? frame.screenDepth : frame.depth;
    auto* const motion = screen ? frame.screenMotion : frame.motion;
    const uint32_t width = frame.width, height = frame.height;
    const bool invertedKnown = frame.reversedKnown, inverted = frame.reversed;
    if (!list || !depth || !motion || !width || !height || !Wanted()) return SceneTag::eIdle;
    try {
        const uint64_t now = NowMs();
        std::lock_guard lock(gHost.mutex);
        if (!xemfg_standalone::SourceAdmitted(Source::eScene, now, gHost.streamlineMs)) return SceneTag::eYielded;
        auto chain = ActiveLocked();
        if (!chain || !chain->fg || chain->queueReassigned || chain->control.restart) return SceneTag::eIdle;
        const uint32_t id = BuildIdLocked(now);
        auto& record = gHost.ring.At(id);
        if (record.depth && record.motion) return record.source == Source::eScene ? SceneTag::eTagged : SceneTag::eYielded;
        if (!xemfg_standalone::Claim(record, Source::eScene)) return SceneTag::eYielded;
        static uint64_t nextSubmission = 0;  // protected by gHost.mutex, independent of per-chain IDs
        submission = record.sceneSubmission = ++nextSubmission;
        xemfg_standalone::Area area;
        area.width = width;
        area.height = height;
        record.depthWidth = record.motionWidth = width;
        record.depthHeight = record.motionHeight = height;
        record.depth = Tag(*chain, list, id, XEFG_SWAPCHAIN_RES_DEPTH, depth, area,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        record.motion = Tag(*chain, list, id, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, motion, area,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        record.jitterX = frame.jitterX;
        record.jitterY = screen ? -frame.jitterY : frame.jitterY;
        record.motionScaleX = record.motionScaleY = 1.0f;   // pixels already
        record.reset = frame.reset;
        record.depthInvertedKnown = invertedKnown;
        record.depthInverted = inverted;
        record.cameraNear = record.cameraFar = record.cameraVerticalFov = record.frameTimeMs = 0.0f;
        if (invertedKnown) gObservedInverted = inverted;
        if (!record.depth || !record.motion) {
            gHost.ring.CancelScene(submission);
            return SceneTag::eIdle;
        }
        ++gInputFrames;
        LogSource(Source::eScene);
        return SceneTag::eTagged;
    } catch (...) { return SceneTag::eIdle; }
}

void CancelSceneFrame(uint64_t submission) noexcept
{
    if (!submission) return;
    try {
        std::lock_guard lock(gHost.mutex);
        gHost.ring.CancelScene(submission);
    } catch (...) {}
}

void CaptureDlssEvaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Parameter* parameters) noexcept
{
    if (!list || !parameters) return;
    // V1.8: SceneFeed reads the game's DLSS Super Resolution too (game_inputs.h), whatever this host wants.
    game_inputs::OnDlssEvaluate(list, parameters);
    // genswap.1: while the game has never set DLSS-G options and XeMFG could start here, its upscaling evaluations are
    // counted: enough of them without DLSS-G end the Streamline route (streamline_provider_policy.h BehindStreamline).
    const bool wanted = Wanted();
    const bool counting = !gDlssgSeen.load() && gUndrivenEvaluations.load() < xess_streamline_provider::kUndrivenEvaluations
        && Ready();
    if (!wanted && !counting) return;
    try {
        ID3D12Resource *depth = nullptr, *motion = nullptr, *color = nullptr, *output = nullptr;
        if (NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_Depth, &depth)) || !depth ||
            NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_MotionVectors, &motion)) || !motion ||
            NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_Color, &color)) || !color ||
            NVSDK_NGX_FAILED(parameters->Get(NVSDK_NGX_Parameter_Output, &output)) || !output)
            return;   // not an upscaling evaluation (frame generation, DLSS 5 and others carry other names)
        if (counting && gUndrivenEvaluations.fetch_add(1) + 1 == xess_streamline_provider::kUndrivenEvaluations
            && gBehindAnnounced.exchange(false))
            RouteChanged("dlssg_not_driven");
        if (!wanted) return;
        UpscalerFrame in;
        in.source = Source::eDlss;
        in.list = list;
        in.depth = depth;
        in.motion = motion;
        int flags = 0;
        bool lowRes = true;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags))) {
            in.invertedKnown = true;
            in.inverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
            lowRes = (flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
        }
        const D3D12_RESOURCE_DESC depthDesc = depth->GetDesc(), motionDesc = motion->GetDesc();
        unsigned int value = 0;
        uint32_t width = 0, height = 0;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &value))) width = value;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &value))) height = value;
        if (!width || !height) {
            if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Width, &value))) width = value;
            if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Height, &value))) height = value;
        }
        if (!width || !height) { width = uint32_t(depthDesc.Width); height = depthDesc.Height; }
        in.depthArea.width = std::min<uint32_t>(width, uint32_t(depthDesc.Width));
        in.depthArea.height = std::min<uint32_t>(height, depthDesc.Height);
        uint32_t outWidth = 0, outHeight = 0;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_OutWidth, &value))) outWidth = value;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_OutHeight, &value))) outHeight = value;
        if (lowRes || !outWidth || !outHeight) {
            in.motionArea.width = std::min<uint32_t>(in.depthArea.width, uint32_t(motionDesc.Width));
            in.motionArea.height = std::min<uint32_t>(in.depthArea.height, motionDesc.Height);
        } else {
            in.motionArea.width = std::min<uint32_t>(outWidth, uint32_t(motionDesc.Width));
            in.motionArea.height = std::min<uint32_t>(outHeight, motionDesc.Height);
        }
        float number = 0;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_X, &number))) in.jitterX = number;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Jitter_Offset_Y, &number))) in.jitterY = number;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &number)) && number != 0) in.motionScaleX = number;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &number)) && number != 0) in.motionScaleY = number;
        int reset = 0;
        if (NVSDK_NGX_SUCCEED(parameters->Get(NVSDK_NGX_Parameter_Reset, &reset))) in.reset = reset != 0;
        TagUpscalerFrame(in);
    } catch (...) {}
}

// ---------------------------------------------------------------- the game's upscaler calls (game_inputs.h, V1.8)
// XeSS Super Resolution and the FidelityFX API are hooked by the game inputs tap, which hands each call here before
// SceneFeed sees it: its depth and vectors are tagged for XeFG on the game's list, as this host's own hooks did before.
namespace
{
Source SourceOf(game_inputs::Runtime runtime) noexcept
{
    switch (runtime) {
    case game_inputs::Runtime::eXess: return Source::eXess;
    case game_inputs::Runtime::eFsr: case game_inputs::Runtime::eFsr2: case game_inputs::Runtime::eFsr3: return Source::eFsr;
    default: return Source::eNone;
    }
}

void OnGameCall(const game_inputs::Call& call) noexcept
{
    const Source source = SourceOf(call.runtime);
    if (source == Source::eNone || !call.list || !call.depth.resource || !call.motion.resource || !Wanted()) return;
    try {
        UpscalerFrame in;
        in.source = source;
        in.list = call.list;
        in.depth = call.depth.resource;
        in.motion = call.motion.resource;
        in.depthState = call.depth.state;
        in.motionState = call.motion.state;
        in.depthArea = xemfg_standalone::Area{call.depth.x, call.depth.y, call.depth.width, call.depth.height};
        in.motionArea = xemfg_standalone::Area{call.motion.x, call.motion.y, call.motion.width, call.motion.height};
        in.jitterX = call.jitterX;
        in.jitterY = call.jitterY;
        in.motionScaleX = call.motionScaleX;
        in.motionScaleY = call.motionScaleY;
        in.reset = call.reset;
        in.invertedKnown = call.flagsKnown;
        in.inverted = call.inverted;
        in.cameraNear = call.cameraNear;
        in.cameraFar = call.flagsKnown && call.infinite ? INFINITY : call.cameraFar;
        in.cameraVerticalFov = call.cameraFovY;
        in.frameTimeMs = call.frameTimeMs;
        TagUpscalerFrame(in);
    } catch (...) {}
}

// The tap places its hooks while XeMFG could run here (xemfglive.1: also while it is off but could be switched on live).
bool HooksWanted() noexcept { return Ready() && !optiscaler_host::Detected(); }

void OnGameFrameGeneration(bool on) noexcept
{
    if (gFsrFrameGeneration.exchange(on) != on)
        Log("d3d12_game_fsr_frame_generation", std::string("\"on\":") + (on ? "true" : "false"));
}

// The tap's hooks on the modules this host reads (XeSS SR on D3D12, the FidelityFX API), logged as this host's own
// hooks logged them before V1.8.
void OnUpscalerHooked(const game_inputs::HookEvent& event) noexcept
{
    try {
        const std::string module = Escape(Narrow(std::wstring(event.module)));
        if (event.runtime == game_inputs::Runtime::eXess) {
            if (event.refused)
                Log("d3d12_upscaler_refused", "\"upscaler\":\"xess\",\"version\":\"" + std::to_string(event.major) + "."
                    + std::to_string(event.minor) + "\"");
            else
                Log("d3d12_upscaler_hooked", "\"upscaler\":\"xess\",\"module\":\"" + module + "\",\"version\":\""
                    + std::to_string(event.major) + "." + std::to_string(event.minor) + "." + std::to_string(event.patch) + "\"");
        } else if (event.runtime == game_inputs::Runtime::eFsr) {
            Log("d3d12_upscaler_hooked", "\"upscaler\":\"fsr\",\"module\":\"" + module + "\",\"complete\":"
                + (event.complete ? "true" : "false"));
        }
    } catch (...) {}
}
} // namespace

void DiscoverUpscalers() noexcept
{
    static std::once_flag registered;
    std::call_once(registered, [] {
        game_inputs::SetXemfgObserver(&OnGameCall, &HooksWanted);
        game_inputs::SetFrameGenerationObserver(&OnGameFrameGeneration);
        game_inputs::SetHookObserver(&OnUpscalerHooked);
    });
    game_inputs::Discover();
}

// ---------------------------------------------------------------- status
Snapshot ReadSnapshot() noexcept
{
    Snapshot snapshot;
    try {
        snapshot.enabled = gEnabled.load();
        snapshot.gameFrameGeneration = gGameFrameGeneration.load();
        snapshot.dlssgSeen = gDlssgSeen.load();
        snapshot.fsrFrameGeneration = gFsrFrameGeneration.load();
        snapshot.basePresents = gBasePresents.load();
        snapshot.inputFrames = gInputFrames.load();
        if (gRuntimeTried.load()) snapshot.runtime = Narrow(gRuntime.folder);
        // Where the pair belongs and the near-miss name, for the menu's note (UTF-8).
        if (gRuntimeTried.load() && gRuntimeFailed.load()) {
            snapshot.runtimeSearch = xess_runtime_search::Utf8(gRuntime.search.recommended.wstring());
            snapshot.runtimeGame = xess_runtime_search::Utf8(gRuntime.search.gameFolder.wstring());
            snapshot.runtimeMisnamed = xess_runtime_search::Utf8(gRuntime.search.misnamed);
            // oldruntime.1: the pair loaded without every export: the short file, where and its version.
            if (gRuntime.outdated.file) {
                snapshot.runtimeOld = xess_runtime_search::Utf8(gRuntime.folder);
                snapshot.runtimeOldFile = xess_runtime_search::Utf8(gRuntime.outdated.file);
                snapshot.runtimeOldVersion = gRuntime.outdated.version;
                snapshot.runtimeNewer = xess_runtime_search::Utf8(xess_runtime_search::NewerPairFolder(gRuntime.search).wstring());
            }
        }
        std::lock_guard lock(gHost.mutex);
        snapshot.source = uint32_t(gHost.lastSource);
        snapshot.reason = gHost.reason;
        if (!gHost.chains.empty()) {
            const auto& last = gHost.chains.back();
            snapshot.presentGeneration = last->generation;
            snapshot.presentFailures = last->failures;
            if (FAILED(gRemovedPresent.load())) {
                snapshot.reason = "device_removed";
                snapshot.restartNeeded = true;
                snapshot.state = "restart";
                return snapshot;
            }
        }
        if (auto chain = ActiveLocked()) {
            snapshot.active = true;
            // Dynamic MFG's 1X (generation off) is XeMFG at work, at one presented frame per game frame.
            snapshot.generating = chain->generating || chain->dynamicOff;
            snapshot.frames = chain->dynamicOff ? 1 : chain->control.frames;
            snapshot.restartNeeded = chain->queueReassigned || chain->control.restart;
            snapshot.dynamic = chain->dynamicRan;
            snapshot.dynamicCap = chain->dynamicRan && chain->dynamic.CapActive();
            snapshot.dynamicTargetMilli = chain->dynamicRan ? uint32_t(chain->dynamic.TargetFps() * 1000.0 + 0.5) : 0;
        }
        snapshot.baseFpsMilli = gHost.fps.baseMilli;
        snapshot.outputFpsMilli = gHost.fps.outputMilli;
        snapshot.fpsAgeMs = gHost.fps.sampleMs ? NowMs() - gHost.fps.sampleMs : UINT64_MAX;
        snapshot.fpsLimit = gFpsLimit.load();
        snapshot.limitIntervalUs = gHost.limitIntervalUs;
        // xemfglive.1: a move asked for is under way ("switching"); switched off while XeFG still has the chain
        // ("returning", until the game's next resize); a running game's chain that did not move ("restart", with why).
        snapshot.moving = MovePending();
        snapshot.restartNeeded = snapshot.enabled && (snapshot.restartNeeded ||
            (!snapshot.active && gNativeBeforeOn.load() && !snapshot.moving));
        // xemfglive.5: switched off once the game's DLSS-G is held until a restart ("held").
        snapshot.dlssgRetired = gDlssgRetired.load();
        snapshot.state = !snapshot.enabled ? (snapshot.dlssgRetired ? "held"
                : snapshot.active && !optiscaler_host::Detected() ? "returning" : "off")
            : optiscaler_host::Detected() ? "optiscaler"
            : snapshot.active ? (snapshot.restartNeeded ? "restart" : snapshot.generating ? "active" : "waiting")
            : gRuntimeFailed.load() ? "unavailable"
            : snapshot.moving ? "switching"
            : snapshot.restartNeeded ? "restart"
            : "waiting";
        if (((snapshot.state == "restart" && !snapshot.active) || snapshot.state == "returning") && !gHost.moveReason.empty())
            snapshot.reason = gHost.moveReason;
        if (gRuntimeFailed.load() && snapshot.reason.empty()) snapshot.reason = gRuntime.reason;
        // genswap.1: behind Streamline XeFG is the game's DLSS-G feature. "switching" while that feature is re-created;
        // "restart" / "returning" with the reason generator_swap when a feature stays with the other generator until
        // the game re-creates it; "active" while XeFG generates.
        const auto route = xess_streamline_provider::ReadStatus();
        if (snapshot.enabled && BehindStreamline()) {
            snapshot.behindStreamline = true;
            snapshot.active = route.live != 0;
            snapshot.generating = route.generating;
            snapshot.frames = route.frames;
            snapshot.dynamic = snapshot.dynamicCap = false;
            snapshot.dynamicTargetMilli = 0;
            snapshot.moving = route.switching;
            snapshot.restartNeeded = route.stuck;
            snapshot.baseFpsMilli = route.baseFpsMilli;
            snapshot.outputFpsMilli = route.outputFpsMilli;
            snapshot.fpsAgeMs = route.fpsAgeMs;
            snapshot.basePresents = route.batches;
            snapshot.inputFrames = route.batches;
            if (route.generating) snapshot.source = uint32_t(Source::eStreamline);
            snapshot.state = route.switching ? "switching" : route.stuck ? "restart" : route.generating ? "active" : "waiting";
            snapshot.reason = route.switching || route.stuck ? "generator_swap"
                : route.generating ? ""
                : snapshot.dlssgSeen && !snapshot.gameFrameGeneration ? "game_frame_generation_off" : "dlss_frame_generation";
        } else if (!snapshot.enabled && route.live && route.stuck && !optiscaler_host::Detected()) {
            // Switched off, but XeFG keeps the game's feature until the game re-creates it.
            snapshot.state = "returning";
            snapshot.reason = "generator_swap";
        }
    } catch (...) {}
    return snapshot;
}
}
