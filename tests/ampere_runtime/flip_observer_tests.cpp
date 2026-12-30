// AmpereFlipObserverTests: the RTX 30 flip-metering path (ampere_flip_metering.cpp).
// No inputs: setting parser, one-time configuration, SetFlipConfig params reads,
// metered/unmetered classification and the Active() state.
#include "ampere_flip_metering.h"
#include "ampere_policy.h"
#include "ampere_presentation.h"
#include "overlay_device_identity.h"
#include <Windows.h>
#include <cstdio>
#include <iostream>
#include <string>
unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{ ++checks; failures += !ok; std::cout << (ok ? "PASS " : "FAIL ") << text << '\n'; }

using namespace ampere_flip_metering;

Setting WithValue(const std::wstring& ini, const wchar_t* value)
{
    DeleteFileW(ini.c_str());
    if (value) WritePrivateProfileStringW(kSection, kKey, value, ini.c_str());
    return ReadSetting(ini.c_str());
}

struct Params { uint32_t version, framesPerBatch, feedback, presented; float time; uint32_t minControl; };
static_assert(sizeof(Params) == kParamsBytes);

void PresentationCases()
{
    Presentation flow;
    const Feature original{10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110};
    const Presenter chain{1, 60, 200, 201, 10};
    const auto meter = [&](uintptr_t queue = 200, uintptr_t wrapper = 20, bool accepted = true) {
        const auto call = flow.BeginConfig(queue, wrapper);
        flow.EndConfig(call, accepted);
    };
    const auto first = [&]() {
        const auto step = flow.BeginEvaluation(original, 101, 2, 1, false);
        flow.Submitted(step, 101, 2, 1);
    };
    const auto flip = [&](Outcome result = Outcome::Success) {
        const auto ticket = flow.Forward(1);
        flow.Returned(ticket, result, result == Outcome::Success ? 0 : -1);
        return ticket;
    };
    const auto repeat = [&]() { return flow.BeginEvaluation(original, 101, 2, 2, true); };
    flow.Bind(original);
    meter();
    Check(!flow.Read().generation && !repeat().reuse, "no presenter, no reuse");
    flow.Register({2, 61, 200, 201, 10});
    flow.Register({3, 60, 200, 201, 11});
    Check(!flow.Read().generation, "wrong LUID or wrong queue device");
    flow.Register(chain);
    const auto generation = flow.Read().generation;
    Check(generation && !flow.Forward(0).generation && !flow.Forward(2).generation,
        "only a real Present on this chain enters the counters");
    first(); meter(); flip();
    const auto next = repeat();
    Check(next.reuse && flow.StillCurrent(next), "metered queue returned success after the first submission");
    flow.Submitted(next, 101, 2, 2);
    const auto before = flow.Query();
    const auto real = flip();
    flow.Statistics(real, true, false, 88);
    flow.State(before, 0, true, 1);
    Check(!flow.Read().stateMatched && flow.Read().unmatched == 1, "query across presentation is unpaired");
    flow.State(flow.Query(), 0, true, 3);
    const auto stable = flow.Read();
    Check(stable.completed == 1 && stable.succeeded == 2 && stable.stateFrame == 101 &&
        stable.stateFrames == 3 && stable.stateMatched && stable.statsValid && stable.statsPresentCount == 88,
        "stable query, batch, successful returns and display statistics stay separate");
    flow.State(flow.Query(), -1, false, 3);
    Check(!flow.Read().stateMatched && !flow.Read().stateFrames, "failed query clears the sample");
    flow.Statistics(flip(), false, true, 99);
    flow.Statistics(real, true, false, 88);
    Check(!flow.Read().statsValid && !flow.Read().statsPresentCount && flow.Read().disjoint == 1,
        "disjoint or stale statistics do not carry forward");
    first(); flip();
    Check(!repeat().reuse, "prior batch metering has expired");
    first(); meter();
    Check(!repeat().reuse, "SetFlipConfig alone is insufficient");
    first(); meter(999); flip();
    Check(!repeat().reuse, "another queue cannot grant a repeat");
    first(); meter(200, 999); flip();
    Check(!repeat().reuse, "another wrapper cannot grant a repeat");
    first(); meter(200, 20, false); flip();
    Check(!repeat().reuse, "refused or unknown config");
    for (auto result : {Outcome::Occluded, Outcome::Failure, Outcome::Other})
    {
        first(); meter(); flip(result);
        const auto step = repeat();
        Check(!step.reuse && step.occluded == (result == Outcome::Occluded),
            "only S_OK orders a repeat, and only an occlusion interrupts a metered batch");
    }
    const auto outcomes = flow.Read();
    Check(outcomes.occluded == 1 && outcomes.failed == 1 && outcomes.other == 1 &&
        outcomes.forwarded == outcomes.succeeded + 3, "separate return classes");
    first(); meter(999); flip(Outcome::Occluded);
    Check(!repeat().occluded, "occlusion on an unmatched queue gives no allowance");
    first(); meter(); flip(Outcome::Occluded); flip(Outcome::Failure);
    Check(!repeat().occluded, "an intervening failed Present supersedes occlusion");
    first(); meter(); flip(Outcome::Occluded);
    Check(!flow.BeginEvaluation(original, 102, 2, 2, true).occluded && !repeat().occluded,
        "occlusion cannot cross frames or survive another evaluation");
    first(); meter(); flip();
    Check(!flow.BeginEvaluation(original, 102, 2, 2, true).reuse, "cannot cross frames");
    first(); meter(201); flip();
    const auto once = repeat();
    Check(once.reuse && !repeat().reuse && !flow.StillCurrent(once), "one use only, verified queue alias");
    first();
    auto overlapping = flow.BeginConfig(200, 20);
    meter();
    flow.EndConfig(overlapping, true);
    flip();
    Check(!repeat().reuse, "overlapping SetFlipConfig calls cancel both observations");
    first(); meter();
    auto delayed = flow.Forward(1);
    flip();
    flow.Returned(delayed, Outcome::Success, 0);
    Check(!repeat().reuse, "overlapping Presents cannot order a repeat");
    first(); meter(); flip();
    auto stale = repeat();
    flow.Retire(1); flow.Register(chain);
    Check(stale.reuse && !flow.StillCurrent(stale) && flow.Read().generation != generation,
        "resize invalidates outstanding permission, even with the same addresses");
    first(); meter(); flip();
    flow.Register({4, 60, 300, 301, 10});
    Check(!repeat().reuse && !flow.Read().generation, "ambiguous live presenters");
    flow.Retire(4);
    first(); meter(); flip();
    flow.Enable(false); flow.Enable(true);
    Check(!repeat().reuse && !flow.Read().succeeded, "Off and On invalidate the old presentation");
    first(); meter(); flip();
    auto changed = original;
    ++changed.lifetime;
    Check(!flow.BeginEvaluation(changed, 101, 2, 2, true).reuse, "reused handle is a new lifetime");
    auto late = flow.BeginConfig(200, 20);
    auto oldQuery = flow.Query();
    flow.Bind({}); flow.Bind(changed);
    flow.EndConfig(late, true);
    flow.State(oldQuery, 0, true, 3);
    Check(flow.Read().stateCalls == 0 && !flow.BeginEvaluation(changed, 101, 2, 2, true).reuse,
        "late driver result and query discarded after release and recreation");
    changed.publication = 0;
    flow.Bind(changed);
    Check(!flow.Read().generation, "missing publication proof");
}

