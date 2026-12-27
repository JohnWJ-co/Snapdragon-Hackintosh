/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * x1e_vt_encoderd.mm — Userspace VideoToolbox paravirtualization host daemon
 * for Snapdragon X Elite (Yoga Slim 7x) running bare-metal macOS 27.3.
 *
 * Connects to AppleVideoToolboxParavirtualizationDriver (type = 1, root-only),
 * advertises hardware-class HEVC/AVC encoder IDs recognized by Apple's
 * VCPRealtimeEncoder and screensharingd (paravirtualized:com.apple.videotoolbox.
 * videoencoder.ave.hevc / ave.avc), and encodes frames concurrently across
 * Oryon cores using explicit non-paravirt backend encoders (with clean hook
 * point for Phase-2 Qualcomm Iris VPU30 hardware encoding).
 *
 * vtpv wire protocol details follow BSD-2-Clause-Patent UniXNU / PianoVideo.
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IODataQueueClient.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "../X1EVideoParavirtAbi.h"
#include "HevcMultiTileDpbRewriter.h"
#include "X1EEmitWindow.h"
#include "X1EPixelConvert.h"
#include "X1EVpu33Limits.h"

namespace {

static std::atomic<bool> gRunning{true};
static bool gVerbose = false;
static bool gDecDisabled = false;
static constexpr int kDecSystemError = -2;

static void logMsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logMsg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    fprintf(stderr, "%02d:%02d:%02d.%03ld [x1e-vt-encoderd] ",
            tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000L);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    fflush(stderr);
    va_end(ap);
}

static inline constexpr uint32_t cc(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) | (uint32_t(uint8_t(s[1])) << 16) |
           (uint32_t(uint8_t(s[2])) << 8)  | uint32_t(uint8_t(s[3]));
}
static inline std::string ccStr(uint32_t v) {
    char b[5] = {
        char((v >> 24) & 0xff), char((v >> 16) & 0xff),
        char((v >> 8) & 0xff),  char(v & 0xff), 0
    };
    for (int i = 0; i < 4; ++i) if (b[i] < 0x20 || b[i] > 0x7e) b[i] = '?';
    return std::string(b);
}
static inline uint32_t be32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8)  | uint32_t(p[3]);
}
static inline uint64_t be64(const uint8_t *p) {
    return (uint64_t(be32(p)) << 32) | uint64_t(be32(p + 4));
}
static inline void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);  p[3] = uint8_t(v);
}
static inline void put64(uint8_t *p, uint64_t v) {
    put32(p, uint32_t(v >> 32));
    put32(p + 4, uint32_t(v));
}
static inline void putLe(uint8_t *p, uint64_t v, unsigned n) {
    for (unsigned i = 0; i < n; ++i) p[i] = uint8_t(v >> (8u * i));
}

constexpr uint32_t kHeaderBytes    = 48u;
constexpr uint32_t kProtocolVer    = 6u;
constexpr uint32_t kFlagRequest    = 1u;
constexpr uint32_t kFlagHostReq    = 2u;
constexpr uint32_t kFlagReply      = 4u;
constexpr uint32_t kContinuation   = 0x10u;
constexpr uint32_t kMessageLimit   = 0x4000u;

constexpr int32_t kVtUnsupported    = -12900;
constexpr int32_t kVtReadOnly       = -12901;
constexpr int32_t kVtParameter      = -12902;
constexpr int32_t kVtInvalidSession = -12903;
constexpr int32_t kVtAllocation     = -12904;
constexpr int32_t kVtMalfunction    = -12912;

static constexpr const char *kAveHevcId = "com.apple.videotoolbox.videoencoder.ave.hevc";
static constexpr const char *kAveAvcId  = "com.apple.videotoolbox.videoencoder.ave.avc";
static constexpr const char *kSwHevcId  = "com.apple.videotoolbox.videoencoder.hevc.vcp";
static constexpr const char *kSwAvcId   = "com.apple.videotoolbox.videoencoder.h264";

/* =========================================================================
 * Minimal vtpv Atom Reader & Writer
 * ========================================================================= */
struct Atom {
    uint32_t type = 0;
    const uint8_t *body = nullptr;
    uint32_t size = 0;
};

static bool nextAtom(const uint8_t *&at, const uint8_t *end, Atom &out) {
    if (end - at < 8) return false;
    uint32_t sz = be32(at);
    if (sz < 8 || sz > uint64_t(end - at)) return false;
    out.type = be32(at + 4);
    out.body = at + 8;
    out.size = sz - 8;
    at += sz;
    return true;
}

struct WireHeader {
    uint32_t type = 0;
    uint32_t flags = 0;
    uint8_t uuid[16] = {};
    uint64_t request = 0;
};

struct WireParam {
    uint32_t type = 0;
    const uint8_t *value = nullptr;
    uint32_t size = 0;
};

static bool parseHeader(const uint8_t *msg, uint32_t len, WireHeader &h) {
    if (len < kHeaderBytes || be32(msg) != kHeaderBytes || be32(msg + 4) != cc("vtpv")) return false;
    h.type = be32(msg + 8);
    h.flags = be32(msg + 12);
    memcpy(h.uuid, msg + 16, 16);
    h.request = be64(msg + 32);
    return true;
}

static bool findParam(const uint8_t *msg, uint32_t len, uint32_t key, WireParam &out) {
    const uint8_t *at = msg + kHeaderBytes, *end = msg + len;
    Atom a;
    while (nextAtom(at, end, a)) {
        if (a.type != cc("para") || a.size < 8 || be32(a.body) != key) continue;
        out.type = be32(a.body + 4);
        out.value = a.body + 8;
        out.size = a.size - 8;
        return true;
    }
    return false;
}

/* Single-object bplist00 encoder (supports bool, int, real, string, data, or NSPropertyList containers). */
static std::vector<uint8_t> makeSingleBplist(uint8_t markerHigh, const uint8_t *payload, size_t payloadLen,
                                             bool rawMarker = false) {
    std::vector<uint8_t> out;
    out.reserve(64 + payloadLen);
    const char hdr[8] = {'b','p','l','i','s','t','0','0'};
    out.insert(out.end(), hdr, hdr + 8);
    if (rawMarker) {
        out.push_back(markerHigh);
        if (payloadLen) out.insert(out.end(), payload, payload + payloadLen);
    } else {
        if (payloadLen < 15) {
            out.push_back(uint8_t(markerHigh | payloadLen));
        } else {
            out.push_back(uint8_t(markerHigh | 0x0f));
            if (payloadLen < 256) {
                out.push_back(0x10);
                out.push_back(uint8_t(payloadLen));
            } else if (payloadLen < 65536) {
                out.push_back(0x11);
                out.push_back(uint8_t(payloadLen >> 8));
                out.push_back(uint8_t(payloadLen));
            } else {
                out.push_back(0x12);
                out.push_back(uint8_t(payloadLen >> 24));
                out.push_back(uint8_t(payloadLen >> 16));
                out.push_back(uint8_t(payloadLen >> 8));
                out.push_back(uint8_t(payloadLen));
            }
        }
        if (payloadLen) out.insert(out.end(), payload, payload + payloadLen);
    }
    const uint64_t offsetTablePos = out.size();
    out.push_back(0x08); /* single object at offset 8 */
    uint8_t trailer[32] = {};
    trailer[6] = 1; /* offsetIntSize */
    trailer[7] = 1; /* objectRefSize */
    put64(trailer + 8, 1);
    put64(trailer + 16, 0);
    put64(trailer + 24, offsetTablePos);
    out.insert(out.end(), trailer, trailer + 32);
    return out;
}

static std::vector<uint8_t> bplistFromNSObject(id obj) {
    if (!obj) return {};
    if ([obj isKindOfClass:[NSDictionary class]] || [obj isKindOfClass:[NSArray class]]) {
        NSError *err = nil;
        NSData *d = [NSPropertyListSerialization dataWithPropertyList:obj
                                                               format:NSPropertyListBinaryFormat_v1_0
                                                              options:0
                                                                error:&err];
        if (!d) return {};
        const uint8_t *p = static_cast<const uint8_t *>(d.bytes);
        return std::vector<uint8_t>(p, p + d.length);
    }
    if ([obj isKindOfClass:[NSString class]]) {
        NSData *utf8 = [(NSString *)obj dataUsingEncoding:NSASCIIStringEncoding allowLossyConversion:YES];
        if (!utf8) utf8 = [(NSString *)obj dataUsingEncoding:NSUTF8StringEncoding];
        const uint8_t *p = static_cast<const uint8_t *>(utf8.bytes);
        return makeSingleBplist(0x50, p, utf8.length);
    }
    if ([obj isKindOfClass:[NSData class]]) {
        NSData *d = (NSData *)obj;
        const uint8_t *p = static_cast<const uint8_t *>(d.bytes);
        return makeSingleBplist(0x40, p, d.length);
    }
    if ([obj isKindOfClass:[NSNumber class]]) {
        NSNumber *num = (NSNumber *)obj;
        if (CFGetTypeID((__bridge CFTypeRef)num) == CFBooleanGetTypeID()) {
            return makeSingleBplist(num.boolValue ? 0x09 : 0x08, nullptr, 0, true);
        }
        const char *ot = num.objCType;
        if (ot && (ot[0] == 'f' || ot[0] == 'd')) {
            double dv = num.doubleValue;
            uint64_t bits = 0;
            memcpy(&bits, &dv, 8);
            uint8_t be[8];
            put64(be, bits);
            return makeSingleBplist(0x23, be, 8, true);
        }
        int64_t iv = num.longLongValue;
        uint8_t be[8];
        put64(be, uint64_t(iv));
        return makeSingleBplist(0x13, be, 8, true);
    }
    return {};
}

static id nsObjectFromBplist(const uint8_t *bytes, uint32_t len) {
    if (!bytes || len < 40) return nil;
    NSData *d = [NSData dataWithBytesNoCopy:const_cast<uint8_t *>(bytes) length:len freeWhenDone:NO];
    NSError *err = nil;
    id obj = [NSPropertyListSerialization propertyListWithData:d
                                                       options:NSPropertyListImmutable
                                                        format:NULL
                                                         error:&err];
    return obj;
}

class WireBuilder {
public:
    std::vector<uint8_t> buf;
    WireBuilder(uint32_t type, uint32_t flags, const uint8_t *uuid, uint64_t req) {
        buf.resize(kHeaderBytes, 0);
        put32(buf.data() + 0, kHeaderBytes);
        put32(buf.data() + 4, cc("vtpv"));
        put32(buf.data() + 8, type);
        put32(buf.data() + 12, flags);
        memcpy(buf.data() + 16, uuid, 16);
        put64(buf.data() + 32, req);
    }
    void setFlags(uint32_t flags) { put32(buf.data() + 12, flags); }
    void addPara(uint32_t key, uint32_t type, const void *val, uint32_t len) {
        uint8_t pfx[16];
        put32(pfx + 0, 16u + len);
        put32(pfx + 4, cc("para"));
        put32(pfx + 8, key);
        put32(pfx + 12, type);
        buf.insert(buf.end(), pfx, pfx + 16);
        if (len && val) {
            const uint8_t *b = static_cast<const uint8_t *>(val);
            buf.insert(buf.end(), b, b + len);
        }
    }
    void s32(uint32_t key, int32_t v) { uint8_t b[4]; put32(b, uint32_t(v)); addPara(key, cc("=s32"), b, 4); }
    void u32(uint32_t key, uint32_t v) { uint8_t b[4]; put32(b, v); addPara(key, cc("=u32"), b, 4); }
    void s64(uint32_t key, int64_t v) { uint8_t b[8]; put64(b, uint64_t(v)); addPara(key, cc("=s64"), b, 8); }
    void uuid(uint32_t key, const uint8_t *u) { addPara(key, cc("=uui"), u, 16); }
    void plist(uint32_t key, id obj) {
        auto d = bplistFromNSObject(obj);
        if (!d.empty()) addPara(key, cc("=pls"), d.data(), uint32_t(d.size()));
    }
    void sampleChunk(uint32_t key, const uint8_t *data, uint32_t len) {
        addPara(key, cc("=sbf"), data, len);
    }
};

/* Atom builder for vtpv sbuf payload */
class AtomVec {
public:
    std::vector<uint8_t> buf;
    size_t begin(uint32_t type) {
        size_t at = buf.size();
        uint8_t h[8] = {};
        put32(h + 4, type);
        buf.insert(buf.end(), h, h + 8);
        return at;
    }
    void end(size_t at) {
        put32(buf.data() + at, uint32_t(buf.size() - at));
    }
    void atom(uint32_t type, const void *data, size_t len) {
        size_t at = begin(type);
        if (len && data) {
            const uint8_t *p = static_cast<const uint8_t *>(data);
            buf.insert(buf.end(), p, p + len);
        }
        end(at);
    }
};

static void appendSbufCFValue(AtomVec &a, id obj) {
    if (!obj) return;
    if ([obj isKindOfClass:[NSDictionary class]]) {
        size_t dAt = a.begin(cc("dict"));
        NSDictionary *dict = (NSDictionary *)obj;
        for (id k in dict) {
            if (![k isKindOfClass:[NSString class]]) continue;
            size_t kv = a.begin(cc("keyv"));
            auto kBp = bplistFromNSObject(k);
            a.atom(cc("strk"), kBp.data(), kBp.size());
            appendSbufCFValue(a, dict[k]);
            a.end(kv);
        }
        a.end(dAt);
    } else if ([obj isKindOfClass:[NSArray class]]) {
        size_t aAt = a.begin(cc("aray"));
        for (id item in (NSArray *)obj) {
            appendSbufCFValue(a, item);
        }
        a.end(aAt);
    } else if ([obj isKindOfClass:[NSNumber class]]) {
        NSNumber *num = (NSNumber *)obj;
        auto bp = bplistFromNSObject(num);
        if (CFGetTypeID((__bridge CFTypeRef)num) == CFBooleanGetTypeID()) {
            a.atom(cc("bulv"), bp.data(), bp.size());
        } else {
            a.atom(cc("nmbv"), bp.data(), bp.size());
        }
    } else if ([obj isKindOfClass:[NSString class]]) {
        auto bp = bplistFromNSObject(obj);
        a.atom(cc("strv"), bp.data(), bp.size());
    } else if ([obj isKindOfClass:[NSData class]]) {
        auto bp = bplistFromNSObject(obj);
        a.atom(cc("datv"), bp.data(), bp.size());
    }
}

static std::vector<uint8_t> buildSbufAtom(const uint8_t *avccData, uint32_t avccLen,
                                          uint32_t codec, const uint8_t *cfgData, uint32_t cfgLen,
                                          CMTime pts, CMTime dur, uint32_t width, uint32_t height,
                                          bool isSync, uint32_t frameNum, uint32_t frameFromIdr) {
    AtomVec a;
    a.buf.reserve(avccLen + cfgLen + 2048);
    size_t sbuf = a.begin(cc("sbuf"));

    /* stia: 3 x CMTime (duration, pts, dts), little-endian */
    uint8_t timing[72] = {};
    CMTime ts[3] = {dur, pts, pts};
    for (int i = 0; i < 3; ++i) {
        uint8_t *t = timing + i * 24;
        putLe(t + 0, uint64_t(ts[i].value), 8);
        putLe(t + 8, uint32_t(ts[i].timescale), 4);
        putLe(t + 12, uint32_t(ts[i].flags), 4);
        putLe(t + 16, uint64_t(ts[i].epoch), 8);
    }
    a.atom(cc("stia"), timing, sizeof(timing));

    uint8_t one[4] = {1, 0, 0, 0};
    uint8_t szLe[4];
    putLe(szLe, avccLen, 4);
    a.atom(cc("nsmp"), one, 4);
    a.atom(cc("ssiz"), szLe, 4);
    a.atom(cc("sdat"), avccData, avccLen);

    /* fdsc: video format description with hvcC / avcC */
    size_t fdsc = a.begin(cc("fdsc"));
    uint8_t scalar[8];
    putLe(scalar, cc("vide"), 4);
    a.atom(cc("mdia"), scalar, 4);
    putLe(scalar, width, 4);
    putLe(scalar + 4, height, 4);
    a.atom(cc("vdim"), scalar, 8);
    putLe(scalar, codec, 4);
    a.atom(cc("codc"), scalar, 4);

    size_t extn = a.begin(cc("extn"));
    size_t dict = a.begin(cc("dict"));
    size_t extKv = a.begin(cc("keyv"));
    uint8_t sdeaKey[2] = {49, 0}; /* SampleDescriptionExtensionAtoms */
    a.atom(cc("idxk"), sdeaKey, 2);
    size_t descDict = a.begin(cc("dict"));
    size_t cfgKv = a.begin(cc("keyv"));
    uint8_t cfgKey[2] = {uint8_t(codec == cc("hvc1") ? 112 : 105), 0}; /* hvcC=112, avcC=105 */
    a.atom(cc("idxk"), cfgKey, 2);
    auto cfgBp = makeSingleBplist(0x40, cfgData, cfgLen);
    a.atom(cc("datv"), cfgBp.data(), cfgBp.size());
    a.end(cfgKv);
    a.end(descDict);
    a.end(extKv);
    a.end(dict);
    a.end(extn);
    a.end(fdsc);

    /* sary: sample attachments (including DecodedPictureBuffer required by VCPRealtimeEncoder) */
    NSMutableDictionary *attDict = [NSMutableDictionary dictionary];
    attDict[@"DependsOnOthers"] = @(!isSync);
    if (!isSync) {
        attDict[@"NotSync"] = @YES;
    }
    attDict[@"DecodedPictureBuffer"] = @{
        @"FrameNumberFromIDR" : @(int32_t(frameFromIdr)),
        @"LongTermFrameNumberFromIDR" : @(0),
        @"HowManyShortTermFromIDR" : @(int32_t(frameFromIdr)),
        @"NumberOfReferenceFrames" : @(0),
        @"DPBReferenceFrames" : @[
            @{
                @"FrameNumber" : @(int32_t(frameNum)),
                @"FrameNumberFromIDR" : @(int32_t(frameFromIdr)),
                @"ReferenceType" : @(0),
                @"PresentationTimestamp" : @(int64_t(pts.value)),
                @"PTSTimescale" : @(int32_t(pts.timescale)),
                @"SWRCMetaData" : @{
                    @"Acknowledged" : @(0),
                    @"Reserved" : @(0),
                    @"CadenceIndex" : @(0),
                    @"CadenceAnchor" : @(0),
                    @"RefFrameNum" : @(0),
                },
                @"OriginalBuffer" : @{
                    @"Width" : @(int32_t(width)),
                    @"Height" : @(int32_t(height)),
                    @"IOSurfaceID" : @(0),
                },
                @"RVRABuffer" : @{
                    @"Width" : @(0),
                    @"Height" : @(0),
                    @"IOSurfaceID" : @(0),
                },
            }
        ],
    };

    size_t sary = a.begin(cc("sary"));
    appendSbufCFValue(a, @[ attDict ]);
    a.end(sary);

    a.end(sbuf);
    return std::move(a.buf);
}

/* =========================================================================
 * Host Transport to Kernel Driver
 * ========================================================================= */
class KernelBridge {
public:
    io_connect_t conn = IO_OBJECT_NULL;
    IODataQueueMemory *rxQueue = nullptr;
    uint8_t *txBuf = nullptr;
    uint8_t *surfBuf = nullptr;
    uint64_t surfCap = 0;
    mach_port_t notifyPort = MACH_PORT_NULL;
    std::mutex txMu;
    std::mutex surfMu;
    CVPixelBufferPoolRef pbPool = nullptr;
    uint32_t pbPoolW = 0;
    uint32_t pbPoolH = 0;
    OSType   pbPoolFmt = 0;
    uint64_t copyNs = 0, convertNs = 0;
    uint32_t pictures = 0;

