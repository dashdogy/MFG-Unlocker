// menuinput.1: the game stops receiving the mouse and keyboard while the menu holds them, in any game.
//
// Window messages and the executable's GetAsyncKeyState/GetKeyState/GetKeyboardState imports were already held
// (overlay_platform.cpp). Games that read DirectInput or raw input were not: dinput8 reads an exclusive mouse as raw
// input on a thread of its own and hands it to the game through IDirectInputDevice8, and raw input aimed at another
// window or read with GetRawInputBuffer never passes the menu window's procedure (Sekiro, Elden Ring: the game
// reacted to every click and move made in the menu). This puts the policy of menu_input_gate_policy.h on those reads:
// detours on the code bodies, found in System32 dinput8.dll through the tables of a mouse and a keyboard device of
// our own, and on user32's two raw input reads. They call the original first, then neutralize what it returned only
// while the menu holds input. They take no lock, so a game's input thread never waits for the menu.
//
// overlayhooks.1: on user32's entries another overlay's hook may stand already, and it may check that it is the first
// thing there. EA's (IGO64.dll) compares the entry's bytes at every call and, once they are not its own, returns 0 without
// the data. Titanfall 2 takes that for a read that worked and adds the last movement it saw again: the mouse was dead and
// the view crept from the first time the menu had been opened. So the entries keep their bytes: the gate stands beneath
// them, in user32's own import of the kernel call each of them makes.
// overlayhooks.2: beside another overlay's hook that is not deep enough. EA's hook library follows the entry's jump through that
// import once, when it puts its hook there (at launch), and goes straight to win32u.dll from then on, past anything put into the
// import later. The gate held nothing: Titanfall 2 pulled the pointer back to the middle for as long as the menu was open. So
// where somebody else's hook stands on an entry, the gate goes onto the kernel call itself, where every way ends.
#include "menu_input_gate.h"
#include "optiscaler_host.h"
#include "overlay_slots.h"
#include "process_mitigations.h"
#include "provider_image.h"
#include "single_module.h"
#include <MinHook.h>
#include <intrin.h>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>

