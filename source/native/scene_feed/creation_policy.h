#pragma once
// gameprofile.4 (V1.8.1): Creation Engine's own dynamic resolution and camera offset, told by their shape. No API, no
// memory of the game's: the bytes and values are handed in, so tests/scene_feed/live_policy_tests.cpp covers all of it.
//
// The engine (Fallout 4 1.11.240, 22 Dec 2026) draws its scene into the top left part of full-size targets, by a width
// and a height ratio its render target manager holds. More than forty of its render functions read them. On PC they stay
// at 1. Beside them is an override: above 0 it is both ratios from the next frame on. Nothing on PC stretches the part
// over the screen again, which is where DLSS comes in: the anti-aliasing pass draws straight to the back buffer, and the
// interface after it at full size.
//
// Its camera offset is Halton (2, 3), eight frames long, in clip units of the screen's size: a pair of floats in the
// executable's data that no other pair looks like for a few frames running.
#include "scene_feed/live_policy.h"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace scene_feed::creation_policy
{
// gameprofile.7: the frame rate the engine's physics are made for (Havok's step, fMaxTime 1/60 in its settings). Above it
// the game moves too fast.
inline constexpr uint32_t kPhysicsFps = 60;

inline int32_t Word(const uint8_t* at) noexcept
{
    int32_t value = 0;
    std::memcpy(&value, at, sizeof(value));
    return value;
}

// The end of the engine's ratio update, where the override is taken:
//     movss xmm1,[r10+override]; xorps xmm0,xmm0; comiss xmm1,xmm0; jbe ..; minss xmm1,xmm3;
//     movss [r10+width],xmm1; movss [r10+height],xmm1
struct RatioCode
{
    size_t at = 0;                 // where it is in the code handed in
    uint32_t override_ = 0, width = 0, height = 0;   // offsets in the engine's object
};
// How many places have it; `out` is the first. Anything but one is no answer.
inline uint32_t FindRatioCode(const uint8_t* code, size_t size, RatioCode& out) noexcept
{
    static constexpr uint8_t kLoad[] = {0xF3, 0x41, 0x0F, 0x10, 0x8A}, kTest[] = {0x0F, 0x57, 0xC0, 0x0F, 0x2F, 0xC8, 0x76},
        kLimit[] = {0xF3, 0x0F, 0x5D, 0xCB}, kStore[] = {0xF3, 0x41, 0x0F, 0x11, 0x8A};
    constexpr size_t kLength = 39;
    uint32_t found = 0;
    if (!code || size < kLength) return 0;
    for (size_t at = 0; at + kLength <= size; ++at) {
        const uint8_t* const p = code + at;
        if (p[0] != 0xF3 || p[4] != 0x8A || std::memcmp(p, kLoad, sizeof(kLoad)) || std::memcmp(p + 9, kTest, sizeof(kTest))
            || std::memcmp(p + 17, kLimit, sizeof(kLimit)) || std::memcmp(p + 21, kStore, sizeof(kStore))
            || std::memcmp(p + 30, kStore, sizeof(kStore))) continue;
        const int32_t from = Word(p + 5), width = Word(p + 26), height = Word(p + 35);
        // The three are fields of one object, close together.
        if (width <= 0 || height != width + 4 || from <= height || from - width > 0x80) continue;
        if (++found == 1) out = RatioCode{at, uint32_t(from), uint32_t(width), uint32_t(height)};
    }
    return found;
}

// skyrim.2: Skyrim Special Edition (1.7.104) has no override. The two ratios stand in the engine's state, its console writes
// them there, and its automatic mode moves them only while they are not held. How the engine starts a frame:
//     cmp dword [rcx+lock],0; mov rdx,rcx; jne ..; cmp byte [rcx+held],0; movss xmm3,[rcx+width]; movss xmm0,[rcx+height];
//     movss [rcx+width+8],xmm3; movss [rcx+height+8],xmm0; jne ..
// The last two keep the ratios of the frame before. While `lock` is above 0 (its menus) everything is drawn at full size.
// Below that size its anti-aliasing leaves the smaller picture in the corner of a target of the screen's size, and a draw
// of the engine's stretches that over the screen.
struct FrameStartCode
{
    size_t at = 0;                                // the function's first byte in the code handed in
    uint32_t lock = 0, held = 0, width = 0;       // offsets in the engine's state; the height is right behind the width
};
// How many places have it; `out` is the first. Anything but one is no answer.
inline uint32_t FindFrameStart(const uint8_t* code, size_t size, FrameStartCode& out) noexcept
{
    static constexpr uint8_t kCopyState[] = {0x48, 0x8B, 0xD1, 0x0F, 0x85}, kLoadWidth[] = {0xF3, 0x0F, 0x10, 0x99},
        kLoadHeight[] = {0xF3, 0x0F, 0x10, 0x81}, kKeepWidth[] = {0xF3, 0x0F, 0x11, 0x99}, kKeepHeight[] = {0xF3, 0x0F, 0x11, 0x81};
    constexpr size_t kLength = 57;
    uint32_t found = 0;
    if (!code || size < kLength) return 0;
    for (size_t at = 0; at + kLength <= size; ++at) {
        const uint8_t* const p = code + at;
        if (p[0] != 0x83 || p[1] != 0xB9 || p[6] || std::memcmp(p + 7, kCopyState, sizeof(kCopyState)) || p[16] != 0x80 || p[17] != 0xB9
            || p[22] || std::memcmp(p + 23, kLoadWidth, sizeof(kLoadWidth)) || std::memcmp(p + 31, kLoadHeight, sizeof(kLoadHeight))
            || std::memcmp(p + 39, kKeepWidth, sizeof(kKeepWidth)) || std::memcmp(p + 47, kKeepHeight, sizeof(kKeepHeight))
            || p[55] != 0x0F || p[56] != 0x85) continue;
        const int32_t lock = Word(p + 2), held = Word(p + 18), width = Word(p + 27);
        // Fields of one object, close together, the ratios of the frame before right behind this one's.
        if (width <= 0 || Word(p + 35) != width + 4 || Word(p + 43) != width + 8 || Word(p + 51) != width + 12
            || lock < width + 16 || lock > width + 0x40 || held < width + 16 || held > width + 0x40) continue;
        if (++found == 1) out = FrameStartCode{at, uint32_t(lock), uint32_t(held), uint32_t(width)};
    }
    return found;
}

// The calls (E8) of the code at `target`: how many, and where the first one is.
inline uint32_t FindCalls(const uint8_t* code, size_t size, size_t target, size_t& first) noexcept
{
    uint32_t found = 0;
    for (size_t at = 0; code && at + 5 <= size; ++at)
        if (code[at] == 0xE8 && int64_t(at) + 5 + Word(code + at + 1) == int64_t(target) && ++found == 1) first = at;
    return found;
}

// The object a call is made on: the last "lea rcx,[rip+..]" in the 320 bytes before it, as an offset from the code's
// start (the object is outside it). False: there is none.
inline bool ObjectOfCall(const uint8_t* code, size_t call, int64_t& object) noexcept
{
    for (size_t back = 7; code && back <= 320 && back <= call; ++back) {
        const uint8_t* const p = code + call - back;
        if (p[0] != 0x48 || p[1] != 0x8D || p[2] != 0x0D) continue;
        object = int64_t(call - back) + 7 + Word(p + 3);
        return true;
    }
    return false;
}

// skyrim.3: Skyrim Special Edition draws its depth of field and four more effects after its anti-aliasing, while a byte of its
// image space manager says so (its console: "Postpone blurry effect is now ON"). They read the depth and the smaller picture in
// their corners, and the draw that stretches the picture over the screen reads theirs. Without it they come before the
// anti-aliasing, whose picture is the last one then: on the screen at the full size, and what is stretched below it.
//     cmp [rbx+flag],r12b; je ..; lea eax,[rdi-3]; cmp eax,4; ja ..; mov sil,1
// is where the engine asks, and "mov rcx,[rip+..]; mov r9b,1" before that last draw names the manager.
struct BlurOrderCode
{
    size_t at = 0;            // where it asks, in the code handed in
    uint32_t flag = 0;        // the byte's offset in the manager
    int64_t manager = 0;      // the pointer to it, as an offset from the code's start
};
// How many places have it; `out` is the first. Anything but one is no answer.
inline uint32_t FindBlurOrder(const uint8_t* code, size_t size, BlurOrderCode& out) noexcept
{
    static constexpr uint8_t kAsks[] = {0x44, 0x38, 0xA3}, kLater[] = {0x8D, 0x47, 0xFD, 0x83, 0xF8, 0x04, 0x77, 0x05, 0x40, 0xB6, 0x01},
        kNames[] = {0x48, 0x8B, 0x0D}, kWhole[] = {0x41, 0xB1, 0x01};
    constexpr size_t kLength = 20, kReach = 0x400;
    uint32_t found = 0;
    for (size_t at = 0; code && at + kLength <= size; ++at) {
        const uint8_t* const p = code + at;
        if (p[0] != kAsks[0] || std::memcmp(p, kAsks, sizeof(kAsks)) || p[7] != 0x74 || std::memcmp(p + 9, kLater, sizeof(kLater))) continue;
        const int32_t flag = Word(p + 3);
        if (flag < 8 || flag > 0x1000) continue;
        uint32_t names = 0;
        int64_t manager = 0;
        for (size_t next = at + kLength; next + 10 <= size && next < at + kReach; ++next) {
            const uint8_t* const q = code + next;
            if (std::memcmp(q, kNames, sizeof(kNames)) || std::memcmp(q + 7, kWhole, sizeof(kWhole))) continue;
            if (++names == 1) manager = int64_t(next) + 7 + Word(q + 3);
        }
        if (names != 1) continue;
        if (++found == 1) out = BlurOrderCode{at, uint32_t(flag), manager};
    }
    return found;
}

// The engine's ratios as they stand: what a found object has to hold before anything is written to it.
inline bool RatiosPlausible(float width, float height, float over) noexcept
{
    return width >= 0.05f && width <= 1.0f && height >= 0.05f && height <= 1.0f && over == 0.0f;
}

// gameprofile.5: the engine renders at the ratio's size rounded to the nearest 8 pixels each way, and sets its scene's
// viewport a hundred-thousandth less, cut to whole pixels: 1280x720 is drawn as 1279x719 and shown as 1280x720.
inline constexpr uint32_t kStep = 8;
inline float WholePart(float drawn) noexcept
{
    const float whole = std::round(drawn / float(kStep)) * float(kStep);
    return whole > drawn && whole - drawn <= 1.0f ? whole : drawn;
}
// gameprofile.6: the whole part a viewport or scissor was cut from, a pixel less each way: from the target's corner, and a
// part PartScale would pick on this screen. What the scene's passes leave undrawn there keeps an old picture, which its
// full-size passes and DLSS then read: a bright line 2 to 4 pixels wide along the right and bottom of the screen
// (Fallout 4, 22 Dec 2026). False: any other, which stays as the game set it.
inline bool WholeView(float left, float top, float width, float height, uint32_t screenWidth, uint32_t screenHeight,
    float& wholeWidth, float& wholeHeight) noexcept
{
    if (left != 0.0f || top != 0.0f || !screenWidth || !screenHeight) return false;
    if (!(width >= 1.0f && width < float(screenWidth)) || !(height >= 1.0f && height < float(screenHeight))) return false;
    const float w = WholePart(width), h = WholePart(height);
    if (!(w > width) || !(h > height) || !(w < float(screenWidth)) || uint64_t(w) * 3 < screenWidth
        || uint64_t(w) * screenHeight != uint64_t(h) * screenWidth)
        return false;
    wholeWidth = w;
    wholeHeight = h;
    return true;
}
// The ratio nearest `scale` at which both sides come out whole and of the screen's own shape, from a third of the screen
// on (less is not taken by DLSS). Any other leaves a part of another shape: 0.58 of 3840x2160 is 2224x1256. 0: the
// screen has none.
inline double PartScale(double scale, uint32_t width, uint32_t height) noexcept
{
    if (!(scale > 0.0) || !(scale < 1.0) || !width || !height) return 0.0;
    double best = 0.0, off = 0.0;
    for (uint32_t w = kStep; w < width; w += kStep) {
        const uint64_t across = uint64_t(w) * height;
        if (uint64_t(w) * 3 < width || across % width || (across / width) % kStep) continue;
        const double away = std::fabs(double(w) - scale * double(width));
        if (best == 0.0 || away <= off) {
            best = double(w) / double(width);
            off = away;
        }
    }
    return best;
}

// The offset of one frame of the cycle (1 to kOffsetFrames), in clip units.
inline constexpr uint32_t kOffsetFrames = 8;
inline void OffsetAt(uint32_t index, uint32_t width, uint32_t height, float& x, float& y) noexcept
{
    x = width ? (live_policy::Halton(index, 2) - 0.5f) * 2.0f / float(width) : 0.0f;
    y = height ? (live_policy::Halton(index, 3) - 0.5f) * 2.0f / float(height) : 0.0f;
}
// Which frame of the cycle a pair is, or 0. Neighbouring values are 1/4 of a pixel or more apart in one of the two.
inline uint32_t OffsetIndex(float x, float y, uint32_t width, uint32_t height) noexcept
{
    if (!width || !height || !std::isfinite(x) || !std::isfinite(y)) return 0;
    for (uint32_t index = 1; index <= kOffsetFrames; ++index) {
        float wantedX = 0.0f, wantedY = 0.0f;
        OffsetAt(index, width, height, wantedX, wantedY);
        if (std::fabs(x - wantedX) * float(width) < 0.004f && std::fabs(y - wantedY) * float(height) < 0.004f) return index;
    }
    return 0;
}

// Looks for the pair in a block of floats over several looks, each at another frame. A place counts while every look
// finds a frame of the cycle there (or 0, 0: the engine's anti-aliasing is off for a menu); the one that showed three
// different frames in four looks or more is it, when it is the only one. Skyrim keeps a copy right behind it, which stays
// as it was while the anti-aliasing is off: of places that close together the first is it.
struct OffsetHunt
{
    static constexpr uint32_t kPlaces = 256, kLooks = 4, kDifferent = 3, kMost = 400;
    static constexpr size_t kCopy = 4;   // floats from the pair to its copy, at most
    size_t place[kPlaces]{};
    uint32_t seen[kPlaces]{}, hits[kPlaces]{};   // `seen`: a bit per frame of the cycle
    uint32_t count = 0, looks = 0;

    void Restart() noexcept { *this = OffsetHunt{}; }
    // True when `found` is it. Never more than one full look: once places are known only they are read.
    bool Look(const float* data, size_t floats, uint32_t width, uint32_t height, size_t& found) noexcept
    {
        if (!data || floats < 2 || !width || !height) return false;
        if (!count) {
            for (size_t at = 0; at + 1 < floats && count < kPlaces; ++at) {
                const float y = data[at + 1];
                // Half a pixel at most, and never quite none: passes nearly every place over at one look.
                if (!(std::fabs(y) * float(height) <= 1.01f) || !(std::fabs(y) * float(height) >= 0.05f)) continue;
                const uint32_t index = OffsetIndex(data[at], y, width, height);
                if (!index) continue;
                place[count] = at;
                seen[count] = 1u << index;
                hits[count++] = 1;
            }
            looks = count ? 1 : 0;
            return false;
        }
        ++looks;
        uint32_t kept = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const float x = data[place[i]], y = data[place[i] + 1];
            const uint32_t index = OffsetIndex(x, y, width, height);
            if (!index && (x != 0.0f || y != 0.0f)) continue;
            place[kept] = place[i];
            seen[kept] = seen[i] | (index ? 1u << index : 0u);
            hits[kept++] = hits[i] + (index ? 1u : 0u);
        }
        count = kept;
        uint32_t good = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t different = 0;
            for (uint32_t bits = seen[i]; bits; bits &= bits - 1) ++different;
            if (hits[i] < kLooks || different < kDifferent) continue;
            if (good && place[i] - found <= kCopy) continue;
            if (++good == 1) found = place[i];
        }
        // The copy alone so far: the pair it was made from has the same frames, but for those it was off in.
        for (uint32_t i = 0; good == 1 && i < count; ++i)
            if (place[i] < found && found - place[i] <= kCopy) found = place[i];
        if (good == 1) return true;
        if (looks >= kMost) Restart();
        return false;
    }
};