    CVPixelBufferRef allocPooledPixelBufferLocked(uint32_t w, uint32_t h, OSType fmt) {
        if (!pbPool || pbPoolW != w || pbPoolH != h || pbPoolFmt != fmt) {
            if (pbPool) {
                CVPixelBufferPoolRelease(pbPool);
                pbPool = nullptr;
            }
            NSDictionary *poolAttrs = @{
                (__bridge NSString *)kCVPixelBufferPoolMinimumBufferCountKey : @(8),
            };
            NSDictionary *pbAttrs = @{
                (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(fmt),
                (__bridge NSString *)kCVPixelBufferWidthKey : @(w),
                (__bridge NSString *)kCVPixelBufferHeightKey : @(h),
                (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey : @(64),
            };
            if (CVPixelBufferPoolCreate(kCFAllocatorDefault,
                                        (__bridge CFDictionaryRef)poolAttrs,
                                        (__bridge CFDictionaryRef)pbAttrs,
                                        &pbPool) == kCVReturnSuccess && pbPool) {
                pbPoolW = w;
                pbPoolH = h;
                pbPoolFmt = fmt;
            } else {
                pbPool = nullptr;
            }
        }
        CVPixelBufferRef pb = nullptr;
        if (pbPool) {
            if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pbPool, &pb) == kCVReturnSuccess && pb) {
                return pb;
            }
        }
        if (CVPixelBufferCreate(kCFAllocatorDefault, w, h, fmt, nullptr, &pb) != kCVReturnSuccess) {
            return nullptr;
        }
        return pb;
    }

    bool connect() {
        io_service_t svc = IOServiceGetMatchingService(
            kIOMainPortDefault, IOServiceMatching(X1E_VTPV_SERVICE_NAME));
        if (!svc) {
            logMsg("service %s not found in IORegistry", X1E_VTPV_SERVICE_NAME);
            return false;
        }
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), X1E_VTPV_HOST_CLIENT_TYPE, &conn);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS || !conn) {
            logMsg("IOServiceOpen(type=1) failed: 0x%x", kr);
            return false;
        }
        uint64_t out[4] = {};
        uint32_t outCnt = 4;
        kr = IOConnectCallScalarMethod(conn, X1E_VTPV_HOST_SEL_ATTACH, nullptr, 0, out, &outCnt);
        if (kr != KERN_SUCCESS || outCnt < 4) {
            logMsg("HOST_SEL_ATTACH failed: 0x%x", kr);
            IOServiceClose(conn);
            conn = IO_OBJECT_NULL;
            return false;
        }
        rxQueue = reinterpret_cast<IODataQueueMemory *>(out[0]);
        txBuf   = reinterpret_cast<uint8_t *>(out[1]);
        surfBuf = reinterpret_cast<uint8_t *>(out[2]);
        surfCap = out[3];

        notifyPort = IODataQueueAllocateNotificationPort();
        if (!notifyPort) {
            logMsg("IODataQueueAllocateNotificationPort failed");
            return false;
        }
        kr = IOConnectSetNotificationPort(conn, 0, notifyPort, 0);
        if (kr != KERN_SUCCESS) {
            logMsg("IOConnectSetNotificationPort failed: 0x%x", kr);
            return false;
        }
        return true;
    }

    void setActive(bool active, bool decEnabled = false) {
        if (!conn) return;
        uint64_t in[2] = {active ? 1ULL : 0ULL, decEnabled ? 1ULL : 0ULL};
        IOConnectCallScalarMethod(conn, X1E_VTPV_HOST_SEL_SET_ACTIVE, in, 2, nullptr, nullptr);
    }

    bool sendToGuest(uint32_t clientId, const uint8_t *data, uint32_t len) {
        if (!conn || !txBuf || len > X1E_VTPV_HOST_TX_BUF_BYTES) return false;
        std::lock_guard<std::mutex> lk(txMu);
        memcpy(txBuf, data, len);
        uint64_t in[2] = {clientId, len};
        kern_return_t kr = IOConnectCallScalarMethod(conn, X1E_VTPV_HOST_SEL_REPLY, in, 2, nullptr, nullptr);
        return kr == KERN_SUCCESS;
    }

    bool vpuOpen(const X1EVtVpuOpenReq &req, uint32_t &outSlot) {
        if (!conn) return false;
        uint64_t out[1] = {};
        uint32_t outCnt = 1;
        kern_return_t kr = IOConnectCallMethod(
            conn, X1E_VTPV_HOST_SEL_VPU_OPEN,
            nullptr, 0, &req, sizeof(req),
            out, &outCnt, nullptr, nullptr);
        if (kr != KERN_SUCCESS || outCnt < 1) return false;
        outSlot = uint32_t(out[0]);
        return true;
    }

    /* The kernel keeps an app's pictures mapped for the next frames. */
    void dropViews(uint32_t clientId) {
        if (!conn) return;
        uint64_t in[1] = {clientId};
        IOConnectCallScalarMethod(conn, X1E_VTPV_HOST_SEL_DROP_VIEWS, in, 1, nullptr, nullptr);
    }

    void vpuClose(uint32_t slot) {
        if (!conn) return;
        uint64_t in[1] = {slot};
        IOConnectCallScalarMethod(conn, X1E_VTPV_HOST_SEL_VPU_CLOSE, in, 1, nullptr, nullptr);
    }

    bool vpuDecOpen(const X1EVtVpuDecOpenReq &req, uint32_t &outSlot) {
        if (!conn) return false;
        uint64_t out[1] = {};
        uint32_t outCnt = 1;
        kern_return_t kr = IOConnectCallMethod(
            conn, X1E_VTPV_HOST_SEL_VPU_DEC_OPEN,
            nullptr, 0, &req, sizeof(req),
            out, &outCnt, nullptr, nullptr);
        if (kr != KERN_SUCCESS || outCnt < 1) return false;
        outSlot = uint32_t(out[0]);
        return true;
    }

    int vpuDecSubmit(uint32_t slot, const uint8_t *au, uint32_t len, uint64_t token) {
        if (!conn || !surfBuf || !au || len == 0 || len > surfCap) return -1;
        std::lock_guard<std::mutex> lk(surfMu);
        memcpy(surfBuf, au, len);
        X1EVtVpuDecSubmitReq req{};
        req.slot_id   = slot;
        req.au_offset = 0u;
        req.au_bytes  = len;
        req.token     = token;
        kern_return_t kr = IOConnectCallMethod(
            conn, X1E_VTPV_HOST_SEL_VPU_DEC_SUBMIT,
            nullptr, 0, &req, sizeof(req),
            nullptr, nullptr, nullptr, nullptr);
        if (kr == KERN_SUCCESS) return 1;
        if (kr == kIOReturnBusy) return 0;
        if (kr == kIOReturnDeviceError) return kDecSystemError;
        return -1;
    }

    int vpuDecPoll(uint32_t slot, X1EVtVpuDecPollResp &resp, uint32_t timeoutMs) {
        if (!conn) return -1;
        uint64_t in[2] = {slot, timeoutMs};
        size_t outSz = sizeof(resp);
        kern_return_t kr = IOConnectCallMethod(
            conn, X1E_VTPV_HOST_SEL_VPU_DEC_POLL,
            in, 2, nullptr, 0,
            nullptr, nullptr, &resp, &outSz);
        if (kr == kIOReturnDeviceError) return kDecSystemError;
        if (kr != KERN_SUCCESS || outSz < sizeof(resp)) return -1;
        if (resp.status == -35) return 0; /* EAGAIN */
        return (resp.status == 0) ? 1 : -1;
    }

    int vpuDecArm(uint32_t surfaceId, uint32_t slot) {
        if (!conn) return -1;
        const uint64_t in[2] = {surfaceId, slot};
        uint64_t raw = 0;
        uint32_t n = 1;
        const kern_return_t kr = IOConnectCallScalarMethod(conn, X1E_VTPV_HOST_SEL_VPU_DEC_ARM, in, 2, &raw, &n);
        return kr == KERN_SUCCESS ? int(raw) : -1;
    }

    bool vpuDecEmit(uint32_t clientId, uint32_t surfaceId, uint32_t slot, uint32_t rawIdx) {
        if (!conn) return false;
        X1EVtVpuDecEmitReq req{};
        req.client_id  = clientId;
        req.surface_id = surfaceId;
        req.slot_id    = slot;
        req.raw_idx    = rawIdx;
        kern_return_t kr = IOConnectCallMethod(
            conn, X1E_VTPV_HOST_SEL_VPU_DEC_EMIT,
            nullptr, 0, &req, sizeof(req),
            nullptr, nullptr, nullptr, nullptr);
        return kr == KERN_SUCCESS;
    }

    bool vpuDecDrain(uint32_t slot, bool keepAlive) {
        if (!conn) return false;
        uint64_t in[2] = {slot, keepAlive ? 1ULL : 0ULL};
        return IOConnectCallScalarMethod(conn, X1E_VTPV_HOST_SEL_VPU_DEC_DRAIN, in, 2, nullptr, nullptr) == KERN_SUCCESS;
    }

    void vpuDecClose(uint32_t slot) {
        if (!conn) return;
        uint64_t in[1] = {slot};
        IOConnectCallScalarMethod(conn, X1E_VTPV_HOST_SEL_VPU_DEC_CLOSE, in, 1, nullptr, nullptr);
    }

    bool vpuEncodeNv12(uint32_t slot, CVPixelBufferRef pb, uint64_t ptsNs, bool forceIdr,
                       std::vector<uint8_t> &outAnnexB, uint32_t &outPicType, uint32_t &outUs) {
        if (!conn || !surfBuf || !pb || CVPixelBufferGetPlaneCount(pb) != 2) return false;
        const OSType format = CVPixelBufferGetPixelFormatType(pb);
        if (format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange &&
            format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
            return false;
        if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
            return false;

        const uint8_t *ySrc  = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const uint8_t *uvSrc = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        const size_t yW   = CVPixelBufferGetWidthOfPlane(pb, 0);
        const size_t yH   = CVPixelBufferGetHeightOfPlane(pb, 0);
        const size_t yStr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        const size_t uvH  = CVPixelBufferGetHeightOfPlane(pb, 1);
        const size_t uvStr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        if (!ySrc || !uvSrc || yW == 0 || yH == 0 || yW > 4096 || yH > 2176 ||
            (yW & 1) || (yH & 1) || uvH != yH / 2 || yStr < yW || uvStr < yW) {
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            return false;
        }

        const uint32_t dstStr = uint32_t((yW + 127u) & ~127u);
        const uint32_t dstH   = uint32_t((yH + 31u) & ~31u);
        const uint32_t yBytes  = dstStr * dstH;
        const uint32_t uvBytes = dstStr * (dstH / 2u);
        constexpr uint32_t kOutOff = 24u * 1024u * 1024u;
        constexpr uint32_t kOutCap = 8u * 1024u * 1024u;
        if (uint64_t(yBytes) + uint64_t(uvBytes) > kOutOff || surfCap < kOutOff + kOutCap) {
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            return false;
        }

        std::lock_guard<std::mutex> lk(surfMu);
        for (size_t r = 0; r < yH; ++r)
            memcpy(surfBuf + r * dstStr, ySrc + r * yStr, yW);
        uint8_t *uvDst = surfBuf + yBytes;
        for (size_t r = 0; r < uvH; ++r)
            memcpy(uvDst + r * dstStr, uvSrc + r * uvStr, yW);
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

        X1EVtVpuEncodeReq req{};
        req.slot_id    = slot;
        req.flags      = forceIdr ? X1E_VPU_ENC_FLAG_FORCE_IDR : 0u;
        req.y_offset   = 0u;
        req.y_stride   = dstStr;
        req.uv_offset  = yBytes;
        req.uv_stride  = dstStr;
        req.out_offset = kOutOff;
        req.out_cap    = kOutCap;
        req.pts_ns     = ptsNs;

        X1EVtVpuEncodeResp resp{};
        size_t respSz = sizeof(resp);
        kern_return_t kr = IOConnectCallStructMethod(
            conn, X1E_VTPV_HOST_SEL_VPU_ENCODE,
            &req, sizeof(req), &resp, &respSz);
        if (kr != KERN_SUCCESS || resp.status != 0 || resp.out_bytes == 0 || resp.out_bytes > kOutCap) {
            return false;
        }
        outAnnexB.assign(surfBuf + kOutOff, surfBuf + kOutOff + resp.out_bytes);
        outPicType = resp.pic_type;
        outUs      = resp.enc_us;
        return true;
    }

    /* Reads guest IOSurface into a newly created CVPixelBufferRef (420v or 420f). */
    CVPixelBufferRef readSurfaceAsCVPixelBuffer(uint32_t clientId, uint32_t surfaceId,
                                                uint32_t targetW, uint32_t targetH,
                                                uint32_t *outSrcFmt = nullptr) {
        std::lock_guard<std::mutex> lk(surfMu);
        uint64_t in[2] = {clientId, surfaceId};
        X1EVtSurfaceInfo info = {};
        size_t outSz = sizeof(info);
        const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        kern_return_t kr = IOConnectCallMethod(
            conn, X1E_VTPV_HOST_SEL_READ_SURFACE,
            in, 2, nullptr, 0, nullptr, nullptr, &info, &outSz);
        if (kr != KERN_SUCCESS || outSz < sizeof(info) || !surfBuf || !info.bytes_copied ||
            info.bytes_copied > surfCap) {
            logMsg("READ_SURFACE cid=%u sid=%u failed kr=0x%x", clientId, surfaceId, kr);
            return nullptr;
        }
        if (outSrcFmt) *outSrcFmt = info.pixel_format;
        const uint64_t copied = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

        const uint32_t w = targetW ? targetW : info.width;
        const uint32_t h = targetH ? targetH : info.height;
        if (!w || !h || (w & 1u) || (h & 1u) || w > info.width || h > info.height)
            return nullptr;
        const bool isFullRange = (info.pixel_format == cc("420f") || info.pixel_format == cc("444f"));
        const OSType dstFmt = isFullRange
            ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

        CVPixelBufferRef pb = allocPooledPixelBufferLocked(w, h, dstFmt);
        if (!pb) return nullptr;
        if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
            CVPixelBufferRelease(pb);
            return nullptr;
        }

        uint8_t *dstY  = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        uint8_t *dstUV = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        const size_t dstYStride  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        const size_t dstUVStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        if (!dstY || !dstUV || dstYStride < w || dstUVStride < w) {
            CVPixelBufferUnlockBaseAddress(pb, 0);
            CVPixelBufferRelease(pb);
            return nullptr;
        }
        const auto fitsPlane = [&](uint32_t index, uint32_t rows, uint64_t rowBytes) {
            const auto &plane = info.planes[index];
            return plane.height >= rows && plane.stride >= rowBytes && plane.offset <= info.bytes_copied &&
                   rows <= (info.bytes_copied - plane.offset) / plane.stride;
        };

        bool ok = false;
        if ((info.pixel_format == cc("420v") || info.pixel_format == cc("420f")) && info.plane_count >= 2) {
            const uint64_t yOff = info.planes[0].offset, yStr = info.planes[0].stride;
            const uint64_t uvOff = info.planes[1].offset, uvStr = info.planes[1].stride;
            const uint32_t copyW = std::min<uint32_t>(w, uint32_t(info.planes[0].width));
            const uint32_t copyH = std::min<uint32_t>(h, uint32_t(info.planes[0].height));
            const uint32_t uvH   = std::min<uint32_t>(h / 2, uint32_t(info.planes[1].height));
            if (copyW == w && copyH == h && uvH == h / 2 &&
                fitsPlane(0, h, w) && fitsPlane(1, h / 2, w)) {
                for (uint32_t y = 0; y < copyH; ++y)
                    memcpy(dstY + y * dstYStride, surfBuf + yOff + y * yStr, copyW);
                const uint32_t uvBytes = std::min<uint32_t>(copyW, uint32_t(uvStr));
                for (uint32_t y = 0; y < uvH; ++y)
                    memcpy(dstUV + y * dstUVStride, surfBuf + uvOff + y * uvStr, uvBytes);
                ok = true;
            }
        } else if ((info.pixel_format == cc("444f") || info.pixel_format == cc("444v")) && info.plane_count >= 2) {
            /* 444f/444v BiPlanar: plane 0 is Y (w x h, 1 B/px), plane 1 is interleaved CbCr (w x h, 2 B/px).
             * Downsample CbCr 2x2 box filter into 420f/420v UV plane. */
            const uint64_t yOff = info.planes[0].offset, yStr = info.planes[0].stride;
            const uint64_t uvOff = info.planes[1].offset, uvStr = info.planes[1].stride;
            const uint32_t copyW = std::min<uint32_t>(w, uint32_t(info.planes[0].width));
            const uint32_t copyH = std::min<uint32_t>(h, uint32_t(info.planes[0].height));
            if (copyW == w && copyH == h && fitsPlane(0, h, w) && fitsPlane(1, h, 2ULL * w)) {
                for (uint32_t y = 0; y < copyH; ++y)
                    memcpy(dstY + y * dstYStride, surfBuf + yOff + y * yStr, copyW);
                const uint32_t halfW = copyW / 2;
                const uint32_t halfH = copyH / 2;
                for (uint32_t y = 0; y < halfH; ++y) {
                    const uint8_t *r0 = surfBuf + uvOff + (2u * y) * uvStr;
                    const uint8_t *r1 = surfBuf + uvOff + (2u * y + 1u) * uvStr;
                    uint8_t *d = dstUV + y * dstUVStride;
                    uint32_t x = 0;
#if defined(__aarch64__)
                    for (; x + 8u <= halfW; x += 8u) {
                        /* Load 16 pixels (32 bytes) of interleaved CbCr from two rows */
                        uint8x16x2_t a0 = vld2q_u8(r0 + x * 4u);
                        uint8x16x2_t a1 = vld2q_u8(r1 + x * 4u);
                        uint8x8x2_t outUv;
                        outUv.val[0] = vrshrn_n_u16(vpadalq_u8(vpaddlq_u8(a0.val[0]), a1.val[0]), 2);
                        outUv.val[1] = vrshrn_n_u16(vpadalq_u8(vpaddlq_u8(a0.val[1]), a1.val[1]), 2);
                        vst2_u8(d + x * 2u, outUv);
                    }
#endif
                    for (; x < halfW; ++x) {
                        const uint32_t sx = x * 4u;
                        d[2u * x + 0] = uint8_t((uint32_t(r0[sx + 0]) + r0[sx + 2] + r1[sx + 0] + r1[sx + 2] + 2u) >> 2);
                        d[2u * x + 1] = uint8_t((uint32_t(r0[sx + 1]) + r0[sx + 3] + r1[sx + 1] + r1[sx + 3] + 2u) >> 2);
                    }
                }
                ok = true;
            }
        } else if (info.pixel_format == cc("BGRA") || info.pixel_format == kCVPixelFormatType_32BGRA) {
            const uint32_t srcStr = info.bytes_per_row ? info.bytes_per_row : (info.width * 4u);
            const uint32_t copyW = std::min<uint32_t>(w, info.width);
            const uint32_t copyH = std::min<uint32_t>(h, info.height);
            if (srcStr >= 4ULL * w && uint64_t(copyH) * srcStr <= info.bytes_copied) {
                x1e_px::bgraTo420v(surfBuf, srcStr, dstY, dstYStride, dstUV, dstUVStride, copyW, copyH);
                ok = true;
            }
        } else {
            logMsg("unsupported IOSurface format '%s' (0x%08x) planes=%u %ux%u",
                   ccStr(info.pixel_format).c_str(), info.pixel_format, info.plane_count, info.width, info.height);
        }

        CVPixelBufferUnlockBaseAddress(pb, 0);
        if (!ok) {
            CVPixelBufferRelease(pb);
            return nullptr;
        }
        copyNs += copied - began;
        convertNs += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - copied;
        if (++pictures == 600u) {
            logMsg("pictures in: copy %.2f ms, conversion %.2f ms on average of %u", copyNs / 1e6 / pictures,
                   convertNs / 1e6 / pictures, pictures);
            copyNs = convertNs = pictures = 0;
        }
        return pb;
    }

    void disconnect() {
        setActive(false, false);
        {
            std::lock_guard<std::mutex> lk(surfMu);
            if (pbPool) {
                CVPixelBufferPoolRelease(pbPool);
                pbPool = nullptr;
                pbPoolW = pbPoolH = 0;
                pbPoolFmt = 0;
            }
        }
        if (conn) {
            IOServiceClose(conn);
            conn = IO_OBJECT_NULL;
        }
        if (notifyPort) {
            mach_port_destroy(mach_task_self(), notifyPort);
            notifyPort = MACH_PORT_NULL;
        }
    }
};

