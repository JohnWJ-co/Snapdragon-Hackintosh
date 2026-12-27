// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc backdrop_vibrancy.mm -framework Foundation -framework Metal -framework QuartzCore \
//     -framework CoreGraphics -o backdrop_vibrancy
//
// The layer tree of an inactive Finder sidebar, rendered off screen by CARenderer: black text at half opacity over a
// light background, composited with the vibrancy filters. The reference values are what Apple M4 Pro draws. When the
// Metal device does not report memoryless render targets, CoreAnimation drops the 50 % opacity for inputBackdropAware
// layers and the text comes out as 0 (Intel Macs with AMD GPUs do that too).
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

@interface NSObject (FilterSPI)
+ (id)filterWithType:(NSString *)type;
@end

static constexpr int kWidth = 512, kHeight = 256;
static const char *kRows[] = {"backdrop aware", "clamped", "plain"};
static const char *kColumns[] = {"one child", "two children", "image, half opaque layer", "half opaque image"};
static const int kWant[3][4] = {{0x71, 0x78, 0x71, 0x71}, {0x71, 0x71, 0x71, 0x71}, {0x71, 0x71, 0x71, 0x71}};

static id vibrancy(bool backdropAware, bool clamp) {
    id filter = [NSClassFromString(@"CAFilter") filterWithType:@"vibrantColorMatrixSourceOver"];
    const float m[20] = {1, 0, 0, 0, -1, 0, 1, 0, 0, -1, 0, 0, 1, 0, -1, 0, 0, 0, 1, 0};
    [filter setValue:[NSValue valueWithBytes:m objCType:"{CAColorMatrix=ffffffffffffffffffff}"]
              forKey:@"inputColorMatrix"];
    [filter setValue:@(backdropAware) forKey:@"inputBackdropAware"];
    [filter setValue:@(clamp) forKey:@"inputClamp"];
    return filter;
}

static CALayer *textLayer(double alpha) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, 80, 24, 8, 0, space,
                                           uint32_t(kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Little);
    CGContextSetRGBFillColor(c, 0, 0, 0, alpha);
    CGContextFillRect(c, CGRectMake(8, 4, 64, 16));
    CALayer *layer = [CALayer layer];
    layer.contents = CFBridgingRelease(CGBitmapContextCreateImage(c));
    layer.frame = CGRectMake(0, 0, 80, 24);
    CGContextRelease(c);
    CGColorSpaceRelease(space);
    return layer;
}

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:kWidth
                                                                                     height:kHeight
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, kWidth, kHeight);
        root.backgroundColor = CGColorCreateSRGB(0.945, 0.945, 0.945, 1);
        for (int row = 0; row < 3; row++) {
            for (int column = 0; column < 4; column++) {
                CALayer *group = column < 2 ? [CALayer layer] : textLayer(column == 2 ? 1 : 0.5);
                group.frame = CGRectMake(20 + column * 110, 20 + row * 70, 80, 24);
                if (column < 2) [group addSublayer:textLayer(1)];
                if (column == 1) {
                    CALayer *second = textLayer(1);
                    second.frame = CGRectMake(10, 6, 60, 12);
                    [group addSublayer:second];
                }
                if (column < 3) group.opacity = 0.5;
                group.compositingFilter = vibrancy(row == 0, row < 2);
                [root addSublayer:group];
            }
        }
        CARenderer *renderer = [CARenderer rendererWithMTLTexture:target
                                                          options:@{kCARendererMetalCommandQueue : queue}];
        renderer.layer = root;
        renderer.bounds = root.frame;
        [CATransaction flush];
        const NSUInteger pitch = kWidth * 4;
        id<MTLBuffer> out = [device newBufferWithLength:pitch * kHeight options:MTLResourceStorageModeShared];
        auto *px = static_cast<const uint8_t *>(out.contents);
        int failures = 0;
        const double start = CACurrentMediaTime();
        // CoreAnimation changes its layer caching after a few seconds of an unchanged tree, so look for five.
        for (int frame = 0; frame < 300; frame++) {
            [renderer beginFrameAtTime:start + frame / 60.0 timeStamp:NULL];
            [renderer addUpdateRect:root.frame];
            [renderer render];
            [renderer endFrame];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:target
                             sourceSlice:0
                             sourceLevel:0
                            sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:MTLSizeMake(kWidth, kHeight, 1)
                                toBuffer:out
                       destinationOffset:0
                  destinationBytesPerRow:pitch
                destinationBytesPerImage:pitch * kHeight];
            [b endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            for (int i = 0; i < 12; i++) {
                const int row = i / 4, column = i % 4, x = 20 + column * 110 + 40, y = 20 + row * 70 + 12;
                // Either vertical orientation: the text is darker than the background.
                const int got = std::min(px[y * pitch + x * 4 + 1], px[(kHeight - 1 - y) * pitch + x * 4 + 1]);
                const bool wrong = abs(got - kWant[row][column]) > 2;
                if (wrong && failures < 12)
                    printf("frame %d, %s, %s: %02x, want %02x\n", frame, kRows[row], kColumns[column], got,
                           kWant[row][column]);
                failures += wrong;
            }
        }
        printf("%s: %d of %d samples wrong\n", device.name.UTF8String, failures, 300 * 12);
        return failures != 0;
    }
}
