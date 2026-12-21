// CPU tests of the camera-only motion policy (scene_feed/camera_only_policy.h).
// Built /W4 /WX, C++20, with source/native on the include path; no D3D. Exit code 0 when everything passed.
#include "scene_feed/camera_only_policy.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>

using namespace scene_feed::camera_only;

namespace
{
int gFailures = 0;

void Check(bool ok, const char* what, int line)
{
    if (ok)
        return;
    std::fprintf(stderr, "FAILED line %d: %s\n", line, what);
    ++gFailures;
}
#define CHECK(condition) Check((condition), #condition, __LINE__)

bool Near(float a, float b, float tolerance)
{
    return std::fabs(a - b) <= tolerance;
}

using Grid = std::array<CalibrationSample, kGridSamples>;

Grid Uniform(float gameX, float gameY, float oursX, float oursY)
{
    Grid grid{};
    for (auto& sample : grid)
    {
        sample.gameX = gameX;
        sample.gameY = gameY;
        sample.oursX = oursX;
        sample.oursY = oursY;
    }
    return grid;
}

void Feed(SignCalibrator& calibrator, const Grid& grid, uint32_t frames)
{
    for (uint32_t frame = 0; frame < frames; ++frame)
        (void)calibrator.AddFrame(grid.data(), grid.size());
}

void TestMath()
{
    float identity[16]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    float dx = 1.0f, dy = 1.0f;
    CHECK(CameraDeltaUv(identity, 0.25f, 0.75f, 0.5f, dx, dy));
    CHECK(Near(dx, 0.0f, 1e-6f));
    CHECK(Near(dy, 0.0f, 1e-6f));

    float shifted[16]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.2f, 0.4f, 0.0f, 1.0f};
    CHECK(CameraDeltaUv(shifted, 0.5f, 0.5f, 0.5f, dx, dy));
    CHECK(Near(dx, 0.1f, 1e-5f));  // previous ndc +0.2 in x: +0.1 in uv
    CHECK(Near(dy, -0.2f, 1e-5f)); // previous ndc +0.4 in y (y up): -0.2 in uv (y down)

    float behind[16]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f};
    dx = dy = 7.0f;
    CHECK(!CameraDeltaUv(behind, 0.5f, 0.5f, 0.5f, dx, dy));
    CHECK(dx == 0.0f && dy == 0.0f);

    float atInfinity[16]{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    CHECK(!CameraDeltaUv(atInfinity, 0.5f, 0.5f, 0.5f, dx, dy));

    CHECK(Near(EncodeMotion(0.1f, -1, 0.5f), -0.2f, 1e-6f));
    CHECK(Near(EncodeMotion(0.1f, 1, 1.0f / 1920.0f), 192.0f, 1e-2f));
}

void TestExtent()
{
    const Area whole = ResolveExtent(5u, 6u, 0u, 0u, 1920u, 1080u);
    CHECK(whole.left == 0u && whole.top == 0u && whole.width == 1920u && whole.height == 1080u);

    const Area inner = ResolveExtent(10u, 20u, 100u, 200u, 1920u, 1080u);
    CHECK(inner.left == 10u && inner.top == 20u && inner.width == 100u && inner.height == 200u);

    const Area clamped = ResolveExtent(1900u, 1000u, 100u, 200u, 1920u, 1080u);
    CHECK(clamped.left == 1900u && clamped.top == 1000u && clamped.width == 20u && clamped.height == 80u);

    const Area outside = ResolveExtent(4000u, 4000u, 10u, 10u, 1920u, 1080u);
    CHECK(outside.width == 0u && outside.height == 0u);
}

FrameConstants GoodConstants()
{
    FrameConstants constants;
    constants.clipToPrevClip[0] = 1.0f;
    constants.clipToPrevClip[5] = 1.0f;
    constants.clipToPrevClip[10] = 1.0f;
    constants.clipToPrevClip[15] = 1.0f;
    constants.mvecScaleX = 1.0f;
    constants.mvecScaleY = 1.0f;
    constants.cameraMotionIncluded = true;
    return constants;
}

