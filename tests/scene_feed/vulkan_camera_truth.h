#pragma once
// A made-up Vulkan game's camera, for vulkan_camera_tests.cpp and vulkan_camera_routes_tests.cpp: known in double, written in
// the 32-bit floats a game writes. Clip y runs down, depth is reversed, and the block is laid out as Enshrouded's for its
// G-buffer pass (1024 bytes): the product with the world at byte 48, last frame's at 112, the camera's place as floats at 176
// and as whole numbers in steps of 2^-17 at 816, the matrix with the camera at the origin at 848.
#include "scene_feed/vulkan_camera_policy.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace truth
{
namespace live_policy = scene_feed::live_policy;
constexpr uint32_t kWidth = 2560, kHeight = 1440;
constexpr uint32_t kBlockFloats = 256;

struct Camera
{
    double eye[3]{5200.0, 410.0, 6900.0};
    double yaw = 0.7, pitch = -0.2;
    float jitterX = 0.0f, jitterY = 0.0f;   // pixels, +Y down
    double fov = 60.0;
};

// Row after row; the camera at the origin, or in the world. `down`: clip y runs down (a viewport of positive height).
inline void Matrix(const Camera& c, bool world, bool jittered, bool down, double out[16])
{
    const double cy = std::cos(c.yaw), sy = std::sin(c.yaw), cp = std::cos(c.pitch), sp = std::sin(c.pitch);
    const double forward[3] = {sy * cp, sp, cy * cp}, right[3] = {cy, 0.0, -sy};
    const double up[3] = {forward[1] * right[2] - forward[2] * right[1], forward[2] * right[0] - forward[0] * right[2], forward[0] * right[1] - forward[1] * right[0]};
    const double fy = 1.0 / std::tan(c.fov * 3.14159265358979323846 / 360.0), fx = fy * kHeight / kWidth;
    constexpr double nearest = 0.1, farthest = 8000.0;
    const double x = jittered ? 2.0 * double(c.jitterX) / kWidth : 0.0, y = jittered ? 2.0 * double(c.jitterY) / kHeight * (down ? 1.0 : -1.0) : 0.0;
    const double projection[16] = {fx, 0, x, 0, 0, down ? -fy : fy, y, 0, 0, 0, -nearest / (farthest - nearest), nearest * farthest / (farthest - nearest), 0, 0, 1, 0};
    double view[16]{};
    const double* const axes[3] = {right, up, forward};
    for (int row = 0; row < 3; ++row)
    {
        for (int k = 0; k < 3; ++k) view[row * 4 + k] = axes[row][k];
        if (world) view[row * 4 + 3] = -(axes[row][0] * c.eye[0] + axes[row][1] * c.eye[1] + axes[row][2] * c.eye[2]);
    }
    view[15] = 1.0;
    live_policy::Multiply4(projection, view, out);
}

inline void Put(float* values, const double m[16], bool columns = false)
{
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column) values[columns ? column * 4 + row : row * 4 + column] = static_cast<float>(m[row * 4 + column]);
}
inline void PutSteps(float* values, const double eye[3], int shift = 17)
{
    int32_t steps[3];
    for (int k = 0; k < 3; ++k) steps[k] = int32_t(std::llround(std::ldexp(eye[k], shift)));
    std::memcpy(values, steps, sizeof(steps));
}

using Block = std::array<float, kBlockFloats>;
inline Block GBufferBlock(const Camera& now, const Camera& before, bool down = true)
{
    Block block{};
    double m[16];
    Matrix(now, true, true, down, m);
    Put(block.data() + 12, m);
    Matrix(before, true, true, down, m);
    Put(block.data() + 28, m);
    for (int k = 0; k < 3; ++k) block[size_t(44 + k)] = static_cast<float>(now.eye[k]);
    PutSteps(block.data() + 204, now.eye);
    PutSteps(block.data() + 208, before.eye);
    Matrix(now, false, true, down, m);
    Put(block.data() + 212, m);
    return block;
}

// ClipToPrevClip in Direct3D's clip space without the jitters, in double.
inline void Motion(const Camera& before, const Camera& now, double out[16])
{
    double then[16], current[16], inverse[16];
    Matrix(before, true, false, false, then);
    Matrix(now, true, false, false, current);
    live_policy::Invert4(current, inverse);
    live_policy::Multiply4(then, inverse, out);
}
// The most `motion` is off the truth, in pixels of 3840x2160, for things 3 and 30 units away.
inline double MotionError(const Camera& before, const Camera& now, const float motion[11])
{
    double m[16];
    Motion(before, now, m);
    double worst = 0.0;
    for (const double away : {3.0, 30.0})
    {
        const double depth = 0.1 * 8000.0 / (8000.0 - 0.1) / away - 0.1 / (8000.0 - 0.1);
        for (const double y : {-0.8, 0.0, 0.8})
            for (const double x : {-0.8, 0.0, 0.8})
            {
                const auto row = [&](int first) { return m[first] * x + m[first + 1] * y + m[first + 2] * depth + m[first + 3]; };
                const double w = double(motion[8]) * x + double(motion[9]) * y + double(motion[10]) * depth + 1.0;
                const double px = (double(motion[0]) * x + double(motion[1]) * y + double(motion[2]) * depth + double(motion[3])) / w;
                const double py = (double(motion[4]) * x + double(motion[5]) * y + double(motion[6]) * depth + double(motion[7])) / w;
                worst = (std::max)(worst, std::hypot((px - row(0) / row(12)) * 1920.0, (py - row(4) / row(12)) * 1080.0));
            }
    }
    return worst;
}

// The 80 bytes of a game's own motion vector pass: size, one over it, and texture coordinates to last frame's.
inline std::array<float, 20> ReprojectionBlock(const Camera& before, const Camera& now, bool jittered)
{
    double then[16], current[16], inverse[16], clip[16], half[16], out[16];
    Matrix(before, true, jittered, true, then);
    Matrix(now, true, jittered, true, current);
    live_policy::Invert4(current, inverse);
    live_policy::Multiply4(then, inverse, clip);
    const double to[16] = {2, 0, 0, -1, 0, 2, 0, -1, 0, 0, 1, 0, 0, 0, 0, 1}, back[16] = {0.5, 0, 0, 0.5, 0, 0.5, 0, 0.5, 0, 0, 1, 0, 0, 0, 0, 1};
    live_policy::Multiply4(clip, to, half);
    live_policy::Multiply4(back, half, out);
    std::array<float, 20> block{};
    const uint32_t size[2] = {kWidth, kHeight};
    std::memcpy(block.data(), size, sizeof(size));
    block[2] = 1.0f / kWidth;
    block[3] = 1.0f / kHeight;
    Put(block.data() + 4, out);
    return block;
}

// A walk with a turn in it, and a jitter that repeats after eight frames.
inline Camera Step(const Camera& from, uint32_t frame)
{
    constexpr float x[8] = {0.0f, -0.25f, 0.25f, -0.375f, 0.125f, -0.125f, 0.375f, -0.4375f};
    constexpr float y[8] = {-0.1667f, 0.1667f, -0.3889f, -0.0556f, 0.2778f, -0.2778f, 0.0556f, 0.3889f};
    Camera to = from;
    to.eye[0] += 0.031;
    to.eye[1] += 0.004;
    to.eye[2] -= 0.027;
    to.yaw += 0.011;
    to.pitch += 0.002 * std::sin(frame * 0.1);
    to.jitterX = x[frame % 8];
    to.jitterY = y[frame % 8];
    return to;
}
}
