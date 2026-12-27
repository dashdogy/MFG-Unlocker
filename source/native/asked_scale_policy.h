#pragma once
// askagain.1: games that take their render size from DLSS's answer when they set their picture up. The mod makes that step run
// again while the game runs, and answers its question with the picked size. Two games, two ways.
//
// The Witcher 3 (DirectX 12, remastered renderer) has levels: SetLevel(hundredths, hold), called every frame, does nothing while
// the level stays. At its start it makes the textures of every level, on the same memory: `count` of its own dynamic resolution,
// from half the output to all of it, in steps that keep its shape, and one for every mode of DLSS above those. With DLSS on it only ever
// uses the latter. Any of them will do, and a change allocates nothing: the size must be the one that level's textures have.
//
// deep.1: between half of the output and Ultra Performance it has no level, so there were 50 and 33 % and nothing else (26 Dec 2026). One function lays the
// levels out, everything goes by its answer, and there is room for 57 of them, on the same memory. The mod puts more of the same steps below the
// game's. What the game wants at its lowest level, its ray tracing for one, stays at the game's own lowest.
//
// Its passes of DLSS and of Ray Reconstruction look at the size as well: at another one than before they ask DLSS once more,
// leave DLSS out for as long as the answer is not the size they draw, and for eight frames after it is. With a pick they are
// told that the new size is the settled one, and what they still ask is answered with the size they draw.
//
// God of War (DirectX 11) has one function for its whole picture, called every frame, that ends early unless something changed
// or a flag says so: buffers, swap chain and DLSS are made anew, as after a change in its own menu.
//
// lightsetup.1: that was a frame of 120 to 320 ms at every change (23 Dec 2026). A change of DLSS's size needs neither a swap chain,
// whose new buffers start frame generation anew, nor another DLSS. So the part that resizes the swap chain only tells the game's
// parts of the new size, DLSS stays the one there is (dlss_quality::Share), and buffers of a size there was before come back.
//
// Pure rules: where the function is in a game's code, by the bytes that say what it does. Anything else than one match means
// hands off.
#include "dlss_quality_policy.h"
#include "red_scale_policy.h"

