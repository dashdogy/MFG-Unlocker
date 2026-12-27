#pragma once
// dlssquality.9: after the graphics memory was full, something every frame uses can stay slow for many seconds although
// there is room again (Subnautica 2, 23 Dec 2026: 120 to 130 ms a frame at 41 % as at 86 %, 28 before). DLSS and frame
// generation each run in memory of their own, and a new feature gets new memory. Pure rules: from the GPU time of both,
// once a second, which of them to start anew.
// What it was, measured since (sr-sizes, parts refill-*, 18 runs): what is made or fetched while the memory is full lies in
// system memory, and Windows brings it back about six seconds after there is room. Residency priority, eviction and a
// reservation do not hurry it; what is made anew once there is room is quick at once.
#include <cstdint>

namespace spill_watch
{
struct Second
{
    double frameMs = 0.0;        // per rendered frame, all three; 0: not measured
    double dlssMs = 0.0;         // on the GPU
    double generationMs = 0.0;   // on the GPU, every generated frame of it together
    bool full = false;           // the graphics memory
};
// eScene: neither of them, so what the engine renders into: another size for a moment makes it anew (dlssquality.10).
enum class Action : uint32_t { eNone, eDlss, eGeneration, eScene };

// orbitdlss.2: whether the frames show that the graphics memory is full. Cyberpunk 2077 fills it and runs well. Slow: more than
// half a second of frames in a row, two at least, that take 1.8 times the usual and 20 ms more.
class Pace
{
public:
    void Frame(double ms) noexcept
    {
        if (ms <= 0.0) return;
        if (usual_ <= 0.0) usual_ = ms;
        const bool slow = ms > usual_ * 1.8 && ms > usual_ + 20.0;
        slowMs_ = slow ? slowMs_ + ms : 0.0;
        slowFrames_ = slow ? slowFrames_ + 1 : 0;
        // Quick frames are the usual ones soon; a scene that takes longer becomes it over many seconds.
        usual_ += (ms - usual_) * (ms < usual_ ? 0.1 : 0.002);
    }
    bool Slow() const noexcept { return slowFrames_ >= 2 && slowMs_ >= 600.0; }
    double Usual() const noexcept { return usual_; }

private:
    double usual_ = 0.0, slowMs_ = 0.0;
    uint32_t slowFrames_ = 0;
};

class Watch
{
public:
    static constexpr uint32_t kWatchSeconds = 30, kPauseSeconds = 10, kSlowSeconds = 2, kScenePause = 5, kSceneTries = 3;

    Action Tick(const Second& second) noexcept
    {
        if (second.full)
        {
            wasFull_ = true;
            since_ = dlssSlow_ = generationSlow_ = scenePause_ = 0;
            sceneTries_ = kSceneTries;
            return Action::eNone;
        }
        const bool watching = Watching();
        if (wasFull_ && since_ < kWatchSeconds) ++since_;
        if (pause_) --pause_;
        const bool dlss = Slow(second.dlssMs, usualDlss_), generation = Slow(second.generationMs, usualGeneration_);
        if (!watching)
        {
            // Another size or preset has another usual time: it follows within a few seconds.
            if (!dlss) Learn(usualDlss_, second.dlssMs);
            if (!generation) Learn(usualGeneration_, second.generationMs);
            Learn(usualFrame_, second.frameMs);
            return Action::eNone;
        }
        dlssSlow_ = dlss ? dlssSlow_ + 1 : 0;
        generationSlow_ = generation ? generationSlow_ + 1 : 0;
        // The first second counts: every one of them is at a few frames.
        const bool scene = !dlss && !generation && usualFrame_ > 0.0 && second.frameMs > usualFrame_ * 1.8
            && second.frameMs > usualFrame_ + 20.0;
        if (scenePause_) --scenePause_;
        else if (scene && sceneTries_)
        {
            --sceneTries_;
            scenePause_ = kScenePause;
            return Action::eScene;
        }
        if (pause_) return Action::eNone;
        // One at a time: the other one may only have waited for it.
        const Action action = generationSlow_ >= kSlowSeconds && second.generationMs >= second.dlssMs ? Action::eGeneration
            : dlssSlow_ >= kSlowSeconds ? Action::eDlss : generationSlow_ >= kSlowSeconds ? Action::eGeneration : Action::eNone;
        if (action != Action::eNone) pause_ = kPauseSeconds;
        return action;
    }
    // Within half a minute after the memory was full.
    bool Watching() const noexcept { return wasFull_ && since_ < kWatchSeconds; }
    double UsualDlss() const noexcept { return usualDlss_; }
    double UsualGeneration() const noexcept { return usualGeneration_; }
    double UsualFrame() const noexcept { return usualFrame_; }

private:
    // 15 ms more than usual and twice as long. DLAA with preset L takes 5 ms more than Performance.
    static constexpr bool Slow(double ms, double usual) noexcept
    { return usual > 0.0 ? ms > usual + 15.0 && ms > usual * 2.0 : ms > 40.0; }
    static constexpr void Learn(double& usual, double ms) noexcept
    { if (ms > 0.0) usual = usual > 0.0 ? usual * 0.7 + ms * 0.3 : ms; }

    double usualDlss_ = 0.0, usualGeneration_ = 0.0, usualFrame_ = 0.0;
    uint32_t scenePause_ = 0, sceneTries_ = 0, since_ = 0, pause_ = 0, dlssSlow_ = 0, generationSlow_ = 0;
    bool wasFull_ = false;
};
}
