// DLSS Super Resolution and Ray Reconstruction
// detection and live preset switching. The pure tracker, then the production
// dlss_sr.cpp against a fake NGX runtime modelled on the 310.9.16 providers:
// typed parameter objects, one DRS preset read per provider when it initializes
// (cached for the session, and outranking every hint), hints read at each
// Create, and an exact Release ledger.
#include "dlss_sr.cpp"

#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "entry_detour_stub.h"

namespace
{
unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{
    ++checks;
    failures += !ok;
    std::cout << (ok ? "PASS " : "FAIL ") << text << '\n';
}

using namespace dlss_sr;

CreateKeys Keys(uint32_t width = 2560, uint32_t height = 1440, int32_t quality = 2)
{
    CreateKeys keys{};
    keys.present = CreateKeys::eRequired | CreateKeys::ePerfQuality | CreateKeys::eCreateFlags;
    keys.width = width;
    keys.height = height;
    keys.outWidth = 3840;
    keys.outHeight = 2160;
    keys.perfQuality = quality;
    keys.createFlags = 0x23;
    return keys;
}

CreateRecord Record(uintptr_t handle, uint32_t preset, uintptr_t parameters = 0x5000, Kind kind = Kind::eSuperResolution)
{
    CreateRecord record{};
    record.route = 1;
    record.handle = handle;
    record.parameters = parameters;
    record.kind = kind;
    record.keys = Keys();
    record.preset = preset;
    return record;
}

void TrackerCases()
{
    Tracker<4, 2> tracker;
    const CreateKeys keys = Keys();
    Check(tracker.Created(Record(0x100, kGameOrDriver), 0), "game SR Create recorded");
    Plan plan = tracker.Evaluate(1, 0x100, 0x5000, nullptr, kGameOrDriver, 10);
    Check(plan.action == Action::eForward && plan.handle == 0x100, "unchanged selection evaluates the game's handle");
    Check(tracker.Evaluate(1, 0x999, 0x5000, nullptr, kPresetK, 10).handle == 0x999,
        "an untracked (frame-generation) handle passes unchanged");
    Check(tracker.Running(Kind::eSuperResolution, 500) && !tracker.Running(Kind::eSuperResolution, 2000),
        "running only while evaluated within a second");

    Check(tracker.NeedsKeys(1, 0x100, kPresetK, false), "a new selection needs the create keys");
    Check(!tracker.NeedsKeys(1, 0x100, kPresetK, true), "no key reads while a driver override fixes the preset");
    Check(!tracker.NeedsKeys(1, 0x100, kRrPresetE, false), "an RR preset never reaches an SR feature");
    Check(tracker.Evaluate(1, 0x100, 0x5000, nullptr, kPresetK, 20).handle == 0x100,
        "keys not read: no re-create and no failure yet");
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetK, 30);
    Check(plan.action == Action::eRecreate && plan.preset == kPresetK, "same parameters and keys: re-create with K");
    Check(tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetK, 31).action == Action::eForward,
        "a concurrent Evaluate during the re-create keeps the current handle");
    bool adopted = false;
    Check(tracker.Recreated(1, 0x100, kPresetK, 0x200, 32, adopted) == 0x200 && adopted,
        "the replacement is adopted");
    plan = tracker.Evaluate(1, 0x100, 0x5000, nullptr, kPresetK, 40);
    Check(plan.handle == 0x200 && plan.action == Action::eForward, "later Evaluates reach the replacement");
    Check(tracker.Primary().activePreset == kPresetK && tracker.Primary().replaced, "status shows K on a replacement");

    // K -> M: the K replacement is retired, not released at once.
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetM, 50);
    Check(plan.action == Action::eRecreate && plan.preset == kPresetM, "K -> M re-creates");
    Check(tracker.Recreated(1, 0x100, kPresetM, 0x300, 51, adopted) == 0x300 && adopted, "M replacement adopted");
    Check(tracker.Read().retiredPending == 1, "the K replacement waits for release");
    std::array<uintptr_t, 4> due{};
    Check(tracker.DueRetired(60, due) == 0, "not released before later frames");
    for (int i = 0; i != 4; ++i) tracker.Evaluate(1, 0x100, 0x5000, nullptr, kPresetM, 70 + i);
    Check(tracker.DueRetired(100, due) == 0, "four frames but under 250 ms: still held");
    Check(tracker.DueRetired(400, due) == 1 && due[0] == 0x200, "four frames and 250 ms: released");

    // router.1: back to the game's own preset, which can be L or M: its feature has rested, and another one is made.
    Check(tracker.NeedsKeys(1, 0x100, kGameOrDriver, false), "the way back to game/driver needs the create keys too");
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 500);
    Check(plan.action == Action::eRecreate && plan.preset == kGameOrDriver, "back to game/driver: not the game's handle, which has rested");
    Check(tracker.Recreated(1, 0x100, kGameOrDriver, 0x350, 501, adopted) == 0x350 && adopted && tracker.Read().retiredPending == 1,
        "the M replacement is retired");

    // A driver override fixed at the provider's initialization: nothing to switch.
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetJ, 510, true);
    Check(plan.action == Action::eForward && plan.handle == 0x350
        && tracker.Primary().unavailable == Unavailable::eDriverOverride, "a cached NVIDIA app override blocks live switching");

    // Missing keys: no live switch, no retry until the selection changes.
    CreateKeys resized = Keys(1920, 1080);
    resized.present &= ~CreateKeys::eWidth;
    plan = tracker.Evaluate(1, 0x100, 0x5000, &resized, kPresetL, 600);
    Check(plan.action == Action::eForward && plan.handle == 0x350
        && tracker.Primary().unavailable == Unavailable::eParameters, "missing create keys: next Create only");
    Check(!tracker.NeedsKeys(1, 0x100, kPresetL, false), "the failed selection is not retried");
    plan = tracker.Evaluate(1, 0x100, 0x6000, &keys, kPresetM, 610);
    Check(plan.action == Action::eForward && tracker.Primary().unavailable == Unavailable::eParameters,
        "another parameter object: next Create only");
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetK, 620);
    Check(plan.action == Action::eRecreate, "a new selection is tried again");
    Check(tracker.Recreated(1, 0x100, kPresetK, 0, 621, adopted) == 0x350 && !adopted
        && tracker.Primary().unavailable == Unavailable::eCreateFailed && tracker.Read().recreateFailures == 1,
        "a refused Create keeps the current handle");

    // The game releases: every handle of ours first.
    std::array<uintptr_t, 9> ours{};
    const size_t count = tracker.Releasing(1, 0x100, ours);
    Check(count == 2 && ours[0] + ours[1] == 0x650, "game Release takes the replacement and the retired one with it");
    tracker.Released(1, 0x100, true);
    Check(tracker.Read().liveSr == 0 && tracker.Read().retiredPending == 0 && tracker.Read().releases == 1,
        "nothing tracked after the game's Release");
    Check(!tracker.Recreated(1, 0x100, kPresetK, 0x400, 700, adopted) && !adopted,
        "a re-create finishing after the game's Release is not adopted");
}

// dlssquality.2: the game renders at another size than its feature was made for.
void ReshapeCases()
{
    Tracker<4, 2> tracker;
    const CreateKeys keys = Keys();
    bool adopted = false;
    tracker.Created(Record(0x100, kGameOrDriver), 0);
    Check(!tracker.NeedsKeys(1, 0x100, kGameOrDriver, true), "no new size, no re-create");
    tracker.Reshape(1, 0x100, {1920, 1080, 0});
    Check(tracker.NeedsKeys(1, 0x100, kGameOrDriver, true), "a new size reads the create keys, whatever fixes the preset");
    Plan plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 10, true);
    Check(plan.action == Action::eRecreate && plan.reshape && plan.preset == kGameOrDriver && plan.creation.keys.width == 1920
        && plan.creation.keys.height == 1080 && plan.creation.keys.perfQuality == 0 && plan.creation.keys.outWidth == 3840,
        "the feature is made for the new size and mode, the rest as the game made it");
    Check(tracker.Recreated(1, 0x100, plan.preset, 0x200, 11, adopted) == 0x200 && adopted, "and evaluated");
    plan = tracker.Evaluate(1, 0x100, 0x5000, nullptr, kGameOrDriver, 12, true);
    Check(plan.action == Action::eForward && plan.handle == 0x200 && tracker.Primary().keys.width == 1920, "from then on");

    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetK, 13);
    Check(plan.action == Action::eRecreate && !plan.reshape && plan.preset == kPresetK && plan.creation.keys.width == 1920,
        "a preset change keeps the new size");
    tracker.Recreated(1, 0x100, kPresetK, 0x300, 14, adopted);
    std::array<uintptr_t, 4> due{};
    for (uint64_t i = 0; i != 6; ++i) tracker.Evaluate(1, 0x100, 0x5000, nullptr, kPresetK, 20 + i);
    Check(tracker.DueRetired(1000, due) == 1 && due[0] == 0x200, "the one before is released");

    tracker.Reshape(1, 0x100, {2560, 1440, -1});
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 1001);
    Check(plan.action == Action::eRecreate && plan.creation.keys.width == 2560 && tracker.Recreated(1, 0x100, plan.preset, 0x400, 1001, adopted) == 0x400,
        "back at the game's size and preset its own feature has rested, and another one is made");

    tracker.Reshape(1, 0x100, {1280, 720, 3});
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 1002);
    Check(tracker.Recreated(1, 0x100, plan.preset, 0, 1003, adopted) == 0x400 && !adopted, "DLSS refuses a size: the old feature goes on");
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 1004);
    Check(plan.action == Action::eForward && plan.handle == 0x400, "without trying it again every frame");

    // router.1: what K and Ray Reconstruction can do, L and M cannot.
    for (const uint32_t preset : {kPresetK, kPresetL})
    {
        Tracker<4, 2> rests;
        rests.Created(Record(0x100, preset), 0);
        rests.Reshape(1, 0x100, {1920, 1080, 0});
        rests.Evaluate(1, 0x100, 0x5000, &keys, preset, 10);
        rests.Recreated(1, 0x100, preset, 0x200, 11, adopted);
        rests.Reshape(1, 0x100, {2560, 1440, -1});
        plan = rests.Evaluate(1, 0x100, 0x5000, &keys, preset, 12);
        Check(preset == kPresetK ? plan.action == Action::eForward && plan.handle == 0x100 : plan.action == Action::eRecreate && plan.creation.keys.width == 2560,
            preset == kPresetK ? "with K the game's own feature serves again" : "with L it does not");
    }
    Check(ServesAgain(Kind::eRayReconstruction, kGameOrDriver) && ServesAgain(Kind::eSuperResolution, kPresetJ) && !ServesAgain(Kind::eSuperResolution, kPresetM)
        && !ServesAgain(Kind::eSuperResolution, kGameOrDriver), "Ray Reconstruction's does too, and DLSS's own choice can be L or M");

    // dlssquality.4: handed out again for a Create with another parameter object.
    Tracker<4, 2> shared;
    shared.Created(Record(0x100, kGameOrDriver), 0);
    shared.Shared(1, 0x100, 0x6000);
    plan = shared.Evaluate(1, 0x100, 0x6000, &keys, kPresetK, 10);
    Check(plan.action == Action::eRecreate && plan.creation.keys.width == 2560,
        "a feature handed out again is made again with the newer Create's parameters");
}

