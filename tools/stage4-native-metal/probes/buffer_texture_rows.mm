// SPDX-License-Identifier: MIT
// clang++ -O2 -std=c++17 -fobjc-arc buffer_texture_rows.mm -framework Foundation -framework Metal \
//     -o buffer_texture_rows
// ./buffer_texture_rows [cases] [seed]
//
// Random buffer <-> texture copies checked byte by byte on the CPU, including the bytes that must stay untouched. Most
// row pitches are not a multiple of 64 bytes. Case 0 is the 2808x1580 BGRA8 upload (11232 bytes per row) that used to
// block the GPU for 0.7 to 1.0 s; the slowest copy is printed at the end.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

struct Format {
    MTLPixelFormat format;
    unsigned bytes;
    const char *name;
};
static const Format kFormats[] = {
    {MTLPixelFormatBGRA8Unorm, 4, "bgra8"},     {MTLPixelFormatR8Unorm, 1, "r8"},
    {MTLPixelFormatRG8Unorm, 2, "rg8"},         {MTLPixelFormatRGBA8Unorm_sRGB, 4, "rgba8_srgb"},
    {MTLPixelFormatRGBA16Float, 8, "rgba16f"},  {MTLPixelFormatRGBA32Float, 16, "rgba32f"},
    {MTLPixelFormatRGBA32Sint, 16, "rgba32i"},  {MTLPixelFormatR32Float, 4, "r32f"},
    {MTLPixelFormatRGB10A2Unorm, 4, "rgb10a2"}, {MTLPixelFormatRGBA8Snorm, 4, "rgba8_snorm"},
};
struct Area {
    unsigned x, y, w, h;
};
static std::mt19937 rng;
static unsigned between(unsigned lo, unsigned hi) { return lo + rng() % (hi - lo + 1); }

// Random bytes without NaNs and without the snorm value that has two encodings.
static void randomize(id<MTLBuffer> buffer, const Format &f) {
    auto *p = static_cast<uint8_t *>(buffer.contents);
    for (size_t i = 0; i < buffer.length; i++) {
        p[i] = uint8_t(rng() >> 11);
        if (f.format == MTLPixelFormatRGBA8Snorm && p[i] == 0x80) p[i] = 0x7f;
        if (f.bytes >= 4 && strchr(f.name, 'f') && (i & 1)) p[i] &= 0x3f;
    }
}

