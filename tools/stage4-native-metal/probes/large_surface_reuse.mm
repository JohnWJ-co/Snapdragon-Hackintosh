// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc large_surface_reuse.mm -framework Foundation -framework IOSurface -framework Metal -o large_surface_reuse
//
// ImageIO decodes a large HEIC in more than a hundred tiles and makes a new texture on the same canvas for each. This
// does the same with surfaces of 32 to 145 MB: the GPU fills the surface and the CPU checks it, the CPU writes a block
// and the GPU copies it out. Every access uses a new texture. Also checks that the memory is given back when the
// owner of a surface lets go. Prints PASS or FAIL and the time of a lap (four surfaces: 32, 64, 138 MB and a small one).
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mach/mach.h>
#include <thread>
#include <unistd.h>
#include <vector>

static std::atomic<int> gBad{0};

static double now() { return CFAbsoluteTimeGetCurrent() * 1e3; }

static double footprint() {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
    return info.phys_footprint / 1048576.0;
}

static IOSurfaceRef makeSurface(int width, int height) {
    return IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(width), (id)kIOSurfaceHeight : @(height),
        (id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA')
    });
}

static id<MTLTexture> makeTexture(id<MTLDevice> device, IOSurfaceRef surface) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:IOSurfaceGetWidth(surface)
                                                                                   height:IOSurfaceGetHeight(surface)
                                                                                mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModeShared;
    return [device newTextureWithDescriptor:desc iosurface:surface plane:0];
}

static void run(id<MTLDevice> device, std::vector<IOSurfaceRef> surfaces, int laps, uint32_t seed) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLBuffer> out = [device newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared];
    for (int lap = 0; lap < laps; lap++) @autoreleasepool {
        IOSurfaceRef surface = surfaces[lap % surfaces.size()];
        const int width = (int)IOSurfaceGetWidth(surface), height = (int)IOSurfaceGetHeight(surface);
        const int x0 = (lap * 131) % (width - 64), y0 = (lap * 257) % (height - 64);
        const uint8_t value = (uint8_t)(seed + lap * 7);
        const uint32_t block = seed * 2654435761u + lap * 65537u;
        int wrong = 0;
        @autoreleasepool {
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = makeTexture(device, surface);
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(value / 255.0, value / 255.0, value / 255.0, value / 255.0);
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            wrong += commands.error != nil;
        }
        IOSurfaceLock(surface, 0, nullptr);
        uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(surface);
        const size_t stride = IOSurfaceGetBytesPerRow(surface);
        for (int y = 0; y < height; y += 97)
            for (int x = 0; x < width; x += 61) wrong += base[y * stride + x * 4] != value;
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) *(uint32_t *)(base + (y0 + y) * stride + (x0 + x) * 4) = block + y * 64 + x;
        IOSurfaceUnlock(surface, 0, nullptr);
        @autoreleasepool {
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            [blit copyFromTexture:makeTexture(device, surface) sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(x0, y0, 0) sourceSize:MTLSizeMake(64, 64, 1)
                         toBuffer:out destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256 * 64];
            [blit endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            wrong += commands.error != nil;
        }
        const uint32_t *copied = (const uint32_t *)out.contents;
        for (uint32_t i = 0; i < 4096; i++) wrong += copied[i] != block + i;
        if (wrong && gBad++ < 5) printf("lap %d, %d x %d: %d wrong\n", lap, width, height, wrong);
    }
}

int main() {
    @autoreleasepool {
        setlinebuf(stdout);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        IOSurfaceRef tiny = makeSurface(256, 256);
        run(device, {tiny}, 2, 1);
        CFRelease(tiny);
        const double before = footprint();

        IOSurfaceRef canvas = makeSurface(6016, 6016), wide = makeSurface(8192, 4626), square = makeSurface(4096, 4096);
        IOSurfaceRef video = makeSurface(3840, 2160), small = makeSurface(1024, 1024);
        double start = now();
        run(device, {canvas}, 40, 3);
        printf("one surface:   %5.1f ms a lap\n", (now() - start) / 40);
        start = now();
        run(device, {canvas, square, video, small}, 60, 5);
        printf("four in turn:  %5.1f ms a lap\n", (now() - start) / 60);
        start = now();
        std::thread first([&] { run(device, {canvas, small}, 60, 7); });
        std::thread second([&] { run(device, {square, video}, 60, 11); });
        std::thread third([&] { run(device, {wide}, 60, 13); });
        first.join();
        second.join();
        third.join();
        printf("three threads: %5.1f ms a lap\n", (now() - start) / 60);
        for (IOSurfaceRef surface : {canvas, wide, square, video, small}) CFRelease(surface);

        double peak = 0;
        for (int i = 0; i < 30; i++) {
            IOSurfaceRef surface = makeSurface(6016, 6016);
            run(device, {surface}, 1, i);
            CFRelease(surface);
            peak = std::max(peak, footprint() - before);
        }
        usleep(700000);
        const double after = footprint() - before;
        printf("30 new surfaces: at most %.0f MB still held, %.0f MB after 0.7 s\n", std::max(peak, 0.0), std::max(after, 0.0));
        if (after > 32) gBad++;

        // The mapping of a surface that its owner keeps goes away by itself; the next use must see the right pixels.
        IOSurfaceRef kept = makeSurface(6016, 6016);
        run(device, {kept}, 2, 21);
        usleep(500000);
        run(device, {kept}, 2, 22);
        CFRelease(kept);
        printf("%s\n", gBad ? "FAIL" : "PASS");
        return gBad != 0;
    }
}