// ---- where the scene's eye is (creationplace.1) ----
// The engine draws its scene around the camera: the product its vertex shaders multiply by turns and does not move, and the
// eye's place is taken off every object's own matrix before. It is in the same constants of a frame, and so is the place of
// the frame before. Read out of the games' own shaders (26 Dec 2026), which keep no names:
//   Skyrim Special Edition 1.7.104, "Skyrim - Shaders.bsa", 720 bytes: the position on the screen is the product of registers
//   8 to 11; motion vectors are made of 12 to 15 now and 16 to 19 before, the same without the jitter; 467 shaders take
//   register 40 off a place of now, and 180 take 41 off one of the frame before.
//   Fallout 4 1.11.240, "Fallout4 - Shaders.ba2", 752 bytes: 8 to 11 as well, but 31 to 34 now and 37 to 40 before; register
//   35 comes off a place of now and 36 off one of the frame before.
struct PlaceLayout
{
    uint32_t floats;                      // the whole block's
    uint32_t product, plain;              // the frame's product, and the same without the jitter, each a row after a row
    uint32_t place, before;               // the eye's place now, and in the frame before
};
inline constexpr PlaceLayout kPlaceLayouts[] = {{180, 32, 48, 160, 164}, {188, 32, 124, 140, 144}};
// 64 of the engine's units are a yard (Bethesda's own measure): neither metres nor centimetres, which is all the near
// plane tells apart. The camera handed on is one in metres.
inline constexpr double kUnitsPerMetre = 64.0 / 0.9144;
struct Eye { float now[3]{}, before[3]{}; };