// A Direct3D device as far as identity goes: only IUnknown's methods are ever called on it.
struct TestDevice : IUnknown
{
    explicit TestDevice(TestDevice* beneath = nullptr) : beneath(beneath) {}
    TestDevice* beneath;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        // ReShade 6.8.0 source/com_utils.hpp: IID_UnwrappedObject.
        constexpr GUID reshadeBase = {0x7f2c9a11, 0x3b4e, 0x4d6a, {0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42}};
        *out = iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12Device) ? this
            : beneath && iid == reshadeBase ? beneath : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    ID3D12Device* Device() noexcept { return reinterpret_cast<ID3D12Device*>(static_cast<IUnknown*>(this)); }
};

// #249, Cyberpunk 2077 with ReShade on an RTX 2080 Ti: V1.8.0 kept every feature at 2x. The base presenter was
// registered with the runtime's device and the feature with ReShade's, so no presenter ever matched.
void ReShadeDevice()
{
    using single_overlay::dx12::DeviceKey;
    TestDevice runtime, other, reshade(&runtime), twice(&reshade);
    const uintptr_t presenterKey = DeviceKey(runtime.Device());
    Check(presenterKey && DeviceKey(reshade.Device()) == presenterKey
        && DeviceKey(twice.Device()) == presenterKey, "one device, whichever wrapper answers for it");
    Check(DeviceKey(other.Device()) != presenterKey && !DeviceKey(nullptr), "another device, or none, stays apart");

    const Presenter base{7, 60, 200, 201, presenterKey};
    const auto generated = [&](uintptr_t featureDevice, Binding& bound) {
        Presentation flow;
        flow.Register(base);
        const Feature key{featureDevice, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110};
        flow.Bind(key);
        bound = flow.Bound();
        const auto first = flow.BeginEvaluation(key, 541, 3, 1, false);
        flow.Submitted(first, 541, 3, 1);
        // sl.dlss_g passes the queue it made the swap chain with: ReShade's object, the presenter's applicationQueue.
        flow.EndConfig(flow.BeginConfig(201, 20), true);
        flow.Returned(flow.Forward(7), Outcome::Success, 0);
        return flow.BeginEvaluation(key, 541, 3, 2, true).reuse;
    };
    Binding bound{};
    Check(generated(DeviceKey(reshade.Device()), bound) && bound == Binding::Matched,
        "a feature created through ReShade keeps its multiplier");
    Check(!generated(reinterpret_cast<uintptr_t>(reshade.Device()), bound) && bound == Binding::OtherDevice,
        "V1.8.0: the wrapper's own address matches no presenter");
    Check(!generated(DeviceKey(other.Device()), bound) && bound == Binding::OtherDevice,
        "a presenter on another device still proves nothing");
}

