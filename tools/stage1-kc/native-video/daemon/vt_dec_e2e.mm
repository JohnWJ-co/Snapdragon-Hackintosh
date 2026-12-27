/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * vt_dec_e2e.mm — VideoToolbox hardware decoder E2E test harness for X1E VPU33 (D1 / D2)
 * Tests:
 *   vt_dec_e2e d1                  # Single-frame AVC/HEVC golden FNV check + 20x loop + fallback check
 *   vt_dec_e2e d2 <mp4> [frames]   # Optionally require this many visible frames
 *   vt_dec_e2e switch <mp4_a> <mp4_b> # Dynamic resolution/session switch test
 *   vt_dec_e2e concurrent <mp4>    # Concurrent VPU33 HW encode + HW decode stress test
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "../X1EVpu33DecFixture.h"

static uint64_t hashPixelBufferNv12(CVPixelBufferRef pb) {
    if (!pb || CVPixelBufferGetPlaneCount(pb) < 2) return 0;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return 0;
    const uint32_t w = uint32_t(CVPixelBufferGetWidth(pb));
    const uint32_t h = uint32_t(CVPixelBufferGetHeight(pb));
    const uint8_t *p0 = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    const uint8_t *p1 = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t s0 = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    const size_t s1 = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

    uint64_t hash = 0xCBF29CE484222325ULL;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = p0 + y * s0;
        for (uint32_t x = 0; x < w; ++x) {
            hash ^= row[x];
            hash *= 0x100000001B3ULL;
        }
    }
    for (uint32_t y = 0; y < h / 2u; ++y) {
        const uint8_t *row = p1 + y * s1;
        for (uint32_t x = 0; x < w; ++x) {
            hash ^= row[x];
            hash *= 0x100000001B3ULL;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return hash;
}

static void splitAnnexB(const uint8_t *data, size_t len, std::vector<std::vector<uint8_t>> &nals) {
    nals.clear();
    size_t i = 0;
    while (i + 3 < len) {
        size_t sc = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) sc = 3;
        else if (i + 4 <= len && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) sc = 4;
        else { ++i; continue; }
        size_t start = i + sc;
        size_t j = start;
        while (j + 3 < len) {
            if (data[j] == 0 && data[j + 1] == 0 &&
                (data[j + 2] == 1 || (j + 3 < len && data[j + 2] == 0 && data[j + 3] == 1)))
                break;
            ++j;
        }
        if (j + 3 >= len) j = len;
        if (j > start) nals.emplace_back(data + start, data + j);
        i = j;
    }
}

struct DecOutCtx {
    std::atomic<uint32_t> frames{0};
    std::atomic<uint32_t> dropped{0};
    std::atomic<uint32_t> errors{0};
    std::atomic<uint64_t> lastFnv{0};
    std::atomic<uint32_t> lastW{0};
    std::atomic<uint32_t> lastH{0};
};

