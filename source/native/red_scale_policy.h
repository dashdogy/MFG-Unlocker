#pragma once
// orbitdlss.1: Cyberpunk 2077's render scale, for dlss_quality. Its engine works out the size of every view in every frame:
// the output times a number that its DLSS object keeps from the last answer of slDLSSGetOptimalSettings (2.31, 23 Dec 2026).
// Beside the size it draws, a view has the largest one its buffers are made for, and last frame's: that is how the engine's
// own dynamic resolution goes without new buffers, and how a DLSS size can here.
//
// Pure rules: where the two functions are, by every byte that says what they do, and what their operands say about the
// layout. No address and no version is taken for granted; anything else than one match of each means hands off.
#include "dlss_quality_policy.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace red_scale_policy
{
struct Layout
{
    uint32_t accessor = 0, sizes = 0;   // the two functions, from the image's base
    uint32_t renderer = 0;              // the pointer to the renderer
    uint32_t slot = 0;                  // the accessor's place in the renderer's table
    uint32_t dlss = 0;                  // the renderer's DLSS object, and in it:
    uint32_t on = 0, ready[3]{}, dlaa = 0, scale = 0;
    uint32_t fixed = 0;                 // a view's sizes: whether they stay as they are
    uint32_t flags = 0, scaled = 0;     // a view's flags, and those of a view that is scaled
};
// A view's sizes, as the function writes them.
struct Sizes
{
    uint32_t width, height, lastWidth, lastHeight;
    uint32_t mostWidth, leastWidth, mostHeight, leastHeight;
    uint32_t outputWidth, outputHeight;
};
static_assert(sizeof(Sizes) == 0x28);

inline constexpr int16_t kAny = -1;
struct Code { const uint8_t* data = nullptr; size_t size = 0; };

inline bool Same(Code code, size_t at, std::initializer_list<int16_t> pattern) noexcept
{
    if (at > code.size || pattern.size() > code.size - at) return false;
    for (const int16_t value : pattern)
    {
        if (value != kAny && code.data[at] != static_cast<uint8_t>(value)) return false;
        ++at;
    }
    return true;
}
inline uint32_t Number(Code code, size_t at) noexcept
{
    uint32_t value = 0;
    std::memcpy(&value, code.data + at, sizeof(value));
    return value;
}

// float GetRenderScale(renderer, float* x, float* y): 1, and with DLSS on (not DLAA) the DLSS object's number.
inline bool MatchAccessor(Code code, size_t at, Layout& layout) noexcept
{
    constexpr int16_t A = kAny;
    if (!Same(code, at, {0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x41, 0xC7, 0x00, 0x00, 0x00, 0x80, 0x3F, 0x49, 0x8B, 0xF8,
            0xC7, 0x02, 0x00, 0x00, 0x80, 0x3F, 0x48, 0x8B, 0xF2, 0x48, 0x8B, 0x81, A, A, A, A, 0x48, 0x8B, 0xE9, 0x48, 0x85, 0xC0,
            0x74, A, 0x80, 0xB8, A, A, A, A, 0x00, 0x74, A, 0x80, 0xB8, A, A, A, A, 0x00, 0x74, A, 0x80, 0xB8, A, A, A, A, 0x00,
            0x74, A, 0x80, 0xB8, A, A, A, A, 0x00, 0x74, A, 0x80, 0xB8, A, A, A, A, 0x00, 0x75, A, 0xF3, 0x0F, 0x10, 0x88, A, A, A,
            A, 0x0F, 0x57, 0xC0, 0x0F, 0x2F, 0xC8, 0x77, A, 0xEB})) return false;
    layout.dlss = Number(code, at + 30);
    layout.on = Number(code, at + 44);
    for (size_t i = 0; i != 3; ++i) layout.ready[i] = Number(code, at + 53 + 9 * i);
    layout.dlaa = Number(code, at + 80);
    layout.scale = Number(code, at + 91);
    for (const uint32_t offset : {layout.on, layout.ready[0], layout.ready[1], layout.ready[2], layout.dlaa, layout.scale})
        if (!offset || offset >= 0x10000) return false;
    return layout.dlss && layout.dlss < 0x100000 && (layout.dlss & 7) == 0 && (layout.scale & 3) == 0;
}

// void ComputeSizes(Sizes*, const Rect* output, const View*).
inline bool MatchSizes(Code code, size_t at, Layout& layout) noexcept
{
    constexpr int16_t A = kAny;
    if (!Same(code, at, {0x48, 0x8B, 0xC4, 0x55, 0x53, 0x57, 0x48, 0x8D, 0x68, 0xA1, 0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00, 0x80,
            0xB9, A, A, A, A, 0x00, 0x49, 0x8B, 0xD8, 0x48, 0x8B, 0xF9, 0x0F, 0x85, A, A, A, A, 0x48, 0x89, 0x70, 0x10, 0x8B, 0x72,
            0x0C, 0x2B, 0x72, 0x04, 0x4C, 0x89, 0x70, 0xD0, 0x45, 0x33, 0xF6, 0x4C, 0x89, 0x78, 0xC8, 0x4C, 0x8D, 0x79, 0x04, 0x8B,
            0x42, 0x08, 0x2B, 0x02, 0x48, 0x8D, 0x55, 0x8F, 0x89, 0x41, 0x20, 0x41, 0x8B, 0x07, 0x89, 0x41, 0x0C, 0x8B, 0x01, 0x89,
            0x41, 0x08, 0x89, 0x71, 0x24, 0x48, 0x8B, 0x0D, A, A, A, A})) return false;
    layout.fixed = Number(code, at + 19);
    layout.renderer = static_cast<uint32_t>(at + 94 + static_cast<int32_t>(Number(code, at + 90)));
    // Further on, the sizes of a view that is scaled by the accessor's number: the same renderer, the call through its
    // table, and the same width and height for the drawn, the smallest and the largest size.
    constexpr size_t kReach = 0x900;
    for (size_t i = at + 94; i < at + kReach; ++i)
    {
        if (!Same(code, i, {0x8B, 0x83, A, A, A, A, 0x48, 0xA9, A, A, A, A, 0x75, 0x2F})) continue;
        const size_t call = i + 14 + 0x2F;
        if (!Same(code, call, {0x48, 0x8B, 0x0D, A, A, A, A, 0x4C, 0x8D, 0x45, 0x7F, 0x4C, 0x89, 0xA4, 0x24, A, A, A, A, 0x48, 0x8D,
                0x55, 0x67, 0x4C, 0x89, 0xAC, 0x24, A, A, A, A, 0x48, 0x8B, 0x01, 0xFF, 0x90, A, A, A, A, 0x8B, 0x4F, 0x20, 0x41,
                0xB8, 0x01, 0x00, 0x00, 0x00, 0x44, 0x8B, 0x67, 0x24})
            || call + 7 + static_cast<int32_t>(Number(code, call + 3)) != layout.renderer) return false;
        bool widths = false, heights = false;
        for (size_t k = call + 53; k < call + 0xC0; ++k)
        {
            widths = widths || Same(code, k, {0x89, 0x57, 0x14, 0x44, 0x8B, 0xF2, 0xF3, 0x0F, 0x58, 0x05, A, A, A, A, 0x89, 0x57, 0x10,
                0x89, 0x17});
            heights = heights || Same(code, k, {0x45, 0x89, 0x1F, 0x45, 0x8B, 0xC3, 0x44, 0x89, 0x5F, 0x1C, 0x44, 0x8B, 0xFA, 0x44,
                0x89, 0x5F, 0x18});
        }
        layout.flags = Number(code, i + 2);
        layout.scaled = Number(code, i + 8);
        layout.slot = Number(code, call + 36);
        return widths && heights && layout.scaled && layout.flags < 0x10000 && layout.slot < 0x4000 && (layout.slot & 7) == 0
            && layout.fixed >= sizeof(Sizes) && layout.fixed < 0x1000;
    }
    return false;
}

// Both functions, once each, in the image's code at `begin` (from its base).
inline bool Find(Code image, size_t begin, size_t end, Layout& found) noexcept
{
    uint32_t accessors = 0, sizes = 0;
    if (end > image.size) end = image.size;
    for (size_t at = begin; at + 8 <= end; ++at)
    {
        uint64_t head = 0;
        std::memcpy(&head, image.data + at, sizeof(head));
        if (head == 0x20EC834857565540ull)
        {
            if (MatchAccessor({image.data, end}, at, found)) { found.accessor = static_cast<uint32_t>(at); ++accessors; }
        }
        else if (head == 0x8D48575355C48B48ull)
        {
            if (MatchSizes({image.data, end}, at, found)) { found.sizes = static_cast<uint32_t>(at); ++sizes; }
        }
    }
    return accessors == 1 && sizes == 1;
}

// The size to draw, as the engine rounds it, an even width included.
constexpr dlss_quality::Size Drawn(dlss_quality::Size output, float percent) noexcept
{
    const float scale = percent / 100.0f;
    dlss_quality::Size size{static_cast<uint32_t>(static_cast<float>(output.width) * scale + 0.5f),
        static_cast<uint32_t>(static_cast<float>(output.height) * scale + 0.5f)};
    if (size.width & 1)
    {
        --size.width;
        size.height = static_cast<uint32_t>(uint64_t(output.height) * size.width / output.width);
    }
    return size.width >= 16 && size.height >= 16 ? size : dlss_quality::Size{};
}
// After the engine's own: a scaled view draws less of its buffers. False, and nothing written, where the engine's own
// dynamic resolution has a range, or there is nothing to take away.
constexpr bool Shrink(Sizes& sizes, float percent) noexcept
{
    if (sizes.mostWidth != sizes.leastWidth || sizes.mostHeight != sizes.leastHeight || sizes.width != sizes.mostWidth
        || sizes.height != sizes.mostHeight || !sizes.outputWidth || !sizes.outputHeight) return false;
    const dlss_quality::Size drawn = Drawn({sizes.outputWidth, sizes.outputHeight}, percent);
    if (!drawn.Valid() || drawn.width >= sizes.width || drawn.height >= sizes.height) return false;
    sizes.width = drawn.width;
    sizes.height = drawn.height;
    sizes.leastWidth = drawn.width < sizes.outputWidth / 2 ? drawn.width : sizes.outputWidth / 2;
    sizes.leastHeight = drawn.height < sizes.outputHeight / 2 ? drawn.height : sizes.outputHeight / 2;
    return true;
}
}
