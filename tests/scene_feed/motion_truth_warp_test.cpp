// motiontests.1: what the scene feed makes of a game's motion, measured against a made scene whose motion is known at every
// pixel (truth_scene.h). The composer and its embedded shaders run on WARP: no game and no graphics card.
//
//   --choice   Which of a game's textures is taken for its motion vectors. A stand-in for a game draws the right one beside
//              others in formats a game keeps vectors in, and the feed's own loop runs over it: the picker, the audit against
//              the picture, the one alternative compared now and then, and what they tell each other (live_policy.h,
//              scene_graph.h). The glue between them is live_d3d11.cpp's (State::CloseStats) and live.cpp's (PrepareLocked,
//              RestartAudit), written out here because neither runs without a game: a change there belongs here too.
//   --moving   How far off the motion is that a generator gets, in pixels, for what stands still and for what moves of itself:
//              without the game's vectors, with holes in them, with vectors that lack the camera's part, and with all of them.
//   --cost     On the graphics card: how long the composer's work takes a frame there, without and with the measured motion.
//   --busy     The same at 4K alone, then beside a load that never ends.
//   --parts <folder>  The measured motion's passes at 4K, once for every folder in there with the programs it holds (MoverPickCS.cso
//              and so on) in place of the embedded ones: a pass with a part left out says what that part takes.
//   --turns    At 4K alone, beside a load of long dispatches and beside one of short ones: which of the composer's dispatches wait.
//   --with <folder>   Everything else with the programs in that folder: what they do to the scores.
//   --measured The same as --moving with the motion measured in the picture where the composed one does not explain it (movers.h).
//
// All print a line starting with SCORE for everything measured. What works today has to go on working: a check that fails is
// a failure. What does not work yet is listed as "not met yet" and fails only with --targets, which is how the work on it
// is judged.
// Exit code 77: no WARP device on this machine.
#include "scene_feed/live_compose.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/movers.h"
#include "scene_feed/scene_graph.h"
#include "single_module.h"
#include "truth_scene.h"
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <thread>

using Microsoft::WRL::ComPtr;
namespace compose = scene_feed::compose;
namespace live = scene_feed::live;
namespace live_policy = scene_feed::live_policy;
namespace graph = scene_feed::graph;

// The two functions of the module the composer calls: its log, and its loader for System32 libraries.
namespace single_module
{
void Log(const wchar_t* text) noexcept { std::printf("%ls\n", text); }
HMODULE LoadSystemModule(const wchar_t* basename) noexcept
{
    return basename && !std::wcscmp(basename, L"d3d12.dll") ? LoadLibraryExW(basename, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) : nullptr;
}
}

namespace
{
using truth::kHeight;
using truth::kWidth;
constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr uint64_t kDepthKey = 900;
bool g_targets = false;
const char* g_dump = nullptr;   // --dump: the folder
int g_failures = 0, g_unmet = 0;

int Fail(const char* what)
{
    std::printf("FAILED: %s\n", what);
    return 1;
}
// What works today.
void Holds(bool held, const char* where, const char* what)
{
    if (held) return;
    ++g_failures;
    std::printf("FAILED: %s: %s\n", where, what);
}
// What is still to come.
void Wanted(bool met, const char* where, const char* what)
{
    if (met) return;
    ++g_unmet;
    std::printf("not met yet: %s: %s\n", where, what);
}

uint16_t ToHalf(float value) noexcept
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exponent = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mantissa = bits & 0x7FFFFFu;
    if (exponent <= 0)
    {
        if (exponent < -10) return uint16_t(sign);
        mantissa |= 0x800000u;
        const uint32_t shift = uint32_t(14 - exponent);
        uint32_t half = mantissa >> shift;
        if ((mantissa >> (shift - 1)) & 1u) ++half;
        return uint16_t(sign | half);
    }
    if (exponent >= 31) return uint16_t(sign | 0x7C00u);
    uint32_t half = (uint32_t(exponent) << 10) | (mantissa >> 13);
    if (mantissa & 0x1000u) ++half;   // a carry out of the mantissa belongs in the exponent
    return uint16_t(sign | half);
}
float FromHalf(uint16_t half) noexcept
{
    const int exponent = (half >> 10) & 0x1F, mantissa = half & 0x3FF;
    const float value = exponent == 31 ? std::numeric_limits<float>::infinity()   // or no number at all: as far off as can be
        : exponent ? std::ldexp(float(mantissa + 1024), exponent - 25) : std::ldexp(float(mantissa), -24);
    return (half & 0x8000) ? -value : value;
}

// ---------------------------------------------------------------- the device
D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

bool MakeBuffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&out)));
}

struct Gpu
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE done = nullptr;
    uint64_t value = 0;

    bool CreateObjects()
    {
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return done && SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)))
            && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
            && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
            && SUCCEEDED(list->Close()) && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    bool Begin() { return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)); }
    // Runs the list to its end. `composed`: Record wrote to it, and the composer is told it was submitted.
    bool Finish(bool composed)
    {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* const lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (composed) compose::Submitted(queue.Get());
        if (FAILED(queue->Signal(fence.Get(), ++value))) return false;
        return fence->GetCompletedValue() >= value
            || (SUCCEEDED(fence->SetEventOnCompletion(value, done)) && WaitForSingleObject(done, 60000) == WAIT_OBJECT_0);
    }
};

// A texture of the game's with the upload buffer that fills it. It rests as the composer reads it.
struct Source
{
    ComPtr<ID3D12Resource> texture, upload;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint8_t* mapped = nullptr;
    D3D12_RESOURCE_STATES rest = kRead;

    uint8_t* Row(UINT y) const noexcept { return mapped + size_t(footprint.Offset) + size_t(y) * footprint.Footprint.RowPitch; }
};

bool MakeSource(Gpu& gpu, UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_STATES rest, Source& out)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, rest, nullptr, IID_PPV_ARGS(&out.texture))))
        return false;
    UINT64 total = 0;
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &out.footprint, nullptr, nullptr, &total);
    void* mapped = nullptr;
    if (!total || !MakeBuffer(gpu.device.Get(), total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, out.upload)
        || FAILED(out.upload->Map(0, nullptr, &mapped)) || !mapped)
        return false;
    out.mapped = static_cast<uint8_t*>(mapped);
    out.rest = rest;
    return true;
}

