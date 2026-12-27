#pragma once
// router.1: two networks that take turns need a past of their own, but only one workspace: nothing in it lives longer than one evaluation.
// This says for each piece of graphics memory that a network asks for whether it is workspace, its past in a place of its own, or neither. It
// goes by the whole row of pieces, as DLSS 310.9's presets K, L and M and Ray Reconstruction's F ask for them; from the first piece that is not
// in such a row the network keeps its memory to itself. Measured on 24 Dec 2026 (NgxMemory, NgxRouter): K and F gave the same pictures on one
// workspace as with memory of their own, bit by bit.
#include <array>
#include <cstddef>
#include <cstdint>

namespace dlss_memory
{
constexpr uint64_t kMegabyte = uint64_t(1) << 20;
// DXGI's numbers, for tests without its header.
constexpr uint32_t kFormatHalf4 = 10, kFormat10Bit = 24, kFormatByte4 = 28, kFormatSigned4 = 31, kFormatHalf2 = 34;

struct Piece { bool buffer = false; uint64_t width = 0; uint32_t height = 0, format = 0; uint64_t bytes = 0; };

constexpr size_t kSharedSlots = 8, kOwnSlots = 6;
struct Place
{
    enum class Kind : uint8_t { eNone, eShared, eOwn } kind = Kind::eNone;
    uint8_t slot = 0;
    bool grows = false;   // with the render size
    constexpr bool operator==(const Place&) const noexcept = default;
};

// What a piece looks like. Small ones and what a network knows (buffers of a few megabytes) are not looked at.
enum class Look : uint8_t { eIgnored, eUnknown, eLargeHalf4, eLargeOther, eFullHalf4, eHalf4, eBig10Bit, eSmall10Bit, eSigned4, eHalf2, eByte4, eBuffer };
constexpr Look LookOf(const Piece& piece, uint32_t outputWidth) noexcept
{
    if (piece.bytes < kMegabyte || (piece.buffer && piece.bytes < 10 * kMegabyte)) return Look::eIgnored;
    if (piece.buffer) return Look::eBuffer;
    if (piece.width > outputWidth) return piece.format == kFormatHalf4 ? Look::eLargeHalf4 : Look::eLargeOther;
    switch (piece.format)
    {
    case kFormatHalf4: return piece.width == outputWidth ? Look::eFullHalf4 : Look::eHalf4;
    case kFormat10Bit: return piece.width < outputWidth / 2 ? Look::eSmall10Bit : Look::eBig10Bit;
    case kFormatSigned4: return Look::eSigned4;
    case kFormatHalf2: return Look::eHalf2;
    case kFormatByte4: return Look::eByte4;
    default: return Look::eUnknown;
    }
}

struct Entry { Look look = Look::eIgnored; Place place{}; };
struct Row
{
    std::array<Entry, 14> entries{};
    uint8_t count = 0;
    bool reconstruction = false, again = false;   // again: asked for at every new render size
    // The last one, a buffer, is not always asked for.
    constexpr bool Complete(size_t at) const noexcept { return at >= count || (at + 1u == count && entries[at].look == Look::eBuffer); }
};
constexpr Place Shared(uint8_t slot, bool grows) noexcept { return {Place::Kind::eShared, slot, grows}; }
constexpr Place Own(uint8_t slot, bool grows) noexcept { return {Place::Kind::eOwn, slot, grows}; }
inline constexpr std::array<Row, 5> kRows{{
    // Ray Reconstruction F, when it is made and at a new size.
    {{{{Look::eLargeHalf4, Own(0, false)}, {Look::eLargeHalf4, Own(1, false)}, {Look::eBig10Bit, Own(2, false)}, {Look::eSmall10Bit, Shared(0, false)},
        {Look::eSigned4, Own(3, true)}, {Look::eHalf4, Own(4, true)}, {Look::eHalf4, Own(5, true)}, {Look::eHalf2, Shared(3, true)}, {Look::eHalf2, Shared(4, true)},
        {Look::eByte4, Shared(5, true)}, {Look::eByte4, Shared(6, true)}, {Look::eHalf4, Shared(7, true)}, {Look::eBuffer, Shared(1, true)}}}, 13, true, false},
    {{{{Look::eLargeHalf4, Own(0, false)}, {Look::eLargeHalf4, Own(1, false)}, {Look::eSigned4, Own(3, true)}, {Look::eHalf4, Own(4, true)},
        {Look::eHalf4, Own(5, true)}, {Look::eHalf2, Shared(3, true)}, {Look::eHalf2, Shared(4, true)}, {Look::eByte4, Shared(5, true)},
        {Look::eByte4, Shared(6, true)}, {Look::eHalf4, Shared(7, true)}, {Look::eBuffer, Shared(1, true)}}}, 11, true, true},
    // DLSS L and M: their pasts stay with them, they never ask for another one.
    {{{{Look::eLargeHalf4}, {Look::eLargeHalf4}, {Look::eBuffer, Shared(1, false)}, {Look::eBig10Bit}, {Look::eSigned4}, {Look::eHalf2}, {Look::eHalf2},
        {Look::eHalf2, Shared(3, true)}, {Look::eHalf2, Shared(4, true)}, {Look::eByte4, Shared(5, true)}, {Look::eByte4, Shared(6, true)},
        {Look::eHalf4, Shared(7, true)}, {Look::eBuffer, Shared(2, true)}}}, 13, false, false},
    {{{{Look::eLargeHalf4}, {Look::eLargeHalf4}, {Look::eBuffer, Shared(1, false)}, {Look::eBig10Bit}, {Look::eSigned4}, {Look::eSigned4}, {Look::eHalf2},
        {Look::eHalf2}, {Look::eHalf2, Shared(3, true)}, {Look::eHalf2, Shared(4, true)}, {Look::eByte4, Shared(5, true)}, {Look::eByte4, Shared(6, true)},
        {Look::eHalf4, Shared(7, true)}, {Look::eBuffer, Shared(2, true)}}}, 14, false, false},
    // DLSS K.
    {{{{Look::eLargeOther}, {Look::eLargeOther}, {Look::eFullHalf4}, {Look::eFullHalf4}, {Look::eHalf4}, {Look::eBuffer, Shared(1, false)}}}, 6, false, false},
}};

// The pieces of one network, in their order.
class Order
{
public:
    Order() = default;
    Order(bool rayReconstruction, uint32_t outputWidth) noexcept : output_(outputWidth)
    {
        for (size_t i = 0; i != kRows.size(); ++i)
            if (kRows[i].reconstruction == rayReconstruction && !kRows[i].again) rows_ |= 1u << i;
        rr_ = rayReconstruction;
    }