// dlssquality.6: a feature made ahead of a new size.
void PrepareCases()
{
    Tracker<4, 2> tracker;
    const CreateKeys keys = Keys();
    tracker.Created(Record(0x100, kGameOrDriver), 0);
    CreateRecord made{}, other{};
    uint64_t number = 0, next = 0;
    Check(tracker.Preparing(1, 0x100, {1920, 1080, 0}, kPresetL, false, 10, made, number) && number && made.preset == kPresetL
        && made.keys.width == 1920 && made.keys.height == 1080 && made.keys.perfQuality == 0 && made.keys.outWidth == 3840,
        "a feature for the next size is made as the game made its own, with the preset in use");
    Check(!tracker.Preparing(1, 0x100, {1280, 720, 3}, kPresetL, false, 11, other, next)
        && !tracker.Preparing(1, 0x900, {1280, 720, 3}, kPresetL, false, 11, other, next), "one at a time, for a feature of the game's");
    Check(tracker.Prepared(1, 0x100, number, made, 0x200, 12) && tracker.Read().retiredPending == 1, "it is kept");
    Plan plan = tracker.Evaluate(1, 0x100, 0x5000, nullptr, kGameOrDriver, 13);
    Check(plan.action == Action::eForward && plan.handle == 0x100, "and not used before its size comes");
    tracker.Reshape(1, 0x100, {1920, 1080, 0});
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetL, 14);
    Check(plan.action == Action::eForward && plan.handle == 0x200 && plan.preset == kPresetL
        && tracker.Primary().keys.width == 1920 && tracker.Primary().replaced, "then the frame takes it without a Create");

    tracker.Preparing(1, 0x100, {2560, 1440, 2}, kPresetL, false, 20, made, number);
    tracker.Prepared(1, 0x100, number, made, 0x300, 21);
    tracker.Reshape(1, 0x100, {1280, 720, 3});
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetL, 22);
    bool adopted = false;
    Check(plan.action == Action::eRecreate && plan.creation.keys.width == 1280
        && tracker.Recreated(1, 0x100, plan.preset, 0x400, 23, adopted) == 0x400, "another size than that is made in the frame");
    std::array<uintptr_t, 8> out{};
    for (uint64_t i = 0; i != 8; ++i) tracker.Evaluate(1, 0x100, 0x5000, nullptr, kPresetL, 30 + i);
    Check(tracker.DueRetired(1000, out) == 1 && out[0] == 0x200, "the replaced one goes, the one made ahead stays for now");
    Check(tracker.DueRetired(6000, out) == 0, "five seconds later nobody waits for it");
    for (uint64_t i = 0; i != 5; ++i) tracker.Evaluate(1, 0x100, 0x5000, nullptr, kPresetL, 6001 + i);
    Check(tracker.DueRetired(6500, out) == 1 && out[0] == 0x300, "and it goes too");

    tracker.Preparing(1, 0x100, {1920, 1080, 0}, kPresetL, false, 7000, made, number);
    Check(!tracker.Prepared(1, 0x100, number + 1, made, 0x500, 7001) && !tracker.Prepared(1, 0x100, number, made, 0, 7002),
        "a refused one is not kept");
    Check(tracker.Preparing(1, 0x100, {1920, 1080, 0}, kPresetL, false, 7003, made, number)
        && tracker.Prepared(1, 0x100, number, made, 0x500, 7004)
        && tracker.Preparing(1, 0x100, {1600, 900, 0}, kPresetL, false, 7005, made, number), "the next one replaces one nobody used");
    Check(tracker.Releasing(1, 0x100, out) == 2, "the game's Release takes ours along");
    tracker.Released(1, 0x100, true);
    Check(!tracker.Prepared(1, 0x100, number, made, 0x600, 7006) && tracker.Read().retiredPending == 0,
        "one that finishes after it is the caller's to release");
}

