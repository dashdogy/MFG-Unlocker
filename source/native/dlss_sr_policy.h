#pragma once

#include "dlssg_preset_policy.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

// DLSS Super Resolution and Ray Reconstruction detection and live preset
// switching (standalone). The NGX runtime route (D3D12 and Vulkan) sees every
// SuperSampling and RayReconstruction Create, Evaluate and Release. A selected
// preset reaches the provider through the six *.Hint.Render.Preset.* keys of its
// feature on the game's parameter object at each Create (restored after the call).
//
// Each provider reads its DRS preset key once, when NGX initializes it (310.9.16
// NGXDLAA / NGXDLSSD ReadValuesFromDRS), and a value found there (an NVIDIA app
// override) outranks every later hint. With a preset selected at that read, the
// read answers "not set", so the hints decide for the whole session. With
// game/driver selected, the driver's answer passes. dlss_sr_override.h preserves that
// answer on structurally supported RTX 40 routes and temporarily suppresses the
// effective cached word inside the provider's own preset selector, serialized
// with its cache readers/writer. It restores the original value before returning
// and retains no per-device pointer. Unsupported routes keep the init-time
// suppression/restart behavior below.
//
// Hints are read only at Create. A live change therefore re-creates
// the feature inside the game's own Evaluate, on the game's command list and
// with the game's parameter object (only when it is the object of the game's
// Create). Streamline reuses that object for optimal-settings queries and SR/RR;
// replay the original handle's captured creation scalars/hints for Create and
// restore the current values before Evaluate. It evaluates the new handle in
// place of the game's. The game's handle stays alive until the game releases
// it, so its address cannot be reused while the game still holds it. A
// replaced handle of ours is released on the render thread after a few more
// frames, like Streamline's sl.dlss, which re-creates on a preset change and
// releases the old feature three frames later.
namespace dlss_sr
{
enum class Kind : uint8_t { eSuperResolution, eRayReconstruction };

// NVSDK_NGX_DLSS_Hint_Render_Preset (NGX SDK 310.9.x). The DRS key takes the
// same values. 0 leaves the game's hints and the driver profile untouched.
inline constexpr uint32_t kGameOrDriver = 0;
inline constexpr uint32_t kPresetJ = 10;
inline constexpr uint32_t kPresetK = 11;
inline constexpr uint32_t kPresetL = 12;
inline constexpr uint32_t kPresetM = 13;
inline constexpr uint32_t kDrsPresetSetting = 0x10E41DF3u;
// NVSDK_NGX_RayReconstruction_Hint_Render_Preset: D transformer, E newer
// transformer, F RR2 (310.9.16 requires driver 580 or newer for F).
inline constexpr uint32_t kRrPresetD = 4;
inline constexpr uint32_t kRrPresetE = 5;
inline constexpr uint32_t kRrPresetF = 6;
inline constexpr uint32_t kDrsRrPresetSetting = 0x10E41DF7u;
// The NVIDIA app's "Latest": the provider picks its newest preset per mode.
inline constexpr uint32_t kDrsLatest = 0xFFFFFFu;

constexpr bool IsOverride(uint32_t preset) noexcept
{
    return preset >= kPresetJ && preset <= kPresetM;
}

constexpr bool IsValidSelection(uint32_t preset) noexcept
{
    return preset == kGameOrDriver || IsOverride(preset);
}

constexpr bool IsRrOverride(uint32_t preset) noexcept
{
    return preset >= kRrPresetD && preset <= kRrPresetF;
}

constexpr bool IsValidRrSelection(uint32_t preset) noexcept
{
    return preset == kGameOrDriver || IsRrOverride(preset);
}

constexpr bool IsOverrideFor(Kind kind, uint32_t preset) noexcept
{
    return kind == Kind::eSuperResolution ? IsOverride(preset) : IsRrOverride(preset);
}

// router.1: whether a feature that rested while another one ran can be taken up again. With presets L and M it breaks: once its picture
// grows after that, bright stripes appear and stay, whether it starts over or not (NgxRouter, 24 Dec 2026, DLSS 310.9 on an RTX 4080). A new
// one does not, and J, K and Ray Reconstruction showed none. DLSS's own choice can be L or M.
constexpr bool ServesAgain(Kind kind, uint32_t preset) noexcept
{ return kind == Kind::eRayReconstruction || preset == kPresetJ || preset == kPresetK; }
constexpr bool IsValidSelectionFor(Kind kind, uint32_t preset) noexcept
{
    return kind == Kind::eSuperResolution ? IsValidSelection(preset) : IsValidRrSelection(preset);
}

// NVSDK_NGX_PerfQuality_Value -> index of the hint key the provider reads.
enum class HintKey : uint8_t { ePerformance, eBalanced, eQuality, eUltraPerformance, eUltraQuality, eDlaa, eCount };
constexpr HintKey HintForQuality(int32_t perfQuality) noexcept
{
    switch (perfQuality)
    {
    case 0: return HintKey::ePerformance;
    case 1: return HintKey::eBalanced;
    case 2: return HintKey::eQuality;
    case 3: return HintKey::eUltraPerformance;
    case 4: return HintKey::eUltraQuality;
    case 5: return HintKey::eDlaa;
    default: return HintKey::eCount;
    }
}
using HintNames = std::array<const char*, static_cast<size_t>(HintKey::eCount)>;
inline constexpr HintNames kHintNames{
    "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.Balanced",
    "DLSS.Hint.Render.Preset.Quality", "DLSS.Hint.Render.Preset.UltraPerformance",
    "DLSS.Hint.Render.Preset.UltraQuality", "DLSS.Hint.Render.Preset.DLAA"};
inline constexpr HintNames kRrHintNames{
    "RayReconstruction.Hint.Render.Preset.Performance", "RayReconstruction.Hint.Render.Preset.Balanced",
    "RayReconstruction.Hint.Render.Preset.Quality", "RayReconstruction.Hint.Render.Preset.UltraPerformance",
    "RayReconstruction.Hint.Render.Preset.UltraQuality", "RayReconstruction.Hint.Render.Preset.DLAA"};
constexpr const HintNames& HintNamesFor(Kind kind) noexcept
{
    return kind == Kind::eSuperResolution ? kHintNames : kRrHintNames;
}

// The keys an SR or RR Create consumes besides the preset hints
// (NGX_D3D12_CREATE_DLSS_EXT, NGX_D3D12_CREATE_DLSSD_EXT, sl.dlss 2.14). A live
// re-create replays these captured values on the exact current parameter object,
// then restores the current query/evaluation values before forwarding Evaluate.
struct CreateKeys
{
    enum : uint32_t
    {
        eWidth = 1u << 0, eHeight = 1u << 1, eOutWidth = 1u << 2, eOutHeight = 1u << 3,
        eCreationNodeMask = 1u << 4, eVisibilityNodeMask = 1u << 5,
        ePerfQuality = 1u << 6, eCreateFlags = 1u << 7, eOutputSubrects = 1u << 8,
        eDenoiseMode = 1u << 9, eRoughnessMode = 1u << 10, eUseHwDepth = 1u << 11,
        eRequired = eWidth | eHeight | eOutWidth | eOutHeight,
    };
    uint32_t present = 0;
    uint32_t width = 0, height = 0, outWidth = 0, outHeight = 0;
    uint32_t creationNodeMask = 0, visibilityNodeMask = 0;
    int32_t perfQuality = -1, createFlags = 0, outputSubrects = 0;
    int32_t denoiseMode = 0;
    uint32_t roughnessMode = 0, useHwDepth = 0;
    uint32_t signedValues = 0;

