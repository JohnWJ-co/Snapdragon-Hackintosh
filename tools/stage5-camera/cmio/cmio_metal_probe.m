/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * CMIO -> Metal probe for issue UX-33 (WeChat white flash / Tencent Meeting white blocks).
 *
 * It reproduces the camera extension's CVPixelBufferPool -> IOSurface -> CVMetalTextureCache/MTLTexture ->
 * render-pass -> IOSurface readback path offscreen, without TCC/GUI or a camera stream. Run on the Mac
 * and on the Yoga (as mosx, over SSH) to separate CMIO output/pool configuration from the NativeMetal
 * IOSurface/texture/render path.
 *
 * Build:
 *   clang -fobjc-arc -O2 -framework Foundation -framework CoreMedia -framework CoreVideo \
 *     -framework Accelerate -framework Metal -framework IOSurface \
 *     -Itools/stage5-camera/cmio tools/stage5-camera/cmio/cmio_metal_probe.m -o /tmp/cmio_metal_probe
 * Usage: cmio_metal_probe [--old-pool] [--no-render]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "X1ECameraFormats.h"

static CVPixelBufferPoolRef makePool(const X1ECameraFormatSpec *spec, BOOL metalCompat, int minCount)
{
    NSMutableDictionary *poolAttrs = [NSMutableDictionary dictionary];
    if (minCount > 0) poolAttrs[(id)kCVPixelBufferPoolMinimumBufferCountKey] = @(minCount);
    NSMutableDictionary *pbAttrs = [@{
        (id)kCVPixelBufferPixelFormatTypeKey : @(spec->pixelFormat),
        (id)kCVPixelBufferWidthKey : @(spec->width),
        (id)kCVPixelBufferHeightKey : @(spec->height),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    } mutableCopy];
    if (metalCompat) pbAttrs[(id)kCVPixelBufferMetalCompatibilityKey] = @YES;
    CVPixelBufferPoolRef pool = NULL;
    CVReturn r = CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                                         (__bridge CFDictionaryRef)pbAttrs, &pool);
    if (r != kCVReturnSuccess) return NULL;
    return pool;
}

static const char *kShaderSrc =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VOut { float4 pos [[position]]; float2 uv; };\n"
    "vertex VOut vs(uint vid [[vertex_id]]) {\n"
    "  float x = float(vid & 1u), y = float((vid >> 1) & 1u);\n"
    "  VOut o; o.pos = float4(x * 2.0 - 1.0, y * 2.0 - 1.0, 0.0, 1.0); o.uv = float2(x, 1.0 - y); return o;\n"
    "}\n"
    "fragment float4 fs_bgra(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "  return tex.sample(s, in.uv);\n"
    "}\n"
    "fragment float4 fs_420v(VOut in [[stage_in]], texture2d<float> ytex [[texture(0)]],\n"
    "                        texture2d<float> uvtex [[texture(1)]], sampler s [[sampler(0)]]) {\n"
    "  float y = ytex.sample(s, in.uv).r;\n"
    "  float2 uv = uvtex.sample(s, in.uv).rg;\n"
    "  float yy = (y * 255.0 - 16.0) / 219.0;\n"
    "  float cb = (uv.x * 255.0 - 128.0) / 224.0;\n"
    "  float cr = (uv.y * 255.0 - 128.0) / 224.0;\n"
    "  float r = yy + 1.5748 * cr;\n"
    "  float g = yy - 0.1873 * cb - 0.4681 * cr;\n"
    "  float b = yy + 1.8556 * cb;\n"
    "  return float4(saturate(float3(r, g, b)), 1.0);\n"
    "}\n";

