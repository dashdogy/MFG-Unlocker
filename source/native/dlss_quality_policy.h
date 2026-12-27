#pragma once
// dlssquality.1: the DLSS quality of a game that has its own DLSS, set from the mod's menu. Header only and free of
// NGX, so tests/ampere_runtime (dlss_quality_tests.cpp) checks the rules on the CPU.
//
// A game asks DLSS which size to render at: it calls the function NGX's capability parameters hold under
// "DLSSOptimalSettingsCallback" (Ray Reconstruction: "DLSSDOptimalSettingsCallback") with its output size and its
// quality mode, and reads the size and the range it may move in. The mod answers for the mode picked in the menu
// instead. A pick then takes effect when the game asks again and uses the answer, which many games do only at their
// start (Subnautica 2: six questions, then never again).
//
// dlssquality.2: where the engine's own render scale is found (EngineScale; Unreal Engine's r.ScreenPercentage), the mod
// sets that instead, and the game follows in its next frame. EngineControl has the rules. The game's questions then get
// DLSS's own answers, so that its options go on meaning what they say.
//
// Streamline's sl.dlss asks too, by itself, when it makes the DLSS feature, and creates the feature at the size it is
// told (dlssEntry.cpp dlssBeginEvent). Were that answer newer than the one the game renders at, DLSS would be made for
// another size than the frames it gets. So Streamline's own ask repeats what the game was last told, and a game that
// never asked keeps DLSS's own answer.
//
// AskRate and Trial are the evidence for a dynamic quality: how often a game asks while DLSS runs, and what happens
// when the answer changes under it (does it follow, how fast, does it make DLSS again, how long is the longest frame).
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>

