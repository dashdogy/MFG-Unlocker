// CPU checks of XeMFG standalone's policy (source/native/xess/standalone_policy.h).
#include "xess/standalone_policy.h"
#include "xess/ngx_provider_policy.h"
#include "xess/streamline_provider_policy.h"
#include "xess/live_move_policy.h"
#include "xess/present_outcome.h"
#include "xess/xemfg_dynamic.h"
#include "xess/module_list.h"
#include "host_process_policy.h"
#include "ngx_capability_policy.h"
#include "xess/host_port_policy.h"
#include "xess/host_activity.h"
#include "xess_ui_state.h"
#include "ui_status_json.h"
#include <charconv>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <initializer_list>
#include <string>
#include <vector>

namespace
{
using namespace xemfg_standalone;
int gFailures = 0;
int gChecks = 0;

void Check(bool condition, const char* what, int line)
{
    ++gChecks;
    if (!condition) { ++gFailures; std::printf("FAIL line %d: %s\n", line, what); }
}
#define CHECK(x) Check((x), #x, __LINE__)

bool Near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

void PresentFailuresByChain()
{
    const PresentTicket ticket{4, 17, 42, 9, true};
    CHECK(ticket.Current(4, 17, 42) && !ticket.Current(5, 17, 42) && !ticket.Current(4, 18, 42)
        && !ticket.Current(4, 17, 0));
    PresentFailures failure;
    CHECK(ClassifyPresent(S_OK) == PresentOutcome::eAccepted);
    CHECK(!failure.Begin(ticket, DXGI_STATUS_OCCLUDED) && ClassifyPresent(DXGI_STATUS_OCCLUDED) == PresentOutcome::eOccluded);
    CHECK(!failure.Begin(ticket, DXGI_ERROR_WAS_STILL_DRAWING)
        && ClassifyPresent(DXGI_ERROR_WAS_STILL_DRAWING) == PresentOutcome::eRetry);
    CHECK(failure.Begin(ticket, E_FAIL) && !failure.Confirm(E_FAIL, S_OK, true));
    CHECK(failure.first == E_FAIL && failure.frame == 42 && failure.removed == S_OK);
    CHECK(!failure.Begin(ticket, DXGI_ERROR_DEVICE_REMOVED)
        && failure.Confirm(DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_HUNG, false));
    CHECK(failure.first == E_FAIL && failure.removed == DXGI_ERROR_DEVICE_REMOVED);
    CHECK(!failure.Confirm(DXGI_ERROR_DEVICE_RESET, S_OK, false));
    PresentFailures fresh;
    CHECK(fresh.removed == S_OK && fresh.Begin(ticket, E_FAIL) && fresh.Confirm(E_FAIL, DXGI_ERROR_DEVICE_RESET, true));
    CHECK(fresh.firstRemovalReason == DXGI_ERROR_DEVICE_RESET && fresh.removed == E_FAIL);
    CHECK(ClassifyPresent(DXGI_ERROR_DEVICE_REMOVED) == PresentOutcome::eRemoved);
    CHECK(ClassifyPresent(DXGI_ERROR_DEVICE_RESET) == PresentOutcome::eRemoved);
    CHECK(ClassifyPresent(E_INVALIDARG) == PresentOutcome::eFailed);
}

void Ids()
{
    FrameIds ids;
    // Upscaler frames: the one after the last present.
    CHECK(ids.Next() == 1);
    ids.Presented(1);
    CHECK(ids.Next() == 2 && ids.Last() == 1);
    // Streamline tokens map after the last present and keep their spacing.
    const uint32_t first = ids.FromToken(5000);
    CHECK(first == 2 && ids.Tokens());
    CHECK(ids.FromToken(5001) == 3);
    CHECK(ids.FromToken(5003) == 5);
    ids.Presented(3);
    // A frame already presented gets no id; the next ones keep mapping.
    CHECK(ids.FromToken(5000) == 0);
    CHECK(ids.FromToken(5002) == 4);
    // Ids never go back.
    ids.Presented(2);
    CHECK(ids.Last() == 3);
    // A restarted token counter (far behind) maps right after the last present again.
    CHECK(ids.FromToken(7) == 4);
    CHECK(ids.FromToken(8) == 5);
    // Back to the upscaler path, then tokens again: a fresh offset above the last present.
    ids.Presented(10);
    ids.LeaveTokens();
    CHECK(!ids.Tokens() && ids.Next() == 11);
    CHECK(ids.FromToken(9) == 11);
    // A huge jump re-bases instead of skipping millions of ids.
    CHECK(ids.FromToken(9 + 0x200000) == 11);

    // The present's id: the marker's frame, else the oldest pending frame, else the next.
    const uint32_t pending[] = {14, 12, 13};
    CHECK(PresentId(11, 15, pending, 3) == 15);
    CHECK(PresentId(11, 0, pending, 3) == 12);
    CHECK(PresentId(11, 11, pending, 3) == 12);   // a marker for a presented frame is stale
    CHECK(PresentId(14, 0, pending, 3) == 15);

    // The ring finds, reuses the oldest slot and lists pending complete frames.
    FrameRing<4> ring;
    for (uint32_t id = 1; id <= 6; ++id) { auto& r = ring.At(id); r.depth = r.motion = id != 5; }
    CHECK(!ring.Find(1) && !ring.Find(2) && ring.Find(3) && ring.Find(6));
    uint32_t out[4]{};
    const size_t count = ring.Pending(3, out, 4);
    CHECK(count == 2);   // 4 and 6 (5 has no inputs)
}

// idanchor.1: Subnautica 2 at XeMFG's start: the render thread's frame 895 mapped first, two ahead of the present of 893,
// whose tags were refused. Without the anchor every tag comes after its id was presented, for the session. A present's
// id less the offset is its frame's token (the presenter's TokenOfPresentId).
void PresentAnchor()
{
    // A refused tag or constant is noted as the host does (NoteStreamlineRefusedLocked).
    const auto tag = [](FrameIds& ids, uint32_t token) {
        const uint32_t id = ids.FromToken(token);
        if (!id) ids.Refused(token);
        return id;
    };
    const auto run = [&](FrameIds& ids, uint32_t first, uint32_t& refused, uint32_t& wrong) {
        refused = wrong = 0;
        for (uint32_t t = first; t < first + 100; ++t)
        {
            const uint32_t marker = ids.FromPresentToken(t);
            const uint32_t id = PresentId(ids.Last(), marker, nullptr, 0);
            ids.Presented(id);
            if (int64_t(id) - ids.Offset() != int64_t(t)) ++wrong;
            if (!tag(ids, t + 2)) ++refused;
        }
    };
    uint32_t refused = 0, wrong = 0;
    FrameIds ahead;
    ahead.Presented(1570);
    CHECK(ahead.FromToken(895) == 1571);
    CHECK(tag(ahead, 893) == 0 && tag(ahead, 894) == 0);   // 1569, 1570: presented
    run(ahead, 893, refused, wrong);
    CHECK(refused == 0 && wrong == 0 && ahead.Anchors() == 1);

    // An offset left behind while presents outran the tokens (a hitch's fills), by less than a restart's gap.
    FrameIds stale;
    stale.Presented(621);
    CHECK(stale.FromToken(1) == 622);
    stale.Presented(1570);
    CHECK(tag(stale, 893) == 0);   // 1514: presented
    run(stale, 893, refused, wrong);
    CHECK(refused == 0 && wrong == 0 && stale.Anchors() == 1);

    // A map that was right stays: no anchor.
    FrameIds right;
    right.Presented(10);
    CHECK(right.FromToken(500) == 11);
    run(right, 500, refused, wrong);
    CHECK(refused == 0 && wrong == 0 && right.Anchors() == 0);
    // A second marker of the presented frame, or an older one, anchors nothing.
    const int64_t offset = right.Offset();
    CHECK(right.FromPresentToken(599) == 0 && right.FromPresentToken(590) == 0);
    CHECK(right.Offset() == offset && right.Anchors() == 0);

    // A game that sends the present-start marker after its Present: the frame's inputs were taken (no refusal), the
    // present found them as the oldest pending frame, and the late marker anchors nothing.
    FrameIds late;
    late.Presented(10);
    uint32_t marker = 0;
    wrong = 0;
    for (uint32_t t = 500; t < 600; ++t)
    {
        const uint32_t inputs = tag(late, t);
        const uint32_t pending[] = {inputs};
        const uint32_t id = PresentId(late.Last(), marker, pending, inputs ? 1 : 0);
        late.Presented(id);
        if (!inputs || id != inputs) ++wrong;
        marker = late.FromPresentToken(t);
    }
    CHECK(wrong == 0 && late.Anchors() == 0);

    // #244: DLSS filled three presents. Now each PresentStart precedes that token's tags.
    FrameIds early;
    CHECK(early.FromPresentToken(500) == 1);
    early.Presented(4);
    CHECK(early.FromPresentToken(501) == 0);
    CHECK(tag(early, 501) == 0);
    CHECK(early.FromPresentToken(501) == 0); // duplicate marker, no replay of rejected inputs
    early.Presented(5);
    for (uint32_t token = 502; token < 602; ++token) {
        const uint32_t id = early.FromPresentToken(token);
        CHECK(id == early.Next() && tag(early, token) == id);
        early.Presented(id);
    }
    CHECK(early.Anchors() == 1 && early.Last() == 105);
    CHECK(early.FromPresentToken(601) == 0 && early.FromPresentToken(600) == 0);

    // No anchor from a gap, a late tag, a marker with no intervening present, or another token epoch.
    const auto missed = [] {
        FrameIds ids;
        ids.FromPresentToken(500);
        ids.Presented(4);
        ids.FromPresentToken(501);
        return ids;
    };
    FrameIds gap = missed();
    CHECK(tag(gap, 501) == 0);
    gap.Presented(5);
    CHECK(gap.FromPresentToken(503) == 0 && gap.Anchors() == 0);
    FrameIds tooLate = missed();
    tooLate.Presented(5);
    CHECK(tag(tooLate, 501) == 0);
    CHECK(tooLate.FromPresentToken(502) == 0 && tooLate.Anchors() == 0);
    FrameIds noPresent = missed();
    CHECK(tag(noPresent, 501) == 0);
    CHECK(noPresent.FromPresentToken(502) == 0 && noPresent.Anchors() == 0);
    FrameIds other = missed();
    CHECK(tag(other, 501) == 0);
    other.Presented(5);
    other.LeaveTokens();
    CHECK(other.FromToken(505) == 6);
    CHECK(other.FromPresentToken(502) == 0 && other.Anchors() == 0);
    FrameIds failed = missed();
    CHECK(tag(failed, 501) == 0);
    failed.Discarded(5);
    CHECK(!failed.Tokens() && failed.Last() == 5);
    CHECK(failed.FromPresentToken(502) == 6 && failed.Anchors() == 0);
    FrameIds zero;
    CHECK(zero.FromPresentToken(0) == 1);
    zero.Presented(1);
    CHECK(tag(zero, 0) == 0);
    CHECK(zero.FromPresentToken(0) == 0 && zero.Anchors() == 0);
}

void Sources()
{
    // tagframe.1: a frameless (legacy) Streamline tag belongs to the frame the render-submit marker named, while those
    // markers are recent, not to the next frame the game already named (Cyberpunk 2077); else the latest token.
    CHECK(LegacyTagToken(11, 10, true) == 10);
    CHECK(LegacyTagToken(11, 10, false) == 11);
    CHECK(LegacyTagToken(11, 0, true) == 11);
    CHECK(LegacyTagToken(0, 0, false) == 0);
    // Streamline always; the upscalers only after Streamline's hold.
    CHECK(SourceAdmitted(Source::eStreamline, 5000, 4990));
    CHECK(!SourceAdmitted(Source::eDlss, 5000, 4500));
    CHECK(SourceAdmitted(Source::eDlss, 5600, 4500));
    CHECK(SourceAdmitted(Source::eFsr, 5000, 0));
    CHECK(!SourceAdmitted(Source::eNone, 5000, 0));
    // The first source keeps the frame.
    FrameRecord record;
    CHECK(Claim(record, Source::eFsr));
    CHECK(Claim(record, Source::eFsr));
    CHECK(!Claim(record, Source::eXess));
    // Streamline's tags take a frame an upscaler reached first; an upscaler never takes it back.
    CHECK(Claim(record, Source::eStreamline) && record.source == Source::eStreamline);
    CHECK(!Claim(record, Source::eDlss) && record.source == Source::eStreamline);
    CHECK(std::strcmp(SourceName(Source::eStreamline), "streamline") == 0);
    // An SR-only title can submit Streamline constants and unrelated tags. Its
    // fallback vectors keep their own scale until an actual Streamline FG input.
    FrameRecord fallback, constants;
    fallback.id = constants.id = 42;
    constants.viewport = 5;
    constants.motionNormalized = true;
    constants.motionScaleX = 0.001f;
    CHECK(Claim(fallback, Source::eScene));
    fallback.depth = fallback.motion = true;
    SetStreamlineConstants(fallback, constants);
    CHECK(fallback.source == Source::eScene && !fallback.motionNormalized && fallback.motionScaleX == 1);
    CHECK(AcceptsView(&fallback, 5) && Claim(fallback, Source::eStreamline));
    CHECK(!fallback.depth && !fallback.motion && fallback.id == 42);
    fallback.viewport = 5;
    fallback.depth = true;
    CHECK(!AcceptsView(&fallback, 6));
    CHECK(Claim(fallback, Source::eStreamline) && fallback.depth && !fallback.motion);
    constants.viewport = 6;
    SetStreamlineConstants(fallback, constants);
    CHECK(!fallback.motionNormalized);
    constants.viewport = 5;
    constants.id++;
    SetStreamlineConstants(fallback, constants);
    CHECK(!fallback.motionNormalized);
    constants.id--;
    SetStreamlineConstants(fallback, constants);
    CHECK(fallback.motionNormalized && fallback.motionScaleX == constants.motionScaleX && fallback.depth);

    // An early UI tag must not claim a viewport. Only the actual frame's
    // view can supply it. Withdrawing either layer holds this frame until
    // that same layer has actually been replaced.
    CHECK(!AcceptsView(nullptr, UINT32_MAX));
    CHECK(!OverlayView(nullptr, UINT32_MAX, 6));
    CHECK(OverlayView(nullptr, 6, 6));
    CHECK(OverlayView(&fallback, UINT32_MAX, 5));
    CHECK(!OverlayView(&fallback, UINT32_MAX, 6));
    CHECK(!OverlayView(&fallback, 6, 5));
    WithdrawTag(&fallback, 5, SlInput::eHudless);
    CHECK(OverlaysCurrent(fallback, false));
    OverlayResult(fallback, 5, SlInput::eHudless, true);
    CHECK(OverlaysCurrent(fallback, false) && !OverlaysCurrent(fallback, true));
    WithdrawTag(&fallback, 6, SlInput::eHudless);
    CHECK(OverlaysCurrent(fallback, false));
    WithdrawTag(&fallback, 5, SlInput::eHudless);
    OverlayResult(fallback, 5, SlInput::eUi, true);
    CHECK(!OverlaysCurrent(fallback, false));
    OverlayResult(fallback, 5, SlInput::eHudless, true);
    CHECK(OverlaysCurrent(fallback, false));
    fallback.motion = true;
    WithdrawTag(&fallback, 6, SlInput::eMotion);
    CHECK(fallback.motion);
    WithdrawTag(&fallback, 5, SlInput::eMotion);
    CHECK(!fallback.motion && fallback.depth);
    WithdrawTag(&fallback, 5, SlInput::eDepth);
    CHECK(!fallback.depth);
    FrameRecord srOnly;
    CHECK(Claim(srOnly, Source::eDlss));
    srOnly.depth = srOnly.motion = true;
    WithdrawTag(&srOnly, 5, SlInput::eMotion);
    CHECK(srOnly.depth && srOnly.motion && !OverlayView(&srOnly, UINT32_MAX, 5));
    OverlayResult(srOnly, 5, SlInput::eUi, true);
    WithdrawTag(&srOnly, 5, SlInput::eUi);
    CHECK(!AcceptsView(&srOnly, 6));
    CHECK(Claim(srOnly, Source::eStreamline) && !OverlaysCurrent(srOnly, false));

    FrameRing<4> mixed;
    CHECK(Claim(mixed.At(7), Source::eStreamline));
    CHECK(Claim(mixed.At(8), Source::eDlss));
    CHECK(!mixed.ViewDrained(7, 999, 1000));
    CHECK(!mixed.ViewDrained(7, 1999, 1000));
    CHECK(!mixed.ViewDrained(6, 2000, 1000)); // incomplete first view still in flight
    CHECK(mixed.ViewDrained(7, 2000, 1000)); // an untagged fallback doesn't own the view
    mixed.ForgetStreamline();
    CHECK(!mixed.Find(7) && mixed.Find(8) && mixed.Find(8)->source == Source::eDlss);
    CHECK(std::strcmp(SourceName(Source::eScene), "scene") == 0);
    auto& scene = mixed.At(9);
    CHECK(Claim(scene, Source::eScene));
    scene.sceneSubmission = 12;
    mixed.CancelScene(11);
    CHECK(mixed.Find(9));
    mixed.CancelScene(12);
    CHECK(!mixed.Find(9) && mixed.Find(8));
    auto& replacement = mixed.At(9);
    CHECK(Claim(replacement, Source::eScene));
    replacement.sceneSubmission = 13;
    CHECK(Claim(replacement, Source::eStreamline));
    mixed.CancelScene(13);
    CHECK(mixed.Find(9) && mixed.Find(9)->source == Source::eStreamline);
    CHECK(BlockHudless(true, false, true));
    CHECK(!BlockHudless(false, false, true));
    CHECK(!BlockHudless(true, true, true));
    CHECK(!BlockHudless(true, false, false));
    // Streamline lifecycles: valid only now (or until evaluate) needs the command list XeFG copies on.
    CHECK(StreamlineValidity(0, true) == Validity::eOnlyNow);
    CHECK(StreamlineValidity(0, false) == Validity::eSkip);
    CHECK(StreamlineValidity(1, false) == Validity::eUntilPresent);
    CHECK(StreamlineValidity(2, true) == Validity::eOnlyNow);
    CHECK(StreamlineValidity(2, false) == Validity::eSkip);
    CHECK(StreamlineValidity(9, true) == Validity::eSkip);
    // Only all-zero means the whole resource. Invalid rectangles must
    // never look like a matching pair after clipping.
    auto area = TagArea(0, 0, 0, 0, 1920, 1080);
    CHECK(area.x == 0 && area.width == 1920 && area.height == 1080);
    area = TagArea(100, 50, 3000, 2000, 1920, 1080);
    CHECK(!area.width && !area.height);
    CHECK(!TagArea(0, 0, 1920, 0, 1920, 1080).width);
    CHECK(!TagArea(1, 0, 0, 0, 1920, 1080).width);
    CHECK(!TagArea(UINT32_MAX, 0, 2, 1, 1920, 1080).width);
    CHECK(!TagArea(99, 0, UINT32_MAX, 1, 1920, 1080).width);
    area = TagArea(100, 50, 1820, 1030, 1920, 1080);
    CHECK(area.x == 100 && area.y == 50 && area.width == 1820 && area.height == 1030);
}

void Conventions()
{
    // Streamline's normalizing scale becomes pixels of the motion vectors' extent.
    auto scale = StreamlineMotionScale(1.0f / 1280.0f, 1.0f / 720.0f, 1280, 720);
    CHECK(Near(scale.first, 1.0f) && Near(scale.second, 1.0f));
    scale = StreamlineMotionScale(-0.5f, 0.25f, 2000, 1000);
    CHECK(Near(scale.first, -1000.0f) && Near(scale.second, 250.0f));
    // NGX DLSS-G's MvecScale is already pixels: the harness's pixel vectors arrive as 1.0, Enshrouded's
    // normalized ones as the 2560x1440 extent. Same size copy keeps it; a resampled copy scales with it.
    scale = NgxDlssgMotionScale(1.0f, 1.0f, 1280, 720, 1280, 720);
    CHECK(Near(scale.first, 1.0f) && Near(scale.second, 1.0f));
    scale = NgxDlssgMotionScale(2560.0f, 1440.0f, 2560, 1440, 2560, 1440);
    CHECK(Near(scale.first, 2560.0f) && Near(scale.second, 1440.0f));
    scale = NgxDlssgMotionScale(-3840.0f, 2160.0f, 3840, 2160, 2560, 1440);
    CHECK(Near(scale.first, -2560.0f) && Near(scale.second, 1440.0f));
    scale = NgxDlssgMotionScale(2.0f, 3.0f, 0, 0, 1920, 1080);
    CHECK(Near(scale.first, 2.0f) && Near(scale.second, 3.0f));
    scale = NgxDlssgMotionScale(0.0f, 0.0f, 2560, 1440, 2560, 1440);
    CHECK(Near(scale.first, 1.0f) && Near(scale.second, 1.0f));
    scale = NgxDlssgMotionScale(0.0f, 0.0f, 3840, 2160, 2560, 1440);
    CHECK(Near(scale.first, 2.0f / 3.0f) && Near(scale.second, 2.0f / 3.0f));
    scale = NgxDlssgMotionScale(0.0f, -2.0f, 2560, 1440, 2560, 1440);
    CHECK(Near(scale.first, 0.0f) && Near(scale.second, -2.0f));
    // XeSS: pixels pass; NDC velocity (y up) becomes half-extent pixels with y flipped.
    scale = XessMotionScale(2.0f, 3.0f, false, 1920, 1080);
    CHECK(Near(scale.first, 2.0f) && Near(scale.second, 3.0f));
    scale = XessMotionScale(1.0f, 1.0f, true, 1920, 1080);
    CHECK(Near(scale.first, 960.0f) && Near(scale.second, -540.0f));
    // FidelityFX API states as its D3D12 backend maps them; unknown combinations refused.
    uint32_t state = 1234;
    CHECK(FfxStateToD3d12(1u << 2, state) && state == 0x40);
    CHECK(FfxStateToD3d12((1u << 2) | (1u << 3), state) && state == 0xC0);
    CHECK(FfxStateToD3d12((1u << 2) | (1u << 4), state) && state == 0xAC3);
    CHECK(FfxStateToD3d12(1u << 1, state) && state == 0x8);
    CHECK(!FfxStateToD3d12((1u << 1) | (1u << 3), state));
    // The projection: left-handed perspective, near/far swapped for inverted depth, infinite far.
    float m[16]{};
    Projection(16.0f / 9.0f, 0.1f, 1000.0f, 1.0471976f, false, m);
    CHECK(Near(m[5], 1.0f / std::tan(0.5235988f)) && Near(m[0], m[5] * 9.0f / 16.0f));
    CHECK(Near(m[11], 1.0f) && Near(m[10], 1000.0f / 999.9f) && Near(m[14], -0.1f * 1000.0f / 999.9f));
    Projection(1.0f, 0.1f, 1000.0f, 1.0471976f, true, m);
    CHECK(Near(m[10], 0.1f / (0.1f - 1000.0f)) && Near(m[14], -1000.0f * m[10]));
    Projection(1.0f, 0.1f, INFINITY, 1.0f, false, m);
    CHECK(Near(m[10], 1.0f) && Near(m[14], -0.1f));
    Projection(1.0f, 0.1f, INFINITY, 1.0f, true, m);
    CHECK(Near(m[10], 0.0f) && Near(m[14], 0.1f));
    // No camera: 60 degrees, 0.1 / 10000.
    Projection(1.0f, 0, 0, 0, false, m);
    CHECK(Near(m[5], 1.0f / std::tan(0.5235988f)) && Near(m[10], 10000.0f / 9999.9f));
}

void Generation()
{
    GenerationInputs in;
    CHECK(std::strcmp(WhyNotGenerating(in), "off") == 0);
    in.enabled = true;
    CHECK(std::strcmp(WhyNotGenerating(in), "no_inputs") == 0);
    in.depth = in.motion = true;
    CHECK(WhyNotGenerating(in) == nullptr);
    in.queueReassigned = true;
    CHECK(std::strcmp(WhyNotGenerating(in), "resize_queues") == 0);
    in.queueReassigned = false;
    in.partial = true;
    CHECK(std::strcmp(WhyNotGenerating(in), "partial_present") == 0);
    in.partial = false;
    // The game's DLSS-G switch gates XeMFG once the game drives DLSS-G.
    in.dlssgSeen = true;
    CHECK(std::strcmp(WhyNotGenerating(in), "game_frame_generation_off") == 0);
    in.gameFrameGeneration = true;
    CHECK(WhyNotGenerating(in) == nullptr);
    in.sizesMatch = false;
    CHECK(std::strcmp(WhyNotGenerating(in), "motion_vector_size") == 0);
    in.sizesMatch = true;
    in.fsrFrameGeneration = true;
    CHECK(std::strcmp(WhyNotGenerating(in), "game_fsr_frame_generation") == 0);

    HostAcquisition image;
    const uint32_t indices[] = {2, 1};
    CHECK(!image.Release(1, indices) && image.CanTake(2));
    image.Take(2);
    CHECK(!image.CanTake(2) && !image.CanTake(1));
    CHECK(!image.Release(1, nullptr) && !image.Release(2, indices) && !image.Release(1, indices + 1));
    CHECK(image.acquired == 2 && image.Release(1, indices));
    CHECK(image.released == 2 && !image.Release(1, indices) && image.CanTake(2) && !image.CanTake(1));
    image.Take(2);
    CHECK(image.acquired == 2 && image.released == HostAcquisition::none);
    BridgeTimeline<unsigned> timeline;
    CHECK(timeline.WaitBefore(3) == 0 && timeline.Reserve() == 1);
    timeline.Submitted(3);
    CHECK(timeline.WaitBefore(3) == 0 && timeline.WaitBefore(4) == 1);
    CHECK(timeline.Reserve() == 2);  // queue 4 rejected this submission
    CHECK(timeline.WaitBefore(4) == 1 && timeline.WaitBefore(3) == 0 && timeline.Reserve() == 3);
    timeline.Submitted(4);
    CHECK(timeline.WaitBefore(4) == 0 && timeline.WaitBefore(3) == 3);

    CHECK(StandalonePresentMetadata("VK_KHR_present_id"));
    CHECK(!StandalonePresentMetadata("VK_KHR_present_wait") && !StandalonePresentMetadata("VK_KHR_present_wait2"));
    CHECK(!StandalonePresentMetadata("VK_KHR_present_id2") && !StandalonePresentMetadata("VK_NV_low_latency2"));
    CHECK(!StandalonePresentMetadata("VK_GOOGLE_display_timing") && !StandalonePresentMetadata(nullptr));
    CHECK(ValidPresentId(1, 1, 0, 42) && ValidPresentId(1, 1, 43, 42));
    CHECK(!ValidPresentId(1, 1, 42, 42) && !ValidPresentId(1, 1, 41, 42));
    CHECK(!ValidPresentId(0, 1, 0, 42) && !ValidPresentId(2, 1, 43, 42));
    const uint64_t images[] = {1, 2, 0};
    CHECK(ValidSwapchainImages(images, 3, 2));
    CHECK(!ValidSwapchainImages(images, 3, 3) && !ValidSwapchainImages(images, 2, 3));
    CHECK(!ValidSwapchainImages(images, 3, 0) && !ValidSwapchainImages<uint64_t>(nullptr, 1, 1));
    CHECK(AfterPresentWait(true, false, 0) == PresentWait::eDelivered);
    CHECK(AfterPresentWait(false, false, 0) == PresentWait::eTimeout);
    CHECK(AfterPresentWait(false, false, kPresentationWaitNs) == PresentWait::eTimeout);
    CHECK(AfterPresentWait(false, false, kPresentationWaitNs + 1) == PresentWait::eRecreate);
    CHECK(AfterPresentWait(false, false, UINT64_MAX) == PresentWait::eRecreate);
    CHECK(AfterPresentWait(true, true, UINT64_MAX) == PresentWait::eRecreate);
    CHECK(AfterPresentWait(true, false, UINT64_MAX) == PresentWait::eDelivered);
    CHECK(!LatencyWaitMs(0) && LatencyWaitMs(1) == 1 && LatencyWaitMs(1'000'001) == 2);
    CHECK(LatencyWaitMs(kPresentationWaitNs) == 2000 && LatencyWaitMs(UINT64_MAX) == 2000);

    // A rejected call must not leave generation reported on or suppress the next retry.
    struct Calls
    {
        int count = 0, enable = 0, disable = 0, id = 0;
        unsigned counts = 0, ons = 0, offs = 0, identifiers = 0;
        uint32_t interpolated = 0;
        int xefgSwapChainSetNumInterpolatedFrames(int, uint32_t n) { ++counts; interpolated = n; return count; }
        int xefgSwapChainSetEnabled(int, uint32_t on) { if (on) { ++ons; return enable; } ++offs; return disable; }
        int xefgSwapChainSetPresentId(int, uint32_t) { ++identifiers; return id; }
    } api;
    GenerationControl state;
    constexpr int success = 0, invalid = -4;
    const auto apply = [&](uint32_t frames, bool on, uint32_t id, bool init = false) {
        return state.Apply(api, 1, frames, on, id, success, invalid, init);
    };
    const auto reason = [](const char* actual, const char* expected) { return actual && !std::strcmp(actual, expected); };
    CHECK(!apply(4, false, 0, true) && state.confirmed && !state.Generating() && state.frames == 4);
    CHECK(api.counts == 1 && api.interpolated == 3 && api.offs == 1 && !api.identifiers);
    CHECK(!apply(4, true, 10) && state.Generating() && api.ons == 1 && api.counts == 1);
    CHECK(!apply(0, false, 11) && !state.Generating() && state.frames == 4 && api.counts == 1);
    api.enable = -1;
    CHECK(reason(apply(4, true, 12), "xefg_enable") && !state.Generating() && state.confirmed);
    api.enable = 0;
    CHECK(!apply(4, true, 13) && state.Generating() && api.ons == 3);
    api.id = 4;   // a warning still leaves the pairing unconfirmed
    CHECK(reason(apply(4, true, 14), "xefg_present_id") && !state.Generating());
    api.id = 0;
    CHECK(reason(apply(4, true, 0), "xefg_present_id") && !state.Generating());
    CHECK(!apply(4, true, 15) && state.Generating());
    api.count = invalid;
    CHECK(reason(apply(6, true, 16), "xefg_frame_count") && state.frames == 4 && !state.Generating());
    CHECK(reason(apply(6, true, 17), "xefg_frame_count") && api.counts == 2);
    CHECK(!apply(4, true, 18) && state.Generating() && api.counts == 2);
    api.count = -1;
    CHECK(reason(apply(3, true, 19), "xefg_reinitialize") && !state.Generating() && state.restart);
    api.count = 0;
    CHECK(reason(apply(4, true, 20), "xefg_reinitialize") && !state.Generating() && api.counts == 3);
    state = {};
    CHECK(!apply(2, false, 0, true) && !apply(2, true, 1));
    api.disable = -1;
    CHECK(reason(apply(0, false, 2), "xefg_disable") && !state.confirmed && !state.Generating());
    api.disable = 0;
    CHECK(reason(apply(2, true, 3), "xefg_reinitialize") && state.confirmed && !state.enabled);
    state = {};
    api.count = invalid;
    CHECK(reason(apply(6, false, 0, true), "xefg_frame_count") && !state.frames && !state.Generating());
    CHECK(state.confirmed && !state.enabled && !state.restart);
    // The failed creation left an Off acknowledgement. Retrying with a valid count must
    // confirm Off again before the host can publish the chain, without submitting an ID.
    const unsigned offs = api.offs, ids = api.identifiers;
    api.count = 0;
    api.disable = -1;
    CHECK(reason(apply(2, false, 0, true), "xefg_disable") && !state.confirmed);
    CHECK(api.offs == offs + 1 && api.identifiers == ids && state.restart && !state.Generating());
    api.disable = 0;
    CHECK(reason(apply(2, false, 0, true), "xefg_reinitialize") && state.restart && !state.Generating());
    state = {};
    CHECK(!apply(2, false, 0, true));
    CHECK(api.offs == offs + 3 && api.identifiers == ids && state.confirmed && !state.enabled);
    CHECK(!apply(0, false, 2) && api.offs == offs + 3 && api.identifiers == ids + 1);
    CHECK(reason(apply(0, true, 3), "xefg_frame_count") && !state.Generating());
    CHECK(!apply(2, true, 4) && state.Generating());
    CHECK(state.Stop(api, 1, success) && !state.Generating());
}

void Rates()
{
    // The FPS window samples after a second; a counter that goes back restarts it.
    FpsWindow fps;
    fps.Add(1000, 100, 600);
    CHECK(fps.sampleMs == 0 && fps.baseMilli == 0);
    fps.Add(1500, 115, 690);
    CHECK(fps.sampleMs == 0);
    fps.Add(2000, 130, 780);
    CHECK(fps.sampleMs == 2000 && fps.baseMilli == 30000 && fps.outputMilli == 180000);
    fps.Add(3250, 160, 960);
    CHECK(fps.sampleMs == 3250 && fps.baseMilli == 24000 && fps.outputMilli == 144000);
    fps.Add(3300, 5, 30);   // a new chain: restart, keep the last sample
    CHECK(fps.sampleMs == 3250 && fps.startBase == 5 && fps.startOutput == 30);
    fps.Add(4300, 35, 210);
    CHECK(fps.sampleMs == 4300 && fps.baseMilli == 30000 && fps.outputMilli == 180000);
    // The FPS limit counts presented frames, as XeLL does: the presented frames' interval; off; 1 FPS.
    CHECK(LimitIntervalUs(0) == 0);
    CHECK(LimitIntervalUs(120) == 8333);
    CHECK(LimitIntervalUs(117) == 8547);
    CHECK(LimitIntervalUs(60) == 16667);
    CHECK(LimitIntervalUs(1) == 1000000);
    // pacerfix.2: the automatic output cap under V-Sync (refresh - refresh^2/3600, whole FPS rounded down after 0.01 of
    // slack); none without a refresh period or outside 23-1000 Hz.
    CHECK(AutoCapFps(0) == 0);
    CHECK(AutoCapFps(-1) == 0);
    CHECK(AutoCapFps(16666667) == 59);   // 60 Hz (58.9999988)
    CHECK(AutoCapFps(16683350) == 58);   // 59.94 Hz
    CHECK(AutoCapFps(8333333) == 116);   // 120 Hz
    CHECK(AutoCapFps(6944444) == 138);   // 144 Hz
    CHECK(AutoCapFps(4166667) == 224);   // 240 Hz (223.99998)
    CHECK(AutoCapFps(50000000) == 0);    // 20 Hz
    CHECK(AutoCapFps(500000) == 0);      // 2000 Hz
}

// The host's Dynamic MFG driver (xemfg_dynamic.h); the controllers have their own simulations.
uint32_t RunDynamic(DynamicFrames& dynamic, const DynamicSettings& s, double gameMs, double seconds, uint32_t frames,
    int focus = 1, double* nowMs = nullptr)
{
    double now = nowMs ? *nowMs : 0.0;
    for (double end = now + seconds * 1000.0; now < end; now += gameMs) {
        DynamicFrames::Frame f;
        f.nowMs = now;
        f.frameMs = gameMs;
        f.refreshFps = 120.0;
        f.focus = focus;
        f.frames = frames;
        frames = dynamic.Update(f, s);
    }
    if (nowMs) *nowMs = now;
    return frames;
}

void DynamicCapChange()
{
    // 22 ms of work per real frame: 3x reaches 120 FPS but 2x only reaches 91.
    // A failed 2x probe backs off. At 80 FPS the same game can now use 2x.
    DynamicSettings s;
    s.enabled = s.targetAsCap = true;
    s.maxFrames = 3;
    s.targetFps = 120;
    DynamicFrames controller;
    DynamicFrames::Frame f;
    f.frames = 3;
    const auto step = [&] {
        f.frameMs = std::max(22.0, 1000.0 * f.frames / DynamicTargetFps(s, f.refreshFps));
        f.sleepMs = f.frameMs - 22.0;
        f.nowMs += f.frameMs;
        f.frames = controller.Update(f, s);
    };
    while (f.frames == 3 && f.nowMs < 20000.0) step();
    CHECK(f.frames == 2);
    while (f.frames == 2 && f.nowMs < 22000.0) step();
    CHECK(f.frames == 3);
    const auto blocked = controller;
    const auto before = f;
    const auto after = [&](uint32_t target, uint32_t limit, double refresh) {
        controller = blocked;
        f = before;
        f.refreshFps = refresh;
        s.targetFps = target;
        s.limitFps = limit;
        while (f.nowMs < before.nowMs + 5000.0) step();
        return f.frames;
    };
    CHECK(after(80, 0, 144.0) == 2 && controller.CapFps() == 80.0);
    CHECK(after(120, 80, 144.0) == 2 && controller.CapFps() == 80.0);
    CHECK(after(0, 0, 75.0) == 2 && controller.CapFps() == 73.0);
    CHECK(after(120, 144, 144.0) == 3 && controller.CapFps() == 120.0);
}

void Dynamic()
{
    // The target: the one set, at most the FPS limit; else the limit; else just under the refresh rate.
    DynamicSettings s;
    s.enabled = true;
    CHECK(DynamicTargetFps(s, 120.0) == 116.0);
    CHECK(DynamicTargetFps(s, 144.0) == 138.0);
    CHECK(DynamicTargetFps(s, 0.0) == 0.0);
    s.limitFps = 117;
    CHECK(DynamicTargetFps(s, 120.0) == 117.0);
    s.targetFps = 100;
    CHECK(DynamicTargetFps(s, 120.0) == 100.0);
    s.targetFps = 200;
    CHECK(DynamicTargetFps(s, 120.0) == 117.0);
    s.limitFps = 0;
    CHECK(DynamicTargetFps(s, 120.0) == 200.0);
    DynamicCapChange();

    // A light game (100 real fps, frames free) and a 116 target: from 6X the count comes down; nearest is 1X (100 against
    // 200 at 2X), or 2X without 1X.
    s = DynamicSettings{};
    s.enabled = true;
    DynamicFrames dynamic;
    uint32_t frames = RunDynamic(dynamic, s, 10.0, 90.0, 6);
    CHECK(frames == 1 && dynamic.Active() && dynamic.TargetFps() == 116.0 && !dynamic.CapActive());
    s.allow1x = false;
    DynamicFrames no1x;
    CHECK(RunDynamic(no1x, s, 10.0, 90.0, 6) == 2);
    // A heavy game (25 real fps): up to the most frames set (4X here), never past it.
    s.allow1x = true;
    s.maxFrames = 4;
    DynamicFrames heavy;
    CHECK(RunDynamic(heavy, s, 40.0, 30.0, 2) == 4);

    // In the background the count stays as it is; back in front it decides again.
    s.maxFrames = 6;
    DynamicFrames focus;
    double now = 0.0;
    CHECK(RunDynamic(focus, s, 10.0, 30.0, 6, 0, &now) == 6);
    CHECK(RunDynamic(focus, s, 10.0, 90.0, 6, 1, &now) == 1);

    // Use target as cap: the host's limit holds the target; the fewest frames that reach it, never 1X.
    s.targetAsCap = true;
    DynamicFrames cap;
    frames = RunDynamic(cap, s, 10.0, 60.0, 6);
    CHECK(cap.CapActive() && cap.CapFps() == 116.0 && frames >= 2);
    // Switched off: everything goes, the most frames come back.
    s.enabled = false;
    CHECK(cap.Update({}, s) == 6 && !cap.Active() && cap.CapFps() == 0.0);
}

// sapacing.1: the flip queue per host, the control key and the OptiScaler.ini override (ChooseFlipQueue).
bool Is(const FlipQueueChoice& choice, bool enabled, const wchar_t* setting)
{
    if (choice.enabled != enabled) return false;
    if (!setting || !choice.setting) return setting == choice.setting;
    return std::wcscmp(choice.setting, setting) == 0;
}

void Queue()
{
    const auto choose = [](bool iniSet, bool iniOn, QueueHost host, uint32_t key) {
        return ChooseFlipQueue(FlipQueueInputs{iniSet, iniOn, host, key});
    };
    // D3D12 standalone host: on with auto, the key turns it on or off.
    CHECK(Is(choose(false, true, QueueHost::eD3d12, 0), true, L"auto (XeMFG standalone)"));
    CHECK(Is(choose(false, true, QueueHost::eD3d12, 1), true, L"on (xemfgFlipQueue)"));
    CHECK(Is(choose(false, true, QueueHost::eD3d12, 2), false, L"off (xemfgFlipQueue)"));
    CHECK(Is(choose(false, true, QueueHost::eVulkan, 0), true, L"auto (Vulkan host)"));
    CHECK(Is(choose(false, true, QueueHost::eVulkan, 1), true, L"on (xemfgFlipQueue)"));
    CHECK(Is(choose(false, true, QueueHost::eVulkan, 2), false, L"off (xemfgFlipQueue)"));
    // A key outside 0..2 is auto (SetStandaloneFlipQueue stores 0 for it anyway).
    CHECK(Is(choose(false, true, QueueHost::eD3d12, 7), true, L"auto (XeMFG standalone)"));
    // OptiScaler.ini's XeFGFlipQueue wins on every host, the key included; its own value is logged.
    CHECK(Is(choose(true, false, QueueHost::eD3d12, 1), false, nullptr));
    CHECK(Is(choose(true, true, QueueHost::eD3d12, 2), true, nullptr));
    CHECK(Is(choose(true, true, QueueHost::eVulkan, 0), true, nullptr));
    CHECK(Is(choose(true, false, QueueHost::eOther, 0), false, nullptr));
    // Other devices (OptiScaler's contexts, a game's own XeFG): the key does not reach them; auto is on.
    CHECK(Is(choose(false, true, QueueHost::eOther, 2), true, nullptr));
    CHECK(Is(choose(false, true, QueueHost::eOther, 0), true, nullptr));
    // iniOn false without iniSet cannot come from ReadXefgFlipQueue any more; it still means off.
    CHECK(Is(choose(false, false, QueueHost::eOther, 1), false, nullptr));
    CHECK(Is(choose(false, false, QueueHost::eD3d12, 1), true, L"on (xemfgFlipQueue)"));
}

// winequeue.1: under Wine/Proton auto is off on every host; the ini and the key still decide.
void WineQueue()
{
    const auto choose = [](bool iniSet, bool iniOn, QueueHost host, uint32_t key) {
        FlipQueueInputs inputs{iniSet, iniOn, host, key};
        inputs.wine = true;
        return ChooseFlipQueue(inputs);
    };
    // Auto: off on OptiScaler's contexts, the D3D12 standalone host and the Vulkan host.
    CHECK(Is(choose(false, true, QueueHost::eOther, 0), false, L"auto (Wine/Proton)"));
    CHECK(Is(choose(false, true, QueueHost::eD3d12, 0), false, L"auto (Wine/Proton)"));
    CHECK(Is(choose(false, true, QueueHost::eVulkan, 0), false, L"auto (Wine/Proton)"));
    // A key outside 0..2 is auto there too, and the key does not reach other devices.
    CHECK(Is(choose(false, true, QueueHost::eD3d12, 7), false, L"auto (Wine/Proton)"));
    CHECK(Is(choose(false, true, QueueHost::eOther, 1), false, L"auto (Wine/Proton)"));
    CHECK(Is(choose(true, true, QueueHost::eOther, 0), true, nullptr));
    CHECK(Is(choose(true, true, QueueHost::eVulkan, 2), true, nullptr));
    CHECK(Is(choose(true, false, QueueHost::eD3d12, 1), false, nullptr));
    CHECK(Is(choose(false, true, QueueHost::eD3d12, 1), true, L"on (xemfgFlipQueue)"));
    CHECK(Is(choose(false, true, QueueHost::eVulkan, 1), true, L"on (xemfgFlipQueue)"));
    CHECK(Is(choose(false, true, QueueHost::eVulkan, 2), false, L"off (xemfgFlipQueue)"));
    // Off Wine nothing changes.
    CHECK(Is(ChooseFlipQueue(FlipQueueInputs{false, true, QueueHost::eOther, 0}), true, nullptr));
    CHECK(Is(ChooseFlipQueue(FlipQueueInputs{false, true, QueueHost::eD3d12, 0, false}), true, L"auto (XeMFG standalone)"));
}

bool Is(const FlipMeteringChoice& choice, bool enabled, const char* reason)
{
    if (choice.enabled != enabled) return false;
    if (!reason || !choice.reason) return reason == choice.reason;
    return std::strcmp(choice.reason, reason) == 0;
}

// metergate.1: NVIDIA flip metering only where the driver reports SetFlipConfig V2 (or the ini forces it).
void Metering()
{
    using R = FlipMeteringReport;
    // The driver reports support: metered (sl.dlss_g meters after the same query).
    CHECK(Is(ChooseFlipMetering(true, true, false, R::eSupported), true, nullptr));
    CHECK(Is(ChooseFlipMetering(true, true, true, R::eSupported), true, nullptr));
    // GTX 1660 on 621.01: SetFlipConfig returns NVAPI_OK, but without the report every output stays gated.
    CHECK(Is(ChooseFlipMetering(true, true, false, R::eUnsupported), false, "driver_unsupported"));
    // Drivers before R595 have no query: not proven, not metered.
    CHECK(Is(ChooseFlipMetering(true, true, false, R::eQueryMissing), false, "support_query_missing"));
    CHECK(Is(ChooseFlipMetering(true, true, false, R::eQueryFailed), false, "support_query_failed"));
    // XeFGFlipMetering = on uses it whatever the report says; off wins over everything.
    CHECK(Is(ChooseFlipMetering(true, true, true, R::eUnsupported), true, "forced"));
    CHECK(Is(ChooseFlipMetering(true, true, true, R::eQueryMissing), true, "forced"));
    CHECK(Is(ChooseFlipMetering(true, false, false, R::eSupported), false, "setting_off"));
    CHECK(Is(ChooseFlipMetering(true, false, true, R::eSupported), false, "setting_off"));
    // No driver SetFlipConfig (AMD, fakenvapi, older drivers): off, the caller logs why.
    CHECK(Is(ChooseFlipMetering(false, true, true, R::eSupported), false, nullptr));
    CHECK(Is(ChooseFlipMetering(false, true, false, R::eQueryMissing), false, nullptr));
    CHECK(std::strcmp(FlipMeteringReportName(R::eSupported), "supported") == 0);
    CHECK(std::strcmp(FlipMeteringReportName(R::eUnsupported), "unsupported") == 0);
    CHECK(std::strcmp(FlipMeteringReportName(R::eQueryMissing), "query_missing") == 0);
    CHECK(std::strcmp(FlipMeteringReportName(R::eQueryFailed), "query_failed") == 0);
}

// hosthandle.1: a call on a host-created XeFG context is the host's, whatever module it returns into.
void Routing()
{
    CHECK(HostRoutedCall(true, false));   // OptiScaler's own call
    CHECK(HostRoutedCall(false, true));   // R04: REFramework's detour on OptiScaler's context
    CHECK(HostRoutedCall(true, true));
    CHECK(!HostRoutedCall(false, false)); // the game's own XeFG context
}

// optisleep.1: the libxell probes act on OptiScaler's calls only, and only the Present markers bracket the Present.
void Probes()
{
    CHECK(HostProbeActs(true, false));    // OptiScaler's XeLL call
    CHECK(!HostProbeActs(true, true));    // our standalone host's call, or one through our Hook_xellSleep
    CHECK(!HostProbeActs(false, false));  // no OptiScaler: Hook_xellSleep is the sleep point
    CHECK(!HostProbeActs(false, true));
    CHECK(PresentMarkerEdge(4) == 1);     // XELL_PRESENT_START
    CHECK(PresentMarkerEdge(5) == -1);    // XELL_PRESENT_END
    for (uint32_t marker : {0u, 1u, 2u, 3u, 6u, 7u, 0xFFFFFFFFu}) CHECK(PresentMarkerEdge(marker) == 0);
}

// sdkscan.1: the XeSS discoveries' module list (source/native/xess/module_list.h): psapi's list read at the size it
// reports, Toolhelp's added on request, each module once.
void Modules()
{
    std::vector<HMODULE> modules;
    xess_mod::ModuleListStats stats;
    CHECK(xess_mod::LoadedModules(modules, stats, xess_mod::ToolhelpList::eAlways));
    CHECK(stats.psapi > 0 && stats.psapiError == 0);
    CHECK(stats.toolhelpRan && stats.toolhelp > 0 && stats.toolhelpError == 0);
    const auto has = [&](HMODULE module) { return std::find(modules.begin(), modules.end(), module) != modules.end(); };
    CHECK(has(GetModuleHandleW(nullptr)));
    CHECK(has(GetModuleHandleW(L"kernel32.dll")));
    CHECK(has(GetModuleHandleW(L"ntdll.dll")));
    CHECK(modules.size() >= stats.psapi && modules.size() >= stats.toolhelp);
    std::vector<HMODULE> sorted = modules;
    std::sort(sorted.begin(), sorted.end());
    CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
    // Fallback (a Create call's discovery pass, the upscaler discovery): psapi works here, so its list alone.
    std::vector<HMODULE> psapiOnly;
    xess_mod::ModuleListStats psapiStats;
    CHECK(xess_mod::LoadedModules(psapiOnly, psapiStats, xess_mod::ToolhelpList::eFallback));
    CHECK(!psapiStats.toolhelpRan && psapiStats.toolhelp == 0 && psapiOnly.size() == psapiStats.psapi);
    HMODULE extra = LoadLibraryW(L"version.dll");
    CHECK(extra != nullptr);
    CHECK(xess_mod::LoadedModules(modules, stats, xess_mod::ToolhelpList::eAlways));
    CHECK(has(extra));
    if (extra) FreeLibrary(extra);
}

// ngxprov.1: the Nvngx replacement provider's API-free rules (source/native/xess/ngx_provider_policy.h).
void Provider()
{
    using namespace ngx_provider;
    constexpr ProviderAdapter prepared{0x100000007ULL, 1};
    CHECK(prepared.Accepts(prepared, true));
    CHECK(!prepared.Accepts(prepared, false));
    CHECK(!prepared.Accepts({7, 1}, true));
    CHECK(!prepared.Accepts({0x100000008ULL, 1}, true));
    CHECK(!prepared.Accepts({prepared.luid, 0}, true));
    CHECK(!prepared.Accepts({prepared.luid, 2}, true));
    constexpr ProviderAdapter unknown{0, 1}, linked{prepared.luid, 2};
    CHECK(!unknown.Accepts(unknown, true));
    CHECK(!linked.Accepts(prepared, true));
    // Only the verified, single-node OptiScaler recording route may use portable XeFG on Intel.
    CHECK(RecordedIntel(true, true, true, 1, 0x8086, 0xe20b));
    CHECK(!RecordedIntel(false, true, true, 1, 0x8086, 0xe20b));
    CHECK(!RecordedIntel(true, false, true, 1, 0x8086, 0xe20b));
    CHECK(!RecordedIntel(true, true, false, 1, 0x8086, 0xe20b));
    CHECK(!RecordedIntel(true, true, true, 3, 0x8086, 0xe20b));
    CHECK(!RecordedIntel(true, true, true, 1, 0x10de, 0xe20b));
    CHECK(!RecordedIntel(true, true, true, 1, 0x8086, 0));
    CHECK(!RecordedIntel(true, true, true, 1, 0x8086, 0xffff));
    CHECK(SameIntelRecording(7, 100, 7, 100, true, true, true, true, true));
    CHECK(!SameIntelRecording(7, 100, 8, 100, true, true, true, true, true));
    CHECK(!SameIntelRecording(7, 100, 7, 101, true, true, true, true, true));
    CHECK(!SameIntelRecording(7, 0, 7, 0, true, true, true, true, true));
    for (unsigned bit = 1; bit < 32; bit <<= 1)
        CHECK(!SameIntelRecording(7, 100, 7, 100, bit != 1, bit != 2, bit != 4, bit != 8, bit != 16));
    CHECK(RuntimeReason("runtime_exports_missing") == "runtime_exports_missing");
    CHECK(RuntimeReason("exception") == "runtime_exception");
    CHECK(PreferDxil(L"milesMORALES.exe", 0x10de, 0x2208, false));
    CHECK(!PreferDxil(L"MilesMorales.exe", 0x10de, 0x2208, true));
    CHECK(!PreferDxil(L"MilesMorales.exe", 0x1002, 0x2208, false));
    CHECK(!PreferDxil(L"MilesMorales.exe", 0x10de, 0x2b80, false));
    CHECK(!PreferDxil(L"MilesMorales.exe.bak", 0x10de, 0x2208, false));
    CHECK(!PreferDxil(L"Spider-Man2.exe", 0x10de, 0x2208, false));
    CHECK(RuntimeReason("") == "runtime_not_ready");
    ExportProbe granted, denied;
    CHECK(!granted.Take() && !denied.Take());
    granted.Record(nullptr);
    denied.Record("xefg_build_not_profiled");
    denied.Record("later");
    const char* empty = granted.Take();
    const char* first = denied.Take();
    CHECK(empty && !*empty && first && std::string_view(first) == "xefg_build_not_profiled");
    granted.Record(nullptr);
    CHECK(!granted.Take() && !denied.Take());
    ExportProbe bounded;
    bounded.Record(std::string(200, 'x').c_str());
    const char* truncated = bounded.Take();
    CHECK(truncated && std::string_view(truncated) == std::string(95, 'x'));
    RefusalLog refused;
    CHECK(refused.Record("runtime_exports_missing"));
    for (unsigned i = 2; i < 600; ++i) CHECK(!refused.Record("runtime_exports_missing"));
    CHECK(refused.Record("runtime_exports_missing") && refused.calls == 600);
    CHECK(refused.Record("second_device"));
    CHECK(!refused.Record("second_device"));
    // Batches: index 1 starts one, the following indices continue it; a repeated or earlier index, a new count, or
    // no batch yet starts one. A skipped index still continues the batch.
    CHECK(NewBatch(1, 0, 3, 0, 0));
    CHECK(NewBatch(2, 0, 3, 0, 0));
    CHECK(!NewBatch(2, 1, 3, 3, 1));
    CHECK(!NewBatch(3, 2, 3, 3, 1));
    CHECK(NewBatch(1, 3, 3, 3, 1));
    CHECK(NewBatch(2, 2, 3, 3, 1));
    CHECK(NewBatch(2, 1, 5, 3, 1));
    CHECK(!NewBatch(3, 1, 3, 3, 1));
    // Depth and motion: equal sizes pass, alignment padding of either texture gives the area both cover (Wuthering
    // Waves: 604x452 depth, 603x452 motion), and a real scale difference is refused.
    {
        const auto same = DepthMotionExtent(1920, 1080, 1920, 1080);
        CHECK(same.width == 1920 && same.height == 1080);
        const auto wuwa = DepthMotionExtent(604, 452, 603, 452);
        CHECK(wuwa.width == 603 && wuwa.height == 452);
        const auto motionPadded = DepthMotionExtent(1280, 720, 1296, 736);
        CHECK(motionPadded.width == 1280 && motionPadded.height == 720);
        CHECK(DepthMotionExtent(3840, 2160, 1920, 1080).width == 0);
        CHECK(DepthMotionExtent(1920, 1080, 1920, 1112).width == 0);
        CHECK(DepthMotionExtent(60, 60, 30, 30).width == 0);
        CHECK(DepthMotionExtent(0, 452, 603, 452).width == 0);
    }
    // ngxrect.1: the game's rectangles first, the whole textures by the padding rule otherwise.
    {
        const InputRect none{};
        const InputRect view{0, 0, 2560, 1440};
        // The First Berserker: Khazan: the picture in the corner of a larger depth texture.
        const auto khazan = ChooseDepthMotionRects(view, view, 2560, 2048, 2560, 1440);
        CHECK(khazan.fromSubrects && khazan.depth == view && khazan.motion == view);
        // The same textures without rectangles, or with whole-texture ones that disagree, say nothing: refused.
        CHECK(ChooseDepthMotionRects(none, none, 2560, 2048, 2560, 1440).depth.width == 0);
        CHECK(ChooseDepthMotionRects({0, 0, 2560, 2048}, view, 2560, 2048, 2560, 1440).depth.width == 0);
        // Absent rectangles keep the padding rule.
        const auto padded = ChooseDepthMotionRects(none, none, 604, 452, 603, 452);
        CHECK(!padded.fromSubrects && padded.depth == (InputRect{0, 0, 603, 452}) && padded.motion == padded.depth);
        // Rectangles a texel apart take the area both cover.
        const auto titans = ChooseDepthMotionRects({0, 0, 1288, 724}, {0, 0, 1287, 724}, 1288, 724, 1287, 724);
        CHECK(titans.fromSubrects && titans.depth == (InputRect{0, 0, 1287, 724}) && titans.motion == titans.depth);
        // Each rectangle keeps its own offset.
        const auto offset = ChooseDepthMotionRects({8, 16, 1280, 720}, {0, 0, 1280, 720}, 1920, 1080, 1920, 1080);
        CHECK(offset.fromSubrects && offset.depth == (InputRect{8, 16, 1280, 720}) && offset.motion == (InputRect{0, 0, 1280, 720}));
        // A rectangle outside its texture is ignored, without wrapping; equal textures still pass whole.
        const auto outside = ChooseDepthMotionRects({1000, 0, 1280, 720}, {0, 0, 1280, 720}, 1920, 1080, 1920, 1080);
        CHECK(!outside.fromSubrects && outside.depth == (InputRect{0, 0, 1920, 1080}));
        const auto wrapped = ChooseDepthMotionRects({0xFFFFFFFFu, 0, 1280, 720}, {0, 0, 1280, 720}, 1920, 1080, 1920, 1080);
        CHECK(!wrapped.fromSubrects && wrapped.depth == (InputRect{0, 0, 1920, 1080}));
        // Rectangles of a real scale difference are refused too.
        CHECK(ChooseDepthMotionRects({0, 0, 3840, 2160}, {0, 0, 1920, 1080}, 3840, 2160, 1920, 1080).depth.width == 0);
    }
    // OptiScaler's rule in custom\<name>\dlssg: nvngx_dlssg.dll, else the first DLL exporting NGX's init, else the first
    // DLL. libxell.dll and libxess_fg.dll beside the shim export none, so the shim still runs.
    const auto shimExports = [](std::wstring_view name) { return SameName(name, L"mfgunlocker_xemfg.dll"); };
    const auto noneExport = [](std::wstring_view) { return false; };
    const auto allExport = [](std::wstring_view) { return true; };
    const std::vector<std::wstring> shimOnly{L"mfgunlocker_xemfg.dll"};
    CHECK(OptiscalerDlssgPick(shimOnly, shimExports) == L"mfgunlocker_xemfg.dll");
    const std::vector<std::wstring> xell{L"libxell.dll", L"mfgunlocker_xemfg.dll"};
    CHECK(OptiscalerDlssgPick(xell, shimExports) == L"mfgunlocker_xemfg.dll");
    const std::vector<std::wstring> xefg{L"libxess_fg.dll", L"libxell.dll", L"mfgunlocker_xemfg.dll"};
    CHECK(OptiscalerDlssgPick(xefg, shimExports) == L"mfgunlocker_xemfg.dll");
    // Without a DLL exporting NGX's init the first DLL is what OptiScaler loads.
    CHECK(OptiscalerDlssgPick(xell, noneExport) == L"libxell.dll");
    // Another provider listed first takes the shim's place.
    const std::vector<std::wstring> other{L"dlssg_to_fsr3.dll", L"mfgunlocker_xemfg.dll"};
    CHECK(OptiscalerDlssgPick(other, allExport) == L"dlssg_to_fsr3.dll");
    const std::vector<std::wstring> named{L"libxess_fg.dll", L"mfgunlocker_xemfg.dll", L"NVNGX_DLSSG.DLL"};
    CHECK(OptiscalerDlssgPick(named, shimExports) == L"NVNGX_DLSSG.DLL");
    const std::vector<std::wstring> notes{L"readme.txt", L"Mfgunlocker_xemfg.DLL"};
    CHECK(SameName(OptiscalerDlssgPick(notes, shimExports), L"mfgunlocker_xemfg.dll"));
    const std::vector<std::wstring> none{L"readme.txt", L"backup.dll.bak", L".dll"};
    CHECK(OptiscalerDlssgPick(none, allExport).empty());
    CHECK(IsDll(L"a.DLL") && !IsDll(L".dll") && !IsDll(L"dll"));
    // sdkreplace.1: Indiana Jones on an RX 6700 XT (23 Dec 2026): FakeXEMFG's DLL, loaded before Intel's, is not XeFG.
    CHECK(IsDlssgReplacement(L"E:\\Indiana Jones and the Great Circle (2024)\\The Great Circle\\OptiScaler\\custom\\"
                             L"XeMFG XMX\\dlssg\\dlssg_to_xefg_intel_is_better.dll", false));
    CHECK(IsDlssgReplacement(L"C:/Game/CUSTOM/fake/DLSSG/other.dll", false));
    // Anywhere else its NGX exports tell, under Intel's name too.
    CHECK(IsDlssgReplacement(L"C:\\Game\\dlssg_to_xefg_intel_is_better.dll", true));
    CHECK(IsDlssgReplacement(L"C:\\Game\\libxess_fg.dll", true));
    CHECK(IsDlssgReplacement(L"", true));
    // Intel's pair stays eligible where OptiScaler and players keep it, that folder included.
    for (const wchar_t* path : {L"C:\\Game\\libxess_fg.dll", L"C:\\Game\\OptiScaler\\libxess_fg.dll",
                                L"C:\\Game\\OptiScaler\\libxell.dll", L"C:\\Game\\RTXMFG-XeSS\\libxess_fg.dll",
                                L"C:\\Game\\OptiScaler\\custom\\MFGUnlocker\\dlssg\\libxess_fg.dll",
                                L"C:\\Game\\OptiScaler\\custom\\MFGUnlocker\\dlssg\\LibXeLL.dll"})
        CHECK(!IsDlssgReplacement(path, false));
    // Only that exact folder shape: a renamed XeFG elsewhere, a shorter path and no path at all say nothing.
    for (const wchar_t* path : {L"C:\\Game\\xefg_renamed.dll", L"C:\\Game\\dlssg\\xefg.dll", L"C:\\custom\\dlssg\\xefg.dll",
                                L"C:\\custom\\a\\b\\dlssg\\xefg.dll", L"C:\\custom\\a\\dlssg\\b\\xefg.dll",
                                L"dlssg\\xefg.dll", L"xefg.dll", L""})
        CHECK(!IsDlssgReplacement(path, false));
    // D3D12: back-buffer copies and outputs in the UAV-capable member of the back buffer's group.
    CHECK(ColorFormat(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) == DXGI_FORMAT_R8G8B8A8_UNORM);
    CHECK(ColorFormat(DXGI_FORMAT_R8G8B8A8_TYPELESS) == DXGI_FORMAT_R8G8B8A8_UNORM);
    CHECK(ColorFormat(DXGI_FORMAT_B8G8R8A8_TYPELESS) == DXGI_FORMAT_B8G8R8A8_UNORM);
    CHECK(ColorFormat(DXGI_FORMAT_R10G10B10A2_TYPELESS) == DXGI_FORMAT_R10G10B10A2_UNORM);
    CHECK(ColorFormat(DXGI_FORMAT_R16G16B16A16_TYPELESS) == DXGI_FORMAT_R16G16B16A16_FLOAT);
    CHECK(ColorFormat(DXGI_FORMAT_R11G11B10_FLOAT) == DXGI_FORMAT_R11G11B10_FLOAT);
    CHECK(ColorFormat(DXGI_FORMAT_R32_FLOAT) == DXGI_FORMAT_UNKNOWN);
    CHECK(ColorFormat(DXGI_FORMAT_UNKNOWN) == DXGI_FORMAT_UNKNOWN);
    CHECK(SameColorGroup(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM));
    CHECK(!SameColorGroup(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM));
    CHECK(!SameColorGroup(DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT));
    CHECK(!SameColorGroup(DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN));
    CHECK(IsDepthStencilFormat(DXGI_FORMAT_D32_FLOAT) && IsDepthStencilFormat(DXGI_FORMAT_D24_UNORM_S8_UINT));
    CHECK(!IsDepthStencilFormat(DXGI_FORMAT_R32_TYPELESS) && !IsDepthStencilFormat(DXGI_FORMAT_R32_FLOAT));
    // The Vulkan provider can see HUD-less/UI disappear, then return at the same format but a different size.
    // Copies and XeFG's description must both cover the display. UI and color can have different formats.
    {
        int ids[5]{};
        const ColorImage back{&ids[0], 2560, 1440, DXGI_FORMAT_R10G10B10A2_UNORM};
        const ColorImage out{&ids[1], 2560, 1440, back.format};
        const ColorImage real{&ids[2], 2560, 1440, back.format};
        const ColorImage ui{&ids[3], 2560, 1440, DXGI_FORMAT_R8G8B8A8_UNORM};
        const ColorImage undersizedImage{&ids[4], 1280, 720, back.format};
        const ColorImage absent{};
        CHECK(DisplaySized(ui, back.width, back.height));
        CHECK(!DisplaySized(absent, back.width, back.height));
        CHECK(!DisplaySized(undersizedImage, back.width, back.height));
        CHECK(!DisplaySized(out, undersizedImage.width, undersizedImage.height));
        CHECK(!DisplaySized(out, back.width, back.height + 1));
        CHECK(!DisplaySized({&ids[1], 2560, 1440, DXGI_FORMAT_UNKNOWN}, back.width, back.height));
        CHECK(FullColorCopy(ui, 2560, 1440, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB));
        CHECK(!FullColorCopy(ui, back.width, back.height, back.format));
        CHECK(ValidOutputs(back, out, &real, true));
        CHECK(ValidOutputs(back, out, &back, true));
        CHECK(ValidOutputs(back, out, nullptr, true));
        CHECK(!ValidOutputs(back, back, &real, true));
        CHECK(!ValidOutputs(back, out, &out, true));
        CHECK(!ValidOutputs(back, out, &absent, true));
        CHECK(!ValidOutputs(back, undersizedImage, &real, true));
        CHECK(!ValidOutputs(back, out, &undersizedImage, true));
        CHECK(!ValidOutputs(back, ui, nullptr, true));
        // Interpolation paused. An in-place back buffer is already real, but stale or incomplete targets must fail.
        CHECK(ValidOutputs(back, back, &back, false));
        CHECK(ValidOutputs(back, out, &out, false));
        CHECK(ValidOutputs(back, out, &real, false));
        CHECK(!ValidOutputs(absent, out, nullptr, false));
        CHECK(!ValidOutputs(back, absent, nullptr, false));
        CHECK(!ValidOutputs(back, undersizedImage, nullptr, false));
        CHECK(!ValidOutputs(back, ui, nullptr, false));
        CHECK(!ValidOutputs(back, out, &ui, false));
        CHECK(FirstImageSlice(0, 1, 0, 1) && FirstImageSlice(0, UINT32_MAX, 0, UINT32_MAX));
        CHECK(!FirstImageSlice(1, 1, 0, 1) && !FirstImageSlice(0, 1, 1, 1));
        CHECK(!FirstImageSlice(0, 0, 0, 1) && !FirstImageSlice(0, 1, 0, 2));
        CHECK(ValidOutputIndex(1, 1) && ValidOutputIndex(5, 5));
        CHECK(!ValidOutputIndex(0, 1) && !ValidOutputIndex(1, 0));
        CHECK(!ValidOutputIndex(3, 2) && !ValidOutputIndex(6, 6) && !ValidOutputIndex(1, UINT32_MAX));
    }
    // The network on this route: the ini's XeFGModel first, then the control file's 2x, else the XMX port on every GPU.
    CHECK(ProviderUsesPort(1, false) && ProviderUsesPort(1, true));
    CHECK(!ProviderUsesPort(2, false) && !ProviderUsesPort(0, true));
    CHECK(ProviderUsesPort(0, false));
    // pluginprov.2: the outputs each evaluation records.
    CHECK((ExecuteRange(true, 1, 1, false) == OutputRange{true, 0, 1, 1}));
    CHECK((ExecuteRange(true, 1, 3, false) == OutputRange{true, 0, 1, 1}));
    CHECK((ExecuteRange(false, 2, 3, false) == OutputRange{true, 1, 1, 2}));
    CHECK((ExecuteRange(false, 3, 3, false) == OutputRange{true, 2, 1, 3}));
    CHECK((ExecuteRange(true, 2, 3, false) == OutputRange{true, 0, 2, 2}));   // index 1 skipped: outputs 0 and 1
    CHECK((ExecuteRange(true, 1, 5, true) == OutputRange{true, 0, 0, 5}));    // the whole batch at once, as before
    CHECK(!ExecuteRange(false, 2, 5, true).record);
    CHECK(!ExecuteRange(false, 4, 3, false).record && !ExecuteRange(true, 0, 3, false).record);
    // pluginprov.2: GPU timing per real frame, from each evaluation's three stamps.
    {
        constexpr uint64_t kHz = 1'000'000;   // 1 tick = 1 us
        GpuTiming timing;
        CHECK(!timing.Add({0, 0, 0}, true, kHz));               // not written yet
        CHECK(!timing.Add({100, 90, 200}, true, kHz));          // out of order
        CHECK(!timing.Add({100, 100, 2'000'200}, true, kHz));   // longer than a second
        CHECK(!timing.Add({100, 200, 300}, true, 0));           // no frequency
        CHECK(timing.Batches() == 0 && timing.TotalMs(kHz) == 0.0);
        CHECK(timing.Add({1000, 1500, 4000}, true, kHz));       // the batch's first evaluation: 0.5 ms of copies, 3 ms
        CHECK(timing.Add({5000, 5000, 6000}, false, kHz));      // a later evaluation: 1 ms
        CHECK(timing.Batches() == 1 && timing.InputsMs(kHz) == 0.5 && timing.TotalMs(kHz) == 4.0);
        CHECK(timing.Add({7000, 8000, 9000}, true, kHz));
        CHECK(timing.Batches() == 2 && timing.InputsMs(kHz) == 0.75 && timing.TotalMs(kHz) == 3.0);
        timing.Reset();
        CHECK(timing.Batches() == 0 && timing.InputsMs(kHz) == 0.0);
    }
    // pluginprov.2: D3D12 depth history as a plain color texture; stencil and color formats keep their own.
    CHECK(ReadableDepthFormat(DXGI_FORMAT_D32_FLOAT) == DXGI_FORMAT_R32_FLOAT);
    CHECK(ReadableDepthFormat(DXGI_FORMAT_R32_TYPELESS) == DXGI_FORMAT_R32_FLOAT);
    CHECK(ReadableDepthFormat(DXGI_FORMAT_D16_UNORM) == DXGI_FORMAT_R16_UNORM);
    CHECK(ReadableDepthFormat(DXGI_FORMAT_D24_UNORM_S8_UINT) == DXGI_FORMAT_UNKNOWN);
    CHECK(ReadableDepthFormat(DXGI_FORMAT_R32G8X24_TYPELESS) == DXGI_FORMAT_UNKNOWN);
    CHECK(ReadableDepthFormat(DXGI_FORMAT_R32_FLOAT) == DXGI_FORMAT_UNKNOWN);
    {
        // slprov.1: what may become XeFG's behind the game's Streamline, and the table of the features it holds.
        using namespace xess_streamline_provider;
        CHECK(Offer(true, true, true));
        CHECK(!Offer(false, true, true) && !Offer(true, false, true) && !Offer(true, true, false));
        CHECK(kFirstHandleId > 0x10000u);
        int a = 0, b = 0, c = 0;
        FeatureTable<int, 2> table;
        CHECK(!table.Add(nullptr) && table.Count() == 0);
        CHECK(table.Add(&a) && table.Add(&b) && !table.Add(&c));   // full
        CHECK(!table.Add(&a));                                     // already held
        CHECK(table.Find(&a) == &a && table.Find(&c) == nullptr && table.Find(nullptr) == nullptr);
        CHECK(table.Remove(&a) && !table.Remove(&a) && !table.Remove(nullptr) && table.Count() == 1);
        CHECK(table.Add(&c) && table.Find(&c) == &c && table.Count() == 2);
    }
}

// genswap.1: where XeMFG standalone runs on D3D12, and the live switch behind the game's Streamline.
void GeneratorSwap()
{
    using namespace xess_streamline_provider;
    // The route: a game that drives Streamline's DLSS-G on RTX 40/50, unless anything rules it out.
    RouteInputs ready;
    ready.nativeProgram = true;
    ready.routeLoaded = true;
    ready.dlssgDriven = true;
    CHECK(BehindStreamline(ready));
    { RouteInputs in = ready; in.key = Key::eOn; CHECK(BehindStreamline(in)); }
    { RouteInputs in = ready; in.key = Key::eOff; CHECK(!BehindStreamline(in)); }
    { RouteInputs in = ready; in.optiScaler = true; CHECK(!BehindStreamline(in)); }
    { RouteInputs in = ready; in.refused = true; CHECK(!BehindStreamline(in)); }
    { RouteInputs in = ready; in.nativeProgram = false; CHECK(!BehindStreamline(in)); }   // AMD, Intel, RTX 30/20 not admitted
    { RouteInputs in = ready; in.routeLoaded = false; CHECK(!BehindStreamline(in)); }     // no Streamline DLSS-G
    // genswap30.1: RTX 30/20 take the route through the translated program once it admits XeFG, with the same rules.
    {
        RouteInputs translated = ready;
        translated.nativeProgram = false;
        translated.translatedRoute = true;
        CHECK(BehindStreamline(translated));
        { RouteInputs in = translated; in.key = Key::eOff; CHECK(!BehindStreamline(in)); }
        { RouteInputs in = translated; in.optiScaler = true; CHECK(!BehindStreamline(in)); }   // rtx30ngx.1 hosts XeFG
        { RouteInputs in = translated; in.refused = true; CHECK(!BehindStreamline(in)); }
        { RouteInputs in = translated; in.routeLoaded = false; CHECK(!BehindStreamline(in)); }
        { RouteInputs in = translated; in.hostOwnsChain = true; CHECK(!BehindStreamline(in)); }
        { RouteInputs in = translated; in.dlssgRetired = true; CHECK(!BehindStreamline(in)); }
        { RouteInputs in = translated; in.dlssgDriven = false; in.undrivenEvaluations = kUndrivenEvaluations; CHECK(!BehindStreamline(in)); }
    }
    CHECK(GeneratorRoute(true, false) && GeneratorRoute(false, true) && GeneratorRoute(true, true) && !GeneratorRoute(false, false));
    // xemfgcold.1: before any device selected the GPU family, NVAPI's inventory stands in for the scene feed's seat:
    // one RTX 40 or RTX 50, and nothing else.
    CHECK(EarlyNativeProgram(true, 1, kAdaArchitecture) && EarlyNativeProgram(true, 1, kBlackwellArchitecture));
    CHECK(kAdaArchitecture == 0x190 && kBlackwellArchitecture == 0x1B0);
    CHECK(!EarlyNativeProgram(false, 1, kAdaArchitecture));   // NVAPI not asked, or no answer
    CHECK(!EarlyNativeProgram(true, 0, 0));                    // no NVIDIA GPU
    CHECK(!EarlyNativeProgram(true, 2, kAdaArchitecture));    // two GPUs: which renders is the device's to say
    CHECK(!EarlyNativeProgram(true, 1, 0x170) && !EarlyNativeProgram(true, 1, 0x160));   // RTX 30/20: translated program
    CHECK(!EarlyNativeProgram(true, 1, 0x1C0));                // a later GPU: its device decides
    // xemfgcold.1: what NGX's capability parameters say about the DLSS-G plug-in's startup maximum.
    {
        using namespace ngx_capability_policy;
        constexpr int32_t ok = 1, fail = static_cast<int32_t>(0xBAD00000u), missing = static_cast<int32_t>(0xBAD00007u);
        CHECK(Succeeded(ok) && Succeeded(0) && !Succeeded(fail) && !Succeeded(missing)
            && !Succeeded(static_cast<int32_t>(0xBADFFFFFu)) && Succeeded(static_cast<int32_t>(0xBAE00000u)));
        CHECK(Classify(false, true, ok, 1, ok) == Verdict::eUnread);
        CHECK(Classify(true, false, ok, 1, ok) == Verdict::eUnreadable);
        CHECK(Classify(true, true, ok, 1, ok) == Verdict::ePublished);       // RTX 40: 1, lifted to 5 by the wrapper patch
        CHECK(Classify(true, true, ok, 5, ok) == Verdict::ePublished);       // RTX 50
        CHECK(Classify(true, true, ok, 0, ok) == Verdict::eZero);
        CHECK(Classify(true, true, fail, 0, ok) == Verdict::eDeviceUnknown); // model written, maximum not: unknown device
        CHECK(Classify(true, true, fail, 0, fail) == Verdict::eNoProviderFields);
        CHECK(!LeavesPluginAtOne(Verdict::ePublished) && !LeavesPluginAtOne(Verdict::eUnread));
        CHECK(LeavesPluginAtOne(Verdict::eZero) && LeavesPluginAtOne(Verdict::eDeviceUnknown)
            && LeavesPluginAtOne(Verdict::eNoProviderFields) && LeavesPluginAtOne(Verdict::eUnreadable));
        CHECK(std::strcmp(VerdictName(Verdict::eDeviceUnknown), "device_unknown_to_provider") == 0);
        // The count sent never exceeds what the plug-in accepts; an unknown maximum (0) leaves it as asked.
        CHECK(WithinPluginMaximum(5, 1) == 1 && WithinPluginMaximum(5, 5) == 5 && WithinPluginMaximum(3, 5) == 3);
        CHECK(WithinPluginMaximum(5, 0) == 5 && WithinPluginMaximum(1, 1) == 1 && WithinPluginMaximum(0, 1) == 0);
    }
    // What admits RTX 30/20's translated program: its startup complete, and a wrapper ring that holds 6x.
    {
        TranslatedProgram program;
        program.ready = true;
        program.startupMaximum = kTranslatedRing;
        CHECK(TranslatedRoute(program));
        { TranslatedProgram in = program; in.ready = false; CHECK(!TranslatedRoute(in)); }        // startup not complete or failed
        { TranslatedProgram in = program; in.startupMaximum = 0; CHECK(!TranslatedRoute(in)); }   // no capability bootstrap
        { TranslatedProgram in = program; in.startupMaximum = 1; CHECK(!TranslatedRoute(in)); }   // legacy 2x wrapper: takeover
        { TranslatedProgram in = program; in.startupMaximum = 3; CHECK(!TranslatedRoute(in)); }   // ring short of 6x: takeover
        { TranslatedProgram in = program; in.certifiedRing = kTranslatedRing; CHECK(TranslatedRoute(in)); }
        { TranslatedProgram in = program; in.certifiedRing = 2; CHECK(!TranslatedRoute(in)); }    // a Create certified less
        CHECK(RingHolds(kTranslatedRing) && RingHolds(kTranslatedRing + 1) && !RingHolds(kTranslatedRing - 1) && !RingHolds(0));
    }
    { RouteInputs in = ready; in.hostOwnsChain = true; CHECK(!BehindStreamline(in)); }    // the takeover keeps its chain
    { RouteInputs in = ready; in.dlssgRetired = true; CHECK(!BehindStreamline(in)); }
    // A game that has not set DLSS-G options yet gets the benefit of the doubt for a while, then the takeover.
    {
        RouteInputs in = ready;
        in.dlssgDriven = false;
        CHECK(BehindStreamline(in));
        in.undrivenEvaluations = kUndrivenEvaluations - 1;
        CHECK(BehindStreamline(in));
        in.undrivenEvaluations = kUndrivenEvaluations;
        CHECK(!BehindStreamline(in));
        in.dlssgDriven = true;   // once it has, the count no longer matters
        CHECK(BehindStreamline(in));
    }

    // The swap. Nothing live: nothing to do.
    CHECK(DecideSwap(SwapInputs{}) == SwapAction::eNone);
    // Switched on while DLSS-G generates: its feature is released first.
    SwapInputs on;
    on.wantedXefg = true;
    on.gameWantsOn = true;
    on.liveTotal = 1;
    CHECK(WrongGenerator(on) && DecideSwap(on) == SwapAction::eBegin);
    { SwapInputs in = on; in.gameWantsOn = false; CHECK(DecideSwap(in) == SwapAction::eNone); }   // the game's next On
    { SwapInputs in = on; in.exact = false; CHECK(DecideSwap(in) == SwapAction::eUnavailable); }
    { SwapInputs in = on; in.attempted = true; CHECK(DecideSwap(in) == SwapAction::eNone); }      // never a release loop
    // XeFG's last context is still being retired: DLSS-G runs on until it is gone.
    { SwapInputs in = on; in.sinceXefgReleaseMs = 500; CHECK(DecideSwap(in) == SwapAction::eWait); }
    { SwapInputs in = on; in.sinceXefgReleaseMs = kSwapSpacingMs; CHECK(DecideSwap(in) == SwapAction::eBegin); }
    // While Off is submitted.
    SwapInputs held = on;
    held.holding = true;
    held.attempted = true;
    held.heldMs = 100;
    CHECK(DecideSwap(held) == SwapAction::eHold);
    { SwapInputs in = held; in.heldMs = kSwapTimeoutMs; CHECK(DecideSwap(in) == SwapAction::eGiveUp); }
    { SwapInputs in = held; in.gameWantsOn = false; CHECK(DecideSwap(in) == SwapAction::ePause); }
    { SwapInputs in = held; in.liveTotal = 0; CHECK(!WrongGenerator(in) && DecideSwap(in) == SwapAction::eDone); }
    { SwapInputs in = held; in.liveTotal = 0; in.createsInFlight = true; CHECK(DecideSwap(in) == SwapAction::eHold); }
    // The switch went back during the hold: DLSS-G is the wanted generator again, so the hold ends.
    { SwapInputs in = held; in.wantedXefg = false; CHECK(DecideSwap(in) == SwapAction::eDone); }
    // XeFG owns the feature and is wanted: nothing to do.
    SwapInputs steady = on;
    steady.liveXefg = 1;
    CHECK(!WrongGenerator(steady) && DecideSwap(steady) == SwapAction::eNone);
    // Switched off while XeFG generates: no wait for its own retire time.
    SwapInputs off = steady;
    off.wantedXefg = false;
    off.sinceXefgReleaseMs = 100;
    CHECK(WrongGenerator(off) && DecideSwap(off) == SwapAction::eBegin);
    { SwapInputs in = off; in.holding = true; in.liveTotal = in.liveXefg = 0; CHECK(DecideSwap(in) == SwapAction::eDone); }
    // Two features, one of each generator: wrong for either position of the switch.
    { SwapInputs in = on; in.liveTotal = 2; in.liveXefg = 1; CHECK(WrongGenerator(in)); in.wantedXefg = false; CHECK(WrongGenerator(in)); }

    // A count-only edit while following the game (S.T.A.L.K.E.R. 2), without a new native multiplier.
    {
        SwapInputs live{};
        live.wantedXefg = live.gameWantsOn = true;
        live.liveTotal = live.liveXefg = 1;
        const auto presented = [](uint32_t saved) {
            const uint32_t frames = RequestedFrames(saved, true, 5);
            return XemfgOff(frames) ? 1u : GeneratedFrames(frames, 5, 1) + 1;
        };
        CHECK(presented(0) == 2 && presented(3) == 3 && Recount(live, presented(0), presented(3)));
        CHECK(!Recount(live, 3, presented(3)) && !Recount(live, 0, presented(3)));
        CHECK(Recount(live, 3, presented(1)) && presented(1) == 1);
        CHECK(RequestedFrames(0, false, 4) == 4 && RequestedFrames(0, false, 1) == 2);
        CHECK(RequestedFrames(9, false, 2) == 6 && RequestedFrames(1, false, 2) == 1);
        { auto in = live; in.liveTotal = in.liveXefg = 0; CHECK(Recount(in, 1, presented(6))); }
        { auto in = live; in.liveTotal = 2; CHECK(!Recount(in, 2, 3)); }
        { auto in = live; in.liveTotal = in.liveXefg = 2; CHECK(!Recount(in, 2, 3)); }
        { auto in = live; in.createsInFlight = true; CHECK(!Recount(in, 2, 3)); }
        { auto in = live; in.exact = false; CHECK(!Recount(in, 2, 3)); }
        { auto in = live; in.gameWantsOn = false; CHECK(!Recount(in, 2, 3)); }
        { auto in = live; in.wantedXefg = false; CHECK(!Recount(in, 2, 3)); }
    }
    // The menu's XeMFG frame count as DLSS-G's count of generated frames.
    CHECK(GeneratedFrames(6, 5, 1) == 5 && GeneratedFrames(4, 5, 1) == 3 && GeneratedFrames(2, 5, 3) == 1);
    CHECK(GeneratedFrames(6, 3, 1) == 3);                                    // within what the wrapper takes
    CHECK(GeneratedFrames(6, 0, 2) == 2 && GeneratedFrames(6, 0, 0) == 1);   // a wrapper left as it was: the game's count
    CHECK(GeneratedFrames(1, 5, 4) == 1 && GeneratedFrames(0, 5, 4) == 1);
    // fgoff.1: the menu's Off is the count 1; 0 (no count saved) and 2-6 are not Off.
    CHECK(XemfgOff(1) && !XemfgOff(0) && !XemfgOff(2) && !XemfgOff(6));
}

// pluginprov.2: Chromium-family helpers (host_process_policy.h) get proxy forwarding only.
void ChromiumHelper()
{
    using host_process_policy::HasChromiumHelperSwitch;
    // BeamNG.drive's CEF renderer, shortened.
    CHECK(HasChromiumHelperSwitch(L"\"E:\\SteamLibrary\\steamapps\\common\\BeamNG.drive\\Bin64\\BeamNG.drive.x64.exe\" "
                                  L"--type=renderer --user-data-dir=\"C:\\Users\\x\\cef_150\" --no-sandbox /prefetch:1"));
    CHECK(HasChromiumHelperSwitch(L"BeamNG.drive.x64.exe --no-sandbox --type=gpu-process"));
    CHECK(HasChromiumHelperSwitch(L"app.exe\t--type=utility --utility-sub-type=network.mojom.NetworkService"));
    CHECK(HasChromiumHelperSwitch(L"--type=crashpad-handler"));
    // The game (the browser process) has no --type= switch.
    CHECK(!HasChromiumHelperSwitch(L"\"E:\\SteamLibrary\\steamapps\\common\\BeamNG.drive\\Bin64\\BeamNG.drive.x64.exe\""));
    CHECK(!HasChromiumHelperSwitch(L""));
    CHECK(!HasChromiumHelperSwitch(L"game.exe -dx12 -nosplash"));
    // Not a switch of its own: inside a quoted argument, glued to another word, or without a value.
    CHECK(!HasChromiumHelperSwitch(L"game.exe \"--type=renderer\""));
    CHECK(!HasChromiumHelperSwitch(L"game.exe \"C:\\a --type=renderer\\b\""));
    CHECK(!HasChromiumHelperSwitch(L"game.exe --archive-type=renderer"));
    CHECK(!HasChromiumHelperSwitch(L"game.exe x--type=renderer"));
    CHECK(!HasChromiumHelperSwitch(L"game.exe --type="));
    CHECK(!HasChromiumHelperSwitch(L"game.exe --type= --other"));
    CHECK(!HasChromiumHelperSwitch(L"game.exe --type"));
    CHECK(!HasChromiumHelperSwitch(L"game.exe --TYPE=renderer"));
}

// Only successful observations on one live and enabled context count as host activity.
void HostActivity()
{
    using namespace xess_host;
    Monitor host;
    const Sample six{true, true, 6, 0}, four{true, true, 4, 0};
    const auto observe = [&](Operation op, uint32_t argument, int32_t result, Sample sample, uint64_t now) {
        const auto ticket = host.Begin(op, argument);
        return host.Complete(ticket, argument, result, sample, now);
    };
    CHECK(!observe(Operation::eStatus, 0, 0, six, 1)); // a probe cannot show as active
    CHECK(host.FinishInit(7, host.BeginInit(7), 0) && host.Read().phase == Phase::eIdle);
    CHECK(observe(Operation::eEnable, 1, 0, {}, 10) && host.Read().phase == Phase::eEnabled);
    CHECK(!observe(Operation::eStatus, 0, 0, six, 15)); // no accepted ID
    CHECK(observe(Operation::ePresentId, 0, 0, {}, 20)); // zero is also a valid ID
    CHECK(observe(Operation::eStatus, 0, 0, six, 30) && host.Read().At(31) == Phase::eActive);
    CHECK(observe(Operation::eStatus, 0, 0, six, 2021) && host.Read().At(2021) == Phase::eStale);
    CHECK(host.Read().At(19) == Phase::eStale);
    CHECK(observe(Operation::ePresentId, 1, 0, {}, 2120));
    CHECK(observe(Operation::eStatus, 0, 0, four, 2130) && host.Read().At(2140) == Phase::eActive);

    // Round trip the real flat fields. A port and a hook alone (older status) are not activity.
    const auto parse = [](std::string fields) {
        const auto key = [](const std::string& text, const char* name) {
            const auto token = std::string("\"") + name + "\":";
            const auto pos = text.find(token);
            return pos == std::string::npos ? pos : pos + token.size();
        };
        const std::string json = "{\"xessAvailable\":true,\"optiScalerDetected\":true,\"xessModelActive\":1" + fields + "}";
        CHECK(ui_status_json::CompleteObject(json));
        return xess_ui::Read(json,
            [&](const std::string& text, const char* name, BOOL& value) {
                const auto pos = key(text, name);
                if (pos == std::string::npos) return false;
                value = text.compare(pos, 4, "true") == 0;
                return true;
            },
            [&](const std::string& text, const char* name, auto& value) {
                const auto pos = key(text, name);
                if (pos != std::string::npos) std::from_chars(text.data()+pos, text.data()+text.size(), value);
            }, [](const auto&, const char*, auto&) {});
    };
    CHECK(xess_ui::HostPhase(parse(""), 2131) == Phase::eUnknown);
    auto view = parse(StatusFields(host.Read(), host.Read().At(2130)));
    CHECK(view.hostFrames == 4 && xess_ui::HostPhase(view, 2131) == Phase::eActive);
    CHECK(xess_ui::HostPhase(view, 4121) == Phase::eStale && !xess_ui::AppliedKnown(view));
    view.hostProviderEnabled = FALSE;
    CHECK(xess_ui::HostPhase(view, 2131) == Phase::eUnknown);
    const auto stale = host.Begin(Operation::eStatus, 0);
    CHECK(observe(Operation::eEnable, 0, 0, {}, 2132));
    CHECK(!host.Complete(stale, 0, 0, six, 2133) && host.Read().phase == Phase::eDisabled && !host.Read().last.available);
    CHECK(observe(Operation::eEnable, 1, -2, {}, 2134) && !host.Read().enabled);
    CHECK(observe(Operation::eEnable, 1, 0, {}, 2135));
    CHECK(observe(Operation::ePresentId, 2, -1, {}, 2136) && host.Read().phase == Phase::eFailed);
    CHECK(observe(Operation::ePresentId, 3, 0, {}, 2137));
    CHECK(observe(Operation::eStatus, 0, -5, six, 2138) && !host.Read().last.available);
    CHECK(observe(Operation::eStatus, 0, 0, {true, true, 1, 0}, 2139) && host.Read().phase == Phase::eNoFrames);
    CHECK(observe(Operation::eStatus, 0, 0, {true, true, 4, -3}, 2140) && host.Read().phase == Phase::eFailed);
    const auto late = host.Begin(Operation::eStatus, 0);
    CHECK(host.FinishInit(7, host.BeginInit(7), -1) && !host.Complete(late, 0, 0, six, 2200));
    CHECK(!host.Read().enabled && host.Read().phase == Phase::eFailed);
    const auto pending = host.BeginInit(7);
    const auto current = host.BeginInit(7);
    CHECK(!host.FinishInit(7, pending, 0) && host.FinishInit(7, current, 0));
    const auto old = host.Begin(Operation::eEnable, 1);
    host.Retire(7);
    host.DestroyFailed(-4);
    CHECK(host.Read().phase == Phase::eUncertain && !host.Complete(old, 1, 0, {}, 2220));
    CHECK(host.BeginInit(7) == 0);
    host = {};
    CHECK(host.FinishInit(8, host.BeginInit(8), 0) && !host.Complete(old, 1, 0, {}, 2250));
    CHECK(observe(Operation::eEnable, 1, 0, {}, 2260));
    CHECK(observe(Operation::ePresentId, 3, 0, {}, 2261));
    CHECK(observe(Operation::eStatus, 0, 0, four, 2262) && host.Read().phase == Phase::eActive);
    Activity selected;
    AddCandidate(selected, {});
    AddCandidate(selected, host.Read());
    CHECK(selected.generation == 8 && selected.phase == Phase::eActive);
    AddCandidate(selected, {9, 1, 0, Phase::eIdle});
    CHECK(selected.phase == Phase::eAmbiguous && !selected.enabled);
}

// hostport.1: OptiScaler's own XeFG publishes the port, also after the game's own XeFG probe came and went.
void HostPort()
{
    using xess_host_port::MayPublishHostPort;
    using xess_host_port::PortState;
    xess_host_port::IntelRecording owner, unknown;
    CHECK(owner.BeginPublic() && owner.BeginPublic());
    CHECK(!owner.Claim(false, false, false, false));
    owner.FinishPublic(false);
    CHECK(!owner.Claim(false, false, false, false));
    owner.FinishPublic(false);
    CHECK(!owner.Claim(true, false, false, false));
    CHECK(!owner.Claim(false, true, false, false));
    CHECK(!owner.Claim(false, false, true, false));
    CHECK(!owner.Claim(false, false, false, true));
    CHECK(!owner.Claimed() && owner.Claim(false, false, false, false));
    CHECK(owner.Claimed() && !owner.BeginPublic() && !owner.Claim(false, false, false, false));
    CHECK(unknown.BeginPublic());
    unknown.FinishPublic(true);
    CHECK(!unknown.Claim(false, false, false, false));
    // Nothing published yet: OptiScaler's context comes first.
    CHECK(MayPublishHostPort(PortState{}));
    // Dying Light: The Beast: the game probed XeFG (create, properties, destroy) first. Its port was restored with the
    // context; the unlock without the 2x-model site stayed on the same image.
    CHECK(MayPublishHostPort({false, false, true, true, false}));
    // A live tracked context or a published model: the caller adopts or falls back, never publishes over them.
    CHECK(!MayPublishHostPort({true, false, false, false, false}));
    CHECK(!MayPublishHostPort({true, false, true, true, false}));
    CHECK(!MayPublishHostPort({false, true, true, true, false}));
    CHECK(!MayPublishHostPort({false, true, false, false, false}));
    // The tracked route chose the 2x model: its unlock has the 2x-model site, so the host keeps the 2x model too.
    CHECK(!MayPublishHostPort({false, false, true, true, true}));
    // An unlock on another provider image.
    CHECK(!MayPublishHostPort({false, false, true, false, false}));
    CHECK(!MayPublishHostPort({false, false, true, false, true}));
}

// takeover.1: a live move of the game's swap chain: which refusals are tried again, and for how long.
void LiveMove()
{
    using namespace xess_live_move;
    // What passes by itself, and what does not.
    for (const char* reason : {"concurrent_call", "gpu_drain", "menu_busy", "menu_drawing", "chain_shared"})
        CHECK(Transient(reason));
    for (const char* reason : {"fullscreen_exclusive", "chain_desc", "waitable_forwarded", "dlssg_still_on", "resize_queues",
            "resize_failed", "resize_ignored", "xefg_create", "xell_create", "runtime_not_found", "prepare_timeout",
            "recreate_failed", ""})
        CHECK(!Transient(reason));
    CHECK(!Transient(nullptr));

    // At a Present: again at the next one, for the retry window from the first refusal.
    { const Retry r = AtPresent("concurrent_call", 0, 0); CHECK(r.again && r.waitMs == 0); }
    { const Retry r = AtPresent("gpu_drain", kRetryWindowMs - 1, 0); CHECK(r.again && r.waitMs == 0); }
    CHECK(!AtPresent("menu_busy", kRetryWindowMs, 0).again);
    CHECK(!AtPresent("menu_busy", kRetryWindowMs + 5000, 0).again);
    // One that does not pass by itself is the move's result at once.
    CHECK(!AtPresent("fullscreen_exclusive", 0, 0).again);
    CHECK(!AtPresent("xefg_create", 0, 0).again);
    CHECK(!AtPresent(nullptr, 0, 0).again);
    // A held chain costs the menu's session each try: a few tries, spaced out, inside the same window.
    { const Retry r = AtPresent("chain_shared", 0, 1); CHECK(r.again && r.waitMs == kSharedGapMs); }
    CHECK(AtPresent("chain_shared", 600, kSharedTries - 1).again);
    CHECK(!AtPresent("chain_shared", 600, kSharedTries).again);
    CHECK(!AtPresent("chain_shared", kRetryWindowMs, 1).again);
    // Every spaced try fits the window, so the count is what ends them.
    CHECK(uint64_t(kSharedTries) * kSharedGapMs < kRetryWindowMs);

    // In the game's resize: the window is nudged again, a few times in all.
    { const Retry r = InResize("menu_drawing", 1); CHECK(r.again && r.waitMs == kResizeGapMs); }
    CHECK(InResize("concurrent_call", kResizeAsks - 1).again);
    CHECK(!InResize("concurrent_call", kResizeAsks).again);
    CHECK(InResize("chain_shared", 0).again);   // the game's own resize, with no nudge before it
    CHECK(!InResize("resize_failed", 1).again);
    CHECK(!InResize("resize_queues", 0).again);
    CHECK(!InResize(nullptr, 0).again);

    // The waits stay short of the hold on the game's DLSS-G release (5 s) and long enough to be worth it.
    CHECK(kPrepareHoldMs >= 1000 && kPrepareHoldMs <= 5000);
    CHECK(kPrepareJoinMs >= 1000 && kPrepareJoinMs <= 5000);
    CHECK(kLastChainMs >= 250 && kLastChainMs <= 2000);
}
}

