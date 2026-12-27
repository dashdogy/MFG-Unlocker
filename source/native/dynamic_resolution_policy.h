#pragma once
// dlssquality.10: the menu's dynamic DLSS quality. Pure rules: which frame rate the game itself has to render, and the
// render percentage that holds it. Picture first: with frame generation the multiplier works before the resolution does,
// and the resolution comes back before the multiplier goes down.
//
// The only input is the time between two rendered frames. What sets it is not known, so lowering has to pay: when it does
// not, the processor or a cap is the limit and the size goes back up. And where a cap hides how much room there is, a
// small step up now and then finds out. Tuned in a simulation of 15 cases (graphics card, processor, V-Sync and Dynamic
// MFG limits, changing scenes), with 4 % noise, spikes and the uneven frames of frame generation.
//
// dlssquality.11: DLSS with preset L or M costs what the size it was made for costs, not what the frame's does (L at 4K on
// an RTX 4080: 3.4 ms made for two thirds of the output, 4.6 for four fifths, 6.8 for all of it). So it is made for the
// step the size is in, and the next step is only taken when there is time for its cost as well. Made for the top of a
// range up to 100 %, it kept a game at 50 to 61 % that had held 66 (Subnautica 2, 23 Dec 2026).
//
// orbitdlss.2: down to 30 %, for games that do not hold 30 frames at 50 (Cyberpunk 2077 with path tracing). And no larger than
// there is graphics memory for: Cyberpunk runs well with it full, and takes seconds a frame with larger buffers.
//
// askagain.1: where a change is free, up again as soon as the card's load says that there is room: NVIDIA's driver has a new
// reading every 0.2 s, over 0.2 s (measured on an RTX 4080), so half a second after a change is enough to know what the new size takes.
// In the simulation 2 points more on average where scenes come and go, with fewer changes.
//
// reactive.1: where the load is known nothing has to be tried, and a change costs next to nothing: the size that fits is gone to at
// once, up and down, by any number of points. It waited 13 and 29 s for steps of 6 and 8 points before that (God of War, 24 Dec
// 2026). In a simulation of 14 cases 2 to 5 points off the size that fits on average, where it was 5 to 17.
//
// calm.1: what a change does to the picture, measured against the picture without DLSS (SrPicture, RTX 4080, 24 Dec 2026). K takes any size
// in any frame. L shows each change for a frame and M for four, in thin things and their shimmer, and a point as much as sixteen of
// them: a point in every frame has two to three times the shimmer, and with twelve frames between two changes thin things are within
// 5 % of a size that stays. So those two get fewer changes, and larger ones.
//
// rrover.1: Ray Reconstruction does not take another size at all: its denoiser starts anew and needs ten frames (preset F, RrPicture, the same
// day). With forty-five frames between two changes, and none up by less than eight points, there is a change every two seconds.
//
// weight.1: the multiplier goes up before the size goes down, and below half of the output only as the last resort. The Witcher 3 had 160 frames a
// second for a target of 120 at 50 %, and went down to 30 % and stayed there, for 30 rendered ones in place of 27 (26 Dec 2026). So 24 are enough, five
// shown for each at 120, and a size below half is taken when half takes a fifth longer than that for some seconds: 20 rendered ones, six for
// each. Up to half again as soon as that does within the same fifth, in one step where it can. Tuned in the same simulation.
//
// static.1: with a multiplier the player has fixed the size is all there is to hold the target with, and it goes by the target itself: 20 rendered frames for
// 120 at 6x, where it kept 24 and showed 150 to 170 (The Witcher 3, 26 Dec 2026). And at 2x or 3x a heavy game never gets there: it would have stayed at 30 or
// 42 % for a target out of reach. So with frame generation 30 rendered ones are enough for half, whatever the target.
#include <array>
#include <cstddef>
#include <cstdint>

