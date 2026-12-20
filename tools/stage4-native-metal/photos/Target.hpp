// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <cstdint>
#include <cmath>
#include "Trace.hpp"
namespace photos_gallery {
// Work only with validated application-owned layers. Keep the public object
// and its presentation settings intact, including its existing EDR state.
struct Shape {
    CGSize pixels;
    CGRect bounds;
    CGFloat scale;
    CGColorSpaceRef color = nullptr;
    BOOL edr;
    explicit Shape(CAMetalLayer *layer)
        : pixels(layer.drawableSize), bounds(layer.bounds), scale(layer.contentsScale),
          color(layer.colorspace), edr(layer.wantsExtendedDynamicRangeContent) {
        if (color)
            CFRetain(color);
    }
    ~Shape() {
        if (color)
            CFRelease(color);
    }
    bool matches(CAMetalLayer *l) const {
        return CGSizeEqualToSize(l.drawableSize, pixels) && CGRectEqualToRect(l.bounds, bounds) &&
               l.contentsScale == scale && l.wantsExtendedDynamicRangeContent == edr &&
               (l.colorspace == color || (color && l.colorspace && CFEqual(l.colorspace, color)));
    }
    Shape(const Shape &) = delete;
};
struct Request {
    id<MTLDevice> __strong device;
    uint32_t width, height;
    bool matches(CAMetalLayer *l) const {
        if (!l || !device || l.device != device || !l.framebufferOnly ||
            l.pixelFormat != MTLPixelFormatBGR10_XR)
            return false;
        auto sz = l.drawableSize;
        return width > 0 && height > 0 && sz.width == width && sz.height == height;
    }
};
#if X1E_PHOTOS_XR_TRACE
// Read layer geometry only on the main thread. A diagnostic getter must not
// interfere with the application's own layer matching or transaction rollback.
static void traceLayer(const char *reason, CAMetalLayer *layer, const Request &req) {
    CGSize pixels = CGSizeMake(req.width, req.height);
    CGRect frame = CGRectZero;
    if (layer && [NSThread isMainThread]) {
        @try {
            pixels = layer.drawableSize;
            frame = layer.frame;
        } @catch (NSException *) {
        }
    }
    auto number = [](CGFloat n) -> int64_t {
        return std::isfinite(n) && std::abs(n) <= INT32_MAX ? int64_t(n) : 0;
    };
    XR_EVENT("gallery", reason, number(pixels.width), number(pixels.height), number(frame.origin.x),
             number(frame.origin.y), number(frame.size.width), number(frame.size.height));
}
#endif
static bool set(CAMetalLayer *l, const Request &req, bool useFP16) {
    if (![NSThread isMainThread] || !l || l.device != req.device) {
        XR_EVENT("gallery", "set-fail", req.width, req.height);
        return false;
    }
    if (useFP16 && !req.matches(l)) {
        XR_EVENT("gallery", "set-fail", req.width, req.height);
        return false;
    }
    if (!useFP16 && (l.framebufferOnly || l.pixelFormat != MTLPixelFormatRGBA16Float)) {
        XR_EVENT("gallery", "set-fail", req.width, req.height);
        return false;
    }
    const Shape prev(l);
    const auto oldFmt = l.pixelFormat;
    const BOOL oldOnly = l.framebufferOnly;
    bool ok = false;
    [NSClassFromString(@"CATransaction") begin];
    @try {
        [NSClassFromString(@"CATransaction") setDisableActions:YES];
        if (useFP16) {
            l.framebufferOnly = NO;
            l.pixelFormat = MTLPixelFormatRGBA16Float;
        } else {
            l.pixelFormat = MTLPixelFormatBGR10_XR;
            l.framebufferOnly = YES;
        }
        ok = l.device == req.device && prev.matches(l) &&
             l.pixelFormat == (useFP16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGR10_XR) &&
             bool(l.framebufferOnly) != useFP16;
    } @catch (NSException *) {
        ok = false;
    } @finally {
        if (!ok)
            @try {
                l.pixelFormat = oldFmt;
                l.framebufferOnly = oldOnly;
            } @catch (NSException *) {
            }
        [NSClassFromString(@"CATransaction") commit];
    }
#if X1E_PHOTOS_XR_TRACE
    traceLayer(ok ? "set-ok" : "set-fail", l, req);
#endif
    return ok;
}
} // namespace photos_gallery