namespace dlss_quality
{
enum class Mode : uint32_t
{
    eGame = 0,   // DLSS's own answer
    eDlaa,
    eQuality,
    eBalanced,
    ePerformance,
    eUltraPerformance,
    eCustom,     // a percentage of the output, per axis
    eDynamic,    // dlssquality.10: the percentage that holds a frame rate (dynamic_resolution_policy.h), in an engine whose
                 // scale a pick changes live; elsewhere the game's own
};
inline constexpr uint32_t kModes = 8;
// The range of the driver's own setting for this (NvApiDriverSettings.h, NGX_DLSS_SR_OVERRIDE_SCALING_RATIO).
// orbitdlss.2: and a little below it: DLSS and Ray Reconstruction run at 30 % as well (measured, down to 25).
inline constexpr uint32_t kMinPercent = 30, kMaxPercent = 100, kDefaultPercent = 67;

// percent is 0 unless the mode is eCustom, so two selections that ask for the same compare equal.
struct Selection
{
    Mode mode = Mode::eGame;
    uint32_t percent = 0;
    friend constexpr bool operator==(const Selection&, const Selection&) = default;
};

constexpr uint32_t ClampPercent(uint32_t percent) noexcept
{
    return percent < kMinPercent ? kMinPercent : percent > kMaxPercent ? kMaxPercent : percent;
}

// A mode this build does not know reads as the game's own.
constexpr Selection Normalize(uint32_t mode, uint32_t percent) noexcept
{
    if (mode >= kModes) return {};
    const Mode value = static_cast<Mode>(mode);
    return {value, value == Mode::eCustom ? ClampPercent(percent) : 0u};
}

constexpr uint32_t Pack(Selection selection) noexcept
{
    return static_cast<uint32_t>(selection.mode) | (selection.percent << 8);
}
constexpr Selection Unpack(uint32_t packed) noexcept { return Normalize(packed & 0xFFu, packed >> 8); }

// NVSDK_NGX_PerfQuality_Value.
inline constexpr int32_t kMaxPerf = 0, kBalanced = 1, kMaxQuality = 2, kUltraPerformance = 3, kUltraQuality = 4,
    kDlaa = 5;

// The DLSS mode a selection asks for; for a percentage the mode whose size is nearest (100, 66.7, 58, 50, 33.3 %),
// which decides the model DLSS uses by default. -1: the game's own.
constexpr int32_t PerfQualityFor(Selection selection) noexcept
{
    switch (selection.mode)
    {
    case Mode::eDlaa: return kDlaa;
    case Mode::eQuality: return kMaxQuality;
    case Mode::eBalanced: return kBalanced;
    case Mode::ePerformance: return kMaxPerf;
    case Mode::eUltraPerformance: return kUltraPerformance;
    case Mode::eCustom:
        return selection.percent >= kMaxPercent ? kDlaa : selection.percent >= 62 ? kMaxQuality
            : selection.percent >= 54 ? kBalanced : selection.percent >= 42 ? kMaxPerf : kUltraPerformance;
    default: return -1;
    }
}

constexpr const char* PerfQualityName(int32_t quality) noexcept
{
    switch (quality)
    {
    case kMaxPerf: return "Performance";
    case kBalanced: return "Balanced";
    case kMaxQuality: return "Quality";
    case kUltraPerformance: return "Ultra Performance";
    case kUltraQuality: return "Ultra Quality";
    case kDlaa: return "DLAA";
    default: return "unknown";
    }
}

constexpr const char* ModeName(Mode mode) noexcept
{
    switch (mode)
    {
    case Mode::eGame: return "Game";
    case Mode::eDlaa: return "DLAA";
    case Mode::eQuality: return "Quality";
    case Mode::eBalanced: return "Balanced";
    case Mode::ePerformance: return "Performance";
    case Mode::eUltraPerformance: return "Ultra Performance";
    case Mode::eCustom: return "Custom";
    case Mode::eDynamic: return "Dynamic";
    default: return "unknown";
    }
}

struct Size
{
    uint32_t width = 0, height = 0;
    constexpr bool Valid() const noexcept { return width && height; }
    friend constexpr bool operator==(const Size&, const Size&) = default;
};

// What the callback answers: the size to render at and the range the size may move in while DLSS runs.
struct Answer
{
    Size optimal{}, maximum{}, minimum{};
    constexpr bool Valid() const noexcept { return optimal.Valid(); }
    friend constexpr bool operator==(const Answer&, const Answer&) = default;
};

constexpr Size Scaled(Size output, uint32_t percent) noexcept
{
    return {static_cast<uint32_t>((uint64_t(output.width) * percent + 50) / 100),
        static_cast<uint32_t>((uint64_t(output.height) * percent + 50) / 100)};
}

// The game's answer for `selection`, from DLSS's own answer for the selection's mode. False: DLSS does not offer the
// mode at this size, and the game keeps the answer to its own question.
constexpr bool Adjust(Selection selection, Size output, const Answer& dlss, Answer& told) noexcept
{
    if (selection.mode == Mode::eGame || !output.Valid()) return false;
    if (selection.mode == Mode::eCustom)
    {
        const Size size = Scaled(output, selection.percent);
        if (!size.Valid()) return false;
        told = {size, size, size};
        // The mode's own range stays open to a game that moves its size by itself, widened to hold this one.
        if (dlss.Valid() && dlss.maximum.Valid() && dlss.minimum.Valid())
        {
            if (dlss.maximum.width > size.width) told.maximum = dlss.maximum;
            if (dlss.minimum.width < size.width) told.minimum = dlss.minimum;
        }
        return true;
    }
    // A DLSS from before the DLAA mode has no answer for it; DLAA is the output's size on every version.
    if (selection.mode == Mode::eDlaa && !dlss.Valid())
    {
        told = {output, output, output};
        return true;
    }
    if (!dlss.Valid()) return false;
    told = dlss;
    return true;
}

// dlssquality.3: DLSS's modes leave a gap. Ultra Performance is 33.3 % and nothing else, and the other modes start at
// 50 %. NVIDIA's Unreal plug-in takes the mode whose range holds the engine's scale, and turns DLSS off when none does
// (Subnautica 2 at 47 %). So with the engine's scale at hand the two modes beside the gap are told to meet in it; DLSS
// itself is made at the size it gets.
constexpr Answer CloseGap(int32_t quality, Size output, Answer answer) noexcept
{
    if (!answer.Valid() || !answer.maximum.Valid() || !answer.minimum.Valid()) return answer;
    const Size half = Scaled(output, 50), third{(output.width + 1) / 3, (output.height + 1) / 3};
    if (quality == kUltraPerformance && answer.maximum.width < half.width) answer.maximum = half;
    if (quality == kMaxPerf && third.Valid() && answer.minimum.width > third.width) answer.minimum = third;
    return answer;
}
// dlssquality.5, measured on an RTX 4080 with DLSS 310.9.16 at 3840x2160 (22 Dec 2026, presets K, L and M): a feature
// made as Performance, Balanced or Quality at 50 % or more takes every size from 50 to 100 %; one made for less than
// 50 %, as Ultra Performance or as DLAA takes its own size only (0xBAD00005). With K a size larger than at creation is
// free. L and M allocate for it, 27 to 39 ms on the game's thread, and cost from then on what the largest size costs (L:
// 2.3 ms made for 50 %, 3.4 for 66.7, 6.8 for 100). So the first live change gives the feature and the engine's buffers
// room up to here, and every later one between 50 % and here comes without a long frame.
inline constexpr float kRoomPercent = 200.0f / 3.0f, kLeastSharedPercent = 50.0f;
// dlssquality.7: L and M also keep the memory of every size they were ever made for, until no DLSS feature is left (250
// MB for 66.7 %, 430 for 80, 670 for 100): few sizes, shared by the ones below them. Rounded up, like the engine.
constexpr Size PartOf(Size output, uint32_t numerator, uint32_t denominator) noexcept
{ return {(output.width * numerator + denominator - 1) / denominator, (output.height * numerator + denominator - 1) / denominator}; }
constexpr Size RoomFor(Size output) noexcept { return PartOf(output, 2, 3); }
// The size a feature for `render` is made for: two thirds or four fifths of the output, or its own.
constexpr Size SharedSize(Size render, Size output) noexcept
{
    if (!render.Valid() || !output.Valid() || uint64_t(render.width) * 1000 < uint64_t(output.width) * 496) return render;
    for (const Size room : {RoomFor(output), PartOf(output, 4, 5)})
        if (render.width <= room.width && render.height <= room.height) return room;
    return render;
}
constexpr uint64_t Area(Size size) noexcept { return uint64_t(size.width) * size.height; }
constexpr bool MuchSmaller(Size size, Size than) noexcept { return Area(size) * 5 < Area(than) * 4; }

// How long a size stands before the room for larger ones is given back. A pick that never changed never had any.
inline constexpr uint64_t kStartUs = 2'000'000, kMuchUs = 5'000'000, kStandsUs = 30'000'000, kStandsLongUs = 120'000'000;
// `moved`: picks change while the game runs. `much`: there is much more than the room (a look at DLAA), which can fill
// the graphics memory. Otherwise a camera cut hides the new feature, and without one it waits for two minutes.
// `full`: the graphics memory is, which costs far more than any new feature (Subnautica 2: 108 ms a frame).
inline constexpr uint64_t kFullUs = 1'000'000;
constexpr bool GivesBack(uint64_t stoodUs, bool moved, bool much, bool cut, bool full = false) noexcept
{
    if (full && stoodUs >= kFullUs) return true;
    if (!moved) return stoodUs >= kStartUs;
    if (much) return stoodUs >= kMuchUs;
    return stoodUs >= kStandsLongUs || (cut && stoodUs >= kStandsUs);
}

// dlssquality.11: the same for the dynamic mode, whose sizes above four fifths share the whole output: DLSS keeps the memory
// of every size it was made for (dynamic_resolution::StepTop).
constexpr Size StepSize(Size render, Size output) noexcept
{
    if (!render.Valid() || !output.Valid()) return render;
    return render.width > PartOf(output, 4, 5).width || render.height > PartOf(output, 4, 5).height ? output : SharedSize(render, output);
}

// orbitdlss.2: the step an engine's buffers are made for, and what a larger one takes: EngineScale::roomBytes a pixel, 0.5 GB for
// a million of them (Subnautica 2, 50 to 66 %) or 1.7 (Cyberpunk 2077 with path tracing), and half a gigabyte to spare.
constexpr float RoomStep(float percent) noexcept { return percent < 200.0f / 3.0f + 0.01f ? 200.0f / 3.0f : percent <= 80.0f ? 80.0f : 100.0f; }
constexpr uint64_t RoomCost(Size from, Size to, uint32_t bytes) noexcept
{ return Area(to) > Area(from) ? (Area(to) - Area(from)) * bytes + (uint64_t(512) << 20) : 0; }

// memorylimit.1: Windows names 15.3 GB of a 16 GB card as the limit until memory gets short, then what there really is (11.6 to
// 13.3 GB in four games, 23 Dec 2026), and 15.3 again as soon as the game uses a little less: up to eight times in three
// minutes. What is made beyond the real limit lies in system memory, and stays there for six seconds after there is room again,
// whatever its priority (measured, sr-sizes): so a limit named when memory was short counts for ten minutes. With more in use
// by now and Windows content, there is a little more, and it is not full.
class MemoryLimit
{
public:
    static constexpr uint64_t kRememberUs = 600'000'000, kLeft = uint64_t(256) << 20;

