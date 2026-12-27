// overlayhooks.1: the menu's input gate (menu_input_gate.cpp) beside another overlay's hooks on the same user32 entries.
// The stand-in does what EA's overlay does (IGO64.dll in Titanfall 2): at every call it compares the entry with the bytes
// it wrote there, and once they are not its own it returns 0 and leaves the caller's data as it was. The gate has to hold
// what the menu holds without touching those bytes.
//   (no argument)    the entries as Windows has them
//   overlay          the stand-in on all four entries before the gate arrives, as EA's hook library puts it there: it follows
//                    an entry's jump through user32's import table once, and goes straight to where it led from then on
//   overlay-through  one that keeps the jump, and so reads the import at every call
#include "menu_input_gate.h"
#include "caller_scoped_import.h"
#include "optiscaler_host.h"
#include "single_module.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

// ---------------------------------------------------------------- what the gate asks of the rest of the mod
namespace
{
std::mutex gLogMutex;
std::wstring gLog;
std::atomic<bool> gHolds{false};
std::atomic<uint32_t> gClipsKept{0};
}
namespace single_module
{
void Log(const wchar_t* text) noexcept { std::lock_guard lock(gLogMutex); gLog += text; gLog += L'\n'; }
HMODULE Self() noexcept { return GetModuleHandleW(nullptr); }
}
namespace optiscaler_host { HMODULE Module() noexcept { return nullptr; } }
namespace single_overlay
{
menu_input_gate::Holding MenuInputHolding() noexcept { return menu_input_gate::Decide(gHolds.load(), true, true, 0); }
void MenuRecordClip(const RECT&) noexcept { gClipsKept.fetch_add(1); }
}
// No relay on an entry is asked for here.
namespace caller_scoped_import
{
bool Eligible(HMODULE, void**, void*, const char*) noexcept { return false; }
bool Prepare(HMODULE, void**, void*, void*, const char*, void*&) noexcept { return false; }
bool Activate(void*, void*) noexcept { return false; }
bool Deactivate(void*, void*) noexcept { return false; }
}

