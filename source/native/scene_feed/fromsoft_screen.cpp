// SceneFeed live: FromSoftware's CS engine asked for a resolution (fromsoft_screen.h).
#include "scene_feed/fromsoft_screen.h"
#include "scene_feed/fromsoft_policy.h"
#include "single_module.h"
#include <Windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>

namespace scene_feed::fromsoft_screen
{
namespace
{
namespace fp = fromsoft_policy;
// The RTTI type names, with their terminating zeros (`bytes`), the newer generation first; `shown`: for the log.
struct WindowClass
{
    const char* name;
    size_t bytes;
    const char* shown;
    fp::Generation generation;
    size_t objectBytes;   // of the object, read to find its screen settings (Elden Ring: 0x6C, 0xD0)
};
constexpr char kCsName[] = ".?AVCSWindowImp@CS@@", kSprjName[] = ".?AVCSWindowImp@NS_SPRJ@@";
constexpr WindowClass kWindowClasses[] = {
    {kCsName, sizeof(kCsName), "CS::CSWindowImp", fp::Generation::eCs, 0x300},
    {kSprjName, sizeof(kSprjName), "NS_SPRJ::CSWindowImp", fp::Generation::eSprj, 0x400},
};
constexpr size_t kObjectBytes = 0x400;   // the most of them
std::atomic<const WindowClass*> gClass{&kWindowClasses[0]};   // the one Detect found
const char* ClassName() noexcept { return gClass.load()->shown; }
fp::Generation GenerationNow() noexcept { return gClass.load()->generation; }
constexpr ULONGLONG kLookMs = 500;       // between looks for a window object that was not found (or was lost)
constexpr uint32_t kMaxObjects = 4;      // distinct objects of the class kept from a look (one is wanted)

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[760]{};   // single_module keeps 768 characters of a line, its time stamp included
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE fromsoft ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

// ---- reading and writing memory the game may change or let go of meanwhile
bool CopyGuarded(void* to, const void* from, size_t size) noexcept
{
    __try {
        std::memcpy(to, from, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool WriteGuarded(uintptr_t at, int32_t value) noexcept
{
    __try {
        *reinterpret_cast<volatile int32_t*>(at) = value;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// fromsoftres.4: a width and height as one aligned 8-byte store (`at` 8-byte aligned), which the engine's update, reading
// the pair as one 8-byte value (0x140E95E30), sees either all old or all new. fromsoftres.5: the current struct's pairs
// are only 4-byte aligned (+0x74); x64 stores those too, and the engine only compares them.
bool WritePairGuarded(uintptr_t at, int32_t width, int32_t height) noexcept
{
    __try {
        *reinterpret_cast<volatile uint64_t*>(at) = uint64_t(uint32_t(width)) | (uint64_t(uint32_t(height)) << 32);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The committed, readable region holding `address` (no guard page): its bounds, or false. Never on every frame (KnownMemory).
std::atomic<uint32_t> gAsked{0};
bool ReadableRegion(uintptr_t address, uintptr_t& begin, uintptr_t& end) noexcept
{
    gAsked.fetch_add(1, std::memory_order_relaxed);
    MEMORY_BASIC_INFORMATION memory{};
    if (!address || VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) != sizeof(memory)) return false;
    begin = uintptr_t(memory.BaseAddress);
    end = begin + memory.RegionSize;
    const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
        | PAGE_EXECUTE_WRITECOPY;
    return memory.State == MEM_COMMIT && (memory.Protect & readable) && !(memory.Protect & (PAGE_GUARD | PAGE_NOACCESS));
}

// ---- the game's executable as mapped: its read-only data (RTTI locators, vtables) and its writable data (RTTI type
// descriptors, globals)
struct Image
{
    const uint8_t* base = nullptr;
    using Part = fp::ImagePart;
    Part parts[40];
    size_t count = 0;
};

bool ReadImage(Image& image) noexcept
{
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections && image.count < std::size(image.parts); ++index, ++section) {
        const DWORD flags = section->Characteristics;
        Image::Part& part = image.parts[image.count++];
        part.begin = base + section->VirtualAddress;
        part.size = section->Misc.VirtualSize ? section->Misc.VirtualSize : section->SizeOfRawData;
        part.readOnly = (flags & IMAGE_SCN_MEM_READ) && !(flags & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE));
        part.writable = (flags & IMAGE_SCN_MEM_WRITE) && !(flags & IMAGE_SCN_MEM_EXECUTE);
    }
    image.base = base;
    return image.count != 0;
}

// The class's vtable from its RTTI (fromsoft_policy.h FindClassVtable): the type descriptor in writable data, the
// complete object locator that names it and the vtable after a pointer to the locator in read-only data.
bool FindVtableGuarded(const Image& image, const WindowClass& wanted, fp::ClassVtable& found) noexcept
{
    __try {
        found = fp::FindClassVtable(image.base, image.parts, image.count, wanted.name, wanted.bytes);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        found.vtable = 0;
        found.why = "fault";
        return false;
    }
}

// The objects of the class the executable's globals point to (an FD4 singleton is one such pointer): every 8-byte value in
// its writable data that could be an allocation (8-byte aligned) and leads to the vtable. Regions are asked about once
// each (the last few kept), so no guard page is ever touched.
struct ObjectScan
{
    uintptr_t vtable = 0;
    uintptr_t found[kMaxObjects]{};
    uint32_t count = 0;      // distinct objects (more than kMaxObjects are counted, not kept)
    uint64_t pointers = 0;   // values looked at
};

void ScanObjects(const Image& image, ObjectScan& scan) noexcept
{
    struct Region { uintptr_t begin = 0, end = 0; bool readable = false; } regions[16];
    uint32_t next = 0;
    for (size_t index = 0; index < image.count; ++index) {
        const Image::Part& part = image.parts[index];
        if (!part.writable) continue;
        for (size_t at = 0; at + 8 <= part.size; at += 8) {
            uint64_t value = 0;
            std::memcpy(&value, part.begin + at, sizeof(value));
            if ((value & 0x7) || value < 0x10000 || value > 0x7FFFFFFFFFF0ull) continue;
            bool known = false, readable = false;
            for (const Region& region : regions)
                if (value >= region.begin && value + 8 <= region.end) { known = true; readable = region.readable; break; }
            if (!known) {
                Region region;
                region.readable = ReadableRegion(uintptr_t(value), region.begin, region.end);
                if (!region.end) continue;
                regions[next++ % std::size(regions)] = region;
                readable = region.readable && value + 8 <= region.end;
            }
            if (!readable) continue;
            ++scan.pointers;
            uint64_t first = 0;
            if (!CopyGuarded(&first, reinterpret_cast<const void*>(uintptr_t(value)), sizeof(first)) || first != scan.vtable) continue;
            bool seen = false;
            for (uint32_t kept = 0; kept < scan.count && kept < kMaxObjects; ++kept) seen = seen || scan.found[kept] == uintptr_t(value);
            if (seen) continue;
            if (scan.count < kMaxObjects) scan.found[scan.count] = uintptr_t(value);
            ++scan.count;
        }
    }
}

bool ScanObjectsGuarded(const Image& image, ObjectScan& scan) noexcept
{
    __try {
        ScanObjects(image, scan);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// askonce.1: `bytes` of the game's memory at `address`, as many as are readable there (KnownMemory). Under gMutex.
fp::KnownMemory gKnown;
size_t ReadKnown(uint64_t address, void* to, size_t bytes) noexcept
{
    const size_t size = gKnown.Readable(address, bytes, [](uintptr_t at, uintptr_t& begin, uintptr_t& end) noexcept {
        LARGE_INTEGER start{}, done{}, frequency{};
        QueryPerformanceCounter(&start);
        const bool readable = ReadableRegion(at, begin, end);
        QueryPerformanceCounter(&done);
        QueryPerformanceFrequency(&frequency);
        const double took = frequency.QuadPart ? double(done.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart) : 0.0;
        static std::atomic<uint32_t> logged{0};
        if (took > 1.0 && logged.fetch_add(1) < 8)
            Log(L"Windows took %.1f ms to say whether the game's memory can be read there (%llu MB); its answer is kept", took,
                static_cast<unsigned long long>((end - begin) >> 20));
        return readable;
    });
    if (!size) return 0;
    if (CopyGuarded(to, reinterpret_cast<const void*>(uintptr_t(address)), size)) return size;
    gKnown.Forget();   // the game let go of it
    return 0;
}

// The first kObjectBytes of the object (fewer where its region ends sooner).
size_t ReadObject(uintptr_t object, uint8_t* bytes) noexcept { return ReadKnown(object, bytes, gClass.load()->objectBytes); }

// fromsoftres.3: `bytes` of the game's memory at `address`, all inside one committed, readable region (the engine's
// size lists, which it frees and builds again at every change of the screen settings).
bool ReadGuarded(uint64_t address, void* to, size_t bytes) noexcept { return bytes && ReadKnown(address, to, bytes) == bytes; }

// ---- state: Askable and Ask run on the presenting thread, under gMutex
std::mutex gMutex;
std::once_flag gDetectOnce;
std::atomic<uintptr_t> gVtable{0};
uintptr_t gWindow = 0;   // the window object the scan found, kept while it starts with the class's vtable
uintptr_t gObject = 0;   // the same once its screen settings are found too
fp::Found gFound;
uint32_t gAskedWidth = 0, gAskedHeight = 0;
ULONGLONG gLookedMs = 0;
bool gLoggedFound = false;
std::atomic<const char*> gWhy{""};
std::atomic<int32_t> gMode{-1};
// fromsoftres.3: the engine's size lists, read at Askable, and what was last logged of them. fromsoftres.4: read once,
// again when the screen mode changes and every kListsMs (the display's modes rarely change; fromsoftres.3 read them
// every second), every kListsRetryMs while not found.
constexpr ULONGLONG kListsMs = 30000;
constexpr ULONGLONG kListsRetryMs = 5000;
fp::SizeLists gLists;
// sekirores.1: for the older generation, the sizes of the display's modes instead.
fp::SizeList gDisplay;
wchar_t gDisplayName[CCHDEVICENAME]{};
ULONGLONG gDisplayMs = 0;
std::atomic<HWND> gGameWindow{nullptr};
// borderless.1: full screen is a borderless window over the display (SetWindow); the player's mode is borderless and the structs
// hold full screen for an ask of ours; the size of the window's display, read every kDisplayNowMs while borderless.
std::atomic<bool> gFullScreenIsWindow{false};
std::atomic<bool> gBorderless{false};
constexpr ULONGLONG kDisplayNowMs = 2000;
fp::DisplaySize gDisplayNow;
ULONGLONG gDisplayNowAt = 0;
ULONGLONG gListsMs = 0;
int32_t gListsMode = -1;
uint32_t gListsSlowLogs = 0;
uint64_t gListsLogged = 0;
uint32_t gListsLogs = 0;
// fromsoftres.3: the last ask, read back kReadBackMs after it.
constexpr ULONGLONG kReadBackMs[] = {100, 1000, 3000};
struct PendingAsk
{
    bool on = false;
    ULONGLONG at = 0;
    int32_t mode = -1, width = 0, height = 0, oldWidth = 0, oldHeight = 0;
    uint32_t step = 0;
    bool switched = false;   // borderless.1: with a change of the screen mode
};
PendingAsk gPending;
// fromsoftres.5: the player's own resolution, read before an ask of ours replaced it; `held`: put back in the engine's
// structs while the game still renders at the size asked (gAskedWidth x gAskedHeight).
constexpr ULONGLONG kPutBackMs = 1000;     // after the ask: the engine's resize is over by then
constexpr ULONGLONG kReturnedMs = 10000;   // a return to the player's size sooner after it is not the player's doing
struct PlayerSize
{
    int32_t mode = -1, width = 0, height = 0;
    bool held = false;
    ULONGLONG heldAt = 0;
};
PlayerSize gPlayer;
bool gOurs = false;                      // the structs hold a size asked here
bool gReturned = false;                  // TakeReturned
std::atomic<bool> gHeld{false};          // gPlayer.held, for GiveBack's early way out
void HoldLocked(bool held) noexcept
{
    gPlayer.held = held;
    gHeld = held;
    if (held) gPlayer.heldAt = GetTickCount64();
}

// borderless.1: the size of the display the game's window is on, in its pixels whatever the display's scaling. Under gMutex.
const fp::DisplaySize& DisplayNowLocked() noexcept
{
    const ULONGLONG now = GetTickCount64();
    if (gDisplayNowAt && gDisplayNow.width && now - gDisplayNowAt < kDisplayNowMs) return gDisplayNow;
    gDisplayNowAt = now;
    gDisplayNow = {};
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    const HWND window = gGameWindow.load();
    if (window && GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)
        && EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode))
        gDisplayNow = {mode.dmPelsWidth, mode.dmPelsHeight};
    return gDisplayNow;
}

// borderless.1: the screen mode an ask goes to now.
int32_t AskModeLocked() noexcept
{
    const int32_t mode = gMode.load();
    return mode == int32_t(fp::ScreenMode::eBorderless) && gFullScreenIsWindow.load() ? int32_t(fp::ScreenMode::eFullScreen) : mode;
}

void Fail(const char* why, const char*& out) noexcept
{
    gWhy = why;
    out = why;
}

// The sizes of `list` as text ("1280x720 1920x1080 ..."), cut short with "..." where `count` characters end.
void SizesText(const fp::SizeList& list, wchar_t* text, size_t count) noexcept
{
    if (!count) return;
    text[0] = L'\0';
    size_t used = 0;
    for (uint32_t index = 0; index < list.count; ++index) {
        wchar_t size[32]{};
        const int length = swprintf_s(size, L"%s%ux%u", index ? L" " : L"", list.sizes[2 * index], list.sizes[2 * index + 1]);
        if (length <= 0) break;
        if (used + size_t(length) + 4 >= count) {
            wcscat_s(text, count, L" ...");
            return;
        }
        wcscat_s(text, count, size);
        used += size_t(length);
    }
}

// sekirores.1: the sizes of the display the game's window is on, read once for a display. The older generation offers its
// player those, and takes no other in full screen as far as is known. Under gMutex.
void RefreshDisplayLocked() noexcept
{
    const ULONGLONG now = GetTickCount64();
    if (gDisplayMs && now - gDisplayMs < kListsRetryMs) return;
    gDisplayMs = now;
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    const HWND window = gGameWindow.load();
    const bool known = window && GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
    if (gDisplay.count && (!known || !wcscmp(monitor.szDevice, gDisplayName))) return;
    fp::SizeList list;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    for (DWORD index = 0; index < 4096 && EnumDisplaySettingsW(known ? monitor.szDevice : nullptr, index, &mode); ++index)
        fp::AddSize(list, mode.dmPelsWidth, mode.dmPelsHeight);
    gDisplay = list;
    wcscpy_s(gDisplayName, known ? monitor.szDevice : L"");
    if (gListsLogs >= 8) return;
    ++gListsLogs;
    wchar_t sizes[440]{};
    SizesText(list, sizes, std::size(sizes));
    Log(L"the display's modes stand for the engine's size lists, which are not known for this generation: %u sizes (%u modes): %ls",
        list.count, list.entries, sizes);
}

// sekirores.1: what the window object holds where no screen settings were found in it: every number that could be a side of a
// resolution, and those small ones right beside them, with their places. Twice at most.
void LogObject(const uint8_t* bytes, size_t size) noexcept
{
    static std::atomic<uint32_t> logged{0};
    if (logged.fetch_add(1) >= 2) return;
    const auto side = [&](size_t at) {
        int32_t value = 0;
        if (at + sizeof(value) > size) return false;
        std::memcpy(&value, bytes + at, sizeof(value));
        return value >= 200 && value <= 16384;
    };
    wchar_t line[640]{};
    size_t used = 0;
    for (size_t at = 0; at + sizeof(int32_t) <= size; at += sizeof(int32_t)) {
        int32_t value = 0;
        std::memcpy(&value, bytes + at, sizeof(value));
        const bool beside = value >= 0 && value < 200 && ((at >= 4 && side(at - 4)) || side(at + 4));
        if (!side(at) && !beside) continue;
        const int wrote = swprintf_s(line + used, std::size(line) - used, L" +0x%llX=%d", static_cast<unsigned long long>(at), value);
        if (wrote > 0) used += size_t(wrote);
        if (used + 24 < std::size(line)) continue;
        Log(L"window object:%ls", line);
        line[0] = L'\0';
        used = 0;
    }
    if (used) Log(L"window object:%ls", line);
}

// fromsoftres.3: the engine's size lists from the window object (FindSizeLists), where they were last found first (the
// engine builds them again at the same place). Logged when what is found (the active mode's list included) changes.
// Under gMutex.
void RefreshListsLocked() noexcept
{
    if (GenerationNow() == fp::Generation::eSprj) { RefreshDisplayLocked(); return; }
    const ULONGLONG now = GetTickCount64();
    const int32_t modeNow = gMode.load();
    if (gListsMs && now - gListsMs < (gLists.found ? kListsMs : kListsRetryMs) && modeNow == gListsMode) return;
    gListsMs = now;
    gListsMode = modeNow;
    LARGE_INTEGER start{}, end{}, frequency{};
    QueryPerformanceCounter(&start);
    const auto read = [](uint64_t address, void* to, size_t bytes) { return ReadGuarded(address, to, bytes); };
    uint8_t bytes[kObjectBytes]{};
    const size_t size = gObject ? ReadObject(gObject, bytes) : 0;
    fp::SizeLists lists;
    lists.why = size ? "no_lists" : "no_object";
    if (size && gLists.found && gLists.at + 3 * sizeof(uint64_t) <= size) {
        bool all = true;
        for (size_t mode = 0; mode < 3 && all; ++mode) {
            uint64_t pointer = 0;
            std::memcpy(&pointer, bytes + gLists.at + mode * sizeof(uint64_t), sizeof(pointer));
            all = fp::ReadSizeList(pointer, read, lists.lists[mode]);
        }
        if (all) {
            lists.found = true;
            lists.at = gLists.at;
            lists.rows = 1;
            lists.why = "found";
        }
    }
    if (!lists.found && size) {
        gKnown.Forget();   // the search follows whatever the object holds: only into memory asked about just now
        lists = fp::FindSizeLists(bytes, size, read);
    }
    gLists = lists;
    // fromsoftres.4: the read is on the presenting thread; one that takes a while is said (a few times).
    QueryPerformanceCounter(&end);
    QueryPerformanceFrequency(&frequency);
    const double took = frequency.QuadPart ? double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart) : 0.0;
    if (took > 2.0 && gListsSlowLogs < 4) {
        ++gListsSlowLogs;
        Log(L"reading the engine's size lists took %.1f ms (%hs, %u rows)", took, lists.why, lists.rows);
    }
    // What was found, as one number: the lists' place and sizes and the active mode (FNV-1a).
    const int32_t mode = gMode.load();
    uint64_t key = 14695981039346656037ull;
    const auto mix = [&key](uint64_t value) { key = (key ^ value) * 1099511628211ull; };
    mix(lists.found);
    mix(lists.at);
    mix(uint64_t(uint32_t(mode)));
    mix(lists.rows);
    for (const fp::SizeList& list : lists.lists) {
        mix(list.entries);
        for (uint32_t index = 0; index < 2 * list.count; ++index) mix(list.sizes[index]);
    }
    if (key == gListsLogged || gListsLogs >= 8) return;
    gListsLogged = key;
    ++gListsLogs;
    if (!lists.found) {
        Log(L"the engine's size lists were not found (%hs, %u rows of three): the DLSS mode's own size is asked, which the engine takes only if its list for the mode holds it",
            lists.why, lists.rows);
        return;
    }
    wchar_t sizes[440]{};
    const int32_t asks = AskModeLocked();
    if (asks >= 0 && asks <= 2) SizesText(lists.lists[asks], sizes, std::size(sizes));
    Log(L"the engine's size lists at +0x%llX: window %u sizes (%u entries), full screen %u (%u), borderless %u (%u); %hs takes %ls",
        static_cast<unsigned long long>(lists.at), lists.lists[0].count, lists.lists[0].entries, lists.lists[1].count,
        lists.lists[1].entries, lists.lists[2].count, lists.lists[2].entries, fp::ScreenModeName(asks), sizes);
}

// fromsoftres.5: the player's own resolution back in both structs (fromsoft_policy.h PlanPutBack), the current one first:
// an update between the two stores then applies the size the game has already. Under gMutex.
void PutBackLocked(const fp::ScreenBlock& current, const fp::ScreenBlock& wanted, bool reached) noexcept
{
    if (gPlayer.mode != gPending.mode) return;
    const fp::PutBack plan = fp::PlanPutBack(gFound, current, wanted, gPending.mode, gPending.width, gPending.height,
        gPlayer.width, gPlayer.height);
    if (!plan.write) return;
    const bool written = WritePairGuarded(gObject + plan.currentAt, gPlayer.width, gPlayer.height)
        && WritePairGuarded(gObject + plan.wantedAt, gPlayer.width, gPlayer.height);
    if (!written) { gObject = 0; return; }
    gOurs = false;
    HoldLocked(reached);
    static std::atomic<uint32_t> logged{0};
    if (logged.fetch_add(1) < 12)
        Log(L"the player's own %hs resolution %dx%d is back in the engine's settings, so that it saves that one; %hs",
            fp::ScreenModeName(gPending.mode), gPlayer.width, gPlayer.height,
            reached ? "the game goes on rendering at the size asked" : "the game did not follow the ask");
}

// borderless.1: the player's borderless again, with their own full-screen resolution, in the wanted struct: the mode first, so that
// no update changes to full screen at that resolution. Under gMutex, the window object found.
void BorderlessLocked(const char* reason) noexcept
{
    const size_t block = gFound.wanted, pair = size_t(fp::ScreenMode::eFullScreen) * 8;
    gBorderless = false;
    gOurs = false;
    gPending.on = false;
    HoldLocked(false);
    if (!gObject || block == SIZE_MAX) return;
    bool written = WriteGuarded(gObject + block + size_t(gFound.shape.pairs) * 8, int32_t(fp::ScreenMode::eBorderless));
    if (written && fp::PlausibleSize(gPlayer.width, gPlayer.height))
        written = WritePairGuarded(gObject + block + pair, gPlayer.width, gPlayer.height);
    gPlayer = {};
    static std::atomic<uint32_t> logged{0};
    if (logged.fetch_add(1) < 12)
        Log(L"asked the engine for the player's borderless again (%hs)%hs", reason, written ? "" : ": its settings could not be written");
    if (!written) gObject = 0;
}

// fromsoftres.3: the last ask read back from the engine's two structs, kReadBackMs after it: taken, put back, replaced,
// still waiting or the mode changed (fromsoft_policy.h JudgeAsk), with what the game renders then. Under gMutex.
void WatchAskLocked(uint32_t gameWidth, uint32_t gameHeight) noexcept
{
    if (!gPending.on) return;
    if (!gObject || gPending.mode < 0 || gPending.mode > 2) { gPending.on = false; return; }
    const ULONGLONG since = GetTickCount64() - gPending.at;
    if (since < kReadBackMs[gPending.step]) return;
    uint8_t bytes[kObjectBytes]{};
    const size_t size = ReadObject(gObject, bytes);
    fp::ScreenBlock current, wanted;
    const bool haveCurrent = size && fp::ReadBlock(bytes, size, gFound.current, current, gFound.shape);
    const bool haveWanted = size && gFound.wanted != SIZE_MAX && fp::ReadBlock(bytes, size, gFound.wanted, wanted, gFound.shape);
    if (!haveCurrent) {
        Log(L"after %llu ms the window object could not be read for the ask for %dx%d", static_cast<unsigned long long>(since),
            gPending.width, gPending.height);
        gPending.on = false;
        return;
    }
    const int32_t mode = gPending.mode;
    const fp::AskOutcome outcome = fp::JudgeAsk(current, haveWanted ? &wanted : nullptr, mode, gPending.width, gPending.height,
        gPending.oldWidth, gPending.oldHeight, gPending.switched);
    Log(L"after %llu ms the ask for %dx%d in %hs is %hs: wanted struct %hs %dx%d, current struct %hs %dx%d; the game renders %ux%u",
        static_cast<unsigned long long>(since), gPending.width, gPending.height, fp::ScreenModeName(mode), fp::AskOutcomeName(outcome),
        haveWanted ? fp::ScreenModeName(wanted.mode) : "-", haveWanted ? wanted.width[mode] : 0, haveWanted ? wanted.height[mode] : 0,
        fp::ScreenModeName(current.mode), current.width[mode], current.height[mode], gameWidth, gameHeight);
    // fromsoftres.5: applied, and the game renders at it (or did not follow within the last look): the player's own again.
    const bool reached = gameWidth == uint32_t(gPending.width) && gameHeight == uint32_t(gPending.height);
    if (outcome == fp::AskOutcome::eTaken && gOurs && haveWanted
        && ((reached && since >= kPutBackMs) || gPending.step + 1 >= std::size(kReadBackMs))) {
        PutBackLocked(current, wanted, reached);
        gPending.on = false;
        return;
    }
    ++gPending.step;
    // borderless.1: an engine that did not come to full screen within the last look is not left with the mode in its settings.
    if (gPending.switched && gPending.step >= std::size(kReadBackMs) && outcome == fp::AskOutcome::eWaiting) {
        BorderlessLocked("the engine did not take full screen");
        return;
    }
    if (gPending.step >= std::size(kReadBackMs) || outcome == fp::AskOutcome::ePutBack || outcome == fp::AskOutcome::eReplaced
        || outcome == fp::AskOutcome::eModeChanged)
        gPending.on = false;
}

// The object and its screen settings, checked against the game's size now (or the size last asked). Under gMutex.
bool LocateLocked(uint32_t gameWidth, uint32_t gameHeight, const char*& why) noexcept
{
    uint8_t bytes[kObjectBytes]{};
    if (gObject) {
        // The current struct where it was found, still a screen settings struct for the game's size or the size asked
        // (once the engine applied an ask it holds the ask a frame or two before the game renders at it).
        const size_t size = ReadObject(gObject, bytes);
        fp::ScreenBlock block;
        // fromsoftres.5: or the player's own, put back while the game renders at the size asked.
        if (size && fp::ReadBlock(bytes, size, gFound.current, block, gFound.shape)
            && (fp::ScreenStruct(block, gameWidth, gameHeight, gAskedWidth, gAskedHeight,
                    block.mode == int32_t(fp::ScreenMode::eBorderless) ? DisplayNowLocked() : fp::DisplaySize{})
                || (gPlayer.held && block.mode == gPlayer.mode
                    && fp::ScreenStruct(block, uint32_t(gPlayer.width), uint32_t(gPlayer.height))))) {
            gFound.block = block;
            gMode = block.mode;
            return true;
        }
        static std::atomic<uint32_t> lost{0};
        if (lost.fetch_add(1) < 8)
            Log(L"the screen settings at +0x%llX no longer read as the game's %ux%u (mode %d, %dx%d); looking again",
                static_cast<unsigned long long>(gFound.current), gameWidth, gameHeight, block.mode,
                block.mode >= 0 && block.mode <= 2 ? block.width[block.mode] : 0,
                block.mode >= 0 && block.mode <= 2 ? block.height[block.mode] : 0);
        gObject = 0;
    }
    const ULONGLONG now = GetTickCount64();
    if (gLookedMs && now - gLookedMs < kLookMs) { why = gWhy.load(); return false; }
    gLookedMs = now;
    Image image;
    if (!ReadImage(image)) { Fail("image", why); return false; }
    // fromsoftres.2: the window object the last scan found, while it still starts with the class's vtable; the
    // executable's data (14 MB in Elden Ring) is scanned again only when it does not.
    if (gWindow) {
        uint64_t first = 0;
        if (!ReadGuarded(gWindow, &first, sizeof(first)) || first != gVtable.load()) {
            Log(L"%hs at 0x%llX is gone; looking again", ClassName(), static_cast<unsigned long long>(gWindow));
            gWindow = 0;
            gKnown.Forget();
        }
    }
    if (!gWindow) {
        ObjectScan scan;
        scan.vtable = gVtable.load();
        if (!ScanObjectsGuarded(image, scan)) { Fail("object_scan_fault", why); return false; }
        if (scan.count != 1) {
            static std::atomic<uint32_t> logged{0};
            if (logged.fetch_add(1) < 4) Log(L"%hs objects found: %u (of %llu pointers looked at); one is needed", ClassName(), scan.count,
                static_cast<unsigned long long>(scan.pointers));
            Fail(scan.count ? "objects_many" : "object_not_found", why);
            return false;
        }
        gWindow = scan.found[0];
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1) < 4) Log(L"%hs object at 0x%llX (of %llu pointers looked at)", ClassName(),
            static_cast<unsigned long long>(gWindow), static_cast<unsigned long long>(scan.pointers));
    }
    const size_t size = ReadObject(gWindow, bytes);
    const fp::Found found = !size ? fp::Found{}
        : gPlayer.held ? fp::FindScreenBlockOf(GenerationNow(), bytes, size, gameWidth, gameHeight, uint32_t(gPlayer.width), uint32_t(gPlayer.height), DisplayNowLocked())
        : fp::FindScreenBlockOf(GenerationNow(), bytes, size, gameWidth, gameHeight, gAskedWidth, gAskedHeight, DisplayNowLocked());
    if (!found.found) {
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1) < 4) Log(L"%hs at 0x%llX: no screen settings for the game's %ux%u (%hs, %u structs, %u of the shape)", ClassName(),
            static_cast<unsigned long long>(gWindow), gameWidth, gameHeight, found.why, found.candidates, found.shapes);
        if (size) LogObject(bytes, size);
        Fail(found.why && *found.why ? found.why : "no_screen_struct", why);
        return false;
    }
    gObject = gWindow;
    gFound = found;
    gMode = found.block.mode;
    if (!gLoggedFound) {
        gLoggedFound = true;
        Log(L"%hs at 0x%llX (vtable RVA 0x%llX): screen settings current at +0x%llX, wanted (asks written here) at +0x%llX (%hs), mode %hs; window %dx%d, full screen %dx%d, borderless %dx%d",
            ClassName(), static_cast<unsigned long long>(gObject), static_cast<unsigned long long>(gVtable.load() - uintptr_t(image.base)),
            static_cast<unsigned long long>(found.current),
            static_cast<unsigned long long>(found.wanted != SIZE_MAX ? found.wanted : found.current),
            found.why, fp::ScreenModeName(found.block.mode), found.block.width[0], found.block.height[0], found.block.width[1],
            found.block.height[1], found.block.width[2], found.block.height[2]);
    }
    return true;
}

// Under gMutex. `own`: the player's resolution again (GiveBack), which the engine had before and is not looked up.
bool AskLocked(uint32_t gameWidth, uint32_t gameHeight, uint32_t width, uint32_t height, bool own, const char*& why) noexcept
{
    if (!LocateLocked(gameWidth, gameHeight, why)) return false;
    const fp::Write planned = fp::PlanWrite(gFound, width, height, gFullScreenIsWindow.load());
    if (!planned.write) { Fail(planned.why, why); return false; }
    const int32_t mode = planned.mode;
    const bool switches = planned.modeAt != SIZE_MAX;   // borderless.1
    int32_t oldWidth = gFound.block.width[mode], oldHeight = gFound.block.height[mode];
    // fromsoftres.4: a size the engine's list for the mode does not hold is not asked for. The engine would write the
    // desktop's size over it, after rebuilding its lists from the display's modes (0.4 s without a frame, 23:23:41).
    if (!own && gLists.found && !fp::Listed(gLists.lists[mode], width, height)) {
        static std::atomic<uint32_t> logged{0};
        if (logged.fetch_add(1) < 4)
            Log(L"not asked for %ux%u in %hs: the engine's list for the mode does not hold it", width, height, fp::ScreenModeName(mode));
        Fail("not_listed", why);
        return false;
    }
    // fromsoftres.4: the pair as one 8-byte store where it is aligned (the engine reads it as one); else the height
    // first, as before.
    const uintptr_t pairAt = gObject + planned.widthAt;
    const bool whole = !(pairAt & 0x7) && planned.heightAt == planned.widthAt + 4;
    bool written = whole ? WritePairGuarded(pairAt, int32_t(width), int32_t(height))
        : WriteGuarded(gObject + planned.heightAt, int32_t(height)) && WriteGuarded(pairAt, int32_t(width));
    // borderless.1: the pair before the mode: an update in between finds a full-screen size that is not in use.
    if (written && switches) written = WriteGuarded(gObject + planned.modeAt, mode);
    const bool differ = !switches && fp::NeedsDifference(gFound, width, height, gameWidth, gameHeight);
    if (written && differ) {
        written = WritePairGuarded(gObject + gFound.current + size_t(mode) * 8, int32_t(gameWidth), int32_t(gameHeight));
        oldWidth = int32_t(gameWidth);
        oldHeight = int32_t(gameHeight);
    }
    if (!written) {
        gObject = 0;
        Fail("write_fault", why);
        return false;
    }
    // fromsoftres.5: what the structs held is the player's own, unless an ask of ours is still in them.
    if (!gOurs || gPlayer.mode != mode) {
        gPlayer.mode = mode;
        gPlayer.width = gFound.block.width[mode];
        gPlayer.height = gFound.block.height[mode];
    }
    gOurs = int32_t(width) != gPlayer.width || int32_t(height) != gPlayer.height;
    if (switches) gBorderless = true;
    gMode = mode;
    HoldLocked(false);
    gAskedWidth = width;
    gAskedHeight = height;
    gWhy = "asked";
    Log(L"asked the engine for %ux%u in %hs (its %hs resolution was %dx%d; the game renders %ux%u; written at +0x%llX%hs%hs; %hs)",
        width, height, fp::ScreenModeName(mode), fp::ScreenModeName(mode), oldWidth, oldHeight, gameWidth, gameHeight,
        static_cast<unsigned long long>(planned.widthAt), whole ? " as one store" : " in two stores",
        differ ? ", the current struct set to the game's size" : "",
        own ? "the player's own" : gLists.found ? "in the engine's list for the mode" : "the engine's lists not known");
    if (switches) Log(L"the player's borderless is full screen meanwhile, which the chain shows as a borderless window over the display");
    gPending = PendingAsk{true, GetTickCount64(), mode, int32_t(width), int32_t(height), oldWidth, oldHeight, 0, switches};
    return true;
}
} // namespace

