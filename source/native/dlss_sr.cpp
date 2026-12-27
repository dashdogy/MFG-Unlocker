#include "dlss_sr.h"
#include "dlss_memory.h"
#include "dlss_sr_override.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <new>
#include <shared_mutex>

namespace dlss_sr
{
namespace
{
std::mutex gMutex;
Tracker<8, 8> gTracker; // guarded by gMutex

// A saved selection per feature, loaded lazily until the worker publishes one.
struct Selection
{
    std::atomic<uint32_t> value{kGameOrDriver};
    std::atomic<bool> initialized{false};
    std::atomic<InitialSelectionLoader> loader{nullptr};
    std::mutex mutex;
};
Selection gSelections[2];

std::atomic<LogCallback> gLog{nullptr};
std::atomic<DrsHookInstaller> gInstaller{nullptr};
std::atomic<RuntimeEligibilityProbe> gRuntimeEligibility{nullptr};
std::atomic<bool> gDrsHookReady{false};

// Each provider's DRS read, guarded by gDrsMutex.
struct DrsState
{
    bool observed = false;
    bool driverValueValid = false;
    uint32_t driverValue = 0;
    bool suppressed = false;
    uint64_t reads = 0;
    uint64_t suppressedReads = 0;
};
std::mutex gDrsMutex;
DrsState gDrs[2];
std::atomic<bool> gFixedByDriver[2]{};
std::atomic<uint64_t> gDrsCalls{0};
std::atomic<uint64_t> gDrsNotProvider{0};
std::atomic<uint64_t> gDrsNotWritable{0};
std::atomic<uint64_t> gCreates{0};
std::atomic<uint64_t> gCreateRetries{0};
// Fast path for unrelated (frame-generation) Evaluate/Release traffic.
std::atomic<uint32_t> gTracked{0};
std::atomic<uint32_t> gRetiredPending{0};
std::atomic<bool> gReplayDenied{false};
// dlssquality.6: shared by the game's SR and RR calls, held alone by a Create on the mod's thread.
std::shared_mutex gNgx;
thread_local uint32_t tGameCalls = 0;   // calls nest; a shared lock must not be taken twice on a thread
std::atomic<uintptr_t> gHanded{0};   // router.2: took over in this very call and must not start over (HandedOver)
std::atomic<bool> gPreparing{false};
// dlssquality.7: the Purge under way, guarded by gMutex.
struct PurgeState
{
    size_t route = 0;
    uintptr_t handle = 0;   // 0: none
    Shape shape{};
    uint64_t sinceMs = 0;
    uint32_t mark = 0;      // what the GPU writes after the last DLSS call; 0: not recorded yet
    bool first = false;     // the coming call needs it
};
PurgeState gPurge;
// reactive.1, guarded too: the feature whose every call gets a mark, and the last one's.
struct MarkState { size_t route = 0; uintptr_t handle = 0; bool wanted = false; uint32_t mark = 0; };
MarkState gMarks;
struct TrimState { size_t route = 0; uintptr_t handle = 0; };   // 0: none
TrimState gTrim;
std::atomic<bool> gKeeps{true};   // room.1: Keep
Idle gIdle;              // calm.1
std::atomic<ReleaseFn> gPurgeRelease{nullptr};
// presetletter.1: the preset DLSS itself took for each feature made here (dlss_sr_override::Choice); 0: it did not say.
struct Taken { uintptr_t handle = 0; uint32_t preset = 0; uint64_t order = 0; };
std::mutex gTakenMutex;   // a leaf: nothing is called or locked under it
std::array<Taken, 64> gTaken{};
uint64_t gTakenOrder = 0;
#if defined(MFG_DLSS_SR_TESTING)
std::atomic<bool> gTestMarkReached{true};   // the tests' GPU
#endif
bool RuntimeOverrideAllowed(Kind kind) noexcept
{
    const auto probe=gRuntimeEligibility.load(std::memory_order_acquire);
    return probe && probe() && gDrsHookReady.load(std::memory_order_acquire)
        && dlss_sr_override::Supports(kind);
}
#if defined(MFG_DLSS_SR_TESTING)
std::atomic<testing::Clock> gClock{nullptr};
std::atomic<testing::ProviderCheck> gProviderCheck{nullptr};
#endif

constexpr size_t Index(Kind kind) noexcept { return kind == Kind::eSuperResolution ? 0 : 1; }
constexpr const wchar_t* KindName(Kind kind) noexcept { return kind == Kind::eSuperResolution ? L"SR" : L"RR"; }
constexpr NVSDK_NGX_Feature FeatureOf(Kind kind) noexcept
{
    return kind == Kind::eSuperResolution ? NVSDK_NGX_Feature_SuperSampling : NVSDK_NGX_Feature_RayReconstruction;
}

uint64_t NowMs() noexcept
{
#if defined(MFG_DLSS_SR_TESTING)
    if (const auto clock = gClock.load(std::memory_order_acquire)) return clock();
#endif
    return GetTickCount64();
}

void Log(const wchar_t* text) noexcept
{
    if (const auto log = gLog.load(std::memory_order_acquire)) log(text);
}

const wchar_t* PresetName(uint32_t preset) noexcept
{
    static constexpr const wchar_t* kLetters[]{L"default", L"A", L"B", L"C", L"D", L"E", L"F", L"G",
        L"H", L"I", L"J", L"K", L"L", L"M", L"N", L"O"};
    if (preset < std::size(kLetters)) return kLetters[preset];
    return preset == kDrsLatest ? L"latest" : L"?";
}

void SetSelection(Kind kind, uint32_t preset) noexcept
{
    Selection& selection = gSelections[Index(kind)];
    std::lock_guard lock(selection.mutex);
    selection.value.store(IsValidSelectionFor(kind, preset) ? preset : kGameOrDriver, std::memory_order_release);
    selection.initialized.store(true, std::memory_order_release);
}

uint32_t GetSelection(Kind kind) noexcept
{
    Selection& selection = gSelections[Index(kind)];
    if (!selection.initialized.load(std::memory_order_acquire))
    {
        if (const auto loader = selection.loader.load(std::memory_order_acquire))
        {
            const uint32_t loaded = loader();
            std::lock_guard lock(selection.mutex);
            if (!selection.initialized.load(std::memory_order_acquire))
            {
                selection.value.store(IsValidSelectionFor(kind, loaded) ? loaded : kGameOrDriver,
                    std::memory_order_release);
                selection.initialized.store(true, std::memory_order_release);
            }
        }
    }
    return selection.value.load(std::memory_order_acquire);
}

// Called with gMutex held.
void Publish() noexcept
{
    const auto& counters = gTracker.Read();
    gTracked.store(counters.liveSr + counters.liveRr, std::memory_order_release);
    gRetiredPending.store(counters.retiredPending, std::memory_order_release);
}

// NGX parameter values are typed; games and Streamline set these keys as
// unsigned or signed int. Each read tries both and remembers which one held.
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

bool SetValue(const NVSDK_NGX_Parameter* parameters, const char* name, uint32_t value, Stored as) noexcept
{
    auto* writable = const_cast<NVSDK_NGX_Parameter*>(parameters);
    __try
    {
        if (as == Stored::eSigned) writable->Set(name, static_cast<int>(value));
        else writable->Set(name, static_cast<unsigned int>(value));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

CreateKeys ReadKeys(const NVSDK_NGX_Parameter* parameters) noexcept
{
    CreateKeys keys{};
    if (!parameters) return keys;
    const auto read = [&](const char* name, uint32_t bit, uint32_t& value) noexcept
    {
        const Stored type = GetValue(parameters, name, value);
        if (type != Stored::eAbsent) keys.present |= bit;
        if (type == Stored::eSigned) keys.signedValues |= bit;
    };
    uint32_t perfQuality = 0, createFlags = 0, outputSubrects = 0, denoiseMode = 0;
    read(NVSDK_NGX_Parameter_Width, CreateKeys::eWidth, keys.width);
    read(NVSDK_NGX_Parameter_Height, CreateKeys::eHeight, keys.height);
    read(NVSDK_NGX_Parameter_OutWidth, CreateKeys::eOutWidth, keys.outWidth);
    read(NVSDK_NGX_Parameter_OutHeight, CreateKeys::eOutHeight, keys.outHeight);
    read(NVSDK_NGX_Parameter_CreationNodeMask, CreateKeys::eCreationNodeMask, keys.creationNodeMask);
    read(NVSDK_NGX_Parameter_VisibilityNodeMask, CreateKeys::eVisibilityNodeMask, keys.visibilityNodeMask);
    read(NVSDK_NGX_Parameter_PerfQualityValue, CreateKeys::ePerfQuality, perfQuality);
    read(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, CreateKeys::eCreateFlags, createFlags);
    read(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, CreateKeys::eOutputSubrects, outputSubrects);
    // NVSDK_NGX_Parameter_DLSS_Denoise_Mode / _Roughness_Mode / _Use_HW_Depth (nvsdk_ngx_defs_dlssd.h).
    read("DLSS.Denoise.Mode", CreateKeys::eDenoiseMode, denoiseMode);
    read("DLSS.Roughness.Mode", CreateKeys::eRoughnessMode, keys.roughnessMode);
    read("DLSS.Use.HW.Depth", CreateKeys::eUseHwDepth, keys.useHwDepth);
    keys.perfQuality = keys.present & CreateKeys::ePerfQuality ? static_cast<int32_t>(perfQuality) : -1;
    keys.createFlags = static_cast<int32_t>(createFlags);
    keys.outputSubrects = static_cast<int32_t>(outputSubrects);
    keys.denoiseMode = static_cast<int32_t>(denoiseMode);
    return keys;
}

uint32_t ReadGameHint(Kind kind, const NVSDK_NGX_Parameter* parameters, int32_t perfQuality) noexcept
{
    const HintKey key = HintForQuality(perfQuality);
    uint32_t value = 0;
    if (!parameters || key == HintKey::eCount
        || GetValue(parameters, HintNamesFor(kind)[static_cast<size_t>(key)], value) == Stored::eAbsent) return 0;
    return value;
}

struct SavedHints
{
    std::array<uint32_t, kHintNames.size()> value{};
    std::array<Stored, kHintNames.size()> stored{};
    const HintNames* names = nullptr;
    bool applied = false;
    bool valid = true;
};

// Streamline shares this parameter object between features and its optimal-
// settings queries. Snapshot values, never a retained/dereferenced Create pointer.
constexpr std::array<const char*, 12> kCreateNames{
    NVSDK_NGX_Parameter_Width, NVSDK_NGX_Parameter_Height,
    NVSDK_NGX_Parameter_OutWidth, NVSDK_NGX_Parameter_OutHeight,
    NVSDK_NGX_Parameter_CreationNodeMask, NVSDK_NGX_Parameter_VisibilityNodeMask,
    NVSDK_NGX_Parameter_PerfQualityValue, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
    NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects,
    "DLSS.Denoise.Mode", "DLSS.Roughness.Mode", "DLSS.Use.HW.Depth"};
std::array<uint32_t, 12> CreateValues(const CreateKeys& k) noexcept
{
    return {k.width,k.height,k.outWidth,k.outHeight,k.creationNodeMask,k.visibilityNodeMask,
        static_cast<uint32_t>(k.perfQuality),static_cast<uint32_t>(k.createFlags),
        static_cast<uint32_t>(k.outputSubrects),static_cast<uint32_t>(k.denoiseMode),k.roughnessMode,k.useHwDepth};
}
struct SavedCreateKeys
{
    std::array<uint32_t, 12> values{};
    std::array<Stored, 12> types{};
    uint32_t written = 0;
    bool valid = true;
};
bool RestoreCreateKeys(const NVSDK_NGX_Parameter* p,const SavedCreateKeys& saved) noexcept
{
    bool restored=true;
    for(size_t i=0;i<kCreateNames.size();++i)
        if(saved.written&(1u<<i))
        {
            uint32_t seen=0;
            const bool set=SetValue(p,kCreateNames[i],saved.values[i],saved.types[i]);
            restored &= set&&GetValue(p,kCreateNames[i],seen)!=Stored::eAbsent&&seen==saved.values[i];
        }
    return restored;
}
SavedCreateKeys ApplyCreateKeys(const NVSDK_NGX_Parameter* p,const CreateRecord& original) noexcept
{
    SavedCreateKeys saved{};
    const auto values=CreateValues(original.keys);
    const size_t count=original.kind==Kind::eSuperResolution?9:12;
    // Read everything before writing. Missing original fields are never invented;
    // later optional fields get their documented default (zero), then are restored.
    for(size_t i=0;i<count;++i)
    {
        saved.types[i]=GetValue(p,kCreateNames[i],saved.values[i]);
        if((original.keys.present&(1u<<i))&&saved.types[i]==Stored::eAbsent)saved.valid=false;
        // Only output-subrects has a replayed absent -> false default. Do not
        // guess defaults for a later-added quality, flags, node or RR mode.
        if(!(original.keys.present&(1u<<i))&&saved.types[i]!=Stored::eAbsent&&i!=8)saved.valid=false;
    }
    if(!saved.valid)return saved;
    for(size_t i=0;i<count;++i)
    {
        if(saved.types[i]==Stored::eAbsent)continue;
        const uint32_t value=(original.keys.present&(1u<<i))?values[i]:0;
        const Stored as=(original.keys.signedValues&(1u<<i))?Stored::eSigned:Stored::eUnsigned;
        saved.written|=1u<<i; // restore even if Set faults part way through
        uint32_t seen=0;
        if(!SetValue(p,kCreateNames[i],value,as)||GetValue(p,kCreateNames[i],seen)==Stored::eAbsent||seen!=value)
        {saved.valid=false;break;}
    }
    return saved;
}
void CaptureHints(CreateRecord& record,const NVSDK_NGX_Parameter* p) noexcept
{
    const auto& names=HintNamesFor(record.kind);
    for(size_t i=0;i<names.size();++i)
    {
        const auto type=GetValue(p,names[i],record.hints[i]);
        if(type!=Stored::eAbsent)record.hintsPresent|=1u<<i;
        if(type==Stored::eSigned)record.hintsSigned|=1u<<i;
    }
}
SavedHints ReplayHints(const NVSDK_NGX_Parameter* p,const CreateRecord& original) noexcept
{
    SavedHints saved{};saved.names=&HintNamesFor(original.kind);
    for(size_t i=0;i<saved.names->size();++i)
        saved.stored[i]=GetValue(p,(*saved.names)[i],saved.value[i]);
    for(size_t i=0;i<saved.names->size();++i)
    {
        const bool present=original.hintsPresent&(1u<<i);
        const uint32_t value=present?original.hints[i]:0;
        saved.applied=true;
        uint32_t seen=0;
        saved.valid &= SetValue(p,(*saved.names)[i],value,
            (original.hintsSigned&(1u<<i))?Stored::eSigned:Stored::eUnsigned)
            && GetValue(p,(*saved.names)[i],seen)!=Stored::eAbsent && seen==value;
    }
    return saved;
}

// Every quality mode gets the selection, so the game's mode needs no decoding.
SavedHints ApplyHints(Kind kind, const NVSDK_NGX_Parameter* parameters, uint32_t preset) noexcept
{
    SavedHints saved{};
    if (!parameters || !IsOverrideFor(kind, preset)) return saved;
    saved.names = &HintNamesFor(kind);
    for (size_t i = 0; i != saved.names->size(); ++i)
        saved.stored[i] = GetValue(parameters, (*saved.names)[i], saved.value[i]);
    for (size_t i = 0; i != saved.names->size(); ++i)
        saved.applied |= SetValue(parameters, (*saved.names)[i], preset, Stored::eUnsigned);
    return saved;
}

// An absent key reads as Default (0) to the provider, so 0 restores it.
bool RestoreHints(const NVSDK_NGX_Parameter* parameters, const SavedHints& saved) noexcept
{
    if (!saved.applied) return true;
    bool restored=true;
    for (size_t i = 0; i != saved.names->size(); ++i)
    {
        const bool present = saved.stored[i] != Stored::eAbsent;
        const uint32_t value=present ? saved.value[i] : 0;
        const bool set=SetValue(parameters, (*saved.names)[i], value,
            present ? saved.stored[i] : Stored::eUnsigned);
        uint32_t seen=0;
        restored &= set&&GetValue(parameters,(*saved.names)[i],seen)!=Stored::eAbsent&&seen==value;
    }
    return restored;
}

ID3D12Device* CommandDevice(ID3D12GraphicsCommandList* command) noexcept
{
    ID3D12Device* device = nullptr;
    if (!command) return nullptr;
    __try
    {
        if (FAILED(command->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device)))) device = nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { device = nullptr; }
    return device;
}

uintptr_t CreatedHandle(NVSDK_NGX_Result result, NVSDK_NGX_Handle** output) noexcept
{
    if (result != NVSDK_NGX_Result_Success || !output) return 0;
    __try { return reinterpret_cast<uintptr_t>(*output); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// An NGX feature provider (snippet) exports NVSDK_NGX_GetSnippetVersion; the
// NGX runtime does not. Read from the export table, never via GetProcAddress
// (this runs inside an NvAPI call).
bool ExportsName(HMODULE module, const char* name) noexcept
{
    if (!module) return false;
    __try
    {
        const auto base = reinterpret_cast<const uint8_t*>(module);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
        const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        const uint32_t imageSize = nt->OptionalHeader.SizeOfImage;
        if (!directory.VirtualAddress || directory.VirtualAddress >= imageSize
            || directory.Size > imageSize - directory.VirtualAddress) return false;
        const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + directory.VirtualAddress);
        if (exports->AddressOfNames >= imageSize
            || static_cast<uint64_t>(exports->NumberOfNames) * 4 > imageSize - exports->AddressOfNames) return false;
        const auto* names = reinterpret_cast<const uint32_t*>(base + exports->AddressOfNames);
        const size_t length = strlen(name);
        for (uint32_t i = 0; i != exports->NumberOfNames; ++i)
        {
            if (names[i] >= imageSize || length + 1 > imageSize - names[i]) continue;
            if (memcmp(base + names[i], name, length + 1) == 0) return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

bool IsProvider(HMODULE caller) noexcept
{
#if defined(MFG_DLSS_SR_TESTING)
    if (const auto check = gProviderCheck.load(std::memory_order_acquire)) return check(caller);
#endif
    return ExportsName(caller, "NVSDK_NGX_GetSnippetVersion");
}

const wchar_t* ApiName(CreateApi api) noexcept
{
    return api == CreateApi::eVulkan ? L"vulkan" : api == CreateApi::eVulkan1 ? L"vulkan1"
        : api == CreateApi::eD3D11 ? L"d3d11" : L"d3d12";
}

// The time a Create takes on the game's thread: the most a change without one can save.
double Milliseconds() noexcept
{
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceCounter(&now);
    return QueryPerformanceFrequency(&frequency) && frequency.QuadPart
        ? static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart) : 0.0;
}

// `preset` 0: forget it, before the handle's address can be given to another feature.
void NoteTaken(uintptr_t handle, uint32_t preset) noexcept
{
    if (!handle) return;
    std::lock_guard lock(gTakenMutex);
    Taken* place = nullptr;
    for (Taken& one : gTaken)
        if (one.handle == handle) { place = &one; break; }
    if (!preset)
    {
        if (place) *place = {};
        return;
    }
    if (!place)
    {
        place = &gTaken[0];
        for (Taken& one : gTaken)
            if (one.order < place->order) place = &one;   // a free one has order 0
    }
    *place = {handle, preset, ++gTakenOrder};
}

uint32_t TakenBy(uintptr_t handle) noexcept
{
    if (!handle) return 0;
    std::lock_guard lock(gTakenMutex);
    for (const Taken& one : gTaken)
        if (one.handle == handle) return one.preset;
    return 0;
}

// The key of the mode a Create is for, as the provider's selector is asked with it; nullptr when the Create names none.
const char* HintNameOf(const CreateRecord& record) noexcept
{
    const HintKey key = HintForQuality(record.keys.perfQuality);
    return key == HintKey::eCount ? nullptr : HintNamesFor(record.kind)[static_cast<size_t>(key)];
}

void LogCreate(const CreateRecord& record, NVSDK_NGX_Result result, const wchar_t* what, double took = 0.0) noexcept
{
    const uint32_t taken = TakenBy(record.handle);
    wchar_t text[400]{};
    swprintf_s(text, L"DLSS %ls %ls: result=0x%08X handle=%p render=%ux%u output=%ux%u quality=%d "
        L"gameHint=%ls selection=%ls inUse=%ls fixedByDriver=%d api=%ls took=%.1f ms",
        KindName(record.kind), what, static_cast<uint32_t>(result),
        reinterpret_cast<void*>(record.handle), record.keys.width, record.keys.height,
        record.keys.outWidth, record.keys.outHeight, record.keys.perfQuality,
        PresetName(record.gameHint), record.preset ? PresetName(record.preset) : L"game/driver",
        taken ? PresetName(taken) : L"unknown",
        gFixedByDriver[Index(record.kind)].load(std::memory_order_acquire), ApiName(record.api), took);
    Log(text);
}

// The call's own entry is present (CreateFeature1 also needs its VkDevice).
bool Callable(const CreateCall& call) noexcept
{
    switch (call.api)
    {
    case CreateApi::eVulkan: return call.vulkan != nullptr;
    case CreateApi::eVulkan1: return call.vulkan1 && call.device;
    case CreateApi::eD3D11: return call.d3d11 != nullptr;
    default: return call.d3d12 != nullptr;
    }
}

NVSDK_NGX_Result Invoke(const CreateCall& call, NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* parameters,
    NVSDK_NGX_Handle** output) noexcept
{
    if (!Callable(call)) return NVSDK_NGX_Result_FAIL_NotInitialized;
    switch (call.api)
    {
    case CreateApi::eVulkan: return call.vulkan(call.command, feature, parameters, output);
    case CreateApi::eVulkan1: return call.vulkan1(call.device, call.command, feature, parameters, output);
    case CreateApi::eD3D11: return call.d3d11(static_cast<ID3D11DeviceContext*>(call.command), feature, parameters, output);
    default: return call.d3d12(static_cast<ID3D12GraphicsCommandList*>(call.command), feature, parameters, output);
    }
}

// A live re-create on this Evaluate's command list or buffer, through the
// entry the game's Create used (CreateFeature1 with the game's VkDevice).
// Not callable when this Evaluate belongs to another API or the route lacks it.
CreateCall RecreateCall(const CreateCall& evaluate, const CreateRecord& creation) noexcept
{
    CreateCall call{};
    call.api = creation.api;
    call.command = evaluate.command;
    const bool vulkan = evaluate.api == CreateApi::eVulkan || evaluate.api == CreateApi::eVulkan1;
    if (creation.api == CreateApi::eD3D12 && evaluate.api == CreateApi::eD3D12) call.d3d12 = evaluate.d3d12;
    else if (creation.api == CreateApi::eD3D11 && evaluate.api == CreateApi::eD3D11) call.d3d11 = evaluate.d3d11;
    else if (creation.api == CreateApi::eVulkan && vulkan) call.vulkan = evaluate.vulkan;
    else if (creation.api == CreateApi::eVulkan1 && vulkan)
    {
        call.vulkan1 = evaluate.vulkan1;
        call.device = reinterpret_cast<void*>(creation.device);
    }
    return call;
}

NVSDK_NGX_Result InvokeCreate(const CreateCall& call,NVSDK_NGX_Feature feature,
    const NVSDK_NGX_Parameter* parameters,NVSDK_NGX_Handle** output,const SavedHints* saved,
    dlss_sr_override::Request* request,const SavedCreateKeys* keys = nullptr,bool* restored = nullptr) noexcept
{
    __try {return Invoke(call,feature,parameters,output);}
    __finally
    {
        const bool hintsOk=RestoreHints(parameters,*saved);
        const bool keysOk=!keys||RestoreCreateKeys(parameters,*keys);
        if(restored)*restored=hintsOk&&keysOk;
        if(!hintsOk||!keysOk)gReplayDenied.store(true,std::memory_order_release);
        request->Leave();
    }
}

// The game's own Create with nothing of ours in it, which still tells the preset DLSS takes.
NVSDK_NGX_Result InvokePlain(const CreateCall& call, NVSDK_NGX_Feature feature, const NVSDK_NGX_Parameter* parameters,
    NVSDK_NGX_Handle** output, dlss_sr_override::Request* request) noexcept
{
    __try { return Invoke(call, feature, parameters, output); }
    __finally { request->Leave(); }
}

NVSDK_NGX_Result CreateWithSelection(const CreateCall& create,
    const NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** output, const CreateRecord& record,
    bool* confirmed = nullptr,const CreateRecord* replay = nullptr,uintptr_t owner = 0) noexcept
{
    if(replay&&gReplayDenied.load(std::memory_order_acquire))return NVSDK_NGX_Result_FAIL_NotInitialized;
    const bool intercepted = IsOverrideFor(record.kind, record.preset) && RuntimeOverrideAllowed(record.kind);
    dlss_sr_override::Request request(record.kind, record.preset, intercepted,
        gRuntimeEligibility.load(std::memory_order_acquire), HintNameOf(record));
    const SavedCreateKeys keys = replay?ApplyCreateKeys(parameters,*replay):SavedCreateKeys{};
    if(!keys.valid){if(!RestoreCreateKeys(parameters,keys))gReplayDenied.store(true);return NVSDK_NGX_Result_FAIL_InvalidParameter;}
    const SavedHints saved = replay&&!IsOverrideFor(record.kind,record.preset)
        ?ReplayHints(parameters,*replay):ApplyHints(record.kind, parameters, record.preset);
    if(!saved.valid)
    {
        const bool hintsOk=RestoreHints(parameters,saved),keysOk=RestoreCreateKeys(parameters,keys);
        if(!hintsOk||!keysOk)gReplayDenied.store(true);
        return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    // dlssquality.7: a feature of ours lets DLSS give its memory back when it is the last one.
    uint32_t freeMemory = 0;
    const Stored freeStored = replay ? GetValue(parameters, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, freeMemory) : Stored::eAbsent;
    if (replay) SetValue(parameters, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1, Stored::eSigned);
    bool restored=true;
    // router.2: one of ours in place of the game's `owner` can take over from another one. Ray Reconstruction only: with DLSS L and M a feature
    // that rested breaks (ServesAgain), and those keep what they know at another size.
    // first.1: the game's own as well, which comes first: NVIDIA's runtime asks nobody else afterwards.
    const bool routed = (replay ? owner != 0 : create.known) && create.api == CreateApi::eD3D12 && record.kind == Kind::eRayReconstruction;
    dlss_memory::Scope memory(parameters, routed ? static_cast<ID3D12GraphicsCommandList*>(create.command) : nullptr,
        record.kind == Kind::eRayReconstruction, record.keys.outWidth);
    const NVSDK_NGX_Result result = InvokeCreate(create, FeatureOf(record.kind), parameters, output, &saved, &request,&keys,&restored);
    memory.Made(CreatedHandle(result, output));
    NoteTaken(CreatedHandle(result, output), request.choice.preset);
    if (replay) SetValue(parameters, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, freeMemory,
        freeStored == Stored::eAbsent ? Stored::eSigned : freeStored);
    if(!restored)Log(L"DLSS live creation parameter restoration failed; further recreation disabled until restart");
    if (confirmed) *confirmed = restored&&(!intercepted || request.Confirmed());
    return result;
}

void ReleaseOurs(ReleaseFn release, uintptr_t handle, const wchar_t* why) noexcept
{
    if (!release || !handle) return;
    NoteTaken(handle, 0);
    const NVSDK_NGX_Result result = release(reinterpret_cast<NVSDK_NGX_Handle*>(handle));
    dlss_memory::Released(handle);
    wchar_t text[160]{};
    swprintf_s(text, L"DLSS replaced handle released (%ls): handle=%p result=0x%08X", why,
        reinterpret_cast<void*>(handle), static_cast<uint32_t>(result));
    Log(text);
}
}

void SetRequested(uint32_t preset) noexcept { SetSelection(Kind::eSuperResolution, preset); }
uint32_t Requested() noexcept { return GetSelection(Kind::eSuperResolution); }
void SetRequestedRr(uint32_t preset) noexcept { SetSelection(Kind::eRayReconstruction, preset); }
uint32_t RequestedRr() noexcept { return GetSelection(Kind::eRayReconstruction); }
uint32_t RequestedFor(Kind kind) noexcept { return GetSelection(kind); }

void SetInitialSelectionLoader(InitialSelectionLoader loader) noexcept
{
    gSelections[Index(Kind::eSuperResolution)].loader.store(loader, std::memory_order_release);
}

void SetInitialRrSelectionLoader(InitialSelectionLoader loader) noexcept
{
    gSelections[Index(Kind::eRayReconstruction)].loader.store(loader, std::memory_order_release);
}

bool Active() noexcept
{
    return gTracked.load(std::memory_order_acquire) || gRetiredPending.load(std::memory_order_acquire);
}

void SetLogCallback(LogCallback callback) noexcept { gLog.store(callback, std::memory_order_release); }

void SetDrsHookInstaller(DrsHookInstaller installer) noexcept
{
    gInstaller.store(installer, std::memory_order_release);
}
void SetRuntimeEligibilityProbe(RuntimeEligibilityProbe probe) noexcept
{ gRuntimeEligibility.store(probe,std::memory_order_release); }

void PrepareForDevice(ID3D12Device* device) noexcept
{
    const auto installer = gInstaller.load(std::memory_order_acquire);
    if (!installer || !device || gDrsHookReady.load(std::memory_order_acquire)) return;
    if (installer(device)) gDrsHookReady.store(true, std::memory_order_release);
}

void PrepareForVulkan() noexcept
{
    const auto installer = gInstaller.load(std::memory_order_acquire);
    if (!installer || gDrsHookReady.load(std::memory_order_acquire)) return;
    if (installer(nullptr)) gDrsHookReady.store(true, std::memory_order_release);
}

NVSDK_NGX_Result Create(size_t route, const CreateCall& original, NVSDK_NGX_Feature feature,
    const NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** output) noexcept
{
    if (!Callable(original)) return NVSDK_NGX_Result_FAIL_NotInitialized;
    CreateRecord record{};
    record.route = route;
    record.kind = feature == NVSDK_NGX_Feature_SuperSampling ? Kind::eSuperResolution : Kind::eRayReconstruction;
    record.api = original.api;
    record.device = original.api == CreateApi::eVulkan1 ? reinterpret_cast<uintptr_t>(original.device) : 0;
    record.parameters = reinterpret_cast<uintptr_t>(parameters);
    record.preset = RequestedFor(record.kind);
    record.keys = ReadKeys(parameters);
    CaptureHints(record,parameters);
    record.gameHint = ReadGameHint(record.kind, parameters, record.keys.perfQuality);
    // Covers a later NGX initialization of this process. Not from D3D11: the scene feed places the hook for its own
    // NGX start there, and until then the NVIDIA app's preset stands.
    if (original.api != CreateApi::eD3D11 && !gDrsHookReady.load(std::memory_order_acquire))
    {
        if (original.api != CreateApi::eD3D12) PrepareForVulkan();
        else if (ID3D12Device* device = CommandDevice(static_cast<ID3D12GraphicsCommandList*>(original.command)))
        {
            PrepareForDevice(device);
            device->Release();
        }
    }
    bool confirmed = false;
    const double began = Milliseconds();
    NVSDK_NGX_Result result = CreateWithSelection(original, parameters, output, record, &confirmed);
    const double took = Milliseconds() - began;
    if (result == NVSDK_NGX_Result_Success && !confirmed)
    {
        // Preserve the game's successful native handle, but never report that
        // an unconfirmed preset displaced its cached driver override.
        record.preset = kGameOrDriver;
        Log(L"DLSS cached preset override not confirmed on Create; native handle preserved");
    }
    if (result != NVSDK_NGX_Result_Success && IsOverrideFor(record.kind, record.preset))
    {
        // DLSS refused the game's Create with our preset (for example RR preset F
        // below driver 580): the game gets its own settings instead.
        LogCreate(record, result, L"Create refused with the selection; retried with the game's hints");
        gCreateRetries.fetch_add(1, std::memory_order_relaxed);
        record.preset = kGameOrDriver;
        dlss_memory::Scope memory(parameters, original.known && record.kind == Kind::eRayReconstruction ? static_cast<ID3D12GraphicsCommandList*>(original.command)
            : nullptr, true, record.keys.outWidth);
        dlss_sr_override::Request request(record.kind, kGameOrDriver, false, nullptr, HintNameOf(record));
        result = InvokePlain(original, feature, parameters, output, &request);
        memory.Made(CreatedHandle(result, output));
        NoteTaken(CreatedHandle(result, output), request.choice.preset);
    }
    record.handle = CreatedHandle(result, output);
    // dlssquality.7: NVIDIA may hand out the address of a feature Purge released while the game still holds it as a name.
    if (const ReleaseFn release = gPurgeRelease.load(std::memory_order_acquire); release && record.handle
        && NativeGone(route, reinterpret_cast<const NVSDK_NGX_Handle*>(record.handle)))
    {
        NVSDK_NGX_Handle* second = nullptr;
        const uintptr_t other = CreatedHandle(CreateWithSelection(original, parameters, &second, record, &confirmed), &second);
        if (other)
        {
            ReleaseOurs(release, record.handle, L"its address is still in use");
            *output = second;
            record.handle = other;
        }
    }
    if (record.handle)
    {
        std::lock_guard lock(gMutex);
        gTracker.Created(record, NowMs());
        Publish();
    }
    const uint64_t count = gCreates.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 32 || IsOverrideFor(record.kind, record.preset)) LogCreate(record, result, L"Create", took);
    return result;
}

namespace
{
// A few bytes the GPU writes when it has passed a point of the game's command list. Only the evaluating thread uses it.
struct Marker
{
    ID3D12Device* device = nullptr;
    ID3D12Resource* buffer = nullptr;
    const volatile uint32_t* value = nullptr;
    uint32_t last = 0;

    bool Open(ID3D12Device* wanted) noexcept
    {
        if (buffer && device == wanted) return true;
        if (buffer) buffer->Release();
        if (device) device->Release();
        device = nullptr;
        buffer = nullptr;
        value = nullptr;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 256;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(wanted->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&buffer)))) return false;
        void* mapped = nullptr;
        if (FAILED(buffer->Map(0, nullptr, &mapped)) || !mapped)
        {
            buffer->Release();
            buffer = nullptr;
            return false;
        }
        value = static_cast<const volatile uint32_t*>(mapped);
        last = *value;
        device = wanted;
        device->AddRef();
        return true;
    }
    bool Reached(uint32_t mark) const noexcept { return value && static_cast<int32_t>(*value - mark) >= 0; }
};
Marker gMarker;

bool WriteMark(ID3D12GraphicsCommandList* command, uint64_t address, uint32_t mark) noexcept
{
    __try
    {
        ID3D12GraphicsCommandList2* list = nullptr;
        if (FAILED(command->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), reinterpret_cast<void**>(&list))) || !list)
            return false;
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER parameter{};
        parameter.Dest = address;
        parameter.Value = mark;
        const D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
        list->WriteBufferImmediate(1, &parameter, &mode);
        list->Release();
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool MarkReached(uint32_t mark) noexcept
{
#if defined(MFG_DLSS_SR_TESTING)
    if (!gMarker.buffer) return gTestMarkReached.load(std::memory_order_acquire);
#endif
    return gMarker.Reached(mark);
}

// Before the frame's DLSS call: once the GPU is done with every feature, all of them go. The wait is a frame of the GPU's
// work at most; without an answer the size is changed as any other one, and the memory stays.
void FinishPurge(size_t route, uintptr_t game, ReleaseFn release, const NVSDK_NGX_Parameter* parameters) noexcept
{
    constexpr uint64_t kGiveUpMs = 2000;
    PurgeState purge{};
    {
        std::lock_guard lock(gMutex);
        if (gPurge.handle != game || gPurge.route != route || !gPurge.mark) return;
        // A feature under way on the mod's thread would keep the memory: the next frame looks again.
        if (gPreparing.load(std::memory_order_acquire) && !gPurge.first && NowMs() - gPurge.sinceMs < kGiveUpMs) { gPurge.mark = 0; return; }
        purge = gPurge;
        gPurge = {};
    }
    // Another feature beside those there are costs far more than the wait: with the memory full The Witcher 3 took up to two seconds a frame.
    const double waitMs = purge.first ? 1000.0 : 250.0, began = Milliseconds();
    while (!MarkReached(purge.mark) && Milliseconds() - began < waitMs) Sleep(1);
    const double waited = Milliseconds() - began;
    const bool reached = MarkReached(purge.mark);
    const CreateKeys keys = ReadKeys(parameters);
    std::array<uintptr_t, 16> all{};
    size_t count = 0;
    {
        std::lock_guard lock(gMutex);
        if (reached && !gPreparing.load(std::memory_order_acquire))
            count = gTracker.Purge(route, game, reinterpret_cast<uintptr_t>(parameters), keys, purge.shape, all);
        if (!count) gTracker.Reshape(route, game, purge.shape);
        Publish();
    }
    if (count) gPurgeRelease.store(release, std::memory_order_release);
    for (size_t i = 0; i != count; ++i) ReleaseOurs(release, all[i], L"all of them, for their memory");
    if (count) dlss_memory::Collect(true);   // the GPU is done with them, and the one that is made now needs the memory
    wchar_t text[200]{};
    swprintf_s(text, L"DLSS features released for their graphics memory: %zu, after %.1f ms of waiting for the GPU (reached=%d)",
        count, waited, reached);
    Log(text);
}
}

void Purge(size_t route, const NVSDK_NGX_Handle* handle, uint32_t width, uint32_t height, int32_t quality, bool first) noexcept
{
    const uintptr_t game = reinterpret_cast<uintptr_t>(handle);
    std::lock_guard lock(gMutex);
    const uint32_t mark = first && gMarks.route == route && gMarks.handle == game ? gMarks.mark : 0;
    if (first && !mark)
    {
        gPurge = {};
        gTracker.Reshape(route, game, {width, height, quality});
        return;
    }
    gPurge = {route, game, {width, height, quality}, NowMs(), mark, first};
}

bool HandedOver(const NVSDK_NGX_Handle* target) noexcept
{
    uintptr_t handed = reinterpret_cast<uintptr_t>(target);
    return handed && gHanded.compare_exchange_strong(handed, 0, std::memory_order_acq_rel);
}

bool StartsOver(size_t route, const NVSDK_NGX_Handle* target) noexcept
{
    bool idle = false;
    {
        std::lock_guard lock(gMutex);
        idle = gIdle.StartsOver(route, reinterpret_cast<uintptr_t>(target), NowMs());
    }
    static std::atomic<uint32_t> lines{0};
    if (idle && lines.fetch_add(1, std::memory_order_relaxed) < 20)
        Log(L"DLSS starts over: its feature was not in use for a while, and has an old picture");
    return idle;
}

Restart::Restart(const NVSDK_NGX_Parameter* parameters, bool wanted) noexcept
{
    if (!wanted || !parameters) return;
    const Stored type = GetValue(parameters, NVSDK_NGX_Parameter_Reset, value_);
    if (type == Stored::eAbsent) value_ = 0;
    else if (value_) return;   // the game says so itself
    unsigned_ = type == Stored::eUnsigned;
    if (SetValue(parameters, NVSDK_NGX_Parameter_Reset, 1, unsigned_ ? Stored::eUnsigned : Stored::eSigned)) parameters_ = parameters;
}
Restart::~Restart()
{
    if (parameters_) SetValue(parameters_, NVSDK_NGX_Parameter_Reset, value_, unsigned_ ? Stored::eUnsigned : Stored::eSigned);
}

const NVSDK_NGX_Handle* Unseen(size_t route, const NVSDK_NGX_Handle* handle) noexcept
{
    std::lock_guard lock(gMutex);
    const uintptr_t unseen = gTracker.Unseen(route, reinterpret_cast<uintptr_t>(handle));
    // It is in use from now on, whatever had its address before: what it learns here stays.
    gIdle.StartsOver(route, unseen, NowMs());
    return reinterpret_cast<const NVSDK_NGX_Handle*>(unseen);
}

void Trim(size_t route, const NVSDK_NGX_Handle* handle) noexcept
{
    std::lock_guard lock(gMutex);
    gTrim = {route, reinterpret_cast<uintptr_t>(handle)};
}

void Marks(size_t route, const NVSDK_NGX_Handle* handle) noexcept
{
    const uintptr_t game = reinterpret_cast<uintptr_t>(handle);
    std::lock_guard lock(gMutex);
    if (gMarks.route != route || gMarks.handle != game) gMarks = {route, game, false, 0};
    gMarks.wanted = true;
}

void AfterEvaluate(size_t route, const NVSDK_NGX_Handle* handle, ID3D12GraphicsCommandList* command) noexcept
{
    const uintptr_t game = reinterpret_cast<uintptr_t>(handle);
    {
        std::lock_guard lock(gMutex);
        const bool mine = gMarks.handle == game && gMarks.route == route, marks = mine && gMarks.wanted;
        if (mine) { gMarks.wanted = false; gMarks.mark = 0; }   // an earlier call's says nothing of this one
        if (!game || (!marks && (gPurge.handle != game || gPurge.route != route || gPurge.mark))) return;
    }
    uint32_t mark = 0;
    if (ID3D12Device* const device = CommandDevice(command))
    {
        if (gMarker.Open(device))
        {
            mark = ++gMarker.last ? gMarker.last : ++gMarker.last;   // 0 stands for none
            if (!WriteMark(command, gMarker.buffer->GetGPUVirtualAddress(), mark)) mark = 0;
        }
        device->Release();
    }
#if defined(MFG_DLSS_SR_TESTING)
    if (!gMarker.buffer) mark = 1;
#endif
    std::lock_guard lock(gMutex);
    if (gMarks.handle == game && gMarks.route == route) gMarks.mark = mark;
    if (gPurge.handle != game || gPurge.route != route || gPurge.mark) return;
    if (mark) gPurge.mark = mark;
    else
    {
        gTracker.Reshape(route, game, gPurge.shape);
        gPurge = {};
    }
}

bool NativeGone(size_t route, const NVSDK_NGX_Handle* handle) noexcept
{
    if (!gPurgeRelease.load(std::memory_order_acquire)) return false;   // nothing was ever given back
    std::lock_guard lock(gMutex);
    return gTracker.NativeGone(route, reinterpret_cast<uintptr_t>(handle));
}

bool TakePreset(size_t route, const NVSDK_NGX_Handle* handle, uint32_t& width, uint32_t& height, int32_t& quality) noexcept
{
    Shape shape{};
    std::lock_guard lock(gMutex);
    if (!gTracker.TakePreset(route, reinterpret_cast<uintptr_t>(handle), shape)) return false;
    width = shape.width;
    height = shape.height;
    quality = shape.quality;
    return true;
}

namespace
{
// The picked preset of the feature's own kind.
uint32_t PickedFor(size_t route, const NVSDK_NGX_Handle* handle) noexcept
{
    Kind kind = Kind::eSuperResolution;
    {
        std::lock_guard lock(gMutex);
        gTracker.Tracked(route, reinterpret_cast<uintptr_t>(handle), &kind);
    }
    return RequestedFor(kind);
}
}

void NotAhead(size_t route, const NVSDK_NGX_Handle* handle) noexcept
{
    const uint32_t selection = PickedFor(route, handle);
    std::lock_guard lock(gMutex);
    gTracker.NotAhead(route, reinterpret_cast<uintptr_t>(handle), selection);
}

bool Preparing() noexcept { return gPreparing.load(std::memory_order_acquire); }

bool PresetPending(size_t route, const NVSDK_NGX_Handle* handle) noexcept
{
    const uint32_t selection = PickedFor(route, handle);
    std::lock_guard lock(gMutex);
    return gTracker.OtherPreset(route, reinterpret_cast<uintptr_t>(handle), selection);
}

void Keep(bool room) noexcept
{
    if (gKeeps.exchange(room, std::memory_order_acq_rel) == room) return;
    Log(room ? L"DLSS RR keeps the networks of other sizes for later: there is graphics memory for them"
        : L"DLSS RR keeps no network of another size: there is no graphics memory for one that is not in use");
}

namespace
{
// One that another one has just taken over from.
void RestsOrGoes(uintptr_t handle, uint64_t now) noexcept
{
    if (!handle) return;
    if (dlss_memory::Known(handle)) { dlss_memory::Rests(handle); return; }
    std::lock_guard lock(gMutex);
    gTracker.Unfit(handle, now);
    Publish();
}
}

const NVSDK_NGX_Handle* Evaluate(size_t route, const CreateCall& create, ReleaseFn release,
    const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters, bool ahead) noexcept
{
    if (!handle || !Active()) return handle;
    const uintptr_t game = reinterpret_cast<uintptr_t>(handle);
    const uint64_t now = NowMs();
    Kind kind = Kind::eSuperResolution;
    bool tracked = false;
    std::array<uintptr_t, 8> due{};
    size_t dueCount = 0;
    uintptr_t idle = 0, aside = 0;
    const bool handsOver = dlss_memory::HandsOver();
    {
        std::lock_guard lock(gMutex);
        tracked = gTracker.Tracked(route, game, &kind);
        gTracker.TakeTurns(handsOver, gKeeps.load(std::memory_order_acquire));
        if (tracked)
        {
            dueCount = gTracker.DueRetired(now, due, create.api == CreateApi::eD3D11);
            aside = gTracker.LaidAside();
            if (gTrim.handle == game && gTrim.route == route)
            {
                // Windows has its memory already, and the next one that is made would get its pieces.
                // room.1: nor can it take turns when it was made without the dynamic mode, or when there is no memory for one that rests.
                if (release && !(handsOver && gKeeps.load(std::memory_order_acquire) && dlss_memory::Known(game))) idle = gTracker.DropNative(route, game, now);
                // memory.1: asked for once, it goes as soon as it can. With frames of a second the only try came one frame after the change, which is too soon,
                // and 550 MB stayed for 34 s with the memory full (Cyberpunk 2077, 27 Dec 2026).
                if (idle || !gTracker.DropsNative(route, game)) gTrim = {};
            }
            Publish();
        }
    }
    if (!tracked) return handle;
    if (aside) dlss_memory::Rests(aside);
    for (size_t i = 0; i != dueCount; ++i) ReleaseOurs(release, due[i], L"retired");
    if (idle)
    {
        gPurgeRelease.store(release, std::memory_order_release);
        ReleaseOurs(release, idle, L"the game's own, not in use, for its memory");
    }
    if (release) FinishPurge(route, game, release, parameters);
    const uint32_t selection = RequestedFor(kind);
    const bool fixed = gFixedByDriver[Index(kind)].load(std::memory_order_acquire)
        && !RuntimeOverrideAllowed(kind);
    bool needKeys = false;
    {
        std::lock_guard lock(gMutex);
        needKeys = gTracker.NeedsKeys(route, game, selection, fixed);
    }
    const CreateKeys keys = needKeys ? ReadKeys(parameters) : CreateKeys{};
    Plan plan{};
    {
        std::lock_guard lock(gMutex);
        plan = gTracker.Evaluate(route, game, reinterpret_cast<uintptr_t>(parameters),
            needKeys ? &keys : nullptr, selection, now, fixed, ahead);
        Publish();
    }
    // One that rested, the game's own for one. Without its memory the GPU must not come near it: this frame goes without DLSS.
    if (plan.action == Action::eForward && create.api == CreateApi::eD3D12 && !dlss_memory::Ready(plan.handle)) return nullptr;
    if (plan.from && create.api == CreateApi::eD3D12)
    {
        const bool handed = dlss_memory::HandOver(static_cast<ID3D12GraphicsCommandList*>(create.command), plan.from, plan.handle);
        RestsOrGoes(plan.from, now);
        gHanded.store(handed ? plan.handle : 0, std::memory_order_release);
        static std::atomic<uint32_t> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) < 40)
        {
            wchar_t text[200]{};
            swprintf_s(text, handed ? L"DLSS RR goes on at another size with what it knows of the frames before: from handle=%p to %p"
                : L"DLSS RR starts over at another size: handle=%p could not hand on to %p", reinterpret_cast<void*>(plan.from), reinterpret_cast<void*>(plan.handle));
            Log(text);
        }
    }
    if (plan.action == Action::eForward)
        return plan.handle || NativeGone(route, handle) ? reinterpret_cast<const NVSDK_NGX_Handle*>(plan.handle) : handle;

