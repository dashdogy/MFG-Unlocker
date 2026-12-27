// bridgequeue.1: how many of a bridged game's frames may wait (scene_feed/bridge_queue.h): whose limit counts, which
// frame a present waits for, and when it also waits for the screen. The last part plays a V-Sync queue and a game its
// graphics card holds up, with and without the waits.
#include "scene_feed/bridge_queue.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace scene_feed::bridge_queue;

namespace
{
int failures = 0;
void Check(bool condition, const std::string& what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what.c_str());
    if (!condition) ++failures;
}

void Limits()
{
    Check(Choose(0, false, 1, 3) == Limit{1, From::eNone}, "DXGI's default counts as no limit: one frame");
    Check(Choose(0, false, 1, 0) == Limit{1, From::eNone}, "a device that does not answer: one frame");
    Check(Choose(0, false, 1, 1) == Limit{1, From::eDevice}, "the device's limit of one");
    Check(Choose(0, false, 1, 2) == Limit{2, From::eDevice}, "the device's limit of two");
    Check(Choose(0, false, 1, 16) == Limit{3, From::eDevice}, "more than the bridge's ring lets out: three");
    Check(Choose(0, true, 2, 1) == Limit{2, From::eChain}, "a waitable chain has its own limit");
    Check(Choose(0, true, 1, 3) == Limit{1, From::eChain}, "a waitable chain's default is one");
    Check(Choose(0, true, 8, 3) == Limit{3, From::eChain}, "a waitable chain's limit is bounded too");
    Check(Choose(3, true, 1, 1) == Limit{3, From::eSetting}, "the setting comes first");
    Check(Setting(0) == 0 && Setting(1) == 1 && Setting(3) == 3 && Setting(4) == 0 && Setting(-1) == 0, "the setting's range");
}

void Rings()
{
    Ring ring;
    Check(ring.Behind(0) == 0 && ring.Behind(1) == 0, "nothing presented yet");
    ring.Push(10);
    Check(ring.Behind(0) == 10 && ring.Behind(1) == 0, "the first present has none before it");
    for (uint64_t value = 11; value <= 20; ++value) ring.Push(value);
    Check(ring.Behind(0) == 20 && ring.Behind(1) == 19 && ring.Behind(3) == 17, "the last four");
    Check(ring.Behind(4) == 0, "no further back than the ring");
}

void Counts()
{
    Check(Waiting(10, 10) == 0 && Waiting(10, 9) == 1 && Waiting(10, 7) == 3, "presents not shown yet");
    Check(Waiting(9, 10) == 0 && Waiting(5000, 10) == 0, "counts that do not belong together say nothing");
    Check(Waiting(1, 0xFFFFFFFFu) == 2, "the count wraps");
}

// `perPresent` of the chain's presents for each of the game's, `refreshes` for each of the chain's, in hundredths.
bool Paced(uint32_t perPresent, uint32_t refreshes, bool sync, uint32_t presents = 200, bool valid = true)
{
    Display display;
    bool paced = false;
    for (uint32_t index = 1; index <= presents; ++index) {
        const uint32_t last = 100 + index * perPresent, shown = last - 2;
        paced = display.Presented(last, valid, shown, 5000 + shown * refreshes / 100, sync);
    }
    return paced;
}

void Screens()
{
    Check(Paced(1, 100, true), "V-Sync, a frame a refresh");
    Check(Paced(1, 200, true), "V-Sync, a frame every other refresh");
    Check(Paced(1, 100, false), "V-Sync forced in the driver shows in the numbers");
    Check(!Paced(1, 230, false), "no V-Sync, below the refresh rate");
    Check(!Paced(1, 25, false), "no V-Sync, four frames a refresh");
    Check(!Paced(1, 25, true), "V-Sync asked for but forced off");
    Check(!Paced(2, 100, true), "frame generation: two outputs a present");
    Check(!Paced(4, 100, true), "frame generation: four");
    Check(!Paced(0, 100, true), "a count that does not move");
    Check(!Paced(1, 100, true, 200, false), "no statistics");
    Check(!Paced(1, 100, true, Display::kWindow), "not before the first window is over");
    Check(Paced(1, 100, true, Display::kWindow + 2), "then at once");

    Display display;
    uint32_t last = 0;
    const auto present = [&] { ++last; return display.Presented(last + 100, true, last + 98, last + 98, true); };
    while (last < 100) present();
    Check(present(), "paced");
    display.Waited(false);
    display.Waited(false);
    display.Waited(true);
    display.Waited(false);
    Check(present(), "a wait that got there starts the count again");
    display.Waited(false);
    display.Waited(false);
    Check(!present(), "three waits in a row that ran out end it");
    for (uint32_t index = 0; index < Display::kRest; ++index) present();
    Check(!present(), "and it is decided anew after the rest");
    for (uint32_t index = 0; index <= Display::kWindow; ++index) present();
    Check(present(), "back once the window fits again");
}

