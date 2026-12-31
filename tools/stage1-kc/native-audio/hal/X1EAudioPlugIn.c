/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioPlugIn.c — macOS CoreAudio AudioServerPlugIn for Lenovo Yoga Slim 7x
 * (Snapdragon X Elite X1E80100 AudioReach: 4x WSA884x speakers + VA DMIC0/1).
 *
 * Adapted from UniXNU-sheng (hal/ShengAudioPlugIn.c, BSD-2-Clause-Patent).
 * Communicates with the in-kernel X1EAudio IOService via shared memory rings
 * defined in ../X1EAudioAbi.h.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

#include "../X1EAudioAbi.h"

enum {
    kPlugIn    = kAudioObjectPlugInObject,
    kDevice    = 2,
    kOutStream = 3,
    kInStream  = 4,
    kOutVolume = 5,
    kOutMute   = 6,
    kInVolume  = 7,
    kInMute    = 8,
};

#define kPlugInBundleID "com.x1e.audio.hal"
#define kDeviceUID      "X1EAudioDevice-YogaSlim7x"
#define kModelUID       "X1EAudioModel-X1E80100"

static const Float64 kRate       = X1E_AUDIO_RATE;
static const UInt32  kZeroPeriod = X1E_AUDIO_RING_FRAMES;
static const Float32 kMinDb      = -48.0f;

static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t          gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint              gRefs = 1;

static io_connect_t     gConnect = 0;
static X1EAudioControl *gControl = NULL;
static int16_t         *gOut     = NULL;
static int16_t         *gIn      = NULL;

static UInt32   gIoUsers          = 0;
static Float32  gVolume           = 0.50f; /* Conservative default output volume */
static Boolean  gMuted            = false;
static Float32  gInVolume         = 1.00f; /* Unity gain (0 dB) by default */
static Boolean  gInMuted          = false;
static Float64  gHostTicksPerFrame = 0.0;
static uint64_t gZeroOrigin       = 0;
static uint64_t gZeroSeed         = 0;

/* ---- Kernel service connection ------------------------------------------ */

static int mapMemType(uint32_t type, void **out) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t    size = 0;
    kern_return_t kr = IOConnectMapMemory64(gConnect, type, mach_task_self(), &addr, &size, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: IOConnectMapMemory64(type=%u) failed kr=0x%x", type, kr);
        return -1;
    }
    *out = (void *)(uintptr_t)addr;
    return 0;
}

static int connectService(void) {
    if (gControl) return 0;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(X1E_AUDIO_CLASS));
    if (!svc) {
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: IOService '%{public}s' not found", X1E_AUDIO_CLASS);
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &gConnect);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: IOServiceOpen failed kr=0x%x", kr);
        gConnect = 0;
        return -1;
    }
    void *ctl = NULL, *out = NULL, *in = NULL;
    if (mapMemType(X1EAudioMemoryControl, &ctl) ||
        mapMemType(X1EAudioMemoryOutput,  &out) ||
        mapMemType(X1EAudioMemoryInput,   &in)) {
        IOServiceClose(gConnect);
        gConnect = 0;
        return -1;
    }
    X1EAudioControl *c = (X1EAudioControl *)ctl;
    if (c->magic != X1E_AUDIO_MAGIC || c->version != X1E_AUDIO_VERSION) {
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: ABI mismatch magic=0x%x ver=%u", c->magic, c->version);
        IOServiceClose(gConnect);
        gConnect = 0;
        return -1;
    }
    gOut = (int16_t *)out;
    gIn  = (int16_t *)in;
    gControl = c;
    if (c->ticks_per_frame_q32) {
        gHostTicksPerFrame = (Float64)c->ticks_per_frame_q32 / 4294967296.0;
    }
    X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
    diag->loads += 1;
    diag->volume_milli = (uint32_t)(gVolume * 1000.0f);
    os_log(OS_LOG_DEFAULT, "X1EAudioHAL: connected to X1EAudio (rate=%u out=%u in=%u state=0x%x tpf=%.3f)",
           c->rate, c->out_channels, c->in_channels, c->state, gHostTicksPerFrame);
    return 0;
}

