// gameprofile.4: see creation_screen.h.
#include "scene_feed/creation_screen.h"
#include "scene_feed/creation_policy.h"
#include "single_module.h"
#include <Windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace scene_feed::creation_screen
{
namespace
{
std::atomic<float*> gOverride{nullptr};
std::atomic<float*> gRatios{nullptr};      // skyrim.2: the width's, with the height's behind it
std::atomic<char*> gHeld{nullptr};         // and the byte that says they were set by hand
std::atomic<const float*> gOffset{nullptr};
std::atomic<uint8_t* const*> gManager{nullptr};   // skyrim.3: the pointer to the image space manager,
std::atomic<uint32_t> gPostpones{0};              // the offset of its byte in it,
std::atomic<bool> gBlurOurs{false};               // and whether the mod changed that
std::atomic<uint64_t> gScreen{0};          // width << 32 | height, as the anti-aliasing pass last had it
std::atomic<float> gWanted{0.0f};
std::atomic<bool> gStarted{false};

void LogLine(const wchar_t* format, ...) noexcept
{
    wchar_t text[512];
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text, std::size(text), _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(text);
}

struct Span { uint8_t* base = nullptr; size_t size = 0; };

// A section of the game's executable as it is mapped.
Span SectionOf(const char* name) noexcept
{
    uint8_t* const image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!image) return {};
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return {};
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return {};
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section)
        if (!std::strncmp(reinterpret_cast<const char*>(section->Name), name, IMAGE_SIZEOF_SHORT_NAME))
            return {image + section->VirtualAddress, section->Misc.VirtualSize};
    return {};
}

