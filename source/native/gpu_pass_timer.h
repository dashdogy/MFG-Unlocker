#pragma once
// dlssquality.9: how long the GPU takes for the game's DLSS and frame generation calls. A pair of timestamps on the game's
// own command list around each call, read back when they are there. D3D12. Off until Enable.
#include <Windows.h>
#include <d3d12.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace gpu_pass_timer
{
enum class Pass : uint32_t { eDlss, eGeneration };
struct Totals
{
    std::array<double, 2> ms{};       // by Pass
    std::array<uint32_t, 2> calls{};
};

class Timer
{
public:
    static constexpr uint32_t kSlots = 128, kNone = UINT32_MAX;

    void Enable(bool on) noexcept { enabled_.store(on, std::memory_order_release); }

    // Before the call, on its thread. kNone: not timed.
    uint32_t Begin(ID3D12GraphicsCommandList* command, Pass pass) noexcept
    {
        if (!command || !enabled_.load(std::memory_order_acquire)) return kNone;
        ID3D12Device* device = nullptr;
        if (FAILED(command->GetDevice(IID_PPV_ARGS(&device))) || !device) return kNone;
        std::lock_guard lock(mutex_);
        const bool same = device == device_;
        if (!device_) device_ = device;   // Take opens the queries, off the game's threads
        else device->Release();
        if (!same || !values_) return kNone;
        Collect();
        Slot& slot = slots_[next_ % kSlots];
        const uint64_t now = GetTickCount64();
        if (slot.busy && now - slot.tick < 2000) return kNone;   // later: its command list never ran
        const uint32_t index = next_++ % kSlots;
        slot = {pass, true, false, values_[index * 2], values_[index * 2 + 1], now};
        command->EndQuery(queries_, D3D12_QUERY_TYPE_TIMESTAMP, index * 2);
        return index;
    }
    void End(ID3D12GraphicsCommandList* command, uint32_t index) noexcept
    {
        if (index >= kSlots) return;
        std::lock_guard lock(mutex_);
        command->EndQuery(queries_, D3D12_QUERY_TYPE_TIMESTAMP, index * 2 + 1);
        command->ResolveQueryData(queries_, D3D12_QUERY_TYPE_TIMESTAMP, index * 2, 2, readback_, UINT64(index) * 16);
        slots_[index].closed = true;
    }
    // What finished since the last call. From the mod's worker.
    Totals Take() noexcept
    {
        std::lock_guard lock(mutex_);
        if (device_ && !tried_) Open();
        if (values_) Collect();
        const Totals totals = totals_;
        totals_ = {};
        return totals;
    }

private:
    struct Slot
    {
        Pass pass = Pass::eDlss;
        bool busy = false, closed = false;
        uint64_t oldBegin = 0, oldEnd = 0, tick = 0;
    };

    void Open() noexcept
    {
        tried_ = true;
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ID3D12CommandQueue* queue = nullptr;
        if (FAILED(device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) || !queue) return;
        const HRESULT timed = queue->GetTimestampFrequency(&frequency_);
        queue->Release();
        D3D12_QUERY_HEAP_DESC queryDesc{};
        queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        queryDesc.Count = kSlots * 2;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = UINT64(kSlots) * 16;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* mapped = nullptr;
        if (FAILED(timed) || !frequency_ || FAILED(device_->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queries_)))
            || FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&readback_)))
            || FAILED(readback_->Map(0, nullptr, &mapped))) return;
        values_ = static_cast<const volatile uint64_t*>(mapped);
    }
    // Under mutex_. A slot is there when both of its values are new.
    void Collect() noexcept
    {
        for (uint32_t i = 0; i != kSlots; ++i)
        {
            Slot& slot = slots_[i];
            if (!slot.busy || !slot.closed) continue;
            const uint64_t begin = values_[i * 2], end = values_[i * 2 + 1];
            if (begin == slot.oldBegin || end == slot.oldEnd || end < begin) continue;
            const size_t pass = static_cast<size_t>(slot.pass);
            totals_.ms[pass] += static_cast<double>(end - begin) * 1000.0 / static_cast<double>(frequency_);
            ++totals_.calls[pass];
            slot.busy = false;
        }
    }

    std::atomic<bool> enabled_{false};
    std::mutex mutex_;
    ID3D12Device* device_ = nullptr;   // these live as long as the process: the GPU may still write to them
    ID3D12QueryHeap* queries_ = nullptr;
    ID3D12Resource* readback_ = nullptr;
    const volatile uint64_t* values_ = nullptr;
    uint64_t frequency_ = 0;
    bool tried_ = false;
    uint32_t next_ = 0;
    std::array<Slot, kSlots> slots_{};
    Totals totals_{};
};
}
