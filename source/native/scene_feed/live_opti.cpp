// SceneFeed live, OptiScaler FG input (live_opti.h): the provider's entry points, and the DirectX 11 side of a game
// that OptiScaler presents through its own DirectX 11 with DirectX 12 swap chain.
//
// The DirectX 11 side is the bridge's (live_bridge.cpp) without a swap chain of ours: the observer's textures are
// shared by NT handle and opened on OptiScaler's DirectX 12 device, a fence of ours is signalled on the game's context
// after the observer's copies and waited for on OptiScaler's queue before the feed's work. Our own fence, so nothing
// here depends on the order of OptiScaler's own copy across. Everything below the entry points is called by the feed
// with its lock held (the feed's mutex is the one lock).
// optiupscale.1: OptiScaler's upscaler (its attach's entry points) for the feed's DLSS, and at the scene event the
// upscaled scene back across to DirectX 11 (the queue signals the same fence, the game's context waits for it).
#include "scene_feed/live_opti.h"
#include "scene_feed/camera_matrix.h"
#include "scene_feed/live.h"
#include "scene_feed/live_d3d11.h"
#include "optiscaler_plugin.h"
#include "overlay_native.h"
#include "single_module.h"
#include <d3d11_4.h>
#include <wrl/client.h>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace scene_feed::live_opti
{
namespace
{
std::atomic<bool> gRegistered{false};
std::atomic<uint32_t> gFeatures{0};   // optigaps.1: OptiFgAttach::features of the attach

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[900] = L"SCENEFEED_LIVE optiscaler ";
    const size_t used = wcslen(line);
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(line + used, std::size(line) - used, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

// ---------------------------------------------------------------- the entry points (optiscaler_plugin.h)
// Each checks the size OptiScaler gave its struct: a field is read only when that size covers it.
bool Available(void*, uint32_t api, char* why, size_t whySize) noexcept
{
    if (api != OptiFgApi_Dx11 && api != OptiFgApi_Dx12) {
        if (why && whySize) snprintf(why, whySize, "Unsupported graphics API");
        return false;
    }
    return live::opti::Available(api == uint32_t(OptiFgApi_Dx11), why, whySize);
}

// optiupscale.1: an OptiScaler without upscaling ends the struct before upscaleContext (NoteUpscaler reads those only
// when the size covers them).
constexpr uint32_t kAttachBase = uint32_t(offsetof(OptiFgAttach, upscaleContext));
bool Attach(void*, const OptiFgAttach* attach) noexcept
{
    if (!attach || attach->size < kAttachBase || (attach->api != OptiFgApi_Dx11 && attach->api != OptiFgApi_Dx12)) return false;
    return live::opti::Attach(*attach);
}

void FrameEnd(void*, const OptiFgPresent*) noexcept
{
    live::opti::FrameEnd();
}

bool Frame(void*, const OptiFgPresent* present, OptiFgFrame* frame) noexcept
{
    if (!present || !frame || present->size < sizeof(OptiFgPresent) || frame->size < sizeof(OptiFgFrame)) return false;
    return live::opti::Frame(*present, *frame);
}

void Presented(void*, const OptiFgPresent* present, int32_t result) noexcept
{
    live::opti::Presented(present && present->size >= sizeof(*present) ? present : nullptr, result);
}

void Resize(void*, uint32_t, uint32_t, uint32_t, bool done, int32_t result) noexcept
{
    live::opti::Resize(done, result);
}

void Detach(void*, uint32_t reason) noexcept
{
    live::opti::Detach(reason);
}

// optigaps.1: OptiFgOption_* for the swap chain OptiScaler is making or resizing ([SceneFeed] Hdr10, ScaleOutput).
uint32_t Options(void*) noexcept
{
    return live::opti::Options();
}

// Function types as the header declares them: a signature that drifts fails to compile here.
PFN_OptiFgInput_Available const kAvailable = &Available;
PFN_OptiFgInput_Attach const kAttach = &Attach;
PFN_OptiFgInput_FrameEnd const kFrameEnd = &FrameEnd;
PFN_OptiFgInput_Frame const kFrame = &Frame;
PFN_OptiFgInput_Presented const kPresented = &Presented;
PFN_OptiFgInput_Resize const kResize = &Resize;
PFN_OptiFgInput_Detach const kDetach = &Detach;
PFN_OptiFgInput_Options const kOptions = &Options;

// ---------------------------------------------------------------- the DirectX 11 side
// Failures logged once each.
enum Reason : uint32_t
{
    eFence = 1u << 0,
    eSignal = 1u << 1,
    eWait = 1u << 2,
    eOpenDepth = 1u << 3,
    eOpenVelocity = 1u << 4,
    eSceneTextures = 1u << 5,
    eSceneSync = 1u << 6,
    eUpscaledTexture = 1u << 7,
    eQueueSignal = 1u << 8,
    eContextWait = 1u << 9,
    eGameImage = 1u << 10,
};

// The game's predicate is suspended while we copy on its context (as the bridge does): DirectX 11 predicates copies
// but not fence signals, so a predicated copy would leave a stale image.
struct Unpredicated
{
    ID3D11DeviceContext* const context;
    ID3D11Predicate* predicate = nullptr;
    BOOL value = FALSE;
    explicit Unpredicated(ID3D11DeviceContext* suspended) noexcept : context(suspended)
    {
        context->GetPredication(&predicate, &value);
        if (predicate) context->SetPredication(nullptr, FALSE);
    }
    ~Unpredicated()
    {
        if (!predicate) return;
        context->SetPredication(predicate, value);
        predicate->Release();
    }
    Unpredicated(const Unpredicated&) = delete;
    Unpredicated& operator=(const Unpredicated&) = delete;
};

struct Opened
{
    ComPtr<ID3D12Resource> resource;
    HANDLE handle = nullptr;           // the observer's; identity only
    uint64_t generation = 0;
};

struct Retired
{
    ComPtr<ID3D12Resource> resource;
    uint64_t value = 0;                // ownFence value after which the queue no longer reads it
};

struct Interop
{
    bool attached = false;
    bool observer = false;
    ComPtr<ID3D11Device5> device11;
    uint64_t deviceTag = 0;                  // the number Attach11 left on device11 (MarkDevice); 0: none
    bool wrapperLogged = false;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11DeviceContext4> context4;
    IDXGISwapChain* gameChain = nullptr;     // OptiScaler's, not owned: its buffer 0 is the game's back buffer
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> shared12;            // signalled on DirectX 11, waited for on the queue
    ComPtr<ID3D11Fence> shared11;
    uint64_t sharedValue = 0;
    uint64_t pendingWait = 0;                // a FrameEnd11 signal the queue has yet to wait for
    bool frameEnded = false;                 // a FrameEnd11 since the last present's capture
    bool presentReady = false;               // the queue has waited for this independent D3D11 copy
    ComPtr<ID3D12Fence> ownFence;            // signalled on the queue, for retiring textures it may still read
    uint64_t ownValue = 0;
    std::vector<Retired> retired;
    uint32_t reasons = 0;

    live11::Capture capture{};
    bool captured = false;
    Opened depth, velocity, otherDepth, otherVelocity, beforeUi;
    live::SceneCapture scene{};

    // The scene event's copy of the camera's image.
    ComPtr<ID3D11Texture2D> scene11;
    ComPtr<ID3D12Resource> scene12;
    uint32_t sceneWidth = 0, sceneHeight = 0;
    DXGI_FORMAT sceneFormat = DXGI_FORMAT_UNKNOWN;
    bool inScene = false;
    const char* sceneWhy = "";
    uint64_t sceneEvents = 0, scenePrepared = 0;

    // optiupscale.1: the upscaled scene at the back buffer's size, in the camera image's format (the game draws over
    // it or reads it in the camera's place); and the events whose upscaled scene went across.
    ComPtr<ID3D11Texture2D> upscaled11;
    ComPtr<ID3D12Resource> upscaled12;
    uint32_t upscaledWidth = 0, upscaledHeight = 0;
    DXGI_FORMAT upscaledFormat = DXGI_FORMAT_UNKNOWN;
    // The game's final blit reads our result through its original view type.
    ComPtr<ID3D11ShaderResourceView> scaleRead;
    ComPtr<ID3D11Texture2D> scaleSrgb;
    DXGI_FORMAT scaleFormat = DXGI_FORMAT_UNKNOWN;
    bool scaleLogged = false, hdrLogged = false;
    uint64_t sceneUpscaled = 0;

    // optigaps.1: the game's frame at its own size while OptiScaler's FG swap chain is larger (FrameEnd11), and whether
    // the last FrameEnd11 copied one (then the fence it signalled covers it).
    ComPtr<ID3D11Texture2D> game11;
    ComPtr<ID3D12Resource> game12;
    uint32_t gameWidth = 0, gameHeight = 0;
    DXGI_FORMAT gameFormat = DXGI_FORMAT_UNKNOWN;
    bool gameCopied = false;
    uint64_t gameImages = 0;
};
Interop gInterop;

// reshadescale.1: with ReShade loaded, GetDevice on the game's textures answers with ReShade's wrapper of the device, so
// two pointers to one device differ and every pass was refused (SWORN: DLSS's modes fell back to the window's size). Only
// newer ReShades have a call that hands out the wrapped device, but a wrapper passes private data on to it. Attach11 leaves
// a number of its own on the game's device, and a device that reports that number is the same one. Never the adapter, and
// a number that could not be written or read back proves nothing.
constexpr GUID kDeviceMark = {0x1b064526, 0x07d4, 0x4cc9, {0x86, 0x5c, 0x13, 0x48, 0x3c, 0x41, 0xf9, 0x71}};

void MarkDevice(Interop& interop) noexcept
{
    static uint64_t last = 0;   // under the feed's lock; never used twice, so an earlier attach's mark is not this one's
    const uint64_t tag = ++last;
    interop.deviceTag = SUCCEEDED(interop.device11->SetPrivateData(kDeviceMark, sizeof(tag), &tag)) ? tag : 0;
}

// Whether `texture` was made on the attached device; `wrapped` is set when only the mark says so.
bool OnAttachedDevice(const Interop& interop, ID3D11Texture2D* texture, bool& wrapped) noexcept
{
    ComPtr<ID3D11Device> device;
    texture->GetDevice(&device);
    if (!device) return false;
    if (device.Get() == interop.device11.Get()) return true;
    uint64_t tag = 0;
    UINT bytes = sizeof(tag);
    if (!interop.deviceTag || device->GetPrivateData(kDeviceMark, &bytes, &tag) != S_OK || bytes != sizeof(tag)
        || tag != interop.deviceTag) return false;
    wrapped = true;
    return true;
}

// optiupscale.1: OptiScaler's upscaler, from the attach (NoteUpscaler) until the feed lets go (ForgetUpscaler).
struct Upscaler
{
    bool ngx = false;
    void* context = nullptr;
    PFN_OptiFgUpscale upscale = nullptr;
    PFN_OptiFgUpscaleRelease release = nullptr;
    PFN_OptiFgUpscaleRatio ratio = nullptr;  // optiupscale.3: null in an OptiScaler before it
    const char* missing = "not_attached";   // why there is none
    char name[64] = "";                      // what OptiScaler said it upscales with
    char why[128] = "";                      // its last reason for not upscaling
    UpscaleCounts counts;
};
Upscaler gUpscaler;

bool First(Interop& interop, uint32_t reason) noexcept
{
    const bool first = (interop.reasons & reason) == 0;
    interop.reasons |= reason;
    return first;
}

void Retire(Interop& interop, ComPtr<ID3D12Resource>& resource) noexcept
{
    if (!resource) return;
    // Command lists don't keep their resource arguments alive. Even an unsuccessful signal
    // must keep the texture until the next successful marker on this queue or a drained detach.
    const uint64_t after = interop.ownValue + 1;
    if (interop.ownFence && interop.queue && SUCCEEDED(interop.queue->Signal(interop.ownFence.Get(), after)))
        interop.ownValue = after;
    try {
        interop.retired.push_back({resource, after});
        resource.Reset();
    } catch (...) {
        (void)resource.Detach();   // allocation failed while the GPU may still read the texture
    }
}

void CollectRetired(Interop& interop) noexcept
{
    if (!interop.ownFence || interop.retired.empty()) return;
    const uint64_t done = interop.ownFence->GetCompletedValue();
    if (done == UINT64_MAX) return;
    std::erase_if(interop.retired, [done](const Retired& entry) { return entry.value <= done; });
}

ID3D12Resource* Open(Interop& interop, Opened& slot, const live11::SharedTexture& shared, uint32_t reason,
    const wchar_t* name) noexcept
{
    if (!shared.handle) { Retire(interop, slot.resource); slot.handle = nullptr; return nullptr; }
    if (slot.handle == shared.handle && slot.generation == shared.generation && slot.resource) return slot.resource.Get();
    Retire(interop, slot.resource);
    slot.handle = shared.handle;
    slot.generation = shared.generation;
    const HRESULT hr = interop.device12->OpenSharedHandle(shared.handle, IID_PPV_ARGS(&slot.resource));
    if (FAILED(hr)) {
        slot.resource.Reset();
        if (First(interop, reason))
            Log(L"the observer's %ls texture could not be opened on OptiScaler's DirectX 12 device: 0x%08X format=%u %ux%u",
                name, unsigned(hr), unsigned(shared.format), shared.width, shared.height);
    }
    return slot.resource.Get();
}

// The last capture as resources of OptiScaler's device.
void Translate(Interop& interop) noexcept
{
    interop.scene = live::SceneCapture{};
    if (!interop.captured && !interop.capture.beforeUi.handle) return;
    const live11::Capture& in = interop.capture;
    live::SceneCapture& out = interop.scene;
    if (ID3D12Resource* const depth = Open(interop, interop.depth, in.depth, eOpenDepth, L"depth")) {
        out.depth = depth;
        out.depthRead = DXGI_FORMAT_R32_FLOAT;
        out.depthWidth = in.depth.width;
        out.depthHeight = in.depth.height;
        out.depthFresh = in.depthFresh;
        out.reversedKnown = in.reversedKnown;
        out.reversed = in.reversed;
        out.depthKey = in.depthKey;
        out.depthDraws = in.depthDraws;
    }
    if (ID3D12Resource* const velocity = Open(interop, interop.velocity, in.velocity, eOpenVelocity, L"velocity")) {
        out.velocity = velocity;
        out.velocityFormat = in.velocityFormat;
        out.velocityWidth = in.velocity.width;
        out.velocityHeight = in.velocity.height;
        out.velocityFresh = in.velocityFresh;
        out.velocityKey = in.velocityKey;
        out.velocityDraws = in.velocityDraws;
    }
    if (in.otherDepthKey) if (auto* image = Open(interop,interop.otherDepth,in.otherDepth,eOpenDepth,L"alternative depth"))
        out.otherDepth = {image,in.otherDepthKey,in.otherDepth.width,in.otherDepth.height,in.otherDepth.format,in.otherReversed};
    if (in.otherVelocityKey) if (auto* image = Open(interop,interop.otherVelocity,in.otherVelocity,eOpenVelocity,L"alternative velocity"))
        out.otherVelocity = {image,in.otherVelocityKey,in.otherVelocity.width,in.otherVelocity.height,in.otherVelocity.format};
    if (in.beforeUi.handle) {
        out.beforeUi = Open(interop,interop.beforeUi,in.beforeUi,eOpenDepth,L"scene before the interface");
        out.beforeUiState = D3D12_RESOURCE_STATE_COMMON;
    }
    out.jitterX = in.jitterX;
    out.jitterY = in.jitterY;
    out.jittered = in.jittered;
    out.jitterMixed = in.jitterMixed;
    out.taaLeftOut = in.taaLeftOut;
    out.taaKept = in.taaKept;
    out.taaHidden = in.taaHidden;
    out.taaRecorded = in.taaRecorded;
    out.gameJitterX = in.gameJitterX;
    out.gameJitterY = in.gameJitterY;
    out.gameJitterPeriod = in.gameJitterPeriod;
    out.vectorOffsetX = in.vectorOffsetX;
    out.vectorOffsetY = in.vectorOffsetY;
    out.gameCameraKnown = in.cameraKnown;
    if (in.cameraKnown) std::memcpy(out.gameCamera, in.camera, sizeof(out.gameCamera));
    out.gameLensKnown = in.lensKnown;
    out.gameTurnKnown = in.turnKnown;
    std::memcpy(out.gameLens, in.lens, sizeof(out.gameLens));
    std::memcpy(out.gameTurn, in.turn, sizeof(out.gameTurn));
    out.depthTargets = in.depthTargets;
    out.velocityCandidates = in.velocityCandidates;
}

// DirectX 11: everything recorded on the game's context so far is covered by the next value of the shared fence.
bool Signal(Interop& interop, uint64_t& value) noexcept
{
    value = interop.sharedValue + 1;
    const HRESULT hr = interop.context4->Signal(interop.shared11.Get(), value);
    if (FAILED(hr)) {
        if (First(interop, eSignal)) Log(L"the shared fence's signal on DirectX 11 failed 0x%08X", unsigned(hr));
        return false;
    }
    interop.sharedValue = value;
    interop.context->Flush();
    return true;
}

bool Wait(Interop& interop, uint64_t value) noexcept
{
    const HRESULT hr = interop.queue->Wait(interop.shared12.Get(), value);
    if (FAILED(hr)) {
        if (First(interop, eWait)) Log(L"OptiScaler's queue could not wait for the shared fence: 0x%08X", unsigned(hr));
        return false;
    }
    return true;
}

// optiupscale.1, the other way: everything submitted to OptiScaler's queue so far is covered by the next value, which
// the game's context waits for before it reads what the queue wrote.
bool SignalQueue(Interop& interop, uint64_t& value) noexcept
{
    value = interop.sharedValue + 1;
    const HRESULT hr = interop.queue->Signal(interop.shared12.Get(), value);
    if (FAILED(hr)) {
        if (First(interop, eQueueSignal)) Log(L"the shared fence's signal on OptiScaler's queue failed 0x%08X", unsigned(hr));
        return false;
    }
    interop.sharedValue = value;
    return true;
}

bool WaitContext(Interop& interop, uint64_t value) noexcept
{
    const HRESULT hr = interop.context4->Wait(interop.shared11.Get(), value);
    if (FAILED(hr)) {
        if (First(interop, eContextWait))
            Log(L"the game's DirectX 11 context could not wait for the shared fence: 0x%08X", unsigned(hr));
        return false;
    }
    return true;
}

DXGI_FORMAT UnormTwin(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return format;
    }
}

bool SupportedFormat(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
        return true;
    default:
        return false;
    }
}

// The scene event's copy of the camera's image: made on DirectX 11, shared by NT handle, opened on DirectX 12.
bool EnsureSceneTexture(Interop& interop, uint32_t width, uint32_t height, DXGI_FORMAT format) noexcept
{
    if (interop.scene11 && interop.sceneWidth == width && interop.sceneHeight == height && interop.sceneFormat == format)
        return true;
    Retire(interop, interop.scene12);
    interop.scene11.Reset();
    interop.sceneWidth = interop.sceneHeight = 0;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IDXGIResource1> resource;
    ComPtr<ID3D12Resource> opened;
    HANDLE handle = nullptr;
    HRESULT hr = interop.device11->CreateTexture2D(&desc, nullptr, &texture);
    if (SUCCEEDED(hr)) hr = texture.As(&resource);
    if (SUCCEEDED(hr))
        hr = resource->CreateSharedHandle(nullptr, DWORD(DXGI_SHARED_RESOURCE_READ) | DWORD(DXGI_SHARED_RESOURCE_WRITE), nullptr,
            &handle);
    if (SUCCEEDED(hr)) hr = interop.device12->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
    if (handle) CloseHandle(handle);
    if (FAILED(hr) || !opened) {
        if (First(interop, eSceneTextures))
            Log(L"the scene event's texture could not be made: 0x%08X (%ux%u format=%u)", unsigned(hr), width, height,
                unsigned(format));
        return false;
    }
    interop.scene11 = texture;
    interop.scene12 = opened;
    interop.sceneWidth = width;
    interop.sceneHeight = height;
    interop.sceneFormat = format;
    return true;
}

// optiupscale.1: where the upscaled scene goes, at the back buffer's size: drawn or copied into on DirectX 12 (the
// feed's ShowDlssLocked), copied over the back buffer or read in the camera's place on DirectX 11.
bool EnsureUpscaledTexture(Interop& interop, uint32_t width, uint32_t height, DXGI_FORMAT format) noexcept
{
    if (interop.upscaled11 && interop.upscaledWidth == width && interop.upscaledHeight == height
        && interop.upscaledFormat == format)
        return true;
    Retire(interop, interop.upscaled12);
    interop.scaleRead.Reset();
    interop.scaleSrgb.Reset();
    interop.scaleFormat = DXGI_FORMAT_UNKNOWN;
    interop.upscaled11.Reset();
    interop.upscaledWidth = interop.upscaledHeight = 0;
    interop.upscaledFormat = DXGI_FORMAT_UNKNOWN;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IDXGIResource1> resource;
    ComPtr<ID3D12Resource> opened;
    HANDLE handle = nullptr;
    HRESULT hr = interop.device11->CreateTexture2D(&desc, nullptr, &texture);
    if (SUCCEEDED(hr)) hr = texture.As(&resource);
    if (SUCCEEDED(hr))
        hr = resource->CreateSharedHandle(nullptr, DWORD(DXGI_SHARED_RESOURCE_READ) | DWORD(DXGI_SHARED_RESOURCE_WRITE), nullptr,
            &handle);
    if (SUCCEEDED(hr)) hr = interop.device12->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
    if (handle) CloseHandle(handle);
    if (FAILED(hr) || !opened) {
        if (First(interop, eUpscaledTexture))
            Log(L"the upscaled scene's texture could not be made: 0x%08X (%ux%u format=%u)", unsigned(hr), width, height,
                unsigned(format));
        return false;
    }
    interop.upscaled11 = texture;
    interop.upscaled12 = opened;
    interop.upscaledWidth = width;
    interop.upscaledHeight = height;
    interop.upscaledFormat = format;
    return true;
}

// optigaps.1: the game's frame at its own size (FrameEnd11), made on DirectX 11 and opened on DirectX 12.
bool EnsureGameTexture(Interop& interop, uint32_t width, uint32_t height, DXGI_FORMAT format, bool writable) noexcept
{
    if (interop.game11 && interop.gameWidth == width && interop.gameHeight == height && interop.gameFormat == format) return true;
    Retire(interop, interop.game12);
    interop.game11.Reset();
    interop.gameWidth = interop.gameHeight = 0;
    interop.gameFormat = DXGI_FORMAT_UNKNOWN;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (writable ? D3D11_BIND_RENDER_TARGET : 0);
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IDXGIResource1> resource;
    ComPtr<ID3D12Resource> opened;
    HANDLE handle = nullptr;
    HRESULT hr = interop.device11->CreateTexture2D(&desc, nullptr, &texture);
    if (SUCCEEDED(hr)) hr = texture.As(&resource);
    const DWORD access = DXGI_SHARED_RESOURCE_READ | (writable ? DXGI_SHARED_RESOURCE_WRITE : 0);
    if (SUCCEEDED(hr)) hr = resource->CreateSharedHandle(nullptr, access, nullptr, &handle);
    if (SUCCEEDED(hr)) hr = interop.device12->OpenSharedHandle(handle, IID_PPV_ARGS(&opened));
    if (handle) CloseHandle(handle);
    if (FAILED(hr) || !opened) {
        if (First(interop, eGameImage))
            Log(L"the game's frame could not be copied across at its own size: 0x%08X (%ux%u format=%u)", unsigned(hr), width,
                height, unsigned(format));
        return false;
    }
    interop.game11 = texture;
    interop.game12 = opened;
    interop.gameWidth = width;
    interop.gameHeight = height;
    interop.gameFormat = format;
    return true;
}

// As the bridge takes a camera image (live_bridge.cpp Chain::SceneEvent): the back buffer itself, or a render texture
// no larger than it of the window's shape. Anything else is not the scene the window shows.
bool WindowShaped(uint32_t width, uint32_t height, uint32_t backWidth, uint32_t backHeight) noexcept
{
    if (!width || !height || !backWidth || !backHeight || width > backWidth || height > backHeight) return false;
    const double shaped = double(width) * double(backHeight) / double(backWidth);
    return std::fabs(shaped - double(height)) <= 1.5;
}

uint32_t OptiQuality(live_policy::DlssQuality quality) noexcept
{
    switch (quality) {
    case live_policy::DlssQuality::eDlaa: return OptiUpscaleQuality_Native;
    case live_policy::DlssQuality::eQuality: return OptiUpscaleQuality_Quality;
    case live_policy::DlssQuality::eBalanced: return OptiUpscaleQuality_Balanced;
    case live_policy::DlssQuality::ePerformance: return OptiUpscaleQuality_Performance;
    case live_policy::DlssQuality::eUltraPerformance: return OptiUpscaleQuality_UltraPerformance;
    default: return UINT32_MAX;
    }
}

void CopyText(char* to, size_t count, const char* text) noexcept
{
    if (!to || !count) return;
    size_t i = 0;
    for (; text && text[i] && i + 1 < count; ++i) to[i] = text[i];
    to[i] = '\0';
}
} // namespace

