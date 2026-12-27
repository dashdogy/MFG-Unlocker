#pragma once
// Generic post-processing / interface boundary. The graphics observers
// supply a same-frame image, never a temporal reconstruction. Compare it
// with the real display image on the feed's direct list. Only the four
// counters from finished lists are read on the CPU. A same-frame GPU veto
// handles cuts, menus and full-screen passes before feedback can arrive.
#include "scene_feed/layer_policy.h"
#include "single_module.h"
#include <d3d12.h>
#include "scene_feed_dxbc/layers.h"
#include <wrl/client.h>
#include <memory>

namespace scene_feed::layers
{
using Microsoft::WRL::ComPtr;
class Detector
{
public:
    static constexpr uint32_t kSlots = 8;
private:
    static constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    static constexpr auto kPixel = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    static constexpr auto kTarget = D3D12_RESOURCE_STATE_RENDER_TARGET;
    static constexpr auto kPresent = D3D12_RESOURCE_STATE_PRESENT;
    static constexpr uint32_t kStats = 4 * sizeof(uint32_t);
    static_assert(kPoints == 9216 && kColumns == 128);
    struct Surface {
        ComPtr<ID3D12Resource> original, clean[2];
        ComPtr<ID3D12PipelineState> choose, restore;
    };
    // enlarge.1: at the screen's size, for a game that is set to a smaller one.
    struct Large {
        ComPtr<ID3D12Resource> clean[2];
        ComPtr<ID3D12PipelineState> stretch, interface_;
        uint32_t width = 0, height = 0;
    };
    static constexpr UINT kViews = 5;   // a slot: the candidate, the picture, what DLSS made; the two of Enlarge
    struct Flight {
        ComPtr<ID3D12Resource> result;
        std::shared_ptr<Surface> surfaces;
        std::shared_ptr<Large> large;
        uint64_t number = 0, fence = 0;
        bool compared = false;
    };
    std::array<Flight,kSlots> slots_;
    std::shared_ptr<Surface> images_;
    std::shared_ptr<Large> large_;
    ID3D12Device* device_ = nullptr;
    ComPtr<ID3D12DescriptorHeap> views_, targets_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12PipelineState> compare_;
    ComPtr<ID3D12Resource> grid_;
    Proof proof_;
    uint64_t last_ = 0, writing_ = 0;
    uint32_t width_ = 0, height_ = 0, slot_ = 0, turn_ = 0, increment_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    bool failed_ = false, canRestore_ = false, standing_ = false;
    bool same_ = false;                 // the last picture handed out was one of Same's
    uint32_t spread_ = 0;               // frames in a row whose candidate differs from the picture nearly everywhere
    const char* why_ = "unseen";

