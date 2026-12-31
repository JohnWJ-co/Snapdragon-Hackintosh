/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECameraFormats.h: shared format table, CoreMedia format descriptions, CVPixelBuffer pools and
 * BGRA scaling for the X1E CMIO camera extension and its host tests.
 *
 * 420v BT.709 (video range) is advertised first, matching the system-camera/video-call path used by the
 * OnePlus reference extension; BGRA formats remain available as a compatibility fallback. Pools are
 * IOSurface-backed, Metal-compatible, pre-sized to 24 buffers and use a 24-buffer allocation threshold
 * so video-call clients that hold several frames cannot exhaust or stall the pool.
 */
#ifndef X1E_CAMERA_FORMATS_H
#define X1E_CAMERA_FORMATS_H
#import <Accelerate/Accelerate.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <stdint.h>
#include "../x1e_isp.h"

typedef struct {
    uint32_t width;
    uint32_t height;
    OSType pixelFormat;
    int is420v;
} X1ECameraFormatSpec;

enum {
    X1E_CMIO_DEFAULT_FPS = 30,
    X1E_CMIO_MIN_FPS = 15,
    X1E_CMIO_POOL_BUFFERS = 24,
};

static const X1ECameraFormatSpec kX1ECameraFormats[] = {
    { 1280, 720,  kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1 },
    { 1920, 1080, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1 },
    { 640,  480,  kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1 },
    { 1280, 720,  kCVPixelFormatType_32BGRA, 0 },
    { 1920, 1080, kCVPixelFormatType_32BGRA, 0 },
    { 640,  480,  kCVPixelFormatType_32BGRA, 0 },
};
#define X1E_CMIO_FORMAT_COUNT (sizeof(kX1ECameraFormats) / sizeof(kX1ECameraFormats[0]))

static inline BOOL x1eCmioMakeFormatDescription(const X1ECameraFormatSpec *spec, CMFormatDescriptionRef *outDesc)
{
    if (!spec || !outDesc) return NO;
    /* 420v is full BT.709 video range. BGRA is sRGB from the ISP LUT; sRGB shares the BT.709 primaries. */
    NSDictionary *ext = spec->is420v
        ? @{
            (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries :
                (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
            (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction :
                (__bridge NSString *)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
            (__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix :
                (__bridge NSString *)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
        }
        : @{
            (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries :
                (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
            (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction :
                (__bridge NSString *)kCMFormatDescriptionTransferFunction_sRGB,
        };
    OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, spec->pixelFormat,
                                                 (int32_t)spec->width, (int32_t)spec->height,
                                                 (__bridge CFDictionaryRef)ext, outDesc);
    return st == noErr && *outDesc != NULL;
}

static inline BOOL x1eCmioMakePool(const X1ECameraFormatSpec *spec, CVPixelBufferPoolRef *outPool)
{
    if (!spec || !outPool) return NO;
    NSDictionary *poolAttrs = @{
        (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey : @(X1E_CMIO_POOL_BUFFERS),
    };
    NSDictionary *pbAttrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(spec->pixelFormat),
        (__bridge NSString *)kCVPixelBufferWidthKey : @(spec->width),
        (__bridge NSString *)kCVPixelBufferHeightKey : @(spec->height),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES,
    };
    CVReturn cvr = CVPixelBufferPoolCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)poolAttrs,
                                           (__bridge CFDictionaryRef)pbAttrs, outPool);
    return cvr == kCVReturnSuccess && *outPool != NULL;
}

static inline void x1eCmioAttachColorSpace(CVPixelBufferRef pb, const X1ECameraFormatSpec *spec)
{
    if (!pb || !spec) return;
    if (spec->is420v) {
        CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
    } else {
        /* sRGB output from x1e_isp: BT.709 primaries (shared with sRGB) + sRGB transfer. */
        CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB,
                              kCVAttachmentMode_ShouldPropagate);
    }
}

/* Scale/crop the 1920x1080 BGRA scratch into a tightly packed BGRA destination (dstPitch bytes per row). */
static inline BOOL x1eCmioScaleBGRA(const uint8_t *scratch, uint8_t *dst, size_t dstPitch, size_t w, size_t h)
{
    if (!scratch || !dst || !w || !h || dstPitch < w * 4u) return NO;
    vImage_Buffer src = { (void *)(scratch), 1080, 1920, 1920u * 4u };
    vImage_Buffer out = { dst, h, w, dstPitch };
    size_t sw = 1920u, sx = 0;
    if (w * 1080u != h * 1920u) {
        sw = (size_t)1080u * w / h;
        if (sw > 1920u) sw = 1920u;
        sx = (1920u - sw) / 2u;
    }
    src.width = sw;
    src.data = (void *)(scratch + sx * 4u);
    if (sw == w && h == 1080u)
        return vImageCopyBuffer(&src, &out, 4, kvImageNoFlags) == kvImageNoError;
    return vImageScale_ARGB8888(&src, &out, NULL, kvImageHighQualityResampling) == kvImageNoError;
}

/* Render the BGRA scratch into either a 32BGRA pixel buffer or a 420v bi-planar pixel buffer. */
static inline BOOL x1eCmioRenderInto(const uint8_t *scratch, uint8_t *bgraTemp,
                                     CVPixelBufferRef pb, const X1ECameraFormatSpec *spec)
{
    if (!scratch || !pb || !spec) return NO;
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return NO;
    BOOL ok = NO;
    if (spec->is420v) {
        const size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
        const uint8_t *src = scratch;
        if (w != 1920u || h != 1080u) {
            if (!bgraTemp || !x1eCmioScaleBGRA(scratch, bgraTemp, w * 4u, w, h)) goto done;
            src = bgraTemp;
        }
        uint8_t *y = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        uint8_t *uv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        const size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        const size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        if (!y || !uv) goto done;
        x1e_isp_bgra_to_420v(src, w * 4u, y, yPitch, uv, uvPitch, (uint32_t)w, (uint32_t)h);
        ok = YES;
    } else {
        const size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
        uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
        if (!dst) goto done;
        ok = x1eCmioScaleBGRA(scratch, dst, CVPixelBufferGetBytesPerRow(pb), w, h) ? YES : NO;
    }
done:
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return ok;
}

#endif
