// dlssquality.1: the menu's DLSS quality for a game with its own DLSS. The pure rules, then the production
// dlss_quality.cpp against a fake NGX runtime: typed parameter objects, and an optimal-settings function that answers
// as the 310.x providers do (a size and a range per mode, 0x0 for a mode it does not offer).
#include "dlss_quality.cpp"
#include "spill_watch_policy.h"
#include "unreal_scale.h"
#include "unreal_scale_policy.h"
#include "red_scale.h"
#include "asked_scale.h"

#include <cmath>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace
{
using namespace dlss_quality;

unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{
    ++checks;
    failures += !ok;
    std::cout << (ok ? "PASS " : "FAIL ") << text << '\n';
}

std::vector<std::wstring> gLines;
void TestLog(const wchar_t* line) { gLines.emplace_back(line); }

constexpr Size k4K{3840, 2160}, kQhd{2560, 1440}, kHd{1920, 1080};

void PolicyCases()
{
    Check(Normalize(99, 50) == Selection{} && Normalize(2, 50) == Selection{Mode::eQuality, 0},
        "an unknown mode is the game's own; a percentage only counts for Custom");
    Check(Normalize(6, 10).percent == kMinPercent && Normalize(6, 300).percent == kMaxPercent,
        "the custom percentage is clamped");
    bool packs = true;
    for (uint32_t mode = 0; mode != kModes; ++mode) packs &= Unpack(Pack(Normalize(mode, 45))) == Normalize(mode, 45);
    Check(packs, "every selection survives packing");
    Check(PerfQualityFor({Mode::eCustom, 100}) == kDlaa && PerfQualityFor({Mode::eCustom, 67}) == kMaxQuality
        && PerfQualityFor({Mode::eCustom, 58}) == kBalanced && PerfQualityFor({Mode::eCustom, 50}) == kMaxPerf
        && PerfQualityFor({Mode::eCustom, 33}) == kUltraPerformance && PerfQualityFor({}) == -1,
        "a percentage runs in the nearest DLSS mode");
    Check(Scaled(k4K, 50) == kHd && Scaled({3840, 1600}, 67) == Size{2573, 1072}, "a percentage of both axes, rounded");

    const Answer performance{kHd, k4K, kHd};
    Answer told{};
    Check(Adjust({Mode::ePerformance, 0}, k4K, performance, told) && told == performance, "a mode takes DLSS's own answer");
    Check(!Adjust({Mode::eBalanced, 0}, k4K, {}, told), "a mode DLSS does not offer is refused");
    Check(Adjust({Mode::eDlaa, 0}, k4K, {}, told) && told == Answer{k4K, k4K, k4K},
        "DLAA on a DLSS without the mode is the output's size");
    Check(Adjust({Mode::eCustom, 45}, k4K, performance, told) && told.optimal == Size{1728, 972} && told.maximum == k4K
        && told.minimum == told.optimal, "a percentage below the mode's range widens the range");
    Check(Adjust({Mode::eCustom, 45}, k4K, {}, told) && told.maximum == told.optimal && told.minimum == told.optimal,
        "a percentage without a range allows that size only");
    Check(!Adjust({}, k4K, performance, told), "the game's own quality changes nothing");

    Check(SameScale(kHd, k4K, {1920, 1088}, k4K) && !SameScale(kQhd, k4K, {2227, 1253}, k4K),
        "engine rounding is the same scale; Quality and Balanced are not");
    Check(SameScale(kHd, k4K, {50000, 50000}, {100000, 100000}), "scales compare across output sizes");
}

void AnswersCases()
{
    Answers<4> answers;
    const AskKey quality{0, false, k4K, kMaxQuality};
    const Answer own{kQhd, k4K, kHd}, told{kHd, k4K, kHd};
    const Selection performance{Mode::ePerformance, 0};
    Check(answers.Record(quality, performance, kMaxPerf, own, told), "a first answer is new");
    Check(!answers.Record(quality, performance, kMaxPerf, own, told), "the same answer again is not");
    Check(answers.TakenBy(quality, kHd) && answers.TakenBy(quality, kHd)->quality == kMaxPerf,
        "a feature at the told size took it");
    Check(!answers.TakenBy(quality, kQhd), "a feature at DLSS's own size did not");
    Check(!answers.TakenBy({2, false, k4K, kMaxQuality}, kHd) && !answers.TakenBy({0, true, k4K, kMaxQuality}, kHd),
        "another API or Ray Reconstruction does not match");
    Check(answers.Follows(quality, kHd, performance) && !answers.Follows(quality, kQhd, performance)
        && answers.Follows(quality, kQhd, {}) && !answers.Follows(quality, kHd, {}),
        "the rendered size tells the pick from the game's own quality");
    Check(answers.Follows(quality, kQhd, {Mode::eQuality, 0}), "a pick equal to the game's own mode needs no new answer");
    for (uint32_t i = 1; i != 5; ++i) answers.Record({0, false, {1000 * i, 1000}, kBalanced}, {}, -1, own, own);
    Check(!answers.Find(quality), "a full table drops the oldest question");
}

void RateCases()
{
    AskRate rate;
    unsigned changes = 0;
    for (uint32_t i = 0; i != AskRate::kWindow; ++i) { rate.Asked(); rate.Asked(); changes += rate.Frame(); }
    Check(rate.Current() == Cadence::eEveryFrame && changes == 1 && rate.LastAskedFrames() == AskRate::kWindow,
        "asks in every frame, counted once a frame");
    for (uint32_t i = 0; i != AskRate::kWindow; ++i) { if (i % 60 == 0) rate.Asked(); changes += rate.Frame(); }
    Check(rate.Current() == Cadence::eRegular && changes == 2, "an ask a second is regular");
    for (uint32_t i = 0; i != 2 * AskRate::kWindow; ++i) { if (i == 5) rate.Asked(); changes += rate.Frame(); }
    Check(rate.Current() == Cadence::eOnChange && changes == 3, "a single ask is a settings change, reported once");
}

void TrialCases()
{
    const Selection from{}, to{Mode::ePerformance, 0};
    Trial trial;
    uint64_t now = 1'000'000;
    trial.Start(from, to, now, 16'000);
    Check(trial.Frame(now += 16'000, 16'000, false) == Trial::Outcome::eNone, "nothing asked yet");
    trial.Asked(from, now);
    Check(trial.AskAfterUs() == 0, "an ask answered with the old pick does not count");
    trial.Asked(to, now);
    trial.Created();
    Trial::Outcome outcome = trial.Frame(now += 80'000, 80'000, true);
    unsigned frames = 1;
    while (outcome == Trial::Outcome::eNone && frames < 100) { outcome = trial.Frame(now += 16'000, 16'000, true); ++frames; }
    Check(outcome == Trial::Outcome::eFollowed && frames == Trial::kSettleFrames + 1 && trial.Recreated()
        && trial.ReAskedByItself(), "a game that follows is reported once it settled");
    Check(trial.AskAfterUs() == 16'000 && trial.FollowAfterUs() == 96'000 && trial.LongestFrameUs() == 80'000
        && trial.UsualFrameUs() == 16'000, "with its times and its longest frame");
    Check(trial.Frame(now, 0, true) == Trial::Outcome::eNone, "and only once");

    trial.Start(from, to, now, 0);
    unsigned warned = 0;
    for (unsigned i = 0; i != 1000; ++i) warned += trial.Frame(now += 16'000, 16'000, false) == Trial::Outcome::eNoAsk;
    Check(warned == 1 && trial.Active(), "a game that does not ask is reported once and still watched");
    trial.Asked(to, now);
    outcome = Trial::Outcome::eNone;
    for (unsigned i = 0; i != 100 && outcome == Trial::Outcome::eNone; ++i) outcome = trial.Frame(now += 16'000, 16'000, true);
    Check(outcome == Trial::Outcome::eFollowed && !trial.ReAskedByItself(), "a late ask ends it, and not by itself");

    trial.Start(from, to, now, 0);
    trial.Asked(to, now);
    outcome = Trial::Outcome::eNone;
    for (unsigned i = 0; i != 1000 && outcome == Trial::Outcome::eNone; ++i) outcome = trial.Frame(now += 16'000, 16'000, false);
    Check(outcome == Trial::Outcome::eAskedOnly && !trial.Active(), "a game that asks and keeps its size is told apart");
}

void StateCases()
{
    Standing standing{};
    Check(StateOf(standing) == State::eNone, "no pick, no state");
    standing.requested = {Mode::ePerformance, 0};
    Check(StateOf(standing) == State::eWaiting, "a pick waits for DLSS");
    standing.running = true;
    standing.frames = kDecideFrames;
    Check(StateOf(standing) == State::eGameDecides, "DLSS runs and the game never asked");
    standing.asks = 3;
    Check(StateOf(standing) == State::eWaiting, "it asked before the pick");
    standing.toldRequested = standing.createdSinceTold = true;
    Check(StateOf(standing) == State::eWaiting, "it has only just made DLSS again");
    standing.framesSinceCreate = kDecideFrames;
    Check(StateOf(standing) == State::eGameDecides, "it was told and made DLSS at another size");
    standing.follows = true;
    Check(StateOf(standing) == State::eApplied, "it renders at the pick's size");
    standing.follows = false;
    standing.notOffered = true;
    Check(StateOf(standing) == State::eNotOffered, "DLSS refused the mode");
}

void PercentCases()
{
    Check(PercentOf({}) == 0.0f && PercentOf({Mode::eDlaa, 0}) == 100.0f && PercentOf({Mode::ePerformance, 0}) == 50.0f
        && PercentOf({Mode::eCustom, 47}) == 47.0f, "each pick has its percentage");
    Check(RendersAt(kHd, k4K, 50.0f) && RendersAt({1280, 720}, k4K, PercentOf({Mode::eUltraPerformance, 0}))
        && RendersAt(kQhd, k4K, PercentOf({Mode::eQuality, 0})) && !RendersAt(kHd, k4K, 58.0f), "a size tells its percentage");
    Check(RendersAt(k4K, k4K, 0.0f) && RendersAt(k4K, k4K, -1.0f) && !RendersAt(kHd, k4K, 0.0f),
        "a scale that is not set is the full size");
}

void GapCases()
{
    const Size output{1000, 1000}, third{333, 333}, half{500, 500};
    const Answer ultra{third, third, third}, performance{half, output, half}, quality{{667, 667}, output, half};
    Check(CloseGap(kUltraPerformance, output, ultra) == Answer{third, half, third}
        && CloseGap(kMaxPerf, output, performance) == Answer{half, output, third}, "the modes beside the gap meet in it");
    Check(CloseGap(kMaxQuality, output, quality) == quality && CloseGap(kDlaa, output, {output, output, {990, 990}})
        == Answer{output, output, {990, 990}}, "the others keep DLSS's range");
    Check(CloseGap(kUltraPerformance, output, {}) == Answer{} && CloseGap(kMaxPerf, output, {half, {}, {}}) == Answer{half, {}, {}},
        "a DLSS without the mode, or without ranges, is left as it is");
    Check(InGap({1805, 1015}, k4K) && !InGap(kHd, k4K) && !InGap({1280, 720}, k4K), "47 % lies in the gap, the modes do not");
}

// dlssquality.5: room for the sizes from 50 % to two thirds.
void RoomCases()
{
    Check(RoomFor(k4K) == kQhd && RoomFor({3440, 1440}) == Size{2294, 960}, "the room is what Quality renders");
    Check(SharedSize(kHd, k4K) == kQhd && SharedSize(kQhd, k4K) == kQhd && SharedSize({1805, 1015}, k4K) == Size{1805, 1015},
        "from 50 % up to there one size serves all");
    Check(SharedSize({2561, 1441}, k4K) == Size{3072, 1728} && SharedSize({3072, 1728}, k4K) == Size{3072, 1728}
        && SharedSize({3073, 1729}, k4K) == Size{3073, 1729} && SharedSize(k4K, k4K) == k4K && SharedSize({}, k4K) == Size{},
        "and another one up to four fifths");
    Check(MuchSmaller(kHd, kQhd) && !MuchSmaller({2381, 1339}, kQhd) && !MuchSmaller(kQhd, kHd), "a fifth less counts");
    Check(!GivesBack(1'900'000, false, false, true) && GivesBack(2'000'000, false, false, false),
        "the pick the game started with has its own size after two seconds");
    Check(!GivesBack(4'900'000, true, true, true) && GivesBack(5'000'000, true, true, false), "a look at DLAA costs five");
    Check(!GivesBack(29'000'000, true, false, true) && GivesBack(30'000'000, true, false, true)
        && !GivesBack(119'000'000, true, false, false) && GivesBack(120'000'000, true, false, false),
        "room for more changes waits for a camera cut, two minutes at most");
    Check(!GivesBack(900'000, true, false, false, true) && GivesBack(1'000'000, true, false, false, true),
        "a full graphics memory gets it back after one");
    // Subnautica 2's own frames on 22 Dec 2026.
    Check(SizeAt(k4K, 43.0f, true) == Size{1652, 929} && SizeAt(k4K, 45.0f, true) == Size{1728, 972}
        && SizeAt(k4K, 53.0f, true) == Size{2036, 1145} && SizeAt(k4K, 62.0f, true) == Size{2381, 1340}
        && SizeAt(k4K, 73.0f, true) == Size{2804, 1577} && SizeAt(k4K, kRoomPercent, true) == kQhd
        && SizeAt(k4K, 100.0f, true) == k4K, "the size Unreal renders at a percentage");
    Check(SizeAt(k4K, 43.0f, false) == Size{1651, 929} && SizeAt(k4K, 50.0f, false) == kHd, "and an engine that rounds to the nearest");
    constexpr Model own{true, true}, fixed{true, false};
    Check(!SameModel(own, kMaxQuality, kMaxPerf) && SameModel(own, kMaxQuality, kBalanced) && !SameModel(own, kMaxPerf,
        kUltraPerformance) && SameModel(fixed, kMaxQuality, kMaxPerf), "DLSS's own choice of model goes by the mode");
}

// An engine that renders at its scale one frame later.
struct FakeEngine
{
    float percent = 50.0f;
    bool follows = true;
    Size Render() const
    {
        const float scale = (follows ? percent : 50.0f) / 100.0f;
        return {static_cast<uint32_t>(3840 * scale + 0.5f), static_cast<uint32_t>(2160 * scale + 0.5f)};
    }
};

void ControlCases()
{
    using Event = EngineControl::Event;
    const Selection quality{Mode::eQuality, 0}, performance{Mode::ePerformance, 0}, game{};
    FakeEngine engine;
    const auto exchange = [&](float expected, float wanted) noexcept
    {
        if (engine.percent != expected) return false;
        engine.percent = wanted;
        return true;
    };
    EngineControl control;
    Check(control.Frame(quality, engine.percent, engine.Render(), k4K, exchange) == Event::eProven && engine.percent == 50.0f,
        "the scale proves itself before anything is changed");
    Check(control.Frame(quality, engine.percent, kHd, k4K, exchange) == Event::eSet && engine.percent == PercentOf(quality)
        && !control.Follows(quality), "then the pick is set");
    Check(control.Frame(quality, engine.percent, kHd, k4K, exchange) == Event::eNone && !control.Follows(quality),
        "a frame still under way is waited for");
    control.Frame(quality, engine.percent, engine.Render(), k4K, exchange);
    Check(control.Follows(quality) && control.Owns(), "the game follows");
    engine.percent = 58.0f;   // the player changes the mode in the game's own options
    Check(control.Frame(quality, engine.percent, engine.Render(), k4K, exchange) == Event::eSet
        && engine.percent == PercentOf(quality) && control.Original() == 58.0f, "the game's new value is kept for later");
    Check(control.Frame(game, engine.percent, engine.Render(), k4K, exchange) == Event::eRestored && engine.percent == 58.0f
        && !control.Owns(), "Game gives it back");
    Check(control.Frame(game, engine.percent, engine.Render(), k4K, exchange) == Event::eNone, "once");

    control.Frame(performance, engine.percent, engine.Render(), k4K, exchange);
    engine.percent = 77.0f;
    Check(!control.Release(engine.percent, exchange) && engine.percent == 77.0f && !control.Owns(),
        "a value the game set meanwhile is not written over when DLSS stops");
    control.Frame(performance, engine.percent, engine.Render(), k4K, exchange);
    control.Reject(performance);
    Check(control.Frame(performance, engine.percent, engine.Render(), k4K, exchange) == Event::eRestored && engine.percent == 77.0f
        && control.Usable(), "a pick DLSS refused goes back to the game's scale");
    Check(control.Frame(quality, engine.percent, engine.Render(), k4K, exchange) == Event::eSet, "and another pick still works");

    // Subnautica 2 at 47 % before the gap was closed: DLSS stops as soon as the scale is set.
    engine = {};
    const Selection custom{Mode::eCustom, 47};
    EngineControl stops;
    stops.Frame(custom, engine.percent, engine.Render(), k4K, exchange);
    stops.Frame(custom, engine.percent, engine.Render(), k4K, exchange);
    Check(engine.percent == 47.0f && stops.Stopped(engine.percent, exchange) == EngineControl::Stop::eRestored
        && engine.percent == 50.0f, "DLSS stopped: the value goes back");
    Check(stops.Frame(custom, engine.percent, engine.Render(), k4K, exchange) == Event::eSet
        && stops.Stopped(engine.percent, exchange) == EngineControl::Stop::eRejected && engine.percent == 50.0f,
        "stopped again by the same pick: the pick is dropped");
    Check(stops.Frame(custom, engine.percent, engine.Render(), k4K, exchange) == Event::eNone && engine.percent == 50.0f,
        "and DLSS goes on at the game's scale");
    Check(stops.Frame(game, engine.percent, engine.Render(), k4K, exchange) == Event::eNone
        && stops.Frame(custom, engine.percent, engine.Render(), k4K, exchange) == Event::eSet, "picked again, it is tried again");
    stops.Frame(custom, engine.percent, engine.Render(), k4K, exchange);
    Check(stops.Follows(custom) && stops.Stopped(engine.percent, exchange) == EngineControl::Stop::eRestored
        && stops.Frame(custom, engine.percent, engine.Render(), k4K, exchange) == Event::eSet,
        "a pick that ran before DLSS stopped comes back with it");

    engine = {};
    EngineControl deaf;
    deaf.Frame(quality, engine.percent, engine.Render(), k4K, exchange);
    engine.follows = false;
    deaf.Frame(quality, engine.percent, engine.Render(), k4K, exchange);
    Event last = Event::eNone;
    for (uint32_t i = 0; i != EngineControl::kFollowFrames && last == Event::eNone; ++i)
        last = deaf.Frame(quality, engine.percent, engine.Render(), k4K, exchange);
    Check(last == Event::eNotFollowed && engine.percent == 50.0f && !deaf.Usable(), "a game that does not follow gets its value back");

    engine = {};
    engine.percent = 100.0f;
    engine.follows = false;   // renders at 50 % whatever this says
    EngineControl other;
    last = Event::eNone;
    for (uint32_t i = 0; i != EngineControl::kProveFrames && last == Event::eNone; ++i)
        last = other.Frame(quality, engine.percent, engine.Render(), k4K, exchange);
    Check(last == Event::eNotIt && engine.percent == 100.0f && !other.Usable(), "a scale that is not the game's is never changed");

    // dlssquality.5.
    engine = {};
    engine.percent = 58.0f;
    EngineControl saved;
    saved.Frame(performance, engine.percent, engine.Render(), k4K, exchange);
    Check(saved.Frame(performance, engine.percent, engine.Render(), k4K, exchange) == Event::eSet && engine.percent == 50.0f
        && !saved.Moved(), "the pick the game started with is set as it is");

    engine = {};
    const Selection balanced{Mode::eBalanced, 0}, low{Mode::eCustom, 45}, mid{Mode::eCustom, 52}, high{Mode::eCustom, 80},
        full{Mode::eDlaa, 0};
    EngineControl live;
    const auto frame = [&](Selection pick) { return live.Frame(pick, engine.percent, engine.Render(), k4K, exchange); };
    // Frames until the scale is the pick's; 0: at once.
    const auto roomFrames = [&](Selection pick)
    {
        frame(pick);
        uint32_t count = 0;
        for (; count != 20 && engine.percent != PercentOf(pick); ++count)
        {
            if (engine.percent != kRoomPercent || !live.MakingRoom()) return 99u;
            frame(pick);
        }
        return live.MakingRoom() ? 99u : count;
    };
    Check(!live.Next(balanced, engine.percent).change, "nothing is announced before the scale has proven itself");
    frame(game);
    EngineControl::Step next = live.Next(balanced, engine.percent);
    Check(next.change && next.percent == kRoomPercent && next.moved && !next.back && !live.Next(game, engine.percent).change,
        "the next step is known before it is taken");
    Check(live.Next(balanced, engine.percent, true).percent == 58.0f, "with the feature made ahead it is the pick itself");
    Check(live.Frame(balanced, engine.percent, kHd, k4K, exchange) == Event::eSet && engine.percent == kRoomPercent
        && live.MakingRoom() && live.Moved(), "the first change makes room");
    Check(live.Frame(balanced, engine.percent, kHd, k4K, exchange) == Event::eNone && frame(balanced) == Event::eNone
        && frame(balanced) == Event::eNone && engine.percent == kRoomPercent, "for three frames that were rendered with it");
    Check(frame(balanced) == Event::eSet && engine.percent == 58.0f && !live.MakingRoom() && !live.Follows(balanced),
        "then the pick is set");
    frame(balanced);
    Check(live.Follows(balanced) && live.Original() == 50.0f, "and followed");
    next = live.Next(game, engine.percent);
    Check(!live.Next(balanced, engine.percent).change && live.Next(mid, engine.percent).percent == 52.0f && next.change
        && next.back && next.percent == 50.0f, "so are the ones after it, and the way back");
    Check(roomFrames(mid) == 0 && roomFrames(performance) == 0 && roomFrames(quality) == 0 && roomFrames(balanced) == 0
        && roomFrames(high) == 0 && roomFrames(mid) == 0, "every later size is there at once");
    Check(roomFrames(low) == 0 && roomFrames(mid) == EngineControl::kRoomFrames, "below 50 % there is none");
    Check(roomFrames(full) == 0 && roomFrames(mid) == EngineControl::kRoomFrames, "DLAA has none either");
    live.GaveBack();
    Check(roomFrames(balanced) == EngineControl::kRoomFrames, "given back, it is made again");
    frame(balanced);
    frame(game);
    Check(engine.percent == 50.0f && roomFrames(performance) == 0, "a pick at the game's own size changes nothing");
    frame(game);
    frame(balanced);
    engine.follows = false;
    last = Event::eNone;
    for (uint32_t i = 0; i != 2 * EngineControl::kFollowFrames + 2 && last != Event::eNotFollowed; ++i) last = frame(balanced);
    Check(last == Event::eNotFollowed && engine.percent == 50.0f, "a game that stops following gets its value back from there");
}

// ---- unreal_scale: the engine's classes, as its headers have them. ----
struct StandInVariable
{
    explicit StandInVariable(float value) noexcept : data{value, value} {}
    virtual ~StandInVariable() = default;
    virtual int GetFlags() const { return flags; }
    virtual bool IsVariableFloat() const { return true; }
    virtual void* AsVariableInt() { return nullptr; }
    virtual float* AsVariableFloat() { return data; }
    virtual const void* AsVariableString() const { return nullptr; }
    virtual int* GetCallback() { return &flags; }
    virtual float GetFloat() const { return data[0]; }
    const wchar_t* help = L"help";
    int flags = 0x40;
    void* callbacks[3]{};
    alignas(8) float data[2];
};
const wchar_t* volatile gRegistered = nullptr;
struct StandInAuto
{
    __declspec(noinline) StandInAuto(const wchar_t* name, float value, const wchar_t* help)
        : target(new StandInVariable(value)), ref(target->AsVariableFloat())
    {
        gRegistered = name;
        target->help = help;
    }
    virtual ~StandInAuto() = default;
    StandInVariable* target;
    float* ref;
};
struct StandInNumber
{
    explicit StandInNumber(int value) noexcept : data{value, value} {}
    virtual ~StandInNumber() = default;
    virtual int GetFlags() const { return flags; }
    virtual const void* AsVariableBool() const { return nullptr; }
    virtual int* AsVariableInt() { return data; }
    virtual void* AsVariableFloat() { return nullptr; }
    virtual int GetInt() const { return data[0]; }
    const wchar_t* help = L"help";
    int flags = 0x20;
    void* callbacks[3]{};
    alignas(8) int data[2];
};
struct StandInAutoNumber
{
    __declspec(noinline) StandInAutoNumber(const wchar_t* name, int value, const wchar_t* help)
        : target(new StandInNumber(value)), ref(target->AsVariableInt())
    {
        gRegistered = name;
        target->help = help;
    }
    virtual ~StandInAutoNumber() = default;
    StandInNumber* target;
    int* ref;
};
StandInAuto gScreenPercentage(L"r.ScreenPercentage", 50.0f, L"To render in lower resolution and upscale.");
StandInAutoNumber gResizeMethod(L"r.SceneRenderTargetResizeMethod", 0, L"Control the scene render target resize method.");
StandInAuto gOther(L"r.ScreenPercentage.Default", 77.0f, L"Another variable, of a longer name.");

void UnrealCases()
{
    using namespace unreal_scale_policy;
    // Subnautica 2 (Unreal Engine 5): slots 12 to 16 and 28 to 30 of FConsoleVariable<float>.
    std::vector<Function> table(31);
    const auto code = [&](size_t slot, std::initializer_list<uint8_t> bytes)
    { size_t i = 0; for (const uint8_t byte : bytes) table[slot].code[i++] = byte; };
    for (const size_t slot : {size_t(12), size_t(13), size_t(15), size_t(16), size_t(30)}) code(slot, {0x33, 0xC0, 0xC3, 0xCC});
    code(14, {0x48, 0x8D, 0x41, 0x50, 0xC3, 0xCC, 0xCC, 0xCC});
    code(28, {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C});
    code(29, {0x48, 0x8D, 0x41, 0x20, 0xC3, 0xCC, 0xCC, 0xCC});
    Check(ValueOffset(table.data(), table.size()) == 0x50, "the class says where the value is, and the callback is not it");
    code(28, {0x33, 0xC0, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC});
    Check(ValueOffset(table.data(), table.size()) == -1, "two such places are none");
    code(29, {0x48, 0x8D, 0x81, 0x90, 0x00, 0x00, 0x00, 0xC3});
    Check(ReturnsMember(table[29]) == 0x90, "a far member is read too");

    unreal_scale::SetLogCallback(&TestLog);
    float percent = 0.0f;
    Check(!unreal_scale::Read(percent), "nothing is read before it is found");
    Check(gRegistered && unreal_scale::Find(), "the variable is found through the code that registers it");
    Check(unreal_scale::Read(percent) && percent == 50.0f, "its value, not the longer name's");
    Check(unreal_scale::Exchange(50.0f, 58.0f) && gScreenPercentage.target->data[0] == 58.0f
        && gScreenPercentage.target->data[1] == 58.0f && gOther.target->data[0] == 77.0f, "both copies change at once");
    Check(!unreal_scale::Exchange(50.0f, 67.0f) && unreal_scale::Read(percent) && percent == 58.0f,
        "a value that is no longer the expected one is left alone");
    gScreenPercentage.target->data[1] = 40.0f;
    Check(!unreal_scale::Read(percent) && !unreal_scale::Exchange(58.0f, 67.0f), "copies that differ are not touched");
    gScreenPercentage.target->data[1] = 58.0f;

    unreal_scale::KeepBuffers(true);
    Check(gResizeMethod.target->data[0] == 2 && gResizeMethod.target->data[1] == 2, "the engine's buffers keep their largest size");
    unreal_scale::KeepBuffers(true);
    unreal_scale::KeepBuffers(false);
    Check(gResizeMethod.target->data[0] == 0 && gResizeMethod.target->data[1] == 0, "and follow the render size again");
    unreal_scale::KeepBuffers(true);
    gResizeMethod.target->data[0] = gResizeMethod.target->data[1] = 1;
    unreal_scale::KeepBuffers(false);
    Check(gResizeMethod.target->data[0] == 1, "a setting the game changed meanwhile is the game's");
}

// ---- A fake NGX runtime. ----
struct FakeParameters final : NVSDK_NGX_Parameter
{
    enum class Type { eUnsigned, eSigned, ePointer, eOther };
    struct Value { Type type; uint64_t bits; };
    std::map<std::string, Value> values;

    void Set(const char* name, unsigned long long value) override { values[name] = {Type::eOther, value}; }
    void Set(const char* name, float) override { values[name] = {Type::eOther, 0}; }
    void Set(const char* name, double) override { values[name] = {Type::eOther, 0}; }
    void Set(const char* name, unsigned int value) override { values[name] = {Type::eUnsigned, value}; }
    void Set(const char* name, int value) override { values[name] = {Type::eSigned, static_cast<uint32_t>(value)}; }
    void Set(const char* name, ID3D11Resource*) override { values[name] = {Type::eOther, 0}; }
    void Set(const char* name, ID3D12Resource*) override { values[name] = {Type::eOther, 0}; }
    void Set(const char* name, void* value) override { values[name] = {Type::ePointer, reinterpret_cast<uintptr_t>(value)}; }
    NVSDK_NGX_Result Get(const char*, unsigned long long*) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, float*) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, double*) const override { return NVSDK_NGX_Result_Fail; }
    // Typed like NGX: a read of the other integer type fails.
    NVSDK_NGX_Result Get(const char* name, unsigned int* value) const override
    {
        const auto found = values.find(name);
        if (found == values.end() || found->second.type != Type::eUnsigned) return NVSDK_NGX_Result_Fail;
        *value = static_cast<unsigned int>(found->second.bits);
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result Get(const char* name, int* value) const override
    {
        const auto found = values.find(name);
        if (found == values.end() || found->second.type != Type::eSigned) return NVSDK_NGX_Result_Fail;
        *value = static_cast<int>(found->second.bits);
        return NVSDK_NGX_Result_Success;
    }
    NVSDK_NGX_Result Get(const char*, ID3D11Resource**) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char*, ID3D12Resource**) const override { return NVSDK_NGX_Result_Fail; }
    NVSDK_NGX_Result Get(const char* name, void** value) const override
    {
        const auto found = values.find(name);
        if (found == values.end() || found->second.type != Type::ePointer) return NVSDK_NGX_Result_Fail;
        *value = reinterpret_cast<void*>(static_cast<uintptr_t>(found->second.bits));
        return NVSDK_NGX_Result_Success;
    }
    void Reset() override { values.clear(); }

    uint32_t Number(const char* name) const
    {
        const auto found = values.find(name);
        return found == values.end() ? 0u : static_cast<uint32_t>(found->second.bits);
    }
    bool Signed(const char* name) const
    {
        const auto found = values.find(name);
        return found != values.end() && found->second.type == Type::eSigned;
    }
    Size Render() const { return {Number(NVSDK_NGX_Parameter_OutWidth), Number(NVSDK_NGX_Parameter_OutHeight)}; }
};

uint64_t gNow = 1'000'000;
uint64_t TestNow() noexcept { return gNow; }
bool gStreamlineAsks = false;
bool TestStreamline(const void*) noexcept { return gStreamlineAsks; }
bool Logged(const wchar_t* text)
{
    for (const auto& line : gLines) if (line.find(text) != std::wstring::npos) return true;
    return false;
}

unsigned gAnswered = 0;
bool gOffersUltraPerformance = true;
NVSDK_NGX_Result NVSDK_CONV FakeOptimal(NVSDK_NGX_Parameter* object)
{
    ++gAnswered;
    auto& parameters = *static_cast<FakeParameters*>(object);
    const Size output{parameters.Number(NVSDK_NGX_Parameter_Width), parameters.Number(NVSDK_NGX_Parameter_Height)};
    Size size{}, least{}, most{};
    const auto part = [&](uint32_t numerator, uint32_t denominator)
    { return Size{output.width * numerator / denominator, output.height * numerator / denominator}; };
    switch (static_cast<int>(parameters.Number(NVSDK_NGX_Parameter_PerfQualityValue)))
    {
    case kMaxPerf: size = part(1, 2); least = part(1, 2); most = output; break;
    case kBalanced: size = part(58, 100); least = part(1, 2); most = output; break;
    case kMaxQuality: size = part(2, 3); least = part(1, 2); most = output; break;
    case kUltraPerformance: if (gOffersUltraPerformance) size = least = most = part(1, 3); break;
    case kDlaa: size = least = most = output; break;
    default: break;
    }
    parameters.Set(NVSDK_NGX_Parameter_OutWidth, size.width);
    parameters.Set(NVSDK_NGX_Parameter_OutHeight, size.height);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, most.width);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, most.height);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, least.width);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, least.height);
    return NVSDK_NGX_Result_Success;
}

