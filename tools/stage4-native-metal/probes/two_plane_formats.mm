// The two private pixel formats HDRProcessing reads HDR video through: MTLPixelFormatRGB8_420_2P (540, '420v'/'420f') and
// MTLPixelFormatRGB10_420_2P (543, 'x420'/'xf20'). One texture covers both planes and returns (Cr, Y, Cb, 1) without any
// colour conversion; sampling interpolates chroma linearly from the centre of each 2x2 block whatever the filter.
// Without them every PQ or HLG layer is black. The expected values are computed here and agree with an Apple M4 Pro.
//   clang++ -std=c++17 -fobjc-arc -O2 two_plane_formats.mm -framework Foundation -framework Metal -framework CoreVideo \
//     -framework IOSurface -o two_plane_formats && ./two_plane_formats
// Exit status 0: every sample is right. read() may return the nearest chroma instead (Adreno); it is reported, not failed.
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

static NSString *const kSource = @R"(
#include <metal_stdlib>
using namespace metal;
kernel void k(texture2d<float> t [[texture(0)]], device float4 *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {
    constexpr sampler nearestS(coord::pixel, filter::nearest, address::clamp_to_edge);
    constexpr sampler linearS(coord::pixel, filter::linear, address::clamp_to_edge);
    const uint i = 3 * (p.y * t.get_width() + p.x);
    out[i] = t.read(p);
    out[i + 1] = t.sample(nearestS, float2(p) + 0.5);
    out[i + 2] = t.sample(linearS, float2(p) + 0.5);
})";

constexpr int W = 64, H = 32;
static int luma(int x, int y) { return 40 + x + 4 * y; }
static int cb(int x, int y) { return 20 + 4 * x + y; }
static int cr(int x, int y) { return 220 - 3 * x - 2 * y; }
template <typename F> static float centred(F f, int x, int y) {
    const float u = std::clamp((x + 0.5f) / 2 - 0.5f, 0.0f, W / 2 - 1.0f), v = std::clamp((y + 0.5f) / 2 - 0.5f, 0.0f, H / 2 - 1.0f);
    const int x0 = int(u), y0 = int(v), x1 = std::min(x0 + 1, W / 2 - 1), y1 = std::min(y0 + 1, H / 2 - 1);
    const float a = u - x0, b = v - y0;
    return (1 - b) * ((1 - a) * f(x0, y0) + a * f(x1, y0)) + b * ((1 - a) * f(x0, y1) + a * f(x1, y1));
}

int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        id<MTLComputePipelineState> pso = library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"k"] error:&error] : nil;
        if (!pso) return printf("FAIL no pipeline: %s\n", error.description.UTF8String), 1;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const struct { uint32_t format; OSType surface; const char *name; bool ten; } cases[] = {
            {540, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, "540 420v", false},
            {540, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, "540 420f", false},
            {543, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, "543 x420", true},
            {543, kCVPixelFormatType_420YpCbCr10BiPlanarFullRange, "543 xf20", true}};
        int failed = 0;
        for (const auto &c : cases) {
            CVPixelBufferRef pixels = nullptr;
            CVPixelBufferCreate(nullptr, W, H, c.surface, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}}, &pixels);
            if (!pixels) return printf("FAIL %s: no pixel buffer\n", c.name), 1;
            CVPixelBufferLockBaseAddress(pixels, 0);
            for (int plane = 0; plane < 2; ++plane) {
                auto *base = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixels, plane));
                const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pixels, plane);
                for (int y = 0; y < H >> plane; ++y)
                    for (int x = 0; x < W >> plane; ++x)
                        for (int k = 0; k <= plane; ++k) {
                            const int v = !plane ? luma(x, y) : k ? cr(x, y) : cb(x, y), at = x * (plane + 1) + k;
                            if (c.ten) reinterpret_cast<uint16_t *>(base + y * stride)[at] = uint16_t(v * 4 << 6);
                            else base[y * stride + at] = uint8_t(v);
                        }
            }
            CVPixelBufferUnlockBaseAddress(pixels, 0);
            MTLTextureDescriptor *td = [MTLTextureDescriptor new];
            td.pixelFormat = static_cast<MTLPixelFormat>(c.format);
            td.width = W, td.height = H, td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> texture = [device newTextureWithDescriptor:td iosurface:CVPixelBufferGetIOSurface(pixels) plane:0];
            if (!texture) { printf("FAIL %s: no texture\n", c.name); ++failed; continue; }
            id<MTLBuffer> out = [device newBufferWithLength:W * H * 3 * 16 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setTexture:texture atIndex:0];
            [enc setBuffer:out offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [enc endEncoding];
            [cmd commit];
            [cmd waitUntilCompleted];
            // Codes of 8 bits. Apple rounds interpolated 8-bit chroma to a whole code, hence 0.6.
            const float scale = c.ten ? 1023.0f / 4 : 255.0f;
            int wrong = cmd.status == MTLCommandBufferStatusCompleted ? 0 : W * H * 3, nearestChroma = 0;
            float worst = 0;
            const float *v = static_cast<const float *>(out.contents);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    for (int s = 0; s < 3; ++s, v += 4) {
                        const float chroma = std::max(std::fabs(v[0] * scale - centred(cr, x, y)), std::fabs(v[2] * scale - centred(cb, x, y)));
                        const float rest = std::max(std::fabs(v[1] * scale - luma(x, y)), std::fabs(v[3] - 1) * 255);
                        const bool block = s == 0 && std::fabs(v[0] * scale - cr(x / 2, y / 2)) < 0.1f && std::fabs(v[2] * scale - cb(x / 2, y / 2)) < 0.1f;
                        if (rest > 0.1f || (chroma > 0.6f && !block)) ++wrong;
                        else if (chroma > 0.6f) ++nearestChroma;
                        else worst = std::max(worst, chroma);
                    }
            printf("%s %s: %d of %d values wrong, largest chroma difference %.2f, read() with nearest chroma %d\n", wrong ? "FAIL" : "ok", c.name, wrong, W * H * 3, worst, nearestChroma);
            failed += wrong != 0;
            CVPixelBufferRelease(pixels);
        }
        printf("%s\n", failed ? "FAIL" : "PASS");
        return failed != 0;
    }
}
