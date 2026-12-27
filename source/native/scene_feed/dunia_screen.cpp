// dunia.1: see dunia_screen.h.
#include "scene_feed/dunia_screen.h"
#include "scene_feed/dunia_policy.h"
#include "single_module.h"
#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>

namespace scene_feed::dunia_screen
{
namespace
{
struct Route
{
    uint8_t* const* settings = nullptr;   // the engine's pointer to its settings
    dunia_policy::Setter fields;
    void (*update)(void* settings) = nullptr;
};
Route gRoute;
std::atomic<bool> gFound{false}, gStarted{false};
std::atomic<float> gApplied{0.0f};

// One ask of the main thread at a time.
std::mutex gMutex;
dunia_policy::AskGate gGate;
HWND gWindow = nullptr;
HHOOK gHook = nullptr;
DWORD gThread = 0;
UINT gMessage = 0;
float gWanted = 0.0f;
bool gPending = false, gRunning = false;
const char* gWhy = "";

void LogLine(const wchar_t* format, ...) noexcept
{
    wchar_t text[512];
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text, std::size(text), _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(text);
}

// Every page of it committed and readable, or writable data.
bool Allows(const void* address, size_t size, bool write) noexcept
{
    const auto* at = static_cast<const uint8_t*>(address);
    for (const uint8_t* const end = at + size; at < end;) {
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(at, &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT
            || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        const DWORD kind = memory.Protect & 0xFF;
        if (kind == PAGE_EXECUTE || (write && kind != PAGE_READWRITE && kind != PAGE_WRITECOPY)) return false;
        at = static_cast<const uint8_t*>(memory.BaseAddress) + memory.RegionSize;
    }
    return true;
}

// The engine's own code, in readable stretches: executable and not writable. A protector's section, much larger, is both.
template<class Visit> void Code(uint8_t* image, const IMAGE_NT_HEADERS64* nt, Visit visit) noexcept
{
    const uint32_t size = nt->OptionalHeader.SizeOfImage;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
        if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE) || (section->Characteristics & IMAGE_SCN_MEM_WRITE)
            || section->VirtualAddress >= size) continue;
        const uint32_t end = section->VirtualAddress + (std::min)(uint32_t(section->Misc.VirtualSize), uint32_t(size - section->VirtualAddress));
        for (uint32_t at = section->VirtualAddress, from = at; at < end;) {
            MEMORY_BASIC_INFORMATION memory{};
            if (VirtualQuery(image + at, &memory, sizeof(memory)) != sizeof(memory)) return;
            const uint64_t stop = uint64_t(static_cast<uint8_t*>(memory.BaseAddress) + memory.RegionSize - image);
            const uint32_t next = stop < end ? uint32_t(stop) : end;
            const bool readable = memory.State == MEM_COMMIT && !(memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))
                && (memory.Protect & 0xFF) != PAGE_EXECUTE;
            if (!readable && at > from) visit(dunia_policy::Span{image + from, at - from, from});
            if (readable && next == end) visit(dunia_policy::Span{image + from, next - from, from});
            if (!readable) from = next;
            at = next;
        }
    }
}

const char* Find(uint8_t* image, Route& route) noexcept
{
    __try {
        const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return "no_image";
        const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return "no_image";
        const uint32_t size = nt->OptionalHeader.SizeOfImage;
        dunia_policy::Apply apply;
        uint32_t applies = 0;
        Code(image, nt, [&](const dunia_policy::Span& span) {
            dunia_policy::Apply here;
            if (const uint32_t count = dunia_policy::FindApply(span, here)) { applies += count; apply = here; }
        });
        if (applies != 1) return applies ? "scale_code_ambiguous" : "scale_code_not_found";
        const auto inside = [&](uint32_t rva, uint32_t bytes) { return rva && rva < size && bytes <= size - rva; };
        // Behind a jump or two of the linker's.
        const auto behind = [&](uint32_t rva) {
            for (int jumps = 0; jumps < 3 && inside(rva, 5) && Allows(image + rva, 5, false) && image[rva] == 0xE9; ++jumps)
                rva = dunia_policy::Target({image + rva, 5, rva}, 1);
            return rva;
        };
        const uint32_t setter = behind(apply.setter), update = behind(apply.update);
        if (!inside(setter, dunia_policy::kSetterSize) || !Allows(image + setter, dunia_policy::kSetterSize, false)
            || !dunia_policy::ReadSetter(image + setter, dunia_policy::kSetterSize, route.fields)) return "setter_unexpected";
        dunia_policy::Update signals;
        if (!inside(update, dunia_policy::kUpdateSize) || !Allows(image + update, dunia_policy::kUpdateSize, false)
            || !dunia_policy::ReadUpdate({image + update, dunia_policy::kUpdateSize, update}, signals)) return "update_unexpected";
        DWORD64 base = 0;
        const RUNTIME_FUNCTION* const function = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(image + update), &base, nullptr);
        if (!function || base != reinterpret_cast<DWORD64>(image) || function->BeginAddress != update) return "update_no_function";
        if (!inside(apply.settings, 8) || !Allows(image + apply.settings, 8, false)) return "settings_not_readable";
        route.settings = reinterpret_cast<uint8_t* const*>(image + apply.settings);
        route.update = reinterpret_cast<void (*)(void*)>(image + update);
        return nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "fault"; }
}

