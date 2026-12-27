// router.1, router.2: the production dlss_memory.cpp on Windows' own software device (WARP): a stand-in for NVIDIA's runtime asks the callbacks in
// the parameter object for the pieces that a small Ray Reconstruction network would, and the pictures that one network hands to the next are read back.
#include "dlss_memory.h"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace
{
using Microsoft::WRL::ComPtr;
unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{
    ++checks;
    failures += !ok;
    std::cout << (ok ? "PASS " : "FAIL ") << text << '\n';
}

struct Parameters final : NVSDK_NGX_Parameter
{
    std::map<std::string, void*> pointers;
    std::map<std::string, ID3D12Resource*> resources;
    std::map<std::string, unsigned> numbers;
    void Set(const char*, unsigned long long) override {}
    void Set(const char*, float) override {}
    void Set(const char*, double) override {}
    void Set(const char* name, unsigned int value) override { numbers[name] = value; }
    void Set(const char* name, int value) override { numbers[name] = static_cast<unsigned>(value); }
    void Set(const char*, ID3D11Resource*) override {}
    void Set(const char* name, ID3D12Resource* value) override { resources[name] = value; }
    void Set(const char* name, void* value) override { pointers[name] = value; }
    NVSDK_NGX_Result Get(const char*, unsigned long long*) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, float*) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, double*) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, unsigned int*) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, int*) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, ID3D11Resource**) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, ID3D12Resource**) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char* name, void** value) const override
    {
        const auto found = pointers.find(name);
        if (found == pointers.end()) return NVSDK_NGX_Result_Fail;
        *value = found->second;
        return NVSDK_NGX_Result_Success;
    }
    void Reset() override {}
};

ComPtr<ID3D12Device> gDevice;
unsigned gTheirs = 0, gTheirReleases = 0;
uint64_t gNow = 1000;
// Streamline's.
void NVSDK_CONV Theirs(D3D12_RESOURCE_DESC* desc, int state, CD3DX12_HEAP_PROPERTIES* heap, ID3D12Resource** out)
{
    ++gTheirs;
    gDevice->CreateCommittedResource(reinterpret_cast<const D3D12_HEAP_PROPERTIES*>(heap), D3D12_HEAP_FLAG_NONE, desc, static_cast<D3D12_RESOURCE_STATES>(state),
        nullptr, IID_PPV_ARGS(out));
}
void NVSDK_CONV TheirRelease(IUnknown* resource) { ++gTheirReleases; resource->Release(); }

