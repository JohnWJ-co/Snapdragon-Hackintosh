// SPDX-License-Identifier: MIT
#include "Gallery.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <unistd.h>

using namespace photos_gallery;

static CAMetalLayer *makeLayer(id<MTLDevice> device) {
    auto layer = [CAMetalLayer layer];
    auto color = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    layer.colorspace = color;
    CGColorSpaceRelease(color);
    layer.device = device;
    layer.opaque = YES;
    layer.framebufferOnly = NO;
    layer.pixelFormat = MTLPixelFormatRGBA16Float;
    layer.contentsScale = 2;
    layer.frame = CGRectMake(0, 0, 120, 48);
    layer.drawableSize = CGSizeMake(240, 96);
    return layer;
}

int main() {
    @autoreleasepool {
        using photos_policy::Mode;
        const char *path = "/System/Applications/Photos.app/Contents/MacOS/Photos";
        const char *wsPathA =
            "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer";
        const char *wsPathB =
            "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer";
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C60") == Mode::Photos);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C62") == Mode::Photos);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C62a") == Mode::Photos);
        assert(photos_policy::select("WindowServer", wsPathA, nullptr, "26C60") == Mode::Consumer);
        assert(photos_policy::select("WindowServer", wsPathA, nullptr, "26C62") == Mode::Consumer);
        assert(photos_policy::select("WindowServer", wsPathB, nullptr, "26C62a") == Mode::Consumer);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26B60") == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26D10") == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C") == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C0") == Mode::Photos);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C62b") == Mode::Photos);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C62A") == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C62 ") == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C12345") == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C62ab") == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "") == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", nullptr) == Mode::Original);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "other") == Mode::Original);
        // Emergency .nophotosxr marker helper and path edge cases.
        assert(!photos_policy::emergencyDisabledAt(nullptr));
        assert(!photos_policy::emergencyDisabledAt(""));
        assert(!photos_policy::emergencyDisabledAt("/tmp/x1e-nophotosxr-definitely-missing"));
        char markerPath[] = "/tmp/x1e-nophotosxr-XXXXXX";
        const int markerFd = mkstemp(markerPath);
        assert(markerFd >= 0);
        close(markerFd);
        assert(photos_policy::emergencyDisabledAt(markerPath));
        assert(unlink(markerPath) == 0);
        assert(!photos_policy::emergencyDisabledAt(markerPath));
        // The real marker, when present on a test host, must still disable XR.
        if (photos_policy::emergencyDisabled())
            assert(photos_policy::mode() == Mode::Original);
        assert(photos_policy::select("Photos", path, "other", "26C62") == Mode::Original);
        assert(photos_policy::select("Photos", "other", "com.apple.Photos", "26C62") == Mode::Original);
        assert(photos_policy::mode() == Mode::Original);
        assert(photos_policy::select("Safari", "/Applications/Safari.app/Contents/MacOS/Safari",
                                     "com.apple.Safari", "26C60") == Mode::Original);
        assert(photos_policy::select("Preview", "/System/Applications/Preview.app/Contents/MacOS/Preview",
                                     "com.apple.Preview", "26C60") == Mode::Original);
        assert(!edr::chosen(@NO, @YES) && edr::chosen(nil, @YES));

        auto surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth:@240, (id)kIOSurfaceHeight:@96, (id)kIOSurfaceBytesPerElement:@4,
            (id)kIOSurfaceBytesPerRow:@1024, (id)kIOSurfacePixelFormat:@(0x77333072),
            (id)kIOSurfaceAllocSize:@(1024*96)});
        assert(surface);
        uint32_t seed = IOSurfaceGetSeed(surface);
        assert(!linearStore(surface,1024,seed,true,true));
        assert(photos_receipt::publishLinear(surface,1024,554,seed));
        photos_policy::LinearWriters writers{}, otherWriter{};
        assert(!writers.onlyCA());
        writers.add(true);
        writers.add(true);
        assert(linearStore(surface,1024,seed,writers.onlyCA(),true));
        otherWriter.add(false);
        assert(!otherWriter.onlyCA());
        writers.merge(otherWriter);
        assert(!linearStore(surface,1024,seed,writers.onlyCA(),true));
        otherWriter.add(true);
        assert(!otherWriter.onlyCA());
        assert(!linearStore(surface,1024,seed,false,true));
        assert(!linearStore(surface,1024,seed,true,false));
        assert(!linearStore(surface,1024,seed+1,true,true));
        assert(!linearStore(surface,960,seed,true,true));
        assert(!IOSurfaceLock(surface,0,nullptr) && !IOSurfaceUnlock(surface,0,nullptr));
        assert(!linearStore(surface,1024,seed,true,true));
        CFRelease(surface);
        auto device = MTLCreateSystemDefaultDevice();
        assert(device);
        const Request req{device, 240, 96};
        dimensions.store((uint64_t(req.width) << 32) | req.height);
        targetDevice.store((uintptr_t)(__bridge void *)device);
        phase.store(Changed);
        // A renderer can wake only the matching detached gallery once.
        edr::invalidateHints();
        const auto token = edr::revision;
        edr::drawHint.store(token);
        edr::galleryDraw(nil, 240, 96);
        edr::galleryDraw(device, 240, 97);
        assert(edr::drawHint.load() == token);
        dispatch_apply(8, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(size_t) {
          edr::galleryDraw(device, 240, 96);
        });
        assert(!edr::drawHint.load());
        edr::forget();
        assert(edr::revision != token);
        [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        assert(!edr::watched && !edr::ours && !edr::busy);

        auto parent = [CALayer layer];
        parent.frame = CGRectMake(0, 0, 120, 48);
        auto old = makeLayer(device), next = makeLayer(device), other = makeLayer(device);
        assert(set(next, req, false));
        assert(set(other, req, false));
        [parent addSublayer:next];
        CAMetalLayer *found = nil;
        assert(match(@[ parent ], req, old, &found) == 1 && found == next);
        [parent addSublayer:other];
        assert(match(@[ parent ], req, old, &found) != 1 && !found);
        [other removeFromSuperlayer];
        parent.hidden = YES;
        assert(!visible(next, parent) && !match(@[ parent ], req, old, &found));
        parent.hidden = NO;
        next.opaque = NO;
        assert(match(@[ parent ], req, old, &found) != 1 && !found);
        next.opaque = YES;
        auto wrong = req;
        wrong.width++;
        assert(!replaceGallery(next, wrong, nil));
        selected = old;
        for (int i = 0; i < 12; i++) {
            Shape shape(next);
            assert(edr::write(old, true));
            edr::watched = old;
            edr::ours = true;
            const auto token = currentGeneration.load(), epoch = edr::observer;
            assert(match(@[ parent ], req, old, &found) == 1 && found == next);
            assert(replaceGallery(next, req, nil));
            assert(!old.wantsExtendedDynamicRangeContent && !edr::watched && !edr::ours);
            assert(!current(token, old) && !current(token, next) && current(token + 1, next));
            assert(epoch != edr::observer && edr::target(next) && shape.matches(next));
            assert(!replaceGallery(next, req, nil));
            [next removeFromSuperlayer];
            old = next;
            next = makeLayer(device);
            assert(set(next, req, false));
            [parent addSublayer:next];
        }
        assert(other.framebufferOnly && other.pixelFormat == MTLPixelFormatBGR10_XR);
        const auto previous = currentGeneration.load();
        Request resized{device, 272, 104};
        next.drawableSize = CGSizeMake(272, 104);
        assert(replaceGallery(next, resized, nil) && edr::target(next));
        assert(!current(previous, next) && !current(previous, old));
        const auto closing = currentGeneration.load();
        closeGallery();
        assert(phase.load() == Idle && !selected && !window && !targetDevice.load() && !dimensions.load());
        assert(!current(closing, next));
        assert(photos_policy::coreImageName(@"ciTest"));
        assert(!photos_policy::coreImageName(@"unrelated"));
        puts("PASS identity, precedence, unique visible target, 12 replacements, stale callbacks, resize and "
             "close");
    }
}
