#pragma once
// SceneFeed live, the composer's last stage (movers.17): the motion of what moves of itself, measured in the picture and written
// over the composed one where that does not explain it. What each pass does is written at the top of shaders/movers.hlsl.
//
// Used by live_compose.cpp alone, under the composer's lock, and recorded into the composer's list behind everything else it
// does: the stage sets its own root signature and descriptor heap. It keeps the reduced picture and nearness of the frame before
// and the tiles' motions; a frame that does not follow the last one recorded here only makes them.
#include "scene_feed_dxbc/movers.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

namespace scene_feed::movers
{
using Microsoft::WRL::ComPtr;

// What the composer has when it calls: textures at rest (NON_PIXEL_SHADER_RESOURCE), and the fill's buffer in COMMON.
struct Frame
{
    ID3D12Resource* depth = nullptr;          // the composed depth and motion, the output's size
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* motionScreen = nullptr;   // the presented image's way up, or none
    ID3D12Resource* luma = nullptr;           // this frame's
    ID3D12Resource* vectors = nullptr;        // the game's, where the motion was made from them; else none
    DXGI_FORMAT vectorFormat = DXGI_FORMAT_R16G16_FLOAT;
    uint32_t vectorWidth = 0, vectorHeight = 0, vectorLeft = 0, vectorTop = 0;
    bool vectorMarker = false, vectorFlipped = false;   // live_policy::Decode's
    uint32_t vectorCurve = 0;
    float decode[4]{};                        // the bias, and output pixels to one
    ID3D12Resource* models = nullptr;         // the fill's buffer: whether there is a camera this frame, and the last round's model
    uint32_t modelWords = 0;
    uint32_t width = 0, height = 0, lumaWidth = 0, lumaHeight = 0;
    bool reversed = false;                    // the depth's near end is 1
    bool follows = false;                     // the picture before this one is the last frame's
    float jitterX = 0.0f, jitterY = 0.0f;     // compose::Inputs::jitterStep, output pixels
    uint32_t block = 0;                       // the composer's block of descriptors and constants, free for this frame
    uint64_t number = 0;                      // the composer's frame
};

class Stage
{
public:
    static constexpr uint32_t kMostAcross = 640, kTile = 6, kLeastAcross = 64, kLeastDown = 36, kBlock = 2, kFills = 3, kPasses = 11 + kFills;
#if defined(MFG_SCENEFEED_TESTING)
    // The cost test's: two times for every pass, from this heap's third on.
    inline static ID3D12QueryHeap* times = nullptr;
    // And its other programs, in Pipeline's order: a pass with a part left out says what that part takes.
    static constexpr uint32_t kPrograms = 10;
    inline static D3D12_SHADER_BYTECODE instead[kPrograms]{};
#endif

    // What it is made with, when it is first asked for: a game without the scene's depth never does.
    void Offer(ID3D12Device* device, PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize, uint32_t blocks)
    {
        offered_ = device;
        serialize_ = serialize;
        blocks_ = blocks;
    }
    // True once after its passes could not be made; it is not tried again.
    bool TakeRefusal() noexcept { return std::exchange(refusal_, false); }

