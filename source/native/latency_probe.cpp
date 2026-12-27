// latmon.1: the latency monitor and its optional file (latency_probe.h).
#include "latency_probe.h"
#include "latency_probe_ring.h"
#include "latency_monitor.h"
#include "diagnostic_paths.h"
#include "mod_folder.h"
#include "single_module.h"
#include <dxgi.h>
#include <MinHook.h>
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <mutex>
#include <new>
#include <string>

namespace latency_probe
{
namespace
{
// About 30 s of events at 1000/s; the drain empties it every 100 ms.
constexpr size_t kCapacity = size_t(1) << 15;
// A long session stops writing here (about 4-5 hours at 6x / 120 Hz); the log says so.
constexpr uint64_t kFileLimit = uint64_t(512) << 20;
// The log gets the readout this often.
constexpr uint64_t kLogEveryMs = 60000;
using Queue = Ring<kCapacity>;

struct Switches
{
    bool available = true;  // [Overlay] LatencyMonitor
    bool file = false;      // [Diagnostics] LatencyProbe
    bool inputStart = true; // seatlatency.2: [Overlay] LatencyInputStart, the seat's frames start at the input pump
};

// RTX40MFG-UI.ini in MFG-Unlocker\ beside the game, as [Overlay] MenuOnOutputFrames.
const Switches& ReadSwitches() noexcept
{
    static const Switches switches = []() noexcept {
        Switches read{};
        std::wstring settings;
        try { settings = mod_folder::Path(L"RTX40MFG-UI.ini"); } catch (...) { return read; }
        if (settings.empty()) return read;
        const wchar_t* path = settings.c_str();
        read.available = GetPrivateProfileIntW(L"Overlay", L"LatencyMonitor", 1, path) != 0;
        read.file = read.available && GetPrivateProfileIntW(L"Diagnostics", L"LatencyProbe", 0, path) == 1;
        read.inputStart = read.available && GetPrivateProfileIntW(L"Overlay", L"LatencyInputStart", 1, path) != 0;
        return read;
    }();
    return switches;
}

int64_t Frequency() noexcept
{
    static const int64_t frequency = [] {
        LARGE_INTEGER value{};
        return QueryPerformanceFrequency(&value) ? value.QuadPart : int64_t(0);
    }();
    return frequency;
}

std::atomic<Queue*> gQueue{nullptr};
std::atomic<bool> gRecording{false};
// The backend's loop only.
latency_monitor::Estimator* gEstimator = nullptr;
bool gAllocationFailed = false;
uint64_t gNextLog = 0;
uint64_t gResyncs = 0;
// The published readout.
std::mutex gLiveMutex;
Live gLive{};

void Push(Kind kind, int64_t qpc, uint16_t sub, uint64_t a, uint64_t b, uint64_t c, uint64_t d) noexcept
{
    if (!gRecording.load(std::memory_order_acquire)) return;
    Queue* const queue = gQueue.load(std::memory_order_acquire);
    if (!queue) return;
    Event event{};
    event.qpc = qpc;
    event.thread = GetCurrentThreadId();
    event.kind = kind;
    event.sub = sub;
    event.a = a; event.b = b; event.c = c; event.d = d;
    queue->Push(event);
}

uint64_t SyncAndFlags(UINT sync, UINT flags) noexcept
{
    return (uint64_t(sync) << 32) | flags;
}

// seatlatency.2: the game window's message pump (WatchInput). PeekMessageW/A are hooked once for the process; only
// the window's thread is timed.
using PeekMessageFunction = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
std::atomic<PeekMessageFunction> gPeekW{nullptr}, gPeekA{nullptr};
std::atomic<DWORD> gWindowThread{0};
std::atomic<int64_t> gLastDrain{0};
std::mutex gInputMutex;
bool gInputPlaced = false; // under gInputMutex: the hooks were tried

// A PeekMessage that found nothing, over every message and removing, on the window's thread: the pump emptied the
// queue, so the input the game reads this frame is in. A pump loop ends with one such call; the first after a
// millisecond without one is the frame's pump, so a game that polls its queue in a loop sends one event at most.
void NoteDrain(UINT first, UINT last, UINT remove) noexcept
{
    if (first || last || !(remove & PM_REMOVE)) return;
    const DWORD thread = gWindowThread.load(std::memory_order_relaxed);
    if (!thread || GetCurrentThreadId() != thread || !gRecording.load(std::memory_order_acquire)) return;
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    const int64_t now = counter.QuadPart;
    const int64_t previous = gLastDrain.exchange(now, std::memory_order_relaxed);
    if (previous && now - previous < Frequency() / 1000) return;
    Push(Kind::eInputPump, now, 0, 0, 0, 0, 0);
}

BOOL WINAPI PeekMessageWTimed(LPMSG message, HWND window, UINT first, UINT last, UINT remove)
{
    const BOOL found = gPeekW.load(std::memory_order_acquire)(message, window, first, last, remove);
    if (!found) NoteDrain(first, last, remove);
    return found;
}

BOOL WINAPI PeekMessageATimed(LPMSG message, HWND window, UINT first, UINT last, UINT remove)
{
    const BOOL found = gPeekA.load(std::memory_order_acquire)(message, window, first, last, remove);
    if (!found) NoteDrain(first, last, remove);
    return found;
}

// Under gInputMutex. The trampoline is published before the hook is enabled, so the detour never runs without it.
const wchar_t* PlacePeekHook(const char* name, void* detour, std::atomic<PeekMessageFunction>& original) noexcept
{
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    void* const target = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, name)) : nullptr;
    if (!target) return L"not found";
    void* trampoline = nullptr;
    if (MH_CreateHook(target, detour, &trampoline) != MH_OK || !trampoline) return L"NOT hooked";
    original.store(reinterpret_cast<PeekMessageFunction>(trampoline), std::memory_order_release);
    if (MH_EnableHook(target) != MH_OK)
    {
        MH_RemoveHook(target);
        return L"NOT hooked";
    }
    return L"hooked";
}