struct Wanted { bool buffer; uint64_t width; uint32_t height; DXGI_FORMAT format; };
constexpr uint32_t kOutput = 1920, kOutputHeight = 1080;
std::vector<Wanted> RowOf(uint64_t width, uint32_t height, uint64_t buffer, bool made)
{
    std::vector<Wanted> row{{false, 2880, 1620, DXGI_FORMAT_R16G16B16A16_FLOAT}, {false, 2880, 1620, DXGI_FORMAT_R16G16B16A16_FLOAT}};
    if (made)
    {
        row.push_back({false, 1440, 810, DXGI_FORMAT_R10G10B10A2_UNORM});
        row.push_back({false, 720, 405, DXGI_FORMAT_R10G10B10A2_UNORM});
        row.push_back({false, 1, 1, DXGI_FORMAT_R16_FLOAT});
        row.push_back({false, 1, 1, DXGI_FORMAT_R16_FLOAT});
    }
    row.push_back({false, width, height, DXGI_FORMAT_R8G8B8A8_SNORM});
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT,
             DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) row.push_back({false, width, height, format});
    row.push_back({true, buffer, 1, DXGI_FORMAT_UNKNOWN});
    return row;
}
// first.1: Ray Reconstruction's runtime keeps the first callbacks it gets, in a Create, and never looks for others.
bool gKeepsFirst = false;
void *gFirstAlloc = nullptr, *gFirstRelease = nullptr;
void* CallbackOf(const Parameters& parameters, const char* name, void*& first)
{
    void* callback = nullptr;
    parameters.Get(name, &callback);
    if (!gKeepsFirst) return callback;
    if (!first) first = callback;
    return first;
}
// What NVIDIA's runtime does within a call.
std::vector<ID3D12Resource*> Ask(const Parameters& parameters, const std::vector<Wanted>& row, D3D12_HEAP_TYPE type = D3D12_HEAP_TYPE_DEFAULT)
{
    std::vector<ID3D12Resource*> pieces;
    void* const callback = CallbackOf(parameters, NVSDK_NGX_Parameter_ResourceAllocCallback, gFirstAlloc);
    CallbackOf(parameters, NVSDK_NGX_Parameter_ResourceReleaseCallback, gFirstRelease);
    for (const Wanted& wanted : row)
    {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = wanted.buffer ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = wanted.width;
        desc.Height = wanted.height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = wanted.format;
        desc.SampleDesc.Count = 1;
        desc.Layout = wanted.buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = type == D3D12_HEAP_TYPE_DEFAULT ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = type;
        ID3D12Resource* piece = nullptr;
        reinterpret_cast<PFN_NVSDK_NGX_D3D12_ResourceAllocCallback>(callback)(&desc, type == D3D12_HEAP_TYPE_DEFAULT
            ? (wanted.buffer ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS) : D3D12_RESOURCE_STATE_GENERIC_READ,
            reinterpret_cast<CD3DX12_HEAP_PROPERTIES*>(&heap), &piece);
        pieces.push_back(piece);
    }
    return pieces;
}
void Give(const Parameters& parameters, std::vector<ID3D12Resource*>& pieces)
{
    void* const callback = CallbackOf(parameters, NVSDK_NGX_Parameter_ResourceReleaseCallback, gFirstRelease);
    for (ID3D12Resource* const piece : pieces) reinterpret_cast<PFN_NVSDK_NGX_ResourceReleaseCallback>(callback)(piece);
    pieces.clear();
}
bool All(const std::vector<ID3D12Resource*>& pieces)
{
    for (ID3D12Resource* const piece : pieces) if (!piece) return false;
    return !pieces.empty();
}