bool Detect() noexcept
{
    std::call_once(gDetectOnce, [] {
        Image image;
        fp::ClassVtable found, named;
        const WindowClass* half = nullptr;   // a class whose name is there and whose vtable is not
        bool read = ReadImage(image);
        for (const WindowClass& wanted : kWindowClasses) {
            if (!read) break;
            found = fp::ClassVtable{};
            read = FindVtableGuarded(image, wanted, found);
            if (found.vtable) { gClass = &wanted; break; }
            if (found.names && !half) { half = &wanted; named = found; }
        }
        gVtable = found.vtable;
        if (!found.vtable && half) { gClass = half; found = named; }
        if (found.vtable)
            Log(L"FromSoftware engine: %hs's vtable at RVA 0x%llX; the DLSS mode's resolution is asked of the engine in full screen and borderless",
                ClassName(), static_cast<unsigned long long>(found.vtable - uintptr_t(image.base)));
        else if (!read)
            Log(L"the executable's image could not be read for the window object's class (%hs)", found.why);
        else if (found.names)   // the name without its vtable (another engine's name has none: nothing is logged)
            Log(L"%hs's name is in the executable but its vtable was not found (%hs: %u names, %u locators, %u vtables); the engine is not asked",
                ClassName(), found.why, found.names, found.locators, found.vtables);
    });
    return gVtable.load() != 0;
}

