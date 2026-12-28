#include "X1EAdrenoPreempt.h"
#include "X1ESurfaceFence.h"
#include <cassert>
#include <cstdio>

using namespace x1e_gpu;

static void checkTable()
{
    SurfaceFenceTable table;
    X1ESurfaceFenceReply reply{};
    const uint64_t desktop = 0x1000;
    const uint64_t background = 0x8000;
    table.recordSubmit(&desktop, 1, true, 1, 0);
    table.recordSubmit(&background, 1, true, 2, 1);
    table.query(desktop, &reply);
    assert(reply.matched && reply.ringFence[0] == 1 && !reply.ringFence[1]);
    table.query(0, &reply);
    assert(!reply.matched && reply.ringFence[0] == 1 && reply.ringFence[1] == 2);
    table.recordRecovery(1);
    table.recordSubmit(&background, 1, true, 3, 1);
    table.recordRecovery(1);
    table.query(desktop, &reply);
    assert(reply.unmanifestedFallback && reply.ringFence[1] == 2);
    table.recordRecovery(2);
    table.query(desktop, &reply);
    assert(reply.ringFence[1] == 3);
    const uint64_t missing = 0;
    table.recordSubmit(&missing, 1, true, 4, 0);
    table.recordSubmit(nullptr, 0, false, 5, 1);
    table.query(desktop, &reply);
    assert(reply.ringFence[0] == 4 && reply.ringFence[1] == 5);

    uint64_t lastWrite[1024][2]{};
    uint32_t random = 13;
    for (uint64_t fence = 6; fence < 100000; ++fence) {
        random = 1664525u * random + 1013904223u;
        const uint32_t index = random >> 22;
        const uint64_t page = (index + 1ULL) << 21;
        const uint32_t ring = random & 1u;
        lastWrite[index][ring] = fence;
        table.recordSubmit(&page, 1, true, fence, ring);
        table.query(page, &reply);
        assert(reply.matched && reply.targetFence == fence);
        assert(reply.ringFence[ring] == fence);
        assert(reply.ringFence[ring ^ 1u] >= lastWrite[index][ring ^ 1u]);
    }
    assert(table.overflowFence(0) && table.overflowFence(1));
}

// A submission whose list was cut short can be drawing the very surface that is about to be shown without naming it.
static void checkIncompleteManifest()
{
    assert(manifestListsAllWrites(3u) && manifestListsAllWrites(3u | 4u));   // 4: CPU tags, says nothing about completeness
    assert(!manifestListsAllWrites(0u) && !manifestListsAllWrites(1u) && !manifestListsAllWrites(2u));
    assert(!manifestListsAllWrites(1u | kManifestTooMany) && !manifestListsAllWrites(1u | kManifestUnresolved));
    for (uint32_t bit = 8; bit < 16; ++bit)
        assert(!manifestListsAllWrites(3u | 1u << bit));

    const uint64_t shown[3] = {0x100000, 0x200000, 0x300000};
    const uint64_t icon = 0x900000;
    SurfaceFenceTable table;
    X1ESurfaceFenceReply reply{};
    uint64_t fence = 0;
    for (uint32_t frame = 0; frame < 3000; ++frame) {
        const uint64_t target = shown[frame % 3u];
        const bool cut = frame > 3u && (frame & 1u);
        const uint32_t flags = cut ? 1u | kManifestTooMany : 3u;
        table.recordSubmit(cut ? &icon : &target, 1, manifestListsAllWrites(flags), ++fence, 0);
        table.query(target, &reply);
        assert(reply.matched && reply.ringFence[0] == fence);   // the flip waits for this frame's own drawing
        table.recordSubmit(&icon, 1, true, ++fence, 1);         // a complete list elsewhere does not hold the frame up
        table.query(target, &reply);
        assert(reply.ringFence[0] == fence - 1u && !reply.ringFence[1]);
    }
}

static void checkDeadlines()
{
    X1ESurfaceFenceReply reply{};
    reply.ringFence[0] = 10;
    reply.ringFence[1] = 12;
    reply.globalFence = 12;
    uint64_t elapsed = 5;
    uint32_t calls = 0;
    auto now = [&]() { return elapsed; };
    auto wait = [&](uint64_t target, uint64_t remaining) {
        assert(remaining == 100 - elapsed);
        assert(target == (calls ? 12 : 10));
        ++calls;
        elapsed += 40;
        return true;
    };
    assert(waitForScanout(reply, 10, 100, now, wait));
    assert(calls == 2);
    calls = 0;
    elapsed = 60;
    assert(!waitForScanout(reply, 10, 100, now, wait));
    assert(calls == 1);
    elapsed = 0;
    calls = 0;
    auto failNewer = [&](uint64_t target, uint64_t) {
        ++calls;
        return target != 12;
    };
    assert(!waitForScanout(reply, 10, 100, now, failNewer) && calls == 2);
    reply.ringFence[0] = 0;
    calls = 0;
    assert(!waitForScanout(reply, 10, 100, now, failNewer) && calls == 1);
    reply = {};
    assert(!waitForScanout(reply, 12, 100, now, failNewer));
}