// reactive.1: the game's own feature while another one is in its place.
void DropNativeCases()
{
    Tracker<4, 2> tracker;
    const CreateKeys keys = Keys();
    bool adopted = false;
    tracker.Created(Record(0x100, kGameOrDriver), 0);
    Check(!tracker.DropNative(1, 0x100, 10'000), "not the one in use");
    tracker.Reshape(1, 0x100, {1280, 720, 3});
    tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 10'000);
    tracker.Recreated(1, 0x100, kGameOrDriver, 0x200, 10'000, adopted);
    Check(!tracker.DropNative(1, 0x100, 20'000) && tracker.DropsNative(1, 0x100), "nor before some frames without it");
    for (int n = 0; n != 5; ++n) tracker.Evaluate(1, 0x100, 0x5000, nullptr, kGameOrDriver, 20'000);
    Check(!tracker.DropNative(1, 0x100, 10'100) && tracker.DropNative(1, 0x100, 20'000) == 0x100 && tracker.NativeGone(1, 0x100)
        && !tracker.DropNative(1, 0x100, 30'000) && !tracker.DropsNative(1, 0x100), "then it goes, once");
    Check(tracker.Evaluate(1, 0x100, 0x5000, nullptr, kGameOrDriver, 20'010).handle == 0x200, "and the other one goes on");
}

// dlssquality.7: every feature goes at once, the game's own included.
void PurgeCases()
{
    Tracker<4, 2> tracker;
    const CreateKeys keys = Keys();
    std::array<uintptr_t, 16> out{};
    bool adopted = false;
    tracker.Created(Record(0x100, kGameOrDriver), 0);
    tracker.Reshape(1, 0x100, {1920, 1080, 0});
    tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 10);
    tracker.Recreated(1, 0x100, kGameOrDriver, 0x200, 11, adopted);
    tracker.Reshape(1, 0x100, {1600, 900, 0});
    tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 12);
    tracker.Recreated(1, 0x100, kGameOrDriver, 0x300, 13, adopted);
    CreateRecord made{};
    uint64_t number = 0;
    tracker.Preparing(1, 0x100, {1728, 972, 0}, kGameOrDriver, false, 14, made, number);
    Check(tracker.Purge(1, 0x100, 0x5000, keys, {1280, 720, 3}, out) == 0, "not while one is made on the mod's thread");
    tracker.Prepared(1, 0x100, number, made, 0x400, 15);
    Check(tracker.Purge(1, 0x100, 0x6000, keys, {1280, 720, 3}, out) == 0, "not when it could not be made again");
    tracker.Created(Record(0x700, kGameOrDriver, 0x7000, Kind::eRayReconstruction), 16);
    Check(tracker.Purge(1, 0x100, 0x5000, keys, {1280, 720, 3}, out) == 0 && !tracker.NativeGone(1, 0x100),
        "and not beside another feature of the game's");
    tracker.Released(1, 0x700, true);
    Check(tracker.Purge(1, 0x100, 0x5000, keys, {1280, 720, 3}, out) == 4 && out[0] == 0x100 && out[1] == 0x200 && out[2] == 0x400
        && out[3] == 0x300 && tracker.NativeGone(1, 0x100) && tracker.Read().retiredPending == 0,
        "otherwise the game's own, the replaced ones and the one in use go");
    Plan plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 20);
    Check(plan.action == Action::eRecreate && plan.creation.keys.width == 1280 && plan.creation.keys.perfQuality == 3,
        "and the same frame makes one for the size in use");
    Check(tracker.Recreated(1, 0x100, plan.preset, 0, 21, adopted) == 0 && !adopted, "refused, there is nothing to evaluate");
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kGameOrDriver, 22);
    Check(plan.action == Action::eRecreate && plan.creation.keys.width == 2560, "and the next frame tries the game's own size");
    Check(tracker.Recreated(1, 0x100, plan.preset, 0x100, 23, adopted) == 0x100 && adopted
        && tracker.Evaluate(1, 0x100, 0x5000, nullptr, kGameOrDriver, 24).handle == 0x100, "at an address NVIDIA hands out again");
    Check(tracker.Releasing(1, 0x100, out) == 1 && out[0] == 0x100 && tracker.NativeGone(1, 0x100),
        "the game's Release finds ours, and nothing else behind its handle");
    tracker.Released(1, 0x100, true);
    Check(!tracker.NativeGone(1, 0x100) && tracker.Read().liveSr == 0, "then the handle is free");
}

// dlssquality.8: another preset is made ahead, and the one there goes on until then.
void PresetAheadCases()
{
    Tracker<4, 2> tracker;
    const CreateKeys keys = Keys();
    tracker.Created(Record(0x100, kPresetL), 0);
    const auto evaluate = [&](uint32_t preset, uint64_t now) { return tracker.Evaluate(1, 0x100, 0x5000, &keys, preset, now, false, true); };
    Shape shape{};
    CreateRecord made{};
    uint64_t number = 0;
    bool adopted = false;
    Plan plan = evaluate(kPresetM, 10);
    Check(plan.action == Action::eForward && plan.handle == 0x100 && plan.preset == kPresetL && tracker.OtherPreset(1, 0x100, kPresetM),
        "a newly picked preset does not hold the frame up");
    Check(tracker.TakePreset(1, 0x100, shape) && shape == Shape{2560, 1440, 2} && !tracker.TakePreset(1, 0x100, shape),
        "it is made for the size there is, once");
    Check(tracker.Preparing(1, 0x100, shape, kPresetM, false, 11, made, number) && made.preset == kPresetM, "with that preset");
    plan = evaluate(kPresetM, 12);
    Check(plan.handle == 0x100 && !tracker.TakePreset(1, 0x100, shape), "one at a time");
    tracker.Prepared(1, 0x100, number, made, 0x200, 13);
    plan = evaluate(kPresetM, 14);
    Check(plan.action == Action::eForward && plan.handle == 0x200 && plan.preset == kPresetM && !tracker.OtherPreset(1, 0x100, kPresetM),
        "and taken when it is there");
    Check(evaluate(kPresetL, 15).handle == 0x200 && tracker.OtherPreset(1, 0x100, kPresetL), "back at the game's own, which has rested: one is made ahead as well");
    evaluate(kPresetK, 16);
    tracker.TakePreset(1, 0x100, shape);
    tracker.Preparing(1, 0x100, shape, kPresetK, false, 17, made, number);
    tracker.Prepared(1, 0x100, number, made, 0, 18);
    plan = evaluate(kPresetK, 19);
    Check(plan.action == Action::eRecreate && plan.preset == kPresetK && tracker.Recreated(1, 0x100, kPresetK, 0x300, 20, adopted) == 0x300,
        "one that could not be made ahead is made in the frame");
    evaluate(kPresetJ, 21);
    tracker.NotAhead(1, 0x100, kPresetJ);
    Check(evaluate(kPresetJ, 22).action == Action::eRecreate, "and so is one that could not be started");
}

void KindCases()
{
    Tracker<4, 1> tracker;
    const CreateKeys keys = Keys();
    tracker.Created(Record(0x100, kGameOrDriver), 0);
    tracker.Created(Record(0x700, kGameOrDriver, 0x7000, Kind::eRayReconstruction), 0);
    Kind kind{};
    Check(tracker.Tracked(1, 0x700, &kind) && kind == Kind::eRayReconstruction, "the feature's kind is known");
    // feeddlss5.1: DLSS 5 takes a feature it missed at Create with the keys it was made with.
    CreateKeys made{};
    Check(tracker.KeysOf(1, 0x100, made) && made == keys && made.Complete(), "a tracked feature's keys are known");
    made = CreateKeys{};
    Check(!tracker.KeysOf(1, 0x900, made) && !tracker.KeysOf(2, 0x100, made) && !made.present,
        "no keys for a handle, or a route, that is not tracked");
    Check(tracker.Evaluate(1, 0x700, 0x7000, &keys, kPresetK, 5).action == Action::eForward,
        "an SR preset never reaches a Ray Reconstruction feature");
    Check(tracker.Running(Kind::eRayReconstruction, 10) && tracker.Read().liveRr == 1 && tracker.Read().rrCreates == 1,
        "Ray Reconstruction detected");
    Plan plan = tracker.Evaluate(1, 0x700, 0x7000, &keys, kRrPresetE, 6);
    Check(plan.action == Action::eRecreate && plan.preset == kRrPresetE, "an RR preset re-creates the RR feature");
    bool adopted = false;
    Check(tracker.Recreated(1, 0x700, kRrPresetE, 0x800, 7, adopted) == 0x800 && adopted
        && tracker.Primary(Kind::eRayReconstruction).activePreset == kRrPresetE
        && tracker.Primary(Kind::eSuperResolution).activePreset == kGameOrDriver,
        "RR and SR keep separate presets");

    tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetK, 10);
    tracker.Recreated(1, 0x100, kPresetK, 0x200, 10, adopted);
    tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetM, 20);
    tracker.Recreated(1, 0x100, kPresetM, 0x300, 20, adopted);
    Check(adopted && tracker.Read().retiredPending == 1, "one retired handle fills the table");
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kPresetL, 30);
    Check(plan.action == Action::eForward && plan.handle == 0x300
        && tracker.Primary().unavailable == Unavailable::eCapacity, "no third feature while one waits for release");

    Tracker<1, 1> full;
    full.Created(Record(0x100, kGameOrDriver), 0);
    Check(!full.Created(Record(0x200, kGameOrDriver), 0) && full.Read().overflow, "a full table reports overflow");
    Check(full.Created(Record(0x100, kPresetK), 0) && full.Read().liveSr == 1,
        "a recycled address replaces its stale record");
}

void DrsCases()
{
    dlssg_preset::Setting setting{};
    setting.version = dlssg_preset::kSettingVersion;
    setting.id = kDrsPresetSetting;
    setting.current.dword = kDrsLatest;
    uint32_t value = 0;
    Check(DriverValue(kDrsPresetSetting, dlssg_preset::kOk, setting, value) && value == kDrsLatest,
        "a value set in the profile is the driver's answer");
    setting.location = 1;
    Check(!DriverValue(kDrsPresetSetting, dlssg_preset::kOk, setting, value),
        "an inherited value is not one the provider accepts");
    Check(!DriverValue(kDrsPresetSetting, dlssg_preset::kSettingNotFound, setting, value), "no setting, no value");
    int32_t answer = dlssg_preset::kOk;
    Check(!SuppressDrsRead(kDrsPresetSetting, dlssg_preset::kOk, kGameOrDriver, answer) && answer == dlssg_preset::kOk,
        "game/driver keeps the driver's answer");
    Check(SuppressDrsRead(kDrsPresetSetting, dlssg_preset::kOk, kPresetK, answer)
        && answer == dlssg_preset::kSettingNotFound, "a selected SR preset answers not set");
    answer = dlssg_preset::kOk;
    Check(!SuppressDrsRead(kDrsRrPresetSetting, dlssg_preset::kOk, kPresetK, answer) && answer == dlssg_preset::kOk,
        "an SR preset never answers the RR key");
    Check(SuppressDrsRead(kDrsRrPresetSetting, dlssg_preset::kOk, kRrPresetF, answer)
        && answer == dlssg_preset::kSettingNotFound, "a selected RR preset answers the RR key not set");
    answer = dlssg_preset::kOk;
    Check(!SuppressDrsRead(dlssg_preset::kSettingId, dlssg_preset::kOk, kPresetK, answer) && answer == dlssg_preset::kOk,
        "the DLSS-G key is never touched");
    Kind kind{};
    Check(KindForDrsKey(kDrsPresetSetting, kind) && kind == Kind::eSuperResolution
        && KindForDrsKey(kDrsRrPresetSetting, kind) && kind == Kind::eRayReconstruction
        && !KindForDrsKey(dlssg_preset::kSettingId, kind), "SR 0x10E41DF3 and RR 0x10E41DF7 keys");
    Check(FixedByDriver(true, true, kDrsLatest, false) && !FixedByDriver(true, true, kDrsLatest, true)
        && !FixedByDriver(true, false, 0, false) && !FixedByDriver(false, true, 11, false)
        && !FixedByDriver(true, true, 0, false), "fixed only by an observed, unsuppressed, nonzero driver value");
    Check(IsValidSelection(0) && IsValidSelection(10) && IsValidSelection(13) && !IsValidSelection(9)
        && !IsValidSelection(14) && !IsValidSelection(kDrsLatest) && !IsValidSelection(kRrPresetE),
        "SR selections: game/driver and J..M only");
    Check(IsValidRrSelection(0) && IsValidRrSelection(4) && IsValidRrSelection(6) && !IsValidRrSelection(3)
        && !IsValidRrSelection(7) && !IsValidRrSelection(kPresetK), "RR selections: game/driver and D..F only");
}

// --- fake NGX runtime -------------------------------------------------------

struct FakeParameters final : NVSDK_NGX_Parameter
{
    enum class Type { eUnsigned, eSigned, eOther };
    struct Value { Type type; uint64_t bits; };
    std::map<std::string, Value> values;
    const char* refuseKey = nullptr;
    uint32_t refuseNumber = 0;

    void Set(const char* name, unsigned long long value) override { values[name] = {Type::eOther, value}; }
    void Set(const char* name, float) override { values[name] = {Type::eOther, 0}; }
    void Set(const char* name, double) override { values[name] = {Type::eOther, 0}; }
    void Set(const char* name, unsigned int value) override
    {if(refuseKey&&strcmp(name,refuseKey)==0&&value==refuseNumber)return;values[name] = {Type::eUnsigned, value};}
    void Set(const char* name, int value) override { values[name] = {Type::eSigned, static_cast<uint32_t>(value)}; }
    void Set(const char* name, ID3D11Resource*) override { values[name] = {Type::eOther, 0}; }
    void Set(const char* name, ID3D12Resource*) override { values[name] = {Type::eOther, 0}; }
    void Set(const char* name, void*) override { values[name] = {Type::eOther, 0}; }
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
    NVSDK_NGX_Result Get(const char*, void**) const override { return NVSDK_NGX_Result_Fail; }
    void Reset() override { values.clear(); }

    bool Has(const char* name, Type type, uint32_t value) const
    {
        const auto found = values.find(name);
        return found != values.end() && found->second.type == type && found->second.bits == value;
    }
};

// The 310.9.16 providers: at initialization one DRS read per profile (the
// application profile, then the global one), the first value set in its own
// profile cached for the session; at each Create that value, else the hint.
// RR without a hint, and RR "latest", use F.
const HMODULE kProvider = reinterpret_cast<HMODULE>(0x7000'0000);
const HMODULE kStranger = reinterpret_cast<HMODULE>(0x6000'0000);
bool TestProvider(HMODULE module) noexcept { return module == kProvider; }

struct ProviderCreate { uintptr_t handle = 0; Kind kind{}; uint32_t preset = 0; uint32_t hintSeen = 0; CreateKeys keys{}; };
struct ProviderState
{
    int32_t appResult = dlssg_preset::kSettingNotFound;
    int32_t globalResult = dlssg_preset::kSettingNotFound;
    uint32_t driverValue = 0;
    bool cached = false;
    uint32_t drs = 0;
};
std::vector<ProviderCreate> gProviderCreates;
std::set<uintptr_t> gLiveHandles;
std::vector<uintptr_t> gReleased;
unsigned gBadReleases = 0;
ProviderState gProviders[2];
bool gRefuseCreate = false;
// RR preset F needs driver 580 or newer; an older driver fails the Create.
bool gOldDriver = false;
uint64_t gNow = 1000;
uint64_t TestClock() noexcept { return gNow; }

ProviderState& Provider(Kind kind) { return gProviders[kind == Kind::eSuperResolution ? 0 : 1]; }

int32_t ProviderDrsRead(Kind kind, int32_t driverResult)
{
    ProviderState& provider = Provider(kind);
    const uint32_t key = kind == Kind::eSuperResolution ? kDrsPresetSetting : kDrsRrPresetSetting;
    dlssg_preset::Setting setting{};
    setting.version = dlssg_preset::kSettingVersion;
    if (driverResult == dlssg_preset::kOk)
    {
        setting.id = key;
        setting.current.dword = provider.driverValue;
    }
    const int32_t result = FilterDrsRead(key, driverResult, &setting, true, kProvider);
    if (result == dlssg_preset::kOk && setting.location == 0) provider.drs = setting.current.dword;
    return result;
}

void ProviderInitialize(Kind kind)
{
    ProviderState& provider = Provider(kind);
    provider.cached = true;
    provider.drs = 0;
    if (ProviderDrsRead(kind, provider.appResult) != dlssg_preset::kOk) ProviderDrsRead(kind, provider.globalResult);
}

uint32_t HintOf(const NVSDK_NGX_Parameter* parameters, const char* name)
{
    unsigned int hint = 0;
    int signedHint = 0;
    if (parameters->Get(name, &hint) != NVSDK_NGX_Result_Success
        && parameters->Get(name, &signedHint) == NVSDK_NGX_Result_Success)
        hint = static_cast<unsigned int>(signedHint);
    return hint;
}

bool gSilentSelector = false;   // a DLSS version whose selector is not known

NVSDK_NGX_Result NVSDK_CONV FakeCreate(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature feature,
    const NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** output)
{
    if (gRefuseCreate) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    const Kind kind = feature == NVSDK_NGX_Feature_SuperSampling ? Kind::eSuperResolution : Kind::eRayReconstruction;
    ProviderState& provider = Provider(kind);
    if (!provider.cached) ProviderInitialize(kind);
    ProviderCreate create{};
    create.kind = kind;
    create.keys = ReadKeys(parameters);
    if (kind == Kind::eSuperResolution)
    {
        create.hintSeen = HintOf(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality);
        create.preset = provider.drs == kDrsLatest ? kPresetK : provider.drs ? provider.drs : create.hintSeen;
    }
    else
    {
        create.hintSeen = HintOf(parameters, "RayReconstruction.Hint.Render.Preset.Quality");
        create.preset = provider.drs == kDrsLatest ? kRrPresetF : provider.drs ? provider.drs
            : create.hintSeen ? create.hintSeen : kRrPresetF;
        if (create.preset == kRrPresetF && gOldDriver) return NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    }
    // presetletter.1: its selector is asked for every mode, and its hook hears each answer.
    if (!gSilentSelector)
    {
        const uint32_t other = create.preset == kPresetL ? kPresetM : kPresetL;
        const auto& names = HintNamesFor(kind);
        for (size_t i = 0; i != names.size(); ++i)
            dlss_sr_override::NoteChoice(kind, names[i], i == static_cast<size_t>(HintKey::eQuality) ? &create.preset : &other);
    }
    // NVSDK_NGX_Handle is opaque to applications; the fake owns 8 bytes per handle.
    static uint64_t next = 1;
    auto* handle = reinterpret_cast<NVSDK_NGX_Handle*>(new uint64_t{next++});
    create.handle = reinterpret_cast<uintptr_t>(handle);
    gProviderCreates.push_back(create);
    gLiveHandles.insert(create.handle);
    *output = handle;
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result NVSDK_CONV FakeRelease(NVSDK_NGX_Handle* handle)
{
    const auto value = reinterpret_cast<uintptr_t>(handle);
    if (!gLiveHandles.erase(value)) { ++gBadReleases; return NVSDK_NGX_Result_FAIL_FeatureNotFound; }
    gReleased.push_back(value);
    delete reinterpret_cast<uint64_t*>(handle);
    return NVSDK_NGX_Result_Success;
}

FakeParameters GameParameters(Kind kind = Kind::eSuperResolution)
{
    FakeParameters parameters;
    parameters.Set(NVSDK_NGX_Parameter_Width, 2560u);
    parameters.Set(NVSDK_NGX_Parameter_Height, 1440u);
    parameters.Set(NVSDK_NGX_Parameter_OutWidth, 3840u);
    parameters.Set(NVSDK_NGX_Parameter_OutHeight, 2160u);
    parameters.Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    parameters.Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    parameters.Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxQuality));
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, 0x23);
    if (kind == Kind::eSuperResolution)
    {
        // The game's own hint, set as a signed int (UE style); others absent.
        parameters.Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, 10);
    }
    else
    {
        parameters.Set("DLSS.Denoise.Mode", 1);
        parameters.Set("DLSS.Roughness.Mode", 0u);
        parameters.Set("DLSS.Use.HW.Depth", 1u);
        parameters.Set("RayReconstruction.Hint.Render.Preset.Quality", 4);
    }
    return parameters;
}

void Session(int32_t appResult, int32_t globalResult, uint32_t driverValue, Kind kind = Kind::eSuperResolution)
{
    testing::Reset();
    testing::SetClock(&TestClock);
    testing::SetProviderCheck(&TestProvider);
    gDrsHookReady.store(true);   // as after PrepareForDevice or PrepareForVulkan, which come before the provider's reads
    gProviderCreates.clear(); gLiveHandles.clear(); gReleased.clear();
    gBadReleases = 0;
    for (auto& provider : gProviders) provider = {};
    Provider(kind).appResult = appResult;
    Provider(kind).globalResult = globalResult;
    Provider(kind).driverValue = driverValue;
    gRefuseCreate = false;
    gOldDriver = false;
}

auto* const kCommand = reinterpret_cast<ID3D12GraphicsCommandList*>(0x1234);

// V1.8.1: the read hook in place for a DirectX 11 game's NGX start, whose Creates get no hint of ours: a preset picked in
// the menu leaves the NVIDIA app's alone there, and takes over as before once the hook is ready for our Creates.
void HookOfAnotherApiCases()
{
    for (const Kind kind : {Kind::eSuperResolution, Kind::eRayReconstruction})
    {
        Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest, kind);
        gDrsHookReady.store(false);
        SetRequested(kPresetK);
        SetRequestedRr(kRrPresetE);
        ProviderInitialize(kind);
        Check(Provider(kind).drs == kDrsLatest, "hook not ready for our Creates: the driver's preset stands");
        gDrsHookReady.store(true);
        ProviderInitialize(kind);
        Check(Provider(kind).drs == 0, "hook ready: the driver's preset gives way to the menu's");
    }
}

// presetletter.1: the preset DLSS took is known under Game / driver too, for the feature that is evaluated.
void PresetInUseCases()
{
    for (const Kind kind : {Kind::eSuperResolution, Kind::eRayReconstruction})
    {
        const bool sr = kind == Kind::eSuperResolution;
        const auto feature = sr ? NVSDK_NGX_Feature_SuperSampling : NVSDK_NGX_Feature_RayReconstruction;
        const auto inUse = [&] { const auto view = Read(); return sr ? view.presetInUse : view.rrPresetInUse; };
        const auto active = [&] { const auto view = Read(); return (sr ? view.primary : view.rrPrimary).activePreset; };
        FakeParameters parameters = GameParameters(kind);
        NVSDK_NGX_Handle* game = nullptr;

        Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest, kind);
        SetRequested(kGameOrDriver);
        SetRequestedRr(kGameOrDriver);
        Check(!inUse(), "preset in use: none before DLSS starts");
        Create(0, &FakeCreate, kCommand, feature, &parameters, &game);
        Check(inUse() == (sr ? kPresetK : kRrPresetF) && !active(), "preset in use: the letter behind the NVIDIA app's latest");
        BeforeRelease(0, &FakeRelease, game);
        AfterRelease(0, game, FakeRelease(game));
        Check(!inUse(), "preset in use: gone with its feature");

        Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0, kind);
        SetRequested(kGameOrDriver);
        SetRequestedRr(kGameOrDriver);
        Create(0, &FakeCreate, kCommand, feature, &parameters, &game);
        const uint32_t hint = sr ? kPresetJ : kRrPresetD, picked = sr ? kPresetM : kRrPresetE;
        Check(inUse() == hint && !active(), "preset in use: the game's own hint");
        SetRequested(kPresetM);
        SetRequestedRr(kRrPresetE);
        Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
        Check(active() == picked && inUse() == picked, "preset in use: follows a live change");
        SetRequested(kGameOrDriver);
        SetRequestedRr(kGameOrDriver);
        Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
        Check(!active() && inUse() == hint, "preset in use: and the way back to Game / driver");
        BeforeRelease(0, &FakeRelease, game);
        AfterRelease(0, game, FakeRelease(game));

        gSilentSelector = true;
        Create(0, &FakeCreate, kCommand, feature, &parameters, &game);
        Check(!inUse(), "preset in use: unknown with a version that does not say, not guessed");
        gSilentSelector = false;
        BeforeRelease(0, &FakeRelease, game);
        AfterRelease(0, game, FakeRelease(game));
    }
}

