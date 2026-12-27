// V1.8.2: the rules by which a Vulkan game's camera is found and proven (source/native/scene_feed/vulkan_camera_policy.h).
// Built /W4 /WX, C++20, with source/native on the include path; no Vulkan. Exit code 0 when everything passed.
#include "vulkan_camera_truth.h"
#include <cstdio>

using namespace scene_feed::vulkan_camera;
namespace live_policy = scene_feed::live_policy;

namespace
{
int gFailures = 0;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); ++gFailures; } } while (false)

Place FindIn(const float* values, uint32_t floats, uint32_t expected = 0)
{
    Place places[4];
    SceneCamera cameras[4];
    const uint32_t count = PlacesIn(values, floats, Slot{}, truth::kWidth, truth::kHeight, places, cameras, 4);
    CHECK(expected ? count == expected : count >= 1);
    return count ? places[0] : Place{};
}

void TestBlock()
{
    truth::Camera before;
    const truth::Camera now = truth::Step(before, 3);
    const truth::Block block = truth::GBufferBlock(now, before);
    const Place place = FindIn(block.data(), uint32_t(block.size()));
    CHECK(place.offset == 12 && !place.columns && !place.turnOnly);
    CHECK(place.centred == 212 && place.exact == 204 && place.shift == 17);
    CHECK(place.First() == 12 && place.End() == 228);
    // Only the part that is needed is read.
    const View view = ReadView(block.data() + 12, 216, 12, place, truth::kWidth, truth::kHeight, true);
    CHECK(view.found && view.exact && !view.exactRefused && !view.world.turnOnly);
    for (int k = 0; k < 3; ++k) CHECK(std::fabs(view.eye[k] - now.eye[k]) < 1e-5);
    CHECK(std::fabs(view.world.jitterX - now.jitterX) < 0.001f && std::fabs(view.world.jitterY - now.jitterY) < 0.001f);
    CHECK(std::fabs(live_policy::CameraFovDegrees(view.world) - 60.0) < 0.01);
    // Direct3D's clip space: the truth's without a jitter, y up.
    double m[16];
    truth::Matrix(now, true, false, false, m);
    for (int k = 0; k < 16; ++k) CHECK(std::fabs(view.world.viewProjection[k] - m[k]) < 1e-5 * (1.0 + std::fabs(m[k])));
    // A part too short for the place.
    CHECK(!ReadView(block.data() + 12, 215, 12, place, truth::kWidth, truth::kHeight, true).found);
    // Whole numbers that are not the camera's place are not taken for it.
    truth::Block wrong = block;
    truth::Camera elsewhere = now;
    elsewhere.eye[0] += 3.0;
    truth::PutSteps(wrong.data() + 204, elsewhere.eye);
    const View refused = ReadView(wrong.data(), uint32_t(wrong.size()), 0, place, truth::kWidth, truth::kHeight, true);
    CHECK(refused.found && !refused.exact && refused.exactRefused);
}

void TestDirection()
{
    // A viewport of negative height: clip y runs up already.
    truth::Camera before;
    const truth::Camera now = truth::Step(before, 5);
    const truth::Block up = truth::GBufferBlock(now, before, false);
    const Place place = FindIn(up.data(), uint32_t(up.size()));
    const View view = ReadView(up.data(), uint32_t(up.size()), 0, place, truth::kWidth, truth::kHeight, false);
    double m[16];
    truth::Matrix(now, true, false, false, m);
    CHECK(view.found && view.exact);
    for (int k = 0; k < 16; ++k) CHECK(std::fabs(view.world.viewProjection[k] - m[k]) < 1e-5 * (1.0 + std::fabs(m[k])));
    CHECK(std::fabs(view.world.jitterY - now.jitterY) < 0.001f);
}

void TestForms()
{
    truth::Camera camera;
    camera = truth::Step(camera, 1);
    double m[16];
    // By columns, as GLSL's own packing has it.
    truth::Block block{};
    truth::Matrix(camera, true, true, true, m);
    truth::Put(block.data() + 16, m, true);
    Place place = FindIn(block.data(), uint32_t(block.size()), 1);
    CHECK(place.offset == 16 && place.columns && !place.Exact());
    // Only the matrix at the origin, with the place beside it twice: as floats and as whole numbers.
    block = {};
    truth::Matrix(camera, false, true, true, m);
    truth::Put(block.data(), m);
    for (int k = 0; k < 3; ++k) block[size_t(20 + k)] = static_cast<float>(camera.eye[k]);
    truth::PutSteps(block.data() + 32, camera.eye, 12);
    place = FindIn(block.data(), uint32_t(block.size()), 1);
    CHECK(place.turnOnly && place.centred == 0 && place.exact == 32 && place.shift == 12);
    const View view = ReadView(block.data(), uint32_t(block.size()), 0, place, truth::kWidth, truth::kHeight, true);
    CHECK(view.found && view.exact && !view.world.turnOnly && view.eyeKnown);
    // Without them it tells how the camera turned and no more.
    block = {};
    truth::Put(block.data(), m);
    place = FindIn(block.data(), uint32_t(block.size()), 1);
    CHECK(place.turnOnly && !place.Exact());
    // Near the world's origin nothing tells whole numbers from others.
    const double middle[3] = {0.5, 1.0, -0.7};
    int offset = -1, shift = 0;
    truth::PutSteps(block.data() + 32, middle);
    CHECK(!FindExact(block.data(), uint32_t(block.size()), middle, offset, shift));
    // Numbers of all kinds: no camera, no place.
    uint32_t state = 1;
    const double eye[3] = {5200.0, 410.0, 6900.0};
    for (int round = 0; round < 200; ++round)
    {
        for (float& value : block)
        {
            state = state * 1664525u + 1013904223u;
            std::memcpy(&value, &state, sizeof(value));
        }
        CHECK(!FindExact(block.data(), uint32_t(block.size()), eye, offset, shift));
    }
}