    Place Next(const Piece& piece) noexcept
    {
        const Look look = LookOf(piece, output_);
        if (!rows_ || look == Look::eIgnored) return {};
        Positions next = at_;
        uint32_t still = Matching(look, next);
        if (!still)
        {
            const bool complete = Complete();
            rows_ = 0;
            if (!complete || !rr_) return {};
            for (size_t i = 0; i != kRows.size(); ++i) if (kRows[i].again) rows_ |= 1u << i;
            at_ = next = {};
            still = Matching(look, next);
            if (!still) { rows_ = 0; return {}; }
        }
        rows_ = still;
        at_ = next;
        Place place{};
        bool first = true;
        for (size_t i = 0; i != kRows.size(); ++i)
        {
            if (!(rows_ >> i & 1u)) continue;
            const Place& other = kRows[i].entries[at_[i]].place;
            if (first) place = other;
            else if (!(place == other)) place = {};
            first = false;
            ++at_[i];
        }
        return place;
    }
    // Its row is one of those that are known, so far.
    bool Known() const noexcept { return rows_ != 0; }
    bool Complete() const noexcept
    {
        for (size_t i = 0; i != kRows.size(); ++i) if ((rows_ >> i & 1u) && kRows[i].Complete(at_[i])) return true;
        return false;
    }

private:
    using Positions = std::array<uint8_t, kRows.size()>;
    // The rows that go on with such a piece, and where. Those of the output's size can be missing: NVIDIA's runtime keeps the pieces of a network
    // that was released and gives them to the next one, which then asks for the others only (RrPicture, 24 Dec 2026).
    uint32_t Matching(Look look, Positions& at) const noexcept
    {
        uint32_t still = 0;
        for (size_t i = 0; i != kRows.size(); ++i)
        {
            if (!(rows_ >> i & 1u)) continue;
            const Row& row = kRows[i];
            size_t next = at[i];
            while (next < row.count && row.entries[next].look != look && row.entries[next].place.kind != Place::Kind::eNone && !row.entries[next].place.grows) ++next;
            if (next >= row.count || row.entries[next].look != look) continue;
            at[i] = static_cast<uint8_t>(next);
            still |= 1u << i;
        }
        return still;
    }

    uint32_t rows_ = 0, output_ = 0;   // a bit for each row that it can still be
    Positions at_{};
    bool rr_ = false;
};

// How large a slot is made for a piece: for the largest render size to come, with a fifth more for what does not grow evenly.
constexpr uint64_t RoomOf(const Place& place, uint64_t bytes, uint64_t area, uint64_t largestArea) noexcept
{
    constexpr uint64_t align = 65536;
    uint64_t room = bytes;
    if (place.grows && area && largestArea > area) room = bytes * (largestArea / 1024) / (area / 1024 ? area / 1024 : 1) * 6 / 5;
    if (room < bytes) room = bytes;
    return (room + align - 1) / align * align;
}
}
