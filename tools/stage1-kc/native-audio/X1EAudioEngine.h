// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAudioEngine.h — Native AudioReach + SoundWire v2.0 (4x WSA884x) + VA DMIC + CoreAudio HAL bridge
// for Lenovo Yoga Slim 7x (Qualcomm X1E80100) on bare-metal macOS 27.
//
// Provenance (all BSD-2-Clause-Patent):
//   - GPR / AudioReach protocol & period pump architecture: UniXNU-sheng (AudioProbe.cpp)
//   - Apps SMMU pass-through stream planner: UniXNU-sheng (SmmuBypass.h)
//   - IOService/IOUserClient shared-ring HAL bridge: UniXNU-sheng (ShengAudioService.cpp)
//   - Hardware addresses, LPI pins, SoundWire port maps, and AudioReach subgraph IDs:
//     verified directly from live Lenovo Yoga Slim 7x devicetree and X1E80100-LENOVO-Yoga-Slim7x-tplg.bin.
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>
#include "X1EAudioPeriods.h"
#include "X1ESoundWireDout.h"
#include "X1ESpeakerRecovery.h"
#include "X1EWsaSupply.h"
#include "../native-display/X1EPlatformShared.h"
#include "../native-display/X1ESleepTrace.h"

extern "C" {
#include "X1EGpr.h"
#include "X1EAudioReach.h"
#include "X1EAudioAbi.h"
#include "QcomRpmh.h"
}

// Bridge callbacks implemented in X1EGopDisplay.cpp over the shared ADSP GLINK edge ("adsp_apps")
extern bool x1eAudioGlinkIsUp();
extern bool x1eAudioGlinkSend(const uint8_t *data, uint32_t len);
extern void x1eAudioGlinkPoll();

// Forward declarations for IOService / IOUserClient
class X1EAudio;
class X1EAudioUserClient;

namespace x1e_audio {

// ---- Yoga Slim 7x verified physical addresses ----
static constexpr uint64_t kAppsSmmuPhys   = 0x15000000ULL;
static constexpr uint32_t kAppsSmmuSize   = 0x00100000u;
// Stage-1 32-bit IOVA for AudioReach DMA buffer (16 MiB above FastRPC's 0x10000000, backed by normal XNU RAM)
static constexpr uint64_t kDspIovaBase32  = 0x11000000ULL;
static constexpr uint32_t kDspDmaBytes    = 128u * 1024u; // 64 KiB playback + 64 KiB capture
// AudioReach SMMU stream index 1 lives in bits [35:32] for ADSP 36-bit physical addressing
static constexpr uint64_t kDspDmaAddr     = (1ULL << 32) | kDspIovaBase32;

static constexpr uint64_t kCmdDbPhys      = 0x81C60000ULL;
static constexpr uint32_t kCmdDbSize      = 0x00020000u;
static constexpr uint64_t kRscDrv2Phys    = 0x17520000ULL;
static constexpr uint32_t kRscSize        = 0x00010000u;
static constexpr uint32_t kRscTcsOff      = 0x00000D00u;

static constexpr uint64_t kLpiTlmmPhys    = 0x06E80000ULL;
static constexpr uint32_t kLpiTlmmSize    = 0x00020000u;
static constexpr uint64_t kLpassCcPhys    = 0x06B6C000ULL;
static constexpr uint64_t kWsa0MacroPhys  = 0x06B00000ULL;
static constexpr uint64_t kWsa0SwrPhys    = 0x06B10000ULL;
static constexpr uint64_t kWsa2MacroPhys  = 0x06AA0000ULL;
static constexpr uint64_t kWsa2SwrPhys    = 0x06AB0000ULL;
static constexpr uint64_t kTxMacroPhys    = 0x06AE0000ULL;
static constexpr uint64_t kVaMacroPhys    = 0x06D44000ULL;

static constexpr uint32_t kGprPort        = 0x2001u;
static constexpr uint32_t kRate           = X1E_AUDIO_RATE;
static constexpr uint32_t kOutCh          = X1E_AUDIO_OUT_CHANNELS;
static constexpr uint32_t kInCh           = X1E_AUDIO_IN_CHANNELS;
static constexpr uint32_t kPeriodFrames   = X1E_AUDIO_PERIOD_FRAMES;   // 480 (10 ms)
static constexpr uint32_t kOutPeriodBytes = kPeriodFrames * kOutCh * 2u; // 1920 bytes (HAL stereo)
static constexpr uint32_t kDspOutCh       = 4u;                          // 4-ch WSA_CODEC_DMA_RX_0 (WSA0 L/L + WSA2 R/R)
static constexpr uint32_t kDspOutPeriodBytes = kPeriodFrames * kDspOutCh * 2u; // 3840 bytes (8 slots = 30720 B < 64 KiB)
static constexpr uint32_t kInPeriodBytes  = kPeriodFrames * kInCh * 2u;  // 1920 bytes
static constexpr uint32_t kRingFrames     = X1E_AUDIO_RING_FRAMES;     // 65536
static constexpr uint32_t kSlots          = 8u;
static constexpr uint32_t kCapOffset      = 64u * 1024u;
static constexpr uint32_t kInFlight       = 4u;
static constexpr uint32_t kLeadFrames     = 12u * kPeriodFrames; // 120 ms lead

// Safe low-amplitude 750 Hz sine table (max ~-24 dBFS = 2048/32767) for optional test tone
static const int16_t kSafeSine64[64] = {
       0,  201,  400,  594,  784,  965, 1138, 1299, 1448, 1583, 1703, 1806, 1892, 1960, 2009, 2038,
    2048, 2038, 2009, 1960, 1892, 1806, 1703, 1583, 1448, 1299, 1138,  965,  784,  594,  400,  201,
       0, -201, -400, -594, -784, -965,-1138,-1299,-1448,-1583,-1703,-1806,-1892,-1960,-2009,-2038,
   -2048,-2038,-2009,-1960,-1892,-1806,-1703,-1583,-1448,-1299,-1138, -965, -784, -594, -400, -201
};

struct MmioMap {
    IOMemoryMap *map = nullptr;
    uintptr_t va = 0;
    bool open(uint64_t phys, uint32_t len, IOOptionBits cache = kIOMapInhibitCache) {
        if (map) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, len);
        if (!mem) return false;
        map = mem->map(cache);
        mem->release();
        if (!map) return false;
        va = static_cast<uintptr_t>(map->getVirtualAddress());
        return va != 0;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = 0;
    }
};

