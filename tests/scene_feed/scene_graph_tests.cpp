#include "scene_feed/scene_graph.h"
#include "scene_feed/capture_order.h"
#include "scene_feed/layer_policy.h"
#include "scene_feed/live_policy.h"
#include "scene_feed/view_table.h"
#include <cstring>
#include <cstdio>
#include <initializer_list>
#include <memory>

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

// choicehold.1: a proof that stands keeps its texture in use for as long as it does. It neither holds a texture against the pass
// found, nor keeps others from being compared with it.
void StandingProof()
{
    g::Discovery d;
    d.feedback.Observe(104,true,10);
    CHECK(d.Preferred(true,249) == 104 && !d.Preferred(true,250));   // the proof alone, as before
    for (uint64_t frame = 11; frame <= 2000; ++frame) {
        d.Stands(104,frame);
        CHECK(d.Preferred(true,frame) == 104);
    }
    CHECK(d.Preferred(true,2239) == 104 && !d.Preferred(true,2240));
    // Compared with others again once its proof is 240 frames old, whether it stands or not.
    CHECK(!d.Alternative(pool,4,true,104,128) && d.Alternative(pool,4,true,104,320) == 102);
    // The word of a texture that was not the one proven last says nothing.
    d.Stands(102,3000);
    CHECK(!d.Preferred(true,3000));
    // Back after a long time: the proof still stands.
    d.Stands(104,5000);
    CHECK(d.Preferred(true,5000) == 104);
    // Another is proven: the one before has no say any more.
    d.feedback.Observe(102,true,5001);
    d.Stands(104,5002);
    CHECK(d.Preferred(true,5002) == 102 && !d.Preferred(true,5241));
    // Rejected: nor has it then.
    d.feedback.Observe(104,true,6000);
    d.Stands(104,6001);
    d.feedback.Observe(104,false,6002);
    d.Stands(104,6003);
    CHECK(!d.Preferred(true,6003));

    // The anti-aliasing found reads others (102), and the proven ones (104) only lead to the screen by another way: the pass gets
    // its own once the proof is 240 frames old, however long that stands.
    g::Discovery followed;
    const auto frame = [&followed](uint64_t number) {
        g::Step geometry, blur;
        geometry.depth = 1;
        geometry.Write(5);
        followed.trace.Record(geometry);
        blur.kind = g::Kind::Pixel;
        blur.preserves = true;
        blur.Read(4);
        blur.Write(5);
        followed.trace.Record(blur);
        followed.trace.Record(Temporal(34,5,6,2,true));
        followed.trace.Transfer(89,6);
        followed.trace.Transfer(8,6);
        followed.Finish(8,pool,std::size(pool),number);
    };
    for (uint64_t number = 0; number < 4; ++number) frame(number);
    CHECK(followed.Motion() == 102 && followed.last.Linked(104) && !followed.MotionFits(104));
    followed.feedback.Observe(104,true,4);
    for (uint64_t number = 5; number < 300; ++number) {
        followed.Stands(104,number);
        frame(number);
        CHECK(followed.Preferred(true,number) == (number < 244 ? 104u : 102u));
    }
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
    CHECK(graph.Signal(0,6,graph.Here(1),3));
    CHECK(graph.Published(0,6));
    CHECK(!graph.Wait(2,0,5) && !graph.Wait(2,0,7));
    CHECK(!graph.Ordered(2,write));
    CHECK(graph.Wait(2,0,6) && graph.Ordered(2,write));
    const auto consume = graph.Begin(2);
    graph.Complete(consume);
    CHECK(graph.Signal(1,1,graph.Here(2),0) && graph.Wait(3,1,1));
    CHECK(graph.Ordered(3,write) && graph.Ordered(3,consume));
    const auto again = graph.Begin(1);
    graph.Complete(again);
    CHECK(!graph.Ordered(2,again) && !graph.Ordered(3,again));
    // The same value again is no news, and nothing of what the first one said is lost.
    CHECK(graph.Signal(0,6,graph.Here(1),5) && graph.Signal(0,6,graph.Here(1),6) && graph.Why(0) == Refusal::eNone);
    CHECK(graph.Wait(2,0,6) && graph.Ordered(3,write) && !graph.Ordered(2,again));
    CHECK(!graph.Signal(0,8,graph.Here(1),7) && graph.Why(0) == Refusal::eElsewhere);
    CHECK(!graph.Wait(2,0,6) && !graph.Ordered(3,write));
    CHECK(!graph.Signal(1,2,graph.Here(1),1) && graph.Why(1) == Refusal::eTwoQueues);
    CHECK(!graph.Signal(2,1,graph.Here(1),1) && graph.Why(2) == Refusal::eRewound);
    CHECK(!graph.Signal(3,4,graph.Here(kQueues),0) && graph.Why(3) == Refusal::eNoQueue);
    CHECK(!graph.Ordered(kQueues,write) && !graph.Wait(0,kFences,1));
    CHECK(graph.Signal(4,2,graph.Here(1),1) && graph.Wait(2,4,2));
    graph.Reject(4);
    CHECK(!graph.Ordered(2,again) && graph.Ordered(1,again));
    const auto a = graph.Begin(5), b = graph.Begin(5);
    CHECK(!graph.Reliable(a) && !graph.Reliable(b));
    graph.Complete(b);
    CHECK(!graph.Finished(b));
    graph.Complete(a);
    CHECK(!graph.Finished(b) && !graph.Ordered(5,a) && !graph.Ordered(5,b));
    CHECK(graph.Signal(5,1,graph.Here(5),0) && graph.Wait(6,5,1));
    CHECK(!graph.Ordered(6,a) && !graph.Ordered(6,b));
    const auto fresh = graph.Begin(5);
    graph.Complete(fresh);
    CHECK(graph.Finished(fresh) && graph.Ordered(5,fresh) && !graph.Ordered(6,fresh));
    CHECK(graph.Signal(5,2,graph.Here(5),1) && graph.Wait(6,5,2));
    CHECK(graph.Ordered(6,fresh) && !graph.Ordered(6,a) && !graph.Ordered(6,b));
    CHECK(graph.Ordered(1,again));

    // V1.8.1, one texture's order: only the calls that used it matter.
    Order calls;
    const auto scene = calls.Begin(0);
    CHECK(calls.Inside(0,scene.value,scene.value) && !calls.Follows(0,scene,scene.value));
    calls.Complete(scene);
    CHECK(calls.Follows(0,scene,scene.value) && !calls.Follows(1,scene,scene.value));
    // Two later calls overlap without it: still known, where the whole queue's order is not.
    const auto ours = calls.Begin(0), theirs = calls.Begin(0);
    CHECK(!calls.Reliable(scene) && calls.Follows(0,scene,scene.value));
    // A call that uses it goes in while another that did is inside: unknown until both are out.
    CHECK(!calls.Follows(0,ours,ours.value) && !calls.Follows(0,theirs,ours.value));
    calls.Complete(theirs);
    CHECK(calls.Follows(0,theirs,theirs.value) && !calls.Follows(0,theirs,ours.value));
    calls.Complete(ours);
    CHECK(calls.Follows(0,theirs,ours.value) && !calls.Inside(0,1,theirs.value));
    // Another queue still needs a fence.
    CHECK(calls.Signal(0,1,calls.Here(0),0) && calls.Wait(1,0,1) && calls.Follows(1,scene,scene.value));
    CHECK(!calls.Follows(kQueues,scene,scene.value) && !calls.Follows(0,Ticket{},0));
    // A queue told to wait for a signal that is not the latest any more, and one told before the signal is made.
    {
        static Order queues;   // too large to put many of them on the stack
        constexpr uint64_t kept = Order::kMarks, all = kept + 2;
        Ticket work[all + 1];
        for (uint64_t i = 1; i <= all; ++i) {
            work[i] = queues.Begin(3);
            queues.Complete(work[i]);
            CHECK(queues.Signal(9,i * 10,queues.Here(3),0));
        }
        // The first two signals are kept no longer. A value between two signals stands for the one before it.
        CHECK(queues.Published(9,30) && queues.Published(9,45) && !queues.Published(9,20) && !queues.Published(9,all * 10 + 1));
        CHECK(queues.Wait(4,9,45) && queues.Follows(4,work[4],work[4].value) && !queues.Follows(4,work[5],work[5].value));
        CHECK(!queues.Wait(5,9,20) && !queues.Wait(5,9,1000));
        queues.Await(5,9,20);   // reached by a signal no longer kept: never evidence
        queues.Await(5,9,1000);
        CHECK(!queues.Follows(5,work[1],work[1].value));
        const auto late = queues.Begin(3);
        queues.Complete(late);
        CHECK(!queues.Follows(5,late,late.value) && queues.Signal(9,1000,queues.Here(3),0) && queues.Follows(5,late,late.value));
        queues.Await(6,9,1010);
        queues.Reject(9);
        CHECK(queues.Refused() == 1 && queues.Why(9) == Refusal::eCpu && !queues.Published(9,1000) && !queues.Follows(5,late,late.value));
        queues.Reset();
        CHECK(!queues.Refused() && !queues.Follows(3,late,late.value));

        // A signal and a wait while another thread's call is inside on the same queue. They used to refuse the fence for
        // good. The signal stands for what had returned, not for the open call nor for one that returned after it went in.
        const auto done = queues.Begin(3), open = queues.Begin(3), after = queues.Begin(3);
        queues.Complete(done);
        queues.Complete(after);
        CHECK(queues.Signal(8,1,queues.Here(3),0) && !queues.Refused());
        const auto busy = queues.Begin(4);
        CHECK(queues.Wait(4,8,1) && queues.Follows(4,done,done.value));
        CHECK(!queues.Follows(4,open,open.value) && !queues.Follows(4,after,after.value));
        queues.Complete(open);
        queues.Complete(busy);
        CHECK(!queues.Follows(4,after,after.value) && queues.Signal(8,2,queues.Here(3),1) && queues.Wait(4,8,2));
        CHECK(queues.Follows(4,after,after.value) && queues.Follows(4,open,open.value));
        // One signal seen twice, as through a layer that passes it on later: the second sighting comes after newer signals
        // and after calls the signal did not wait for. Neither refuses the fence, nor adds those calls to it.
        const auto early = queues.Begin(6);
        queues.Complete(early);
        const auto held = queues.Here(6);
        CHECK(queues.Signal(7,1,held,0));
        const auto next = queues.Begin(6);
        queues.Complete(next);
        CHECK(queues.Signal(7,2,queues.Here(6),0) && queues.Signal(7,1,queues.Here(6),0) && !queues.Refused());
        CHECK(queues.Wait(8,7,1) && queues.Follows(8,early,early.value) && !queues.Follows(8,next,next.value));
        CHECK(queues.Wait(8,7,2) && queues.Follows(8,next,next.value));
        // Passed on before the game's own call was noted, with a call of another thread's in between: the earlier view counts.
        const auto entered = queues.Here(6);
        const auto between = queues.Begin(6);
        queues.Complete(between);
        CHECK(queues.Signal(7,3,queues.Here(6),2) && queues.Signal(7,3,entered,2) && queues.Wait(9,7,3));
        CHECK(queues.Follows(9,next,next.value) && !queues.Follows(9,between,between.value));
        // Values used over again, frame after frame: a wait may be let go by the first round, so only that one counts.
        CHECK(queues.Signal(7,1,queues.Here(6),3) && queues.Wait(10,7,2) && !queues.Follows(10,between,between.value) && !queues.Refused());
        // More calls at once than are kept: nothing of that queue is known to have returned.
        Ticket crowd[10];
        for (auto& call : crowd) call = queues.Begin(3);
        CHECK(!queues.Here(3).seen[3] && queues.Here(3).queue == 3 && queues.Here(kQueues).queue == kInvalid);
        for (const auto& call : crowd) queues.Complete(call);
        CHECK(queues.Here(3).seen[3] == crowd[9].value);
        // The fence has a value nobody was seen to signal.
        CHECK(!queues.Signal(8,9,queues.Here(3),5) && queues.Why(8) == Refusal::eElsewhere);
        CHECK(std::strcmp(RefusalName(queues.Why(8)), RefusalName(Refusal::eNone)) != 0);
    }
    // V1.8.1, Unreal Engine 5: the compute queue (3) reads the depth while the direct one (0) goes on reading it, with no
    // fence between the two reads. Only what comes after both, once a fence says so, may move the texture.
    {
        static Order queues;
        queues.Reset();
        Readers depth;
        CHECK(depth.Ahead(queues,0) == kInvalid && !depth.Mask());
        const auto drawn = queues.Begin(0);
        queues.Complete(drawn);
        CHECK(queues.Signal(0,1,queues.Here(0),0) && queues.Wait(3,0,1));
        const auto compute = queues.Begin(3);
        depth.Note(queues,compute);
        CHECK(depth.Ahead(queues,0) == 3u);
        queues.Complete(compute);
        const auto direct = queues.Begin(0);
        depth.Note(queues,direct);
        depth.Note(queues,direct);
        queues.Complete(direct);
        CHECK(depth.Mask() == 9u && depth.Ahead(queues,0) == 3u && queues.Follows(0,drawn,drawn.value));
        CHECK(queues.Signal(1,1,queues.Here(3),0) && depth.Ahead(queues,0) == 3u);
        CHECK(queues.Wait(0,1,1) && depth.Ahead(queues,0) == kInvalid);
        // Two calls that read it overlap: both have to be out.
        const auto one = queues.Begin(0), two = queues.Begin(0);
        depth.Note(queues,one);
        depth.Note(queues,two);
        queues.Complete(two);
        CHECK(depth.Ahead(queues,0) == 0u);
        queues.Complete(one);
        CHECK(depth.Ahead(queues,0) == kInvalid);
        depth.Note(queues,Ticket{});
        CHECK(depth.Mask() == 9u);
    }

    // More calls at once than are kept: any may be inside, until none is.
    Ticket many[10];
    for (auto& call : many) call = calls.Begin(2);
    CHECK(calls.Inside(2,1,1) && calls.Inside(2,100,100));
    calls.Complete(many[0]);
    CHECK(calls.Inside(2,1,1));
    for (int i = 1; i < 10; ++i) calls.Complete(many[i]);
    CHECK(!calls.Inside(2,1,10) && calls.Follows(2,many[9],many[0].value));

    // V1.8.1: two groups of steps in either order, unless they share a picture one of them writes.
    {
        using namespace scene_feed;
        graph::Trace trace;
        const auto step = [&](graph::Id read, graph::Id write, graph::Id depth = 0) {
            graph::Step s;
            s.kind = graph::Kind::Pixel;
            s.Read(read);
            s.Write(write);
            s.depth = depth;
            trace.Record(s);
        };
        step(0x1000,0x2000,0x9000);
        step(0x2000,0x3000);
        step(0x5000,0x6000);
        step(0x1000,0x7000);
        step(0x3000,0x8000);
        step(0x5000,0xA000,0x9000);
        CHECK(trace.Size() == 6);
        CHECK(!trace.Depends(0,2,2,3) && !trace.Depends(0,2,3,4) && !trace.Depends(0,0,0,6));
        CHECK(trace.Depends(0,2,4,5) && trace.Depends(4,5,0,2) && trace.Depends(0,1,5,6));
        CHECK(trace.Depends(0,2,4,7));
        trace.Invalidate("overlap");
        trace.Invalidate("aliasing");
        CHECK(trace.Depends(0,2,2,3) && !std::strcmp(trace.Why(),"overlap"));
        trace.Reset();
        CHECK(!trace.Incomplete() && !*trace.Why());
    }

    // Memory: known to be apart, or nothing is said.
    int one = 0, two = 0;
    CHECK(Apart({&one,0,64},{&one,64,64}) && Apart({&one,64,64},{&one,0,64}) && Apart({&one,0,64},{&two,0,64}));
    CHECK(!Apart({&one,0,65},{&one,64,64}) && !Apart({&one,64,64},{&one,0,65}) && !Apart({&one,8,8},{&one,0,64}));
    CHECK(!Apart({&one,0,64},{}) && !Apart({},{&one,0,64}) && !Apart({},{}) && !Apart({&one,0,0},{&two,0,64}));
    const Placement committed{nullptr,0,0,true};
    CHECK(committed.Known() && Apart(committed,{}) && Apart({},committed) && Apart(committed,{&one,0,64}));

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
    // apartlayer.1: which of the pictures the last pass joins is the interface.
    uint32_t score = 0;
    for (uint32_t i = 0; i < kSureApart; ++i) score = Apartness(score,{16,2,0,true});
    CHECK(score == kSureApart);
    CHECK(Apartness(score,{0,0,0,true}) == score);            // it is hidden
    CHECK(Apartness(score,{20,0,1,true}) == score);           // a menu with a background of its own
    CHECK(Apartness(score,{16,2,0,false}) == score - 1);      // nobody clears it: a scene with things laid over it
    CHECK(Apartness(score,{16,400,0,true}) == score - 1);     // a scene drawn there
    CHECK(Apartness(0,{0,0,1,true}) == 0 && Apartness(0,{3,0,0,false}) == 0 && Apartness(30,{16,0,0,true}) == 30);
    Proof proof;
    std::array<uint32_t,kPoints> grid{};
    auto paint = [&](uint32_t n,uint32_t start,uint32_t count,uint32_t luma) {
        grid.fill(luma & 255u);
        for (uint32_t i = 0; i < count; ++i) grid[start+i] |= 0x80000000u;
        return proof.Add(grid.data(),n);
    };
    for (unsigned i = 1; i < 8; ++i) CHECK(!paint(i,4,50,128)); // no movement
    for (unsigned i = 8; i < 13; ++i) CHECK(paint(i,4,50,10*i) == (i >= 10));
    CHECK(paint(13,80,50,130));   // a part of it slides
    for (unsigned i = 14; i < 20; ++i) CHECK(!paint(i,0,kPoints,10*i));
    for (unsigned i = 20; i < 25; ++i) CHECK(paint(i,4,50,10*i) == (i >= 23));
    CHECK(!proof.Ready(23) && proof.Ready(25) && !proof.Ready(37));
    CHECK(!paint(38,4,50,40));
    proof.Reset();
    CHECK(!proof.Ready(38));
    CHECK(!proof.Count(50,51,51,400,39));
    CHECK(!proof.Count(kPoints+1,0,0,0,40));
    CHECK(!proof.Count(300,200,300,kPoints,41));
    // offscreenhud.1: an interface that comes and goes. While nothing is over the picture it is its own clean one, and when the
    // interface is there again the proof goes on; what spreads over the whole picture then still ends it.
    Proof shy;
    CHECK(!shy.Count(0,0,0,0,1) && !shy.Count(0,0,0,500,2) && shy.Count(1,0,0,500,3) && shy.Count(0,0,1,500,4));
    CHECK(shy.Count(50,0,0,500,5) && shy.Count(50,50,50,500,6) && shy.Count(0,0,50,500,7));
    CHECK(!shy.Count(kPoints,0,0,0,8) && !shy.Count(50,50,kPoints,0,9));
    Proof moves;
    for (uint64_t i = 1; i <= 4; ++i) moves.Count(0,0,0,500,i);
    CHECK(moves.Count(50,0,0,500,5));
    // steadylayer.1: something that slides in is let go by for 16 frames, and what never stays where it is is no interface.
    for (uint64_t i = 6; i < 22; ++i) CHECK(moves.Count(50,2,50,500,i));
    CHECK(!moves.Count(50,2,50,500,22) && !moves.Count(50,2,50,500,23));
    Proof slides;
    for (uint64_t i = 1; i <= 5; ++i) slides.Count(50,i > 1 ? 50 : 0,i > 1 ? 50 : 0,500,i);
    CHECK(slides.Ready(5));
    for (uint64_t i = 6; i < 46; ++i) CHECK(slides.Count(50,i % 2 ? 50 : 2,50,500,i));   // half the time it stands
    CHECK(!slides.Count(kPoints,50,50,0,46));                                              // over all of the picture it is none
    Proof never;
    for (uint64_t i = 1; i < 30; ++i) CHECK(!never.Count(50,2,i > 1 ? 50 : 2,500,i));

    // Which texture a full-screen draw makes its picture from, on a screen of 3840 x 2160.
    constexpr auto light = DXGI_FORMAT_R16G16B16A16_FLOAT;
    constexpr auto plain = DXGI_FORMAT_R8G8B8A8_UNORM;
    const auto from = [](std::initializer_list<Read> reads) { return Picture(reads.begin(),uint32_t(reads.size()),3840,2160); };
    CHECK(from({}) == kNoPicture && from({{1,512,512,plain},{2,960,540,light}}) == kNoPicture);
    CHECK(from({{1,512,512,plain},{2,3840,2160,light}}) == 1 && from({{1,1920,1080,plain}}) == 0);
    CHECK(from({{1,1920,1080,light},{2,3840,2160,light},{3,960,540,light}}) == 1);             // with its bloom
    CHECK(from({{1,3840,2160,light},{2,3840,2160,plain}}) == kSeveralPictures);                  // the interface beside the scene
    CHECK(from({{1,1920,1080,light},{2,3840,2160,plain}}) == kSeveralPictures);
    CHECK(from({{1,3840,2160,light},{2,3840,2160,light}}) == kSeveralPictures);
    Offscreen texture;
    CHECK(texture.Whole() && !texture.Kept());                                                    // written without a draw
    CHECK(texture.Draw(false) == Step::Ignore && !texture.Whole());                              // a scene drawn there itself
    CHECK(texture.Draw(true) == Step::Cancel && texture.Whole() && !texture.Kept());
    CHECK(texture.Draw(false) == Step::Save && !texture.Whole() && !texture.Kept());
    texture.saved = true;
    CHECK(texture.Draw(false) == Step::Continue && texture.Kept());
    CHECK(texture.Draw(true) == Step::Cancel && texture.Whole() && !texture.Kept());
    texture.id = 7;
    texture.Draw(false);
    texture.Clear();
    CHECK(texture.Whole() && texture.id == 7);

    // offscreenhud.2: the same frame out of several lists, in the order they run.
    const auto list = [](bool picture, uint32_t over, bool saved) {
        ListShare share;
        if (picture) share.Draw(true);
        for (uint32_t i = 0; i < over; ++i) if (share.Draw(false) == Step::Save) share.saved = saved;
        return share;
    };
    const auto sum = [](std::initializer_list<ListShare> lists) {
        Frame frame;
        for (const auto& one : lists) frame.Add(one);
        return frame;
    };
    CHECK(sum({}).Whole() && sum({list(true,0,false)}).Whole() && !sum({list(false,3,true)}).Whole());
    CHECK(sum({list(true,2,true)}).Kept() && !sum({list(true,2,true)}).guessed && !sum({list(true,2,false)}).Kept());
    CHECK(sum({list(true,0,false),list(false,4,true)}).Kept() && sum({list(true,0,false),list(false,4,true)}).guessed);
    CHECK(sum({list(true,1,true),list(false,4,true)}).Kept() && !sum({list(true,1,true),list(false,4,true)}).guessed);
    CHECK(!sum({list(true,0,false),list(false,1,true),list(false,1,true)}).Kept());               // the second took the same image
    CHECK(sum({list(true,0,false),list(false,1,true),list(false,1,false)}).Kept());
    CHECK(sum({list(true,1,false),list(true,1,true)}).Kept() && sum({list(false,1,true),list(true,0,false)}).Whole());
    ListShare gone = list(true,1,true);
    gone.Lose();
    CHECK(gone.Draw(false) == Step::Ignore && !sum({gone}).Whole() && !sum({list(true,1,true),gone}).Kept());
    CHECK(gone.Draw(true) == Step::Cancel && sum({gone}).Whole());
    CHECK(Holds(DXGI_FORMAT_R8G8B8A8_TYPELESS,DXGI_FORMAT_R8G8B8A8_UNORM) && Holds(light,light) && !Holds(light,plain));
    Proof known;
    known.Quiet(1);
    known.Quiet(2);
    CHECK(!known.Ready(2));
    known.Quiet(3);
    CHECK(known.Ready(3) && known.Count(50,0,0,500,4) && known.Count(50,0,50,500,5));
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

// V1.8.1: an engine whose lighting has temporal passes of its own before the anti-aliasing (Unreal Engine 5's Lumen).
static void LightingBeforeAntialiasing()
{
    using namespace live_policy;
    const g::Feedback feedback;
    EffectRead reads[3]{};
    const auto lighting = [&](g::Id pipeline, DXGI_FORMAT second) {
        reads[0].id = 1;    // the depth
        reads[1].id = 90;   // its own history
        reads[2].id = 2;    // the vectors
        reads[0].drawn = reads[2].drawn = reads[1].drawnBefore = true;
        for (auto& r : reads) {
            r.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            r.width = 1280;
            r.height = 720;
        }
        const EffectWrite writes[2] = {{20,1280,720,DXGI_FORMAT_R16G16B16A16_FLOAT},{21,1280,720,second}};
        return g::Describe(true,pipeline,reads,3,writes,2);
    };
    const auto counted = lighting(50,DXGI_FORMAT_R8_UNORM), pictures = lighting(51,DXGI_FORMAT_R11G11B10_FLOAT);
    CHECK(counted.temporal && counted.other && pictures.temporal && !pictures.other);
    const EffectWrite reduced[2] = {{20,1280,720,DXGI_FORMAT_R16G16B16A16_FLOAT},{21,640,360,DXGI_FORMAT_R8_UNORM}};
    CHECK(!g::Describe(true,52,reads,3,reduced,2).other);
    const auto aa = Temporal(34,5,6,2,true);
    // The scene drawn, lit with the lighting pass's image, anti-aliased, and shown through one more pass.
    const auto resolve = [&](const g::Step& light, uint32_t textures, bool late) {
        g::Trace trace;
        g::Step geometry;
        geometry.depth = 1;
        geometry.preserves = true;
        geometry.Write(5);
        trace.Record(geometry);
        trace.Record(light);
        g::Step lit;
        lit.kind = g::Kind::Pixel;
        lit.preserves = true;
        lit.Read(20);
        lit.Write(5);
        trace.Record(lit);
        for (uint32_t pass = 0; pass < textures; ++pass) {
            g::Step more;
            more.kind = g::Kind::Pixel;
            more.preserves = true;
            for (g::Id id = 0; id < g::kReads; ++id) more.Read(1000 + pass * g::kReads + id);
            more.Write(5);
            trace.Record(more);
        }
        trace.Record(aa);
        g::Step shown;
        shown.kind = g::Kind::Pixel;
        shown.Read(6);
        shown.Write(8);
        shown.clipped = late;
        trace.Record(shown);
        return trace.Resolve(8,pool,std::size(pool),feedback,1);
    };
    auto result = resolve(counted,0,false);
    CHECK(!result.incomplete && result.pipeline == 34 && result.temporal == 1 && result.others == 1 && !result.partial);
    CHECK(result.displayedSlot == 0 && result.motion.Winner() == 102 && result.depth.Winner() == 101 && result.outputs.Has(6));
    // It writes buffers as well, which are not followed: nothing about the pass before the screen changes.
    auto buffers = counted;
    buffers.clipped = true;
    result = resolve(buffers,0,false);
    CHECK(!result.incomplete && result.pipeline == 34 && result.partial == 1);
    // More textures behind the pass than are followed.
    result = resolve(counted,6,false);
    CHECK(!result.incomplete && result.pipeline == 34 && result.partial);
    // Another temporal pass that could be the anti-aliasing: ambiguous, as ever. So is a pass not known after it.
    result = resolve(pictures,0,false);
    CHECK(!result.pipeline && result.temporal == 2);
    CHECK(resolve(counted,0,true).incomplete);
    // Alone, a pass that writes data beside its picture is still found.
    {
        g::Trace trace;
        trace.Record(counted);
        result = trace.Resolve(20,pool,std::size(pool),feedback,1);
        CHECK(result.pipeline == 50 && result.temporal == 1 && !result.others);
    }
    // Too many textures without a pass found first: nothing is known.
    {
        g::Trace trace;
        for (uint32_t pass = 0; pass < 6; ++pass) {
            g::Step more;
            more.kind = g::Kind::Pixel;
            more.preserves = true;
            for (g::Id id = 0; id < g::kReads; ++id) more.Read(1000 + pass * g::kReads + id);
            more.Write(8);
            trace.Record(more);
        }
        CHECK(trace.Resolve(8,pool,std::size(pool),feedback,1).incomplete);
    }
}

// V1.8.1: a view the game made outlives any number of copies into the ring its shaders read.
static void KeptViews()
{
    struct View { int value = 0; };
    const auto table = std::make_unique<ViewTable<View,16,6400>>();
    constexpr uintptr_t made = 0x100000, ring = 0x9000000;
    constexpr size_t step = 32;
    const auto flood = [&] { for (int i = 0; i < 64; ++i) table->Put(ring + uintptr_t(i) * step,step,View{i},false); };
    View view;
    CHECK(!table->Get(made,step,view) && !table->Get(0,step,view));
    table->Put(made,step,View{7},true);
    flood();
    CHECK(table->Get(made,step,view) && view.value == 7 && table->Made() == 1);
    CHECK(!table->Get(ring,step,view) && table->Get(ring + 63 * step,step,view) && view.value == 63);
    // Copied over: the old view never comes back, not even once the copy is pushed out.
    table->Put(made,step,View{9},false);
    CHECK(table->Get(made,step,view) && view.value == 9 && !table->Made());
    flood();
    CHECK(!table->Get(made,step,view));
    // Made where a copy was.
    table->Put(made,step,View{1},false);
    table->Put(made,step,View{3},true);
    flood();
    CHECK(table->Get(made,step,view) && view.value == 3);
    CHECK(table->Erase(made,step,view) && view.value == 3 && !table->Get(made,step,view) && !table->Erase(made,step,view));
    CHECK(table->Erase(ring + 63 * step,step,view) && view.value == 63 && !table->Get(ring + 63 * step,step,view));
    // More than are kept: the rest share the ring's places.
    const auto crowded = std::make_unique<ViewTable<View,16,64>>();
    for (int i = 0; i < 500; ++i) {
        crowded->Put(made + uintptr_t(i) * step,step,View{i},true);
        CHECK(crowded->Get(made + uintptr_t(i) * step,step,view) && view.value == i);
    }
    CHECK(crowded->Made() <= 64);
    table->Put(made,step,View{5},true);
    table->Reset();
    CHECK(!table->Get(made,step,view) && !table->Made());
}

// unrealup.2: Unreal Engine 4 has temporal passes of its own before the anti-aliasing (Grounded): reflections that look at
// the last frame's reduced picture, and depth of field that smooths itself at half size. Both read the scene's vectors.
static void EffectsBeforeAntialiasing()
{
    using namespace live_policy;
    const DXGI_FORMAT half4 = DXGI_FORMAT_R16G16B16A16_FLOAT;
    const auto pass = [&](g::Id pipeline, g::Id picture, uint32_t pw, uint32_t ph, g::Id history, uint32_t hw, uint32_t hh,
        g::Id output, uint32_t ow, uint32_t oh) {
        EffectRead reads[4]{};
        reads[0].id = picture;
        reads[0].width = pw;
        reads[0].height = ph;
        reads[1].id = 1;     // the depth
        reads[2].id = 2;     // the vectors
        reads[2].vectors = true;
        reads[1].width = reads[2].width = 1480;
        reads[1].height = reads[2].height = 832;
        reads[3].id = history;
        reads[3].width = hw;
        reads[3].height = hh;
        reads[0].drawn = reads[1].drawn = reads[2].drawn = reads[3].drawnBefore = true;
        for (auto& r : reads) r.format = half4;
        const EffectWrite write{output,ow,oh,half4};
        return g::Describe(true,pipeline,reads,4,&write,1);
    };
    const auto reflections = pass(60,5,1480,832, 91,740,416, 30,1480,832);
    const auto blur = pass(61,31,740,416, 92,740,416, 32,740,416);
    const auto aa = pass(62,5,1480,832, 93,1480,832, 6,1480,832);
    const auto upsampling = pass(63,5,1480,832, 94,1920,1080, 6,1920,1080);
    CHECK(reflections.temporal && reflections.other && blur.temporal && blur.other);
    CHECK(aa.temporal && !aa.other && upsampling.temporal && !upsampling.other);
    const g::Feedback feedback;
    const auto resolve = [&](const g::Step* last) {
        g::Trace trace;
        const auto over = [&](g::Id from, g::Id to, bool preserves) {
            g::Step step;
            step.kind = g::Kind::Pixel;
            step.preserves = preserves;
            step.Read(from);
            step.Write(to);
            trace.Record(step);
        };
        g::Step geometry;
        geometry.depth = 1;
        geometry.preserves = true;
        geometry.Write(5);
        trace.Record(geometry);
        trace.Record(reflections);
        over(30,5,true);
        over(5,31,false);
        trace.Record(blur);
        over(32,5,true);
        if (last) trace.Record(*last);
        over(last ? 6 : 5,8,false);
        return trace.Resolve(8,pool,std::size(pool),feedback,1);
    };
    for (const auto* last : {&aa,&upsampling}) {
        const auto result = resolve(last);
        CHECK(!result.incomplete && result.pipeline == last->pipeline && result.temporal == 1 && result.others == 2);
    }
    // Without the anti-aliasing the two that are left are still ambiguous.
    CHECK(!resolve(nullptr).pipeline);
}

// unrealup.4: two depth textures the scene is drawn into alike, and a third one a pass only reads (Prey, in play).
static void TiedDepth()
{
    g::Candidate depths[] = {{1,101,false,1500,0}, {2,102,true,8,1}, {3,103,false,40,0}, {4,104,false,40,0}};
    g::Discovery d;
    const auto pass = Temporal(34,5,6,2,false);
    const auto frame = [&](uint64_t number) {
        for (g::Id depth : {1,3}) {
            g::Step geometry;
            geometry.depth = depth;
            geometry.preserves = true;
            geometry.Write(5);
            d.trace.Record(geometry);
        }
        g::Step fog;
        fog.kind = g::Kind::Pixel;
        fog.preserves = true;
        fog.Read(4);
        fog.Write(5);
        d.trace.Record(fog);
        d.trace.Record(pass);
        d.trace.Transfer(89,6);
        d.trace.Transfer(8,6);
        d.Finish(8,depths,std::size(depths),number);
    };
    // Nothing has compared the pictures yet: either may be the scene's, the one that is only read is not.
    for (uint64_t i = 0; i < 3; ++i) {
        frame(i);
        CHECK(d.last.depth.tied && !d.Depth() && d.last.leadingCount == 2 && !d.Preferred(false,i));
        CHECK(d.Accepts(pass,101,102) == (i >= 1) && d.Accepts(pass,103,102) == (i >= 1));
        CHECK(!d.Accepts(pass,104,102) && !d.Accepts(pass,0,102));
    }
    // The pictures speak for one, and it stays the one after their word has run out.
    d.feedback.Depth(103,3);
    frame(3);
    CHECK(!d.last.depth.tied && d.Preferred(false,3) == 103 && d.Accepts(pass,103,102) && !d.Accepts(pass,101,102));
    for (uint64_t i = 300; i < 303; ++i) {
        frame(i);
        CHECK(d.last.depth.tied && !d.feedback.Verified(false,i) && d.Preferred(false,i) == 103);
        CHECK(d.Accepts(pass,103,102) && !d.Accepts(pass,101,102));
    }
    // A frame that does not draw it leaves the other, from that frame on.
    depths[2].draws = 0;
    frame(303);
    CHECK(d.last.leadingCount == 1 && d.Accepts(pass,101,102) && !d.Accepts(pass,103,102));
    frame(304);
    CHECK(d.Depth() == 101 && d.Preferred(false,304) == 101 && d.Accepts(pass,101,102));
}

// tracedturns.1: Elden Ring (its log, 26 Dec 2026). The game draws its vectors into one texture (102, what the feed takes for the
// scene's), a pass widens them into one of two others in turns (105, 106), and the anti-aliasing reads this frame's of those,
// with the last frame's beside it.
void VectorsInTurns()
{
    constexpr g::Id kRaw = 2, kTurns[2] = {21, 22}, kOther = 4, kMask = 30;
    const auto antialiasing = [&](unsigned turn) {
        g::Step pass = Temporal(34, 5, 6, kTurns[turn], false);
        pass.Read(kTurns[turn ^ 1]);
        pass.Read(kMask);
        return pass;
    };
    const auto widen = [&](unsigned turn, g::Id from) {
        g::Step pass;
        pass.kind = g::Kind::Pixel;
        pass.pipeline = 33;
        pass.Read(1);
        pass.Read(from);
        pass.Write(kMask);
        pass.Write(kTurns[turn]);
        return pass;
    };
    const auto frame = [&](g::Discovery& d, uint64_t number, g::Id from) {
        const unsigned turn = unsigned(number & 1);
        // Only what is drawn into this frame has draws: the other one of the two holds the last frame's.
        const g::Candidate candidates[] = {{1, 101, false, 900, 0}, {kRaw, 102, true, 35, 6}, {kOther, 104, true, 700, 2},
            {kTurns[0], 105, true, turn == 0 ? 1u : 0u, 6}, {kTurns[1], 106, true, turn == 1 ? 1u : 0u, 6}};
        g::Step geometry;
        geometry.depth = 1;
        geometry.preserves = true;
        geometry.Write(5);
        d.trace.Record(geometry);
        geometry.write[0] = kRaw;
        d.trace.Record(geometry);
        d.trace.Record(widen(turn, from));
        d.trace.Record(antialiasing(turn));
        d.trace.Transfer(89, 6);
        d.trace.Transfer(8, 6);
        d.Finish(8, candidates, std::size(candidates), number);
    };
    g::Discovery d;
    for (uint64_t i = 0; i < 6; ++i) {
        frame(d, i, kRaw);
        CHECK(d.last.temporal == 1 && !d.last.incomplete && d.last.passMotion == 105 + (i & 1));
        CHECK(d.last.madeFromCount == 1 && d.last.madeFrom[0] == 102);
        CHECK(!d.Motion());   // never the same one twice
        CHECK(d.MotionFits(102) && d.MotionFits(105 + (i & 1)) && !d.MotionFits(105 + ((i & 1) ^ 1)) && !d.MotionFits(104) && !d.MotionFits(0));
        // The pass of the next frame, from the second one on, with the vectors the feed took; not with others of the frame's.
        const g::Step next = antialiasing(unsigned(i & 1) ^ 1);
        CHECK(d.Accepts(next, 101, 102) == (i >= 1) && !d.Accepts(next, 101, 104) && !d.Accepts(next, 101, 0));
    }
    // Widened from other vectors than the feed's: not its pass.
    g::Discovery elsewhere;
    for (uint64_t i = 0; i < 4; ++i) frame(elsewhere, i, kOther);
    CHECK(elsewhere.MotionFits(104) && !elsewhere.MotionFits(102) && !elsewhere.Accepts(antialiasing(0), 101, 102));
    // A frame that could not be followed lets go of it.
    d.trace.Invalidate("test");
    d.Finish(8, nullptr, 0, 6);
    CHECK(!d.MotionFits(102) && !d.Accepts(antialiasing(1), 101, 102));
}

// tsaamask.1: Titanfall 2's frame. Its anti-aliasing draws a picture and a mask beside it, two textures of each in turns, and what
// comes after reads both on the way to the screen. The picture's place is the one meant.
void MaskBesideAntialiasing()
{
    const auto pass = [](uint64_t frame, bool compute, bool masks, bool history = true) {
        const g::Id now = g::Id(60 + frame % 2), before = g::Id(60 + (frame + 1) % 2);
        EffectRead reads[6]{};
        const auto read = [&](uint32_t at, g::Id id, DXGI_FORMAT format, bool drawn, bool drawnBefore) {
            reads[at].id = id;
            reads[at].width = 3840;
            reads[at].height = 2160;
            reads[at].format = format;
            reads[at].drawn = drawn;
            reads[at].drawnBefore = drawnBefore;
        };
        read(0, 5, DXGI_FORMAT_R16G16B16A16_TYPELESS, true, true);
        read(1, before, DXGI_FORMAT_R16G16B16A16_TYPELESS, false, true);
        read(2, 40, DXGI_FORMAT_R8_TYPELESS, true, true);
        read(3, before + 10, DXGI_FORMAT_R8_TYPELESS, false, history);
        read(4, 2, DXGI_FORMAT_R16G16_TYPELESS, true, true);
        reads[4].vectors = true;
        read(5, 1, DXGI_FORMAT_R24G8_TYPELESS, false, false);
        const EffectWrite writes[2]{{now, 3840, 2160, DXGI_FORMAT_R16G16B16A16_TYPELESS}, {now + 10, 3840, 2160, DXGI_FORMAT_R8_TYPELESS}};
        return g::Describe(compute, 34, reads, 6, writes, 2, masks);
    };
    // Below the full size the pass writes the depth too, and its draw is noted a second time as one of the scene's (kDrawn). Replaced,
    // its picture is no history any more (kReplaced).
    enum After { kNothing, kDrawn, kReplaced };
    const auto frames = [&](bool masks, After after, auto check) {
        g::Discovery d;
        for (uint64_t i = 0; i < 4; ++i) {
            const g::Id now = g::Id(60 + i % 2);
            g::Step geometry;
            geometry.depth = 1;
            geometry.Write(5);
            d.trace.Record(geometry);
            g::Step own = pass(i, false, masks);
            own.preserves = after == kDrawn;
            d.trace.Record(own);
            if (after != kNothing) {
                g::Step again;
                again.depth = after == kDrawn ? g::Id(1) : g::Id(0);
                again.preserves = after == kDrawn;
                again.Write(now);
                again.Write(now + 10);
                d.trace.Record(again);
            }
            g::Step bloom, post;
            bloom.kind = post.kind = g::Kind::Pixel;
            bloom.Read(now);
            bloom.Read(now + 10);
            bloom.Write(50);
            post.Read(now);
            post.Read(now + 10);
            post.Read(50);
            post.Write(8);
            d.trace.Record(bloom);
            d.trace.Record(post);
            d.Finish(8, pool, std::size(pool), i);
            check(d, i);
        }
    };
    const g::Step known = pass(0, false, true);
    CHECK(known.temporal && !known.other && known.masks == 2u && known.writes == 2u);
    // Not without a history of its own, and not where the caller's judge takes none.
    CHECK(pass(0, false, true, false).other && !pass(0, false, true, false).masks);
    CHECK(pass(0, false, false).other && !pass(0, false, false).masks);
    for (const After after : {kNothing, kDrawn})
        frames(true, after, [&](g::Discovery& d, uint64_t i) {
            CHECK(!d.last.incomplete && d.last.temporal == 1 && d.last.displayedSlot == 0 && d.last.pipeline == 34);
            CHECK(d.Accepts(pass(i + 1, false, true), 101, 102) == (i >= 1));
            CHECK(!d.Accepts(pass(i + 1, false, true), 101, 104));
        });
    frames(true, kReplaced, [&](g::Discovery& d, uint64_t i) { CHECK(!d.Accepts(pass(i + 1, false, true), 101, 102)); });
    // Without the rule two of its targets lead to the screen alike, and nothing says which of them is the picture.
    frames(false, kNothing, [&](g::Discovery& d, uint64_t i) {
        CHECK(d.last.displayedSlot == g::kWrites && !d.last.pipeline && !d.Accepts(pass(i + 1, false, false), 101, 102));
    });
}

int main()
{
    MaskBesideAntialiasing();
    VectorsInTurns();
    LightingBeforeAntialiasing();
    EffectsBeforeAntialiasing();
    TiedDepth();
    KeptViews();
    PresentedOutput();
    ReboundGeometry();
    Viewports();
    ScreenLayers();
    CompareScenes();
    QueuesAndLayouts();
    Replay(false);
    Replay(true);
    StandingProof();
    Cache();
    std::printf("Generic scene graph: %d checks, %d failed (pixel, compute, secondary view, history, copies, resolve, clear, overflow, cache, queues and enhanced barriers)\n",
        checks, failures);
    return failures != 0;
}