static void copy(id<MTLBlitCommandEncoder> e, id<MTLTexture> t, id<MTLBuffer> b, size_t offset, size_t pitch, Area r,
                 bool toBuffer) {
    const MTLOrigin origin = MTLOriginMake(r.x, r.y, 0);
    const MTLSize size = MTLSizeMake(r.w, r.h, 1);
    if (toBuffer)
        [e copyFromTexture:t
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:origin
                          sourceSize:size
                            toBuffer:b
                   destinationOffset:offset
              destinationBytesPerRow:pitch
            destinationBytesPerImage:pitch * r.h];
    else
        [e copyFromBuffer:b
                   sourceOffset:offset
              sourceBytesPerRow:pitch
            sourceBytesPerImage:pitch * r.h
                     sourceSize:size
                      toTexture:t
               destinationSlice:0
               destinationLevel:0
              destinationOrigin:origin];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const int cases = argc > 1 ? atoi(argv[1]) : 200;
        rng.seed(argc > 2 ? atoi(argv[2]) : 1);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        auto run = [&](auto encode) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            encode(e);
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            return cb;
        };
        int bad = 0, unaligned = 0;
        double slowest = 0;
        char slowestCase[160] = "";
        for (int n = 0; n < cases; n++) {
            @autoreleasepool {
                Format f = kFormats[n < 20 ? 0 : between(0, 9)];
                const bool big = n % 25 == 0;
                unsigned tw = big ? between(1500, 4000) : between(1, 700),
                         th = big ? between(500, 2200) : between(1, 300);
                if (n == 0) tw = 2808, th = 1580;
                if (n == 25) tw = 16384, th = 3, f = kFormats[5];
                if (n == 50) tw = 3, th = 16384, f = kFormats[0];
                Area r = {0, 0, tw, th};
                if (n % 3) {
                    r.w = between(1, tw), r.h = between(1, th);
                    r.x = between(0, tw - r.w), r.y = between(0, th - r.h);
                }
                const unsigned unit = std::max(4u, f.bytes);
                size_t pitch = r.w * f.bytes + (n && between(0, 2) ? between(0, 40) * unit : 0);
                while (pitch % 4 || pitch % f.bytes) pitch++;
                const size_t offset = n && between(0, 1) ? between(0, 60) * unit : 0;
                const bool toBuffer = n & 1;
                unaligned += (pitch & 63) != 0;

                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f.format
                                                                                              width:tw
                                                                                             height:th
                                                                                          mipmapped:NO];
                td.storageMode = between(0, 3) ? MTLStorageModeShared : MTLStorageModePrivate;
#if TARGET_CPU_X86_64
                td.storageMode = MTLStorageModePrivate;
#endif
                td.usage = MTLTextureUsageShaderRead | (between(0, 1) ? MTLTextureUsageRenderTarget : 0);
                id<MTLTexture> texture = [device newTextureWithDescriptor:td];
                const size_t row = size_t(tw) * f.bytes, fullPitch = (row + 255) & ~size_t(255);
                id<MTLBuffer> before = [device newBufferWithLength:fullPitch * th options:0];
                id<MTLBuffer> after = [device newBufferWithLength:fullPitch * th options:0];
                id<MTLBuffer> buffer = [device newBufferWithLength:offset + pitch * r.h + 256 options:0];
                randomize(before, f);
                randomize(buffer, f);
                auto *b = static_cast<uint8_t *>(buffer.contents);
                std::vector<uint8_t> wantBuffer(b, b + buffer.length);
                auto *t = static_cast<uint8_t *>(before.contents);
                std::vector<uint8_t> wantTexture(t, t + before.length);
                for (unsigned y = 0; y < r.h; y++) {
                    const size_t inTexture = (r.y + y) * fullPitch + size_t(r.x) * f.bytes,
                                 inBuffer = offset + y * pitch;
                    if (toBuffer)
                        memcpy(&wantBuffer[inBuffer], t + inTexture, r.w * f.bytes);
                    else
                        memcpy(&wantTexture[inTexture], b + inBuffer, r.w * f.bytes);
                }

                const Area all = {0, 0, tw, th};
                run([&](auto e) { copy(e, texture, before, 0, fullPitch, all, false); });
                id<MTLCommandBuffer> cb = run([&](auto e) { copy(e, texture, buffer, offset, pitch, r, toBuffer); });
                run([&](auto e) { copy(e, texture, after, 0, fullPitch, all, true); });

                char name[160];
                snprintf(name, sizeof name, "case %d %s %s %ux%u, rect %ux%u+%u+%u, pitch %zu, offset %zu", n,
                         toBuffer ? "to buffer" : "to texture", f.name, tw, th, r.w, r.h, r.x, r.y, pitch, offset);
                const double ms = (cb.GPUEndTime - cb.GPUStartTime) * 1e3;
                if (ms > slowest) slowest = ms, strcpy(slowestCase, name);
                int rows = 0;
                for (unsigned y = 0; y < th; y++)
                    rows += memcmp(&wantTexture[y * fullPitch], (uint8_t *)after.contents + y * fullPitch, row) != 0;
                const bool bufferWrong = memcmp(wantBuffer.data(), b, buffer.length) != 0;
                if (rows || bufferWrong || cb.error) {
                    if (++bad <= 8)
                        printf("BAD %s: %d texture rows%s %s\n", name, rows, bufferWrong ? ", buffer" : "",
                               cb.error.localizedDescription.UTF8String ?: "");
                }
            }
        }
        printf("%s: %d of %d copies wrong, %d with an unaligned pitch; slowest %.2f ms: %s\n", device.name.UTF8String,
               bad, cases, unaligned, slowest, slowestCase);
        return bad != 0;
    }
}