static KernelBridge gBridge;

} /* namespace */
namespace {
#include "X1EVtDecoder.h"

struct DecBridgeImpl final : x1e_vt_dec::IDecBridge {
    bool sendToGuest(uint32_t clientId, const uint8_t *data, uint32_t len) override {
        return gBridge.sendToGuest(clientId, data, len);
    }
    bool decOpen(const X1EVtVpuDecOpenReq &req, uint32_t &outSlot) override {
        return gBridge.vpuDecOpen(req, outSlot);
    }
    int decSubmit(uint32_t slot, const uint8_t *au, uint32_t len, uint64_t token) override {
        return gBridge.vpuDecSubmit(slot, au, len, token);
    }
    int decPoll(uint32_t slot, X1EVtVpuDecPollResp &resp, uint32_t timeoutMs) override {
        return gBridge.vpuDecPoll(slot, resp, timeoutMs);
    }
    int decArm(uint32_t surfaceId, uint32_t slot) override {
        return gBridge.vpuDecArm(surfaceId, slot);
    }
    bool decEmit(uint32_t clientId, uint32_t surfaceId, uint32_t slot, uint32_t rawIdx) override {
        return gBridge.vpuDecEmit(clientId, surfaceId, slot, rawIdx);
    }
    bool decDrain(uint32_t slot, bool keepAlive) override {
        return gBridge.vpuDecDrain(slot, keepAlive);
    }
    void decClose(uint32_t slot) override {
        gBridge.vpuDecClose(slot);
    }
};
static DecBridgeImpl gDecBridge;

/* =========================================================================
 * Per-Session Encoder Context
 * ========================================================================= */
struct SessionKey {
    uint32_t clientId;
    uint8_t uuid[16];
    bool operator<(const SessionKey &o) const {
        if (clientId != o.clientId) return clientId < o.clientId;
        return memcmp(uuid, o.uuid, 16) < 0;
    }
};

class EncoderSession;

struct FrameMeta {
    int64_t token = 0;
    uint8_t pixelUuid[16] = {};
    CMTime pts = kCMTimeInvalid;
    CMTime dur = kCMTimeInvalid;
    uint64_t seq = 0;
    uint32_t tileIdx = 0;
    bool wantGlobalIdr = false;
    bool outSyncHint = false;
    uint64_t anchorGen = 0;
    uint64_t frameGen = 0;
    std::string fprKeys;
    std::weak_ptr<EncoderSession> owner;
    std::chrono::steady_clock::time_point submitTs;
};

struct PendingEmit {
    int64_t token = 0;
    uint8_t pixelUuid[16] = {};
    int32_t error = 0;
    std::vector<uint8_t> sbuf;
    /* Mode 5 严格保序 DPB 重写字段（在 reorderMap 按 seq 有序出队时完成无损重写） */
    bool needDpbRewrite = false;
    uint32_t tileIdx = 0;
    bool wantGlobalIdr = false;
    bool outSyncHint = false;
    CMTime pts = kCMTimeInvalid;
    CMTime dur = kCMTimeInvalid;
    uint32_t fnum = 0;
    uint32_t fIdr = 0;
    std::vector<uint8_t> rawAu;
    std::vector<uint8_t> rawHvcc;
};

struct TileModeConfig {
    /* 0=单会话基线, 1=4-Tile All-Intra, 2=4-Tile IPPP(原生), 3=4-Tile IPPP+SPS/PPS,
     * 4=单会话+透传VCP外部DPB, 5=4-Tile IPPP(DroppableP)+无损共享DPB重写器(SW回退),
     * 6=4-Tile VPU33 硬件HEVC+共享DPB(默认高速), 7=1-Slot VPU33 All-Intra */
    int32_t mode = 6;
    float quality = 0.0f; /* <=0 表示按 mode 使用默认值 */
    int32_t coresPerTile = 0; /* <=0 表示使用默认值 */
    int32_t pacingMs = 0; /* 可选大帧平滑间隔 (ms) */
};

static TileModeConfig readTileModePref() {
    TileModeConfig cfg;
    FILE *fp = fopen("/Library/Preferences/x1e_vtpv_tile_mode", "r");
    if (!fp) return cfg;
    char buf[128] = {};
    if (fgets(buf, sizeof(buf), fp)) {
        int m = 1;
        float q = 0.0f;
        int c = 0;
        int p = 0;
        int n = sscanf(buf, "%d %f %d %d", &m, &q, &c, &p);
        if (n >= 1 && m >= 0 && m <= 7) cfg.mode = m;
        if (n >= 2 && q >= 0.10f && q <= 0.95f) cfg.quality = q;
        if (n >= 3 && c >= 1 && c <= 12) cfg.coresPerTile = c;
        if (n >= 4 && p >= 0 && p <= 50) cfg.pacingMs = p;
    }
    fclose(fp);
    return cfg;
}

/* Convert Annex-B HEVC bitstream from VPU33 into ISO/IEC 14496-15 hvcC (when VPS/SPS/PPS present)
 * and 4-byte length-prefixed AVCC VCL Access Unit. */
static bool annexBHevcToHvccAndAvcc(const uint8_t *data, size_t len,
                                    std::vector<uint8_t> &ioHvcc,
                                    std::vector<uint8_t> &outAvcc,
                                    bool &outIsKey) {
    outAvcc.clear();
    outIsKey = false;
    std::vector<uint8_t> vps, sps, pps;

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
        if (j > start + 2) {
            const uint8_t *nal = data + start;
            const size_t nlen = j - start;
            const uint8_t nt = (nal[0] >> 1) & 0x3fu;
            if (nt == 32) vps.assign(nal, nal + nlen);
            else if (nt == 33) sps.assign(nal, nal + nlen);
            else if (nt == 34) pps.assign(nal, nal + nlen);
            else if (nt <= 31) {
                if (nt == 19 || nt == 20 || nt == 21) outIsKey = true;
                uint8_t sz[4] = {
                    uint8_t(nlen >> 24), uint8_t(nlen >> 16),
                    uint8_t(nlen >> 8),  uint8_t(nlen)
                };
                outAvcc.insert(outAvcc.end(), sz, sz + 4);
                outAvcc.insert(outAvcc.end(), nal, nal + nlen);
            }
        }
        i = j;
    }

    if (!vps.empty() && !sps.empty() && !pps.empty()) {
        std::vector<uint8_t> h(23, 0);
        h[0] = 1; /* configurationVersion */
        /* Extract 12-byte general_profile_tier_level from SPS RBSP (skip 2B NAL hdr + 1B vps/maxSub/nest) */
        auto br = x1e_hevc::BitReader::fromNalPayload(sps.data() + 2, sps.size() - 2, 32);
        if (br.rbsp.size() >= 13) {
            for (int k = 0; k < 12; ++k) h[1 + k] = br.rbsp[1 + k];
        } else {
            h[1] = 0x01; /* Main */
            h[12] = 153; /* Level 5.1 */
        }
        h[13] = 0xF0; /* min_spatial_segmentation_idc */
        h[14] = 0x00;
        h[15] = 0xFC; /* parallelismType */
        h[16] = 0xFD; /* chromaFormat = 1 (4:2:0) */
        h[17] = 0xF8; /* bitDepthLumaMinus8 = 0 */
        h[18] = 0xF8; /* bitDepthChromaMinus8 = 0 */
        h[21] = 0x0F; /* lengthSizeMinusOne = 3 (4-byte AVCC), temporalIdNested=1 */
        h[22] = 3;    /* numOfArrays: VPS, SPS, PPS */
        auto pushArr = [&](uint8_t nt, const std::vector<uint8_t> &nal) {
            h.push_back(uint8_t(0x80u | nt));
            h.push_back(0); h.push_back(1);
            h.push_back(uint8_t(nal.size() >> 8));
            h.push_back(uint8_t(nal.size() & 0xff));
            h.insert(h.end(), nal.begin(), nal.end());
        };
        pushArr(32, vps);
        pushArr(33, sps);
        pushArr(34, pps);
        ioHvcc = std::move(h);
    }

    return !outAvcc.empty() && !ioHvcc.empty();
}

/* Convert Annex-B H.264 bitstream from VPU33 into ISO/IEC 14496-15 avcC (when SPS/PPS present)
 * and 4-byte length-prefixed AVCC VCL Access Unit. */
static bool annexBAvcToAvccAndAvcC(const uint8_t *data, size_t len,
                                   std::vector<uint8_t> &ioAvcC,
                                   std::vector<uint8_t> &outAvcc,
                                   bool &outIsKey) {
    outAvcc.clear();
    outIsKey = false;
    std::vector<uint8_t> sps, pps;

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
        if (j > start + 1) {
            const uint8_t *nal = data + start;
            const size_t nlen = j - start;
            const uint8_t nt = nal[0] & 0x1fu;
            if (nt == 7) sps.assign(nal, nal + nlen);
            else if (nt == 8) pps.assign(nal, nal + nlen);
            else if (nt >= 1 && nt <= 5) {
                if (nt == 5) outIsKey = true;
                uint8_t sz[4] = {
                    uint8_t(nlen >> 24), uint8_t(nlen >> 16),
                    uint8_t(nlen >> 8),  uint8_t(nlen)
                };
                outAvcc.insert(outAvcc.end(), sz, sz + 4);
                outAvcc.insert(outAvcc.end(), nal, nal + nlen);
            }
        }
        i = j;
    }

    if (sps.size() >= 4 && pps.size() >= 1) {
        std::vector<uint8_t> c;
        c.reserve(11 + sps.size() + pps.size());
        c.push_back(1u); /* configurationVersion */
        c.push_back(sps[1]); /* AVCProfileIndication */
        c.push_back(sps[2]); /* profile_compatibility */
        c.push_back(sps[3]); /* AVCLevelIndication */
        c.push_back(0xFFu);  /* lengthSizeMinusOne = 3 (4-byte AVCC) */
        c.push_back(0xE1u);  /* numOfSequenceParameterSets = 1 */
        c.push_back(uint8_t(sps.size() >> 8));
        c.push_back(uint8_t(sps.size() & 0xff));
        c.insert(c.end(), sps.begin(), sps.end());
        c.push_back(1u);     /* numOfPictureParameterSets = 1 */
        c.push_back(uint8_t(pps.size() >> 8));
        c.push_back(uint8_t(pps.size() & 0xff));
        c.insert(c.end(), pps.begin(), pps.end());
        ioAvcC = std::move(c);
    }

    return !outAvcc.empty() && !ioAvcC.empty();
}