namespace dynamic_resolution
{
// DLSS takes any size from 50 % of the output up. Below that it needs a feature for every size, so there are a few fixed ones:
// each has about 30 % fewer pixels than the one before.
inline constexpr uint32_t kLeastPercent = 30, kFinePercent = 50, kMostPercent = 100, kDefaultLow = 30, kDefaultHigh = 66;
// `few`: over the whole range, for an engine where every change of the size costs a long frame. `only`: the engine has one size
// below 50 %, and that is `low`.
constexpr bool FixedSize(uint32_t percent, uint32_t low, uint32_t high = kMostPercent, bool few = false, bool only = false) noexcept
{
    if (only && percent < kFinePercent) return percent == low;
    if (percent < low || percent > high || (percent >= kFinePercent && !few)) return false;
    if (percent == low || (few && percent == high)) return true;
    if (percent <= low + 2 || (few && percent + 2 >= high)) return false;
    for (const uint32_t size : {30u, 36u, 42u, 50u, 58u, 66u, 80u, 100u}) if (size == percent) return true;
    return false;
}
constexpr uint32_t NextBelow(uint32_t percent, uint32_t low, uint32_t high = kMostPercent, bool few = false, bool only = false) noexcept
{
    for (uint32_t size = percent < kFinePercent || few ? percent : kFinePercent; size > low; --size)
        if (FixedSize(size - 1, low, high, few, only)) return size - 1;
    return 0;
}
// 0: none, with `few`; otherwise 50 %, from where any size will do.
constexpr uint32_t NextAbove(uint32_t percent, uint32_t low, uint32_t high = kMostPercent, bool few = false, bool only = false) noexcept
{
    for (uint32_t size = percent + 1; size <= high && (few || size < kFinePercent); ++size)
        if (FixedSize(size, low, high, few, only)) return size;
    return few ? 0 : kFinePercent;
}
// Generated frames between fewer real ones than this show their errors.
inline constexpr double kLeastRenderedFps = 24.0;
// weight.1: how much longer a frame may take before the size goes below half, and for how long. With the memory full Windows needs about six seconds
// to move what it has to, and the frames until then say nothing about the size.
inline constexpr double kDeepWeight = 1.2, kDeepLate = 2.5, kDeepLatePressed = 8.0;
// static.1: the fewest with a multiplier the player has fixed, and those that are enough for half with any.
inline constexpr double kLeastFixedFps = 20.0, kEnoughAtHalf = 30.0;
// worth.1: the part of what the pixels save that has to come out as time, or a size below half is given up. The Witcher 3 was at 36 % for most of a minute for
// frames of 53 ms in place of 57 (26 Dec 2026): that was enough with 0.15. And for how long it is left alone then, and at most.
inline constexpr double kWorth = 0.3, kDeepHeld = 30.0, kDeepHeldMost = 240.0;

// snap.1: the sizes of DLSS's own modes, which the menu marks: Ultra Performance, Performance, Balanced, Quality and DLAA. Quality is two thirds, and 66
// here: 67 is DLSS's next step, which costs much more.
inline constexpr std::array<uint32_t, 5> kStops{33, 50, 58, 66, 100};
constexpr uint32_t Snap(uint32_t percent) noexcept
{
    for (const uint32_t stop : kStops) if (percent + 2 >= stop && percent <= stop + 2) return stop;
    return percent;
}

// What a change of the size does to the picture: nothing (K), it shows for some frames (L and M), or everything is learned anew.
enum class Shows : uint32_t { eNot, eSome, eAll };
struct Pace { uint32_t frames = 0, points = 2; double seconds = 0.0, up = 0.15, aim = 0.97, urgent = 1.25; };
constexpr Pace PaceOf(Shows shows) noexcept
{
    return shows == Shows::eAll ? Pace{45, 8, 1.0, 1.5, 0.88, 1.4} : shows == Shows::eSome ? Pace{12, 4, 0.2, 0.3, 0.94, 1.25} : Pace{};
}

struct Range
{
    uint32_t low = kDefaultLow, high = kDefaultHigh;
    friend constexpr bool operator==(const Range&, const Range&) = default;
};
// The upper end is never below 50 %.
constexpr Range NormalizeRange(uint32_t low, uint32_t high) noexcept
{
    const auto clamp = [](uint32_t value) constexpr noexcept
    { return value < kLeastPercent ? kLeastPercent : value > kMostPercent ? kMostPercent : value; };
    Range range{clamp(low), clamp(high)};
    if (range.high < kFinePercent) range.high = kFinePercent;
    if (range.high < range.low) range.high = range.low;
    return range;
}

// The rendered frame rate to hold for a frame rate on screen, with up to `multiplier` frames shown for each rendered one
// (1: no frame generation). Dynamic MFG reaches the target by itself down to this; only then does the resolution help.
// `fixed`: the player's own multiplier, which stays.
constexpr double RenderedFps(double onScreen, uint32_t multiplier, bool fixed = false) noexcept
{
    if (onScreen <= 0.0) return 0.0;
    if (multiplier <= 1) return onScreen;
    const double rendered = onScreen / multiplier, least = fixed ? kLeastFixedFps : kLeastRenderedFps;
    return rendered > least ? rendered : onScreen < least ? onScreen : least;
}
// The rendered frame rate below which the size goes under half of the output, for a goal of `rendered`.
constexpr double FpsAtHalf(double rendered, uint32_t multiplier) noexcept
{
    double half = rendered / kDeepWeight;
    if (multiplier > 1 && half > kEnoughAtHalf) half = kEnoughAtHalf;
    const double least = rendered < kLeastFixedFps ? rendered : kLeastFixedFps;
    return half > least ? half : least;
}
// The multiplier the game runs with when the player has fixed one. `accepted`: what Streamline took last, 2 to 6, or another value while it changes; `chosen`: in
// the mod's menu, 0: the game's own; `last`: the one before. It was 2x for a moment at every change, and the goal 60 (26 Dec 2026).
constexpr uint32_t FixedMultiplier(uint32_t accepted, uint32_t chosen, uint32_t last) noexcept
{
    const auto counts = [](uint32_t value) constexpr noexcept { return value >= 2 && value <= 6; };
    return counts(accepted) ? accepted : counts(chosen) ? chosen : counts(last) ? last : 2;
}

// The multiplier the goal counts with. A game turns frame generation off in its menus, and it may be the player's own choice there:
// the size stays as it is for a while, and then the game's frames are all there are. Off in the mod's menu is a choice at once
// (God of War, 23 Dec 2026: 1x picked at 86 frames a second, and the size went up to 100 % for the 30 of 6x).
class GoalWatch
{
public:
    struct Goal { uint32_t multiplier = 1; bool hold = false; };
    static constexpr uint64_t kHoldMs = 20'000;
    // Not for a game that has not turned it on yet. That kept The Witcher 3 at half with the memory full when frame generation came (1.9.0-orbitdlss.25), and in
    // the one run there was its own frames took 14 ms longer from then on; without the wait they had not (26 Dec 2026). The cause is not proven.
    Goal Take(uint32_t multiplier, bool chosenOff, uint64_t nowMs) noexcept
    {
        if (multiplier > 1) { last_ = multiplier; seenMs_ = nowMs; }
        else if (chosenOff || nowMs - seenMs_ >= kHoldMs) last_ = 1;
        return {last_, multiplier <= 1 && last_ > 1};
    }

private:
    uint32_t last_ = 1;
    uint64_t seenMs_ = 0;
};

// The largest percentage DLSS takes when it is made for the step this one is in.
constexpr uint32_t StepTop(uint32_t percent) noexcept { return percent <= 66 ? 66 : percent <= 80 ? 80 : 100; }

// The driver's readings of the card's load, each over 0.2 s and up to 0.2 s old.
class LoadMeter
{
public:
    // `seconds`: how much of `mean` lies after the last change; below 0: not known. `last`: the newest reading.
    struct Load { double mean = 0.0, seconds = -1.0, last = 0.0; };
    void Reading(double load, double now) noexcept { readings_[count_++ % readings_.size()] = {load, now}; }
    // Over the last second, or the two newest readings after `since`, once there is any.
    Load Mean(double now, double since) const noexcept
    {
        double all = 0.0, own = 0.0, last = 0.0;
        uint32_t counted = 0, after = 0;
        for (size_t n = 1; n <= readings_.size() && n <= count_; ++n)
        {
            const One& one = readings_[(count_ - n) % readings_.size()];
            if (one.load <= 0.0 || now - one.time > 1.3) continue;
            if (!counted++) last = one.load;
            all += one.load;
            if (one.time - 0.4 >= since && after < 2) { own += one.load; ++after; }
        }
        return after ? Load{own / after, after * 0.2, last} : counted ? Load{all / counted, 0.0, last} : Load{};
    }

private:
    struct One { double load = 0.0, time = 0.0; };
    std::array<One, 5> readings_{};
    size_t count_ = 0;
};

class Controller
{
public:
    // Another range or goal goes on from the percentage there is.
    // `deep`: the only percentage below 50 % that the engine has a size for; 0: any. `atHalf`: FpsAtHalf; 0: that without frame generation.
    void Configure(double renderedFps, Range range, bool few = false, uint32_t deep = 0, double atHalf = 0.0) noexcept
    {
        const double goal = renderedFps > 0.0 ? 1000.0 / renderedFps : 0.0;
        const double half = goal > 0.0 ? 1000.0 / (atHalf > 0.0 ? atHalf : FpsAtHalf(renderedFps, 1)) : 0.0;
        if (deep && range.low < kFinePercent) range.low = range.low <= deep ? deep : kFinePercent;
        if (goal == goalMs_ && half == halfMs_ && range == range_ && few == few_ && only_ == (deep != 0)) return;
        few_ = few;
        only_ = deep != 0;
        goalMs_ = goal;
        halfMs_ = half;
        range_ = range;
        anchorMs_ = previousMs_ = limitedUntil_ = 0.0;
        quick_ = Known(quick_);
        limitWait_ = kLimitWait;
        probeWait_ = kProbeWait;
        probeStep_ = 2;
        probing_ = false;
        if (percent_ < range_.low) Set(range_.low, 0.0);
        if (percent_ > range_.high) Set(range_.high, 0.0);
    }
    // From the top of the first step, or of what there is memory for: `roomy`, as Frame's.
    void Start(uint32_t roomy = kMostPercent) noexcept
    {
        const double goal = goalMs_, half = halfMs_;
        const Range range = range_;
        const bool few = few_, only = only_;
        const Quick known = Known(quick_);
        *this = {};
        quick_ = known;
        few_ = few;
        only_ = only;
        goalMs_ = goal;
        halfMs_ = half;
        range_ = range;
        percent_ = range.high < StepTop(0) ? range.high : StepTop(0);
        if (percent_ > roomy) percent_ = roomy;
        if (percent_ < range.low) percent_ = range.low;
        if (few && !FixedSize(percent_, range.low, range.high, few, only))
            if (const uint32_t size = NextBelow(percent_, range.low, range.high, few, only)) percent_ = size;
        quietUntil_ = kQuiet;
    }