void Session(uint32_t mode, uint32_t percent = 0)
{
    dlss_quality::testing::Reset();
    dlss_quality::testing::SetClock(&TestNow);
    dlss_quality::testing::SetStreamlineCheck(&TestStreamline);
    SetLogCallback(&TestLog);
    SetRequested(mode, percent);
    gLines.clear();
    gStreamlineAsks = false;
    gAnswered = 0;
    gOffersUltraPerformance = true;
}

FakeParameters Runtime()
{
    FakeParameters parameters;
    parameters.Set(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, reinterpret_cast<void*>(&FakeOptimal));
    parameters.Set("DLSSDOptimalSettingsCallback", reinterpret_cast<void*>(&FakeOptimal));
    NVSDK_NGX_Parameter* const object = &parameters;
    WrapParameters(Api::eD3D12, NVSDK_NGX_Result_Success, &object);
    return parameters;
}

// NGX_DLSS_GET_OPTIMAL_SETTINGS (nvsdk_ngx_helpers.h).
NVSDK_NGX_Result Question(FakeParameters& parameters, Size output, int quality,
    const char* name = NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback)
{
    void* function = nullptr;
    parameters.Get(name, &function);
    parameters.Set(NVSDK_NGX_Parameter_Width, output.width);
    parameters.Set(NVSDK_NGX_Parameter_Height, output.height);
    parameters.Set(NVSDK_NGX_Parameter_PerfQualityValue, quality);
    return reinterpret_cast<NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*)>(function)(&parameters);
}

int gCreateQuality = -1, gRefuseQuality = -1;
unsigned gCreates = 0;
NVSDK_NGX_Handle* MakeFeature(FakeParameters& parameters, Size render, Size output, int quality, uintptr_t handle,
    NVSDK_NGX_Feature feature = NVSDK_NGX_Feature_SuperSampling)
{
    parameters.Set(NVSDK_NGX_Parameter_Width, render.width);
    parameters.Set(NVSDK_NGX_Parameter_Height, render.height);
    parameters.Set(NVSDK_NGX_Parameter_OutWidth, output.width);
    parameters.Set(NVSDK_NGX_Parameter_OutHeight, output.height);
    parameters.Set(NVSDK_NGX_Parameter_PerfQualityValue, quality);
    NVSDK_NGX_Handle* made = nullptr;
    gCreates = 0;
    dlss_quality::Create(Api::eD3D12, feature, &parameters, &made, [&]() noexcept
    {
        ++gCreates;
        gCreateQuality = static_cast<int>(parameters.Number(NVSDK_NGX_Parameter_PerfQualityValue));
        if (gCreateQuality == gRefuseQuality) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        made = reinterpret_cast<NVSDK_NGX_Handle*>(handle);
        return NVSDK_NGX_Result_Success;
    });
    return made;
}

void RenderFrame(FakeParameters& parameters, const NVSDK_NGX_Handle* handle, Size render, uint64_t us = 16'000)
{
    gNow += us;
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, render.width);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, render.height);
    Evaluated(Api::eD3D12, handle, &parameters);
}

void AskCases()
{
    Session(0);
    FakeParameters parameters = Runtime();
    void* wrapped = nullptr;
    parameters.Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &wrapped);
    Check(wrapped && wrapped != reinterpret_cast<void*>(&FakeOptimal), "the runtime's function is replaced");
    NVSDK_NGX_Parameter* const object = &parameters;
    WrapParameters(Api::eD3D12, NVSDK_NGX_Result_Success, &object);
    void* again = nullptr;
    parameters.Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &again);
    Check(again == wrapped, "an object handed out twice is replaced once");

    Check(Question(parameters, k4K, kMaxQuality) == NVSDK_NGX_Result_Success && parameters.Render() == kQhd && gAnswered == 1,
        "without a pick the game gets DLSS's answer, asked once");
    SetRequested(static_cast<uint32_t>(Mode::ePerformance), 0);
    Question(parameters, k4K, kMaxQuality);
    Check(parameters.Render() == kHd, "with a pick it gets the pick's size");
    Check(parameters.Number(NVSDK_NGX_Parameter_PerfQualityValue) == kMaxQuality
        && parameters.Signed(NVSDK_NGX_Parameter_PerfQualityValue), "its own mode is put back, as the type it had");
    Check(Logged(L"Quality at 3840x2160. DLSS answers 2560x1440") && Logged(L"told 1920x1080"), "the log names both answers");
    Question(parameters, k4K, kMaxQuality, "DLSSDOptimalSettingsCallback");
    Check(parameters.Render() == kHd, "Ray Reconstruction is asked the same way");

    SetRequested(static_cast<uint32_t>(Mode::eCustom), 45);
    Question(parameters, k4K, kMaxQuality);
    Check(parameters.Render() == Size{1728, 972}
        && parameters.Number(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width) == 1728
        && parameters.Number(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width) == 3840, "a percentage, with its range");

    gOffersUltraPerformance = false;
    SetRequested(static_cast<uint32_t>(Mode::eUltraPerformance), 0);
    Question(parameters, k4K, kMaxQuality);
    Check(parameters.Render() == kQhd && Read().state == State::eNotOffered,
        "a mode DLSS does not offer leaves the game's own answer and says so");

    SetExcluded(true);
    SetRequested(static_cast<uint32_t>(Mode::ePerformance), 0);
    Question(parameters, k4K, kMaxQuality);
    Check(parameters.Render() == kQhd && Read().excluded && Read().state == State::eNone,
        "nothing changes while another program answers the game");

    // The saved pick, read by an ask before the worker published it.
    Session(0);
    dlss_quality::testing::Reset();
    static unsigned loads = 0;
    SetInitialSelectionLoader([]() noexcept -> uint32_t { ++loads; return Pack({Mode::ePerformance, 0}); });
    FakeParameters early = Runtime();
    Question(early, k4K, kMaxQuality);
    Question(early, k4K, kMaxQuality);
    Check(early.Render() == kHd && loads == 1, "the first ask loads the saved pick, once");
}

void StreamlineCases()
{
    Session(static_cast<uint32_t>(Mode::ePerformance));
    FakeParameters parameters = Runtime();
    gStreamlineAsks = true;
    Question(parameters, k4K, kMaxQuality);
    Check(parameters.Render() == kQhd && Read().asks == 0 && Read().streamlineAsks == 1,
        "Streamline's own ask gets DLSS's answer while the game never asked");
    {
        const GameAskScope game(true);
        Question(parameters, k4K, kMaxQuality);
    }
    Check(parameters.Render() == kHd && Read().asks == 1, "the game's ask through Streamline gets the pick");
    SetRequested(static_cast<uint32_t>(Mode::eBalanced), 0);
    Question(parameters, k4K, kMaxQuality);
    Check(parameters.Render() == kHd, "Streamline's own ask after a new pick repeats what the game was told");
    {
        const GameAskScope feed(false);
        Question(parameters, kQhd, kMaxQuality);
    }
    Check(parameters.Render() == Size{1706, 960}, "an ask from this DLL is not the game's");
}

void CreateCases()
{
    Session(static_cast<uint32_t>(Mode::ePerformance));
    FakeParameters parameters = Runtime();
    Question(parameters, k4K, kMaxQuality);
    auto* handle = MakeFeature(parameters, kHd, k4K, kMaxQuality, 0x100);
    Check(handle && gCreateQuality == kMaxPerf && gCreates == 1
        && parameters.Number(NVSDK_NGX_Parameter_PerfQualityValue) == kMaxQuality
        && parameters.Signed(NVSDK_NGX_Parameter_PerfQualityValue),
        "a feature at the told size runs in the pick's mode; the game's mode is put back");
    MakeFeature(parameters, {1920, 1088}, k4K, kMaxQuality, 0x101);
    Check(gCreateQuality == kMaxPerf, "engine rounding still counts as the told size");
    MakeFeature(parameters, kQhd, k4K, kMaxQuality, 0x102);
    Check(gCreateQuality == kMaxQuality, "a feature at a size of the game's own keeps the game's mode");
    MakeFeature(parameters, kHd, k4K, kMaxQuality, 0x103, NVSDK_NGX_Feature_FrameGeneration);
    Check(gCreateQuality == kMaxQuality, "frame generation is left alone");
    gRefuseQuality = kMaxPerf;
    handle = MakeFeature(parameters, kHd, k4K, kMaxQuality, 0x104);
    Check(handle && gCreates == 2 && gCreateQuality == kMaxQuality, "a refused mode is tried again with the game's own");
    gRefuseQuality = -1;
}

