#include "fromsoft_fps.h"
#include "fromsoft_fps_policy.h"
#include "single_module.h"
#include "ui_host.h"
#include <Windows.h>
#include <atomic>
#include <cstdarg>
#include <cwchar>
#include <iterator>
#include <new>
#include <string>

namespace fromsoft_fps {
namespace {
constexpr DWORD kWaitSeconds = 120;      // Sekiro's code decrypts within its first seconds
constexpr DWORD kPollMs = 250;

wchar_t gExe[64] = L"game";              // the executable's file name, for the log

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[700]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"FROMSOFT_FPS ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

void NameExecutable() noexcept
{
    wchar_t path[MAX_PATH]{};
    const DWORD count = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!count || count >= MAX_PATH) return;
    const wchar_t* leaf = wcsrchr(path, L'\\');
    wcsncpy_s(gExe, leaf ? leaf + 1 : path, _TRUNCATE);
}

const IMAGE_NT_HEADERS64* Headers(HMODULE image) noexcept
{
    auto* base = reinterpret_cast<const uint8_t*>(image);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return nullptr;
    return nt;
}

bool Readable(const MEMORY_BASIC_INFORMATION& memory, HMODULE image) noexcept
{
    return memory.State == MEM_COMMIT && memory.AllocationBase == image && !(memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        && (memory.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY | PAGE_READONLY
            | PAGE_READWRITE | PAGE_WRITECOPY));
}

// Calls `visit(data, size)` for each readable stretch of the executable's sections, code (`code`) or the rest.
template<class Visit>
void EachRegion(HMODULE image, bool code, Visit visit) noexcept
{
    const auto* nt = Headers(image);
    if (!nt) return;
    auto* base = reinterpret_cast<uint8_t*>(image);
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    for (unsigned s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
        const auto& section = sections[s];
        if (((section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) != code || !section.Misc.VirtualSize) continue;
        uint8_t* at = base + section.VirtualAddress;
        uint8_t* const end = at + section.Misc.VirtualSize;
        while (at < end) {
            MEMORY_BASIC_INFORMATION memory{};
            if (VirtualQuery(at, &memory, sizeof(memory)) != sizeof(memory)) break;
            uint8_t* const regionEnd = static_cast<uint8_t*>(memory.BaseAddress) + memory.RegionSize;
            uint8_t* const stop = regionEnd < end ? regionEnd : end;
            if (Readable(memory, image) && !visit(at, static_cast<size_t>(stop - at))) return;
            at = stop;
        }
    }
}

// The engine's markers in the executable's data (run-time type names are not encrypted).
bool IsEngine(HMODULE image) noexcept
{
    bool flipper = false, fd4 = false;
    EachRegion(image, false, [&](const uint8_t* data, size_t size) {
        flipper = flipper || HasFlipperType(data, size);
        fd4 = fd4 || Find(data, size, "FD4Singleton@") != SIZE_MAX;
        return !(flipper && fd4);
    });
    return flipper && fd4;
}

struct Found { size_t count = 0; uint8_t* at = nullptr; };

template<class Match>
Found Scan(HMODULE image, Match match) noexcept
{
    Found found;
    EachRegion(image, true, [&](uint8_t* data, size_t size) {
        size_t first = 0;
        const size_t count = CountMatches(data, size, match, first);
        if (count && !found.count) found.at = data + first;
        found.count += count;
        return found.count < 2;
    });
    return found;
}

// Every 1/60 s store in the code (up to kMaxTickCandidates), and the frame tick among them (ChooseTick).
struct Ticks
{
    TickCandidate list[kMaxTickCandidates]{};
    uint8_t* at[kMaxTickCandidates]{};
    size_t count = 0, total = 0;
    uint8_t* chosen = nullptr;
};
Ticks FindTicks(HMODULE image) noexcept
{
    Ticks ticks;
    EachRegion(image, true, [&](uint8_t* data, size_t size) {
        for (size_t i = 0; i + kStoreLength <= size; ++i) {
            if (!IsSixtyStore(data + i, size - i)) continue;
            ++ticks.total;
            if (ticks.count == kMaxTickCandidates) continue;
            TickCandidate& candidate = ticks.list[ticks.count];
            candidate.at = ticks.count;
            candidate.pacer = IsPacerStore(data + i, size - i);
            candidate.shape = ShapeAfter(data + i, size - i);
            ticks.at[ticks.count++] = data + i;
        }
        return true;
    });
    if (ticks.total <= kMaxTickCandidates) {
        const size_t chosen = ChooseTick(ticks.list, ticks.count);
        if (chosen != SIZE_MAX) ticks.chosen = ticks.at[chosen];
    }
    return ticks;
}

// Replaces `size` (at most 4) bytes at `at` that must still be `expected`, restores the page protection and reads
// them back. Bytes inside one aligned 8-byte word are swapped with a compare-exchange of that word, so a thread
// running the instruction meanwhile sees the old operand or the new one, never half of each.
bool Patch(uint8_t* at, const void* expected, const void* replacement, size_t size) noexcept
{
    if (!at || !size || size > 4) return false;
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(at, &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT
        || memory.Type != MEM_IMAGE
        || at + size > static_cast<uint8_t*>(memory.BaseAddress) + memory.RegionSize) return false;
    const uintptr_t address = reinterpret_cast<uintptr_t>(at);
    const uintptr_t word = address & ~uintptr_t(7);
    const bool oneWord = address + size <= word + 8;
    uint8_t* const span = oneWord ? reinterpret_cast<uint8_t*>(word) : at;
    const size_t spanSize = oneWord ? 8 : size;
    DWORD previous = 0;
    if (!VirtualProtect(span, spanSize, PAGE_EXECUTE_READWRITE, &previous)) return false;
    bool written = !memcmp(at, expected, size);
    if (written) {
        if (oneWord) {
            LONG64 from = 0;
            memcpy(&from, span, sizeof(from));
            LONG64 to = from;
            memcpy(reinterpret_cast<uint8_t*>(&to) + (address - word), replacement, size);
            written = InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(span), to, from) == from;
        } else {
            memcpy(at, replacement, size);
        }
    }
    DWORD unused = 0;
    const bool restored = VirtualProtect(span, spanSize, previous, &unused) != FALSE;
    FlushInstructionCache(GetCurrentProcess(), span, spanSize);
    return written && restored && !memcmp(at, replacement, size);
}

// A page of our own within reach of a 32-bit displacement from `from`: first above the image, then below it.
float* AllocateNear(HMODULE image, uintptr_t from) noexcept
{
    const auto* nt = Headers(image);
    if (!nt) return nullptr;
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const uintptr_t granularity = system.dwAllocationGranularity ? system.dwAllocationGranularity : 0x10000;
    const uintptr_t reach = 0x7FF00000;   // under 2 GB, with room for the displacement's own end
    const uintptr_t imageStart = reinterpret_cast<uintptr_t>(image);
    const uintptr_t imageEnd = imageStart + nt->OptionalHeader.SizeOfImage;
    const uintptr_t highest = from + reach, lowest = from > reach ? from - reach : granularity;
    const auto tryAt = [&](uintptr_t start) -> float* {
        if (start < lowest || start + 4096 > highest) return nullptr;
        return static_cast<float*>(VirtualAlloc(reinterpret_cast<void*>(start), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    };
    for (uintptr_t at = (imageEnd + granularity - 1) & ~(granularity - 1); at < highest;) {
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reinterpret_cast<void*>(at), &memory, sizeof(memory)) != sizeof(memory)) break;
        const uintptr_t regionStart = reinterpret_cast<uintptr_t>(memory.BaseAddress);
        const uintptr_t regionEnd = regionStart + memory.RegionSize;
        if (memory.State == MEM_FREE) {
            const uintptr_t start = (regionStart + granularity - 1) & ~(granularity - 1);
            if (start + granularity <= regionEnd)
                if (float* page = tryAt(start)) return page;
        }
        if (regionEnd <= at) break;
        at = regionEnd;
    }
    for (uintptr_t at = imageStart > granularity ? imageStart - granularity : 0; at > lowest;) {
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(reinterpret_cast<void*>(at), &memory, sizeof(memory)) != sizeof(memory)) break;
        const uintptr_t regionStart = reinterpret_cast<uintptr_t>(memory.BaseAddress);
        const uintptr_t regionEnd = regionStart + memory.RegionSize;
        if (memory.State == MEM_FREE && regionEnd >= granularity) {
            const uintptr_t start = (regionEnd - granularity) & ~(granularity - 1);
            if (start >= regionStart)
                if (float* page = tryAt(start)) return page;
        }
        if (regionStart <= granularity) break;
        at = regionStart - 1;
    }
    return nullptr;
}