// ---------------------------------------------------------------- public
void* GetProc(void*, const char* exportName) noexcept
{
    if (!exportName) return nullptr;
    struct Entry { const char* name; void* function; };
    const Entry entries[] = {
        {OPTI_FGINPUT_AVAILABLE, reinterpret_cast<void*>(kAvailable)},
        {OPTI_FGINPUT_ATTACH, reinterpret_cast<void*>(kAttach)},
        {OPTI_FGINPUT_FRAME_END, reinterpret_cast<void*>(kFrameEnd)},
        {OPTI_FGINPUT_FRAME, reinterpret_cast<void*>(kFrame)},
        {OPTI_FGINPUT_PRESENTED, reinterpret_cast<void*>(kPresented)},
        {OPTI_FGINPUT_RESIZE, reinterpret_cast<void*>(kResize)},
        {OPTI_FGINPUT_DETACH, reinterpret_cast<void*>(kDetach)},
        {OPTI_FGINPUT_OPTIONS, reinterpret_cast<void*>(kOptions)},
    };
    for (const Entry& entry : entries)
        if (!strcmp(entry.name, exportName)) return entry.function;
    return nullptr;
}

void NoteRegistered() noexcept { gRegistered.store(true, std::memory_order_release); }
bool Registered() noexcept { return gRegistered.load(std::memory_order_acquire); }
uint32_t Features() noexcept { return gFeatures.load(std::memory_order_acquire); }

