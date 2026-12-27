#include "dlss_quality.h"
#include "dynamic_resolution_policy.h"
#include "spill_watch_policy.h"

#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>

namespace dlss_quality
{
namespace
{
using Callback = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);

std::atomic<LogCallback> gLog{nullptr};
std::atomic<InitialSelectionLoader> gLoader{nullptr};
std::atomic<uint32_t> gRequested{0};          // Pack
std::atomic<bool> gRequestedKnown{false};
std::atomic<uint64_t> gRequestedUs{0};        // when the pick last changed
std::atomic<bool> gExcluded{false};
std::atomic<const EngineScale*> gEngine{nullptr};
std::atomic<CostProbe> gCostProbe{nullptr}, gRrCostProbe{nullptr};
std::atomic<uint32_t> gLogLines{0}, gAskLines{0};
constexpr uint32_t kMaxLogLines = 400, kMaxAskLines = 64;   // a session's; an engine may ask with many output sizes
thread_local uint32_t tGameAsk = 0;
#if defined(MFG_DLSS_QUALITY_TESTING)
std::atomic<testing::Clock> gClock{nullptr};
std::atomic<testing::StreamlineCheck> gStreamlineCheck{nullptr};
#endif

uint64_t NowUs() noexcept
{
#if defined(MFG_DLSS_QUALITY_TESTING)
    if (const auto clock = gClock.load(std::memory_order_acquire)) return clock();
#endif
    static const int64_t frequency = []() noexcept
    {
        LARGE_INTEGER value{};
        return QueryPerformanceFrequency(&value) && value.QuadPart > 0 ? value.QuadPart : 1;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<uint64_t>(now.QuadPart / frequency) * 1'000'000u
        + static_cast<uint64_t>(now.QuadPart % frequency) * 1'000'000u / static_cast<uint64_t>(frequency);
}

// Never under gMutex: the log takes its own lock.
void Log(const wchar_t* format, ...) noexcept
{
    const auto log = gLog.load(std::memory_order_acquire);
    if (!log || gLogLines.fetch_add(1, std::memory_order_relaxed) >= kMaxLogLines) return;
    wchar_t text[640]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(text, _TRUNCATE, format, args);
    va_end(args);
    log(text);
}

struct SelectionText { char value[32]; };
SelectionText NameOf(Selection selection) noexcept
{
    SelectionText text{};
    if (selection.mode == Mode::eCustom) _snprintf_s(text.value, _TRUNCATE, "%u%%", selection.percent);
    else _snprintf_s(text.value, _TRUNCATE, "%s", ModeName(selection.mode));
    return text;
}

constexpr const wchar_t* ApiName(uint32_t api) noexcept
{
    return api == static_cast<uint32_t>(Api::eD3D11) ? L"D3D11" : api == static_cast<uint32_t>(Api::eVulkan) ? L"Vulkan"
        : L"D3D12";
}

// ---- NGX's typed parameters: a value holds one integer type, and a read of the other fails (as dlss_sr.cpp). ----
enum class Stored : uint8_t { eAbsent, eUnsigned, eSigned };

Stored GetValue(const NVSDK_NGX_Parameter* parameters, const char* name, uint32_t& value) noexcept
{
    __try
    {
        unsigned int unsignedValue = 0;
        if (parameters->Get(name, &unsignedValue) == NVSDK_NGX_Result_Success)
        {
            value = unsignedValue;
            return Stored::eUnsigned;
        }
        int signedValue = 0;
        if (parameters->Get(name, &signedValue) == NVSDK_NGX_Result_Success)
        {
            value = static_cast<uint32_t>(signedValue);
            return Stored::eSigned;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return Stored::eAbsent;
}

bool SetValue(NVSDK_NGX_Parameter* parameters, const char* name, uint32_t value, Stored as) noexcept
{
    __try
    {
        if (as == Stored::eSigned) parameters->Set(name, static_cast<int>(value));
        else parameters->Set(name, static_cast<unsigned int>(value));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void* GetPointer(const NVSDK_NGX_Parameter* parameters, const char* name) noexcept
{
    void* value = nullptr;
    __try
    {
        if (parameters->Get(name, &value) != NVSDK_NGX_Result_Success) value = nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { value = nullptr; }
    return value;
}

bool SetPointer(NVSDK_NGX_Parameter* parameters, const char* name, void* value) noexcept
{
    __try
    {
        parameters->Set(name, value);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

NVSDK_NGX_Parameter* Deref(NVSDK_NGX_Parameter* const* output) noexcept
{
    __try { return output ? *output : nullptr; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

const NVSDK_NGX_Handle* Deref(NVSDK_NGX_Handle* const* output) noexcept
{
    __try { return output ? *output : nullptr; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// The callback's answer, in the order of Answer's fields.
constexpr const char* kAnswerNames[6]{
    NVSDK_NGX_Parameter_OutWidth, NVSDK_NGX_Parameter_OutHeight,
    NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height,
    NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, NVSDK_NGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height};
struct StoredAnswer
{
    Answer answer{};
    Stored types[6]{};
};

StoredAnswer ReadAnswer(const NVSDK_NGX_Parameter* parameters) noexcept
{
    StoredAnswer read{};
    uint32_t* const values[6]{&read.answer.optimal.width, &read.answer.optimal.height, &read.answer.maximum.width,
        &read.answer.maximum.height, &read.answer.minimum.width, &read.answer.minimum.height};
    for (size_t i = 0; i != 6; ++i) read.types[i] = GetValue(parameters, kAnswerNames[i], *values[i]);
    return read;
}

bool WriteAnswer(NVSDK_NGX_Parameter* parameters, const Answer& answer, const Stored (&types)[6]) noexcept
{
    const uint32_t values[6]{answer.optimal.width, answer.optimal.height, answer.maximum.width, answer.maximum.height,
        answer.minimum.width, answer.minimum.height};
    bool written = true;
    for (size_t i = 0; i != 6; ++i)
    {
        // A DLSS without the range leaves it out, and the game then takes the size itself as the range.
        if (i >= 2 && types[i] == Stored::eAbsent) continue;
        uint32_t seen = 0;
        written = SetValue(parameters, kAnswerNames[i], values[i], types[i]) && written;
        written = GetValue(parameters, kAnswerNames[i], seen) != Stored::eAbsent && seen == values[i] && written;
    }
    return written;
}

// ---- Who asks. ----
// A Streamline plug-in, whatever its file is called (NVIDIA's updater names them by number): it exports
// slGetPluginFunction. Remembered per module; the few modules that ask do not change while a game runs.
bool ExportsPluginFunction(HMODULE module) noexcept
{
    return module && GetProcAddress(module, "slGetPluginFunction") != nullptr;
}

HMODULE ModuleOf(const void* address) noexcept
{
    HMODULE module = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        static_cast<LPCWSTR>(address), &module) ? module : nullptr;
}

bool FromStreamlinePlugin(const void* caller) noexcept
{
#if defined(MFG_DLSS_QUALITY_TESTING)
    if (const auto check = gStreamlineCheck.load(std::memory_order_acquire)) return check(caller);
#endif
    static std::atomic<HMODULE> plugins[2]{}, others[2]{};
    const HMODULE module = ModuleOf(caller);
    if (!module) return false;
    for (const auto& known : plugins) if (known.load(std::memory_order_relaxed) == module) return true;
    for (const auto& known : others) if (known.load(std::memory_order_relaxed) == module) return false;
    const bool plugin = ExportsPluginFunction(module);
    for (auto& slot : plugin ? plugins : others)
    {
        HMODULE empty = nullptr;
        if (slot.compare_exchange_strong(empty, module, std::memory_order_relaxed)) break;
    }
    return plugin;
}

// The caller's file name only: a log a player shares names no folder.
struct CallerText { wchar_t value[64]; };
CallerText CallerName(const void* caller) noexcept
{
    CallerText text{};
    wchar_t path[1024]{};
    const HMODULE module = ModuleOf(caller);
    const DWORD length = module ? GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path))) : 0;
    const wchar_t* name = length && length < std::size(path) ? std::wcsrchr(path, L'\\') : nullptr;
    _snwprintf_s(text.value, _TRUNCATE, L"%ls", name ? name + 1 : L"an unnamed module");
    return text;
}

// ---- State, under gMutex. ----
struct Feature
{
    const NVSDK_NGX_Handle* handle = nullptr;
    AskKey key{};
    Size created{};
    Size lastRender{};
    uint32_t sizeMoves = 0;
    Size shape{};                // the size DLSS has it for, the largest it takes: `created`, or the last Remake
    uint32_t references = 1;     // how often the game was handed it (Share)
    uint64_t spareUs = 0;        // lightsetup.1: since when the game does without it; 0: it has it
    std::array<uint32_t, 13> creation{};   // what else it was made with (ReadCreation)
    uint64_t movedUs = 0;        // the render size last changed
    bool exactNow = false;       // DLSS refused a size smaller than `shape`: made for that size next
    bool eachSize = false;       // router.1: another feature for each size (Ray Reconstruction)
    int32_t shapeQuality = -1;   // and the DLSS mode it has it for
    uint32_t failures = 0;       // evaluations DLSS refused in a row
    bool otherMode = false, triedOther = false;   // the mode on the other side of the gap: asked for, tried
    // dlssquality.6: the feature made ahead of a new size, and the smaller one that stands in for it once this size stays.
    enum class Ahead : uint32_t { eNone, eWanted, eRunning, eReady, eFailed };
    Ahead ahead = Ahead::eNone;
    Size aheadSize{};
    int32_t aheadQuality = -1;
    bool aheadOwn = false;       // in the game's own mode
    uint64_t aheadUs = 0, aheadAskedUs = 0;
    uint32_t aheadSeen = 0;      // calm.1: the frames it has had without being shown
    bool nativeGone = false;     // dlssquality.7: the game's own feature was released for its memory
    uint64_t overUs = 0;         // dlssquality.11: since when the dynamic mode needs a smaller one
    Size backSize{}, backFor{};
    int32_t backQuality = -1;
    bool tookPick = false;       // made at a size the game was told for a pick
    Selection picked{};
    uint64_t lastFrameUs = 0;
};

struct Session                   // one per kind: Super Resolution, Ray Reconstruction
{
    AskRate rate{};
    Trial trial{};
    uint64_t asks = 0, asksBeforeFrames = 0, streamlineAsks = 0, frames = 0;
    uint64_t framesSinceCreate = 0;
    uint64_t lastFrameUs = 0, usualFrameUs = 0;
    Selection lastTold{};
    Selection judged{};          // the pick a trial last started for
    Selection refused{};         // the pick DLSS did not offer at the last ask; the game's own mode: none
    bool anyTold = false, createdSinceTold = false;
    bool follows = false;
    Size render{}, output{};
    AskKey key{};
    Answer told{};
    const NVSDK_NGX_Handle* primary = nullptr;
    bool varies = false;
    Size smallest{}, largest{};
};

std::mutex gMutex;
Answers<32> gAnswers;
std::array<Feature, 16> gFeatures;
std::array<Session, 2> gSessions;
EngineControl gControl;          // the engine has one scale for both kinds
uint64_t gReleasedUs = 0;        // when the scale last went back to the game
uint32_t gNarrowModes = 0;       // DLSS modes, as bits, whose features refused a size outside their own range
uint64_t gShared = 0;
bool gRoundsUp = true;           // SizeAt, as the engine's frames so far have it
// dlssquality.7: the sizes DLSS was made for since it last had no feature: it keeps the memory of each (kPurgePixels).
struct MadeSize
{
    Size size{};
    uint32_t preset = 0;
    friend bool operator==(const MadeSize&, const MadeSize&) = default;
};
std::array<MadeSize, 32> gSizes{};
size_t gSizeCount = 0;
uint64_t gPurgedUs = 0;
// dlssquality.10. The controller and its goal are under gMutex; the percentages are what Current reads.
dynamic_resolution::Controller gDynamic;
double gDynamicFps = 0.0, gDynamicAtHalf = 0.0;
dynamic_resolution::Range gDynamicRange{};
uint32_t gDynamicLines = 0;
std::atomic<uint32_t> gDynamicPercent{0}, gPassPercent{0}, gDlssTimeUs{0}, gGpuLoad{0};   // the last in thousandths
std::atomic<uint32_t> gGpuReadings{0};
std::atomic<bool> gPassWanted{false};
uint64_t gPassBeganUs = 0, gPassThereUs = 0;
// orbitdlss.2, under gMutex: whether frames are slow, and whether there is memory for the engine's next larger buffers.
spill_watch::Pace gPace;
bool gGrows = false;
RoomToGrow gRoomRule;                    // memory.1
uint64_t gBeyondUs = 0;                  // for how long more has been in use than there is memory
constexpr uint64_t kBeyondUs = 3'000'000;
uint32_t gRoomLines = 0, gCutLines = 0;
uint32_t gRoomMost = 0, gRoomLogged = 0;   // reactive.1: the largest percentage there is memory for, where the engine has every size (EngineScale::reply)
// What the dynamic mode did since the last line about it.
struct Moves { uint64_t sinceUs = 0, longestUs = 0; uint32_t count = 0, low = 0, high = 0; double weighted = 0.0, lasted = 0.0; };
Moves gMoves{};
uint32_t gMoveLines = 0;
dynamic_resolution::LoadMeter gLoads{};   // with gReadingsSeen, under gMutex
bool gDynamicHold = false;                // as well
uint32_t gReadingsSeen = 0;

// The pick as a size: the dynamic mode's percentage of the moment, and the passing one before anything else.
Selection Current() noexcept
{
    const Selection picked = Requested();
    const uint32_t percent = gDynamicPercent.load(std::memory_order_acquire), passing = gPassPercent.load(std::memory_order_acquire);
    if (picked.mode == Mode::eGame) return picked;
    if (passing) return {Mode::eCustom, passing};
    const EngineScale* const engine = gEngine.load(std::memory_order_acquire);
    if (picked.mode != Mode::eDynamic) return Nearest(picked, engine && engine->deepPercent ? engine->deepPercent() : 0);
    return percent ? Selection{Mode::eCustom, percent} : Selection{};
}
std::atomic<uint64_t> gMemoryUsed{0}, gMemoryBudget{0}, gMemorySystem{0}, gMemoryReadUs{0};   // the last: when that was
std::atomic<bool> gKeepsSpares{true};   // room.1
MemoryLimit gMemoryLimit;        // the worker's alone (SetMemory)
uint64_t gFullUs = 0;            // dlssquality.8: the graphics memory was last seen full
constexpr uint64_t kTightUs = 30'000'000;
constexpr uint64_t kOverUs = 3'000'000;   // how long a feature a step too large stays in the dynamic mode
std::atomic<bool> gStartAnew{false};   // dlssquality.9
std::atomic<uint32_t> gLive{0};  // tracked features: Evaluated and Released return at once without one

Session& SessionOf(bool rayReconstruction) noexcept { return gSessions[rayReconstruction ? 1 : 0]; }
constexpr const wchar_t* KindName(bool rayReconstruction) noexcept { return rayReconstruction ? L"RR" : L"SR"; }

// What a feature is made with besides its sizes and its mode: two features that agree here are the same to DLSS. An
// absent value is its default, 0.
std::array<uint32_t, 13> ReadCreation(bool rayReconstruction, const NVSDK_NGX_Parameter* parameters) noexcept
{
    static constexpr const char* kCommon[7]{NVSDK_NGX_Parameter_CreationNodeMask, NVSDK_NGX_Parameter_VisibilityNodeMask,
        NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects,
        "DLSS.Denoise.Mode", "DLSS.Roughness.Mode", "DLSS.Use.HW.Depth"};
    static constexpr const char* kModes[6]{"DLAA", "Quality", "Balanced", "Performance", "UltraPerformance", "UltraQuality"};
    std::array<uint32_t, 13> values{};
    for (size_t i = 0; i != 7; ++i)
        if (GetValue(parameters, kCommon[i], values[i]) == Stored::eAbsent) values[i] = 0;
    for (size_t i = 0; i != 6; ++i)
    {
        char name[64]{};
        _snprintf_s(name, _TRUNCATE, "%s.Hint.Render.Preset.%s", rayReconstruction ? "RayReconstruction" : "DLSS", kModes[i]);
        if (GetValue(parameters, name, values[7 + i]) == Stored::eAbsent) values[7 + i] = 0;
    }
    return values;
}

// Asked outside gMutex.
Model ReadModel(bool rayReconstruction) noexcept
{
    const auto own = rayReconstruction ? gRrCostProbe.load(std::memory_order_acquire) : nullptr;
    const auto probe = own ? own : gCostProbe.load(std::memory_order_acquire);
    return probe ? probe() : Model{};
}

// Whether the feature, as it is made, takes frames of this size without a long frame: its own size; and any other in
// its mode's range when it was made within that range itself (measured, kRoomPercent), up to its own size where the
// model would allocate for a larger one.
// `anyCost`: DLSS would run it, whatever it costs.
bool Takes(const Feature& feature, Size size, Model model, bool anyCost = false) noexcept
{
    if (!size.Valid()) return false;
    if (size == feature.shape) return true;
    if (feature.eachSize && !anyCost) return false;
    const int32_t mode = feature.shapeQuality;
    if (mode < 0 || mode > 31 || (gNarrowModes >> mode & 1u)) return false;
    AskKey made = feature.key;
    made.quality = mode;
    if (!gAnswers.InOwnRange(made, feature.shape) || !gAnswers.InOwnRange(made, size)) return false;
    return anyCost || !model.costsSize || (size.width <= feature.shape.width && size.height <= feature.shape.height);
}

// 3 million pixels are about 220 MB with L and M (measured: 67 to 81 MB a million).
constexpr uint64_t kPurgePixels = 3'000'000, kPurgeEveryUs = 10'000'000;
void NoteSize(Size size, Model model) noexcept
{
    if (!size.Valid() || !model.costsSize) return;   // J and K keep a few megabytes
    const MadeSize made{size, model.preset};
    for (size_t i = 0; i != gSizeCount; ++i) if (gSizes[i] == made) return;
    if (gSizeCount < gSizes.size()) gSizes[gSizeCount++] = made;
}
// The pixels whose memory DLSS keeps besides the size in use.
uint64_t KeptPixels(Size used, Model model) noexcept
{
    uint64_t pixels = 0;
    for (size_t i = 0; i != gSizeCount; ++i) if (!(gSizes[i] == MadeSize{used, model.preset})) pixels += Area(gSizes[i].size);
    return pixels;
}

// calm.1: a new feature begins without what it has learned of the picture: thin things break for five frames with L and M and for twelve
// and more with K. After some frames that nobody sees it does not (SrPicture: 66 % worse became 7 % in the first frame with L).
constexpr uint32_t kUnseenFrames = 5;
constexpr uint64_t kAheadKeptUs = 4'000'000, kAheadWaitUs = 2'000'000;   // dlss_sr keeps one for 5 s
// The feature made ahead takes frames of this size.
bool AheadTakes(const Feature& feature, Size size, Model model, uint64_t now) noexcept
{
    if (feature.ahead != Feature::Ahead::eReady || now - feature.aheadUs > kAheadKeptUs) return false;
    Feature made = feature;
    made.shape = feature.aheadSize;
    made.shapeQuality = feature.aheadQuality;
    return Takes(made, size, model);
}
// True when a frame may go on to this size: its feature is ready, or it cannot be made ahead. Otherwise it is asked for,
// one at a time, and the caller looks again in the next frame.
bool MadeAhead(Feature& feature, Size size, int32_t quality, bool own, uint64_t now) noexcept
{
    using Ahead = Feature::Ahead;
    const bool same = feature.aheadSize == size && feature.aheadQuality == quality && feature.aheadOwn == own;
    if (same && feature.ahead == Ahead::eReady && now - feature.aheadUs <= kAheadKeptUs) return true;
    if (same && feature.ahead == Ahead::eFailed && now - feature.aheadUs <= kAheadKeptUs) return true;
    const bool under = feature.ahead == Ahead::eWanted || feature.ahead == Ahead::eRunning;
    if (under && now - feature.aheadUs > kAheadWaitUs)
    {
        feature.ahead = Ahead::eFailed;
        feature.aheadSize = size;
        feature.aheadQuality = quality;
        feature.aheadOwn = own;
        feature.aheadUs = now;
        return true;
    }
    if (feature.ahead == Ahead::eRunning || (same && under)) return false;
    feature.ahead = Ahead::eWanted;
    feature.aheadSeen = 0;
    feature.aheadSize = size;
    feature.aheadQuality = quality;
    feature.aheadOwn = own;
    feature.aheadUs = feature.aheadAskedUs = now;
    return false;
}

// The feature of the game's that was evaluated last, by API and kind. Another one has rested since.
std::array<std::array<const NVSDK_NGX_Handle*, 2>, 3> gLastEvaluated{};
bool Rested(const Feature& feature) noexcept
{ return feature.lastFrameUs && gLastEvaluated[feature.key.api % 3][feature.key.rayReconstruction] != feature.handle; }

Feature* FindFeature(uint32_t api, const NVSDK_NGX_Handle* handle) noexcept
{
    for (auto& feature : gFeatures)
        if (feature.handle == handle && feature.key.api == api) return &feature;
    return nullptr;
}
bool ReconstructsRays(Api api, const NVSDK_NGX_Handle* handle) noexcept
{
    std::lock_guard lock(gMutex);
    const Feature* const feature = FindFeature(static_cast<uint32_t>(api), handle);
    return feature && feature->key.rayReconstruction;
}

void CountLive() noexcept
{
    uint32_t live = 0;
    for (const auto& feature : gFeatures) live += feature.handle != nullptr;
    gLive.store(live, std::memory_order_release);
}

// A new pick while DLSS runs starts a trial. Under gMutex, at the first ask or evaluated frame that sees the pick: a
// game that asks every frame takes it before its next evaluation.
// True: another pick was still being watched, and `cut` is what was seen of it.
bool WatchPick(Session& session, Selection requested, uint64_t now, Trial* cut = nullptr) noexcept
{
    if (session.judged == requested) return false;
    const bool cuts = cut && session.trial.Active() && session.trial.AskedYet();
    if (cuts) *cut = session.trial;
    // Nothing was running before this pick, or it is the pick the game started with: no change to watch.
    const uint64_t picked = gRequestedUs.load(std::memory_order_acquire);
    if (session.frames > 1)
        session.trial.Start(session.judged, requested, picked && picked < now ? picked : now, session.usualFrameUs);
    session.judged = requested;
    return cuts;
}

// "31 33 98": the frames after a pick, in ms.
struct FrameTimesText { wchar_t value[160]{}; };
FrameTimesText FrameTimesOf(const Trial& trial) noexcept
{
    FrameTimesText text{};
    size_t length = 0;
    for (const uint32_t us : trial.FrameTimes())
    {
        if (!us) break;
        const int written = _snwprintf_s(text.value + length, std::size(text.value) - length, _TRUNCATE, L"%ls%u",
            length ? L" " : L"", (us + 500) / 1000);
        if (written <= 0) break;
        length += static_cast<size_t>(written);
    }
    return text;
}

// ---- The functions the game calls in place of NVIDIA's: one per NVIDIA function, so that each knows which it stands
// for without a table keyed by the parameter object, which games copy, keep and free as they like. ----
// The engine's scale, found and not refused. Looks for it the first time.
const EngineScale* UsableEngine() noexcept
{
    const EngineScale* const engine = gEngine.load(std::memory_order_acquire);
    if (!engine || !engine->find()) return nullptr;
    std::lock_guard lock(gMutex);
    return gControl.Usable() ? engine : nullptr;
}

struct Slot
{
    std::atomic<Callback> original{nullptr};
    uint32_t api = 0;
    bool rayReconstruction = false;
};
constexpr size_t kSlots = 16;
std::array<Slot, kSlots> gSlots;
std::mutex gSlotMutex;

NVSDK_NGX_Result Ask(size_t index, NVSDK_NGX_Parameter* parameters, const void* caller) noexcept
{
    const Slot& slot = gSlots[index];
    const Callback original = slot.original.load(std::memory_order_acquire);
    if (!original) return NVSDK_NGX_Result_FAIL_NotInitialized;
    if (!parameters || gExcluded.load(std::memory_order_acquire)) return original(parameters);

    AskKey key{};
    key.api = slot.api;
    key.rayReconstruction = slot.rayReconstruction;
    uint32_t quality = 0;
    const bool sized = GetValue(parameters, NVSDK_NGX_Parameter_Width, key.output.width) != Stored::eAbsent
        && GetValue(parameters, NVSDK_NGX_Parameter_Height, key.output.height) != Stored::eAbsent;
    const Stored qualityType = GetValue(parameters, NVSDK_NGX_Parameter_PerfQualityValue, quality);
    if (!sized || !key.output.Valid() || qualityType == Stored::eAbsent) return original(parameters);
    key.quality = static_cast<int32_t>(quality);

    // Streamline's own ask repeats what the game was last told for this question; without one it gets DLSS's answer.
    const bool plugin = FromStreamlinePlugin(caller);
    // askagain.1: a game that sets itself up again on this thread, for the size it is to be told.
    const EngineScale* const asking = gEngine.load(std::memory_order_acquire);
    const EngineScale::Reply reply = asking && asking->reply ? asking->reply() : EngineScale::Reply{};
    const bool ownAsk = plugin && tGameAsk == 0 && !reply.now;
    // With the engine's own scale at hand the game's questions keep DLSS's answers (dlssquality.2): an Unreal game asks
    // for every mode at its start, and its options would otherwise all lead to the pick's size.
    // One that takes its size from the answer gets the pick's here, in the questions that the pick has made it ask, and no
    // other: The Witcher 3 makes its textures by the rest of them.
    const EngineScale* const engine = ownAsk ? nullptr : asking && asking->reply && asking->find() ? asking : UsableEngine();
    const bool byAnswer = engine && engine->reply, throughEngine = engine && !byAnswer;
    Selection wanted = throughEngine ? Selection{} : byAnswer ? reply.selection : Current();
    if (ownAsk)
    {
        std::lock_guard lock(gMutex);
        const Told* told = gAnswers.Find(key);
        wanted = told ? told->selection : Selection{};
    }

    NVSDK_NGX_Result result = original(parameters);
    const StoredAnswer own = NVSDK_NGX_FAILED(result) ? StoredAnswer{} : ReadAnswer(parameters);
    if (byAnswer && engine->told) engine->told(own.answer.optimal, key.output);
    Answer answer = own.answer;
    int32_t used = -1;
    bool notOffered = false;
    if (throughEngine)
    {
        const Answer closed = CloseGap(key.quality, key.output, own.answer);
        if (!(closed == own.answer) && WriteAnswer(parameters, closed, own.types)) answer = closed;
    }
    if (wanted.mode != Mode::eGame)
    {
        // DLSS answers for the pick's mode, so its own rounding and range hold.
        const int32_t mode = PerfQualityFor(wanted);
        StoredAnswer picked = own;
        if (mode != key.quality)
        {
            NVSDK_NGX_Result asked = NVSDK_NGX_Result_Fail;
            if (SetValue(parameters, NVSDK_NGX_Parameter_PerfQualityValue, static_cast<uint32_t>(mode), qualityType))
                asked = original(parameters);
            picked = NVSDK_NGX_FAILED(asked) ? StoredAnswer{} : ReadAnswer(parameters);
            SetValue(parameters, NVSDK_NGX_Parameter_PerfQualityValue, quality, qualityType);
        }
        Answer told{};
        const Size exactly = !byAnswer ? Size{} : reply.size.Valid() || reply.percent <= 0.0f || !engine->size ? reply.size
            : engine->size(key.output, reply.percent);
        const bool exact = exactly.Valid();
        if (exact) told = Around(exactly, picked.answer);
        if ((exact || Adjust(wanted, key.output, picked.answer, told))
            && (told == picked.answer || WriteAnswer(parameters, told, picked.types)))
        {
            answer = told;
            used = picked.answer.Valid() ? mode : -1;
            result = NVSDK_NGX_Result_Success;
        }
        else
        {
            notOffered = true;
            result = original(parameters);   // DLSS's answer to the game's own question again
        }
    }

    const Selection given = notOffered ? Selection{} : wanted;
    bool first = false, say = false;
    uint64_t asks = 0;
    {
        std::lock_guard lock(gMutex);
        Session& session = SessionOf(key.rayReconstruction);
        if (ownAsk)
        {
            first = session.streamlineAsks++ == 0;
        }
        else
        {
            const uint64_t now = NowUs();
            say = gAnswers.Record(key, given, used, own.answer, answer);
            asks = ++session.asks;
            session.asksBeforeFrames += session.frames == 0;
            session.rate.Asked();
            if (session.frames) WatchPick(session, Current(), now);
            session.trial.Asked(given, now);
            if (!session.anyTold || !(session.lastTold == given)) session.createdSinceTold = false;
            session.anyTold = true;
            session.lastTold = given;
            session.refused = notOffered ? wanted : Selection{};
        }
    }
    if (first)
        Log(L"DLSS quality: Streamline's %ls plug-in asked for a render size by itself (%ls, %ux%u, %hs); such asks repeat "
            L"what the game was last told", KindName(key.rayReconstruction), ApiName(key.api), key.output.width,
            key.output.height, PerfQualityName(key.quality));
    if (say && gAskLines.fetch_add(1, std::memory_order_relaxed) < kMaxAskLines)
        Log(L"DLSS quality: ask %llu, %ls on %ls by %ls%ls: %hs at %ux%u. DLSS answers %ux%u (%ux%u to %ux%u); the game is "
            L"told %ux%u (%ux%u to %ux%u) for %hs%ls. result=0x%08X", static_cast<unsigned long long>(asks),
            KindName(key.rayReconstruction), ApiName(key.api), CallerName(caller).value,
            plugin ? L" (Streamline)" : L"", PerfQualityName(key.quality), key.output.width, key.output.height,
            own.answer.optimal.width, own.answer.optimal.height, own.answer.minimum.width, own.answer.minimum.height,
            own.answer.maximum.width, own.answer.maximum.height, answer.optimal.width, answer.optimal.height,
            answer.minimum.width, answer.minimum.height, answer.maximum.width, answer.maximum.height,
            NameOf(given).value, notOffered ? L" (DLSS does not offer the picked quality here)" : L"",
            static_cast<uint32_t>(result));
    return result;
}

template <size_t I>
NVSDK_NGX_Result NVSDK_CONV Thunk(NVSDK_NGX_Parameter* parameters) { return Ask(I, parameters, _ReturnAddress()); }

template <size_t... I>
constexpr std::array<Callback, sizeof...(I)> MakeThunks(std::index_sequence<I...>) noexcept { return {{&Thunk<I>...}}; }
const std::array<Callback, kSlots> kThunks = MakeThunks(std::make_index_sequence<kSlots>{});

bool IsThunk(const void* function) noexcept
{
    for (const auto thunk : kThunks)
        if (reinterpret_cast<const void*>(thunk) == function) return true;
    return false;
}

// True when a function of NVIDIA's was replaced in this object.
bool WrapOne(Api api, bool rayReconstruction, NVSDK_NGX_Parameter* parameters, const char* name) noexcept
{
    void* const current = GetPointer(parameters, name);
    if (!current || IsThunk(current)) return false;
    size_t index = kSlots;
    {
        std::lock_guard lock(gSlotMutex);
        const auto original = reinterpret_cast<Callback>(current);
        for (size_t i = 0; i != kSlots && index == kSlots; ++i)
        {
            Slot& slot = gSlots[i];
            const Callback held = slot.original.load(std::memory_order_acquire);
            if (held == original && slot.api == static_cast<uint32_t>(api) && slot.rayReconstruction == rayReconstruction)
                index = i;
            else if (!held)
            {
                slot.api = static_cast<uint32_t>(api);
                slot.rayReconstruction = rayReconstruction;
                slot.original.store(original, std::memory_order_release);
                index = i;
            }
        }
    }
    // Every slot taken (NGX started again many times): the game keeps NVIDIA's function.
    return index != kSlots && SetPointer(parameters, name, reinterpret_cast<void*>(kThunks[index]))
        && GetPointer(parameters, name) == reinterpret_cast<void*>(kThunks[index]);
}
}

void SetRequested(uint32_t mode, uint32_t percent) noexcept
{
    const uint32_t packed = Pack(Normalize(mode, percent));
    if (gRequested.load(std::memory_order_acquire) != packed)
    {
        gRequestedUs.store(NowUs(), std::memory_order_release);
        gPassPercent.store(0, std::memory_order_release);   // the new pick, not a passing size
    }
    gRequested.store(packed, std::memory_order_release);
    gRequestedKnown.store(true, std::memory_order_release);
}

Selection Requested() noexcept
{
    if (!gRequestedKnown.load(std::memory_order_acquire))
        if (const auto loader = gLoader.load(std::memory_order_acquire))
        {
            const uint32_t saved = Pack(Unpack(loader()));
            uint32_t none = 0;
            if (!gRequestedKnown.load(std::memory_order_acquire)) gRequested.compare_exchange_strong(none, saved);
            gRequestedKnown.store(true, std::memory_order_release);
        }
    return Unpack(gRequested.load(std::memory_order_acquire));
}

void SetInitialSelectionLoader(InitialSelectionLoader loader) noexcept { gLoader.store(loader, std::memory_order_release); }
void SetLogCallback(LogCallback callback) noexcept { gLog.store(callback, std::memory_order_release); }
void SetExcluded(bool excluded) noexcept { gExcluded.store(excluded, std::memory_order_release); }
void SetEngine(const EngineScale* engine) noexcept { gEngine.store(engine, std::memory_order_release); }
void SetCostProbe(CostProbe probe) noexcept { gCostProbe.store(probe, std::memory_order_release); }
void SetRayReconstructionCostProbe(CostProbe probe) noexcept { gRrCostProbe.store(probe, std::memory_order_release); }

void Tick() noexcept
{
    const EngineScale* const engine = gEngine.load(std::memory_order_acquire);
    if (!engine || !engine->find()) return;
    const uint64_t now = NowUs();
    EngineControl::Stop stop = EngineControl::Stop::eNone;
    float original = 0.0f, applied = 0.0f;
    {
        std::lock_guard lock(gMutex);
        if (!gControl.Owns()) return;
        const uint64_t last = gSessions[0].lastFrameUs > gSessions[1].lastFrameUs ? gSessions[0].lastFrameUs
            : gSessions[1].lastFrameUs;
        // With the graphics memory full a frame can take longer than a second.
        const uint64_t quiet = gFullUs && now - gFullUs < kTightUs ? 5'000'000 : 1'000'000;
        if (!gExcluded.load(std::memory_order_acquire) && (engine->onlyWithDlss || now - last < quiet)) return;
        float current = 0.0f;
        original = gControl.Original();
        applied = gControl.Applied();
        if (engine->read(current)) stop = gControl.Stopped(current, engine->exchange);
        gReleasedUs = now;
    }
    if (engine->keepBuffers) engine->keepBuffers(false);
    if (stop == EngineControl::Stop::eRestored)
        Log(L"DLSS quality: DLSS stopped, %ls is back to %.3f", engine->name, static_cast<double>(original));
    else if (stop == EngineControl::Stop::eRejected)
        Log(L"DLSS quality: the game turns DLSS off at %.3f %%: %ls is back to %.3f until another quality is picked",
            static_cast<double>(applied), engine->name, static_cast<double>(original));
}

void WrapParameters(Api api, NVSDK_NGX_Result result, NVSDK_NGX_Parameter* const* output) noexcept
{
    if (NVSDK_NGX_FAILED(result)) return;
    NVSDK_NGX_Parameter* const parameters = Deref(output);
    if (!parameters) return;
    const bool sr = WrapOne(api, false, parameters, NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback);
    // NVSDK_NGX_Parameter_DLSSDOptimalSettingsCallback (nvsdk_ngx_defs_dlssd.h).
    const bool rr = WrapOne(api, true, parameters, "DLSSDOptimalSettingsCallback");
    static std::array<std::atomic<bool>, 3> said{};
    if ((sr || rr) && !said[static_cast<uint32_t>(api) % said.size()].exchange(true, std::memory_order_relaxed))
        Log(L"DLSS quality: the game's render-size questions on %ls reach the mod (SR=%d RR=%d), pick %hs",
            ApiName(static_cast<uint32_t>(api)), sr, rr, NameOf(Requested()).value);
}

GameAskScope::GameAskScope(bool game) noexcept : game_(game) { if (game_) ++tGameAsk; }
GameAskScope::~GameAskScope() { if (game_) --tGameAsk; }

CreateScope::CreateScope(Api api, NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* parameters) noexcept
    : handled_(parameters && (feature == NVSDK_NGX_Feature_SuperSampling
          || feature == NVSDK_NGX_Feature_RayReconstruction) && !gExcluded.load(std::memory_order_acquire)),
      parameters_(parameters)
{
    if (!handled_) return;
    key_.api = static_cast<uint32_t>(api);
    key_.rayReconstruction = feature == NVSDK_NGX_Feature_RayReconstruction;
    uint32_t quality = 0;
    GetValue(parameters, NVSDK_NGX_Parameter_Width, size_.width);
    GetValue(parameters, NVSDK_NGX_Parameter_Height, size_.height);
    GetValue(parameters, NVSDK_NGX_Parameter_OutWidth, key_.output.width);
    GetValue(parameters, NVSDK_NGX_Parameter_OutHeight, key_.output.height);
    const Stored type = GetValue(parameters, NVSDK_NGX_Parameter_PerfQualityValue, quality);
    key_.quality = type == Stored::eAbsent ? -1 : static_cast<int32_t>(quality);
    signed_ = type != Stored::eUnsigned;
    if (type == Stored::eAbsent) return;
    // Where no feature can be made ahead (DirectX 11) one that a pick brings has room for the sizes around it: 23 ms less at each.
    const EngineScale* const engine = gEngine.load(std::memory_order_acquire);
    if (engine && engine->reply && engine->reply().setUp && ReadModel(key_.rayReconstruction).costsSize)
    {
        const Size step = StepSize(size_, key_.output);
        uint32_t seen = 0;
        sizeTypes_[0] = static_cast<uint8_t>(GetValue(parameters, NVSDK_NGX_Parameter_Width, seen));
        sizeTypes_[1] = static_cast<uint8_t>(GetValue(parameters, NVSDK_NGX_Parameter_Height, seen));
        if (step.Valid() && !(step == size_))
        {
            shape_ = step;
            auto* const changed = const_cast<NVSDK_NGX_Parameter*>(parameters);
            if (!SetValue(changed, NVSDK_NGX_Parameter_Width, step.width, static_cast<Stored>(sizeTypes_[0]))
                || !SetValue(changed, NVSDK_NGX_Parameter_Height, step.height, static_cast<Stored>(sizeTypes_[1]))) Restore();
        }
    }
    {
        std::lock_guard lock(gMutex);
        if (const Told* told = gAnswers.TakenBy(key_, size_)) used_ = told->quality;
    }
    if (used_ < 0 || used_ == key_.quality) return;
    changed_ = SetValue(const_cast<NVSDK_NGX_Parameter*>(parameters), NVSDK_NGX_Parameter_PerfQualityValue,
        static_cast<uint32_t>(used_), type);
}

void CreateScope::Restore() noexcept
{
    if (shape_.Valid())
    {
        auto* const changed = const_cast<NVSDK_NGX_Parameter*>(parameters_);
        SetValue(changed, NVSDK_NGX_Parameter_Width, size_.width, static_cast<Stored>(sizeTypes_[0]));
        SetValue(changed, NVSDK_NGX_Parameter_Height, size_.height, static_cast<Stored>(sizeTypes_[1]));
        shape_ = {};
    }
    if (!changed_) return;
    changed_ = false;
    SetValue(const_cast<NVSDK_NGX_Parameter*>(parameters_), NVSDK_NGX_Parameter_PerfQualityValue,
        static_cast<uint32_t>(key_.quality), signed_ ? Stored::eSigned : Stored::eUnsigned);
}

CreateScope::~CreateScope() { Restore(); }

void CreateScope::Created(NVSDK_NGX_Result result, NVSDK_NGX_Handle* const* output) noexcept
{
    if (!handled_) return;
    const NVSDK_NGX_Handle* const handle = result == NVSDK_NGX_Result_Success ? Deref(output) : nullptr;
    const bool kept = changed_;   // false after Restore: DLSS refused the pick's mode, or the game's is the same
    Selection picked{};
    bool took = false;
    const auto creation = ReadCreation(key_.rayReconstruction, parameters_);
    const Model model = ReadModel(key_.rayReconstruction);
    {
        std::lock_guard lock(gMutex);
        if (const Told* told = gAnswers.TakenBy(key_, size_)) { picked = told->selection; took = true; }
        if (handle)
        {
            const Size shape = shape_.Valid() ? shape_ : size_;
            NoteSize(shape, model);
            Feature* feature = FindFeature(key_.api, handle);
            if (!feature)
                for (auto& candidate : gFeatures) if (!candidate.handle) { feature = &candidate; break; }
            if (feature)
            {
                *feature = {};
                feature->handle = handle;
                feature->key = key_;
                feature->created = shape;
                feature->lastRender = size_;
                feature->shape = shape;
                feature->shapeQuality = used_ >= 0 && kept ? used_ : key_.quality;
                feature->creation = creation;
                feature->movedUs = NowUs();
                feature->tookPick = took;
                feature->picked = picked;
            }
            Session& session = SessionOf(key_.rayReconstruction);
            session.createdSinceTold = true;
            session.framesSinceCreate = 0;
            session.varies = false;
            session.smallest = session.largest = {};
            session.trial.Created();
            session.primary = nullptr;   // the next frame may be this feature's
            CountLive();
        }
    }
    const SelectionText name = NameOf(picked);
    Log(L"DLSS quality: %ls made on %ls at %ux%u -> %ux%u, the game's mode %hs%ls%hs%ls, result=0x%08X",
        KindName(key_.rayReconstruction), ApiName(key_.api), size_.width, size_.height, key_.output.width,
        key_.output.height, PerfQualityName(key_.quality), took ? L"; it took the size for " : L"; a size of its own",
        took ? name.value : "", kept ? L", and DLSS runs in that mode" : L"", static_cast<uint32_t>(result));
    if (shape_.Valid()) Log(L"DLSS quality: it is made for %ux%u, with room for the sizes around it", shape_.width, shape_.height);
}

NVSDK_NGX_Handle* Share(Api api, NVSDK_NGX_Feature kind, const NVSDK_NGX_Parameter* parameters) noexcept
{
    if (!parameters || gLive.load(std::memory_order_acquire) == 0 || gExcluded.load(std::memory_order_acquire)
        || (kind != NVSDK_NGX_Feature_SuperSampling && kind != NVSDK_NGX_Feature_RayReconstruction)) return nullptr;
    {
        std::lock_guard lock(gMutex);
        if (!gControl.Touched()) return nullptr;
    }
    AskKey key{};
    key.api = static_cast<uint32_t>(api);
    key.rayReconstruction = kind == NVSDK_NGX_Feature_RayReconstruction;
    Size size{};
    uint32_t quality = 0;
    GetValue(parameters, NVSDK_NGX_Parameter_Width, size.width);
    GetValue(parameters, NVSDK_NGX_Parameter_Height, size.height);
    GetValue(parameters, NVSDK_NGX_Parameter_OutWidth, key.output.width);
    GetValue(parameters, NVSDK_NGX_Parameter_OutHeight, key.output.height);
    GetValue(parameters, NVSDK_NGX_Parameter_PerfQualityValue, quality);
    const auto creation = ReadCreation(key.rayReconstruction, parameters);
    const Model model = ReadModel(key.rayReconstruction);
    const uint64_t now = NowUs();
    const NVSDK_NGX_Handle* shared = nullptr;
    Size shape{};
    {
        std::lock_guard lock(gMutex);
        // Held by a pick, or on the way back from one.
        if (!gControl.Owns() && now - gReleasedUs > 2'000'000u) return nullptr;
        // Of those that the game's set-up let go of, the smallest that takes the size.
        Feature* spare = nullptr;
        for (auto& feature : gFeatures)
            if (feature.handle && feature.spareUs && feature.key.api == key.api && feature.key.rayReconstruction == key.rayReconstruction
                && feature.key.output == key.output && feature.creation == creation && !feature.exactNow && Takes(feature, size, model)
                && (ServesAgain(model) || !Rested(feature))
                && (!spare || Area(feature.shape) < Area(spare->shape))) spare = &feature;
        if (spare)
        {
            spare->spareUs = 0;
            spare->references = 1;
            spare->movedUs = now;
            Session& session = SessionOf(key.rayReconstruction);
            session.primary = nullptr;
            session.smallest = session.largest = {};
            session.varies = false;
            ++gShared;
            shared = spare->handle;
            shape = spare->shape;
        }
        else for (auto& feature : gFeatures)
        {
            if (!feature.handle || feature.spareUs || feature.key.api != key.api || feature.key.rayReconstruction != key.rayReconstruction
                || !(feature.key.output == key.output) || feature.creation != creation || !feature.lastFrameUs
                || now - feature.lastFrameUs > 1'000'000u) continue;
            // The one made ahead takes the place of the one there is when this size is evaluated.
            const bool ahead = AheadTakes(feature, size, model, now);
            if (!ahead && (feature.exactNow || !Takes(feature, size, model))) continue;
            ++feature.references;
            ++gShared;
            shared = feature.handle;
            shape = ahead ? feature.aheadSize : feature.shape;
            break;
        }
    }
    if (!shared) return nullptr;
    if (Requested().mode != Mode::eDynamic) Log(L"DLSS quality: the game makes %ls again for %ux%u as %hs; the one made for %ux%u goes on",
        KindName(key.rayReconstruction), size.width, size.height, PerfQualityName(static_cast<int32_t>(quality)), shape.width,
        shape.height);
    return const_cast<NVSDK_NGX_Handle*>(shared);
}

bool ReleaseShared(Api api, const NVSDK_NGX_Handle* handle) noexcept
{
    if (!handle || gLive.load(std::memory_order_acquire) == 0) return false;
    std::lock_guard lock(gMutex);
    Feature* const feature = FindFeature(static_cast<uint32_t>(api), handle);
    if (!feature) return false;
    if (feature->references > 1)
    {
        --feature->references;
        return true;
    }
    // lightsetup.1: it takes the coming size, or one after that.
    const EngineScale* const engine = gEngine.load(std::memory_order_acquire);
    if (feature->spareUs || feature->exactNow || !engine || !engine->reply || !engine->reply().setUp || MemoryTight()
        || gExcluded.load(std::memory_order_acquire)) return false;
    feature->spareUs = NowUs();
    Session& session = SessionOf(feature->key.rayReconstruction);
    if (session.primary == handle) session.primary = nullptr;
    return true;
}

bool MemoryTight() noexcept
{
    const uint64_t budget = gMemoryBudget.load(std::memory_order_acquire);
    return budget && gMemoryUsed.load(std::memory_order_acquire) + (uint64_t(1) << 30) > budget;
}
bool HasMemory(uint64_t bytes) noexcept
{
    const uint64_t budget = gMemoryBudget.load(std::memory_order_acquire);
    return !budget || gMemoryUsed.load(std::memory_order_acquire) + bytes + (uint64_t(256) << 20) <= budget;
}

NVSDK_NGX_Handle* TakeSpare(Api api) noexcept
{
    if (gLive.load(std::memory_order_acquire) < 2) return nullptr;
    constexpr size_t kMost = 2;
    constexpr uint64_t kLongestUs = 90'000'000;
    const bool tight = MemoryTight();
    const uint64_t now = NowUs();
    const bool again[]{ServesAgain(ReadModel(false)), ServesAgain(ReadModel(true))};
    std::lock_guard lock(gMutex);
    Feature* oldest = nullptr;
    size_t count = 0;
    for (auto& feature : gFeatures)
    {
        if (!feature.handle || !feature.spareUs || feature.key.api != static_cast<uint32_t>(api)) continue;
        // One that is not to be used again goes when the card is done with it.
        if (!again[feature.key.rayReconstruction] && Rested(feature) && now - feature.spareUs > 1'000'000) return const_cast<NVSDK_NGX_Handle*>(feature.handle);
        ++count;
        if (!oldest || feature.spareUs < oldest->spareUs) oldest = &feature;
    }
    if (!oldest || !(tight || count > kMost || now - oldest->spareUs > kLongestUs)) return nullptr;
    // Its mark stays: ReleaseShared does not take it once more.
    return const_cast<NVSDK_NGX_Handle*>(oldest->handle);
}

namespace
{
// router.1: what the game gives Ray Reconstruction: a frame that is to be given to another network at another size needs all of it.
struct Input { const wchar_t* text; const char* name; };
constexpr Input kInputs[]{   // the texts are names of nvsdk_ngx_defs_dlssd.h
    {L"color", NVSDK_NGX_Parameter_Color}, {L"depth", NVSDK_NGX_Parameter_Depth}, {L"vectors", NVSDK_NGX_Parameter_MotionVectors},
    {L"output", NVSDK_NGX_Parameter_Output}, {L"diffuse albedo", "DLSS.Input.DiffuseAlbedo"},
    {L"specular albedo", "DLSS.Input.SpecularAlbedo"}, {L"normals", NVSDK_NGX_Parameter_GBuffer_Normals},
    {L"roughness", NVSDK_NGX_Parameter_GBuffer_Roughness}, {L"specular vectors", NVSDK_NGX_Parameter_GBuffer_SpecularMvec},
    {L"exposure", NVSDK_NGX_Parameter_ExposureTexture}, {L"reflected albedo", "DLSSD.ReflectedAlbedo"},
    {L"diffuse distance", "DLSSD.DiffuseHitDistance"}, {L"specular distance", "DLSSD.SpecularHitDistance"},
    {L"diffuse direction", "DLSSD.DiffuseRayDirection"}, {L"specular direction", "DLSSD.SpecularRayDirection"},
    {L"diffuse direction and distance", "DLSSD.DiffuseRayDirectionHitDistance"},
    {L"specular direction and distance", "DLSSD.SpecularRayDirectionHitDistance"},
    {L"depth of the output's size", NVSDK_NGX_Parameter_DepthHighRes}, {L"transparency", NVSDK_NGX_Parameter_TransparencyMask},
    {L"bias", NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask}, {L"particles", NVSDK_NGX_Parameter_IsParticleMask},
    {L"animated", NVSDK_NGX_Parameter_AnimatedTextureMask}, {L"position", NVSDK_NGX_Parameter_Position_ViewSpace},
    {L"ray distance", NVSDK_NGX_Parameter_RayTracingHitDistance}, {L"reflection vectors", NVSDK_NGX_Parameter_MotionVectorsReflection},
    {L"before particles", "DLSSD.ColorBeforeParticles"}, {L"before transparency", "DLSSD.ColorBeforeTransparency"},
    {L"before fog", "DLSSD.ColorBeforeFog"}, {L"after particles", "DLSSD.ColorAfterParticles"},
    {L"after transparency", "DLSSD.ColorAfterTransparency"}, {L"after fog", "DLSSD.ColorAfterFog"},
    {L"subsurface", "DLSSD.ScreenSpaceSubsurfaceScatteringGuide"},
    {L"before subsurface", "DLSSD.ColorBeforeScreenSpaceSubsurfaceScattering"},
    {L"after subsurface", "DLSSD.ColorAfterScreenSpaceSubsurfaceScattering"}, {L"refraction", "DLSSD.ScreenSpaceRefractionGuide"},
    {L"before refraction", "DLSSD.ColorBeforeScreenSpaceRefraction"}, {L"after refraction", "DLSSD.ColorAfterScreenSpaceRefraction"},
    {L"depth of field", "DLSSD.DepthOfFieldGuide"}, {L"before depth of field", "DLSSD.ColorBeforeDepthOfField"},
    {L"after depth of field", "DLSSD.ColorAfterDepthOfField"}, {L"disocclusion", NVSDK_NGX_Parameter_DLSS_DisocclusionMask},
    {L"responsivity", "DLSSD.ResponsivityMask"}, {L"alpha", "DLSSD.Alpha"}, {L"output alpha", "DLSSD.OutputAlpha"},
};
bool ReadInput(const NVSDK_NGX_Parameter* parameters, const char* name, uint32_t& width, uint32_t& height, uint32_t& format) noexcept
{
    __try
    {
        ID3D12Resource* resource = nullptr;
        if (NVSDK_NGX_FAILED(parameters->Get(name, &resource)) || !resource) return false;
        const D3D12_RESOURCE_DESC desc = resource->GetDesc();
        width = static_cast<uint32_t>(desc.Width);
        height = desc.Height;
        format = static_cast<uint32_t>(desc.Format);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void LogInputs(const NVSDK_NGX_Parameter* parameters, Size render) noexcept
{
    wchar_t text[400]{};
    size_t length = 0;
    uint32_t count = 0;
    for (const Input& input : kInputs)
    {
        uint32_t width = 0, height = 0, format = 0;
        if (!ReadInput(parameters, input.name, width, height, format)) continue;
        ++count;
        const int written = _snwprintf_s(text + length, std::size(text) - length, _TRUNCATE, L"%ls%ls %ux%u format %u", length ? L", " : L"", input.text,
            width, height, format);
        if (written > 0) length += static_cast<size_t>(written);
        if (length < 300) continue;
        Log(L"DLSS quality: the game gives Ray Reconstruction: %ls", text);
        length = 0;
        text[0] = 0;
    }
    if (length) Log(L"DLSS quality: the game gives Ray Reconstruction: %ls", text);
    Log(L"DLSS quality: %u pictures in all for a frame of %ux%u", count, render.width, render.height);
}
}

Remake Evaluated(Api api, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters, bool ahead,
    bool switching) noexcept
{
    Remake remake{};
    if (!handle || !parameters || gLive.load(std::memory_order_acquire) == 0
        || gExcluded.load(std::memory_order_acquire)) return remake;
    // Tick looks for it; a frame never does.
    const EngineScale* const engine = gEngine.load(std::memory_order_acquire);
    if (engine && engine->drawn)
    {
        Size drawn{}, output{};
        GetValue(parameters, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, drawn.width);
        GetValue(parameters, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, drawn.height);
        {
            std::lock_guard lock(gMutex);
            if (const Feature* const feature = FindFeature(static_cast<uint32_t>(api), handle)) output = feature->key.output;
        }
        engine->drawn(drawn, output);
    }
    float scale = 0.0f;
    const bool scaled = engine && engine->read(scale);
    Selection requested = Current();
    const bool dynamic = Requested().mode == Mode::eDynamic;
    const uint64_t now = NowUs();
    const Model model = scaled ? ReadModel(ReconstructsRays(api, handle)) : Model{};
    {
        std::lock_guard lock(gMutex);
        if (!FindFeature(static_cast<uint32_t>(api), handle)) return remake;
    }
    // Absent or zero: the size DLSS was made with (dlss5_policy.h, the same rule).
    Size render{};
    GetValue(parameters, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, render.width);
    GetValue(parameters, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, render.height);
    const bool saysSize = render.Valid();
    uint32_t sceneCut = 0;
    if (scaled && GetValue(parameters, NVSDK_NGX_Parameter_Reset, sceneCut) == Stored::eAbsent) sceneCut = 0;
    const uint64_t memoryReadUs = gMemoryReadUs.load(std::memory_order_acquire), memoryUsed = gMemoryUsed.load(std::memory_order_acquire),
        memoryBudget = gMemoryBudget.load(std::memory_order_acquire);
    const bool full = memoryBudget && memoryUsed + (uint64_t(128) << 20) > memoryBudget;

    bool cadenceChanged = false, variesNow = false, throughEngine = false, droppedHistory = false;
    EngineControl::Event event = EngineControl::Event::eNone;
    float setTo = 0.0f, original = 0.0f;
    Trial::Outcome outcome = Trial::Outcome::eNone;
    size_t purgedSizes = 0;
    uint32_t passing = 0, mostNow = 0, offPercent = 0, freedPercent = 0, dynamicFrom = 0, dynamicTo = 0, dynamicFree = dynamic_resolution::kMostPercent;
    double dynamicMs = 0.0, dynamicGoalMs = 0.0;
    bool dynamicLimited = false, growsChanged = false, roomChanged = false, marks = false, trims = false, unseen = false, over = false;
    Moves moves{};
    float roomNow = 0.0f, roomNext = 0.0f;
    Trial trial{}, cut{};
    bool cutShort = false;
    Cadence cadence{};
    uint32_t askedFrames = 0;
    uint64_t asks = 0, before = 0, streamlineAsks = 0;
    bool rayReconstruction = false, tells = false;
    Size smallest{}, largest{}, output{};
    {
        std::lock_guard lock(gMutex);
        Feature* const feature = FindFeature(static_cast<uint32_t>(api), handle);
        if (!feature) return remake;
        if (!render.Valid()) render = feature->created;
        // The dynamic mode goes on from the pick there is, not by way of the game's own size.
        if (dynamic && requested.mode == Mode::eGame && gControl.Owns()) requested = gControl.Picked();
        feature->lastFrameUs = now;
        rayReconstruction = feature->key.rayReconstruction;
        gLastEvaluated[feature->key.api % 3][rayReconstruction] = handle;
        output = feature->key.output;
        Session& session = SessionOf(rayReconstruction);
        // One view is the frame's clock: the first one seen, until it stops for half a second.
        if (session.primary != handle)
        {
            const Feature* held = nullptr;
            for (const auto& other : gFeatures)
                if (session.primary && other.handle == session.primary && other.key.rayReconstruction == rayReconstruction)
                    held = &other;
            if (held && now - held->lastFrameUs < 500'000u) return remake;
            session.primary = handle;
        }
        const uint64_t interval = session.lastFrameUs && now > session.lastFrameUs ? now - session.lastFrameUs : 0;
        session.lastFrameUs = now;
        ++session.frames;
        ++session.framesSinceCreate;
        // Some are only there in some scenes.
        tells = rayReconstruction && api == Api::eD3D12 && (session.frames == 120 || session.frames == 1'200 || session.frames == 12'000);
        session.render = render;
        session.output = feature->key.output;
        session.key = feature->key;
        if (!(render == feature->lastRender))
        {
            // rrover.1: its first frame of another size is otherwise the picture of the change before this one, of seconds ago (preset F,
            // RrPicture, 24 Dec 2026).
            over = !model.timeByMade && feature->lastRender.Valid() && gControl.Touched();
            feature->lastRender = render;
            feature->movedUs = now;
            droppedHistory = sceneCut && gControl.Touched() && gCutLines < 5;
            gCutLines += droppedHistory;
            // Three moves without a new feature: the game's own dynamic resolution.
            if (!gControl.Touched() && ++feature->sizeMoves == 3) { variesNow = !session.varies; session.varies = true; }
        }
        if (!session.smallest.Valid() || render.width < session.smallest.width) session.smallest = render;
        if (render.width > session.largest.width) session.largest = render;
        smallest = session.smallest;
        largest = session.largest;
        session.follows = gAnswers.Follows(feature->key, render, requested)
            || (session.varies && feature->tookPick && feature->picked == requested);
        const Told* told = gAnswers.Find(feature->key);
        session.told = told ? told->answer : Answer{};
        // orbitdlss.2: a full graphics memory counts once the frames show it: Cyberpunk 2077 fills it and runs well. Sizes above
        // the engine's buffers come only with memory for larger ones; with EngineScale::setRoom those are this mod's to choose:
        // they stay for every size up to theirs, and shrink only when the frames show that the memory is full.
        gPace.Frame(static_cast<double>(interval) / 1000.0);
        const bool pressed = full && gPace.Slow();
        const bool ownsRoom = scaled && engine->setRoom && engine->room, knowsRoom = ownsRoom || (scaled && engine->keepBuffers);
        const bool answers = scaled && engine->reply && !knowsRoom;
        const auto sizeAt = [&](float percent)
        { return engine && engine->size ? engine->size(feature->key.output, percent) : SizeAt(feature->key.output, percent, gRoundsUp); };
        const float gameOwn = gControl.Owns() ? gControl.Original() : scale;
        const Size buffers = session.largest.Valid() ? session.largest : render;
        const float room = ownsRoom ? engine->room() : knowsRoom ? static_cast<float>(buffers.width) * 100.0f / feature->key.output.width : 0.0f;
        // What the game ran with before is what there is memory for.
        const float safe = ownsRoom && gameOwn > room ? gameOwn : room;
        const auto fits = [&](float percent, uint64_t part)
        {
            const Size there = ownsRoom ? sizeAt(room) : buffers;
            return !pressed && (memoryBudget ? memoryUsed + RoomCost(there, sizeAt(percent), engine->roomBytes) / part <= memoryBudget : !ownsRoom);
        };
        // memory.1: what a larger size takes: buffers of the engine's, and a DLSS made for it beside the one there is. Cyberpunk 2077 went to 66 % with memory
        // for the buffers of 58 % and nothing else, and stood for five seconds (27 Dec 2026).
        const uint32_t drawnNow = feature->key.output.width ? (render.width * 100 + feature->key.output.width / 2) / feature->key.output.width : 0;
        const bool inSteps = ownsRoom && (!engine->keeps || engine->keeps());
        const Size madeNow = answers ? render : ownsRoom ? sizeAt(room) : buffers;
        const auto growth = [&](uint32_t percent)
        { return RoomCost(madeNow, sizeAt(inSteps ? RoomStep(static_cast<float>(percent)) : static_cast<float>(percent)), engine->roomBytes); };
        const auto network = [&](Size size) -> uint64_t
        {
            if (Takes(*feature, size, model)) return 0;
            return model.costsSize && !model.timeByMade ? BesideBytes(size, feature->key.output) : Area(StepSize(size, feature->key.output)) * BytesOf(model);
        };
        const auto fitting = [&](uint32_t least)
        {
            return PercentThatFits(least, memoryUsed, memoryBudget, [&](uint32_t percent) -> uint64_t
            {
                const uint64_t larger = growth(percent);
                return memoryUsed + larger > memoryBudget ? larger : larger + network(sizeAt(static_cast<float>(percent)));
            });
        };
        // Right after a change that takes memory the last reading does not have it yet.
        const bool stale = memoryBudget && scaled && engine->fewSizes && memoryReadUs < feature->movedUs + 300'000 && now - feature->movedUs < 3'000'000;
        // A fixed pick does not go up by itself, and DLSS keeps its room through a pause.
        const uint64_t passed = dynamic ? interval : (std::min)(interval, RoomToGrow::kPauseUs);
        uint32_t leastRoom = 0, fitsNow = dynamic_resolution::kMostPercent;
        if (knowsRoom)
        {
            leastRoom = static_cast<uint32_t>(safe + 0.2f);
            fitsNow = pressed || (ownsRoom && !memoryBudget) ? leastRoom : !memoryBudget ? dynamic_resolution::kMostPercent : fitting(leastRoom);
            gRoomMost = gRoomRule.Frame(stale ? (std::min)(fitsNow, gRoomRule.Most()) : fitsNow, leastRoom, memoryBudget != 0, passed, 5'000'000);
            const bool grows = gRoomMost > leastRoom;
            growsChanged = memoryBudget && grows != gGrows && gRoomLines < 20;
            gRoomLines += growsChanged;
            if (growsChanged && grows) mostNow = gRoomMost;
            gGrows = grows;
            roomNow = room;
            roomNext = room;
        }
        if (ownsRoom)
        {
            const float percent = PercentOf(requested), least = percent > (gameOwn < 50.0f ? gameOwn : 50.0f) ? percent : gameOwn < 50.0f ? gameOwn : 50.0f;
            if (percent > room + 0.01f) roomNext = (dynamic ? static_cast<float>(gRoomMost) >= percent : fits(RoomStep(percent), 1)) ? RoomStep(percent) : percent;
            // Once, and for a tenth of the pixels at least: the dynamic mode goes down first, in this very frame.
            else if (pressed && percent > 0.0f && Area(sizeAt(least)) * 10 < Area(sizeAt(room)) * 9
                && !(dynamic && percent > static_cast<float>((std::max)(gDynamicRange.low, dynamic_resolution::kFinePercent)))) roomNext = least;
            else if (percent == 0.0f && room > gameOwn + 0.01f) roomNext = gameOwn;   // the game's own quality again
        }
        if (answers)
        {
            // reactive.1: the game's own size, and as much more as there is memory for: that of its buffers, or where it has them for
            // every size (The Witcher 3) the memory of a DLSS made for it. A game that loads is not full yet: more only after two seconds.
            const auto own = static_cast<uint32_t>(gameOwn + 0.2f);
            uint32_t within = model.timeByMade ? dynamic_resolution::kMostPercent : own;   // the memory is not known yet
            // memory.1: larger buffers wait for the first reading. God of War went to 100 % before it, while it loaded, and was over the limit a minute later.
            if (engine->roomBytes && dynamic && !memoryBudget) within = (std::max)(own, drawnNow);
            else if (engine->roomBytes && memoryBudget) within = pressed ? own : fitting(own);
            else if (memoryBudget)
            {
                const int64_t spare = static_cast<int64_t>(memoryBudget) - static_cast<int64_t>(memoryUsed) - (int64_t(256) << 20);
                within = pressed ? 0 : PercentWithin(static_cast<int64_t>(Area(feature->shape)) + spare / static_cast<int64_t>(BytesOf(model)), feature->key.output);
                // room.1: Ray Reconstruction changes to another network, and both are there until the new one has taken over.
                if (ahead && model.costsSize && !model.timeByMade && within > own) within = PercentBeside(within, own, memoryUsed, memoryBudget, feature->key.output);
                if (within < own) within = own;
            }
            // It never waits for its own: with the memory full it began at 0, and the size at 33 %.
            leastRoom = own;
            gRoomMost = gRoomRule.Frame(stale ? (std::min)(within, gRoomRule.Most()) : within, own, memoryBudget != 0, passed, engine->roomBytes ? 5'000'000 : 2'000'000);
            roomChanged = memoryBudget && gRoomLines < 20 && (gRoomMost > gRoomLogged ? gRoomMost - gRoomLogged : gRoomLogged - gRoomMost) >= 8;
            if (roomChanged) { ++gRoomLines; mostNow = gRoomLogged = gRoomMost; }
        }
        // Ray Reconstruction takes up to 1.6 GB: with no room for another one beside it the one there is goes first. Made beside it, with
        // room for larger sizes and one after the other, they took The Witcher 3 from 13.8 to 15.9 GB of 12.7, and its frames
        // to two seconds (24 Dec 2026).
        const bool heavy = scaled && ahead && saysSize && model.costsSize && !model.timeByMade && gLive.load(std::memory_order_acquire) == 1;
        // room.1: with hardly more than there is. It was 640 MB more, which Windows took from the game's own pictures, and gave back seconds later.
        // room.2: in the dynamic mode no more at all.
        const auto lacks = [&](Size size)
        { return heavy && memoryBudget && memoryUsed + BesideBytes(size, feature->key.output) > memoryBudget + (dynamic ? 0 : uint64_t(128) << 20); };
        // The one there goes before another one is made. room.2: in the dynamic mode a larger one before a smaller as well, for a frame of 65 to 95 ms: 30 %
        // beside 42 were 143 MB too much, and The Witcher 3 stood for a second (26 Dec 2026).
        const auto alone = [&](Size size) { return lacks(size) && (dynamic || Area(size) > Area(feature->shape)); };
        // router.2: at a new size Ray Reconstruction starts anew whatever it was made for, and takes 60 ms of the game's thread for it (RTX 4080,
        // 4K). Another one that gets that very size on the mod's thread goes on with what this one knows.
        feature->eachSize = heavy && !pressed && !lacks(render);
        marks = lacks(feature->key.output);
        // The game's own feature is still there, and takes a frame of this size in this mode.
        const auto native = [&](Size size, int32_t mode)
        { return heavy && !feature->eachSize && !feature->nativeGone && size == feature->created && mode == feature->key.quality && !(feature->shape == size); };
        const uint32_t mostRoom = !answers && !knowsRoom ? dynamic_resolution::kMostPercent : stale ? (std::min)(gRoomMost, (std::max)(leastRoom, drawnNow)) : gRoomMost;
        // The memory went while a larger size was on its way: it is called off as long as the game does not know of it. Never up to the game's own, or the size
        // would stay below half for as long as the memory is full.
        if (dynamic && knowsRoom && memoryBudget && !gPassPercent.load(std::memory_order_acquire) && gDynamicPercent.load(std::memory_order_acquire)
            && feature->ahead != Feature::Ahead::eRunning)
        {
            const uint32_t there = static_cast<uint32_t>(scale + 0.2f), next = gDynamic.Percent();
            const uint64_t larger = next > there && next > leastRoom && there >= gDynamicRange.low && PercentOf(requested) == static_cast<float>(next) ? growth(next) : 0;
            // The DLSS made for it counts once: a reading from after it was asked for has it.
            const Size coming = sizeAt(static_cast<float>(next));
            const bool counted = memoryReadUs >= feature->aheadAskedUs && AheadTakes(*feature, coming, model, now);
            if (larger && memoryUsed + larger - (uint64_t(512) << 20) + (counted ? 0 : network(coming)) > memoryBudget)
            {
                offPercent = next;
                gDynamic.CallOff(there);
            }
        }
        const bool beyond = dynamic && scaled && engine->fewSizes && engine->roomBytes && memoryBudget && memoryUsed > memoryBudget;
        gBeyondUs = beyond ? gBeyondUs + (std::min)(interval, RoomToGrow::kPauseUs) : 0;
        // Every step of the dynamic mode is a pick: they have a line of their own.
        if (dynamic) { session.trial.Stop(); session.judged = requested; }
        else cutShort = WatchPick(session, requested, now, &cut);
        const auto roomFor = [&](Size size)
        {
            if (scaled && engine->fewSizes && !engine->reply) return size;   // changes are few, and made ahead
            const Size step = dynamic ? StepSize(size, feature->key.output) : SharedSize(size, feature->key.output);
            // No larger than there is memory for, or than the engine's buffers while those cannot grow.
            if (answers)
            {
                const Size within = sizeAt(static_cast<float>(gRoomMost));
                return within.width >= step.width ? step : size.width <= within.width && size.height <= within.height ? within : size;
            }
            const Size most = ownsRoom && !gGrows ? sizeAt(roomNext) : Size{};
            return most.Valid() && most.width < step.width && size.width <= most.width && size.height <= most.height ? most : step;
        };
        // The feature made ahead takes the frames there are: it has some of them first. True while it does.
        const auto learns = [&]
        {
            if (!ahead || !saysSize || pressed || feature->ahead != Feature::Ahead::eReady || feature->aheadSeen >= kUnseenFrames
                || now - feature->aheadUs > 2'000'000 || !AheadTakes(*feature, render, model, now)) return false;
            ++feature->aheadSeen;
            return unseen = true;
        };
        bool waits = offPercent != 0;
        if (scaled && ahead && !waits)
        {
            // A size the feature does not take: DLSS is made for it on the mod's thread first, and the scale follows.
            const EngineControl::Step next = gControl.Next(requested, scale, true);
            const Size will = sizeAt(next.percent), coming = sizeAt(scale);
            // The frame that takes the feature made ahead is still on its way: the next pick comes after it.
            if (next.change && gControl.Owns() && !Takes(*feature, coming, model) && AheadTakes(*feature, coming, model, now))
                waits = true;
            else if (next.change && !(will == feature->shape)
                && !(next.back && will == feature->created && !feature->nativeGone && ServesAgain(model))
                && (feature->exactNow || !Takes(*feature, will, model)))
            {
                // One that is ready for a size with room for this one does as well, whatever the memory says by now.
                const bool ready = !next.back && AheadTakes(*feature, will, model, now);
                if (!ready && feature->ahead != Feature::Ahead::eRunning
                    && (native(will, PerfQualityFor(requested)) || alone(will))) feature->ahead = Feature::Ahead::eNone;
                else if (!ready)
                {
                    const int32_t mode = next.back ? feature->key.quality : PerfQualityFor(requested);
                    Feature made = *feature;
                    made.shapeQuality = mode;
                    made.shape = !next.back && next.moved && saysSize && model.costsSize && !feature->exactNow && !pressed
                        && !lacks(roomFor(will)) ? roomFor(will) : will;
                    if (!Takes(made, will, model)) made.shape = will;
                    waits = !MadeAhead(*feature, made.shape, mode, next.back, now);
                }
                // Not for Ray Reconstruction, which starts anew at the coming size whatever it has learned.
                if (!waits && !switching && model.timeByMade && AheadTakes(*feature, will, model, now)) waits = learns();
            }
            if (waits) session.trial.Asked(requested, now);
        }
        if (scaled)
        {
            // A new scale is coming: the engine's buffers stay at their largest size from here on, before it sees the
            // scale, until this size has stood for a while (below). Not with the graphics memory full, nor soon after: the
            // buffers of the size that filled it then go with the first smaller one (Subnautica 2: 0.7 GB, 11 s sooner).
            if (pressed) gFullUs = now;
            const bool tight = pressed || (gFullUs && now - gFullUs < kTightUs);
            if (!waits && engine->keepBuffers && gControl.Proven() && requested.mode != Mode::eGame
                && !(gControl.Rejected() == requested) && scale != PercentOf(requested)) engine->keepBuffers(!tight);
            if (!waits && ownsRoom && gControl.Proven() && roomNext != room && (requested.mode == Mode::eGame || !(gControl.Rejected() == requested)))
                engine->setRoom(roomNext);
            if (!waits) event = gControl.Frame(requested, scale, render, feature->key.output, engine->exchange, ahead || engine->reply, engine->size);
            setTo = gControl.Applied();
            original = gControl.Original();
            throughEngine = gControl.Touched();
            if (event == EngineControl::Event::eRestored) gReleasedUs = now;
            // The engine takes the place of the game's answer in a trial.
            if (event == EngineControl::Event::eSet || event == EngineControl::Event::eRestored || gControl.Follows(requested))
                session.trial.Asked(requested, now);
            if (throughEngine)
            {
                // Not held any more: only the way back to the value the game had. What the game does with its scale after
                // that is between it and DLSS.
                const bool held = gControl.Owns();
                // askagain.1: an engine that answers for the game's own size too: it may be another one by now, and the
                // DLSS there was made for the pick's.
                float gameNow = original;
                if (!held && engine->reply && !engine->read(gameNow)) gameNow = original;
                const float percent = held ? gControl.Applied() : gameNow;
                session.follows = requested.mode == Mode::eGame ? DrawnAt(render, feature->key.output, gameNow, engine->size)
                    : gControl.Follows(requested);
                const bool there = DrawnAt(render, feature->key.output, percent, engine->size);
                const int32_t mode = held ? PerfQualityFor(requested) : feature->key.quality;
                const Size roomy = roomFor(render);
                const bool much = MuchSmaller(roomy, session.largest);
                if (there)
                {
                    const Size up = SizeAt(feature->key.output, percent, true), nearest = SizeAt(feature->key.output, percent, false);
                    if (!(up == nearest) && (render == up || render == nearest)) gRoundsUp = render == up;
                }
                // The dynamic mode goes to its lowest size first with the memory full: DLSS made anew before that would keep
                // the memory of the larger one.
                const bool settled = there && !waits && !gControl.MakingRoom()
                    && (dynamic ? pressed && now - feature->movedUs >= kFullUs
                            && percent <= static_cast<float>((std::max)(gDynamicRange.low, dynamic_resolution::kFinePercent))
                        // Without a feature made ahead another one is a long frame: at a cut of the scene only.
                        : (ahead || !engine->reply || sceneCut || pressed) && GivesBack(now - feature->movedUs, gControl.Moved(), much, sceneCut != 0, pressed));
                if (settled)
                {
                    if (engine->keepBuffers) engine->keepBuffers(false);
                    gControl.GaveBack();
                    session.largest = render;
                }
                // stock.1: a pick other than the dynamic mode ends with what the game itself would have: one DLSS, made for this size in this mode. The
                // room that makes the change itself quick is there for its first two seconds only, and the exact one is made ahead and learns
                // before it is seen. Where that is not possible it would be a long frame, and waits for a cut as before.
                const bool stands = !dynamic && ahead && saysSize && there && !waits && !gControl.MakingRoom() && now - feature->movedUs >= kStartUs;
                const bool keepsRoom = held && gControl.Moved() && saysSize && model.costsSize && !feature->exactNow
                    && !pressed && !stands && (!settled || much) && !lacks(roomy);
                // Another feature gives no memory back, it takes more.
                // The dynamic mode came down a step: DLSS costs less made for this one. Not at once, it may go up again.
                const bool less = dynamic && model.costsSize && (model.timeByMade || !engine->fewSizes) && MuchSmaller(roomy, feature->shape);
                if (!less) feature->overUs = 0;
                else if (!feature->overUs) feature->overUs = now;
                const bool oversized = less && !pressed && there && !waits && now - feature->overUs >= kOverUs && (ahead || !engine->reply || sceneCut)
                    && !lacks(roomy);
                const bool smaller = oversized || (settled && !pressed && !lacks(render) && ((model.costsSize && MuchSmaller(keepsRoom ? roomy : render, feature->shape))
                    || !SameModel(model, feature->shapeQuality, mode)))
                    || (stands && !pressed && !lacks(render) && ((model.costsSize && !(feature->shape == render)) || !SameModel(model, feature->shapeQuality, mode)));
                const bool needs = there && !(render == feature->shape) && (feature->exactNow || !Takes(*feature, render, model));
                // While another preset is on its way the feature there takes the size at its own model's cost: J and K run any.
                const bool presses = needs && (!ahead || !switching || feature->exactNow || !Takes(*feature, render, model, true));
                Size target = keepsRoom ? roomy : render;
                int32_t targetQuality = mode;
                {
                    // No room when a feature made that way would not take this size: the next frame would make it once more.
                    Feature made = *feature;
                    made.shape = target;
                    made.shapeQuality = mode;
                    if (!Takes(made, render, model)) target = render;
                }
                bool own = !held;
                // Nothing presses to give the room back: the smaller feature is made ahead as well.
                if (needs ? !presses : smaller)
                {
                    feature->backSize = target;
                    feature->backQuality = mode;
                    feature->backFor = render;
                }
                if (!there || waits || !(feature->backFor == render)) feature->backSize = {};
                const bool back = !presses && feature->backSize.Valid()
                    && (!ahead || MadeAhead(*feature, feature->backSize, feature->backQuality, !held, now)) && !learns();
                if (back)
                {
                    target = feature->backSize;
                    targetQuality = feature->backQuality;
                    own = !held;
                }
                else if (AheadTakes(*feature, render, model, now))
                {
                    target = feature->aheadSize;
                    targetQuality = feature->aheadQuality;
                    own = feature->aheadOwn;
                }
                // dlssquality.7: the graphics memory is full and DLSS keeps that of sizes it had before. Only without any
                // feature does it come back: one frame of about a tenth of a second, where every frame is that long.
                if (!switching) NoteSize(feature->shape, model);
                // Ray Reconstruction gives each one's back (The Witcher 3: 1 GB with two of them).
                const uint64_t kept = pressed && ahead && !switching && !heavy ? KeptPixels(render, model) : 0;
                const bool anew = ahead && !switching && !pressed && there && !waits && gStartAnew.load(std::memory_order_acquire);
                const bool home = needs && !switching && native(render, mode);
                const bool releases = needs && !home && !switching && alone(render)
                    && feature->ahead != Feature::Ahead::eRunning && !AheadTakes(*feature, render, model, now);
                if (home)
                {
                    target = render;
                    targetQuality = mode;
                }
                // stock.1: the game's own goes as well when a pick stands, as it does without the mod when the player changes the setting. room.1: and
                // sooner in the dynamic mode, where it can hand nothing on unless it was made for that (dlss_sr::Evaluate knows).
                trims = heavy && !needs && !waits && there && !switching && !feature->nativeGone && !(feature->shape == feature->created)
                    && now - feature->movedUs >= (dynamic ? 400'000u : 5'000'000u);
                if (trims) feature->nativeGone = true;
                if (releases)
                {
                    // In this very frame: no feature there takes it. Room for larger sizes only as far as what goes makes it.
                    const int64_t within = static_cast<int64_t>(Area(feature->shape)
                        + (feature->nativeGone || feature->shape == feature->created ? 0 : Area(feature->created)))
                        + (static_cast<int64_t>(memoryBudget) - static_cast<int64_t>(memoryUsed) - (int64_t(256) << 20)) / static_cast<int64_t>(BytesOf(model));
                    Feature made = *feature;
                    made.shape = roomFor(render);
                    made.shapeQuality = mode;
                    if (static_cast<int64_t>(Area(made.shape)) > within || !Takes(made, render, model)) made.shape = render;
                    purgedSizes = gSizeCount;
                    gSizeCount = 0;
                    NoteSize(made.shape, model);
                    gPurgedUs = now;
                    feature->shape = made.shape;
                    feature->shapeQuality = mode;
                    feature->nativeGone = true;
                    feature->backSize = {};
                    feature->ahead = Feature::Ahead::eNone;
                    feature->otherMode = feature->triedOther = feature->exactNow = false;
                    remake = {true, made.shape, held ? mode : -1, true, true};
                    session.trial.Created();
                }
                else if (((kept >= kPurgePixels && settled && (!gPurgedUs || now - gPurgedUs >= kPurgeEveryUs)) || anew) && !needs
                    && saysSize && feature->ahead != Feature::Ahead::eRunning && gLive.load(std::memory_order_acquire) == 1)
                {
                    gStartAnew.store(false, std::memory_order_release);
                    purgedSizes = gSizeCount;
                    gSizeCount = 0;
                    NoteSize(render, model);
                    gPurgedUs = now;
                    feature->shape = render;
                    feature->shapeQuality = mode;
                    feature->nativeGone = true;
                    feature->backSize = {};
                    feature->ahead = Feature::Ahead::eNone;
                    feature->otherMode = feature->triedOther = feature->exactNow = false;
                    remake = {true, render, held ? mode : -1, true};
                }
                else if (presses || back)
                {
                    // In the pick's own mode, so that DLSS's choice of model stays the one for it.
                    feature->shape = target;
                    feature->shapeQuality = targetQuality;
                    feature->backSize = {};
                    if (feature->ahead != Feature::Ahead::eRunning) feature->ahead = Feature::Ahead::eNone;
                    feature->otherMode = feature->triedOther = feature->exactNow = false;
                    remake = {true, feature->shape, own ? -1 : targetQuality};
                    session.trial.Created();
                    if (back && dynamic && MuchSmaller(roomy, session.largest))
                    {
                        // And the engine's buffers of the larger step go with it.
                        if (engine->keepBuffers) engine->keepBuffers(false);
                        gControl.GaveBack();
                        session.largest = render;
                    }
                }
                else if (feature->otherMode && held && render == feature->shape)
                {
                    feature->otherMode = false;
                    feature->shapeQuality = feature->shapeQuality == kUltraPerformance ? kMaxPerf : kUltraPerformance;
                    remake = {true, render, feature->shapeQuality};
                }
            }
        }
        if (scaled)
        {
            const bool follows = !waits && gControl.Follows(requested)
                && DrawnAt(render, feature->key.output, PercentOf(requested), engine->size);
            if (gPassPercent.load(std::memory_order_acquire))
            {
                if (follows && !gPassThereUs) gPassThereUs = now;
                if ((gPassThereUs && now - gPassThereUs >= 1'000'000) || now - gPassBeganUs >= 4'000'000)
                    gPassPercent.store(0, std::memory_order_release);
            }
            else if (requested.mode == Mode::eGame) gPassWanted.store(false, std::memory_order_release);
            else if (follows && gPassWanted.exchange(false, std::memory_order_acq_rel))
            {
                passing = dynamic_resolution::PassingPercent(static_cast<uint32_t>(PercentOf(requested) + 0.5f));
                gPassPercent.store(passing, std::memory_order_release);
                gPassBeganUs = now;
                gPassThereUs = 0;
            }
            const uint32_t percent = gDynamicPercent.load(std::memory_order_acquire);
            if (const uint32_t readings = gGpuReadings.load(std::memory_order_acquire); readings != gReadingsSeen)
            {
                gReadingsSeen = readings;
                gLoads.Reading(gGpuLoad.load(std::memory_order_acquire) / 1000.0, static_cast<double>(now) / 1e6);
            }
            if (!dynamic || !gControl.Usable())
            {
                if (percent) gDynamicPercent.store(0, std::memory_order_release);
            }
            else if (gControl.Proven())
            {
                gDynamic.Configure(gDynamicFps, gDynamicRange, engine->fewSizes, engine->deepPercent ? engine->deepPercent() : 0, gDynamicAtHalf);
                // J and K cost what the frame's size costs, whatever they were made for.
                if (model.costsSize && !feature->exactNow)
                {
                    const uint32_t made = feature->shape.width * 100 / feature->key.output.width;
                    dynamicFree = !model.timeByMade && made >= dynamic_resolution::kFinePercent ? made : dynamic_resolution::StepTop(made);
                }
                if (!percent) gDynamic.Start(answers ? gRoomMost : ownsRoom ? leastRoom : fitsNow);
                else if (follows && !gDynamicHold && !unseen && !gPassPercent.load(std::memory_order_acquire))
                {
                    // A change is on the card a frame or two after it is in DLSS's parameters.
                    const auto load = gLoads.Mean(static_cast<double>(now) / 1e6, static_cast<double>(feature->movedUs + interval * 2) / 1e6);
                    const bool wasFull = pressed || (gFullUs && now - gFullUs < 5'000'000);
                    // memory.1: over the limit for some seconds, with frames as quick as before: that ends in a long one (God of War, 27 Dec 2026: 20 s, then 0.6).
                    // Not with Ray Reconstruction, that is Cyberpunk 2077: its own buffers are made anew over the limit, which is such a frame (27 Dec 2026).
                    if (gBeyondUs >= kBeyondUs && !lacks(feature->shape) && gDynamic.MakeRoom(PercentThatFrees(drawnNow, dynamic_resolution::kFinePercent, memoryUsed, memoryBudget, engine->roomBytes,
                        feature->key.output)))
                    {
                        gBeyondUs = 0;
                        freedPercent = gDynamic.Percent();
                    }
                    else gDynamic.Frame(static_cast<double>(interval) / 1000.0, wasFull, dynamicFree,
                        model.timeByMade ? gDlssTimeUs.load(std::memory_order_acquire) / 1000.0 : 0.001, mostRoom,
                        load, feature->nativeGone && lacks(feature->shape),
                        !model.timeByMade ? dynamic_resolution::Shows::eAll : model.costsSize ? dynamic_resolution::Shows::eSome : dynamic_resolution::Shows::eNot,
                        (wasFull || memoryUsed > memoryBudget) && lacks(feature->shape));
                }
                const uint32_t chosen = gDynamic.Percent();
                if (!gMoves.sinceUs || !percent) gMoves = {now, 0, 0, chosen, chosen};
                gMoves.longestUs = (std::max)(gMoves.longestUs, interval);
                gMoves.low = (std::min)(gMoves.low, chosen);
                gMoves.high = (std::max)(gMoves.high, chosen);
                gMoves.weighted += static_cast<double>(interval) * (percent ? percent : chosen);
                gMoves.lasted += static_cast<double>(interval);
                gMoves.count += percent && chosen != percent;
                if (now - gMoves.sinceUs >= 10'000'000)
                {
                    if (gMoves.count && gMoveLines < 360) { ++gMoveLines; moves = gMoves; }
                    gMoves = {now, 0, 0, chosen, chosen};
                }
                if (chosen != percent)
                {
                    gDynamicPercent.store(chosen, std::memory_order_release);
                    if (gDynamicLines < 150)
                    {
                        ++gDynamicLines;
                        dynamicFrom = percent;
                        dynamicTo = chosen;
                        dynamicMs = gDynamic.SeenMs();
                        dynamicGoalMs = gDynamic.GoalMs();
                        dynamicLimited = gDynamic.LimitedElsewhere();
                    }
                }
            }
        }
        outcome = session.trial.Frame(now, interval, session.follows);
        if (outcome != Trial::Outcome::eNone) trial = session.trial;
        // A running mean of the frame time, for the comparison with a change's longest frame.
        if (interval && interval < 1'000'000u && !session.trial.Active())
            session.usualFrameUs = session.usualFrameUs ? (session.usualFrameUs * 15 + interval) / 16 : interval;
        cadenceChanged = session.rate.Frame();
        cadence = session.rate.Current();
        askedFrames = session.rate.LastAskedFrames();
        asks = session.asks;
        before = session.asksBeforeFrames;
        streamlineAsks = session.streamlineAsks;
    }
    if (tells) LogInputs(parameters, render);
    switch (event)
    {
    case EngineControl::Event::eProven:
        Log(L"DLSS quality: %ls is %.3f and the game renders at %ux%u for %ux%u: a pick sets it, live", engine->name,
            static_cast<double>(scale), render.width, render.height, output.width, output.height);
        break;
    case EngineControl::Event::eSet:
        if (dynamic) break;
        Log(L"DLSS quality: %ls set from %.3f to %.3f for %hs%ls", engine->name, static_cast<double>(scale),
            static_cast<double>(setTo), NameOf(requested).value,
            setTo == PercentOf(requested) ? L"" : L", first to make room for the sizes around it");
        break;
    case EngineControl::Event::eRestored:
        Log(L"DLSS quality: %ls is back to the game's %.3f", engine->name, static_cast<double>(original));
        break;
    case EngineControl::Event::eNotIt:
        Log(L"DLSS quality: %ls is %.3f but the game renders at %ux%u for %ux%u: something else sets its size, and a pick "
            L"waits for the game's next question", engine->name, static_cast<double>(scale), render.width, render.height,
            output.width, output.height);
        break;
    case EngineControl::Event::eNotFollowed:
        Log(L"DLSS quality: the game did not follow %ls (%.3f, still %ux%u for %ux%u): back to %.3f and left alone",
            engine->name, static_cast<double>(setTo), render.width, render.height, output.width, output.height,
            static_cast<double>(original));
        break;
    case EngineControl::Event::eContested:
        Log(L"DLSS quality: the game keeps setting %ls itself: left alone", engine->name);
        break;
    default: break;
    }
    if (droppedHistory)
        Log(L"DLSS quality: the game has DLSS start from nothing in the first frame of %ux%u", render.width, render.height);
    if (purgedSizes)
        Log(L"DLSS quality: graphics memory %llu of %llu MB and DLSS keeps that of %zu sizes: all of its features go, and one "
            L"for %ux%u is made", static_cast<unsigned long long>(memoryUsed >> 20),
            static_cast<unsigned long long>(memoryBudget >> 20), purgedSizes, render.width, render.height);
    if (growsChanged && mostNow)
        Log(L"DLSS quality: graphics memory %llu of %llu MB with buffers for %.1f %%: there is some for larger ones, up to %u %%",
            static_cast<unsigned long long>(memoryUsed >> 20), static_cast<unsigned long long>(memoryBudget >> 20), static_cast<double>(roomNow), mostNow);
    else if (growsChanged)
        Log(L"DLSS quality: graphics memory %llu of %llu MB with buffers for %.1f %%: larger ones do not fit, and smaller sizes are drawn into these",
            static_cast<unsigned long long>(memoryUsed >> 20), static_cast<unsigned long long>(memoryBudget >> 20), static_cast<double>(roomNow));
    if (offPercent)
        Log(L"DLSS quality: %u %% is called off: graphics memory %llu of %llu MB has no room for it any more", offPercent,
            static_cast<unsigned long long>(memoryUsed >> 20), static_cast<unsigned long long>(memoryBudget >> 20));
    if (freedPercent)
        Log(L"DLSS quality: graphics memory %llu of %llu MB for some seconds: %u %% gives some back", static_cast<unsigned long long>(memoryUsed >> 20),
            static_cast<unsigned long long>(memoryBudget >> 20), freedPercent);
    if (roomChanged)
        Log(L"DLSS quality: graphics memory %llu of %llu MB: there is some for up to %u %%", static_cast<unsigned long long>(memoryUsed >> 20),
            static_cast<unsigned long long>(memoryBudget >> 20), mostNow);
    if (moves.count)
        Log(L"DLSS quality: dynamic in %.0f s: %u changes, %u to %u %%, %.1f on average, longest frame %.1f ms",
            moves.lasted / 1e6, moves.count, moves.low, moves.high, moves.weighted / moves.lasted, static_cast<double>(moves.longestUs) / 1000.0);
    if (passing)
        Log(L"DLSS quality: %u %% for a second, so that the engine makes its buffers anew", passing);
    if (dynamicTo)
        Log(L"DLSS quality: dynamic %u -> %u %%, %.1f ms a frame for %.1f ms wanted, graphics card %u %% busy, DLSS %.1f ms and made for up to "
            L"%u %%%ls", dynamicFrom, dynamicTo, dynamicMs, dynamicGoalMs, gGpuLoad.load(std::memory_order_acquire) / 10,
            gDlssTimeUs.load(std::memory_order_acquire) / 1000.0, dynamicFree,
            dynamicLimited ? L": a lower size does not help" : L"");
    if (cutShort)
        Log(L"DLSS quality: %hs to %hs while DLSS ran, another pick came before the end: rendered at that size=%d after %.1f "
            L"ms, DLSS made again=%d, frame times %ls ms (usual %.1f ms)", NameOf(cut.From()).value, NameOf(cut.To()).value,
            cut.Followed(), static_cast<double>(cut.FollowAfterUs()) / 1000.0, cut.Recreated(), FrameTimesOf(cut).value,
            static_cast<double>(cut.UsualFrameUs()) / 1000.0);
    if (cadenceChanged)
        Log(L"DLSS quality: the game asks for its %ls render size %hs (in %u of the last %u frames; %llu asks so far, %llu "
            L"before the first frame, and %llu by Streamline itself)", KindName(rayReconstruction), CadenceName(cadence),
            askedFrames, AskRate::kWindow, static_cast<unsigned long long>(asks), static_cast<unsigned long long>(before),
            static_cast<unsigned long long>(streamlineAsks));
    if (variesNow)
        Log(L"DLSS quality: the game moves its %ls render size without making DLSS again (%ux%u to %ux%u so far): it has a "
            L"dynamic resolution of its own", KindName(rayReconstruction), smallest.width, smallest.height, largest.width,
            largest.height);
    const auto ms = [](uint64_t us) noexcept { return static_cast<double>(us) / 1000.0; };
    switch (outcome)
    {
    case Trial::Outcome::eFollowed:
        if (throughEngine)
            Log(L"DLSS quality: %hs to %hs while DLSS ran, through %ls: rendered at %ux%u after %.1f ms (%llu frames), DLSS "
                L"made again=%d, longest frame %.1f ms (usual %.1f ms), frame times %ls ms, graphics memory %llu of %llu MB, system %llu MB",
                NameOf(trial.From()).value, NameOf(trial.To()).value,
                engine->name, render.width, render.height, ms(trial.FollowAfterUs()),
                static_cast<unsigned long long>(trial.FollowAfterFrames()), trial.Recreated(), ms(trial.LongestFrameUs()),
                ms(trial.UsualFrameUs()), FrameTimesOf(trial).value, static_cast<unsigned long long>(memoryUsed >> 20),
                static_cast<unsigned long long>(memoryBudget >> 20),
                static_cast<unsigned long long>(gMemorySystem.load(std::memory_order_acquire) >> 20));
        else
            Log(L"DLSS quality: %hs to %hs while DLSS ran: the game asked again after %.1f ms (%llu frames)%ls and rendered at "
            L"%ux%u after %.1f ms (%llu frames), DLSS made again=%d, longest frame %.1f ms (usual %.1f ms)",
            NameOf(trial.From()).value, NameOf(trial.To()).value, ms(trial.AskAfterUs()),
            static_cast<unsigned long long>(trial.AskAfterFrames()),
            trial.ReAskedByItself() ? L"" : L", not by itself", render.width, render.height, ms(trial.FollowAfterUs()),
            static_cast<unsigned long long>(trial.FollowAfterFrames()), trial.Recreated(), ms(trial.LongestFrameUs()),
            ms(trial.UsualFrameUs()));
        break;
    case Trial::Outcome::eNoAsk:
        Log(L"DLSS quality: %hs to %hs while DLSS ran: the game has not asked again in %.0f s; it takes the change when it "
            L"next asks", NameOf(trial.From()).value, NameOf(trial.To()).value, ms(Trial::kAskWaitUs) / 1000.0);
        break;
    case Trial::Outcome::eAskedOnly:
        Log(L"DLSS quality: %hs to %hs while DLSS ran: the game asked again after %.1f ms but still renders at %ux%u %u "
            L"frames later", NameOf(trial.From()).value, NameOf(trial.To()).value, ms(trial.AskAfterUs()), render.width,
            render.height, Trial::kFollowFrames);
        break;
    default: break;
    }
    remake.marks = marks;
    remake.trims = trims;
    remake.unseen = unseen;
    remake.over = over;
    return remake;
}

void Finished(Api api, const NVSDK_NGX_Handle* handle, NVSDK_NGX_Result result) noexcept
{
    if (!handle || gLive.load(std::memory_order_acquire) == 0) return;
    // Two frames may pass between a new size and the feature made for it.
    constexpr uint32_t kRefusals = 4;
    const Selection requested = Current();
    const Model model = ReadModel(ReconstructsRays(api, handle));
    bool rejected = false, other = false, exact = false;
    Size render{}, shape{};
    int32_t quality = -1;
    {
        std::lock_guard lock(gMutex);
        Feature* const feature = FindFeature(static_cast<uint32_t>(api), handle);
        if (!feature) return;
        if (!NVSDK_NGX_FAILED(result)) { feature->failures = 0; return; }
        ++feature->failures;
        if (!gControl.Touched()) return;
        render = feature->lastRender;
        shape = feature->shape;
        quality = feature->shapeQuality;
        // A size its mode's range holds, and DLSS does not take it after all. A frame of a size nobody expects it to take is
        // one on the way to another size, or back from a loading screen.
        const bool promised = Takes(*feature, render, model);
        exact = !(render == shape) && !feature->exactNow && (promised || feature->failures >= kRefusals);
        if (!exact && (feature->failures < kRefusals || !gControl.Owns() || requested.mode == Mode::eGame)) return;
        feature->failures = 0;
        if (exact)
        {
            feature->exactNow = true;   // the next frame makes it for this size
            if (promised && quality >= 0 && quality < 32) gNarrowModes |= 1u << quality;
        }
        else if (InGap(render, feature->key.output) && !feature->triedOther)
            other = feature->otherMode = feature->triedOther = true;   // the next frame makes it in the other mode
        else
        {
            gControl.Reject(requested);   // the next frame gives the game's own scale back
            rejected = true;
        }
    }
    if (exact)
        Log(L"DLSS quality: DLSS refused %ux%u from a feature made for %ux%u as %hs (0x%08X): it is made for that size",
            render.width, render.height, shape.width, shape.height, PerfQualityName(quality), static_cast<uint32_t>(result));
    if (rejected || other)
        Log(L"DLSS quality: DLSS refused %u frames in a row at %ux%u as %hs (0x%08X): %hs %ls", kRefusals, render.width,
            render.height, PerfQualityName(quality), static_cast<uint32_t>(result), NameOf(requested).value,
            other ? L"is tried in the mode beside it" : L"is not used until another quality is picked");
}

bool TakePreparation(Api api, const NVSDK_NGX_Handle* handle, Remake& out) noexcept
{
    if (!handle || gLive.load(std::memory_order_acquire) == 0) return false;
    std::lock_guard lock(gMutex);
    Feature* const feature = FindFeature(static_cast<uint32_t>(api), handle);
    if (!feature || feature->ahead != Feature::Ahead::eWanted) return false;
    feature->ahead = Feature::Ahead::eRunning;
    feature->aheadUs = NowUs();
    out = {true, feature->aheadSize, feature->aheadOwn ? -1 : feature->aheadQuality};
    return true;
}

void Prepared(Api api, const NVSDK_NGX_Handle* handle, Size size, int32_t quality, bool ready) noexcept
{
    const Model model = ReadModel(ReconstructsRays(api, handle));
    std::lock_guard lock(gMutex);
    Feature* const feature = FindFeature(static_cast<uint32_t>(api), handle);
    if (!feature || feature->ahead != Feature::Ahead::eRunning || !(feature->aheadSize == size)
        || quality != (feature->aheadOwn ? -1 : feature->aheadQuality)) return;
    feature->ahead = ready ? Feature::Ahead::eReady : Feature::Ahead::eFailed;
    if (ready) NoteSize(size, model);
    feature->aheadUs = NowUs();
}

void StartAnew() noexcept { gStartAnew.store(true, std::memory_order_release); }
void PassSize() noexcept { gPassWanted.store(true, std::memory_order_release); }
void SetDlssTime(double ms) noexcept
{
    if (ms > 0.0 && ms < 1000.0) gDlssTimeUs.store(static_cast<uint32_t>(ms * 1000.0), std::memory_order_release);
}
void SetGpuLoad(double load) noexcept
{
    gGpuLoad.store(load > 0.0 && load <= 1.0 ? static_cast<uint32_t>(load * 1000.0 + 0.5) : 0u, std::memory_order_release);
    gGpuReadings.fetch_add(1, std::memory_order_release);
}
void SetDynamic(double renderedFps, uint32_t low, uint32_t high, bool hold, double atHalf) noexcept
{
    std::lock_guard lock(gMutex);
    gDynamicHold = hold;
    gDynamicFps = renderedFps;
    gDynamicAtHalf = atHalf;
    gDynamicRange = dynamic_resolution::NormalizeRange(low, high);
}

bool KeepsSpares() noexcept { return gKeepsSpares.load(std::memory_order_acquire); }
void SetMemory(uint64_t used, uint64_t named, uint64_t system, uint64_t resting) noexcept
{
    const uint64_t budget = gMemoryLimit.Read(used, named, NowUs());
    gKeepsSpares.store(KeepsRests(gKeepsSpares.load(std::memory_order_acquire), used + resting, budget), std::memory_order_release);
    // Logged when it is full, when it is not any more, and when half a gigabyte moved. The worker alone calls this.
    static uint64_t logged = 0, loggedBudget = 0, loggedSystem = 0;
    static bool wasFull = false;
    gMemoryUsed.store(used, std::memory_order_release);
    gMemoryBudget.store(budget, std::memory_order_release);
    gMemorySystem.store(system, std::memory_order_release);
    gMemoryReadUs.store(NowUs(), std::memory_order_release);
    const bool full = budget && used + (uint64_t(128) << 20) > budget;
    const uint64_t moved = used > logged ? used - logged : logged - used;
    const uint64_t budgetMoved = budget > loggedBudget ? budget - loggedBudget : loggedBudget - budget;
    const uint64_t systemMoved = system > loggedSystem ? system - loggedSystem : loggedSystem - system;
    if (!budget || (full == wasFull && moved < (uint64_t(512) << 20) && budgetMoved < (uint64_t(512) << 20)
        && systemMoved < (uint64_t(128) << 20))) return;
    wasFull = full;
    logged = used;
    loggedBudget = budget;
    loggedSystem = system;
    Log(L"DLSS quality: graphics memory in use %llu of %llu MB%ls, and %llu MB of system memory (Windows names %llu MB); %llu MB more in networks that rest",
        static_cast<unsigned long long>(used >> 20), static_cast<unsigned long long>(budget >> 20), full ? L": full" : L"",
        static_cast<unsigned long long>(system >> 20), static_cast<unsigned long long>(named >> 20), static_cast<unsigned long long>(resting >> 20));
}

void Released(Api api, const NVSDK_NGX_Handle* handle) noexcept
{
    if (!handle || gLive.load(std::memory_order_acquire) == 0) return;
    std::lock_guard lock(gMutex);
    Feature* const feature = FindFeature(static_cast<uint32_t>(api), handle);
    if (!feature) return;
    Session& session = SessionOf(feature->key.rayReconstruction);
    if (session.primary == handle) session.primary = nullptr;
    *feature = {};
    CountLive();
}

Snapshot Read() noexcept
{
    Snapshot snapshot{};
    snapshot.requested = Requested();
    snapshot.excluded = gExcluded.load(std::memory_order_acquire);
    if (snapshot.excluded) return snapshot;
    const uint64_t now = NowUs();
    std::lock_guard lock(gMutex);
    const auto running = [now](const Session& session) noexcept
    { return session.frames && now - session.lastFrameUs <= 1'000'000u; };
    // Ray Reconstruction replaces Super Resolution while it runs.
    const Session& session = running(gSessions[1]) || (!running(gSessions[0]) && gSessions[1].lastFrameUs
        > gSessions[0].lastFrameUs) ? gSessions[1] : gSessions[0];
    snapshot.asked = gSessions[0].asks || gSessions[1].asks || gSessions[0].streamlineAsks || gSessions[1].streamlineAsks;
    snapshot.told = session.told;
    snapshot.render = session.render;
    snapshot.output = session.output;
    snapshot.asks = session.asks;
    snapshot.streamlineAsks = session.streamlineAsks;
    snapshot.frames = session.frames;
    snapshot.cadence = session.rate.Current();
    snapshot.askedFrames = session.rate.LastAskedFrames();
    snapshot.variesSize = session.varies;
    snapshot.shared = gShared;
    snapshot.engine = gControl.Proven();
    snapshot.engineRefused = !gControl.Usable();
    snapshot.enginePercent = gControl.Owns() ? gControl.Applied() : 0.0f;
    snapshot.dynamicPercent = snapshot.requested.mode == Mode::eDynamic ? gDynamicPercent.load(std::memory_order_acquire) : 0;
    snapshot.dynamicLimited = snapshot.dynamicPercent && gDynamic.LimitedElsewhere();
    const Selection current = Current();
    Standing standing{};
    standing.requested = current;
    standing.running = running(session);
    // follows was judged for the pick of the last frame.
    standing.follows = session.follows && session.judged == current;
    standing.notOffered = current.mode != Mode::eGame && (session.refused == current || gControl.Rejected() == current);
    // The engine's scale at hand: the pick is only a frame away, whether or not the game ever asked.
    standing.asks = snapshot.engine ? 1 : session.asks;
    standing.frames = session.frames;
    standing.toldRequested = !snapshot.engine && session.anyTold && session.lastTold == current;
    standing.createdSinceTold = session.createdSinceTold;
    standing.framesSinceCreate = session.framesSinceCreate;
    snapshot.state = StateOf(standing);
    return snapshot;
}

#if defined(MFG_DLSS_QUALITY_TESTING)
namespace testing
{
void SetClock(Clock clock) noexcept { gClock.store(clock, std::memory_order_release); }
void SetStreamlineCheck(StreamlineCheck check) noexcept { gStreamlineCheck.store(check, std::memory_order_release); }
void Reset() noexcept
{
    std::scoped_lock lock(gMutex, gSlotMutex);
    gAnswers = {};
    gFeatures = {};
    gSessions = {};
    gControl = {};
    gReleasedUs = gShared = 0;
    gNarrowModes = 0;
    gRoundsUp = true;
    gSizeCount = 0;
    gPurgedUs = 0;
    gMemoryUsed.store(0);
    gMemoryBudget.store(0);
    gMemorySystem.store(0);
    gMemoryReadUs.store(0);
    gMemoryLimit = {};
    gFullUs = 0;
    gStartAnew.store(false);
    gLastEvaluated = {};
    gDynamic = {};
    gDynamicFps = gDynamicAtHalf = 0.0;
    gDynamicRange = {};
    gDynamicLines = 0;
    gDynamicPercent.store(0);
    gDlssTimeUs.store(0);
    gGpuLoad.store(0);
    gGpuReadings.store(0);
    gReadingsSeen = 0;
    gLoads = {};
    gDynamicHold = false;
    gKeepsSpares.store(true);
    gPassPercent.store(0);
    gPassWanted.store(false);
    gPassBeganUs = gPassThereUs = 0;
    gPace = {};
    gGrows = false;
    gRoomRule = {};
    gBeyondUs = 0;
    gRoomLines = gCutLines = 0;
    gRoomMost = gRoomLogged = 0;
    gMoves = {};
    gMoveLines = 0;
    gCostProbe.store(nullptr);
    gRrCostProbe.store(nullptr);
    gEngine.store(nullptr);
    for (auto& slot : gSlots) { slot.original.store(nullptr); slot.api = 0; slot.rayReconstruction = false; }
    gLive.store(0);
    gLoader.store(nullptr);
    gRequested.store(0);
    gRequestedKnown.store(false);
    gRequestedUs.store(0);
    gExcluded.store(false);
    gLogLines.store(0);
    gAskLines.store(0);
}
}
#endif
}
