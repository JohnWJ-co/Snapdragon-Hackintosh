/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host test for the X1E CMIO format/pool helpers and the 420v BT.709 conversion.
 * Run on macOS: clang -fobjc-arc -framework Foundation -framework CoreMedia -framework CoreVideo
 *   -framework Accelerate -framework Metal -framework IOSurface -Itools/stage5-camera/cmio
 *   tools/stage5-camera/cmio/test_cmio_host.m -o /tmp/test_cmio_host && /tmp/test_cmio_host
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "X1ECameraFormats.h"

static int g_checks;
static int g_fails;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void fill_420v_case(uint8_t b, uint8_t g, uint8_t r, uint8_t wantY, uint8_t wantCb, uint8_t wantCr)
{
    uint8_t bgra[4 * 4 * 4];
    for (int i = 0; i < 16; ++i) { bgra[i * 4] = b; bgra[i * 4 + 1] = g; bgra[i * 4 + 2] = r; bgra[i * 4 + 3] = 255; }
    uint8_t y[4 * 4], uv[2 * 4];
    memset(y, 0, sizeof(y)); memset(uv, 0, sizeof(uv));
    x1e_isp_bgra_to_420v(bgra, 16, y, 4, uv, 4, 4, 4);
    for (int i = 0; i < 4; ++i) {
        CHECK(y[i] == wantY);
        for (int j = 0; j < 4; ++j) CHECK(y[i * 4 + j] == wantY);
    }
    for (int row = 0; row < 2; ++row) {
        for (int bx = 0; bx < 2; ++bx) {
            CHECK(uv[row * 4 + bx * 2] == wantCb);
            CHECK(uv[row * 4 + bx * 2 + 1] == wantCr);
        }
    }
}

static void test_420v_conversion(void)
{
    fill_420v_case(0, 0, 0, 16, 128, 128);
    fill_420v_case(255, 255, 255, 235, 128, 128);
    fill_420v_case(128, 128, 128, 126, 128, 128);
    fill_420v_case(0, 0, 255, 63, 102, 240);     /* red */
    fill_420v_case(0, 255, 0, 172, 42, 26);      /* green */
    fill_420v_case(255, 0, 0, 32, 240, 118);     /* blue */

    /* Invalid odd dimensions must not write. */
    uint8_t guardY[4] = { 0xAA, 0xAA, 0xAA, 0xAA };
    uint8_t guardUV[4] = { 0xBB, 0xBB, 0xBB, 0xBB };
    uint8_t bgra[16] = { 0 };
    x1e_isp_bgra_to_420v(bgra, 12, guardY, 3, guardUV, 3, 3, 3);
    for (int i = 0; i < 4; ++i) { CHECK(guardY[i] == 0xAA); CHECK(guardUV[i] == 0xBB); }
}

static void test_formats(void)
{
    CHECK(X1E_CMIO_FORMAT_COUNT == 6);
    CHECK(kX1ECameraFormats[0].is420v && kX1ECameraFormats[0].width == 1280 && kX1ECameraFormats[0].height == 720);
    CHECK(kX1ECameraFormats[1].is420v && kX1ECameraFormats[1].width == 1920 && kX1ECameraFormats[1].height == 1080);
    CHECK(kX1ECameraFormats[2].is420v && kX1ECameraFormats[2].width == 640 && kX1ECameraFormats[2].height == 480);
    for (NSUInteger i = 3; i < X1E_CMIO_FORMAT_COUNT; ++i)
        CHECK(!kX1ECameraFormats[i].is420v && kX1ECameraFormats[i].pixelFormat == kCVPixelFormatType_32BGRA);

    for (NSUInteger i = 0; i < X1E_CMIO_FORMAT_COUNT; ++i) {
        const X1ECameraFormatSpec *spec = &kX1ECameraFormats[i];
        CMFormatDescriptionRef desc = NULL;
        CHECK(x1eCmioMakeFormatDescription(spec, &desc));
        CHECK(desc != NULL);
        if (!desc) continue;
        CHECK(CMFormatDescriptionGetMediaSubType(desc) == spec->pixelFormat);
        CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(desc);
        CHECK((uint32_t)dim.width == spec->width && (uint32_t)dim.height == spec->height);
        CFTypeRef prim = CMFormatDescriptionGetExtension(desc, kCMFormatDescriptionExtension_ColorPrimaries);
        CFTypeRef xfer = CMFormatDescriptionGetExtension(desc, kCMFormatDescriptionExtension_TransferFunction);
        CFTypeRef ycbcr = CMFormatDescriptionGetExtension(desc, kCMFormatDescriptionExtension_YCbCrMatrix);
        CHECK(prim && CFEqual(prim, kCMFormatDescriptionColorPrimaries_ITU_R_709_2));
        if (spec->is420v) {
            CHECK(xfer && CFEqual(xfer, kCMFormatDescriptionTransferFunction_ITU_R_709_2));
            CHECK(ycbcr && CFEqual(ycbcr, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2));
        } else {
            CHECK(xfer && CFEqual(xfer, kCMFormatDescriptionTransferFunction_sRGB));
            CHECK(ycbcr == NULL);
        }
        CFRelease(desc);
    }
}