    uint64_t Read(uint64_t used, uint64_t budget, uint64_t nowUs) noexcept
    {
        if (!budget) return 0;
        // The first ones may be short already, while a game loads: the higher one that follows tells.
        if (last_ && budget > most_ + most_ / 16)
        {
            short_ = last_;
            shortUs_ = lastUs_;
        }
        if (budget > most_) most_ = budget;
        if (budget < most_ - most_ / 16)
        {
            short_ = budget;
            shortUs_ = nowUs;
        }
        last_ = budget;
        lastUs_ = nowUs;
        if (!short_ || short_ >= budget || nowUs - shortUs_ >= kRememberUs) return budget;
        const uint64_t limit = used + kLeft > short_ ? used + kLeft : short_;
        return limit < budget ? limit : budget;
    }

private:
    uint64_t most_ = 0, last_ = 0, lastUs_ = 0, short_ = 0, shortUs_ = 0;
};

// The model behind a feature. DLSS's own choice depends on the mode: M for Performance, L for Ultra Performance, K for
// the others (nvsdk_ngx_defs.h of DLSS 310.x).
struct Model
{
    bool costsSize = true;   // it costs what its largest size costs (L, M), not what the frame's costs (J, K)
    bool byMode = false;     // DLSS's own choice
    uint32_t preset = 0;     // dlssquality.8: each one keeps memory of its own
    bool timeByMade = true;  // orbitdlss.2: false: made for a larger size it takes more memory, not more time (Ray Reconstruction)
};
// The graphics memory a feature takes for each pixel more that it is made for: about 72 bytes with L and M, 112 with Ray Reconstruction
// (NgxMemory, 24 Dec 2026, 4K: 414 MB at 42 %, 687 at 66, 915 at 80). With some to spare.
constexpr uint32_t BytesOf(Model model) noexcept { return !model.costsSize ? 10u : model.timeByMade ? 80u : 160u; }
// router.2: what another Ray Reconstruction feature takes beside the one there is: its pictures of the frames before, two of them half as large
// again as the output, and its workspace. For the time of a change only: the one that rests gives it back (dlss_memory::Collect).
constexpr uint64_t BesideBytes(Size size, Size output) noexcept
{ return uint64_t(output.width) * output.height * 40 + uint64_t(size.width) * size.height * 116; }
// room.1: whether there is graphics memory for networks that rest, `used` with those there are. Some to spare before they are kept again, or they would
// come and go. Without it Windows took the game's own pictures off the card: 72 ms a frame at 30 % in place of 38 at 50 (The Witcher 3, 26 Dec 2026).
constexpr bool KeepsRests(bool keeps, uint64_t used, uint64_t budget) noexcept
{ return !budget || used + ((keeps ? uint64_t(768) : uint64_t(1536)) << 20) <= budget; }
// The largest percentage of the output, no lower than `least`, for which another network fits beside the one there is while it takes over.
constexpr uint32_t PercentBeside(uint32_t most, uint32_t least, uint64_t used, uint64_t budget, Size output) noexcept
{
    const auto fits = [&](uint32_t percent) constexpr noexcept
    {
        const Size size{output.width * percent / 100, output.height * percent / 100};
        return used + BesideBytes(size, output) + (uint64_t(256) << 20) <= budget;
    };
    while (most > least && !fits(most)) --most;
    return most;
}
// memory.1: the largest percentage, no lower than `least`, for which there is memory for what a change to it takes: `needs`, in bytes.
template <class Needs>
constexpr uint32_t PercentThatFits(uint32_t least, uint64_t used, uint64_t budget, Needs needs) noexcept
{
    uint32_t percent = 100;
    while (percent > least && used + needs(percent) > budget) --percent;
    return percent;
}
// The largest one, no lower than `least`, whose smaller buffers bring what is in use back under the limit, with some to spare.
constexpr uint32_t PercentThatFrees(uint32_t from, uint32_t least, uint64_t used, uint64_t budget, uint32_t bytes, Size output) noexcept
{
    const auto pixels = [output](uint32_t percent) constexpr noexcept
    { return uint64_t(output.width) * percent / 100 * (uint64_t(output.height) * percent / 100); };
    uint32_t percent = from;
    while (percent > least && used + (uint64_t(256) << 20) > budget + (pixels(from) - pixels(percent)) * bytes) --percent;
    return percent;
}
// How far up the dynamic mode may go. A larger size has to have fitted for some seconds in which DLSS ran: a game that loads is not full yet. The time
// went on through a loading screen, and in its first frame Cyberpunk 2077 had memory by a reading that was no longer true (27 Dec 2026, 4.8 s of one frame).
class RoomToGrow
{
public:
    static constexpr uint64_t kPauseUs = 1'000'000;
    // One frame. `fits`: the largest percentage there is memory for now; `least`: what needs none. `known`: false: the memory is not.
    uint32_t Frame(uint32_t fits, uint32_t least, bool known, uint64_t intervalUs, uint64_t waitUs) noexcept
    {
        if (fits < least) fits = least;
        if (most_ < least) most_ = least;
        if (intervalUs > kPauseUs)
        {
            most_ = least;
            intervalUs = 0;
            Again();
        }
        if (fits <= most_ || !known)
        {
            most_ = fits;
            Again();
            return most_;
        }
        lowest_ = fits < lowest_ ? fits : lowest_;
        stoodUs_ += intervalUs;
        if (stoodUs_ >= waitUs)
        {
            most_ = lowest_;
            Again();
        }
        return most_;
    }
    uint32_t Most() const noexcept { return most_; }

private:
    void Again() noexcept { stoodUs_ = 0; lowest_ = 100; }
    uint64_t stoodUs_ = 0;
    uint32_t most_ = 0, lowest_ = 100;
};
// The same for a feature that rested while another one ran (dlss_sr::ServesAgain).
constexpr bool ServesAgain(Model model) noexcept { return !model.costsSize || !model.timeByMade; }
// The largest percentage of the output with no more pixels than these, 30 at least.
constexpr uint32_t PercentWithin(int64_t pixels, Size output) noexcept
{
    uint32_t percent = 100;
    while (percent > 30 && static_cast<int64_t>(uint64_t(output.width) * percent / 100 * (uint64_t(output.height) * percent / 100)) > pixels) --percent;
    return percent;
}
constexpr bool SameModel(Model model, int32_t left, int32_t right) noexcept
{
    const auto kind = [](int32_t mode) constexpr noexcept { return mode == kMaxPerf ? 1 : mode == kUltraPerformance ? 2 : 0; };
    return !model.byMode || kind(left) == kind(right);
}

constexpr bool InGap(Size render, Size output) noexcept
{
    if (!render.Valid() || !output.Valid()) return false;
    const double scale = double(render.width) / output.width;
    return scale > 0.338 && scale < 0.496;
}

// Whether `size` of `output` is the same scale as `other` of `otherOutput`, within 1 % or 16 pixels: engines round to
// 2, 8 or 16 pixels, and some ask for one output size and create DLSS at another.
constexpr double ScaleGap(uint32_t size, uint32_t output, uint32_t other, uint32_t otherOutput) noexcept
{
    if (!output || !otherOutput) return 1.0;
    const double gap = double(size) / output - double(other) / otherOutput;
    return gap < 0 ? -gap : gap;
}
constexpr bool SameScale(Size size, Size output, Size other, Size otherOutput) noexcept
{
    if (!size.Valid() || !output.Valid() || !other.Valid() || !otherOutput.Valid()) return false;
    const auto sameAxis = [](uint32_t a, uint32_t aOut, uint32_t b, uint32_t bOut) constexpr noexcept
    {
        const double rounding = 16.0 / aOut;
        return ScaleGap(a, aOut, b, bOut) <= (rounding > 0.01 ? rounding : 0.01);
    };
    return sameAxis(size.width, output.width, other.width, otherOutput.width)
        && sameAxis(size.height, output.height, other.height, otherOutput.height);
}

// One question a game asks: which feature, on which API, at which output size and game mode.
struct AskKey
{
    uint32_t api = 0;
    bool rayReconstruction = false;
    Size output{};
    int32_t quality = -1;
    friend constexpr bool operator==(const AskKey&, const AskKey&) = default;
};

struct Told
{
    AskKey key{};
    Selection selection{};    // what the game was last told for this question
    int32_t quality = -1;     // the DLSS mode behind the answer; -1: leave the game's mode at Create
    Answer own{};             // DLSS's answer to the game's own question
    Answer answer{};          // what the game was told
    uint64_t asks = 0;
    uint64_t serial = 0;      // 0: the slot is free
};

// The last answer to every question. The caller serializes every call.
template <size_t N = 32>
class Answers
{
public:
    const Told* Find(const AskKey& key) const noexcept
    {
        for (const auto& told : told_)
            if (told.serial && told.key == key) return &told;
        return nullptr;
    }