static void decOutputCb(void *decompressionOutputRefCon, void *sourceFrameRefCon,
                        OSStatus status, VTDecodeInfoFlags infoFlags,
                        CVImageBufferRef imageBuffer, CMTime pts, CMTime dur) {
    (void)sourceFrameRefCon; (void)pts; (void)dur;
    auto *ctx = static_cast<DecOutCtx *>(decompressionOutputRefCon);
    if (status == noErr && !imageBuffer && (infoFlags & kVTDecodeInfo_FrameDropped)) {
        fprintf(stderr, "decOutputCb dropped (non-display): info=0x%x\n", unsigned(infoFlags));
        ctx->dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (status != noErr || !imageBuffer) {
        fprintf(stderr, "decOutputCb err: status=%d info=0x%x img=%p\n", int(status), unsigned(infoFlags), imageBuffer);
        ctx->errors.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ctx->lastW.store(uint32_t(CVPixelBufferGetWidth(imageBuffer)), std::memory_order_relaxed);
    ctx->lastH.store(uint32_t(CVPixelBufferGetHeight(imageBuffer)), std::memory_order_relaxed);
    ctx->lastFnv.store(hashPixelBufferNv12(imageBuffer), std::memory_order_relaxed);
    ctx->frames.fetch_add(1, std::memory_order_relaxed);
}

static bool createDecSession(CMVideoFormatDescriptionRef fmt, DecOutCtx *ctx,
                             VTDecompressionSessionRef *outSess, bool *outIsHw) {
    NSDictionary *spec = @{
        (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
    };
    NSDictionary *dstAttrs = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    };
    VTDecompressionOutputCallbackRecord cb = {decOutputCb, ctx};
    OSStatus st = VTDecompressionSessionCreate(
        kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)spec,
        (__bridge CFDictionaryRef)dstAttrs, &cb, outSess);
    if (st != noErr || !*outSess) {
        CMVideoDimensions d = fmt ? CMVideoFormatDescriptionGetDimensions(fmt) : CMVideoDimensions{0, 0};
        FourCharCode sub = fmt ? CMFormatDescriptionGetMediaSubType(fmt) : 0;
        fprintf(stderr, "VTDecompressionSessionCreate failed: %d (fmt=%p sub=0x%08x %dx%d)\n",
                int(st), fmt, unsigned(sub), d.width, d.height);
        return false;
    }
    CFBooleanRef hwProp = nullptr;
    st = VTSessionCopyProperty(*outSess,
                               kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                               kCFAllocatorDefault, &hwProp);
    *outIsHw = (st == noErr && hwProp && CFBooleanGetValue(hwProp));
    if (hwProp) CFRelease(hwProp);
    return true;
}

static bool testSingleFixture(bool hevc, bool verbose) {
    const uint8_t *raw = hevc ? kX1EDecHevcAu : kX1EDecAvcAu;
    const size_t rawLen = hevc ? sizeof(kX1EDecHevcAu) : sizeof(kX1EDecAvcAu);
    const uint64_t wantFnv = hevc ? X1E_DEC_FIX_HEVC_FNV : X1E_DEC_FIX_AVC_FNV;

    std::vector<std::vector<uint8_t>> nals;
    splitAnnexB(raw, rawLen, nals);

    std::vector<const uint8_t *> paramPtrs;
    std::vector<size_t> paramSizes;
    std::vector<uint8_t> sampleBytes;
    for (const auto &nal : nals) {
        const uint8_t nt = hevc ? ((nal[0] >> 1) & 63u) : (nal[0] & 31u);
        const bool isParam = hevc ? (nt >= 32u && nt <= 34u) : (nt == 7u || nt == 8u);
        if (isParam) {
            paramPtrs.push_back(nal.data());
            paramSizes.push_back(nal.size());
        } else {
            uint32_t sz = uint32_t(nal.size());
            uint8_t be[4] = {uint8_t(sz >> 24), uint8_t(sz >> 16), uint8_t(sz >> 8), uint8_t(sz)};
            sampleBytes.insert(sampleBytes.end(), be, be + 4);
            sampleBytes.insert(sampleBytes.end(), nal.begin(), nal.end());
        }
    }

    CMVideoFormatDescriptionRef fmt = nullptr;
    OSStatus st = noErr;
    if (hevc) {
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            kCFAllocatorDefault, paramPtrs.size(), paramPtrs.data(), paramSizes.data(), 4, nullptr, &fmt);
    } else {
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
            kCFAllocatorDefault, paramPtrs.size(), paramPtrs.data(), paramSizes.data(), 4, &fmt);
    }
    if (st != noErr || !fmt) {
        fprintf(stderr, "FormatDescription failed (%s): %d\n", hevc ? "HEVC" : "AVC", int(st));
        return false;
    }

    DecOutCtx ctx{};
    VTDecompressionSessionRef sess = nullptr;
    bool isHw = false;
    if (!createDecSession(fmt, &ctx, &sess, &isHw)) {
        CFRelease(fmt);
        return false;
    }

    CMBlockBufferRef bb = nullptr;
    CMSampleBufferRef sb = nullptr;
    st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, sampleBytes.data(), sampleBytes.size(),
                                            kCFAllocatorNull, nullptr, 0, sampleBytes.size(), 0, &bb);
    CMSampleTimingInfo ti = {CMTimeMake(1, 30), CMTimeMake(0, 30), CMTimeMake(0, 30)};
    size_t sbSz = sampleBytes.size();
    if (st == noErr) {
        st = CMSampleBufferCreateReady(kCFAllocatorDefault, bb, fmt, 1, 1, &ti, 1, &sbSz, &sb);
    }
    if (st == noErr && sb) {
        VTDecodeInfoFlags outFlags = 0;
        st = VTDecompressionSessionDecodeFrame(sess, sb, kVTDecodeFrame_EnableAsynchronousDecompression, nullptr, &outFlags);
        if (st == noErr) st = VTDecompressionSessionWaitForAsynchronousFrames(sess);
    }
    if (sb) CFRelease(sb);
    if (bb) CFRelease(bb);
    VTDecompressionSessionInvalidate(sess);
    CFRelease(sess);
    CFRelease(fmt);

    const uint64_t gotFnv = ctx.lastFnv.load();
    const bool ok = (st == noErr && isHw && ctx.frames.load() == 1 && ctx.errors.load() == 0 && gotFnv == wantFnv);
    if (verbose || !ok) {
        printf("D1 %-4s: status=%d hw=%d frames=%u err=%u size=%ux%u fnv=0x%016llx want=0x%016llx -> %s\n",
               hevc ? "HEVC" : "AVC", int(st), isHw ? 1 : 0, ctx.frames.load(), ctx.errors.load(),
               ctx.lastW.load(), ctx.lastH.load(), (unsigned long long)gotFnv, (unsigned long long)wantFnv,
               ok ? "PASS" : "FAIL");
    }
    return ok;
}

