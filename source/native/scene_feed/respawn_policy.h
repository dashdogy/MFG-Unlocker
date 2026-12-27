#pragma once
// respawn.1 (V1.8.2): what the scene feed knows of Respawn's Source engine (Titanfall 2, DirectX 11, read from its own files on
// 27 Dec 2026). No API, no memory of the game's: the bytes and values are handed in, so tests/scene_feed/live_policy_tests.cpp
// covers all of it.
//
// The engine can draw its scene into a part of its full-size targets, from their top left corner, for its own dynamic
// resolution. Its anti-aliasing pass then brings the picture and the depth to the full size, and everything after it, the
// interface too, is drawn there: that pass is DLSS's place. The part's size is one console variable of its material system
// (materialsystem_dx11.dll), mat_viewportscale, a float the client reads once for each view while dvs_enable is 0. Nothing is
// made anew when it changes, so any size may follow any other.
//
// A console variable is an object in the DLL's own data, made by a constructor at load:
//   +0x18 its name   +0x38 the variable itself   +0x58 its value as a float, +0x5C as an integer
//   +0x60 has a least value, +0x64 that value    +0x68 has a largest one, +0x6C that value
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace scene_feed::respawn_policy
{
inline constexpr char kScaleName[] = "mat_viewportscale", kOwnScaling[] = "dvs_enable";

inline constexpr uint32_t kVariableSize = 0x90, kName = 0x18, kSelf = 0x38, kValue = 0x58, kWhole = 0x5C, kHasLeast = 0x60,
    kLeast = 0x64, kHasMost = 0x68, kMost = 0x6C;

template<class T> T At(const uint8_t* bytes, size_t offset) noexcept
{
    T value{};
    std::memcpy(&value, bytes + offset, sizeof(value));
    return value;
}

// Where the constructor's call names an object of `size` bytes at `rva`: the text's address and the object's, in either order,
// a few instructions apart (lea rdx,[name]; lea rcx,[object]). The one object named beside `name`, 0 where there is none or
// more than one.
inline uint32_t FindVariable(const uint8_t* code, size_t size, uint32_t rva, uint32_t name) noexcept
{
    constexpr size_t kLea = 7, kNear = 40;
    if (!code || size < kLea || !name) return 0;
    const auto target = [&](size_t at) { return uint32_t(int64_t(rva) + int64_t(at + kLea) + At<int32_t>(code, at + 3)); };
    const auto lea = [&](size_t at, uint8_t modrm) { return code[at] == 0x48 && code[at + 1] == 0x8D && code[at + 2] == modrm; };
    uint32_t found = 0;
    for (size_t at = 0; at + kLea <= size; ++at) {
        if (!lea(at, 0x15) || target(at) != name) continue;
        const size_t from = at > kNear ? at - kNear : 0, to = (std::min)(size - kLea, at + kNear);
        // The object goes in after the text, or right before it where the compiler turned the two round.
        size_t object = size;
        for (size_t after = at + kLea; after <= to && object == size; ++after) if (lea(after, 0x0D)) object = after;
        for (size_t before = at; before > from && object == size; --before) if (lea(before - 1, 0x0D)) object = before - 1;
        if (object == size) continue;
        const uint32_t here = target(object);
        if (found && found != here) return 0;
        found = here;
    }
    return found;
}

// Whether the bytes at `self` are the variable `name` points to the text of.
inline bool Variable(const uint8_t* bytes, uint64_t self, uint64_t name) noexcept
{
    return bytes && name && At<uint64_t>(bytes, kName) == name && At<uint64_t>(bytes, kSelf) == self;
}
// And whether it is the scale: a value between the limits it has, which leave room below and at the full size, and the same
// one as an integer.
inline bool ScaleVariable(const uint8_t* bytes, uint64_t self, uint64_t name) noexcept
{
    if (!Variable(bytes, self, name) || bytes[kHasLeast] != 1 || bytes[kHasMost] != 1) return false;
    const float value = At<float>(bytes, kValue), least = At<float>(bytes, kLeast), most = At<float>(bytes, kMost);
    return least > 0.0f && least <= 0.25f && most >= 1.0f && most <= 4.0f && value >= least && value <= most
        && At<int32_t>(bytes, kWhole) == int32_t(value);
}
// A value as the variable keeps it, the float and the integer beside it, to be written at once.
inline uint64_t Stored(float value) noexcept
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return uint64_t(bits) | uint64_t(uint32_t(int32_t(value))) << 32;
}
inline float ValueOf(uint64_t stored) noexcept
{
    const uint32_t bits = uint32_t(stored);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// The scale a DLSS mode asks for, 0 for the player's own. The engine rounds the part's height to a whole line and makes its
// width of that, so every scale gives a part of the screen's shape.
inline float Asked(double scale) noexcept { return scale >= 0.2 && scale < 1.0 ? float(scale) : 0.0f; }

// What is to be written over the variable's value as it is `now`. `own`: the player's, kept while ours stands.
struct Hold
{
    uint64_t own = 0, ours = 0;     // ours 0: the player's stands
    // True: `write` goes in the place of `now`.
    bool Next(uint64_t now, float asked, uint64_t& write) noexcept
    {
        if (ours && now != ours) ours = 0;      // set in the game's console since: that is the player's own now
        if (!(asked > 0.0f)) {
            if (!ours) return false;
            write = own;
            ours = 0;
            return true;
        }
        const uint64_t wanted = Stored(asked);
        if (now == wanted) return false;
        if (!ours) own = now;
        ours = write = wanted;
        return true;
    }
};

// ---- the constants of its anti-aliasing pass (CBufTSAA in tsaa_ps50), the second constant buffer of the pixel shader, 64 bytes
// the engine writes right before the draw. Read whole for this very frame: the offsets are 64 of a Halton sequence, and what
// is stored of each changes with the size of the scene's part.
//   0, 1    the camera's offset, 1 the whole of the scene's part, +y down: a point is drawn that much to the left and above
//   14, 15  the last place of the scene's part a pixel may be read at: the part's share of the target less half a pixel
inline constexpr uint32_t kPassSlot = 1, kPassFloats = 16;
struct Pass
{
    bool found = false;
    float offsetX = 0.0f, offsetY = 0.0f;       // as stored
    uint32_t partWidth = 0, partHeight = 0;     // what the scene fills of the target, from its top left corner
};
// partsize.1: `target`: the size of the picture the pass reads. How much of it the scene fills is told here, exactly and for this
// very frame. The viewport most of a frame's draws ran through, which other engines are read by, is another one now and then:
// in Titanfall 2's gauntlet DLSS was handed the whole target with the scene in a corner of it, 17 times in a minute.
// Both numbers have to give a whole number of pixels, in the target's shape, so other constants are not taken for these.
inline Pass ReadPass(const float* values, uint32_t count, uint32_t targetWidth, uint32_t targetHeight) noexcept
{
    Pass pass;
    if (!values || count < kPassFloats || !targetWidth || !targetHeight) return pass;
    const auto part = [](float last, uint32_t target) -> uint32_t {
        if (!std::isfinite(last)) return 0;
        const double pixels = double(last) * double(target) + 0.5, whole = std::floor(pixels + 0.5);
        return std::fabs(pixels - whole) <= 0.02 && whole >= 64.0 && whole <= double(target) ? uint32_t(whole) : 0;
    };
    const uint32_t partWidth = part(values[14], targetWidth), partHeight = part(values[15], targetHeight);
    if (!partWidth || !partHeight
        || std::fabs(double(partWidth) * double(targetHeight) / double(targetWidth) - double(partHeight)) > 2.0) return pass;
    const float x = values[0], y = values[1];
    // Half a pixel at most.
    if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) * float(partWidth) > 0.51f || std::fabs(y) * float(partHeight) > 0.51f)
        return pass;
    pass.found = true;
    pass.offsetX = x;
    pass.offsetY = y;
    pass.partWidth = partWidth;
    pass.partHeight = partHeight;
    return pass;
}
}
