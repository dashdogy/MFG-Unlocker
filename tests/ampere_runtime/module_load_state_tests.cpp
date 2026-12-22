// loaderrace.1: a module another thread is still loading reads as not ready, and one that reads as ready has its
// imports filled in. Elden Ring, 22 Dec 2026: the discovery worker hooked sl.pcl while the game's thread was loading it.
#include "module_load_state.h"
#include <atomic>
#include <iostream>
#include <thread>

using module_load_state::Classify;
using module_load_state::ImportUnresolved;
using module_load_state::State;

unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{ ++checks; failures += !ok; std::cout << (ok ? "PASS " : "FAIL ") << text << '\n'; }

// Any system DLL with named imports that this process does not hold already.
constexpr wchar_t kSubject[] = L"msi.dll";

struct NotificationData { ULONG flags; const void* fullName; const void* baseName; void* base; ULONG size; };
using NotificationFn = void (CALLBACK*)(ULONG, const NotificationData*, void*);
using RegisterFn = LONG (NTAPI*)(ULONG, NotificationFn, void*, void**);
using UnregisterFn = LONG (NTAPI*)(void*);

std::atomic<unsigned> notified{0}, notifiedReady{0};
void CALLBACK OnLoad(ULONG reason, const NotificationData* data, void*)
{
    if (reason != 1 || !data) return;
    ++notified;
    if (module_load_state::Read(static_cast<HMODULE>(data->base)) == State::eReady) ++notifiedReady;
}

// The first and the last named import: the loader fills the table in order. Offsets from the module's base.
struct Slots { size_t first = 0, last = 0; uint64_t firstName = 0, lastName = 0; };
Slots FindSlots(HMODULE module)
{
    Slots slots;
    const auto* base = reinterpret_cast<const unsigned char*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress) return slots;
    for (const auto* import = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress); import->Name; ++import) {
        if (!import->OriginalFirstThunk) continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + import->OriginalFirstThunk);
        for (size_t i = 0; names[i].u1.AddressOfData; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal)) continue;
            const size_t slot = import->FirstThunk + i * sizeof(IMAGE_THUNK_DATA64);
            if (!slots.first) { slots.first = slot; slots.firstName = names[i].u1.AddressOfData; }
            slots.last = slot;
            slots.lastName = names[i].u1.AddressOfData;
        }
    }
    return slots;
}

uint64_t ReadSlot(HMODULE module, size_t offset)
{
    uint64_t value = 0;
    SIZE_T read = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const unsigned char*>(module) + offset, &value, sizeof(value), &read)
        && read == sizeof(value) ? value : 0;
}

int wmain()
{
    Check(Classify(true, 9) == State::eReady && Classify(true, 8) == State::eReady && Classify(true, 7) == State::eReady,
        "ready to init, initializing and ready to run are ready");
    bool early = true;
    for (int32_t raw = module_load_state::kLowest; raw < module_load_state::kReadyToInit; ++raw)
        early = early && Classify(true, raw) == State::eNotReady;
    Check(early, "mapping, snapping, failed and unloading states are not ready");
    Check(Classify(true, 10) == State::eUnknown && Classify(true, -6) == State::eUnknown,
        "a value outside the loader's range claims nothing");
    Check(Classify(false, 2) == State::eUnknown && Classify(false, 9) == State::eUnknown,
        "an unverified layout claims nothing");
    Check(ImportUnresolved(0x4A1B2, 0x4A1B2) && ImportUnresolved(0, 0x4A1B2),
        "a slot that still holds its name's RVA, or nothing, is unresolved");
    Check(!ImportUnresolved(0x7FF85E537010, 0x4A1B2), "a slot that holds an address is resolved");

    Check(module_load_state::LayoutKnown(), "the loader layout is verified on this Windows");
    Check(module_load_state::Read(GetModuleHandleW(nullptr)) == State::eReady, "the running executable is ready");
    Check(module_load_state::Read(nullptr) == State::eUnknown, "no module claims nothing");
    int onStack = 0;
    Check(module_load_state::Read(reinterpret_cast<HMODULE>(&onStack)) == State::eUnknown, "an address in no module claims nothing");

    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto add = reinterpret_cast<RegisterFn>(GetProcAddress(ntdll, "LdrRegisterDllNotification"));
    const auto remove = reinterpret_cast<UnregisterFn>(GetProcAddress(ntdll, "LdrUnregisterDllNotification"));
    void* cookie = nullptr;
    const bool registered = add && remove && add(0, &OnLoad, nullptr, &cookie) >= 0 && cookie;
    HMODULE subject = LoadLibraryExW(kSubject, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (registered) remove(cookie);
    if (!subject) { std::cout << "SETUP " << GetLastError() << " the subject DLL did not load\n"; return 2; }
    Check(registered && notified && notifiedReady == notified,
        "Windows' load notification comes when the module is ready, so the pass it asks for finds it");
    Check(module_load_state::Read(subject) == State::eReady, "a loaded module is ready");

    const Slots slots = FindSlots(subject);
    if (!slots.first || slots.first == slots.last) { std::cout << "SETUP the subject DLL has too few named imports\n"; return 2; }
    Check(!ImportUnresolved(ReadSlot(subject, slots.first), slots.firstName)
        && !ImportUnresolved(ReadSlot(subject, slots.last), slots.lastName), "a loaded module's imports are resolved");

    // The race itself: this thread takes references while the other one loads and unloads the same DLL.
    std::atomic<bool> stop{false};
    std::atomic<unsigned> loads{0};
    FreeLibrary(subject);
    std::thread loader([&] {
        const ULONGLONG end = GetTickCount64() + 4000;
        while (GetTickCount64() < end)
            if (const HMODULE loaded = LoadLibraryExW(kSubject, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                ++loads;
                FreeLibrary(loaded);
            }
        stop = true;
    });
    unsigned notReady = 0, ready = 0, unknown = 0, unresolvedNotReady = 0, unresolvedReady = 0;
    while (!stop) {
        HMODULE held = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(subject), &held)) continue;
        if (held == subject) {
            // The state first: a module that is ready now had its imports filled in before.
            const State state = module_load_state::Read(held);
            const uint64_t first = ReadSlot(held, slots.first), last = ReadSlot(held, slots.last);
            const bool unresolved = first == slots.firstName || last == slots.lastName;
            if (state == State::eReady) { ++ready; unresolvedReady += unresolved; }
            else if (state == State::eNotReady) { ++notReady; unresolvedNotReady += unresolved; }
            else ++unknown;
        }
        FreeLibrary(held);
    }
    loader.join();
    std::cout << "RACE loads=" << loads.load() << " ready=" << ready << " not_ready=" << notReady << " unknown=" << unknown
        << " unresolved_while_not_ready=" << unresolvedNotReady << " unresolved_while_ready=" << unresolvedReady << '\n';
    Check(loads > 0 && ready > 0, "the race ran");
    Check(unresolvedNotReady > 0, "a module another thread is still loading was seen, and read as not ready");
    Check(unresolvedReady == 0, "no module read as ready with an import still unresolved");
    Check(unknown == 0, "every referenced module had a readable state");

    std::cout << (failures ? "MODULE_LOAD_STATE_TESTS_FAIL " : "MODULE_LOAD_STATE_TESTS_PASS ") << checks - failures << '/' << checks << '\n';
    return failures ? 1 : 0;
}