    // One frame rendered at Percent(). `pressed`: the graphics memory is full, and the frames show it. `free`: the largest
    // percentage the DLSS there takes; above it DLSS costs more. `dlssMs`: its time on the GPU now, 0 unknown. `roomy`: the
    // largest percentage there is memory for. `load`: how busy the graphics card is. `dear`: another DLSS costs a long frame.
    // `shows`: what a change does to the picture. `stuck`: there is more in use than there is memory, and another DLSS has to take the place of the one there.
    // True when Percent() is another one from now on.
    bool Frame(double ms, bool pressed, uint32_t free = kMostPercent, double dlssMs = 0.0, uint32_t roomy = kMostPercent,
        const LoadMeter::Load& load = {}, bool dear = false, Shows shows = Shows::eNot, bool stuck = false) noexcept
    {
        time_ += ms / 1000.0;
        if (goalMs_ <= 0.0 || ms <= 0.0) return false;
        const uint32_t before = percent_, fine = Fine(), bottom = Bottom();
        if (pressed && percent_ > bottom)
        {
            // At once, and whatever the frame took: a second and more is what they take then. The size that filled it is
            // left out for half a minute, then for longer.
            // That is the one the frames got slow at, which may be a step above the one there is by now.
            const uint32_t filled = anchorMs_ > 0.0 && anchor_ > percent_ ? anchor_ : percent_;
            anchorMs_ = 0.0;
            ceiling_ = filled > bottom + 6 ? filled - 6 : bottom;
            ceilingUntil_ = time_ + roomWait_;
            roomWait_ = roomWait_ * 2.0 > 240.0 ? 240.0 : roomWait_ * 2.0;
            Set(bottom, 0.0);
            return true;
        }
        if (ms > 250.0 || time_ < quietUntil_) return false;   // a loading screen or a hitch says nothing
        if (skip_) { --skip_; return false; }
        times_[count_++ % times_.size()] = static_cast<float>(ms);
        if (pressedBefore_ && !pressed) late_ = 0.0;   // those with the memory full do not count any more
        pressedBefore_ = pressed;
        late_ = Mean(0.5, 8) > (percent_ <= bottom ? halfMs_ : goalMs_) * 1.04 ? late_ + ms / 1000.0 : 0.0;
        // The largest size for now; what is there already stays. Up to `top` a size costs its pixels only.
        uint32_t most = Top();
        if (roomy < most) most = roomy > percent_ ? roomy : percent_ < most ? percent_ : most;
        const uint32_t unpressed = most;
        if (pressed && percent_ < most) most = percent_;
        if (load.seconds >= 0.0 && load.mean > 0.0) return Follow(free, dlssMs, most, load, dear, shows, pressed, unpressed, stuck);
        // Without it the frame times are all there is.
        const double now = Mean(0.35, 8);
        if (now <= 0.0) return false;
        const uint32_t top = free < percent_ ? percent_ : free < most ? free : most;
        const double age = time_ - changed_, steady = Mean(1.0, 16);
        if (steady > 0.0 && previousMs_ > 0.0)
        {
            // What the last change did tells how much of the frame goes with the pixels.
            const double pixels = Pixels(percent_, previous_);
            if (pixels > 1.1 || pixels < 0.9)
            {
                const double seen = (1.0 - steady / previousMs_) / (1.0 - pixels);
                share_ = share_ * 0.7 + 0.3 * (seen < 0.1 ? 0.1 : seen > 1.0 ? 1.0 : seen);
            }
            previousMs_ = 0.0;
        }
        if (limitedUntil_ > 0.0)
        {
            if (steady > 0.0 && limitedMs_ <= 0.0) limitedMs_ = steady;
            // A heavier scene ends the wait early.
            if (time_ < limitedUntil_ && !(steady > 0.0 && steady > limitedMs_ * 1.15)) return false;
            limitedUntil_ = 0.0;
        }
        const double deep = halfMs_;
        if (steady > (percent_ < bottom ? deep : goalMs_) * 1.04 && anchorMs_ > 0.0)
        {
            const double pixels = Pixels(percent_, anchor_);
            // askagain.1: with a full graphics memory Cyberpunk took 46 ms at 50 % and 44 to 60 at 30 %.
            const uint32_t give = bottom < anchor_ ? bottom : anchor_;
            if (pressed && pixels < 0.7 && give > percent_ && (1.0 - steady / anchorMs_) / (1.0 - pixels) < 0.2)
            {
                anchorMs_ = 0.0;
                limitedMs_ = steady;
                limitedUntil_ = time_ + limitWait_;
                limitWait_ = limitWait_ * 2.0 > 60.0 ? 60.0 : limitWait_ * 2.0;
                Set(give, 0.0);
                return true;
            }
            if (pixels < 0.82 && (1.0 - steady / anchorMs_) / (1.0 - pixels) < 0.2)
            {
                anchorMs_ = limitedMs_ = 0.0;
                limitedUntil_ = time_ + limitWait_;
                limitWait_ = limitWait_ * 2.0 > 60.0 ? 60.0 : limitWait_ * 2.0;
                const uint32_t from = few_ ? anchor_ : bottom, back = from < most ? from : most;
                Set(few_ || back > top ? back : top, 0.0);
                return percent_ != before;
            }
        }
        const double goal = percent_ <= bottom ? deep : goalMs_;
        if ((now > goal * 1.04 && Median() > goal * 1.04) || now > goal * 1.25)
        {
            const double worst = steady > now ? steady : now;
            // Below 50 % the picture shows it, and DLSS needs a feature for every size: only after some seconds. With few sizes above that: when a
            // whole second was a quarter short, or two of them 8 %.
            const bool deeper = percent_ <= fine;
            if (deeper ? percent_ <= range_.low || stuck || (percent_ <= bottom ? late_ < kDeepLate
                    : age < 1.0 || (steady <= goalMs_ * 1.25 && Mean(2.0, 24) <= goalMs_ * 1.08)) : age < 0.4) return false;
            if (probing_ && age < 2.5) probeWait_ = probeWait_ * 2.0 > 30.0 ? 30.0 : probeWait_ * 2.0;
            probeStep_ = 2;
            // The first size that was too slow, and its time; a scene that got heavier since begins anew.
            if (anchorMs_ <= 0.0 || worst > anchorMs_ * 1.05) { anchor_ = percent_; anchorMs_ = worst; }
            if (deeper)
            {
                const uint32_t next = Deeper(worst, goal);
                if (!next) return false;
                if (raisedAt_ >= 0.0)
                    deepWait_ = time_ - raisedAt_ >= kDeepWait * 2.0 ? kDeepWait : deepWait_ * 2.0 > 120.0 ? 120.0 : deepWait_ * 2.0;
                raisedAt_ = -1.0;
                deepUntil_ = time_ + deepWait_;
                Set(next, worst);
                return true;
            }
            Set(Lower(now), now);
            if (steppedAt_ >= 0.0 && StepTop(percent_) < StepTop(before))
            {
                // DLSS goes back a step. When the next one did not last, it waits longer.
                stepWait_ = time_ - steppedAt_ >= kStepWait ? kStepWait : stepWait_ * 2.0 > 240.0 ? 240.0 : stepWait_ * 2.0;
                stepAfter_ = time_ + stepWait_;
                steppedAt_ = -1.0;
            }
            return percent_ != before;
        }
        if (steady > 0.0 && steady <= goalMs_ * 1.02) { anchorMs_ = 0.0; limitWait_ = kLimitWait; }
        if (probing_ && age >= probeWait_)
        {
            probing_ = false;
            probeWait_ = kProbeWait;
            probeStep_ = probeStep_ + 2 > 6 ? 6 : probeStep_ + 2;
        }
        if (percent_ < fine) return Higher(steady, age, most, dlssMs);
        if (age < 1.0 || steady <= 0.0) return false;
        if (percent_ >= top) return NextStep(steady, age, free, most, dlssMs);
        if (steady < goalMs_ * 0.98)
            for (uint32_t next = percent_ + 4 < top ? percent_ + 4 : top; next > percent_; --next)
                if (steady * (1.0 - share_ + share_ * Pixels(next, percent_)) <= goalMs_ * 0.99)
                {
                    Set(next, steady);
                    return true;
                }
        if (steady <= goalMs_ * 1.02 && age >= probeWait_)
        {
            Set(percent_ + probeStep_ < top ? percent_ + probeStep_ : top, steady);
            probing_ = true;
            return percent_ != before;
        }
        return NextStep(steady, age, free, most, dlssMs);
    }