void TestConstants()
{
    CHECK(ConstantsRejection(GoodConstants()) == nullptr);

    FrameConstants reset = GoodConstants();
    reset.reset = true;
    CHECK(ConstantsRejection(reset) != nullptr);

    FrameConstants objectsOnly = GoodConstants();
    objectsOnly.cameraMotionIncluded = false;
    CHECK(ConstantsRejection(objectsOnly) != nullptr);

    FrameConstants vectors3d = GoodConstants();
    vectors3d.motionVectors3D = true;
    CHECK(ConstantsRejection(vectors3d) != nullptr);

    FrameConstants noScale = GoodConstants();
    noScale.mvecScaleX = 0.0f;
    CHECK(ConstantsRejection(noScale) != nullptr);

    FrameConstants invalidScale = GoodConstants();
    invalidScale.mvecScaleY = 3.40282346638528859811704183484516925440e38f;
    CHECK(ConstantsRejection(invalidScale) != nullptr);

    FrameConstants nanMatrix = GoodConstants();
    nanMatrix.clipToPrevClip[3] = std::numeric_limits<float>::quiet_NaN();
    CHECK(ConstantsRejection(nanMatrix) != nullptr);

    FrameConstants empty;
    empty.mvecScaleX = 1.0f;
    empty.mvecScaleY = 1.0f;
    empty.cameraMotionIncluded = true;
    CHECK(ConstantsRejection(empty) != nullptr); // an all-zero matrix was never set
}

void TestMatchingCamera()
{
    SignCalibrator calibrator;
    const Grid grid = Uniform(0.0030f, 0.0020f, 0.0030f, 0.0020f);
    Feed(calibrator, grid, kMinFrames - 1);
    CHECK(calibrator.State() == FitState::eCollecting); // one frame short of the bar
    CHECK(calibrator.X().sign == 0);
    Feed(calibrator, grid, 1);
    CHECK(calibrator.State() == FitState::eLocked);
    CHECK(calibrator.X().sign == 1);
    CHECK(calibrator.Y().sign == 1);
    CHECK(Near(calibrator.X().slope, 1.0f, 1e-3f));
    CHECK(Near(calibrator.Y().slope, 1.0f, 1e-3f));
    CHECK(calibrator.Samples() >= kMinFrames * kGridSamples);
}

void TestMirroredAxis()
{
    SignCalibrator calibrator;
    Feed(calibrator, Uniform(-0.0030f, 0.0020f, 0.0030f, 0.0020f), kMinFrames);
    CHECK(calibrator.State() == FitState::eLocked);
    CHECK(calibrator.X().sign == -1);
    CHECK(calibrator.Y().sign == 1);
    CHECK(Near(calibrator.X().slope, -1.0f, 1e-3f));
    CHECK(Near(calibrator.Y().slope, 1.0f, 1e-3f));

    SignCalibrator bothMirrored;
    Feed(bothMirrored, Uniform(-0.0030f, -0.0020f, 0.0030f, 0.0020f), kMinFrames);
    CHECK(bothMirrored.State() == FitState::eLocked);
    CHECK(bothMirrored.X().sign == -1);
    CHECK(bothMirrored.Y().sign == -1);
}

void TestScaleMismatchIsMeasuredNotCalibrated()
{
    SignCalibrator calibrator;
    Feed(calibrator, Uniform(0.0045f, 0.0030f, 0.0030f, 0.0020f), kMinFrames);
    CHECK(calibrator.State() == FitState::eLocked);
    CHECK(calibrator.X().sign == 1);
    CHECK(Near(calibrator.X().slope, 1.5f, 1e-3f));
    CHECK(Near(calibrator.Y().slope, 1.5f, 1e-3f));
}

void TestStillCamera()
{
    SignCalibrator calibrator;
    Feed(calibrator, Uniform(0.0f, 0.0f, 0.0f, 0.0f), kMinFrames * 4);
    CHECK(calibrator.State() == FitState::eCollecting);
    CHECK(calibrator.X().sign == 0 && calibrator.Y().sign == 0);
    CHECK(calibrator.Frames() == 0u);
}

