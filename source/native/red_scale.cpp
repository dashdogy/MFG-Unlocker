#include "red_scale.h"

#include <Windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>

namespace red_scale
{
namespace
{
using namespace red_scale_policy;
using ComputeSizes = void(__fastcall*)(void* sizes, const void* rect, const void* view);

std::atomic<LogCallback> gLog{nullptr};
std::atomic<HookInstaller> gInstaller{nullptr};
std::atomic<OriginalReader> gReader{nullptr};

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

enum class State : uint32_t { eNew, eWaiting, eReady, eNever };
std::mutex gMutex;                       // the search and the hook
std::atomic<State> gState{State::eNew};
// Written before the hook is in place.
Layout gLayout{};
uintptr_t gBase = 0;
std::atomic<ComputeSizes> gOriginal{nullptr};

std::atomic<bool> gKeeps{false};
std::atomic<bool> gOn{false};            // the game's DLSS is on, as of the last view
std::atomic<float> gGame{0.0f};          // the game's own number, as it is
std::atomic<float> gWanted{0.0f};        // our percentage; 0: the game's
std::atomic<float> gRoomFor{0.0f};       // the one its buffers are made for; 0: the game's, and never less than ours
std::atomic<bool> gBusy{false};          // Before, on one thread at a time
float gWritten = 0.0f, gRoom = 0.0f;     // under gBusy: the scale in the DLSS object as this left it; the last one logged
uint32_t gRoomLines = 0;

uint8_t* DlssObject() noexcept
{
    auto* const renderer = *reinterpret_cast<uint8_t* const*>(gBase + gLayout.renderer);
    return renderer ? *reinterpret_cast<uint8_t* const*>(renderer + gLayout.dlss) : nullptr;
}

// The scale of the engine's buffers for a percentage of ours: those there are, or larger ones when it needs them.
float Buffers(float wanted) noexcept
{
    if (!gKeeps.load(std::memory_order_acquire)) return wanted / 100.0f;
    const float room = gRoomFor.load(std::memory_order_acquire);
    const float made = room > 0.0f ? room / 100.0f : gGame.load(std::memory_order_acquire);
    return made > wanted / 100.0f ? made : wanted / 100.0f;
}

// Before the engine works out a view's sizes: what its buffers are to be made for.
void Before() noexcept
{
    float room = 0.0f, wanted = 0.0f;
    __try
    {
        uint8_t* const dlss = DlssObject();
        const bool on = dlss && dlss[gLayout.on] && dlss[gLayout.ready[0]] && dlss[gLayout.ready[1]] && dlss[gLayout.ready[2]];
        gOn.store(on, std::memory_order_release);
        if (!on || gBusy.exchange(true, std::memory_order_acquire)) return;
        if (dlss[gLayout.dlaa])
        {
            // The engine takes the whole output then, whatever the number is: smaller sizes are drawn into its buffers.
            gGame.store(1.0f, std::memory_order_release);
            gWritten = 0.0f;
        }
        else
        {
            auto& scale = *reinterpret_cast<float*>(dlss + gLayout.scale);
            const float now = scale;
            if (now > 0.05f && now <= 1.0f)
            {
                if (now != gWritten)
                {
                    // The game asked DLSS again: its own new size, and the pick goes over it once more (EngineControl).
                    gGame.store(now, std::memory_order_release);
                    gWanted.store(0.0f, std::memory_order_release);
                    gRoomFor.store(0.0f, std::memory_order_release);
                    gWritten = now;
                }
                wanted = gWanted.load(std::memory_order_acquire);
                room = wanted > 0.0f ? Buffers(wanted) : gGame.load(std::memory_order_acquire);
                if (room != now) gWritten = scale = room;
            }
        }
        if (room == gRoom || gRoomLines >= 60) room = 0.0f;
        else if (room > 0.0f) { gRoom = room; ++gRoomLines; }
        gBusy.store(false, std::memory_order_release);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        gOn.store(false, std::memory_order_release);
        gBusy.store(false, std::memory_order_release);
        room = 0.0f;
    }
    if (room > 0.0f)
        Log(L"DLSS quality: the engine makes its buffers for %.1f %% of the output, and draws at %.1f %%", static_cast<double>(room) * 100.0,
            static_cast<double>(wanted > 0.0f ? wanted : room * 100.0f));
}

void After(void* sizes, const void* view) noexcept
{
    const float wanted = gWanted.load(std::memory_order_acquire);
    if (wanted <= 0.0f || !gOn.load(std::memory_order_acquire)) return;
    __try
    {
        if (static_cast<const uint8_t*>(sizes)[gLayout.fixed]) return;
        uint32_t flags = 0;
        std::memcpy(&flags, static_cast<const uint8_t*>(view) + gLayout.flags, sizeof(flags));
        if (flags & gLayout.scaled) Shrink(*static_cast<Sizes*>(sizes), wanted);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void __fastcall SizesHook(void* sizes, const void* rect, const void* view) noexcept
{
    ComputeSizes original = gOriginal.load(std::memory_order_acquire);
    while (!original)
    {
        const auto reader = gReader.load(std::memory_order_acquire);
        original = reader ? reinterpret_cast<ComputeSizes>(reader()) : nullptr;
        if (!original) { Sleep(0); original = gOriginal.load(std::memory_order_acquire); }
    }
    Before();
    original(sizes, rect, view);
    After(sizes, view);
}

bool Search(HMODULE module) noexcept
{
    __try
    {
        const auto base = reinterpret_cast<uintptr_t>(module);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        const size_t size = nt->OptionalHeader.SizeOfImage;
        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i != nt->FileHeader.NumberOfSections; ++i, ++section)
        {
            const size_t begin = section->VirtualAddress, end = begin + section->Misc.VirtualSize;
            if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE) || end > size) continue;
            Layout found{};
            if (!red_scale_policy::Find({reinterpret_cast<const uint8_t*>(base), size}, begin, end, found)
                || found.renderer >= size - 8 || (found.renderer & 7)) return false;
            gLayout = found;
            gBase = base;
            return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

// 0: there is no renderer yet; 1: its table has the accessor where the engine calls it; -1: something else.
int Judge() noexcept
{
    __try
    {
        const auto renderer = *reinterpret_cast<const uintptr_t*>(gBase + gLayout.renderer);
        if (!renderer) return 0;
        const auto table = *reinterpret_cast<const uintptr_t*>(renderer);
        return table && *reinterpret_cast<const uintptr_t*>(table + gLayout.slot) == gBase + gLayout.accessor ? 1 : -1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

bool Find() noexcept
{
    const State state = gState.load(std::memory_order_acquire);
    if (state == State::eReady) return true;
    if (state == State::eNever || !gInstaller.load(std::memory_order_acquire)) return false;
    std::unique_lock lock(gMutex, std::try_to_lock);
    if (!lock) return false;
    if (gState.load(std::memory_order_acquire) == State::eReady) return true;
    if (!gBase)
    {
        if (!Applies() || !Search(GetModuleHandleW(nullptr)))
        {
            if (Applies()) Log(L"DLSS quality: this version of the game works out its render size in another way; it keeps its own");
            gState.store(State::eNever, std::memory_order_release);
            return false;
        }
        Log(L"DLSS quality: the game's render size function is at +0x%X, its scale's at +0x%X, the renderer at +0x%X (table +0x%X, DLSS "
            L"+0x%X, scale +0x%X)", gLayout.sizes, gLayout.accessor, gLayout.renderer, gLayout.slot, gLayout.dlss, gLayout.scale);
        gState.store(State::eWaiting, std::memory_order_release);
    }
    const int judged = Judge();
    if (!judged) return false;
    void* original = nullptr;
    const bool hooked = judged == 1 && gInstaller.load(std::memory_order_acquire)(reinterpret_cast<void*>(gBase + gLayout.sizes),
        reinterpret_cast<void*>(&SizesHook), &original) && original;
    if (hooked) gOriginal.store(reinterpret_cast<ComputeSizes>(original), std::memory_order_release);
    Log(L"DLSS quality: a pick changes the game's render size live=%d (table %d)", hooked, judged);
    gState.store(hooked ? State::eReady : State::eNever, std::memory_order_release);
    return hooked;
}

bool Read(float& percent) noexcept
{
    if (gState.load(std::memory_order_acquire) != State::eReady || !gOn.load(std::memory_order_acquire)) return false;
    const float wanted = gWanted.load(std::memory_order_acquire), game = gGame.load(std::memory_order_acquire);
    percent = wanted > 0.0f ? wanted : game * 100.0f;
    return percent > 0.0f;
}

bool Exchange(float expected, float wanted) noexcept
{
    float now = 0.0f;
    if (!Read(now) || now != expected || !(wanted > 0.0f) || wanted > 100.0f) return false;
    // The game's own number again: nothing of ours is left.
    const bool own = wanted == gGame.load(std::memory_order_acquire) * 100.0f;
    // The buffers of a larger step stay for a size that happens to be the game's: SetRoom gives them back.
    gWanted.store(own && gRoomFor.load(std::memory_order_acquire) == 0.0f ? 0.0f : wanted, std::memory_order_release);
    return true;
}

float Room() noexcept
{
    const float room = gRoomFor.load(std::memory_order_acquire), game = gGame.load(std::memory_order_acquire) * 100.0f;
    const float wanted = gWanted.load(std::memory_order_acquire);
    if (!gKeeps.load(std::memory_order_acquire)) return wanted > 0.0f ? wanted : game;
    const float made = room > 0.0f ? room : game;
    return made > wanted ? made : wanted;
}
void SetRoom(float percent) noexcept
{
    if (!(percent > 0.0f) || percent > 100.0f) return;
    const float game = gGame.load(std::memory_order_acquire) * 100.0f;
    gRoomFor.store(percent == game ? 0.0f : percent, std::memory_order_release);
    float ours = game;
    if (percent == game) gWanted.compare_exchange_strong(ours, 0.0f, std::memory_order_acq_rel);
}
dlss_quality::Size SizeOf(dlss_quality::Size output, float percent) noexcept { return Drawn(output, percent); }

bool Keeps() noexcept { return gKeeps.load(std::memory_order_acquire); }

// The scale is one of its DLSS object, and Shrink leaves a frame without DLSS alone.
constexpr dlss_quality::EngineScale MakeEngine() noexcept
{
    dlss_quality::EngineScale engine{&Find, &Read, &Exchange, L"the game's render scale", nullptr, &Room, &SetRoom, &SizeOf, &Keeps, true, 1700};
    engine.onlyWithDlss = true;
    return engine;
}
constexpr dlss_quality::EngineScale kEngine = MakeEngine();
}

void SetLogCallback(LogCallback callback) noexcept { gLog.store(callback, std::memory_order_release); }
void SetHookInstaller(HookInstaller installer, OriginalReader reader) noexcept
{
    gReader.store(reader, std::memory_order_release);
    gInstaller.store(installer, std::memory_order_release);
}
void SetKeepsBuffers(bool keeps) noexcept { gKeeps.store(keeps, std::memory_order_release); }

bool Applies() noexcept
{
    static const bool applies = []
    {
        wchar_t path[1024]{};
        const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        const wchar_t* const name = length && length < std::size(path) ? std::wcsrchr(path, L'\\') : nullptr;
        return name && _wcsicmp(name + 1, L"Cyberpunk2077.exe") == 0;
    }();
    return applies;
}

const dlss_quality::EngineScale& Engine() noexcept { return kEngine; }

#ifdef MFG_DLSS_QUALITY_TESTING
namespace testing
{
void Attach(const Layout& layout, uintptr_t base, ComputeSizes original) noexcept
{
    gLayout = layout;
    gBase = base;
    gOriginal.store(original);
    gKeeps.store(true);
    gRoomFor.store(0.0f);
    gOn.store(false);
    gGame.store(0.0f);
    gWanted.store(0.0f);
    gWritten = gRoom = 0.0f;
    gRoomLines = 0;
    gState.store(State::eReady);
}
void Call(void* sizes, const void* rect, const void* view) noexcept { SizesHook(sizes, rect, view); }
}
#endif
}
