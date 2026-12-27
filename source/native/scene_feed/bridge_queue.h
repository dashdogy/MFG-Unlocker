#pragma once
// bridgequeue.1: how many of a bridged game's frames may wait behind the one on the screen (live_bridge.cpp). No Windows
// calls (tests/scene_feed/bridge_queue_tests.cpp).
//
// A DirectX 11 game's own chain bounds its queue: Present waits while as many frames as the device's maximum frame
// latency are out. Behind the bridge that chain is never presented, so nothing waited until the bridge's own ring of
// three lists was full. Measured on an RTX 4080 without frame generation: 64 ms from Present to the screen at 52 fps in
// Subnautica, 27 to 31 ms at 98 to 121 fps in God of War, over three frames each. With frame generation on it was one
// frame or less.
//
// Two waits, after a present and before the game starts its next frame:
//   - for the GPU: the frame `limit` presents back is finished. That bounds a game its graphics card holds up.
//   - for the screen: it has been shown. That bounds V-Sync, where finished frames queue for a refresh each and the GPU
//     wait never bites. Only while the chain shows one output per present of the game's and no more than one a refresh:
//     frame generation paces its own outputs, and the statistics move once a refresh, so waiting on them would hold a
//     game that tears to the refresh rate.
// The presentation chain's own frame latency is not used for it: Streamline waits on that object itself, also while
// DLSS-G is off (DLSS-G Programming Guide, 12.1).
#include <array>
#include <cstdint>

namespace scene_feed::bridge_queue
{
// DXGI's default maximum frame latency, and the most the bridge's ring of lists lets out (bridge::kLists).
constexpr uint32_t kDefaultFrames = 3;

enum class From : uint32_t
{
    eNone,      // the game set no limit
    eDevice,    // IDXGIDevice1::SetMaximumFrameLatency
    eChain,     // IDXGISwapChain2::SetMaximumFrameLatency on a waitable chain
    eSetting,   // [SceneFeed] FrameQueue
};
constexpr const char* FromName(From from) noexcept
{
    return from == From::eDevice ? "device" : from == From::eChain ? "chain" : from == From::eSetting ? "setting" : "none";
}

struct Limit
{
    uint32_t frames = 1;
    From from = From::eNone;
    bool operator==(const Limit&) const = default;
};

// [SceneFeed] FrameQueue as read: 1 to 3 frames, anything else the game's own.
constexpr uint32_t Setting(int value) noexcept { return value >= 1 && value <= int(kDefaultFrames) ? uint32_t(value) : 0; }

// `device`: the device's maximum frame latency, 0 when it could not be read. Its default cannot be told from a game that
// asked for just that many, and counts as no limit: one frame then, which is what Reflex aims at.
constexpr Limit Choose(uint32_t setting, bool waitable, uint32_t chain, uint32_t device) noexcept
{
    const auto bound = [](uint32_t frames) { return frames < 1 ? 1u : frames > kDefaultFrames ? kDefaultFrames : frames; };
    if (setting) return {bound(setting), From::eSetting};
    if (waitable) return {bound(chain), From::eChain};
    if (device && device != kDefaultFrames) return {bound(device), From::eDevice};
    return {1, From::eNone};
}

// The fence values of the last presents' lists.
class Ring
{
public:
    void Push(uint64_t value) noexcept { values_[next_++ % values_.size()] = value; }
    // The value of the present `back` before the newest, 0 when there was none.
    uint64_t Behind(uint32_t back) const noexcept
    {
        return back < values_.size() && next_ > back ? values_[(next_ - 1 - back) % values_.size()] : 0;
    }

private:
    std::array<uint64_t, kDefaultFrames + 1> values_{};
    uint64_t next_ = 0;
};

// Presents not on the screen yet. Counts that do not belong together (a chain made anew, a layer between them that counts
// differently) say nothing: 0.
constexpr uint32_t Waiting(uint32_t last, uint32_t shown) noexcept
{
    const uint32_t frames = last - shown;
    return frames <= 16 ? frames : 0;
}

// Whether the wait for the screen applies, decided over windows of presents.
class Display
{
public:
    static constexpr uint32_t kWindow = 60;     // presents a decision is made over
    static constexpr uint32_t kTimeouts = 3;    // waits in a row that ran out (a covered or minimised window) ...
    static constexpr uint32_t kRest = 600;      // ... and the presents without one after them

    // After each present of the game's. `last`: the chain's present count. `valid`: its statistics could be read:
    // `shown`, the newest present on the screen, and `refresh`, the refresh it came with. `sync`: presented with V-Sync.
    bool Presented(uint32_t last, bool valid, uint32_t shown, uint32_t refresh, bool sync) noexcept
    {
        const bool single = known_ && last - last_ == 1;
        known_ = true;
        last_ = last;
        if (rest_) { --rest_; return false; }
        if (!single || !valid) { Restart(); return false; }
        if (!started_) {
            started_ = true;
            shown_ = shown;
            refresh_ = refresh;
            presents_ = 0;
        } else if (++presents_ >= kWindow) {
            const uint64_t frames = shown - shown_, refreshes = refresh - refresh_;
            // A count that went back is a huge step here. V-Sync forced in the driver or off in the menu shows in the
            // numbers alone: a frame for every refresh is a queue at the refresh rate whatever the game asked for.
            paced_ = frames && refreshes && refreshes <= kWindow * 100ull && frames * 100 <= refreshes * 102
                && (sync || frames * 100 >= refreshes * 95);
            shown_ = shown;
            refresh_ = refresh;
            presents_ = 0;
        }
        return paced_;
    }
    void Waited(bool reached) noexcept
    {
        if (reached) { timeouts_ = 0; return; }
        if (++timeouts_ < kTimeouts) return;
        timeouts_ = 0;
        rest_ = kRest;
        Restart();
    }

private:
    void Restart() noexcept { started_ = paced_ = false; }

    uint32_t last_ = 0, shown_ = 0, refresh_ = 0, presents_ = 0, timeouts_ = 0, rest_ = 0;
    bool known_ = false, started_ = false, paced_ = false;
};
}