// A game behind the bridge, in microseconds: `cpu` to make a frame, `gpu` to draw one, a screen of `refresh`. Frames are
// shown in order, one a refresh. The chain has three buffers, and Present returns when no more than three frames are out
// (the bridge as it was). `limit` 0: no waits of ours. Returns the time from the game starting a frame to its refresh,
// and the frame time, over the later half.
struct Result { double latency = 0, frame = 0; };
Result Play(int64_t cpu, int64_t gpu, int64_t refresh, uint32_t limit, bool screen)
{
    constexpr int kFrames = 400;
    std::vector<int64_t> started, drawn, shown;
    int64_t now = 0, card = 0, lastRefresh = 0;
    double latency = 0;
    for (int frame = 0; frame < kFrames; ++frame) {
        started.push_back(now);
        now += cpu;
        // A buffer is free again once the frame after the one that had it is on the screen.
        const int64_t buffer = frame >= 3 ? shown[size_t(frame) - 2] : 0;
        card = std::max({card, now, buffer}) + gpu;
        drawn.push_back(card);
        lastRefresh = std::max(lastRefresh + refresh, (card + refresh - 1) / refresh * refresh);
        shown.push_back(lastRefresh);
        if (frame >= 3) now = std::max(now, drawn[size_t(frame) - 3]);
        if (frame >= 3) now = std::max(now, shown[size_t(frame) - 3]);
        if (limit && frame >= int(limit)) {
            now = std::max(now, drawn[size_t(frame) - limit]);
            if (screen) now = std::max(now, shown[size_t(frame) - limit]);
        }
        if (frame >= kFrames / 2) latency += double(shown.back() - started.back());
    }
    return {latency / (kFrames / 2), double(shown.back() - shown[kFrames / 2]) / (kFrames - 1 - kFrames / 2)};
}

void Queues()
{
    // V-Sync at 120 Hz, a game that would run faster (God of War, 121 fps).
    const Result before = Play(3000, 4000, 8333, 0, true), after = Play(3000, 4000, 8333, 1, true);
    std::printf("V-Sync: %.1f ms before, %.1f ms after; a frame every %.2f and %.2f ms\n", before.latency / 1000, after.latency / 1000,
        before.frame / 1000, after.frame / 1000);
    Check(after.latency <= 2.01 * 8333, "V-Sync: at most two refreshes from the start of a frame");
    Check(before.latency - after.latency >= 0.99 * 8333, "V-Sync: at least a refresh less than before");
    Check(after.frame <= before.frame * 1.001, "V-Sync: no slower");
    const Result card = Play(3000, 4000, 8333, 1, false);
    Check(card.latency > after.latency, "V-Sync: the GPU wait alone does not do it");

    // Held up by the graphics card at 52 fps on a fast screen (Subnautica).
    const Result queued = Play(6000, 19000, 1000, 0, false), held = Play(6000, 19000, 1000, 1, false);
    std::printf("GPU-bound: %.1f ms before, %.1f ms after; a frame every %.2f and %.2f ms\n", queued.latency / 1000, held.latency / 1000,
        queued.frame / 1000, held.frame / 1000);
    Check(queued.latency - held.latency >= 19000, "GPU-bound: at least a frame less than before");
    Check(held.frame <= queued.frame * 1.001, "GPU-bound: the card is never left without work");
}
}

int main()
{
    Limits();
    Rings();
    Counts();
    Screens();
    Queues();
    std::printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