    // True when the answer is new or differs from the last one to this question.
    bool Record(const AskKey& key, Selection selection, int32_t quality, const Answer& own, const Answer& answer) noexcept
    {
        Told* slot = nullptr;
        for (auto& told : told_)
            if (told.serial && told.key == key) { slot = &told; break; }
        const bool known = slot != nullptr;
        if (!slot)
        {
            slot = &told_[0];
            for (auto& told : told_)
                if (told.serial < slot->serial) slot = &told;   // a free slot first, then the oldest
            *slot = {};
            slot->key = key;
        }
        const bool changed = !known || !(slot->selection == selection) || !(slot->answer == answer);
        slot->selection = selection;
        slot->quality = quality;
        slot->own = own;
        slot->answer = answer;
        ++slot->asks;
        slot->serial = ++serial_;
        return changed;
    }

    // The changed answer a feature created at `size` took: the exact question first, then the newest answer of the
    // same scale. Null when the size is DLSS's own answer or the game's own idea.
    const Told* TakenBy(const AskKey& created, Size size) const noexcept
    {
        const Told* best = nullptr;
        for (const auto& told : told_)
        {
            if (!told.serial || told.selection.mode == Mode::eGame || told.key.api != created.api
                || told.key.rayReconstruction != created.rayReconstruction
                || !SameScale(size, created.output, told.answer.optimal, told.key.output)) continue;
            // Nearer to DLSS's own answer than to ours: the game's own mode, not the pick.
            if (told.own.Valid() && ScaleGap(size.width, created.output.width, told.own.optimal.width, told.key.output.width)
                    < ScaleGap(size.width, created.output.width, told.answer.optimal.width, told.key.output.width)) continue;
            if (told.key == created) return &told;
            if (!best || told.serial > best->serial) best = &told;
        }
        return best;
    }