void Upload(ID3D12GraphicsCommandList* list, const Source& source)
{
    const D3D12_RESOURCE_BARRIER toCopy = Transition(source.texture.Get(), source.rest, D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = source.texture.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.pResource = source.upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = source.footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    const D3D12_RESOURCE_BARRIER toRest = Transition(source.texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, source.rest);
    list->ResourceBarrier(1, &toRest);
}

// The composed motion, two half floats a pixel, rows packed.
bool ReadMotion(Gpu& gpu, const live::FeedFrame& feed, std::vector<uint16_t>& out)
{
    if (!feed.motion || feed.width != kWidth || feed.height != kHeight) return false;
    const D3D12_RESOURCE_DESC desc = feed.motion->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
    ComPtr<ID3D12Resource> buffer;
    if (desc.Format != DXGI_FORMAT_R16G16_FLOAT || desc.Width != kWidth || desc.Height != kHeight || rowBytes != UINT64(kWidth) * 4
        || !MakeBuffer(gpu.device.Get(), total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, buffer) || !gpu.Begin())
        return false;
    const D3D12_RESOURCE_BARRIER toCopy = Transition(feed.motion, kRead, D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu.list->ResourceBarrier(1, &toCopy);
    D3D12_TEXTURE_COPY_LOCATION to{}, from{};
    to.pResource = buffer.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    from.pResource = feed.motion;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    const D3D12_RESOURCE_BARRIER toRest = Transition(feed.motion, D3D12_RESOURCE_STATE_COPY_SOURCE, kRead);
    gpu.list->ResourceBarrier(1, &toRest);
    if (!gpu.Finish(false)) return false;
    void* mapped = nullptr;
    const D3D12_RANGE whole{0, SIZE_T(total)}, nothing{0, 0};
    if (FAILED(buffer->Map(0, &whole, &mapped)) || !mapped) return false;
    out.resize(size_t(kWidth) * kHeight * 2);
    for (UINT row = 0; row < rows; ++row)
        std::memcpy(out.data() + size_t(row) * kWidth * 2,
            static_cast<const uint8_t*>(mapped) + size_t(footprint.Offset) + size_t(row) * footprint.Footprint.RowPitch, size_t(rowBytes));
    buffer->Unmap(0, &nothing);
    return true;
}

// ---------------------------------------------------------------- vectors as a game stores them
uint32_t TexelBytes(DXGI_FORMAT view) noexcept
{
    return view == DXGI_FORMAT_R16G16B16A16_UNORM ? 8u : view == DXGI_FORMAT_R8G8_UNORM ? 2u : 4u;
}
DXGI_FORMAT Family(DXGI_FORMAT view) noexcept
{
    return view == DXGI_FORMAT_R16G16B16A16_UNORM ? DXGI_FORMAT_R16G16B16A16_TYPELESS
        : view == DXGI_FORMAT_R8G8_UNORM ? DXGI_FORMAT_R8G8_TYPELESS : DXGI_FORMAT_R16G16_TYPELESS;
}
void StoreTexel(DXGI_FORMAT view, uint8_t* to, float x, float y) noexcept
{
    const auto share = [](float value, float most) { return (std::min)(1.0f, (std::max)(0.0f, value)) * most + 0.5f; };
    if (view == DXGI_FORMAT_R8G8_UNORM)
    {
        to[0] = uint8_t(share(x, 255.0f));
        to[1] = uint8_t(share(y, 255.0f));
        return;
    }
    uint16_t texel[4]{0, 0, 0x8000, 0xFFFF};
    if (view == DXGI_FORMAT_R16G16_FLOAT)
    {
        texel[0] = ToHalf(x);
        texel[1] = ToHalf(y);
    }
    else
    {
        texel[0] = uint16_t(share(x, 65535.0f));
        texel[1] = uint16_t(share(y, 65535.0f));
    }
    std::memcpy(to, texel, TexelBytes(view));
}
// The value a reading turns into this many pixels: live_policy::DecodeValue the other way round, an axis at a time.
float StoredFor(double pixels, float bias, float scale, uint32_t curve) noexcept
{
    double e = pixels / double(scale);
    const double size = std::fabs(e);
    if (curve == 1) e = std::copysign(std::sqrt(size), e);
    else if (curve == 2)
    {
        const double curved = std::pow(size, 0.25) * 0.5;
        e = std::copysign(curved <= double(live_policy::kDuniaSmall) ? curved
            : (size + double(live_policy::kDuniaStart)) / double(live_policy::kDuniaSlope), e);
    }
    return float(e + double(bias));
}
bool EncodingHolds()
{
    using live_policy::Bias;
    using live_policy::Units;
    const live_policy::Hypothesis readings[] = {{Bias::eNone, Units::eUv, -1, 1}, {Bias::eUnreal, Units::eNdc, -1, 1},
        {Bias::eUnreal5, Units::eNdc, -1, 1}, {Bias::eDunia, Units::eUv, 1, 1}};
    for (const auto& reading : readings)
        for (const double pixels : {-60.0, -7.5, -0.5, 0.25, 3.0, 45.0})
        {
            const live_policy::Decode decode = live_policy::DecodeOf(reading, kWidth, kHeight);
            float x = 0.0f, y = 0.0f;
            live_policy::DecodeValue(decode, StoredFor(pixels, decode.biasX, decode.scaleX, decode.curve),
                StoredFor(pixels * 0.5, decode.biasY, decode.scaleY, decode.curve), x, y);
            if (!(std::fabs(double(x) - pixels) < 0.02) || !(std::fabs(double(y) - pixels * 0.5) < 0.02))
            {
                char name[32]{};
                live_policy::DescribeHypothesis(reading, name, sizeof(name));
                std::printf("%s: %.2f, %.2f stored and read again is %.4f, %.4f\n", name, pixels, pixels * 0.5, double(x), double(y));
                return false;
            }
        }
    return true;
}

// ---------------------------------------------------------------- the stand-in for a game
struct Game
{
    Gpu gpu;
    truth::Scene scene;
    Source image, depth;

    bool Create()
    {
        return MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PRESENT, image)
            && MakeSource(gpu, kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, kRead, depth);
    }
    // The picture and the depth of a frame, into their upload buffers.
    void Paint(const truth::Frame& frame) const
    {
        truth::InRows(kHeight, [&](uint32_t y) {
            uint8_t* const to = image.Row(y);
            const uint8_t* const from = frame.grey.data() + size_t(y) * kWidth;
            for (uint32_t x = 0; x < kWidth; ++x)
            {
                to[x * 4] = to[x * 4 + 1] = to[x * 4 + 2] = from[x];
                to[x * 4 + 3] = 255;
            }
            std::memcpy(depth.Row(y), frame.depth.data() + size_t(y) * kWidth, size_t(kWidth) * sizeof(float));
        });
    }
    // The capture an observer would hand over: the scene's depth, written for this frame, and the game's camera.
    live::SceneCapture Capture(const truth::Frame& frame) const noexcept
    {
        live::SceneCapture capture{};
        capture.depth = depth.texture.Get();
        capture.depthRead = DXGI_FORMAT_R32_FLOAT;
        capture.depthWidth = kWidth;
        capture.depthHeight = kHeight;
        capture.depthFresh = capture.reversedKnown = capture.reversed = true;
        capture.depthKey = kDepthKey;
        capture.gameCameraKnown = true;
        std::memcpy(capture.gameCamera, frame.camera, sizeof(capture.gameCamera));
        return capture;
    }
    compose::Inputs InputsFor(const live::SceneCapture& capture) const noexcept
    {
        compose::Inputs inputs{};
        inputs.scene = &capture;
        inputs.color = image.texture.Get();
        inputs.colorState = D3D12_RESOURCE_STATE_PRESENT;
        return inputs;
    }
};

// ---------------------------------------------------------------- the scene itself
// Its motion has to be the picture's: a pixel is found again where the motion says it was, far better than where it would have
// been had nothing moved (the world), or had it moved as the camera makes a still thing move (what moves of itself). And the
// camera's matrix has to be the world's motion.
void SceneHolds(const truth::Scene& scene)
{
    double told[truth::kRegions]{}, still[truth::kRegions]{}, carried[truth::kRegions]{}, worst = 0.0;
    uint64_t places[truth::kRegions]{}, unmeasured = 0;
    truth::Tally own[truth::kRegions];
    for (uint32_t index = 1; index < truth::kFrames; index += 6)
    {
        const truth::Frame& now = scene.At(index);
        const truth::Frame& before = scene.At(index - 1);
        const auto sampled = [&](double x, double y) {
            x = (std::min)(double(kWidth) - 1.001, (std::max)(0.0, x));
            y = (std::min)(double(kHeight) - 1.001, (std::max)(0.0, y));
            const size_t ix = size_t(x), iy = size_t(y);
            const double u = x - double(ix), v = y - double(iy);
            const uint8_t* const row = before.grey.data() + iy * kWidth + ix;
            return (row[0] * (1.0 - u) + row[1] * u) * (1.0 - v) + (row[kWidth] * (1.0 - u) + row[kWidth + 1] * u) * v;
        };
        for (uint32_t y = 1; y < kHeight; y += 3)
            for (uint32_t x = 1; x < kWidth; x += 3)
            {
                const size_t at = size_t(y) * kWidth + x;
                const uint8_t region = now.region[at];
                if (region == truth::eNone) { ++unmeasured; continue; }
                double cameraX = 0.0, cameraY = 0.0;
                truth::CameraMotion(now.camera, x, y, double(now.depth[at]), cameraX, cameraY);
                const double motionX = now.MotionX(at), motionY = now.MotionY(at), grey = now.grey[at];
                const double off = std::hypot(cameraX - motionX, cameraY - motionY);
                ++places[region];
                own[region].Add(off, std::hypot(motionX, motionY));
                if (region == truth::eWorld || region == truth::eShadow) worst = (std::max)(worst, off);
                told[region] += std::fabs(grey - sampled(x + motionX, y + motionY));
                still[region] += std::fabs(grey - sampled(x, y));
                carried[region] += std::fabs(grey - sampled(x + cameraX, y + cameraY));
            }
    }
    const auto each = [&places](uint32_t region) { return double((std::max)(uint64_t(1), places[region])); };
    for (uint32_t region = 0; region < truth::kRegions; ++region)
        std::printf("SCORE scene %-9s places=%llu moves=%.1f off_the_camera=%.1f picture: told=%.2f still=%.2f camera=%.2f\n",
            truth::RegionName(region), static_cast<unsigned long long>(places[region]), own[region].Moved(), own[region].Mean(),
            told[region] / each(region), still[region] / each(region), carried[region] / each(region));
    std::printf("the camera's matrix against the world's motion: %.4f px at worst; %llu places without a measure\n", worst,
        static_cast<unsigned long long>(unmeasured));
    Holds(worst < 0.05, "the scene", "the camera's matrix is not the world's motion");
    Holds(told[truth::eWorld] < 0.4 * still[truth::eWorld], "the scene", "the world's motion does not find its picture again");
    for (const uint32_t region : {uint32_t(truth::eRigid), uint32_t(truth::eFigure), uint32_t(truth::eFollower)})
    {
        Holds(places[region] > 2000 && own[region].Mean() > 3.0, truth::RegionName(region),
            "too little of it, or it hardly moves of itself");
        Holds(told[region] < 0.6 * carried[region], truth::RegionName(region), "its motion does not find its picture again");
    }
}

// ================================================================ which texture holds the vectors
enum class Content
{
    eVectors,       // the scene's motion, in the texture's reading
    eNearVectors,   // the same, and nothing written further away than kNearPart
    eSurface,       // two channels of what the surfaces are made of: they move with the picture, and are no motion
    eLight,         // light, in fine steps
    eEdges          // where the picture has an edge, and nothing elsewhere: an anti-aliasing's mask
};
constexpr double kNearPart = 9.0;   // metres
struct Drawn
{
    const char* name;
    DXGI_FORMAT view;
    uint32_t divide;                   // its size: the scene's over this
    Content content;
    live_policy::Hypothesis reading;   // of the vectors
    uint32_t draws, on, of;            // drawn with so many draws in `on` frames out of every `of`
    bool Right() const noexcept { return content == Content::eVectors || content == Content::eNearVectors; }
    uint32_t DrawsIn(uint64_t frame) const noexcept { return frame % of < on ? draws : 0u; }
};
struct ChoiceCase
{
    const char* name;
    std::vector<Drawn> textures;
    bool dunia = false, falseCamera = false;
};

void FillTexture(const Drawn& drawn, const Source& to, const truth::Frame& frame)
{
    const uint32_t width = kWidth / drawn.divide, height = kHeight / drawn.divide, bytes = TexelBytes(drawn.view);
    const live_policy::Decode decode = live_policy::DecodeOf(drawn.reading, width, height);
    truth::InRows(height, [&](uint32_t y) {
        uint8_t* const row = to.Row(y);
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t fullX = x * drawn.divide, fullY = y * drawn.divide;
            const size_t at = size_t(fullY) * kWidth + fullX;
            const float grey = float(frame.grey[at]) / 255.0f;
            float storedX = 0.0f, storedY = 0.0f;
            switch (drawn.content)
            {
            case Content::eNearVectors:
                if (double(frame.depth[at]) < truth::kNear / kNearPart) break;
                [[fallthrough]];
            case Content::eVectors:
                storedX = StoredFor(double(frame.MotionX(at)) / drawn.divide, decode.biasX, decode.scaleX, decode.curve);
                storedY = StoredFor(double(frame.MotionY(at)) / drawn.divide, decode.biasY, decode.scaleY, decode.curve);
                break;
            case Content::eSurface:
                storedX = grey;
                storedY = 1.0f - 0.5f * grey;
                break;
            case Content::eLight:
                storedX = grey * 0.5f;
                storedY = grey * grey * 0.25f;
                break;
            case Content::eEdges:
            {
                const auto differs = [&](size_t other) { return std::abs(int(frame.grey[at]) - int(frame.grey[other])) > 24; };
                storedX = fullX && differs(at - 1) ? 1.0f : 0.0f;
                storedY = fullY && differs(at - kWidth) ? 1.0f : 0.0f;
                break;
            }
            }
            StoreTexel(drawn.view, row + size_t(x) * bytes, storedX, storedY);
        }
    });
}