    bool Complete() const noexcept { return (present & eRequired) == eRequired; }
    friend bool operator==(const CreateKeys&, const CreateKeys&) = default;
};

// Why the selection is not live on the evaluated feature (0 = it is, or nothing is pending).
enum class Unavailable : uint32_t
{
    eNone = 0,
    // Another parameter object, or the captured keys cannot be safely replayed.
    eParameters = 1,
    // The provider refused the re-create.
    eCreateFailed = 2,
    // Too many replaced handles are still waiting for release.
    eCapacity = 3,
    // The NGX runtime route of this graphics API is not covered (D3D12,
    // Vulkan and D3D11 are).
    eGraphicsApi = 4,
    // The provider cached an NVIDIA app preset override at its initialization.
    eDriverOverride = 5,
};

// Release a replaced handle only after the game evaluated its feature this
// many more times (one per rendered frame) and this much time passed.
inline constexpr uint64_t kRetireFrames = 4;
inline constexpr uint64_t kRetireMs = 250;
// A feature counts as running while the game evaluated it this recently.
inline constexpr uint64_t kRunningMs = 1000;

// The NGX runtime entry of a Create: a live re-create
// enters the same one as the game's Create.
enum class CreateApi : uint8_t { eD3D12, eVulkan, eVulkan1, eD3D11 };

struct CreateRecord
{
    size_t route = 0;
    uintptr_t handle = 0;
    uintptr_t parameters = 0;
    Kind kind = Kind::eSuperResolution;
    CreateApi api = CreateApi::eD3D12;
    // Vulkan CreateFeature1 only: the VkDevice the game named (identity; the
    // game keeps it alive while its feature lives).
    uintptr_t device = 0;
    CreateKeys keys{};
    std::array<uint32_t, kHintNames.size()> hints{};
    uint32_t hintsPresent = 0, hintsSigned = 0;
    // The game's own hint for its quality mode (0 when absent).
    uint32_t gameHint = 0;
    // The selection this Create received (0 = game/driver).
    uint32_t preset = 0;
};

// dlssquality.2: the render size and quality mode a feature is made for.
struct Shape
{
    uint32_t width = 0, height = 0;
    int32_t quality = -1;
    friend bool operator==(const Shape&, const Shape&) = default;
};
constexpr Shape ShapeOf(const CreateKeys& keys) noexcept { return {keys.width, keys.height, keys.perfQuality}; }

enum class Action : uint8_t
{
    // Evaluate `handle` (the game's own or the current replacement).
    eForward,
    // Create a replacement for `preset` with the game's parameter object, then
    // evaluate it; report the outcome through Recreated.
    eRecreate,
};

struct Plan
{
    Action action = Action::eForward;
    uintptr_t handle = 0;
    uint32_t preset = 0;
    CreateRecord creation{};
    bool reshape = false;   // the re-create is for another render size (creation.keys has it)
    uintptr_t from = 0;   // router.2: the one of ours whose place `handle` takes with this evaluation; 0: none, or not one to take over from
};

struct FeatureView
{
    bool valid = false;
    CreateKeys keys{};
    uint32_t gameHint = 0;
    // Preset of the handle the game's evaluations currently reach.
    uint32_t activePreset = 0;
    uintptr_t handle = 0;   // that handle; 0: none is left
    bool replaced = false;
    Unavailable unavailable = Unavailable::eNone;
};

struct Counters
{
    uint64_t releases = 0;
    uint64_t recreateFailures = 0;
    uint64_t srCreates = 0;
    uint64_t rrCreates = 0;
    uint32_t liveSr = 0;
    uint32_t liveRr = 0;
    uint32_t retiredPending = 0;
    // A successful Create could not be recorded (table full): never switch it.
    bool overflow = false;
};

// calm.1: a feature that is taken up again goes on with the picture it had, of seconds ago: with a moving camera thin things are twice as far
// off for several frames as with one that starts over (SrPicture, 24 Dec 2026). Notes every evaluation and tells which one that is.
class Idle
{
public:
    // Not a game that stops for a while: others have to have been evaluated meanwhile, and more than the views of one frame.
    static constexpr uint64_t kEvaluations = 8, kMs = 250;
    bool StartsOver(size_t route, uintptr_t handle, uint64_t nowMs) noexcept
    {
        if (!handle) return false;
        ++count_;
        Seen* place = &seen_[0];
        for (Seen& seen : seen_)
        {
            if (seen.handle == handle && seen.route == route)
            {
                const bool idle = count_ - seen.count > kEvaluations && nowMs - seen.ms >= kMs;
                seen.count = count_;
                seen.ms = nowMs;
                return idle;
            }
            if (seen.count < place->count) place = &seen;
        }
        *place = {route, handle, count_, nowMs};
        return false;
    }

private:
    struct Seen { size_t route = 0; uintptr_t handle = 0; uint64_t count = 0, ms = 0; };
    std::array<Seen, 16> seen_{};
    uint64_t count_ = 0;
};

// Pure bookkeeping for one process. The caller serializes every call (one
// mutex) and performs every native Create/Evaluate/Release itself. Selections
// passed in belong to the feature's kind (SR or RR presets).
template <size_t Features = 8, size_t Retired = 8>
class Tracker
{
public:
    bool Created(const CreateRecord& record, uint64_t nowMs) noexcept
    {
        if (!record.handle) return false;
        ++(record.kind == Kind::eSuperResolution ? counters_.srCreates : counters_.rrCreates);
        // A recycled address of a feature the game already released.
        if (Feature* stale = Find(record.route, record.handle)) *stale = {};
        for (auto& feature : features_)
        {
            if (feature.record.handle) continue;
            feature = {};
            feature.record = record;
            feature.activePreset = record.preset;
            feature.activeShape = feature.wantedShape = ShapeOf(record.keys);
            feature.createdMs = nowMs;
            Count();
            return true;
        }
        counters_.overflow = true;
        return false;
    }