// Preset selected at game start, NVIDIA app "latest" set globally: the
// provider's read is answered "not set", and the hints switch live.
void SelectedAtStartCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest);
    FakeParameters parameters = GameParameters();
    const auto* fg = reinterpret_cast<const NVSDK_NGX_Handle*>(0xF000);
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, fg, &parameters) == fg, "no SR: Evaluate passes through");

    static uint32_t loaderCalls = 0;
    SetInitialSelectionLoader([]() noexcept -> uint32_t { ++loaderCalls; return kPresetK; });
    NVSDK_NGX_Handle* game = nullptr;
    Check(Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game)
        == NVSDK_NGX_Result_Success && game, "SR Create succeeds");
    Check(loaderCalls == 1 && Requested() == kPresetK, "the saved selection loads at the first SR use");
    Snapshot snapshot = Read();
    Check(snapshot.sr.observed && snapshot.sr.suppressed && snapshot.sr.driverValueValid
        && snapshot.sr.driverValue == kDrsLatest && !snapshot.sr.fixedByDriver && snapshot.sr.suppressedReads == 2,
        "the provider's app and global reads were answered not set; the driver's latest is recorded");
    Check(gProviderCreates.back().preset == kPresetK && gProviderCreates.back().hintSeen == kPresetK,
        "the provider uses the K hint, not the NVIDIA app override");
    Check(parameters.Has(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, FakeParameters::Type::eSigned, 10),
        "the game's signed hint is restored after the Create");
    Check(parameters.Has(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, FakeParameters::Type::eUnsigned, 0),
        "an absent hint reads as default afterwards");
    Check(snapshot.detected && !snapshot.rrDetected && snapshot.counters.liveSr == 1
        && snapshot.primary.activePreset == kPresetK && snapshot.primary.gameHint == kPresetJ
        && snapshot.primary.keys.width == 2560 && snapshot.primary.keys.perfQuality == 2,
        "status: SR detected, K, the game's own hint J, 2560x1440 Quality");

    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game,
        "same selection: the game's handle");
    Check(Read().running, "running after an Evaluate");

    SetRequested(kPresetM);
    const auto* replacement = Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
    Check(replacement != game && gProviderCreates.size() == 2 && gProviderCreates.back().preset == kPresetM,
        "a live change re-creates with M inside the game's Evaluate, and the provider uses M");
    Check(gLiveHandles.count(reinterpret_cast<uintptr_t>(game)) == 1, "the game's handle stays alive");
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == replacement,
        "later Evaluates reach the M feature");

    SetRequested(kPresetL);
    const auto* third = Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
    Check(third != replacement && gProviderCreates.back().preset == kPresetL && gReleased.empty(),
        "M -> L: the M feature is held for a few frames");
    for (int i = 0; i != 4; ++i) Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
    Check(gReleased.empty(), "four frames inside 250 ms: still held");
    gNow += 300;
    Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
    Check(gReleased.size() == 1 && gReleased[0] == reinterpret_cast<uintptr_t>(replacement),
        "then released on the render thread through the route's Release");

    SetRequested(kGameOrDriver);
    const auto* plain = Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
    Check(plain != game && gProviderCreates.back().preset == kPresetJ && gProviderCreates.back().hintSeen == kPresetJ,
        "game/driver re-creates with the game's own hint");

    SetRequested(kPresetK);
    const size_t creates = gProviderCreates.size();
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game
        && gProviderCreates.size() == creates, "back to the game's K handle without a Create");

    SetRequested(kPresetM);
    FakeParameters other = GameParameters();
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &other) == game
        && Read().primary.unavailable == Unavailable::eParameters && gProviderCreates.size() == creates,
        "an Evaluate with another parameter object does not re-create");

    SetRequested(kPresetJ);
    gRefuseCreate = true;
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game
        && Read().primary.unavailable == Unavailable::eCreateFailed, "a refused re-create keeps the game's handle");
    gRefuseCreate = false;
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game,
        "the refused selection is not retried every frame");

    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    Check(gLiveHandles.empty() && gBadReleases == 0, "the game's Release leaves no feature alive, none twice");
    snapshot = Read();
    Check(snapshot.counters.liveSr == 0 && snapshot.counters.retiredPending == 0 && !snapshot.running,
        "nothing tracked after the game's Release");
}

// Ray Reconstruction: its own selection, hints, DRS key and live switching.
void RayReconstructionCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest, Kind::eRayReconstruction);
    SetRequested(kPresetK);
    SetRequestedRr(kRrPresetE);
    FakeParameters parameters = GameParameters(Kind::eRayReconstruction);
    NVSDK_NGX_Handle* game = nullptr;
    Check(Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_RayReconstruction, &parameters, &game)
        == NVSDK_NGX_Result_Success && game, "RR Create succeeds");
    Snapshot snapshot = Read();
    Check(snapshot.rr.observed && snapshot.rr.suppressed && snapshot.rr.driverValue == kDrsLatest
        && !snapshot.sr.observed, "the RR provider's own key was answered not set");
    Check(gProviderCreates.back().preset == kRrPresetE && gProviderCreates.back().hintSeen == kRrPresetE,
        "the RR provider uses the E hint");
    Check(parameters.Has("RayReconstruction.Hint.Render.Preset.Quality", FakeParameters::Type::eSigned, 4)
        && !parameters.Has(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, FakeParameters::Type::eUnsigned, kPresetK),
        "only the RR hints are set, and the game's RR hint is restored");
    Check(snapshot.rrDetected && !snapshot.detected && snapshot.rrPrimary.activePreset == kRrPresetE
        && snapshot.rrPrimary.gameHint == kRrPresetD && snapshot.rrPrimary.keys.useHwDepth == 1,
        "status: RR detected, E, the game's own hint D");
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game && Read().rayReconstructionRunning,
        "RR runs");

    SetRequestedRr(kRrPresetF);
    const auto* replacement = Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
    Check(replacement != game && gProviderCreates.back().kind == Kind::eRayReconstruction
        && gProviderCreates.back().preset == kRrPresetF, "a live RR change re-creates the RR feature with F");
    FakeParameters changed = GameParameters(Kind::eRayReconstruction);
    changed.Set("DLSS.Use.HW.Depth", 0u);
    SetRequestedRr(kRrPresetE);
    const size_t creates = gProviderCreates.size();
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game
        && gProviderCreates.size() == creates && Read().rrPrimary.activePreset == kRrPresetE,
        "back to the game's E handle without a Create");
    SetRequestedRr(kRrPresetF);
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &changed) == game
        && Read().rrPrimary.unavailable == Unavailable::eParameters, "a changed RR create key: next Create only");

    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    Check(gLiveHandles.empty() && gBadReleases == 0, "RR released cleanly");

    // Driver 579: the provider refuses F at the game's Create; the game gets its own.
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0, Kind::eRayReconstruction);
    SetRequestedRr(kRrPresetF);
    gOldDriver = true;
    FakeParameters older = GameParameters(Kind::eRayReconstruction);
    Check(Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_RayReconstruction, &older, &game)
        == NVSDK_NGX_Result_Success && game && gProviderCreates.back().preset == kRrPresetD
        && Read().createRetries == 1 && Read().rrPrimary.activePreset == kGameOrDriver,
        "a Create refused with the selection is retried with the game's hints");
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
}

// Game/driver at game start with an NVIDIA app override: the provider caches it,
// and a later selection is reported as needing a restart instead of re-creating.
void DriverFixedCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest);
    SetRequested(kGameOrDriver);
    FakeParameters parameters = GameParameters();
    NVSDK_NGX_Handle* game = nullptr;
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    Snapshot snapshot = Read();
    Check(snapshot.sr.observed && !snapshot.sr.suppressed && snapshot.sr.fixedByDriver
        && gProviderCreates.back().preset == kPresetK, "game/driver at start: the provider caches the NVIDIA app's latest");
    Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
    SetRequested(kPresetM);
    const size_t creates = gProviderCreates.size();
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game
        && gProviderCreates.size() == creates && Read().primary.unavailable == Unavailable::eDriverOverride,
        "no pointless re-create; status asks for a restart");
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    Check(gLiveHandles.empty() && gBadReleases == 0, "released cleanly");

    Session(dlssg_preset::kOk, dlssg_preset::kSettingNotFound, kPresetL);
    SetRequested(kGameOrDriver);
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    snapshot = Read();
    Check(snapshot.sr.fixedByDriver && snapshot.sr.driverValue == kPresetL && snapshot.sr.reads == 1
        && gProviderCreates.back().preset == kPresetL, "an app-profile L override is cached from the first read");
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
}

// No NVIDIA app override: game/driver at start still switches live.
void NoOverrideCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0);
    SetRequested(kGameOrDriver);
    FakeParameters parameters = GameParameters();
    NVSDK_NGX_Handle* game = nullptr;
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    Check(!Read().sr.fixedByDriver && gProviderCreates.back().preset == kPresetJ, "no override: the game's J hint");
    SetRequested(kPresetK);
    const auto* replacement = Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
    Check(replacement != game && gProviderCreates.back().preset == kPresetK, "game/driver at start, then K live");

    dlssg_preset::Setting setting{};
    setting.version = dlssg_preset::kSettingVersion;
    const uint64_t reads = Read().sr.reads;
    Check(FilterDrsRead(kDrsPresetSetting, dlssg_preset::kSettingNotFound, &setting, true, kStranger)
        == dlssg_preset::kSettingNotFound && Read().sr.reads == reads && Read().drsNotProvider == 1,
        "a read from a module that is no NGX provider is untouched");
    Check(FilterDrsRead(kDrsPresetSetting, dlssg_preset::kOk, &setting, false, kProvider) == dlssg_preset::kOk
        && Read().drsNotWritable == 1, "a provider read without an owned buffer is untouched");
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    Check(gLiveHandles.empty() && gBadReleases == 0, "released cleanly");
}

void ConcurrencyCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0);
    FakeParameters parameters = GameParameters();
    FakeParameters rrParameters = GameParameters(Kind::eRayReconstruction);
    SetRequested(kPresetK);
    SetRequestedRr(kRrPresetE);
    NVSDK_NGX_Handle* game = nullptr;
    NVSDK_NGX_Handle* rr = nullptr;
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_RayReconstruction, &rrParameters, &rr);
    std::atomic<bool> stop{false};
    std::thread selector([&]
    {
        const uint32_t presets[]{kPresetK, kPresetM, kPresetL, kGameOrDriver, kPresetJ};
        const uint32_t rrPresets[]{kRrPresetE, kRrPresetF, kGameOrDriver, kRrPresetD};
        for (unsigned i = 0; !stop.load(); ++i)
        {
            SetRequested(presets[i % 5]);
            SetRequestedRr(rrPresets[i % 4]);
            std::this_thread::yield();
        }
    });
    std::thread status([&] { while (!stop.load()) Read(); });
    for (int frame = 0; frame != 4000; ++frame)
    {
        gNow += 5;
        Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters);
        Evaluate(0, &FakeCreate, &FakeRelease, kCommand, rr, &rrParameters);
    }
    stop = true;
    selector.join();
    status.join();
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    BeforeRelease(0, &FakeRelease, rr);
    AfterRelease(0, rr, FakeRelease(rr));
    Check(gLiveHandles.empty() && gBadReleases == 0 && Read().counters.retiredPending == 0,
        "4000 frames of SR and RR with racing selections: every feature released exactly once");
    Check(parameters.Has(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, FakeParameters::Type::eSigned, 10)
        && rrParameters.Has("RayReconstruction.Hint.Render.Preset.Quality", FakeParameters::Type::eSigned, 4),
        "the game's SR and RR hints survive every re-create");
}
}