    CreateRecord evidence = plan.creation;
    evidence.parameters = reinterpret_cast<uintptr_t>(parameters);
    evidence.preset = plan.preset;
    if(keys!=evidence.keys)Log(L"DLSS live switch replays the tracked handle's original creation values; current shared parameters restored before Evaluate");
    NVSDK_NGX_Handle* created = nullptr;
    NVSDK_NGX_Result result = NVSDK_NGX_Result_FAIL_NotInitialized;
    bool confirmed = false;
    const CreateCall recreate = RecreateCall(create, plan.creation);
    const double began = Milliseconds();
    if (Callable(recreate) && release && recreate.command && parameters)
        result = CreateWithSelection(recreate, parameters, &created, evidence, &confirmed,&plan.creation,game);
    const double took = Milliseconds() - began;
    if (result == NVSDK_NGX_Result_Success && !confirmed)
    {
        ReleaseOurs(release, reinterpret_cast<uintptr_t>(created), L"cached override not confirmed");
        created = nullptr;
        result = NVSDK_NGX_Result_FAIL_NotInitialized;
    }
    const uintptr_t createdHandle = CreatedHandle(result, &created);
    evidence.handle = createdHandle;
    bool adopted = false;
    uintptr_t use = 0;
    {
        std::lock_guard lock(gMutex);
        use = gTracker.Recreated(route, game, plan.preset, createdHandle, NowMs(), adopted);
        Publish();
    }
    if (createdHandle && !adopted) ReleaseOurs(release, createdHandle, L"not adopted");
    else if (adopted) RestsOrGoes(plan.handle, NowMs());   // if it is one of those that stay
    LogCreate(evidence, result, plan.reshape ? (adopted ? L"made again for a new render size" : L"not made for the new render size")
        : adopted ? L"live preset switch" : L"live preset switch failed", took);
    return use || NativeGone(route, handle) ? reinterpret_cast<const NVSDK_NGX_Handle*>(use) : handle;
}