static inline uint32_t rd32(uintptr_t base, uint32_t off)
{
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void wr32(uintptr_t base, uint32_t off, uint32_t v)
{
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void cacheClean(const void *p, uint32_t n)
{
    const uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~63ULL;
    const uintptr_t e = reinterpret_cast<uintptr_t>(p) + n;
    for (uintptr_t x = a; x < e; x += 64u)
        __asm__ volatile("dc cvac, %0" :: "r"(x) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void cacheInvalidate(const void *p, uint32_t n)
{
    const uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~63ULL;
    const uintptr_t e = reinterpret_cast<uintptr_t>(p) + n;
    for (uintptr_t x = a; x < e; x += 64u)
        __asm__ volatile("dc civac, %0" :: "r"(x) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// Forward declaration; implemented after EngineState using X1EFastRpcStd.h-proven Stage-1 SMMU mapping
static int setupSmmuAndDma();

// ---- SoundWire v2.0 Master helper (adapted from BSD-2-Clause-Patent UniXNU-sheng AudioProbe.cpp) ----
struct SwrMaster {
    MmioMap mmio;
    uint8_t cmdId = 0;
    uint32_t version = 0;
    uint32_t linkStatus = 0;
    uint32_t devStatus = 0;
    uint32_t slaveCount = 0;
    uint64_t devId[4] = {};
    uint64_t devIdByNum[12] = {};
    uint32_t rdTimeouts = 0;

    static uint32_t packCmd(uint8_t data, uint8_t dev, uint8_t id, uint16_t reg) {
        return (uint32_t)reg | ((uint32_t)id << 16) | ((uint32_t)dev << 20) | ((uint32_t)data << 24);
    }
    uint8_t nextId() { cmdId = (cmdId < 14u) ? (uint8_t)(cmdId + 1u) : 0u; return cmdId; }

    bool writeReg(uint8_t dev, uint16_t reg, uint8_t val) {
        if (!mmio.va) return false;
        for (unsigned i = 0; i < 100 && (((rd32(mmio.va, 0x5050u) >> 8) & 0x1Fu) >= 8u); ++i)
            IODelay(50);
        if (((rd32(mmio.va, 0x5050u) >> 8) & 0x1Fu) >= 8u)
            return false;
        wr32(mmio.va, 0x5020u, packCmd(val, dev, nextId(), reg));
        return true;
    }

    bool readReg(uint8_t dev, uint16_t reg, uint8_t *out) {
        if (!mmio.va || !out) return false;
        const uint8_t id = nextId();
        wr32(mmio.va, 0x5024u, packCmd(1u, dev, id, reg));
        for (unsigned i = 0; i < 200; ++i) {
            if ((rd32(mmio.va, 0x5050u) >> 16) & 0x1Fu) {
                const uint32_t v = rd32(mmio.va, 0x5040u);
                if (((v >> 8) & 0xFu) == id) {
                    *out = (uint8_t)(v & 0xFFu);
                    return true;
                }
                wr32(mmio.va, 0x308u, 1u);
                break;
            }
            IODelay(50);
        }
        rdTimeouts++;
        return false;
    }

    bool updateReg(uint8_t dev, uint16_t reg, uint8_t mask, uint8_t val) {
        uint8_t cur = 0;
        if (!readReg(dev, reg, &cur)) return false;
        return writeReg(dev, reg, (uint8_t)((cur & ~mask) | (val & mask)));
    }

    bool bringUp(uint64_t phys) {
        if (!mmio.open(phys, 0x10000u)) return false;
        const uintptr_t m = mmio.va;
        version = rd32(m, 0x00u);
        if ((version >> 24) != 2u) return false;
        wr32(m, 0x008u, 1u); // soft reset
        IOSleep(2);
        wr32(m, 0x101Cu, (1u << 3) | 7u); // 50x16 frame
        wr32(m, 0x500u, 1u);              // auto enum
        wr32(m, 0x1048u, (rd32(m, 0x1048u) & ~(0x1Fu << 17)) | (0x1Fu << 17));
        wr32(m, 0x018u, 1u);              // EE = CPU
        wr32(m, 0x5060u, 1u);             // clock start
        wr32(m, 0x314u, 7u | (1u << 31)); // 7 retries
        wr32(m, 0x004u, 1u);
        wr32(m, 0x004u, 2u);
        wr32(m, 0x5008u, 0xFFFFFFFFu);
        wr32(m, 0x5004u, 0x1FFFFu);
        wr32(m, 0x004u, 3u);
        for (unsigned i = 0; i < 300 && !(rd32(m, 0x5064u) & 1u); ++i)
            IOSleep(1);
        linkStatus = rd32(m, 0x5064u);
        devStatus = 0;
        for (unsigned i = 0; i < 150; ++i) {
            devStatus = rd32(m, 0x1090u);
            if (devStatus & 0x3FFFCu) {
                IOSleep(15); // allow second WSA884x on same bus to enumerate
                devStatus = rd32(m, 0x1090u);
                break;
            }
            IOSleep(5);
        }
        slaveCount = 0;
        memset(devId, 0, sizeof(devId));
        memset(devIdByNum, 0, sizeof(devIdByNum));
        for (unsigned d = 1; d <= 11 && slaveCount < 4u; ++d) {
            if (((devStatus >> (d * 2u)) & 3u) == 1u) {
                uint32_t lo = rd32(m, 0x530u + d * 8u);
                uint32_t hi = rd32(m, 0x534u + d * 8u);
                const uint64_t id = (uint64_t)lo | ((uint64_t)hi << 32);
                devId[slaveCount++] = id;
                devIdByNum[d] = id;
            }
        }
        return (linkStatus & 1u) != 0u;
    }

    uint32_t bankSwitches = 0;

    // Atomic SoundWire v2.0 Broadcast Bank Switch (dev=0x0F, cmd_id=0x0F, reg=0x70/0x60, data=0x0F)
    bool bankSwitch() {
        if (!mmio.va) return false;
        const uint32_t curr = rd32(mmio.va, 0x104Cu) & 1u;
        const uint32_t next = curr ^ 1u;
        const uint32_t frameReg = next ? 0x105Cu : 0x101Cu;
        wr32(mmio.va, frameReg, (rd32(mmio.va, frameReg) & ~0xFFu) | 0x0Fu); // 50 rows x 16 cols
        wr32(mmio.va, 0x5008u, 1u << 10); // clear SPECIAL_CMD_ID_FINISHED
        for (unsigned i = 0; i < 100 && (((rd32(mmio.va, 0x5050u) >> 8) & 0x1Fu) >= 8u); ++i)
            IODelay(50);
        if (((rd32(mmio.va, 0x5050u) >> 8) & 0x1Fu) >= 8u)
            return false;
        const uint32_t cmd = next ? 0x0FFF0070u : 0x0FFF0060u;
        wr32(mmio.va, 0x5020u, cmd);
        bool ok = false;
        for (unsigned i = 0; i < 400; ++i) {
            const bool fifoEmpty = (((rd32(mmio.va, 0x5050u) >> 8) & 0x1Fu) == 0u);
            const bool bankFlipped = ((rd32(mmio.va, 0x104Cu) & 1u) == next);
            const bool doneIrq = ((rd32(mmio.va, 0x5000u) & (1u << 10)) != 0u);
            if (fifoEmpty && (bankFlipped || doneIrq)) {
                ok = true;
                break;
            }
            IODelay(100);
        }
        wr32(mmio.va, 0x5008u, 1u << 10);
        if (ok) bankSwitches++;
        return ok;
    }

    // Configure SoundWire v2.0 Master DOUT port (1-based) in specified bank using Yoga Slim 7x DT parameters
    void configPortBank(uint32_t portIdx1Based, uint32_t bank, uint32_t portCtrlVal,
                        uint8_t blockCtrl1, bool writeBlockCtrl1, uint8_t hctrl, uint8_t bpMode, bool writeHctrl) {
        if (!mmio.va || portIdx1Based == 0u || portIdx1Based > 13u) return;
        const uint32_t pbase = 0x1124u + 0x100u * (portIdx1Based - 1u);
        const uint32_t boff  = 0x40u * (bank & 1u);
        wr32(mmio.va, pbase + 0x00u + boff, portCtrlVal & 0x00FFFFFFu); // disable before updating
        wr32(mmio.va, pbase + 0x04u + boff, 0u);                        // LANE_CONTROL = 0 (never 1!)
        if (writeBlockCtrl1)
            wr32(mmio.va, pbase + 0x08u, (uint32_t)blockCtrl1);         // BLOCK_CTRL_1 (non-banked, Port 7 only)
        if (writeHctrl)
            wr32(mmio.va, pbase + 0x10u + boff, (uint32_t)hctrl);       // HCTRL (sdw-qcom.c: 0xF0 default, 0x88 Port 7)
        wr32(mmio.va, pbase + 0x14u + boff, (uint32_t)bpMode);          // BLOCK_CTRL3 (pack mode)
        wr32(mmio.va, pbase + 0x00u + boff, portCtrlVal);               // PORT_CTRL_BANK with en_chan[31:24]
    }
};

// ---- Audio engine state ----
struct EngineState {
    int32_t  bootMode = 0;       // from x1e-audio=N (0 = completely inert)
    volatile int32_t stage = 0;  // 0..70, negative = failed step
    volatile int32_t lastErr = 0;
    volatile uint32_t smmuMask = 0;
    volatile uint32_t prmMask = 0;
    volatile uint32_t prmStatus = 0;
    volatile uint32_t railMask = 0;
    volatile uint32_t memHandle = 0;
    volatile uint32_t graphSteps = 0;
    volatile uint32_t spkGraphOk = 0;
    volatile uint32_t micGraphOk = 0;
    volatile uint32_t spkRunning = 0;
    volatile uint32_t micRunning = 0;
    volatile uint32_t writeSent = 0;
    volatile uint32_t writeDone = 0;
    volatile uint32_t readSent = 0;
    volatile uint32_t readDone = 0;
    volatile int32_t  micPeak = 0;
    volatile int32_t  micMean = 0;
    volatile uint32_t micNonZero = 0;
    volatile uint32_t gprRxTotal = 0;
    volatile uint32_t lastGprOp = 0;
    volatile uint32_t lastGprSt = 0;
    volatile uint32_t halClients = 0;
    volatile uint32_t halWant = 0; // bit0=out, bit1=in
    volatile uint32_t ctrlReq = 0; // bit0=play tone, bit1=mic probe, bit2=mute/stop, bit3=sample amps
    volatile uint32_t stepReq = 0; // >=10: staged bring-up command
    volatile uint32_t chMask  = 0xFu; // 4-bit speaker mask: b0=L-W, b1=L-T, b2=R-W, b3=R-T
    // M3+: 系统睡眠停放、LDO 与 ADSP PRM 13路投票释放状态
    // sleepMode: 0=关闭, 1=停放+关LDO, 2=停放+关LDO+全撤13路PRM并醒后重拉LPASS/SWR
    volatile uint32_t sleepMode = 0u;
    volatile uint32_t parkReq = 0u;
    volatile uint32_t workerParked = 0u;
    volatile uint32_t suspended = 0u;
    volatile uint32_t railsOff = 0u;
    volatile uint32_t prmReleased = 0u;
    volatile uint64_t prmReleaseOk = 0;
    volatile uint64_t prmRestoreOk = 0;
    volatile uint64_t sleepOk = 0;
    volatile uint64_t wakeOk = 0;
    volatile uint64_t lastSleepMs = 0;
    volatile uint64_t lastWakeMs = 0;

    IOLock *lock = nullptr;
    // GPR RX answer ring (filled on GLINK poll thread, consumed on audio thread)
    static constexpr uint32_t kRxRing = 32u;
    X1EArAnswer rxRing[kRxRing];
    uint32_t rxHead = 0, rxTail = 0;
    uint32_t token = 100u;

    // Stage-1 APPS SMMU + normal-RAM contiguous DMA buffer (proven on X1E80100 by X1EFastRpcStd.h)
    bool smmuReady = false;
    uint32_t smmuBank = 0xFFFFFFFFu;
    IOBufferMemoryDescriptor *ptL1 = nullptr;
    IOBufferMemoryDescriptor *ptL2 = nullptr;
    IOBufferMemoryDescriptor *ptL3 = nullptr;
    IOBufferMemoryDescriptor *dmaMem = nullptr;
    uint8_t *dmaVa = nullptr;
    uint64_t dmaPa = 0;

    MmioMap lpiMap;
    MmioMap vaMap;
    MmioMap txMap;
    MmioMap wsa0Map;
    MmioMap wsa2Map;
    SwrMaster swr0;
    SwrMaster swr2;
    SoundWireTrial dout;
    uint32_t doutFailurePort = 0;
    uint32_t doutExpected = 0;
    uint32_t doutActual = 0;
    uint32_t nonzeroPeriods = 0;
    uint32_t ampState[4] = {};
    uint32_t ampDiag[4] = {}; // packed (otp<<24)|(err0<<16)|(err1<<8)|paStatus0
    uint8_t  ampOtpId[4] = {};
    uint8_t  ampSupply[4] = {}; // kWsaSupply*
    uint8_t  ampSupplyRaw[4] = {};
    bool     speakersActive = false;
    bool     outputFenced = false, outputRejected = false, badPlaybackPeriod = false;
    uint32_t diagValid = 0, sampleSeq = 0, paFault = 0, paUnknown = 0;
    bool ampsReady = false;
    SpeakerRecovery recovery;
    uint32_t paResets = 0, paChecks = 0, paLost = 0;
    uint32_t paAckPending = 0, paAckCount = 0, paAckLast = 0, paGuardFault = 0;
    uint32_t routeBoot = UINT32_MAX, routePre = 0, routeOn = 0, routeReady = 0, routeOff = 0;
    uint32_t irq0 = 0, irq1 = 0, sta1 = 0;
    uint32_t phaseAt = 0, fsmAt = 0, primed = 0;
    uint32_t paStarted = 0, paStartMask = 0, paStopMask = 0;
    thread_call_t doutWatchdog = nullptr;
    int32_t doutState = 0;
    uint64_t doutProgressMs = 0;
    uint32_t doutLastWrite = 0;

    // Shared memory buffers for CoreAudio HAL plugin
    IOBufferMemoryDescriptor *ctlDesc = nullptr;
    IOBufferMemoryDescriptor *outDesc = nullptr;
    IOBufferMemoryDescriptor *inDesc  = nullptr;
    X1EAudioControl *ctl = nullptr;
    int16_t *outRing = nullptr;
    int16_t *inRing  = nullptr;

    uint64_t anchorHost = 0;
    uint64_t ticksPerSec = 24000000ULL;
    uint64_t ticksPerFrameQ32 = 0;
    uint64_t playNext = 0;
    uint64_t capPos = 0, capAsked = 0;
    AudioPeriods<kSlots> playback;
    AudioPeriods<kSlots> capture;
    AudioProbes probes;
    uint32_t periodErrors = 0;
    bool toneMode = false;
    uint32_t tonePhase = 0;
};

static EngineState gEng;
static X1EAudio *gService = nullptr;

static inline uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static inline uint64_t framesNow()
{
    const uint64_t dt = mach_absolute_time() - gEng.anchorHost;
    const uint64_t tps = gEng.ticksPerSec ? gEng.ticksPerSec : 24000000ULL;
    return (dt / tps) * kRate + ((dt % tps) * kRate) / tps;
}

static bool programDout(bool restore)
{
    const uintptr_t bases[] = {gEng.swr0.mmio.va, gEng.swr2.mmio.va};
    return gEng.dout.program(restore,
        [&](uint32_t master, uint32_t offset) { return rd32(bases[master], offset); },
        [&](uint32_t master, uint32_t offset, uint32_t value) { wr32(bases[master], offset, value); });
}

static void restoreDout(thread_call_param_t, thread_call_param_t)
{
    const int32_t state = __atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE);
    if (state != 1 && state != -2)
        return;
    for (uint32_t attempt = 0; attempt < 3; ++attempt) {
        if (programDout(true)) {
            __atomic_store_n(&gEng.doutState, 0, __ATOMIC_RELEASE);
            return;
        }
    }
    __atomic_store_n(&gEng.doutState, -2, __ATOMIC_RELEASE);
    IOLog("X1EAudio: DOUT restore readback failed\n");
}

static void cancelDout()
{
    if (gEng.doutWatchdog)
        thread_call_cancel_wait(gEng.doutWatchdog);
    restoreDout(nullptr, nullptr);
    if (__atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE) != -2)
        __atomic_store_n(&gEng.doutState, 0, __ATOMIC_RELEASE);
}

static void sampleAmplifiers()
{
    if (!x1eAudioGlinkIsUp()) return;
    uint32_t diagMask = 0;
    for (unsigned master = 0; master < 2; ++master) {
        SwrMaster &bus = master ? gEng.swr2 : gEng.swr0;
        if (!bus.mmio.va) continue;
        const uint16_t bank = (rd32(bus.mmio.va, 0x104cu) & 1u) ? 0x10u : 0u;
        for (uint8_t dev = 1; dev <= 2; ++dev) {
            uint8_t enabled = 0, interval = 0, offset = 0, pa = 0, state = 0, wd = 0;
            uint8_t err0 = 0, err1 = 0, paSt0 = 0, otp0 = 0;
            const bool valid = bus.readReg(dev, 0x120u + bank, &enabled) &&
                bus.readReg(dev, 0x122u + bank, &interval) && bus.readReg(dev, 0x124u + bank, &offset) &&
                bus.readReg(dev, 0x3430u, &pa) && bus.readReg(dev, 0x3435u, &state) &&
                bus.readReg(dev, 0x348bu, &wd);

            bool diagOK = bus.readReg(dev, 0x3438u, &err0);
            if (!bus.readReg(dev, 0x3439u, &err1)) diagOK = false;
            if (!bus.readReg(dev, 0x3076u, &paSt0)) diagOK = false;
            if (!bus.readReg(dev, 0x3880u, &otp0)) diagOK = false;
            if (diagOK) diagMask |= 1u << (2u * master + dev - 1u);
            const uint32_t value = valid ? 0x80000000u | (uint32_t(state) << 16) |
                (uint32_t(offset) << 8) | ((interval == 7u) ? 8u : 0u) |
                ((wd & 1u) << 2) | ((pa & 1u) << 1) | (enabled & 1u) : 0u;
            const uint32_t diag = (uint32_t(otp0 & 0x0Fu) << 24) | (uint32_t(err0) << 16) |
                (uint32_t(err1) << 8) | uint32_t(paSt0);
            const unsigned idx = 2u * master + (dev - 1u);
            __atomic_store_n(&gEng.ampState[idx], value, __ATOMIC_RELEASE);
            __atomic_store_n(&gEng.ampDiag[idx], diag, __ATOMIC_RELEASE);
        }
    }

    __atomic_store_n(&gEng.diagValid, diagMask, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gEng.sampleSeq, 1u, __ATOMIC_RELEASE);
}

static void startDoutTrial()
{
    const int32_t state = __atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE);
    if (state == 1 || state == -2)
        return;
    if (!gEng.doutWatchdog)
        gEng.doutWatchdog = thread_call_allocate(restoreDout, nullptr);
    if (!gEng.doutWatchdog || gEng.stage != 70 || !gEng.spkGraphOk || !x1eAudioGlinkIsUp() ||
        !gEng.swr0.mmio.va || !gEng.swr2.mmio.va) {
        __atomic_store_n(&gEng.doutState, -1, __ATOMIC_RELEASE);
        return;
    }
    thread_call_cancel_wait(gEng.doutWatchdog);
    for (unsigned master = 0; master < 2; ++master) {
        const uintptr_t base = master ? gEng.swr2.mmio.va : gEng.swr0.mmio.va;
        if (!(rd32(base, 0x5064u) & 1u) || (rd32(base, 0x1090u) & 0x3cu) != 0x14u) {
            __atomic_store_n(&gEng.doutState, -1, __ATOMIC_RELEASE);
            return;
        }
    }
    const bool ok = programDout(false);
    const SoundWireMismatch failure = gEng.dout.failure;
    __atomic_store_n(&gEng.doutExpected, failure.expected, __ATOMIC_RELAXED);
    __atomic_store_n(&gEng.doutActual, failure.actual, __ATOMIC_RELAXED);
    __atomic_store_n(&gEng.doutFailurePort, (failure.master << 16) | failure.offset, __ATOMIC_RELEASE);
    __atomic_store_n(&gEng.doutState, 1, __ATOMIC_RELEASE);
    if (!ok) {
        restoreDout(nullptr, nullptr);
        if (__atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE) == 0)
            __atomic_store_n(&gEng.doutState, -3, __ATOMIC_RELEASE);
        return;
    }
    gEng.doutProgressMs = nowMs();
    gEng.doutLastWrite = gEng.writeDone;
    uint64_t deadline = 0;
    clock_interval_to_deadline(30000u, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gEng.doutWatchdog, deadline);
    if (!gEng.spkRunning && !gEng.micRunning)
        sampleAmplifiers();
}

// Called from X1EGopDisplay.cpp x1eAudioRecvCb whenever a packet arrives on adsp_apps
static inline void onGlinkRx(const uint8_t *data, uint32_t len)
{
    if (!gEng.lock || gEng.bootMode <= 0) return;
    X1EArAnswer a;
    if (x1e_ar_parse(data, len, &a) == X1EArBad) return;
    IOLockLock(gEng.lock);
    gEng.gprRxTotal = gEng.gprRxTotal + 1u;
    gEng.lastGprOp = a.opcode;
    gEng.lastGprSt = a.status;
    uint32_t next = (gEng.rxHead + 1u) % EngineState::kRxRing;
    if (next != gEng.rxTail) {
        gEng.rxRing[gEng.rxHead] = a;
        gEng.rxHead = next;
    }
    IOLockWakeup(gEng.lock, &gEng.rxHead, false);
    IOLockUnlock(gEng.lock);
}

static bool popAnswer(X1EArAnswer &out, uint32_t timeoutMs, uint32_t halSnapshot = UINT32_MAX)
{
    const uint64_t deadline = nowMs() + timeoutMs;
    for (;;) {
        IOLockLock(gEng.lock);
        if (gEng.rxTail != gEng.rxHead) {
            out = gEng.rxRing[gEng.rxTail];
            gEng.rxTail = (gEng.rxTail + 1u) % EngineState::kRxRing;
            IOLockUnlock(gEng.lock);
            return true;
        }
        IOLockUnlock(gEng.lock);
        x1eAudioGlinkPoll();
        IOLockLock(gEng.lock);
        if (gEng.rxTail != gEng.rxHead) {
            out = gEng.rxRing[gEng.rxTail];
            gEng.rxTail = (gEng.rxTail + 1u) % EngineState::kRxRing;
            IOLockUnlock(gEng.lock);
            return true;
        }
        const uint64_t now = nowMs();
        if (now >= deadline || (halSnapshot != UINT32_MAX &&
            (__atomic_load_n(&gEng.halWant, __ATOMIC_ACQUIRE) != halSnapshot ||
             __atomic_load_n(&gEng.ctrlReq, __ATOMIC_ACQUIRE) ||
             __atomic_load_n(&gEng.stepReq, __ATOMIC_ACQUIRE)))) {
            IOLockUnlock(gEng.lock);
            return false;
        }
        const uint32_t step = ((deadline - now) > 3ULL) ? 3u : (uint32_t)(deadline - now);
        uint64_t absDl = 0;
        clock_interval_to_deadline(step, kMillisecondScale, &absDl);
        IOLockSleepDeadline(gEng.lock, &gEng.rxHead, absDl, THREAD_ABORTSAFE);
        IOLockUnlock(gEng.lock);
    }
}

static bool handlePeriodAnswer(const X1EArAnswer &answer);

static bool sendCmdWait(const uint8_t *pkt, uint32_t len, uint32_t expectOp, uint32_t *outVal = nullptr)
{
    X1EGprPacket command{};
    if (x1e_gpr_decode(pkt, len, &command) != X1EGprOk || !x1eAudioGlinkSend(pkt, len)) return false;
    const uint64_t deadline = nowMs() + 1200ULL;
    while (nowMs() < deadline) {
        X1EArAnswer a;
        if (!popAnswer(a, 200u)) continue;
        if (handlePeriodAnswer(a) || a.token != command.token) continue;
        if (expectOp == X1E_AR_OP_MEM_MAP && a.opcode == X1E_AR_OP_MEM_MAP_DONE) {
            if (outVal) *outVal = a.handle;
            return a.handle != 0u;
        }
        if (expectOp == X1E_AR_OP_PRM_REQUEST && a.opcode == X1E_AR_OP_PRM_REQUEST_DONE) {
            if (outVal) *outVal = a.status;
            return a.status == 0u;
        }
        if (expectOp == X1E_AR_OP_PRM_RELEASE && a.opcode == X1E_AR_OP_PRM_RELEASE_DONE) {
            if (outVal) *outVal = a.status;
            return a.status == 0u;
        }
        if (a.opcode == X1E_GPR_OP_BASIC_RESULT && a.result_opcode == expectOp) {
            if (outVal) *outVal = a.status;
            return a.status == 0u;
        }
    }
    return false;
}

// ---- Step 30: PRM votes & clocks ----
static constexpr struct { uint32_t id; uint32_t bit; } kPrmClks[11] = {
    { 0x30Cu,  2u }, // TX_CORE_MCLK (DT 57)
    { 0x305u,  3u }, // WSA_CORE_MCLK
    { 0x306u,  4u }, // WSA_CORE_NPL_MCLK
    { 0x310u,  5u }, // WSA2_CORE_MCLK
    { 0x311u,  6u }, // WSA2_CORE_2X_MCLK
    { 0x307u,  7u }, // VA_CORE_MCLK
    { 0x308u,  8u }, // VA_CORE_2X_MCLK
    { 0x314u,  9u }, // WSA_CORE_TX_MCLK (DT 66 - Yoga Slim 7x WSA0 MCLK!)
    { 0x315u, 10u }, // WSA_CORE_TX_2X_MCLK (WSA0 2X / SoundWire!)
    { 0x316u, 11u }, // WSA2_CORE_TX_MCLK (DT 68 - Yoga Slim 7x WSA2 MCLK!)
    { 0x317u, 12u }, // WSA2_CORE_TX_2X_MCLK (WSA2 2X / SoundWire!)
};

static bool bringUpPrm()
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    uint32_t st = 0xFFu;
    uint32_t okMask = 0;

    if (sendCmdWait(pkt, x1e_ar_prm_vote(pkt, sizeof(pkt), X1E_AR_PRM_IID, ++gEng.token, X1E_AR_HW_MACRO, 1),
                    X1E_AR_OP_PRM_REQUEST, &st))
        okMask |= 1u << 0;
    gEng.prmStatus = (st & 0xFFu);

    st = 0xFFu;
    if (sendCmdWait(pkt, x1e_ar_prm_vote(pkt, sizeof(pkt), X1E_AR_PRM_IID, ++gEng.token, X1E_AR_HW_DCODEC, 1),
                    X1E_AR_OP_PRM_REQUEST, &st))
        okMask |= 1u << 1;
    gEng.prmStatus |= (st & 0xFFu) << 8;

    for (unsigned c = 0; c < 11u; ++c) {
        static const struct { uint32_t hz, attr; } tries[3] = {
            { 19200000u, 1u }, { 9600000u, 1u }, { 19200000u, 0u }
        };
        for (unsigned t = 0; t < 3u; ++t) {
            st = 0xFFu;
            if (sendCmdWait(pkt, x1e_ar_prm_clock(pkt, sizeof(pkt), X1E_AR_PRM_IID, ++gEng.token,
                                                  kPrmClks[c].id, tries[t].hz, tries[t].attr),
                            X1E_AR_OP_PRM_REQUEST, &st)) {
                okMask |= (1u << kPrmClks[c].bit);
                break;
            }
        }
    }
    gEng.prmMask = okMask;
    return (okMask & 0x3u) == 0x3u; // MACRO + DCODEC votes required for LPASS MMIO
}

/* 系统深睡逆序撤销全部 11 路 LPASS MCLK 与 HW_DCODEC/HW_MACRO 投票，释放 ADSP/XO/CX 锁死 */
static uint32_t releasePrm()
{
    uint32_t curMask = gEng.prmMask;
    if (curMask == 0u || !x1eAudioGlinkIsUp())
        return 0u;
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    uint32_t relMask = 0u;
    for (int c = 10; c >= 0; --c) {
        const uint32_t bit = 1u << kPrmClks[c].bit;
        if ((curMask & bit) == 0u) continue;
        uint32_t st = 0xFFu;
        if (sendCmdWait(pkt, x1e_ar_prm_clock(pkt, sizeof(pkt), X1E_AR_PRM_IID, ++gEng.token,
                                              kPrmClks[c].id, 0u, 0u),
                        X1E_AR_OP_PRM_RELEASE, &st)) {
            curMask &= ~bit;
            relMask |= bit;
        }
    }
    if (curMask & (1u << 1)) {
        uint32_t st = 0xFFu;
        if (sendCmdWait(pkt, x1e_ar_prm_vote(pkt, sizeof(pkt), X1E_AR_PRM_IID, ++gEng.token,
                                             X1E_AR_HW_DCODEC, 0),
                        X1E_AR_OP_PRM_RELEASE, &st)) {
            curMask &= ~(1u << 1);
            relMask |= (1u << 1);
        }
    }
    if (curMask & (1u << 0)) {
        uint32_t st = 0xFFu;
        if (sendCmdWait(pkt, x1e_ar_prm_vote(pkt, sizeof(pkt), X1E_AR_PRM_IID, ++gEng.token,
                                             X1E_AR_HW_MACRO, 0),
                        X1E_AR_OP_PRM_RELEASE, &st)) {
            curMask &= ~(1u << 0);
            relMask |= (1u << 0);
        }
    }
    gEng.prmMask = curMask;
    return relMask;
}

// ---- Step 40: LDO rails (ldob15=1.8V, ldob12=1.2V, ldob1=1.8V) via RPMh active TCS 2 ----
static void setWsaRailsPower(bool on)
{
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return;
    X1ERpmhLockGuard rpmhGuard;
    MmioMap dbMap, rscMap;
    if (dbMap.open(kCmdDbPhys, kCmdDbSize) && rscMap.open(kRscDrv2Phys, kRscSize)) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4u) {
            uint32_t w = rd32(dbMap.va, i);
            memcpy(db + i, &w, 4u);
        }
        const QcomRscLayout layout = qcom_rsc_layout(rd32(rscMap.va, 0u));
        auto sendRpmh = [&](uint32_t addr, uint32_t val) -> bool {
            constexpr unsigned kTcs = 2u;
            const uint32_t irqBit = 1u << kTcs;
            QcomRpmhWrite writes[16]{};
            const unsigned n = qcom_rpmh_active_request(&layout, kTcs, &addr, &val, 1u, writes, 16u);
            if (!n) return false;
            const uint32_t irqEn = rd32(rscMap.va, kRscTcsOff + 0u);
            if ((irqEn & irqBit) == 0u)
                wr32(rscMap.va, kRscTcsOff + 0u, irqEn | irqBit);
            wr32(rscMap.va, kRscTcsOff + layout.irq_clear, irqBit);
            for (unsigned i = 0; i < n; ++i)
                wr32(rscMap.va, kRscTcsOff + writes[i].offset, writes[i].value);
            bool done = false;
            for (unsigned t = 0; t < 500u; ++t) {
                if (rd32(rscMap.va, kRscTcsOff + layout.irq_status) & irqBit) {
                    done = true;
                    break;
                }
                IODelay(100);
            }
            const uint32_t irqStat = rd32(rscMap.va, kRscTcsOff + layout.irq_status);
            const unsigned m = qcom_rpmh_finish(&layout, kTcs, writes, 16u);
            for (unsigned i = 0; i < m; ++i)
                wr32(rscMap.va, kRscTcsOff + writes[i].offset, writes[i].value);
            if (!done) {
                IOLog("X1EAudio: RPMh TCS%u addr=0x%x val=%u timeout (irqSt=0x%x)\n",
                      kTcs, addr, val, irqStat);
            }
            return done;
        };
        static const struct { const char *name; uint32_t mv; uint32_t bit; } rails[3] = {
            { "ldob15", 1800u, 0u }, // WSA884x vdd-1p8
            { "ldob12", 1200u, 1u }, // WSA884x vdd-io
            { "ldob1",  1800u, 2u }, // VA Macro / DMIC vdd-micb (vreg_l1b_1p8 per Yoga Slim 7x DT)
        };
        for (unsigned r = 0; r < 3u; ++r) {
            QcomRpmhResource res;
            if (qcom_cmd_db_find(db, kCmdDbSize, rails[r].name, &res) == 0) {
                if (on) {
                    const bool okHpm = sendRpmh(res.address + 8u, 7u);           // HPM
                    const bool okMv  = sendRpmh(res.address + 0u, rails[r].mv);  // voltage mV
                    const bool okEn  = sendRpmh(res.address + 4u, 1u);           // enable
                    if (okHpm && okMv && okEn)
                        gEng.railMask |= (1u << rails[r].bit);
                } else {
                    (void)sendRpmh(res.address + 4u, 0u);     // disable
                    gEng.railMask &= ~(1u << rails[r].bit);
                }
            }
        }
        __atomic_store_n(&gEng.railsOff, on ? 0u : 1u, __ATOMIC_RELEASE);
    }
    rscMap.close();
    dbMap.close();
    IOFreeData(db, kCmdDbSize);
}