bool SameObject(IUnknown* a, IUnknown* b) noexcept
{
    if (!a || !b) return false;
    if (a == b) return true;
    ComPtr<IUnknown> first, second;
    return SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&first))) && first
        && SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&second))) && first.Get() == second.Get();
}

bool QueueDevice::Matches(IUnknown* other, bool& viaBase) noexcept
{
    if (!reported_ || !other) return false;
    if (SameObject(reported_.Get(), other)) return true;
    // Streamline can expose its proxy on GetDevice(queue) and the underlying device on
    // GetDevice(buffer). Use the observer's bounded public COM walk, never adapter equivalence.
    // Cache only the attachment's strong reference. The buffer owner is checked on every call.
    if (!base_) {
        ComPtr<ID3D12Device> base;
        if (!single_overlay::native::Unwrap(reported_.Get(), base)) return false;
        base_ = std::move(base);
    }
    if (!SameObject(base_.Get(), other)) {
        ComPtr<ID3D12Device> base;
        if (!single_overlay::native::Unwrap(other, base) || !SameObject(base_.Get(), base.Get())) return false;
    }
    viaBase = true;
    return true;
}

bool DirectNode(const D3D12_COMMAND_QUEUE_DESC& queue, UINT nodes) noexcept
{
    const UINT mask = queue.NodeMask;
    return queue.Type == D3D12_COMMAND_LIST_TYPE_DIRECT && nodes && nodes <= 32
        && !(mask & (mask - 1)) && (nodes == 32 || mask < (1u << nodes));
}