// The file's state: the backend's loop is its only thread.
struct Writer
{
    HANDLE file = INVALID_HANDLE_VALUE;
    uint64_t bytes = 0;
    bool opened = false, failed = false, stopped = false;
    char buffer[1 << 16]{};
    size_t used = 0;
};
Writer gWriter;

std::wstring FilePath()
{
    const auto& directory = diagnostic_paths::LogDirectory();
    if (directory.empty()) return {};
    wchar_t suffix[48]{};
    swprintf_s(suffix, L"-latency-%lu.csv", GetCurrentProcessId());
    const auto name = diagnostic_paths::FileName(diagnostic_paths::Executable(), suffix);
    return name.empty() ? std::wstring{} : directory + name;
}

bool WriteRaw(const char* data, size_t size) noexcept
{
    if (gWriter.file == INVALID_HANDLE_VALUE || gWriter.failed) return false;
    while (size)
    {
        DWORD written = 0;
        const DWORD chunk = size > (1u << 30) ? (1u << 30) : static_cast<DWORD>(size);
        if (!WriteFile(gWriter.file, data, chunk, &written, nullptr) || !written)
        {
            gWriter.failed = true;
            single_module::Log(L"Latency probe: writing its file failed; the probe stops recording");
            return false;
        }
        gWriter.bytes += written;
        data += written;
        size -= written;
    }
    return true;
}

void FlushBuffer() noexcept
{
    if (gWriter.used) WriteRaw(gWriter.buffer, gWriter.used);
    gWriter.used = 0;
}

void Append(const Event& event) noexcept
{
    if (gWriter.failed || gWriter.stopped || gWriter.file == INVALID_HANDLE_VALUE) return;
    int length = Format(event, gWriter.buffer + gWriter.used, sizeof(gWriter.buffer) - gWriter.used);
    if (!length)
    {
        FlushBuffer();
        length = Format(event, gWriter.buffer, sizeof(gWriter.buffer));
    }
    gWriter.used += static_cast<size_t>(length);
}

void Open() noexcept
{
    gWriter.opened = true;
    std::wstring path;
    try { path = FilePath(); } catch (...) { path.clear(); }
    if (path.empty())
    {
        gWriter.failed = true;
        single_module::Log(L"Latency probe: no log directory; the probe stops recording");
        return;
    }
    gWriter.file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (gWriter.file == INVALID_HANDLE_VALUE)
    {
        gWriter.failed = true;
        wchar_t line[MAX_PATH + 96]{};
        swprintf_s(line, L"Latency probe: cannot create %s (error %lu); the probe stops recording", path.c_str(),
            GetLastError());
        single_module::Log(line);
        return;
    }
    // The clock pair lets the analyzer place PresentMon's rows (or wall-clock notes) on this file's QPC timeline.
    LARGE_INTEGER counter{};
    FILETIME now{};
    QueryPerformanceCounter(&counter);
    GetSystemTimePreciseAsFileTime(&now);
    char header[512]{};
    const int length = std::snprintf(header, sizeof(header),
        "# latmon.1 latency probe (source/native/latency_probe_ring.h has the columns; tests/analyze_latency_probe.py reads it)\n"
        "# qpc_frequency=%lld pid=%lu open_qpc=%lld open_filetime=%llu\n%s",
        static_cast<long long>(Frequency()), GetCurrentProcessId(), static_cast<long long>(counter.QuadPart),
        (static_cast<unsigned long long>(now.dwHighDateTime) << 32) | now.dwLowDateTime, kHeader);
    if (length > 0 && size_t(length) < sizeof(header)) WriteRaw(header, size_t(length));
    wchar_t line[MAX_PATH + 64]{};
    swprintf_s(line, L"Latency probe: recording to %s", path.c_str());
    single_module::Log(line);
}

