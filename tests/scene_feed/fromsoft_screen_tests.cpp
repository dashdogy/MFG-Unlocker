// fromsoftres.5: FromSoftware's engine route (scene_feed/fromsoft_screen.cpp) against a stand-in for the engine in this
// process, built from what Elden Ring 2.7.2.0's code does: the window object with the engine's class name, its current
// and wanted screen settings, its size lists; an update that applies the wanted settings where they differ, and buffers
// that follow only the window's WM_SIZE, which the chain's proxy sends where the display keeps its size (SizeNotice).
#include "scene_feed/closing_window.h"
#include "scene_feed/fromsoft_screen.h"
#include "scene_feed/live_policy.h"
#include "single_module.h"
#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>

namespace single_module {
void Log(const wchar_t* text) noexcept { std::wprintf(L"  %ls\n", text); }
}

unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{ ++checks; failures += !ok; std::cout << (ok ? "PASS " : "FAIL ") << text << '\n' << std::flush; }

// fromsoftres.7: the window of a game that is closing (scene_feed/closing_window.h), with real windows off the screen.
unsigned gSizes = 0, gShows = 0;
LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wide, LPARAM low)
{
    gSizes += message == WM_SIZE;
    gShows += message == WM_SHOWWINDOW;
    return DefWindowProcW(window, message, wide, low);
}
HWND MakeWindow(DWORD style, HWND parent = nullptr)
{
    const HWND window = CreateWindowExW(parent ? 0 : WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"FromSoftClosing", L"", style,
        parent ? 0 : -4000, parent ? 0 : -4000, 64, 64, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (window) ShowWindow(window, SW_SHOWNA);
    return window;
}
void ClosingWindowTests()
{
    namespace closing = scene_feed::closing_window;
    WNDCLASSW type{};
    type.lpfnWndProc = &WindowProc;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"FromSoftClosing";
    RegisterClassW(&type);
    const HWND game = MakeWindow(WS_POPUP), other = MakeWindow(WS_POPUP), child = MakeWindow(WS_CHILD, other);
    Check(game && other && child && IsWindowVisible(game) && IsWindowVisible(child), "the closing game's windows are on the desktop");

    Check(!closing::ShowAgain(game), "a window nobody hid is not shown again");
    gSizes = gShows = 0;
    Check(closing::Hide(game) && !IsWindowVisible(game), "the window is hidden when its game lets go of its chain");
    Check(gShows == 1 && gSizes == 0, "without a WM_SIZE, which the engine would take for a resize");
    Check(!closing::ShowAgain(other) && !IsWindowVisible(game), "a chain for another window leaves it hidden");
    Check(closing::ShowAgain(game) && IsWindowVisible(game), "a new chain for it brings it back");
    Check(!closing::ShowAgain(game), "once");

    ShowWindow(game, SW_HIDE);   // the engine's own answer to WM_CLOSE
    Check(!closing::Hide(game) && !closing::ShowAgain(game) && !IsWindowVisible(game), "a window its game hid stays the game's business");
    Check(!closing::Hide(child) && IsWindowVisible(child), "a child window stays");
    DestroyWindow(game);
    Check(!closing::Hide(game) && !closing::Hide(nullptr) && !closing::ShowAgain(nullptr), "no window, nothing to hide");

    struct Foreign { HWND window = nullptr; HANDLE made = nullptr, end = nullptr; } foreign;
    foreign.made = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    foreign.end = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const HANDLE thread = CreateThread(nullptr, 0, [](void* raw) -> DWORD {   // owns a window and answers no messages
        auto& self = *static_cast<Foreign*>(raw);
        self.window = MakeWindow(WS_POPUP);
        SetEvent(self.made);
        WaitForSingleObject(self.end, 20000);
        if (self.window) DestroyWindow(self.window);
        return 0;
    }, &foreign, 0, nullptr);
    if (thread) WaitForSingleObject(foreign.made, 10000);
    const ULONGLONG start = GetTickCount64();
    Check(foreign.window && !closing::Hide(foreign.window) && IsWindowVisible(foreign.window),
        "a window of a thread that answers no messages stays");
    closing::gHidden.store(foreign.window);
    Check(closing::ShowAgain(foreign.window), "one hidden before is asked back");
    Check(GetTickCount64() - start < 2000, "and neither waits for that thread");
    SetEvent(foreign.end);
    if (thread) { WaitForSingleObject(thread, 10000); CloseHandle(thread); }
    CloseHandle(foreign.made);
    CloseHandle(foreign.end);
    DestroyWindow(other);
}

// The engine's class by name (its RTTI is how the route finds it) and an object as large as the part the route reads.
namespace CS {
class CSWindowImp
{
public:
    virtual ~CSWindowImp() = default;
    uint8_t rest[0x400 - 8]{};
};
}
CS::CSWindowImp* gWindowObject = nullptr;   // the engine's singleton pointer, in this executable's writable data

namespace screen = scene_feed::fromsoft_screen;
constexpr size_t kCurrent = 0x6C, kWanted = 0xD0, kLists = 0x140;
constexpr int32_t kFullScreen = 1;

struct Size
{
    int32_t width = 0, height = 0;
    bool operator==(const Size&) const = default;
};
constexpr Size k4K{3840, 2160}, k1440{2560, 1440}, k1080{1920, 1080}, k720{1280, 720};

struct ListObject { uint64_t head = 0, begin = 0, end = 0, capacity = 0, spare[2]{}; };
static_assert(sizeof(ListObject) == 0x30);

struct Engine
{
    Size buffers = k4K;
    bool noted = false;       // WM_SIZE seen, the buffers follow at the next update that changes nothing
    bool deaf = false;        // the message does not arrive
    uint32_t applied = 0;
    scene_feed::live_policy::SizeNotice notice;
    std::vector<int32_t> entries;
    ListObject lists[3];

    uint8_t* Object() { return reinterpret_cast<uint8_t*>(gWindowObject); }
    Size Pair(size_t block)
    {
        Size size;
        std::memcpy(&size, Object() + block + kFullScreen * 8, sizeof(size));
        return size;
    }
    void Choose(Size size) { std::memcpy(Object() + kWanted + kFullScreen * 8, &size, sizeof(size)); }

    void Build()
    {
        gWindowObject = new CS::CSWindowImp;
        const int32_t settings[7] = {2560, 1440, 3840, 2160, 3840, 2160, kFullScreen};
        std::memcpy(Object() + kCurrent, settings, sizeof(settings));
        std::memcpy(Object() + kWanted, settings, sizeof(settings));
        for (const Size size : {k720, k1080, k1440, k4K})
            for (const int32_t value : {size.width, size.height, 120, 1}) entries.push_back(value);
        for (size_t mode = 0; mode < 3; ++mode) {
            lists[mode].begin = reinterpret_cast<uint64_t>(entries.data());
            lists[mode].end = lists[mode].capacity = lists[mode].begin + entries.size() * sizeof(int32_t);
            const uint64_t pointer = reinterpret_cast<uint64_t>(&lists[mode]);
            std::memcpy(Object() + kLists + mode * 8, &pointer, sizeof(pointer));
        }
    }
    // The engine's update (0x140E93D80): ResizeTarget through the proxy, whose display stays at 3840x2160.
    void Update()
    {
        if (!(Pair(kCurrent) == Pair(kWanted))) {
            std::memcpy(Object() + kCurrent, Object() + kWanted, 0x64);
            ++applied;
            const Size asked = Pair(kCurrent);
            if (notice.Due(uint32_t(asked.width), uint32_t(asked.height), uint32_t(buffers.width), uint32_t(buffers.height), false,
                    GetTickCount64()) && !deaf)
                noted = true;
        } else if (noted) {
            noted = false;
            buffers = Pair(kCurrent);
            notice.Followed(uint32_t(buffers.width), uint32_t(buffers.height));
        }
    }
    bool Askable()
    {
        const char* why = "";
        return screen::Askable(uint32_t(buffers.width), uint32_t(buffers.height), why);
    }
    bool Ask(Size size)
    {
        const char* why = "";
        return screen::Ask(uint32_t(buffers.width), uint32_t(buffers.height), uint32_t(size.width), uint32_t(size.height), why);
    }
    // Frames until both structs hold `settings` with the buffers at `picture`, or `ms` are over; askable all along.
    bool Until(Size settings, Size picture, ULONGLONG ms, bool& askable)
    {
        const ULONGLONG end = GetTickCount64() + ms;
        do {
            Update();
            askable = Askable() && askable;
            if (buffers == picture && Pair(kCurrent) == settings && Pair(kWanted) == settings && !noted) return true;
            Sleep(8);
        } while (GetTickCount64() < end);
        return false;
    }
};

// borderless.1: the same settings with the engine in borderless, by what Elden Ring 2.7.2.0's update does with the screen mode: the
// window's own mode follows the wanted struct's on every update, a change of it sizes the buffers, and in borderless they
// take the display's size, whatever the borderless resolution says.
struct ModeEngine
{
    static constexpr Size kOwn{1920, 1080}, kUnused{1600, 900};   // the player's full-screen resolution; the borderless one
    Size display, buffers;
    int32_t mode = 2;
    bool deaf = false;   // no update runs

    uint8_t* Object() { return reinterpret_cast<uint8_t*>(gWindowObject); }
    Size Pair(size_t block, int32_t which) { Size size; std::memcpy(&size, Object() + block + which * 8, sizeof(size)); return size; }
    int32_t Mode(size_t block) { int32_t value = 0; std::memcpy(&value, Object() + block + 24, sizeof(value)); return value; }
    void Settings(int32_t which)
    {
        const int32_t settings[7] = {2560, 1440, kOwn.width, kOwn.height, kUnused.width, kUnused.height, which};
        std::memcpy(Object() + kWanted, settings, sizeof(settings));
    }
    void Update()
    {
        if (deaf) return;
        std::memcpy(Object() + kCurrent, Object() + kWanted, 28);
        if (mode == Mode(kWanted)) return;
        mode = Mode(kWanted);
        buffers = mode == 2 ? display : Pair(kCurrent, mode);
    }
    bool Askable(const char*& why) { return screen::Askable(uint32_t(buffers.width), uint32_t(buffers.height), why); }
    bool Ask(Size size)
    {
        const char* why = "";
        return screen::Ask(uint32_t(buffers.width), uint32_t(buffers.height), uint32_t(size.width), uint32_t(size.height), why);
    }
    void GiveBack() { screen::GiveBack(uint32_t(buffers.width), uint32_t(buffers.height)); }
    // Frames for `ms`, the route looking at the engine on each; whether it could be asked on every one.
    bool Frames(ULONGLONG ms)
    {
        const ULONGLONG end = GetTickCount64() + ms;
        bool askable = true;
        do {
            Update();
            const char* why = "";
            askable = Askable(why) && askable;
            Sleep(8);
        } while (GetTickCount64() < end);
        return askable;
    }
    bool Holds(int32_t which, Size fullScreen)
    {
        return Mode(kWanted) == which && Mode(kCurrent) == which && Pair(kWanted, 1) == fullScreen && Pair(kCurrent, 1) == fullScreen
            && Pair(kWanted, 2) == kUnused && Pair(kCurrent, 2) == kUnused;
    }
};

void BorderlessTests()
{
    DEVMODEW now{};
    now.dmSize = sizeof(now);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &now)) { std::cout << "SKIP borderless: no display\n"; return; }
    ModeEngine engine;
    engine.display = engine.buffers = Size{int32_t(now.dmPelsWidth), int32_t(now.dmPelsHeight)};
    engine.Settings(2);
    const HWND window = GetDesktopWindow();   // on the primary display, whose size this is
    const char* why = "";
    screen::SetWindow(window, false);
    engine.Update();
    engine.Askable(why);
    Sleep(600);   // the route looks for the settings again twice a second
    Check(!engine.Askable(why) && !std::strcmp(why, "borderless"), "borderless is not asked where full screen would be the real one");
    screen::SetWindow(window, true);
    Check(engine.Askable(why), "borderless is found by its display's size, whatever its own resolution says");
    uint32_t pairs[32]{};
    Check(screen::ListedSizes(pairs, 16) == 4, "with the sizes of full screen");

    Check(engine.Ask(k720) && engine.Mode(kWanted) == 1 && engine.Pair(kWanted, 1) == k720 && engine.Pair(kWanted, 2) == ModeEngine::kUnused
        && engine.Mode(kCurrent) == 2, "an ask is for full screen at the size, in the wanted settings");
    engine.Update();
    Check(engine.buffers == k720, "the engine renders 1280x720");
    Check(engine.Frames(1500) && engine.Holds(1, ModeEngine::kOwn) && engine.buffers == k720,
        "then the settings hold the player's own full-screen resolution, and it goes on at 1280x720");
    Check(engine.Ask(k1440), "another mode is asked from there, in full screen");
    engine.buffers = k1440;   // WM_SIZE, as in the cases before
    Check(engine.Frames(1500) && engine.Holds(1, ModeEngine::kOwn), "and put back the same way");
    engine.GiveBack();
    engine.Update();
    Check(engine.Holds(2, ModeEngine::kOwn) && engine.buffers == engine.display, "with no DLSS mode left the player has borderless again");
    engine.Settings(1);
    engine.GiveBack();
    Check(engine.Mode(kWanted) == 1, "once: what the player picks after that stays");
    engine.Settings(2);
    engine.Update();

    // The player's full-screen resolution is the size asked: nothing to put back but the mode.
    Sleep(600);
    Check(engine.Frames(50) || engine.Frames(700), "found again");
    Check(engine.Ask(ModeEngine::kOwn) && engine.Frames(1500) && engine.buffers == ModeEngine::kOwn && engine.Holds(1, ModeEngine::kOwn),
        "the player's own full-screen resolution can be the size asked");
    engine.GiveBack();
    engine.Update();
    Check(engine.Holds(2, ModeEngine::kOwn) && engine.buffers == engine.display, "and borderless comes back from it");

    // A window picked in the game's options meanwhile is the player's.
    Check(engine.Frames(50) || engine.Frames(700), "found again");
    Check(engine.Ask(k720) && engine.Frames(1500), "asked again");
    engine.Settings(0);
    engine.Frames(700);
    engine.GiveBack();
    Check(engine.Mode(kWanted) == 0, "a window the player picked meanwhile stays");

    // An engine that does not come to it gets its borderless back.
    engine.Settings(2);
    engine.Frames(700);
    Check(engine.Frames(50) || engine.Frames(700), "found again");
    engine.deaf = true;
    Check(engine.Ask(k720), "asked of an engine that does not listen");
    engine.Frames(3400);
    engine.deaf = false;
    engine.Update();
    Check(engine.Holds(2, ModeEngine::kOwn) && engine.buffers == engine.display, "whose settings are left at the player's borderless");
}

