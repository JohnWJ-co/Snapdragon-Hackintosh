// SPDX-License-Identifier: MIT
#include "Target.hpp"
#include "Ticket.hpp"
#include <cassert>
#include <future>
#include <thread>

static IOSurfaceRef makeSurface() {
    NSDictionary *plane = @{
        (__bridge id)kIOSurfacePlaneWidth : @64,
        (__bridge id)kIOSurfacePlaneHeight : @32,
        (__bridge id)kIOSurfacePlaneOffset : @0,
        (__bridge id)kIOSurfacePlaneElementWidth : @16,
        (__bridge id)kIOSurfacePlaneElementHeight : @16,
        (__bridge id)kIOSurfacePlaneBytesPerElement : @1024,
        (__bridge id)kIOSurfacePlaneBytesPerRow : @4096,
        (__bridge id)kIOSurfacePlaneSize : @8192
    };
    NSDictionary *desc = @{
        (__bridge id)kIOSurfaceWidth : @64,
        (__bridge id)kIOSurfaceHeight : @32,
        (__bridge id)kIOSurfacePixelFormat : @(0x26773372),
        (__bridge id)kIOSurfaceAllocSize : @12288,
        (__bridge id)kIOSurfacePlaneInfo : @[ plane ]
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)desc);
}

@interface TestDrawable : NSObject
@end
@implementation TestDrawable
- (NSUInteger)drawableID {
    return 73;
}
@end

static void concurrentProbes() {
    using namespace std::chrono_literals;
    photos_policy::Capability first, other;
    std::promise<void> entered, resume;
    auto ready = entered.get_future(), release = resume.get_future();
    std::thread a([&] {
        assert(first.query([&] {
            assert(!first.query([] { return true; }));
            entered.set_value();
            assert(release.wait_for(5s) == std::future_status::ready);
            return true;
        }));
    });
    assert(ready.wait_for(5s) == std::future_status::ready);
    assert(first.query([] { return true; }));
    resume.set_value();
    a.join();
    assert(first.query([] { assert(false); return false; }));
    assert(!other.query([] { return false; }));
    assert(other.query([] { return true; }));
    puts("PASS overlapping initial probes, recursion guard, per-device positive cache and retry");
}

static void cancelledWrites() {
    using namespace photos_store;
    auto drawable = [TestDrawable new];
    for (unsigned i = 0; i < 4; ++i) {
        auto s = makeSurface();
        Ticket t;
        assert(t.bind(s, 256, 1, 554));
        assert(t.cleared(s, 256, 2, 1, true, false, i >= 2));
        if (i == 1)
            assert(t.confirm(2, 1, drawable, true));
        if (i == 3)
            assert(t.queueStore(2));
        assert(t.begin(s, 256, 2, true));
        assert(t.stage == (i ? Write : Private));
        t.cancelUnfinished();
        assert(t.stage == Failed && !t.clientWrite && !t.queued);
        assert(!t.awaitStore(3, false) && !t.bind(s, 256, 1, 554) && !t.receipt(s, 256));
        CFRelease(s);
    }
    auto s = makeSurface();
    Ticket t;
    assert(t.bind(s, 256, 1, 554));
    assert(t.cleared(s, 256, 2, 1, true) && t.begin(s, 256, 2, true));
    assert(t.storedLocal(s));
    t.cancelUnfinished();
    assert(t.stage == Stashed);
    bool extra = false;
    assert(t.confirm(3, 1, drawable, true, &extra) && extra);
    assert(t.begin(s, 256, 3, true));
    uint32_t after = 0;
    assert(!IOSurfaceLock(s, 0, nullptr) && !IOSurfaceUnlock(s, 0, &after));
    assert(t.finish(s, 256, after));
    t.cancelUnfinished();
    assert(t.stage == Published && t.handoff(s, 256, 3, 1, drawable));
    t.delivered();
    t.cancelUnfinished();
    assert(t.stage == Delivered && t.receipt(s, 256));
    CFRelease(s);
    puts("PASS aborted private, present, queued and unqueued writes plus completed-store preservation");
}