static void voteWsaRails()
{
    setWsaRailsPower(true);
}

// ---- Stage-1 APPS SMMU (0x15000000) + normal XNU RAM DMA buffer (no carveout writes!) ----
// Mirrors X1EFastRpcStd.h's hardware-verified APPS SMMU setup on Lenovo Yoga Slim 7x.
static int setupSmmuAndDma()
{
    if (gEng.smmuReady && gEng.dmaVa) return 0;

    if (!gEng.dmaMem) {
        gEng.dmaMem = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIOMemoryMapperNone),
            kDspDmaBytes, 4096u);
        if (!gEng.dmaMem) return -12;
        gEng.dmaVa = static_cast<uint8_t *>(gEng.dmaMem->getBytesNoCopy());
        IOByteCount segLen = 0;
        gEng.dmaPa = static_cast<uint64_t>(gEng.dmaMem->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone));
        if (!gEng.dmaVa || !gEng.dmaPa || (gEng.dmaPa & 0xFFFULL) != 0ULL || segLen < kDspDmaBytes) {
            IOLog("X1EAudio: DMA alloc invalid pa=0x%llx seg=%llu\n",
                  (unsigned long long)gEng.dmaPa, (unsigned long long)segLen);
            return -12;
        }
        memset(gEng.dmaVa, 0, kDspDmaBytes);
        cacheClean(gEng.dmaVa, kDspDmaBytes);
    }

    auto allocPt = [](IOBufferMemoryDescriptor *&desc, uint64_t *&va, uint64_t &pa) -> bool {
        if (!desc) {
            desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task,
                static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
                4096u, 0x0000000FFFFFF000ULL);
        }
        if (!desc) return false;
        va = reinterpret_cast<uint64_t *>(desc->getBytesNoCopy());
        pa = static_cast<uint64_t>(desc->getPhysicalAddress());
        if (!va || !pa) return false;
        memset(va, 0, 4096u);
        return true;
    };

    uint64_t *l1Va = nullptr, *l2Va = nullptr, *l3Va = nullptr;
    uint64_t l1Pa = 0, l2Pa = 0, l3Pa = 0;
    if (!allocPt(gEng.ptL1, l1Va, l1Pa) ||
        !allocPt(gEng.ptL2, l2Va, l2Pa) ||
        !allocPt(gEng.ptL3, l3Va, l3Pa)) {
        return -12;
    }

    // Map 32-bit IOVA 0x11000000..0x11020000 (32 x 4 KiB pages) -> gEng.dmaPa
    l1Va[0] = (l2Pa & ~0xFFFULL) | 0x3ULL;
    l2Va[kDspIovaBase32 >> 21] = (l3Pa & ~0xFFFULL) | 0x3ULL;
    for (uint32_t i = 0; i < (kDspDmaBytes / 4096u); ++i) {
        // 4K page: AttrIndx=0 (WB-RWA), AP=RW(01), SH=IS(11), AF=1, Page(11) => 0x743
        l3Va[i] = ((gEng.dmaPa + static_cast<uint64_t>(i) * 4096ULL) & ~0xFFFULL) | 0x743ULL;
    }
    cacheClean(l3Va, 4096u);
    cacheClean(l2Va, 4096u);
    cacheClean(l1Va, 4096u);

    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(kAppsSmmuPhys, kAppsSmmuSize, kIODirectionInOut);
    if (!md) return -13;
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    if (!map) return -14;

    const uintptr_t smmu = static_cast<uintptr_t>(map->getVirtualAddress());
    const uint32_t idr0 = rd32(smmu, 0x20u);
    const uint32_t idr1 = rd32(smmu, 0x24u);
    const uint32_t idr2 = rd32(smmu, 0x28u);
    const uint32_t groups = idr0 & 0xFFu;
    const uint32_t banks  = idr1 & 0xFFu;
    const uint32_t pages  = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t pgSz   = (idr1 & (1u << 31)) ? 65536u : 4096u;
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || groups == 0u || groups > 128u ||
        banks < 2u || banks > 128u || (uint64_t)(pages + banks) * pgSz > kAppsSmmuSize) {
        map->release();
        return -19;
    }

    // Track already-used Context Banks across USB / MDSS / FastRPC
    uint64_t usedBanks[2] = {0, 0};
    for (uint32_t i = 0; i < groups; ++i) {
        const uint32_t smr = rd32(smmu, 0x800u + 4u * i);
        const uint32_t s2cr = rd32(smmu, 0xC00u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        if ((s2cr & 0x30000u) == 0u) {
            const uint32_t b = s2cr & 0xFFu;
            if (b < banks) usedBanks[b / 64u] |= (1ULL << (b % 64u));
        }
    }

    uint32_t bank = 0xFFFFFFFFu;
    for (int b = static_cast<int>(banks) - 1; b >= 1; --b) {
        if ((usedBanks[b / 64] >> (b % 64)) & 1ULL) continue;
        const uint32_t cbOff = (pages + static_cast<uint32_t>(b)) * pgSz;
        if (rd32(smmu, cbOff + 0x00u) & 1u) continue;
        bank = static_cast<uint32_t>(b);
        break;
    }
    if (bank == 0xFFFFFFFFu) {
        map->release();
        return -28;
    }

    const uint32_t cbOff = (pages + bank) * pgSz;
    const uint32_t asid = bank & 0xFFu;
    wr32(smmu, 0x1800u + 4u * bank, 1u);                // CBA2R: VA64=1
    wr32(smmu, 0x1000u + 4u * bank, 0x0001F300u);       // CBAR: Stage-1 + S2 bypass
    wr32(smmu, cbOff + 0x00u, 0u);                      // SCTLR = 0
    wr32(smmu, cbOff + 0x38u, 0x000000FFu);             // MAIR0[0] = WB-RWA
    wr32(smmu, cbOff + 0x3Cu, 0u);                      // MAIR1 = 0
    wr32(smmu, cbOff + 0x10u, 0x00038001u);             // TCR2: PASIZE=36b, AS=1, SEP=111
    wr32(smmu, cbOff + 0x30u, 0x0080351Cu);             // TCR: T0SZ=28, WB-RWA, IS, 4K, EPD1=1
    wr32(smmu, cbOff + 0x20u, static_cast<uint32_t>(l1Pa & 0xFFFFFFFFu));
    wr32(smmu, cbOff + 0x24u, static_cast<uint32_t>(l1Pa >> 32) | (asid << 16));
    wr32(smmu, cbOff + 0x28u, 0u);
    wr32(smmu, cbOff + 0x2Cu, asid << 16);
    wr32(smmu, cbOff + 0x34u, 0u);
    wr32(smmu, cbOff + 0x58u, 0xFFFFFFFFu);             // Clear FSR
    wr32(smmu, cbOff + 0x618u, 0xFFFFFFFFu);            // TLBIALL
    wr32(smmu, cbOff + 0x7F0u, 0xFFFFFFFFu);            // TLBSYNC
    for (int i = 0; i < 1000 && (rd32(smmu, cbOff + 0x7F4u) & 1u); ++i) IODelay(1);
    wr32(smmu, cbOff + 0x00u, 0x00001027u);             // SCTLR: M=1, TRE=1, AFE=1, CFRE=1

    // Route AudioReach audio-cb@1 streams: {SID=0x1001, MASK=0x0080} (covers 0x1001 & 0x1081) and {SID=0x1061, MASK=0}
    const struct { uint16_t sid; uint16_t mask; } kStreams[2] = {
        { 0x1001u, 0x0080u },
        { 0x1061u, 0x0000u },
    };
    uint32_t smMask = 0u;
    for (uint32_t s = 0; s < 2u; ++s) {
        uint32_t slot = 0xFFFFFFFFu, freeSlot = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t smr = rd32(smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == 0xFFFFFFFFu) freeSlot = i;
                continue;
            }
            const uint16_t id = static_cast<uint16_t>(smr & 0x7FFFu);
            const uint16_t mk = static_cast<uint16_t>((smr >> 16) & 0x7FFFu);
            if (((id ^ kStreams[s].sid) & static_cast<uint16_t>(~(mk | kStreams[s].mask))) == 0u) {
                slot = i;
                break;
            }
        }
        if (slot == 0xFFFFFFFFu) slot = freeSlot;
        if (slot == 0xFFFFFFFFu) continue;
        wr32(smmu, 0xC00u + 4u * slot, bank & 0xFFu);
        wr32(smmu, 0x800u + 4u * slot, 0x80000000u | (static_cast<uint32_t>(kStreams[s].mask) << 16) | kStreams[s].sid);
        smMask |= (1u << s);
    }
    wr32(smmu, 0x68u, 0xFFFFFFFFu); // TLBIALLNSNH
    wr32(smmu, 0x70u, 0xFFFFFFFFu); // TLBGSYNC
    for (int i = 0; i < 1000 && (rd32(smmu, 0x74u) & 1u); ++i) IODelay(1);

    map->release();
    gEng.smmuBank = bank;
    gEng.smmuMask = smMask;
    gEng.smmuReady = (smMask != 0u);
    IOLog("X1EAudio: APPS SMMU Stage-1 CB[%u] ready (mask=0x%x dmaPa=0x%llx iova=0x%llx)\n",
          bank, smMask, (unsigned long long)gEng.dmaPa, (unsigned long long)kDspDmaAddr);
    return gEng.smmuReady ? 0 : -29;
}

// ---- Step 45-50: Split LPASS hardware helpers (safe staged bring-up) ----
// Speaker shutdown pins (active-low sd-n): low -> 10 ms -> high releases the WSA884x reset.
static void pulseSpeakerReset(uintptr_t lpi)
{
    wr32(lpi, 12u * 0x1000u + 4u, 0u);
    wr32(lpi, 13u * 0x1000u + 4u, 0u);
    IOSleep(10);
    wr32(lpi, 12u * 0x1000u + 4u, 2u);
    wr32(lpi, 13u * 0x1000u + 4u, 2u);
    IOSleep(15);
}

static void initLpiPins()
{
    if (!gEng.lpiMap.open(kLpiTlmmPhys, kLpiTlmmSize)) return;
    const uintptr_t lpi = gEng.lpiMap.va;

    auto cfgLpi = [&](uint32_t pin, uint32_t func, uint32_t drv, uint32_t pull, bool oe) {
        uint32_t v = (pull & 3u) | ((func & 0xFu) << 2) | ((drv & 7u) << 6) | (oe ? (1u << 9) : 0u);
        wr32(lpi, pin * 0x1000u, v);
    };
    // Verified from mainline pinctrl-sm8550-lpass-lpi.c + Yoga Slim 7x DT:
    //   gpio6..9  : func 1 = dmic1_clk, dmic1_data, dmic2_clk, dmic2_data (8mA -> drv=3)
    //   gpio10,11 : func 2 = wsa_swr_clk, wsa_swr_data (2mA -> drv=0, slew=1 at bits 16,18)
    //   gpio15,16 : func 2 = wsa2_swr_clk, wsa2_swr_data (2mA -> drv=0, slew=1 at bits 20,22)
    cfgLpi(6u, 1u, 3u, 0u, true);
    cfgLpi(7u, 1u, 3u, 0u, false);
    cfgLpi(8u, 1u, 3u, 0u, true);
    cfgLpi(9u, 1u, 3u, 0u, false);

    cfgLpi(10u, 2u, 0u, 0u, false);
    cfgLpi(11u, 2u, 0u, 2u, false);
    cfgLpi(15u, 2u, 0u, 0u, false);
    cfgLpi(16u, 2u, 0u, 2u, false);

    // Program LPI slew-rate control register (0x07250000 + 0xa000): slew-rate=1 for gpio10/11/15/16
    MmioMap slewMap;
    if (slewMap.open(0x07250000ULL, 0x10000u)) {
        uint32_t sr = rd32(slewMap.va, 0xA000u);
        sr = (sr & ~(0xFFu << 16)) | (1u << 16) | (1u << 18) | (1u << 20) | (1u << 22);
        wr32(slewMap.va, 0xA000u, sr);
        slewMap.close();
    }

    cfgLpi(12u, 0u, 7u, 0u, true);
    cfgLpi(13u, 0u, 7u, 0u, true);
    pulseSpeakerReset(lpi);
    gEng.stage = 42;
    IOLog("X1EAudio: LPI pins configured (DMIC func=1, WSA0/2 SWR func=2 + slew=1, sd-n high)\n");
}