struct Runner
{
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> upload, readback;
    uint64_t value = 0;
    static constexpr UINT64 kBytes = 2880ull * 8 / 256 * 256 * 1620 + (1 << 20);
    bool Open()
    {
        const D3D12_COMMAND_QUEUE_DESC direct{D3D12_COMMAND_LIST_TYPE_DIRECT};
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = kBytes;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD}, back{D3D12_HEAP_TYPE_READBACK};
        return SUCCEEDED(gDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
            && SUCCEEDED(gDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
            && SUCCEEDED(gDevice->CreateCommandQueue(&direct, IID_PPV_ARGS(&queue))) && SUCCEEDED(gDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))
            && SUCCEEDED(gDevice->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))
            && SUCCEEDED(gDevice->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
    }
    bool Run()
    {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++value);
        fence->SetEventOnCompletion(value, nullptr);
        return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr));
    }
    static UINT PixelBytes(DXGI_FORMAT format) { return format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : format == DXGI_FORMAT_R16_FLOAT ? 2 : 4; }
    D3D12_TEXTURE_COPY_LOCATION Laid(ID3D12Resource* buffer, const D3D12_RESOURCE_DESC& desc)
    {
        D3D12_TEXTURE_COPY_LOCATION location{};
        location.pResource = buffer;
        location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        location.PlacedFootprint.Footprint = {desc.Format, static_cast<UINT>(desc.Width), desc.Height, 1, (static_cast<UINT>(desc.Width) * PixelBytes(desc.Format) + 255) / 256 * 256};
        return location;
    }
    // Writes one 16-bit word all over a picture; `slope`: across it, from 0 to 1 as halves.
    bool Fill(uintptr_t network, size_t index, uint16_t word, bool slope = false)
    {
        ComPtr<ID3D12Resource> picture;
        picture.Attach(dlss_memory::testing::See(network, index, D3D12_RESOURCE_STATE_COPY_DEST));
        if (!picture) return false;
        const D3D12_RESOURCE_DESC desc = picture->GetDesc();
        D3D12_TEXTURE_COPY_LOCATION from = Laid(upload.Get(), desc), to{};
        to.pResource = picture.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        uint8_t* data = nullptr;
        if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&data)))) return false;
        const UINT words = static_cast<UINT>(desc.Width) * PixelBytes(desc.Format) / 2, pitch = from.PlacedFootprint.Footprint.RowPitch;
        for (UINT y = 0; y != desc.Height; ++y)
        {
            auto* const row = reinterpret_cast<uint16_t*>(data + size_t(pitch) * y);
            for (UINT x = 0; x != words; ++x) row[x] = slope ? Half((x / 4 + 0.5f) / static_cast<float>(desc.Width)) : word;
        }
        upload->Unmap(0, nullptr);
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        return Run();
    }
    // The words of a pixel in the middle.
    std::vector<uint16_t> Read(uintptr_t network, size_t index)
    {
        ComPtr<ID3D12Resource> picture;
        picture.Attach(dlss_memory::testing::See(network, index, D3D12_RESOURCE_STATE_COPY_SOURCE));
        if (!picture) return {};
        const D3D12_RESOURCE_DESC desc = picture->GetDesc();
        D3D12_TEXTURE_COPY_LOCATION to = Laid(readback.Get(), desc), from{};
        from.pResource = picture.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        if (!Run()) return {};
        const uint8_t* data = nullptr;
        if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&data))))) return {};
        const UINT bytes = PixelBytes(desc.Format);
        std::vector<uint16_t> words(bytes / 2);
        memcpy(words.data(), data + size_t(to.PlacedFootprint.Footprint.RowPitch) * (desc.Height / 2) + size_t(desc.Width / 2) * bytes, bytes);
        const D3D12_RANGE none{};
        readback->Unmap(0, &none);
        return words;
    }
    static uint16_t Half(float value)
    {
        if (value <= 0.0f) return 0;
        int exponent = 0;
        const float part = std::frexp(value, &exponent);
        return static_cast<uint16_t>(((exponent + 14) << 10) + std::lround((part * 2.0f - 1.0f) * 1024.0f));
    }
    static float FromHalf(uint16_t half) { return std::ldexp(1.0f + (half & 1023) / 1024.0f, ((half >> 10) & 31) - 15); }
};
Runner gRunner;

// ---- An evaluation of a network, by the stand-in: at another size it asks for its row again. ----
struct Fake { uint64_t width = 0; std::vector<ID3D12Resource*> pieces; unsigned starts = 0, evaluations = 0; bool blank = true; };
std::map<uintptr_t, Fake> gNetworks;
NVSDK_NGX_Result NVSDK_CONV FakeEvaluate(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters, PFN_NVSDK_NGX_ProgressCallback)
{
    const auto& given = static_cast<const Parameters&>(*parameters);
    Fake& network = gNetworks[reinterpret_cast<uintptr_t>(handle)];
    const auto number = [&](const char* name) { const auto found = given.numbers.find(name); return found == given.numbers.end() ? 0u : found->second; };
    const unsigned width = number(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width), height = number(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height);
    for (const char* const name : {NVSDK_NGX_Parameter_Color, NVSDK_NGX_Parameter_Depth, NVSDK_NGX_Parameter_MotionVectors, NVSDK_NGX_Parameter_Output,
             NVSDK_NGX_Parameter_GBuffer_Normals, NVSDK_NGX_Parameter_GBuffer_Roughness})
    {
        const auto found = given.resources.find(name);
        network.blank &= found != given.resources.end() && found->second && found->second->GetDesc().Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE
            && found->second->GetDesc().Width >= width;
    }
    if (network.width != width)
    {
        Give(given, network.pieces);
        network.pieces = Ask(given, RowOf(width, height, 12ull << 20, false));
        network.width = width;
    }
    network.starts += number(NVSDK_NGX_Parameter_Reset) != 0;
    ++network.evaluations;
    return NVSDK_NGX_Result_Success;
}
}

