#pragma once
// SceneFeed live: the picture's last column and row while the feed's own jitter moves the game's viewport (jitteredge.1).
//
// The rasteriser draws the whole pixels a viewport spans. One moved left or up by any part of a pixel ends that much
// short of its target, and the last column or row of the scene is left as it was cleared (or as another frame drew it),
// however far the geometry reaches: on an RTX 4080 and on WARP from -0.05 of a pixel on. Moved right or down by less
// than half a pixel nothing is lost. Six of DLAA's eight offsets go left, up or both. The offset itself is right, and it
// is the one DLSS is told; only that line is not of the scene. DLSS got it as it was, and it flickered at the edges of
// its image (measured in a recording of Subnautica, 22 Dec 2026).
//
// So the line beside is written over it in the picture DLSS reads. In every frame drawn with an offset of ours, both
// lines, whichever way the offset went: a line that is the scene's own in one frame and its neighbour in the next would
// change with every frame of a picture that stands still. The composer does the same with the depth and the vectors
// (live_compose.h Inputs::edgeLines).
//
// Copies alone, on the caller's list: any format, no view and no pipeline.
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>

namespace scene_feed
{
class EdgeLines
{
public:
    // The picture: its texture, the state the whole of it is in, and the part of it the scene fills. `mirrored`: its rows
    // run against those of the target the scene was drawn into, so the row nothing was drawn in is its first.
    struct Picture
    {
        ID3D12Resource* texture = nullptr;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        uint32_t left = 0, top = 0, width = 0, height = 0;
        bool mirrored = false;
    };

    // Whether the picture is one whose lines can be copied.
    static bool Takes(const Picture& picture) noexcept
    {
        if (!picture.texture || picture.width < 4 || picture.height < 4) return false;
        const D3D12_RESOURCE_DESC desc = picture.texture->GetDesc();
        return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.SampleDesc.Count == 1
            && picture.left < desc.Width && picture.width <= desc.Width - picture.left
            && picture.top < desc.Height && picture.height <= desc.Height - picture.top;
    }
    bool Made() const noexcept { return column_ && row_; }
    bool Fits(const Picture& picture) const noexcept
    {
        return Made() && width_ == picture.width && height_ == picture.height && format_ == picture.texture->GetDesc().Format;
    }
    // The two textures the lines pass through, for a picture Takes() says yes to. The GPU has to be through with every
    // list that used the ones before.
    HRESULT Make(ID3D12Device* device, const Picture& picture) noexcept
    {
        Reset();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = 1;
        desc.Height = picture.height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = picture.texture->GetDesc().Format;
        desc.SampleDesc.Count = 1;
        HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(column_.ReleaseAndGetAddressOf()));
        desc.Width = picture.width;
        desc.Height = 1;
        if (SUCCEEDED(hr))
            hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(row_.ReleaseAndGetAddressOf()));
        if (FAILED(hr))
        {
            Reset();
            return hr;
        }
        column_->SetName(L"RTXMFG SceneFeed edge column");
        row_->SetName(L"RTXMFG SceneFeed edge row");
        width_ = picture.width;
        height_ = picture.height;
        format_ = desc.Format;
        return hr;
    }
    // On a picture Fits() says yes to. It is left in the state it came in.
    void Record(ID3D12GraphicsCommandList* list, const Picture& picture) const noexcept
    {
        const UINT left = picture.left, top = picture.top, right = left + width_ - 1, bottom = top + height_ - 1;
        const UINT undrawn = picture.mirrored ? top : bottom, beside = picture.mirrored ? top + 1 : bottom - 1;
        const D3D12_TEXTURE_COPY_LOCATION whole = At(picture.texture), column = At(column_.Get()), row = At(row_.Get());

        D3D12_RESOURCE_BARRIER barriers[3];
        UINT count = Move(barriers, 0, picture.texture, picture.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (count) list->ResourceBarrier(count, barriers);
        const D3D12_BOX besideColumn{right - 1, top, 0, right, bottom + 1, 1}, besideRow{left, beside, 0, right + 1, beside + 1, 1};
        list->CopyTextureRegion(&column, 0, 0, 0, &whole, &besideColumn);
        list->CopyTextureRegion(&row, 0, 0, 0, &whole, &besideRow);

        count = Move(barriers, 0, picture.texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        count = Move(barriers, count, column_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        count = Move(barriers, count, row_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(count, barriers);
        // Each line holds one texel of the other's: the row goes without its last, the column without the undrawn row's,
        // and the corner takes the last texel both have of the scene.
        const D3D12_BOX rowDrawn{0, 0, 0, width_ - 1, 1, 1}, corner{width_ - 2, 0, 0, width_ - 1, 1, 1};
        const UINT first = picture.mirrored ? 1 : 0;
        const D3D12_BOX columnDrawn{0, first, 0, 1, first + height_ - 1, 1};
        list->CopyTextureRegion(&whole, left, undrawn, 0, &row, &rowDrawn);
        list->CopyTextureRegion(&whole, right, top + first, 0, &column, &columnDrawn);
        list->CopyTextureRegion(&whole, right, undrawn, 0, &row, &corner);

        count = Move(barriers, 0, picture.texture, D3D12_RESOURCE_STATE_COPY_DEST, picture.state);
        count = Move(barriers, count, column_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        count = Move(barriers, count, row_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(count, barriers);
    }
    void Reset() noexcept
    {
        column_.Reset();
        row_.Reset();
        width_ = height_ = 0;
        format_ = DXGI_FORMAT_UNKNOWN;
    }

private:
    static D3D12_TEXTURE_COPY_LOCATION At(ID3D12Resource* texture) noexcept
    {
        D3D12_TEXTURE_COPY_LOCATION location{};
        location.pResource = texture;
        location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        location.SubresourceIndex = 0;
        return location;
    }
    // Adds the transition at `count` and returns how many there are; none where the state stays.
    static UINT Move(D3D12_RESOURCE_BARRIER* barriers, UINT count, ID3D12Resource* texture, D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after) noexcept
    {
        if (before == after) return count;
        D3D12_RESOURCE_BARRIER& barrier = barriers[count];
        barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = texture;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        return count + 1;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> column_, row_;   // rest in COPY_DEST
    uint32_t width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};
}