void Reshape(size_t route, const NVSDK_NGX_Handle* handle, uint32_t width, uint32_t height, int32_t quality) noexcept
{
    std::lock_guard lock(gMutex);
    gTracker.Reshape(route, reinterpret_cast<uintptr_t>(handle), {width, height, quality});
}

void Shared(size_t route, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters) noexcept
{
    std::lock_guard lock(gMutex);
    gTracker.Shared(route, reinterpret_cast<uintptr_t>(handle), reinterpret_cast<uintptr_t>(parameters));
}

bool Tracked(size_t route, const NVSDK_NGX_Handle* handle) noexcept
{
    if (!handle || !gTracked.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(gMutex);
    return gTracker.Tracked(route, reinterpret_cast<uintptr_t>(handle));
}

GameCall::GameCall(bool dlss) noexcept : counted_(dlss || tGameCalls != 0)
{
    if (counted_ && tGameCalls++ == 0) gNgx.lock_shared();
}
GameCall::~GameCall()
{
    if (counted_ && --tGameCalls == 0) gNgx.unlock_shared();
}

namespace
{
template <class T> void Drop(T*& object) noexcept
{
    if (object) object->Release();
    object = nullptr;
}

// A command list of the mod's own on the game's device. The commands of a Create (the network's data) run on it, and are
// finished before any frame uses the feature.
struct Recorder
{
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    uint64_t runs = 0;

    Recorder() = default;
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;
    ~Recorder()
    {
        Drop(list);
        Drop(allocator);
        Drop(fence);
        Drop(queue);
        Drop(device);
        if (event) CloseHandle(event);
    }
    bool Open(ID3D12Device* wanted, bool ahead) noexcept
    {
        device = wanted;
        device->AddRef();
        // A Create goes ahead of the game's own work: a tenth of a millisecond that a frame would otherwise hold up for its length.
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        desc.Priority = ahead ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return event && SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)))
            && SUCCEEDED(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator)))
            && SUCCEEDED(device->CreateCommandList(0, desc.Type, allocator, nullptr, IID_PPV_ARGS(&list)))
            && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    // False: not known to be finished. The feature must not be used, and neither it nor this may be released.
    bool Run() noexcept
    {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* const lists[]{list};
        queue->ExecuteCommandLists(1, lists);
        ++runs;
        if (FAILED(queue->Signal(fence, runs)) || FAILED(fence->SetEventOnCompletion(runs, event))) return false;
        return WaitForSingleObject(event, 10000) == WAIT_OBJECT_0 && fence->GetCompletedValue() == runs
            && SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator, nullptr));
    }
};

