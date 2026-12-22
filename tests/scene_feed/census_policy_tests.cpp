// SceneFeed Step 0: the census observer's API-free decisions (source/native/scene_feed/census_policy.h).
#include "scene_feed/census_policy.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

using namespace scene_feed::census_policy;

namespace
{
int gFailures = 0;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); ++gFailures; } } while (false)

bool Close(float a, float b, float tolerance = 1e-5f) { return std::fabs(a - b) <= tolerance; }

void Multiply(const float (&a)[16], const float (&b)[16], float (&out)[16])
{
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a[row * 4 + k] * b[k * 4 + column];
            out[row * 4 + column] = sum;
        }
}

void Transpose(const float (&a)[16], float (&out)[16])
{
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column) out[column * 4 + row] = a[row * 4 + column];
}

void TestMatrices()
{
    float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    CHECK(ClassifyMatrix(identity) == MatrixClass::eNearIdentity);
    float nearly[16] = {1.01f, 0.02f, 0, 0, -0.02f, 0.99f, 0, 0, 0, 0, 1, 0, 0.1f, -0.05f, 0, 1};
    CHECK(ClassifyMatrix(nearly) == MatrixClass::eNearIdentity);

    float projection[16] = {1.2f, 0, 0, 0, 0, 2.1f, 0, 0, 0, 0, 1.001f, 1, 0, 0, -0.1f, 0};
    CHECK(ClassifyMatrix(projection) == MatrixClass::ePerspective);
    float transposed[16];
    Transpose(projection, transposed);
    CHECK(ClassifyMatrix(transposed) == MatrixClass::ePerspective);
    float reversedInfinite[16] = {1.2f, 0, 0, 0, 0, 2.1f, 0, 0, 0, 0, 0, 1, 0, 0, 0.1f, 0};
    CHECK(ClassifyMatrix(reversedInfinite) == MatrixClass::ePerspective);
    float jittered[16] = {1.2f, 0, 0, 0, 0, 2.1f, 0, 0, 0.0004f, -0.0007f, 1.001f, 1, 0, 0, -0.1f, 0};
    CHECK(ClassifyMatrix(jittered) == MatrixClass::ePerspective);

    const float c = std::cos(1.0f), s = std::sin(1.0f);
    float view[16] = {c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0, 100, -20, 7, 1};
    CHECK(ClassifyMatrix(view) == MatrixClass::eRigid);
    Transpose(view, transposed);
    CHECK(ClassifyMatrix(transposed) == MatrixClass::eRigid);

    float viewProjection[16];
    Multiply(view, projection, viewProjection);
    CHECK(ClassifyMatrix(viewProjection) == MatrixClass::eViewProj);
    Transpose(viewProjection, transposed);
    CHECK(ClassifyMatrix(transposed) == MatrixClass::eViewProj);

    float zeros[16]{};
    CHECK(ClassifyMatrix(zeros) == MatrixClass::eNone);
    float scaled[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 2, 0, 5, 5, 5, 1};
    CHECK(ClassifyMatrix(scaled) == MatrixClass::eNone);
    float invalid[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    invalid[5] = std::numeric_limits<float>::quiet_NaN();
    CHECK(ClassifyMatrix(invalid) == MatrixClass::eNone);
    float huge[16] = {1e9f, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    CHECK(ClassifyMatrix(huge) == MatrixClass::eNone);
    static_assert(uint32_t(MatrixClass::ePerspective) > uint32_t(MatrixClass::eViewProj));
}

void TestConversions()
{
    CHECK(HalfToFloat(0x3C00) == 1.0f);
    CHECK(HalfToFloat(0xC000) == -2.0f);
    CHECK(HalfToFloat(0x3800) == 0.5f);
    CHECK(HalfToFloat(0x0000) == 0.0f);
    CHECK(Close(HalfToFloat(0x0001), 5.96046448e-08f, 1e-12f));
    CHECK(std::isinf(HalfToFloat(0x7C00)));

    float value = -1.0f;
    const uint8_t d24[4] = {0xFF, 0xFF, 0xFF, 0x12};
    CHECK(DepthOf(DXGI_FORMAT_D24_UNORM_S8_UINT, d24, value) && value == 1.0f);
    CHECK(DepthOf(DXGI_FORMAT_R24_UNORM_X8_TYPELESS, d24, value) && value == 1.0f);
    const float stored = 0.25f;
    uint8_t d32[8]{};
    std::memcpy(d32, &stored, sizeof(stored));
    CHECK(DepthOf(DXGI_FORMAT_D32_FLOAT, d32, value) && value == 0.25f);
    CHECK(DepthOf(DXGI_FORMAT_R32G8X24_TYPELESS, d32, value) && value == 0.25f);
    const uint8_t d16[2] = {0xFF, 0xFF};
    CHECK(DepthOf(DXGI_FORMAT_D16_UNORM, d16, value) && value == 1.0f);
    CHECK(!DepthOf(DXGI_FORMAT_R8G8B8A8_UNORM, d16, value));

    float r = 0.0f, g = 0.0f;
    const uint8_t unorm16[4] = {0xFF, 0xFF, 0x00, 0x00};
    CHECK(RgOf(DXGI_FORMAT_R16G16_UNORM, unorm16, r, g) && r == 1.0f && g == 0.0f);
    const uint8_t snorm8[2] = {0x81, 0x7F};
    CHECK(RgOf(DXGI_FORMAT_R8G8_SNORM, snorm8, r, g) && r == -1.0f && g == 1.0f);
    const uint8_t half[4] = {0x00, 0x3C, 0x00, 0xC0};
    CHECK(RgOf(DXGI_FORMAT_R16G16_FLOAT, half, r, g) && r == 1.0f && g == -2.0f);
    CHECK(RgOf(DXGI_FORMAT_R16G16B16A16_FLOAT, half, r, g) && r == 1.0f && g == -2.0f);
    CHECK(!RgOf(DXGI_FORMAT_R16G16_TYPELESS, half, r, g));   // the view's format decides

    const uint8_t first[4] = {255, 0, 0, 255};
    CHECK(LumaOf(DXGI_FORMAT_R8G8B8A8_UNORM, first, value) && Close(value, 0.2126f));
    CHECK(LumaOf(DXGI_FORMAT_B8G8R8A8_UNORM, first, value) && Close(value, 0.0722f));
    const uint8_t ten[4] = {0xFF, 0x03, 0x00, 0x00};
    CHECK(LumaOf(DXGI_FORMAT_R10G10B10A2_UNORM, ten, value) && Close(value, 0.2126f));

    CHECK(TexelBytes(DXGI_FORMAT_R32G8X24_TYPELESS) == 8);
    CHECK(TexelBytes(DXGI_FORMAT_D24_UNORM_S8_UINT) == 4);
    CHECK(TexelBytes(DXGI_FORMAT_R8G8_UNORM) == 2);
    CHECK(TexelBytes(DXGI_FORMAT_BC1_UNORM) == 0);
    CHECK(SupportsKind(DumpKind::eDepth, DXGI_FORMAT_D32_FLOAT));
    CHECK(!SupportsKind(DumpKind::eRg, DXGI_FORMAT_R16G16_TYPELESS));
    CHECK(!SupportsKind(DumpKind::eLuma, DXGI_FORMAT_R16G16_FLOAT));
}

void TestDecimate()
{
    CHECK(Decimation(3840) == 4);
    CHECK(Decimation(1920) == 2);
    CHECK(Decimation(640) == 1);

    // Four blocks of 2x2, each a flat grey, in rows padded to 20 bytes.
    constexpr size_t kPitch = 20;
    std::vector<uint8_t> source(kPitch * 4, uint8_t(0));
    const uint8_t grey[2][2] = {{10, 50}, {90, 130}};
    for (size_t y = 0; y < 4; ++y)
        for (size_t x = 0; x < 4; ++x)
            for (size_t channel = 0; channel < 3; ++channel) source[y * kPitch + x * 4 + channel] = grey[y / 2][x / 2];
    std::vector<uint8_t> out;
    uint32_t width = 0, height = 0;
    CHECK(Decimate(DumpKind::eLuma, source.data(), kPitch, 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, 2, out, width, height));
    CHECK(width == 2 && height == 2 && out.size() == 4);
    if (out.size() == 4) CHECK(out[0] == 10 && out[1] == 50 && out[2] == 90 && out[3] == 130);

    // Nearest sampling: only texels (0,0), (2,0), (0,2), (2,2) can appear.
    std::vector<float> depth(16);
    for (size_t index = 0; index < depth.size(); ++index) depth[index] = float(index);
    CHECK(Decimate(DumpKind::eDepth, reinterpret_cast<const uint8_t*>(depth.data()), 16, 4, 4, DXGI_FORMAT_D32_FLOAT, 2, out, width, height));
    CHECK(out.size() == 16);
    float picked[4]{};
    if (out.size() == 16) std::memcpy(picked, out.data(), sizeof(picked));
    CHECK(picked[0] == 0.0f && picked[1] == 2.0f && picked[2] == 8.0f && picked[3] == 10.0f);

    const uint8_t pair[4] = {0x00, 0x3C, 0x00, 0xC0};
    CHECK(Decimate(DumpKind::eRg, pair, 4, 1, 1, DXGI_FORMAT_R16G16_FLOAT, 1, out, width, height));
    CHECK(out.size() == 8);

    CHECK(!Decimate(DumpKind::eRg, pair, 4, 1, 1, DXGI_FORMAT_BC1_UNORM, 1, out, width, height));
    CHECK(!Decimate(DumpKind::eLuma, nullptr, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 1, out, width, height));
    CHECK(!Decimate(DumpKind::eLuma, source.data(), kPitch, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, 2, out, width, height));

    const std::vector<uint8_t> pixels{1, 2, 3, 4};
    const auto file = BuildDump(DumpKind::eDepth, 1, 1, 8, 8, 40, 8, -1, 77, 12, pixels);
    CHECK(file.size() == kDumpHeaderBytes + 4);
    CHECK(!std::memcmp(file.data(), "SFDUMP1\0", 8));
    uint32_t field = 0;
    uint64_t wide = 0;
    std::memcpy(&field, file.data() + 8, 4); CHECK(field == 1);
    std::memcpy(&field, file.data() + 20, 4); CHECK(field == 8);
    std::memcpy(&field, file.data() + 28, 4); CHECK(field == 40);
    std::memcpy(&field, file.data() + 36, 4); CHECK(field == 0xFFFFFFFFu);
    std::memcpy(&wide, file.data() + 40, 8); CHECK(wide == 77);
    std::memcpy(&wide, file.data() + 48, 8); CHECK(wide == 12);
    CHECK(file[64] == 1 && file[67] == 4);
}

void TestCandidates()
{
    CHECK(AspectMatches(1920, 1080, 3840, 2160));
    CHECK(AspectMatches(1919, 1080, 3840, 2160));
    CHECK(!AspectMatches(2048, 2048, 3840, 2160));
    CHECK(!AspectMatches(0, 1080, 3840, 2160));
    CHECK(LargeEnough(960, 3840));
    CHECK(!LargeEnough(959, 3840));

    CHECK(IsVelocityCandidate(DXGI_FORMAT_R16G16_FLOAT, 0, 1));
    CHECK(IsVelocityCandidate(DXGI_FORMAT_R8G8_UNORM, 3, 1));
    CHECK(!IsVelocityCandidate(DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 500));
    CHECK(IsVelocityCandidate(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 60));
    CHECK(!IsVelocityCandidate(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 10));
    CHECK(!IsVelocityCandidate(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 500));

    CHECK(FullscreenDraw(3, 1));
    CHECK(FullscreenDraw(6, 1));
    CHECK(!FullscreenDraw(7, 1));
    CHECK(!FullscreenDraw(6, 2));
    // compares depth, reads a picture of the scene
    CHECK(SceneQuad(true, false));
    CHECK(!SceneQuad(true, true) && !SceneQuad(false, false) && !SceneQuad(false, true));
    CHECK(PictureFormat(DXGI_FORMAT_R8G8B8A8_TYPELESS) && PictureFormat(DXGI_FORMAT_R11G11B10_FLOAT));
    CHECK(PictureFormat(DXGI_FORMAT_R16G16B16A16_FLOAT) && PictureFormat(DXGI_FORMAT_R10G10B10A2_UNORM));
    CHECK(!PictureFormat(DXGI_FORMAT_R8_UNORM) && !PictureFormat(DXGI_FORMAT_R16G16_FLOAT));
    CHECK(!PictureFormat(DXGI_FORMAT_R32G8X24_TYPELESS) && !PictureFormat(DXGI_FORMAT_R24G8_TYPELESS));

    bool found = false;
    for (const wchar_t* name : kAntiCheatPaths) found = found || !_wcsicmp(name, L"EasyAntiCheat");
    CHECK(found);
    found = false;
    for (const wchar_t* name : kAntiCheatModules) found = found || !_wcsicmp(name, L"EasyAntiCheat_x64.dll");
    CHECK(found);
}
}

int main()
{
    TestMatrices();
    TestConversions();
    TestDecimate();
    TestCandidates();
    if (gFailures) { std::printf("census policy: %d failed\n", gFailures); return 1; }
    std::printf("census policy: all passed\n");
    return 0;
}
