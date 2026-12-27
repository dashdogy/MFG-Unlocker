// sekirores.1: FromSoftware's engine route (scene_feed/fromsoft_screen.cpp) against a stand-in for the generation before Elden
// Ring's in this process: the window object under the older name, a window and a full-screen resolution, current and wanted
// settings, no size lists of the engine's that are known.
#include "scene_feed/fromsoft_screen.h"
#include "single_module.h"
#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>

namespace single_module {
void Log(const wchar_t* text) noexcept { std::wprintf(L"  %ls\n", text); }
}

unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{ ++checks; failures += !ok; std::cout << (ok ? "PASS " : "FAIL ") << text << '\n' << std::flush; }

// The engine's class by name (its RTTI is how the route finds it) and an object as large as the part the route reads.
namespace NS_SPRJ {
class CSWindowImp
{
public:
    virtual ~CSWindowImp() = default;
    uint8_t rest[0x500 - 8]{};
};
}
NS_SPRJ::CSWindowImp* gWindowObject = nullptr;   // the engine's singleton pointer, in this executable's writable data

namespace screen = scene_feed::fromsoft_screen;
constexpr size_t kCurrent = 0x68, kWanted = 0xA0, kSettings = 5 * sizeof(int32_t);

uint8_t* Object() { return reinterpret_cast<uint8_t*>(gWindowObject); }
void Settings(size_t at, int32_t width, int32_t height)
{
    const int32_t values[5] = {2560, 1440, width, height, 1};
    std::memcpy(Object() + at, values, sizeof(values));
}
bool FullScreenIs(size_t at, int32_t width, int32_t height)
{
    int32_t pair[2]{};
    std::memcpy(pair, Object() + at + 8, sizeof(pair));
    return pair[0] == width && pair[1] == height;
}
bool Askable(uint32_t width, uint32_t height)
{
    const char* why = "";
    return screen::Askable(width, height, why);
}

int main()
{
    gWindowObject = new NS_SPRJ::CSWindowImp;
    Check(screen::Detect() && !screen::DetectCs(), "the older engine is found by its class, and is not taken for the newer one");
    Check(!Askable(3840, 2160), "an object without settings is not asked");
    Settings(kCurrent, 3840, 2160);
    Settings(kWanted, 3840, 2160);
    Sleep(600);   // the route looks again twice a second
    Check(Askable(3840, 2160), "its settings are found by their values");
    uint32_t pairs[128]{};
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(nullptr, 0, &mode))
        Check(screen::ListedSizes(pairs, 64) > 0 && pairs[0] && pairs[1], "the display's sizes stand for the engine's");

    const char* why = "";
    Check(screen::Ask(3840, 2160, 1920, 1080, why) && FullScreenIs(kWanted, 1920, 1080) && FullScreenIs(kCurrent, 3840, 2160),
        "an ask goes into the wanted settings alone");
    std::memcpy(Object() + kCurrent, Object() + kWanted, kSettings);   // the engine's update, and its buffers follow
    const ULONGLONG end = GetTickCount64() + 2500;
    bool askable = true;
    while (!FullScreenIs(kWanted, 3840, 2160) && GetTickCount64() < end) {
        askable = Askable(1920, 1080) && askable;
        Sleep(8);
    }
    Check(askable && FullScreenIs(kWanted, 3840, 2160) && FullScreenIs(kCurrent, 3840, 2160),
        "once the game renders 1920x1080 its settings hold the player's 3840x2160 again, which is what it saves");
    Check(Askable(1920, 1080), "and it goes on at 1920x1080");
    const uint32_t asked = screen::Asked();   // askonce.1
    for (int frame = 0; frame < 2000; ++frame) askable = Askable(1920, 1080) && askable;
    Check(askable && asked > 0 && screen::Asked() == asked, "2000 frames ask Windows nothing about the game's memory");
    std::cout << checks << " checks, " << failures << " failed\n";
    return failures ? 1 : 0;
}