// What the feed keeps of the texture it audits (live.cpp, Feed).
struct Audited
{
    live_policy::Audit audit;
    live_policy::ResourceAudit resources;
    live_policy::ProofMemory proofs;
    live_policy::LayoutMemory layouts;
    live_policy::Hypothesis readings[live_policy::kMaxHypotheses]{};
    uint32_t count = 0, width = 0, height = 0, provenReading = 0;
    uint64_t key = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, provenFormat = DXGI_FORMAT_UNKNOWN;
    live_policy::AuditState logged = live_policy::AuditState::eLearning;
    bool flipLogged = false;
};

struct ChoiceResult
{
    uint32_t drawn = 0, held = 0;   // of the last kJudged frames: the right texture was drawn; and was the one used, read right
    uint32_t firstProof = 0;        // the frame the right one was first used on, 0: never
    uint32_t wrong = 0;             // frames a texture that holds no motion was used on
    uint32_t restarts = 0, returns = 0, rejections = 0;
};
constexpr uint32_t kChoiceFrames = 384, kJudged = 192;
constexpr uint64_t kLayout = (1ull << 60) | 1u;   // one render layout from first to last (live_policy::ReadingSignature)

bool RunChoice(Game& game, const ChoiceCase& test, ChoiceResult& result)
{
    const size_t kinds = test.textures.size();
    std::vector<Source> sources(kinds);
    for (size_t index = 0; index < kinds; ++index)
        if (!MakeSource(game.gpu, kWidth / test.textures[index].divide, kHeight / test.textures[index].divide,
                Family(test.textures[index].view), kRead, sources[index]))
            return false;
    const auto keyOf = [](size_t index) { return uint64_t(101 + index); };
    const auto indexOf = [&](uint64_t key) { return key >= 101 && key < 101 + kinds ? int(key - 101) : -1; };

    compose::ResetHistory();
    for (live_policy::AuditPair left[8]; compose::Collect(left, 8);) {}
    Audited state;
    graph::Discovery discovery;
    live_policy::DepthPicker picker;
    uint64_t picked = 0, probed = 0;
    // A mirrored camera: it says left where the scene goes right.
    const auto misread = [](float camera[11]) {
        for (const int k : {1, 2, 3, 4, 8}) camera[k] = -camera[k];
    };

    for (uint32_t frame = 1; frame <= kChoiceFrames; ++frame)
    {
        const truth::Frame& now = game.scene.At(frame);
        game.Paint(now);
        for (size_t index = 0; index < kinds; ++index)
            if (test.textures[index].DrawsIn(frame)) FillTexture(test.textures[index], sources[index], now);

        // ---- live.cpp PrepareLocked: the sums of the frames before
        live_policy::AuditPair pairs[16];
        const uint32_t collected = compose::Collect(pairs, uint32_t(std::size(pairs)));
        for (uint32_t at = 0; at < collected; ++at)
        {
            const live_policy::AuditPair& pair = pairs[at];
            const auto current = [&state](const live_policy::AuditPair& one) {
                return one.compared && one.velocityKey == state.key && one.velocityFormat == state.format
                    && one.velocityWidth == state.width && one.velocityHeight == state.height;
            };
            if (pair.alternative)
            {
                if (!at || pairs[at - 1].alternative || !current(pairs[at - 1])) continue;
                state.resources.Own(test.dunia ? live_policy::Bias::eDunia : live_policy::Bias::eNone);
                if (const uint64_t key = state.resources.Motion(state.audit, pairs[at - 1], pair, kLayout, frame))
                    discovery.feedback.Observe(key, true, frame);
                continue;
            }
            if (state.count && current(pair)) state.audit.Add(pair, true);
        }
        if (state.count && state.audit.Rest()) compose::ResetHistory(false);
        if (state.count && (state.audit.State() != state.logged || state.audit.FlipKnown() != state.flipLogged))
        {
            if (state.audit.State() == live_policy::AuditState::eRejected && state.logged != live_policy::AuditState::eRejected)
                ++result.rejections;
            state.logged = state.audit.State();
            state.flipLogged = state.audit.FlipKnown();
            if (state.flipLogged)
            {
                state.provenFormat = state.format;
                state.provenReading = state.audit.Best();
            }
            if (state.logged != live_policy::AuditState::eLearning)
                discovery.feedback.Observe(state.key, state.logged == live_policy::AuditState::eProven, frame);
        }

        // ---- what the observer copied: the texture it picked at the end of the frame before, and the one to compare it with
        live::SceneCapture capture = game.Capture(now);
        if (test.falseCamera) misread(capture.gameCamera);
        const int main = indexOf(picked), other = indexOf(probed);
        const bool mainDrawn = main >= 0 && test.textures[size_t(main)].DrawsIn(frame);
        if (mainDrawn)
        {
            const Drawn& texture = test.textures[size_t(main)];
            capture.velocity = sources[size_t(main)].texture.Get();
            capture.velocityFormat = texture.view;
            capture.velocityWidth = kWidth / texture.divide;
            capture.velocityHeight = kHeight / texture.divide;
            capture.velocityFresh = true;
            capture.velocityKey = picked;
        }
        if (other >= 0 && test.textures[size_t(other)].DrawsIn(frame))
        {
            const Drawn& texture = test.textures[size_t(other)];
            capture.otherVelocity.texture = sources[size_t(other)].texture.Get();
            capture.otherVelocity.key = probed;
            capture.otherVelocity.width = kWidth / texture.divide;
            capture.otherVelocity.height = kHeight / texture.divide;
            capture.otherVelocity.format = texture.view;
        }

        // ---- live.cpp RestartAudit
        if (capture.velocity && (capture.velocityKey != state.key || capture.velocityFormat != state.format
                || capture.velocityWidth != state.width || capture.velocityHeight != state.height))
        {
            const bool resized = state.width != capture.velocityWidth || state.height != capture.velocityHeight;
            if (state.count)
                state.proofs.Keep({state.key, state.width, state.height, state.format, kLayout,
                    test.dunia ? live_policy::Bias::eDunia : live_policy::Bias::eNone}, state.audit);
            state.key = capture.velocityKey;
            state.format = capture.velocityFormat;
            state.width = capture.velocityWidth;
            state.height = capture.velocityHeight;
            state.count = live_policy::BuildHypotheses(state.format, state.readings, test.dunia ? live_policy::Bias::eDunia : live_policy::Bias::eNone);
            state.layouts.Restart(kLayout);
            const bool takeover = state.resources.Take(state.key, state.width, state.height, state.format, kLayout, frame, state.audit);
            const bool back = !takeover
                && state.proofs.Take({state.key, state.width, state.height, state.format, kLayout,
                    test.dunia ? live_policy::Bias::eDunia : live_policy::Bias::eNone}, state.audit);
            if (back)
            {
                state.layouts.Again(frame);
                discovery.feedback.Observe(state.key, true, frame);
                ++result.returns;
            }
            else if (!takeover)
            {
                state.audit.Start(state.count, state.readings);
                if (state.provenFormat == state.format) state.audit.Hold(state.provenReading);
            }
            state.logged = state.audit.State();
            state.flipLogged = state.audit.FlipKnown();
            compose::ResetHistory(resized);
            ++result.restarts;
        }

        // ---- the frame, composed
        compose::Inputs inputs = game.InputsFor(capture);
        inputs.gameCamera = true;
        const bool candidate = capture.velocity != nullptr && state.count != 0;
        const bool proven = candidate && state.audit.State() == live_policy::AuditState::eProven;
        inputs.motion = proven ? live_policy::MotionSource::eVelocity : live_policy::MotionSource::ePicture;
        if (proven) inputs.decode = live_policy::DecodeOf(state.readings[state.audit.Best()], state.width, state.height);
        if (proven) discovery.Stands(state.key, frame);
        const uint32_t phase = frame % live_policy::kWatchEveryFrames;
        if (candidate && state.audit.State() != live_policy::AuditState::eRejected)
        {
            const bool learning = state.audit.State() == live_policy::AuditState::eLearning || state.audit.FlipOpen()
                || state.layouts.Recheck(frame);
            if (!learning && !phase) compose::ResetHistory(false);
            inputs.audit = learning || phase < 2;
            inputs.hypotheses = state.readings;
            inputs.hypothesisCount = state.count;
            inputs.moverReading = state.audit.Measured();
            inputs.own = test.dunia ? live_policy::Bias::eDunia : live_policy::Bias::eNone;
        }
        live::FeedFrame feed{};
        if (!game.gpu.Begin()) return false;
        Upload(game.gpu.list.Get(), game.image);
        Upload(game.gpu.list.Get(), game.depth);
        for (size_t index = 0; index < kinds; ++index)
            if (test.textures[index].DrawsIn(frame)) Upload(game.gpu.list.Get(), sources[index]);
        const bool recorded = compose::Record(game.gpu.list.Get(), inputs, feed);
        if (!game.gpu.Finish(recorded) || !recorded) return false;

        // ---- how it stands
        const int right = int(std::find_if(test.textures.begin(), test.textures.end(), [](const Drawn& one) { return one.Right(); })
            - test.textures.begin());
        bool used = false;
        if (proven && !test.textures[size_t(main)].Right()) ++result.wrong;
        if (proven && main == right)
        {
            char wanted[32]{}, taken[32]{};
            live_policy::DescribeHypothesis(test.textures[size_t(right)].reading, wanted, sizeof(wanted));
            live_policy::DescribeHypothesis(state.readings[state.audit.Best()], taken, sizeof(taken));
            used = !std::strcmp(wanted, taken);
            if (used && !result.firstProof) result.firstProof = frame;
        }
        if (frame > kChoiceFrames - kJudged && test.textures[size_t(right)].DrawsIn(frame))
        {
            ++result.drawn;
            if (used) ++result.held;
        }

        // ---- live_d3d11.cpp State::CloseStats: the pick for the next frame (live_d3d12.cpp's VelocityPicker has the same rule)
        live_policy::DepthUse uses[8]{};
        graph::Candidate pool[8]{};
        size_t useCount = 0, poolCount = 0;
        for (size_t index = 0; index < kinds; ++index)
        {
            const uint32_t draws = test.textures[index].DrawsIn(frame), rank = live_policy::VelocityRank(test.textures[index].view);
            if (!draws) continue;
            pool[poolCount++] = {graph::Id(index + 1), keyOf(index), true, draws, rank};
            if (!discovery.feedback.Rejected(keyOf(index), frame)) uses[useCount++] = {keyOf(index), (rank << 24) | draws};
        }
        if (discovery.feedback.Rejected(picked, frame)) picker.Forget(picked);
        picked = picker.Update(uses, useCount, discovery.Preferred(true, frame));
        probed = discovery.Alternative(pool, poolCount, true, picked, frame);
    }
    return true;
}