static void test_pools_and_metal(void)
{
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        printf("metal device: %s\n", dev ? dev.name.UTF8String : "(none)");
        CVMetalTextureCacheRef cache = NULL;
        if (dev) CHECK(CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, dev, NULL, &cache) == kCVReturnSuccess);

        /* A 1920x1080 gradient so 420v/BGRA output is not accidentally all-zero or all-white. */
        uint8_t *scratch = malloc(1920 * 1080 * 4);
        uint8_t *temp = malloc(1920 * 1080 * 4);
        CHECK(scratch && temp);
        if (scratch) {
            for (int y = 0; y < 1080; ++y)
                for (int x = 0; x < 1920; ++x) {
                    uint8_t *p = scratch + ((size_t)y * 1920 + x) * 4;
                    p[0] = (uint8_t)(x * 255 / 1919); /* B */
                    p[1] = (uint8_t)(y * 255 / 1079); /* G */
                    p[2] = (uint8_t)((x + y) & 255);  /* R */
                    p[3] = 255;
                }
        }
        for (NSUInteger i = 0; i < X1E_CMIO_FORMAT_COUNT; ++i) {
            const X1ECameraFormatSpec *spec = &kX1ECameraFormats[i];
            CVPixelBufferPoolRef pool = NULL;
            CHECK(x1eCmioMakePool(spec, &pool));
            CHECK(pool != NULL);
            if (!pool) continue;
            NSDictionary *aux = @{ (__bridge NSString *)kCVPixelBufferPoolAllocationThresholdKey : @(X1E_CMIO_POOL_BUFFERS) };
            CVPixelBufferRef pb[X1E_CMIO_POOL_BUFFERS] = { 0 };
            for (int b = 0; b < X1E_CMIO_POOL_BUFFERS; ++b) {
                CVReturn cvr = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
                    kCFAllocatorDefault, pool, (__bridge CFDictionaryRef)aux, &pb[b]);
                CHECK(cvr == kCVReturnSuccess && pb[b] != NULL);
                if (pb[b]) {
                    CHECK(CVPixelBufferGetPixelFormatType(pb[b]) == spec->pixelFormat);
                    CHECK((uint32_t)CVPixelBufferGetWidth(pb[b]) == spec->width);
                    CHECK((uint32_t)CVPixelBufferGetHeight(pb[b]) == spec->height);
                    CHECK(CVPixelBufferGetIOSurface(pb[b]) != NULL);
                }
            }
            if (pb[0] && scratch && temp) {
                x1eCmioAttachColorSpace(pb[0], spec);
                CFTypeRef prim = CVBufferCopyAttachment(pb[0], kCVImageBufferColorPrimariesKey, NULL);
                CFTypeRef xfer = CVBufferCopyAttachment(pb[0], kCVImageBufferTransferFunctionKey, NULL);
                CFTypeRef ycbcr = CVBufferCopyAttachment(pb[0], kCVImageBufferYCbCrMatrixKey, NULL);
                CHECK(prim && CFEqual(prim, kCVImageBufferColorPrimaries_ITU_R_709_2));
                if (spec->is420v) {
                    CHECK(xfer && CFEqual(xfer, kCVImageBufferTransferFunction_ITU_R_709_2));
                    CHECK(ycbcr && CFEqual(ycbcr, kCVImageBufferYCbCrMatrix_ITU_R_709_2));
                } else {
                    CHECK(xfer && CFEqual(xfer, kCVImageBufferTransferFunction_sRGB));
                    CHECK(ycbcr == NULL);
                }
                if (prim) CFRelease(prim);
                if (xfer) CFRelease(xfer);
                if (ycbcr) CFRelease(ycbcr);
                CHECK(x1eCmioRenderInto(scratch, temp, pb[0], spec));
                if (spec->is420v) {
                    CVPixelBufferLockBaseAddress(pb[0], kCVPixelBufferLock_ReadOnly);
                    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb[0], 0);
                    const uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb[0], 1);
                    const size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(pb[0], 0);
                    const size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(pb[0], 1);
                    int minY = 255, maxY = 0, minUV = 255, maxUV = 0;
                    for (uint32_t y0 = 0; y0 < spec->height; ++y0)
                        for (uint32_t x0 = 0; x0 < spec->width; ++x0) {
                            int v = y[(size_t)y0 * yPitch + x0];
                            if (v < minY) minY = v; if (v > maxY) maxY = v;
                        }
                    for (uint32_t y0 = 0; y0 < spec->height / 2; ++y0)
                        for (uint32_t x0 = 0; x0 < spec->width; ++x0) {
                            int v = uv[(size_t)y0 * uvPitch + x0];
                            if (v < minUV) minUV = v; if (v > maxUV) maxUV = v;
                        }
                    CVPixelBufferUnlockBaseAddress(pb[0], kCVPixelBufferLock_ReadOnly);
                    CHECK(minY >= 16 && maxY <= 235 && maxY > minY);
                    CHECK(minUV >= 16 && maxUV <= 240 && maxUV > minUV);
                    printf("  format %lu %ux%u 420v: Y[%d..%d] UV[%d..%d]\n", (unsigned long)i,
                           spec->width, spec->height, minY, maxY, minUV, maxUV);
                } else {
                    CVPixelBufferLockBaseAddress(pb[0], kCVPixelBufferLock_ReadOnly);
                    const uint8_t *p0 = CVPixelBufferGetBaseAddress(pb[0]);
                    const size_t pitch = CVPixelBufferGetBytesPerRow(pb[0]);
                    CHECK(p0 != NULL);
                    if (p0) {
                        int minv = 255, maxv = 0;
                        for (uint32_t yy = 0; yy < spec->height; yy += 31)
                            for (uint32_t xx = 0; xx < spec->width; xx += 31) {
                                int v = p0[(size_t)yy * pitch + (size_t)xx * 4];
                                if (v < minv) minv = v; if (v > maxv) maxv = v;
                            }
                        CHECK(maxv > minv);
                    }
                    CVPixelBufferUnlockBaseAddress(pb[0], kCVPixelBufferLock_ReadOnly);
                    printf("  format %lu %ux%u BGRA\n", (unsigned long)i, spec->width, spec->height);
                }
                IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb[0]);
                if (dev && surf) {
                    if (spec->is420v) {
                        CVImageBufferRef yImg = NULL, uvImg = NULL;
                        CVReturn r0 = CVMetalTextureCacheCreateTextureFromImage(
                            kCFAllocatorDefault, cache, pb[0], NULL, MTLPixelFormatR8Unorm,
                            spec->width, spec->height, 0, &yImg);
                        CVReturn r1 = CVMetalTextureCacheCreateTextureFromImage(
                            kCFAllocatorDefault, cache, pb[0], NULL, MTLPixelFormatRG8Unorm,
                            spec->width / 2, spec->height / 2, 1, &uvImg);
                        CHECK(r0 == kCVReturnSuccess && yImg && CVMetalTextureGetTexture(yImg));
                        CHECK(r1 == kCVReturnSuccess && uvImg && CVMetalTextureGetTexture(uvImg));
                        if (yImg) CFRelease(yImg);
                        if (uvImg) CFRelease(uvImg);
                        MTLTextureDescriptor *yd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                                     width:spec->width height:spec->height mipmapped:NO];
                        yd.storageMode = MTLStorageModeShared;
                        MTLTextureDescriptor *uvd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                                      width:spec->width / 2 height:spec->height / 2 mipmapped:NO];
                        uvd.storageMode = MTLStorageModeShared;
                        id<MTLTexture> yt = [dev newTextureWithDescriptor:yd iosurface:surf plane:0];
                        id<MTLTexture> uvt = [dev newTextureWithDescriptor:uvd iosurface:surf plane:1];
                        CHECK(yt != nil);
                        CHECK(uvt != nil);
                    } else {
                        CVImageBufferRef img = NULL;
                        CVReturn r = CVMetalTextureCacheCreateTextureFromImage(
                            kCFAllocatorDefault, cache, pb[0], NULL, MTLPixelFormatBGRA8Unorm,
                            spec->width, spec->height, 0, &img);
                        CHECK(r == kCVReturnSuccess && img && CVMetalTextureGetTexture(img));
                        if (img) CFRelease(img);
                        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                    width:spec->width height:spec->height mipmapped:NO];
                        d.storageMode = MTLStorageModeShared;
                        id<MTLTexture> t = [dev newTextureWithDescriptor:d iosurface:surf plane:0];
                        CHECK(t != nil);
                    }
                }
            }
            for (int b = 0; b < X1E_CMIO_POOL_BUFFERS; ++b)
                if (pb[b]) CVPixelBufferRelease(pb[b]);
            CVPixelBufferPoolFlush(pool, kCVPixelBufferPoolFlushExcessBuffers);
            CVPixelBufferPoolRelease(pool);
        }
        if (cache) CFRelease(cache);
        free(temp);
        free(scratch);
    }
}

int main(void)
{
    @autoreleasepool {
        test_420v_conversion();
        test_formats();
        test_pools_and_metal();
        printf("test_cmio_host: %d checks, %d failures\n", g_checks, g_fails);
        return g_fails ? 1 : 0;
    }
}