bool DetectCs() noexcept { return Detect() && GenerationNow() == fp::Generation::eCs; }

void SetWindow(void* window, bool fullScreenIsWindow) noexcept
{
    gGameWindow = static_cast<HWND>(window);
    gFullScreenIsWindow = fullScreenIsWindow;
}

bool Askable(uint32_t gameWidth, uint32_t gameHeight, const char*& why) noexcept
{
    why = "";
    if (!Detect()) { why = "not_fromsoft"; return false; }
    try {
        std::lock_guard lock(gMutex);
        // fromsoftres.3: the last ask read back (before the struct is checked again: an engine that put back a size of
        // its own may no longer be at the game's).
        WatchAskLocked(gameWidth, gameHeight);
        // fromsoftres.5: the engine went back to the player's resolution, which its settings hold.
        if (gPlayer.held && gameWidth == uint32_t(gPlayer.width) && gameHeight == uint32_t(gPlayer.height)) {
            gReturned = GetTickCount64() - gPlayer.heldAt >= kReturnedMs;
            HoldLocked(false);
        }
        if (!LocateLocked(gameWidth, gameHeight, why)) return false;
        // borderless.1: another mode than the one asked for, with no ask on its way: the player's own choice since.
        if (gBorderless && !gPending.on && gFound.block.mode != int32_t(fp::ScreenMode::eFullScreen)) {
            gBorderless = false;
            gOurs = false;
            HoldLocked(false);
            gPlayer = {};
        }
        if (gFound.block.mode == int32_t(fp::ScreenMode::eWindow)) { Fail("windowed", why); return false; }
        if (gFound.block.mode == int32_t(fp::ScreenMode::eBorderless) && !gFullScreenIsWindow) { Fail("borderless", why); return false; }
        RefreshListsLocked();
        gWhy = "";
        return true;
    } catch (...) {
        why = "exception";
        return false;
    }
}