const char* CheckPresent(const OptiFgPresent& present, QueueDevice& device, ID3D12CommandQueue* current,
    ID3D12Fence* fence, uint64_t& value, PresentCheck& check) noexcept
{
    check = {};
    auto* const next = static_cast<ID3D12CommandQueue*>(present.d3d12Queue);
    auto* const color = static_cast<ID3D12Resource*>(present.backBuffer);
    if (!current || !next) return "missing_queue";
    if (!color || present.backBufferState != D3D12_RESOURCE_STATE_PRESENT) return "back_buffer_state";
    ComPtr<ID3D12Device> owner;
    check.ownerResult = color->GetDevice(IID_PPV_ARGS(&owner));
    if (check.ownerResult != S_OK || !owner) return "back_buffer_get_device";
    if (!device.Matches(owner.Get(), check.viaBase)) return "back_buffer_device";
    const auto desc = color->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !desc.Width || !desc.Height || desc.DepthOrArraySize != 1
        || desc.MipLevels != 1 || desc.SampleDesc.Count != 1) return "back_buffer_shape";
    if (SameObject(current, next)) return nullptr;

    owner.Reset();
    check.ownerResult = next->GetDevice(IID_PPV_ARGS(&owner));
    if (check.ownerResult != S_OK || !owner) return "queue_get_device";
    if (!device.Matches(owner.Get(), check.viaBase)) return "queue_device";
    const auto q = next->GetDesc();
    if (!DirectNode(q, owner->GetNodeCount()) || q.NodeMask != current->GetDesc().NodeMask) return "queue_type_or_node";
    // The last feed fence predates the generator's reads. Signal *after* those reads, before changing
    // queues, and include every subsequent allocator/interop fence in the same order. No CPU drain.
    if (!fence || value >= UINT64_MAX - 1 || fence->GetCompletedValue() == UINT64_MAX
        || FAILED(current->Signal(fence, value + 1))) return "queue_signal";
    ++value;
    if (FAILED(next->Wait(fence, value))) return "queue_wait";
    check.changed = true;
    return nullptr;
}

bool UseQueue11(ID3D12CommandQueue* queue) noexcept
{
    if (!queue || !gInterop.attached) return false;
    gInterop.queue = queue;
    return true;
}