int Choice(Game& game)
{
    using live_policy::Bias;
    using live_policy::Hypothesis;
    using live_policy::Units;
    const Hypothesis uv{Bias::eNone, Units::eUv, -1, 1}, unreal{Bias::eUnreal, Units::eNdc, -1, 1};
    const Hypothesis dunia{Bias::eDunia, Units::eUv, 1, 1};
    std::vector<ChoiceCase> cases;
    cases.push_back({"plain", {{"vectors", DXGI_FORMAT_R16G16_FLOAT, 1, Content::eVectors, uv, 60, 1, 1},
        {"surface", DXGI_FORMAT_R8G8_UNORM, 1, Content::eSurface, {}, 240, 1, 1}}});
    // State of Decay 2's kind: vectors for a part of the picture, not drawn on every frame, beside a busier 8-bit texture.
    cases.push_back({"in bursts beside a busier 8-bit texture",
        {{"vectors", DXGI_FORMAT_R16G16_UNORM, 1, Content::eNearVectors, unreal, 20, 16, 40},
        {"surface", DXGI_FORMAT_R8G8_UNORM, 1, Content::eSurface, {}, 240, 1, 1}}});
    // Cloud Climber's: the format of the wrong one ranks higher.
    cases.push_back({"under a format that ranks higher",
        {{"vectors", DXGI_FORMAT_R16G16B16A16_UNORM, 1, Content::eVectors, unreal, 80, 1, 1},
        {"light", DXGI_FORMAT_R16G16_FLOAT, 1, Content::eLight, {}, 200, 1, 1}}});
    // Far Cry 5's, had the engine not been told apart: half the size and 8 bits, beside the light and an edge mask.
    cases.push_back({"8 bits at half size under light and edges",
        {{"vectors", DXGI_FORMAT_R8G8_UNORM, 2, Content::eVectors, dunia, 14, 1, 1},
        {"light", DXGI_FORMAT_R16G16_UNORM, 1, Content::eLight, {}, 300, 1, 1},
        {"edges", DXGI_FORMAT_R8G8_UNORM, 1, Content::eEdges, {}, 16, 1, 1}}, true});
    // The camera misread: whatever goes by the camera must not be led to the wrong texture by it.
    cases.push_back({"under a higher format, the camera misread",
        {{"vectors", DXGI_FORMAT_R16G16B16A16_UNORM, 1, Content::eVectors, unreal, 80, 1, 1},
        {"light", DXGI_FORMAT_R16G16_FLOAT, 1, Content::eLight, {}, 200, 1, 1}}, false, true});

    for (const ChoiceCase& test : cases)
    {
        const char* why = "";
        if (!compose::Create(game.gpu.device.Get(), why)) return Fail("the composer");
        ChoiceResult result;
        const bool ran = RunChoice(game, test, result);
        compose::Destroy();
        if (!ran) return Fail(test.name);
        const double held = result.drawn ? double(result.held) / double(result.drawn) : 0.0;
        std::printf("SCORE choice \"%s\": used %.0f%% of the frames it was drawn in (%u of %u), first on frame %u; "
            "wrong texture used on %u; audits=%u returns=%u rejections=%u\n", test.name, held * 100.0, result.held, result.drawn,
            result.firstProof, result.wrong, result.restarts, result.returns, result.rejections);
        Holds(!result.wrong, test.name, "a texture that holds no motion was used");
        // choicehold.1. Before it: 12 % in bursts, 67 % in the three after that (26 Dec 2026).
        Holds(held >= 0.9, test.name, "the right texture was not used on nine frames of ten");
        Holds(result.firstProof && result.firstProof <= 60, test.name, "the right texture was not found within 60 frames");
    }
    return 0;
}

// ================================================================ what moves of itself
// eLacking, as in Subnautica: the figure that walks has vectors without the camera's part, the one in front its own, and nothing
// else has any.
enum class Given { eNothing, eNoCamera, eHoles, eLacking, eWhole };
struct MovingCase { const char* name; Given given; };
using Tallies = std::array<truth::Tally, truth::kRegions>;
constexpr uint32_t kWarmFrames = 24, kScored = 64;

void Show(const char* name, const Tallies& tallies)
{
    for (uint32_t region = 0; region < truth::kRegions; ++region)
    {
        const truth::Tally& one = tallies[region];
        std::printf("SCORE moving %-26s %-9s places=%-8llu moves=%5.1f off=%6.2f nine_of_ten=%6.2f within_1px=%5.1f%% within_2px=%5.1f%%\n",
            name, truth::RegionName(region), static_cast<unsigned long long>(one.places), one.Moved(), one.Mean(), one.Ninth(),
            one.Within(1.0) * 100.0, one.Within(2.0) * 100.0);
    }
}

// The measure of `motionOf(x, y, at, motionX, motionY)` against a frame's truth, over every other pixel each way.
template <typename Motion>
void Measure(const truth::Frame& frame, Motion motionOf, Tallies& into)
{
    constexpr uint32_t kRows = kHeight / 2;
    std::vector<Tallies> rows(kRows);
    truth::InRows(kRows, [&](uint32_t row) {
        const uint32_t y = row * 2;
        for (uint32_t x = 0; x < kWidth; x += 2)
        {
            const size_t at = size_t(y) * kWidth + x;
            if (frame.region[at] >= truth::kRegions) continue;
            double motionX = 0.0, motionY = 0.0;
            motionOf(x, y, at, motionX, motionY);
            const double trueX = frame.MotionX(at), trueY = frame.MotionY(at);
            rows[row][frame.region[at]].Add(std::hypot(motionX - trueX, motionY - trueY), std::hypot(trueX, trueY));
        }
    });
    for (const Tallies& row : rows)
        for (uint32_t region = 0; region < truth::kRegions; ++region) into[region].Add(row[region]);
}