int main(int argc, char **argv)
{
    @autoreleasepool {
        setbuf(stdout, NULL);
        BOOL oldPool = NO, noRender = NO;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--old-pool")) oldPool = YES;
            else if (!strcmp(argv[i], "--no-render")) noRender = YES;
            else if (!strcmp(argv[i], "--help")) {
                puts("usage: cmio_metal_probe [--old-pool] [--no-render]");
                return 0;
            }
        }
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { puts("FAIL: MTLCreateSystemDefaultDevice returned nil"); return 2; }
        printf("device: %s\n", dev.name.UTF8String);
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        CVMetalTextureCacheRef cache = NULL;
        if (CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, dev, NULL, &cache) != kCVReturnSuccess) {
            puts("FAIL: CVMetalTextureCacheCreate failed");
            return 2;
        }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(kShaderSrc) options:nil error:&err];
        if (!lib) printf("shader_library: NIL error=%s\n", err ? err.localizedDescription.UTF8String : "none");
        id<MTLFunction> fsBgra = lib ? [lib newFunctionWithName:@"fs_bgra"] : nil;
        id<MTLFunction> fs420v = lib ? [lib newFunctionWithName:@"fs_420v"] : nil;
        id<MTLFunction> vsFn = lib ? [lib newFunctionWithName:@"vs"] : nil;
        id<MTLRenderPipelineState> pipeBgra = nil, pipe420v = nil;
        if (vsFn && fsBgra) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vsFn;
            pd.fragmentFunction = fsBgra;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            pipeBgra = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!pipeBgra) printf("pipeline_bgra: NIL error=%s\n", err ? err.localizedDescription.UTF8String : "none");
        }
        if (vsFn && fs420v) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vsFn;
            pd.fragmentFunction = fs420v;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            pipe420v = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!pipe420v) printf("pipeline_420v: NIL error=%s\n", err ? err.localizedDescription.UTF8String : "none");
        }
        id<MTLSamplerState> sampler = nil;
        {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear;
            sd.magFilter = MTLSamplerMinMagFilterLinear;
            sampler = [dev newSamplerStateWithDescriptor:sd];
        }

        uint8_t *scratch = malloc(1920 * 1080 * 4);
        uint8_t *temp = malloc(1920 * 1080 * 4);
        if (scratch) {
            for (int y = 0; y < 1080; ++y)
                for (int x = 0; x < 1920; ++x) {
                    uint8_t *p = scratch + ((size_t)y * 1920 + x) * 4;
                    /* Low-saturation gradient (mid-gray..yellow) so white blowout is visible. */
                    p[0] = (uint8_t)(32 + x * 96 / 1919);
                    p[1] = (uint8_t)(32 + y * 96 / 1079);
                    p[2] = (uint8_t)(32 + (x + y) * 64 / 2998);
                    p[3] = 255;
                }
        }

        int failures = 0;
        const NSUInteger testIdx[] = { 0, 3, 1, 4 };  /* 720p420v, 720pBGRA, 1080p420v, 1080pBGRA */
        for (unsigned ti = 0; ti < sizeof(testIdx) / sizeof(testIdx[0]); ++ti) {
            const X1ECameraFormatSpec *spec = &kX1ECameraFormats[testIdx[ti]];
            CVPixelBufferPoolRef pool = makePool(spec, oldPool ? NO : YES, oldPool ? 0 : X1E_CMIO_POOL_BUFFERS);
            printf("\n[%s %ux%u %s] pool=%s\n", oldPool ? "old" : "new", spec->width, spec->height,
                   spec->is420v ? "420v" : "BGRA", pool ? "OK" : "NIL");
            if (!pool) { failures++; continue; }
            CVPixelBufferRef pb = NULL;
            CVReturn cvr;
            if (oldPool) cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
            else {
                NSDictionary *aux = @{ (id)kCVPixelBufferPoolAllocationThresholdKey : @(X1E_CMIO_POOL_BUFFERS) };
                cvr = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(kCFAllocatorDefault, pool,
                                                                          (__bridge CFDictionaryRef)aux, &pb);
            }
            printf("  buffer create=%d pb=%s\n", cvr, pb ? "OK" : "NIL");
            if (cvr != kCVReturnSuccess || !pb) { failures++; CVPixelBufferPoolRelease(pool); continue; }
            x1eCmioAttachColorSpace(pb, spec);
            BOOL rendered = x1eCmioRenderInto(scratch, temp, pb, spec);
            printf("  fill=%s\n", rendered ? "OK" : "FAIL");
            if (!rendered) failures++;
            IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
            printf("  iosurface=%s", surf ? "OK" : "NIL");
            if (surf) printf(" bpr=%zu planes=%zu", IOSurfaceGetBytesPerRow(surf), IOSurfaceGetPlaneCount(surf));
            printf("\n");

            id<MTLTexture> yTex = nil, uvTex = nil, bgraTex = nil;
            if (surf) {
                if (spec->is420v) {
                    CVImageBufferRef yi = NULL, uvi = NULL;
                    CVReturn r0 = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, pb, NULL,
                        MTLPixelFormatR8Unorm, spec->width, spec->height, 0, &yi);
                    CVReturn r1 = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, pb, NULL,
                        MTLPixelFormatRG8Unorm, spec->width / 2, spec->height / 2, 1, &uvi);
                    yTex = yi ? CVMetalTextureGetTexture(yi) : nil;
                    uvTex = uvi ? CVMetalTextureGetTexture(uvi) : nil;
                    printf("  cvmetal: Y=%s(r=%d) UV=%s(r=%d)\n", yTex ? "OK" : "NIL", r0, uvTex ? "OK" : "NIL", r1);
                    if (!yTex || !uvTex) failures++;
                    MTLTextureDescriptor *yd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                                 width:spec->width height:spec->height mipmapped:NO];
                    yd.storageMode = MTLStorageModeShared;
                    MTLTextureDescriptor *uvd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                                  width:spec->width / 2 height:spec->height / 2 mipmapped:NO];
                    uvd.storageMode = MTLStorageModeShared;
                    id<MTLTexture> yt = [dev newTextureWithDescriptor:yd iosurface:surf plane:0];
                    id<MTLTexture> uvt = [dev newTextureWithDescriptor:uvd iosurface:surf plane:1];
                    printf("  direct-iosurface: Y=%s UV=%s\n", yt ? "OK" : "NIL", uvt ? "OK" : "NIL");
                    if (!yt || !uvt) failures++;
                    if (yi) CFRelease(yi);
                    if (uvi) CFRelease(uvi);
                } else {
                    CVImageBufferRef bi = NULL;
                    CVReturn r0 = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, pb, NULL,
                        MTLPixelFormatBGRA8Unorm, spec->width, spec->height, 0, &bi);
                    bgraTex = bi ? CVMetalTextureGetTexture(bi) : nil;
                    printf("  cvmetal: BGRA=%s(r=%d)\n", bgraTex ? "OK" : "NIL", r0);
                    if (!bgraTex) failures++;
                    MTLTextureDescriptor *bd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                 width:spec->width height:spec->height mipmapped:NO];
                    bd.storageMode = MTLStorageModeShared;
                    id<MTLTexture> bt = [dev newTextureWithDescriptor:bd iosurface:surf plane:0];
                    printf("  direct-iosurface: BGRA=%s\n", bt ? "OK" : "NIL");
                    if (!bt) failures++;
                    if (bi) CFRelease(bi);
                }
            } else failures++;

            if (!noRender && surf && ((spec->is420v && yTex && uvTex && pipe420v) || (!spec->is420v && bgraTex && pipeBgra))) {
                const X1ECameraFormatSpec *dstSpec = spec;
                if (spec->is420v) {
                    for (NSUInteger di2 = 0; di2 < X1E_CMIO_FORMAT_COUNT; ++di2)
                        if (!kX1ECameraFormats[di2].is420v &&
                            kX1ECameraFormats[di2].width == spec->width &&
                            kX1ECameraFormats[di2].height == spec->height) {
                            dstSpec = &kX1ECameraFormats[di2];
                            break;
                        }
                }
                CVPixelBufferPoolRef dstPool = makePool(dstSpec, YES, 4);
                CVPixelBufferRef dstPb = NULL;
                CVReturn dr = dstPool ? CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, dstPool, &dstPb)
                                      : kCVReturnError;
                id<MTLTexture> dstTex = nil;
                CVImageBufferRef di = NULL;
                if (dr == kCVReturnSuccess && dstPb) {
                    if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, dstPb, NULL,
                            MTLPixelFormatBGRA8Unorm, spec->width, spec->height, 0, &di) == kCVReturnSuccess && di)
                        dstTex = CVMetalTextureGetTexture(di);
                }
                if (dstTex && queue) {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = dstTex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 1, 1); /* magenta if untouched */
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    [enc setRenderPipelineState:spec->is420v ? pipe420v : pipeBgra];
                    [enc setFragmentTexture:(spec->is420v ? yTex : bgraTex) atIndex:0];
                    if (spec->is420v) [enc setFragmentTexture:uvTex atIndex:1];
                    [enc setFragmentSamplerState:sampler atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    printf("  render: status=%ld error=%s\n", (long)cb.status,
                           cb.error ? cb.error.localizedDescription.UTF8String : "none");
                    if (cb.status != MTLCommandBufferStatusCompleted) failures++;
                    if (dstPb) {
                        CVPixelBufferLockBaseAddress(dstPb, kCVPixelBufferLock_ReadOnly);
                        const uint8_t *base = CVPixelBufferGetBaseAddress(dstPb);
                        size_t pitch = CVPixelBufferGetBytesPerRow(dstPb);
                        if (base) {
                            int white = 0, magenta = 0, samples = 0, minv = 255, maxv = 0;
                            for (uint32_t yy = 0; yy < spec->height; yy += 17)
                                for (uint32_t xx = 0; xx < spec->width; xx += 17) {
                                    const uint8_t *p = base + (size_t)yy * pitch + (size_t)xx * 4;
                                    samples++;
                                    if (p[0] > 250 && p[1] > 250 && p[2] > 250) white++;
                                    if (p[0] > 250 && p[1] < 5 && p[2] > 250) magenta++;
                                    if (p[1] < minv) minv = p[1];
                                    if (p[1] > maxv) maxv = p[1];
                                }
                            printf("  readback: samples=%d white=%d magenta=%d green[%d..%d]\n",
                                   samples, white, magenta, minv, maxv);
                            if (white * 10 > samples || magenta > 0 || maxv <= minv) failures++;
                        }
                        CVPixelBufferUnlockBaseAddress(dstPb, kCVPixelBufferLock_ReadOnly);
                    }
                } else {
                    printf("  render: skipped (dstTexture=%s queue=%s)\n", dstTex ? "OK" : "NIL", queue ? "OK" : "NIL");
                    failures++;
                }
                if (di) CFRelease(di);
                if (dstPb) CVPixelBufferRelease(dstPb);
                if (dstPool) CVPixelBufferPoolRelease(dstPool);
            }
            CVPixelBufferRelease(pb);
            CVPixelBufferPoolFlush(pool, kCVPixelBufferPoolFlushExcessBuffers);
            CVPixelBufferPoolRelease(pool);
        }
        if (cache) CFRelease(cache);
        free(temp);
        free(scratch);
        printf("\nPROBE_RESULT: %s (failures=%d)\n", failures ? "FAIL" : "PASS", failures);
        return failures ? 1 : 0;
    }
}