bool HoldFrame(OptiFgFrame& frame) noexcept
{
    // Returning false would leave the previous generation request active.
    const uint32_t size = frame.size;
    frame = OptiFgFrame{};
    frame.size = size;
    frame.flags = OptiFgFrame_Reset;
    return true;
}

bool Attach11(ID3D11Device* device, ID3D11DeviceContext* context, IDXGISwapChain* gameChain, ID3D12Device* device12,
    ID3D12CommandQueue* queue, uint32_t width, uint32_t height, bool requireObserver) noexcept
{
    Detach11();
    Interop& interop = gInterop;
    if (!device || !context || !device12 || !queue || !width || !height) return false;
    try {
        ComPtr<ID3D11Device> owner;
        context->GetDevice(&owner);
        if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !SameObject(owner.Get(), device)) return false;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&interop.device11))) || FAILED(context->QueryInterface(IID_PPV_ARGS(&interop.context4)))) {
            Log(L"not attached: the game's DirectX 11 device has no shared fences (ID3D11Device5)");
            Detach11();
            return false;
        }
        MarkDevice(interop);
        interop.context = context;
        interop.gameChain = gameChain;
        interop.device12 = device12;
        interop.queue = queue;
        HANDLE handle = nullptr;
        HRESULT hr = device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&interop.shared12));
        if (SUCCEEDED(hr)) hr = device12->CreateSharedHandle(interop.shared12.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
        if (SUCCEEDED(hr)) hr = interop.device11->OpenSharedFence(handle, IID_PPV_ARGS(&interop.shared11));
        if (handle) CloseHandle(handle);
        if (SUCCEEDED(hr)) hr = device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&interop.ownFence));
        if (FAILED(hr) || !interop.shared11) {
            Log(L"not attached: the shared fence could not be made: 0x%08X", unsigned(hr));
            Detach11();
            return false;
        }
        interop.observer = live11::Attach(device, context, width, height);
        if (requireObserver && !interop.observer) {
            Detach11();
            return false;
        }
        interop.attached = true;
        Log(L"DirectX 11 side attached %ux%u observer=%d", width, height, interop.observer);
        return true;
    } catch (...) {
        Detach11();
        return false;
    }
}

void Detach11(bool drained) noexcept
{
    Interop& interop = gInterop;
    // optigaps.1: Unreal's anti-aliasing pass no longer comes here.
    if (interop.observer) live11::SetTaaHandler(nullptr);
    if (interop.observer) live11::Detach();
    if (drained) gInterop = Interop{};
    else {
        // Detach the borrowed chain even when the feed has to hold on to its GPU resources.
        interop.gameChain = nullptr;
        interop.observer = interop.attached = false;
    }
}

void Resized11(uint32_t width, uint32_t height) noexcept
{
    if (gInterop.observer) live11::Resized(width, height);
}

static void CapturePresent11(uint32_t fgWidth, uint32_t fgHeight, bool independent) noexcept
{
    Interop& interop = gInterop;
    if (!interop.attached) return;
    CollectRetired(interop);
    interop.capture = live11::Capture{};
    interop.captured = interop.observer && live11::CaptureFrame(interop.capture);
    // optigaps.1: OptiScaler's FG swap chain kept the window's size while the game renders smaller: the game's frame at
    // its own size, for DLSS to upscale over OptiScaler's stretch of it (covered by the signal below).
    interop.gameCopied = false;
    try {
        ComPtr<ID3D11Texture2D> back;
        D3D11_TEXTURE2D_DESC backDesc{};
        if (interop.gameChain && SUCCEEDED(interop.gameChain->GetBuffer(0, IID_PPV_ARGS(&back))) && back) {
            if (interop.observer) live11::PresentedTexture(back.Get(),&interop.capture);
            if (interop.capture.scaleLost) interop.sceneWhy = "unity_scale_not_presented";
            if (independent || (fgWidth && fgHeight)) back->GetDesc(&backDesc);
        }
        const DXGI_FORMAT format = UnormTwin(backDesc.Format);
        const bool smaller = backDesc.Width && backDesc.Height && backDesc.Width <= fgWidth && backDesc.Height <= fgHeight
            && (backDesc.Width != fgWidth || backDesc.Height != fgHeight);
        const bool copy = independent ? back && backDesc.ArraySize == 1 && backDesc.MipLevels == 1
            : smaller && format != DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (copy && backDesc.SampleDesc.Count == 1 && SupportedFormat(format)
            && EnsureGameTexture(interop, backDesc.Width, backDesc.Height, format, independent)) {
            const Unpredicated unpredicated(interop.context.Get());
            interop.context->CopyResource(interop.game11.Get(), back.Get());
            interop.gameCopied = true;
            ++interop.gameImages;
        }
    } catch (...) { interop.gameCopied = false; }
    uint64_t value = 0;
    if (!Signal(interop, value)) {
        interop.frameEnded = false;
        return;
    }
    interop.pendingWait = value;
    interop.frameEnded = true;
}

void FrameEnd11(uint32_t fgWidth, uint32_t fgHeight) noexcept
{
    CapturePresent11(fgWidth, fgHeight, false);
}

bool BeginPresent11(live::SceneColor& image) noexcept
{
    CapturePresent11(0, 0, true);
    gInterop.presentReady = Color11(image);
    return gInterop.presentReady;
}

bool FinishPresent11(bool copyBack) noexcept
{
    Interop& interop = gInterop;
    if (!interop.presentReady) return !copyBack;
    interop.presentReady = false;
    uint64_t value = 0;
    // Even a frame without an evaluation can have queued reads of this copy.
    if (!interop.attached || !SignalQueue(interop, value) || !WaitContext(interop, value)) return false;
    if (!copyBack) return true;
    ComPtr<ID3D11Texture2D> back;
    if (!interop.gameCopied || !interop.gameChain || FAILED(interop.gameChain->GetBuffer(0, IID_PPV_ARGS(&back))) || !back)
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    back->GetDesc(&desc);
    if (desc.Width != interop.gameWidth || desc.Height != interop.gameHeight || UnormTwin(desc.Format) != interop.gameFormat
        || desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || desc.MipLevels != 1) return false;
    const Unpredicated unpredicated(interop.context.Get());
    interop.context->CopyResource(back.Get(), interop.game11.Get());
    return true;
}

bool Capture11(live::SceneCapture& out) noexcept
{
    Interop& interop = gInterop;
    out = live::SceneCapture{};
    if (!interop.attached) return false;
    if (interop.inScene) {
        out = interop.scene;
        return true;
    }
    if (!interop.frameEnded) return false;
    interop.frameEnded = false;
    if (interop.pendingWait) {
        const bool waited = Wait(interop, interop.pendingWait);
        interop.pendingWait = 0;
        if (!waited) return false;
    }
    Translate(interop);
    out = interop.scene;
    return true;
}

bool Color11(live::SceneColor& out) noexcept
{
    out = live::SceneColor{};
    Interop& interop = gInterop;
    if (!interop.attached || interop.inScene || !interop.frameEnded || !interop.gameCopied || !interop.game12) return false;
    // Asked before Capture11: the queue waits for the FrameEnd11 that copied it now (Capture11 then has nothing to wait for).
    if (interop.pendingWait) {
        const bool waited = Wait(interop, interop.pendingWait);
        interop.pendingWait = 0;
        if (!waited) return false;
    }
    out.texture = interop.game12.Get();
    out.state = D3D12_RESOURCE_STATE_COMMON;
    out.width = interop.gameWidth;
    out.height = interop.gameHeight;
    out.format = interop.gameFormat;
    return true;
}

void EndFrame11() noexcept
{
    gInterop.gameCopied = gInterop.frameEnded = false;
    gInterop.pendingWait = 0;
    if (gInterop.observer) live11::EndFrame();
}

