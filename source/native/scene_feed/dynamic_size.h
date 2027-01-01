#pragma once
// feeddynamic.1: the menu's dynamic DLSS quality for a game that has no DLSS of its own. The rules and the goal are those of
// a game that has one (dynamic_resolution_policy.h): the multiplier goes up before the size goes down, and below half only as
// the last resort. What differs is how a game takes a size:
//   - its engine draws the scene smaller inside the same frame (Unreal, Creation Engine, Dunia, Unity's URP): the size
//     follows the scene;
//   - the whole game changes its resolution (Unity's built-in pipeline, FromSoftware's engine, Unreal Engine 3), a hitch of up
//     to half a second each time: few sizes far apart, and seldom.
// Pure rules, one per chain; live.cpp gives them the frames and the engines the size.
#include "dynamic_resolution_policy.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace scene_feed::dynamic_size
{
enum class Route : uint32_t
{
    eNone,      // nothing here sets the game's size
    eFree,      // any size, and a change costs next to nothing
    eSteps,     // any size, and each one makes the pictures between the game and DLSS anew
    eResizes,   // the game's own resolution
};
inline const char* RouteName(Route route) noexcept
{
    return route == Route::eFree ? "any size" : route == Route::eSteps ? "sizes four points apart"
        : route == Route::eResizes ? "the game's resolution, seldom" : "none";
}

// The part of the output's width and height for a percentage: 33 and 66 stand for DLSS's third and two thirds.
constexpr double Scale(uint32_t percent) noexcept
{
    return percent == 33 ? 1.0 / 3.0 : percent == 66 ? 2.0 / 3.0 : percent >= 100 ? 1.0 : double(percent) / 100.0;
}
// Below half DLSS takes a third and nothing else on Streamline's route (its log: accepted 1280x720 to 1280x720).
inline constexpr uint32_t kDeepPercent = 33;

// The size DLSS-G works at while depth and vectors change theirs: one within the range that stays (Streamline's
// ProgrammingGuideDLSS_G, 10.0).
constexpr uint32_t MiddlePercent(dynamic_resolution::Range range) noexcept
{
    const uint32_t low = range.low > dynamic_resolution::kFinePercent ? range.low : dynamic_resolution::kFinePercent;
    return (low + (range.high > low ? range.high : low)) / 2;
}

struct Goal
{
    double renderedFps = 0.0, atHalf = 0.0;   // dynamic_resolution::RenderedFps, FpsAtHalf; 0: not known yet
    uint32_t low = dynamic_resolution::kDefaultLow, high = dynamic_resolution::kDefaultHigh;
    bool hold = false;         // frame generation is off for a moment: the size stays
    bool costsSize = false;    // the DLSS preset costs what it was made for (L, M), not what the frame does (K)
};

// For a game whose resolution changes with a hitch: a third, half, two thirds and all of the output. Down when three seconds were
// a tenth too long, up when ten had room for the next size and some to spare; and not again for a while.
class Stops
{
public:
    static constexpr std::array<uint32_t, 4> kSizes{33, 50, 66, 100};
    static constexpr double kSettle = 2.0, kDown = 3.0, kDownWait = 10.0, kUp = 10.0, kUpWait = 30.0, kUpMost = 240.0, kHeld = 180.0,
        kHeldMost = 1440.0;

    void Configure(const Goal& goal, bool deep) noexcept
    {
        range_ = dynamic_resolution::NormalizeRange(goal.low, goal.high);
        goalMs_ = goal.renderedFps > 0.0 ? 1000.0 / goal.renderedFps : 0.0;
        halfMs_ = goal.atHalf > 0.0 ? 1000.0 / goal.atHalf : goalMs_;
        deep_ = deep;
        if (!Has(percent_)) Set(Nearest());
    }
    void Start() noexcept
    {
        percent_ = 66;
        if (!Has(percent_)) percent_ = Nearest();
        Clear();
        previousMs_ = heldUntil_ = 0.0;
        upWait_ = kUpWait;
        age_ = kDownWait;   // the first one may come soon
        raised_ = false;
    }
    // One frame at Percent(). `load`: how busy the graphics card is, 0 to 1; 0: not known. True: another size from now on.
    bool Frame(double ms, double load) noexcept
    {
        if (goalMs_ <= 0.0 || ms <= 0.0) return false;
        const double seconds = ms / 1000.0;
        time_ += seconds;
        age_ += seconds;
        if (ms > 250.0) { Clear(); return false; }   // loading, or a hitch: it says nothing, nor does what came before
        if (changed_ && age_ < kSettle) return false;
        slow_.Add(ms, load, kDown);
        long_.Add(ms, load, kUp);
        const double here = percent_ <= dynamic_resolution::kFinePercent ? halfMs_ : goalMs_;
        if (slow_.Full(kDown) && previousMs_ > 0.0)
        {
            // What the lower size was worth. Little: something else sets the frame rate, and the picture comes back.
            const double pixels = 1.0 - Part(percent_) / Part(previous_), gain = 1.0 - slow_.Ms() / previousMs_;
            previousMs_ = 0.0;
            seenMs_ = slow_.Ms();
            if (gain < pixels * 0.15 && slow_.Ms() > here * 1.05)
            {
                // The player may have lowered the ceiling during the trial. Even one frame at the
                // old size would resize the game twice. Keep the hold even if we are at the new cap.
                const uint32_t back = Has(previous_) ? previous_ : Nearest();
                const bool restore = back != percent_;
                if (restore) Set(back);
                heldUntil_ = time_ + heldWait_;
                heldWait_ = heldWait_ * 2.0 < kHeldMost ? heldWait_ * 2.0 : kHeldMost;
                return restore;
            }
        }
        if (time_ < heldUntil_) return false;
        const double now = slow_.Ms();
        // Never lower while the card waits for something else.
        const bool waiting = slow_.Load() > 0.0 && slow_.Load() < 0.88;
        if (slow_.Full(kDown) && age_ >= kDownWait && !waiting && now > here * 1.1)
        {
            uint32_t next = 0;
            for (size_t n = kSizes.size(); n-- > 0;)
            {
                if (kSizes[n] >= percent_ || !Has(kSizes[n])) continue;
                next = kSizes[n];
                // Below half is the last resort: from above it half comes first.
                if (percent_ > dynamic_resolution::kFinePercent && next == dynamic_resolution::kFinePercent) break;
                if (After(now, next) <= goalMs_ * 0.97) break;
            }
            if (!next) return false;
            if (raised_) upWait_ = age_ < 60.0 ? (upWait_ * 2.0 < kUpMost ? upWait_ * 2.0 : kUpMost) : kUpWait;
            const uint32_t from = percent_;
            seenMs_ = now;
            Set(next);
            previous_ = from;
            previousMs_ = now;
            return true;
        }
        if (!long_.Full(kUp) || age_ < upWait_) return false;
        const double own = long_.Worst();
        for (const uint32_t next : kSizes)
        {
            if (next <= percent_ || !Has(next)) continue;
            const double goal = next <= dynamic_resolution::kFinePercent ? halfMs_ : goalMs_;
            if (After(own, next) > goal * 0.92) return false;
            seenMs_ = own;
            Set(next);
            raised_ = true;
            return true;
        }
        return false;
    }
    uint32_t Percent() const noexcept { return percent_; }
    double SeenMs() const noexcept { return seenMs_; }   // the frame time that led to the last change

private:
    // The mean of about the last `seconds`, in quarters of it.
    class Mean
    {
    public:
        void Add(double ms, double load, double seconds) noexcept
        {
            Quarter& quarter = quarters_[at_];
            quarter.ms += ms;
            ++quarter.frames;
            if (load > 0.0) { quarter.load += load; ++quarter.loads; }
            if (quarter.ms < seconds * 250.0) return;
            at_ = (at_ + 1) % quarters_.size();
            if (full_ < quarters_.size()) ++full_;
            quarters_[at_] = {};
        }
        bool Full(double) const noexcept { return full_ + 1 >= quarters_.size(); }
        double Ms() const noexcept
        {
            double ms = 0.0, frames = 0.0;
            for (const Quarter& quarter : quarters_) { ms += quarter.ms; frames += quarter.frames; }
            return frames > 0.0 ? ms / frames : 0.0;
        }
        // What a frame takes on the card, in the slowest whole quarter.
        double Worst() const noexcept
        {
            double worst = 0.0;
            for (size_t n = 0; n != quarters_.size(); ++n)
            {
                const Quarter& quarter = quarters_[n];
                if (n == at_ || !quarter.frames) continue;
                const double load = quarter.loads ? quarter.load / quarter.loads : 1.0;
                const double ms = quarter.ms / quarter.frames * (load < 0.97 ? load / 0.97 : 1.0);
                if (ms > worst) worst = ms;
            }
            return worst;
        }
        double Load() const noexcept
        {
            double load = 0.0, loads = 0.0;
            for (const Quarter& quarter : quarters_) { load += quarter.load; loads += quarter.loads; }
            return loads > 0.0 ? load / loads : 0.0;
        }

    private:
        struct Quarter { double ms = 0.0, load = 0.0; uint32_t frames = 0, loads = 0; };
        std::array<Quarter, 5> quarters_{};   // four whole ones and the one being filled
        size_t at_ = 0, full_ = 0;
    };

    static constexpr double Part(uint32_t percent) noexcept { return Scale(percent) * Scale(percent); }
    // A frame takes a fixed time on the card and one that goes with its pixels (dynamic_resolution::Controller's first guess).
    double After(double ms, uint32_t percent) const noexcept { return ms * (0.29 + Part(percent)) / (0.29 + Part(percent_)); }
    bool Has(uint32_t percent) const noexcept
    {
        if (percent == kDeepPercent && !deep_) return false;
        if (percent == Nearest()) return true;
        for (const uint32_t size : kSizes) if (size == percent) return percent >= range_.low && percent <= range_.high;
        return false;
    }
    // The largest size of the range, or the next one below a range that holds none.
    uint32_t Nearest() const noexcept
    {
        uint32_t nearest = dynamic_resolution::kFinePercent;
        for (const uint32_t size : kSizes) if (size > nearest && size <= range_.high) nearest = size;
        return nearest;
    }
    void Clear() noexcept { slow_ = {}; long_ = {}; }
    void Set(uint32_t percent) noexcept
    {
        percent_ = percent;
        age_ = 0.0;
        previousMs_ = 0.0;
        changed_ = true;
        raised_ = false;
        Clear();
    }

    dynamic_resolution::Range range_{};
    double goalMs_ = 0.0, halfMs_ = 0.0, time_ = 0.0, age_ = 0.0, previousMs_ = 0.0, heldUntil_ = 0.0, upWait_ = kUpWait,
        heldWait_ = kHeld, seenMs_ = 0.0;
    uint32_t percent_ = 66, previous_ = 66;
    bool deep_ = true, changed_ = false, raised_ = false;
    Mean slow_{}, long_{};
};

// The game's size. Percent() is 0 while nothing sets it.
class Size
{
public:
    // DLSS took no picture of this size for so many frames.
    static constexpr uint32_t kRefused = 90;
    static constexpr uint32_t kFirst = 66;   // where it starts, within its range

    struct Seen
    {
        double ms = 0.0, now = 0.0;   // since the frame before, and the time in seconds
        bool follows = false;         // the scene has the size it was told
        bool upscaled = false;        // DLSS ran on it
        bool refused = false;         // DLSS does not take that size
    };

    void SetGoal(const Goal& goal) noexcept { goal_ = goal; }
    void Reading(double load, double now) noexcept
    {
        meter_.Reading(load, now);
        load_ = load;
        loadAt_ = now;
    }

    // Once a frame. True when Percent() is another one from now on.
    bool Frame(Route route, const Seen& seen) noexcept
    {
        const uint32_t before = percent_;
        if (route == Route::eNone)
        {
            // For a moment, often: a game that changes its resolution may make its chain anew, and one with a menu of its own
            // draws no scene there. The size goes on where it was then, or a change would lead to the next.
            percent_ = 0;
            return before != 0;
        }
        const bool deep = !deepRefused_;
        controller_.Configure(goal_.renderedFps, dynamic_resolution::NormalizeRange(goal_.low, goal_.high), route == Route::eSteps,
            deep ? kDeepPercent : kNoDeep, goal_.atHalf);
        stops_.Configure(goal_, deep);
        if (route != route_)
        {
            route_ = route;
            controller_.Start();
            stops_.Start();
            misses_ = 0;
        }
        else if (!before) followed_ = false;
        else if (seen.follows && seen.refused)
        {
            // DLSS without a picture at this size: a third that the engine rounds to something else, say.
            if (percent_ < dynamic_resolution::kFinePercent && ++misses_ >= kRefused) deepRefused_ = true;
        }
        else if (seen.follows && seen.upscaled)
        {
            misses_ = 0;
            if (!goal_.hold && seen.ms > 0.0)
            {
                if (route == Route::eResizes) stops_.Frame(seen.ms, seen.now - loadAt_ < 1.3 ? load_ : 0.0);
                else
                {
                    if (!followed_) movedAt_ = seen.now;
                    // K costs what the frame does; L and M were made for two thirds.
                    controller_.Frame(seen.ms, false, goal_.costsSize ? 66u : dynamic_resolution::kMostPercent, 0.0,
                        dynamic_resolution::kMostPercent, meter_.Mean(seen.now, movedAt_ + seen.ms / 500.0), true,
                        goal_.costsSize ? dynamic_resolution::Shows::eSome : dynamic_resolution::Shows::eNot);
                }
            }
        }
        followed_ = seen.follows;
        percent_ = route == Route::eResizes ? stops_.Percent() : controller_.Percent();
        if (percent_ != before) followed_ = false;
        return percent_ != before;
    }

    uint32_t Percent() const noexcept { return percent_; }
    // The size to plan with while it is not known how one reaches the game: the one it had, or will start with. A game that
    // changes its resolution is otherwise sent to another one and back when its chain is made anew.
    uint32_t Assumed() const noexcept
    {
        return percent_ ? percent_ : route_ == Route::eNone ? kFirst : route_ == Route::eResizes ? stops_.Percent() : controller_.Percent();
    }
    double SeenMs() const noexcept { return route_ == Route::eResizes ? stops_.SeenMs() : controller_.SeenMs(); }
    double GoalMs() const noexcept { return goal_.renderedFps > 0.0 ? 1000.0 / goal_.renderedFps : 0.0; }
    bool DeepRefused() const noexcept { return deepRefused_; }

private:
    // The controller's `deep`: a size no range reaches leaves it at half.
    static constexpr uint32_t kNoDeep = 1;

    dynamic_resolution::Controller controller_{};
    dynamic_resolution::LoadMeter meter_{};
    Stops stops_{};
    Goal goal_{};
    Route route_ = Route::eNone;
    uint32_t percent_ = 0, misses_ = 0;
    double load_ = 0.0, loadAt_ = -10.0, movedAt_ = 0.0;
    bool followed_ = false, deepRefused_ = false;
};
}