bool ReadFloat(uintptr_t at, float& value) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(reinterpret_cast<void*>(at), &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT
        || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        || at + sizeof(float) > reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize) return false;
    memcpy(&value, reinterpret_cast<const void*>(at), sizeof(value));
    return true;
}

unsigned DisplayRefresh() noexcept
{
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) || mode.dmDisplayFrequency <= 1) return 60;
    return mode.dmDisplayFrequency;
}

// The highest rate the primary display offers at its current resolution (its current rate when nothing else is listed).
unsigned HighestRefresh() noexcept
{
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &current)) return 0;
    unsigned highest = current.dmDisplayFrequency > 1 ? current.dmDisplayFrequency : 0;
    for (DWORD index = 0; index < 4096; ++index) {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(nullptr, index, &mode)) break;
        if (mode.dmPelsWidth == current.dmPelsWidth && mode.dmPelsHeight == current.dmPelsHeight
            && mode.dmDisplayFrequency > highest && mode.dmDisplayFrequency <= kMaximumHertz)
            highest = mode.dmDisplayFrequency;
    }
    return highest;
}

std::atomic<unsigned> gFullscreenHertz{0};

unsigned long long Rva(HMODULE image, const void* at) noexcept
{
    return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(at) - reinterpret_cast<uintptr_t>(image));
}

