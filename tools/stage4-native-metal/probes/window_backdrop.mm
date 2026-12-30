// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc window_backdrop.mm -framework Foundation -framework Metal \
//     -framework QuartzCore -framework CoreGraphics -framework IOSurface -o window_backdrop
// WS=1 ./window_backdrop [frames]     WS=1 takes the code paths that the bundle uses only for WindowServer
//
// Speed of a window that is translucent as a whole, like a browser with a vibrant frame: CoreAnimation blurs what is
// behind the window, tints it with a vibrancy filter that covers the window, and draws an opaque page on top. The page
// changes on every frame, so the compositor repeats all of it. Prints the time from commit to completion and a digest
// of the last frame; compare both between two bundles on an otherwise idle machine.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <time.h>
#include <vector>

@interface NSObject (CoreAnimationSPI)
+ (id)filterWithType:(NSString *)type;
@end
@interface CABackdropLayer : CALayer
@property(copy) NSString *groupName;
@property double scale;
@end

static constexpr int kWidth = 2944, kHeight = 1840, kWarmUp = 20;

static id filter(NSString *type, NSDictionary *values) {
    id f = [NSClassFromString(@"CAFilter") filterWithType:type];
    for (NSString *key in values) [f setValue:values[key] forKey:key];
    return f;
}

static id vibrancy() {
    const float m[20] = {1, 0, 0, 0, -1, 0, 1, 0, 0, -1, 0, 0, 1, 0, -1, 0, 0, 0, 1, 0};
    return filter(@"vibrantColorMatrixSourceOver", @{
        @"inputColorMatrix" : [NSValue valueWithBytes:m objCType:"{CAColorMatrix=ffffffffffffffffffff}"],
        @"inputBackdropAware" : @YES
    });
}

static id picture(int w, int h, unsigned seed) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(nullptr, w, h, 8, 0, space,
                                           uint32_t(kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Little);
    srand(seed);
    for (int i = 0; i < 60; i++) {
        CGContextSetRGBFillColor(c, (rand() % 100) / 100., (rand() % 100) / 100., (rand() % 100) / 100., 1);
        CGContextFillRect(c, i ? CGRectMake(rand() % w, rand() % h, w / 6, h / 6) : CGRectMake(0, 0, w, h));
    }
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    CGColorSpaceRelease(space);
    return CFBridgingRelease(image);
}

static double nowMs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

static void run(id<MTLDevice> device, bool tint, int frames) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:kWidth
                                                                                 height:kHeight
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(kWidth),
        (id)kIOSurfaceHeight : @(kHeight),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfacePixelFormat : @((unsigned)'BGRA')
    });
    id<MTLTexture> target = [device newTextureWithDescriptor:td iosurface:surface plane:0];

    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, kWidth, kHeight);
    root.contents = picture(kWidth / 2, kHeight / 2, 1);
    CALayer *window = [CALayer layer];
    window.frame = CGRectMake(0, 100, kWidth, 1646);
    window.cornerRadius = 32;
    window.masksToBounds = YES;
    [root addSublayer:window];
    CABackdropLayer *blur = [NSClassFromString(@"CABackdropLayer") layer];
    blur.frame = window.bounds;
    blur.scale = 0.25;
    blur.groupName = @"window";
    blur.filters = @[
        filter(@"gaussianBlur", @{@"inputRadius" : @60, @"inputNormalizeEdges" : @YES}),
        filter(@"colorSaturate", @{@"inputAmount" : @1.6})
    ];
    [window addSublayer:blur];
    if (tint) {
        CALayer *layer = [CALayer layer];
        layer.frame = window.bounds;
        CGColorRef gray = CGColorCreateSRGB(0.9, 0.9, 0.9, 1);
        layer.backgroundColor = gray;
        CGColorRelease(gray);
        layer.opacity = 0.6;
        layer.compositingFilter = vibrancy();
        [window addSublayer:layer];
    }
    CALayer *page = [CALayer layer];
    page.frame = CGRectMake(460, 16, 2468, 1614);
    page.cornerRadius = 14;
    page.masksToBounds = YES;
    [window addSublayer:page];
    NSArray *pages = @[ picture(1234, 807, 5), picture(1234, 807, 6) ];

    CARenderer *renderer = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue : queue}];
    renderer.layer = root;
    renderer.bounds = root.frame;
    std::vector<double> ms;
    for (int f = 0; f < frames + kWarmUp; f++) {
        @autoreleasepool {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            page.contents = pages[f & 1];
            [CATransaction commit];
            [CATransaction flush];
            [renderer beginFrameAtTime:1000 + f / 90.0 timeStamp:nullptr];
            [renderer addUpdateRect:root.frame];
            [renderer render];
            const double start = nowMs();
            [renderer endFrame];
            id<MTLCommandBuffer> last = [queue commandBuffer];
            [last commit];
            [last waitUntilCompleted];
            if (f >= kWarmUp) ms.push_back(nowMs() - start);
        }
    }
    std::sort(ms.begin(), ms.end());

    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
    const auto *base = static_cast<const unsigned char *>(IOSurfaceGetBaseAddress(surface));
    const size_t stride = IOSurfaceGetBytesPerRow(surface);
    unsigned long long digest = 1469598103934665603ull;
    for (int y = 0; y < kHeight; y++) {
        const auto *row = reinterpret_cast<const unsigned long long *>(base + y * stride);
        for (int x = 0; x < kWidth / 2; x++) digest = (digest ^ row[x]) * 1099511628211ull;
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    CFRelease(surface);
    printf("%-14s median %.2f ms  90%% %.2f ms  digest %016llx\n", tint ? "blur + tint" : "blur only",
           ms[ms.size() / 2], ms[ms.size() * 9 / 10], digest);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (getenv("WS")) setprogname("WindowServer");
        const int frames = argc > 1 ? std::max(1, atoi(argv[1])) : 60;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 2;
        printf("%s, %dx%d, %d frames\n", device.name.UTF8String, kWidth, kHeight, frames);
        run(device, false, frames);
        run(device, true, frames);
    }
    return 0;
}