    // Whether DLSS's own range for the mode a feature was made in holds this size. Without an answer for the mode: the
    // measured one (kRoomPercent).
    bool InOwnRange(const AskKey& made, Size size) const noexcept
    {
        for (const auto& told : told_)
        {
            if (!told.serial || told.key.api != made.api || told.key.rayReconstruction != made.rayReconstruction
                || told.key.quality != made.quality || !told.own.maximum.Valid() || !told.own.minimum.Valid()
                || !told.key.output.Valid() || !made.output.Valid()) continue;
            const double scale = double(size.width) / made.output.width, full = told.key.output.width;
            return scale >= told.own.minimum.width / full - 0.004 && scale <= told.own.maximum.width / full + 0.004;
        }
        return made.quality >= kMaxPerf && made.quality <= kMaxQuality && made.output.Valid()
            && uint64_t(size.width) * 1000 >= uint64_t(made.output.width) * 496 && size.width <= made.output.width;
    }

    // Whether a game that renders `size` for `key.output` renders what `selection` asks for.
    bool Follows(const AskKey& key, Size size, Selection selection) const noexcept
    {
        for (const auto& told : told_)
        {
            if (!told.serial || told.key.api != key.api || told.key.rayReconstruction != key.rayReconstruction) continue;
            if (selection.mode == Mode::eGame)
            {
                // The game's own mode: only the question it created DLSS with has the right answer.
                if (told.key.quality != key.quality || !told.own.Valid()) continue;
                if (SameScale(size, key.output, told.own.optimal, told.key.output)) return true;
            }
            else if (told.selection == selection && SameScale(size, key.output, told.answer.optimal, told.key.output))
                return true;
            // The game's own mode is the picked one already: nothing has to change.
            else if (selection.mode != Mode::eCustom && told.key.quality == key.quality
                && told.key.quality == PerfQualityFor(selection)
                && SameScale(size, key.output, told.own.optimal, told.key.output)) return true;
        }
        return false;
    }

private:
    std::array<Told, N> told_{};
    uint64_t serial_ = 0;
};

// How often the game asks while DLSS runs, over windows of kWindow frames.
enum class Cadence : uint32_t
{
    eUnknown = 0,     // DLSS has not run for one window yet
    eEveryFrame,
    eRegular,         // several frames of the window, not all
    eOnChange,        // hardly ever: at the start, or when a setting changes
};
constexpr const char* CadenceName(Cadence cadence) noexcept
{
    switch (cadence)
    {
    case Cadence::eEveryFrame: return "every frame";
    case Cadence::eRegular: return "regularly";
    case Cadence::eOnChange: return "only at the start or on a settings change";
    default: return "not known yet";
    }
}

class AskRate
{
public:
    static constexpr uint32_t kWindow = 300;

    void Asked() noexcept { asked_ = true; }

    // One evaluated frame. True when a window ended and the cadence differs from the last window's.
    bool Frame() noexcept
    {
        ++frames_;
        askedFrames_ += asked_;
        asked_ = false;
        if (frames_ < kWindow) return false;
        const Cadence cadence = askedFrames_ * 10 >= frames_ * 9 ? Cadence::eEveryFrame
            : askedFrames_ >= 3 ? Cadence::eRegular : Cadence::eOnChange;
        const bool changed = cadence != cadence_;
        cadence_ = cadence;
        lastAskedFrames_ = askedFrames_;
        frames_ = askedFrames_ = 0;
        return changed;
    }

    Cadence Current() const noexcept { return cadence_; }
    uint32_t LastAskedFrames() const noexcept { return lastAskedFrames_; }

private:
    uint32_t frames_ = 0, askedFrames_ = 0, lastAskedFrames_ = 0;
    bool asked_ = false;
    Cadence cadence_ = Cadence::eUnknown;
};

// The pick changed while DLSS ran: what the game made of it.
class Trial
{
public:
    static constexpr uint64_t kAskWaitUs = 10'000'000;   // how long a game that asks by itself may take
    static constexpr uint32_t kFollowFrames = 300;       // frames after the ask in which a game that follows does
    static constexpr uint32_t kSettleFrames = 30;        // the longest frame is looked for this long after it followed

    enum class Outcome : uint32_t { eNone, eFollowed, eNoAsk, eAskedOnly };

    void Start(Selection from, Selection to, uint64_t nowUs, uint64_t usualFrameUs) noexcept
    {
        *this = {};
        from_ = from;
        to_ = to;
        active_ = true;
        startUs_ = nowUs;
        usualUs_ = usualFrameUs;
    }
    void Stop() noexcept { active_ = false; }

    void Asked(Selection answered, uint64_t nowUs) noexcept
    {
        if (!active_ || asked_ || !(answered == to_)) return;
        asked_ = true;
        askUs_ = nowUs;
        askFrame_ = frame_;
    }
    void Created() noexcept { created_ |= active_ && asked_ && !followed_; }