    // memory.1: there is no memory any more for the size it chose last, and the game does not know of it yet: back to the one there is.
    void CallOff(uint32_t percent) noexcept
    {
        if (percent == percent_) return;
        steppedAt_ = raisedAt_ = -1.0;
        quick_.roseAt = quick_.raisedAt = quick_.steppedAt = -1.0;
        Set(percent, 0.0);
    }
    // More has been in use for some seconds than there is memory: down to `percent` before the frames get long, and not below half. True when it goes.
    bool MakeRoom(uint32_t percent) noexcept
    {
        const uint32_t bottom = Bottom();
        if (percent_ <= bottom || percent >= percent_) return false;
        while (percent > bottom && !Has(percent)) --percent;
        if (percent < bottom) percent = bottom;
        anchorMs_ = 0.0;
        ceiling_ = percent;
        ceilingUntil_ = time_ + roomWait_;
        steppedAt_ = raisedAt_ = -1.0;
        quick_.roseAt = quick_.raisedAt = quick_.steppedAt = -1.0;
        Set(percent, 0.0);
        return true;
    }

    uint32_t Percent() const noexcept { return percent_; }
    double GoalMs() const noexcept { return goalMs_; }
    double SeenMs() const noexcept { return seenMs_; }   // the frame time that led to the last change; 0: none did
    Range Limits() const noexcept { return range_; }
    // Lowering did not help: something else sets the frame rate.
    bool LimitedElsewhere() const noexcept { return limitedUntil_ > 0.0 || quick_.heldUntil > 0.0; }

private:
    static constexpr double kLimitWait = 10.0, kProbeWait = 2.0, kStepWait = 20.0, kDeepWait = 10.0, kQuiet = 0.6, kBusy = 0.97;
    static constexpr uint32_t kSkipFrames = 4;