    // The rest, once the passes are made.
    bool Create(ID3D12Device* device, uint32_t blocks)
    {
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.NumDescriptors = blocks * kPasses * (kViews + kUnordered);
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&heap_)))) return false;
        descriptorSize_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_HEAP_PROPERTIES upload{};
        upload.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = uint64_t(blocks) * kConstantsBytes;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* mapped = nullptr;
        const D3D12_RANGE noRead{0, 0};
        if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(&constants_)))
            || FAILED(constants_->Map(0, &noRead, &mapped)) || !mapped)
            return false;
        mapped_ = static_cast<uint8_t*>(mapped);
        D3D12_HEAP_PROPERTIES own{};
        own.Type = D3D12_HEAP_TYPE_DEFAULT;
        buffer.Width = kTallyBytes;
        buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&own, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&tally_))))
            return false;
        device_ = device;
        return true;
    }

    // The caller has waited for the device to be done with it.
    void Destroy() noexcept
    {
        if (constants_ && mapped_) constants_->Unmap(0, nullptr);
        *this = Stage{};
    }

    // The textures for a luma of this size. `retire` takes one the device may still read. False: the frame goes without the stage.
    // Allocations only, before the frame's first command.
    template <typename Retire>
    bool Ensure(uint32_t lumaWidth, uint32_t lumaHeight, Retire retire)
    {
        const uint32_t step = (std::max)(1u, (lumaWidth + kMostAcross - 1) / kMostAcross);
        const uint32_t width = lumaWidth / step, height = lumaHeight / step;
        if (width < kLeastAcross || height < kLeastDown) return false;
        if (!device_)
        {
            // The driver takes seconds over the passes, and the game stood still for them (6.7 s in Subnautica, 27 Dec 2026). They
            // are made on a thread of their own, once; until then the frames go without the stage.
            if (!making_)
            {
                if (!offered_) return false;
                making_ = std::make_unique<Making>();
                making_->device = std::exchange(offered_, nullptr);
                try
                {
                    making_->thread = std::thread([making = making_.get(), serialize = serialize_] {
                        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                        making->good = Make(*making, serialize);
                        making->done.store(true, std::memory_order_release);
                    });
                }
                catch (const std::system_error&)
                {
                    making_->done = true;
                }
#if defined(MFG_SCENEFEED_TESTING)
                if (making_->thread.joinable()) making_->thread.join();   // the tests count their frames from the first
#endif
            }
            if (!making_->done.load(std::memory_order_acquire)) return false;
            const std::unique_ptr<Making> made = std::move(making_);
            if (made->thread.joinable()) made->thread.join();
            root_ = made->root;
            std::copy(std::begin(made->pipelines), std::end(made->pipelines), pipelines_);
            if (!made->good || !Create(made->device.Get(), blocks_))
            {
                Destroy();
                refusal_ = true;
                return false;
            }
        }
        if (shade_[0] && lumaWidth == lumaWidth_ && lumaHeight == lumaHeight_) return true;
        const uint32_t tilesX = (width + kTile - 1) / kTile, tilesY = (height + kTile - 1) / kTile;
        const uint32_t blocksX = (tilesX + kBlock - 1) / kBlock, blocksY = (tilesY + kBlock - 1) / kBlock;
        struct Wanted { ComPtr<ID3D12Resource>* kept; uint32_t width, height; DXGI_FORMAT format; };
        const Wanted wanted[] = {{&shade_[0], width, height, kShade}, {&shade_[1], width, height, kShade},
            {&nearness_[0], width, height, kNearness}, {&nearness_[1], width, height, kNearness},
            {&tiles_[0], tilesX, tilesY, kChoice}, {&tiles_[1], tilesX, tilesY, kChoice}, {&tiles_[2], tilesX, tilesY, kChoice},
            {&tileTurns_[0], tilesX, tilesY, kTurn}, {&tileTurns_[1], tilesX, tilesY, kTurn}, {&tileTurns_[2], tilesX, tilesY, kTurn},
            {&keys_[0], blocksX, blocksY, kChoice}, {&keys_[1], blocksX, blocksY, kChoice},
            {&keyTurns_[0], blocksX, blocksY, kTurn}, {&keyTurns_[1], blocksX, blocksY, kTurn},
            {&choice_[0], width, height, kChoice}, {&choice_[1], width, height, kChoice},
            {&choiceTurns_[0], width, height, kTurn}, {&choiceTurns_[1], width, height, kTurn}};
        constexpr uint32_t kTextures = sizeof(wanted) / sizeof(*wanted);
        ComPtr<ID3D12Resource> fresh[kTextures];
        for (uint32_t index = 0; index < kTextures; ++index)
        {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            desc.Width = wanted[index].width;
            desc.Height = wanted[index].height;
            desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.Format = wanted[index].format;
            desc.SampleDesc.Count = 1;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kRest, nullptr, IID_PPV_ARGS(&fresh[index]))))
                return false;
        }
        for (uint32_t index = 0; index < kTextures; ++index)
        {
            retire(*wanted[index].kept);
            *wanted[index].kept = std::move(fresh[index]);
        }
        lumaWidth_ = lumaWidth;
        lumaHeight_ = lumaHeight;
        width_ = width;
        height_ = height;
        tilesX_ = tilesX;
        tilesY_ = tilesY;
        blocksX_ = blocksX;
        blocksY_ = blocksY;
        step_ = step;
        Forget();
        return true;
    }

    // The next frame does not follow the last one.
    void Forget() noexcept { kept_ = tilesKept_ = false; }

    // After Ensure for this frame's luma. True: the motion was looked at (false: only this frame's picture was kept).
    bool Record(ID3D12GraphicsCommandList* list, const Frame& in) noexcept
    {
        const bool looks = in.follows && kept_ && in.number == number_ + 1;
        if (!looks) tilesKept_ = false;
        const uint32_t now = next_, before = next_ ^ 1u;
        Constants constants{};
        constants.size[0] = width_;
        constants.size[1] = height_;
        constants.size[2] = tilesX_;
        constants.size[3] = tilesY_;
        constants.full[0] = in.width;
        constants.full[1] = in.height;
        constants.full[2] = in.lumaWidth;
        constants.full[3] = in.lumaHeight;
        constants.scale[0] = float(step_) * float(in.width) / float(in.lumaWidth);
        constants.scale[1] = float(step_) * float(in.height) / float(in.lumaHeight);
        constants.scale[2] = in.jitterX / constants.scale[0];
        constants.scale[3] = in.jitterY / constants.scale[1];
        constants.state[0] = step_;
        constants.state[1] = in.reversed ? 1u : 0u;
        constants.state[2] = tilesKept_ ? 1u : 0u;
        constants.state[3] = uint32_t(in.number & 0xFFFFu);
        constants.also[0] = in.motionScreen ? 1u : 0u;
        if (in.vectors)
        {
            constants.also[1] = 1u | (in.vectorMarker ? 2u : 0u) | (in.vectorFlipped ? 4u : 0u) | (in.vectorCurve << 3);
            constants.given[0] = in.vectorWidth;
            constants.given[1] = in.vectorHeight;
            constants.given[2] = in.vectorLeft;
            constants.given[3] = in.vectorTop;
            std::copy(std::begin(in.decode), std::end(in.decode), constants.decode);
        }
        std::memcpy(mapped_ + size_t(in.block) * kConstantsBytes, &constants, sizeof(constants));

        ID3D12DescriptorHeap* const heaps[] = {heap_.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_.Get());
        list->SetComputeRootConstantBufferView(0, constants_->GetGPUVirtualAddress() + uint64_t(in.block) * kConstantsBytes);
        list->SetComputeRoot32BitConstant(2, 0, 0);
        const auto groups = [](uint32_t extent, uint32_t group) { return (extent + group - 1) / group; };

        Bindings all{};
        all.luma = in.luma;
        all.depth = in.depth;
        all.models = in.models;
        all.modelWords = in.modelWords;
        all.vectors = in.vectors;
        all.vectorFormat = in.vectorFormat;
        Bindings prepare = all;
        prepare.shadeOut = shade_[now].Get();
        prepare.nearnessOut = nearness_[now].Get();
        Pass(list, in.block, 0, ePrepare, prepare, groups(width_, 8), groups(height_, 8));
        if (looks)
        {
            all.motion = in.motion;
            all.shadeNow = shade_[now].Get();
            all.shadeBefore = shade_[before].Get();
            all.nearnessNow = nearness_[now].Get();
            all.nearnessBefore = nearness_[before].Get();
            const auto turn = [&](uint32_t which) { list->SetComputeRoot32BitConstant(2, which, 0); };
            uint32_t pass = 1;
            // Of the tiles' three textures one holds the frame before's, and the other two are written in turn: this frame's end in the
            // one they began in.
            const uint32_t tiles = (tileLast_ + 1) % 3, other = (tileLast_ + 2) % 3;
            // A group for every tile or block (movers.hlsl LANES).
            const auto over = [&](Pipeline pipeline, Bindings& bound, uint32_t width, uint32_t height) {
                Pass(list, in.block, pass++, pipeline, bound, width, height);
            };
            const auto read = [&](Bindings& bound, uint32_t which) {
                bound.tilesIn = tiles_[which].Get();
                bound.turnsIn = tileTurns_[which].Get();
            };
            const auto write = [&](Bindings& bound, uint32_t which) {
                bound.tilesOut = tiles_[which].Get();
                bound.turnsOut = tileTurns_[which].Get();
            };
            Bindings judge = all;
            write(judge, tiles);
            over(eJudge, judge, tilesX_, tilesY_);
            Bindings key = all;
            read(key, tiles);
            key.keysIn = tiles_[tileLast_].Get();
            key.keyTurnsIn = tileTurns_[tileLast_].Get();
            uint32_t to = 0;
            const auto overBlocks = [&](Pipeline pipeline) {
                key.tilesOut = keys_[to].Get();
                key.turnsOut = keyTurns_[to].Get();
                over(pipeline, key, blocksX_, blocksY_);
                key.keysIn = keys_[to].Get();
                key.keyTurnsIn = keyTurns_[to].Get();
                to ^= 1u;
            };
            overBlocks(eSeek);
            for (uint32_t which = 0; which < 2; ++which)
            {
                turn(which);
                overBlocks(eSpread);
            }
            overBlocks(eSettle);
            Bindings take = all;
            read(take, tiles);
            write(take, other);
            take.keysIn = key.keysIn;
            take.keyTurnsIn = key.keyTurnsIn;
            over(eTake, take, tilesX_, tilesY_);
            static_assert(kFills % 2 == 1);
            for (uint32_t which = 0; which < kFills; ++which)   // (movers.hlsl LAST_FILL)
            {
                turn(which);
                Bindings fill = all;
                read(fill, which & 1u ? tiles : other);
                write(fill, which & 1u ? other : tiles);
                Pass(list, in.block, pass++, eFill, fill, groups(tilesX_, 8), groups(tilesY_, 8));
            }
            Bindings texel = all;
            texel.tilesIn = tiles_[tiles].Get();
            texel.turnsIn = tileTurns_[tiles].Get();
            texel.choiceOut = choice_[0].Get();
            texel.turnsOut = choiceTurns_[0].Get();
            Pass(list, in.block, pass++, ePick, texel, groups(width_, 8), groups(height_, 8));
            for (uint32_t which = 0; which < 2; ++which)
            {
                turn(which);
                texel.choiceIn = choice_[which].Get();
                texel.turnsIn = choiceTurns_[which].Get();
                texel.choiceOut = choice_[which ^ 1u].Get();
                texel.turnsOut = choiceTurns_[which ^ 1u].Get();
                Pass(list, in.block, pass++, eTidy, texel, groups(width_, 8), groups(height_, 8));
            }
            // The composed motion is written over, so this pass does not read it.
            Bindings apply = all;
            apply.motion = nullptr;
            apply.choiceIn = choice_[0].Get();
            apply.turnsIn = choiceTurns_[0].Get();
            apply.motionOut = in.motion;
            apply.motionScreenOut = in.motionScreen;
            Pass(list, in.block, pass, eApply, apply, groups(width_ + 2, 8), groups(height_ + 2, 8));   // (a thread between four texels)
            tileLast_ = tiles;
        }
        Rest(list);
        tilesKept_ = looks;
        kept_ = true;
        number_ = in.number;
        next_ ^= 1u;
        return looks;
    }

