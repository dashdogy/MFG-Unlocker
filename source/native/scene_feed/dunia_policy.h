#pragma once
// dunia.1 (V1.8.2): Dunia's own resolution scale, told by its shape. No API, no memory of the game's: the bytes and values
// are handed in, so tests/scene_feed/live_policy_tests.cpp covers all of it.
//
// The engine (Far Cry 5, FC_m64.dll, 26 Dec 2026) keeps its video settings in one object. The scale the player saved is one
// float of it; what it renders at are two others, a width and a height scale, and a mode beside them: 0 the whole size, 2 a
// scaled one. Its own setter writes the four and nothing else. What the renderer and the controller of the scene's size work
// with are copies of their own, taken when the object's update raises its signals: values written without it change nothing
// (dunia.2's run, 26 Dec 2026). Below 1 the scene, its depth and its motion vectors are drawn at the scaled size, and the
// anti-aliasing pass writes the output's: DLSS's place. The interface stays as it is.
//
// One place in the code names all of it:
//   Apply       clamps a scale, calls the setter on the settings object and then the object's own update
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace scene_feed::dunia_policy
{
inline int32_t Word(const uint8_t* at) noexcept
{
    int32_t value = 0;
    std::memcpy(&value, at, sizeof(value));
    return value;
}
// Code or data by its place in the image, `size` bytes of it from `rva` on.
struct Span
{
    const uint8_t* code = nullptr;
    size_t size = 0;
    uint32_t rva = 0;
};
// Where the four bytes at `at` point, counted from the end of them; 0 where that is no place in an image.
inline uint32_t Target(const Span& span, size_t at) noexcept
{
    const int64_t target = int64_t(span.rva) + int64_t(at) + 4 + Word(span.code + at);
    return target > 0 && target <= INT32_MAX ? uint32_t(target) : 0;
}

// xor edx,edx; movss [rcx+saved],xmm1; movaps xmm0,xmm1; movss [rcx+width],xmm1; subss xmm0,[1.0]; mov eax,2;
// movss [rcx+height],xmm1; andps xmm0,[sign]; comiss xmm0,[close to none]; cmovbe eax,edx; mov [rcx+mode],eax; ret
struct Setter { uint32_t saved = 0, width = 0, height = 0, mode = 0; };
inline constexpr size_t kSetterSize = 66;
inline bool ReadSetter(const uint8_t* code, size_t size, Setter& out) noexcept
{
    static constexpr uint8_t kStore[] = {0xF3, 0x0F, 0x11, 0x89}, kCopy[] = {0x0F, 0x28, 0xC1}, kLess[] = {0xF3, 0x0F, 0x5C, 0x05},
        kTwo[] = {0xB8, 0x02, 0, 0, 0}, kSign[] = {0x0F, 0x54, 0x05}, kNear[] = {0x0F, 0x2F, 0x05}, kPick[] = {0x0F, 0x46, 0xC2, 0x89, 0x81};
    if (!code || size < kSetterSize || (code[0] != 0x31 && code[0] != 0x33) || code[1] != 0xD2) return false;
    const auto has = [&](size_t at, const uint8_t* bytes, size_t count) { return !std::memcmp(code + at, bytes, count); };
    if (!has(2, kStore, 4) || !has(10, kCopy, 3) || !has(13, kStore, 4) || !has(21, kLess, 4) || !has(29, kTwo, 5) || !has(34, kStore, 4)
        || !has(42, kSign, 3) || !has(49, kNear, 3) || !has(56, kPick, 5) || code[65] != 0xC3) return false;
    const int32_t saved = Word(code + 6), width = Word(code + 17), height = Word(code + 38), mode = Word(code + 61);
    // Fields of one object: the pair side by side, the mode shortly before it.
    if (saved <= 0 || mode <= 0 || width <= mode || width - mode > 0x40 || height != width + 4 || height > 0x4000 || saved > 0x4000
        || (saved | width | mode) % 4) return false;
    out = {uint32_t(saved), uint32_t(width), uint32_t(height), uint32_t(mode)};
    return true;
}

// sub rsp,40; maxss xmm0,[least]; mov rcx,[settings]; minss xmm0,[most]; movaps xmm1,xmm0; call setter; mov rcx,[settings];
// add rsp,40; jmp update
struct Apply { uint32_t settings = 0, setter = 0, least = 0, most = 0, update = 0; };
inline constexpr size_t kApplySize = 51;
// How many places have it; `out` is the first. Anything but one is no answer.
inline uint32_t FindApply(const Span& span, Apply& out) noexcept
{
    static constexpr uint8_t kStart[] = {0x48, 0x83, 0xEC, 0x28, 0xF3, 0x0F, 0x5F, 0x05}, kLoad[] = {0x48, 0x8B, 0x0D},
        kMost[] = {0xF3, 0x0F, 0x5D, 0x05}, kCall[] = {0x0F, 0x28, 0xC8, 0xE8}, kEnd[] = {0x48, 0x83, 0xC4, 0x28, 0xE9};
    uint32_t found = 0;
    for (size_t at = 0; span.code && at + kApplySize <= span.size; ++at) {
        const uint8_t* const p = span.code + at;
        if (p[0] != kStart[0] || std::memcmp(p, kStart, 8) || std::memcmp(p + 12, kLoad, 3) || std::memcmp(p + 19, kMost, 4)
            || std::memcmp(p + 27, kCall, 4) || std::memcmp(p + 35, kLoad, 3) || std::memcmp(p + 42, kEnd, 5)) continue;
        const uint32_t settings = Target(span, at + 15);
        if (!settings || settings != Target(span, at + 38) || settings % 8) continue;
        if (++found == 1) out = {settings, Target(span, at + 31), Target(span, at + 8), Target(span, at + 23), Target(span, at + 47)};
    }
    return found;
}

// push rbx; sub rsp,32; the field of view cut to whole degrees and put beside itself in radians; then six times
// lea rcx,[object+signal]; call raise, the last one a jump. Every way the game changes these settings ends in it.
struct Update { uint32_t raise = 0, signals[6]{}; };
inline constexpr size_t kUpdateSize = 129;
inline bool ReadUpdate(const Span& span, Update& out) noexcept
{
    static constexpr uint8_t kStart[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0xF3, 0x48, 0x0F, 0x2C, 0x91}, kKeep[] = {0x48, 0x8B, 0xD9},
        kStore[] = {0xF3, 0x0F, 0x11, 0x81}, kFirst[] = {0x48, 0x81, 0xC1}, kNext[] = {0x48, 0x8D, 0x8B}, kEnd[] = {0x48, 0x83, 0xC4, 0x20, 0x5B, 0xE9};
    const uint8_t* const p = span.code;
    if (!p || span.size < kUpdateSize || std::memcmp(p, kStart, sizeof(kStart)) || std::memcmp(p + 15, kKeep, 3) || std::memcmp(p + 28, kStore, 4)
        || std::memcmp(p + 44, kStore, 4) || std::memcmp(p + 52, kFirst, 3) || std::memcmp(p + 119, kEnd, 6)) return false;
    Update found;
    for (uint32_t index = 0; index < 6; ++index) {
        const size_t at = 52 + 12 * size_t(index);
        if (index && std::memcmp(p + at, kNext, 3)) return false;
        const int32_t signal = Word(p + at + 3);
        if (signal <= 0 || signal > 0x4000 || signal % 8) return false;
        for (uint32_t before = 0; before < index; ++before) if (found.signals[before] == uint32_t(signal)) return false;
        found.signals[index] = uint32_t(signal);
        if (index < 5 && p[at + 7] != 0xE8) return false;
        const uint32_t raise = Target(span, index < 5 ? at + 8 : 125);
        if (!raise || (index && raise != found.raise)) return false;
        found.raise = raise;
    }
    out = found;
    return true;
}

// What the settings hold, before anything is written: scales the engine takes, both sides alike, and the mode that goes with
// them. The game's own dynamic resolution, which changes them by itself, does not fit and is left alone.
inline bool Close(float a, float b) noexcept { return std::fabs(a - b) <= 2e-6f; }
inline uint32_t ModeOf(float scale) noexcept { return Close(scale, 1.0f) ? 0u : 2u; }
inline bool Plausible(float saved, float width, float height, uint32_t mode) noexcept
{
    const auto scale = [](float value) { return value >= 0.1f && value <= 2.0f; };
    return scale(saved) && scale(width) && width == height && mode == ModeOf(width);
}

// The offsets the camera was read with, by frame. The engine goes through the same few in the same order, two of them or
// four: a frame in which the camera was not read (a tenth of them at times, whole stretches in some views) has the offset of
// its turn. Two of that turn at least say it, and every one kept says the same; or the temporal pass's own constants do
// (`told`, SampleOffset), a few frames late but for every frame, and then the newest of the turn is enough.
struct OffsetTurns
{
    static constexpr uint32_t kPeriod = 4, kKept = 32;
    struct Entry { uint64_t frame = 0; float x = 0.0f, y = 0.0f; bool told = false; };
    Entry kept[kKept];
    void Note(uint64_t frame, float x, float y, bool told = false) noexcept { kept[frame % kKept] = {frame, x, y, told}; }
    const Entry* At(uint64_t frame) const noexcept
    {
        const Entry& entry = kept[frame % kKept];
        return frame && entry.frame == frame ? &entry : nullptr;
    }
    bool Recall(uint64_t frame, float& x, float& y) const noexcept
    {
        const Entry* first = nullptr;
        uint32_t told = 0;
        for (uint32_t back = kPeriod; back < kKept && back < frame; back += kPeriod) {
            const Entry* const entry = At(frame - back);
            if (!entry) continue;
            if (entry->told) {
                x = first ? first->x : entry->x;
                y = first ? first->y : entry->y;
                return true;
            }
            if (first && (std::fabs(entry->x - first->x) > 0.01f || std::fabs(entry->y - first->y) > 0.01f)) return false;
            if (!first) first = entry;
            ++told;
        }
        if (told < 2) return false;
        x = first->x;
        y = first->y;
        return true;
    }
    // A frame's, read or of its turn.
    bool Of(uint64_t frame, float& x, float& y) const noexcept
    {
        const Entry* const entry = At(frame);
        if (!entry) return Recall(frame, x, y);
        x = entry->x;
        y = entry->y;
        return true;
    }
};

// The offset in the temporal pass's constants (JitterParameters, floats 20 to 22): where in its pixel the frame's sample is,
// one of SMAA T2x's two places, and which of them. To the side, as the camera has it; up and down is VerticalOffset's.
inline bool SampleOffset(const float* constants, float& x) noexcept
{
    const float across = constants[20], down = constants[21], place = constants[22];
    const auto is = [](float value, float wanted) { return std::fabs(value - wanted) <= 0.005f; };
    const bool second = is(across, 0.75f) && is(down, 0.25f) && is(place, 1.0f);
    if (!second && !(is(across, 0.25f) && is(down, 0.75f) && is(place, 0.0f))) return false;
    x = across - 0.5f;
    return true;
}

// ---- whether the picture moves up and down with its sideways offset (vertical.1)
// The engine's camera says how far a frame's picture is offset sideways, a quarter of a pixel either way, and nothing of up and
// down; its temporal pass's constants say as much for both. The pictures of two frames tell: that pass reads this one's and the
// one before.

// How far a square of the picture moved between two frames, in its pixels: the lumas of both, row by row. Both are smoothed
// alike and taken half the way each, so neither is blurred more by the reading; three rounds of least squares over the slopes.
// Not found where the square has no detail in one direction, or detail along one line only.
inline constexpr uint32_t kShiftSquare = 32;
struct Shift { bool found = false; float x = 0.0f, y = 0.0f; };
inline Shift MeasureShift(const float* now, const float* before) noexcept
{
    constexpr int kSmooth = int(kShiftSquare) - 2, kRead = kSmooth - 4, kCells = (kRead - 2) * (kRead - 2);
    constexpr float kDetail = 0.5f, kApart = 0.1f, kMost = 1.2f;
    if (!now || !before) return {};
    float smooth[2][kSmooth][kSmooth], half[2][kRead][kRead];
    for (int which = 0; which < 2; ++which) {
        const float* const from = which ? before : now;
        for (int y = 0; y < kSmooth; ++y)
            for (int x = 0; x < kSmooth; ++x) {
                const float* const at = from + size_t(y) * kShiftSquare + x;
                const auto row = [](const float* p) { return p[0] + 2.0f * p[1] + p[2]; };
                smooth[which][y][x] = (row(at) + 2.0f * row(at + kShiftSquare) + row(at + 2 * kShiftSquare)) / 16.0f;
            }
    }
    Shift out;
    for (int round = 0; round < 3; ++round) {
        for (int which = 0; which < 2; ++which) {
            const float side = which ? -0.5f : 0.5f, moveX = out.x * side, moveY = out.y * side;
            const int wholeX = int(std::floor(moveX)), wholeY = int(std::floor(moveY));
            const float partX = moveX - float(wholeX), partY = moveY - float(wholeY);
            for (int y = 0; y < kRead; ++y)
                for (int x = 0; x < kRead; ++x) {
                    const float* const top = &smooth[which][y + 2 + wholeY][x + 2 + wholeX];
                    const float* const bottom = top + kSmooth;
                    half[which][y][x] = (top[0] + (top[1] - top[0]) * partX) * (1.0f - partY) + (bottom[0] + (bottom[1] - bottom[0]) * partX) * partY;
                }
        }
        double xx = 0.0, yy = 0.0, xy = 0.0, xd = 0.0, yd = 0.0;
        for (int y = 1; y + 1 < kRead; ++y)
            for (int x = 1; x + 1 < kRead; ++x) {
                const auto mean = [&](int row, int column) { return 0.5 * (double(half[0][row][column]) + double(half[1][row][column])); };
                const double slopeX = 0.5 * (mean(y, x + 1) - mean(y, x - 1)), slopeY = 0.5 * (mean(y + 1, x) - mean(y - 1, x));
                const double apart = double(half[0][y][x]) - double(half[1][y][x]);
                xx += slopeX * slopeX;
                yy += slopeY * slopeY;
                xy += slopeX * slopeY;
                xd += slopeX * apart;
                yd += slopeY * apart;
            }
        const double det = xx * yy - xy * xy;
        if (!(xx >= kDetail * kCells) || !(yy >= kDetail * kCells) || !(det >= kApart * xx * yy)) return {};
        out.x -= float((yy * xd - xy * yd) / det);
        out.y -= float((xx * yd - xy * xd) / det);
        if (!(std::fabs(out.x) <= kMost) || !(std::fabs(out.y) <= kMost)) return {};
    }
    out.found = true;
    return out;
}

// The vertical offset as a multiple of the sideways one: 0, 1 or -1. A square speaks where the picture moved sideways as the
// offset says it did, which a still camera's does and a turning one's does not; what it saw of up and down is one vote. Votes
// count by batches with both turns of the offset in them, as a camera that sinks pulls the two apart: three quarters of a batch
// for one answer, twice in a row, and it stands.
class VerticalOffset
{
public:
    static constexpr uint32_t kBatch = 48, kEachWay = 12, kAgree = 36;
    static constexpr float kStep = 0.3f, kSideways = 0.12f, kNear = 0.3f;
    // `step`: how much further to the side this frame's offset is than the one's before. The picture goes against it.
    void Add(const Shift& shift, float step) noexcept
    {
        if (known_ || !shift.found || !(std::fabs(step) > kStep) || std::fabs(shift.x + step) > kSideways) return;
        votes_[count_++] = -shift.y / step;
        if (step > 0.0f) ++right_;
        if (count_ < kBatch) return;
        ++batches_;
        int best = 0;
        best_ = 0;
        for (int answer = -1; answer <= 1; ++answer) {
            uint32_t agree = 0;
            for (const float vote : votes_) agree += std::fabs(vote - float(answer)) <= kNear ? 1u : 0u;
            if (agree > best_) {
                best_ = agree;
                best = answer;
            }
        }
        const bool told = best_ >= kAgree && right_ >= kEachWay && right_ <= kBatch - kEachWay;
        known_ = told && agreed_ && best == factor_;
        agreed_ = told;
        factor_ = told ? best : 0;
        count_ = right_ = 0;
    }
    bool Known() const noexcept { return known_; }
    float Of(float sideways) const noexcept { return known_ ? float(factor_) * sideways : 0.0f; }
    int Factor() const noexcept { return known_ ? factor_ : 0; }
    uint32_t Batches() const noexcept { return batches_; }
    uint32_t Best() const noexcept { return best_; }   // votes for the last batch's answer, of kBatch
private:
    float votes_[kBatch]{};
    uint32_t count_ = 0, right_ = 0, batches_ = 0, best_ = 0;
    int factor_ = 0;
    bool agreed_ = false, known_ = false;
};

// When its main thread is asked: for another scale, or where the values are no longer what was asked (the game's own menu),
// twice a second at most and one ask at a time. One the thread has not taken in time (it loads a level) is made again; three
// in a row that the engine's side refused are the last.
struct AskGate
{
    static constexpr uint64_t kApartMs = 500, kWaitMs = 5000;
    static constexpr uint32_t kMisses = 3;
    uint64_t askedMs = 0;
    uint32_t misses = 0, late = 0;
    bool waiting = false;
    bool Due(bool differs, uint64_t now) noexcept
    {
        if (waiting) {
            if (now - askedMs < kWaitMs) return false;
            waiting = false;
            ++late;
        }
        if (!differs || Over() || (askedMs && now - askedMs < kApartMs)) return false;
        waiting = true;
        askedMs = now;
        return true;
    }
    void Done(bool taken) noexcept
    {
        waiting = false;
        misses = taken ? 0 : misses + 1;
    }
    bool Over() const noexcept { return misses >= kMisses; }
};

// When the engine is asked for the picked mode's size: once DLSS has taken its anti-aliasing pass for half a second. It
// stays so in a menu or while loading, where there is no such pass, as its own pass brings a scaled scene to the output's
// size too. Given up for a while when the scene is there and DLSS does not take the pass.
struct ScaleLatch
{
    static constexpr uint32_t kTaken = 30, kIdle = 300, kRest = 600;
    uint32_t run = 0, idle = 0, rest = 0;
    bool on = false;
    // `scene`: the last frame had a 3D scene; `taken`: DLSS took the pass in it.
    bool Update(bool asked, bool scene, bool taken) noexcept
    {
        if (!asked) {
            *this = {};
            return false;
        }
        if (rest) --rest;
        run = taken ? (std::min)(run + 1, kTaken) : 0;
        idle = taken ? 0 : scene ? idle + 1 : idle;
        if (on && idle > kIdle) {
            on = false;
            rest = kRest;
        } else if (!on && !rest && run >= kTaken) {
            on = true;
            idle = 0;
        }
        return on;
    }
};
}