static void initVaMacro()
{
    if (!gEng.vaMap.open(kVaMacroPhys, 0x1000u)) return;
    const uintptr_t va = gEng.vaMap.va;
    wr32(va, 0x000u, rd32(va, 0x000u) | 1u);               // CDC_VA_CLK_RST_CTRL_MCLK_CONTROL (EN)
    wr32(va, 0x004u, rd32(va, 0x004u) | 3u);               // FS_CONTROL_EN | FS_COUNTER_CLR
    wr32(va, 0x004u, (rd32(va, 0x004u) & ~2u) | 1u);       // clear FS_COUNTER_CLR, keep EN
    wr32(va, 0x080u, rd32(va, 0x080u) | 2u);               // CDC_VA_TOP_CSR_TOP_CFG0: FS_BROADCAST_EN (feeds WSA0/WSA2!)
    wr32(va, 0x008u, rd32(va, 0x008u) | 1u);               // CDC_VA_CLK_RST_CTRL_SWR_CONTROL
    wr32(va, 0x094u, 0x00u);                               // CDC_VA_TOP_CSR_DMIC_CFG: clear RESET_ALL_DMICS (bit7)
    // DMIC0/DMIC1 clock control (0x0084/0x0088): VA_MACRO_CLK_DIV_2=0 (9.6MHz/2=4.8MHz) | DMIC_EN(bit0)=1 -> 0x01
    wr32(va, 0x084u, (rd32(va, 0x084u) & ~0x0Fu) | 0x01u);
    wr32(va, 0x088u, (rd32(va, 0x088u) & ~0x0Fu) | 0x01u);
    // VA_INP_MUX_ADC_MUX0/1_CFG0 (0x0100/0x0108): DMIC select is in bits[7:4] (shift=4)! DMIC0=1<<4, DMIC1=2<<4
    wr32(va, 0x100u, (rd32(va, 0x100u) & ~0xF0u) | 0x10u);
    wr32(va, 0x108u, (rd32(va, 0x108u) & ~0xF0u) | 0x20u);
    // DEC0 (0x400) & DEC1 (0x480): full mainline va_macro_enable_dec sequence
    for (uint32_t dec = 0; dec < 2u; ++dec) {
        const uint32_t off = 0x400u + dec * 0x80u;
        // TX_PATH_CFG0 (+0x04): BIT(7)=ADC_DMIC_SEL_DMIC | HPF 150Hz (2<<5)
        wr32(va, off + 0x04u, (rd32(va, off + 0x04u) & ~(3u << 5)) | 0x80u | (2u << 5));
        // TX_PATH_CTL (+0x00): CLK_EN (0x20) + 48kHz (0x04), PGA_MUTE (0x10) cleared
        wr32(va, off + 0x00u, (rd32(va, off + 0x00u) & ~0x3Fu) | 0x24u);
        // TX_PATH_SEC2 (+0x18): HPF zero gate -> cutoff freq change pulse -> ungate
        wr32(va, off + 0x18u, rd32(va, off + 0x18u) & ~1u);
        IOSleep(2);
        wr32(va, off + 0x18u, rd32(va, off + 0x18u) | 2u);
        IOSleep(2);
        wr32(va, off + 0x18u, (rd32(va, off + 0x18u) & ~2u) | 1u); // ZERO_NO_GATE
        IOSleep(6);
        wr32(va, off + 0x0Cu, 0x10u); // TX_VOL_CTL: +16 dB (matches UCM2 100)
    }
    gEng.stage = 43;
    IOLog("X1EAudio: VA Macro configured (FS_BROADCAST_EN + DMIC0/1 shift4 + DMIC_SEL bit7 + HPF ungated)\n");
}

static bool initWsa884xChip(SwrMaster &swr, uint8_t dev, uint8_t &outOtpId, uint8_t &supply, uint8_t &supplyRaw)
{
    uint8_t otp0 = 0;
    if (!swr.readReg(dev, 0x3880u, &otp0)) return false;
    const uint8_t variant = otp0 & 0x0Fu; // 0xC = WSA8845H, 0x5 = WSA8845, 0x0 = WSA8840
    outOtpId = variant;

    // Ensure PA & PDM watchdog are OFF during full chip register initialization
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x3430u, 0x01u, 0x00u)) return false; // PA_FSM_EN = 0
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x348Bu, 0x01u, 0x00u)) return false; // PDM_WD_CTL = 0

    // Complete WSA884x speaker-mode hardware register table (BOP/REF/Boost/CKWD/DSM/Class-H/OTP)
    static const struct { uint16_t reg; uint8_t val; } kInitTable[] = {
        { 0x3004u, 0x66u }, // BOP2_PROG
        { 0x300Bu, 0xD1u }, // REF_CTRL (BG_RDY_SEL=1)
        { 0x3090u, 0x6Au }, // STB_CTRL1
        { 0x3091u, 0x24u }, // CURRENT_LIMIT (overridden in post_pmu)
        { 0x30A0u, 0xF8u }, // ZX_CTRL1
        { 0x30AAu, 0xE3u }, // ILIM_CTRL1
        { 0x30BAu, 0x13u }, // CKWD_CTL_1 (clock watchdog threshold)
        { 0x3432u, 0xE6u }, // PA_FSM_CTL1
        { 0x3458u, 0x79u }, // VBAT_THRM_FLT_CTL
        { 0x3459u, 0x05u }, // VBAT_CAL_CTL
        { 0x3461u, 0x11u }, // BOP_DEGLITCH_CTL
        // 18 DSM modulator coefficients
        { 0x3473u, 0x0Au }, { 0x3474u, 0x08u }, { 0x3475u, 0xF3u }, { 0x3476u, 0x07u },
        { 0x3477u, 0x79u }, { 0x3479u, 0x0Bu }, { 0x347Bu, 0x8Au }, { 0x347Cu, 0x9Bu },
        { 0x347Du, 0x68u }, { 0x347Fu, 0xF0u }, { 0x3480u, 0x20u }, { 0x3481u, 0x83u },
        { 0x3482u, 0x7Fu }, { 0x3483u, 0x9Du }, { 0x3484u, 0x82u }, { 0x3485u, 0x8Bu },
        { 0x3486u, 0x9Bu }, { 0x3487u, 0x3Fu },
        { 0x34B0u, 0x70u }, // DRE_CTL_0 initial PROG_DELAY=7
        { 0x34D0u, 0x67u }, // CLSH_CTL_0 (DLY_CODE=6, DLY_EN|INPUT_EN|CLSH_EN)
        // 15 Class-H boost voltage thresholds (863 mV .. 2000 mV)
        { 0x34E1u, 0x5Bu }, { 0x34E2u, 0x62u }, { 0x34E3u, 0x6Au }, { 0x34E4u, 0x72u },
        { 0x34E5u, 0x79u }, { 0x34E6u, 0x7Eu }, { 0x34E7u, 0x84u }, { 0x34E8u, 0x8Bu },
        { 0x34E9u, 0x90u }, { 0x34EAu, 0x9Du }, { 0x34EBu, 0xAAu }, { 0x34ECu, 0xB7u },
        { 0x34EDu, 0xC1u }, { 0x34EEu, 0xD0u }, { 0x34EFu, 0xECu },
        { 0x3505u, 0x00u }, // ANA_WO_CTL_1
        { 0x38A6u, 0x00u }, // OTP_REG_38
        { 0x38A8u, 0x20u }, // OTP_REG_40 (ISENSE_RESCAL=8)
    };
    for (unsigned i = 0; i < sizeof(kInitTable) / sizeof(kInitTable[0]); ++i)
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, kInitTable[i].reg, kInitTable[i].val)) return false;

    for (unsigned i = 0; i < 5u; ++i) { // the chip was only just reset
        if (!x1eAudioGlinkIsUp() || !swr.readReg(dev, kWsaVphxStatus, &supplyRaw)) return false;
        supply = wsaSupply(supplyRaw, supply);
        if (supply) break;
        IOSleep(1);
    }
    if (!wsaApplySupply(supply, [&](uint16_t reg, uint8_t mask, uint8_t val) {
            return x1eAudioGlinkIsUp() && swr.updateReg(dev, reg, mask, val);
        }))
        return false;

    // Mandatory Write-Only ANA_WO_CTL_0 (0x3504): DAC_CM_CLAMP_EN=1 | 0x0C | PA_AUX_GAIN
    const uint8_t anaWo0 = wsaAnaWo0(supply, (variant == 0x0Cu) ? 0x2Du : 0x1Du);
    if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, 0x3504u, anaWo0)) return false;

    // Speaker mode gain & sense parameters
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x3021u, 0xE0u, 0x20u)) return false; // ISENSE2 = 12 dB
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x3020u, 0xE0u, 0x80u)) return false; // VSENSE1 = -24 dB
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x34B9u, 0x1Fu, 0x0Eu)) return false; // GAIN_RAMPING_MIN = 0 dB
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x34B0u, 0x07u, 0x00u)) return false; // DRE_CTL_0 OFFSET = 0
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x341Au, 0x02u, 0x00u)) return false; // CDC_PATH_MODE = normal speaker RXD

    // Slave DP1..DP4 static PORTCTRL = Isochronous + Normal (0x00)
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x102u, 0x0Fu, 0x00u)) return false;
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x202u, 0x0Fu, 0x00u)) return false;
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x302u, 0x0Fu, 0x00u)) return false;
    if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x402u, 0x0Fu, 0x00u)) return false;
    return true;
}

static bool setSwrPortsForPlayback(SwrMaster &swr, bool enable)
{
    if (!x1eAudioGlinkIsUp() || !swr.mmio.va || (swr.devStatus & 0x3cu) != 0x14u) return false;
    bool ok = true;
    const uint32_t curr = rd32(swr.mmio.va, 0x104Cu) & 1u;
    const uint32_t next = curr ^ 1u;
    const uint16_t sBankOff = next ? 0x10u : 0x00u;

    // Master Ports 1..7 on Yoga Slim 7x (Woofer unique_id=0 -> Ports 1/2/3; Tweeter unique_id=1 -> Ports 4/5/6; PBR -> Port 7)
    swr.configPortBank(1u, next, enable ? 0x01FF0107u : 0x00FF0107u, 0u, false, 0xF0u, 0u, true); // Woofer DAC
    swr.configPortBank(2u, next, enable ? 0x0F07031Fu : 0x0007031Fu, 0u, false, 0xF0u, 1u, true); // Woofer COMP
    swr.configPortBank(3u, next, enable ? 0x031F053Fu : 0x001F053Fu, 0u, false, 0xF0u, 1u, true); // Woofer BOOST
    swr.configPortBank(4u, next, enable ? 0x01FF0207u : 0x00FF0207u, 0u, false, 0xF0u, 0u, true); // Tweeter DAC
    swr.configPortBank(5u, next, enable ? 0x0F07041Fu : 0x0007041Fu, 0u, false, 0xF0u, 1u, true); // Tweeter COMP
    swr.configPortBank(6u, next, enable ? 0x031F153Fu : 0x001F153Fu, 0u, false, 0xF0u, 1u, true); // Tweeter BOOST
    swr.configPortBank(7u, next, enable ? 0x01FF00C8u : 0x00FF00C8u, 8u, true,  0x88u, 0u, true); // Woofer+Tweeter PBR

    // Bind Slave DP1..DP3 offsets by SoundWire unique_id (low nibble of devId: 0=Woofer, 1=Tweeter per slim7x.dts)
    for (uint8_t dev = 1; dev <= 2; ++dev) {
        if (((swr.devStatus >> (dev * 2u)) & 3u) != 1u) continue;
        const bool isWoofer = soundWireSlaveIsWoofer(swr.devIdByNum[1], swr.devIdByNum[2], dev);
        // DP1: DAC (si=7, off1=1[Woofer]/2[Tweeter], ch=0x01)
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x122u + sBankOff), 0x07u)) ok = false;
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x124u + sBankOff), soundWireSlaveDpOffset(isWoofer, 1u))) ok = false;
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x120u + sBankOff), enable ? 0x01u : 0x00u)) ok = false;
        // DP2: COMP (si=31, off1=3[Woofer]/4[Tweeter], ch=0x0F)
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x222u + sBankOff), 0x1Fu)) ok = false;
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x224u + sBankOff), soundWireSlaveDpOffset(isWoofer, 2u))) ok = false;
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x220u + sBankOff), enable ? 0x0Fu : 0x00u)) ok = false;
        // DP3: BOOST (si=63, off1=5[Woofer]/21[Tweeter], ch=0x03)
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x322u + sBankOff), 0x3Fu)) ok = false;
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x324u + sBankOff), soundWireSlaveDpOffset(isWoofer, 3u))) ok = false;
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x320u + sBankOff), enable ? 0x03u : 0x00u)) ok = false;
        // DP4: PBR (si=200, off1=0, ch=0x01)
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x422u + sBankOff), 0xC8u)) ok = false;
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x424u + sBankOff), 0x00u)) ok = false;
        if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, (uint16_t)(0x420u + sBankOff), enable ? 0x01u : 0x00u)) ok = false;
    }

    if (!x1eAudioGlinkIsUp() || (!ok && enable)) return false;
    return swr.bankSwitch() && ((rd32(swr.mmio.va, 0x104cu) & 1u) == next) && ok;
}

// PA_FSM_STA1 and INTR_STATUS0/1, one byte per amplifier.
static void readFaultCauses()
{
    gEng.irq0 = gEng.irq1 = gEng.sta1 = 0;
    for (unsigned i = 0; i < 4 && x1eAudioGlinkIsUp(); ++i) {
        auto &bus = i < 2 ? gEng.swr0 : gEng.swr2;
        uint8_t v = 0, dev = 1u+(i&1u);
        if (bus.readReg(dev, 0x3436u, &v)) gEng.sta1 |= (uint32_t)v << (8u*i);
        if (x1eAudioGlinkIsUp() && bus.readReg(dev, 0x3583u, &v)) gEng.irq0 |= (uint32_t)v << (8u*i);
        if (x1eAudioGlinkIsUp() && bus.readReg(dev, 0x3584u, &v)) gEng.irq1 |= (uint32_t)v << (8u*i);
    }
}

// Yoga 83ED: after an apparently clean stop a WSA8845 can still report
// ERR_COND0=2 with the PA off. Merely observing PA_EN on the following
// stream is not evidence that the amplifier actually started.
// The audio worker is the sole owner of the playback and PA sequencing.
// Acknowledge a stale PA FSM latch only while the entire path is quiescent.
// No interrupt masks, boost, current limits, fault masks or bypasses change.
static bool clearStoppedPaLatches()
{
    if (!x1eAudioGlinkIsUp() || !gEng.ampsReady || gEng.spkRunning ||
        gEng.speakersActive || gEng.paUnknown || gEng.outputFenced ||
        gEng.paAckPending)
        return false;
    gEng.paAckLast = 0;
    sampleAmplifiers();
    if (!x1eAudioGlinkIsUp() || gEng.diagValid != 0xfu) return false;
    uint32_t pending = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t state = __atomic_load_n(&gEng.ampState[i], __ATOMIC_ACQUIRE);
        const uint32_t diag = __atomic_load_n(&gEng.ampDiag[i], __ATOMIC_ACQUIRE);
        if ((state & 0x80000007u) != 0x80000000u) return false;
        if (!(diag & 0x00ffff00u)) continue;
        if (diag != 0x05020000u || (state & 0x00ff0000u) || gEng.ampOtpId[i] != 5u)
            return false;
        pending |= 1u << i;
    }
    if (!pending) return true;
    if (__atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE) != 0) return false;
    // At most one acknowledgement per affected device until a verified
    // working start. Never pulse a still-enabled, unknown or missing PA.
    uint8_t ctl[4] = {};
    for (unsigned i = 0; i < 4; ++i) {
        SwrMaster &bus = i < 2 ? gEng.swr0 : gEng.swr2;
        const uint8_t dev = 1u + (i & 1u);
        if (!x1eAudioGlinkIsUp() || !bus.mmio.va ||
            (rd32(bus.mmio.va, 0x1090u) & 0x3cu) != 0x14u) return false;
        uint8_t gain = 0;
        if (!bus.readReg(dev, 0x34b1u, &gain) || (gain & 1u)) return false;
        if ((pending & (1u << i)) && (!x1eAudioGlinkIsUp() ||
            !bus.readReg(dev, 0x3431u, &ctl[i]) || (ctl[i] & 0x10u))) return false;
    }
    if (__atomic_load_n(&gEng.ctrlReq, __ATOMIC_ACQUIRE) & 4u) return false;
    for (unsigned i = 0; i < 4; ++i) {
        if (!(pending & (1u << i))) continue;
        SwrMaster &bus = i < 2 ? gEng.swr0 : gEng.swr2;
        const uint8_t dev = 1u + (i & 1u);
        uint8_t pa = 1, err = 0;
        if (!x1eAudioGlinkIsUp() || !bus.readReg(dev, 0x3430u, &pa) || (pa & 1u) ||
            !x1eAudioGlinkIsUp() || !bus.readReg(dev, 0x3438u, &err) || err != 2u)
            return false;
        gEng.paAckPending |= 1u << i;
        // The initial level was read low. Keep all other CTL0 bits intact.
        if (!x1eAudioGlinkIsUp() || !bus.writeReg(dev, 0x3431u, (uint8_t)(ctl[i] | 0x10u)))
            return false;
        if (!x1eAudioGlinkIsUp() || !bus.writeReg(dev, 0x3431u, ctl[i])) {
            // Do not leave the latch asserted on a transient full FIFO.
            if (x1eAudioGlinkIsUp()) (void)bus.writeReg(dev, 0x3431u, ctl[i]);
            return false;
        }
        uint8_t actual = 0;
        if (!x1eAudioGlinkIsUp() || !bus.readReg(dev, 0x3431u, &actual) || actual != ctl[i])
            return false;
        gEng.paAckLast |= 1u << i;
        ++gEng.paAckCount;
    }
    IOSleep(2);
    sampleAmplifiers();
    if (!x1eAudioGlinkIsUp() || gEng.diagValid != 0xfu) return false;
    for (unsigned i = 0; i < 4; ++i) {
        if ((gEng.ampState[i] & 0x80000007u) != 0x80000000u ||
            (gEng.ampDiag[i] & 0x00ffff00u)) return false;
    }
    return true;
}

