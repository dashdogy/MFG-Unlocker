#include "rtx_hair/vertex_lifetime.h"
#include <cstdio>

int main()
{
    using namespace rtx_hair;
    int failures = 0;
    const auto check = [&](bool condition, const char* what) {
        if (!condition) { ++failures; std::printf("FAIL %s\n", what); }
    };
    const auto completed = [](void* fence) noexcept { return *static_cast<uint64_t*>(fence); };
    uint64_t first = 7, second = 12;
    VertexMemory memory;
    memory.Allocate(64);
    memory.Retire(64, true);
    memory.Allocate(128);
    check(memory.active == 128 && memory.retiring == 64 && memory.peak == 192
        && memory.growths == 1 && memory.evictions == 0 && !memory.released, "growth keeps both buffers");
    check(!IdleVertices(5100, 100) && IdleVertices(5101, 100) && !IdleVertices(90, 100), "idle clock only evicts");
    memory.Retire(128, false);
    check(!memory.active && memory.retiring == 192 && memory.evictions == 1 && !memory.released, "eviction is not a release");

    VertexUses old;
    auto recording = std::make_shared<VertexRecording>();
    old.Record(recording);
    old.Record(recording);
    recording->Submit(&first, completed);
    recording->Finish(7, true);
    check(!old.Drain(), "a closed list may be submitted again before Reset");
    recording->Submit(&first, completed);
    recording->Detach();
    check(!old.Drain(), "Reset racing the Signal keeps the buffer");
    recording->Finish(8, true);
    check(!old.Drain(), "incomplete GPU work");
    first = 8;
    check(old.Drain(), "the exact last submission completed");
    memory.Release(64);

    VertexUses newer;
    auto a = std::make_shared<VertexRecording>(), b = std::make_shared<VertexRecording>();
    newer.Record(a); newer.Record(b);
    a->Submit(&first, completed); a->Finish(8, true); a->Detach();
    b->Submit(&second, completed); b->Submit(&second, completed); b->Detach();
    b->Finish(13, true); b->Finish(12, true);
    check(!newer.Drain(), "all contributing recordings and the maximum fence value are required");
    second = 13;
    check(newer.Drain(), "both queues completed their own recordings");
    memory.Release(128);
    check(!memory.retiring && memory.released == 2 && memory.peak == 192, "idle drain preserves high water mark");

    VertexRecording uncertain;
    uncertain.Submit(&first, completed); uncertain.Finish(7, true);
    uncertain.Submit(&second, completed); uncertain.Finish(9, true); uncertain.Detach();
    check(uncertain.Retained() && !uncertain.Completed(), "a second queue on one recording is ambiguous");
    VertexRecording failed;
    failed.Submit(&first, completed); failed.Finish(8, false); failed.Detach();
    check(!failed.Completed() && failed.Retained(), "signal failure cannot be hidden by later completion");
    VertexRecording removed;
    removed.Submit(&first, completed); removed.Finish(8, true); removed.Detach();
    first = UINT64_MAX;
    check(!removed.Completed() && removed.Retained(), "removed fence sentinel");
    first = 12;
    check(!removed.Completed(), "invalidated proof cannot recover");
    VertexRecording missing;
    missing.Detach();
    check(!missing.Completed(), "no submission evidence");
    // hairshare.1: one buffer for all hair models only where one queue takes all of them.
    const auto built = [&](OneQueue& rule, uint64_t* queue, bool over = true) {
        auto use = std::make_shared<VertexRecording>();
        rule.Record(use);
        rule.Record(use);
        if (queue) { use->Submit(queue, completed); use->Finish(1, true); }
        if (over) use->Detach();
        return use;
    };
    first = second = 100;
    OneQueue one;
    for (uint32_t n = 1; n != OneQueue::kRecordings; ++n) { built(one, &first); one.Look(); }
    check(!one.Proven() && !one.Refused(), "not before some recordings were seen on their queue");
    built(one, nullptr);
    one.Look();
    check(!one.Proven() && !one.Refused(), "one that is thrown away says nothing");
    const auto open = built(one, &first, false);
    one.Look();
    one.Look();
    check(one.Proven(), "all of them on one queue, each counted once");
    for (int n = 0; n != 1000; ++n) { built(one, &first); one.Look(); }
    check(one.Proven(), "and it stays so");
    open->Submit(&second, completed);
    one.Look();
    check(!one.Proven() && one.Refused(), "a recording that is still open goes to another queue");
    for (uint32_t n = 0; n != 2 * OneQueue::kRecordings; ++n) { built(one, &first); one.Look(); }
    check(!one.Proven() && one.Refused(), "for good");
    OneQueue two;
    for (uint32_t n = 0; n != OneQueue::kRecordings; ++n) { built(two, &first); two.Look(); }
    built(two, &second);
    check(two.Proven(), "known at the next look");
    two.Look();
    check(two.Refused(), "a second queue ends it");
    OneQueue unknown;
    unknown.Record({});
    check(unknown.Refused(), "a caller without a recording");
    OneQueue unclear;
    built(unclear, &first)->MarkUncertain();
    unclear.Look();
    check(unclear.Refused(), "a submission that was not understood");
    OneQueue stuck;
    std::vector<VertexUse> never;
    for (size_t n = 0; n <= OneQueue::kMostOpen; ++n) { never.push_back(built(stuck, nullptr, false)); stuck.Look(); }
    check(stuck.Refused(), "recordings that are never submitted do not pile up");
    VertexMemory merged;
    merged.Allocate(100);
    merged.Merge(100);
    check(!merged.active && merged.retiring == 100 && merged.merged == 1 && !merged.evictions && !merged.growths, "a buffer that is not needed any more is neither");
    VertexUses probe;
    probe.Record({});
    check(!probe.Drain() && !probe.Drained(), "no lifetime provided");
    VertexUses discarded;
    auto unused = std::make_shared<VertexRecording>();
    discarded.Record(unused);
    unused->Detach();
    check(!discarded.Drain() && !discarded.Drained(), "a retained recording cannot donate its buffer");
    return failures ? 1 : 0;
}