    // reactive.1. A frame takes a fixed time on the card and one that goes with its pixels: `fixed` is the former as a part of what all of
    // the output's pixels take, and every change tells more of it.
    struct Quick
    {
        double fixed = 0.29, own = 0.0;             // own: what a frame took before the last change; 0: looked at already
        double vain = 0.0;                          // the part of the pixels that went without a gain
        double heldUntil = 0.0, heldMs = 0.0, heldWait = 4.0;
        double halfMs = 0.0;                        // again.1: a frame at half, before the size went below it
        double upWait = 0.0, roseAt = -1.0;
        double deepWait = 0.0, deepUntil = 0.0, raisedAt = -1.0;   // below 50 %
        double stepWait = 0.0, stepAfter = 0.0, steppedAt = -1.0;  // DLSS made for a larger step
        uint32_t learned = 0, vainFrom = 0, halfFrom = 0;
        bool halfSeen = false, heldDeep = false;
    };
    static constexpr Quick Known(const Quick& quick) noexcept
    {
        Quick known{};
        known.fixed = quick.fixed;
        known.learned = quick.learned;
        return known;
    }
    // Waits longer when the last way up did not last, for `first` seconds otherwise.
    static constexpr double Longer(double wait, double lasted, double enough, double first, double most) noexcept
    { return lasted >= enough ? first : wait < first ? first * 2.0 : wait * 2.0 > most ? most : wait * 2.0; }

    // What a frame takes on the card, however long it lasts.
    static constexpr double Own(double ms, double load) noexcept { return load > 0.0 && load < kBusy ? ms * load / kBusy : ms; }
    static constexpr double Part(uint32_t percent) noexcept { return Pixels(percent, kMostPercent); }
    // The size DLSS is made for.
    static constexpr double Made(uint32_t percent) noexcept
    { return percent < kFinePercent ? double(percent) : percent <= 66 ? 200.0 / 3.0 : percent <= 80 ? 80.0 : 100.0; }
    // Any whole percentage from 50 % up; every other one where a change costs a long frame. Below that DLSS is another one for each.
    bool Has(uint32_t percent) const noexcept
    {
        if (percent < kFinePercent) return FixedSize(percent, range_.low, range_.high, false, only_);
        return percent >= Bottom() && percent <= range_.high && (!few_ || percent == range_.high || (percent - Bottom()) % 2 == 0);
    }
    // What a frame of another size should take on the card. `least`: its pixels' share of the time is no smaller than this.
    double After(double own, uint32_t percent, uint32_t free, double dlssMs, double least = 0.0) const noexcept
    {
        const double here = Part(percent_);
        double fixed = quick_.fixed;
        if (least > 0.0 && fixed > here * (1.0 - least) / least) fixed = here * (1.0 - least) / least;
        const double ms = own * (fixed + Part(percent)) / (fixed + here);
        if (free >= kMostPercent && percent_ <= 66) return ms;
        // DLSS's own time, with L on an RTX 4080: 2.3 ms made for half of the output, 3.4 for two thirds, 4.6 for four fifths and 6.8 for all
        // of it. That is a part of it that every size takes, and the rest by its pixels.
        const auto cost = [](double made) { return 0.133 + made * made / 10000.0; };
        const double made = percent_ < kFinePercent ? Made(percent_) : Made(free);
        return ms + (dlssMs > 0.0 ? dlssMs : goalMs_ * (percent_ < kFinePercent ? 0.06 : 0.1)) * (cost(Made(percent)) / cost(made) - 1.0);
    }

