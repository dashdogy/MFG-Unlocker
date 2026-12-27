// respawn.1: see respawn_screen.h.
#include "scene_feed/respawn_screen.h"
#include "scene_feed/respawn_policy.h"
#include "single_module.h"
#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>

namespace scene_feed::respawn_screen
{
namespace
{
namespace policy = respawn_policy;

uint8_t* gScale = nullptr;            // the two variables, written before gFound and never after
const uint8_t* gOwnScaling = nullptr;
std::atomic<bool> gFound{false}, gStarted{false}, gYields{false};
std::atomic<float> gApplied{0.0f};
std::mutex gMutex;
policy::Hold gHold;                   // under gMutex

void LogLine(const wchar_t* format, ...) noexcept
{
    wchar_t text[512];
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text, std::size(text), _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(text);
}

// Every page of it committed, and readable or writable data.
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

// The one place in the DLL's read-only data that holds this text on its own.
uint32_t FindText(const uint8_t* image, const IMAGE_NT_HEADERS64* nt, const char* text, size_t length) noexcept
{
    uint32_t found = 0;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
        if ((section->Characteristics & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE)) || !(section->Characteristics & IMAGE_SCN_MEM_READ)
            || section->VirtualAddress >= nt->OptionalHeader.SizeOfImage) continue;
        const uint32_t size = (std::min)(uint32_t(section->Misc.VirtualSize), uint32_t(nt->OptionalHeader.SizeOfImage - section->VirtualAddress));
        const uint8_t* const start = image + section->VirtualAddress;
        if (size < length + 2 || !Allows(start, size, false)) continue;
        for (const uint8_t* at = start + 1; at + length + 1 <= start + size; ++at) {
            at = static_cast<const uint8_t*>(std::memchr(at, text[0], size_t(start + size - length - at)));
            if (!at) break;
            if (at[-1] || std::memcmp(at, text, length + 1)) continue;
            if (found) return 0;
            found = uint32_t(at - image);
        }
    }
    return found;
}

// The variable of this name: its text, and the object the code hands to a constructor beside it.
uint8_t* FindObject(uint8_t* image, const IMAGE_NT_HEADERS64* nt, const char* name, size_t length) noexcept
{
    const uint32_t text = FindText(image, nt, name, length);
    if (!text) return nullptr;
    uint32_t found = 0;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
        if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE) || section->VirtualAddress >= nt->OptionalHeader.SizeOfImage) continue;
        const uint32_t size = (std::min)(uint32_t(section->Misc.VirtualSize), uint32_t(nt->OptionalHeader.SizeOfImage - section->VirtualAddress));
        if (!Allows(image + section->VirtualAddress, size, false)) continue;
        const uint32_t here = policy::FindVariable(image + section->VirtualAddress, size, section->VirtualAddress, text);
        if (here && found && here != found) return nullptr;
        if (here) found = here;
    }
    if (!found || found % 8 || found > nt->OptionalHeader.SizeOfImage - policy::kVariableSize
        || !Allows(image + found, policy::kVariableSize, true)) return nullptr;
    return policy::Variable(image + found, reinterpret_cast<uint64_t>(image + found), reinterpret_cast<uint64_t>(image + text))
        ? image + found : nullptr;
}

const char* Find(uint8_t* image, uint8_t*& scale, const uint8_t*& scaling) noexcept
{
    __try {
        const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return "no_image";
        const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return "no_image";
        uint8_t* const variable = FindObject(image, nt, policy::kScaleName, sizeof(policy::kScaleName) - 1);
        if (!variable) return "scale_not_found";
        const uint64_t name = policy::At<uint64_t>(variable, policy::kName);
        if (!policy::ScaleVariable(variable, reinterpret_cast<uint64_t>(variable), name)) return "scale_unexpected";
        // Without the switch of the engine's own dynamic resolution, whether ours is read at all is not known.
        const uint8_t* const own = FindObject(image, nt, policy::kOwnScaling, sizeof(policy::kOwnScaling) - 1);
        if (!own) return "own_scaling_not_found";
        scale = variable;
        scaling = own;
        return nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return "fault"; }
}

DWORD WINAPI Search(void*) noexcept
{
    // The material system's DLL, by the name the card knows the engine by. Its variables are made as it loads. The reference is
    // kept: what is found lies in it.
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(0, L"materialsystem_dx11.dll", &module)) module = nullptr;
    uint8_t* scale = nullptr;
    const uint8_t* scaling = nullptr;
    const char* why = module ? "" : "no_engine_dll";
    for (int look = 0; module && look < 20 && (why = Find(reinterpret_cast<uint8_t*>(module), scale, scaling)) != nullptr; ++look) Sleep(500);
    if (why) {
        LogLine(L"SCENEFEED_LIVE respawn: its viewport scale was not found (%hs): DLSS runs at the game's own size", why);
        if (module) FreeLibrary(module);
        return 0;
    }
    gScale = scale;
    gOwnScaling = scaling;
    gFound.store(true, std::memory_order_release);
    LogLine(L"SCENEFEED_LIVE respawn: its viewport scale was found (mat_viewportscale, now %.4f, %.4f to %.4f): DLSS modes render at "
        L"their own size through it", double(policy::At<float>(scale, policy::kValue)), double(policy::At<float>(scale, policy::kLeast)),
        double(policy::At<float>(scale, policy::kMost)));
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

bool Engine() noexcept { return gStarted.load(std::memory_order_acquire); }

bool Found() noexcept
{
    if (!gFound.load(std::memory_order_acquire)) return false;
    // The player may switch the engine's own dynamic resolution on and off in the game's settings.
    const bool own = *reinterpret_cast<const volatile int32_t*>(gOwnScaling + policy::kWhole) != 0;
    if (gYields.exchange(own) != own)
        LogLine(own ? L"SCENEFEED_LIVE respawn: the game's own dynamic resolution is on (dvs_enable): it decides the scene's size"
            : L"SCENEFEED_LIVE respawn: the game's own dynamic resolution is off again: the DLSS mode decides the scene's size");
    return !own;
}

float Applied() noexcept { return gApplied.load(std::memory_order_acquire); }

void Want(float scale) noexcept
{
    if (!gFound.load(std::memory_order_acquire)) return;
    const float asked = Found() ? policy::Asked(scale) : 0.0f;
    std::lock_guard lock(gMutex);
    auto* const value = reinterpret_cast<volatile LONG64*>(gScale + policy::kValue);
    const LONG64 now = InterlockedCompareExchange64(value, 0, 0);
    uint64_t write = 0;
    policy::Hold hold = gHold;
    if (!hold.Next(uint64_t(now), asked, write)) {
        gHold = hold;
        if (!hold.ours) gApplied.store(0.0f, std::memory_order_release);    // the player's stands, set in the console since perhaps
        return;
    }
    // The float and the integer beside it go in at once, over what was read; the game reads them on another thread.
    if (InterlockedCompareExchange64(value, LONG64(write), now) != now) return;   // changed under us: the next frame looks again
    gHold = hold;
    const float before = gApplied.exchange(asked, std::memory_order_acq_rel);
    if (before != asked)
        LogLine(L"SCENEFEED_LIVE respawn: the game is told to render its scene at %.4f of the output's width and height%hs",
            double(policy::ValueOf(write)), asked == 0.0f ? ", the player's own setting" : "");
}
}