    // dlssquality.2: the game renders at another size than its feature was made for, because the mod changed the
    // engine's scale. The next Evaluate makes a feature for that size, or goes back to the game's own when it is
    // the size of that one. quality -1: the game's own mode.
    void Reshape(size_t route, uintptr_t handle, Shape shape) noexcept
    {
        Feature* feature = Find(route, handle);
        if (!feature || !shape.width || !shape.height) return;
        if (shape.quality < 0) shape.quality = feature->record.keys.perfQuality;
        feature->wantedShape = shape;
        feature->failedShape = {};
    }

    // dlssquality.6: a feature for `shape` is to be made ahead, on another thread, while the one there is goes on. `out`
    // is what it is made with and `number` names it. False: not now (one is under way, or nothing is free).
    // `again`: the feature of ours that rests and is to get this size in place of a Create (Ray Reconstruction), from `againMs` on; 0: none.
    bool Preparing(size_t route, uintptr_t handle, Shape shape, uint32_t selection, bool fixedByDriver, uint64_t nowMs,
        CreateRecord& out, uint64_t& number, uintptr_t* again = nullptr, uint64_t* againMs = nullptr) noexcept
    {
        Feature* feature = Find(route, handle);
        if (!feature || feature->preparing || feature->creating || !shape.width || !shape.height
            || !feature->record.keys.Complete()) return false;
        if (fixedByDriver || !IsValidSelectionFor(feature->record.kind, selection) || feature->failedSelection == selection)
            selection = feature->activePreset;
        if (again) *again = 0;
        const bool turns = turns_ && again && againMs && feature->record.kind == Kind::eRayReconstruction;
        const auto takes = [&](uint32_t preset, Shape made) { return preset == selection && Takes(made, shape, feature->record.keys.outWidth); };
        if (turns && feature->prepared && takes(feature->preparedPreset, feature->preparedShape))
        {
            // Nobody has used it yet: it gets this size instead.
            *again = feature->prepared;
            *againMs = nowMs;
        }
        else if (feature->prepared && !LayAside(*feature, nowMs)) return false;
        feature->prepared = 0;
        // The one that has rested longest: the GPU is done with it first.
        Resting* rested = nullptr;
        if (turns && !*again)
            for (Resting& one : feature->resting)
                if (one.handle && takes(one.preset, one.shape) && (!rested || one.ms < rested->ms)) rested = &one;
        if (rested)
        {
            *again = rested->handle;
            *againMs = rested->ms + kRetireMs;
            *rested = {};
        }
        feature->preparing = number = ++prepares_;
        out = feature->record;
        out.preset = selection;
        out.keys.width = shape.width;
        out.keys.height = shape.height;
        if (shape.quality >= 0 && out.keys.present & CreateKeys::ePerfQuality) out.keys.perfQuality = shape.quality;
        Count();
        return true;
    }
    // Its outcome (`made` is what Preparing named, `created` 0: DLSS refused). True: the feature is kept for the Evaluate
    // that wants its size. Otherwise nobody waits for it any more and the caller releases it.
    bool Prepared(size_t route, uintptr_t handle, uint64_t number, const CreateRecord& made, uintptr_t created,
        uint64_t nowMs) noexcept
    {
        Feature* feature = Find(route, handle);
        if (!feature || !number || feature->preparing != number) return false;
        feature->preparing = 0;
        if (!created) { feature->notAhead = made.preset; return false; }   // tried in the frame, which has the last word
        feature->prepared = created;
        feature->preparedShape = ShapeOf(made.keys);
        feature->preparedPreset = made.preset;
        feature->preparedMs = nowMs;
        Count();
        return true;
    }