bool RunMoving(Game& game, Source& vectors, Given given, bool measured, Tallies& tallies, uint32_t& looked)
{
    const live_policy::Hypothesis reading{live_policy::Bias::eNone, live_policy::Units::eUv, 1, 1};
    const live_policy::Decode decode = live_policy::DecodeOf(reading, kWidth, kHeight);
    const bool velocity = given == Given::eHoles || given == Given::eLacking || given == Given::eWhole;
    std::vector<uint16_t> texels;
    compose::ResetHistory();
    for (uint32_t frame = 1; frame <= kWarmFrames + kScored; ++frame)
    {
        const truth::Frame& now = game.scene.At(frame);
        game.Paint(now);
        if (velocity)
            truth::InRows(kHeight, [&](uint32_t y) {
                uint8_t* const row = vectors.Row(y);
                for (uint32_t x = 0; x < kWidth; ++x)
                {
                    const size_t at = size_t(y) * kWidth + x;
                    double motionX = double(now.MotionX(at)), motionY = double(now.MotionY(at));
                    if (given != Given::eWhole)
                    {
                        double cameraX = 0.0, cameraY = 0.0;
                        truth::CameraMotion(now.camera, x, y, double(now.depth[at]), cameraX, cameraY);
                        const truth::Owner owner = truth::Owner(now.owner[at]);
                        // A game that writes the camera's motion for what stands still, and nothing for what moves of itself.
                        bool empty = std::hypot(cameraX - motionX, cameraY - motionY) > 0.1;
                        if (given == Given::eLacking)
                        {
                            empty = owner != truth::Owner::eFigure && owner != truth::Owner::eFollower;
                            if (owner == truth::Owner::eFigure)
                            {
                                motionX -= cameraX;
                                motionY -= cameraY;
                            }
                        }
                        if (empty) motionX = motionY = 0.0;
                    }
                    const float storedX = StoredFor(motionX, decode.biasX, decode.scaleX, 0);
                    const float storedY = StoredFor(motionY, decode.biasY, decode.scaleY, 0);
                    StoreTexel(DXGI_FORMAT_R16G16_FLOAT, row + size_t(x) * 4, storedX, storedY);
                }
            });
        live::SceneCapture capture = game.Capture(now);
        capture.gameCameraKnown = given != Given::eNoCamera;
        if (velocity)
        {
            capture.velocity = vectors.texture.Get();
            capture.velocityFormat = DXGI_FORMAT_R16G16_FLOAT;
            capture.velocityWidth = kWidth;
            capture.velocityHeight = kHeight;
            capture.velocityFresh = true;
            capture.velocityKey = 501;
        }
        // As the feed asks for it with its settings as they come (live.cpp, PrepareLocked).
        compose::Inputs inputs = game.InputsFor(capture);
        inputs.motion = velocity ? live_policy::MotionSource::eVelocity : live_policy::MotionSource::ePicture;
        if (velocity) inputs.decode = decode;
        inputs.fill = inputs.fillPicture = inputs.worldNear = inputs.light = inputs.gameCamera = true;
        inputs.movers = measured;
        inputs.cameraMotion = live_policy::CameraMotionFor(live_policy::CameraMotion::eAuto, capture.gameCameraKnown);
        if (!capture.gameCameraKnown)
        {
            inputs.lensX = float(truth::kFocalX);
            inputs.lensY = float(truth::kFocalY);
        }
        live::FeedFrame feed{};
        if (!game.gpu.Begin()) return false;
        Upload(game.gpu.list.Get(), game.image);
        Upload(game.gpu.list.Get(), game.depth);
        if (velocity) Upload(game.gpu.list.Get(), vectors);
        const bool recorded = compose::Record(game.gpu.list.Get(), inputs, feed);
        if (!game.gpu.Finish(recorded) || !recorded) return false;
        compose::FillReport report{};
        compose::CollectFill(report);
        looked += report.measured;
        if (g_dump && ((frame >= 21 && frame <= 27) || (frame >= 41 && frame <= 47)))
        {
            // For pictures of it: each pixel's motion as two half floats, row after row.
            if (!ReadMotion(game.gpu, feed, texels)) return false;
            char name[512]{};
            std::snprintf(name, sizeof(name), "%s\\%s-%02u.rg16f", g_dump, measured ? "measured" : "composed", frame);
            std::FILE* file = nullptr;
            if (fopen_s(&file, name, "wb") || !file) return Fail(name) == 0;
            const size_t written = std::fwrite(texels.data(), sizeof(uint16_t), texels.size(), file);
            std::fclose(file);
            if (written != texels.size()) return Fail(name) == 0;
        }
        if (frame <= kWarmFrames || (frame & 1u)) continue;
        if (!ReadMotion(game.gpu, feed, texels)) return false;
        Tallies one;
        Measure(now, [&](uint32_t, uint32_t, size_t at, double& motionX, double& motionY) {
            motionX = double(FromHalf(texels[at * 2]));
            motionY = double(FromHalf(texels[at * 2 + 1]));
        }, one);
        for (uint32_t region = 0; region < truth::kRegions; ++region) tallies[region].Add(one[region]);
        if (measured && given == Given::eNothing)
            std::printf("frame %2u within a pixel: rigid %5.1f%% figure %5.1f%% follower %5.1f%% uncovered %5.1f%% edge %5.1f%%\n",
                frame % truth::kFrames, 100.0 * one[truth::eRigid].Within(1.0), 100.0 * one[truth::eFigure].Within(1.0),
                100.0 * one[truth::eFollower].Within(1.0), 100.0 * one[truth::eUncovered].Within(1.0), 100.0 * one[truth::eEdge].Within(1.0));
    }
    return true;
}

// What has to go on working, as shares of the places within a pixel. What is measured in the picture was tried out on frames 23 to
// 27 of the scene beforehand; the floors lie under what came of it. Before the second version (26 Dec 2026) the figure the camera
// follows had 34 %, and of the game's own right vectors 7 % were lost where something came into view.
struct Floors { double world, shadow, uncovered, rigid, figure, follower; };
int Moving(Game& game, bool measured)
{
    // What there is without any work: nothing at all, and the camera's exact motion on everything.
    Tallies nothing, camera;
    for (uint32_t frame = kWarmFrames + 2; frame <= kWarmFrames + kScored; frame += 2)
    {
        const truth::Frame& now = game.scene.At(frame);
        Measure(now, [](uint32_t, uint32_t, size_t, double&, double&) {}, nothing);
        Measure(now, [&](uint32_t x, uint32_t y, size_t at, double& motionX, double& motionY) {
            truth::CameraMotion(now.camera, x, y, double(now.depth[at]), motionX, motionY);
        }, camera);
    }
    Show("(nothing)", nothing);
    Show("(the camera's alone)", camera);

    Source vectors;
    if (!MakeSource(game.gpu, kWidth, kHeight, DXGI_FORMAT_R16G16_TYPELESS, kRead, vectors)) return Fail("the vectors' texture");
    constexpr MovingCase kCases[] = {{"all vectors", Given::eWhole}, {"no vectors", Given::eNothing},
        {"no vectors, no camera", Given::eNoCamera}, {"vectors with holes", Given::eHoles},
        {"vectors lacking the camera", Given::eLacking}};
    constexpr uint32_t kMovers[] = {truth::eRigid, truth::eFigure, truth::eFollower};
    for (const MovingCase& test : kCases)
    {
        const char* why = "";
        if (!compose::Create(game.gpu.device.Get(), why)) return Fail("the composer");
        Tallies tallies;
        uint32_t looked = 0;
        const bool ran = RunMoving(game, vectors, test.given, measured, tallies, looked);
        compose::Destroy();
        if (!ran) return Fail(test.name);
        Show(test.name, tallies);
        // Every frame but the first, which only leaves its picture (and one the counts of which were not asked for any more).
        Holds(measured ? looked + 2 >= kWarmFrames + kScored && looked < kWarmFrames + kScored : !looked, test.name, "the frames measured");

        // What stands still, as today. Without the game's camera it is solved from the picture, and looser.
        const truth::Tally& world = tallies[truth::eWorld];
        if (measured && test.given != Given::eWhole) {}   // its own floors, below
        else if (test.given == Given::eNoCamera) Holds(world.Within(2.0) >= 0.9, test.name, "the world's motion");
        else Holds(world.Within(1.0) >= 0.99, test.name, "the world's motion");
        if (test.given == Given::eWhole)
        {
            for (const uint32_t mover : kMovers)
                Holds(tallies[mover].Within(1.0) >= 0.985, test.name, "a vector the game wrote for what moves of itself was lost");
            Holds(tallies[truth::eUncovered].Within(1.0) >= 0.985, test.name, "a vector the game wrote for what comes into view was lost");
            Holds(tallies[truth::eShadow].Within(1.0) >= 0.99, test.name, "a vector the game wrote under a moving shadow was lost");
            continue;
        }
        if (measured)
        {
            Floors floors{0.99, 0.85, 0.78, 0.45, 0.60, 0.65};
            if (test.given == Given::eNoCamera) floors = {0.95, 0.75, 0.60, 0.45, 0.55, 0.60};
            if (test.given == Given::eLacking) floors.figure = 0.80, floors.follower = 0.97;
            Holds(world.Within(1.0) >= floors.world, test.name, "measured: the world lost its motion");
            Holds(tallies[truth::eShadow].Within(1.0) >= floors.shadow, test.name, "measured: the ground lost its motion under a shadow");
            Holds(tallies[truth::eUncovered].Within(1.0) >= floors.uncovered, test.name, "measured: what came into view lost its motion");
            Holds(tallies[truth::eRigid].Within(1.0) >= floors.rigid, test.name, "measured: the crate and the ball");
            Holds(tallies[truth::eFigure].Within(1.0) >= floors.figure, test.name, "measured: the figure that walks");
            Holds(tallies[truth::eFollower].Within(1.0) >= floors.follower, test.name, "measured: the figure the camera follows");
        }
        if (measured)
        {
            // The goal (26 Dec 2026): nine places of ten within a pixel, in every kind of place, whatever the game gives.
            for (uint32_t region = 0; region < truth::kRegions; ++region)
            {
                char what[96]{};
                std::snprintf(what, sizeof(what), "%s: nine places of ten within a pixel", truth::RegionName(region));
                Wanted(tallies[region].Within(1.0) >= 0.9, test.name, what);
            }
            continue;
        }
        // What moves of itself: today it gets the camera's motion.
        for (const uint32_t mover : kMovers)
        {
            char what[96]{};
            std::snprintf(what, sizeof(what), "%s: seven places of ten within a pixel, and a third of the camera's error",
                truth::RegionName(mover));
            Wanted(tallies[mover].Within(1.0) >= 0.7 && tallies[mover].Mean() <= camera[mover].Mean() / 3.0, test.name, what);
        }
        Wanted(world.Within(1.0) >= 0.97, test.name, "world: no worse for it, 97 places of a hundred within a pixel");
        Wanted(tallies[truth::eShadow].Within(1.0) >= 0.9, test.name, "shadow: the ground keeps its own motion under a moving shadow");
        Wanted(tallies[truth::eUncovered].Within(1.0) >= 0.8, test.name, "uncovered: what comes into view gets its own motion");
    }
    return 0;
}

