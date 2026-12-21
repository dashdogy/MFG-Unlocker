#pragma once
// Some Wine D3D11 applications get an OptiScaler factory directly from the
// adapter. The host can supply that factory without returning through our
// factory proxy. Observe only the host's public DXGI creation methods.
#include "overlay_slots.h"
#include "process_mitigations.h"
#include "provider_image.h"
#include "third_party/minhook/include/MinHook.h"
#include <array>
#include <atomic>
#include <mutex>

namespace scene_feed::opti_factory
{
inline bool Direct(bool outer, bool application, bool independent, bool d3d11Only, bool hostTable) noexcept
{
    return outer && application && independent && d3d11Only && hostTable;
}

// One immutable, pinned COM implementation per signature. Like the adapter
// parent observer, keep a published trampoline alive even on failed readback.
template<class Fn, size_t Slot>
class Method
{
    std::mutex lock;
    std::atomic<Fn> original{nullptr};
    std::atomic<bool> active{false};
    HMODULE owner = nullptr;
    void** table = nullptr;
    void* target = nullptr;
    const unsigned char* relay = nullptr;
    std::array<unsigned char, 5> published{};
    std::array<unsigned char, 14> relayBytes{};

public:
    Fn Original() const noexcept { return original.load(std::memory_order_acquire); }
    bool Matches(void** methods) const noexcept
    {
        return active.load(std::memory_order_acquire) && methods == table
            && single_overlay::slots::ImageSlot(owner, methods + Slot) && methods[Slot] == target
            && !std::memcmp(target, published.data(), published.size())
            && !std::memcmp(relay, relayBytes.data(), relayBytes.size());
    }

    bool Observe(HMODULE host, void** methods, Fn handler) noexcept
    {
        using namespace single_overlay;
        if (!host || !methods || !handler || !slots::ImageSlot(host, methods)
            || !slots::ImageSlot(host, methods + Slot) || !HookMitigationsSupported()) return false;
        std::lock_guard guard(lock);
        if (target) return host == owner && Matches(methods);
        void* entry = methods[Slot];
        if (!slots::ImageEntry(host, entry)) return false;
        HMODULE pinned = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(entry), &pinned) || pinned != host) return false;
        DWORD protection = 0;
        const auto address = reinterpret_cast<uintptr_t>(entry);
        std::array<unsigned char, 16> before{};
        if (!protected_pointer::QueryProtection(address, protection, before.size())
            || !provider_image::SafeCopy(before.data(), entry, before.size())
            || before[0] == 0xe9 || before[0] == 0xeb || (before[0] == 0xff && before[1] == 0x25)) return false;
        const auto init = MH_Initialize();
        if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) return false;
        void* forward = nullptr;
        if (MH_CreateHook(entry, reinterpret_cast<void*>(handler), &forward) != MH_OK || !forward) return false;
        if (methods[Slot] != entry || std::memcmp(before.data(), entry, before.size())) {
            MH_RemoveHook(entry);
            return false;
        }
        owner = host;
        table = methods;
        target = entry;
        original.store(reinterpret_cast<Fn>(forward), std::memory_order_release);
        if (MH_EnableHook(entry) != MH_OK
            || !protected_pointer::ProtectionMatches(address, protection, before.size())) return false;
        relay = provider_image::MinHookRelay(entry, reinterpret_cast<const void*>(handler));
        const auto offset = reinterpret_cast<uintptr_t>(relay) - reinterpret_cast<uintptr_t>(forward);
        if (!relay || offset > 64 - relayBytes.size()) return false;
        std::memcpy(published.data(), entry, published.size());
        std::memcpy(relayBytes.data(), relay, relayBytes.size());
        active.store(true, std::memory_order_release);
        return Matches(methods);
    }
};
}