void Describe11(char* text, size_t count) noexcept
{
    if (!text || !count) return;
    char observer[400]{};
    live11::Describe(observer, std::size(observer));
    snprintf(text, count, "d3d11 via OptiScaler: shared=%llu retired=%zu scene events=%llu prepared=%llu last=%s game_images=%llu %ux%u | %s",
        static_cast<unsigned long long>(gInterop.sharedValue), gInterop.retired.size(),
        static_cast<unsigned long long>(gInterop.sceneEvents), static_cast<unsigned long long>(gInterop.scenePrepared),
        gInterop.sceneWhy && *gInterop.sceneWhy ? gInterop.sceneWhy : "-", static_cast<unsigned long long>(gInterop.gameImages),
        gInterop.gameWidth, gInterop.gameHeight, observer);
}

void SceneEvent11(SceneHandler handler) noexcept
{
    Interop& interop = gInterop;
    if (!interop.attached || !interop.observer || !handler) return;
    ++interop.sceneEvents;
    const auto skip = [&](const char* why) { interop.sceneWhy = why; };
    try {
        live11::ColourTarget camera;
        if (!live11::LastColourTarget(camera)) return skip("no_colour_target");
        ComPtr<ID3D11Texture2D> source;
        source.Attach(camera.texture);
        ComPtr<ID3D11Texture2D> back;
        if (!interop.gameChain || FAILED(interop.gameChain->GetBuffer(0, IID_PPV_ARGS(&back))) || !back) return skip("back_buffer");
        const bool inPlace = source.Get() == back.Get();
        const DXGI_FORMAT format = UnormTwin(inPlace ? camera.format : camera.viewFormat);
        if (!SupportedFormat(format)) return skip("format");
        if (!EnsureSceneTexture(interop, camera.width, camera.height, format)) return skip("texture");
        CollectRetired(interop);
        // optiupscale.1: with OptiScaler's upscaler, a camera image the window shows (the back buffer, or a render
        // texture of its shape) may be upscaled to the back buffer's size.
        D3D11_TEXTURE2D_DESC backDesc{};
        back->GetDesc(&backDesc);
        ID3D12Resource* target = nullptr;
        const char* offered = "";
        if (UpscalerOffered(offered) && backDesc.SampleDesc.Count == 1
            && (inPlace || WindowShaped(camera.width, camera.height, backDesc.Width, backDesc.Height))
            && EnsureUpscaledTexture(interop, backDesc.Width, backDesc.Height, format))
            target = interop.upscaled12.Get();

        // DirectX 11: the frame's depth and vectors finished, the camera's image across, the fence the queue waits for.
        interop.capture = live11::Capture{};
        interop.captured = live11::CaptureFrame(interop.capture);
        {
            const Unpredicated unpredicated(interop.context.Get());
            interop.context->CopySubresourceRegion(interop.scene11.Get(), 0, 0, 0, 0, source.Get(), 0, nullptr);
        }
        uint64_t value = 0;
        if (!Signal(interop, value)) return skip("signal");
        if (!Wait(interop, value)) return skip("queue_wait");
        // The present's capture comes from its own FrameEnd11; the one waited for here is this event's.
        interop.pendingWait = 0;
        Translate(interop);

        live::SceneColor scene{};
        scene.texture = interop.scene12.Get();
        scene.state = D3D12_RESOURCE_STATE_COMMON;
        scene.width = camera.width;
        scene.height = camera.height;
        scene.format = format;
        // A camera image that is not the back buffer is a render texture, which Unity stores upside down on Direct3D.
        scene.upsideDown = !inPlace;
        interop.inScene = true;
        const bool upscaled = handler(scene, target) && target;
        interop.inScene = false;
        ++interop.scenePrepared;
        if (!upscaled) return skip(inPlace ? "prepared_in_place" : "prepared_render_texture");

        // optiupscale.1: the queue wrote the upscaled scene; the game's context waits for it on the GPU, then copies
        // it over the back buffer (the game draws its interface on top), or reads it in the camera's place and draws
        // its interface at the back buffer's size (closed at the present's FrameEnd11, live11::CaptureFrame).
        if (!SignalQueue(interop, value)) return skip("queue_signal");
        if (!WaitContext(interop, value)) return skip("context_wait");
        ++interop.sceneUpscaled;
        if (inPlace) {
            const Unpredicated unpredicated(interop.context.Get());
            interop.context->CopyResource(back.Get(), interop.upscaled11.Get());
            return skip("in_place");
        }
        skip(live11::OpenRedirect(source.Get(), interop.upscaled11.Get(), back.Get()) ? "upscaled" : "upscaled_no_redirect");
    } catch (...) {
        interop.inScene = false;
        skip("exception");
    }
}

const char* SceneWhy() noexcept { return gInterop.sceneWhy ? gInterop.sceneWhy : ""; }

