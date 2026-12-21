#pragma once
#include <atomic>
#include <cstdint>

namespace ampere_diagnostics
{
inline constexpr uint32_t kCreateSubmissionFailure = 172;
inline constexpr uint32_t kEvaluationSubmissionFailure = 173;
inline constexpr uint32_t kStartupAdmissionFailure = 174;
inline constexpr uint32_t kRuntimeDispatchFailure = 176;
inline constexpr uint32_t kStartupWrapperMissingFailure = 177;

// Only for a route already held off. Keep the first specific refusal ahead of a later generic
// startup failure (174) or a blocked Create (120). Missing capacity alone does not identify a missing plug-in.
enum class StartupNote { eOther, ePlugin, eCapacity, eProvider };
constexpr StartupNote ExplainStartup(uint32_t primary, uint32_t mask) noexcept
{
    if (primary == kStartupWrapperMissingFailure) return StartupNote::ePlugin;
    if (primary == 170) return StartupNote::eCapacity;
    if (mask & (0x01u | 0x02u | 0x10u | 0x20u | 0x80u)) return StartupNote::eOther;
    if (mask & 0x04u) return StartupNote::eProvider;
    return mask == 0x08u ? StartupNote::eCapacity : StartupNote::eOther;
}

// Issue 184. An untouched zero failure mask does not prove that a Streamline
// device setup ran. This observer never grants creation or infers capacity.
enum class Startup : uint32_t { eUnobserved, eInProgress, eRejected, eReady };
constexpr const char* StartupName(Startup state) noexcept
{
    switch (state)
    {
    case Startup::eUnobserved: return "never observed";
    case Startup::eInProgress: return "in progress";
    case Startup::eRejected: return "rejected";
    case Startup::eReady: return "ready";
    default: return "unknown";
    }
}
struct StartupStatus
{
    Startup state = Startup::eUnobserved;
    uint32_t mask = 0;
};

// Writers hold gCalls. Keep the last completed mask for the existing admission
// policy during repeat setup. Readers see the current phase and mask together.
class StartupObserver
{
    std::atomic<uint32_t> status_{0};
public:
    void Begin() noexcept { status_.store(static_cast<uint32_t>(Startup::eInProgress)); }
    void Finish(uint32_t mask) noexcept
    {
        status_.store((mask << 8) | static_cast<uint32_t>(mask ? Startup::eRejected : Startup::eReady));
    }
    StartupStatus Read() const noexcept
    {
        const auto value = status_.load();
        return {static_cast<Startup>(value & 0xffu), value >> 8};
    }
};

enum class CreateBlock : uint32_t
{
    eNone, eNoOutput, eNoCommand, eInCreate, eInEvaluate, eInRelease,
    eAttemptActive, eStartup, eFatal, eNoSlot
};
constexpr CreateBlock CheckCreate(bool output, bool command, bool creating, bool evaluating,
    bool releasing, bool attemptActive, bool complete, bool fatal) noexcept
{
    if (!output) return CreateBlock::eNoOutput;
    if (!command) return CreateBlock::eNoCommand;
    if (creating) return CreateBlock::eInCreate;
    if (evaluating) return CreateBlock::eInEvaluate;
    if (releasing) return CreateBlock::eInRelease;
    if (attemptActive) return CreateBlock::eAttemptActive;
    if (!complete) return CreateBlock::eStartup;
    return fatal ? CreateBlock::eFatal : CreateBlock::eNone;
}
constexpr const char* BlockName(CreateBlock why) noexcept
{
    switch (why)
    {
    case CreateBlock::eNoOutput: return "missing output pointer";
    case CreateBlock::eNoCommand: return "missing command";
    case CreateBlock::eInCreate: return "recursive Create";
    case CreateBlock::eInEvaluate: return "inside Evaluate";
    case CreateBlock::eInRelease: return "inside Release";
    case CreateBlock::eAttemptActive: return "create attempt already active";
    case CreateBlock::eStartup: return "startup incomplete";
    case CreateBlock::eFatal: return "fatal boundary";
    case CreateBlock::eNoSlot: return "no free create slot";
    default: return "none";
    }
}
struct CreateRefusal
{
    CreateBlock reason = CreateBlock::eNone;
    uint32_t api = 0; // ampere_backend::GraphicsApi
    StartupStatus startup{};
    const char* ApiName() const noexcept { return api == 2 ? "Vulkan" : api == 1 ? "D3D12" : "none"; }
};

// One immutable record per session. A later successful setup or a busy slot
// on another thread must not rewrite the original failure's context.
class FirstCreateRefusal
{
    std::atomic<uint64_t> first_{0};
public:
    bool Record(CreateRefusal event) noexcept
    {
        if (event.reason == CreateBlock::eNone) return false;
        uint64_t empty = 0;
        return first_.compare_exchange_strong(empty, static_cast<uint32_t>(event.reason)
            | (uint64_t{event.api} << 8) | (static_cast<uint64_t>(event.startup.state) << 16)
            | (uint64_t{event.startup.mask} << 32));
    }
    CreateRefusal Read() const noexcept
    {
        const auto value = first_.load();
        return {static_cast<CreateBlock>(value & 0xffu), static_cast<uint32_t>((value >> 8) & 0xffu),
            {static_cast<Startup>((value >> 16) & 0xffu), static_cast<uint32_t>(value >> 32)}};
    }
};

enum class Preparation : uint32_t
{
    ePending, eEligibility, eVersion, eProfile, eImage, eDescriptorTable,
    eModuleLifetime, eKernelDescriptor, ePtxIdentity, ePtxTransform,
    eNativeCache, eDescriptorClone, ePublication, eRevalidation, eReady,
    eCudaValidation, eFontProgram
};
constexpr const char* PreparationName(uint32_t stage) noexcept
{
    switch (static_cast<Preparation>(stage))
    {
    case Preparation::ePending: return "pending";
    case Preparation::eEligibility: return "provider eligibility";
    case Preparation::eVersion: return "embedded version";
    case Preparation::eProfile: return "temporal profile";
    case Preparation::eImage: return "provider PE image";
    case Preparation::eDescriptorTable: return "kernel descriptor table";
    case Preparation::eModuleLifetime: return "provider module lifetime";
    case Preparation::eKernelDescriptor: return "kernel descriptor ownership";
    case Preparation::ePtxIdentity: return "PTX identity";
    case Preparation::ePtxTransform: return "PTX transform";
    case Preparation::eNativeCache: return "native cache";
    case Preparation::eDescriptorClone: return "descriptor clone";
    case Preparation::ePublication: return "kernel publication";
    case Preparation::eRevalidation: return "publication revalidation";
    case Preparation::eReady: return "program prepared";
    case Preparation::eCudaValidation: return "CUDA program loadability";
    case Preparation::eFontProgram: return "auxiliary font program";
    default: return "unknown";
    }
}

struct Failure
{
    uint32_t code = 0;
    uint32_t ngxResult = 0;
};

// Keep each code and its NGX result in one publication. Later guard refusals
// must not replace the operation which originally failed. Recovery clears the
// active failure, while the first failure remains available for this run.
class Failures
{
    std::atomic<uint64_t> first_{0}, primary_{0}, last_{0};
    static constexpr Failure Decode(uint64_t value) noexcept
    { return {static_cast<uint32_t>(value), static_cast<uint32_t>(value >> 32)}; }
public:
    void Record(uint32_t code, uint32_t ngxResult = 0) noexcept
    {
        if (!code) return;
        const uint64_t value = (uint64_t{ngxResult} << 32) | code;
        uint64_t empty = 0;
        first_.compare_exchange_strong(empty, value, std::memory_order_acq_rel);
        empty = 0;
        primary_.compare_exchange_strong(empty, value, std::memory_order_acq_rel);
        last_.store(value, std::memory_order_release);
    }
    void Recover() noexcept
    {
        primary_.store(0, std::memory_order_release);
        last_.store(0, std::memory_order_release);
    }
    Failure First() const noexcept { return Decode(first_.load(std::memory_order_acquire)); }
    Failure Primary() const noexcept { return Decode(primary_.load(std::memory_order_acquire)); }
    Failure Last() const noexcept { return Decode(last_.load(std::memory_order_acquire)); }
};

struct Snapshot
{
    Failure first{}, primary{}, last{};
    uint64_t createAttempts = 0;
    uint64_t createBlockedBeforeProvider = 0;
    uint64_t evaluateAttempts = 0;
    uint64_t candidateVersion = 0;
    uint32_t preparationStage = 0;
    uint32_t startupFailureMask = 0;
    Startup startup = Startup::eUnobserved;
    CreateRefusal firstCreateRefusal{};
};

constexpr const char* FailureName(uint32_t code) noexcept
{
    switch (code)
    {
    case 0: return "none";
    case 3: return "provider version is not eligible";
    case 4: return "provider kernel layout could not be validated";
    case 5: return "provider PTX identity could not be validated";
    case 6: return "provider PTX transform failed";
    case 10: return "kernel publication failed";
    case 11: return "published provider changed; restart required";
    case 13: return "native kernel program unavailable";
    case 14: return "CUDA rejected the kernel program before publication";
    case 15: return "early provider load or initialization proof unavailable";
    case 16: return "auxiliary font identity or Ampere transform unavailable";
    case 120: return "Create rejected at admission";
    case 131: return "evaluation inputs or feature lifetime rejected";
    case 140: return "FG preset call site could not be validated";
    case 141: return "FG preset reader layout could not be validated";
    case 142: return "FG preset hook installation failed";
    case 151: return "provider preparation failed";
    case 152: return "NGX runtime layout could not be validated";
    case 153: return "NVIDIA NGX entry points are already hooked by another mod";
    case 155: return "early Streamline initialization was not intercepted";
    case 156: return "another RTX 30/40 frame generation mod is loaded";
    case 157: return "DLSS-G provider could not be declared for RTX 30 (GPU check or provider identity)";
    case 170: return "early wrapper allocation could not be established";
    case 171: return "wrapper buffer ownership could not be established";
    case kCreateSubmissionFailure: return "NGX Create failed";
    case kEvaluationSubmissionFailure: return "NGX evaluation failed";
    case kStartupAdmissionFailure: return "Streamline startup did not establish MFG admission";
    case kRuntimeDispatchFailure: return "NGX runtime dispatch target changed or is invalid";
    case kStartupWrapperMissingFailure: return "no Streamline DLSS-G plug-in at device setup (unloaded during slInit or never loaded)";
    default: return "compatibility or ownership check failed";
    }
}
}