namespace
{
NVSDK_NGX_Result NVSDK_CONV ThrowCreate(ID3D12GraphicsCommandList*,NVSDK_NGX_Feature,
    const NVSDK_NGX_Parameter*,NVSDK_NGX_Handle**)
{RaiseException(0xe0424242,0,0,nullptr);return NVSDK_NGX_Result_FAIL_NotInitialized;}
bool CatchCreateSeh(const NVSDK_NGX_Parameter* p,const SavedHints* saved,dlss_sr_override::Request* request,
    const SavedCreateKeys* keys=nullptr)
{
    CreateCall call{};call.d3d12=&ThrowCreate;
    __try{InvokeCreate(call,NVSDK_NGX_Feature_SuperSampling,p,nullptr,saved,request,keys);}
    __except(GetExceptionCode()==0xe0424242?EXCEPTION_EXECUTE_HANDLER:EXCEPTION_CONTINUE_SEARCH){return true;}
    return false;
}
// dlssquality.6: the production Prepare, on its own thread.
FakeParameters gOwn;
NVSDK_NGX_Result NVSDK_CONV FakeAllocate(NVSDK_NGX_Parameter** output)
{
    gOwn.values.clear();
    *output = &gOwn;
    return NVSDK_NGX_Result_Success;
}
std::atomic<int> gOutcomes{0};
std::atomic<bool> gReady{false};
void TestPrepared(size_t, const NVSDK_NGX_Handle*, uint32_t, uint32_t, int32_t, bool ready) noexcept
{
    gReady.store(ready);
    gOutcomes.fetch_add(1);
}
bool Outcome(int count)
{
    for (int i = 0; i != 5000 && gOutcomes.load() < count; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return gOutcomes.load() == count;
}

void AheadCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0);
    SetRequested(kPresetL);
    FakeParameters parameters = GameParameters();
    parameters.Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
    NVSDK_NGX_Handle* game = nullptr;
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    const PrepareCall call{&FakeCreate, &FakeRelease, &FakeAllocate, kCommand};
    Check(!Prepare(0, {}, game, 1920, 1080, 0, &parameters, &TestPrepared)
        && !Prepare(0, call, reinterpret_cast<NVSDK_NGX_Handle*>(0x77), 1920, 1080, 0, &parameters, &TestPrepared),
        "nothing is made ahead for an unknown feature or without the runtime's functions");
    Check(Prepare(0, call, game, 1920, 1080, 0, &parameters, &TestPrepared) && Outcome(1) && gReady.load(),
        "a feature is made on another thread");
    Check(gProviderCreates.size() == 2 && gProviderCreates.back().preset == kPresetL && gProviderCreates.back().keys.width == 1920
        && gProviderCreates.back().keys.perfQuality == 0 && gProviderCreates.back().keys.createFlags == 0x23
        && gOwn.Has(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, FakeParameters::Type::eSigned, 1),
        "with the game's options, the preset and the new size");
    Check(parameters.Has(NVSDK_NGX_Parameter_Width, FakeParameters::Type::eUnsigned, 2560)
        && parameters.Has(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, FakeParameters::Type::eSigned, 10),
        "the game's own parameters are not touched");
    const uintptr_t ahead = gProviderCreates.back().handle;
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game, "the game's feature goes on until its size comes");
    Reshape(0, game, 1920, 1080, 0);
    Check(reinterpret_cast<uintptr_t>(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters)) == ahead
        && gProviderCreates.size() == 2, "then the frame evaluates it, with no Create of its own");

    bool started = false;
    size_t creates = 0;
    {
        const GameCall held(true);
        const GameCall nested(true);
        started = Prepare(0, call, game, 1280, 720, 3, &parameters, &TestPrepared);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        creates = gProviderCreates.size();
    }
    Check(started && creates == 2 && Outcome(2) && gProviderCreates.size() == 3, "a Create waits for the game's DLSS call to end");
    {
        const GameCall held(true);
        started = Prepare(0, call, game, 1600, 900, 1, &parameters, &TestPrepared);
        BeforeRelease(0, &FakeRelease, game);
        AfterRelease(0, game, FakeRelease(game));
    }
    Check(started && Outcome(3) && !gReady.load() && gLiveHandles.empty() && gBadReleases == 0,
        "one the game's Release overtook is released, like every other");
}