    // One evaluated frame, `intervalUs` after the one before; `follows`: it was rendered at the new pick's size.
    Outcome Frame(uint64_t nowUs, uint64_t intervalUs, bool follows) noexcept
    {
        if (!active_) return Outcome::eNone;
        ++frame_;
        if (!asked_)
        {
            if (warned_ || nowUs - startUs_ < kAskWaitUs) return Outcome::eNone;
            warned_ = true;   // said once; a later ask still ends the trial
            return Outcome::eNoAsk;
        }
        if (intervalUs > longestUs_) longestUs_ = intervalUs;
        if (timed_ < times_.size()) times_[timed_++] = static_cast<uint32_t>(intervalUs < 0xFFFFFFFF ? intervalUs : 0xFFFFFFFF);
        if (follows && !followed_)
        {
            followed_ = true;
            followUs_ = nowUs;
            followFrame_ = frame_;
        }
        if (followed_)
        {
            if (frame_ - followFrame_ < kSettleFrames) return Outcome::eNone;
            active_ = false;
            return Outcome::eFollowed;
        }
        if (frame_ - askFrame_ < kFollowFrames) return Outcome::eNone;
        active_ = false;
        return Outcome::eAskedOnly;
    }

    bool Active() const noexcept { return active_; }
    bool ReAskedByItself() const noexcept { return asked_ && !warned_; }
    bool Recreated() const noexcept { return created_; }
    Selection From() const noexcept { return from_; }
    Selection To() const noexcept { return to_; }
    uint64_t AskAfterUs() const noexcept { return asked_ ? askUs_ - startUs_ : 0; }
    uint64_t AskAfterFrames() const noexcept { return asked_ ? askFrame_ : 0; }
    uint64_t FollowAfterUs() const noexcept { return followed_ ? followUs_ - startUs_ : 0; }
    uint64_t FollowAfterFrames() const noexcept { return followed_ ? followFrame_ : 0; }
    uint64_t LongestFrameUs() const noexcept { return longestUs_; }
    bool AskedYet() const noexcept { return asked_; }
    bool Followed() const noexcept { return followed_; }
    // dlssquality.6: every frame time from the pick on, in us; 0 after the last one.
    static constexpr size_t kFrameTimes = 20;
    const std::array<uint32_t, kFrameTimes>& FrameTimes() const noexcept { return times_; }
    uint64_t UsualFrameUs() const noexcept { return usualUs_; }

private:
    Selection from_{}, to_{};
    bool active_ = false, asked_ = false, followed_ = false, created_ = false, warned_ = false;
    uint64_t startUs_ = 0, askUs_ = 0, followUs_ = 0, longestUs_ = 0, usualUs_ = 0;
    uint64_t frame_ = 0, askFrame_ = 0, followFrame_ = 0;
    std::array<uint32_t, kFrameTimes> times_{};
    size_t timed_ = 0;
};

// ---- dlssquality.2: the engine's own render scale. ----
// A percentage of the output's width and height that the engine reads every frame. The functions are called on the
// thread that evaluates DLSS and on the mod's worker.
struct EngineScale
{
    bool (*find)() noexcept = nullptr;                             // looks once; true from then on
    bool (*read)(float& percent) noexcept = nullptr;
    bool (*exchange)(float expected, float wanted) noexcept = nullptr;   // only while it is still `expected`
    const wchar_t* name = L"";
    // dlssquality.4, optional: whether the engine keeps its buffers at their largest size, so that a new scale
    // allocates nothing.
    void (*keepBuffers)(bool keep) noexcept = nullptr;
    // orbitdlss.2, optional: the engine draws into buffers of another size: the percentage they are made for, and another one
    // (never less than the scale). And the size it draws for a percentage, where it rounds in a way of its own.
    float (*room)() noexcept = nullptr;
    void (*setRoom)(float percent) noexcept = nullptr;
    Size (*size)(Size output, float percent) noexcept = nullptr;
    // orbitdlss.3: whether it does draw into larger buffers; null: always. And that every change costs a long frame: fewer
    // of them in the dynamic mode, and larger ones. And the graphics memory its buffers take for a pixel more.
    bool (*keeps)() noexcept = nullptr;
    bool fewSizes = false;
    uint32_t roomBytes = 500;
    // askagain.1, optional: the engine takes its size from DLSS's answer. What to answer on this thread now: `now` is false for a
    // question that stays the game's own, and a size that is Valid() goes before `selection`'s. And what DLSS's own answer was, and
    // the size the game draws.
    // `percent`: the size is this engine's own for it (`size` below). `setUp`: the game sets itself up for a pick, so that DLSS goes
    // on where it can.
    struct Reply { bool now = false; Selection selection{}; Size size{}; float percent = 0.0f; bool setUp = false; };
    Reply (*reply)() noexcept = nullptr;
    void (*told)(Size own, Size output) noexcept = nullptr;
    void (*drawn)(Size render, Size output) noexcept = nullptr;
    // The one percentage below 50 % that it has a size for; null or 0: any. And that the scale does nothing while DLSS is off: a pick
    // stays when DLSS pauses, in a menu or while everything is made anew.
    uint32_t (*deepPercent)() noexcept = nullptr;
    bool onlyWithDlss = false;
};

// A custom percentage that an engine has no size for: the nearest that it has one for.
constexpr Selection Nearest(Selection selection, uint32_t deepPercent) noexcept
{
    if (!deepPercent || selection.mode != Mode::eCustom || selection.percent >= 50) return selection;
    return {Mode::eCustom, selection.percent * 2 < deepPercent + 50 ? deepPercent : 50u};
}
// DLSS's answer with another size: its range stays, widened to hold this one.
constexpr Answer Around(Size size, const Answer& dlss) noexcept
{
    Answer told{size, size, size};
    if (dlss.maximum.Valid() && dlss.maximum.width > size.width) told.maximum = dlss.maximum;
    if (dlss.minimum.Valid() && dlss.minimum.width < size.width) told.minimum = dlss.minimum;
    return told;
}

// The percentage a pick asks for; 0: the game's own. DLSS's own sizes (DLSS guide 3.2.1).
constexpr float PercentOf(Selection selection) noexcept
{
    switch (selection.mode)
    {
    case Mode::eDlaa: return 100.0f;
    case Mode::eQuality: return 200.0f / 3.0f;
    case Mode::eBalanced: return 58.0f;
    case Mode::ePerformance: return 50.0f;
    case Mode::eUltraPerformance: return 100.0f / 3.0f;
    case Mode::eCustom: return static_cast<float>(selection.percent);
    default: return 0.0f;
    }
}

// Whether a frame of `render` for `output` was rendered at this percentage; 0 or less is "not set", the full size.
constexpr bool RendersAt(Size render, Size output, float percent) noexcept
{
    if (!render.Valid() || !output.Valid()) return false;
    const double scale = percent > 0.0f ? double(percent) / 100.0 : 1.0;
    const auto sameAxis = [scale](uint32_t size, uint32_t full) constexpr noexcept
    {
        const double gap = double(size) / full - scale, rounding = 16.0 / full;
        return (gap < 0 ? -gap : gap) <= (rounding > 0.01 ? rounding : 0.01);
    };
    return sameAxis(render.width, output.width) && sameAxis(render.height, output.height);
}

// askagain.1: or it is what the engine draws for this percentage, where it has a few sizes only (EngineScale::size).
using SizeOfPercent = Size (*)(Size output, float percent) noexcept;
inline bool DrawnAt(Size render, Size output, float percent, SizeOfPercent size) noexcept
{ return RendersAt(render, output, percent) || (size && render.Valid() && percent > 0.0f && size(output, percent) == render); }

// dlssquality.6: the size the engine will render at this percentage, for a feature made before it does. Unreal rounds
// up (FMath::CeilToInt; Subnautica 2: 43 % of 3840x2160 is 1652x929), in float like here.
constexpr Size SizeAt(Size output, float percent, bool roundsUp) noexcept
{
    const float scale = percent / 100.0f;
    const auto axis = [scale, roundsUp](uint32_t full) constexpr noexcept
    {
        const float exact = static_cast<float>(full) * scale;
        const uint32_t whole = static_cast<uint32_t>(roundsUp ? exact : exact + 0.5f);
        return whole + (roundsUp && static_cast<float>(whole) < exact ? 1u : 0u);
    };
    return {axis(output.width), axis(output.height)};
}

// Holds the engine's scale at the pick while DLSS runs, and gives it back. Before the first change the variable has to
// prove itself: its percentage is the size the game renders at. After a change the game has to follow, or the old
// value goes back and the variable is left alone. A value the game sets meanwhile (its own options) becomes the one
// that is given back. The caller serializes every call.
class EngineControl
{
public:
    enum class Event : uint32_t { eNone, eProven, eSet, eRestored, eNotIt, eNotFollowed, eContested };
    static constexpr uint32_t kProveFrames = 600, kFollowFrames = 180, kMaxSetBacks = 40, kRoomFrames = 3;