void Bindings()
{
    Presentation flow;
    const Feature key{10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110};
    Check(flow.Bound() == Binding::NoFeature, "nothing bound yet");
    flow.Bind(key);
    Check(flow.Bound() == Binding::NoPresenter, "a feature without any presenter");
    // nopresenter.1: beside OptiScaler there is never one. Metering alone admits a shared output there, and nowhere else.
    Check(!flow.BeginEvaluation(key, 265, 2, 2, true).reuse && AdmitsUnobserved(flow.Bound(), true)
        && !AdmitsUnobserved(flow.Bound(), false), "no output layer: the driver's metering decides");
    for (const auto other : {Binding::NoFeature, Binding::FgOff, Binding::Overflow, Binding::OtherDevice, Binding::Ambiguous,
            Binding::Matched})
        Check(!AdmitsUnobserved(other, true), "a layer that is there has to prove it");
    flow.Register({3, 61, 400, 401, 11});
    Check(flow.Bound() == Binding::OtherDevice, "a new presenter on another device ends the no-presenter fallback");
    flow.Bind(key);
    flow.Retire(3);
    Check(flow.Bound() == Binding::NoPresenter, "closing the last unrelated presenter restores the no-presenter state");
    flow.Register({1, 60, 200, 201, 10});
    Check(flow.Bound() == Binding::Matched, "its presenter");
    const auto generation = flow.Read().generation;
    flow.Register({3, 61, 400, 401, 11});
    flow.Retire(3);
    Check(flow.Read().generation == generation, "an unrelated presenter leaves a matched batch intact");
    flow.Register({2, 60, 300, 301, 10});
    Check(flow.Bound() == Binding::Ambiguous, "two presenters on its device");
    flow.Retire(2);
    flow.Enable(false);
    Check(flow.Bound() == Binding::FgOff, "frame generation off");
    flow.Enable(true);
    flow.Bind({});
    Check(flow.Bound() == Binding::NoFeature, "released");
}