uint32_t Microseconds(int64_t ticks) noexcept
{
    const int64_t frequency = Frequency();
    if (ticks <= 0 || frequency <= 0) return 0;
    const int64_t us = ticks * 1'000'000 / frequency;
    return us > int64_t(UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(us);
}

void Publish(const Live& live) noexcept
{
    std::lock_guard lock(gLiveMutex);
    gLive = live;
}

// latmon.3: always, while the monitor is available, so the readout is live the moment it is shown.
bool Wanted(const Switches& switches) noexcept
{
    return switches.available;
}

void LogReadout(const latency_monitor::Stats& stats) noexcept
{
    const uint64_t tick = GetTickCount64();
    if (tick < gNextLog) return;
    gNextLog = tick + kLogEveryMs;
    const auto counters = gEstimator->ReadCounters();
    // latmon.4: implausible frames by reason (latency_monitor.h Counters), flips clamped to their Present, whether the
    // means are over the last 5 s (widened=1: under 5 frames in the last second), resyncs after queue overflows.
    // seatlatency.2: frames started at the game's input pump (input=/1000 of the window; input_starts= measured), how
    // their pump was found (same_thread, ahead = one frame back on the game thread, bumped), and hand-overs while the
    // pumps were not one per hand-over (uneven).
    // flipfloor.1: flips known only not to be before their Present (floored=); with every first flip such a one, state=5.
    wchar_t line[928]{};
    swprintf_s(line, L"Latency monitor: state=%u frames=%u widened=%u mean=%.1f ms 1%%high=%.1f ms real=%.1f ms "
        L"game=%.1f fg=%.1f display=%.1f ms exact=%u/1000 measured=%llu no_start=%llu no_flip=%llu no_outputs=%llu "
        L"implausible=%llu (before_start=%llu before_present=%llu too_long=%llu) clamped=%llu between=%llu floored=%llu "
        L"inferred=%llu unassigned=%llu overwritten=%llu resyncs=%llu input=%u/1000 input_starts=%llu "
        L"(same_thread=%llu ahead=%llu bumped=%llu uneven=%llu) pump_thread=%lu",
        static_cast<uint32_t>(stats.state), stats.frames, stats.widened ? 1u : 0u, Microseconds(stats.meanFirst) / 1000.0,
        Microseconds(stats.p99First) / 1000.0, Microseconds(stats.meanReal) / 1000.0,
        Microseconds(stats.meanGame) / 1000.0, Microseconds(stats.meanFg) / 1000.0,
        Microseconds(stats.meanDisplay) / 1000.0, stats.exactPermille,
        static_cast<unsigned long long>(counters.frames), static_cast<unsigned long long>(counters.noStart),
        static_cast<unsigned long long>(counters.noFlip), static_cast<unsigned long long>(counters.noOutputs),
        static_cast<unsigned long long>(counters.implausible), static_cast<unsigned long long>(counters.beforeStart),
        static_cast<unsigned long long>(counters.beforePresent), static_cast<unsigned long long>(counters.tooLong),
        static_cast<unsigned long long>(counters.clamped), static_cast<unsigned long long>(counters.interpolated),
        static_cast<unsigned long long>(counters.floored),
        static_cast<unsigned long long>(counters.inferred), static_cast<unsigned long long>(counters.unassigned),
        static_cast<unsigned long long>(counters.overwritten), static_cast<unsigned long long>(gResyncs),
        stats.inputPermille, static_cast<unsigned long long>(counters.inputStarts),
        static_cast<unsigned long long>(counters.inputSame), static_cast<unsigned long long>(counters.inputAhead),
        static_cast<unsigned long long>(counters.inputBumped), static_cast<unsigned long long>(counters.inputUneven),
        static_cast<unsigned long>(gWindowThread.load(std::memory_order_relaxed)));
    single_module::Log(line);
}
}