void PlayCases()
{
    Session(static_cast<uint32_t>(Mode::eQuality));
    FakeParameters parameters = Runtime();
    // A game that asks every frame and follows, making DLSS again at the new size.
    Question(parameters, k4K, kMaxQuality);
    Size size = parameters.Render();
    uintptr_t next = 0x200;
    auto* handle = MakeFeature(parameters, size, k4K, kMaxQuality, next++);
    const auto frame = [&](uint64_t us)
    {
        Question(parameters, k4K, kMaxQuality);
        const Size asked = parameters.Render();
        if (!(asked == size))
        {
            Released(Api::eD3D12, handle);
            size = asked;
            handle = MakeFeature(parameters, size, k4K, kMaxQuality, next++);
            us += 50'000;
        }
        RenderFrame(parameters, handle, size, us);
    };
    for (unsigned i = 0; i != AskRate::kWindow + 10; ++i) frame(16'000);
    Check(Read().cadence == Cadence::eEveryFrame && Logged(L"render size every frame"),
        "asks in every frame are seen and logged");
    Check(Read().state == State::eApplied, "a pick equal to the game's own mode is applied");
    SetRequested(static_cast<uint32_t>(Mode::ePerformance), 0);
    for (unsigned i = 0; i != 60; ++i) frame(16'000);
    Check(size == kHd && Read().state == State::eApplied && Read().render == kHd, "the game follows a new pick while it runs");
    Check(Logged(L"Quality to Performance while DLSS ran: the game asked again") && Logged(L"DLSS made again=1")
        && Logged(L"longest frame 66.0 ms (usual 16.0 ms)"), "the log has what the change cost");

    // A game that asked at its start only.
    Session(static_cast<uint32_t>(Mode::eGame));
    parameters = Runtime();
    Question(parameters, k4K, kMaxQuality);
    handle = MakeFeature(parameters, kQhd, k4K, kMaxQuality, 0x300);
    for (unsigned i = 0; i != AskRate::kWindow + 10; ++i) RenderFrame(parameters, handle, kQhd);
    Check(Read().cadence == Cadence::eOnChange && Read().state == State::eNone, "asks at the start only");
    SetRequested(static_cast<uint32_t>(Mode::ePerformance), 0);
    for (unsigned i = 0; i != 1000; ++i) RenderFrame(parameters, handle, kQhd);
    Check(Read().state == State::eWaiting && Logged(L"has not asked again in 10 s"), "a pick waits for the next ask");

    // A game with a size of its own.
    Session(static_cast<uint32_t>(Mode::ePerformance));
    parameters = Runtime();
    handle = MakeFeature(parameters, kQhd, k4K, kMaxQuality, 0x400);
    for (unsigned i = 0; i != 200; ++i) RenderFrame(parameters, handle, kQhd);
    Check(Read().state == State::eGameDecides && gCreateQuality == kMaxQuality, "a game that never asks decides by itself");

    // A game with its own dynamic resolution inside the told range.
    Session(static_cast<uint32_t>(Mode::ePerformance));
    parameters = Runtime();
    Question(parameters, k4K, kMaxQuality);
    handle = MakeFeature(parameters, kHd, k4K, kMaxQuality, 0x500);
    for (unsigned i = 0; i != 20; ++i) RenderFrame(parameters, handle, {1920 + 64 * (i % 5), 1080 + 36 * (i % 5)});
    Check(Read().variesSize && Read().state == State::eApplied && Logged(L"dynamic resolution of its own"),
        "a size that moves without a new feature is the game's dynamic resolution");
    Released(Api::eD3D12, handle);
    const uint64_t frames = Read().frames;
    RenderFrame(parameters, handle, kHd);
    Check(Read().frames == frames, "a released feature is no longer counted");
}

// dlssquality.2: an Unreal game, through the production code: questions at the start only, its scale read every frame.
FakeEngine gUnreal;
bool TestFind() noexcept { return true; }
bool TestRead(float& percent) noexcept { percent = gUnreal.percent; return true; }
bool TestExchange(float expected, float wanted) noexcept
{
    if (gUnreal.percent != expected) return false;
    gUnreal.percent = wanted;
    return true;
}
bool gKept = false;
void TestKeep(bool keep) noexcept { gKept = keep; }
constexpr EngineScale kTestEngine{&TestFind, &TestRead, &TestExchange, L"the test's scale", &TestKeep};

void LiveCases()
{
    gUnreal = {};
    Session(static_cast<uint32_t>(Mode::ePerformance));
    SetEngine(&kTestEngine);
    FakeParameters parameters = Runtime();
    Question(parameters, {1000, 1000}, kMaxQuality);
    Check(parameters.Render() == Size{666, 666}, "with the engine's scale at hand the game's questions keep DLSS's answers");
    Question(parameters, {1000, 1000}, kUltraPerformance);
    Check(parameters.Render() == Size{333, 333}
        && parameters.Number(NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width) == 500, "but for the range beside the gap");
    SetRequested(0, 0);
    auto* const handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0x600);
    Remake remake{};
    unsigned remakes = 0;
    Size size = gUnreal.Render();
    const auto frame = [&](NVSDK_NGX_Result result = NVSDK_NGX_Result_Success)
    {
        gNow += 16'000;
        parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, size.width);
        parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, size.height);
        const Remake now = Evaluated(Api::eD3D12, handle, &parameters);
        if (now.wanted) { remake = now; ++remakes; }
        Finished(Api::eD3D12, handle, result);
        size = gUnreal.Render();   // the next frame is rendered at the scale as it is now
    };
    for (unsigned i = 0; i != 40; ++i) frame();
    Check(Read().engine && gUnreal.percent == 50.0f && remakes == 0, "nothing changes without a pick");

    SetRequested(static_cast<uint32_t>(Mode::eCustom), 47);
    frame();
    frame();
    Check(gUnreal.percent == 47.0f && remakes == 1 && remake.size == Size{1805, 1015} && remake.quality == kMaxPerf && gKept,
        "a size below 50 % is there in the next frame, with a feature of its own");
    for (unsigned i = 0; i != 40; ++i) frame();
    Check(Read().state == State::eApplied && remakes == 1 && Read().render == Size{1805, 1015}
        && Logged(L"Game to 47% while DLSS ran, through the test's scale") && Logged(L"after 32.0 ms (2 frames)")
        && Logged(L"DLSS made again=1"), "and the log has the time it took");

    SetRequested(static_cast<uint32_t>(Mode::eQuality), 0);
    for (unsigned i = 0; i != 5; ++i) frame();
    Check(remakes == 2 && remake.size == kQhd && remake.quality == kMaxQuality && Read().state == State::eApplied,
        "a size larger than the feature was made for makes it again, at once");
    const auto pick = [&](Mode mode, uint32_t percent = 0)
    {
        SetRequested(static_cast<uint32_t>(mode), percent);
        for (unsigned i = 0; i != 60; ++i) frame();
    };
    // The size has stood this long; the frame after that is a camera cut, or not.
    const auto stand = [&](uint64_t us, bool cut)
    {
        gNow += us;
        parameters.Set(NVSDK_NGX_Parameter_Reset, cut ? 1 : 0);
        frame();
        parameters.Set(NVSDK_NGX_Parameter_Reset, 0);
    };
    pick(Mode::ePerformance);
    pick(Mode::eBalanced);
    pick(Mode::eCustom, 52);
    pick(Mode::ePerformance);
    Check(remakes == 2 && gKept && Read().state == State::eApplied && Read().render == kHd,
        "from there down to 50 % and back up it goes on");
    stand(31'000'000, false);
    Check(remakes == 2 && gKept, "the room stays while no camera cut hides a new feature");
    stand(16'000, true);
    Check(remakes == 3 && remake.size == kHd && remake.quality == kMaxPerf && !gKept,
        "then a size that stands gets a feature and buffers of its own");

    pick(Mode::eBalanced);
    Check(remakes == 4 && remake.size == kQhd && remake.quality == kBalanced && gKept && Read().render == Size{2227, 1253}
        && Logged(L"first to make room"), "the next change makes the feature once, with room");
    pick(Mode::ePerformance);
    pick(Mode::eCustom, 64);
    Check(remakes == 4 && Read().state == State::eApplied, "and the ones after that none");

    pick(Mode::eDlaa);
    Check(remakes == 5 && remake.size == k4K && remake.quality == kDlaa, "DLAA has a feature of its own");
    pick(Mode::ePerformance);
    Check(remakes == 6 && remake.size == kQhd && remake.quality == kMaxPerf && gKept && Read().render == kHd,
        "from which the way down makes room as well");
    stand(5'000'000, false);
    Check(remakes == 6 && !gKept, "the engine's largest buffers go soon after");
    pick(Mode::eCustom, 80);
    pick(Mode::ePerformance);
    Check(remakes == 7 && remake.size == Size{3072, 1728}, "a size beyond the room has a feature that takes the smaller ones");
    stand(5'000'000, false);
    Check(remakes == 8 && remake.size == kQhd && remake.quality == kMaxPerf, "and goes back to the room after five seconds");

    SetCostProbe([]() noexcept { return Model{false, false}; });
    pick(Mode::eCustom, 80);
    pick(Mode::eBalanced);
    pick(Mode::ePerformance);
    stand(31'000'000, true);
    Check(remakes == 8 && !gKept, "a model that costs the frame's size keeps its feature for all of them");
    SetCostProbe([]() noexcept { return Model{true, true}; });
    pick(Mode::eQuality);
    stand(31'000'000, true);
    Check(remakes == 9 && remake.size == kQhd && remake.quality == kMaxQuality,
        "DLSS's own model for the mode comes back once the size stands");
    SetCostProbe(nullptr);
    SetRequested(0, 0);
    for (unsigned i = 0; i != 5; ++i) frame();
    Check(gUnreal.percent == 50.0f && Read().state == State::eNone, "Game goes back to the game's scale");
    stand(31'000'000, true);
    Check(remakes == 10 && remake.size == kHd && remake.quality == -1, "and to the game's own feature");

    SetRequested(static_cast<uint32_t>(Mode::eUltraPerformance), 0);
    for (unsigned i = 0; i != 5; ++i) frame();
    for (unsigned i = 0; i != 12; ++i) frame(NVSDK_NGX_Result_FAIL_InvalidParameter);
    Check(Logged(L"DLSS refused 4 frames in a row at 1280x720 as Ultra Performance") && gUnreal.percent == 50.0f
        && Read().state == State::eNotOffered && remake.size == kHd, "a size DLSS goes on refusing is taken back");

    SetRequested(static_cast<uint32_t>(Mode::eCustom), 47);
    for (unsigned i = 0; i != 3; ++i) frame();
    for (unsigned i = 0; i != 4; ++i) frame(NVSDK_NGX_Result_FAIL_InvalidParameter);
    frame();
    Check(gUnreal.percent == 47.0f && remake.size == Size{1805, 1015} && remake.quality == kUltraPerformance
        && Logged(L"at 1805x1015 as Performance") && Logged(L"is tried in the mode beside it"),
        "a size in the gap is tried in both modes");
    for (unsigned i = 0; i != 4; ++i) frame(NVSDK_NGX_Result_FAIL_InvalidParameter);
    for (unsigned i = 0; i != 3; ++i) frame();
    Check(gUnreal.percent == 50.0f && Read().state == State::eNotOffered && Logged(L"as Ultra Performance"),
        "and dropped when both are refused");

    SetRequested(static_cast<uint32_t>(Mode::eBalanced), 0);
    for (unsigned i = 0; i != 5; ++i) frame();
    Check(gUnreal.percent == 58.0f, "the next pick is set");
    Tick();
    Check(gUnreal.percent == 58.0f, "and held while DLSS runs");
    gNow += 1'500'000;
    Tick();
    Check(gUnreal.percent == 50.0f && !gKept && Logged(L"DLSS stopped"), "DLSS stopped: the game's scale is back");
    for (unsigned i = 0; i != 5; ++i) frame();
    Check(gUnreal.percent == 58.0f, "and the pick again once it runs");

    // A DLSS that does not take what was measured: a feature per size, and no feature per frame.
    for (unsigned i = 0; i != 5; ++i) frame();
    const unsigned before = remakes;
    frame(NVSDK_NGX_Result_FAIL_InvalidParameter);
    Check(Logged(L"DLSS refused 2227x1253 from a feature made for 2560x1440 as Balanced"), "a refused size is known");
    for (unsigned i = 0; i != 20; ++i) frame();
    Check(remakes == before + 1 && remake.size == Size{2227, 1253}, "and gets a feature of its own, once");
}

// dlssquality.4: NVIDIA's plug-in makes DLSS again whenever the nearest quality mode changes.
void SharedCases()
{
    gUnreal = {};
    gUnreal.percent = 200.0f / 3.0f;   // the game's own Quality
    Session(0);
    SetEngine(&kTestEngine);
    FakeParameters first = Runtime(), second;
    const auto* const handle = MakeFeature(first, kQhd, k4K, kMaxQuality, 0x700);
    FakeParameters* current = &first;
    const auto frames = [&](unsigned count)
    {
        for (unsigned i = 0; i != count; ++i)
        {
            RenderFrame(*current, handle, gUnreal.Render());
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
        }
    };
    const auto ask = [&](Size render, int quality, int flags = 0)
    {
        second.Set(NVSDK_NGX_Parameter_Width, render.width);
        second.Set(NVSDK_NGX_Parameter_Height, render.height);
        second.Set(NVSDK_NGX_Parameter_OutWidth, 3840u);
        second.Set(NVSDK_NGX_Parameter_OutHeight, 2160u);
        second.Set(NVSDK_NGX_Parameter_PerfQualityValue, quality);
        second.Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        return Share(Api::eD3D12, NVSDK_NGX_Feature_SuperSampling, &second);
    };
    frames(5);
    Check(!ask({1728, 972}, kMaxPerf), "without a pick every feature is the game's to make");
    SetRequested(static_cast<uint32_t>(Mode::eCustom), 52);
    frames(3);
    Check(ask({1997, 1123}, kMaxPerf) == handle && Read().shared == 1 && Logged(L"the one made for 2560x1440 goes on"),
        "for a smaller size in another mode it gets the feature it has");
    Check(!ask({1728, 972}, kMaxPerf), "but not below 50 %, where DLSS would refuse the size");
    current = &second;
    frames(3);
    Check(Read().state == State::eApplied && Read().render == Size{1997, 1123}, "which goes on with the new parameters");
    Check(ReleaseShared(Api::eD3D12, handle) && !ReleaseShared(Api::eD3D12, handle),
        "the first release lets go of the older use, the last one is NVIDIA's");
    Check(!ask(k4K, kDlaa), "a larger size needs a feature of its own");
    Check(!ask({1997, 1123}, kMaxPerf, 0x40), "and so does one with other options");
    Check(!Share(Api::eVulkan, NVSDK_NGX_Feature_SuperSampling, &second)
        && !Share(Api::eD3D12, NVSDK_NGX_Feature_RayReconstruction, &second), "or of another kind");
    SetRequested(0, 0);
    frames(3);
    Check(ask(kQhd, kMaxQuality) == handle, "on the way back to the game's scale as well");
    ReleaseShared(Api::eD3D12, handle);
    frames(200);
    Check(!ask({1997, 1123}, kMaxPerf), "and then the game makes its own again");
}
}

// dlssquality.6: the scale waits until DLSS was made for the next size on another thread.
namespace
{
void AheadCases()
{
    gUnreal = {};
    Session(0);
    SetEngine(&kTestEngine);
    FakeParameters parameters = Runtime();
    auto* const handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0x900);
    Remake made{}, asked{};
    unsigned makes = 0, asks = 0, left = 0, takesFrames = 3, unseen = 0;
    bool refuse = false;
    Size size = gUnreal.Render();
    uint64_t frameUs = 16'000;
    const auto frames = [&](unsigned count)
    {
        for (unsigned i = 0; i != count; ++i)
        {
            gNow += frameUs;
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, size.width);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, size.height);
            const Remake now = Evaluated(Api::eD3D12, handle, &parameters, true);
            if (now.wanted) { made = now; ++makes; }
            unseen += now.unseen;
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
            if (left && --left == 0) Prepared(Api::eD3D12, handle, asked.size, asked.quality, !refuse);
            if (TakePreparation(Api::eD3D12, handle, asked)) { ++asks; left = takesFrames; }
            size = gUnreal.Render();
        }
    };
    const auto pick = [&](Mode mode, unsigned count, uint32_t percent = 0)
    {
        SetRequested(static_cast<uint32_t>(mode), percent);
        frames(count);
    };
    const auto stand = [&](uint64_t us, bool cut)
    {
        gNow += us;
        parameters.Set(NVSDK_NGX_Parameter_Reset, cut ? 1 : 0);
        frames(1);
        parameters.Set(NVSDK_NGX_Parameter_Reset, 0);
    };
    frames(5);
    Check(asks == 0 && makes == 0, "nothing is made ahead without a pick");

    pick(Mode::eCustom, 1, 47);
    Check(asks == 1 && asked.size == Size{1805, 1016} && asked.quality == kMaxPerf && gUnreal.percent == 50.0f && makes == 0,
        "the feature for the next size is asked for first");
    frames(3);
    Check(gUnreal.percent == 50.0f && Read().state == State::eWaiting && Read().render == kHd,
        "until it is there the game goes on at its size");
    frames(2);
    Check(gUnreal.percent == 47.0f && makes == 1 && made.size == Size{1805, 1015},
        "an engine that rounds differently gets its feature in the frame");
    frames(40);
    Check(asks == 1 && makes == 1 && Logged(L"frame times ") && Logged(L"graphics memory 0 of 0 MB"), "and every frame time is in the log");
    pick(Mode::eCustom, 20, 43);
    Check(asks == 2 && makes == 2 && asked.size == Size{1651, 929} && made.size == asked.size && made.quality == kMaxPerf
        && Read().state == State::eApplied, "from then on its rounding is known");

    pick(Mode::eBalanced, 4);
    Check(asks == 3 && asked.size == kQhd && asked.quality == kBalanced && gUnreal.percent == 43.0f && makes == 2,
        "the one with room is made ahead as well");
    frames(1);
    Check(gUnreal.percent == 58.0f, "then the scale goes straight to the pick");
    frames(40);
    Check(makes == 3 && made.size == kQhd && Read().state == State::eApplied, "and the game follows");
    pick(Mode::ePerformance, 1);
    Check(gUnreal.percent == 50.0f && asks == 3, "a size within the room is there at once");
    frames(4);
    pick(Mode::eCustom, 1, 64);
    Check(gUnreal.percent == 64.0f && Logged(L"another pick came before the end"), "the next one too, and the log has the one before");
    frames(40);
    Check(asks == 3 && makes == 3, "without any new feature");

    Check(unseen == 0, "none of these takes the frames there were before it");
    pick(Mode::eCustom, 6, 70);
    Check(asks == 4 && makes == 3 && gUnreal.percent == 64.0f && unseen > 0, "calm.1: one that does learns from them first");
    frames(34);
    Check(unseen == 5, "for five frames");
    Check(asks == 4 && makes == 4 && made.size == Size{3072, 1728} && made.quality == kMaxQuality, "sizes up to 80 % share a feature too");
    pick(Mode::eCustom, 1, 78);
    Check(gUnreal.percent == 78.0f, "so the next of them is there at once");
    frames(10);
    pick(Mode::eBalanced, 40);
    Check(asks == 4 && makes == 4, "and so are the smaller ones");
    stand(5'000'000, false);
    Check(asks == 5 && asked.size == Size{2227, 1253} && !gKept, "stock.1: a pick that stands gets the one the game would have made, ahead");
    frames(12);
    Check(makes == 5 && unseen == 10 && made.size == Size{2227, 1253} && made.quality == kBalanced, "which learns, and is taken when it is there");
    stand(31'000'000, true);
    frames(12);
    Check(asks == 5 && makes == 5, "and nothing more after it");

    pick(Mode::eCustom, 5, 45);
    FakeParameters second;
    second.Set(NVSDK_NGX_Parameter_Width, 1728u);
    second.Set(NVSDK_NGX_Parameter_Height, 972u);
    second.Set(NVSDK_NGX_Parameter_OutWidth, 3840u);
    second.Set(NVSDK_NGX_Parameter_OutHeight, 2160u);
    second.Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(kMaxPerf));
    Check(asks == 6 && makes == 5 && gUnreal.percent == 45.0f && Share(Api::eD3D12, NVSDK_NGX_Feature_SuperSampling, &second) == handle
        && ReleaseShared(Api::eD3D12, handle), "the plug-in's own Create for that size gets the feature that was made ahead");
    pick(Mode::eCustom, 1, 52);
    Check(makes == 6 && made.size == Size{1728, 972} && asks == 6, "a pick that comes meanwhile leaves it to its frame");
    frames(40);
    Check(asks == 7 && makes == 7 && made.size == kQhd && Read().render == Size{1997, 1123}, "and is next");

    refuse = true;
    pick(Mode::eDlaa, 40);
    Check(asks == 8 && makes == 8 && made.size == k4K && gUnreal.percent == 100.0f, "one that cannot be made ahead is made in the frame");
    refuse = false;
    takesFrames = 1000;
    pick(Mode::eCustom, 100, 45);
    Check(asks == 9 && makes == 8 && gUnreal.percent == 100.0f, "a slow one is waited for");
    frames(40);
    Check(asks == 9 && makes == 9 && gUnreal.percent == 45.0f, "for two seconds");
    left = 0;
    takesFrames = 3;
    pick(Mode::ePerformance, 40);
    Check(asks == 10 && makes == 10 && made.size == kQhd && made.quality == kMaxPerf && !made.purge, "the next pick goes ahead again");

    // dlssquality.7: DLSS keeps the memory of every size until no feature is left.
    SetMemory(uint64_t(16000) << 20, uint64_t(15000) << 20);
    frameUs = 120'000;   // and the frames show it
    frames(70);
    Check(asks == 10 && makes == 11 && made.purge && made.size == kHd && made.quality == kMaxPerf
        && Logged(L"graphics memory in use 16000 of 15000 MB: full") && Logged(L"DLSS keeps that of 9 sizes"),
        "with the graphics memory full every feature goes, and one of the size in use is made");
    frames(100);
    Check(makes == 11 && !gKept, "once: what fills it now is not DLSS's");
    pick(Mode::eBalanced, 40);
    Check(asks == 11 && asked.size == Size{2227, 1253} && makes == 12 && !gKept, "and without room while it is full");
    SetMemory(uint64_t(9000) << 20, uint64_t(15000) << 20);
    frameUs = 16'000;
    pick(Mode::eGame, 20);
    Check(asks == 11 && makes == 12 && gUnreal.percent == 50.0f, "back at the game's own size nothing is needed");
    // dlssquality.8.
    pick(Mode::eCustom, 40, 60);
    Check(gUnreal.percent == 60.0f && !gKept, "soon after a full memory the engine's large buffers still go");
    gNow += 31'000'000;
    pick(Mode::ePerformance, 5);
    Check(gUnreal.percent == 50.0f && gKept, "half a minute later they are kept again");
    // dlssquality.9.
    frames(20);
    const unsigned before = makes;
    StartAnew();
    frames(2);
    Check(makes == before + 1 && made.purge && made.size == kHd, "a DLSS that stays slow starts anew, with memory to spare as well");
    frames(20);
    Check(makes == before + 1, "once");
}
}

// dlssquality.9: what stays slow after a full graphics memory.
namespace
{
// memorylimit.1: the limits Windows named in the logs of Subnautica 2 and Cyberpunk 2077, 23 Dec 2026.
void MemoryLimitCases()
{
    constexpr uint64_t kMegabyte = uint64_t(1) << 20, kSecond = 1'000'000;
    MemoryLimit limit;
    uint64_t now = kSecond;
    const auto read = [&](uint64_t used, uint64_t budget) { return limit.Read(used * kMegabyte, budget * kMegabyte, now += kSecond) / kMegabyte; };
    Check(read(6433, 15280) == 15280 && read(9792, 15280) == 15280, "a limit nobody has reached is what Windows names");
    Check(read(10726, 11734) == 11734 && read(10005, 15280) == 11734, "a short one stays when Windows names the high one again");
    Check(read(11600, 15280) == 11856, "with more in use than that a little is left");
    Check(read(15200, 15280) == 15280, "and never more than Windows names");
    Check(read(12100, 12672) == 12672 && read(10902, 15280) == 12672, "the last short one counts, a higher one too");
    now += MemoryLimit::kRememberUs;
    Check(read(10902, 15280) == 15280, "for ten minutes");
    Check(read(0, 0) == 0, "no limit stays none");
    limit = {};
    Check(read(10342, 11629) == 11629 && read(8714, 15280) == 11629, "a game that loads names the short one first");
    limit = {};
    Check(read(9000, 12876) == 12876 && read(9000, 13200) == 13200, "two that are close are no short one");

    Session(0);
    SetMemory(10'800 * kMegabyte, 11'734 * kMegabyte);
    Check(MemoryTight(), "less than a gigabyte is left");
    SetMemory(10'800 * kMegabyte, 15'280 * kMegabyte);
    Check(MemoryTight(), "and Windows' high limit does not make it more");
    SetMemory(10'000 * kMegabyte, 15'280 * kMegabyte);
    Check(!MemoryTight(), "a gigabyte less in use does");
    SetMemory(0, 0);
}

void SpillCases()
{
    using spill_watch::Action;
    using spill_watch::Second;
    spill_watch::Watch watch;
    for (int i = 0; i != 10; ++i) watch.Tick({30.0, 3.0, 12.0, false});
    Check(!watch.Watching() && watch.UsualDlss() > 2.9 && watch.UsualGeneration() < 12.1, "the usual times are learned");
    Check(watch.Tick({60.0, 7.0, 13.0, false}) == Action::eNone && watch.UsualDlss() > 4.0, "a larger size has another one");
    for (int i = 0; i != 20; ++i) watch.Tick({30.0, 3.0, 12.0, false});
    for (int i = 0; i != 5; ++i) Check(watch.Tick({300.0, 60.0, 200.0, true}) == Action::eNone, "nothing starts anew while the memory is full");
    Check(watch.Watching() && watch.Tick({120.0, 3.5, 90.0, false}) == Action::eNone, "one slow second is not enough");
    Check(watch.Tick({120.0, 3.5, 90.0, false}) == Action::eGeneration, "two are: frame generation starts anew");
    for (int i = 0; i != 9; ++i) Check(watch.Tick({120.0, 3.5, 90.0, false}) == Action::eNone, "then it gets time");
    Check(watch.Tick({120.0, 3.5, 90.0, false}) == Action::eGeneration, "and a second try");
    for (int i = 0; i != 12; ++i) watch.Tick({30.0, 3.0, 12.0, false});
    Check(watch.Tick({60.0, 45.0, 12.0, false}) == Action::eNone && watch.Tick({60.0, 45.0, 12.0, false}) == Action::eDlss, "DLSS the same way");
    for (int i = 0; i != 30; ++i) watch.Tick({30.0, 3.0, 12.0, false});
    Check(!watch.Watching() && watch.Tick({120.0, 60.0, 90.0, false}) == Action::eNone && watch.Tick({120.0, 60.0, 90.0, false}) == Action::eNone
        && watch.UsualGeneration() < 12.1, "half a minute later slow times are the game's own, and are not learned");
    // dlssquality.10: neither of them is slow, so it is what the engine renders into.
    spill_watch::Watch scene;
    for (int i = 0; i != 10; ++i) scene.Tick({32.0, 2.0, 7.5, false});
    scene.Tick({300.0, 5.0, 9.0, true});
    Check(scene.Tick({50.0, 2.0, 7.5, false}) == Action::eNone, "a little slower is a scene of its own");
    Check(scene.Tick({110.0, 2.0, 7.5, false}) == Action::eScene, "slow frames with quick DLSS: another size, at once");
    int tries = 1;
    for (int i = 0; i != 25; ++i) tries += scene.Tick({110.0, 2.0, 7.5, false}) == Action::eScene;
    Check(tries == 3, "three times at most");
    // orbitdlss.2: a full memory that the frames do not show.
    spill_watch::Pace pace;
    for (int i = 0; i != 200; ++i) pace.Frame(i < 40 ? 160.0 : 30.0 + i % 5);
    Check(!pace.Slow() && pace.Usual() < 36.0, "the usual time follows the game out of its loading screen");
    pace.Frame(1200.0);
    Check(!pace.Slow(), "one long frame is a hitch");
    pace.Frame(900.0);
    Check(pace.Slow(), "two are a full memory");
    pace.Frame(33.0);
    for (int i = 0; i != 5; ++i) pace.Frame(100.0);
    Check(!pace.Slow(), "half a second of slow ones is not");
    pace.Frame(100.0);
    Check(pace.Slow(), "more than that is");
    spill_watch::Watch fresh;
    fresh.Tick({100.0, 0.0, 0.0, true});
    fresh.Tick({120.0, 5.0, 20.0, false});
    Check(fresh.Tick({120.0, 5.0, 20.0, false}) == Action::eNone, "without a usual time only a very long one counts");
}
}

