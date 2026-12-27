// SceneFeed live: the DirectX 11 observer on a real (WARP) device, so its context hooks actually run.
// Every frame is drawn the way the Subnautica capture looked: reversed depth cleared to far, a pass that writes depth
// with an R16G16_FLOAT velocity target beside it, the targets unbound, and the depth cleared again before Present, so
// it is flat by the time the observer is asked for it (the last frame discards it instead, where the context can).
// A small depth target takes more draws than the scene's and must not be picked. The observer has to report the depth
// the draws wrote, through a shared R32_FLOAT texture that opens again, this frame's velocity texels, and leave
// everything the "game" has bound as it found it.
// Then SetJitter: with an offset set, a rectangle drawn into the scene's targets must land a quarter pixel away (which
// pixel centres it covers says so), the same rectangle drawn into another target must not, RSGetViewports must keep
// answering with the game's own viewport, and the capture must name the offset the depth was really drawn with.
// The runtime keeps several bodies for a context's functions and rewrites the context's table as it goes, so the
// observer is put through all of them: it is attached right after a Flush, on odd frames a Flush sits before the
// scene's first clear, before its targets are bound (so its first draw runs through an after-Flush body) and before
// the clear that ends it, and from frame kProtectedFrom on multithread protection is on, which replaces every body.
// No draw may be lost or counted twice, and the depth must still be copied at the call that ends its segment.
// The game's screen texture while DLSS upscales at the scene event (screenrole.1): told from an image effect's scratch
// texture by the stretch that reads it, so DLSS's image reaches the back buffer at its own size and nothing covers it.
// Last, deferred contexts (d3d11list.1): a frame recorded on deferred contexts on worker threads and only executed by
// the immediate context, as Sekiro draws, must give the same picks and copies from the lists' notes alone (see there).
// --single-threaded: the device is created D3D11_CREATE_DEVICE_SINGLETHREADED, as Unity does on Direct3D 11 (The Forest),
// so it makes no deferred context and the depth pass runs on the immediate context; multithread protection is left off.
// Exit code 77: WARP on this machine cannot do what the test needs (not a failure of the observer).
#include "scene_feed/engine_motion.h"
#include "scene_feed/live_d3d11.h"
#include "scene_feed/creation_policy.h"
#include "scene_feed/live_policy.h"
#include "single_module.h"
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace live11 = scene_feed::live11;
namespace live_policy = scene_feed::live_policy;

// The two functions of the module the observer calls: its log, and its loader for System32 libraries.
unsigned gBoundLines = 0;   // camerawrites.1: log lines that name an updated 624-byte buffer at the vertex shader's slot 2
namespace single_module
{
void Log(const wchar_t* text) noexcept
{
    std::fwprintf(stderr, L"%ls\n", text);
    if (std::wcsstr(text, L"the scene's vertex shader has bound:") && std::wcsstr(text, L" b2 624 bytes from 0 (default, updated)")) ++gBoundLines;
}
HMODULE LoadSystemModule(const wchar_t* basename) noexcept
{
    return LoadLibraryExW(basename, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}
}

namespace
{
constexpr UINT kWidth = 640, kHeight = 360;
// A fifth of the output: under the quarter live_policy::SceneSized asks for.
constexpr UINT kDecoyWidth = 128, kDecoyHeight = 72;
constexpr int kFrames = 9;
// Multithread protection goes on before this frame. Its bodies are found at this frame's CaptureFrame, so this frame
// and the next are the observer's first two again, as frames 0 and 1 are.
constexpr int kProtectedFrom = 5;
constexpr uint32_t kSceneDraws = live_policy::kMinSceneDraws + 4;
constexpr uint32_t kDecoyDraws = 40;
constexpr float kDepthTolerance = 1e-4f;   // D24 keeps far more; the frames' depths are 0.0625 apart

// The jitter cases draw a rectangle whose edges, in pixels of the target, each sit a tenth of a pixel from a line of
// pixel centres (centres are at .5), so that a quarter pixel either way takes one edge across its line:
//     left 100.4   right 200.6   top 50.4   bottom 150.6
// A pixel is covered when its centre is inside the rectangle.
//   - Through the game's own viewport: centres 100.5 to 200.5 and 50.5 to 150.5, columns 100..200 and rows 50..150.
//   - Moved right by 0.25 (edges 100.65 and 200.85): centre 100.5 is left out, columns 101..200.
//   - Moved left by 0.25 (edges 100.15 and 200.35): centre 200.5 is left out, columns 100..199.
//   - Moved down by 0.25 (edges 50.65 and 150.85): rows 51..150. Moved up by 0.25 (50.15 and 150.35): rows 50..149.
constexpr float kRectLeft = 100.4f, kRectTop = 50.4f, kRectRight = 200.6f, kRectBottom = 150.6f;

// Columns and rows of texels, both ends included.
struct Span
{
    int left = 0, top = 0, right = -1, bottom = -1;
    friend bool operator==(const Span&, const Span&) = default;
};
constexpr Span kSpanOwn{100, 50, 200, 150};        // the game's own viewport
constexpr Span kSpanRightUp{101, 50, 200, 149};    // moved by (+0.25, -0.25)
constexpr Span kSpanLeftDown{100, 51, 199, 150};   // moved by (-0.25, +0.25)

const char kSceneShaders[] = R"(
cbuffer Frame : register(b0) { float4 values; };
cbuffer Shape : register(b1) { float4 edges; float4 targetSize; };
float4 SceneVS(uint id : SV_VertexID) : SV_Position
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, values.x, 1.0);
}
// A rectangle with its edges given in pixels of the target (left, top, right, bottom), as a strip of two triangles.
float4 RectVS(uint id : SV_VertexID) : SV_Position
{
    float2 pixel = float2((id & 1) != 0 ? edges.z : edges.x, (id & 2) != 0 ? edges.w : edges.y);
    return float4(pixel.x / targetSize.x * 2.0 - 1.0, 1.0 - pixel.y / targetSize.y * 2.0, values.x, 1.0);
}
float4 ScenePS(float4 position : SV_Position) : SV_Target
{
    return float4(values.yz, 0.0, 1.0);
}
Texture2D<float4> sceneRead : register(t3);
float4 FinalPS(float4 position : SV_Position) : SV_Target
{
    return sceneRead.Load(int3(0, 0, 0));
}
Texture2D<float4> otherRead : register(t5);
float4 TwoScenesPS(float4 position : SV_Position) : SV_Target
{
    return sceneRead.Load(int3(0, 0, 0)) + otherRead.Load(int3(0, 0, 0));
}
float4 NativePS(float4 position : SV_Position) : SV_Target
{
    return sceneRead.Load(int3(position.xy, 0));
}
float4 OverlayPS(float4 position : SV_Position) : SV_Target
{
    return float4(0, 1, 0, 1);
}
// A copy of whatever is at t3 over the viewport, by its place and not by its pixels, as a game's own stretch does.
struct Corner { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Corner StretchVS(uint id : SV_VertexID)
{
    float2 p = float2((id << 1) & 2, id & 2);
    Corner corner;
    corner.position = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    corner.uv = p;
    return corner;
}
float4 StretchPS(Corner corner) : SV_Target
{
    uint width, height;
    sceneRead.GetDimensions(width, height);
    // An eighth of a texel on: at half and at twice the size the middle of a pixel would sit on a texel's border.
    return sceneRead.Load(int3(min(uint2(corner.uv * float2(width, height) + 0.125), uint2(width - 1, height - 1)), 0));
}
)";

// offscreenhud.1: a game that finishes its picture in a texture of its own, draws its interface there and puts that on the screen
// last, with red turned over so that the copy shows.
const char kLastCopyShaders[] = R"(
Texture2D<float4> lastWorld : register(t0);
Texture2D<float4> lastFinished : register(t1);
Texture2D<float4> lastWords : register(t2);
float4 FinishPS(float4 position : SV_Position) : SV_Target
{
    return float4(lastWorld.Load(int3(position.xy, 0)).rgb, 1.0);
}
float4 FinishBothPS(float4 position : SV_Position) : SV_Target
{
    return float4(0.5 * (lastWorld.Load(int3(position.xy, 0)).rgb + lastWords.Load(int3(position.xy, 0)).rgb), 1.0);
}
float4 LastCopyPS(float4 position : SV_Position) : SV_Target
{
    const float4 shown = lastFinished.Load(int3(position.xy, 0));
    return float4(1.0 - shown.r, shown.gb, 1.0);
}
)";

// temporalvectors.1: Far Cry 5's passes. One in compute writes the motion vectors (and one, of the same shape, SMAA's edges)
// from the scene's depth; the temporal pass reads the vectors, the frame's before, the picture, the picture before it and
// what it accumulated. Its alpha tells the game's own pass from what a handler put in its place.
const char kVectorShader[] = R"(
Texture2D<float> vectorDepth : register(t0);
cbuffer Values : register(b0) { float4 vectorValues; };
RWTexture2D<unorm float2> vectorOutput : register(u0);
[numthreads(8, 8, 1)]
void VectorsCS(uint3 id : SV_DispatchThreadID)
{
    vectorOutput[id.xy] = saturate(vectorValues.xy - vectorDepth.Load(int3(id.xy, 0)) * vectorValues.w);
}
)";
// Its shadowing, at half the scene's size: the vectors and its own history in.
const char kShadowShader[] = R"(
Texture2D<float2> shadowVectors : register(t0);
Texture2D<float4> shadowHistory : register(t1);
RWTexture2D<unorm float4> shadowOutput : register(u0);
[numthreads(8, 8, 1)]
void ShadowsCS(uint3 id : SV_DispatchThreadID)
{
    shadowOutput[id.xy] = lerp(shadowHistory.Load(int3(id.xy, 0)), float4(shadowVectors.Load(int3(id.xy, 0)), 1.0, 1.0), 0.5);
}
)";
const char kDuniaShader[] = R"(
Texture2D<float2> vectorsNow : register(t0);
Texture2D<float2> vectorsBefore : register(t1);
Texture2D<float4> sceneNow : register(t2);
Texture2D<float4> sceneBefore : register(t3);
Texture2D<float4> accumulated : register(t4);
cbuffer Temporal : register(b0) { float4 temporalClock; float4 temporalOffset; };
// Where the picture's content is moved to, in pixels, and z: detail in the place of the flat colour (vertical.1).
cbuffer Moved : register(b1) { float4 pictureShift; };
// What makes the picture: the scene's colour with the shadowing.
Texture2D<float4> litColour : register(t0);
Texture2D<float4> litShadows : register(t1);
float4 LightPS(float4 position : SV_Position) : SV_Target
{
    const float3 lit = litColour.Load(int3(position.xy, 0)).rgb * (0.5 + 0.5 * litShadows.Load(int3(position.xy * 0.5, 0)).z);
    const float2 at = position.xy - pictureShift.xy;
    const float detail = 0.5 + 0.16 * sin(0.7 * at.x + 0.3 * at.y) + 0.14 * sin(0.25 * at.x - 0.8 * at.y);
    return float4(lerp(lit, detail.xxx, pictureShift.z), 1.0);
}
// The game's draw after it, below the full size: the picture stretched over the screen, temporalClock.zw large.
float4 StretchPS(float4 position : SV_Position) : SV_Target
{
    uint width, height;
    litColour.GetDimensions(width, height);
    return litColour.Load(int3(uint2(position.xy) * uint2(width, height) / uint2(temporalClock.zw), 0));
}
float4 DuniaPS(float4 position : SV_Position) : SV_Target
{
    uint width, height, outWidth, outHeight;
    sceneNow.GetDimensions(width, height);
    accumulated.GetDimensions(outWidth, outHeight);
    const uint2 at = uint2(position.xy) * uint2(width, height) / uint2(outWidth, outHeight);
    const float moved = vectorsNow.Load(int3(at / 2u, 0)).x - vectorsBefore.Load(int3(at / 2u, 0)).x + temporalOffset.x;
    const float3 before = accumulated.Load(int3(position.xy, 0)).rgb * 0.5 + sceneBefore.Load(int3(at, 0)).rgb * 0.5;
    return float4(lerp(sceneNow.Load(int3(at, 0)).rgb, before, saturate(0.2 + moved)), 0.25);
}
)";

const char kSkyrimShader[] = R"(
Texture2D<float4> skyrimScene : register(t0);
Texture2D<float4> skyrimHistory : register(t1);
Texture2D<float2> skyrimVectors : register(t2);
cbuffer Scale : register(b0) { float4 skyrimPart; };
struct Resolved { float4 shown : SV_Target0; float4 kept : SV_Target1; };
// Its anti-aliasing: the frame's picture and the one kept from the last, to be shown and to be kept.
Resolved ResolvePS(float4 position : SV_Position)
{
    const int3 at = int3(position.xy, 0);
    Resolved result;
    result.shown = float4(lerp(skyrimScene.Load(at).rgb, skyrimHistory.Load(at).rgb, saturate(0.5 + skyrimVectors.Load(at).x)), 0.25);
    result.kept = result.shown;
    return result;
}
// Its draw after that, below the full size: the corner over the screen, by a scale of its own.
float4 UpsamplePS(float4 position : SV_Position) : SV_Target
{
    return float4(skyrimScene.Load(int3(position.xy * skyrimPart.xy, 0)).rgb, 0.5);
}
)";

// respawn.1: Titanfall 2's anti-aliasing. The picture and its history, a mask of 8 bits and its history, the vectors and the depth
// in; the picture and the mask out, at the full size from the part of its targets the scene fills, and below the full size the
// depth as well. Its constants are the game's, the last place of the scene's part in the last two.
const char kRespawnShader[] = R"(
Texture2D<float4> tsaaNow : register(t0);
Texture2D<float4> tsaaBefore : register(t1);
Texture2D<float> tsaaMaskNow : register(t2);
Texture2D<float> tsaaMaskBefore : register(t3);
Texture2D<float2> tsaaVectors : register(t4);
Texture2D<float> tsaaDepth : register(t5);
cbuffer CBufTSAA : register(b1) { float4 tsaaJitter; float4 tsaaBlend; float4 tsaaScales; float2 tsaaShare; float2 tsaaLast; };
struct Resolved { float4 picture : SV_Target0; float4 mask : SV_Target1; };
struct Upscaled { float4 picture : SV_Target0; float4 mask : SV_Target1; float depth : SV_Depth; };
Resolved Resolve(float2 position)
{
    const int3 at = int3(position * (tsaaLast + 0.5 / float2(640.0, 360.0)), 0);
    const float moved = saturate(abs(tsaaVectors.Load(at).x) + tsaaDepth.Load(at) + tsaaJitter.x) * 0.001;
    Resolved result;
    result.picture = float4(lerp(tsaaNow.Load(at).rgb, tsaaBefore.Load(int3(position, 0)).rgb, moved), 0.25);
    result.mask = 0.5 + 0.001 * (tsaaMaskNow.Load(at) + tsaaMaskBefore.Load(int3(position, 0)));
    return result;
}
Resolved TsaaPS(float4 position : SV_Position) { return Resolve(position.xy); }
Upscaled TsaaUpscalePS(float4 position : SV_Position)
{
    const Resolved resolved = Resolve(position.xy);
    Upscaled result;
    result.picture = resolved.picture;
    result.mask = resolved.mask;
    result.depth = 0.9;
    return result;
}
// What comes after it: the picture and the mask to the screen.
float4 PostPS(float4 position : SV_Position) : SV_Target
{
    return float4(tsaaNow.Load(int3(position.xy, 0)).rgb, tsaaMaskNow.Load(int3(position.xy, 0)));
}
)";

// Never dispatched: it is only bound, as part of the state CaptureFrame must leave alone.
const char kIdleShader[] = R"(
Texture2D<float2> idleSource : register(t0);
RWTexture2D<float> idleTarget : register(u0);
[numthreads(1, 1, 1)]
void IdleCS(uint3 id : SV_DispatchThreadID)
{
    idleTarget[id.xy] = idleSource.Load(int3(id.xy, 0)).x;
}
)";

// The compute temporal anti-aliasing case's pass (alpha.25), shaped as Unreal Engine 4's: this frame's picture, the
// vectors and last frame's history in; what it shows (here half the picture) out to its output and the next history,
// both unordered-access views. Its camera offset sits at floats 4-5 of its constants, as the pixel-shader case's.
const char kTaaComputeShader[] = R"(
Texture2D<float4> picture : register(t0);
Texture2D<float2> vectors : register(t1);
Texture2D<float4> history : register(t2);
RWTexture2D<float4> output : register(u0);
RWTexture2D<float4> nextHistory : register(u1);
cbuffer Taa : register(b0) { float4 frameValues; float4 jitter; };
[numthreads(8, 8, 1)]
void TaaCS(uint3 id : SV_DispatchThreadID)
{
    float4 colour = picture.Load(int3(id.xy, 0)) * 0.5;
    output[id.xy] = colour;
    nextHistory[id.xy] = colour;
}
)";

// A non-engine-specific temporal pass with one output, read as history on
// the following frame. The original shader's alpha distinguishes a declined
// replacement from an accepted pass and from an output left untouched.
const char kFeedbackShader[] = R"(
Texture2D<float4> image : register(t0);
Texture2D<float2> motion : register(t1);
Texture2D<float4> history : register(t2);
RWTexture2D<float4> result : register(u0);
cbuffer Data : register(b0) { float4 clockValue; float4 offset; };
float4 ResolvePixel(uint2 p)
{
    uint iw, ih, ow, oh;
    image.GetDimensions(iw, ih);
    history.GetDimensions(ow, oh);
    int3 where = int3(p * uint2(iw,ih) / uint2(ow,oh),0);
    float3 a = image.Load(where).rgb;
    float3 b = history.Load(int3(p,0)).rgb;
    float w = saturate(0.2 + offset.x + abs(motion.Load(where).x));
    return float4(lerp(a,b,w),0.25);
}
float4 TemporalPS(float4 position : SV_Position) : SV_Target { return ResolvePixel(uint2(position.xy)); }
// taatone.1: a pass that exposes what it writes, so its values are neither the picture's nor those out of sRGB.
float4 ExposedPS(float4 position : SV_Position) : SV_Target
{
    float4 resolved = ResolvePixel(uint2(position.xy));
    return float4(image.Load(int3(position.xy, 0)).rgb * 3.0 + 1.0, resolved.a);
}
[numthreads(8,8,1)]
void TemporalCS(uint3 id : SV_DispatchThreadID) { result[id.xy] = ResolvePixel(id.xy); }
[numthreads(16,8,1)]
void WideCS(uint3 id : SV_DispatchThreadID) { result[id.xy] = ResolvePixel(id.xy); }
[numthreads(4,8,1)]
void NarrowCS(uint3 id : SV_DispatchThreadID) { result[id.xy] = ResolvePixel(id.xy); }
)";

struct FeedbackReceiver
{
    ID3D11DeviceContext* context = nullptr;
    ID3D11Texture2D* scene = nullptr;
    ID3D11Texture2D* output = nullptr;
    unsigned calls = 0;
    bool accept = false, invalid = false;
    ID3D11RenderTargetView* scaled = nullptr;
    bool decoded = false;   // ReceiveTone: what the pass is expected to say of its output
} receiver;

ID3D11ShaderResourceView* scaleView = nullptr;
ID3D11Texture2D* scaleScreen = nullptr;
bool ReceiveScale(const live11::ColourPass& pass, ID3D11ShaderResourceView** view) noexcept
{
    ++receiver.calls;
    if (pass.picture != receiver.scene || pass.output != receiver.output || pass.width != kWidth
        || pass.height != kHeight || pass.outputWidth != 2*kWidth || pass.outputHeight != 2*kHeight) {
        receiver.invalid = true;
        return false;
    }
    if (scaleScreen) {
        const bool indirect = pass.output != scaleScreen;
        if (live11::ScaleIntermediate(pass.output,scaleScreen) != indirect
            || live11::ScaleIntermediate(pass.output,pass.picture)) receiver.invalid = true;
        live11::Capture early{};
        live11::CaptureFrame(early);
        if (!early.depthFresh || early.depth.width != kWidth || early.depth.height != kHeight)
            receiver.invalid = true;
    }
    if (!receiver.accept) return false;
    scaleView->AddRef();
    *view = scaleView;
    return true;
}

bool ReceiveHdr(const live11::TaaPass& pass) noexcept
{
    ++receiver.calls;
    live11::Capture early{};
    live11::CaptureFrame(early); // as in the interop handler, including a declined warm-up
    if (!live11::SeparateTaaOutput(pass.format, pass.outputFormat)
        || pass.picture != receiver.scene || pass.output != receiver.output) {
        receiver.invalid = true;
        return false;
    }
    if (!receiver.accept) return false;
    const float applied[] = {1, 0, 0, 1};
    receiver.context->ClearRenderTargetView(receiver.scaled, applied);
    return true;
}

bool ReceiveTone(const live11::TaaPass& pass) noexcept
{
    ++receiver.calls;
    if (pass.picture != receiver.scene || pass.output != receiver.output || pass.format != DXGI_FORMAT_R8G8B8A8_UNORM
        || pass.outputFormat != DXGI_FORMAT_R16G16B16A16_FLOAT || pass.decodedOutput != receiver.decoded || pass.x || pass.y
        || pass.width != kWidth || pass.height != kHeight || pass.outputWidth != kWidth || pass.outputHeight != kHeight) {
        receiver.invalid = true;
        return false;
    }
    if (!receiver.accept) return false;
    const float applied[] = {1, 0, 0, 1};
    receiver.context->ClearRenderTargetView(receiver.scaled, applied);
    return true;
}

bool ReceiveTemporal(const live11::TaaPass& pass) noexcept
{
    ++receiver.calls;
    if (!receiver.context || pass.picture != receiver.scene || pass.output != receiver.output
        || pass.x || pass.y || pass.width != kWidth || pass.height != kHeight
        || pass.outputWidth != kWidth * (receiver.scaled ? 2u : 1u)
        || pass.outputHeight != kHeight * (receiver.scaled ? 2u : 1u)
        || pass.format != DXGI_FORMAT_R8G8B8A8_UNORM || pass.outputFormat != pass.format) {
        receiver.invalid = true;
        return false;
    }
    if (receiver.accept && receiver.scaled) {
        const float applied[] = {0.75f, 0.5f, 0.25f, 1};
        receiver.context->ClearRenderTargetView(receiver.scaled,applied);
    } else if (receiver.accept) receiver.context->CopyResource(pass.output, pass.picture);
    return receiver.accept;
}

// temporalvectors.1: as the bridge's handler does, the frame's depth and vectors are taken before DLSS would run.
live11::Capture duniaCapture{};
UINT duniaOver = 1;   // how many times larger the output is than the scene
// stretchdraw.1: the pass writes the scene's size, and the handler's image, in both formats, is for the draw after it.
bool duniaStretched = false;
ID3D11ShaderResourceView* duniaViews[2]{};
bool ReceiveDunia(const live11::TaaPass& pass) noexcept
{
    ++receiver.calls;
    duniaCapture = live11::Capture{};
    live11::CaptureFrame(duniaCapture);
    if (pass.picture != receiver.scene || pass.output != receiver.output || pass.x || pass.y || pass.width != kWidth
        || pass.height != kHeight || pass.outputWidth != kWidth * duniaOver || pass.outputHeight != kHeight * duniaOver
        || pass.format != DXGI_FORMAT_R8G8B8A8_UNORM || pass.outputFormat != DXGI_FORMAT_R8G8B8A8_TYPELESS
        || pass.stretched != duniaStretched || pass.stretched != (pass.image != nullptr)) {
        receiver.invalid = true;
        return false;
    }
    if (!receiver.accept) return false;
    if (pass.stretched) {
        *pass.image = duniaViews[pass.imageFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? 1 : 0];
        (*pass.image)->AddRef();
        return true;
    }
    const float applied[] = {0.75f, 0.5f, 0.25f, 1};
    receiver.context->ClearRenderTargetView(receiver.scaled, applied);
    return true;
}

// skyrim.2: at the full size the pass draws the screen, and the handler fills that. Below it the pass leaves its picture in a
// corner, and the handler's image is for the draw that stretches it.
UINT skyrimOver = 1;            // how many times smaller than the screen the scene is, each way
uint32_t skyrimSample = 1;      // of the engine's eight
ID3D11ShaderResourceView* skyrimView = nullptr;
float SkyrimHalton(uint32_t index, uint32_t base) noexcept
{
    float result = 0.0f, fraction = 1.0f;
    for (; index; index /= base) {
        fraction /= float(base);
        result += fraction * float(index % base);
    }
    return result;
}
bool SkyrimOffset(uint32_t width, uint32_t height, float& x, float& y) noexcept
{
    x = (SkyrimHalton(skyrimSample, 2) - 0.5f) * 2.0f / float(width);
    y = (SkyrimHalton(skyrimSample, 3) - 0.5f) * 2.0f / float(height);
    return width == kWidth && height == kHeight;
}
bool ReceiveSkyrim(const live11::TaaPass& pass) noexcept
{
    ++receiver.calls;
    // As the bridge's: the observer's frame ends here, and the game's draws after it are not seen.
    live11::Capture capture{};
    live11::CaptureFrame(capture);
    const bool corner = skyrimOver > 1;
    if (pass.picture != receiver.scene || pass.output != receiver.output || pass.x || pass.y || pass.width != kWidth / skyrimOver
        || pass.height != kHeight / skyrimOver || pass.outputWidth != kWidth || pass.outputHeight != kHeight
        || pass.direct == corner || pass.corner != corner || pass.stretched != corner || (pass.image != nullptr) != corner) {
        receiver.invalid = true;
        return false;
    }
    if (!receiver.accept) return false;
    if (corner) {
        *pass.image = skyrimView;
        skyrimView->AddRef();
        return true;
    }
    const float applied[] = {0.75f, 0.5f, 0.25f, 1};
    receiver.context->ClearRenderTargetView(receiver.scaled, applied);
    return true;
}

// respawn.1: as the bridge's handler does, the frame's depth and vectors are taken before the game's own pass runs.
UINT respawnOver = 1;           // how many times smaller than the screen the scene is, each way
live11::Capture respawnCapture{};
ID3D11ShaderResourceView* respawnView = nullptr;
bool ReceiveRespawn(const live11::TaaPass& pass) noexcept
{
    ++receiver.calls;
    respawnCapture = live11::Capture{};
    live11::CaptureFrame(respawnCapture);
    if (pass.picture != receiver.scene || pass.output != receiver.output || pass.x || pass.y || pass.width != kWidth / respawnOver
        || pass.height != kHeight / respawnOver || pass.outputWidth != kWidth || pass.outputHeight != kHeight
        || pass.format != DXGI_FORMAT_R16G16B16A16_FLOAT || pass.outputFormat != DXGI_FORMAT_R16G16B16A16_FLOAT
        || pass.imageFormat != DXGI_FORMAT_R16G16B16A16_FLOAT || !pass.stretched || !pass.beside || pass.corner || pass.direct || !pass.image) {
        receiver.invalid = true;
        return false;
    }
    if (!receiver.accept) return false;
    *pass.image = respawnView;
    respawnView->AddRef();
    return true;
}

int Fail(const char* what)
{
    std::printf("FAILED: %s\n", what);
    return 1;
}

int Skip(const char* what)
{
    std::printf("SKIPPED: %s\n", what);
    return 77;
}

ComPtr<ID3DBlob> Compile(const char* source, size_t size, const char* entry, const char* target)
{
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, size, nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors)))
    {
        std::printf("shader %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return nullptr;
    }
    return code;
}

float HalfToFloat(uint16_t half)
{
    const int exponent = (half >> 10) & 0x1F, mantissa = half & 0x3FF;
    float value = 0.0f;
    if (exponent == 0) value = std::ldexp(float(mantissa), -24);
    else if (exponent == 31) value = mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    else value = std::ldexp(float(mantissa + 1024), exponent - 25);
    return (half & 0x8000) ? -value : value;
}

// Everything the context has queued, finished. The observer copies into texture objects of its own; the one the test
// opens from a shared handle is another object over the same memory, and Direct3D 11 orders work per object, so a
// readback through it could otherwise run beside the copy (on WARP once, 5 Dec: the shared velocity part this frame's,
// part the last). The bridge reads after a fence it signals on the game's context once CaptureFrame has run
// (live_d3d11.h); this is that fence.
bool Settle(ID3D11Device* device, ID3D11DeviceContext* context)
{
    ComPtr<ID3D11Device5> device5;
    ComPtr<ID3D11DeviceContext4> context4;
    ComPtr<ID3D11Fence> fence;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device5))) || FAILED(context->QueryInterface(IID_PPV_ARGS(&context4)))
        || FAILED(device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence)
    {
        std::printf("readback: no fence to wait for the context's work with\n");
        return false;
    }
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    bool settled = event && SUCCEEDED(context4->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event));
    if (settled)
    {
        context->Flush();
        settled = WaitForSingleObject(event, 10000) == WAIT_OBJECT_0;
    }
    if (event) CloseHandle(event);
    if (!settled) std::printf("readback: the context's work did not finish within 10 s\n");
    return settled;
}

// Every texel of a texture, through a staging copy, once everything queued before it has finished (Settle).
bool ReadBack(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture, size_t texelBytes,
    std::vector<uint8_t>& texels)
{
    if (!Settle(device, context)) return false;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    const size_t rowBytes = size_t(desc.Width) * texelBytes;
    texels.resize(rowBytes * desc.Height);
    for (UINT row = 0; row < desc.Height; ++row)
        std::memcpy(texels.data() + rowBytes * row, static_cast<const uint8_t*>(mapped.pData) + size_t(mapped.RowPitch) * row, rowBytes);
    context->Unmap(staging.Get(), 0);
    return true;
}

// The columns and rows a draw covered, from one flag per texel of a scene-sized texture. False: it covered nothing,
// or what it covered is not one solid rectangle of texels.
bool CoveredSpan(const std::vector<uint8_t>& covered, Span& span)
{
    span = Span{int(kWidth), int(kHeight), -1, -1};
    size_t count = 0;
    for (UINT row = 0; row < kHeight; ++row)
        for (UINT column = 0; column < kWidth; ++column)
        {
            if (!covered[size_t(row) * kWidth + column]) continue;
            ++count;
            span.left = (std::min)(span.left, int(column));
            span.top = (std::min)(span.top, int(row));
            span.right = (std::max)(span.right, int(column));
            span.bottom = (std::max)(span.bottom, int(row));
        }
    return count && count == size_t(span.right - span.left + 1) * size_t(span.bottom - span.top + 1);
}

bool SpanIs(const char* what, const Span& found, const Span& wanted)
{
    if (found == wanted) return true;
    std::printf("%s: columns %d..%d rows %d..%d, expected columns %d..%d rows %d..%d\n", what, found.left, found.right, found.top,
        found.bottom, wanted.left, wanted.right, wanted.top, wanted.bottom);
    return false;
}

// What the observer needs from the device, and the test needs to look at the result: a texture in this format,
// shared by NT handle, that opens again on the same device.
bool SharesAndOpens(ID3D11Device1* device, DXGI_FORMAT format)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 16;
    desc.Height = 16;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> probe, opened;
    ComPtr<IDXGIResource1> resource;
    HANDLE handle = nullptr;
    const bool shares = SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &probe)) && SUCCEEDED(probe.As(&resource))
        && SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle))
        && handle && SUCCEEDED(device->OpenSharedResource1(handle, IID_PPV_ARGS(&opened))) && opened;
    if (handle) CloseHandle(handle);
    return shares;
}

// What the "game" has bound at Present, as the context reports it.
struct BoundState
{
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11DepthStencilView> depth;
    ComPtr<ID3D11ComputeShader> compute;
    ComPtr<ID3D11ShaderResourceView> computeInput;
    ComPtr<ID3D11UnorderedAccessView> computeOutput;
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11PixelShader> pixel;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11Buffer> computeConstants;
    ComPtr<ID3D11DepthStencilState> depthState;
    UINT stencilReference = 0;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    UINT viewports = 1;
    D3D11_VIEWPORT viewport{};
};

BoundState ReadState(ID3D11DeviceContext* context)
{
    BoundState bound;
    context->OMGetRenderTargets(1, &bound.target, &bound.depth);
    context->CSGetShader(&bound.compute, nullptr, nullptr);
    context->CSGetShaderResources(0, 1, &bound.computeInput);
    context->CSGetUnorderedAccessViews(0, 1, &bound.computeOutput);
    context->VSGetShader(&bound.vertex, nullptr, nullptr);
    context->PSGetShader(&bound.pixel, nullptr, nullptr);
    context->VSGetConstantBuffers(0, 1, &bound.constants);
    context->CSGetConstantBuffers(0, 1, &bound.computeConstants);
    context->OMGetDepthStencilState(&bound.depthState, &bound.stencilReference);
    context->IAGetPrimitiveTopology(&bound.topology);
    context->RSGetViewports(&bound.viewports, &bound.viewport);
    return bound;
}

bool Same(const BoundState& a, const BoundState& b)
{
    return a.target.Get() == b.target.Get() && a.depth.Get() == b.depth.Get() && a.compute.Get() == b.compute.Get()
        && a.computeInput.Get() == b.computeInput.Get() && a.computeOutput.Get() == b.computeOutput.Get()
        && a.vertex.Get() == b.vertex.Get() && a.pixel.Get() == b.pixel.Get() && a.constants.Get() == b.constants.Get()
        && a.computeConstants.Get() == b.computeConstants.Get()
        && a.depthState.Get() == b.depthState.Get() && a.stencilReference == b.stencilReference && a.topology == b.topology
        && a.viewports == b.viewports && !std::memcmp(&a.viewport, &b.viewport, sizeof(a.viewport));
}

