// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc cross_ring_reads.mm -framework AppKit -framework Metal -framework QuartzCore \
//     -framework IOSurface -o cross_ring_reads
// ./cross_ring_reads [rounds] [submissions of slow work]     opens a small borderless window for a few seconds
//
// Does WindowServer wait for an IOSurface whose GPU writes are submitted but not finished? Two layers change in one
// transaction. The left surface is complete, the right one has slow GPU work in front of its fill. The window may show
// the old pair or the new pair; the new left side next to the old right side means the compositor read a surface that
// the client was still drawing. The slow work goes in several submissions so that a higher-priority ring can cut in.
#import <AppKit/AppKit.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <cstdio>
#include <dlfcn.h>

static constexpr int kSize = 256, kSurfaces = 3;
typedef CGImageRef (*Capture)(CGRect, uint32_t, uint32_t, uint32_t);

static NSString *const kSource = @R"(#include <metal_stdlib>
using namespace metal;
kernel void slow(device float *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    float v = i;
    for (int j = 0; j < 1000; j++) v = fma(v, 0.999f, 0.5f);
    o[i & 262143] = v;
}
kernel void fill(texture2d<float, access::write> t [[texture(0)]], device const float *o [[buffer(0)]],
                 constant float4 &c [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {
    t.write(c + (o[p.x] > 1e30f ? 1.0f : 0.0f), p);
})";

// One of eight colours, one bit per channel, at a point given in percent.
static int colourAt(CGImageRef image, int x, int y) {
    const size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
    uint8_t px[4] = {};
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(px, 1, 1, 8, 4, space, kCGImageAlphaPremultipliedLast);
    CGContextDrawImage(c, CGRectMake(-double(w) * x / 100, -double(h) * y / 100, w, h), image);
    CGContextRelease(c);
    CGColorSpaceRelease(space);
    return (px[0] > 127) | (px[1] > 127) << 1 | (px[2] > 127) << 2;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const int rounds = argc > 1 ? atoi(argv[1]) : 60, slow = argc > 2 ? MAX(atoi(argv[2]), 1) : 3;
        auto capture = (Capture)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        auto pipeline = [&](NSString *name) {
            return [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&error];
        };
        id<MTLComputePipelineState> slowState = pipeline(@"slow"), fillState = pipeline(@"fill");
        if (!capture || !slowState || !fillState) {
            fprintf(stderr, "setup: %s\n", error.localizedDescription.UTF8String ?: "no window capture");
            return 2;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> scratch = [device newBufferWithLength:1 << 20 options:MTLResourceStorageModePrivate];

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(60, 420, kSize, kSize / 2)
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        window.level = NSFloatingWindowLevel;
        window.contentView.wantsLayer = YES;
        [window orderFrontRegardless];
        CALayer *left = [CALayer layer], *right = [CALayer layer];
        left.frame = CGRectMake(0, 0, kSize / 2, kSize / 2);
        right.frame = CGRectMake(kSize / 2, 0, kSize / 2, kSize / 2);
        for (CALayer *l in @[ left, right ]) {
            l.opaque = YES;
            [window.contentView.layer addSublayer:l];
        }
        [CATransaction flush];
        const uint32_t windowId = (uint32_t)window.windowNumber;

        static IOSurfaceRef surface[2][kSurfaces];
        static id<MTLTexture> texture[2][kSurfaces];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:kSize
                                                                                     height:kSize
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeShared;
        for (int side = 0; side < 2; side++) {
            for (int i = 0; i < kSurfaces; i++) {
                surface[side][i] = IOSurfaceCreate((__bridge CFDictionaryRef) @{
                    (id)kIOSurfaceWidth : @(kSize),
                    (id)kIOSurfaceHeight : @(kSize),
                    (id)kIOSurfaceBytesPerElement : @4,
                    (id)kIOSurfacePixelFormat : @((unsigned)'BGRA')
                });
                texture[side][i] = [device newTextureWithDescriptor:td iosurface:surface[side][i] plane:0];
            }
        }

        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
          auto submit = [&](id<MTLTexture> target, int colour) {
              id<MTLCommandBuffer> cb = [queue commandBuffer];
              id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
              const float c[4] = {float(colour & 1), float(colour >> 1 & 1), float(colour >> 2 & 1), 1};
              [e setComputePipelineState:target ? fillState : slowState];
              [e setBuffer:scratch offset:0 atIndex:0];
              if (target) {
                  [e setTexture:target atIndex:0];
                  [e setBytes:c length:sizeof c atIndex:1];
                  [e dispatchThreads:MTLSizeMake(kSize, kSize, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
              } else {
                  [e dispatchThreads:MTLSizeMake(1 << 20, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
              }
              [e endEncoding];
              [cb commit];
              return cb;
          };
          int stale = 0, missing = 0;
          double busyMs = 0;
          usleep(300000);
          for (int n = 0; n < rounds; n++) {
              @autoreleasepool {
                  const int i = n % kSurfaces, colour = n % 6 + 1;
                  [submit(texture[0][i], colour) waitUntilCompleted];
                  id<MTLCommandBuffer> first = nil;
                  for (int k = 0; k < slow; k++) {
                      id<MTLCommandBuffer> cb = submit(nil, 0);
                      if (!first) first = cb;
                  }
                  id<MTLCommandBuffer> last = submit(texture[1][i], colour);
                  [last waitUntilScheduled];
                  const double start = CACurrentMediaTime();
                  [CATransaction begin];
                  [CATransaction setDisableActions:YES];
                  left.contents = (__bridge id)surface[0][i];
                  right.contents = (__bridge id)surface[1][i];
                  [CATransaction commit];
                  [CATransaction flush];
                  bool torn = false, shown = false;
                  while (!shown && CACurrentMediaTime() - start < 0.12) {
                      CGImageRef image = capture(CGRectNull, kCGWindowListOptionIncludingWindow, windowId,
                                                 kCGWindowImageBoundsIgnoreFraming | kCGWindowImageBestResolution);
                      if (!image) continue;
                      const int a = colourAt(image, 25, 50), b = colourAt(image, 75, 50);
                      CGImageRelease(image);
                      torn |= a == colour && b != colour;
                      shown = a == colour && b == colour;
                  }
                  [last waitUntilCompleted];
                  busyMs += (last.GPUEndTime - first.GPUStartTime) * 1e3;
                  stale += torn;
                  missing += !shown;
                  usleep(8000);
              }
          }
          printf("%s: %d of %d updates showed an unfinished surface, %d not on screen within 120 ms, "
                 "%d slow submissions, %.1f ms\n",
                 device.name.UTF8String, stale, rounds, missing, slow, busyMs / rounds);
          exit(stale != 0);
        });
        [NSApp run];
    }
    return 0;
}
