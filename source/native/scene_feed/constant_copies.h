#pragma once
// SceneFeed live, DirectX 11 (camerawrites.1): what a game wrote into its constant buffers, kept by buffer.
//
// The scene's camera is looked up here at the end of a pass, in the buffers its draws had bound. A game writes the
// camera's buffer once, before the pass, and then one for every object. God of War (2018) takes each of them from a pool,
// a buffer for every piece of constants of a frame, so hundreds of others are written between the camera's write and the
// look at it. With room for 24 of them the camera's was gone by then. Here there is room for the buffers of a whole frame,
// each in memory of its own size, and the one written longest ago makes way when there is none.
//
// Not safe for threads: the caller holds a lock. A buffer is a number here, compared and never used.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace scene_feed
{
class ConstantCopies
{
public:
    static constexpr uint32_t kMostFloats = 4096;               // 16 KB of a buffer at most, from its start
    static constexpr uint32_t kMostBuffers = 4096;
    static constexpr size_t kMostBytes = size_t(16) << 20;      // of values, in all
    struct Copy
    {
        const void* buffer = nullptr;
        uint64_t written = 0;           // Writes() at the copy
        uint32_t floats = 0;
        const float* values = nullptr;
        bool updated = false;           // written last from the game's own memory (UpdateSubresource), not in a mapping
    };

    ConstantCopies() = default;
    ConstantCopies(const ConstantCopies&) = delete;
    ConstantCopies& operator=(const ConstantCopies&) = delete;
    ~ConstantCopies()
    {
        for (uint32_t index = 0; index < used_; ++index) Free(entries_[index]);
        delete[] entries_;
        delete[] table_;
        // A call that still comes while the process ends finds an empty store, not a freed one.
        entries_ = nullptr;
        table_ = nullptr;
        used_ = held_ = 0;
        oldest_ = newest_ = kNone;
    }

    // The buffer's copy, or null. Good until the next Write.
    const Copy* Find(const void* buffer) const noexcept
    {
        const uint16_t index = buffer && table_ ? table_[PlaceOf(buffer)] : kNone;
        return index == kNone ? nullptr : &entries_[index].copy;
    }

    // `floats` values written into `buffer`, which holds `total`, from float `first` on. Only its first kMostFloats are
    // kept, and what was never seen written of them is zero. False: nothing was kept (no memory, or a write past those).
    bool Write(const void* buffer, uint32_t total, uint32_t first, const void* from, uint32_t floats, bool updated) noexcept
    {
        const uint32_t kept = (std::min)(total, kMostFloats);
        if (!buffer || !from || !floats || first >= kept || !Prepare()) return false;
        floats = (std::min)(floats, kept - first);
        uint16_t index = table_[PlaceOf(buffer)];
        if (index != kNone && entries_[index].copy.floats != kept)
        {
            // Another buffer where a released one was: what the old one held says nothing.
            LetGo(index);
            index = kNone;
        }
        if (index == kNone)
        {
            index = Room(kept);
            if (index == kNone) return false;
            Entry& entry = entries_[index];
            if (first || floats < kept) std::memset(entry.values, 0, size_t(kept) * sizeof(float));
            table_[PlaceOf(buffer)] = index;
            entry.copy = Copy{buffer, 0, kept, entry.values, updated};
            ++held_;
        }
        Entry& entry = entries_[index];
        std::memcpy(entry.values + first, from, size_t(floats) * sizeof(float));
        entry.copy.written = ++writes_;
        entry.copy.updated = updated;
        Link(index, false);
        return true;
    }

    uint64_t Writes() const noexcept { return writes_; }        // copies made, never reset
    uint64_t MadeWay() const noexcept { return madeWay_; }      // buffers let go for others, for want of room
    uint32_t Buffers() const noexcept { return held_; }
    size_t Bytes() const noexcept { return bytes_; }

private:
    static constexpr uint16_t kNone = 0xffff;
    static constexpr uint32_t kPlaces = kMostBuffers * 2;       // a power of two, never more than half full
    static_assert((kPlaces & (kPlaces - 1)) == 0 && kMostBuffers < kNone);
    static_assert(kMostBytes >= size_t(kMostFloats) * sizeof(float));
    // In a list from the one written longest ago to the one written last. Those without a buffer (spare) are at its start.
    struct Entry
    {
        Copy copy;
        float* values = nullptr;
        uint32_t room = 0;
        uint16_t older = kNone, newer = kNone;
        bool linked = false;
    };
    Entry* entries_ = nullptr;
    uint16_t* table_ = nullptr;         // by the buffer's hash, or the next free place after it
    uint32_t used_ = 0, held_ = 0;
    uint16_t oldest_ = kNone, newest_ = kNone;
    uint64_t writes_ = 0, madeWay_ = 0;
    size_t bytes_ = 0;

    static uint32_t HomeOf(const void* buffer) noexcept
    {
        return uint32_t((uint64_t(reinterpret_cast<uintptr_t>(buffer)) * 0x9E3779B97F4A7C15ull) >> 40) & (kPlaces - 1);
    }
    // Where the buffer is in the table, or the free place it would take.
    uint32_t PlaceOf(const void* buffer) const noexcept
    {
        uint32_t place = HomeOf(buffer);
        while (table_[place] != kNone && entries_[table_[place]].copy.buffer != buffer) place = (place + 1) & (kPlaces - 1);
        return place;
    }
    bool Prepare() noexcept
    {
        if (!entries_) entries_ = new (std::nothrow) Entry[kMostBuffers];
        if (!table_ && (table_ = new (std::nothrow) uint16_t[kPlaces]) != nullptr) std::fill_n(table_, kPlaces, kNone);
        return entries_ && table_;
    }
    // Empties a place in the table, and moves up the ones that lie after it only because it was taken.
    void Clear(uint32_t place) noexcept
    {
        uint32_t hole = place;
        for (uint32_t next = (place + 1) & (kPlaces - 1); table_[next] != kNone; next = (next + 1) & (kPlaces - 1))
        {
            const uint32_t home = HomeOf(entries_[table_[next]].copy.buffer);
            if (((next - home) & (kPlaces - 1)) < ((next - hole) & (kPlaces - 1))) continue;
            table_[hole] = table_[next];
            hole = next;
        }
        table_[hole] = kNone;
    }
    void Unlink(uint16_t index) noexcept
    {
        Entry& entry = entries_[index];
        if (!entry.linked) return;
        (entry.older == kNone ? oldest_ : entries_[entry.older].newer) = entry.newer;
        (entry.newer == kNone ? newest_ : entries_[entry.newer].older) = entry.older;
        entry.older = entry.newer = kNone;
        entry.linked = false;
    }
    // To the end written last, or (`spare`) to the start.
    void Link(uint16_t index, bool spare) noexcept
    {
        Unlink(index);
        Entry& entry = entries_[index];
        entry.linked = true;
        if (spare)
        {
            entry.newer = oldest_;
            (oldest_ == kNone ? newest_ : entries_[oldest_].older) = index;
            oldest_ = index;
            return;
        }
        entry.older = newest_;
        (newest_ == kNone ? oldest_ : entries_[newest_].newer) = index;
        newest_ = index;
    }
    void Free(Entry& entry) noexcept
    {
        bytes_ -= size_t(entry.room) * sizeof(float);
        delete[] entry.values;
        entry.values = nullptr;
        entry.room = 0;
    }
    // The entry has no buffer any more, and keeps its memory for the next one.
    void LetGo(uint16_t index) noexcept
    {
        Clear(PlaceOf(entries_[index].copy.buffer));
        entries_[index].copy = Copy{};
        --held_;
        Link(index, true);
    }
    void MakeWay(uint16_t index) noexcept
    {
        LetGo(index);
        ++madeWay_;
    }
    // An entry without a buffer, out of the list, with memory for `floats` values. What was written longest ago makes way
    // where there are too many buffers or too many bytes. kNone: no memory.
    uint16_t Room(uint32_t floats) noexcept
    {
        if (used_ == kMostBuffers && entries_[oldest_].copy.buffer) MakeWay(oldest_);
        const bool spare = oldest_ != kNone && !entries_[oldest_].copy.buffer;
        const uint16_t index = spare ? oldest_ : uint16_t(used_++);
        Entry& entry = entries_[index];
        Unlink(index);
        if (entry.room >= floats && entry.room / 4 <= floats) return index;
        Free(entry);
        const size_t bytes = size_t(floats) * sizeof(float);
        while (bytes_ + bytes > kMostBytes)
        {
            uint16_t other = oldest_;
            while (other != kNone && !entries_[other].room) other = entries_[other].newer;
            if (other == kNone) break;
            if (entries_[other].copy.buffer) MakeWay(other);
            Free(entries_[other]);
        }
        entry.values = new (std::nothrow) float[floats];
        if (!entry.values)
        {
            Link(index, true);
            return kNone;
        }
        entry.room = floats;
        bytes_ += bytes;
        return index;
    }
};
}
