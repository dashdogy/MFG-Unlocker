// fromsoftfps.1 (was eldenfps.1-2): the byte shapes of FromSoftware's frame limit, Elden Ring's 60 Hz lock and Sekiro's
// speed fix (fromsoft_fps_policy.h), on the exact bytes of eldenring.exe 2.7.2.0 around its sites, on Sekiro's shapes
// as SekiroFpsUnlockAndMore documents them (sekiro.exe ships its code encrypted), and on the cases that must leave
// the game alone.
#include "fromsoft_fps_policy.h"
#include <cstdio>
#include <string>
#include <vector>

using namespace fromsoft_fps;

namespace {
int failures = 0;
void Check(bool condition, const char* what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++failures;
}
// eldenring.exe 2.7.2.0 file 0x00E856A5: the 1/30 s and 1/60 s stores of the frame-time switch.
const std::vector<uint8_t> kTickBytes = {
    0x88, 0x08, 0x3D, 0xEB, 0x79, 0x89, 0x73, 0x18, 0xC7, 0x43, 0x1C, 0x89, 0x88, 0x88, 0x3C, 0xEB,
    0x6D, 0x89, 0x73, 0x18, 0xEB, 0xC7, 0x89, 0x73, 0x18, 0xC7, 0x43, 0x1C, 0x89, 0x88, 0x08, 0x3D};
constexpr size_t kTickAt = 8;   // C7 43 1C 89 88 88 3C EB 6D
// Elden Ring's three other 1/60 s stores (eldenring.exe 2.7.2.0 +0x18A6BD3, +0x18A6BDA and +0x1A5E60E).
const std::vector<uint8_t> kOtherStores = {
    0xC7, 0x45, 0xD0, 0x89, 0x88, 0x88, 0x3C, 0xC7, 0x45, 0xD4, 0x89, 0x88, 0x88, 0x3C, 0x0F, 0x29, 0x4D, 0xC0, 0xE8,
    0x90, 0xC7, 0x41, 0x04, 0x89, 0x88, 0x88, 0x3C, 0xC7, 0x41, 0x64, 0x00, 0x00};
// eldenring.exe 2.7.2.0 file 0x019F050D: the 60 Hz lock.
const std::vector<uint8_t> kLockBytes = {
    0x4C, 0x01, 0x00, 0x00, 0x48, 0x89, 0x45, 0xEF, 0xEB, 0x0E, 0xC7, 0x45, 0xEF, 0x3C, 0x00, 0x00,
    0x00, 0xC7, 0x45, 0xF3, 0x01, 0x00, 0x00, 0x00, 0x8B, 0x87, 0xBC, 0x0E, 0x00, 0x00, 0x44, 0x8B};
constexpr size_t kLockAt = 8;   // EB 0E C7 45 EF 3C 00 00 00 C7 45 F3 01 00 00 00
// Sekiro's frame tick as SekiroFpsUnlockAndMore documents it: mov dword ptr [rbx+18], 1/60; mov [rbx+270], r13.
const std::vector<uint8_t> kSekiroTick = {0x90, 0xC7, 0x43, 0x18, 0x89, 0x88, 0x88, 0x3C, 0x4C, 0x89, 0xAB, 0x70, 0x02, 0x00, 0x00};
constexpr size_t kSekiroTickAt = 1;
// Sekiro's speed fix: addss; shufps; sqrtps; mulss xmm0,[rip+0x029240E8]; comiss.
const std::vector<uint8_t> kSpeedBytes = {0xF3, 0x0F, 0x58, 0xD0, 0x0F, 0xC6, 0xD2, 0x00, 0x0F, 0x51, 0xC2, 0xF3, 0x0F,
    0x59, 0x05, 0xE8, 0x40, 0x92, 0x02, 0x0F, 0x2F, 0xF8};

template<class Match>
size_t Count(const std::vector<uint8_t>& bytes, Match match, size_t& first)
{
    return CountMatches(bytes.data(), bytes.size(), match, first);
}
size_t Pacers(const std::vector<uint8_t>& bytes, size_t& first)
{
    return Count(bytes, [](const uint8_t* p, size_t n) { return IsPacerStore(p, n); }, first);
}
std::vector<uint8_t> Text(const std::string& text)
{
    return std::vector<uint8_t>(text.begin(), text.end());
}
}  // namespace