static std::array<uint8_t, 64> computeYFingerprint(CVPixelBufferRef pb) {
    std::array<uint8_t, 64> fp{};
    if (!pb) return fp;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return fp;
    }
    const uint8_t *yBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    const size_t yW = CVPixelBufferGetWidthOfPlane(pb, 0);
    const size_t yH = CVPixelBufferGetHeightOfPlane(pb, 0);
    const size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    if (yBase && yW >= 8 && yH >= 8 && yStride >= yW) {
        for (size_t gy = 0; gy < 8; ++gy) {
            const size_t sy = (gy * yH) / 8 + yH / 16;
            const uint8_t *row = yBase + std::min(sy, yH - 1) * yStride;
            for (size_t gx = 0; gx < 8; ++gx) {
                const size_t sx = (gx * yW) / 8 + yW / 16;
                fp[gy * 8 + gx] = row[std::min(sx, yW - 1)];
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return fp;
}

class EncoderSession : public std::enable_shared_from_this<EncoderSession> {
public:
    static constexpr uint32_t kMaxTiles = 4u;
    static constexpr uint32_t kMaxPendingSingle = 6u;
    static constexpr uint32_t kMaxPendingTile = 12u;

    uint32_t clientId = 0;
    int32_t pid = -1;
    uint8_t uuid[16] = {};
    uint32_t codec = 0; /* 'hvc1' or 'avc1' */
    uint32_t width = 0;
    uint32_t height = 0;
    bool configured = false;
    bool invalidated = false;
    std::atomic<bool> invalidatedAtomic{false};
    std::atomic<uint32_t> pendingEncodes{0}, mostPending{0};
    std::atomic<bool> liveClient{false}; /* it has set RealTime: rather lose a frame than be late */

    std::mutex mu;
    NSMutableDictionary *props = nil;
    TileModeConfig tileCfg;
    uint32_t tileCount = 1u;
    bool useVpuHw = false;
    uint32_t vpuSlots[kMaxTiles] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
    std::vector<uint8_t> vpuHvcc[kMaxTiles];
    VTCompressionSessionRef tileVts[kMaxTiles] = {};
    OSType backendSrcFmt = 0;
    dispatch_queue_t encodeQueue = nullptr;
    dispatch_queue_t tileQueues[kMaxTiles] = {};

    /* 4-Tile 内容指纹路由与无损静止条带缓存状态（tileLastYuv/Gen/Seq 仅在 encodeQueue 串行访问） */
    std::array<uint8_t, 64> tileFp[kMaxTiles] = {};
    bool tileFpValid[kMaxTiles] = {};
    std::atomic<bool> tileForceKey[kMaxTiles] = {};
    double lastTilePtsSec = -1.0;
    uint32_t lastTileSlot = 0;
    uint32_t tileRrNext = 0;

    std::vector<uint8_t> tileLastYuv[kMaxTiles];
    uint64_t tileAnchorGen[kMaxTiles] = {};
    uint64_t tileAnchorSeq[kMaxTiles] = {};
    uint64_t tileFrameGen[kMaxTiles] = {};
    std::chrono::steady_clock::time_point tileLastKeyTs[kMaxTiles] = {};
    std::mutex cacheMu;
    struct CachedTileP {
        uint64_t anchorGen = 0;
        uint64_t frameGen = 0;
        std::vector<uint8_t> rawAu;
        std::vector<uint8_t> rawHvcc;
    } tileCachedP[kMaxTiles];
    std::atomic<uint64_t> framesCacheHit{0};

    /* Serialized Eemt emission state machine (one in-flight Eemt awaiting guest ACK) */
    std::mutex emitMu;
    std::condition_variable emitCv;
    x1e_hevc::MultiTileDpbRewriter dpbRewriter;
    uint32_t dpbRewriteFailCount = 0;
    std::map<uint64_t, PendingEmit> reorderMap;
    uint64_t nextEmitSeq = 0;
    std::deque<PendingEmit> emitQueue;
    uint64_t nextEmitReq = 1;
    x1e_video::EmitWindow emitWindow;
    bool emitRunning = false;
    bool emitStop = false;
    dispatch_queue_t emitDispatch = nullptr;

    /* 编码统计（4 路并行回调可能并发更新，由 statsMu 保护） */
    std::mutex statsMu;
    std::atomic<uint64_t> framesIn{0};
    std::atomic<uint64_t> framesDropped{0};
    uint64_t framesOut = 0;
    uint64_t bytesOutSum = 0;
    double   encodeMsSum = 0.0;
    uint32_t tileFrameFromIdr[kMaxTiles] = {};
    std::chrono::steady_clock::time_point lastStatTs;
    uint64_t lastStatFrames = 0;

    EncoderSession(uint32_t cid, int32_t p, const uint8_t *u, uint32_t c)
        : clientId(cid), pid(p), codec(c) {
        memcpy(uuid, u, 16);
        lastStatTs = std::chrono::steady_clock::now();
        props = [[NSMutableDictionary alloc] init];
        props[@"UsingHardwareAcceleratedVideoEncoder"] = @NO;
        props[@"RealTime"] = @YES;
        props[@"AllowFrameReordering"] = @NO;
        props[@"AllowTemporalCompression"] = @YES;
        props[@"ExpectedFrameRate"] = @(60);
        props[@"AverageBitRate"] = @(8000000);
        props[@"MaxKeyFrameInterval"] = @(120);
        props[@"MaxKeyFrameIntervalDuration"] = @(2.0);
        props[@"FieldCount"] = @(1);
        props[@"ProfileLevel"] = (codec == cc("hvc1")) ? @"HEVC_Main_AutoLevel" : @"H264_High_AutoLevel";
        props[@"OutputBitDepth"] = @(8);
        props[@"MaxEncoderPixelRate"] = @(500000000ULL);
        props[@"NumberOfCores"] = @(12);
        props[@"EnableLowLatencyRateControl"] = @YES;
        props[@"AllowOpenGOP"] = @NO;
        props[@"MaxFrameDelayCount"] = @(0);
        props[@"Priority"] = @(0);
        dispatch_queue_attr_t hiAttr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        encodeQueue = dispatch_queue_create("com.x1e.vt.enc", hiAttr);
        emitDispatch = dispatch_queue_create("com.x1e.vt.emit", hiAttr);
        for (uint32_t i = 0; i < kMaxTiles; ++i) {
            char qname[32];
            snprintf(qname, sizeof(qname), "com.x1e.vt.tile%u", i);
            tileQueues[i] = dispatch_queue_create(qname, hiAttr);
        }
    }

    ~EncoderSession() {
        /* 兜底释放：正常路径下 tileVts 已在各自串行 tileQueues 上销毁。 */
        for (uint32_t i = 0; i < kMaxTiles; ++i) {
            if (vpuSlots[i] != UINT32_MAX) {
                gBridge.vpuClose(vpuSlots[i]);
                vpuSlots[i] = UINT32_MAX;
            }
            if (tileVts[i]) {
                VTCompressionSessionInvalidate(tileVts[i]);
                CFRelease(tileVts[i]);
                tileVts[i] = nullptr;
            }
        }
        {
            std::lock_guard<std::mutex> lk(emitMu);
            emitStop = true;
            reorderMap.clear();
            emitQueue.clear();
            emitWindow.request = 0;
        }
        emitCv.notify_all();
        if (props) { props = nil; }
    }

    bool isInvalidated() const {
        return invalidatedAtomic.load(std::memory_order_acquire);
    }

    bool sendReply(uint32_t type, uint64_t req, int32_t err, bool addInf = false, uint32_t inf = 0) {
        WireBuilder w(type, kFlagReply, uuid, req);
        w.s32(cc(",err"), err);
        if (addInf) w.u32(cc(",inf"), inf);
        return gBridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()));
    }

    void startEmitLoopIfNeeded() {
        std::lock_guard<std::mutex> lk(emitMu);
        if (emitRunning || emitStop) return;
        emitRunning = true;
        auto self = shared_from_this();
        dispatch_async(emitDispatch, ^{
            self->runEmitLoop();
        });
    }

    static void appendFillerNal(std::vector<uint8_t> &bitbuf, uint32_t codecType) {
        if (bitbuf.empty()) return;
        constexpr uint32_t kFillerNalLen = 1024u;
        const size_t dataLen = bitbuf.size();
        bitbuf.resize(dataLen + 4u + kFillerNalLen);
        uint8_t *f = bitbuf.data() + dataLen;
        put32(f, kFillerNalLen);
        if (codecType == cc("hvc1")) {
            f[4] = 0x4c; /* HEVC NAL type 38 (FD_NUT), non-VCL (bit6=1) */
            f[5] = 0x01; /* nuh_layer_id=0, nuh_temporal_id_plus1=1 */
            memset(f + 6, 0xff, kFillerNalLen - 3u);
            f[4 + kFillerNalLen - 1u] = 0x80; /* rbsp_trailing_bits */
        } else {
            f[4] = 0x0c; /* H.264 NAL type 12 (Filler Data), non-VCL */
            memset(f + 5, 0xff, kFillerNalLen - 2u);
            f[4 + kFillerNalLen - 1u] = 0x80; /* rbsp_trailing_bits */
        }
    }

    /* 在 emitMu 保护下按严格 seq 顺序执行 Mode 5 无损 4-Tile 共享 DPB 重写 + 1024 B Filler NAL 封装 */
    void finalizeOrderedItemLocked(PendingEmit &item) {
        if (!item.needDpbRewrite || item.error != 0) return;
        item.needDpbRewrite = false;
        std::vector<uint8_t> outAu;
        bool outIsSync = false;
        const uint8_t *useHvcc = item.rawHvcc.data();
        size_t useHvccLen = item.rawHvcc.size();

        if (dpbRewriter.ensureHvcc(item.rawHvcc.data(), item.rawHvcc.size()) &&
            dpbRewriter.rewriteAccessUnit(item.tileIdx, item.rawAu.data(), item.rawAu.size(),
                                          item.wantGlobalIdr, outAu, outIsSync)) {
            useHvcc = dpbRewriter.rewrittenHvcc.data();
            useHvccLen = dpbRewriter.rewrittenHvcc.size();
        } else {
            if (dpbRewriteFailCount < 5u) {
                logMsg("WARN cid=%u dpb rewrite fallback seq=%u tile=%u", clientId, item.fnum, item.tileIdx);
            }
            dpbRewriteFailCount++;
            outAu = std::move(item.rawAu);
            outIsSync = item.wantGlobalIdr;
        }
        appendFillerNal(outAu, codec);
        const bool finalSync = outIsSync || item.outSyncHint;
        item.sbuf = buildSbufAtom(outAu.data(), uint32_t(outAu.size()),
                                  codec, useHvcc, uint32_t(useHvccLen),
                                  item.pts, item.dur, width, height, finalSync,
                                  item.fnum, finalSync ? 0u : item.fIdr);
        if (item.sbuf.empty()) item.error = kVtMalfunction;
        item.rawAu.clear();
        item.rawAu.shrink_to_fit();
        item.rawHvcc.clear();
        item.rawHvcc.shrink_to_fit();
    }

    void enqueueOrderedEmit(uint64_t seq, PendingEmit &&pe) {
        bool pushed = false;
        {
            std::lock_guard<std::mutex> lk(emitMu);
            if (emitStop) return;
            if (seq < nextEmitSeq || seq >= emitWindow.submitted || reorderMap.count(seq)) {
                emitWindow.noteError(kVtMalfunction);
                return;
            }
            reorderMap.emplace(seq, std::move(pe));
            while (!reorderMap.empty() && reorderMap.begin()->first == nextEmitSeq) {
                auto it = reorderMap.begin();
                finalizeOrderedItemLocked(it->second);
                emitWindow.noteError(it->second.error);
                emitQueue.push_back(std::move(it->second));
                reorderMap.erase(it);
                ++nextEmitSeq;
                pushed = true;
            }
        }
        if (pushed) {
            startEmitLoopIfNeeded();
            emitCv.notify_all();
        }
    }

    void onGuestEmitAck(uint64_t req, int32_t err) {
        std::lock_guard<std::mutex> lk(emitMu);
        if (emitWindow.finish(req, err)) {
            if (err && gVerbose) {
                logMsg("guest Eemt ACK err=%d req=%llu", err, (unsigned long long)req);
            }
            emitCv.notify_all();
        }
    }

    void runEmitLoop() {
        auto lastLargeEmitTs = std::chrono::steady_clock::time_point::min();
        while (true) {
            PendingEmit item;
            uint64_t reqId = 0;
            {
                std::unique_lock<std::mutex> lk(emitMu);
                emitCv.wait(lk, [&] {
                    return emitStop || (!emitQueue.empty() && !emitWindow.request);
                });
                if (emitStop) break;
                /* 4-Tile 大帧 Wi-Fi 突发平滑：当相邻大帧间隔 < pacingMs 且队列未积压时，
                 * 将 4 条带并行完帧的背靠背 UDP 突发摊平，显著压低 Wi-Fi 发送环尾丢；
                 * 通过 emitCv.wait_for 等待，stopSession 时 0ms 立即唤醒。 */
                const int32_t paceMs = (isHighPerfScreenTile() && tileCount > 1u) ? tileCfg.pacingMs : 0;
                if (paceMs > 0 && emitQueue.size() <= 8u &&
                    emitQueue.front().sbuf.size() > 12288u &&
                    lastLargeEmitTs != std::chrono::steady_clock::time_point::min()) {
                    const auto target = lastLargeEmitTs + std::chrono::milliseconds(paceMs);
                    const auto now = std::chrono::steady_clock::now();
                    if (now < target) {
                        emitCv.wait_until(lk, target, [&] { return emitStop; });
                        if (emitStop) break;
                        if (emitQueue.empty() || emitWindow.request) continue;
                    }
                }
                item = std::move(emitQueue.front());
                emitQueue.pop_front();
                reqId = nextEmitReq++;
                emitWindow.request = reqId;
            }
            if (item.sbuf.size() > 12288u) {
                lastLargeEmitTs = std::chrono::steady_clock::now();
            }

            /* Fragment into <= 0x4000-byte Eemt messages */
            const uint32_t total = uint32_t(item.sbuf.size());
            uint32_t off = 0;
            bool sentOk = true;
            do {
                WireBuilder w(cc("Eemt"), kFlagHostReq, uuid, reqId);
                if (off == 0) {
                    w.s64(cc(",frm"), item.token);
                    w.s32(cc(",err"), item.error);
                    w.u32(cc(",efl"), item.error ? 3u : 1u);
                    w.uuid(cc(",uui"), item.pixelUuid);
                }
                if (total > off) {
                    uint32_t avail = kMessageLimit - uint32_t(w.buf.size()) - 16u;
                    uint32_t chunk = total - off;
                    if (chunk > avail) {
                        chunk = avail;
                        w.setFlags(kContinuation);
                    }
                    w.sampleChunk(cc(",sbf"), item.sbuf.data() + off, chunk);
                    off += chunk;
                }
                if (!gBridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()))) {
                    sentOk = false;
                    break;
                }
            } while (off < total);

            if (!sentOk) {
                std::lock_guard<std::mutex> lk(emitMu);
                emitWindow.finish(reqId, kVtMalfunction);
                emitCv.notify_all();
                continue;
            }

            /* Wait for guest Eemt ACK (up to 1500 ms so a dead client never wedges us) */
            std::unique_lock<std::mutex> lk(emitMu);
            emitCv.wait_for(lk, std::chrono::milliseconds(1500), [&] {
                return emitStop || !emitWindow.request;
            });
            if (emitWindow.finish(reqId, kVtMalfunction)) {
                if (gVerbose) logMsg("Eemt ACK timeout cid=%u req=%llu", clientId, (unsigned long long)reqId);
                emitCv.notify_all();
            }
            if (emitStop) break;
        }
        std::lock_guard<std::mutex> lk(emitMu);
        emitRunning = false;
        emitCv.notify_all();
    }

    static void vtOutputCallback(void *outputCallbackRefCon,
                                 void *sourceFrameRefCon,
                                 OSStatus status,
                                 VTEncodeInfoFlags infoFlags,
                                 CMSampleBufferRef sampleBuffer) {
        (void)outputCallbackRefCon;
        (void)infoFlags;
        std::unique_ptr<FrameMeta> meta(static_cast<FrameMeta *>(sourceFrameRefCon));
        if (!meta) return;
        /* 通过 weak_ptr 升级为强引用，彻底杜绝会话销毁后异步回调触发 UAF。 */
        auto self = meta->owner.lock();
        if (!self || self->isInvalidated()) return;

        PendingEmit pe;
        pe.token = meta->token;
        memcpy(pe.pixelUuid, meta->pixelUuid, 16);

        if (status != noErr || !sampleBuffer) {
            pe.error = status ? int32_t(status) : kVtMalfunction;
            self->enqueueOrderedEmit(meta->seq, std::move(pe));
            return;
        }

        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sampleBuffer);
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sampleBuffer);
        if (!bb || !fd) {
            pe.error = kVtMalfunction;
            self->enqueueOrderedEmit(meta->seq, std::move(pe));
            return;
        }

        size_t dataLen = CMBlockBufferGetDataLength(bb);
        const bool useMode5Dpb = (self->tileCfg.mode == 5 && self->tileCount > 1u && self->codec == cc("hvc1"));
        std::vector<uint8_t> bitbuf;
        if (dataLen > 0) {
            bitbuf.resize(dataLen);
            CMBlockBufferCopyDataBytes(bb, 0, dataLen, bitbuf.data());
            if (!useMode5Dpb) {
                /* 在最后一个 VCL NAL 之后追加 1024 B 标准 Filler Data NAL（HEVC FD_NUT=38 / AVC=12）：
                 * 1) 对普通 HEVC/AVC 解码器完全合标（自动忽略，0 PSNR 影响）；
                 * 2) 满足 macOS VCPRealtimeEncoder (avconferenced 高性能屏幕共享) 在 4 字节 AVCC 模式下
                 *    于末个 VCL NAL 尾部原地写入扩展尾部并裁切所需的 CMBlockBuffer 空间余量，
                 *    根治 FinishCompress 返回 kCMBlockBufferBadOffsetParameterErr (-12703) 导致 100% 丢帧。 */
                appendFillerNal(bitbuf, self->codec);
            }
        }

        /* Extract hvcC / avcC from format description */
        NSDictionary *atoms = (__bridge NSDictionary *)CMFormatDescriptionGetExtension(
            fd, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
        NSData *cfg = (self->codec == cc("hvc1")) ? atoms[@"hvcC"] : atoms[@"avcC"];
        if (!cfg || cfg.length == 0) {
            logMsg("missing hvcC/avcC in encoded sample buffer!");
            pe.error = kVtMalfunction;
            self->enqueueOrderedEmit(meta->seq, std::move(pe));
            return;
        }

        bool isSync = true;
        CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
        if (atts && CFArrayGetCount(atts) > 0) {
            CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
            CFBooleanRef notSync = (CFBooleanRef)CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync);
            if (notSync && CFBooleanGetValue(notSync)) isSync = false;
        }

        const auto nowTs = std::chrono::steady_clock::now();
        const double encMs = std::chrono::duration<double, std::milli>(nowTs - meta->submitTs).count();
        const uint32_t slot = meta->tileIdx < kMaxTiles ? meta->tileIdx : 0u;
        uint32_t fnum = 0;
        uint32_t fIdr = 0;
        uint64_t outSnap = 0;
        double avgEncSnap = 0.0;
        double avgSzSnap = 0.0;
        double instFps = 0.0;
        bool logPeriodic = false;
        const size_t estOutBytes = useMode5Dpb ? (dataLen + 1028u) : bitbuf.size();
        {
            std::lock_guard<std::mutex> slk(self->statsMu);
            /* 严格使用保序提交序号作为 fnum，杜绝 4-Tile 并发回调导致下游帧号乱序 */
            fnum = uint32_t(meta->seq);
            if (isSync) {
                self->tileFrameFromIdr[slot] = 0u;
                fIdr = 0u;
            } else {
                fIdr = ++self->tileFrameFromIdr[slot];
            }
            self->framesOut++;
            self->bytesOutSum += estOutBytes;
            self->encodeMsSum += encMs;
            outSnap = self->framesOut;
            avgEncSnap = self->encodeMsSum / double(outSnap);
            avgSzSnap = (double(self->bytesOutSum) / double(outSnap)) / 1024.0;
            if ((outSnap % 200) == 0 || (gVerbose && (outSnap % 60) == 0)) {
                double dt = std::chrono::duration<double>(nowTs - self->lastStatTs).count();
                if (dt > 0.01) {
                    instFps = double(outSnap - self->lastStatFrames) / dt;
                }
                self->lastStatTs = nowTs;
                self->lastStatFrames = outSnap;
                logPeriodic = true;
            }
        }

        if (useMode5Dpb) {
            /* 大位移拖动自适应锚点刷新：DroppableP 单帧超 96KB 且距上次锚点 >=30 帧时，
             * 自动标记本条带下一帧刷轻量 TRAIL_R I 帧（避免高复杂桌面频繁触发 100ms+ 软编 I 帧） */
            if (!isSync && dataLen > 98304u && fIdr >= 30u) {
                self->tileForceKey[slot].store(true, std::memory_order_release);
            }
            const uint8_t *cp = static_cast<const uint8_t *>(cfg.bytes);
            {
                /* 维护每条带同一锚点下的无损 P 帧缓存（供静止条带 0.15ms 旁路复用）；
                 * 若编码器产出了 I 帧则立即清空旧缓存，确保 100% 锚点一致。 */
                std::lock_guard<std::mutex> clk(self->cacheMu);
                if (isSync) {
                    self->tileCachedP[slot].rawAu.clear();
                    self->tileCachedP[slot].rawHvcc.clear();
                } else if (meta->anchorGen > 0u && !bitbuf.empty()) {
                    auto &c = self->tileCachedP[slot];
                    c.anchorGen = meta->anchorGen;
                    c.frameGen = meta->frameGen;
                    c.rawAu = bitbuf;
                    c.rawHvcc.assign(cp, cp + cfg.length);
                }
            }
            pe.needDpbRewrite = true;
            pe.tileIdx = slot;
            pe.wantGlobalIdr = meta->wantGlobalIdr;
            pe.outSyncHint = meta->outSyncHint;
            pe.pts = meta->pts;
            pe.dur = meta->dur;
            pe.fnum = fnum;
            pe.fIdr = fIdr;
            pe.rawAu = std::move(bitbuf);
            pe.rawHvcc.assign(cp, cp + cfg.length);
            pe.error = 0;
        } else {
            pe.sbuf = buildSbufAtom(bitbuf.data(), uint32_t(bitbuf.size()),
                                    self->codec,
                                    static_cast<const uint8_t *>(cfg.bytes), uint32_t(cfg.length),
                                    meta->pts, meta->dur, self->width, self->height, isSync,
                                    fnum, fIdr);
            pe.error = pe.sbuf.empty() ? kVtMalfunction : 0;
        }

        if (meta->seq < 12u) {
            const double ptsSec = CMTIME_IS_VALID(meta->pts) ? CMTimeGetSeconds(meta->pts) : -1.0;
            logMsg("cid=%u seq=%llu tile=%u/%u pts=%.3f fpr=[%s] sync=%d gidr=%d enc=%.1fms sz=%uB",
                   self->clientId, (unsigned long long)meta->seq,
                   slot, self->tileCount, ptsSec, meta->fprKeys.c_str(),
                   isSync ? 1 : 0, meta->wantGlobalIdr ? 1 : 0, encMs, uint32_t(estOutBytes));
        } else if (logPeriodic) {
            logMsg("cid=%u pid=%d %s %ux%u mode=%d tiles=%u stats: out=%llu hit=%llu drop=%llu instFPS=%.1f avgEnc=%.2fms avgSz=%.1fKB",
                   self->clientId, self->pid, ccStr(self->codec).c_str(),
                   self->width, self->height, self->tileCfg.mode, self->tileCount,
                   (unsigned long long)outSnap,
                   (unsigned long long)self->framesCacheHit.load(std::memory_order_relaxed),
                   (unsigned long long)self->framesDropped.load(std::memory_order_relaxed),
                   instFps, avgEncSnap, avgSzSnap);
        }
        self->enqueueOrderedEmit(meta->seq, std::move(pe));
    }

    NSString *mapProfileForBackend(NSString *reqProfile) {
        if (codec == cc("avc1")) {
            return reqProfile ?: @"H264_High_AutoLevel";
        }
        /* System VCPHEVC software encoder supports HEVC_Main_AutoLevel & HEVC_Main10_AutoLevel.
         * Map 4:4:4 / 4:2:2 requests onto HEVC_Main / HEVC_Main10 until Phase-2 HW 4:4:4 or x265 backend. */
        if (!reqProfile) return @"HEVC_Main_AutoLevel";
        if ([reqProfile containsString:@"10"]) return @"HEVC_Main10_AutoLevel";
        return @"HEVC_Main_AutoLevel";
    }

    bool isHighPerfScreenTile() const {
        /* 4-tile 高性能屏幕共享（如 3840x544 / 3018x432）：单条带宽 >=2048 且高 <=720 */
        return (codec == cc("hvc1") && width >= 2048u && height > 0u && height <= 720u);
    }

    static bool vpuProfileSupported(uint32_t targetCodec, id profile, id depth, bool allow444Downsample = false) {
        bool profOk = false;
        if (!profile) {
            profOk = true;
        } else if ([profile isKindOfClass:[NSString class]]) {
            NSString *ps = (NSString *)profile;
            if (targetCodec == cc("hvc1")) {
                profOk = ([ps hasPrefix:@"HEVC_Main_"] ||
                          (allow444Downsample && [ps hasPrefix:@"HEVC_Main444_"] &&
                           ![ps containsString:@"10"]));
            } else if (targetCodec == cc("avc1")) {
                profOk = ([ps hasPrefix:@"H264_Baseline"] ||
                          [ps hasPrefix:@"H264_ConstrainedBaseline"] ||
                          [ps hasPrefix:@"H264_Main"] ||
                          [ps hasPrefix:@"H264_High"] ||
                          [ps hasPrefix:@"H264_ConstrainedHigh"]);
            }
        }
        return profOk && (!depth || ([depth isKindOfClass:[NSNumber class]] && [depth intValue] == 8));
    }

    void applyPropertiesToVT(VTCompressionSessionRef session, uint32_t tileIdx) {
        if (!session) return;
        /* Always prefer low-latency real-time encoding for screen sharing / conferencing */
        VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxFrameDelayCount, (__bridge CFTypeRef)@(0));

        NSString *prof = mapProfileForBackend(props[@"ProfileLevel"]);
        VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, (__bridge CFTypeRef)prof);

        if (isHighPerfScreenTile() && tileCfg.mode >= 1) {
            /* 实测 com.apple.videotoolbox.videoencoder.hevc.vcp 不支持 DataRateLimits/MinAllowedFrameQP，
             * 原生支持 Quality / InitialQP / InitialQPI / NumberOfParallelCores。
             * 禁用外部高额 AverageBitRate（避免 QP=12 产 224 KB/tile），
             * 改用 Quality + InitialQP=28 + 精准核数分配。 */
            const float defaultQ = (tileCfg.mode == 1) ? 0.38f : ((tileCfg.mode == 5) ? 0.32f : 0.48f);
            const float q = (tileCfg.quality > 0.0f) ? tileCfg.quality : defaultQ;
            const int32_t defaultCores = (tileCfg.mode == 4) ? 12 : ((tileCfg.mode == 5) ? 3 : 4);
            const int32_t cores = (tileCfg.coresPerTile > 0) ? tileCfg.coresPerTile : defaultCores;
            VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(60));
            if (tileCfg.mode == 1) {
                /* Mode 1: 4-Tile 并行 All-Intra，零跨条带 DPB 依赖 */
                VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowTemporalCompression, kCFBooleanFalse);
                VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(1));
            } else if (tileCfg.mode == 5) {
                /* Mode 5: 4-Tile 并行 DroppablePFramesOnly + EncoderUsage=2 + FigThreadPriority=22
                 * + 无损共享 DPB 重写（每条带 1 槽锚点，共 5 槽适配 AppleAVD）
                 * MaxKeyFrameInterval 设为 300，由各自 tileQueue 在 <=360 全局帧内精确管控锚点刷新，
                 * 确保静止条带无损 P 帧缓存与解码器 DPB 锚点 100% 同步。 */
                VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowTemporalCompression, kCFBooleanTrue);
                VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(300));
                VTSessionSetProperty(session, CFSTR("DroppablePFramesOnly"), kCFBooleanTrue);
                VTSessionSetProperty(session, CFSTR("EncoderUsage"), (__bridge CFTypeRef)@(2));
                VTSessionSetProperty(session, CFSTR("FigThreadPriority"), (__bridge CFTypeRef)@(22));
            } else {
                /* Mode 2/3/4: IPPP（不设短 MaxKeyFrameIntervalDuration 避免提前强制 IDR） */
                VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowTemporalCompression, kCFBooleanTrue);
                VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(300));
                if (tileCfg.mode == 3) {
                    VTSessionSetProperty(session, CFSTR("RequiredHEVCSequenceParameterSetID"), (__bridge CFTypeRef)@(tileIdx));
                    VTSessionSetProperty(session, CFSTR("RequiredHEVCPictureParameterSetID"), (__bridge CFTypeRef)@(tileIdx));
                }
            }
            const int32_t initQp = (tileCfg.mode == 5) ? 34 : 28;
            VTSessionSetProperty(session, CFSTR("NumberOfParallelCores"), (__bridge CFTypeRef)@(cores));
            VTSessionSetProperty(session, CFSTR("InitialQP"), (__bridge CFTypeRef)@(initQp));
            VTSessionSetProperty(session, CFSTR("InitialQPI"), (__bridge CFTypeRef)@(initQp));
            VTSessionSetProperty(session, kVTCompressionPropertyKey_Quality, (__bridge CFTypeRef)@(q));
        } else if (isHighPerfScreenTile()) {
            /* Mode 0: 单会话对照基线 */
            if (tileCfg.quality > 0.0f) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_Quality, (__bridge CFTypeRef)@(tileCfg.quality));
                VTSessionSetProperty(session, CFSTR("InitialQP"), (__bridge CFTypeRef)@(28));
                VTSessionSetProperty(session, CFSTR("InitialQPI"), (__bridge CFTypeRef)@(28));
            } else {
                uint64_t brVal = [props[@"AverageBitRate"] unsignedLongLongValue];
                if (brVal == 0 || brVal > 6000000ULL) brVal = 6000000ULL;
                VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(brVal));
            }
            VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(30));
            if (NSNumber *kf = props[@"MaxKeyFrameInterval"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)kf);
            }
            if (NSNumber *kfd = props[@"MaxKeyFrameIntervalDuration"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFTypeRef)kfd);
            }
        } else {
            if (NSNumber *br = props[@"AverageBitRate"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)br);
            }
            if (NSNumber *cbr = props[@"ConstantBitRate"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_ConstantBitRate, (__bridge CFTypeRef)cbr);
            }
            if (NSNumber *fps = props[@"ExpectedFrameRate"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)fps);
            }
            if (NSNumber *q = props[@"Quality"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_Quality, (__bridge CFTypeRef)q);
            }
            if (NSArray *drl = props[@"DataRateLimits"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFTypeRef)drl);
            }
            if (NSNumber *kf = props[@"MaxKeyFrameInterval"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)kf);
            }
            if (NSNumber *kfd = props[@"MaxKeyFrameIntervalDuration"]) {
                VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, (__bridge CFTypeRef)kfd);
            }
        }

        if (NSString *cp = props[@"ColorPrimaries"]) {
            VTSessionSetProperty(session, kVTCompressionPropertyKey_ColorPrimaries, (__bridge CFTypeRef)cp);
        }
        if (NSString *tf = props[@"TransferFunction"]) {
            VTSessionSetProperty(session, kVTCompressionPropertyKey_TransferFunction, (__bridge CFTypeRef)tf);
        }
        if (NSString *ym = props[@"YCbCrMatrix"]) {
            VTSessionSetProperty(session, kVTCompressionPropertyKey_YCbCrMatrix, (__bridge CFTypeRef)ym);
        }
    }

    /* 逐字节比对 BiPlanar 420 Y+UV 与上次条带像素；若完全一致返回 true（0 拷贝），否则更新缓冲并返回 false */
    static bool compareAndUpdateTileYuv(CVPixelBufferRef pb, std::vector<uint8_t> &buf) {
        if (!pb || CVPixelBufferGetPlaneCount(pb) < 2u) return false;
        if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return false;
        const uint8_t *yBase  = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const uint8_t *uvBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        const size_t yW = CVPixelBufferGetWidthOfPlane(pb, 0);
        const size_t yH = CVPixelBufferGetHeightOfPlane(pb, 0);
        const size_t yStr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        const size_t uvW = CVPixelBufferGetWidthOfPlane(pb, 1) * 2u; /* interleaved CbCr = 2 B/px */
        const size_t uvH = CVPixelBufferGetHeightOfPlane(pb, 1);
        const size_t uvStr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        if (!yBase || !uvBase || yStr < yW || uvStr < uvW) {
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            return false;
        }
        const size_t yBytes = yH * yW;
        const size_t total = yBytes + uvH * uvW;
        const bool initialized = buf.size() == total;
        if (!initialized) buf.resize(total);
        auto refreshPlane = [initialized](uint8_t *cached, const uint8_t *src, size_t stride,
                                          size_t rowBytes, size_t rows) {
            bool unchanged = initialized;
            for (size_t row = 0; row < rows; ++row) {
                if (!initialized || memcmp(cached, src, rowBytes)) {
                    memcpy(cached, src, rowBytes);
                    unchanged = false;
                }
                cached += rowBytes;
                src += stride;
            }
            return unchanged;
        };
        const bool sameY = refreshPlane(buf.data(), yBase, yStr, yW, yH);
        const bool sameUV = refreshPlane(buf.data() + yBytes, uvBase, uvStr, uvW, uvH);
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        return sameY && sameUV;
    }

    /* 在 encodeQueue 串行调用：同一整帧内 4 条带（PTS 差 < 10ms）严格顺延槽位防碰撞，
     * 跨帧回落 8x8 Y 平面指纹把条带稳定路由到其专属子会话 */
    uint32_t pickTileSlot(CVPixelBufferRef pb, CMTime pts) {
        if (tileCount <= 1u) return 0u;
        const auto fp = computeYFingerprint(pb);
        const double ptsSec = CMTIME_IS_VALID(pts) ? CMTimeGetSeconds(pts) : -1.0;
        if (ptsSec >= 0.0 && lastTilePtsSec >= 0.0) {
            const double dt = ptsSec - lastTilePtsSec;
            if (dt >= 0.0 && dt < 0.010) {
                const uint32_t nextSlot = (lastTileSlot + 1u) % tileCount;
                tileFp[nextSlot] = fp;
                tileFpValid[nextSlot] = true;
                lastTilePtsSec = ptsSec;
                lastTileSlot = nextSlot;
                tileRrNext = (nextSlot + 1u) % tileCount;
                return nextSlot;
            }
        }
        for (uint32_t i = 0; i < tileCount; ++i) {
            if (!tileFpValid[i]) {
                tileFp[i] = fp;
                tileFpValid[i] = true;
                lastTilePtsSec = ptsSec;
                lastTileSlot = i;
                tileRrNext = (i + 1u) % tileCount;
                return i;
            }
        }
        uint32_t bestSlot = tileRrNext % tileCount;
        uint32_t bestSad = UINT32_MAX;
        for (uint32_t off = 0; off < tileCount; ++off) {
            /* 优先检查预期轮询槽，距离相同时保持天然轮询顺序 */
            const uint32_t i = (tileRrNext + off) % tileCount;
            uint32_t sad = 0;
            for (size_t k = 0; k < 64; ++k) {
                int d = int(fp[k]) - int(tileFp[i][k]);
                sad += uint32_t(d < 0 ? -d : d);
            }
            if (sad < bestSad) {
                bestSad = sad;
                bestSlot = i;
            }
        }
        /* 若整屏突变导致与所有槽的平均亮度差均 > 40（sad > 2560），回退轮询避免多条带粘连到同槽 */
        if (bestSad > 2560u) {
            bestSlot = tileRrNext % tileCount;
        }
        tileFp[bestSlot] = fp;
        lastTilePtsSec = ptsSec;
        lastTileSlot = bestSlot;
        tileRrNext = (bestSlot + 1u) % tileCount;
        return bestSlot;
    }

    int32_t ensureBackendSessionLocked(OSType wantSrcFmt = 0) {
        if (tileVts[0] || useVpuHw) return 0;
        if (!configured || !width || !height) return kVtInvalidSession;

        tileCfg = readTileModePref();

        /* Mode 6 (4-Tile VPU33 HW IPPP + shared DPB) / General 1-Slot VPU33 HW HEVC & AVC / Mode 7 (All-Intra) */
        const bool isTileHw = (tileCfg.mode == 6 && isHighPerfScreenTile());
        const bool isGenHw  = (tileCfg.mode != 0 && (codec == cc("hvc1") || codec == cc("avc1")));
        if (isTileHw || isGenHw) {
            const bool hwSizeOk = x1e_video::isVpu33HwSizeOk(width, height);
            const bool hwProfOk = hwSizeOk && vpuProfileSupported(
                codec, props[@"ProfileLevel"], props[@"OutputBitDepth"], isTileHw);
            bool allOk = hwProfOk;
            const uint32_t wantSlots = isTileHw ? kMaxTiles : 1u;
            if (allOk) {
                X1EVtVpuOpenReq req{};
                req.width   = width;
                req.height  = height;
                req.is_hevc = (codec == cc("hvc1")) ? 1u : 0u;
                if (isTileHw) {
                    req.fps        = 60u;
                    req.bitrate    = 6000000u;
                    req.qp_init    = 28u;
                    req.qp_min     = 18u;
                    req.qp_max     = 42u;
                    req.gop_frames = 120u;
                } else {
                    const uint32_t reqFps = [props[@"ExpectedFrameRate"] unsignedIntValue];
                    req.fps = (reqFps >= 1u && reqFps <= 120u) ? reqFps : 30u;

                    uint64_t reqBr = [props[@"AverageBitRate"] unsignedLongLongValue];
                    if (reqBr == 0u) reqBr = [props[@"ConstantBitRate"] unsignedLongLongValue];
                    if (reqBr == 0u) {
                        const uint64_t px = uint64_t(width) * uint64_t(height);
                        reqBr = (px >= 3840ULL * 2000ULL) ? 24000000ULL :
                                ((px >= 1920ULL * 1000ULL) ? 10000000ULL : 6000000ULL);
                    }
                    if (reqBr < 512000ULL) reqBr = 512000ULL;
                    if (reqBr > 80000000ULL) reqBr = 80000000ULL;
                    req.bitrate = uint32_t(reqBr);

                    const bool noTemp = (props[@"AllowTemporalCompression"] &&
                                         ![props[@"AllowTemporalCompression"] boolValue]);
                    const uint32_t reqGop = [props[@"MaxKeyFrameInterval"] unsignedIntValue];
                    if (tileCfg.mode == 7 || noTemp) req.gop_frames = 1u;
                    else if (reqGop >= 1u && reqGop <= 600u) req.gop_frames = reqGop;
                    else req.gop_frames = 60u;

                    req.qp_init = (tileCfg.mode == 7) ? 30u : 26u;
                    req.qp_min  = (tileCfg.mode == 7) ? 22u : 16u;
                    req.qp_max  = 44u;
                }
                for (uint32_t i = 0; i < wantSlots; ++i) {
                    uint32_t sId = UINT32_MAX;
                    if (!gBridge.vpuOpen(req, sId)) {
                        allOk = false;
                        break;
                    }
                    vpuSlots[i] = sId;
                }
                if (allOk) {
                    useVpuHw = true;
                    props[@"UsingHardwareAcceleratedVideoEncoder"] = @YES;
                    tileCount = wantSlots;
                    backendSrcFmt = wantSrcFmt ? wantSrcFmt :
                        ((codec == cc("hvc1") && isTileHw)
                            ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
                    logMsg("created VPU33 HW %s session cid=%u pid=%d %ux%u mode=%d slots=%u br=%u fps=%u gop=%u",
                           ccStr(codec).c_str(), clientId, pid, width, height,
                           tileCfg.mode, tileCount, req.bitrate, req.fps, req.gop_frames);
                    return 0;
                }
                for (uint32_t i = 0; i < wantSlots; ++i) {
                    if (vpuSlots[i] != UINT32_MAX) {
                        gBridge.vpuClose(vpuSlots[i]);
                        vpuSlots[i] = UINT32_MAX;
                    }
                }
            }
            if (tileCfg.mode == 7) {
                if (!hwSizeOk) return kVtParameter;
                if (!hwProfOk) return kVtUnsupported;
                logMsg("VPU33 HW open failed for mode=7");
                return kVtMalfunction;
            }
            if (!hwSizeOk && x1e_video::exceedsVpu33MaxSize(width, height)) {
                logMsg("VPU33 HW reject oversize (cid=%u %s %ux%u)",
                       clientId, ccStr(codec).c_str(), width, height);
                return kVtParameter;
            }
            if (isTileHw) {
                logMsg("VPU33 HW unavailable/busy for mode=6 (cid=%u %ux%u), falling back to Mode 5 SW 4-tile",
                       clientId, width, height);
                tileCfg.mode = 5;
            } else {
                logMsg("VPU33 HW fallback to SW (cid=%u %s %ux%u sizeOk=%d profOk=%d)",
                       clientId, ccStr(codec).c_str(), width, height, hwSizeOk ? 1 : 0, hwProfOk ? 1 : 0);
            }
        }
        props[@"UsingHardwareAcceleratedVideoEncoder"] = @NO;

        const bool multiTileMode = (tileCfg.mode >= 1 && tileCfg.mode <= 3) ||
                                   tileCfg.mode == 5 || tileCfg.mode == 6;
        tileCount = (isHighPerfScreenTile() && multiTileMode) ? kMaxTiles : 1u;

        /* 匹配输入像素范围（444f/420f -> 420f Full Range，420v/BGRA -> 420v Video Range），
         * 避免 VideoToolbox 内部额外触发 PixelTransferSession Full<->Video 拷贝与灰阶偏移。 */
        if (wantSrcFmt == 0) {
            NSString *reqProf = props[@"ProfileLevel"];
            wantSrcFmt = (reqProf && [reqProf containsString:@"444"])
                ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        }

        /* Explicitly pin non-paravirtualized backend encoder ID to prevent recursion! */
        NSDictionary *encSpec = @{
            (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID :
                (codec == cc("hvc1")) ? @(kSwHevcId) : @(kSwAvcId),
            (__bridge NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder : @NO,
        };
        NSDictionary *srcAttrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(wantSrcFmt),
            (__bridge NSString *)kCVPixelBufferWidthKey : @(width),
            (__bridge NSString *)kCVPixelBufferHeightKey : @(height),
        };

        for (uint32_t i = 0; i < tileCount; ++i) {
            OSStatus st = VTCompressionSessionCreate(
                kCFAllocatorDefault,
                int32_t(width), int32_t(height),
                codec == cc("hvc1") ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                (__bridge CFDictionaryRef)encSpec,
                (__bridge CFDictionaryRef)srcAttrs,
                kCFAllocatorDefault,
                vtOutputCallback,
                nullptr,
                &tileVts[i]);
            if (st != noErr || !tileVts[i]) {
                logMsg("VTCompressionSessionCreate(%s %ux%u slot=%u/%u) failed: %d",
                       ccStr(codec).c_str(), width, height, i, tileCount, int(st));
                for (uint32_t j = 0; j < i; ++j) {
                    if (tileVts[j]) {
                        VTCompressionSessionInvalidate(tileVts[j]);
                        CFRelease(tileVts[j]);
                        tileVts[j] = nullptr;
                    }
                }
                tileCount = 1u;
                return kVtAllocation;
            }
            applyPropertiesToVT(tileVts[i], i);
            st = VTCompressionSessionPrepareToEncodeFrames(tileVts[i]);
            if (st != noErr) {
                logMsg("VTCompressionSessionPrepareToEncodeFrames slot=%u failed: %d", i, int(st));
            }
        }
        backendSrcFmt = wantSrcFmt;
        const float logQ = (tileCfg.quality > 0.0f)
            ? tileCfg.quality
            : ((tileCfg.mode == 1) ? 0.38f : ((tileCfg.mode == 5) ? 0.32f : 0.48f));
        const int32_t logCores = (tileCfg.coresPerTile > 0)
            ? tileCfg.coresPerTile
            : ((tileCfg.mode == 4) ? 12 : ((tileCfg.mode == 5) ? 3 : 5));
        logMsg("created backend %s session cid=%u pid=%d %ux%u srcFmt='%s' reqProf=%s tileMode=%d tiles=%u q=%.2f cores=%d pace=%dms",
               ccStr(codec).c_str(), clientId, pid, width, height,
               ccStr(wantSrcFmt).c_str(),
               [props[@"ProfileLevel"] UTF8String] ?: "?",
               tileCfg.mode, tileCount, logQ, logCores, tileCfg.pacingMs);
        return 0;
    }

    /* 必须在串行 encodeQueue 上调用：把每个 tileVt 派发回其所属串行 tileQueue 销毁，100% 杜绝 UAF。 */
    void destroyBackendOnEncodeQueue() {
        VTCompressionSessionRef localVts[kMaxTiles] = {};
        uint32_t localVpu[kMaxTiles] = { UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
        bool wasHw = false;
        uint32_t count = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            invalidated = true;
            count = tileCount;
            wasHw = useVpuHw;
            useVpuHw = false;
            props[@"UsingHardwareAcceleratedVideoEncoder"] = @NO;
            for (uint32_t i = 0; i < kMaxTiles; ++i) {
                localVts[i] = tileVts[i];
                tileVts[i] = nullptr;
                localVpu[i] = vpuSlots[i];
                vpuSlots[i] = UINT32_MAX;
            }
        }
        bool hadAny = false;
        dispatch_group_t grp = dispatch_group_create();
        for (uint32_t i = 0; i < kMaxTiles; ++i) {
            VTCompressionSessionRef v = localVts[i];
            uint32_t vs = localVpu[i];
            if (!v && vs == UINT32_MAX) continue;
            hadAny = true;
            dispatch_group_async(grp, tileQueues[i], ^{
                if (v) {
                    VTCompressionSessionInvalidate(v);
                    CFRelease(v);
                }
                if (vs != UINT32_MAX) {
                    gBridge.vpuClose(vs);
                }
            });
        }
        (void)wasHw;
        if (hadAny) {
            dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
            gBridge.dropViews(clientId);
            uint64_t outSnap = 0;
            double avgEnc = 0.0;
            double avgSz = 0.0;
            {
                std::lock_guard<std::mutex> slk(statsMu);
                outSnap = framesOut;
                if (outSnap > 0) {
                    avgEnc = encodeMsSum / double(outSnap);
                    avgSz = (double(bytesOutSum) / double(outSnap)) / 1024.0;
                }
            }
            if (outSnap > 0) {
                uint32_t dpbFailSnap = 0;
                {
                    std::lock_guard<std::mutex> elk(emitMu);
                    dpbFailSnap = dpbRewriteFailCount;
                }
                logMsg("closed cid=%u pid=%d %s %ux%u mode=%d tiles=%u: in=%llu out=%llu hit=%llu drop=%llu queued=%u dpbFail=%u avgEnc=%.2fms avgSz=%.1fKB",
                       clientId, pid, ccStr(codec).c_str(), width, height,
                       tileCfg.mode, count,
                       (unsigned long long)framesIn.load(std::memory_order_relaxed),
                       (unsigned long long)outSnap,
                       (unsigned long long)framesCacheHit.load(std::memory_order_relaxed),
                       (unsigned long long)framesDropped.load(std::memory_order_relaxed),
                       mostPending.load(), dpbFailSnap, avgEnc, avgSz);
            }
        }
    }

    void stopSession(bool onEncodeQueue = false) {
        invalidatedAtomic.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(emitMu);
            emitStop = true;
            reorderMap.clear();
            emitQueue.clear();
            emitWindow.request = 0;
        }
        emitCv.notify_all();
        if (onEncodeQueue) {
            destroyBackendOnEncodeQueue();
        } else {
            auto self = shared_from_this();
            dispatch_async(encodeQueue, ^{
                self->destroyBackendOnEncodeQueue();
            });
        }
    }

    void handleMessage(const WireHeader &h, const uint8_t *msg, uint32_t len,
                       const uint32_t *surfIds, uint32_t surfCount) {
        switch (h.type) {
        case cc("esta"): {
            WireParam vdi;
            if (!findParam(msg, len, cc(",vdi"), vdi) || vdi.type != cc("=wxh") || vdi.size < 8) {
                sendReply(h.type, h.request, kVtParameter);
                return;
            }
            uint32_t w = be32(vdi.value);
            uint32_t ht = be32(vdi.value + 4);
            if (w < 16 || ht < 16 || w > 8192 || ht > 8192) {
                sendReply(h.type, h.request, kVtParameter);
                return;
            }
            const TileModeConfig cfgNow = readTileModePref();
            if (x1e_video::shouldFastFailOversize(cfgNow.mode, codec, w, ht)) {
                logMsg("esta reject oversize cid=%u pid=%d %s %ux%u (VPU33 max %ux%u)",
                       clientId, pid, ccStr(codec).c_str(), w, ht,
                       x1e_video::kVpu33MaxWidth, x1e_video::kVpu33MaxHeight);
                sendReply(h.type, h.request, kVtParameter);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(mu);
                width = w;
                height = ht;
                configured = true;
            }
            /* Advertise supported pixel formats in Epba (420v, 420f, 444f, 444v, BGRA) */
            NSDictionary *pba = @{
                @"PixelFormatType" : @[
                    @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                    @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
                    @(kCVPixelFormatType_444YpCbCr8BiPlanarFullRange),
                    @(kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange),
                    @(kCVPixelFormatType_32BGRA),
                ],
                @"Width" : @(w),
                @"Height" : @(ht),
                @"IOSurfaceProperties" : @{},
            };
            WireBuilder epba(cc("Epba"), 0, uuid, 0);
            epba.plist(cc(",pba"), pba);
            gBridge.sendToGuest(clientId, epba.buf.data(), uint32_t(epba.buf.size()));
            sendReply(h.type, h.request, 0);
            logMsg("esta cid=%u pid=%d %s %ux%u", clientId, pid, ccStr(codec).c_str(), w, ht);
            return;
        }

        case cc("epfr"): {
            auto self = shared_from_this();
            uint64_t req = h.request;
            dispatch_async(encodeQueue, ^{
                std::lock_guard<std::mutex> lk(self->mu);
                int32_t rc = self->ensureBackendSessionLocked();
                self->sendReply(cc("epfr"), req, rc);
            });
            return;
        }

        case cc("efrm"): {
            WireParam pFrm, pUui, pPts, pDur, pFpr;
            if (!findParam(msg, len, cc(",frm"), pFrm) || pFrm.size < 8 ||
                !findParam(msg, len, cc(",uui"), pUui) || pUui.size < 16 ||
                !findParam(msg, len, cc(",pts"), pPts) || pPts.size < 24 ||
                !findParam(msg, len, cc(",dur"), pDur) || pDur.size < 24 ||
                surfCount < 1 || surfIds[0] == 0) {
                sendReply(cc("efrm"), h.request, kVtParameter, true, 0);
                return;
            }
            auto meta = std::make_shared<FrameMeta>();
            meta->token = int64_t(be64(pFrm.value));
            memcpy(meta->pixelUuid, pUui.value, 16);
            meta->pts = CMTimeMake(int64_t(be64(pPts.value)), int32_t(be32(pPts.value + 8)));
            meta->pts.flags = CMTimeFlags(be32(pPts.value + 12));
            meta->pts.epoch = int64_t(be64(pPts.value + 16));
            meta->dur = CMTimeMake(int64_t(be64(pDur.value)), int32_t(be32(pDur.value + 8)));
            meta->dur.flags = CMTimeFlags(be32(pDur.value + 12));
            meta->dur.epoch = int64_t(be64(pDur.value + 16));

            NSDictionary *frameProps = nil;
            if (findParam(msg, len, cc(",fpr"), pFpr) && pFpr.type == cc("=pls")) {
                id obj = nsObjectFromBplist(pFpr.value, pFpr.size);
                if ([obj isKindOfClass:[NSDictionary class]]) {
                    frameProps = (NSDictionary *)obj;
                }
            }

            const uint32_t sid = surfIds[0];
            const uint64_t req = h.request;
            auto self = shared_from_this();

            /* 实时背压：4-Tile 模式允许 12 帧并行深度，单会话保持 6 帧，防止无界堆积。
             * An export sends as fast as it can and needs every one of its frames back, so those wait in line. */
            const bool realtimeTiles = isHighPerfScreenTile();
            const bool mayDrop = realtimeTiles || liveClient;
            const uint32_t maxPending = realtimeTiles ? kMaxPendingTile : kMaxPendingSingle;
            const uint32_t queued = pendingEncodes.fetch_add(1u, std::memory_order_acq_rel);
            if (queued >= mostPending) mostPending = queued + 1u;
            if (mayDrop && queued >= maxPending) {
                pendingEncodes.fetch_sub(1u, std::memory_order_acq_rel);
                framesDropped.fetch_add(1u, std::memory_order_relaxed);
                sendReply(cc("efrm"), req, kVTVideoEncoderNotAvailableNowErr, true, 0);
                return;
            }

            /* 串行读取像素并路由，再并行派发到对应 tileQueue 编码 */
            dispatch_async(encodeQueue, ^{
                auto pendingToken = std::shared_ptr<void>(
                    nullptr, [self](void *) {
                        self->pendingEncodes.fetch_sub(1u, std::memory_order_acq_rel);
                    });

                if (self->isInvalidated()) {
                    self->sendReply(cc("efrm"), req, kVtInvalidSession, true, 0);
                    return;
                }
                uint32_t srcFmt = 0;
                CVPixelBufferRef pb = gBridge.readSurfaceAsCVPixelBuffer(
                    self->clientId, sid, self->width, self->height, &srcFmt);
                if (!pb) {
                    self->sendReply(cc("efrm"), req, kVtParameter, true, 0);
                    return;
                }
                const OSType pbFmt = CVPixelBufferGetPixelFormatType(pb);
                uint32_t slot = 0;
                VTCompressionSessionRef curVt = nullptr;
                {
                    std::lock_guard<std::mutex> lk(self->mu);
                    if (self->invalidated || self->isInvalidated()) {
                        CVPixelBufferRelease(pb);
                        self->sendReply(cc("efrm"), req, kVtInvalidSession, true, 0);
                        return;
                    }
                    int32_t rc = self->ensureBackendSessionLocked(pbFmt);
                    if (rc != 0) {
                        CVPixelBufferRelease(pb);
                        self->sendReply(cc("efrm"), req, rc, true, 0);
                        return;
                    }
                }
                uint64_t seq = 0;
                int32_t admissionError = 0;
                {
                    std::unique_lock<std::mutex> lock(self->emitMu);
                    if (!mayDrop) /* until the client has taken some of its output */
                        self->emitCv.wait_for(lock, std::chrono::seconds(60),
                                              [&] { return self->emitStop || !self->emitWindow.full(); });
                    if (self->emitStop)
                        admissionError = kVtInvalidSession;
                    else if (!self->emitWindow.reserve(seq))
                        admissionError = kVTVideoEncoderNotAvailableNowErr;
                }
                if (admissionError) {
                    CVPixelBufferRelease(pb);
                    self->framesDropped.fetch_add(1u, std::memory_order_relaxed);
                    self->sendReply(cc("efrm"), req, admissionError, true, 0);
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(self->mu);
                    slot = self->pickTileSlot(pb, meta->pts);
                    curVt = self->tileVts[slot];
                }

                const uint64_t curIn = self->framesIn.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (curIn == 1u) {
                    logMsg("first efrm cid=%u pid=%d %s %ux%u srcFmt='%s' pbFmt='%s' sid=%u tiles=%u",
                           self->clientId, self->pid, ccStr(self->codec).c_str(),
                           self->width, self->height, ccStr(srcFmt).c_str(), ccStr(pbFmt).c_str(),
                           sid, self->tileCount);
                }

                /* Reply to efrm immediately once surface pixels are snapshotted */
                if (!self->sendReply(cc("efrm"), req, 0, true, 1)) {
                    CVPixelBufferRelease(pb);
                    self->stopSession();
                    return;
                }
                meta->seq = seq;
                meta->tileIdx = slot;
                if (seq < 8u && frameProps && frameProps.count > 0) {
                    NSArray *wantKeys = @[@"UserFrameType", @"PicParameterSetId", @"POCLsb", @"SliceQP", @"ReferenceL0", @"ForceKeyFrame"];
                    std::string ks;
                    for (NSString *wk in wantKeys) {
                        id val = frameProps[wk];
                        if (!val) continue;
                        if (!ks.empty()) ks += " ";
                        NSString *desc = [[val description] stringByReplacingOccurrencesOfString:@"\n" withString:@""];
                        if (desc.length > 36) desc = [desc substringToIndex:36];
                        ks += [wk UTF8String];
                        ks += "=";
                        ks += [desc UTF8String] ?: "?";
                    }
                    meta->fprKeys = std::move(ks);
                }

                const bool isMode5 = ((self->tileCfg.mode == 5 || self->tileCfg.mode == 6) &&
                                      self->tileCount > 1u && self->codec == cc("hvc1"));
                const bool isVpuHw = self->useVpuHw;
                const uint32_t vpuSlotId = isVpuHw ? self->vpuSlots[slot] : UINT32_MAX;
                bool reqIdr = false;
                bool reqIntra = false;
                NSMutableDictionary *vtFpr = nil;
                if (isMode5) {
                    if (frameProps) {
                        if ([frameProps[@"ForceKeyFrame"] boolValue]) reqIdr = true;
                        if (NSNumber *uft = frameProps[@"UserFrameType"]) {
                            int uftVal = uft.intValue;
                            if (uftVal == 3) reqIdr = true;
                            else if (uftVal == 0) reqIntra = true;
                        }
                    }
                } else if (self->tileCfg.mode == 4 && frameProps && frameProps.count > 0) {
                    /* Mode 4: 透传 VCPRealtimeEncoder 外部 DPB/RPS/POCLsb/UserFrameType 属性，仅剔除外部高额 AverageBitRate */
                    vtFpr = [frameProps mutableCopy];
                    [vtFpr removeObjectForKey:@"AverageBitRate"];
                } else if (frameProps) {
                    bool wantKey = [frameProps[@"ForceKeyFrame"] boolValue];
                    if (!wantKey) {
                        if (NSNumber *uft = frameProps[@"UserFrameType"]) {
                            /* Apple VCPRealtimeEncoder 实测帧类型：3=IDR, 0=Intra, 1=P-frame */
                            int uftVal = uft.intValue;
                            if (uftVal == 0 || uftVal == 3) wantKey = true;
                        }
                    }
                    if (wantKey) {
                        vtFpr = [@{(__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES} mutableCopy];
                    }
                }

                dispatch_queue_t targetQ = self->tileQueues[slot];
                /* pb 与 pendingToken 所有权完整转移至 targetQ block；Mode 5 YUV 缓存比对在 4 路 tileQueues 并行执行！ */
                dispatch_block_t encode = ^{
                    (void)pendingToken;
                    if (self->isInvalidated()) {
                        CVPixelBufferRelease(pb);
                        return;
                    }
                    NSMutableDictionary *useFpr = vtFpr;
                    if (isMode5) {
                        const bool wantGlobalIdr = (seq == 0u);
                        const bool needFirstAnchor = (self->tileAnchorGen[slot] == 0u);
                        const bool needPocRefresh = (!needFirstAnchor && seq > self->tileAnchorSeq[slot] &&
                                                     (seq - self->tileAnchorSeq[slot]) >= 360u);
                        const auto nowKeyTs = std::chrono::steady_clock::now();
                        const double sinceLastKeyMs = needFirstAnchor
                            ? 1e9
                            : std::chrono::duration<double, std::milli>(nowKeyTs - self->tileLastKeyTs[slot]).count();
                        /* reqIdr 与 reqIntra 始终 100% 响应，且外层 isSync 严格跟随码流真实 IDR (outIsSync)，
                         * 彻底杜绝伪造 Sync 或拒绝 Intra 导致 M1 Max VCPDec 跳号丢帧 (dropped=0)！ */
                        const bool adaptiveKey = self->tileForceKey[slot].exchange(false, std::memory_order_acq_rel);
                        const bool wantKey = wantGlobalIdr || needFirstAnchor || needPocRefresh ||
                                             reqIdr || reqIntra ||
                                             ((sinceLastKeyMs >= 450.0) && adaptiveKey);
                        const bool sameAsLast = compareAndUpdateTileYuv(pb, self->tileLastYuv[slot]);
                        meta->wantGlobalIdr = wantGlobalIdr;
                        meta->outSyncHint = false;

                        if (wantKey) {
                            self->tileLastKeyTs[slot] = nowKeyTs;
                            self->tileAnchorGen[slot]++;
                            self->tileAnchorSeq[slot] = seq;
                            self->tileFrameGen[slot]++;
                            {
                                std::lock_guard<std::mutex> clk(self->cacheMu);
                                self->tileCachedP[slot].rawAu.clear();
                                self->tileCachedP[slot].rawHvcc.clear();
                            }
                            meta->anchorGen = self->tileAnchorGen[slot];
                            meta->frameGen = self->tileFrameGen[slot];
                            useFpr = [@{(__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES} mutableCopy];
                        } else {
                            if (sameAsLast) {
                                std::vector<uint8_t> hitAu, hitHvcc;
                                {
                                    std::lock_guard<std::mutex> clk(self->cacheMu);
                                    const auto &c = self->tileCachedP[slot];
                                    if (c.anchorGen == self->tileAnchorGen[slot] &&
                                        c.frameGen == self->tileFrameGen[slot] &&
                                        !c.rawAu.empty() && !c.rawHvcc.empty()) {
                                        hitAu = c.rawAu;
                                        hitHvcc = c.rawHvcc;
                                    }
                                }
                                if (!hitAu.empty()) {
                                    const auto nowTs = std::chrono::steady_clock::now();
                                    uint32_t fIdr = 0;
                                    uint64_t outSnap = 0;
                                    double avgEncSnap = 0.0, avgSzSnap = 0.0, instFps = 0.0;
                                    bool logPeriodic = false;
                                    {
                                        std::lock_guard<std::mutex> slk(self->statsMu);
                                        fIdr = ++self->tileFrameFromIdr[slot];
                                        self->framesOut++;
                                        self->bytesOutSum += (hitAu.size() + 1028u);
                                        self->encodeMsSum += 0.15;
                                        outSnap = self->framesOut;
                                        avgEncSnap = self->encodeMsSum / double(outSnap);
                                        avgSzSnap = (double(self->bytesOutSum) / double(outSnap)) / 1024.0;
                                        if ((outSnap % 200) == 0 || (gVerbose && (outSnap % 60) == 0)) {
                                            double dt = std::chrono::duration<double>(nowTs - self->lastStatTs).count();
                                            if (dt > 0.01) instFps = double(outSnap - self->lastStatFrames) / dt;
                                            self->lastStatTs = nowTs;
                                            self->lastStatFrames = outSnap;
                                            logPeriodic = true;
                                        }
                                    }
                                    self->framesCacheHit.fetch_add(1u, std::memory_order_relaxed);
                                    PendingEmit pe;
                                    pe.token = meta->token;
                                    memcpy(pe.pixelUuid, meta->pixelUuid, 16);
                                    pe.needDpbRewrite = true;
                                    pe.tileIdx = slot;
                                    pe.wantGlobalIdr = false;
                                    pe.outSyncHint = false;
                                    pe.pts = meta->pts;
                                    pe.dur = meta->dur;
                                    pe.fnum = uint32_t(seq);
                                    pe.fIdr = fIdr;
                                    pe.rawAu = std::move(hitAu);
                                    pe.rawHvcc = std::move(hitHvcc);
                                    pe.error = 0;
                                    CVPixelBufferRelease(pb);
                                    if (logPeriodic) {
                                        logMsg("cid=%u pid=%d %s %ux%u mode=%d tiles=%u stats: out=%llu hit=%llu drop=%llu instFPS=%.1f avgEnc=%.2fms avgSz=%.1fKB",
                                               self->clientId, self->pid, ccStr(self->codec).c_str(),
                                               self->width, self->height, self->tileCfg.mode, self->tileCount,
                                               (unsigned long long)outSnap,
                                               (unsigned long long)self->framesCacheHit.load(std::memory_order_relaxed),
                                               (unsigned long long)self->framesDropped.load(std::memory_order_relaxed),
                                               instFps, avgEncSnap, avgSzSnap);
                                    }
                                    self->enqueueOrderedEmit(seq, std::move(pe));
                                    return;
                                }
                            } else {
                                self->tileFrameGen[slot]++;
                            }
                            meta->anchorGen = self->tileAnchorGen[slot];
                            meta->frameGen = self->tileFrameGen[slot];
                        }
                    }
                    if (isVpuHw) {
                        const uint64_t ptsNs = CMTIME_IS_VALID(meta->pts)
                            ? uint64_t(std::max<double>(0.0, CMTimeGetSeconds(meta->pts) * 1e9))
                            : (seq * 16666667ULL);
                        const bool hwForceIdr = (self->tileCfg.mode == 7) ||
                            (useFpr && [useFpr[@"ForceKeyFrame"] boolValue]);
                        std::vector<uint8_t> annexB;
                        uint32_t picType = 0, encUs = 0;
                        const bool encOk = gBridge.vpuEncodeNv12(
                            vpuSlotId, pb, ptsNs, hwForceIdr, annexB, picType, encUs);
                        CVPixelBufferRelease(pb);

                        PendingEmit pe;
                        pe.token = meta->token;
                        memcpy(pe.pixelUuid, meta->pixelUuid, 16);
                        std::vector<uint8_t> avcc;
                        bool isKey = false;
                        const bool packOk = encOk &&
                            ((self->codec == cc("hvc1"))
                                ? annexBHevcToHvccAndAvcc(annexB.data(), annexB.size(),
                                                          self->vpuHvcc[slot], avcc, isKey)
                                : annexBAvcToAvccAndAvcC(annexB.data(), annexB.size(),
                                                         self->vpuHvcc[slot], avcc, isKey));
                        if (packOk) {
                            const double encMs = double(encUs) / 1000.0;
                            const size_t estOutBytes = avcc.size() + 1028u;
                            uint32_t fIdr = 0;
                            uint64_t outSnap = 0;
                            double avgEncSnap = 0.0, avgSzSnap = 0.0, instFps = 0.0;
                            bool logPeriodic = false;
                            const auto nowTs = std::chrono::steady_clock::now();
                            {
                                std::lock_guard<std::mutex> slk(self->statsMu);
                                if (isKey) self->tileFrameFromIdr[slot] = 0;
                                else self->tileFrameFromIdr[slot]++;
                                fIdr = self->tileFrameFromIdr[slot];
                                self->framesOut++;
                                self->bytesOutSum += estOutBytes;
                                self->encodeMsSum += encMs;
                                outSnap = self->framesOut;
                                avgEncSnap = self->encodeMsSum / double(outSnap);
                                avgSzSnap = (double(self->bytesOutSum) / double(outSnap)) / 1024.0;
                                if ((outSnap % 200) == 0 || (gVerbose && (outSnap % 60) == 0)) {
                                    double dt = std::chrono::duration<double>(nowTs - self->lastStatTs).count();
                                    if (dt > 0.01) instFps = double(outSnap - self->lastStatFrames) / dt;
                                    self->lastStatTs = nowTs;
                                    self->lastStatFrames = outSnap;
                                    logPeriodic = true;
                                }
                            }
                            if (isMode5) {
                                /* Mode 6: cache P-frame for static tile bypass & feed shared DPB rewriter */
                                {
                                    std::lock_guard<std::mutex> clk(self->cacheMu);
                                    if (isKey) {
                                        self->tileCachedP[slot].rawAu.clear();
                                        self->tileCachedP[slot].rawHvcc.clear();
                                    } else if (meta->anchorGen > 0u && !avcc.empty()) {
                                        auto &c = self->tileCachedP[slot];
                                        c.anchorGen = meta->anchorGen;
                                        c.frameGen = meta->frameGen;
                                        c.rawAu = avcc;
                                        c.rawHvcc = self->vpuHvcc[slot];
                                    }
                                }
                                pe.needDpbRewrite = true;
                                pe.tileIdx = slot;
                                pe.wantGlobalIdr = meta->wantGlobalIdr;
                                pe.outSyncHint = false;
                                pe.pts = meta->pts;
                                pe.dur = meta->dur;
                                pe.fnum = uint32_t(seq);
                                pe.fIdr = fIdr;
                                pe.rawAu = std::move(avcc);
                                pe.rawHvcc = self->vpuHvcc[slot];
                                pe.error = 0;
                            } else {
                                /* Single-slot VPU33 HW HEVC / H.264 encode */
                                if (self->isHighPerfScreenTile()) {
                                    appendFillerNal(avcc, self->codec);
                                }
                                pe.sbuf = buildSbufAtom(avcc.data(), uint32_t(avcc.size()),
                                                        self->codec,
                                                        self->vpuHvcc[slot].data(),
                                                        uint32_t(self->vpuHvcc[slot].size()),
                                                        meta->pts, meta->dur,
                                                        self->width, self->height,
                                                        isKey, uint32_t(seq), fIdr);
                                pe.error = pe.sbuf.empty() ? kVtMalfunction : 0;
                            }
                            if (meta->seq < 12u) {
                                logMsg("VPU33 cid=%u seq=%llu tile=%u/%u key=%d gidr=%d hwEnc=%.2fms sz=%uB",
                                       self->clientId, (unsigned long long)meta->seq,
                                       slot, self->tileCount, isKey ? 1 : 0,
                                       meta->wantGlobalIdr ? 1 : 0, encMs, uint32_t(estOutBytes));
                            } else if (logPeriodic) {
                                logMsg("VPU33 cid=%u pid=%d %s %ux%u mode=%d tiles=%u stats: out=%llu hit=%llu drop=%llu instFPS=%.1f avgEnc=%.2fms avgSz=%.1fKB",
                                       self->clientId, self->pid, ccStr(self->codec).c_str(),
                                       self->width, self->height, self->tileCfg.mode, self->tileCount,
                                       (unsigned long long)outSnap,
                                       (unsigned long long)self->framesCacheHit.load(std::memory_order_relaxed),
                                       (unsigned long long)self->framesDropped.load(std::memory_order_relaxed),
                                       instFps, avgEncSnap, avgSzSnap);
                            }
                        } else {
                            logMsg("VPU33 encode failed cid=%u seq=%llu slot=%u ok=%d",
                                   self->clientId, (unsigned long long)meta->seq, vpuSlotId, encOk ? 1 : 0);
                            pe.error = kVtMalfunction;
                        }
                        self->enqueueOrderedEmit(seq, std::move(pe));
                        return;
                    }
                    FrameMeta *rawMeta = new FrameMeta(*meta);
                    rawMeta->owner = self;
                    rawMeta->submitTs = std::chrono::steady_clock::now();
                    OSStatus st = VTCompressionSessionEncodeFrame(
                        curVt, pb, meta->pts, meta->dur,
                        (__bridge CFDictionaryRef)useFpr, rawMeta, nullptr);
                    CVPixelBufferRelease(pb);
                    if (st != noErr) {
                        delete rawMeta;
                        PendingEmit pe;
                        pe.token = meta->token;
                        memcpy(pe.pixelUuid, meta->pixelUuid, 16);
                        pe.error = int32_t(st);
                        self->enqueueOrderedEmit(seq, std::move(pe));
                    }
                };
                if (realtimeTiles)
                    dispatch_async(targetQ, encode);
                else
                    encode();
            });
            return;
        }

        case cc("ecfr"): {
            WireParam pPts;
            CMTime cutoff = kCMTimeInvalid;
            if (findParam(msg, len, cc(",pts"), pPts) && pPts.size >= 24) {
                cutoff = CMTimeMake(int64_t(be64(pPts.value)), int32_t(be32(pPts.value + 8)));
                cutoff.flags = CMTimeFlags(be32(pPts.value + 12));
                cutoff.epoch = int64_t(be64(pPts.value + 16));
            }
            uint64_t req = h.request;
            auto self = shared_from_this();
            dispatch_async(encodeQueue, ^{
                VTCompressionSessionRef curVts[kMaxTiles] = {};
                uint32_t count = 0;
                bool hardware = false;
                {
                    std::lock_guard<std::mutex> lk(self->mu);
                    count = self->tileCount;
                    hardware = self->useVpuHw;
                    for (uint32_t i = 0; i < count; ++i) curVts[i] = self->tileVts[i];
                }
                auto firstErr = std::make_shared<std::atomic<int32_t>>(0);
                dispatch_group_t grp = dispatch_group_create();
                for (uint32_t i = 0; i < count; ++i) {
                    VTCompressionSessionRef v = curVts[i];
                    if (!v && !hardware) continue;
                    dispatch_group_async(grp, self->tileQueues[i], ^{
                        if (!v || self->isInvalidated()) return;
                        OSStatus s = VTCompressionSessionCompleteFrames(v, cutoff);
                        if (s != noErr) {
                            int32_t expected = 0;
                            firstErr->compare_exchange_strong(expected, int32_t(s));
                        }
                    });
                }
                if (dispatch_group_wait(grp, dispatch_time(DISPATCH_TIME_NOW, 3000 * NSEC_PER_MSEC))) {
                    self->sendReply(cc("ecfr"), req, kVtMalfunction);
                    return;
                }
                /* Drain reorderMap + emitQueue and wait for guest ACK before replying to ecfr */
                {
                    std::unique_lock<std::mutex> lk(self->emitMu);
                    const bool drained = self->emitCv.wait_for(lk, std::chrono::milliseconds(5000), [&] {
                        return self->emitStop ||
                               (self->reorderMap.empty() && self->emitQueue.empty() && self->emitWindow.drained());
                    });
                    if (!drained || self->emitStop) {
                        int32_t expected = 0;
                        firstErr->compare_exchange_strong(expected, self->emitStop ? kVtInvalidSession : kVtMalfunction);
                    } else {
                        int32_t expected = 0;
                        firstErr->compare_exchange_strong(expected, self->emitWindow.takeError());
                    }
                }
                self->sendReply(cc("ecfr"), req, firstErr->load());
            });
            return;
        }

        case cc("einv"): {
            uint64_t req = h.request;
            auto self = shared_from_this();
            dispatch_async(encodeQueue, ^{
                self->stopSession(true);
                self->sendReply(cc("einv"), req, 0);
            });
            return;
        }

        case cc("Eemt"): {
            WireParam pErr;
            int32_t err = 0;
            if (findParam(msg, len, cc(",err"), pErr) && pErr.size >= 4) {
                err = int32_t(be32(pErr.value));
            }
            onGuestEmitAck(h.request, err);
            return;
        }

        case cc("ecop"):
        case cc("eset"):
        case cc("emul"):
        case cc("esup"):
        case cc("esav"):
            handleProperty(h, msg, len);
            return;

        default:
            logMsg("unhandled session op '%s' cid=%u pid=%d", ccStr(h.type).c_str(), clientId, pid);
            if (h.flags == kFlagRequest) sendReply(h.type, h.request, kVtUnsupported);
            return;
        }
    }

    void handleProperty(const WireHeader &h, const uint8_t *msg, uint32_t len) {
        std::lock_guard<std::mutex> lk(mu);
        if (h.type == cc("ecop")) {
            WireParam pKey;
            id keyObj = (findParam(msg, len, cc(",key"), pKey) && pKey.type == cc("=pls"))
                ? nsObjectFromBplist(pKey.value, pKey.size) : nil;
            if (![keyObj isKindOfClass:[NSString class]]) {
                sendReply(h.type, h.request, kVtParameter);
                return;
            }
            NSString *k = (NSString *)keyObj;
            id val = props[k];
            if (!val && [k isEqualToString:@"UsingHardwareAcceleratedVideoEncoder"]) {
                if (useVpuHw) {
                    val = @YES;
                } else if (tileVts[0]) {
                    val = @NO;
                } else {
                    const TileModeConfig cfgNow = readTileModePref();
                    const bool sizeOk = !configured ||
                        (width >= 128u && width <= 4096u && height >= 128u && height <= 2176u &&
                         ((width | height) & 1u) == 0u);
                    const bool willHw = (cfgNow.mode != 0) && sizeOk &&
                        (codec == cc("hvc1") || codec == cc("avc1")) &&
                        vpuProfileSupported(codec, props[@"ProfileLevel"], props[@"OutputBitDepth"],
                                            cfgNow.mode == 6 && isHighPerfScreenTile());
                    val = willHw ? @YES : @NO;
                }
            }
            if (!val && tileVts[0]) {
                CFTypeRef cfVal = nullptr;
                if (VTSessionCopyProperty(tileVts[0], (__bridge CFStringRef)k, kCFAllocatorDefault, &cfVal) == noErr && cfVal) {
                    val = CFBridgingRelease(cfVal);
                }
            }
            if (!val) {
                if (gVerbose || ![k hasPrefix:@"_"]) {
                    logMsg("ecop miss cid=%u pid=%d key=%s", clientId, pid, k.UTF8String);
                }
                sendReply(h.type, h.request, kVtUnsupported);
                return;
            }
            WireBuilder w(h.type, kFlagReply, uuid, h.request);
            w.s32(cc(",err"), 0);
            w.plist(cc(",val"), val);
            gBridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()));
            return;
        }

        auto applyOne = [&](NSString *k, id v) -> int32_t {
            if ([k isEqualToString:@"UsingHardwareAcceleratedVideoEncoder"]) return kVtReadOnly;
            if (useVpuHw && (([k isEqualToString:@"ProfileLevel"] &&
                              !vpuProfileSupported(codec, v, nil, tileCfg.mode == 6 && isHighPerfScreenTile())) ||
                             ([k isEqualToString:@"OutputBitDepth"] &&
                              !vpuProfileSupported(codec, nil, v, tileCfg.mode == 6 && isHighPerfScreenTile()))))
                return kVtUnsupported;
            if (v) props[k] = v;
            if ([k isEqualToString:@"RealTime"]) liveClient = [v isKindOfClass:[NSNumber class]] && [v boolValue];
            if (tileVts[0]) {
                if (isHighPerfScreenTile() && tileCfg.mode >= 1) {
                    /* 高性能条带模式下核心控码与 GOP 参数已在创建时钉死，忽略运行期外部覆写，
                     * 既避免被 AverageBitRate 推回 QP=12，也避免被 MaxKeyFrameInterval=1 破坏 IPPP 预测。 */
                } else if (isHighPerfScreenTile()) {
                    if ([k isEqualToString:@"AverageBitRate"] && tileCfg.quality <= 0.0f) {
                        uint64_t brVal = [v unsignedLongLongValue];
                        if (brVal == 0 || brVal > 6000000ULL) brVal = 6000000ULL;
                        VTSessionSetProperty(tileVts[0], kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(brVal));
                    } else if ([k isEqualToString:@"MaxKeyFrameInterval"] ||
                               [k isEqualToString:@"MaxKeyFrameIntervalDuration"]) {
                        VTSessionSetProperty(tileVts[0], (__bridge CFStringRef)k, (__bridge CFTypeRef)v);
                    }
                } else if ([k isEqualToString:@"AverageBitRate"] ||
                    [k isEqualToString:@"ConstantBitRate"] ||
                    [k isEqualToString:@"ExpectedFrameRate"] ||
                    [k isEqualToString:@"DataRateLimits"] ||
                    [k isEqualToString:@"Quality"] ||
                    [k isEqualToString:@"MaxKeyFrameInterval"] ||
                    [k isEqualToString:@"MaxKeyFrameIntervalDuration"]) {
                    VTSessionSetProperty(tileVts[0], (__bridge CFStringRef)k, (__bridge CFTypeRef)v);
                }
            }
            if (gVerbose) {
                logMsg("eset cid=%u pid=%d %s=%s", clientId, pid, k.UTF8String, [[v description] UTF8String] ?: "nil");
            }
            return 0;
        };

        if (h.type == cc("eset")) {
            WireParam pKey, pVal;
            id keyObj = (findParam(msg, len, cc(",key"), pKey) && pKey.type == cc("=pls"))
                ? nsObjectFromBplist(pKey.value, pKey.size) : nil;
            id valObj = (findParam(msg, len, cc(",val"), pVal) && pVal.type == cc("=pls"))
                ? nsObjectFromBplist(pVal.value, pVal.size) : nil;
            if (![keyObj isKindOfClass:[NSString class]]) {
                sendReply(h.type, h.request, kVtParameter);
                return;
            }
            int32_t rc = applyOne((NSString *)keyObj, valObj);
            sendReply(h.type, h.request, rc);
            return;
        }

        if (h.type == cc("emul")) {
            WireParam pPro;
            id dictObj = (findParam(msg, len, cc(",pro"), pPro) && pPro.type == cc("=pls"))
                ? nsObjectFromBplist(pPro.value, pPro.size) : nil;
            if (![dictObj isKindOfClass:[NSDictionary class]]) {
                sendReply(h.type, h.request, kVtParameter);
                return;
            }
            NSDictionary *d = (NSDictionary *)dictObj;
            int32_t rc = 0;
            for (id k in d) {
                if (![k isKindOfClass:[NSString class]]) continue;
                int32_t r = applyOne((NSString *)k, d[k]);
                if (r != 0 && rc == 0) rc = r;
            }
            sendReply(h.type, h.request, rc);
            return;
        }

        if (h.type == cc("esup")) {
            NSArray *hevcProfs = @[
                @"HEVC_Main_AutoLevel", @"HEVC_Main10_AutoLevel", @"HEVC_MainStill_AutoLevel",
                @"HEVC_Main444_AutoLevel", @"HEVC_Main44410_AutoLevel",
                @"HEVC_Main444_Intra_AutoLevel", @"HEVC_Main44410_Intra_AutoLevel",
                @"HEVC_Main42210_AutoLevel",
                @"HEVC_Monochrome_AutoLevel", @"HEVC_Monochrome10_AutoLevel",
            ];
            NSArray *avcProfs = @[
                @"H264_Baseline_AutoLevel", @"H264_ConstrainedBaseline_AutoLevel",
                @"H264_Main_AutoLevel", @"H264_High_AutoLevel", @"H264_ConstrainedHigh_AutoLevel",
                @"H264_High_4_0", @"H264_High_4_1", @"H264_High_4_2", @"H264_High_5_0", @"H264_High_5_1", @"H264_High_5_2",
            ];
            NSDictionary *sup = @{
                @"AverageBitRate" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(64000), @"SupportedValueMaximum": @(150000000)},
                @"ConstantBitRate" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(64000), @"SupportedValueMaximum": @(150000000)},
                @"ExpectedFrameRate" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(1), @"SupportedValueMaximum": @(120)},
                @"MaxKeyFrameInterval" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(0), @"SupportedValueMaximum": @(INT32_MAX)},
                @"MaxKeyFrameIntervalDuration" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(0), @"SupportedValueMaximum": @(3600)},
                @"Quality" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(0), @"SupportedValueMaximum": @(1)},
                @"MaxFrameDelayCount" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(-1), @"SupportedValueMaximum": @(30)},
                @"FieldCount" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(1), @"SupportedValueMaximum": @(1)},
                @"AllowFrameReordering" : @{@"PropertyType": @"Boolean", @"ReadWriteStatus": @"ReadWrite"},
                @"AllowTemporalCompression" : @{@"PropertyType": @"Boolean", @"ReadWriteStatus": @"ReadWrite"},
                @"RealTime" : @{@"PropertyType": @"Boolean", @"ReadWriteStatus": @"ReadWrite"},
                @"UsingHardwareAcceleratedVideoEncoder" : @{@"PropertyType": @"Boolean", @"ReadWriteStatus": @"ReadOnly"},
                @"ProfileLevel" : @{@"PropertyType": @"Enumeration", @"ReadWriteStatus": @"ReadWrite",
                                    @"SupportedValueList": (codec == cc("hvc1")) ? hevcProfs : avcProfs},
                @"OutputBitDepth" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(8), @"SupportedValueMaximum": @(10)},
                @"EnableLowLatencyRateControl" : @{@"PropertyType": @"Boolean", @"ReadWriteStatus": @"ReadWrite"},
                @"AllowOpenGOP" : @{@"PropertyType": @"Boolean", @"ReadWriteStatus": @"ReadWrite"},
                @"Priority" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite", @"SupportedValueMinimum": @(0), @"SupportedValueMaximum": @(100)},
                @"ColorPrimaries" : @{@"PropertyType": @"Enumeration", @"ReadWriteStatus": @"ReadWrite",
                                      @"SupportedValueList": @[@"ITU_R_709_2", @"P3_D65", @"ITU_R_2020", @"SMPTE_C"]},
                @"TransferFunction" : @{@"PropertyType": @"Enumeration", @"ReadWriteStatus": @"ReadWrite",
                                        @"SupportedValueList": @[@"ITU_R_709_2", @"IEC_sRGB", @"SMPTE_ST_2084_PQ", @"ITU_R_2100_HLG"]},
                @"YCbCrMatrix" : @{@"PropertyType": @"Enumeration", @"ReadWriteStatus": @"ReadWrite",
                                   @"SupportedValueList": @[@"ITU_R_709_2", @"ITU_R_601_4", @"ITU_R_2020"]},
                @"MaxEncoderPixelRate" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadOnly", @"SupportedValueMinimum": @(1), @"SupportedValueMaximum": @(1000000000ULL)},
                @"NumberOfCores" : @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadOnly", @"SupportedValueMinimum": @(1), @"SupportedValueMaximum": @(12)},
            };
            WireBuilder w(h.type, kFlagReply, uuid, h.request);
            w.s32(cc(",err"), 0);
            w.plist(cc(",sup"), sup);
            gBridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()));
            return;
        }

        /* esav */
        NSDictionary *sav = @{
            @"AverageBitRate" : props[@"AverageBitRate"] ?: @(8000000),
            @"ExpectedFrameRate" : props[@"ExpectedFrameRate"] ?: @(60),
            @"MaxKeyFrameInterval" : props[@"MaxKeyFrameInterval"] ?: @(120),
            @"MaxKeyFrameIntervalDuration" : props[@"MaxKeyFrameIntervalDuration"] ?: @(2.0),
        };
        WireBuilder w(h.type, kFlagReply, uuid, h.request);
        w.s32(cc(",err"), 0);
        w.plist(cc(",pro"), sav);
        gBridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()));
    }
};

