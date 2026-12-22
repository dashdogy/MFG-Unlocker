#pragma once

#include "ampere_policy.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

// nvngxcap.1: the frame-generation features Streamline created through OptiScaler's own NGX exports (D3D12 and
// Vulkan) and has not released. OptiScaler serves such a feature with NVIDIA's DLSS-G or with one of its Nvngx
// replacements (DLSS Enabler, Nukem's, FSR FG, a custom DLL), and its handle does not say which.
// AnotherGeneratorLive below tells them apart by NVIDIA's own live features (fg_lifetime_tracker.h).
namespace host_fg_features
{
struct Snapshot
{
    uint32_t live = 0;
    uint64_t changes = 0; // every Add and Remove that changed the set
    friend bool operator==(const Snapshot& left, const Snapshot& right) noexcept
    {
        return left.live == right.live && left.changes == right.changes;
    }
};

template <size_t Capacity = 16>
class LiveSet
{
public:
    // Once per handle: OptiScaler's Vulkan CreateFeature can end in its CreateFeature1, which is hooked too. A handle
    // that finds no room is left out, which only keeps the RTX 30/20 hold.
    void Add(uintptr_t handle) noexcept
    {
        if (!handle) return;
        std::lock_guard lock(mutex_);
        uintptr_t* free = nullptr;
        for (auto& entry : handles_)
        {
            if (entry == handle) return;
            if (!entry && !free) free = &entry;
        }
        if (!free) return;
        *free = handle;
        ++state_.live;
        ++state_.changes;
    }

    // True when the handle was held, so a Release that then fails can put it back.
    bool Remove(uintptr_t handle) noexcept
    {
        if (!handle) return false;
        std::lock_guard lock(mutex_);
        for (auto& entry : handles_)
        {
            if (entry != handle) continue;
            entry = 0;
            --state_.live;
            ++state_.changes;
            return true;
        }
        return false;
    }

    Snapshot Read() const noexcept
    {
        std::lock_guard lock(mutex_);
        return state_;
    }

private:
    std::array<uintptr_t, Capacity> handles_{};
    Snapshot state_{};
    mutable std::mutex mutex_;
};

// ampere_policy::AnotherGeneratorOwnsFrameGeneration on the live state: `host` a LiveSet, `nvidia` a
// fg_lifetime::Tracker. A feature NVIDIA made is in NVIDIA's count from before it enters the host's set until after it
// left the set. So with the same host features on both sides of the NVIDIA read, none of them is NVIDIA's when NVIDIA
// has none.
template <typename Host, typename Nvidia>
bool AnotherGeneratorLive(const Host& host, const Nvidia& nvidia) noexcept
{
    const auto before = host.Read();
    if (!before.live) return false;
    const auto made = nvidia.Read();
    return ampere_policy::AnotherGeneratorOwnsFrameGeneration(host.Read() == before, made.createsInFlight,
        made.liveFeatures, made.exact);
}
}