    // dlssquality.8: after an Evaluate that left a preset change for later: the size to make it for (Preparing). Not while
    // another feature is under way or waits for its size.
    bool TakePreset(size_t route, uintptr_t handle, Shape& shape) noexcept
    {
        Feature* feature = Find(route, handle);
        if (!feature || !feature->presetWanted || feature->preparing || feature->prepared) return false;
        feature->presetWanted = false;
        shape = feature->activeShape;
        return true;
    }
    // It could not be started: the next Evaluate makes the preset's feature itself.
    void NotAhead(size_t route, uintptr_t handle, uint32_t selection) noexcept
    { if (Feature* feature = Find(route, handle)) feature->notAhead = selection; }
    // The feature that is evaluated has another preset than `selection`.
    bool OtherPreset(size_t route, uintptr_t handle, uint32_t selection) const noexcept
    {
        const Feature* feature = Find(route, handle);
        return feature && IsValidSelectionFor(feature->record.kind, selection) && selection != feature->activePreset
            && selection != feature->failedSelection;
    }

    // dlssquality.4: the game was handed this feature again for a Create of its own: from now on it evaluates with that
    // Create's parameter object, which a re-create has to use.
    void Shared(size_t route, uintptr_t handle, uintptr_t parameters) noexcept
    { if (Feature* feature = Find(route, handle)) feature->record.parameters = parameters; }

    // True when an Evaluate of `handle` with `selection` would try a re-create,
    // so the caller reads the parameter object's create keys first.
    bool NeedsKeys(size_t route, uintptr_t handle, uint32_t selection, bool fixedByDriver) const noexcept
    {
        const Feature* feature = Find(route, handle);
        return feature && !feature->creating && (WantsShape(*feature) || (!fixedByDriver
            && IsValidSelectionFor(feature->record.kind, selection) && selection != feature->activePreset
            && (selection != feature->record.preset || !(feature->activeShape == ShapeOf(feature->record.keys)) || !ServesAgain(feature->record.kind, selection))
            && selection != feature->failedSelection));
    }

    bool Tracked(size_t route, uintptr_t handle, Kind* kind = nullptr) const noexcept
    {
        const Feature* feature = Find(route, handle);
        if (feature && kind) *kind = feature->record.kind;
        return feature != nullptr;
    }

    // The keys a tracked handle was created with (feeddlss5.1). False: not a feature of ours to know.
    bool KeysOf(size_t route, uintptr_t handle, CreateKeys& keys) const noexcept
    {
        const Feature* feature = Find(route, handle);
        if (feature) keys = feature->record.keys;
        return feature != nullptr;
    }