int main(int argc, char** argv)
{
    const std::string which = argc > 1 ? argv[1] : "all";
    if (which == "ids" || which == "all") Ids();
    if (which == "anchor" || which == "all") PresentAnchor();
    if (which == "sources" || which == "all") Sources();
    if (which == "conventions" || which == "all") Conventions();
    if (which == "generation" || which == "all") Generation();
    if (which == "rates" || which == "all") Rates();
    if (which == "dynamic" || which == "all") Dynamic();
    if (which == "queue" || which == "all") Queue();
    if (which == "wine" || which == "all") WineQueue();
    if (which == "metering" || which == "all") Metering();
    if (which == "routing" || which == "all") Routing();
    if (which == "probes" || which == "all") Probes();
    if (which == "modules" || which == "all") Modules();
    if (which == "provider" || which == "all") Provider();
    if (which == "genswap" || which == "all") GeneratorSwap();
    if (which == "livemove" || which == "all") LiveMove();
    if (which == "presentfailures" || which == "all") PresentFailuresByChain();
    if (which == "chromium" || which == "all") ChromiumHelper();
    if (which == "hostport" || which == "all") HostPort();
    if (which == "hostactivity" || which == "all") HostActivity();
    std::printf("%s: %d checks, %d failures\n", which.c_str(), gChecks, gFailures);
    return gFailures ? 1 : 0;
}