struct Request { unsigned fps = 60; const char* source = ""; unsigned display = 0; };

// What the speed fix changed, to put it back if the frame limit then cannot be raised.
struct SpeedFix { uint8_t* displacement = nullptr; int32_t original = 0, replaced = 0; float* cave = nullptr; };

// The speed fix, where the game has one: the mulss pointed at a float of ours. False: the frame limit must stay.
bool ApplySpeedFix(HMODULE image, unsigned fps, SpeedFix& applied) noexcept
{
    applied = SpeedFix{};
    const Found speed = Scan(image, [](const uint8_t* p, size_t n) { return IsSpeedFix(p, n); });
    if (!speed.count) return true;   // none in this game (Elden Ring): nothing to keep in step
    if (speed.count > 1) {
        Log(L"frame limit left at 60: %zu speed-fix sites in %ls (exactly one needed)", speed.count, gExe);
        return false;
    }
    float stock = 0.0f;
    if (!ReadFloat(SpeedTarget(speed.at), stock) || stock != kSpeedFixDefault) {
        Log(L"frame limit left at 60: the speed fix at %ls+0x%llX reads %.4f, not the stock %.1f", gExe, Rva(image, speed.at),
            double(stock), double(kSpeedFixDefault));
        return false;
    }
    float* const cave = AllocateNear(image, reinterpret_cast<uintptr_t>(speed.at));
    int32_t displacement = 0, original = 0;
    memcpy(&original, speed.at + kSpeedDisplacement, sizeof(original));
    if (!cave || !SpeedDisplacement(speed.at, reinterpret_cast<uintptr_t>(cave), displacement)) {
        if (cave) VirtualFree(cave, 0, MEM_RELEASE);
        Log(L"frame limit left at 60: no memory within reach of the speed fix at %ls+0x%llX", gExe, Rva(image, speed.at));
        return false;
    }
    const float value = SpeedFixFor(fps);
    *cave = value;
    if (!Patch(speed.at + kSpeedDisplacement, &original, &displacement, sizeof(displacement))) {
        VirtualFree(cave, 0, MEM_RELEASE);
        Log(L"frame limit left at 60: the speed fix at %ls+0x%llX could not be changed", gExe, Rva(image, speed.at));
        return false;
    }
    Log(L"speed fix %.1f -> %.4f for %u fps (the mulss at %ls+0x%llX now reads a float of ours)", double(stock),
        double(value), fps, gExe, Rva(image, speed.at + kSpeedMulss));
    applied.displacement = speed.at + kSpeedDisplacement;
    applied.original = original;
    applied.replaced = displacement;
    applied.cave = cave;
    return true;
}