    // Decides which handle an Evaluate of the game's `handle` reaches. `keys`
    // is null when the caller did not read them (NeedsKeys was false); a
    // re-create then waits for the next Evaluate. `fixedByDriver`: the provider
    // cached an NVIDIA app override, so no hint can change its preset. A
    // replaced handle due for release is reported by DueRetired, not here.
    Plan Evaluate(size_t route, uintptr_t handle, uintptr_t parameters, const CreateKeys* keys,
        uint32_t selection, uint64_t nowMs, bool fixedByDriver = false, bool ahead = false) noexcept
    {
        Feature* feature = Find(route, handle);
        if (!feature) return {Action::eForward, handle, 0};
        feature->presetWanted = false;
        ++feature->evaluates;
        feature->lastEvaluateMs = nowMs;
        const uintptr_t active = Active(*feature);
        // Another thread is re-creating this feature: keep the current handle.
        if (feature->creating) return {Action::eForward, active, feature->activePreset};
        const bool reshape = WantsShape(*feature);
        if (!IsValidSelectionFor(feature->record.kind, selection) || selection == feature->activePreset)
        {
            if (selection == feature->activePreset) feature->unavailable = Unavailable::eNone;
            if (!reshape) return {Action::eForward, active, feature->activePreset};
            selection = feature->activePreset;
        }
        // A preset that cannot change does not hold a new size back.
        else if (reshape && (fixedByDriver || feature->failedSelection == selection)) selection = feature->activePreset;
        const Shape shape = reshape ? feature->wantedShape : feature->activeShape;
        // Made ahead for this size and preset: no Create needed.
        if ((reshape || selection != feature->activePreset) && feature->prepared && feature->preparedShape == shape && feature->preparedPreset == selection)
        {
            const uintptr_t left = Before(*feature, selection);
            // One with another preset is of no use for the next size.
            if (!Leave(*feature, selection, nowMs)) return {Action::eForward, active, feature->activePreset};
            if (!feature->replacement) LeaveNative(*feature, nowMs);
            feature->replacement = feature->prepared;
            feature->prepared = 0;
            feature->activePreset = selection;
            feature->activeShape = shape;
            feature->failedSelection = feature->notAhead = UINT32_MAX;
            feature->unavailable = Unavailable::eNone;
            Count();
            Plan taken{Action::eForward, feature->replacement, feature->activePreset};
            taken.from = left;
            return taken;
        }
        // Back to the preset and the size of the game's own handle: no Create needed.
        if (!feature->nativeGone && selection == feature->record.preset && shape == ShapeOf(feature->record.keys)
            && ServesAgain(feature->record.kind, selection))
        {
            const uintptr_t left = Before(*feature, selection);
            if (!Leave(*feature, selection, nowMs))
            {
                feature->unavailable = Unavailable::eCapacity;
                return {Action::eForward, active, feature->activePreset};
            }
            feature->replacement = 0;
            feature->activePreset = feature->record.preset;
            feature->activeShape = shape;
            feature->unavailable = Unavailable::eNone;
            Count();
            Plan back{Action::eForward, handle, feature->activePreset};
            back.from = left;
            return back;
        }
        if (!reshape && feature->failedSelection == selection)
            return {Action::eForward, active, feature->activePreset};
        if (!reshape && fixedByDriver) return Fail(*feature, selection, Unavailable::eDriverOverride);
        if (!keys) return {Action::eForward, active, feature->activePreset};
        if (parameters != feature->record.parameters || !feature->record.keys.Complete() || !keys->Complete()
            || (keys->present & feature->record.keys.present) != feature->record.keys.present)
        {
            if (!reshape) return Fail(*feature, selection, Unavailable::eParameters);
            feature->failedShape = shape;
            return {Action::eForward, active, feature->activePreset};
        }
        if (feature->replacement && RetiredFree() == 0)
        {
            if (!reshape) return Fail(*feature, selection, Unavailable::eCapacity);
            return {Action::eForward, active, feature->activePreset};   // a handle is due for release soon
        }
        // dlssquality.8: another preset for the same size can wait for a feature made on the mod's thread (TakePreset), and
        // the one there goes on until then.
        if (ahead && !reshape && active && feature->notAhead != selection)
        {
            feature->presetWanted = true;
            return {Action::eForward, active, feature->activePreset};
        }
        feature->creating = true;
        feature->pendingShape = shape;
        Plan plan{Action::eRecreate, active, selection, feature->record, reshape};
        plan.creation.keys.width = shape.width;
        plan.creation.keys.height = shape.height;
        if (plan.creation.keys.present & CreateKeys::ePerfQuality) plan.creation.keys.perfQuality = shape.quality;
        return plan;
    }

    // Outcome of an eRecreate. Returns the handle to evaluate now; `adopted`
    // is false when the game's feature is gone and the caller must release
    // `created` itself (it was never evaluated).
    uintptr_t Recreated(size_t route, uintptr_t handle, uint32_t preset, uintptr_t created,
        uint64_t nowMs, bool& adopted) noexcept
    {
        adopted = false;
        Feature* feature = Find(route, handle);
        if (!feature || !feature->creating)
            return created ? 0 : handle;
        feature->creating = false;
        const uintptr_t previous = Active(*feature);
        if (!created)
        {
            ++counters_.recreateFailures;
            if (!previous)
            {
                // Nothing is left to evaluate: the next frame tries the size the game made its own for.
                feature->wantedShape = ShapeOf(feature->record.keys);
                feature->failedShape = {};
                return 0;
            }
            // The size first: without it, the next Evaluate tries the preset alone.
            if (!(feature->pendingShape == feature->activeShape)) feature->failedShape = feature->pendingShape;
            else Fail(*feature, preset, Unavailable::eCreateFailed);
            return previous;
        }
        if (feature->replacement && !Leave(*feature, preset, nowMs))
        {
            // Evaluate checked capacity; nothing else retires concurrently.
            ++counters_.recreateFailures;
            Fail(*feature, preset, Unavailable::eCapacity);
            return previous;
        }
        adopted = true;
        if (!feature->replacement) LeaveNative(*feature, nowMs);
        feature->replacement = created;
        feature->activePreset = preset;
        feature->activeShape = feature->pendingShape;
        feature->failedSelection = UINT32_MAX;
        feature->unavailable = Unavailable::eNone;
        Count();
        return created;
    }

    // One made ahead that no Evaluate took within this time is released like a replaced one.
    static constexpr uint64_t kPreparedMs = 5000;

    // Handles of ours due for release: not evaluated for kRetireFrames later
    // evaluations of their feature and kRetireMs. Removed from the table.
    // dlss11preset.1: `d3d11` names whose turn it is. A D3D11 handle goes
    // through D3D11's own Release, and the scene feed evaluates DLSS on D3D12
    // beside a DirectX 11 game.
    template <size_t N>
    size_t DueRetired(uint64_t nowMs, std::array<uintptr_t, N>& out, bool d3d11 = false) noexcept
    {
        size_t count = 0;
        for (auto& feature : features_)
            for (Resting& one : feature.resting)
                if (one.handle && (!turns_ || !keeps_ || one.preset != feature.activePreset) && Retire(feature, one.handle, nowMs)) one = {};   // of no use any more
        for (auto& feature : features_)
            if (feature.prepared && nowMs - feature.preparedMs > kPreparedMs && LayAside(feature, nowMs)) feature.prepared = 0;
        for (auto& retired : retired_)
        {
            if (!retired.handle || retired.d3d11 != d3d11 || count == N) continue;
            const Feature* owner = Find(retired.route, retired.owner);
            const bool frames = !owner || owner->evaluates - retired.evaluates >= kRetireFrames;
            if (!frames || nowMs - retired.ms < kRetireMs) continue;
            out[count++] = retired.handle;
            retired = {};
        }
        Count();
        return count;
    }