// dlssquality.8: from K to L at a size L would have to grow for: made ahead for it, while K goes on.
namespace
{
void SwitchingCases()
{
    gUnreal = {};
    Session(0);
    SetEngine(&kTestEngine);
    SetCostProbe([]() noexcept { return Model{false, false, 11}; });
    FakeParameters parameters = Runtime();
    auto* const handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0xA00);
    Remake made{}, asked{};
    unsigned makes = 0, asks = 0;
    bool switching = false;
    const auto frames = [&](unsigned count)
    {
        for (unsigned i = 0; i != count; ++i)
        {
            const Size size = gUnreal.Render();
            gNow += 16'000;
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, size.width);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, size.height);
            const Remake now = Evaluated(Api::eD3D12, handle, &parameters, true, switching);
            if (now.wanted) { made = now; ++makes; }
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
            if (TakePreparation(Api::eD3D12, handle, asked)) ++asks;
        }
    };
    frames(5);
    SetRequested(static_cast<uint32_t>(Mode::eCustom), 64);
    frames(10);
    Check(asks == 0 && makes == 0 && Read().render == Size{2458, 1382}, "K takes a larger size as it is");
    SetCostProbe([]() noexcept { return Model{true, false, 12}; });
    switching = true;
    frames(10);
    Check(asks == 1 && asked.size == kQhd && makes == 0, "for L a feature with room is made ahead, and K goes on meanwhile");
    Prepared(Api::eD3D12, handle, asked.size, asked.quality, true);
    frames(1);
    switching = false;
    frames(20);
    Check(asks == 1 && makes == 1 && made.size == kQhd && made.quality == kMaxQuality && !made.purge, "size and preset change in one frame");
}
}

// dlssquality.10: the dynamic mode.
namespace
{
// ms; pixels: at 66 %; dlss: made for two thirds of the output, 1.35 times that for four fifths, twice for all of it.
struct Load { double fixed = 0.0, pixels = 0.0, processor = 0.0, dlss = 0.0; };
struct Played { double percent = 0.0, multiplier = 0.0, reached = 0.0; unsigned changes = 0, made = 0; };

// A game of 60 seconds: three frames between a new size and its first frame, 4 % noise, a spike now and then, and with
// Dynamic MFG a multiplier that follows the frame rate. The averages are from the tenth second on. `known`: the card's load, read five
// times a second.
template <class Frame>
Played Play(double onScreen, uint32_t most, bool dynamicMfg, double cap, uint32_t low, uint32_t high, Frame&& load, uint32_t roomy = 100,
    bool known = false, bool few = false)
{
    dynamic_resolution::Controller controller;
    const double rendered = dynamic_resolution::RenderedFps(onScreen, most, !dynamicMfg);
    controller.Configure(rendered, dynamic_resolution::NormalizeRange(low, high), few, 0, dynamic_resolution::FpsAtHalf(rendered, most));
    controller.Start(roomy);
    uint32_t random = 1, multiplier = dynamicMfg ? 2 : most;
    const auto next = [&random] { random = random * 1664525u + 1013904223u; return double(random >> 8) / 16777216.0; };
    uint32_t sizes[3]{controller.Percent(), controller.Percent(), controller.Percent()};
    double time = 0.0, followed = 0.0, weight = 0.0, within = 0.0, read = 0.0, busy = 0.0, lasted = 0.0, since = 0.0;
    dynamic_resolution::LoadMeter meter;
    uint32_t last = controller.Percent();
    const auto stepOf = [](uint32_t percent) { return percent < 50 ? percent : dynamic_resolution::StepTop(percent); };
    uint32_t madeFor = stepOf(controller.Percent());
    Played played{};
    while (time < 60.0)
    {
        const uint32_t percent = sizes[0];
        const Load now = load(time);
        // DLSS is made for a larger step when a size needs it, and for a smaller one three seconds after; below 50 % for each.
        const uint32_t step = stepOf(percent);
        if (step != madeFor && (percent < 50 || madeFor < 50 || step > madeFor || time - within > 3.0)) { madeFor = step; ++played.made; }
        if (step == madeFor) within = time;
        const double dlss = now.dlss * (madeFor < 50 ? 0.42 + 0.435 * madeFor * madeFor / 2500.0 : madeFor == 66 ? 1.0 : madeFor == 80 ? 1.35 : 2.0);
        double ms = now.fixed + now.pixels * percent * percent / (66.0 * 66.0) + 1.4 * (multiplier - 1) + dlss, noise = 0.08;
        const double card = ms;
        if (ms < now.processor) ms = now.processor;
        if (cap > 0.0 && ms < cap) { ms = cap; noise = 0.02; }
        const double first = next(), second = next();
        double seen = ms * (1.0 + (first + second - 1.0) * noise);
        if (next() < 0.004) seen *= 2.5;
        if (percent != last) { last = percent; since = time + seen * 2.0 / 1000.0; }
        busy += card < ms ? card : ms;
        lasted += ms;
        if (time - read >= 0.2) { meter.Reading(busy / lasted, time); busy = lasted = 0.0; read = time; }
        const bool changed = controller.Frame(seen, false, now.dlss > 0.0 ? dynamic_resolution::StepTop(madeFor)
            : dynamic_resolution::kMostPercent, dlss, roomy, known ? meter.Mean(time, since) : dynamic_resolution::LoadMeter::Load{});
        played.changes += changed;
        if (changed && controller.Percent() == high && played.reached == 0.0 && time > 20.0) played.reached = time;
        sizes[0] = sizes[1];
        sizes[1] = sizes[2];
        sizes[2] = controller.Percent();
        time += seen / 1000.0;
        if (time > 10.0)
        {
            weight += seen;
            played.percent += seen * percent;
            played.multiplier += seen * multiplier;
        }
        if (dynamicMfg && time - followed > 0.5)
        {
            followed = time;
            const double wanted = onScreen * ms / 1000.0 - 0.05;
            multiplier = static_cast<uint32_t>(wanted) + (wanted > static_cast<uint32_t>(wanted) ? 1 : 0);
            multiplier = multiplier < 2 ? 2 : multiplier > most ? most : multiplier;
        }
    }
    played.percent /= weight;
    played.multiplier /= weight;
    return played;
}

void DynamicRuleCases()
{
    using namespace dynamic_resolution;
    Check(RenderedFps(120, 6) == 24.0 && RenderedFps(120, 4) == 30.0 && RenderedFps(240, 6) == 40.0 && RenderedFps(60, 1) == 60.0 && RenderedFps(20, 4) == 20.0
        && RenderedFps(0, 4) == 0.0, "with frame generation the game has to render the target over the highest multiplier, 24 at least");
    // static.1: a multiplier the player has fixed.
    Check(RenderedFps(120, 6, true) == 20.0 && RenderedFps(120, 5, true) == 24.0 && RenderedFps(120, 2, true) == 60.0 && RenderedFps(60, 6, true) == 20.0
        && RenderedFps(15, 2, true) == 15.0 && RenderedFps(60, 1, true) == 60.0, "one that is fixed goes by the target itself, 20 at least");
    const auto about = [](double value, double wanted) { return value > wanted - 0.001 && value < wanted + 0.001; };
    Check(about(FpsAtHalf(60, 1), 50) && about(FpsAtHalf(24, 6), 20) && about(FpsAtHalf(20, 6), 20) && about(FpsAtHalf(30, 4), 25) && about(FpsAtHalf(60, 2), 30)
        && about(FpsAtHalf(40, 3), 30) && about(FpsAtHalf(12, 6), 12), "with frame generation 30 are enough for half, and 20 are the least");
    Check(FixedMultiplier(3, 6, 0) == 3 && FixedMultiplier(8, 6, 3) == 6 && FixedMultiplier(0, 0, 3) == 3 && FixedMultiplier(8, 0, 0) == 2 && FixedMultiplier(0, 1, 0) == 2,
        "while it changes it is the one in the menu, or the one before");
    Check(Snap(30) == 30 && Snap(31) == 33 && Snap(35) == 33 && Snap(36) == 36 && Snap(48) == 50 && Snap(53) == 53 && Snap(56) == 58 && Snap(68) == 66
        && Snap(69) == 69 && Snap(98) == 100 && Snap(97) == 97 && StepTop(Snap(67)) == 66, "the sliders catch on the sizes of DLSS's own modes");
    Check(NormalizeRange(10, 120) == Range{30, 100} && NormalizeRange(80, 60) == Range{80, 80} && NormalizeRange(30, 40) == Range{30, 50},
        "the range starts at 30 %, ends at 50 or above, and is in order");
    Check(NextBelow(66, 30) == 42 && NextBelow(42, 30) == 36 && NextBelow(36, 30) == 30 && NextBelow(30, 30) == 0 && NextBelow(50, 45) == 45
        && NextBelow(50, 41) == 41 && NextBelow(50, 50) == 0 && NextAbove(30, 30) == 36 && NextAbove(42, 30) == 50 && NextAbove(33, 30) == 36,
        "a few fixed sizes below 50 %, the lowest of the range among them");
    Check(PassingPercent(45) == 39 && PassingPercent(58) == 52 && PassingPercent(54) == 50 && PassingPercent(51) == 45
        && PassingPercent(34) == 40 && PassingPercent(100) == 94, "the passing size keeps the feature there is where it can");
    Check(StepTop(50) == 66 && StepTop(66) == 66 && StepTop(67) == 80 && StepTop(80) == 80 && StepTop(81) == 100,
        "DLSS is made for two thirds, four fifths or all of the output");
    const auto steady = [](double fixed, double pixels, double processor = 0.0, double dlss = 0.0)
    { return [=](double) { return Load{fixed, pixels, processor, dlss}; }; };
    Played played = Play(60, 1, false, 0, 50, 66, steady(6, 14));
    Check(played.percent > 56.0 && played.percent < 58.6 && played.changes < 40, "60 frames a second at the size that holds them, 57.6 %");
    played = Play(60, 1, false, 0, 50, 66, steady(5, 8));
    Check(played.percent > 65.99 && !played.changes, "with room to spare it stays at the top");
    Check(Play(60, 1, false, 0, 50, 66, steady(12, 20)).percent < 50.5, "out of reach it does what it can");
    Check(Play(60, 1, false, 0, 50, 66, steady(5, 8, 20)).percent > 64.0, "where the processor is the limit the size goes back up");
    Check(Play(60, 1, false, 1000.0 / 60.0, 50, 66, [](double time) { return Load{5, time < 15 ? 14.0 : 6.0, 0}; }).percent > 62.0,
        "V-Sync hides the room, and small steps find it");
    played = Play(120, 6, true, 0, 50, 66, steady(8, 16));
    Check(played.percent > 65.99 && !played.changes && played.multiplier > 3.5, "Dynamic MFG reaches the target alone: the picture keeps its size");
    played = Play(240, 6, true, 0, 50, 66, steady(8, 16));
    Check(played.percent < 54.0 && played.multiplier > 5.9, "at its highest multiplier the resolution helps");
    played = Play(120, 6, true, 0, 50, 66, steady(12, 28));
    Check(played.percent > 59.0 && played.percent < 62.5 && played.multiplier > 4.8 && played.multiplier < 5.3, "and so it does below 24 rendered frames, after more generated ones");
    played = Play(60, 1, false, 0, 55, 80, steady(5, 11));
    Check(played.percent > 66.0 && played.percent < 70.0, "another range, the same rules");

    // dlssquality.11: DLSS with presets L and M costs what it was made for.
    played = Play(120, 6, true, 0, 50, 100, steady(8, 24, 0, 3.4));
    Check(played.percent > 65.0 && played.percent < 66.5 && played.made <= 4, "a range up to 100 % keeps what one up to 66 % has");
    played = Play(60, 1, false, 0, 50, 100, steady(3, 13, 0, 3.4));
    Check(played.percent > 57.0 && played.percent < 59.5 && played.made == 0, "also below that");
    played = Play(60, 1, false, 0, 50, 100, steady(3, 7, 0, 3.4));
    Check(played.percent > 73.0 && played.percent < 77.0 && played.made == 1, "DLSS's next step is taken when there is time for it");
    played = Play(60, 1, false, 0, 50, 100, steady(2, 3, 0, 3.4));
    Check(played.percent > 99.0 && played.made == 2, "and the last one");
    played = Play(60, 1, false, 0, 50, 100, steady(3, 6, 20, 3.4));
    Check(played.percent > 64.0 && played.made == 0, "but not where the processor is the limit");

    // orbitdlss.2: down to 30 %.
    played = Play(60, 1, false, 0, 30, 66, steady(4, 12, 0, 3.4));
    Check(played.percent > 55.0 && played.percent < 59.0 && played.made == 0, "a lower floor changes nothing where it is not needed");
    played = Play(60, 1, false, 0, 30, 66, steady(5.5, 13.8, 0, 3.4));
    Check(played.percent < 50.5 && played.percent > 49.5, "a frame rate just short of the target is no reason to go below 50 %");
    played = Play(120, 6, true, 0, 30, 66, steady(10, 62, 0, 3.4), 50);
    Check(played.percent > 41.9 && played.percent < 42.1 && played.multiplier > 5.9 && played.made == 1, "20 frames at 42 %, six shown for each");
    played = Play(120, 6, true, 0, 30, 66, steady(16, 150, 0, 3.4), 50);
    Check(played.percent < 30.1 && played.made == 1, "far too heavy: straight to the floor");
    played = Play(120, 6, true, 0, 30, 66, steady(6, 14, 40, 3.4));
    Check(played.percent > 60.0 && played.made == 0, "never because of the processor");
    played = Play(120, 6, true, 0, 30, 66, steady(8, 18, 0, 3.8), 50);
    Check(played.percent > 49.9 && played.percent < 50.1 && !played.changes, "no larger than there is memory for");
    played = Play(120, 6, true, 0, 30, 66, [](double time) { return static_cast<int>(time / 12.0) % 2 ? Load{6, 20, 0, 3.4} : Load{12, 72, 0, 3.4}; }, 50);
    Check(played.percent > 36.0 && played.percent < 46.0 && played.made <= 12, "down in the heavy parts, up again in the light ones");

    // orbitdlss.3: few sizes, for an engine where a change costs a long frame, while the card's load is not known.
    Check(NextBelow(66, 30, 66, true) == 58 && NextBelow(58, 30, 66, true) == 50 && NextBelow(50, 30, 66, true) == 42 && NextAbove(50, 30, 66, true) == 58
        && NextAbove(66, 30, 66, true) == 0 && NextAbove(66, 30, 100, true) == 80 && NextAbove(58, 30, 70, true) == 66 && NextAbove(66, 30, 68, true) == 68,
        "the few sizes of the whole range, both its ends among them");

    // reactive.1: with the card's load known there is nothing to try out, and the size that fits is gone to at once.
    LoadMeter meter;
    Check(meter.Mean(1.0, 0.0).seconds < 0.0, "no reading, nothing known");
    for (int n = 1; n <= 5; ++n) meter.Reading(n * 0.1, n * 0.2);
    const auto all = meter.Mean(1.0, 0.9), after = meter.Mean(1.0, 0.3);
    Check(all.seconds == 0.0 && all.mean > 0.299 && all.mean < 0.301 && all.last == 0.5, "the last second's, and the newest");
    Check(after.seconds == 0.4 && after.mean > 0.449 && after.mean < 0.451, "after a change its own two newest");
    const auto free = [&](double onScreen, double cap, uint32_t low, uint32_t high, auto&& load, uint32_t roomy = 100, bool few = false)
    { return Play(onScreen, 1, false, cap, low, high, load, roomy, true, few); };
    const auto generated = [&](double cap, auto&& load, uint32_t roomy) { return Play(120, 6, true, cap, 30, 66, load, roomy, true); };
    played = free(60, 0, 50, 66, steady(6, 14));
    Check(played.percent > 55.0 && played.percent < 58.6 && played.changes <= 14, "it finds its size and stays about there");
    played = generated(0, steady(6, 14, 40, 3.4), 100);
    Check(played.percent > 65.9 && !played.changes, "the processor's limit is seen at once");
    played = generated(1000.0 / 20.0, steady(12, 72, 0, 3.4), 50);
    Check(played.percent > 35.9 && played.percent < 36.1 && played.changes <= 3, "a cap does not make it try the next size again and again");
    Check(free(60, 0, 50, 66, steady(12, 20)).percent < 50.5, "out of reach it does what it can");
    Check(free(60, 0, 30, 66, steady(5.5, 13.8, 0, 3.4)).percent > 49.5, "and just short of the target it does not go below 50 %");
    Check(generated(0, steady(16, 150, 0, 3.4), 50).percent < 30.1, "far too heavy: straight to the floor");
    played = free(60, 0, 50, 100, steady(3, 7, 0, 3.4));
    Check(played.percent > 70.0 && played.percent < 77.0 && played.made <= 3, "DLSS's next step is taken when there is time for it");
    Check(free(60, 0, 50, 100, steady(2, 3, 0, 3.4)).percent > 97.0, "and the last one");
    const auto lighter = [](double time) { return time < 20.0 ? Load{6, 20} : Load{3, 8}; };
    const double quick = free(60, 0, 50, 66, lighter).reached, slow = Play(60, 1, false, 0, 50, 66, lighter).reached;
    Check(quick > 20.0 && quick < 21.0 && slow > quick + 2.0, "all the way up again within a second");
    const auto comes = [](double time) { return static_cast<int>(time / 6.0) % 2 ? Load{6, 20} : Load{4, 9}; };
    played = free(60, 0, 50, 66, comes);
    Check(played.percent > 56.5 && played.percent > Play(60, 1, false, 0, 50, 66, comes).percent, "a sharper picture where scenes come and go");
    played = generated(0, [](double time) { return static_cast<int>(time / 12.0) % 2 ? Load{6, 20, 0, 3.4} : Load{12, 72, 0, 3.4}; }, 50);
    Check(played.percent > 40.0 && played.percent < 47.0 && played.changes <= 16, "also below half: down in the heavy parts, up again in the light ones");
    // A full graphics memory: the size does nothing, and the card is busy all the same.
    played = generated(0, steady(52, 0.5, 0, 3.4), 50);
    Check(played.percent > 48.0 && played.changes <= 12, "a lower size that gains nothing is given up again");
    // weight.1: The Witcher 3 on 26 Dec 2026, 36.6 ms at 50 % with six frames shown for each: 160 a second for a target of 120.
    for (const bool known : {false, true})
    {
        played = Play(120, 6, true, 0, 30, 66, steady(17, 17, 0, 3.7), 50, known);
        Check(played.percent > 49.9 && played.percent < 50.1 && !played.changes && played.multiplier > 4.5, "the multiplier goes up, and the size stays at half");
    }
    // static.1: the same scene with the multiplier fixed: 6x leaves room, and 2x and 3x never get to 120, whatever the size.
    played = Play(120, 6, false, 0, 30, 66, steady(17, 17, 0, 3.7), 100, true);
    Check(played.percent > 65.9 && !played.changes, "at 6x the size goes up as far as the target allows");
    for (const uint32_t multiplier : {2u, 3u, 4u, 5u, 6u})
        for (const bool known : {false, true})
        {
            played = Play(120, multiplier, false, 0, 30, 66, steady(17, 17, 0, 3.7), 50, known);
            Check(played.percent > 49.9 && played.percent < 50.1 && !played.changes, "with any it stays at half, with 30 rendered frames there");
        }
    Check(Play(120, 2, false, 0, 30, 66, steady(20, 130, 0, 3.7), 50, true).percent < 31.0, "and a scene that is far too heavy still goes down");
    // worth.1: The Witcher 3, 26 Dec 2026: its own drawing took 14 ms longer, and half the pixels gave a frame of 53 ms for one of 57.
    for (const bool known : {false, true})
    {
        played = Play(120, 6, true, 0, 30, 66, [](double time) { return Load{static_cast<int>(time * 1.3) % 3 ? 41.0 : 44.0, 13, 0, 3.6}; }, 50, known);
        Check(played.percent > 48.5 && played.changes <= 6, "a size below half has to be worth it");
    }
    // again.1: slow for other reasons than the size, and not evenly.
    played = generated(0, [](double time) { return Load{static_cast<int>(time / 1.7) % 2 ? 60.0 : 48.0, 0.5, 0, 3.7}; }, 50);
    Check(played.percent > 48.0 && played.changes <= 8, "nor does noise keep it at a size that gains nothing");
    played = generated(0, [](double time) { return time > 15.0 && time < 19.0 ? Load{60, 17, 0, 3.7} : Load{17, 17, 0, 3.7}; }, 50);
    Check(played.percent > 48.5 && played.changes <= 2, "four slow seconds do not keep it below half");
    for (const double seconds : {3.0, 7.0})
    {
        // The memory is full for a moment, as after every change of Ray Reconstruction's size.
        Controller squeezed;
        squeezed.Configure(RenderedFps(120, 6), {30, 66});
        squeezed.Start(50);
        bool stays = true;
        for (double time = 0.0; time < 20.0;)
        {
            const bool full = time > 5.0 && time < 5.0 + seconds;
            const double ms = full ? 100.0 : 36.6;
            squeezed.Frame(ms, full, kMostPercent, 3.7, 50, {1.0, 0.4, 1.0}, false, Shows::eAll);
            time += ms / 1000.0;
            stays &= squeezed.Percent() == 50;
        }
        Check(stays, "frames with the memory full say nothing about the size");
    }
    // room.1: The Witcher 3 with the memory full, 26 Dec 2026: 73 ms at 50 %, 72 at 30. Not at once, Windows moves things for a while.
    {
        Controller stuck;
        stuck.Configure(30.0, {30, 66});
        stuck.Start(50);
        double below = 0.0, back = 0.0;
        bool went = false;
        for (double time = 0.0; time < 12.0 && back <= 0.0;)
        {
            const bool low = stuck.Percent() < 50;
            const double ms = low ? (below < 1.0 ? 127.0 : 72.0) : 73.5;
            stuck.Frame(ms, went, kMostPercent, 2.0, 50, {1.0, 0.4, 1.0}, false, Shows::eAll);
            time += ms / 1000.0;
            if (low) below += ms / 1000.0;
            went |= stuck.Percent() < 50;
            if (went && stuck.Percent() == 50) back = time;
        }
        Check(went && back > 0.0 && below > 2.9 && below < 4.5, "a size that gains nothing is given up with the memory full as well, after some seconds");
        const double until = 3.5;
        bool stays = true;
        for (double time = 0.0; time < until; time += 0.0735) { stuck.Frame(73.5, true, kMostPercent, 2.0, 50, {1.0, 0.4, 1.0}, false, Shows::eAll); stays &= stuck.Percent() == 50; }
        Check(stays, "and is not tried again at once");
    }
    // memory.1: more in use than there is memory, and another DLSS has to take the place of the one there: 1.5 s for nothing (Cyberpunk 2077, 27 Dec 2026).
    for (const bool known : {true, false})
    {
        Controller full;
        full.Configure(24.0, {30, 66}, true, 0, 20.0);
        full.Start(50);
        const auto lowers = [&](bool stuck)
        {
            bool below = false;
            for (unsigned n = 0; n != 200; ++n)
            {
                full.Frame(65.0, false, 50, 0.001, 50, known ? LoadMeter::Load{1.0, 0.4, 1.0} : LoadMeter::Load{}, true, Shows::eAll, stuck);
                below |= full.Percent() < 50;
            }
            return below;
        };
        Check(!lowers(true) && lowers(false), "it stays at half as long as another DLSS costs a long frame");
    }
    {
        Controller gives;
        gives.Configure(60.0, {30, 100}, true);
        gives.Start();
        const uint32_t before = gives.Percent();
        Check(before == 66 && !gives.MakeRoom(66) && gives.MakeRoom(63) && gives.Percent() == 62, "it gives memory back by as much as that takes");
        gives.CallOff(50);
        Check(gives.Percent() == 50 && !gives.MakeRoom(40) && gives.Percent() == 50, "a size is called off, and it gives nothing below half");
    }
    // Where a change costs a frame: every other size, and up by four points at least.
    played = free(60, 0, 30, 100, steady(6, 14), 100, true);
    Check(played.percent > 52.0 && played.percent < 58.1 && played.changes <= 8, "the size that fits with fewer changes");
    played = free(60, 0, 30, 100, comes, 100, true);
    Check(played.percent > 58.0 && played.changes <= 30, "and with the scene");
    Controller direct;
    const auto frames = [&](unsigned count, double fixed, double pixels)
    {
        for (unsigned n = 0; n != count; ++n)
        {
            const double part = direct.Percent() * direct.Percent() / 10000.0;
            direct.Frame(fixed + pixels * part, false, kMostPercent, 0.0, kMostPercent, {1.0, 0.0, 1.0});
        }
    };
    // God of War's costs, and the targets of 24 Dec 2026.
    direct.Configure(60.0, {30, 100}, true);
    direct.Start(36);
    Check(direct.Percent() == 36, "from 36 % on");
    frames(260, 4.9, 17.7);
    Check(direct.Percent() >= 74 && direct.Percent() <= 82, "60 frames a second: up to the size that fits within three seconds");
    direct.Configure(288.0, {30, 100}, true);
    frames(400, 4.9, 17.7);
    Check(direct.Percent() == 30, "288: down to the lowest, after some seconds at half");
    direct.Configure(120.0, {30, 100}, true);
    frames(600, 4.9, 17.7);
    Check(direct.Percent() == 50, "120: half does, a little short of it, and no wait of half a minute");
    // One size below half, half the card's time to spare, and DLSS's own time not known.
    Controller lowest;
    lowest.Configure(60.0, {30, 66}, false, 33);
    lowest.Start(33);
    Check(lowest.Percent() == 33, "from the lowest on");
    for (unsigned n = 0; n != 200; ++n) lowest.Frame(16.0, false, 66, 0.0, kMostPercent, {0.5, 0.4, 0.5});
    Check(lowest.Percent() == 66, "it does not stay there with time to spare");

    // calm.1, rrover.1: where a change shows in the picture there are fewer, and larger ones.
    const auto moves = [&](Shows shows, uint32_t apart, uint32_t least)
    {
        Controller calm;
        calm.Configure(60.0, {50, 100});
        calm.Start();
        unsigned since = 0, soonest = 1000, count = 0;
        bool slight = false;
        for (unsigned n = 0; n != 3600; ++n)
        {
            const uint32_t from = calm.Percent();
            const double part = from * from / 10000.0, ms = 5.0 + (24.0 + 8.0 * std::sin(n / 90.0)) * part;
            ++since;
            if (!calm.Frame(ms, false, kMostPercent, 0.0, kMostPercent, {1.0, 0.0, 1.0}, false, shows)) continue;
            if (count++) soonest = since < soonest ? since : soonest;
            since = 0;
            slight |= calm.Percent() > from && calm.Percent() < from + least && calm.Percent() < 100;
        }
        return soonest >= apart && !slight ? count : 0u;
    };
    const unsigned some = moves(Shows::eSome, 12, 4), anew = moves(Shows::eAll, 45, 8);
    Check(some > 10 && some < 90, "L and M: twelve frames at least between two changes, and none up by a point or two");
    Check(anew > 5 && anew < 45, "Ray Reconstruction: forty-five, and none up by less than eight points");
    // An engine with one size below half.
    Check(NextBelow(50, 33, 66, false, true) == 33 && NextAbove(33, 33, 66, false, true) == 50 && !NextBelow(33, 33, 66, false, true) && NextBelow(60, 33, 66, false, true) == 33
        && !NextBelow(50, 50, 66, false, true), "one size below half, and nothing between");
    Controller deep;
    deep.Configure(30.0, {30, 66}, false, 33);
    Check(deep.Limits() == Range{33, 66}, "the lowest there is");
    deep.Configure(30.0, {40, 66}, false, 33);
    Check(deep.Limits() == Range{50, 66}, "or half, when that is below what was asked for");
}

// Through the production code, in an Unreal game.
void DynamicCases()
{
    gUnreal = {};
    Session(0);
    SetEngine(&kTestEngine);
    FakeParameters parameters = Runtime();
    auto* const handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0xB00);
    Remake made{}, asked{};
    unsigned makes = 0, asks = 0, left = 0;
    double pixels = 14.0, slow = 0.0;   // slow: for how long the frames show a full memory
    Size size = gUnreal.Render();
    const auto run = [&](double seconds)
    {
        for (double time = 0.0; time < seconds;)
        {
            const double ms = (6.0 + pixels * size.width * size.width / (2534.0 * 2534.0)) * (slow > 0.0 ? 12.0 : 1.0);
            slow -= ms / 1000.0;
            time += ms / 1000.0;
            gNow += static_cast<uint64_t>(ms * 1000.0);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, size.width);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, size.height);
            const Remake now = Evaluated(Api::eD3D12, handle, &parameters, true);
            if (now.wanted) { made = now; ++makes; }
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
            if (left && --left == 0) Prepared(Api::eD3D12, handle, asked.size, asked.quality, true);
            if (TakePreparation(Api::eD3D12, handle, asked)) { ++asks; left = 3; }
            size = gUnreal.Render();
        }
    };
    run(0.2);
    SetDynamic(60.0, 50, 66);
    SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
    run(0.3);
    Check(gUnreal.percent == 66.0f && asks == 1 && asked.size == kQhd && makes == 1 && made.size == kQhd && gKept && Read().dynamicPercent == 66,
        "it starts at the top, with one feature for the whole range");
    run(20.0);
    Check(gUnreal.percent >= 55.0f && gUnreal.percent <= 60.0f && asks == 1 && makes == 1 && !Logged(L"while DLSS ran")
        && Logged(L"DLSS quality: dynamic 66 -> "), "then holds the frame rate, without another feature");
    pixels = 5.0;
    run(12.0);
    Check(gUnreal.percent == 66.0f && asks == 1 && makes == 1 && Read().state == State::eApplied, "and is back at the top when there is room");
    SetMemory(uint64_t(16000) << 20, uint64_t(15000) << 20);
    slow = 2.5;
    run(3.0);
    Check(gUnreal.percent == 50.0f && made.purge && made.size == kHd, "a full graphics memory takes it to the bottom");
    SetMemory(uint64_t(9000) << 20, uint64_t(15000) << 20);
    run(4.0);
    Check(gUnreal.percent == 50.0f, "where it stays for a moment");
    run(12.0);
    Check(gUnreal.percent == 60.0f && made.size == kQhd && !made.purge && asks == 2, "before it goes up again, below the size that filled it");
    run(20.0);
    Check(gUnreal.percent == 66.0f && asks == 2, "and half a minute later all the way");

    // After a full memory: another size for a second.
    SetRequested(static_cast<uint32_t>(Mode::eCustom), 60);
    run(1.0);
    Check(gUnreal.percent == 60.0f && Read().dynamicPercent == 0, "a fixed pick ends it");
    PassSize();
    run(0.2);
    Check(gUnreal.percent == 54.0f && Logged(L"54 % for a second"), "the passing size");
    run(1.3);
    Check(gUnreal.percent == 60.0f, "and back");
    PassSize();
    run(0.2);
    SetRequested(static_cast<uint32_t>(Mode::ePerformance), 0);
    run(0.2);
    Check(gUnreal.percent == 50.0f, "a new pick does not wait for it");
    SetRequested(0, 0);
    run(0.3);
    PassSize();
    run(0.3);
    Check(gUnreal.percent == 50.0f && Read().state == State::eNone, "and the game's own size is left alone");
}

