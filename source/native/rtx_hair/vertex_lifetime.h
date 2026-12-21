#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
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
        if (!fence || !completed || (fence_ && fence_ != fence)) uncertain_ = true;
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
    void MarkUncertain() noexcept { uncertain_ = true; }
    void Detach() noexcept { detached_ = true; Seal(); }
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

struct VertexMemory
{
    uint64_t active{}, retiring{}, peak{}, released{}, growths{}, evictions{};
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