// `camera`, found in this block and only turning, as one that says where it is. The motion between two such cameras is that
// of the picture whatever the unit is, as it comes off both. False, and `camera` as it was: another block, another camera of
// it, one whose twin without the jitter is not beside it, or places that are no numbers.
inline bool PlaceCamera(const float* values, uint32_t floats, uint32_t width, uint32_t height, live_policy::SceneCamera& camera,
    Eye& eye) noexcept
{
    const PlaceLayout* layout = nullptr;
    for (const PlaceLayout& known : kPlaceLayouts) if (known.floats == floats) layout = &known;
    if (!values || !layout || !camera.found || !camera.turnOnly || camera.columns || camera.offset != layout->product
        || camera.form != live_policy::CameraForm::eProduct) return false;
    const live_policy::SceneCamera plain = live_policy::SceneCameraAt(values, floats, layout->plain, false, width, height);
    float turn[3]{};
    if (!plain.found || !plain.turnOnly || !live_policy::CameraTurn(plain, camera, turn)
        || !(std::fabs(turn[0]) + std::fabs(turn[1]) + std::fabs(turn[2]) < 1e-4f)
        || !(std::fabs(plain.focalX - camera.focalX) <= 1e-4 * camera.focalX)
        || !(std::fabs(plain.focalY - camera.focalY) <= 1e-4 * camera.focalY)) return false;
    Eye read;
    std::memcpy(read.now, values + layout->place, sizeof(read.now));
    std::memcpy(read.before, values + layout->before, sizeof(read.before));
    for (int k = 0; k < 3; ++k)
        if (!(std::fabs(read.now[k]) < 1e7f) || !(std::fabs(read.before[k]) < 1e7f)) return false;
    for (int row = 0; row < 4; ++row)
    {
        double* const m = camera.viewProjection + row * 4;
        for (int k = 0; k < 3; ++k) m[3] -= m[k] * double(read.now[k]);
        m[3] /= kUnitsPerMetre;
    }
    camera.turnOnly = false;
    eye = read;
    return true;
}