    // first.1: whether one feature can go on with what another one knows (dlss_memory::HandsOver). Where it cannot, none is kept for later.
    // room.1: `keeps`: there is graphics memory for those that rest. Without it the one before goes as soon as it has handed on.
    void TakeTurns(bool on, bool keeps = true) noexcept { turns_ = on; keeps_ = keeps; }
    // room.1: one that rests and has nothing that it could hand on, as those that were made without the dynamic mode: it only takes memory.
    void Unfit(uintptr_t handle, uint64_t nowMs) noexcept
    {
        for (auto& feature : features_)
            for (Resting& one : feature.resting)
                if (handle && one.handle == handle && Retire(feature, handle, nowMs)) one = {};
        Count();
    }
    // One that was made ahead, that no Evaluate took and that rests from now on: its memory can go. 0: none since the last call.
    uintptr_t LaidAside() noexcept { const uintptr_t handle = laidAside_; laidAside_ = 0; return handle; }

    // dlssquality.7: every DLSS feature goes at once, the game's own included, because DLSS keeps the memory of each size
    // it ever had until none is left (measured with 310.9.16, presets L and M, whatever FreeMemOnReleaseFeature says). The
    // game goes on with its handle: the Evaluate after this makes a feature for `shape` behind it. `out` in the order of
    // release; 0: not now, because another feature is there, one is under way, or it could not be made again.
    template <size_t N>
    size_t Purge(size_t route, uintptr_t handle, uintptr_t parameters, const CreateKeys& keys, Shape shape,
        std::array<uintptr_t, N>& out) noexcept
    {
        static_assert(N >= Retired + 3 + kRests);
        Feature* const feature = Find(route, handle);
        if (!feature || feature->preparing || feature->creating || !shape.width || !shape.height
            || parameters != feature->record.parameters || !feature->record.keys.Complete() || !keys.Complete()
            || (keys.present & feature->record.keys.present) != feature->record.keys.present) return 0;
        for (const auto& other : features_) if (other.record.handle && &other != feature) return 0;
        for (const auto& retired : retired_)
            if (retired.handle && (retired.route != route || retired.owner != handle)) return 0;
        size_t count = 0;
        if (!feature->nativeGone) out[count++] = handle;
        for (auto& retired : retired_)
        {
            if (retired.handle) out[count++] = retired.handle;
            retired = {};
        }
        if (feature->prepared) out[count++] = feature->prepared;
        for (Resting& one : feature->resting)
        {
            if (one.handle) out[count++] = one.handle;
            one = {};
        }
        if (feature->replacement) out[count++] = feature->replacement;
        feature->nativeGone = true;
        feature->prepared = feature->replacement = 0;
        if (shape.quality < 0) shape.quality = feature->record.keys.perfQuality;
        feature->activeShape = feature->failedShape = {};
        feature->wantedShape = shape;
        feature->failedSelection = UINT32_MAX;
        Count();
        return count;
    }
    // calm.1: the feature made ahead, that nothing evaluates yet; 0: there is none.
    uintptr_t Unseen(size_t route, uintptr_t handle) const noexcept
    {
        const Feature* const feature = Find(route, handle);
        return feature && !feature->creating ? feature->prepared : 0;
    }
    // reactive.1: the game's own feature goes when another one has been in its place for a while: Ray Reconstruction's keeps up to 1.6 GB.
    // The handle to release, which the game goes on with as a name; 0: not now.
    uintptr_t DropNative(size_t route, uintptr_t handle, uint64_t nowMs) noexcept
    {
        Feature* const feature = Find(route, handle);
        if (!feature || feature->nativeGone || !feature->replacement || feature->creating || !feature->record.keys.Complete()
            || feature->evaluates - feature->nativeLeft < kRetireFrames || nowMs - feature->nativeLeftMs < kRetireMs) return 0;
        feature->nativeGone = true;
        return handle;
    }
    // memory.1: whether it still can: another one is in its place, and it is there.
    bool DropsNative(size_t route, uintptr_t handle) const noexcept
    {
        const Feature* const feature = Find(route, handle);
        return feature && !feature->nativeGone && feature->replacement && feature->record.keys.Complete();
    }
    // The game holds `handle`, and nothing of NVIDIA's is behind it any more.
    bool NativeGone(size_t route, uintptr_t handle) const noexcept
    {
        const Feature* feature = Find(route, handle);
        return feature && feature->nativeGone;
    }

    // The game releases `handle`: every handle of ours that replaced it is
    // released first (the game owns GPU completion of its feature, and ours
    // were used no later). Returns their count in `out`.
    template <size_t N>
    size_t Releasing(size_t route, uintptr_t handle, std::array<uintptr_t, N>& out) noexcept
    {
        size_t count = 0;
        Feature* feature = Find(route, handle);
        if (!feature) return 0;
        if (feature->replacement && count < N) out[count++] = feature->replacement;
        if (feature->prepared && count < N) out[count++] = feature->prepared;
        for (Resting& one : feature->resting)
        {
            if (one.handle && count < N) out[count++] = one.handle;
            one = {};
        }
        feature->prepared = 0;
        feature->preparing = 0;   // one under way is released when it is there
        for (auto& retired : retired_)
        {
            if (!retired.handle || retired.route != route || retired.owner != handle || count == N) continue;
            out[count++] = retired.handle;
            retired = {};
        }
        feature->replacement = 0;
        return count;
    }

