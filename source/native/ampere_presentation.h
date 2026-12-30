#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace ampere_flip_metering
{
// Identity only. DXGI owns the referenced queue/device for the registered
// session. No untyped argument to SetFlipConfig is ever dereferenced.
struct Presenter
{
    uint64_t chain{}, luid{};
    uintptr_t queue{}, applicationQueue{}, device{};
};
struct Feature
{
    uintptr_t device{}, wrapper{}, handle{}, runtime{}, swapchain{};
    uint64_t luid{}, wrapperGeneration{}, lifetime{}, generation{}, publication{}, attempt{};
    bool operator==(const Feature&) const = default;
    bool Valid() const noexcept
    {
        return device && wrapper && handle && runtime && swapchain && luid && wrapperGeneration && lifetime
            && generation && publication && attempt;
    }
};
struct Delivery
{
    uint64_t generation{}, chain{}, lifetime{}, wrapperGeneration{}, luid{}, frame{}, submitted{}, completed{}, completedFrame{};
    uint64_t forwarded{}, succeeded{}, occluded{}, failed{}, other{}, mismatches{}, refusedRepeats{};
    uint64_t stateFrame{}, stateAtSuccess{}, stateCalls{}, unmatched{}, disjoint{};
    int index{}, count{};
    int32_t lastResult{}, stateResult{};
    uint32_t stateFrames{}, statsPresentCount{};
    bool stateMatched{}, statsValid{};
};
struct Config
{
    uint64_t generation{}, serial{};
};
struct Evaluation
{
    uint64_t generation{}, serial{};
    bool reuse{}, occluded{};
};
struct Present
{
    uint64_t generation{}, serial{}, submission{};
};
enum class Outcome { Success, Occluded, Failure, Other };
// Whether the current feature has the one presenter its outputs are ordered against, or why not.
enum class Binding { NoFeature, FgOff, Overflow, NoPresenter, OtherDevice, Ambiguous, Matched };
inline const char* BindingName(Binding value) noexcept
{
    switch (value)
    {
    case Binding::NoFeature: return "no-feature";
    case Binding::FgOff: return "fg-off";
    case Binding::Overflow: return "too-many-presenters";
    case Binding::NoPresenter: return "no-presenter";
    case Binding::OtherDevice: return "other-device";
    case Binding::Ambiguous: return "ambiguous";
    case Binding::Matched: return "matched";
    }
    return "-";
}
// nopresenter.1: a batch that shares an output where the mod has no output layer at all, so there is no Present to order it
// against: OptiScaler makes DLSS-G's chain through a Streamline of its own, whose DXGI the mod does not wrap. V1.8.0 refused
// every such batch, and RTX 20 and 30 cards fell back to 2x five intervals into any higher mode (Cyberpunk 2077 on an RTX
// 2080, 22 Dec 2026). V1.7.3's rule stands there: the last SetFlipConfig the driver accepted asked for metering, which the
// wrapper does only while it presents each generated frame before the next one is written. A layer that is there and does
// not match (another device, two of them) proves nothing and admits nothing.
constexpr bool AdmitsUnobserved(Binding binding, bool metered) noexcept
{
    return binding == Binding::NoPresenter && metered;
}
struct StateQuery
{
    uint64_t generation{}, submission{}, forwarded{}, successes{};
    bool betweenPresents{};
};

// Short bookkeeping sections only. Never hold this lock over a driver,
// Streamline, NGX, COM or logging call. All tickets die with their generation.
class Presentation
{
    std::mutex mutex;
    std::array<Presenter, 64> sessions{}; // overlay_dx12's session bound
    std::atomic<uint64_t> selected{};
    Feature feature{};
    Presenter owner{};
    Delivery data{};
    uint64_t generation{}, serial{}, configuring{}, activePresent{}, statsTicket{}, completedAt{};
    uint32_t configs{}, presents{};
    bool metered{}, awaiting{}, ordered{}, occluded{}, enabled{true}, overflow{};
    Binding binding = Binding::NoFeature;

    void Rebind() noexcept
    {
        selected.store(0, std::memory_order_release);
        owner = {};
        configuring = activePresent = statsTicket = 0;
        configs = presents = 0;
        completedAt = 0;
        metered = awaiting = ordered = occluded = false;
        data = {};
        binding = overflow ? Binding::Overflow : !enabled ? Binding::FgOff
            : !feature.Valid() ? Binding::NoFeature : Binding::NoPresenter;
        if (binding != Binding::NoPresenter) return;
        for (const auto& entry : sessions)
        {
            if (!entry.chain) continue;
            if (entry.device != feature.device || entry.luid != feature.luid)
            {
                binding = Binding::OtherDevice;
                continue;
            }
            // Without a unique presenter there is no supported attribution.
            if (owner.chain) { owner = {}; binding = Binding::Ambiguous; return; }
            owner = entry;
        }
        if (!owner.chain) return;
        binding = Binding::Matched;
        data.generation = ++generation;
        data.chain = owner.chain;
        data.lifetime = feature.lifetime;
        data.wrapperGeneration = feature.wrapperGeneration;
        data.luid = feature.luid;
        selected.store(owner.chain, std::memory_order_release);
    }
public:
    void Register(Presenter entry) noexcept
    {
        if (!entry.chain || !entry.luid || !entry.queue || !entry.device) return;
        std::lock_guard lock(mutex);
        for (auto& slot : sessions)
        {
            if (slot.chain) continue;
            slot = entry;
            // A presenter on another device also ends the no-presenter fallback.
            if (feature.device == entry.device || binding == Binding::NoPresenter) Rebind();
            return;
        }
        // Do not make an ambiguous presentation look unique on overflow.
        overflow = true;
        Rebind();
    }
    void Retire(uint64_t chain) noexcept
    {
        if (!chain) return;
        std::lock_guard lock(mutex);
        for (auto& slot : sessions)
        {
            if (slot.chain != chain) continue;
            const bool relevant = feature.device == slot.device;
            slot = {};
            if (relevant || binding == Binding::OtherDevice) Rebind();
            return;
        }
    }
    void Bind(Feature value) noexcept
    {
        std::lock_guard lock(mutex);
        feature = value;
        Rebind();
    }
    void Enable(bool on) noexcept
    {
        std::lock_guard lock(mutex);
        if (enabled == on) return;
        enabled = on;
        Rebind();
    }
    Config BeginConfig(uintptr_t queue, uintptr_t wrapper) noexcept
    {
        if (!selected.load(std::memory_order_acquire)) return {};
        std::lock_guard lock(mutex);
        if (!owner.chain) return {};
        metered = ordered = occluded = false;
        const auto id = ++serial;
        ++configs;
        if (!queue || (queue != owner.queue && queue != owner.applicationQueue)
            || wrapper != feature.wrapper || configs != 1 || presents)
        {
            configuring = 0;
            ++data.mismatches;
        }
        else configuring = id;
        return {data.generation, id};
    }
    void EndConfig(Config ticket, bool accepted) noexcept
    {
        if (!ticket.generation) return;
        std::lock_guard lock(mutex);
        if (data.generation != ticket.generation) return;
        if (configs) --configs;
        metered = configuring == ticket.serial && accepted && !configs && !presents;
        configuring = 0;
    }
    Evaluation BeginEvaluation(const Feature& key, uint64_t frame, int count, int index, bool repeat) noexcept
    {
        if (!selected.load(std::memory_order_acquire)) return {};
        std::lock_guard lock(mutex);
        if (!owner.chain) return {};
        if (feature != key)
        {
            ++data.mismatches;
            metered = ordered = awaiting = occluded = false;
            return {};
        }
        const bool next = !presents && !configs
            && data.frame == frame && data.count == count && data.index + 1 == index;
        const bool sequential = next && metered && ordered;
        const bool interrupted = next && occluded;
        if (repeat && !sequential) ++data.refusedRepeats;
        if ((index > 1 && !sequential) || awaiting || presents || configs) metered = false;
        ordered = awaiting = occluded = false; // a return explains at most one subsequent index
        return {data.generation, ++serial, repeat && sequential, repeat && interrupted};
    }
    bool StillCurrent(Evaluation ticket) noexcept
    {
        std::lock_guard lock(mutex);
        return ticket.reuse && ticket.generation == data.generation && serial == ticket.serial
            && !presents && !configs && metered;
    }
    void Submitted(Evaluation ticket, uint64_t frame, int count, int index) noexcept
    {
        if (!ticket.generation) return;
        std::lock_guard lock(mutex);
        if (data.generation != ticket.generation) return;
        data.frame = frame;
        data.count = count;
        data.index = index;
        ++data.submitted;
        awaiting = index < count;
        if (!awaiting)
        {
            ++data.completed;
            data.completedFrame = frame;
            completedAt = data.succeeded;
            metered = false;
        }
    }
    Present Forward(uint64_t chain) noexcept
    {
        if (!chain || chain != selected.load(std::memory_order_acquire)) return {};
        std::lock_guard lock(mutex);
        if (chain != owner.chain) return {};
        ++data.forwarded;
        statsTicket = 0;
        occluded = false;
        if (presents++ || configs || ordered)
        {
            ++data.mismatches;
            ordered = metered = false;
            configuring = 0;
        }
        const auto id = ++serial;
        activePresent = presents == 1 ? id : 0;
        return {data.generation, id, data.submitted};
    }
    void Returned(Present ticket, Outcome result, int32_t status) noexcept
    {
        if (!ticket.generation) return;
        std::lock_guard lock(mutex);
        if (ticket.generation != data.generation) return;
        data.lastResult = status;
        data.statsValid = false;
        switch (result)
        {
        case Outcome::Success: ++data.succeeded; break;
        case Outcome::Occluded: ++data.occluded; break;
        case Outcome::Failure: ++data.failed; break;
        case Outcome::Other: ++data.other; break;
        }
        const bool exact = activePresent == ticket.serial && presents == 1 && data.submitted == ticket.submission;
        if (presents) --presents;
        activePresent = 0;
        if (!exact || result != Outcome::Success)
        {
            // An occluded metered Present can explain a missing return during Alt-Tab (#281).
            // It never authorizes reuse, even if the window becomes visible immediately.
            occluded = exact && result == Outcome::Occluded && metered && awaiting;
            metered = ordered = awaiting = false;
            return;
        }
        statsTicket = ticket.serial;
        ordered = metered && awaiting;
        if (!awaiting) metered = false;
        awaiting = false;
    }
    void Statistics(Present ticket, bool valid, bool disjoint, uint32_t presentCount) noexcept
    {
        if (!ticket.generation) return;
        std::lock_guard lock(mutex);
        if (ticket.generation != data.generation || statsTicket != ticket.serial) return;
        statsTicket = 0;
        if (disjoint) ++data.disjoint;
        data.statsValid = valid && !disjoint;
        data.statsPresentCount = data.statsValid ? presentCount : 0;
    }
    StateQuery Query() noexcept
    {
        if (!selected.load(std::memory_order_acquire)) return {};
        std::lock_guard lock(mutex);
        return {data.generation, data.submitted, data.forwarded, data.succeeded, !presents};
    }
    void State(StateQuery ticket, int32_t result, bool available, uint32_t frames) noexcept
    {
        if (!ticket.generation) return;
        std::lock_guard lock(mutex);
        if (ticket.generation != data.generation) return;
        ++data.stateCalls;
        data.stateResult = result;
        data.stateFrames = available ? frames : 0;
        data.stateMatched = available && ticket.betweenPresents && data.completed && data.index == data.count && !presents
            && data.succeeded > completedAt
            && ticket.submission == data.submitted && ticket.forwarded == data.forwarded
            && ticket.successes == data.succeeded;
        if (!data.stateMatched) ++data.unmatched;
        data.stateFrame = data.stateMatched ? data.completedFrame : 0;
        data.stateAtSuccess = data.stateMatched ? ticket.successes : 0;
    }
    Delivery Read() noexcept
    {
        std::lock_guard lock(mutex);
        return data;
    }
    Binding Bound() noexcept
    {
        std::lock_guard lock(mutex);
        return binding;
    }
};
inline Presentation gPresentation;
}