struct PrepareJob
{
    uintptr_t again = 0;      // router.2: the feature that gets this size in place of a Create
    uint64_t againMs = 0;
    size_t route = 0;
    PrepareCall call{};
    uintptr_t handle = 0;
    uint32_t width = 0, height = 0;
    int32_t quality = -1;
    PreparedFn done = nullptr;
    CreateRecord record{};
    uint64_t number = 0;
    ID3D12Device* device = nullptr;
};

// The mod's own parameter object, kept for the next Create: only the mod's thread uses it, one Create at a time.
NVSDK_NGX_Parameter* gOwnParameters = nullptr;

bool WriteCreate(const PrepareJob& job) noexcept
{
    if (!gOwnParameters && (NVSDK_NGX_FAILED(job.call.allocate(&gOwnParameters)) || !gOwnParameters)) return false;
    const auto values = CreateValues(job.record.keys);
    bool written = true;
    for (size_t i = 0; i != kCreateNames.size(); ++i)
        if (job.record.keys.present & (1u << i))
            written = SetValue(gOwnParameters, kCreateNames[i], values[i],
                job.record.keys.signedValues & (1u << i) ? Stored::eSigned : Stored::eUnsigned) && written;
    // DLSS gives its memory back with the last feature.
    return SetValue(gOwnParameters, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1, Stored::eSigned) && written;
}

