#pragma once
// fromsoftfps.1 (was eldenfps.1-2 and sekirofps.1): the frame-rate limit of FromSoftware's engine and the two
// game-side values that go with it, as they sit in the game's code. The pure part (what a match is, where the operands
// are, what to write); fromsoft_fps.cpp finds and changes them in process.
//
// The engine: games whose module names a `...FlipperImp` class (the frame pacer, CS::CSFlipperImp in Elden Ring,
// NS_SPRJ::SprjFlipperImp in Sekiro) and FD4 singletons in its run-time type information (HasEngineMarkers).
//
// The frame limit: the pacer's update stores the target frame time, 1/60 s as a float, into the pacer object it holds
// in rbx: mov dword ptr [rbx+disp8], 3C888889.
//   eldenring.exe 2.7.2.0 +0xE860AD  C7 43 1C 89 88 88 3C  EB 6D          ; then jmp short
//   sekiro.exe 1.6.0.0               C7 43 18 89 88 88 3C  4C 89 AB ...   ; then mov qword ptr [rbx+270], r13
// Elden Ring has three more 1/60 s stores ([rbp+disp8] twice, [rcx+disp8]), none through rbx. The one store through rbx
// is taken; if a game had several, the one followed by a known shape (TickShape) is (ChooseTick).
//
// Elden Ring's fullscreen 60 Hz lock (IsRefreshLock), as eldenfps.2 found it:
//   eldenring.exe+0x19F0F15 EB 0E  C7 45 EF 3C 00 00 00  C7 45 F3 01 00 00 00
//                           jmp short; mov dword ptr [rbp-11], 60; mov dword ptr [rbp-0D], 1
// [rbp-11] and [rbp-0D] are a DXGI_RATIONAL refresh rate in the fullscreen mode the game asks for. Its numerator gets
// the display's own rate.
//
// Sekiro's speed fix (IsSpeedFix): above 60 fps its running speed falls behind unless the float this mulss reads goes
// from 30.0 to a value near half the frame rate. The float is a constant the build shares, so the mulss is pointed at a
// float of ours instead:
//   F3 0F 58 D0  0F C6 D2 00  0F 51 C2  F3 0F 59 05 <disp32>  0F 2F F8
//   addss xmm2,xmm0; shufps xmm2,xmm2,0; sqrtps xmm0,xmm2; mulss xmm0,[rip+disp32]; comiss xmm7,xmm0
//
// The sites and the speed-fix table come from EldenRingFpsUnlockAndMore and SekiroFpsUnlockAndMore (uberhalit, MIT),
// which change them from outside the process. Only their byte shapes and the table are used here. Each site must be
// found exactly once with its stock value, or nothing is changed.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace fromsoft_fps {

// The stock frame time, 1/60 s as a float. Its low byte has been seen as 88, 89 and 90 (rounding in the game's build).
constexpr uint32_t kSixtyBits[] = {0x3C888888u, 0x3C888889u, 0x3C888890u};
// The range the established unlockers allow.
constexpr unsigned kMinimumFps = 30, kMaximumFps = 360;
// The refresh written into a fullscreen mode: a display rate above 60 and no more than any display offers today.
constexpr unsigned kMaximumHertz = 1000;
inline bool UsableHertz(unsigned hertz) noexcept { return hertz > 60 && hertz <= kMaximumHertz; }

inline uint32_t Read32(const uint8_t* p) noexcept { uint32_t value = 0; memcpy(&value, p, sizeof(value)); return value; }

inline bool IsSixty(uint32_t bits) noexcept
{
    for (const uint32_t value : kSixtyBits)
        if (bits == value) return true;
    return false;
}

// 0 means "unset" (the caller picks the display's rate); anything else is clamped to the allowed range.
inline unsigned ClampFps(unsigned fps) noexcept
{
    return fps < kMinimumFps ? kMinimumFps : fps > kMaximumFps ? kMaximumFps : fps;
}

// The frame time the game is given for `fps`, as the float's bits.
inline uint32_t FrameTimeBits(unsigned fps) noexcept
{
    const float seconds = 1.0f / static_cast<float>(ClampFps(fps));
    uint32_t bits = 0;
    memcpy(&bits, &seconds, sizeof(bits));
    return bits;
}