namespace asked_scale_policy
{
using dlss_quality::Mode;
using dlss_quality::Selection;
using dlss_quality::Size;
using red_scale_policy::Code;
using red_scale_policy::kAny;
using red_scale_policy::Number;
using red_scale_policy::Same;

enum class Way : uint32_t { eNone, eLevel, eFlag };
struct Found
{
    Way way = Way::eNone;
    uint32_t function = 0;   // from the image's base
    uint32_t value = 0;      // Levels; or the flag
    uint32_t passes[2]{};    // The Witcher 3's: DLSS, Ray Reconstruction
    uint32_t layout = 0, lowest = 0;   // deep.1: lays its levels out; and says which level a kind of them is. 0 without both
    // God of War's, 0 without all of them: the part that resizes the swap chain, the one that makes a render target, the table of
    // those and how many; two calls around a resize; and pointers to the device context, the output's size and the function that
    // tells the game's parts (render width and height, output width and height).
    struct Picture { uint32_t swap = 0, create = 0, table = 0, slots = 0, wait = 0, forget = 0, context = 0, width = 0, height = 0, resized = 0; } picture{};
};
// A render target of God of War's: what it is, and its texture, views for reading and writing, and two for drawing.
struct RenderTarget
{
    uint32_t width, height;
    uint8_t format, unused;
    uint16_t flags, layers, padding;
    void* objects[5];
    uint8_t rest[0x38];
};
static_assert(sizeof(RenderTarget) == 0x70 && offsetof(RenderTarget, objects) == 0x10);
inline constexpr uint32_t kFirstSlot = 2;   // the two before are the swap chain's
// The function adds a flag to some formats itself.
constexpr bool SameKind(const RenderTarget& left, const RenderTarget& right) noexcept
{
    return left.width == right.width && left.height == right.height && left.format == right.format && left.layers == right.layers
        && (left.flags | 8) == (right.flags | 8);
}

// warm.1: what a side of a render target has to do with the picture's: the half, the quarter and so on, down to a 64th, rounded down, up, or
// up to an even number. One bit for each.
inline constexpr uint32_t kSteps = 7, kEveryRule = (1u << (kSteps * 3)) - 1, kRuleKnown = 1u << 31;
constexpr uint32_t ByRule(uint32_t rule, uint32_t picture) noexcept
{
    const uint32_t step = rule / 3, down = picture >> step, up = (picture + (1u << step) - 1) >> step;
    return rule % 3 == 0 ? down : rule % 3 == 1 ? up : (up + 1) & ~1u;
}
constexpr uint32_t RulesOf(uint32_t picture, uint32_t side) noexcept
{
    uint32_t rules = 0;
    for (uint32_t rule = 0; rule != kSteps * 3; ++rule) if (side && ByRule(rule, picture) == side) rules |= 1u << rule;
    return rules;
}
// The first of these rules' answer; 0: there is none.
constexpr uint32_t BySize(uint32_t rules, uint32_t picture) noexcept
{
    for (uint32_t rule = 0; rule != kSteps * 3; ++rule) if (rules >> rule & 1u) return ByRule(rule, picture);
    return 0;
}

// ---- The Witcher 3's state, from the level there is. ----
struct Levels
{
    uint32_t hundredths = 0, held = 0, previous = 0;
    uint32_t width = 0, height = 0;             // what it renders at
    uint32_t mostWidth = 0, mostHeight = 0;     // the output
    uint32_t leastWidth = 0, leastHeight = 0;
    uint32_t count = 0, multiple = 0, unused = 0;
    void* parts = nullptr;
    uint32_t unknown = 0;
    uint32_t upscaler = 0;
};
static_assert(offsetof(Levels, mostWidth) == 0x14 && offsetof(Levels, leastWidth) == 0x1C && offsetof(Levels, count) == 0x24
    && offsetof(Levels, multiple) == 0x28 && offsetof(Levels, upscaler) == 0x3C);
inline constexpr uint32_t kDlssUpscaler = 6;
// The only size of DLSS below half the output there are textures for: its Ultra Performance.
inline constexpr uint32_t kDeepPercent = 33;

constexpr bool Plausible(const Levels& levels) noexcept
{
    return levels.count >= 2 && levels.count <= 256 && levels.multiple >= 1 && levels.multiple <= 64
        && levels.mostWidth > levels.leastWidth && levels.mostHeight > levels.leastHeight && levels.leastWidth && levels.leastHeight
        && levels.mostWidth <= 32768 && levels.mostHeight <= 32768;
}
// Streamline's number of the mode a level of the game stands for: 1 Performance, 2 Balanced, 3 Quality, 4 Ultra Performance,
// 0 the whole output. -1: not one that DLSS runs at.
constexpr int32_t ModeOfLevel(const Levels& levels, uint32_t hundredths) noexcept
{
    const uint32_t index = hundredths / 100;
    if (!Plausible(levels) || index + 1 < levels.count || index + 1 > levels.count + 4) return -1;
    return static_cast<int32_t>(index + 1 - levels.count);
}
constexpr Selection SelectionOfMode(int32_t mode) noexcept
{
    switch (mode)
    {
    case 0: return {Mode::eDlaa, 0};
    case 1: return {Mode::ePerformance, 0};
    case 2: return {Mode::eBalanced, 0};
    case 3: return {Mode::eQuality, 0};
    case 4: return {Mode::eUltraPerformance, 0};
    default: return {};
    }
}
// As the game computes it, for the buffers and for the level.
constexpr Size SizeOfLevel(const Levels& levels, uint32_t index) noexcept
{
    const auto axis = [&](uint32_t least, uint32_t most) constexpr noexcept
    { return ((most - least) * index / (levels.count - 1) + least) / levels.multiple * levels.multiple; };
    return {axis(levels.leastWidth, levels.mostWidth), axis(levels.leastHeight, levels.mostHeight)};
}

// deep.1: what the function that lays the levels out returns, for one output.
struct Layout { uint32_t mostWidth = 0, mostHeight = 0, leastWidth = 0, leastHeight = 0, count = 0, multiple = 0; };
static_assert(sizeof(Layout) == 0x18);
// The game never lays out more, and never a smaller one: that is half of 1920x1080.
inline constexpr uint32_t kMostLevels = 57, kSmallestWidth = 960, kSmallestHeight = 540;
// More of the same steps below, down to 30 % of the output; the game's own levels keep their sizes. How many: 0 where they do not fit.
constexpr uint32_t Deepen(Layout& layout) noexcept
{
    if (layout.count < 2 || layout.count >= kMostLevels || !layout.multiple || layout.multiple > 64 || layout.mostWidth > 32768 || layout.mostHeight > 32768
        || layout.leastWidth >= layout.mostWidth || layout.leastHeight >= layout.mostHeight) return 0;
    const uint32_t steps = layout.count - 1, width = (layout.mostWidth - layout.leastWidth) / steps, height = (layout.mostHeight - layout.leastHeight) / steps;
    if (width * steps != layout.mostWidth - layout.leastWidth || height * steps != layout.mostHeight - layout.leastHeight || !width || !height
        || width % layout.multiple || height % layout.multiple || layout.leastWidth % layout.multiple || layout.leastHeight % layout.multiple) return 0;
    uint32_t added = 0;
    while (layout.count < kMostLevels && layout.leastWidth >= kSmallestWidth + width && layout.leastHeight >= kSmallestHeight + height
        && (layout.leastWidth - width) * 10 >= layout.mostWidth * 3)
    {
        layout.leastWidth -= width;
        layout.leastHeight -= height;
        ++layout.count;
        ++added;
    }
    return added;
}
// There are levels below half of the output: the game's own start there at the lowest.
constexpr bool Deep(const Levels& levels) noexcept { return Plausible(levels) && levels.leastWidth * 2 < levels.mostWidth; }

constexpr bool Same(float left, float right) noexcept { return left - right < 0.02f && right - left < 0.02f; }
// For a game that takes any size: DLSS's own answer where the percentage is one of its modes that has no whole one.
constexpr Selection SelectionOf(float percent) noexcept
{
    if (!(percent > 0.0f)) return {};
    if (Same(percent, 200.0f / 3.0f)) return {Mode::eQuality, 0};
    if (Same(percent, 100.0f / 3.0f)) return {Mode::eUltraPerformance, 0};
    return {Mode::eCustom, static_cast<uint32_t>(percent + 0.5f)};
}

// The level for a percentage, and what DLSS's question is answered with: a mode's own answer, or this size.
struct Target
{
    uint32_t hundredths = 0;
    Selection selection{};
    Size size{};      // of one of the game's own levels; not Valid(): DLSS's own answer for `selection`
};
constexpr Target TargetOf(const Levels& levels, float percent) noexcept
{
    Target target{};
    if (!Plausible(levels) || !(percent > 0.0f)) return target;
    const bool deep = Deep(levels);
    const auto take = [&](int32_t mode) constexpr noexcept
    {
        target.hundredths = (levels.count - 1 + static_cast<uint32_t>(mode)) * 100;
        target.selection = SelectionOfMode(mode);
        return target;
    };
    const int32_t mode = percent >= 99.9f ? 0 : Same(percent, 200.0f / 3.0f) ? 3 : Same(percent, 58.0f) ? 2 : deep ? (Same(percent, 50.0f) ? 1 : -1)
        : percent < 41.7f ? 4 : percent < 50.02f ? 1 : -1;
    if (mode >= 0) return take(mode);
    const float wanted = static_cast<float>(levels.mostWidth) * percent / 100.0f;
    const auto from = [wanted](float width) constexpr noexcept { return width < wanted ? wanted - width : width - wanted; };
    uint32_t best = 0;
    float gap = 1e9f;
    for (uint32_t index = 0; index != levels.count; ++index)
    {
        const float distance = from(static_cast<float>(SizeOfLevel(levels, index).width));
        if (distance < gap) { gap = distance; best = index; }
    }
    // Ultra Performance is a third, which can be nearer than any level: they do not reach down to it for a small output.
    if (percent < 49.98f && from(static_cast<float>(levels.mostWidth) / 3.0f) <= gap) return take(4);
    target.hundredths = best * 100;
    target.selection = {Mode::eCustom, static_cast<uint32_t>(percent + 0.5f)};
    target.size = SizeOfLevel(levels, best);
    return target;
}
// The size the game will render at, for a DLSS made before it does.
constexpr Size SizeFor(const Levels& levels, Size output, float percent) noexcept
{
    const bool same = output.width == levels.mostWidth && output.height == levels.mostHeight;
    const Target target = same ? TargetOf(levels, percent) : Target{};
    if (target.size.Valid()) return target.size;
    return dlss_quality::SizeAt(output, target.selection.mode == Mode::eGame ? percent : dlss_quality::PercentOf(target.selection), false);
}

// ---- The Witcher 3's two passes. ----
// What a pass keeps of the size it last ran at, and a view's own.
struct Settled { uint32_t width = 0, height = 0, outputWidth = 0, outputHeight = 0, mode = 0, wait = 0; };
struct View { uint32_t width = 0, height = 0, outputWidth = 0, outputHeight = 0; };
inline constexpr size_t kSettledAt = 0x178, kViewAt = 0xCDC;
static_assert(sizeof(Settled) == 0x18 && offsetof(Settled, wait) == 0x14 && sizeof(View) == 0x10);
// Only another size of a picture that the pass has run for: the same output, and what DLSS takes.
constexpr bool Settles(const Settled& settled, const View& view) noexcept
{
    return settled.width && settled.height && settled.outputWidth == view.outputWidth && settled.outputHeight == view.outputHeight
        && (settled.width != view.width || settled.height != view.height) && view.width && view.height
        && view.width <= view.outputWidth && view.height <= view.outputHeight && uint64_t(view.width) * 5 >= view.outputWidth;
}

// ---- Where they are. ----
inline uint32_t AddressIn(Code code, size_t at, size_t end) noexcept
{ return static_cast<uint32_t>(end + static_cast<int32_t>(Number(code, at))); }
// An instruction whose last four bytes are the distance to `value`.
template <size_t N>
bool Refers(Code code, size_t at, const uint8_t (&opcode)[N], uint32_t value) noexcept
{
    if (at + N + 4 > code.size) return false;
    for (size_t i = 0; i != N; ++i) if (code.data[at + i] != opcode[i]) return false;
    return AddressIn(code, at + N, at + N + 4) == value;
}

inline bool MatchLevel(Code code, size_t at, Found& found) noexcept
{
    constexpr int16_t A = kAny;
    // mov edi,[count]; index = hundredths / 100; index >= count + 16: nothing; mov r9d,[level]
    if (!Same(code, at, {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0x3D, A, A, A, A, 0xB8, 0x1F, 0x85, 0xEB,
            0x51, 0x44, 0x8B, 0xDA, 0x44, 0x8B, 0xC1, 0xF7, 0xE1, 0x8D, 0x47, 0x10, 0x8B, 0xDA, 0xC1, 0xEB, 0x05, 0x3B, 0xD8, 0x0F, 0x83,
            A, A, A, A, 0x44, 0x8B, 0x0D, A, A, A, A, 0x45, 0x32, 0xD2, 0x41, 0x83, 0xFB, 0x01, 0x75})) return false;
    const uint32_t value = AddressIn(code, at + 48, at + 52);
    // The rest of what this reads and writes of it, each where the game does.
    constexpr uint8_t kEax[]{0x8B, 0x05}, kEcx[]{0x8B, 0x0D}, kEdi[]{0x8B, 0x3D}, kR9[]{0x44, 0x8B, 0x0D}, kLess[]{0x2B, 0x05};
    if (!Refers(code, at + 0x0A, kEdi, value + 0x24) || !Refers(code, at + 0xCF, kEax, value + 0x18)
        || !Refers(code, at + 0xDC, kR9, value + 0x14) || !Refers(code, at + 0xF7, kEcx, value + 0x28)
        || !Refers(code, at + 0x117, kLess, value + 0x1C) || code.data[at + 0xEE] != 0xE8) return false;
    // The question: which upscaler it is, DLSS first.
    const uint32_t question = AddressIn(code, at + 0xEF, at + 0xF3);
    if (question >= code.size || !Refers(code, question + 0x0F, kEax, value + 0x3C)
        || !Same(code, question + 0x1E, {0x83, 0xF8, 0x06, 0x75})) return false;
    found = {Way::eLevel, static_cast<uint32_t>(at), value};
    return true;
}

// deep.1: (answer, width, height) lays the levels out, and those who call it put the answer where the level is. The other one says which level a kind of
// them is: the one there is, the one before, the one that is held, the lowest, or the whole output.
inline bool MatchLayout(Code code, size_t at, uint32_t value, uint32_t& layout) noexcept
{
    constexpr int16_t A = kAny;
    // call; two addresses; the answer goes to the most, the least, the count and the multiple
    if (!Same(code, at, {0xE8, A, A, A, A, 0x4C, 0x8D, 0x05, A, A, A, A, 0x48, 0x8D, 0x15, A, A, A, A, 0xC5, 0xF8, 0x10, 0x08, 0xC5, 0xF8, 0x11, 0x0D, A, A, A, A,
            0xC5, 0xFB, 0x10, 0x40, 0x10, 0xC5, 0xFB, 0x11, 0x05, A, A, A, A})
        || AddressIn(code, at + 27, at + 31) != value + 0x14 || AddressIn(code, at + 40, at + 44) != value + 0x24) return false;
    layout = AddressIn(code, at + 1, at + 5);
    // The answer's address comes back as well, and there are never more than 57.
    return Same(code, layout, {0x40, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x80, 0x3D, A, A, A, A, 0x00, 0x46, 0x8D, 0x0C, 0x02})
        && Same(code, layout + 0xB4, {0xC7, 0x47, 0x14, 0x04, 0x00, 0x00, 0x00})
        && Same(code, layout + 0x123, {0xB8, 0x39, 0x00, 0x00, 0x00, 0x3B, 0xD0, 0x0F, 0x46, 0xC2, 0x89, 0x47, 0x10, 0x48, 0x8B, 0xC7, 0x48, 0x83, 0xC4, 0x30, 0x5F, 0xC3});
}
inline bool MatchLowest(Code code, size_t at, uint32_t value) noexcept
{
    constexpr int16_t A = kAny;
    constexpr uint8_t kEax[]{0x8B, 0x05}, kEcx[]{0x8B, 0x0D};
    return Same(code, at, {0x85, 0xC9, 0x74, 0x45, 0x83, 0xE9, 0x01, 0x74, 0x39, 0x83, 0xE9, 0x01, 0x74, 0x16, 0x83, 0xE9, 0x01, 0x74, 0x0E, 0x83, 0xF9, 0x01, 0x75, 0x24,
            0x8B, 0x05, A, A, A, A, 0xFF, 0xC8, 0xC3, 0x33, 0xC0, 0xC3, 0x8B, 0x0D})
        && Refers(code, at + 0x18, kEax, value + 0x24) && Refers(code, at + 0x24, kEcx, value + 0x04) && Refers(code, at + 0x42, kEax, value + 0x08);
}

// (this, view, ...): nothing when this has run for the view's frame; then its size against the one that is settled.
inline bool MatchPass(Code code, size_t at, bool reconstruction) noexcept
{
    constexpr int16_t A = kAny;
    const bool entry = reconstruction
        ? Same(code, at, {0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x57, 0x41, 0x54, 0x41, 0x55, 0x49, 0x8D, 0xAB, A, A, A, A, 0x48, 0x81, 0xEC, A, A, A, A,
            0x80, 0x79, 0x18, 0x00, 0x4D, 0x8B, 0xE8, 0x4D, 0x63, 0xE1, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x0F, 0x84, A, A, A, A, 0x80, 0x79, 0x39,
            0x00, 0x0F, 0x84, A, A, A, A, 0x48, 0x83, 0x3A, 0x00, 0x0F, 0x84, A, A, A, A, 0x8B, 0x82, 0x40, 0x0D, 0x00, 0x00, 0x39, 0x81, 0x34, 0x01,
            0x00, 0x00, 0x0F, 0x84})
        : Same(code, at, {0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, A, 0x48, 0x81, 0xEC, A, A, A, A,
            0x80, 0x79, 0x18, 0x00, 0x4D, 0x8B, 0xF0, 0x4D, 0x63, 0xF9, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x0F, 0x84, A, A, A, A, 0x48, 0x83, 0x3A,
            0x00, 0x0F, 0x84, A, A, A, A, 0x8B, 0x82, 0x40, 0x0D, 0x00, 0x00, 0x39, 0x81, 0x34, 0x01, 0x00, 0x00, 0x0F, 0x84});
    if (!entry) return false;
    // Every place of the two that this reads or writes, as the pass does: the view's width and height, the settled width, height and
    // mode, the eight frames, and all four numbers of the size at once.
    const auto within = [&](std::initializer_list<int16_t> bytes)
    {
        for (size_t i = at; i != at + 0x300; ++i) if (Same(code, i, bytes)) return true;
        return false;
    };
    return within({0x8B, 0x8F, 0xDC, 0x0C, 0x00, 0x00}) && within({0x8B, 0x87, 0xE0, 0x0C, 0x00, 0x00}) && within({0x39, 0x8B, 0x78, 0x01, 0x00, 0x00})
        && within({0x39, 0x83, 0x7C, 0x01, 0x00, 0x00}) && within({0x39, 0xB3, 0x88, 0x01, 0x00, 0x00})
        && within({0xC7, 0x83, 0x8C, 0x01, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00}) && within({0xC5, 0xF8, 0x11, 0x83, 0x78, 0x01, 0x00, 0x00});
}

// The check in the middle of the function, and its entry before it.
inline bool MatchFlag(Code code, size_t at, Found& found) noexcept
{
    constexpr int16_t A = kAny;
    if (!Same(code, at, {0x80, 0x3D, A, A, A, A, 0x00, 0x44, 0x0F, 0xB6, 0xE0, 0x75, A, 0x8B, 0x4D, A, 0xF6, 0xC1, 0x01, 0x75, A, 0x80,
            0x7D, A, 0x00, 0x75, A, 0x80, 0x7D, A, 0x00, 0x75, A, 0x40, 0x84, 0xF6, 0x75, A, 0x40, 0x38, 0x75, A, 0x75, A})) return false;
    constexpr size_t kReach = 0x900;
    for (size_t entry = at; entry > 16 && at - entry < kReach; --entry)
        if (Same(code, entry, {0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x68,
                A, 0x48, 0x81, 0xEC}) && code.data[entry - 1] == 0xCC)
        {
            found = {Way::eFlag, static_cast<uint32_t>(entry), AddressIn(code, at + 2, at + 7)};
            return true;
        }
    return false;
}

// The first place of a pattern in [from, to); 0: none.
inline size_t PlaceOf(Code code, size_t from, size_t to, std::initializer_list<int16_t> pattern) noexcept
{
    for (size_t at = from; at < to && at < code.size; ++at) if (Same(code, at, pattern)) return at;
    return 0;
}
// God of War's other parts, from its function on.
inline bool FindPicture(Code code, size_t begin, Found& found) noexcept
{
    constexpr int16_t A = kAny;
    Found::Picture picture{};
    const auto refer = [&](size_t at, size_t end) { return AddressIn(code, at, end); };
    const size_t call = PlaceOf(code, found.function, found.function + size_t(0xB00), {0x88, 0x44, 0x24, 0x28, 0x8B, 0x45, A, 0x89, 0x44, 0x24, 0x20, 0xE8});
    if (!call) return false;
    const size_t swap = refer(call + 12, call + 16);
    if (!Same(code, swap, {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x55, 0x57, 0x41, 0x56, 0x48, 0x8D, 0x6C, 0x24, 0x80, 0x48, 0x81, 0xEC,
            A, A, A, A, 0x48, 0x83, 0x3D, A, A, A, A, 0x00, 0x41, 0x8B, 0xF1, 0x45, 0x8B, 0xF0, 0x8B, 0xDA, 0x8B, 0xF9, 0x0F, 0x84, A, A, A, A, 0x85, 0xC9,
            0x0F, 0x84, A, A, A, A, 0x85, 0xD2, 0x0F, 0x84, A, A, A, A, 0x4C, 0x89, 0xBC, 0x24, A, A, A, A, 0xE8, A, A, A, A, 0x48, 0x8B, 0x0D, A, A, A, A,
            0x48, 0x8B, 0x01, 0xFF, 0x90, 0x70, 0x03, 0x00, 0x00, 0x83, 0x3D, A, A, A, A, 0x00, 0x74, 0x0C, 0x48, 0x8D, 0x0D, A, A, A, A, 0xE8, A, A, A, A,
            0x83, 0x3D, A, A, A, A, 0x00, 0x74, 0x0C, 0x48, 0x8D, 0x0D, A, A, A, A, 0xE8, A, A, A, A, 0xE8})
        || !Same(code, swap + 0xB1, {0x89, 0x3D, A, A, A, A, 0x89, 0x1D})) return false;
    picture.swap = static_cast<uint32_t>(swap);
    picture.wait = refer(swap + 0x4B, swap + 0x4F);
    picture.context = refer(swap + 0x52, swap + 0x56);
    picture.forget = refer(swap + 0x8A, swap + 0x8E);
    picture.width = refer(swap + 0xB3, swap + 0xB7);
    picture.height = refer(swap + 0xB9, swap + 0xBD);
    // if (resized) resized(render width, render height, output width, output height);
    const size_t told = PlaceOf(code, swap, swap + 0x300, {0x48, 0x8B, 0x05, A, A, A, A, 0x48, 0x85, 0xC0, 0x74, A, 0x44, 0x8B, 0xCB, 0x44, 0x8B, 0xC7, 0x8B, 0xD6,
        0x41, 0x8B, 0xCE, 0xFF, 0xD0, 0xE8});
    if (!told || refer(told + 26, told + 30) != picture.forget) return false;
    picture.resized = refer(told + 3, told + 7);
    // The loop over the render targets: destroys one of another size, and makes it anew.
    size_t loop = 0;
    for (size_t at = begin; at + 0x180 < code.size; ++at)
        if (code.data[at] == 0x4C && code.data[at + 1] == 0x63 && Same(code, at, {0x4C, 0x63, 0xE5, 0x80, 0xBC, 0x24, 0x60, 0x01, 0x00, 0x00, 0x00, 0x74, 0x13, 0x49,
                0x6B, 0xCC, 0x70, 0x48, 0x8D, 0x05, A, A, A, A, 0x48, 0x03, 0xC8, 0xE8, A, A, A, A, 0x41, 0x0F, 0xB6, 0x5B, 0x04}))
        {
            if (loop) return false;
            loop = at;
        }
    if (!loop) return false;
    picture.table = refer(loop + 0x14, loop + 0x18);
    const size_t make = PlaceOf(code, loop, loop + 0xA0, {0x4D, 0x6B, 0xFC, 0x70, 0x48, 0x8D, 0x0D, A, A, A, A, 0x4C, 0x03, 0xF9, 0x48, 0x8D, 0x54, 0x24, 0x50, 0x49, 0x8B,
        0xCF, 0xE8});
    if (!make || refer(make + 7, make + 11) != picture.table) return false;
    picture.create = refer(make + 23, make + 27);
    const size_t bound = PlaceOf(code, make, make + 0x100, {0x83, 0xFD, A, 0x0F, 0x8C});
    if (!bound) return false;
    picture.slots = code.data[bound + 2];
    if (picture.slots <= kFirstSlot || picture.slots > 0x7F) return false;
    found.picture = picture;
    return true;
}

inline bool Find(Way way, Code image, size_t begin, size_t end, Found& found) noexcept
{
    uint32_t matches = 0, passes[2]{}, places[2]{};
    if (end > image.size) end = image.size;
    const Code code{image.data, end};
    for (size_t at = begin; at + 8 <= end; ++at)
    {
        Found here{};
        if (way == Way::eLevel ? code.data[at] == 0x48 && code.data[at + 1] == 0x89 && MatchLevel(code, at, here)
                : code.data[at] == 0x80 && code.data[at + 1] == 0x3D && MatchFlag(code, at, here))
        {
            found = here;
            ++matches;
        }
        if (way == Way::eLevel && code.data[at] == 0x4C && code.data[at + 1] == 0x8B && code.data[at + 2] == 0xDC)
            for (uint32_t which = 0; which != 2; ++which)
                if (MatchPass(code, at, which == 1)) { places[which] = static_cast<uint32_t>(at); ++passes[which]; }
    }
    if (way != Way::eLevel)
    {
        // Without the rest every change is the game's own whole set-up.
        if (matches == 1) FindPicture(code, begin, found);
        return matches == 1;
    }
    found.passes[0] = places[0];
    found.passes[1] = places[1];
    if (matches != 1 || passes[0] != 1 || passes[1] != 1) return false;
    // deep.1: without both of these the levels stay as they are.
    uint32_t layout = 0, lowest = 0, kinds = 0;
    bool one = true;
    for (size_t at = begin; at + 8 <= end; ++at)
    {
        uint32_t here = 0;
        if (code.data[at] == 0xE8 && code.data[at + 5] == 0x4C && MatchLayout(code, at, found.value, here)) { one &= !layout || layout == here; layout = here; }
        if (code.data[at] == 0x85 && code.data[at + 1] == 0xC9 && MatchLowest(code, at, found.value)) { lowest = static_cast<uint32_t>(at); ++kinds; }
    }
    if (one && layout && kinds == 1) { found.layout = layout; found.lowest = lowest; }
    return true;
}
}
