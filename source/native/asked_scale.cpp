#include "asked_scale.h"

#include <Windows.h>
#include <d3d11.h>

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <utility>

namespace asked_scale
{
namespace
{
using namespace asked_scale_policy;
// Four register arguments and no others, which is all that the functions of asked_scale_policy take.
using SetUp = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t);
// The passes take six: the last two go along as whatever the caller's stack has there.
using PassOf = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

std::atomic<LogCallback> gLog{nullptr};
std::atomic<HookInstaller> gInstaller{nullptr};
std::atomic<OriginalReader> gReader{nullptr};

void Log(const wchar_t* format, ...) noexcept
{
    const auto log = gLog.load(std::memory_order_acquire);
    if (!log) return;
    wchar_t text[480]{};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(text, _TRUNCATE, format, args);
    va_end(args);
    log(text);
}

struct Game { const wchar_t* name; Way way; };
constexpr Game kGames[]{{L"witcher3.exe", Way::eLevel}, {L"GoW.exe", Way::eFlag}};
Way WayOfGame() noexcept
{
    static const Way way = []
    {
        wchar_t path[1024]{};
        const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        const wchar_t* const name = length && length < std::size(path) ? std::wcsrchr(path, L'\\') : nullptr;
        for (const Game& game : kGames) if (name && _wcsicmp(name + 1, game.name) == 0) return game.way;
        return Way::eNone;
    }();
    return way;
}

enum class State : uint32_t { eNew, eReady, eNever };
std::mutex gMutex;                       // the search and the hook
std::atomic<State> gState{State::eNew};
Way gWay = Way::eNone;                   // written before the hook is in place, as gValue
void* gValue = nullptr;
std::atomic<void*> gOriginals[kHooks]{};   // the function; The Witcher 3's DLSS pass, its Ray Reconstruction pass, and Found's `lowest` and `layout`

std::mutex gLevelsMutex;
Levels gLevels{};                        // The Witcher 3's, as they were at its last call
struct Deepened { uint32_t mostWidth = 0, mostHeight = 0, count = 0, added = 0; };
std::array<Deepened, 8> gDeepened{};     // deep.1: the outputs it laid levels out for, and how many are the mod's; as gLevels
uint32_t gDeepenedNext = 0;
std::atomic<float> gGame{0.0f};          // the game's own percentage; 0: not known, or DLSS is off
std::atomic<float> gWanted{0.0f};        // ours; 0: the game's
std::atomic<float> gTaken{0.0f};         // the game's when ours went over it
std::atomic<bool> gAgain{false};
std::atomic<bool> gComes{false};         // warm.1: a size whose render targets are being made
std::atomic<bool> gBeside{true};         // memory.1: there is memory for them beside those in use
constexpr uint32_t kPixelBytes = 400;    // what God of War's take for a pixel of its picture: 1.1 GB for 2228x1254
std::atomic<uint32_t> gOurs{0};          // for how many frames more a size of ours can be on its way to the passes
std::atomic<uint32_t> gLines{0};

// ---- God of War's render targets. ----
struct Picture
{
    using Plain = void(__fastcall*)();
    using Resized = void(__fastcall*)(uint32_t renderWidth, uint32_t renderHeight, uint32_t outputWidth, uint32_t outputHeight);
    RenderTarget* table = nullptr;
    uint32_t slots = 0;
    Plain wait = nullptr, forget = nullptr;
    ID3D11DeviceContext* const* context = nullptr;
    const uint32_t* width = nullptr;
    const uint32_t* height = nullptr;
    const Resized* resized = nullptr;
};
Picture gPicture{};                      // before its hooks are in place
// The ones of sizes there were before, by their place in the table, and of the size that comes (warm.1).
struct Kept { uint32_t slot = 0, change = 0; bool comes = false; RenderTarget target{}; };
constexpr uint32_t kKeptChanges = 4;     // how many changes ago one may have been in use
constexpr uint64_t kKeptMs = 90'000;
std::mutex gKeptMutex;                   // the game's thread, and the one that evaluates DLSS
std::array<Kept, 512> gKept{};           // slot 0: none
uint32_t gChanges = 0;                   // under the mutex
std::atomic<uint64_t> gChangedMs{0};
thread_local bool tMaking = false;       // the game's parts are told of a new size
uint32_t gCameBack = 0, gMade = 0;       // of that size's targets
thread_local double tPartsMs = 0.0;      // how long that took

void Release(RenderTarget& target) noexcept
{
    for (void*& object : target.objects)
    {
        if (object) static_cast<IUnknown*>(object)->Release();
        object = nullptr;
    }
}
// `coming`: those of the size that comes as well.
void DropKept(uint32_t changesAgo, bool coming = true) noexcept
{
    std::lock_guard lock(gKeptMutex);
    for (Kept& kept : gKept)
        if (kept.slot && gChanges - kept.change >= changesAgo && (coming || !kept.comes)) { Release(kept.target); kept = {}; }
}
bool Keep(uint32_t slot, const RenderTarget& target, bool comes = false) noexcept
{
    std::lock_guard lock(gKeptMutex);
    for (Kept& kept : gKept)
        if (!kept.slot) { kept = {slot, gChanges, comes, target}; return true; }
    return false;
}
// What it shows is of another moment: an effect that looks at its last frame starts from nothing, as with a new one.
void Clear(const RenderTarget& target) noexcept
{
    ID3D11RenderTargetView* view = nullptr;
    if (!target.objects[3] || FAILED(static_cast<IUnknown*>(target.objects[3])->QueryInterface(IID_PPV_ARGS(&view)))) return;
    ID3D11DeviceContext* const context = gPicture.context ? *gPicture.context : nullptr;
    constexpr float kNothing[4]{};
    if (context) context->ClearRenderTargetView(view, kNothing);
    view->Release();
}

// warm.1: 55 render targets at once for a size there never was took two frames of 42 and 62 ms, and one that was there before a
// frame of 30 (God of War, 24 Dec 2026). So those of the size that comes are made first, a few in every frame, and the game sets itself up
// when they are there. On the thread that evaluates DLSS, where the game's context is in use.
struct Warm
{
    float percent = 0.0f;    // 0: nothing comes
    uint32_t slot = 0;
};
Warm gWarm{};                            // that thread's alone, like what follows
std::array<uint32_t, 128> gRules{};      // for each place, which of asked_scale_policy's rules its sizes have followed so far; 0: not looked at
std::array<bool, 128> gLent{};           // its texture is another one's: the game's own thread, before the first change is over
constexpr uint32_t kWarmInFrame = 8;

// What the sizes in the table have to do with the picture's, as far as every one so far tells.
void LearnRules(Size render) noexcept
{
    for (uint32_t slot = kFirstSlot; slot < gPicture.slots && slot < gRules.size(); ++slot)
    {
        const RenderTarget& target = gPicture.table[slot];
        if (!target.objects[0]) continue;
        const uint32_t before = gRules[slot] ? gRules[slot] : kEveryRule;
        gRules[slot] = (before & RulesOf(render.width, target.width) & RulesOf(render.height, target.height)) | kRuleKnown;
    }
}
// Makes a few of the next ones. True when they are all there, or cannot be.
bool WarmSome(Size render) noexcept
{
    const auto create = reinterpret_cast<uint64_t(__fastcall*)(RenderTarget*, const void*)>(gOriginals[2].load(std::memory_order_acquire));
    if (!create) return true;
    // What the game hands over with a target that has no texture yet: nothing but this mark.
    static constexpr struct Contents { uint8_t zero[0x90]{}, valid = 1, rest[7]{}; } kContents{};
    static_assert(sizeof(Contents) == 0x98 && offsetof(Contents, valid) == 0x90);
    uint32_t made = 0;
    for (uint32_t& slot = gWarm.slot; slot < gPicture.slots && slot < gRules.size(); ++slot)
    {
        if (slot < kFirstSlot) continue;
        RenderTarget target = gPicture.table[slot];
        const uint32_t rules = gRules[slot] & kEveryRule;
        if (!target.objects[0] || !rules || gLent[slot]) continue;
        const uint32_t width = BySize(rules, render.width), height = BySize(rules, render.height);
        if (!width || !height || (width == target.width && height == target.height)) continue;
        if (made == kWarmInFrame) return false;
        target.width = width;
        target.height = height;
        for (void*& object : target.objects) object = nullptr;
        bool there = false;
        {
            std::lock_guard lock(gKeptMutex);
            for (Kept& kept : gKept)
                if (kept.slot == slot && SameKind(kept.target, target)) { kept.change = gChanges; there = kept.comes = true; break; }
        }
        if (there) continue;
        ++made;
        if (!(create(&target, &kContents) & 0xFF) || !target.objects[0]) { Release(target); return true; }
        // The first use is what gives it its memory.
        Clear(target);
        if (Keep(slot, target, true)) continue;
        Release(target);
        return true;
    }
    return true;
}

// What a question that the function asks on this thread is answered with.
thread_local bool tInside = false;
thread_local dlss_quality::EngineScale::Reply tReply{};

void* Original(uint32_t which) noexcept
{
    void* original = gOriginals[which].load(std::memory_order_acquire);
    while (!original)
    {
        const auto reader = gReader.load(std::memory_order_acquire);
        original = reader ? reader(which) : nullptr;
        if (!original) { Sleep(0); original = gOriginals[which].load(std::memory_order_acquire); }
    }
    return original;
}
void Say(float percent, dlss_quality::Size size) noexcept
{
    if (gLines.fetch_add(1, std::memory_order_relaxed) >= 60) return;
    if (percent > 0.0f) Log(L"DLSS quality: the game sets itself up for %.1f %% (%ux%u)", static_cast<double>(percent), size.width, size.height);
    else Log(L"DLSS quality: the game sets itself up for its own quality again");
}

// deep.1: how many of these levels are the mod's: the game's own lowest is the one after them.
uint32_t AddedTo(const Levels& levels) noexcept
{
    std::lock_guard lock(gLevelsMutex);
    for (const Deepened& one : gDeepened)
        if (one.added && one.count == levels.count && one.mostWidth == levels.mostWidth && one.mostHeight == levels.mostHeight) return one.added;
    return 0;
}
// LayOut(answer, width, height), at the game's start and when its output changes, and as a mere question.
uint64_t __fastcall LayoutHook(uint64_t answer, uint64_t width, uint64_t height, uint64_t fourth) noexcept
{
    const uint64_t result = reinterpret_cast<SetUp>(Original(4))(answer, width, height, fourth);
    Layout layout{};
    if (!answer) return result;
    std::memcpy(&layout, reinterpret_cast<const void*>(answer), sizeof(layout));
    const uint32_t added = Deepen(layout);
    if (!added) return result;
    bool known = false;
    {
        std::lock_guard lock(gLevelsMutex);
        for (const Deepened& one : gDeepened) known |= one.added == added && one.count == layout.count && one.mostWidth == layout.mostWidth && one.mostHeight == layout.mostHeight;
        if (!known) gDeepened[gDeepenedNext++ % gDeepened.size()] = {layout.mostWidth, layout.mostHeight, layout.count, added};
    }
    std::memcpy(reinterpret_cast<void*>(answer), &layout, sizeof(layout));
    if (!known && gLines.fetch_add(1, std::memory_order_relaxed) < 60)
        Log(L"DLSS quality: %u more sizes for %ux%u, down to %ux%u", added, layout.mostWidth, layout.mostHeight, layout.leastWidth, layout.leastHeight);
    return result;
}
// LevelOf(kind): the game's ray tracing has its pictures at the lowest one, whatever the level is.
uint64_t __fastcall LowestHook(uint64_t kind, uint64_t second, uint64_t third, uint64_t fourth) noexcept
{
    constexpr uint32_t kLowest = 3;
    if (static_cast<uint32_t>(kind) != kLowest) return reinterpret_cast<SetUp>(Original(3))(kind, second, third, fourth);
    Levels levels{};
    std::memcpy(&levels, gValue, sizeof(levels));
    return AddedTo(levels);
}

// SetLevel(hundredths, hold), on the game's own thread. The level goes in as if the game had asked for it.
uint64_t SetLevel(SetUp original, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth) noexcept
{
    Levels levels{};
    std::memcpy(&levels, gValue, sizeof(levels));
    const auto asked = static_cast<uint32_t>(first);
    // Held: photo mode and the like render the whole output. Another upscaler, or a view of the lowest level: not ours.
    const int32_t mode = levels.upscaler == kDlssUpscaler && static_cast<uint32_t>(second) == 0 ? ModeOfLevel(levels, asked) : -1;
    if (levels.upscaler != kDlssUpscaler) gGame.store(0.0f, std::memory_order_release);
    const uint32_t added = AddedTo(levels);
    // The game's own dynamic resolution, and its lowest level, go no further down than without the mod.
    if (mode < 0) return original(asked / 100 < added ? added * 100 : first, second, third, fourth);
    bool other = false;
    {
        std::lock_guard lock(gLevelsMutex);
        other = gLevels.count != levels.count || gLevels.mostWidth != levels.mostWidth || gLevels.leastWidth != levels.leastWidth;
        gLevels = levels;
    }
    if (other && gLines.fetch_add(1, std::memory_order_relaxed) < 60)
        Log(L"DLSS quality: the game has %u sizes, %ux%u to %ux%u, in steps of %u pixels, and %u of them are the mod's", levels.count, levels.leastWidth,
            levels.leastHeight, levels.mostWidth, levels.mostHeight, (levels.mostWidth - levels.leastWidth) / (levels.count - 1), added);
    gGame.store(dlss_quality::PercentOf(SelectionOfMode(mode)), std::memory_order_release);
    const float wanted = gWanted.load(std::memory_order_acquire);
    const Target target = TargetOf(levels, wanted);
    const bool ours = target.selection.mode != Mode::eGame, again = gAgain.exchange(false, std::memory_order_acq_rel);
    if (ours) gOurs.store(120, std::memory_order_release);
    else if (const uint32_t left = gOurs.load(std::memory_order_acquire)) gOurs.store(left - 1, std::memory_order_release);
    tInside = true;
    tReply = ours ? dlss_quality::EngineScale::Reply{true, target.selection, target.size} : dlss_quality::EngineScale::Reply{};
    const uint64_t result = original(ours ? target.hundredths : first, second, third, fourth);
    tInside = false;
    tReply = {};
    if (again) Say(ours ? wanted : 0.0f, SizeFor(levels, {levels.mostWidth, levels.mostHeight}, wanted));
    return result;
}

// SetUpPicture(), likewise. Its own reasons to run stay its own, and get the same answer.
uint64_t SetFlag(SetUp original, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth) noexcept
{
    const bool again = gAgain.exchange(false, std::memory_order_acq_rel);
    const float wanted = gWanted.load(std::memory_order_acquire);
    if (again) *static_cast<volatile uint8_t*>(gValue) = 1;
    else if (const uint64_t changed = gChangedMs.load(std::memory_order_acquire); changed && !gComes.load(std::memory_order_acquire)
        && (GetTickCount64() - changed > kKeptMs || dlss_quality::MemoryTight()))
    {
        DropKept(0);
        gChangedMs.store(0, std::memory_order_release);
    }
    LARGE_INTEGER from{}, to{}, rate{};
    if (again) QueryPerformanceCounter(&from);
    tPartsMs = 0.0;
    tInside = true;
    tReply = {wanted > 0.0f, SelectionOf(wanted), {}, wanted, again};
    const uint64_t result = original(first, second, third, fourth);
    tInside = false;
    tReply = {};
    if (again && gLines.fetch_add(1, std::memory_order_relaxed) < 200)
    {
        QueryPerformanceCounter(&to);
        QueryPerformanceFrequency(&rate);
        Log(L"DLSS quality: the game set its picture up again for %.1f %% (0: its own), in %.1f ms, %.1f ms of it its render targets: %u made, %u "
            L"from before", static_cast<double>(wanted), static_cast<double>(to.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(rate.QuadPart),
            tPartsMs, gMade, gCameBack);
    }
    return result;
}

uint64_t __fastcall SetUpHook(uint64_t first, uint64_t second, uint64_t third, uint64_t fourth) noexcept
{
    const auto original = reinterpret_cast<SetUp>(Original(0));
    return tInside ? original(first, second, third, fourth)
        : (gWay == Way::eLevel ? SetLevel : SetFlag)(original, first, second, third, fourth);
}

// God of War, in its own set-up for a pick: the output is the one there is, so the swap chain stays, and only the game's parts are
// told of the render size. That makes the render targets of the table anew; the ones there were are kept by a reference more.
uint64_t __fastcall SwapHook(uint64_t outputWidth, uint64_t outputHeight, uint64_t renderWidth, uint64_t renderHeight, uint64_t refresh, uint64_t switches) noexcept
{
    using Swap = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    const auto original = reinterpret_cast<Swap>(Original(1));
    const Picture& picture = gPicture;
    const auto resized = picture.resized ? *picture.resized : nullptr;
    if (!tInside || !tReply.setUp || !resized || *picture.width != static_cast<uint32_t>(outputWidth) || *picture.height != static_cast<uint32_t>(outputHeight))
    {
        // Whatever this is for, what was kept is of no use after it.
        DropKept(0);
        return original(outputWidth, outputHeight, renderWidth, renderHeight, refresh, switches);
    }
    LARGE_INTEGER from{}, to{}, rate{};
    QueryPerformanceCounter(&from);
    // memory.1: without memory for both the game lets go of its own ones before it makes the next, as it does without the mod.
    const bool keeps = gBeside.load(std::memory_order_acquire);
    if (!keeps || dlss_quality::MemoryTight()) DropKept(0, false);
    picture.wait();
    if (ID3D11DeviceContext* const context = picture.context ? *picture.context : nullptr) context->ClearState();
    static std::array<RenderTarget, 128> before;
    for (uint32_t slot = kFirstSlot; keeps && slot < picture.slots; ++slot)
    {
        before[slot] = picture.table[slot];
        for (void* const object : before[slot].objects) if (object) static_cast<IUnknown*>(object)->AddRef();
    }
    {
        std::lock_guard lock(gKeptMutex);
        ++gChanges;
    }
    gChangedMs.store(GetTickCount64(), std::memory_order_release);
    gMade = gCameBack = 0;
    tMaking = true;
    resized(static_cast<uint32_t>(renderWidth), static_cast<uint32_t>(renderHeight), static_cast<uint32_t>(outputWidth), static_cast<uint32_t>(outputHeight));
    tMaking = false;
    for (uint32_t slot = kFirstSlot; keeps && slot < picture.slots; ++slot)
        if (!before[slot].objects[0] || before[slot].objects[0] == picture.table[slot].objects[0] || !Keep(slot, before[slot])) Release(before[slot]);
    {
        std::lock_guard lock(gKeptMutex);
        for (Kept& kept : gKept) kept.comes = false;
    }
    DropKept(kKeptChanges);
    picture.forget();
    QueryPerformanceCounter(&to);
    QueryPerformanceFrequency(&rate);
    tPartsMs = static_cast<double>(to.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(rate.QuadPart);
    return 0;
}
// Makes one render target. In that, one of the same kind that was in this place before does.
uint64_t __fastcall CreateHook(RenderTarget* target, const void* contents) noexcept
{
    using Create = uint64_t(__fastcall*)(RenderTarget*, const void*);
    const auto original = reinterpret_cast<Create>(Original(2));
    if (!tMaking || target < gPicture.table + kFirstSlot || target >= gPicture.table + gPicture.slots) return original(target, contents);
    const auto slot = static_cast<uint32_t>(target - gPicture.table);
    void* lent = nullptr;
    if (contents) std::memcpy(&lent, static_cast<const uint8_t*>(contents) + 0x58, sizeof(lent));
    if (slot < gLent.size()) gLent[slot] = lent != nullptr;
    bool there = false;
    if (!lent)
    {
        std::lock_guard lock(gKeptMutex);
        for (Kept& kept : gKept)
            if (kept.slot == slot && SameKind(kept.target, *target))
            {
                *target = std::exchange(kept, Kept{}).target;
                there = true;
                break;
            }
    }
    if (there)
    {
        Clear(*target);
        ++gCameBack;
        return 1;
    }
    ++gMade;
    return original(target, contents);
}

// The DLSS pass and the Ray Reconstruction pass, on the thread that records them.
uint64_t RunPass(uint32_t which, uint64_t pass, uint64_t view, uint64_t third, uint64_t fourth, uint64_t fifth, uint64_t sixth, uint64_t seventh,
    uint64_t eighth) noexcept
{
    const auto original = reinterpret_cast<PassOf>(Original(which));
    if (tInside || !pass || !view || !gOurs.load(std::memory_order_acquire)) return original(pass, view, third, fourth, fifth, sixth, seventh, eighth);
    Settled settled{};
    View drawn{};
    std::memcpy(&settled, reinterpret_cast<const void*>(pass + kSettledAt), sizeof(settled));
    std::memcpy(&drawn, reinterpret_cast<const void*>(view + kViewAt), sizeof(drawn));
    if (Settles(settled, drawn))
    {
        const uint32_t size[2]{drawn.width, drawn.height};
        std::memcpy(reinterpret_cast<void*>(pass + kSettledAt), size, sizeof(size));
    }
    tInside = true;
    if (drawn.width && drawn.height && drawn.outputWidth)
        tReply = {true, {Mode::eCustom, (drawn.width * 100 + drawn.outputWidth / 2) / drawn.outputWidth}, {drawn.width, drawn.height}};
    const uint64_t result = original(pass, view, third, fourth, fifth, sixth, seventh, eighth);
    tInside = false;
    tReply = {};
    return result;
}
template <uint32_t Which>
uint64_t __fastcall PassHook(uint64_t first, uint64_t second, uint64_t third, uint64_t fourth, uint64_t fifth, uint64_t sixth, uint64_t seventh,
    uint64_t eighth) noexcept
{ return RunPass(Which, first, second, third, fourth, fifth, sixth, seventh, eighth); }

bool Search(HMODULE module, Way way, Found& found, uintptr_t& base) noexcept
{
    __try
    {
        base = reinterpret_cast<uintptr_t>(module);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        const size_t size = nt->OptionalHeader.SizeOfImage;
        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i != nt->FileHeader.NumberOfSections; ++i, ++section)
        {
            const size_t begin = section->VirtualAddress, end = begin + section->Misc.VirtualSize;
            if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE) || end > size) continue;
            return asked_scale_policy::Find(way, {reinterpret_cast<const uint8_t*>(base), size}, begin, end, found) && found.value < size - sizeof(Levels);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

bool Find() noexcept
{
    const State state = gState.load(std::memory_order_acquire);
    if (state != State::eNew) return state == State::eReady;
    if (!gInstaller.load(std::memory_order_acquire)) return false;
    std::unique_lock lock(gMutex, std::try_to_lock);
    if (!lock || gState.load(std::memory_order_acquire) != State::eNew) return gState.load(std::memory_order_acquire) == State::eReady;
    Found found{};
    uintptr_t base = 0;
    const Way way = WayOfGame();
    const bool known = way != Way::eNone && Search(GetModuleHandleW(nullptr), way, found, base);
    if (known)
    {
        gWay = way;
        gValue = reinterpret_cast<void*>(base + found.value);
    }
    const auto install = [&](uint32_t which, uint32_t function, void* hook)
    {
        void* original = nullptr;
        const bool in = gInstaller.load(std::memory_order_acquire)(which, reinterpret_cast<void*>(base + function), hook, &original) && original;
        if (in) gOriginals[which].store(original, std::memory_order_release);
        return in;
    };
    // The passes first: a size of ours never meets one that does not know of it.
    if (known && way == Way::eFlag && found.picture.swap)
    {
        const auto at = [&](uint32_t address) { return reinterpret_cast<void*>(base + address); };
        gPicture = {static_cast<RenderTarget*>(at(found.picture.table)), found.picture.slots, reinterpret_cast<Picture::Plain>(at(found.picture.wait)),
            reinterpret_cast<Picture::Plain>(at(found.picture.forget)), static_cast<ID3D11DeviceContext* const*>(at(found.picture.context)),
            static_cast<const uint32_t*>(at(found.picture.width)), static_cast<const uint32_t*>(at(found.picture.height)),
            static_cast<const Picture::Resized*>(at(found.picture.resized))};
        // Making first: without it the other one has nothing to give back to.
        const bool light = install(2, found.picture.create, reinterpret_cast<void*>(&CreateHook))
            && install(1, found.picture.swap, reinterpret_cast<void*>(&SwapHook));
        Log(L"DLSS quality: a change keeps the swap chain and DLSS=%d (parts at +0x%X and +0x%X, %u render targets at +0x%X)", light, found.picture.swap,
            found.picture.create, found.picture.slots, found.picture.table);
    }
    const bool hooked = known && (way != Way::eLevel || (install(1, found.passes[0], reinterpret_cast<void*>(&PassHook<1>))
        && install(2, found.passes[1], reinterpret_cast<void*>(&PassHook<2>)))) && install(0, found.function, reinterpret_cast<void*>(&SetUpHook));
    Log(L"DLSS quality: a pick makes the game set its picture up again while it runs=%d (its function at +0x%X, value at +0x%X, passes at +0x%X and +0x%X)",
        hooked, found.function, found.value, found.passes[0], found.passes[1]);
    // deep.1: the lowest one first, so that it never means one of the mod's.
    if (hooked && way == Way::eLevel)
    {
        Levels levels{};
        std::memcpy(&levels, gValue, sizeof(levels));
        const bool deeper = found.layout && install(3, found.lowest, reinterpret_cast<void*>(&LowestHook)) && install(4, found.layout, reinterpret_cast<void*>(&LayoutHook));
        Log(L"DLSS quality: sizes below half of the output can be added=%d (parts at +0x%X and +0x%X)%ls", deeper, found.layout, found.lowest,
            levels.count ? L", from the next change of the resolution on: the game has its sizes already" : L"");
    }
    gState.store(hooked ? State::eReady : State::eNever, std::memory_order_release);
    return hooked;
}

bool Read(float& percent) noexcept
{
    if (gState.load(std::memory_order_acquire) != State::eReady) return false;
    const float wanted = gWanted.load(std::memory_order_acquire), game = gGame.load(std::memory_order_acquire);
    percent = wanted > 0.0f ? wanted : game;
    return game > 0.0f;
}
bool Exchange(float expected, float wanted) noexcept
{
    float now = 0.0f;
    if (!Read(now) || now != expected || !(wanted > 0.0f) || wanted > 100.0f) return false;
    if (now == wanted) return true;
    if (!(gWanted.load(std::memory_order_acquire) > 0.0f)) gTaken.store(now, std::memory_order_release);
    // Back to what the game had is back to what it has: it may have changed since.
    gWanted.store(wanted == gTaken.load(std::memory_order_acquire) ? 0.0f : wanted, std::memory_order_release);
    if (gWay == Way::eFlag && gPicture.table && !dlss_quality::MemoryTight())
    {
        gWarm = {wanted, 0};
        gComes.store(true, std::memory_order_release);
    }
    else
    {
        gWarm = {};
        gComes.store(false, std::memory_order_release);
        gBeside.store(false, std::memory_order_release);
        gAgain.store(true, std::memory_order_release);
    }
    return true;
}
dlss_quality::EngineScale::Reply Reply() noexcept { return tReply; }
// God of War's own size: DLSS's own answer, or what the game renders at before a pick went over it.
void Told(Size own, Size output) noexcept
{
    if (gWay == Way::eFlag && tInside && own.Valid() && output.Valid())
        gGame.store(static_cast<float>(own.width) * 100.0f / static_cast<float>(output.width), std::memory_order_release);
}
Size SizeOf(Size output, float percent) noexcept;
void Drawn(Size render, Size output) noexcept
{
    if (gState.load(std::memory_order_acquire) == State::eReady && gWay == Way::eFlag && gGame.load(std::memory_order_acquire) == 0.0f
        && gWanted.load(std::memory_order_acquire) == 0.0f && render.Valid() && output.Valid() && render.width <= output.width)
        gGame.store(static_cast<float>(render.width) * 100.0f / static_cast<float>(output.width), std::memory_order_release);
    if (gWarm.percent > 0.0f)
    {
        // Without the game's own word on its size, or with no memory for them beside those in use, the change comes without them. memory.1: for all of them,
        // not for what a larger size takes more: 78 to 92 % took 2.1 GB where 1.2 were left, and the game stood for 0.7 s (27 Dec 2026).
        const bool known = render.Valid() && output.Valid();
        const Size coming = known ? SizeOf(output, gWarm.percent) : Size{};
        const bool beside = known && dlss_quality::HasMemory(dlss_quality::Area(coming) * kPixelBytes);
        if (known && !gWarm.slot) LearnRules(render);
        if (!beside || WarmSome(coming))
        {
            gWarm = {};
            gBeside.store(beside || !known, std::memory_order_release);
            gComes.store(false, std::memory_order_release);
            gAgain.store(true, std::memory_order_release);
        }
    }
}
Size SizeOf(Size output, float percent) noexcept
{
    Levels levels{};
    if (gWay == Way::eLevel)
    {
        std::lock_guard lock(gLevelsMutex);
        levels = gLevels;
    }
    if (Plausible(levels)) return SizeFor(levels, output, percent);
    const auto whole = static_cast<uint32_t>(percent);
    const Size size = static_cast<float>(whole) == percent ? dlss_quality::Scaled(output, whole) : dlss_quality::SizeAt(output, percent, false);
    // God of War draws even ones: at 2573x1447 it drew 2574x1448, which the DLSS made for the former did not take.
    return gWay == Way::eFlag ? Size{(size.width + 1) & ~1u, (size.height + 1) & ~1u} : size;
}

// The Witcher 3 has one size below half of the output, or any.
uint32_t DeepPercent() noexcept
{
    std::lock_guard lock(gLevelsMutex);
    return Deep(gLevels) ? 0 : kDeepPercent;
}

// Every size of The Witcher 3 is there already. God of War makes everything anew, which one frame shows, and DLSS may be gone for a while:
// 1.1 GB for 2228x1254, 400 bytes a pixel.
dlss_quality::EngineScale EngineOf(Way way) noexcept
{
    dlss_quality::EngineScale engine{&Find, &Read, &Exchange};
    engine.name = way == Way::eLevel ? L"the game's resolution level" : L"the game's picture set-up";
    engine.size = &SizeOf;
    engine.reply = &Reply;
    engine.told = &Told;
    engine.drawn = &Drawn;
    engine.fewSizes = way == Way::eFlag;
    engine.roomBytes = way == Way::eFlag ? kPixelBytes : 0;
    engine.onlyWithDlss = true;   // the level is only ours, and the question only asked, with DLSS on
    engine.deepPercent = way == Way::eLevel ? &DeepPercent : nullptr;
    return engine;
}
}

void SetLogCallback(LogCallback callback) noexcept { gLog.store(callback, std::memory_order_release); }
void SetHookInstaller(HookInstaller installer, OriginalReader reader) noexcept
{
    gReader.store(reader, std::memory_order_release);
    gInstaller.store(installer, std::memory_order_release);
}
bool Applies() noexcept { return WayOfGame() != Way::eNone; }
const dlss_quality::EngineScale& Engine() noexcept
{
    static const dlss_quality::EngineScale engine = EngineOf(WayOfGame());
    return engine;
}

#ifdef MFG_DLSS_QUALITY_TESTING
namespace testing
{
dlss_quality::EngineScale Engine(Way way) noexcept { return EngineOf(way); }
void Attach(Way way, void* value, SetUp original) noexcept
{
    gWay = way;
    gValue = value;
    for (auto& each : gOriginals) each.store(nullptr);
    gOriginals[0].store(reinterpret_cast<void*>(original));
    gOurs.store(0);
    gLevels = {};
    gDeepened = {};
    gGame.store(0.0f);
    gWanted.store(0.0f);
    gTaken.store(0.0f);
    gAgain.store(false);
    gComes.store(false);
    gWarm = {};
    gRules = {};
    gLent = {};
    gBeside.store(true);
    gLines.store(0);
    gPicture = {};
    gState.store(State::eReady);
}
uint64_t Call(uint64_t first, uint64_t second) noexcept { return SetUpHook(first, second, 0, 0); }
void AttachLayout(SetUp lowest, SetUp layout) noexcept
{
    gOriginals[3].store(reinterpret_cast<void*>(lowest));
    gOriginals[4].store(reinterpret_cast<void*>(layout));
}
uint64_t CallLayout(Layout* answer, uint32_t width, uint32_t height) noexcept { return LayoutHook(reinterpret_cast<uint64_t>(answer), width, height, 0); }
uint64_t CallLowest(uint32_t kind) noexcept { return LowestHook(kind, 0, 0, 0); }
void AttachPass(uint32_t which, PassOf original) noexcept { gOriginals[which].store(reinterpret_cast<void*>(original)); }
uint64_t CallPass(uint32_t which, void* pass, const void* view) noexcept
{ return RunPass(which, reinterpret_cast<uint64_t>(pass), reinterpret_cast<uint64_t>(view), 3, 4, 5, 6, 7, 8); }
void AttachPicture(const PictureOf& picture) noexcept
{
    gPicture = {picture.table, picture.slots, picture.wait, picture.forget, nullptr, picture.width, picture.height, picture.resized};
    gOriginals[1].store(reinterpret_cast<void*>(picture.swap));
    gOriginals[2].store(reinterpret_cast<void*>(picture.create));
}
uint64_t CallSwap(uint32_t outputWidth, uint32_t outputHeight, uint32_t renderWidth, uint32_t renderHeight) noexcept
{ return SwapHook(outputWidth, outputHeight, renderWidth, renderHeight, 5, 6); }
uint64_t CallCreate(RenderTarget* target) noexcept { return CreateHook(target, nullptr); }
uint32_t KeptTargets() noexcept
{
    uint32_t count = 0;
    for (const Kept& kept : gKept) count += kept.slot != 0;
    return count;
}
uint32_t CameBack() noexcept { return gCameBack; }
void DropTargets() noexcept { DropKept(0); }
}
#endif
}