// What frame generation does to the card while the composer's next frame is worked on: a compute queue that never runs dry, with
// dispatches that fill all of it for some milliseconds each. In Subnautica at six times the frames the stage took 16 to 40 ms where it
// took 0.7 on an idle card (27 Dec 2026).
class Load
{
public:
    bool Start(ID3D12Device* device, double milliseconds)
    {
        static const char kCode[] = "RWByteAddressBuffer o : register(u0); cbuffer C : register(b0) { uint n; };"
            "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { float x = float(id.x); [loop] for (uint i = 0u; i < n; ++i)"
            " x = mad(x, 0.99999, 0.5); o.Store((id.x & 1023u) * 4u, asuint(x)); }";
        const HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll");
        const auto compile = module ? reinterpret_cast<pD3DCompile>(GetProcAddress(module, "D3DCompile")) : nullptr;
        ComPtr<ID3DBlob> code, messages, blob;
        if (!compile || FAILED(compile(kCode, sizeof(kCode) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &messages))) return false;
        D3D12_ROOT_PARAMETER parameters[2]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[1].Constants = {0, 0, 1};
        const D3D12_ROOT_SIGNATURE_DESC root{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
        D3D12_COMMAND_QUEUE_DESC queue{};
        queue.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = 4096;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        done_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!done_ || FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &messages))
            || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_))))
            return false;
        pipeline.pRootSignature = root_.Get();
        pipeline.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&pipeline_)))
            || FAILED(device->CreateCommandQueue(&queue, IID_PPV_ARGS(&queue_))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))
            || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer_))))
            return false;
        for (int index = 0; index < 2; ++index)
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&allocators_[index])))
                || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, allocators_[index].Get(), nullptr, IID_PPV_ARGS(&lists_[index])))
                || FAILED(lists_[index]->Close()))
                return false;
        dispatches_ = (std::max)(4, int(10.0 / milliseconds));   // a list takes ten milliseconds or more, so the queue never runs dry
        // How long a dispatch takes: tried with few rounds, then as many as wanted.
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            const auto began = std::chrono::steady_clock::now();
            if (!Submit(0) || !Wait(value_)) return false;
            const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count() / dispatches_;
            rounds_ = uint32_t((std::min)(5e6, (std::max)(100.0, double(rounds_) * milliseconds / (std::max)(took, 0.01))));
        }
        thread_ = std::thread([this] {
            uint64_t sent[2]{};
            for (int index = 0; !stop_; index ^= 1)
            {
                if (sent[index] && !Wait(sent[index])) return;
                if (!Submit(index)) return;
                sent[index] = value_;
            }
        });
        return true;
    }
    ~Load()
    {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        if (fence_ && value_) Wait(value_);
        if (done_) CloseHandle(done_);
    }
    uint32_t Rounds() const noexcept { return rounds_; }