// Capture only documented fields programmed by initVaMacro/initWsaAndSwr.
// Never replay a clock reset or touch power, boost or PA protection here.
static uint32_t rxRouteStatus(bool restore)
{
    if (!x1eAudioGlinkIsUp() || !gEng.vaMap.va || !gEng.wsa0Map.va || !gEng.wsa2Map.va)
        return UINT32_MAX;
    const uintptr_t va = gEng.vaMap.va;
    uint32_t mismatch = ((rd32(va,0u)&1u)?0u:1u) | ((rd32(va,4u)&1u)?0u:2u) |
                        ((rd32(va,0x80u)&2u)?0u:4u);
    if (restore && (mismatch || gEng.speakersActive || gEng.paUnknown ||
        gEng.outputFenced || __atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE) || !gEng.spkRunning || !gEng.ampsReady))
        return UINT32_MAX;
    for (unsigned m = 0; m < 2; ++m) {
        uintptr_t w = m ? gEng.wsa2Map.va : gEng.wsa0Map.va;
        const unsigned shift = 3u + 13u*m;
        if (!(rd32(w,0u)&1u) || !(rd32(w,4u)&1u) || (rd32(w,8u)&3u)!=1u ||
            !(rd32(w,0x88u)&1u)) {
            mismatch |= 1u<<shift;
            if (restore) return UINT32_MAX;
        }
        for (unsigned ch=0; ch<2; ++ch) {
            uint32_t rx=0x400u+ch*0x80u;
            auto check = [&](unsigned bit,uint32_t reg,uint32_t mask,uint32_t val) {
                const auto cur=rd32(w,reg);
                if ((cur&mask)==val) return;
                mismatch |= 1u<<(shift+1u+6u*ch+bit);
                // Only restore the original mux and clock fields. A mute,
                // reset or gain change belongs to the owner of that control.
                if (restore && x1eAudioGlinkIsUp() && (bit==0 || bit==3 || (bit==4 && (cur&0xdfu)==4u)) && cur!=UINT32_MAX)
                    wr32(w,reg,(cur&~mask)|val);
            };
            check(0,0x100u+8u*ch,15u,1u+ch);
            check(1,rx+4u,2u,0u);
            check(2,rx+8u,9u,9u);
            check(3,rx+0x4cu,1u,1u);
            check(4,rx,0x3fu,0x24u);
            check(5,rx+0x14u,255u,0u);
        }
    }
    return mismatch;
}

// Playback graph START acknowledges the command, not the first PCM period.
// Leave both PAs off while waiting for two validated completions from the
// current generation. Continue draining capture on a duplex stream.
static bool primeOutput()
{
    const uint32_t start = gEng.writeDone;
    const uint64_t deadline = nowMs() + 80u;
    while ((uint32_t)(gEng.writeDone - start) < 2u) {
        if (!x1eAudioGlinkIsUp() || !gEng.spkRunning || gEng.badPlaybackPeriod ||
            (__atomic_load_n(&gEng.ctrlReq,__ATOMIC_ACQUIRE)&4u) || nowMs() >= deadline)
            return false;
        X1EArAnswer answer;
        if (popAnswer(answer, 5u)) handlePeriodAnswer(answer);
    }
    if (!x1eAudioGlinkIsUp() || gEng.playback.count != kInFlight) return false;
    gEng.routeOn = rxRouteStatus(false);
    if (gEng.routeOn && gEng.routeBoot==0u && !__atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE)) {
        constexpr uint32_t repair = (25u<<4)|(25u<<10)|(25u<<17)|(25u<<23);
        if (!(gEng.routeOn & ~repair)) (void)rxRouteStatus(true);
    }
    gEng.routeReady = rxRouteStatus(false);
    return x1eAudioGlinkIsUp() && gEng.routeReady!=UINT32_MAX && !(gEng.routeReady & ~gEng.routeBoot) &&
        !(__atomic_load_n(&gEng.ctrlReq,__ATOMIC_ACQUIRE)&4u);
}

static bool enableSpeakersHardware()
{
    if (gEng.speakersActive || !gEng.ampsReady || !x1eAudioGlinkIsUp()) return false;
    uint64_t start = nowMs();
    // 1. Activate Master + Slave SoundWire ports atomically via Broadcast Bank Switch (PDM stream now live)
    if (!setSwrPortsForPlayback(gEng.swr0, true) ||
        !setSwrPortsForPlayback(gEng.swr2, true)) {
        gEng.paUnknown = 1u; // roll back partially enabled ports
        return false;
    }
    // Mainline Linux lpass-wsa-macro.c (b2047b8cad): re-latch RX_VOL_CTL once interpolator & SoundWire clocks are live
    for (unsigned m = 0; m < 2u; ++m) {
        const uintptr_t w = m ? gEng.wsa2Map.va : gEng.wsa0Map.va;
        if (!w) continue;
        wr32(w, 0x414u, 0u);
        wr32(w, 0x494u, 0u);
    }
    gEng.paUnknown = 1u;
    if (!primeOutput())
        return false;
    ++gEng.primed;
    gEng.phaseAt = (uint32_t)(nowMs() - start);
    IOSleep(5); // let 2.4 MHz PDM stream settle before enabling PDM watchdog & PA FSM

    // 2. WSA884x post_pmu -> PDM_WD_EN -> conservative static PA gain -> PA_FSM_EN
    for (unsigned master = 0; master < 2; ++master) {
        SwrMaster &swr = master ? gEng.swr2 : gEng.swr0;
        if (!swr.mmio.va) return false;
        for (uint8_t dev = 1; dev <= 2; ++dev) {
            if (((swr.devStatus >> (dev * 2u)) & 3u) != 1u) continue;
            if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x341Au, 0x02u, 0x00u)) return false; // Speaker RXD mode
            if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x34B0u, 0xF0u, 0xF0u)) return false; // DRE_CTL_0 PROG_DELAY = 0xF
            // CURRENT_LIMIT: OVRD_EN=1 guarantees the Boost current limit even if PBR is idle
            const uint8_t limit = wsaCurrentLimit(gEng.ampSupply[2u * master + dev - 1u]);
            if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x3091u, 0xFCu, (uint8_t)(0x80u | (limit << 2)))) return false;
            // INTR_CLEAR0/1: what a later fault reports must come from this playback
            for (uint16_t reg = 0x3585u; reg <= 0x3586u; ++reg)
                if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, reg, 0xFFu) || !swr.writeReg(dev, reg, 0x00u)) return false;
            if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x348Bu, 0x01u, 0x01u)) return false; // PDM_WD_CTL: enable watchdog after PDM is live
            // DRE_CTL_1: static PA gain 0x12 (-6.0 dB safe audible level, matches UCM2 PA Volume=12) + CSR_GAIN_EN
            if (!x1eAudioGlinkIsUp() || !swr.writeReg(dev, 0x34B1u, (uint8_t)((0x12u << 1) | 0x01u))) return false;
            if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x3430u, 0x01u, 0x01u)) return false; // PA_FSM_EN: global PA enable (last!)
        }
    }
    IOSleep(5);
    if (!x1eAudioGlinkIsUp()) return false;
    sampleAmplifiers();
    for (unsigned i = 0; i < 4; ++i)
        if ((__atomic_load_n(&gEng.ampState[i], __ATOMIC_ACQUIRE) & 0x8000000fu) != 0x8000000fu)
            return false;
    if (!x1eAudioGlinkIsUp() || gEng.diagValid != 0xfu) return false;
    gEng.irq0 = gEng.irq1 = gEng.sta1 = 0;
    gEng.fsmAt = 0;
    gEng.paStartMask = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const auto state = gEng.ampState[i];
        const auto diag = gEng.ampDiag[i];
        gEng.fsmAt |= ((state >> 16) & 255u) << (8u*i);
        const SwrMaster &bus = i < 2 ? gEng.swr0 : gEng.swr2;
        const bool isWoofer = soundWireSlaveIsWoofer(bus.devIdByNum[1], bus.devIdByNum[2], (uint8_t)(1u + (i & 1u)));
        if (((state >> 8) & 0xffu) != soundWireSlaveDpOffset(isWoofer, 1u)) return false;
        if (diag & 0x00ffff00u) gEng.paStartMask |= 1u << i;
    }
    if (gEng.paStartMask) {
        readFaultCauses();
        return false;
    }
    gEng.paAckPending = 0;
    ++gEng.paStarted;
    gEng.paUnknown = 0u;
    gEng.speakersActive = true;
    return true;
}

static bool disableSpeakersHardware()
{
    if (!gEng.speakersActive && !gEng.paUnknown) return true;
    bool ok = x1eAudioGlinkIsUp();
    // Strict reverse order: mute -> PA_FSM_EN=0 -> PDM_WD_EN=0 -> disable SoundWire ports via Bank Switch
    for (unsigned master = 0; master < 2; ++master) {
        SwrMaster &swr = master ? gEng.swr2 : gEng.swr0;
        if (!swr.mmio.va) { ok = false; continue; }
        for (uint8_t dev = 1; dev <= 2; ++dev) {
            if (((swr.devStatus >> (dev * 2u)) & 3u) != 1u) continue;
            if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x34B1u, 0x01u, 0x00u)) ok = false; // CSR_GAIN_EN = 0
            if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x3430u, 0x01u, 0x00u)) ok = false; // PA_FSM_EN = 0
            if (!x1eAudioGlinkIsUp() || !swr.updateReg(dev, 0x348Bu, 0x01u, 0x00u)) ok = false; // PDM_WD_CTL = 0
        }
    }
    IOSleep(2);
    if (!setSwrPortsForPlayback(gEng.swr0, false)) ok = false;
    if (!setSwrPortsForPlayback(gEng.swr2, false)) ok = false;
    gEng.speakersActive = false;
    sampleAmplifiers();
    for (unsigned i = 0; i < 4; ++i)
        if ((__atomic_load_n(&gEng.ampState[i], __ATOMIC_ACQUIRE) & 0x80000007u) != 0x80000000u)
            ok = false;
    gEng.paStopMask = 0;
    for (unsigned i = 0; i < 4; ++i)
        if (gEng.ampDiag[i] & 0x00ffff00u) gEng.paStopMask |= 1u << i;
    gEng.paUnknown = ok && x1eAudioGlinkIsUp() ? 0u : 1u;
    return !gEng.paUnknown;
}

static void initWsaAndSwr()
{
    gEng.ampsReady = false;
    if (!x1eAudioGlinkIsUp() || (gEng.railMask & 3u) != 3u) return;
    auto initWsaMacro = [](MmioMap &m, uint64_t phys) {
        if (!m.open(phys, 0x1000u)) return;
        const uintptr_t w = m.va;
        wr32(w, 0x088u, (rd32(w, 0x088u) & ~1u) | 1u); // CDC_WSA_TOP_FREQ_MCLK: 9.6 MHz
        wr32(w, 0x000u, rd32(w, 0x000u) | 1u);         // CDC_WSA_CLK_RST_CTRL_MCLK_CONTROL
        wr32(w, 0x004u, rd32(w, 0x004u) | 1u);         // CDC_WSA_CLK_RST_CTRL_FS_CNT_CONTROL
        // CDC_WSA_CLK_RST_CTRL_SWR_CONTROL (0x008): reset pulse RST_EN(1)=1 -> CLK_EN(0)=1 -> RST_EN=0
        wr32(w, 0x008u, (rd32(w, 0x008u) | 2u));
        IODelay(20);
        wr32(w, 0x008u, (rd32(w, 0x008u) | 1u));
        IODelay(20);
        wr32(w, 0x008u, (rd32(w, 0x008u) & ~2u) | 1u);
        // Route WSA RX_INT0 <- RX0 (1) and RX_INT1 <- RX1 (2)
        wr32(w, 0x100u, (rd32(w, 0x100u) & ~0xFu) | 1u);
        wr32(w, 0x108u, (rd32(w, 0x108u) & ~0xFu) | 2u);
        // Enable RX0/RX1 interpolator: COMP_EN OFF (matches Yoga Slim 7x UCM2), CFG1 = 2.4MHz + SMART_BST,
        // RX_PATH_CTL = 48 kHz + CLK_EN + unmute BEFORE latching RX_VOL_CTL!
        for (uint32_t rx = 0; rx < 2u; ++rx) {
            const uint32_t off = 0x400u + rx * 0x80u;
            wr32(w, off + 0x30u, 0x11u);                                // SEC3: HD2 alpha=4, scale=1 (matches Linux)
            wr32(w, off + 0x04u, (rd32(w, off + 0x04u) & ~0x02u) | 0x04u); // CFG0: COMP_EN=0, HD2_EN=1
            wr32(w, off + 0x08u, rd32(w, off + 0x08u) | 0x09u);         // CFG1: SPKR_RATE_FS_2P4 (bit3) | SMART_BST_EN (bit0)
            wr32(w, off + 0x10u, (rd32(w, off + 0x10u) & ~3u) | 3u);    // CFG3: DC_DCOEFF=3
            wr32(w, off + 0x4Cu, rd32(w, off + 0x4Cu) | 1u);            // DSMDEM_CTL: CLK_EN
            wr32(w, off + 0x00u, (rd32(w, off + 0x00u) & ~0x3Fu) | 0x24u); // RX_PATH_CTL: CLK_EN (0x20) | 48kHz (0x04), PGA_MUTE=0
            IODelay(50);
            wr32(w, off + 0x14u, 0x00u);                                // RX_VOL_CTL: 0 dB (UCM2=84) latched AFTER CLK_EN; WSA884x PA stays -6 dB
        }
        // Boost paths: BOOST0 = 0x500/0x504, BOOST1 = 0x540/0x544 (fixes 0x580 typo that hit COMPANDER0!)
        wr32(w, 0x500u, rd32(w, 0x500u) | 0x10u);                       // BOOST0_BOOST_PATH_CTL: CLK_EN
        wr32(w, 0x540u, rd32(w, 0x540u) | 0x10u);                       // BOOST1_BOOST_PATH_CTL: CLK_EN
        wr32(w, 0x504u, (rd32(w, 0x504u) & ~0x7Cu) | 0x44u);            // BOOST0_BOOST_CTL MODE_1
        wr32(w, 0x544u, (rd32(w, 0x544u) & ~0x7Cu) | 0x44u);            // BOOST1_BOOST_CTL MODE_1
    };
    initWsaMacro(gEng.wsa0Map, kWsa0MacroPhys);
    initWsaMacro(gEng.wsa2Map, kWsa2MacroPhys);
    IOSleep(5);

    // Pulse lpassaudiocc (0x06B6C000) swr_audio_cgcr resets per mainline lpasscc-sc8280xp.c:
    //   WSA0 = offset 0xB0 bit 1, WSA2 = offset 0xD8 bit 1
    MmioMap ccMap;
    if (ccMap.open(kLpassCcPhys, 0x1000u)) {
        auto pulseCgcr = [&](uint32_t off) {
            wr32(ccMap.va, off, rd32(ccMap.va, off) | 2u);
            (void)rd32(ccMap.va, off);
            IODelay(20);
            wr32(ccMap.va, off, rd32(ccMap.va, off) & ~2u);
            (void)rd32(ccMap.va, off);
        };
        pulseCgcr(0xB0u);
        pulseCgcr(0xD8u);
        ccMap.close();
        IOSleep(5);
    }

    auto initWsaSwr = [](SwrMaster &swr, uint64_t phys, unsigned baseIdx) {
        if (!x1eAudioGlinkIsUp() || !swr.bringUp(phys) || (swr.devStatus & 0x3cu) != 0x14u) return false;
        for (uint8_t dev = 1; dev <= 2; ++dev) {
            const unsigned i = baseIdx + (dev - 1u);
            if (!initWsa884xChip(swr, dev, gEng.ampOtpId[i], gEng.ampSupply[i], gEng.ampSupplyRaw[i])) return false;
        }
        return true;
    };
    gEng.ampsReady = initWsaSwr(gEng.swr0, kWsa0SwrPhys, 0u) && initWsaSwr(gEng.swr2, kWsa2SwrPhys, 2u);
    if (gEng.ampsReady) {
        // All four chips were just reset, so nothing from an earlier playback is left.
        gEng.speakersActive = gEng.outputRejected = false;
        gEng.paUnknown = gEng.paAckPending = 0;
    } else {
        ++gEng.paFault;
        gEng.lastErr = -71;
    }
    sampleAmplifiers();
    gEng.stage = 50;
    IOLog("X1EAudio: SWR0 ver=0x%x lnk=0x%x devs=0x%x n=%u | SWR2 ver=0x%x lnk=0x%x devs=0x%x n=%u otp=%x/%x/%x/%x\n",
          gEng.swr0.version, gEng.swr0.linkStatus, gEng.swr0.devStatus, gEng.swr0.slaveCount,
          gEng.swr2.version, gEng.swr2.linkStatus, gEng.swr2.devStatus, gEng.swr2.slaveCount,
          gEng.ampOtpId[0], gEng.ampOtpId[1], gEng.ampOtpId[2], gEng.ampOtpId[3]);
}