    // dlssquality.6: what the next Frame is about to set, so that DLSS can be made for it first. A caller that is not
    // ready leaves Frame out until it is.
    struct Step
    {
        float percent = 0.0f;
        bool change = false;
        bool back = false;    // to the game's own value
        bool moved = false;   // Moved, once Frame has run
    };
    // `direct`: DLSS is made ahead, with room; the scale goes to the pick at once instead of first to the largest size of
    // the room, and the engine's buffers grow when a size needs it.
    Step Next(Selection requested, float current, bool direct = false) const noexcept
    {
        if (refused_ || !proven_) return {};
        const bool owned = owned_ && current == applied_, moved = moved_ || (seen_ && !(requested == first_));
        const float wanted = rejected_ == requested ? 0.0f : PercentOf(requested);
        if (wanted == 0.0f) return owned ? Step{original_, original_ != applied_, true, moved} : Step{};
        // Making room, a size that shares it follows by itself.
        if (owned && (applied_ == wanted || (makingRoom_ && Shares(wanted)))) return {};
        return {Choose(wanted, current, moved && !direct).percent, true, false, moved};
    }

    // One evaluated frame. `current` is the engine's value now; exchange(expected, wanted) changes it.
    template <class Exchange>
    Event Frame(Selection requested, float current, Size render, Size output, Exchange exchange, bool direct = false,
        SizeOfPercent size = nullptr) noexcept
    {
        if (refused_) return Event::eNone;
        if (!seen_) { seen_ = true; first_ = requested; }
        moved_ = moved_ || !(requested == first_);
        if (owned_ && current != applied_)
        {
            owned_ = makingRoom_ = false;   // the game's own new value; the pick goes over it again below
            if (++setBacks_ > kMaxSetBacks) { refused_ = true; return Event::eContested; }
        }
        if (!proven_)
        {
            if (DrawnAt(render, output, current, size)) { proven_ = true; return Event::eProven; }
            if (++unproven_ < kProveFrames) return Event::eNone;
            refused_ = true;
            return Event::eNotIt;
        }
        const float wanted = rejected_ == requested ? 0.0f : PercentOf(requested);
        if (wanted == 0.0f)
        {
            if (requested.mode == Mode::eGame) rejected_ = {};   // picked again later, it is tried again
            return Release(current, exchange) ? Event::eRestored : Event::eNone;
        }
        if (owned_ && makingRoom_)
        {
            // A few frames at the largest size of the room: the game's DLSS and the engine's buffers are made for it.
            if (DrawnAt(render, output, applied_, size)) ++roomFrames_;
            if (roomFrames_ < kRoomFrames && ++waited_ < kFollowFrames) return Event::eNone;
            makingRoom_ = false;
            hasRoom_ = true;
        }
        if (owned_ && applied_ == wanted)
        {
            if (DrawnAt(render, output, wanted, size)) { followed_ = true; waited_ = stops_ = 0; }
            else if (!followed_ && ++waited_ >= kFollowFrames)
            {
                Release(current, exchange);
                refused_ = true;
                return Event::eNotFollowed;
            }
            return Event::eNone;
        }
        const Choice choice = Choose(wanted, current, moved_ && !direct);
        const bool room = choice.room;
        const float next = choice.percent;
        if (!exchange(current, next)) return Event::eNone;   // changed under us: the next frame looks again
        if (!owned_) original_ = current;
        owned_ = touched_ = true;
        applied_ = next;
        makingRoom_ = room;
        roomFrames_ = 0;
        hasRoom_ = moved_ && !room && (Shares(wanted) ? choice.had : wanted >= kRoomPercent - 0.5f && wanted < 99.5f);
        followed_ = false;
        waited_ = 0;
        rejected_ = {};
        if (!(set_ == requested)) { set_ = requested; stops_ = 0; }
        return Event::eSet;
    }