static void failures() {
    using namespace photos_store;
    auto s = makeSurface();
    Ticket stale;
    assert(stale.bind(s, 256, 1, 554));
    assert(!IOSurfaceLock(s, 0, nullptr) && !IOSurfaceUnlock(s, 0, nullptr));
    assert(!stale.cleared(s, 256, 2, 1, true));
    assert(stale.stage == Failed && !stale.bind(s, 256, 1, 554));
    CFRelease(s);

    s = makeSurface();
    Ticket failed;
    assert(failed.bind(s, 256, 1, 554));
    assert(failed.cleared(s, 256, 2, 1, true, false, true) && failed.queueStore(2));
    assert(!failed.awaitStore(3, false) && failed.queued == 2 && failed.stage == Clear);
    assert(failed.begin(s, 256, 2, true));
    uint32_t after = 0;
    assert(!IOSurfaceLock(s, 0, nullptr) && !IOSurfaceUnlock(s, 0, &after));
    std::thread waiter([&] { assert(!failed.awaitStore(3, true, 300)); });
    assert(!failed.finish(s, 256, after + 1));
    waiter.join();
    assert(failed.stage == Failed && !failed.queued.load() && !failed.clientWrite.load());
    assert(!failed.bind(s, 256, 1, 554));
    CFRelease(s);

    s = makeSurface();
    Ticket wrong;
    auto drawable = [TestDrawable new];
    assert(wrong.bind(s, 256, 1, 554));
    assert(wrong.cleared(s, 256, 2, 1, true));
    assert(wrong.confirm(2, 1, drawable, true));
    assert(wrong.begin(s, 256, 2, true));
    assert(!IOSurfaceLock(s, 0, nullptr) && !IOSurfaceUnlock(s, 0, &after));
    assert(wrong.finish(s, 256, after));
    assert(!wrong.handoff(s, 256, 3, 1, drawable));
    assert(wrong.stage == Failed);
    CFRelease(s);
    puts("PASS stale seed, failed publication, rejected owner, quarantined root and waiter cancellation");
}

static void linear() {
    using namespace photos_receipt;
    NSDictionary *props = @{
        (__bridge id)kIOSurfaceWidth : @16,
        (__bridge id)kIOSurfaceHeight : @16,
        (__bridge id)kIOSurfaceBytesPerElement : @4,
        (__bridge id)kIOSurfaceBytesPerRow : @64,
        (__bridge id)kIOSurfacePixelFormat : @(0x77333072),
        (__bridge id)kIOSurfaceAllocSize : @1024
    };
    auto s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    assert(s);
    uint32_t seed = IOSurfaceGetSeed(s), got = 0;
    uint64_t generation = 0, second = 0;
    assert(!verifyRead(s, 64, 554, got, generation));
    assert(publishLinear(s, 64, 554, seed));
    assert(verifyRead(s, 64, 554, got, generation) && got == seed);
    assert(!verifyRead(s, 64, 555, got, second));
    assert(!verifyRead(s, 128, 554, got, second));
    assert(!accept(s, 64, 554, got, second));
    assert(publishLinear(s, 64, 554, seed));
    assert(verifyRead(s, 64, 554, got, second) && second != generation);
    IOSurfaceRemoveValue(s, linearKey());
    assert(!verifyRead(s, 64, 554, got, second));
    assert(publishLinear(s, 64, 554, seed));
    assert(!IOSurfaceLock(s, 0, nullptr) && !IOSurfaceUnlock(s, 0, nullptr));
    assert(!verifyRead(s, 64, 554, got, second));
    CFRelease(s);
    puts("PASS zero-plane receipts, same seed new generation, stale or absent metadata and format/stride "
         "mismatch");
}