// router.2: those of Ray Reconstruction take turns: one that rests gets the next size, and takes over from the one before.
void TwinCases()
{
    Tracker<4, 2> tracker;
    const CreateKeys keys = Keys();
    std::array<uintptr_t, 8> out{};
    CreateRecord made{};
    uint64_t number = 0, againMs = 0;
    uintptr_t again = 0x77;
    tracker.Created(Record(0x100, kRrPresetF, 0x5000, Kind::eRayReconstruction), 0);
    const auto change = [&](uint32_t width, uint32_t height, uintptr_t created, uint64_t now)
    {
        const bool named = tracker.Preparing(1, 0x100, {width, height, 2}, kRrPresetF, false, now, made, number, &again, &againMs);
        const uintptr_t used = again ? again : created;
        const bool kept = named && tracker.Prepared(1, 0x100, number, made, used, now + 1);
        tracker.Reshape(1, 0x100, {width, height, 2});
        Plan plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kRrPresetF, now + 2);
        if (!kept || plan.handle != used) plan.handle = 0;
        return plan;
    };
    Plan plan = change(1920, 1080, 0x200, 10);
    Check(!again && plan.handle == 0x200 && plan.from == 0x100, "the first one is made, and takes over from the game's own");
    plan = change(2000, 1126, 0x300, 1000);
    Check(!again && plan.handle == 0x300 && plan.from == 0x200, "the second one is made too, and takes over from the first");
    Check(tracker.DueRetired(5000, out) == 0 && tracker.Read().retiredPending == 0, "which rests, and is not released");
    plan = change(2100, 1182, 0x999, 6000);
    Check(again == 0x200 && againMs >= 1002 + kRetireMs && plan.handle == 0x200 && plan.from == 0x300, "from then on the one that rests gets the next size, when the GPU is done with it");
    plan = change(2200, 1238, 0x999, 7000);
    Check(again == 0x300 && plan.handle == 0x300 && plan.from == 0x200, "in turns");
    // Two sizes before a frame comes.
    Check(!tracker.LaidAside(), "none was made for nothing so far");
    tracker.Preparing(1, 0x100, {1920, 1080, 2}, kRrPresetF, false, 8000, made, number, &again, &againMs);
    tracker.Prepared(1, 0x100, number, made, again, 8001);
    Check(again == 0x200 && tracker.Preparing(1, 0x100, {1930, 1086, 2}, kRrPresetF, false, 8002, made, number, &again, &againMs) && again == 0x200 && againMs == 8002,
        "one that nobody used yet gets the size after it at once");
    tracker.Prepared(1, 0x100, number, made, again, 8003);
    Check(tracker.DueRetired(20'000, out) == 0 && tracker.LaidAside() == 0x200 && !tracker.LaidAside(), "and rests again when no frame comes, which is said once");
    // Below half of the output DLSS needs one that is made for it.
    Check(tracker.Preparing(1, 0x100, {1280, 720, 3}, kRrPresetF, false, 20'001, made, number, &again, &againMs) && !again, "one for more than half of the output is of no use below it");
    tracker.Prepared(1, 0x100, number, made, 0, 20'002);
    // Another preset: neither of them is of use for it.
    tracker.Evaluate(1, 0x100, 0x5000, &keys, kRrPresetE, 20'010, false, true);
    Shape shape{};
    tracker.TakePreset(1, 0x100, shape);
    Check(tracker.Preparing(1, 0x100, shape, kRrPresetE, false, 20'011, made, number, &again, &againMs) && !again, "another preset gets one of its own");
    tracker.Prepared(1, 0x100, number, made, 0x400, 20'012);
    plan = tracker.Evaluate(1, 0x100, 0x5000, &keys, kRrPresetE, 20'013, false, true);
    Check(plan.handle == 0x400 && !plan.from && tracker.Read().retiredPending == 1, "which takes nothing over, and the one before is released");
    Check(tracker.Releasing(1, 0x100, out) == 3, "the game's Release takes them all along");
    tracker.Released(1, 0x100, true);
    // One that did not get its size is the caller's to release.
    tracker.Created(Record(0x100, kRrPresetF, 0x5000, Kind::eRayReconstruction), 30'000);
    change(1920, 1080, 0x500, 30'010);
    change(2000, 1126, 0x600, 31'000);
    tracker.Preparing(1, 0x100, {2100, 1182, 2}, kRrPresetF, false, 32'000, made, number, &again, &againMs);
    Check(again == 0x500 && !tracker.Prepared(1, 0x100, number, made, 0, 32'001) && tracker.Releasing(1, 0x100, out) == 1 && out[0] == 0x600, "one that did not get its size is gone from here");
    // Below half of the output each size has its own, which stays: nothing is released while the sizes go up and down.
    Tracker<4, 2> low;
    low.Created(Record(0x100, kRrPresetF, 0x5000, Kind::eRayReconstruction), 0);
    struct Pick { uint32_t width, height; uintptr_t fresh, used; };
    uint64_t now = 1000;
    uintptr_t before = 0x100;
    bool right = true;
    for (const Pick& pick : {Pick{2228, 1254, 0x10, 0x10}, Pick{2458, 1382, 0x20, 0x20}, Pick{1613, 907, 0x30, 0x30}, Pick{1382, 778, 0x40, 0x40}, Pick{1152, 648, 0x50, 0x50},
             Pick{1382, 778, 0, 0x40}, Pick{1613, 907, 0, 0x30}, Pick{1920, 1080, 0, 0x10}, Pick{1152, 648, 0, 0x50}, Pick{2100, 1182, 0, 0x20}, Pick{1920, 1080, 0, 0x10},
             Pick{1613, 907, 0, 0x30}})
    {
        const Shape size{pick.width, pick.height, 2};
        right &= low.Preparing(1, 0x100, size, kRrPresetF, false, now, made, number, &again, &againMs) && again == (pick.fresh ? 0 : pick.used);
        right &= low.Prepared(1, 0x100, number, made, pick.used, now + 1);
        low.Reshape(1, 0x100, size);
        plan = low.Evaluate(1, 0x100, 0x5000, &keys, kRrPresetF, now + 2);
        right &= plan.handle == pick.used && plan.from == before && low.DueRetired(now + 3, out) == 0;
        before = pick.used;
        now += 7000;
    }
    Check(right && low.Read().retiredPending == 0, "below half of the output every size keeps its own, and none is released");
    // A sixth size: the one that has rested longest goes.
    low.Preparing(1, 0x100, {1700, 956, 2}, kRrPresetF, false, now, made, number, &again, &againMs);
    low.Prepared(1, 0x100, number, made, 0x60, now + 1);
    low.Reshape(1, 0x100, {1700, 956, 2});
    plan = low.Evaluate(1, 0x100, 0x5000, &keys, kRrPresetF, now + 2);
    Check(!again && plan.handle == 0x60 && plan.from == 0x30 && low.Read().retiredPending == 0, "there is room for one more");
    low.Preparing(1, 0x100, {1500, 844, 2}, kRrPresetF, false, now + 100, made, number, &again, &againMs);
    low.Prepared(1, 0x100, number, made, 0x70, now + 101);
    low.Reshape(1, 0x100, {1500, 844, 2});
    plan = low.Evaluate(1, 0x100, 0x5000, &keys, kRrPresetF, now + 102);
    std::array<uintptr_t, 16> all{};
    Check(!again && plan.handle == 0x70 && plan.from == 0x60 && low.Read().retiredPending == 1, "then the one that has rested longest goes");
    Check(low.Releasing(1, 0x100, all) == 7 && all[0] == 0x70, "and the game's Release takes them all");
    // first.1: nothing can be handed over: each size gets one of its own, and the one before goes.
    Tracker<4, 4> alone;
    alone.TakeTurns(false);
    alone.Created(Record(0x100, kRrPresetF, 0x5000, Kind::eRayReconstruction), 0);
    const auto moves = [&](Tracker<4, 4>& one, uint32_t width, uint32_t height, uintptr_t created, uint64_t at)
    {
        const bool named = one.Preparing(1, 0x100, {width, height, 2}, kRrPresetF, false, at, made, number, &again, &againMs) && !again;
        const bool kept = named && one.Prepared(1, 0x100, number, made, created, at + 1);
        one.Reshape(1, 0x100, {width, height, 2});
        plan = one.Evaluate(1, 0x100, 0x5000, &keys, kRrPresetF, at + 2);
        return kept && plan.handle == created;
    };
    const auto frames = [&](Tracker<4, 4>& one, uint64_t at) { for (uint64_t i = 0; i != kRetireFrames; ++i) one.Evaluate(1, 0x100, 0x5000, &keys, kRrPresetF, at + i); };
    right = moves(alone, 2228, 1254, 0x200, 100) && !plan.from && moves(alone, 2458, 1382, 0x300, 200) && !plan.from;
    frames(alone, 300);
    Check(right && alone.Read().retiredPending == 1 && alone.DueRetired(300 + kRetireMs + kRetireFrames, out) == 1 && out[0] == 0x200,
        "where nothing can be handed over each size gets its own, and the one before is released");
    Check(alone.Releasing(1, 0x100, out) == 1 && out[0] == 0x300, "with none kept for later");
    // It turns out later: those that rest go as well.
    Tracker<4, 4> late;
    late.Created(Record(0x100, kRrPresetF, 0x5000, Kind::eRayReconstruction), 0);
    right = moves(late, 2228, 1254, 0x200, 100) && plan.from == 0x100 && moves(late, 1382, 778, 0x300, 200) && plan.from == 0x200 && !late.Read().retiredPending;
    late.TakeTurns(false);
    late.DueRetired(300, out);
    frames(late, 300);
    Check(right && late.DueRetired(300 + kRetireMs + kRetireFrames, out) == 1 && out[0] == 0x200, "and those that were kept go when it turns out");
    // room.1: no graphics memory for those that rest: each hands on, and goes.
    Tracker<4, 4> tight;
    tight.TakeTurns(true, false);
    tight.Created(Record(0x100, kRrPresetF, 0x5000, Kind::eRayReconstruction), 0);
    right = moves(tight, 2228, 1254, 0x200, 100) && plan.from == 0x100 && moves(tight, 2458, 1382, 0x300, 200) && plan.from == 0x200;
    frames(tight, 300);
    Check(right && tight.DueRetired(300 + kRetireMs + kRetireFrames, out) == 1 && out[0] == 0x200, "without memory for one that rests it hands on, and goes");
    // With memory again, but one that can hand nothing on.
    tight.TakeTurns(true, true);
    right = moves(tight, 2228, 1254, 0x400, 1000) && plan.from == 0x300;
    frames(tight, 2000);
    Check(right && tight.DueRetired(5000, out) == 0, "with it they are kept");
    tight.Unfit(0x777, 5000);
    tight.Unfit(0x300, 5000);
    frames(tight, 5100);
    Check(tight.DueRetired(5100 + kRetireMs + kRetireFrames, out) == 1 && out[0] == 0x300 && tight.Releasing(1, 0x100, out) == 1 && out[0] == 0x400, "but for one that has nothing to hand on");
    // DLSS has no second one.
    Tracker<4, 2> plain;
    plain.Created(Record(0x100, kPresetK), 0);
    plain.Preparing(1, 0x100, {1920, 1080, 0}, kPresetK, false, 10, made, number, &again, &againMs);
    plain.Prepared(1, 0x100, number, made, 0x200, 11);
    plain.Reshape(1, 0x100, {1920, 1080, 0});
    plain.Evaluate(1, 0x100, 0x5000, &keys, kPresetK, 12);
    plain.Preparing(1, 0x100, {1600, 900, 0}, kPresetK, false, 20, made, number, &again, &againMs);
    plain.Prepared(1, 0x100, number, made, 0x300, 21);
    plain.Reshape(1, 0x100, {1600, 900, 0});
    plan = plain.Evaluate(1, 0x100, 0x5000, &keys, kPresetK, 22);
    Check(!again && plan.handle == 0x300 && plain.Read().retiredPending == 1, "with DLSS the one before is released as ever");
}

// calm.1: a feature that is taken up again.
void IdleCases()
{
    Idle idle;
    Check(!idle.StartsOver(1, 0, 0) && !idle.StartsOver(1, 0x100, 1'000), "a new one has nothing old");
    for (uint64_t n = 1; n != 60; ++n) Check(!idle.StartsOver(1, n % 2 ? 0x200 : 0x100, 1'000 + n * 16), "two views of every frame");
    Check(!idle.StartsOver(1, 0x100, 60'000), "nor after a menu without DLSS");
    for (uint64_t n = 0; n != 20; ++n) idle.StartsOver(1, 0x300, 60'000 + n * 16);
    Check(idle.StartsOver(1, 0x100, 60'400) && !idle.StartsOver(1, 0x100, 60'416), "one that others stood in for starts over, once");
    Check(!idle.StartsOver(2, 0x200, 60'500), "another route's handle is another feature");
    for (uintptr_t n = 0; n != 40; ++n) idle.StartsOver(3, 0x1000 + n, 70'000);
    Check(!idle.StartsOver(1, 0x100, 80'000), "one that is forgotten counts as new");

    FakeParameters parameters;
    { const Restart none(&parameters, false); Check(parameters.values.empty(), "nothing is said without a need"); }
    {
        const Restart over(&parameters, true);
        Check(parameters.values.at(NVSDK_NGX_Parameter_Reset).bits == 1, "DLSS is told");
    }
    Check(parameters.values.at(NVSDK_NGX_Parameter_Reset).bits == 0, "for one call");
    parameters.Set(NVSDK_NGX_Parameter_Reset, 0u);
    { const Restart over(&parameters, true); Check(parameters.values.at(NVSDK_NGX_Parameter_Reset).type == FakeParameters::Type::eUnsigned
        && parameters.values.at(NVSDK_NGX_Parameter_Reset).bits == 1, "in the game's own type"); }
    parameters.Set(NVSDK_NGX_Parameter_Reset, 1);
    { const Restart over(&parameters, true); }
    Check(parameters.values.at(NVSDK_NGX_Parameter_Reset).bits == 1, "and what the game says itself stays");
}

// dlssquality.7: the production Purge.
void PurgeRunCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0);
    SetRequested(kPresetL);
    FakeParameters parameters = GameParameters();
    NVSDK_NGX_Handle* game = nullptr;
    const auto evaluate = [&] { return Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters); };
    const auto release = [&]
    {
        BeforeRelease(0, &FakeRelease, game);
        AfterRelease(0, game, NativeGone(0, game) ? NVSDK_NGX_Result_Success : FakeRelease(game));
    };
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    Reshape(0, game, 1920, 1080, 0);
    const auto* const ours = evaluate();
    Purge(0, game, 1280, 720, 3);
    Check(evaluate() == ours && gLiveHandles.size() == 2, "nothing is released before the GPU was asked");
    AfterEvaluate(0, game, kCommand);
    const auto* const fresh = evaluate();
    Check(gLiveHandles.size() == 1 && gLiveHandles.count(reinterpret_cast<uintptr_t>(fresh)) == 1 && NativeGone(0, game)
        && gProviderCreates.back().keys.width == 1280 && gProviderCreates.back().keys.perfQuality == 3
        && gProviderCreates.back().preset == kPresetL, "then all of them go and one of the size in use is there");
    Check(evaluate() == fresh, "which goes on");
    release();
    Check(gLiveHandles.empty() && gBadReleases == 0 && !NativeGone(0, game), "the game's own Release is answered, not passed on");

    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    gTestMarkReached.store(false);
    Purge(0, game, 1280, 720, 3);
    AfterEvaluate(0, game, kCommand);
    const auto* const changed = evaluate();
    gTestMarkReached.store(true);
    Check(changed != game && gLiveHandles.size() == 2 && !NativeGone(0, game) && gProviderCreates.back().keys.width == 1280,
        "a GPU that does not answer in time: the size changes, nothing is released");
    release();
    Check(gLiveHandles.empty() && gBadReleases == 0, "every feature released exactly once");

    // reactive.1: for the coming call, which no feature there takes.
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    Reshape(0, game, 1280, 720, 3);
    evaluate();
    Marks(0, game);
    evaluate();
    AfterEvaluate(0, game, kCommand);
    Purge(0, game, 1920, 1080, 0, true);
    evaluate();
    Check(gLiveHandles.size() == 1 && NativeGone(0, game) && gProviderCreates.back().keys.width == 1920, "all of them go before it, and one is made");
    AfterEvaluate(0, game, kCommand);
    Purge(0, game, 1280, 720, 3, true);
    evaluate();
    Check(gLiveHandles.size() == 2 && gProviderCreates.back().keys.width == 1280, "without a mark of the call before nothing is released early");
    release();
    Check(gLiveHandles.empty() && gBadReleases == 0, "and all of them once");

    // memory.1: with frames of a second the game's own is asked to go one frame after another one took its place.
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    Reshape(0, game, 1280, 720, 3);
    evaluate();
    gNow += 1'000;
    Trim(0, game);
    evaluate();
    const bool waits = gLiveHandles.size() == 2 && !NativeGone(0, game);
    for (int frame = 0; frame != 5; ++frame)
    {
        gNow += 1'000;
        evaluate();
    }
    Check(waits && gLiveHandles.size() == 1 && NativeGone(0, game), "it goes some frames later, without being asked again");
    release();
    Check(gLiveHandles.empty() && gBadReleases == 0, "and nothing twice");
}

void PresetAheadRunCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0);
    SetRequested(kPresetL);
    gOutcomes.store(0);
    FakeParameters parameters = GameParameters();
    NVSDK_NGX_Handle* game = nullptr;
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &parameters, &game);
    const auto evaluate = [&] { return Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters, true); };
    SetRequested(kPresetM);
    Check(evaluate() == game && gProviderCreates.size() == 1 && PresetPending(0, game), "the frame after a pick keeps the preset it has");
    uint32_t width = 0, height = 0;
    int32_t quality = -1;
    const PrepareCall call{&FakeCreate, &FakeRelease, &FakeAllocate, kCommand};
    Check(TakePreset(0, game, width, height, quality) && width == 2560 && height == 1440
        && Prepare(0, call, game, width, height, quality, &parameters, &TestPrepared) && Outcome(1), "the new one is made on another thread");
    const auto* const unseen = Unseen(0, game);
    Check(unseen && unseen != game && evaluate() == unseen && !Unseen(0, game), "it can have frames unseen until it takes over");
    const auto* const next = evaluate();
    Check(next == unseen && gProviderCreates.size() == 2 && gProviderCreates.back().preset == kPresetM
        && gProviderCreates.back().keys.width == 2560 && !PresetPending(0, game), "and used without a Create in the frame");
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    Check(gLiveHandles.empty() && gBadReleases == 0, "both are released exactly once");

    // dlssquality.9: Ray Reconstruction the same way, with its own presets.
    SetRequestedRr(kRrPresetE);
    FakeParameters rr = GameParameters(Kind::eRayReconstruction);
    Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_RayReconstruction, &rr, &game);
    const auto evaluateRr = [&] { return Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &rr, true); };
    const size_t creates = gProviderCreates.size();
    Check(evaluateRr() == game && !PresetPending(0, game), "the SR preset is no business of Ray Reconstruction");
    SetRequestedRr(kRrPresetD);
    Check(evaluateRr() == game && PresetPending(0, game) && TakePreset(0, game, width, height, quality)
        && Prepare(0, call, game, width, height, quality, &rr, &TestPrepared) && Outcome(2), "its own is made on another thread");
    const auto* const other = evaluateRr();
    Check(other != game && gProviderCreates.size() == creates + 1 && gProviderCreates.back().kind == Kind::eRayReconstruction
        && gProviderCreates.back().preset == kRrPresetD && gProviderCreates.back().keys.useHwDepth == 1, "with every option of the game's");
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    Check(gLiveHandles.empty() && gBadReleases == 0, "and released with it");
}

void SehCases()
{
    auto parameters=GameParameters();
    CreateRecord record{};record.keys=ReadKeys(&parameters);
    parameters.Set(NVSDK_NGX_Parameter_Width,3840u);
    parameters.Set(NVSDK_NGX_Parameter_OutWidth,1920u);
    const auto current=ReadKeys(&parameters);
    const auto keys=ApplyCreateKeys(&parameters,record);
    dlss_sr_override::Request request(Kind::eSuperResolution,kPresetK,true);
    const auto saved=ApplyHints(Kind::eSuperResolution,&parameters,kPresetK);
    Check(CatchCreateSeh(&parameters,&saved,&request,&keys)
        && parameters.Has(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,FakeParameters::Type::eSigned,10)
        && ReadKeys(&parameters)==current
        && dlss_sr_override::gRequest==request.previous,
        "native Create SEH restores typed creation keys, hints and request TLS");
}

void SharedParameterCases()
{
    Session(dlssg_preset::kSettingNotFound,dlssg_preset::kSettingNotFound,0);
    SetRequested(kPresetK);
    auto parameters=GameParameters();
    const auto original=ReadKeys(&parameters);
    NVSDK_NGX_Handle* game=nullptr;
    Create(0,&FakeCreate,kCommand,NVSDK_NGX_Feature_SuperSampling,&parameters,&game);
    // sl.dlss getOptimalSettings writes output dimensions into Width/Height,
    // returns the render dimensions in OutWidth/OutHeight, and leaves them there.
    parameters.Set(NVSDK_NGX_Parameter_Width,3840u);
    parameters.Set(NVSDK_NGX_Parameter_Height,2160u);
    parameters.Set(NVSDK_NGX_Parameter_OutWidth,1920u);
    parameters.Set(NVSDK_NGX_Parameter_OutHeight,1080u);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,0x79);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects,1);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,12);
    const auto current=ReadKeys(&parameters);
    SetRequested(kPresetM);
    const auto* replacement=Evaluate(0,&FakeCreate,&FakeRelease,kCommand,game,&parameters);
    auto seen=gProviderCreates.back().keys;
    // An initially absent output-subrect flag is its documented default false.
    seen.present&=~CreateKeys::eOutputSubrects;seen.signedValues&=~CreateKeys::eOutputSubrects;
    Check(replacement!=game&&seen==original&&gProviderCreates.back().preset==kPresetM,
        "Streamline optimal-settings drift: M re-creates with the tracked handle's original creation values");
    Check(ReadKeys(&parameters)==current
        &&parameters.Has(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,FakeParameters::Type::eSigned,0x79)
        &&parameters.Has(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects,FakeParameters::Type::eSigned,1),
        "live Create restores current shared dimensions, flags and integer types before Evaluate");
    SetRequested(kGameOrDriver);
    const auto* plain=Evaluate(0,&FakeCreate,&FakeRelease,kCommand,game,&parameters);
    Check(plain!=game&&plain!=replacement&&gProviderCreates.back().hintSeen==kPresetJ,
        "selected-at-start -> Game replays original game hints rather than later shared query hints");
    Check(ReadKeys(&parameters)==current
        &&parameters.Has(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,FakeParameters::Type::eSigned,12),
        "Game recreation restores current shared creation fields and game hints");
    BeforeRelease(0,&FakeRelease,game);AfterRelease(0,game,FakeRelease(game));
    Check(gLiveHandles.empty()&&gBadReleases==0,"shared-parameter SR releases every replacement exactly once");

    Session(dlssg_preset::kSettingNotFound,dlssg_preset::kSettingNotFound,0,Kind::eRayReconstruction);
    SetRequestedRr(kRrPresetE);
    parameters=GameParameters(Kind::eRayReconstruction);
    const auto rrOriginal=ReadKeys(&parameters);
    Create(0,&FakeCreate,kCommand,NVSDK_NGX_Feature_RayReconstruction,&parameters,&game);
    parameters.Set("DLSS.Denoise.Mode",0);
    parameters.Set("DLSS.Roughness.Mode",1u);
    parameters.Set("DLSS.Use.HW.Depth",0u);
    parameters.Set(NVSDK_NGX_Parameter_Width,3840u);
    const auto rrCurrent=ReadKeys(&parameters);
    SetRequestedRr(kRrPresetF);
    replacement=Evaluate(0,&FakeCreate,&FakeRelease,kCommand,game,&parameters);
    Check(replacement!=game&&gProviderCreates.back().keys==rrOriginal&&gProviderCreates.back().preset==kRrPresetF,
        "RR recreates using captured denoise, roughness, depth and resolution values after shared-state drift");
    Check(ReadKeys(&parameters)==rrCurrent,"RR restores every current shared creation scalar before Evaluate");
    BeforeRelease(0,&FakeRelease,game);AfterRelease(0,game,FakeRelease(game));
    Check(gLiveHandles.empty()&&gBadReleases==0,"shared-parameter RR releases every replacement exactly once");

    Session(dlssg_preset::kSettingNotFound,dlssg_preset::kSettingNotFound,0);
    parameters=GameParameters();SetRequested(kGameOrDriver);
    Create(0,&FakeCreate,kCommand,NVSDK_NGX_Feature_SuperSampling,&parameters,&game);
    parameters.Set(NVSDK_NGX_Parameter_Width,3840u);
    parameters.refuseKey=NVSDK_NGX_Parameter_Width;parameters.refuseNumber=3840;
    SetRequested(kPresetM);
    replacement=Evaluate(0,&FakeCreate,&FakeRelease,kCommand,game,&parameters);
    Check(replacement==game&&Read().primary.unavailable==Unavailable::eCreateFailed&&gReplayDenied.load()
        &&gLiveHandles.size()==1&&gReleased.size()==1,
        "failed restoration readback rejects/releases the replacement and disables further replay");
    const auto creates=gProviderCreates.size();SetRequested(kPresetJ);
    Check(Evaluate(0,&FakeCreate,&FakeRelease,kCommand,game,&parameters)==game&&gProviderCreates.size()==creates,
        "a later preset cannot retry native creation after parameter restoration failed");
    parameters.refuseKey=nullptr;
    BeforeRelease(0,&FakeRelease,game);AfterRelease(0,game,FakeRelease(game));
}

// The runtime's Vulkan entries. CreateFeature1 names the
// game's VkDevice, CreateFeature does not; both record on a VkCommandBuffer.
struct VulkanCall { unsigned creates = 0; void* device = nullptr; void* command = nullptr; };
VulkanCall gVkCreate, gVkCreate1;
NVSDK_NGX_Result NVSDK_CONV FakeVkCreate(void* command, NVSDK_NGX_Feature feature,
    const NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** output)
{
    ++gVkCreate.creates; gVkCreate.command = command; gVkCreate.device = nullptr;
    return FakeCreate(nullptr, feature, parameters, output);
}
NVSDK_NGX_Result NVSDK_CONV FakeVkCreate1(void* device, void* command, NVSDK_NGX_Feature feature,
    const NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** output)
{
    ++gVkCreate1.creates; gVkCreate1.command = command; gVkCreate1.device = device;
    return FakeCreate(nullptr, feature, parameters, output);
}
std::vector<ID3D12Device*> gInstallerDevices;
bool TestInstaller(ID3D12Device* device) noexcept { gInstallerDevices.push_back(device); return true; }

void* const kVkDevice = reinterpret_cast<void*>(0xD0D0);
void* const kGameBuffer = reinterpret_cast<void*>(0xB001);
void* const kEvaluateBuffer = reinterpret_cast<void*>(0xB002);

// The game's Create through one Vulkan entry, and a later Evaluate's call with
// both of the route's entries on another command buffer.
CreateCall VulkanCreateOf(bool create1)
{
    CreateCall call{};
    call.api = create1 ? CreateApi::eVulkan1 : CreateApi::eVulkan;
    call.vulkan = &FakeVkCreate;
    call.vulkan1 = &FakeVkCreate1;
    call.device = create1 ? kVkDevice : nullptr;
    call.command = kGameBuffer;
    return call;
}
CreateCall VulkanEvaluateOf(bool withCreate1 = true)
{
    CreateCall call{};
    call.api = CreateApi::eVulkan;
    call.vulkan = &FakeVkCreate;
    call.vulkan1 = withCreate1 ? &FakeVkCreate1 : nullptr;
    call.command = kEvaluateBuffer;
    return call;
}

void VulkanCases()
{
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest);
    gVkCreate = {}; gVkCreate1 = {}; gInstallerDevices.clear();
    gDrsHookReady.store(false);
    SetDrsHookInstaller(&TestInstaller);
    SetRequested(kPresetK);
    FakeParameters parameters = GameParameters();
    NVSDK_NGX_Handle* game = nullptr;
    Check(Create(0, VulkanCreateOf(true), NVSDK_NGX_Feature_SuperSampling, &parameters, &game)
        == NVSDK_NGX_Result_Success && game, "Vulkan CreateFeature1: SR Create succeeds");
    Check(gVkCreate1.creates == 1 && gVkCreate.creates == 0 && gVkCreate1.device == kVkDevice
        && gVkCreate1.command == kGameBuffer, "it enters CreateFeature1 with the game's VkDevice and command buffer");
    Check(gInstallerDevices.size() == 1 && gInstallerDevices[0] == nullptr && gDrsHookReady.load(),
        "the DRS hook is prepared for Vulkan (no D3D12 device) before the provider's first read");
    Check(gProviderCreates.back().preset == kPresetK && Read().detected && Read().counters.liveSr == 1,
        "Vulkan SR detected; the provider uses the K hint, not the NVIDIA app override");
    Check(Evaluate(0, VulkanEvaluateOf(), &FakeRelease, game, &parameters) == game && Read().running,
        "same selection: the game's handle");

    SetRequested(kPresetM);
    const auto* replacement = Evaluate(0, VulkanEvaluateOf(), &FakeRelease, game, &parameters);
    Check(replacement != game && gProviderCreates.back().preset == kPresetM && gVkCreate1.creates == 2
        && gVkCreate.creates == 0, "a live change re-creates M through CreateFeature1, as the game's Create");
    Check(gVkCreate1.device == kVkDevice && gVkCreate1.command == kEvaluateBuffer,
        "with the game's VkDevice, on the Evaluate's command buffer");
    Check(Evaluate(0, VulkanEvaluateOf(), &FakeRelease, game, &parameters) == replacement,
        "later Vulkan Evaluates reach the M feature");

    // A D3D12 Evaluate cannot re-create a feature made through Vulkan.
    SetRequested(kPresetL);
    const size_t creates = gProviderCreates.size();
    Check(Evaluate(0, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == replacement
        && gProviderCreates.size() == creates && Read().primary.unavailable == Unavailable::eCreateFailed,
        "another API's Evaluate never re-creates a Vulkan feature");

    // A route without CreateFeature1 cannot repeat the game's CreateFeature1.
    SetRequested(kPresetJ);
    Check(Evaluate(0, VulkanEvaluateOf(false), &FakeRelease, game, &parameters) == replacement
        && gProviderCreates.size() == creates && gVkCreate.creates == 0,
        "no CreateFeature1 on the route: no re-create through CreateFeature instead");

    SetRequested(kGameOrDriver);
    const auto* plain = Evaluate(0, VulkanEvaluateOf(), &FakeRelease, game, &parameters);
    Check(plain != replacement && plain != game && gProviderCreates.back().hintSeen == kPresetJ
        && gVkCreate1.creates == 3, "game/driver re-creates through CreateFeature1 with the game's own hint");
    gNow += 300;
    for (int i = 0; i != 5; ++i) Evaluate(0, VulkanEvaluateOf(), &FakeRelease, game, &parameters);
    Check(gReleased.size() == 1 && gReleased[0] == reinterpret_cast<uintptr_t>(replacement),
        "the replaced M feature is released through the Vulkan route's Release");
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    Check(gLiveHandles.empty() && gBadReleases == 0 && Read().counters.liveSr == 0,
        "the game's Vulkan Release leaves no feature alive, none twice");

    // RR through CreateFeature (no VkDevice), selected at start.
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest, Kind::eRayReconstruction);
    gVkCreate = {}; gVkCreate1 = {}; gInstallerDevices.clear();
    gDrsHookReady.store(false);
    SetDrsHookInstaller(&TestInstaller);
    PrepareForVulkan();
    PrepareForVulkan();
    Check(gInstallerDevices.size() == 1 && gInstallerDevices[0] == nullptr,
        "Vulkan NGX Init prepares the DRS hook once, without a device");
    SetRequestedRr(kRrPresetE);
    parameters = GameParameters(Kind::eRayReconstruction);
    Check(Create(0, VulkanCreateOf(false), NVSDK_NGX_Feature_RayReconstruction, &parameters, &game)
        == NVSDK_NGX_Result_Success && game && gVkCreate.creates == 1 && gVkCreate.command == kGameBuffer
        && gProviderCreates.back().preset == kRrPresetE && Read().rrDetected,
        "Vulkan CreateFeature: RR E detected");
    SetRequestedRr(kRrPresetD);
    replacement = Evaluate(0, VulkanEvaluateOf(), &FakeRelease, game, &parameters);
    Check(replacement != game && gVkCreate.creates == 2 && gVkCreate1.creates == 0
        && gVkCreate.command == kEvaluateBuffer && gProviderCreates.back().preset == kRrPresetD,
        "RR re-creates D through CreateFeature on the Evaluate's command buffer");
    Check(parameters.Has("RayReconstruction.Hint.Render.Preset.Quality", FakeParameters::Type::eSigned, 4),
        "the game's RR hint is restored after the Vulkan re-create");
    BeforeRelease(0, &FakeRelease, game);
    AfterRelease(0, game, FakeRelease(game));
    Check(gLiveHandles.empty() && gBadReleases == 0, "Vulkan RR: every feature released exactly once");

    // A Create1 without a VkDevice is not callable.
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0);
    CreateCall noDevice = VulkanCreateOf(true);
    noDevice.device = nullptr;
    game = nullptr;
    Check(Create(0, noDevice, NVSDK_NGX_Feature_SuperSampling, &parameters, &game)
        == NVSDK_NGX_Result_FAIL_NotInitialized && !game && gProviderCreates.empty(),
        "CreateFeature1 without its VkDevice is refused, never forwarded");
    SetDrsHookInstaller(nullptr);
}

// dlss11preset.1: the runtime's D3D11 entries, beside the D3D12 ones the scene feed uses in the same process.
struct D3D11Call { unsigned creates = 0, releases = 0; ID3D11DeviceContext* context = nullptr; bool refuseHint = false; };
D3D11Call gD3D11;
NVSDK_NGX_Result NVSDK_CONV FakeCreate11(ID3D11DeviceContext* context, NVSDK_NGX_Feature feature,
    const NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** output)
{
    ++gD3D11.creates; gD3D11.context = context;
    if (gD3D11.refuseHint && HintOf(parameters, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality))
        return NVSDK_NGX_Result_FAIL_InvalidParameter;
    return FakeCreate(nullptr, feature, parameters, output);
}
NVSDK_NGX_Result NVSDK_CONV FakeRelease11(NVSDK_NGX_Handle* handle) { ++gD3D11.releases; return FakeRelease(handle); }
ID3D11DeviceContext* const kGameContext = reinterpret_cast<ID3D11DeviceContext*>(0xC001);
ID3D11DeviceContext* const kEvaluateContext = reinterpret_cast<ID3D11DeviceContext*>(0xC002);
CreateCall D3D11CallOn(ID3D11DeviceContext* context)
{
    CreateCall call{};
    call.api = CreateApi::eD3D11;
    call.d3d11 = &FakeCreate11;
    call.command = context;
    return call;
}
// What NGX_D3D11_CREATE_DLSS_EXT sets: no node masks.
FakeParameters D3D11Parameters()
{
    FakeParameters parameters;
    parameters.Set(NVSDK_NGX_Parameter_Width, 2560u);
    parameters.Set(NVSDK_NGX_Parameter_Height, 1440u);
    parameters.Set(NVSDK_NGX_Parameter_OutWidth, 3840u);
    parameters.Set(NVSDK_NGX_Parameter_OutHeight, 2160u);
    parameters.Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(NVSDK_NGX_PerfQuality_Value_MaxQuality));
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, 0x0b);
    parameters.Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
    return parameters;
}

void D3D11Cases()
{
    constexpr size_t kRoute = kD3D11Routes;
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0);
    gD3D11 = {}; gInstallerDevices.clear();
    gDrsHookReady.store(false);
    SetDrsHookInstaller(&TestInstaller);
    SetRequested(kPresetK);
    FakeParameters parameters = D3D11Parameters();
    NVSDK_NGX_Handle* game = nullptr;
    Check(Create(kRoute, D3D11CallOn(kGameContext), NVSDK_NGX_Feature_SuperSampling, &parameters, &game)
        == NVSDK_NGX_Result_Success && game && gD3D11.creates == 1 && gD3D11.context == kGameContext,
        "D3D11 SR Create enters D3D11's CreateFeature on the game's context");
    Check(gProviderCreates.back().preset == kPresetK && Read().detected && Read().counters.liveSr == 1
        && !(gProviderCreates.back().keys.present & CreateKeys::eCreationNodeMask),
        "D3D11 SR detected with the selected K; no node mask is made up");
    Check(gInstallerDevices.empty() && !gDrsHookReady.load(), "a D3D11 Create places no driver hook");
    Check(Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters) == game && Read().running,
        "same selection: the game's D3D11 handle");

    SetRequested(kPresetL);
    const auto* replacement = Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters);
    Check(replacement != game && gD3D11.creates == 2 && gD3D11.context == kEvaluateContext
        && gProviderCreates.back().preset == kPresetL && Read().primary.activePreset == kPresetL,
        "a live change re-creates L through D3D11 on the Evaluate's context");
    Check(Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters) == replacement,
        "later D3D11 Evaluates reach the L feature");

    // The scene feed's D3D12 DLSS in the same process: neither API releases the other's replaced handle.
    SetRequested(kPresetK);
    Check(Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters) == game && gD3D11.creates == 2,
        "back to K: the game's own handle, no Create");
    FakeParameters feedParameters = GameParameters();
    NVSDK_NGX_Handle* feed = nullptr;
    Check(Create(0, &FakeCreate, kCommand, NVSDK_NGX_Feature_SuperSampling, &feedParameters, &feed) == NVSDK_NGX_Result_Success
        && feed && Read().counters.liveSr == 2, "a D3D12 feature beside it");
    for (int i = 0; i != 5; ++i) Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters);
    gNow += 300;
    Evaluate(0, &FakeCreate, &FakeRelease, kCommand, feed, &feedParameters);
    Check(gReleased.empty(), "a D3D12 Evaluate leaves D3D11's replaced handle alone");
    Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters);
    Check(gReleased.size() == 1 && gReleased[0] == reinterpret_cast<uintptr_t>(replacement) && gD3D11.releases == 1,
        "the next D3D11 one releases it through D3D11's Release");

    const size_t creates = gProviderCreates.size();
    SetRequested(kPresetM);
    Check(Evaluate(kRoute, &FakeCreate, &FakeRelease, kCommand, game, &parameters) == game && gProviderCreates.size() == creates
        && Read().primary.unavailable == Unavailable::eCreateFailed, "a D3D12 Evaluate never re-creates a D3D11 feature");
    SetRequested(kPresetJ);
    Check(Evaluate(kRoute, D3D11CallOn(nullptr), &FakeRelease11, game, &parameters) == game && gProviderCreates.size() == creates,
        "without an immediate context the game's handle stays");
    BeforeRelease(kRoute, &FakeRelease11, game);
    AfterRelease(kRoute, game, FakeRelease11(game));
    BeforeRelease(0, &FakeRelease, feed);
    AfterRelease(0, feed, FakeRelease(feed));
    Check(gLiveHandles.empty() && gBadReleases == 0 && Read().counters.liveSr == 0 && gD3D11.releases == 2,
        "every feature released once, each through its own API");

    // The NVIDIA app's preset, read before any hook of ours: it stands, and is said to.
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest);
    gD3D11 = {};
    gDrsHookReady.store(false);
    SetRequested(kPresetL);
    parameters = D3D11Parameters();
    game = nullptr;
    Check(Create(kRoute, D3D11CallOn(kGameContext), NVSDK_NGX_Feature_SuperSampling, &parameters, &game)
        == NVSDK_NGX_Result_Success && gProviderCreates.back().preset == kPresetK && Read().sr.fixedByDriver,
        "the NVIDIA app's preset outranks the selection on D3D11");
    SetRequested(kPresetM);
    Check(Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters) == game && gD3D11.creates == 1
        && Read().primary.unavailable == Unavailable::eDriverOverride, "and no live switch is tried against it");
    BeforeRelease(kRoute, &FakeRelease11, game);
    AfterRelease(kRoute, game, FakeRelease11(game));

    // Game/driver, with the NVIDIA app's preset set: detected, and everything else as without us. A hint of ours would leave
    // its keys in the block (an absent one is put back as 0), so the same block means nothing was written.
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kOk, kDrsLatest);
    gD3D11 = {};
    SetRequested(kGameOrDriver);
    parameters = D3D11Parameters();
    const size_t keys = parameters.values.size();
    game = nullptr;
    Check(Create(kRoute, D3D11CallOn(kGameContext), NVSDK_NGX_Feature_SuperSampling, &parameters, &game)
        == NVSDK_NGX_Result_Success && gD3D11.creates == 1 && gProviderCreates.back().hintSeen == 0
        && gProviderCreates.back().preset == kPresetK && Read().detected && Read().primary.activePreset == 0,
        "game/driver: detected, no hint sent, the NVIDIA app's preset stands");
    for (int i = 0; i != 10; ++i)
    {
        gNow += 300;
        if (Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters) != game) ++gBadReleases;
    }
    Check(gBadReleases == 0 && gD3D11.creates == 1 && gReleased.empty() && parameters.values.size() == keys,
        "game/driver: every Evaluate gets the game's handle; no feature made, none released, no parameter written");
    BeforeRelease(kRoute, &FakeRelease11, game);
    AfterRelease(kRoute, game, FakeRelease11(game));
    Check(gLiveHandles.empty() && gBadReleases == 0 && gD3D11.releases == 1, "game/driver: one Release, the game's own");

    // A DLSS that refuses the preset, at the game's Create and at a live switch: the game keeps its own feature.
    Session(dlssg_preset::kSettingNotFound, dlssg_preset::kSettingNotFound, 0);
    gD3D11 = {};
    gD3D11.refuseHint = true;
    SetRequested(kPresetL);
    parameters = D3D11Parameters();
    game = nullptr;
    Check(Create(kRoute, D3D11CallOn(kGameContext), NVSDK_NGX_Feature_SuperSampling, &parameters, &game)
        == NVSDK_NGX_Result_Success && game && gD3D11.creates == 2 && gProviderCreates.back().hintSeen == 0
        && Read().createRetries == 1 && Read().primary.activePreset == kGameOrDriver,
        "a refused preset: the same Create call returns the game's own feature");
    Check(Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters) == game && gD3D11.creates == 3
        && Read().primary.unavailable == Unavailable::eCreateFailed, "refused live too: that Evaluate runs the game's handle");
    Check(Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters) == game && gD3D11.creates == 3,
        "and it is not tried again every frame");

    // Two features at once (two views): each has its own replacement, and one's Release leaves the other's alone.
    gD3D11.refuseHint = false;
    FakeParameters otherParameters = D3D11Parameters();
    NVSDK_NGX_Handle* other = nullptr;
    SetRequested(kGameOrDriver);
    Check(Create(kRoute, D3D11CallOn(kGameContext), NVSDK_NGX_Feature_SuperSampling, &otherParameters, &other)
        == NVSDK_NGX_Result_Success && other && other != game && Read().counters.liveSr == 2, "a second D3D11 feature");
    SetRequested(kPresetK);
    const auto* first = Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, game, &parameters);
    const auto* second = Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, other, &otherParameters);
    Check(first != game && second != other && first != second, "both switched, each to a feature of its own");
    BeforeRelease(kRoute, &FakeRelease11, game);
    AfterRelease(kRoute, game, FakeRelease11(game));
    Check(Evaluate(kRoute, D3D11CallOn(kEvaluateContext), &FakeRelease11, other, &otherParameters) == second
        && gLiveHandles.count(reinterpret_cast<uintptr_t>(second)) == 1, "the first one's Release leaves the second's feature running");
    BeforeRelease(kRoute, &FakeRelease11, other);
    AfterRelease(kRoute, other, FakeRelease11(other));
    Check(gLiveHandles.empty() && gBadReleases == 0, "D3D11: nothing left alive, nothing released twice");
    SetDrsHookInstaller(nullptr);
}
}

int main()
{
    TrackerCases();
    ReshapeCases();
    PrepareCases();
    DropNativeCases();
    TwinCases();
    IdleCases();
    PurgeCases();
    PresetAheadCases();
    KindCases();
    DrsCases();
    HookOfAnotherApiCases();
    PresetInUseCases();
    SelectedAtStartCases();
    RayReconstructionCases();
    DriverFixedCases();
    NoOverrideCases();
    ConcurrencyCases();
    AheadCases();
    PurgeRunCases();
    PresetAheadRunCases();
    SehCases();
    SharedParameterCases();
    VulkanCases();
    D3D11Cases();
    std::cout << checks - failures << '/' << checks << " checks passed\n";
    return failures ? 1 : 0;
}