namespace
{
unsigned gChecks = 0, gFailures = 0;
bool Check(bool passed, const char* what)
{
    ++gChecks;
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", what);
    if (!passed) ++gFailures;
    return passed;
}

bool Logged(const wchar_t* text) { std::lock_guard lock(gLogMutex); return gLog.find(text) != std::wstring::npos; }

// ---------------------------------------------------------------- the other overlay
struct Foreign
{
    const char* name = nullptr;
    void* detour = nullptr;
    unsigned char* entry = nullptr;
    unsigned char written[5]{};
    void* original = nullptr;      // the entry's own first instructions, then on
    std::atomic<uint32_t> refused{0};
    bool Intact() noexcept
    {
        if (!std::memcmp(entry, written, sizeof(written))) return true;
        refused.fetch_add(1);
        return false;
    }
};
Foreign gData, gBuffer, gPosition, gClip;

UINT WINAPI ForeignData(HRAWINPUT input, UINT command, void* data, UINT* size, UINT header)
{
    return gData.Intact() ? reinterpret_cast<UINT(WINAPI*)(HRAWINPUT, UINT, void*, UINT*, UINT)>(gData.original)(input, command, data, size, header) : 0;
}
UINT WINAPI ForeignBuffer(RAWINPUT* data, UINT* size, UINT header)
{
    return gBuffer.Intact() ? reinterpret_cast<UINT(WINAPI*)(RAWINPUT*, UINT*, UINT)>(gBuffer.original)(data, size, header) : 0;
}
BOOL WINAPI ForeignPosition(int x, int y)
{
    return gPosition.Intact() ? reinterpret_cast<BOOL(WINAPI*)(int, int)>(gPosition.original)(x, y) : FALSE;
}
BOOL WINAPI ForeignClip(const RECT* clip)
{
    return gClip.Intact() ? reinterpret_cast<BOOL(WINAPI*)(const RECT*)>(gClip.original)(clip) : FALSE;
}

// Memory a five-byte jump reaches from `origin`.
unsigned char* Reachable(const unsigned char* origin)
{
    const auto at = reinterpret_cast<uintptr_t>(origin) & ~uintptr_t(0xFFFF);
    for (uintptr_t step = 0x10000; step < 0x70000000; step += 0x10000)
        for (const uintptr_t address : {at - step, at + step})
            if (void* const memory = VirtualAlloc(reinterpret_cast<void*>(address), 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))
                return static_cast<unsigned char*>(memory);
    return nullptr;
}

void Jump(unsigned char* at, const void* to)
{
    constexpr unsigned char indirect[]{0xFF, 0x25, 0, 0, 0, 0};
    std::memcpy(at, indirect, sizeof(indirect));
    std::memcpy(at + sizeof(indirect), &to, sizeof(to));
}

// Only entries whose first instructions this can move: a jump through the import table, or `sub rsp` before a read of the
// thread's block, as GetRawInputBuffer starts.
bool Hook(Foreign& hook, const char* name, void* detour, bool through)
{
    hook.name = name;
    hook.detour = detour;
    hook.entry = reinterpret_cast<unsigned char*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), name));
    unsigned char* const memory = hook.entry ? Reachable(hook.entry) : nullptr;
    if (!memory) return false;
    unsigned char* const moved = memory + 64;
    if (hook.entry[0] == 0xFF && hook.entry[1] == 0x25)
    {
        int32_t displacement = 0;
        std::memcpy(&displacement, hook.entry + 2, sizeof(displacement));
        void* const* const slot = reinterpret_cast<void* const*>(hook.entry + 6 + displacement);
        displacement = static_cast<int32_t>((hook.entry + displacement) - moved);
        moved[0] = 0xFF;
        moved[1] = 0x25;
        std::memcpy(moved + 2, &displacement, sizeof(displacement));   // the same slot, read at every call
        if (!through) Jump(moved, *slot);                              // or what is in it now, for good
    }
    else if (!std::memcmp(hook.entry, "\x48\x83\xEC", 3) && !std::memcmp(hook.entry + 4, "\x65\x48\x8B\x04\x25", 5))
    {
        std::memcpy(moved, hook.entry, 13);
        Jump(moved + 13, hook.entry + 13);
    }
    else return false;
    hook.original = moved;
    Jump(memory, detour);
    hook.written[0] = 0xE9;
    const auto displacement = static_cast<int32_t>(memory - (hook.entry + 5));
    std::memcpy(hook.written + 1, &displacement, sizeof(displacement));
    DWORD before = 0;
    if (!VirtualProtect(hook.entry, sizeof(hook.written), PAGE_EXECUTE_READWRITE, &before)) return false;
    std::memcpy(hook.entry, hook.written, sizeof(hook.written));
    VirtualProtect(hook.entry, sizeof(hook.written), before, &before);
    return FlushInstructionCache(GetCurrentProcess(), hook.entry, sizeof(hook.written)) != FALSE;
}

template<class Fn> Fn Entry(const char* name)   // as a game that looks it up holds it
{
    return reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), name));
}
}