// dlssquality.11: a range over all three steps of DLSS, through the production code.
void DynamicStepCases()
{
    const Size fourFifths{3072, 1728};
    Check(StepSize({2534, 1426}, k4K) == kQhd && StepSize({2573, 1448}, k4K) == fourFifths && StepSize(fourFifths, k4K) == fourFifths
        && StepSize({3226, 1815}, k4K) == k4K && StepSize({1690, 951}, k4K) == Size{1690, 951}, "the size DLSS is made for in the dynamic mode");
    gUnreal = {};
    Session(0);
    SetEngine(&kTestEngine);
    FakeParameters parameters = Runtime();
    auto* const handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0xC00);
    Remake made{}, asked{};
    unsigned asks = 0, left = 0;
    double pixels = 12.0, dlss = 3.0;
    Size size = gUnreal.Render();
    const auto run = [&](double seconds)
    {
        for (double time = 0.0; time < seconds;)
        {
            const double cost = dlss * made.size.width * made.size.width / (2560.0 * 2560.0);
            const double ms = 4.0 + pixels * size.width * size.width / (2534.0 * 2534.0) + cost;
            time += ms / 1000.0;
            gNow += static_cast<uint64_t>(ms * 1000.0);
            SetDlssTime(cost);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, size.width);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, size.height);
            if (const Remake now = Evaluated(Api::eD3D12, handle, &parameters, true); now.wanted) made = now;
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
            if (left && --left == 0) Prepared(Api::eD3D12, handle, asked.size, asked.quality, true);
            if (TakePreparation(Api::eD3D12, handle, asked)) { ++asks; left = 3; }
            size = gUnreal.Render();
        }
    };
    SetDynamic(60.0, 50, 100);
    SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
    run(20.0);
    Check(gUnreal.percent >= 50.0f && gUnreal.percent < 66.0f && asks == 1 && made.size == kQhd, "a high limit costs nothing while the size is below it");
    pixels = 4.0;
    run(20.0);
    Check(gUnreal.percent == 80.0f && asks == 2 && made.size == fourFifths, "with room DLSS is made for the next step, and not for the last one");
    pixels = 12.0;
    run(10.0);
    Check(gUnreal.percent >= 50.0f && gUnreal.percent < 66.0f && asks == 3 && made.size == kQhd && !made.purge, "it goes back soon after the size does");
    pixels = dlss = 1.0;
    run(70.0);
    Check(gUnreal.percent == 100.0f && asks == 5 && made.size == k4K && Read().state == State::eApplied, "and all the way up when there is time for all of it");
}

// orbitdlss.1: Cyberpunk 2077's two functions, as code with other offsets than the game's.
struct RedCode
{
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0x3000, 0xCC);
    void Put(size_t at, std::initializer_list<int> code) { for (const int value : code) bytes[at++] = static_cast<uint8_t>(value); }
    void Number(size_t at, uint32_t value) { std::memcpy(&bytes[at], &value, sizeof(value)); }
    void Accessor(size_t at)
    {
        Put(at, {0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x41, 0xC7, 0, 0, 0, 0x80, 0x3F, 0x49, 0x8B, 0xF8, 0xC7, 2, 0, 0, 0x80,
            0x3F, 0x48, 0x8B, 0xF2, 0x48, 0x8B, 0x81, 0, 0, 0, 0, 0x48, 0x8B, 0xE9, 0x48, 0x85, 0xC0, 0x74, 0x7C});
        Number(at + 30, 0x4650);
        const uint32_t flags[5]{0x3E1, 0x441, 0x442, 0x431, 0x3E0};
        for (size_t i = 0; i != 5; ++i)
        {
            Put(at + 42 + 9 * i, {0x80, 0xB8, 0, 0, 0, 0, 0, i == 4 ? 0x75 : 0x74, 0x36});
            Number(at + 44 + 9 * i, flags[i]);
        }
        Put(at + 87, {0xF3, 0x0F, 0x10, 0x88, 0, 0, 0, 0, 0x0F, 0x57, 0xC0, 0x0F, 0x2F, 0xC8, 0x77, 0x2E, 0xEB, 0x24});
        Number(at + 91, 0x3F8);
    }
    void Sizes(size_t at, uint32_t renderer)
    {
        Put(at, {0x48, 0x8B, 0xC4, 0x55, 0x53, 0x57, 0x48, 0x8D, 0x68, 0xA1, 0x48, 0x81, 0xEC, 0xE0, 0, 0, 0, 0x80, 0xB9, 0xA8, 0, 0, 0, 0,
            0x49, 0x8B, 0xD8, 0x48, 0x8B, 0xF9, 0x0F, 0x85, 0x30, 8, 0, 0, 0x48, 0x89, 0x70, 0x10, 0x8B, 0x72, 0x0C, 0x2B, 0x72, 4, 0x4C,
            0x89, 0x70, 0xD0, 0x45, 0x33, 0xF6, 0x4C, 0x89, 0x78, 0xC8, 0x4C, 0x8D, 0x79, 4, 0x8B, 0x42, 8, 0x2B, 2, 0x48, 0x8D, 0x55, 0x8F,
            0x89, 0x41, 0x20, 0x41, 0x8B, 7, 0x89, 0x41, 0x0C, 0x8B, 1, 0x89, 0x41, 8, 0x89, 0x71, 0x24, 0x48, 0x8B, 0x0D});
        Number(at + 90, static_cast<uint32_t>(renderer - (at + 94)));
        const size_t route = at + 0x69E, call = route + 14 + 0x2F;
        Put(route, {0x8B, 0x83, 0xB0, 0x25, 0, 0, 0x48, 0xA9, 0xC0, 0x77, 0, 8, 0x75, 0x2F});
        Put(call, {0x48, 0x8B, 0x0D, 0, 0, 0, 0, 0x4C, 0x8D, 0x45, 0x7F, 0x4C, 0x89, 0xA4, 0x24, 0xD8, 0, 0, 0, 0x48, 0x8D, 0x55, 0x67, 0x4C,
            0x89, 0xAC, 0x24, 0xD0, 0, 0, 0, 0x48, 0x8B, 1, 0xFF, 0x90, 0xB8, 4, 0, 0, 0x8B, 0x4F, 0x20, 0x41, 0xB8, 1, 0, 0, 0, 0x44, 0x8B,
            0x67, 0x24});
        Number(call + 3, static_cast<uint32_t>(renderer - (call + 7)));
        Put(call + 0x6D, {0x89, 0x57, 0x14, 0x44, 0x8B, 0xF2, 0xF3, 0x0F, 0x58, 5, 2, 0xB1, 0x59, 1, 0x89, 0x57, 0x10, 0x89, 0x17});
        Put(call + 0x95, {0x45, 0x89, 0x1F, 0x45, 0x8B, 0xC3, 0x44, 0x89, 0x5F, 0x1C, 0x44, 0x8B, 0xFA, 0x44, 0x89, 0x5F, 0x18});
    }
    bool Find(red_scale_policy::Layout& layout) const
    { return red_scale_policy::Find({bytes.data(), bytes.size()}, 0x100, bytes.size(), layout); }
};

void RedCodeCases()
{
    red_scale_policy::Layout layout{};
    RedCode code;
    code.Sizes(0x400, 0x2FF0);
    Check(!code.Find(layout), "one of the two functions is not enough");
    code.Accessor(0x1800);
    Check(code.Find(layout) && layout.sizes == 0x400 && layout.accessor == 0x1800 && layout.renderer == 0x2FF0 && layout.slot == 0x4B8
        && layout.dlss == 0x4650 && layout.on == 0x3E1 && layout.ready[0] == 0x441 && layout.ready[1] == 0x442 && layout.ready[2] == 0x431
        && layout.dlaa == 0x3E0 && layout.scale == 0x3F8 && layout.fixed == 0xA8 && layout.flags == 0x25B0 && layout.scaled == 0x80077C0,
        "both, with every offset from their own code");
    RedCode twice = code;
    twice.Accessor(0x2000);
    Check(!twice.Find(layout), "two of one: hands off");
    RedCode other = code;
    other.bytes[0x400 + 72] = 0x28;   // the output's width somewhere else
    Check(!other.Find(layout), "sizes in another order: hands off");
    other = code;
    other.Number(0x400 + 0x69E + 14 + 0x2F + 3, 0x100);
    Check(!other.Find(layout), "another renderer in the second half: hands off");
}

// And its renderer, as far as the route looks at it.
struct RedGame
{
    alignas(8) uint8_t dlss[0x500]{};
    alignas(8) uint8_t renderer[0x100]{};
    uint8_t* cell = renderer;
    red_scale_policy::Layout layout{};
    float& Scale() { return *reinterpret_cast<float*>(dlss + layout.scale); }
};
RedGame* gRed = nullptr;
struct RedView { red_scale_policy::Sizes sizes{}; uint8_t fixed = 0; uint32_t flags = 0x80; };
void __fastcall RedCompute(void* target, const void*, const void* source)
{
    auto& sizes = *static_cast<red_scale_policy::Sizes*>(target);
    const auto& view = *static_cast<const RedView*>(source);
    if (view.fixed) return;
    sizes.lastWidth = sizes.width;
    sizes.lastHeight = sizes.height;
    sizes.outputWidth = 3840;
    sizes.outputHeight = 2160;
    const float scale = !(view.flags & 0x80) || gRed->dlss[gRed->layout.dlaa] ? 1.0f : gRed->Scale();
    sizes.width = sizes.mostWidth = sizes.leastWidth = static_cast<uint32_t>(3840.0f * scale + 0.5f);
    sizes.height = sizes.mostHeight = sizes.leastHeight = static_cast<uint32_t>(2160.0f * scale + 0.5f);
}

void RedScaleCases()
{
    using namespace red_scale_policy;
    Check(Drawn(k4K, 66.0f) == Size{2534, 1426} && Drawn(k4K, 57.0f) == Size{2188, 1230} && Drawn(k4K, 200.0f / 3.0f) == kQhd,
        "sizes as the engine rounds them, with an even width");

    RedGame game;
    gRed = &game;
    game.layout.renderer = static_cast<uint32_t>(offsetof(RedGame, cell));
    game.layout.dlss = 0x40;
    game.layout.on = 0x3E1;
    game.layout.ready[0] = 0x441;
    game.layout.ready[1] = 0x442;
    game.layout.ready[2] = 0x431;
    game.layout.dlaa = 0x3E0;
    game.layout.scale = 0x3F8;
    game.layout.fixed = static_cast<uint32_t>(offsetof(RedView, fixed));
    game.layout.flags = static_cast<uint32_t>(offsetof(RedView, flags));
    game.layout.scaled = 0x80;
    uint8_t* const object = game.dlss;
    std::memcpy(game.renderer + game.layout.dlss, &object, sizeof(object));
    for (const uint32_t flag : {game.layout.on, game.layout.ready[0], game.layout.ready[1], game.layout.ready[2]}) game.dlss[flag] = 1;
    game.Scale() = 0.5f;
    red_scale::testing::Attach(game.layout, reinterpret_cast<uintptr_t>(&game), &RedCompute);
    const EngineScale& engine = red_scale::Engine();
    RedView view, shadow;
    shadow.flags = 0;
    const auto frame = [&](RedView& which) { red_scale::testing::Call(&which.sizes, nullptr, &which); };
    const auto is = [](const RedView& which, Size drawn, Size most)
    { return Size{which.sizes.width, which.sizes.height} == drawn && Size{which.sizes.mostWidth, which.sizes.mostHeight} == most; };
    float percent = 0.0f;
    Check(!engine.read(percent), "nothing is known before the first view");
    frame(view);
    Check(engine.read(percent) && percent == 50.0f && is(view, kHd, kHd) && game.Scale() == 0.5f, "the game's own size is left alone");
    Check(engine.room() == 50.0f && !engine.exchange(58.0f, 66.0f) && engine.exchange(50.0f, 66.0f), "a pick replaces the size that is there only");
    frame(view);
    Check(is(view, {2534, 1426}, {2534, 1426}) && engine.room() == 66.0f, "a larger one gets the buffers it needs");
    engine.setRoom(200.0f / 3.0f);
    frame(view);
    Check(engine.read(percent) && percent == 66.0f && is(view, {2534, 1426}, kQhd) && view.sizes.leastWidth == 1920,
        "or is drawn into some with room for the step");
    Check(engine.exchange(66.0f, 57.0f), "the next one");
    frame(view);
    Check(is(view, {2188, 1230}, kQhd) && view.sizes.lastWidth == 2534 && view.sizes.lastHeight == 1426, "keeps the buffers, and last frame's size is known");
    frame(shadow);
    Check(is(shadow, k4K, k4K), "a view that is not scaled stays as it is");
    view.fixed = 1;
    frame(view);
    Check(is(view, {2188, 1230}, kQhd), "and one whose sizes are fixed");
    view.fixed = 0;
    Check(engine.exchange(57.0f, 42.0f), "below 50 % as well");
    frame(view);
    Check(is(view, {1612, 906}, kQhd), "it is drawn into the same");
    engine.setRoom(50.0f);
    frame(view);
    Check(is(view, {1612, 906}, kHd) && engine.room() == 50.0f, "or into the game's own");
    Check(engine.exchange(42.0f, 70.0f) && (frame(view), is(view, {2688, 1512}, {2688, 1512})), "which are never smaller than the size");
    game.Scale() = 0.58f;
    frame(view);
    Check(engine.read(percent) && percent > 57.9f && percent < 58.1f && view.sizes.width == 2227, "the game asked DLSS again: its own new size");
    const float own = percent;
    Check(engine.exchange(own, 50.0f) && (frame(view), is(view, kHd, {2227, 1253})) && engine.exchange(50.0f, own) && (frame(view), view.sizes.width == 2227)
        && game.Scale() == 0.58f, "and back to it");
    red_scale::SetKeepsBuffers(false);
    Check(engine.exchange(own, 50.0f) && (frame(view), is(view, kHd, kHd)) && engine.exchange(50.0f, own), "buffers of its own for every size, when asked to");
    red_scale::SetKeepsBuffers(true);
    game.dlss[game.layout.dlaa] = 1;
    frame(view);
    Check(engine.read(percent) && percent == 100.0f && is(view, k4K, k4K) && engine.exchange(100.0f, 66.0f), "DLAA is the whole output");
    frame(view);
    Check(is(view, {2534, 1426}, k4K), "with smaller sizes in its buffers");
    game.dlss[game.layout.on] = 0;
    frame(view);
    Check(!engine.read(percent), "without the game's DLSS there is nothing to set");
    gRed = nullptr;
}

// orbitdlss.2: an engine that draws into larger buffers, with the graphics memory full all the time, as Cyberpunk 2077.
float gRoom = 50.0f;
unsigned gRoomSets = 0;
float TestRoom() noexcept { return gRoom; }
void TestSetRoom(float percent) noexcept { gRoom = percent; ++gRoomSets; }
Size TestSize(Size output, float percent) noexcept { return red_scale_policy::Drawn(output, percent); }
constexpr EngineScale kRoomEngine{&TestFind, &TestRead, &TestExchange, L"the test's scale", nullptr, &TestRoom, &TestSetRoom, &TestSize};