private:
    enum Pipeline : uint32_t { ePrepare, eJudge, eSeek, eSpread, eSettle, eTake, eFill, ePick, eTidy, eApply, kPipelines };
    struct Making
    {
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3D12PipelineState> pipelines[kPipelines];
        bool good = false;
        std::atomic<bool> done{false};
        std::thread thread;
        ~Making() { if (thread.joinable()) thread.join(); }
    };
    static constexpr uint32_t kViews = 14, kUnordered = 8, kConstantsBytes = 256, kTallyBytes = 16;
    static constexpr uint32_t kModels = 9;   // t9, the fill's buffer; the textures of fixed formats lie before it
    static constexpr DXGI_FORMAT kShade = DXGI_FORMAT_R16_FLOAT, kNearness = DXGI_FORMAT_R32_FLOAT;
    static constexpr DXGI_FORMAT kChoice = DXGI_FORMAT_R16G16B16A16_FLOAT, kTurn = DXGI_FORMAT_R32G32B32A32_UINT;
    static constexpr DXGI_FORMAT kLuma = DXGI_FORMAT_R8_UNORM, kMotion = DXGI_FORMAT_R16G16_FLOAT;
    static constexpr D3D12_RESOURCE_STATES kRest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    struct Constants { uint32_t size[4], full[4]; float scale[4]; uint32_t state[4], also[4], given[4]; float decode[4]; };
    static_assert(sizeof(Constants) == 112 && sizeof(Constants) <= kConstantsBytes);
    // t0 to t13, then u0 to u6; u7 is the tally.
    struct Bindings
    {
        ID3D12Resource *luma, *depth, *motion, *shadeNow, *shadeBefore, *nearnessNow, *nearnessBefore, *tilesIn, *choiceIn, *models, *vectors, *turnsIn, *keysIn, *keyTurnsIn;
        ID3D12Resource *shadeOut, *nearnessOut, *tilesOut, *choiceOut, *motionOut, *motionScreenOut, *turnsOut;
        uint32_t modelWords;
        DXGI_FORMAT vectorFormat;
    };

    static bool Make(Making& making, PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize)
    {
        ID3D12Device* const device = making.device.Get();
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = kViews;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = kUnordered;
        ranges[1].OffsetInDescriptorsFromTableStart = kViews;
        D3D12_ROOT_PARAMETER parameters[3]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[1].DescriptorTable = {2, ranges};
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[2].Constants = {1, 0, 1};
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC root{};
        root.NumParameters = 3;
        root.pParameters = parameters;
        root.NumStaticSamplers = 1;
        root.pStaticSamplers = &sampler;
        ComPtr<ID3DBlob> blob, messages;
        if (!serialize || FAILED(serialize(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &messages)) || !blob
            || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&making.root))))
            return false;
        const D3D12_SHADER_BYTECODE codes[kPipelines] = {dxbc::MoverPrepareCS, dxbc::MoverJudgeCS, dxbc::MoverSeekCS, dxbc::MoverSpreadCS,
            dxbc::MoverSettleCS, dxbc::MoverTakeCS, dxbc::MoverFillCS, dxbc::MoverPickCS, dxbc::MoverTidyCS, dxbc::MoverApplyCS};
        for (uint32_t index = 0; index < kPipelines; ++index)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
            pipeline.pRootSignature = making.root.Get();
            pipeline.CS = codes[index];