    // After the game's own Release of `handle` returned `success`.
    void Released(size_t route, uintptr_t handle, bool success) noexcept
    {
        Feature* feature = Find(route, handle);
        if (!feature) return;
        if (success)
        {
            ++counters_.releases;
            *feature = {};
        }
        else
        {
            // The game still holds it; its own preset is what remains.
            feature->activePreset = feature->record.preset;
            feature->activeShape = feature->wantedShape = ShapeOf(feature->record.keys);
        }
        Count();
    }

    // The game's feature of `kind` evaluated most recently (or created most recently).
    FeatureView Primary(Kind kind = Kind::eSuperResolution) const noexcept
    {
        const Feature* best = nullptr;
        for (const auto& feature : features_)
        {
            if (!feature.record.handle || feature.record.kind != kind) continue;
            if (!best || Recency(feature) > Recency(*best)) best = &feature;
        }
        if (!best) return {};
        FeatureView view{};
        view.valid = true;
        view.keys = best->record.keys;
        view.keys.width = best->activeShape.width;
        view.keys.height = best->activeShape.height;
        view.keys.perfQuality = best->activeShape.quality;
        view.gameHint = best->record.gameHint;
        view.activePreset = best->activePreset;
        view.handle = Active(*best);
        view.replaced = best->replacement != 0;
        view.unavailable = best->unavailable;
        return view;
    }

    bool Running(Kind kind, uint64_t nowMs) const noexcept
    {
        for (const auto& feature : features_)
            if (feature.record.handle && feature.record.kind == kind && feature.evaluates
                && nowMs - feature.lastEvaluateMs <= kRunningMs) return true;
        return false;
    }

    const Counters& Read() const noexcept { return counters_; }

private:
    // Two for half of the output and more, one of which is evaluated or rests as well, and one for each of the dynamic mode's sizes below that
    // (dynamic_resolution::FixedSize), with room for one that somebody picked.
    static constexpr size_t kRests = 5;
    struct Resting { uintptr_t handle = 0; uint32_t preset = 0; Shape shape{}; uint64_t ms = 0; };
    // DLSS makes a feature for half of the output and more, which takes every size of these, or for one size below that, which takes no other.
    static constexpr bool Takes(Shape made, Shape shape, uint32_t outputWidth) noexcept
    {
        if (made.width == shape.width && made.height == shape.height) return true;
        return uint64_t(made.width) * 2 >= outputWidth && uint64_t(shape.width) * 2 >= outputWidth;
    }
    struct Feature
    {
        CreateRecord record{};
        uintptr_t replacement = 0;
        uint32_t activePreset = 0;
        // Selection whose live switch failed on this feature; retried only
        // after the selection changes.
        uint32_t failedSelection = UINT32_MAX;
        Unavailable unavailable = Unavailable::eNone;
        bool creating = false;
        // What the evaluated handle was made for, what the game renders now, the re-create under way, and one DLSS refused.
        Shape activeShape{}, wantedShape{}, pendingShape{}, failedShape{};
        bool nativeGone = false;   // dlssquality.7: released by Purge, the handle is only a name
        uint64_t nativeLeft = 0, nativeLeftMs = 0;   // reactive.1: when another one took its place
        // dlssquality.6: the feature made ahead for another size, and the number of the one under way.
        uintptr_t prepared = 0;
        Shape preparedShape{};
        uint32_t preparedPreset = 0;
        uint64_t preparedMs = 0, preparing = 0;
        std::array<Resting, kRests> resting{};   // router.2: those that take turns with the one that is evaluated (Rest)
        bool presetWanted = false;            // dlssquality.8: the last Evaluate left a preset change for later
        uint32_t notAhead = UINT32_MAX;       // and a preset that could not be made ahead
        uint64_t evaluates = 0;
        uint64_t lastEvaluateMs = 0;
        uint64_t createdMs = 0;
    };
    struct RetiredHandle
    {
        size_t route = 0;
        uintptr_t handle = 0;
        uintptr_t owner = 0;
        uint64_t evaluates = 0;
        uint64_t ms = 0;
        bool d3d11 = false;
    };

    // What an Evaluate reaches; 0 only after a Purge whose Create failed.
    static uintptr_t Active(const Feature& feature) noexcept
    { return feature.replacement ? feature.replacement : feature.nativeGone ? 0 : feature.record.handle; }

    static uint64_t Recency(const Feature& feature) noexcept
    {
        return feature.lastEvaluateMs > feature.createdMs ? feature.lastEvaluateMs : feature.createdMs;
    }

    static bool WantsShape(const Feature& feature) noexcept
    { return !(feature.wantedShape == feature.activeShape) && !(feature.wantedShape == feature.failedShape); }

    Feature* Find(size_t route, uintptr_t handle) noexcept
    {
        if (!handle) return nullptr;
        for (auto& feature : features_)
            if (feature.record.handle == handle && feature.record.route == route) return &feature;
        return nullptr;
    }
    const Feature* Find(size_t route, uintptr_t handle) const noexcept
    {
        return const_cast<Tracker*>(this)->Find(route, handle);
    }

    size_t RetiredFree() const noexcept
    {
        size_t free = 0;
        for (const auto& retired : retired_) free += retired.handle == 0;
        return free;
    }

