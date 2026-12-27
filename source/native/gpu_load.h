#pragma once
// orbitdlss.3: how busy the graphics card is, from NVIDIA's driver (NvAPI_GPU_GetDynamicPstatesInfoEx: a new reading
// every 0.2 s, over 0.2 s; a call takes about 1 ms), for the dynamic DLSS quality: frame times alone do not say whether a frame
// rate is a cap or all there is.
//
// askagain.1: asked as any program asks NVAPI. Through adapter_discovery's resolver, which proves whose code each function is and
// is meant for what the mod changes, it was not known in Cyberpunk 2077 (23 Dec 2026: 0 % at 46 ms a frame), and the resolver
// cannot be used twice for the same targets.
#include <Windows.h>

#include <array>
#include <cstdint>

namespace gpu_load
{
// NV_GPU_DYNAMIC_PSTATES_INFO_EX, version 1 (nvapi.h). The first entry is the graphics engine.
struct Utilization { uint32_t present = 0, percentage = 0; };
struct DynamicPstates { uint32_t version = 0, flags = 0; std::array<Utilization, 8> utilization{}; };
static_assert(sizeof(DynamicPstates) == 72);

// Why there is no reading, for the log.
enum class Step : uint32_t { eNotAsked, eReads, eNoLibrary, eNoFunctions, eNoStart, eNoCard, eSeveralCards, eNoReading };
struct Reading { double load = 0.0; Step step = Step::eNotAsked; int result = 0; };

// `load`: 0 to 1; 0 as well when it is not known. From one thread.
inline Reading Read() noexcept
{
    using QueryInterface = void*(__cdecl*)(uint32_t);
    using Initialize = int(__cdecl*)();
    using Enumerate = int(__cdecl*)(void**, uint32_t*);
    using GetPstates = int(__cdecl*)(void*, DynamicPstates*);
    static GetPstates pstates = nullptr;
    static void* card = nullptr;
    static uint32_t looks = 0;
    static Reading failed{};
    if (!card)
    {
        // Before the driver's library is there a few later looks find it.
        if (looks >= 20) return failed;
        ++looks;
        // Never let go: at the process's end the driver may be gone already.
        const HMODULE library = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) return failed = {0.0, Step::eNoLibrary, static_cast<int>(GetLastError())};
        const auto query = reinterpret_cast<QueryInterface>(GetProcAddress(library, "nvapi_QueryInterface"));
        const auto initialize = query ? reinterpret_cast<Initialize>(query(0x0150e828)) : nullptr;
        const auto enumerate = query ? reinterpret_cast<Enumerate>(query(0xe5ac921f)) : nullptr;
        pstates = query ? reinterpret_cast<GetPstates>(query(0x60ded2ed)) : nullptr;
        if (!initialize || !enumerate || !pstates) return failed = {0.0, Step::eNoFunctions, 0};
        if (const int result = initialize(); result != 0) return failed = {0.0, Step::eNoStart, result};
        std::array<void*, 64> cards{};
        uint32_t count = 0;
        const int result = enumerate(cards.data(), &count);
        if (result != 0 || !count || !cards[0]) return failed = {0.0, Step::eNoCard, result};
        if (count != 1) { looks = 20; return failed = {0.0, Step::eSeveralCards, static_cast<int>(count)}; }
        card = cards[0];
    }
    DynamicPstates info{};
    info.version = static_cast<uint32_t>(sizeof(info)) | (1u << 16);
    const int result = pstates(card, &info);
    if (result != 0 || !(info.utilization[0].present & 1u) || info.utilization[0].percentage > 100) return {0.0, Step::eNoReading, result};
    return {info.utilization[0].percentage / 100.0, Step::eReads, 0};
}
}
