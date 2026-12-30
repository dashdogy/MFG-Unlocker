#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>
#include <algorithm>

// Per native command-list recording, shared by the vertex buffers it reads.
// Recording writers are serialized by the command-list tracker's lock. Only
// detach (successful reset or final release) and the last completed submission
// callback can publish a fence to the collector. No time-based GPU completion.
namespace rtx_hair
{
class VertexRecording
{
    using ReadFence = uint64_t (*)(void*) noexcept;
    void* fence_{}; // retained by the device's tracked queue for the process
    ReadFence completed_{};
    uint64_t value_{};
    uint32_t pending_{};
    bool detached_{}, uncertain_{};
    std::atomic<bool> sealed_{};
    mutable std::atomic<bool> completedOnce_{}, retained_{};
    // For OneQueue, from any thread: the queue's fence, whether that is unclear, and whether the recording is over.
    std::atomic<const void*> queue_{};
    std::atomic<bool> unclear_{}, over_{};
    void Seal() noexcept
    {
        if (!detached_ || pending_) return;
        if (uncertain_ || !value_ || !completed_ || !fence_) retained_.store(true, std::memory_order_release);
        else sealed_.store(true, std::memory_order_release);
    }
public:
    // A distinct fence per queue identifies the submitting owner. Never
    // combine two queues' values or trust a partially observed submission.
    void Submit(void* fence, ReadFence completed) noexcept
    {
        if (!fence || !completed || (fence_ && fence_ != fence))
        {
            uncertain_ = true;
            unclear_.store(true, std::memory_order_release);
        }
        else queue_.store(fence, std::memory_order_release);
        ++pending_;
        fence_ = fence;
        completed_ = completed;
    }
    void Finish(uint64_t value, bool signaled) noexcept
    {
        if (!pending_ || !signaled || !value || value == UINT64_MAX) uncertain_ = true;
        if (pending_) --pending_;
        if (value > value_) value_ = value;
        Seal();
    }
    void MarkUncertain() noexcept { uncertain_ = true; unclear_.store(true, std::memory_order_release); }
    void Detach() noexcept { detached_ = true; Seal(); over_.store(true, std::memory_order_release); }
    const void* Queue() const noexcept { return queue_.load(std::memory_order_acquire); }
    bool Unclear() const noexcept { return unclear_.load(std::memory_order_acquire); }
    bool Over() const noexcept { return over_.load(std::memory_order_acquire); }
    bool Retained() const noexcept { return retained_.load(std::memory_order_acquire); }
    bool Completed() const noexcept
    {
        if (completedOnce_.load(std::memory_order_relaxed)) return true;
        if (Retained() || !sealed_.load(std::memory_order_acquire)) return false;
        const auto done = completed_(fence_);
        if (done == UINT64_MAX) { retained_.store(true, std::memory_order_release); return false; }
        if (done < value_) return false;
        completedOnce_.store(true, std::memory_order_relaxed);
        return true;
    }
};
using VertexUse = std::shared_ptr<VertexRecording>;

class VertexUses
{
    std::vector<VertexUse> uses_;
    bool untracked_{};
public:
    void Record(const VertexUse& use)
    {
        if (!use) untracked_ = true; // an uninstrumented caller such as the standalone probe
        else if (!untracked_ && (uses_.empty() || uses_.back() != use)) uses_.push_back(use);
    }
    // The collector already checked the fences. A gap also empties the list, but never proves completion.
    bool Drained() const noexcept { return !untracked_ && uses_.empty(); }
    bool Drain()
    {
        // A gap prevents releasing the buffer. Do not accumulate tracking
        // records indefinitely for an allocation that must stay alive.
        for (const auto& use : uses_) if (use->Retained()) { untracked_ = true; break; }
        if (untracked_) { uses_.clear(); return false; }
        std::erase_if(uses_, [](const VertexUse& use) { return use->Completed(); });
        return uses_.empty();
    }
};

// hairshare.1: whether every hair build of one kind of command list goes to the same queue. The GPU works a queue off in order, so there one buffer
// can hold the converted vertices of one hair model after the other, with the barriers each build has anyway. On two queues they could overlap. Not
// taken for granted: some recordings have to be seen on their queue first, and the first one on another, or that cannot be told, ends it for good.
class OneQueue
{
    struct Seen { VertexUse use; bool counted{}; };
    std::vector<Seen> seen_; // recordings that are not over yet
    const void* queue_{};
    uint32_t count_{};
    bool refused_{};
    void Refuse() noexcept { refused_ = true; seen_.clear(); }
public:
    static constexpr uint32_t kRecordings = 30;
    static constexpr size_t kMostOpen = 256;
    void Record(const VertexUse& use)
    {
        if (refused_) return;
        if (!use) return Refuse(); // an uninstrumented caller
        for (const auto& seen : seen_) if (seen.use == use) return;
        if (seen_.size() >= kMostOpen) return Refuse();
        seen_.push_back({use});
    }
    void Look()
    {
        for (size_t i = 0; i < seen_.size();)
        {
            auto& seen = seen_[i];
            const bool over = seen.use->Over(); // before its queue is read: nothing comes after it
            const void* const queue = seen.use->Queue();
            if (seen.use->Unclear() || (queue && queue_ && queue != queue_)) return Refuse();
            if (queue && !seen.counted)
            {
                queue_ = queue;
                seen.counted = true;
                if (count_ < kRecordings) ++count_;
            }
            if (!over) { ++i; continue; }
            seen = std::move(seen_.back());
            seen_.pop_back();
        }
    }
    bool Proven() const noexcept { return !refused_ && count_ >= kRecordings; }
    bool Refused() const noexcept { return refused_; }
};

struct VertexMemory
{
    uint64_t active{}, retiring{}, peak{}, released{}, growths{}, evictions{}, merged{};
    void Allocate(uint64_t bytes) noexcept
    {
        active += bytes;
        if (active + retiring > peak) peak = active + retiring;
    }
    void Retire(uint64_t bytes, bool growth) noexcept
    {
        active -= bytes;
        retiring += bytes;
        if (growth) ++growths;
        else ++evictions;
    }
    // Not needed any more, because its hair model uses the shared one.
    void Merge(uint64_t bytes) noexcept
    {
        active -= bytes;
        retiring += bytes;
        ++merged;
    }
    void Release(uint64_t bytes) noexcept
    {
        retiring -= bytes;
        ++released;
    }
};
constexpr bool IdleVertices(uint64_t now, uint64_t lastUse) noexcept
{
    return now >= lastUse && now - lastUse > 5000;
}
}
