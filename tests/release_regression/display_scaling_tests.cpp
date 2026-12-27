// displayscaling.1: a program that does not say it knows Windows' display scaling is told of real pixels: one thread for a
// while, then the whole process (display_scaling.h). This program's manifest says nothing of it, as Skyrim's.
#include "display_scaling.h"
#include <cstdio>
#include <thread>

namespace
{
int gChecks = 0, gFailures = 0;
void Check(bool condition, const char* what)
{
    ++gChecks;
    if (condition) return;
    ++gFailures;
    std::printf("FAIL %s\n", what);
}
}

int main()
{
    using namespace display_scaling;
    // The code under test takes its functions from the user32.dll there is, and nothing here brings one in: up to 1.8.2-alpha.2
    // this ended with "nothing to test" on every Windows, and counted as passed. Before the first question, whose answer is kept.
    const HMODULE user32 = LoadLibraryW(L"user32.dll");
    if (!user32) {
        std::printf("failed: no user32.dll\n");
        return 1;
    }
    if (!GetProcAddress(user32, "SetThreadDpiAwarenessContext")) {
        std::printf("Windows before 10 1607 has no awareness of a thread's own: nothing to test\n");
        return 0;
    }
    Check(Awareness() >= 0, "a Windows that has it says so");
    Check(Awareness() == 0, "the test starts without knowing display scaling");
    {
        const RealPixels physical;
        Check(Awareness() == 2, "real pixels while it lives");
        {
            const RealPixels again;
            Check(Awareness() == 2, "one in another");
        }
        Check(Awareness() == 2, "still after the inner one");
    }
    Check(Awareness() == 0, "as it was after it");

    Check(GiveRealPixels() == Told::eGiven && Awareness() == 2, "the whole process");
    int other = -1;
    std::thread([&] { other = Awareness(); }).join();
    Check(other == 2, "a thread made after that");
    Check(GiveRealPixels() == Told::eKnown, "said once");
    std::printf("%s, %d checks\n", gFailures ? "failed" : "passed", gChecks);
    return gFailures ? 1 : 0;
}
