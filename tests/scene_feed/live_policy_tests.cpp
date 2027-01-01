// SceneFeed live: the decisions that need no graphics API (source/native/scene_feed/live_policy.h).
// Built /W4 /WX, C++20, with source/native on the include path; no D3D. Exit code 0 when everything passed.
#include "scene_feed/live_policy.h"
#include "scene_feed/engine_motion.h"
#include "scene_feed/creation_policy.h"
#include "scene_feed/dunia_policy.h"
#include "scene_feed/respawn_policy.h"
#include "scene_feed/dynamic_size.h"
#include "scene_feed/game_clock.h"
#include "scene_feed/fullscreen_policy.h"
#include "scene_feed/fromsoft_policy.h"
#include "overlay_graphics_api.h"
#include <algorithm>
#include "scene_feed/camera_matrix.h"
#include <cmath>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

using namespace scene_feed::live_policy;

namespace
{
int gFailures = 0;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); ++gFailures; } } while (false)

bool Close(double a, double b, double tolerance = 1e-3) { return std::fabs(a - b) <= tolerance; }
bool Same(const char* a, const char* b) { return std::strcmp(a, b) == 0; }

// dx12helper.1: whose D3D11 swapchains are the game's, by the APIs seen and which came first (overlay_graphics_api.h).
void TestPresentsD3D11()
{
    using namespace single_overlay::graphics_api;
    CHECK(PresentsD3D11(0, 0));                                     // nothing seen yet
    CHECK(PresentsD3D11(kD3D11, kD3D11));
    CHECK(PresentsD3D11(kD3D11 | kD3D12, kD3D11));                  // an upscaler's D3D12 device (Metro Last Light Redux)
    CHECK(!PresentsD3D11(kD3D11 | kD3D12, kD3D12));                 // the D3D12 device came first
    CHECK(!PresentsD3D11(kD3D12, kD3D12));
    CHECK(!PresentsD3D11(kD3D11 | kD3D12 | kD3D12Chain, kD3D11));   // it presents in D3D12
    CHECK(!PresentsD3D11(kD3D12 | kD3D12Chain, kD3D12 | kD3D12Chain));
    CHECK(!PresentsD3D11(kD3D11 | kVulkan, kD3D11));
    CHECK(!PresentsD3D11(kD3D11 | kD3D12Linked, kD3D12Linked));
    CHECK(!PresentsD3D11(kD3D11 | kVulkanLinked, kVulkanLinked));

    // The same through Note, in the game's order: the older, strict answer (OptiScaler's routes) goes at the D3D12 device.
    CHECK(D3D11Application() && D3D11Game() && !D3D12Helper());
    Note(kD3D11);
    CHECK(D3D11Application() && D3D11Game() && !D3D12Helper());
    Note(kD3D12);
    CHECK(!D3D11Application() && D3D11Game() && D3D12Helper() && First() == kD3D11);
    Note(kD3D12 | kD3D12Chain);
    CHECK(!D3D11Application() && !D3D11Game() && !D3D12Helper());
}

void TestSettings()
{
    CHECK(ParseGenerator(nullptr) == Generator::eAuto);
    CHECK(ParseGenerator(L"") == Generator::eAuto);
    CHECK(ParseGenerator(L"auto") == Generator::eAuto);
    CHECK(ParseGenerator(L"fsr") == Generator::eAuto);
    CHECK(ParseGenerator(L"dlssg") == Generator::eDlssg);
    CHECK(ParseGenerator(L"DLSS-G") == Generator::eDlssg);
    CHECK(ParseGenerator(L"Dlss") == Generator::eDlssg);
    CHECK(ParseGenerator(L"xemfg") == Generator::eXemfg);
    CHECK(ParseGenerator(L"XeFG") == Generator::eXemfg);
    CHECK(ParseGenerator(L"xess") == Generator::eXemfg);

    CHECK(ParseMotion(nullptr) == MotionMode::eAuto);
    CHECK(ParseMotion(L"auto") == MotionMode::eAuto);
    CHECK(ParseMotion(L"velocity") == MotionMode::eAuto);
    CHECK(ParseMotion(L"zero") == MotionMode::eZero);
    CHECK(ParseMotion(L"ZERO") == MotionMode::eZero);
    CHECK(ParseMotion(L"Proven") == MotionMode::eProven);

    CHECK(ParseDepth(nullptr) == DepthMode::eScene);
    CHECK(ParseDepth(L"scene") == DepthMode::eScene);
    CHECK(ParseDepth(L"") == DepthMode::eScene);
    CHECK(ParseDepth(L"blank") == DepthMode::eBlank);
    CHECK(ParseDepth(L"BLANK") == DepthMode::eBlank);

    CHECK(ParseFlip(nullptr) == Flip::eAuto && ParseFlip(L"") == Flip::eAuto && ParseFlip(L"auto") == Flip::eAuto);
    CHECK(ParseFlip(L"on") == Flip::eOn && ParseFlip(L"1") == Flip::eOn && ParseFlip(L"Flipped") == Flip::eOn);
    CHECK(ParseFlip(L"off") == Flip::eOff && ParseFlip(L"0") == Flip::eOff && ParseFlip(L"UPRIGHT") == Flip::eOff);
    CHECK(Same(FlipName(Flip::eAuto), "auto") && Same(FlipName(Flip::eOn), "on") && Same(FlipName(Flip::eOff), "off"));

    const Settings defaults;
    CHECK(defaults.flip == Flip::eAuto);
    CHECK(defaults.enabled && defaults.generator == Generator::eAuto && defaults.motion == MotionMode::eAuto);
    CHECK(defaults.depth == DepthMode::eScene && defaults.bridgeD3D11 && defaults.takeD3D12 && !defaults.force && defaults.trace);
}

SeatChoice Choose(Generator wanted, bool dlssgReady, bool xemfgReady)
{
    SeatInputs in;
    in.wanted = wanted;
    in.dlssgReady = dlssgReady;
    in.xemfgReady = xemfgReady;
    return ChooseSeat(in);
}

void TestSeats()
{
    // The six reasons.
    SeatChoice choice = Choose(Generator::eAuto, true, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "dlssg"));
    choice = Choose(Generator::eDlssg, true, false);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "dlssg"));
    choice = Choose(Generator::eXemfg, true, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "xemfg"));
    choice = Choose(Generator::eXemfg, false, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "xemfg"));
    choice = Choose(Generator::eDlssg, false, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "dlssg_unavailable"));
    choice = Choose(Generator::eAuto, false, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "dlssg_unavailable_auto"));
    choice = Choose(Generator::eXemfg, true, false);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "xemfg_unavailable"));
    for (const Generator wanted : {Generator::eAuto, Generator::eDlssg, Generator::eXemfg})
    {
        choice = Choose(wanted, false, false);
        CHECK(choice.seat == Seat::eNone && Same(choice.why, "no_generator"));
    }
    const SeatChoice none;
    CHECK(none.seat == Seat::eNone && Same(none.why, ""));

    CHECK(Same(SeatName(Seat::eNone), "none"));
    CHECK(Same(SeatName(Seat::eXemfg), "xemfg"));
    CHECK(Same(SeatName(Seat::eDlssg), "dlssg"));
}

SeatChoice ChooseBehind(Generator wanted, bool dlssgReady, bool xemfgReady, bool behind)
{
    SeatInputs in;
    in.wanted = wanted;
    in.dlssgReady = dlssgReady;
    in.xemfgReady = xemfgReady;
    in.xemfgBehindDlssg = behind;
    return ChooseSeat(in);
}

// xemfgseat.1: XeMFG behind the DLSS-G seat's Streamline.
void TestSeatsBehindStreamline()
{
    CHECK(!SeatInputs{}.xemfgBehindDlssg);
    // The switch on and XeFG prepared behind the private Streamline: the DLSS-G seat, with XeFG as its generator.
    SeatChoice choice = ChooseBehind(Generator::eXemfg, true, true, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "xemfg_behind_streamline"));
    // XeFG's route needs the private Streamline: without it, the XeMFG host's own chain as before.
    choice = ChooseBehind(Generator::eXemfg, false, true, true);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "xemfg"));
    // Prepared or not, the route is only for XeMFG wanted: DLSS-G asked for (or auto with the switch off) stays DLSS-G.
    choice = ChooseBehind(Generator::eAuto, true, true, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "dlssg"));
    choice = ChooseBehind(Generator::eDlssg, true, false, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "dlssg"));
    // Not prepared (a refused provider, an unknown GPU family): the takeover, as before xemfgseat.1.
    choice = ChooseBehind(Generator::eXemfg, true, true, false);
    CHECK(choice.seat == Seat::eXemfg && Same(choice.why, "xemfg"));
    choice = ChooseBehind(Generator::eXemfg, true, false, false);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "xemfg_unavailable"));
    // Behind Streamline the generator is XeFG's provider, which loads the pair itself.
    choice = ChooseBehind(Generator::eXemfg, true, false, true);
    CHECK(choice.seat == Seat::eDlssg && Same(choice.why, "xemfg_behind_streamline"));
    choice = ChooseBehind(Generator::eXemfg, false, false, true);
    CHECK(choice.seat == Seat::eNone && Same(choice.why, "no_generator"));
}

// xemfgseat.1: exclusive fullscreen emulated for the XeMFG host's chain (scene_feed/fullscreen_policy.h).
void TestFullscreenEmulation()
{
    namespace fp = scene_feed::fullscreen_policy;
    CHECK(Settings{}.emulateFullscreen);
    // Only a SceneFeed chain on the XeMFG seat that the XeMFG host made, and only with the setting.
    CHECK(fp::Emulate(true, true, true));
    CHECK(!fp::Emulate(false, true, true));
    CHECK(!fp::Emulate(true, false, true));
    CHECK(!fp::Emulate(true, true, false));
    // fromsoftres.6: and one on the DLSS-G seat in a game on FromSoftware's engine, with the same setting.
    CHECK(fp::EmulateSeat(true, true) && !fp::EmulateSeat(false, true) && !fp::EmulateSeat(true, false));

    // A chain asked for in fullscreen is created windowed and starts in emulated fullscreen.
    fp::Creation creation = fp::AtCreation(true, false);
    CHECK(creation.windowed && creation.startFullscreen);
    creation = fp::AtCreation(true, true);
    CHECK(creation.windowed && !creation.startFullscreen);
    creation = fp::AtCreation(false, false);
    CHECK(!creation.windowed && !creation.startFullscreen);
    creation = fp::AtCreation(false, true);
    CHECK(creation.windowed && !creation.startFullscreen);

    // WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPSIBLINGS with WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_APPWINDOW.
    constexpr uint32_t kOverlappedWindow = 0x00CF0000u, kVisible = 0x10000000u, kClipSiblings = 0x04000000u;
    constexpr uint32_t kExAppWindow = 0x00040000u;
    const fp::Style windowed{kOverlappedWindow | kVisible | kClipSiblings, fp::kExWindowEdge | fp::kExClientEdge | kExAppWindow};
    const fp::Style borderless = fp::Borderless(windowed);
    CHECK(borderless.style == (fp::kPopup | kVisible | kClipSiblings));
    CHECK(borderless.exStyle == kExAppWindow);
    CHECK(fp::Borderless(borderless) == borderless);   // already borderless: unchanged
    // Maximized or minimized windows come out as plain popups.
    CHECK(fp::Borderless({kOverlappedWindow | kVisible | fp::kMaximize, 0}).style == (fp::kPopup | kVisible));
    CHECK(fp::Borderless({fp::kPopup | kVisible | fp::kMinimize, 0}).style == (fp::kPopup | kVisible));
    CHECK(fp::Placeable(windowed.style) && fp::Placeable(borderless.style));
    CHECK(!fp::Placeable(fp::kChild | kVisible));

    // A 4K display at the desktop's origin, and one to its left.
    const fp::Rect display{0, 0, 3840, 2160};
    const fp::Rect left{-2560, 0, 0, 1440};
    fp::Placement placement = fp::Place(borderless, display, display);
    CHECK(!placement.restyle && !placement.move);   // Elden Ring's popup at the display's size: nothing to change
    placement = fp::Place(windowed, {100, 100, 1380, 820}, display);
    CHECK(placement.restyle && placement.move);
    placement = fp::Place(borderless, {0, 0, 3840, 2159}, display);
    CHECK(!placement.restyle && placement.move);
    placement = fp::Place(windowed, display, display);
    CHECK(placement.restyle && !placement.move);
    placement = fp::Place(borderless, display, left);
    CHECK(!placement.restyle && placement.move);

    // What the game is told.
    CHECK(!fp::ReportedWindowed(true, true, true));    // emulated fullscreen on a windowed chain: fullscreen
    CHECK(fp::ReportedWindowed(true, false, true));    // emulated, windowed: windowed
    CHECK(fp::ReportedWindowed(true, false, false));   // emulated, windowed, whatever the chain says
    CHECK(fp::ReportedWindowed(false, true, true));    // not emulated: the chain's own
    CHECK(!fp::ReportedWindowed(false, false, false));

    // Tearing: with the emulation, where the system supports it, for a window that is not a child.
    CHECK(fp::Tearing(true, true, kOverlappedWindow | kVisible));
    CHECK(fp::Tearing(true, true, fp::kPopup | kVisible));
    CHECK(!fp::Tearing(false, true, fp::kPopup | kVisible));
    CHECK(!fp::Tearing(true, false, fp::kPopup | kVisible));
    CHECK(!fp::Tearing(true, true, fp::kChild | kVisible));
    // Elden Ring's chain: ALLOW_MODE_SWITCH | FRAME_LATENCY_WAITABLE_OBJECT (0x42), and every resize after.
    CHECK(fp::ChainFlags(true, 0x42u) == 0x842u);
    CHECK(fp::ChainFlags(true, 0x842u) == 0x842u);
    CHECK(fp::ChainFlags(true, 0u) == fp::kChainAllowTearing);
    CHECK(fp::ChainFlags(false, 0x42u) == 0x42u);
    // Presents tear at interval 0 only (the menu's V-Sync Off, or the game's own), never a test Present.
    CHECK(fp::PresentFlags(true, 0, 0) == fp::kPresentAllowTearing);
    CHECK(fp::PresentFlags(true, 0, fp::kPresentAllowTearing) == fp::kPresentAllowTearing);
    CHECK(fp::PresentFlags(true, 1, 0) == 0u);
    CHECK(fp::PresentFlags(true, 0, fp::kPresentTest) == fp::kPresentTest);
    CHECK(fp::PresentFlags(false, 0, 0) == 0u);
}

void TestFormats()
{
    struct Family
    {
        DXGI_FORMAT format, copy, read;
    };
    static constexpr Family kFamilies[] = {
        {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT},
        {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT},
        {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},
        {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},
        {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},
        {DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS},
        {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS},
        {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS},
        {DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM},
        {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM},
    };
    for (const Family& family : kFamilies)
    {
        CHECK(DepthFormat(family.format));
        CHECK(DepthCopyFormat(family.format) == family.copy);
        CHECK(DepthReadFormat(family.format) == family.read);
        // A copy's own format is a depth format of the same family again.
        CHECK(DepthFormat(family.copy) && DepthCopyFormat(family.copy) == family.copy && DepthReadFormat(family.copy) == family.read);
    }
    // Colour formats, the stencil planes and the plain one-channel formats are no depth targets.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_FLOAT,
             DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT,
             DXGI_FORMAT_X24_TYPELESS_G8_UINT, DXGI_FORMAT_R32G32_FLOAT})
    {
        CHECK(!DepthFormat(format));
        CHECK(DepthCopyFormat(format) == DXGI_FORMAT_UNKNOWN);
        CHECK(DepthReadFormat(format) == DXGI_FORMAT_UNKNOWN);
    }

    CHECK(VelocityRank(DXGI_FORMAT_R16G16_FLOAT) == 6u);
    CHECK(VelocityRank(DXGI_FORMAT_R16G16_UNORM) == 6u);
    CHECK(VelocityRank(DXGI_FORMAT_R16G16_SNORM) == 5u);
    CHECK(VelocityRank(DXGI_FORMAT_R32G32_FLOAT) == 4u);
    CHECK(VelocityRank(DXGI_FORMAT_R16G16B16A16_UNORM) == 3u);
    CHECK(VelocityRank(DXGI_FORMAT_R16G16B16A16_SNORM) == 3u && !UnormVelocity(DXGI_FORMAT_R16G16B16A16_SNORM));
    CHECK(VelocityRank(DXGI_FORMAT_R8G8_UNORM) == 2u);
    CHECK(VelocityRank(DXGI_FORMAT_R8G8_SNORM) == 2u);
    // Scene colour, integer and typeless formats are no candidates.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
             DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_UINT,
             DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_D32_FLOAT})
        CHECK(VelocityRank(format) == 0u);

    CHECK(UnormVelocity(DXGI_FORMAT_R16G16_UNORM));
    CHECK(UnormVelocity(DXGI_FORMAT_R16G16B16A16_UNORM));
    CHECK(UnormVelocity(DXGI_FORMAT_R8G8_UNORM));
    CHECK(!UnormVelocity(DXGI_FORMAT_R16G16_FLOAT));
    CHECK(!UnormVelocity(DXGI_FORMAT_R16G16_SNORM));
    CHECK(!UnormVelocity(DXGI_FORMAT_R8G8_SNORM));
    CHECK(!UnormVelocity(DXGI_FORMAT_R32G32_FLOAT));
    CHECK(!UnormVelocity(DXGI_FORMAT_R8G8B8A8_UNORM));
}

void TestSceneSized()
{
    CHECK(SceneSized(1920, 1080, 1920, 1080));
    CHECK(SceneSized(1280, 720, 1920, 1080));      // a render scale below the output
    CHECK(SceneSized(2560, 1440, 1920, 1080));     // supersampling
    // A quarter to twice the output's width, both ends included.
    CHECK(SceneSized(960, 540, 3840, 2160));
    CHECK(!SceneSized(952, 536, 3840, 2160));
    CHECK(SceneSized(3840, 2160, 1920, 1080));
    CHECK(!SceneSized(3856, 2168, 1920, 1080));
    // The output's shape within 3 %: 16:9 is 1.7778, so 1.83 passes and 1.84 does not; nor do 1.72 and below.
    CHECK(SceneSized(1830, 1000, 1920, 1080));
    CHECK(!SceneSized(1840, 1000, 1920, 1080));
    CHECK(SceneSized(1730, 1000, 1920, 1080));
    CHECK(!SceneSized(1720, 1000, 1920, 1080));
    // Shadow maps, cube faces, atlases, another monitor's shape.
    CHECK(!SceneSized(2048, 2048, 1920, 1080));
    CHECK(!SceneSized(1024, 1024, 1920, 1080));
    CHECK(!SceneSized(4096, 1024, 1920, 1080));
    CHECK(!SceneSized(1920, 1200, 1920, 1080));
    CHECK(!SceneSized(1920, 1080, 2560, 1080));
    CHECK(SceneSized(2560, 1080, 3440, 1440));
    // Nothing without a size.
    CHECK(!SceneSized(0, 1080, 1920, 1080));
    CHECK(!SceneSized(1920, 0, 1920, 1080));
    CHECK(!SceneSized(1920, 1080, 0, 1080));
    CHECK(!SceneSized(1920, 1080, 1920, 0));
}

void TestDepthPicker()
{
    constexpr uint64_t kA = 0x1000, kB = 0x2000, kC = 0x3000;
    DepthPicker picker;
    CHECK(picker.Main() == 0u && picker.Switches() == 0u);
    CHECK(picker.Update(nullptr, 0) == 0u);

    // A menu: nothing draws enough to be a scene.
    const DepthUse menu[] = {{kA, kMinSceneDraws - 1}, {kB, 3}};
    CHECK(picker.Update(menu, 2) == 0u);
    CHECK(picker.Switches() == 0u);

    // The busiest target is the scene's at once.
    const DepthUse scene[] = {{kB, 20}, {kA, 300}, {kC, 40}};
    CHECK(picker.Update(scene, 3) == kA);
    CHECK(picker.Main() == kA && picker.Switches() == 1u);
    // It stays through a menu while it is still drawn to.
    CHECK(picker.Update(menu, 2) == kA);

    // Another target has to be the busiest kDepthSwitchFrames frames in a row.
    const DepthUse challenged[] = {{kA, 100}, {kB, 500}};
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(challenged, 2) == kA);
    CHECK(picker.Update(scene, 3) == kA);          // one frame of the old order: the count starts again
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(challenged, 2) == kA);
    CHECK(picker.Update(challenged, 2) == kB);
    CHECK(picker.Main() == kB && picker.Switches() == 2u);

    // A different challenger starts a count of its own.
    const DepthUse other[] = {{kB, 100}, {kC, 500}};
    const DepthUse another[] = {{kB, 100}, {kA, 500}};
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(other, 2) == kB);
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(another, 2) == kB);
    CHECK(picker.Update(another, 2) == kA);
    CHECK(picker.Switches() == 3u);

    // The scene's target going unused lets the busiest take over after kDepthVanishFrames frames.
    const DepthUse moved[] = {{kC, 200}};
    for (uint32_t frame = 1; frame < kDepthVanishFrames; ++frame)
        CHECK(picker.Update(moved, 1) == kA);
    CHECK(picker.Update(moved, 1) == kC);
    CHECK(picker.Switches() == 4u);

    // Unused with nothing to replace it (a loading screen): it stays, and the next scene's target takes over at once.
    for (int frame = 0; frame < 10; ++frame)
        CHECK(picker.Update(nullptr, 0) == kC);
    const DepthUse fresh[] = {{kA, 300}};
    CHECK(picker.Update(fresh, 1) == kA);
    CHECK(picker.Switches() == 5u);

    // globalfix.1: the scene left its target for another and a few things are still drawn into the old one (State of
    // Decay 2): under kDepthDesertedDraws and half the busiest's counts as unused, so the busiest takes over after
    // kDepthVanishFrames. A target still drawing a scene's share waits the full kDepthSwitchFrames (above).
    {
        DepthPicker left;
        const DepthUse before[] = {{kA, 300}, {kB, 20}};
        CHECK(left.Update(before, 2) == kA);
        const DepthUse after[] = {{kA, kDepthDesertedDraws - 11}, {kB, 33}};
        for (uint32_t frame = 1; frame < kDepthVanishFrames; ++frame)
            CHECK(left.Update(after, 2) == kA);
        CHECK(left.Update(after, 2) == kB);
        CHECK(left.Switches() == 2u);
        // And back the same way when the game moves its scene again.
        const DepthUse back[] = {{kA, 31}, {kB, 4}};
        for (uint32_t frame = 1; frame < kDepthVanishFrames; ++frame)
            CHECK(left.Update(back, 2) == kB);
        CHECK(left.Update(back, 2) == kA);
        // Not deserted: kDepthDesertedDraws or more, or at least half the busiest's.
        const DepthUse busy[] = {{kA, kDepthDesertedDraws}, {kB, 500}};
        const DepthUse half[] = {{kA, 20}, {kB, 40}};
        for (uint32_t frame = 0; frame < 2 * kDepthVanishFrames; ++frame) {
            CHECK(left.Update(frame % 2 ? busy : half, 2) == kA);
        }
        // A frame where no target draws a scene's worth does not count either way.
        DepthPicker quiet;
        CHECK(quiet.Update(before, 2) == kA);
        const DepthUse dim[] = {{kA, 2}, {kB, kMinSceneDraws - 1}};
        for (uint32_t frame = 0; frame < 2 * kDepthVanishFrames; ++frame)
            CHECK(quiet.Update(dim, 2) == kA);
    }

    // temporaldepth.1: Far Cry 5 at 2560x1440 of 3840x2160, 26 Dec: the scene's depth, another of its size with a dozen draws,
    // and one of the size the scene had before. The graph named one of the others.
    {
        const DepthUse seen[] = {{kC, 25, 1280, 720}, {kA, 192, 2560, 1440}, {kB, kMinSceneDraws, 2560, 1440}};
        for (const uint64_t named : {kB, kC})
        {
            DepthPicker led, sized;
            CHECK(led.Update(seen, 3) == kA && sized.Update(seen, 3) == kA);
            CHECK(led.Update(seen, 3, named) == named);      // what cost DLSS its depth
            DepthUse uses[3] = {seen[0], seen[1], seen[2]};
            uint64_t preferred = named;
            CHECK(KeepSceneSized(uses, 3, 2560, 1440, preferred) == 2u && !preferred && uses[0].key == kA && uses[1].key == kB);
            CHECK(sized.Update(uses, 2, preferred) == kA);
            // Had it been led there, it is back as soon as the other counts as left.
            for (uint32_t frame = 1; frame < kDepthVanishFrames; ++frame) CHECK(led.Update(uses, 2) == named);
            CHECK(led.Update(uses, 2) == kA);
        }
        // No depth of that size draws a scene: everything stays as it was.
        DepthUse uses[3] = {seen[0], seen[1], seen[2]};
        uint64_t preferred = kB;
        CHECK(KeepSceneSized(uses, 3, 1920, 1080, preferred) == 3u && preferred == kB && uses[0].key == kC && uses[2].key == kB);
        uses[1].draws = uses[2].draws = kMinSceneDraws - 1;
        CHECK(KeepSceneSized(uses, 3, 2560, 1440, preferred) == 3u && preferred == kB);
        CHECK(KeepSceneSized(nullptr, 0, 2560, 1440, preferred) == 0u && preferred == kB);
    }

    // A destroyed texture is forgotten: the next frame's busiest is taken without a wait.
    picker.Forget(kA);
    CHECK(picker.Main() == 0u);
    CHECK(picker.Update(challenged, 2) == kB);
    CHECK(picker.Switches() == 6u);
    // Forgetting the challenger drops its count.
    for (uint32_t frame = 1; frame < kDepthSwitchFrames; ++frame)
        CHECK(picker.Update(other, 2) == kB);
    picker.Forget(kC);
    CHECK(picker.Update(other, 2) == kB);
    CHECK(picker.Switches() == 6u);
    picker.Forget(0x9999);                         // unknown: nothing happens
    CHECK(picker.Main() == kB);
}

void TestDepthDirection()
{
    DepthDirection direction;
    CHECK(!direction.known && !direction.reversed);
    direction.Cleared(0.5f);                       // says nothing about near and far
    CHECK(!direction.known);
    direction.Cleared(0.0f);
    CHECK(direction.known && direction.reversed);
    direction.Cleared(0.25f);                      // keeps what is known
    CHECK(direction.known && direction.reversed);
    direction.Cleared(1.0f);
    CHECK(direction.known && !direction.reversed);
    direction.Cleared(-1.0f);
    CHECK(direction.known && direction.reversed);
    direction.Cleared(2.0f);
    CHECK(direction.known && !direction.reversed);
}

void TestSegmentCapture()
{
    SegmentCapture capture;
    CHECK(!capture.Captured() && capture.CapturedDraws() == 0u && capture.Threshold() == 0u && capture.Copies() == 0u);
    // A segment without draws is never copied, not even as the frame's last chance.
    CHECK(!capture.EndSegment());
    CHECK(!capture.EndSegment(true));

    // Greedy while nothing is learned: every segment that beats the frame's best so far.
    capture.Draw(5);
    CHECK(capture.Pending() == 5u);
    CHECK(capture.EndSegment());
    CHECK(capture.Pending() == 0u);
    capture.Draw(3);
    CHECK(!capture.EndSegment());                  // fewer than the copy already taken
    capture.Draw(19);
    capture.Draw();
    CHECK(capture.Pending() == 20u);
    CHECK(capture.EndSegment());
    capture.Draw(20);
    CHECK(!capture.EndSegment());                  // as many is not more
    capture.Draw(2);
    CHECK(!capture.EndSegment(true));              // the last chance is for a frame without a copy
    CHECK(capture.Captured() && capture.CapturedDraws() == 20u && capture.Copies() == 2u);
    capture.EndFrame();
    CHECK(!capture.Captured() && capture.Threshold() == 8u);     // 40 % of 20

    // Learned: one copy a frame in a steady scene.
    capture.Draw(5);
    CHECK(!capture.EndSegment());                  // under the threshold
    capture.Draw(3);
    CHECK(!capture.EndSegment());
    capture.Draw(20);
    CHECK(capture.EndSegment());
    capture.Draw(2);
    CHECK(!capture.EndSegment(true));
    CHECK(capture.Copies() == 3u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 8u);

    // A segment that reaches the threshold is copied, and a busier one later in the frame replaces it.
    capture.Draw(8);
    CHECK(capture.EndSegment());
    capture.Draw(30);
    CHECK(capture.EndSegment());
    CHECK(capture.CapturedDraws() == 30u && capture.Copies() == 5u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 12u);

    // The scene got lighter: nothing reaches the threshold, and the frame's last segment is taken as it is.
    capture.Draw(5);
    CHECK(!capture.EndSegment());
    capture.Draw(7);
    CHECK(capture.EndSegment(true));
    CHECK(capture.Captured() && capture.CapturedDraws() == 7u && capture.Copies() == 6u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 2u);              // 40 % of 7, rounded down

    // Frames without a copy halve what is expected; a copy in between starts that count again; after four such
    // frames in a row the next scene is learned greedily from nothing.
    capture.Draw(320);
    CHECK(capture.EndSegment());
    capture.EndFrame();
    CHECK(capture.Threshold() == 128u);
    capture.Draw(100);
    CHECK(!capture.EndSegment());
    capture.EndFrame();
    CHECK(capture.Threshold() == 64u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 32u);
    capture.Draw(40);
    CHECK(capture.EndSegment());
    capture.EndFrame();
    CHECK(capture.Threshold() == 16u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 8u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 4u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 2u);
    capture.EndFrame();
    CHECK(capture.Threshold() == 0u);
    capture.Draw();
    CHECK(capture.EndSegment());

    // EndFrame drops draws of a segment that never ended; Reset forgets what was learned and keeps the count of copies.
    capture.EndFrame();
    capture.Draw(50);
    capture.EndFrame();
    CHECK(capture.Pending() == 0u);
    const uint64_t copies = capture.Copies();
    capture.Draw(9);
    capture.Reset();
    CHECK(capture.Pending() == 0u && capture.Threshold() == 0u && !capture.Captured() && capture.Copies() == copies);

    // A minimum number of draws holds even for the last chance; a minimum of 0 means 1.
    SegmentCapture strict(3);
    strict.Draw(2);
    CHECK(!strict.EndSegment(true));
    CHECK(strict.Largest() == 2 && !strict.Captured());
    strict.Draw(3);
    CHECK(strict.EndSegment(true));
    CHECK(strict.Largest() == 3);
    strict.EndFrame();
    CHECK(!strict.Largest());
    SegmentCapture lenient(0);
    CHECK(!lenient.EndSegment(true));
    SegmentCapture alternating(kMinSceneDraws);
    for (unsigned i = 0; i < 30; ++i) {
        const unsigned draws = i % 2 ? 48u : 640u;
        alternating.Draw(draws);
        CHECK(alternating.EndSegment() == (i != 1));
        CHECK(alternating.CapturedDraws() == (i != 1 ? draws : 0u));
        alternating.EndFrame();
    }
    for (unsigned i = 0; i < 10; ++i) {
        alternating.Draw(640);
        CHECK(alternating.EndSegment());
        alternating.EndFrame();
    }
    CHECK(alternating.Threshold() == 256);
    alternating.Reset();
    alternating.Draw(kMinSceneDraws-1);
    CHECK(!alternating.EndSegment(true) && !alternating.Threshold());
    lenient.Draw();
    CHECK(lenient.EndSegment());
}

bool SameHypothesis(const Hypothesis& a, const Hypothesis& b)
{
    return a.bias == b.bias && a.units == b.units && a.signX == b.signX && a.signY == b.signY && a.flipped == b.flipped;
}

void TestHypotheses()
{
    static_assert(kMaxHypotheses == 32);
    Hypothesis list[kMaxHypotheses];

    // Float and signed formats: four units, four sign pairs; then the same sixteen with the rows mirrored.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R8G8_SNORM})
    {
        CHECK(BuildHypotheses(format, list) == 32u);
        for (uint32_t index = 0; index < 32; ++index)
        {
            const uint32_t place = index % 16;
            CHECK(list[index].bias == Bias::eNone);
            CHECK(list[index].units == (place < 4 ? Units::eUv : place < 8 ? Units::eNdc : place < 12 ? Units::ePixels : Units::eHeight));
            CHECK(list[index].flipped == (index >= 16));
            CHECK(list[index].signX == list[place].signX && list[index].signY == list[place].signY);
            for (uint32_t earlier = 0; earlier < index; ++earlier)
                CHECK(!SameHypothesis(list[earlier], list[index]));
        }
    }

    // The readings that take the texture the other way up, with the same units and X sign: one for each Y sign.
    uint32_t partners[2]{99, 99};
    CHECK(FlipPartners(list, 32, 3, partners) == 2u && partners[0] == 17u && partners[1] == 19u);    // of plain/uv/x-/y+
    CHECK(FlipPartners(list, 32, 19, partners) == 2u && partners[0] == 1u && partners[1] == 3u);     // and back
    CHECK(FlipPartners(list, 32, 8, partners) == 2u && partners[0] == 24u && partners[1] == 26u);    // of plain/pixels/x+/y+
    CHECK(FlipPartners(list, 16, 3, partners) == 0u);     // a set without mirrored readings
    CHECK(FlipPartners(list, 32, 32, partners) == 0u);
    CHECK(FlipPartners(nullptr, 32, 3, partners) == 0u);
    // heightunits.1: NDC and heights stand beside each other, sign by sign; the others beside none.
    CHECK(UnitCousin(list, 32, 5) == 13u && UnitCousin(list, 32, 13) == 5u && UnitCousin(list, 32, 23) == 31u);
    CHECK(UnitCousin(list, 32, 1) == UINT32_MAX && UnitCousin(list, 32, 9) == UINT32_MAX && UnitCousin(list, 12, 5) == UINT32_MAX);
    CHECK(UnitCousin(nullptr, 32, 5) == UINT32_MAX && UnitCousin(list, 32, 32) == UINT32_MAX);
    CHECK(list[0].signX == 1 && list[0].signY == 1);
    CHECK(list[1].signX == -1 && list[1].signY == -1);
    CHECK(list[2].signX == 1 && list[2].signY == -1);
    CHECK(list[3].signX == -1 && list[3].signY == 1);
    CHECK(list[7].signX == -1 && list[7].signY == 1);

    // Unsigned formats: Unreal Engine 4's encoding first, then 5's, then the centred reading in two units.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R8G8_UNORM})
    {
        CHECK(BuildHypotheses(format, list) == 32u);
        for (uint32_t index = 0; index < 32; ++index)
        {
            const uint32_t place = index % 16;
            CHECK(list[index].bias == (place < 4 ? Bias::eUnreal : place < 8 ? Bias::eUnreal5 : Bias::eHalf));
            CHECK(list[index].units == (place < 12 ? Units::eNdc : Units::ePixels));
            CHECK(list[index].flipped == (index >= 16));
            for (uint32_t earlier = 0; earlier < index; ++earlier)
                CHECK(!SameHypothesis(list[earlier], list[index]));
        }
    }

    // dunia.1: in a Dunia game its own encoding stands first, in uv, in the place of Unreal Engine 5's.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R8G8_UNORM})
    {
        CHECK(BuildHypotheses(format, list, Bias::eDunia) == 32u);
        for (uint32_t index = 0; index < 32; ++index)
        {
            const uint32_t place = index % 16;
            CHECK(list[index].bias == (place < 4 ? Bias::eDunia : place < 8 ? Bias::eUnreal : Bias::eHalf));
            CHECK(list[index].units == (place < 4 ? Units::eUv : place < 12 ? Units::eNdc : Units::ePixels));
            CHECK(list[index].flipped == (index >= 16));
        }
        uint32_t turned[kMaxHypotheses]{};
        CHECK(MirrorMap(list, 32, turned) && turned[0] == 18u && turned[18] == 0u);
    }
    CHECK(BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, list, Bias::eDunia) == 32u && list[0].bias == Bias::eNone);

    // respawn.1: in a game of Respawn's engine its own encoding stands first, in uv, in the place of heights.
    CHECK(BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, list, Bias::eRespawn) == 32u);
    for (uint32_t index = 0; index < 32; ++index)
    {
        const uint32_t place = index % 16;
        CHECK(list[index].bias == (place < 4 ? Bias::eRespawn : Bias::eNone));
        CHECK(list[index].units == (place < 8 ? Units::eUv : place < 12 ? Units::eNdc : Units::ePixels));
        CHECK(list[index].flipped == (index >= 16));
        CHECK(UnitCousin(list, 32, index) == UINT32_MAX);
    }
    CHECK(BuildHypotheses(DXGI_FORMAT_R16G16_UNORM, list, Bias::eRespawn) == 32u && list[0].bias == Bias::eUnreal);

    // gameprofile.1: no two readings of a set say the same of every value. With one in it twice, none is ever clearly the
    // best (Dominant): the centred reading in uv stood beside Unreal Engine 4's until V1.8.1.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UNORM})
    {
        const uint32_t count = BuildHypotheses(format, list);
        for (uint32_t a = 0; a < count; ++a)
            for (uint32_t b = a + 1; b < count; ++b)
            {
                const Decode one = DecodeOf(list[a], 1920, 1080), other = DecodeOf(list[b], 1920, 1080);
                bool apart = one.flipped != other.flipped;
                for (const float stored : {0.45f, 0.48f, 0.53f, 0.6f})
                {
                    float ax = 0.0f, ay = 0.0f, bx = 0.0f, by = 0.0f;
                    DecodeValue(one, stored, stored, ax, ay);
                    DecodeValue(other, stored, stored, bx, by);
                    apart = apart || std::fabs(ax - bx) > 0.02f * std::fabs(ax) || std::fabs(ay - by) > 0.02f * std::fabs(ay);
                }
                CHECK(apart);
            }
    }

    // No candidate, no hypotheses.
    CHECK(BuildHypotheses(DXGI_FORMAT_R16G16B16A16_FLOAT, list) == 0u);
    CHECK(BuildHypotheses(DXGI_FORMAT_R8G8B8A8_UNORM, list) == 0u);
    CHECK(BuildHypotheses(DXGI_FORMAT_UNKNOWN, list) == 0u);

    char text[32]{};
    DescribeHypothesis(Hypothesis{Bias::eNone, Units::eUv, 1, 1}, text, sizeof(text));
    CHECK(Same(text, "plain/uv/x+/y+"));
    DescribeHypothesis(Hypothesis{Bias::eUnreal, Units::eNdc, -1, 1}, text, sizeof(text));
    CHECK(Same(text, "unreal/ndc/x-/y+"));
    DescribeHypothesis(Hypothesis{Bias::eHalf, Units::ePixels, 1, -1}, text, sizeof(text));
    CHECK(Same(text, "half/pixels/x+/y-"));
    DescribeHypothesis(Hypothesis{Bias::eNone, Units::eUv, -1, 1, true}, text, sizeof(text));
    CHECK(Same(text, "plain/uv/x-/y+/flip"));
    DescribeHypothesis(Hypothesis{Bias::eUnreal, Units::ePixels, -1, -1, true}, text, sizeof(text));
    CHECK(Same(text, "unreal/pixels/x-/y-/flip"));
    static constexpr const char* kNames[] = {"plain/uv/x+/y+", "half/uv/x+/y+", "unreal/uv/x+/y+", "unreal5/uv/x+/y+", "dunia/uv/x+/y+"};
    for (uint32_t bias = 0; bias < std::size(kNames); ++bias)
    {
        DescribeHypothesis(Hypothesis{Bias(bias), Units::eUv, 1, 1}, text, sizeof(text));
        CHECK(Same(text, kNames[bias]));
    }
    DescribeHypothesis(Hypothesis{Bias::eUnreal5, Units::ePixels, -1, -1, true}, text, sizeof(text));
    CHECK(Same(text, "unreal5/pixels/x-/y-/flip"));    // the longest name: it fits the 32 characters the callers give it
    CHECK(DecodeOf(Hypothesis{Bias::eNone, Units::eUv, -1, 1, true}, 1920, 1080).flipped == 1u);
    CHECK(DecodeOf(Hypothesis{Bias::eNone, Units::eUv, -1, 1}, 1920, 1080).flipped == 0u);
    char cut[8]{};
    DescribeHypothesis(Hypothesis{Bias::eHalf, Units::ePixels, 1, -1}, cut, sizeof(cut));
    CHECK(Same(cut, "half/pi"));
}

void TestDecode()
{
    float x = 7.0f, y = 7.0f;

    // Float values in uv: 1 is the whole screen.
    Decode decode = DecodeOf(Hypothesis{Bias::eNone, Units::eUv, 1, 1}, 1920, 1080);
    CHECK(decode.biasX == 0.0f && decode.biasY == 0.0f && decode.scaleX == 1920.0f && decode.scaleY == 1080.0f && decode.marker == 0u);
    DecodeValue(decode, 0.01f, -0.02f, x, y);
    CHECK(Close(x, 19.2) && Close(y, -21.6));
    DecodeValue(decode, 0.0f, 0.5f, x, y);         // no marker: a stored x of 0 is a value like any other
    CHECK(x == 0.0f && y == 540.0f);
    // A sign per axis.
    decode = DecodeOf(Hypothesis{Bias::eNone, Units::eUv, -1, 1}, 1920, 1080);
    DecodeValue(decode, 0.01f, -0.02f, x, y);
    CHECK(Close(x, -19.2) && Close(y, -21.6));
    // ndc: 2 is the whole screen.
    decode = DecodeOf(Hypothesis{Bias::eNone, Units::eNdc, 1, -1}, 1920, 1080);
    CHECK(decode.scaleX == 960.0f && decode.scaleY == -540.0f && decode.marker == 0u);
    DecodeValue(decode, 2.0f, 2.0f, x, y);
    CHECK(x == 1920.0f && y == -1080.0f);
    // Pixels: the size plays no part.
    decode = DecodeOf(Hypothesis{Bias::eNone, Units::ePixels, -1, -1}, 1920, 1080);
    CHECK(decode.scaleX == -1.0f && decode.scaleY == -1.0f);
    DecodeValue(decode, 6.0f, -3.0f, x, y);
    CHECK(x == -6.0f && y == 3.0f);

    // Unsigned values centred on one half, spanning -1..1.
    decode = DecodeOf(Hypothesis{Bias::eHalf, Units::eUv, 1, 1}, 1920, 1080);
    CHECK(decode.biasX == 0.5f && decode.biasY == 0.5f && decode.scaleX == 3840.0f && decode.scaleY == 2160.0f && decode.marker == 0u);
    DecodeValue(decode, 0.5f, 0.5f, x, y);
    CHECK(x == 0.0f && y == 0.0f);
    DecodeValue(decode, 1.0f, 0.0f, x, y);
    CHECK(x == 1920.0f && y == -1080.0f);
    decode = DecodeOf(Hypothesis{Bias::eHalf, Units::eNdc, 1, 1}, 1920, 1080);
    DecodeValue(decode, 1.0f, 0.0f, x, y);
    CHECK(x == 960.0f && y == -540.0f);
    decode = DecodeOf(Hypothesis{Bias::eHalf, Units::ePixels, 1, 1}, 1920, 1080);
    DecodeValue(decode, 0.75f, 0.25f, x, y);
    CHECK(x == 0.5f && y == -0.5f);

    // Unreal Engine 4: stored = v * (0.499 * 0.5) + 32767/65535 with v in ndc, and a stored x of 0 is "no data".
    const float centre = 32767.0f / 65535.0f, slope = 0.499f * 0.5f;
    decode = DecodeOf(Hypothesis{Bias::eUnreal, Units::eNdc, 1, 1}, 1920, 1080);
    CHECK(decode.marker == 1u && decode.biasX == centre && decode.biasY == centre);
    DecodeValue(decode, 0.01f * slope + centre, -0.02f * slope + centre, x, y);
    CHECK(Close(x, 9.6, 0.01) && Close(y, -10.8, 0.01));
    DecodeValue(decode, centre, centre, x, y);
    CHECK(x == 0.0f && y == 0.0f);
    DecodeValue(decode, 0.0f, 0.8f, x, y);         // the marker
    CHECK(x == 0.0f && y == 0.0f);
    DecodeValue(decode, 0.8f, 0.0f, x, y);         // only x carries it
    CHECK(x != 0.0f && y != 0.0f);
    // The engine's own direction (this frame minus the last, y up) is the x-/y+ hypothesis of the list.
    decode = DecodeOf(Hypothesis{Bias::eUnreal, Units::eNdc, -1, 1}, 1920, 1080);
    DecodeValue(decode, 0.01f * slope + centre, 0.02f * slope + centre, x, y);
    CHECK(Close(x, -9.6, 0.01) && Close(y, 10.8, 0.01));
    // As 16-bit texels: one step either side of the centre is a few hundredths of a pixel at this size.
    DecodeValue(decode, 32768.0f / 65535.0f, 32766.0f / 65535.0f, x, y);
    CHECK(std::fabs(x) < 0.07f && std::fabs(y) < 0.04f && x < 0.0f && y < 0.0f);

    // Unreal Engine 5: the same packing around sign(v) * sqrt(2 * |v|).
    const auto stored5 = [&](float v) { return (v < 0.0f ? -1.0f : 1.0f) * std::sqrt(2.0f * std::fabs(v)) * slope + centre; };
    decode = DecodeOf(Hypothesis{Bias::eUnreal5, Units::eNdc, 1, 1}, 1920, 1080);
    CHECK(decode.marker == 1u && decode.curve == 1u && decode.biasX == centre && decode.biasY == centre);
    for (const float v : {0.0005f, 0.01f, 0.3f, 1.5f})
    {
        DecodeValue(decode, stored5(v), stored5(-2.0f * v), x, y);
        CHECK(Close(x / (960.0f * v), 1.0, 0.01) && Close(y / (-1080.0f * v), 1.0, 0.01));
    }
    DecodeValue(decode, centre, centre, x, y);
    CHECK(x == 0.0f && y == 0.0f);
    DecodeValue(decode, 0.0f, 0.8f, x, y);         // the marker
    CHECK(x == 0.0f && y == 0.0f);
    // The straight reading of the same texel: one pixel at this size comes out as 44.
    DecodeValue(DecodeOf(Hypothesis{Bias::eUnreal, Units::eNdc, 1, 1}, 1920, 1080), stored5(1.0f / 960.0f), centre, x, y);
    CHECK(x > 40.0f && x < 48.0f);
    CHECK(DecodeOf(Hypothesis{Bias::eUnreal, Units::eNdc, 1, 1}, 1920, 1080).curve == 0u);

    // Dunia, as Far Cry 5's compute shader stores it: v = the move in tenths of the screen, held within one; its fourth root
    // up to a fifth, 0.414075 |v| + 0.585925 from there on; halved and put round 127/255.
    const auto storedDunia = [](float v) {
        v = (std::max)(-1.0f, (std::min)(1.0f, v));
        const float size = std::fabs(v), packed = size <= 0.2f ? std::sqrt(std::sqrt(size)) : 0.414075f * size + 0.585925f;
        return std::round(((v < 0.0f ? -packed : packed) * 0.5f + 127.0f / 255.0f) * 65535.0f) / 65535.0f;
    };
    decode = DecodeOf(Hypothesis{Bias::eDunia, Units::eUv, 1, 1}, 3840, 2160);
    CHECK(decode.curve == 2u && decode.marker == 0u && decode.biasX == 127.0f / 255.0f);
    CHECK(Close(decode.scaleX, 384.0, 0.001) && Close(decode.scaleY, 216.0, 0.001));
    for (const float pixels : {0.25f, 1.0f, 3.0f, 10.0f, 60.0f, 76.0f, 80.0f, 200.0f, 380.0f})
    {
        DecodeValue(decode, storedDunia(pixels / 384.0f), storedDunia(-pixels / 384.0f), x, y);
        CHECK(Close(x / pixels, 1.0, 0.005) && Close(y / (-pixels * 0.5625f), 1.0, 0.005));
    }
    DecodeValue(decode, 127.0f / 255.0f, 127.0f / 255.0f, x, y);
    CHECK(x == 0.0f && y == 0.0f);
    // The two parts of the curve meet.
    CHECK(Close(DuniaMove(kDuniaSmall), DuniaMove(kDuniaSmall + 1e-5f), 0.0005) && DuniaMove(-0.2f) == -DuniaMove(0.2f));
    CHECK(DecodeOf(Hypothesis{Bias::eNone, Units::eUv, 1, 1}, 1920, 1080).curve == 0u);

    // respawn.1: 1024 the whole of the scene's part, from the frame before without its camera offset to where this frame drew the
    // point with its own. Titanfall 2 at 2560x1440 of 3840x2160: an offset of 0.3 to the right and 0.2 down as stored draws the
    // point that much to the left and above.
    {
        const Hypothesis reading{Bias::eRespawn, Units::eUv, -1, -1};
        const float offsetX = 0.3f / 2560.0f, offsetY = 0.2f / 1440.0f;
        const auto stored = [](float now, float before, float offset, float size) { return 1024.0f * ((now - before) / size - offset); };
        decode = DecodeOf(reading, 2560, 1440, offsetX, offsetY);
        CHECK(decode.curve == 0u && decode.marker == 0u && Close(decode.scaleX, -2.5, 1e-5) && Close(decode.scaleY, -1.40625, 1e-5));
        DecodeValue(decode, stored(500.0f, 500.0f, offsetX, 2560.0f), stored(700.0f, 700.0f, offsetY, 1440.0f), x, y);
        CHECK(Close(x, 0.0, 1e-3) && Close(y, 0.0, 1e-3));      // nothing moved
        DecodeValue(decode, stored(110.5f, 100.0f, offsetX, 2560.0f), stored(47.0f, 50.0f, offsetY, 1440.0f), x, y);
        CHECK(Close(x, -10.5, 1e-3) && Close(y, 3.0, 1e-3));    // to where it was
        decode = DecodeOf(reading, 2560, 1440);
        DecodeValue(decode, stored(500.0f, 500.0f, offsetX, 2560.0f), 0.0f, x, y);
        CHECK(Close(x, 0.3, 1e-3));                             // unknown, it stays in
        CHECK(DecodeOf(reading, 2560, 1440, std::numeric_limits<float>::quiet_NaN(), 0.0f).biasX == 0.0f);
        CHECK(DecodeOf(Hypothesis{Bias::eNone, Units::eUv, 1, 1}, 1920, 1080, offsetX, offsetY).biasX == 0.0f);
        char named[32]{};
        DescribeHypothesis(reading, named, sizeof(named));
        CHECK(Same(named, "respawn/uv/x-/y-"));
    }
}

// A pair over `samples` points: "nothing moved" costs `stillMean` luma steps a point, hypothesis `right` costs
// `rightRatio` of that and every other one `wrongRatio`.
AuditPair Pair(uint32_t samples, double stillMean, uint32_t right, double rightRatio, double wrongRatio = 1.1)
{
    AuditPair pair;
    pair.samples = samples;
    pair.still = static_cast<uint64_t>(stillMean * samples);
    for (uint32_t index = 0; index < kMaxHypotheses; ++index)
        pair.warped[index] = static_cast<uint64_t>(static_cast<double>(pair.still) * (index == right ? rightRatio : wrongRatio));
    return pair;
}

// movers.1: a pair of a texture `empty` of which holds nothing, with `movers` points where reading `reading` has a vector: a point
// costs `still` luma steps if nothing moved, `read` by that reading and `camera` by the camera's motion. Every reading costs
// what "nothing moved" does over the whole of it.
AuditPair MoverPair(double empty, uint32_t reading, uint32_t movers, double still, double read, double camera)
{
    AuditPair pair = Pair(2 * movers, still, reading, 1.0, 1.0);
    pair.noData = static_cast<uint32_t>(double(pair.samples) * empty / (1.0 - empty));
    pair.moverReading = reading;
    pair.movers = movers;
    pair.moverStill = static_cast<uint64_t>(still * movers);
    pair.moverRead = static_cast<uint64_t>(read * movers);
    pair.moverCamera = static_cast<uint64_t>(camera * movers);
    return pair;
}

void TestAuditMovers()
{
    // The figure the camera follows: it hardly moves on the screen, and the camera's motion throws it about.
    const AuditPair figure = MoverPair(0.95, 5, 1500, 6.0, 5.8, 14.0);
    const auto feed = [](Audit& audit, const AuditPair& pair, uint32_t times) {
        for (uint32_t i = 0; i < times; ++i) audit.Add(pair, false);
        return audit.State();
    };
    Audit audit;
    audit.Start(32);
    CHECK(audit.Measured() == UINT32_MAX);
    CHECK(feed(audit, figure, 4 * kMaxMoverPairs) == AuditState::eLearning || audit.State() == AuditState::eRejected);   // nothing expected of it
    audit.Start(32);
    audit.Hint(5);
    CHECK(audit.Measured() == 5u);
    CHECK(feed(audit, figure, kMinMoverPairs - 1) == AuditState::eLearning);
    CHECK(audit.Add(figure, false) == AuditState::eProven && audit.Best() == 5u && audit.ByMovers() && audit.FlipKnown());
    CHECK(audit.Measured() == 5u && audit.MoverRatio() > 0.40 && audit.MoverRatio() < 0.43);
    // Watched against the camera's motion: "nothing moved" costs as little as the reading and says nothing against it, nor does
    // a figure that stands in the world, or a camera at rest.
    CHECK(feed(audit, figure, 20 * kWatchWindowPairs) == AuditState::eProven && audit.Losses() == 0u && audit.WatchRatio() < 0.5);
    CHECK(feed(audit, MoverPair(0.95, 5, 1500, 9.0, 4.0, 3.9), 20 * kWatchWindowPairs) == AuditState::eProven && audit.ByMovers());
    const uint32_t windows = audit.Windows();
    CHECK(feed(audit, MoverPair(0.95, 5, 1500, 1.0, 1.0, 1.0), 20 * kWatchWindowPairs) == AuditState::eProven && audit.Windows() == windows);
    // Vectors that throw the figure about more than the camera does: dropped, and held for the next time.
    CHECK(feed(audit, MoverPair(0.95, 5, 1500, 4.0, 9.0, 6.0), 2 * kWatchWindowPairs) == AuditState::eLearning);
    CHECK(audit.Losses() == 1u && !audit.ByMovers() && audit.Held() && audit.Measured() == 5u);
    CHECK(feed(audit, figure, kMinMoverPairs) == AuditState::eProven && audit.ByMovers());

    // The texture comes to hold the scene: the picture tells the reading as after any proof, its way up included.
    CHECK(audit.Add(MoverPair(0.6, 5, 1500, 6.0, 5.8, 14.0), false) == AuditState::eProven && audit.ByMovers());   // neither yet
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.5)) == AuditState::eProven && !audit.ByMovers());
    CHECK(feed(audit, Pair(4000, 10.0, 5, 1.2, 1.0), 3 * kWatchWindowPairs) == AuditState::eLearning);

    // Not proven: the reading does no better than the camera; it throws the figure about where nothing moved; too few
    // points; a camera that told nothing; another reading measured; a texture that is not empty enough.
    for (const AuditPair& pair : {MoverPair(0.95, 5, 1500, 14.0, 13.0, 14.0), MoverPair(0.95, 5, 1500, 5.0, 8.0, 14.0),
             MoverPair(0.95, 5, kMinMovers - 1, 6.0, 5.8, 14.0), MoverPair(0.95, 5, 1500, 1.4, 0.2, 1.4), MoverPair(0.95, 6, 1500, 6.0, 5.8, 14.0),
             MoverPair(0.65, 5, 1500, 6.0, 5.8, 14.0)}) {
        audit.Start(32);
        audit.Hint(5);
        CHECK(feed(audit, pair, 2 * kMaxMoverPairs) != AuditState::eProven);
    }
    // Pairs that say otherwise are forgotten after kMaxMoverPairs, not held against the ones that come later.
    audit.Start(32);
    audit.Hint(5);
    feed(audit, MoverPair(0.95, 5, 1500, 14.0, 14.0, 14.0), kMaxMoverPairs);
    CHECK(audit.State() == AuditState::eLearning && feed(audit, figure, kMinMoverPairs) == AuditState::eProven);

    // Another size of the same texture: watched the same way from its first pair on.
    Audit carried;
    carried.Carry(32, nullptr, 5, true, true);
    CHECK(carried.ByMovers() && feed(carried, figure, 20 * kWatchWindowPairs) == AuditState::eProven && carried.Losses() == 0u);
}

// gameprofile.1: a reading expected beforehand (Audit::Hint).
void TestAuditHint()
{
    // The cheapest in every pair, at a cost right readings have, and clearly the best: proven after kHintPairs.
    static_assert(kHintPairs == 4 && kHintPairs < kMinAuditPairs);
    Audit audit;
    audit.Start(12);
    CHECK(!audit.Hinted());
    audit.Hint(5);
    CHECK(audit.Hinted());
    for (uint32_t pair = 1; pair < kHintPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.70, 1.0)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.70, 1.0)) == AuditState::eProven && audit.Best() == 5u);
    // Another reading is the right one: the hint changes nothing, and that one is proven at its usual time.
    audit.Start(12);
    audit.Hint(5);
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 7, 0.45, 1.0)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 7, 0.45, 1.0)) == AuditState::eProven && audit.Best() == 7u);
    // One pair of the first four won by another: no early proof.
    audit.Start(12);
    audit.Hint(5);
    audit.Add(Pair(4000, 10.0, 6, 0.5, 1.0));
    for (uint32_t pair = 1; pair < kHintPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.3, 1.0)) == AuditState::eLearning);
    // Another reading nearly as cheap: no early proof either, the usual one at kMinAuditPairs.
    audit.Start(12);
    audit.Hint(5);
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.70, 0.78)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.70, 0.78)) == AuditState::eProven);
    // Days Gone, 20 Dec 2026: 0.814 with the next at 0.975, in 47 of 48 pairs. Rejected without a hint; expected, it is
    // proven at kMinAuditPairs, as a reading proven before would be. Over kReprovenRatio it is rejected all the same.
    audit.Start(12);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair) audit.Add(Pair(4000, 10.0, 5, 0.814, 0.975));
    CHECK(audit.State() == AuditState::eRejected);
    audit.Start(12);
    audit.Hint(5);
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.814, 0.975)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.814, 0.975)) == AuditState::eProven && audit.Best() == 5u);
    audit.Start(12);
    audit.Hint(5);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair) audit.Add(Pair(4000, 10.0, 5, 0.86, 0.975));
    CHECK(audit.State() == AuditState::eRejected);
    // gameprofile.7: the camera stood still. Pairs in which every reading costs what "nothing moved" does are left out,
    // others say nothing against the expected reading however many there are, and four with movement prove it.
    audit.Start(12);
    audit.Hint(5);
    for (uint32_t pair = 0; pair < 4 * kRejectAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0, 1.0), false) == AuditState::eLearning);
    CHECK(audit.Pairs() == 0u && audit.Skipped() == 4 * kRejectAuditPairs);
    for (uint32_t pair = 0; pair < 3 * kRejectAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.97, 1.0), false) == AuditState::eLearning);
    CHECK(audit.Hinted() && audit.Pairs() == 0u && audit.Rejections() == 0u);
    for (uint32_t pair = 1; pair < kHintPairs; ++pair) CHECK(audit.Add(Pair(4000, 10.0, 5, 0.43, 1.0)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.43, 1.0)) == AuditState::eProven && audit.Best() == 5u);
    // Once proven, and carried over to another size: standing still does not take it back; vectors that miss a moving
    // camera do.
    audit.Carry(12, nullptr, 5, true);
    for (uint32_t pair = 0; pair < 100; ++pair) CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0, 1.0), false) == AuditState::eProven);
    CHECK(audit.Losses() == 0u);
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair) audit.Add(Pair(4000, 10.0, 5, 1.0, 1.0));
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 1u);
    // With the camera moving, or nothing expected, the same pairs reject as before.
    audit.Start(12);
    audit.Hint(5);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair) audit.Add(Pair(4000, 10.0, 5, 0.97, 1.0));
    CHECK(audit.State() == AuditState::eRejected);
    audit.Start(12);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair) audit.Add(Pair(4000, 10.0, 5, 1.0, 1.0), false);
    CHECK(audit.State() == AuditState::eRejected);
    // Out of range: no hint.
    audit.Start(12);
    audit.Hint(12);
    CHECK(!audit.Hinted());
}

// gameprofile.4: Fallout 4's anti-aliasing pass, as its log of 22 Dec 2026 has it: the scene's picture drawn last, the
// history, the vectors, the depth and a mask in; the next history and the back buffer out.
void TestDirectEffect()
{
    EffectRead reads[6];
    const auto read = [&](int at, uintptr_t id, uint32_t w, uint32_t h, DXGI_FORMAT format, bool drawn, bool before, uint32_t order) {
        reads[at].id = id;
        reads[at].width = w;
        reads[at].height = h;
        reads[at].format = format;
        reads[at].drawn = drawn;
        reads[at].drawnBefore = before;
        reads[at].order = order;
    };
    read(0, 17, 3840, 2160, DXGI_FORMAT_R11G11B10_FLOAT, true, true, 9);
    read(1, 19, 3840, 2160, DXGI_FORMAT_R8G8B8A8_UNORM, false, true, 0);
    read(2, 18, 3840, 2160, DXGI_FORMAT_R16G16_FLOAT, true, true, 4);
    reads[2].vectors = true;
    read(3, 30, 3840, 2160, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, false, false, 0);
    read(4, 16, 3840, 2160, DXGI_FORMAT_R8G8B8A8_UNORM, true, true, 2);
    read(5, 5, 1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM, true, true, 3);
    EffectWrite writes[2];
    writes[0] = EffectWrite{20, 3840, 2160, DXGI_FORMAT_R8G8B8A8_UNORM};
    writes[1] = EffectWrite{99, 3840, 2160, DXGI_FORMAT_R8G8B8A8_UNORM};
    // The rule for a single picture and one target finds nothing here.
    CHECK(JudgeEffect(reads, 6, writes, 2, 3840, 2160).effect == GameEffect::eNone);
    EffectVerdict verdict = JudgeDirectEffect(reads, 6, writes, 2, 1, 3840, 2160);
    CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 0 && verdict.histories == 1);
    // Not without the back buffer among exactly two targets, without vectors, or without a history of the frame before.
    CHECK(JudgeDirectEffect(reads, 6, writes, 2, -1, 3840, 2160).effect == GameEffect::eNone);
    CHECK(JudgeDirectEffect(reads, 6, writes, 1, 0, 3840, 2160).effect == GameEffect::eNone);
    reads[1].drawnBefore = false;
    CHECK(JudgeDirectEffect(reads, 6, writes, 2, 1, 3840, 2160).effect == GameEffect::eNone);
    reads[1].drawnBefore = true;
    reads[2].vectors = false;
    CHECK(JudgeDirectEffect(reads, 6, writes, 2, 1, 3840, 2160).effect == GameEffect::eNone);

    // skyrim.1: Skyrim's pass, as its log of 26 Dec 2026 has it, reads one picture of the frame and writes the back buffer
    // first. The rule for other passes calls it an anti-aliasing too, and has no place for its second target.
    read(0, 19, 3840, 2160, DXGI_FORMAT_R8G8B8A8_UNORM, true, true, 25);
    read(1, 20, 3840, 2160, DXGI_FORMAT_R8G8B8A8_UNORM, false, true, 0);
    reads[2].vectors = true;
    read(4, 10, 3840, 2160, DXGI_FORMAT_R8G8_UNORM, true, true, 16);
    read(5, 21, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, false, false, 0);
    writes[0] = EffectWrite{99, 3840, 2160, DXGI_FORMAT_R8G8B8A8_UNORM};
    writes[1] = EffectWrite{22, 3840, 2160, DXGI_FORMAT_R8G8B8A8_UNORM};
    const GameEffect plain = JudgeEffect(reads, 6, writes, 2, 3840, 2160).effect;
    CHECK(plain == GameEffect::eTemporalAa && AsksDirect(plain, 2) && AsksDirect(GameEffect::eNone, 2));
    CHECK(!AsksDirect(plain, 1) && !AsksDirect(GameEffect::eMotionBlur, 2) && !AsksDirect(GameEffect::eNone, 3));
    verdict = JudgeDirectEffect(reads, 6, writes, 2, 0, 3840, 2160);
    CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 0 && verdict.pictures == 1 && verdict.histories == 1);

    // Smaller only after the pass was filled in for a while, and never on a frame it was not.
    ScaleWhileTaken scale;
    const auto run = [&](uint32_t frames, bool taken, bool upscaled) {
        for (uint32_t frame = 0; frame < frames; ++frame) scale.Update(true, taken, upscaled);
        return scale.on;
    };
    CHECK(!run(ScaleWhileTaken::kTaken - 1, true, true) && run(1, true, true));
    // DLSS warming up on the new size: stretched meanwhile. A frame or two without the pass at all.
    CHECK(run(8, true, false) && run(1, true, true) && run(ScaleWhileTaken::kMissed, false, true) && run(1, true, true));
    // A menu without the pass: the full size, and small again only after a while of it.
    CHECK(!run(ScaleWhileTaken::kMissed + 1, false, true) && !run(ScaleWhileTaken::kTaken - 1, true, true) && run(1, true, true));
    // DLSS refuses the size: the full one, for longer.
    CHECK(run(ScaleWhileTaken::kIdle, true, false) && !run(1, true, false));
    CHECK(!run(ScaleWhileTaken::kRest - 1, true, true) && run(1, true, true));
    // Not asked for: at once, and from the start.
    CHECK(!scale.Update(false, true, true) && !run(ScaleWhileTaken::kTaken - 1, true, true) && run(1, true, true));
    // gameprofile.7: lost soon after every time: the third time, and each one after it, it is let rest. One that held for
    // a while in between counts from the start again.
    const auto brief = [&]() { return run(ScaleWhileTaken::kTaken, true, true) && !run(ScaleWhileTaken::kMissed + 1, false, true); };
    scale = {};
    CHECK(brief() && brief() && brief());
    CHECK(!run(ScaleWhileTaken::kPause - 1, true, true) && run(1, true, true) && !run(ScaleWhileTaken::kMissed + 1, false, true));
    CHECK(!run(ScaleWhileTaken::kPause - 1, true, true) && run(1, true, true));
    CHECK(run(ScaleWhileTaken::kBrief, true, true) && !run(ScaleWhileTaken::kMissed + 1, false, true) && brief() && brief());
    CHECK(run(ScaleWhileTaken::kTaken, true, true));
}

// gameprofile.7: a game held at the rate its physics are made for.
void TestGameClock()
{
    scene_feed::game_clock::Pace pace;
    CHECK(pace.Due(1000, 100) == 1000 && pace.Due(1010, 100) == 1100 && pace.Due(1101, 100) == 1200);
    // Late: at once, and the next one a whole step after it. A game slower than that is never held.
    CHECK(pace.Due(1350, 100) == 1350 && pace.Due(1360, 100) == 1450 && pace.Due(1600, 100) == 1600 && pace.Due(1750, 100) == 1750);
    // Let go, and held again: from where it stands. A clock that ran backwards does not hold it for longer than a step.
    CHECK(pace.Due(1755, 0) == 1755 && pace.Due(1760, 100) == 1760 && pace.Due(500, 100) == 500 && pace.Due(510, 100) == 600);
    CHECK(Settings{}.gameSpeed && scene_feed::creation_policy::kPhysicsFps == 60u && Settings{}.realPixels);
}

// gameprofile.4: Creation Engine's resolution override and camera offset, by their shape (creation_policy.h).
void TestCreationPolicy()
{
    using namespace scene_feed::creation_policy;
    // The code of Fallout 4 1.11.240 at 0x14183A11C, with its call and the load of its object before that.
    std::vector<uint8_t> code(0x600, 0xCC);
    const auto put = [&](size_t at, std::initializer_list<int> bytes) { for (const int byte : bytes) code[at++] = uint8_t(byte); };
    const auto word = [&](size_t at, int32_t value) { std::memcpy(&code[at], &value, sizeof(value)); };
    put(0x400, {0xF3, 0x41, 0x0F, 0x10, 0x8A, 0xD8, 0x0F, 0, 0, 0x0F, 0x57, 0xC0, 0x0F, 0x2F, 0xC8, 0x76, 0x16, 0xF3, 0x0F, 0x5D, 0xCB,
        0xF3, 0x41, 0x0F, 0x11, 0x8A, 0xB8, 0x0F, 0, 0, 0xF3, 0x41, 0x0F, 0x11, 0x8A, 0xBC, 0x0F, 0, 0});
    RatioCode found;
    CHECK(FindRatioCode(code.data(), code.size(), found) == 1u);
    CHECK(found.at == 0x400u && found.override_ == 0xFD8u && found.width == 0xFB8u && found.height == 0xFBCu);
    put(0x100, {0x48, 0x8D, 0x0D});
    word(0x103, 0x20000);
    put(0x180, {0xE8});
    word(0x181, 0x380 - 0x185);   // the function starts at 0x380
    size_t call = 0;
    int64_t object = 0;
    CHECK(FindCalls(code.data(), code.size(), 0x380, call) == 1u && call == 0x180u);
    CHECK(ObjectOfCall(code.data(), call, object) && object == 0x100 + 7 + 0x20000);
    CHECK(!ObjectOfCall(code.data(), 0x80, object));
    // Twice is no answer, and fields that do not lie together are not it.
    std::vector<uint8_t> twice(code);
    std::copy(code.begin() + 0x400, code.begin() + 0x427, twice.begin() + 0x500);
    CHECK(FindRatioCode(twice.data(), twice.size(), found) == 2u);
    code[0x400 + 35] = 0xC0;
    CHECK(FindRatioCode(code.data(), code.size(), found) == 0u);
    CHECK(FindRatioCode(nullptr, 0, found) == 0u && FindRatioCode(code.data(), 10, found) == 0u);
    CHECK(RatiosPlausible(1.0f, 1.0f, 0.0f) && !RatiosPlausible(1.0f, 1.0f, 0.5f) && !RatiosPlausible(0.0f, 1.0f, 0.0f));

    // skyrim.2: how a frame starts in Skyrim Special Edition 1.7.104 (0x14101E130), its call and its state's address before that.
    std::vector<uint8_t> state(0x600, 0xCC);
    const std::initializer_list<int> kFrameStart = {0x83, 0xB9, 0x28, 0x01, 0, 0, 0, 0x48, 0x8B, 0xD1, 0x0F, 0x85, 0x7F, 0x01, 0, 0,
        0x80, 0xB9, 0x2E, 0x01, 0, 0, 0, 0xF3, 0x0F, 0x10, 0x99, 0x14, 0x01, 0, 0, 0xF3, 0x0F, 0x10, 0x81, 0x18, 0x01, 0, 0,
        0xF3, 0x0F, 0x11, 0x99, 0x1C, 0x01, 0, 0, 0xF3, 0x0F, 0x11, 0x81, 0x20, 0x01, 0, 0, 0x0F, 0x85, 0x52, 0x01, 0, 0};
    const auto putStart = [&](std::vector<uint8_t>& into, size_t at) { for (const int byte : kFrameStart) into[at++] = uint8_t(byte); };
    putStart(state, 0x400);
    FrameStartCode start;
    CHECK(FindFrameStart(state.data(), state.size(), start) == 1u);
    CHECK(start.at == 0x400u && start.lock == 0x128u && start.held == 0x12Eu && start.width == 0x114u);
    const uint8_t caller[] = {0x48, 0x8D, 0x0D, 0x00, 0x00, 0x02, 0x00, 0xE8, 0, 0, 0, 0};
    std::copy(std::begin(caller), std::end(caller), state.begin() + 0x100);
    const int32_t jump = 0x400 - (0x107 + 5);
    std::memcpy(&state[0x108], &jump, sizeof(jump));
    CHECK(FindCalls(state.data(), state.size(), start.at, call) == 1u && call == 0x107u);
    CHECK(ObjectOfCall(state.data(), call, object) && object == 0x100 + 7 + 0x20000);
    // Neither engine's code is the other's; twice is no answer; and the frame before's ratios stand right behind.
    CHECK(FindFrameStart(twice.data(), twice.size(), start) == 0u && FindRatioCode(state.data(), state.size(), found) == 0u);
    std::vector<uint8_t> again(state);
    putStart(again, 0x500);
    CHECK(FindFrameStart(again.data(), again.size(), start) == 2u);
    for (const size_t wrong : {size_t(2), size_t(18), size_t(35), size_t(43), size_t(51)}) {
        again = state;
        again[0x400 + wrong] = 0x08;
        CHECK(FindFrameStart(again.data(), again.size(), start) == 0u);
    }
    CHECK(FindFrameStart(nullptr, 0, start) == 0u && FindFrameStart(state.data(), 56, start) == 0u);

    // skyrim.3: where Skyrim asks whether its depth of field comes after the anti-aliasing (0x1414EDC80), and names its manager.
    std::vector<uint8_t> order(0x800, 0xCC);
    const uint8_t asks[] = {0x44, 0x38, 0xA3, 0x10, 0x02, 0x00, 0x00, 0x74, 0x0D, 0x8D, 0x47, 0xFD, 0x83, 0xF8, 0x04, 0x77, 0x05, 0x40,
        0xB6, 0x01, 0xEB, 0x03, 0x40, 0x32, 0xF6}, names[] = {0x48, 0x8B, 0x0D, 0x18, 0x61, 0xEE, 0x01, 0x41, 0xB1, 0x01, 0x44, 0x8B};
    std::copy(std::begin(asks), std::end(asks), order.begin() + 0x80);
    std::copy(std::begin(names), std::end(names), order.begin() + 0x381);
    BlurOrderCode blur;
    CHECK(FindBlurOrder(order.data(), order.size(), blur) == 1u && blur.at == 0x80u && blur.flag == 0x210u);
    CHECK(blur.manager == 0x381 + 7 + 0x01EE6118);
    // Named twice, not at all or too far away it is no answer; nor is the code itself twice.
    std::vector<uint8_t> other(order);
    std::copy(std::begin(names), std::end(names), other.begin() + 0x300);
    CHECK(FindBlurOrder(other.data(), other.size(), blur) == 0u);
    other = order;
    other[0x388] = 0x45;
    CHECK(FindBlurOrder(other.data(), other.size(), blur) == 0u && FindBlurOrder(order.data(), 0x385, blur) == 0u);
    other = order;
    std::copy(std::begin(asks), std::end(asks), other.begin() + 0x180);
    CHECK(FindBlurOrder(other.data(), other.size(), blur) == 2u);
    CHECK(FindBlurOrder(nullptr, 0, blur) == 0u && FindBlurOrder(state.data(), state.size(), blur) == 0u);

    // Its sizes: as drawn and as shown (22 Dec 2026), and the modes' on a few screens.
    CHECK(WholePart(1279.0f) == 1280.0f && WholePart(719.0f) == 720.0f && WholePart(2223.0f) == 2224.0f && WholePart(1255.0f) == 1256.0f);
    CHECK(WholePart(3840.0f) == 3840.0f && WholePart(1280.0f) == 1280.0f && WholePart(1281.0f) == 1281.0f && WholePart(1276.0f) == 1276.0f);
    const auto part = [](double scale, uint32_t w, uint32_t h) { return uint32_t(std::lround(PartScale(scale, w, h) * w)); };
    CHECK(part(2.0 / 3.0, 3840, 2160) == 2560u && part(0.58, 3840, 2160) == 2176u && part(0.5, 3840, 2160) == 1920u && part(1.0 / 3.0, 3840, 2160) == 1280u);
    CHECK(part(2.0 / 3.0, 1920, 1080) == 1280u && part(0.5, 1920, 1080) == 1024u && part(1.0 / 3.0, 1920, 1080) == 640u);
    CHECK(part(1.0 / 3.0, 2560, 1440) == 896u && part(0.5, 3440, 1440) == 1720u);
    // gameprofile.6: its scene's viewports, a pixel short of such a part, made whole; every other one left alone.
    const auto view = [](float left, float top, float w, float h, uint32_t screenW = 3840, uint32_t screenH = 2160) {
        float wholeW = 0.0f, wholeH = 0.0f;
        return WholeView(left, top, w, h, screenW, screenH, wholeW, wholeH) ? uint32_t(wholeW) * 10000u + uint32_t(wholeH) : 0u;
    };
    CHECK(view(0, 0, 1279, 719) == 12800720u && view(0, 0, 1919, 1079) == 19201080u && view(0, 0, 2175, 1223) == 21761224u
        && view(0, 0, 2559, 1439) == 25601440u && view(0, 0, 639, 359, 1920, 1080) == 6400360u);
    CHECK(!view(0, 0, 1280, 720) && !view(0, 0, 3840, 2160) && !view(0, 0, 3839, 2159) && !view(1, 0, 1279, 719) && !view(0, 0, 1279, 720));
    CHECK(!view(0, 0, 1023, 1023) && !view(0, 0, 959, 539) && !view(0, 0, 2223, 1255) && !view(0, 0, 1279, 719, 0, 0));
    CHECK(!view(0, 0, NAN, 719) && !view(0, 0, 1279, NAN) && !view(NAN, 0, 1279, 719) && !view(0, 0, 0, 0) && !view(0, 0, -1, -1));
    CHECK(PartScale(0.5, 1366, 768) == 0.0 && PartScale(1.0, 3840, 2160) == 0.0 && PartScale(0.0, 3840, 2160) == 0.0 && PartScale(0.5, 0, 0) == 0.0);

    // The values read from the running game, frame 62 on.
    static constexpr float kSeen[8][2] = {{0.0f, -0.0001543f}, {-0.0001302f, 0.0001543f}, {0.0001302f, -0.0003601f}, {-0.0001953f, -0.0000514f},
        {0.0000651f, 0.0002572f}, {-0.0000651f, -0.0002572f}, {0.0001953f, 0.0000514f}, {-0.0002279f, 0.0003601f}};
    for (uint32_t frame = 0; frame < 8; ++frame) CHECK(OffsetIndex(kSeen[frame][0], kSeen[frame][1], 3840, 2160) == frame + 1);
    CHECK(OffsetIndex(0.0f, 0.0f, 3840, 2160) == 0u && OffsetIndex(kSeen[1][0], kSeen[2][1], 3840, 2160) == 0u);
    CHECK(OffsetIndex(kSeen[1][0], kSeen[1][1], 1920, 1080) == 0u && OffsetIndex(NAN, 0.0f, 3840, 2160) == 0u);

    // Found among values that stand still at one of the cycle's, change to anything, or were never of it.
    std::vector<float> data(4096, 0.37f);
    const auto frame = [&](uint32_t index) {
        OffsetAt(index, 3840, 2160, data[1201], data[1202]);
        data[3000] = float(index) * 0.1f;
        data[3001] = -0.0003601f;
    };
    OffsetAt(5, 3840, 2160, data[77], data[78]);
    OffsetHunt hunt;
    size_t place = 0;
    bool done = false;
    uint32_t looks = 0;
    for (; looks < 20 && !done; ++looks) {
        frame(1 + (looks * 3) % 8);
        done = hunt.Look(data.data(), data.size(), 3840, 2160, place);
    }
    CHECK(done && place == 1201u && looks <= 8u);
    // A menu: the engine holds it at 0, which rules nothing out and proves nothing.
    hunt.Restart();
    frame(2);
    CHECK(!hunt.Look(data.data(), data.size(), 3840, 2160, place));
    data[1201] = data[1202] = 0.0f;
    for (int look = 0; look < 10; ++look) CHECK(!hunt.Look(data.data(), data.size(), 3840, 2160, place));
    for (uint32_t index = 3; index < 8; ++index) {
        frame(index);
        done = hunt.Look(data.data(), data.size(), 3840, 2160, place);
    }
    CHECK(done && place == 1201u);

    // skyrim.1: Skyrim's code (1.7.104, 0x14101E360) writes the pair and, two floats on, a copy of it, which it leaves as it is
    // while the anti-aliasing is off. The pair is it, also where the copy was seen in more frames.
    const auto both = [&](uint32_t index, bool off) {
        OffsetAt(index, 3840, 2160, data[1203], data[1204]);
        data[1201] = off ? 0.0f : data[1203];
        data[1202] = off ? 0.0f : data[1204];
    };
    for (const bool menu : {false, true}) {
        hunt.Restart();
        done = false;
        for (looks = 0; looks < 20 && !done; ++looks) {
            both(1 + looks % 8, false);
            if (menu && looks == 2) data[1201] = data[1202] = 0.0f;
            done = hunt.Look(data.data(), data.size(), 3840, 2160, place);
        }
        CHECK(done && place == 1201u && looks <= 8u);
    }
    // Another one that runs with it further away is no copy: nothing is taken.
    hunt.Restart();
    done = false;
    for (looks = 0; looks < 20 && !done; ++looks) {
        both(1 + looks % 8, false);
        data[2001] = data[1201];
        data[2002] = data[1202];
        done = hunt.Look(data.data(), data.size(), 3840, 2160, place);
    }
    CHECK(!done);
}

// dunia.1: Dunia's resolution scale, by the shape of the code that sets it (dunia_policy.h). The bytes are Far Cry 5's, the
// places they point at the test's own.
void TestDuniaPolicy()
{
    using namespace scene_feed::dunia_policy;
    constexpr uint32_t kRva = 0x1000, kSettings = 0x9000;
    std::vector<uint8_t> code(0x800, 0xCC);
    const auto put = [&](size_t at, std::initializer_list<int> bytes) { for (const int byte : bytes) code[at++] = uint8_t(byte); };
    // The four bytes at `at`, pointing at `target` from the end of them.
    const auto point = [&](size_t at, uint32_t target) {
        const int32_t value = int32_t(target) - int32_t(kRva + at + 4);
        std::memcpy(&code[at], &value, sizeof(value));
    };
    const Span span{code.data(), code.size(), kRva};
    const std::initializer_list<int> kSetterCode = {0x31, 0xD2, 0xF3, 0x0F, 0x11, 0x89, 0x30, 0x01, 0, 0, 0x0F, 0x28, 0xC1, 0xF3, 0x0F, 0x11, 0x89, 0xF4,
        0x0D, 0, 0, 0xF3, 0x0F, 0x5C, 0x05, 1, 2, 3, 4, 0xB8, 0x02, 0, 0, 0, 0xF3, 0x0F, 0x11, 0x89, 0xF8, 0x0D, 0, 0, 0x0F, 0x54, 0x05, 1, 2, 3, 4,
        0x0F, 0x2F, 0x05, 1, 2, 3, 4, 0x0F, 0x46, 0xC2, 0x89, 0x81, 0xE8, 0x0D, 0, 0, 0xC3};
    CHECK(kSetterCode.size() == kSetterSize);
    put(0x100, kSetterCode);
    Setter setter;
    CHECK(ReadSetter(&code[0x100], kSetterSize, setter));
    CHECK(setter.saved == 0x130u && setter.width == 0xDF4u && setter.height == 0xDF8u && setter.mode == 0xDE8u);
    CHECK(!ReadSetter(&code[0x100], kSetterSize - 1, setter) && !ReadSetter(&code[0x101], kSetterSize, setter) && !ReadSetter(nullptr, 100, setter));
    code[0x100 + 38] = 0xFC;   // a height that does not stand beside the width
    CHECK(!ReadSetter(&code[0x100], kSetterSize, setter));

    Apply apply;
    CHECK(FindApply(span, apply) == 0u);
    const auto putApply = [&](size_t at, uint32_t second) {
        put(at, {0x48, 0x83, 0xEC, 0x28, 0xF3, 0x0F, 0x5F, 0x05, 0, 0, 0, 0, 0x48, 0x8B, 0x0D, 0, 0, 0, 0, 0xF3, 0x0F, 0x5D, 0x05, 0, 0, 0, 0,
            0x0F, 0x28, 0xC8, 0xE8, 0, 0, 0, 0, 0x48, 0x8B, 0x0D, 0, 0, 0, 0, 0x48, 0x83, 0xC4, 0x28, 0xE9, 0, 0, 0, 0});
        point(at + 8, 0x8000);
        point(at + 15, kSettings);
        point(at + 23, 0x8004);
        point(at + 31, kRva + 0x100);
        point(at + 38, second);
        point(at + 47, kRva + 0x400);
    };
    putApply(0x200, kSettings);
    CHECK(FindApply(span, apply) == 1u);
    CHECK(apply.settings == kSettings && apply.setter == kRva + 0x100 && apply.least == 0x8000u && apply.most == 0x8004u
        && apply.update == kRva + 0x400);
    putApply(0x300, kSettings + 8);   // another object for the update: not it
    CHECK(FindApply(span, apply) == 1u);
    putApply(0x300, kSettings);
    CHECK(FindApply(span, apply) == 2u);

    // The object's own update: six signals raised one after the other, by one function.
    const std::initializer_list<int> kUpdateCode = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0xF3, 0x48, 0x0F, 0x2C, 0x91, 0x2C, 0x01, 0, 0, 0x48, 0x8B, 0xD9,
        0x0F, 0x57, 0xC0, 0x8B, 0xD2, 0xF3, 0x48, 0x0F, 0x2A, 0xC2, 0xF3, 0x0F, 0x11, 0x81, 0x2C, 0x01, 0, 0, 0xF3, 0x0F, 0x59, 0x05, 1, 2, 3, 4,
        0xF3, 0x0F, 0x11, 0x81, 0x28, 0x01, 0, 0, 0x48, 0x81, 0xC1, 0x38, 0x0F, 0, 0, 0xE8, 0, 0, 0, 0, 0x48, 0x8D, 0x8B, 0xF0, 0x0E, 0, 0, 0xE8, 0, 0, 0, 0,
        0x48, 0x8D, 0x8B, 0x08, 0x0F, 0, 0, 0xE8, 0, 0, 0, 0, 0x48, 0x8D, 0x8B, 0x20, 0x0F, 0, 0, 0xE8, 0, 0, 0, 0,
        0x48, 0x8D, 0x8B, 0xD8, 0x0E, 0, 0, 0xE8, 0, 0, 0, 0, 0x48, 0x8D, 0x8B, 0x68, 0x0F, 0, 0, 0x48, 0x83, 0xC4, 0x20, 0x5B, 0xE9, 0, 0, 0, 0};
    CHECK(kUpdateCode.size() == kUpdateSize);
    put(0x400, kUpdateCode);
    for (const size_t call : {60, 72, 84, 96, 108, 125}) point(0x400 + call, kRva + 0x700);
    const Span own{&code[0x400], kUpdateSize, kRva + 0x400};
    Update update;
    CHECK(ReadUpdate(own, update) && update.raise == kRva + 0x700 && update.signals[0] == 0xF38u && update.signals[4] == 0xED8u
        && update.signals[5] == 0xF68u);
    CHECK(!ReadUpdate({&code[0x400], kUpdateSize - 1, kRva + 0x400}, update) && !ReadUpdate({nullptr, kUpdateSize, kRva}, update)
        && !ReadUpdate({&code[0x401], kUpdateSize, kRva + 0x401}, update));
    point(0x400 + 84, kRva + 0x710);        // one raised by something else
    CHECK(!ReadUpdate(own, update));
    point(0x400 + 84, kRva + 0x700);
    code[0x400 + 67] = 0x38;                // the same signal twice
    code[0x400 + 68] = 0x0F;
    CHECK(!ReadUpdate(own, update));

    // The camera's offsets in turns: two of them, or four; a frame it was not read in has its turn's.
    for (const uint32_t period : {2u, 4u}) {
        OffsetTurns turns;
        const auto offset = [&](uint64_t frame) { return frame % period == 0 ? 0.25f : frame % period == 1 ? -0.25f : frame % period == 2 ? 0.125f : -0.125f; };
        float x = 0.0f, y = 0.0f;
        for (uint64_t frame = 100; frame < 108; ++frame) {
            CHECK(!turns.Recall(frame, x, y));      // one of its turn at most so far
            turns.Note(frame, offset(frame), -offset(frame));
        }
        for (uint64_t frame = 108; frame < 124; ++frame) CHECK(turns.Recall(frame, x, y) && x == offset(frame) && y == -offset(frame));
        CHECK(turns.At(107) && !turns.At(108) && !turns.At(0) && !turns.Recall(200, x, y));   // too long ago
        turns.Note(108, offset(109), 0.0f);          // the turns have moved: they say nothing until the old ones are gone
        CHECK(!turns.Recall(112, x, y));
        turns.Note(108, offset(109), 0.0f, true);    // unless the pass itself said so
        CHECK(turns.Recall(112, x, y) && x == offset(109) && y == 0.0f && turns.Of(108, x, y) && x == offset(109));
        OffsetTurns late;                            // its constants alone, three frames late: one of the turn is enough
        for (uint64_t frame = 200; frame < 240; ++frame) {
            CHECK(late.Recall(frame, x, y) == (frame >= 204) && (frame < 204 || x == offset(frame)));
            CHECK(late.Of(frame, x, y) == (frame >= 204));
            if (frame >= 202) late.Note(frame - 2, offset(frame - 2), 0.0f, true);
        }
    }
    // The place of the sample in the temporal pass's constants.
    {
        float constants[23]{}, x = 9.0f;
        const auto told = [&](float across, float down, float place) {
            constants[20] = across;
            constants[21] = down;
            constants[22] = place;
            return SampleOffset(constants, x);
        };
        CHECK(told(0.75f, 0.25f, 1.0f) && x == 0.25f && told(0.25f, 0.75f, 0.0f) && x == -0.25f);
        x = 9.0f;
        CHECK(!told(0.0f, 0.0f, 0.0f) && !told(0.5f, 0.5f, 0.0f) && !told(0.75f, 0.25f, 0.0f) && !told(0.25f, 0.75f, 1.0f)
            && !told(0.75f, 0.75f, 1.0f) && !told(std::nanf(""), 0.75f, 0.0f) && x == 9.0f);
    }

    // The picture's own movement (vertical.1): a square of detail moved by the offset's step, and what it says of up and down.
    {
        float now[kShiftSquare * kShiftSquare], before[kShiftSquare * kShiftSquare];
        const auto draw = [](float* to, double movedX, double movedY, double left, double top) {
            for (uint32_t row = 0; row < kShiftSquare; ++row)
                for (uint32_t column = 0; column < kShiftSquare; ++column) {
                    const double x = left + column - movedX, y = top + row - movedY;
                    to[row * kShiftSquare + column] = float(std::floor(128.5 + 40.0 * std::sin(0.7 * x + 0.3 * y) + 35.0 * std::sin(0.25 * x - 0.8 * y)));
                }
        };
        // `moveX`, `moveY`: what the camera adds from one frame to the next.
        const auto watch = [&](int factor, double moveX, double moveY, uint32_t squares) {
            VerticalOffset offset;
            for (uint32_t index = 0; index < squares && !offset.Known(); ++index) {
                const double side = index & 1 ? 0.25 : -0.25;
                draw(now, -side + moveX, -factor * side + moveY, 37.0 * index, 53.0 * index);
                draw(before, side, factor * side, 37.0 * index, 53.0 * index);
                offset.Add(MeasureShift(now, before), float(2.0 * side));
            }
            return offset;
        };
        for (int factor = -1; factor <= 1; ++factor) {
            const VerticalOffset told = watch(factor, 0.0, 0.0, 2 * VerticalOffset::kBatch);
            CHECK(told.Known() && told.Factor() == factor && told.Batches() == 2u && Close(told.Of(0.25f), 0.25 * factor, 1e-6));
            CHECK(!watch(factor, 0.0, 0.0, 2 * VerticalOffset::kBatch - 1).Known());
        }
        const VerticalOffset sinks = watch(0, 0.0, 0.25, 4 * VerticalOffset::kBatch), turns = watch(-1, 0.3, 0.0, 4 * VerticalOffset::kBatch);
        CHECK(!sinks.Known() && sinks.Batches() == 4u && sinks.Of(0.25f) == 0.0f && !turns.Known() && turns.Batches() == 0u);
        draw(now, -0.25, 0.25, 0.0, 0.0);
        draw(before, 0.25, -0.25, 0.0, 0.0);
        const Shift shift = MeasureShift(now, before);
        CHECK(shift.found && Close(shift.x, -0.5, 0.05) && Close(shift.y, 0.5, 0.05));
        // All from one side: a drift would look the same.
        VerticalOffset oneSided;
        for (uint32_t index = 0; index < 4 * VerticalOffset::kBatch; ++index) oneSided.Add(shift, 0.5f);
        CHECK(!oneSided.Known() && oneSided.Batches() == 4u);
        // Nothing to see, and lines along one direction, which slide along themselves unseen.
        std::fill(std::begin(now), std::end(now), 90.0f);
        CHECK(!MeasureShift(now, now).found && !MeasureShift(nullptr, now).found);
        for (uint32_t at = 0; at < std::size(now); ++at)
            now[at] = float(std::floor(128.5 + 60.0 * std::sin(0.5 * double(at % kShiftSquare) + 0.5 * double(at / kShiftSquare))));
        CHECK(!MeasureShift(now, now).found);
    }

    // The main thread is asked once at a time, again when it is late, and no more once the engine's side refused three times.
    AskGate gate;
    CHECK(!gate.Due(false, 1000) && gate.Due(true, 1000) && !gate.Due(true, 1100) && !gate.Due(true, 1000 + AskGate::kWaitMs - 1));
    gate.Done(true);
    CHECK(!gate.Due(true, 1000 + AskGate::kApartMs - 1) && !gate.Due(false, 9000) && gate.Due(true, 9000));
    for (uint32_t turn = 1; turn <= 10; ++turn) CHECK(gate.Due(true, 9000 + turn * AskGate::kWaitMs) && gate.late == turn && !gate.Over());
    for (uint32_t miss = 1; miss <= AskGate::kMisses; ++miss) {
        gate.Done(false);
        CHECK(gate.Over() == (miss == AskGate::kMisses));
        CHECK(gate.Due(true, 100000 + miss * 1000) == (miss < AskGate::kMisses));
    }

    CHECK(Plausible(1.0f, 1.0f, 1.0f, 0) && Plausible(0.7f, 0.7f, 0.7f, 2) && Plausible(1.0f, 0.5f, 0.5f, 2));
    CHECK(!Plausible(1.0f, 1.0f, 1.0f, 2) && !Plausible(1.0f, 0.5f, 0.6f, 2) && !Plausible(1.0f, 0.5f, 0.5f, 1) && !Plausible(0.0f, 1.0f, 1.0f, 0)
        && !Plausible(1.0f, 40.0f, 40.0f, 2));
    CHECK(ModeOf(1.0f) == 0u && ModeOf(2.0f / 3.0f) == 2u);

    ScaleLatch latch;
    for (uint32_t frame = 1; frame < ScaleLatch::kTaken; ++frame) CHECK(!latch.Update(true, true, true));
    CHECK(latch.Update(true, true, true));
    for (uint32_t frame = 0; frame < 2000; ++frame) CHECK(latch.Update(true, false, false));   // a menu, a loading screen
    for (uint32_t frame = 0; frame < ScaleLatch::kIdle; ++frame) CHECK(latch.Update(true, true, false));   // the new size settles
    CHECK(latch.Update(true, true, true) && latch.idle == 0u);
    for (uint32_t frame = 0; frame < ScaleLatch::kIdle; ++frame) latch.Update(true, true, false);
    CHECK(latch.on && !latch.Update(true, true, false));    // the scene is there and DLSS does not take the pass
    uint32_t waited = 0;
    while (!latch.Update(true, true, true) && waited < 2000) ++waited;
    CHECK(waited + 2 >= ScaleLatch::kRest && waited < ScaleLatch::kRest + 2);
    CHECK(!latch.Update(false, true, true) && !latch.on && latch.run == 0u);
}

// tsaamask.1: Titanfall 2's anti-aliasing as its log of 26 Dec 2026 lists it: the picture and its history, a mask of 8 bits and its
// history, the vectors and the depth in; a picture and a mask out.
void TestMaskBesidePicture()
{
    EffectRead reads[6]{};
    const auto read = [&](uint32_t at, uintptr_t id, DXGI_FORMAT format, bool drawn, bool drawnBefore) {
        reads[at] = EffectRead{};
        reads[at].id = id;
        reads[at].width = 3840;
        reads[at].height = 2160;
        reads[at].format = format;
        reads[at].drawn = drawn;
        reads[at].drawnBefore = drawnBefore;
    };
    const auto asLogged = [&] {
        read(0, 10, DXGI_FORMAT_R16G16B16A16_TYPELESS, true, true);
        read(1, 11, DXGI_FORMAT_R16G16B16A16_TYPELESS, false, true);
        read(2, 20, DXGI_FORMAT_R8_TYPELESS, true, true);
        read(3, 21, DXGI_FORMAT_R8_TYPELESS, false, true);
        read(4, 30, DXGI_FORMAT_R16G16_TYPELESS, true, true);
        reads[4].vectors = true;
        read(5, 40, DXGI_FORMAT_R24G8_TYPELESS, false, false);
    };
    asLogged();
    EffectWrite writes[2]{{12, 3840, 2160, DXGI_FORMAT_R16G16B16A16_TYPELESS}, {22, 3840, 2160, DXGI_FORMAT_R8_TYPELESS}};
    CHECK(JudgeEffect(reads, 6, writes, 2, 3840, 2160).effect == GameEffect::eNone);      // what it was taken for until then
    EffectVerdict verdict = JudgePixelEffect(reads, 6, writes, 2, 3840, 2160, true);
    CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.masks == 1u && verdict.picture == 0 && verdict.histories == 1u);
    CHECK(KeepsMask(reads, 6, writes[1]) && !KeepsMask(reads, 6, writes[0]));
    // Only where the pass is tied to the image shown; and only a mask with both of its own beside it, just as large, in one place.
    CHECK(JudgePixelEffect(reads, 6, writes, 2, 3840, 2160, false).effect == GameEffect::eNone);
    reads[3].drawnBefore = false;
    CHECK(JudgePixelEffect(reads, 6, writes, 2, 3840, 2160, true).effect == GameEffect::eNone);
    asLogged();
    reads[2].drawn = false;
    CHECK(JudgePixelEffect(reads, 6, writes, 2, 3840, 2160, true).effect == GameEffect::eNone);
    asLogged();
    reads[3].width = 1920;
    CHECK(JudgePixelEffect(reads, 6, writes, 2, 3840, 2160, true).effect == GameEffect::eNone);
    asLogged();
    writes[1].id = 20;      // written over what it reads
    CHECK(!KeepsMask(reads, 6, writes[1]));
    writes[1].id = 22;
    std::swap(writes[0], writes[1]);
    CHECK(JudgePixelEffect(reads, 6, writes, 2, 3840, 2160, true).effect == GameEffect::eNone);
    std::swap(writes[0], writes[1]);
    // Without the vectors it is no anti-aliasing, mask or not.
    reads[4].vectors = false;
    CHECK(JudgePixelEffect(reads, 6, writes, 2, 3840, 2160, true).effect == GameEffect::eNone);
    // A pass with one target is judged as before.
    asLogged();
    verdict = JudgePixelEffect(reads, 6, writes, 1, 3840, 2160, true);
    CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.masks == 0u);
    CHECK(TypedColour(DXGI_FORMAT_R16G16B16A16_TYPELESS) == DXGI_FORMAT_R16G16B16A16_FLOAT
        && TypedColour(DXGI_FORMAT_R8G8B8A8_TYPELESS) == DXGI_FORMAT_R8G8B8A8_UNORM && TypedColour(DXGI_FORMAT_R8_TYPELESS) == DXGI_FORMAT_R8_TYPELESS);
}

// respawn.1: the scale of Respawn's Source engine and the constants of its anti-aliasing pass, by their shape.
void TestRespawnPolicy()
{
    using namespace scene_feed::respawn_policy;
    // The code that makes a variable: its name and the object, a few bytes apart (Titanfall 2's materialsystem_dx11.dll).
    constexpr uint32_t kRva = 0x1000, kText = 0x5000, kOther = 0x5100, kObject = 0x9010, kSecond = 0x90A0;
    std::vector<uint8_t> code(0x200, 0xCC);
    const auto lea = [&](size_t at, int modrm, uint32_t target) {
        code[at] = 0x48;
        code[at + 1] = 0x8D;
        code[at + 2] = uint8_t(modrm);
        const int32_t relative = int32_t(target) - int32_t(kRva + at + 7);
        std::memcpy(code.data() + at + 3, &relative, sizeof(relative));
    };
    const auto find = [&](uint32_t name) { return FindVariable(code.data(), code.size(), kRva, name); };
    CHECK(find(kText) == 0u);
    lea(0x10, 0x15, kText);         // its name alone: a reference to the variable by name
    CHECK(find(kText) == 0u);
    lea(0x80, 0x15, kText);
    lea(0x80 + 7, 0x0D, kObject);
    CHECK(find(kText) == kObject && find(kOther) == 0u && find(0) == 0u);
    lea(0xF0, 0x0D, kSecond);       // the two the other way round, for another variable
    lea(0xF0 + 12, 0x15, kOther);
    CHECK(find(kOther) == kSecond && find(kText) == kObject);
    lea(0x140, 0x15, kText);
    lea(0x140 + 19, 0x0D, kObject); // the same object again
    CHECK(find(kText) == kObject);
    lea(0x140 + 19, 0x0D, kSecond); // two objects by one name
    CHECK(find(kText) == 0u);
    CHECK(FindVariable(nullptr, 0x200, kRva, kText) == 0u && FindVariable(code.data(), 6, kRva, kText) == 0u);

    alignas(8) uint8_t variable[kVariableSize]{};
    const uint64_t self = 0x181A9E810ull, name = 0x1801D3298ull;
    const auto put = [&](size_t at, const auto& value) { std::memcpy(variable + at, &value, sizeof(value)); };
    put(kName, name);
    put(kSelf, self);
    put(kValue, 1.0f);
    put(kWhole, int32_t(1));
    variable[kHasLeast] = variable[kHasMost] = 1;
    put(kLeast, 0.0015625f);
    put(kMost, 2.0f);
    CHECK(Variable(variable, self, name) && ScaleVariable(variable, self, name));
    CHECK(!Variable(variable, self + 8, name) && !Variable(variable, self, name + 1) && !Variable(nullptr, self, name));
    put(kValue, 0.5f);
    CHECK(!ScaleVariable(variable, self, name));    // the integer says something else
    put(kWhole, int32_t(0));
    CHECK(ScaleVariable(variable, self, name));
    put(kValue, 3.0f);
    put(kWhole, int32_t(3));
    CHECK(!ScaleVariable(variable, self, name));    // past its own limit
    put(kValue, 1.0f);
    put(kWhole, int32_t(1));
    variable[kHasMost] = 0;
    CHECK(!ScaleVariable(variable, self, name));

    CHECK(ValueOf(Stored(0.5f)) == 0.5f && Stored(0.5f) >> 32 == 0u && Stored(1.0f) >> 32 == 1u);
    CHECK(Asked(0.5) == 0.5f && Asked(1.0) == 0.0f && Asked(0.0) == 0.0f && Asked(0.1) == 0.0f);
    // The engine's own rounding of the size a mode asks for: a whole line, and the width of that.
    CHECK(std::lround(2160.0f * Asked(2.0 / 3.0)) == 1440 && std::lround(2160.0f * Asked(0.5)) == 1080);

    // Written once, put back when it is not wanted, and what the player sets in between is theirs.
    Hold hold;
    uint64_t now = Stored(1.0f), write = 0;
    CHECK(!hold.Next(now, 0.0f, write));
    CHECK(hold.Next(now, 0.5f, write) && write == Stored(0.5f));
    now = write;
    CHECK(!hold.Next(now, 0.5f, write));
    CHECK(hold.Next(now, 0.75f, write) && write == Stored(0.75f));      // another mode: the player's own stays 1
    now = write;
    CHECK(hold.Next(now, 0.0f, write) && write == Stored(1.0f));
    now = write;
    CHECK(!hold.Next(now, 0.0f, write) && hold.Next(now, 0.5f, write));
    now = Stored(0.9f);                                                  // set in the console meanwhile
    CHECK(hold.Next(now, 0.5f, write) && write == Stored(0.5f));
    now = write;
    CHECK(hold.Next(now, 0.0f, write) && write == Stored(0.9f));
    CHECK(hold.Next(now, 0.6f, write));
    CHECK(!hold.Next(Stored(0.8f), 0.0f, write));                        // or set, and the mode gone: it stays

    // The pass's constants at 2560x1440 of 3840x2160.
    float values[kPassFloats]{};
    const auto constants = [&](float x, float y, float width, float height) {
        values[0] = x / width;
        values[1] = y / height;
        values[14] = (width - 0.5f) / 3840.0f;
        values[15] = (height - 0.5f) / 2160.0f;
    };
    // partsize.1: they say how much of the target the scene fills, whatever the frame's draws ran through.
    const auto pass = [&] { return ReadPass(values, kPassFloats, 3840, 2160); };
    constants(0.4f, -0.3f, 2560.0f, 1440.0f);
    Pass seen = pass();
    CHECK(seen.found && Close(seen.offsetX * 2560.0f, 0.4, 1e-5) && Close(seen.offsetY * 1440.0f, -0.3, 1e-5));
    CHECK(seen.partWidth == 2560u && seen.partHeight == 1440u);
    // As the log of 27 Dec 2026 has them, in the frame that was taken for one at the full size.
    values[0] = -2.44141e-05f;
    values[1] = 7.43027e-05f;
    values[14] = 0.49987f;
    values[15] = 0.499769f;
    seen = pass();
    CHECK(seen.found && seen.partWidth == 1920u && seen.partHeight == 1080u);
    // Every whole percentage the dynamic mode may ask for, with the engine's rounding.
    for (int percent = 33; percent <= 100; ++percent) {
        const float height = float(std::lround(2160.0f * float(percent) / 100.0f)), width = float(std::lround(height * 16.0f / 9.0f));
        constants(0.2f, 0.1f, width, height);
        seen = pass();
        CHECK(seen.found && seen.partWidth == uint32_t(width) && seen.partHeight == uint32_t(height));
    }
    constants(0.1f, 0.1f, 2560.0f, 1080.0f);
    CHECK(!pass().found);               // not the target's shape
    constants(0.1f, 0.1f, 2560.4f, 1440.0f);
    CHECK(!pass().found);               // no whole number of pixels
    constants(0.1f, 0.1f, 4000.0f, 2250.0f);
    CHECK(!pass().found);               // more than there is
    constants(0.7f, 0.0f, 2560.0f, 1440.0f);
    CHECK(!pass().found);               // no offset within a pixel
    constants(0.1f, 0.1f, 2560.0f, 1440.0f);
    values[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!pass().found);
    values[0] = 0.0f;
    CHECK(pass().found && !ReadPass(values, 8, 3840, 2160).found && !ReadPass(values, kPassFloats, 0, 0).found);
}

// gameprofile.1: which reading an engine's games are expected to use (engine_motion.h).
void TestEngineMotion()
{
    using namespace scene_feed::engine_motion;
    CHECK(FamilyOf("unreal", "ue4", "") == Family::eUnreal4 && FamilyOf("unreal", "ue5", "") == Family::eUnreal5);
    CHECK(FamilyOf("unreal", "", "") == Family::eUnreal && FamilyOf("unreal", "ue3", "") == Family::eNone);
    CHECK(FamilyOf("unity", "mono", "built-in") == Family::eUnityBuiltIn && FamilyOf("unity", "mono", "urp") == Family::eNone);
    CHECK(FamilyOf("unity", "il2cpp", "") == Family::eNone && FamilyOf("", "", "") == Family::eNone && FamilyOf("godot", "", "") == Family::eNone);
    CHECK(FamilyOf("fromsoftware", "", "") == Family::eFromSoftware && FamilyOf("frostbite", "", "") == Family::eFrostbite);
    CHECK(FamilyOf("creation", "", "") == Family::eCreation && FamilyOf("dunia", "", "") == Family::eDunia);
    CHECK(FamilyOf("source", "respawn", "") == Family::eRespawn && FamilyOf("source", "", "") == Family::eNone && FamilyOf("source2", "", "") == Family::eNone);
    CHECK(OwnEncoding(Family::eRespawn) == Bias::eRespawn && OwnEncoding(Family::eDunia) == Bias::eDunia && OwnEncoding(Family::eUnreal4) == Bias::eNone);

    struct Expected { Family family; DXGI_FORMAT format; const char* name; };
    static constexpr Expected kExpected[] = {
        {Family::eUnreal4, DXGI_FORMAT_R16G16_UNORM, "unreal/ndc/x-/y+"},
        {Family::eUnreal4, DXGI_FORMAT_R16G16B16A16_UNORM, "unreal/ndc/x-/y+"},
        {Family::eUnreal5, DXGI_FORMAT_R16G16_UNORM, "unreal5/ndc/x-/y+"},
        {Family::eUnreal5, DXGI_FORMAT_R16G16B16A16_UNORM, "unreal5/ndc/x-/y+"},
        {Family::eUnreal, DXGI_FORMAT_R16G16_UNORM, "unreal/ndc/x-/y+"},
        {Family::eFromSoftware, DXGI_FORMAT_R16G16_FLOAT, "plain/height/x-/y-"},
        {Family::eUnityBuiltIn, DXGI_FORMAT_R16G16_FLOAT, "plain/uv/x-/y+/flip"},
        {Family::eFrostbite, DXGI_FORMAT_R16G16_FLOAT, "plain/ndc/x-/y+"},
        {Family::eCreation, DXGI_FORMAT_R16G16_FLOAT, "plain/uv/x+/y+"},
        {Family::eDunia, DXGI_FORMAT_R16G16_UNORM, "dunia/uv/x+/y+"},
        {Family::eDunia, DXGI_FORMAT_R8G8_UNORM, "dunia/uv/x+/y+"},
        {Family::eRespawn, DXGI_FORMAT_R16G16_FLOAT, "respawn/uv/x-/y-"},
    };
    for (const Expected& expected : kExpected)
    {
        Hypothesis usual, set[kMaxHypotheses];
        CHECK(UsualReading(expected.family, expected.format, usual));
        const uint32_t count = BuildHypotheses(expected.format, set, OwnEncoding(expected.family));
        const uint32_t index = IndexOf(set, count, usual);
        CHECK(index < count);
        char text[32]{};
        if (index < count) DescribeHypothesis(set[index], text, sizeof(text));
        CHECK(Same(text, expected.name));
    }
    // Unity's, against its camera's texture (stored upside down): what Subnautica's logs name.
    Hypothesis unity, set[kMaxHypotheses];
    CHECK(UsualReading(Family::eUnityBuiltIn, DXGI_FORMAT_R16G16_FLOAT, unity));
    const uint32_t count = BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, set);
    uint32_t map[kMaxHypotheses]{};
    CHECK(MirrorMap(set, count, map));
    char text[32]{};
    DescribeHypothesis(set[map[IndexOf(set, count, unity)]], text, sizeof(text));
    CHECK(Same(text, "plain/uv/x-/y-"));
    // Nothing is expected where nothing is known: no engine, a version that cannot be told, a target of another kind.
    Hypothesis none;
    CHECK(!UsualReading(Family::eNone, DXGI_FORMAT_R16G16_FLOAT, none));
    CHECK(!UsualReading(Family::eUnreal, DXGI_FORMAT_R16G16B16A16_UNORM, none));
    CHECK(!UsualReading(Family::eUnreal4, DXGI_FORMAT_R8G8_UNORM, none));
    CHECK(!UsualReading(Family::eUnreal5, DXGI_FORMAT_R16G16_FLOAT, none));
    CHECK(!UsualReading(Family::eFromSoftware, DXGI_FORMAT_R16G16_UNORM, none));
    CHECK(!UsualReading(Family::eDunia, DXGI_FORMAT_R16G16_FLOAT, none));
    CHECK(!UsualReading(Family::eRespawn, DXGI_FORMAT_R16G16_UNORM, none));
    // temporalvectors.1: Dunia's vectors by the pass that reads them, as Far Cry 5's log of 26 Dec 2026 lists it at 3840x2160.
    CHECK(FromTemporalPass(Family::eDunia) && !FromTemporalPass(Family::eNone) && !FromTemporalPass(Family::eUnreal4));
    const auto temporal = [](DXGI_FORMAT vectors, uint32_t width, uint32_t height, uintptr_t before, uint32_t pictureWidth,
                              uint32_t pictureHeight, uint32_t sceneWidth = 3840, uint32_t sceneHeight = 2160) {
        const PassRead reads[3] = {{1, width, height, vectors}, {before, width, height, vectors},
            {3, pictureWidth, pictureHeight, DXGI_FORMAT_R8G8B8A8_UNORM}};
        return TemporalVectors(reads, sceneWidth, sceneHeight);
    };
    CHECK(temporal(DXGI_FORMAT_R8G8_UNORM, 1920, 1080, 2, 3840, 2160) == 2 && temporal(DXGI_FORMAT_R8G8_UNORM, 3840, 2160, 2, 3840, 2160) == 1);
    CHECK(temporal(DXGI_FORMAT_R16G16_UNORM, 640, 360, 2, 1280, 720, 1280, 720) == 2);
    CHECK(temporal(DXGI_FORMAT_R8G8_UNORM, 1277, 719, 2, 2555, 1437, 2555, 1437) == 2);           // rounded either way
    CHECK(VectorPair({1, 8, 8, DXGI_FORMAT_R8G8_UNORM}, {2, 8, 8, DXGI_FORMAT_R8G8_UNORM})
        && !VectorPair({1, 8, 8, DXGI_FORMAT_R8G8_UNORM}, {2, 8, 4, DXGI_FORMAT_R8G8_UNORM})
        && !VectorPair({1, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM}, {2, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM}));
    CHECK(!temporal(DXGI_FORMAT_R8G8_UNORM, 1920, 1080, 1, 3840, 2160) && !temporal(DXGI_FORMAT_R8G8_UNORM, 1920, 1080, 0, 3840, 2160));
    CHECK(!temporal(DXGI_FORMAT_R8G8_UNORM, 960, 540, 2, 3840, 2160) && !temporal(DXGI_FORMAT_R8G8_UNORM, 1920, 1080, 2, 1920, 1080));
    CHECK(!temporal(DXGI_FORMAT_R8G8B8A8_UNORM, 1920, 1080, 2, 3840, 2160) && !temporal(DXGI_FORMAT_R8G8_UNORM, 1920, 1080, 2, 3840, 2160, 0, 0));
    CHECK(IndexOf(nullptr, 4, unity) == 4u);
    // Creation Engine's normals are in a velocity's format; its vectors are not in that one.
    CHECK(NeverVelocity(Family::eCreation, DXGI_FORMAT_R16G16_UNORM) && !NeverVelocity(Family::eCreation, DXGI_FORMAT_R16G16_FLOAT));
    CHECK(!NeverVelocity(Family::eUnreal4, DXGI_FORMAT_R16G16_UNORM) && !NeverVelocity(Family::eNone, DXGI_FORMAT_R16G16_UNORM));
}

void TestAuditProves()
{
    Audit audit;
    CHECK(audit.State() == AuditState::eLearning && audit.Pairs() == 0u && audit.Skipped() == 0u && audit.Losses() == 0u);
    CHECK(audit.BestRatio() == 1.0 && audit.NoDataShare() == 0.0);
    // Not started: nothing is counted.
    CHECK(audit.Add(Pair(4000, 10.0, 0, 0.4)) == AuditState::eLearning);
    CHECK(audit.Pairs() == 0u && audit.Skipped() == 0u);

    audit.Start(12);
    AuditPair moving = Pair(4000, 10.0, 7, 0.45);
    moving.noData = 1000;
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(moving) == AuditState::eLearning);
    CHECK(audit.Best() == 7u && audit.Pairs() == kMinAuditPairs - 1);
    CHECK(audit.Add(moving) == AuditState::eProven);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 7u && audit.Pairs() == kMinAuditPairs);
    // 1000 grid points left out beside 4000 compared: a fifth of the grid held nothing.
    CHECK(Close(audit.BestRatio(), 0.45) && Close(audit.NoDataShare(), 0.2));
    CHECK(audit.Skipped() == 0u && audit.Losses() == 0u);

    // The share of "nothing moved" that proves: exactly kProvenRatio does, a little more does not. The other readings
    // cost 0.8, within kDominantMargin of it, so the ratio alone decides (Dominant does not).
    static_assert(kProvenRatio == 0.72);
    AuditPair edge = Pair(4000, 25.0, 3, 1.0, 0.8);
    CHECK(edge.still == 100000u);
    edge.warped[3] = 72000;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(edge);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 3u);
    edge.warped[3] = 72001;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(edge);
    CHECK(audit.State() == AuditState::eLearning && audit.Best() == 3u);

    // Start reads at most kMaxHypotheses sums, and only as many as it was started with.
    audit.Start(kMaxHypotheses + 4);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, kMaxHypotheses - 1, 0.3));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == kMaxHypotheses - 1);
    audit.Start(4);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 9, 0.1, 1.0));
    CHECK(audit.State() == AuditState::eLearning && audit.Best() == 0u && audit.BestRatio() == 1.0);

    // Dominant: over the ratio, but the cheapest in every pair, under kDominantRatio, and every other reading at least
    // kDominantMargin times as dear (Subnautica, 14 Nov: 0.748 against 0.97 and more) is proven at kMinAuditPairs.
    static_assert(kDominantRatio == 0.85 && kDominantMargin == 1.2 && kDominantWinShare == 0.9);
    audit.Start(12);
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.75, 0.97)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.75, 0.97)) == AuditState::eProven);
    CHECK(audit.Best() == 5u && audit.Pairs() == kMinAuditPairs && Close(audit.BestRatio(), 0.75));
    // Another reading within kDominantMargin: not dominant, and over the ratio it is rejected in the end.
    audit.Start(12);
    for (uint32_t pair = 1; pair < kRejectAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.75, 0.88)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.75, 0.88)) == AuditState::eRejected);
    // Over kDominantRatio: not dominant either, however clear the margin.
    audit.Start(12);
    for (uint32_t pair = 1; pair < kRejectAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.86, 1.2)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 0.86, 1.2)) == AuditState::eRejected);
    // The cheapest in fewer than nine pairs in ten: not dominant.
    audit.Start(12);
    for (uint32_t index = 0; index < kRejectAuditPairs; ++index)
    {
        AuditPair pair = Pair(4000, 10.0, 5, 0.75, 1.0);
        if (index % 5 == 0) pair.warped[6] = pair.still / 2;   // another reading cheapest in one pair in five
        audit.Add(pair);
    }
    CHECK(audit.State() == AuditState::eRejected && audit.Best() == 5u);
}

void TestAuditStillFrames()
{
    Audit audit;
    audit.Start(12);
    // A picture that barely moved says nothing, however well a hypothesis does on it.
    for (uint32_t pair = 0; pair < 100; ++pair)
        CHECK(audit.Add(Pair(4000, 1.0, 7, 0.1)) == AuditState::eLearning);
    CHECK(audit.Pairs() == 0u && audit.Skipped() == 100u && audit.BestRatio() == 1.0);
    // Nor do too few points.
    CHECK(audit.Add(Pair(kMinAuditSamples - 1, 10.0, 7, 0.1)) == AuditState::eLearning);
    CHECK(audit.Pairs() == 0u && audit.Skipped() == 101u);
    // Both floors are met by exactly their values.
    const AuditPair atFloor = Pair(kMinAuditSamples, kMinStillCost, 7, 0.1);
    CHECK(atFloor.still == 3000u);
    CHECK(audit.Add(atFloor) == AuditState::eLearning);
    CHECK(audit.Pairs() == 1u && audit.Skipped() == 101u && audit.Best() == 7u);
    AuditPair under = atFloor;
    under.still -= 1;
    audit.Add(under);
    CHECK(audit.Pairs() == 1u && audit.Skipped() == 102u);
}

void TestAuditRejects()
{
    // No hypothesis gets under the ratio, nor clear of the others: the texture is not velocity in any reading tested.
    Audit audit;
    audit.Start(16);
    for (uint32_t pair = 1; pair < kRejectAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0)) == AuditState::eRejected);
    CHECK(audit.Pairs() == kRejectAuditPairs && audit.Best() == 3u && Close(audit.BestRatio(), 0.95));
    // No pair brings a rejected texture back: only time does (Rest), or a new start.
    CHECK(audit.Add(Pair(4000, 10.0, 3, 0.1)) == AuditState::eRejected);
    CHECK(audit.Pairs() == kRejectAuditPairs);
    audit.Start(16);
    CHECK(audit.State() == AuditState::eLearning && audit.Pairs() == 0u);

    // Cheap in total, but the cheapest in only half of the pairs: not a decoding either.
    audit.Start(12);
    for (uint32_t index = 0; index < kRejectAuditPairs; ++index)
    {
        AuditPair pair = Pair(4000, 10.0, 1, 0.9, 1.2);
        pair.warped[0] = index % 2 ? pair.still : pair.still / 10;
        audit.Add(pair);
        CHECK(audit.State() != AuditState::eProven);
    }
    CHECK(audit.State() == AuditState::eRejected && audit.Best() == 0u);
    CHECK(audit.BestRatio() <= kProvenRatio);

    // A late start is still proven: the pairs before it only delay it.
    audit.Start(12);
    for (uint32_t pair = 0; pair < 20; ++pair)
        audit.Add(Pair(4000, 10.0, 4, 1.0, 1.0));
    CHECK(audit.State() == AuditState::eLearning);
    uint32_t pairs = 20;
    while (audit.State() == AuditState::eLearning && pairs < kRejectAuditPairs)
    {
        audit.Add(Pair(4000, 10.0, 4, 0.1, 1.0));
        ++pairs;
    }
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 4u && pairs < kRejectAuditPairs);
}

void TestAuditLosesProof()
{
    Audit audit;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 5, 0.4));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 5u);

    // Still frames are no part of a watch window.
    for (uint32_t pair = 0; pair < 3 * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 0.5, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Skipped() == 3 * kWatchWindowPairs);
    // Windows in which it still predicts keep the proof, and add nothing to what proved it.
    for (uint32_t pair = 0; pair < 2 * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.5)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Pairs() == kMinAuditPairs && Close(audit.BestRatio(), 0.4));
    // One bad pair in a good window does not lose it.
    for (uint32_t pair = 1; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.4)) == AuditState::eProven);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 1.5)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Windows() == 3u && Close(audit.WatchRatio(), (7 * 0.4 + 1.5) / 8));
    // A slow turn through animated scenery: the reading still beats "nothing moved", if narrowly, and keeps its proof
    // (alpha.2 dropped right readings at 0.95).
    for (uint32_t pair = 0; pair < 2 * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.98)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Windows() == 5u && Close(audit.WatchRatio(), 0.98));

    // The cost is back at "nothing moved": after kLostWindows windows in a row the proof is gone and learning starts
    // from nothing.
    for (uint32_t pair = 1; pair < kLostWindows * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eLearning);
    CHECK(audit.Losses() == 1u && audit.Pairs() == 0u && audit.BestRatio() == 1.0 && Close(audit.WatchRatio(), 1.0));
    CHECK(audit.Held() && audit.HeldBest() == 5u);

    // What the texture holds now can be proven in turn; the loss stays counted.
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 2, 0.3)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, 2, 0.3)) == AuditState::eProven);
    CHECK(audit.Best() == 2u && audit.Losses() == 1u);
    // A second loss; the reading held is the one proven last.
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 2, 1.2));
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 2u && audit.HeldBest() == 2u);
}

// A proof carried to the velocity texture made again at another size: proven at once, kept while the picture bears
// it out, and lost as any proof is when it does not.
void TestAuditCarry()
{
    Audit audit;
    audit.Carry(12, nullptr, 5, true);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 5u && audit.FlipKnown() && audit.Pairs() == 0u);
    CHECK(audit.Losses() == 0u && audit.Windows() == 0u);
    for (uint32_t pair = 0; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.4)) == AuditState::eProven);
    CHECK(audit.Windows() == 1u && Close(audit.WatchRatio(), 0.4));
    // The picture says otherwise: gone after kLostWindows windows, and learning starts from nothing.
    for (uint32_t pair = 1; pair < kLostWindows * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 2, 0.3)) == AuditState::eProven);
    CHECK(audit.Add(Pair(4000, 10.0, 2, 0.3)) == AuditState::eLearning);
    CHECK(audit.Losses() == 1u && audit.Pairs() == 0u && audit.Held() && audit.HeldBest() == 5u);
    // A reading the set does not have: a plain start.
    audit.Carry(4, nullptr, 9, true);
    CHECK(audit.State() == AuditState::eLearning && audit.Best() == 0u);
    // A way up not settled yet stays open after the carry, as it was.
    audit.Carry(12, nullptr, 3, false);
    CHECK(audit.State() == AuditState::eProven && audit.FlipOpen() && !audit.FlipKnown());
}

// Elden Ring, 24 Nov 2026: switching HDR in the menu changed the whole picture's brightness between two frames. One
// window like that no longer drops the proof; two in a row do, and learning again then takes the reading held before
// back on kReprovenRatio when the picture makes it the best again (0.741 and 0.782 there). Any other reading, and a
// fresh texture, still need kProvenRatio or dominance.
AuditPair CloseCall(uint32_t right, double rightRatio, uint32_t runnerUp, double runnerUpRatio)
{
    AuditPair pair = Pair(4000, 10.0, right, rightRatio);
    pair.warped[runnerUp] = static_cast<uint64_t>(static_cast<double>(pair.still) * runnerUpRatio);
    return pair;
}

void TestAuditReproves()
{
    Audit audit;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 5, 0.4));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 5u && !audit.Held());
    // One window at "nothing moved" (the HDR switch): the proof stays.
    for (uint32_t pair = 0; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Windows() == 1u && Close(audit.WatchRatio(), 1.0));
    // A good window between two bad ones: never two in a row.
    for (uint32_t pair = 0; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 0.4)) == AuditState::eProven);
    for (uint32_t pair = 0; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u && audit.Windows() == 3u);
    // The second bad window in a row: lost, with the reading held.
    for (uint32_t pair = 1; pair < kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eProven);
    CHECK(audit.Add(Pair(4000, 10.0, 5, 1.0)) == AuditState::eLearning);
    CHECK(audit.Losses() == 1u && audit.Held() && audit.HeldBest() == 5u);
    // Learning again: the held reading is the best at 0.78, over kProvenRatio and not dominant (a partner-like reading
    // at 0.85): proven again after kMinAuditPairs.
    for (uint32_t pair = 1; pair < kMinAuditPairs; ++pair)
        CHECK(audit.Add(CloseCall(5, 0.78, 6, 0.85)) == AuditState::eLearning);
    CHECK(audit.Add(CloseCall(5, 0.78, 6, 0.85)) == AuditState::eProven);
    CHECK(audit.Best() == 5u && audit.Losses() == 1u);
    // Over the looser bar too: not proven, and rejected in the end.
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 5, 1.0));
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 2u);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
        audit.Add(CloseCall(5, 0.9, 6, 0.95));
    CHECK(audit.State() == AuditState::eRejected);

    // Another reading than the one held is held to the usual bar.
    Audit other;
    other.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        other.Add(Pair(4000, 10.0, 5, 0.4));
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        other.Add(Pair(4000, 10.0, 5, 1.0));
    CHECK(other.State() == AuditState::eLearning && other.HeldBest() == 5u);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
        other.Add(CloseCall(2, 0.78, 3, 0.85));
    CHECK(other.State() == AuditState::eRejected);

    // A fresh texture holds nothing: the usual bar.
    Audit fresh;
    fresh.Start(12);
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
        fresh.Add(CloseCall(5, 0.78, 6, 0.85));
    CHECK(fresh.State() == AuditState::eRejected && !fresh.Held());

    // A reading carried over from an earlier run (LearnedMotion) and lost is held the same way.
    Audit carried;
    carried.Carry(12, nullptr, 5, false);
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        carried.Add(Pair(4000, 10.0, 5, 1.0));
    CHECK(carried.State() == AuditState::eLearning && carried.Held() && carried.HeldBest() == 5u);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        carried.Add(CloseCall(5, 0.74, 6, 0.81));
    CHECK(carried.State() == AuditState::eProven && carried.Best() == 5u);
}

void TestAuditRetries()
{
    Audit audit;
    audit.Start(12);
    CHECK(!audit.Rest() && audit.Rejections() == 0u);     // nothing to wait for while learning
    for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0));   // neither under the ratio nor dominant
    CHECK(audit.State() == AuditState::eRejected && audit.Rejections() == 1u);
    for (uint32_t frame = 1; frame < kRetryFrames; ++frame)
        CHECK(!audit.Rest());
    CHECK(audit.State() == AuditState::eRejected);
    CHECK(audit.Rest());
    CHECK(audit.State() == AuditState::eLearning && audit.Pairs() == 0u && audit.Rejections() == 1u && audit.BestRatio() == 1.0);
    // The first second of movement was a fade: this time the texture is proven.
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, 3, 0.4));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 3u && !audit.Rest());

    // Rejected again and again: the wait doubles, up to kRetryFramesMax.
    audit.Start(12);
    uint32_t expected = kRetryFrames;
    for (uint32_t round = 0; round < 6; ++round)
    {
        for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair)
            audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0));   // neither under the ratio nor dominant
        CHECK(audit.State() == AuditState::eRejected && audit.Rejections() == round + 1);
        uint32_t frames = 1;
        while (!audit.Rest() && frames < 2 * kRetryFramesMax)
            ++frames;
        CHECK(frames == expected);
        expected = std::min(expected * 2, kRetryFramesMax);
    }
    CHECK(expected == kRetryFramesMax);
}

// FSR 2 built into an engine, read from its passes' constants.
void TestFsr2Constants()
{
    float v[64]{};
    const auto whole = [&](uint32_t at, uint32_t value) { std::memcpy(v + at, &value, sizeof(value)); };
    // 2.1 and later.
    whole(0, 1706); whole(1, 960); whole(2, 1706); whole(3, 960); whole(4, 2560); whole(5, 1440);
    v[16] = -0.375f; v[17] = -0.0556f; v[18] = 1.0f; v[19] = -1.0f; v[20] = 1706.0f / 2560.0f; v[21] = 960.0f / 1440.0f;
    Fsr2Constants read = ReadFsr2(v, 32, 1706, 960, 2560, 1440);
    CHECK(read.found && read.layout == 21 && read.renderWidth == 1706 && read.jitterX == -0.375f && read.scaleY == -1.0f);
    CHECK(!ReadFsr2(v, 21, 1706, 960, 2560, 1440).found && !ReadFsr2(nullptr, 32, 1706, 960, 2560, 1440).found);
    CHECK(!ReadFsr2(v, 32, 1706, 960, 3840, 2160).found);
    // A scene drawn into part of its textures (dynamic resolution).
    whole(0, 1280); whole(1, 720); v[20] = v[21] = 0.5f;
    read = ReadFsr2(v, 32, 1706, 960, 2560, 1440);
    CHECK(read.found && read.renderWidth == 1280 && read.renderHeight == 720);
    v[16] = 3.0f;                                          // no offset is that large
    CHECK(!ReadFsr2(v, 32, 1706, 960, 2560, 1440).found);
    // 2.0.
    std::memset(v, 0, sizeof(v));
    whole(0, 1706); whole(1, 960); whole(2, 2560); whole(3, 1440);
    v[8] = 1.0f / 2560; v[9] = 1.0f / 1440; v[10] = 0.25f; v[11] = 0.1f; v[22] = 0.5f; v[23] = -0.5f; v[24] = 1706.0f / 2560.0f; v[25] = 960.0f / 1440.0f;
    read = ReadFsr2(v, 40, 1706, 960, 2560, 1440);
    CHECK(read.found && read.layout == 20 && read.jitterX == 0.25f && read.scaleX == 0.5f);
    // An order of the engine's own: only with an offset that is one of FSR's.
    std::memset(v, 0, sizeof(v));
    v[5] = Halton(4, 2) - 0.5f; v[6] = -(Halton(4, 3) - 0.5f); v[12] = 1.0f / 1706; v[13] = 1.0f / 960; v[14] = 1706.0f / 2560.0f; v[15] = 960.0f / 1440.0f;
    read = ReadFsr2(v, 40, 1706, 960, 2560, 1440);
    CHECK(read.found && !read.layout && read.jitterX == v[5] && read.jitterY == v[6] && read.scaleX == v[12]);
    v[5] = 0.2222f;
    CHECK(!ReadFsr2(v, 40, 1706, 960, 2560, 1440).found);
}

// motionkeep.3: a texture whose kind of vectors was proven before gets its next chance soon, however often it is rejected,
// and is held to the looser bar; the change between the game's vectors and the picture camera is a handover.
void TestAuditHeld()
{
    const auto reject = [](Audit& audit) {
        for (uint32_t pair = 0; pair < kRejectAuditPairs; ++pair) audit.Add(Pair(4000, 10.0, 3, 0.95, 1.0));
    };
    const auto wait = [](Audit& audit) {
        uint32_t frames = 1;
        while (!audit.Rest() && frames < 2 * kRetryFramesMax) ++frames;
        return frames;
    };
    // Proven, lost and rejected on the same texture.
    Audit audit;
    audit.Start(12);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair) audit.Add(Pair(4000, 10.0, 5, 0.4));
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair) audit.Add(Pair(4000, 10.0, 5, 1.0));
    CHECK(audit.State() == AuditState::eLearning && audit.Held());
    for (uint32_t round = 0; round < 3; ++round)
    {
        reject(audit);
        CHECK(audit.State() == AuditState::eRejected && wait(audit) == kRetryHeldFrames);
    }
    // Proven on the texture before this one.
    Audit next;
    next.Start(12);
    next.Hold(5);
    CHECK(next.State() == AuditState::eLearning && next.Held() && next.HeldBest() == 5u);
    reject(next);
    CHECK(next.State() == AuditState::eRejected && wait(next) == kRetryHeldFrames);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair) next.Add(CloseCall(5, 0.78, 6, 0.85));
    CHECK(next.State() == AuditState::eProven && next.Best() == 5u);
    // Out of range: nothing is held, and the usual wait stands.
    Audit none;
    none.Start(12);
    none.Hold(12);
    none.Hold(UINT32_MAX);
    CHECK(!none.Held());
    reject(none);
    CHECK(wait(none) == kRetryFrames);

    CHECK(MotionHandover(MotionSource::eVelocity, MotionSource::ePicture));
    CHECK(MotionHandover(MotionSource::ePicture, MotionSource::eVelocity));
    CHECK(!MotionHandover(MotionSource::eZero, MotionSource::ePicture) && !MotionHandover(MotionSource::eVelocity, MotionSource::eNone));
}

void TestAuditWayUp()
{
    Hypothesis list[kMaxHypotheses];
    const uint32_t count = BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, list);
    CHECK(count == 32u);
    // Subnautica's reading: uv, x-, y+, rows mirrored. Its partners are the upright uv x- readings, 1 and 3.
    const uint32_t right = 19, partner = 1;

    // The picture tells them apart from the start: which way up the texture is comes with the proof.
    Audit audit;
    audit.Start(count, list);
    CHECK(!audit.FlipKnown() && !audit.FlipOpen());
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, right, 0.5));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == right && audit.FlipKnown() && !audit.FlipOpen());
    CHECK(audit.Turns() == 0u && Close(audit.Ratio(right), 0.5) && Close(audit.Ratio(partner), 1.1) && audit.Wins(right) == kMinAuditPairs);
    CHECK(audit.Ratio(count) == 1.0 && audit.Wins(count) == 0u);

    // A camera that only turns left and right: an upright partner costs the same, and the earlier reading is taken.
    AuditPair alike = Pair(4000, 10.0, right, 0.5);
    alike.warped[partner] = alike.warped[right];
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(alike);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == partner && !audit.FlipKnown() && audit.FlipOpen());
    // More of the same settles nothing, and loses nothing.
    for (uint32_t pair = 0; pair < 3 * kOpenWindowPairs; ++pair)
        CHECK(audit.Add(alike) == AuditState::eProven);
    CHECK(audit.Best() == partner && audit.FlipOpen() && audit.Turns() == 0u && audit.Losses() == 0u);
    // The first steps forward do: the mirrored reading is far the cheaper one, and takes over without a new proof.
    uint32_t pairs = 0;
    while (audit.FlipOpen() && pairs < kOpenWindowPairs)
    {
        CHECK(audit.Add(Pair(4000, 10.0, right, 0.4)) == AuditState::eProven);
        ++pairs;
    }
    CHECK(audit.Best() == right && audit.FlipKnown() && audit.Turns() == 1u && audit.Losses() == 0u);
    CHECK(pairs < kOpenWindowPairs / 2);

    // An upright texture proven on such a turn stays as it is, and is known once its partners fall behind.
    AuditPair upright = Pair(4000, 10.0, 3, 0.5);
    upright.warped[19] = upright.warped[3];
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(upright);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 3u && audit.FlipOpen());
    for (uint32_t pair = 1; pair < kMinOpenPairs; ++pair)
    {
        audit.Add(Pair(4000, 10.0, 3, 0.4));
        CHECK(audit.FlipOpen());     // nothing is settled on fewer pairs than kMinOpenPairs
    }
    audit.Add(Pair(4000, 10.0, 3, 0.4));
    CHECK(audit.Best() == 3u && audit.FlipKnown() && audit.Turns() == 0u);

    // Without the set nothing has partners: known with the proof, as before mirrored readings existed.
    audit.Start(count);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(alike);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == partner && audit.FlipKnown());

    // A proof that is lost takes the way up with it.
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, right, 0.5));
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        audit.Add(Pair(4000, 10.0, right, 1.2));
    CHECK(audit.State() == AuditState::eLearning && audit.Losses() == 1u && !audit.FlipKnown() && !audit.FlipOpen());
}

OrientSums Edges(uint32_t stored, double storedStep, uint32_t mirrored, double mirroredStep)
{
    OrientSums sums;
    sums.edges[0] = stored;
    sums.steps[0] = static_cast<uint32_t>(storedStep * stored);
    sums.edges[1] = mirrored;
    sums.steps[1] = static_cast<uint32_t>(mirroredStep * mirrored);
    return sums;
}

// floor.2: a reading against the image turned over (MirrorMap), and the audit and the edges' votes turned with it.
int IndexOf(const Hypothesis* list, uint32_t count, const char* name)
{
    for (uint32_t index = 0; index < count; ++index)
    {
        char text[32]{};
        DescribeHypothesis(list[index], text, sizeof(text));
        if (Same(text, name)) return int(index);
    }
    return -1;
}

// heightunits.1: vectors in heights of the picture (Elden Ring).
void TestHeightReading()
{
    Hypothesis list[kMaxHypotheses];
    const uint32_t count = BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, list);
    const int height = IndexOf(list, count, "plain/height/x-/y-"), ndc = IndexOf(list, count, "plain/ndc/x-/y-");
    CHECK(height >= 0 && ndc >= 0);
    // Four pixels left and three up at 2560 x 1440, as the game stores them, by both: 8/9 of it across and half of it down.
    float x = 0.0f, y = 0.0f;
    DecodeValue(DecodeOf(list[height], 2560, 1440), 4.0f / 1440.0f, 3.0f / 1440.0f, x, y);
    CHECK(Close(x, -4.0) && Close(y, -3.0));
    DecodeValue(DecodeOf(list[ndc], 2560, 1440), 4.0f / 1440.0f, 3.0f / 1440.0f, x, y);
    CHECK(Close(x, -4.0 * 8.0 / 9.0) && Close(y, -1.5));

    // A turn to the side cannot tell them, and the wrong one may come out the cheapest: proven, and left open.
    const auto pair = [&](double costHeight, double costNdc) {
        AuditPair made = Pair(4000, 10.0, uint32_t(height), costHeight);
        made.warped[ndc] = uint64_t(costNdc * double(made.still));
        return made;
    };
    Audit audit;
    audit.Start(count, list);
    for (uint32_t at = 0; at < kMinAuditPairs; ++at) audit.Add(pair(0.505, 0.5));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == uint32_t(ndc) && audit.FlipOpen());
    for (uint32_t at = 0; at < 3 * kOpenWindowPairs; ++at) audit.Add(pair(0.505, 0.5));
    CHECK(audit.Best() == uint32_t(ndc) && audit.FlipOpen() && !audit.Turns());
    // The first look up or down does, without a new proof.
    uint32_t pairs = 0;
    for (; audit.FlipOpen() && pairs < kOpenWindowPairs; ++pairs) CHECK(audit.Add(pair(0.4, 0.8)) == AuditState::eProven);
    CHECK(audit.Best() == uint32_t(height) && audit.FlipKnown() && audit.Turns() == 1u && !audit.Losses() && pairs < kOpenWindowPairs / 2);
    // A game that does store NDC keeps it.
    audit.Start(count, list);
    for (uint32_t at = 0; at < kMinAuditPairs; ++at) audit.Add(pair(0.52, 0.5));
    for (uint32_t at = 0; at < kMinOpenPairs; ++at) audit.Add(pair(0.8, 0.4));
    CHECK(audit.Best() == uint32_t(ndc) && audit.FlipKnown() && !audit.Turns());
    // The cousin close behind does not keep a reading that is clearly the best of all others from being proven (Dominant).
    audit.Start(count, list);
    for (uint32_t at = 0; at < kMinAuditPairs; ++at) audit.Add(pair(0.84, 0.8));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == uint32_t(ndc));

    // The set of a game that declares its scale has every reading's counterpart still (MirrorMap), and none in heights.
    Hypothesis declared[kMaxHypotheses];
    const uint32_t many = BuildDeclaredHypotheses(DXGI_FORMAT_R16G16_FLOAT, 1920.0f, 1080.0f, declared);
    uint32_t map[kMaxHypotheses]{};
    CHECK(many == 32u && MirrorMap(declared, many, map) && IndexOf(declared, many, "plain/height/x-/y-") < 0);
}

void TestMirrorReadings()
{
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UNORM})
    {
        Hypothesis list[kMaxHypotheses];
        const uint32_t count = BuildHypotheses(format, list);
        uint32_t map[kMaxHypotheses]{};
        CHECK(count == 32u && MirrorMap(list, count, map));
        for (uint32_t index = 0; index < count; ++index)
        {
            // Its own counterpart's counterpart, never itself, the same encoding and units, the other Y and way up.
            CHECK(map[index] < count && map[map[index]] == index && map[index] != index);
            CHECK(list[map[index]].bias == list[index].bias && list[map[index]].units == list[index].units
                && list[map[index]].signX == list[index].signX && list[map[index]].signY == -list[index].signY
                && list[map[index]].flipped != list[index].flipped);
        }
        // A set without the counterparts: no map.
        CHECK(!MirrorMap(list, 4, map) && !MirrorMap(nullptr, count, map) && !MirrorMap(list, 0, map));
    }

    Hypothesis list[kMaxHypotheses];
    const uint32_t count = BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT, list);
    uint32_t map[kMaxHypotheses]{};
    CHECK(MirrorMap(list, count, map));
    // Subnautica, 5 Dec 2026: against the camera's texture and against the presented frame.
    const int camera = IndexOf(list, count, "plain/uv/x-/y-"), screen = IndexOf(list, count, "plain/uv/x-/y+/flip");
    CHECK(camera >= 0 && screen >= 0 && map[camera] == uint32_t(screen) && map[screen] == uint32_t(camera));

    // A proof turns with the image: proven, the way up as sure as before, the ratio the counterpart's now.
    Audit audit;
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair)
        audit.Add(Pair(4000, 10.0, uint32_t(screen), 0.5));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == uint32_t(screen) && audit.FlipKnown());
    audit.Mirror(map);
    CHECK(audit.State() == AuditState::eProven && audit.Best() == uint32_t(camera) && audit.FlipKnown());
    CHECK(Close(audit.Ratio(uint32_t(camera)), 0.5) && Close(audit.Ratio(uint32_t(screen)), 1.1));
    CHECK(audit.Wins(uint32_t(camera)) == kMinAuditPairs && audit.Wins(uint32_t(screen)) == 0u);
    // The watch goes on against the new image: the counterpart holds where the picture bears it out.
    for (uint32_t pair = 0; pair < 4 * kWatchWindowPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, uint32_t(camera), 0.5)) == AuditState::eProven);
    CHECK(audit.Losses() == 0u);

    // Learning turns too: half the pairs before, half after, one proof at the counterpart.
    audit.Start(count, list);
    for (uint32_t pair = 0; pair < kMinAuditPairs / 2; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, uint32_t(screen), 0.5)) == AuditState::eLearning);
    audit.Mirror(map);
    CHECK(audit.State() == AuditState::eLearning && audit.Best() == uint32_t(camera) && audit.Pairs() == kMinAuditPairs / 2);
    for (uint32_t pair = kMinAuditPairs / 2; pair + 1 < kMinAuditPairs; ++pair)
        CHECK(audit.Add(Pair(4000, 10.0, uint32_t(camera), 0.5)) == AuditState::eLearning);
    CHECK(audit.Add(Pair(4000, 10.0, uint32_t(camera), 0.5)) == AuditState::eProven);
    CHECK(audit.Best() == uint32_t(camera) && audit.Wins(uint32_t(camera)) == kMinAuditPairs);
    // A reading held across a loss turns as well (the looser bar is for the counterpart).
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair)
        audit.Add(Pair(4000, 10.0, uint32_t(camera), 1.2, 1.2));
    CHECK(audit.State() == AuditState::eLearning && audit.Held() && audit.HeldBest() == uint32_t(camera));
    audit.Mirror(map);
    CHECK(audit.Held() && audit.HeldBest() == uint32_t(screen));
    // Not started, or no map: nothing changes.
    Audit empty;
    empty.Mirror(map);
    CHECK(empty.State() == AuditState::eLearning && empty.Best() == 0u);
    audit.Mirror(nullptr);
    CHECK(audit.HeldBest() == uint32_t(screen));

    // The edges' votes: the verdict turns over, the counts change places.
    Orientation orientation;
    OrientSums upright{};
    upright.edges[0] = upright.edges[1] = kMinOrientEdges;
    upright.steps[0] = 30 * kMinOrientEdges;
    upright.steps[1] = 10 * kMinOrientEdges;
    for (uint32_t vote = 0; vote < kMinOrientVotes; ++vote)
        orientation.Add(upright);
    CHECK(orientation.Verdict() == Orient::eUpright && orientation.Votes(false) == kMinOrientVotes && orientation.Votes(true) == 0u);
    orientation.Mirror();
    CHECK(orientation.Verdict() == Orient::eFlipped && orientation.Votes(true) == kMinOrientVotes && orientation.Votes(false) == 0u);
    orientation.Mirror();
    CHECK(orientation.Verdict() == Orient::eUpright);
    Orientation unknown;
    unknown.Mirror();
    CHECK(unknown.Verdict() == Orient::eUnknown);
}

// floor.2: the scene event given up, and tried again.
void TestSceneGiveUp()
{
    SceneGiveUp scene;
    CHECK(!scene.Off() && !scene.Retrying() && scene.Wait() == kSceneRetryFrames);
    // Nothing to try again while it is on.
    CHECK(scene.Retry(DlssMode::eDlaa, 0) == nullptr);
    for (uint32_t miss = 1; miss < kSceneUnshownLimit; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eDlaa, 1));
    // A shown frame starts the count again.
    CHECK(!scene.Shown(true, DlssMode::eDlaa, 1) && scene.Unshown() == 0u);
    for (uint32_t miss = 1; miss < kSceneUnshownLimit; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eDlaa, 1));
    CHECK(scene.Shown(false, DlssMode::eDlaa, 1) && scene.Off() && scene.GivenUp() == 1u);

    // The same mode and camera: tried again only after the wait.
    for (uint32_t event = 1; event < kSceneRetryFrames; ++event)
        CHECK(scene.Retry(DlssMode::eDlaa, 1) == nullptr);
    const char* why = scene.Retry(DlssMode::eDlaa, 1);
    CHECK(why && Same(why, "wait") && !scene.Off() && scene.Retrying() && scene.Retries() == 1u);
    // A retry is given up sooner, and the next wait is twice as long.
    for (uint32_t miss = 1; miss < kSceneRetryUnshown; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eDlaa, 1));
    CHECK(scene.Shown(false, DlssMode::eDlaa, 1) && scene.Off() && scene.Wait() == 2 * kSceneRetryFrames && scene.GivenUp() == 2u);
    for (uint32_t event = 1; event < 2 * kSceneRetryFrames; ++event)
        CHECK(scene.Retry(DlssMode::eDlaa, 1) == nullptr);
    CHECK(scene.Retry(DlssMode::eDlaa, 1) != nullptr);
    for (uint32_t miss = 0; miss < kSceneRetryUnshown; ++miss)
        scene.Shown(false, DlssMode::eDlaa, 1);
    CHECK(scene.Off() && scene.Wait() == 4 * kSceneRetryFrames);

    // Another camera (a scene loaded a new main camera): at once, as a retry.
    why = scene.Retry(DlssMode::eDlaa, 2);
    CHECK(why && Same(why, "camera") && scene.Retrying());
    // It works there: the wait is back to the first one, and misses count to the full limit again.
    CHECK(!scene.Shown(true, DlssMode::eDlaa, 2) && !scene.Retrying() && scene.Wait() == kSceneRetryFrames);
    for (uint32_t miss = 1; miss < kSceneUnshownLimit; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eDlaa, 2));
    CHECK(scene.Shown(false, DlssMode::eDlaa, 2) && scene.Off());

    // Another mode in the menu: at once, a fresh start with the full limit.
    why = scene.Retry(DlssMode::eQuality, 2);
    CHECK(why && Same(why, "mode") && !scene.Off() && !scene.Retrying());
    for (uint32_t miss = 1; miss < kSceneUnshownLimit; ++miss)
        CHECK(!scene.Shown(false, DlssMode::eQuality, 2));
    CHECK(scene.Shown(false, DlssMode::eQuality, 2));

    // The wait doubles up to kSceneRetryFramesMax and no further.
    SceneGiveUp longer;
    for (uint32_t miss = 0; miss < kSceneUnshownLimit; ++miss)
        longer.Shown(false, DlssMode::eDlaa, 0);
    for (int round = 0; round < 8; ++round)
    {
        uint32_t events = 0;
        while (!longer.Retry(DlssMode::eDlaa, 0) && events < 2 * kSceneRetryFramesMax) ++events;
        CHECK(events + 1 <= kSceneRetryFramesMax);
        for (uint32_t miss = 0; miss < kSceneRetryUnshown; ++miss)
            longer.Shown(false, DlssMode::eDlaa, 0);
    }
    CHECK(longer.Off() && longer.Wait() == kSceneRetryFramesMax);
}

// optiupscale.3: on OptiScaler's route the ratio its menu asks for sets the render size, settled while it moves.
void TestOptiRatio()
{
    CHECK(ClampRatio(0.5) == kRatioMin && ClampRatio(1.5) == 1.5 && ClampRatio(6.0) == kRatioMax);
    CHECK(ClampRatio(std::numeric_limits<double>::quiet_NaN()) == kRatioMin);
    // Each mode's own scale is named as that mode; DLAA only at 1.
    for (uint32_t index = 1; index < kDlssModes; ++index)
        CHECK(uint32_t(DlssModeForScale(DlssModeScale(DlssMode(index)))) == index);
    CHECK(DlssModeForScale(1.0) == DlssMode::eDlaa && DlssModeForScale(1.0 / 1.01) == DlssMode::eQuality);
    CHECK(DlssModeForScale(1.0 / 1.3) == DlssMode::eQuality && DlssModeForScale(1.0 / 1.8) == DlssMode::eBalanced);
    CHECK(DlssModeForScale(1.0 / 2.2) == DlssMode::ePerformance && DlssModeForScale(1.0 / kRatioMax) == DlssMode::eUltraPerformance);
    // Any ratio OptiScaler's slider gives, at the sizes players use: the size it plans is named as the mode it stands
    // for (the gate's quality and the plan's mode agree).
    const uint32_t windows[][2] = {{3840, 2160}, {2560, 1440}, {1920, 1080}, {3440, 1440}, {1920, 1200}};
    for (const auto& window : windows)
        for (uint32_t step = 0; step <= 40; ++step) {
            const double ratio = 1.0 + 0.05 * double(step);
            const DlssMode mode = DlssModeForScale(1.0 / ratio);
            uint32_t width = 0, height = 0;
            CHECK(ScaleSize(mode == DlssMode::eDlaa ? 1.0 : 1.0 / ratio, window[0], window[1], width, height));
            CHECK(uint32_t(DlssQualityFor(width, height, window[0], window[1])) == uint32_t(mode));
        }
    uint32_t width = 7, height = 7;
    CHECK(!ScaleSize(0.0, 3840, 2160, width, height) && width == 0 && height == 0);
    CHECK(!ScaleSize(std::numeric_limits<double>::quiet_NaN(), 3840, 2160, width, height));
    CHECK(ScaleSize(1.0 / 1.3, 3840, 2160, width, height) && width == 2954 && height == 1662);

    // Auto preserves the legacy host ratio, including its per-quality selection. A fixed pick is feed-local.
    Settings plugin;
    plugin.dlssMode = plugin.namedDlssMode = DlssMode::eBalanced;
    int hostCalls = 0;
    const auto host = [&](DlssMode selected) {
        ++hostCalls;
        return selected == DlssMode::eBalanced ? 2.25 : 1.0;
    };
    CHECK(plugin.optiDlssMode == DlssMode::eGame && OptiDlssRatio(plugin, host) == 2.25);
    CHECK(!std::wcscmp(OptiDlssModeKey(plugin.optiDlssMode), L"auto"));
    for (uint32_t index = 1; index < kDlssModes; ++index) {
        plugin.optiDlssMode = ParseDlssMode(OptiDlssModeKey(DlssMode(index)));
        const double scale = 1.0 / OptiDlssRatio(plugin, host);
        CHECK(DlssModeForScale(scale) == DlssMode(index));
        CHECK(ScaleSize(scale, 3840, 2160, width, height));
        CHECK(uint32_t(DlssQualityFor(width, height, 3840, 2160)) == index);
    }
    CHECK(plugin.dlssMode == DlssMode::eBalanced && hostCalls == 1);
    plugin.optiDlssMode = ParseDlssMode(L"auto");
    CHECK(OptiDlssRatio(plugin, host) == 2.25 && hostCalls == 2);
    plugin.optiDlssMode = ParseDlssMode(L"bogus");
    CHECK(OptiDlssRatio(plugin, host) == 2.25 && hostCalls == 3);
    // gameprofile.6: with no mode in the file the host's own ratio, as before, not the feed's default.
    DlssMode askedFor = DlssMode::eBalanced;
    CHECK(OptiDlssRatio(Settings{}, [&](DlssMode selected) { askedFor = selected; return 1.5; }) == 1.5 && askedFor == DlssMode::eGame);

    // The first ratio is taken at once; one that moves is taken once it held still for kRatioSettleMs.
    RatioSettle settle;
    CHECK(settle.Taken() == 0.0);
    CHECK(settle.Update(1.0, 1000) == 1.0);
    CHECK(settle.Update(1.2, 1100) == 1.0 && settle.Update(1.4, 1200) == 1.0 && settle.Update(1.5, 1300) == 1.0);
    CHECK(settle.Update(1.5, 1300 + kRatioSettleMs - 1) == 1.0);
    CHECK(settle.Update(1.5, 1300 + kRatioSettleMs) == 1.5 && settle.Taken() == 1.5);
    CHECK(settle.Update(1.5, 9000) == 1.5);
    // Kept to DLSS's modes: past 3 is 3, below 1 (OptiScaler's extended limits) is DLAA.
    CHECK(settle.Update(6.0, 10000) == 1.5 && settle.Update(6.0, 10000 + kRatioSettleMs) == kRatioMax);
    CHECK(settle.Update(0.5, 20000) == kRatioMax && settle.Update(0.5, 20000 + kRatioSettleMs) == kRatioMin);
    // A clock that went back starts no change.
    CHECK(settle.Update(2.0, 30000) == kRatioMin && settle.Update(2.0, 100) == kRatioMin);
    settle.Reset();
    CHECK(settle.Taken() == 0.0 && settle.Update(2.0, 0) == 2.0);

    // The plan takes the ratio's own size for its mode; until the vectors are proven, DLAA's.
    ResolutionInputs in;
    in.mode = DlssModeForScale(1.0 / 1.3);
    in.scale = 1.0 / 1.3;
    in.bridged = in.atWindow = in.dlss = in.engine = true;
    in.gameWidth = in.windowWidth = 3840;
    in.gameHeight = in.windowHeight = 2160;
    ResolutionStep step = PlanResolution(in);
    CHECK(step.ask && step.mode == DlssMode::eQuality && step.width == 2954 && step.height == 1662 && Same(step.why, "asking"));
    in.gameWidth = 2954;
    in.gameHeight = 1662;
    step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "at_mode"));
    // Quality's own size is another size here: asked.
    in.scale = 0.0;
    step = PlanResolution(in);
    CHECK(step.ask && step.width == 2560 && step.height == 1440);
    in.scale = 1.0 / 1.3;
    in.ready = false;
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    step = PlanResolution(in);
    CHECK(!step.ask && step.mode == DlssMode::eDlaa && step.width == 3840 && Same(step.why, "waiting_for_motion"));
    // DLAA, OptiScaler's default, at the window's size: nothing to ask.
    ResolutionInputs dlaa = in;
    dlaa.mode = DlssMode::eDlaa;
    dlaa.scale = 0.0;
    dlaa.ready = true;
    step = PlanResolution(dlaa);
    CHECK(!step.ask && Same(step.why, "at_mode") && step.width == 3840 && step.height == 2160);
}

// floor.2: the menu's mode keeps its size while a proof of the chain is learned again, for a while.
void TestScaleRecovery()
{
    ResolutionInputs in;
    in.mode = DlssMode::ePerformance;
    in.windowWidth = 3840;
    in.windowHeight = 2160;
    in.gameWidth = 1920;
    in.gameHeight = 1080;
    in.atWindow = in.engine = in.dlss = in.bridged = in.ready = true;
    ScaleRecovery watch;
    for (unsigned i = 0; i < 90; ++i) watch.Observe(in, true, true);
    CHECK(!watch.blocked && watch.width == 1920 && watch.height == 1080); // player's own change
    watch.owned = true;
    for (unsigned i = 1; i < ScaleRecovery::kMissingFrames; ++i) watch.Observe(in, true, true);
    CHECK(!watch.blocked);
    watch.Observe(in, true, false);
    CHECK(!watch.misses);
    for (unsigned i = 0; i < ScaleRecovery::kMissingFrames; ++i) watch.Observe(in, true, true);
    CHECK(watch.blocked);
    auto restore = in;
    restore.mode = DlssMode::eDlaa;
    const auto step = PlanResolution(restore);
    CHECK(step.ask && step.width == 3840 && step.height == 2160);
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    watch.Observe(in, true, false);
    CHECK(watch.blocked);  // no repeated resize oscillation
    in.mode = DlssMode::eQuality;
    watch.Observe(in, true, true);
    CHECK(!watch.blocked && !watch.owned && watch.width == 2560 && watch.height == 1440);
    watch.Observe(in, false, true);
    CHECK(!watch.width && !watch.blocked);
    // Unity URP multiplies by a single-precision scale and truncates, including custom OptiScaler ratios.
    in.mode = DlssMode::eBalanced;
    CHECK(PlanResolution(in).height == 1253);
    in.urp = true;
    in.gameWidth = 2227;
    in.gameHeight = 1252;
    CHECK(!PlanResolution(in).ask && PlanResolution(in).height == 1252);
    watch.Observe(in, true, false);
    CHECK(watch.width == in.gameWidth && watch.height == in.gameHeight);
    in.mode = DlssMode::eQuality;
    in.scale = 0.625;
    CHECK(PlanResolution(in).width == 2400 && PlanResolution(in).height == 1350);
    in.ready = false;
    CHECK(PlanResolution(in).width == 3840 && PlanResolution(in).height == 2160);
    in.ready = true;
    in.scale = 0;
    in.mode = DlssMode::eUltraPerformance;
    CHECK(PlanResolution(in).width == 1280 && PlanResolution(in).height == 720);
    in.windowWidth = 2560;
    in.windowHeight = 1440;
    CHECK(PlanResolution(in).width == 853 && PlanResolution(in).height == 480);
}

// urpdirect.1: the camera scale a URP game is asked for, and when only its motion vectors are.
void TestUrpPlan()
{
    ResolutionInputs in;
    in.mode = DlssMode::eQuality;
    in.windowWidth = in.gameWidth = 3840;
    in.windowHeight = in.gameHeight = 2160;
    in.atWindow = in.engine = in.dlss = in.bridged = in.ready = in.urp = true;
    const auto plan = [&] { return PlanUrp(in, PlanResolution(in)); };
    CHECK(plan().ask && Close(plan().scale, DlssModeScale(DlssMode::eQuality)));
    in.scale = 0.625;   // OptiScaler's own ratio
    CHECK(Close(plan().scale, 0.625));
    // The window's size until the vectors are proven, whatever the ratio.
    in.ready = false;
    CHECK(plan().ask && plan().scale == 1.0);
    in.ready = true;
    in.scale = 0.0;
    in.mode = DlssMode::eDlaa;
    CHECK(plan().ask && plan().scale == 1.0);
    // Frame generation without DLSS, the game's own resolution, or a chain not at the window's size: its vectors alone.
    in.mode = DlssMode::eQuality;
    in.dlss = false;
    CHECK(plan().ask && plan().scale == 0.0);
    in.dlss = true;
    in.atWindow = false;
    CHECK(plan().ask && plan().scale == 0.0);
    in.atWindow = true;
    in.mode = DlssMode::eGame;
    in.engine = false;
    CHECK(plan().ask && plan().scale == 0.0);
    in.windowWidth = 0;
    CHECK(!plan().ask);
}

void TestResolutionReady()
{
    CHECK(ResolutionReady(true, AuditState::eLearning, false, 0));
    CHECK(ResolutionReady(false, AuditState::eProven, false, 0));
    CHECK(!ResolutionReady(false, AuditState::eLearning, false, 0));
    CHECK(ResolutionReady(false, AuditState::eLearning, true, 0));
    CHECK(ResolutionReady(false, AuditState::eLearning, true, kRelearnHoldFrames - 1));
    CHECK(!ResolutionReady(false, AuditState::eLearning, true, kRelearnHoldFrames));
    CHECK(!ResolutionReady(false, AuditState::eRejected, true, 0));
    CHECK(ResolutionReady(true, AuditState::eRejected, false, 0));
}

// gameinputs.6: DLSS's vectors. The game's proven ones first; in a game that draws none (XCOM 2), the picture camera's
// once a fit of it held, unless DlssCameraMotion=0; zero vectors only where DlssMotion=any allows them.
void TestDlssMotion()
{
    // composed, gameProven, pictureFit, cameraSwitch, anyMotion
    CHECK(DlssMotionFor(false, true, true, true, true) == DlssMotion::eNone);
    CHECK(DlssMotionFor(true, true, true, true, true) == DlssMotion::eGame);
    CHECK(DlssMotionFor(true, true, false, false, false) == DlssMotion::eGame);
    CHECK(DlssMotionFor(true, false, true, true, false) == DlssMotion::ePicture);
    CHECK(DlssMotionFor(true, false, true, true, true) == DlssMotion::ePicture);
    // No fit held yet: DLSS waits, as before.
    CHECK(DlssMotionFor(true, false, false, true, false) == DlssMotion::eNone);
    // Switched off: as before (waits, or zero vectors with DlssMotion=any).
    CHECK(DlssMotionFor(true, false, true, false, false) == DlssMotion::eNone);
    CHECK(DlssMotionFor(true, false, true, false, true) == DlssMotion::eAny);
    CHECK(DlssMotionFor(true, false, false, true, true) == DlssMotion::eAny);
    CHECK(Same(DlssMotionName(DlssMotion::ePicture), "picture_camera") && Same(DlssMotionName(DlssMotion::eNone), "none"));
    // On by default (test builds: no opt-in).
    Settings settings;
    CHECK(settings.dlssCameraMotion && !settings.dlssAnyMotion);
}

void TestOrientation()
{
    Orientation orientation;
    CHECK(orientation.Verdict() == Orient::eUnknown && orientation.Votes(false) == 0u && orientation.Votes(true) == 0u);
    // Too few edges either way is no vote; a frame that measured nothing brings none at all.
    CHECK(orientation.Add(OrientSums{}) == Orient::eUnknown);
    CHECK(orientation.Add(Edges(kMinOrientEdges - 1, 30.0, 5000, 5.0)) == Orient::eUnknown);
    CHECK(orientation.Add(Edges(5000, 30.0, kMinOrientEdges - 1, 5.0)) == Orient::eUnknown);
    CHECK(orientation.Votes(false) == 0u && orientation.Votes(true) == 0u && orientation.Neither() == 0u);
    // Steps too much alike: counted, for neither.
    static_assert(kOrientShare == 1.25);
    CHECK(orientation.Add(Edges(1000, 10.0, 1000, 12.0)) == Orient::eUnknown);
    CHECK(orientation.Neither() == 1u && orientation.Votes(true) == 0u);
    // Subnautica: the mirrored reading's edges lie on the steeper luma.
    for (uint32_t vote = 1; vote < kMinOrientVotes; ++vote)
        CHECK(orientation.Add(Edges(1000, 9.0, 1000, 26.0)) == Orient::eUnknown);
    CHECK(orientation.Add(Edges(1000, 9.0, 1000, 26.0)) == Orient::eFlipped);
    CHECK(orientation.Votes(true) == kMinOrientVotes && orientation.Votes(false) == 0u);
    // A few frames that say otherwise change nothing...
    for (uint32_t vote = 0; vote < kMinOrientVotes / kOrientMajority; ++vote)
        orientation.Add(Edges(1000, 26.0, 1000, 9.0));
    CHECK(orientation.Verdict() == Orient::eFlipped && orientation.Votes(false) == kMinOrientVotes / kOrientMajority);
    // ...a steady run of them does, once they are the clear majority.
    uint32_t frames = 0;
    while (orientation.Verdict() == Orient::eFlipped && frames < 4 * kOrientWindowVotes)
    {
        orientation.Add(Edges(1000, 26.0, 1000, 9.0));
        ++frames;
    }
    CHECK(orientation.Verdict() == Orient::eUpright && orientation.Votes(false) >= kOrientMajority * orientation.Votes(true));
    // The counts are halved at the window, so neither can run away.
    for (uint32_t vote = 0; vote < 4 * kOrientWindowVotes; ++vote)
        orientation.Add(Edges(1000, 26.0, 1000, 9.0));
    CHECK(orientation.Votes(false) + orientation.Votes(true) < kOrientWindowVotes && orientation.Verdict() == Orient::eUpright);
    orientation.Reset();
    CHECK(orientation.Verdict() == Orient::eUnknown && orientation.Votes(false) == 0u && orientation.Neither() == 0u);
    CHECK(Same(OrientName(Orient::eUnknown), "unknown") && Same(OrientName(Orient::eUpright), "upright")
        && Same(OrientName(Orient::eFlipped), "flipped"));
}

// flat2d.1: a depth target nothing is ever written to is not the scene's.
void TestDepthContents()
{
    constexpr uint32_t points = 57600, enough = points / kVariedDepthShare;
    DepthContents contents;
    // Nothing is known of a target that was not started on, or of a frame that measured nothing.
    CHECK(!contents.Add(7, points, 0) && !contents.Empty(7) && !contents.Settled(7) && !contents.Empty(0));
    contents.Start(7);
    for (uint32_t frame = 0; frame < 2 * kFlatDepthFrames; ++frame) CHECK(!contents.Add(7, 0, 0));
    CHECK(!contents.Empty(7) && Same(contents.Name(), "unknown"));
    // One value everywhere, frame after frame: empty, said once. Other targets' measurements don't count.
    for (uint32_t frame = 1; frame < kFlatDepthFrames; ++frame) {
        CHECK(!contents.Add(7, points, 0) && !contents.Empty(7));
        CHECK(!contents.Add(8, points, points));
    }
    CHECK(contents.Add(7, points, enough - 1) && contents.Empty(7) && !contents.Empty(8) && Same(contents.Name(), "empty"));
    CHECK(!contents.Add(7, points, 0) && contents.Empty(7));
    // A scene, once seen, settles it: an empty sky later on is still that scene's depth.
    CHECK(contents.Add(7, points, enough) && !contents.Empty(7) && contents.Settled(7) && Same(contents.Name(), "scene"));
    for (uint32_t frame = 0; frame < 2 * kFlatDepthFrames; ++frame) CHECK(!contents.Add(7, points, 0));
    CHECK(!contents.Empty(7) && contents.Settled(7));
    // A new target starts again, and one that holds a scene from the start was never empty.
    contents.Start(9);
    CHECK(!contents.Settled(7) && !contents.Settled(9) && !contents.Empty(9));
    CHECK(!contents.Add(9, points, points / 2) && contents.Settled(9));
    // flat2d.7: full takes a good part of the picture, frame after frame, and a frame with less starts the count again.
    constexpr uint32_t much = points / kFullDepthShare;
    contents.Start(11);
    for (uint32_t frame = 0; frame < 4 * kFlatDepthFrames; ++frame) contents.Add(11, points, frame % 8 ? much : much - 1);
    CHECK(contents.Settled(11) && !contents.Full(11));
    for (uint32_t frame = 1; frame < kFlatDepthFrames; ++frame) contents.Add(11, points, much);
    contents.Add(11, 0, 0);
    contents.Add(12, points, 0);
    CHECK(contents.Full(11) && !contents.Full(12) && !contents.Full(0));
    CHECK(contents.Most() > 0.09f && contents.Most() < 0.11f);
    // Once full, always full: a camera may look into an empty sky.
    contents.Add(11, points, 0);
    CHECK(contents.Full(11));
    contents.Start(12);
    CHECK(!contents.Full(11) && !contents.Full(12) && contents.Most() < 0.01f);
}

// flat2d.6: a 2D game told by its depth target's contents, or by its camera where the contents are not known. The first
// answer, with nothing kept from the frames before.
void TestFlatPicture()
{
    struct Row { bool depth, measurable, empty, full, orthographic, perspective, flat; };
    static constexpr Row kRows[] = {
        // No depth captured: the camera decides (Hell Maiden on DirectX 11). One that was not read says nothing.
        {false, false, false, false, true, false, true},
        {false, false, false, false, false, false, false},
        // An empty target: a 2D game's (Vampire Survivors), whether its camera was read or not.
        {true, true, true, false, true, false, true},
        {true, true, true, false, false, false, true},
        // One that fills the picture is a 3D game's, through a flat camera too.
        {true, true, false, true, true, false, false},
        {true, true, false, true, false, false, false},
        // Not measured yet, or little in it: a flat camera's game waits for it, any other goes on as before.
        {true, true, false, false, true, false, true},
        {true, true, false, false, false, false, false},
        // A depth that is never measured leaves a game with such a camera as it was.
        {true, false, false, false, true, false, false},
        // A perspective makes it a 3D game, with an empty target or with none (Subnautica between its scenes).
        {true, true, true, false, false, true, false},
        {false, false, false, false, false, true, false},
    };
    for (const Row& row : kRows) {
        FlatPicture picture;
        CHECK(picture.Update(row.depth, row.measurable, row.empty, row.full, row.orthographic, row.perspective) == row.flat);
    }
}

// flat2d.7: the same answer from frame to frame, over the depth targets the observer picks in turn. Each is measured as the
// feed does it, and `frames` frames of `varied` points give one answer throughout, or the frame it changed on.
struct FlatCameraGame
{
    static constexpr uint32_t kPoints = 57600;
    DepthContents contents;
    FlatPicture picture;
    uint64_t key = 0;
    bool orthographic = true;
    bool flat = false;
    uint32_t changes = 0;

    // Target 0: no depth was captured.
    void Run(uint64_t target, uint32_t varied, uint32_t frames)
    {
        for (uint32_t frame = 0; frame < frames; ++frame) {
            if (target && target != key) contents.Start(key = target);
            const bool now = picture.Update(target != 0, true, contents.Empty(target), contents.Full(target), orthographic,
                !orthographic);
            if (now != flat) ++changes;
            flat = now;
            if (target) contents.Add(target, kPoints, varied);
        }
    }
};

// menuloop.1: a game without a camera to go by, whose engine gives every size of its own a new depth target (Elden Ring, 26 Dec
// 2026). It is asked for the DLSS mode's size and for its window's as the feed does, and takes a few frames for each.
struct SizedGame
{
    static constexpr uint32_t kPoints = 32400;
    DepthContents contents;
    FlatPicture picture;
    uint64_t key = 1, nextKey = 2;
    uint32_t quiet = 0;          // frames after a new size in which no depth is captured
    uint32_t asks = 0;
    bool small_ = false, flat = false;
    uint32_t changes = 0;

    void Run(uint32_t varied, uint32_t frames)
    {
        for (uint32_t frame = 0; frame < frames; ++frame) {
            const bool depth = quiet == 0;
            if (quiet) --quiet;
            else contents.Add(key, kPoints, varied);
            const bool now = picture.Update(depth, true, contents.Empty(key), contents.Full(key), false, false, contents.Settled(key));
            if (now != flat) ++changes;
            flat = now;
            const bool wanted = EngineSizeReady(true, flat, true, picture.SceneSeen());
            if (wanted == small_) continue;
            small_ = wanted;
            ++asks;
            contents.Start(key = nextKey++);
            quiet = 6;
        }
    }
};

void TestMenuLoop()
{
    SizedGame game;
    game.contents.Start(game.key);
    // The title screen: nothing in its depth, for as long as the player stays there. No size is asked for.
    game.Run(0, 3000);
    CHECK(game.flat && game.changes == 1 && !game.asks && !game.picture.SceneSeen());
    // The world: the mode's size, once, and DLSS with it.
    game.Run(SizedGame::kPoints * 6 / 10, 400);
    CHECK(!game.flat && game.changes == 2 && game.asks == 1 && game.small_ && game.picture.Solid());
    // Loading screens, menus and the title screen again are a 3D game's: the size stays.
    for (int turn = 0; turn < 4; ++turn) {
        game.Run(0, 500);
        game.Run(SizedGame::kPoints / 2, 300);
    }
    CHECK(!game.flat && game.changes == 2 && game.asks == 1);

    // A 2D game without a camera to go by stays one while its targets change, however long none is captured.
    FlatPicture flat;
    CHECK(!flat.Update(true, true, false, false, false, false));
    CHECK(flat.Update(true, true, true, false, false, false));
    for (int frame = 0; frame < 100; ++frame) CHECK(flat.Update(frame % 3 == 0, true, false, false, false, false));
    CHECK(!flat.SceneSeen());
    // One whose target held something once is not, until the next empty one; one that filled the picture for good.
    CHECK(!flat.Update(true, true, false, false, false, false, true) && flat.SceneSeen() && !flat.Solid());
    CHECK(flat.Update(true, true, true, false, false, false) && !flat.Update(true, true, false, true, false, false) && flat.Solid());
    CHECK(!flat.Update(true, true, true, false, false, false));

    // What the size waits for: a scene, where the depth's contents are looked at; a depth that cannot be looked at says one.
    CHECK(EngineSizeReady(true, false, true, true) && EngineSizeReady(true, false, false, false));
    CHECK(!EngineSizeReady(true, false, true, false) && !EngineSizeReady(true, true, false, true) && !EngineSizeReady(false, false, true, true));
    FlatPicture unknown;
    CHECK(!unknown.Update(true, false, false, false, false, false) && unknown.SceneSeen());
}

void TestFlatPictureKept()
{
    constexpr uint32_t most = FlatCameraGame::kPoints / 2;
    // Hell Maiden on DirectX 11: no depth at first, then a target with nothing in it but a prop now and then, and a pick
    // that moves to a second one and back. A 2D game from its first frame to its last.
    FlatCameraGame game;
    game.Run(0, 0, 10);
    CHECK(game.flat && game.changes == 1);
    for (const uint32_t prop : {400u, 294u, 337u, 761u, 304u}) {
        game.Run(6, 0, 40);
        game.Run(6, prop, 200);
        CHECK(game.contents.Settled(6) && !game.contents.Full(6));
        game.Run(5, 0, 25);
        game.Run(6, prop, 3);
    }
    CHECK(game.flat && game.changes == 1);
    // Nor do a few frames of an effect that fills the picture.
    game.Run(6, most, kFlatDepthFrames - 1);
    game.Run(6, 337, 100);
    CHECK(game.flat && game.changes == 1);

    // A 3D game through a flat camera: DLSS as soon as its depth has filled the picture for a while, and from then on
    // while the pick moves, the depth is missed or a menu covers the scene.
    FlatCameraGame scene;
    scene.Run(6, most, kFlatDepthFrames);
    CHECK(scene.flat && scene.changes == 1);
    scene.Run(6, most, 1);
    CHECK(!scene.flat && scene.changes == 2);
    for (uint32_t turn = 0; turn < 8; ++turn) {
        scene.Run(5, 0, 60);
        scene.Run(0, 0, 5);
        scene.Run(6, most, 60);
        scene.Run(6, 0, 60);
    }
    CHECK(!scene.flat && scene.changes == 2);
    // Without a scene for long it is a 2D game's, and a scene brings DLSS back: no answer is for good.
    scene.Run(5, 0, kNoSceneFrames + 2 * kFlatDepthFrames);
    CHECK(scene.flat && scene.changes == 3);
    scene.Run(6, most, kFlatDepthFrames + 1);
    CHECK(!scene.flat && scene.changes == 4);

    // A perspective is a 3D game's whatever its depth holds. A flat camera after it goes on as one while the depth has not
    // been measured, and is a 2D game's from the first frame its target is known to be empty.
    FlatCameraGame title;
    title.orthographic = false;
    title.Run(6, 0, 100);
    title.Run(0, 0, 10);
    title.Run(6, most, 100);
    CHECK(!title.flat && title.changes == 0);
    title.orthographic = true;
    title.Run(6, most, 100);
    CHECK(!title.flat && title.changes == 0);
    title.orthographic = false;
    title.Run(6, most, 1);
    title.orthographic = true;
    title.Run(5, 0, kFlatDepthFrames);
    CHECK(!title.flat && title.changes == 0);
    title.Run(5, 0, 1);
    CHECK(title.flat && title.changes == 1);
}

void TestDecideFlip()
{
    // The setting wins.
    FlipDecision decision = DecideFlip(Flip::eOn, true, false, Orient::eUpright);
    CHECK(decision.flipped && decision.source == FlipSource::eSetting);
    decision = DecideFlip(Flip::eOff, true, true, Orient::eFlipped);
    CHECK(!decision.flipped && decision.source == FlipSource::eSetting);
    // Then a velocity reading the picture has told from its mirror image.
    decision = DecideFlip(Flip::eAuto, true, true, Orient::eUpright);
    CHECK(decision.flipped && decision.source == FlipSource::eVelocity);
    decision = DecideFlip(Flip::eAuto, true, false, Orient::eFlipped);
    CHECK(!decision.flipped && decision.source == FlipSource::eVelocity);
    // Then the image's edges; a reading that is still open says nothing.
    decision = DecideFlip(Flip::eAuto, false, false, Orient::eFlipped);
    CHECK(decision.flipped && decision.source == FlipSource::eEdges);
    decision = DecideFlip(Flip::eAuto, false, true, Orient::eUpright);
    CHECK(!decision.flipped && decision.source == FlipSource::eEdges);
    // Nothing known: as stored.
    decision = DecideFlip(Flip::eAuto, false, true, Orient::eUnknown);
    CHECK(!decision.flipped && decision.source == FlipSource::eNone);
    decision = DecideFlip(Flip::eAuto, false, true, Orient::eUnknown, FlipDecision{});
    CHECK(!decision.flipped && decision.source == FlipSource::eNone);
    // What the picture said is kept when nothing says anything any more, for as long as that lasts...
    for (const FlipSource source : {FlipSource::eVelocity, FlipSource::eEdges, FlipSource::eKept})
        for (const bool flipped : {false, true}) {
            decision = DecideFlip(Flip::eAuto, false, !flipped, Orient::eUnknown, FlipDecision{flipped, source});
            CHECK(decision.flipped == flipped && decision.source == FlipSource::eKept);
        }
    // ...what a setting said is not, and anything that speaks now is heard over what was kept.
    decision = DecideFlip(Flip::eAuto, false, false, Orient::eUnknown, FlipDecision{true, FlipSource::eSetting});
    CHECK(!decision.flipped && decision.source == FlipSource::eNone);
    decision = DecideFlip(Flip::eAuto, false, false, Orient::eUpright, FlipDecision{true, FlipSource::eKept});
    CHECK(!decision.flipped && decision.source == FlipSource::eEdges);
    decision = DecideFlip(Flip::eAuto, true, false, Orient::eUnknown, FlipDecision{true, FlipSource::eKept});
    CHECK(!decision.flipped && decision.source == FlipSource::eVelocity);
    decision = DecideFlip(Flip::eOff, false, false, Orient::eUnknown, FlipDecision{true, FlipSource::eKept});
    CHECK(!decision.flipped && decision.source == FlipSource::eSetting);
    CHECK(Same(FlipSourceName(FlipSource::eNone), "none") && Same(FlipSourceName(FlipSource::eSetting), "setting")
        && Same(FlipSourceName(FlipSource::eVelocity), "velocity") && Same(FlipSourceName(FlipSource::eEdges), "edges")
        && Same(FlipSourceName(FlipSource::eKept), "kept"));
}

void TestDecide()
{
    // Not attached, or no depth yet: nothing is generated whatever else is known.
    FeedInputs in;
    FeedDecision decision = Decide(in);
    CHECK(decision.state == FeedState::eOff && decision.motion == MotionSource::eNone && !decision.generate);
    in.depth = in.candidate = true;
    in.audit = AuditState::eProven;
    decision = Decide(in);
    CHECK(decision.state == FeedState::eOff && decision.motion == MotionSource::eNone && !decision.generate);
    in.attached = true;
    in.depth = false;
    decision = Decide(in);
    CHECK(decision.state == FeedState::eWatching && decision.motion == MotionSource::eNone && !decision.generate);

    struct Row
    {
        bool candidate;
        AuditState audit;
        MotionMode mode;
        FeedState state;
        MotionSource motion;
        bool generate;
    };
    static constexpr Row kTable[] = {
        {true, AuditState::eProven, MotionMode::eAuto, FeedState::eReady, MotionSource::eVelocity, true},
        {true, AuditState::eProven, MotionMode::eProven, FeedState::eReady, MotionSource::eVelocity, true},
        {true, AuditState::eProven, MotionMode::eZero, FeedState::eDepthOnly, MotionSource::eZero, true},
        {true, AuditState::eLearning, MotionMode::eAuto, FeedState::eLearning, MotionSource::eZero, true},
        {true, AuditState::eLearning, MotionMode::eProven, FeedState::eLearning, MotionSource::eNone, false},
        {true, AuditState::eLearning, MotionMode::eZero, FeedState::eDepthOnly, MotionSource::eZero, true},
        {true, AuditState::eRejected, MotionMode::eAuto, FeedState::eDepthOnly, MotionSource::eZero, true},
        {true, AuditState::eRejected, MotionMode::eProven, FeedState::eDepthOnly, MotionSource::eNone, false},
        {true, AuditState::eRejected, MotionMode::eZero, FeedState::eDepthOnly, MotionSource::eZero, true},
        {false, AuditState::eProven, MotionMode::eAuto, FeedState::eDepthOnly, MotionSource::eZero, true},
        {false, AuditState::eProven, MotionMode::eProven, FeedState::eDepthOnly, MotionSource::eNone, false},
        {false, AuditState::eLearning, MotionMode::eAuto, FeedState::eDepthOnly, MotionSource::eZero, true},
        {false, AuditState::eLearning, MotionMode::eProven, FeedState::eDepthOnly, MotionSource::eNone, false},
        {false, AuditState::eLearning, MotionMode::eZero, FeedState::eDepthOnly, MotionSource::eZero, true},
        {false, AuditState::eRejected, MotionMode::eAuto, FeedState::eDepthOnly, MotionSource::eZero, true},
    };
    int row = 0;
    for (const Row& expected : kTable)
    {
        in = FeedInputs{};
        in.attached = in.depth = true;
        in.candidate = expected.candidate;
        in.audit = expected.audit;
        in.mode = expected.mode;
        decision = Decide(in);
        if (decision.state != expected.state || decision.motion != expected.motion || decision.generate != expected.generate)
        {
            std::printf("FAILED Decide row %d: state=%s motion=%s generate=%d\n", row, FeedStateName(decision.state),
                MotionSourceName(decision.motion), decision.generate ? 1 : 0);
            ++gFailures;
        }
        ++row;
    }

    // floor.1. With PictureCamera the same table holds, but wherever it gave zero vectors on its own word (Motion=auto)
    // the camera's motion comes from the picture; Motion=zero still means zero, and proven vectors stay the game's.
    row = 0;
    for (const Row& expected : kTable)
    {
        in = FeedInputs{};
        in.attached = in.depth = true;
        in.candidate = expected.candidate;
        in.audit = expected.audit;
        in.mode = expected.mode;
        in.pictureCamera = true;
        decision = Decide(in);
        const MotionSource motion = expected.motion == MotionSource::eZero && expected.mode == MotionMode::eAuto
            ? MotionSource::ePicture : expected.motion;
        if (decision.state != expected.state || decision.motion != motion || decision.generate != expected.generate)
        {
            std::printf("FAILED Decide row %d with the picture camera: state=%s motion=%s generate=%d\n", row,
                FeedStateName(decision.state), MotionSourceName(decision.motion), decision.generate ? 1 : 0);
            ++gFailures;
        }
        // PictureOnly changes nothing while there is a depth.
        in.pictureOnly = true;
        const FeedDecision both = Decide(in);
        CHECK(both.state == decision.state && both.motion == decision.motion && both.generate == decision.generate);
        ++row;
    }
    // Without the scene's depth: fed all the same under PictureOnly, on a flat far plane, with the camera's motion from
    // the picture or with zero vectors; whatever the audit says of a velocity texture (its vectors need their depth).
    for (const bool candidate : {false, true})
        for (const AuditState audit : {AuditState::eLearning, AuditState::eProven, AuditState::eRejected})
        {
            in = FeedInputs{};
            in.attached = true;
            in.candidate = candidate;
            in.audit = audit;
            decision = Decide(in);
            CHECK(decision.state == FeedState::eWatching && decision.motion == MotionSource::eNone && !decision.generate);
            in.pictureCamera = true;   // the picture camera alone does not feed a game without depth
            decision = Decide(in);
            CHECK(decision.state == FeedState::eWatching && decision.motion == MotionSource::eNone && !decision.generate);
            in.pictureOnly = true;
            decision = Decide(in);
            CHECK(decision.state == FeedState::ePictureOnly && decision.motion == MotionSource::ePicture && decision.generate);
            in.pictureCamera = false;
            decision = Decide(in);
            CHECK(decision.state == FeedState::ePictureOnly && decision.motion == MotionSource::eZero && decision.generate);
            in.pictureCamera = true;
            in.mode = MotionMode::eZero;
            decision = Decide(in);
            CHECK(decision.state == FeedState::ePictureOnly && decision.motion == MotionSource::eZero && decision.generate);
            // Motion=proven waits for proof, and proof for a depth.
            in.mode = MotionMode::eProven;
            decision = Decide(in);
            CHECK(decision.state == FeedState::eWatching && decision.motion == MotionSource::eNone && !decision.generate);
            // Not attached: nothing, whatever the switches.
            in.mode = MotionMode::eAuto;
            in.attached = false;
            decision = Decide(in);
            CHECK(decision.state == FeedState::eOff && decision.motion == MotionSource::eNone && !decision.generate);
        }
    // The switches' defaults: all three on (test builds do not hide them).
    const Settings defaults;
    CHECK(defaults.pictureOnly && defaults.pictureCamera && defaults.unityVectors);
    // The two diagnostics that hide what was found are off unless asked for.
    CHECK(!defaults.ignoreDepth && defaults.hideVectors == HideVectors::eNone);
    CHECK(Same(HideVectorsName(HideVectors::eNone), "none") && Same(HideVectorsName(HideVectors::eAll), "all")
        && Same(HideVectorsName(HideVectors::eTiles), "tiles"));
    CHECK(defaults.cameraSolve);
    // What moves of itself is measured in the picture in every game: the menu has no switch for it.
    CHECK(defaults.measuredMotion);

    CHECK(Same(FeedStateName(FeedState::eOff), "off"));
    CHECK(Same(FeedStateName(FeedState::eWatching), "watching"));
    CHECK(Same(FeedStateName(FeedState::eLearning), "learning"));
    CHECK(Same(FeedStateName(FeedState::eReady), "ready"));
    CHECK(Same(FeedStateName(FeedState::eDepthOnly), "depth_only"));
    CHECK(Same(FeedStateName(FeedState::ePictureOnly), "picture_only"));
    CHECK(Same(MotionSourceName(MotionSource::eNone), "none"));
    CHECK(Same(MotionSourceName(MotionSource::eZero), "zero"));
    CHECK(Same(MotionSourceName(MotionSource::eVelocity), "velocity"));
    CHECK(Same(MotionSourceName(MotionSource::ePicture), "picture"));
}

// ---------------------------------------------------------------- DLSS Super Resolution / DLAA
// The DLSS mode the menu picks: its key in the settings file, its size in a window, and when the game is asked.
void TestDlssMode()
{
    CHECK(ParseDlssMode(nullptr) == DlssMode::eGame && ParseDlssMode(L"") == DlssMode::eGame);
    CHECK(ParseDlssMode(L"nonsense") == DlssMode::eGame);
    CHECK(ParseDlssMode(L"ultraperformance") == DlssMode::eUltraPerformance);
    for (uint32_t index = 0; index < kDlssModes; ++index)
        CHECK(ParseDlssMode(DlssModeKey(DlssMode(index))) == DlssMode(index));
    // gameprofile.6: the feed's own mode is Performance until one is named, and DLAA where an older version wrote "game".
    CHECK(Settings{}.dlssMode == DlssMode::ePerformance && Settings{}.namedDlssMode == DlssMode::eGame);
    CHECK(ParseFeedDlssMode(nullptr) == DlssMode::ePerformance && ParseFeedDlssMode(L"") == DlssMode::ePerformance);
    CHECK(ParseFeedDlssMode(L"nonsense") == DlssMode::ePerformance);
    CHECK(ParseFeedDlssMode(L"game") == DlssMode::eDlaa && ParseFeedDlssMode(DlssModeKey(DlssMode::eGame)) == DlssMode::eDlaa);
    for (uint32_t index = 1; index < kDlssModes; ++index)
        CHECK(ParseFeedDlssMode(DlssModeKey(DlssMode(index))) == DlssMode(index));
    // [SceneFeed] CameraMotion: auto unless asked (unityview.1); each name reads back as its mode. Auto is judged on a
    // frame with the game's own camera, the game's vectors with a fitted one; the others stand as they are.
    CHECK(Settings{}.cameraMotion == CameraMotion::eAuto);
    CHECK(ParseCameraMotion(nullptr) == CameraMotion::eAuto && ParseCameraMotion(L"") == CameraMotion::eAuto
        && ParseCameraMotion(L"nonsense") == CameraMotion::eAuto && ParseCameraMotion(L"Camera") == CameraMotion::eAll
        && ParseCameraMotion(L"GAME") == CameraMotion::eGame);
    CHECK(CameraMotionFor(CameraMotion::eAuto, true) == CameraMotion::eJudged
        && CameraMotionFor(CameraMotion::eAuto, false) == CameraMotion::eGame
        && CameraMotionFor(CameraMotion::eGame, true) == CameraMotion::eGame
        && CameraMotionFor(CameraMotion::eAll, false) == CameraMotion::eAll
        && CameraMotionFor(CameraMotion::eJudged, false) == CameraMotion::eJudged);
    // [SceneFeed] CameraRead (unityview.1's UnityView; gamecam.1): on unless asked.
    CHECK(Settings{}.cameraRead);
    for (const CameraMotion mode : {CameraMotion::eGame, CameraMotion::eAll, CameraMotion::eJudged, CameraMotion::eAuto}) {
        wchar_t name[16]{};
        for (size_t at = 0; CameraMotionName(mode)[at] && at + 1 < std::size(name); ++at) name[at] = wchar_t(CameraMotionName(mode)[at]);
        CHECK(ParseCameraMotion(name) == mode);
    }

    // Each mode's size in a window is named as that mode again, at the sizes players use.
    const uint32_t windows[][2] = {{3840, 2160}, {2560, 1440}, {1920, 1080}, {3440, 1440}, {1920, 1200}};
    for (const auto& window : windows)
        for (uint32_t index = 1; index < kDlssModes; ++index) {
            uint32_t width = 0, height = 0;
            CHECK(DlssModeSize(DlssMode(index), window[0], window[1], width, height));
            CHECK(uint32_t(DlssQualityFor(width, height, window[0], window[1])) == index);
        }
    uint32_t width = 7, height = 7;
    CHECK(!DlssModeSize(DlssMode::eGame, 3840, 2160, width, height) && width == 0 && height == 0);
    CHECK(!DlssModeSize(DlssMode::eQuality, 0, 2160, width, height));
    CHECK(DlssModeSize(DlssMode::eQuality, 3840, 2160, width, height) && width == 2560 && height == 1440);
    CHECK(DlssModeSize(DlssMode::eBalanced, 3840, 2160, width, height) && width == 2227 && height == 1253);
    CHECK(DlssModeSize(DlssMode::ePerformance, 3840, 2160, width, height) && width == 1920 && height == 1080);
    CHECK(DlssModeSize(DlssMode::eUltraPerformance, 3840, 2160, width, height) && width == 1280 && height == 720);
    CHECK(DlssModeSize(DlssMode::eDlaa, 3840, 2160, width, height) && width == 3840 && height == 2160);

    // A Unity game behind the bridge at its window's size, Quality picked: asked once.
    ResolutionInputs in;
    in.mode = DlssMode::eQuality;
    in.bridged = in.atWindow = in.dlss = in.engine = true;
    in.gameWidth = in.windowWidth = 3840;
    in.gameHeight = in.windowHeight = 2160;
    ResolutionStep step = PlanResolution(in);
    CHECK(step.ask && step.width == 2560 && step.height == 1440 && Same(step.why, "asking"));
    // On its way, then asked: not again until the game has been at the size.
    in.busy = true;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "asking"));
    in.busy = false;
    in.askedMode = DlssMode::eQuality;
    in.askedWidth = 2560;
    in.askedHeight = 1440;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "asked"));
    // The game took it.
    in.asks = 1;
    in.gameWidth = 2560;
    in.gameHeight = 1440;
    step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "at_mode") && step.width == 2560);
    // It leaves the size again (its own saved resolution on loading a save, or the player in its options): asked
    // again, up to kResolutionAsks times for one mode and window size.
    in.reached = true;
    in.gameWidth = 1920;
    in.gameHeight = 1080;
    CHECK(PlanResolution(in).ask);
    in.asks = kResolutionAsks - 1;
    CHECK(PlanResolution(in).ask);
    in.asks = kResolutionAsks;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "gave_up"));
    in.reached = false;
    in.asks = 1;
    // Another mode, or another window size, is a new ask.
    in.mode = DlssMode::ePerformance;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "at_mode"));
    in.mode = DlssMode::eDlaa;
    step = PlanResolution(in);
    CHECK(step.ask && step.width == 3840 && step.height == 2160);
    in.mode = DlssMode::eQuality;
    in.windowWidth = 2560;
    in.windowHeight = 1440;
    step = PlanResolution(in);
    CHECK(step.ask && step.width == 1707 && step.height == 960 && step.mode == DlssMode::eQuality);

    // Until the motion vectors are proven DLSS cannot run: the game stays at its window's size, so a menu shown before
    // the proof is sharp; smaller (the proof was lost after it shrank), it is asked back up; proven, down to the mode.
    ResolutionInputs waiting;
    waiting.mode = DlssMode::eUltraPerformance;
    waiting.bridged = waiting.atWindow = waiting.dlss = waiting.engine = true;
    waiting.ready = false;
    waiting.gameWidth = waiting.windowWidth = 3840;
    waiting.gameHeight = waiting.windowHeight = 2160;
    step = PlanResolution(waiting);
    CHECK(!step.ask && Same(step.why, "waiting_for_motion") && step.mode == DlssMode::eDlaa && step.width == 3840);
    waiting.gameWidth = 1280;
    waiting.gameHeight = 720;
    step = PlanResolution(waiting);
    CHECK(step.ask && step.mode == DlssMode::eDlaa && step.width == 3840 && step.height == 2160);
    waiting.ready = true;
    step = PlanResolution(waiting);
    CHECK(!step.ask && Same(step.why, "at_mode") && step.mode == DlssMode::eUltraPerformance);
    waiting.gameWidth = 3840;
    waiting.gameHeight = 2160;
    step = PlanResolution(waiting);
    CHECK(step.ask && step.mode == DlssMode::eUltraPerformance && step.width == 1280 && step.height == 720);
    // DLAA picked: its size is the window's, proven or not.
    waiting.mode = DlssMode::eDlaa;
    waiting.ready = false;
    CHECK(Same(PlanResolution(waiting).why, "at_mode"));

    // Nothing is asked where it cannot work or would do harm.
    ResolutionInputs base = in;
    base.askedMode = DlssMode::eGame;
    base.askedWidth = base.askedHeight = 0;
    ResolutionInputs other = base;
    other.mode = DlssMode::eGame;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "game_decides") && PlanResolution(other).width == 0);
    other = base;
    other.bridged = false;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "d3d12_dlaa_only"));
    other = base;
    other.dlss = false;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "dlss_off"));
    // A presentation chain at the game's size would shrink with it, and the next ask with that.
    other = base;
    other.atWindow = false;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "not_at_window"));
    other = base;
    other.windowWidth = 0;
    CHECK(!PlanResolution(other).ask && Same(PlanResolution(other).why, "no_window"));
    // Not Unity: the menu says what to pick in the game.
    other = base;
    other.engine = false;
    step = PlanResolution(other);
    CHECK(!step.ask && Same(step.why, "game_sets_resolution") && step.width == 1707 && step.height == 960);
}

// fromsoftres.1: FromSoftware's CS engine screen settings, found by their values (scene_feed/fromsoft_policy.h).
void PutInts(std::vector<uint8_t>& bytes, size_t at, std::initializer_list<int32_t> values)
{
    for (const int32_t value : values) {
        std::memcpy(bytes.data() + at, &value, sizeof(value));
        at += sizeof(value);
    }
}

void TestFromSoftScreen()
{
    namespace fs = scene_feed::fromsoft_policy;
    // As in Elden Ring 2.x: the current struct at +0x6C, the wanted one at +0xD0 (window 2560x1440, full screen and
    // borderless 3840x2160, borderless), other fields around them.
    std::vector<uint8_t> object(0x300, 0);
    PutInts(object, 0x08, {1, 3, 0x7FFF});
    PutInts(object, 0x6C, {2560, 1440, 3840, 2160, 3840, 2160, 2});
    PutInts(object, 0xD0, {2560, 1440, 3840, 2160, 3840, 2160, 2});
    fs::Found found = fs::FindScreenBlock(object.data(), object.size(), 3840, 2160);
    CHECK(found.found && found.current == 0x6C && found.wanted == 0xD0 && Same(found.why, "current_and_wanted"));
    CHECK(found.block.mode == 2 && found.candidates == 2 && found.shapes == 2);
    // borderless.1: borderless takes the display's size alone, so it is not asked, or asked for full screen at the size: that
    // mode's pair in the wanted struct (8-byte aligned in the object, as at +0xD8), then the mode.
    fs::Write planned = fs::PlanWrite(found, 2560, 1440);
    CHECK(!planned.write && Same(planned.why, "borderless"));
    planned = fs::PlanWrite(found, 2560, 1440, true);
    CHECK(planned.write && planned.widthAt == 0xD0 + 8 && planned.heightAt == 0xD0 + 12 && planned.widthAt % 8 == 0);
    CHECK(planned.mode == 1 && planned.modeAt == 0xD0 + 24);

    // While the ask waits for the engine (wanted 2560x1440, current still 3840x2160): the current struct where it was
    // found still reads as the game's; a fresh look cannot tell the two apart and finds nothing.
    PutInts(object, 0xD0, {2560, 1440, 3840, 2160, 2560, 1440, 2});
    fs::ScreenBlock block;
    CHECK(fs::ReadBlock(object.data(), object.size(), 0x6C, block) && fs::ScreenStruct(block, 3840, 2160, 2560, 1440));
    CHECK(fs::ReadBlock(object.data(), object.size(), 0xD0, block) && !fs::ScreenStruct(block, 3840, 2160));
    found = fs::FindScreenBlock(object.data(), object.size(), 3840, 2160);
    CHECK(!found.found && Same(found.why, "settings_changing") && found.shapes == 2);
    found = fs::FindScreenBlock(object.data(), object.size(), 3840, 2160, 2560, 1440);
    CHECK(!found.found && Same(found.why, "two_structs_unlike"));
    // Applied: the engine copied the wanted struct over the current one; until the game renders 2560x1440 the current
    // struct reads as the game's by the size asked, then by the game's own.
    PutInts(object, 0x6C, {2560, 1440, 3840, 2160, 2560, 1440, 2});
    CHECK(fs::ReadBlock(object.data(), object.size(), 0x6C, block) && fs::ScreenStruct(block, 3840, 2160, 2560, 1440));
    found = fs::FindScreenBlock(object.data(), object.size(), 2560, 1440);
    CHECK(found.found && found.current == 0x6C && found.wanted == 0xD0 && found.block.width[2] == 2560 && found.block.height[2] == 1440);
    // borderless.1: a borderless resolution the game does not render at (a 2560x1600 display, 26 Dec 2026): known by the display.
    found = fs::FindScreenBlock(object.data(), object.size(), 2560, 1600);
    CHECK(!found.found && Same(found.why, "no_screen_struct") && found.shapes == 2);
    found = fs::FindScreenBlock(object.data(), object.size(), 2560, 1600, 0, 0, {}, {2560, 1600});
    CHECK(found.found && found.current == 0x6C && found.wanted == 0xD0 && found.block.mode == 2);
    CHECK(!fs::FindScreenBlock(object.data(), object.size(), 1920, 1200, 0, 0, {}, {2560, 1600}).found);
    fs::Found alone = found;
    alone.wanted = SIZE_MAX;   // the mode would go into what may be the engine's own copy
    CHECK(!fs::PlanWrite(alone, 1280, 800, true).write);
    PutInts(object, 0x6C, {2560, 1440, 3840, 2160, 2560, 1440, 1});   // in full screen the pair has to be the game's
    PutInts(object, 0xD0, {2560, 1440, 3840, 2160, 2560, 1440, 1});
    CHECK(!fs::FindScreenBlock(object.data(), object.size(), 2560, 1600, 0, 0, {}, {2560, 1600}).found);

    // Full screen: its own pair, in the wanted struct.
    PutInts(object, 0x6C, {2560, 1440, 2560, 1440, 3840, 2160, 1});
    PutInts(object, 0xD0, {2560, 1440, 2560, 1440, 3840, 2160, 1});
    found = fs::FindScreenBlock(object.data(), object.size(), 2560, 1440);
    planned = fs::PlanWrite(found, 1920, 1080);
    CHECK(found.found && planned.write && planned.widthAt == 0xD0 + 8 && planned.heightAt == 0xD0 + 12);
    CHECK(planned.mode == 1 && planned.modeAt == SIZE_MAX);
    // A window is not asked: its resolution is the window's size, which would shrink with it.
    PutInts(object, 0x6C, {2560, 1440, 3840, 2160, 3840, 2160, 0});
    PutInts(object, 0xD0, {2560, 1440, 3840, 2160, 3840, 2160, 0});
    found = fs::FindScreenBlock(object.data(), object.size(), 2560, 1440);
    planned = fs::PlanWrite(found, 1920, 1080);
    CHECK(found.found && !planned.write && Same(planned.why, "windowed"));
    // Nothing at the game's size: nothing found, and no write.
    found = fs::FindScreenBlock(object.data(), object.size(), 1280, 720);
    CHECK(!found.found && Same(found.why, "no_screen_struct") && found.shapes == 2);
    planned = fs::PlanWrite(found, 1920, 1080);
    CHECK(!planned.write && Same(planned.why, "no_screen_struct"));
    CHECK(!fs::FindScreenBlock(nullptr, 0, 3840, 2160).found);

    // One struct with no twin (another generation of the engine): it.
    std::vector<uint8_t> single(0x100, 0);
    PutInts(single, 0x20, {1920, 1080, 1920, 1080, 1920, 1080, 1});
    found = fs::FindScreenBlock(single.data(), single.size(), 1920, 1080);
    CHECK(found.found && found.current == 0x20 && found.wanted == SIZE_MAX && Same(found.why, "one_struct"));
    planned = fs::PlanWrite(found, 1280, 720);   // no twin: the one struct is written
    CHECK(planned.write && planned.widthAt == 0x20 + 8 && planned.heightAt == 0x20 + 12);
    // A mode beyond borderless, or a size no display has, is no struct.
    PutInts(single, 0x20, {1920, 1080, 1920, 1080, 1920, 1080, 3});
    CHECK(!fs::FindScreenBlock(single.data(), single.size(), 1920, 1080).found);
    PutInts(single, 0x20, {1920, 1080, 0, 0, 1920, 1080, 1});
    CHECK(!fs::FindScreenBlock(single.data(), single.size(), 1920, 1080).found);
    CHECK(fs::PlausibleSize(320, 200) && !fs::PlausibleSize(319, 200) && !fs::PlausibleSize(3840, 0));
    CHECK(Same(fs::ScreenModeName(2), "borderless") && Same(fs::ScreenModeName(1), "full_screen") && Same(fs::ScreenModeName(7), "unknown"));

    // fromsoftres.5: the ask applied (both structs 1280x720) and the player's 3840x2160 put back into both.
    PutInts(object, 0x6C, {2560, 1440, 1280, 720, 3840, 2160, 1});
    PutInts(object, 0xD0, {2560, 1440, 1280, 720, 3840, 2160, 1});
    found = fs::FindScreenBlock(object.data(), object.size(), 1280, 720);
    fs::ScreenBlock current, wanted;
    CHECK(found.found && fs::ReadBlock(object.data(), object.size(), 0x6C, current) && fs::ReadBlock(object.data(), object.size(), 0xD0, wanted));
    fs::PutBack back = fs::PlanPutBack(found, current, wanted, 1, 1280, 720, 3840, 2160);
    CHECK(back.write && back.currentAt == 0x6C + 8 && back.wantedAt == 0xD0 + 8);
    CHECK(!fs::PlanPutBack(found, current, wanted, 1, 2560, 1440, 3840, 2160).write);   // another ask than the one held
    CHECK(!fs::PlanPutBack(found, current, wanted, 1, 1280, 720, 1280, 720).write);     // the player's own size was asked
    CHECK(!fs::PlanPutBack(found, current, wanted, 2, 1280, 720, 3840, 2160).write);    // another screen mode
    CHECK(!fs::PlanPutBack(found, current, wanted, 1, 1280, 720, 0, 0).write);          // the player's size not known
    fs::ScreenBlock changed = wanted;
    changed.width[1] = 1920;
    changed.height[1] = 1080;
    CHECK(!fs::PlanPutBack(found, current, changed, 1, 1280, 720, 3840, 2160).write);   // the player's change still waits
    fs::Found lone = found;
    lone.wanted = SIZE_MAX;
    CHECK(!fs::PlanPutBack(lone, current, wanted, 1, 1280, 720, 3840, 2160).write);     // no twin told apart
    // An ask for the pair the structs hold needs a difference only while the game renders at another size.
    CHECK(fs::NeedsDifference(found, 1280, 720, 3840, 2160) && !fs::NeedsDifference(found, 1280, 720, 1280, 720));
    CHECK(!fs::NeedsDifference(found, 1920, 1080, 3840, 2160) && !fs::NeedsDifference(lone, 1280, 720, 3840, 2160));
}

// fromsoftres.5: the WM_SIZE a fullscreen game is owed after a ResizeTarget the display did not follow.
void TestSizeNotice()
{
    SizeNotice notice;
    CHECK(!notice.Due(3840, 2160, 3840, 2160, false, 1000));    // the buffers have it
    CHECK(!notice.Due(1280, 720, 3840, 2160, true, 1000));      // the window changed: its own message comes
    CHECK(!notice.Due(0, 0, 3840, 2160, false, 1000));
    CHECK(notice.Due(1280, 720, 3840, 2160, false, 1000));
    CHECK(!notice.Due(1280, 720, 3840, 2160, false, 1200));     // the engine's second ResizeTarget for the same size
    CHECK(!notice.Due(1280, 720, 1280, 720, false, 1400));      // taken: told anew the next time
    CHECK(notice.Due(3840, 2160, 1280, 720, false, 1500));      // and back
    CHECK(notice.Due(2560, 1440, 3840, 2160, false, 1600));     // another size at once
    // A game that never follows and asks again from its handler: three times, a second apart, then no more.
    CHECK(!notice.Due(2560, 1440, 3840, 2160, false, 2599) && notice.Due(2560, 1440, 3840, 2160, false, 2600));
    CHECK(notice.Due(2560, 1440, 3840, 2160, false, 3600) && !notice.Due(2560, 1440, 3840, 2160, false, 9600));
    CHECK(notice.Due(1920, 1080, 3840, 2160, false, 9700));
    // Buffers of another size leave it as it is; of the size told, it is told again at once when it is lost and asked for.
    notice.Followed(2560, 1440);
    CHECK(!notice.Due(1920, 1080, 3840, 2160, false, 9800));
    notice.Followed(1920, 1080);
    CHECK(notice.Due(1920, 1080, 3840, 2160, false, 9900));
}

// fromsoftres.2: the engine's window class found by its RTTI where MSVC puts it: the type descriptor (with the name) in
// writable data, the complete object locator and the vtable in read-only data. fromsoftres.1 looked for the name in
// read-only data only and never found Elden Ring's (2.7.2.0: all 11,260 class names are in .data).
void PutU32(std::vector<uint8_t>& bytes, size_t at, uint32_t value) { std::memcpy(bytes.data() + at, &value, sizeof(value)); }
void PutU64(std::vector<uint8_t>& bytes, size_t at, uint64_t value) { std::memcpy(bytes.data() + at, &value, sizeof(value)); }

// sekirores.1: the generation before (Sekiro): a window and a full-screen resolution, no borderless one.
void TestFromSoftOlder()
{
    namespace fs = scene_feed::fromsoft_policy;
    const auto look = [](const std::vector<uint8_t>& object, uint32_t width, uint32_t height, uint32_t askedWidth = 0, uint32_t askedHeight = 0) {
        return fs::FindScreenBlockOf(fs::Generation::eSprj, object.data(), object.size(), width, height, askedWidth, askedHeight);
    };
    std::vector<uint8_t> object(0x400, 0);
    PutInts(object, 0x10, {1, 0x7FFF, 60});
    PutInts(object, 0x68, {2560, 1440, 3840, 2160, 1, 7, 3});
    PutInts(object, 0xA0, {2560, 1440, 3840, 2160, 1, 7, 3});
    fs::Found found = look(object, 3840, 2160);
    CHECK(found.found && found.current == 0x68 && found.wanted == 0xA0 && Same(found.why, "current_and_wanted"));
    CHECK(found.shape.pairs == 2 && !found.shape.modeBefore && found.block.mode == 1 && found.block.width[1] == 3840);
    fs::Write planned = fs::PlanWrite(found, 1920, 1080);
    CHECK(planned.write && planned.widthAt == 0xA0 + 8 && planned.heightAt == 0xA0 + 12);
    // Applied, and the game renders at it; then the player's own put back into both.
    PutInts(object, 0x68, {2560, 1440, 1920, 1080, 1});
    PutInts(object, 0xA0, {2560, 1440, 1920, 1080, 1});
    found = look(object, 1920, 1080);
    fs::ScreenBlock current, wanted;
    CHECK(found.found && fs::ReadBlock(object.data(), object.size(), found.current, current, found.shape)
        && fs::ReadBlock(object.data(), object.size(), found.wanted, wanted, found.shape));
    const fs::PutBack back = fs::PlanPutBack(found, current, wanted, 1, 1920, 1080, 3840, 2160);
    CHECK(back.write && back.currentAt == 0x68 + 8 && back.wantedAt == 0xA0 + 8);
    CHECK(fs::JudgeAsk(current, &wanted, 1, 1920, 1080, 3840, 2160) == fs::AskOutcome::eTaken);

    // The mode before the resolutions, and one struct alone. The pairs' places are the same to an ask.
    std::vector<uint8_t> before(0x400, 0);
    PutInts(before, 0x4C, {1, 2560, 1440, 3840, 2160, 100, 100});
    found = look(before, 3840, 2160);
    CHECK(found.found && found.shape.modeBefore && found.current == 0x50 && found.wanted == SIZE_MAX && found.block.mode == 1);
    planned = fs::PlanWrite(found, 2560, 1440);
    CHECK(planned.write && planned.widthAt == 0x50 + 8);

    // In a window it is not asked, and a borderless mode is none of this generation's.
    PutInts(object, 0x68, {2560, 1440, 3840, 2160, 0});
    PutInts(object, 0xA0, {2560, 1440, 3840, 2160, 0});
    CHECK(Same(fs::PlanWrite(look(object, 2560, 1440), 1920, 1080).why, "windowed"));
    PutInts(object, 0x68, {2560, 1440, 3840, 2160, 2});
    PutInts(object, 0xA0, {2560, 1440, 3840, 2160, 2});
    CHECK(!look(object, 3840, 2160).found);
    // Three alike, or two that differ: nothing is written anywhere.
    for (const size_t at : {size_t(0x68), size_t(0xA0), size_t(0xD8)}) PutInts(object, at, {2560, 1440, 3840, 2160, 1});
    CHECK(!look(object, 3840, 2160).found);
    CHECK(!look(std::vector<uint8_t>(0x400, 0), 3840, 2160).found);

    // The newer generation's object is read as before, whatever else has two sizes in it.
    std::vector<uint8_t> newer(0x300, 0);
    PutInts(newer, 0x6C, {2560, 1440, 3840, 2160, 3840, 2160, 1});
    PutInts(newer, 0xD0, {2560, 1440, 3840, 2160, 3840, 2160, 1});
    found = fs::FindScreenBlockOf(fs::Generation::eCs, newer.data(), newer.size(), 3840, 2160);
    CHECK(found.found && found.current == 0x6C && found.wanted == 0xD0 && found.shape.pairs == 3);

    // The display's sizes, each once; and the DLSS mode's one among them.
    fs::SizeList display;
    for (const uint32_t rate : {60u, 120u}) {
        (void)rate;
        for (const auto& size : {std::pair{800u, 600u}, std::pair{1280u, 720u}, std::pair{1920u, 1080u}, std::pair{2560u, 1440u}, std::pair{3840u, 2160u}})
            fs::AddSize(display, size.first, size.second);
    }
    fs::AddSize(display, 0, 0);
    CHECK(display.count == 5 && display.entries == 11 && fs::Listed(display, 1920, 1080) && !fs::Listed(display, 2227, 1253));
    uint32_t width = 0, height = 0;
    CHECK(ListedModeSize(DlssMode::ePerformance, 3840, 2160, display.sizes, display.count, width, height) && width == 1920 && height == 1080);
    CHECK(ListedModeSize(DlssMode::eQuality, 3840, 2160, display.sizes, display.count, width, height) && width == 2560 && height == 1440);
}

void TestFromSoftRtti()
{
    namespace fs = scene_feed::fromsoft_policy;
    static const char kName[] = ".?AVCSWindowImp@CS@@";
    // An image of 0x4000 bytes: code at 0x1000, read-only data at 0x2000, writable data at 0x3000.
    std::vector<uint8_t> image(0x4000, 0);
    const uint8_t* base = image.data();
    const fs::ImagePart parts[] = {
        {base + 0x1000, 0x1000, false, false},   // .text
        {base + 0x2000, 0x1000, true, false},    // .rdata
        {base + 0x3000, 0x1000, false, true},    // .data
    };
    const auto find = [&]() { return fs::FindClassVtable(base, parts, std::size(parts), kName, sizeof(kName)); };
    // Code that happens to hold the name is never read as a descriptor.
    std::memcpy(image.data() + 0x1100, kName, sizeof(kName));
    fs::ClassVtable found = find();
    CHECK(!found.vtable && found.names == 0 && Same(found.why, "no_name"));

    // The type descriptor at .data+0x200 (its name 16 bytes in), as MSVC lays it out.
    const uint32_t descriptor = 0x3200;
    std::memcpy(image.data() + descriptor + 16, kName, sizeof(kName));
    found = find();
    CHECK(!found.vtable && found.names == 1 && found.locators == 0 && Same(found.why, "no_locator"));
    // Its complete object locator at .rdata+0x500: signature 1, offset 0, cdOffset 0, descriptor, hierarchy, itself.
    const uint32_t locator = 0x2500;
    PutU32(image, locator + 0, 1);
    PutU32(image, locator + 12, descriptor);
    PutU32(image, locator + 16, 0x2580);
    PutU32(image, locator + 20, locator);
    // A base class descriptor names the same descriptor at its start (not a locator: signature 0, no self).
    PutU32(image, 0x2600, descriptor);
    found = find();
    CHECK(!found.vtable && found.locators == 1 && found.vtables == 0 && Same(found.why, "no_vtable"));
    // The vtable after a pointer to the locator, at .rdata+0x808.
    PutU64(image, 0x2800, uint64_t(reinterpret_cast<uintptr_t>(base + locator)));
    PutU64(image, 0x2808, uint64_t(reinterpret_cast<uintptr_t>(base + 0x1200)));
    found = find();
    CHECK(found.vtable == reinterpret_cast<uintptr_t>(base + 0x2808) && found.names == 1 && found.locators == 1
        && found.vtables == 1 && Same(found.why, "found"));

    // A copy of the name elsewhere in .data, ahead of the descriptor (a string, not a descriptor): the descriptor's is
    // still followed.
    std::memcpy(image.data() + 0x3040, kName, sizeof(kName));
    found = find();
    CHECK(found.vtable == reinterpret_cast<uintptr_t>(base + 0x2808) && found.names == 2 && Same(found.why, "found"));

    // A locator for the class at a non-zero offset (a secondary vtable of multiple inheritance) is not the one an
    // object starts with.
    std::vector<uint8_t> saved(image.begin() + locator, image.begin() + locator + 24);
    PutU32(image, locator + 4, 0x10);
    found = find();
    CHECK(!found.vtable && found.locators == 0 && Same(found.why, "no_locator"));
    std::copy(saved.begin(), saved.end(), image.begin() + locator);
    // A locator whose own RVA is wrong is no locator.
    PutU32(image, locator + 20, locator + 4);
    CHECK(!find().vtable);
    PutU32(image, locator + 20, locator);

    // Two vtables after pointers to the same class's locators: which one objects start with is unknown (fail closed).
    PutU64(image, 0x2900, uint64_t(reinterpret_cast<uintptr_t>(base + locator)));
    found = find();
    CHECK(!found.vtable && found.vtables == 2 && Same(found.why, "several_vtables"));
    PutU64(image, 0x2900, 0);

    // The layout fromsoftres.1 assumed (the descriptor in read-only data) is found too.
    std::vector<uint8_t> old(0x4000, 0);
    const uint8_t* oldBase = old.data();
    std::memcpy(old.data() + 0x2100 + 16, kName, sizeof(kName));
    PutU32(old, 0x2500, 1);
    PutU32(old, 0x2500 + 12, 0x2100);
    PutU32(old, 0x2500 + 20, 0x2500);
    PutU64(old, 0x2800, uint64_t(reinterpret_cast<uintptr_t>(oldBase + 0x2500)));
    const fs::ImagePart oldParts[] = {{oldBase + 0x1000, 0x1000, false, false}, {oldBase + 0x2000, 0x1000, true, false},
        {oldBase + 0x3000, 0x1000, false, true}};
    found = fs::FindClassVtable(oldBase, oldParts, 3, kName, sizeof(kName));
    CHECK(found.vtable == reinterpret_cast<uintptr_t>(oldBase + 0x2808) && Same(found.why, "found"));

    // Nothing to read.
    CHECK(!fs::FindClassVtable(nullptr, oldParts, 3, kName, sizeof(kName)).vtable);
    CHECK(Same(fs::FindClassVtable(base, nullptr, 0, kName, sizeof(kName)).why, "no_name"));
}

// askonce.1: what is known of the game's memory: Windows is asked once about a block, whose answer starts at the address asked about.
void TestFromSoftKnownMemory()
{
    scene_feed::fromsoft_policy::KnownMemory known;
    uint32_t asked = 0;
    uintptr_t heapEnd = 0x40000000;
    const auto ask = [&](uintptr_t address, uintptr_t& begin, uintptr_t& end) {
        ++asked;
        begin = address & ~uintptr_t(0xFFF);
        if (address >= 0x10000000 && address < heapEnd) { end = heapEnd; return true; }
        end = begin + 0x1000;                                   // elsewhere every other page can be read
        return address < 0x10000000 && !((address >> 12) & 1);
    };
    CHECK(known.Readable(0x20000040, 0x400, ask) == 0x400 && asked == 1);
    for (int frame = 0; frame < 100; ++frame) CHECK(known.Readable(0x20000040, 0x400, ask) == 0x400);
    CHECK(known.Readable(0x3FFFFF00, 0x100, ask) == 0x100 && asked == 1);      // up to the block's last byte
    // Before the address asked about first: asked, and one part with it from then on.
    CHECK(known.Readable(0x18000010, 0x30, ask) == 0x30 && asked == 2);
    CHECK(known.Readable(0x1FFFFFF0, 0x100, ask) == 0x100 && known.Readable(0x20000040, 0x400, ask) == 0x400 && asked == 2);
    // The block's end: what is there of it. Once it has grown, all.
    CHECK(known.Readable(0x3FFFFF00, 0x400, ask) == 0x100 && asked == 3);
    heapEnd = 0x50000000;
    CHECK(known.Readable(0x3FFFFF00, 0x400, ask) == 0x400 && asked == 4);
    CHECK(known.Readable(0x18000010, 0x30, ask) == 0x30 && known.Readable(0x48000000, 0x400, ask) == 0x400 && asked == 4);
    // What cannot be read is asked about each time, and changes nothing that is known.
    CHECK(!known.Readable(0x5000, 8, ask) && !known.Readable(0x5000, 8, ask) && asked == 6);
    CHECK(!known.Readable(0, 8, ask) && !known.Readable(0x20000040, 0, ask) && !known.Readable(UINT64_MAX - 3, 8, ask) && asked == 6);
    // Pages all over: the one longest unused gives way, never the heap that every frame reads.
    for (uintptr_t page = 0; page < 40; page += 2)
        CHECK(known.Readable(0x100000 + (page << 12), 8, ask) == 8 && known.Readable(0x20000040, 0x400, ask) == 0x400);
    CHECK(asked == 26);
    known.Forget();
    CHECK(known.Readable(0x20000040, 0x400, ask) == 0x400 && asked == 27);
}

// fromsoftres.3: the engine's size lists in its window object, found by their shape in the game's memory (here a buffer
// at a made-up address), and what it made of an ask.
void TestFromSoftLists()
{
    namespace fs = scene_feed::fromsoft_policy;
    using Sizes = std::vector<std::pair<uint32_t, uint32_t>>;
    constexpr uint64_t kBase = 0x10000000;
    std::vector<uint8_t> memory(0x8000, 0);
    uint32_t reads = 0;
    const auto read = [&](uint64_t address, void* to, size_t bytes) {
        ++reads;
        if (address < kBase || address + bytes > kBase + memory.size()) return false;
        std::memcpy(to, memory.data() + (address - kBase), bytes);
        return true;
    };
    // A list object at `object` with its entries at `entries` (each size at 120 Hz, then once more at 60 Hz where `twice`).
    const auto putList = [&](size_t object, size_t entries, const Sizes& sizes, bool twice) {
        size_t count = 0;
        for (int pass = 0; pass < (twice ? 2 : 1); ++pass)
            for (const auto& size : sizes) {
                const size_t at = entries + 16 * count++;
                PutU32(memory, at, size.first);
                PutU32(memory, at + 4, size.second);
                PutU32(memory, at + 8, pass ? 60000u : 120000u);
                PutU32(memory, at + 12, 1000u);
            }
        PutU64(memory, object + 0x8, kBase + entries);
        PutU64(memory, object + 0x10, kBase + entries + 16 * count);
        PutU64(memory, object + 0x18, kBase + entries + 16 * (count + 2));
    };
    const Sizes window = {{1280, 720}, {1920, 1080}, {2560, 1440}};
    const Sizes full = {{1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
    const Sizes borderless = {{3840, 2160}};
    putList(0x100, 0x1000, window, false);
    putList(0x200, 0x2000, full, true);
    putList(0x300, 0x3000, borderless, false);
    // The window object: its screen settings (plausible sizes, never pointers) and the three list pointers at +0x140.
    std::vector<uint8_t> object(0x300, 0);
    for (size_t at = 0x6C; at < 0x134; at += 8) {
        PutU32(object, at, 3840);
        PutU32(object, at + 4, 2160);
    }
    PutU64(object, 0x140, kBase + 0x100);
    PutU64(object, 0x148, kBase + 0x200);
    PutU64(object, 0x150, kBase + 0x300);
    PutU64(object, 0x38, kBase + 0x7000);   // another pointer, to nothing like a list
    fs::SizeLists lists = fs::FindSizeLists(object.data(), object.size(), read);
    CHECK(lists.found && lists.at == 0x140 && lists.rows == 1 && Same(lists.why, "found"));
    CHECK(lists.lists[0].count == 3 && lists.lists[0].entries == 3);
    CHECK(lists.lists[1].count == 4 && lists.lists[1].entries == 8);   // each size once, whatever its refresh rates
    CHECK(lists.lists[1].sizes[0] == 1280 && lists.lists[1].sizes[1] == 720 && lists.lists[1].sizes[6] == 3840
        && lists.lists[1].sizes[7] == 2160);
    CHECK(lists.lists[2].count == 1 && lists.lists[2].sizes[0] == 3840);
    CHECK(fs::Listed(lists.lists[1], 2560, 1440) && !fs::Listed(lists.lists[1], 2227, 1253) && !fs::Listed(lists.lists[2], 2560, 1440));
    CHECK(reads > 0);

    // Truncated before the row ends: none.
    CHECK(!fs::FindSizeLists(object.data(), 0x150, read).found);
    // Two rows: none (fail closed).
    std::vector<uint8_t> twice = object;
    PutU64(twice, 0x200, kBase + 0x100);
    PutU64(twice, 0x208, kBase + 0x200);
    PutU64(twice, 0x210, kBase + 0x300);
    lists = fs::FindSizeLists(twice.data(), twice.size(), read);
    CHECK(!lists.found && lists.rows == 2 && Same(lists.why, "lists_many") && lists.lists[1].count == 0);
    // A list holding something that is no size: the row is not the lists.
    std::vector<uint8_t> saved = memory;
    PutU32(memory, 0x3000, 10);
    CHECK(Same(fs::FindSizeLists(object.data(), object.size(), read).why, "no_lists"));
    memory = saved;
    // Its end before its start, past its capacity, or not a whole entry; its entries outside readable memory.
    PutU64(memory, 0x310, kBase + 0x3000 - 16);
    CHECK(!fs::FindSizeLists(object.data(), object.size(), read).found);
    memory = saved;
    PutU64(memory, 0x318, kBase + 0x3000);
    CHECK(!fs::FindSizeLists(object.data(), object.size(), read).found);
    memory = saved;
    PutU64(memory, 0x310, kBase + 0x3000 + 8);
    CHECK(!fs::FindSizeLists(object.data(), object.size(), read).found);
    memory = saved;
    PutU64(memory, 0x308, kBase + 0x9000);
    PutU64(memory, 0x310, kBase + 0x9010);
    PutU64(memory, 0x318, kBase + 0x9010);
    CHECK(!fs::FindSizeLists(object.data(), object.size(), read).found);
    memory = saved;
    // A pointer that is null or not 8-byte aligned.
    std::vector<uint8_t> broken = object;
    PutU64(broken, 0x150, 0);
    CHECK(!fs::FindSizeLists(broken.data(), broken.size(), read).found);
    PutU64(broken, 0x150, kBase + 0x304);
    CHECK(!fs::FindSizeLists(broken.data(), broken.size(), read).found);
    CHECK(!fs::FindSizeLists(nullptr, 0x300, read).found);

    // More entries than any display lists: refused; more distinct sizes than are kept: the first kMaxListSizes.
    fs::SizeList list;
    PutU64(memory, 0x408, kBase + 0x4000);
    PutU64(memory, 0x410, kBase + 0x4000 + 16ull * (fs::kMaxListEntries + 1));
    PutU64(memory, 0x418, kBase + 0x4000 + 16ull * (fs::kMaxListEntries + 1));
    CHECK(!fs::ReadSizeList(kBase + 0x400, read, list));
    for (uint32_t index = 0; index < fs::kMaxListSizes + 6; ++index) {
        PutU32(memory, 0x4000 + 16 * index, 640 + index);
        PutU32(memory, 0x4000 + 16 * index + 4, 480);
    }
    PutU64(memory, 0x410, kBase + 0x4000 + 16ull * (fs::kMaxListSizes + 6));
    PutU64(memory, 0x418, kBase + 0x4000 + 16ull * (fs::kMaxListSizes + 6));
    CHECK(fs::ReadSizeList(kBase + 0x400, read, list) && list.count == fs::kMaxListSizes && list.entries == fs::kMaxListSizes + 6);
    CHECK(list.sizes[2 * (fs::kMaxListSizes - 1)] == 640 + fs::kMaxListSizes - 1);

    // What the engine made of an ask for 2560x1440 in full screen (it had 3840x2160), written into the wanted struct.
    fs::ScreenBlock current, wanted;
    for (int mode = 0; mode < 3; ++mode) {
        current.width[mode] = wanted.width[mode] = 3840;
        current.height[mode] = wanted.height[mode] = 2160;
    }
    current.mode = wanted.mode = 1;
    const auto judge = [&](const fs::ScreenBlock* twin) { return fs::JudgeAsk(current, twin, 1, 2560, 1440, 3840, 2160); };
    // Both at the old size: the engine kept its own (fromsoftres.3's runs, 6 Dec 23:23).
    CHECK(judge(&wanted) == fs::AskOutcome::ePutBack && Same(fs::AskOutcomeName(judge(&wanted)), "put_back"));
    wanted.width[1] = 2560;
    wanted.height[1] = 1440;
    CHECK(judge(&wanted) == fs::AskOutcome::eWaiting && Same(fs::AskOutcomeName(judge(&wanted)), "waiting"));
    current.width[1] = 2560;
    current.height[1] = 1440;
    CHECK(judge(&wanted) == fs::AskOutcome::eTaken && Same(fs::AskOutcomeName(judge(&wanted)), "taken"));
    CHECK(judge(nullptr) == fs::AskOutcome::eTaken);   // no twin to tell apart: the struct holds it
    // The ask in the current struct only (fromsoftres.3's mistake, or the engine applying it a step at a time): what
    // counts is the wanted struct, which still holds the old size.
    wanted.width[1] = 3840;
    wanted.height[1] = 2160;
    CHECK(judge(&wanted) == fs::AskOutcome::ePutBack);
    current.width[1] = wanted.width[1] = 1920;
    current.height[1] = wanted.height[1] = 1080;
    CHECK(judge(&wanted) == fs::AskOutcome::eReplaced && Same(fs::AskOutcomeName(judge(&wanted)), "replaced"));
    current.width[1] = 3840;
    current.height[1] = 2160;
    CHECK(judge(nullptr) == fs::AskOutcome::ePutBack);
    current.mode = 2;
    CHECK(judge(&wanted) == fs::AskOutcome::eModeChanged && Same(fs::AskOutcomeName(judge(&wanted)), "mode_changed"));
    current.mode = 1;
    wanted.mode = 0;
    CHECK(judge(&wanted) == fs::AskOutcome::eModeChanged);
    CHECK(fs::JudgeAsk(current, nullptr, 3, 2560, 1440, 3840, 2160) == fs::AskOutcome::eModeChanged);
    // borderless.1: asked with a change to full screen, which the engine has not come to yet, and then has.
    fs::ScreenBlock before, after;
    before.mode = 2;
    after.mode = 1;
    after.width[1] = 1440;
    after.height[1] = 900;
    CHECK(fs::JudgeAsk(before, &after, 1, 1440, 900, 1920, 1080, true) == fs::AskOutcome::eWaiting);
    CHECK(fs::JudgeAsk(before, &after, 1, 1440, 900, 1920, 1080) == fs::AskOutcome::eModeChanged);
    CHECK(fs::JudgeAsk(after, &after, 1, 1440, 900, 1920, 1080, true) == fs::AskOutcome::eTaken);
    CHECK(fs::JudgeAsk(after, &before, 1, 1440, 900, 1920, 1080, true) == fs::AskOutcome::eModeChanged);
}

// fromsoftres.3: the size a DLSS mode takes where the engine takes only listed sizes, and the plan that asks for it.
void TestListedModeSize()
{
    // The modes Windows lists for a 3840x2160 display at 120 Hz (Elden Ring's player, 6 Dec 2026), each size once.
    const std::vector<uint32_t> display = {640, 480, 720, 480, 720, 576, 800, 600, 1176, 664, 1024, 768, 1280, 720, 1280, 768,
        1152, 864, 1280, 800, 1360, 768, 1366, 768, 1280, 960, 1280, 1024, 1600, 900, 1440, 1080, 1600, 1024, 1680, 1050,
        1600, 1200, 1920, 1080, 1920, 1200, 1920, 1440, 2048, 1536, 2560, 1440, 2560, 1600, 3840, 2160, 4096, 2160};
    const uint32_t count = uint32_t(display.size() / 2);
    uint32_t width = 0, height = 0;
    const auto take = [&](DlssMode mode, uint32_t outputWidth, uint32_t outputHeight, const std::vector<uint32_t>& listed) {
        return ListedModeSize(mode, outputWidth, outputHeight, listed.data(), uint32_t(listed.size() / 2), width, height);
    };
    // The modes' own sizes where they are listed.
    CHECK(take(DlssMode::eQuality, 3840, 2160, display) && width == 2560 && height == 1440);
    CHECK(take(DlssMode::ePerformance, 3840, 2160, display) && width == 1920 && height == 1080);
    CHECK(take(DlssMode::eUltraPerformance, 3840, 2160, display) && width == 1280 && height == 720);
    CHECK(take(DlssMode::eDlaa, 3840, 2160, display) && width == 3840 && height == 2160);
    // Balanced's 2227x1253 is not listed and no listed size is DLSS's Balanced: the nearest scale of the window's shape.
    CHECK(take(DlssMode::eBalanced, 3840, 2160, display) && width == 2560 && height == 1440);
    CHECK(DlssQualityFor(width, height, 3840, 2160) == DlssQuality::eQuality);
    // Without 1280x720: Ultra Performance takes 1366x768 (the window's shape within 0.1 %), not 1360x768 nor 1176x664.
    std::vector<uint32_t> no720;
    for (uint32_t index = 0; index < count; ++index)
        if (display[2 * index] != 1280 || display[2 * index + 1] != 720) {
            no720.push_back(display[2 * index]);
            no720.push_back(display[2 * index + 1]);
        }
    CHECK(take(DlssMode::eUltraPerformance, 3840, 2160, no720) && width == 1366 && height == 768);
    // A 2560x1440 window: Quality's 1707x960 is not listed; 1600x900 is DLSS's Quality there.
    CHECK(take(DlssMode::eQuality, 2560, 1440, display) && width == 1600 && height == 900);
    // Nothing listed DLSS upscales from (only the window's own size, or none): the mode's size, false.
    const std::vector<uint32_t> desktop = {3840, 2160};
    CHECK(!take(DlssMode::eQuality, 3840, 2160, desktop) && width == 2560 && height == 1440);
    CHECK(!take(DlssMode::ePerformance, 3840, 2160, {}) && width == 1920 && height == 1080);
    CHECK(!take(DlssMode::eDlaa, 3840, 2160, {2560, 1440}) && width == 3840 && height == 2160);
    CHECK(!ListedModeSize(DlssMode::eGame, 3840, 2160, display.data(), count, width, height));

    // The plan: the engine is asked for the listed size, and the game at it is at the mode.
    ResolutionInputs in;
    in.mode = DlssMode::eBalanced;
    in.scaledOutput = true;
    in.dlss = true;
    in.atWindow = true;
    in.engine = true;
    in.windowWidth = in.gameWidth = 3840;
    in.windowHeight = in.gameHeight = 2160;
    in.listed = display.data();
    in.listedCount = count;
    ResolutionStep step = PlanResolution(in);
    CHECK(step.ask && Same(step.why, "asking") && step.width == 2560 && step.height == 1440);
    in.askedMode = DlssMode::eBalanced;
    in.askedWidth = 2560;
    in.askedHeight = 1440;
    in.asks = 1;
    CHECK(!PlanResolution(in).ask && Same(PlanResolution(in).why, "asked"));
    in.gameWidth = 2560;
    in.gameHeight = 1440;
    CHECK(Same(PlanResolution(in).why, "at_mode"));
    // Not ready yet: the window's size (DLAA's), listed.
    in.ready = false;
    step = PlanResolution(in);
    CHECK(step.ask && step.mode == DlssMode::eDlaa && step.width == 3840 && step.height == 2160);
    // No list: the mode's own size, as before.
    in.ready = true;
    in.listed = nullptr;
    in.listedCount = 0;
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    in.askedMode = DlssMode::eGame;
    step = PlanResolution(in);
    CHECK(step.ask && step.width == 2227 && step.height == 1253);
}

// d3d12dlss.1: a DirectX 12 chain on the DLSS-G seat at its display's size while the game renders smaller.
void TestPlanOutput()
{
    struct Rect { int32_t left, top, right, bottom; };
    struct Point { int32_t x, y; };
    PresentGeometry geo{1280, 720, 1920, 1080};
    Rect left{}, right{};
    CHECK(geo.Map(Rect{0, 0, 201, 720}, left));
    CHECK(geo.Map(Rect{201, 0, 1280, 720}, right));
    CHECK(left.right == right.left && left.bottom == 1080 && right.right == 1920);
    CHECK(!geo.Map(Rect{-1, 0, 2, 2}, left) && !geo.Map(Rect{0, 0, 1281, 1}, left));
    CHECK(!geo.Map(Rect{1, 1, 1, 2}, left) && !geo.Map(Rect{1, 2, 2, 1}, left));
    Point delta{};
    CHECK(geo.Scroll(Rect{0, 0, 1280, 710}, Point{0, -10}, left, delta));
    CHECK(delta.x == 0 && delta.y == -15 && left.bottom == 1065);
    CHECK(!geo.Scroll(Rect{0, 0, 1280, 710}, Point{0, -11}, left, delta));
    CHECK(!geo.Scroll(Rect{0, 0, 40, 50}, Point{INT32_MIN, 0}, left, delta));
    geo = {1280, 720, 1280, 720};
    CHECK(geo.Map(Rect{9, 23, 50, 55}, right) && right.left == 9 && right.top == 23 && right.right == 50 && right.bottom == 55);
    geo.width = 0;
    CHECK(!geo.Map(Rect{0, 0, 1, 1}, left));

    // The proxy only submits work on the creation queue. No queues means ResizeBuffers.
    const uint32_t nodes[] = {0, 1, 2};
    unsigned checked = 0;
    const auto same = [&](uint32_t) { ++checked; return true; };
    CHECK(KeepsPresentationQueue(0, 16, nullptr, false, same));
    CHECK(!KeepsPresentationQueue(2, 16, nodes, false, same));
    CHECK(!KeepsPresentationQueue(0, 16, nullptr, true, same));
    CHECK(!KeepsPresentationQueue(17, 16, nodes, true, same));
    CHECK(checked == 0);
    CHECK(KeepsPresentationQueue(2, 16, nodes, true, same) && checked == 2);
    CHECK(!KeepsPresentationQueue(3, 16, nodes, true, same));
    CHECK(!KeepsPresentationQueue(3, 16, nullptr, true, [](uint32_t i) { return i != 2; }));
    CHECK(!KeepsPresentationQueue(1, 16, nodes, true, [](uint32_t) { return false; }));
    CHECK(KeepsPresentationQueue(16, 16, nullptr, true, same));

    struct Size { uint32_t width, height; };
    // The four modes' sizes on a 4K display: the chain at the display's size.
    const Size modes[] = {{2560, 1440}, {2227, 1253}, {1920, 1080}, {1280, 720}};
    for (const Size& game : modes) {
        const OutputPlan plan = PlanOutput(true, game.width, game.height, 3840, 2160);
        CHECK(plan.scaled && plan.width == 3840 && plan.height == 2160);
    }
    CHECK(PlanOutput(true, 1707, 960, 2560, 1440).scaled);   // Quality on a 1440p display
    // The display's own size (DLAA), larger, another shape, too small, unknown: the game's size, as before.
    const Size kept[] = {{3840, 2160}, {5120, 2880}, {2560, 1080}, {1024, 576}, {0, 0}};
    for (const Size& game : kept) {
        const OutputPlan plan = PlanOutput(true, game.width, game.height, 3840, 2160);
        CHECK(!plan.scaled && plan.width == game.width && plan.height == game.height);
    }
    OutputPlan plan = PlanOutput(true, 2560, 1440, 0, 0);
    CHECK(!plan.scaled && plan.width == 2560 && plan.height == 1440);
    // Not allowed (ScaleOutput off, no DLSS, a game window with a caption): the game's size.
    plan = PlanOutput(false, 2560, 1440, 3840, 2160);
    CHECK(!plan.scaled && plan.width == 2560 && plan.height == 1440);
    CHECK(Settings{}.scaleOutput);

    // The menu for such a chain: what to set the game to, then applied.
    ResolutionInputs in;
    in.mode = DlssMode::eQuality;
    CHECK(Same(PlanResolution(in).why, "d3d12_dlaa_only"));
    in.scaledOutput = true;
    in.dlss = true;
    in.atWindow = true;
    in.windowWidth = in.gameWidth = 3840;
    in.windowHeight = in.gameHeight = 2160;
    ResolutionStep step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "game_sets_resolution") && step.width == 2560 && step.height == 1440);
    in.gameWidth = 2560;
    in.gameHeight = 1440;
    CHECK(Same(PlanResolution(in).why, "at_mode"));
    in.mode = DlssMode::ePerformance;
    step = PlanResolution(in);
    CHECK(Same(step.why, "game_sets_resolution") && step.width == 1920 && step.height == 1080);
    in.mode = DlssMode::eQuality;
    in.ready = false;   // until the vectors are proven: the window's size (DLAA's), as for every game the mod does not set
    step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "game_sets_resolution") && step.mode == DlssMode::eDlaa && step.width == 3840);
    in.ready = true;
    in.dlss = false;
    CHECK(Same(PlanResolution(in).why, "dlss_off"));
}

// optiinput.6: steady presents before Unity's camera is changed. The Forest's quit: 17 ms frames, then 83 ms ones.
void TestPresentPace()
{
    PresentPace pace;
    CHECK(pace.SteadyMs(1000) == 0);
    uint64_t now = 1000;
    for (int i = 0; i < 200; ++i, now += 17) pace.Present(now);
    now -= 17;
    CHECK(Close(pace.UsualMs(), 17.0, 0.5));
    CHECK(pace.SteadyMs(now) >= kUnitySteadyMs);
    // Frames stretch to 83 ms: each one starts the count again, and the usual interval stays.
    for (int i = 0; i < 12; ++i) {
        now += 83;
        pace.Present(now);
        CHECK(pace.SteadyMs(now) == 0);
    }
    CHECK(Close(pace.UsualMs(), 17.0, 0.5));
    // No present at all for longer than a hitch: not steady either.
    CHECK(pace.SteadyMs(now + 200) == 0);
    // Frames back at 17 ms: steady again once kUnitySteadyMs have passed since the last slow one.
    const uint64_t hitch = now;
    for (now = hitch + 17; now - hitch < kUnitySteadyMs; now += 17) pace.Present(now);
    now -= 17;
    CHECK(pace.SteadyMs(now) < kUnitySteadyMs);
    now += 17;
    pace.Present(now);
    CHECK(pace.SteadyMs(now) >= kUnitySteadyMs);
    // A slow game (40 ms frames) is steady at its own pace; the hitch limit is three of its usual frames.
    PresentPace slow;
    for (now = 5000; now < 5000 + 4000; now += 40) slow.Present(now);
    now -= 40;
    CHECK(slow.SteadyMs(now) >= kUnitySteadyMs);
    now += 110;
    slow.Present(now);
    CHECK(slow.SteadyMs(now) >= kUnitySteadyMs);
    now += 200;
    slow.Present(now);
    CHECK(slow.SteadyMs(now) == 0);
    // A clock that went back starts again.
    slow.Present(100);
    CHECK(slow.SteadyMs(100) == 0);

    // The scene event is not asked on while frames are not steady; asked off whatever they do.
    SceneEventInputs in;
    in.wanted = true;
    in.nowMs = 10000;
    in.steadyMs = kUnitySteadyMs - 1;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.steadyMs = kUnitySteadyMs;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
    in.asked = true;
    in.lastAskMs = 1000;
    in.steadyMs = 0;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.wanted = false;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOff);
}

// The scene event on the game's main camera: when it is asked on, asked again, and asked off.
void TestSceneEvent()
{
    SceneEventInputs in;
    // Not wanted and never asked: nothing.
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    // Wanted: asked on at once.
    in.wanted = true;
    in.nowMs = 10000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
    // An ask on its way: nothing until the main thread took it.
    in.busy = true;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.busy = false;
    // Asked at 10 s; events come: never asked again while they do.
    in.asked = true;
    in.lastAskMs = 10000;
    in.lastEventMs = 11900;
    in.nowMs = 13000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.nowMs = 13899;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    // They stop (a new scene, a new main camera): asked again once the wait has passed since the last one.
    in.nowMs = 13900;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
    // None ever came: the wait counts from the ask.
    in.lastEventMs = 0;
    in.nowMs = 11999;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.nowMs = 12000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
    // A clock that went back is no reason to ask.
    in.nowMs = 5000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    // Not wanted any more (the game's own resolution picked, DLSS off): asked off once, then nothing.
    in.wanted = false;
    in.nowMs = 20000;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOff);
    in.asked = false;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    // Off is not asked while an ask is on its way either.
    in.asked = true;
    in.busy = true;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);

    // The wait: doubles after each ask that brought no event, up to the cap, and starts again once events come.
    CHECK(NextSceneWait(kSceneAskMs, false) == 2 * kSceneAskMs);
    CHECK(NextSceneWait(2 * kSceneAskMs, false) == 4 * kSceneAskMs);
    CHECK(NextSceneWait(kSceneAskMaxMs, false) == kSceneAskMaxMs);
    CHECK(NextSceneWait(kSceneAskMaxMs / 2 + 1, false) == kSceneAskMaxMs);
    CHECK(NextSceneWait(kSceneAskMaxMs, true) == kSceneAskMs);
    CHECK(NextSceneWait(0, false) == kSceneAskMs);
    // A wait of the cap is passed after the cap.
    in = SceneEventInputs{};
    in.wanted = in.asked = true;
    in.lastAskMs = 1000;
    in.waitMs = kSceneAskMaxMs;
    in.nowMs = 1000 + kSceneAskMaxMs - 1;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eNothing);
    in.nowMs = 1000 + kSceneAskMaxMs;
    CHECK(PlanSceneEvent(in) == SceneEventStep::eOn);
}

void TestDlssQuality()
{
    CHECK(DlssQualityFor(1920, 1080, 1920, 1080) == DlssQuality::eDlaa);
    CHECK(DlssQualityFor(2560, 1440, 3840, 2160) == DlssQuality::eQuality);            // 0.667
    CHECK(DlssQualityFor(1280, 720, 1920, 1080) == DlssQuality::eQuality);
    CHECK(DlssQualityFor(3456, 1944, 3840, 2160) == DlssQuality::eQuality);            // 0.9: quality's range reaches up
    CHECK(DlssQualityFor(2227, 1253, 3840, 2160) == DlssQuality::eBalanced);           // 0.58
    CHECK(DlssQualityFor(1920, 1080, 3840, 2160) == DlssQuality::ePerformance);        // 0.5
    CHECK(DlssQualityFor(1280, 720, 3840, 2160) == DlssQuality::eUltraPerformance);    // 0.333
    CHECK(DlssQualityFor(960, 540, 3840, 2160) == DlssQuality::eNone);                 // 0.25: below every mode
    CHECK(DlssQualityFor(3840, 2160, 1920, 1080) == DlssQuality::eNone);               // never shrinks
    CHECK(DlssQualityFor(1920, 1200, 1920, 1080) == DlssQuality::eNone);
    CHECK(DlssQualityFor(1280, 720, 2560, 1600) == DlssQuality::eNone);                // 0.5 by 0.45: not one scale
    CHECK(DlssQualityFor(1280, 720, 2560, 1448) == DlssQuality::ePerformance);         // within two percent
    CHECK(DlssQualityFor(0, 720, 1280, 720) == DlssQuality::eNone);
    CHECK(DlssQualityFor(1280, 720, 0, 0) == DlssQuality::eNone);

    CHECK(Same(DlssQualityName(DlssQuality::eNone), "none"));
    CHECK(Same(DlssQualityName(DlssQuality::eDlaa), "dlaa"));
    CHECK(Same(DlssQualityName(DlssQuality::eQuality), "quality"));
    CHECK(Same(DlssQualityName(DlssQuality::eBalanced), "balanced"));
    CHECK(Same(DlssQualityName(DlssQuality::ePerformance), "performance"));
    CHECK(Same(DlssQualityName(DlssQuality::eUltraPerformance), "ultra_performance"));

    const Settings defaults;
    CHECK(defaults.dlss && defaults.jitter && !defaults.dlssAnyMotion && !defaults.jitterFlipX && !defaults.jitterFlipY);
}

void TestJitter()
{
    CHECK(Close(Halton(1, 2), 0.5) && Close(Halton(2, 2), 0.25) && Close(Halton(3, 2), 0.75) && Close(Halton(4, 2), 0.125));
    CHECK(Close(Halton(1, 3), 1.0 / 3.0) && Close(Halton(2, 3), 2.0 / 3.0) && Close(Halton(3, 3), 1.0 / 9.0));
    CHECK(Halton(0, 2) == 0.0f && Halton(5, 1) == 0.0f && Halton(5, 0) == 0.0f);

    CHECK(JitterPhases(1920, 1920) == 8);
    CHECK(JitterPhases(2560, 3840) == 18);      // 8 x 1.5 x 1.5
    CHECK(JitterPhases(1920, 3840) == 32);
    CHECK(JitterPhases(1280, 3840) == 72);
    CHECK(JitterPhases(640, 3840) == 96);       // capped
    CHECK(JitterPhases(0, 3840) == 8 && JitterPhases(1920, 0) == 8);

    // Inside the pixel, a new offset every frame, the same sequence again after its phases, centred on the pixel.
    const uint32_t phases = 32;
    double sumX = 0.0, sumY = 0.0;
    bool inside = true, repeats = true, moves = true;
    for (uint64_t frame = 0; frame < phases; ++frame)
    {
        const JitterOffset offset = JitterAt(frame, phases);
        inside = inside && offset.x > -0.5f && offset.x < 0.5f && offset.y > -0.5f && offset.y < 0.5f;
        sumX += offset.x;
        sumY += offset.y;
        const JitterOffset again = JitterAt(frame + phases, phases);
        repeats = repeats && again.x == offset.x && again.y == offset.y;
        const JitterOffset next = JitterAt(frame + 1, phases);
        moves = moves && (next.x != offset.x || next.y != offset.y);
    }
    CHECK(inside);
    CHECK(repeats);
    CHECK(moves);
    CHECK(std::fabs(sumX / phases) < 0.05 && std::fabs(sumY / phases) < 0.05);
    CHECK(Close(JitterAt(0, 8).x, 0.0) && Close(JitterAt(0, 8).y, 1.0 / 3.0 - 0.5));
    CHECK(Close(JitterAt(5, 0).x, 0.0) && Close(JitterAt(5, 0).y, 1.0 / 3.0 - 0.5));   // no phases: one offset

    // jitteredge.1: DLAA's eight offsets go left or up in six, each a frame whose last column or row the viewport misses.
    uint32_t short_ = 0;
    for (uint64_t frame = 0; frame < 8; ++frame) short_ += JitterAt(frame, 8).x < 0.0f || JitterAt(frame, 8).y < 0.0f ? 1 : 0;
    CHECK(short_ == 6);
    // Whose offset a frame was drawn with: ours moves the viewport, the game's own its projection.
    struct Drawn { bool jitterDeclared = false, taaLeftOut = false, depthFresh = true, jittered = true, jitterMixed = false; };
    CHECK(OwnJitter(Drawn{}));
    CHECK(!OwnJitter(Drawn{.jitterDeclared = true}) && !OwnJitter(Drawn{.taaLeftOut = true}));
    CHECK(!OwnJitter(Drawn{.depthFresh = false}) && !OwnJitter(Drawn{.jittered = false}) && !OwnJitter(Drawn{.jitterMixed = true}));
}

DlssInputs GoodDlss(uint32_t renderWidth = 1920, uint32_t renderHeight = 1080, uint32_t outputWidth = 1920,
    uint32_t outputHeight = 1080)
{
    DlssInputs in;
    in.asked = in.ready = in.depth = in.motion = in.formatOk = true;
    in.feedWidth = in.inputWidth = renderWidth;
    in.feedHeight = in.inputHeight = renderHeight;
    in.outputWidth = outputWidth;
    in.outputHeight = outputHeight;
    return in;
}

void WarmUp(DlssGate& gate, const DlssInputs& in)
{
    for (uint32_t frame = 0; frame < kDlssWarmFrames; ++frame) gate.Update(in);
}

void TestCameraOffsets()
{
    // One that never moves tells nothing: its anti-aliasing is left to the game.
    CameraOffsets offsets;
    for (int frame = 0; frame < 100; ++frame) offsets.Add(0.0f, 0.0f);
    CHECK(!offsets.Moving() && !offsets.Known());
    CameraOffsets still;
    for (int frame = 0; frame < 100; ++frame) still.Add(0.25f, 0.25f);
    CHECK(!still.Known());
    // One that moved keeps being known while it stands still (Elden Ring, for a second at a time).
    CameraOffsets moving;
    moving.Add(0.375f, 0.056f);
    moving.Add(-0.375f, -0.056f);
    moving.Add(0.25f, -0.389f);
    CHECK(!moving.Known());
    moving.Add(-0.125f, -0.278f);
    CHECK(moving.Moving() && moving.Known() && moving.Back(1)[0] == -0.125f && moving.Back(4)[0] == 0.375f);
    for (int frame = 0; frame < 60; ++frame) moving.Add(0.0f, 0.0f);
    CHECK(!moving.Moving() && moving.Known() && moving.count == CameraOffsets::kFrames && moving.Back(1)[1] == 0.0f);
    // One axis is enough.
    CameraOffsets upright;
    for (int frame = 0; frame < 4; ++frame) upright.Add(0.0f, frame % 2 ? 0.2f : -0.2f);
    CHECK(upright.Known());
}

void TestDlssPlace()
{
    // placehold.1: DLSS runs at the game's anti-aliasing pass, on linear light. A frame that does not offer the pass is held and
    // not taken at the present, where DLSS would be made anew; the pass back, it goes on without a reset.
    DlssPlace place;
    DlssGate gate;
    DlssInputs in = GoodDlss(1280, 720);
    CHECK(!place.Away(true, false) && !place.Away(false, true));   // nothing ran yet: the present is as good a place
    WarmUp(gate, in);
    place.Ran(false, true);
    uint32_t made = 0;   // the evaluations that would have had DLSS made anew
    for (uint32_t frame = 0; frame < 40; ++frame) {
        const bool pass = frame % 10 != 3;
        DlssInputs next = in;
        if (!pass) {   // the finished picture, at the window's size: not the run's, and no reason to end it
            next.inputWidth = next.outputWidth;
            next.inputHeight = next.outputHeight;
        }
        next.away = place.Away(!pass, pass);
        const DlssStep step = gate.Update(next);
        CHECK(step.evaluate == pass && !step.reset && gate.Running() && step.state == DlssState::eRunning);
        if (!pass) CHECK(Same(step.why, "held_no_pass") && gate.WaitsOnGameTaa());
        if (step.evaluate) {
            if (place.linear != pass) ++made;
            place.Ran(!pass, pass);
        }
    }
    CHECK(made == 0 && gate.Holds() == 4);

    // The pass does not come back (the game's anti-aliasing was switched off): the run ends after a few frames, DLSS waits for
    // kFrames of them in all, warms up and runs at the present from then on, once.
    uint32_t frames = 0, evaluated = 0, first = 0;
    for (; frames < DlssPlace::kFrames + kDlssWarmFrames + 5; ++frames) {
        DlssInputs next = in;
        next.away = place.Away(true, false);
        const DlssStep step = gate.Update(next);
        if (frames < kDlssHoldFrames) CHECK(Same(step.why, "held_no_pass") && gate.Running());
        else if (frames < DlssPlace::kFrames) CHECK(Same(step.why, "pass_missing") && step.state == DlssState::eWarming && !gate.Running());
        if (!step.evaluate) continue;
        if (!evaluated++) {
            first = frames;
            CHECK(step.reset);
        }
        place.Ran(true, false);
    }
    CHECK(first == DlssPlace::kFrames + kDlssWarmFrames - 1 && evaluated == frames - first && !place.early);
    // The pass found again is taken at once.
    CHECK(!place.Away(false, true));

    // Pictures of one kind (a game that presents linear light): DLSS moves between them as before, nothing is made anew.
    DlssPlace same;
    same.Ran(false, true);
    CHECK(!same.Away(true, true));
    // Frames that were held count from the pass's last one, not over the whole session.
    DlssPlace often;
    often.Ran(false, true);
    for (uint32_t frame = 0; frame < 4 * DlssPlace::kFrames; ++frame) {
        CHECK(often.Away(true, false));
        CHECK(!often.Away(false, true));
    }
}

void TestDlssGateGameTaa()
{
    // The game's own anti-aliasing ran on the frame (alpha.32): DLSS waits, and says it waits on that alone; with the
    // pass left out it warms up and runs. Anything else missing comes first.
    DlssGate gate;
    DlssInputs in = GoodDlss();
    in.taaKept = true;
    DlssStep step = gate.Update(in);
    CHECK(!step.evaluate && Same(step.why, "game_taa_kept") && gate.WaitsOnGameTaa() && !gate.Running());
    in.motion = false;
    step = gate.Update(in);
    CHECK(Same(step.why, "no_proven_motion") && !gate.WaitsOnGameTaa());
    in.motion = true;
    in.taaKept = false;
    WarmUp(gate, in);
    CHECK(gate.Running() && !gate.WaitsOnGameTaa());
    // takeover.2: a frame or two of the pass are held, and DLSS goes on without a reset; it still asks for it to be left out.
    in.taaKept = true;
    for (uint32_t held = 0; held < kDlssHoldFrames; ++held) {
        step = gate.Update(in);
        CHECK(!step.evaluate && !step.reset && Same(step.why, "held_game_taa") && gate.Running() && gate.WaitsOnGameTaa());
    }
    in.taaKept = false;
    step = gate.Update(in);
    CHECK(step.evaluate && !step.reset && !gate.WaitsOnGameTaa());
    // One that stays ends the run, as another size does at once.
    in.taaKept = true;
    for (uint32_t held = 0; held < kDlssHoldFrames; ++held) gate.Update(in);
    CHECK(gate.Running());
    step = gate.Update(in);
    CHECK(!step.evaluate && Same(step.why, "game_taa_kept") && !gate.Running() && gate.WaitsOnGameTaa());
    DlssGate sized;
    DlssInputs other = GoodDlss();
    WarmUp(sized, other);
    other.taaKept = true;
    other.outputWidth *= 2;
    other.outputHeight *= 2;
    CHECK(sized.Running() && Same(sized.Update(other).why, "game_taa_kept") && !sized.Running());

    gate.Stop();
    CHECK(!gate.WaitsOnGameTaa() && !gate.Running());
    in.taaKept = false;
    WarmUp(gate, in);
    gate.Skipped();
    CHECK(!gate.Running() && gate.WaitsOnGameTaa());
    step = gate.Update(in);
    CHECK(step.evaluate && step.reset);
    gate.Skipped();
    in.motion = false;
    CHECK(!gate.Update(in).evaluate && !gate.WaitsOnGameTaa());

    // The warm-up asks for the pass to stay left out (taawarm.1), so a game whose pass comes back the frame after
    // nothing asks for it out warms up and runs. Before, it was kept on every other frame and DLSS never ran.
    DlssGate loop;
    DlssInputs frame = GoodDlss();
    bool askedOut = false, ran = false;
    uint32_t ranFrom = 0;
    for (uint32_t number = 1; number <= 4 * kDlssWarmFrames; ++number) {
        frame.taaKept = !askedOut;   // the feed's SetGameEffects for this frame came from the frame before
        step = loop.Update(frame);
        if (step.evaluate && !ran) {
            ran = true;
            ranFrom = number;
        }
        CHECK(!ran || step.evaluate);   // once it runs it keeps running
        askedOut = loop.Running() || loop.WaitsOnGameTaa();
    }
    CHECK(ran && ranFrom == kDlssWarmFrames + 1);
    // A warm-up frame asks for it out; one held back by anything but the pass does not.
    DlssGate warm;
    frame.taaKept = false;
    step = warm.Update(frame);
    CHECK(Same(step.why, "warming") && warm.WaitsOnGameTaa() && !warm.Running());
    frame.mixedJitter = true;
    step = warm.Update(frame);
    CHECK(Same(step.why, "mixed_jitter") && !warm.WaitsOnGameTaa());
}

void TestDynamicHistory()
{
    DlssGate gate;
    DlssInputs in = GoodDlss(1280, 720, 1920, 1080);
    in.range = {960, 540, 1344, 756};
    in.rangeQuality = DlssQuality::eQuality;
    for (unsigned frame = 1; frame <= 3 * kDlssWarmFrames; ++frame) {
        in.feedWidth = in.inputWidth = frame % 2 ? 1280 : 1024;
        in.feedHeight = in.inputHeight = frame % 2 ? 720 : 576;
        const auto step = gate.Update(in);
        CHECK(step.quality == DlssQuality::eQuality);
        CHECK(step.evaluate == (frame >= kDlssWarmFrames));
        CHECK(step.reset == (frame == kDlssWarmFrames));
    }
    in.feedWidth = in.inputWidth = 1440;
    in.feedHeight = in.inputHeight = 810;
    CHECK(gate.Update(in).state == DlssState::eUnsupported);
    CHECK(!gate.Running());
    in.feedWidth = in.inputWidth = 1280;
    in.feedHeight = in.inputHeight = 720;
    WarmUp(gate, in);
    in.outputWidth = 2560;
    in.outputHeight = 1440;
    CHECK(!gate.Update(in).evaluate);
    CHECK(ContainsRegion(2048, 1024, 768, 304, 1280, 720));
    CHECK(!ContainsRegion(2048, 1024, 769, 304, 1280, 720));
    CHECK(!ContainsRegion(2048, 1024, UINT32_MAX, 0, 16, 10));
    CHECK(!ContainsRegion(2048, 1024, 0, 16, 2048, UINT32_MAX));
}

// globalfix.1: a running DLSS rides through up to kDlssHoldFrames frames in a row without depth or proven vectors,
// held (not evaluated) with its history kept; one more, or other sizes, stop it as before. Nothing is held before a
// run, and a stop or a halt starts the count again.
void TestDlssGateHold()
{
    const DlssInputs good = GoodDlss(1280, 720, 1920, 1080);
    DlssInputs noDepth = good, noMotion = good;
    noDepth.depth = false;
    noMotion.motion = false;

    // One missed frame: held, then on with no reset and no warm-up.
    DlssGate gate;
    WarmUp(gate, good);
    CHECK(gate.Running() && gate.Holds() == 0u);
    DlssStep step = gate.Update(noDepth);
    CHECK(step.state == DlssState::eRunning && !step.evaluate && !step.reset && Same(step.why, "held_no_depth"));
    CHECK(step.quality == DlssQuality::eQuality && gate.Running() && gate.Held() == 1u && gate.Holds() == 1u);
    step = gate.Update(good);
    CHECK(step.state == DlssState::eRunning && step.evaluate && !step.reset && gate.Held() == 0u);

    // A moved depth target: kDepthVanishFrames without depth, then a frame or two without vectors, held as one streak.
    for (uint32_t frame = 0; frame < kDepthVanishFrames; ++frame) CHECK(!gate.Update(noDepth).evaluate);
    step = gate.Update(noMotion);
    CHECK(step.state == DlssState::eRunning && Same(step.why, "held_no_proven_motion"));
    CHECK(gate.Held() == kDepthVanishFrames + 1);
    step = gate.Update(good);
    CHECK(step.evaluate && !step.reset);
    CHECK(gate.Holds() == 1u + kDepthVanishFrames + 1u);

    // One frame past the hold: the run stops, with the reason as before, and warms up and resets again.
    for (uint32_t frame = 0; frame < kDlssHoldFrames; ++frame) CHECK(gate.Update(noDepth).state == DlssState::eRunning);
    step = gate.Update(noDepth);
    CHECK(step.state == DlssState::eWaitingDepth && Same(step.why, "no_depth") && !gate.Running() && gate.Held() == 0u);
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) CHECK(!gate.Update(good).evaluate);
    step = gate.Update(good);
    CHECK(step.evaluate && step.reset);

    // Other sizes while depth is missing: stopped at once.
    DlssInputs resized = noDepth;
    resized.inputWidth = resized.feedWidth = 960;
    resized.inputHeight = resized.feedHeight = 540;
    step = gate.Update(resized);
    CHECK(step.state == DlssState::eWaitingDepth && !gate.Running());

    // Nothing to hold before a run: the warm-up starts again.
    DlssGate cold;
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) cold.Update(good);
    step = cold.Update(noMotion);
    CHECK(step.state == DlssState::eWaitingMotion && cold.Holds() == 0u);
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) CHECK(!cold.Update(good).evaluate);
    CHECK(cold.Update(good).reset);

    // Stop (a failed evaluation) ends a hold streak: the next miss is held from the start of a new run only.
    DlssGate stopped;
    WarmUp(stopped, good);
    stopped.Update(noDepth);
    CHECK(stopped.Held() == 1u);
    stopped.Stop();
    CHECK(stopped.Held() == 0u && !stopped.Running());
    CHECK(stopped.Update(noDepth).state == DlssState::eWaitingDepth);

    // Switched off or unavailable is never held.
    DlssGate off;
    WarmUp(off, good);
    DlssInputs switched = noDepth;
    switched.asked = false;
    CHECK(off.Update(switched).state == DlssState::eOff && !off.Running());
}

void TestDlssMixedHolds()
{
    // A missed pass, the game's own TAA and a depth or vector gap can follow
    // each other with no new DLSS picture in between.
    const DlssInputs good = GoodDlss(2560, 1440, 3840, 2160);
    DlssInputs noDepth = good, noMotion = good, pass = good, taa = good;
    noDepth.depth = false;
    noMotion.motion = false;
    pass.away = true;
    taa.taaKept = true;
    const DlssInputs misses[]{noDepth, taa, noMotion, pass};
    for (uint32_t start = 0; start < 4; ++start) {
        DlssGate gate;
        WarmUp(gate, good);
        for (uint32_t frame = 0; frame < kDlssHoldFrames; ++frame) {
            const DlssStep held = gate.Update(misses[(start + frame) % 4]);
            CHECK(!held.evaluate && !held.reset && held.state == DlssState::eRunning);
        }
        CHECK(gate.Held() == kDlssHoldFrames && gate.Holds() == kDlssHoldFrames);
        const DlssStep resumed = gate.Update(good);
        CHECK(resumed.evaluate && !resumed.reset && !gate.Held());

        for (uint32_t frame = 0; frame < kDlssHoldFrames; ++frame)
            gate.Update(misses[(start + frame) % 4]);
        const DlssInputs& last = misses[(start + kDlssHoldFrames) % 4];
        const DlssStep expired = gate.Update(last);
        CHECK(!expired.evaluate && !gate.Running() && !gate.Held() && gate.Holds() == 2 * kDlssHoldFrames);
        CHECK(Same(expired.why, !last.depth ? "no_depth" : !last.motion ? "no_proven_motion" :
            last.away ? "pass_missing" : "game_taa_kept"));
        uint32_t evaluated = 0;
        for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame)
            evaluated += gate.Update(good).evaluate;
        const DlssStep fresh = gate.Update(good);
        CHECK(!evaluated && fresh.evaluate && fresh.reset);
    }
}

void TestDlssGate()
{
    // Good frames in a row: the last of the warm-up is evaluated, with a reset, and those after it without one.
    DlssGate gate;
    const DlssInputs good = GoodDlss();
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame)
    {
        const DlssStep warming = gate.Update(good);
        CHECK(warming.state == DlssState::eWarming && !warming.evaluate && !warming.reset && Same(warming.why, "warming"));
        CHECK(warming.quality == DlssQuality::eDlaa && !gate.Running());
    }
    DlssStep step = gate.Update(good);
    CHECK(step.state == DlssState::eRunning && step.evaluate && step.reset && step.quality == DlssQuality::eDlaa);
    CHECK(Same(step.why, "") && gate.Running());
    step = gate.Update(good);
    CHECK(step.state == DlssState::eRunning && step.evaluate && !step.reset);

    // Each thing that can be missing ends the run with its own reason; the run after it warms up and resets again.
    // Missing depth or vectors are held for kDlssHoldFrames frames first (globalfix.1, TestDlssGateHold).
    struct Case
    {
        void (*spoil)(DlssInputs&);
        DlssState state;
        const char* why;
        bool held;
    };
    const Case cases[] = {
        { [](DlssInputs& in) { in.asked = false; }, DlssState::eOff, "switched_off", false },
        { [](DlssInputs& in) { in.ready = false; }, DlssState::eUnavailable, "not_ready", false },
        { [](DlssInputs& in) { in.depth = false; }, DlssState::eWaitingDepth, "no_depth", true },
        { [](DlssInputs& in) { in.motion = false; }, DlssState::eWaitingMotion, "no_proven_motion", true },
        { [](DlssInputs& in) { in.outputWidth = 960; }, DlssState::eUnsupported, "scale", false },
        { [](DlssInputs& in) { in.formatOk = false; }, DlssState::eUnsupported, "format", false },
        { [](DlssInputs& in) { in.feedWidth = 1280; }, DlssState::eUnsupported, "depth_size", false },
        { [](DlssInputs& in) { in.mixedJitter = true; }, DlssState::eWarming, "mixed_jitter", false },
        { [](DlssInputs& in) { in.taaKept = true; }, DlssState::eWarming, "game_taa_kept", true },
    };
    for (const Case& entry : cases)
    {
        DlssGate fresh;
        WarmUp(fresh, good);
        CHECK(fresh.Running());
        DlssInputs bad = good;
        entry.spoil(bad);
        for (uint32_t frame = 0; entry.held && frame < kDlssHoldFrames; ++frame) {
            const DlssStep held = fresh.Update(bad);
            CHECK(held.state == DlssState::eRunning && !held.evaluate && !held.reset && fresh.Running());
        }
        const DlssStep stopped = fresh.Update(bad);
        CHECK(stopped.state == entry.state && !stopped.evaluate && !stopped.reset && Same(stopped.why, entry.why));
        CHECK(!fresh.Running());
        for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) CHECK(!fresh.Update(good).evaluate);
        const DlssStep again = fresh.Update(good);
        CHECK(again.evaluate && again.reset);
    }

    // Another size is another run: it warms up from its first frame. So does the run after Stop.
    DlssGate sized;
    WarmUp(sized, good);
    CHECK(sized.Running());
    const DlssInputs upscaled = GoodDlss(1280, 720, 1920, 1080);
    step = sized.Update(upscaled);
    CHECK(step.state == DlssState::eWarming && !step.evaluate && step.quality == DlssQuality::eQuality && !sized.Running());
    for (uint32_t frame = 2; frame < kDlssWarmFrames; ++frame) CHECK(!sized.Update(upscaled).evaluate);
    step = sized.Update(upscaled);
    CHECK(step.evaluate && step.reset && step.quality == DlssQuality::eQuality);
    sized.Stop();
    CHECK(!sized.Running());
    for (uint32_t frame = 1; frame < kDlssWarmFrames; ++frame) CHECK(!sized.Update(upscaled).evaluate);
    CHECK(sized.Update(upscaled).reset);

    // Jitter is given up once a running DLSS was stopped kDlssMixedStops times by a frame drawn with two offsets.
    // Such a frame while nothing runs is not counted.
    DlssGate mixed;
    DlssInputs torn = good;
    torn.mixedJitter = true;
    mixed.Update(torn);
    CHECK(mixed.JitterAllowed() && mixed.MixedStops() == 0);
    for (uint32_t stop = 1; stop <= kDlssMixedStops; ++stop)
    {
        CHECK(mixed.JitterAllowed());
        WarmUp(mixed, good);
        CHECK(mixed.Running());
        mixed.Update(torn);
        CHECK(mixed.MixedStops() == stop);
        mixed.Update(torn);
        CHECK(mixed.MixedStops() == stop);
    }
    CHECK(!mixed.JitterAllowed());
    WarmUp(mixed, good);
    CHECK(mixed.Running());   // DLSS itself goes on

    CHECK(Same(DlssStateName(DlssState::eOff), "off"));
    CHECK(Same(DlssStateName(DlssState::eUnavailable), "unavailable"));
    CHECK(Same(DlssStateName(DlssState::eWaitingDepth), "waiting_depth"));
    CHECK(Same(DlssStateName(DlssState::eWaitingMotion), "waiting_motion"));
    CHECK(Same(DlssStateName(DlssState::eUnsupported), "unsupported"));
    CHECK(Same(DlssStateName(DlssState::eWarming), "warming"));
    CHECK(Same(DlssStateName(DlssState::eRunning), "running"));
}
}

EffectRead Read(uintptr_t id, uint32_t width, uint32_t height, DXGI_FORMAT format, bool drawn, bool before = false)
{
    EffectRead read;
    read.id = id;
    read.width = width;
    read.height = height;
    read.format = format;
    read.drawn = drawn;
    read.drawnBefore = before;
    return read;
}

EffectWrite Write(uintptr_t id, uint32_t width, uint32_t height, DXGI_FORMAT format)
{
    EffectWrite write;
    write.id = id;
    write.width = width;
    write.height = height;
    write.format = format;
    return write;
}

// Subnautica's frame (census, 10 Nov): the blur's passes, its anti-aliasing, and the passes around them that read
// the vectors or what was made from them.
void TestGameEffects()
{
    constexpr uint32_t w = 3840, h = 2160;
    constexpr DXGI_FORMAT half4 = DXGI_FORMAT_R16G16B16A16_TYPELESS;
    EffectRead vectors = Read(163, w, h, DXGI_FORMAT_R16G16_TYPELESS, true);
    vectors.vectors = true;
    const EffectRead depth = Read(145, w, h, DXGI_FORMAT_R32G8X24_TYPELESS, true);

    // The blur's first pass: vectors and depth into a packed image. No picture: what it writes is made from them.
    {
        const EffectRead reads[] = {vectors, depth};
        const EffectWrite writes[] = {Write(186, w, h, DXGI_FORMAT_R10G10B10A2_TYPELESS)};
        const EffectVerdict verdict = JudgeEffect(reads, 2, writes, 1, w, h);
        CHECK(verdict.effect == GameEffect::eNone && verdict.makesFromVectors);
    }
    // Its tile passes read only what was made from the vectors.
    {
        EffectRead packed = Read(186, w, h, DXGI_FORMAT_R10G10B10A2_TYPELESS, true);
        packed.made = true;
        const EffectRead reads[] = {packed, depth};
        const EffectWrite writes[] = {Write(187, 1920, 1080, DXGI_FORMAT_R16G16_TYPELESS)};
        const EffectVerdict verdict = JudgeEffect(reads, 2, writes, 1, w, h);
        CHECK(verdict.effect == GameEffect::eNone && verdict.makesFromVectors);
    }
    // Its last pass: the picture, the packed image and the 34x19 tiles into the scene's picture.
    EffectRead picture = Read(151, w, h, half4, true);
    EffectRead packed = Read(186, w, h, DXGI_FORMAT_R10G10B10A2_TYPELESS, true);
    packed.made = true;
    EffectRead tiles = Read(190, 34, 19, DXGI_FORMAT_R16G16_TYPELESS, true);
    tiles.made = true;
    {
        const EffectRead reads[] = {picture, packed, tiles};
        const EffectWrite writes[] = {Write(136, w, h, half4)};
        const EffectVerdict verdict = JudgeEffect(reads, 3, writes, 1, w, h);
        CHECK(verdict.effect == GameEffect::eMotionBlur && verdict.picture == 0 && !verdict.makesFromVectors);
        // Not into the picture it reads.
        const EffectWrite same[] = {Write(151, w, h, half4)};
        CHECK(JudgeEffect(reads, 3, same, 1, w, h).effect == GameEffect::eNone);
        // Not with the history of a temporal pass among its reads.
        const EffectRead withHistory[] = {picture, packed, tiles, Read(153, w, h, half4, false, true)};
        CHECK(JudgeEffect(withHistory, 4, writes, 1, w, h).effect == GameEffect::eNone);
        // Not without the tiles: a pass that only reads a full-size image made from the vectors.
        const EffectRead noTiles[] = {picture, packed};
        CHECK(JudgeEffect(noTiles, 2, writes, 1, w, h).effect == GameEffect::eNone);
        // A bloom level of an eighth is no tile buffer.
        EffectRead eighth = Read(157, 480, 270, half4, true);
        eighth.made = true;
        const EffectRead bloom[] = {picture, packed, eighth};
        CHECK(JudgeEffect(bloom, 3, writes, 1, w, h).effect == GameEffect::eNone);
        // Two pictures of this frame: which one the pass shows is not known.
        const EffectRead two[] = {picture, packed, tiles, Read(193, w, h, half4, true)};
        CHECK(JudgeEffect(two, 4, writes, 1, w, h).effect == GameEffect::eNone);
        // Into a smaller or a two-channel target: no picture of the scene.
        const EffectWrite small[] = {Write(155, 1920, 1080, half4)};
        CHECK(JudgeEffect(reads, 3, small, 1, w, h).effect == GameEffect::eNone);
        const EffectWrite pair[] = {Write(155, w, h, DXGI_FORMAT_R16G16_TYPELESS)};
        CHECK(JudgeEffect(reads, 3, pair, 1, w, h).effect == GameEffect::eNone);
    }
    // The anti-aliasing: depth, vectors, this frame's picture and the history, into the picture and the next history.
    const EffectRead current = Read(193, w, h, half4, true);
    const EffectRead history = Read(153, w, h, half4, false, true);
    const EffectRead shadow = Read(147, w, h, DXGI_FORMAT_R32G8X24_TYPELESS, true);
    {
        const EffectRead reads[] = {depth, vectors, current, history, shadow};
        const EffectWrite writes[] = {Write(151, w, h, half4), Write(194, w, h, half4)};
        const EffectVerdict verdict = JudgeEffect(reads, 5, writes, 2, w, h);
        CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 2 && verdict.histories == 1);
        // A history drawn this frame already is this frame's picture: two of them, nothing decided.
        const EffectRead redrawn[] = {depth, vectors, current, Read(153, w, h, half4, true, true)};
        CHECK(JudgeEffect(redrawn, 4, writes, 2, w, h).effect == GameEffect::eNone);
        // Without the vectors themselves (only what was made from them) it is not the anti-aliasing.
        EffectRead madeOnly = packed;
        const EffectRead indirect[] = {depth, madeOnly, current, history};
        CHECK(JudgeEffect(indirect, 4, writes, 2, w, h).effect == GameEffect::eNone);
    }
    // Depth of field's circle of confusion: reads the vectors and the leftovers of the anti-aliasing pass, writes R8.
    {
        const EffectRead reads[] = {depth, vectors, current, history, shadow};
        const EffectWrite writes[] = {Write(196, w, h, DXGI_FORMAT_R8_TYPELESS)};
        const EffectVerdict verdict = JudgeEffect(reads, 5, writes, 1, w, h);
        CHECK(verdict.effect == GameEffect::eNone && !verdict.makesFromVectors);
    }
    // The final grading pass: the picture, depth of field's half-size image, the circle of confusion made from the
    // vectors, bloom: no tiles, no vectors themselves.
    {
        EffectRead confusion = Read(197, w, h, DXGI_FORMAT_R8_TYPELESS, true);
        confusion.made = true;
        const EffectRead reads[] = {Read(151, w, h, half4, true), Read(155, 1920, 1080, half4, true), confusion,
            Read(126, 960, 540, half4, true)};
        const EffectWrite writes[] = {Write(167, w, h, half4)};
        CHECK(JudgeEffect(reads, 4, writes, 1, w, h).effect == GameEffect::eNone);
    }
    // No scene size known yet: nothing.
    {
        const EffectRead reads[] = {picture, packed, tiles};
        const EffectWrite writes[] = {Write(136, w, h, half4)};
        CHECK(JudgeEffect(reads, 3, writes, 1, 0, 0).effect == GameEffect::eNone);
    }
    CHECK(PictureFormat(DXGI_FORMAT_R11G11B10_FLOAT) && PictureFormat(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB));
    CHECK(!PictureFormat(DXGI_FORMAT_R16G16_FLOAT) && !PictureFormat(DXGI_FORMAT_R8_UNORM) && !PictureFormat(DXGI_FORMAT_R32_FLOAT));
    CHECK(Same(GameEffectName(GameEffect::eMotionBlur), "motion_blur") && Same(GameEffectName(GameEffect::eTemporalAa), "temporal_aa"));
    const Settings defaults;
    CHECK(!defaults.gameMotionBlur && !defaults.gameTaa);
}

// Unreal Engine 4's compute anti-aliasing (STAR WARS Jedi: Fallen Order, alpha.23 trace): every scene texture bound to
// the pass, several pictures drawn this frame, the history drawn by the previous frame, outputs through UAVs.
void TestSceneRegion()
{
    // Unreal at 66.7 %: 2560x1440 of 3840x2160, at the origin.
    SceneRegion region = RegionOf(0.0f, 0.0f, 2560.0f, 1440.0f, 3840, 2160);
    CHECK(region.part && region.width == 2560 && region.height == 1440);
    // Rounded one way on one axis (2561x1441 at 66.7 %), and 50 %.
    CHECK(RegionOf(0.0f, 0.0f, 2561.0f, 1441.0f, 3840, 2160).part);
    CHECK(RegionOf(0.0f, 0.0f, 1920.0f, 1080.0f, 3840, 2160).part);
    // The whole target, a letterboxed view, one at an offset, a split screen, a tiny one, nothing: the whole target.
    region = RegionOf(0.0f, 0.0f, 3840.0f, 2160.0f, 3840, 2160);
    CHECK(!region.part && region.width == 3840 && region.height == 2160);
    CHECK(!RegionOf(0.0f, 276.0f, 3840.0f, 1608.0f, 3840, 2160).part);
    CHECK(!RegionOf(0.0f, 0.0f, 3840.0f, 1608.0f, 3840, 2160).part);
    CHECK(!RegionOf(640.0f, 0.0f, 2560.0f, 1440.0f, 3840, 2160).part);
    region = RegionOf(640,360,2560,1440,3840,2160,true);
    CHECK(region.part && region.x == 640 && region.y == 360 && region.width == 2560 && region.height == 1440);
    CHECK(!RegionOf(1281,1,2560,1440,3840,2160,true).part);
    CHECK(!RegionOf(1,721,2560,1440,3840,2160,true).part);
    CHECK(!RegionOf(-1,0,2560,1440,3840,2160,true).part);
    CHECK(!RegionOf(0.0f, 0.0f, 1920.0f, 2160.0f, 3840, 2160).part);
    CHECK(!RegionOf(0.0f, 0.0f, 32.0f, 18.0f, 3840, 2160).part);
    CHECK(!RegionOf(0.0f, 0.0f, 0.0f, 0.0f, 3840, 2160).part);
    CHECK(!RegionOf(0.0f, 0.0f, std::nanf(""), 1440.0f, 3840, 2160).part);
    // V1.8.1, Unreal Engine 5 at 67 % of 2560x1440: a view of 1716x965 in targets rounded up to 1716x968. DirectX 12 only
    // (`uniqueWindow`); a whole target, and one eight rows larger, are none.
    region = RegionOf(0,0,1716,965,1716,968,true);
    CHECK(region.part && !region.x && !region.y && region.width == 1716 && region.height == 965);
    CHECK(!RegionOf(0,0,1716,965,1716,968).part && !RegionOf(0,0,1716,968,1716,968,true).part && !RegionOf(0,0,1716,960,1716,968,true).part);
    SceneRegion window{};
    CHECK(WindowVotes::Decode(WindowVotes::Pack(0,0,1716,965),1716,968,window) && window.part && window.height == 965);
    CHECK(WindowVotes::Decode(WindowVotes::Pack(0,0,1716,968),1716,968,window) && !window.part);
    CHECK(!WindowVotes::Decode(0,1716,968,window) && !WindowVotes::Decode(WindowVotes::Pack(0,0,1716,900),1716,968,window));
    // The view's size from Unreal Engine's view buffer.
    {
        float buffer[64]{};
        const auto row = [&](int at, float x, float y, float z, float w) {
            buffer[at * 4] = x; buffer[at * 4 + 1] = y; buffer[at * 4 + 2] = z; buffer[at * 4 + 3] = w;
        };
        row(3, 1716, 965, 1.0f / 1716, 1.0f / 965);   // another buffer's size, with no targets after it
        CHECK(!UnrealViewRegion(buffer, 64, 1716, 968, region));
        row(8, 0, 0, 0, 0);
        row(9, 1716, 965, 1.0f / 1716, 1.0f / 965);
        row(11, 1716, 968, 1.0f / 1716, 1.0f / 968);
        CHECK(UnrealViewRegion(buffer, 64, 1716, 968, region) && region.part && region.width == 1716 && region.height == 965 && !region.x && !region.y);
        CHECK(!UnrealViewRegion(buffer, 64, 2560, 1440, region) && !UnrealViewRegion(buffer, 44, 1716, 968, region)
            && !UnrealViewRegion(nullptr, 64, 1716, 968, region));
        row(8, 4, 8, 0, 0);
        CHECK(!UnrealViewRegion(buffer, 64, 1716, 968, region));   // it would leave the targets
        row(8, 0, 0, 0, 0);
        row(9, 1716, 968, 1.0f / 1716, 1.0f / 968);
        CHECK(UnrealViewRegion(buffer, 64, 1716, 968, region) && !region.part && region.width == 1716 && region.height == 968);
    }
    // An upsampling pass of 8x8 groups covers 3840x2160 (480x270 groups); one over the scene's part does not, nor
    // one of 16x16 groups or one whose groups are not known.
    CHECK(CoversImage(480, 270, 3840, 2160));
    CHECK(!CoversImage(320, 180, 3840, 2160));
    CHECK(!CoversImage(240, 135, 3840, 2160));
    CHECK(!CoversImage(0, 0, 3840, 2160));
    // Unreal: the menu says to set its screen percentage, rather than its resolution.
    ResolutionInputs in;
    in.mode = DlssMode::eQuality;
    in.bridged = true;
    in.dlss = true;
    in.atWindow = true;
    in.windowWidth = 3840;
    in.windowHeight = 2160;
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    in.unreal = true;
    ResolutionStep step = PlanResolution(in);
    CHECK(!step.ask && Same(step.why, "screen_percentage") && step.width == 2560 && step.height == 1440);
    in.gameWidth = 2560;
    in.gameHeight = 1440;
    CHECK(Same(PlanResolution(in).why, "at_mode"));
    in.unreal = false;
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    CHECK(Same(PlanResolution(in).why, "game_sets_resolution"));
    // The mod sets the screen percentage itself (alpha.30): asking until the scene comes at the mode's size, which
    // counts within two pixels for Unreal (Balanced: 2227x1253 asked, the engine rounds up to 2228x1253).
    in.unreal = true;
    in.unrealControl = true;
    CHECK(Same(PlanResolution(in).why, "asking") && !PlanResolution(in).ask);
    in.mode = DlssMode::eBalanced;
    in.gameWidth = 2228;
    in.gameHeight = 1253;
    CHECK(Same(PlanResolution(in).why, "at_mode"));
    in.unreal = false;
    in.unrealControl = false;
    CHECK(!Same(PlanResolution(in).why, "at_mode"));
    // Vectors being proven again (alpha.32): an Unreal game the mod sets keeps the mode's size (waiting, not asked
    // back to DLAA's); any other game goes back to the window's size (here it is there already: waiting).
    in.unreal = true;
    in.unrealControl = true;
    in.ready = false;
    ResolutionStep relearning = PlanResolution(in);
    CHECK(relearning.mode == DlssMode::eBalanced && relearning.width == 2227 && Same(relearning.why, "waiting_for_motion"));
    in.gameWidth = 3840;
    in.gameHeight = 2160;
    relearning = PlanResolution(in);
    CHECK(relearning.mode == DlssMode::eBalanced && Same(relearning.why, "asking"));
    in.unrealControl = false;
    relearning = PlanResolution(in);
    CHECK(relearning.mode == DlssMode::eDlaa && Same(relearning.why, "waiting_for_motion"));
    in.ready = true;
}

void TestConsoleVariables()
{
    // An FConsoleVariable<float> as Unreal Engine 4.21 lays it out: vtable, help FString, flags, a bool, a delegate
    // (pointer, size), then the value twice.
    uint8_t object[96]{};
    const uint64_t vtable = 0x7FF612345678ull, help = 0x1F2E3D4C5B60ull;
    std::memcpy(object, &vtable, 8);
    std::memcpy(object + 8, &help, 8);
    const int32_t helpLength = 120, flags = 0x8001;
    std::memcpy(object + 16, &helpLength, 4);
    std::memcpy(object + 20, &helpLength, 4);
    std::memcpy(object + 24, &flags, 4);
    const float value = 100.0f;
    std::memcpy(object + 48, &value, 4);
    std::memcpy(object + 52, &value, 4);
    CHECK(ValuePairOffset(object, sizeof(object), 24, 1.0f, 400.0f) == 48);
    {
        const auto setting = [](float wanted) {
            uint32_t bits = 0;
            float read = 0.0f;
            std::memcpy(&bits, &wanted, sizeof(bits));
            return SettingNumber(bits, read) && read == wanted;
        };
        CHECK(setting(67.0f) && setting(100.0f) && setting(1.0f) && setting(66.666667f) && setting(58.823f) && setting(0.5f) && setting(400.0f));
        CHECK(!setting(0.0f) && !setting(-1.0f) && !setting(1e6f) && !setting(48.564705f) && !setting(std::nanf("")));
        float read = 0.0f;
        CHECK(!SettingNumber(0x00620061u, read) && !SettingNumber(0x000001F3u, read));   // text, and half an address
    }
    std::memcpy(object + 72, &value, 4);
    std::memcpy(object + 76, &value, 4);
    CHECK(ValuePairOffset(object, sizeof(object), 24, 1.0f, 400.0f) == -1); // ambiguous
    std::memset(object + 72, 0, 8);
    CHECK(ValuePairOffset(object, sizeof(object), SIZE_MAX, 1.0f, 400.0f) == -1);
    CHECK(ValuePairOffset(nullptr, 64, 24, 1.0f, 400.0f) == -1);
    // Zeros (padding, an empty delegate) are no value of 1 or more; a value the render thread has not caught up with
    // yet is no pair.
    const float other = 66.667f;
    std::memcpy(object + 52, &other, 4);
    CHECK(ValuePairOffset(object, sizeof(object), 24, 1.0f, 400.0f) == -1);
    std::memcpy(object + 56, &other, 4); // equal at +52, not aligned as a pair
    CHECK(ValuePairOffset(object, sizeof(object), 24, 1.0f, 400.0f) == -1);
    // An FConsoleVariable<int32> of the same layout: its pair at the same place.
    uint8_t ints[96]{};
    const int32_t one = 1, two = 2;
    std::memcpy(ints + 48, &one, 4);
    std::memcpy(ints + 52, &one, 4);
    int32_t read = -1;
    CHECK(IntPairAt(ints, sizeof(ints), 48, 0, 1, read) && read == 1);
    std::memcpy(ints + 52, &two, 4);
    CHECK(!IntPairAt(ints, sizeof(ints), 48, 0, 1, read));
    CHECK(!IntPairAt(ints, sizeof(ints), 92, 0, 1, read));
    CHECK(!IntPairAt(ints, sizeof(ints), SIZE_MAX, 0, 1, read));
    CHECK(!IntPairAt(ints, sizeof(ints), 28, 0, 1, read));
    ConsoleOverride control;
    uint32_t gameValue = 100;
    const auto replace = [&](uint32_t expected, uint32_t desired) {
        if (gameValue != expected) return false;
        gameValue = desired;
        return true;
    };
    CHECK(control.Update(true, gameValue, 100, replace) && !control.owned);  // already the game's
    CHECK(!control.Update(true, 90, 50, replace) && !control.owned && gameValue == 100);
    CHECK(control.Update(true, gameValue, 50, replace) && control.owned && gameValue == 50);
    CHECK(control.Update(true, gameValue, 67, replace) && gameValue == 67);
    CHECK(control.Update(false, gameValue, 0, replace) && !control.owned && gameValue == 100);
    CHECK(control.Update(true, gameValue, 50, replace));
    gameValue = 80;   // another writer won the race after our read
    CHECK(!control.Update(false, 50, 0, replace) && gameValue == 80);
    CHECK(control.Update(false, gameValue, 0, replace) && !control.owned && gameValue == 80);
    CHECK(control.Update(true, gameValue, 67, replace));
    gameValue = 90;   // game changed the setting while the override was active
    CHECK(control.Update(true, gameValue, 67, replace));
    CHECK(control.Update(false, gameValue, 0, replace) && gameValue == 90);
    // FConsoleManager's map entry: the name's buffer, its length with the zero ("r.ScreenPercentage": 19), its
    // capacity, the object.
    ConsoleMapEntry entry;
    entry.name = 0x2A0000001230ull;
    entry.length = 19;
    entry.capacity = 19;
    entry.object = 0x2A0000004560ull;
    CHECK(ConsoleEntryOf(entry, 0x2A0000001230ull, 19));
    CHECK(!ConsoleEntryOf(entry, 0x2A0000001230ull, 24));
    entry.capacity = 12;
    CHECK(!ConsoleEntryOf(entry, 0x2A0000001230ull, 19));
    entry.capacity = 19;
    entry.object = 0x2A0000004561ull;
    CHECK(!ConsoleEntryOf(entry, 0x2A0000001230ull, 19));
    // indiefix.2: the game's static record of a variable names the object and, inside it, the value.
    CHECK(ConsoleRecordOffset(0x2A0000004560ull, 0x2A0000004560ull + 72, 24, 512) == 72);
    CHECK(ConsoleRecordOffset(0x2A0000004560ull, 0x2A0000004560ull + 236, 24, 512) == 236);
    CHECK(ConsoleRecordOffset(0x2A0000004560ull, 0x2A0000004560ull + 504, 24, 512) == 504);
    CHECK(ConsoleRecordOffset(0x2A0000004560ull, 0x2A0000004560ull + 508, 24, 512) == -1);
    CHECK(ConsoleRecordOffset(0x2A0000004560ull, 0x2A0000004560ull + 8, 24, 512) == -1);    // its help text
    CHECK(ConsoleRecordOffset(0x2A0000004560ull, 0x2A0000004560ull + 73, 24, 512) == -1);
    CHECK(ConsoleRecordOffset(0x2A0000004560ull, 0x7FF612345678ull, 24, 512) == -1);        // the next static's vtable
    CHECK(ConsoleRecordOffset(0x2A0000004560ull, 0, 24, 512) == -1 && ConsoleRecordOffset(0, 72, 24, 512) == -1);
    uint32_t bits = 1;
    CHECK(SamePairAt(object, sizeof(object), 80, bits) && !bits);                            // 0 is a value there
    CHECK(!SamePairAt(object, sizeof(object), 48, bits) && !SamePairAt(object, sizeof(object), 92, bits));
    CHECK(!SamePairAt(object, sizeof(object), 81, bits) && !SamePairAt(nullptr, 96, 48, bits));
    const auto percentage = [](float wanted) {
        uint32_t raw = 0;
        float read = 1.0f;
        std::memcpy(&raw, &wanted, sizeof(raw));
        return PercentageValue(raw, read);
    };
    CHECK(percentage(0.0f) && percentage(-1.0f) && percentage(66.667f) && percentage(400.0f));
    CHECK(!percentage(1e6f) && !percentage(-1e6f) && !percentage(std::nanf("")));
}

void TestComputeEffects()
{
    constexpr uint32_t w = 3840, h = 2160;
    EffectRead vectors = Read(35, w, h, DXGI_FORMAT_R16G16_UNORM, true, true);
    vectors.vectors = true;
    vectors.order = 3;
    EffectRead depth = Read(44, w, h, DXGI_FORMAT_R24G8_TYPELESS, true, true);
    depth.order = 1;
    EffectRead gbufferA = Read(24, w, h, DXGI_FORMAT_R10G10B10A2_TYPELESS, true, true);
    gbufferA.order = 2;
    EffectRead gbufferB = Read(90, w, h, DXGI_FORMAT_B8G8R8A8_TYPELESS, true, true);
    gbufferB.order = 4;
    EffectRead sceneColour = Read(10, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, true, true);
    sceneColour.order = 9;
    const EffectRead history = Read(11, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, false, true);
    const EffectWrite outputs[] = {Write(12, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT), Write(13, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)};
    {
        const EffectRead reads[] = {depth, gbufferA, gbufferB, sceneColour, vectors, history};
        const EffectVerdict verdict = JudgeComputeEffect(reads, 6, outputs, 2, w, h);
        CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 3 && verdict.histories == 1 && verdict.pictures == 3);
        // The full-screen rule finds nothing in it: three pictures of this frame.
        CHECK(JudgeEffect(reads, 6, outputs, 2, w, h).effect == GameEffect::eNone);
    }
    // The picture is the one drawn into last, wherever it is among the reads.
    {
        const EffectRead reads[] = {sceneColour, history, vectors, gbufferB, depth};
        const EffectVerdict verdict = JudgeComputeEffect(reads, 5, outputs, 2, w, h);
        CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 0);
    }
    // No history: a pass of this frame only (a light or reflection pass).
    {
        const EffectRead reads[] = {depth, gbufferA, sceneColour, vectors};
        CHECK(JudgeComputeEffect(reads, 4, outputs, 2, w, h).effect == GameEffect::eNone);
    }
    // No vectors.
    {
        const EffectRead reads[] = {depth, sceneColour, history};
        CHECK(JudgeComputeEffect(reads, 3, outputs, 2, w, h).effect == GameEffect::eNone);
    }
    // Writing the picture it reads, only a reduced image, a picture wider or taller than the scene, or something of the
    // scene's size that is no picture: not the anti-aliasing. A reduced copy beside its output is (Unreal's half-size
    // copy for bloom).
    {
        const EffectRead reads[] = {depth, sceneColour, vectors, history};
        const EffectWrite same[] = {Write(10, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 4, same, 1, w, h).effect == GameEffect::eNone);
        const EffectWrite half[] = {Write(12, w / 2, h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 4, half, 1, w, h).effect == GameEffect::eNone);
        const EffectWrite withHalf[] = {Write(12, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT), Write(14, w / 2, h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 4, withHalf, 2, w, h).effect == GameEffect::eTemporalAa);
        const EffectWrite wider[] = {Write(12, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT), Write(14, w * 2, h / 2, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 4, wider, 2, w, h).effect == GameEffect::eNone);
        const EffectWrite mask[] = {Write(12, w, h, DXGI_FORMAT_R8_UNORM)};
        CHECK(JudgeComputeEffect(reads, 4, mask, 1, w, h).effect == GameEffect::eNone);
        CHECK(JudgeComputeEffect(reads, 4, outputs, 0, w, h).effect == GameEffect::eNone);
    }
    // Unreal below 100 % screen percentage (alpha.31): the scene's targets at its render size (1920x1080 at 50 %), the
    // pass reads them and its history at the output's size, and writes the output's size.
    {
        constexpr uint32_t sw = 1920, sh = 1080;
        EffectRead lowVectors = Read(35, sw, sh, DXGI_FORMAT_R16G16_UNORM, true, true);
        lowVectors.vectors = true;
        lowVectors.order = 2;
        EffectRead scene = Read(10, sw, sh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, true);
        scene.order = 5;
        const EffectRead upHistory = Read(11, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, false, true);
        const EffectRead reads[] = {scene, lowVectors, upHistory};
        const EffectWrite output[] = {Write(12, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        const EffectVerdict verdict = JudgeComputeEffect(reads, 3, output, 1, sw, sh);
        CHECK(JudgePixelEffect(reads, 3, output, 1, sw, sh, true).effect == GameEffect::eTemporalAa);
        CHECK(JudgePixelEffect(reads, 3, output, 1, sw, sh, false).effect == GameEffect::eNone);
        const EffectRead lowHistory[] = {scene, lowVectors, Read(11,sw,sh,scene.format,false,true)};
        CHECK(JudgePixelEffect(lowHistory, 3, output, 1, sw, sh, true).effect == GameEffect::eNone);
        const EffectRead extraPicture[] = {scene, lowVectors, upHistory, scene};
        CHECK(JudgePixelEffect(extraPicture, 4, output, 1, sw, sh, true).effect == GameEffect::eNone);
        const EffectWrite extraTarget[] = {output[0],Write(13,w,h,output[0].format)};
        CHECK(JudgePixelEffect(reads, 3, extraTarget, 2, sw, sh, true).effect == GameEffect::eNone);
        CHECK(verdict.effect == GameEffect::eTemporalAa && verdict.picture == 0 && verdict.histories == 1);
        // An output of another shape, or more than four times the scene, is no image of it.
        const EffectWrite wide[] = {Write(12, w, sh, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 3, wide, 1, sw, sh).effect == GameEffect::eNone);
        const EffectWrite huge[] = {Write(12, sw * 5, sh * 5, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        CHECK(JudgeComputeEffect(reads, 3, huge, 1, sw, sh).effect == GameEffect::eNone);
        CHECK(ShapedLike(3840, 2160, 1920, 1080) && ShapedLike(1920, 1080, 1920, 1080) && ShapedLike(3840, 2160, 2560, 1440));
        CHECK(!ShapedLike(1280, 720, 1920, 1080) && !ShapedLike(3840, 1600, 1920, 1080) && !ShapedLike(3840, 2160, 0, 0));
        // V1.8.1: the scene's size rounded up to whole blocks (67 % of 2560x1440, 1716x965 in 1716x968), and Abiotic Factor's
        // pass at it: an R11G11B10 picture and an R16G16B16A16 history and output at the window's size.
        CHECK(ShapedLike(2560, 1440, 1716, 968) && !ShapedLike(2560, 1600, 1716, 968) && !ShapedLike(2560, 1400, 1716, 968));
        EffectRead blockVectors = Read(3, 1716, 968, DXGI_FORMAT_R16G16B16A16_UNORM, true);
        blockVectors.vectors = true;
        EffectRead blockPicture = Read(1, 1716, 968, DXGI_FORMAT_R11G11B10_FLOAT, true);
        blockPicture.order = 7;
        const EffectRead blocks[] = {blockPicture, Read(2, 1716, 968, DXGI_FORMAT_R32G8X24_TYPELESS, true),
            blockVectors, Read(4, 2560, 1440, DXGI_FORMAT_R16G16B16A16_FLOAT, false, true)};
        const EffectWrite shown[] = {Write(5, 2560, 1440, DXGI_FORMAT_R16G16B16A16_FLOAT)};
        const EffectVerdict judged = JudgeComputeEffect(blocks, 4, shown, 1, 1716, 968);
        CHECK(judged.effect == GameEffect::eTemporalAa && judged.picture == 0 && judged.pictures == 1 && judged.histories == 1);
        const bool wholeOutput[] = {true};
        const TaaOutputs placed = PlaceTaaOutputs(blocks[0], shown, wholeOutput, 1, 320, 180);
        CHECK(placed.dlss == 0 && !placed.takes && !placed.others);
    }
    // No picture of this frame: a pass that only reads last frame's (a history copy).
    {
        const EffectRead reads[] = {vectors, history};
        CHECK(JudgeComputeEffect(reads, 2, outputs, 2, w, h).effect == GameEffect::eNone);
    }
}

// Frames of a pass's constants: 64 floats each, a frame counter, the time, a colour, the offset in some unit, and
// (where asked) last frame's offset next to it, and a dither value that repeats but is not centred.
std::vector<float> JitterRows(uint32_t frames, uint32_t period, float scaleX, float scaleY, uint32_t at, bool previous, float spread = 0.75f)
{
    std::vector<float> rows(size_t(frames) * 64, 0.0f);
    for (uint32_t frame = 0; frame < frames; ++frame)
    {
        float* row = rows.data() + size_t(frame) * 64;
        const uint32_t sample = (frame + 3) % period;
        const auto offset = [&](uint32_t s, uint32_t axis) {
            return (Halton(s + 1, axis ? 3u : 2u) - 0.5f) * spread / (axis ? scaleY : scaleX);
        };
        row[0] = float(frame);                       // a counter
        row[1] = 0.016f * float(frame);              // time
        row[2] = 0.25f; row[3] = 0.5f; row[4] = 0.75f; row[5] = 1.0f;
        row[at] = offset(sample, 0);
        row[at + 1] = offset(sample, 1);
        if (previous) {
            const uint32_t before = (frame + 2) % period;
            row[at + 2] = offset(before, 0);
            row[at + 3] = offset(before, 1);
        }
        row[40] = Halton(sample + 1, 5u);           // a dither value in [0, 1): repeats, not centred
        row[41] = Halton(sample + 1, 7u);
    }
    return rows;
}

// Subnautica's temporal anti-aliasing constants as the game logged them on 14 Nov (alpha.10): four constant buffers of
// 64 floats a frame, 36 read of the first two (the rest NaN). Its camera offset repeats every 4 frames, between 0 and
// +0.225 pixel across and 0 and +0.4 down (never centred): in texture coordinates at slot 0 floats 24-25, and in clip
// space in its projection at slot 2 floats 32-33; slot 2 floats 52-53 move with it in another matrix, slot 1 floats
// 0-3 grow with time, and slot 1 and slot 3 hold values that wobble every 4th frame but are 1 or more.
// `uvPair` false: slot 0 floats 24-25 held at 0, as an engine keeping the offset only in its projection would.
std::vector<float> SubnauticaRows(uint32_t frames, bool uvPair)
{
    constexpr uint32_t stride = 256;
    static const float uvX[4] = {3.90625e-05f, 1.95313e-05f, 5.85938e-05f, 0.0f};
    static const float uvY[4] = {0.000185185f, 0.000123457f, 6.17284e-05f, 0.0f};
    static const float clipX[4] = {7.81546e-05f, 3.90531e-05f, 0.000117159f, 0.0f};
    static const float clipY[4] = {0.000370367f, 0.000246912f, 0.000123456f, 0.0f};
    static const float otherX[4] = {8.02179e-05f, 4.00841e-05f, 0.000120252f, 0.0f};
    static const float otherY[4] = {0.000213832f, 0.000142554f, 7.12772e-05f, 0.0f};
    static const float slot0[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0.000260417f, 0.000462963f, 3840, 2160, 1, 1, 0, 0,
        0.000260417f, 0.000462963f, 3840, 2160, 0.000260417f, 0.000462963f, 3840, 2160, 0, 0, -6.5f, -6.5f, 0.3f, 0, 0, 0,
        0.9f, 0.68f, 6000, 0};
    static const float slot1[36] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 1.75f, -0.0f, 0, -1, 0.3f, 1000, 0.001f, 3840, 2160, 1.00026f, 1.00046f, 3332.33f, 1, 3.33233f, 0.00100017f,
        8.88889f, 5, 0, 0};
    static const float slot2[64] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0.974279f, 0, 0, 0, 0, 1.73205f, 0, 0,
        0, 0, -1.0006f, -1, 0, 0, -0.60018f, 0, 1.0264f, 0, -0.0f, 0, 0, 0.57735f, -0.0f, 0,
        0, 0, -0.0f, -1.66617f, 0, 0, -1, 1.66717f, 1, 0, 0, 0, 0, 0.971961f, -0.235142f, 0};
    static const float slot3[64] = {0, 1.23709f, 2.1201f, 6.59838f, 0, 0.352369f, 5.77711f, 48.9945f, 0, -1.41708f, 13.0911f,
        251.583f, 0, -4.95598f, 27.7192f, 1127.94f, 6.59838f, 48.9945f, 251.583f, 1127.94f, -0.000532557f, 1, 0.0481185f, 0,
        0, 0, 0, 0, 0, 0, 0, 0,
        -0.0752677f, -0.0337886f, 0.0204189f, 0, -3.7141e-09f, 0.0806072f, 0.0216115f, 0, 0.0609506f, -0.0417254f, 0.0252152f, 0,
        0.12085f, 0.238769f, 0.0299609f, 1,
        -0.0276219f, -0.0123998f, 0.0147961f, 0, -1.36301e-09f, 0.0295814f, 0.0156603f, 0, 0.0223678f, -0.0153125f, 0.0182716f, 0,
        0.62085f, 0.327881f, 0.106432f, 1};
    std::vector<float> rows(size_t(frames) * stride, std::nanf(""));
    for (uint32_t frame = 0; frame < frames; ++frame)
    {
        float* row = rows.data() + size_t(frame) * stride;
        const uint32_t sample = frame % 4;
        for (uint32_t index = 0; index < 36; ++index)
        {
            row[index] = slot0[index];
            row[64 + index] = slot1[index];
        }
        for (uint32_t index = 0; index < 64; ++index)
        {
            row[128 + index] = slot2[index];
            row[192 + index] = slot3[index];
        }
        if (uvPair) {
            row[24] = uvX[sample];
            row[25] = uvY[sample];
        }
        for (uint32_t index = 0; index < 4; ++index) row[64 + index] = 0.0318929f * float(index + 1) * (1.0f + 0.04f * float(frame));
        row[64 + 22] = sample == 3 ? 999.936f : 1000.0f;
        row[64 + 23] = sample == 3 ? 0.00100006f : 0.001f;
        row[128 + 32] = clipX[sample];
        row[128 + 33] = clipY[sample];
        row[128 + 52] = otherX[sample];
        row[128 + 53] = otherY[sample];
        if (sample == 3)
            for (const uint32_t index : {3u, 5u, 6u, 7u, 9u, 10u, 11u}) row[192 + index] *= 1.00002f;
    }
    return rows;
}

void TestGameJitter()
{
    constexpr uint32_t w = 1920, h = 1080;
    // In texture coordinates, period 8 (Unity's post-processing stack): found, as "uv".
    {
        const std::vector<float> rows = JitterRows(64, 8, float(w), float(h), 12, false);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 12 && find.period == 8 && Same(find.unit, "uv"));
        CHECK(Close(find.scaleX, float(w)) && Close(find.scaleY, float(h)));
    }
    // In pixels, period 16, with last frame's offset stored after it: this frame's is the one found.
    {
        const std::vector<float> rows = JitterRows(64, 16, 1.0f, 1.0f, 20, true);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 20 && find.period == 16 && Same(find.unit, "pixels") && find.candidates >= 2);
    }
    // Last frame's offset stored first: still this frame's.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 30, true);
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            float* row = rows.data() + size_t(frame) * 64;
            std::swap(row[30], row[32]);
            std::swap(row[31], row[33]);
        }
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 32 && find.period == 8);
    }
    // Last frame's offset at 20 and this frame's at 22 (the float pair 21-22 mixes them): this frame's.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 20, true);
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            float* row = rows.data() + size_t(frame) * 64;
            std::swap(row[20], row[22]);
            std::swap(row[21], row[23]);
        }
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 22);
    }
    // In clip space (twice the texture-coordinate value): "clip", at half the scene's size per unit.
    {
        const std::vector<float> rows = JitterRows(64, 8, float(w) * 0.5f, float(h) * 0.5f, 8, false);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 8 && Same(find.unit, "clip") && Close(find.scaleX, float(w) * 0.5f));
    }
    // Unreal Engine 4's view buffer: the offset in its projection (clip space, y up) at floats 8-9 and in pixels
    // (TemporalAAParams.zw) at floats 22-23: the pixels are taken, though the projection's come first.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 22, false);
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            float* row = rows.data() + size_t(frame) * 64;
            row[8] = row[22] * 2.0f / float(w);
            row[9] = -row[23] * 2.0f / float(h);
        }
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 22 && find.period == 8 && Same(find.unit, "pixels") && find.candidates >= 2);
    }
    // Subnautica's, never centred (alpha.10 found nothing in the game): the texture-coordinate pair at slot 0 floats 24-25,
    // period 4, 0.15 pixel across in the first frame; without it, the projection's at slot 2 floats 32-33, in clip space.
    {
        constexpr uint32_t sw = 3840, sh = 2160;
        const std::vector<float> rows = SubnauticaRows(64, true);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 256, 64, sw, sh);
        CHECK(find.found && find.index == 24 && find.period == 4 && Same(find.unit, "uv"));
        CHECK(Close(find.scaleX, float(sw)) && Close(find.scaleY, float(sh)));
        CHECK(std::fabs(rows[24] * find.scaleX - 0.15f) < 1e-4f && std::fabs(rows[25] * find.scaleY - 0.4f) < 1e-4f);
        const std::vector<float> projection = SubnauticaRows(64, false);
        const GameJitterFind clip = FindGameJitter(projection.data(), 64, 256, 64, sw, sh);
        CHECK(clip.found && clip.index == 128 + 32 && clip.period == 4 && Same(clip.unit, "clip"));
        CHECK(std::fabs(projection[128 + 32] * clip.scaleX - 0.15f) < 1e-3f && std::fabs(projection[128 + 33] * clip.scaleY - 0.4f) < 1e-3f);
    }
    // A pattern moving one axis at a time (a rotated grid of four): each axis changes every other frame; found.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        static const float grid[4][2] = {{-0.25f, -0.25f}, {0.25f, -0.25f}, {0.25f, 0.25f}, {-0.25f, 0.25f}};
        for (uint32_t frame = 0; frame < 64; ++frame)
        {
            rows[size_t(frame) * 64 + 12] = grid[frame % 4][0];
            rows[size_t(frame) * 64 + 13] = grid[frame % 4][1];
        }
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 12 && find.period == 4 && Same(find.unit, "pixels"));
    }
    // A pair never spans two constant buffers: at the last float of a 32-float block it is not found there.
    {
        const std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 31, false);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 32, w, h);
        CHECK(!find.found || find.index != 31);
    }
    // No offset at all (a game without one): nothing, though the dither repeats.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        for (uint32_t frame = 0; frame < 64; ++frame) rows[size_t(frame) * 64 + 12] = rows[size_t(frame) * 64 + 13] = 0.0f;
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(!find.found);
        // The log's account: the dither (repeating every 8 frames, reaching 0.8 and 0.86) was the first to repeat.
        CHECK(find.outOfPixel >= 1 && find.nearIndex == 40 && find.nearPeriod == 8 && find.steady >= 1 && find.notNumbers >= 1);
        CHECK(Close(find.nearX, 0.8f) && find.nearY > 0.85f && find.nearY < 0.86f);
    }
    // An offset that never repeats (random each frame): nothing, DLSS could not know this frame's in time.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        uint32_t seed = 12345;
        for (uint32_t frame = 0; frame < 64; ++frame)
            for (uint32_t axis = 0; axis < 2; ++axis)
            {
                seed = seed * 1664525u + 1013904223u;
                rows[size_t(frame) * 64 + 12 + axis] = float(seed >> 8) / 16777216.0f - 0.5f;
            }
        CHECK(!FindGameJitter(rows.data(), 64, 64, 64, w, h).found);
    }
    // Not read for one frame (NaN): not found from those frames.
    {
        std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        rows[size_t(10) * 64 + 12] = std::nanf("");
        CHECK(!FindGameJitter(rows.data(), 64, 64, 64, w, h).found);
    }
    // Unreal's temporal upsampling (alpha.31): 18 frames at 67 %, 72 at 33 % (found over 160 frames, not over 64).
    {
        const std::vector<float> rows = JitterRows(64, 18, 1.0f, 1.0f, 12, false);
        const GameJitterFind find = FindGameJitter(rows.data(), 64, 64, 64, w, h);
        CHECK(find.found && find.index == 12 && find.period == 18 && Same(find.unit, "pixels"));
        const std::vector<float> longer = JitterRows(160, 72, 1.0f, 1.0f, 12, false);
        CHECK(!FindGameJitter(longer.data(), 64, 64, 64, w, h).found);
        const GameJitterFind slow = FindGameJitter(longer.data(), 160, 64, 64, w, h);
        CHECK(slow.found && slow.index == 12 && slow.period == 72);
    }
    // Too few frames for a period of 32 to show twice, or for anything: nothing.
    {
        const std::vector<float> rows = JitterRows(64, 8, 1.0f, 1.0f, 12, false);
        CHECK(!FindGameJitter(rows.data(), 8, 64, 64, w, h).found);
    }
    const Settings defaults;
    CHECK(!defaults.gameJitterFlipX && !defaults.gameJitterFlipY);
}

// ---------------------------------------------------------------- the generator's camera (camfov.1)
// A pinhole camera's step as the composer's fit holds it: X_before = R X_now + t, K = diag(fx, fy, 1), near n;
// reversed depth d = n / Z, standard d = 1 - n / Z. In float, as FeedFrame::camera carries it.
struct LensCase
{
    double fovDegrees, yaw, pitch, roll;   // degrees
    double t[3];
};

void LensRotation(double yaw, double pitch, double roll, double R[3][3])
{
    const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch), cr = std::cos(roll),
                 sr = std::sin(roll);
    const double ry[3][3] = {{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}};
    const double rx[3][3] = {{1, 0, 0}, {0, cp, -sp}, {0, sp, cp}};
    const double rz[3][3] = {{cr, -sr, 0}, {sr, cr, 0}, {0, 0, 1}};
    double a[3][3]{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) a[i][j] += ry[i][k] * rx[k][j];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            R[i][j] = 0;
            for (int k = 0; k < 3; ++k) R[i][j] += a[i][k] * rz[k][j];
        }
}

void LensFit(double fx, double fy, const double R[3][3], const double t[3], double nearPlane, bool reversed, float c[11])
{
    const double k[3] = {fx, fy, 1.0};
    double m[3][4]{};   // columns x, y, d, 1
    for (int i = 0; i < 3; ++i) {
        const double a0 = k[i] * R[i][0] / fx, a1 = k[i] * R[i][1] / fy, a2 = k[i] * R[i][2], b = k[i] * t[i] / nearPlane;
        m[i][0] = a0;
        m[i][1] = a1;
        m[i][2] = reversed ? b : -b;
        m[i][3] = reversed ? a2 : a2 + b;
    }
    const double w = m[2][3];
    const int order[11][2] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}, {1, 0}, {1, 1}, {1, 2}, {1, 3}, {2, 0}, {2, 1}, {2, 2}};
    for (int index = 0; index < 11; ++index) c[index] = float(m[order[index][0]][order[index][1]] / w);
}

// floor.2: the camera offset looked for again where it was, at the size the game has now.
void TestRefindGameJitter()
{
    constexpr uint32_t w = 1920, h = 1080, lowW = 1280, lowH = 720;
    // Found at 1920x1080 in uv, every 8 frames, at floats 12-13.
    const std::vector<float> found = JitterRows(64, 8, float(w), float(h), 12, false);
    const GameJitterFind known = FindGameJitter(found.data(), 64, 64, 64, w, h);
    CHECK(known.found && known.index == 12 && known.period == 8 && Same(known.unit, "uv"));
    // The game at 1280x720: the same place, other values; 24 frames of them are enough, with the new scale.
    const std::vector<float> after = JitterRows(24, 8, float(lowW), float(lowH), 12, false);
    GameJitterFind again = RefindGameJitter(after.data(), 24, 64, known, lowW, lowH);
    CHECK(again.found && again.index == 12 && again.period == 8 && Same(again.unit, "uv"));
    CHECK(Close(again.scaleX, float(lowW)) && Close(again.scaleY, float(lowH)) && again.candidates == 1u);
    // A window across the change: the values do not repeat over it, nothing yet.
    std::vector<float> across(size_t(24) * 64);
    const std::vector<float> before = JitterRows(24, 8, float(w), float(h), 12, false);
    for (uint32_t frame = 0; frame < 24; ++frame)
        std::memcpy(across.data() + size_t(frame) * 64, (frame < 12 ? before : after).data() + size_t(frame) * 64, 64 * sizeof(float));
    CHECK(!RefindGameJitter(across.data(), 24, 64, known, lowW, lowH).found);
    // Too few frames: fewer than 16, or fewer than two periods.
    CHECK(!RefindGameJitter(after.data(), 15, 64, known, lowW, lowH).found);
    GameJitterFind longPeriod = known;
    longPeriod.period = 16;
    const std::vector<float> sixteen = JitterRows(24, 16, float(lowW), float(lowH), 12, false);
    CHECK(!RefindGameJitter(sixteen.data(), 24, 64, longPeriod, lowW, lowH).found);
    // Somewhere else, or nothing remembered: nothing.
    GameJitterFind elsewhere = known;
    elsewhere.index = 30;
    CHECK(!RefindGameJitter(after.data(), 24, 64, elsewhere, lowW, lowH).found);
    CHECK(!RefindGameJitter(after.data(), 24, 64, GameJitterFind{}, lowW, lowH).found);
    CHECK(!RefindGameJitter(nullptr, 24, 64, known, lowW, lowH).found);
    // Values that stand still (the game's anti-aliasing switched off): nothing.
    std::vector<float> steady = after;
    for (uint32_t frame = 0; frame < 24; ++frame)
    {
        steady[size_t(frame) * 64 + 12] = 0.0001f;
        steady[size_t(frame) * 64 + 13] = 0.0002f;
    }
    CHECK(!RefindGameJitter(steady.data(), 24, 64, known, lowW, lowH).found);
    // The same values read as uv at a far larger size reach past half a pixel: nothing.
    CHECK(!RefindGameJitter(after.data(), 24, 64, known, 4 * lowW, 4 * lowH).found);
    // In pixels the scale stays 1 whatever the size.
    const std::vector<float> pixels = JitterRows(64, 8, 1.0f, 1.0f, 20, false);
    const GameJitterFind inPixels = FindGameJitter(pixels.data(), 64, 64, 64, w, h);
    CHECK(inPixels.found && Same(inPixels.unit, "pixels"));
    again = RefindGameJitter(pixels.data(), 24, 64, inPixels, lowW, lowH);
    CHECK(again.found && again.index == 20 && Close(again.scaleX, 1.0f) && Close(again.scaleY, 1.0f));
}

void TestGeneratorLens()
{
    constexpr double kDegree = 3.14159265358979323846 / 180.0;
    const double aspect = 16.0 / 9.0, nearPlane = 0.1;
    const LensCase cases[] = {
        {40.0, 2.5, 0.0, 0.0, {0.0, 0.0, 0.0}},
        {47.0, 2.0, 1.0, 0.2, {0.05, 0.01, -0.03}},
        {60.0, -3.0, -0.6, 0.0, {-0.2, 0.0, 0.1}},
        {75.0, 0.0, 1.5, 0.0, {0.0, 0.02, 0.3}},
    };
    for (const bool reversed : {true, false})
        for (const LensCase& lens : cases) {
            const double fy = 1.0 / std::tan(0.5 * lens.fovDegrees * kDegree), fx = fy / aspect;
            double R[3][3]{};
            LensRotation(lens.yaw * kDegree, lens.pitch * kDegree, lens.roll * kDegree, R);
            float c[11]{};
            LensFit(fx, fy, R, lens.t, nearPlane, reversed, c);
            // The field of view a turn tells, whichever way the depth runs and however the camera also moved.
            const LensSample sample = SampleLens(c, reversed, aspect);
            CHECK(sample.valid && std::fabs(sample.fovY / kDegree - lens.fovDegrees) < 0.05);
            // The step comes back as it was taken.
            double turn[3][3]{}, move[3]{};
            CHECK(CameraStep(c, reversed, fx, fy, nearPlane, turn, move));
            double worst = 0.0;
            for (int i = 0; i < 3; ++i) {
                worst = (std::max)(worst, std::fabs(move[i] - lens.t[i]));
                for (int j = 0; j < 3; ++j) worst = (std::max)(worst, std::fabs(turn[i][j] - R[i][j]));
            }
            CHECK(worst < 1e-4);
        }
    // A camera that stands still, or barely turns, tells nothing of its lens; nor does no fit at all.
    {
        double still[3][3]{};
        LensRotation(0.0, 0.0, 0.0, still);
        const double t[3] = {0.0, 0.0, 0.1};
        float c[11]{};
        LensFit(1.0, 1.7, still, t, nearPlane, true, c);
        CHECK(!SampleLens(c, true, aspect).valid);
        LensRotation(0.1 * kDegree, 0.0, 0.0, still);
        LensFit(1.0, 1.7, still, t, nearPlane, true, c);
        CHECK(!SampleLens(c, true, aspect).valid);
        CHECK(!SampleLens(nullptr, true, aspect).valid);
    }
    // A fit that is no turn (a sign the wrong way) gives no field of view.
    {
        const float c[11] = {1, 0, 0, 0.05f, 0, 1, 0, 0, 0.05f, 0, 0};
        CHECK(!SampleLens(c, true, aspect).valid);
    }
    // The estimate: known after kLensMinSamples turns, the median of the last kLensSamples, outliers and all.
    {
        LensEstimate estimate;
        CHECK(!estimate.Known() && estimate.FovY() == 0.0);
        LensSample sample;
        sample.valid = true;
        for (uint32_t index = 0; index + 1 < kLensMinSamples; ++index) {
            sample.fovY = (index % 3 == 0 ? 90.0 : 48.0) * kDegree;
            estimate.Add(sample);
        }
        CHECK(!estimate.Known());
        sample.fovY = 48.0 * kDegree;
        estimate.Add(sample);
        CHECK(estimate.Known() && std::fabs(estimate.FovY() / kDegree - 48.0) < 1e-9);
        estimate.Add(LensSample{});   // not valid: not counted
        CHECK(estimate.Total() == kLensMinSamples);
        for (uint32_t index = 0; index < kLensSamples; ++index) {
            sample.fovY = 52.0 * kDegree;
            estimate.Add(sample);
        }
        CHECK(std::fabs(estimate.FovY() / kDegree - 52.0) < 1e-9);
    }
    // The switch: auto, the stand-in, or degrees in range.
    CHECK(ParseGeneratorFov(nullptr) < 0.0f && ParseGeneratorFov(L"") < 0.0f && ParseGeneratorFov(L"AUTO") < 0.0f);
    CHECK(ParseGeneratorFov(L"standin") == 0.0f && ParseGeneratorFov(L"stand-in") == 0.0f && ParseGeneratorFov(L"off") == 0.0f);
    CHECK(std::fabs(ParseGeneratorFov(L"47.5") - float(47.5 * kDegree)) < 1e-6f);
    CHECK(ParseGeneratorFov(L"10") < 0.0f && ParseGeneratorFov(L"130") < 0.0f && ParseGeneratorFov(L"47x") < 0.0f);
    const Settings defaults;
    CHECK(defaults.generatorFov < 0.0f && defaults.generatorPose);
    // The pose: steps add up to the camera's whole motion, and a run of them stays a rotation.
    {
        Pose pose;
        double truthR[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, truthP[3] = {0, 0, 0};
        for (int step = 0; step < 200; ++step) {
            double R[3][3]{};
            LensRotation((step % 7 - 3) * 0.5 * kDegree, (step % 5 - 2) * 0.3 * kDegree, (step % 3 - 1) * 0.1 * kDegree, R);
            const double t[3] = {0.01 * (step % 4 - 1.5), 0.002 * (step % 3), -0.005};
            double nextR[3][3]{}, nextP[3]{};
            for (int i = 0; i < 3; ++i) {
                nextP[i] = truthP[i];
                for (int j = 0; j < 3; ++j) {
                    nextP[i] += truthR[i][j] * t[j];
                    for (int k = 0; k < 3; ++k) nextR[i][j] += truthR[i][k] * R[k][j];
                }
            }
            std::memcpy(truthR, nextR, sizeof(truthR));
            std::memcpy(truthP, nextP, sizeof(truthP));
            pose.Step(R, t);
        }
        double worst = 0.0;
        for (int i = 0; i < 3; ++i) {
            worst = (std::max)(worst, std::fabs(pose.p[i] - truthP[i]));
            for (int j = 0; j < 3; ++j) worst = (std::max)(worst, std::fabs(pose.r[i][j] - truthR[i][j]));
        }
        CHECK(worst < 1e-9);
        // A step that is not a number leaves the pose where it was.
        const double bad[3] = {std::nan(""), 0.0, 0.0};
        double same[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        const double before = pose.p[0];
        pose.Step(same, bad);
        CHECK(pose.p[0] == before);
    }
}

// taatone.1: what an anti-aliasing pass writes into a float image of the 8-bit picture it reads.
void TestPassTone()
{
    const DXGI_FORMAT floats = DXGI_FORMAT_R16G16B16A16_FLOAT;
    CHECK(TypedColour(DXGI_FORMAT_R8G8B8A8_TYPELESS) == DXGI_FORMAT_R8G8B8A8_UNORM);
    CHECK(TypedColour(DXGI_FORMAT_B8G8R8A8_TYPELESS) == DXGI_FORMAT_B8G8R8A8_UNORM);
    CHECK(TypedColour(DXGI_FORMAT_R10G10B10A2_TYPELESS) == DXGI_FORMAT_R10G10B10A2_UNORM);
    CHECK(TypedColour(floats) == floats && TypedColour(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    CHECK(ToneOutput(DXGI_FORMAT_R8G8B8A8_TYPELESS, floats) && ToneOutput(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, floats)
        && ToneOutput(DXGI_FORMAT_B8G8R8A8_UNORM, floats));
    CHECK(!ToneOutput(DXGI_FORMAT_R11G11B10_FLOAT, floats) && !ToneOutput(floats, floats)
        && !ToneOutput(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM)
        && !ToneOutput(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT) && !ToneOutput(DXGI_FORMAT_R16G16_FLOAT, floats));
    CHECK(SrgbDecode(0.0f) == 0.0f && SrgbDecode(-1.0f) == 0.0f && std::fabs(SrgbDecode(1.0f) - 1.0f) < 1e-6f);
    CHECK(std::fabs(SrgbDecode(0.5f) - 0.21404f) < 1e-4f && std::fabs(SrgbDecode(0.04f) - 0.04f / 12.92f) < 1e-6f);

    // A frame from dark to bright, what is written there made by `write` from a square's two values.
    const auto read = [](float from, float to, auto&& write) {
        ToneTile tiles[kToneTiles];
        for (uint32_t index = 0; index < kToneTiles; ++index) {
            ToneTile& tile = tiles[index];
            tile.plain = from + (to - from) * float(index) / float(kToneTiles - 1);
            tile.decoded = SrgbDecode(tile.plain);
            tile.written = write(tile.plain, tile.decoded, index);
        }
        return ReadPassTone(tiles, kToneTiles);
    };
    const auto noise = [](uint32_t index) { return (float(index * 37 % 11) - 5.0f) / 5.0f * 0.01f; };
    const ToneRead plain = read(0.05f, 0.95f, [&](float p, float, uint32_t i) { return p + noise(i); });
    CHECK(plain.tone == PassTone::ePlain && plain.plain < 0.15f && plain.decoded > 0.8f && plain.tiles > 40);
    const ToneRead decoded = read(0.05f, 0.95f, [&](float, float d, uint32_t i) { return d + noise(i); });
    CHECK(decoded.tone == PassTone::eDecoded && decoded.decoded < 0.15f && decoded.plain > 0.8f);
    // A third of the frame was moved through.
    CHECK(read(0.1f, 0.9f, [](float p, float d, uint32_t i) { return i % 3 ? d : p * 0.5f; }).tone == PassTone::eDecoded);
    // Neither: darkened (over the middle tones too, where that is nearest to sRGB), brightened, exposed past white, halfway.
    CHECK(read(0.1f, 0.9f, [](float p, float, uint32_t) { return p * 0.5f; }).tone == PassTone::eOther);
    CHECK(read(0.35f, 0.65f, [](float p, float, uint32_t) { return p * 0.5f; }).tone == PassTone::eOther);
    CHECK(read(0.1f, 0.9f, [](float p, float, uint32_t) { return std::sqrt(p); }).tone == PassTone::eOther);
    CHECK(read(0.1f, 0.9f, [](float p, float, uint32_t) { return p * 3.0f + 1.0f; }).tone == PassTone::eOther);
    CHECK(read(0.1f, 0.9f, [](float p, float d, uint32_t) { return (p + d) * 0.5f; }).tone == PassTone::eOther);
    // Nothing to tell from: black, white, one brightness, no numbers, no squares.
    CHECK(read(0.0f, 0.02f, [](float p, float, uint32_t) { return p; }).tone == PassTone::eUnknown);
    CHECK(read(0.99f, 1.0f, [](float p, float, uint32_t) { return p; }).tone == PassTone::eUnknown);
    CHECK(read(0.5f, 0.55f, [](float, float d, uint32_t) { return d; }).tone == PassTone::eUnknown);
    CHECK(read(0.1f, 0.9f, [](float, float, uint32_t) { return std::nanf(""); }).tone == PassTone::eUnknown);
    CHECK(ReadPassTone(nullptr, kToneTiles).tone == PassTone::eUnknown);

    // Settled by three that agree in a row; those that tell nothing do not count either way.
    PassToneProof proof;
    ToneRead none;
    CHECK(proof.Tone() == PassTone::eUnknown && !proof.Known() && proof.FramesToNext() == 1);
    proof.Add(decoded);
    proof.Add(none);
    proof.Add(decoded);
    CHECK(!proof.Known());
    proof.Add(plain);
    proof.Add(decoded);
    proof.Add(decoded);
    CHECK(!proof.Known());
    proof.Add(decoded);
    CHECK(proof.Known() && proof.Tone() == PassTone::eDecoded && proof.Last().tone == PassTone::eDecoded);
    PassToneProof dark;
    for (uint32_t i = 0; i < PassToneProof::kToneQuick; ++i) dark.Add(none);
    CHECK(dark.Tone() == PassTone::eUnknown && dark.FramesToNext() == PassToneProof::kToneLater);
    // Neither keeps the game's pass, is looked at more rarely after a while, and can still turn out otherwise.
    PassToneProof other;
    const ToneRead neither = read(0.1f, 0.9f, [](float p, float, uint32_t) { return p * 0.5f; });
    for (uint32_t i = 0; i < PassToneProof::kToneQuick; ++i) other.Add(neither);
    CHECK(other.Tone() == PassTone::eOther && !other.Known() && other.FramesToNext() == PassToneProof::kToneSlow);
    for (uint32_t i = 0; i < PassToneProof::kToneAgree; ++i) other.Add(plain);
    CHECK(other.Known() && other.Tone() == PassTone::ePlain);
}

// d3d12taa.1: what a DirectX 12 anti-aliasing pass's outputs take, and how much of a constant buffer can be read.
void TestTaaOutputs()
{
    const DXGI_FORMAT half4 = DXGI_FORMAT_R16G16B16A16_FLOAT, packed = DXGI_FORMAT_R11G11B10_FLOAT;
    CHECK(CopiesTo(half4, DXGI_FORMAT_R16G16B16A16_TYPELESS) && CopiesTo(DXGI_FORMAT_R16G16B16A16_TYPELESS, half4));
    CHECK(CopiesTo(packed, packed) && !CopiesTo(packed, half4) && !CopiesTo(half4, packed));
    CHECK(!CopiesTo(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM));
    CHECK(CopiesTo(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM));
    CHECK(CopyGroup(DXGI_FORMAT_R16G16_FLOAT) == DXGI_FORMAT_UNKNOWN);

    const EffectRead picture = Read(1, 1920, 1080, half4, true);
    // The pass's image and its history, both of the picture's size: both take it, and DLSS's goes into the first.
    {
        const EffectWrite outputs[] = {Write(2, 1920, 1080, DXGI_FORMAT_R16G16B16A16_TYPELESS), Write(3, 1920, 1080, half4)};
        const bool whole[] = {true, true};
        const TaaOutputs placed = PlaceTaaOutputs(picture, outputs, whole, 2, 240, 135);
        CHECK(placed.takes == 3u && placed.dlss == 0 && placed.others == 0);
    }
    // A reduced copy for the game's bloom takes nothing: the pass has to run for it.
    {
        const EffectWrite outputs[] = {Write(4, 960, 540, half4), Write(2, 1920, 1080, half4)};
        const bool whole[] = {true, true};
        const TaaOutputs placed = PlaceTaaOutputs(picture, outputs, whole, 2, 240, 135);
        CHECK(placed.takes == 2u && placed.dlss == 1 && placed.others == 1);
    }
    // An output of another family does not take the picture, but DLSS's image where DLSS writes its format (V1.8.1). One in a
    // format it does not write, or a mip of a texture, takes nothing.
    {
        const EffectWrite outputs[] = {Write(2, 1920, 1080, packed)};
        const bool whole[] = {true};
        const TaaOutputs placed = PlaceTaaOutputs(picture, outputs, whole, 1, 240, 135);
        CHECK(placed.takes == 0 && placed.dlss == 0 && placed.others == 0);
        CHECK(PlaceTaaOutputs(picture, outputs, whole, 1, 120, 135).dlss < 0);
        const EffectWrite other[] = {Write(2, 1920, 1080, DXGI_FORMAT_R9G9B9E5_SHAREDEXP)};
        const TaaOutputs none = PlaceTaaOutputs(picture, other, whole, 1, 240, 135);
        CHECK(none.takes == 0 && none.dlss < 0 && none.others == 1);
        CHECK(DlssWrites(half4) && DlssWrites(packed) && !DlssWrites(DXGI_FORMAT_B8G8R8A8_UNORM) && !DlssWrites(DXGI_FORMAT_R16G16B16A16_TYPELESS));
        const bool part[] = {false};
        const EffectWrite same[] = {Write(2, 1920, 1080, half4)};
        const TaaOutputs mip = PlaceTaaOutputs(picture, same, part, 1, 240, 135);
        CHECK(mip.takes == 0 && mip.dlss < 0 && mip.others == 1);
    }
    // A pass that upsamples (its output larger, of the scene's shape) gives DLSS its output when its thread groups
    // cover it, and a draw always covers its target.
    {
        const EffectWrite outputs[] = {Write(2, 3840, 2160, half4)};
        const bool whole[] = {true};
        const TaaOutputs covered = PlaceTaaOutputs(picture, outputs, whole, 1, 480, 270);
        CHECK(covered.takes == 0 && covered.dlss == 0 && covered.others == 0);
        CHECK(PlaceTaaOutputs(picture, outputs, whole, 1, 240, 135).dlss < 0);
        CHECK(PlaceTaaOutputs(picture, outputs, whole, 1, 0, 0).dlss == 0);
    }
    // A constant buffer: its view's size, else to the end of the 4 KB page it starts in; whole registers, at most `most`.
    CHECK(ConstantWindow(0, 0, 4096) == 0);
    CHECK(ConstantWindow(0x10000, 0, 4096) == 4096);
    CHECK(ConstantWindow(0x10F00, 0, 4096) == 256);
    CHECK(ConstantWindow(0x10F00, 1024, 4096) == 1024);
    CHECK(ConstantWindow(0x10000, 0, 1000) == 992);
    CHECK(ConstantWindow(0x10100, 72, 4096) == 64);
}

// Unreal Engine 4.21's view buffer as STAR WARS Jedi: Fallen Order writes it (ue4view.1): the translated world-to-clip
// matrix at rows 0-3 (its first frame's values from the game's log, 25 Nov) and the world-to-clip at 4-7, the
// projection with this frame's camera offset at rows 24-27 and without it at 28-31, its inverse at 32-35, last frame's
// projection at 75-78, ClipToPrevClip at 114-117, TemporalAAJitter at 118 and the view's size at 122. `pixelsX`/`pixelsY`:
// the offset as Unreal stores it (TemporalJitterPixels: +x right, +y down) at 2560 x 1440.
std::vector<float> UnrealViewRows(float pixelsX, float pixelsY, float shift = 0.0f, bool jitterRow = true)
{
    constexpr float w = 2560.0f, h = 1440.0f;
    std::vector<float> values(1024, 0.0f);
    const float worldToClip[16] = {0.000194837f, 0.161737f, 0.0f, 0.997564f, 1.29986f, 0.0f, 0.0f, 0.0f, -1.36243e-05f, 2.3052f,
        0.0f, -0.0697565f, 0.0f, 0.0f, 10.0f, 0.0f};
    std::memcpy(values.data(), worldToClip, sizeof(worldToClip));
    std::memcpy(values.data() + 16, worldToClip, sizeof(worldToClip));
    values[16 + 12] = 0.0697732f;
    values[16 + 13] = -415.62f;
    const float clipX = pixelsX * 2.0f / w, clipY = -pixelsY * 2.0f / h;
    const auto projection = [&](uint32_t row, float x, float y) {
        float* const m = values.data() + size_t(row) * 4;
        m[0] = 1.3f;
        m[5] = 2.3111f;
        m[8] = x;
        m[9] = y;
        m[11] = 1.0f;
        m[14] = 10.0f;
    };
    projection(24, shift + clipX, clipY);
    projection(28, shift, 0.0f);
    // Its inverse: no projection (its third row's last entry is 1 / near).
    float* const inverse = values.data() + 32 * 4;
    inverse[0] = 1.0f / 1.3f;
    inverse[5] = 1.0f / 2.3111f;
    inverse[11] = 0.1f;
    inverse[12] = -(shift + clipX) / 1.3f;
    inverse[13] = -clipY / 2.3111f;
    inverse[14] = 1.0f;
    // Last frame's projection, with last frame's offset: a projection too, further on.
    projection(75, shift + 0.1f / w, -0.3f / h);
    const float clipToPrevClip[16] = {0.999f, 0.002f, 0.0f, 0.001f, -0.003f, 1.001f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0005f, 0.01f,
        -0.02f, 0.0f, 1.0f};
    std::memcpy(values.data() + 114 * 4, clipToPrevClip, sizeof(clipToPrevClip));
    if (jitterRow)
    {
        values[118 * 4 + 0] = clipX;
        values[118 * 4 + 1] = clipY;
        values[118 * 4 + 2] = 0.1f / w;
        values[118 * 4 + 3] = -0.3f / h;
    }
    values[122 * 4 + 0] = w;
    values[122 * 4 + 1] = h;
    values[122 * 4 + 2] = 1.0f / w;
    values[122 * 4 + 3] = 1.0f / h;
    return values;
}

// V1.8.1: a depth that keeps going away is left out until it stays; short gaps are none of its business.
// listtaa.1: the offsets of a game that records its frames, told some frames late, and its pass by its shader.
void TestRecordedTaa()
{
    const auto at = [](uint64_t frame, uint32_t period) {
        const uint32_t turn = uint32_t(frame % period) + 1;
        return std::pair<float, float>{Halton(turn, 2) - 0.5f, Halton(turn, 3) - 0.5f};
    };
    for (const uint32_t period : {2u, 8u, 16u, 64u}) {
        OffsetRound round;
        float x = 0.0f, y = 0.0f;
        uint64_t found = 0;
        for (uint64_t frame = 1000; frame < 1250; ++frame) {
            if (frame % 29 == 0) continue;   // a frame whose constants never came back
            const auto [nowX, nowY] = at(frame, period);
            round.Note(frame, nowX + (frame % 2 ? 0.002f : -0.002f), nowY);   // as read from a matrix in float
            if (!round.Period()) {
                CHECK(!round.Foresee(frame + 3, x, y));
                continue;
            }
            if (!found) found = frame;
            const auto [wantX, wantY] = at(frame + 3, period);
            CHECK(round.Period() == period && round.Foresee(frame + 3, x, y) && std::fabs(x - wantX) < 0.01f && std::fabs(y - wantY) < 0.01f);
        }
        CHECK(found && found < 1000 + 3 * period + OffsetRound::kPairs + 8 && !round.Losses());
        CHECK(!round.Foresee(1250 + OffsetRound::kHistory, x, y));   // nothing was seen for long
        // The game goes on somewhere else in its row: four frames that are not as foreseen lose the round, and it is found again.
        // (A shorter row is through before that, and foreseen from its new place at once.)
        if (period < OffsetRound::kMisses) continue;
        uint64_t lost = 0, again = 0;
        for (uint64_t frame = 1250; frame < 1600; ++frame) {
            const auto [nowX, nowY] = at(frame + 1, period);
            round.Note(frame, nowX, nowY);
            if (!round.Period() && !lost) lost = frame;
            if (lost && round.Period() && !again) again = frame;
        }
        CHECK(lost && lost < 1250 + 12 && round.Losses() == 1 && again && round.Period() == period);
        CHECK(round.Foresee(1600, x, y) && std::fabs(x - at(1601, period).first) < 0.01f);
    }
    // A camera without an offset, one that shakes without a rule, and one that is seen every other frame only.
    OffsetRound still, wild, half;
    float x = 0.0f, y = 0.0f;
    uint32_t seed = 7;
    for (uint64_t frame = 1000; frame < 1400; ++frame) {
        still.Note(frame, 0.0f, 0.0f);
        seed = seed * 1664525u + 1013904223u;
        wild.Note(frame, float(seed >> 16) / 65536.0f - 0.5f, float(seed & 0xffffu) / 65536.0f - 0.5f);
        if (frame % 2) half.Note(frame, at(frame, 8).first, at(frame, 8).second);
    }
    CHECK(!still.Period() && !wild.Period() && !half.Period() && !still.Foresee(1400, x, y));
    still.Note(1200, 0.25f, 0.25f);   // a frame before the last one says nothing
    CHECK(!still.Period());

    RecordedTaa taa;
    const RecordedTaa::Pass pass{0x1000, 3, false}, other{0x2000, 0, false};
    CHECK(!taa.Frame() && !taa.known.shader);
    for (uint32_t frame = 1; frame < RecordedTaa::kFrames; ++frame) {
        taa.Found(other);
        taa.Found(pass);   // the last of a frame is the one
        CHECK(!taa.Frame() && !taa.known.shader);
    }
    taa.Found(pass);
    CHECK(taa.Frame() && taa.known == pass);
    // A frame of another pass, or without any, changes nothing; one without a break is taken over.
    taa.Found(other);
    CHECK(!taa.Frame() && taa.known == pass);
    for (uint32_t frame = 1; frame < RecordedTaa::kGone; ++frame) CHECK(!taa.Frame() && taa.known == pass);
    CHECK(taa.Frame() && !taa.known.shader);
    for (uint32_t frame = 1; frame < RecordedTaa::kFrames; ++frame) {
        taa.Found(other);
        CHECK(!taa.Frame());
    }
    CHECK(!taa.Frame());   // a gap: from the start again
    for (uint32_t frame = 1; frame < RecordedTaa::kFrames; ++frame) {
        taa.Found(other);
        CHECK(!taa.Frame());
    }
    taa.Found(other);
    CHECK(taa.Frame() && taa.known == other);
}

void TestKeptTaa()
{
    KeptTaa kept;
    for (uint32_t i = 1; i < KeptTaa::kFrames; ++i) CHECK(!kept.Update(true, 1716, 965) && !kept.over);
    CHECK(kept.Update(true, 1716, 965) && kept.over);
    CHECK(!kept.Update(false, 1716, 965) && !kept.Update(true, 0, 0) && kept.over);   // a frame without the depth says nothing
    // The scene's size changed: it waits again, and not for long after a wait in vain (tracedturns.1).
    CHECK(kept.Update(true, 2560, 1440) && !kept.over);
    for (uint32_t i = 2; i < KeptTaa::kAgain; ++i) kept.Update(true, 2560, 1440);
    CHECK(!kept.over && kept.Update(true, 2560, 1440) && kept.over);
    CHECK(kept.Update(true, 1280, 720) && !kept.over);
    // Once the pass was taken a wait is the whole one again.
    kept.Taken();
    CHECK(!kept.Update(true, 1280, 720) && !kept.over && kept.frames == 1);
    CHECK(!kept.Update(true, 2560, 1440) && kept.frames == 1);
    for (uint32_t i = 2; i < KeptTaa::kFrames; ++i) kept.Update(true, 2560, 1440);
    CHECK(!kept.over);
    kept.Taken();
    // The pass is gone (the game's setting, or URP's switched off for it): the way out goes with it, but not for a gap.
    for (uint32_t i = 0; i < KeptTaa::kFrames; ++i) kept.Update(true, 2560, 1440);
    CHECK(kept.over);
    for (uint32_t i = 1; i < KeptTaa::kGone; ++i) kept.Unseen();
    CHECK(kept.over && !kept.Update(false, 2560, 1440) && kept.over);
    for (uint32_t i = 1; i < KeptTaa::kGone; ++i) kept.Unseen();
    CHECK(kept.over);
    kept.Unseen();
    CHECK(!kept.over && !kept.frames);
}

// kcdcamera.1: Kingdom Come: Deliverance's velocity candidates are picked in turns, and its anti-aliasing pass is found only
// while the full-size one is. DLSS waits through the turns that cannot show it, and once given up on the pass it stays on.
void TestHiddenTaa()
{
    constexpr uint64_t kFull = 7, kHalf = 5;
    TaaSighting sighting;
    KeptTaa kept;
    uint64_t frame = 0;
    uint32_t stopped = 0;
    bool running = false, wasOver = false;
    // As RunDlssLocked asks the two, a frame at a time.
    const auto step = [&](uint64_t picked, bool found) {
        ++frame;
        if (found) sighting.Found(picked);
        const bool hidden = sighting.Hidden(frame, picked, found, false, true);
        CHECK(hidden == sighting.Hidden(frame, picked, found, false, true));   // captured twice in a frame: the same answer
        const bool waits = (found || hidden) && !kept.over;
        if (!found && (!hidden || kept.over)) {
            if (!hidden) kept.Unseen();
        } else kept.Update(waits, 2560, 1440);
        if (running && waits) ++stopped;
        running = !waits;
        wasOver = wasOver || kept.over;
        return hidden;
    };
    CHECK(!step(kHalf, false) && running);   // never found so far: nothing to wait for
    for (int turn = 0; turn < 4; ++turn) {
        for (int i = 0; i < 145; ++i) CHECK(!step(kFull, true));
        for (int i = 0; i < 52; ++i) CHECK(step(kHalf, false));
    }
    CHECK(wasOver && kept.over && running && stopped == 1);
    // A camera that stands still keeps the other vectors picked for long: that says nothing about the pass either.
    for (int turn = 0; turn < 3; ++turn) {
        for (uint32_t i = 0; i < 4 * KeptTaa::kGone; ++i) step(kHalf, false);
        for (int i = 0; i < 145; ++i) step(kFull, true);
    }
    CHECK(kept.over && running && stopped == 1);
    // The game switched it off: the vectors it was found by are picked and show none.
    for (uint32_t i = 0; i < KeptTaa::kGone; ++i) CHECK(!step(kFull, false));
    CHECK(!kept.over && running);

    // The pick that changes at the end of a frame counts for that frame and the next.
    TaaSighting changed;
    changed.Found(kFull);
    CHECK(!changed.Hidden(1, kFull, true, false, true));
    CHECK(changed.Hidden(2, kHalf, false, false, true) && changed.Hidden(3, kFull, false, false, true));
    CHECK(!changed.Hidden(4, kFull, false, false, true));
    CHECK(changed.Hidden(5, 0, false, false, true));          // none picked: no pass is looked at
    CHECK(!changed.Hidden(6, kHalf, false, false, false));    // the texture it was found by is gone
    // Left out when it was last found: DLSS has its place, and a gap is none of its business.
    changed.Found(kFull);
    CHECK(!changed.Hidden(7, kFull, true, true, true) && !changed.Hidden(8, kHalf, false, false, true));
}

// kcdcamera.1: the frame's camera has square pixels where one of them does.
void TestChooseSceneCamera()
{
    struct Seen { SceneCamera camera; uint32_t draws; bool held; };
    const auto camera = [](double pixels) {
        SceneCamera made;
        made.found = true;
        made.pixelShape = pixels;
        return made;
    };
    const auto choose = [](const std::vector<Seen>& seen, bool knownSquare) {
        return ChooseSceneCamera(uint32_t(seen.size()), knownSquare,
            [&](uint32_t index) -> const SceneCamera& { return seen[index].camera; },
            [&](uint32_t index) { return seen[index].draws; }, [&](uint32_t index) { return seen[index].held; });
    };
    CHECK(choose({}, false) == -1 && choose({}, true) == -1);
    // As before among cameras of one kind: the most drawn, and on a tie the one held, else the first.
    CHECK(choose({{camera(1.0), 10, false}, {camera(1.0), 30, false}, {camera(1.0), 20, true}}, true) == 1);
    CHECK(choose({{camera(1.0), 30, false}, {camera(1.0), 30, true}}, true) == 1);
    CHECK(choose({{camera(1.0), 30, false}, {camera(1.0), 30, false}}, true) == 0);
    CHECK(choose({{camera(0.889), 10, false}, {camera(0.889), 30, false}}, false) == 1);
    // Kingdom Come: the 90-degree one drew more, and was the one held.
    CHECK(choose({{camera(0.889), 97, true}, {camera(1.0), 42, false}}, false) == 1);
    CHECK(choose({{camera(1.0), 42, false}, {camera(0.889), 97, true}}, true) == 0);
    // Alone in a frame it is no camera once the game's is known, and still the only one before (a game that stretches).
    CHECK(choose({{camera(0.889), 97, false}}, true) == -1 && choose({{camera(0.889), 97, false}}, false) == 0);
    // One that drew next to nothing (a hand's, a map's) does not outweigh the scene's.
    CHECK(choose({{camera(1.15), 800, false}, {camera(1.0), 99, false}}, false) == 0);
    CHECK(choose({{camera(1.15), 800, false}, {camera(1.0), 100, false}}, false) == 1);
    // Render sizes are whole pixels: 1366x768, and 1680x948 for a 1680x945 window, are square enough.
    CHECK(SquarePixels(camera(1366.0 / 768.0 / (16.0 / 9.0))) && SquarePixels(camera(945.0 / 948.0)));
    CHECK(!SquarePixels(camera(0.889)) && !SquarePixels(camera(1.0 / 0.889)) && !SquarePixels(SceneCamera{}));
    // And it is what the shape test lets through: a lens of 0.5 across and 1 up over a 16:9 scene.
    {
        const float values[16] = {0.5f, 0.0f, 0.0f, 2.0f, 0.0f, 1.0f, 0.0f, -3.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 5.0f};
        const SceneCamera found = SceneCameraAt(values, 16, 0, false, 2560, 1440);
        CHECK(found.found && Close(CameraFovDegrees(found), 90.0, 1e-3) && Close(found.pixelShape, 0.8889, 1e-3) && !SquarePixels(found));
    }
}

// depthpad.1: the picture's part of scene targets that are rounded up to whole blocks.
void TestPaddedPicture()
{
    CHECK(PaddedPicture(1680, 948, 1680, 945));      // Elden Ring, borderless at 1680x945
    CHECK(PaddedPicture(1368, 768, 1366, 768) && PaddedPicture(1376, 768, 1366, 768));   // blocks of 4 or 8, and of 16
    CHECK(PaddedPicture(1920, 1088, 1920, 1080));    // blocks of 16
    CHECK(!PaddedPicture(1920, 1080, 1920, 1080));   // nothing to cut
    CHECK(!PaddedPicture(1680, 946, 1680, 945) && !PaddedPicture(1680, 956, 1680, 945));
    CHECK(!PaddedPicture(1368, 784, 1366, 768));     // not one block size for both
    CHECK(!PaddedPicture(1280, 720, 1920, 1080) && !PaddedPicture(1920, 1080, 1280, 720));   // a scene of another size
    CHECK(!PaddedPicture(1680, 944, 1680, 945) && !PaddedPicture(8, 8, 0, 0));
}

// indiefix.2: scene targets drawn in turns.
void TestDepthTurns()
{
    constexpr uint64_t a = 6, b = 9, c = 14, other = 3;
    constexpr uint32_t learned = DepthTurns::kHistory + DepthTurns::kProof;
    DepthTurns turns;
    const auto frame = [&](uint64_t key, uint32_t draws = 760) {
        const DepthUse uses[] = {{key, draws}, {other, 5}};
        return turns.Update(uses, 2);
    };
    for (uint32_t i = 0; i < 100; ++i) CHECK(frame(a) == 0);   // one target: the picker's business
    turns = {};
    uint64_t next = 0;
    for (uint32_t i = 0; i < learned + 40; ++i) {
        const uint64_t now = i & 1 ? b : a;
        CHECK(!next || next == now);
        next = frame(now);
        CHECK(i + 1 < learned ? next == 0 || i + 1 >= DepthTurns::kHistory : next != 0);
    }
    CHECK(frame(a, 3) == 0);                                    // a menu, a loading screen: not sure any more
    CHECK(frame(b) == 0);
    turns = {};
    next = 0;
    const uint64_t three[] = {a, b, c};
    for (uint32_t i = 0; i < learned + 30; ++i) {
        CHECK(!next || next == three[i % 3]);
        next = frame(three[i % 3]);
    }
    CHECK(next == three[(learned + 30) % 3]);
    // The depth pass and the colours of one scene: both drawn into in every frame, now the one busier, now the other.
    turns = {};
    for (uint32_t i = 0; i < 100; ++i) {
        const DepthUse uses[] = {{a, i & 1 ? 700u : 800u}, {b, i & 1 ? 800u : 700u}};
        CHECK(turns.Update(uses, 2) == 0);
    }
    CHECK(DepthTurns{}.Update(nullptr, 0) == 0);

    // depthturns.1 (GitHub 254): four in turns, one draw a frame into the target of two frames before, and a preferred
    // target. `resting`: the draws that one gets. The frames foreseen right, or none foreseen: 0.
    const auto follow = [&](uint32_t most, uint32_t resting, uint64_t preferred, uint32_t preferredDraws) {
        const uint64_t keys[] = {431, 437, 436, 435, 440, 441, 442, 443};
        DepthTurns taken;
        uint64_t foreseen = 0;
        uint32_t right = 0;
        for (uint32_t i = 0; i + 1 < learned + 60; ++i) {     // the first one foreseen is number learned - 1
            const uint64_t now = keys[i % most];
            CHECK(!foreseen || foreseen == now);
            right += foreseen == now;
            const DepthUse uses[] = {{other, 5}, {keys[(i + most - 2) % most], resting}, {now, 104}, {preferred, preferredDraws}};
            foreseen = taken.Update(uses, preferredDraws ? 4 : 3, preferred);
            CHECK(taken.Turns() == (foreseen ? most : 0u));
        }
        return right;
    };
    static_assert(DepthTurns::kMost == 6);
    for (uint32_t most = 3; most <= DepthTurns::kMost; ++most) CHECK(follow(most, 1, 0, 0) == 60);
    CHECK(follow(DepthTurns::kMost + 1, 1, 0, 0) == 0);          // more than are followed
    CHECK(follow(4, kDepthDesertedDraws - 1, 0, 0) == 60);
    CHECK(follow(4, kDepthDesertedDraws, 0, 0) == 0);            // that many are a scene's
    // The scene graph's own answer: outside the turns and drawn into, it is the scene's; one of the turns changes nothing.
    CHECK(follow(4, 1, 900, 60) == 0);
    CHECK(follow(4, 1, 900, 0) == 60);
    CHECK(follow(4, 1, 436, 0) == 60);
    // A small scene: a target with half its draws or more is no resting one, however few those are.
    turns = {};
    for (uint32_t i = 0; i < 100; ++i) {
        const DepthUse uses[] = {{i & 1 ? b : a, 20}, {i & 1 ? a : b, 10}};
        CHECK(turns.Update(uses, 2) == 0);
    }
    // The picker alone, on the same four: the right one at most every third frame. DLSS starts on a run of good frames.
    DepthPicker alone;
    uint32_t met = 0, run = 0, longest = 0;
    for (uint32_t i = 0; i < 300; ++i) {
        const DepthUse uses[] = {{431 + i % 4, 104}};
        const bool good = alone.Update(uses, 1) == uses[0].key;
        met += good;
        run = good ? run + 1 : 0;
        longest = (std::max)(longest, run);
    }
    CHECK(met == 100 && longest == 1);
}

// indiefix.2: a URP game's scene at a size of the game's own (Grunn: 1535x863 in a 2560x1440 window).
void TestOwnScene()
{
    OwnScene own;
    const auto run = [&](bool verified, uint32_t wantW, uint32_t wantH, uint32_t w, uint32_t h, uint32_t frames) {
        for (uint32_t i = 0; i < frames; ++i) own.Update(true, verified, wantW, wantH, w, h, 2560, 1440);
    };
    run(true, 1706, 960, 1706, 960, 1000);                       // a game that follows the pipeline's scale
    CHECK(!own.on);
    run(false, 0, 0, 1023, 575, 1000);                           // nothing read back yet: says nothing
    CHECK(!own.on);
    run(true, 1706, 960, 1023, 575, OwnScene::kMismatches - 1);
    CHECK(!own.on);
    run(true, 1706, 960, 1706, 960, 1);                          // it only took a while
    run(true, 1706, 960, 1023, 575, OwnScene::kMismatches);
    CHECK(own.on && !own.Ready());
    run(false, 0, 0, 1023, 575, 5);                              // our scale is on its way out
    run(false, 0, 0, 1535, 863, OwnScene::kSteady - 1);
    CHECK(!own.Ready());
    run(false, 0, 0, 0, 0, 10);                                  // frames without the depth say nothing
    run(false, 0, 0, 1535, 863, 1);
    CHECK(own.Ready() && own.width == 1535 && own.height == 863);
    run(false, 0, 0, 1280, 960, OwnScene::kSteady);
    CHECK(own.on && !own.Ready());                               // not the window's shape
    run(false, 0, 0, 640, 360, OwnScene::kSteady);
    CHECK(own.on && !own.Ready());                               // less than a third
    run(false, 0, 0, 2560, 1440, OwnScene::kSteady + 1);
    CHECK(!own.on);                                              // its own setting reached the window's size
    run(true, 2560, 1440, 1535, 863, OwnScene::kMismatches);     // DLAA: the scale is 1 and the scene still smaller
    CHECK(own.on);
    own.Update(true, true, 1280, 720, 1535, 863, 1920, 1080);
    CHECK(!own.on);                                              // another window
    own.on = true;
    own.Update(false, false, 0, 0, 1535, 863, 1920, 1080);
    CHECK(!own.on);                                              // DLSS off
}

void TestDepthSteady()
{
    DepthSteady depth;
    const auto run = [&](bool fresh, uint32_t frames) {
        bool used = false;
        for (uint32_t i = 0; i < frames; ++i) used = depth.Update(fresh);
        return used;
    };
    CHECK(!run(false, 1000) && !depth.held);               // a game that has none: nothing to hold
    for (int i = 0; i < 100; ++i) {
        CHECK(!run(false, kDlssHoldFrames));               // DLSS rides through these
        CHECK(run(true, 3) && !depth.held);
    }
    for (uint32_t gap = 1; gap < DepthSteady::kGaps; ++gap) {
        CHECK(!run(false, kDlssHoldFrames + 1));
        CHECK(run(true, 10) && !depth.held);
    }
    CHECK(!run(false, kDlssHoldFrames + 1) && depth.held);
    CHECK(!run(true, DepthSteady::kCalm - 1) && depth.held);
    CHECK(!run(false, 1) && !run(true, DepthSteady::kCalm - 1) && depth.held);   // a break starts the wait over
    CHECK(run(true, 1) && !depth.held);
    // Gaps far apart (loading screens) never add up.
    for (int i = 0; i < 8; ++i) CHECK(!run(false, 60) && run(true, DepthSteady::kWindow) && !depth.held);
}

// V1.8.1: when a DirectX 12 Unreal game's screen percentage is set, and when it is given back.
void TestUnrealScale()
{
    CHECK(ScreenPercentageFits(100.0f, 2560, 2560) && ScreenPercentageFits(66.7f, 1707, 2560) && ScreenPercentageFits(50.0f, 1280, 2560));
    CHECK(!ScreenPercentageFits(1.0f, 2560, 2560) && !ScreenPercentageFits(100.0f, 1707, 2560) && !ScreenPercentageFits(0.0f, 2560, 2560));
    CHECK(!ScreenPercentageFits(100.0f, 0, 2560) && !ScreenPercentageFits(100.0f, 2560, 0));

    UnrealScale scale;
    constexpr uint32_t taken = UnrealScale::kTaken, hold = UnrealScale::kHold;
    CHECK(!scale.Update(true, true, 100, 100, taken - 1));        // DLSS not on the pass for long enough
    CHECK(!scale.Update(true, false, 100, 100, taken));           // the value is not what the scene renders at
    CHECK(!scale.Update(true, true, 100, 97, taken));             // nor lately
    CHECK(scale.Update(true, true, 100, 100, taken) && scale.attempts == 1);
    CHECK(scale.Update(true, false, 100 + hold, 100, 0));         // held while the pass is found again at the new size
    CHECK(scale.Update(true, false, 101 + hold, 90 + hold, 1));   // DLSS is back
    CHECK(!scale.Update(true, false, 91 + 2 * hold, 90 + hold, 1));   // gone for good: the game's own size
    for (uint32_t attempt = 2; attempt <= UnrealScale::kAttempts; ++attempt) {
        const uint64_t frame = 1000 * attempt;
        CHECK(scale.Update(true, true, frame, frame, taken) && scale.attempts == attempt);
        CHECK(!scale.Update(true, true, frame + hold + 1, frame, 0));
    }
    CHECK(!scale.Update(true, true, 9000, 9000, taken));          // enough tries
    CHECK(!scale.Update(false, true, 9001, 9001, taken));         // another choice in the menu starts over
    CHECK(scale.Update(true, true, 9002, 9002, taken) && scale.attempts == 1);
}

// unrealup.1: a DirectX 12 Unreal game below 100 % without temporal upsampling (Grounded, 77 %).
void TestUnrealUpsample()
{
    // The pass works at the scene's size: 1480x832 textures for a 1478x831 view, or the view's size itself.
    CHECK(TaaAtSceneSize(1480, 832, 1480, 832, 1920, 1080) && TaaAtSceneSize(1478, 831, 1480, 832, 1920, 1080));
    // It writes the window's size, the game renders at 100 %, or its output is something else's.
    CHECK(!TaaAtSceneSize(1480, 832, 1920, 1080, 1920, 1080) && !TaaAtSceneSize(1920, 1080, 1920, 1080, 1920, 1080));
    CHECK(!TaaAtSceneSize(1480, 832, 1504, 846, 1920, 1080) && !TaaAtSceneSize(1480, 832, 740, 416, 1920, 1080));
    CHECK(!TaaAtSceneSize(0, 0, 0, 0, 1920, 1080) && !TaaAtSceneSize(1480, 832, 1480, 832, 0, 0));
    CHECK(ScreenPercentageFits(77.0f, 1480, 1920) && ScreenPercentageFits(77.0f, 1478, 1920) && !ScreenPercentageFits(100.0f, 1480, 1920));

    constexpr uint32_t seen = UnrealUpsample::kSeen, missed = UnrealUpsample::kMissed;
    static_assert(missed > UnrealScale::kHold);
    const auto frames = [](UnrealUpsample& state, uint32_t count, bool scene, bool atSceneSize) {
        for (uint32_t i = 0; i < count; ++i) state.Frame(scene, atSceneSize);
    };
    UnrealUpsample up;
    frames(up, seen - 1, true, true);
    CHECK(!up.Update(true, true));                       // not seen for long enough
    frames(up, 100, false, false);                       // a loading screen changes nothing
    CHECK(!up.Update(true, true));
    frames(up, 1, true, true);
    CHECK(!up.Update(true, false));                      // the value found is not what the scene renders at
    CHECK(up.Update(true, true) && up.attempts == 1);
    // The new pass has to be found: held, whatever the menus and loading screens in between.
    frames(up, missed - 1, true, false);
    frames(up, 5000, false, false);
    CHECK(up.Update(true, true));
    up.Taken();
    frames(up, missed - 1, true, false);                 // DLSS had it: the count started over
    CHECK(up.Update(true, false));
    frames(up, 1, true, false);
    CHECK(!up.Update(true, true));                       // lost for good: the game's own setting
    // A few tries, each after the pass was seen at the scene's size again.
    for (uint32_t attempt = 2; attempt <= UnrealUpsample::kAttempts; ++attempt) {
        CHECK(!up.Update(true, true));
        frames(up, seen, true, true);
        CHECK(up.Update(true, true) && up.attempts == attempt);
        frames(up, missed, true, true);
        CHECK(!up.Update(true, true));
    }
    frames(up, 1000, true, true);
    CHECK(!up.Update(true, true));                       // enough tries
    CHECK(!up.Update(false, true) && up.attempts == 0);  // DLSS switched off and on starts over
    frames(up, seen, true, true);
    CHECK(up.Update(true, true) && up.attempts == 1);
    // Kept for a while, the tries start over: a scene hours later is not judged by the first.
    for (uint32_t i = 0; i < UnrealUpsample::kSteady; ++i) up.Taken();
    CHECK(up.Update(true, true) && up.on && up.attempts == 0);
    // A scene at the window's size in between: seen in a row only.
    UnrealUpsample broken;
    frames(broken, seen - 1, true, true);
    frames(broken, 1, true, false);
    frames(broken, seen - 1, true, true);
    CHECK(!broken.Update(true, true));
}

void TestUnrealView()
{
    constexpr uint32_t w = 2560, h = 1440;
    // Found by what the rows hold: the offset in pixels as stored, the rows, and ClipToPrevClip in FeedFrame::camera's
    // form, which moves a point as the matrix does (a row vector times it).
    std::vector<float> rows = UnrealViewRows(0.25f, -0.388889f);
    const UnrealView view = ReadUnrealView(rows.data(), 1024, w, h);
    CHECK(view.found && view.projection == 24 && view.withoutOffset && view.jitterRow == 118 && view.cameraRow == 114 && view.cameraKnown);
    CHECK(Close(view.pixelsX, 0.25, 1e-5) && Close(view.pixelsY, -0.388889, 1e-5));
    {
        const float* const m = rows.data() + 114 * 4;
        const float points[3][3] = {{0.0f, 0.0f, 0.05f}, {-0.7f, 0.4f, 0.0f}, {0.9f, -0.8f, 0.6f}};
        for (const auto& p : points)
        {
            const float px = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12];
            const float py = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
            const float pw = p[0] * m[3] + p[1] * m[7] + p[2] * m[11] + m[15];
            const float* const c = view.camera;
            const float cw = c[8] * p[0] + c[9] * p[1] + c[10] * p[2] + 1.0f;
            CHECK(Close((c[0] * p[0] + c[1] * p[1] + c[2] * p[2] + c[3]) / cw, px / pw, 1e-5));
            CHECK(Close((c[4] * p[0] + c[5] * p[1] + c[6] * p[2] + c[7]) / cw, py / pw, 1e-5));
        }
    }
    // The next frame at the rows found: its own offset.
    {
        const std::vector<float> next = UnrealViewRows(-0.125f, 0.0555556f);
        const UnrealView again = ReadUnrealView(next.data(), 1024, w, h, view);
        CHECK(again.found && again.projection == 24 && again.jitterRow == 118 && again.cameraKnown);
        CHECK(Close(again.pixelsX, -0.125, 1e-5) && Close(again.pixelsY, 0.0555556, 1e-5));
    }
    // An off-centre projection carries a shift of its own: the offset is the difference from the copy without it.
    {
        const std::vector<float> shifted = UnrealViewRows(0.375f, 0.166667f, 0.05f);
        const UnrealView found = ReadUnrealView(shifted.data(), 1024, w, h);
        CHECK(found.found && found.withoutOffset && found.jitterRow == 118 && found.cameraKnown);
        CHECK(Close(found.pixelsX, 0.375, 1e-3) && Close(found.pixelsY, 0.166667, 1e-5));
    }
    // An engine that keeps no TemporalAAJitter: the offset alone, no camera.
    {
        const std::vector<float> bare = UnrealViewRows(0.25f, -0.388889f, 0.0f, false);
        const UnrealView found = ReadUnrealView(bare.data(), 1024, w, h);
        CHECK(found.found && found.jitterRow < 0 && found.cameraRow < 0 && !found.cameraKnown && Close(found.pixelsX, 0.25, 1e-5));
    }
    // No offset this frame (a view without temporal anti-aliasing: a shadow's, a capture's): nothing.
    {
        const std::vector<float> still = UnrealViewRows(0.0f, 0.0f);
        CHECK(!ReadUnrealView(still.data(), 1024, w, h).found);
        CHECK(!ReadUnrealView(still.data(), 1024, w, h, view).found);
    }
    // An offset beyond half a pixel is no camera offset: the projection is no ViewToClip.
    {
        const std::vector<float> wide = UnrealViewRows(3.0f, 0.25f);
        CHECK(!ReadUnrealView(wide.data(), 1024, w, h).found);
    }
    // The rows moved (another layout): not at the rows found before, found afresh.
    {
        std::vector<float> moved(1024, 0.0f);
        std::copy(rows.begin(), rows.end() - 32, moved.begin() + 32);
        CHECK(!ReadUnrealView(moved.data(), 1024, w, h, view).found);
        const UnrealView afresh = ReadUnrealView(moved.data(), 1024, w, h);
        CHECK(afresh.found && afresh.projection == 32 && afresh.jitterRow == 126 && afresh.cameraRow == 122 && afresh.cameraKnown);
    }
    // Too short a buffer, or none: nothing.
    CHECK(!ReadUnrealView(rows.data(), 100, w, h).found);
    CHECK(!ReadUnrealView(nullptr, 1024, w, h).found);
    CHECK(!ReadUnrealView(rows.data(), 1024, 0, h).found);
    // UnrealCamera refuses what no camera gives.
    {
        float out[11]{};
        float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
        // Read through a volatile so MSVC cannot fold the 0 into the inlined division and warn (C4723 as an error).
        const volatile float zeroTerm = 0.0f;
        m[15] = zeroTerm;
        CHECK(!UnrealCamera(m, out));   // w's own term 0
        m[15] = 1.0f;
        CHECK(UnrealCamera(m, out) && out[0] == 1.0f && out[5] == 1.0f && out[3] == 0.0f);
        m[2] = std::numeric_limits<float>::quiet_NaN();
        CHECK(!UnrealCamera(m, out));
    }
}

// unityview.1: a camera of the test's (a place, a turn and the jitter its anti-aliasing puts in the projection).
struct UnityTestCamera
{
    double x, y, z, yaw, pitch, jitterX, jitterY;
};

// Unity's worldToCameraMatrix for it, row after row: the camera's right, up and back (minus forward) as rows, and the
// place moved to the origin.
void UnityTestView(const UnityTestCamera& camera, double* v)
{
    const double cosYaw = std::cos(camera.yaw), sinYaw = std::sin(camera.yaw);
    const double cosPitch = std::cos(camera.pitch), sinPitch = std::sin(camera.pitch);
    const double forward[3] = {sinYaw * cosPitch, sinPitch, cosYaw * cosPitch};
    const double right[3] = {cosYaw, 0.0, -sinYaw};
    const double up[3] = {forward[1] * right[2] - forward[2] * right[1], forward[2] * right[0] - forward[0] * right[2],
        forward[0] * right[1] - forward[1] * right[0]};
    const double back[3] = {-forward[0], -forward[1], -forward[2]};
    const double* const axes[3] = {right, up, back};
    const double place[3] = {camera.x, camera.y, camera.z};
    for (int row = 0; row < 3; ++row)
    {
        double moved = 0.0;
        for (int k = 0; k < 3; ++k)
        {
            v[row * 4 + k] = axes[row][k];
            moved += axes[row][k] * place[k];
        }
        v[row * 4 + 3] = -moved;
    }
    v[12] = 0.0;
    v[13] = 0.0;
    v[14] = 0.0;
    v[15] = 1.0;
}

// The projection as Unity's GPU runs it on Direct3D 11 into a render texture: reversed depth (near 1, far 0), rows
// turned over, and the camera's jitter where its anti-aliasing puts it (NDC x gains -p02, y gains -p12 the rows' way).
void UnityTestProjection(const UnityTestCamera& camera, uint32_t width, uint32_t height, bool jittered, double* p)
{
    const double focal = 1.0 / std::tan(45.0 * 3.14159265358979323846 / 180.0), aspect = double(width) / double(height);
    const double nearPlane = 0.03, farPlane = 1700.0;
    const double a = (nearPlane + farPlane) / (nearPlane - farPlane), b = 2.0 * nearPlane * farPlane / (nearPlane - farPlane);
    const double values[16] = {focal / aspect, 0.0, jittered ? -2.0 * camera.jitterX / double(width) : 0.0, 0.0,
        0.0, -focal, jittered ? 2.0 * camera.jitterY / double(height) : 0.0, 0.0,
        0.0, 0.0, -0.5 - 0.5 * a, -0.5 * b,
        0.0, 0.0, -1.0, 0.0};
    std::memcpy(p, values, sizeof(values));
}

void UnityTestMultiply(const double* a, const double* b, double* out)
{
    for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
        {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) sum += a[row * 4 + k] * b[k * 4 + column];
            out[row * 4 + column] = sum;
        }
}

// UnityPerFrame as the GPU gets it: five colours, glstate_matrix_projection, unity_MatrixV, unity_MatrixInvV,
// unity_MatrixVP (each a column after a column, HLSL's packing, or a row after a row), unity_StereoEyeIndex and
// unity_ShadowColor: 92 floats, the product at float 68 (`lead` floats more before it). `stale`: the first three as
// Unity leaves them when no shader of the pass uses them (nothing, and another camera's view).
std::vector<float> UnityPerFrame(const UnityTestCamera& camera, uint32_t width, uint32_t height, bool columns = true,
    uint32_t lead = 0, double shiftPixels = 0.0, bool stale = false)
{
    double p[16], v[16], inverse[16], vp[16];
    UnityTestProjection(camera, width, height, true, p);
    p[2] -= 2.0 * shiftPixels / double(width);
    UnityTestView(camera, v);
    CHECK(Invert4(v, inverse));
    UnityTestMultiply(p, v, vp);
    if (stale)
    {
        const UnityTestCamera other{-40.0, 12.0, 80.0, 1.2, 0.1, 0.0, 0.0};
        UnityTestView(other, v);
        for (int k = 0; k < 16; ++k) p[k] = inverse[k] = 0.0;
    }
    std::vector<float> values(size_t(lead) + 92, 0.0f);
    for (uint32_t index = 0; index < 20; ++index) values[lead + index] = 0.1f + 0.05f * float(index % 4);
    const double* const matrices[4] = {p, v, inverse, vp};
    for (int which = 0; which < 4; ++which)
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column)
                values[lead + 20 + which * 16 + (columns ? column * 4 + row : row * 4 + column)] = float(matrices[which][row * 4 + column]);
    values[lead + 84] = 0.0f;
    values[lead + 88] = 0.4f;
    values[lead + 89] = 0.4f;
    values[lead + 90] = 0.45f;
    values[lead + 91] = 1.0f;
    return values;
}

// Where `clip` (a homogeneous clip-space point) lands in NDC, and its depth.
void UnityTestNdc(const double* m, const double* world, double& x, double& y, double& d)
{
    double clip[4]{};
    for (int row = 0; row < 4; ++row)
        clip[row] = m[row * 4] * world[0] + m[row * 4 + 1] * world[1] + m[row * 4 + 2] * world[2] + m[row * 4 + 3];
    x = clip[0] / clip[3];
    y = clip[1] / clip[3];
    d = clip[2] / clip[3];
}

// God of War's constants of a view (camerawrites.1; its shaders name them): view, invView, proj, invViewProjNoZReproj, viewProj,
// invViewProj and previousViewProj, each a row after a row, then the eye's places, sizes and times: 624 bytes. Every vertex
// shader takes its place on the screen from viewProj, at float 64.
std::vector<float> GodOfWarView(const UnityTestCamera& before, const UnityTestCamera& now, uint32_t width, uint32_t height)
{
    double p[16], v[16], vInverse[16], vp[16], vpInverse[16], old[16], oldView[16], oldProduct[16];
    UnityTestProjection(now, width, height, true, p);
    UnityTestView(now, v);
    UnityTestMultiply(p, v, vp);
    UnityTestProjection(before, width, height, true, old);
    UnityTestView(before, oldView);
    UnityTestMultiply(old, oldView, oldProduct);
    CHECK(Invert4(v, vInverse) && Invert4(vp, vpInverse));
    std::vector<float> values(156, 0.0f);
    const double* const matrices[7] = {v, vInverse, p, vpInverse, vp, vpInverse, oldProduct};
    for (int which = 0; which < 7; ++which)
        for (int k = 0; k < 16; ++k) values[size_t(which) * 16 + size_t(k)] = float(matrices[which][k]);
    const double places[2][3] = {{before.x, before.y, before.z}, {now.x, now.y, now.z}};
    for (int which = 0; which < 2; ++which)
        for (int k = 0; k < 3; ++k) values[112 + size_t(which) * 4 + size_t(k)] = float(places[which][k]);
    for (int k = 0; k < 3; ++k) values[120 + size_t(k)] = float(v[8 + k]);
    for (int k = 0; k < 3; ++k) values[124 + size_t(k)] = float(places[1][k]);
    values[128] = float(width);
    values[129] = float(height);
    values[130] = 1.0f / float(width);
    values[131] = 1.0f / float(height);
    values[140] = 12.5f;
    values[141] = 1.0f / 60.0f;
    values[142] = 1.0f;
    values[151] = values[152] = values[153] = 0.8f;
    values[155] = 1.0f;
    return values;
}

void TestGodOfWarView()
{
    for (const uint32_t w : {1920u, 1152u})
    {
        const uint32_t h = w * 9 / 16;
        const UnityTestCamera cameras[3] = {{10.0, -50.0, 300.0, 0.30, -0.20, 0.30, -0.20}, {10.2, -50.05, 300.3, 0.32, -0.21, -0.25, 0.40},
            {10.4, -50.1, 300.6, 0.35, -0.22, 0.125, -0.45}};
        const std::vector<float> first = GodOfWarView(cameras[0], cameras[1], w, h), second = GodOfWarView(cameras[1], cameras[2], w, h);
        // The frame's camera and the one before's, in that order, and nothing else of the 39 places passes for one.
        SceneCamera found[4], next[4];
        CHECK(FindSceneCameras(first.data(), 156, w, h, found, 4) == 2 && FindSceneCameras(second.data(), 156, w, h, next, 4) == 2);
        CHECK(found[0].offset == 64 && !found[0].columns && !found[0].turnOnly && found[0].form == CameraForm::eProduct);
        CHECK(found[1].offset == 96 && !found[1].columns);
        CHECK(Close(found[0].jitterX, -0.25, 2e-3) && Close(found[0].jitterY, 0.40, 2e-3) && Close(CameraFovDegrees(found[0]), 90.0, 1e-3));
        // Both were bound for the same draws: the first is the frame's, and stays it once it is the place known.
        const auto choose = [](const SceneCamera (&of)[4], uint32_t held) {
            return ChooseSceneCamera(2, true, [&](uint32_t index) -> const SceneCamera& { return of[index]; }, [](uint32_t) { return 630u; },
                [&](uint32_t index) { return of[index].offset == held; }, held != 0);
        };
        CHECK(choose(found, 0) == 0 && choose(next, 64) == 0);
        // What the game says the camera before was is what was read in the frame before.
        CHECK(std::fabs(next[1].viewProjection[3] - found[0].viewProjection[3]) < 1e-3
            && std::fabs(next[1].viewProjection[15] - found[0].viewProjection[15]) < 1e-3);
        float camera[11]{}, turn[3]{};
        CHECK(CameraClipToPrevClip(found[0], next[0], camera) && CameraTurn(found[0], next[0], turn));
        CHECK(CameraTurnPixels(camera, w, h) > 1.0);
        // A camera that stands still is there twice, and is one.
        const std::vector<float> still = GodOfWarView(cameras[1], cameras[1], w, h);
        SceneCamera twice[4];
        CHECK(FindSceneCameras(still.data(), 156, w, h, twice, 4) == 2 && SameSceneCamera(twice[0], twice[1]));
    }
}

void TestSceneCamera()
{
    constexpr uint32_t w = 1280, h = 720;
    const UnityTestCamera before{10.0, -50.0, 300.0, 0.30, -0.20, 0.30, -0.20};
    const UnityTestCamera now{10.2, -50.05, 300.3, 0.32, -0.21, -0.25, 0.40};
    // unity_MatrixVP found by its shape at float 68 (after the projection, view and inverse view, which are no
    // product's), by columns, with the jitter taken out as pixels of the scene.
    const std::vector<float> first = UnityPerFrame(before, w, h);
    const SceneCamera a = FindSceneCamera(first.data(), uint32_t(first.size()), w, h);
    CHECK(a.found && a.offset == 68 && a.columns);
    CHECK(Close(a.jitterX, 0.30, 1e-3) && Close(a.jitterY, -0.20, 1e-3));
    CHECK(Close(CameraFovDegrees(a), 90.0, 1e-3));
    {
        SceneCamera all[4];
        CHECK(FindSceneCameras(first.data(), uint32_t(first.size()), w, h, all, 4) == 1);
    }
    // As Unity leaves the buffer: the projection, view and inverse view hold what other shaders put there last (here
    // nothing, and another camera's view). The product alone is the camera.
    const std::vector<float> stale = UnityPerFrame(before, w, h, true, 0, 0.0, true);
    const SceneCamera s = FindSceneCamera(stale.data(), uint32_t(stale.size()), w, h);
    CHECK(s.found && s.offset == 68 && SameSceneCamera(s, a));
    // The next frame.
    const std::vector<float> second = UnityPerFrame(now, w, h);
    const SceneCamera b = FindSceneCamera(second.data(), uint32_t(second.size()), w, h);
    CHECK(b.found && b.offset == 68 && Close(b.jitterX, -0.25, 1e-3) && Close(b.jitterY, 0.40, 1e-3));
    CHECK(SameSceneCamera(a, a) && !SameSceneCamera(a, b));
    // ClipToPrevClip moves points of this frame's picture to where the frame before's camera saw them, both cameras
    // without their jitter.
    {
        float c[11]{};
        CHECK(CameraClipToPrevClip(a, b, c));
        double pa[16], pb[16], va[16], vb[16], vpa[16], vpb[16];
        UnityTestProjection(before, w, h, false, pa);
        UnityTestProjection(now, w, h, false, pb);
        UnityTestView(before, va);
        UnityTestView(now, vb);
        UnityTestMultiply(pa, va, vpa);
        UnityTestMultiply(pb, vb, vpb);
        // Points 0.5 m to 400 m in front of the camera, across the picture.
        const double offsets[5][3] = {{0.0, 0.0, 0.5}, {1.5, -0.8, 4.0}, {-6.0, 3.0, 25.0}, {40.0, -20.0, 120.0}, {-90.0, 70.0, 400.0}};
        for (const auto& offset : offsets)
        {
            const double cosYaw = std::cos(now.yaw), sinYaw = std::sin(now.yaw);
            const double cosPitch = std::cos(now.pitch), sinPitch = std::sin(now.pitch);
            const double forward[3] = {sinYaw * cosPitch, sinPitch, cosYaw * cosPitch};
            const double right[3] = {cosYaw, 0.0, -sinYaw};
            // `offset`: to the camera's right, up in the world, and ahead.
            const double world[3] = {now.x + forward[0] * offset[2] + right[0] * offset[0], now.y + forward[1] * offset[2] + offset[1],
                now.z + forward[2] * offset[2] + right[2] * offset[0]};
            double x = 0.0, y = 0.0, d = 0.0, px = 0.0, py = 0.0, pd = 0.0;
            UnityTestNdc(vpb, world, x, y, d);
            UnityTestNdc(vpa, world, px, py, pd);
            const double cw = c[8] * x + c[9] * y + c[10] * d + 1.0;
            CHECK(Close((c[0] * x + c[1] * y + c[2] * d + c[3]) / cw, px, 2e-4));
            CHECK(Close((c[4] * x + c[5] * y + c[6] * d + c[7]) / cw, py, 2e-4));
            // The rows counted the other way (TurnCameraRows): y and y' turn over with them.
            float turned[11]{};
            std::memcpy(turned, c, sizeof(turned));
            TurnCameraRows(turned);
            const double tw = turned[8] * x + turned[9] * -y + turned[10] * d + 1.0;
            CHECK(Close((turned[0] * x + turned[1] * -y + turned[2] * d + turned[3]) / tw, px, 2e-4));
            CHECK(Close((turned[4] * x + turned[5] * -y + turned[6] * d + turned[7]) / tw, -py, 2e-4));
        }
    }
    // A camera that stood still: no motion at all.
    {
        float c[11]{};
        CHECK(CameraClipToPrevClip(a, a, c));
        const float identity[11] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        for (int k = 0; k < 11; ++k) CHECK(Close(c[k], identity[k], 1e-5));
    }
    // Stored a row after a row, or further into the buffer: found there.
    {
        const std::vector<float> rows = UnityPerFrame(before, w, h, false);
        const SceneCamera found = FindSceneCamera(rows.data(), uint32_t(rows.size()), w, h);
        CHECK(found.found && found.offset == 68 && !found.columns && SameSceneCamera(found, a));
        const std::vector<float> later = UnityPerFrame(before, w, h, true, 36);
        const SceneCamera moved = FindSceneCamera(later.data(), uint32_t(later.size()), w, h);
        CHECK(moved.found && moved.offset == 104 && SameSceneCamera(moved, a));
    }
    // An off-centre projection's shift of 3 pixels is no jitter: it stays in the camera.
    {
        const std::vector<float> shifted = UnityPerFrame(before, w, h, true, 0, 3.0);
        const SceneCamera found = FindSceneCamera(shifted.data(), uint32_t(shifted.size()), w, h);
        CHECK(found.found && found.jitterX == 0.0f && Close(found.jitterY, -0.20, 1e-3) && !SameSceneCamera(found, a));
    }
    // A motion-vector pass's buffer with the frame before's camera beside this one's: both found, this one's the same
    // camera as UnityPerFrame's.
    {
        std::vector<float> both(first.begin() + 68, first.begin() + 84);
        both.insert(both.end(), second.begin() + 68, second.begin() + 84);
        SceneCamera found[4];
        CHECK(FindSceneCameras(both.data(), uint32_t(both.size()), w, h, found, 4) == 2);
        CHECK(SameSceneCamera(found[0], a) && SameSceneCamera(found[1], b));
    }
    // gamecam.2: pixels square to the scene's shape. A square 90-degree view (a light's, a cube face's) is no camera of
    // a 16:9 scene, though it is one of a square scene (Elden Ring, 6 Dec: such a matrix at its scene's depth draws was
    // taken for the camera); nor are a view's rows read with its forward after them (a depth that is a constant: no
    // inverse), or two views read across (the first one's last row a constant z).
    CHECK(Close(a.pixelShape, 1.0, 1e-3));
    {
        double v[16], vp[16];
        UnityTestView(before, v);
        const double nearPlane = 0.03, farPlane = 1700.0;
        const double za = (nearPlane + farPlane) / (nearPlane - farPlane), zb = 2.0 * nearPlane * farPlane / (nearPlane - farPlane);
        const double cube[16] = {1.0, 0.0, 0.0, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 0.0, -0.5 - 0.5 * za, -0.5 * zb, 0.0, 0.0, -1.0, 0.0};
        UnityTestMultiply(cube, v, vp);
        std::vector<float> values(16);
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column) values[size_t(column) * 4 + size_t(row)] = float(vp[row * 4 + column]);
        CHECK(!FindSceneCamera(values.data(), 16, w, h).found);
        const SceneCamera onSquare = FindSceneCamera(values.data(), 16, h, h);
        CHECK(onSquare.found && Close(CameraFovDegrees(onSquare), 90.0, 1e-3) && Close(onSquare.pixelShape, 1.0, 1e-3));
        for (int k = 0; k < 12; ++k) values[size_t(k)] = float(v[k]);
        for (int k = 0; k < 4; ++k) values[12 + size_t(k)] = float(v[8 + k]);
        CHECK(!FindSceneCamera(values.data(), 16, w, h).found);
        CHECK(!FindSceneCamera(values.data(), 16, h, h).found);
        std::vector<float> two(32);
        for (int k = 0; k < 16; ++k) two[size_t(k)] = two[16 + size_t(k)] = float(v[k]);
        CHECK(!FindSceneCamera(two.data(), 32, w, h).found);
    }
    // gamecam.2: a depth reversed to a far plane at infinity (z the near plane's distance alone): found, and its
    // ClipToPrevClip moves points as the two cameras see them.
    {
        const auto infinite = [&](const UnityTestCamera& camera, double* vp) {
            double v[16];
            UnityTestView(camera, v);
            const double focal = 1.0 / std::tan(30.0 * 3.14159265358979323846 / 180.0), aspect = double(w) / double(h);
            const double p[16] = {focal / aspect, 0.0, 0.0, 0.0, 0.0, focal, 0.0, 0.0, 0.0, 0.0, 0.0, 0.1, 0.0, 0.0, -1.0, 0.0};
            UnityTestMultiply(p, v, vp);
        };
        double vpa[16], vpb[16];
        infinite(before, vpa);
        infinite(now, vpb);
        std::vector<float> values(32);
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column)
            {
                values[size_t(column) * 4 + size_t(row)] = float(vpa[row * 4 + column]);
                values[16 + size_t(column) * 4 + size_t(row)] = float(vpb[row * 4 + column]);
            }
        const SceneCamera ia = FindSceneCamera(values.data(), 16, w, h);
        const SceneCamera ib = FindSceneCamera(values.data() + 16, 16, w, h);
        CHECK(ia.found && ib.found && ia.columns && Close(CameraFovDegrees(ia), 60.0, 1e-3) && Close(ia.pixelShape, 1.0, 1e-3));
        float c[11]{};
        CHECK(CameraClipToPrevClip(ia, ib, c));
        const double offsets[4][3] = {{0.0, 0.0, 0.5}, {1.5, -0.8, 4.0}, {-6.0, 3.0, 25.0}, {40.0, -20.0, 120.0}};
        for (const auto& offset : offsets)
        {
            const double cosYaw = std::cos(now.yaw), sinYaw = std::sin(now.yaw);
            const double cosPitch = std::cos(now.pitch), sinPitch = std::sin(now.pitch);
            const double forward[3] = {sinYaw * cosPitch, sinPitch, cosYaw * cosPitch};
            const double right[3] = {cosYaw, 0.0, -sinYaw};
            const double world[3] = {now.x + forward[0] * offset[2] + right[0] * offset[0], now.y + forward[1] * offset[2] + offset[1],
                now.z + forward[2] * offset[2] + right[2] * offset[0]};
            double x = 0.0, y = 0.0, d = 0.0, px = 0.0, py = 0.0, pd = 0.0;
            UnityTestNdc(vpb, world, x, y, d);
            UnityTestNdc(vpa, world, px, py, pd);
            CHECK(d > 0.0 && d < 1.0);
            const double cw = c[8] * x + c[9] * y + c[10] * d + 1.0;
            CHECK(Close((c[0] * x + c[1] * y + c[2] * d + c[3]) / cw, px, 2e-4));
            CHECK(Close((c[4] * x + c[5] * y + c[6] * d + c[7]) / cw, py, 2e-4));
        }
    }
    // What is no camera: a product whose z does not follow w, a number that is not one, a bare projection (no view moves
    // the world), UnityPerCameraRare's four (a projection, its inverse, and two transforms), too short a buffer, or none.
    {
        std::vector<float> broken = stale;
        broken[68 + 1 * 4 + 2] += 0.5f;   // the product's z row, y (by columns: column 1, row 2)
        CHECK(!FindSceneCamera(broken.data(), uint32_t(broken.size()), w, h).found);
        broken = stale;
        broken[68 + 5] = std::numeric_limits<float>::quiet_NaN();
        CHECK(!FindSceneCamera(broken.data(), uint32_t(broken.size()), w, h).found);
        // unityview.3: a lens no game draws with (Subnautica's stale neighbours read as rows passed for a 179-degree
        // camera), and pixels three times taller than wide.
        broken = stale;
        for (const uint32_t at : {68u + 1u, 68u + 5u, 68u + 9u, 68u + 13u}) broken[at] *= 0.005f;   // the y row
        CHECK(!FindSceneCamera(broken.data(), uint32_t(broken.size()), w, h).found);
        broken = stale;
        for (const uint32_t at : {68u, 72u, 76u, 80u}) broken[at] *= 3.0f;   // the x row
        CHECK(!FindSceneCamera(broken.data(), uint32_t(broken.size()), w, h).found);
        double p[16], inverseP[16], v[16], inverseV[16];
        UnityTestProjection(before, w, h, true, p);
        CHECK(Invert4(p, inverseP));
        UnityTestView(before, v);
        CHECK(Invert4(v, inverseV));
        std::vector<float> rare(64, 0.0f);
        const double* const matrices[4] = {p, inverseP, v, inverseV};
        for (int which = 0; which < 4; ++which)
            for (int row = 0; row < 4; ++row)
                for (int column = 0; column < 4; ++column)
                    rare[size_t(which) * 16 + size_t(column) * 4 + size_t(row)] = float(matrices[which][row * 4 + column]);
        CHECK(!FindSceneCamera(rare.data(), 64, w, h).found);
        CHECK(!FindSceneCamera(stale.data(), 80, w, h).found);   // ends before the product
        CHECK(!FindSceneCamera(nullptr, 92, w, h).found);
        CHECK(!FindSceneCamera(first.data(), uint32_t(first.size()), 0, h).found);
        float c[11]{};
        CHECK(!CameraClipToPrevClip(SceneCamera{}, a, c));
    }
}

// camerasolve.1: a camera stored as a projection and a view beside each other, and one that only turns.
void TestCameraForms()
{
    constexpr uint32_t w = 1280, h = 720;
    const UnityTestCamera before{10.0, -50.0, 300.0, 0.30, -0.20, 0.30, -0.20};
    const UnityTestCamera now{10.2, -50.05, 300.3, 0.32, -0.21, -0.25, 0.40};
    const auto put = [](std::vector<float>& values, uint32_t at, const double* m, bool columns) {
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column) values[at + size_t(columns ? column * 4 + row : row * 4 + column)] = float(m[row * 4 + column]);
    };
    const auto moves = [](const SceneCamera& from, const SceneCamera& to, const SceneCamera& fromPair, const SceneCamera& toPair) {
        float one[11]{}, other[11]{};
        CHECK(CameraClipToPrevClip(from, to, one) && CameraClipToPrevClip(fromPair, toPair, other));
        for (int k = 0; k < 11; ++k) CHECK(Close(one[k], other[k], 2e-4 * (1.0 + std::fabs(double(one[k])))));
    };
    // Unity's buffer without its product: its projection and its view, in the camera's stead, both ways round and both ways
    // stored. With the product there, that is the one camera of the buffer (TestSceneCamera).
    const std::vector<float> first = UnityPerFrame(before, w, h), second = UnityPerFrame(now, w, h);
    const SceneCamera a = FindSceneCamera(first.data(), uint32_t(first.size()), w, h), b = FindSceneCamera(second.data(), uint32_t(second.size()), w, h);
    CHECK(a.form == CameraForm::eProduct && !a.turnOnly && Close(a.focalY, 1.0, 1e-5) && Close(a.focalX, 720.0 / 1280.0, 1e-5));
    for (int order = 0; order < 4; ++order)
    {
        const bool columns = (order & 1) != 0, viewFirst = (order & 2) != 0;
        std::vector<float> pairs[2] = {std::vector<float>(60, 0.25f), std::vector<float>(60, 0.25f)};
        for (int which = 0; which < 2; ++which)
        {
            double p[16], v[16];
            UnityTestProjection(which ? now : before, w, h, true, p);
            UnityTestView(which ? now : before, v);
            put(pairs[which], 12, viewFirst ? v : p, columns);
            put(pairs[which], 28, viewFirst ? p : v, columns);
        }
        const SceneCamera pa = FindSceneCamera(pairs[0].data(), 60, w, h), pb = FindSceneCamera(pairs[1].data(), 60, w, h);
        CHECK(pa.found && pb.found && pa.offset == 12 && pa.columns == columns && !pa.turnOnly
            && pa.form == (viewFirst ? CameraForm::eViewProjection : CameraForm::eProjectionView));
        CHECK(Close(pa.jitterX, 0.30, 1e-3) && Close(pa.jitterY, -0.20, 1e-3) && Close(CameraFovDegrees(pa), 90.0, 1e-3));
        moves(a, b, pa, pb);
        // Read again where it was found, by itself.
        const SceneCamera again = SceneCameraAt(pairs[0].data() + pa.offset, CameraFloats(pa.form), 0, pa.columns, w, h, pa.form);
        CHECK(again.found && SameSceneCamera(again, pa) && CameraFloats(pa.form) == 32 && CameraFloats(CameraForm::eProduct) == 16);
        CHECK(!FindSceneCamera(pairs[0].data(), 40, w, h).found);   // the second one cut off
    }
    // Elden Ring's scene (its log, 6 Dec 2026): the view, then the projection, a row after a row, the depth reversed. Read across
    // the two by columns it made a camera that never moved, its depth a constant below 0.
    {
        std::vector<float> values(64, 0.0f);
        const double yaw = 0.7, pitch = 0.2;
        const double forward[3] = {std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
        const double right[3] = {std::cos(yaw), 0.0, -std::sin(yaw)};
        const double up[3] = {forward[1] * right[2] - forward[2] * right[1], forward[2] * right[0] - forward[0] * right[2],
            forward[0] * right[1] - forward[1] * right[0]};
        const double view[16] = {right[0], right[1], right[2], 41.0, up[0], up[1], up[2], -7.5, forward[0], forward[1], forward[2], 12.0,
            0.0, 0.0, 0.0, 1.0};
        const double projection[16] = {1.2634, 0.0, 0.0, 0.0, 0.0, 2.24604, 0.0, 0.0, 0.0, 0.0, -5.007e-06, 0.0500673, 0.0, 0.0, 1.0, 0.0};
        put(values, 0, view, false);
        put(values, 16, projection, false);
        SceneCamera found[4];
        CHECK(FindSceneCameras(values.data(), 64, 1920, 1080, found, 4) == 1);
        CHECK(found[0].found && found[0].offset == 0 && !found[0].columns && found[0].form == CameraForm::eViewProjection
            && Close(CameraFovDegrees(found[0]), 48.0, 0.01) && Close(found[0].pixelShape, 1.0, 1e-3));
        CHECK(!SceneCameraAt(values.data(), 64, 12, true, 1920, 1080).found);
    }
    // A camera kept at the origin: found where there is no other, no ClipToPrevClip, and its turn is the whole camera's.
    {
        UnityTestCamera beforeAtOrigin = before, nowAtOrigin = now;
        beforeAtOrigin.x = beforeAtOrigin.y = beforeAtOrigin.z = nowAtOrigin.x = nowAtOrigin.y = nowAtOrigin.z = 0.0;
        double p[16], v[16], vp[16];
        std::vector<float> values[2] = {std::vector<float>(16), std::vector<float>(16)};
        for (int which = 0; which < 2; ++which)
        {
            UnityTestProjection(which ? now : before, w, h, true, p);
            UnityTestView(which ? nowAtOrigin : beforeAtOrigin, v);
            UnityTestMultiply(p, v, vp);
            put(values[which], 0, vp, true);
        }
        const SceneCamera oa = FindSceneCamera(values[0].data(), 16, w, h), ob = FindSceneCamera(values[1].data(), 16, w, h);
        CHECK(oa.found && ob.found && oa.turnOnly && ob.turnOnly && Close(oa.jitterX, 0.30, 1e-3) && Close(oa.focalY, 1.0, 1e-5));
        float c[11]{}, turn[3]{}, whole[3]{};
        CHECK(!CameraClipToPrevClip(oa, ob, c) && !CameraClipToPrevClip(a, ob, c) && !CameraClipToPrevClip(oa, b, c));
        CHECK(CameraTurn(oa, ob, turn) && CameraTurn(a, b, whole));
        for (int k = 0; k < 3; ++k) CHECK(Close(turn[k], whole[k], 1e-5));
        CHECK(std::fabs(turn[1]) > 0.01f);
        // The turn moves places far away as the whole camera's ClipToPrevClip does: r' = R r, r = (x / fx, y / fy, 1).
        CHECK(CameraClipToPrevClip(a, b, c));
        const double angle = std::sqrt(double(turn[0]) * turn[0] + double(turn[1]) * turn[1] + double(turn[2]) * turn[2]);
        for (const auto& place : {std::array<double, 2>{0.0, 0.0}, std::array<double, 2>{0.8, -0.7}, std::array<double, 2>{-0.6, 0.5}})
        {
            const double ray[3] = {place[0] / b.focalX, place[1] / b.focalY, 1.0};
            const double axis[3] = {turn[0] / angle, turn[1] / angle, turn[2] / angle};
            const double along = axis[0] * ray[0] + axis[1] * ray[1] + axis[2] * ray[2];
            const double across[3] = {axis[1] * ray[2] - axis[2] * ray[1], axis[2] * ray[0] - axis[0] * ray[2], axis[0] * ray[1] - axis[1] * ray[0]};
            double was[3];
            for (int k = 0; k < 3; ++k) was[k] = ray[k] * std::cos(angle) + across[k] * std::sin(angle) + axis[k] * along * (1.0 - std::cos(angle));
            const double cw = c[8] * place[0] + c[9] * place[1] + 1.0;   // the depth reversed: 0 is the far plane
            CHECK(Close((c[0] * place[0] + c[1] * place[1] + c[3]) / cw, b.focalX * was[0] / was[2], 5e-4));
            CHECK(Close((c[4] * place[0] + c[5] * place[1] + c[7]) / cw, b.focalY * was[1] / was[2], 5e-4));
        }
        // The rows counted the other way: the turn about the height stays, the other two turn over. Twice is nothing.
        float mirrored[3] = {turn[0], turn[1], turn[2]};
        MirrorCameraTurn(mirrored);
        CHECK(mirrored[0] == -turn[0] && mirrored[1] == turn[1] && mirrored[2] == -turn[2]);
        // No turn at all, and one of another view.
        CHECK(CameraTurn(oa, oa, turn) && Close(turn[0], 0.0, 1e-6) && Close(turn[1], 0.0, 1e-6) && Close(turn[2], 0.0, 1e-6));
        const UnityTestCamera elsewhere{10.0, -50.0, 300.0, 1.8, -0.20, 0.0, 0.0};
        const std::vector<float> cut = UnityPerFrame(elsewhere, w, h);
        CHECK(!CameraTurn(a, FindSceneCamera(cut.data(), uint32_t(cut.size()), w, h), turn) && !CameraTurn(SceneCamera{}, a, turn));
        // Beside a camera that says where it is, it is not listed; a bare projection still is none.
        std::vector<float> both = values[0];
        both.insert(both.end(), first.begin() + 68, first.begin() + 84);
        SceneCamera found[4];
        CHECK(FindSceneCameras(both.data(), 32, w, h, found, 4) == 1 && !found[0].turnOnly && SameSceneCamera(found[0], a));
        std::vector<float> bare(16);
        UnityTestProjection(before, w, h, true, p);
        put(bare, 0, p, true);
        CHECK(!FindSceneCamera(bare.data(), 16, w, h).found);
        // Which is the frame's: one that only turns where there is no other, and not once the game's camera is known to move.
        const SceneCamera seen[2] = {oa, a};
        const uint32_t draws[2] = {900, 10};
        const auto choose = [&](uint32_t count, bool knownMoves) {
            return ChooseSceneCamera(count, false, [&](uint32_t index) -> const SceneCamera& { return seen[index]; },
                [&](uint32_t index) { return draws[index]; }, [](uint32_t) { return false; }, knownMoves);
        };
        CHECK(choose(2, false) == 1 && choose(1, false) == 0 && choose(1, true) == -1);
    }
}

// camerasolve.1: a camera in a standard depth and in nearness, how sure the lens is, and what is left out for it.
void TestCameraSolve()
{
    // The two forms move a place alike, and each is the other's other.
    const float standing[11] = {1.01f, 0.02f, -0.6f, 0.63f, -0.01f, 0.99f, 0.1f, -0.12f, 0.03f, -0.02f, 0.4f};
    float nearness[11]{}, back[11]{};
    CHECK(MirrorCameraDepth(standing, nearness) && MirrorCameraDepth(nearness, back));
    for (int k = 0; k < 11; ++k) CHECK(Close(back[k], standing[k], 1e-5));
    for (const double d : {0.0, 0.5, 0.97, 1.0})
        for (const double x : {-0.7, 0.4})
        {
            const double y = 0.3, n = 1.0 - d;
            const double w = standing[8] * x + standing[9] * y + standing[10] * d + 1.0, wn = nearness[8] * x + nearness[9] * y + nearness[10] * n + 1.0;
            CHECK(Close((standing[0] * x + standing[1] * y + standing[2] * d + standing[3]) / w,
                (nearness[0] * x + nearness[1] * y + nearness[2] * n + nearness[3]) / wn, 1e-5));
            CHECK(Close((standing[4] * x + standing[5] * y + standing[6] * d + standing[7]) / w,
                (nearness[4] * x + nearness[5] * y + nearness[6] * n + nearness[7]) / wn, 1e-5));
        }
    // A camera that went back past the near plane: turned over it is still one for the shaders, and none for the generator.
    float past[11]{};
    std::memcpy(past, standing, sizeof(past));
    past[10] = -1.6f;
    CHECK(!MirrorCameraDepth(past, back) && MirrorCameraDepth(past, back, true));
    // Exactly at it there is nothing to divide by. Volatile: the compiler sees the 0 otherwise and warns of the division that
    // the function does not come to (C4723, an error here).
    const volatile float at = -1.0f;
    past[10] = at;
    CHECK(!MirrorCameraDepth(past, back, true));

    // The estimate is steady once the middle half of enough turns agree.
    {
        LensEstimate estimate;
        LensSample sample;
        sample.valid = true;
        for (uint32_t index = 0; index < 23; ++index) {
            sample.fovY = 0.9 + 0.001 * double(index % 5);
            estimate.Add(sample);
        }
        CHECK(!estimate.Steady());
        estimate.Add(sample);
        CHECK(estimate.Steady());
        for (uint32_t index = 0; index < kLensSamples; ++index) {
            sample.fovY = index % 2 ? 0.9 : 1.1;
            estimate.Add(sample);
        }
        CHECK(estimate.Known() && !estimate.Steady());
    }
    // A lens refused on more than half of 60 frames rests, twice as long the next time; the others go on.
    {
        LensTrust trust;
        CHECK(!trust.Usable(LensSource::eNone, 1000) && trust.Usable(LensSource::eUnity, 1000));
        for (uint32_t frame = 0; frame < 59; ++frame) CHECK(!trust.Add(LensSource::eUnity, 1000 + frame, 1, 1));
        CHECK(trust.Add(LensSource::eUnity, 1059, 1, 1));
        CHECK(!trust.Usable(LensSource::eUnity, 1658) && trust.Usable(LensSource::eUnity, 1659) && trust.Usable(LensSource::eGame, 1100));
        CHECK(trust.Add(LensSource::eUnity, 2000, 60, 31) && trust.restUntil[uint32_t(LensSource::eUnity)] == 3200);
        CHECK(!trust.Add(LensSource::eGame, 2000, 60, 30) && trust.Usable(LensSource::eGame, 2001) && !trust.distrusts[uint32_t(LensSource::eGame)]);
        CHECK(!trust.Add(LensSource::eNone, 2000, 60, 60) && !trust.Add(LensSource::eGame, 2000, 0, 0) && !trust.Add(LensSource::eGame, 2000, 1, 2));
        CHECK(Same(LensSourceName(LensSource::eTurn), "game_turn") && Same(LensSourceName(LensSource::eEstimate), "estimate"));
    }
    // How far off the lower share of the counted places is.
    {
        uint64_t bins[kTruthBins]{};
        CHECK(TruthWithin(bins, 0.5) < 0.0);
        bins[0] = 100;
        CHECK(Close(TruthWithin(bins, 0.5), 0.125, 1e-9) && Close(TruthWithin(bins, 1.0), 0.25, 1e-9));
        bins[3] = 100;   // 1 to 2 pixels
        CHECK(Close(TruthWithin(bins, 0.5), 0.25, 1e-9) && Close(TruthWithin(bins, 0.75), 1.5, 1e-9));
        bins[7] = 200;   // over 16
        CHECK(Close(TruthWithin(bins, 0.75), 24.0, 1e-9) && Close(TruthWithin(bins, 1.0), 32.0, 1e-9));
    }
}

// gamecam.1: a camera's turn on the picture (CameraTurnPixels), and the trust kept in the game's camera against the
// game's own vectors (CameraTrust).
void TestCameraTrust()
{
    {
        // Standing still: no move.
        const float still[11] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        CHECK(CameraTurnPixels(still, 1920, 1080) == 0.0);
        // A small turn about the vertical: the picture moves by 0.01 of NDC across at either end of the depth, 9.6 pixels.
        const float turn[11] = {1.0f, 0.0f, 0.0f, 0.01f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        CHECK(Close(CameraTurnPixels(turn, 1920, 1080), 9.6, 1e-3));
        // A step whose move grows with the depth: none at one end, so no turn.
        const float step[11] = {1.0f, 0.0f, 0.05f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        CHECK(CameraTurnPixels(step, 1920, 1080) == 0.0);
        // No output size, or a w at or below zero: nothing said.
        CHECK(CameraTurnPixels(turn, 0, 1080) == 0.0);
        const float behind[11] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -2.0f};
        CHECK(CameraTurnPixels(behind, 1920, 1080) == 0.0);
    }
    constexpr uint64_t texels = 100000;
    // The game's main camera, turning: off only where something moves of itself (2% of the vectors). Votes for it, a
    // round each 60, trusted all along.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 1800, 0, true));
        CHECK(trust.Trusted(201) && trust.allFor == 200 && trust.allAgainst == 0 && trust.rounds == 3 && trust.distrusts == 0);
    }
    // Standing still, the vectors and the camera agreeing: nothing tells (no votes).
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 100; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 0, 0, false));
        CHECK(trust.allFor == 0 && trust.allAgainst == 0 && trust.rounds == 0);
    }
    // Too few vectors of the game's to tell (under 5% of the output): no votes, however far off.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 100; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 4000, 4000, 0, false));
        CHECK(trust.allFor == 0 && trust.allAgainst == 0);
    }
    // Subnautica's plants: the game's vectors leave the camera's motion out on most of what has vectors, and the picture
    // backs the camera on a third of that. Votes for the camera.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 20000, 15000, 5000, true));
        CHECK(trust.Trusted(201) && trust.allFor == 200 && trust.allAgainst == 0 && trust.distrusts == 0);
    }
    // Not judged against the picture (no luma): no votes against however far off.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, false, texels, 90000, 85000, 0, false));
        CHECK(trust.Trusted(201) && trust.allAgainst == 0);
    }
    // A camera that is not the frame's (another view's, a frame late): off nearly everywhere the picture moved, the
    // picture not backing it. The 60th vote puts it out for 600 frames, in which nothing is counted; out again, it rests
    // 1200 frames.
    {
        CameraTrust trust;
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 85000, 500, false));
        CHECK(trust.Add(frame, 1, true, texels, 90000, 85000, 500, false));
        CHECK(!trust.Trusted(frame) && !trust.Trusted(frame + 599) && trust.Trusted(frame + 600) && trust.distrusts == 1);
        CHECK(!trust.Add(frame + 1, 1, true, texels, 90000, 85000, 500, false));
        CHECK(trust.allAgainst == 60 && trust.rounds == 1);
        frame += 600;
        for (uint32_t vote = 1; vote < 60; ++vote, ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 85000, 500, false));
        CHECK(trust.Add(frame, 1, true, texels, 90000, 85000, 500, false));
        CHECK(trust.restUntil == frame + 1200 && trust.distrusts == 2);
    }
    // Three votes in four against put it out; 44 of 60 do not. Two frames at once count twice.
    {
        CameraTrust trust;
        uint64_t frame = 1;
        for (uint32_t vote = 0; vote < 60; ++vote, ++frame)
        {
            if (vote < 44) trust.Add(frame, 1, true, texels, 90000, 85000, 500, false);
            else trust.Add(frame, 1, true, texels, 90000, 1800, 0, true);
        }
        CHECK(trust.Trusted(frame) && trust.rounds == 1 && trust.distrusts == 0);
        for (uint32_t vote = 0; vote < 29; ++vote, ++frame)
            CHECK(!trust.Add(frame, 2, true, 2 * texels, 180000, 170000, 1000, false));
        CHECK(trust.Add(frame, 2, true, 2 * texels, 180000, 170000, 1000, false));
        CHECK(!trust.Trusted(frame) && trust.rounds == 2 && trust.distrusts == 1);
    }
    // camtrust.1, Subnautica in quick back-and-forth movement (6 Dec): vectors on 18% of the output (hands, plants), 85%
    // of them off the camera, the picture backing it on none of those; the world's picture moved 4 steps a place and the
    // camera's motion explains it (moved/still 0.4). The world votes for it: never put out.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 6000, 2400};
        for (uint64_t frame = 1; frame <= 600; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.Trusted(601) && trust.allFor == 600 && trust.allAgainst == 0 && trust.distrusts == 0);
        CHECK(Close(trust.lastWorld, 0.4, 1e-9) && Close(trust.lastOff, 0.85, 1e-9));
    }
    // Standing still, the hands moving: the world's picture did not move (0.4 steps a place) and the camera's motion
    // left it so (moved/still 1). No votes either way.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 600, 600};
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.Trusted(201) && trust.allFor == 0 && trust.allAgainst == 0);
    }
    // Between backing and refuting (moved/still 0.85): no vote.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 6000, 5100};
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.allFor == 0 && trust.allAgainst == 0);
    }
    // Elden Ring's misread on gamecam.2: a camera that does not move while the picture does (moved == still) refutes
    // itself on the world, the vectors are off it: out at the 60th vote, as before.
    {
        CameraTrust trust;
        const CameraPicture world{200, 2000, 2000};
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 79000, 2000, false, world));
        CHECK(trust.Add(frame, 1, true, texels, 90000, 79000, 2000, false, world));
        CHECK(trust.distrusts == 1 && Close(trust.lastWorld, 1.0, 1e-9));
    }
    // A camera that moves the world the wrong way (moved/still 1.5): out at the 60th vote.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 6000, 9000};
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.Add(frame, 1, true, texels, 18000, 15300, 0, false, world));
        CHECK(trust.distrusts == 1);
    }
    // Too few places of the world (vectors nearly everywhere): the world does not speak, the vectors decide as before.
    // Two frames at once need twice the places.
    {
        CameraTrust trust;
        const CameraPicture few{40, 400, 100};
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 90000, 85000, 500, false, few));
        CHECK(trust.Add(frame, 1, true, texels, 90000, 85000, 500, false, few));
        CHECK(trust.lastWorld < 0.0);
        CameraTrust pairs;
        const CameraPicture half{100, 1000, 250};
        for (frame = 1; frame < 30; ++frame)
            CHECK(!pairs.Add(frame, 2, true, 2 * texels, 180000, 170000, 1000, false, half));
        CHECK(pairs.Add(frame, 2, true, 2 * texels, 180000, 170000, 1000, false, half));
    }
    // Not judged: the world does not speak (no picture of the frame before), and nothing votes against.
    {
        CameraTrust trust;
        const CameraPicture world{1500, 6000, 9000};
        for (uint64_t frame = 1; frame <= 200; ++frame)
            CHECK(!trust.Add(frame, 1, false, texels, 18000, 15300, 0, false, world));
        CHECK(trust.allAgainst == 0 && trust.lastWorld < 0.0);
    }
}

// picturetrust.1: in a game that writes no vectors the world's picture alone votes on the game's camera.
void TestPictureTrust()
{
    constexpr uint64_t texels = 100000;
    // Shift At Midnight (22 Dec): a camera whose motion fits the picture several times worse than none. Out at the 60th
    // vote, checked again after 600 frames.
    {
        CameraTrust trust;
        const CameraPicture world{9000, 18000, 90000};
        uint64_t frame = 1;
        for (; frame < 60; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 0, 0, 0, false, world));
        CHECK(trust.Add(frame, 1, true, texels, 0, 0, 0, false, world));
        CHECK(!trust.Trusted(frame + 599) && trust.Trusted(frame + 600) && trust.distrusts == 1 && trust.lastAlone);
        CHECK(Close(trust.lastWorld, 5.0, 1e-9) && trust.lastOff == 0.0);
    }
    // A right camera over a moving world is backed, and a few bad frames among many good ones do not put it out.
    {
        CameraTrust trust;
        const CameraPicture good{9000, 36000, 18000}, bad{9000, 18000, 36000};
        for (uint64_t frame = 1; frame <= 600; ++frame)
            CHECK(!trust.Add(frame, 1, true, texels, 0, 0, 0, true, frame % 5 ? good : bad));
        CHECK(trust.Trusted(601) && trust.allFor == 480 && trust.allAgainst == 120 && trust.distrusts == 0);
    }
    // Level with standing still (grain, a flickering lamp), a still picture, too few places, or no picture to judge by:
    // no vote.
    {
        CameraTrust trust;
        for (uint64_t frame = 1; frame <= 200; ++frame) {
            CHECK(!trust.Add(frame, 1, true, texels, 0, 0, 0, true, CameraPicture{9000, 45000, 54000}));
            CHECK(!trust.Add(frame, 1, true, texels, 0, 0, 0, true, CameraPicture{9000, 0, 0}));
            CHECK(!trust.Add(frame, 1, true, texels, 0, 0, 0, true, CameraPicture{40, 80, 400}));
            CHECK(!trust.Add(frame, 1, false, texels, 0, 0, 0, true, CameraPicture{9000, 18000, 90000}));
        }
        CHECK(trust.allFor == 0 && trust.allAgainst == 0 && trust.Trusted(201));
    }
}

// screenrole.1: which texture is the game's own screen while DLSS upscales at the scene event.
void TestScreenTexture()
{
    // Known after two windows whose stretch read the same texture; an effect's scratch texture bound first is not it.
    {
        ScreenTexture screen;
        CHECK(!screen.Is(7, 2));
        screen.Shown(7, 2);
        CHECK(!screen.Is(7, 2));
        screen.Shown(7, 2);
        CHECK(screen.Is(7, 2) && !screen.Is(5, 0) && !screen.Is(0, 2));
        // The texture is what counts, wherever it is bound that frame.
        CHECK(screen.Is(7, 4));
        // A window without a stretch: nothing is known any more.
        screen.Shown(0, 0);
        CHECK(!screen.Is(7, 2));
    }
    // Two textures taking turns: known by their place once the windows agree on that, and by the texture again later.
    {
        ScreenTexture screen;
        for (uint32_t window = 0; window < 8; ++window) {
            const uint64_t texture = 20 + window % 2;
            CHECK(screen.Is(texture, 2) == (window >= 2));
            CHECK(!screen.Is(texture, 0) && !screen.Is(9, 0));
            screen.Shown(texture, 2);
        }
        screen.Shown(21, 2);
        CHECK(screen.Is(21, 2) && !screen.Is(20, 2));
    }
    // Neither the texture nor the place holds: never.
    {
        ScreenTexture screen;
        for (uint32_t window = 0; window < 8; ++window) {
            CHECK(!screen.Is(40 + window, window));
            screen.Shown(40 + window, window);
        }
    }
    // A window that lost what the game drew there: left alone for kRestWindows, learning meanwhile.
    {
        ScreenTexture screen;
        screen.Shown(7, 2);
        screen.Shown(7, 2);
        screen.Lost();
        for (uint32_t window = 0; window < ScreenTexture::kRestWindows; ++window) {
            CHECK(!screen.Is(7, 2));
            screen.Shown(7, 2);
        }
        CHECK(screen.Is(7, 2));
    }
}

// layerview.1: [SceneFeed] LayerView, its opacity, and the encoding its colours are written in.
void TestLayerView()
{
    // Off unless asked; every key reads back as its view, the menu's indices are the views, past them is off.
    CHECK(Settings{}.layerView == LayerView::eOff && Settings{}.layerViewOpacity == 100u && Settings{}.layerViewHudless);
    CHECK(ParseLayerView(nullptr) == LayerView::eOff && ParseLayerView(L"") == LayerView::eOff
        && ParseLayerView(L"nonsense") == LayerView::eOff);
    CHECK(ParseLayerView(L"DEPTH") == LayerView::eDepth && ParseLayerView(L"vectors") == LayerView::eMotion
        && ParseLayerView(L"all") == LayerView::eGrid);
    for (uint32_t index = 0; index < kLayerViews; ++index) {
        CHECK(ParseLayerView(LayerViewKey(LayerView(index))) == LayerView(index));
        CHECK(LayerViewOf(index) == LayerView(index));
    }
    CHECK(LayerViewOf(kLayerViews) == LayerView::eOff && LayerViewOf(0xFFFFFFFFu) == LayerView::eOff);
    // The shader's panel numbers (compile-time constants: a CHECK would be C4127 under /W4 /WX).
    static_assert(uint32_t(LayerView::eDepth) == 1u && uint32_t(LayerView::eMotion) == 2u && uint32_t(LayerView::eCheck) == 3u
        && uint32_t(LayerView::eGrid) == 4u);
    // Opacity: missing or unreadable is the default, and it stays in its range.
    CHECK(LayerViewOpacity(0) == 100u && LayerViewOpacity(-5) == 100u);
    CHECK(LayerViewOpacity(1) == 10u && LayerViewOpacity(10) == 10u && LayerViewOpacity(55) == 55u);
    CHECK(LayerViewOpacity(100) == 100u && LayerViewOpacity(250) == 100u);
    // The chain's encoding: FP16 is scRGB whatever the colour space, 10-bit is PQ only when the chain was set to HDR10.
    CHECK(ViewEncodingFor(DXGI_FORMAT_R16G16B16A16_FLOAT, false) == ViewEncoding::eScRgb);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R16G16B16A16_FLOAT, true) == ViewEncoding::eScRgb);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R10G10B10A2_UNORM, true) == ViewEncoding::eHdr10);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R10G10B10A2_TYPELESS, true) == ViewEncoding::eHdr10);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R10G10B10A2_UNORM, false) == ViewEncoding::eSdr);
    CHECK(ViewEncodingFor(DXGI_FORMAT_R8G8B8A8_UNORM, true) == ViewEncoding::eSdr);
    CHECK(ViewEncodingFor(DXGI_FORMAT_B8G8R8A8_UNORM, false) == ViewEncoding::eSdr);
    CHECK(Same(ViewEncodingName(ViewEncoding::eSdr), "sdr") && Same(ViewEncodingName(ViewEncoding::eScRgb), "scrgb")
        && Same(ViewEncodingName(ViewEncoding::eHdr10), "hdr10"));
}

void TestPrivateRuntime()
{
    constexpr auto selected = L"C:\\Game\\Mods\\Private";
    constexpr auto exe = L"C:\\Game\\Binaries\\Win64\\Title.exe";
    CHECK(DirectlyIn(L"c:\\game\\Mods\\PRIVATE\\sl.interposer.dll", selected));
    CHECK(!DirectlyIn(L"C:\\Game\\Mods\\Private2\\sl.interposer.dll", selected));
    CHECK(!DirectlyIn(L"C:\\Game\\Mods\\Private\\extra\\sl.interposer.dll", selected));
    CHECK(!DirectlyIn(L"C:\\Game\\Mods\\Private\\", selected));
    CHECK(!DirectlyIn(L"C:\\Game", selected));
    CHECK(!DirectlyIn(nullptr, selected));
    CHECK(PrivateRuntimeFile(L"c:\\game\\mods\\private", selected, exe, L"SL.Interposer.dll"));
    CHECK(PrivateRuntimeFile(selected, selected, exe, L"nvngx_dlssg.dll"));
    CHECK(PrivateRuntimeFile(selected, selected, exe, L"sl.dlss_g.dll"));
    CHECK(!PrivateRuntimeFile(selected, selected, exe, L"libxess.dll"));
    CHECK(!PrivateRuntimeFile(L"C:\\Game\\Mods\\Private2", selected, exe, L"sl.interposer.dll"));
    CHECK(!PrivateRuntimeFile(L"C:\\Game", L"C:\\Game", exe, L"nvngx_dlssg.dll"));
    CHECK(!PrivateRuntimeFile(L"C:\\Game\\Binaries\\Win64", L"C:\\Game\\Binaries\\Win64", exe, L"sl.interposer.dll"));
}

// startnote.1: which failed starts the menu reports as such, instead of asking for the Streamline files.
void TestStartNote()
{
    CHECK(StartNoteFor("", "driver_needs_model_0x20") == StartNote::eDriver);   // AC Valhalla, RTX 4070, 617.14
    CHECK(StartNoteFor("", "driver_needs_model_0x6") == StartNote::eDriver);
    CHECK(StartNoteFor("", "dlssg_unsupported_0x20") == StartNote::eFailed);
    CHECK(StartNoteFor(nullptr, "set_device_0x5") == StartNote::eFailed);
    CHECK(StartNoteFor("game_streamline", "dlssg_unsupported_0x4") == StartNote::eFailed);
    CHECK(StartNoteFor("", "") == StartNote::eNone);   // not tried
    CHECK(StartNoteFor("", nullptr) == StartNote::eNone);
    CHECK(StartNoteFor("missing_sl.common.dll", "") == StartNote::eNone);
    CHECK(StartNoteFor("missing_nvngx_dlssg.dll", "missing_nvngx_dlssg.dll") == StartNote::eNone);
}

// optiinput.1: OptiScaler's FG input. The gate's refusals in order, the seat's name, and generation after
// kOptiFramesBeforeOn presents in a row with inputs, off for any present without them.
void TestOptiScaler()
{
    CHECK(Same(OptiScalerRefusal(false, false, false), "optiscaler"));
    CHECK(Same(OptiScalerRefusal(false, true, true), "optiscaler"));
    CHECK(Same(OptiScalerRefusal(true, false, true), "optiscaler_no_fg_input"));
    CHECK(PlainOptiPresentation(L"NoFG", L"NoFG"));
    CHECK(PlainOptiPresentation(L"", L"auto"));
    CHECK(!PlainOptiPresentation(L"Plugin", L"NoFG"));
    CHECK(!PlainOptiPresentation(L"DLSSG", L"NoFG"));
    CHECK(!PlainOptiPresentation(L"NoFG", L"XeFG"));
    CHECK(!PlainOptiPresentation(nullptr, L"auto"));
    const auto stock = ChooseOptiRoute(true, true, false, false, true, true, true);
    CHECK(stock.independent && !*stock.refusal);
    const auto paired = ChooseOptiRoute(true, true, true, true, true, false, false);
    CHECK(!paired.independent && !*paired.refusal);
    CHECK(ChooseOptiRoute(true, true, true, false, true, true, true).independent);
    CHECK(Same(ChooseOptiRoute(true, true, false, false, false, true, true).refusal, "optiscaler_no_fg_input"));
    CHECK(Same(ChooseOptiRoute(true, true, false, false, true, false, true).refusal, "optiscaler_fg_conflict"));
    CHECK(Same(ChooseOptiRoute(true, true, false, false, true, true, false).refusal, "optiscaler_ngx_unavailable"));
    CHECK(Same(ChooseOptiRoute(true, false, false, false, true, true, true).refusal, "optiscaler"));
    CHECK(Same(ChooseOptiRoute(false, true, false, false, true, true, true).refusal, "optiscaler"));
    CHECK(Same(OptiScalerRefusal(true, true, false), "optiscaler_input_not_selected"));
    CHECK(Same(OptiScalerRefusal(true, true, true), ""));
    CHECK(PendingOptiRegistration(OptiScalerRefusal(false, false, false)));
    CHECK(PendingOptiRegistration(OptiScalerRefusal(true, false, true)));
    CHECK(!PendingOptiRegistration(OptiScalerRefusal(true, true, false)));
    CHECK(!PendingOptiRegistration(OptiScalerRefusal(true, true, true)));
    for (const char* refusal : {"anti_cheat", "census", "switched_off", "game_inputs_loaded", "game_inputs_on_disk", "exception"})
        CHECK(!PendingOptiRegistration(refusal));
    CHECK(Same(SeatName(Seat::eOptiScaler), "optiscaler"));
    // ChooseSeat never picks it: OptiScaler's route is decided by the gate, not by the generators.
    for (bool dlssg : {false, true})
        for (bool xemfg : {false, true}) {
            SeatInputs in;
            in.dlssgReady = dlssg;
            in.xemfgReady = xemfg;
            CHECK(ChooseSeat(in).seat != Seat::eOptiScaler);
        }

    OptiGenerate generate;
    for (uint32_t i = 1; i < kOptiFramesBeforeOn; ++i) CHECK(!generate.Update(true));
    CHECK(generate.Update(true));
    CHECK(generate.Update(true));
    CHECK(!generate.Update(false));
    // After a present without inputs the count starts again.
    for (uint32_t i = 1; i < kOptiFramesBeforeOn; ++i) CHECK(!generate.Update(true));
    CHECK(generate.Update(true));
}

void TestGeneratorDepth()
{
    constexpr GeneratorDepth::Layout grid{1920, 1080, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM, false};
    // The provider keys its context on output shape, format and inversion. Keep the
    // first two fixed, as in SWORN and WARRIORS, and count changes in the third.
    for (bool inverted : {false, true}) {
        GeneratorDepth stream;
        const DepthDirection real{true, inverted}, opposite{true, !inverted};
        uint64_t frame = 0;
        const auto next = [&](bool depth, DepthDirection direction) {
            return stream.Update(++frame, grid, false, depth, direction);
        };
        CHECK(!next(true, real).hold);
        unsigned changes = 0;
        bool last = inverted;
        for (unsigned i = 0; i < 600; ++i) {
            const bool hasDepth = (i & 1) != 0;
            // Junk metadata on the retained allocation may never vote.
            const auto step = next(hasDepth, hasDepth ? real : opposite);
            CHECK(step.bridge && !step.hold && !step.reset);
            CHECK(step.blank.known != hasDepth);
            const bool direction = hasDepth ? real.reversed : step.blank.reversed;
            if (direction != last) ++changes;
            last = direction;
        }
        CHECK(changes == 0);
        CHECK(next(true, opposite).hold);
        CHECK(!next(true, real).hold);
        CHECK(next(true, {}).hold);
        CHECK(next(true, opposite).hold);
        CHECK(next(false, {}).blank.reversed == inverted);
        CHECK(next(true, opposite).hold);  // the gap broke confirmation
        const auto switched = next(true, opposite);
        CHECK(!switched.hold && switched.reset);
        CHECK(!next(true, opposite).reset);
        for (unsigned i = 0; i < GeneratorDepth::kShortGap + 4; ++i) {
            const auto gap = next(false, real);
            CHECK(!gap.hold && gap.blank.known && gap.blank.reversed == opposite.reversed);
            CHECK(gap.bridge == (i < GeneratorDepth::kShortGap));
            CHECK(gap.reset == (i == GeneratorDepth::kShortGap));
        }
        CHECK(!next(true, opposite).bridge);
        CHECK(!stream.Update(++frame, grid, true, false, {}).blank.known);
        CHECK(!next(true, real).hold);
        auto resized = grid;
        resized.width /= 2;
        CHECK(!stream.Update(++frame, resized, false, false, {}).blank.known);
        CHECK(!next(true, real).hold);
        frame += 2;
        CHECK(!next(false, {}).blank.known);
        CHECK(!next(true, real).hold);
        auto changed = grid;
        changed.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        CHECK(!stream.Update(++frame, changed, false, false, {}).blank.known);
        stream = {};
        CHECK(!next(false, real).blank.known);
    }
    std::printf("FG depth: 600 alternating frames per convention, no inversion changes, switches and resets checked\n");
}

// depthmiss.1: SWORN's menu, whose depth is missed on every fifth frame, with DLSS's gate and a camera whose fits come back
// two frames after they were made, as in its log (of five frames two not running, two without a fit, one with it).
void TestCameraThroughMiss()
{
    constexpr GeneratorDepth::Layout grid{1920, 1080, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM, false};
    constexpr DepthDirection stored{true, true};
    constexpr uint32_t picture = 0x40u | (uint32_t(MotionSource::ePicture) << 1), vectors = 0x40u | (uint32_t(MotionSource::eVelocity) << 1);
    struct Counts { uint32_t evaluated = 0, resets = 0, asked = 0; };
    const auto play = [&](bool rule, uint32_t every, uint32_t gap) {
        Counts counts;
        GeneratorDepth stream;
        DlssGate gate;
        uint32_t last = 0;
        uint64_t firstFit = 0;       // the oldest fit since the camera last started over
        bool history = false, before = false;
        for (uint64_t frame = 1; frame <= 520; ++frame) {
            const bool depth = frame <= 20 || !every || (frame - 21) % every >= gap;
            const auto step = stream.Update(frame, grid, false, depth, stored);
            const uint32_t now = picture | (depth ? 1u : 0u);
            const bool through = CameraThroughMiss(step, last, now, false, false);
            if (through && frame > 20) ++counts.asked;
            const bool missed = rule && through && !depth;
            if (before && !depth) firstFit = 0;
            before = missed;
            if (!(rule && through) && last && last != now) { history = false; firstFit = 0; }
            last = now;
            const bool solved = history && !missed;
            history = true;
            if (solved && !firstFit) firstFit = frame;
            DlssInputs in = GoodDlss();
            in.depth = depth;
            in.motion = solved && firstFit && frame >= firstFit + 2;
            const DlssStep answer = gate.Update(in);
            if (frame > 20) {
                counts.evaluated += answer.evaluate;
                counts.resets += answer.reset;
            }
        }
        return counts;
    };
    const Counts was = play(false, 5, 1), is = play(true, 5, 1);
    CHECK(was.evaluated == 100u);
    CHECK(is.evaluated == 400u && !is.resets);
    // Two misses in a row, and depth on every frame: DLSS's frames are the same with the rule and without it.
    CHECK(play(true, 10, 2).evaluated == play(false, 10, 2).evaluated && play(true, 10, 2).resets == play(false, 10, 2).resets);
    const Counts steady = play(true, 0, 0);
    CHECK(steady.evaluated == 500u && !steady.resets && !steady.asked);

    // What it takes, one by one: on the missed frame and on the one after it.
    const auto after = [&](uint32_t gap, bool cut, bool target, uint32_t from, uint32_t to, const GeneratorDepth::Layout& layout) {
        GeneratorDepth stream;
        uint64_t frame = 0;
        for (uint32_t i = 0; i < 4; ++i) stream.Update(++frame, grid, false, true, stored);
        for (uint32_t i = 1; i <= gap; ++i) {
            const auto step = stream.Update(++frame, grid, false, false, {});
            CHECK(step.missed == i);
            CHECK(CameraThroughMiss(step, i == 1 ? picture | 1u : picture, picture, false, false) == (i == 1));
        }
        const auto step = stream.Update(++frame, layout, cut, true, stored);
        return CameraThroughMiss(step, from, to, cut, target);
    };
    auto resized = grid;
    resized.width /= 2;
    CHECK(after(1, false, false, picture, picture | 1u, grid));
    CHECK(!after(2, false, false, picture, picture | 1u, grid));
    CHECK(!after(1, true, false, picture, picture | 1u, grid));       // a cut
    CHECK(!after(1, false, true, picture, picture | 1u, grid));       // another depth target
    CHECK(!after(1, false, false, picture, picture | 1u, resized));   // another size
    CHECK(!after(1, false, false, vectors, vectors | 1u, grid));      // the game's own vectors
    CHECK(!after(1, false, false, vectors, picture | 1u, grid));
    CHECK(!after(1, false, false, picture | 0x80u, picture | 1u, grid));
    CHECK(!after(1, false, false, 0u, picture | 1u, grid));
    GeneratorDepth unread;
    CHECK(!CameraThroughMiss(unread.Update(1, grid, false, false, {}), picture | 1u, picture, false, false));

    // A depth that goes away for one frame at a time is none of DepthSteady's (it counts gaps DLSS cannot ride through).
    DepthSteady calm;
    for (uint32_t frame = 0; frame < 600; ++frame) CHECK(calm.Update(frame % 5 != 0) == (frame % 5 != 0));
    CHECK(!calm.held);
    std::printf("one missed depth frame in five: DLSS on %u of 500 frames, %u before\n", is.evaluated, was.evaluated);
}

// Row-major 4 x 4 product, for row vectors.
void Multiply(const float a[16], const float b[16], double out[16])
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) sum += double(a[r * 4 + k]) * double(b[k * 4 + c]);
            out[r * 4 + c] = sum;
        }
}

bool NearIdentity(const double m[16], double tolerance)
{
    for (int i = 0; i < 16; ++i)
        if (std::fabs(m[i] - ((i % 5 == 0) ? 1.0 : 0.0)) > tolerance) return false;
    return true;
}

// The camera both routes send (camera_matrix.h): the composer's fit as a row-major ClipToPrevClip and its inverse, the
// mirror for screen copies, a fit with no inverse refused, and the synthetic projection with its inverse.
void TestCameraMatrix()
{
    namespace camera = scene_feed::camera_matrix;
    // x' = (1.01 x + 0.002 y + 0.01) / w, y' = (-0.003 x + 0.99 y - 0.02) / w, w = 0.0005 x - 0.0004 y + 1.
    const float fit[11] = {1.01f, 0.002f, 0.0f, 0.01f, -0.003f, 0.99f, 0.0f, -0.02f, 0.0005f, -0.0004f, 0.0f};
    float to[16]{}, from[16]{};
    CHECK(camera::FittedCamera(fit, true, false, to, from));
    // Transposed: row r of the stored matrix is column r of the fit's (column vectors) matrix; z' = d.
    CHECK(Close(to[0], 1.01) && Close(to[4], 0.002) && Close(to[12], 0.01));
    CHECK(Close(to[1], -0.003) && Close(to[5], 0.99) && Close(to[13], -0.02));
    CHECK(Close(to[3], 0.0005, 1e-6) && Close(to[7], -0.0004, 1e-6) && Close(to[15], 1.0));
    CHECK(Close(to[10], 1.0) && Close(to[2], 0.0) && Close(to[14], 0.0));
    double product[16]{};
    Multiply(to, from, product);
    CHECK(NearIdentity(product, 1e-5));
    // A point moved the way the fit says, as a row vector: (x y d 1) * M, then divided by w.
    {
        const double x = 0.25, y = -0.5, d = 0.7;
        const double px = x * to[0] + y * to[4] + d * to[8] + to[12];
        const double py = x * to[1] + y * to[5] + d * to[9] + to[13];
        const double pw = x * to[3] + y * to[7] + d * to[11] + to[15];
        const double w = 0.0005 * x - 0.0004 * y + 1.0;
        CHECK(Close(px / pw, (1.01 * x + 0.002 * y + 0.01) / w, 1e-6));
        CHECK(Close(py / pw, (-0.003 * x + 0.99 * y - 0.02) / w, 1e-6));
    }
    // Screen copies: S M S with S = diag(1, -1, 1, 1), so the entries with exactly one index 1 change sign.
    float screen[16]{}, screenFrom[16]{};
    CHECK(camera::FittedCamera(fit, true, true, screen, screenFrom));
    bool mirrored = true;
    for (int r = 0; r < 4; ++r)
        for (int k = 0; k < 4; ++k)
            mirrored = mirrored && Close(screen[r * 4 + k], ((r == 1) != (k == 1) ? -1.0 : 1.0) * to[r * 4 + k], 1e-7);
    CHECK(mirrored);
    Multiply(screen, screenFrom, product);
    CHECK(NearIdentity(product, 1e-5));
    // No inverse: nothing is written as a camera motion.
    const float flat[11]{};
    CHECK(!camera::FittedCamera(flat, true, false, to, from) && !camera::FittedCamera(flat, false, false, to, from));

    // skyrim.4: a camera that walks and turns between two frames, with either end of the depth far away (Skyrim's planes, and a
    // reversed one's): what the matrix says of a point is where it was and how deep, near by and far off.
    for (const bool inverted : {false, true})
        for (const double walk : {0.2, -0.27, 0.0})
            for (const double turn : {0.0, 0.03}) {
                const double nearPlane = inverted ? 0.1 : 15.0, farPlane = inverted ? 1e7 : 353840.0;
                const double a = inverted ? nearPlane / (nearPlane - farPlane) : farPlane / (farPlane - nearPlane);
                const double b = inverted ? -farPlane * a : -nearPlane * a;
                const double lens[16] = {1.19, 0.0, 0.0, 0.0, 0.0, 2.12, 0.0, 0.0, 0.0, 0.0, a, b, 0.0, 0.0, 1.0, 0.0};
                const double step[16] = {std::cos(turn), 0.0, std::sin(turn), 0.1 * walk * nearPlane, 0.0, 1.0, 0.0, 0.0,
                    -std::sin(turn), 0.0, std::cos(turn), walk * nearPlane, 0.0, 0.0, 0.0, 1.0};
                double inverse[16], half[16], whole[16];
                CHECK(Invert4(lens, inverse));
                Multiply4(step, inverse, half);
                Multiply4(lens, half, whole);
                float seen[11]{};
                constexpr int places[11] = {0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14};
                for (int k = 0; k < 11; ++k) seen[k] = float(whole[places[k]] / whole[15]);
                CHECK(camera::FittedCamera(seen, inverted, false, to, from));
                Multiply(to, from, product);
                CHECK(NearIdentity(product, 1e-4));
                for (const double away : {6.0, 20.0, 70.0, 2000.0}) {
                    const double point[4] = {0.4, -0.3, a + b / (away * nearPlane), 1.0};
                    double before[4]{}, told[4]{};
                    for (int k = 0; k < 4; ++k)
                        for (int r = 0; r < 4; ++r) {
                            before[k] += whole[k * 4 + r] * point[r];
                            told[k] += double(to[r * 4 + k]) * point[r];
                        }
                    for (int k = 0; k < 3; ++k) CHECK(Close(told[k] / told[3], before[k] / before[3], 2e-4));
                }
            }

    for (bool inverted : {false, true}) {
        for (float fov : {camera::kVerticalFov, 1.2f, 0.0f}) {
            // 0: out of range, the stand-in, as xemfg_standalone::Projection takes a camera it does not know
            float viewToClip[16]{}, clipToView[16]{}, reference[16]{};
            CHECK(camera::Projection(16.0f / 9.0f, fov, inverted, viewToClip, clipToView));
            if (fov > 0.0f) xemfg_standalone::Projection(16.0f / 9.0f, camera::kNear, camera::kFar, fov, inverted, reference);
            else xemfg_standalone::Projection(16.0f / 9.0f, 0.0f, 0.0f, 0.0f, inverted, reference);
            bool same = true;
            for (int i = 0; i < 16; ++i) same = same && viewToClip[i] == reference[i];
            CHECK(same);
            CHECK(viewToClip[11] == 1.0f);   // left handed: w = +z
            CHECK(Close(viewToClip[5], 1.0 / std::tan(0.5 * double(fov > 0.0f ? fov : camera::kVerticalFov)), 1e-5));
            Multiply(viewToClip, clipToView, product);
            CHECK(NearIdentity(product, 1e-4));
        }
    }
}

// motionkeep.1: the audit of a velocity texture goes on when only the render layout around it changes.
void TestLayoutMemory()
{
    const uint64_t one = ReadingSignature(2, 0xb0ea66676b4ab0baull, DXGI_FORMAT_R32G8X24_TYPELESS, true, false);
    const uint64_t two = ReadingSignature(2, 0xda4f3b7db0f26921ull, DXGI_FORMAT_R32G8X24_TYPELESS, true, false);
    const uint64_t route = ReadingSignature(1, 0xb0ea66676b4ab0baull, DXGI_FORMAT_R32G8X24_TYPELESS, true, false);
    CHECK(one != two && LayoutMemory::Follows(true, one, two) && LayoutMemory::Follows(true, two, one));
    CHECK(!LayoutMemory::Follows(false, one, two));      // another texture
    CHECK(!LayoutMemory::Follows(true, one, route));     // another route
    CHECK(!LayoutMemory::Follows(true, 0, one) && !LayoutMemory::Follows(true, one, 0));

    LayoutMemory memory;
    memory.Restart(one);
    CHECK(memory.Has(one) && !memory.Has(two) && !memory.Has(0) && !memory.Recheck(0));
    // The other layout is new once: compared closely for a while, then the two may take turns.
    CHECK(memory.Follow(two, 1000) && memory.Recheck(1000) && memory.Recheck(1119) && !memory.Recheck(1120));
    for (uint64_t frame = 1200; frame < 1260; ++frame)
        CHECK(!memory.Follow(frame & 1 ? one : two, frame) && !memory.Recheck(frame));
    CHECK(!memory.Follow(0, 1300));
    memory.Restart(two);
    CHECK(!memory.Has(one) && memory.Has(two));
    memory.Again(2000);   // choicehold.1
    CHECK(memory.Recheck(2119) && !memory.Recheck(2120) && !memory.Follow(two, 2130));

    // sizecarry.1: Titanfall 2 from Quality to DLAA and back. The first frame at the other size has no pass identified,
    // the next one has the pass the texture is known from.
    const uint64_t unseen = ReadingSignature(2, 0, DXGI_FORMAT_R32G8X24_TYPELESS, true, false);
    CHECK(LayoutMemory::PassKnown(one) && !LayoutMemory::PassKnown(unseen) && !LayoutMemory::PassKnown(0) && unseen != one);
    LayoutMemory sizes;
    sizes.Restart(one);
    for (uint64_t frame = 3000; frame < 6000; frame += 1000) {
        CHECK(sizes.Carries(one, unseen));
        sizes.Carry(one, unseen, frame);
        CHECK(sizes.Recheck(frame) && sizes.Recheck(frame + 119) && !sizes.Recheck(frame + 120));
        CHECK(LayoutMemory::Follows(true, unseen, one) && !sizes.Follow(one, frame + 1));
    }
    // The size changes again before the pass is identified.
    CHECK(sizes.Carries(unseen, one) && sizes.Carries(unseen, unseen));
    // In the pass it was in, or in another it was seen in, the proof goes along without the closer look.
    sizes.Carry(one, one, 7000);
    CHECK(sizes.Carries(one, one) && !sizes.Recheck(7000));
    CHECK(!sizes.Carries(one, two));                // a pass that is known, and new to the texture, proves itself
    CHECK(sizes.Follow(two, 8000) && sizes.Carries(one, two) && sizes.Carries(two, one));
    sizes.Carry(one, two, 9000);
    CHECK(!sizes.Recheck(9000));
    // Another route proves itself, identified or not, and so does a texture without a layout before.
    CHECK(!sizes.Carries(one, route) && !sizes.Carries(one, ReadingSignature(1, 0, DXGI_FORMAT_R32G8X24_TYPELESS, true, false)));
    CHECK(!sizes.Carries(0, one) && !sizes.Carries(one, 0));

    // Near places are the world once the game's camera was used for long enough; one that is distrusted within a round
    // of votes never gets there, one distrusted once in a long run does.
    CHECK(!WorldNear(0, 0) && !WorldNear(59, 0) && WorldNear(60, 0));
    CHECK(!WorldNear(60, 1) && !WorldNear(240, 4) && WorldNear(700, 1));
}

// choicehold.1: a velocity texture that comes back as it went takes its proof up again, and one that changed does not.
void TestProofMemory()
{
    Hypothesis set[kMaxHypotheses]{};
    const uint32_t count = BuildHypotheses(DXGI_FORMAT_R16G16_UNORM, set);
    const uint64_t one = ReadingSignature(2, 0xb0ea66676b4ab0baull, DXGI_FORMAT_R32G8X24_TYPELESS, true, false);
    const uint64_t two = ReadingSignature(2, 0xda4f3b7db0f26921ull, DXGI_FORMAT_R32G8X24_TYPELESS, true, false);
    const uint64_t route = ReadingSignature(1, 0xb0ea66676b4ab0baull, DXGI_FORMAT_R32G8X24_TYPELESS, true, false);
    Audit audit, out;
    audit.Start(count, set);
    for (uint32_t pair = 0; pair < kMinAuditPairs; ++pair) audit.Add(Pair(4000, 10.0, 2, 0.4));
    CHECK(audit.State() == AuditState::eProven && audit.Best() == 2u && audit.FlipKnown());

    const ProofMemory::Texture vectors{7, 1920, 1080, DXGI_FORMAT_R16G16_UNORM, one, Bias::eNone};
    ProofMemory memory;
    CHECK(!memory.Take(vectors, out));
    // Back, in another render layout of the same route: once, as it was.
    ProofMemory::Texture changed = vectors;
    changed.layout = two;
    memory.Keep(vectors, audit);
    CHECK(memory.Take(changed, out) && out.State() == AuditState::eProven && out.Best() == 2u && out.FlipKnown());
    CHECK(!memory.Take(changed, out));
    // What it held is something else now: dropped within the watch's windows.
    for (uint32_t pair = 0; pair < kLostWindows * kWatchWindowPairs; ++pair) out.Add(Pair(4000, 10.0, 2, 1.2));
    CHECK(out.State() == AuditState::eLearning);

    // Another size, format, set of readings or route: not the same any more, and what was kept goes.
    ProofMemory::Texture others[4]{vectors, vectors, vectors, vectors};
    others[0].width = 1280;
    others[1].format = DXGI_FORMAT_R8G8_UNORM;
    others[2].own = Bias::eDunia;
    others[3].layout = route;
    for (const ProofMemory::Texture& other : others)
    {
        memory.Keep(vectors, audit);
        CHECK(!memory.Take(other, out) && !memory.Take(vectors, out));
    }
    // Another texture's return leaves it alone.
    changed = vectors;
    changed.key = 8;
    memory.Keep(vectors, audit);
    CHECK(!memory.Take(changed, out) && memory.Take(vectors, out));
    // Nothing is kept without a proof, or of no texture.
    Audit learning;
    learning.Start(count, set);
    memory.Keep(vectors, learning);
    memory.Keep(ProofMemory::Texture{}, audit);
    CHECK(!memory.Take(vectors, out) && !memory.Take(ProofMemory::Texture{}, out));
    // The four that went last.
    for (uint64_t key = 1; key <= 5; ++key)
    {
        changed.key = key;
        memory.Keep(changed, audit);
    }
    for (uint64_t key = 1; key <= 5; ++key)
    {
        changed.key = key;
        CHECK(memory.Take(changed, out) == (key > 1));
    }
}

// slowspells.1: the buffers the camera is in are learnt, copied alone, and learnt again when it leaves them.
void TestCameraOwners()
{
    CameraOwners owners;
    // Two buffers in turn, frames without a camera between them: they count for nothing while it learns.
    uint32_t frames = 0;
    for (uint32_t frame = 0; !owners.Alone() && frame < 1000; ++frame) {
        if (frame % 5 == 4) CHECK(!owners.Frame(0));
        else CHECK(owners.Frame(frame % 2 ? 0x1000 : 0x2000) == (++frames == CameraOwners::kLearnFrames));
    }
    CHECK(frames == CameraOwners::kLearnFrames && owners.Alone() && owners.Count() == 2);
    CHECK(owners.Has(0x1000) && owners.Has(0x2000) && !owners.Has(0x3000) && !owners.Has(0));
    CHECK(owners.Owner(0) && owners.Owner(1) && !owners.Owner(2));
    for (uint32_t frame = 0; frame < 5000; ++frame) CHECK(!owners.Frame(0x1000));
    // One frame that drew the scene without it: every buffer again, and learnt afresh.
    CHECK(owners.Frame(0) && !owners.Alone() && !owners.Count() && !owners.Has(0x1000));
    for (uint32_t frame = 1; frame < CameraOwners::kLearnFrames; ++frame) CHECK(!owners.Frame(0x3000));
    CHECK(owners.Frame(0x3000) && owners.Alone() && owners.Count() == 1 && owners.Has(0x3000));

    // A camera that leaves its buffer soon every time is given up on; one that stays in between is not.
    const auto learn = [](CameraOwners& of, uintptr_t buffer, uint32_t held) {
        for (uint32_t frame = 0; frame < CameraOwners::kLearnFrames; ++frame) of.Frame(buffer);
        const bool alone = of.Alone();
        for (uint32_t frame = 0; alone && frame < held; ++frame) of.Frame(buffer);
        if (alone) of.Frame(0);
        return alone;
    };
    CameraOwners restless, settled;
    for (uint32_t round = 0; round < CameraOwners::kTries; ++round) CHECK(learn(restless, 0x1000 * (round + 1), 10));
    CHECK(!learn(restless, 0x9000, 10) && !restless.Alone());
    for (uint32_t round = 0; round < 40; ++round) CHECK(learn(settled, 0x1000 * (round + 1), CameraOwners::kSteady));

    // A new buffer every frame never leaves a few.
    CameraOwners pool;
    for (uint32_t frame = 0; frame < 5000; ++frame) CHECK(!pool.Frame(0x1000 + 0x100 * frame) && !pool.Alone());

    // Every buffer has its turn once in eight frames, and no frame has nearly all of a thousand of them.
    uint32_t most = 0;
    for (uint64_t frame = 100; frame < 100 + kCameraTurns; ++frame) {
        uint32_t share = 0;
        for (uintptr_t buffer = 0; buffer < 1000; ++buffer) share += CameraTurn(0x1F4A2C3D000 + buffer * 0x90, frame) ? 1u : 0u;
        most = (std::max)(most, share);
    }
    CHECK(most < 250);
    for (uintptr_t buffer = 0; buffer < 1000; ++buffer) {
        uint32_t turns = 0;
        for (uint64_t frame = 7; frame < 7 + kCameraTurns; ++frame) turns += CameraTurn(0x1F4A2C3D000 + buffer * 0x90, frame) ? 1u : 0u;
        CHECK(turns == 1);
    }

    FrameSpans spans;
    for (int frame = 0; frame < 9; ++frame) spans.Add(20.0, 2.0);
    spans.Add(80.0, 30.0);
    spans.Add(60.0, 50.0);
    spans.Add(5000.0, 4000.0);   // a loading screen
    spans.Add(-1.0, 0.0);
    CHECK(spans.frames == 11 && spans.slow == 2 && spans.slowest == 80.0 && spans.slowestOwn == 30.0);
    CHECK(std::fabs(spans.total - 320.0) < 1e-9 && std::fabs(spans.own - 98.0) < 1e-9);
}

// feeddynamic.1: a game of made-up costs: what a frame takes on the card whatever its size, what all of its pixels take, and
// what the processor takes. A new size is there two frames later, and the driver tells the card's load every 0.2 s.
struct PlayedGame
{
    scene_feed::dynamic_size::Size size;
    scene_feed::dynamic_size::Route route = scene_feed::dynamic_size::Route::eSteps;
    double now = 100.0, readAt = 100.0, busyMs = 0.0, spanMs = 0.0, ms = 0.0;
    uint32_t shown = 0, coming = 0, moves = 0;
    bool refusesDeep = false;

    void Play(double seconds, double fixed, double pixels, double processor = 5.0, bool upscaled = true)
    {
        for (const double until = now + seconds; now < until;) {
            const uint32_t before = size.Percent();
            scene_feed::dynamic_size::Size::Seen seen;
            seen.ms = ms;
            seen.now = now;
            seen.follows = shown && shown == before;
            seen.refused = refusesDeep && shown == 33;
            seen.upscaled = upscaled && !seen.refused;
            if (size.Frame(route, seen) && before) ++moves;
            shown = coming ? coming : size.Percent();
            coming = size.Percent();
            const double part = scene_feed::dynamic_size::Scale(shown ? shown : 100);
            const double card = fixed + pixels * part * part;
            ms = (std::max)(card, processor);
            now += ms / 1000.0;
            busyMs += card;
            spanMs += ms;
            if (now - readAt >= 0.2) {
                size.Reading(busyMs / spanMs, now);
                busyMs = spanMs = 0.0;
                readAt = now;
            }
        }
    }
};

// skyrim.3: Skyrim's constants of a frame (720 bytes): the view, the projection, their product, the same without the jitter, the frame
// before's, and the inverses, each a row after a row; then places and sizes. The camera stands at the origin, the world is moved.
std::vector<float> SkyrimFrame(double yaw, double pitch, double jitterX, double jitterY, double nearPlane)
{
    constexpr double wide = 3840.0, high = 2160.0, farPlane = 353840.0;
    const double up = 1.0 / std::tan(50.53 * 3.14159265358979323846 / 360.0), across = up * high / wide;
    const double view[16] = {std::cos(yaw), -std::sin(yaw), 0.0, 0.0,
        -std::sin(yaw) * std::sin(pitch), -std::cos(yaw) * std::sin(pitch), std::cos(pitch), 0.0,
        std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), std::sin(pitch), 0.0, 0.0, 0.0, 0.0, 1.0};
    const double still[16] = {across, 0.0, 0.0, 0.0, 0.0, up, 0.0, 0.0, 0.0, 0.0, farPlane / (farPlane - nearPlane),
        -nearPlane * farPlane / (farPlane - nearPlane), 0.0, 0.0, 1.0, 0.0};
    double moved[16], product[16], plain[16], inverses[5][16];
    std::memcpy(moved, still, sizeof(moved));
    moved[2] = 2.0 * jitterX / wide;
    moved[6] = 2.0 * jitterY / high;
    Multiply4(moved, view, product);
    Multiply4(still, view, plain);
    CHECK(Invert4(still, inverses[0]) && Invert4(view, inverses[1]) && Invert4(product, inverses[2]) && Invert4(moved, inverses[3]));
    const double* const matrices[10] = {view, moved, product, plain, plain, still, inverses[0], inverses[1], inverses[2], inverses[3]};
    std::vector<float> values(180, 1.0f);
    for (size_t which = 0; which < 10; ++which)
        for (size_t k = 0; k < 16; ++k) values[which * 16 + k] = float(matrices[which][k]);
    return values;
}

void TestSkyrimCamera()
{
    const double looks[4][2] = {{0.7, -0.1}, {0.0, 0.0}, {-2.2, 0.35}, {0.70001, -0.1}};
    for (const auto& look : looks)
        for (const double jitter : {0.0, 0.375})
            for (const double nearPlane : {15.0, 5.0})
            {
                const std::vector<float> values = SkyrimFrame(look[0], look[1], jitter, -0.5 * jitter, nearPlane);
                SceneCamera found[4];
                const uint32_t count = FindSceneCameras(values.data(), uint32_t(values.size()), 3840, 2160, found, 4);
                // The product of the frame, its twin without the jitter and the frame before's; then the view with the projection
                // behind it, which is the first again. Each turns and does not move.
                CHECK(count == 4 && found[0].offset == 32 && found[1].offset == 48 && found[2].offset == 64 && found[3].offset == 0);
                CHECK(found[0].form == CameraForm::eProduct && found[3].form == CameraForm::eViewProjection
                    && SameSceneCamera(found[0], found[3]));
                for (uint32_t which = 0; which < count; ++which)
                    CHECK(!found[which].columns && found[which].turnOnly && Close(CameraFovDegrees(found[which]), 50.53, 1e-3));
                CHECK(Close(found[0].jitterX, jitter, 2e-3) && Close(found[0].jitterY, 0.5 * jitter, 2e-3));
                // Across the view and the projection there is no camera, jitter or none.
                CHECK(!SceneCameraAt(values.data(), uint32_t(values.size()), 12, true, 3840, 2160).found);
            }
    // A camera on an axis that does move is still one: a hall seen along it, three units up.
    double projection[16] = {1.0, 0.0, 0.0, 0.0, 0.0, 16.0 / 9.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.1, 0.0, 0.0, 1.0, 0.0};
    const double hall[16] = {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, -3.0, 0.0, 0.0, 1.0, 10.0, 0.0, 0.0, 0.0, 1.0};
    double seen[16];
    Multiply4(projection, hall, seen);
    CHECK(SceneCameraOf(seen, 1920, 1080).found);
}

// creationplace.1: the same block with the eye's places, as Skyrim (180 floats) and Fallout 4 (188) lay it out.
struct CreationView { double yaw, pitch, place[3], jitter; };
std::vector<float> CreationFrame(const scene_feed::creation_policy::PlaceLayout& layout, const CreationView& before, const CreationView& now)
{
    const std::vector<float> of = SkyrimFrame(now.yaw, now.pitch, now.jitter, -0.5 * now.jitter, 15.0);
    const std::vector<float> was = SkyrimFrame(before.yaw, before.pitch, 0.0, 0.0, 15.0);
    std::vector<float> values(layout.floats, 1.0f);
    std::copy(of.begin(), of.begin() + 48, values.begin());                                   // view, projection, product
    std::copy(of.begin() + 48, of.begin() + 64, values.begin() + layout.plain);
    std::copy(was.begin() + 48, was.begin() + 64, values.begin() + (layout.floats == 180 ? 64 : 148));
    for (int k = 0; k < 3; ++k) values[layout.place + k] = float(now.place[k]);
    for (int k = 0; k < 3; ++k) values[layout.before + k] = float(before.place[k]);
    return values;
}

void TestCreationPlace()
{
    using namespace scene_feed::creation_policy;
    // Places as far out as Skyrim's and the Commonwealth's edges, in the engine's units.
    const CreationView views[3] = {{0.70, -0.10, {120000.5, -84000.25, 3500.0}, 0.375}, {0.73, -0.12, {120018.0, -83990.75, 3502.5}, -0.25},
        {0.73, -0.12, {120031.5, -83975.0, 3502.5}, 0.0}};
    for (const PlaceLayout& layout : kPlaceLayouts)
    {
        SceneCamera cameras[3];
        Eye eyes[3];
        for (int which = 0; which < 3; ++which)
        {
            const std::vector<float> values = CreationFrame(layout, views[which ? which - 1 : 0], views[which]);
            CHECK(values.size() == layout.floats);
            SceneCamera found[4];
            CHECK(FindSceneCameras(values.data(), layout.floats, 3840, 2160, found, 4) >= 2 && found[0].offset == 32 && found[0].turnOnly);
            cameras[which] = found[0];
            CHECK(PlaceCamera(values.data(), layout.floats, 3840, 2160, cameras[which], eyes[which]) && !cameras[which].turnOnly);
            for (int k = 0; k < 3; ++k) CHECK(eyes[which].now[k] == float(views[which].place[k]));
            // The frame before's, which has the same shape, is not the frame's: only the product drawn with gets the place.
            SceneCamera other = found[1];
            CHECK(other.offset != 32 && !PlaceCamera(values.data(), layout.floats, 3840, 2160, other, eyes[which]) && other.turnOnly);
        }
        // Points around the eye, from two metres to three hundred: where they were on the screen a frame ago, worked out from
        // the views and places themselves, is where the two cameras say. The third frame only walks, and does not turn.
        for (int which = 1; which < 3; ++which)
        {
            float camera[11]{};
            CHECK(CameraClipToPrevClip(cameras[which - 1], cameras[which], camera));
            const auto screen = [](const CreationView& view, const double (&point)[3], double out[4]) {
                const std::vector<float> block = SkyrimFrame(view.yaw, view.pitch, 0.0, 0.0, 15.0);
                for (int row = 0; row < 4; ++row) {
                    out[row] = double(block[48 + row * 4 + 3]);
                    for (int k = 0; k < 3; ++k) out[row] += double(block[48 + row * 4 + k]) * (point[k] - view.place[k]);
                }
            };
            for (int index = 0; index < 60; ++index)
            {
                const double ahead = 140.0 * std::pow(150.0, index / 59.0), aside = ahead * (index % 7 - 3) * 0.15, above = ahead * (index % 5 - 2) * 0.1;
                const double yaw = views[which].yaw;
                const double point[3] = {views[which].place[0] + std::sin(yaw) * ahead + std::cos(yaw) * aside,
                    views[which].place[1] + std::cos(yaw) * ahead - std::sin(yaw) * aside, views[which].place[2] + above};
                double now[4], was[4];
                screen(views[which], point, now);
                screen(views[which - 1], point, was);
                CHECK(now[3] > 0.0 && was[3] > 0.0);
                const double x = now[0] / now[3], y = now[1] / now[3], d = now[2] / now[3];
                const double w = camera[8] * x + camera[9] * y + camera[10] * d + 1.0;
                CHECK(Close((camera[0] * x + camera[1] * y + camera[2] * d + camera[3]) / w, was[0] / was[3], 2e-4));
                CHECK(Close((camera[4] * x + camera[5] * y + camera[6] * d + camera[7]) / w, was[1] / was[3], 2e-4));
                // In metres: the way to the point along the view.
                const double* const m = cameras[which].viewProjection;
                double metres = m[15];
                for (int k = 0; k < 3; ++k) metres += m[12 + k] * point[k] / kUnitsPerMetre;
                CHECK(Close(metres, now[3] / kUnitsPerMetre, 1e-3 * metres));
            }
        }
        // What is not that block, or not whole, leaves the camera as it was.
        std::vector<float> values = CreationFrame(layout, views[0], views[1]);
        const auto refused = [&](uint32_t floats) {
            SceneCamera camera = SceneCameraAt(values.data(), uint32_t(values.size()), 32, false, 3840, 2160);
            const SceneCamera as = camera;
            Eye eye;
            return camera.found && !PlaceCamera(values.data(), floats, 3840, 2160, camera, eye) && camera.turnOnly && SameSceneCamera(camera, as);
        };
        CHECK(refused(layout.floats - 4) && refused(176) && refused(0));
        std::swap(values[layout.plain], values[layout.plain + 1]);     // the twin is another camera's
        CHECK(refused(layout.floats));
        std::swap(values[layout.plain], values[layout.plain + 1]);
        CHECK(!refused(layout.floats));
        values[layout.place + 1] = std::numeric_limits<float>::quiet_NaN();
        CHECK(refused(layout.floats));
    }

    // A place counts while each frame's is what the next one gives as the one before.
    const auto eye = [](float now, float before) { return Eye{{now, 2.0f, 3.0f}, {before, 2.0f, 3.0f}}; };
    PlaceCheck check;
    float place = 100.0f;
    uint64_t frame = 10;
    const auto step = [&](bool right) {
        const float next = place + 1.5f;
        const bool counts = check.Counts(frame, eye(next, right ? place : place + 0.25f));
        CHECK(counts == check.Counts(frame, eye(next, right ? place : place + 0.25f)));       // asked twice in a frame
        if (counts) check.Picked(frame, eye(next, 0.0f));
        place = next;
        ++frame;
        return counts;
    };
    for (int index = 0; index < 100; ++index) CHECK(step(true));
    CHECK(!step(false) && step(true) && step(true));       // one frame of another view's: it alone is left out
    frame += 5;
    CHECK(step(false));                                    // nothing was read in the frame before: nothing to hold it against
    for (int index = 0; index < 20; ++index) CHECK(step(true));
    // Wrong every time there is something to compare with: that is every second frame, and it is given up.
    uint32_t left = 0;
    for (int index = 0; index < 200 && !check.Off(); ++index) left += step(false) ? 1u : 0u;
    CHECK(check.Off() && left <= PlaceCheck::kWrong + 1 && !step(true) && !step(true));
}

void TestDynamicSize()
{
    using namespace scene_feed::dynamic_size;
    CHECK(ParseFeedDlssMode(L"dynamic") == DlssMode::eDynamic && !std::wcscmp(DlssModeKey(DlssMode::eDynamic), L"dynamic"));
    CHECK(ParseDlssMode(L"dynamic") == DlssMode::eGame && DlssModeScale(DlssMode::eDynamic) == 0.0);
    // Its sizes are those of DLSS's modes where they are one, and each is named as the mode nearest it.
    CHECK(Scale(33) == DlssModeScale(DlssMode::eUltraPerformance) && Scale(50) == DlssModeScale(DlssMode::ePerformance)
        && Scale(58) == DlssModeScale(DlssMode::eBalanced) && Scale(66) == DlssModeScale(DlssMode::eQuality) && Scale(100) == 1.0);
    CHECK(DlssModeForScale(Scale(33)) == DlssMode::eUltraPerformance && DlssModeForScale(Scale(54)) == DlssMode::eBalanced
        && DlssModeForScale(Scale(80)) == DlssMode::eQuality && DlssModeForScale(Scale(100)) == DlssMode::eDlaa);
    CHECK(MiddlePercent({30, 66}) == 58 && MiddlePercent({60, 100}) == 80 && MiddlePercent({30, 50}) == 50);

    const Goal sixty{60.0, 50.0, 30, 66, false, false};
    // Nothing sets the size: it has none. Then it starts at two thirds, and a light game stays there.
    PlayedGame light;
    light.size.SetGoal(sixty);
    light.route = Route::eNone;
    light.Play(1.0, 3.0, 6.0);
    CHECK(light.size.Percent() == 0u && light.moves == 0u && light.size.Assumed() == 66u);
    for (const Route route : {Route::eFree, Route::eSteps, Route::eResizes}) {
        PlayedGame game;
        game.size.SetGoal(sixty);
        game.route = route;
        game.Play(60.0, 3.0, 6.0);
        CHECK(game.size.Percent() == 66u && game.moves == 0u);
        // The processor's 25 ms are none of the size's. The driver tells so a fifth of a second later: once down and up again.
        game.Play(60.0, 3.0, 10.0, 25.0);
        CHECK(game.size.Percent() == 66u && game.moves <= 2u);
    }
    // 5 ms and 34 for all of the pixels: 58 % is the largest that holds 60 frames a second.
    for (const Route route : {Route::eFree, Route::eSteps}) {
        PlayedGame game;
        game.size.SetGoal(sixty);
        game.route = route;
        game.Play(12.0, 5.0, 34.0);
        CHECK(game.size.Percent() >= 53u && game.size.Percent() <= 60u && game.ms <= 17.1 && game.moves <= 6u);
        // Half first and then a third, when half stays too slow; and back when there is room again.
        game.Play(10.0, 8.0, 80.0);
        CHECK(game.size.Percent() == 33u);
        game.Play(25.0, 3.0, 12.0);
        CHECK(game.size.Percent() == 66u);
        // A menu without a scene says nothing of the size, and one of the game's own upscaler's frames has none of ours.
        const uint32_t moved = game.moves;
        game.Play(20.0, 8.0, 80.0, 5.0, false);
        CHECK(game.size.Percent() == 66u && game.moves == moved);
        game.Play(6.0, 5.0, 34.0);
        const uint32_t there = game.size.Percent();
        game.route = Route::eNone;
        game.Play(1.0, 5.0, 34.0);
        CHECK(there < 66u && game.size.Percent() == 0u && game.size.Assumed() == there);
        game.route = route;
        game.Play(0.05, 5.0, 34.0);
        CHECK(game.size.Percent() == there);
        // Frame generation off for a moment: it stays.
        Goal held = sixty;
        held.hold = true;
        game.size.SetGoal(held);
        game.Play(10.0, 8.0, 80.0);
        CHECK(game.size.Percent() == there);
    }
    // DLSS takes no picture at what this game makes of a third: half is the lowest from then on.
    PlayedGame refusing;
    refusing.size.SetGoal(sixty);
    refusing.refusesDeep = true;
    refusing.Play(15.0, 8.0, 80.0);
    CHECK(refusing.size.DeepRefused() && refusing.size.Percent() == 50u);
    refusing.Play(30.0, 8.0, 80.0);
    CHECK(refusing.size.Percent() == 50u);

    // The game's own resolution: half when two thirds are too slow, and not back before ten seconds had room for them.
    PlayedGame resizing;
    resizing.size.SetGoal(sixty);
    resizing.route = Route::eResizes;
    resizing.Play(2.0, 6.0, 38.0);
    CHECK(resizing.size.Percent() == 66u);
    resizing.Play(38.0, 6.0, 38.0);
    CHECK(resizing.size.Percent() == 50u && resizing.moves == 1u);
    // The new resolution came with another chain: the plan stays at it, and nothing is asked for twice.
    resizing.route = Route::eNone;
    resizing.size.Frame(resizing.route, {});
    CHECK(resizing.size.Percent() == 0u && resizing.size.Assumed() == 50u);
    resizing.route = Route::eResizes;
    resizing.size.Frame(resizing.route, {});
    CHECK(resizing.size.Percent() == 50u && resizing.size.Assumed() == 50u);
    resizing.Play(8.0, 3.0, 10.0);
    CHECK(resizing.size.Percent() == 50u);
    resizing.Play(12.0, 3.0, 10.0);
    CHECK(resizing.size.Percent() == 66u && resizing.moves == 2u);
    // Where fewer pixels gain nothing the picture comes back, and is left alone for some minutes.
    PlayedGame bound;
    bound.size.SetGoal(sixty);
    bound.route = Route::eResizes;
    bound.Play(150.0, 25.0, 3.0);
    CHECK(bound.size.Percent() == 66u && bound.moves == 2u);
    // A scene that comes and goes every few seconds changes it a few times in ten minutes, not every time.
    PlayedGame coming;
    coming.size.SetGoal(sixty);
    coming.route = Route::eResizes;
    for (uint32_t n = 0; n < 60; ++n) coming.Play(5.0, 6.0, n % 2 ? 10.0 : 38.0);
    CHECK(coming.moves <= 3u);
    // A range without one of its sizes: the next one below. All of the output is one of them where the range has it.
    PlayedGame narrow;
    narrow.size.SetGoal({60.0, 50.0, 52, 60, false, false});
    narrow.route = Route::eResizes;
    narrow.Play(60.0, 3.0, 6.0);
    CHECK(narrow.size.Percent() == 50u && narrow.moves == 0u);
    narrow.size.SetGoal({60.0, 50.0, 30, 100, false, false});
    narrow.Play(120.0, 3.0, 6.0);
    CHECK(narrow.size.Percent() == 100u);
}

int main()
{
    TestDynamicSize();
    TestSkyrimCamera();
    TestCreationPlace();
    TestPresentsD3D11();
    TestSettings();
    TestSeats();
    TestSeatsBehindStreamline();
    TestFullscreenEmulation();
    TestPlanOutput();
    TestSizeNotice();
    TestFromSoftScreen();
    TestFromSoftOlder();
    TestFromSoftRtti();
    TestFromSoftKnownMemory();
    TestFromSoftLists();
    TestListedModeSize();
    TestFormats();
    TestSceneSized();
    TestDepthPicker();
    TestDepthDirection();
    TestSegmentCapture();
    TestHypotheses();
    TestDecode();
    TestAuditProves();
    TestAuditStillFrames();
    TestAuditRejects();
    TestAuditLosesProof();
    TestAuditCarry();
    TestAuditReproves();
    TestAuditRetries();
    TestAuditWayUp();
    TestHeightReading();
    TestMirrorReadings();
    TestOrientation();
    TestDepthContents();
    TestFlatPicture();
    TestFlatPictureKept();
    TestMenuLoop();
    TestDecideFlip();
    TestDecide();
    TestDlssQuality();
    TestDlssMode();
    TestOptiRatio();
    TestSceneEvent();
    TestSceneGiveUp();
    TestResolutionReady();
    TestScaleRecovery();
    TestUrpPlan();
    TestDlssMotion();
    TestJitter();
    TestDlssGate();
    TestDlssGateHold();
    TestDlssMixedHolds();
    TestDynamicHistory();
    TestGameEffects();
    TestComputeEffects();
    TestSceneRegion();
    TestCameraOffsets();
    TestDlssPlace();
    TestDlssGateGameTaa();
    TestConsoleVariables();
    TestGameJitter();
    TestRefindGameJitter();
    TestUnrealView();
    TestUnrealScale();
    TestUnrealUpsample();
    TestDepthSteady();
    TestKeptTaa();
    TestRecordedTaa();
    TestHiddenTaa();
    TestChooseSceneCamera();
    TestPaddedPicture();
    TestDepthTurns();
    TestOwnScene();
    TestGodOfWarView();
    TestSceneCamera();
    TestCameraForms();
    TestCameraSolve();
    TestCameraOwners();
    TestCameraTrust();
    TestPictureTrust();
    TestScreenTexture();
    TestGeneratorLens();
    TestPassTone();
    TestTaaOutputs();
    TestLayerView();
    TestPrivateRuntime();
    TestStartNote();
    TestOptiScaler();
    TestGeneratorDepth();
    TestCameraThroughMiss();
    TestCameraMatrix();
    TestPresentPace();
    TestAuditHint();
    TestAuditMovers();
    TestEngineMotion();
    TestDirectEffect();
    TestCreationPolicy();
    TestDuniaPolicy();
    TestMaskBesidePicture();
    TestRespawnPolicy();
    TestGameClock();
    TestLayoutMemory();
    TestProofMemory();
    TestAuditHeld();
    TestFsr2Constants();
    if (gFailures)
    {
        std::printf("live policy: %d failed\n", gFailures);
        return 1;
    }
    std::printf("live policy: all passed\n");
    return 0;
}