void RunPrepare(PrepareJob& job) noexcept
{
    const double began = Milliseconds();
    double took = 0.0;
    NVSDK_NGX_Result result = NVSDK_NGX_Result_FAIL_NotInitialized;
    uintptr_t created = 0;
    // Kept for the next one: opening it took as long as many a Create.
    static Recorder *recorder = nullptr, *calm = nullptr;   // calm: for evaluations, some milliseconds of the GPU, which wait for the game's
    const auto openOne = [&](Recorder*& one, bool ahead) noexcept
    {
        if (one && one->device != job.device)
        {
            delete one;
            one = nullptr;
        }
        if (one || !job.device) return;
        one = new (std::nothrow) Recorder;
        if (one && !one->Open(job.device, ahead))
        {
            delete one;
            one = nullptr;
        }
    };
    openOne(recorder, true);
    const bool open = recorder != nullptr;
    const double opened = Milliseconds();
    double entered = opened;
#if defined(MFG_DLSS_SR_TESTING)
    const bool record = open || !job.device;   // the fake runtime needs no device
#else
    const bool record = open;
#endif
    ++tGameCalls;   // what NVIDIA's Create calls in here is inside this lock already
    bool lost = false;
    // Not before the GPU is done with it, some frames after the last one that was shown.
    while (job.again && NowMs() < job.againMs) Sleep(5);
    // router.2: those that are not used stay until there is one that is: NVIDIA's runtime would give it their pieces.
    std::array<uintptr_t, 5> others{};
    size_t otherCount = 0;
    const auto makeOne = [&]() noexcept
    {
        uintptr_t made = 0;
        while (record)
        {
            std::unique_lock alone(gNgx);
            entered = Milliseconds();
            if (WriteCreate(job))
            {
                CreateCall call{};
                call.d3d12 = job.call.create;
                call.command = open ? recorder->list : job.call.command;
                NVSDK_NGX_Handle* handle = nullptr;
                bool confirmed = false;
                const double start = Milliseconds();
                result = CreateWithSelection(call, gOwnParameters, &handle, job.record, &confirmed, &job.record, job.handle);
                took = Milliseconds() - start;
                made = CreatedHandle(result, &handle);
                if (made && !confirmed)
                {
                    ReleaseOurs(job.call.release, made, L"cached override not confirmed");
                    made = 0;
                    result = NVSDK_NGX_Result_FAIL_NotInitialized;
                }
            }
            // One that got pieces of a feature released before: another one that is made beside it has to ask for its own.
            if (!made || !job.call.evaluate || otherCount >= 3 || !dlss_memory::GotOthers(made)) break;
            others[otherCount++] = made;
            made = 0;
        }
        return made;
    };
    // It is to take over from the one there is: it needs some evaluations at its size first, of nothing. The game's own calls come in between.
    const auto warmUp = [&](uintptr_t network) noexcept
    {
        bool warm = network && job.call.evaluate && gOwnParameters && dlss_memory::Known(network);
        if (warm) openOne(calm, false);
        warm = warm && calm;
        for (uint32_t n = 0; warm && n != dlss_memory::kWarmUps; ++n)
        {
            {
                std::unique_lock alone(gNgx);
                warm = dlss_memory::WarmUp(calm->list, job.call.evaluate, network, gOwnParameters, job.width, job.height, job.record.keys.outWidth,
                    job.record.keys.outHeight, n);
            }
            if (calm->Run()) continue;
            calm = nullptr;   // the GPU may still have it, and the feature: neither is released
            lost = true;
            return false;
        }
        return warm;
    };
    if (job.again)
    {
        if (record && dlss_memory::Wake(job.again) && warmUp(job.again)) created = job.again;
        else
        {
            // It does not take this size, or its memory did not come back: another one is made, here and not in the game's frame.
            if (!lost) others[otherCount++] = job.again;
            job.again = 0;
        }
    }
    if (!created && !lost) created = makeOne();
    // first.1: it cannot take over, and neither would the next ones.
    if (created && !job.again && job.call.evaluate && job.record.kind == Kind::eRayReconstruction && !dlss_memory::Known(created)) dlss_memory::GiveUp();
    const double recorded = Milliseconds();
    if (open && !recorder->Run())
    {
        Log(L"DLSS made ahead: its commands did not finish, not used");
        created = 0;
        recorder = nullptr;   // the GPU may still have it
        lost = true;
    }
    if (created && !job.again) warmUp(created);   // without them it starts over
    if (lost) created = 0;
    else if (otherCount)
    {
        std::unique_lock alone(gNgx);
        for (size_t i = 0; i != otherCount; ++i) ReleaseOurs(job.call.release, others[i], L"another one was made in its place");
    }
    if (created) result = NVSDK_NGX_Result_Success;
    const double ran = Milliseconds();
    bool kept = false;
    {
        std::lock_guard lock(gMutex);
        kept = gTracker.Prepared(job.route, job.handle, job.number, job.record, created, NowMs());
        Publish();
    }
    if (created && !kept)
    {
        std::unique_lock alone(gNgx);
        ReleaseOurs(job.call.release, created, L"made ahead, not wanted any more");
    }
    --tGameCalls;
    job.record.handle = created;
    LogCreate(job.record, result, kept ? job.again ? L"got the next size on the mod's thread" : L"made ahead on the mod's thread" : L"not made ahead", took);
    if (kept)
    {
        wchar_t text[200]{};
        swprintf_s(text, L"DLSS made ahead: ready %.1f ms after the frame that asked for it (queue %.1f, DLSS free %.1f, made "
            L"%.1f, GPU %.1f)", ran - began, opened - began, entered - opened, recorded - entered, ran - recorded);
        Log(text);
    }
    gPreparing.store(false, std::memory_order_release);
    if (job.done)
        job.done(job.route, reinterpret_cast<const NVSDK_NGX_Handle*>(job.handle), job.width, job.height, job.quality, kept);
}