    // `most`: the largest size for now. `back`: and where one that gains nothing goes back to at most, with the memory full as well.
    bool Follow(uint32_t free, double dlssMs, uint32_t most, const LoadMeter::Load& load, bool dear, Shows shows, bool pressed, uint32_t back, bool stuck) noexcept
    {
        Quick& quick = quick_;
        const double age = time_ - changed_, now = Mean(0.1, 5);
        if (now <= 0.0) return false;
        const bool read = load.seconds >= 0.2;   // since the last change
        const Pace pace = PaceOf(shows);
        const double upFirst = few_ && pace.up < 0.5 ? 0.5 : pace.up, deepFirst = dear ? 10.0 : 2.0;
        const bool soon = count_ + kSkipFrames < pace.frames || age < pace.seconds;
        const double steady = Mean(0.2, 8);
        const double deep = halfMs_, here = percent_ < Bottom() ? deep : goalMs_;   // weight.1
        // room.1: with the memory full a frame says what a size is worth only after some seconds, when Windows has moved what it had to.
        if (quick.own > 0.0 && steady > 0.0 && age >= (pressed ? 3.0 : 0.15) && (read || load.last >= kBusy))
        {
            // Right before the change and right after it: later the scene may be another one.
            const double part = Part(percent_), was = Part(previous_), larger = part > was ? part : was;
            const double change = (part > was ? part - was : was - part) / larger, own = Own(steady, read ? load.mean : load.last);
            const double gain = percent_ < previous_ ? 1.0 - own / quick.own : 1.0 - quick.own / own;
            if (percent_ > previous_) quick.vain = 0.0;
            else if (change > 0.12 && gain >= change * (percent_ < Bottom() ? kWorth : 0.15)) quick.vain = 0.0;
            else if (change > 0.12)
            {
                if (quick.vain <= 0.0) quick.vainFrom = previous_;
                quick.vain += change;
                if (percent_ < Bottom() && quick.vain < 0.3) quick.vain = 0.3;   // at once
            }
            if (change > 0.06)
            {
                const double seen = gain / change < 0.12 ? 0.12 : gain / change > 0.97 ? 0.97 : gain / change;
                const double weight = change * 1.2 > 0.7 ? 0.7 : change * 1.2;
                const double share = larger / (quick.fixed + larger) * (1.0 - weight) + seen * weight;
                quick.fixed = larger * (1.0 - share) / share;
                ++quick.learned;
            }
            quick.own = 0.0;
        }
        // again.1: a few frames can hide what a size is worth, so below half it is looked at once more: two seconds of it against two at half. The Witcher 3
        // went down for nothing every six seconds, with the memory full (26 Dec 2026), and noise could keep it there for good.
        if (percent_ >= Bottom()) quick.halfMs = 0.0;
        else if (quick.halfMs > 0.0 && !quick.halfSeen && age >= (pressed ? 6.0 : 3.0))
        {
            quick.halfSeen = true;
            const double lately = Mean(2.0, 16), change = 1.0 - Part(percent_) / Part(quick.halfFrom);
            if (lately > 0.0 && 1.0 - lately / quick.halfMs < change * kWorth)
            {
                if (quick.vain < 0.3) quick.vain = 0.3;
                quick.vainFrom = quick.halfFrom;
            }
        }
        if (quick.heldUntil > 0.0)
        {
            const double lately = quick.heldDeep ? Mean(2.0, 16) : Mean(0.5, 10);
            if (lately > 0.0 && quick.heldMs <= 0.0) quick.heldMs = lately;
            // A heavier scene ends the wait early.
            if (time_ < quick.heldUntil && !(lately > 0.0 && lately > quick.heldMs * (quick.heldDeep ? 1.3 : 1.15))) return false;
            quick.heldUntil = 0.0;
        }
        if (quick.vain >= 0.3)
        {
            // The card is busy, but not with the pixels: with a full graphics memory Cyberpunk took 46 ms at 50 % and 44 to 60 at
            // 30 %. Back to the size it came from, up to what there is memory for.
            quick.vain = 0.0;
            // room.1: with the memory full too, or it stays at the bottom for nothing (The Witcher 3, 26 Dec 2026).
            const uint32_t give = quick.vainFrom < back ? quick.vainFrom : back;
            if (now > here * 1.03 && give > percent_)
            {
                quick.heldMs = 0.0;
                quick.heldDeep = percent_ < Bottom();
                if (quick.heldDeep && quick.heldWait < kDeepHeld) quick.heldWait = kDeepHeld;
                quick.heldUntil = time_ + quick.heldWait;
                const double longest = quick.heldDeep ? kDeepHeldMost : 60.0;
                quick.heldWait = quick.heldWait * 2.0 > longest ? longest : quick.heldWait * 2.0;
                Set(give, 0.0);
                return true;
            }
        }
        if (now <= here * 1.02 && age > 1.0) quick.heldWait = 4.0;

        // Below 50 % the picture shows it: 50 % first, and then only when that is well short, for some seconds.
        const uint32_t bottom = Bottom();
        const bool deeper = percent_ <= bottom;
        const double goal = deeper ? deep : goalMs_;
        // Never lower while the card waits for something else.
        const bool waiting = load.last > 0.0 && load.last < 0.88 && now < goal * 2.5;
        // Where everything is learned anew half a second has to be short, not a few frames.
        const bool lasts = shows != Shows::eAll || now > goal * pace.urgent || Mean(0.5, 10) > goal * 1.06;
        if (!waiting && lasts && ((now > goal * 1.08 && Median() > goal * 1.08) || Mean(0.3, 8) > goal * 1.025))
        {
            if (percent_ <= range_.low || (soon && now <= goal * pace.urgent)) return false;
            // memory.1: that was a frame of 1.5 s down and one of 0.8 back up, for nothing (Cyberpunk 2077, 27 Dec 2026).
            if (deeper && (stuck || late_ < (pressed ? kDeepLatePressed : kDeepLate) || Median() <= goal * 1.04)) return false;
            const double seen = Own(now, load.last), own = seen > goal * 1.01 ? seen : goal * 1.01;
            uint32_t next = 0;
            for (uint32_t size = percent_ - 1; size >= range_.low && (deeper || size >= bottom); --size)
            {
                if (!Has(size)) continue;
                next = size;
                if (After(own, size, free, dlssMs) <= goal * (deeper ? 0.95 : pace.aim)) break;
            }
            if (!next) return false;
            if (quick.roseAt >= 0.0) quick.upWait = Longer(quick.upWait, time_ - quick.roseAt, 1.0, upFirst, 2.0);
            quick.roseAt = -1.0;
            if (next < kFinePercent)
            {
                if (quick.raisedAt >= 0.0) quick.deepWait = Longer(quick.deepWait, time_ - quick.raisedAt, deepFirst * 3.0, deepFirst, dear ? 15.0 : 8.0);
                else if (quick.deepWait < deepFirst) quick.deepWait = deepFirst;
                quick.raisedAt = -1.0;
                quick.deepUntil = time_ + quick.deepWait;
            }
            if (next < bottom)
            {
                if (percent_ >= bottom)
                {
                    const double half = Mean(2.0, 16);
                    quick.halfMs = half > 0.0 ? half : now;
                    quick.halfFrom = percent_;
                }
                quick.halfSeen = false;
            }
            if (quick.steppedAt >= 0.0 && StepTop(next) < StepTop(percent_))
            {
                quick.stepWait = Longer(quick.stepWait, time_ - quick.steppedAt, 6.0, 3.0, 60.0);
                quick.stepAfter = time_ + quick.stepWait;
                quick.steppedAt = -1.0;
            }
            Set(next, now);
            quick.own = seen;
            return true;
        }

        // Up: what a frame takes on the card is known, or no more than what it lasts.
        if (quick.roseAt >= 0.0 && time_ - quick.roseAt > 2.0) quick.upWait = upFirst;
        const bool slow = now > here * 1.03;   // the processor's doing, or it is left as it is
        if (percent_ >= most || steady <= 0.0 || soon || age < (quick.upWait > upFirst ? quick.upWait : upFirst)
            || (slow && !(read && waiting && load.mean < 0.88)) || (percent_ < kFinePercent && time_ < quick.deepUntil)) return false;
        const double own = read ? Own(steady, load.mean) : steady, least = quick.learned < 2 ? 0.4 : 0.25;
        for (uint32_t next = most; next > percent_; --next)
        {
            if (!Has(next)) continue;
            // DLSS's next step is worth three points at least.
            const bool beyond = free < kMostPercent && next > free;
            if (beyond && percent_ >= kFinePercent && (time_ < quick.stepAfter || (next < free + 3 && next < most))) continue;
            // weight.1: from below half up to half at once when that will do, and only after some seconds to a size between.
            const bool half = percent_ < bottom && next == bottom;
            if (next < kFinePercent && age < 4.0) return false;
            const double limit = percent_ < bottom && next <= bottom ? deep * (half ? 0.98 : 0.92) : goalMs_ * (beyond ? 0.95 : 0.96);
            if (After(own, next, free, dlssMs, half ? 0.25 : least) > limit) continue;
            // A point more is not worth a change, unless it is the last one: of all, where everything is learned anew.
            if (percent_ >= kFinePercent && next < percent_ + (few_ && pace.points < 4 ? 4 : pace.points)
                && next < (shows == Shows::eAll ? range_.high : most)) return false;
            if (percent_ < kFinePercent) quick.raisedAt = time_;
            if (beyond) quick.steppedAt = time_;
            quick.roseAt = time_;
            Set(next, steady);
            quick.own = own;
            return true;
        }
        return false;
    }