    static void LeaveNative(Feature& feature, uint64_t nowMs) noexcept
    {
        feature.nativeLeft = feature.evaluates;
        feature.nativeLeftMs = nowMs;
    }
    // router.2: one of ours that is not used any more. Ray Reconstruction's stay, for the sizes to come: NVIDIA's runtime gives the pieces of one that
    // is released to the next one that is made, and nobody knows then where they are. Too many: the one that has rested longest goes.
    bool Rest(Feature& feature, uintptr_t handle, uint32_t preset, Shape shape, uint64_t nowMs) noexcept
    {
        if (!turns_ || !keeps_ || !handle || feature.record.kind != Kind::eRayReconstruction || feature.record.api != CreateApi::eD3D12 || preset != feature.activePreset)
            return Retire(feature, handle, nowMs);
        Resting* place = &feature.resting[0];
        for (Resting& one : feature.resting)
        {
            if (!one.handle) { place = &one; break; }
            if (one.ms < place->ms) place = &one;
        }
        if (place->handle && !Retire(feature, place->handle, nowMs)) return false;
        *place = {handle, preset, shape, nowMs};
        return true;
    }
    // The one made ahead, for a size that is not wanted any more.
    bool LayAside(Feature& feature, uint64_t nowMs) noexcept
    {
        if (!Rest(feature, feature.prepared, feature.preparedPreset, feature.preparedShape, nowMs)) return false;
        laidAside_ = feature.prepared;
        return true;
    }
    // Ray Reconstruction's that the next one could take over from, the game's own for one.
    uintptr_t Before(const Feature& feature, uint32_t preset) const noexcept
    { return turns_ && feature.record.kind == Kind::eRayReconstruction && preset == feature.activePreset ? Active(feature) : 0; }
    // The one that is evaluated makes room for another one, of `preset`: with another preset it is of no use any more.
    bool Leave(Feature& feature, uint32_t preset, uint64_t nowMs) noexcept
    {
        return preset == feature.activePreset ? Rest(feature, feature.replacement, preset, feature.activeShape, nowMs)
            : Retire(feature, feature.replacement, nowMs);
    }
    bool Retire(const Feature& feature, uintptr_t handle, uint64_t nowMs) noexcept
    {
        if (!handle) return true;
        for (auto& retired : retired_)
        {
            if (retired.handle) continue;
            retired = {feature.record.route, handle, feature.record.handle, feature.evaluates, nowMs,
                feature.record.api == CreateApi::eD3D11};
            return true;
        }
        return false;
    }

    Plan Fail(Feature& feature, uint32_t selection, Unavailable reason) noexcept
    {
        feature.creating = false;
        feature.failedSelection = selection;
        feature.unavailable = reason;
        return {Action::eForward, Active(feature),
            feature.activePreset, feature.record};
    }

    void Count() noexcept
    {
        uint32_t sr = 0, rr = 0, pending = 0;
        for (const auto& feature : features_)
        {
            if (!feature.record.handle) continue;
            (feature.record.kind == Kind::eSuperResolution ? sr : rr) += 1;
        }
        for (const auto& retired : retired_) pending += retired.handle != 0;
        for (const auto& feature : features_) pending += feature.prepared != 0;
        counters_.liveSr = sr;
        counters_.liveRr = rr;
        counters_.retiredPending = pending;
    }

    std::array<Feature, Features> features_{};
    std::array<RetiredHandle, Retired> retired_{};
    Counters counters_{};
    uint64_t prepares_ = 0;
    uintptr_t laidAside_ = 0;
    bool turns_ = true, keeps_ = true;
};

// The DRS preset key a provider reads for its feature.
constexpr bool KindForDrsKey(uint32_t id, Kind& kind) noexcept
{
    if (id == kDrsPresetSetting) { kind = Kind::eSuperResolution; return true; }
    if (id == kDrsRrPresetSetting) { kind = Kind::eRayReconstruction; return true; }
    return false;
}

// A provider reads its DRS preset key at its initialization: the application
// profile, then the global one, taking the first value set in the profile
// itself (location 0). Same NVDRS_SETTING_V1 contract as the DLSS-G key in
// dlssg_preset_policy.h.
inline bool CompatibleDrsRead(uint32_t id, int32_t result, const dlssg_preset::Setting& setting) noexcept
{
    Kind kind{};
    return KindForDrsKey(id, kind) && setting.version == dlssg_preset::kSettingVersion
        && (result == dlssg_preset::kSettingNotFound
            || (result == dlssg_preset::kOk && setting.id == id && setting.type == 0));
}

// The value the provider accepts from this read, if any.
inline bool DriverValue(uint32_t id, int32_t result, const dlssg_preset::Setting& setting, uint32_t& value) noexcept
{
    if (result != dlssg_preset::kOk || !CompatibleDrsRead(id, result, setting) || setting.location != 0)
        return false;
    value = setting.current.dword;
    return true;
}

// With a preset of that feature selected, the provider's read finds no
// override, so the per-Create hints decide. `selection` is the selection of
// the key's feature.
inline bool SuppressDrsRead(uint32_t id, int32_t result, uint32_t selection, int32_t& replaced) noexcept
{
    (void)result;
    Kind kind{};
    if (!KindForDrsKey(id, kind) || !IsOverrideFor(kind, selection)) return false;
    replaced = dlssg_preset::kSettingNotFound;
    return true;
}

// The provider cached an override at its initialization that no hint changes.
constexpr bool FixedByDriver(bool observed, bool valueValid, uint32_t value, bool suppressed) noexcept
{
    return observed && valueValid && value != 0 && !suppressed;
}
}