static bool testUnsupportedFallback() {
    /* 16x16 JPEG format should fail gracefully / not claim HW VPU33 */
    CMVideoFormatDescriptionRef fmt = nullptr;
    OSStatus st = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_JPEG, 64, 64, nullptr, &fmt);
    if (st != noErr || !fmt) return true;
    DecOutCtx ctx{};
    VTDecompressionSessionRef sess = nullptr;
    NSDictionary *spec = @{
        (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES,
    };
    VTDecompressionOutputCallbackRecord cb = {decOutputCb, &ctx};
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt, (__bridge CFDictionaryRef)spec, nullptr, &cb, &sess);
    bool isHw = false;
    if (st == noErr && sess) {
        CFBooleanRef hwProp = nullptr;
        if (VTSessionCopyProperty(sess, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                  kCFAllocatorDefault, &hwProp) == noErr && hwProp) {
            isHw = CFBooleanGetValue(hwProp);
            CFRelease(hwProp);
        }
        VTDecompressionSessionInvalidate(sess);
        CFRelease(sess);
    }
    CFRelease(fmt);
    printf("D1 fallback (JPEG RequireHW): createSt=%d hw=%d -> %s\n", int(st), isHw ? 1 : 0, (!isHw) ? "PASS" : "FAIL");
    return !isHw;
}

struct Mp4Stats {
    uint32_t decoded = 0;
    uint32_t errors = 0;
    bool     hw = false;
    double   elapsedMs = 0.0;
    uint32_t w = 0, h = 0;
};