bool Ask(uint32_t gameWidth, uint32_t gameHeight, uint32_t width, uint32_t height, const char*& why) noexcept
{
    why = "";
    if (!Detect()) { why = "not_fromsoft"; return false; }
    try {
        std::lock_guard lock(gMutex);
        return AskLocked(gameWidth, gameHeight, width, height, false, why);
    } catch (...) {
        why = "exception";
        return false;
    }
}

bool TakeReturned() noexcept
{
    try {
        std::lock_guard lock(gMutex);
        const bool returned = gReturned;
        gReturned = false;
        return returned;
    } catch (...) {
        return false;
    }
}

void GiveBack(uint32_t gameWidth, uint32_t gameHeight) noexcept
{
    if (!gHeld.load() && !gBorderless.load()) return;
    try {
        std::lock_guard lock(gMutex);
        if (gBorderless) {
            // borderless.1: looked for again on the next frame where it was not found.
            const char* why = "";
            if (!LocateLocked(gameWidth, gameHeight, why)) return;
            if (gPending.on || gFound.block.mode == int32_t(fp::ScreenMode::eFullScreen)) BorderlessLocked("no DLSS mode wants a size");
            else gBorderless = false;   // the player's own choice since
            return;
        }
        if (!gPlayer.held) return;
        if (gameWidth == uint32_t(gPlayer.width) && gameHeight == uint32_t(gPlayer.height)) { HoldLocked(false); return; }
        const char* why = "";
        if (AskLocked(gameWidth, gameHeight, uint32_t(gPlayer.width), uint32_t(gPlayer.height), true, why)) gPending.on = false;
    } catch (...) {}
}

uint32_t ListedSizes(uint32_t* pairs, uint32_t capacity) noexcept
{
    if (!pairs || !capacity) return 0;
    try {
        std::lock_guard lock(gMutex);
        const int32_t mode = AskModeLocked();
        const bool display = GenerationNow() == fp::Generation::eSprj;
        if (!gObject || (!display && !gLists.found) || mode < 0 || mode > 2) return 0;
        const fp::SizeList& list = display ? gDisplay : gLists.lists[mode];
        const uint32_t count = list.count < capacity ? list.count : capacity;
        std::memcpy(pairs, list.sizes, size_t(count) * 2 * sizeof(uint32_t));
        return count;
    } catch (...) {
        return 0;
    }
}

uint32_t Asked() noexcept { return gAsked.load(std::memory_order_relaxed); }
const char* LastWhy() noexcept { return gWhy.load(); }
const char* ModeName() noexcept { return fp::ScreenModeName(gMode.load()); }
}
