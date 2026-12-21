#pragma once
#include <cstdint>
#include <string>

// Passive readback of OptiScaler's own XeFG contexts. No SDK calls, no
// inference from the model, the port or queue traffic. The SDK's count is
// evidence about this context only, never proof of final displayed frames.
namespace xess_host
{
enum class Operation { eOther, eEnable, ePresentId, eStatus };
enum class Phase : uint32_t
{
    eUnknown, eInitializing, eIdle, eDisabled, eEnabled, eActive, eNoFrames,
    eStale, eFailed, eUncertain, eAmbiguous
};
constexpr uint64_t kFreshMs = 2000;
constexpr const char* Description(Phase phase) noexcept
{
    switch (phase) {
    case Phase::eInitializing: return "OptiScaler is initializing XeFG.";
    case Phase::eIdle: return "OptiScaler initialized XeFG. Waiting for an enable request.";
    case Phase::eDisabled: return "OptiScaler disabled XeFG.";
    case Phase::eEnabled: return "XeFG is enabled. Waiting for a fresh host presentation status.";
    case Phase::eActive: return "The XeFG host reports generated frames.";
    case Phase::eNoFrames: return "The XeFG host reports no generated frames.";
    case Phase::eStale: return "The last XeFG host presentation status is stale.";
    case Phase::eFailed: return "The XeFG host call or frame generation failed.";
    case Phase::eUncertain: return "XeFG host destruction is unconfirmed.";
    case Phase::eAmbiguous: return "More than one XeFG host context could own the output.";
    default: return "XeFG host activity is unknown.";
    }
}

struct Ticket
{
    uint64_t generation{}, epoch{}, control{}, sequence{}, idRevision{};
    Operation op{};
};
struct Sample
{
    bool available{}, providerEnabled{};
    uint32_t frames{};
    int32_t fgResult{};
};
struct Activity
{
    uint64_t generation{}, epoch{}, sampleTick{};
    Phase phase{};
    bool enabled{}, hasId{};
    uint32_t presentId{};
    int32_t result{};
    Sample last{};
    const char* failure = ""; // static operation name
    Phase At(uint64_t now) const noexcept
    {
        if ((phase == Phase::eActive || phase == Phase::eNoFrames)
            && (!sampleTick || now < sampleTick || now - sampleTick > kFreshMs)) return Phase::eStale;
        return phase;
    }
};

// All writers hold fgMutex. A ticket is taken before entering the original
// and checked again on return, including both lifetimes of a reused handle.
class Monitor
{
    Activity value_{};
    bool initialized_{}, retiring_{};
    uint64_t control_{}, nextId_{}, acceptedId_{}, nextStatus_{}, idTick_{};
    void ClearSamples() noexcept
    {
        value_.last = {};
        value_.sampleTick = idTick_ = 0;
        value_.hasId = false;
        value_.presentId = 0;
    }
    void Fail(const char* why, int32_t result) noexcept
    {
        value_.phase = Phase::eFailed;
        value_.result = result;
        value_.failure = why;
    }
public:
    const Activity& Read() const noexcept { return value_; }
    bool Matches(uint64_t generation, uint64_t epoch) const noexcept
    {
        return generation && epoch && value_.generation == generation && value_.epoch == epoch;
    }
    uint64_t BeginInit(uint64_t generation) noexcept
    {
        if (retiring_) return 0;
        const auto epoch = value_.epoch + 1;
        value_ = {generation, epoch, 0, Phase::eInitializing};
        initialized_ = false;
        idTick_ = 0;
        return epoch;
    }
    bool FinishInit(uint64_t generation, uint64_t epoch, int32_t result) noexcept
    {
        if (!epoch || !Matches(generation, epoch) || value_.phase != Phase::eInitializing) return false;
        initialized_ = result == 0;
        if (initialized_) value_.phase = Phase::eIdle;
        else Fail("init", result);
        return true;
    }
    void Retire(uint64_t generation) noexcept
    {
        const auto epoch = value_.epoch + 1;
        value_ = {generation, epoch, 0, Phase::eUncertain};
        retiring_ = true;
        initialized_ = false;
        value_.failure = "destroy_pending";
    }
    void DestroyFailed(int32_t result) noexcept
    {
        value_.result = result;
        value_.failure = "destroy";
    }
    Ticket Begin(Operation op, uint32_t argument) noexcept
    {
        if (!initialized_ || (op != Operation::eEnable && !value_.enabled)) return {};
        uint64_t sequence{};
        if (op == Operation::eEnable) {
            ++control_;
            if (!argument || !value_.enabled) {
                ClearSamples();
                value_.enabled = false;
                value_.phase = Phase::eIdle;
            }
        }
        else if (op == Operation::ePresentId) sequence = ++nextId_;
        else if (op == Operation::eStatus) sequence = ++nextStatus_;
        return {value_.generation, value_.epoch, control_, sequence, nextId_, op};
    }
    bool Complete(Ticket call, uint32_t argument, int32_t result, Sample sample, uint64_t now) noexcept
    {
        if (!initialized_ || !Matches(call.generation, call.epoch) || control_ != call.control) return false;
        if (call.op == Operation::eEnable) {
            if (result) {
                value_.enabled = false;
                ClearSamples();
                Fail("enable", result);
            } else if (!argument || !value_.enabled) {
                value_.enabled = argument != 0;
                value_.phase = argument ? Phase::eEnabled : Phase::eDisabled;
                value_.result = 0;
                value_.failure = "";
            }
            return true;
        }
        if (!value_.enabled) return false;
        if (call.op == Operation::ePresentId) {
            if (call.sequence != nextId_) return false;
            if (result) {
                ClearSamples();
                Fail("present_id", result);
            } else {
                if (!value_.hasId || value_.presentId != argument) idTick_ = now;
                acceptedId_ = call.sequence;
                value_.presentId = argument;
                value_.hasId = true;
            }
            return true;
        }
        if (call.op != Operation::eStatus || call.sequence != nextStatus_ || call.idRevision != nextId_) return false;
        if (result || !sample.available) {
            value_.last = {};
            value_.sampleTick = 0;
            Fail(result ? "status" : "missing_status", result);
            return true;
        }
        if (!value_.hasId || acceptedId_ != call.idRevision) return false;
        value_.last = sample;
        value_.sampleTick = idTick_; // polling the same ID cannot renew activity
        value_.failure = "";
        value_.result = 0;
        if (sample.fgResult < 0) Fail("frame_generation", sample.fgResult);
        else if (sample.frames > 6) Fail("frame_count", 0);
        else if (sample.fgResult != 0) value_.phase = Phase::eEnabled;
        else value_.phase = sample.providerEnabled && sample.frames > 1 ? Phase::eActive : Phase::eNoFrames;
        return true;
    }
};

inline std::string StatusFields(const Activity& host, Phase phase)
{
    return ",\"xessHostState\":" + std::to_string(static_cast<uint32_t>(phase))
        + ",\"xessHostGeneration\":" + std::to_string(host.generation)
        + ",\"xessHostInit\":" + std::to_string(host.epoch)
        + ",\"xessHostEnabled\":" + (host.enabled ? "true" : "false")
        + ",\"xessHostPresentIdKnown\":" + (host.hasId ? "true" : "false")
        + ",\"xessHostPresentId\":" + std::to_string(host.presentId)
        + ",\"xessHostSampleTick\":" + std::to_string(host.sampleTick)
        + ",\"xessHostLastFrames\":" + std::to_string(host.last.frames)
        + ",\"xessHostStatusKnown\":" + (host.last.available ? "true" : "false")
        + ",\"xessHostProviderEnabled\":" + (host.last.providerEnabled ? "true" : "false")
        + ",\"xessHostFrameGenResult\":" + std::to_string(host.last.fgResult)
        + ",\"xessHostResult\":" + std::to_string(host.result)
        + ",\"xessHostFailure\":\"" + host.failure + "\"";
}

// A probe which was never initialized owns no output. Multiple possible
// owners have no safe aggregate, even if only one recently submitted.
inline void AddCandidate(Activity& selected, const Activity& candidate) noexcept
{
    if (!candidate.generation) return;
    if (selected.generation || selected.phase == Phase::eAmbiguous)
        selected = {0, 0, 0, Phase::eAmbiguous};
    else selected = candidate;
}
}