private:
    int dispatches_ = 4;
    bool Submit(int index)
    {
        ID3D12GraphicsCommandList* const list = lists_[index].Get();
        if (FAILED(allocators_[index]->Reset()) || FAILED(list->Reset(allocators_[index].Get(), pipeline_.Get()))) return false;
        list->SetComputeRootSignature(root_.Get());
        list->SetComputeRootUnorderedAccessView(0, buffer_->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstant(1, rounds_, 0);
        for (int dispatch = 0; dispatch < dispatches_; ++dispatch)
        {
            list->Dispatch(4096, 1, 1);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            list->ResourceBarrier(1, &barrier);
        }
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* const lists[] = {list};
        queue_->ExecuteCommandLists(1, lists);
        return SUCCEEDED(queue_->Signal(fence_.Get(), ++value_));
    }
    bool Wait(uint64_t value)
    {
        return fence_->GetCompletedValue() >= value
            || (SUCCEEDED(fence_->SetEventOnCompletion(value, done_)) && WaitForSingleObject(done_, 20000) == WAIT_OBJECT_0);
    }
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> pipeline_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Resource> buffer_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12CommandAllocator> allocators_[2];
    ComPtr<ID3D12GraphicsCommandList> lists_[2];
    HANDLE done_ = nullptr;
    uint64_t value_ = 0;
    uint32_t rounds_ = 2000;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// ================================================================ what it costs
// The composer's work on six frames of the scene, stretched to a game's size, over and over, as a game without vectors gets it.
// The median of the frames is a frame of play. The sixth is followed by the first, which the camera's motion does not explain: the
// slowest tenth is a frame on which all of the picture has to be looked at. The rest of the machine has to be idle for the times to
// mean anything. The card clocks up as it is given work: it gets a second and a half of it before the first size, and the frames
// without and with the stage take turns, thirty at a time (the first run did neither, and had 1080p without it dearer than 4K).
// `busy`: at 4K alone, first by itself and then beside a load, with what making the passes takes and the memory they hold.
// `parts`: at 4K alone and always with the stage, once for every folder in that one, with the programs that lie there.
struct Programs
{
    static constexpr const char* kNames[] = {"MoverPrepareCS", "MoverJudgeCS", "MoverSeekCS", "MoverSpreadCS", "MoverSettleCS", "MoverTakeCS",
        "MoverFillCS", "MoverPickCS", "MoverTidyCS", "MoverApplyCS"};
    static_assert(std::size(kNames) == scene_feed::movers::Stage::kPrograms);
    std::vector<char> codes[scene_feed::movers::Stage::kPrograms];
    explicit Programs(const std::filesystem::path& folder)
    {
        for (size_t index = 0; index < std::size(kNames); ++index)
        {
            std::ifstream file(folder / (std::string(kNames[index]) + ".cso"), std::ios::binary);
            if (file) codes[index].assign(std::istreambuf_iterator<char>(file), {});
            scene_feed::movers::Stage::instead[index] = {codes[index].empty() ? nullptr : codes[index].data(), codes[index].size()};
        }
    }
    ~Programs() { for (auto& code : scene_feed::movers::Stage::instead) code = {}; }
};
// `turns`: at 4K alone and beside two loads, with a time before and behind every dispatch of a frame (Marks).
struct Marks
{
    static constexpr UINT kMost = 160, kSlot = 14;   // ID3D12GraphicsCommandList::Dispatch in the table of its functions
    using Call = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
    inline static ID3D12GraphicsCommandList* list = nullptr;
    inline static ID3D12QueryHeap* heap = nullptr;   // null: nothing is marked
    inline static UINT count = 0;
    inline static std::vector<std::array<UINT, 2>> groups;
    inline static Call real = nullptr;
    static void Mark() { list->EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, count++); }
    static void STDMETHODCALLTYPE Dispatch(ID3D12GraphicsCommandList* self, UINT x, UINT y, UINT z)
    {
        const bool ours = self == list && heap && count + 3 <= kMost;
        if (ours) Mark();
        real(self, x, y, z);
        if (!ours) return;
        Mark();
        groups.push_back({x, y});
    }
    static bool Put(ID3D12GraphicsCommandList* on, Call call)
    {
        void** const slot = *reinterpret_cast<void***>(on) + kSlot;
        DWORD before = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &before)) return false;
        *slot = reinterpret_cast<void*>(call);
        return VirtualProtect(slot, sizeof(void*), before, &before) != 0;
    }
    static bool Hook(ID3D12GraphicsCommandList* on)
    {
        list = on;
        real = reinterpret_cast<Call>((*reinterpret_cast<void***>(on))[kSlot]);
        return Put(on, &Dispatch);
    }
    static void Unhook()
    {
        if (list) Put(list, real);
        list = nullptr;
        heap = nullptr;
    }
    ~Marks() { Unhook(); }
};
int Cost(const truth::Scene& scene, bool busy, const char* parts = nullptr, bool turns = false)
{
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 77;
    Gpu gpu;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT index = 0; !gpu.device && SUCCEEDED(factory->EnumAdapters1(index, adapter.ReleaseAndGetAddressOf())); ++index)
    {
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gpu.device))))
            std::printf("cost: on %ls\n", desc.Description);
    }
    if (!gpu.device)
    {
        std::printf("SKIPPED: no graphics card\n");
        return 77;
    }
    constexpr uint32_t kTimes = 2 + 2 * scene_feed::movers::Stage::kPasses, kFrames = 6, kTurn = 30, kPasses = scene_feed::movers::Stage::kPasses;
    const uint32_t kRuns = parts ? 120 : 240;
    bool warm = false;
    uint64_t frequency = 0;
    D3D12_QUERY_HEAP_DESC heapDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kTimes, 0};
    ComPtr<ID3D12QueryHeap> times;
    ComPtr<ID3D12Resource> back;
    if (!gpu.CreateObjects() || FAILED(gpu.queue->GetTimestampFrequency(&frequency)) || !frequency
        || FAILED(gpu.device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&times)))
        || !MakeBuffer(gpu.device.Get(), kTimes * 8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, back))
        return Fail("the cost's queue and times");
    struct Size { uint32_t width, height; std::filesystem::path folder; double beside = 0.0; };   // `beside`: the load's dispatches, ms
    std::vector<Size> all;
    if (parts)
    {
        std::error_code failed;
        for (const auto& entry : std::filesystem::directory_iterator(parts, failed))
            if (entry.is_directory()) all.push_back({3840, 2160, entry.path()});
        if (failed || all.empty()) return Fail("no folders with programs there");
        std::sort(all.begin(), all.end(), [](const Size& one, const Size& other) { return one.folder < other.folder; });
    }
    else if (turns) all = {{3840, 2160, {}}, {3840, 2160, {}, 2.5}, {3840, 2160, {}, 0.25}};
    else if (busy) all = {{3840, 2160, {}}, {3840, 2160, {}, 2.5}};
    else all = {{1920, 1080, {}}, {2560, 1440, {}}, {3840, 2160, {}}};
    ComPtr<IDXGIAdapter3> memory;
    adapter.As(&memory);
    const auto held = [&] {
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        return memory && SUCCEEDED(memory->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) ? double(info.CurrentUsage) / 1048576.0 : 0.0;
    };
    std::unique_ptr<Load> load;
    Marks marks;
    ComPtr<ID3D12QueryHeap> marked;
    ComPtr<ID3D12Resource> marksBack;
    if (turns)
    {
        const D3D12_QUERY_HEAP_DESC many{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Marks::kMost, 0};
        if (FAILED(gpu.device->CreateQueryHeap(&many, IID_PPV_ARGS(&marked)))
            || !MakeBuffer(gpu.device.Get(), Marks::kMost * 8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, marksBack)
            || !Marks::Hook(gpu.list.Get()))
            return Fail("the times of every dispatch");
    }
    for (const Size& size : all)
    {
        const std::unique_ptr<Programs> programs = parts ? std::make_unique<Programs>(size.folder) : nullptr;
        load.reset();
        if (size.beside > 0.0)
        {
            load = std::make_unique<Load>();
            if (!load->Start(gpu.device.Get(), size.beside)) return Fail("the load beside it");
            std::printf("beside a load of %.2f ms a dispatch (%u rounds)\n", size.beside, load->Rounds());
        }
        double making = 0.0, before = 0.0, after = 0.0;
        std::vector<Source> images(kFrames), depths(kFrames);
        if (!gpu.Begin()) return Fail("the cost's frames");
        for (uint32_t index = 0; index < kFrames; ++index)
        {
            const truth::Frame& frame = scene.At(20 + index);
            if (!MakeSource(gpu, size.width, size.height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PRESENT, images[index])
                || !MakeSource(gpu, size.width, size.height, DXGI_FORMAT_R32_TYPELESS, kRead, depths[index]))
                return Fail("the cost's textures");
            truth::InRows(size.height, [&](uint32_t y) {
                for (uint32_t x = 0; x < size.width; ++x)
                {
                    const size_t at = size_t(y * kHeight / size.height) * kWidth + x * kWidth / size.width;
                    uint8_t* const to = images[index].Row(y) + size_t(x) * 4;
                    to[0] = to[1] = to[2] = frame.grey[at];
                    to[3] = 255;
                    std::memcpy(depths[index].Row(y) + size_t(x) * 4, &frame.depth[at], sizeof(float));
                }
            });
            Upload(gpu.list.Get(), images[index]);
            Upload(gpu.list.Get(), depths[index]);
        }
        if (!gpu.Finish(false)) return Fail("the cost's upload");
        double median[2]{}, slow[2]{}, passes[kPasses]{};
        const char* why = "";
        if (!compose::Create(gpu.device.Get(), why)) return Fail("the composer on the card");
        std::vector<std::array<double, kTimes / 2>> runs[2];
        std::vector<std::array<double, kPasses>> stops;   // from a pass's end to the next one's begin, and from the last one's to the frame's
        std::vector<std::vector<double>> spans[2];                // `turns`: a frame's marks, in ms from its first
        std::vector<std::array<UINT, 2>> spanGroups[2];
        std::vector<double> cuts[2];   // the frames after a jump back to the first picture: all of it has to be looked at
        auto began = std::chrono::steady_clock::now();
        if (parts) warm = false;   // the card rested while the passes were made
        for (uint32_t run = 0; (!parts && runs[0].size() < kRuns) || runs[1].size() < kRuns; ++run)
        {
            const uint32_t index = run % kFrames, turn = run % kTurn;
            const bool measured = parts || (run / kTurn) % 2 != 0;
            const truth::Frame& frame = scene.At(20 + index);
            live::SceneCapture capture{};
            capture.depth = depths[index].texture.Get();
            capture.depthRead = DXGI_FORMAT_R32_FLOAT;
            capture.depthWidth = size.width;
            capture.depthHeight = size.height;
            capture.depthFresh = capture.reversedKnown = capture.reversed = capture.gameCameraKnown = true;
            capture.depthKey = kDepthKey;
            std::memcpy(capture.gameCamera, frame.camera, sizeof(capture.gameCamera));
            compose::Inputs inputs{};
            inputs.scene = &capture;
            inputs.color = images[index].texture.Get();
            inputs.colorState = D3D12_RESOURCE_STATE_PRESENT;
            inputs.motion = live_policy::MotionSource::ePicture;
            inputs.fill = inputs.fillPicture = inputs.worldNear = inputs.light = inputs.gameCamera = true;
            inputs.movers = measured;
            live::FeedFrame feed{};
            if (!gpu.Begin()) return Fail("a frame on the card");
            // A turn's first frame has nothing to compare with, and its passes no times.
            scene_feed::movers::Stage::times = measured && turn && !turns ? times.Get() : nullptr;
            const UINT asked = scene_feed::movers::Stage::times ? kTimes : 2;
            gpu.list->EndQuery(times.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
            if (turns)
            {
                Marks::heap = marked.Get();
                Marks::count = 0;
                Marks::groups.clear();
                Marks::Mark();
            }
            const bool making1 = busy && measured && making == 0.0;
            if (making1) before = held();
            const auto recording = std::chrono::steady_clock::now();
            const bool recorded = compose::Record(gpu.list.Get(), inputs, feed);
            const double recorded1 = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - recording).count();
            if (making1) making = recorded1;
            // The passes were made just now, and the card had nothing to do for seconds: its warming up begins again (until movers.17 it
            // did not, and the frames alone were timed on a card that had clocked down).
            if (measured && recorded1 > 100.0)
            {
                began = std::chrono::steady_clock::now();
                warm = false;
            }
            gpu.list->EndQuery(times.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
            scene_feed::movers::Stage::times = nullptr;
            if (turns)
            {
                Marks::Mark();
                gpu.list->ResolveQueryData(marked.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, Marks::count, marksBack.Get(), 0);
                Marks::heap = nullptr;
            }
            gpu.list->ResolveQueryData(times.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, asked, back.Get(), 0);
            if (!gpu.Finish(recorded) || !recorded) return Fail("a frame on the card");
            compose::FillReport report{};
            compose::CollectFill(report);
            if (!warm)
            {
                warm = std::chrono::steady_clock::now() - began > std::chrono::milliseconds(parts && &size != all.data() ? 700 : 1500);
                continue;
            }
            if (busy && measured) after = held();
            if (turn < 3 || runs[measured].size() >= kRuns) continue;
            uint64_t* ticks = nullptr;
            const D3D12_RANGE whole{0, asked * sizeof(uint64_t)}, nothing{0, 0};
            if (FAILED(back->Map(0, &whole, reinterpret_cast<void**>(&ticks))) || !ticks) return Fail("the times");
            std::array<double, kTimes / 2> one{};
            for (UINT pair = 0; pair < asked / 2; ++pair)
                one[pair] = double(ticks[pair * 2 + 1] - ticks[pair * 2]) * 1000.0 / double(frequency);
            if (asked == kTimes)
            {
                std::array<double, kPasses> between{};
                for (uint32_t pass = 0; pass < kPasses; ++pass)
                    between[pass] = (double(ticks[pass + 1 < kPasses ? 4 + pass * 2 : 1]) - double(ticks[3 + pass * 2])) * 1000.0 / double(frequency);
                stops.push_back(between);
            }
            back->Unmap(0, &nothing);
            if (turns)
            {
                const D3D12_RANGE written{0, Marks::count * sizeof(uint64_t)};
                if (FAILED(marksBack->Map(0, &written, reinterpret_cast<void**>(&ticks))) || !ticks) return Fail("the dispatches' times");
                std::vector<double> span;
                for (UINT mark = 0; mark < Marks::count; ++mark) span.push_back(double(ticks[mark] - ticks[0]) * 1000.0 / double(frequency));
                marksBack->Unmap(0, &nothing);
                // The frames of a kind have the same dispatches, but for the few that are asked for now and then: those are left out.
                if (spans[measured].empty()) spanGroups[measured] = Marks::groups;
                if (spanGroups[measured] == Marks::groups) spans[measured].push_back(std::move(span));
            }
            runs[measured].push_back(one);
            if (!index) cuts[measured].push_back(one[0]);
        }
        compose::Destroy();
        for (const bool measured : {false, true})
        {
            if (!turns || spans[measured].empty()) continue;
            // For every dispatch how long it waits after the one before and how long it runs; "long": more than 0.2 ms over the least.
            const auto& frames = spans[measured];
            const double share = 1.0 / double(frames.size());
            const size_t last = frames[0].size() - 1;
            double total = 0.0;
            for (const auto& frame : frames) total += frame[last] * share;
            std::printf("SCORE turns %s: %zu frames of %zu dispatches, mean %.3f ms\n", measured ? "with it" : "composer", frames.size(),
                spanGroups[measured].size(), total);
            for (size_t mark = 1; mark <= last; ++mark)
            {
                double mean = 0.0, least = 1e9, most = 0.0, often = 0.0;
                for (const auto& frame : frames) least = (std::min)(least, frame[mark] - frame[mark - 1]);
                for (const auto& frame : frames)
                {
                    const double span = frame[mark] - frame[mark - 1];
                    mean += span * share;
                    most = (std::max)(most, span);
                    often += span > least + 0.2 ? share : 0.0;
                }
                if (mean < 0.03 && often < 0.02) continue;
                if (mark == last) std::printf("    to the frame's end");
                else if (mark % 2 != 0) std::printf("    before dispatch %2zu (%u x %u)", mark / 2 + 1, spanGroups[measured][mark / 2][0], spanGroups[measured][mark / 2][1]);
                else std::printf("    dispatch %2zu (%u x %u)", mark / 2, spanGroups[measured][mark / 2 - 1][0], spanGroups[measured][mark / 2 - 1][1]);
                std::printf(": mean %.3f least %.3f most %.3f ms, long in %.0f of 100 frames\n", mean, least, most, often * 100.0);
            }
        }
        for (const bool measured : {false, true})
        {
            if (runs[measured].empty()) continue;
            const auto ranked = [&runs, measured](size_t column, double share) {
                std::vector<double> values;
                for (const auto& one : runs[measured]) values.push_back(one[column]);
                std::sort(values.begin(), values.end());
                return values[size_t(double(values.size() - 1) * share)];
            };
            median[measured] = ranked(0, 0.5);
            std::sort(cuts[measured].begin(), cuts[measured].end());
            slow[measured] = cuts[measured].empty() ? 0.0 : cuts[measured][cuts[measured].size() / 2];
            if (busy) std::printf("SCORE cost %s: nineteen of twenty under %.3f ms\n", measured ? "with it" : "composer", ranked(0, 0.95));
            for (uint32_t pass = 0; measured && pass < scene_feed::movers::Stage::kPasses; ++pass) passes[pass] = ranked(pass + 1, 0.5);
        }
        if (parts) std::printf("SCORE part %s\n", size.folder.filename().string().c_str());
        else std::printf("SCORE cost %ux%u: composer %.3f ms, with the measured motion %.3f ms: %.3f ms more; on the frames with "
            "everything to look at %.3f and %.3f ms: %.3f ms more\n", size.width, size.height, median[0], median[1],
            median[1] - median[0], slow[0], slow[1], slow[1] - slow[0]);
        if (turns) continue;
        double sum = 0.0;
        for (const double pass : passes) sum += pass;
        static_assert(scene_feed::movers::Stage::kFills == 3);
        std::printf("SCORE cost %ux%u passes: prepare %.3f judge %.3f seek %.3f spread %.3f %.3f settle %.3f take %.3f fill %.3f pick %.3f tidy %.3f %.3f "
            "apply %.3f, together %.3f ms\n", size.width, size.height, passes[0], passes[1], passes[2], passes[3], passes[4],
            passes[5], passes[6], passes[7] + passes[8] + passes[9], passes[10], passes[11], passes[12], passes[13], sum);
        // Between two passes the card finishes the one before it, and may turn to another queue's work.
        std::printf("SCORE cost %ux%u from each pass to the next, mean:", size.width, size.height);
        double waits = 0.0;
        uint32_t longs = 0;
        for (uint32_t pass = 0; pass < kPasses; ++pass)
        {
            double mean = 0.0;
            for (const auto& between : stops)
            {
                mean += between[pass] / double(stops.size());
                longs += between[pass] > 0.5 ? 1u : 0u;
            }
            waits += mean;
            std::printf(" %.3f", mean);
        }
        std::printf(", together %.3f ms; %.2f a frame longer than half a millisecond\n", waits, stops.empty() ? 0.0 : double(longs) / double(stops.size()));
        if (busy) std::printf("SCORE cost making the passes took %.0f ms; video memory %.0f MB before, %.0f MB after\n", making, before, after);
    }
    if (gpu.done) CloseHandle(gpu.done);
    return 0;
}