static void bringUpLpassHardware()
{
    gEng.stage = 41;
    voteWsaRails();
    initLpiPins();
    initVaMacro();
    initWsaAndSwr();
}

// ---- Step 60: AudioReach graph open/config & memory map ----
static bool openAudioReachGraphs()
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    const X1EArFormat fmtOut = { kRate, 16u, (uint16_t)kDspOutCh }; // 4-ch WSA0(L,L) + WSA2(R,R)
    const X1EArFormat fmtIn  = { kRate, 16u, (uint16_t)kInCh };

    uint32_t handle = 0;
    uint32_t gs = 0;
    if (!sendCmdWait(pkt, x1e_ar_mem_map(pkt, sizeof(pkt), kGprPort, ++gEng.token, kDspDmaAddr, kDspDmaBytes),
                     X1E_AR_OP_MEM_MAP, &handle)) {
        gEng.lastErr = -61;
        gEng.graphSteps = gs;
        return false;
    }
    gEng.memHandle = handle;
    gs |= (1u << 0);

    // 1. Speaker graphs (4-ch WSA_CODEC_DMA_RX_0 channel_mask=0xF + MultiMedia2)
    bool spkOk = false;
    if (sendCmdWait(pkt, x1e_ar_open_speaker_device(pkt, sizeof(pkt), kGprPort, ++gEng.token), X1E_AR_OP_GRAPH_OPEN)) {
        gs |= (1u << 1);
        if (sendCmdWait(pkt, x1e_ar_config_speaker_device(pkt, sizeof(pkt), kGprPort, ++gEng.token, &fmtOut, 0xFu), X1E_AR_OP_SET_CFG)) {
            gs |= (1u << 2);
            if (sendCmdWait(pkt, x1e_ar_open_playback_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token), X1E_AR_OP_GRAPH_OPEN)) {
                gs |= (1u << 3);
                if (sendCmdWait(pkt, x1e_ar_config_playback_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token, &fmtOut), X1E_AR_OP_SET_CFG)) {
                    gs |= (1u << 4);
                    if (sendCmdWait(pkt, x1e_ar_config_playback_shmem(pkt, sizeof(pkt), kGprPort, ++gEng.token, &fmtOut), X1E_AR_OP_SET_CFG)) {
                        gs |= (1u << 5);
                        spkOk = true;
                    }
                }
            }
        }
    }
    gEng.spkGraphOk = spkOk ? 1u : 0u;

    // 2. Mic graphs (VA_CODEC_DMA_TX_0 + MultiMedia4)
    bool micOk = false;
    if (sendCmdWait(pkt, x1e_ar_open_mic_device(pkt, sizeof(pkt), kGprPort, ++gEng.token), X1E_AR_OP_GRAPH_OPEN)) {
        gs |= (1u << 6);
        if (sendCmdWait(pkt, x1e_ar_config_mic_device(pkt, sizeof(pkt), kGprPort, ++gEng.token, &fmtIn, 0x3u), X1E_AR_OP_SET_CFG)) {
            gs |= (1u << 7);
            if (sendCmdWait(pkt, x1e_ar_open_capture_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token), X1E_AR_OP_GRAPH_OPEN)) {
                gs |= (1u << 8);
                if (sendCmdWait(pkt, x1e_ar_config_capture_stream(pkt, sizeof(pkt), kGprPort, ++gEng.token, &fmtIn), X1E_AR_OP_SET_CFG)) {
                    gs |= (1u << 9);
                    micOk = true;
                }
            }
        }
    }
    gEng.micGraphOk = micOk ? 1u : 0u;
    gEng.graphSteps = gs;
    IOLog("X1EAudio: graphs mh=0x%x steps=0x%x spk=%u mic=%u\n", gEng.memHandle, gs, gEng.spkGraphOk, gEng.micGraphOk);
    return spkOk || micOk;
}

static bool spkGraphsCmd(uint32_t op)
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    const uint32_t first = (op == X1E_AR_OP_GRAPH_STOP) ? X1E_AR_SG_PLAY : X1E_AR_SG_SPEAKER;
    const uint32_t second = (first == X1E_AR_SG_PLAY) ? X1E_AR_SG_SPEAKER : X1E_AR_SG_PLAY;
    const bool ok = sendCmdWait(pkt, x1e_ar_graph_cmd(pkt, sizeof(pkt), kGprPort, ++gEng.token, op, first), op);
    if (!ok && op != X1E_AR_OP_GRAPH_STOP) return false;
    return sendCmdWait(pkt, x1e_ar_graph_cmd(pkt, sizeof(pkt), kGprPort, ++gEng.token, op, second), op) && ok;
}

static bool micGraphsCmd(uint32_t op)
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    const uint32_t first = (op == X1E_AR_OP_GRAPH_STOP) ? X1E_AR_SG_CAPTURE : X1E_AR_SG_MIC;
    const uint32_t second = (first == X1E_AR_SG_CAPTURE) ? X1E_AR_SG_MIC : X1E_AR_SG_CAPTURE;
    return sendCmdWait(pkt, x1e_ar_graph_cmd(pkt, sizeof(pkt), kGprPort, ++gEng.token, op, first), op) &&
           sendCmdWait(pkt, x1e_ar_graph_cmd(pkt, sizeof(pkt), kGprPort, ++gEng.token, op, second), op);
}

static bool submitPlayPeriod(uint64_t n)
{
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    const uint32_t slot = (uint32_t)(n % kSlots);
    if (!gEng.dmaVa || !gEng.playback.available((uint32_t)n)) return false;
    const uint32_t at = (uint32_t)((n * kPeriodFrames) % kRingFrames);
    const uint32_t head = (kRingFrames - at < kPeriodFrames) ? (kRingFrames - at) : kPeriodFrames;
    int16_t *dst = reinterpret_cast<int16_t *>(gEng.dmaVa + slot * kDspOutPeriodBytes);
    const uint32_t mask = __atomic_load_n(&gEng.chMask, __ATOMIC_ACQUIRE) & 0xFu;
    if (gEng.toneMode) {
        for (uint32_t i = 0; i < kPeriodFrames; ++i) {
            const int16_t s = kSafeSine64[(gEng.tonePhase++) & 63u];
            dst[4u * i + 0u] = (mask & 1u) ? s : 0; // WSA0 Ch1: Left Woofer
            dst[4u * i + 1u] = (mask & 2u) ? s : 0; // WSA0 Ch2: Left Tweeter
            dst[4u * i + 2u] = (mask & 4u) ? s : 0; // WSA2 Ch1: Right Woofer
            dst[4u * i + 3u] = (mask & 8u) ? s : 0; // WSA2 Ch2: Right Tweeter
        }
    } else if (gEng.outRing) {
        // Upmix stereo HAL ring [L, R] -> 4-ch speaker DMA [L, L, R, R] gated by chMask (zero HAL ABI change)
        for (uint32_t i = 0; i < kPeriodFrames; ++i) {
            const uint32_t ridx = (at + i) % kRingFrames;
            const int16_t l = gEng.outRing[ridx * kOutCh + 0u];
            const int16_t r = gEng.outRing[ridx * kOutCh + 1u];
            dst[4u * i + 0u] = (mask & 1u) ? l : 0;
            dst[4u * i + 1u] = (mask & 2u) ? l : 0;
            dst[4u * i + 2u] = (mask & 4u) ? r : 0;
            dst[4u * i + 3u] = (mask & 8u) ? r : 0;
        }
    } else {
        memset(dst, 0, kDspOutPeriodBytes);
    }
    bool nonzero = false;
    for (uint32_t sample = 0; sample < kPeriodFrames * kDspOutCh; ++sample) {
        if (dst[sample]) {
            nonzero = true;
            break;
        }
    }
    cacheClean(dst, kDspOutPeriodBytes);
    const uint32_t len = x1e_ar_write(pkt, sizeof(pkt), kGprPort, (uint32_t)n,
                                      kDspDmaAddr + slot * kDspOutPeriodBytes, gEng.memHandle, kDspOutPeriodBytes);
    if (!len || !x1eAudioGlinkSend(pkt, len)) return false;
    if (gEng.outRing) {
        memset(gEng.outRing + at * kOutCh, 0, head * kOutCh * 2u);
        if (head < kPeriodFrames)
            memset(gEng.outRing, 0, (kPeriodFrames - head) * kOutCh * 2u);
    }
    if (nonzero)
        __atomic_add_fetch(&gEng.nonzeroPeriods, 1u, __ATOMIC_RELAXED);
    gEng.writeSent = gEng.writeSent + 1u;
    gEng.playback.submit((uint32_t)n);
    return true;
}

static bool submitCapPeriod(uint64_t n)
{
    if (!gEng.capture.available((uint32_t)n)) return false;
    uint8_t pkt[X1E_GPR_MAX_PACKET];
    const uint32_t slot = (uint32_t)(n % kSlots);
    const uint32_t len = x1e_ar_read(pkt, sizeof(pkt), kGprPort, (uint32_t)n,
                                     kDspDmaAddr + kCapOffset + slot * kInPeriodBytes, gEng.memHandle, kInPeriodBytes);
    if (!len || !x1eAudioGlinkSend(pkt, len)) return false;
    gEng.readSent = gEng.readSent + 1u;
    gEng.capture.submit((uint32_t)n);
    return true;
}

static void fillPeriods()
{
    if (__atomic_load_n(&gEng.ctrlReq, __ATOMIC_ACQUIRE) & 4u)
        return;
    while (gEng.spkRunning && gEng.playback.count < kInFlight && submitPlayPeriod(gEng.playNext))
        ++gEng.playNext;
    while (gEng.micRunning && gEng.capture.count < kInFlight && submitCapPeriod(gEng.capAsked))
        ++gEng.capAsked;
}

static void haltOutput()
{
    if (gEng.ctl) __atomic_and_fetch(&gEng.ctl->state, ~X1EAudioOutputRunning, __ATOMIC_ACQ_REL);
    gEng.spkRunning = 0u;
    const bool off = disableSpeakersHardware();
    // Stop both subgraphs even if the first STOP failed. DMA slots cannot
    // be recycled until the DSP has acknowledged both commands.
    const bool stopped = x1eAudioGlinkIsUp() && spkGraphsCmd(X1E_AR_OP_GRAPH_STOP);
    if (stopped) gEng.playback = {};
    if (!stopped || !off) {
        gEng.outputFenced = true;
        gEng.lastErr = -81;
    }
    if (gEng.outRing)
        memset(gEng.outRing, 0, kRingFrames * kOutCh * 2u);
    gEng.routeOff = rxRouteStatus(false);
}

static void startOutputPath()
{
    if (gEng.spkRunning || !gEng.spkGraphOk || gEng.outputRejected || gEng.outputFenced) return;
    gEng.outputRejected = true;
    if (!gEng.ampsReady || !x1eAudioGlinkIsUp()) { gEng.lastErr = -71; return; }
    gEng.routePre = rxRouteStatus(false);
    if (!clearStoppedPaLatches()) {
        ++gEng.paGuardFault;
        gEng.lastErr = -83;
        return;
    }
    if (!spkGraphsCmd(X1E_AR_OP_GRAPH_PREPARE) || !spkGraphsCmd(X1E_AR_OP_GRAPH_START)) {
        gEng.lastErr = -76;
        haltOutput();
        return;
    }
    const uint64_t first = (framesNow() + kPeriodFrames - 1u) / kPeriodFrames;
    if (first > gEng.playNext) gEng.playNext = first;
    gEng.badPlaybackPeriod = false;
    gEng.spkRunning = 1u;
    fillPeriods();
    if (gEng.playback.count != kInFlight || !enableSpeakersHardware()) {
        ++gEng.paFault;
        gEng.lastErr = -71;
        haltOutput();
        return;
    }
    gEng.outputRejected = false;
    gEng.lastErr = 0;
    if (gEng.ctl) __atomic_or_fetch(&gEng.ctl->state, X1EAudioOutputRunning, __ATOMIC_ACQ_REL);
}

static void stopOutputPath()
{
    if (gEng.spkRunning) haltOutput();
}

// Same reset and setup as a wake from deep sleep, for the speakers only.
static bool resetSpeakerAmps()
{
    if (gEng.spkRunning || !x1eAudioGlinkIsUp() || !gEng.lpiMap.va ||
        __atomic_load_n(&gEng.prmReleased, __ATOMIC_ACQUIRE) || __atomic_load_n(&gEng.railsOff, __ATOMIC_ACQUIRE))
        return false;
    // The DSP may still own the DMA slots if it never confirmed the last stop.
    if (gEng.playback.count && !spkGraphsCmd(X1E_AR_OP_GRAPH_STOP))
        return false;
    gEng.playback = {};
    gEng.outputFenced = false;
    ++gEng.paResets;
    const int32_t stage = gEng.stage;
    pulseSpeakerReset(gEng.lpiMap.va);
    initWsaAndSwr();
    gEng.stage = stage;
    return gEng.ampsReady;
}

static bool speakersFaulted()
{
    if (!x1eAudioGlinkIsUp() || !gEng.speakersActive) return false;
    bool bad = false;
    ++gEng.paChecks;
    for (unsigned i = 0; i < 4; ++i) {
        SwrMaster &bus = i < 2 ? gEng.swr0 : gEng.swr2;
        const uint8_t dev = (uint8_t)(1u + (i & 1u));
        uint8_t state = 0, err0 = 0, err1 = 0;
        if (!bus.readReg(dev, 0x3435u, &state) || !bus.readReg(dev, 0x3438u, &err0) || !bus.readReg(dev, 0x3439u, &err1))
            continue;
        __atomic_store_n(&gEng.ampState[i], (gEng.ampState[i] & 0xff00ffffu) | ((uint32_t)state << 16), __ATOMIC_RELEASE);
        __atomic_store_n(&gEng.ampDiag[i], (gEng.ampDiag[i] & 0xff0000ffu) | ((uint32_t)err0 << 16) | ((uint32_t)err1 << 8),
                         __ATOMIC_RELEASE);
        if (err0 || err1) bad = true;
    }
    return bad;
}

static void serviceOutput(bool want, uint64_t now)
{
    if (!want) {
        if (gEng.spkRunning) stopOutputPath();
        gEng.outputRejected = false;
        gEng.recovery.idle();
        return;
    }
    if (gEng.spkRunning) {
        if (!gEng.recovery.checkDue(now) || !gEng.recovery.checked(now, speakersFaulted())) return;
        ++gEng.paLost;
        readFaultCauses();
        IOLog("X1EAudio: speaker fault while playing diag=%x/%x/%x/%x irq=%x/%x/%x\n",
              gEng.ampDiag[0], gEng.ampDiag[1], gEng.ampDiag[2], gEng.ampDiag[3], gEng.irq0, gEng.irq1, gEng.sta1);
        stopOutputPath();
        gEng.outputRejected = true;
        gEng.recovery.failed(now);
        return;
    }
    if (!gEng.spkGraphOk) return;
    if (gEng.outputRejected) {
        if (!gEng.recovery.retryDue(now)) return;
        if (!resetSpeakerAmps()) {
            gEng.outputRejected = true;
            gEng.recovery.failed(now);
            return;
        }
        gEng.outputRejected = false;
    }
    startOutputPath();
    if (gEng.spkRunning) {
        gEng.recovery.started(now);
        return;
    }
    IOLog("X1EAudio: speaker start failed err=%d diag=%x/%x/%x/%x irq=%x/%x/%x try=%u\n", gEng.lastErr,
          gEng.ampDiag[0], gEng.ampDiag[1], gEng.ampDiag[2], gEng.ampDiag[3],
          gEng.irq0, gEng.irq1, gEng.sta1, gEng.recovery.tries);
    gEng.outputRejected = true;
    gEng.recovery.failed(now);
}

static void startInputPath()
{
    if (gEng.micRunning || !gEng.micGraphOk) return;
    if (!micGraphsCmd(X1E_AR_OP_GRAPH_PREPARE) || !micGraphsCmd(X1E_AR_OP_GRAPH_START)) return;
    gEng.capPos = framesNow();
    gEng.capture = {};
    gEng.micRunning = 1u;
    if (gEng.ctl) __atomic_or_fetch(&gEng.ctl->state, X1EAudioInputRunning, __ATOMIC_ACQ_REL);
    fillPeriods();
}

static void stopInputPath()
{
    if (!gEng.micRunning) return;
    if (gEng.ctl) __atomic_and_fetch(&gEng.ctl->state, ~X1EAudioInputRunning, __ATOMIC_ACQ_REL);
    gEng.micRunning = 0u;
    gEng.capture = {};
    micGraphsCmd(X1E_AR_OP_GRAPH_STOP);
}