int main()
{
    size_t first = 0;
    // ---- the frame limit
    Check(Pacers(kTickBytes, first) == 1 && first == kTickAt, "Elden Ring: one 1/60 s store through rbx, not the 1/30 s one");
    Check(Read32(kTickBytes.data() + first + kTickImmediate) == 0x3C888889u, "its immediate is the stock 1/60 s");
    Check(ShapeAfter(kTickBytes.data() + first, kTickBytes.size() - first) == TickShape::eJumpShort,
        "Elden Ring's store is followed by a short jump");
    Check(Pacers(kOtherStores, first) == 0, "Elden Ring's other 1/60 s stores ([rbp], [rcx]) are not the pacer's");
    Check(Count(kOtherStores, [](const uint8_t* p, size_t n) { return IsSixtyStore(p, n); }, first) == 2 && first == 0,
        "they are 1/60 s stores all the same (counted to two)");
    Check(Pacers(kSekiroTick, first) == 1 && first == kSekiroTickAt, "Sekiro: its [rbx+18] store is the pacer's");
    Check(ShapeAfter(kSekiroTick.data() + first, kSekiroTick.size() - first) == TickShape::eSprjStore,
        "Sekiro's store is followed by mov [rbx+270], r13");
    for (const uint8_t low : {uint8_t(0x88), uint8_t(0x90)}) {
        auto bytes = kTickBytes;
        bytes[kTickAt + kTickImmediate] = low;
        Check(Pacers(bytes, first) == 1, "a 1/60 s immediate rounded to 88 or 90 still matches");
    }
    {
        auto bytes = kTickBytes;
        const uint32_t changed = FrameTimeBits(120);
        memcpy(bytes.data() + kTickAt + kTickImmediate, &changed, sizeof(changed));
        Check(Pacers(bytes, first) == 0, "an already changed frame time is left alone");
        bytes = kTickBytes;
        bytes[kTickAt + 1] = 0x44;   // r/m 100: a SIB byte follows, another instruction shape
        Check(Pacers(bytes, first) == 0, "a store with a SIB byte is not the pacer's");
        const std::vector<uint8_t> cut(kTickBytes.begin(), kTickBytes.begin() + kTickAt + kStoreLength - 1);
        Check(Pacers(cut, first) == 0, "a store cut short at the end of a region is not read past it");
    }
    // ChooseTick: the one store through rbx; failing that, the one through rbx with a known shape after it.
    {
        TickCandidate eldenRing[4] = {{0, true, TickShape::eJumpShort}, {1, false, TickShape::eUnknown},
            {2, false, TickShape::eUnknown}, {3, false, TickShape::eUnknown}};
        Check(ChooseTick(eldenRing, 4) == 0, "Elden Ring's four stores: the one through rbx");
        TickCandidate two[3] = {{0, true, TickShape::eUnknown}, {1, true, TickShape::eSprjStore}, {2, false, TickShape::eUnknown}};
        Check(ChooseTick(two, 3) == 1, "two stores through rbx: the one with a known shape after it");
        TickCandidate alike[2] = {{0, true, TickShape::eJumpShort}, {1, true, TickShape::eSprjStore}};
        Check(ChooseTick(alike, 2) == SIZE_MAX, "two through rbx, both with a known shape: nothing is changed");
        TickCandidate none[2] = {{0, false, TickShape::eJumpShort}, {1, false, TickShape::eUnknown}};
        Check(ChooseTick(none, 2) == SIZE_MAX && ChooseTick(none, 0) == SIZE_MAX, "none through rbx: nothing is changed");
    }

    // ---- Elden Ring's 60 Hz lock
    Check(Count(kLockBytes, [](const uint8_t* p, size_t n) { return IsRefreshLock(p, n); }, first) == 1 && first == kLockAt,
        "the 2.7.2.0 60 Hz lock is found once");
    Check(Read32(kLockBytes.data() + first + kLockNumerator) == 60u && Read32(kLockBytes.data() + first + kLockDenominator) == 1u,
        "its immediates are the 60/1 refresh rate");
    Check(kLockBytes[first - 4] == 0x48 && kLockBytes[first - 3] == 0x89 && kLockBytes[first - 2] == 0x45
            && kLockBytes[first - 1] == static_cast<uint8_t>(kLockBytes[first + 4]),
        "the branch before it stores a 64-bit rational at the same [rbp-11]");
    {
        auto bytes = kLockBytes;
        bytes[kLockAt + kLockNumerator] = 120;
        Check(Count(bytes, [](const uint8_t* p, size_t n) { return IsRefreshLock(p, n); }, first) == 0,
            "an already raised refresh is left alone");
        bytes = kLockBytes;
        bytes[kLockAt + kLockDenominator] = 0;
        Check(Count(bytes, [](const uint8_t* p, size_t n) { return IsRefreshLock(p, n); }, first) == 0,
            "a lock with another denominator is not matched");
    }
    Check(RaiseRefresh(60, 1, 120) && RaiseRefresh(0, 0, 120) && RaiseRefresh(60000, 1001, 120) && RaiseRefresh(0, 1, 144),
        "60 Hz, 59.94 Hz and unspecified rates are raised on a 120 Hz display");
    Check(!RaiseRefresh(120, 1, 120) && !RaiseRefresh(144, 1, 120) && !RaiseRefresh(119880, 1000, 120),
        "a rate above 60 Hz is the game's choice and is kept");
    Check(!RaiseRefresh(60, 1, 60) && !RaiseRefresh(60, 1, 0) && !RaiseRefresh(60, 1, 5000),
        "nothing is raised for a 60 Hz display, an unknown one, or an implausible rate");

    // ---- Sekiro's speed fix
    Check(Count(kSpeedBytes, [](const uint8_t* p, size_t n) { return IsSpeedFix(p, n); }, first) == 1 && first == 0,
        "Sekiro's speed fix is found");
    Check(SpeedTarget(kSpeedBytes.data()) == reinterpret_cast<uintptr_t>(kSpeedBytes.data()) + 19 + 0x029240E8,
        "the mulss reads rip+0x029240E8, rip counted from its end");
    {
        int32_t displacement = 0;
        const uintptr_t reachable = reinterpret_cast<uintptr_t>(kSpeedBytes.data()) + 0x10000;
        Check(SpeedDisplacement(kSpeedBytes.data(), reachable, displacement)
                && reinterpret_cast<uintptr_t>(kSpeedBytes.data()) + kSpeedInstructionEnd + displacement == reachable,
            "a float within reach gets the displacement that reads it");
        Check(!SpeedDisplacement(kSpeedBytes.data(), reinterpret_cast<uintptr_t>(kSpeedBytes.data()) + 0x100000000ull, displacement),
            "a float 4 GB away is out of reach");
        auto bytes = kSpeedBytes;
        bytes[14] = 0x00;   // mulss xmm0, [rax]: no displacement to point elsewhere
        Check(Count(bytes, [](const uint8_t* p, size_t n) { return IsSpeedFix(p, n); }, first) == 0,
            "a mulss that does not read [rip+disp32] is not the speed fix");
        bytes = kSpeedBytes;
        bytes[20] = 0x2E;   // ucomiss
        Check(Count(bytes, [](const uint8_t* p, size_t n) { return IsSpeedFix(p, n); }, first) == 0,
            "another compare after it is not the speed fix");
    }
    Check(SpeedFixFor(60) == 30.0f && SpeedFixFor(120) == 60.0f && SpeedFixFor(240) == 120.0f && SpeedFixFor(300) == 150.0f,
        "the speed fix is half the frame rate where the table has it");
    Check(SpeedFixFor(144) == 67.0f && SpeedFixFor(165) == 84.0f && SpeedFixFor(30) == 15.0f && SpeedFixFor(0) == 15.0f,
        "elsewhere the nearest table entry, as SekiroFpsUnlockAndMore picks it");

    // ---- the engine
    {
        std::string eldenRing("xx.?AVCSFlipperImp@CS@@");
        eldenRing.push_back('\0');
        eldenRing += "zzFD4Singleton@VCSFlipper@CS@@VCSFlipperImp@2@@FD4@@";
        const auto er = Text(eldenRing);
        Check(HasEngineMarkers(er.data(), er.size()), "Elden Ring's type names mark the engine");
        std::string sekiro(".?AVSprjFlipperImp@NS_SPRJ@@");
        sekiro.push_back('\0');
        sekiro += "FD4Singleton@VSprjFlipper@NS_SPRJ@@VSprjFlipperImp@2@@FD4@@";
        const auto sk = Text(sekiro);
        Check(HasEngineMarkers(sk.data(), sk.size()), "so do Sekiro's");
        const auto noFd4 = Text(".?AVCSFlipperImp@CS@@");
        Check(!HasEngineMarkers(noFd4.data(), noFd4.size()), "a flipper without FD4 is not the engine");
        const auto loose = Text("PageFlipperImp@ and FD4Singleton@");
        Check(!HasEngineMarkers(loose.data(), loose.size()), "a flipper name outside type information is not the engine");
        std::string cut(".?AV");
        cut.push_back('\0');
        cut += "XFlipperImp@CS@@ FD4Singleton@";
        const auto split = Text(cut);
        Check(!HasEngineMarkers(split.data(), split.size()), "a type name that ends before the flipper's does not count");
        Check(!HasEngineMarkers(nullptr, 0), "nothing is not the engine");
    }

    float seconds = 0;
    uint32_t bits = FrameTimeBits(120);
    memcpy(&seconds, &bits, sizeof(seconds));
    Check(seconds == 1.0f / 120.0f, "120 fps is a frame time of 1/120 s");
    Check(IsSixty(FrameTimeBits(60)), "60 fps writes the stock 1/60 s value");
    Check(ClampFps(10) == kMinimumFps && ClampFps(1000) == kMaximumFps && ClampFps(144) == 144, "the limit is clamped to 30-360");

    std::printf("COMPLETE fromsoft fps failures=%d\n", failures);
    return failures ? 1 : 0;
}
