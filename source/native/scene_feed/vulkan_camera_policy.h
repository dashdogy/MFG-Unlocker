#pragma once
// SceneFeed live: the camera of a Vulkan game (vulkan_camera.h), its rules without a Vulkan header, so tests/scene_feed
// checks them on the CPU.
//
// A block is what a draw had bound: a uniform or storage buffer's part, the push constants, or what an address in them
// points to. live_policy::FindSceneCameras finds the cameras in it. Two things are Vulkan's own:
//   - Clip y runs down the picture where the viewport's height is positive, and up, as Direct3D's, where it is negative.
//     Everything here is handed on in Direct3D's (TurnOver).
//   - Many Vulkan engines draw around the camera: the matrix that places the vertices has the camera at the origin, and the
//     camera's place is beside it as whole numbers. Far from the world's origin the product with the world in it is off by
//     up to a pixel in 32-bit floats (Enshrouded, 10,000 units out, a thing 3 units away). So where a block has both, the
//     view is made of the matrix at the origin and the exact place (Place::centred, Place::exact).
#include "scene_feed/live_policy.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace scene_feed::vulkan_camera
{
using live_policy::CameraForm;
using live_policy::SceneCamera;

enum class Source : uint8_t { eUniform = 0, eStorage = 1, ePush = 2, eAddress = 3 };
inline const wchar_t* SourceName(Source source) noexcept
{
    return source == Source::eUniform ? L"uniform buffer" : source == Source::eStorage ? L"storage buffer" : source == Source::ePush
        ? L"push constants" : L"buffer named by an address in the push constants";
}

// Where a draw finds a block.
struct Slot
{
    Source source = Source::eUniform;
    uint32_t set = 0, binding = 0, element = 0;
    uint32_t range = 0;         // of a uniform buffer, as it was bound: tells a pass's block from another's at the same binding
    uint32_t at = 0;            // eAddress: the byte of the push constants the address is at
    bool operator==(const Slot&) const = default;
};

// Where the camera is in a block, in floats from its start.
struct Place
{
    Slot slot;
    uint32_t offset = 0;
    bool columns = false;
    CameraForm form = CameraForm::eProduct;
    bool turnOnly = false;      // the matrix at `offset` has the camera at the origin
    int centred = -1;           // the same view with the camera at the origin; may be `offset` itself
    bool centredColumns = false;
    int exact = -1;             // three int32, the camera's place in steps of 2^-shift
    int shift = 0;
    bool Exact() const noexcept { return centred >= 0 && exact >= 0; }
    // The part of the block that has all of it.
    uint32_t First() const noexcept
    {
        uint32_t first = offset;
        if (Exact()) first = (std::min)({first, uint32_t(centred), uint32_t(exact)});
        return first;
    }
    uint32_t End() const noexcept
    {
        uint32_t end = offset + live_policy::CameraFloats(form);
        if (Exact()) end = (std::max)({end, uint32_t(centred) + 16u, uint32_t(exact) + 3u});
        return end;
    }
};
inline bool SamePlace(const Place& a, const Place& b) noexcept { return a.slot == b.slot && a.offset == b.offset && a.columns == b.columns && a.form == b.form; }

// Direct3D's clip space out of Vulkan's under a viewport of positive height.
inline void TurnOver(SceneCamera& camera) noexcept
{
    for (int k = 4; k < 8; ++k) camera.viewProjection[k] = -camera.viewProjection[k];
    camera.jitterY = -camera.jitterY;
}

// The place of the camera a product was made with: where x, y and w are all nothing. False: a camera that only turns has
// its origin there, or the rows do not cross in one point.
inline bool EyeOf(const SceneCamera& camera, double eye[3]) noexcept
{
    if (!camera.found || camera.turnOnly) return false;
    const double* const m = camera.viewProjection;
    const double* const a = m;
    const double* const b = m + 4;
    const double* const c = m + 12;
    const double bc[3] = {b[1] * c[2] - b[2] * c[1], b[2] * c[0] - b[0] * c[2], b[0] * c[1] - b[1] * c[0]};
    const double ca[3] = {c[1] * a[2] - c[2] * a[1], c[2] * a[0] - c[0] * a[2], c[0] * a[1] - c[1] * a[0]};
    const double ab[3] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    const double volume = a[0] * bc[0] + a[1] * bc[1] + a[2] * bc[2];
    if (!(std::fabs(volume) > 1e-9)) return false;
    for (int k = 0; k < 3; ++k)
    {
        eye[k] = -(a[3] * bc[k] + b[3] * ca[k] + c[3] * ab[k]) / volume;
        if (!std::isfinite(eye[k])) return false;
    }
    return true;
}

// Whether two cameras look the same way through the same lens, wherever they are.
inline bool SameTurn(const SceneCamera& a, const SceneCamera& b) noexcept
{
    if (!a.found || !b.found) return false;
    for (const int row : {0, 4, 12})
        for (int k = 0; k < 3; ++k)
            if (!(std::fabs(a.viewProjection[row + k] - b.viewProjection[row + k]) <= 1e-4 * (1.0 + std::fabs(a.viewProjection[row + k])))) return false;
    return true;
}

// How far three whole numbers in steps may be from a place that was solved from 32-bit floats.
inline double PlaceTolerance(const double eye[3]) noexcept
{
    return 0.01 + 2e-6 * (std::max)({std::fabs(eye[0]), std::fabs(eye[1]), std::fabs(eye[2])});
}
inline constexpr int kLeastShift = 4, kMostShift = 26;

// The camera's place as three int32 in steps of a power of two, anywhere in the block. A place that is near nothing on two
// axes does not tell them from any other numbers: false until the camera is elsewhere.
inline bool FindExact(const float* values, uint32_t floats, const double eye[3], int& offset, int& shift) noexcept
{
    int most = 0, telling = 0;
    for (int k = 0; k < 3; ++k)
    {
        if (!std::isfinite(eye[k])) return false;
        if (std::fabs(eye[k]) > std::fabs(eye[most])) most = k;
        telling += std::fabs(eye[k]) >= 2.0 ? 1 : 0;
    }
    if (telling < 2) return false;
    const double tolerance = PlaceTolerance(eye);
    for (uint32_t at = 0; at + 3 <= floats; ++at)
    {
        int32_t whole[3];
        std::memcpy(whole, values + at, sizeof(whole));
        const double ratio = double(whole[most]) / eye[most];
        if (!(ratio >= 8.0)) continue;
        const int steps = int(std::lround(std::log2(ratio)));
        if (steps < kLeastShift || steps > kMostShift) continue;
        const double unit = std::ldexp(1.0, -steps);
        bool same = true;
        for (int k = 0; k < 3 && same; ++k) same = std::fabs(double(whole[k]) * unit - eye[k]) <= tolerance + unit;
        if (!same) continue;
        offset = int(at);
        shift = steps;
        return true;
    }
    return false;
}

// The cameras of a block for a scene of `width` x `height`, most useful first as FindSceneCameras gives them, each with its
// matrix at the origin and its exact place where the block has them. How many.
inline uint32_t PlacesIn(const float* values, uint32_t floats, const Slot& slot, uint32_t width, uint32_t height, Place* out, SceneCamera* cameras,
    uint32_t room) noexcept
{
    constexpr uint32_t kMost = 4;
    SceneCamera found[kMost];
    const uint32_t count = (std::min)(live_policy::FindSceneCameras(values, floats, width, height, found, kMost), room);
    for (uint32_t index = 0; index < count; ++index)
    {
        const SceneCamera& camera = found[index];
        Place& place = out[index];
        place = Place{};
        place.slot = slot;
        place.offset = camera.offset;
        place.columns = camera.columns;
        place.form = camera.form;
        place.turnOnly = camera.turnOnly;
        cameras[index] = camera;
        if (camera.turnOnly)
        {
            // No product with the world in it. The place may still be there twice, as floats and as whole numbers.
            if (camera.form != CameraForm::eProduct) continue;
            for (uint32_t at = 0; at + 3 <= floats && place.exact < 0; at += 4)
            {
                const double eye[3] = {double(values[at]), double(values[at + 1]), double(values[at + 2])};
                bool sane = true;
                for (const double value : eye) sane = sane && std::isfinite(value) && std::fabs(value) < 1e6;
                if (sane && FindExact(values, floats, eye, place.exact, place.shift))
                {
                    place.centred = int(camera.offset);
                    place.centredColumns = camera.columns;
                }
            }
            continue;
        }
        double eye[3]{};
        if (!EyeOf(camera, eye) || !FindExact(values, floats, eye, place.exact, place.shift)) continue;
        for (uint32_t at = 0; at + 16 <= floats && place.centred < 0; at += 4)
            for (int order = 0; order < 2 && place.centred < 0; ++order)
            {
                const SceneCamera other = live_policy::SceneCameraAt(values, floats, at, order == 0, width, height);
                if (!other.found || !other.turnOnly || !SameTurn(camera, other)) continue;
                place.centred = int(at);
                place.centredColumns = order == 0;
            }
        if (place.centred < 0) place.exact = -1;
    }
    return count;
}

// A frame's camera, in Direct3D's clip space with its jitter taken out.
struct View
{
    bool found = false;
    SceneCamera world;          // `turnOnly`: it says how the camera turned, not where it is
    bool exact = false;         // the three below are known, and `world` is made of them
    SceneCamera centred;
    int32_t steps[3]{};
    int shift = 0;
    bool eyeKnown = false;
    double eye[3]{};
    bool exactRefused = false;  // the whole numbers are not the place the product was made with
};

// The camera at `place` of a block of which `values` holds `floats` from float `first` on. `down`: the viewport's height is
// positive.
inline View ReadView(const float* values, uint32_t floats, uint32_t first, const Place& place, uint32_t width, uint32_t height, bool down) noexcept
{
    View view;
    if (!values || place.First() < first || place.End() > first + floats) return view;
    view.world = live_policy::SceneCameraAt(values, floats, place.offset - first, place.columns, width, height, place.form);
    if (!view.world.found) return view;
    view.found = true;
    view.eyeKnown = EyeOf(view.world, view.eye);
    if (place.Exact())
    {
        view.centred = live_policy::SceneCameraAt(values, floats, uint32_t(place.centred) - first, place.centredColumns, width, height);
        std::memcpy(view.steps, values + (uint32_t(place.exact) - first), sizeof(view.steps));
        view.shift = place.shift;
        const double unit = std::ldexp(1.0, -place.shift);
        double eye[3];
        for (int k = 0; k < 3; ++k) eye[k] = double(view.steps[k]) * unit;
        bool same = view.centred.found && view.centred.turnOnly;
        if (same && view.eyeKnown)
        {
            const double tolerance = PlaceTolerance(eye) + unit;
            for (int k = 0; k < 3 && same; ++k) same = std::fabs(eye[k] - view.eye[k]) <= tolerance;
            same = same && SameTurn(view.world, view.centred);
        }
        view.exactRefused = !same;
        if (same)
        {
            view.exact = view.eyeKnown = true;
            std::memcpy(view.eye, eye, sizeof(eye));
            // The product again, in double.
            const double* const c = view.centred.viewProjection;
            view.world = view.centred;
            for (int row = 0; row < 16; row += 4)
                view.world.viewProjection[row + 3] = c[row + 3] - (c[row] * eye[0] + c[row + 1] * eye[1] + c[row + 2] * eye[2]);
            view.world.turnOnly = false;
        }
    }
    if (down)
    {
        TurnOver(view.world);
        if (view.exact) TurnOver(view.centred);
    }
    return view;
}

// ClipToPrevClip in live::FeedFrame::camera's form (live_policy::CameraClipToPrevClip), of exact places where both have one.
inline bool Motion(const View& previous, const View& current, float out[11]) noexcept
{
    if (!previous.found || !current.found || !out) return false;
    if (!previous.exact || !current.exact || previous.shift != current.shift)
        return live_policy::CameraClipToPrevClip(previous.world, current.world, out);
    // A point seen from the camera now is, seen from the one before, further by the way between them. The whole numbers'
    // difference is right across an overflow too.
    const double unit = std::ldexp(1.0, -current.shift);
    double way[3];
    for (int k = 0; k < 3; ++k) way[k] = double(int32_t(uint32_t(current.steps[k]) - uint32_t(previous.steps[k]))) * unit;
    double before[16], inverse[16], m[16];
    std::memcpy(before, previous.centred.viewProjection, sizeof(before));
    for (int row = 0; row < 16; row += 4) before[row + 3] += before[row] * way[0] + before[row + 1] * way[1] + before[row + 2] * way[2];
    if (!live_policy::Invert4(current.centred.viewProjection, inverse)) return false;
    live_policy::Multiply4(before, inverse, m);
    if (!(std::fabs(m[15]) > 1e-9)) return false;
    constexpr int order[11] = {0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14};
    float result[11];
    for (int k = 0; k < 11; ++k)
    {
        const double value = m[order[k]] / m[15];
        if (!(std::fabs(value) < 1e4)) return false;
        result[k] = static_cast<float>(value);
    }
    std::memcpy(out, result, sizeof(result));
    return true;
}

// Which camera is the frame's: its jitter is the one the game hands its upscaler for the same frame. The upscaler's sign is
// the game's affair, so each of the four readings is counted, and one has to hold.
class JitterMatch
{
public:
    static constexpr float kTelling = 0.05f;    // pixels: an offset smaller than this does not show its sign
    static constexpr float kSame = 0.02f;
    static constexpr uint32_t kProof = 8;
    // The camera's and the call's offsets in pixels of the scene, and the offset of the call before.
    void Add(float cameraX, float cameraY, float callX, float callY, bool beforeKnown, float beforeX, float beforeY) noexcept
    {
        if (std::fabs(cameraX) > 0.001f || std::fabs(cameraY) > 0.001f) ++moved_;
        if (std::fabs(callX) < kTelling || std::fabs(callY) < kTelling) return;
        ++asked_;
        const auto count = [&](float otherX, float otherY, uint32_t (&tally)[4]) {
            bool any = false;
            for (int sign = 0; sign < 4; ++sign)
            {
                const float x = sign & 1 ? -1.0f : 1.0f, y = sign & 2 ? -1.0f : 1.0f;
                if (std::fabs(cameraX - x * otherX) > kSame || std::fabs(cameraY - y * otherY) > kSame) continue;
                ++tally[sign];
                any = true;
            }
            return any;
        };
        if (!count(callX, callY, same_) && beforeKnown) count(beforeX, beforeY, late_);
    }
    int Sign() const noexcept
    {
        int best = 0;
        for (int sign = 1; sign < 4; ++sign)
            if (same_[sign] > same_[best]) best = sign;
        return best;
    }
    uint32_t Asked() const noexcept { return asked_; }
    uint32_t Same() const noexcept { return same_[Sign()]; }
    uint32_t Late() const noexcept { return (std::max)({late_[0], late_[1], late_[2], late_[3]}); }     // it is a frame behind
    bool Moves() const noexcept { return moved_ != 0; }                                                // the matrix has a jitter at all
    bool Proven() const noexcept { return Same() >= kProof && uint64_t(Same()) * 10 >= uint64_t(asked_) * 9; }

private:
    uint32_t asked_ = 0, moved_ = 0, same_[4]{}, late_[4]{};
};

// The frame-to-frame matrix a game made for a pass of its own (motion vectors of what stands still): 80 bytes, the pass's
// size in pixels, one over it, and the matrix from this frame's texture coordinates and depth to the last frame's texture
// coordinates, a row after a row. Only a check on the motion made here.
struct Reprojection
{
    bool found = false;
    uint32_t width = 0, height = 0;
    double m[16]{};
};
inline constexpr uint32_t kReprojectionBytes = 80;
inline Reprojection ReadReprojection(const float* values, uint32_t floats) noexcept
{
    Reprojection out;
    if (!values || floats != kReprojectionBytes / 4) return out;
    uint32_t size[2];
    std::memcpy(size, values, sizeof(size));
    for (int k = 0; k < 2; ++k)
        if (size[k] < 64 || size[k] > 16384 || !(std::fabs(double(values[2 + k]) * size[k] - 1.0) <= 1e-4)) return out;
    for (int k = 0; k < 16; ++k)
    {
        out.m[k] = double(values[4 + k]);
        if (!std::isfinite(out.m[k])) return out;
    }
    const double w = out.m[15];
    if (!(std::fabs(w) > 1e-6) || !(std::fabs(out.m[0] / w - 1.0) < 0.5) || !(std::fabs(out.m[5] / w - 1.0) < 0.5)) return out;
    out.width = size[0];
    out.height = size[1];
    out.found = true;
    return out;
}

// The most the two motions are apart, in pixels, over the picture at 3 and 30 units from the camera; below 0: not comparable.
// `jittered`: with both frames' jitters in ours.
inline double MotionDifference(const Reprojection& game, const float motion[11], const View& previous, const View& current, bool jittered) noexcept
{
    if (!game.found || !previous.found || !current.found) return -1.0;
    const double* const vp = current.world.viewProjection;
    const double length = std::sqrt(vp[12] * vp[12] + vp[13] * vp[13] + vp[14] * vp[14]);
    if (!(length > 1e-6)) return -1.0;
    const auto offset = [&](const View& view, double& x, double& y) {
        x = jittered ? 2.0 * double(view.world.jitterX) / game.width : 0.0;
        y = jittered ? -2.0 * double(view.world.jitterY) / game.height : 0.0;
    };
    double nowX, nowY, thenX, thenY, worst = 0.0;
    offset(current, nowX, nowY);
    offset(previous, thenX, thenY);
    for (const double away : {3.0, 30.0})
    {
        double z = vp[11], w = vp[15];
        for (int k = 0; k < 3; ++k)
        {
            const double point = vp[12 + k] / length * away + (current.eyeKnown ? current.eye[k] : 0.0);
            z += vp[8 + k] * point;
            w += vp[12 + k] * point;
        }
        if (!(std::fabs(w) > 1e-9)) return -1.0;
        const double depth = z / w;
        for (const double y : {-0.8, 0.0, 0.8})
            for (const double x : {-0.8, 0.0, 0.8})
            {
                const double u = (x + 1.0) * 0.5, v = (1.0 - y) * 0.5;
                const auto row = [&](int first) { return game.m[first] * u + game.m[first + 1] * v + game.m[first + 2] * depth + game.m[first + 3]; };
                const double gameW = row(12);
                const double ax = x - nowX, ay = y - nowY;
                const double ourW = double(motion[8]) * ax + double(motion[9]) * ay + double(motion[10]) * depth + 1.0;
                if (!(std::fabs(gameW) > 1e-9) || !(std::fabs(ourW) > 1e-9)) return -1.0;
                const double px = (double(motion[0]) * ax + double(motion[1]) * ay + double(motion[2]) * depth + double(motion[3])) / ourW + thenX;
                const double py = (double(motion[4]) * ax + double(motion[5]) * ay + double(motion[6]) * depth + double(motion[7])) / ourW + thenY;
                const double dx = (row(0) / gameW - (px + 1.0) * 0.5) * game.width, dy = (row(4) / gameW - (1.0 - py) * 0.5) * game.height;
                worst = (std::max)(worst, std::sqrt(dx * dx + dy * dy));
            }
    }
    return worst;
}
}