    // DLSS is no longer evaluated. The value goes back; and when DLSS stopped before it ever ran at the pick's size,
    // twice in a row, the pick is what stops it: without this, DLSS would come back with the game's own value, get the
    // pick and stop again, for good (Subnautica 2 at 47 %, every two seconds).
    enum class Stop : uint32_t { eNone, eRestored, eRejected };
    static constexpr uint32_t kMaxStops = 2;
    template <class Exchange>
    Stop Stopped(float current, Exchange exchange) noexcept
    {
        const bool because = owned_ && !followed_;
        const bool back = Release(current, exchange);
        if (because && ++stops_ >= kMaxStops)
        {
            stops_ = 0;
            rejected_ = set_;
            return Stop::eRejected;
        }
        return back ? Stop::eRestored : Stop::eNone;
    }

    // Gives the engine's value back, if it is still ours. True when it did.
    template <class Exchange>
    bool Release(float current, Exchange exchange) noexcept
    {
        if (!owned_) return false;
        owned_ = makingRoom_ = hasRoom_ = false;
        return current == applied_ && exchange(applied_, original_);
    }

    // The room was given back: the next change makes it again.
    void GaveBack() noexcept { hasRoom_ = false; }
    bool MakingRoom() const noexcept { return owned_ && makingRoom_; }
    bool Moved() const noexcept { return moved_; }   // the pick changed while the game ran

    // DLSS refused the size of this pick: the game's own until another one is picked.
    void Reject(Selection selection) noexcept { rejected_ = selection; }

    bool Usable() const noexcept { return !refused_; }
    bool Proven() const noexcept { return proven_ && !refused_; }
    bool Owns() const noexcept { return owned_; }
    bool Touched() const noexcept { return touched_; }   // the scale was changed in this process
    bool Follows(Selection selection) const noexcept { return owned_ && followed_ && applied_ == PercentOf(selection); }
    float Applied() const noexcept { return applied_; }
    float Original() const noexcept { return original_; }
    Selection Rejected() const noexcept { return rejected_; }
    Selection Picked() const noexcept { return set_; }   // the one it last set the scale for

private:
    static constexpr bool SameSize(float left, float right) noexcept { return left - right < 0.5f && right - left < 0.5f; }
    static constexpr bool Shares(float wanted) noexcept
    { return wanted >= kLeastSharedPercent - 0.1f && wanted < kRoomPercent - 0.5f; }
    // The value for a pick: the pick's own, or first the largest of the room. The feature of a size below 50 % and the
    // one of DLAA have no room, whatever the buffers have.
    struct Choice { float percent = 0.0f; bool room = false, had = false; };
    Choice Choose(float wanted, float current, bool moved) const noexcept
    {
        const bool had = hasRoom_ || SameSize(current, kRoomPercent);
        const bool room = moved && Shares(wanted) && !had && !SameSize(current, wanted);
        return {room ? kRoomPercent : wanted, room, had};
    }

    bool refused_ = false, proven_ = false, owned_ = false, touched_ = false, followed_ = false;
    bool seen_ = false, moved_ = false, makingRoom_ = false, hasRoom_ = false;
    float applied_ = 0.0f, original_ = 0.0f;
    uint32_t unproven_ = 0, waited_ = 0, setBacks_ = 0, stops_ = 0, roomFrames_ = 0;
    Selection rejected_{}, set_{}, first_{};
};

// Where the pick stands, for the menu.
enum class State : uint32_t
{
    eNone = 0,       // the game's own quality
    eWaiting,        // the game has not asked since the pick, or has not used the answer yet
    eApplied,        // it renders at the picked size
    eGameDecides,    // it never asks, or asked and made DLSS at a size of its own
    eNotOffered,     // DLSS has no such mode at this output size
};

struct Standing
{
    Selection requested{};
    bool running = false;            // DLSS was evaluated in the last second
    bool follows = false;            // the last frame was rendered at the pick's size
    bool notOffered = false;         // the last ask with this pick was refused by DLSS
    uint64_t asks = 0;               // the game's own asks (not Streamline's)
    uint64_t frames = 0;             // evaluated frames of the running feature
    bool toldRequested = false;      // the game's last answer was for this pick
    bool createdSinceTold = false;   // and it made a DLSS feature after it
    uint64_t framesSinceCreate = 0;
};

inline constexpr uint64_t kDecideFrames = 120;

constexpr State StateOf(const Standing& standing) noexcept
{
    if (standing.requested.mode == Mode::eGame) return State::eNone;
    if (standing.running && standing.follows) return State::eApplied;
    if (standing.notOffered) return State::eNotOffered;
    if (standing.running && !standing.asks && standing.frames >= kDecideFrames) return State::eGameDecides;
    if (standing.running && standing.toldRequested && standing.createdSinceTold
        && standing.framesSinceCreate >= kDecideFrames) return State::eGameDecides;
    return State::eWaiting;
}
}