static kern_return_t callSel(uint32_t selector) {
    return gConnect ? IOConnectCallScalarMethod(gConnect, selector, NULL, 0, NULL, NULL) : KERN_FAILURE;
}

/* ---- Helpers ------------------------------------------------------------ */

static AudioStreamBasicDescription makeFormat(UInt32 channels) {
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate       = kRate;
    f.mFormatID         = kAudioFormatLinearPCM;
    f.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket   = 4u * channels;
    f.mFramesPerPacket  = 1u;
    f.mBytesPerFrame    = 4u * channels;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel   = 32u;
    return f;
}

/*
 * Timing. The kernel plays (captures) ring frame n when its own clock, out_anchor_host + n, says n, and takes it from the
 * ring kInFlight periods (40 ms) earlier; the DSP keeps that schedule to a few ms (measured from the sent/done counters).
 * The clock given to CoreAudio runs leadFrames() ahead of the kernel's, so CoreAudio writes that much earlier. That lead
 * is the ring's margin and also the real time from CoreAudio's timestamp to the speaker, so it is the output latency.
 * Do not repeat it in the safety offset: players add both, and sound then comes out before the picture.
 * Input ring frames are renumbered by the same lead, so an input timestamp is still the time of capture.
 */
static const UInt32 kDevicePathFrames = X1E_AUDIO_PERIOD_FRAMES; /* one DSP period on the way to or from the hardware */

static UInt32 leadFrames(void) {
    return (gControl && gControl->lead_frames) ? gControl->lead_frames : (2u * X1E_AUDIO_PERIOD_FRAMES);
}

static UInt32 latencyFrames(AudioObjectPropertyScope scope) {
    return (scope == kAudioObjectPropertyScopeInput) ? kDevicePathFrames : leadFrames() + kDevicePathFrames;
}

static UInt32 safetyFrames(AudioObjectPropertyScope scope) {
    return (scope == kAudioObjectPropertyScopeInput) ? leadFrames() + 2u * X1E_AUDIO_PERIOD_FRAMES
                                                     : X1E_AUDIO_PERIOD_FRAMES;
}

/* Host time of sample 0 on the clock CoreAudio sees. */
static uint64_t clockAnchor(void) {
    const uint64_t anchor = gControl->out_anchor_host;
    const uint64_t lead   = (uint64_t)((Float64)leadFrames() * gHostTicksPerFrame);
    return (anchor > lead) ? anchor - lead : 0ULL;
}

static Float32 toDb(Float32 scalar) {
    const Float32 s = scalar < 0.0f ? 0.0f : (scalar > 1.0f ? 1.0f : scalar);
    const Float32 r = 1.0f - s;
    return kMinDb * r * r;
}

static Float32 toScalar(Float32 db) {
    if (db <= kMinDb) return 0.0f;
    if (db >= 0.0f)   return 1.0f;
    return 1.0f - sqrtf(db / kMinDb);
}

static Float32 outputGain(void) {
    if (gMuted || gVolume <= 0.0f) return 0.0f;
    return powf(10.0f, toDb(gVolume) / 20.0f);
}

static Float32 inputGain(void) {
    if (gInMuted || gInVolume <= 0.0f) return 0.0f;
    return powf(10.0f, toDb(gInVolume) / 20.0f);
}

#define REPLY(type, value)                                                    \
    do {                                                                      \
        if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
        *(type *)outData = (value);                                           \
        *outDataSize = (UInt32)sizeof(type);                                  \
        return 0;                                                             \
    } while (0)

#define REPLY_STR(text) REPLY(CFStringRef, CFSTR(text))

/* ---- IUnknown ----------------------------------------------------------- */

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out);

static ULONG AddRef(void *self) {
    (void)self;
    return atomic_fetch_add(&gRefs, 1) + 1;
}

static ULONG Release(void *self) {
    (void)self;
    UInt32 r = atomic_load(&gRefs);
    if (r) r = atomic_fetch_sub(&gRefs, 1) - 1;
    return r;
}