void DynamicRoomCases()
{
    Check(RoomStep(50.0f) == 200.0f / 3.0f && RoomStep(200.0f / 3.0f) == 200.0f / 3.0f && RoomStep(67.0f) == 80.0f && RoomStep(80.1f) == 100.0f
        && RoomCost(kHd, kHd, 1700) == 0 && RoomCost(kHd, kQhd, 1700) >> 20 == 3126, "the next larger buffers and their memory");
    gUnreal = {};
    gRoom = 50.0f;
    gRoomSets = 0;
    Session(0);
    SetEngine(&kRoomEngine);
    FakeParameters parameters = Runtime();
    auto* const handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0xD00);
    Remake made{}, asked{};
    unsigned asks = 0, makes = 0, left = 0;
    double pixels = 18.0;
    bool full = true;
    const auto memory = [&](uint64_t used, uint64_t budget) { full = used >= budget; SetMemory(used << 20, budget << 20); };
    const auto run = [&](double seconds)
    {
        for (double time = 0.0; time < seconds;)
        {
            const Size size = TestSize(k4K, gUnreal.percent);
            // Larger buffers do not fit: the frames take ten times as long.
            const double ms = (8.0 + pixels * size.width * size.width / (2534.0 * 2534.0)) * (full && gRoom > 50.1f ? 12.0 : 1.0);
            time += ms / 1000.0;
            gNow += static_cast<uint64_t>(ms * 1000.0);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, size.width);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, size.height);
            if (const Remake now = Evaluated(Api::eD3D12, handle, &parameters, true); now.wanted) { made = now; ++makes; }
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
            if (left && --left == 0) Prepared(Api::eD3D12, handle, asked.size, asked.quality, true);
            if (TakePreparation(Api::eD3D12, handle, asked)) { ++asks; left = 3; }
        }
    };
    memory(12900, 12876);
    run(0.3);
    SetDynamic(30.0, 30, 66);
    SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
    run(10.0);
    Check(gUnreal.percent == 50.0f && Read().dynamicPercent == 50 && !asks && !makes && !gRoomSets, "it starts at the size the game's buffers have, and touches nothing");
    pixels = 76.0;
    run(5.0);
    Check(gUnreal.percent == 36.0f && asks == 1 && makes == 1 && made.size == Size{1382, 778} && made.quality == kUltraPerformance && !gRoomSets,
        "a heavy scene is drawn smaller into the same buffers, with one feature of just that size");
    pixels = 18.0;
    run(16.0);
    Check(gUnreal.percent == 50.0f && asks == 2 && makes == 2 && made.size == kHd && !gRoomSets, "and back up in one step, no further");
    memory(6000, 15000);
    run(20.0);
    Check(gUnreal.percent == 66.0f && gRoomSets == 1 && gRoom == 200.0f / 3.0f && asks == 3 && made.size == kQhd && Logged(L"there is some for larger ones"),
        "with memory to spare the buffers grow a step, once");
    memory(16000, 15000);
    run(4.0);
    Check(gUnreal.percent == 50.0f && gRoomSets == 2 && gRoom == 50.0f && !made.purge && Logged(L"larger ones do not fit"), "when the frames show that it is full they go back");
    run(6.0);
    Check(gUnreal.percent == 50.0f && gRoomSets == 2 && made.size == kHd, "and stay there, DLSS with them");
    SetRequested(static_cast<uint32_t>(Mode::eCustom), 58);
    run(3.0);
    Check(gUnreal.percent == 58.0f && gRoom == 58.0f, "a pick is followed, with buffers no larger than it needs");
    SetRequested(static_cast<uint32_t>(Mode::eCustom), 40);
    run(3.0);
    Check(gUnreal.percent == 40.0f && gRoom == 50.0f && made.size == Size{1536, 864}, "a smaller one gives them back");
    const unsigned sets = gRoomSets;
    SetRequested(static_cast<uint32_t>(Mode::eCustom), 33);
    run(1.0);
    SetRequested(static_cast<uint32_t>(Mode::ePerformance), 0);
    run(1.0);
    Check(gUnreal.percent == 50.0f && gRoomSets == sets, "from there on every size up to the game's own is drawn into what is there");
    SetRequested(0, 0);
    run(1.0);
    Check(gUnreal.percent == 50.0f && gRoom == 50.0f && Read().state == State::eNone, "and the game's own is as it was");
}

// orbitdlss.3: the same game with buffers of the drawn size, as it is by default.
float TestDrawnRoom() noexcept { return gUnreal.percent; }
bool TestKeepsNot() noexcept { return false; }
constexpr EngineScale kFewEngine{&TestFind, &TestRead, &TestExchange, L"the test's scale", nullptr, &TestDrawnRoom, &TestSetRoom, &TestSize,
    &TestKeepsNot, true, 1700};

void DynamicFewCases()
{
    gUnreal = {};
    Session(0);
    SetEngine(&kFewEngine);
    FakeParameters parameters = Runtime();
    auto* const handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0xE00);
    Remake made{}, asked{};
    unsigned asks = 0, makes = 0, moves = 0, left = 0;
    double pixels = 18.0;
    bool full = true;
    const auto memory = [&](uint64_t used, uint64_t budget) { full = used >= budget; SetMemory(used << 20, budget << 20); };
    const auto run = [&](double seconds)
    {
        for (double time = 0.0; time < seconds;)
        {
            const float percent = gUnreal.percent;
            const Size size = TestSize(k4K, percent);
            // A display that shows 30 rendered frames at most.
            const double card = (8.0 + pixels * size.width * size.width / (2534.0 * 2534.0)) * (full && percent > 50.1f ? 12.0 : 1.0);
            const double ms = card < 33.0 ? 33.0 : card;
            time += ms / 1000.0;
            gNow += static_cast<uint64_t>(ms * 1000.0);
            SetGpuLoad(card / ms);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, size.width);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, size.height);
            if (const Remake now = Evaluated(Api::eD3D12, handle, &parameters, true); now.wanted) { made = now; ++makes; }
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
            if (left && --left == 0) Prepared(Api::eD3D12, handle, asked.size, asked.quality, true);
            if (TakePreparation(Api::eD3D12, handle, asked)) { ++asks; left = 3; }
            moves += gUnreal.percent != percent;
        }
    };
    memory(12900, 12876);
    run(0.3);
    SetDynamic(30.0, 30, 66);
    SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
    run(10.0);
    Check(gUnreal.percent == 50.0f && !asks && !makes && !moves, "with the memory full it stays at the game's own size");
    pixels = 60.0;
    run(5.0);
    // 42.4 ms at 50 % and 32.3 at 42, for the 33.3 of the goal, and 40 below half.
    const float heavy = gUnreal.percent;
    const unsigned first = moves;
    Check((heavy == 36.0f || heavy == 42.0f) && moves <= 2 && asks == moves && makes == moves && made.size == TestSize(k4K, heavy), "straight down for a heavy scene");
    run(40.0);
    Check(gUnreal.percent == heavy && moves == first, "and no other for as long as it lasts, although the display caps the frame rate");
    pixels = 18.0;
    run(20.0);
    Check(gUnreal.percent == 50.0f && moves <= first + 2 && made.size == kHd, "up again when the card has time, to what there is memory for");
    const unsigned half = moves;
    memory(6000, 15000);
    run(20.0);
    Check(gUnreal.percent == 66.0f && moves <= half + 2 && made.size == Size{2534, 1426}, "and beyond when there is more");
    const unsigned higher = moves;
    memory(16000, 15000);
    run(4.0);
    Check(gUnreal.percent == 50.0f && moves == higher + 1, "one step back when the frames show that it is full");
}

// memory.1: the same game with the graphics memory of 27 Dec 2026, where it went to 66 % with 940 MB left and stood for 4.8 s. Its picture's buffers take 1700
// bytes a pixel, and the memory is read once a second.
struct MemoryGame
{
    explicit MemoryGame(bool reconstructs)
    {
        gUnreal = {};
        Session(0);
        SetEngine(&kFewEngine);
        if (reconstructs) SetCostProbe([]() noexcept { return Model{true, false, 0, false}; });
        parameters = Runtime();
        handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0xE80);
        SetDynamic(24.0, 30, 66, false, 20.0);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
    }
    ~MemoryGame() { SetEngine(nullptr); SetCostProbe(nullptr); }
    uint64_t Used() const { return others + Area(TestSize(k4K, gUnreal.percent)) * 1700 / 1'048'576; }
    void Reads()
    {
        SetMemory(Used() << 20, budget << 20);
        readUs = gNow;
    }
    void Run(double seconds)
    {
        for (double time = 0.0; time < seconds;)
        {
            const Size size = TestSize(k4K, gUnreal.percent);
            const double took = ms + pixels * static_cast<double>(Area(size)) / static_cast<double>(Area(kHd));
            time += took / 1000.0;
            gNow += static_cast<uint64_t>(took * 1000.0);
            if (gNow - readUs >= 1'000'000) Reads();
            SetGpuLoad(busy);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, size.width);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, size.height);
            makes += Evaluated(Api::eD3D12, handle, &parameters, true).wanted;
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
            if (left && --left == 0) Prepared(Api::eD3D12, handle, asked.size, asked.quality, true);
            if (TakePreparation(Api::eD3D12, handle, asked)) { ++asks; left = 3; }
        }
    }
    uint64_t others = 2000, budget = 15280, readUs = 0;   // megabytes; what the game has in use beside those buffers
    double ms = 30.0, pixels = 0.0, busy = 0.6;   // a frame's, and what of it goes with its pixels, at half of the output
    FakeParameters parameters;
    NVSDK_NGX_Handle* handle = nullptr;
    Remake asked{};
    unsigned asks = 0, makes = 0, left = 0;
};

void DynamicMemoryCases()
{
    constexpr uint64_t kMegabytes = 1ull << 20;
    const auto each = [](uint32_t percent) { return uint64_t(percent - 50) * 200; };
    Check(PercentThatFits(50, 10828, 11768, each) == 54 && PercentThatFits(50, 11759, 11639, each) == 50 && PercentThatFits(50, 1000, 20000, each) == 100,
        "the largest size there is memory for");
    Check(PercentThatFrees(100, 50, 12022 * kMegabytes, 11750 * kMegabytes, 400, k4K) == 91 && PercentThatFrees(100, 50, 11000 * kMegabytes, 12000 * kMegabytes, 400, k4K) == 100
        && PercentThatFrees(60, 50, 14000 * kMegabytes, 11000 * kMegabytes, 400, k4K) == 50, "and the one that gives enough back");
    {
        constexpr uint64_t kFrame = 16'000, kWait = 5'000'000;
        RoomToGrow room;
        const auto frames = [&](unsigned count, uint32_t fits)
        {
            for (unsigned n = 0; n != count; ++n) room.Frame(fits, 50, true, kFrame, kWait);
            return room.Most();
        };
        Check(frames(200, 66) == 50 && frames(200, 66) == 66, "a larger size has to fit for five seconds");
        Check(room.Frame(54, 50, true, kFrame, kWait) == 54, "one that does not fit any more is out at once");
        Check(frames(200, 80) == 54 && frames(200, 60) == 60, "and it is the smallest of those seconds that counts");
        Check(room.Frame(66, 50, true, 37'000'000, kWait) == 50 && frames(200, 66) == 50 && frames(200, 66) == 66, "a pause of DLSS ends it, and its time does not count");
        Check(room.Frame(100, 50, false, kFrame, kWait) == 100, "without a reading there is no limit to wait for");
    }
    {
        // The run itself: a few frames in the game's menu, the loading screen, and the new limit a third of a second after its last picture.
        MemoryGame game(true);
        game.others = 6010;
        game.Run(1.2);
        gNow += 37'000'000;
        game.Reads();
        game.Run(0.35);
        const bool before = gUnreal.percent == 50.0f && game.Used() == 9371;
        game.others = 7467;
        game.budget = 11768;
        game.Reads();
        game.Run(8.0);
        Check(before && game.Used() == 10828 && gUnreal.percent == 50.0f && !game.asks && !game.makes, "with 940 MB left after a load it stays at half");
    }
    {
        MemoryGame game(true);
        game.Run(1.2);
        gNow += 37'000'000;
        game.Reads();
        game.Run(4.0);
        const bool waits = gUnreal.percent == 50.0f && !game.asks;
        game.Run(6.0);
        Check(waits && gUnreal.percent == 66.0f && game.asks == 1 && game.makes == 1, "with memory to spare it goes up when the game has run for some seconds");
    }
    {
        MemoryGame game(true);
        game.others = 5939;
        game.budget = 12000;
        game.Run(12.0);
        const bool first = gUnreal.percent == 60.0f && game.asks == 1;
        game.Run(12.0);
        Check(first && gUnreal.percent == 60.0f && game.asks == 1, "it goes as far as there is memory for the buffers and another DLSS, and no further");
    }
    {
        MemoryGame game(true);
        for (unsigned n = 0; n != 1000 && !game.asks; ++n) game.Run(0.001);
        const bool under = game.asks == 1 && gUnreal.percent == 50.0f && Read().dynamicPercent == 66;
        game.others = 8398;
        game.budget = 11639;
        game.Reads();
        game.Run(0.5);
        Check(under && gUnreal.percent == 50.0f && Read().dynamicPercent == 50 && !game.makes && Logged(L"66 % is called off"),
            "a size on its way is called off when the memory goes");
        game.Run(10.0);
        Check(gUnreal.percent == 50.0f && game.asks == 1 && !game.makes, "and not asked for again");
    }
    {
        MemoryGame game(true);
        game.others = 10139;
        game.budget = 12600;
        game.Run(1.0);
        game.ms = 15.0;
        game.pixels = 50.0;
        game.busy = 1.0;
        game.Run(15.0);
        const bool stays = gUnreal.percent == 50.0f && !game.asks && !game.makes;
        game.others = 5000;
        game.Run(12.0);
        const bool below = gUnreal.percent < 50.0f;
        Check(stays && below, "below half only when that does not cost a long frame");
        // And back to the game's own size with the memory full, or it would stay down for good.
        game.others = 11000;
        game.ms = 33.0;
        game.pixels = 0.0;
        game.busy = 0.4;
        game.Run(20.0);
        const bool back = below && gUnreal.percent == 50.0f;
        game.ms = 15.0;
        game.pixels = 50.0;
        game.busy = 1.0;
        game.Run(15.0);
        Check(back && gUnreal.percent == 50.0f, "back up to half with the memory full, and not down again");
    }
    for (const bool reconstructs : {false, true})
    {
        MemoryGame game(reconstructs);
        game.Run(10.0);
        const bool top = gUnreal.percent == 66.0f;
        game.budget = 12000;
        game.others = 12100 - 5858;
        game.Run(6.0);
        const float after = gUnreal.percent;
        game.Run(10.0);
        Check(top && after == (reconstructs ? 66.0f : 62.0f) && gUnreal.percent == after && Logged(L"62 % gives some back") == !reconstructs,
            reconstructs ? "not with Ray Reconstruction, where the change is a long frame itself" : "over the limit for some seconds it gives back what that takes, and stays there");
    }
}

// askagain.1: The Witcher 3's and God of War's functions, as far as the patterns look at them.
void AskedCodeCases()
{
    using namespace asked_scale_policy;
    const auto put = [](std::vector<uint8_t>& code, size_t at, std::initializer_list<int> bytes) { for (const int value : bytes) code[at++] = static_cast<uint8_t>(value); };
    // An instruction, and the distance from its end to `value`.
    const auto refer = [&](std::vector<uint8_t>& code, size_t at, std::initializer_list<int> opcode, uint32_t value)
    {
        put(code, at, opcode);
        const int32_t distance = static_cast<int32_t>(value) - static_cast<int32_t>(at + opcode.size() + 4);
        std::memcpy(&code[at + opcode.size()], &distance, sizeof(distance));
    };
    constexpr uint32_t kValue = 0xF00, kQuestion = 0x600;
    const auto level = [&](std::vector<uint8_t>& code, size_t at)
    {
        put(code, at, {0x48, 0x89, 0x5C, 0x24, 8, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0x3D, 0, 0, 0, 0, 0xB8, 0x1F, 0x85, 0xEB, 0x51, 0x44, 0x8B, 0xDA,
            0x44, 0x8B, 0xC1, 0xF7, 0xE1, 0x8D, 0x47, 0x10, 0x8B, 0xDA, 0xC1, 0xEB, 5, 0x3B, 0xD8, 0x0F, 0x83, 0x76, 1, 0, 0, 0x44, 0x8B, 0x0D, 0, 0, 0,
            0, 0x45, 0x32, 0xD2, 0x41, 0x83, 0xFB, 1, 0x75, 0x30});
        refer(code, at + 10, {0x8B, 0x3D}, kValue + 0x24);
        refer(code, at + 45, {0x44, 0x8B, 0x0D}, kValue);
        refer(code, at + 0xCF, {0x8B, 0x05}, kValue + 0x18);
        refer(code, at + 0xDC, {0x44, 0x8B, 0x0D}, kValue + 0x14);
        refer(code, at + 0xEE, {0xE8}, kQuestion);
        refer(code, at + 0xF7, {0x8B, 0x0D}, kValue + 0x28);
        refer(code, at + 0x117, {0x2B, 0x05}, kValue + 0x1C);
        refer(code, kQuestion + 0x0F, {0x8B, 0x05}, kValue + 0x3C);
        put(code, kQuestion + 0x1E, {0x83, 0xF8, 6, 0x75, 0x37});
    };
    const auto flag = [&](std::vector<uint8_t>& code, size_t entry, size_t at)
    {
        put(code, entry, {0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x68, 0xA1, 0x48, 0x81, 0xEC});
        put(code, at, {0x80, 0x3D, 0, 0, 0, 0, 0, 0x44, 0x0F, 0xB6, 0xE0, 0x75, 0x37, 0x8B, 0x4D, 0xC7, 0xF6, 0xC1, 1, 0x75, 0x2F, 0x80, 0x7D, 0x6F, 0, 0x75,
            0x29, 0x80, 0x7D, 0x67, 0, 0x75, 0x23, 0x40, 0x84, 0xF6, 0x75, 0x1E, 0x40, 0x38, 0x75, 0xCB, 0x75, 0x18});
        const int32_t distance = static_cast<int32_t>(0xE80 - (at + 7));
        std::memcpy(&code[at + 2], &distance, sizeof(distance));
    };
    // The passes: DLSS, and Ray Reconstruction.
    const auto pass = [&](std::vector<uint8_t>& code, size_t at, bool reconstruction)
    {
        if (reconstruction)
            put(code, at, {0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x57, 0x41, 0x54, 0x41, 0x55, 0x49, 0x8D, 0xAB, 0xC8, 0xFD, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x10, 3, 0, 0,
                0x80, 0x79, 0x18, 0, 0x4D, 0x8B, 0xE8, 0x4D, 0x63, 0xE1, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x0F, 0x84, 0xC2, 5, 0, 0, 0x80, 0x79, 0x39, 0,
                0x0F, 0x84, 0xB8, 5, 0, 0, 0x48, 0x83, 0x3A, 0, 0x0F, 0x84, 0xAE, 5, 0, 0, 0x8B, 0x82, 0x40, 0x0D, 0, 0, 0x39, 0x81, 0x34, 1, 0, 0, 0x0F, 0x84});
        else
            put(code, at, {0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xA0, 0x48, 0x81, 0xEC, 0x60, 1, 0, 0,
                0x80, 0x79, 0x18, 0, 0x4D, 0x8B, 0xF0, 0x4D, 0x63, 0xF9, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x0F, 0x84, 0x29, 4, 0, 0, 0x48, 0x83, 0x3A, 0,
                0x0F, 0x84, 0x1F, 4, 0, 0, 0x8B, 0x82, 0x40, 0x0D, 0, 0, 0x39, 0x81, 0x34, 1, 0, 0, 0x0F, 0x84});
        put(code, at + 0x87, {0x8B, 0x8F, 0xDC, 0x0C, 0, 0});
        put(code, at + 0x90, {0x8B, 0x87, 0xE0, 0x0C, 0, 0});
        put(code, at + 0xAD, {0x39, 0x8B, 0x78, 1, 0, 0});
        put(code, at + 0xB5, {0x39, 0x83, 0x7C, 1, 0, 0});
        put(code, at + 0xCE, {0x39, 0xB3, 0x88, 1, 0, 0});
        put(code, at + 0x205, {0xC5, 0xF8, 0x11, 0x83, 0x78, 1, 0, 0});
        put(code, at + 0x25D, {0xC7, 0x83, 0x8C, 1, 0, 0, 8, 0, 0, 0});
    };
    const auto find = [](Way way, const std::vector<uint8_t>& code, Found& found) { return Find(way, {code.data(), code.size()}, 0x20, code.size(), found); };
    std::vector<uint8_t> code(0x4000, 0xCC);
    Found found{};
    Check(!find(Way::eLevel, code, found) && !find(Way::eFlag, code, found), "nothing where there is nothing");
    level(code, 0x100);
    pass(code, 0x2000, false);
    Check(!find(Way::eLevel, code, found), "not without both of its passes");
    pass(code, 0x3000, true);
    Check(find(Way::eLevel, code, found) && found.function == 0x100 && found.value == kValue && found.passes[0] == 0x2000 && found.passes[1] == 0x3000
        && !find(Way::eFlag, code, found), "the one with levels, and its passes");
    for (const size_t at : {size_t(0x100 + 12), size_t(0x100 + 0xD1), size_t(0x100 + 0x119), size_t(kQuestion + 0x11), size_t(kQuestion + 0x20), size_t(0x2000 + 0xAF),
             size_t(0x3000 + 0x89), size_t(0x3000 + 0x263)})
    {
        auto other = code;
        ++other[at];
        Check(!find(Way::eLevel, other, found), "a number of it at another place: hands off");
    }
    // deep.1: what lays the levels out, and what says which one is the lowest.
    Check(find(Way::eLevel, code, found) && !found.layout && !found.lowest, "without these two its levels stay as they are");
    constexpr uint32_t kLayout = 0x3400, kLowest = 0x3600;
    const auto lays = [&](std::vector<uint8_t>& bytes, size_t at)
    {
        refer(bytes, at, {0xE8}, kLayout);
        refer(bytes, at + 5, {0x4C, 0x8D, 0x05}, kValue + 0x10);
        refer(bytes, at + 12, {0x48, 0x8D, 0x15}, kValue + 0x0C);
        put(bytes, at + 19, {0xC5, 0xF8, 0x10, 8});
        refer(bytes, at + 23, {0xC5, 0xF8, 0x11, 0x0D}, kValue + 0x14);
        put(bytes, at + 31, {0xC5, 0xFB, 0x10, 0x40, 0x10});
        refer(bytes, at + 36, {0xC5, 0xFB, 0x11, 0x05}, kValue + 0x24);
    };
    lays(code, 0x3700);
    lays(code, 0x3800);
    put(code, kLayout, {0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x80, 0x3D, 1, 2, 3, 4, 0, 0x46, 0x8D, 0x0C, 2});
    put(code, kLayout + 0xB4, {0xC7, 0x47, 0x14, 4, 0, 0, 0});
    put(code, kLayout + 0x123, {0xB8, 0x39, 0, 0, 0, 0x3B, 0xD0, 0x0F, 0x46, 0xC2, 0x89, 0x47, 0x10, 0x48, 0x8B, 0xC7, 0x48, 0x83, 0xC4, 0x30, 0x5F, 0xC3});
    put(code, kLowest, {0x85, 0xC9, 0x74, 0x45, 0x83, 0xE9, 1, 0x74, 0x39, 0x83, 0xE9, 1, 0x74, 0x16, 0x83, 0xE9, 1, 0x74, 0x0E, 0x83, 0xF9, 1, 0x75, 0x24});
    refer(code, kLowest + 0x18, {0x8B, 0x05}, kValue + 0x24);
    put(code, kLowest + 0x1E, {0xFF, 0xC8, 0xC3, 0x33, 0xC0, 0xC3});
    refer(code, kLowest + 0x24, {0x8B, 0x0D}, kValue + 4);
    refer(code, kLowest + 0x42, {0x8B, 0x05}, kValue + 8);
    Check(find(Way::eLevel, code, found) && found.layout == kLayout && found.lowest == kLowest, "both of them, with two callers");
    for (const size_t at : {size_t(0x3700 + 27), size_t(kLayout + 0xB7), size_t(kLayout + 0x124), size_t(kLowest + 0x1A), size_t(kLowest + 0x21), size_t(kLowest + 0x44)})
    {
        auto other = code;
        ++other[at];
        if (at == 0x3700 + 27) ++other[0x3800 + 27];
        Check(find(Way::eLevel, other, found) && !found.layout && !found.lowest, "one of them is another: the levels stay as they are, and a pick works");
    }
    flag(code, 0x700, 0xB00);
    Check(find(Way::eFlag, code, found) && found.way == Way::eFlag && found.function == 0x700 && found.value == 0xE80, "the one with a flag, from its entry");
    level(code, 0x300);
    Check(!find(Way::eLevel, code, found), "two of them: hands off");
    code[0xB00 + 11] = 0x74;
    Check(!find(Way::eFlag, code, found), "another condition: hands off");

    Levels levels{};
    levels.mostWidth = 3840;
    levels.mostHeight = 2160;
    levels.leastWidth = 1920;
    levels.leastHeight = 1080;
    levels.count = 57;
    levels.multiple = 4;
    Check(Plausible(levels) && SizeOfLevel(levels, 0) == kHd && SizeOfLevel(levels, 56) == k4K && SizeOfLevel(levels, 11) == Size{2296, 1292}, "The Witcher 3's levels at 4K");
    Check(ModeOfLevel(levels, 5600) == 0 && ModeOfLevel(levels, 5700) == 1 && ModeOfLevel(levels, 6000) == 4 && ModeOfLevel(levels, 6100) == -1 && ModeOfLevel(levels, 1100) == -1,
        "DLSS's modes above them");
    Check(TargetOf(levels, 200.0f / 3.0f).hundredths == 5900 && TargetOf(levels, 58.0f).hundredths == 5800 && TargetOf(levels, 50.0f).hundredths == 5700
        && TargetOf(levels, 100.0f).hundredths == 5600 && TargetOf(levels, 33.0f).hundredths == 6000 && !TargetOf(levels, 33.0f).size.Valid(), "a mode has a level of its own");
    Check(TargetOf(levels, 60.0f).hundredths == 1100 && TargetOf(levels, 60.0f).size == Size{2296, 1292} && !TargetOf(levels, 0.0f).hundredths, "and any other percentage the nearest");
    bool fit = true;
    for (uint32_t percent = 50; percent <= 100; ++percent) fit &= RendersAt(SizeFor(levels, k4K, static_cast<float>(percent)), k4K, static_cast<float>(percent));
    Check(fit && RendersAt(SizeFor(levels, k4K, 33.0f), k4K, 33.0f), "each of them near enough for the pick");
    // deep.1: more of the same steps below the game's own.
    Layout layout{3840, 2160, 1920, 1080, 31, 4};
    Check(Deepen(layout) == 12 && layout.leastWidth == 1152 && layout.leastHeight == 648 && layout.count == 43 && layout.mostWidth == 3840 && layout.mostHeight == 2160 && layout.multiple == 4,
        "down to 30 % of a 4K output");
    Levels deep = levels;
    deep.leastWidth = layout.leastWidth;
    deep.leastHeight = layout.leastHeight;
    deep.count = layout.count;
    Levels before = levels;
    before.count = 31;
    bool kept = Plausible(deep) && Deep(deep) && !Deep(before);
    for (uint32_t index = 0; index != 31; ++index) kept &= SizeOfLevel(deep, index + 12) == SizeOfLevel(before, index);
    Check(kept, "the game's own keep their sizes");
    fit = true;
    for (uint32_t percent = 30; percent <= 100; ++percent) fit &= RendersAt(SizeFor(deep, k4K, static_cast<float>(percent)), k4K, static_cast<float>(percent))
        && SizeFor(deep, k4K, static_cast<float>(percent)).width + 33 > 3840 * percent / 100 && SizeFor(deep, k4K, static_cast<float>(percent)).width < 3840 * percent / 100 + 34;
    Check(fit && SizeFor(deep, k4K, 30.0f) == Size{1152, 648} && SizeFor(deep, k4K, 36.0f) == Size{1408, 792} && SizeFor(deep, k4K, 42.0f) == Size{1600, 900}, "every percentage has one near it");
    Check(TargetOf(deep, 100.0f / 3.0f).hundredths == 4600 && TargetOf(deep, 33.0f).hundredths == 4600 && TargetOf(deep, 50.0f).hundredths == 4300 && TargetOf(deep, 49.0f).hundredths == 1100
        && TargetOf(deep, 45.0f).size == Size{1728, 972}, "and DLSS's modes their own");
    Layout lower{2560, 1440, 1280, 720, 21, 4}, fullHd{1920, 1080, 960, 540, 16, 4}, uneven{3840, 2160, 1920, 1080, 30, 4}, most{3840, 2160, 1920, 1080, 57, 4}, blank{};
    Check(Deepen(lower) == 5 && lower.leastWidth == 960 && lower.leastHeight == 540 && lower.count == 26, "no smaller than the game ever draws");
    Check(!Deepen(fullHd) && fullHd.count == 16 && !Deepen(uneven) && uneven.count == 30 && !Deepen(most) && !Deepen(blank), "nor where they do not fit");
    Levels third = levels;
    third.mostWidth = 2560;
    third.mostHeight = 1440;
    third.leastWidth = lower.leastWidth;
    third.leastHeight = lower.leastHeight;
    third.count = lower.count;
    Check(TargetOf(third, 30.0f).hundredths == 2900 && TargetOf(third, 36.0f).hundredths == 0 && TargetOf(third, 36.0f).size == Size{960, 540}, "Ultra Performance where it is the nearer one");
    levels.count = 1;
    Check(!Plausible(levels) && ModeOfLevel(levels, 0) == -1 && !TargetOf(levels, 60.0f).hundredths, "not without levels");
    const Settled settled{1920, 1080, 3840, 2160, 3, 0};
    Check(Settles(settled, {2296, 1292, 3840, 2160}) && Settles(settled, {1280, 720, 3840, 2160}), "another size of the same picture is a settled one");
    Check(!Settles(settled, {1920, 1080, 3840, 2160}) && !Settles(settled, {960, 540, 1920, 1080}) && !Settles(settled, {4000, 2200, 3840, 2160})
        && !Settles(settled, {0, 0, 3840, 2160}) && !Settles({}, {1920, 1080, 3840, 2160}), "the same one, another picture, and none are not");
    Check(Nearest({Mode::eCustom, 40}, 33) == Selection{Mode::eCustom, 33} && Nearest({Mode::eCustom, 45}, 33) == Selection{Mode::eCustom, 50}
        && Nearest({Mode::eCustom, 60}, 33) == Selection{Mode::eCustom, 60} && Nearest({Mode::eCustom, 40}, 0) == Selection{Mode::eCustom, 40}, "one size below half");
}