int Run(bool singleThreaded)
{
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_9_1;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> immediate;
    const UINT flags = singleThreaded ? UINT(D3D11_CREATE_DEVICE_SINGLETHREADED) : 0u;
    HRESULT created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, UINT(std::size(levels)),
        D3D11_SDK_VERSION, &device, &level, &immediate);
    // A runtime that does not know 11_1 refuses the whole list.
    if (created == E_INVALIDARG)
        created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels + 1, 1, D3D11_SDK_VERSION, &device, &level,
            &immediate);
    if (FAILED(created) || !device || !immediate || level < D3D_FEATURE_LEVEL_11_0) return Skip("no WARP device at feature level 11_0");
    ComPtr<ID3D11Device1> device1;
    if (FAILED(device.As(&device1)) || !device1) return Skip("the device has no ID3D11Device1");
    // Discards exist from DirectX 11.1 on; without them every frame ends its depth segment with a clear.
    ComPtr<ID3D11DeviceContext1> immediate1;
    if (FAILED(immediate.As(&immediate1))) immediate1.Reset();
    ComPtr<ID3D11Multithread> protection;
    if (singleThreaded || FAILED(immediate.As(&protection))) protection.Reset();
    if (singleThreaded) {
        // The point of the mode: no deferred context, so the depth pass has to run on the immediate context.
        ComPtr<ID3D11DeviceContext> deferred;
        if (SUCCEEDED(device->CreateDeferredContext(0, &deferred)) && deferred)
            return Fail("a single-threaded device made a deferred context");
    }

    if (!SharesAndOpens(device1.Get(), DXGI_FORMAT_R32_FLOAT) || !SharesAndOpens(device1.Get(), DXGI_FORMAT_R16G16_FLOAT))
        return Skip("WARP shares no R32_FLOAT or R16G16_FLOAT texture by NT handle that opens on the same device");

    const auto sceneVsCode = Compile(kSceneShaders, sizeof(kSceneShaders) - 1, "SceneVS", "vs_5_0");
    const auto scenePsCode = Compile(kSceneShaders, sizeof(kSceneShaders) - 1, "ScenePS", "ps_5_0");
    const auto idleCode = Compile(kIdleShader, sizeof(kIdleShader) - 1, "IdleCS", "cs_5_0");
    if (!sceneVsCode || !scenePsCode || !idleCode) return Fail("the test's shaders did not compile");
    ComPtr<ID3D11VertexShader> sceneVs;
    ComPtr<ID3D11PixelShader> scenePs;
    ComPtr<ID3D11ComputeShader> idleCs;
    if (FAILED(device->CreateVertexShader(sceneVsCode->GetBufferPointer(), sceneVsCode->GetBufferSize(), nullptr, &sceneVs))
        || FAILED(device->CreatePixelShader(scenePsCode->GetBufferPointer(), scenePsCode->GetBufferSize(), nullptr, &scenePs))
        || FAILED(device->CreateComputeShader(idleCode->GetBufferPointer(), idleCode->GetBufferSize(), nullptr, &idleCs)))
        return Fail("shaders");

    const auto makeTexture = [&](UINT width, UINT height, DXGI_FORMAT format, UINT bindFlags, ComPtr<ID3D11Texture2D>& made) {
        D3D11_TEXTURE2D_DESC textureDesc{};
        textureDesc.Width = width;
        textureDesc.Height = height;
        textureDesc.MipLevels = 1;
        textureDesc.ArraySize = 1;
        textureDesc.Format = format;
        textureDesc.SampleDesc.Count = 1;
        textureDesc.BindFlags = bindFlags;
        return SUCCEEDED(device->CreateTexture2D(&textureDesc, nullptr, &made));
    };
    ComPtr<ID3D11Texture2D> sceneDepth, velocity, decoyDepth, decoyColor, idle;
    if (!makeTexture(kWidth, kHeight, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL, sceneDepth)
        || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, velocity)
        || !makeTexture(kDecoyWidth, kDecoyHeight, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL, decoyDepth)
        || !makeTexture(kDecoyWidth, kDecoyHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, decoyColor)
        || !makeTexture(64, 64, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS, idle))
        return Fail("targets");
    ComPtr<ID3D11DepthStencilView> sceneDsv, decoyDsv;
    ComPtr<ID3D11RenderTargetView> velocityRtv, decoyRtv;
    ComPtr<ID3D11ShaderResourceView> velocitySrv;
    ComPtr<ID3D11UnorderedAccessView> idleUav;
    if (FAILED(device->CreateDepthStencilView(sceneDepth.Get(), nullptr, &sceneDsv))
        || FAILED(device->CreateDepthStencilView(decoyDepth.Get(), nullptr, &decoyDsv))
        || FAILED(device->CreateRenderTargetView(velocity.Get(), nullptr, &velocityRtv))
        || FAILED(device->CreateRenderTargetView(decoyColor.Get(), nullptr, &decoyRtv))
        || FAILED(device->CreateShaderResourceView(velocity.Get(), nullptr, &velocitySrv))
        || FAILED(device->CreateUnorderedAccessView(idle.Get(), nullptr, &idleUav)))
        return Fail("views");

    // Reversed depth, as the game the observer was written against: far is 0 and nearer is greater.
    D3D11_DEPTH_STENCIL_DESC stateDesc{};
    stateDesc.DepthEnable = TRUE;
    stateDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    stateDesc.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    stateDesc.StencilReadMask = D3D11_DEFAULT_STENCIL_READ_MASK;
    stateDesc.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
    stateDesc.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS};
    stateDesc.BackFace = stateDesc.FrontFace;
    ComPtr<ID3D11DepthStencilState> depthState;
    if (FAILED(device->CreateDepthStencilState(&stateDesc, &depthState))) return Fail("depth-stencil state");
    // A full-screen pass over the scene's depth neither compares nor writes it; a see-through object compares alone.
    ComPtr<ID3D11DepthStencilState> passState, glassState;
    D3D11_DEPTH_STENCIL_DESC smallDesc = stateDesc;
    smallDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(device->CreateDepthStencilState(&smallDesc, &glassState))) return Fail("the see-through depth-stencil state");
    smallDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    if (FAILED(device->CreateDepthStencilState(&smallDesc, &passState))) return Fail("the pass's depth-stencil state");

    D3D11_BUFFER_DESC bufferDesc{};
    bufferDesc.ByteWidth = UINT(4 * sizeof(float));
    bufferDesc.Usage = D3D11_USAGE_DEFAULT;
    bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> constants;
    if (FAILED(device->CreateBuffer(&bufferDesc, nullptr, &constants))) return Fail("constant buffer");

    // For the jitter cases: the rectangle, and a scene-sized colour target that is no velocity candidate and is
    // drawn to with no depth target.
    const auto rectVsCode = Compile(kSceneShaders, sizeof(kSceneShaders) - 1, "RectVS", "vs_5_0");
    ComPtr<ID3D11VertexShader> rectVs;
    if (!rectVsCode || FAILED(device->CreateVertexShader(rectVsCode->GetBufferPointer(), rectVsCode->GetBufferSize(), nullptr, &rectVs)))
        return Fail("the rectangle's vertex shader");
    ComPtr<ID3D11Texture2D> plain, finish;
    ComPtr<ID3D11RenderTargetView> plainRtv, finishRtv;
    if (!makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, plain)
        || FAILED(device->CreateRenderTargetView(plain.Get(), nullptr, &plainRtv)))
        return Fail("the plain colour target");
    // Where a camera's last full-screen pass writes its finished image (Subnautica's, with the scene's depth bound).
    if (!makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, finish)
        || FAILED(device->CreateRenderTargetView(finish.Get(), nullptr, &finishRtv)))
        return Fail("the finishing colour target");
    ID3D11RenderTargetView* const finishTarget = finishRtv.Get();
    // For the game-effect case: this frame's picture, a tile buffer a sixteenth of the scene's size, and the target of
    // the motion blur's last pass.
    ComPtr<ID3D11Texture2D> picture, tiles, blurred;
    ComPtr<ID3D11RenderTargetView> pictureRtv, tilesRtv, blurredRtv;
    ComPtr<ID3D11ShaderResourceView> pictureSrv, tilesSrv;
    if (!makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, picture)
        || !makeTexture(kWidth / 16, kHeight / 16, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, tiles)
        || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, blurred)
        || FAILED(device->CreateRenderTargetView(picture.Get(), nullptr, &pictureRtv))
        || FAILED(device->CreateRenderTargetView(tiles.Get(), nullptr, &tilesRtv))
        || FAILED(device->CreateRenderTargetView(blurred.Get(), nullptr, &blurredRtv))
        || FAILED(device->CreateShaderResourceView(picture.Get(), nullptr, &pictureSrv))
        || FAILED(device->CreateShaderResourceView(tiles.Get(), nullptr, &tilesSrv)))
        return Fail("the game-effect targets");
    ID3D11RenderTargetView* const pictureTarget = pictureRtv.Get();
    ID3D11RenderTargetView* const tilesTarget = tilesRtv.Get();
    ID3D11RenderTargetView* const blurredTarget = blurredRtv.Get();
    // For the temporal anti-aliasing case: its two history textures (one read, the other written, swapped each frame)
    // and its constants, with its camera offset at floats 4-5.
    ComPtr<ID3D11Texture2D> histories[2];
    ComPtr<ID3D11RenderTargetView> historyRtvs[2];
    ComPtr<ID3D11ShaderResourceView> historySrvs[2];
    for (uint32_t index = 0; index < 2; ++index)
        if (!makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, histories[index])
            || FAILED(device->CreateRenderTargetView(histories[index].Get(), nullptr, &historyRtvs[index]))
            || FAILED(device->CreateShaderResourceView(histories[index].Get(), nullptr, &historySrvs[index])))
            return Fail("the temporal anti-aliasing histories");
    D3D11_BUFFER_DESC taaDesc{};
    taaDesc.ByteWidth = 64;
    taaDesc.Usage = D3D11_USAGE_DEFAULT;
    taaDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> taaConstants;
    if (FAILED(device->CreateBuffer(&taaDesc, nullptr, &taaConstants))) return Fail("the temporal anti-aliasing constants");
    const float shapeValues[8] = {kRectLeft, kRectTop, kRectRight, kRectBottom, float(kWidth), float(kHeight), 0.0f, 0.0f};
    D3D11_BUFFER_DESC shapeDesc{};
    shapeDesc.ByteWidth = UINT(sizeof(shapeValues));
    shapeDesc.Usage = D3D11_USAGE_IMMUTABLE;
    shapeDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA shapeData{};
    shapeData.pSysMem = shapeValues;
    ComPtr<ID3D11Buffer> shape;
    if (FAILED(device->CreateBuffer(&shapeDesc, &shapeData, &shape))) return Fail("the rectangle's constant buffer");
    ID3D11RenderTargetView* const plainTarget = plainRtv.Get();
    ID3D11Buffer* const rectBuffers[2] = {constants.Get(), shape.Get()};
    const float noColour[4] = {};
    const auto rectPipeline = [&]() {
        immediate->OMSetDepthStencilState(depthState.Get(), 0);
        immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        immediate->VSSetShader(rectVs.Get(), nullptr, 0);
        immediate->PSSetShader(scenePs.Get(), nullptr, 0);
        immediate->VSSetConstantBuffers(0, 2, rectBuffers);
        immediate->PSSetConstantBuffers(0, 1, rectBuffers);
    };
    // The columns and rows of the plain target a draw covered: the pixel shader's alpha of 1 over the cleared 0.
    const auto plainSpan = [&](Span& span) {
        std::vector<uint8_t> texels, covered(size_t(kWidth) * kHeight);
        if (!ReadBack(device.Get(), immediate.Get(), plain.Get(), 4, texels)) return false;
        for (size_t texel = 0; texel < covered.size(); ++texel) covered[texel] = texels[texel * 4 + 3] != 0;
        return CoveredSpan(covered, span);
    };

    // WARP itself, before the observer is attached and any hook is in place: the rectangle through the test's own
    // viewports. Everything below rests on a viewport moved by a quarter pixel moving what is drawn through it.
    {
        const float values[4] = {0.5f, 0.5f, -0.25f, 0.0f};
        immediate->UpdateSubresource(constants.Get(), 0, nullptr, values, 0, 0);
        rectPipeline();
        immediate->OMSetRenderTargets(1, &plainTarget, nullptr);
        D3D11_VIEWPORT viewport{};
        viewport.Width = float(kWidth);
        viewport.Height = float(kHeight);
        viewport.MaxDepth = 1.0f;
        Span span;
        immediate->RSSetViewports(1, &viewport);
        immediate->ClearRenderTargetView(plainTarget, noColour);
        immediate->Draw(4, 0);
        if (!plainSpan(span) || !SpanIs("WARP, the test's own viewport", span, kSpanOwn))
            return Fail("the test's rectangle does not cover the pixels it was placed for");
        viewport.TopLeftX = 0.25f;
        viewport.TopLeftY = -0.25f;
        immediate->RSSetViewports(1, &viewport);
        immediate->ClearRenderTargetView(plainTarget, noColour);
        immediate->Draw(4, 0);
        if (!plainSpan(span)) return Fail("the rectangle through a moved viewport is not one solid rectangle");
        if (span == kSpanOwn) return Skip("WARP ignores a viewport's fractional origin");
        if (!SpanIs("WARP, a viewport moved by (0.25, -0.25)", span, kSpanRightUp))
            return Fail("a viewport moved by a quarter pixel did not move the rectangle's edges as computed");
        immediate->OMSetRenderTargets(0, nullptr, nullptr);
    }

    // The worst moment to place hooks: right after a Flush the context's table shows the runtime's after-Flush bodies
    // of the draws and clears, and the first draw, clear, copy or update puts the ordinary ones back.
    immediate->Flush();
    if (!live11::Attach(device.Get(), immediate.Get(), kWidth, kHeight)) return Fail("Attach (the log line above says why)");
    if (!live11::Attached()) return Fail("Attached() after Attach");

    D3D11_VIEWPORT sceneViewport{}, decoyViewport{};
    sceneViewport.Width = float(kWidth);
    sceneViewport.Height = float(kHeight);
    sceneViewport.MaxDepth = 1.0f;
    decoyViewport.Width = float(kDecoyWidth);
    decoyViewport.Height = float(kDecoyHeight);
    decoyViewport.MaxDepth = 1.0f;
    ID3D11Buffer* const buffer = constants.Get();
    ID3D11RenderTargetView* const sceneTarget = velocityRtv.Get();
    ID3D11RenderTargetView* const decoyTarget = decoyRtv.Get();
    ID3D11ShaderResourceView* const idleInput = velocitySrv.Get();
    ID3D11ShaderResourceView* const noInput = nullptr;
    ID3D11UnorderedAccessView* const idleOutput = idleUav.Get();

    uint64_t depthGeneration = 0, velocityGeneration = 0, depthKey = 0, velocityKey = 0;
    char line[512]{};
    for (int frame = 0; frame < kFrames; ++frame)
    {
        // Different every frame, so a stale copy is told from this frame's. The velocity values are exact in half floats.
        const float depthValue = 0.25f + 0.0625f * float(frame);
        const float velocityX = 0.5f * float(frame + 1), velocityY = -0.25f;
        const float values[4] = {depthValue, velocityX, velocityY, 0.0f};
        if (frame == kProtectedFrom && protection) protection->SetMultithreadProtected(TRUE);
        immediate->UpdateSubresource(constants.Get(), 0, nullptr, values, 0, 0);

        // On odd frames the call after each Flush runs through the runtime's after-Flush body of its function.
        const bool swapped = (frame & 1) != 0;
        // The scene: depth cleared to far, then draws that write depth with the velocity target beside it.
        immediate->CSSetShaderResources(0, 1, &noInput);
        if (swapped) immediate->Flush();
        immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
        if (swapped) immediate->Flush();
        immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
        immediate->OMSetDepthStencilState(depthState.Get(), 0);
        immediate->RSSetViewports(1, &sceneViewport);
        immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        immediate->VSSetShader(sceneVs.Get(), nullptr, 0);
        immediate->PSSetShader(scenePs.Get(), nullptr, 0);
        immediate->VSSetConstantBuffers(0, 1, &buffer);
        immediate->PSSetConstantBuffers(0, 1, &buffer);
        for (uint32_t draw = 0; draw < kSceneDraws; ++draw) immediate->Draw(3, 0);
        // As Unity leaves it: the targets unbound, and the depth gone again long before Present.
        const bool discard = immediate1 && (frame == kProtectedFrom - 1 || frame == kFrames - 1);
        immediate->OMSetRenderTargets(0, nullptr, nullptr);
        if (swapped) immediate->Flush();
        if (discard) immediate1->DiscardView(sceneDsv.Get());
        else immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);

        // The decoy: a small depth target with more draws than the scene's.
        immediate->ClearDepthStencilView(decoyDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
        immediate->OMSetRenderTargets(1, &decoyTarget, decoyDsv.Get());
        immediate->RSSetViewports(1, &decoyViewport);
        for (uint32_t draw = 0; draw < kDecoyDraws; ++draw) immediate->Draw(3, 0);

        // What is bound at Present, compute stage included: the observer's depth pass is a compute pass.
        immediate->CSSetShader(idleCs.Get(), nullptr, 0);
        immediate->CSSetShaderResources(0, 1, &idleInput);
        immediate->CSSetUnorderedAccessViews(0, 1, &idleOutput, nullptr);

        const BoundState before = ReadState(immediate.Get());
        if (before.target.Get() != decoyTarget || before.depth.Get() != decoyDsv.Get() || before.compute.Get() != idleCs.Get()
            || before.computeInput.Get() != idleInput || before.computeOutput.Get() != idleOutput)
            return Fail("the test's own state did not bind");
        live11::Capture capture;
        const bool reported = live11::CaptureFrame(capture);
        const BoundState after = ReadState(immediate.Get());
        if (!Same(before, after)) return Fail("CaptureFrame changed what the context has bound");
        live11::EndFrame();
        if (!Same(before, ReadState(immediate.Get()))) return Fail("EndFrame changed what the context has bound");
        live11::Describe(line, sizeof(line));
        std::printf("frame %d: %s\n", frame, line);

        // The first frame only tells the observer which targets are the scene's, and so does the first it sees
        // through the bodies multithread protection brought.
        if (frame < 2 || (frame >= kProtectedFrom && frame < kProtectedFrom + 2)) continue;
        if (!reported) return Fail("CaptureFrame reported nothing");
        if (!capture.depthFresh) return Fail("no fresh depth");
        if (!capture.reversedKnown || !capture.reversed) return Fail("reversed depth was not recognised from the clear to 0");
        if (!capture.depth.handle || !capture.depth.generation) return Fail("no shared depth texture");
        if (capture.depth.format != DXGI_FORMAT_R32_FLOAT || capture.depth.width != kWidth || capture.depth.height != kHeight)
            return Fail("the shared depth texture is not the scene's size in R32_FLOAT (was the decoy picked?)");
        if (!capture.depthKey || capture.depthDraws != kSceneDraws) return Fail("depth key or draw count");
        if (capture.depthTargets != 1) return Fail("depthTargets: the decoy is not scene-sized and must not count");
        if (!capture.velocityFresh) return Fail("no fresh velocity");
        if (!capture.velocity.handle || !capture.velocity.generation) return Fail("no shared velocity texture");
        if (capture.velocityFormat != DXGI_FORMAT_R16G16_FLOAT || capture.velocity.format != DXGI_FORMAT_R16G16_FLOAT
            || capture.velocity.width != kWidth || capture.velocity.height != kHeight)
            return Fail("the shared velocity texture's format or size");
        if (!capture.velocityKey || capture.velocityDraws != kSceneDraws) return Fail("velocity key or draw count");
        if (capture.velocityCandidates != 1) return Fail("velocityCandidates");
        // A steady scene keeps its textures and its identities.
        if (frame > 2 && frame != kProtectedFrom + 2
            && (capture.depth.generation != depthGeneration || capture.velocity.generation != velocityGeneration
                || capture.depthKey != depthKey || capture.velocityKey != velocityKey))
            return Fail("a shared texture was created again, or a key changed, in a steady scene");
        depthGeneration = capture.depth.generation;
        velocityGeneration = capture.velocity.generation;
        depthKey = capture.depthKey;
        velocityKey = capture.velocityKey;
        if (std::strncmp(line, "d3d11 depth=1 ", 14)) return Fail("Describe: not the line of an attached observer with one depth target");
        if (!std::strstr(line, discard ? "copied=discard" : "copied=clear"))
            return Fail("Describe: the depth copy was not taken at the call that ended the segment");
        if (!std::strstr(line, "copied=unbind")) return Fail("Describe: the velocity copy was not taken when the target was unbound");
        if (!std::strstr(line, "rev=1")) return Fail("Describe: reversed depth");

        ComPtr<ID3D11Texture2D> sharedDepth, sharedVelocity;
        if (FAILED(device1->OpenSharedResource1(capture.depth.handle, IID_PPV_ARGS(&sharedDepth))) || !sharedDepth)
            return Fail("the shared depth handle did not open");
        if (FAILED(device1->OpenSharedResource1(capture.velocity.handle, IID_PPV_ARGS(&sharedVelocity))) || !sharedVelocity)
            return Fail("the shared velocity handle did not open");
        D3D11_TEXTURE2D_DESC openedDesc{};
        sharedDepth->GetDesc(&openedDesc);
        if (openedDesc.Format != DXGI_FORMAT_R32_FLOAT || openedDesc.Width != kWidth || openedDesc.Height != kHeight)
            return Fail("the opened depth texture is not what the capture described");

        std::vector<uint8_t> texels;
        if (!ReadBack(device.Get(), immediate.Get(), sharedDepth.Get(), sizeof(float), texels)) return Fail("depth readback");
        for (size_t at = 0; at < texels.size(); at += sizeof(float))
        {
            float value = 0.0f;
            std::memcpy(&value, texels.data() + at, sizeof(value));
            if (std::fabs(value - depthValue) <= kDepthTolerance) continue;
            std::printf("depth texel %zu is %.6f, the draws wrote %.6f\n", at / sizeof(float), double(value), double(depthValue));
            return Fail(value == 0.0f ? "the shared depth is the flat, cleared depth: the copy was not taken before the clear"
                                      : "the shared depth is not this frame's");
        }
        if (!ReadBack(device.Get(), immediate.Get(), sharedVelocity.Get(), 2 * sizeof(uint16_t), texels)) return Fail("velocity readback");
        for (size_t at = 0; at < texels.size(); at += 2 * sizeof(uint16_t))
        {
            uint16_t stored[2]{};
            std::memcpy(stored, texels.data() + at, sizeof(stored));
            const float x = HalfToFloat(stored[0]), y = HalfToFloat(stored[1]);
            if (x == velocityX && y == velocityY) continue;
            std::printf("velocity texel %zu is (%.4f, %.4f), the draws wrote (%.4f, %.4f)\n", at / (2 * sizeof(uint16_t)), double(x),
                double(y), double(velocityX), double(velocityY));
            return Fail("the shared velocity texels are not this frame's");
        }
    }

    // The cases below run on the bodies the hooks were placed on first: every one of them has its hook by now.
    if (protection) protection->SetMultithreadProtected(FALSE);

    // ---- SetJitter ----
    // The observer has picked the scene's depth target by now. Every frame below draws the rectangle kSceneDraws
    // times into the scene's targets, and where it landed is read from the depth the observer hands over.
    immediate->CSSetShaderResources(0, 1, &noInput);
    rectPipeline();
    float rectDepth = 0.5f;
    // A frame starts: a depth of its own for the rectangle, so that a stale capture is told from this frame's, and
    // the scene's depth cleared to far.
    const auto beginFrame = [&]() {
        rectDepth = rectDepth < 0.9f ? rectDepth + 0.03125f : 0.5f;   // in front of the far plane however many frames run
        const float values[4] = {rectDepth, 0.5f, -0.25f, 0.0f};
        immediate->UpdateSubresource(constants.Get(), 0, nullptr, values, 0, 0);
        immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
    };
    // Two instances of the rectangle a draw: one instance of six vertices or fewer is shaped like a full-screen pass,
    // which the offset leaves alone (the case after the four below).
    const auto drawRect = [&](uint32_t draws) {
        for (uint32_t draw = 0; draw < draws; ++draw) immediate->DrawInstanced(4, 2, 0, 0);
    };
    // The rectangle once more, into the plain target with no depth target and without setting the viewport again:
    // whatever the scene's pass was drawn through, this must go through the game's own viewport.
    const auto otherPass = [&]() {
        immediate->ClearRenderTargetView(plainTarget, noColour);
        immediate->OMSetRenderTargets(1, &plainTarget, nullptr);
        immediate->Draw(4, 0);
    };
    // As Unity leaves the scene: the targets unbound, and the depth gone again before Present.
    const auto leaveScene = [&]() {
        immediate->OMSetRenderTargets(0, nullptr, nullptr);
        immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
    };
    // Whether RSGetViewports answers with the game's own viewport, bit for bit.
    const auto ownViewport = [&]() {
        UINT count = 1;
        D3D11_VIEWPORT reported{};
        immediate->RSGetViewports(&count, &reported);
        return count == 1 && !std::memcmp(&reported, &sceneViewport, sizeof(reported));
    };
    // The columns and rows the rectangle covered in the depth a capture shares: its own depth where it was drawn,
    // the cleared far plane everywhere else.
    const auto depthSpan = [&](const live11::Capture& capture, Span& span) {
        ComPtr<ID3D11Texture2D> shared;
        std::vector<uint8_t> texels, covered(size_t(kWidth) * kHeight);
        if (!capture.depth.handle || capture.depth.width != kWidth || capture.depth.height != kHeight
            || FAILED(device1->OpenSharedResource1(capture.depth.handle, IID_PPV_ARGS(&shared))) || !shared
            || !ReadBack(device.Get(), immediate.Get(), shared.Get(), sizeof(float), texels))
            return false;
        for (size_t texel = 0; texel < covered.size(); ++texel)
        {
            float value = 0.0f;
            std::memcpy(&value, texels.data() + texel * sizeof(float), sizeof(value));
            covered[texel] = std::fabs(value - rectDepth) <= kDepthTolerance;
            if (covered[texel] || value == 0.0f) continue;
            std::printf("depth texel %zu is %.6f: neither the rectangle's %.6f nor the cleared far plane\n", texel, double(value),
                double(rectDepth));
            return false;
        }
        return CoveredSpan(covered, span);
    };
    // What a capture has to say about the frame's depth and the offset its draws ran through.
    const auto captureIs = [&](const live11::Capture& capture, bool jittered, float x, float y, bool mixed) {
        if (capture.depthFresh && capture.depthDraws == kSceneDraws && capture.jittered == jittered && capture.jitterX == x
            && capture.jitterY == y && capture.jitterMixed == mixed)
            return true;
        std::printf("capture: fresh=%d draws=%u jittered=%d offset=(%.3f, %.3f) mixed=%d, expected fresh=1 draws=%u jittered=%d "
                    "offset=(%.3f, %.3f) mixed=%d\n",
            capture.depthFresh, capture.depthDraws, capture.jittered, double(capture.jitterX), double(capture.jitterY),
            capture.jitterMixed, kSceneDraws, jittered, double(x), double(y), mixed);
        return false;
    };
    // Present, as the bridge does it.
    const auto present = [&](live11::Capture& capture) {
        capture = live11::Capture{};
        live11::CaptureFrame(capture);
        live11::EndFrame();
        live11::Describe(line, sizeof(line));
        std::printf("jitter: %s\n", line);
    };

    struct JitterCase
    {
        const char* name;
        float x, y;            // the offset set before the frame
        bool viewportFirst;    // the viewport is set before the scene's targets are bound, not after
        Span scene;            // the columns and rows the scene's pass has to cover
    };
    const JitterCase cases[] = {
        {"no offset", 0.0f, 0.0f, false, kSpanOwn},
        {"right and up, the viewport set while the scene's depth is bound", 0.25f, -0.25f, false, kSpanRightUp},
        {"left and down, the scene's depth bound while the viewport is set", -0.25f, 0.25f, true, kSpanLeftDown},
        {"no offset again", 0.0f, 0.0f, true, kSpanOwn},
    };
    for (const JitterCase& test : cases)
    {
        std::printf("jitter: %s\n", test.name);
        const bool jittered = test.x != 0.0f || test.y != 0.0f;
        live11::SetJitter(test.x, test.y);
        beginFrame();
        if (test.viewportFirst) immediate->RSSetViewports(1, &sceneViewport);
        immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
        if (!test.viewportFirst) immediate->RSSetViewports(1, &sceneViewport);
        drawRect(kSceneDraws);
        if (!ownViewport()) return Fail("RSGetViewports did not answer with the game's own viewport while the scene's depth was bound");
        otherPass();
        if (!ownViewport()) return Fail("RSGetViewports did not answer with the game's own viewport after the scene's pass");
        leaveScene();
        live11::Capture capture;
        present(capture);

        if (!captureIs(capture, jittered, test.x, test.y, false))
            return Fail("the capture does not name the offset the scene was drawn with");
        Span scene, other;
        if (!depthSpan(capture, scene)) return Fail("the rectangle in the shared depth");
        if (!SpanIs("scene depth", scene, test.scene))
            return Fail(jittered ? "the scene's pass was not moved by the offset" : "the scene's pass was moved with no offset set");
        if (!plainSpan(other)) return Fail("the rectangle in the plain target");
        if (!SpanIs("plain target", other, kSpanOwn))
            return Fail("a pass with no depth target was moved: the game's viewport was not put back when the scene's depth left");
        // Describe: no viewport moved and no offset, or some moved and the offset the depth was drawn with.
        char field[48]{};
        std::snprintf(field, sizeof(field), "@%.3f,%.3f", double(test.x), double(test.y));
        if (!std::strstr(line, field) || (std::strstr(line, " jit=0@") != nullptr) == jittered)
            return Fail("Describe: the jit field does not say what was moved");
    }

    // jitteredge.1: a scene that covers its whole target. Moved left or up by any part of a pixel the viewport ends short of
    // the target, and the last column or row of the depth handed over is the cleared far plane however far the geometry
    // reaches. Those two lines and no others, and only in a frame live_policy::OwnJitter names: what the composer and
    // edge_lines.h write over (scenefeed-live-compose-warp, scenefeed-live-d3d12-warp).
    {
        const float offsets[][2] = {{-0.25f, -0.25f}, {-0.05f, 0.25f}, {0.25f, -0.05f}, {0.25f, 0.25f}, {0.0f, 0.0f}};
        immediate->VSSetShader(sceneVs.Get(), nullptr, 0);
        for (const auto& offset : offsets)
        {
            std::printf("jitter: the scene over its whole target, moved by (%.2f, %.2f)\n", double(offset[0]), double(offset[1]));
            const bool jittered = offset[0] != 0.0f || offset[1] != 0.0f;
            live11::SetJitter(offset[0], offset[1]);
            beginFrame();
            immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            immediate->RSSetViewports(1, &sceneViewport);
            for (uint32_t draw = 0; draw < kSceneDraws; ++draw) immediate->DrawInstanced(3, 2, 0, 0);
            leaveScene();
            live11::Capture capture;
            present(capture);
            if (!captureIs(capture, jittered, offset[0], offset[1], false))
                return Fail("the capture does not name the offset the whole scene was drawn with");
            if (live_policy::OwnJitter(capture) != jittered) return Fail("a frame drawn with an offset of ours is not taken for one");
            const Span wanted{0, 0, int(kWidth) - (offset[0] < 0.0f ? 2 : 1), int(kHeight) - (offset[1] < 0.0f ? 2 : 1)};
            Span whole;
            if (!depthSpan(capture, whole) || !SpanIs("the whole scene's depth", whole, wanted))
                return Fail("a moved viewport leaves other lines undrawn than the last column (left) and row (up)");
        }
        rectPipeline();
    }

    // A full-screen pass with the scene's depth bound and an offset set goes through the game's own viewport, and the
    // scene's draws around it through the moved one: it would move the picture a second time.
    {
        std::printf("jitter: a full-screen-shaped draw with the scene's depth bound\n");
        live11::SetJitter(0.25f, -0.25f);
        beginFrame();
        immediate->OMSetRenderTargets(1, &plainTarget, sceneDsv.Get());
        immediate->RSSetViewports(1, &sceneViewport);
        immediate->ClearRenderTargetView(plainTarget, noColour);
        immediate->OMSetDepthStencilState(passState.Get(), 0);
        immediate->Draw(4, 0);
        immediate->OMSetDepthStencilState(depthState.Get(), 0);
        Span own, moved;
        if (!plainSpan(own) || !SpanIs("full-screen-shaped draw", own, kSpanOwn))
            return Fail("a full-screen-shaped draw was moved by the offset");
        if (!ownViewport()) return Fail("RSGetViewports after a full-screen-shaped draw");
        immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
        immediate->ClearRenderTargetView(plainTarget, noColour);
        immediate->DrawInstanced(4, 2, 0, 0);
        if (!plainSpan(moved) || !SpanIs("scene draw after it", moved, kSpanRightUp))
            return Fail("the scene's draw after a full-screen-shaped one was not moved again");
        // The camera's last pass into a texture of its own, shaped like a full-screen pass: that texture is where the
        // scene was finished (the scene event's LastColourTarget), though the draw is no part of the depth's draws.
        immediate->OMSetRenderTargets(1, &finishTarget, sceneDsv.Get());
        immediate->OMSetDepthStencilState(passState.Get(), 0);
        immediate->Draw(4, 0);
        immediate->OMSetDepthStencilState(depthState.Get(), 0);
        {
            live11::ColourTarget last;
            const bool found = live11::LastColourTarget(last);
            ComPtr<ID3D11Texture2D> lastTexture;
            lastTexture.Attach(last.texture);
            if (!found || lastTexture.Get() != finish.Get())
                return Fail("the target of a full-screen-shaped draw under an offset was not the last colour target");
        }
        leaveScene();
        live11::Capture capture;
        present(capture);
        if (capture.jitterMixed) return Fail("a full-screen-shaped draw counted as a draw through the game's own viewport");
    }

    // An object of the scene's made of one quad has the same shape and moves with the scene: solid, with the depth state
    // a context starts with, and see-through, also while it reads the scene's vectors. A pass that compares depth stays
    // where the game put it for the picture it reads: a lighting pass, and a copy that even writes depth.
    {
        struct QuadCase
        {
            const char* name;
            ID3D11DepthStencilState* state;
            ID3D11ShaderResourceView* read;
            float clear;               // the depth it is drawn over: the default state wants nearer to be less
            bool moved;
        };
        const QuadCase quads[] = {
            {"a solid quad of the scene's", depthState.Get(), nullptr, 0.0f, true},
            {"a solid quad with no depth-stencil state set", nullptr, nullptr, 1.0f, true},
            {"a solid quad that reads a small texture", depthState.Get(), tilesSrv.Get(), 0.0f, true},
            {"a see-through quad", glassState.Get(), nullptr, 0.0f, true},
            {"a see-through quad that reads the scene's vectors", glassState.Get(), velocitySrv.Get(), 0.0f, true},
            {"a lighting pass that reads a picture of the scene", glassState.Get(), pictureSrv.Get(), 0.0f, false},
            {"a copy of the picture that compares and writes depth", depthState.Get(), pictureSrv.Get(), 0.0f, false},
            {"a full-screen pass", passState.Get(), nullptr, 0.0f, false},
        };
        ID3D11ShaderResourceView* const noRead = nullptr;
        for (const QuadCase& quad : quads)
        {
            std::printf("jitter: %s\n", quad.name);
            live11::SetJitter(0.25f, -0.25f);
            beginFrame();
            immediate->OMSetRenderTargets(1, &plainTarget, sceneDsv.Get());
            immediate->RSSetViewports(1, &sceneViewport);
            immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, quad.clear, 0);
            immediate->ClearRenderTargetView(plainTarget, noColour);
            immediate->PSSetShaderResources(3, 1, &quad.read);
            immediate->OMSetDepthStencilState(quad.state, 0);
            immediate->Draw(4, 0);
            immediate->OMSetDepthStencilState(depthState.Get(), 0);
            immediate->PSSetShaderResources(3, 1, &noRead);
            Span span;
            if (!plainSpan(span) || !SpanIs(quad.name, span, quad.moved ? kSpanRightUp : kSpanOwn))
                return Fail(quad.moved ? "one of the scene's own quads was left where it was" : "a full-screen pass was moved by the offset");
            if (!ownViewport()) return Fail("RSGetViewports after a small draw");
            leaveScene();
            live11::Capture capture;
            present(capture);
            if (capture.jitterMixed) return Fail("a small draw left the frame drawn with two offsets");
        }
    }

    // The passes kept out of the depth's draws count for the pick all the same. Here the scene's target has fewer draws
    // of its own than a second one of its size, and more with its passes: with an offset set it stays the scene's.
    {
        std::printf("jitter: a second depth target of the scene's size, drawn into less\n");
        ComPtr<ID3D11Texture2D> other;
        ComPtr<ID3D11DepthStencilView> otherDsv;
        D3D11_TEXTURE2D_DESC otherDesc{};
        ComPtr<ID3D11Resource> sceneResource;
        ComPtr<ID3D11Texture2D> sceneTexture;
        D3D11_DEPTH_STENCIL_VIEW_DESC otherView{};
        sceneDsv->GetResource(&sceneResource);
        sceneDsv->GetDesc(&otherView);
        if (FAILED(sceneResource.As(&sceneTexture))) return Fail("the scene's depth texture");
        sceneTexture->GetDesc(&otherDesc);
        if (FAILED(device->CreateTexture2D(&otherDesc, nullptr, &other))
            || FAILED(device->CreateDepthStencilView(other.Get(), &otherView, &otherDsv))) return Fail("a second depth target");
        live11::SetJitter(0.25f, -0.25f);
        uint64_t sceneKey = 0;
        for (uint32_t frame = 0; frame < live_policy::kDepthSwitchFrames * 2 + 4; ++frame)
        {
            beginFrame();
            immediate->RSSetViewports(1, &sceneViewport);
            immediate->ClearDepthStencilView(otherDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            immediate->OMSetRenderTargets(1, &plainTarget, otherDsv.Get());
            drawRect(kSceneDraws + 4);
            immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            drawRect(kSceneDraws);
            immediate->OMSetDepthStencilState(passState.Get(), 0);
            for (uint32_t draw = 0; draw < 8; ++draw) immediate->Draw(4, 0);
            immediate->OMSetDepthStencilState(depthState.Get(), 0);
            leaveScene();
            live11::Capture capture;
            live11::CaptureFrame(capture);
            live11::EndFrame();
            if (!frame) sceneKey = capture.depthKey;
            if (!captureIs(capture, true, 0.25f, -0.25f, false) || capture.depthKey != sceneKey)
                return Fail("the scene's depth target lost its place to one with fewer draws while an offset was set");
        }
        live11::SetJitter(0.0f, 0.0f);
    }

    // The game's motion blur (SetGameEffects): its last pass reads this frame's picture, the vectors and a tile buffer
    // made from them, and writes the scene's picture. Left out, its target holds the picture it read, and the draw
    // that made the tile buffer (it reads the vectors alone) ran as the game drew it.
    {
        std::printf("game effects: the motion blur's last pass is left out\n");
        live11::SetJitter(0.0f, 0.0f);
        live11::SetGameEffects(true, false);
        beginFrame();
        const float pictureColour[4] = {0.25f, 0.5f, 0.75f, 1.0f}, blurColour[4] = {1.0f, 0.0f, 0.0f, 1.0f};
        immediate->RSSetViewports(1, &sceneViewport);
        immediate->OMSetRenderTargets(1, &pictureTarget, nullptr);
        immediate->ClearRenderTargetView(pictureTarget, pictureColour);
        immediate->DrawInstanced(4, 2, 0, 0);
        ID3D11ShaderResourceView* const fromVectors[1] = {idleInput};
        immediate->OMSetRenderTargets(1, &tilesTarget, nullptr);
        immediate->PSSetShaderResources(0, 1, fromVectors);
        immediate->Draw(4, 0);
        ID3D11ShaderResourceView* const blurReads[3] = {pictureSrv.Get(), idleInput, tilesSrv.Get()};
        immediate->OMSetRenderTargets(1, &blurredTarget, nullptr);
        immediate->ClearRenderTargetView(blurredTarget, blurColour);
        immediate->PSSetShaderResources(0, 3, blurReads);
        immediate->Draw(4, 0);
        ID3D11ShaderResourceView* const none[3] = {};
        immediate->PSSetShaderResources(0, 3, none);
        leaveScene();
        live11::Capture capture;
        present(capture);
        live11::SetGameEffects(false, false);
        char effects[320]{};
        live11::DescribeRedirect(effects, sizeof(effects));
        std::printf("game effects: %s\n", effects);
        std::vector<uint8_t> drawn, shown;
        if (!ReadBack(device.Get(), immediate.Get(), picture.Get(), 4, drawn) || !ReadBack(device.Get(), immediate.Get(), blurred.Get(), 4, shown))
            return Fail("game effects: readback");
        if (drawn.empty() || drawn != shown) return Fail("the game's motion blur was not left out: its target does not hold the picture it read");
        if (!std::strstr(effects, "game_blur=1/1 game_taa=0/0")) return Fail("DescribeRedirect: the left-out motion blur is not counted");
        // Kept: with SetGameEffects watching only, the same pass draws (into the red-cleared target, which then differs).
        live11::SetGameEffects(false, false);
        beginFrame();
        immediate->OMSetRenderTargets(1, &pictureTarget, nullptr);
        immediate->ClearRenderTargetView(pictureTarget, pictureColour);
        immediate->DrawInstanced(4, 2, 0, 0);
        immediate->OMSetRenderTargets(1, &tilesTarget, nullptr);
        immediate->PSSetShaderResources(0, 1, fromVectors);
        immediate->Draw(4, 0);
        immediate->OMSetRenderTargets(1, &blurredTarget, nullptr);
        immediate->ClearRenderTargetView(blurredTarget, blurColour);
        immediate->PSSetShaderResources(0, 3, blurReads);
        immediate->Draw(4, 0);
        immediate->PSSetShaderResources(0, 3, none);
        leaveScene();
        present(capture);
        live11::DescribeRedirect(effects, sizeof(effects));
        std::printf("game effects (kept): %s\n", effects);
        if (!std::strstr(effects, "game_blur=2/1 game_taa=0/0")) return Fail("DescribeRedirect: the kept motion blur is not counted as found");
        if (!ReadBack(device.Get(), immediate.Get(), blurred.Get(), 4, shown)) return Fail("game effects: readback (kept)");
        if (drawn == shown) return Fail("the game's motion blur was left out although it was to be kept");
    }

    // The game's temporal anti-aliasing (SetGameEffects): its pass reads the vectors, this frame's picture and last
    // frame's history, and writes the picture and the next history; its constants hold its camera offset (a Halton pair
    // repeating every 8 frames, in texture coordinates). It is kept until the offset is found in them (160 frames in a
    // row, read back two frames late), then left out, and the capture reports this frame's offset in pixels.
    const auto halton = [](uint32_t index, uint32_t base) {
        float result = 0.0f, fraction = 1.0f;
        while (index) {
            fraction /= float(base);
            result += fraction * float(index % base);
            index /= base;
        }
        return result;
    };
    {
        std::printf("game effects: temporal anti-aliasing kept until its camera offset is found, then left out\n");
        live11::SetGameEffects(true, true);
        const float pictureColour[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        uint32_t firstLeftOut = 0, leftOutFrames = 0;
        live11::Capture capture;
        for (uint32_t frame = 1; frame <= 220; ++frame)
        {
            const uint32_t sample = frame % 8;
            float taaValues[16]{};
            taaValues[0] = float(frame);
            taaValues[4] = (halton(sample + 1, 2) - 0.5f) * 0.75f / float(kWidth);
            taaValues[5] = (halton(sample + 1, 3) - 0.5f) * 0.75f / float(kHeight);
            immediate->UpdateSubresource(taaConstants.Get(), 0, nullptr, taaValues, 0, 0);
            // No beginFrame: it gives the rectangle a nearer depth every frame, and 120 of them would take it past
            // the far plane for the cases after this one. This pass draws no depth.
            immediate->RSSetViewports(1, &sceneViewport);
            immediate->OMSetRenderTargets(1, &pictureTarget, nullptr);
            immediate->ClearRenderTargetView(pictureTarget, pictureColour);
            immediate->DrawInstanced(4, 2, 0, 0);
            ID3D11RenderTargetView* const taaTargets[2] = {blurredTarget, historyRtvs[frame & 1].Get()};
            ID3D11ShaderResourceView* const taaReads[3] = {pictureSrv.Get(), idleInput, historySrvs[(frame + 1) & 1].Get()};
            ID3D11Buffer* const taaBuffer = taaConstants.Get();
            immediate->OMSetRenderTargets(2, taaTargets, nullptr);
            immediate->PSSetConstantBuffers(0, 1, &taaBuffer);
            immediate->PSSetShaderResources(0, 3, taaReads);
            immediate->Draw(4, 0);
            ID3D11ShaderResourceView* const none[3] = {};
            immediate->PSSetShaderResources(0, 3, none);
            ID3D11Buffer* const noBuffer = nullptr;
            immediate->PSSetConstantBuffers(0, 1, &noBuffer);
            leaveScene();
            present(capture);
            immediate->Flush();
            if (!capture.taaLeftOut) {
                if (leftOutFrames) return Fail("the temporal anti-aliasing was kept again after it was left out");
                continue;
            }
            if (!leftOutFrames) firstLeftOut = frame;
            ++leftOutFrames;
            const float wantX = taaValues[4] * float(kWidth), wantY = taaValues[5] * float(kHeight);
            if (std::fabs(capture.gameJitterX - wantX) > 1e-4f || std::fabs(capture.gameJitterY - wantY) > 1e-4f || capture.gameJitterPeriod != 8)
            {
                std::printf("frame %u: offset (%.5f, %.5f) period %u, the frame was drawn with (%.5f, %.5f)\n", frame,
                    double(capture.gameJitterX), double(capture.gameJitterY), capture.gameJitterPeriod, double(wantX), double(wantY));
                return Fail("the capture's camera offset is not the one the frame was drawn with");
            }
        }
        live11::SetGameEffects(false, false);
        char effects[320]{};
        live11::DescribeRedirect(effects, sizeof(effects));
        std::printf("game effects: %s; left out from frame %u, %u frames\n", effects, firstLeftOut, leftOutFrames);
        if (!leftOutFrames)
            return Fail("the temporal anti-aliasing was never left out: its camera offset was not found in its constants "
                "(were they copied and read back?)");
        if (firstLeftOut < 162) return Fail("the temporal anti-aliasing was left out before 160 frames of its constants were in");

        // One more full period using the Unreal pixel route (requireTrace
        // false). A declined event must run the original draw exactly once.
        ComPtr<ID3D11Texture2D> hdr, fp[2];
        ComPtr<ID3D11RenderTargetView> hdrTarget, fpTarget[2];
        ComPtr<ID3D11ShaderResourceView> hdrRead, fpRead[2];
        const UINT bind = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (!makeTexture(kWidth,kHeight,DXGI_FORMAT_R11G11B10_FLOAT,bind,hdr)
            || FAILED(device->CreateRenderTargetView(hdr.Get(),nullptr,&hdrTarget))
            || FAILED(device->CreateShaderResourceView(hdr.Get(),nullptr,&hdrRead))) return Fail("packed HDR scene");
        for (unsigned i = 0; i < 2; ++i)
            if (!makeTexture(kWidth,kHeight,DXGI_FORMAT_R16G16B16A16_FLOAT,bind,fp[i])
                || FAILED(device->CreateRenderTargetView(fp[i].Get(),nullptr,&fpTarget[i]))
                || FAILED(device->CreateShaderResourceView(fp[i].Get(),nullptr,&fpRead[i]))) return Fail("FP16 histories");
        receiver = {};
        receiver.context = immediate.Get();
        receiver.scene = hdr.Get();
        live11::SetTaaHandler(&ReceiveHdr);
        live11::SetGameEffects(false,true);
        for (unsigned frame = 221; frame <= 228; ++frame) {
            const unsigned slot = frame & 1;
            const bool enabled = frame != 222;
            live11::SetTaaEvent(true,false,enabled);
            // Force the same pointer with a fresh object lifetime, independent
            // of the WARP allocator and threading mode. It cannot be history.
            const bool recycled = frame == 224;
            if (recycled && !live11::testing::RecycleEffectIdentity(fp[1-slot].Get()))
                return Fail("retiring a temporal history identity");
            receiver.output = fp[slot].Get();
            receiver.scaled = fpTarget[slot].Get();
            receiver.accept = frame % 3 != 0;
            const unsigned beforeCalls = receiver.calls;
            float values[16]{};
            values[0] = float(frame);
            values[4] = (halton(frame % 8 + 1, 2) - 0.5f) * 0.75f / float(kWidth);
            values[5] = (halton(frame % 8 + 1, 3) - 0.5f) * 0.75f / float(kHeight);
            immediate->UpdateSubresource(taaConstants.Get(),0,nullptr,values,0,0);
            immediate->RSSetViewports(1,&sceneViewport);
            immediate->OMSetRenderTargets(1,hdrTarget.GetAddressOf(),nullptr);
            immediate->DrawInstanced(4,2,0,0);
            immediate->OMSetRenderTargets(1,fpTarget[slot].GetAddressOf(),nullptr);
            immediate->ClearRenderTargetView(fpTarget[slot].Get(),noColour);
            ID3D11ShaderResourceView* inputs[] = {hdrRead.Get(), idleInput,
                frame == 221 ? historySrvs[0].Get() : fpRead[1-slot].Get()};
            immediate->PSSetConstantBuffers(0,1,taaConstants.GetAddressOf());
            immediate->PSSetShaderResources(0,3,inputs);
            immediate->Draw(4,0);
            ID3D11ShaderResourceView* empty[3]{};
            immediate->PSSetShaderResources(0,3,empty);
            ID3D11Buffer* nullBuffer = nullptr;
            immediate->PSSetConstantBuffers(0,1,&nullBuffer);
            leaveScene();
            present(capture);
            immediate->Flush();
            const bool offered = enabled && !recycled;
            const bool expected = offered && receiver.accept;
            if (receiver.invalid || receiver.calls != beforeCalls + unsigned(offered) || capture.taaLeftOut != expected)
                return Fail("mixed-format pixel pass ownership");
            std::vector<uint8_t> pixels;
            if (!ReadBack(device.Get(),immediate.Get(),fp[slot].Get(),8,pixels)
                || (pixels[1] == 0x3c) != expected) return Fail("mixed-format pixel pass output");
        }
        live11::SetTaaHandler(nullptr);
        live11::SetTaaEvent(false);
        live11::SetGameEffects(false,false);
        receiver = {};
    }

    // The same pass in compute, as Unreal Engine 4 runs it (alpha.25): it reads the vectors, this frame's picture and
    // last frame's history through shader-resource views and writes its output and the next history through
    // unordered-access views, with the same camera offset in its compute-stage constants. Its frames carry on from
    // the case above, so the offset found there is foreseen from its first frame; a period on, only the compute pass's
    // own constants can foresee it. Its first frame has no history yet and is kept; every frame after it is left out,
    // and its output holds the picture it read. A second pass after it, with its inputs still bound as Unreal leaves
    // them, is no anti-aliasing pass: it runs as the game made it (alpha.26).
    {
        std::printf("game effects: temporal anti-aliasing in compute is left out\n");
        const auto taaCode = Compile(kTaaComputeShader, sizeof(kTaaComputeShader) - 1, "TaaCS", "cs_5_0");
        ComPtr<ID3D11ComputeShader> taaCs;
        if (!taaCode || FAILED(device->CreateComputeShader(taaCode->GetBufferPointer(), taaCode->GetBufferSize(), nullptr, &taaCs)))
            return Fail("the compute temporal anti-aliasing shader");
        ComPtr<ID3D11Texture2D> csOutput, csAfter, csAfterHistory, csHistories[2];
        ComPtr<ID3D11UnorderedAccessView> csOutputUav, csAfterUav, csAfterHistoryUav, csHistoryUavs[2];
        ComPtr<ID3D11ShaderResourceView> csHistorySrvs[2];
        if (!makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS, csOutput)
            || FAILED(device->CreateUnorderedAccessView(csOutput.Get(), nullptr, &csOutputUav))
            || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS, csAfter)
            || FAILED(device->CreateUnorderedAccessView(csAfter.Get(), nullptr, &csAfterUav))
            || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS, csAfterHistory)
            || FAILED(device->CreateUnorderedAccessView(csAfterHistory.Get(), nullptr, &csAfterHistoryUav)))
            return Fail("the compute temporal anti-aliasing output");
        for (uint32_t index = 0; index < 2; ++index)
            if (!makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                    csHistories[index])
                || FAILED(device->CreateUnorderedAccessView(csHistories[index].Get(), nullptr, &csHistoryUavs[index]))
                || FAILED(device->CreateShaderResourceView(csHistories[index].Get(), nullptr, &csHistorySrvs[index])))
                return Fail("the compute temporal anti-aliasing histories");
        ComPtr<ID3D11Buffer> csConstants;
        if (FAILED(device->CreateBuffer(&taaDesc, nullptr, &csConstants))) return Fail("the compute pass's constants");
        // What the compute stage has bound now goes back after the case.
        ComPtr<ID3D11ComputeShader> keptShader;
        immediate->CSGetShader(&keptShader, nullptr, nullptr);
        ID3D11ShaderResourceView* keptReads[3]{};
        ID3D11UnorderedAccessView* keptWrites[2]{};
        immediate->CSGetShaderResources(0, 3, keptReads);
        immediate->CSGetUnorderedAccessViews(0, 2, keptWrites);
        const auto restoreCompute = [&]() {
            immediate->CSSetShader(keptShader.Get(), nullptr, 0);
            immediate->CSSetShaderResources(0, 3, keptReads);
            immediate->CSSetUnorderedAccessViews(0, 2, keptWrites, nullptr);
            for (ID3D11ShaderResourceView*& view : keptReads)
                if (view) view->Release(), view = nullptr;
            for (ID3D11UnorderedAccessView*& view : keptWrites)
                if (view) view->Release(), view = nullptr;
        };

        char effects[320]{};
        live11::DescribeRedirect(effects, sizeof(effects));
        unsigned long long seenBefore = 0, leftBefore = 0;
        const char* const countsBefore = std::strstr(effects, "game_taa=");
        if (!countsBefore || std::sscanf(countsBefore, "game_taa=%llu/%llu", &seenBefore, &leftBefore) != 2) {
            restoreCompute();
            return Fail("DescribeRedirect: no game_taa field");
        }
        live11::SetGameEffects(true, true);
        const float pictureColour[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        constexpr uint32_t kFirst = 221, kLast = 300;
        uint32_t leftOutFrames = 0;
        const char* failed = nullptr;
        live11::Capture capture;
        for (uint32_t frame = kFirst; frame <= kLast && !failed; ++frame)
        {
            const uint32_t sample = frame % 8;
            float taaValues[16]{};
            taaValues[0] = float(frame);
            taaValues[4] = (halton(sample + 1, 2) - 0.5f) * 0.75f / float(kWidth);
            taaValues[5] = (halton(sample + 1, 3) - 0.5f) * 0.75f / float(kHeight);
            immediate->UpdateSubresource(csConstants.Get(), 0, nullptr, taaValues, 0, 0);
            immediate->RSSetViewports(1, &sceneViewport);
            immediate->OMSetRenderTargets(1, &pictureTarget, nullptr);
            immediate->ClearRenderTargetView(pictureTarget, pictureColour);
            immediate->DrawInstanced(4, 2, 0, 0);
            immediate->OMSetRenderTargets(0, nullptr, nullptr);
            ID3D11ShaderResourceView* const taaReads[3] = {pictureSrv.Get(), idleInput, csHistorySrvs[(frame + 1) & 1].Get()};
            ID3D11UnorderedAccessView* const taaWrites[2] = {csOutputUav.Get(), csHistoryUavs[frame & 1].Get()};
            ID3D11Buffer* const taaBuffer = csConstants.Get();
            immediate->CSSetShader(taaCs.Get(), nullptr, 0);
            immediate->CSSetConstantBuffers(0, 1, &taaBuffer);
            immediate->CSSetShaderResources(0, 3, taaReads);
            immediate->CSSetUnorderedAccessViews(0, 2, taaWrites, nullptr);
            immediate->Dispatch((kWidth + 7) / 8, (kHeight + 7) / 8, 1);
            // The pass after it: the same inputs still bound, its own outputs.
            ID3D11UnorderedAccessView* const afterWrites[2] = {csAfterUav.Get(), csAfterHistoryUav.Get()};
            immediate->CSSetUnorderedAccessViews(0, 2, afterWrites, nullptr);
            immediate->Dispatch((kWidth + 7) / 8, (kHeight + 7) / 8, 1);
            ID3D11ShaderResourceView* const noReads[3] = {};
            ID3D11UnorderedAccessView* const noWrites[2] = {};
            ID3D11Buffer* const noBuffer = nullptr;
            immediate->CSSetShaderResources(0, 3, noReads);
            immediate->CSSetUnorderedAccessViews(0, 2, noWrites, nullptr);
            immediate->CSSetConstantBuffers(0, 1, &noBuffer);
            leaveScene();
            present(capture);
            immediate->Flush();
            if (frame == kFirst) {
                if (capture.taaLeftOut) failed = "the compute temporal anti-aliasing was left out with no history to read";
                continue;
            }
            if (!capture.taaLeftOut) {
                std::printf("frame %u: the compute pass was kept\n", frame);
                failed = "the compute temporal anti-aliasing was kept on a frame after its first (were its compute-stage constants "
                    "copied and read back?)";
                continue;
            }
            ++leftOutFrames;
            const float wantX = taaValues[4] * float(kWidth), wantY = taaValues[5] * float(kHeight);
            if (std::fabs(capture.gameJitterX - wantX) > 1e-4f || std::fabs(capture.gameJitterY - wantY) > 1e-4f || capture.gameJitterPeriod != 8)
            {
                std::printf("frame %u: offset (%.5f, %.5f) period %u, the frame was drawn with (%.5f, %.5f)\n", frame,
                    double(capture.gameJitterX), double(capture.gameJitterY), capture.gameJitterPeriod, double(wantX), double(wantY));
                failed = "the compute pass's camera offset is not the one the frame was drawn with";
            }
        }
        live11::SetGameEffects(false, false);
        restoreCompute();
        if (failed) return Fail(failed);
        live11::DescribeRedirect(effects, sizeof(effects));
        std::printf("game effects (compute): %s; %u frames left out\n", effects, leftOutFrames);
        unsigned long long seen = 0, left = 0, computeJudged = 0;
        const char* const counts = std::strstr(effects, "game_taa=");
        const char* const judged = std::strstr(effects, "cs_judged=");
        if (!counts || std::sscanf(counts, "game_taa=%llu/%llu", &seen, &left) != 2 || !judged
            || std::sscanf(judged, "cs_judged=%llu", &computeJudged) != 1)
            return Fail("DescribeRedirect: no game_taa or cs_judged field");
        const unsigned long long judgedFrames = kLast - kFirst + 1, leftFrames = kLast - kFirst;
        if (seen - seenBefore != leftFrames || left - leftBefore != leftFrames)
            return Fail("DescribeRedirect: the compute pass is not counted as found and left out on every frame after its first");
        if (computeJudged < judgedFrames * 2) return Fail("DescribeRedirect: the compute passes are not counted as judged");
        std::vector<uint8_t> drawn, shown;
        if (!ReadBack(device.Get(), immediate.Get(), picture.Get(), 4, drawn)
            || !ReadBack(device.Get(), immediate.Get(), csOutput.Get(), 4, shown))
            return Fail("game effects (compute): readback");
        if (drawn.empty() || drawn != shown)
            return Fail("the compute temporal anti-aliasing was not left out: its output does not hold the picture it read");
        std::vector<uint8_t> after;
        if (!ReadBack(device.Get(), immediate.Get(), csAfter.Get(), 4, after)) return Fail("game effects (compute): readback (after)");
        if (after == drawn) return Fail("the compute pass after the anti-aliasing was taken for it: its output holds the picture");

        {
            const auto ps = Compile(kFeedbackShader, sizeof(kFeedbackShader)-1, "TemporalPS", "ps_5_0");
            const auto cs = Compile(kFeedbackShader, sizeof(kFeedbackShader)-1, "TemporalCS", "cs_5_0");
            ComPtr<ID3D11PixelShader> temporalPS;
            ComPtr<ID3D11ComputeShader> temporalCS;
            if (!ps || !cs || FAILED(device->CreatePixelShader(ps->GetBufferPointer(),ps->GetBufferSize(),nullptr,&temporalPS))
                || FAILED(device->CreateComputeShader(cs->GetBufferPointer(),cs->GetBufferSize(),nullptr,&temporalCS)))
                return Fail("generic feedback shaders");
            const auto wide = Compile(kFeedbackShader, sizeof(kFeedbackShader)-1, "WideCS", "cs_5_0");
            const auto narrow = Compile(kFeedbackShader, sizeof(kFeedbackShader)-1, "NarrowCS", "cs_5_0");
            ComPtr<ID3D11ComputeShader> wideCS, narrowCS;
            if (!wide || !narrow || FAILED(device->CreateComputeShader(wide->GetBufferPointer(),wide->GetBufferSize(),nullptr,&wideCS))
                || FAILED(device->CreateComputeShader(narrow->GetBufferPointer(),narrow->GetBufferSize(),nullptr,&narrowCS)))
                return Fail("generic tile sizes");
            live11::SetGameEffects(false,true);
            live11::SetTaaHandler(&ReceiveTemporal);
            live11::SetTaaEvent(true,true);
            ComPtr<ID3D11Texture2D> large[3], delivered;
            ComPtr<ID3D11RenderTargetView> largeRt[3];
            ComPtr<ID3D11ShaderResourceView> largeSrv[3];
            for (unsigned j = 0; j < 3; ++j)
                if (!makeTexture(2*kWidth,2*kHeight,DXGI_FORMAT_R8G8B8A8_UNORM,
                        D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,large[j])
                    || FAILED(device->CreateRenderTargetView(large[j].Get(),nullptr,&largeRt[j]))
                    || FAILED(device->CreateShaderResourceView(large[j].Get(),nullptr,&largeSrv[j])))
                    return Fail("generic pixel upscaler history");
            // unrealup.2: the game's interface over the finished picture, as small draws: one blends, one has a corner of
            // the target for its viewport. Neither replaces the picture, so the pass behind it is still found.
            ComPtr<ID3D11RenderTargetView> deliveredRt;
            ComPtr<ID3D11BlendState> blended;
            D3D11_BLEND_DESC blendDesc{};
            blendDesc.RenderTarget[0].BlendEnable = TRUE;
            blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
            blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
            blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
            blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            if (!makeTexture(2*kWidth,2*kHeight,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_BIND_RENDER_TARGET,delivered)
                || FAILED(device->CreateRenderTargetView(delivered.Get(),nullptr,&deliveredRt))
                || FAILED(device->CreateBlendState(&blendDesc,&blended)))
                return Fail("generic pixel upscaler delivery");
            const auto drawInterface = [&]() {
                const D3D11_VIEWPORT all = {0,0,2.0f*kWidth,2.0f*kHeight,0,1}, corner = {16,16,96,48,0,1};
                ID3D11ShaderResourceView* const nothing = nullptr;
                immediate->OMSetRenderTargets(1,deliveredRt.GetAddressOf(),nullptr);
                immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                immediate->VSSetShader(sceneVs.Get(),nullptr,0);
                immediate->PSSetShader(temporalPS.Get(),nullptr,0);
                immediate->PSSetShaderResources(0,1,historySrvs[0].GetAddressOf());   // the interface's own texture
                immediate->OMSetBlendState(blended.Get(),nullptr,~0u);
                immediate->RSSetViewports(1,&all);
                immediate->Draw(3,0);
                immediate->OMSetBlendState(nullptr,nullptr,~0u);
                immediate->RSSetViewports(1,&corner);
                immediate->Draw(3,0);
                immediate->PSSetShaderResources(0,1,&nothing);
                immediate->OMSetRenderTargets(0,nullptr,nullptr);
            };
            // taatone.1: the pass reads a finished 8-bit picture (typeless, as Prey's) and writes a float image. It stays
            // the game's until what it writes is known: the picture's values as stored (read through a plain view), or
            // out of sRGB (read through an sRGB view). Where it is neither, it stays for good.
            {
                const auto exposed = Compile(kFeedbackShader, sizeof(kFeedbackShader)-1, "ExposedPS", "ps_5_0");
                ComPtr<ID3D11PixelShader> exposedPS;
                ComPtr<ID3D11DeviceContext1> immediate1;
                ComPtr<ID3D11Texture2D> stored, floats[2], shownFloats;
                ComPtr<ID3D11RenderTargetView> storedRt, floatRt[2];
                ComPtr<ID3D11ShaderResourceView> storedPlain, storedSrgb, floatSrv[2];
                const UINT both = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                D3D11_RENDER_TARGET_VIEW_DESC targetView{};
                targetView.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                targetView.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                D3D11_SHADER_RESOURCE_VIEW_DESC readView{};
                readView.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                readView.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                readView.Texture2D.MipLevels = 1;
                D3D11_SHADER_RESOURCE_VIEW_DESC srgbView = readView;
                srgbView.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                if (!exposed || FAILED(immediate.As(&immediate1))
                    || FAILED(device->CreatePixelShader(exposed->GetBufferPointer(),exposed->GetBufferSize(),nullptr,&exposedPS))
                    || !makeTexture(kWidth,kHeight,DXGI_FORMAT_R8G8B8A8_TYPELESS,both,stored)
                    || FAILED(device->CreateRenderTargetView(stored.Get(),&targetView,&storedRt))
                    || FAILED(device->CreateShaderResourceView(stored.Get(),&readView,&storedPlain))
                    || FAILED(device->CreateShaderResourceView(stored.Get(),&srgbView,&storedSrgb))
                    || !makeTexture(kWidth,kHeight,DXGI_FORMAT_R16G16B16A16_FLOAT,D3D11_BIND_RENDER_TARGET,shownFloats))
                    return Fail("tone: the picture and what is shown");
                for (unsigned j = 0; j < 2; ++j)
                    if (!makeTexture(kWidth,kHeight,DXGI_FORMAT_R16G16B16A16_FLOAT,both,floats[j])
                        || FAILED(device->CreateRenderTargetView(floats[j].Get(),nullptr,&floatRt[j]))
                        || FAILED(device->CreateShaderResourceView(floats[j].Get(),nullptr,&floatSrv[j])))
                        return Fail("tone: the float histories");
                live11::SetTaaHandler(&ReceiveTone);
                // 40 frames each, five periods of the camera offset: the cases after this one carry on from the same sample.
                for (unsigned tone = 0; tone < 3; ++tone) {
                    const char* const label = tone == 0 ? "as stored" : tone == 1 ? "out of sRGB" : "exposed";
                    unsigned accepted = 0, refused = 0, firstCall = 0;
                    receiver = {immediate.Get(),stored.Get()};
                    receiver.decoded = tone == 1;
                    for (unsigned i = 0; i < 40; ++i) {
                        const unsigned sample = (kLast + 1 + i) % 8, current = i & 1, prior = 1-current;
                        const float geometry[4] = {0.625f,0.5f,-0.25f,0};
                        float clock[16]{};
                        clock[0] = float(kLast + 1 + tone * 40 + i);
                        clock[4] = (halton(sample + 1,2) - 0.5f) * 0.75f / float(kWidth);
                        clock[5] = (halton(sample + 1,3) - 0.5f) * 0.75f / float(kHeight);
                        immediate->UpdateSubresource(constants.Get(),0,nullptr,geometry,0,0);
                        immediate->UpdateSubresource(taaConstants.Get(),0,nullptr,clock,0,0);
                        rectPipeline();
                        immediate->RSSetViewports(1,&sceneViewport);
                        immediate->ClearDepthStencilView(sceneDsv.Get(),D3D11_CLEAR_DEPTH,0,0);
                        immediate->OMSetRenderTargets(1,&sceneTarget,sceneDsv.Get());
                        immediate->ClearRenderTargetView(sceneTarget,noColour);
                        drawRect(kSceneDraws);
                        immediate->OMSetRenderTargets(1,storedRt.GetAddressOf(),sceneDsv.Get());
                        drawRect(kSceneDraws);
                        immediate->OMSetRenderTargets(0,nullptr,nullptr);
                        // From dark to bright across the frame, so that the curve can be told.
                        for (unsigned band = 0; band < 8; ++band) {
                            const float grey = 0.15f + 0.1f * float(band), colour[4] = {grey,grey * 0.9f,grey * 0.8f,1};
                            const D3D11_RECT where = {LONG(band * kWidth / 8),0,LONG((band + 1) * kWidth / 8),LONG(kHeight)};
                            immediate1->ClearView(storedRt.Get(),colour,&where,1);
                        }
                        receiver.output = floats[current].Get();
                        receiver.scaled = floatRt[current].Get();
                        receiver.accept = i % 3 != 0;
                        const unsigned before = receiver.calls;
                        ID3D11ShaderResourceView* const inputs[] = {tone == 1 ? storedSrgb.Get() : storedPlain.Get(),idleInput,
                            floatSrv[prior].Get()};
                        ID3D11ShaderResourceView* const empty[3]{};
                        ID3D11Buffer* const none = nullptr;
                        immediate->ClearRenderTargetView(floatRt[current].Get(),noColour);
                        immediate->OMSetRenderTargets(1,floatRt[current].GetAddressOf(),nullptr);
                        immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        immediate->VSSetShader(sceneVs.Get(),nullptr,0);
                        immediate->PSSetShader(tone == 2 ? exposedPS.Get() : temporalPS.Get(),nullptr,0);
                        immediate->PSSetConstantBuffers(0,1,taaConstants.GetAddressOf());
                        immediate->PSSetShaderResources(0,3,inputs);
                        immediate->Draw(3,0);
                        immediate->PSSetShaderResources(0,3,empty);
                        immediate->PSSetConstantBuffers(0,1,&none);
                        immediate->OMSetRenderTargets(0,nullptr,nullptr);
                        immediate->CopyResource(shownFloats.Get(),floats[current].Get());
                        capture = {};
                        live11::CaptureFrame(capture);
                        live11::PresentedTexture(shownFloats.Get(),&capture);
                        live11::EndFrame();
                        immediate->Flush();
                        const bool called = before != receiver.calls, replaced = called && receiver.accept;
                        if (!ReadBack(device.Get(),immediate.Get(),floats[current].Get(),8,shown)) return Fail("tone: readback");
                        // Alpha: 0.25 from the game's pass, 1 from the handler.
                        uint16_t alpha = 0;
                        if (shown.size() >= 8) std::memcpy(&alpha,shown.data() + 6,sizeof(alpha));
                        if (receiver.invalid || receiver.calls > before + 1 || replaced != capture.taaLeftOut
                            || alpha != (replaced ? 0x3c00 : 0x3400) || (called && tone == 2)) {
                            std::printf("tone %s frame %u: calls %u->%u invalid %d applied %d alpha 0x%04x\n",label,i,before,
                                receiver.calls,int(receiver.invalid),int(capture.taaLeftOut),unsigned(alpha));
                            return Fail("the pass into a float image was not left to the game or replaced as measured");
                        }
                        if (called && !firstCall) firstCall = i;
                        if (called) replaced ? ++accepted : ++refused;
                    }
                    std::printf("tone %s: %u accepted, %u refused, first offered on frame %u\n",label,accepted,refused,firstCall);
                    if (tone < 2 && (accepted < 4 || refused < 2 || firstCall < live_policy::PassToneProof::kToneAgree))
                        return Fail("the pass into a float image was not offered, or before it was measured");
                    // The next case reads another way with the same formats: what was measured is forgotten.
                    live11::testing::ForgetTone();
                }
                live11::SetTaaHandler(&ReceiveTemporal);
                receiver = {};
            }
            for (unsigned mode = 0; mode < 5; ++mode) {
                // The view-buffer scenario below consumes csHistories[0] from
                // the immediately preceding frame. Finish on the compute path.
                const bool compute = mode >= 2;
                const UINT tile = mode == 2 ? 16 : mode == 3 ? 4 : 8;
                const bool scaled = mode == 1;
                const char* const label = scaled ? "PS 2x" : !compute ? "PS" :
                    mode == 2 ? "CS 16x8" : mode == 3 ? "CS 4x8" : "CS";
                unsigned accepted = 0, refused = 0;
                receiver = {immediate.Get(),picture.Get()};
                for (unsigned i = 0; i < 24; ++i) {
                    const unsigned sample = (kLast + 1 + mode * 24 + i) % 8;
                    const float geometry[4] = {0.625f,0.5f,-0.25f,0};
                    float clock[16]{};
                    clock[0] = float(kLast + 1 + mode * 24 + i);
                    clock[4] = (halton(sample + 1,2) - 0.5f) * 0.75f / float(kWidth);
                    clock[5] = (halton(sample + 1,3) - 0.5f) * 0.75f / float(kHeight);
                    immediate->UpdateSubresource(constants.Get(),0,nullptr,geometry,0,0);
                    immediate->UpdateSubresource(taaConstants.Get(),0,nullptr,clock,0,0);
                    rectPipeline();
                    immediate->RSSetViewports(1,&sceneViewport);
                    immediate->ClearDepthStencilView(sceneDsv.Get(),D3D11_CLEAR_DEPTH,0,0);
                    immediate->OMSetRenderTargets(1,&sceneTarget,sceneDsv.Get());
                    immediate->ClearRenderTargetView(sceneTarget,noColour);
                    drawRect(kSceneDraws);
                    immediate->OMSetRenderTargets(1,&pictureTarget,sceneDsv.Get());
                    immediate->ClearRenderTargetView(pictureTarget,pictureColour);
                    drawRect(kSceneDraws);
                    immediate->OMSetRenderTargets(0,nullptr,nullptr);
                    // Continue the game's previous 300 frames. The next view pass reads history zero.
                    const unsigned current = (kLast + 1 + i) & 1, prior = 1-current;
                    const bool foreign = i == 16;
                    const bool ownerBusy = i == 19;
                    const bool extraOutput = i == 21;
                    const bool partial = mode == 3 && i == 13;
                    live11::SetTaaEvent(!ownerBusy,true);
                    receiver.output = scaled ? large[current].Get() : compute ? csHistories[current].Get() : histories[current].Get();
                    receiver.scaled = scaled ? largeRt[current].Get() : nullptr;
                    receiver.accept = i % 3 != 0;
                    const unsigned before = receiver.calls;
                    ID3D11ShaderResourceView* const inputs[] = {pictureSrv.Get(),idleInput,
                        foreign ? (compute ? historySrvs[prior].Get() : csHistorySrvs[prior].Get())
                                : scaled ? largeSrv[prior].Get() : compute ? csHistorySrvs[prior].Get() : historySrvs[prior].Get()};
                    ID3D11Buffer* const clockBuffer = taaConstants.Get();
                    ID3D11Buffer* const none = nullptr;
                    ID3D11ShaderResourceView* const empty[3]{};
                    if (compute) {
                        ID3D11UnorderedAccessView* const views[] = {csHistoryUavs[current].Get(),extraOutput ? csOutputUav.Get() : nullptr};
                        ID3D11UnorderedAccessView* const clear[2]{};
                        immediate->CSSetShader(mode == 2 ? wideCS.Get() : mode == 3 ? narrowCS.Get() : temporalCS.Get(), nullptr, 0);
                        immediate->ClearUnorderedAccessViewFloat(views[0],noColour);
                        immediate->CSSetConstantBuffers(0,1,&clockBuffer);
                        immediate->CSSetUnorderedAccessViews(0,2,views,nullptr);
                        immediate->CSSetShaderResources(0,3,inputs);
                        immediate->Dispatch(kWidth/(partial ? 8 : tile),kHeight/8,1);
                        immediate->CSSetShaderResources(0,3,empty);
                        immediate->CSSetUnorderedAccessViews(0,2,clear,nullptr);
                        immediate->CSSetConstantBuffers(0,1,&none);
                    } else {
                        if (scaled) {
                            const D3D11_VIEWPORT whole = {0,0,2.0f*kWidth,2.0f*kHeight,0,1};
                            immediate->RSSetViewports(1,&whole);
                        }
                        ID3D11RenderTargetView* const views[] = {scaled ? largeRt[current].Get() : historyRtvs[current].Get(),
                            scaled ? largeRt[2].Get() : blurredTarget};
                        immediate->ClearRenderTargetView(views[0],noColour);
                        immediate->OMSetRenderTargets(extraOutput ? 2 : 1,views,nullptr);
                        immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        immediate->VSSetShader(sceneVs.Get(),nullptr,0);
                        immediate->PSSetShader(temporalPS.Get(),nullptr,0);
                        immediate->PSSetConstantBuffers(0,1,&clockBuffer);
                        immediate->PSSetShaderResources(0,3,inputs);
                        immediate->Draw(3,0);
                        immediate->PSSetShaderResources(0,3,empty);
                        immediate->PSSetConstantBuffers(0,1,&none);
                        immediate->OMSetRenderTargets(0,nullptr,nullptr);
                    }
                    // A temporal-looking pass on a secondary camera must not
                    // qualify. Then display the real pass via a whole copy.
                    auto* const presented = scaled ? delivered.Get() : csAfter.Get();
                    if (i >= 4) immediate->CopyResource(presented,receiver.output);
                    if (i >= 4 && scaled) drawInterface();
                    capture = {};
                    live11::CaptureFrame(capture);
                    live11::PresentedTexture(presented,&capture);
                    const auto layout = live11::PassLayout();
                    live11::EndFrame();
                    immediate->Flush();
                    const bool called = before != receiver.calls;
                    const bool replaced = called && receiver.accept;
                    if (!ReadBack(device.Get(),immediate.Get(),receiver.output,4,shown)) return Fail("generic temporal readback");
                    if (receiver.invalid || receiver.calls > before+1 || (called && (i < 6 || foreign || extraOutput || ownerBusy))
                        || (!called && i >= 8 && i < 16 && !partial) || replaced != capture.taaLeftOut
                        || shown.size() != kWidth*kHeight*4*(scaled ? 4 : 1)
                        || shown[3] != (replaced ? 255 : 64) || (scaled && !foreign && shown.back() != shown[3])
                        || (partial && (called || shown.back() != 0))) {
                        std::printf("generic DX11 %s frame %u calls %u->%u invalid %d applied %d alpha %u layout %llx depth %u motion %u\n",
                            label,i,before,receiver.calls,int(receiver.invalid),int(capture.taaLeftOut),
                            shown.empty() ? 0u : unsigned(shown[3]),static_cast<unsigned long long>(layout),
                            capture.depthDraws,capture.velocityDraws);
                        return Fail("generic temporal pass handoff or original shader preservation");
                    }
                    if (partial) std::printf("DX11 4x8 half image kept, first/last alpha %u/%u\n",
                        unsigned(shown[3]),unsigned(shown.back()));
                    if (called) replaced ? ++accepted : ++refused;
                }
                std::printf("generic DX11 %s: %u accepted, %u refused, unrelated view and side outputs kept\n",
                    label,accepted,refused);
                if (accepted < 4 || refused < 2) return Fail("generic temporal callbacks missing");
            }
            live11::SetTaaEvent(false);
            live11::SetTaaHandler(nullptr);
            live11::SetGameEffects(false,false);
            immediate->CSSetShader(keptShader.Get(),nullptr,0);
            rectPipeline();
            receiver = {};
        }

        // ---- Unreal Engine's view buffer (ue4view.1): the same pass with a 4 KB dynamic constant buffer at slot 1
        // that the game writes with Map(WRITE_DISCARD) every frame before the pass, laid out as Unreal 4.21's: its
        // projection with this frame's camera offset at rows 24-27, the same without it at 28-31, ClipToPrevClip at
        // 114-117 and TemporalAAJitter at 118. From the second frame on (the first only tells the observer which
        // sizes to watch), the pass is left out with the buffer's offset of this very frame, in pixels as stored, and
        // the capture carries the game's camera. Switched off, no camera; switched on again, the camera is back from
        // the second frame.
        std::printf("unreal view buffer: read at the compute anti-aliasing pass\n");
        D3D11_BUFFER_DESC viewDesc{};
        viewDesc.ByteWidth = 4096;
        viewDesc.Usage = D3D11_USAGE_DYNAMIC;
        viewDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        viewDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Buffer> viewBuffer;
        if (FAILED(device->CreateBuffer(&viewDesc, nullptr, &viewBuffer))) return Fail("the view buffer");
        ComPtr<ID3D11ComputeShader> keptViewShader;
        immediate->CSGetShader(&keptViewShader, nullptr, nullptr);
        ID3D11ShaderResourceView* keptViewReads[3]{};
        ID3D11UnorderedAccessView* keptViewWrites[2]{};
        ID3D11Buffer* keptViewBuffers[2]{};
        immediate->CSGetShaderResources(0, 3, keptViewReads);
        immediate->CSGetUnorderedAccessViews(0, 2, keptViewWrites);
        immediate->CSGetConstantBuffers(0, 2, keptViewBuffers);
        const auto restoreViewCompute = [&]() {
            immediate->CSSetShader(keptViewShader.Get(), nullptr, 0);
            immediate->CSSetShaderResources(0, 3, keptViewReads);
            immediate->CSSetUnorderedAccessViews(0, 2, keptViewWrites, nullptr);
            immediate->CSSetConstantBuffers(0, 2, keptViewBuffers);
            for (ID3D11ShaderResourceView*& view : keptViewReads)
                if (view) view->Release(), view = nullptr;
            for (ID3D11UnorderedAccessView*& view : keptViewWrites)
                if (view) view->Release(), view = nullptr;
            for (ID3D11Buffer*& buffer : keptViewBuffers)
                if (buffer) buffer->Release(), buffer = nullptr;
        };
        // The camera moved: x' = x + 0.01, y' = y - 0.02, w = 1 + 0.001 x + 0.0005 d (row-major, a row vector times it),
        // which live::FeedFrame::camera writes as below.
        const float clipToPrevClip[16] = {1.0f, 0.0f, 0.0f, 0.001f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0005f,
            0.01f, -0.02f, 0.0f, 1.0f};
        const float wantCamera[11] = {1.0f, 0.0f, 0.0f, 0.01f, 0.0f, 1.0f, 0.0f, -0.02f, 0.001f, 0.0f, 0.0005f};
        const float translatedWorldToClip[16] = {0.000194837f, 0.161737f, 0.0f, 0.997564f, 1.29986f, 0.0f, 0.0f, 0.0f,
            -1.36243e-05f, 2.3052f, 0.0f, -0.0697565f, 0.0f, 0.0f, 10.0f, 0.0f};
        float previousX = 0.0f, previousY = 0.0f;
        uint32_t viewFrame = 0;
        const char* viewFailed = nullptr;
        const auto viewPass = [&](bool wantCameraKnown, bool checkOffset) {
            const uint32_t sample = viewFrame++ % 8;
            const float pixelsX = halton(sample + 1, 2) - 0.5f, pixelsY = halton(sample + 1, 3) - 0.5f;
            const float clipX = pixelsX * 2.0f / float(kWidth), clipY = -pixelsY * 2.0f / float(kHeight);
            float view[1024]{};
            std::memcpy(view, translatedWorldToClip, sizeof(translatedWorldToClip));
            std::memcpy(view + 16, translatedWorldToClip, sizeof(translatedWorldToClip));
            for (const uint32_t row : {24u, 28u})
            {
                float* const projection = view + row * 4;
                projection[0] = 1.3f;
                projection[5] = 2.3111f;
                projection[11] = 1.0f;
                projection[14] = 10.0f;
                if (row == 24) {
                    projection[8] = clipX;
                    projection[9] = clipY;
                }
            }
            std::memcpy(view + 114 * 4, clipToPrevClip, sizeof(clipToPrevClip));
            view[118 * 4 + 0] = clipX;
            view[118 * 4 + 1] = clipY;
            view[118 * 4 + 2] = previousX;
            view[118 * 4 + 3] = previousY;
            view[122 * 4 + 0] = float(kWidth);
            view[122 * 4 + 1] = float(kHeight);
            view[122 * 4 + 2] = 1.0f / float(kWidth);
            view[122 * 4 + 3] = 1.0f / float(kHeight);
            previousX = clipX;
            previousY = clipY;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(immediate->Map(viewBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
                viewFailed = "the view buffer did not map";
                return;
            }
            std::memcpy(mapped.pData, view, sizeof(view));
            immediate->Unmap(viewBuffer.Get(), 0);
            float quiet[16]{};
            immediate->UpdateSubresource(csConstants.Get(), 0, nullptr, quiet, 0, 0);
            immediate->RSSetViewports(1, &sceneViewport);
            immediate->OMSetRenderTargets(1, &pictureTarget, nullptr);
            immediate->ClearRenderTargetView(pictureTarget, pictureColour);
            immediate->DrawInstanced(4, 2, 0, 0);
            immediate->OMSetRenderTargets(0, nullptr, nullptr);
            ID3D11ShaderResourceView* const passReads[3] = {pictureSrv.Get(), idleInput, csHistorySrvs[(viewFrame + 1) & 1].Get()};
            ID3D11UnorderedAccessView* const passWrites[2] = {csOutputUav.Get(), csHistoryUavs[viewFrame & 1].Get()};
            ID3D11Buffer* const passBuffers[2] = {csConstants.Get(), viewBuffer.Get()};
            immediate->CSSetShader(taaCs.Get(), nullptr, 0);
            immediate->CSSetConstantBuffers(0, 2, passBuffers);
            immediate->CSSetShaderResources(0, 3, passReads);
            immediate->CSSetUnorderedAccessViews(0, 2, passWrites, nullptr);
            immediate->Dispatch((kWidth + 7) / 8, (kHeight + 7) / 8, 1);
            ID3D11ShaderResourceView* const noViewReads[3] = {};
            ID3D11UnorderedAccessView* const noViewWrites[2] = {};
            ID3D11Buffer* const noViewBuffers[2] = {};
            immediate->CSSetShaderResources(0, 3, noViewReads);
            immediate->CSSetUnorderedAccessViews(0, 2, noViewWrites, nullptr);
            immediate->CSSetConstantBuffers(0, 2, noViewBuffers);
            leaveScene();
            present(capture);
            immediate->Flush();
            if (capture.cameraKnown != wantCameraKnown) {
                std::printf("view frame %u: camera known %d, wanted %d\n", viewFrame, capture.cameraKnown, wantCameraKnown);
                viewFailed = wantCameraKnown ? "the game's camera was not read from its view buffer"
                                             : "a camera was read from the view buffer when none was to be";
                return;
            }
            for (uint32_t k = 0; wantCameraKnown && k < 11; ++k)
                if (std::fabs(capture.camera[k] - wantCamera[k]) > 1e-6f) {
                    std::printf("view frame %u: camera coefficient %u is %.7f, wanted %.7f\n", viewFrame, k, double(capture.camera[k]),
                        double(wantCamera[k]));
                    viewFailed = "the game's camera read from its view buffer is not its ClipToPrevClip";
                    return;
                }
            if (!checkOffset) return;
            if (!capture.taaLeftOut || std::fabs(capture.gameJitterX - pixelsX) > 1e-4f || std::fabs(capture.gameJitterY - pixelsY) > 1e-4f)
            {
                std::printf("view frame %u: left out %d, offset (%.5f, %.5f), the frame was drawn with (%.5f, %.5f)\n", viewFrame,
                    capture.taaLeftOut, double(capture.gameJitterX), double(capture.gameJitterY), double(pixelsX), double(pixelsY));
                viewFailed = "the pass was not left out with this frame's own offset from the view buffer";
            }
        };
        live11::SetGameEffects(true, true);
        live11::SetViewRead(true);
        viewPass(false, false);   // the first: the sizes are watched from here on
        for (int index = 0; index < 12 && !viewFailed; ++index) viewPass(true, true);
        live11::SetViewRead(false);
        for (int index = 0; index < 3 && !viewFailed; ++index) viewPass(false, false);
        live11::SetViewRead(true);
        if (!viewFailed) viewPass(false, false);   // watched again from this pass on
        for (int index = 0; index < 3 && !viewFailed; ++index) viewPass(true, true);
        live11::SetGameEffects(false, false);
        restoreViewCompute();
        if (viewFailed) return Fail(viewFailed);
        char viewLine[256]{};
        live11::DescribeView(viewLine, sizeof(viewLine));
        std::printf("unreal view buffer: %s\n", viewLine);
        int viewSlot = -1, projectionRow = -1, jitterRow = -1, cameraRow = -1;
        unsigned long long viewReads = 0, viewCameras = 0;
        const char* const rowsAt = std::strstr(viewLine, "slot=");
        const char* const readsAt = std::strstr(viewLine, "reads=");
        if (!rowsAt || std::sscanf(rowsAt, "slot=%d rows=%d/%d/%d", &viewSlot, &projectionRow, &jitterRow, &cameraRow) != 4 || !readsAt
            || std::sscanf(readsAt, "reads=%llu cameras=%llu", &viewReads, &viewCameras) != 2)
            return Fail("DescribeView: no slot, rows or reads field");
        if (viewSlot != 1 || projectionRow != 24 || jitterRow != 118 || cameraRow != 114 || viewReads != 15 || viewCameras != 15)
            return Fail("DescribeView: the view buffer is not counted at slot 1, rows 24/118/114, on the 15 frames it was read");
    }

    // A camera that walks along x and turns about the vertical, with a Halton jitter: Direct3D 11's projection
    // into a render texture (reversed depth, rows turned over). `lens`: 1 / tan of half its vertical field of view.
    const auto unityFrame = [&](uint32_t index, float* values, double lens = 1.0) {
        const double yaw = 0.01 * double(index), aspect = double(kWidth) / double(kHeight);
        const double jitterX = double(halton(index % 8 + 1, 2) - 0.5f), jitterY = double(halton(index % 8 + 1, 3) - 0.5f);
        const double nearPlane = 0.03, farPlane = 1000.0;
        const double a = (nearPlane + farPlane) / (nearPlane - farPlane), b = 2.0 * nearPlane * farPlane / (nearPlane - farPlane);
        const double p[16] = {lens / aspect, 0.0, -2.0 * jitterX / double(kWidth), 0.0, 0.0, -lens, 2.0 * jitterY / double(kHeight),
            0.0, 0.0, 0.0, -0.5 - 0.5 * a, -0.5 * b, 0.0, 0.0, -1.0, 0.0};
        const double place[3] = {0.1 * double(index), 1.5, -10.0};
        const double right[3] = {std::cos(yaw), 0.0, -std::sin(yaw)}, up[3] = {0.0, 1.0, 0.0},
            back[3] = {-std::sin(yaw), 0.0, -std::cos(yaw)};
        const double* const axes[3] = {right, up, back};
        double v[16]{}, inverse[16]{}, vp[16]{};
        for (int row = 0; row < 3; ++row) {
            for (int k = 0; k < 3; ++k) v[row * 4 + k] = axes[row][k];
            v[row * 4 + 3] = -(axes[row][0] * place[0] + axes[row][1] * place[1] + axes[row][2] * place[2]);
        }
        v[15] = 1.0;
        live_policy::Invert4(v, inverse);
        live_policy::Multiply4(p, v, vp);
        for (uint32_t at = 0; at < 92; ++at) values[at] = 0.0f;
        for (uint32_t at = 0; at < 20; ++at) values[at] = 0.25f;
        const double* const matrices[4] = {p, v, inverse, vp};
        for (int which = 0; which < 4; ++which)
            for (int row = 0; row < 4; ++row)
                for (int column = 0; column < 4; ++column)
                    values[20 + which * 16 + column * 4 + row] = float(matrices[which][row * 4 + column]);
    };
    // unityview.1: Unity's camera at the scene's depth draws. Its UnityPerFrame (92 floats: five colours, the projection
    // with the camera's jitter in it, the view, its inverse and their product, each a column after a column) is written
    // with Map(WRITE_DISCARD) before each frame's scene and bound at the vertex shader's slot 2. The first frame only
    // tells the observer which sizes to watch, the second finds the camera, and from the third on the capture carries
    // ClipToPrevClip from the frame before's camera to this one's, in the depth's own rows (cameraStored), the jitter
    // taken out. Switched off, no camera.
    {
        std::printf("unity camera: read at the scene's depth draws\n");
        live11::SetJitter(0.0f, 0.0f);
        D3D11_BUFFER_DESC unityDesc{};
        unityDesc.ByteWidth = 92 * sizeof(float);
        unityDesc.Usage = D3D11_USAGE_DYNAMIC;
        unityDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        unityDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Buffer> unityBuffer;
        if (FAILED(device->CreateBuffer(&unityDesc, nullptr, &unityBuffer))) return Fail("Unity's UnityPerFrame buffer");
        const char* unityFailed = nullptr;
        live_policy::SceneCamera previousCamera;
        const auto unityPass = [&](uint32_t index, bool wantCameraKnown) {
            float values[92]{};
            unityFrame(index, values);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(immediate->Map(unityBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
                unityFailed = "Map of Unity's UnityPerFrame buffer";
                return;
            }
            std::memcpy(mapped.pData, values, sizeof(values));
            immediate->Unmap(unityBuffer.Get(), 0);
            // Not beginFrame: it gives the rectangle a nearer depth every frame, and the cases after these would find it
            // past the near plane. The scene's depth cleared to far is all a frame needs here.
            immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            rectPipeline();
            ID3D11Buffer* const unityBound = unityBuffer.Get();
            immediate->VSSetConstantBuffers(2, 1, &unityBound);
            immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            immediate->RSSetViewports(1, &sceneViewport);
            drawRect(kSceneDraws);
            leaveScene();
            ID3D11Buffer* const noBuffer = nullptr;
            immediate->VSSetConstantBuffers(2, 1, &noBuffer);
            live11::Capture capture;
            present(capture);
            const live_policy::SceneCamera reading = live_policy::FindSceneCamera(values, 92, kWidth, kHeight);
            if (!reading.found || reading.offset != 68) {
                unityFailed = "the test's own unity_MatrixVP is not found where UnityPerFrame keeps it (float 68)";
                return;
            }
            if (capture.cameraKnown != wantCameraKnown || (wantCameraKnown && !capture.cameraStored)) {
                std::printf("unity frame %u: camera known %d stored %d, wanted %d\n", index, capture.cameraKnown, capture.cameraStored,
                    wantCameraKnown);
                unityFailed = wantCameraKnown ? "Unity's camera was not read at the scene's depth draws"
                                              : "a camera was read when none was to be";
                return;
            }
            float want[11]{};
            if (wantCameraKnown && !live_policy::CameraClipToPrevClip(previousCamera, reading, want)) {
                unityFailed = "the test's two cameras give no ClipToPrevClip";
                return;
            }
            for (uint32_t k = 0; wantCameraKnown && k < 11; ++k)
                if (std::fabs(capture.camera[k] - want[k]) > 1e-6f) {
                    std::printf("unity frame %u: camera coefficient %u is %.7f, wanted %.7f\n", index, k, double(capture.camera[k]),
                        double(want[k]));
                    unityFailed = "the capture's camera is not ClipToPrevClip of the frame before's camera and this one's";
                    return;
                }
            // camerasolve.1: with it the camera's lens, and how it turned since the frame before.
            float turn[3]{};
            if (wantCameraKnown && (!capture.lensKnown || !capture.turnKnown || !live_policy::CameraTurn(previousCamera, reading, turn)
                    || std::fabs(capture.lens[0] - float(reading.focalX)) > 1e-6f || std::fabs(capture.lens[1] - float(reading.focalY)) > 1e-6f
                    || std::fabs(capture.turn[0] - turn[0]) > 1e-6f || std::fabs(capture.turn[1] - turn[1]) > 1e-6f
                    || std::fabs(capture.turn[2] - turn[2]) > 1e-6f || !(std::fabs(turn[1]) > 0.005f))) {
                std::printf("unity frame %u: lens known %d (%.5f %.5f), turn known %d (%.6f %.6f %.6f), wanted (%.6f %.6f %.6f)\n", index,
                    capture.lensKnown, double(capture.lens[0]), double(capture.lens[1]), capture.turnKnown, double(capture.turn[0]),
                    double(capture.turn[1]), double(capture.turn[2]), double(turn[0]), double(turn[1]), double(turn[2]));
                unityFailed = "the capture's lens and turn are not the camera's";
                return;
            }
            previousCamera = reading;
        };
        live11::SetCameraRead(true);
        unityPass(0, false);   // the sizes are watched from here on
        unityPass(1, false);   // found: no frame before yet
        for (uint32_t index = 2; index < 6 && !unityFailed; ++index) unityPass(index, true);
        live11::SetCameraRead(false);
        if (!unityFailed) unityPass(6, false);
        if (unityFailed) return Fail(unityFailed);
        // Switched off, the counts stay until the read is switched on again.
        char unityLine[448]{};
        live11::DescribeCamera(unityLine, sizeof(unityLine));
        std::printf("unity camera: %s\n", unityLine);
        unsigned bytes = 0, offset = 0;
        unsigned long long cameras = 0;
        const char* const bytesAt = std::strstr(unityLine, "bytes=");
        const char* const camerasAt = std::strstr(unityLine, "cameras=");
        if (!bytesAt || std::sscanf(bytesAt, "bytes=%u offset=%u", &bytes, &offset) != 2 || !camerasAt
            || std::sscanf(camerasAt, "cameras=%llu", &cameras) != 1)
            return Fail("DescribeCamera: no bytes, offset or cameras field");
        if (bytes != 368 || offset != 68 || cameras != 4 || !std::strstr(unityLine, "packing=columns"))
            return Fail("DescribeCamera: unity_MatrixVP is not counted in the 368-byte buffer at float 68, by columns, on 4 frames");

        // slowspells.1: a game that writes every object's constants into buffers of the camera's size (Prey). They are all
        // copied until the camera's own is known, then that one alone; and all of them again once the camera has moved.
        constexpr uint32_t kObjects = 40;
        ComPtr<ID3D11Buffer> objects[kObjects], movedBuffer;
        for (auto& object : objects)
            if (FAILED(device->CreateBuffer(&unityDesc, nullptr, &object))) return Fail("the objects' constant buffers");
        if (FAILED(device->CreateBuffer(&unityDesc, nullptr, &movedBuffer))) return Fail("the camera's second constant buffer");
        const auto copiesMade = [&]() {
            char line[512]{};
            unsigned long long copies = 0;
            live11::DescribeView(line, sizeof(line));
            const char* const at = std::strstr(line, "copies=");
            return at && std::sscanf(at, "copies=%llu", &copies) == 1 ? copies : ~0ull;
        };
        const auto cameraAlone = [&]() {
            live11::DescribeCamera(unityLine, sizeof(unityLine));
            return std::strstr(unityLine, "alone=1") != nullptr;
        };
        uint32_t at = 7;
        // A frame with the objects written before its scene, as the game does. How many copies it made.
        const auto objectsFrame = [&](bool wantCameraKnown) {
            const unsigned long long before = copiesMade();
            for (uint32_t index = 0; index < kObjects && !unityFailed; ++index) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (FAILED(immediate->Map(objects[index].Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
                    unityFailed = "Map of an object's constant buffer";
                    break;
                }
                float* const values = static_cast<float*>(mapped.pData);
                for (uint32_t k = 0; k < 92; ++k) values[k] = float(index + k);
                immediate->Unmap(objects[index].Get(), 0);
            }
            if (!unityFailed) unityPass(at++, wantCameraKnown);
            return copiesMade() - before;
        };
        live11::SetCameraRead(true);
        objectsFrame(false);                              // the sizes are watched from here on
        if (!unityFailed) objectsFrame(false);            // found: no frame before yet
        uint32_t learning = 0;
        unsigned long long every = 0;
        while (!unityFailed && !cameraAlone() && learning < 200) {
            every = objectsFrame(true);
            ++learning;
        }
        const unsigned long long alone = unityFailed ? 0 : objectsFrame(true);
        std::printf("camera's buffer: %llu copies a frame, %llu once it is known, after %u frames\n", every, alone, learning + 2);
        if (unityFailed) return Fail(unityFailed);
        if (every != kObjects + 1) return Fail("the buffers of the camera's size are not all copied while its own is looked for");
        if (alone != 1 || !cameraAlone()) return Fail("the camera's buffer is not copied alone once it is known");
        // The camera in another buffer: a frame without it, one that finds it, and it is known again from the third on.
        unityBuffer.Swap(movedBuffer);
        objectsFrame(false);
        const unsigned long long again = unityFailed ? 0 : objectsFrame(false);
        if (!unityFailed) objectsFrame(true);
        std::printf("camera's buffer changed: %llu copies a frame\n", again);
        if (unityFailed) return Fail(unityFailed);
        if (again != kObjects + 1 || cameraAlone()) return Fail("every buffer is not copied again after the camera has moved");
        live11::SetCameraRead(false);
        if (objectsFrame(false) != 0 || unityFailed) return Fail(unityFailed ? unityFailed : "a buffer is copied with the read switched off");

        // Two cameras in one pass (passcamera.1): the world's draws, then the hands' with a longer lens of their own, the
        // same buffer written again between them and no target bound anew. The camera is the world's, which drew more. The
        // first frames find the place, with the last camera written; from the fourth on both cameras are told apart.
        std::printf("unity camera: the hands drawn with a lens of their own in the world's pass\n");
        const auto writeCamera = [&](const float (&values)[92]) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(immediate->Map(unityBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) return false;
            std::memcpy(mapped.pData, values, sizeof(values));
            immediate->Unmap(unityBuffer.Get(), 0);
            return true;
        };
        live11::SetCameraRead(true);
        live_policy::SceneCamera worldBefore;
        for (uint32_t index = 0; index < 8; ++index) {
            float world[92]{}, hands[92]{};
            unityFrame(index, world);
            unityFrame(index, hands, 1.7);
            if (!writeCamera(world)) return Fail("Map of Unity's buffer for the world");
            immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            rectPipeline();
            ID3D11Buffer* const unityBound = unityBuffer.Get();
            immediate->VSSetConstantBuffers(2, 1, &unityBound);
            immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            immediate->RSSetViewports(1, &sceneViewport);
            drawRect(kSceneDraws);
            if (!writeCamera(hands)) return Fail("Map of Unity's buffer for the hands");
            drawRect(2);
            leaveScene();
            ID3D11Buffer* const noBuffer = nullptr;
            immediate->VSSetConstantBuffers(2, 1, &noBuffer);
            live11::Capture capture;
            present(capture);
            const live_policy::SceneCamera reading = live_policy::FindSceneCamera(world, 92, kWidth, kHeight);
            float want[11]{};
            if (index >= 3) {
                if (!capture.depthFresh || capture.depthDraws != kSceneDraws + 2)
                    return Fail("two cameras in a pass: the draws were not all counted once");
                if (!capture.cameraKnown || !live_policy::CameraClipToPrevClip(worldBefore, reading, want))
                    return Fail("two cameras in a pass: no camera");
                for (uint32_t k = 0; k < 11; ++k)
                    if (std::fabs(capture.camera[k] - want[k]) > 1e-6f) {
                        std::printf("two cameras, frame %u: coefficient %u is %.7f, the world's %.7f\n", index, k,
                            double(capture.camera[k]), double(want[k]));
                        return Fail("two cameras in a pass: the camera is not the world's, which drew the most");
                    }
            }
            worldBefore = reading;
        }
        live11::SetCameraRead(false);
        live11::DescribeCamera(unityLine, sizeof(unityLine));
        std::printf("two cameras in a pass: %s\n", unityLine);
        unsigned long long several = 0;
        const char* const severalAt = std::strstr(unityLine, "several=");
        if (!severalAt || std::sscanf(severalAt, "several=%llu", &several) != 1 || several < 5)
            return Fail("two cameras in a pass: not told apart on every frame after the place was known");

        // camerawrites.1: a game like God of War, which maps no constant buffer. Every view and every object takes a buffer of
        // its own from a pool and writes it with UpdateSubresource (every other frame UpdateSubresource1) right before the
        // draw that needs it: the view's first, then one for each object of the pass, half of them as large as the view's.
        // The view holds the frame's product a row after a row at float 64 and the frame before's at float 96. It is in
        // another of six buffers every frame, and from the third frame on no frame is without its camera.
        std::printf("default buffers: a game that writes its constants with UpdateSubresource\n");
        constexpr uint32_t kViewValues = 156, kViewPool = 6, kPoolObjects = 60;
        ComPtr<ID3D11DeviceContext1> updating;
        immediate.As(&updating);
        ComPtr<ID3D11Buffer> views[kViewPool], pooled[kPoolObjects];
        const auto defaultBuffer = [&](uint32_t floats, ComPtr<ID3D11Buffer>& made) {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = floats * sizeof(float);
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            return SUCCEEDED(device->CreateBuffer(&desc, nullptr, &made));
        };
        const auto objectFloats = [](uint32_t index) { return index % 2 ? kViewValues : 16 + index % 8 * 8; };
        for (auto& view : views)
            if (!defaultBuffer(kViewValues, view)) return Fail("a view's default constant buffer");
        for (uint32_t index = 0; index < kPoolObjects; ++index)
            if (!defaultBuffer(objectFloats(index), pooled[index])) return Fail("an object's default constant buffer");
        const auto defaultPass = [&](ID3D11Buffer* view, const float* values, bool later, live11::Capture& capture) {
            if (view && later && updating) updating->UpdateSubresource1(view, 0, nullptr, values, 0, 0, 0);
            else if (view) immediate->UpdateSubresource(view, 0, nullptr, values, 0, 0);
            immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            rectPipeline();
            immediate->VSSetConstantBuffers(3, 1, &view);
            immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            immediate->RSSetViewports(1, &sceneViewport);
            float object[kViewValues]{};
            for (uint32_t index = 0; index < kPoolObjects; ++index) {
                for (uint32_t k = 0; k < kViewValues; ++k) object[k] = float(index + k);
                ID3D11Buffer* const bound = pooled[index].Get();
                immediate->UpdateSubresource(bound, 0, nullptr, object, 0, 0);
                immediate->VSSetConstantBuffers(2, 1, &bound);
                drawRect(1);
            }
            leaveScene();
            ID3D11Buffer* const none[2]{};
            immediate->VSSetConstantBuffers(2, 2, none);
            capture = live11::Capture{};
            live11::CaptureFrame(capture);
            live11::EndFrame();
        };
        float viewValues[kViewValues]{};
        live_policy::SceneCamera viewBefore;
        uint32_t viewFrame = 0;
        const char* viewMissed = nullptr;
        const auto viewPass = [&](uint32_t which) {
            float unity[92]{};
            unityFrame(viewFrame, unity);
            std::memcpy(viewValues + 96, viewValues + 64, 16 * sizeof(float));
            for (int row = 0; row < 4; ++row)
                for (int column = 0; column < 4; ++column) viewValues[64 + row * 4 + column] = unity[68 + column * 4 + row];
            viewValues[128] = float(kWidth);
            viewValues[129] = float(kHeight);
            live11::Capture capture;
            defaultPass(views[which].Get(), viewValues, viewFrame % 2 != 0, capture);
            const live_policy::SceneCamera reading = live_policy::FindSceneCamera(viewValues, kViewValues, kWidth, kHeight);
            float want[11]{};
            if (!reading.found || reading.offset != 64 || reading.columns) viewMissed = "the test's own view is not found at float 64, by rows";
            else if (viewFrame >= 2 && (!capture.cameraKnown || !capture.cameraStored)) viewMissed = "a frame without the camera";
            else if (viewFrame >= 2 && !live_policy::CameraClipToPrevClip(viewBefore, reading, want)) viewMissed = "no ClipToPrevClip";
            for (uint32_t k = 0; !viewMissed && viewFrame >= 2 && k < 11; ++k)
                if (std::fabs(capture.camera[k] - want[k]) > 1e-6f) viewMissed = "the camera is not this frame's and the one's before";
            if (viewMissed) std::printf("default buffers: frame %u, view in buffer %u: %s\n", viewFrame, which, viewMissed);
            viewBefore = reading;
            ++viewFrame;
        };
        const auto viewField = [](const char* name) {
            char line[1024]{};
            unsigned long long value = ~0ull;
            live11::DescribeCamera(line, sizeof(line));
            const char* const at = std::strstr(line, name);
            return at && std::sscanf(at + std::strlen(name), "%llu", &value) == 1 ? value : ~0ull;
        };
        const unsigned long long updatedBefore = viewField(" updated=");
        live11::SetCameraRead(true);
        for (uint32_t index = 0; index < 13 && !viewMissed; ++index) viewPass((index * 5 + index / 3) % kViewPool);
        if (viewMissed) return Fail("default buffers: the camera of a pool's view buffer was missed");
        if (viewField(" bytes=") != kViewValues * sizeof(float) || viewField(" offset=") != 64 || viewField(" updated=") == updatedBefore
            || viewField(" made_way=") != 0)
            return Fail("DescribeCamera: the view's buffer, its place or the copies are not said");
        // Once a few buffers are known to be the camera's, another one still counts: it costs next to nothing to copy.
        for (uint32_t index = 0; index < 60 && !viewMissed && !cameraAlone(); ++index) viewPass(0);
        const bool viewAlone = cameraAlone();
        for (uint32_t index = 1; index < kViewPool && !viewMissed; ++index) viewPass(index);
        if (viewMissed || !viewAlone) return Fail("default buffers: the camera was lost when it moved to another buffer");
        // No camera for long: the log says what was bound and how it was written.
        gBoundLines = 0;
        live11::SetCameraRead(false);
        live11::SetCameraRead(true);
        for (uint32_t index = 0; index < 602; ++index) {
            live11::Capture capture;
            immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            rectPipeline();
            ID3D11Buffer* const bound = pooled[1].Get();
            const float nothing[kViewValues]{};
            immediate->UpdateSubresource(bound, 0, nullptr, nothing, 0, 0);
            immediate->VSSetConstantBuffers(2, 1, &bound);
            immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            immediate->RSSetViewports(1, &sceneViewport);
            drawRect(kSceneDraws);
            leaveScene();
            live11::CaptureFrame(capture);
            live11::EndFrame();
            if (capture.cameraKnown) return Fail("default buffers: a camera in constants that hold none");
        }
        ID3D11Buffer* const unbound = nullptr;
        immediate->VSSetConstantBuffers(2, 1, &unbound);
        live11::SetCameraRead(false);
        if (gBoundLines != 1) return Fail("default buffers: the log does not say once what the vertex shader had bound");

        // creationplace.1: Skyrim's constants of a frame. The product at float 32 turns and does not move, the eye's place is at
        // float 160 and the one of the frame before at 164. The capture has the motion of both. In the eighth frame the place
        // before is not the one that was: that frame has no camera, the next starts anew, and it goes on from there.
        std::printf("creation place: a camera at the origin with its place beside it\n");
        ComPtr<ID3D11Buffer> frameBuffer;
        if (!defaultBuffer(180, frameBuffer)) return Fail("creation place: the constant buffer");
        float block[180]{};
        live_policy::SceneCamera placedBefore;
        live11::SetCameraRead(true);
        for (uint32_t index = 0; index < 12; ++index) {
            const double yaw = 0.3 + 0.01 * double(index), focal = 1.8, nearPlane = 15.0, farPlane = 353840.0;
            const double turned[16] = {std::cos(yaw), -std::sin(yaw), 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, std::sin(yaw), std::cos(yaw), 0.0, 0.0,
                0.0, 0.0, 0.0, 1.0};
            const double lens[16] = {focal * double(kHeight) / double(kWidth), 0.0, 0.0, 0.0, 0.0, focal, 0.0, 0.0, 0.0, 0.0,
                farPlane / (farPlane - nearPlane), -nearPlane * farPlane / (farPlane - nearPlane), 0.0, 0.0, 1.0, 0.0};
            double product[16];
            live_policy::Multiply4(lens, turned, product);
            std::memcpy(block + 64, block + 48, 16 * sizeof(float));
            std::memcpy(block + 164, block + 160, 3 * sizeof(float));
            for (int k = 0; k < 16; ++k) {
                block[k] = float(turned[k]);
                block[16 + k] = float(lens[k]);
                block[32 + k] = block[48 + k] = float(product[k]);
            }
            block[160] = float(1000.0 + 40.0 * double(index));
            block[161] = -2000.5f;
            block[162] = float(300.0 + 5.0 * double(index));
            if (index == 7) block[164] += 1.0f;
            live11::Capture capture;
            defaultPass(frameBuffer.Get(), block, false, capture);
            live_policy::SceneCamera whole = live_policy::FindSceneCamera(block, 180, kWidth, kHeight);
            scene_feed::creation_policy::Eye eye;
            if (!whole.found || whole.offset != 32 || !scene_feed::creation_policy::PlaceCamera(block, 180, kWidth, kHeight, whole, eye))
                return Fail("creation place: the test's own block has no camera with a place");
            const bool wanted = index >= 2 && index != 7 && index != 8;
            float want[11]{};
            if (capture.cameraKnown != wanted || (wanted && !live_policy::CameraClipToPrevClip(placedBefore, whole, want))) {
                std::printf("creation place, frame %u: camera known %d, wanted %d\n", index, int(capture.cameraKnown), int(wanted));
                return Fail("creation place: a frame has no camera, or one it should not have");
            }
            for (uint32_t k = 0; wanted && k < 11; ++k)
                if (std::fabs(capture.camera[k] - want[k]) > 1e-6f) return Fail("creation place: the camera is not the one with its place");
            placedBefore = whole;
        }
        if (viewField(" placed=") != 10) return Fail("DescribeCamera: the frames with a place are not ten");
        live11::SetCameraRead(false);
    }

    // The game's own screen texture while DLSS upscales at the scene event (OpenRedirect, screenrole.1), in a frame like
    // Jalopy's (22 Dec): an image effect draws into a scratch texture of the camera's size first, that goes onto the
    // camera's image, the scratch texture is bound again, then the camera's image is copied to the screen texture and
    // that is stretched over the back buffer, where the game draws a mark of its own at the end. The scratch texture was
    // taken for the screen before, and covered the back buffer. Now the first two windows show DLSS's image through the
    // game's own smaller screen, and from the third on it is on the back buffer texel for texel. A game that takes two
    // screen textures in turns is followed too.
    {
        std::printf("scene window: the screen texture among an image effect's\n");
        live11::SetJitter(0.0f, 0.0f);
        live11::SetGameEffects(false, false);
        constexpr UINT kSmallWidth = kWidth / 2, kSmallHeight = kHeight / 2;
        static_assert(kSmallWidth * 2 == kWidth && kSmallHeight * 2 == kHeight && kSmallWidth % 2 == 0 && kSmallHeight % 2 == 0);
        struct Surface
        {
            ComPtr<ID3D11Texture2D> texture;
            ComPtr<ID3D11RenderTargetView> target;
            ComPtr<ID3D11ShaderResourceView> read;
        };
        const auto surface = [&](UINT width, UINT height, Surface& made) {
            return makeTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, made.texture)
                && SUCCEEDED(device->CreateRenderTargetView(made.texture.Get(), nullptr, &made.target))
                && SUCCEEDED(device->CreateShaderResourceView(made.texture.Get(), nullptr, &made.read));
        };
        Surface cameraImage, scratch, screens[2], upscaled, backBuffer;
        if (!surface(kSmallWidth, kSmallHeight, cameraImage) || !surface(kSmallWidth, kSmallHeight, scratch)
            || !surface(kSmallWidth, kSmallHeight, screens[0]) || !surface(kSmallWidth, kSmallHeight, screens[1])
            || !surface(kWidth, kHeight, upscaled) || !surface(kWidth, kHeight, backBuffer))
            return Fail("scene window: textures");
        const auto stretchVsCode = Compile(kSceneShaders, sizeof(kSceneShaders) - 1, "StretchVS", "vs_5_0");
        const auto stretchPsCode = Compile(kSceneShaders, sizeof(kSceneShaders) - 1, "StretchPS", "ps_5_0");
        ComPtr<ID3D11VertexShader> stretchVs;
        ComPtr<ID3D11PixelShader> stretchPs;
        if (!stretchVsCode || !stretchPsCode
            || FAILED(device->CreateVertexShader(stretchVsCode->GetBufferPointer(), stretchVsCode->GetBufferSize(), nullptr, &stretchVs))
            || FAILED(device->CreatePixelShader(stretchPsCode->GetBufferPointer(), stretchPsCode->GetBufferSize(), nullptr, &stretchPs)))
            return Fail("scene window: shaders");
        // DLSS's image: every texel unlike its neighbours, so a pass through the smaller screen shows.
        const auto pattern = [](UINT x, UINT y, uint8_t* texel) {
            texel[0] = uint8_t(40 + (x & 1) * 100);
            texel[1] = uint8_t(60 + (y & 1) * 120);
            texel[2] = uint8_t(20 + (x / 16 + y / 16) % 8 * 25);
            texel[3] = 255;
        };
        std::vector<uint8_t> image(size_t(kWidth) * kHeight * 4);
        for (UINT y = 0; y < kHeight; ++y)
            for (UINT x = 0; x < kWidth; ++x) pattern(x, y, image.data() + (size_t(y) * kWidth + x) * 4);
        const auto port = [&](float left, float top, float width, float height) {
            D3D11_VIEWPORT made{};
            made.TopLeftX = left;
            made.TopLeftY = top;
            made.Width = width;
            made.Height = height;
            made.MaxDepth = 1.0f;
            immediate->RSSetViewports(1, &made);
        };
        const auto bind = [&](const Surface& to) {
            ID3D11RenderTargetView* const view = to.target.Get();
            immediate->OMSetRenderTargets(1, &view, nullptr);
        };
        const auto read = [&](UINT slot, const Surface& from) {
            ID3D11ShaderResourceView* const view = from.read.Get();
            immediate->PSSetShaderResources(slot, 1, &view);
        };
        constexpr UINT kEffectWidth = 160, kEffectHeight = 90, kMarkLeft = 600, kMarkTop = 330, kMarkSide = 20;
        const auto window = [&](const Surface& screen, bool sharp) -> const char* {
            const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f}, red[4] = {1.0f, 0.0f, 0.0f, 1.0f}, green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
            immediate->UpdateSubresource(upscaled.texture.Get(), 0, nullptr, image.data(), kWidth * 4, 0);
            immediate->ClearRenderTargetView(backBuffer.target.Get(), black);
            immediate->ClearRenderTargetView(screen.target.Get(), black);
            if (!live11::OpenRedirect(cameraImage.texture.Get(), upscaled.texture.Get(), backBuffer.texture.Get()))
                return "the window did not open";
            immediate->OMSetDepthStencilState(nullptr, 0);
            immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            immediate->VSSetShader(stretchVs.Get(), nullptr, 0);
            immediate->PSSetShader(stretchPs.Get(), nullptr, 0);
            // The effect: into its scratch texture, and that onto the top left quarter of the camera's image.
            bind(scratch);
            port(0.0f, 0.0f, float(kSmallWidth), float(kSmallHeight));
            immediate->ClearRenderTargetView(scratch.target.Get(), red);
            bind(cameraImage);
            port(0.0f, 0.0f, float(kEffectWidth), float(kEffectHeight));
            read(3, scratch);
            immediate->Draw(3, 0);
            immediate->PSSetShaderResources(3, 1, &noInput);
            bind(scratch);
            immediate->ClearRenderTargetView(scratch.target.Get(), green);
            // The camera's image to the game's screen, and that over the back buffer (a stale view of it in a slot
            // the stretch does not read, as games leave them).
            bind(screen);
            port(0.0f, 0.0f, float(kSmallWidth), float(kSmallHeight));
            read(3, cameraImage);
            immediate->Draw(3, 0);
            bind(backBuffer);
            port(0.0f, 0.0f, float(kWidth), float(kHeight));
            read(3, screen);
            read(6, screen);
            immediate->Draw(3, 0);
            // The game's own mark on the back buffer after its stretch.
            port(float(kMarkLeft), float(kMarkTop), float(kMarkSide), float(kMarkSide));
            read(3, scratch);
            immediate->Draw(3, 0);
            live11::CloseRedirect();
            const live11::RedirectOutcome outcome = live11::LastRedirect();
            ComPtr<ID3D11ShaderResourceView> left;
            immediate->PSGetShaderResources(6, 1, &left);
            immediate->PSSetShaderResources(3, 1, &noInput);
            immediate->PSSetShaderResources(6, 1, &noInput);
            immediate->OMSetRenderTargets(0, nullptr, nullptr);
            if (left.Get() != screen.read.Get()) return "the game's own view of its screen is not back in its slot";
            std::vector<uint8_t> shown;
            if (!ReadBack(device.Get(), immediate.Get(), backBuffer.texture.Get(), 4, shown)) return "the back buffer could not be read";
            for (UINT y = 0; y < kHeight; ++y)
                for (UINT x = 0; x < kWidth; ++x) {
                    uint8_t want[4]{};
                    // Through the smaller screen each of its texels takes one of DLSS's image's, the lower right of its four.
                    pattern(sharp ? x : x / 2 * 2 + 1, sharp ? y : y / 2 * 2 + 1, want);
                    if (x < kEffectWidth * 2 && y < kEffectHeight * 2) want[0] = 255, want[1] = want[2] = 0;
                    if (x >= kMarkLeft && x < kMarkLeft + kMarkSide && y >= kMarkTop && y < kMarkTop + kMarkSide)
                        want[0] = want[2] = 0, want[1] = 255;
                    const uint8_t* const texel = shown.data() + (size_t(y) * kWidth + x) * 4;
                    if (std::abs(int(texel[0]) - int(want[0])) > 1 || std::abs(int(texel[1]) - int(want[1])) > 1
                        || std::abs(int(texel[2]) - int(want[2])) > 1) {
                        std::printf("scene window (%s): the back buffer at %u,%u is %u,%u,%u, wanted %u,%u,%u\n",
                            sharp ? "at its size" : "through the smaller screen", x, y, unsigned(texel[0]), unsigned(texel[1]),
                            unsigned(texel[2]), unsigned(want[0]), unsigned(want[1]), unsigned(want[2]));
                        return "the back buffer does not show the game's frame";
                    }
                }
            if (!outcome.opened || outcome.failed || outcome.substitutions != 1 || outcome.binds != (sharp ? 1u : 0u)
                || outcome.stretched != sharp || outcome.cameraBinds != 1) {
                std::printf("scene window: opened=%d failed=%d (%s) substitutions=%u binds=%u camera_binds=%u stretched=%d\n", outcome.opened,
                    outcome.failed, outcome.why, outcome.substitutions, outcome.binds, outcome.cameraBinds, outcome.stretched);
                return "LastRedirect does not say what the window did";
            }
            return nullptr;
        };
        const struct { int screen; bool sharp; } windows[] = {{0, false}, {0, false}, {0, true}, {0, true},
            {1, false}, {0, true}, {1, true}, {0, true}, {0, true}};
        for (size_t index = 0; index < std::size(windows); ++index)
            if (const char* const wrong = window(screens[windows[index].screen], windows[index].sharp)) {
                std::printf("scene window %zu: %s\n", index + 1, wrong);
                return Fail("the game's screen texture among an image effect's");
            }
        rectPipeline();
        immediate->RSSetViewports(1, &sceneViewport);
    }

    // indiefix.2: a game that draws its scene into two depth targets in turns. Once the order is known every frame's own
    // depth is handed over, moved by the offset like any other, and under one and the same key. (Not before the compute
    // anti-aliasing case, whose frames have to follow the pixel case's: the offsets it foresees go by the frame.)
    // depthturns.1: and into four (GitHub 254), with one draw a frame into the target of two frames before.
    for (const uint32_t inTurns : {2u, 4u})
    {
        std::printf("%u scene targets drawn in turns\n", inTurns);
        ComPtr<ID3D11Resource> sceneResource;
        ComPtr<ID3D11Texture2D> sceneTexture, twins[3];
        ComPtr<ID3D11DepthStencilView> twinDsvs[3];
        ID3D11DepthStencilView* order[4] = {sceneDsv.Get()};
        D3D11_TEXTURE2D_DESC twinDesc{};
        D3D11_DEPTH_STENCIL_VIEW_DESC twinView{};
        sceneDsv->GetResource(&sceneResource);
        sceneDsv->GetDesc(&twinView);
        if (FAILED(sceneResource.As(&sceneTexture))) return Fail("the scene's depth texture");
        sceneTexture->GetDesc(&twinDesc);
        for (uint32_t twin = 0; twin + 1 < inTurns; ++twin)
        {
            if (FAILED(device->CreateTexture2D(&twinDesc, nullptr, &twins[twin]))
                || FAILED(device->CreateDepthStencilView(twins[twin].Get(), &twinView, &twinDsvs[twin])))
                return Fail("another scene target");
            order[twin + 1] = twinDsvs[twin].Get();
        }
        rectPipeline();
        constexpr uint32_t learned = live_policy::DepthTurns::kHistory + live_policy::DepthTurns::kProof + 1;
        uint64_t key = 0;
        for (uint32_t frame = 0; frame < learned * 3; ++frame)
        {
            const bool jittered = frame >= learned * 2;
            const float x = jittered ? 0.25f : 0.0f, y = jittered ? -0.25f : 0.0f;
            live11::SetJitter(x, y);
            beginFrame();
            ID3D11DepthStencilView* const now = order[frame % inTurns];
            immediate->ClearDepthStencilView(now, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            immediate->RSSetViewports(1, &sceneViewport);
            if (inTurns > 2)
            {
                immediate->OMSetRenderTargets(1, &sceneTarget, order[(frame + inTurns - 2) % inTurns]);
                drawRect(1);
            }
            immediate->OMSetRenderTargets(1, &sceneTarget, now);
            drawRect(kSceneDraws);
            immediate->OMSetRenderTargets(0, nullptr, nullptr);
            live11::Capture capture;
            live11::CaptureFrame(capture);
            live11::EndFrame();
            if (frame < learned) continue;
            if (!key) key = capture.depthKey;
            Span span;
            if (!captureIs(capture, jittered, x, y, false) || !depthSpan(capture, span)
                || !SpanIs("the turn's depth", span, jittered ? kSpanRightUp : kSpanOwn))
            {
                std::printf("frame %u\n", frame);
                return Fail("a frame drawn into one of the targets in turns had no depth of its own");
            }
            if (capture.depthKey != key) return Fail("the targets in turns were handed over as different scenes");
        }
        live11::SetJitter(0.0f, 0.0f);
        // The game goes back to one of them: the picker's again.
        for (uint32_t frame = 0; frame < live_policy::kDepthSwitchFrames + learned; ++frame)
        {
            beginFrame();
            immediate->RSSetViewports(1, &sceneViewport);
            immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            drawRect(kSceneDraws);
            leaveScene();
            live11::Capture capture;
            live11::CaptureFrame(capture);
            live11::EndFrame();
            if (frame > live_policy::kDepthSwitchFrames && !captureIs(capture, false, 0.0f, 0.0f, false))
                return Fail("one target again after several in turns");
        }
    }

    // The scene drawn into the top-left two thirds of its targets, as Unreal Engine 4 draws it below 100 % screen
    // percentage (alpha.29): the capture's depth and vectors are cut to that part, and the frame after it, drawn
    // through the whole viewport again, has them whole.
    {
        std::printf("region: the scene drawn into the top-left two thirds of its targets\n");
        live11::SetJitter(0.0f, 0.0f);
        D3D11_VIEWPORT partViewport = sceneViewport;
        partViewport.Width = float(kWidth * 2 / 3);
        partViewport.Height = float(kHeight * 2 / 3);
        beginFrame();
        immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
        immediate->RSSetViewports(1, &partViewport);
        drawRect(kSceneDraws);
        leaveScene();
        live11::Capture capture;
        present(capture);
        std::printf("region: depth %ux%u velocity %ux%u part=%d\n", capture.depth.width, capture.depth.height,
            capture.velocity.width, capture.velocity.height, int(capture.regionPart));
        if (!capture.depthFresh || !capture.regionPart || capture.depth.width != kWidth * 2 / 3 || capture.depth.height != kHeight * 2 / 3)
            return Fail("region: the depth was not cut to the part of its target the scene was drawn in");
        if (!capture.velocityFresh || capture.velocity.width != kWidth * 2 / 3 || capture.velocity.height != kHeight * 2 / 3)
            return Fail("region: the velocity was not cut to the part of its target the scene was drawn in");
        // Same geometry and dimensions, different origin. An ignored offset
        // shifts the rectangle even though the returned dimensions still match.
        const auto readRegion = [&](std::vector<uint8_t>& bytes) {
            ComPtr<ID3D11Texture2D> full;
            return capture.depthFresh && SUCCEEDED(device1->OpenSharedResource1(capture.depth.handle, IID_PPV_ARGS(&full)))
                && full && ReadBack(device.Get(),immediate.Get(),full.Get(),4,bytes);
        };
        std::vector<uint8_t> atZero, moved;
        if (!readRegion(atZero)) return Fail("read reference subregion");
        partViewport.TopLeftX = 92.0f;
        partViewport.TopLeftY = 50.0f;
        immediate->OMSetRenderTargets(1,&sceneTarget,sceneDsv.Get());
        immediate->RSSetViewports(1,&partViewport);
        drawRect(kSceneDraws);
        leaveScene();
        present(capture);
        if (!capture.regionPart || !readRegion(moved) || atZero != moved) return Fail("offset subregion differs from reference");
        std::printf("offset DX11 region: %zu depth bytes agree at (0,0) and (92,50)\n", moved.size());
        // gameprofile.6: a scene drawn a pixel short of a whole part goes on whole while the engine's parts are known
        // (SetWholeParts), its scissor with it, and as the game set it while they are not.
        for (const bool known : {true, false}) {
            live11::SetWholeParts(known ? kWidth : 0, known ? kHeight : 0);
            const uint32_t wide = known ? 384u : 383u, high = known ? 216u : 215u;
            partViewport = sceneViewport;
            partViewport.Width = 383.0f;
            partViewport.Height = 215.0f;
            const D3D11_RECT cut{0, 0, 383, 215};
            beginFrame();
            immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            immediate->RSSetViewports(1, &partViewport);
            immediate->RSSetScissorRects(1, &cut);
            D3D11_VIEWPORT held{};
            D3D11_RECT heldRect{};
            UINT views = 1, rects = 1;
            immediate->RSGetViewports(&views, &held);
            immediate->RSGetScissorRects(&rects, &heldRect);
            drawRect(kSceneDraws);
            leaveScene();
            present(capture);
            immediate->RSSetScissorRects(0, nullptr);
            std::printf("whole part known=%d: viewport %.0fx%.0f scissor %ldx%ld depth %ux%u\n", int(known), held.Width, held.Height,
                heldRect.right, heldRect.bottom, capture.depth.width, capture.depth.height);
            if (views != 1 || held.Width != float(wide) || held.Height != float(high) || rects != 1 || heldRect.right != LONG(wide)
                || heldRect.bottom != LONG(high))
                return Fail("whole part: the game's viewport or scissor is not the size it should be");
            if (!capture.depthFresh || !capture.regionPart || capture.depth.width != wide || capture.depth.height != high)
                return Fail("whole part: the depth was not cut to the part the scene was drawn in");
        }
        beginFrame();
        immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
        immediate->RSSetViewports(1, &sceneViewport);
        drawRect(kSceneDraws);
        leaveScene();
        present(capture);
        if (!capture.depthFresh || capture.regionPart || capture.depth.width != kWidth || capture.depth.height != kHeight
            || capture.velocity.width != kWidth || capture.velocity.height != kHeight)
            return Fail("region: the whole viewport again did not bring back whole depth and vectors");

        // A heavy frame followed by a light one with both buffers destroyed
        // before Present used to lose every other depth and report zero motion.
        immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        immediate->VSSetShader(sceneVs.Get(),nullptr,0);
        unsigned fresh = 0;
        for (unsigned i = 0; i < 12; ++i) {
            const bool light = (i & 1u) != 0;
            const float values[] = {0.25f + i/32.0f, light ? 0.25f : 0.5f, -0.25f, 1};
            const uint32_t draws = light ? kSceneDraws : 4*kSceneDraws;
            immediate->UpdateSubresource(constants.Get(),0,nullptr,values,0,0);
            immediate->OMSetRenderTargets(1,&sceneTarget,sceneDsv.Get());
            immediate->ClearDepthStencilView(sceneDsv.Get(),D3D11_CLEAR_DEPTH,0,0);
            for (uint32_t draw = 0; draw < draws; ++draw) immediate->Draw(3,0);
            leaveScene();
            immediate->ClearRenderTargetView(sceneTarget,noColour);
            capture = {};
            live11::CaptureFrame(capture);
            live11::EndFrame();
            if ((i != 1 && !capture.depthFresh) || !capture.velocityFresh) return Fail("alternating DX11 capture");
            ComPtr<ID3D11Texture2D> vectors;
            std::vector<uint8_t> bytes;
            if (FAILED(device1->OpenSharedResource1(capture.velocity.handle,IID_PPV_ARGS(&vectors))) || !vectors
                || !ReadBack(device.Get(),immediate.Get(),vectors.Get(),4,bytes)) return Fail("alternating vector readback");
            const uint16_t expected[] = {uint16_t(light ? 0x3400 : 0x3800),0xB400};
            for (size_t p = 0; p < bytes.size(); p += 4)
                if (std::memcmp(expected,bytes.data()+p,4)) return Fail("post-clear velocity published as current");
            if (!capture.depthFresh) continue;
            if (!readRegion(bytes) || capture.depthDraws != draws) return Fail("alternating depth readback");
            for (size_t p = 0; p < bytes.size(); p += 4) {
                float value = 0;
                std::memcpy(&value,bytes.data()+p,4);
                if (std::fabs(value-values[0]) > kDepthTolerance) return Fail("wrong alternating depth");
            }
            ++fresh;
        }
        std::printf("DX11 alternating load: %u/12 depth, 12/12 motion, each surviving texel checked after clear\n",fresh);
        rectPipeline();

        // A partial viewport from generic discovery cannot crop the game's
        // declared input grid. Reject wrong dimensions and late offers.
        immediate->OMSetRenderTargets(1,&sceneTarget,sceneDsv.Get());
        immediate->RSSetViewports(1,&partViewport);
        drawRect(kSceneDraws);
        immediate->OMSetRenderTargets(0,nullptr,nullptr);
        live11::GameInput typed{};
        typed.runtime = 1;
        typed.depth = sceneDepth.Get();
        typed.motion = velocity.Get();
        typed.depthWidth = typed.motionWidth = kWidth;
        typed.depthHeight = typed.motionHeight = kHeight;
        typed.inverted = typed.invertedKnown = true;
        --typed.motionWidth;
        if (live11::OfferGameInput(typed)) return Fail("undersized game input accepted");
        ++typed.motionWidth;
        if (!live11::OfferGameInput(typed)) return Fail("valid game input rejected");
        capture = {};
        live11::CaptureFrame(capture);
        if (!capture.depthFresh || !capture.velocityFresh || capture.gameInput != typed.runtime
            || capture.depth.width != kWidth || capture.depth.height != kHeight || capture.regionPart
            || capture.velocity.width != kWidth || capture.velocity.height != kHeight
            || live11::OfferGameInput(typed)) return Fail("declared frame ownership and active region");
        live11::EndFrame();
        std::printf("DX11 declared input: full grid kept, late offer and mismatched dimensions refused\n");

        // dlss11input.1: the game's own DLSS (runtime 6) may hand its depth over in a colour texture. Every refusal has a name,
        // and one leaves the frame to the observer's own picks.
        {
            const std::vector<float> handed(size_t(kWidth) * kHeight, 0.625f);
            D3D11_TEXTURE2D_DESC colourDesc{};
            colourDesc.Width = kWidth;
            colourDesc.Height = kHeight;
            colourDesc.MipLevels = colourDesc.ArraySize = 1;
            colourDesc.Format = DXGI_FORMAT_R32_FLOAT;
            colourDesc.SampleDesc.Count = 1;
            colourDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const D3D11_SUBRESOURCE_DATA colourData{handed.data(), UINT(kWidth * sizeof(float)), 0};
            ComPtr<ID3D11Texture2D> colourDepth;
            if (FAILED(device->CreateTexture2D(&colourDesc, &colourData, &colourDepth))) return Fail("the handed depth's texture");
            const auto sceneFrame = [&]() {
                beginFrame();
                immediate->OMSetRenderTargets(1,&sceneTarget,sceneDsv.Get());
                immediate->RSSetViewports(1,&sceneViewport);
                drawRect(kSceneDraws);
                leaveScene();
            };
            const char* why = nullptr;
            typed.runtime = 6;
            typed.depth = colourDepth.Get();
            sceneFrame();
            if (live11::OfferGameInput(typed,&why) || std::strcmp(why,"depth_format")) return Fail("a colour depth taken unasked");
            ++typed.motionWidth;
            if (live11::OfferGameInput(typed,&why) || std::strcmp(why,"texture_size")) return Fail("a call of another size taken");
            --typed.motionWidth;
            capture = {};
            live11::CaptureFrame(capture);
            live11::EndFrame();
            if (capture.gameInput || !capture.depthFresh || !capture.velocityFresh)
                return Fail("a refused call did not leave the frame to the observer");
            typed.colourDepth = true;
            sceneFrame();
            if (!live11::OfferGameInput(typed,&why) || *why) return Fail("the game's DLSS depth in a colour texture rejected");
            capture = {};
            live11::CaptureFrame(capture);
            if (capture.gameInput != 6 || !capture.jitterDeclared || !capture.depthFresh || !capture.velocityFresh
                || capture.depth.width != kWidth || capture.depth.height != kHeight) return Fail("the game's DLSS inputs not captured");
            std::vector<uint8_t> texels;
            if (!readRegion(texels) || texels.size() < sizeof(float)) return Fail("handed depth readback");
            for (size_t p = 0; p + sizeof(float) <= texels.size(); p += sizeof(float)) {
                float value = 0;
                std::memcpy(&value,texels.data()+p,sizeof(value));
                if (std::fabs(value-0.625f) > kDepthTolerance) return Fail("the handed depth was not the one captured");
            }
            if (live11::OfferGameInput(typed,&why) || std::strcmp(why,"no_open_frame")) return Fail("a late DLSS offer taken");
            live11::EndFrame();
            // Vectors of two 32-bit floats (Rise of the Tomb Raider), which DirectX 11 cannot share: they
            // arrive as two 16-bit ones, and the game's compute stage is as it left it.
            {
                std::vector<float> wide(size_t(kWidth) * kHeight * 2);
                for (size_t p = 0; p < wide.size(); p += 2) { wide[p] = 0.5f; wide[p+1] = -0.25f; }
                D3D11_TEXTURE2D_DESC wideDesc = colourDesc;
                wideDesc.Format = DXGI_FORMAT_R32G32_FLOAT;
                const D3D11_SUBRESOURCE_DATA wideData{wide.data(), UINT(kWidth * 2 * sizeof(float)), 0};
                ComPtr<ID3D11Texture2D> wideMotion, vectors;
                ComPtr<ID3D11ShaderResourceView> mine, still;
                if (FAILED(device->CreateTexture2D(&wideDesc, &wideData, &wideMotion))
                    || FAILED(device->CreateShaderResourceView(wideMotion.Get(), nullptr, &mine))) return Fail("the wide vectors' texture");
                typed.motion = wideMotion.Get();
                for (int turn = 0; turn < 3; ++turn) {
                    sceneFrame();
                    immediate->CSSetShaderResources(0, 1, mine.GetAddressOf());
                    if (!live11::OfferGameInput(typed,&why) || *why) return Fail("vectors of two 32-bit floats rejected");
                    still.Reset();
                    immediate->CSGetShaderResources(0, 1, &still);
                    if (still != mine) return Fail("the game's compute stage was not put back");
                    capture = {};
                    live11::CaptureFrame(capture);
                    if (capture.gameInput != 6 || !capture.velocityFresh || capture.velocityFormat != DXGI_FORMAT_R16G16_FLOAT)
                        return Fail("vectors of two 32-bit floats not captured");
                    vectors.Reset();
                    std::vector<uint8_t> bytes;
                    if (FAILED(device1->OpenSharedResource1(capture.velocity.handle,IID_PPV_ARGS(&vectors))) || !vectors
                        || !ReadBack(device.Get(),immediate.Get(),vectors.Get(),4,bytes)) return Fail("the narrowed vectors' readback");
                    const uint16_t expected[] = {0x3800,0xB400};
                    for (size_t p = 0; p < bytes.size(); p += 4)
                        if (std::memcmp(expected,bytes.data()+p,4)) return Fail("the narrowed vectors are not the game's");
                    live11::EndFrame();
                }
                ID3D11ShaderResourceView* const none = nullptr;
                immediate->CSSetShaderResources(0, 1, &none);
                // Vectors the feed can share come in between, in another format and then in the one the wide ones are
                // handed over in: the wide ones after them go into the texture the feed reads now, not the first one.
                const std::vector<uint8_t> zeros(size_t(kWidth) * kHeight * 8);
                const auto still16 = [&](DXGI_FORMAT format, UINT texelBytes, ComPtr<ID3D11Texture2D>& made) {
                    D3D11_TEXTURE2D_DESC desc = colourDesc;
                    desc.Format = format;
                    const D3D11_SUBRESOURCE_DATA data{zeros.data(), UINT(kWidth * texelBytes), 0};
                    return SUCCEEDED(device->CreateTexture2D(&desc, &data, &made));
                };
                ComPtr<ID3D11Texture2D> four, two;
                if (!still16(DXGI_FORMAT_R16G16B16A16_FLOAT, 8, four) || !still16(DXGI_FORMAT_R16G16_FLOAT, 4, two))
                    return Fail("the shareable vectors' textures");
                const struct { ID3D11Texture2D* motion; DXGI_FORMAT format; UINT texelBytes; uint16_t x, y; } turns[] = {
                    {four.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 0, 0}, {two.Get(), DXGI_FORMAT_R16G16_FLOAT, 4, 0, 0},
                    {wideMotion.Get(), DXGI_FORMAT_R16G16_FLOAT, 4, 0x3800, 0xB400}};
                for (const auto& turn : turns) {
                    typed.motion = turn.motion;
                    sceneFrame();
                    if (!live11::OfferGameInput(typed,&why) || *why) return Fail("vectors in a changed format rejected");
                    capture = {};
                    live11::CaptureFrame(capture);
                    if (!capture.velocityFresh || capture.velocityFormat != turn.format) return Fail("vectors in a changed format not captured");
                    vectors.Reset();
                    std::vector<uint8_t> bytes;
                    if (FAILED(device1->OpenSharedResource1(capture.velocity.handle,IID_PPV_ARGS(&vectors))) || !vectors
                        || !ReadBack(device.Get(),immediate.Get(),vectors.Get(),turn.texelBytes,bytes)) return Fail("the changed vectors' readback");
                    const uint16_t expected[] = {turn.x,turn.y};
                    for (size_t p = 0; p < bytes.size(); p += turn.texelBytes)
                        if (std::memcmp(expected,bytes.data()+p,4)) return Fail("the vectors after a change of format are not the game's");
                    live11::EndFrame();
                }
                typed.motion = velocity.Get();
                std::printf("DX11 vectors of two 32-bit floats: handed over as two 16-bit ones, also after a change of format\n");
            }
            // Without a call the next frame is the observer's again.
            sceneFrame();
            capture = {};
            live11::CaptureFrame(capture);
            live11::EndFrame();
            if (capture.gameInput || !capture.depthFresh) return Fail("the frame after the game's DLSS stopped");
            std::printf("DX11 game DLSS: a depth in a colour texture taken when asked, refusals named, the observer back afterwards\n");
        }
    }

    // Two offsets within one frame. The feed never does this (it sets the offset between frames); a game whose
    // frame straddles the call would, and the capture has to say so. It names the later offset.
    {
        std::printf("jitter: two offsets in one frame\n");
        live11::SetJitter(0.25f, 0.25f);
        beginFrame();
        immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
        immediate->RSSetViewports(1, &sceneViewport);
        drawRect(kSceneDraws / 2);
        live11::SetJitter(-0.25f, -0.25f);
        immediate->RSSetViewports(1, &sceneViewport);
        drawRect(kSceneDraws - kSceneDraws / 2);
        leaveScene();
        live11::Capture capture;
        present(capture);
        if (!captureIs(capture, true, -0.25f, -0.25f, true)) return Fail("two offsets in one frame were not reported as mixed");
        if (!std::strstr(line, " mixed")) return Fail("Describe: two offsets in one frame");
    }

    // The scene's targets stay bound across presents, as a game leaves them that draws straight into what it shows.
    // The first frame sets them up with an offset. The second neither binds nor sets anything: its draws must still
    // go through the viewport moved in the first, whatever CaptureFrame and EndFrame did on the context in between.
    // The offset is then changed from inside the present, before EndFrame, where the feed's call lands when it comes
    // from the presentation chain: the third frame must be drawn with it from its first draw on.
    {
        std::printf("jitter: the scene's targets left bound across presents\n");
        live11::SetJitter(0.25f, -0.25f);
        beginFrame();
        immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
        immediate->RSSetViewports(1, &sceneViewport);
        drawRect(kSceneDraws);
        const BoundState before = ReadState(immediate.Get());
        if (before.depth.Get() != sceneDsv.Get() || before.viewports != 1
            || std::memcmp(&before.viewport, &sceneViewport, sizeof(sceneViewport)))
            return Fail("at Present the context does not report the scene's depth and the game's own viewport");
        live11::Capture capture;
        live11::CaptureFrame(capture);
        if (!Same(before, ReadState(immediate.Get())))
            return Fail("CaptureFrame changed what the context has bound while a moved viewport was set");
        live11::EndFrame();
        if (!Same(before, ReadState(immediate.Get())))
            return Fail("EndFrame changed what the context has bound while a moved viewport was set");
        Span scene, other;
        if (!captureIs(capture, true, 0.25f, -0.25f, false) || !depthSpan(capture, scene) || !SpanIs("scene depth", scene, kSpanRightUp))
            return Fail("targets left bound, first frame");

        beginFrame();
        drawRect(kSceneDraws);
        capture = live11::Capture{};
        live11::CaptureFrame(capture);
        live11::SetJitter(-0.25f, 0.25f);
        live11::EndFrame();
        live11::Describe(line, sizeof(line));
        std::printf("jitter: %s\n", line);
        if (!captureIs(capture, true, 0.25f, -0.25f, false) || !depthSpan(capture, scene) || !SpanIs("scene depth", scene, kSpanRightUp))
            return Fail("targets left bound, second frame: the moved viewport did not last across the present");
        // No viewport was moved anew in that frame; the offset is the one its draws still ran through.
        if (!std::strstr(line, " jit=0@0.250,-0.250")) return Fail("Describe: a frame drawn through a viewport moved in the frame before");

        beginFrame();
        drawRect(kSceneDraws);
        otherPass();
        if (!ownViewport()) return Fail("RSGetViewports did not answer with the game's own viewport after the scene's targets left");
        leaveScene();
        capture = live11::Capture{};
        live11::CaptureFrame(capture);
        live11::SetJitter(0.0f, 0.0f);
        live11::EndFrame();
        if (!captureIs(capture, true, -0.25f, 0.25f, false) || !depthSpan(capture, scene) || !SpanIs("scene depth", scene, kSpanLeftDown))
            return Fail("targets left bound, third frame: the offset set before EndFrame did not reach the frame's first draw");
        if (!plainSpan(other) || !SpanIs("plain target", other, kSpanOwn))
            return Fail("targets left bound, third frame: a pass with no depth target was moved");
    }
    if (!ownViewport()) return Fail("RSGetViewports does not answer with the game's own viewport after SetJitter(0, 0)");

    // Detached: the hooks stay in place and pass everything through.
    live11::Detach();
    if (live11::Attached()) return Fail("Attached() after Detach");
    immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
    immediate->CSSetShaderResources(0, 1, &noInput);
    immediate->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
    immediate->RSSetViewports(1, &sceneViewport);
    immediate->Draw(3, 0);
    immediate->OMSetRenderTargets(0, nullptr, nullptr);
    live11::Capture none;
    if (live11::CaptureFrame(none) || none.depth.handle || none.velocity.handle || none.depthFresh || none.velocityFresh)
        return Fail("a capture after Detach");
    live11::EndFrame();
    live11::Describe(line, sizeof(line));
    if (std::strcmp(line, "d3d11 detached")) return Fail("Describe after Detach");

    // A second attach finds the hooks already placed.
    if (!live11::Attach(device.Get(), immediate.Get(), kWidth, kHeight)) return Fail("second Attach");

    // ---- Deferred contexts (d3d11list.1) ----
    // As Sekiro draws: the whole frame recorded on deferred contexts, on threads of their own, and the immediate context
    // only executing the lists. The attach above is a fresh one, so the scene's targets have to be found from what the
    // lists record alone. Each frame, in the order the immediate context executes them:
    //   A, B  recorded on one worker thread: the scene's depth cleared to far, then the scene's pass split over two lists
    //         (half its draws each, both binding the depth and velocity targets): the velocity's segment must run on
    //         across the list boundary, so the copy holds B's vectors, which overwrite A's;
    //   C0-2  recorded on another: the decoy (a small depth target with more draws), then a scene-sized pre-pass depth
    //         target bound and cleared in a list finished keeping its state (TRUE), and drawn into by the next list
    //         without binding it again: its draws must count for it (two scene-sized depth targets);
    //   D     recorded once and executed every frame: the scene's depth cleared again, so it is flat by Present and the
    //         copy has to be taken before D runs.
    // A list recorded and never executed must leave no trace. Then a frame whose list draws the scene's depth and clears
    // it itself (the list-private copy must survive), and a frame after the scene's deferred context
    // was destroyed and made again. Not on a single-threaded device, which makes no deferred context.
    if (!singleThreaded) {
        constexpr int kDeferredFrames = 6;
        constexpr uint32_t kPrepassDraws = 4;
        ComPtr<ID3D11Texture2D> prepass;
        ComPtr<ID3D11DepthStencilView> prepassDsv;
        if (!makeTexture(kWidth, kHeight, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL, prepass)
            || FAILED(device->CreateDepthStencilView(prepass.Get(), nullptr, &prepassDsv)))
            return Fail("deferred: the pre-pass depth target");
        ComPtr<ID3D11Buffer> constantsA, constantsB;
        if (FAILED(device->CreateBuffer(&bufferDesc, nullptr, &constantsA)) || FAILED(device->CreateBuffer(&bufferDesc, nullptr, &constantsB)))
            return Fail("deferred: constant buffers");
        ComPtr<ID3D11DeviceContext> scenePass, sidePass, clearPass;
        if (FAILED(device->CreateDeferredContext(0, &scenePass)) || FAILED(device->CreateDeferredContext(0, &sidePass))
            || FAILED(device->CreateDeferredContext(0, &clearPass)))
            return Fail("deferred: CreateDeferredContext");

        // The scene's pipeline on a deferred context (a list starts from the defaults), `draws` draws with `values`.
        const auto recordScene = [&](ID3D11DeviceContext* context, ID3D11Buffer* values, uint32_t draws) {
            context->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
            context->OMSetDepthStencilState(depthState.Get(), 0);
            context->RSSetViewports(1, &sceneViewport);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(sceneVs.Get(), nullptr, 0);
            context->PSSetShader(scenePs.Get(), nullptr, 0);
            context->VSSetConstantBuffers(0, 1, &values);
            context->PSSetConstantBuffers(0, 1, &values);
            for (uint32_t draw = 0; draw < draws; ++draw) context->Draw(3, 0);
        };
        // A and B (and, when asked, one more list that is never executed).
        const auto recordScenePasses = [&](ID3D11DeviceContext* context, ComPtr<ID3D11CommandList>* lists, bool unused) {
            context->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            recordScene(context, constantsA.Get(), kSceneDraws / 2);
            bool finished = SUCCEEDED(context->FinishCommandList(FALSE, &lists[0]));
            recordScene(context, constantsB.Get(), kSceneDraws - kSceneDraws / 2);
            finished = SUCCEEDED(context->FinishCommandList(FALSE, &lists[1])) && finished;
            if (unused)
            {
                ComPtr<ID3D11CommandList> never;
                recordScene(context, constantsA.Get(), kDecoyDraws);
                context->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
                finished = SUCCEEDED(context->FinishCommandList(FALSE, &never)) && finished;
            }
            return finished;
        };
        // C0, C1 and C2.
        const auto recordSidePasses = [&](ID3D11DeviceContext* context, ComPtr<ID3D11CommandList>* lists) {
            ID3D11Buffer* const values = constantsA.Get();
            context->ClearDepthStencilView(decoyDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            context->OMSetRenderTargets(1, &decoyTarget, decoyDsv.Get());
            context->OMSetDepthStencilState(depthState.Get(), 0);
            context->RSSetViewports(1, &decoyViewport);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(sceneVs.Get(), nullptr, 0);
            context->PSSetShader(scenePs.Get(), nullptr, 0);
            context->VSSetConstantBuffers(0, 1, &values);
            context->PSSetConstantBuffers(0, 1, &values);
            for (uint32_t draw = 0; draw < kDecoyDraws; ++draw) context->Draw(3, 0);
            bool finished = SUCCEEDED(context->FinishCommandList(FALSE, &lists[0]));
            context->OMSetRenderTargets(0, nullptr, prepassDsv.Get());
            context->ClearDepthStencilView(prepassDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
            context->OMSetDepthStencilState(depthState.Get(), 0);
            context->RSSetViewports(1, &sceneViewport);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(sceneVs.Get(), nullptr, 0);
            context->PSSetShader(nullptr, nullptr, 0);
            context->VSSetConstantBuffers(0, 1, &values);
            finished = SUCCEEDED(context->FinishCommandList(TRUE, &lists[1])) && finished;
            for (uint32_t draw = 0; draw < kPrepassDraws; ++draw) context->Draw(3, 0);
            return SUCCEEDED(context->FinishCommandList(FALSE, &lists[2])) && finished;
        };
        ComPtr<ID3D11CommandList> clearList;
        clearPass->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
        if (FAILED(clearPass->FinishCommandList(FALSE, &clearList))) return Fail("deferred: list D");

        // One frame: the constants for it, the scene's lists (`recordSceneLists`, into `scene`) and the side lists
        // recorded on two threads at once, and every list executed. False: a list did not finish.
        const auto deferredFrame = [&](int frame, auto&& recordSceneLists, ComPtr<ID3D11CommandList>* scene, uint32_t sceneLists,
                                       live11::Capture& capture, BoundState& before, BoundState& after) {
            const float depthValue = 0.25f + 0.0625f * float(frame);
            const float valuesA[4] = {depthValue, 0.25f * float(frame + 1), 0.5f, 0.0f};
            const float valuesB[4] = {depthValue, 0.5f * float(frame + 1), -0.25f, 0.0f};
            immediate->UpdateSubresource(constantsA.Get(), 0, nullptr, valuesA, 0, 0);
            immediate->UpdateSubresource(constantsB.Get(), 0, nullptr, valuesB, 0, 0);
            ComPtr<ID3D11CommandList> side[3];
            bool sceneFinished = false, sideFinished = false;
            std::thread sceneThread([&] { sceneFinished = recordSceneLists(); });
            std::thread sideThread([&] { sideFinished = recordSidePasses(sidePass.Get(), side); });
            sceneThread.join();
            sideThread.join();
            if (!sceneFinished || !sideFinished) return false;
            for (uint32_t index = 0; index < sceneLists; ++index) immediate->ExecuteCommandList(scene[index].Get(), FALSE);
            for (const ComPtr<ID3D11CommandList>& list : side) immediate->ExecuteCommandList(list.Get(), FALSE);
            immediate->ExecuteCommandList(clearList.Get(), FALSE);
            before = ReadState(immediate.Get());
            capture = live11::Capture{};
            live11::CaptureFrame(capture);
            after = ReadState(immediate.Get());
            live11::EndFrame();
            live11::Describe(line, sizeof(line));
            std::printf("deferred frame %d: %s\n", frame, line);
            return true;
        };
        // The texels of a capture's shared textures: the depth all `depth`, the vectors all (x, y).
        const auto texelsAre = [&](const live11::Capture& capture, float depth, float x, float y, bool checkDepth) -> const char* {
            std::vector<uint8_t> texels;
            if (checkDepth)
            {
                ComPtr<ID3D11Texture2D> shared;
                if (FAILED(device1->OpenSharedResource1(capture.depth.handle, IID_PPV_ARGS(&shared))) || !shared
                    || !ReadBack(device.Get(), immediate.Get(), shared.Get(), sizeof(float), texels))
                    return "the shared depth did not open or read back";
                for (size_t at = 0; at < texels.size(); at += sizeof(float))
                {
                    float value = 0.0f;
                    std::memcpy(&value, texels.data() + at, sizeof(value));
                    if (std::fabs(value - depth) <= kDepthTolerance) continue;
                    std::printf("depth texel %zu is %.6f, the lists drew %.6f\n", at / sizeof(float), double(value), double(depth));
                    return value == 0.0f ? "the shared depth is the flat, cleared depth: the copy was not taken before list D ran"
                                         : "the shared depth is not this frame's";
                }
            }
            ComPtr<ID3D11Texture2D> vectors;
            if (FAILED(device1->OpenSharedResource1(capture.velocity.handle, IID_PPV_ARGS(&vectors))) || !vectors
                || !ReadBack(device.Get(), immediate.Get(), vectors.Get(), 2 * sizeof(uint16_t), texels))
                return "the shared velocity did not open or read back";
            for (size_t at = 0; at < texels.size(); at += 2 * sizeof(uint16_t))
            {
                uint16_t stored[2]{};
                std::memcpy(stored, texels.data() + at, sizeof(stored));
                if (HalfToFloat(stored[0]) == x && HalfToFloat(stored[1]) == y) continue;
                std::printf("velocity texel %zu is (%.4f, %.4f), expected (%.4f, %.4f)\n", at / (2 * sizeof(uint16_t)),
                    double(HalfToFloat(stored[0])), double(HalfToFloat(stored[1])), double(x), double(y));
                return "the shared velocity texels are not the ones the frame's last scene list drew (was the velocity copied at "
                       "the boundary between A and B?)";
            }
            return nullptr;
        };

        uint64_t deferredDepthKey = 0;
        for (int frame = 0; frame < kDeferredFrames; ++frame)
        {
            ComPtr<ID3D11CommandList> scene[2];
            const auto record = [&] { return recordScenePasses(scenePass.Get(), scene, frame == 3); };
            live11::Capture capture;
            BoundState before, after;
            if (!deferredFrame(frame, record, scene, 2, capture, before, after)) return Fail("deferred: a list did not finish");
            if (!Same(before, after)) return Fail("deferred: CaptureFrame changed what the context has bound");
            if (frame < 2) continue;
            if (!capture.depthFresh) return Fail("deferred: no fresh depth (the lists' draws were not followed)");
            if (!capture.reversedKnown || !capture.reversed) return Fail("deferred: reversed depth was not recognised from list A's clear");
            if (!capture.depth.handle || capture.depth.width != kWidth || capture.depth.height != kHeight)
                return Fail("deferred: the shared depth is not the scene's size (was the decoy picked?)");
            if (capture.depthDraws != kSceneDraws)
                return Fail("deferred: the depth's draws are not A's and B's (a list never executed, or B's split, miscounted?)");
            if (capture.depthTargets != 2)
                return Fail("deferred: depthTargets is not 2: C2's draws did not go to the pre-pass target C1 left bound");
            if (!capture.velocityFresh || !capture.velocity.handle) return Fail("deferred: no fresh velocity");
            if (capture.velocityFormat != DXGI_FORMAT_R16G16_FLOAT || capture.velocityDraws != kSceneDraws || capture.velocityCandidates != 1)
                return Fail("deferred: velocity format, draws or candidates");
            if (frame > 2 && capture.depthKey != deferredDepthKey) return Fail("deferred: the scene's depth key changed in a steady scene");
            deferredDepthKey = capture.depthKey;
            if (!std::strstr(line, " seg=16/1 copied=clear "))
                return Fail("Describe: the depth copy was not taken at list D's clear, as one segment of A and B");
            if (!std::strstr(line, " copied=unbind deferred=6 replayed=6 "))
                return Fail("Describe: the velocity copy was not taken where C0 bound other targets, or not every list was replayed");
            if (const char* failed = texelsAre(capture, 0.25f + 0.0625f * float(frame), 0.5f * float(frame + 1), -0.25f, true))
                return Fail(failed);
        }

        // A single list overwrites its own depth. Its private copy must be
        // replayed on the GPU before the immediate context consumes it.
        {
            ComPtr<ID3D11CommandList> scene[1];
            const auto record = [&] {
                scenePass->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
                recordScene(scenePass.Get(), constantsA.Get(), kSceneDraws);
                scenePass->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
                scenePass->OMSetRenderTargets(0,nullptr,nullptr);
                scenePass->OMSetRenderTargets(1,&decoyTarget,nullptr);
                scenePass->Draw(3,0);
                scenePass->ClearRenderTargetView(sceneTarget,noColour);
                return SUCCEEDED(scenePass->FinishCommandList(FALSE, &scene[0]));
            };
            live11::Capture capture;
            BoundState before, after;
            if (!deferredFrame(kDeferredFrames, record, scene, 1, capture, before, after)) return Fail("deferred: a list did not finish");
            if (!capture.depthFresh || !std::strstr(line, "copied=list_clear")) return Fail("missing in-list depth snapshot");
            if (!capture.velocityFresh || !std::strstr(line, "copied=list_leave")) return Fail("missing in-list velocity snapshot");
            if (const char* failed = texelsAre(capture, 0.25f + 0.0625f * float(kDeferredFrames),
                0.25f * float(kDeferredFrames + 1), 0.5f, true)) return Fail(failed);
            std::printf("self-clearing DX11 list: all depth and vector texels preserved\n");
        }

        // The scene's deferred context destroyed and made again (its recorder goes with it): a new one is followed.
        scenePass.Reset();
        if (FAILED(device->CreateDeferredContext(0, &scenePass))) return Fail("deferred: CreateDeferredContext again");
        {
            const int frame = kDeferredFrames + 1;
            ComPtr<ID3D11CommandList> scene[2];
            const auto record = [&] { return recordScenePasses(scenePass.Get(), scene, false); };
            live11::Capture capture;
            BoundState before, after;
            if (!deferredFrame(frame, record, scene, 2, capture, before, after)) return Fail("deferred: a list did not finish");
            if (!capture.depthFresh || capture.depthDraws != kSceneDraws || capture.depthKey != deferredDepthKey)
                return Fail("deferred: a new deferred context's lists were not followed");
            if (!std::strstr(line, " deferred=6 replayed=6 ")) return Fail("Describe: the new context's lists were not all replayed");
            if (const char* failed = texelsAre(capture, 0.25f + 0.0625f * float(frame), 0.5f * float(frame + 1), -0.25f, true))
                return Fail(failed);
        }

        // listjitter.1: SetJitter while the game records. The rectangle of the cases above, drawn on a deferred context, lands
        // where the immediate context's does.
        {
            const auto recordRect = [&](ID3D11DeviceContext* context, uint32_t draws, bool viewportFirst) {
                if (viewportFirst) context->RSSetViewports(1, &sceneViewport);
                context->OMSetRenderTargets(1, &sceneTarget, sceneDsv.Get());
                if (!viewportFirst) context->RSSetViewports(1, &sceneViewport);
                context->OMSetDepthStencilState(depthState.Get(), 0);
                context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                context->VSSetShader(rectVs.Get(), nullptr, 0);
                context->PSSetShader(scenePs.Get(), nullptr, 0);
                context->VSSetConstantBuffers(0, 2, rectBuffers);
                context->PSSetConstantBuffers(0, 1, rectBuffers);
                for (uint32_t draw = 0; draw < draws; ++draw) context->DrawInstanced(4, 2, 0, 0);
            };
            const auto recordsOwn = [&](ID3D11DeviceContext* context) {
                UINT count = 1;
                D3D11_VIEWPORT reported{};
                context->RSGetViewports(&count, &reported);
                return count == 1 && !std::memcmp(&reported, &sceneViewport, sizeof(reported));
            };
            for (const JitterCase& test : cases)
            {
                std::printf("list jitter: %s\n", test.name);
                const bool jittered = test.x != 0.0f || test.y != 0.0f;
                live11::SetJitter(test.x, test.y);
                beginFrame();
                ComPtr<ID3D11CommandList> list;
                bool own = false, finished = false;
                std::thread([&] {
                    recordRect(scenePass.Get(), kSceneDraws, test.viewportFirst);
                    own = recordsOwn(scenePass.Get());
                    // No depth target: through the game's own viewport.
                    scenePass->ClearRenderTargetView(plainTarget, noColour);
                    scenePass->OMSetRenderTargets(1, &plainTarget, nullptr);
                    scenePass->Draw(4, 0);
                    own = recordsOwn(scenePass.Get()) && own;
                    finished = SUCCEEDED(scenePass->FinishCommandList(FALSE, &list));
                }).join();
                if (!finished) return Fail("list jitter: the list did not finish");
                if (!own) return Fail("list jitter: RSGetViewports on a deferred context did not answer with the game's own viewport");
                immediate->ExecuteCommandList(list.Get(), FALSE);
                leaveScene();
                live11::Capture capture;
                present(capture);
                if (!captureIs(capture, jittered, test.x, test.y, false))
                    return Fail("list jitter: the capture does not name the offset the list was recorded with");
                Span scene, other;
                if (!depthSpan(capture, scene)) return Fail("list jitter: the rectangle in the shared depth");
                if (!SpanIs("scene depth", scene, test.scene))
                    return Fail(jittered ? "what the deferred context recorded was not moved" : "a list was moved with no offset set");
                if (!plainSpan(other) || !SpanIs("plain target", other, kSpanOwn))
                    return Fail("list jitter: a pass with no depth target was moved");
            }
            // A list that keeps its state for the next one: the next draws on, moved, with nothing set again. And a pass over the
            // whole screen that reads a picture of the scene: through the game's own viewport, and no part of the scene's draws.
            {
                live11::SetJitter(0.25f, -0.25f);
                beginFrame();
                ComPtr<ID3D11CommandList> lists[2];
                recordRect(scenePass.Get(), kSceneDraws / 2, false);
                bool finished = SUCCEEDED(scenePass->FinishCommandList(TRUE, &lists[0]));
                for (uint32_t draw = kSceneDraws / 2; draw < kSceneDraws; ++draw) scenePass->DrawInstanced(4, 2, 0, 0);
                ID3D11ShaderResourceView* const read = pictureSrv.Get();
                scenePass->PSSetShaderResources(0, 1, &read);
                scenePass->Draw(4, 0);
                finished = SUCCEEDED(scenePass->FinishCommandList(FALSE, &lists[1])) && finished;
                if (!finished) return Fail("list jitter: two lists did not finish");
                for (const ComPtr<ID3D11CommandList>& list : lists) immediate->ExecuteCommandList(list.Get(), FALSE);
                leaveScene();
                live11::Capture capture;
                present(capture);
                if (!captureIs(capture, true, 0.25f, -0.25f, false))
                    return Fail("list jitter: a list that went on from the one before, or a full-screen pass, was not drawn as it should be");
            }
            // Two lists recorded on either side of a new offset: the frame has no single one, and says so.
            {
                ComPtr<ID3D11CommandList> lists[2];
                beginFrame();
                recordRect(scenePass.Get(), kSceneDraws / 2, false);
                bool finished = SUCCEEDED(scenePass->FinishCommandList(FALSE, &lists[0]));
                live11::SetJitter(-0.25f, 0.25f);
                recordRect(scenePass.Get(), kSceneDraws - kSceneDraws / 2, false);
                finished = SUCCEEDED(scenePass->FinishCommandList(FALSE, &lists[1])) && finished;
                if (!finished) return Fail("list jitter: two lists did not finish");
                for (const ComPtr<ID3D11CommandList>& list : lists) immediate->ExecuteCommandList(list.Get(), FALSE);
                leaveScene();
                live11::Capture capture;
                present(capture);
                if (!captureIs(capture, true, -0.25f, 0.25f, true)) return Fail("list jitter: two offsets in a frame were not told");
            }
            live11::SetJitter(0.0f, 0.0f);
        }

        // listtaa.1: the anti-aliasing of a game that records its frame, as Sekiro's engine has it: a full-screen pass that reads
        // the vectors, this frame's picture and the last one's image, and writes this one's. The camera's offset is in no constant
        // of the pass, only in the camera the scene is drawn with. The pass runs until it is known and the camera's offset has
        // gone round, then its list copies the picture in its place (the pass draws green here), and it is back when the feed
        // asks for it no more.
        {
            std::printf("list anti-aliasing: left out once its camera's offset is known\n");
            constexpr uint32_t kFramesRun = 200, kAsked = 170;
            D3D11_BUFFER_DESC cameraDesc{};
            cameraDesc.ByteWidth = 92 * sizeof(float);
            cameraDesc.Usage = D3D11_USAGE_DEFAULT;
            cameraDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            ComPtr<ID3D11Buffer> cameraBuffer;
            const auto greenCode = Compile(kSceneShaders, sizeof(kSceneShaders) - 1, "OverlayPS", "ps_5_0");
            ComPtr<ID3D11PixelShader> greenPs;
            if (!greenCode || FAILED(device->CreateBuffer(&cameraDesc, nullptr, &cameraBuffer))
                || FAILED(device->CreatePixelShader(greenCode->GetBufferPointer(), greenCode->GetBufferSize(), nullptr, &greenPs)))
                return Fail("list anti-aliasing: its camera's buffer or its shader");
            const float sceneValues[4] = {0.5f, 0.75f, 0.25f, 0.0f};
            immediate->UpdateSubresource(constantsA.Get(), 0, nullptr, sceneValues, 0, 0);
            live11::SetCameraRead(true);
            live11::SetGameEffects(false, true);
            uint32_t firstLeft = 0, leftFrames = 0, recordedFrames = 0;
            const char* failed = nullptr;
            for (uint32_t frame = 1; frame <= kFramesRun && !failed; ++frame)
            {
                if (frame == kAsked + 1) live11::SetGameEffects(false, false);
                float camera[92]{};
                unityFrame(frame, camera);
                const live_policy::SceneCamera reading = live_policy::FindSceneCamera(camera, 92, kWidth, kHeight);
                if (!reading.found) failed = "the test's own camera is not found";
                ID3D11DeviceContext* const context = scenePass.Get();
                context->UpdateSubresource(cameraBuffer.Get(), 0, nullptr, camera, 0, 0);
                ID3D11Buffer* const bound = cameraBuffer.Get();
                context->VSSetConstantBuffers(2, 1, &bound);
                recordScene(context, constantsA.Get(), kSceneDraws);
                context->OMSetRenderTargets(1, &pictureTarget, nullptr);
                context->Draw(3, 0);
                ID3D11RenderTargetView* const output = historyRtvs[frame & 1].Get();
                ID3D11ShaderResourceView* const passReads[3] = {pictureSrv.Get(), idleInput, historySrvs[(frame + 1) & 1].Get()};
                ID3D11ShaderResourceView* const none[3] = {};
                context->OMSetRenderTargets(1, &output, nullptr);
                context->PSSetShader(greenPs.Get(), nullptr, 0);
                context->PSSetShaderResources(0, 3, passReads);
                context->Draw(3, 0);
                context->PSSetShaderResources(0, 3, none);
                ComPtr<ID3D11CommandList> list;
                if (FAILED(context->FinishCommandList(FALSE, &list))) return Fail("list anti-aliasing: the list did not finish");
                immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
                immediate->ExecuteCommandList(list.Get(), FALSE);
                leaveScene();
                live11::Capture capture;
                present(capture);
                // What the pass's output holds: its green, or the picture. Reading it back also waits for the frame.
                std::vector<uint8_t> shown, picture0;
                if (!ReadBack(device.Get(), immediate.Get(), histories[frame & 1].Get(), 4, shown)
                    || !ReadBack(device.Get(), immediate.Get(), picture.Get(), 4, picture0) || shown.size() < 4)
                    return Fail("list anti-aliasing: the output did not read back");
                const bool green = shown[0] == 0 && shown[1] == 255 && shown[2] == 0;
                if (shown != picture0 && !green) failed = "the pass's output is neither its own nor the picture";
                if (capture.jittered || capture.taaKept) failed = "an offset of ours, or the pass taken for the immediate context's";
                if (!capture.taaLeftOut)
                {
                    if (!green) failed = "the pass did not run in a frame it was not left out of";
                    if (leftFrames && frame <= kAsked) failed = "the pass was back while it was to be left out";
                    if (capture.taaRecorded) ++recordedFrames;
                    else if (frame > 4) failed = "the pass in the list was not found";
                    continue;
                }
                if (green || shown != picture0) failed = "the picture did not go where the left-out pass writes";
                if (capture.taaRecorded) failed = "a pass left out was told as one that ran";
                if (frame > kAsked + 1) failed = "the pass stayed left out after the feed stopped asking";
                if (!leftFrames++) firstLeft = frame;
                if (capture.gameJitterPeriod != 8 || std::fabs(capture.gameJitterX + reading.jitterX) > 0.005f
                    || std::fabs(capture.gameJitterY + reading.jitterY) > 0.005f)
                {
                    std::printf("frame %u: offset (%.4f, %.4f) period %u, the camera had (%.4f, %.4f)\n", frame, double(capture.gameJitterX),
                        double(capture.gameJitterY), capture.gameJitterPeriod, double(reading.jitterX), double(reading.jitterY));
                    failed = "the offset told is not the one the frame was drawn with";
                }
                if (failed) std::printf("frame %u\n", frame);
            }
            char lists[640]{};
            live11::DescribeLists(lists, sizeof(lists));
            std::printf("list anti-aliasing: %s; found in %u frames, left out from frame %u, %u frames\n", lists, recordedFrames, firstLeft,
                leftFrames);
            live11::SetGameEffects(false, false);
            live11::SetCameraRead(false);
            if (failed) return Fail(failed);
            if (!leftFrames) return Fail("list anti-aliasing: the pass was never left out");
            if (firstLeft <= live_policy::RecordedTaa::kFrames || firstLeft > 130)
                return Fail("list anti-aliasing: the pass was left out too early or too late");
        }
    }

    // The observer must copy the image before the first alpha draw, and
    // withdraw it when a later clear or opaque pass replaces the display.
    live11::Detach();
    if (!live11::Attach(device.Get(),immediate.Get(),kWidth,kHeight)) return Fail("overlay attach");
    live11::SetGameEffects(false,false);
    live11::PresentedTexture(picture.Get());
    live11::EndFrame();
    {
        D3D11_BLEND_DESC desc{};
        auto& b = desc.RenderTarget[0];
        b.BlendEnable = TRUE;
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ComPtr<ID3D11BlendState> overlay;
        if (FAILED(device->CreateBlendState(&desc,&overlay))) return Fail("overlay blend");
        for (unsigned scenario = 0; scenario < 4; ++scenario) {
            immediate->ClearState();
            immediate->RSSetViewports(1,&sceneViewport);
            immediate->OMSetRenderTargets(1,&pictureTarget,nullptr);
            immediate->VSSetShader(sceneVs.Get(),nullptr,0);
            immediate->PSSetShader(scenePs.Get(),nullptr,0);
            immediate->VSSetConstantBuffers(0,1,&buffer);
            immediate->PSSetConstantBuffers(0,1,&buffer);
            immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            const float original[] = {0.5f,0.25f,0.5f,0.f};
            const float changed[] = {0.5f,0.875f,0.0625f,0.f};
            immediate->UpdateSubresource(constants.Get(),0,nullptr,original,0,0);
            immediate->Draw(3,0);
            immediate->UpdateSubresource(constants.Get(),0,nullptr,changed,0,0);
            immediate->OMSetBlendState(overlay.Get(),nullptr,~0u);
            immediate->DrawInstanced(6,1,0,0);
            immediate->Draw(6,0);
            if (scenario == 1) immediate->ClearRenderTargetView(pictureTarget,changed);
            if (scenario == 2) {
                immediate->OMSetBlendState(nullptr,nullptr,~0u);
                immediate->Draw(3,0);
            }
            immediate->OMSetRenderTargets(0,nullptr,nullptr);
            live11::Capture layer{};
            live11::PresentedTexture(scenario == 3 ? blurred.Get() : picture.Get(),&layer);
            if ((layer.beforeUi.handle != nullptr) != (scenario == 0)) return Fail("wrong overlay acceptance");
            if (!scenario) {
                std::vector<uint8_t> clean, final;
                ComPtr<ID3D11Texture2D> saved;
                if (FAILED(device1->OpenSharedResource1(layer.beforeUi.handle,IID_PPV_ARGS(&saved))) || !saved
                    || !ReadBack(device.Get(),immediate.Get(),saved.Get(),4,clean)
                    || !ReadBack(device.Get(),immediate.Get(),picture.Get(),4,final)
                    || clean.size() != kWidth*kHeight*4 || final.size() != clean.size()) return Fail("overlay shares");
                for (size_t i = 0; i < clean.size(); i += 4)
                    if (clean[i] != 64 || final[i] != 223) return Fail("overlay boundary colour");
                std::printf("DX11 before HUD: %zu pixels verified, red %u to %u\n",clean.size()/4,clean[0],final[0]);
            }
            live11::EndFrame();
        }

        // screenlayers.2: Unity binds the back buffer with a depth buffer of its own for its interface's masks. That is
        // an interface where the frame's scene was drawn into another depth target; with the scene's own, or in a frame
        // without a scene in one (a 2D game drawing straight into the back buffer), it may be the scene. A draw that
        // writes no colour, a mask's, changes nothing.
        ComPtr<ID3D11Texture2D> maskDepth;
        ComPtr<ID3D11DepthStencilView> maskDsv;
        ComPtr<ID3D11BlendState> colourless;
        b.RenderTargetWriteMask = 0;
        if (!makeTexture(kWidth,kHeight,DXGI_FORMAT_D24_UNORM_S8_UINT,D3D11_BIND_DEPTH_STENCIL,maskDepth)
            || FAILED(device->CreateDepthStencilView(maskDepth.Get(),nullptr,&maskDsv))
            || FAILED(device->CreateBlendState(&desc,&colourless))) return Fail("the interface's depth buffer");
        const auto kept = [&](ID3D11DepthStencilView* with, bool scene, bool masked) {
            immediate->ClearState();
            if (scene) {
                beginFrame();
                rectPipeline();
                immediate->OMSetRenderTargets(1,&sceneTarget,sceneDsv.Get());
                immediate->RSSetViewports(1,&sceneViewport);
                drawRect(kSceneDraws);
                leaveScene();
            }
            const float finished[] = {0.5f,0.25f,0.5f,0.f}, words[] = {0.5f,0.875f,0.0625f,0.f};
            immediate->UpdateSubresource(constants.Get(),0,nullptr,finished,0,0);
            immediate->VSSetShader(sceneVs.Get(),nullptr,0);
            immediate->PSSetShader(scenePs.Get(),nullptr,0);
            immediate->VSSetConstantBuffers(0,1,&buffer);
            immediate->PSSetConstantBuffers(0,1,&buffer);
            immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            immediate->OMSetDepthStencilState(passState.Get(),0);
            // The finished scene over the back buffer, as URP puts it there: no depth.
            immediate->OMSetRenderTargets(1,&pictureTarget,nullptr);
            immediate->RSSetViewports(1,&sceneViewport);
            immediate->Draw(3,0);
            immediate->OMSetRenderTargets(1,&pictureTarget,with);
            immediate->UpdateSubresource(constants.Get(),0,nullptr,words,0,0);
            if (masked) {
                immediate->OMSetBlendState(colourless.Get(),nullptr,~0u);
                immediate->Draw(6,0);
            }
            immediate->OMSetBlendState(overlay.Get(),nullptr,~0u);
            immediate->DrawInstanced(6,1,0,0);
            immediate->Draw(6,0);
            immediate->OMSetRenderTargets(0,nullptr,nullptr);
            live11::Capture layer{};
            live11::PresentedTexture(picture.Get(),&layer);
            live11::EndFrame();
            return layer.beforeUi;
        };
        for (unsigned frame = 0; frame < 3; ++frame) kept(nullptr,true,false);   // the scene's depth target is picked
        const struct { const char* what; ID3D11DepthStencilView* with; bool scene, masked, wanted; } bindings[] = {
            {"no depth",nullptr,true,false,true}, {"a depth buffer of its own",maskDsv.Get(),true,false,true},
            {"a mask drawn first",maskDsv.Get(),true,true,true}, {"the scene's depth buffer",sceneDsv.Get(),true,false,false},
            {"no scene in the frame",maskDsv.Get(),false,false,false}, {"no scene and no depth",nullptr,false,false,true}};
        for (const auto& now : bindings) {
            const auto saved = kept(now.with,now.scene,now.masked);
            char split[512]{};
            live11::DescribeRedirect(split,sizeof(split));
            const char* const said = std::strstr(split," before_interface=");
            std::printf("interface over the back buffer, %s: %s\n",now.what,said ? said + 1 : "not described");
            if ((saved.handle != nullptr) != now.wanted) return Fail("the picture before the interface, back buffer with a depth buffer");
            if (!said || (std::strstr(said,"=yes") != nullptr) != now.wanted)
                return Fail("DescribeRedirect: whether the picture before the interface was kept");
            if (!now.wanted || !now.with) continue;
            std::vector<uint8_t> clean;
            ComPtr<ID3D11Texture2D> opened;
            if (FAILED(device1->OpenSharedResource1(saved.handle,IID_PPV_ARGS(&opened))) || !opened
                || !ReadBack(device.Get(),immediate.Get(),opened.Get(),4,clean) || clean.size() != kWidth*kHeight*4)
                return Fail("the picture before the interface: its texture");
            for (size_t i = 0; i < clean.size(); i += 4)
                if (clean[i] != 64) return Fail("the picture before the interface holds the interface");
        }
    }

    {
        const UINT both = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> world, finished, words;
        ComPtr<ID3D11RenderTargetView> worldRtv, finishedRtv, wordsRtv;
        ComPtr<ID3D11ShaderResourceView> worldSrv, finishedSrv, wordsSrv;
        ComPtr<ID3D11PixelShader> finishPs, finishBothPs, lastPs, panelPs;
        ComPtr<ID3D11BlendState> overBlend, addBlend;
        const auto shader = [&](const char* source, size_t size, const char* entry, ComPtr<ID3D11PixelShader>& made) {
            const auto code = Compile(source,size,entry,"ps_5_0");
            return code && SUCCEEDED(device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&made));
        };
        D3D11_BLEND_DESC desc{};
        auto& b = desc.RenderTarget[0];
        b.BlendEnable = TRUE;
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&desc,&overBlend))) return Fail("offscreen interface: blend");
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_ONE;
        if (FAILED(device->CreateBlendState(&desc,&addBlend))
            || !makeTexture(kWidth,kHeight,DXGI_FORMAT_R16G16B16A16_FLOAT,both,world)
            || !makeTexture(kWidth,kHeight,DXGI_FORMAT_R8G8B8A8_UNORM,both,finished)
            || !makeTexture(kWidth,kHeight,DXGI_FORMAT_R8G8B8A8_UNORM,both,words)
            || FAILED(device->CreateRenderTargetView(world.Get(),nullptr,&worldRtv))
            || FAILED(device->CreateRenderTargetView(finished.Get(),nullptr,&finishedRtv))
            || FAILED(device->CreateRenderTargetView(words.Get(),nullptr,&wordsRtv))
            || FAILED(device->CreateShaderResourceView(world.Get(),nullptr,&worldSrv))
            || FAILED(device->CreateShaderResourceView(finished.Get(),nullptr,&finishedSrv))
            || FAILED(device->CreateShaderResourceView(words.Get(),nullptr,&wordsSrv))
            || !shader(kLastCopyShaders,sizeof(kLastCopyShaders)-1,"FinishPS",finishPs)
            || !shader(kLastCopyShaders,sizeof(kLastCopyShaders)-1,"FinishBothPS",finishBothPs)
            || !shader(kLastCopyShaders,sizeof(kLastCopyShaders)-1,"LastCopyPS",lastPs)
            || !shader(kSceneShaders,sizeof(kSceneShaders)-1,"OverlayPS",panelPs)) return Fail("offscreen interface: objects");
        enum class What { Interface, Nothing, Several, Copied, More };
        const struct { const char* name; What what; const char* said; bool kept, shows; int red; } frames[] = {
            {"the first copy",What::Interface,"=last_copy_not_followed_yet",false,true,0},
            {"an interface",What::Interface,"=yes_offscreen",true,true,191},
            {"it is hidden",What::Nothing,"=yes_nothing_over_it",true,false,191},
            {"an interface again",What::Interface,"=yes_offscreen",true,true,191},
            {"made from two pictures",What::Several,"=offscreen_other_draws",false,true,0},
            {"copied to the screen",What::Copied,"=yes_offscreen",true,true,64},
            {"and more over the screen",What::More,"=yes_offscreen",true,true,191}};
        for (const auto& frame : frames) {
            immediate->ClearState();
            const float colour[] = {0.25f,0.25f,0.5f,1.0f}, dark[] = {0.0f,0.0f,0.0f,0.0f}, geometry[] = {0.5f,0.0f,0.0f,0.0f};
            immediate->ClearRenderTargetView(worldRtv.Get(),colour);
            immediate->ClearRenderTargetView(wordsRtv.Get(),dark);
            immediate->UpdateSubresource(constants.Get(),0,nullptr,geometry,0,0);
            immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            immediate->VSSetShader(sceneVs.Get(),nullptr,0);
            immediate->VSSetConstantBuffers(0,1,&buffer);
            immediate->RSSetViewports(1,&sceneViewport);
            immediate->OMSetRenderTargets(1,finishedRtv.GetAddressOf(),nullptr);
            const bool several = frame.what == What::Several;
            immediate->PSSetShader(several ? finishBothPs.Get() : finishPs.Get(),nullptr,0);
            immediate->PSSetShaderResources(0,1,worldSrv.GetAddressOf());
            immediate->PSSetShaderResources(several ? 2 : 5,1,wordsSrv.GetAddressOf());   // at 5 it is only left bound
            immediate->Draw(3,0);
            D3D11_VIEWPORT panel{4.0f,4.0f,float(kWidth/4),float(kHeight/4),0.0f,1.0f};
            immediate->PSSetShader(panelPs.Get(),nullptr,0);
            if (frame.what != What::Nothing) {
                // One panel blended over the picture, one added to it, one opaque and in part of the window.
                immediate->RSSetViewports(1,&panel);
                immediate->OMSetBlendState(overBlend.Get(),nullptr,~0u);
                immediate->Draw(6,0);
                immediate->OMSetBlendState(addBlend.Get(),nullptr,~0u);
                immediate->Draw(9,0);
                immediate->OMSetBlendState(nullptr,nullptr,~0u);
                panel.TopLeftX += float(kWidth/2);
                immediate->RSSetViewports(1,&panel);
                immediate->Draw(6,0);
            }
            immediate->OMSetBlendState(nullptr,nullptr,~0u);
            immediate->OMSetRenderTargets(1,&pictureTarget,nullptr);
            immediate->RSSetViewports(1,&sceneViewport);
            immediate->PSSetShader(lastPs.Get(),nullptr,0);
            immediate->PSSetShaderResources(1,1,finishedSrv.GetAddressOf());
            if (frame.what == What::Copied) {
                immediate->OMSetRenderTargets(0,nullptr,nullptr);
                immediate->CopyResource(picture.Get(),finished.Get());
                immediate->OMSetRenderTargets(1,&pictureTarget,nullptr);
            } else immediate->Draw(3,0);
            ComPtr<ID3D11ShaderResourceView> read;
            ComPtr<ID3D11RenderTargetView> into;
            immediate->PSGetShaderResources(1,1,&read);
            immediate->OMGetRenderTargets(1,&into,nullptr);
            if (read.Get() != finishedSrv.Get() || into.Get() != pictureTarget) return Fail("offscreen interface: what the game had bound");
            if (frame.what == What::More) {
                panel.TopLeftY += float(kHeight/2);
                immediate->RSSetViewports(1,&panel);
                immediate->PSSetShader(panelPs.Get(),nullptr,0);
                immediate->Draw(6,0);
            }
            immediate->OMSetRenderTargets(0,nullptr,nullptr);
            live11::Capture layer{};
            live11::PresentedTexture(picture.Get(),&layer);
            char split[512]{};
            live11::DescribeRedirect(split,sizeof(split));
            live11::EndFrame();
            const char* const said = std::strstr(split," before_interface=");
            std::printf("interface in a texture of the game's own, %s: %s\n",frame.name,said ? said + 1 : "not described");
            if (!said || !std::strstr(said,frame.said) || (layer.beforeUi.handle != nullptr) != frame.kept)
                return Fail("offscreen interface: whether the picture before it was kept");
            if (!frame.kept) continue;
            std::vector<uint8_t> clean, shown;
            ComPtr<ID3D11Texture2D> opened;
            if (FAILED(device1->OpenSharedResource1(layer.beforeUi.handle,IID_PPV_ARGS(&opened))) || !opened
                || !ReadBack(device.Get(),immediate.Get(),opened.Get(),4,clean) || !ReadBack(device.Get(),immediate.Get(),picture.Get(),4,shown)
                || clean.size() != size_t(kWidth)*kHeight*4 || shown.size() != clean.size()) return Fail("offscreen interface: its texture");
            size_t over = 0;
            for (size_t i = 0; i < clean.size(); i += 4) {
                if (std::abs(int(clean[i]) - frame.red) > 1 || std::abs(int(clean[i+1]) - 64) > 1 || std::abs(int(clean[i+2]) - 128) > 1) {
                    std::printf("texel %zu is %u %u %u\n",i/4,clean[i],clean[i+1],clean[i+2]);
                    return Fail("offscreen interface: the picture before it is not what the game's last copy makes of the scene");
                }
                over += std::abs(int(clean[i+1]) - int(shown[i+1])) > 8;
            }
            if ((over != 0) != frame.shows) return Fail("offscreen interface: the screen shows it, or not");
        }
    }

    // A final scale draw with no camera callback or velocity target. Exercise
    // actual SRV substitution, restoration, stale input and a partial viewport.
    live11::Detach();
    immediate->ClearState();
    if (!live11::Attach(device.Get(),immediate.Get(),2*kWidth,2*kHeight)) return Fail("scale attach");
    {
        const auto code = Compile(kSceneShaders,sizeof(kSceneShaders)-1,"FinalPS","ps_5_0");
        const auto hud = Compile(kSceneShaders,sizeof(kSceneShaders)-1,"OverlayPS","ps_5_0");
        ComPtr<ID3D11PixelShader> finalPs, overlayPs;
        if (!hud || FAILED(device->CreatePixelShader(hud->GetBufferPointer(),hud->GetBufferSize(),nullptr,&overlayPs)))
            return Fail("native overlay shader");
        ComPtr<ID3D11Texture2D> screen, scaledInput;
        ComPtr<ID3D11RenderTargetView> screenRtv, scaledRtv;
        ComPtr<ID3D11ShaderResourceView> scaledSrv;
        if (!code || FAILED(device->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&finalPs))
            || !makeTexture(2*kWidth,2*kHeight,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_BIND_RENDER_TARGET,screen)
            || !makeTexture(2*kWidth,2*kHeight,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,scaledInput)
            || FAILED(device->CreateRenderTargetView(screen.Get(),nullptr,&screenRtv))
            || FAILED(device->CreateRenderTargetView(scaledInput.Get(),nullptr,&scaledRtv))
            || FAILED(device->CreateShaderResourceView(scaledInput.Get(),nullptr,&scaledSrv))) return Fail("scale resources");
        scaleView = scaledSrv.Get();
        receiver = {};
        receiver.scene = picture.Get();
        receiver.output = screen.Get();
        live11::SetGameEffects(false,false);
        live11::SetScaleDraw(&ReceiveScale,kWidth,kHeight);
        const float red[] = {1,0,0,1}, blue[] = {0,0,1,1}, geometry[] = {0.5f,0,0,0};
        immediate->ClearRenderTargetView(scaledRtv.Get(),red);
        immediate->UpdateSubresource(constants.Get(),0,nullptr,geometry,0,0);
        immediate->VSSetShader(sceneVs.Get(),nullptr,0);
        immediate->VSSetConstantBuffers(0,1,&buffer);
        immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        immediate->OMSetDepthStencilState(depthState.Get(),0);
        for (unsigned i = 0; i < 10; ++i) {
            const bool stale = i == 7, partial = i == 8;
            receiver.accept = i != 6;
            immediate->RSSetViewports(1,&sceneViewport);
            immediate->OMSetRenderTargets(1,stale ? &plainTarget : &pictureTarget,sceneDsv.Get());
            immediate->ClearDepthStencilView(sceneDsv.Get(),D3D11_CLEAR_DEPTH,0,0);
            immediate->PSSetShader(scenePs.Get(),nullptr,0);
            for (unsigned j = 0; j < kSceneDraws; ++j) immediate->Draw(3,0);
            immediate->OMSetRenderTargets(1,screenRtv.GetAddressOf(),nullptr);
            if (!stale) immediate->ClearRenderTargetView(pictureTarget,blue);
            D3D11_VIEWPORT viewport{0,0,float(2*kWidth),float(2*kHeight),0,1};
            if (partial) viewport.Width -= 1;
            immediate->RSSetViewports(1,&viewport);
            immediate->PSSetShader(finalPs.Get(),nullptr,0);
            immediate->PSSetShaderResources(3,1,pictureSrv.GetAddressOf());
            const unsigned beforeCalls = receiver.calls;
            immediate->Draw(3,0);
            ComPtr<ID3D11ShaderResourceView> restored;
            immediate->PSGetShaderResources(3,1,&restored);
            immediate->PSSetShaderResources(3,1,&noInput);
            // Unity draws its overlay after scene scaling. One pixel at an odd output coordinate must
            // stay exactly one pixel wide, with the upscaled scene untouched on both sides.
            if (i == 9) {
                D3D11_VIEWPORT stripe{3,0,1,float(2*kHeight),0,1};
                immediate->RSSetViewports(1,&stripe);
                immediate->PSSetShader(overlayPs.Get(),nullptr,0);
                immediate->Draw(3,0);
            }
            immediate->OMSetRenderTargets(0,nullptr,nullptr);
            live11::Capture c{};
            present(c);
            if (restored.Get() != pictureSrv.Get() || receiver.invalid) return Fail("scale read restoration");
            if (i < 5) continue;
            const bool eligible = !stale && !partial;
            std::vector<uint8_t> pixels;
            if (receiver.calls != beforeCalls + unsigned(eligible)
                || !ReadBack(device.Get(),immediate.Get(),screen.Get(),4,pixels)
                || pixels[0] != (eligible && receiver.accept ? 255 : 0))
                return Fail("final scaling draw did not preserve or replace the correct read");
            if (i == 9 && (pixels[8] != 255 || pixels[12] != 0 || pixels[13] != 255 || pixels[16] != 255))
                return Fail("post-scale HUD lost native pixel coverage");
        }
        // URP draws the scene into a native texture, overlays the HUD and
        // blits or copies that texture to the display. Exercise the observer
        // with the actual early CaptureFrame, including the later native hop.
        ComPtr<ID3D11Texture2D> native;
        ComPtr<ID3D11RenderTargetView> nativeRtv;
        ComPtr<ID3D11ShaderResourceView> nativeSrv;
        ComPtr<ID3D11PixelShader> twoPs, nativePs;
        const auto two = Compile(kSceneShaders,sizeof(kSceneShaders)-1,"TwoScenesPS","ps_5_0");
        const auto blit = Compile(kSceneShaders,sizeof(kSceneShaders)-1,"NativePS","ps_5_0");
        if (!two || !blit || FAILED(device->CreatePixelShader(two->GetBufferPointer(),two->GetBufferSize(),nullptr,&twoPs))
            || FAILED(device->CreatePixelShader(blit->GetBufferPointer(),blit->GetBufferSize(),nullptr,&nativePs))
            || !makeTexture(2*kWidth,2*kHeight,DXGI_FORMAT_R8G8B8A8_UNORM,D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,native)
            || FAILED(device->CreateRenderTargetView(native.Get(),nullptr,&nativeRtv))
            || FAILED(device->CreateShaderResourceView(native.Get(),nullptr,&nativeSrv))) return Fail("URP native target");
        D3D11_BLEND_DESC blendDesc{};
        auto& blend = blendDesc.RenderTarget[0];
        blend.BlendEnable = TRUE;
        blend.SrcBlend = blend.SrcBlendAlpha = D3D11_BLEND_ONE;
        blend.DestBlend = blend.DestBlendAlpha = D3D11_BLEND_ZERO;
        blend.BlendOp = blend.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        blend.RenderTargetWriteMask = 7;
        ComPtr<ID3D11BlendState> opaqueRgb, alphaBlend;
        if (FAILED(device->CreateBlendState(&blendDesc,&opaqueRgb))) return Fail("URP opaque RGB");
        blend.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        if (FAILED(device->CreateBlendState(&blendDesc,&alphaBlend))) return Fail("URP non-opaque");
        live11::SetScaleDraw(&ReceiveScale,kWidth,kHeight,true);
        scaleScreen = screen.Get();
        for (unsigned i = 0; i < 12; ++i) {
            const bool direct = i < 4 || i == 11;
            const bool copy = i == 7;
            const bool missing = i == 8 || i == 9;
            const bool expected = i == 1 || (i >= 6 && i <= 8) || i == 11;
            const auto calls = receiver.calls;
            receiver.output = direct ? screen.Get() : native.Get();
            immediate->RSSetViewports(1,&sceneViewport);
            immediate->OMSetRenderTargets(1,&pictureTarget,sceneDsv.Get());
            immediate->ClearDepthStencilView(sceneDsv.Get(),D3D11_CLEAR_DEPTH,0,0);
            immediate->PSSetShader(scenePs.Get(),nullptr,0);
            for (unsigned j = 0; j < kSceneDraws; ++j) immediate->Draw(3,0);
            // Same size and freshness as the scene. Only TwoScenesPS declares t5.
            immediate->OMSetRenderTargets(1,historyRtvs[0].GetAddressOf(),nullptr);
            immediate->Draw(3,0);
            D3D11_VIEWPORT full{0,0,float(2*kWidth),float(2*kHeight),0,1};
            immediate->RSSetViewports(1,&full);
            auto* dest = direct ? screenRtv.Get() : nativeRtv.Get();
            immediate->OMSetRenderTargets(1,&dest,nullptr);
            immediate->OMSetBlendState(i == 3 ? alphaBlend.Get() : opaqueRgb.Get(),nullptr,~0u);
            immediate->PSSetShader(i == 2 ? twoPs.Get() : finalPs.Get(),nullptr,0);
            immediate->PSSetShaderResources(3,1,pictureSrv.GetAddressOf());
            immediate->PSSetShaderResources(5,1,historySrvs[0].GetAddressOf());
            immediate->Draw(3,0);
            ComPtr<ID3D11ShaderResourceView> original, unused;
            immediate->PSGetShaderResources(3,1,&original);
            immediate->PSGetShaderResources(5,1,&unused);
            if (original.Get() != pictureSrv.Get() || unused.Get() != historySrvs[0].Get())
                return Fail("URP original SRV bindings");
            immediate->PSSetShaderResources(3,1,&noInput);
            immediate->PSSetShaderResources(5,1,&noInput);
            immediate->OMSetBlendState(nullptr,nullptr,~0u);
            D3D11_VIEWPORT stripe{3,0,1,float(2*kHeight),0,1};
            immediate->RSSetViewports(1,&stripe);
            immediate->PSSetShader(overlayPs.Get(),nullptr,0);
            immediate->Draw(3,0);
            immediate->OMSetRenderTargets(0,nullptr,nullptr);
            if (copy) immediate->CopyResource(screen.Get(),native.Get());
            else if (!direct && !missing) {
                immediate->RSSetViewports(1,&full);
                immediate->OMSetRenderTargets(1,screenRtv.GetAddressOf(),nullptr);
                immediate->PSSetShader(nativePs.Get(),nullptr,0);
                immediate->PSSetShaderResources(3,1,nativeSrv.GetAddressOf());
                immediate->Draw(3,0);
                immediate->PSSetShaderResources(3,1,&noInput);
                immediate->OMSetRenderTargets(0,nullptr,nullptr);
            }
            live11::Capture current{};
            live11::CaptureFrame(current);
            live11::PresentedTexture(screen.Get(),&current);
            live11::EndFrame();
            if (receiver.calls != calls + unsigned(expected) || receiver.invalid || current.scaleLost != (i == 8)) {
                std::printf("URP frame %u, calls %u/%u, invalid %d, lost %d\n",i,receiver.calls-calls,
                    unsigned(expected),int(receiver.invalid),int(current.scaleLost));
                return Fail("URP scale pass identity or display link");
            }
            std::vector<uint8_t> pixels;
            if (!missing && (!ReadBack(device.Get(),immediate.Get(),screen.Get(),4,pixels)
                || pixels[8] != (expected ? 255 : 0) || pixels[12] != 0 || pixels[13] != 255
                || pixels[16] != pixels[8])) return Fail("URP scene or native one-pixel HUD");
        }
        std::printf("URP direct, shader slots, ambiguity, blend, native blit/copy, lost display and native HUD passed\n");
        scaleScreen = nullptr;
        live11::SetScaleDraw(nullptr);
        scaleView = nullptr;
        receiver = {};
    }
    // Only sample one is covered, so reading the first sample or averaging
    // would produce the wrong answer for both depth conventions.
    live11::Detach();
    if (!live11::Attach(device.Get(), immediate.Get(), kWidth,kHeight)) return Fail("multisample attach");
    D3D11_TEXTURE2D_DESC ms{};
    ms.Width = kWidth;
    ms.Height = kHeight;
    ms.ArraySize = ms.MipLevels = 1;
    ms.SampleDesc.Count = 4;
    ms.Format = DXGI_FORMAT_D32_FLOAT;
    ms.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> msDepth;
    ComPtr<ID3D11DepthStencilView> msView;
    if (FAILED(device->CreateTexture2D(&ms,nullptr,&msDepth))
        || FAILED(device->CreateDepthStencilView(msDepth.Get(),nullptr,&msView))) return Fail("multisample depth");
    ComPtr<ID3D11DepthStencilState> standard;
    stateDesc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    if (FAILED(device->CreateDepthStencilState(&stateDesc,&standard))) return Fail("forward depth state");
    immediate->ClearState();
    immediate->CSSetConstantBuffers(0,1,&buffer);
    immediate->OMSetBlendState(nullptr,nullptr,2);
    immediate->VSSetShader(sceneVs.Get(),nullptr,0);
    immediate->VSSetConstantBuffers(0,1,&buffer);
    immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    immediate->RSSetViewports(1,&sceneViewport);
    for (UINT i = 0; i < 6; ++i) {
        const bool reversed = (i & 1) != 0;
        const float values[] = { reversed ? 0.625f : 0.375f,0,0,0 };
        immediate->UpdateSubresource(constants.Get(),0,nullptr,values,0,0);
        immediate->OMSetDepthStencilState(reversed ? depthState.Get() : standard.Get(),0);
        immediate->OMSetRenderTargets(0,nullptr,msView.Get());
        immediate->ClearDepthStencilView(msView.Get(),D3D11_CLEAR_DEPTH,reversed ? 0.f : 1.f,0);
        for (UINT j = 0; j < kSceneDraws; ++j) immediate->Draw(3,0);
        immediate->OMSetRenderTargets(0,nullptr,nullptr);
        live11::Capture capture{};
        const BoundState before = ReadState(immediate.Get());
        live11::CaptureFrame(capture);
        if (!Same(before,ReadState(immediate.Get()))) return Fail("multisample compute state");
        live11::EndFrame();
        if (i < 2) continue;
        ComPtr<ID3D11Texture2D> shared;
        std::vector<uint8_t> bytes;
        if (!capture.depthFresh || !capture.reversedKnown || capture.reversed != reversed
            || FAILED(device1->OpenSharedResource1(capture.depth.handle,IID_PPV_ARGS(&shared))) || !shared
            || !ReadBack(device.Get(),immediate.Get(),shared.Get(),sizeof(float),bytes)) return Fail("multisample share or direction");
        float actual = 0;
        std::memcpy(&actual,bytes.data()+4*((kHeight/2)*kWidth+kWidth/2),sizeof(float));
        std::printf("DX11 4x MSAA reversed=%d selected depth=%f expected=%f\n",int(reversed),actual,values[0]);
        if (actual != values[0]) return Fail("multisample nearest depth");
    }
    // temporalvectors.1: Far Cry 5's frame, as its log of 26 Dec 2026 lists it: a target of a velocity's format that is drawn,
    // SMAA's edges and the vectors out of compute passes, the vectors at half the scene's size, in eight bits and in two
    // textures that take turns, a shadowing pass that reads them beside a history of its own, and the temporal pass. The vectors taken are what that one reads, under one key, and
    // DLSS is offered its place: at the output's size; with the scene at a third of it, where the pass upscales; and there with
    // the pass writing the scene's size, as the game has it (dunia.3's run), and a draw after it that stretches its picture over
    // the screen and reads DLSS's image instead. vertical.1: last with the offset the game's camera tells, a quarter of a pixel
    // to either side, and pictures that move up and down as well, or do not: the offset DLSS is given follows the pictures. On
    // some frames that camera is not there to be read.
    {
        const auto vectorCode = Compile(kVectorShader, sizeof(kVectorShader) - 1, "VectorsCS", "cs_5_0");
        const auto shadowCode = Compile(kShadowShader, sizeof(kShadowShader) - 1, "ShadowsCS", "cs_5_0");
        const auto temporalCode = Compile(kDuniaShader, sizeof(kDuniaShader) - 1, "DuniaPS", "ps_5_0");
        const auto lightCode = Compile(kDuniaShader, sizeof(kDuniaShader) - 1, "LightPS", "ps_5_0");
        const auto stretchCode = Compile(kDuniaShader, sizeof(kDuniaShader) - 1, "StretchPS", "ps_5_0");
        ComPtr<ID3D11ComputeShader> vectorCs, shadowCs;
        ComPtr<ID3D11PixelShader> temporalPs, lightPs, stretchPs;
        ComPtr<ID3D11Texture2D> readDepth, drawn, edges, colours, vectors[2], shadows[2], pictures[2];
        ComPtr<ID3D11DepthStencilView> readDsv;
        ComPtr<ID3D11ShaderResourceView> readSrv, colourSrv, vectorSrv[2], shadowSrv[2], pictureSrvs[2];
        ComPtr<ID3D11UnorderedAccessView> edgesUav, vectorUav[2], shadowUav[2];
        ComPtr<ID3D11RenderTargetView> drawnRtv, colourRtv, pictureRtvs[2];
        ComPtr<ID3D11Buffer> vectorValues;
        const UINT both = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (!vectorCode || !temporalCode || !shadowCode || !lightCode || !stretchCode
            || FAILED(device->CreatePixelShader(stretchCode->GetBufferPointer(), stretchCode->GetBufferSize(), nullptr, &stretchPs))
            || FAILED(device->CreateComputeShader(shadowCode->GetBufferPointer(), shadowCode->GetBufferSize(), nullptr, &shadowCs))
            || FAILED(device->CreatePixelShader(lightCode->GetBufferPointer(), lightCode->GetBufferSize(), nullptr, &lightPs))
            || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, both, colours)
            || FAILED(device->CreateRenderTargetView(colours.Get(), nullptr, &colourRtv))
            || FAILED(device->CreateShaderResourceView(colours.Get(), nullptr, &colourSrv))
            || FAILED(device->CreateComputeShader(vectorCode->GetBufferPointer(), vectorCode->GetBufferSize(), nullptr, &vectorCs))
            || FAILED(device->CreatePixelShader(temporalCode->GetBufferPointer(), temporalCode->GetBufferSize(), nullptr, &temporalPs))
            || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, readDepth)
            || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R16G16_UNORM, D3D11_BIND_RENDER_TARGET, drawn)
            || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, edges)
            || FAILED(device->CreateRenderTargetView(drawn.Get(), nullptr, &drawnRtv))
            || FAILED(device->CreateUnorderedAccessView(edges.Get(), nullptr, &edgesUav))
            || FAILED(device->CreateBuffer(&bufferDesc, nullptr, &vectorValues))) return Fail("Far Cry 5's passes");
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
        dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateDepthStencilView(readDepth.Get(), &dsvDesc, &readDsv))
            || FAILED(device->CreateShaderResourceView(readDepth.Get(), &srvDesc, &readSrv))) return Fail("the depth the compute passes read");
        srvDesc.Format = DXGI_FORMAT_R8G8_UNORM;
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = DXGI_FORMAT_R8G8_UNORM;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        for (uint32_t index = 0; index < 2; ++index)
            if (!makeTexture(kWidth / 2, kHeight / 2, DXGI_FORMAT_R8G8_TYPELESS, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                    vectors[index])
                || FAILED(device->CreateUnorderedAccessView(vectors[index].Get(), &uavDesc, &vectorUav[index]))
                || FAILED(device->CreateShaderResourceView(vectors[index].Get(), &srvDesc, &vectorSrv[index]))
                || !makeTexture(kWidth / 2, kHeight / 2, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
                    shadows[index])
                || FAILED(device->CreateUnorderedAccessView(shadows[index].Get(), nullptr, &shadowUav[index]))
                || FAILED(device->CreateShaderResourceView(shadows[index].Get(), nullptr, &shadowSrv[index]))
                || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, both, pictures[index])
                || FAILED(device->CreateRenderTargetView(pictures[index].Get(), nullptr, &pictureRtvs[index]))
                || FAILED(device->CreateShaderResourceView(pictures[index].Get(), nullptr, &pictureSrvs[index])))
                return Fail("the vectors' and the pictures' textures");
        constexpr uint32_t kCameraFloats = 1984 / 4;
        ComPtr<ID3D11Buffer> cameraBuffer, movedValues, passValues;
        // The temporal pass's constants as far as the place of the frame's sample (JitterParameters, floats 20 to 22).
        D3D11_BUFFER_DESC passDesc = bufferDesc;
        passDesc.ByteWidth = 96;
        if (FAILED(device->CreateBuffer(&passDesc, nullptr, &passValues))) return Fail("the temporal pass's constants");
        D3D11_BUFFER_DESC cameraDesc{};
        cameraDesc.ByteWidth = kCameraFloats * sizeof(float);
        cameraDesc.Usage = D3D11_USAGE_DYNAMIC;
        cameraDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cameraDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&cameraDesc, nullptr, &cameraBuffer)) || FAILED(device->CreateBuffer(&bufferDesc, nullptr, &movedValues)))
            return Fail("the camera's buffer");
        // `vertical`: the picture's offset up and down as a multiple of the one to the side; kNoCamera: the pass's constants tell it.
        constexpr int kNoCamera = 2;
        // `cameraTo`: the last frame the camera is read in, the pass's constants telling where the sample is; kHoles: it is read all along
        // but for a frame now and then, and the constants tell nothing.
        constexpr uint32_t kHoles = ~0u;
        struct Case { UINT over; bool stretched; int vertical; uint32_t cameraTo = kHoles; };
        for (const Case& test : {Case{1, false, kNoCamera}, Case{3, false, kNoCamera}, Case{3, true, kNoCamera}, Case{3, true, -1}, Case{3, true, 0},
                Case{3, true, -1, 40}, Case{3, true, -1, 0}})
        {
            const bool camera = test.vertical != kNoCamera, placed = camera && test.cameraTo != kHoles;
            const uint32_t frames = camera ? 120 : 208;
            uint32_t verticalFrom = 0;
            live11::SetCameraRead(camera);
            const UINT over = test.over, written = test.stretched ? 1 : over;   // the pass's output, in scenes
            ComPtr<ID3D11Texture2D> accumulated[2], presented, image;
            ComPtr<ID3D11RenderTargetView> accumulatedRtv[2], presentedRtv, imageRtv;
            ComPtr<ID3D11ShaderResourceView> accumulatedSrv[2], accumulatedSrgb[2], imageSrv, imageSrgb;
            // Typeless, as the game's are.
            D3D11_RENDER_TARGET_VIEW_DESC colourTarget{};
            colourTarget.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            colourTarget.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            D3D11_SHADER_RESOURCE_VIEW_DESC colourRead{};
            colourRead.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            colourRead.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            colourRead.Texture2D.MipLevels = 1;
            D3D11_SHADER_RESOURCE_VIEW_DESC srgbRead = colourRead;
            srgbRead.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            if (!makeTexture(kWidth * over, kHeight * over, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, presented)
                || FAILED(device->CreateRenderTargetView(presented.Get(), nullptr, &presentedRtv))
                || !makeTexture(kWidth * over, kHeight * over, DXGI_FORMAT_R8G8B8A8_TYPELESS, both, image)
                || FAILED(device->CreateRenderTargetView(image.Get(), &colourTarget, &imageRtv))
                || FAILED(device->CreateShaderResourceView(image.Get(), &colourRead, &imageSrv))
                || FAILED(device->CreateShaderResourceView(image.Get(), &srgbRead, &imageSrgb)))
                return Fail("the back buffer and the handler's image");
            for (uint32_t index = 0; index < 2; ++index)
                if (!makeTexture(kWidth * written, kHeight * written, DXGI_FORMAT_R8G8B8A8_TYPELESS, both, accumulated[index])
                    || FAILED(device->CreateRenderTargetView(accumulated[index].Get(), &colourTarget, &accumulatedRtv[index]))
                    || FAILED(device->CreateShaderResourceView(accumulated[index].Get(), &colourRead, &accumulatedSrv[index]))
                    || FAILED(device->CreateShaderResourceView(accumulated[index].Get(), &srgbRead, &accumulatedSrgb[index])))
                    return Fail("what the temporal pass accumulates");
            const float upscaled[4] = {0.75f, 0.5f, 0.25f, 1.0f};
            immediate->ClearRenderTargetView(imageRtv.Get(), upscaled);
            duniaStretched = test.stretched;
            duniaViews[0] = imageSrv.Get();
            duniaViews[1] = imageSrgb.Get();
            bool srgbSeen = false;
            live11::Detach();
            if (!live11::Attach(device.Get(), immediate.Get(), kWidth * over, kHeight * over)) return Fail("Far Cry 5's frame: attach");
            live11::SetGameEffects(true, true);
            live11::SetMotionFamily(uint32_t(scene_feed::engine_motion::Family::eDunia));
            live11::SetTaaHandler(&ReceiveDunia);
            live11::SetTaaEvent(true, true);
            receiver = {immediate.Get()};
            duniaOver = over;
            uint64_t key = 0;
            uint32_t good = 0, accepted = 0, refused = 0, firstCall = 0;
            // The camera's offset is known once it has repeated for 160 frames.
            for (uint32_t frame = 1; frame <= frames; ++frame)
            {
                const uint32_t current = frame & 1, prior = 1 - current, sample = frame % 8;
                const uint8_t stored[2] = {uint8_t(120 + frame % 16), 102};
                const float geometry[4] = {0.625f, 0.5f, 0.25f, 0.0f}, colour[4] = {0.25f, 0.5f, 0.75f, 1.0f};
                const float edgeValues[4] = {0.9f, 0.1f, 0.0f, 0.0f};
                const float wanted[4] = {float(stored[0]) / 255.0f, float(stored[1]) / 255.0f, 0.0f, 0.0f};
                float clock[24]{};
                clock[0] = float(frame);
                clock[2] = float(kWidth * over);
                clock[3] = float(kHeight * over);
                const float side = frame & 1 ? 0.25f : -0.25f;
                if (!camera)
                {
                    clock[4] = (halton(sample + 1, 2) - 0.5f) * 0.75f / float(kWidth);
                    clock[5] = (halton(sample + 1, 3) - 0.5f) * 0.75f / float(kHeight);
                }
                if (placed)
                {
                    clock[20] = 0.5f + side;
                    clock[21] = 0.5f - side;
                    clock[22] = side > 0.0f ? 1.0f : 0.0f;
                }
                // The picture goes against the offset.
                const float moved[4] = {camera ? -side : 0.0f, camera ? -side * float(test.vertical) : 0.0f, camera ? 1.0f : 0.0f, 0.0f};
                immediate->UpdateSubresource(movedValues.Get(), 0, nullptr, moved, 0, 0);
                immediate->UpdateSubresource(constants.Get(), 0, nullptr, geometry, 0, 0);
                immediate->UpdateSubresource(passValues.Get(), 0, nullptr, clock, 0, 0);
                rectPipeline();
                ID3D11Buffer* const noCamera = nullptr;
                ID3D11Buffer* const seenCamera = camera && (placed ? frame <= test.cameraTo : !(frame >= 60 && frame % 16 == 5)) ? cameraBuffer.Get() : nullptr;
                if (camera)
                {
                    // Far Cry 5's: the view's product with a projection moved to the side alone, by rows, at float 64.
                    const double lens = 2.3, nearPlane = 0.03, farPlane = 1000.0;
                    const double a = (nearPlane + farPlane) / (nearPlane - farPlane), b = 2.0 * nearPlane * farPlane / (nearPlane - farPlane);
                    const double projection[16] = {lens * double(kHeight) / double(kWidth), 0.0, 2.0 * double(side) / double(kWidth), 0.0, 0.0, lens, 0.0, 0.0,
                        0.0, 0.0, -0.5 - 0.5 * a, -0.5 * b, 0.0, 0.0, -1.0, 0.0};
                    const double view[16] = {1.0, 0.0, 0.0, -3.0, 0.0, 1.0, 0.0, -1.5, 0.0, 0.0, 1.0, -10.0, 0.0, 0.0, 0.0, 1.0};
                    double product[16]{};
                    live_policy::Multiply4(projection, view, product);
                    float values[kCameraFloats]{};
                    for (uint32_t at = 0; at < 16; ++at) values[64 + at] = float(product[at]);
                    const live_policy::SceneCamera reading = live_policy::FindSceneCamera(values, kCameraFloats, kWidth, kHeight);
                    if (!reading.found || reading.offset != 64 || reading.columns || std::fabs(reading.jitterX + side) > 1e-3f || std::fabs(reading.jitterY) > 1e-3f)
                    {
                        std::printf("the test's camera: found %d at %u, offset (%.4f, %.4f)\n", int(reading.found), reading.offset, double(reading.jitterX),
                            double(reading.jitterY));
                        return Fail("the test's own camera is not read as the game's is");
                    }
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (FAILED(immediate->Map(cameraBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) return Fail("the camera's Map");
                    std::memcpy(mapped.pData, values, sizeof(values));
                    immediate->Unmap(cameraBuffer.Get(), 0);
                }
                immediate->VSSetConstantBuffers(2, 1, &seenCamera);
                immediate->OMSetBlendState(nullptr, nullptr, ~0u);   // the case above left a mask of one sample
                immediate->RSSetViewports(1, &sceneViewport);
                immediate->ClearDepthStencilView(readDsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
                immediate->OMSetRenderTargets(1, drawnRtv.GetAddressOf(), readDsv.Get());
                drawRect(kSceneDraws);
                immediate->OMSetRenderTargets(1, colourRtv.GetAddressOf(), readDsv.Get());
                immediate->ClearRenderTargetView(colourRtv.Get(), colour);
                drawRect(kSceneDraws);
                immediate->OMSetRenderTargets(0, nullptr, nullptr);
                ID3D11UnorderedAccessView* const noWrites = nullptr;
                immediate->CSSetShader(vectorCs.Get(), nullptr, 0);
                immediate->CSSetConstantBuffers(0, 1, vectorValues.GetAddressOf());
                immediate->CSSetShaderResources(0, 1, readSrv.GetAddressOf());
                immediate->UpdateSubresource(vectorValues.Get(), 0, nullptr, wanted, 0, 0);
                immediate->CSSetUnorderedAccessViews(0, 1, vectorUav[current].GetAddressOf(), nullptr);
                immediate->Dispatch((kWidth / 2 + 7) / 8, (kHeight / 2 + 7) / 8, 1);
                immediate->UpdateSubresource(vectorValues.Get(), 0, nullptr, edgeValues, 0, 0);
                immediate->CSSetUnorderedAccessViews(0, 1, edgesUav.GetAddressOf(), nullptr);
                immediate->Dispatch((kWidth + 7) / 8, (kHeight + 7) / 8, 1);
                immediate->CSSetUnorderedAccessViews(0, 1, &noWrites, nullptr);
                ID3D11ShaderResourceView* const shading[2] = {vectorSrv[current].Get(), shadowSrv[prior].Get()};
                ID3D11ShaderResourceView* const empty[5]{};
                immediate->CSSetShader(shadowCs.Get(), nullptr, 0);
                immediate->CSSetShaderResources(0, 2, shading);
                immediate->CSSetUnorderedAccessViews(0, 1, shadowUav[current].GetAddressOf(), nullptr);
                immediate->Dispatch((kWidth / 2 + 7) / 8, (kHeight / 2 + 7) / 8, 1);
                immediate->CSSetUnorderedAccessViews(0, 1, &noWrites, nullptr);
                immediate->CSSetShaderResources(0, 2, empty);
                // The picture, then the temporal pass over the whole output.
                ID3D11ShaderResourceView* const lit[2] = {colourSrv.Get(), shadowSrv[current].Get()};
                immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                immediate->VSSetShader(sceneVs.Get(), nullptr, 0);
                immediate->PSSetShader(lightPs.Get(), nullptr, 0);
                immediate->OMSetRenderTargets(1, pictureRtvs[current].GetAddressOf(), nullptr);
                immediate->PSSetShaderResources(0, 2, lit);
                immediate->VSSetConstantBuffers(2, 1, &noCamera);
                immediate->PSSetConstantBuffers(1, 1, movedValues.GetAddressOf());
                immediate->Draw(3, 0);
                immediate->PSSetConstantBuffers(1, 1, &noCamera);
                immediate->PSSetShaderResources(0, 2, empty);
                receiver.scene = pictures[current].Get();
                receiver.output = accumulated[current].Get();
                receiver.scaled = accumulatedRtv[current].Get();
                receiver.accept = frame % 3 != 0;
                const unsigned before = receiver.calls;
                const D3D11_VIEWPORT whole{0.0f, 0.0f, float(kWidth * over), float(kHeight * over), 0.0f, 1.0f};
                const D3D11_VIEWPORT own{0.0f, 0.0f, float(kWidth * written), float(kHeight * written), 0.0f, 1.0f};
                // The game has the pass with the picture before and without it. DLSS keeps its place through the change.
                ID3D11ShaderResourceView* const inputs[5] = {vectorSrv[current].Get(), vectorSrv[prior].Get(), pictureSrvs[current].Get(),
                    frame % 40 < 30 ? pictureSrvs[prior].Get() : nullptr, accumulatedSrv[prior].Get()};
                immediate->ClearRenderTargetView(accumulatedRtv[current].Get(), noColour);
                immediate->OMSetRenderTargets(1, accumulatedRtv[current].GetAddressOf(), nullptr);
                immediate->RSSetViewports(1, &own);
                immediate->PSSetShader(temporalPs.Get(), nullptr, 0);
                immediate->PSSetConstantBuffers(0, 1, passValues.GetAddressOf());
                immediate->PSSetShaderResources(0, 5, inputs);
                immediate->Draw(3, 0);
                immediate->PSSetShaderResources(0, 5, empty);
                immediate->OMSetRenderTargets(0, nullptr, nullptr);
                const bool srgb = frame >= 190;   // the game reads its picture in another format from here on
                if (test.stretched)
                {
                    ID3D11ShaderResourceView* const reads = srgb ? accumulatedSrgb[current].Get() : accumulatedSrv[current].Get();
                    immediate->OMSetRenderTargets(1, presentedRtv.GetAddressOf(), nullptr);
                    immediate->RSSetViewports(1, &whole);
                    immediate->PSSetShader(stretchPs.Get(), nullptr, 0);
                    immediate->PSSetShaderResources(0, 1, &reads);
                    immediate->Draw(3, 0);
                    ComPtr<ID3D11ShaderResourceView> bound;
                    immediate->PSGetShaderResources(0, 1, &bound);
                    if (bound.Get() != reads) return Fail("the stretching draw's own picture was not put back");
                    immediate->PSSetShaderResources(0, 1, empty);
                    immediate->OMSetRenderTargets(0, nullptr, nullptr);
                }
                else immediate->CopyResource(presented.Get(), accumulated[current].Get());
                live11::Capture capture{};
                live11::CaptureFrame(capture);
                live11::PresentedTexture(presented.Get(), &capture);
                live11::EndFrame();
                immediate->Flush();
                const bool called = receiver.calls != before, replaced = called && receiver.accept;
                if (called && !firstCall) firstCall = frame;
                if (called) replaced ? ++accepted : ++refused;
                const float wantX = camera ? side : clock[4] * float(kWidth);
                float wantY = camera ? 0.0f : clock[5] * float(kHeight);
                if (camera && test.vertical && replaced && !verticalFrom && std::fabs(capture.gameJitterY) > 1e-3f) verticalFrom = frame;
                if (verticalFrom) wantY = side * float(test.vertical);
                if (receiver.invalid || receiver.calls > before + 1 || replaced != capture.taaLeftOut || (firstCall && !called)
                    || (replaced && (std::fabs(capture.gameJitterX - wantX) > 1e-3f || std::fabs(capture.gameJitterY - wantY) > 1e-3f)))
                {
                    std::printf("Dunia, output %ux the scene, frame %u: calls %u->%u invalid %d applied %d offset (%.4f, %.4f)\n", over, frame,
                        before, receiver.calls, int(receiver.invalid), int(capture.taaLeftOut), double(capture.gameJitterX),
                        double(capture.gameJitterY));
                    return Fail("Far Cry 5's temporal pass was not offered as it is, or not on every frame");
                }
                if (frame < 24) continue;   // the pickers have settled
                const live11::Capture& seen = called ? duniaCapture : capture;
                ComPtr<ID3D11Texture2D> shared;
                std::vector<uint8_t> bytes;
                if (!seen.velocityFresh || !capture.velocityFresh || seen.velocityFormat != DXGI_FORMAT_R8G8_UNORM
                    || seen.velocity.width != kWidth / 2 || seen.velocity.height != kHeight / 2
                    || FAILED(device1->OpenSharedResource1(seen.velocity.handle, IID_PPV_ARGS(&shared))) || !shared
                    || !ReadBack(device.Get(), immediate.Get(), shared.Get(), 2, bytes))
                {
                    std::printf("Dunia, output %ux the scene, frame %u: fresh=%d/%d format=%u %ux%u candidates=%u\n", over, frame,
                        int(seen.velocityFresh), int(capture.velocityFresh), unsigned(seen.velocityFormat), seen.velocity.width,
                        seen.velocity.height, seen.velocityCandidates);
                    return Fail("no vectors from the frame Far Cry 5's temporal pass read");
                }
                const uint8_t* const texel = bytes.data() + 2 * (size_t(kHeight / 4) * (kWidth / 2) + kWidth / 4);
                if (texel[0] != stored[0] || texel[1] != stored[1] || (key && key != seen.velocityKey))
                {
                    std::printf("Dunia, output %ux the scene, frame %u: (%u, %u) wanted (%u, %u), key %llu was %llu\n", over, frame, texel[0],
                        texel[1], stored[0], stored[1], static_cast<unsigned long long>(seen.velocityKey), static_cast<unsigned long long>(key));
                    return Fail("the vectors are not this frame's, or changed their identity");
                }
                key = seen.velocityKey;
                ++good;
                if (called)
                {
                    // The first frame in another format shows the game's picture, and tells which one the image has to have.
                    const bool shows = replaced && !(test.stretched && srgb && !srgbSeen);
                    srgbSeen = srgbSeen || (replaced && srgb);
                    std::vector<uint8_t> shown;
                    if (!ReadBack(device.Get(), immediate.Get(), presented.Get(), 4, shown) || shown.size() < 4
                        || shown[3] != (shows ? 255 : 64) || shown.back() != shown[3] || (test.stretched && live11::StretchShown() != shows))
                    {
                        std::printf("Dunia, output %ux the scene, stretched %d, frame %u: alpha %u, shown %d wanted %d\n", over, int(test.stretched),
                            frame, shown.empty() ? 0u : unsigned(shown[3]), int(live11::StretchShown()), int(shows));
                        return Fail("the screen does not hold DLSS's image where it was taken, or the game's where it was not");
                    }
                }
            }
            std::printf("Dunia, output %ux the scene%s: the vectors on %u frames, the pass offered from frame %u on, %u taken, %u left to the game\n",
                over, test.stretched ? ", stretched by a draw after the pass" : "", good, firstCall, accepted, refused);
            if (accepted < 10 || refused < 5) return Fail("DLSS was not offered the place of Far Cry 5's temporal pass");
            if (camera) std::printf("Dunia, a picture that moves %d times its offset up and down, the camera read %s: DLSS is told so from frame %u on\n", test.vertical,
                !placed ? "with holes" : test.cameraTo ? "for 40 frames" : "never", verticalFrom);
            if (placed && firstCall > 16) return Fail("the pass's own constants did not tell the offset");
            if (camera && test.vertical && (!verticalFrom || verticalFrom > 60)) return Fail("the picture's movement up and down was not seen");
        }
        live11::SetTaaEvent(false);
        live11::SetTaaHandler(nullptr);
        live11::SetMotionFamily(0);
        live11::SetGameEffects(false, false);
        live11::SetCameraRead(false);
        receiver = {};
        duniaViews[0] = duniaViews[1] = nullptr;
        immediate->ClearState();
    }
    // skyrim.2: Skyrim's frame. Its anti-aliasing reads one picture and writes two targets. At the full size the first is the
    // screen (its log of 26 Dec 2026). Below it (its code) that is a target of the screen's size with the picture in its corner,
    // and a draw of its own stretches the corner over the screen. DLSS is offered both; the second time the game's two draws
    // run as they are and DLSS's image goes over the last one's.
    {
        const auto resolveCode = Compile(kSkyrimShader, sizeof(kSkyrimShader) - 1, "ResolvePS", "ps_5_0");
        const auto upsampleCode = Compile(kSkyrimShader, sizeof(kSkyrimShader) - 1, "UpsamplePS", "ps_5_0");
        ComPtr<ID3D11PixelShader> resolvePs, upsamplePs;
        ComPtr<ID3D11Texture2D> drawnPicture, cornerPicture, screen, given, kept[2];
        ComPtr<ID3D11RenderTargetView> drawnRtv, cornerRtv, screenRtv, givenRtv, keptRtv[2];
        ComPtr<ID3D11ShaderResourceView> drawnSrv, cornerSrv, givenSrv, keptSrv[2];
        ComPtr<ID3D11Buffer> scaleValues;
        const UINT both = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        const auto target = [&](ComPtr<ID3D11Texture2D>& texture, ComPtr<ID3D11RenderTargetView>& rtv, ComPtr<ID3D11ShaderResourceView>* srv) {
            return makeTexture(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, srv ? both : UINT(D3D11_BIND_RENDER_TARGET), texture)
                && SUCCEEDED(device->CreateRenderTargetView(texture.Get(), nullptr, &rtv))
                && (!srv || SUCCEEDED(device->CreateShaderResourceView(texture.Get(), nullptr, srv->ReleaseAndGetAddressOf())));
        };
        if (!resolveCode || !upsampleCode
            || FAILED(device->CreatePixelShader(resolveCode->GetBufferPointer(), resolveCode->GetBufferSize(), nullptr, &resolvePs))
            || FAILED(device->CreatePixelShader(upsampleCode->GetBufferPointer(), upsampleCode->GetBufferSize(), nullptr, &upsamplePs))
            || FAILED(device->CreateBuffer(&bufferDesc, nullptr, &scaleValues)) || !target(drawnPicture, drawnRtv, &drawnSrv)
            || !target(cornerPicture, cornerRtv, &cornerSrv) || !target(screen, screenRtv, nullptr) || !target(given, givenRtv, &givenSrv)
            || !target(kept[0], keptRtv[0], &keptSrv[0]) || !target(kept[1], keptRtv[1], &keptSrv[1])) return Fail("Skyrim's passes");
        const float upscaled[4] = {0.75f, 0.5f, 0.25f, 1.0f};
        immediate->ClearRenderTargetView(givenRtv.Get(), upscaled);
        immediate->ClearRenderTargetView(keptRtv[0].Get(), noColour);
        immediate->ClearRenderTargetView(keptRtv[1].Get(), noColour);
        live11::Detach();
        if (!live11::Attach(device.Get(), immediate.Get(), kWidth, kHeight)) return Fail("Skyrim's frame: attach");
        live11::SetGameEffects(true, true);
        live11::SetMotionFamily(uint32_t(scene_feed::engine_motion::Family::eCreation));
        live11::SetTaaHandler(&ReceiveSkyrim);
        live11::SetTaaEvent(true, true);
        live11::SetCameraOffset(&SkyrimOffset);
        receiver = {immediate.Get()};
        skyrimView = givenSrv.Get();
        struct Phase { UINT over; bool offered; };
        uint32_t frame = 0, firstCall = 0;
        for (const Phase& phase : {Phase{1, true}, Phase{2, true}, Phase{1, true}, Phase{2, false}})
        {
            uint32_t accepted = 0, refused = 0;
            live11::SetCornerPass(phase.offered);
            skyrimOver = phase.over;
            const bool corner = phase.over > 1;
            for (uint32_t step = 0; step < 48; ++step)
            {
                ++frame;
                const uint32_t current = frame & 1, prior = 1 - current;
                skyrimSample = 1 + frame % 8;
                const float geometry[4] = {0.625f, 0.5f, 0.25f, 0.0f}, colour[4] = {0.25f, 0.5f, 0.75f, 1.0f};
                const float part[4] = {1.0f / float(phase.over), 1.0f / float(phase.over), 0.0f, 0.0f};
                const D3D11_VIEWPORT whole{0.0f, 0.0f, float(kWidth), float(kHeight), 0.0f, 1.0f};
                const D3D11_VIEWPORT own{0.0f, 0.0f, float(kWidth / phase.over), float(kHeight / phase.over), 0.0f, 1.0f};
                ID3D11ShaderResourceView* const empty[3]{};
                immediate->UpdateSubresource(constants.Get(), 0, nullptr, geometry, 0, 0);
                immediate->UpdateSubresource(scaleValues.Get(), 0, nullptr, part, 0, 0);
                rectPipeline();
                immediate->OMSetBlendState(nullptr, nullptr, ~0u);
                immediate->RSSetViewports(1, &own);
                immediate->ClearDepthStencilView(sceneDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
                immediate->ClearRenderTargetView(velocityRtv.Get(), noColour);
                immediate->ClearRenderTargetView(drawnRtv.Get(), colour);
                immediate->OMSetRenderTargets(1, velocityRtv.GetAddressOf(), sceneDsv.Get());
                drawRect(kSceneDraws);
                immediate->OMSetRenderTargets(1, drawnRtv.GetAddressOf(), sceneDsv.Get());
                drawRect(kSceneDraws);
                // The anti-aliasing: the screen or the corner first, what is kept for the next frame second.
                ID3D11RenderTargetView* const outputs[2] = {corner ? cornerRtv.Get() : screenRtv.Get(), keptRtv[current].Get()};
                ID3D11ShaderResourceView* const inputs[3] = {drawnSrv.Get(), keptSrv[prior].Get(), velocitySrv.Get()};
                receiver.scene = drawnPicture.Get();
                receiver.output = corner ? cornerPicture.Get() : screen.Get();
                receiver.scaled = screenRtv.Get();
                receiver.accept = frame % 3 != 0;
                const unsigned before = receiver.calls;
                immediate->ClearRenderTargetView(screenRtv.Get(), noColour);
                immediate->OMSetRenderTargets(2, outputs, nullptr);
                immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                immediate->VSSetShader(sceneVs.Get(), nullptr, 0);
                immediate->PSSetShader(resolvePs.Get(), nullptr, 0);
                immediate->PSSetConstantBuffers(0, 1, scaleValues.GetAddressOf());
                immediate->PSSetShaderResources(0, 3, inputs);
                immediate->Draw(3, 0);
                immediate->PSSetShaderResources(0, 3, empty);
                immediate->OMSetRenderTargets(0, nullptr, nullptr);
                if (corner)
                {
                    immediate->OMSetRenderTargets(1, screenRtv.GetAddressOf(), nullptr);
                    immediate->RSSetViewports(1, &whole);
                    immediate->PSSetShader(upsamplePs.Get(), nullptr, 0);
                    immediate->PSSetShaderResources(0, 1, cornerSrv.GetAddressOf());
                    immediate->Draw(3, 0);
                    ComPtr<ID3D11ShaderResourceView> bound;
                    immediate->PSGetShaderResources(0, 1, &bound);
                    if (bound.Get() != cornerSrv.Get()) return Fail("Skyrim's stretching draw did not keep its own picture");
                    immediate->PSSetShaderResources(0, 1, empty);
                    immediate->OMSetRenderTargets(0, nullptr, nullptr);
                }
                live11::Capture capture{};
                live11::CaptureFrame(capture);
                live11::PresentedTexture(screen.Get(), &capture);
                live11::EndFrame();
                immediate->Flush();
                const bool called = receiver.calls != before, replaced = called && receiver.accept;
                if (called && !firstCall) firstCall = frame;
                if (called) replaced ? ++accepted : ++refused;
                const float wantX = -(SkyrimHalton(skyrimSample, 2) - 0.5f) / float(phase.over);
                const float wantY = (SkyrimHalton(skyrimSample, 3) - 0.5f) / float(phase.over);
                const int wanted = replaced ? 255 : corner ? 128 : 64;
                std::vector<uint8_t> shown;
                if (receiver.invalid || receiver.calls > before + 1 || called != (firstCall && phase.offered) || replaced != capture.taaLeftOut
                    || (replaced && (std::fabs(capture.gameJitterX - wantX) > 1e-3f || std::fabs(capture.gameJitterY - wantY) > 1e-3f))
                    || (corner && live11::StretchShown() != replaced)
                    || !ReadBack(device.Get(), immediate.Get(), screen.Get(), 4, shown) || shown.size() < 4
                    || std::abs(int(shown[3]) - wanted) > 1 || shown.back() != shown[3])
                {
                    std::printf("Skyrim, scene 1/%u, frame %u: calls %u->%u invalid %d applied %d offset (%.4f, %.4f) wanted (%.4f, %.4f), "
                        "shown %d, alpha %u wanted %d\n", phase.over, frame, before, receiver.calls, int(receiver.invalid), int(capture.taaLeftOut),
                        double(capture.gameJitterX), double(capture.gameJitterY), double(wantX), double(wantY), int(live11::StretchShown()),
                        shown.size() < 4 ? 0u : unsigned(shown[3]), wanted);
                    return Fail("Skyrim's anti-aliasing was not offered as it is, or the screen holds the wrong picture");
                }
            }
            std::printf("Skyrim, scene 1/%u of the screen%s: %u taken, %u left to the game\n", phase.over, phase.offered ? "" : ", not offered",
                accepted, refused);
            if (phase.offered ? accepted < 10 || refused < 5 : accepted || refused) return Fail("DLSS was not offered the place of Skyrim's anti-aliasing");
        }
        if (!firstCall || firstCall > 24) return Fail("Skyrim's anti-aliasing was not known soon enough");
        live11::SetTaaEvent(false);
        live11::SetTaaHandler(nullptr);
        live11::SetCameraOffset(nullptr);
        live11::SetCornerPass(false);
        live11::SetMotionFamily(0);
        live11::SetGameEffects(false, false);
        receiver = {};
        skyrimView = nullptr;
        immediate->ClearState();
    }
    // respawn.1, tsaamask.1: Titanfall 2's frame, at the full size, with the scene in a corner of its targets, and back. The game's own
    // pass runs every time, for its mask and its depth; DLSS's image goes over its picture, before anything reads that. The
    // depth DLSS gets is the scene's, not the one the pass enlarges into the same texture. Every fifth frame most of its draws run
    // through the whole target, as in the game's gauntlet: the pass's own constants say how much the scene fills (partsize.1).
    // Last, with constants that give no size: such a pass is left to the game.
    {
        const auto tsaaCode = Compile(kRespawnShader, sizeof(kRespawnShader) - 1, "TsaaPS", "ps_5_0");
        const auto upscaleCode = Compile(kRespawnShader, sizeof(kRespawnShader) - 1, "TsaaUpscalePS", "ps_5_0");
        const auto postCode = Compile(kRespawnShader, sizeof(kRespawnShader) - 1, "PostPS", "ps_5_0");
        ComPtr<ID3D11PixelShader> tsaaPs, upscalePs, postPs;
        ComPtr<ID3D11Texture2D> picture, mask, vectors, resolved[2], resolvedMask[2], depth, depthCopy, screen, given;
        ComPtr<ID3D11RenderTargetView> pictureRtv, maskRtv, vectorsRtv, resolvedRtv[2], resolvedMaskRtv[2], screenRtv, givenRtv;
        ComPtr<ID3D11ShaderResourceView> pictureSrv, maskSrv, vectorsSrv, resolvedSrv[2], resolvedMaskSrv[2], depthSrv, depthCopySrv, screenSrv, givenSrv;
        ComPtr<ID3D11DepthStencilView> depthDsv;
        ComPtr<ID3D11DepthStencilState> always;
        ComPtr<ID3D11Buffer> passValues;
        const auto target = [&](DXGI_FORMAT family, DXGI_FORMAT view, ComPtr<ID3D11Texture2D>& texture, ComPtr<ID3D11RenderTargetView>& rtv,
                                ComPtr<ID3D11ShaderResourceView>& srv) {
            const CD3D11_RENDER_TARGET_VIEW_DESC drawn(D3D11_RTV_DIMENSION_TEXTURE2D, view);
            const CD3D11_SHADER_RESOURCE_VIEW_DESC read(D3D11_SRV_DIMENSION_TEXTURE2D, view, 0, 1);
            return makeTexture(kWidth, kHeight, family, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, texture)
                && SUCCEEDED(device->CreateRenderTargetView(texture.Get(), &drawn, rtv.ReleaseAndGetAddressOf()))
                && SUCCEEDED(device->CreateShaderResourceView(texture.Get(), &read, srv.ReleaseAndGetAddressOf()));
        };
        const auto colour = [&](ComPtr<ID3D11Texture2D>& texture, ComPtr<ID3D11RenderTargetView>& rtv, ComPtr<ID3D11ShaderResourceView>& srv) {
            return target(DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT, texture, rtv, srv);
        };
        const auto eight = [&](ComPtr<ID3D11Texture2D>& texture, ComPtr<ID3D11RenderTargetView>& rtv, ComPtr<ID3D11ShaderResourceView>& srv) {
            return target(DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, texture, rtv, srv);
        };
        const CD3D11_DEPTH_STENCIL_VIEW_DESC depthDrawn(D3D11_DSV_DIMENSION_TEXTURE2D, DXGI_FORMAT_D24_UNORM_S8_UINT);
        const CD3D11_SHADER_RESOURCE_VIEW_DESC depthRead(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, 0, 1);
        D3D11_DEPTH_STENCIL_DESC alwaysDesc{};
        alwaysDesc.DepthEnable = TRUE;
        alwaysDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        alwaysDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
        D3D11_BUFFER_DESC passDesc{};
        passDesc.ByteWidth = 64;
        passDesc.Usage = D3D11_USAGE_DYNAMIC;
        passDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        passDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (!tsaaCode || !upscaleCode || !postCode
            || FAILED(device->CreatePixelShader(tsaaCode->GetBufferPointer(), tsaaCode->GetBufferSize(), nullptr, &tsaaPs))
            || FAILED(device->CreatePixelShader(upscaleCode->GetBufferPointer(), upscaleCode->GetBufferSize(), nullptr, &upscalePs))
            || FAILED(device->CreatePixelShader(postCode->GetBufferPointer(), postCode->GetBufferSize(), nullptr, &postPs))
            || FAILED(device->CreateDepthStencilState(&alwaysDesc, &always)) || FAILED(device->CreateBuffer(&passDesc, nullptr, &passValues))
            || !colour(picture, pictureRtv, pictureSrv) || !eight(mask, maskRtv, maskSrv)
            || !target(DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, vectors, vectorsRtv, vectorsSrv)
            || !colour(resolved[0], resolvedRtv[0], resolvedSrv[0]) || !colour(resolved[1], resolvedRtv[1], resolvedSrv[1])
            || !eight(resolvedMask[0], resolvedMaskRtv[0], resolvedMaskSrv[0]) || !eight(resolvedMask[1], resolvedMaskRtv[1], resolvedMaskSrv[1])
            || !target(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, screen, screenRtv, screenSrv)
            || !target(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, given, givenRtv, givenSrv)
            || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, depth)
            || !makeTexture(kWidth, kHeight, DXGI_FORMAT_R24G8_TYPELESS, D3D11_BIND_SHADER_RESOURCE, depthCopy)
            || FAILED(device->CreateDepthStencilView(depth.Get(), &depthDrawn, &depthDsv))
            || FAILED(device->CreateShaderResourceView(depth.Get(), &depthRead, &depthSrv))
            || FAILED(device->CreateShaderResourceView(depthCopy.Get(), &depthRead, &depthCopySrv))) return Fail("Titanfall 2's passes");
        const float upscaled[4] = {0.75f, 0.5f, 0.25f, 1.0f};
        immediate->ClearRenderTargetView(givenRtv.Get(), upscaled);
        for (UINT at = 0; at < 2; ++at)
        {
            immediate->ClearRenderTargetView(resolvedRtv[at].Get(), noColour);
            immediate->ClearRenderTargetView(resolvedMaskRtv[at].Get(), noColour);
        }
        live11::Detach();
        if (!live11::Attach(device.Get(), immediate.Get(), kWidth, kHeight)) return Fail("Titanfall 2's frame: attach");
        live11::SetGameEffects(true, true);
        live11::SetMotionFamily(uint32_t(scene_feed::engine_motion::Family::eRespawn));
        live11::SetTaaHandler(&ReceiveRespawn);
        live11::SetTaaEvent(true, true);
        receiver = {immediate.Get()};
        respawnView = givenSrv.Get();
        struct Phase { UINT over; bool known; };
        uint32_t frame = 0;
        for (const Phase& phase : {Phase{1, true}, Phase{2, true}, Phase{4, true}, Phase{1, true}, Phase{2, false}})
        {
            uint32_t accepted = 0, refused = 0, first = 0;
            respawnOver = phase.over;
            const bool corner = phase.over > 1;
            const float partWidth = float(kWidth / phase.over), partHeight = float(kHeight / phase.over);
            for (uint32_t step = 0; step < 48; ++step)
            {
                ++frame;
                const uint32_t current = frame & 1, prior = 1 - current;
                const float depthValue = 0.5f + 0.0625f * float(frame % 4);
                const float geometry[4] = {depthValue, 0.5f, 0.25f, 0.0f}, colourNow[4] = {0.25f, 0.5f, 0.75f, 1.0f};
                const D3D11_VIEWPORT whole{0.0f, 0.0f, float(kWidth), float(kHeight), 0.0f, 1.0f};
                const D3D11_VIEWPORT part{0.0f, 0.0f, partWidth, partHeight, 0.0f, 1.0f};
                ID3D11ShaderResourceView* const empty[6]{};
                // Half a pixel at most each way, of the game's 64 (a Halton sequence): in shares of the scene's part.
                const float pixelsX = SkyrimHalton(1 + frame % 64, 2) - 0.5f, pixelsY = 0.5f - SkyrimHalton(1 + frame % 64, 3);
                float values[16]{};
                values[0] = pixelsX / partWidth;
                values[1] = pixelsY / partHeight;
                values[2] = 0.1f;
                values[14] = ((phase.known ? partWidth : partWidth * 0.75f) - 0.5f) / float(kWidth);
                values[15] = ((phase.known ? partHeight : partHeight * 0.5f) - 0.5f) / float(kHeight);    // of no shape of the screen's
                immediate->UpdateSubresource(constants.Get(), 0, nullptr, geometry, 0, 0);
                rectPipeline();
                immediate->OMSetBlendState(nullptr, nullptr, ~0u);
                immediate->RSSetViewports(1, &part);
                immediate->ClearDepthStencilView(depthDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
                immediate->ClearRenderTargetView(vectorsRtv.Get(), noColour);
                immediate->ClearRenderTargetView(pictureRtv.Get(), colourNow);
                immediate->OMSetRenderTargets(1, vectorsRtv.GetAddressOf(), depthDsv.Get());
                drawRect(kSceneDraws);
                ID3D11RenderTargetView* const lit[2] = {pictureRtv.Get(), maskRtv.Get()};
                immediate->OMSetRenderTargets(2, lit, depthDsv.Get());
                drawRect(kSceneDraws);
                if (frame % 5 == 0)
                {
                    // Into the depth and the vectors alone: at a quarter of the size the rectangle reaches the part's last pixel,
                    // which is looked at below.
                    immediate->OMSetRenderTargets(1, vectorsRtv.GetAddressOf(), depthDsv.Get());
                    immediate->RSSetViewports(1, &whole);
                    drawRect(kSceneDraws * 4);
                }
                immediate->OMSetRenderTargets(0, nullptr, nullptr);
                if (corner) immediate->CopyResource(depthCopy.Get(), depth.Get());
                // The anti-aliasing, its constants written right before it. Below the full size its depth goes where the scene's is.
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (FAILED(immediate->Map(passValues.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return Fail("Titanfall 2's constants");
                std::memcpy(mapped.pData, values, sizeof(values));
                immediate->Unmap(passValues.Get(), 0);
                ID3D11RenderTargetView* const outputs[2] = {resolvedRtv[current].Get(), resolvedMaskRtv[current].Get()};
                ID3D11ShaderResourceView* const inputs[6] = {pictureSrv.Get(), resolvedSrv[prior].Get(), maskSrv.Get(), resolvedMaskSrv[prior].Get(),
                    vectorsSrv.Get(), corner ? depthCopySrv.Get() : depthSrv.Get()};
                receiver.scene = picture.Get();
                receiver.output = resolved[current].Get();
                receiver.accept = frame % 3 != 0;
                const unsigned before = receiver.calls;
                immediate->RSSetViewports(1, &whole);
                immediate->OMSetDepthStencilState(corner ? always.Get() : nullptr, 0);
                immediate->OMSetRenderTargets(2, outputs, corner ? depthDsv.Get() : nullptr);
                immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                immediate->VSSetShader(sceneVs.Get(), nullptr, 0);
                immediate->PSSetShader(corner ? upscalePs.Get() : tsaaPs.Get(), nullptr, 0);
                immediate->PSSetConstantBuffers(1, 1, passValues.GetAddressOf());
                immediate->PSSetShaderResources(0, 6, inputs);
                immediate->Draw(3, 0);
                immediate->PSSetShaderResources(0, 6, empty);
                // What the rest of the frame does with both of its pictures.
                ID3D11ShaderResourceView* const after[3] = {resolvedSrv[current].Get(), nullptr, resolvedMaskSrv[current].Get()};
                immediate->OMSetDepthStencilState(nullptr, 0);
                immediate->OMSetRenderTargets(1, screenRtv.GetAddressOf(), nullptr);
                immediate->PSSetShader(postPs.Get(), nullptr, 0);
                immediate->PSSetShaderResources(0, 3, after);
                immediate->Draw(3, 0);
                immediate->PSSetShaderResources(0, 3, empty);
                immediate->OMSetRenderTargets(0, nullptr, nullptr);
                live11::Capture capture{};
                live11::CaptureFrame(capture);
                live11::PresentedTexture(screen.Get(), &capture);
                live11::EndFrame();
                immediate->Flush();
                const bool called = receiver.calls != before, replaced = called && receiver.accept;
                if (called && !first) first = step + 1;
                if (called) replaced ? ++accepted : ++refused;
                std::vector<uint8_t> shown, kept;
                if (receiver.invalid || receiver.calls > before + 1 || (called && !phase.known) || (first && !called) || replaced != capture.taaLeftOut
                    || (replaced && (std::fabs(capture.gameJitterX - pixelsX) > 1e-3f || std::fabs(capture.gameJitterY - pixelsY) > 1e-3f))
                    || (called && (respawnCapture.vectorOffsetX != values[0] || respawnCapture.vectorOffsetY != values[1]))
                    || (called && live11::StretchShown() != replaced)
                    || !ReadBack(device.Get(), immediate.Get(), screen.Get(), 4, shown) || shown.size() < 4
                    || std::abs(int(shown[0]) - (replaced ? 191 : 64)) > 1 || std::abs(int(shown[shown.size() - 4]) - (replaced ? 191 : 64)) > 1
                    || std::abs(int(shown[3]) - 128) > 1)
                {
                    std::printf("Titanfall 2, scene 1/%u, step %u: calls %u->%u invalid %d applied %d offset (%.4f, %.4f) wanted (%.4f, %.4f), vectors "
                        "(%g, %g) wanted (%g, %g), shown %d, picture %u and %u at the end, mask %u\n", phase.over, step, before, receiver.calls, int(receiver.invalid),
                        int(capture.taaLeftOut), double(capture.gameJitterX), double(capture.gameJitterY), double(pixelsX), double(pixelsY),
                        double(respawnCapture.vectorOffsetX), double(respawnCapture.vectorOffsetY), double(values[0]), double(values[1]),
                        int(live11::StretchShown()), shown.size() < 4 ? 0u : unsigned(shown[0]), shown.size() < 4 ? 0u : unsigned(shown[shown.size() - 4]),
                        shown.size() < 4 ? 0u : unsigned(shown[3]));
                    return Fail("Titanfall 2's anti-aliasing was not offered as it is, or its picture or its mask is the wrong one");
                }
                if (!called) continue;
                // The depth DLSS is given: the scene's part of it, from before the pass. The game's own is the pass's afterwards.
                ComPtr<ID3D11Texture2D> shared;
                const auto depthAt = [&](uint32_t x, uint32_t y) {
                    float value = -1.0f;
                    const size_t at = (size_t(y) * respawnCapture.depth.width + x) * sizeof(value);
                    if (at + sizeof(value) <= kept.size()) std::memcpy(&value, kept.data() + at, sizeof(value));
                    return value;
                };
                if (!respawnCapture.velocityFresh || respawnCapture.velocity.width != kWidth / phase.over || respawnCapture.velocity.height != kHeight / phase.over)
                {
                    std::printf("Titanfall 2, scene 1/%u, step %u: vectors fresh=%d %ux%u\n", phase.over, step, int(respawnCapture.velocityFresh),
                        respawnCapture.velocity.width, respawnCapture.velocity.height);
                    return Fail("the vectors are not cut to the part of the picture Titanfall 2's scene fills");
                }
                if (!respawnCapture.depthFresh || respawnCapture.depth.width != kWidth / phase.over || respawnCapture.depth.height != kHeight / phase.over
                    || FAILED(device1->OpenSharedResource1(respawnCapture.depth.handle, IID_PPV_ARGS(&shared))) || !shared
                    || !ReadBack(device.Get(), immediate.Get(), shared.Get(), sizeof(float), kept)
                    || std::fabs(depthAt(150 / phase.over, 100 / phase.over) - depthValue) > kDepthTolerance || std::fabs(depthAt(1, 1)) > kDepthTolerance)
                {
                    std::printf("Titanfall 2, scene 1/%u, step %u: depth fresh=%d %ux%u, %.4f wanted %.4f, beside it %.4f\n", phase.over, step,
                        int(respawnCapture.depthFresh), respawnCapture.depth.width, respawnCapture.depth.height,
                        double(depthAt(150 / phase.over, 100 / phase.over)), double(depthValue), double(depthAt(1, 1)));
                    return Fail("the depth is not the scene's from before Titanfall 2's anti-aliasing");
                }
                uint32_t stored = 0;
                if (!ReadBack(device.Get(), immediate.Get(), depth.Get(), 4, kept)) return Fail("Titanfall 2's own depth");
                std::memcpy(&stored, kept.data(), sizeof(stored));
                if (corner && std::fabs(double(stored & 0xFFFFFFu) / 16777215.0 - 0.9) > 1e-4) return Fail("the game's pass did not enlarge its depth");
            }
            std::printf("Titanfall 2, scene 1/%u of the screen%s: offered from step %u on, %u taken, %u left to the game\n", phase.over,
                phase.known ? "" : ", other constants", first, accepted, refused);
            if (phase.known ? accepted < 10 || refused < 5 || first > 24 : accepted || refused)
                return Fail("DLSS was not offered the place of Titanfall 2's anti-aliasing when it should be");
        }
        live11::SetTaaEvent(false);
        live11::SetTaaHandler(nullptr);
        live11::SetMotionFamily(0);
        live11::SetGameEffects(false, false);
        receiver = {};
        respawnView = nullptr;
        immediate->ClearState();
    }
    live11::Resized(kWidth / 2, kHeight / 2);
    if (!live11::Attached()) return Fail("Attached() after Resized");
    live11::testing::Reset();
    if (live11::Attached()) return Fail("Attached() after testing::Reset");
    immediate->ClearState();
    immediate->Flush();
    std::printf("live D3D11 observer on WARP%s: passed\n", singleThreaded ? " (single-threaded device)" : "");
    return 0;
}
}

int main(int argc, char** argv)
{
    bool singleThreaded = false;
    for (int i = 1; i < argc; ++i)
        if (!std::strcmp(argv[i], "--single-threaded")) singleThreaded = true;
    return Run(singleThreaded);
}