static bool runMp4Decode(const char *path, Mp4Stats &out, uint32_t maxFrames = 0) {
    NSURL *url = [NSURL fileURLWithPath:@(path)];
    AVAsset *asset = [AVAsset assetWithURL:url];
    NSError *err = nil;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&err];
    if (!reader) {
        fprintf(stderr, "AVAssetReader failed: %s\n", err.localizedDescription.UTF8String);
        return false;
    }
    NSArray<AVAssetTrack *> *tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
    if (tracks.count == 0) {
        fprintf(stderr, "No video track in %s\n", path);
        return false;
    }
    AVAssetTrack *track = tracks.firstObject;
    AVAssetReaderTrackOutput *trackOut = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    trackOut.alwaysCopiesSampleData = NO;
    [reader addOutput:trackOut];
    if (![reader startReading]) {
        fprintf(stderr, "startReading failed: %s\n", reader.error.localizedDescription.UTF8String);
        return false;
    }

    DecOutCtx ctx{};
    VTDecompressionSessionRef sess = nullptr;
    CMVideoFormatDescriptionRef curFmt = nullptr;
    bool isHw = false;
    const auto t0 = std::chrono::steady_clock::now();
    uint32_t submitted = 0;

    while (CMSampleBufferRef sb = [trackOut copyNextSampleBuffer]) {
        const CMItemCount nSamples = CMSampleBufferGetNumSamples(sb);
        for (CMItemCount idx = 0; idx < nSamples; ++idx) {
            CMSampleBufferRef oneSb = nullptr;
            if (nSamples == 1) {
                oneSb = sb;
                CFRetain(oneSb);
            } else {
                OSStatus cst = CMSampleBufferCopySampleBufferForRange(
                    kCFAllocatorDefault, sb, CFRangeMake(idx, 1), &oneSb);
                if (cst != noErr || !oneSb) {
                    fprintf(stderr, "CMSampleBufferCopySampleBufferForRange failed: %d (idx=%ld/%ld)\n",
                            int(cst), long(idx), long(nSamples));
                    ctx.errors.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
            CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(oneSb);
            if (!fmt && track.formatDescriptions.count > 0) {
                fmt = (__bridge CMFormatDescriptionRef)track.formatDescriptions.firstObject;
            }
            if (!sess || (fmt && !VTDecompressionSessionCanAcceptFormatDescription(sess, fmt))) {
                if (sess) {
                    VTDecompressionSessionWaitForAsynchronousFrames(sess);
                    VTDecompressionSessionInvalidate(sess);
                    CFRelease(sess);
                    sess = nullptr;
                }
                curFmt = static_cast<CMVideoFormatDescriptionRef>(fmt);
                if (!createDecSession(curFmt, &ctx, &sess, &isHw)) {
                    CFRelease(oneSb);
                    CFRelease(sb);
                    [reader cancelReading];
                    return false;
                }
            }
            VTDecodeInfoFlags flags = 0;
            OSStatus st = VTDecompressionSessionDecodeFrame(
                sess, oneSb, kVTDecodeFrame_EnableAsynchronousDecompression,
                nullptr, &flags);
            CFRelease(oneSb);
            if (st != noErr) {
                fprintf(stderr, "VTDecompressionSessionDecodeFrame failed: st=%d submitted=%u\n", int(st), submitted);
                ctx.errors.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            ++submitted;
            if (maxFrames > 0 && submitted >= maxFrames) break;
        }
        CFRelease(sb);
        if (ctx.errors.load() > 0 || (maxFrames > 0 && submitted >= maxFrames)) break;
    }
    if (sess) {
        VTDecompressionSessionWaitForAsynchronousFrames(sess);
        VTDecompressionSessionInvalidate(sess);
        CFRelease(sess);
    }
    [reader cancelReading];
    const auto t1 = std::chrono::steady_clock::now();
    out.decoded = ctx.frames.load();
    out.errors = ctx.errors.load();
    out.hw = isHw;
    out.w = ctx.lastW.load();
    out.h = ctx.lastH.load();
    out.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return out.hw && out.errors == 0 && (out.decoded + ctx.dropped.load()) == submitted && submitted > 0;
}

static bool runConcurrentStress(const char *mp4Path) {
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> encFrames{0}, encErrs{0}, encHw{0};

    std::thread encThread([&]() {
        VTCompressionSessionRef cs = nullptr;
        NSDictionary *encSpec = @{
            (__bridge NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES,
        };
        struct EncCtx { std::atomic<uint32_t> *ok; std::atomic<uint32_t> *er; } ectx{&encFrames, &encErrs};
        OSStatus st = VTCompressionSessionCreate(
            kCFAllocatorDefault, 1280, 720, kCMVideoCodecType_HEVC,
            (__bridge CFDictionaryRef)encSpec,
            (__bridge CFDictionaryRef)@{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{}},
            nullptr,
            [](void *ref, void *, OSStatus s, VTEncodeInfoFlags, CMSampleBufferRef sb) {
                auto *ec = static_cast<EncCtx *>(ref);
                if (s == noErr && sb) ec->ok->fetch_add(1);
                else {
                    fprintf(stderr, "encCb err: s=%d sb=%p\n", int(s), sb);
                    ec->er->fetch_add(1);
                }
            },
            &ectx, &cs);
        if (st != noErr || !cs) { encErrs.fetch_add(1); return; }
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(30));
        VTSessionSetProperty(cs, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(4000000));
        VTCompressionSessionPrepareToEncodeFrames(cs);
        CFBooleanRef hw = nullptr;
        if (VTSessionCopyProperty(cs, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                  kCFAllocatorDefault, &hw) == noErr && hw) {
            if (CFBooleanGetValue(hw)) encHw.store(1);
            CFRelease(hw);
        }

        NSDictionary *pbAttrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{}};
        for (int i = 0; i < 60 && !stop.load(); ++i) {
            CVPixelBufferRef pb = nullptr;
            CVPixelBufferCreate(kCFAllocatorDefault, 1280, 720, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                (__bridge CFDictionaryRef)pbAttrs, &pb);
            if (!pb) break;
            VTCompressionSessionEncodeFrame(cs, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), nullptr, nullptr, nullptr);
            CVPixelBufferRelease(pb);
            usleep(33000);
        }
        VTCompressionSessionCompleteFrames(cs, kCMTimeInvalid);
        VTCompressionSessionInvalidate(cs);
        CFRelease(cs);
    });

    Mp4Stats dStats{};
    const bool decOk = runMp4Decode(mp4Path, dStats, 120);
    stop.store(true);
    encThread.join();

    const bool ok = decOk && encErrs.load() == 0 && encFrames.load() > 0 && encHw.load() == 1;
    printf("CONCURRENT: decOk=%d (frames=%u hw=%d %.1fms) encFrames=%u encErr=%u encHw=%u -> %s\n",
           decOk ? 1 : 0, dStats.decoded, dStats.hw ? 1 : 0, dStats.elapsedMs,
           encFrames.load(), encErrs.load(), encHw.load(), ok ? "PASS" : "FAIL");
    return ok;
}