static void handleCaptureAnswer(const X1EArAnswer &a)
{
    const uint32_t slot = a.token % kSlots;
    if (!gEng.dmaVa || a.status || a.address != kDspDmaAddr + kCapOffset + slot * kInPeriodBytes ||
        !a.data_bytes || a.data_bytes > kInPeriodBytes || a.data_bytes % (2u * kInCh)) {
        __atomic_add_fetch(&gEng.periodErrors, 1u, __ATOMIC_RELAXED);
        return;
    }
    gEng.readDone = gEng.readDone + 1u;
    const uint8_t *base = reinterpret_cast<const uint8_t *>(gEng.dmaVa + kCapOffset + slot * kInPeriodBytes);
    cacheInvalidate(base, kInPeriodBytes);
    const int16_t *src = reinterpret_cast<const int16_t *>(base);
    const uint32_t frames = a.data_bytes / (kInCh * 2u);

    uint64_t sum = 0;
    int32_t peak = 0;
    uint32_t nz = 0;
    for (uint32_t i = 0; i < frames * kInCh; ++i) {
        int32_t v = src[i] < 0 ? -src[i] : src[i];
        sum += (uint32_t)v;
        if (v > peak) peak = v;
        if (v) nz++;
    }
    if (peak > gEng.micPeak) gEng.micPeak = peak;
    if (frames) gEng.micMean = (int32_t)(sum / (frames * kInCh));
    gEng.micNonZero += nz;

    if (gEng.inRing && frames) {
        const uint32_t at = (uint32_t)(gEng.capPos % kRingFrames);
        const uint32_t head = (kRingFrames - at < frames) ? (kRingFrames - at) : frames;
        memcpy(gEng.inRing + at * kInCh, src, head * kInCh * 2u);
        if (head < frames)
            memcpy(gEng.inRing, src + head * kInCh, (frames - head) * kInCh * 2u);
        gEng.capPos += frames;
        if (gEng.ctl) {
            __atomic_add_fetch(&gEng.ctl->in_frames, frames, __ATOMIC_RELAXED);
            __atomic_store_n(&gEng.ctl->in_written, gEng.capPos, __ATOMIC_RELEASE);
        }
    }
}

static bool handlePeriodAnswer(const X1EArAnswer &answer)
{
    if (answer.opcode == X1E_AR_OP_WRITE_DONE) {
        if (!gEng.spkRunning || !gEng.playback.finish(answer.token))
            return true;
        if (answer.status || answer.address != kDspDmaAddr + (answer.token % kSlots) * kDspOutPeriodBytes) {
            gEng.badPlaybackPeriod = true;
            __atomic_add_fetch(&gEng.periodErrors, 1u, __ATOMIC_RELAXED);
            if (__atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE) == 1)
                cancelDout();
        } else {
            gEng.writeDone = gEng.writeDone + 1u;
            if (gEng.ctl)
                __atomic_add_fetch(&gEng.ctl->out_frames, kPeriodFrames, __ATOMIC_RELAXED);
        }
    } else if (answer.opcode == X1E_AR_OP_READ_DONE) {
        if (!gEng.micRunning || !gEng.capture.finish(answer.token))
            return true;
        handleCaptureAnswer(answer);
    } else {
        return false;
    }
    fillPeriods();
    return true;
}

static bool allocSharedRings()
{
    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    gEng.ctlDesc = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, 4096u, 4096u);
    gEng.outDesc = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, kRingFrames * kOutCh * 2u, 4096u);
    gEng.inDesc  = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, kRingFrames * kInCh * 2u, 4096u);
    if (!gEng.ctlDesc || !gEng.outDesc || !gEng.inDesc) return false;

    gEng.ctl = static_cast<X1EAudioControl *>(gEng.ctlDesc->getBytesNoCopy());
    gEng.outRing = static_cast<int16_t *>(gEng.outDesc->getBytesNoCopy());
    gEng.inRing  = static_cast<int16_t *>(gEng.inDesc->getBytesNoCopy());
    memset(gEng.ctl, 0, 4096u);
    memset(gEng.outRing, 0, kRingFrames * kOutCh * 2u);
    memset(gEng.inRing, 0, kRingFrames * kInCh * 2u);

    mach_timebase_info_data_t tb;
    clock_timebase_info(&tb);
    // Pure 64-bit math (no ___udivti3 in kext): ticksPerSec = 1e9 * denom / numer
    const uint64_t tps = (tb.numer ? (1000000000ULL * tb.denom) / tb.numer : 24000000ULL);
    gEng.ticksPerSec = tps ? tps : 24000000ULL;
    gEng.ticksPerFrameQ32 = ((gEng.ticksPerSec / kRate) << 32) +
                            (((gEng.ticksPerSec % kRate) << 32) / kRate);
    gEng.anchorHost = mach_absolute_time();

    gEng.ctl->magic = X1E_AUDIO_MAGIC;
    gEng.ctl->version = X1E_AUDIO_VERSION;
    gEng.ctl->rate = kRate;
    gEng.ctl->out_channels = kOutCh;
    gEng.ctl->in_channels = kInCh;
    gEng.ctl->period_frames = kPeriodFrames;
    gEng.ctl->ring_frames = kRingFrames;
    gEng.ctl->lead_frames = kLeadFrames;
    gEng.ctl->ticks_per_frame_q32 = gEng.ticksPerFrameQ32;
    gEng.ctl->out_anchor_host = gEng.anchorHost;
    gEng.ctl->in_anchor_host  = gEng.anchorHost;
    uint32_t st = 0;
    if (gEng.spkGraphOk) st |= X1EAudioOutputReady;
    if (gEng.micGraphOk) st |= X1EAudioInputReady;
    gEng.ctl->state = st;
    return true;
}

static void publishAudioService(); // defined after X1EAudio class

static bool runStepSmmuDma()
{
    gEng.stage = 10;
    const int rc = setupSmmuAndDma();
    if (rc != 0) {
        gEng.lastErr = rc;
        gEng.stage = -10;
        return false;
    }
    gEng.stage = 15;
    return true;
}

static bool runStepPrm()
{
    if (!x1eAudioGlinkIsUp()) { gEng.stage = -20; return false; }
    gEng.stage = 30;
    if (!bringUpPrm()) {
        IOLog("X1EAudio: PRM vote failed (mask=0x%x st=0x%x)\n", gEng.prmMask, gEng.prmStatus);
        gEng.stage = -30;
        return false;
    }
    gEng.stage = 35;
    IOLog("X1EAudio: PRM votes OK (mask=0x%x st=0x%x)\n", gEng.prmMask, gEng.prmStatus);
    return true;
}

static bool runStepGraphsAndServe()
{
    if (!gEng.smmuReady || !x1eAudioGlinkIsUp()) { gEng.stage = -59; return false; }
    gEng.stage = 60;
    if (!openAudioReachGraphs()) {
        gEng.stage = -60;
        return false;
    }
    if (!allocSharedRings()) {
        gEng.stage = -62;
        return false;
    }
    // Avoid a synthetic START/STOP before the first real playback. The
    // explicit audible self-test still uses the normal PA startup checks.
    if (gEng.ampsReady) gEng.routeBoot = rxRouteStatus(false);
    if (gEng.spkGraphOk && gEng.bootMode >= 4) {
        gEng.toneMode = true;
        startOutputPath();
        const uint64_t endMs = nowMs() + 500ULL;
        while (nowMs() < endMs && !(__atomic_load_n(&gEng.ctrlReq, __ATOMIC_ACQUIRE) & 4u)) {
            X1EArAnswer answer;
            if (popAnswer(answer, 20u))
                handlePeriodAnswer(answer);
            else
                fillPeriods();
        }
        gEng.toneMode = false;
        stopOutputPath();
    }
    if (gEng.micGraphOk && !(__atomic_load_n(&gEng.ctrlReq, __ATOMIC_ACQUIRE) & 4u)) {
        startInputPath();
        const uint64_t endMs = nowMs() + 600ULL;
        while (nowMs() < endMs && !(__atomic_load_n(&gEng.ctrlReq, __ATOMIC_ACQUIRE) & 4u)) {
            X1EArAnswer answer;
            if (popAnswer(answer, 20u))
                handlePeriodAnswer(answer);
            else
                fillPeriods();
        }
        stopInputPath();
    }
    IOLog("X1EAudio: self-test spk(ok=%u wr=%u/%u) mic(ok=%u rd=%u/%u peak=%d mean=%d nz=%u)\n",
          gEng.spkGraphOk, gEng.writeSent, gEng.writeDone,
          gEng.micGraphOk, gEng.readSent, gEng.readDone, gEng.micPeak, gEng.micMean, gEng.micNonZero);
    publishAudioService();
    gEng.stage = 70;
    IOLog("X1EAudio: serving CoreAudio HAL (stage=70)\n");
    return true;
}

static void workerThread(void *, wait_result_t)
{
    IOLog("X1EAudio: thread started (x1e-audio=%d, zero-MMIO until full ADSP PAS ready)\n", gEng.bootMode);
    gEng.stage = 1;

    if (gEng.bootMode >= 2) {
        // Wait for full ADSP PAS ready (gPas.stage >= 12) + adsp_apps GLINK UP + APM status=1
        gEng.stage = 5;
        for (unsigned w = 0; w < 600; ++w) {
            if (x1eAudioGlinkIsUp()) break;
            IOSleep(100);
        }
        if (x1eAudioGlinkIsUp()) {
            IOSleep(1500); // let full ADSP + sensors settle cleanly
            if (runStepSmmuDma() && runStepPrm()) {
                bringUpLpassHardware();
                if (gEng.bootMode >= 3) {
                    (void)runStepGraphsAndServe();
                }
            }
        } else {
            gEng.stage = -5;
        }
    }

    for (;;) {
        if (__atomic_load_n(&gEng.parkReq, __ATOMIC_ACQUIRE) != 0u) {
            /* M3: 系统睡眠期间停止音频流、取消 DOUT 看门狗并静默阻塞音频线程 */
            cancelDout();
            if (gEng.spkRunning) stopOutputPath();
            if (gEng.micRunning) stopInputPath();
            __atomic_store_n(&gEng.workerParked, 1u, __ATOMIC_RELEASE);
            if (gEng.lock) {
                IOLockLock(gEng.lock);
                while (__atomic_load_n(&gEng.parkReq, __ATOMIC_ACQUIRE) != 0u) {
                    IOLockSleep(gEng.lock, (void *)&gEng.parkReq, THREAD_UNINT);
                }
                IOLockUnlock(gEng.lock);
            } else {
                while (__atomic_load_n(&gEng.parkReq, __ATOMIC_ACQUIRE) != 0u)
                    IOSleep(20);
            }
            __atomic_store_n(&gEng.workerParked, 0u, __ATOMIC_RELEASE);
            gEng.recovery.idle();
            continue;
        }
        const uint32_t sreq = __atomic_exchange_n(&gEng.stepReq, 0u, __ATOMIC_ACQ_REL);
        const uint32_t creq = __atomic_exchange_n(&gEng.ctrlReq, 0u, __ATOMIC_ACQ_REL);
        if (creq & 4u) {
            gEng.outputRejected = false;
            gEng.recovery.idle();
            gEng.probes = {};
            gEng.toneMode = false;
            __atomic_store_n(&gEng.halWant, 0u, __ATOMIC_RELEASE);
            cancelDout();
            stopOutputPath();
            stopInputPath();
            continue;
        }
        if (sreq == 61u) {
            cancelDout();
        } else if (sreq == 60u) {
            startDoutTrial();
        } else if (sreq && (gEng.spkRunning || gEng.micRunning || gEng.stage == 70)) {
            IOLog("X1EAudio: ignored repeated bring-up step %u while serving\n", sreq);
        } else if (sreq == 10u) {
            (void)runStepSmmuDma();
        } else if (sreq == 20u) {
            (void)runStepPrm();
        } else if (sreq == 31u) {
            gEng.stage = 41; voteWsaRails();
        } else if (sreq == 32u) {
            initLpiPins();
        } else if (sreq == 33u) {
            initVaMacro();
        } else if (sreq == 34u) {
            initWsaAndSwr();
        } else if (sreq == 30u) {
            bringUpLpassHardware();
        } else if (sreq == 40u) {
            (void)runStepGraphsAndServe();
        } else if (sreq == 50u) {
            if (runStepSmmuDma() && runStepPrm()) {
                bringUpLpassHardware();
                (void)runStepGraphsAndServe();
            }
        }

        const uint64_t now = nowMs();
        const uint32_t hal = __atomic_load_n(&gEng.halWant, __ATOMIC_ACQUIRE);
        const uint32_t want = gEng.probes.demand(now, creq, hal);
        gEng.toneMode = now < gEng.probes.toneUntil;
        if ((creq & 2u) && gEng.micGraphOk) {
            gEng.micPeak = 0; gEng.micMean = 0; gEng.micNonZero = 0;
        }
        if (creq & 8u)
            sampleAmplifiers();
        if (__atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE) == 1) {
            if (!gEng.spkRunning || gEng.writeDone != gEng.doutLastWrite) {
                gEng.doutLastWrite = gEng.writeDone;
                gEng.doutProgressMs = now;
            }
            if (gEng.stage != 70 || !x1eAudioGlinkIsUp() || now - gEng.doutProgressMs >= 250u)
                cancelDout();
        }

        serviceOutput((want & 1u) != 0u, now);

        if ((want & 2u) && !gEng.micRunning) startInputPath();
        else if (!(want & 2u) && gEng.micRunning) stopInputPath();

        X1EArAnswer answer;
        if (popAnswer(answer, (gEng.spkRunning || gEng.micRunning) ? 10u : 100u, hal))
            handlePeriodAnswer(answer);
        else
            fillPeriods();
    }
}

static inline void formatStatus(char *buf, size_t cap)
{
    const uint32_t failurePort = __atomic_load_n(&gEng.doutFailurePort, __ATOMIC_ACQUIRE);
    snprintf(buf, cap,
        "mode=%d st=%d err=%d smmu=0x%x(cb=%u,pa=0x%llx) prm=0x%x(st=0x%x) rail=0x%x "
        "swr0(v=0x%x,l=0x%x,d=0x%x,n=%u,id0=0x%llx,id1=0x%llx) "
        "swr2(v=0x%x,l=0x%x,d=0x%x,n=%u,id0=0x%llx,id1=0x%llx) "
        "mh=0x%x gs=0x%x spk(ok=%u,run=%u,wr=%u/%u) mic(ok=%u,run=%u,rd=%u/%u,pk=%d,mn=%d,nz=%u) "
        "gpr(rx=%u,op=0x%x,st=0x%x) hal=%u dout=%d periodErr=%u pcmNZ=%u doutFail=%u/0x%x/0x%x/0x%x "
        "rdTimeouts=%u/%u bsw=%u/%u spkHw=%u amp=%x/%x/%x/%x diag=%x/%x/%x/%x"
        " paFail=%u paUnknown=%u diagValid=%x sample=%u fenceOut=%u"
        " paAck=%u/%x/%x paStart=%u/%x paStop=%x paBlock=%u rx=%x/%x/%x/%x/%x arm=%u/%u/%x irq=%x/%x/%x"
        " paReset=%u paCheck=%u paLost=%u supply=%u%u%u%u(%x/%x/%x/%x)",
        gEng.bootMode, gEng.stage, gEng.lastErr, gEng.smmuMask, gEng.smmuBank,
        (unsigned long long)gEng.dmaPa, gEng.prmMask, gEng.prmStatus, gEng.railMask,
        gEng.swr0.version, gEng.swr0.linkStatus, gEng.swr0.devStatus, gEng.swr0.slaveCount,
        (unsigned long long)gEng.swr0.devId[0], (unsigned long long)gEng.swr0.devId[1],
        gEng.swr2.version, gEng.swr2.linkStatus, gEng.swr2.devStatus, gEng.swr2.slaveCount,
        (unsigned long long)gEng.swr2.devId[0], (unsigned long long)gEng.swr2.devId[1],
        gEng.memHandle, gEng.graphSteps, gEng.spkGraphOk, gEng.spkRunning, gEng.writeSent, gEng.writeDone,
        gEng.micGraphOk, gEng.micRunning, gEng.readSent, gEng.readDone, gEng.micPeak, gEng.micMean, gEng.micNonZero,
        gEng.gprRxTotal, gEng.lastGprOp, gEng.lastGprSt, gEng.halClients,
        __atomic_load_n(&gEng.doutState, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.periodErrors, __ATOMIC_RELAXED),
        __atomic_load_n(&gEng.nonzeroPeriods, __ATOMIC_RELAXED),
        failurePort >> 16, failurePort & 0xffffu,
        __atomic_load_n(&gEng.doutExpected, __ATOMIC_RELAXED),
        __atomic_load_n(&gEng.doutActual, __ATOMIC_RELAXED), gEng.swr0.rdTimeouts, gEng.swr2.rdTimeouts,
        gEng.swr0.bankSwitches, gEng.swr2.bankSwitches, gEng.speakersActive ? 1u : 0u,
        __atomic_load_n(&gEng.ampState[0], __ATOMIC_ACQUIRE), __atomic_load_n(&gEng.ampState[1], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampState[2], __ATOMIC_ACQUIRE), __atomic_load_n(&gEng.ampState[3], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampDiag[0], __ATOMIC_ACQUIRE), __atomic_load_n(&gEng.ampDiag[1], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampDiag[2], __ATOMIC_ACQUIRE), __atomic_load_n(&gEng.ampDiag[3], __ATOMIC_ACQUIRE),
        gEng.paFault, gEng.paUnknown, gEng.diagValid, gEng.sampleSeq, (unsigned)gEng.outputFenced,
        gEng.paAckCount, gEng.paAckLast, gEng.paAckPending, gEng.paStarted,
        gEng.paStartMask, gEng.paStopMask, gEng.paGuardFault, gEng.routeBoot, gEng.routePre,
        gEng.routeOn, gEng.routeReady, gEng.routeOff, gEng.primed, gEng.phaseAt, gEng.fsmAt,
        gEng.irq0, gEng.irq1, gEng.sta1, gEng.paResets, gEng.paChecks, gEng.paLost,
        gEng.ampSupply[0], gEng.ampSupply[1], gEng.ampSupply[2], gEng.ampSupply[3],
        gEng.ampSupplyRaw[0], gEng.ampSupplyRaw[1], gEng.ampSupplyRaw[2], gEng.ampSupplyRaw[3]);
}