DWORD WINAPI PrepareThread(void* argument)
{
    auto* const job = static_cast<PrepareJob*>(argument);
    RunPrepare(*job);
    Drop(job->device);
    delete job;
    return 0;
}
}

bool Prepare(size_t route, const PrepareCall& call, const NVSDK_NGX_Handle* handle, uint32_t width, uint32_t height,
    int32_t quality, const NVSDK_NGX_Parameter* parameters, PreparedFn done) noexcept
{
    if (!call.create || !call.release || !call.allocate || !call.command || !handle || !parameters || !width || !height
        || gReplayDenied.load(std::memory_order_acquire) || gPreparing.exchange(true, std::memory_order_acq_rel)) return false;
    auto* const job = new (std::nothrow) PrepareJob{};
    const auto fail = [&]() noexcept
    {
        if (job) Drop(job->device);
        delete job;
        gPreparing.store(false, std::memory_order_release);
        return false;
    };
    if (!job) return fail();
    job->route = route;
    job->call = call;
    job->handle = reinterpret_cast<uintptr_t>(handle);
    job->width = width;
    job->height = height;
    job->quality = quality;
    job->done = done;
    job->device = CommandDevice(call.command);
#if !defined(MFG_DLSS_SR_TESTING)
    if (!job->device) return fail();
#endif
    Kind kind = Kind::eSuperResolution;
    {
        std::lock_guard lock(gMutex);
        if (!gTracker.Tracked(route, job->handle, &kind)) return fail();
    }
    const uint32_t selection = RequestedFor(kind);
    const bool fixed = gFixedByDriver[Index(kind)].load(std::memory_order_acquire) && !RuntimeOverrideAllowed(kind);
    {
        const bool handsOver = dlss_memory::HandsOver();
        std::lock_guard lock(gMutex);
        gTracker.TakeTurns(handsOver, gKeeps.load(std::memory_order_acquire));
        const bool named = gTracker.Preparing(route, job->handle, {width, height, quality}, selection, fixed, NowMs(),
            job->record, job->number, call.evaluate ? &job->again : nullptr, &job->againMs);
        Publish();
        if (!named) return fail();
    }
    const HANDLE thread = CreateThread(nullptr, 0, &PrepareThread, job, 0, nullptr);
    if (!thread)
    {
        {
            std::lock_guard lock(gMutex);
            gTracker.Prepared(route, job->handle, job->number, job->record, 0, NowMs());
        }
        if (job->again) ReleaseOurs(call.release, job->again, L"nothing could get it the next size");
        return fail();
    }
    CloseHandle(thread);
    return true;
}

