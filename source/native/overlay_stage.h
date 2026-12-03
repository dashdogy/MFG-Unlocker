#pragma once
// menustage.1 (V1.7.3): how far the menu got in this process, as counters. GitHub issue 180 and the V1.7.2 report from
// Microsoft Flight Simulator 2024 had a menu that never opened, and a log that showed a proxied factory and nothing
// after it: no swap chain, no input, no refusal. The session log's state lines (patcher.cpp LogSessionState) carry
// these once a minute, at every state change and in the exit and crash records, so the step that never happened is
// the first counter left at zero. Counting only: nothing reads them to decide anything.
#include <atomic>
#include <cstdint>

namespace single_overlay::stage
{
enum Counter : uint32_t
{
    eFactoryReturns,      // DXGI factories that came back through a gateway (WrapFactory was asked)
    eFactoriesWrapped,    // of those, the ones that received the menu's factory proxy
    eSwapchainCreations,  // swap chain creations seen by a factory proxy (or the D3D11 route), failed ones included
    eChainsWrapped,       // swap chain proxies made (every route that wraps a chain)
    ePresents,            // the game's Presents on a wrapped chain (outer calls, DXGI_PRESENT_TEST left out)
    eMenuKeys,            // the menu key reached the menu's input and asked for a toggle
    eMenuOpens,           // the menu became visible
    eCount
};
inline std::atomic<uint64_t> gCounters[eCount]{};
inline void Note(Counter counter) noexcept { gCounters[counter].fetch_add(1, std::memory_order_relaxed); }
inline uint64_t Read(Counter counter) noexcept { return gCounters[counter].load(std::memory_order_relaxed); }
}