static inline void prepareForSystemSleep()
{
    const uint32_t mode = __atomic_load_n(&gEng.sleepMode, __ATOMIC_ACQUIRE);
    if (mode == 0u || gEng.bootMode == 0 || !gEng.lock)
        return;
    if (__atomic_load_n(&gEng.suspended, __ATOMIC_ACQUIRE) != 0u)
        return;
    const uint64_t t0 = nowMs();
    __atomic_store_n(&gEng.parkReq, 1u, __ATOMIC_RELEASE);
    IOLockLock(gEng.lock);
    IOLockWakeup(gEng.lock, &gEng.rxHead, false);
    IOLockUnlock(gEng.lock);
    for (uint32_t w = 0u; w < 300u; w += 5u) {
        if (__atomic_load_n(&gEng.workerParked, __ATOMIC_ACQUIRE) != 0u)
            break;
        IOSleep(5);
    }
    x1eSleepStep("audio: worker parked=%u after %llu ms, clocks=%#x", __atomic_load_n(&gEng.workerParked, __ATOMIC_ACQUIRE),
                 static_cast<unsigned long long>(nowMs() - t0), gEng.prmMask);
    /* 先停止 SoundWire 总线主控时钟，避免外部 LDO 断电后总线持续轮询报错 */
    if (gEng.swr0.mmio.va) wr32(gEng.swr0.mmio.va, 0x5060u, 0u);
    if (gEng.swr2.mmio.va) wr32(gEng.swr2.mmio.va, 0x5060u, 0u);
    x1eSleepStep("audio: soundwire stopped");
    if (gEng.railMask != 0u) {
        gEng.ampsReady = false; // set again once the chips are initialised after wake
        setWsaRailsPower(false);
    }
    x1eSleepStep("audio: amplifiers off");
    uint32_t relMask = 0u;
    if (mode >= 2u && gEng.prmMask != 0u && x1eAudioGlinkIsUp()) {
        /* 关闭 WSA Macro 内部 SWR/MCLK 门控后再释放 ADSP PRM 全部 13 路投票 */
        if (gEng.wsa0Map.va) {
            wr32(gEng.wsa0Map.va, 0x008u, rd32(gEng.wsa0Map.va, 0x008u) & ~1u);
            wr32(gEng.wsa0Map.va, 0x000u, rd32(gEng.wsa0Map.va, 0x000u) & ~1u);
        }
        if (gEng.wsa2Map.va) {
            wr32(gEng.wsa2Map.va, 0x008u, rd32(gEng.wsa2Map.va, 0x008u) & ~1u);
            wr32(gEng.wsa2Map.va, 0x000u, rd32(gEng.wsa2Map.va, 0x000u) & ~1u);
        }
        x1eSleepStep("audio: macros gated");
        relMask = releasePrm();
        if (relMask != 0u) {
            __atomic_store_n(&gEng.prmReleased, 1u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gEng.prmReleaseOk, 1ULL, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&gEng.suspended, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gEng.sleepOk, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&gEng.lastSleepMs, nowMs() - t0, __ATOMIC_RELEASE);
    if (X1EPlatformShared *shared = x1ePlatformShared())
        __atomic_fetch_or(&shared->sleepQuiesceMask, 1u << 6, __ATOMIC_RELEASE);
    IOLog("X1EAudio: PreSleep done in %llu ms (mode=%u parked=%u rails_off=%u prm_rel=%#x rem=%#x)\n",
          static_cast<unsigned long long>(__atomic_load_n(&gEng.lastSleepMs, __ATOMIC_RELAXED)),
          mode,
          __atomic_load_n(&gEng.workerParked, __ATOMIC_ACQUIRE),
          __atomic_load_n(&gEng.railsOff, __ATOMIC_ACQUIRE),
          relMask, gEng.prmMask);
}

static inline void resumeFromSystemSleep()
{
    if (__atomic_load_n(&gEng.suspended, __ATOMIC_ACQUIRE) == 0u)
        return;
    const uint64_t t0 = nowMs();
    if (X1EPlatformShared *shared = x1ePlatformShared())
        __atomic_fetch_and(&shared->sleepQuiesceMask, ~(1u << 6), __ATOMIC_RELEASE);
    const bool wasPrmReleased = (__atomic_load_n(&gEng.prmReleased, __ATOMIC_ACQUIRE) != 0u);
    const bool wasRailsOff = (__atomic_load_n(&gEng.railsOff, __ATOMIC_ACQUIRE) != 0u);
    bool prmOk = !wasPrmReleased;
    if (wasPrmReleased && x1eAudioGlinkIsUp()) {
        prmOk = bringUpPrm();
        if (prmOk) {
            __atomic_store_n(&gEng.prmReleased, 0u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gEng.prmRestoreOk, 1ULL, __ATOMIC_RELAXED);
        }
    }
    if (wasRailsOff) {
        setWsaRailsPower(true);
    }
    /* LDO 断电或 PRM 释放后需严格按序重初始化 LPI/VA/WSA/SWR 与 4 颗 WSA884x 功放，同时保留原 stage */
    if ((wasRailsOff || wasPrmReleased) && prmOk && gEng.stage >= 50) {
        const int32_t savedStage = gEng.stage;
        initLpiPins();
        initVaMacro();
        initWsaAndSwr();
        gEng.stage = savedStage;
    }
    __atomic_store_n(&gEng.parkReq, 0u, __ATOMIC_RELEASE);
    if (gEng.lock) {
        IOLockLock(gEng.lock);
        IOLockWakeup(gEng.lock, (void *)&gEng.parkReq, false);
        IOLockUnlock(gEng.lock);
    }
    __atomic_store_n(&gEng.suspended, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gEng.wakeOk, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&gEng.lastWakeMs, nowMs() - t0, __ATOMIC_RELEASE);
    IOLog("X1EAudio: PostWake done in %llu ms (prm=%#x rail=0x%x prm_ok=%u)\n",
          static_cast<unsigned long long>(__atomic_load_n(&gEng.lastWakeMs, __ATOMIC_RELAXED)),
          gEng.prmMask, gEng.railMask, prmOk ? 1u : 0u);
}

static inline void formatSleepStats(char *buf, size_t cap)
{
    snprintf(buf, cap,
             "mode=%u susp=%u parked=%u rails_off=%u rail=0x%x prm=0x%x prm_rel=%u rel_ok=%llu rst_ok=%llu sleep_ok=%llu wake_ok=%llu last_sleep_ms=%llu last_wake_ms=%llu",
             __atomic_load_n(&gEng.sleepMode, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gEng.suspended, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gEng.workerParked, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gEng.railsOff, __ATOMIC_ACQUIRE),
             gEng.railMask, gEng.prmMask,
             __atomic_load_n(&gEng.prmReleased, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gEng.prmReleaseOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gEng.prmRestoreOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gEng.sleepOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gEng.wakeOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gEng.lastSleepMs, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gEng.lastWakeMs, __ATOMIC_RELAXED)));
}

static inline void formatRegs(char *buf, size_t cap)
{
    if (!buf || !cap) return;
    if (__atomic_load_n(&gEng.prmReleased, __ATOMIC_ACQUIRE)) { // clocks off: the macros would fault
        snprintf(buf, cap, "asleep\n");
        return;
    }
    size_t pos = 0;
    auto advance = [&](int n) {
        if (n > 0) pos += ((size_t)n < (cap - pos)) ? (size_t)n : (cap - pos - 1u);
    };
    advance(snprintf(buf + pos, cap - pos,
        "chMask=0x%x spkHw=%u amp=%x/%x/%x/%x diag=%x/%x/%x/%x\n",
        __atomic_load_n(&gEng.chMask, __ATOMIC_ACQUIRE) & 0xFu,
        gEng.speakersActive ? 1u : 0u,
        __atomic_load_n(&gEng.ampState[0], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampState[1], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampState[2], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampState[3], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampDiag[0], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampDiag[1], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampDiag[2], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gEng.ampDiag[3], __ATOMIC_ACQUIRE)));

    const uintptr_t wsaBases[2] = { gEng.wsa0Map.va, gEng.wsa2Map.va };
    const char *wsaNames[2] = { "wsa0", "wsa2" };
    for (unsigned i = 0; i < 2u && pos < cap; ++i) {
        const uintptr_t w = wsaBases[i];
        if (!w) {
            advance(snprintf(buf + pos, cap - pos, "%s=unmapped\n", wsaNames[i]));
            continue;
        }
        advance(snprintf(buf + pos, cap - pos,
            "%s: 000=%02x 004=%02x 008=%02x 088=%02x 100=%02x 108=%02x "
            "rx0(%02x,%02x,%02x,v=%02x,s3=%02x,d=%02x) "
            "rx1(%02x,%02x,%02x,v=%02x,s3=%02x,d=%02x) "
            "bst(%02x/%02x,%02x/%02x)\n",
            wsaNames[i],
            rd32(w, 0x000u) & 0xFFu, rd32(w, 0x004u) & 0xFFu, rd32(w, 0x008u) & 0xFFu,
            rd32(w, 0x088u) & 0xFFu, rd32(w, 0x100u) & 0xFFu, rd32(w, 0x108u) & 0xFFu,
            rd32(w, 0x400u) & 0xFFu, rd32(w, 0x404u) & 0xFFu, rd32(w, 0x408u) & 0xFFu,
            rd32(w, 0x414u) & 0xFFu, rd32(w, 0x430u) & 0xFFu, rd32(w, 0x44Cu) & 0xFFu,
            rd32(w, 0x480u) & 0xFFu, rd32(w, 0x484u) & 0xFFu, rd32(w, 0x488u) & 0xFFu,
            rd32(w, 0x494u) & 0xFFu, rd32(w, 0x4B0u) & 0xFFu, rd32(w, 0x4CCu) & 0xFFu,
            rd32(w, 0x500u) & 0xFFu, rd32(w, 0x504u) & 0xFFu,
            rd32(w, 0x540u) & 0xFFu, rd32(w, 0x544u) & 0xFFu));
    }

    const SwrMaster *swrs[2] = { &gEng.swr0, &gEng.swr2 };
    const char *swrNames[2] = { "swr0", "swr2" };
    for (unsigned i = 0; i < 2u && pos < cap; ++i) {
        const SwrMaster *s = swrs[i];
        const uintptr_t m = s->mmio.va;
        if (!m) {
            advance(snprintf(buf + pos, cap - pos, "%s=unmapped\n", swrNames[i]));
            continue;
        }
        const uint32_t bank = rd32(m, 0x104Cu) & 1u;
        const uint32_t boff = 0x40u * bank;
        advance(snprintf(buf + pos, cap - pos,
            "%s: bk=%u f0=%x f1=%x dev=%x d1=%llx d2=%llx "
            "p1=%x p2=%x p3=%x p4=%x p5=%x p6=%x p7=%x hc=%x/%x/%x\n",
            swrNames[i], bank,
            rd32(m, 0x101Cu) & 0xFFu, rd32(m, 0x105Cu) & 0xFFu, rd32(m, 0x1090u),
            (unsigned long long)s->devIdByNum[1], (unsigned long long)s->devIdByNum[2],
            rd32(m, 0x1124u + boff), rd32(m, 0x1224u + boff), rd32(m, 0x1324u + boff),
            rd32(m, 0x1424u + boff), rd32(m, 0x1524u + boff), rd32(m, 0x1624u + boff),
            rd32(m, 0x1724u + boff),
            rd32(m, 0x1134u + boff) & 0xFFu, rd32(m, 0x1434u + boff) & 0xFFu,
            rd32(m, 0x1734u + boff) & 0xFFu));
    }
}

static inline void startIfEnabled()
{
    // Default mode=1 (zero-MMIO dormant until explicitly triggered via sysctl debug.x1e_audio_ctrl)
    // so boot-args stays <= 993 B with zero extra boot-arg bytes needed.
    // Pass x1e-audio=0 to disable completely, or x1e-audio=3 for auto bring-up after full ADSP PAS.
    uint32_t mode = 1u;
    (void)PE_parse_boot_argn("x1e-audio", &mode, sizeof(mode));
    uint32_t sleepMode = x1epower::sleepDefault(2u);
    PE_parse_boot_argn("x1e-audio-sleep-mode", &sleepMode, sizeof(sleepMode));
    if (sleepMode <= 2u) {
        __atomic_store_n(&gEng.sleepMode, sleepMode, __ATOMIC_RELEASE);
    }
    if (mode == 0u) return;
    gEng.bootMode = (int32_t)mode;
    gEng.lock = IOLockAlloc();
    if (!gEng.lock) return;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(workerThread, nullptr, &th) == KERN_SUCCESS)
        thread_deallocate(th);
}

} // namespace x1e_audio

// ---- IOService + IOUserClient for CoreAudio HAL plugin (adapted from UniXNU-sheng ShengAudioService.cpp) ----
class X1EAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(X1EAudioUserClient)
    volatile uint32_t fClosed = 0u;
public:
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) override { return IOUserClient::init(); }
    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        __atomic_store_n(&fClosed, 0u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&x1e_audio::gEng.halClients, 1u, __ATOMIC_ACQ_REL);
        return true;
    }
    IOReturn clientClose() override {
        if (x1e_audio::AudioClientRefcount::releaseClient(
                fClosed, x1e_audio::gEng.halClients, x1e_audio::gEng.halWant) &&
            x1e_audio::gEng.lock) {
            IOLockLock(x1e_audio::gEng.lock);
            IOLockWakeup(x1e_audio::gEng.lock, &x1e_audio::gEng.rxHead, false);
            IOLockUnlock(x1e_audio::gEng.lock);
        }
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOBufferMemoryDescriptor *d = nullptr;
        if (type == X1EAudioMemoryControl) d = x1e_audio::gEng.ctlDesc;
        else if (type == X1EAudioMemoryOutput) d = x1e_audio::gEng.outDesc;
        else if (type == X1EAudioMemoryInput) d = x1e_audio::gEng.inDesc;
        if (!d) return kIOReturnNoMemory;
        d->retain();
        *memory = d;
        *options = 0;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        switch (selector) {
        case X1EAudioStartOutput: __atomic_or_fetch(&x1e_audio::gEng.halWant, 1u, __ATOMIC_ACQ_REL); break;
        case X1EAudioStopOutput:  __atomic_and_fetch(&x1e_audio::gEng.halWant, ~1u, __ATOMIC_ACQ_REL); break;
        case X1EAudioStartInput:  __atomic_or_fetch(&x1e_audio::gEng.halWant, 2u, __ATOMIC_ACQ_REL); break;
        case X1EAudioStopInput:   __atomic_and_fetch(&x1e_audio::gEng.halWant, ~2u, __ATOMIC_ACQ_REL); break;
        default: return kIOReturnBadArgument;
        }
        if (x1e_audio::gEng.lock) {
            IOLockLock(x1e_audio::gEng.lock);
            IOLockWakeup(x1e_audio::gEng.lock, &x1e_audio::gEng.rxHead, false);
            IOLockUnlock(x1e_audio::gEng.lock);
        }
        return kIOReturnSuccess;
    }
};

class X1EAudio : public IOService {
    OSDeclareDefaultStructors(X1EAudio)
public:
    bool publish() {
        if (!init()) return false;
        setProperty("NativeSandboxGrantProcess",
                    "coreaudiod,com.apple.audio.Core-Audio-Driver-Service.helper");
        IOService *root = IOService::getPlatform();
        if (!root || !attach(root)) return false;
        registerService();
        return true;
    }
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override {
        auto *uc = new X1EAudioUserClient;
        if (!uc) return kIOReturnNoMemory;
        if (!uc->initWithTask(owningTask, securityID, type, properties) ||
            !uc->attach(this) || !uc->start(this)) {
            uc->release();
            return kIOReturnError;
        }
        *handler = uc;
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(X1EAudioUserClient, IOUserClient)
OSDefineMetaClassAndStructors(X1EAudio, IOService)

namespace x1e_audio {
static void publishAudioService()
{
    if (gService) return;
    auto *svc = new X1EAudio;
    if (svc && svc->publish()) {
        gService = svc;
    } else if (svc) {
        svc->release();
    }
}
} // namespace x1e_audio