bool KeysOf(size_t route, const NVSDK_NGX_Handle* handle, CreateKeys& keys) noexcept
{
    if (!handle || !Active()) return false;
    std::lock_guard lock(gMutex);
    return gTracker.KeysOf(route, reinterpret_cast<uintptr_t>(handle), keys);
}

void BeforeRelease(size_t route, ReleaseFn release, NVSDK_NGX_Handle* handle) noexcept
{
    if (!handle || !gTracked.load(std::memory_order_acquire)) return;
    NoteTaken(reinterpret_cast<uintptr_t>(handle), 0);
    std::array<uintptr_t, 16> ours{};
    size_t count = 0;
    {
        std::lock_guard lock(gMutex);
        count = gTracker.Releasing(route, reinterpret_cast<uintptr_t>(handle), ours);
        Publish();
    }
    for (size_t i = 0; i != count; ++i) ReleaseOurs(release, ours[i], L"game release");
}

void AfterRelease(size_t route, NVSDK_NGX_Handle* handle, NVSDK_NGX_Result result) noexcept
{
    if (!handle || !gTracked.load(std::memory_order_acquire)) return;
    std::lock_guard lock(gMutex);
    if (result == NVSDK_NGX_Result_Success && !gTracker.NativeGone(route, reinterpret_cast<uintptr_t>(handle))) dlss_memory::Released(reinterpret_cast<uintptr_t>(handle));
    gTracker.Released(route, reinterpret_cast<uintptr_t>(handle), result == NVSDK_NGX_Result_Success);
    Publish();
}