static void checkSwapWait()
{
    X1ESurfaceFenceReply reply{};
    reply.ringFence[0] = 10;
    reply.ringFence[1] = 12;
    reply.globalFence = 12;
    constexpr uint64_t ms = 1000000ULL;
    uint64_t clock = 0, drawnAt = 0, offAt = UINT64_MAX;
    uint32_t calls = 0;
    auto now = [&]() { return clock; };
    auto current = [&]() { return clock < offAt; };
    auto wait = [&](uint64_t, uint64_t remaining) {
        ++calls;
        assert(remaining && remaining <= kSwapWaitSliceNs);
        if (clock >= drawnAt)
            return true;
        const uint64_t need = drawnAt - clock;
        clock += need < remaining ? need : remaining;
        return need <= remaining;
    };
    auto run = [&](uint64_t start, uint64_t drawn, uint64_t off) {
        clock = start;
        drawnAt = drawn;
        offAt = off;
        calls = 0;
        return waitForSwap(reply, 12, now, wait, current);
    };

    // Every duration below the limit ends in a flip, including the 146 ms frame that used to be dropped at 67 ms
    // and a frame that finishes exactly on a slice boundary.
    for (uint64_t drawn = 0; drawn < 1000; ++drawn) {
        assert(run(0, drawn * ms, UINT64_MAX) == SwapWait::Ready);
        assert(clock == drawn * ms);
    }
    // A hung GPU: bounded, and the request's own queueing time counts.
    assert(run(0, UINT64_MAX, UINT64_MAX) == SwapWait::GaveUp && clock == kSwapWaitLimitNs);
    assert(run(990 * ms, UINT64_MAX, UINT64_MAX) == SwapWait::GaveUp && clock == kSwapWaitLimitNs);
    assert(run(2 * kSwapWaitLimitNs, 0, UINT64_MAX) == SwapWait::GaveUp && !calls);
    // Display off or thread stopping: noticed within one slice, and never flipped even if the frame got ready.
    assert(run(0, UINT64_MAX, 0) == SwapWait::Cancelled && !calls);
    assert(run(0, UINT64_MAX, 130 * ms) == SwapWait::Cancelled && clock <= 130 * ms + kSwapWaitSliceNs);
    assert(run(0, 50 * ms, 40 * ms) == SwapWait::Cancelled);
    // A wait that is refused at once must not spin until the limit.
    calls = 0;
    clock = 0;
    offAt = UINT64_MAX;
    auto refuse = [&](uint64_t, uint64_t) { ++calls; clock += 100; return false; };
    assert(waitForSwap(reply, 12, now, refuse, current) == SwapWait::GaveUp && calls == 1);

    // The latch outlasts the wait, and a flip staged late still gets its full latch time.
    assert(!presentLatchExpired(0, kSwapWaitLimitNs));
    assert(presentLatchExpired(0, kLatchLimitNs));
    assert(!presentLatchExpired(1, kLatchLimitNs));
    assert(!presentLatchExpired(kLatchFlushTicks - 1, 0));
    assert(presentLatchExpired(kLatchFlushTicks, 0));
}

// The exact form used before the NPU reads a surface: never less than the last write, and nothing for untouched pages.
static void checkPendingWrites()
{
    SurfaceFenceTable table;
    uint64_t last[1024][2]{};
    uint32_t random = 7;
    uint64_t fence = 0;
    auto pending = [&](uint64_t page, uint64_t (&out)[2]) { out[0] = out[1] = 0; table.raiseToPendingWrite(page, out); };
    uint64_t got[2];
    const uint64_t one = 5ULL << 12;
    table.recordSubmit(&one, 1, true, ++fence, 1);
    pending(one, got);
    assert(!got[0] && got[1] == 1);
    pending(6ULL << 12, got);
    assert(!got[0] && !got[1]);
    got[0] = 9;                                      // only ever raises
    table.raiseToPendingWrite(one, got);
    assert(got[0] == 9 && got[1] == 1);
    for (int step = 0; step < 50000; ++step) {
        random = 1664525u * random + 1013904223u;
        const uint32_t index = random >> 22, ring = (random >> 9) & 1u;
        const uint64_t page = (index + 100ULL) << 12;
        last[index][ring] = ++fence;
        table.recordSubmit(&page, 1, true, fence, ring);
        const uint32_t probe = (random >> 11) & 1023u;
        pending((probe + 100ULL) << 12, got);
        assert(got[0] >= last[probe][0] && got[1] >= last[probe][1]);
        assert(got[0] <= fence && got[1] <= fence);
    }
    table.recordSubmit(nullptr, 0, false, ++fence, 0);   // a list cut short may have written anything
    pending(77ULL << 30, got);
    assert(got[0] == fence);
    table.recordRecovery(1);
    pending(77ULL << 30, got);
    assert(got[0] == fence && got[1]);
}

int main()
{
    checkTable();
    checkPendingWrites();
    checkIncompleteManifest();
    checkDeadlines();
    checkSwapWait();
    FenceRingMap mapping;
    uint32_t ring = 99;
    assert(!mapping.ringOf(0, &ring));
    mapping.record(0, 1);
    assert(mapping.ringOf(0, &ring) && ring == 1);
    mapping.record(FenceRingMap::kSize, 0);
    assert(!mapping.ringOf(0, &ring));
    assert(mapping.ringOf(FenceRingMap::kSize, &ring) && ring == 0);
    mapping.record(UINT32_MAX, 1);
    assert(mapping.ringOf(UINT32_MAX, &ring) && ring == 1);
    mapping.reset();
    assert(!mapping.ringOf(UINT32_MAX, &ring));
    puts("PASS dual ring deadlines, swap waits, slot eviction, recovery epochs and fence rollover");
}