    // Where a full graphics memory takes it: 50 %, or the lowest above.
    uint32_t Bottom() const noexcept { return range_.low > kFinePercent ? range_.low : kFinePercent; }
    // The lowest size of the part of the range where any will do: with `few` there is none.
    uint32_t Fine() const noexcept { return few_ ? kMostPercent + 1 : Bottom(); }
    // The highest size for now.
    uint32_t Top() const noexcept
    {
        if (time_ >= ceilingUntil_ || ceiling_ >= range_.high) return range_.high;
        return ceiling_ > Bottom() ? ceiling_ : Bottom();
    }
    static constexpr double Pixels(uint32_t percent, uint32_t than) noexcept
    { return double(percent) * percent / (double(than) * than); }

    void Set(uint32_t percent, double ms) noexcept
    {
        previous_ = percent_;
        previousMs_ = seenMs_ = ms;
        quick_.own = 0.0;
        percent_ = percent;
        changed_ = time_;
        skip_ = kSkipFrames;
        count_ = 0;
        late_ = 0.0;
        probing_ = false;
    }
    // Above `free`: three points at least, or it is not worth DLSS's next step, whose cost goes with its pixels.
    bool NextStep(double steady, double age, uint32_t free, uint32_t most, double dlssMs) noexcept
    {
        if (most <= free || percent_ > free || percent_ + 3 < free || time_ < stepAfter_) return false;
        const uint32_t least = free + 3 < most ? free + 3 : most, furthest = percent_ + 4 < most ? percent_ + 4 : most;
        const double step = (dlssMs > 0.0 ? dlssMs : goalMs_ * 0.1) * (free >= 80 ? 0.5625 : 0.44);
        uint32_t next = 0;
        if (steady < goalMs_ * 0.98)
        {
            for (uint32_t size = furthest > least ? furthest : least; size >= least && !next; --size)
                if (steady * (1.0 - share_ + share_ * Pixels(size, percent_)) + step <= goalMs_ * 0.99) next = size;
        }
        // A cap hides how much room there is.
        else if (steady <= goalMs_ * 1.02 && percent_ == free && age >= probeWait_) next = least;
        if (!next) return false;
        const bool probes = steady >= goalMs_ * 0.98;
        Set(next, steady);
        probing_ = probes;
        previousMs_ = 0.0;   // says nothing about the pixels
        steppedAt_ = time_;
        quietUntil_ = time_ + kQuiet;
        return true;
    }
    // Among the fixed sizes: the largest that should do, or the smallest, and from above half no lower than that. 0: there is none.
    uint32_t Deeper(double ms, double goal) const noexcept
    {
        const double share = share_ < 0.25 ? 0.25 : share_;
        uint32_t next = 0;
        for (uint32_t size = NextBelow(percent_, range_.low, range_.high, few_, only_); size; size = NextBelow(size, range_.low, range_.high, few_, only_))
        {
            if (percent_ > Bottom() && size < Bottom()) break;
            next = size;
            if (ms * (1.0 - share + share * Pixels(size, percent_)) <= goal * 0.99) break;
        }
        return next;
    }
    // And up again, one at a time, when its pixels and DLSS's own cost fit.
    bool Higher(double steady, double age, uint32_t most, double dlssMs) noexcept
    {
        uint32_t next = NextAbove(percent_, range_.low, range_.high, few_, only_);
        const uint32_t half = Bottom();
        const auto takes = [&](uint32_t size) noexcept
        {
            const double larger = Made(size) * Made(size) / (Made(percent_) * Made(percent_)) - 1.0;
            return steady * (1.0 - share_ + share_ * Pixels(size, percent_)) + (dlssMs > 0.0 ? dlssMs : goalMs_ * 0.06) * larger;
        };
        // weight.1: up to half at once when that will do.
        if (next && next < half && half <= most && steady > 0.0 && takes(half) <= halfMs_ * 0.93) next = half;
        if (!next || next > most || time_ < deepUntil_ || age < 2.5 || steady <= 0.0) return false;
        const bool below = percent_ < half && next <= half;
        const double goal = below ? halfMs_ : goalMs_;
        const bool fits = takes(next) <= goal * 0.95 && steady < goal * 0.97;
        // A cap hides how much room there is. Not below half, where nothing depends on it.
        const bool probes = !fits && !below && steady >= goal * 0.98 && steady <= goal * 1.02 && age >= 3.0 && age >= probeWait_;
        if (!fits && !probes) return false;
        Set(next, steady);
        probing_ = probes;
        raisedAt_ = time_;
        quietUntil_ = time_ + kQuiet / 2.0;
        return true;
    }
    // The percentage whose frame should take 99 % of the goal: one point at least, eight at most.
    uint32_t Lower(double ms) const noexcept
    {
        const uint32_t fine = Fine();
        const double share = share_ < 0.25 ? 0.25 : share_, pixels = 1.0 - (1.0 - goalMs_ * 0.99 / ms) / share;
        uint32_t next = percent_ > fine + 8 ? percent_ - 8 : fine;
        while (next + 1 < percent_ && Pixels(next + 1, percent_) <= pixels) ++next;
        return next;
    }
    // Over the latest frames that last this long, without the longest one when it stands out. 0: not enough yet.
    double Mean(double seconds, size_t least) const noexcept
    {
        const size_t have = count_ < times_.size() ? count_ : times_.size();
        double sum = 0.0, longest = 0.0;
        for (size_t n = 1; n <= have; ++n)
        {
            const double ms = times_[(count_ - n) % times_.size()];
            sum += ms;
            if (ms > longest) longest = ms;
            if (n <= least || sum - longest < seconds * 1000.0) continue;
            const double rest = (sum - longest) / static_cast<double>(n - 1);
            return longest > rest * 2.0 ? rest : sum / static_cast<double>(n);
        }
        return 0.0;
    }
    double Median() const noexcept
    {
        std::array<float, 12> last{};
        size_t have = count_ < times_.size() ? count_ : times_.size();
        if (have > last.size()) have = last.size();
        for (size_t n = 0; n != have; ++n)
        {
            const float ms = times_[(count_ - 1 - n) % times_.size()];
            size_t at = n;
            for (; at && last[at - 1] > ms; --at) last[at] = last[at - 1];
            last[at] = ms;
        }
        return have ? last[have / 2] : 0.0;
    }