int32_t FilterDrsRead(uint32_t id, int32_t result, dlssg_preset::Setting* setting, bool writable,
    HMODULE caller) noexcept
{
    Kind kind{};
    if (!KindForDrsKey(id, kind)) return result;
    const uint64_t call = gDrsCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool provider = IsProvider(caller);
    if (!provider) gDrsNotProvider.fetch_add(1, std::memory_order_relaxed);
    else if (!setting || !writable) gDrsNotWritable.fetch_add(1, std::memory_order_relaxed);
    if (!provider || !setting || !writable)
    {
        if (call <= 8)
        {
            wchar_t text[192]{};
            swprintf_s(text, L"DLSS %ls DRS read left alone: call=%llu provider=%d writable=%d result=%d caller=%p",
                KindName(kind), static_cast<unsigned long long>(call), provider, writable, result,
                reinterpret_cast<void*>(caller));
            Log(text);
        }
        return result;
    }
    // Install at the provider's initialization read, before its first Create.
    // Discovery is kind-specific and pins the module; no heap address is kept.
    const auto eligible=gRuntimeEligibility.load(std::memory_order_acquire);
    const bool runtimeOverride = eligible && eligible() && gDrsHookReady.load(std::memory_order_acquire)
        && dlss_sr_override::Ensure(caller, kind);
    const uint32_t selection = RequestedFor(kind);
    uint32_t value = 0;
    const bool valued = DriverValue(id, result, *setting, value);
    int32_t answer = result;
    // A structurally supported runtime route preserves the NVIDIA app answer.
    // Its selector will ignore that cached value only during our own Creates,
    // so Game/driver works again immediately, including selected-at-start runs.
    // V1.8.1: only where the hook went in for an API whose Creates carry our hint (PrepareForDevice, PrepareForVulkan).
    // The scene feed also places it for a DirectX 11 game's NGX start (seat_dlssg.h PrepareModelOverride) without saying
    // so here: the driver's preset stands there.
    const bool suppressed = gDrsHookReady.load(std::memory_order_acquire) && !runtimeOverride
        && SuppressDrsRead(id, result, selection, answer);
    bool fixed = false;
    {
        std::lock_guard lock(gDrsMutex);
        DrsState& state = gDrs[Index(kind)];
        state.observed = true;
        ++state.reads;
        if (suppressed) ++state.suppressedReads;
        if (valued)
        {
            state.driverValueValid = true;
            state.driverValue = value;
        }
        state.suppressed = suppressed;
        fixed = FixedByDriver(state.observed, state.driverValueValid, state.driverValue, state.suppressed);
        gFixedByDriver[Index(kind)].store(fixed, std::memory_order_release);
    }
    wchar_t text[256]{};
    swprintf_s(text, L"DLSS %ls provider DRS preset read: result=%d driver=%ls selection=%ls answer=%ls fixedByDriver=%d runtimeOverride=%d",
        KindName(kind), result, valued ? PresetName(value) : L"none",
        selection ? PresetName(selection) : L"game/driver",
        suppressed ? L"not set (creation hints decide)" : L"driver's", fixed, runtimeOverride);
    Log(text);
    return answer;
}

Snapshot Read() noexcept
{
    Snapshot snapshot{};
    snapshot.requested = Requested();
    snapshot.requestedRr = RequestedRr();
    const uint64_t now = NowMs();
    {
        std::lock_guard lock(gMutex);
        snapshot.counters = gTracker.Read();
        snapshot.primary = gTracker.Primary(Kind::eSuperResolution);
        snapshot.rrPrimary = gTracker.Primary(Kind::eRayReconstruction);
        snapshot.running = gTracker.Running(Kind::eSuperResolution, now);
        snapshot.rayReconstructionRunning = gTracker.Running(Kind::eRayReconstruction, now);
    }
    {
        std::lock_guard lock(gDrsMutex);
        DrsView* views[]{&snapshot.sr, &snapshot.rr};
        for (size_t i = 0; i != 2; ++i)
        {
            const DrsState& state = gDrs[i];
            DrsView& view = *views[i];
            view.observed = state.observed;
            view.driverValueValid = state.driverValueValid;
            view.driverValue = state.driverValue;
            view.suppressed = state.suppressed;
            view.overrideCached = FixedByDriver(state.observed, state.driverValueValid, state.driverValue, state.suppressed);
            // A verified runtime selector ignores the cached driver value during our Creates.
            view.fixedByDriver = view.overrideCached
                && !RuntimeOverrideAllowed(i == 0 ? Kind::eSuperResolution : Kind::eRayReconstruction);
            view.reads = state.reads;
            view.suppressedReads = state.suppressedReads;
        }
    }
    snapshot.presetInUse = TakenBy(snapshot.primary.handle);
    snapshot.rrPresetInUse = TakenBy(snapshot.rrPrimary.handle);
    snapshot.detected = snapshot.counters.srCreates != 0;
    snapshot.rrDetected = snapshot.counters.rrCreates != 0;
    snapshot.drsNotProvider = gDrsNotProvider.load(std::memory_order_relaxed);
    snapshot.drsNotWritable = gDrsNotWritable.load(std::memory_order_relaxed);
    snapshot.createRetries = gCreateRetries.load(std::memory_order_relaxed);
    return snapshot;
}

#if defined(MFG_DLSS_SR_TESTING)
namespace testing
{
void SetClock(Clock clock) noexcept { gClock.store(clock, std::memory_order_release); }
void SetProviderCheck(ProviderCheck check) noexcept { gProviderCheck.store(check, std::memory_order_release); }
void Reset() noexcept
{
    gReplayDenied.store(false,std::memory_order_release);
    gOwnParameters = nullptr;
    gPurge = {};
    gMarks = {};
    gTrim = {};
    gKeeps.store(true);
    gIdle = {};
    gPurgeRelease.store(nullptr);
    gTestMarkReached.store(true);
    gDrsHookReady.store(false,std::memory_order_release);
    {
        std::lock_guard lock(gMutex);
        gTracker = {};
        Publish();
    }
    {
        std::lock_guard lock(gDrsMutex);
        for (auto& state : gDrs) state = {};
        for (auto& fixed : gFixedByDriver) fixed.store(false);
    }
    for (auto& selection : gSelections)
    {
        selection.value.store(kGameOrDriver);
        selection.initialized.store(false);
        selection.loader.store(nullptr);
    }
    gDrsCalls.store(0);
    gDrsNotProvider.store(0);
    gDrsNotWritable.store(0);
    gCreates.store(0);
    gCreateRetries.store(0);
}
}
#endif
}