/* =========================================================================
 * Global Dispatcher
 * ========================================================================= */
static std::mutex gSessionsMu;
static std::map<SessionKey, std::shared_ptr<EncoderSession>> gSessions;
static std::map<SessionKey, std::shared_ptr<x1e_vt_dec::DecoderSession>> gDecSessions;

static inline bool isDecOp(uint32_t t) {
    return t == cc("dsta") || t == cc("dcan") || t == cc("dfrm") || t == cc("dfin") ||
           t == cc("dinv") || t == cc("dsup") || t == cc("dcop") || t == cc("dset") ||
           t == cc("dmul") || t == cc("dsts") || t == cc("dtil");
}

static NSArray *buildEncoderInventory() {
    NSArray *hevcProfs = @[
        @"HEVC_Main_AutoLevel",
        @"HEVC_Main10_AutoLevel",
        @"HEVC_MainStill_AutoLevel",
        @"HEVC_Main444_AutoLevel",
        @"HEVC_Main44410_AutoLevel",
        @"HEVC_Main444_Intra_AutoLevel",
        @"HEVC_Main44410_Intra_AutoLevel",
        @"HEVC_Main42210_AutoLevel",
        @"HEVC_Monochrome_AutoLevel",
        @"HEVC_Monochrome10_AutoLevel",
    ];
    NSArray *avcProfs = @[
        @"H264_Baseline_AutoLevel",
        @"H264_ConstrainedBaseline_AutoLevel",
        @"H264_Main_AutoLevel",
        @"H264_High_AutoLevel",
        @"H264_ConstrainedHigh_AutoLevel",
        @"H264_Baseline_3_0", @"H264_Baseline_3_1", @"H264_Baseline_3_2",
        @"H264_Baseline_4_0", @"H264_Baseline_4_1", @"H264_Baseline_4_2",
        @"H264_Main_3_0", @"H264_Main_3_1", @"H264_Main_3_2",
        @"H264_Main_4_0", @"H264_Main_4_1", @"H264_Main_4_2", @"H264_Main_5_0", @"H264_Main_5_1", @"H264_Main_5_2",
        @"H264_High_3_0", @"H264_High_3_1", @"H264_High_3_2",
        @"H264_High_4_0", @"H264_High_4_1", @"H264_High_4_2", @"H264_High_5_0", @"H264_High_5_1", @"H264_High_5_2",
    ];
    return @[
        @{
            @"VTCodecType" : @(cc("hvc1")),
            @"VTRating" : @(400),
            @"VTSupportedProfileArray" : hevcProfs,
            @"VTCodecName" : @"HEVC",
            @"CMClassImplementationName" : @"X1E Paravirt HEVC Encoder",
            @"CMClassImplementationID" : @(kAveHevcId),
        },
        @{
            @"VTCodecType" : @(cc("avc1")),
            @"VTRating" : @(400),
            @"VTSupportedProfileArray" : avcProfs,
            @"VTCodecName" : @"H.264",
            @"CMClassImplementationName" : @"X1E Paravirt AVC Encoder",
            @"CMClassImplementationID" : @(kAveAvcId),
        },
    ];
}