    static void Move(ID3D12GraphicsCommandList* list, ID3D12Resource* texture,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept
    {
        if (before == after) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {texture,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,before,after};
        list->ResourceBarrier(1,&b);
    }

    bool Buffer(UINT64 bytes, bool readback, ComPtr<ID3D12Resource>& resource) noexcept
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = readback ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (!readback) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
            readback ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&resource)));
    }

    bool Initialize() noexcept
    {
        const auto d3d12 = single_module::LoadSystemModule(L"d3d12.dll");
        using Serializer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*,D3D_ROOT_SIGNATURE_VERSION,ID3DBlob**,ID3DBlob**);
        const auto serialize = d3d12 ? reinterpret_cast<Serializer>(GetProcAddress(d3d12,"D3D12SerializeRootSignature")) : nullptr;
        why_ = "layer_root";
        if (!serialize) return false;
        ComPtr<ID3DBlob> binary;
        D3D12_DESCRIPTOR_RANGE pairs[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,2,0,0,0},{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,2,0,0}};
        D3D12_ROOT_PARAMETER p[5]{};
        p[0].ParameterType = p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[0].DescriptorTable = {1,&pairs[0]};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[2].Constants = {0,0,1};
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[3].Descriptor.ShaderRegister = 3;
        p[4].DescriptorTable = {1,&pairs[1]};
        D3D12_ROOT_SIGNATURE_DESC signature{};
        signature.NumParameters = UINT(std::size(p));
        signature.pParameters = p;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        signature.NumStaticSamplers = 1;
        signature.pStaticSamplers = &sampler;
        if (FAILED(serialize(&signature,D3D_ROOT_SIGNATURE_VERSION_1,&binary,nullptr)) || !binary
            || FAILED(device_->CreateRootSignature(0,binary->GetBufferPointer(),binary->GetBufferSize(),IID_PPV_ARGS(&root_)))) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
        cs.pRootSignature = root_.Get();
        cs.CS = dxbc::CompareCS;
        why_ = "layer_pipeline";
        if (FAILED(device_->CreateComputePipelineState(&cs,IID_PPV_ARGS(&compare_)))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        heap.NumDescriptors = kViews*kSlots;
        increment_ = device_->GetDescriptorHandleIncrementSize(heap.Type);
        why_ = "layer_heap";
        if (!increment_ || FAILED(device_->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&views_)))) return false;
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        heap.NumDescriptors = 1;
        if (FAILED(device_->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&targets_)))) return false;
        why_ = "layer_buffer";
        for (auto& slot : slots_) if (!Buffer(kStats,true,slot.result)) return false;
        return Buffer(32+8*kPoints,false,grid_);   // a word a place of what it showed, and one of whether it is the interface
    }

    bool Texture(ComPtr<ID3D12Resource>& texture,bool target) noexcept { return Texture(texture,target,width_,height_); }
    bool Texture(ComPtr<ID3D12Resource>& texture,bool target,uint32_t width,uint32_t height) noexcept
    {
        if (texture) return true;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = width;
        d.Height = height;
        d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Format = format_;
        if (target) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        return SUCCEEDED(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,kRead,nullptr,IID_PPV_ARGS(&texture)));
    }

    // `over`: with the shader's alpha over what is there, whose own alpha stays.
    bool Graphics(D3D12_SHADER_BYTECODE ps,ComPtr<ID3D12PipelineState>& pso,D3D12_SHADER_BYTECODE vs = dxbc::ScreenVS,bool over = false) noexcept
    {
        if (pso) return true;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root_.Get();
        d.VS = vs;
        d.PS = ps;
        auto& blend = d.BlendState.RenderTarget[0];
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (over) {
            blend.BlendEnable = TRUE;
            blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
            blend.DestBlendAlpha = D3D12_BLEND_ONE;
            blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            blend.LogicOp = D3D12_LOGIC_OP_NOOP;
            blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
        }
        d.SampleMask = ~0u;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = format_;
        d.SampleDesc.Count = 1;
        return SUCCEEDED(device_->CreateGraphicsPipelineState(&d,IID_PPV_ARGS(&pso)));
    }

    D3D12_GPU_DESCRIPTOR_HANDLE Table(UINT i = 0) const noexcept
    {
        auto table = views_->GetGPUDescriptorHandleForHeapStart();
        table.ptr += UINT64(kViews*slot_+i)*increment_;
        return table;
    }
    void Bind(ID3D12GraphicsCommandList* list) const noexcept
    {
        ID3D12DescriptorHeap* heaps[] = {views_.Get()};
        list->SetDescriptorHeaps(1,heaps);
    }
    void Draw(ID3D12GraphicsCommandList* list,ID3D12Resource* target,bool restore) noexcept
    {
        auto rtv = targets_->GetCPUDescriptorHandleForHeapStart();
        device_->CreateRenderTargetView(target,nullptr,rtv);
        Bind(list);
        list->SetGraphicsRootSignature(root_.Get());
        list->SetGraphicsRootDescriptorTable(0,Table());
        list->SetGraphicsRoot32BitConstant(2,standing_ ? 2u : 0u,0);
        list->SetGraphicsRootShaderResourceView(3,grid_->GetGPUVirtualAddress());
        if (restore) list->SetGraphicsRootDescriptorTable(4,Table(2));
        list->SetPipelineState(restore ? images_->restore.Get() : images_->choose.Get());
        const D3D12_VIEWPORT vp{0,0,float(width_),float(height_),0,1};
        const D3D12_RECT rect{0,0,LONG(width_),LONG(height_)};
        list->RSSetViewports(1,&vp);
        list->RSSetScissorRects(1,&rect);
        list->OMSetRenderTargets(1,&rtv,FALSE,nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3,1,0,0);
    }
    void DrawLarge(ID3D12GraphicsCommandList* list,ID3D12Resource* target,ID3D12PipelineState* pso) noexcept
    {
        auto rtv = targets_->GetCPUDescriptorHandleForHeapStart();
        device_->CreateRenderTargetView(target,nullptr,rtv);
        Bind(list);
        list->SetGraphicsRootSignature(root_.Get());
        list->SetGraphicsRootDescriptorTable(0,Table(3));
        list->SetPipelineState(pso);
        const D3D12_VIEWPORT vp{0,0,float(large_->width),float(large_->height),0,1};
        const D3D12_RECT rect{0,0,LONG(large_->width),LONG(large_->height)};
        list->RSSetViewports(1,&vp);
        list->RSSetScissorRects(1,&rect);
        list->OMSetRenderTargets(1,&rtv,FALSE,nullptr);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3,1,0,0);
    }
    void Collect(uint64_t done) noexcept
    {
        for (;;) {
            Flight* first = nullptr;
            for (auto& slot : slots_)
                if (slot.fence && (!first || slot.fence < first->fence)) first = &slot;
            if (!first || first->fence > done) return;
            void* memory = nullptr;
            const D3D12_RANGE read{0,kStats}, written{};
            if (!first->compared) {
                // Same: there was nothing to compare.
            } else if (SUCCEEDED(first->result->Map(0,&read,&memory)) && memory) {
                auto counts = static_cast<const uint32_t*>(memory);
                proof_.Count(counts[0],counts[1],counts[2],counts[3],first->number);
                spread_ = counts[0] <= kPoints && counts[0] * 4 >= kPoints * 3 ? spread_ + 1 : 0;
                first->result->Unmap(0,&written);
            } else proof_.Reset();
            first->surfaces.reset();
            first->large.reset();
            first->fence = first->number = 0;
        }
    }