// askonce.1: Windows is asked about the game's memory when something is found there, never on a frame.
bool Frames(Engine& engine, int frames)
{
    bool askable = true;
    for (int frame = 0; frame < frames; ++frame) askable = engine.Askable() && askable;
    return askable;
}
// The engine's window object in a block of memory of its own, `at` bytes into it.
uint8_t* MoveObject(size_t at)
{
    auto* const block = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x100000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!block) return nullptr;
    std::memcpy(block + at, gWindowObject, sizeof(CS::CSWindowImp));
    gWindowObject = reinterpret_cast<CS::CSWindowImp*>(block + at);
    return block;
}
void MemoryTests(Engine& engine)
{
    for (const size_t block : {kCurrent, kWanted}) std::memcpy(engine.Object() + block + 24, &kFullScreen, sizeof(kFullScreen));
    bool found = false;
    const auto look = [&] {
        for (const ULONGLONG end = GetTickCount64() + 3000; !(found = engine.Askable()) && GetTickCount64() < end;) Sleep(20);
        return found;
    };
    Check(look(), "the engine can be asked");
    uint32_t asked = screen::Asked();
    Check(asked > 0 && Frames(engine, 2000) && screen::Asked() == asked, "2000 frames ask Windows nothing about the game's memory");

    CS::CSWindowImp* const before = gWindowObject;
    uint8_t* const block = MoveObject(0x80000);
    Check(block != nullptr, "the engine's window object is another one");
    if (!block) return;
    std::memset(static_cast<void*>(before), 0, sizeof(*before));
    Check(look() && screen::Asked() > asked, "which is found, and Windows asked about it");
    asked = screen::Asked();
    Check(Frames(engine, 2000) && screen::Asked() == asked, "once: 2000 frames more ask nothing");

    // The block given back to Windows with what the route knew of it: the read fails, guarded, and nothing old is kept.
    uint8_t* const next = MoveObject(0x40000);
    Check(next && VirtualFree(block, 0, MEM_RELEASE), "the engine lets go of the memory its window object was in");
    if (!next) return;
    Check(look() && screen::Asked() > asked, "the new one is found, and Windows asked again");
    asked = screen::Asked();
    Check(Frames(engine, 2000) && screen::Asked() == asked, "once as well");
    uint32_t pairs[32]{};
    Check(screen::ListedSizes(pairs, 16) == 4, "the size lists are known as before");
}

