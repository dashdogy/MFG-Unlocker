#include "unreal_scale.h"
#include "unreal_scale_policy.h"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>

namespace unreal_scale
{
namespace
{
using namespace unreal_scale_policy;

constexpr size_t kNames = 8, kCandidates = 1024, kSlots = 32;   // Subnautica 2: 1 name, 41 objects
constexpr size_t kMaxFunctionBytes = 0x4000;
constexpr uint32_t kMaxLooks = 120;            // while the engine has not made the variable

std::atomic<LogCallback> gLog{nullptr};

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

enum class State : uint32_t { eNew, eWaiting, eFound, eNever };
std::mutex gMutex;                             // the search

struct Variable
{
    const wchar_t* const name;
    const size_t characters;
    const bool real;                           // float, or int32
    std::atomic<State> state{State::eNew};
    // Written by the search before `state` says found.
    uintptr_t object = 0, vtable = 0, value = 0;
    // Under gMutex.
    std::array<uintptr_t, kCandidates> candidates{};
    size_t candidateCount = 0;
    uint32_t looks = 0;

    bool Fits(uint32_t bits) const noexcept
    {
        float number = 0.0f;
        std::memcpy(&number, &bits, sizeof(number));
        return real ? Plausible(number) : PlausibleMethod(static_cast<int32_t>(bits));
    }
};
constexpr wchar_t kScaleName[] = L"r.ScreenPercentage", kBuffersName[] = L"r.SceneRenderTargetResizeMethod";
Variable gScale{kScaleName, std::size(kScaleName) - 1, true};
Variable gBuffers{kBuffersName, std::size(kBuffersName) - 1, false};

// KeepBuffers: the game's own setting while ours is in place.
std::mutex gBuffersMutex;
bool gBuffersHeld = false;
uint32_t gBuffersOriginal = 0;

bool CopyGuarded(void* to, uintptr_t from, size_t size) noexcept
{
    __try
    {
        std::memcpy(to, reinterpret_cast<const void*>(from), size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct Image
{
    struct Section { uintptr_t begin = 0; size_t size = 0; bool code = false, writable = false; };
    uintptr_t base = 0;
    size_t size = 0;
    std::array<Section, 32> sections{};
    size_t count = 0;

    bool Contains(uintptr_t address, size_t bytes = 1) const noexcept
    { return address >= base && address - base < size && bytes <= size - (address - base); }
    const Section* Find(uintptr_t address, size_t bytes) const noexcept
    {
        for (size_t i = 0; i != count; ++i)
            if (address >= sections[i].begin && address - sections[i].begin < sections[i].size
                && bytes <= sections[i].size - (address - sections[i].begin)) return &sections[i];
        return nullptr;
    }
};

bool OpenImage(HMODULE module, Image& image) noexcept
{
    __try
    {
        const auto base = reinterpret_cast<uintptr_t>(module);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
        image.base = base;
        image.size = nt->OptionalHeader.SizeOfImage;
        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i != nt->FileHeader.NumberOfSections && image.count != image.sections.size(); ++i, ++section)
        {
            if (!section->Misc.VirtualSize || section->VirtualAddress >= image.size
                || section->Misc.VirtualSize > image.size - section->VirtualAddress
                || !(section->Characteristics & IMAGE_SCN_MEM_READ)) continue;
            auto& out = image.sections[image.count++];
            out.begin = base + section->VirtualAddress;
            out.size = section->Misc.VirtualSize;
            out.code = (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
            out.writable = (section->Characteristics & IMAGE_SCN_MEM_WRITE) != 0;
        }
        return image.count != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct Names
{
    std::array<uintptr_t, kNames> at{};
    size_t count = 0;
    bool Has(uintptr_t address) const noexcept
    {
        for (size_t i = 0; i != count; ++i) if (at[i] == address) return true;
        return false;
    }
};

bool FindNames(const Image::Section& section, const Variable& variable, Names& names) noexcept
{
    __try
    {
        FindText({reinterpret_cast<const uint8_t*>(section.begin), section.size}, variable.name, variable.characters,
            [&](size_t at) noexcept { if (names.count != names.at.size()) names.at[names.count++] = section.begin + at; });
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void AddCandidate(const Image& image, Variable& variable, uintptr_t address) noexcept
{
    const auto* section = (address & 7) == 0 ? image.Find(address, sizeof(AutoVariable)) : nullptr;
    if (!section || !section->writable) return;
    for (size_t i = 0; i != variable.candidateCount; ++i) if (variable.candidates[i] == address) return;
    if (variable.candidateCount != variable.candidates.size()) variable.candidates[variable.candidateCount++] = address;
}

// The function around a load of the name, and every static object it takes the address of.
void AddFrom(const Image& image, Variable& variable, uintptr_t load) noexcept
{
    DWORD64 base = 0;
    const auto* function = RtlLookupFunctionEntry(static_cast<DWORD64>(load), &base, nullptr);
    if (!function || base != image.base || function->EndAddress <= function->BeginAddress
        || function->EndAddress - function->BeginAddress > kMaxFunctionBytes) return;
    const uintptr_t begin = image.base + function->BeginAddress;
    const size_t size = function->EndAddress - function->BeginAddress;
    if (!image.Find(begin, size)) return;
    FindLoads({reinterpret_cast<const uint8_t*>(begin), size}, [&](int64_t target) noexcept
    { AddCandidate(image, variable, begin + static_cast<uintptr_t>(target)); });
}

bool FindCandidates(const Image& image, const Image::Section& section, const Names& names, Variable& variable) noexcept
{
    __try
    {
        FindNameLoads({reinterpret_cast<const uint8_t*>(section.begin), section.size}, [&](size_t at, int64_t target) noexcept
        { if (names.Has(section.begin + static_cast<uintptr_t>(target))) AddFrom(image, variable, section.begin + at); });
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Private, committed, read-write: the heap.
bool OnHeap(uintptr_t address, size_t bytes) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    if (!address || VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory)) return false;
    const uintptr_t offset = address - reinterpret_cast<uintptr_t>(memory.BaseAddress);
    return memory.State == MEM_COMMIT && memory.Type == MEM_PRIVATE && memory.Protect == PAGE_READWRITE
        && memory.RegionSize >= bytes && offset <= memory.RegionSize - bytes;
}

enum class Look : uint32_t { eNo, eEmpty, eYes };

// Whether a static object is the variable's TAutoConsoleVariable<float> or <int32>.
Look Judge(const Image& image, const Variable& wanted, uintptr_t address, uintptr_t& variable, uintptr_t& vtable,
    uintptr_t& value, int32_t& offset) noexcept
{
    AutoVariable object{};
    if (!CopyGuarded(&object, address, sizeof(object))) return Look::eNo;
    if (!object.vtable && !object.variable && !object.value) return Look::eEmpty;
    if (!object.variable || !object.value || !image.Contains(static_cast<uintptr_t>(object.vtable), 8)
        || (object.variable & 7) || !OnHeap(static_cast<uintptr_t>(object.variable), 32)) return Look::eNo;
    uint64_t table = 0;
    if (!CopyGuarded(&table, static_cast<uintptr_t>(object.variable), sizeof(table)) || (table & 7)
        || !image.Contains(static_cast<uintptr_t>(table), kSlots * 8)) return Look::eNo;
    std::array<Function, kSlots> functions{};
    for (size_t slot = 0; slot != kSlots; ++slot)
    {
        uint64_t code = 0;
        if (!CopyGuarded(&code, static_cast<uintptr_t>(table) + slot * 8, sizeof(code))) return Look::eNo;
        const auto* section = image.Find(static_cast<uintptr_t>(code), kCodeBytes);
        // The table ended: what follows is not a function, and may be another class. An empty entry fits no rule.
        if (!section || !section->code) break;
        CopyGuarded(functions[slot].code, static_cast<uintptr_t>(code), kCodeBytes);
    }
    offset = ValueOffset(functions.data(), functions.size());
    if (offset < 0 || object.value != object.variable + static_cast<uint32_t>(offset)
        || !OnHeap(static_cast<uintptr_t>(object.value), 8)) return Look::eNo;
    uint32_t pair[2]{};
    if (!CopyGuarded(pair, static_cast<uintptr_t>(object.value), sizeof(pair)) || !wanted.Fits(pair[0]) || !wanted.Fits(pair[1]))
        return Look::eNo;
    variable = static_cast<uintptr_t>(object.variable);
    vtable = static_cast<uintptr_t>(table);
    value = static_cast<uintptr_t>(object.value);
    return Look::eYes;
}

double Milliseconds(const LARGE_INTEGER& began) noexcept
{
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart
        ? static_cast<double>(now.QuadPart - began.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart) : 0.0;
}

// Under gMutex.
State LookFor(Variable& wanted) noexcept
{
    Image image{};
    if (!OpenImage(GetModuleHandleW(nullptr), image)) return State::eNever;
    LARGE_INTEGER began{};
    QueryPerformanceCounter(&began);
    if (wanted.state.load(std::memory_order_acquire) == State::eNew)
    {
        Names names{};
        for (size_t i = 0; i != image.count; ++i)
            if (!image.sections[i].code) FindNames(image.sections[i], wanted, names);
        if (!names.count) return State::eNever;   // not an Unreal game, or one in several modules
        for (size_t i = 0; i != image.count; ++i)
            if (image.sections[i].code) FindCandidates(image, image.sections[i], names, wanted);
        Log(L"Unreal render scale: %ls is named in the game's executable, %zu static objects to look at (%.0f ms)",
            wanted.name, wanted.candidateCount, Milliseconds(began));
        if (!wanted.candidateCount) return State::eNever;
    }
    ++wanted.looks;
    size_t found = 0;
    bool empty = false;
    uintptr_t variable = 0, vtable = 0, value = 0;
    int32_t offset = 0;
    for (size_t i = 0; i != wanted.candidateCount; ++i)
    {
        uintptr_t v = 0, t = 0, p = 0;
        int32_t o = 0;
        const Look look = Judge(image, wanted, wanted.candidates[i], v, t, p, o);
        empty |= look == Look::eEmpty;
        if (look != Look::eYes || (found && v == variable)) continue;
        ++found;
        variable = v; vtable = t; value = p; offset = o;
    }
    if (found == 1)
    {
        wanted.object = variable;
        wanted.vtable = vtable;
        wanted.value = value;
        uint32_t bits = 0;
        float number = 0.0f;
        CopyGuarded(&bits, value, sizeof(bits));
        std::memcpy(&number, &bits, sizeof(number));
        Log(L"Unreal render scale: %ls found, %.3f, its value at +%d of the variable", wanted.name,
            wanted.real ? static_cast<double>(number) : static_cast<double>(static_cast<int32_t>(bits)), offset);
        return State::eFound;
    }
    if (found > 1 || !empty || wanted.looks >= kMaxLooks)
    {
        Log(L"Unreal render scale: %ls left alone, %zu objects fit (one is needed)", wanted.name, found);
        return State::eNever;
    }
    return State::eWaiting;
}

// Under gMutex.
State Advance(Variable& variable) noexcept
{
    State state = variable.state.load(std::memory_order_acquire);
    if (state != State::eNew && state != State::eWaiting) return state;
    state = LookFor(variable);
    variable.state.store(state, std::memory_order_release);
    return state;
}

bool ReadBits(const Variable& variable, uint32_t& bits) noexcept
{
    if (variable.state.load(std::memory_order_acquire) != State::eFound) return false;
    uint64_t table = 0;
    uint32_t pair[2]{};
    // Its class says it is still the same variable. The engine keeps it for the process.
    if (!CopyGuarded(&table, variable.object, sizeof(table)) || table != variable.vtable
        || !CopyGuarded(pair, variable.value, sizeof(pair)) || pair[0] != pair[1] || !variable.Fits(pair[0])) return false;
    bits = pair[0];
    return true;
}

bool ExchangeBits(const Variable& variable, uint32_t expected, uint32_t wanted) noexcept
{
    uint32_t current = 0;
    if (!ReadBits(variable, current) || current != expected || !variable.Fits(wanted) || (variable.value & 7)
        || !OnHeap(variable.value, 8)) return false;
    const auto pairOf = [](uint32_t bits) noexcept { return static_cast<LONG64>((static_cast<uint64_t>(bits) << 32) | bits); };
    __try
    {
        auto* const pair = reinterpret_cast<volatile LONG64*>(variable.value);
        return InterlockedCompareExchange64(pair, pairOf(wanted), pairOf(expected)) == pairOf(expected);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
}

void SetLogCallback(LogCallback callback) noexcept { gLog.store(callback, std::memory_order_release); }

bool Find() noexcept
{
    const auto settled = [](State state) noexcept { return state == State::eFound || state == State::eNever; };
    const State known = gScale.state.load(std::memory_order_acquire);
    if (settled(known) && (known == State::eNever || settled(gBuffers.state.load(std::memory_order_acquire))))
        return known == State::eFound;
    std::lock_guard lock(gMutex);
    if (Advance(gScale) != State::eFound) return false;
    // Optional: without it a new scale works too, with the engine's stalls. The engine may make it later than the scale.
    Advance(gBuffers);
    return true;
}

bool Read(float& percent) noexcept
{
    uint32_t bits = 0;
    if (!ReadBits(gScale, bits)) return false;
    std::memcpy(&percent, &bits, sizeof(percent));
    return true;
}

bool Exchange(float expected, float wanted) noexcept
{
    uint32_t before = 0, after = 0;
    std::memcpy(&before, &expected, sizeof(before));
    std::memcpy(&after, &wanted, sizeof(after));
    return ExchangeBits(gScale, before, after);
}

void KeepBuffers(bool keep) noexcept
{
    std::lock_guard lock(gBuffersMutex);
    if (keep == gBuffersHeld) return;
    constexpr uint32_t ours = static_cast<uint32_t>(kBuffersKeepLargest);
    uint32_t current = 0;
    if (!ReadBits(gBuffers, current)) return;
    if (!keep)
    {
        gBuffersHeld = false;
        if (current == ours) ExchangeBits(gBuffers, ours, gBuffersOriginal);
        return;
    }
    if (current == ours || !ExchangeBits(gBuffers, current, ours)) return;
    gBuffersOriginal = current;
    gBuffersHeld = true;
}

const dlss_quality::EngineScale& Engine() noexcept
{
    static const dlss_quality::EngineScale engine{&Find, &Read, &Exchange, L"Unreal Engine's r.ScreenPercentage", &KeepBuffers};
    return engine;
}
}
