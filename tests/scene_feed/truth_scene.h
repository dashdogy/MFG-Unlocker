#pragma once
// motiontests.1: a made scene whose motion is known at every pixel, for measuring what the scene feed makes of a game.
//
// A room seen by a camera that walks and turns, and in it what a game's own vectors are missed for: a crate that slides and
// turns, a ball that hops and spins, a figure that walks past with its arms and legs swinging, and the figure the camera
// follows (a third-person game's), which stays put on the screen while the room goes by. Their shadows move over the floor.
// Everything comes round after kFrames frames, so the scene can run for as long as a test needs.
//
// Cast on the CPU, a ray a sample: no shader and no device. For every pixel: the picture's grey, the depth as a game with
// reversed depth stores it (near / distance, the sky 0), where its surface was a frame ago in pixels (from this frame's place
// to the last one's, +X right, +Y down: what the composer owes a generator), and what kind of place it is (Region).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

namespace truth
{
inline constexpr uint32_t kWidth = 1024, kHeight = 576, kFrames = 64;
inline constexpr double kPi = 3.14159265358979323846, kNear = 0.1;
inline constexpr double kFocalY = 1.7320508075688772;   // a lens of 60 degrees from top to bottom
inline constexpr double kFocalX = kFocalY * double(kHeight) / double(kWidth);

struct Vec { double x = 0.0, y = 0.0, z = 0.0; };
inline Vec operator+(const Vec& a, const Vec& b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec operator-(const Vec& a, const Vec& b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec operator*(const Vec& a, double s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline double Dot(const Vec& a, const Vec& b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec Cross(const Vec& a, const Vec& b) noexcept
{
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline Vec Unit(const Vec& a) noexcept { return a * (1.0 / std::sqrt(Dot(a, a))); }

// An object's own directions in the world, each a unit long and across the others.
struct Axes { Vec x{1.0, 0.0, 0.0}, y{0.0, 1.0, 0.0}, z{0.0, 0.0, 1.0}; };
inline Vec Out(const Axes& axes, const Vec& v) noexcept { return axes.x * v.x + axes.y * v.y + axes.z * v.z; }
inline Vec In(const Axes& axes, const Vec& v) noexcept { return {Dot(axes.x, v), Dot(axes.y, v), Dot(axes.z, v)}; }
inline Axes Yawed(double yaw) noexcept
{
    return {{std::cos(yaw), 0.0, -std::sin(yaw)}, {0.0, 1.0, 0.0}, {std::sin(yaw), 0.0, std::cos(yaw)}};
}
// Turned about its own x: a leg about its hip.
inline Axes Pitched(const Axes& axes, double angle) noexcept
{
    const double c = std::cos(angle), s = std::sin(angle);
    return {axes.x, axes.y * c + axes.z * s, axes.z * c - axes.y * s};
}

enum class Owner : uint8_t { eWorld = 0, eRigid, eFigure, eFollower };
struct Body
{
    Vec centre;
    Axes axes;
    Vec half;              // a box; or
    double radius = 0.0;   // a ball
    Owner owner = Owner::eWorld;
    uint32_t seed = 0;
    double bound = 0.0;    // the radius of a ball around it
};
inline constexpr size_t kWorldBodies = 6, kRigidBodies = 2, kLimbs = 6;
inline constexpr size_t kBodies = kWorldBodies + kRigidBodies + 2 * kLimbs;
using Bodies = std::array<Body, kBodies>;

struct Camera { Vec eye; Axes axes; };

inline Camera CameraAt(double phase) noexcept
{
    const double yaw = 0.20 * std::sin(phase + 0.7), pitch = -0.12 + 0.03 * std::sin(2.0 * phase);
    Camera camera;
    camera.eye = {1.0 * std::sin(phase), 1.75 + 0.03 * std::sin(4.0 * phase), 0.8 * (1.0 - std::cos(phase))};
    camera.axes.z = {std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
    camera.axes.x = {std::cos(yaw), 0.0, -std::sin(yaw)};
    camera.axes.y = Cross(camera.axes.z, camera.axes.x);
    return camera;
}

// A figure of six parts, standing at `root` and facing `yaw`: arms and legs swing by `swing`, the body leans by `lean`.
inline void Figure(Body* out, const Vec& root, double yaw, double swing, double lean, Owner owner, uint32_t seed) noexcept
{
    const Axes facing = Yawed(yaw), body = Pitched(facing, lean);
    const Vec hip = root + Vec{0.0, 0.86, 0.0};
    const auto box = [&](const Vec& centre, const Axes& axes, const Vec& half) {
        Body part;
        part.centre = centre;
        part.axes = axes;
        part.half = half;
        part.owner = owner;
        part.seed = seed++;
        *out++ = part;
    };
    box(hip + body.y * 0.33, body, {0.21, 0.33, 0.12});
    Body head;
    head.centre = hip + body.y * 0.84;
    head.axes = body;
    head.radius = 0.15;
    head.owner = owner;
    head.seed = seed++;
    *out++ = head;
    for (const double side : {-1.0, 1.0})
    {
        const Axes leg = Pitched(facing, side * swing), arm = Pitched(facing, -side * swing);
        box(hip + facing.x * (side * 0.11) - leg.y * 0.42, leg, {0.085, 0.42, 0.09});
        box(hip + facing.x * (side * 0.28) + body.y * 0.60 - arm.y * 0.30, arm, {0.06, 0.31, 0.06});
    }
}

inline Bodies BodiesAt(double phase) noexcept
{
    Bodies bodies{};
    const auto box = [&](size_t at, const Vec& centre, const Vec& half, double yaw, Owner owner) {
        bodies[at].centre = centre;
        bodies[at].half = half;
        bodies[at].axes = Yawed(yaw);
        bodies[at].owner = owner;
        bodies[at].seed = uint32_t(at) + 1u;
    };
    box(0, {0.0, 2.6, 15.0}, {14.0, 2.6, 0.5}, 0.0, Owner::eWorld);      // the wall at the far end, open sky above it
    box(1, {-8.5, 2.6, 7.0}, {0.5, 2.6, 9.0}, 0.0, Owner::eWorld);
    box(2, {8.5, 1.4, 7.0}, {0.5, 1.4, 9.0}, 0.0, Owner::eWorld);
    box(3, {-2.9, 1.6, 8.0}, {0.2, 1.6, 0.2}, 0.3, Owner::eWorld);       // two pillars and a crate that stand
    box(4, {3.4, 1.6, 10.0}, {0.2, 1.6, 0.2}, 0.0, Owner::eWorld);
    box(5, {-4.6, 0.6, 6.2}, {0.6, 0.6, 0.6}, 0.5, Owner::eWorld);
    box(6, {2.4 + 1.1 * std::sin(2.0 * phase), 0.7, 7.2 + 0.7 * std::cos(2.0 * phase)}, {0.7, 0.7, 0.7}, phase, Owner::eRigid);
    Body& ball = bodies[7];
    ball.centre = {-2.0 + 0.9 * std::cos(2.0 * phase), 0.5 + 0.35 * (1.0 - std::cos(4.0 * phase)), 5.4 + 0.7 * std::sin(2.0 * phase)};
    ball.axes = Pitched(Yawed(0.6), 3.0 * phase);
    ball.radius = 0.5;
    ball.owner = Owner::eRigid;
    ball.seed = 8;
    // The walker goes to and fro across the room and turns at each end.
    Figure(&bodies[kWorldBodies + kRigidBodies], {1.2 * std::sin(phase + 2.0), 0.0, 5.2 + 0.4 * std::cos(phase)},
        0.5 * kPi * std::cos(phase + 2.0), 0.5 * std::sin(2.0 * phase), 0.08 * std::sin(phase), Owner::eFigure, 20);
    // The figure the camera follows: before it, on the ground, and turned as it is.
    const Camera camera = CameraAt(phase);
    const double yaw = 0.20 * std::sin(phase + 0.7);
    const Axes level = Yawed(yaw);
    Vec root = camera.eye + level.z * 2.7 + level.x * -0.45;
    root.y = 0.0;
    Figure(&bodies[kWorldBodies + kRigidBodies + kLimbs], root, yaw, 0.5 * std::sin(2.0 * phase + 0.5), 0.05, Owner::eFollower, 40);
    for (Body& body : bodies) body.bound = body.radius > 0.0 ? body.radius : std::sqrt(Dot(body.half, body.half));
    return bodies;
}

// ---------------------------------------------------------------- rays
inline constexpr int kGround = -1, kSky = -2;
struct Hit { double at = std::numeric_limits<double>::infinity(); int body = kSky; };

// How far along `way` (in its own lengths) the ray meets the body, or infinity.
inline double Meet(const Body& body, const Vec& from, const Vec& way, double wayLength2) noexcept
{
    constexpr double kNone = std::numeric_limits<double>::infinity();
    const Vec to = body.centre - from;
    const double along = Dot(to, way);
    if (Dot(to, to) - along * along / wayLength2 > body.bound * body.bound) return kNone;
    if (body.radius > 0.0)
    {
        const double b = along / wayLength2, c = (Dot(to, to) - body.radius * body.radius) / wayLength2, d = b * b - c;
        if (d < 0.0) return kNone;
        const double t = b - std::sqrt(d);
        return t > 1e-6 ? t : kNone;
    }
    const Vec o = In(body.axes, from - body.centre), v = In(body.axes, way);
    double enter = -kNone, leave = kNone;
    const double origin[3] = {o.x, o.y, o.z}, step[3] = {v.x, v.y, v.z}, half[3] = {body.half.x, body.half.y, body.half.z};
    for (int k = 0; k < 3; ++k)
    {
        if (std::fabs(step[k]) < 1e-12)
        {
            if (std::fabs(origin[k]) > half[k]) return kNone;
            continue;
        }
        const double a = (-half[k] - origin[k]) / step[k], b = (half[k] - origin[k]) / step[k];
        enter = (std::max)(enter, (std::min)(a, b));
        leave = (std::min)(leave, (std::max)(a, b));
    }
    return enter <= leave && enter > 1e-6 ? enter : kNone;
}

inline Hit Trace(const Bodies& bodies, const Vec& from, const Vec& way) noexcept
{
    Hit hit;
    if (way.y < -1e-12 && from.y > 0.0) hit = {-from.y / way.y, kGround};
    const double length2 = Dot(way, way);
    for (size_t index = 0; index < bodies.size(); ++index)
    {
        const double at = Meet(bodies[index], from, way, length2);
        if (at < hit.at) hit = {at, int(index)};
    }
    return hit;
}
// Whether anything of the bodies from `first` on stands between `from` and the light.
inline const Vec kLight = Unit({0.45, 0.85, -0.35});
inline bool Shaded(const Bodies& bodies, const Vec& from, size_t first) noexcept
{
    for (size_t index = first; index < bodies.size(); ++index)
        if (Meet(bodies[index], from, kLight, 1.0) < 1e6) return true;
    return false;
}

// ---------------------------------------------------------------- the surfaces' own patterns
inline double Lattice(int x, int y, int z, uint32_t seed) noexcept
{
    uint32_t h = uint32_t(x) * 73856093u ^ uint32_t(y) * 19349663u ^ uint32_t(z) * 83492791u ^ seed * 2654435761u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return double(h & 0xFFFFu) / 65535.0;
}
inline double Noise(const Vec& p, double cell, uint32_t seed) noexcept
{
    const double x = p.x / cell, y = p.y / cell, z = p.z / cell;
    const double fx = std::floor(x), fy = std::floor(y), fz = std::floor(z);
    const auto ease = [](double t) { return t * t * (3.0 - 2.0 * t); };
    const double u = ease(x - fx), v = ease(y - fy), w = ease(z - fz);
    const int ix = int(fx), iy = int(fy), iz = int(fz);
    double sum = 0.0;
    for (int corner = 0; corner < 8; ++corner)
    {
        const int dx = corner & 1, dy = (corner >> 1) & 1, dz = corner >> 2;
        sum += (dx ? u : 1.0 - u) * (dy ? v : 1.0 - v) * (dz ? w : 1.0 - w) * Lattice(ix + dx, iy + dy, iz + dz, seed);
    }
    return sum;
}
// `footprint`: what a pixel covers there. A pattern finer than two of them fades out, as a game's textures do.
inline double Pattern(const Vec& p, uint32_t seed, double footprint) noexcept
{
    const auto shown = [footprint](double cell) { return (std::min)(1.0, (std::max)(0.0, cell / (2.0 * footprint) - 0.5)); };
    return 0.5 + 0.55 * (Noise(p, 0.45, seed) - 0.5) * shown(0.45) + 0.75 * (Noise(p, 0.12, seed + 101u) - 0.5) * shown(0.12);
}

// ---------------------------------------------------------------- a frame
enum Region : uint8_t
{
    eWorld = 0,     // what stands still, seen a frame ago too
    eShadow,        // the same, in the shadow of something that moves, now or a frame ago
    eRigid,         // the crate and the ball
    eFigure,        // the figure that walks past
    eFollower,      // the figure the camera follows
    eUncovered,     // not seen a frame ago: hidden then, or outside the picture
    eEdge,          // within two pixels of where one of them ends
    kRegions,
    eNone = 255     // no measure: further than a stored motion can say
};
inline const char* RegionName(uint32_t region) noexcept
{
    static constexpr const char* kNames[] = {"world", "shadow", "rigid", "figure", "follower", "uncovered", "edge"};
    return region < kRegions ? kNames[region] : "-";
}

inline constexpr double kMotionSteps = 256.0;   // a stored motion counts in this share of a pixel
struct Frame
{
    std::vector<uint8_t> grey, region, owner;   // owner: Owner, whatever the region
    std::vector<float> depth;
    std::vector<int16_t> motion;   // two a pixel
    float camera[11]{};            // this frame's ClipToPrevClip, in FeedFrame::camera's form

    float MotionX(size_t at) const noexcept { return float(double(motion[at * 2]) / kMotionSteps); }
    float MotionY(size_t at) const noexcept { return float(double(motion[at * 2 + 1]) / kMotionSteps); }
};

// From one camera's clip space to the last one's, over the w row's own term (FeedFrame::camera), for a depth of near / distance.
inline void ClipToPrevious(const Camera& now, const Camera& before, float out[11]) noexcept
{
    const Vec columns[3] = {In(before.axes, now.axes.x), In(before.axes, now.axes.y), In(before.axes, now.axes.z)};
    const Vec move = In(before.axes, now.eye - before.eye);
    const auto part = [](const Vec& v, int k) { return k == 0 ? v.x : k == 1 ? v.y : v.z; };
    const double scale[3] = {kFocalX, kFocalY, 1.0};
    double m[12]{};
    for (int row = 0; row < 3; ++row)
    {
        m[row * 4] = part(columns[0], row) * scale[row] / kFocalX;
        m[row * 4 + 1] = part(columns[1], row) * scale[row] / kFocalY;
        m[row * 4 + 2] = part(move, row) * scale[row] / kNear;
        m[row * 4 + 3] = part(columns[2], row) * scale[row];
    }
    for (int k = 0; k < 11; ++k) out[k] = float(m[k] / m[11]);
}
// The motion a ClipToPrevClip gives the middle of a pixel at a depth.
inline void CameraMotion(const float camera[11], uint32_t x, uint32_t y, double depth, double& motionX, double& motionY) noexcept
{
    const double ndcX = (double(x) + 0.5) / double(kWidth) * 2.0 - 1.0, ndcY = 1.0 - (double(y) + 0.5) / double(kHeight) * 2.0;
    const double w = camera[8] * ndcX + camera[9] * ndcY + camera[10] * depth + 1.0;
    motionX = ((camera[0] * ndcX + camera[1] * ndcY + camera[2] * depth + camera[3]) / w - ndcX) * double(kWidth) * 0.5;
    motionY = -((camera[4] * ndcX + camera[5] * ndcY + camera[6] * depth + camera[7]) / w - ndcY) * double(kHeight) * 0.5;
}

// `rows` rows handed out to the machine's threads.
template <typename Work>
void InRows(uint32_t rows, Work work)
{
    const uint32_t threads = (std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));
    std::vector<std::thread> pool;
    pool.reserve(threads);
    for (uint32_t index = 0; index < threads; ++index)
        pool.emplace_back([=] { for (uint32_t row = index; row < rows; row += threads) work(row); });
    for (std::thread& thread : pool) thread.join();
}

class Scene
{
public:
    // Frame `index` of an endless run: it follows frame index - 1.
    const Frame& At(uint64_t index) const noexcept { return frames_[size_t(index % kFrames)]; }

    void Make()
    {
        frames_.resize(kFrames);
        for (uint32_t index = 0; index < kFrames; ++index) MakeFrame(index);
    }

private:
    static double PhaseOf(uint32_t index) noexcept { return 2.0 * kPi * double(index) / double(kFrames); }

    static Vec WayThrough(const Camera& camera, double x, double y) noexcept
    {
        const double ndcX = x / double(kWidth) * 2.0 - 1.0, ndcY = 1.0 - y / double(kHeight) * 2.0;
        return camera.axes.z + camera.axes.x * (ndcX / kFocalX) + camera.axes.y * (ndcY / kFocalY);
    }

    static double Shade(const Bodies& bodies, const Camera& camera, double x, double y) noexcept
    {
        const Vec way = WayThrough(camera, x, y);
        const Hit hit = Trace(bodies, camera.eye, way);
        if (hit.body == kSky)
        {
            const Vec up = Unit(way);
            return 0.72 + 0.35 * (Noise(up, 0.09, 7) - 0.5) + 0.2 * (Noise(up, 0.03, 9) - 0.5);
        }
        const Vec place = camera.eye + way * hit.at;
        const double footprint = hit.at * 2.0 / (kFocalY * double(kHeight));
        Vec own = place, normal{0.0, 1.0, 0.0};
        uint32_t seed = 3;
        if (hit.body >= 0)
        {
            const Body& body = bodies[size_t(hit.body)];
            own = In(body.axes, place - body.centre);
            seed = body.seed;
            if (body.radius > 0.0) normal = Out(body.axes, own * (1.0 / body.radius));
            else
            {
                const double ax = std::fabs(own.x) / body.half.x, ay = std::fabs(own.y) / body.half.y, az = std::fabs(own.z) / body.half.z;
                normal = ax >= ay && ax >= az ? body.axes.x * (own.x < 0.0 ? -1.0 : 1.0)
                    : ay >= az ? body.axes.y * (own.y < 0.0 ? -1.0 : 1.0) : body.axes.z * (own.z < 0.0 ? -1.0 : 1.0);
            }
        }
        double light = 0.45;
        const double facing = Dot(normal, kLight);
        if (facing > 0.0 && !Shaded(bodies, place + normal * 1e-3, 0)) light += 0.55 * facing;
        return Pattern(own, seed, footprint) * light;
    }

    void MakeFrame(uint32_t index)
    {
        Frame& frame = frames_[index];
        const size_t texels = size_t(kWidth) * kHeight;
        frame.grey.resize(texels);
        frame.region.assign(texels, uint8_t(eWorld));
        frame.depth.resize(texels);
        frame.motion.resize(texels * 2);
        const double phase = PhaseOf(index), phaseBefore = PhaseOf((index + kFrames - 1) % kFrames);
        const Camera now = CameraAt(phase), before = CameraAt(phaseBefore);
        const Bodies bodies = BodiesAt(phase), bodiesBefore = BodiesAt(phaseBefore);
        ClipToPrevious(now, before, frame.camera);
        std::vector<uint8_t>& owners = frame.owner;
        owners.resize(texels);
        InRows(kHeight, [&](uint32_t y) {
            for (uint32_t x = 0; x < kWidth; ++x)
            {
                const size_t at = size_t(y) * kWidth + x;
                double shade = 0.0;
                for (int sample = 0; sample < 4; ++sample)
                    shade += Shade(bodies, now, double(x) + (sample & 1 ? 0.75 : 0.25), double(y) + (sample & 2 ? 0.75 : 0.25));
                frame.grey[at] = uint8_t((std::min)(255.0, (std::max)(0.0, shade * 0.25 * 255.0)) + 0.5);
                TellPixel(frame, owners, at, x, y, now, before, bodies, bodiesBefore);
            }
        });
        // Where one owner ends beside another.
        InRows(kHeight, [&](uint32_t y) {
            for (uint32_t x = 0; x < kWidth; ++x)
            {
                const size_t at = size_t(y) * kWidth + x;
                if (frame.region[at] == eUncovered || frame.region[at] == eNone) continue;
                bool edge = false;
                for (int dy = -2; dy <= 2 && !edge; ++dy)
                    for (int dx = -2; dx <= 2 && !edge; ++dx)
                    {
                        const int nx = int(x) + dx, ny = int(y) + dy;
                        if (nx < 0 || ny < 0 || nx >= int(kWidth) || ny >= int(kHeight)) continue;
                        edge = owners[size_t(ny) * kWidth + size_t(nx)] != owners[at];
                    }
                if (edge) frame.region[at] = eEdge;
            }
        });
    }

    // The depth, the motion and the region of a pixel, all of them at its middle.
    static void TellPixel(Frame& frame, std::vector<uint8_t>& owners, size_t at, uint32_t x, uint32_t y, const Camera& now,
        const Camera& before, const Bodies& bodies, const Bodies& bodiesBefore) noexcept
    {
        const double middleX = double(x) + 0.5, middleY = double(y) + 0.5;
        const Vec way = WayThrough(now, middleX, middleY);
        const Hit hit = Trace(bodies, now.eye, way);
        const bool sky = hit.body == kSky;
        const Owner owner = hit.body >= 0 ? bodies[size_t(hit.body)].owner : Owner::eWorld;
        owners[at] = uint8_t(owner);
        frame.depth[at] = sky ? 0.0f : float(kNear / hit.at);
        const Vec place = sky ? way : now.eye + way * hit.at;
        // Where that piece of its surface was, seen from where the camera was. The sky only turns.
        Vec placeBefore = place;
        if (owner != Owner::eWorld)
        {
            const Body& body = bodies[size_t(hit.body)];
            const Body& was = bodiesBefore[size_t(hit.body)];
            placeBefore = was.centre + Out(was.axes, In(body.axes, place - body.centre));
        }
        const Vec seen = sky ? way : placeBefore - before.eye;
        const Vec view = In(before.axes, seen);
        double motionX = 1e9, motionY = 1e9;
        if (view.z > kNear)
        {
            motionX = (kFocalX * view.x / view.z * 0.5 + 0.5) * double(kWidth) - middleX;
            motionY = (0.5 - kFocalY * view.y / view.z * 0.5) * double(kHeight) - middleY;
        }
        if (!(std::fabs(motionX) < 127.0) || !(std::fabs(motionY) < 127.0))
        {
            frame.region[at] = eNone;
            frame.motion[at * 2] = frame.motion[at * 2 + 1] = 0;
            return;
        }
        frame.motion[at * 2] = int16_t(std::lround(motionX * kMotionSteps));
        frame.motion[at * 2 + 1] = int16_t(std::lround(motionY * kMotionSteps));
        const double beforeX = middleX + motionX, beforeY = middleY + motionY;
        const Hit first = Trace(bodiesBefore, before.eye, seen);
        const bool shown = beforeX >= 0.0 && beforeY >= 0.0 && beforeX <= double(kWidth) && beforeY <= double(kHeight)
            && (sky ? first.body == kSky : first.at >= 1.0 - 0.02 / std::sqrt(Dot(seen, seen)) - 1e-4);
        Region region = owner == Owner::eRigid ? eRigid : owner == Owner::eFigure ? eFigure
            : owner == Owner::eFollower ? eFollower : eWorld;
        if (!shown) region = eUncovered;
        else if (region == eWorld && !sky)
        {
            const Vec lifted = place + Vec{0.0, 1e-3, 0.0};
            if (Shaded(bodies, lifted, kWorldBodies) || Shaded(bodiesBefore, lifted, kWorldBodies)) region = eShadow;
        }
        frame.region[at] = uint8_t(region);
    }

    std::vector<Frame> frames_;
};

// ---------------------------------------------------------------- the measure
// How far off a motion is, over many pixels.
struct Tally
{
    static constexpr uint32_t kBins = 256;     // a quarter of a pixel each, the last for all above
    uint64_t places = 0, bins[kBins]{};
    double miss = 0.0, moved = 0.0;

    void Add(double off, double length) noexcept
    {
        ++places;
        const double counted = std::isfinite(off) ? (std::min)(off, 256.0) : 256.0;
        miss += counted;
        moved += length;
        ++bins[(std::min)(kBins - 1, uint32_t(counted * 4.0))];
    }
    void Add(const Tally& other) noexcept
    {
        places += other.places;
        miss += other.miss;
        moved += other.moved;
        for (uint32_t bin = 0; bin < kBins; ++bin) bins[bin] += other.bins[bin];
    }
    double Mean() const noexcept { return places ? miss / double(places) : 0.0; }
    double Moved() const noexcept { return places ? moved / double(places) : 0.0; }
    // The share of the places no more than `pixels` off (a whole number of quarters).
    double Within(double pixels) const noexcept
    {
        uint64_t sum = 0;
        for (uint32_t bin = 0; bin < kBins && double(bin + 1) * 0.25 <= pixels + 1e-9; ++bin) sum += bins[bin];
        return places ? double(sum) / double(places) : 0.0;
    }
    // How far off nine places of ten are at most.
    double Ninth() const noexcept
    {
        uint64_t sum = 0;
        for (uint32_t bin = 0; bin < kBins; ++bin)
            if ((sum += bins[bin]) * 10 >= places * 9) return double(bin + 1) * 0.25;
        return 256.0;
    }
};
}