// The engine's settings as they are now. Null: there and as expected, or the reason.
const char* Settings(const Route& route, uint8_t*& settings) noexcept
{
    settings = *const_cast<uint8_t* const volatile*>(route.settings);
    if (!settings) return "no_settings_yet";
    const dunia_policy::Setter& at = route.fields;
    return Allows(settings + at.saved, 4, false) && Allows(settings + at.mode, at.height + 4 - at.mode, true) ? nullptr : "settings_not_writable";
}
template<class T> T Read(const uint8_t* at) noexcept
{
    T value{};
    std::memcpy(&value, at, sizeof(value));
    return value;
}

const char* Check(const Route& route) noexcept
{
    __try {
        uint8_t* settings = nullptr;
        if (const char* const why = Settings(route, settings)) return why;
        const dunia_policy::Setter& at = route.fields;
        return dunia_policy::Plausible(Read<float>(settings + at.saved), Read<float>(settings + at.width), Read<float>(settings + at.height),
            Read<uint32_t>(settings + at.mode)) ? nullptr : "values_unexpected";
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "fault"; }
}

DWORD WINAPI Search(void*) noexcept
{
    // The engine's DLL by the name the card knows it by; the executable links it.
    uint8_t* const image = reinterpret_cast<uint8_t*>(GetModuleHandleW(L"FC_m64.dll"));
    Route route;
    const char* why = image ? Find(image, route) : "no_engine_dll";
    if (!why) {
        // The objects are made while the game starts.
        for (int look = 0; look < 240 && (why = Check(route)) != nullptr; ++look) Sleep(500);
    }
    if (why) {
        LogLine(L"SCENEFEED_LIVE dunia: its resolution scale was not found (%hs): DLSS runs at the game's own size", why);
        return 0;
    }
    gRoute = route;
    gFound.store(true, std::memory_order_release);
    LogLine(L"SCENEFEED_LIVE dunia: its resolution scale was found (settings +0x%X, +0x%X, +0x%X, mode +0x%X): DLSS modes render at "
        L"their own size through it", route.fields.saved, route.fields.width, route.fields.height, route.fields.mode);
    return 0;
}

