// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc resource_completion.mm -framework Foundation -framework Metal \
//     -o resource_completion
//
// -isComplete, -isWriteComplete and -waitUntilComplete of a resource that a command buffer is still using. Apple's
// OpenGL layer asks them before it rewrites or recycles a resource. Apple's own driver (checked on M4 Pro) answers NO
// from the moment the command buffer is scheduled until the GPU has finished. Heap resources are not covered: there
// Apple's driver always answers YES.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>

@protocol ResourceSPI
- (BOOL)isComplete;
- (BOOL)isWriteComplete;
- (void)waitUntilComplete;
@end

static NSString *const kSource = @R"(#include <metal_stdlib>
using namespace metal;
kernel void slow(device float *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    float v = i;
    for (int j = 0; j < 3000; j++) v = fma(v, 0.999f, 0.5f);
    o[i & 262143] = v;
}
kernel void fill(texture2d<float, access::write> t [[texture(0)]], device float *b [[buffer(0)]],
                 uint2 p [[thread_position_in_grid]]) {
    t.write(float4(1), p);
    b[p.x] = 1;
})";

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        auto slow = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"slow"] error:&error];
        auto fill = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fill"] error:&error];
        if (!slow || !fill) {
            fprintf(stderr, "setup: %s\n", error.localizedDescription.UTF8String);
            return 2;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> scratch = [device newBufferWithLength:1 << 20 options:MTLResourceStorageModePrivate];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:64
                                                                                     height:64
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
        id<MTLTexture> texture = [device newTextureWithDescriptor:td];
        NSDictionary<NSString *, id<MTLResource>> *resources = @{
            @"buffer" : [device newBufferWithLength:4096 options:MTLResourceStorageModeShared],
            @"texture" : texture,
            @"texture view" : [texture newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB],
        };
        int failures = 0;
        for (NSString *name in resources) {
            id<ResourceSPI> r = (id<ResourceSPI>)resources[name];
            if (![(id)r respondsToSelector:@selector(isComplete)]) {
                printf("%s: no completion SPI on %s\n", name.UTF8String, device.name.UTF8String);
                return 2;
            }
            int early = 0, late = 0, earlyWait = 0, checked = 0;
            for (int n = 0; n < 20; n++) {
                @autoreleasepool {
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                    [e setComputePipelineState:slow];
                    [e setBuffer:scratch offset:0 atIndex:0];
                    [e dispatchThreads:MTLSizeMake(1 << 20, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
                    [e setComputePipelineState:fill];
                    [e setTexture:texture atIndex:0];
                    [e setBuffer:(id<MTLBuffer>)resources[@"buffer"] offset:0 atIndex:0];
                    [e dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    [e endEncoding];
                    [cb commit];
                    [cb waitUntilScheduled];
                    const bool answer = [r isComplete] || [r isWriteComplete];
                    // Only meaningful while the command buffer is certainly still running.
                    if (cb.status < MTLCommandBufferStatusCompleted) {
                        checked++;
                        early += answer;
                        [r waitUntilComplete];
                        earlyWait += cb.GPUEndTime == 0 && ![r isComplete];
                    }
                    [cb waitUntilCompleted];
                    late += ![r isComplete] || ![r isWriteComplete];
                }
            }
            printf("%-13s in use: %2d of %d answers said complete; wait returned early %d; still busy afterwards %d\n",
                   name.UTF8String, early, checked, earlyWait, late);
            failures += early || earlyWait || late || !checked;
        }
        return failures != 0;
    }
}