// The First Descendant: the game's Present spans a batch. Only the base chain
// returns between generated indices, including when both layers use one device.
void ManualStreamlineBatch()
{
    constexpr uint64_t game = 1, output = 2, frame = 486;
    constexpr uintptr_t gameQueue = 200, nativeQueue = 300, texture = 0xB00;
    const Feature key{10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110};
    const Presenter base{output, key.luid, nativeQueue, 301, key.device};
    for (int count : {2, 5})
    {
        Presentation flow;
        flow.Register(base);
        flow.Bind(key);
        const auto outer = flow.Forward(game);
        Check(!outer.generation, "the containing application Present does not enter the base accounting");
        ampere_policy::Batch batch;
        for (int i = 1; i <= count; ++i)
        {
            const auto step = flow.BeginEvaluation(key, frame, count, i, batch.RepeatsOutput(texture));
            const bool ordered = step.reuse && flow.StillCurrent(step);
            Check(ordered == (i > 1) && batch.Accepts(frame, count, i, texture, ordered),
                "shared output admitted only after the preceding native return in the same batch");
            batch.Complete(frame, count, i, texture, true, ordered);
            flow.Submitted(step, frame, count, i);
            if (i == 1) flow.EndConfig(flow.BeginConfig(nativeQueue, key.wrapper), true);
            flow.Returned(flow.Forward(output), Outcome::Success, 0);
        }
        flow.Returned(flow.Forward(output), Outcome::Success, 0); // real frame
        flow.Returned(outer, Outcome::Success, 0);
        const auto d = flow.Read();
        Check(!batch.failed && d.submitted == uint64_t(count) && d.completed == 1 && d.succeeded == uint64_t(count + 1)
            && !d.refusedRepeats && !d.mismatches, "3x/6x accounting includes each native return exactly once");
    }

    Presentation flow;
    flow.Register(base);
    flow.Bind(key);
    ampere_policy::Feature feature{};
    // #281: a run of occluded Presents while tabbed away must not permanently cap the feature at 2x.
    for (unsigned n = 0; n <= ampere_policy::Feature::kUnmeteredRepeatAllowance; ++n)
    {
        const auto first = flow.BeginEvaluation(key, frame + n, 5, 1, false);
        flow.Submitted(first, frame + n, 5, 1);
        flow.EndConfig(flow.BeginConfig(nativeQueue, key.wrapper), true);
        flow.Returned(flow.Forward(output), Outcome::Occluded, DXGI_STATUS_OCCLUDED);
        const auto step = flow.BeginEvaluation(key, frame + n, 5, 2, true);
        Check(step.occluded && !step.reuse && !flow.StillCurrent(step),
            "an occluded interval is refused without spending the unmetered allowance");
    }
    const auto resumed = flow.BeginEvaluation(key, frame + 10, 5, 1, false);
    flow.Submitted(resumed, frame + 10, 5, 1);
    flow.EndConfig(flow.BeginConfig(nativeQueue, key.wrapper), true);
    flow.Returned(flow.Forward(output), Outcome::Success, 0);
    const auto next = flow.BeginEvaluation(key, frame + 10, 5, 2, true);
    Check(!next.occluded && next.reuse && flow.StillCurrent(next), "a new metered batch can resume after Alt-Tab");
    flow.Bind(key);
    for (int n = 0; n < 5; ++n)
    {
        const auto first = flow.BeginEvaluation(key, frame + n, 5, 1, false);
        flow.Submitted(first, frame + n, 5, 1);
        flow.EndConfig(flow.BeginConfig(n == 0 ? gameQueue : nativeQueue, key.wrapper), true);
        // A foreign queue paired with a native return, then four outer-only
        // returns. Neither combination may authorize writing the shared texture.
        flow.Returned(flow.Forward(n == 0 ? output : game), Outcome::Success, 0);
        const auto step = flow.BeginEvaluation(key, frame + n, 5, 2, true);
        Check(!step.reuse && !step.occluded && feature.LatchRepeatedOutput() == (n == 4),
            "five missing proofs retain the existing per-feature 2x fallback");
    }
    Check(flow.Read().refusedRepeats == 5 && flow.Read().completed == 0,
        "no false completion from successful game-level Presents");
}