// Whether the places are what they are taken for: the one a frame gives for the frame before is the one that was read in it,
// to the bit. A frame where it is not has another view's block or another meaning, and its place does not count. When that
// goes on, none counts any more, and the camera is one that only turns, as before.
class PlaceCheck
{
public:
    static constexpr uint32_t kWrong = 30, kRight = 8;
    // A block with a place, read in `frame`; any number a frame. True: its place counts.
    bool Counts(uint64_t frame, const Eye& eye) noexcept
    {
        if (frame != judged_) Settle(frame);
        const bool follows = picked_ && picked_ + 1 == frame;
        const bool same = !follows || !std::memcmp(eye.before, last_, sizeof(last_));
        asked_ = asked_ || follows;
        matched_ = matched_ || (follows && same);
        return same && !off_;
    }
    // The place of the frame's camera, once that is chosen.
    void Picked(uint64_t frame, const Eye& eye) noexcept
    {
        picked_ = frame;
        std::memcpy(last_, eye.now, sizeof(last_));
    }
    bool Off() const noexcept { return off_; }

private:
    void Settle(uint64_t frame) noexcept
    {
        if (asked_ && matched_) {
            if (++right_ >= kRight) wrong_ = 0;
        } else if (asked_) {
            right_ = 0;
            off_ = off_ || ++wrong_ >= kWrong;
        }
        judged_ = frame;
        asked_ = matched_ = false;
    }
    float last_[3]{};
    uint64_t picked_ = 0, judged_ = 0;
    uint32_t wrong_ = 0, right_ = 0;
    bool asked_ = false, matched_ = false, off_ = false;
};
}