// Keep the game's sRGB sampling even when the shared UAV is necessarily
// linear UNORM. Allocate the compatible view before consuming the frame.
static bool ScaleRead(Interop& interop, DXGI_FORMAT format) noexcept
{
    if (interop.scaleRead && interop.scaleFormat == format) return true;
    ComPtr<ID3D11Texture2D> srgb;
    if (UnormTwin(format) != format) {
        D3D11_TEXTURE2D_DESC desc{};
        interop.upscaled11->GetDesc(&desc);
        desc.Format = format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
            ? DXGI_FORMAT_R8G8B8A8_TYPELESS : DXGI_FORMAT_B8G8R8A8_TYPELESS;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = 0;
        if (FAILED(interop.device11->CreateTexture2D(&desc, nullptr, &srgb))) return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC read{};
    read.Format = format;
    read.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    read.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> view;
    if (FAILED(interop.device11->CreateShaderResourceView(srgb ? srgb.Get() : interop.upscaled11.Get(), &read, &view)))
        return false;
    interop.scaleSrgb = srgb;
    interop.scaleRead = view;
    interop.scaleFormat = format;
    return true;
}

// The pass either replaces TAA with a typed result, or supplies one shader
// read for the game's own final draw. The latter never writes the back buffer.
// optistretch.1: or it supplies that read for a pass the game draws itself (ColourPass::stretched), as behind the bridge.
static bool RunPass11(const live11::ColourPass& pass, SceneHandler handler, ID3D11ShaderResourceView** scaled) noexcept
{
    Interop& interop = gInterop;
    if (!interop.attached || !interop.observer || interop.inScene || !handler || !pass.picture || !pass.output
        || pass.picture == pass.output) return false;
    const auto skip = [&](const char* why) {
        interop.sceneWhy = why;
        return false;
    };
    try {
        const char* offered = "";
        if (!UpscalerOffered(offered)) return skip("no_upscaler");
        ComPtr<ID3D11Texture2D> back;
        if (!interop.gameChain || FAILED(interop.gameChain->GetBuffer(0, IID_PPV_ARGS(&back))) || !back) return skip("back_buffer");
        D3D11_TEXTURE2D_DESC backDesc{};
        back->GetDesc(&backDesc);
        // optistretch.1: `scaled` is Unity's scaling draw, or a stretched pass of any engine's: nothing of Unity's holds for that
        // one, and the observer puts the image where it belongs (live_d3d11.cpp StretchReads).
        const bool unity = scaled && !pass.stretched;
        // DLSS's image is made at the size of the pass's output, the game's back buffer's.
        const bool intermediate = unity && back.Get() != pass.output;
        if (intermediate && !live11::ScaleIntermediate(pass.output, back.Get())) return skip("scale_offscreen");
        if (unity && (pass.x || pass.y || pass.width >= backDesc.Width || pass.height >= backDesc.Height
            || !WindowShaped(pass.width, pass.height, backDesc.Width, backDesc.Height))) return skip("scale_shape");
        ++interop.sceneEvents;
        if (pass.outputWidth != backDesc.Width || pass.outputHeight != backDesc.Height) return skip("taa_output_size");
        if (!pass.width || !pass.height || pass.width > pass.outputWidth || pass.height > pass.outputHeight) return skip("taa_part");
        D3D11_TEXTURE2D_DESC input{};
        pass.picture->GetDesc(&input);
        if (input.SampleDesc.Count != 1 || pass.width > input.Width || pass.height > input.Height
            || pass.x > input.Width - pass.width || pass.y > input.Height - pass.height) return skip("taa_bounds");
        const DXGI_FORMAT format = UnormTwin(live_policy::TypedColour(pass.format));
        if (!SupportedFormat(format)) return skip("taa_format");
        D3D11_TEXTURE2D_DESC output{};
        pass.output->GetDesc(&output);
        bool wrapped = false;
        if (!OnAttachedDevice(interop, pass.picture, wrapped) || !OnAttachedDevice(interop, pass.output, wrapped))
            return skip("pass_device");
        // A stretched pass's output is the game's to write: it may be typeless (Titanfall 2), and it is smaller than the screen
        // where a draw after the pass does the stretching (Dunia).
        const bool screenSized = !pass.stretched || pass.corner || pass.beside;
        const bool sameFormat = pass.stretched
            ? live_policy::TypedColour(pass.outputFormat) == live_policy::TypedColour(output.Format)
            : pass.outputFormat == output.Format;
        if ((screenSized && (output.Width != pass.outputWidth || output.Height != pass.outputHeight)) || output.SampleDesc.Count != 1
            || output.ArraySize != 1 || input.ArraySize != 1 || !sameFormat)
            return skip("pass_resource");
        if (wrapped && !interop.wrapperLogged) {
            Log(L"the game's textures name a wrapper of its DirectX 11 device (as ReShade's): the same device, the pass is taken");
            interop.wrapperLogged = true;
        }
        const DXGI_FORMAT targetFormat = scaled ? format : UnormTwin(live_policy::TypedColour(pass.outputFormat));
        if (unity && (input.Width != pass.width || input.Height != pass.height
            || !live_policy::CopiesTo(input.Format, format))) return skip("scale_input_format");
        if (!unity && (UnormTwin(live_policy::TypedColour(input.Format)) != format || (targetFormat != format
            && !((live11::SeparateTaaOutput(format, targetFormat) || live_policy::ToneOutput(format, targetFormat))
                && pass.width == pass.outputWidth && pass.height == pass.outputHeight && !pass.x && !pass.y))))
            return skip("taa_output_format");
        if (!EnsureSceneTexture(interop, pass.width, pass.height, format)) return skip("texture");
        if (!EnsureUpscaledTexture(interop, pass.outputWidth, pass.outputHeight, targetFormat)) return skip("texture");
        if (scaled && !ScaleRead(interop, unity ? pass.format : pass.imageFormat)) return skip("scale_view");
        CollectRetired(interop);

        // DirectX 11: the frame's depth and vectors finished, the scene's part of the picture across, the fence the
        // queue waits for.
        interop.capture = live11::Capture{};
        interop.captured = live11::CaptureFrame(interop.capture);
        {
            const Unpredicated unpredicated(interop.context.Get());
            const D3D11_BOX box{pass.x, pass.y, 0, pass.x + pass.width, pass.y + pass.height, 1};
            interop.context->CopySubresourceRegion(interop.scene11.Get(), 0, 0, 0, 0, pass.picture, 0, &box);
        }
        uint64_t value = 0;
        if (!Signal(interop, value)) return skip("signal");
        if (!Wait(interop, value)) return skip("queue_wait");
        // The present's capture comes from its own FrameEnd11; the one waited for here is this pass's.
        interop.pendingWait = 0;
        Translate(interop);

        live::SceneColor scene{};
        scene.texture = interop.scene12.Get();
        scene.state = D3D12_RESOURCE_STATE_COMMON;
        scene.width = pass.width;
        scene.height = pass.height;
        scene.format = format;
        scene.display = pass.corner && pass.outputFormat != DXGI_FORMAT_R16G16B16A16_FLOAT;
        scene.upsideDown = unity;
        scene.decodeOutput = !scaled && targetFormat != format && pass.decodedOutput;
        interop.inScene = true;
        const bool upscaled = handler(scene, interop.upscaled12.Get());
        interop.inScene = false;
        ++interop.scenePrepared;
        if (!upscaled) return skip("dlss_not_run");

        // The queue wrote DLSS's image: the game's context waits for it on the GPU and copies it over the pass's output.
        if (!SignalQueue(interop, value)) return skip("queue_signal");
        if (!WaitContext(interop, value)) return skip("context_wait");
        ++interop.sceneUpscaled;
        if (scaled) {
            if (interop.scaleSrgb) {
                const Unpredicated unpredicated(interop.context.Get());
                interop.context->CopyResource(interop.scaleSrgb.Get(), interop.upscaled11.Get());
            }
            if (unity && !interop.scaleLogged) {
                Log(L"Unity final scale draw: substituting %ux%u -> %ux%u, read format %u, native intermediate=%d",
                    pass.width, pass.height, pass.outputWidth, pass.outputHeight, unsigned(pass.format), int(intermediate));
                interop.scaleLogged = true;
            }
            interop.sceneWhy = unity ? "unity_scale_draw" : "taa_stretched";
            return SUCCEEDED(interop.scaleRead.CopyTo(scaled));
        }
        if (targetFormat != format && !interop.hdrLogged) {
            Log(L"typed TAA replacement: format %u -> %u, %ux%u%ls", unsigned(format), unsigned(targetFormat),
                pass.outputWidth, pass.outputHeight, scene.decodeOutput ? L", out of sRGB" : L"");
            interop.hdrLogged = true;
        }
        {
            const Unpredicated unpredicated(interop.context.Get());
            interop.context->CopySubresourceRegion(pass.output, 0, 0, 0, 0, interop.upscaled11.Get(), 0, nullptr);
        }
        interop.sceneWhy = "taa";
        return true;
    } catch (...) {
        interop.inScene = false;
        return skip("exception");
    }
}

bool TaaEvent11(const live11::TaaPass& pass, SceneHandler handler) noexcept
{
    if (pass.stretched && !pass.image) {
        gInterop.sceneWhy = "stretched";
        return false;
    }
    return RunPass11(pass, handler, pass.stretched ? pass.image : nullptr);
}

bool ScaleEvent11(const live11::ColourPass& pass, SceneHandler handler, ID3D11ShaderResourceView** view) noexcept
{
    if (!view) return false;
    *view = nullptr;
    return RunPass11(pass, handler, view);
}

// ---------------------------------------------------------------- optiupscale.1: OptiScaler's upscaler
void NoteUpscaler(const OptiFgAttach& attach) noexcept
{
    Upscaler& upscaler = gUpscaler;
    upscaler = Upscaler{};
    // optigaps.1: what else this OptiScaler offers, where its struct has the field.
    gFeatures.store(attach.size >= offsetof(OptiFgAttach, features) + sizeof(attach.features) ? attach.features : 0u,
        std::memory_order_release);
    const size_t covers = offsetof(OptiFgAttach, upscaleRelease) + sizeof(attach.upscaleRelease);
    if (attach.size < covers) upscaler.missing = "optiscaler_without_upscaling";
    else if (!attach.upscale || !attach.upscaleRelease) upscaler.missing = "optiscaler_offers_no_upscaler";
    else {
        upscaler.context = attach.upscaleContext;
        upscaler.upscale = attach.upscale;
        upscaler.release = attach.upscaleRelease;
        upscaler.missing = "";
        // optiupscale.3: the ratio OptiScaler's menu asks for, where the struct has it.
        if (attach.size >= offsetof(OptiFgAttach, upscaleRatio) + sizeof(attach.upscaleRatio))
            upscaler.ratio = attach.upscaleRatio;
    }
    Log(L"OptiScaler's upscaler for DLSS on this route: %hs%hs", *upscaler.missing ? upscaler.missing : "offered",
        *upscaler.missing ? "" : upscaler.ratio ? ", render size from its menu's ratio" : ", render size from [SceneFeed] DlssMode");
}

void NoteNgx() noexcept
{
    ForgetUpscaler();
    gUpscaler.ngx = true;
    gUpscaler.missing = "";
    CopyText(gUpscaler.name, std::size(gUpscaler.name), "OptiScaler NGX");
}

void NoteNgxResult(const char* why) noexcept
{
    if (why) {
        if (!gUpscaler.counts.failed || strcmp(gUpscaler.why, why)) Log(L"upscaling only: NGX failed at %hs", why);
        ++gUpscaler.counts.failed;
    } else {
        if (!gUpscaler.counts.evaluated) Log(L"upscaling only: first NGX evaluation accepted");
        ++gUpscaler.counts.evaluated;
    }
    CopyText(gUpscaler.why, std::size(gUpscaler.why), why ? why : "");
}

void ForgetUpscaler() noexcept
{
    gUpscaler = Upscaler{};
    gFeatures.store(0, std::memory_order_release);
}

bool UpscalerOffered(const char*& why) noexcept
{
    why = gUpscaler.upscale ? "" : gUpscaler.missing;
    return gUpscaler.ngx || gUpscaler.upscale != nullptr;
}

double UpscalerRatio(live_policy::DlssMode pick) noexcept
{
    const auto quality = pick == live_policy::DlssMode::eGame ? uint32_t(OptiUpscaleQuality_Native)
                                                              : OptiQuality(live_policy::DlssQuality(uint32_t(pick)));
    if (gUpscaler.ratio && quality != UINT32_MAX) {
        const float ratio = gUpscaler.ratio(gUpscaler.context, quality);
        if (ratio > 0.0f) return double(ratio);
    }
    const double scale = live_policy::DlssModeScale(pick);
    return scale > 0.0 ? 1.0 / scale : 1.0;
}

bool FillUpscale(const live::FeedFrame& frame, const Upscale& upscale, ID3D12GraphicsCommandList* list, OptiUpscale& out,
    const char*& why) noexcept
{
    out = OptiUpscale{};
    why = "";
    const uint32_t quality = OptiQuality(upscale.quality);
    if (!list || !upscale.color || !upscale.output) why = "arguments";
    else if (!frame.depth || !frame.motion || !frame.width || !frame.height) why = "no_depth_or_vectors";
    else if (quality == UINT32_MAX) why = "quality";
    else if (!upscale.renderWidth || !upscale.renderHeight || upscale.renderWidth > upscale.outputWidth
        || upscale.renderHeight > upscale.outputHeight)
        why = "render_size";
    // OptiScaler's upscalers take depth and vectors at the render size, the picture's pixels (NGX's MVLowRes); the
    // seat's Streamline scaled between the two extents.
    else if (frame.width != upscale.renderWidth || frame.height != upscale.renderHeight) why = "depth_not_at_render_size";
    if (*why) return false;
    const uint32_t read = uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const bool inverted = frame.reversedKnown && frame.reversed;
    out.size = sizeof(OptiUpscale);
    // The composer's vectors are the camera's whole motion, not jittered (as the seat tells Streamline); exposure is
    // left to the upscaler.
    out.flags = OptiUpscale_AutoExposure;
    if (frame.reset) out.flags |= OptiUpscale_Reset;
    if (inverted) out.flags |= OptiUpscale_InvertedDepth;
    if (upscale.hdr) out.flags |= OptiUpscale_Hdr;
    out.commandList = list;
    out.color = {upscale.color, upscale.colorState, upscale.renderWidth, upscale.renderHeight};
    out.depth = {frame.depth, read, frame.width, frame.height};
    out.motion = {frame.motion, read, frame.width, frame.height};
    out.output = {upscale.output, uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS), upscale.outputWidth, upscale.outputHeight};
    out.renderWidth = upscale.renderWidth;
    out.renderHeight = upscale.renderHeight;
    out.quality = quality;
    // Pixels at the textures' size, which is the render size; current to previous, +X right, +Y down.
    out.motionScaleX = out.motionScaleY = 1.0f;
    // How the picture moved, in its pixels (live.cpp FrameJitterLocked), as DLSS's own jitter offset takes it.
    out.jitterX = frame.jitterX;
    out.jitterY = frame.jitterY;
    out.preExposure = 1.0f;
    // FSR's convention, as OptiScaler's FG input hands them over: near and far swapped for an inverted depth.
    out.cameraNear = inverted ? camera_matrix::kFar : camera_matrix::kNear;
    out.cameraFar = inverted ? camera_matrix::kNear : camera_matrix::kFar;
    out.cameraVerticalFov = upscale.cameraVerticalFov > 0.0f ? upscale.cameraVerticalFov : camera_matrix::kVerticalFov;
    out.frameTimeMs = upscale.frameTimeMs;
    return true;
}