static void linearPresentation() {
    using namespace photos_policy;
    auto d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10_XR
                                                              width:2400 height:1398 mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModeManaged;
    auto s = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth:@2400, (id)kIOSurfaceHeight:@1398, (id)kIOSurfaceBytesPerElement:@4,
        (id)kIOSurfaceBytesPerRow:@9728, (id)kIOSurfacePixelFormat:@(0x77333072),
        (id)kIOSurfaceAllocSize:@(9728*1398)});
    assert(s && linearDrawable(Mode::Photos, true, d, s));
    assert(!linearDrawable(Mode::Consumer, true, d, s));
    assert(!linearDrawable(Mode::Original, true, d, s));
    assert(!linearDrawable(Mode::Photos, false, d, s));
    auto packed = makeSurface();
    assert(!linearDrawable(Mode::Photos, true, d, packed));
    CFRelease(packed);
    d.width--;
    assert(!linearDrawable(Mode::Photos, true, d, s));
    d.width++;
    d.usage = MTLTextureUsageShaderRead;
    assert(!linearDrawable(Mode::Photos, true, d, s));
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModeShared;
    assert(!linearDrawable(Mode::Photos, true, d, s));
    uint32_t seed=0;
    uint64_t generation=0;
    assert(!photos_receipt::verifyRead(s,9728,554,seed,generation));
    assert(photos_receipt::publishLinear(s,9728,554,IOSurfaceGetSeed(s)));
    assert(photos_receipt::verifyRead(s,9728,554,seed,generation));
    CFRelease(s);
    puts("PASS zero-plane CA drawable, managed 554 eligibility and publication before read");
}

static void budget() {
    using namespace photos_receipt;
    assert(fitsShadow(4096, 4096) && fitsShadow(2944, 1570));
    assert(!fitsShadow(4097, 4096) && !fitsShadow(16384, 16384));
    assert(!fitsShadow(0, 0) && !fitsShadow(UINT64_MAX, 42));
    StagingBudget limit;
    assert(limit.reserve(maxBytes / 2) && limit.reserve(maxBytes / 2));
    assert(!limit.reserve(1) && !limit.reserve(UINT64_MAX));
    limit.cancel(maxBytes / 2);
    assert(limit.reserve(maxBytes / 2) && !limit.reserve(1));
    puts("PASS shadow pitch, size overflow, cumulative CB staging and cancelled allocations");
}

int main() {
    @autoreleasepool {
        concurrentProbes();
        cancelledWrites();
        failures();
        linear();
        linearPresentation();
        budget();
        using namespace photos_store;
        auto s = makeSurface();
        assert(s && photos_receipt::geometry(s, 256, 554));
        Ticket t;
        assert(t.bind(s, 256, 1, 554));
        for (unsigned i = 0; i < 12; i++) {
            assert(!t.cleared(s, 256, 2, 1, true, true, true));
            assert(t.cleared(s, 256, 2, 1, true, false, true));
            assert(t.queueStore(2));
            assert(!t.awaitStore(2, true));
            assert(!t.awaitStore(3, false));
            assert(!t.awaitStore(3, true, 1));
            assert(t.begin(s, 256, 2, true) && t.clientWrite.load());
            uint32_t seed = 0, after = 0;
            assert(!IOSurfaceLock(s, 0, &seed));
            uint16_t src[64 * 32 * 4];
            uint32_t expected[64 * 32];
            for (unsigned j = 0; j < 64 * 32 * 4; j++)
                src[j] = uint16_t(31 * j + 4613 * i);
            assert(photos_pixels::convert(554, true, 64, 32, src, 512, sizeof src, expected, 256,
                                          sizeof expected));
            void *ptr = IOSurfaceGetBaseAddress(s);
            assert(photos_pixels::convert<true>(554, true, 64, 32, src, 512, sizeof src, ptr, 256,
                                                IOSurfaceGetAllocSize(s)));
            assert(!std::memcmp(expected, ptr, sizeof expected));
            assert(!IOSurfaceUnlock(s, 0, &after) && seed == after);
            assert(t.finish(s, 256, after) && t.receipt(s, 256));
            std::thread retire([&] { t.completeStore(2); });
            assert(t.awaitStore(3, true));
            retire.join();
            uint64_t generation = 0;
            assert(!photos_receipt::accept(s, 256, 555, seed, generation));
            assert(photos_receipt::accept(s, 256, 554, seed, generation));
            assert(generation == t.generation && t.stage.load() == Delivered);
        }
        assert(!IOSurfaceLock(s, 0, nullptr) && !IOSurfaceUnlock(s, 0, nullptr));
        assert(!t.receipt(s, 256));
        CFRelease(s);
        puts("PASS 12 IOSurface stores, queue waits, exact pixels, transfer mismatch and stale seed");
    }
}
