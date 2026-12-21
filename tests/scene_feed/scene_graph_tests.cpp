#include "scene_feed/scene_graph.h"
#include "scene_feed/capture_order.h"
#include "scene_feed/layer_policy.h"
#include "scene_feed/live_policy.h"
#include <cstdio>

using namespace scene_feed;
namespace g = scene_feed::graph;
static int failures, checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::printf("line %d: %s\n", __LINE__, #expr); ++failures; } } while (0)

namespace {
using namespace live_policy;
constexpr g::Candidate pool[] = {
    {1,101,false,70,0}, {2,102,true,6,1}, {3,103,false,2000,0}, {4,104,true,64,4}
};

g::Step Temporal(g::Id id, g::Id input, g::Id output, g::Id motion, bool compute, uint32_t width = 1280)
{
    EffectRead reads[3]{};
    reads[0].id = input;
    reads[0].drawn = true;
    reads[1].id = 89;
    reads[1].drawnBefore = true;
    reads[2].id = motion;
    reads[2].drawn = true;
    for (auto& r : reads) {
        r.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        r.width = width;
        r.height = 720;
    }
    EffectWrite out{output, width, 720, DXGI_FORMAT_R16G16B16A16_FLOAT};
    return g::Describe(compute, id, reads, 3, &out, 1);
}

void Observe(g::Trace& trace, const g::Step& aa)
{
    g::Step geometry;
    geometry.depth = 1;
    geometry.Write(5);
    trace.Record(geometry);
    trace.Record(aa);
    trace.Transfer(89,6);  // history preserved separately from display
    // A busier secondary camera renders later with the nominally better vector format.
    geometry.depth = 3;
    geometry.write[0] = 9;
    trace.Record(geometry);
    trace.Record(Temporal(12, 9, 11, 4, true));
    trace.Transfer(7, 6, g::Kind::Resolve);
    trace.Transfer(8, 7);
    g::Step overlay;
    overlay.preserves = true;
    overlay.Write(8);
    trace.Record(overlay);
}

void Replay(bool compute)
{
    g::Discovery d;
    auto pass = Temporal(34,5,6,2,compute);
    for (unsigned i = 0; i < 4; ++i) {
        g::Trace recorded;
        Observe(recorded, pass);
        CHECK(!d.trace.Size());
        d.trace.Append(recorded);
        d.Finish(8, pool, std::size(pool), i);
        CHECK(d.last.visited == 5 && !d.last.incomplete);
        CHECK(d.Accepts(pass,101,102) == (i >= 1));
        CHECK(!d.Accepts(pass,103,104));
        CHECK(!d.Accepts(Temporal(35,5,6,2,compute),101,102));
        CHECK(!d.Accepts(Temporal(34,5,6,2,!compute),101,102));
        auto wrong = pass;
        wrong.read[1] = 91;
        CHECK(!d.Accepts(wrong,101,102));
    }
    CHECK(d.Depth() == 101 && d.Motion() == 102);
    CHECK(d.Layout() == Temporal(34,5,6,2,compute,1152).shape);
    Observe(d.trace,pass);
    d.trace.Transfer(89,0,g::Kind::Clear);
    d.Finish(8,pool,std::size(pool),4);
    CHECK(!d.Accepts(pass,101,102));
    Observe(d.trace, pass);
    d.trace.Record(pass);
    d.Finish(8,pool,std::size(pool),5);
    CHECK(!d.Accepts(pass,101,102));
    Observe(d.trace,pass);
    d.trace.Transfer(8,0,g::Kind::Clear);
    d.Finish(8,pool,std::size(pool),6);
    CHECK(!d.Depth() && !d.Motion() && !d.Layout());
    Observe(d.trace,pass);
    d.trace.Invalidate();
    d.Finish(8,pool,std::size(pool),7);
    CHECK(!d.Depth() && !d.Motion() && d.last.incomplete);
    for (unsigned i = 0; i <= g::kSteps; ++i) d.trace.Record(pass);
    d.Finish(6,pool,std::size(pool),8);
    CHECK(d.last.incomplete && !d.Layout());

    pass.Read(4);
    Observe(d.trace,pass);
    d.Finish(8,pool,std::size(pool),9);
    CHECK(!d.last.motion.Winner() && d.last.motion.tied);
    d.feedback.Observe(104,false,10);
    for (unsigned i = 10; i < 12; ++i) {
        Observe(d.trace,pass);
        d.Finish(8,pool,std::size(pool),i);
    }
    CHECK(d.Motion() == 102 && d.feedback.Rejected(104,11));
    CHECK(!d.feedback.Rejected(104,130));
    d.feedback.Observe(102,true,130);
    Observe(d.trace,pass);
    d.Finish(8,pool,std::size(pool),131);
    CHECK(d.Motion() == 102);
    Observe(d.trace,pass);
    d.Finish(8,pool,std::size(pool),370);
    CHECK(d.last.motion.tied && !d.Motion());
    DepthPicker picker;
    DepthUse picks[] = {{101,70},{103,2000}};
    CHECK(picker.Update(picks,2) == 103);
    CHECK(picker.Update(picks,2,d.Depth()) == 101);
}

void Cache()
{
    Hypothesis hypotheses[kMaxHypotheses]{};
    const uint32_t count = BuildHypotheses(DXGI_FORMAT_R16G16_FLOAT,hypotheses);
    Audit a,b;
    a.Start(count,hypotheses);
    a.Hint(3);
    b.Start(count,hypotheses);
    b.Hint(2);
    AuditPair pair{};
    pair.samples = 4096;
    pair.still = 65536;
    for (auto& w : pair.warped) w = 64000;
    pair.warped[3] = 100;
    for (int i = 0; i < 4; ++i) {
        CHECK(a.State() == AuditState::eLearning);
        a.Add(pair);
        b.Add(pair);
    }
    CHECK(a.State() == AuditState::eProven && a.Best() == 3);
    CHECK(b.State() == AuditState::eLearning);
    for (unsigned i = 4; i < kMinAuditPairs; ++i) b.Add(pair);
    CHECK(b.State() == AuditState::eProven && b.Best() == 3);
}
}

static void QueuesAndLayouts()
{
    using namespace scene_feed::order;
    Order graph;
    const auto write = graph.Begin(1);
    CHECK(!graph.Finished(write));
    CHECK(!graph.Ordered(2, write));
    CHECK(graph.Snapshot(1).queue == kInvalid);
    graph.Complete(write);
    CHECK(graph.Finished(write));
    CHECK(graph.Ordered(1, write));
    CHECK(!graph.Published(0, 6));
    CHECK(graph.Signal(0,6,write,3));
    CHECK(graph.Published(0,6));
    CHECK(!graph.Wait(2,0,5) && !graph.Wait(2,0,7));
    CHECK(!graph.Ordered(2,write));
    CHECK(graph.Wait(2,0,6) && graph.Ordered(2,write));
    const auto consume = graph.Begin(2);
    graph.Complete(consume);
    CHECK(graph.Signal(1,1,consume,0) && graph.Wait(3,1,1));
    CHECK(graph.Ordered(3,write) && graph.Ordered(3,consume));
    const auto again = graph.Begin(1);
    graph.Complete(again);
    CHECK(!graph.Ordered(2,again) && !graph.Ordered(3,again));
    CHECK(!graph.Signal(0,6,again,5));
    CHECK(!graph.Wait(2,0,6) && !graph.Ordered(3,write));
    CHECK(!graph.Signal(1,2,again,1));
    CHECK(!graph.Signal(2,1,again,1));
    CHECK(!graph.Signal(3,4,write,0));
    CHECK(!graph.Ordered(kQueues,write) && !graph.Wait(0,kFences,1));
    CHECK(graph.Signal(4,2,again,1) && graph.Wait(2,4,2));
    graph.Reject(4);
    CHECK(!graph.Ordered(2,again) && graph.Ordered(1,again));
    const auto a = graph.Begin(5), b = graph.Begin(5);
    CHECK(!graph.Reliable(a) && !graph.Reliable(b));
    graph.Complete(b);
    CHECK(!graph.Finished(b));
    graph.Complete(a);
    CHECK(!graph.Finished(b) && !graph.Ordered(5,a) && !graph.Ordered(5,b));
    CHECK(graph.Signal(5,1,graph.Snapshot(5),0) && graph.Wait(6,5,1));
    CHECK(!graph.Ordered(6,a) && !graph.Ordered(6,b));
    const auto fresh = graph.Begin(5);
    graph.Complete(fresh);
    CHECK(graph.Finished(fresh) && graph.Ordered(5,fresh) && !graph.Ordered(6,fresh));
    CHECK(graph.Signal(5,2,fresh,1) && graph.Wait(6,5,2));
    CHECK(graph.Ordered(6,fresh) && !graph.Ordered(6,a) && !graph.Ordered(6,b));
    CHECK(graph.Ordered(1,again));
    CHECK(IncludesBase({0,0,0,0,0,0}) && IncludesBase({UINT32_MAX,0,0,0,0,0}));
    CHECK(IncludesBase({0,3,0,2,0,1}) && !IncludesBase({1,0,0,0,0,0}));
    CHECK(!IncludesBase({0,1,1,1,0,1}) && !IncludesBase({0,1,0,1,1,1}));
    CHECK(!DirectLayout(D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON));
    constexpr auto layout = D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE;
    auto in = ForCopy(nullptr,layout,false), out = ForCopy(nullptr,layout,true);
    CHECK(in.LayoutBefore == layout && out.LayoutAfter == layout && in.LayoutAfter == out.LayoutBefore);
    CHECK(in.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS && in.AccessAfter == D3D12_BARRIER_ACCESS_COPY_SOURCE);
    CHECK(in.AccessAfter == out.AccessBefore && in.SyncAfter == out.SyncBefore && IncludesBase(out.Subresources));
    CHECK(Layout::Read(out).Complete() && DirectLayout(layout));
    auto single = ForCopy(nullptr,layout,false,2,3);
    CHECK(Includes(single.Subresources,2,3,4) && !IncludesBase(single.Subresources));
    CHECK(!Includes(single.Subresources,2,2,4) && !Includes(single.Subresources,1,3,4));
    CHECK(Includes({14,0,0,0,0,0},2,3,4) && !Includes({14,0,0,0,0,0},2,1,4));
    CHECK(Includes({1,2,1,3,0,1},2,3,4) && !Includes({1,2,1,3,1,1},2,3,4));
    CHECK(!Includes({1,2,1,3,0,1},2,4,4) && !Includes({1,2,1,3,0,1},2,3,2));
    out.SyncAfter = D3D12_BARRIER_SYNC_SPLIT;
    CHECK(!Layout::Read(out).Complete());
    out.SyncAfter = D3D12_BARRIER_SYNC_NONE;
    out.Flags = D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
    CHECK(Layout::Read(out).discard);
}

static void CompareScenes()
{
    using namespace live_policy;
    g::Discovery d;
    CHECK(d.Alternative(pool,4,true,102,1) == 104);
    d.feedback.Observe(104,true,2);
    CHECK(d.Preferred(true,10) == 104 && d.Alternative(pool,4,true,104,10) == 0);
    d.last.linked[0] = 102;
    d.last.linkedCount = 1;
    d.last.motion.score = 100;
    CHECK(d.Alternative(pool,4,false,101,10) == 103);
    CHECK(d.Preferred(true,10) == 0 && d.Alternative(pool,4,true,102,10) == 0);
    d.feedback.Observe(104,false,10);
    CHECK(d.feedback.Rejected(104,15));
    d.last = {};
    CHECK(d.Alternative(pool,4,true,102,15) == 0 && d.Alternative(pool,4,true,102,150) == 104);
    CHECK(!d.Alternative(pool,4,true,102,152));

    AuditPair main{}, side{};
    side.alternative = true;
    main.depthKey = 101; side.depthKey = 103;
    main.velocityKey = 102; side.velocityKey = 104;
    side.velocityFormat = DXGI_FORMAT_R16G16_FLOAT;
    side.velocityWidth = 1600; side.velocityHeight = 900;
    side.orient.edges[0] = side.orient.edges[1] = main.orient.edges[0] = main.orient.edges[1] = 512;
    main.orient.steps[0] = main.orient.steps[1] = side.orient.steps[1] = 4096;
    side.orient.steps[0] = 40000;
    side.samples = main.samples = 4096;
    side.still = main.still = 65536;
    for (auto& cost : side.warped) cost = side.still;
    for (auto& cost : main.warped) cost = main.still;
    side.warped[4] = 200;
    ResourceAudit voting;
    Hypothesis h[kMaxHypotheses]{};
    Audit active;
    active.Start(BuildHypotheses(side.velocityFormat,h),h);
    for (unsigned i = 1; i <= kMinAuditPairs; ++i) {
        active.Add(main);
        CHECK(voting.Depth(main,side) == (i < kMinAuditPairs ? 0u : 103u));
        CHECK(voting.Motion(active,main,side,17,i) == (i < kMinAuditPairs ? 0u : 104u));
    }
    CHECK(!voting.Take(104,1599,900,side.velocityFormat,17,13,active));
    CHECK(!voting.Take(104,1600,900,side.velocityFormat,18,13,active));
    auto expired = voting;
    CHECK(!expired.Take(104,1600,900,side.velocityFormat,17,50,active));
    CHECK(!expired.Take(104,1600,900,side.velocityFormat,17,2,active));
    for (unsigned i = 1; i <= kMinAuditPairs; ++i)
        CHECK(expired.Motion(active,main,side,17,50+i) == (i < kMinAuditPairs ? 0u : 104u));
    const auto key = ReadingSignature(1,12,DXGI_FORMAT_R32_FLOAT,true,false);
    CHECK(key == ReadingSignature(1,12,DXGI_FORMAT_R32_FLOAT,true,false));
    CHECK(key != ReadingSignature(2,12,DXGI_FORMAT_R32_FLOAT,true,false));
    CHECK(key != ReadingSignature(1,0,DXGI_FORMAT_R32_FLOAT,true,false));
    CHECK(key != ReadingSignature(1,13,DXGI_FORMAT_R32_FLOAT,true,false));
    CHECK(key != ReadingSignature(1,12,DXGI_FORMAT_R16_FLOAT,true,false));
    CHECK(key != ReadingSignature(1,12,DXGI_FORMAT_R32_FLOAT,false,false));
    CHECK(key != ReadingSignature(1,12,DXGI_FORMAT_R32_FLOAT,true,true));
    CHECK(voting.Take(104,1600,900,side.velocityFormat,17,13,active));
    CHECK(active.State() == AuditState::eProven && active.Best() == 4);
    CHECK(!voting.Take(104,1600,900,side.velocityFormat,17,13,active));
    main.orient = side.orient;
    ResourceAudit tie;
    for (unsigned i = 0; i < kMinAuditPairs + 1; ++i) {
        CHECK(!tie.Depth(main,side));
        CHECK(!tie.Motion(active,main,side,1,i));
    }
}

void ScreenLayers()
{
    using namespace layers;
    Sequence boundary{};
    CHECK(boundary.Observe(11,Draw::Alpha,6,1) == Step::Cancel);
    boundary.Scene(11);
    CHECK(boundary.Observe(11,Draw::Alpha,3,1) == Step::Cancel);
    boundary.Observe(11,Draw::Opaque,3,1);
    CHECK(boundary.Observe(11,Draw::Alpha,12,1) == Step::Save);
    CHECK(!boundary.Complete(11));
    boundary.saved = true;
    CHECK(boundary.Observe(11,Draw::Alpha,6,8) == Step::Continue);
    CHECK(boundary.Complete(11) && !boundary.Complete(12));
    CHECK(boundary.Observe(11,Draw::Unknown,6,1) == Step::Cancel && !boundary.Complete(11));
    CHECK(Storage(DXGI_FORMAT_R8G8B8A8_TYPELESS) == DXGI_FORMAT_UNKNOWN);
    Proof proof;
    std::array<uint32_t,kPoints> grid{};
    auto paint = [&](uint32_t n,uint32_t start,uint32_t count,uint32_t luma) {
        grid.fill(luma & 255u);
        for (uint32_t i = 0; i < count; ++i) grid[start+i] |= 0x80000000u;
        return proof.Add(grid.data(),n);
    };
    for (unsigned i = 1; i < 8; ++i) CHECK(!paint(i,4,50,128)); // no movement
    for (unsigned i = 8; i < 13; ++i) CHECK(paint(i,4,50,10*i) == (i >= 10));
    CHECK(!paint(13,80,50,130));
    for (unsigned i = 14; i < 20; ++i) CHECK(!paint(i,0,kPoints,10*i));
    for (unsigned i = 20; i < 25; ++i) CHECK(paint(i,4,50,10*i) == (i >= 23));
    CHECK(!proof.Ready(23) && proof.Ready(25) && !proof.Ready(37));
    CHECK(!paint(38,4,50,40));
    proof.Reset();
    CHECK(!proof.Ready(38));
    CHECK(!proof.Count(50,51,51,400,39));
    CHECK(!proof.Count(kPoints+1,0,0,0,40));
    CHECK(!proof.Count(300,200,300,kPoints,41));
}

void Viewports()
{
    WindowVotes windows;
    const auto a = WindowVotes::Pack(91.75f,50.25f,320,180);
    const auto b = WindowVotes::Pack(0,0,640,360);
    CHECK(!WindowVotes::Pack(-1,0,320,180));
    CHECK(!WindowVotes::Pack(0,0,16385,4096));
    windows.Add(a,11);
    CHECK(!windows.Resolve(640,360).part);
    windows.Add(a,1);
    windows.Add(b,3);
    const auto region = windows.Resolve(640,360);
    CHECK(region.part && region.x == 92 && region.y == 50 && region.width == 320 && region.height == 180);
    CHECK(!windows.Resolve(400,225).part);
    windows.Add(0,1);
    CHECK(!windows.Resolve(640,360).part);
    windows = {};
    windows.Add(a,24);
    windows.Add(b,24);
    CHECK(!windows.Resolve(640,360).part);
    windows = {};
    windows.Add(WindowVotes::Pack(12,18,640,360),64);
    CHECK(!windows.Resolve(640,360).part);
}

void PresentedOutput()
{
    g::Discovery d;
    auto pass = Temporal(34,5,6,2,true);
    pass.Write(13);
    const auto submit = [&](unsigned frame, g::Id display, bool ambiguous = false) {
        g::Step draw;
        draw.depth = 1;
        draw.Write(5);
        d.trace.Record(draw);
        d.trace.Record(pass);
        d.trace.Transfer(89,6);
        g::Step finish;
        finish.Read(display);
        if (ambiguous) finish.Read(6);
        finish.Write(8);
        d.trace.Record(finish);
        d.Finish(8,pool,std::size(pool),frame);
    };
    submit(1,13);
    submit(2,13);
    CHECK(d.Accepts(pass,101,102) && d.last.displayedSlot == 1);
    submit(3,6);
    CHECK(!d.Accepts(pass,101,102));
    submit(4,6);
    CHECK(d.Accepts(pass,101,102) && d.last.displayedSlot == 0);
    submit(5,13,true);
    submit(6,13,true);
    CHECK(!d.Layout() && d.last.displayedSlot == g::kWrites);
}

void ReboundGeometry()
{
    g::Trace trace;
    g::Step mesh;
    mesh.depth = 1;
    mesh.preserves = true;
    mesh.Write(5);
    mesh.Write(2);
    for (unsigned i = 0; i < g::kSteps * 8; ++i) {
        mesh.kind = (i & 1) ? g::Kind::Geometry : g::Kind::Pixel;
        mesh.pipeline = i + 1;
        trace.Record(mesh);
    }
    CHECK(!trace.Incomplete() && trace.Size() == 1);
    mesh.depth = 3;
    trace.Record(mesh);
    mesh.write[1] = 4;
    trace.Record(mesh);
    trace.Transfer(5,0,g::Kind::Clear);
    trace.Record(mesh);
    CHECK(trace.Size() == 5);
    mesh.Read(11);
    trace.Record(mesh);
    trace.Record(mesh);
    CHECK(trace.Size() == 7);
    mesh.reads = 0;
    mesh.clipped = true;
    trace.Record(mesh);
    CHECK(trace.Size() == 8);
    g::Feedback feedback;
    CHECK(trace.Resolve(5, pool, std::size(pool), feedback, 1).incomplete);
}

int main()
{
    PresentedOutput();
    ReboundGeometry();
    Viewports();
    ScreenLayers();
    CompareScenes();
    QueuesAndLayouts();
    Replay(false);
    Replay(true);
    Cache();
    std::printf("Generic scene graph: %d checks, %d failed (pixel, compute, secondary view, history, copies, resolve, clear, overflow, cache, queues and enhanced barriers)\n",
        checks, failures);
    return failures != 0;
}
