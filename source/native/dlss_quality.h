#pragma once
// dlssquality.1: the menu's DLSS quality for a game that has its own DLSS, and how often that game asks DLSS for its
// render size (dlss_quality_policy.h has the rules). ampere_backend's NGX runtime entries call in here.
#include "dlss_quality_policy.h"

#include <Windows.h>
#include <d3d12.h>
#include <nvsdk_ngx.h>

#include <cstdint>
#include <utility>

namespace dlss_quality
{
enum class Api : uint32_t { eD3D12 = 0, eD3D11 = 1, eVulkan = 2 };

// The menu's pick; applies to the next ask. The loader returns the saved pick, packed (Pack), for an ask that comes
// before the control worker published it; it is called at most until SetRequested runs, outside every lock.
void SetRequested(uint32_t mode, uint32_t percent) noexcept;
Selection Requested() noexcept;
using InitialSelectionLoader = uint32_t (*)() noexcept;
void SetInitialSelectionLoader(InitialSelectionLoader loader) noexcept;
using LogCallback = void (*)(const wchar_t*);
void SetLogCallback(LogCallback callback) noexcept;
// dlssquality.2: the engine's own render scale (unreal_scale.h). Without one, a pick waits for the game's next ask.
void SetEngine(const EngineScale* engine) noexcept;
// The DLSS model in use. Without a probe: one that costs its largest size.
using CostProbe = Model (*)() noexcept;
void SetCostProbe(CostProbe probe) noexcept;
void SetRayReconstructionCostProbe(CostProbe probe) noexcept;   // the same for its features; without one, as above
// About once a second, on the mod's worker: looks for the engine's scale until it is found, and gives it back when
// DLSS stopped running (the game's options, a loading screen, another upscaler).
void Tick() noexcept;
// While set, asks pass through unchanged and nothing is counted: OptiScaler answers the game itself, or the DLSS that
// runs is the scene feed's, not the game's.
void SetExcluded(bool excluded) noexcept;

// After a successful GetCapabilityParameters or GetParameters of the NGX runtime: the optimal-settings functions in the
// returned object become ours, which call NVIDIA's. Never fails the call.
void WrapParameters(Api api, NVSDK_NGX_Result result, NVSDK_NGX_Parameter* const* output) noexcept;

// The game itself is inside slDLSSGetOptimalSettings or slDLSSDGetOptimalSettings on this thread; an ask from a
// Streamline plug-in without this scope is Streamline's own.
class GameAskScope
{
public:
    explicit GameAskScope(bool game) noexcept;
    ~GameAskScope();
    GameAskScope(const GameAskScope&) = delete;
    GameAskScope& operator=(const GameAskScope&) = delete;

private:
    const bool game_;
};

// Around the runtime's Create of the game's SR or RR feature. A game that took the menu's answer still names its own
// quality mode here; the mode is the answer's for this call only, so that DLSS picks that mode's model.
class CreateScope
{
public:
    CreateScope(Api api, NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* parameters) noexcept;
    ~CreateScope();
    CreateScope(const CreateScope&) = delete;
    CreateScope& operator=(const CreateScope&) = delete;