void TestMotion()
{
    // The exact place keeps the motion right wherever the camera is; the product with the world does not.
    double exactWorst = 0.0, worldWorst = 0.0;
    for (const double away : {0.0, 1000.0, 10000.0})
    {
        truth::Camera before;
        before.eye[0] = away * 0.8 + 11.3;
        before.eye[1] = 210.4;
        before.eye[2] = away * 0.6 + 7.9;
        View last;
        for (uint32_t frame = 0; frame < 60; ++frame)
        {
            const truth::Camera now = truth::Step(before, frame);
            const truth::Block block = truth::GBufferBlock(now, before);
            Place place = FindIn(block.data(), uint32_t(block.size()));
            const View view = ReadView(block.data(), uint32_t(block.size()), 0, place, truth::kWidth, truth::kHeight, true);
            place.exact = place.centred = -1;
            const View plain = ReadView(block.data(), uint32_t(block.size()), 0, place, truth::kWidth, truth::kHeight, true);
            CHECK(view.exact && plain.found && !plain.exact);
            if (last.found)
            {
                float motion[11];
                CHECK(Motion(last, view, motion));
                exactWorst = (std::max)(exactWorst, truth::MotionError(before, now, motion));
                // The same check a game's own matrix makes.
                const auto own = truth::ReprojectionBlock(before, now, false);
                const Reprojection game = ReadReprojection(own.data(), uint32_t(own.size()));
                CHECK(game.found && game.width == truth::kWidth);
                CHECK(MotionDifference(game, motion, last, view, false) < 0.05);
                const auto jittered = truth::ReprojectionBlock(before, now, true);
                CHECK(MotionDifference(ReadReprojection(jittered.data(), uint32_t(jittered.size())), motion, last, view, true) < 0.05);
                const truth::Block previous = truth::GBufferBlock(before, before);
                const View lastPlain = ReadView(previous.data(), uint32_t(previous.size()), 0, place, truth::kWidth, truth::kHeight, true);
                CHECK(Motion(lastPlain, plain, motion));
                worldWorst = (std::max)(worldWorst, truth::MotionError(before, now, motion));
            }
            last = view;
            before = now;
        }
    }
    std::printf("motion, worst: exact place %.4f px, product with the world %.4f px\n", exactWorst, worldWorst);
    CHECK(exactWorst < 0.03 && worldWorst > exactWorst * 4.0);
    // An axis that ran over the end of its whole number.
    truth::Camera a, b;
    a.eye[0] = 16383.9;
    b = a;
    b.eye[0] += 0.05;
    const truth::Block first = truth::GBufferBlock(a, a);
    const Place place = FindIn(first.data(), uint32_t(first.size()));
    View one = ReadView(first.data(), uint32_t(first.size()), 0, place, truth::kWidth, truth::kHeight, true), two = one;
    one.steps[0] = INT32_MAX - 10;
    two.steps[0] = INT32_MIN + 10;
    float motion[11];
    CHECK(Motion(one, two, motion) && std::fabs(motion[0] - 1.0f) < 0.01f);
}

void TestJitter()
{
    // The game's sign for y is the other way about, and a camera that is a frame behind is not this frame's.
    JitterMatch right, late, none;
    truth::Camera camera;
    float beforeX = 0.0f, beforeY = 0.0f;
    for (uint32_t frame = 0; frame < 40; ++frame)
    {
        const truth::Camera now = truth::Step(camera, frame);
        right.Add(now.jitterX, now.jitterY, now.jitterX, -now.jitterY, frame > 0, beforeX, beforeY);
        late.Add(camera.jitterX, camera.jitterY, now.jitterX, -now.jitterY, frame > 0, beforeX, beforeY);
        none.Add(0.0f, 0.0f, now.jitterX, -now.jitterY, frame > 0, beforeX, beforeY);
        beforeX = now.jitterX;
        beforeY = -now.jitterY;
        camera = now;
    }
    CHECK(right.Proven() && right.Sign() == 2 && !right.Late() && right.Moves());
    CHECK(!late.Proven() && late.Late() >= 20 && late.Moves());
    CHECK(!none.Proven() && !none.Moves() && none.Asked() >= 30);
}

void TestReprojection()
{
    truth::Camera before;
    auto block = truth::ReprojectionBlock(before, truth::Step(before, 2), false);
    CHECK(ReadReprojection(block.data(), 20).found && !ReadReprojection(block.data(), 19).found);
    block[2] *= 1.01f;
    CHECK(!ReadReprojection(block.data(), 20).found);
}
}

int main()
{
    TestBlock();
    TestDirection();
    TestForms();
    TestMotion();
    TestJitter();
    TestReprojection();
    if (gFailures) std::printf("%d failed\n", gFailures);
    else std::printf("all passed\n");
    return gFailures ? 1 : 0;
}