static bool runHwEncodeTest(bool hevc, int w, int h, int count) {
    struct Ctx {
        std::atomic<uint32_t> out{0}, err{0};
        std::mutex mu;
        CMVideoFormatDescriptionRef decFmt = nullptr;
        VTDecompressionSessionRef decSess = nullptr;
        std::atomic<uint32_t> decOut{0}, decErr{0}, decHw{0};
    } ctx;

    NSDictionary *encSpec = @{
        (__bridge NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @YES,
    };
    NSDictionary *pbAttrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    VTCompressionSessionRef cs = nullptr;
    OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, w, h,
        hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
        (__bridge CFDictionaryRef)encSpec, (__bridge CFDictionaryRef)pbAttrs, nullptr,
        [](void *ref, void *, OSStatus s, VTEncodeInfoFlags, CMSampleBufferRef sb) {
            auto *c = static_cast<Ctx *>(ref);
            if (s != noErr || !sb) { c->err.fetch_add(1); return; }
            c->out.fetch_add(1);
            std::lock_guard<std::mutex> lk(c->mu);
            CMFormatDescriptionRef f = CMSampleBufferGetFormatDescription(sb);
            if (f && !c->decSess) {
                c->decFmt = (CMVideoFormatDescriptionRef)CFRetain(f);
                VTDecompressionOutputCallbackRecord cb = {
                    [](void *dr, void *, OSStatus ds, VTDecodeInfoFlags, CVImageBufferRef ib, CMTime, CMTime) {
                        auto *dc = static_cast<Ctx *>(dr);
                        if (ds == noErr && ib) dc->decOut.fetch_add(1);
                        else dc->decErr.fetch_add(1);
                    },
                    c
                };
                NSDictionary *dspec = @{
                    (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
                };
                if (VTDecompressionSessionCreate(kCFAllocatorDefault, c->decFmt, (__bridge CFDictionaryRef)dspec,
                                                 nullptr, &cb, &c->decSess) == noErr && c->decSess) {
                    CFBooleanRef dhw = nullptr;
                    if (VTSessionCopyProperty(c->decSess, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                              kCFAllocatorDefault, &dhw) == noErr && dhw) {
                        if (CFBooleanGetValue(dhw)) c->decHw.store(1);
                        CFRelease(dhw);
                    }
                }
            }
            if (c->decSess) {
                VTDecompressionSessionDecodeFrame(c->decSess, sb, 0, nullptr, nullptr);
            }
        },
        &ctx, &cs);
    if (st != noErr || !cs) {
        printf("ENC %s %dx%d create failed st=%d\n", hevc ? "HEVC" : "H264", w, h, int(st));
        return false;
    }
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(30));
    VTSessionSetProperty(cs, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(w >= 3840 ? 20000000 : 6000000));
    VTCompressionSessionPrepareToEncodeFrames(cs);

    uint32_t encHw = 0;
    CFBooleanRef hw = nullptr;
    if (VTSessionCopyProperty(cs, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                              kCFAllocatorDefault, &hw) == noErr && hw) {
        if (CFBooleanGetValue(hw)) encHw = 1;
        CFRelease(hw);
    }

    for (int i = 0; i < count; ++i) {
        CVPixelBufferRef pb = nullptr;
        CVPixelBufferCreate(kCFAllocatorDefault, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)pbAttrs, &pb);
        if (!pb) break;
        if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
            uint8_t *y = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            for (int r = 0; r < h; ++r) memset(y + r * ys, (40 + (i * 7 + r) % 160), size_t(w));
            uint8_t *uv = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            for (int r = 0; r < h / 2; ++r) memset(uv + r * uvs, 128, size_t(w));
            CVPixelBufferUnlockBaseAddress(pb, 0);
        }
        VTCompressionSessionEncodeFrame(cs, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), nullptr, nullptr, nullptr);
        CVPixelBufferRelease(pb);
    }
    VTCompressionSessionCompleteFrames(cs, kCMTimeInvalid);
    VTCompressionSessionInvalidate(cs);
    CFRelease(cs);

    if (ctx.decSess) {
        VTDecompressionSessionWaitForAsynchronousFrames(ctx.decSess);
        VTDecompressionSessionInvalidate(ctx.decSess);
        CFRelease(ctx.decSess);
    }
    if (ctx.decFmt) CFRelease(ctx.decFmt);

    const bool ok = (ctx.err.load() == 0 && ctx.out.load() == uint32_t(count) && encHw == 1 &&
                     ctx.decErr.load() == 0 && ctx.decOut.load() == uint32_t(count) && ctx.decHw.load() == 1);
    printf("ENC_LOOP %s %dx%d: encOut=%u/%d encErr=%u encHw=%u decOut=%u decErr=%u decHw=%u -> %s\n",
           hevc ? "HEVC" : "H264", w, h, ctx.out.load(), count, ctx.err.load(), encHw,
           ctx.decOut.load(), ctx.decErr.load(), ctx.decHw.load(), ok ? "PASS" : "FAIL");
    return ok;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s caps | d1 | d2 <mp4> [frames] | dec_4k <mp4> [frames] | enc_h264 [w h n] | enc_hevc [w h n] | switch <a.mp4> <b.mp4> | concurrent <mp4>\n", argv[0]);
        return 2;
    }
    @autoreleasepool {
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
        if (strcmp(argv[1], "caps") == 0) {
            const CMVideoCodecType cs[] = {
                kCMVideoCodecType_H264,
                kCMVideoCodecType_HEVC,
                kCMVideoCodecType_VP9,
                kCMVideoCodecType_AV1,
            };
            const char *ns[] = {"avc1", "hvc1", "vp09", "av01"};
            for (int i = 0; i < 4; ++i) {
                const Boolean hw = VTIsHardwareDecodeSupported(cs[i]);
                printf("%s=%d%s", ns[i], hw ? 1 : 0, (i == 3) ? "\n" : " ");
            }
            return 0;
        }
        if (strcmp(argv[1], "d1") == 0) {
            bool ok = true;
            ok &= testSingleFixture(false, true);
            ok &= testSingleFixture(true, true);
            ok &= testUnsupportedFallback();
            int loopsPass = 0;
            for (int i = 0; i < 20; ++i) {
                if (testSingleFixture((i & 1) != 0, false)) ++loopsPass;
                else break;
            }
            printf("D1 20x open/close loop: %d/20 -> %s\n", loopsPass, (loopsPass == 20) ? "PASS" : "FAIL");
            ok &= (loopsPass == 20);
            return ok ? 0 : 1;
        }
        if ((strcmp(argv[1], "d2") == 0 || strcmp(argv[1], "dec_4k") == 0) && argc >= 3) {
            Mp4Stats st{};
            // An acknowledged NOSHOW callback also retires a submission.
            // A known clip can additionally verify actual display output.
            char *end = nullptr;
            const auto expected = argc > 3 ? strtoul(argv[3], &end, 10) : 0;
            if (argc > 4 || (argc == 4 && (!expected || expected > UINT32_MAX || *end))) return 2;
            const bool ok = runMp4Decode(argv[2], st) && (!expected || st.decoded == expected);
            const double fps = st.elapsedMs > 0 ? (st.decoded * 1000.0 / st.elapsedMs) : 0.0;
            printf("%s %s: size=%ux%u hw=%d decoded=%u err=%u elapsed=%.1fms fps=%.1f -> %s\n",
                   (strcmp(argv[1], "dec_4k") == 0) ? "DEC_4K" : "D2",
                   argv[2], st.w, st.h, st.hw ? 1 : 0, st.decoded, st.errors, st.elapsedMs, fps, ok ? "PASS" : "FAIL");
            return ok ? 0 : 1;
        }
        if (strcmp(argv[1], "enc_h264") == 0 || strcmp(argv[1], "enc_hevc") == 0) {
            const bool hevc = (strcmp(argv[1], "enc_hevc") == 0);
            const int w = (argc >= 4) ? atoi(argv[2]) : 1920;
            const int h = (argc >= 4) ? atoi(argv[3]) : 1080;
            const int n = (argc >= 5) ? atoi(argv[4]) : 15;
            return runHwEncodeTest(hevc, w, h, n) ? 0 : 1;
        }
        if (strcmp(argv[1], "switch") == 0 && argc >= 4) {
            Mp4Stats a{}, b{};
            const bool okA = runMp4Decode(argv[2], a, 30);
            const bool okB = runMp4Decode(argv[3], b, 30);
            printf("SWITCH A(%ux%u frames=%u hw=%d) -> B(%ux%u frames=%u hw=%d) -> %s\n",
                   a.w, a.h, a.decoded, a.hw ? 1 : 0,
                   b.w, b.h, b.decoded, b.hw ? 1 : 0,
                   (okA && okB) ? "PASS" : "FAIL");
            return (okA && okB) ? 0 : 1;
        }
        if (strcmp(argv[1], "concurrent") == 0 && argc >= 3) {
            return runConcurrentStress(argv[2]) ? 0 : 1;
        }
    }
    return 2;
}