namespace menu_input_gate
{
namespace
{
constexpr GUID kDirectInput8A{0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kDirectInput8W{0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kSysMouse{0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID kSysKeyboard{0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
// IDirectInputDevice8A/W table slots, in dinput.h's order.
constexpr size_t kGetCapabilities = 3;
constexpr size_t kGetDeviceState = 9;
constexpr size_t kGetDeviceData = 10;
// The mouse's and the keyboard's tables, ANSI and Unicode: at most four bodies of each method.
constexpr size_t kBodies = 4;

using CapabilitiesFn = HRESULT (STDMETHODCALLTYPE*)(void*, DIDEVCAPS*);
using StateFn = HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, void*);
using DataFn = HRESULT (STDMETHODCALLTYPE*)(void*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
using RawDataFn = UINT (WINAPI*)(HRAWINPUT, UINT, void*, UINT*, UINT);
using RawBufferFn = UINT (WINAPI*)(RAWINPUT*, UINT*, UINT);
using CursorPositionFn = BOOL (WINAPI*)(int, int);
using ClipFn = BOOL (WINAPI*)(const RECT*);

// Trampolines have process lifetime; each is published before its detour is enabled.
std::array<std::atomic<void*>, kBodies> gStateOriginals{};
std::array<std::atomic<void*>, kBodies> gDataOriginals{};
std::atomic<void*> gRawDataOriginal{nullptr};
std::atomic<void*> gRawBufferOriginal{nullptr};
std::atomic<void*> gCursorPositionOriginal{nullptr};
std::atomic<void*> gClipOriginal{nullptr};

std::atomic<bool> gWorking{false};
std::atomic<bool> gRawTried{false};
std::atomic<bool> gRawArmed{false};
std::atomic<bool> gPointerArmed{false};
std::atomic<bool> gDirectInputDone{false};  // armed, or refused for good
std::atomic<bool> gDirectInputArmed{false};
// What the gate kept from the game since the last closing.
std::atomic<uint32_t> gStates{0};
std::atomic<uint32_t> gEvents{0};
std::atomic<uint32_t> gRawMouse{0};
std::atomic<uint32_t> gRawKeys{0};
std::atomic<uint32_t> gCursorMoves{0};
std::atomic<uint32_t> gClips{0};
std::atomic<uint32_t> gLogLines{0};

void Log(const wchar_t* format, ...) noexcept
{
    if (gLogLines.fetch_add(1, std::memory_order_relaxed) >= 40) return;
    wchar_t line[320]{};
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(line, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

Device KindOf(void* device) noexcept
{
    DIDEVCAPS caps{};
    caps.dwSize = sizeof(caps);
    const auto capabilities = reinterpret_cast<CapabilitiesFn>((*static_cast<void***>(device))[kGetCapabilities]);
    return capabilities && SUCCEEDED(capabilities(device, &caps)) ? Kind(caps.dwDevType) : Device::eOther;
}

template<size_t I>
HRESULT STDMETHODCALLTYPE DeviceState(void* device, DWORD bytes, void* data)
{
    const auto original = reinterpret_cast<StateFn>(gStateOriginals[I].load(std::memory_order_acquire));
    if (!original) return E_UNEXPECTED; // never enabled before its trampoline was published
    const HRESULT result = original(device, bytes, data);
    if (FAILED(result) || !device || !data || !bytes) return result;
    const DWORD error = GetLastError();
    const Holding holding = single_overlay::MenuInputHolding();
    if (holding.Any() && Holds(holding, KindOf(device)))
    {
        NeutralState(data, bytes);
        gStates.fetch_add(1, std::memory_order_relaxed);
    }
    SetLastError(error);
    return result;
}

template<size_t I>
HRESULT STDMETHODCALLTYPE DeviceData(void* device, DWORD stride, DIDEVICEOBJECTDATA* events, DWORD* count, DWORD flags)
{
    const auto original = reinterpret_cast<DataFn>(gDataOriginals[I].load(std::memory_order_acquire));
    if (!original) return E_UNEXPECTED;
    // DI_BUFFEROVERFLOW succeeds too. Without a buffer the call only counts or flushes.
    const HRESULT result = original(device, stride, events, count, flags);
    if (FAILED(result) || !device || !events || !count || !*count) return result;
    const DWORD error = GetLastError();
    const Holding holding = single_overlay::MenuInputHolding();
    if (holding.Any() && Holds(holding, KindOf(device)))
    {
        const DWORD kept = KeepReleases(events, *count, stride);
        gEvents.fetch_add(*count - kept, std::memory_order_relaxed);
        *count = kept;
    }
    SetLastError(error);
    return result;
}

// OptiScaler's own menu reads its input there; beside it, this menu shares the screen and lets OptiScaler work.
bool FromOptiScaler(const void* caller) noexcept
{
    const HMODULE module = optiscaler_host::Module();
    if (!module) return false;
    const auto* image = reinterpret_cast<const unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    const auto address = reinterpret_cast<uintptr_t>(caller);
    const auto base = reinterpret_cast<uintptr_t>(image);
    return address >= base && address - base < nt->OptionalHeader.SizeOfImage;
}

UINT WINAPI RawData(HRAWINPUT input, UINT command, void* data, UINT* size, UINT headerSize)
{
    const auto original = reinterpret_cast<RawDataFn>(gRawDataOriginal.load(std::memory_order_acquire));
    if (!original) return UINT(-1);
    const UINT result = original(input, command, data, size, headerSize);
    if (result == UINT(-1) || !data || command != RID_INPUT || headerSize != sizeof(RAWINPUTHEADER)
        || result < sizeof(RAWINPUTHEADER)) return result;
    const DWORD error = GetLastError();
    const Holding holding = single_overlay::MenuInputHolding();
    if (holding.Any() && !FromOptiScaler(_ReturnAddress()))
    {
        const Held held = NeutralPacket(data, result, holding);
        if (held == Held::eMouse) gRawMouse.fetch_add(1, std::memory_order_relaxed);
        else if (held == Held::eKey) gRawKeys.fetch_add(1, std::memory_order_relaxed);
    }
    SetLastError(error);
    return result;
}

UINT WINAPI RawBuffer(RAWINPUT* data, UINT* size, UINT headerSize)
{
    const auto original = reinterpret_cast<RawBufferFn>(gRawBufferOriginal.load(std::memory_order_acquire));
    if (!original) return UINT(-1);
    // With a buffer, *size is its capacity.
    const UINT capacity = data && size ? *size : 0;
    const UINT result = original(data, size, headerSize);
    if (result == UINT(-1) || !result || !data || headerSize != sizeof(RAWINPUTHEADER)) return result;
    const DWORD error = GetLastError();
    const Holding holding = single_overlay::MenuInputHolding();
    if (holding.Any() && !FromOptiScaler(_ReturnAddress()))
    {
        const BufferHeld held = NeutralBuffer(data, capacity, result, holding);
        gRawMouse.fetch_add(held.mouse, std::memory_order_relaxed);
        gRawKeys.fetch_add(held.keys, std::memory_order_relaxed);
    }
    SetLastError(error);
    return result;
}

// menucursor.1: while the menu holds the mouse, nobody else moves or clips the pointer it follows: DirectInput's
// exclusive mouse and games park, recentre or clip the hidden pointer, from modules the executable's own imports
// (overlay_platform.cpp) do not cover. The menu's own moves run inside its InternalScope and pass.
BOOL WINAPI CursorPosition(int x, int y)
{
    const auto original = reinterpret_cast<CursorPositionFn>(gCursorPositionOriginal.load(std::memory_order_acquire));
    if (!original) return FALSE;
    if (single_overlay::MenuInputHolding().mouse && !FromOptiScaler(_ReturnAddress()))
    {
        gCursorMoves.fetch_add(1, std::memory_order_relaxed);
        return TRUE;
    }
    return original(x, y);
}

// A clip asked for meanwhile is put back when the menu closes. Releasing the clip always passes: the executable's
// ClipCursor import has already recorded its own clip when it releases it here.
BOOL WINAPI Clip(const RECT* clip)
{
    const auto original = reinterpret_cast<ClipFn>(gClipOriginal.load(std::memory_order_acquire));
    if (!original) return FALSE;
    if (!clip || !single_overlay::MenuInputHolding().mouse || FromOptiScaler(_ReturnAddress())) return original(clip);
    single_overlay::MenuRecordClip(*clip);
    gClips.fetch_add(1, std::memory_order_relaxed);
    return original(nullptr);
}

const std::array<void*, kBodies> kStateDetours{reinterpret_cast<void*>(&DeviceState<0>),
    reinterpret_cast<void*>(&DeviceState<1>), reinterpret_cast<void*>(&DeviceState<2>),
    reinterpret_cast<void*>(&DeviceState<3>)};
const std::array<void*, kBodies> kDataDetours{reinterpret_cast<void*>(&DeviceData<0>),
    reinterpret_cast<void*>(&DeviceData<1>), reinterpret_cast<void*>(&DeviceData<2>),
    reinterpret_cast<void*>(&DeviceData<3>)};

// Whether the entry is nothing but a jump through its module's own import table, as user32's GetRawInputData is.
bool OnlyForwards(HMODULE owner, const void* entry) noexcept
{
    const auto* const code = static_cast<const unsigned char*>(entry);
    if (code[0] != 0xFF || code[1] != 0x25) return false;
    int32_t displacement = 0;
    std::memcpy(&displacement, code + 2, sizeof(displacement));
    return single_overlay::slots::ImageSlot(owner,
        reinterpret_cast<void**>(const_cast<unsigned char*>(code + 6 + displacement)));
}

// Whether another module's hook stands on this entry: it starts with a jump that leads out of the module.
bool HookedByAnother(HMODULE owner, const void* entry) noexcept
{
    const auto* const code = static_cast<const unsigned char*>(entry);
    if (code[0] == 0xE9)
    {
        int32_t displacement = 0;
        std::memcpy(&displacement, code + 1, sizeof(displacement));
        return !single_overlay::slots::ImageEntry(owner, const_cast<unsigned char*>(code + 5 + displacement));
    }
    if (code[0] == 0xFF && code[1] == 0x25) return !OnlyForwards(owner, entry);
    return code[0] == 0x48 && code[1] == 0xB8 && code[10] == 0xFF && code[11] == 0xE0; // mov rax, address; jmp rax
}

// The kernel call itself, win32u.dll's entry of this name: `mov r10, rcx; mov eax, number`, as Windows has it. Null where there is
// none, or where somebody's hook stands on that as well.
void* KernelCall(const char* name) noexcept
{
    const HMODULE win32u = GetModuleHandleW(L"win32u.dll");
    void* const call = win32u ? reinterpret_cast<void*>(GetProcAddress(win32u, name)) : nullptr;
    return single_overlay::slots::ImageEntry(win32u, call) && !std::memcmp(call, "\x4C\x8B\xD1\xB8", 4) ? call : nullptr;
}

// Puts `detour` beneath the user32 entry that makes the kernel call `name` (win32u.dll), in user32's import of it. False
// where user32 makes the call some other way (Windows before that import), or the slot does not hold win32u's own entry.
bool Beneath(HMODULE user32, const char* name, void* detour, std::atomic<void*>& original) noexcept
{
    const HMODULE win32u = GetModuleHandleW(L"win32u.dll");
    void* const call = win32u ? reinterpret_cast<void*>(GetProcAddress(win32u, name)) : nullptr;
    if (!single_overlay::slots::ImageEntry(win32u, call)) return false;
    void** slot = nullptr;
    single_overlay::slots::VisitImports<true>(user32, [&](const char* library, const char* symbol, void** at) {
        if (_stricmp(library, "win32u.dll") || std::strcmp(symbol, name)) return true;
        slot = at;
        return false;
    });
    if (!slot || protected_pointer::ReadPointer(reinterpret_cast<uintptr_t>(slot)) != call) return false;
    const std::unique_ptr<single_overlay::slots::Batch> batch(new (std::nothrow) single_overlay::slots::Batch);
    if (!batch) return false;
    // Published before the slot is: a call may come through at once. It stays valid if the slot is taken back.
    original.store(call, std::memory_order_release);
    return batch->Add(user32, slot, call, detour, name) && batch->Publish();
}

struct Queued
{
    void* target = nullptr;
    void* detour = nullptr;
    bool verified = false;
};

// Creates the hook, publishes its trampoline and queues it. The worker applies the queue in one stop of the
// process's threads and checks each target decodes to its detour.
bool Queue(void* target, void* detour, std::atomic<void*>& original) noexcept
{
    void* trampoline = nullptr;
    if (MH_CreateHook(target, detour, &trampoline) != MH_OK || !trampoline) return false;
    original.store(trampoline, std::memory_order_release);
    if (MH_QueueEnableHook(target) == MH_OK) return true;
    MH_RemoveHook(target);
    original.store(nullptr, std::memory_order_release);
    return false;
}

// Applies the queue and marks each hook whose target now decodes to its detour. Returns how many do.
size_t Apply(Queued* hooks, size_t count) noexcept
{
    if (!count || MH_ApplyQueued() != MH_OK) return 0;
    size_t verified = 0;
    for (size_t index = 0; index < count; ++index)
    {
        hooks[index].verified = provider_image::MinHookRelay(hooks[index].target, hooks[index].detour) != nullptr;
        verified += hooks[index].verified ? 1 : 0;
    }
    return verified;
}

void ArmUser32() noexcept
{
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    const auto entry = [&](const char* name) {
        void* const target = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, name)) : nullptr;
        return single_overlay::slots::ImageEntry(user32, target) ? target : nullptr;
    };
    void* const data = entry("GetRawInputData");
    void* const buffer = entry("GetRawInputBuffer");
    void* const position = entry("SetCursorPos");
    void* const clip = entry("ClipCursor");
    Queued hooks[4]{};
    void* beneath[4]{};
    void* asked[4]{};       // the entry each of `hooks` is for
    size_t count = 0, under = 0, others = 0, kernel = 0;
    // Where user32 does more than the kernel call (GetRawInputBuffer), OptiScaler's own read could not be told from the
    // game's beneath it (FromOptiScaler): hooked on the entry while nobody else is there.
    const auto queue = [&](void* target, void* at, void* detour, std::atomic<void*>& original) {
        if (!at || !Queue(at, detour, original)) return false;
        asked[count] = target;
        hooks[count++] = {at, detour};
        return true;
    };
    const auto place = [&](void* target, const char* call, void* detour, std::atomic<void*>& original) {
        if (!target) return;
        const bool foreign = HookedByAnother(user32, target);
        others += foreign ? 1 : 0;
        if (foreign && queue(target, KernelCall(call), detour, original)) ++kernel;
        else if ((foreign || OnlyForwards(user32, target)) && Beneath(user32, call, detour, original)) beneath[under++] = target;
        else if (!foreign) queue(target, target, detour, original);
    };
    place(data, "NtUserGetRawInputData", reinterpret_cast<void*>(&RawData), gRawDataOriginal);
    place(buffer, "NtUserGetRawInputBuffer", reinterpret_cast<void*>(&RawBuffer), gRawBufferOriginal);
    place(position, "NtUserSetCursorPos", reinterpret_cast<void*>(&CursorPosition), gCursorPositionOriginal);
    place(clip, "NtUserClipCursor", reinterpret_cast<void*>(&Clip), gClipOriginal);
    Apply(hooks, count);
    const auto on = [&](void* target) {
        for (size_t index = 0; index < under; ++index) if (beneath[index] == target) return target != nullptr;
        for (size_t index = 0; index < count; ++index) if (asked[index] == target) return hooks[index].verified;
        return false;
    };
    gRawArmed.store(on(data) && on(buffer), std::memory_order_release);
    gPointerArmed.store(on(position) && on(clip), std::memory_order_release);
    Log(L"MFG_PROXY_UI menu input gate: raw input %ls (GetRawInputData=%d GetRawInputBuffer=%d); pointer %ls "
        L"(SetCursorPos=%d ClipCursor=%d)",
        gRawArmed.load() ? L"held while the menu holds input" : L"not held", on(data) ? 1 : 0, on(buffer) ? 1 : 0,
        gPointerArmed.load() ? L"kept for the menu while it holds the mouse" : L"not kept", on(position) ? 1 : 0,
        on(clip) ? 1 : 0);
    Log(L"MFG_PROXY_UI menu input gate: %zu of 4 stand on the kernel call, %zu beneath user32's entries, %zu on them; another "
        L"overlay's hook on %zu", kernel, under, count - kernel, others);
}

// Adds a table's bodies of GetDeviceState and GetDeviceData that are System32 dinput8's and not seen before.
void Collect(void* device, HMODULE dinput, void* (&states)[kBodies], uint32_t& stateCount,
    void* (&datas)[kBodies], uint32_t& dataCount) noexcept
{
    if (!device) return;
    void** const table = *static_cast<void***>(device);
    const auto add = [&](void* body, void* (&bodies)[kBodies], uint32_t& count) {
        if (!single_overlay::slots::ImageEntry(dinput, body) || count >= kBodies) return;
        for (uint32_t index = 0; index < count; ++index) if (bodies[index] == body) return;
        bodies[count++] = body;
    };
    add(table[kGetDeviceState], states, stateCount);
    add(table[kGetDeviceData], datas, dataCount);
}

template<class InputT, class DeviceT>
void CollectFrom(HMODULE dinput, const GUID& iid, void* (&states)[kBodies], uint32_t& stateCount,
    void* (&datas)[kBodies], uint32_t& dataCount) noexcept
{
    using CreateFn = HRESULT (WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
    const auto create = reinterpret_cast<CreateFn>(GetProcAddress(dinput, "DirectInput8Create"));
    InputT* input = nullptr;
    if (!create || FAILED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, iid,
            reinterpret_cast<void**>(&input), nullptr)) || !input) return;
    // Never acquired: creating the devices only shows their tables.
    for (const GUID* guid : {&kSysMouse, &kSysKeyboard})
    {
        DeviceT* device = nullptr;
        if (SUCCEEDED(input->CreateDevice(*guid, &device, nullptr)) && device)
        {
            Collect(device, dinput, states, stateCount, datas, dataCount);
            device->Release();
        }
    }
    input->Release();
}

// Once the process has loaded System32 dinput8.dll. False while it has not (a later opening looks again).
bool ArmDirectInput() noexcept
{
    wchar_t path[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (!length || length >= MAX_PATH || wcscat_s(path, L"\\dinput8.dll")) return false;
    HMODULE dinput = nullptr;
    // Pinned: the hooks live in its code. A game folder's dinput8.dll (this module, a proxy) is never this one.
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, path, &dinput) || !dinput
        || dinput == single_module::Self())
        return false;
    gDirectInputDone.store(true, std::memory_order_release);
    void* states[kBodies]{};
    void* datas[kBodies]{};
    uint32_t stateCount = 0, dataCount = 0;
    CollectFrom<IDirectInput8W, IDirectInputDevice8W>(dinput, kDirectInput8W, states, stateCount, datas, dataCount);
    CollectFrom<IDirectInput8A, IDirectInputDevice8A>(dinput, kDirectInput8A, states, stateCount, datas, dataCount);
    Queued hooks[2 * kBodies]{};
    size_t count = 0;
    uint32_t stateHooks = 0, dataHooks = 0;
    // overlayhooks.1: a body another overlay hooked is left to it. There is nothing to stand beneath, and one that checks
    // its hook would stop reading the mouse for the game.
    uint32_t others = 0;
    const auto foreign = [&](void* body) { const bool hooked = HookedByAnother(dinput, body); others += hooked ? 1 : 0; return hooked; };
    for (uint32_t index = 0; index < stateCount; ++index)
        if (!foreign(states[index]) && Queue(states[index], kStateDetours[index], gStateOriginals[index]))
        {
            hooks[count++] = {states[index], kStateDetours[index]};
            ++stateHooks;
        }
    for (uint32_t index = 0; index < dataCount; ++index)
        if (!foreign(datas[index]) && Queue(datas[index], kDataDetours[index], gDataOriginals[index]))
        {
            hooks[count++] = {datas[index], kDataDetours[index]};
            ++dataHooks;
        }
    Apply(hooks, count);
    stateHooks = dataHooks = 0;
    for (size_t index = 0; index < count; ++index)
    {
        if (!hooks[index].verified) continue;
        bool state = false;
        for (uint32_t body = 0; body < stateCount; ++body) state = state || hooks[index].target == states[body];
        ++(state ? stateHooks : dataHooks);
    }
    const bool armed = stateHooks && dataHooks;
    gDirectInputArmed.store(armed, std::memory_order_release);
    Log(L"MFG_PROXY_UI menu input gate: DirectInput %ls (GetDeviceState %u of %u bodies, GetDeviceData %u of %u; "
        L"mouse and keyboard tables, ANSI and Unicode; another overlay's hook on %u)",
        armed ? L"mouse and keyboard held while the menu holds input" : L"not held",
        stateHooks, stateCount, dataHooks, dataCount, others);
    return true;
}

DWORD WINAPI Worker(void*)
{
    const MH_STATUS initialized = MH_Initialize();
    if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED)
    {
        gRawTried.store(true, std::memory_order_release);
        gDirectInputDone.store(true, std::memory_order_release);
        Log(L"MFG_PROXY_UI menu input gate: off (MinHook %d)", static_cast<int>(initialized));
    }
    else
    {
        if (!gRawTried.exchange(true, std::memory_order_acq_rel)) ArmUser32();
        if (!gDirectInputDone.load(std::memory_order_acquire)) ArmDirectInput();
    }
    gWorking.store(false, std::memory_order_release);
    return 0;
}
}

void Arm() noexcept
{
    if (gRawTried.load(std::memory_order_acquire) && gDirectInputDone.load(std::memory_order_acquire)) return;
    if (gWorking.exchange(true, std::memory_order_acq_rel)) return;
    static const bool supported = [] {
        const bool compatible = HookMitigationsSupported();
        if (!compatible)
            Log(L"MFG_PROXY_UI menu input gate: off (strict CFG/CET policy); the game keeps DirectInput and raw input");
        return compatible;
    }();
    if (!supported)
    {
        gRawTried.store(true, std::memory_order_release);
        gDirectInputDone.store(true, std::memory_order_release);
        gWorking.store(false, std::memory_order_release);
        return;
    }
    // The thread runs this module's hooks' arming; keep the image for its lifetime.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&Worker), &pinned);
    if (const HANDLE thread = CreateThread(nullptr, 0, &Worker, nullptr, 0, nullptr)) CloseHandle(thread);
    else gWorking.store(false, std::memory_order_release);
}

void ReportClosed() noexcept
{
    const uint32_t states = gStates.exchange(0, std::memory_order_relaxed);
    const uint32_t events = gEvents.exchange(0, std::memory_order_relaxed);
    const uint32_t mouse = gRawMouse.exchange(0, std::memory_order_relaxed);
    const uint32_t keys = gRawKeys.exchange(0, std::memory_order_relaxed);
    const uint32_t moves = gCursorMoves.exchange(0, std::memory_order_relaxed);
    const uint32_t clips = gClips.exchange(0, std::memory_order_relaxed);
    Log(L"MFG_PROXY_UI menu input gate, menu closed: kept from the game DirectInput states=%u events=%u, raw mouse=%u "
        L"keys=%u; pointer moves held=%u clips held=%u (raw %ls, pointer %ls, DirectInput %ls)", states, events, mouse,
        keys, moves, clips, gRawArmed.load(std::memory_order_acquire) ? L"held" : L"not held",
        gPointerArmed.load(std::memory_order_acquire) ? L"kept" : L"not kept",
        gDirectInputArmed.load(std::memory_order_acquire) ? L"held"
            : gDirectInputDone.load(std::memory_order_acquire) ? L"not held" : L"not loaded");
}
}