static void handleGuestPacket(const X1EVtHostPacketHeader *hdr, const uint8_t *payload) {
    if (hdr->kind == X1E_VTPV_PKT_CLIENT_CLOSED) {
        std::vector<std::shared_ptr<EncoderSession>> doomed;
        std::vector<std::shared_ptr<x1e_vt_dec::DecoderSession>> doomedDec;
        {
            std::lock_guard<std::mutex> lk(gSessionsMu);
            for (auto it = gSessions.begin(); it != gSessions.end(); ) {
                if (it->first.clientId == hdr->client_id) {
                    doomed.push_back(it->second);
                    it = gSessions.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = gDecSessions.begin(); it != gDecSessions.end(); ) {
                if (it->first.clientId == hdr->client_id) {
                    doomedDec.push_back(it->second);
                    it = gDecSessions.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto &s : doomed) s->stopSession();
        for (auto &d : doomedDec) d->stopSession();
        return;
    }

    if (hdr->kind == X1E_VTPV_PKT_UUID_REMOVED && hdr->msg_len >= 16) {
        SessionKey key;
        key.clientId = hdr->client_id;
        memcpy(key.uuid, payload, 16);
        std::shared_ptr<EncoderSession> doomed;
        std::shared_ptr<x1e_vt_dec::DecoderSession> doomedDec;
        {
            std::lock_guard<std::mutex> lk(gSessionsMu);
            auto it = gSessions.find(key);
            if (it != gSessions.end()) {
                doomed = it->second;
                gSessions.erase(it);
            }
            auto dit = gDecSessions.find(key);
            if (dit != gDecSessions.end()) {
                doomedDec = dit->second;
                gDecSessions.erase(dit);
            }
        }
        if (doomed) doomed->stopSession();
        if (doomedDec) {
            doomedDec->stopSession();
            gBridge.dropViews(hdr->client_id);
        }
        return;
    }

    if (hdr->kind != X1E_VTPV_PKT_MESSAGE) return;
    WireHeader h;
    if (!parseHeader(payload, hdr->msg_len, h)) return;

    if (gVerbose) {
        logMsg("RX cid=%u pid=%d op='%s' flags=0x%x req=%llu len=%u surfs=%u",
               hdr->client_id, hdr->pid, ccStr(h.type).c_str(), h.flags,
               (unsigned long long)h.request, hdr->msg_len, hdr->surface_count);
    }

    if (h.flags == 8u) {
        SessionKey key;
        key.clientId = hdr->client_id;
        memcpy(key.uuid, h.uuid, 16);
        std::shared_ptr<x1e_vt_dec::DecoderSession> ds;
        std::shared_ptr<EncoderSession> es;
        {
            std::lock_guard<std::mutex> lk(gSessionsMu);
            auto it = gDecSessions.find(key);
            if (it != gDecSessions.end()) ds = it->second;
            else {
                auto eit = gSessions.find(key);
                if (eit != gSessions.end()) es = eit->second;
            }
        }
        if (ds) ds->onGuestReply(h, payload, hdr->msg_len, hdr->surface_ids, hdr->surface_count);
        else if (es) es->handleMessage(h, payload, hdr->msg_len, hdr->surface_ids, hdr->surface_count);
        return;
    }

    if (h.type == cc("encs")) {
        WireBuilder w(cc("encs"), kFlagReply, h.uuid, h.request);
        w.plist(cc(",enc"), buildEncoderInventory());
        w.u32(cc(",ver"), kProtocolVer);
        gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
        return;
    }

    if (h.type == cc("decs")) {
        WireBuilder w(cc("decs"), kFlagReply, h.uuid, h.request);
        w.plist(cc(",dec"), gDecDisabled ? @[] : x1e_vt_dec::buildDecoderInventory());
        w.u32(cc(",ver"), kProtocolVer);
        gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
        return;
    }

    if (h.type == cc("dcap")) {
        WireParam pCod;
        uint32_t codec = 0;
        if (findParam(payload, hdr->msg_len, cc(",cod"), pCod) && pCod.size >= 4) {
            codec = be32(pCod.value);
        }
        NSDictionary *dca = (!gDecDisabled) ? x1e_vt_dec::buildDecoderCapabilities(codec) : nil;
        WireBuilder w(cc("dcap"), kFlagReply, h.uuid, h.request);
        if (!dca) {
            w.s32(cc(",err"), kVtUnsupported);
        } else {
            w.s32(cc(",err"), 0);
            w.u32(cc(",ver"), kProtocolVer);
            w.plist(cc(",dca"), dca);
        }
        gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
        return;
    }

    if (h.type == cc("+dec")) {
        WireParam pCod;
        if (gDecDisabled || !findParam(payload, hdr->msg_len, cc(",cod"), pCod) || pCod.size < 4) {
            WireBuilder w(h.type, kFlagReply, h.uuid, h.request);
            w.s32(cc(",err"), gDecDisabled ? kVtUnsupported : kVtParameter);
            gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
            return;
        }
        const uint32_t codec = be32(pCod.value);
        if (codec != cc("hvc1") && codec != cc("avc1") &&
            codec != cc("vp09") && codec != cc("av01")) {
            WireBuilder w(h.type, kFlagReply, h.uuid, h.request);
            w.s32(cc(",err"), kVtUnsupported);
            gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
            return;
        }
        SessionKey key;
        key.clientId = hdr->client_id;
        memcpy(key.uuid, h.uuid, 16);
        std::shared_ptr<x1e_vt_dec::DecoderSession> oldDec;
        auto ds = std::make_shared<x1e_vt_dec::DecoderSession>(hdr->client_id, hdr->pid, h.uuid, codec, gDecBridge);
        {
            std::lock_guard<std::mutex> lk(gSessionsMu);
            auto it = gDecSessions.find(key);
            if (it != gDecSessions.end()) {
                oldDec = it->second;
                gDecSessions.erase(it);
            }
            if (gDecSessions.size() >= X1E_VPU_DEC_SESSIONS) {
                logMsg("+dec refused, %zu sessions open, cid=%u pid=%d codec=%s", gDecSessions.size(), hdr->client_id, hdr->pid,
                       ccStr(codec).c_str());
                WireBuilder w(h.type, kFlagReply, h.uuid, h.request);
                w.s32(cc(",err"), kVtUnsupported);
                gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
                return;
            }
            gDecSessions[key] = ds;
        }
        if (oldDec) oldDec->stopSession();
        NSString *hostVer = (codec == cc("hvc1")) ? @"X1E VPU33 HEVC"
                          : (codec == cc("avc1")) ? @"X1E VPU33 AVC"
                          : (codec == cc("vp09")) ? @"X1E VPU33 VP9"
                                                  : @"X1E VPU33 AV1";
        WireBuilder w(cc("+dec"), kFlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.u32(cc(",ver"), kProtocolVer);
        w.plist(cc(",hin"), @{@"VTHostBuildVersion" : hostVer});
        gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
        logMsg("+dec cid=%u pid=%d codec=%s", hdr->client_id, hdr->pid, ccStr(codec).c_str());
        return;
    }

    if (h.type == cc("+enc")) {
        WireParam pCod;
        if (!findParam(payload, hdr->msg_len, cc(",cod"), pCod) || pCod.size < 4) {
            WireBuilder w(h.type, kFlagReply, h.uuid, h.request);
            w.s32(cc(",err"), kVtParameter);
            gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
            return;
        }
        uint32_t codec = be32(pCod.value);
        if (codec != cc("hvc1") && codec != cc("avc1")) {
            WireBuilder w(h.type, kFlagReply, h.uuid, h.request);
            w.s32(cc(",err"), kVtUnsupported);
            gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
            return;
        }
        SessionKey key;
        key.clientId = hdr->client_id;
        memcpy(key.uuid, h.uuid, 16);
        auto s = std::make_shared<EncoderSession>(hdr->client_id, hdr->pid, h.uuid, codec);
        {
            std::lock_guard<std::mutex> lk(gSessionsMu);
            gSessions[key] = s;
        }
        WireBuilder w(cc("+enc"), kFlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.u32(cc(",ver"), kProtocolVer);
        w.plist(cc(",hin"), @{@"VTHostBuildVersion" : (codec == cc("hvc1")) ? @"X1E VT HEVC" : @"X1E VT AVC"});
        gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
        logMsg("+enc cid=%u pid=%d codec=%s", hdr->client_id, hdr->pid, ccStr(codec).c_str());
        return;
    }

    SessionKey key;
    key.clientId = hdr->client_id;
    memcpy(key.uuid, h.uuid, 16);

    if (h.type == cc("-dec")) {
        std::shared_ptr<x1e_vt_dec::DecoderSession> doomed;
        {
            std::lock_guard<std::mutex> lk(gSessionsMu);
            auto it = gDecSessions.find(key);
            if (it != gDecSessions.end()) {
                doomed = it->second;
                gDecSessions.erase(it);
            }
        }
        if (doomed) {
            doomed->stopSession();
            gBridge.dropViews(hdr->client_id);
        }
        return;
    }

    if (isDecOp(h.type)) {
        std::shared_ptr<x1e_vt_dec::DecoderSession> ds;
        {
            std::lock_guard<std::mutex> lk(gSessionsMu);
            auto it = gDecSessions.find(key);
            if (it != gDecSessions.end()) ds = it->second;
        }
        if (!ds) {
            if (h.flags == kFlagRequest) {
                WireBuilder w(h.type, kFlagReply, h.uuid, h.request);
                w.s32(cc(",err"), kVtInvalidSession);
                if (h.type == cc("dfrm")) w.u32(cc(",inf"), 0);
                gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
            }
            return;
        }
        ds->handleMessage(h, payload, hdr->msg_len);
        return;
    }

    if (h.type == cc("-enc")) {
        std::shared_ptr<EncoderSession> doomed;
        {
            std::lock_guard<std::mutex> lk(gSessionsMu);
            auto it = gSessions.find(key);
            if (it != gSessions.end()) {
                doomed = it->second;
                gSessions.erase(it);
            }
        }
        if (doomed) doomed->stopSession();
        return;
    }

    std::shared_ptr<EncoderSession> sess;
    {
        std::lock_guard<std::mutex> lk(gSessionsMu);
        auto it = gSessions.find(key);
        if (it != gSessions.end()) sess = it->second;
    }
    if (!sess) {
        if (h.flags == kFlagRequest) {
            WireBuilder w(h.type, kFlagReply, h.uuid, h.request);
            w.s32(cc(",err"), kVtInvalidSession);
            if (h.type == cc("efrm")) w.u32(cc(",inf"), 0);
            gBridge.sendToGuest(hdr->client_id, w.buf.data(), uint32_t(w.buf.size()));
        }
        return;
    }

    sess->handleMessage(h, payload, hdr->msg_len, hdr->surface_ids, hdr->surface_count);
}

static void drainRxQueue() {
    std::vector<uint8_t> tmp(X1E_VTPV_HOST_TX_BUF_BYTES);
    while (gRunning && IODataQueueDataAvailable(gBridge.rxQueue)) {
        uint32_t sz = uint32_t(tmp.size());
        IOReturn rc = IODataQueueDequeue(gBridge.rxQueue, tmp.data(), &sz);
        if (rc != kIOReturnSuccess) {
            if (rc == kIOReturnUnderrun) break;
            break;
        }
        if (sz < sizeof(X1EVtHostPacketHeader)) continue;
        const auto *hdr = reinterpret_cast<const X1EVtHostPacketHeader *>(tmp.data());
        if (sizeof(X1EVtHostPacketHeader) + hdr->msg_len > sz) continue;
        @autoreleasepool {
            handleGuestPacket(hdr, tmp.data() + sizeof(X1EVtHostPacketHeader));
        }
    }
}

/* Have the secure firmware check and start the video firmware once, while the machine is still busy starting. A driver that switches the
 * block off between sessions keeps it from then on, so no later session waits for that or depends on it. Older drivers would leave
 * the block on. They load it with the first session. */
static void loadFirmware() {
    int idleMs = 0, boot = 2;
    size_t n = sizeof(idleMs);
    if (sysctlbyname("debug.x1e_video_idle_ms", &idleMs, &n, nullptr, 0) != 0 || idleMs <= 0) return;
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const int rc = sysctlbyname("debug.x1e_vpu_ctrl", nullptr, nullptr, &boot, sizeof(boot));
    char status[400] = {};
    n = sizeof(status) - 1u;
    (void)sysctlbyname("debug.x1e_vpu_status", status, &n, nullptr, 0);
    logMsg("video firmware: rc=%d in %.0f ms, %s", rc, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1e6, status);
}

static void onSignal(int) {
    gRunning = false;
    if (gBridge.notifyPort != MACH_PORT_NULL) {
        /* Wake IODataQueueWaitForAvailableData immediately by sending an empty mach notification */
        mach_msg_header_t msg = {};
        msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND_ONCE, 0);
        msg.msgh_size = sizeof(msg);
        msg.msgh_remote_port = gBridge.notifyPort;
        mach_msg(&msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(msg), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
    }
}

} /* namespace */

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);
    signal(SIGPIPE, SIG_IGN);

    if (const char *v = getenv("X1E_VTPV_VERBOSE")) {
        gVerbose = (atoi(v) != 0);
    }

    struct stat st;
    if (stat("/private/var/db/x1e-vtpv-disabled", &st) == 0) {
        logMsg("disabled by /private/var/db/x1e-vtpv-disabled; exiting cleanly");
        return 0;
    }
    if (stat("/private/var/db/x1e-vtpv-dec-disabled", &st) == 0 ||
        (getenv("X1E_VTPV_DEC_DISABLED") && atoi(getenv("X1E_VTPV_DEC_DISABLED")) != 0)) {
        gDecDisabled = true;
    }

    logMsg("starting x1e-vt-encoderd (pid=%d, verbose=%d, dec=%d)",
           getpid(), gVerbose ? 1 : 0, gDecDisabled ? 0 : 1);

    /* Wait for kernel service to appear at early boot */
    for (int attempt = 0; attempt < 30 && gRunning; ++attempt) {
        if (gBridge.connect()) break;
        sleep(1);
    }
    if (!gBridge.conn) {
        logMsg("failed to attach to %s", X1E_VTPV_SERVICE_NAME);
        return 1;
    }

    gBridge.setActive(true, !gDecDisabled);
    logMsg("attached and active (HEVC=%s, AVC=%s, dec=%d)",
           kAveHevcId, kAveAvcId, gDecDisabled ? 0 : 1);
    std::thread(loadFirmware).detach();

    while (gRunning) {
        drainRxQueue();
        if (!gRunning) break;
        IOReturn wr = IODataQueueWaitForAvailableData(gBridge.rxQueue, gBridge.notifyPort);
        if (wr != kIOReturnSuccess && gRunning) {
            usleep(1000);
        }
    }

    logMsg("shutting down...");
    gBridge.disconnect();
    return 0;
}