void Start() noexcept
{
    const Switches& switches = ReadSwitches();
    if (!switches.available)
        single_module::Log(L"Latency monitor off ([Overlay] LatencyMonitor=0): no marker wrap, no Latency row");
    else if (switches.file)
        single_module::Log(L"Latency probe on ([Diagnostics] LatencyProbe=1): markers, hand-overs, output flips");
    Live live{};
    live.available = switches.available;
    Publish(live);
}

bool Available() noexcept
{
    return ReadSwitches().available;
}

bool Recording() noexcept
{
    return gRecording.load(std::memory_order_acquire);
}

int64_t Now() noexcept
{
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

void Marker(uint32_t marker, uint64_t frame, uint32_t source) noexcept
{
    if (!Recording()) return;
    Push(Kind::eMarker, Now(), static_cast<uint16_t>(marker > 0xFFFF ? 0xFFFF : marker), frame, source, 0, 0);
}

void GamePresent(const void* chain, int64_t entry, int64_t returned, HRESULT result, UINT sync, UINT flags,
    uint16_t role) noexcept
{
    Push(Kind::eGamePresent, entry, role, uint64_t(returned), uint32_t(result), uint64_t(uintptr_t(chain)),
        SyncAndFlags(sync, flags));
}

DisplaySample DisplayStatistics(IDXGISwapChain* native) noexcept
{
    if (!Recording() || !native) return {};
    DXGI_FRAME_STATISTICS stats{};
    const HRESULT hr = native->GetFrameStatistics(&stats);
    return {hr == S_OK, hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT, hr == S_OK ? stats.PresentCount : 0u};
}

DisplaySample OutputPresent(const void* chain, IDXGISwapChain* native, int64_t entry, int64_t returned, HRESULT result,
    UINT sync, UINT flags, uint16_t role) noexcept
{
    if (!Recording()) return {};
    Push(Kind::eOutputPresent, entry, role, uint64_t(returned), uint32_t(result), uint64_t(uintptr_t(chain)),
        SyncAndFlags(sync, flags));
    if (!native) return {};
    uint16_t status = 0;
    UINT count = 0;
    if (SUCCEEDED(native->GetLastPresentCount(&count))) status |= kStatsCount;
    DXGI_FRAME_STATISTICS stats{};
    const HRESULT statsResult = native->GetFrameStatistics(&stats);
    if (SUCCEEDED(statsResult)) status |= kStatsFrame;
    else if (statsResult == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) status |= kStatsDisjoint;
    const bool frame = (status & kStatsFrame) != 0;
    Push(Kind::eFrameStats, Now(), status, (uint64_t(count) << 32) | (frame ? stats.PresentCount : 0u),
        frame ? stats.PresentRefreshCount : 0u, frame ? stats.SyncRefreshCount : 0u,
        frame ? uint64_t(stats.SyncQPCTime.QuadPart) : 0u);
    return {statsResult == S_OK, statsResult == DXGI_ERROR_FRAME_STATISTICS_DISJOINT,
        statsResult == S_OK ? stats.PresentCount : 0u};
}

void XefgOutput(uint64_t frame, bool generated) noexcept
{
    if (!Recording()) return;
    Push(Kind::eXefgOutput, Now(), generated ? 1 : 0, frame, 0, 0, 0);
}

void DlssgState(uint32_t presented, uint32_t status) noexcept
{
    if (!Recording()) return;
    Push(Kind::eDlssgState, Now(), 0, presented, status, 0, 0);
}

void WatchInput(HWND window) noexcept
{
    const Switches& switches = ReadSwitches();
    if (!switches.available || !switches.inputStart || !window) return;
    const DWORD thread = GetWindowThreadProcessId(window, nullptr);
    if (!thread) return;
    const DWORD before = gWindowThread.exchange(thread, std::memory_order_relaxed);
    try
    {
        std::lock_guard lock(gInputMutex);
        wchar_t line[256]{};
        if (!gInputPlaced)
        {
            gInputPlaced = true;
            const MH_STATUS initialized = MH_Initialize();
            const bool ready = initialized == MH_OK || initialized == MH_ERROR_ALREADY_INITIALIZED;
            const wchar_t* wide = ready ? PlacePeekHook("PeekMessageW", reinterpret_cast<void*>(&PeekMessageWTimed), gPeekW)
                : L"NOT hooked";
            const wchar_t* narrow = ready ? PlacePeekHook("PeekMessageA", reinterpret_cast<void*>(&PeekMessageATimed), gPeekA)
                : L"NOT hooked";
            swprintf_s(line, L"Latency monitor: the game window's message pump is timed on thread %lu, where the seat's "
                L"frames take their input (PeekMessageW %ls, PeekMessageA %ls)", static_cast<unsigned long>(thread),
                wide, narrow);
        }
        else if (before != thread)
            swprintf_s(line, L"Latency monitor: the game window's message pump is timed on thread %lu now",
                static_cast<unsigned long>(thread));
        if (line[0]) single_module::Log(line);
    }
    catch (...) {}
}

void Flush() noexcept
{
    const Switches& switches = ReadSwitches();
    if (!switches.available || gAllocationFailed) return;
    const bool wanted = Wanted(switches);
    Queue* queue = gQueue.load(std::memory_order_acquire);
    if (wanted && !queue)
    {
        // First use: the queue (2 MB) and the estimator, here rather than on a presenting thread.
        queue = new (std::nothrow) Queue();
        gEstimator = new (std::nothrow) latency_monitor::Estimator();
        if (!queue || !gEstimator)
        {
            delete queue;
            delete gEstimator;
            queue = nullptr;
            gEstimator = nullptr;
            gAllocationFailed = true;
            single_module::Log(L"Latency monitor: out of memory for its queue; it stays off");
            return;
        }
        gEstimator->SetFrequency(Frequency());
        gQueue.store(queue, std::memory_order_release);
    }
    if (!queue) return;
    if (wanted != gRecording.load(std::memory_order_relaxed))
    {
        // A new measurement starts from nothing: frames from before a pause are not mixed in.
        if (wanted) { gEstimator->Reset(); gNextLog = GetTickCount64() + 5000; }
        gRecording.store(wanted, std::memory_order_release);
    }
    if (switches.file && !gWriter.opened) Open();
    if (const uint64_t dropped = queue->TakeDropped())
    {
        Event note{};
        note.qpc = Now();
        note.thread = GetCurrentThreadId();
        note.kind = Kind::eDropped;
        note.a = dropped;
        if (switches.file) Append(note);
        // A gap in the events can pair frames wrongly: the frames still being paired go, the measured ones stay.
        if (wanted) { gEstimator->Resync(); ++gResyncs; }
    }
    Event event{};
    while (queue->Pop(event))
    {
        if (wanted) gEstimator->Feed(event);
        if (switches.file) Append(event);
    }
    if (switches.file)
    {
        FlushBuffer();
        if (!gWriter.stopped && !gWriter.failed && gWriter.bytes >= kFileLimit)
        {
            gWriter.stopped = true;
            static constexpr char kStopped[] = "# stopped: the file reached its size limit\n";
            WriteRaw(kStopped, sizeof(kStopped) - 1);
            single_module::Log(L"Latency probe: its file reached 512 MB; recording stopped");
        }
    }
    Live live{};
    live.available = true;
    if (wanted)
    {
        const int64_t now = Now();
        const auto stats = gEstimator->Read(now, Frequency());
        live.state = static_cast<uint32_t>(stats.state);
        live.frames = stats.frames;
        live.exactPermille = stats.exactPermille;
        live.meanUs = Microseconds(stats.meanFirst);
        live.p99Us = Microseconds(stats.p99First);
        live.realUs = Microseconds(stats.meanReal);
        live.gameUs = Microseconds(stats.meanGame);
        live.fgUs = Microseconds(stats.meanFg);
        live.displayUs = Microseconds(stats.meanDisplay);
        live.inputPermille = stats.inputPermille;
        if (stats.newest && Frequency() > 0)
            live.ageMs = static_cast<uint64_t>(std::max<int64_t>(0, now - stats.newest) * 1000 / Frequency());
        LogReadout(stats);
    }
    Publish(live);
}

Live ReadLive() noexcept
{
    std::lock_guard lock(gLiveMutex);
    return gLive;
}

std::string StatusFragment()
{
    const Live live = ReadLive();
    char text[512]{};
    std::snprintf(text, sizeof(text),
        ",\"latencyAvailable\":%s,\"latencyState\":%u,\"latencyFrames\":%u,\"latencyExactPermille\":%u,"
        "\"latencyMeanUs\":%u,\"latencyP99Us\":%u,\"latencyRealUs\":%u,\"latencyGameUs\":%u,\"latencyFgUs\":%u,"
        "\"latencyDisplayUs\":%u,\"latencyAgeMs\":%llu,\"latencyInputPermille\":%u",
        live.available ? "true" : "false", live.state, live.frames, live.exactPermille, live.meanUs, live.p99Us,
        live.realUs, live.gameUs, live.fgUs, live.displayUs,
        static_cast<unsigned long long>(std::min<uint64_t>(live.ageMs, UINT32_MAX)), live.inputPermille);
    return text;
}
}