int main()
{
    using namespace dlss_memory;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)))
        || FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gDevice))) || !gRunner.Open())
    {
        std::cout << "FAIL no software device\n";
        return 2;
    }
    testing::SetClock([]() noexcept { return gNow; });
    Parameters parameters;
    void* const theirs = reinterpret_cast<void*>(&Theirs);
    void* const theirRelease = reinterpret_cast<void*>(&TheirRelease);
    parameters.pointers = {{NVSDK_NGX_Parameter_ResourceAllocCallback, theirs}, {NVSDK_NGX_Parameter_ResourceReleaseCallback, theirRelease}};
    const auto back = [&] { return parameters.pointers[NVSDK_NGX_Parameter_ResourceAllocCallback] == theirs
        && parameters.pointers[NVSDK_NGX_Parameter_ResourceReleaseCallback] == theirRelease; };
    constexpr uintptr_t kGame = 0x1000, kFirst = 0x2000, kSecond = 0x3000, kThird = 0x4000;
    constexpr uint64_t kBuffer = 12ull << 20;
    ID3D12GraphicsCommandList* const list = gRunner.list.Get();
    const auto make = [&](uintptr_t handle, uint32_t width, uint32_t height)
    {
        Scope scope(&parameters, list, true, kOutput);
        gNetworks[handle] = {width, Ask(parameters, RowOf(width, height, kBuffer, true))};
        scope.Made(handle);
        return All(gNetworks[handle].pieces);
    };
    {
        Scope scope(&parameters, list, true, kOutput);
        Check(!back(), "a Create of the mod's has its own callbacks");
        std::vector<ID3D12Resource*> upload = Ask(parameters, {{true, 65536, 1, DXGI_FORMAT_UNKNOWN}}, D3D12_HEAP_TYPE_UPLOAD);
        Check(All(upload) && gTheirs == 1, "what has no place comes from the callback before");
        Give(parameters, upload);
    }
    Check(back() && gTheirReleases == 1 && !Read().networks, "then the game's are back, and a Create without a handle leaves nothing");
    Check(make(kFirst, 1280, 720) && Known(kFirst) && Read().placed == 15 && !Read().others, "every piece of a network has its place");
    Check(!WarmUp(list, &FakeEvaluate, kGame, &parameters, 1280, 720, kOutput, kOutputHeight, 0) && !HandOver(list, kGame, kFirst), "one that is not known is not touched");

    // The first is evaluated some times, the second gets ready at another size.
    const auto evaluate = [&](uintptr_t handle, unsigned count)
    {
        for (unsigned i = 0; i != count; ++i) { Scope scope(&parameters, handle); scope.Done(true); }
    };
    const auto warm = [&](uintptr_t handle, uint32_t width, uint32_t height)
    {
        bool good = true;
        for (uint32_t n = 0; n != kWarmUps; ++n) good &= WarmUp(list, &FakeEvaluate, handle, &parameters, width, height, kOutput, kOutputHeight, n) && gRunner.Run();
        return good;
    };
    evaluate(kFirst, 6);
    Check(make(kSecond, 1152, 648) && !HandOver(list, kFirst, kSecond), "one that has not been evaluated yet takes nothing over");
    Check(warm(kSecond, 1152, 648) && gNetworks[kSecond].evaluations == 2 && gNetworks[kSecond].starts == 1 && gNetworks[kSecond].blank,
        "two evaluations of blank pictures, the first of which starts over");
    Check(back() && !parameters.resources[NVSDK_NGX_Parameter_Color], "and nothing of them is left behind");

    // Pictures 0 and 1 are the large ones, 2 has ten bits, 3 to 5 are of the render size, 6 and 7 a pixel each.
    const auto fill = [&](uintptr_t handle, uint16_t base)
    {
        bool good = true;
        for (const size_t index : {size_t(0), size_t(1), size_t(2), size_t(4), size_t(6), size_t(7)}) good &= gRunner.Fill(handle, index, static_cast<uint16_t>(base + index));
        return good && gRunner.Fill(handle, 3, 0x4040) && gRunner.Fill(handle, 5, 0, true);
    };
    const auto is = [&](uintptr_t handle, size_t index, uint16_t word)
    {
        const std::vector<uint16_t> words = gRunner.Read(handle, index);
        for (const uint16_t each : words) if (each != word) return false;
        return !words.empty();
    };
    Check(fill(kFirst, 0x3800) && fill(kSecond, 0x3400) && is(kFirst, 1, 0x3801) && is(kSecond, 0, 0x3400), "each has pictures of its own");
    Check(HandOver(list, kFirst, kSecond) && gRunner.Run(), "the first hands on to the second");
    // Six evaluations and two: both wrote the same one of the pair last.
    Check(is(kSecond, 0, 0x3800) && is(kSecond, 1, 0x3801) && is(kSecond, 2, 0x3802) && is(kSecond, 6, 0x3806) && is(kSecond, 7, 0x3807), "those of the output's size are the first one's");
    Check(is(kSecond, 4, 0x3804) && is(kSecond, 3, 0x4040), "and those of the render size, with and without a sign");
    const std::vector<uint16_t> middle = gRunner.Read(kSecond, 5);
    Check(!middle.empty() && std::abs(Runner::FromHalf(middle[0]) - (576 + 0.5f) / 1152.0f) < 0.001f, "resized between the pixels");
    Check(is(kFirst, 0, 0x3800) && is(kFirst, 1, 0x3801), "the first one keeps its own");

    // full.1: each way to rest, and what it knows is there afterwards.
    for (const testing::Rest way : {testing::Rest::eNot, testing::Rest::eLow, testing::Rest::ePull, testing::Rest::eEvict})
    {
        testing::SetRest(way, false);
        Rests(kFirst);
        gNow += 6000;
        Collect();
        const bool rested = Read().resting == (way == testing::Rest::eNot ? 0u : 1u);
        Check(rested && Wake(kFirst) && !Read().resting && is(kFirst, 0, 0x3800) && is(kFirst, 2, 0x3802) && is(kFirst, 6, 0x3806), "it keeps what it knows when it rests");
    }
    testing::SetRest(testing::Rest::ePull, false);

    // Back the other way after an odd number: what was written last goes to the other one of the pair.
    evaluate(kSecond, 5);
    Rests(kFirst);
    Check(!Read().resting, "one that has just gone keeps its memory");
    gNow += 4000;
    Collect();
    Check(!Read().resting, "and still after seconds without a frame: the GPU can be at work with it");
    evaluate(kSecond, 8);
    Collect();
    Check(Read().resting == 1 && Read().restingBytes > (uint64_t(1) << 20) && !Read().waiting, "then it goes off the card first, and what a hand-over used is gone");
    Check(!WarmUp(list, &FakeEvaluate, kFirst, &parameters, 1216, 684, kOutput, kOutputHeight, 0), "it is not evaluated before it wakes");
    Check(Ready(kFirst) && Ready(kGame) && !Read().resting && !Read().restingBytes && Wake(kFirst) && !Wake(kGame) && warm(kFirst, 1216, 684) && gNetworks[kFirst].width == 1216, "it gets its memory back, and another size");
    Check(fill(kSecond, 0x3400) && fill(kFirst, 0x3000) && HandOver(list, kSecond, kFirst) && gRunner.Run(), "and takes over again");
    // The second has 15 evaluations, the first 8.
    Check(is(kFirst, 0, 0x3401) && is(kFirst, 1, 0x3400) && is(kFirst, 2, 0x3402) && is(kFirst, 6, 0x3407) && is(kFirst, 7, 0x3406), "each of a pair where the other network looks for it");

    // A network that got pieces from one that was released: it is not known where they are.
    {
        Scope scope(&parameters, list, true, kOutput);
        const std::vector<Wanted> row = RowOf(1280, 720, kBuffer, true);
        gNetworks[kThird] = {1280, Ask(parameters, std::vector<Wanted>(row.begin() + 6, row.end()))};
        scope.Made(kThird);
    }
    Check(!Known(kThird) && !HandOver(list, kFirst, kThird), "one that did not ask for everything itself takes nothing over");
    {
        Scope scope(&parameters, kThird);
        Give(parameters, gNetworks[kThird].pieces);
    }
    Released(kThird);
    // The rest goes, without another callback.
    parameters.pointers.erase(NVSDK_NGX_Parameter_ResourceAllocCallback);
    parameters.pointers.erase(NVSDK_NGX_Parameter_ResourceReleaseCallback);
    {
        Scope scope(&parameters, kFirst);
        std::vector<ID3D12Resource*> own = Ask(parameters, {{true, 65536, 1, DXGI_FORMAT_UNKNOWN}}, D3D12_HEAP_TYPE_UPLOAD);
        Check(All(own), "without another callback the mod makes it");
        Give(parameters, own);
        Give(parameters, gNetworks[kFirst].pieces);
        Give(parameters, gNetworks[kSecond].pieces);
    }
    Check(!parameters.pointers[NVSDK_NGX_Parameter_ResourceAllocCallback] && !parameters.pointers[NVSDK_NGX_Parameter_ResourceReleaseCallback], "and none is left behind");
    Released(kFirst);
    Released(kSecond);
    gNow += 4000;
    Collect();
    Check(Read().waiting != 0, "what is given back stays while the GPU can be at work with it");
    gNow += 4000;
    Collect();
    Check(!Read().networks && !Read().waiting && Read().handOvers == 2, "nothing stays when the last one goes");
    // first.1: a runtime that keeps the first callbacks it gets. The game's own network comes first, in a Scope.
    const auto begin = [&](bool others)
    {
        testing::Reset();
        gNetworks.clear();
        gKeepsFirst = true;
        gFirstAlloc = gFirstRelease = nullptr;
        gTheirs = gTheirReleases = 0;
        parameters.pointers.clear();
        if (others) parameters.pointers = {{NVSDK_NGX_Parameter_ResourceAllocCallback, theirs}, {NVSDK_NGX_Parameter_ResourceReleaseCallback, theirRelease}};
    };
    const std::vector<Wanted> single{{true, 65536, 1, DXGI_FORMAT_UNKNOWN}};
    begin(true);
    Check(make(kGame, 1280, 720) && Known(kGame) && HandsOver() && !gTheirs && back(), "the game's own network has its pieces in places of the mod's");
    {
        std::vector<ID3D12Resource*> piece = Ask(parameters, single);
        const bool asked = All(piece) && gTheirs == 1;
        Give(parameters, piece);
        Check(asked && gTheirReleases == 1, "what the runtime asks for outside of a call of the mod's goes to Streamline, and back to it");
    }
    evaluate(kGame, 6);
    Check(make(kSecond, 1152, 648) && warm(kSecond, 1152, 648) && fill(kGame, 0x3800) && fill(kSecond, 0x3400) && HandOver(list, kGame, kSecond) && gRunner.Run()
        && is(kSecond, 0, 0x3800) && is(kSecond, 2, 0x3802), "and hands on to the next one at the very first change");
    Give(parameters, gNetworks[kGame].pieces);
    Released(kGame);
    const uint32_t waiting = Read().waiting;
    Collect();
    const bool stayed = waiting != 0 && Read().waiting == waiting;
    Collect(true);
    Check(stayed && !Read().waiting && gTheirs == 1, "what it gives back goes at once when the GPU is done");
    Give(parameters, gNetworks[kSecond].pieces);
    Released(kSecond);
    Collect(true);
    // Another program was there before the mod: nothing can be handed over, and one network is made for each size.
    begin(true);
    { std::vector<ID3D12Resource*> piece = Ask(parameters, single); Give(parameters, piece); }
    Check(make(kGame, 1280, 720) && !Known(kGame) && !HandsOver() && !GotOthers(kGame) && !Read().placed && gTheirs == 16, "with another program first the mod knows nothing, and says so");
    evaluate(kGame, 6);
    Check(make(kSecond, 1152, 648) && !GotOthers(kSecond) && !HandOver(list, kGame, kSecond), "no other one is made in place of the next, and nothing is handed over");
    Rests(kGame);
    evaluate(kSecond, 8);
    gNow += 5000;
    Collect();
    Check(!Read().resting && Ready(kGame), "one without memory of the mod's has none to give");
    Give(parameters, gNetworks[kGame].pieces);
    Give(parameters, gNetworks[kSecond].pieces);
    Released(kGame);
    Released(kSecond);
    Check(gTheirReleases == gTheirs && !Read().waiting, "and all of it goes back to Streamline");
    // stock.1: without the dynamic mode a network is made as it is without the mod, but the mod is asked first and can have the next one.
    begin(true);
    Want(false);
    Check(make(kGame, 1280, 720) && back() && !Read().networks && !Read().placed && gTheirs == 15 && gFirstAlloc && gFirstAlloc != theirs, "its memory is Streamline's, and the mod stands in front");
    Check(!Known(kGame) && !HandsOver() && !GotOthers(kGame) && Ready(kGame), "no network hands anything on");
    GiveUp();
    Want(true);
    Check(HandsOver() && make(kSecond, 1152, 648) && Known(kSecond) && gTheirs == 15 && warm(kSecond, 1152, 648) && !HandOver(list, kGame, kSecond), "with it the next one is the mod's; the change to it is the last that starts over");
    Give(parameters, gNetworks[kGame].pieces);
    Give(parameters, gNetworks[kSecond].pieces);
    Released(kGame);
    Released(kSecond);
    Collect(true);
    begin(false);
    Want(false);
    { Scope scope(&parameters, list, true, kOutput); Check(!parameters.pointers[NVSDK_NGX_Parameter_ResourceAllocCallback], "where nobody has a say the mod has none either"); }
    begin(true);
    { std::vector<ID3D12Resource*> piece = Ask(parameters, single); Give(parameters, piece); }
    Check(make(kGame, 1280, 720) && !HandsOver(), "and behind another program again");
    Give(parameters, gNetworks[kGame].pieces);
    Released(kGame);
    // A runtime that starts anew asks the mod: from then on it works.
    gFirstAlloc = gFirstRelease = nullptr;
    Check(make(kThird, 1280, 720) && Known(kThird) && HandsOver(), "a runtime that begins anew is the mod's again");
    GiveUp();
    Check(!HandsOver() && !GotOthers(kThird), "it can be given up");
    Give(parameters, gNetworks[kThird].pieces);
    Released(kThird);
    Collect(true);
    // No other program at all: outside of a call the mod makes the piece on the device of the networks there are.
    begin(false);
    Check(make(kGame, 1280, 720) && Known(kGame), "without another program as well");
    {
        std::vector<ID3D12Resource*> piece = Ask(parameters, single);
        Check(All(piece), "and the runtime gets what it asks for outside of a call");
        Give(parameters, piece);
    }
    Give(parameters, gNetworks[kGame].pieces);
    Released(kGame);
    Collect(true);
    Check(!Read().networks && !Read().waiting, "nothing stays");
    Check(gDevice->GetDeviceRemovedReason() == S_OK, "and the device is well");
    testing::Reset();
    std::cout << checks - failures << '/' << checks << " checks passed\n";
    return failures ? 1 : 0;
}
