/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * avcapture-test: opens the X1E system camera through AVFoundation (the path FaceTime / Photo Booth use), captures for
 * N seconds, prints frame count / fps / format and writes the last frame as PNG.
 *   avcapture-test [seconds=5] [out.png=/tmp/c5-frame.png] [preset: 720|1080|480] [fmt: bgra|420|auto]
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreImage/CoreImage.h>
#import <ImageIO/ImageIO.h>
#include <stdatomic.h>

@interface Sink : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(atomic) int frames;
@property(atomic) CVPixelBufferRef last;
@property(atomic) OSType lastFormat;
@end

@implementation Sink
- (void)captureOutput:(AVCaptureOutput *)o didOutputSampleBuffer:(CMSampleBufferRef)sb fromConnection:(AVCaptureConnection *)c
{
    (void)o; (void)c;
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return;
    @synchronized(self) {
        if (_last) CVPixelBufferRelease(_last);
        _last = CVPixelBufferRetain(pb);
        _lastFormat = CVPixelBufferGetPixelFormatType(pb);
        _frames++;
    }
}
@end

int main(int argc, const char **argv)
{
    @autoreleasepool {
        const double secs = argc > 1 ? atof(argv[1]) : 5.0;
        NSString *out = argc > 2 ? @(argv[2]) : @"/tmp/c5-frame.png";
        const char *preset = argc > 3 ? argv[3] : "720";
        const char *fmt = argc > 4 ? argv[4] : "bgra";
        printf("auth status %ld\n", (long)[AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]);
        AVCaptureDeviceDiscoverySession *ds = [AVCaptureDeviceDiscoverySession
            discoverySessionWithDeviceTypes:@[ AVCaptureDeviceTypeExternal, AVCaptureDeviceTypeBuiltInWideAngleCamera ]
                                  mediaType:AVMediaTypeVideo
                                   position:AVCaptureDevicePositionUnspecified];
        AVCaptureDevice *dev = nil;
        for (AVCaptureDevice *d in ds.devices) {
            printf("device: %s (%s) type %s\n", d.localizedName.UTF8String, d.uniqueID.UTF8String, d.deviceType.UTF8String);
            if ([d.uniqueID isEqualToString:@"x1e-ov02c10-front"] || [d.localizedName containsString:@"X1E"]) dev = d;
        }
        if (!dev) { printf("RESULT no X1E device\n"); return 1; }
        for (AVCaptureDeviceFormat *f in dev.formats) {
            CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
            FourCharCode st = CMFormatDescriptionGetMediaSubType(f.formatDescription);
            printf("format %dx%d '%c%c%c%c'\n", dim.width, dim.height, st >> 24, (st >> 16) & 255, (st >> 8) & 255, st & 255);
        }
        NSError *e = nil;
        AVCaptureDeviceInput *in = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&e];
        if (!in) { printf("RESULT input error: %s\n", e.description.UTF8String); return 1; }
        AVCaptureSession *s = [AVCaptureSession new];
        [s addInput:in];
        NSString *p = !strcmp(preset, "1080") ? AVCaptureSessionPreset1920x1080
                      : !strcmp(preset, "480") ? AVCaptureSessionPreset640x480 : AVCaptureSessionPreset1280x720;
        if ([s canSetSessionPreset:p]) s.sessionPreset = p;
        AVCaptureVideoDataOutput *vo = [AVCaptureVideoDataOutput new];
        if (!strcmp(fmt, "420"))
            vo.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) };
        else if (!strcmp(fmt, "auto"))
            vo.videoSettings = nil;
        else
            vo.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA) };
        Sink *sink = [Sink new];
        dispatch_queue_t q = dispatch_queue_create("cap", DISPATCH_QUEUE_SERIAL);
        [vo setSampleBufferDelegate:sink queue:q];
        [s addOutput:vo];
        [s startRunning];
        printf("running=%d preset=%s\n", s.running, p.UTF8String);
        [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1.0]];
        const int f0 = sink.frames;
        [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:secs]];
        const int f1 = sink.frames;
        [s stopRunning];
        CVPixelBufferRef pb = NULL;
        @synchronized(sink) { pb = sink.last ? CVPixelBufferRetain(sink.last) : NULL; }
        const OSType gotFmt = sink.lastFormat;
        char fcc[5] = { (char)(gotFmt >> 24), (char)(gotFmt >> 16), (char)(gotFmt >> 8), (char)gotFmt, 0 };
        printf("RESULT frames=%d fps=%.2f size=%zux%zu format='%s'(%u)\n", f1, (f1 - f0) / secs,
               pb ? CVPixelBufferGetWidth(pb) : 0, pb ? CVPixelBufferGetHeight(pb) : 0, fcc, gotFmt);
        if (pb) {
            CIContext *ctx = [CIContext context];
            CIImage *img = [CIImage imageWithCVPixelBuffer:pb];
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            BOOL ok = [ctx writePNGRepresentationOfImage:img toURL:[NSURL fileURLWithPath:out] format:kCIFormatRGBA8
                                              colorSpace:cs options:@{} error:&e];
            CGColorSpaceRelease(cs);
            printf("png %s %s\n", out.UTF8String, ok ? "written" : e.description.UTF8String);
            CVPixelBufferRelease(pb);
        }
        return f1 > 0 ? 0 : 1;
    }
}