Upscaled RunUpscaler(ID3D12GraphicsCommandList* list, const live::FeedFrame& frame, const Upscale& upscale) noexcept
{
    Upscaler& upscaler = gUpscaler;
    if (!upscaler.upscale) {
        ++upscaler.counts.failed;
        CopyText(upscaler.why, std::size(upscaler.why), upscaler.missing);
        return Upscaled::eFailed;
    }
    OptiUpscale call{};
    const char* why = "";
    if (!FillUpscale(frame, upscale, list, call, why)) {
        ++upscaler.counts.failed;
        CopyText(upscaler.why, std::size(upscaler.why), why);
        return Upscaled::eFailed;
    }
    OptiUpscaleInfo info{};
    info.size = sizeof(info);
    const uint32_t result = upscaler.upscale(upscaler.context, &call, &info);
    info.upscaler[std::size(info.upscaler) - 1] = '\0';
    info.why[std::size(info.why) - 1] = '\0';
    if (info.upscaler[0] && strcmp(info.upscaler, upscaler.name)) {
        CopyText(upscaler.name, std::size(upscaler.name), info.upscaler);
        Log(L"OptiScaler upscales the feed's DLSS frames with %hs (%ux%u -> %ux%u, %hs)", upscaler.name, upscale.renderWidth,
            upscale.renderHeight, upscale.outputWidth, upscale.outputHeight, live_policy::DlssQualityName(upscale.quality));
    }
    if (result == uint32_t(OptiUpscaleResult_Evaluated)) {
        ++upscaler.counts.evaluated;
        upscaler.why[0] = '\0';
        return Upscaled::eEvaluated;
    }
    const bool skipped = result == uint32_t(OptiUpscaleResult_Skipped);
    ++(skipped ? upscaler.counts.skipped : upscaler.counts.failed);
    if (strcmp(info.why, upscaler.why)) {
        CopyText(upscaler.why, std::size(upscaler.why), info.why);
        Log(L"OptiScaler's upscaler %hs: %hs", skipped ? "skipped a frame" : "failed", *info.why ? info.why : "-");
    }
    return skipped ? Upscaled::eSkipped : Upscaled::eFailed;
}

void ReleaseUpscaler() noexcept
{
    if (gUpscaler.release) gUpscaler.release(gUpscaler.context);
}

const char* UpscalerName() noexcept { return gUpscaler.name; }
const char* UpscalerWhy() noexcept { return gUpscaler.why; }
UpscaleCounts UpscalerCounts() noexcept { return gUpscaler.counts; }
}