void ApplyRefreshLock(HMODULE image, unsigned display) noexcept
{
    const Found lock = Scan(image, [](const uint8_t* p, size_t n) { return IsRefreshLock(p, n); });
    if (!lock.count) return;   // none in this game: the swap chain proxy still raises 60 Hz fullscreen modes
    if (lock.count != 1) {
        Log(L"60 Hz fullscreen lock left in place: %zu matches in %ls (exactly one needed); fullscreen modes get %u Hz "
            L"from the swap chain proxy instead", lock.count, gExe, display);
    } else if (!UsableHertz(display)) {
        Log(L"60 Hz fullscreen lock left in place at %ls+0x%llX: the display offers %u Hz at most", gExe,
            Rva(image, lock.at), display);
    } else {
        const uint32_t sixty = 60, hertz = display;
        Log(Patch(lock.at + kLockNumerator, &sixty, &hertz, sizeof(hertz))
                ? L"fullscreen refresh 60/1 -> %u/1 Hz at %ls+0x%llX (the display's highest rate at its resolution)"
                : L"60 Hz fullscreen lock left in place: the code for %u Hz at %ls+0x%llX could not be changed",
            display, gExe, Rva(image, lock.at));
    }
}

// Waits until the frame tick is found the same way in two scans in a row (the code may still be decrypting), then
// applies the speed fix, the frame limit and the refresh lock, in that order.
DWORD WINAPI Unlock(void* parameter)
try {
    const Request request = *static_cast<const Request*>(parameter);
    delete static_cast<Request*>(parameter);
    const HMODULE image = GetModuleHandleW(nullptr);
    Ticks ticks;
    uint8_t* last = nullptr;
    bool steady = false;
    const ULONGLONG started = GetTickCount64();
    while (GetTickCount64() - started < kWaitSeconds * 1000ull) {
        ticks = FindTicks(image);
        if (ticks.chosen && ticks.chosen == last) { steady = true; break; }
        last = ticks.chosen;
        Sleep(kPollMs);
    }
    if (!steady) {
        wchar_t found[400]{};
        size_t used = 0;
        for (size_t i = 0; i < ticks.count && i < 6 && used + 64 < std::size(found); ++i) {
            const int written = swprintf_s(found + used, std::size(found) - used, L"%ls+0x%llX(%hs,%hs) ", gExe,
                Rva(image, ticks.at[i]), ticks.list[i].pacer ? "rbx" : "other", ShapeName(ticks.list[i].shape));
            if (written > 0) used += size_t(written);
        }
        Log(L"frame limit left at 60: after %u s, no single frame-time store among %zu stores of 1/60 s in %ls (an "
            L"unknown game version, code still encrypted, or already changed): %ls", unsigned(kWaitSeconds), ticks.total,
            gExe, used ? found : L"none");
        return 0;
    }
    SpeedFix speedFix;
    if (!ApplySpeedFix(image, request.fps, speedFix)) return 0;
    uint8_t* const immediate = ticks.chosen + kTickImmediate;
    const uint32_t from = Read32(immediate), to = FrameTimeBits(request.fps);
    if (Patch(immediate, &from, &to, sizeof(to)))
        Log(L"frame limit 60 -> %u fps (%hs; frame time 0x%08X -> 0x%08X at %ls+0x%llX, %hs after it; %zu stores of 1/60 s "
            L"in the code), found %llu ms after start", request.fps, request.source, from, to, gExe, Rva(image, immediate),
            ShapeName(ShapeAfter(ticks.chosen, kStoreLength + 3)), ticks.total, GetTickCount64() - started);
    else {
        // The speed fix belongs to the raised limit: at 60 fps the stock 30.0 goes back (our float stays allocated,
        // in case a thread is still reading through the old displacement).
        const bool restored = !speedFix.displacement
            || Patch(speedFix.displacement, &speedFix.replaced, &speedFix.original, sizeof(speedFix.original));
        Log(L"frame limit left at 60: the store at %ls+0x%llX could not be changed%ls", gExe, Rva(image, immediate),
            !speedFix.displacement ? L"" : restored ? L" (speed fix put back)" : L" (the speed fix could not be put back)");
    }
    ApplyRefreshLock(image, request.display);
    return 0;
} catch (...) {
    return 0;
}
}  // namespace

