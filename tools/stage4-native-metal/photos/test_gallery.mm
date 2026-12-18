// SPDX-License-Identifier: MIT
#include "Gallery.hpp"
#include <cassert>
#include <cstdio>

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
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "26C60") == Mode::Photos);
        assert(photos_policy::select("Photos", path, "com.apple.Photos", "other") == Mode::Original);
        assert(photos_policy::select("Photos", path, "other", "26C60") == Mode::Original);
        assert(photos_policy::select("Photos", "other", "com.apple.Photos", "26C60") == Mode::Original);
        assert(photos_policy::mode() == Mode::Original);
        assert(!edr::chosen(@NO, @YES) && edr::chosen(nil, @YES));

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