int main()
{
    ClosingWindowTests();
    static Engine engine;
    engine.Build();
    bool askable = true;
    Check(screen::Detect() && engine.Askable(), "the engine is found by its class and its settings");
    uint32_t pairs[32]{};
    Check(screen::ListedSizes(pairs, 16) == 4, "its size list is read");

    Check(engine.Ask(k720) && engine.Pair(kWanted) == k720 && engine.Pair(kCurrent) == k4K, "an ask goes into the wanted settings");
    engine.Update();
    engine.Update();
    Check(engine.buffers == k720, "told of the size, the engine renders 1280x720");
    Check(engine.Until(k4K, k720, 2500, askable) && askable,
        "then its settings hold the player's 3840x2160 again, which is what it saves, and it goes on at 1280x720");
    const uint32_t applied = engine.applied;
    for (int frame = 0; frame < 50; ++frame) engine.Update();
    Check(engine.applied == applied && engine.buffers == k720 && engine.Askable(), "equal settings change nothing in the engine");

    Check(engine.Ask(k1440) && engine.Until(k4K, k1440, 2500, askable), "another mode is asked from there");
    Check(engine.Ask(k4K) && engine.Until(k4K, k4K, 1000, askable), "DLAA brings the player's resolution back, though the settings held it already");
    Check(!screen::TakeReturned(), "that is no return of the engine's own");

    Check(engine.Ask(k720) && engine.Until(k4K, k720, 2500, askable), "asked for 1280x720 again");
    screen::GiveBack(uint32_t(engine.buffers.width), uint32_t(engine.buffers.height));
    Check(engine.Until(k4K, k4K, 1000, askable), "with no DLSS mode left the game is given the player's resolution back");
    const uint32_t given = engine.applied;
    screen::GiveBack(uint32_t(engine.buffers.width), uint32_t(engine.buffers.height));
    engine.Update();
    Check(engine.applied == given, "once");

    Check(engine.Ask(k720) && engine.Until(k4K, k720, 2500, askable), "asked for 1280x720 a third time");
    engine.buffers = k4K;   // the window left and taken again: the engine resizes to its settings
    Check(engine.Askable() && !screen::TakeReturned(), "a return within seconds counts as the game's");

    Check(engine.Ask(k720) && engine.Until(k4K, k720, 2500, askable), "asked for 1280x720 a fourth time");
    engine.Choose(k1080);   // the player picks 1920x1080 in the game's options
    bool meanwhile = true;   // for a frame the settings hold neither the game's size nor one the route knows
    Check(engine.Until(k1080, k1080, 1000, meanwhile), "the player's new choice is applied");
    const ULONGLONG look = GetTickCount64() + 2000;
    while (!engine.Askable() && GetTickCount64() < look) Sleep(20);
    Check(engine.Askable(), "and the settings are found again with it");
    Check(engine.Ask(k720) && engine.Until(k1080, k720, 2500, askable), "and is the one put back after the next ask");
    Check(engine.Ask(k1080) && engine.Until(k1080, k1080, 1000, askable), "and the one DLAA goes to");

    engine.deaf = true;
    Check(engine.Ask(k720) && engine.Until(k1080, k1080, 4500, askable) && engine.applied > given,
        "an engine whose buffers do not follow keeps the player's resolution in its settings");
    Check(askable, "but for the player's own change, the engine could be asked on every frame");
    const uint32_t asked = screen::Asked();   // askonce.1
    BorderlessTests();
    Check(asked > 0 && screen::Asked() == asked, "changes of the screen mode, which have the size lists read again, ask Windows nothing");
    MemoryTests(engine);

    std::cout << (failures ? "FROMSOFT_SCREEN_TESTS_FAIL " : "FROMSOFT_SCREEN_TESTS_PASS ") << checks - failures << '/' << checks << '\n';
    return failures ? 1 : 0;
}