bool Allows(const void* address, size_t size, bool write) noexcept
{
    MEMORY_BASIC_INFORMATION memory{};
    if (VirtualQuery(address, &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT
        || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    if (reinterpret_cast<uintptr_t>(address) + size > reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize) return false;
    const DWORD kind = memory.Protect & 0xFF;
    return !write || kind == PAGE_READWRITE || kind == PAGE_WRITECOPY;
}

// skyrim.2: the engine's state by how its frame starts (creation_policy::FindFrameStart).
const char* FindState(const Span& text) noexcept
{
    creation_policy::FrameStartCode code;
    size_t call = 0;
    int64_t object = 0;
    float width = 0.0f, height = 0.0f;
    __try {
        const uint32_t places = creation_policy::FindFrameStart(text.base, text.size, code);
        if (places != 1) return places ? "frame_start_ambiguous" : "ratio_code_not_found";
        const uint32_t calls = creation_policy::FindCalls(text.base, text.size, code.at, call);
        if (calls != 1) return calls ? "frame_start_calls_ambiguous" : "frame_start_call_not_found";
        if (!creation_policy::ObjectOfCall(text.base, call, object)) return "ratio_object_not_found";
        uint8_t* const at = text.base + object;
        if (!Allows(at + code.width, 16, true) || !Allows(at + code.held, 1, true) || !Allows(at + code.lock, 4, false)
            || (reinterpret_cast<uintptr_t>(at + code.width) & 3)) return "ratio_object_not_writable";
        std::memcpy(&width, at + code.width, sizeof(width));
        std::memcpy(&height, at + code.width + 4, sizeof(height));
        int32_t lock = 0;
        std::memcpy(&lock, at + code.lock, sizeof(lock));
        if (!creation_policy::RatiosPlausible(width, height, 0.0f) || lock < 0 || lock > 64 || at[code.held] > 1) return "ratio_values_unexpected";
        gHeld.store(reinterpret_cast<char*>(at + code.held), std::memory_order_release);
        gRatios.store(reinterpret_cast<float*>(at + code.width), std::memory_order_release);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "ratio_fault"; }
    LogLine(L"SCENEFEED_LIVE creation engine: its resolution scale was found in its state (%.3f x %.3f now): DLSS modes render at "
        L"their own size through it, and the engine stretches what DLSS does not fill", double(width), double(height));
    return nullptr;
}

// skyrim.3: the byte that puts the engine's depth of field after its anti-aliasing (creation_policy::FindBlurOrder).
const char* FindBlur() noexcept
{
    const Span text = SectionOf(".text");
    if (!text.base || !text.size || !Allows(text.base, 1, false)) return "no_code";
    creation_policy::BlurOrderCode code;
    __try {
        const uint32_t places = creation_policy::FindBlurOrder(text.base, text.size, code);
        if (places != 1) return places ? "ambiguous" : "not_found";
        uint8_t* const at = text.base + code.manager;
        if (!Allows(at, sizeof(void*), true) || (reinterpret_cast<uintptr_t>(at) & 7)) return "manager_not_readable";
        gPostpones.store(code.flag, std::memory_order_relaxed);
        gManager.store(reinterpret_cast<uint8_t* const*>(at), std::memory_order_release);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "fault"; }
    return nullptr;
}

const char* FindRatios() noexcept
{
    const Span text = SectionOf(".text");
    if (!text.base || !text.size || !Allows(text.base, 1, false)) return "no_code";
    creation_policy::RatioCode code;
    size_t call = 0;
    int64_t object = 0;
    float width = 0.0f, height = 0.0f, over = 0.0f;
    __try {
        const uint32_t places = creation_policy::FindRatioCode(text.base, text.size, code);
        if (places > 1) return "ratio_code_ambiguous";
        if (!places) return FindState(text);
        DWORD64 image = 0;
        const RUNTIME_FUNCTION* const function = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(text.base + code.at), &image, nullptr);
        if (!function) return "ratio_function_not_found";
        const size_t start = size_t(image + function->BeginAddress - reinterpret_cast<DWORD64>(text.base));
        const uint32_t calls = creation_policy::FindCalls(text.base, text.size, start, call);
        if (calls != 1) return calls ? "ratio_calls_ambiguous" : "ratio_call_not_found";
        if (!creation_policy::ObjectOfCall(text.base, call, object)) return "ratio_object_not_found";
        uint8_t* const at = text.base + object;
        if (!Allows(at + code.width, 8, true) || !Allows(at + code.override_, 4, true)
            || (reinterpret_cast<uintptr_t>(at + code.override_) & 3)) return "ratio_object_not_writable";
        std::memcpy(&width, at + code.width, sizeof(width));
        std::memcpy(&height, at + code.height, sizeof(height));
        std::memcpy(&over, at + code.override_, sizeof(over));
        if (!creation_policy::RatiosPlausible(width, height, over)) return "ratio_values_unexpected";
        gOverride.store(reinterpret_cast<float*>(at + code.override_), std::memory_order_release);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "ratio_fault"; }
    LogLine(L"SCENEFEED_LIVE creation engine: its dynamic resolution was found (ratios %.3f x %.3f now): DLSS modes render "
        L"at their own size through it", double(width), double(height));
    return nullptr;
}

bool LookForOffset(creation_policy::OffsetHunt& hunt, const Span& data, uint32_t width, uint32_t height, size_t& found) noexcept
{
    __try { return hunt.Look(reinterpret_cast<const float*>(data.base), data.size / sizeof(float), width, height, found); }
    __except (EXCEPTION_EXECUTE_HANDLER) { hunt.Restart(); return false; }
}

DWORD WINAPI Search(void*) noexcept
{
    // skyrim.1: the offset is looked for all the same. DLSS takes the anti-aliasing's place at the full size with it.
    if (const char* const why = FindRatios())
        LogLine(L"SCENEFEED_LIVE creation engine: its dynamic resolution was not found (%hs): DLSS runs at the game's own size", why);
    // Only this engine's Skyrim has the choice; its Fallout 4 has not (FillsScreen tells them apart as well).
    const char* const blur = FindBlur();
    if (!blur) LogLine(L"SCENEFEED_LIVE creation engine: it can draw its depth of field before its anti-aliasing: it does while DLSS takes that pass");
    else if (FillsScreen()) LogLine(L"SCENEFEED_LIVE creation engine: the order of its depth of field was not found (%hs)", blur);
    const Span data = SectionOf(".data");
    if (!data.base || !Allows(data.base, 1, false)) {
        LogLine(L"SCENEFEED_LIVE creation engine: no data section to look for its camera offset in");
        return 0;
    }
    static creation_policy::OffsetHunt hunt;
    uint64_t screen = 0;
    // Half an hour of looks: the pair moves only in the 3D world. A full look takes about ten milliseconds.
    for (const ULONGLONG until = GetTickCount64() + 30ull * 60 * 1000; GetTickCount64() < until;) {
        Sleep(hunt.count ? 23 : 500);
        const uint64_t now = gScreen.load(std::memory_order_acquire);
        if (now != screen) {
            hunt.Restart();
            screen = now;
        }
        size_t found = 0;
        if (!now || !LookForOffset(hunt, data, uint32_t(now >> 32), uint32_t(now), found)) continue;
        gOffset.store(reinterpret_cast<const float*>(data.base) + found, std::memory_order_release);
        LogLine(L"SCENEFEED_LIVE creation engine: its camera offset was found after %u looks (Halton, eight frames, %ux%u)", hunt.looks,
            unsigned(now >> 32), unsigned(uint32_t(now)));
        return 0;
    }
    LogLine(L"SCENEFEED_LIVE creation engine: its camera offset was not found");
    return 0;
}
}