int main()
{
    PresentationCases();
    ManualStreamlineBatch();
    ReShadeDevice();
    Bindings();
    // The ini goes beside this executable, not in %TEMP%: an executable under a
    // folder with a Low mandatory label runs at Low integrity and cannot create
    // files in the user's %TEMP%, but can in its own build folder.
    wchar_t self[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring ini(self, length);
    ini.resize(ini.find_last_of(L"\\/") + 1);
    ini += L"AmpereFlipObserverTests-" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    if (!length || length >= MAX_PATH || !WritePrivateProfileStringW(kSection, kKey, L"1", ini.c_str()))
    {
        std::cout << "SETUP cannot write the test ini beside the executable (error " << GetLastError() << ")\n";
        return 2;
    }
    Check(WithValue(ini, nullptr) == Setting::eDefault, "missing file follows the default");
    Check(WithValue(ini, L"1") == Setting::eOn && WithValue(ini, L"TRUE") == Setting::eOn
        && WithValue(ini, L"on") == Setting::eOn, "1, true and on are on");
    Check(WithValue(ini, L"0") == Setting::eOff && WithValue(ini, L"false") == Setting::eOff
        && WithValue(ini, L"Off") == Setting::eOff, "0, false and off are off");
    Check(WithValue(ini, L"2") == Setting::eInvalid && WithValue(ini, L"yes please") == Setting::eInvalid,
        "anything else is invalid (follows the default)");
    Check(WithValue(ini, L"") == Setting::eDefault, "an empty value follows the default");
    DeleteFileW(ini.c_str());
    WritePrivateProfileStringW(L"Other", kKey, L"0", ini.c_str());
    Check(ReadSetting(ini.c_str()) == Setting::eDefault, "the key in another section is ignored");
    DeleteFileW(ini.c_str());
    Check(ReadSetting(nullptr) == Setting::eDefault && ReadSetting(L"") == Setting::eDefault, "no path follows the default");
    // Test builds: on unless turned off.
    Check(kOnByDefault && Enabled(Setting::eDefault) && Enabled(Setting::eInvalid) && Enabled(Setting::eOn)
        && !Enabled(Setting::eOff), "the flip-metering path is on by default; only 0/false/off turn it off");

    Params params{kParamsV2, 4, 0, 4, 33.3f, 0};
    uint32_t version = 0, frames = 0;
    Check(ReadParams(&params, version, frames) && version == kParamsV2 && frames == 4, "V2 params read");
    Check(!ReadParams(nullptr, version, frames) && !version && !frames, "null params refused");
    Check(!ReadParams(reinterpret_cast<const void*>(0x10), version, frames) && !version && !frames,
        "an unreadable params pointer is refused (SEH)");

    const uint8_t capsQuery[]{0x90, 0xB9, 0x9D, 0xB1, 0x94, 0x61, 0xC3};
    const uint8_t setFlipQuery[]{0xB9, 0x42, 0x8C, 0x14, 0xF3, 0xC3};
    Check(ContainsCapsQuery(capsQuery, sizeof(capsQuery)) && !ContainsCapsQuery(setFlipQuery, sizeof(setFlipQuery))
        && !ContainsCapsQuery(capsQuery, 4) && !ContainsCapsQuery(nullptr, 16), "caps-query generation marker");
    Check(!ImageQueriesCaps(nullptr), "no image, no caps query");
    // A loaded image: the System32 kernel32.dll has executable sections but no caps query.
    Check(!ImageQueriesCaps(GetModuleHandleW(L"kernel32.dll")), "a loaded image without the caps query");

    // Opt-in off: a metered call is recorded but never makes repeats admissible.
    testing::Reset();
    Configure(false);
    Configure(true);
    Check(Configured() && !OptIn(), "configuration latches its first value");
    Observe(kParamsV2, 4, 0);
    Check(!Active() && Read().metered == 1, "without the opt-in metering is recorded, not admitted");

    testing::Reset();
    Configure(true);
    Check(OptIn() && !Active() && !Observing(), "opt-in starts inactive and unobserved");
    MarkObserving();
    Check(Observing(), "observing once SetFlipConfig is forwarded");
    Check(!Observe(kParamsV2, 0, 0) && !Active(), "CPU-paced call (nFramesPerBatch 0) stays inactive");
    Check(Observe(kParamsV2, 4, 0) && Active(), "metered V2 call activates");
    Check(!Observe(kParamsV1, 2, 0) && Active(), "metered V1 fallback stays active");
    Check(Observe(kParamsV2, 4, -9) && !Active(), "a refused call deactivates");
    Check(Observe(kParamsV2, 6, 0) && Active(), "6 frames per batch is within capacity");
    Check(Observe(kParamsV2, 7, 0) && !Active(), "more frames per batch than capacity deactivates");
    Observe(kParamsV2, 3, 0);
    Check(Observe(0x30018u, 3, 0) && !Active(), "an unknown params version deactivates");
    Observe(kParamsV2, 3, 0);
    Check(Observe(0, 0, 0) && !Active(), "an unreadable params block deactivates");
    const auto counters = Read();
    Check(counters.calls == 10 && counters.metered == 5 && counters.unmetered == 3 && counters.ignored == 2,
        "calls are classified and counted");
    Check(counters.lastVersion == 0 && counters.lastFramesPerBatch == 0 && counters.transitions >= 8,
        "last call and transitions are recorded");
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