// Matches of `match` in data[0, size): their count, stopping at two, and the first one's offset.
template<class Match>
size_t CountMatches(const uint8_t* data, size_t size, Match match, size_t& first) noexcept
{
    size_t count = 0;
    first = SIZE_MAX;
    for (size_t i = 0; i < size && count < 2; ++i)
        if (match(data + i, size - i)) {
            if (!count) first = i;
            ++count;
        }
    return count;
}

// ---------------------------------------------------------------- the engine
// `needle` in data[0, size), from `from` on; SIZE_MAX when absent.
inline size_t Find(const uint8_t* data, size_t size, const char* needle, size_t from = 0) noexcept
{
    const size_t length = strlen(needle);
    if (!data || !length || size < length) return SIZE_MAX;
    for (size_t i = from; i + length <= size; ++i)
        if (data[i] == static_cast<uint8_t>(needle[0]) && !memcmp(data + i, needle, length)) return i;
    return SIZE_MAX;
}

// A `...FlipperImp@` class's run-time type name (".?AV" and a name without a NUL before it), and an FD4 singleton.
inline bool HasFlipperType(const uint8_t* data, size_t size) noexcept
{
    for (size_t at = Find(data, size, "FlipperImp@"); at != SIZE_MAX; at = Find(data, size, "FlipperImp@", at + 1)) {
        const size_t back = at > 48 ? at - 48 : 0;
        for (size_t i = at; i-- > back;) {
            if (!data[i]) break;
            if (i + 4 <= at && !memcmp(data + i, ".?AV", 4)) return true;
        }
    }
    return false;
}
inline bool HasEngineMarkers(const uint8_t* data, size_t size) noexcept
{
    return HasFlipperType(data, size) && Find(data, size, "FD4Singleton@") != SIZE_MAX;
}

// ---------------------------------------------------------------- the frame limit
// A 1/60 s store: C7 /0 with a [base+disp8] operand and no SIB (mov dword ptr [reg+disp8], imm32).
constexpr size_t kStoreLength = 7;
constexpr size_t kTickImmediate = 3;
inline bool IsSixtyStore(const uint8_t* p, size_t available) noexcept
{
    if (!p || available < kStoreLength || p[0] != 0xC7) return false;
    const uint8_t modrm = p[1];
    // mod 01 (disp8), reg 0 (C7 /0), r/m not 100 (no SIB byte)
    if ((modrm & 0xC0) != 0x40 || (modrm & 0x38) != 0 || (modrm & 0x07) == 4) return false;
    return IsSixty(Read32(p + kTickImmediate));
}
// The pacer's store: through rbx (modrm 43).
inline bool IsPacerStore(const uint8_t* p, size_t available) noexcept
{
    return IsSixtyStore(p, available) && p[1] == 0x43;
}

// What follows a store, as the known games have it.
enum class TickShape : uint8_t { eUnknown = 0, eJumpShort = 1, eSprjStore = 2 };
inline TickShape ShapeAfter(const uint8_t* p, size_t available) noexcept
{
    if (!p || available < kStoreLength + 1) return TickShape::eUnknown;
    if (p[kStoreLength] == 0xEB) return TickShape::eJumpShort;                        // Elden Ring
    if (available >= kStoreLength + 3 && p[7] == 0x4C && p[8] == 0x89 && p[9] == 0xAB)
        return TickShape::eSprjStore;                                                 // Sekiro
    return TickShape::eUnknown;
}
inline const char* ShapeName(TickShape shape) noexcept
{
    return shape == TickShape::eJumpShort ? "jmp_short" : shape == TickShape::eSprjStore ? "store_r13" : "unknown";
}

struct TickCandidate
{
    size_t at = 0;
    bool pacer = false;          // through rbx
    TickShape shape = TickShape::eUnknown;
};
constexpr size_t kMaxTickCandidates = 16;
// The frame tick among a game's 1/60 s stores: the one store through rbx; failing that, the one store through rbx with
// a known shape after it. SIZE_MAX: none, or no way to tell several apart.
inline size_t ChooseTick(const TickCandidate* candidates, size_t count) noexcept
{
    size_t pacer = SIZE_MAX, pacers = 0, shaped = SIZE_MAX, shapes = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!candidates[i].pacer) continue;
        ++pacers;
        pacer = i;
        if (candidates[i].shape != TickShape::eUnknown) {
            ++shapes;
            shaped = i;
        }
    }
    if (pacers == 1) return pacer;
    if (shapes == 1) return shaped;
    return SIZE_MAX;
}