    double late_ = 0.0;   // weight.1: for how long the frames have been too long for a size that is not above half, or for the goal
    double halfMs_ = 0.0;   // static.1: the longest frame at half of the output before the size goes below it
    double goalMs_ = 0.0, time_ = 0.0, changed_ = 0.0, share_ = 0.6, seenMs_ = 0.0;
    double previousMs_ = 0.0, anchorMs_ = 0.0, limitedUntil_ = 0.0, limitedMs_ = 0.0;
    double limitWait_ = kLimitWait, probeWait_ = kProbeWait, ceilingUntil_ = 0.0, roomWait_ = 30.0;
    double stepWait_ = kStepWait, stepAfter_ = 0.0, steppedAt_ = -1.0, quietUntil_ = 0.0;
    double deepWait_ = kDeepWait, deepUntil_ = 0.0, raisedAt_ = -1.0;   // the same below 50 %
    Quick quick_{};
    Range range_{};
    uint32_t ceiling_ = kMostPercent, percent_ = kDefaultHigh, previous_ = kDefaultHigh, anchor_ = kDefaultHigh, skip_ = 0, probeStep_ = 2;
    bool probing_ = false, few_ = false, only_ = false, pressedBefore_ = false;
    std::array<float, 256> times_{};
    size_t count_ = 0;
};

// After a full graphics memory an Unreal game's own buffers can stay in slow memory until another size makes new ones
// (Subnautica 2: 100 ms a frame at 45 % for 5.5 s, 42 ms with the first frame at 39 %). The size to go to for a moment:
// six points lower, and not below 50 % from above it, where DLSS would need another feature, when that is three at least.
constexpr uint32_t PassingPercent(uint32_t percent) noexcept
{
    if (percent >= 53) return percent >= 56 ? percent - 6 : 50;
    return percent >= 39 ? percent - 6 : percent + 6;
}
}
