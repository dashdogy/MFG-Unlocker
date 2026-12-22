#pragma once
// loaderrace.1: whether Windows has finished loading a module, for code that writes into modules another thread may
// still be loading. The loader lists a DLL, and hands out references to it, before it has filled in the DLL's imports.
// Elden Ring, 22 Dec 2026: the discovery worker hooked sl.pcl's import table in that window. Restoring the page's
// protection made it read-only under the loader, which faulted inside the game's slInit (init_0x18, no DLSS-G) and
// left every later loader call waiting, the worker's included.
#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>

namespace module_load_state {
// LDR_DDAG_STATE (Windows 8 and later). The imports are filled in and their pages protected again from ReadyToInit
// on; Windows sends its "DLL loaded" notification in that state, before DllMain.
inline constexpr int32_t kLowest = -5;       // LdrModulesMerged
inline constexpr int32_t kReadyToInit = 7;   // LdrModulesReadyToInit
inline constexpr int32_t kReadyToRun = 9;    // LdrModulesReadyToRun

enum class State : uint8_t
{
    eUnknown,    // the loader's state cannot be read here: nothing is claimed
    eNotReady,   // still being mapped or bound, failed, or being unloaded: leave the module alone
    eReady,
};

constexpr State Classify(bool layoutKnown, int32_t raw) noexcept
{
    if (!layoutKnown || raw < kLowest || raw > kReadyToRun)
        return State::eUnknown;
    return raw >= kReadyToInit ? State::eReady : State::eNotReady;
}

// Until the loader resolves an import, its slot holds the same value as the name table's entry (the RVA of the name).
// Such a slot has no original to call, and the loader is about to write to it.
constexpr bool ImportUnresolved(uint64_t slotValue, uint64_t nameTableValue) noexcept
{
    return slotValue == 0 || slotValue == nameTableValue;
}

namespace detail {
using FindEntryFn = LONG (NTAPI*)(void*, void**);

// The undocumented fields below are used only after LayoutKnown() has read them correctly from this process.
inline constexpr size_t kEntryDllBase = 0x30;    // LDR_DATA_TABLE_ENTRY::DllBase
inline constexpr size_t kEntryDdagNode = 0x98;   // LDR_DATA_TABLE_ENTRY::DdagNode
inline constexpr size_t kNodeState = 0x38;       // LDR_DDAG_NODE::State
static_assert(sizeof(void*) == 8, "x64 loader layout");

inline FindEntryFn FindEntry() noexcept
{
    // No function-local static: its guard could wait on a thread that is inside the loader.
    static std::atomic<FindEntryFn> resolved{nullptr};
    auto find = resolved.load(std::memory_order_acquire);
    if (!find)
    {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        find = ntdll ? reinterpret_cast<FindEntryFn>(GetProcAddress(ntdll, "LdrFindEntryForAddress")) : nullptr;
        if (find)
            resolved.store(find, std::memory_order_release);
    }
    return find;
}

inline bool ReadRaw(HMODULE module, int32_t& raw) noexcept
{
    const auto find = module ? FindEntry() : nullptr;
    if (!find)
        return false;
    __try
    {
        void* found = nullptr;
        if (find(module, &found) < 0 || !found)
            return false;
        const auto* entry = static_cast<const uint8_t*>(found);
        if (*reinterpret_cast<const HMODULE*>(entry + kEntryDllBase) != module)
            return false;
        const auto* node = *reinterpret_cast<const uint8_t* const*>(entry + kEntryDdagNode);
        if (!node || (reinterpret_cast<uintptr_t>(node) & (alignof(void*) - 1)) != 0)
            return false;
        raw = *reinterpret_cast<const volatile int32_t*>(node + kNodeState);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
}

// Two modules that finished loading long ago must read as ReadyToRun. Anything else (another Windows layout, Wine)
// means the state is unknown, and callers keep their earlier behaviour.
inline bool LayoutKnown() noexcept
{
    static std::atomic<bool> known{false};
    if (known.load(std::memory_order_acquire))
        return true;
    for (const wchar_t* name : {L"ntdll.dll", L"kernel32.dll"})
    {
        int32_t raw = 0;
        if (!detail::ReadRaw(GetModuleHandleW(name), raw) || raw != kReadyToRun)
            return false;
    }
    known.store(true, std::memory_order_release);
    return true;
}

// The caller holds a loader reference to `module`, so its loader entry stays valid. A module that reads as ready
// stays ready for as long as that reference is held.
inline State Read(HMODULE module) noexcept
{
    int32_t raw = 0;
    const bool known = LayoutKnown() && detail::ReadRaw(module, raw);
    return Classify(known, raw);
}
}