// And both games: they ask DLSS when they set their picture up, and only then.
FakeParameters* gAskedParameters = nullptr;
asked_scale_policy::Levels gGameLevels{};
uint8_t gFlag = 0;
unsigned gSetUps = 0;
int gAskedQuality = 0;
Size gAskedSize{};
void AskedSetUp()
{
    ++gSetUps;
    Question(*gAskedParameters, k4K, gAskedQuality);
    gAskedSize = gAskedParameters->Render();
}
// With the level's own textures: DLSS's own answer for a mode, as they were made at the game's start.
bool gFitsTextures = true;
uint64_t __fastcall LevelSetUp(uint64_t level, uint64_t, uint64_t, uint64_t)
{
    if (level / 100 != gGameLevels.hundredths / 100)
    {
        AskedSetUp();
        constexpr Size kModes[]{k4K, kHd, {2227, 1252}, kQhd, {1280, 720}};
        const auto index = static_cast<uint32_t>(level / 100);
        const uint32_t mode = index + 1 - gGameLevels.count;
        gFitsTextures &= gAskedSize == (index + 1 < gGameLevels.count ? SizeOfLevel(gGameLevels, index) : mode < std::size(kModes) ? kModes[mode] : Size{});
    }
    gGameLevels.hundredths = static_cast<uint32_t>(level);
    return 7;
}
void (*gAfterAsking)() = nullptr;   // what God of War does with the answer
uint64_t __fastcall FlagSetUp(uint64_t, uint64_t, uint64_t, uint64_t)
{
    if (gFlag)
    {
        AskedSetUp();
        if (gAfterAsking) gAfterAsking();
    }
    gFlag = 0;
    return 7;
}

// deep.1: what lays its levels out, and which one is of a kind: the lowest, the whole output.
asked_scale_policy::Layout gLayout{};
uint64_t __fastcall LayOut(uint64_t answer, uint64_t, uint64_t, uint64_t)
{
    std::memcpy(reinterpret_cast<void*>(answer), &gLayout, sizeof(gLayout));
    return answer;
}
uint64_t __fastcall LevelOf(uint64_t kind, uint64_t, uint64_t, uint64_t) { return kind == 4 ? gGameLevels.count - 1 : 0; }

// The pass that runs DLSS: at another size or mode it asks, stays away until the answer is the size it draws, and eight frames after that.
bool gPassArguments = true;
uint64_t __fastcall DlssPass(uint64_t pass, uint64_t view, uint64_t third, uint64_t, uint64_t fifth, uint64_t, uint64_t, uint64_t eighth)
{
    using namespace asked_scale_policy;
    gPassArguments &= third == 3 && fifth == 5 && eighth == 8;
    auto& settled = *reinterpret_cast<Settled*>(pass + kSettledAt);
    const View drawn = *reinterpret_cast<const View*>(view + kViewAt);
    const bool same = settled.width == drawn.width && settled.height == drawn.height && settled.outputWidth == drawn.outputWidth
        && settled.outputHeight == drawn.outputHeight;
    if (!same || settled.mode != static_cast<uint32_t>(gAskedQuality) + 1)
    {
        Question(*gAskedParameters, {drawn.outputWidth, drawn.outputHeight}, gAskedQuality, "DLSSDOptimalSettingsCallback");
        if (gAskedParameters->Render() == Size{drawn.width, drawn.height})
            settled = {drawn.width, drawn.height, drawn.outputWidth, drawn.outputHeight, static_cast<uint32_t>(gAskedQuality) + 1, 8};
        else if (same) settled.wait = 8;
        else return 0;
    }
    if (settled.wait) { --settled.wait; return 0; }
    return 1;
}

struct AskedGame
{
    explicit AskedGame(asked_scale_policy::Way way, uint32_t count = 57) : engine(asked_scale::testing::Engine(way)), coming(count * 100)
    {
        const bool levels = way == asked_scale_policy::Way::eLevel;
        Session(0);
        parameters = Runtime();
        gAskedParameters = &parameters;
        gAskedQuality = kMaxPerf;
        gAskedSize = kHd;
        gGameLevels = {};
        gGameLevels.hundredths = count * 100;   // set up before the mod listens
        gGameLevels.mostWidth = 3840;
        gGameLevels.mostHeight = 2160;
        gGameLevels.leastWidth = 1920;
        gGameLevels.leastHeight = 1080;
        gGameLevels.count = count;
        gGameLevels.multiple = 4;
        gGameLevels.upscaler = asked_scale_policy::kDlssUpscaler;
        gFlag = 0;
        gSetUps = 0;
        gFitsTextures = true;
        asked_scale::testing::Attach(way, levels ? static_cast<void*>(&gGameLevels) : static_cast<void*>(&gFlag), levels ? &LevelSetUp : &FlagSetUp);
        throughPass = levels;
        gPassArguments = true;
        asked_scale::testing::AttachPass(2, &DlssPass);
        *reinterpret_cast<asked_scale_policy::Settled*>(pass + asked_scale_policy::kSettledAt) = {1920, 1080, 3840, 2160, static_cast<uint32_t>(kMaxPerf) + 1, 0};
        SetEngine(&engine);
        handle = MakeFeature(parameters, kHd, k4K, kMaxPerf, 0xF00);
    }
    ~AskedGame() { SetEngine(nullptr); gAskedParameters = nullptr; }
    void Frames(unsigned count, double load = 0.0)
    {
        for (unsigned i = 0; i != count; ++i)
        {
            gNow += 16'000;
            passes &= asked_scale::testing::Call(coming, 0) == 7;
            if (load > 0.0 && gNow - readUs >= 200'000) { SetGpuLoad(load); readUs = gNow; }
            *reinterpret_cast<asked_scale_policy::View*>(view + asked_scale_policy::kViewAt) = {gAskedSize.width, gAskedSize.height, 3840, 2160};
            if (throughPass && !asked_scale::testing::CallPass(2, pass, view)) { ++missed; continue; }
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, gAskedSize.width);
            parameters.Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, gAskedSize.height);
            const Remake now = Evaluated(Api::eD3D12, handle, &parameters, ahead);
            if (now.wanted) { made = now; ++makes; marked &= !now.first || marks; }
            marks = now.marks;
            trims += now.trims;
            overs += now.over;
            unseen += now.unseen;
            Finished(Api::eD3D12, handle, NVSDK_NGX_Result_Success);
            if (left && --left == 0) Prepared(Api::eD3D12, handle, asked.size, asked.quality, true);
            if (TakePreparation(Api::eD3D12, handle, asked)) { ++asks; left = 3; }
        }
    }
    EngineScale engine;
    uint64_t coming;
    FakeParameters parameters;
    NVSDK_NGX_Handle* handle = nullptr;
    Remake made{}, asked{};
    unsigned asks = 0, left = 0, missed = 0, makes = 0, trims = 0, overs = 0, unseen = 0;
    uint64_t readUs = 0;
    bool marks = false, marked = true;   // the GPU was told to say when it is done, a frame before it has to be
    bool passes = true, throughPass = false, ahead = true;
    alignas(16) uint8_t pass[0x200]{}, view[0xD50]{};
};

