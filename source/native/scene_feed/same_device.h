#pragma once

#include <d3d12.h>
#include <cstdint>

// reshadedepth.1: whether two pointers are one DirectX 12 device.
//
// With ReShade loaded, GetDevice on any texture answers with ReShade's wrapper of the device, while a queue or a command list
// of the runtime's own names the device itself. Compared as pointers they differ, and the scene's depth was refused as another
// device's: DLSS never started (AC Valhalla, Shin Megami Tensei V, Demon Slayer 2 and Fun Guys Swarm, 23 and 24 Dec 2026).
// Only newer ReShades have a call that hands out the wrapped device, but every one passes private data on to it. So the
// observer leaves the device's own address on the device it attaches to, and a pointer through which the same address is read
// is the same device. The DirectX 11 side does so too (live_opti.cpp, MarkDevice). Never the adapter: two devices can share
// one. A mark that could not be written or read back proves nothing.
namespace scene_feed::same_device
{
inline constexpr GUID kMark{0xb5049cac, 0xf076, 0x4df6, {0xbf, 0x37, 0x24, 0xe0, 0x52, 0x10, 0x8c, 0x73}};

inline uint64_t Of(ID3D12Device* device) noexcept
{
    uint64_t mark = 0;
    UINT bytes = UINT(sizeof(mark));
    return device && device->GetPrivateData(kMark, &bytes, &mark) == S_OK && bytes == sizeof(mark) ? mark : 0;
}

// Once a device: a mark that is there stays, so none changes while another thread compares.
inline void Mark(ID3D12Device* device) noexcept
{
    if (!device || Of(device)) return;
    const uint64_t mark = uint64_t(reinterpret_cast<uintptr_t>(device));
    device->SetPrivateData(kMark, UINT(sizeof(mark)), &mark);
}

inline bool Same(ID3D12Device* reported, ID3D12Device* device) noexcept
{
    if (!reported || !device) return false;
    if (reported == device) return true;
    const uint64_t mark = Of(reported);
    return mark && mark == Of(device);
}
}