// The motion without vectors of the game's, as composed and with what moves measured, written to files.
int Dump(Game& game)
{
    Source none;
    for (const bool measured : {false, true})
    {
        const char* why = "";
        if (!compose::Create(game.gpu.device.Get(), why)) return Fail("the composer");
        Tallies tallies;
        uint32_t looked = 0;
        const bool ran = RunMoving(game, none, Given::eNothing, measured, tallies, looked);
        compose::Destroy();
        if (!ran) return Fail("the motion to write");
        Show(measured ? "written: measured" : "written: composed", tallies);
    }
    return 0;
}

int Run(bool choice, bool moving, bool measured, bool cost, bool busy, const char* parts, const char* with, bool turns)
{
    const std::unique_ptr<Programs> programs = with ? std::make_unique<Programs>(with) : nullptr;
    if (!EncodingHolds()) return Fail("a vector stored and read again is another");
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    Game game;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))
        || FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&game.gpu.device))))
    {
        std::printf("SKIPPED: no D3D12 device on WARP\n");
        return 77;
    }
    if (!game.gpu.CreateObjects() || !game.Create()) return Fail("queue, list, fence and the game's textures");
    const auto started = std::chrono::steady_clock::now();
    game.scene.Make();
    std::printf("the scene: %u frames of %ux%u in %.1f s\n", truth::kFrames, kWidth, kHeight,
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    SceneHolds(game.scene);
    if (g_failures) return Fail("the scene does not hold, so nothing measured with it would");

    int result = 0;
    if (choice) result = Choice(game);
    if (!result && moving) result = Moving(game, false);
    if (!result && measured) result = Moving(game, true);
    if (!result && cost) result = Cost(game.scene, false);
    if (!result && busy) result = Cost(game.scene, true);
    if (!result && parts) result = Cost(game.scene, false, parts);
    if (!result && turns) result = Cost(game.scene, false, nullptr, true);
    if (!result && g_dump) result = Dump(game);
    compose::Destroy();
    if (game.gpu.done) CloseHandle(game.gpu.done);
    std::printf("%d failed, %d not met yet%s, %.1f s\n", g_failures, g_unmet, g_targets ? " (asked for: --targets)" : "",
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    return result ? result : g_failures || (g_targets && g_unmet) ? 1 : 0;
}
}

int main(int argc, char** argv)
{
    bool choice = false, moving = false, measured = false, cost = false, busy = false, turns = false;
    const char* parts = nullptr;
    const char* with = nullptr;
    for (int index = 1; index < argc; ++index)
    {
        if (!std::strcmp(argv[index], "--choice")) choice = true;
        else if (!std::strcmp(argv[index], "--moving")) moving = true;
        else if (!std::strcmp(argv[index], "--measured")) measured = true;
        else if (!std::strcmp(argv[index], "--cost")) cost = true;
        else if (!std::strcmp(argv[index], "--busy")) busy = true;
        else if (!std::strcmp(argv[index], "--turns")) turns = true;
        else if (!std::strcmp(argv[index], "--parts") && index + 1 < argc) parts = argv[++index];
        else if (!std::strcmp(argv[index], "--with") && index + 1 < argc) with = argv[++index];
        else if (!std::strcmp(argv[index], "--targets")) g_targets = true;
        else if (!std::strcmp(argv[index], "--dump") && index + 1 < argc) g_dump = argv[++index];
        else
        {
            std::printf("--choice, --moving, --measured (all three without any), --cost, --busy, --parts <folder>, --with <folder>, --turns, --targets, --dump <folder>\n");
            return 2;
        }
    }
    if (!choice && !moving && !measured && !cost && !busy && !parts && !turns && !g_dump) choice = moving = measured = true;
    return Run(choice, moving, measured, cost, busy, parts, with, turns);
}