    bool Changed() const noexcept { return changed_ || shape_.Valid(); }
    void Restore() noexcept;
    void Created(NVSDK_NGX_Result result, NVSDK_NGX_Handle* const* output) noexcept;

private:
    const bool handled_;
    const NVSDK_NGX_Parameter* const parameters_;
    AskKey key_{};
    Size size_{};
    Size shape_{};   // lightsetup.1: made for this larger one
    uint8_t sizeTypes_[2]{};   // how the game stored its size
    int32_t used_ = -1;
    bool signed_ = true;
    bool changed_ = false;
};

// dlssquality.4: while a pick holds the engine's scale, a game that makes DLSS again for a smaller size, or for another
// quality mode, gets the feature it has: DLSS takes another size each frame (DLSS guide 3.2.2), and a new feature costs
// a long frame and the picture's history. Null: make it. The feature is then released as often as it was handed out.
NVSDK_NGX_Handle* Share(Api api, NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* parameters) noexcept;
// The game releases a feature it was handed more than once: true, and it stays.
bool ReleaseShared(Api api, const NVSDK_NGX_Handle* handle) noexcept;
// lightsetup.1: a feature that a game's own set-up let go of (EngineScale::Reply::setUp) waits for another size that it takes. The one
// whose time is over, to be released as if the game did it now; null: none.
NVSDK_NGX_Handle* TakeSpare(Api api) noexcept;
// Less than a gigabyte of graphics memory left.
bool MemoryTight() noexcept;
// memory.1: there is graphics memory for this much more, by the last reading, with some to spare. True without one.
bool HasMemory(uint64_t bytes) noexcept;

// `create` runs once, and a second time with the game's own mode if DLSS refused the answer's.
template <class Call>
NVSDK_NGX_Result Create(Api api, NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* parameters,
    NVSDK_NGX_Handle** output, Call&& create) noexcept
{
    CreateScope scope(api, feature, parameters);
    NVSDK_NGX_Result result = create();
    if (scope.Changed() && NVSDK_NGX_FAILED(result))
    {
        scope.Restore();
        result = create();
    }
    scope.Created(result, output);
    return result;
}

// The feature has to be made again since a pick (dlss_sr::Reshape): at once for a size it does not take (Takes in
// dlss_quality.cpp), with room for the sizes around it where the model costs its largest size; and without that room
// once a size has stood for a while (GivesBack).
struct Remake
{
    bool wanted = false;
    Size size{};
    int32_t quality = -1;   // NVSDK_NGX_PerfQuality_Value; -1: the game's
    bool purge = false;     // dlssquality.7: every feature goes first (dlss_sr::Purge), their memory is needed
    bool first = false;     // reactive.1: before this very frame's call, which none of them takes (dlss_sr::Marks)
    bool marks = false;     // that may come: the GPU is to say when it is done with each frame's call
    bool over = false;      // rrover.1: this frame has another size, and Ray Reconstruction has to be told to start over
    bool unseen = false;    // the feature made ahead is to have this frame as well, before it takes over (dlss_sr::Unseen)
    bool trims = false;     // the game's own feature is of no use now, and its memory is (dlss_sr::Trim)
};

// The game evaluated `handle` (any feature; others are ignored), before the call goes on. `ahead`: the caller can have
// DLSS make a feature on another thread (TakePreparation); the engine's scale then waits for it, and the frame that
// brings the new size finds it ready. Without `ahead` the feature is made in that frame.
// `switching`: the feature still has the preset from before the last pick, the next one is made for the new one.
Remake Evaluated(Api api, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters, bool ahead = false,
    bool switching = false) noexcept;
// After that call returned: the feature to be made ahead (quality -1: the game's own mode), once. Then its outcome, from
// any thread; a feature that could not be made ahead is made in the frame that needs it.
bool TakePreparation(Api api, const NVSDK_NGX_Handle* handle, Remake& out) noexcept;
void Prepared(Api api, const NVSDK_NGX_Handle* handle, Size size, int32_t quality, bool ready) noexcept;
// dlssquality.10: for the dynamic mode, the frame rate the game itself has to render (dynamic_resolution::RenderedFps) and
// the range of its percentage. From any thread, as often as it likes.
// `hold`: the size stays as it is for now.
void SetDynamic(double renderedFps, uint32_t low, uint32_t high, bool hold = false, double atHalf = 0.0) noexcept;   // atHalf: dynamic_resolution::FpsAtHalf
// DLSS's time on the GPU per frame, about once a second.
void SetDlssTime(double ms) noexcept;
// orbitdlss.3: how busy the graphics card is, 0 to 1, over about a second; 0: not known.
void SetGpuLoad(double load) noexcept;
// Frames stayed slow after a full graphics memory, and neither DLSS nor frame generation is why: another size for a
// second makes the engine's buffers anew (dynamic_resolution::PassingPercent), then the pick's comes back.
void PassSize() noexcept;
// dlssquality.9: DLSS stayed slow after a full graphics memory: every feature goes and one is made anew (Remake::purge).
void StartAnew() noexcept;
// The process's graphics memory and its budget, in bytes, about once a second; `system`: what of its memory the GPU reads
// from system memory, where Windows puts it when the graphics memory is full. `resting`: of networks that are not in use, beside `used`.
void SetMemory(uint64_t used, uint64_t budget, uint64_t system = 0, uint64_t resting = 0) noexcept;
bool KeepsSpares() noexcept;   // room.1: there is room for those (KeepsRests)
// What DLSS returned for it: a size it goes on refusing is taken back.
void Finished(Api api, const NVSDK_NGX_Handle* handle, NVSDK_NGX_Result result) noexcept;
// The game releases `handle`, before the call goes on.
void Released(Api api, const NVSDK_NGX_Handle* handle) noexcept;

struct Snapshot
{
    Selection requested{};
    State state = State::eNone;
    bool asked = false;             // any ask through the wrapped functions, Streamline's included
    bool excluded = false;
    Answer told{};                  // the last answer to the running feature's question
    Size render{}, output{};        // of the last evaluated frame
    uint64_t asks = 0;              // the game's own
    uint64_t streamlineAsks = 0;
    uint64_t frames = 0;
    uint64_t shared = 0;            // features the game did not need to make
    Cadence cadence = Cadence::eUnknown;
    uint32_t askedFrames = 0;       // of the last window of AskRate::kWindow frames
    bool variesSize = false;        // the render size moved without a new DLSS feature: the game's dynamic resolution
    bool engine = false;            // a pick changes the engine's own scale, live
    float enginePercent = 0.0f;     // what the mod set there; 0: nothing
    bool engineRefused = false;     // the engine's scale is there but does not set this game's size
    uint32_t dynamicPercent = 0;    // the dynamic mode's percentage now; 0: it does not run
    bool dynamicLimited = false;    // a lower size did not help it
};
Snapshot Read() noexcept;

#if defined(MFG_DLSS_QUALITY_TESTING)
namespace testing
{
using Clock = uint64_t (*)() noexcept;          // microseconds
using StreamlineCheck = bool (*)(const void* caller) noexcept;
void SetClock(Clock clock) noexcept;
void SetStreamlineCheck(StreamlineCheck check) noexcept;
void Reset() noexcept;
}
#endif
}