public:
    struct Pair {
        ID3D12Resource* picture = nullptr;
        ID3D12Resource* candidate = nullptr;
        D3D12_RESOURCE_STATES state = kRead;
        bool restore = false;
        // flat2d.1: of what was drawn over the candidate, only what has stood still on the screen for half a second at 60
        // frames a second is the interface; the rest stays in the picture (layers.hlsl, Interface).
        bool standing = false;
    };

    const char* Reason() const noexcept { return why_; }
    // offscreenhud.2: what the candidate holds is not what the screen shows with something over it: another curve, or no picture.
    bool Spread() const noexcept { return spread_ >= 8; }
    void Reset() noexcept
    {
        last_ = writing_ = 0;
        canRestore_ = false;
        proof_.Reset();
        spread_ = 0;
        for (auto& flight : slots_) flight.number = 0;
        why_ = "unseen";
    }
    // The caller has drained all its lists before releasing this device.
    // Release superseded allocations as their own fence completes, including
    // frames without a candidate. No waiting in the presentation path.
    void Retire(uint64_t done,uint64_t frame) noexcept
    {
        if (!device_ || done == UINT64_MAX || writing_) return;
        Collect(done);
        if (images_ && (!last_ || (frame > last_ && frame - last_ > 120))) {
            images_.reset();
            large_.reset();
        }
    }
    void Release() noexcept { *this = Detector{}; }
    void Submitted(uint32_t slot,uint64_t fence) noexcept
    {
        if (!writing_ || slot != slot_ || !fence) return;
        auto& flight = slots_[slot];
        flight.fence = fence;
        flight.number = last_ = writing_;
        writing_ = 0;
        canRestore_ = false;
    }
    // Called only on the feed's own open list. The slot's allocator has
    // completed. Any resolution change retains its old textures per slot.
    ID3D12Resource* Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, uint32_t slot,
        uint64_t frame, uint64_t done, const Pair& pair) noexcept
    try {
        canRestore_ = same_ = false;
        if (!device || !list || slot >= kSlots || done == UINT64_MAX || !frame || frame <= last_
            || writing_ || !pair.picture || !pair.candidate || pair.picture == pair.candidate
            || (pair.state != kRead && pair.state != D3D12_RESOURCE_STATE_COMMON)
            || (device_ && device_ != device) || failed_) return nullptr;
        const auto d = pair.picture->GetDesc(), c = pair.candidate->GetDesc();
        const auto format = Storage(d.Format);
        why_ = "mismatched_layers";
        const auto valid = [](const D3D12_RESOURCE_DESC& image) {
            return image.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && image.MipLevels == 1
                && image.DepthOrArraySize == 1 && image.SampleDesc.Count == 1 && !image.SampleDesc.Quality;
        };
        if (format == DXGI_FORMAT_UNKNOWN || !Holds(c.Format,format) || !valid(c) || !valid(d)
            || !d.Width || !d.Height || d.Width > 16384 || d.Height > 16384 || d.Width != c.Width || d.Height != c.Height
            || (c.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return nullptr;
        if (!device_) {
            device_ = device;
            if (!Initialize()) { failed_ = true; return nullptr; }
        }
        Collect(done);
        Flight& flight = slots_[slot];
        if (flight.fence) { why_ = "list_busy"; return nullptr; }
        flight.surfaces.reset();
        if (format_ != format || width_ != d.Width || height_ != d.Height) {
            Reset();
            format_ = format;
            width_ = uint32_t(d.Width);
            height_ = d.Height;
            images_.reset();
        }
        flight.compared = true;
        const bool consecutive = last_ && last_+1 == frame;
        if (!consecutive) Reset();
        const bool ready = consecutive && proof_.Ready(frame);
        const bool restore = ready && pair.restore;
        const bool copy = restore || d.Format != format || (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
        if (restore && (!(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || d.Format != format)) {
            why_ = "no_output_view";
            return nullptr;
        }
        ID3D12Resource* output = nullptr;
        auto* original = pair.picture;
        if (copy || ready) {
            why_ = "layer_resources";
            if (!images_) images_ = std::make_shared<Surface>();
            flight.surfaces = images_;
            if (copy) {
                if (!Texture(images_->original,false)) return nullptr;
                original = images_->original.Get();
            }
            if (ready) {
                auto& next = images_->clean[turn_ & 1u];
                if (!Texture(next,true) || !Graphics(dxbc::CleanPS,images_->choose)
                    || (restore && !Graphics(dxbc::RestorePS,images_->restore))) return nullptr;
                ++turn_;
                output = next.Get();
            }
        }
        slot_ = slot;
        auto srv = views_->GetCPUDescriptorHandleForHeapStart();
        srv.ptr += SIZE_T(kViews*slot)*increment_;
        D3D12_SHADER_RESOURCE_VIEW_DESC typed{};
        typed.Format = format;
        typed.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        typed.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        typed.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(pair.candidate,&typed,srv);
        srv.ptr += increment_;
        device_->CreateShaderResourceView(original,nullptr,srv);
        if (restore) {
            srv.ptr += increment_;
            device_->CreateShaderResourceView(output,nullptr,srv);
        }
        if (copy) {
            Move(list,pair.picture,kPresent,D3D12_RESOURCE_STATE_COPY_SOURCE);
            Move(list,original,kRead,D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(original,pair.picture);
            Move(list,pair.picture,D3D12_RESOURCE_STATE_COPY_SOURCE,kPresent);
            Move(list,original,D3D12_RESOURCE_STATE_COPY_DEST,kRead);
        } else Move(list,original,kPresent,kRead);
        auto* grid = grid_.Get();
        Move(list,pair.candidate,pair.state,kRead);
        Move(list,grid,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Bind(list);
        list->SetComputeRootSignature(root_.Get());
        list->SetComputeRootDescriptorTable(0,Table());
        list->SetComputeRootUnorderedAccessView(1,grid->GetGPUVirtualAddress());
        standing_ = pair.standing;
        list->SetComputeRoot32BitConstant(2,(consecutive ? 1u : 0u) | (standing_ ? 2u : 0u),0);
        list->SetPipelineState(compare_.Get());
        list->Dispatch(1,1,1);
        Move(list,grid,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(flight.result.Get(),0,grid,0,kStats);
        if (output) {
            Move(list,grid,D3D12_RESOURCE_STATE_COPY_SOURCE,kPixel);
            Move(list,original,kRead,kPixel);
            Move(list,pair.candidate,kRead,kPixel);
            Move(list,output,kRead,kTarget);
            Draw(list,output,false);
            Move(list,output,kTarget,kRead);
        }
        Move(list,grid,output ? kPixel : D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        Move(list,original,output ? kPixel : kRead,copy ? kRead : kPresent);
        Move(list,pair.candidate,output ? kPixel : kRead,pair.state);
        canRestore_ = restore;
        writing_ = frame;
        why_ = output ? "stationary" : "measuring";
        return output;
    }
    catch (...) { why_ = "allocation"; return nullptr; }

    // offscreenhud.2: nothing was drawn over the picture this frame, so it is its own clean one, copied for whoever reads it later.
    // The proof goes on through it: an interface that comes back is told from the picture as before. `restore`: DLSS may write its
    // image into the copy, and Restore then puts that on the screen.
    ID3D12Resource* Same(ID3D12Device* device, ID3D12GraphicsCommandList* list, uint32_t slot, uint64_t frame, uint64_t done,
        ID3D12Resource* picture, bool restore) noexcept
    try {
        canRestore_ = same_ = false;
        if (!device || !list || slot >= kSlots || done == UINT64_MAX || !frame || frame <= last_ || writing_ || !picture
            || (device_ && device_ != device) || failed_) return nullptr;
        const auto d = picture->GetDesc();
        const auto format = Storage(d.Format);
        why_ = "mismatched_layers";
        if (format == DXGI_FORMAT_UNKNOWN || d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.MipLevels != 1 || d.DepthOrArraySize != 1
            || d.SampleDesc.Count != 1 || d.SampleDesc.Quality || !d.Width || !d.Height || d.Width > 16384 || d.Height > 16384) return nullptr;
        if (!device_) {
            device_ = device;
            if (!Initialize()) { failed_ = true; return nullptr; }
        }
        Collect(done);
        Flight& flight = slots_[slot];
        if (flight.fence) { why_ = "list_busy"; return nullptr; }
        flight.surfaces.reset();
        if (format_ != format || width_ != d.Width || height_ != d.Height) {
            Reset();
            format_ = format;
            width_ = uint32_t(d.Width);
            height_ = d.Height;
            images_.reset();
        }
        if (!last_ || last_+1 != frame) Reset();
        why_ = "layer_resources";
        if (!images_) images_ = std::make_shared<Surface>();
        flight.surfaces = images_;
        flight.compared = false;
        auto& next = images_->clean[turn_ & 1u];
        if (!Texture(next,true)) return nullptr;
        ++turn_;
        slot_ = slot;
        Move(list,picture,kPresent,D3D12_RESOURCE_STATE_COPY_SOURCE);
        Move(list,next.Get(),kRead,D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(next.Get(),picture);
        Move(list,next.Get(),D3D12_RESOURCE_STATE_COPY_DEST,kRead);
        Move(list,picture,D3D12_RESOURCE_STATE_COPY_SOURCE,kPresent);
        proof_.Quiet(frame);
        canRestore_ = restore;
        same_ = true;
        writing_ = frame;
        why_ = "nothing_over_it";
        return next.Get();
    }
    catch (...) { why_ = "allocation"; return nullptr; }

    // Optional terminal, same-size DLSS evaluation targeted our private
    // scene texture. Put the interface back after successful evaluation.
    void Restore(ID3D12GraphicsCommandList* list,const Pair& pair,ID3D12Resource* output) noexcept
    {
        if (!canRestore_ || !writing_ || !output || output != images_->clean[(turn_-1u)&1u].Get()) return;
        canRestore_ = false;
        if (same_) {
            Move(list,output,kRead,D3D12_RESOURCE_STATE_COPY_SOURCE);
            Move(list,pair.picture,kPresent,D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(pair.picture,output);
            Move(list,pair.picture,D3D12_RESOURCE_STATE_COPY_DEST,kPresent);
            Move(list,output,D3D12_RESOURCE_STATE_COPY_SOURCE,kRead);
            return;
        }
        auto* original = images_->original.Get();
        Move(list,grid_.Get(),D3D12_RESOURCE_STATE_COMMON,kPixel);
        Move(list,original,kRead,kPixel);
        Move(list,pair.candidate,pair.state,kPixel);
        Move(list,output,kRead,kPixel);
        Move(list,pair.picture,kPresent,kTarget);
        Draw(list,pair.picture,true);
        Move(list,pair.picture,kTarget,kPresent);
        Move(list,output,kPixel,kRead);
        Move(list,pair.candidate,kPixel,pair.state);
        Move(list,original,kPixel,kRead);
        Move(list,grid_.Get(),kPixel,D3D12_RESOURCE_STATE_COMMON);
    }

    // enlarge.1: whether Enlarge can work into `screen`, with everything it needs made. Asked before DLSS is given the picture without
    // the interface, for from then on only Enlarge puts the interface on the screen.
    bool CanEnlarge(ID3D12Resource* screen) noexcept
    try {
        if (!writing_ || !images_ || !screen) return false;
        const auto d = screen->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Format != format_ || d.SampleDesc.Count != 1
            || !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || !d.Width || !d.Height || d.Width > 16384 || d.Height > 16384) return false;
        if (!large_ || large_->width != d.Width || large_->height != d.Height) {
            large_ = std::make_shared<Large>();
            large_->width = uint32_t(d.Width);
            large_->height = d.Height;
        }
        slots_[slot_].large = large_;
        return Texture(large_->clean[(turn_-1u)&1u],true,large_->width,large_->height)
            && Graphics(dxbc::InterfacePS,large_->interface_,dxbc::EnlargeVS,true)
            && Graphics(dxbc::EnlargePS,large_->stretch,dxbc::EnlargeVS);
    }
    catch (...) { return false; }

    // enlarge.1: a game that is set to a smaller size than the screen. `clean`: what Record or Same just handed out on this list, its
    // picture without the interface. `screen`, in PRESENT, holds that enlarged by DLSS (`resolved`), or the game's picture with the
    // interface as the menu proxy stretched it. Hands out the screen's picture without the interface, and puts the interface on the
    // screen where DLSS left it out. Null: nothing was changed, and with `resolved` the interface is missing on the screen.
    ID3D12Resource* Enlarge(ID3D12GraphicsCommandList* list,const Pair& pair,ID3D12Resource* clean,ID3D12Resource* screen,bool resolved) noexcept
    {
        if (!list || !clean || !pair.picture || pair.restore || !images_ || clean != images_->clean[(turn_-1u)&1u].Get()
            || !CanEnlarge(screen)) return nullptr;
        auto& next = large_->clean[(turn_-1u)&1u];
        auto srv = views_->GetCPUDescriptorHandleForHeapStart();
        srv.ptr += SIZE_T(kViews*slot_+3)*increment_;
        D3D12_SHADER_RESOURCE_VIEW_DESC typed{};
        typed.Format = format_;
        typed.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        typed.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        typed.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(clean,&typed,srv);
        srv.ptr += increment_;
        device_->CreateShaderResourceView(pair.picture,&typed,srv);
        if (resolved || same_) {
            Move(list,screen,kPresent,D3D12_RESOURCE_STATE_COPY_SOURCE);
            Move(list,next.Get(),kRead,D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(next.Get(),screen);
            Move(list,next.Get(),D3D12_RESOURCE_STATE_COPY_DEST,kRead);
            Move(list,screen,D3D12_RESOURCE_STATE_COPY_SOURCE,kPresent);
        } else {
            Move(list,clean,kRead,kPixel);
            Move(list,next.Get(),kRead,kTarget);
            DrawLarge(list,next.Get(),large_->stretch.Get());
            Move(list,next.Get(),kTarget,kRead);
            Move(list,clean,kPixel,kRead);
        }
        if (resolved && !same_) {
            Move(list,clean,kRead,kPixel);
            Move(list,pair.picture,kPresent,kPixel);
            Move(list,screen,kPresent,kTarget);
            DrawLarge(list,screen,large_->interface_.Get());
            Move(list,screen,kTarget,kPresent);
            Move(list,pair.picture,kPixel,kPresent);
            Move(list,clean,kPixel,kRead);
        }
        return next.Get();
    }
};
}
