#pragma once
#include <atomic>
#include <cstdint>
#include <string>

namespace dlssg_reporting
{
// The fixed preference survives Follow. It is neither a host request nor
// evidence that the setter accepted that count.
enum class Choice : uint8_t { Unknown, Off, X2, X3, X4, X5, X6, Auto, Dynamic };
constexpr Choice Fixed(uint32_t multiplier) noexcept
{
    return multiplier >= 2 && multiplier <= 6 ? static_cast<Choice>(multiplier) : Choice::Unknown;
}
constexpr Choice Generated(uint32_t count) noexcept
{
    return count < 6 ? Fixed(count + 1) : Choice::Unknown;
}
inline const char* Label(Choice choice) noexcept
{
    constexpr const char* names[]{"unknown","off","2x","3x","4x","5x","6x","auto","dynamic"};
    const auto index = static_cast<unsigned>(choice);
    return index <= static_cast<unsigned>(Choice::Dynamic) ? names[index] : names[0];
}
inline const char* Control(bool follow, bool dynamic, uint32_t saved) noexcept
{
    if (follow) return "follow";
    if (dynamic) return "dynamic";
    constexpr const char* fixed[]{"fixed", "fixed", "fixed 2x", "fixed 3x", "fixed 4x", "fixed 5x", "fixed 6x"};
    return fixed[static_cast<unsigned>(Fixed(saved))];
}

struct Snapshot
{
    Choice host{}, accepted{};
    std::string Json(uint32_t saved) const
    {
        return ",\"savedFixedMultiplier\":" + std::to_string(saved)
            + ",\"dlssgHostRequest\":\"" + Label(host)
            + "\",\"dlssgLastAccepted\":\"" + Label(accepted) + "\"";
    }
};

class History
{
    // The game can change its request while the last successful submission
    // remains in force. Publish them together, including a rejected request.
    std::atomic<Snapshot> values{};
public:
    void Request(Choice host) noexcept
    {
        auto old = values.load();
        while (!values.compare_exchange_weak(old, Snapshot{host, old.accepted})) {}
    }
    void Submit(Choice submitted, bool accepted) noexcept
    {
        if (!accepted) return;
        auto old = values.load();
        while (!values.compare_exchange_weak(old, Snapshot{old.host, submitted})) {}
    }
    void Release() noexcept { Submit(Choice::Unknown, true); }
    Snapshot Read() const noexcept { return values.load(); }
};
}