/* ---- Plug-in lifecycle -------------------------------------------------- */

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    (void)d;
    gHost = host;
    pthread_mutex_lock(&gLock);
    const int rc = connectService();
    pthread_mutex_unlock(&gLock);
    os_log(OS_LOG_DEFAULT, "X1EAudioHAL: Initialize done (service %{public}s)", rc == 0 ? "connected" : "deferred");
    return 0;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                             const AudioServerPlugInClientInfo *c, AudioObjectID *o) {
    (void)d; (void)desc; (void)c; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o) {
    (void)d; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c;
    return 0;
}

static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                   const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c;
    return 0;
}

static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o,
                                                 UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o,
                                               UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

/* ---- Properties --------------------------------------------------------- */

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData);

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                    UInt32 *size) {
    UInt8  scratch[1024];
    UInt32 written = 0;
    OSStatus r = GetPropertyData(d, o, pid, a, qs, q, sizeof(scratch), &written, scratch);
    if (r == 0) *size = written;
    return r;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                           const AudioObjectPropertyAddress *a) {
    UInt32 size = 0;
    return GetPropertyDataSize(d, o, pid, a, 0, NULL, &size) == 0;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                   const AudioObjectPropertyAddress *a, Boolean *out) {
    *out = ((o == kOutVolume || o == kInVolume) &&
            (a->mSelector == kAudioLevelControlPropertyScalarValue ||
             a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           ((o == kOutMute || o == kInMute) && a->mSelector == kAudioBooleanControlPropertyValue) ||
           ((o == kOutStream || o == kInStream) &&
            (a->mSelector == kAudioStreamPropertyVirtualFormat ||
             a->mSelector == kAudioStreamPropertyPhysicalFormat ||
             a->mSelector == kAudioStreamPropertyIsActive)) ||
           (o == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 size, const void *data) {
    (void)d; (void)pid; (void)qs; (void)q;
    if ((o == kOutVolume || o == kInVolume) && size >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)data;
        if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            v = toScalar(v);
        } else if (a->mSelector != kAudioLevelControlPropertyScalarValue) {
            return kAudioHardwareUnknownPropertyError;
        }
        const Float32 clamped = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        Float32 *slot = (o == kOutVolume) ? &gVolume : &gInVolume;
        const Boolean changedVal = (clamped != *slot);
        *slot = clamped;
        if (o == kOutVolume && gControl) {
            X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
            diag->volume_milli = (uint32_t)(gVolume * 1000.0f);
            diag->volume_sets += 1;
        }
        if (changedVal && gHost) {
            AudioObjectPropertyAddress changed[2] = {
                {kAudioLevelControlPropertyScalarValue,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}
            };
            gHost->PropertiesChanged(gHost, o, 2, changed);
        }
        return 0;
    }
    if ((o == kOutMute || o == kInMute) && a->mSelector == kAudioBooleanControlPropertyValue && size >= sizeof(UInt32)) {
        const Boolean newMuted = (*(const UInt32 *)data) != 0;
        Boolean *slot = (o == kOutMute) ? &gMuted : &gInMuted;
        const Boolean changedVal = (newMuted != *slot);
        *slot = newMuted;
        if (changedVal && gHost) {
            AudioObjectPropertyAddress changed = {
                kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
            };
            gHost->PropertiesChanged(gHost, o, 1, &changed);
        }
        return 0;
    }
    if ((o == kOutStream || o == kInStream) &&
        (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)data;
        const UInt32 expectCh = (o == kOutStream) ? X1E_AUDIO_OUT_CHANNELS : X1E_AUDIO_IN_CHANNELS;
        return (size >= sizeof(*f) && f->mSampleRate == kRate && f->mChannelsPerFrame == expectCh)
                   ? 0
                   : kAudioDeviceUnsupportedFormatError;
    }
    if ((o == kOutStream || o == kInStream) && a->mSelector == kAudioStreamPropertyIsActive) {
        return size >= sizeof(UInt32) ? 0 : kAudioHardwareBadPropertySizeError;
    }
    if (o == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        return (size >= sizeof(Float64) && *(const Float64 *)data == kRate) ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static UInt32 ownedObjects(AudioObjectID o, AudioObjectPropertyScope scope, AudioObjectID *list) {
    UInt32 n = 0;
    if (o == kPlugIn) {
        list[n++] = kDevice;
    } else if (o == kDevice) {
        if (scope != kAudioObjectPropertyScopeInput)  list[n++] = kOutStream;
        if (scope != kAudioObjectPropertyScopeOutput) list[n++] = kInStream;
        if (scope != kAudioObjectPropertyScopeInput) {
            list[n++] = kOutVolume;
            list[n++] = kOutMute;
        }
        if (scope != kAudioObjectPropertyScopeOutput) {
            list[n++] = kInVolume;
            list[n++] = kInMute;
        }
    }
    return n;
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)d; (void)pid;
    const AudioObjectPropertySelector s = a->mSelector;

    if (o <= kInMute &&
        (s == kAudioObjectPropertyCustomPropertyInfoList ||
         (o == kPlugIn && (s == kAudioPlugInPropertyBoxList || s == kAudioPlugInPropertyClockDeviceList)))) {
        *outDataSize = 0;
        return 0;
    }

    switch (o) {
    case kPlugIn:
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer:     REPLY_STR("X1E AudioReach");
        case kAudioPlugInPropertyResourceBundle:   REPLY_STR("");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            if (inDataSize < sizeof(AudioObjectID)) { *outDataSize = 0; return 0; }
            ((AudioObjectID *)outData)[0] = kDevice;
            *outDataSize = (UInt32)sizeof(AudioObjectID);
            return 0;
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = (qs >= sizeof(CFStringRef) && q) ? *(const CFStringRef *)q : NULL;
            REPLY(AudioObjectID,
                  (uid && CFStringCompare(uid, CFSTR(kDeviceUID), 0) == kCFCompareEqualTo)
                      ? kDevice : kAudioObjectUnknown);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }

    case kDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass:                  REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:                      REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner:                      REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName:                       REPLY_STR("Yoga Slim 7x Audio");
        case kAudioObjectPropertyManufacturer:               REPLY_STR("Qualcomm AudioReach");
        case kAudioDevicePropertyDeviceUID:                  REPLY_STR(kDeviceUID);
        case kAudioDevicePropertyModelUID:                   REPLY_STR(kModelUID);
        case kAudioObjectPropertyModelName:                  REPLY_STR("Yoga Slim 7x Built-in Audio");
        case kAudioObjectPropertySerialNumber:               REPLY_STR("X1E80100-01");
        case kAudioObjectPropertyFirmwareVersion:            REPLY_STR("1.0");
        case kAudioObjectPropertyIdentify:                   REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName:                REPLY_STR("");
        case kAudioDevicePropertyTransportType:              REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices:             REPLY(AudioObjectID, kDevice);
        case kAudioDevicePropertyClockDomain:                REPLY(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive:              REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning:            REPLY(UInt32, gIoUsers > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:   REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 1);
        case kAudioDevicePropertyLatency:                    REPLY(UInt32, latencyFrames(a->mScope));
        case kAudioDevicePropertySafetyOffset:               REPLY(UInt32, safetyFrames(a->mScope));
        case kAudioDevicePropertyNominalSampleRate:          REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = {kRate, kRate};
            REPLY(AudioValueRange, r);
        }
        case kAudioDevicePropertyIsHidden:                   REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod:        REPLY(UInt32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable:              REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm:             REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2u * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1u;
            ((UInt32 *)outData)[1] = 2u;
            *outDataSize = (UInt32)(2u * sizeof(UInt32));
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 ch = (a->mScope == kAudioObjectPropertyScopeInput)
                                  ? X1E_AUDIO_IN_CHANNELS : X1E_AUDIO_OUT_CHANNELS;
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                          ch * sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = ch;
            l->mChannelDescriptions[0].mChannelLabel = (ch == 1u) ? kAudioChannelLabel_Mono : kAudioChannelLabel_Left;
            if (ch >= 2u) l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList: {
            AudioObjectID list[6];
            UInt32 n = ownedObjects(kDevice, a->mScope, list), out = 0;
            for (UInt32 i = 0; i < n; ++i) {
                const Boolean isCtrl = (list[i] == kOutVolume || list[i] == kOutMute || list[i] == kInVolume || list[i] == kInMute);
                if (s == kAudioDevicePropertyStreams && isCtrl) continue;
                if (s == kAudioObjectPropertyControlList && !isCtrl) continue;
                if ((out + 1u) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UInt32)sizeof(AudioObjectID);
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }

    case kOutStream:
    case kInStream: {
        const UInt32 ch = (o == kOutStream) ? X1E_AUDIO_OUT_CHANNELS : X1E_AUDIO_IN_CHANNELS;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyName:
            if (o == kOutStream) REPLY_STR("Yoga Slim 7x Speakers");
            REPLY_STR("Yoga Slim 7x Microphones");
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioStreamPropertyIsActive:         REPLY(UInt32, 1);
        case kAudioStreamPropertyDirection:        REPLY(UInt32, o == kInStream ? 1u : 0u);
        case kAudioStreamPropertyTerminalType:
            REPLY(UInt32, o == kOutStream ? kAudioStreamTerminalTypeSpeaker : kAudioStreamTerminalTypeMicrophone);
        case kAudioStreamPropertyStartingChannel:  REPLY(UInt32, 1);
        case kAudioStreamPropertyLatency:          REPLY(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:   REPLY(AudioStreamBasicDescription, makeFormat(ch));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r = {makeFormat(ch), {kRate, kRate}};
            REPLY(AudioStreamRangedDescription, r);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    case kOutVolume:
    case kInVolume: {
        const Float32 curVol = (o == kOutVolume) ? gVolume : gInVolume;
        const AudioObjectPropertyScope cScope =
            (o == kOutVolume) ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioControlPropertyScope:           REPLY(AudioObjectPropertyScope, cScope);
        case kAudioControlPropertyElement:         REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue:  REPLY(Float32, curVol);
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(curVol));
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = {kMinDb, 0.0};
            REPLY(AudioValueRange, r);
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toDb(*(Float32 *)outData);
            *outDataSize = (UInt32)sizeof(Float32);
            return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toScalar(*(Float32 *)outData);
            *outDataSize = (UInt32)sizeof(Float32);
            return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    case kOutMute:
    case kInMute: {
        const Boolean curMuted = (o == kOutMute) ? gMuted : gInMuted;
        const AudioObjectPropertyScope cScope =
            (o == kOutMute) ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioControlPropertyScope:           REPLY(AudioObjectPropertyScope, cScope);
        case kAudioControlPropertyElement:         REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue:    REPLY(UInt32, curMuted ? 1u : 0u);
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    default:
        return kAudioHardwareBadObjectError;
    }
}

/* ---- IO lifecycle & realtime mix/capture -------------------------------- */

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    OSStatus r = 0;
    if (gIoUsers == 0) {
        if (connectService() != 0 || !gControl) {
            r = kAudioHardwareNotRunningError;
        } else {
            const uint32_t st = gControl->state;
            if (st & X1EAudioOutputReady) (void)callSel(X1EAudioStartOutput);
            if (st & X1EAudioInputReady)  (void)callSel(X1EAudioStartInput);
            const uint64_t host   = mach_absolute_time();
            const uint64_t anchor = clockAnchor();
            gZeroOrigin = (host > anchor && gHostTicksPerFrame > 0.0)
                              ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame)
                              : 0ULL;
            gZeroSeed++;
        }
    }
    if (r == 0) gIoUsers++;
    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gIoUsers > 0 && --gIoUsers == 0) {
        (void)callSel(X1EAudioStopOutput);
        (void)callSel(X1EAudioStopInput);
    }
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)d; (void)o; (void)client;
    if (!gControl || gHostTicksPerFrame <= 0.0) return kAudioHardwareNotRunningError;
    const uint64_t anchor = clockAnchor();
    const uint64_t now    = mach_absolute_time();
    const Float64  period = gHostTicksPerFrame * (Float64)kZeroPeriod;
    const uint64_t origin = anchor + (uint64_t)((Float64)gZeroOrigin * gHostTicksPerFrame);
    const uint64_t wraps  = (now > origin) ? (uint64_t)((Float64)(now - origin) / period) : 0ULL;
    *sampleTime = (Float64)(gZeroOrigin + wraps * (uint64_t)kZeroPeriod);
    *hostTime   = origin + (uint64_t)((Float64)wraps * period);
    *seed       = 1ULL + gZeroSeed;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                  UInt32 op, Boolean *will, Boolean *inPlace) {
    (void)d; (void)o; (void)client;
    *will    = (op == kAudioServerPlugInIOOperationWriteMix ||
                op == kAudioServerPlugInIOOperationReadInput);
    *inPlace = true;
    return 0;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

static inline int16_t floatToS16(Float32 v) {
    v *= 32767.0f;
    if (v >  32767.0f) return  32767;
    if (v < -32768.0f) return -32768;
    return (int16_t)v;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectID stream,
                              UInt32 client, UInt32 op, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo *info, void *mainBuf, void *secBuf) {
    (void)d; (void)o; (void)client; (void)secBuf;
    if (!gControl || !mainBuf) return 0;

    X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
    if (op == kAudioServerPlugInIOOperationWriteMix && stream == kOutStream && gOut) {
        const Float32 *src = (const Float32 *)mainBuf;
        uint64_t t = (uint64_t)info->mOutputTime.mSampleTime;
        const Float32 g = outputGain();
        Float32 peak = 0.0f;
        for (UInt32 i = 0; i < frames; ++i, ++t) {
            const Float32 l = src[2u * i]      * g;
            const Float32 r = src[2u * i + 1u] * g;
            const Float32 al = fabsf(l), ar = fabsf(r);
            if (al > peak) peak = al;
            if (ar > peak) peak = ar;
            int16_t *dst = gOut + 2u * (t % X1E_AUDIO_RING_FRAMES);
            dst[0] = floatToS16((Float32)dst[0] / 32767.0f + l);
            dst[1] = floatToS16((Float32)dst[1] / 32767.0f + r);
        }
        const uint32_t pk = (uint32_t)(fminf(peak, 1.0f) * 32767.0f);
        if (pk > diag->mix_peak) diag->mix_peak = pk;
        diag->writes += 1;
        diag->frames_total += frames;
        if (t > gControl->out_written) gControl->out_written = t;
        gControl->out_written_host = mach_absolute_time();
    } else if (op == kAudioServerPlugInIOOperationReadInput && stream == kInStream && gIn) {
        Float32 *dst = (Float32 *)mainBuf;
        uint64_t t = (uint64_t)info->mInputTime.mSampleTime;
        const uint64_t written = gControl->in_written;
        const Float32 ig = inputGain();
        const uint64_t lead = leadFrames();
        if (t + frames > written + lead) diag->in_misses += 1;
        for (UInt32 i = 0; i < frames; ++i, ++t) {
            if (t >= lead && t - lead < written) {
                const int16_t *src = gIn + 2u * ((t - lead) % X1E_AUDIO_RING_FRAMES);
                dst[2u * i]      = ((Float32)src[0] / 32768.0f) * ig;
                dst[2u * i + 1u] = ((Float32)src[1] / 32768.0f) * ig;
            } else {
                dst[2u * i]      = 0.0f;
                dst[2u * i + 1u] = 0.0f;
            }
        }
    }
    return 0;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                               UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

/* ---- COM vtable & factory ----------------------------------------------- */

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out) {
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        AddRef(self);
        *out = &gInterfacePtr;
        r = S_OK;
    }
    CFRelease(requested);
    return r;
}

__attribute__((visibility("default")))
void *X1EAudio_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    if (gHostTicksPerFrame <= 0.0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        gHostTicksPerFrame = (1e9 / kRate) * (Float64)tb.denom / (Float64)tb.numer;
    }
    return &gInterfacePtr;
}