int main(int argc, char** argv)
{
    const bool through = argc > 1 && !std::strcmp(argv[1], "overlay-through");
    const bool overlay = through || (argc > 1 && !std::strcmp(argv[1], "overlay"));
    if (overlay && !Check(Hook(gData, "GetRawInputData", reinterpret_cast<void*>(&ForeignData), through)
            && Hook(gBuffer, "GetRawInputBuffer", reinterpret_cast<void*>(&ForeignBuffer), through)
            && Hook(gPosition, "SetCursorPos", reinterpret_cast<void*>(&ForeignPosition), through)
            && Hook(gClip, "ClipCursor", reinterpret_cast<void*>(&ForeignClip), through), "the other overlay's hooks go on the four entries"))
        return 10;
    const auto rawData = Entry<UINT(WINAPI*)(HRAWINPUT, UINT, void*, UINT*, UINT)>("GetRawInputData");
    const auto rawBuffer = Entry<UINT(WINAPI*)(RAWINPUT*, UINT*, UINT)>("GetRawInputBuffer");
    const auto position = Entry<BOOL(WINAPI*)(int, int)>("SetCursorPos");
    const auto clip = Entry<BOOL(WINAPI*)(const RECT*)>("ClipCursor");
    // A read of a packet that is not there fails with -1: the answer a caller must get, whoever stands in between. 0 would
    // tell it that its buffer was filled.
    const auto read = [&] { RAWINPUT input{}; UINT size = sizeof(input); return rawData(nullptr, RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)); };
    const auto readBuffer = [&] { UINT size = 0; SetLastError(0); const UINT count = rawBuffer(nullptr, &size, sizeof(RAWINPUTHEADER)); return count == 0 && !GetLastError(); };
    Check(read() == UINT(-1) && readBuffer(), "the reads answer as Windows does before the gate is there");
    // Windows itself refuses the move to a program with low rights while a normal window is in front, as everything run from a
    // folder with a low integrity label is. Then the gate's cannot be told from its refusal here.
    POINT start{};
    GetCursorPos(&start);
    const bool movable = position(start.x, start.y) != FALSE;

    menu_input_gate::Arm();
    for (int wait = 0; wait < 500 && !Logged(L"of 4 stand on the kernel call"); ++wait) Sleep(10);
    if (!Check(Logged(L"raw input held while the menu holds input (GetRawInputData=1 GetRawInputBuffer=1)")
            && Logged(L"(SetCursorPos=1 ClipCursor=1)"), "the gate is on all four")) return 10;
    Check(Logged(overlay ? L"4 of 4 stand on the kernel call, 0 beneath user32's entries, 0 on them; another overlay's hook on 4"
        : L"0 of 4 stand on the kernel call, 3 beneath user32's entries, 1 on them; another overlay's hook on 0"), "and where it should be");

    Check(read() == UINT(-1), "with the menu closed a read answers as Windows does: no 0 for a read without data");
    Check(readBuffer(), "so does the buffered one");
    POINT before{}, now{};
    GetCursorPos(&before);
    if (movable) Check(position(before.x, before.y) != FALSE, "the pointer can be moved with the menu closed");
    else std::printf("NOT CHECKED the pointer can be moved with the menu closed: Windows refuses it here without the gate too "
        "(a program with low rights?); run it from a normal folder\n");
    RECT whole{};
    GetClipCursor(&whole);
    Check(clip(&whole) != FALSE && !gClipsKept.load(), "and clipped");

    gHolds.store(true);
    Check(position(before.x > 100 ? before.x - 50 : before.x + 50, before.y) != FALSE && GetCursorPos(&now)
        && now.x == before.x && now.y == before.y, "with the menu open a game's move is taken and the pointer stays");
    Check(clip(&whole) != FALSE && gClipsKept.load() == 1, "and its clip is kept for the closing");
    Check(read() == UINT(-1), "a read with the menu open still fails as Windows' does");
    gHolds.store(false);
    // That the pointer stayed says nothing where Windows itself would not have moved it: the gate's own count does.
    menu_input_gate::ReportClosed();
    Check(Logged(L"pointer moves held=1 clips held=1"), "and it was the gate that held both");
    if (overlay)
    {
        bool intact = true;
        for (Foreign* const hook : {&gData, &gBuffer, &gPosition, &gClip})
            intact = intact && !std::memcmp(hook->entry, hook->written, sizeof(hook->written)) && !hook->refused.load();
        Check(intact, "the other overlay found its own hooks at every call");
    }
    std::printf("%s menu-input-hooks checks=%u failures=%u unchecked=%u\n", gFailures ? "FAILED" : "COMPLETE", gChecks, gFailures, movable ? 0u : 1u);
    return gFailures ? 10 : 0;
}