#if defined(MFG_SCENEFEED_TESTING)
            static_assert(kPrograms == kPipelines);
            if (instead[index].pShaderBytecode) pipeline.CS = instead[index];
#endif
            if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(making.pipelines[index].ReleaseAndGetAddressOf())))) return false;
        }
        return true;
    }

    static D3D12_RESOURCE_BARRIER Turned(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        return barrier;
    }
    // After the last pass: everything is at rest again.
    void Rest(ID3D12GraphicsCommandList* list) noexcept
    {
        D3D12_RESOURCE_BARRIER barriers[kUnordered]{};
        for (uint32_t index = 0; index < writtenCount_; ++index) barriers[index] = Turned(written_[index], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
        if (writtenCount_) list->ResourceBarrier(writtenCount_, barriers);
        writtenCount_ = 0;
    }

    void Pass(ID3D12GraphicsCommandList* list, uint32_t block, uint32_t pass, Pipeline pipeline, const Bindings& bound, uint32_t groupsX,
        uint32_t groupsY) noexcept
    {
        const uint32_t first = (block * kPasses + pass) * (kViews + kUnordered);
        const auto at = [&](uint32_t index) {
            D3D12_CPU_DESCRIPTOR_HANDLE handle = heap_->GetCPUDescriptorHandleForHeapStart();
            handle.ptr += SIZE_T(first + index) * descriptorSize_;
            return handle;
        };
        const std::pair<ID3D12Resource*, DXGI_FORMAT> views[] = {{bound.luma, kLuma}, {bound.depth, kNearness}, {bound.motion, kMotion},
            {bound.shadeNow, kShade}, {bound.shadeBefore, kShade}, {bound.nearnessNow, kNearness}, {bound.nearnessBefore, kNearness},
            {bound.tilesIn, kChoice}, {bound.choiceIn, kChoice}};
        static_assert(sizeof(views) / sizeof(*views) == kModels);
        const auto read = [&](uint32_t index, ID3D12Resource* resource, DXGI_FORMAT format) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = format;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture2D.MipLevels = 1;
            device_->CreateShaderResourceView(resource, &view, at(index));
        };
        for (uint32_t index = 0; index < kModels; ++index) read(index, views[index].first, views[index].second);
        read(kModels + 1, bound.vectors, bound.vectors ? bound.vectorFormat : kMotion);
        read(kModels + 2, bound.turnsIn, kTurn);
        read(kModels + 3, bound.keysIn, kChoice);
        read(kModels + 4, bound.keyTurnsIn, kTurn);
        D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
        raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw.Buffer.NumElements = bound.modelWords;
        raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device_->CreateShaderResourceView(bound.models, &raw, at(kModels));
        const std::pair<ID3D12Resource*, DXGI_FORMAT> written[] = {{bound.shadeOut, kShade}, {bound.nearnessOut, kNearness},
            {bound.tilesOut, kChoice}, {bound.choiceOut, kChoice}, {bound.motionOut, kMotion}, {bound.motionScreenOut, kMotion},
            {bound.turnsOut, kTurn}};
        static_assert(sizeof(written) / sizeof(*written) == kUnordered - 1);
        // One stop between two passes: what the last one wrote may be read, what this one writes may be written, and what was counted is
        // there. Every stop is a place where the card may turn to another queue's work, beside frame generation for milliseconds.
        D3D12_RESOURCE_BARRIER barriers[2 * kUnordered]{};
        uint32_t count = 0;
        for (uint32_t index = 0; index < writtenCount_; ++index) barriers[count++] = Turned(written_[index], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRest);
        ID3D12Resource* outputs[kUnordered]{};
        uint32_t outputCount = 0;
        for (uint32_t index = 0; index < kUnordered - 1; ++index)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format = written[index].second;
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device_->CreateUnorderedAccessView(written[index].first, nullptr, &view, at(kViews + index));
            if (!written[index].first) continue;
            barriers[count++] = Turned(written[index].first, kRest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);   // (never one the last pass wrote)
            outputs[outputCount++] = written[index].first;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC words{};
        words.Format = DXGI_FORMAT_R32_TYPELESS;
        words.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        words.Buffer.NumElements = kTallyBytes / 4;
        words.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(tally_.Get(), nullptr, &words, at(kViews + kUnordered - 1));
        if (pass)   // the first of them writes the tally from COMMON
        {
            barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barriers[count++].UAV.pResource = tally_.Get();
        }
        list->ResourceBarrier(count, barriers);
        D3D12_GPU_DESCRIPTOR_HANDLE table = heap_->GetGPUDescriptorHandleForHeapStart();
        table.ptr += uint64_t(first) * descriptorSize_;
        list->SetComputeRootDescriptorTable(1, table);
        list->SetPipelineState(pipelines_[pipeline].Get());
#if defined(MFG_SCENEFEED_TESTING)
        if (times) list->EndQuery(times, D3D12_QUERY_TYPE_TIMESTAMP, 2 + pass * 2);
#endif
        list->Dispatch(groupsX, groupsY, 1);
        std::copy(std::begin(outputs), std::end(outputs), written_);
        writtenCount_ = outputCount;
#if defined(MFG_SCENEFEED_TESTING)
        if (times) list->EndQuery(times, D3D12_QUERY_TYPE_TIMESTAMP, 3 + pass * 2);
#endif
    }

    ComPtr<ID3D12Device> offered_, device_;
    std::unique_ptr<Making> making_;
    PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serialize_ = nullptr;
    uint32_t blocks_ = 0;
    bool refusal_ = false;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> pipelines_[kPipelines];
    ComPtr<ID3D12DescriptorHeap> heap_;
    ComPtr<ID3D12Resource> constants_, tally_;
    uint8_t* mapped_ = nullptr;
    uint32_t descriptorSize_ = 0;
    ComPtr<ID3D12Resource> shade_[2], nearness_[2], tiles_[3], tileTurns_[3], keys_[2], keyTurns_[2], choice_[2], choiceTurns_[2];
    uint32_t lumaWidth_ = 0, lumaHeight_ = 0, width_ = 0, height_ = 0, tilesX_ = 0, tilesY_ = 0, blocksX_ = 0, blocksY_ = 0, step_ = 1;
    uint32_t next_ = 0;       // written next: this frame's; the other holds the frame before's
    uint32_t tileLast_ = 0;   // of the three: the frame before's tiles
    ID3D12Resource* written_[kUnordered]{};   // by the last pass recorded, still to be turned back
    uint32_t writtenCount_ = 0;
    uint64_t number_ = 0;
    bool kept_ = false, tilesKept_ = false;
};
}