void AskedCases()
{
    using asked_scale_policy::Way;
    {
        AskedGame game(Way::eLevel);
        game.Frames(10);
        Check(!gSetUps && gAskedSize == kHd && Read().engine && Read().state == State::eNone && game.passes, "The Witcher 3: nothing changes by itself");
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 60);
        game.Frames(20);
        Check(gSetUps == 1 && gGameLevels.hundredths == 1100 && gAskedSize == Size{2296, 1292} && Read().state == State::eApplied, "a pick takes one of its own levels, at once");
        game.Frames(200);
        Check(gSetUps == 1 && gGameLevels.hundredths == 1100, "and stays there");
        SetRequested(static_cast<uint32_t>(Mode::eQuality), 0);
        game.Frames(20);
        Check(gSetUps == 2 && gGameLevels.hundredths == 5900 && gAskedSize == kQhd && Read().state == State::eApplied, "one of DLSS's modes has its own");
        // Textures are made while a pick is on: these questions stay the game's.
        Question(game.parameters, kQhd, kMaxPerf);
        Check(game.parameters.Render() == Size{1280, 720}, "another question gets DLSS's own answer");
        game.asks = 0;
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 40);
        game.Frames(3);
        Check(gSetUps == 2 && game.asks == 1, "below half DLSS is made for it first");
        game.Frames(20);
        Check(gSetUps == 3 && gGameLevels.hundredths == 6000 && gAskedSize == Size{1280, 720} && game.made.size == gAskedSize && Read().state == State::eApplied, "then the level of Ultra Performance");
        Check(!game.missed && gPassArguments, "and DLSS has run in every frame of it");
        // Photo mode renders all of it, and the game has another upscaler for a while.
        asked_scale::testing::Call(5600, 1);
        Check(gGameLevels.hundredths == 5600, "a level that is held is the game's");
        game.Frames(1);
        Check(gGameLevels.hundredths == 6000, "and ours is back after it");
        gGameLevels.upscaler = 7;
        asked_scale::testing::Call(6700, 0);
        float percent = 0.0f;
        Check(gGameLevels.hundredths == 6700 && !game.engine.read(percent), "nor is another upscaler's");
        gGameLevels.upscaler = asked_scale_policy::kDlssUpscaler;
        // The player changes the game's own setting: the pick stays, and what is the game's is another one.
        gAskedQuality = kMaxQuality;
        game.coming = 5900;
        game.Frames(20);
        Check(gAskedSize == Size{1280, 720} && game.missed == 8, "the game's own change keeps the pick, and takes the game's own eight frames");
        SetRequested(0, 0);
        game.Frames(20);
        Check(gGameLevels.hundredths == 5900 && gAskedSize == kQhd && Read().state == State::eNone, "and the way back leads to the game's own new size");
        Check(game.made.size.width >= 1920, "with a DLSS that takes it");
        Check(game.passes && Read().engine && game.missed == 8, "with the engine still at hand, and no other frame without DLSS");
    }
    Check(asked_scale_policy::SelectionOf(200.0f / 3.0f) == Selection{Mode::eQuality, 0} && asked_scale_policy::SelectionOf(58.0f) == Selection{Mode::eCustom, 58}
        && asked_scale_policy::SelectionOf(0.0f) == Selection{}, "a mode's percentage is that mode");
    {
        // The dynamic mode: half the card's time to spare at half the size.
        AskedGame game(Way::eLevel);
        game.Frames(10, 0.5);
        SetDynamic(60.0, 30, 66);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        game.Frames(100, 0.5);
        Check(gAskedSize.width >= 2528 && gAskedSize.width <= 2544 && gFitsTextures && !game.missed && Read().state == State::eApplied, "the dynamic mode, in the game's levels");
    }
    {
        // deep.1: The Witcher 3 with sizes below half of the output.
        namespace asked = asked_scale::testing;
        AskedGame game(Way::eLevel, 31);
        asked::AttachLayout(&LevelOf, &LayOut);
        gLayout = {3840, 2160, 1920, 1080, 31, 4};
        Check(asked::CallLowest(3) == 0 && game.engine.deepPercent && game.engine.deepPercent() == 33, "one size below half before that");
        asked_scale_policy::Layout answer{};
        Check(asked::CallLayout(&answer, 3840, 2160) == reinterpret_cast<uint64_t>(&answer) && answer.leastWidth == 1152 && answer.count == 43, "its levels go further down");
        gGameLevels.leastWidth = answer.leastWidth;
        gGameLevels.leastHeight = answer.leastHeight;
        gGameLevels.count = answer.count;
        gGameLevels.hundredths = 4300;
        game.coming = 4300;
        Check(asked::CallLowest(3) == 12 && asked::CallLowest(4) == 42 && asked::CallLowest(0) == 0, "what is at the lowest one stays at the game's own");
        game.Frames(10);
        Check(!gSetUps && game.engine.deepPercent() == 0, "any size from now on");
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 40);
        game.Frames(23);
        Check(gGameLevels.hundredths == 600 && gAskedSize == Size{1536, 864} && game.made.size == gAskedSize && gFitsTextures && !game.missed && Read().state == State::eApplied, "40 % is one of them");
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 36);
        game.Frames(23);
        Check(gGameLevels.hundredths == 400 && gAskedSize == Size{1408, 792} && game.made.size == gAskedSize && gFitsTextures && !game.missed, "and so is 36 %");
        SetRequested(static_cast<uint32_t>(Mode::eUltraPerformance), 0);
        game.Frames(23);
        Check(gGameLevels.hundredths == 4600 && gAskedSize == Size{1280, 720} && gFitsTextures && !game.missed, "a mode has its own as before");
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 60);
        game.Frames(23);
        Check(gGameLevels.hundredths == 1800 && gAskedSize == Size{2304, 1296} && gFitsTextures && !game.missed, "and above half they are the game's");
        asked::Call(0, 0);
        Check(gGameLevels.hundredths == 1200, "the game's lowest level is its own");
        gGameLevels.upscaler = 2;
        asked::Call(500, 0);
        const uint32_t raised = gGameLevels.hundredths;
        asked::Call(1550, 0);
        Check(raised == 1200 && gGameLevels.hundredths == 1550, "and its own dynamic resolution goes no further down than before");
        gGameLevels.upscaler = asked_scale_policy::kDlssUpscaler;
    }
    {
        // Few levels: a pick between two of them takes the nearest, and that is what was asked for.
        AskedGame game(Way::eLevel, 13);
        game.Frames(10);
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 64);
        game.Frames(EngineControl::kFollowFrames + 20);
        Check(!RendersAt({2400, 1348}, k4K, 64.0f) && gGameLevels.hundredths == 300 && gAskedSize == Size{2400, 1348} && Read().state == State::eApplied,
            "a coarse step counts as followed");
        // On to the dynamic mode from there, not by way of the game's own size.
        SetDynamic(60.0, 30, 66);
        const unsigned before = gSetUps;
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        game.Frames(20, 0.9);
        Check(gSetUps == before + 1 && gAskedSize == Size{2560, 1440} && !game.missed, "from a pick to the dynamic mode in one change");
    }
    {
        // With the graphics memory full the dynamic mode starts at what there is.
        AskedGame game(Way::eLevel);
        SetMemory(16000ull << 20, 15000ull << 20);
        game.Frames(10, 0.5);
        SetDynamic(60.0, 30, 66);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        game.Frames(200, 0.5);
        Check(!gSetUps && gAskedSize == kHd, "no larger DLSS into a full memory");
        SetMemory(6000ull << 20, 15000ull << 20);
        game.Frames(500, 0.5);
        Check(gAskedSize.width >= 2528 && gAskedSize.width <= 2544, "and up when there is room");
    }
    {
        // Nor at a larger pick that filled it.
        AskedGame game(Way::eLevel);
        SetMemory(12000ull << 20, 15000ull << 20);
        game.Frames(10, 0.9);
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 66);
        game.Frames(20, 0.9);
        const Size larger = gAskedSize;
        SetMemory(15500ull << 20, 15000ull << 20);
        SetDynamic(60.0, 30, 66);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        game.Frames(20, 0.9);
        Check(larger.width > 2500 && gAskedSize == kHd, "a pick that filled the memory is not where the dynamic mode starts");
    }
    {
        // reactive.1: Ray Reconstruction with the graphics memory full, as on 24 Dec 2026: 1080p with the game's own.
        AskedGame game(Way::eLevel);
        SetCostProbe([]() noexcept { return Model{true, false, 0, false}; });
        SetMemory(13000ull << 20, 12700ull << 20);
        game.Frames(10);
        const auto pick = [&](Mode mode, unsigned frames)
        {
            SetRequested(static_cast<uint32_t>(mode), 0);
            game.Frames(frames);
            return Read().state == State::eApplied && !game.missed;
        };
        Check(pick(Mode::eUltraPerformance, 20) && game.asks == 1 && game.makes == 1 && game.made.size == Size{1280, 720} && !game.made.purge, "a smaller one is made beside it");
        Check(pick(Mode::ePerformance, 20) && game.asks == 1 && game.makes == 2 && game.made.size == kHd && !game.made.purge, "and the way back is the game's own: none is made");
        Check(pick(Mode::eUltraPerformance, 20) && game.asks == 2 && !game.trims, "which stays for a while");
        game.Frames(400);
        Check(game.trims == 1 && game.makes == 3, "and goes when it is of no use, once");
        Check(pick(Mode::ePerformance, 20) && game.asks == 2 && game.makes == 4 && game.made.purge && game.made.first && game.made.size == kHd && game.marked,
            "a larger one has no room beside another: that one goes first, in the frame that needs it");
        Check(pick(Mode::eBalanced, 20) && game.asks == 2 && game.makes == 5 && game.made.first && game.made.size == gAskedSize && gAskedSize.width > 2200 && game.marked,
            "again, for the very size, and one is all that is made");
        game.Frames(200);
        Check(game.asks == 2 && game.makes == 5, "nothing more after it");
        Check(game.overs == 5 && !game.unseen, "it is told to start over in the first frame of every size, and learns nothing before that is of no use");
        // The dynamic mode: no larger than the game's own.
        SetDynamic(60.0, 30, 66);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        game.Frames(200, 0.5);
        Check(gAskedSize == kHd, "the dynamic mode stays at what there is memory for");
        // room.1: 400 MB are not enough for two of them, which there are until the new one has taken over.
        SetMemory(12300ull << 20, 12700ull << 20);
        game.Frames(200, 0.5);
        Check(gAskedSize == kHd, "nor with a little to spare: both have to fit while one takes over");
        SetMemory(11772ull << 20, 12700ull << 20);
        game.Frames(200, 0.5);
        Check(gAskedSize.width > 2250 && gAskedSize.width < 2420 && !game.missed, "and goes as far above it as there is");
        SetCostProbe(nullptr);
    }
    {
        // router.1: with memory for another one Ray Reconstruction gets one made for each size, ahead, and changes to it when it is ready.
        AskedGame game(Way::eLevel);
        SetCostProbe([]() noexcept { return Model{true, false, 0, false}; });
        SetMemory(8000ull << 20, 12700ull << 20);
        game.Frames(10);
        const auto pick = [&](uint32_t percent, unsigned asks)
        {
            const Size before = gAskedSize;
            SetRequested(static_cast<uint32_t>(Mode::eCustom), percent);
            game.Frames(2);
            const bool waited = gAskedSize == before && game.asks == asks;
            game.Frames(20);
            return waited && game.asks == asks && game.makes == asks && game.made.size == gAskedSize && !(gAskedSize == before) && !game.made.purge && !game.missed;
        };
        Check(pick(62, 1), "one is made for the very size, and the game goes on at the old one until it is there");
        Check(pick(58, 2), "a smaller size gets one of its own as well");
        Check(pick(62, 3), "and the one before again");
        Check(!game.unseen, "none of them learns from frames of another size");
        // stock.1: the pick stands: the game's own goes, and one network is left as without the mod.
        Check(!game.trims, "the game's own stays while the pick is new");
        game.Frames(400);
        Check(game.trims == 1 && game.asks == 3 && game.makes == 3, "and goes when it stands, with memory to spare as well");
        // The memory is full and the frames show it: within the one there is.
        SetMemory(13300ull << 20, 12700ull << 20);
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 58);
        game.Frames(20);
        Check(game.asks == 3 && game.makes == 3 && gAskedSize.width < 2300, "with no memory for another one it changes within the one there is");
        SetCostProbe(nullptr);
    }
    {
        // room.1: the run of 26 Dec 2026: 12773 of 13261 MB with Performance. It went to 66 % first, with both of them in the memory.
        AskedGame game(Way::eLevel);
        SetCostProbe([]() noexcept { return Model{true, false, 0, false}; });
        SetMemory(12773ull << 20, 13261ull << 20);
        game.Frames(10, 0.5);
        SetDynamic(60.0, 30, 66);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        game.Frames(300, 0.5);
        Check(gAskedSize == kHd && !game.asks && !game.makes, "the dynamic mode begins at the size there is, and makes nothing there is no memory for");
        SetMemory(11000ull << 20, 13261ull << 20);
        game.Frames(400, 0.5);
        Check(gAskedSize.width >= 2528 && game.asks && !game.missed && game.trims == 1, "with memory for two it goes up, and the game's own goes soon after");
        SetCostProbe(nullptr);
        SetMemory(0, 0);
    }
    for (const bool beside : {true, false})
    {
        // room.2: on the way down, with memory for two of them and without.
        AskedGame game(Way::eLevel);
        SetCostProbe([]() noexcept { return Model{true, false, 0, false}; });
        SetMemory((beside ? 12000ull : 12950ull) << 20, 13261ull << 20);
        game.Frames(10, 0.99);
        SetDynamic(120.0, 30, 50);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        for (unsigned n = 0; n != 400 && gAskedSize == kHd; ++n) game.Frames(1, 0.99);
        game.Frames(5, 0.99);
        Check(gAskedSize == Size{1280, 720} && game.made.size == gAskedSize && game.makes == 1 && !game.missed && game.asks == (beside ? 1u : 0u) && game.made.purge == !beside
            && game.made.first == !beside && game.marked, beside ? "a smaller one is made beside the one there is when both fit" : "and in its place when they do not");
        SetCostProbe(nullptr);
        SetMemory(0, 0);
    }
    constexpr uint64_t kMegabytes = 1ull << 20;
    Check(KeepsRests(true, 12400 * kMegabytes, 13350 * kMegabytes) && !KeepsRests(true, 12773 * kMegabytes, 13261 * kMegabytes) && !KeepsRests(false, 12400 * kMegabytes, 13350 * kMegabytes)
        && KeepsRests(false, 9000 * kMegabytes, 13350 * kMegabytes) && KeepsRests(false, 0, 0), "networks that rest need room, and more of it before they are kept again");
    Check(PercentBeside(66, 50, 12773 * kMegabytes, 13261 * kMegabytes, k4K) == 50 && PercentBeside(66, 50, 11000 * kMegabytes, 13261 * kMegabytes, k4K) == 66
        && PercentBeside(80, 50, 11772 * kMegabytes, 12700 * kMegabytes, k4K) == 62, "how far there is memory for two");
    SetMemory(12773 * kMegabytes, 13261 * kMegabytes);
    Check(!KeepsSpares(), "which the reading of the memory decides");
    SetMemory(9000 * kMegabytes, 13261 * kMegabytes, 0, 3000 * kMegabytes);
    Check(!KeepsSpares(), "with those that rest already");
    SetMemory(9000 * kMegabytes, 13261 * kMegabytes);
    Check(KeepsSpares(), "and again when there is");
    SetMemory(0, 0);
    Check(BesideBytes({2534, 1426}, k4K) > (680ull << 20) && BesideBytes({2534, 1426}, k4K) < (760ull << 20), "what another Ray Reconstruction takes");
    Check(PercentWithin(static_cast<int64_t>(Area(kHd)), k4K) == 50 && PercentWithin(-5, k4K) == 30 && PercentWithin(int64_t(1) << 40, k4K) == 100
        && BytesOf(Model{}) == 80 && BytesOf(Model{true, false, 0, false}) == 160 && BytesOf(Model{false}) == 10, "the size that some memory is enough for");
    {
        // A game that draws another size than its level says: hands off, and its questions keep DLSS's own answers.
        AskedGame game(Way::eLevel);
        game.throughPass = false;
        gAskedSize = kQhd;
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 60);
        game.Frames(EngineControl::kProveFrames + 10);
        Check(!gSetUps && gGameLevels.hundredths == 5700, "a size that is not the level's: left alone");
        Question(game.parameters, k4K, kMaxPerf);
        Check(game.parameters.Render() == kHd, "with DLSS's own answers for its textures");
    }
    {
        AskedGame game(Way::eFlag);
        game.Frames(10);
        Check(!gSetUps && Read().engine && Read().state == State::eNone && game.passes, "God of War: nothing changes by itself");
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 40);
        game.Frames(3);
        Check(!gSetUps && game.asks == 1, "DLSS is made for the pick first");
        game.Frames(10);
        Check(gSetUps == 1 && gAskedSize == Size{1536, 864} && game.made.size == gAskedSize && Read().state == State::eApplied, "then the game sets itself up with it, once");
        game.Frames(200);
        Check(gSetUps == 1 && !gFlag, "and goes on as before");
        SetRequested(static_cast<uint32_t>(Mode::eQuality), 0);
        game.Frames(20);
        Check(gSetUps == 2 && gAskedSize == kQhd && Read().state == State::eApplied, "one of DLSS's own modes with DLSS's own size");
        gAskedQuality = kMaxQuality;
        gFlag = 1;
        SetRequested(static_cast<uint32_t>(Mode::eCustom), 40);
        game.Frames(20);
        Check(gAskedSize == Size{1536, 864}, "the game's own change keeps the pick");
        // A menu pauses DLSS, and a change takes a while here.
        const unsigned before = gSetUps;
        gNow += 20'000'000;
        Tick();
        game.Frames(1);
        Check(gSetUps == before && gAskedSize == Size{1536, 864}, "a pause of DLSS changes nothing");
        SetRequested(0, 0);
        game.Frames(20);
        Check(gAskedSize == kQhd && Read().state == State::eNone, "and the way back leads to the game's own new size");
    }
    {
        // memory.1: God of War, 27 Dec 2026: 66 to 100 % a second after its first frame, before the memory was read, and a minute later it was full.
        AskedGame game(Way::eFlag);
        game.Frames(10, 0.4);
        SetDynamic(60.0, 30, 100);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        game.Frames(100, 0.4);
        Check(gAskedSize == kHd, "larger buffers wait for the first reading of the memory");
        SetMemory(6000ull << 20, 15000ull << 20);
        game.Frames(250, 0.4);
        const bool waits = gAskedSize == kHd;
        game.Frames(400, 0.4);
        Check(waits && gAskedSize == k4K, "and for some seconds after it");
        SetMemory(15200ull << 20, 15000ull << 20);
        game.Frames(200, 0.4);
        const Size less = gAskedSize;
        SetMemory(14700ull << 20, 15000ull << 20);
        game.Frames(600, 0.4);
        Check(less.width == 3534 && gAskedSize == less && Logged(L"92 % gives some back"), "over the limit it goes down a little, before the frames get long");
        SetMemory(0, 0);
    }
}

// stock.1: with each model, a preset that stands is the game's own way of running it.
void StockCases()
{
    const auto play = [](Model (*probe)() noexcept, Mode mode, uint32_t percent, int quality, Size size)
    {
        AskedGame game(asked_scale_policy::Way::eLevel);
        SetCostProbe(probe);
        SetMemory(8000ull << 20, 12700ull << 20);
        game.Frames(10);
        SetRequested(static_cast<uint32_t>(Mode::eQuality), 0);   // from a larger one, which leaves room
        game.Frames(200);
        SetRequested(static_cast<uint32_t>(mode), percent);
        game.Frames(200);
        const bool made = gAskedSize == size && game.made.size == size && game.made.quality == quality && Read().state == State::eApplied && !game.missed;
        const unsigned before = game.makes;
        game.Frames(3000);
        SetCostProbe(nullptr);
        SetMemory(0, 0);
        return made && game.makes == before;
    };
    constexpr auto large = []() noexcept { return Model{true, true, 12}; };                 // L, M
    constexpr auto reconstruction = []() noexcept { return Model{true, false, 0, false}; };
    Check(play(large, Mode::eBalanced, 0, kBalanced, {2227, 1252}) || play(large, Mode::eBalanced, 0, kBalanced, {2227, 1253}), "Balanced has a DLSS of its own size and mode, and keeps it");
    Check(play(large, Mode::ePerformance, 0, kMaxPerf, kHd), "so has Performance");
    Check(play(large, Mode::eUltraPerformance, 0, kUltraPerformance, {1280, 720}), "and Ultra Performance");
    Check(play(reconstruction, Mode::ePerformance, 0, kMaxPerf, kHd), "and Ray Reconstruction");
    {
        // The dynamic mode keeps its room.
        AskedGame game(asked_scale_policy::Way::eLevel);
        game.Frames(10, 0.9);
        SetDynamic(60.0, 50, 66);
        SetRequested(static_cast<uint32_t>(Mode::eDynamic), 0);
        game.Frames(600, 0.9);
        Check(game.made.size == kQhd && game.makes == 1, "in the dynamic mode one DLSS has room for its sizes");
    }
}

// lightsetup.1: God of War's render targets, and what its set-up does with them and with DLSS.
struct FakeObject final : IUnknown
{
    FakeObject() { ++alive; }
    ~FakeObject() { --alive; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --references;
        if (!left) delete this;
        return left;
    }
    ULONG references = 1;
    static inline int alive = 0;
};
using asked_scale_policy::RenderTarget;
RenderTarget gTable[8]{};
unsigned gWholeSwaps = 0, gMadeTargets = 0, gMadeDlss = 0, gReleasedDlss = 0, gWaits = 0;
uint32_t gOutputWidth = 3840, gOutputHeight = 2160;
int gMostAlive = 0;   // memory.1
Size gMadeSize{};
AskedGame* gLightGame = nullptr;
uint64_t __fastcall WholeSwap(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t fifth, uint64_t sixth) { gWholeSwaps += fifth == 5 && sixth == 6; return 0; }
uint64_t __fastcall MakeTarget(RenderTarget* target, const void*)
{
    ++gMadeTargets;
    target->flags |= 8;
    for (const size_t object : {0, 1, 3}) target->objects[object] = new FakeObject;
    gMostAlive = (std::max)(gMostAlive, FakeObject::alive);
    return 1;
}
void __fastcall Waits() { ++gWaits; }
void __fastcall Forgets() {}
// The table's first two are the swap chain's; three are as large as the picture that is rendered, one as the output.
void __fastcall Resized(uint32_t width, uint32_t height, uint32_t outputWidth, uint32_t outputHeight)
{
    for (uint32_t slot = 2; slot != 6; ++slot)
    {
        RenderTarget& target = gTable[slot];
        const uint32_t wantedWidth = slot == 5 ? outputWidth : width, wantedHeight = slot == 5 ? outputHeight : height;
        if (target.width == wantedWidth && target.height == wantedHeight) continue;
        for (void* const object : target.objects) if (object) static_cast<IUnknown*>(object)->Release();
        target = {};
        target.width = wantedWidth;
        target.height = wantedHeight;
        target.format = static_cast<uint8_t>(20 + slot);
        target.layers = 0x101;
        asked_scale::testing::CallCreate(&target);
    }
}
void(__fastcall* gResized)(uint32_t, uint32_t, uint32_t, uint32_t) = &Resized;

void LightSetUp()
{
    AskedGame& game = *gLightGame;
    // It asks for every mode, and takes the answer for its own.
    for (const int quality : {kUltraPerformance, kMaxPerf, kBalanced, kMaxQuality}) Question(game.parameters, k4K, quality);
    if (!ReleaseShared(Api::eD3D12, game.handle)) { Released(Api::eD3D12, game.handle); ++gReleasedDlss; }
    game.parameters.Set(NVSDK_NGX_Parameter_Width, gAskedSize.width);
    game.parameters.Set(NVSDK_NGX_Parameter_Height, gAskedSize.height);
    game.parameters.Set(NVSDK_NGX_Parameter_OutWidth, 3840u);
    game.parameters.Set(NVSDK_NGX_Parameter_OutHeight, 2160u);
    game.parameters.Set(NVSDK_NGX_Parameter_PerfQualityValue, gAskedQuality);
    game.handle = Share(Api::eD3D12, NVSDK_NGX_Feature_SuperSampling, &game.parameters);
    if (!game.handle)
    {
        ++gMadeDlss;
        dlss_quality::Create(Api::eD3D12, NVSDK_NGX_Feature_SuperSampling, &game.parameters, &game.handle, [&]() noexcept
        {
            gMadeSize = {game.parameters.Number(NVSDK_NGX_Parameter_Width), game.parameters.Number(NVSDK_NGX_Parameter_Height)};
            game.handle = reinterpret_cast<NVSDK_NGX_Handle*>(uintptr_t(0x2000) + gMadeDlss * 16);
            return NVSDK_NGX_Result_Success;
        });
        gFitsTextures &= Size{game.parameters.Number(NVSDK_NGX_Parameter_Width), game.parameters.Number(NVSDK_NGX_Parameter_Height)} == gAskedSize;
    }
    asked_scale::testing::CallSwap(3840, 2160, gAskedSize.width, gAskedSize.height);
}

void LightCases()
{
    {
        using namespace asked_scale_policy;
        const uint32_t half = RulesOf(1440, 720) & RulesOf(2560, 1280), eighth = RulesOf(1254, 157) & RulesOf(2228, 279), whole = RulesOf(1440, 2160);
        Check(BySize(half, 2228) == 1114 && BySize(eighth, 1210) == 152 && BySize(eighth, 2150) == 269 && !whole && !BySize(whole, 1080) && !RulesOf(1080, 0),
            "a render target's size follows the picture's");
    }
    {
        AskedGame game(asked_scale_policy::Way::eFlag);
        gLightGame = &game;
        gAfterAsking = &LightSetUp;
        game.ahead = false;   // DirectX 11
        SetCostProbe([]() noexcept { return Model{true, true}; });
        asked_scale::testing::AttachPicture({gTable, 6, &Waits, &Forgets, &gOutputWidth, &gOutputHeight, &gResized, &WholeSwap, &MakeTarget});
        Resized(1920, 1080, 3840, 2160);
        Check(FakeObject::alive == 12 && gMadeTargets == 4, "four render targets at the game's start");
        game.Frames(10);
        const auto pick = [&](uint32_t percent)
        {
            SetRequested(static_cast<uint32_t>(Mode::eCustom), percent);
            game.Frames(30);
            return gTable[2].width == gAskedSize.width && gTable[2].height == gAskedSize.height && Read().state == State::eApplied && !game.made.wanted;
        };
        Check(pick(56) && gSetUps == 1 && gAskedSize == Size{2150, 1210} && !gWholeSwaps && gWaits == 1, "a pick between two modes is one set-up, and the swap chain stays");
        Check(gMadeDlss == 1 && gMadeSize == kQhd && gFitsTextures && !gReleasedDlss, "DLSS is made with room, the game's parameters are its own again, and the one before waits");
        // warm.1: they are there before the game sets itself up.
        Check(asked_scale::testing::CameBack() == 3 && gMadeTargets == 7 && asked_scale::testing::KeptTargets() == 3 && FakeObject::alive == 21, "three targets are new, three are kept, the output's is the same");
        Check(pick(50) && gMadeDlss == 1 && gMadeTargets == 7 && gAskedSize == kHd, "back at a size there was: no target and no DLSS is made");
        Check(pick(60) && gMadeDlss == 1 && gMadeTargets == 10 && gAskedSize == Size{2304, 1296}, "another one in its room: only targets");
        Check(pick(67) && gAskedSize == Size{2574, 1448} && gMadeDlss == 2 && gMadeSize == Size{3072, 1728}, "the game draws even sizes, and beyond the room DLSS gets the next one");
        Check(pick(33) && gMadeDlss == 3 && gMadeSize == gAskedSize, "below half DLSS is made for the very size");
        // router.1: with L and M a feature that has rested breaks once its picture grows, and is not used again.
        Check(pick(60) && gMadeDlss == 4 && gMadeSize == kQhd && gMadeTargets == 16 && !gReleasedDlss, "and up again the targets are there, and DLSS is made anew");
        Check(game.passes && !gWholeSwaps && FakeObject::alive == 12 + 3 * static_cast<int>(asked_scale::testing::KeptTargets()), "every target is the game's or kept, once");
        // One at a time goes when its time is over, or there are more than two.
        const auto drops = [&]
        {
            unsigned count = 0;
            while (NVSDK_NGX_Handle* const spare = TakeSpare(Api::eD3D12))
            {
                Check(spare != game.handle && !ReleaseShared(Api::eD3D12, spare), "a spare one is released for good");
                Released(Api::eD3D12, spare);
                ++count;
            }
            return count;
        };
        Check(drops() == 2, "those that have rested for a second go, two stay");
        gNow += 100'000'000;
        Check(drops() == 2, "for a minute and a half");
        // No room for spares with the graphics memory full.
        SetMemory(15'000ull << 20, 15'280ull << 20);
        Check(MemoryTight() && pick(50) && gReleasedDlss == 1 && gMadeDlss == 5, "with little graphics memory left the game's DLSS goes at once");
        // memory.1: 1.1 GB for the render targets of 60 %, and 1.25 left: not beside those in use.
        SetMemory(14'000ull << 20, 15'280ull << 20);
        asked_scale::testing::DropTargets();
        gMostAlive = 0;
        Check(!MemoryTight() && pick(60) && gMostAlive == 12 && !asked_scale::testing::KeptTargets(), "without memory for both the game lets go of its own ones first");
        SetMemory(12'000ull << 20, 15'280ull << 20);
        gMostAlive = 0;
        Check(pick(50) && gMostAlive == 21 && asked_scale::testing::KeptTargets() == 3, "with it they are made beside them, as before");
        SetMemory(0, 0);
        // The game's own reasons: another output size, or its own menu.
        gFlag = 1;
        asked_scale::testing::Call(0, 0);
        Check(gWholeSwaps == 1 && !asked_scale::testing::KeptTargets(), "its own set-up is a whole one");
        Check(pick(56) && gWholeSwaps == 1, "and a pick after it a light one");
        SetRequested(0, 0);
        game.Frames(20);
        Check(gAskedSize == kHd && gTable[2].width == 1920 && Read().state == State::eNone && gWholeSwaps == 1, "as is the way back to the game's own quality");
        gAfterAsking = nullptr;
        gLightGame = nullptr;
        asked_scale::testing::DropTargets();
        for (RenderTarget& target : gTable)
        {
            for (void* const object : target.objects) if (object) static_cast<IUnknown*>(object)->Release();
            target = {};
        }
        Check(!FakeObject::alive, "nothing of it is left behind");
        SetCostProbe(nullptr);
    }
    // The goal of the dynamic mode with frame generation off.
    dynamic_resolution::GoalWatch watch;
    const auto same = [](dynamic_resolution::GoalWatch::Goal goal, uint32_t multiplier, bool hold) { return goal.multiplier == multiplier && goal.hold == hold; };
    Check(same(watch.Take(1, false, 1'000), 1, false) && same(watch.Take(6, false, 2'000), 6, false), "the goal counts with the multiplier");
    Check(same(watch.Take(1, false, 3'000), 6, true) && same(watch.Take(1, false, 21'900), 6, true) && same(watch.Take(1, false, 22'000), 1, false),
        "off in the game: the size waits a while, then the game's own frames count");
    Check(same(watch.Take(4, false, 30'000), 4, false) && same(watch.Take(1, true, 30'500), 1, false), "off in the menu: at once");
}

// Without an engine whose scale a pick moves, the dynamic mode is the game's own quality.
void DynamicElsewhereCases()
{
    Session(static_cast<uint32_t>(Mode::eDynamic));
    FakeParameters parameters = Runtime();
    Question(parameters, k4K, kMaxQuality);
    Check(parameters.Render() == kQhd && Read().state == State::eNone, "elsewhere the game keeps DLSS's answers");
}
}

int main()
{
    PolicyCases();
    AnswersCases();
    RateCases();
    TrialCases();
    StateCases();
    PercentCases();
    GapCases();
    RoomCases();
    ControlCases();
    UnrealCases();
    AskCases();
    StreamlineCases();
    CreateCases();
    PlayCases();
    LiveCases();
    SharedCases();
    AheadCases();
    SwitchingCases();
    MemoryLimitCases();
    SpillCases();
    DynamicRuleCases();
    DynamicCases();
    DynamicStepCases();
    DynamicRoomCases();
    DynamicFewCases();
    DynamicMemoryCases();
    DynamicElsewhereCases();
    RedCodeCases();
    RedScaleCases();
    AskedCodeCases();
    AskedCases();
    StockCases();
    LightCases();
    std::cout << checks - failures << '/' << checks << " checks passed\n";
    return failures ? 1 : 0;
}