// ---------------------------------------------------------------- Elden Ring's fullscreen 60 Hz lock
// jmp short; mov dword ptr [rbp+disp8], 60; mov dword ptr [rbp+disp8], 1 (60/1 Hz).
constexpr size_t kLockLength = 16;
constexpr size_t kLockNumerator = 5;        // imm32 60
constexpr size_t kLockDenominator = 12;     // imm32 1
inline bool IsRefreshLock(const uint8_t* p, size_t available) noexcept
{
    return p && available >= kLockLength && p[0] == 0xEB
        && p[2] == 0xC7 && p[3] == 0x45 && Read32(p + kLockNumerator) == 60u
        && p[9] == 0xC7 && p[10] == 0x45 && Read32(p + kLockDenominator) == 1u;
}

// Whether a fullscreen mode the game asks for should get the display's rate instead: an unspecified rate (0/0, or a
// zero denominator) or one at 60 Hz or below, while the display offers a usable higher one.
inline bool RaiseRefresh(unsigned numerator, unsigned denominator, unsigned displayHertz) noexcept
{
    if (!UsableHertz(displayHertz)) return false;
    if (!numerator || !denominator) return true;
    return static_cast<unsigned long long>(numerator) <= 60ull * denominator;
}

// ---------------------------------------------------------------- Sekiro's speed fix
constexpr size_t kSpeedLength = 21;         // through comiss's opcode
constexpr size_t kSpeedMulss = 11;          // F3 0F 59 modrm disp32
constexpr size_t kSpeedDisplacement = 15;   // disp32 inside the mulss
constexpr size_t kSpeedInstructionEnd = 19; // the mulss's end, which rip-relative addressing counts from

inline bool IsSpeedFix(const uint8_t* p, size_t available) noexcept
{
    if (!p || available < kSpeedLength) return false;
    return p[0] == 0xF3 && p[1] == 0x0F && p[2] == 0x58 && p[4] == 0x0F && p[5] == 0xC6 && p[7] == 0x00
        && p[8] == 0x0F && p[9] == 0x51 && p[11] == 0xF3 && p[12] == 0x0F && p[13] == 0x59
        && (p[14] & 0xC7) == 0x05   // mod 00, r/m 101: [rip+disp32]
        && p[19] == 0x0F && p[20] == 0x2F;
}

// Where the mulss reads its float, given where the match lies.
inline uintptr_t SpeedTarget(const uint8_t* p) noexcept
{
    int32_t displacement = 0;
    memcpy(&displacement, p + kSpeedDisplacement, sizeof(displacement));
    return reinterpret_cast<uintptr_t>(p) + kSpeedInstructionEnd + static_cast<intptr_t>(displacement);
}

// The displacement that points the mulss at `target`; false when it is out of reach of a signed 32-bit offset.
inline bool SpeedDisplacement(const uint8_t* p, uintptr_t target, int32_t& displacement) noexcept
{
    const long long distance = static_cast<long long>(target)
        - static_cast<long long>(reinterpret_cast<uintptr_t>(p) + kSpeedInstructionEnd);
    if (distance < INT32_MIN || distance > INT32_MAX) return false;
    displacement = static_cast<int32_t>(distance);
    return true;
}

// The stock value, and the external tool's table of values the game takes (PATCH_FRAMELOCK_SPEED_FIX_MATRIX), in its
// order. Its FindSpeedFixForRefreshRate picks the entry nearest half the frame rate, the earlier one on a tie.
constexpr float kSpeedFixDefault = 30.0f;
constexpr float kSpeedFixTable[] = {15.0f, 16.0f, 16.6667f, 18.0f, 18.6875f, 18.8516f, 20.0f, 24.0f, 25.0f, 27.5f, 30.0f,
    32.0f, 38.5f, 40.0f, 48.0f, 49.5f, 50.0f, 57.2958f, 60.0f, 64.0f, 66.75f, 67.0f, 78.8438f, 80.0f, 84.0f, 90.0f, 93.8f,
    100.0f, 120.0f, 127.0f, 128.0f, 130.0f, 140.0f, 144.0f, 150.0f};

inline float SpeedFixFor(unsigned fps) noexcept
{
    const float ideal = static_cast<float>(ClampFps(fps)) / 2.0f;
    float closest = kSpeedFixDefault;
    for (const float value : kSpeedFixTable)
        if (std::fabs(ideal - value) < std::fabs(ideal - closest)) closest = value;
    return closest;
}

}  // namespace fromsoft_fps