void Start() noexcept
{
    if (gStarted.exchange(true)) return;
    HMODULE self = nullptr;   // the thread may outlive any other user of the module
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&Search), &self)) return;
    if (const HANDLE thread = CreateThread(nullptr, 0, &Search, nullptr, 0, nullptr)) {
        SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(thread);
    }
}

uint32_t SpeedFps() noexcept { return gStarted.load(std::memory_order_acquire) ? creation_policy::kPhysicsFps : 0u; }

const char* SpeedMod() noexcept
{
    static std::atomic<const char*> found{""};
    static std::atomic<ULONGLONG> next{0};
    if (!SpeedFps()) return "";
    // A script extender loads them before the first frame or not at all; the loader's lock is not taken every frame.
    const ULONGLONG now = GetTickCount64();
    if (!*found.load(std::memory_order_acquire) && now >= next.load(std::memory_order_relaxed)) {
        next.store(now + 2000, std::memory_order_relaxed);
        if (GetModuleHandleW(L"HighFPSPhysicsFix.dll")) found.store("High FPS Physics Fix", std::memory_order_release);
        else if (GetModuleHandleW(L"SSEDisplayTweaks.dll")) found.store("SSE Display Tweaks", std::memory_order_release);
    }
    return found.load(std::memory_order_acquire);
}

bool Engine() noexcept { return gStarted.load(std::memory_order_acquire); }

bool Found() noexcept { return gOverride.load(std::memory_order_acquire) || gRatios.load(std::memory_order_acquire); }

bool FillsScreen() noexcept { return gRatios.load(std::memory_order_acquire) != nullptr; }

void Want(float scale) noexcept
{
    float* const at = gOverride.load(std::memory_order_acquire);
    float* const ratios = gRatios.load(std::memory_order_acquire);
    if (!at && !ratios) return;
    // Never ours so far: the player may use the engine's console.
    if (!(scale >= 0.2f && scale < 1.0f) && gWanted.load() == 0.0f) return;
    const float wanted = scale >= 0.2f && scale < 1.0f ? scale : 1.0f;
    const float before = gWanted.exchange(wanted);
    LONG bits = 0;
    std::memcpy(&bits, &wanted, sizeof(bits));
    if (at) InterlockedExchange(reinterpret_cast<volatile LONG*>(at), bits);
    else {
        // Between two frames, on the thread that presents. The engine keeps the frame before's by itself.
        InterlockedExchange(reinterpret_cast<volatile LONG*>(ratios), bits);
        InterlockedExchange(reinterpret_cast<volatile LONG*>(ratios + 1), bits);
        if (char* const held = gHeld.load(std::memory_order_acquire)) InterlockedExchange8(held, char(wanted != 1.0f));
    }
    if (wanted != before)
        LogLine(L"SCENEFEED_LIVE creation engine: the scene renders at %.4f of the screen's width and height", double(wanted));
}

void BlurFirst(bool on) noexcept
{
    uint8_t* const* const manager = gManager.load(std::memory_order_acquire);
    if (!manager || (!on && !gBlurOurs.load(std::memory_order_relaxed))) return;
    bool changed = false;
    __try {
        uint8_t* const object = *const_cast<uint8_t* const volatile*>(manager);
        if (!object) return;   // the game has none yet, or none any more
        char* const at = reinterpret_cast<char*>(object + gPostpones.load(std::memory_order_relaxed));
        const char now = *const_cast<const volatile char*>(at);
        if (on ? now != 1 : now != 0) {
            // As wanted already: the player's own choice, unless it was the mod's.
            if (!on) gBlurOurs.store(false, std::memory_order_relaxed);
            return;
        }
        InterlockedExchange8(at, char(on ? 0 : 1));
        changed = gBlurOurs.exchange(on, std::memory_order_relaxed) != on;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { gManager.store(nullptr, std::memory_order_release); return; }
    static std::atomic<uint32_t> lines{0};
    if (changed && lines.fetch_add(1, std::memory_order_relaxed) < 20)
        LogLine(on ? L"SCENEFEED_LIVE creation engine: depth of field and its like are drawn before the anti-aliasing, which DLSS takes the place of"
            : L"SCENEFEED_LIVE creation engine: depth of field and its like are where the game has them again");
}

bool Offset(uint32_t width, uint32_t height, float& x, float& y) noexcept
{
    gScreen.store(uint64_t(width) << 32 | height, std::memory_order_release);
    const float* const at = gOffset.load(std::memory_order_acquire);
    if (!at) return false;
    x = const_cast<const volatile float*>(at)[0];
    y = const_cast<const volatile float*>(at)[1];
    return (x == 0.0f && y == 0.0f) || creation_policy::OffsetIndex(x, y, width, height) != 0;
}
}