void Apply() noexcept
try {
    static std::atomic<bool> applied{false};
    if (applied.exchange(true)) return;
    const HMODULE image = GetModuleHandleW(nullptr);
    if (!IsEngine(image)) return;
    NameExecutable();
    const std::wstring path = standalone_ui::SettingsPath("RTX40MFG-UI.ini");
    enum class Setting { eOn, eOff, eInvalid, eMissing };
    Setting unlock = standalone_ui::ReadOnOff(L"FromSoftware", L"FpsUnlock", path.c_str(), Setting::eMissing);
    if (unlock == Setting::eMissing) unlock = standalone_ui::ReadOnOff(L"EldenRing", L"FpsUnlock", path.c_str(), Setting::eMissing);
    if (unlock == Setting::eOff) {
        Log(L"off ([FromSoftware] FpsUnlock=0): %ls keeps its 60 fps limit", gExe);
        return;
    }
    UINT asked = path.empty() ? 0 : GetPrivateProfileIntW(L"FromSoftware", L"FrameRateLimit", 0, path.c_str());
    const char* source = "[FromSoftware] FrameRateLimit";
    if (!asked && !path.empty()) {
        asked = GetPrivateProfileIntW(L"EldenRing", L"FrameRateLimit", 0, path.c_str());
        source = "[EldenRing] FrameRateLimit";
    }
    auto* request = new (std::nothrow) Request;
    if (!request) return;
    request->fps = ClampFps(asked ? asked : DisplayRefresh());
    request->source = asked ? source : "the display's refresh rate";
    // The swap chain proxy's backstop for 60 Hz fullscreen modes needs the rate before the game's first mode change.
    request->display = HighestRefresh();
    if (UsableHertz(request->display)) gFullscreenHertz.store(request->display, std::memory_order_release);
    Log(L"%ls runs FromSoftware's engine: looking for its frame limit (%u fps wanted)", gExe, request->fps);
    const HANDLE thread = CreateThread(nullptr, 0, &Unlock, request, 0, nullptr);
    if (!thread) {
        delete request;
        Log(L"frame limit left at 60: the thread that looks for it could not start (%lu)", GetLastError());
        return;
    }
    CloseHandle(thread);
} catch (...) {}

unsigned FullscreenRefresh() noexcept
{
    return gFullscreenHertz.load(std::memory_order_acquire);
}
}  // namespace fromsoft_fps
