#pragma once
#include <atomic>
#include <cstdint>

namespace witcher_dots::handoff
{
// The import is evidence of a missed gateway only. No stored address is
// callable, including an executable address in a module with a familiar name.
enum class Route { Missing, Ambiguous, Invalid, Gateway, Foreign };
struct Sample
{
    Route route = Route::Missing;
    uintptr_t slot = 0, target = 0, owner = 0;
    bool operator==(const Sample&) const = default;
    bool Candidate() const noexcept
    {
        return route == Route::Foreign && slot && !(slot % alignof(void*)) && target && owner;
    }
};
inline const wchar_t* Reason(Route route) noexcept
{
    switch (route)
    {
    case Route::Gateway: return L"public_gateway";
    case Route::Foreign: return L"foreign_entry_untouched";
    case Route::Ambiguous: return L"multiple_imports";
    case Route::Invalid: return L"invalid_import";
    default: return L"no_named_import";
    }
}

// One immutable observation, captured outside the loader at the game's
// Streamline initialization. An overlapping or nested handoff cannot win
// twice. A replaced import cancels the route for this process.
class Once
{
    enum class Phase { Empty, Sampling, Ready, Closed };
    std::atomic<Phase> phase{Phase::Empty};
    Sample initial{};
public:
    bool Arm(Sample sample) noexcept
    {
        auto expected = Phase::Empty;
        if (!phase.compare_exchange_strong(expected, Phase::Sampling)) return false;
        initial = sample;
        phase.store(initial.Candidate() ? Phase::Ready : Phase::Closed, std::memory_order_release);
        return true;
    }
    bool Ready() const noexcept { return phase.load(std::memory_order_acquire) == Phase::Ready; }
    enum class Result { Skip, Changed, Observe };
    Result Take(Sample current, bool renderer, bool accepted, bool verifiedDevice) noexcept
    {
        if (!renderer || !accepted || !verifiedDevice) return Result::Skip;
        auto expected = Phase::Ready;
        if (!phase.compare_exchange_strong(expected, Phase::Closed)) return Result::Skip;
        return current == initial ? Result::Observe : Result::Changed;
    }
};
}