// Whether the live values are `scale`'s. What cannot be read is not asked about again.
bool Holds(const Route& route, float scale) noexcept
{
    __try {
        uint8_t* settings = nullptr;
        if (Settings(route, settings)) return true;
        const dunia_policy::Setter& at = route.fields;
        return Read<float>(settings + at.width) == scale && Read<float>(settings + at.height) == scale
            && Read<uint32_t>(settings + at.mode) == dunia_policy::ModeOf(scale);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

// On the main thread: the live values as the engine's setter writes them, then its own update of the settings.
const char* Tell(const Route& route, float scale, float& written) noexcept
{
    __try {
        uint8_t* settings = nullptr;
        if (const char* const why = Settings(route, settings)) return why;
        const dunia_policy::Setter& at = route.fields;
        written = scale > 0.0f ? scale : Read<float>(settings + at.saved);
        if (!(written >= 0.1f && written <= 2.0f)) return "saved_scale_unexpected";
        const uint32_t mode = dunia_policy::ModeOf(written);
        std::memcpy(settings + at.width, &written, sizeof(written));
        std::memcpy(settings + at.height, &written, sizeof(written));
        std::memcpy(settings + at.mode, &mode, sizeof(mode));
        route.update(settings);
        return nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "fault"; }
}

// Under gMutex.
void UnhookLocked() noexcept
{
    if (gHook) UnhookWindowsHookEx(gHook);
    gHook = nullptr;
    gThread = 0;
    gPending = false;
}

LRESULT CALLBACK GetMessageHook(int code, WPARAM wParam, LPARAM lParam) noexcept
{
    HHOOK hook = nullptr;
    bool ours = false;
    float scale = 0.0f;
    {
        std::lock_guard lock(gMutex);
        hook = gHook;
        MSG* const message = reinterpret_cast<MSG*>(lParam);
        if (code == HC_ACTION && wParam == PM_REMOVE && message && gMessage && message->message == gMessage) {
            message->message = WM_NULL;   // the game's window sees nothing of it
            ours = gPending;
            scale = gWanted;
            if (ours) gRunning = true;
            gPending = false;
        }
    }
    const LRESULT result = CallNextHookEx(hook, code, wParam, lParam);
    if (!ours) return result;
    // Nothing is held across the engine's call.
    float written = 0.0f;
    const char* const why = Tell(gRoute, scale, written);
    {
        std::lock_guard lock(gMutex);
        gRunning = false;
        gGate.Done(!why);
        gWhy = why ? why : "";
        if (!why) gApplied.store(scale, std::memory_order_release);
        UnhookLocked();
    }
    if (why) LogLine(L"SCENEFEED_LIVE dunia: the scene's size could not be asked for (%hs)", why);
    else LogLine(L"SCENEFEED_LIVE dunia: the game was told to render its scene at %.4f of the output's width and height%hs (main thread %lu)",
        double(written), scale == 0.0f ? ", the player's own setting" : "", GetCurrentThreadId());
    return result;
}

// Under gMutex: the ask goes to the thread of the game's window.
const char* PostLocked() noexcept
{
    const DWORD thread = gWindow ? GetWindowThreadProcessId(gWindow, nullptr) : 0;
    if (!thread) return "no_window";
    if (!gMessage) gMessage = RegisterWindowMessageW(L"RTXMFG.SceneFeed.DuniaScale");
    if (!gMessage) return "no_message";
    if (gHook && gThread != thread) UnhookLocked();
    if (!gHook) {
        gHook = SetWindowsHookExW(WH_GETMESSAGE, &GetMessageHook, nullptr, thread);
        gThread = gHook ? thread : 0;
    }
    if (!gHook) return "hook_refused";
    gPending = true;
    if (PostMessageW(gWindow, gMessage, 0, 0)) return nullptr;
    UnhookLocked();
    return "post_failed";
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

bool Found() noexcept { return gFound.load(std::memory_order_acquire); }

float Applied() noexcept { return gApplied.load(std::memory_order_acquire); }

void Want(float scale, HWND window) noexcept
{
    if (!Found()) return;
    const float wanted = scale >= 0.2f && scale < 1.0f ? scale : 0.0f, applied = Applied();
    std::lock_guard lock(gMutex);
    if (window) gWindow = window;
    gWanted = wanted;   // an ask on its way takes the latest
    if (gRunning) return;
    const bool differs = wanted != applied || (wanted > 0.0f && !Holds(gRoute, wanted));
    if (!differs && !gGate.waiting) return;
    const uint32_t late = gGate.late;
    const bool due = gGate.Due(differs, GetTickCount64());
    if (gGate.late != late) {
        UnhookLocked();
        if (!late) LogLine(L"SCENEFEED_LIVE dunia: the main thread has not taken the ask for the scene's size in %llu ms: asked again",
            static_cast<unsigned long long>(dunia_policy::AskGate::kWaitMs));
    }
    if (due) {
        if (const char* const why = PostLocked()) {
            gGate.Done(false);
            gWhy = why;
        }
    }
    if (!gGate.Over()) return;
    UnhookLocked();
    gFound.store(false, std::memory_order_release);
    LogLine(L"SCENEFEED_LIVE dunia: the scene's size is left alone from now on (%hs)", gWhy);
}
}