void TestAllObjectsScene()
{
    // Everything moves on its own while the camera is still: our vectors are zero.
    SignCalibrator stillCamera;
    Feed(stillCamera, Uniform(0.0100f, 0.0080f, 0.0f, 0.0f), kMinFrames * 4);
    CHECK(stillCamera.State() == FitState::eCollecting);
    CHECK(stillCamera.Frames() == 0u);

    // Camera motion is present but every pixel's own motion dwarfs it.
    SignCalibrator dwarfed;
    Feed(dwarfed, Uniform(0.0300f, 0.0300f, 0.0010f, 0.0010f), kMinFrames * 4);
    CHECK(dwarfed.State() == FitState::eCollecting);
    CHECK(dwarfed.Frames() == 0u);
}

void TestObjectsAmongCamera()
{
    // 70% of the screen follows the camera; 30% moves on its own and differs strongly in magnitude.
    SignCalibrator calibrator;
    Grid grid{};
    for (size_t index = 0; index < grid.size(); ++index)
    {
        const bool object = index % 10 < 3;
        grid[index].oursX = 0.0030f;
        grid[index].oursY = 0.0020f;
        grid[index].gameX = object ? -0.0300f : 0.0030f;
        grid[index].gameY = object ? 0.0300f : -0.0020f;
    }
    Feed(calibrator, grid, kMinFrames);
    CHECK(calibrator.State() == FitState::eLocked);
    CHECK(calibrator.X().sign == 1);
    CHECK(calibrator.Y().sign == -1);
    CHECK(Near(calibrator.X().slope, 1.0f, 1e-3f));
    CHECK(Near(calibrator.Y().slope, -1.0f, 1e-3f));
}

void TestNoClearMajority()
{
    SignCalibrator calibrator;
    Grid grid{};
    for (size_t index = 0; index < grid.size(); ++index)
    {
        const bool flipped = index % 2 == 0;
        grid[index].oursX = 0.0030f;
        grid[index].oursY = 0.0020f;
        grid[index].gameX = flipped ? -0.0030f : 0.0030f;
        grid[index].gameY = 0.0020f; // this axis is clear, the other is a coin toss
    }
    Feed(calibrator, grid, kMinFrames);
    CHECK(calibrator.State() == FitState::eCollecting);
    CHECK(calibrator.Windows() == 1u);
    CHECK(calibrator.X().sign == 0);
    Feed(calibrator, grid, kMinFrames * (kMaxWindows - 1));
    CHECK(calibrator.State() == FitState::eFailed);
    CHECK(calibrator.X().sign == 0 && calibrator.Y().sign == 0);
}

void TestOneAxisWithoutMotion()
{
    // A camera that only pans: y has no votes, so no decision yet.
    SignCalibrator calibrator;
    Feed(calibrator, Uniform(0.0030f, 0.0f, 0.0030f, 0.0f), kMinFrames * 2);
    CHECK(calibrator.State() == FitState::eCollecting);
    CHECK(calibrator.X().sign == 0);
}

void TestNonFiniteSamplesIgnored()
{
    SignCalibrator calibrator;
    const float notANumber = std::numeric_limits<float>::quiet_NaN();
    const float infinite = std::numeric_limits<float>::infinity();
    Feed(calibrator, Uniform(notANumber, 0.0020f, 0.0030f, 0.0020f), kMinFrames);
    Feed(calibrator, Uniform(0.0030f, 0.0020f, infinite, 0.0020f), kMinFrames);
    CHECK(calibrator.State() == FitState::eCollecting);
    CHECK(calibrator.Frames() == 0u);
}
}

int main()
{
    TestMath();
    TestExtent();
    TestConstants();
    TestMatchingCamera();
    TestMirroredAxis();
    TestScaleMismatchIsMeasuredNotCalibrated();
    TestStillCamera();
    TestAllObjectsScene();
    TestObjectsAmongCamera();
    TestNoClearMajority();
    TestOneAxisWithoutMotion();
    TestNonFiniteSamplesIgnored();
    if (gFailures)
    {
        std::fprintf(stderr, "%d check(s) failed\n", gFailures);
        return 1;
    }
    std::fprintf(stdout, "camera_only_tests: all checks passed\n");
    return 0;
}
