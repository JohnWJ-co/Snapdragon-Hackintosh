/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4R1Kernel.h: 内核侧 R1 运行时集成（MMIO 窗口、APPS SMMU-500、DMA 池、
 * 根 Router 枚举、10,000 次压测、以及兼容系统信息面板的 IOThunderbolt* 对象）。
 *
 * 仅在 X1E_USB4_R1=1 构建时包含。
 */
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/sha2.h>
#include <libkern/libkern.h>
#include <sys/systm.h>

#include "X1EUsb4McuRuntime.h"
#include "X1EUsb4NhiRuntime.h"
#include "X1EUsb4NhiDataRing.h"
#include "X1EUsb4Registry.h"
#include "X1EUsb4Retimer.h"
#include "X1EUsb4RegLog.h"
#include "X1EUsb4Lab.h"
#include "X1EUsb4XDomain.h"
#include "X1EUsb4Ip.h"
#include "X1EUsb4Cable.h"
#include "X1EUsb4Net.h"
#include "X1EUsb4RxPolicy.h"
#define X1E_USB4_KERNEL 1
#include "X1EUsb4Downstream.h"
#include "X1EUsb4PcieTunnel.h"
#include "X1EUsb4NvmeBlock.h"
#include "../native-display/X1EPanPort.h"
#include "../native-display/X1ETypecPanSnapshot.h"
#include "QcomRpmh.h"
#include "X1EPlatformShared.h"

extern "C" {
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *outReadback, uint64_t *outRouter);
void thread_set_thread_name(thread_t th, const char *name);
}

// 兼容系统信息“雷电/USB4”面板（SPThunderboltReporter）的同名 IOService 子类与最小只读 UserClient。
// KC 底包不含 IOThunderboltFamily（U0.e 实测），故无命名冲突；仅在根 Router 真实枚举成功后发布。
using TbUcConfigReadFn = IOReturn (*)(void *ctx, uint64_t route, uint32_t port, uint32_t space,
                                      uint32_t offset, uint64_t userBuf, uint32_t lengthDw);
using TbUcFindCapFn    = IOReturn (*)(void *ctx, uint64_t route, uint32_t port, uint32_t space,
                                      uint32_t capMask, uint32_t capVal, uint64_t *outOff);

class IOThunderboltController : public IOService {
    OSDeclareDefaultStructors(IOThunderboltController)
public:
    void *fR1Ctx = nullptr;
    TbUcConfigReadFn fConfigReadFn = nullptr;
    TbUcFindCapFn fFindCapFn = nullptr;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
};

class IOThunderboltFamilyUserClient : public IOUserClient {
    OSDeclareDefaultStructors(IOThunderboltFamilyUserClient)
private:
    IOThunderboltController *fOwner = nullptr;
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
};
OSDefineMetaClassAndStructors(IOThunderboltFamilyUserClient, IOUserClient)
OSDefineMetaClassAndStructors(IOThunderboltController, IOService)

inline bool IOThunderboltFamilyUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    if (type != 0x2au) return false;
    return IOUserClient::initWithTask(owningTask, securityID, type, properties);
}
inline bool IOThunderboltFamilyUserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) return false;
    fOwner = OSDynamicCast(IOThunderboltController, provider);
    return fOwner != nullptr;
}
inline void IOThunderboltFamilyUserClient::stop(IOService *provider)
{
    fOwner = nullptr;
    IOUserClient::stop(provider);
}
inline IOReturn IOThunderboltFamilyUserClient::clientClose()
{
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}
inline IOReturn IOThunderboltFamilyUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                              IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!args || !fOwner) return kIOReturnBadArgument;
    void *ctx = __atomic_load_n(&fOwner->fR1Ctx, __ATOMIC_ACQUIRE);
    if (!ctx) return kIOReturnNotReady;
    if (selector == 0u) {
        // configRead(route, port, space, offset, userBuf, lengthDw) — 严格只读且仅限本地 route=0
        if (args->scalarInputCount != 6u || !fOwner->fConfigReadFn) return kIOReturnBadArgument;
        const uint64_t route    = args->scalarInput[0];
        const uint32_t port     = static_cast<uint32_t>(args->scalarInput[1]);
        const uint32_t space    = static_cast<uint32_t>(args->scalarInput[2]);
        const uint32_t offset   = static_cast<uint32_t>(args->scalarInput[3]);
        const uint64_t userBuf  = args->scalarInput[4];
        const uint32_t lengthDw = static_cast<uint32_t>(args->scalarInput[5]);
        if ((route != 0ULL && route != 2ULL) || space > 3u || lengthDw == 0u || lengthDw > 16u || userBuf == 0ULL)
            return kIOReturnBadArgument;
        return fOwner->fConfigReadFn(ctx, route, port, space, offset, userBuf, lengthDw);
    }
    if (selector == 5u) {
        // findCapability(route, port, space, capMask, capVal) -> capOff
        if (args->scalarInputCount != 5u || args->scalarOutputCount < 1u || !fOwner->fFindCapFn)
            return kIOReturnBadArgument;
        const uint64_t route   = args->scalarInput[0];
        const uint32_t port    = static_cast<uint32_t>(args->scalarInput[1]);
        const uint32_t space   = static_cast<uint32_t>(args->scalarInput[2]);
        const uint32_t capMask = static_cast<uint32_t>(args->scalarInput[3]);
        const uint32_t capVal  = static_cast<uint32_t>(args->scalarInput[4]);
        if ((route != 0ULL && route != 2ULL) || space > 3u) return kIOReturnBadArgument;
        uint64_t outOff = 0ULL;
        const IOReturn kr = fOwner->fFindCapFn(ctx, route, port, space, capMask, capVal, &outOff);
        if (kr == kIOReturnSuccess) args->scalarOutput[0] = outOff;
        return kr;
    }
    return kIOReturnUnsupported;
}
inline IOReturn IOThunderboltController::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                                       OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (type != 0x2au) return kIOReturnUnsupported;
    auto *uc = new IOThunderboltFamilyUserClient;
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties)) { uc->release(); return kIOReturnError; }
    if (!uc->attach(this)) { uc->release(); return kIOReturnError; }
    if (!uc->start(this)) { uc->detach(this); uc->release(); return kIOReturnError; }
    *handler = uc;
    return kIOReturnSuccess;
}

class IOThunderboltSwitch : public IOService {
    OSDeclareDefaultStructors(IOThunderboltSwitch)
};
OSDefineMetaClassAndStructors(IOThunderboltSwitch, IOService)

class IOThunderboltSwitchOS : public IOThunderboltSwitch {
    OSDeclareDefaultStructors(IOThunderboltSwitchOS)
};
OSDefineMetaClassAndStructors(IOThunderboltSwitchOS, IOThunderboltSwitch)

class IOThunderboltSwitchUSB4 : public IOThunderboltSwitchOS {
    OSDeclareDefaultStructors(IOThunderboltSwitchUSB4)
};
OSDefineMetaClassAndStructors(IOThunderboltSwitchUSB4, IOThunderboltSwitchOS)

class IOThunderboltPort : public IOService {
    OSDeclareDefaultStructors(IOThunderboltPort)
};
OSDefineMetaClassAndStructors(IOThunderboltPort, IOService)

class IOThunderboltLocalNode : public IOService {
    OSDeclareDefaultStructors(IOThunderboltLocalNode)
};
OSDefineMetaClassAndStructors(IOThunderboltLocalNode, IOService)

class IOThunderboltXDomainLink : public IOService {
    OSDeclareDefaultStructors(IOThunderboltXDomainLink)
};
OSDefineMetaClassAndStructors(IOThunderboltXDomainLink, IOService)

class IOThunderboltXDomainService : public IOService {
    OSDeclareDefaultStructors(IOThunderboltXDomainService)
};
OSDefineMetaClassAndStructors(IOThunderboltXDomainService, IOService)

namespace x1e_usb4_r1 {

using namespace x1e_usb4;

static constexpr uint64_t kAppsSmmuPhys = 0x15000000ULL;
static constexpr uint32_t kAppsSmmuSize = 0x00100000u;
static constexpr uint16_t kPort0NhiSid  = 0x1440u;
// ARM SMMUv2 CBn_FSR 真实故障位掩码（排除只读 FORMAT=BIT10/0x400 状态位）
static constexpr uint32_t kSmmuFaultMask = 0xC00001FEu;

inline void cleanCacheNoBarrier(const void *ptr, size_t len)
{
    uintptr_t a = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
    uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + len + 63ULL) & ~63ULL;
    for (; a < end; a += 64ULL)
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
}

inline void invCacheNoBarrier(const void *ptr, size_t len)
{
    uintptr_t a = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
    uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + len + 63ULL) & ~63ULL;
    for (; a < end; a += 64ULL)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
}

inline void cleanCache(const void *ptr, size_t len)
{
    cleanCacheNoBarrier(ptr, len);
    __asm__ volatile("dsb sy" ::: "memory");
}

inline void invCache(const void *ptr, size_t len)
{
    invCacheNoBarrier(ptr, len);
    __asm__ volatile("dsb sy" ::: "memory");
}

struct MmioWin {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    uint32_t size = 0;

    bool open(uint64_t phys, uint32_t sz, bool ro = false)
    {
        if (va) return true;
        auto *md = IOMemoryDescriptor::withPhysicalAddress(phys, sz, ro ? kIODirectionIn : kIODirectionInOut);
        if (!md) return false;
        map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | (ro ? kIOMapReadOnly : 0));
        md->release();
        if (!map || !map->getVirtualAddress() || map->getLength() != sz) {
            if (map) { map->release(); map = nullptr; }
            return false;
        }
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        size = sz;
        return true;
    }

    void close()
    {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
        size = 0;
    }

    uint32_t rd(uint32_t off) const
    {
        if (!va || (off & 3u) || off > size - 4u) return 0xFFFFFFFFu;
        const uint32_t v = *reinterpret_cast<volatile uint32_t *>(va + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }

    void wr(uint32_t off, uint32_t v) const
    {
        if (!va || (off & 3u) || off > size - 4u) return;
        __asm__ volatile("dsb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(va + off) = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

// 链路建立时给 NoC BCM 的投票值（RPMh BCM 命令字：bit30 commit、bit29 valid、[27:14] vote_x、[13:0] vote_y）。
// 运行时可经 debug.x1e_usb4_bcm 写 "ALL=0x..." 修改，之后的重连沿用新值。
inline volatile uint32_t gUsb4BcmBootVote = 0x61000400u;
inline constexpr const char *kUsb4BcmNames[6] = { "CN0", "SH0", "MC0", "SN0", "SB0", "US0" };

// The last few register pictures, filled one after another; read through debug.x1e_usb4_reglog.
inline constexpr uint32_t kRegPictures = 16u;
// Port 0 kept SYS running until branch shutdown in three mode-1 cycles. "m 0" selects the old order.
inline uint32_t gUsb4OffMode = kOffHoldMisc;
inline RegPicture *gRegPictures = nullptr;
inline uint32_t gRegPictureSeq = 0u;

struct R1KernelBus {
    uint32_t targetPort = 0u;
    MmioWin gcc{}, tcsr{}, rtr{}, tlmm{}, phy{}, aux{}, i2c{}, smmu{};
    IOBufferMemoryDescriptor *smmuL1 = nullptr;
    IOBufferMemoryDescriptor *dmaPool = nullptr;
    IOMemoryMap *dmaMap = nullptr;
    uint8_t *dmaVa = nullptr;
    uint64_t dmaPa = 0;
    bool dmaNonCacheable = false;
    IOBufferMemoryDescriptor *dataDescPool = nullptr;
    IOMemoryMap *dataDescMap = nullptr;
    uint8_t *dataDescVa = nullptr;
    uint64_t dataDescPa = 0;
    bool dataDescNonCacheable = false;
    IOBufferMemoryDescriptor *dataTxBufPool = nullptr;
    uint8_t *dataTxBufVa = nullptr;
    uint64_t dataTxBufPa = 0;
    IOBufferMemoryDescriptor *dataRxBufPool = nullptr;
    uint8_t *dataRxBufVa = nullptr;
    uint64_t dataRxBufPa = 0;
    bool dataBufNonCacheable = false;
    uint32_t bcmFoundMask = 0;
    uint32_t bcmVotedMask = 0;
    uint32_t smmuBank = ~0u;
    uint32_t smmuSlot = ~0u;
    uint32_t smmuPages = 0;
    uint32_t smmuPageSize = 4096u;
    uint32_t smmuFsr = 0;
    uint32_t smmuFsynr0 = 0;
    uint32_t smmuGfsr = 0;
    uint64_t smmuFar = 0;
    bool smmuReady = false;

    // 布局（全部 4 KiB 对齐，物理连续 < 4 GiB）：
    //   +0x0000: TX descriptors (16 * 16 = 256 B)
    //   +0x1000: RX descriptors (16 * 16 = 256 B)
    //   +0x2000: TX buffers (16 * 256 = 4096 B)
    //   +0x3000: RX buffers (16 * 256 = 4096 B)
    static constexpr uint32_t kDmaPoolSize = 0x4000u;
    // Ring 1 分离 DMA 布局（kRing1Depth=1024，全部 4 KiB 对齐）：
    //   dataDescPool  (32 KiB, NC):  +0x0000 TX desc (16 KiB), +0x4000 RX desc (16 KiB)
    //   dataTxBufPool (4 MiB,  WB):  TX buf (1024 * 4096 B)
    //   dataRxBufPool (4 MiB,  WB):  RX buf (1024 * 4096 B)
    static constexpr uint32_t kDataDescPoolSize    = 0x8000u;
    static constexpr uint32_t kDataRxDescOff       = 0x4000u;
    static constexpr uint32_t kDataHalfBufPoolSize = kRing1Depth * kRing1BufStride;
    static_assert(kRing1Depth * sizeof(ControlDescriptor) <= kDataRxDescOff, "data ring descriptors must fit in 16 KiB");

    bool mapAll()
    {
        const PortRuntimeCfg *cfg = portRuntimeCfg(targetPort);
        if (!cfg) return false;
        return gcc.open(kGccPhys, kGccSize) &&
               tcsr.open(kTcsrPhys, kTcsrSize) &&
               rtr.open(cfg->routerPhys, kRouterSize) &&
               tlmm.open(kTlmmPhys, kTlmmSize) &&
               phy.open(cfg->qmpPhys, kQmpSize) &&
               (cfg->auxPhys == 0ULL || aux.open(cfg->auxPhys, kUsb4DpAuxSize)) &&
               i2c.open(cfg->i2cPhys, kGeniI2cSize) &&
               smmu.open(kAppsSmmuPhys, kAppsSmmuSize);
    }

    // Mmio 契约
    uint32_t gccRd(uint32_t off) const { return gcc.rd(off); }
    void gccWr(uint32_t off, uint32_t v) const { gcc.wr(off, v); }
    uint32_t tcsrRd(uint32_t off) const { return tcsr.rd(off); }
    void tcsrWr(uint32_t off, uint32_t v) const { tcsr.wr(off, v); }
    uint32_t rtrRd(uint32_t off) const { return rtr.rd(off); }
    void rtrWr(uint32_t off, uint32_t v) const { rtr.wr(off, v); }
    uint32_t tlmmRd(uint32_t off) const { return tlmm.rd(off); }
    void tlmmWr(uint32_t off, uint32_t v) const { tlmm.wr(off, v); }
    uint32_t phyRd(uint32_t off) const { return phy.rd(off); }
    void phyWr(uint32_t off, uint32_t v) const { phy.wr(off, v); }
    uint32_t auxRd(uint32_t off) const { return aux.rd(off); }
    void auxWr(uint32_t off, uint32_t v) const { aux.wr(off, v); }
    uint32_t i2cRd(uint32_t off) const { return i2c.rd(off); }
    void i2cWr(uint32_t off, uint32_t v) const { i2c.wr(off, v); }
    bool hasAux() const { return aux.va != nullptr; }
    void regPicture(uint32_t port, const char *point, bool usb4PhyOn)
    {
        RegPicture *ring = __atomic_load_n(&gRegPictures, __ATOMIC_ACQUIRE);
        if (!ring) return;
        const uint32_t seq = __atomic_add_fetch(&gRegPictureSeq, 1u, __ATOMIC_ACQ_REL);
        takeRegPicture(*this, port, point, usb4PhyOn, seq, ring[(seq - 1u) % kRegPictures]);
    }

    // NHI 契约
    uint32_t nhiRd(uint32_t off) const { return rtr.rd(kRouterNhiBase + off); }
    void nhiWr(uint32_t off, uint32_t v) const { rtr.wr(kRouterNhiBase + off, v); }
    ControlDescriptor *txDesc(uint32_t i) {
        return reinterpret_cast<ControlDescriptor *>(dmaVa + 0x0000u + i * sizeof(ControlDescriptor));
    }
    ControlDescriptor *rxDesc(uint32_t i) {
        return reinterpret_cast<ControlDescriptor *>(dmaVa + 0x1000u + i * sizeof(ControlDescriptor));
    }
    uint8_t *txBuf(uint32_t i) { return dmaVa + 0x2000u + i * kRing0BufSize; }
    uint8_t *rxBuf(uint32_t i) { return dmaVa + 0x3000u + i * kRing0BufSize; }
    uint64_t txBufIova(uint32_t i) const { return dmaPa + 0x2000u + i * kRing0BufSize; }
    uint64_t rxBufIova(uint32_t i) const { return dmaPa + 0x3000u + i * kRing0BufSize; }
    uint64_t txRingIova() const { return dmaPa + 0x0000u; }
    uint64_t rxRingIova() const { return dmaPa + 0x1000u; }

    // Ring 1 数据环契约
    ControlDescriptor *dataTxDesc(uint32_t i) {
        return reinterpret_cast<ControlDescriptor *>(dataDescVa + 0x0000u + i * sizeof(ControlDescriptor));
    }
    ControlDescriptor *dataRxDesc(uint32_t i) {
        return reinterpret_cast<ControlDescriptor *>(dataDescVa + kDataRxDescOff + i * sizeof(ControlDescriptor));
    }
    uint8_t *dataTxBuf(uint32_t i) { return dataTxBufVa + i * kRing1BufStride; }
    uint8_t *dataRxBuf(uint32_t i) { return dataRxBufVa + i * kRing1BufStride; }
    uint64_t dataTxBufIova(uint32_t i) const { return dataTxBufPa + i * kRing1BufStride; }
    uint64_t dataRxBufIova(uint32_t i) const { return dataRxBufPa + i * kRing1BufStride; }
    uint64_t dataTxRingIova() const { return dataDescPa + 0x0000u; }
    uint64_t dataRxRingIova() const { return dataDescPa + kDataRxDescOff; }
    bool isNonCacheablePtr(const void *p) const
    {
        const bool isTxBuf = dataTxBufVa && p >= dataTxBufVa && p < dataTxBufVa + kDataHalfBufPoolSize;
        const bool isRxBuf = dataRxBufVa && p >= dataRxBufVa && p < dataRxBufVa + kDataHalfBufPoolSize;
        if (isTxBuf || isRxBuf) return dataBufNonCacheable;
        const bool isDesc = dataDescVa && p >= dataDescVa && p < dataDescVa + kDataDescPoolSize;
        return isDesc ? dataDescNonCacheable : dmaNonCacheable;
    }
    void cleanCacheNoBarrier(const void *p, size_t n) const
    {
        if (!isNonCacheablePtr(p)) x1e_usb4_r1::cleanCacheNoBarrier(p, n);
    }
    void invCacheNoBarrier(const void *p, size_t n) const
    {
        if (!isNonCacheablePtr(p)) x1e_usb4_r1::invCacheNoBarrier(p, n);
    }
    void dmaBarrier() const
    {
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void cleanCache(const void *p, size_t n) const
    {
        if (isNonCacheablePtr(p)) __asm__ volatile("dsb sy" ::: "memory");
        else x1e_usb4_r1::cleanCache(p, n);
    }
    void invCache(const void *p, size_t n) const
    {
        if (isNonCacheablePtr(p)) __asm__ volatile("dsb sy" ::: "memory");
        else x1e_usb4_r1::invCache(p, n);
    }

    void udelay(uint32_t us) const
    {
        if (us >= 1000u) IOSleep((us + 999u) / 1000u);
        else IODelay(us);
    }

    // 通过 APPS RSC DRV-2 (TCS 1) 给 QMP 模拟供电及 Interconnect BCM 投票：
    //   bit 0: ldoj1 / ldod2 (vdda-phy, 912 mV, HPM)
    //   bit 1: ldoj2 (vdda-pll, 1256 mV, HPM)
    //   bit 2: xo.lvl = 3
    // 下电时绝不撤销（ldoj2/ldod2/xo.lvl/BCM 多子系统共享）。
    uint32_t votePhyRails()
    {
        static constexpr uint64_t kCmdDbPhys   = 0x81C60000ULL;
        static constexpr uint32_t kCmdDbSize   = 0x00020000u;
        static constexpr uint64_t kAppsRscPhys = 0x17520000ULL;
        static constexpr uint32_t kAppsRscSize = 0x00010000u;
        static constexpr uint32_t kRscTcsOff   = 0x00000D00u;
        static constexpr unsigned kRscTcs      = 1u;

        uint8_t *dbCopy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
        if (!dbCopy) return 0u;
        MmioWin dbWin{}, rscWin{};
        uint32_t mask = 0u;
        uint32_t a1 = 0u, a2 = 0u, ax = 0u;
        bcmFoundMask = 0u;
        bcmVotedMask = 0u;
        if (dbWin.open(kCmdDbPhys, kCmdDbSize, true) && rscWin.open(kAppsRscPhys, kAppsRscSize, false)) {
            for (uint32_t i = 0; i < kCmdDbSize; i += 4u) {
                const uint32_t w = dbWin.rd(i);
                memcpy(dbCopy + i, &w, 4u);
            }
            const QcomRscLayout layout = qcom_rsc_layout(rscWin.rd(0u));
            auto sendOne = [&](uint32_t addr, uint32_t value) -> bool {
                X1ERpmhLockGuard lock;
                const uint32_t irqBit = 1u << kRscTcs;
                QcomRpmhWrite writes[24]{};
                const unsigned nw = qcom_rpmh_active_request(&layout, kRscTcs, &addr, &value, 1u, writes, 24u);
                if (!nw) return false;
                const uint32_t irqEn = rscWin.rd(kRscTcsOff);
                if (!(irqEn & irqBit)) rscWin.wr(kRscTcsOff, irqEn | irqBit);
                rscWin.wr(kRscTcsOff + layout.irq_clear, irqBit);
                for (unsigned i = 0; i < nw; ++i) rscWin.wr(kRscTcsOff + writes[i].offset, writes[i].value);
                bool done = false;
                for (unsigned i = 0; i < 200u && !done; ++i) {
                    done = (rscWin.rd(kRscTcsOff + layout.irq_status) & irqBit) != 0u;
                    if (!done) IODelay(500);
                }
                const unsigned nf = qcom_rpmh_finish(&layout, kRscTcs, writes, 24u);
                for (unsigned i = 0; i < nf; ++i) rscWin.wr(kRscTcsOff + writes[i].offset, writes[i].value);
                return done;
            };
            const PortRuntimeCfg *cfg = portRuntimeCfg(targetPort);
            const char *vddaName = cfg ? cfg->vddaPhyRail : "ldoj1";
            QcomRpmhResource r{};
            if (qcom_cmd_db_find(dbCopy, kCmdDbSize, vddaName, &r) == 0 && r.address) {
                a1 = r.address;
                if (sendOne(a1 + 8u, 7u) && sendOne(a1 + 0u, 912u) && sendOne(a1 + 4u, 1u))
                    mask |= 1u;
            }
            r = {};
            if (qcom_cmd_db_find(dbCopy, kCmdDbSize, "ldoj2", &r) == 0 && r.address) {
                a2 = r.address;
                if (sendOne(a2 + 8u, 7u) && sendOne(a2 + 0u, 1256u) && sendOne(a2 + 4u, 1u))
                    mask |= 2u;
            }
            r = {};
            if (qcom_cmd_db_find(dbCopy, kCmdDbSize, "xo.lvl", &r) == 0 && r.address) {
                ax = r.address;
                if (sendOne(ax + 0u, 3u))
                    mask |= 4u;
            }
            const uint32_t bcmVal = __atomic_load_n(&gUsb4BcmBootVote, __ATOMIC_ACQUIRE);
            for (unsigned i = 0; i < 6u; ++i) {
                r = {};
                if (qcom_cmd_db_find(dbCopy, kCmdDbSize, kUsb4BcmNames[i], &r) == 0 && r.address) {
                    bcmFoundMask |= (1u << i);
                    if (sendOne(r.address, bcmVal))
                        bcmVotedMask |= (1u << i);
                }
            }
        }
        rscWin.close();
        dbWin.close();
        IOFree(dbCopy, kCmdDbSize);
        IOLog("[x1e-usb4-r1] RPMh vote port=%u mask=%#x vdda=%#x ldoj2=%#x xo=%#x bcm=%#x/%#x\n",
              targetPort, mask, a1, a2, ax, bcmFoundMask, bcmVotedMask);
        return mask;
    }

    // 运行时 BCM 投票（调参用）：spec 形如 "SH0=0x6fffffff,MC0=0x6fffffff" 或 "ALL=0x61000400"
    // （ALL = kUsb4BcmNames 六项，并更新之后重连用的 gUsb4BcmBootVote）。结果写入 out。
    int voteBcmSpec(const char *spec, char *out, size_t outLen)
    {
        static constexpr uint64_t kCmdDbPhys   = 0x81C60000ULL;
        static constexpr uint32_t kCmdDbSize   = 0x00020000u;
        static constexpr uint64_t kAppsRscPhys = 0x17520000ULL;
        static constexpr uint32_t kAppsRscSize = 0x00010000u;
        static constexpr uint32_t kRscTcsOff   = 0x00000D00u;
        static constexpr unsigned kRscTcs      = 1u;
        size_t n = 0u;
        auto emit = [&](const char *fmt, auto... a) {
            if (n < outLen) {
                const int m = snprintf(out + n, outLen - n, fmt, a...);
                if (m > 0) n += size_t(m);
                if (n >= outLen) n = outLen - 1u;
            }
        };
        if (outLen) out[0] = '\0';
        uint8_t *dbCopy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
        if (!dbCopy) return -12;
        MmioWin dbWin{}, rscWin{};
        int rc = 0;
        if (dbWin.open(kCmdDbPhys, kCmdDbSize, true) && rscWin.open(kAppsRscPhys, kAppsRscSize, false)) {
            for (uint32_t i = 0; i < kCmdDbSize; i += 4u) {
                const uint32_t w = dbWin.rd(i);
                memcpy(dbCopy + i, &w, 4u);
            }
            const QcomRscLayout layout = qcom_rsc_layout(rscWin.rd(0u));
            auto sendOne = [&](uint32_t addr, uint32_t value) -> bool {
                X1ERpmhLockGuard lock;
                const uint32_t irqBit = 1u << kRscTcs;
                QcomRpmhWrite writes[24]{};
                const unsigned nw = qcom_rpmh_active_request(&layout, kRscTcs, &addr, &value, 1u, writes, 24u);
                if (!nw) return false;
                const uint32_t irqEn = rscWin.rd(kRscTcsOff);
                if (!(irqEn & irqBit)) rscWin.wr(kRscTcsOff, irqEn | irqBit);
                rscWin.wr(kRscTcsOff + layout.irq_clear, irqBit);
                for (unsigned i = 0; i < nw; ++i) rscWin.wr(kRscTcsOff + writes[i].offset, writes[i].value);
                bool done = false;
                for (unsigned i = 0; i < 200u && !done; ++i) {
                    done = (rscWin.rd(kRscTcsOff + layout.irq_status) & irqBit) != 0u;
                    if (!done) IODelay(500);
                }
                const unsigned nf = qcom_rpmh_finish(&layout, kRscTcs, writes, 24u);
                for (unsigned i = 0; i < nf; ++i) rscWin.wr(kRscTcsOff + writes[i].offset, writes[i].value);
                return done;
            };
            auto voteName = [&](const char *name, uint32_t val) {
                QcomRpmhResource r{};
                if (qcom_cmd_db_find(dbCopy, kCmdDbSize, name, &r) != 0 || !r.address) {
                    emit("%s=missing ", name);
                    return;
                }
                const bool ok = sendOne(r.address, val);
                emit("%s@%#x=%#x:%s ", name, r.address, val, ok ? "ok" : "fail");
                if (!ok) rc = -5;
            };
            const char *p = spec;
            while (p && *p) {
                while (*p == ',' || *p == ' ' || *p == '\n') ++p;
                if (!*p) break;
                char name[9] = {};
                unsigned k = 0u;
                while (*p && *p != '=' && *p != ',' && k < 8u) name[k++] = *p++;
                if (*p != '=') {
                    // 只查询：不带 "=值" 时仅报告 cmd-db 地址，不投票
                    QcomRpmhResource r{};
                    if (qcom_cmd_db_find(dbCopy, kCmdDbSize, name, &r) == 0 && r.address) emit("%s@%#x ", name, r.address);
                    else emit("%s=missing ", name);
                    continue;
                }
                ++p;
                const char *numStart = p;
                uint32_t val = 0u;
                bool hex = (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'));
                if (hex) p += 2;
                while (*p && *p != ',' && *p != ' ' && *p != '\n') {
                    const char c = *p++;
                    uint32_t d;
                    if (c >= '0' && c <= '9') d = uint32_t(c - '0');
                    else if (hex && c >= 'a' && c <= 'f') d = uint32_t(c - 'a' + 10);
                    else if (hex && c >= 'A' && c <= 'F') d = uint32_t(c - 'A' + 10);
                    else { rc = -22; break; }
                    val = hex ? (val << 4) | d : val * 10u + d;
                }
                if (rc == -22 || p == numStart) { emit("%s", "parse-error "); rc = -22; break; }
                // 安全护栏：APPS DRV 上的 BCM 投票会覆盖本 DRV 其他驱动/UEFI 的投票。
                // 2026-12-21 实测把 PC0/SN1-4/CN1/SH1 投 0 后 Wi-Fi（PCIe4）立即断联、只能断电重启，
                // 所以拒绝 vote_x 与 vote_y 同时为 0 的值，也拒绝低于引导默认值的 ALL。
                if ((val & 0x0FFFFFFFu) == 0u ||
                    (!strcmp(name, "ALL") && (((val >> 14) & 0x3FFFu) < 0x400u || (val & 0x3FFFu) < 0x400u))) {
                    emit("%s=refused(%#x) ", name, val);
                    rc = -1;
                    continue;
                }
                if (!strcmp(name, "ALL")) {
                    __atomic_store_n(&gUsb4BcmBootVote, val, __ATOMIC_RELEASE);
                    for (unsigned i = 0; i < 6u; ++i) voteName(kUsb4BcmNames[i], val);
                } else {
                    voteName(name, val);
                }
            }
        } else {
            emit("%s", "mmio-open-failed ");
            rc = -6;
        }
        rscWin.close();
        dbWin.close();
        IOFree(dbCopy, kCmdDbSize);
        IOLog("[x1e-usb4-r1] BCM runtime vote rc=%d %s\n", rc, out);
        return rc;
    }

    bool setupSmmuForSid(uint16_t sid)
    {
        if (smmuReady) return true;
        if (!smmu.va) return false;
        const uint32_t idr0 = smmu.rd(0x20u);
        const uint32_t idr1 = smmu.rd(0x24u);
        const uint32_t idr2 = smmu.rd(0x28u);
        const uint32_t groups = idr0 & 0xFFu;
        const uint32_t banks = idr1 & 0xFFu;
        const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
        const uint32_t pgSz = (idr1 & (1u << 31)) ? 65536u : 4096u;
        if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || !groups || groups > 128u ||
            banks < 2u || banks > 128u || uint64_t(pages + banks) * pgSz > kAppsSmmuSize) {
            IOLog("[x1e-usb4-r1] SMMU unsupported geometry idr0=%#x idr1=%#x idr2=%#x\n", idr0, idr1, idr2);
            return false;
        }

        // 查找已经被占用的 Context Bank 以及是否已有匹配 sid 的 SMR
        uint64_t usedBanks[2] = { 0, 0 };
        uint32_t existSlot = ~0u, freeSlot = ~0u;
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t smr = smmu.rd(0x800u + 4u * i);
            const uint32_t s2cr = smmu.rd(0xC00u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == ~0u) freeSlot = i;
                continue;
            }
            const uint16_t id = uint16_t(smr & 0x7FFFu);
            const uint16_t mask = uint16_t((smr >> 16) & 0x7FFFu);
            if (((id ^ sid) & uint16_t(~mask)) == 0u) existSlot = i;
            if ((s2cr & 0x30000u) == 0u) {
                const uint32_t b = s2cr & 0xFFu;
                if (b < banks) usedBanks[b / 64u] |= (1ULL << (b % 64u));
            }
        }

        uint32_t bank = ~0u;
        for (int b = int(banks) - 1; b >= 1; --b) {
            if ((usedBanks[b / 64] >> (b % 64)) & 1ULL) continue;
            const uint32_t cbOff = (pages + uint32_t(b)) * pgSz;
            if (smmu.rd(cbOff) & 1u) continue;
            bank = uint32_t(b);
            break;
        }
        const uint32_t slot = (existSlot != ~0u) ? existSlot : freeSlot;
        if (bank == ~0u || slot == ~0u) {
            IOLog("[x1e-usb4-r1] SMMU no free bank(%u)/slot(%u)\n", bank, slot);
            return false;
        }

        // 分配独立的 4 KiB L1 页表（64 x 1 GiB WB-IS 1:1 恒等映射）
        if (!smmuL1) {
            smmuL1 = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
                4096u, 0x0000000FFFFFF000ULL);
            if (!smmuL1) return false;
            auto *l1 = reinterpret_cast<uint64_t *>(smmuL1->getBytesNoCopy());
            bzero(l1, 4096u);
            for (uint64_t gib = 0; gib < 64ULL; ++gib)
                l1[gib] = (gib << 30) | 0x741ULL;
            x1e_usb4_r1::cleanCache(l1, 4096u);
        }

        const uint64_t tablePa = smmuL1->getPhysicalAddress();
        const uint32_t cbOff = (pages + bank) * pgSz;
        const uint32_t asid = bank & 0xFFu;
        smmu.wr(0x1800u + 4u * bank, 1u);
        smmu.wr(0x1000u + 4u * bank, 0x0001F300u);
        smmu.wr(cbOff + 0x00u, 0u);
        smmu.wr(cbOff + 0x38u, 0x000000FFu);
        smmu.wr(cbOff + 0x3Cu, 0u);
        smmu.wr(cbOff + 0x10u, 0x00038001u);
        smmu.wr(cbOff + 0x30u, 0x0080351Cu);
        smmu.wr(cbOff + 0x20u, uint32_t(tablePa));
        smmu.wr(cbOff + 0x24u, uint32_t(tablePa >> 32) | (asid << 16));
        smmu.wr(cbOff + 0x28u, 0u);
        smmu.wr(cbOff + 0x2Cu, asid << 16);
        smmu.wr(cbOff + 0x34u, 0u);
        smmu.wr(cbOff + 0x58u, 0xFFFFFFFFu);
        smmu.wr(cbOff + 0x618u, 0xFFFFFFFFu);
        smmu.wr(cbOff + 0x7F0u, 0xFFFFFFFFu);
        for (int i = 0; i < 1000 && (smmu.rd(cbOff + 0x7F4u) & 1u); ++i) IODelay(1);
        smmu.wr(cbOff + 0x00u, 0x00001027u);

        smmu.wr(0xC00u + 4u * slot, bank & 0xFFu);
        smmu.wr(0x800u + 4u * slot, 0x80000000u | uint32_t(sid));
        smmu.wr(0x68u, 0xFFFFFFFFu);
        smmu.wr(0x70u, 0xFFFFFFFFu);
        for (int i = 0; i < 1000 && (smmu.rd(0x74u) & 1u); ++i) IODelay(1);

        smmuBank = bank;
        smmuSlot = slot;
        smmuPages = pages;
        smmuPageSize = pgSz;
        smmuReady = true;
        IOLog("[x1e-usb4-r1] SMMU SID=%#x -> slot=%u CB=%u tablePa=%#llx\n",
              sid, slot, bank, (unsigned long long)tablePa);
        return true;
    }

    void pollSmmuFaults()
    {
        if (!smmu.va) return;
        smmuGfsr = smmu.rd(0x48u);
        if (smmuReady && smmuBank < 128u) {
            const uint32_t cbOff = (smmuPages + smmuBank) * smmuPageSize;
            smmuFsr = smmu.rd(cbOff + 0x58u);
            smmuFsynr0 = smmu.rd(cbOff + 0x68u);
            smmuFar = uint64_t(smmu.rd(cbOff + 0x60u)) | (uint64_t(smmu.rd(cbOff + 0x64u)) << 32);
        }
    }

    bool allocDmaPool()
    {
        if (dmaPool) return true;
        // X1E 物理 RAM 位于 36-bit 地址空间（SMMU Stage-1 覆盖 0..64 GiB），NHI 描述符与环基址均支持 64-bit 地址。
        // 优先申请 < 4 GiB，失败则退回 < 64 GiB。
        dmaPool = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            kDmaPoolSize, 0x00000000FFFFF000ULL);
        if (!dmaPool) {
            dmaPool = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
                kDmaPoolSize, 0x0000000FFFFFF000ULL);
        }
        if (!dmaPool) return false;
        uint8_t *cva = reinterpret_cast<uint8_t *>(dmaPool->getBytesNoCopy());
        dmaPa = dmaPool->getPhysicalAddress();
        if (!cva || !dmaPa || dmaPa + kDmaPoolSize > (1ULL << 36)) {
            IOLog("[x1e-usb4-r1] DMA pool invalid va=%p pa=%#llx\n", cva, (unsigned long long)dmaPa);
            dmaPool->release();
            dmaPool = nullptr;
            dmaVa = nullptr;
            dmaPa = 0;
            dmaNonCacheable = false;
            return false;
        }
        bzero(cva, kDmaPoolSize);
        // 清刷并失效残留缓存行，避免后续非缓存视图与旧缓存别名冲突
        x1e_usb4_r1::invCache(cva, kDmaPoolSize);
        dmaMap = dmaPool->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        if (dmaMap && dmaMap->getVirtualAddress() && dmaMap->getLength() == kDmaPoolSize) {
            dmaVa = reinterpret_cast<uint8_t *>(dmaMap->getVirtualAddress());
            dmaNonCacheable = true;
        } else {
            if (dmaMap) { dmaMap->release(); dmaMap = nullptr; }
            dmaVa = cva;
            dmaNonCacheable = false;
        }
        IOLog("[x1e-usb4-r1] DMA pool ready pa=%#llx size=%#x nc=%d\n",
              (unsigned long long)dmaPa, kDmaPoolSize, dmaNonCacheable ? 1 : 0);
        return true;
    }

    bool allocHalfBufPool(IOBufferMemoryDescriptor *&pool, uint8_t *&va, uint64_t &pa, const char *tag)
    {
        if (pool) return true;
        pool = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            kDataHalfBufPoolSize, 0x00000000FFFFF000ULL);
        if (!pool) {
            pool = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
                kDataHalfBufPoolSize, 0x0000000FFFFFF000ULL);
        }
        if (!pool) return false;
        uint8_t *bva = reinterpret_cast<uint8_t *>(pool->getBytesNoCopy());
        const uint64_t bpa = pool->getPhysicalAddress();
        if (!bva || !bpa || bpa + kDataHalfBufPoolSize > (1ULL << 36)) {
            IOLog("[x1e-usb4-r6] %s pool invalid va=%p pa=%#llx\n", tag, bva, (unsigned long long)bpa);
            pool->release(); pool = nullptr;
            va = nullptr; pa = 0;
            return false;
        }
        bzero(bva, kDataHalfBufPoolSize);
        x1e_usb4_r1::invCache(bva, kDataHalfBufPoolSize);
        va = bva;
        pa = bpa;
        return true;
    }

    bool allocDataDmaPool()
    {
        if (dataDescPool && dataTxBufPool && dataRxBufPool) return true;
        if (!dataDescPool) {
            dataDescPool = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
                kDataDescPoolSize, 0x00000000FFFFF000ULL);
            if (!dataDescPool) {
                dataDescPool = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                    kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
                    kDataDescPoolSize, 0x0000000FFFFFF000ULL);
            }
            if (!dataDescPool) return false;
            uint8_t *dva = reinterpret_cast<uint8_t *>(dataDescPool->getBytesNoCopy());
            dataDescPa = dataDescPool->getPhysicalAddress();
            if (!dva || !dataDescPa || dataDescPa + kDataDescPoolSize > (1ULL << 36)) {
                IOLog("[x1e-usb4-r6] Data desc pool invalid va=%p pa=%#llx\n", dva, (unsigned long long)dataDescPa);
                dataDescPool->release(); dataDescPool = nullptr;
                dataDescVa = nullptr; dataDescPa = 0; dataDescNonCacheable = false;
                return false;
            }
            bzero(dva, kDataDescPoolSize);
            x1e_usb4_r1::invCache(dva, kDataDescPoolSize);
            dataDescMap = dataDescPool->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
            if (dataDescMap && dataDescMap->getVirtualAddress() && dataDescMap->getLength() == kDataDescPoolSize) {
                dataDescVa = reinterpret_cast<uint8_t *>(dataDescMap->getVirtualAddress());
                dataDescNonCacheable = true;
            } else {
                if (dataDescMap) { dataDescMap->release(); dataDescMap = nullptr; }
                dataDescVa = dva;
                dataDescNonCacheable = false;
            }
        }
        // Payload 池拆为两个独立 4 MiB 连续 WB-WA 块，避免单块 8 MiB 碎片失败
        if (!allocHalfBufPool(dataTxBufPool, dataTxBufVa, dataTxBufPa, "DataTxBuf")) return false;
        if (!allocHalfBufPool(dataRxBufPool, dataRxBufVa, dataRxBufPa, "DataRxBuf")) return false;
        dataBufNonCacheable = false;
        IOLog("[x1e-usb4-r6] Data DMA ready depth=%u descPa=%#llx(nc=%d) txPa=%#llx rxPa=%#llx halfSz=%#x\n",
              kRing1Depth, (unsigned long long)dataDescPa, dataDescNonCacheable ? 1 : 0,
              (unsigned long long)dataTxBufPa, (unsigned long long)dataRxBufPa, kDataHalfBufPoolSize);
        return true;
    }
};

struct R1Context {
    R1KernelBus bus{};
    R1BootState boot{};
    NhiControlChannel<R1KernelBus> *ctl = nullptr;
    IdleTree tree{};
    bool treeValid = false;
    bool portClaimed = false;       // 已向显示驱动申请该口，归还前 DP Alt Mode 不会使用它
    uint32_t stressReads = 0;
    uint32_t stressErrors = 0;
    uint32_t stressMs = 0;
    uint32_t lastCs[9] = {};
    uint32_t lastReadOk = 0;
    uint32_t lastReadFail = 0;
    IOThunderboltController *tbCtrl = nullptr;
    IOThunderboltSwitchUSB4 *tbSwitch = nullptr;
    IOThunderboltLocalNode *tbLocal = nullptr;
    IOThunderboltPort *tbPorts[64] = {};
    IOThunderboltXDomainLink *tbXdomLink = nullptr;
    IOThunderboltXDomainService *tbXdomSvc = nullptr;
    IOThunderboltPort *devUpPort = nullptr;
    IOThunderboltSwitchUSB4 *devTbSwitch = nullptr;
    IOThunderboltPort *devTbPorts[64] = {};
    bool xdomPanelPublished = false;
    bool devPanelPublished = false;
    volatile bool downstreamActive = false;
    bool devRouterValid = false;
    bool pcieTunnelActive = false;
    bool autoPcieBringup = true; // 411..415 已全绿（补齐共享 gcc_cnoc_pcie_tunnel_clk），启用全自动 PCIe 隧道 + NVMe 挂载
    uint8_t hostPcieCapOff = 0u;
    const char *pciePathFailStep = "-";
    char lastR3Snapshot[256] = "-";
    DownstreamRouterInfo devRouter{};
    X1EUsb4PcieTunnel pcieTunnel{};
    X1EUsb4NvmeBlock *nvmeBlock = nullptr;
    uint32_t devLinkSpeedGbps = 0u;
    char devSummary[160] = "-";
    bool peerPanelDirty = false;
    bool needPeerUnpublish = false;
    uint8_t propReadSeq = 1u;
    uint16_t lastPropReqNextOff = 0u;
    uint64_t propReadLastTxNs = 0ULL;
    uint8_t propReadRetries = 0u;
    volatile bool hotplugMonitorEnabled = false;
    volatile bool linkActive = false;
    volatile bool hpUnplugSimulated = false;
    uint32_t lastUnplugSeen = 0u;
    uint32_t lastPlugSeen = 0u;
    uint32_t hotplugDisconnects = 0u;
    uint32_t hotplugReconnects = 0u;
    uint32_t healthBadStreak = 0u;
    uint32_t reconnectFailStreak = 0u;
    bool dpRetimerPending = false; // Survives transient claims until a link or the one reset attempt.
    uint32_t dpRetimerResets = 0u;
    bool retimerRetry = false; // One manual pulse, consumed by the next retry under portLock.
    uint64_t lastHealthCheckNs = 0ULL;
    uint64_t reconnectCooldownUntilNs = 0ULL;
    uint64_t hotplugProtectUntilNs = 0ULL;
    uint32_t spuriousUnplugIgnored = 0u;
    const char *negotiatedModeLabel = "-";
    uint32_t targetPort = 0u;
    uint8_t desiredRxEq = 0u; // 0=使用板级默认 PSET
    bool wantIrq = true;
    volatile bool irqAttached = false;
    volatile bool irqStormFallback = false;
    uint32_t irqSpi = 0u;
    uint32_t irqReadback = 0u;
    uint64_t irqRouter = 0ULL;
    volatile uint64_t irqCount = 0ULL;
    volatile uint32_t irqEmpty = 0u;
    volatile uint32_t irqConsecEmpty = 0u;
    volatile uint64_t irqWinStartNs = 0ULL;
    volatile uint32_t irqWinCount = 0u;
    volatile uint32_t keepaliveSleeping = 0u;
    uint8_t usb4PortCapOff = 0u;
    uint32_t portCs18 = 0u;
    uint32_t portCs19 = 0u;
    // R2 链路与对端状态
    uint32_t panWord = 0u;
    uint32_t panExt = 0u;
    int32_t  ps8830Rc = -999;
    uint8_t  psBefore[3] = {};
    uint8_t  psTarget[3] = {};
    uint8_t  psAfter[3] = {};
    bool     cs3Valid = false;
    bool     peerValid = false;
    bool     peerPropReqSent = false;
    bool     propChangedSent = false;
    uint32_t peerCs[9] = {};
    uint32_t lane0Cs[2] = {};
    uint32_t lane1Cs[2] = {};
    uint32_t bondWriteOk = 0u;
    uint64_t bondArmTimeNs = 0ULL;
    uint64_t activeBondReadyNs = 0ULL;
    uint64_t activeBondTxNs = 0ULL;
    uint8_t  activeBondStage = 0u; // 0=未发, 1=已发 type=15, 2=已发 type=17, 3=完成/放弃
    uint8_t  activeBondRetries = 0u;
    uint8_t  bondTrainWaits = 0u;
    uint32_t mcuSharedHdr[4] = {};
    uint32_t mcuIrqReg[2] = {};
    XDomainResponder xdom{};
    ThunderboltIpState tbip{};
    NhiDataRing<R1KernelBus> *dataRing = nullptr;
    uint8_t localMac[6] = {};
    bool pathsEnabled = false;
    // 对端宣告 E2E 时按接收端的 credit 建立路径，分片上限由 X1EUsb4Ip.h 单独约束。
    bool tbipE2eAllowed = true; // 默认打开（与 kTbNetLocalPrtcstnsDefault 一致），ctrl=15 关闭 / ctrl=16 打开
    bool tbt3NoGen3 = false;       // until this cable is unplugged
    bool hotplugPreferGen3 = true; // ctrl=17 改为优先 Gen2（20G 链路，排查 Gen3 信号完整性），ctrl=18 恢复
    bool tbipE2eActive = false;
    // 对端 Login 先于其 XDomain 属性读完到达时，暂缓建 Path（见 setupTbIpPathsLocked 注释）
    bool tbipPathsPending = false;
    uint64_t tbipPathsPendingSinceNs = 0ULL;
    static constexpr uint64_t kTbIpPathsDeferMaxNs = 5000000000ULL;
    bool localLoginSent = false;
    uint64_t localLoginLastTxNs = 0ULL;
    uint8_t localLoginRetries = 0u;
    uint32_t txPathCs0 = 0u;
    uint32_t rxPathCs0 = 0u;
    const char *pathFailStep = "-";
    uint32_t adp1Cs4 = 0u;
    uint32_t adp2Cs4 = 0u;
    uint32_t adp1Cs5 = 0u;
    uint32_t adp2Cs5 = 0u;
    uint8_t txPathCredits = 7u;
    uint8_t rxPathCredits = 7u;
    uint8_t desiredTxCredits = 7u;
    uint8_t desiredRxCredits = 7u;
    uint32_t dataRxEth = 0u;
    uint32_t dataRxMulti = 0u;
    uint32_t dataRxTrunc = 0u;
    uint32_t rxQueueFull = 0u;
    uint16_t lastEthType = 0u;
    uint8_t ethScratch[4096]{};
    uint8_t dmaTxScratch[4096]{};
    // 堆分配 3 MiB 无锁 SPSC 双核 RX 队列（256x4KiB 小帧 + 32x64KiB 大帧）
    RxDeliveryRing *rxQueue = nullptr;
    RxBigSlot *reasmCurSlot = nullptr;
    uint32_t reasmLen = 0u;
    uint32_t reasmTotalCnt = 0u;
    uint16_t reasmId = 0u;
    uint16_t reasmNextIdx = 0u;
    bool reasmActive = false;
    uint32_t reasmOk = 0u;
    uint32_t reasmDrop = 0u;
    bool needPanelRefresh = false;
    uint32_t lastBondSpeedGbps = 10u;
    X1EUsb4Net *usb4Net = nullptr;
    IOService *svcParent = nullptr;
    uint32_t netTxOk = 0u;
    uint32_t netTxDrop = 0u;
    uint32_t netTxTso = 0u;
    uint32_t netTxMultiFrags = 0u;
    uint32_t netRxDelivered = 0u;
    uint16_t nextFrameId = 1u;
    uint32_t netTxOverFrags = 0u;
    uint16_t txFragPayload = kTbIpTxFragPayloadLarge; // 默认 2032 B；ctrl=20 回退 1514，ctrl=19 恢复 2032（持 txRingLock 修改）
    IOLock *ringLock = nullptr;
    IOLock *txRingLock = nullptr;
    IOLock *hwInitLock = nullptr;
    IOLock *portLock = nullptr; // Same lock as the per-port control worker and live diagnostics.
    thread_t keepaliveThread = nullptr;
    thread_t rxDeliverThread = nullptr;
    volatile bool keepaliveRun = false;
    volatile bool rxDeliverRun = false;
    volatile bool rxDeliverPause = false;
    volatile uint32_t rxDeliverActive = 0u;
    volatile uint32_t rxDeliverExited = 1u;
    volatile uint32_t rxDeliverSleeping = 0u;
    volatile uint32_t keepaliveWakeHint = 0u;
    RxPacket evBuf[16]{};
    uint8_t txScratch[256]{};
    char traceBuf[384]{};

    bool ensureRxQueue()
    {
        if (rxQueue) return true;
        rxQueue = static_cast<RxDeliveryRing *>(IOMalloc(sizeof(RxDeliveryRing)));
        if (!rxQueue) {
            IOLog("[x1e-usb4-r6] WARN: IOMalloc(RxDeliveryRing %zu) failed\n", sizeof(RxDeliveryRing));
            return false;
        }
        rxQueue->reset();
        return true;
    }

    void pauseAndResetRxQueue()
    {
        __atomic_store_n(&rxDeliverPause, true, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (rxQueue) thread_wakeup(reinterpret_cast<event_t>(rxQueue));
        for (unsigned i = 0u; i < 100u; ++i) {
            if (__atomic_load_n(&rxDeliverActive, __ATOMIC_ACQUIRE) == 0u) break;
            IOSleep(1u);
        }
        reasmActive = false;
        reasmCurSlot = nullptr;
        reasmLen = 0u;
        reasmTotalCnt = 0u;
        reasmNextIdx = 0u;
        if (rxQueue) rxQueue->reset();
        __atomic_store_n(&rxDeliverPause, false, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (rxQueue) thread_wakeup(reinterpret_cast<event_t>(rxQueue));
    }

    static bool netTxCallback(void *ctx, const uint8_t *eth, uint16_t len)
    {
        auto *self = static_cast<R1Context *>(ctx);
        if (!self || !eth || len < 14u || len > self->txFragPayload) return false;
        self->ensureLock();
        bool ok = false;
        if (self->txRingLock) IOLockLock(self->txRingLock);
        if (self->dataRing && self->dataRing->isStarted()) {
            uint16_t dmaLen = 0u;
            if (packSingleTbIpFrame(eth, len, self->nextFrameId++,
                                    self->dmaTxScratch, sizeof(self->dmaTxScratch), dmaLen)) {
                ok = self->dataRing->sendFrame(self->dmaTxScratch, dmaLen,
                                               kTbIpPdfFrameStart, kTbIpPdfFrameEnd);
            }
        }
        if (ok) {
            self->netTxOk++;
            __atomic_store_n(&self->keepaliveWakeHint, 1u, __ATOMIC_RELEASE);
        }
        else self->netTxDrop++;
        if (self->txRingLock) IOLockUnlock(self->txRingLock);
        return ok;
    }

    static bool netTxMbufCallback(void *ctx, mbuf_t pkt, uint32_t len, uint32_t csumReq, uint32_t tsoFlags)
    {
        auto *self = static_cast<R1Context *>(ctx);
        if (!self || !pkt || len < 14u || len > 65535u) return false;
        const bool isTso4 = (tsoFlags & MBUF_TSO_IPV4) != 0u;
        const bool fixIp  = isTso4 || ((csumReq & MBUF_CSUM_REQ_IP) != 0u);
        const bool fixTcp = isTso4 || ((csumReq & MBUF_CSUM_REQ_TCP) != 0u);
        const bool fixUdp = (csumReq & MBUF_CSUM_REQ_UDP) != 0u;

        self->ensureLock();
        bool ok = false;
        if (self->txRingLock) IOLockLock(self->txRingLock);
        if (self->dataRing && self->dataRing->isStarted()) {
            const uint16_t fragMax = self->txFragPayload;
            if (len <= fragMax) {
                const size_t total = kTbIpFrameHdrSize + size_t(len);
                const size_t aligned = (total + 3u) & ~size_t(3u);
                if (aligned <= 4092u) {
                    ok = self->dataRing->sendFrameWithWriter(uint16_t(aligned), [&](uint8_t *dst) {
                        writeTbIpFrameHdr(dst, uint16_t(len), self->nextFrameId++, 0u, 1u);
                        if (mbuf_copydata(pkt, 0, len, dst + kTbIpFrameHdrSize) != 0) return false;
                        if (fixIp || fixTcp || fixUdp)
                            (void)finalizeIpv4OffloadChecksums(dst + kTbIpFrameHdrSize, len, fixIp, fixTcp, fixUdp);
                        if (aligned > total) memset(dst + total, 0, aligned - total);
                        return true;
                    }, kTbIpPdfFrameStart, kTbIpPdfFrameEnd);
                }
            } else {
                // 真正零中间拷贝分片发送：O(1) mbuf 游标直写 DMA 缓冲 + 流式 L4 校验和 + 单屏障单门铃
                mbuf_t curM = pkt;
                size_t curOff = 0u;
                bool doIp = false, doTcp = false, doUdp = false;
                size_t ihl = 0u, l4Off = 0u, l4Len = 0u;
                StreamInetChecksum l4Csum{};

                ok = self->dataRing->sendMultiTbIpScatter(
                    len, self->nextFrameId++,
                    [&](uint32_t fidx, uint32_t /*ethOff*/, uint8_t *dst, uint16_t chunk) -> bool {
                        size_t rem = chunk;
                        size_t dOff = 0u;
                        while (rem > 0u) {
                            while (curM && curOff >= size_t(mbuf_len(curM))) {
                                curM = mbuf_next(curM);
                                curOff = 0u;
                            }
                            if (!curM) return false;
                            const size_t avail = size_t(mbuf_len(curM)) - curOff;
                            const size_t take = (rem < avail) ? rem : avail;
                            memcpy(dst + dOff, static_cast<const uint8_t *>(mbuf_data(curM)) + curOff, take);
                            curOff += take;
                            dOff += take;
                            rem -= take;
                        }
                        if (fixIp || fixTcp || fixUdp) {
                            if (fidx == 0u) {
                                if (chunk >= 34u && dst[12] == 0x08u && dst[13] == 0x00u && (dst[14] >> 4) == 4u) {
                                    ihl = size_t(dst[14] & 0x0Fu) * 4u;
                                    if (ihl >= 20u && (14u + ihl) <= chunk && (len - 14u) <= 65535u) {
                                        const size_t ipTotal = len - 14u;
                                        const uint16_t oldIpLen = uint16_t((uint16_t(dst[16]) << 8) | dst[17]);
                                        doIp = fixIp || oldIpLen == 0u || oldIpLen != uint16_t(ipTotal);
                                        const uint8_t proto = dst[23];
                                        l4Off = 14u + ihl;
                                        l4Len = len - l4Off;
                                        if (proto == 6u && fixTcp && l4Len >= 20u && (l4Off + 20u) <= chunk) {
                                            doTcp = true;
                                            dst[l4Off + 16u] = 0u;
                                            dst[l4Off + 17u] = 0u;
                                            l4Csum.add(dst + 26u, 8u);
                                            l4Csum.addU32(6u + uint32_t(l4Len));
                                            l4Csum.add(dst + l4Off, size_t(chunk) - l4Off);
                                        } else if (proto == 17u && fixUdp && l4Len >= 8u && (l4Off + 8u) <= chunk) {
                                            doUdp = true;
                                            dst[l4Off + 6u] = 0u;
                                            dst[l4Off + 7u] = 0u;
                                            l4Csum.add(dst + 26u, 8u);
                                            l4Csum.addU32(17u + uint32_t(l4Len));
                                            l4Csum.add(dst + l4Off, size_t(chunk) - l4Off);
                                        }
                                    }
                                }
                            } else if (doTcp || doUdp) {
                                l4Csum.add(dst, chunk);
                            }
                        }
                        return true;
                    },
                    [&](uint8_t *slot0, uint16_t /*slot0Chunk*/) {
                        if (doIp) {
                            const size_t ipTotal = len - 14u;
                            slot0[16] = uint8_t((ipTotal >> 8) & 0xFFu);
                            slot0[17] = uint8_t(ipTotal & 0xFFu);
                            slot0[24] = 0u;
                            slot0[25] = 0u;
                            const uint16_t ipCsum = inetChecksumFinish(inetChecksumAdd(0u, slot0 + 14u, ihl));
                            slot0[24] = uint8_t((ipCsum >> 8) & 0xFFu);
                            slot0[25] = uint8_t(ipCsum & 0xFFu);
                        }
                        if (doTcp) {
                            const uint16_t tcpCsum = l4Csum.finish();
                            slot0[l4Off + 16u] = uint8_t((tcpCsum >> 8) & 0xFFu);
                            slot0[l4Off + 17u] = uint8_t(tcpCsum & 0xFFu);
                        } else if (doUdp) {
                            uint16_t udpCsum = l4Csum.finish();
                            if (udpCsum == 0u) udpCsum = 0xFFFFu;
                            slot0[l4Off + 6u] = uint8_t((udpCsum >> 8) & 0xFFu);
                            slot0[l4Off + 7u] = uint8_t(udpCsum & 0xFFu);
                        }
                    },
                    fragMax, kTbIpPdfFrameStart, kTbIpPdfFrameEnd);
                if (ok) {
                    const uint32_t frags = (len + fragMax - 1u) / fragMax;
                    self->netTxTso++;
                    self->netTxMultiFrags += frags;
                    if (self->netTxTso <= 4u) {
                        IOLog("[x1e-usb4-r6] TX_TSO #%u len=%u frags=%u csumReq=%#x tso=%#x\n",
                              self->netTxTso, len, frags, csumReq, tsoFlags);
                    }
                    if (frags > kRing1TxMaxFrags && self->netTxOverFrags++ < 4u) {
                        IOLog("[x1e-usb4-r6] WARN TX_TSO len=%u frags=%u > %u (tso_mtu not applied?)\n",
                              len, frags, kRing1TxMaxFrags);
                    }
                }
            }
        }
        if (ok) {
            self->netTxOk++;
            __atomic_store_n(&self->keepaliveWakeHint, 1u, __ATOMIC_RELEASE);
        }
        else self->netTxDrop++;
        if (self->txRingLock) IOLockUnlock(self->txRingLock);
        return ok;
    }

    void ensureNetIfAndLink(bool shouldBeUp)
    {
        if (shouldBeUp && !usb4Net && svcParent) {
            X1EUsb4Net *net = OSTypeAlloc(X1EUsb4Net);
            bool attached = false;
            if (net) {
                net->configure(localMac, netTxCallback, this);
                net->configureMbufTx(netTxMbufCallback, this);
                if (net->init(nullptr) && (attached = net->attach(svcParent)) && net->start(svcParent)) {
                    usb4Net = net;
                    usb4Net->retain();
                } else {
                    if (attached) net->detach(svcParent);
                    IOLog("[x1e-usb4-r6] X1EUsb4Net failed to start\n");
                }
                OSSafeReleaseNULL(net);
            }
        }
        if (usb4Net && usb4Net->isLinkUp() != shouldBeUp) {
            usb4Net->setLinkSpeedGbps(lastBondSpeedGbps);
            usb4Net->setLinkUp(shouldBeUp);
        }
    }

    void ensureLock()
    {
        if (!ringLock) ringLock = IOLockAlloc();
        if (!txRingLock) txRingLock = IOLockAlloc();
    }

    unsigned pumpDataRingOnlyLocked(unsigned maxFrames = 512u)
    {
        if (!dataRing || !dataRing->isStarted() || !rxQueue) return 0u;
        bool queueFull = false;
        const unsigned got = dataRing->pollRxDiagStop([&](const uint8_t *buf, uint16_t len, uint8_t sof, uint8_t eof) {
            const uint8_t *payload = nullptr;
            uint16_t ethLen = 0u, fid = 0u, fidx = 0u;
            uint32_t fcnt = 0u;
            if (parseTbIpFrameView(buf, len, payload, ethLen, fid, fidx, fcnt)) {
                dataRxEth++;
                const size_t aligned1 = (kTbIpFrameHdrSize + size_t(ethLen) + 3u) & ~size_t(3u);
                if (len > aligned1) dataRxTrunc++;
                if (ethLen >= 14u)
                    lastEthType = uint16_t((uint16_t(payload[12]) << 8) | payload[13]);

                if (fcnt <= 1u && fidx == 0u) {
                    if (RxSmallSlot *s = rxQueue->small.acquireWrite()) {
                        if (ethLen <= sizeof(s->data)) {
                            memcpy(s->data, payload, ethLen);
                            s->len = ethLen;
                            rxQueue->small.commitWrite();
                            __atomic_thread_fence(__ATOMIC_SEQ_CST);
                            if (__atomic_load_n(&rxDeliverSleeping, __ATOMIC_ACQUIRE) != 0u)
                                thread_wakeup(reinterpret_cast<event_t>(rxQueue));
                        }
                    } else {
                        rxQueueFull++;
                        queueFull = true;
                    }
                } else {
                    dataRxMulti++;
                    if (fidx == 0u) {
                        if (reasmActive) reasmDrop++;
                        if (!reasmCurSlot) reasmCurSlot = rxQueue->big.acquireWrite();
                        if (!reasmCurSlot) {
                            reasmActive = false;
                            rxQueueFull++;
                            queueFull = true;
                            return;
                        }
                        reasmActive = true;
                        reasmId = fid;
                        reasmTotalCnt = fcnt;
                        reasmNextIdx = 1u;
                        memcpy(reasmCurSlot->data, payload, ethLen);
                        reasmLen = ethLen;
                    } else if (reasmActive && reasmCurSlot && fid == reasmId && fidx == reasmNextIdx && fcnt == reasmTotalCnt) {
                        if (reasmLen + ethLen <= sizeof(reasmCurSlot->data)) {
                            memcpy(reasmCurSlot->data + reasmLen, payload, ethLen);
                            reasmLen += ethLen;
                            reasmNextIdx++;
                            if (reasmNextIdx == reasmTotalCnt) {
                                reasmActive = false;
                                reasmOk++;
                                if (reasmOk <= 4u) {
                                    const uint8_t *curBuf = reasmCurSlot->data;
                                    const uint16_t et = (reasmLen >= 14u) ? uint16_t((uint16_t(curBuf[12]) << 8) | curBuf[13]) : 0u;
                                    const uint16_t ipTot = (reasmLen >= 18u && et == 0x0800u) ? uint16_t((uint16_t(curBuf[16]) << 8) | curBuf[17]) : 0u;
                                    const uint8_t ipProto = (reasmLen >= 24u && et == 0x0800u) ? curBuf[23] : 0u;
                                    const uint16_t ipCsum = (reasmLen >= 26u && et == 0x0800u) ? uint16_t((uint16_t(curBuf[24]) << 8) | curBuf[25]) : 0u;
                                    IOLog("[x1e-usb4-r6] REASM #%u total=%u frags=%u fid=%u et=%#x ipTot=%u proto=%u csum=%#x\n",
                                          reasmOk, reasmLen, reasmTotalCnt, fid, et, ipTot, ipProto, ipCsum);
                                }
                                reasmCurSlot->len = reasmLen;
                                rxQueue->big.commitWrite();
                                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                                if (__atomic_load_n(&rxDeliverSleeping, __ATOMIC_ACQUIRE) != 0u)
                                    thread_wakeup(reinterpret_cast<event_t>(rxQueue));
                                reasmCurSlot = nullptr;
                                reasmLen = 0u;
                            }
                        } else {
                            reasmActive = false;
                            reasmDrop++;
                        }
                    } else {
                        reasmActive = false;
                        reasmDrop++;
                    }
                }
                if (dataRxEth <= 10u) {
                    IOLog("[x1e-usb4-r6] RING1 ETH #%u len=%u fid=%u %u/%u sof=%u eof=%u et=%#x dst=%02x:%02x:%02x:%02x:%02x:%02x src=%02x:%02x:%02x:%02x:%02x:%02x\n",
                          dataRxEth, ethLen, fid, fidx, fcnt, sof, eof, lastEthType,
                          ethLen >= 14u ? payload[0] : 0, ethLen >= 14u ? payload[1] : 0,
                          ethLen >= 14u ? payload[2] : 0, ethLen >= 14u ? payload[3] : 0,
                          ethLen >= 14u ? payload[4] : 0, ethLen >= 14u ? payload[5] : 0,
                          ethLen >= 14u ? payload[6] : 0, ethLen >= 14u ? payload[7] : 0,
                          ethLen >= 14u ? payload[8] : 0, ethLen >= 14u ? payload[9] : 0,
                          ethLen >= 14u ? payload[10] : 0, ethLen >= 14u ? payload[11] : 0);
                }
            }
        }, [&](uint8_t flags, uint16_t rawLen, uint8_t sof, uint8_t eof, const uint8_t *buf, uint16_t len) {
            const char *tag = (flags & 0x10u) ? "CRCERR" : "OVF";
            IOLog("[x1e-usb4-r6] %s flags=%#x rawLen=%u len=%u sof=%u eof=%u w=%08x %08x %08x %08x\n",
                  tag, unsigned(flags), unsigned(rawLen), unsigned(len), unsigned(sof), unsigned(eof),
                  len >= 4u ? readLE32(buf) : 0u,
                  len >= 8u ? readLE32(buf + 4u) : 0u,
                  len >= 12u ? readLE32(buf + 8u) : 0u,
                  len >= 16u ? readLE32(buf + 12u) : 0u);
        }, [&]() { return queueFull || rxQueue->small.isFull(); }, maxFrames);
        return got;
    }

    static uint64_t monotonicNs()
    {
        uint64_t up = 0ULL, ns = 0ULL;
        clock_get_uptime(&up);
        absolutetime_to_nanoseconds(up, &ns);
        return ns;
    }

    // 热插拔优雅拆链（绝不塌陷 GDSC，绝不在持有 ringLock 时调用；先发 ThunderboltIP Logout 保护对端 DART）
    void handleHotplugDetach()
    {
        // 第一时间清除活跃标志、NVMe 断连标志与对端面板，避免 UserClient 或 I/O 在拆链期间阻塞
        __atomic_store_n(&linkActive, false, __ATOMIC_RELEASE);
        detachDownstreamDevice(false);
        unpublishPeerXDomainPanel();
        setPanelPowerState(false);
        if (usb4Net) usb4Net->setLinkUp(false);
        IOSleep(20u); // 等待在途 TX 描述符排空
        ensureLock();
        if (ringLock) IOLockLock(ringLock);
        if (tbip.peerLoggedIn && ctl && ctl->isStarted()) {
            uint16_t loLen = 0u;
            if (buildTbIpLogoutRequest(2ULL, 1u, xdom.localUuid, tbip.peerUuid,
                                       tbip.localCmdSeq++, txScratch, loLen)) {
                (void)ctl->sendRawPacket(7u, txScratch, loLen);
                IOLog("[x1e-usb4-hp] sent graceful TBIP LogoutReq len=%u\n", loLen);
            }
        }
        if (ringLock) IOLockUnlock(ringLock);
        IOSleep(40u); // 留给对端 AppleThunderboltIP 安全停环

        if (txRingLock) IOLockLock(txRingLock);
        disableAllNhiIrq();
        if (dataRing && dataRing->isStarted()) dataRing->stop();
        if (txRingLock) IOLockUnlock(txRingLock);

        if (ringLock) IOLockLock(ringLock);
        pauseAndResetRxQueue();
        const int disconnectRc = r1McuDisconnect(bus, boot);
        const int retimerRc = ps8830SetSafe(bus, 30000u);
        pathsEnabled = false;
        tbipE2eActive = false;
        tbipPathsPending = false;
        localLoginSent = false;
        localLoginLastTxNs = 0ULL;
        localLoginRetries = 0u;
        bondWriteOk = 0u;
        bondArmTimeNs = 0ULL;
        activeBondReadyNs = 0ULL;
        activeBondTxNs = 0ULL;
        activeBondStage = 0u;
        activeBondRetries = 0u;
        bondTrainWaits = 0u;
        peerValid = false;
        peerPropReqSent = false;
        propChangedSent = false;
        propReadSeq = 1u;
        lastPropReqNextOff = 0u;
        propReadLastTxNs = 0ULL;
        propReadRetries = 0u;
        peerPanelDirty = false;
        needPeerUnpublish = false;
        tbip.reset();
        xdom.init(tree.root.uid, tree.root.vendor, tree.root.device);
        lastUnplugSeen = xdom.rxUnplugCount;
        lastPlugSeen = xdom.rxPlugCount;
        __atomic_store_n(&linkActive, false, __ATOMIC_RELEASE);
        healthBadStreak = 0u;
        hpUnplugSimulated = false;
        hotplugDisconnects++;
        reconnectCooldownUntilNs = monotonicNs() + 500000000ULL;
        boot.step = "detached";
        if (ringLock) IOLockUnlock(ringLock);
        IOLog("[x1e-usb4-hp] detached (hpDisc=%u mcu=%d retimer=%d), waiting for re-attach\n",
              hotplugDisconnects, disconnectRc, retimerRc);
    }

    void syncQmpOrientationLocked(uint8_t ori)
    {
        if (boot.phyOn && ((ori != 0u) != boot.phyReverse)) {
            bus.phyWr(kQmpComOff + kComTypecCtrl, kComPortSelMux | ((ori != 0u) ? kComPortSelVal : 0u));
            boot.phyReverse = (ori != 0u);
            IOLog("[x1e-usb4-hp] p%u updated QMP TYPEC_CTRL rev=%d\n", targetPort, boot.phyReverse ? 1 : 0);
        }
    }

    // 若当前降级跑在 Gen2，但 PORT_CS_19.RS3 == 1 证明线缆和对端支持 Gen3 40G，执行单次升速自愈
    bool tryOneShotGen3Upgrade(uint8_t ori, bool activeRetimer, uint16_t panSvid, bool preferGen3)
    {
        if (!preferGen3 || panSvid == 0x8087u) return false;
        const LaneStatus ls(lane0Cs[1]);
        if (ls.state != 2u || ls.speed == 4u) return false;
        if (((portCs19 >> 2) & 1u) == 0u) return false;

        IOLog("[x1e-usb4-r2] p%u landed on Gen2 (l0=%#x) while peer advertises RS3=1 (cs18=%#x cs19=%#x), running 1-shot Gen3 upgrade\n",
              targetPort, lane0Cs[1], portCs18, portCs19);
        const uint8_t off0 = resolveLaneCapOff(2u);
        if (ringLock) IOLockLock(ringLock);
        (void)r1McuDisconnect(bus, boot);
        if (ringLock) IOLockUnlock(ringLock);
        IOSleep(500u);

        if (ringLock) IOLockLock(ringLock);
        const uint32_t cs3Val = 0x80000000u;
        uint32_t cs3Rb = 0u;
        if (ctl->writeConfig(0ULL, Space::Router, 0u, 3u, &cs3Val, 1u, 200000u) &&
            ctl->readConfig(ConfigRead{0ULL, 3u, 1u, 0u, 0u, Space::Router}, &cs3Rb, 200000u)) {
            cs3Valid = (cs3Rb & 0x80000000u) != 0u;
            lastCs[3] = cs3Rb;
        }
        xdom.init(tree.root.uid, tree.root.vendor, tree.root.device);
        tbip.reset();
        pathsEnabled = false;
        tbipE2eActive = false;
        tbipPathsPending = false;
        localLoginSent = false;
        localLoginLastTxNs = 0ULL;
        localLoginRetries = 0u;
        bondWriteOk = 0u;
        bondArmTimeNs = 0ULL;
        activeBondReadyNs = 0ULL;
        activeBondTxNs = 0ULL;
        activeBondStage = 0u;
        activeBondRetries = 0u;
        bondTrainWaits = 0u;
        peerValid = false;
        peerPropReqSent = false;
        propChangedSent = false;
        propReadSeq = 1u;
        lastPropReqNextOff = 0u;
        propReadLastTxNs = 0ULL;
        propReadRetries = 0u;
        if (ringLock) IOLockUnlock(ringLock);

        const int32_t crc = r1McuConnectMode(bus, LinkProtoMode::Usb4, ori, true, activeRetimer, boot);
        if (crc == 0) {
            pumpEventsWaitCl0(3000u);
            if (ringLock) IOLockLock(ringLock);
            (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
            if (ringLock) IOLockUnlock(ringLock);
        }
        const LaneStatus upLs(lane0Cs[1]);
        if (crc == 0 && upLs.state == 2u && upLs.speed == 4u) {
            negotiatedModeLabel = "usb4-gen3-up";
            IOLog("[x1e-usb4-r2] p%u 1-shot Gen3 upgrade SUCCEEDED (l0=%#x)\n", targetPort, lane0Cs[1]);
            return true;
        }

        IOLog("[x1e-usb4-r2] p%u 1-shot Gen3 upgrade did not reach Gen3 CL0 (l0=%#x), falling back to Gen2\n",
              targetPort, lane0Cs[1]);
        if (ringLock) IOLockLock(ringLock);
        (void)r1McuDisconnect(bus, boot);
        if (ringLock) IOLockUnlock(ringLock);
        IOSleep(300u);
        const int32_t fbRc = r1McuConnectMode(bus, LinkProtoMode::Usb4, ori, false, activeRetimer, boot);
        if (fbRc == 0) {
            pumpEventsWaitCl0(2200u);
            if (ringLock) IOLockLock(ringLock);
            (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
            if (ringLock) IOLockUnlock(ringLock);
        }
        negotiatedModeLabel = "usb4-gen2";
        return true;
    }

    // 热插拔自动重连与多协议多速率协商（绝不在持有 ringLock 时调用）
    void attemptHotplugReconnect()
    {
        if (!hotplugMonitorEnabled || __atomic_load_n(&linkActive, __ATOMIC_ACQUIRE) || !treeValid || !ctl || !ctl->isStarted()) return;
        uint32_t curPan = 0u, curExt = 0u;
        const bool panOk = queryPanPort(targetPort, curPan, curExt);
        const auto p = x1e_typec_dp::unpackPort(curPan);
        const bool cablePresent = panOk && p.valid && (p.mux == 4u);
        if (!cablePresent) {
            tbt3NoGen3 = false;
            reconnectFailStreak = 0u;
            reconnectCooldownUntilNs = monotonicNs() + 250000000ULL;
            return;
        }
        if (isSystemSleeping() || !routerReachable(bus, targetPort)) {
            reconnectCooldownUntilNs = monotonicNs() + 1000000000ULL;
            return;
        }
        if (needsOtherPhyMode(curPan)) {   // the auto worker restarts the port
            reconnectCooldownUntilNs = monotonicNs() + 1000000000ULL;
            return;
        }
        const uint8_t ori = panOk ? p.orientation : 0u;
        const bool activeRetimer = panOk ? (((curExt >> 3) & 1u) != 0u) : false;
        const uint16_t panSvid = panOk ? p.svid : 0u;
        IOLog("[x1e-usb4-hp] p%u re-attach detected pan=%#x ori=%u svid=%#x, running auto-negotiation\n",
              targetPort, curPan, unsigned(ori), unsigned(panSvid));

        if (ringLock) IOLockLock(ringLock);
        panWord = curPan;
        panExt = curExt;
        syncQmpOrientationLocked(ori);
        switchRetimerToUsb4(ori, activeRetimer);
        if (ps8830Rc != 0 || !sameUsb4Cable()) {
            if (ringLock) IOLockUnlock(ringLock);
            reconnectCooldownUntilNs = monotonicNs() + 1000000000ULL;
            return;
        }
        const uint32_t cs3Val = 0x80000000u;
        uint32_t cs3Rb = 0u;
        if (ctl->writeConfig(0ULL, Space::Router, 0u, 3u, &cs3Val, 1u, 200000u) &&
            ctl->readConfig(ConfigRead{0ULL, 3u, 1u, 0u, 0u, Space::Router}, &cs3Rb, 200000u)) {
            cs3Valid = (cs3Rb & 0x80000000u) != 0u;
            lastCs[3] = cs3Rb;
        }
        xdom.init(tree.root.uid, tree.root.vendor, tree.root.device);
        tbip.reset();
        pathsEnabled = false;
        tbipE2eActive = false;
        tbipPathsPending = false;
        localLoginSent = false;
        localLoginLastTxNs = 0ULL;
        localLoginRetries = 0u;
        bondWriteOk = 0u;
        bondArmTimeNs = 0ULL;
        activeBondReadyNs = 0ULL;
        activeBondTxNs = 0ULL;
        activeBondStage = 0u;
        activeBondRetries = 0u;
        bondTrainWaits = 0u;
        peerValid = false;
        peerPropReqSent = false;
        propChangedSent = false;
        propReadSeq = 1u;
        lastPropReqNextOff = 0u;
        propReadLastTxNs = 0ULL;
        propReadRetries = 0u;
        if (ringLock) IOLockUnlock(ringLock);

        LinkNegotiationStep plan[5] = {};
        const unsigned nSteps = buildNegotiationPlan(panSvid, hotplugPreferGen3, plan, tbt3NoGen3);
        const uint8_t off0 = resolveLaneCapOff(2u);
        bool up = false;
        bool confirmedCld = false;
        for (unsigned s = 0u; s < nSteps && hotplugMonitorEnabled; ++s) {
            if (s > 0u && !prepareLinkRetry(plan[s - 1u].gen3 && plan[s].gen3, confirmedCld, ori, activeRetimer)) break;
            const int32_t crc = r1McuConnectMode(bus, plan[s].mode, ori, plan[s].gen3, activeRetimer, boot);
            IOLog("[x1e-usb4-hp] p%u negotiate step=%u/%u label=%s cmd=%#x rc=%d\n",
                  targetPort, s + 1u, nSteps, plan[s].label, boot.connectCmd, crc);
            if (crc != 0) continue;
            pumpEventsWaitCl0(plan[s].waitMs);
            if (ringLock) IOLockLock(ringLock);
            const bool readOk = ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
            if (ringLock) IOLockUnlock(ringLock);
            confirmedCld = s == 0u && readOk && LaneStatus(lane0Cs[1]).state == 7u;
            if ((readOk && LaneStatus(lane0Cs[1]).state == 2u) || xdom.rxUuidReq > 0u) {
                dpRetimerPending = false;
                negotiatedModeLabel = plan[s].label;
                up = true;
                break;
            }
            uint32_t chkPan = 0u, chkExt = 0u;
            if (queryPanPort(targetPort, chkPan, chkExt) && x1e_typec_dp::unpackPort(chkPan).mux != 4u)
                break;
        }
        if (retimerRetry && !isSystemSleeping() && routerReachable(bus, targetPort))
            bus.regPicture(targetPort, "post-reset", boot.phyOn);
        if (up && hotplugMonitorEnabled) {
            const uint8_t off1 = resolveLaneCapOff(3u);
            if (ringLock) IOLockLock(ringLock);
            (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
            readPortCs18_19();
            if (ringLock) IOLockUnlock(ringLock);
            if (tryOneShotGen3Upgrade(ori, activeRetimer, panSvid, hotplugPreferGen3)) {
                if (ringLock) IOLockLock(ringLock);
                (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
                (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
                readPortCs18_19();
                if (ringLock) IOLockUnlock(ringLock);
            }
            char hpTrace[96];
            clearTrace();
            snprintf(hpTrace, sizeof(hpTrace), "o=%u,c=%#x/%#x,m=%s", unsigned(ori), boot.connectCmd, boot.connectMbox, negotiatedModeLabel);
            appendTrace(hpTrace);
            snprintf(hpTrace, sizeof(hpTrace), "l0=%x", lane0Cs[1]);
            appendTrace(hpTrace);

            if (ringLock) IOLockLock(ringLock);
            uint16_t reqLen = 0u;
            if (xdom.buildUuidRequest(2ULL, 0u, txScratch, reqLen))
                (void)ctl->sendRawPacket(6u, txScratch, reqLen);
            if (ringLock) IOLockUnlock(ringLock);
            pumpEventsUntilReady(800u);
            const bool isXDomainPeer = (xdom.rxUuidReq > 0u || xdom.rxUuidResp > 0u || xdom.peerUuidValid);
            if (isXDomainPeer) {
                pumpEventsUntilReady(4200u);
                if (ringLock) IOLockLock(ringLock);
                (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
                (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
                readPortCs18_19();
                if (ringLock) IOLockUnlock(ringLock);
                const uint32_t gbps = calcNegotiatedSpeedGbps(lane0Cs[1]);
                if (gbps > 0u) lastBondSpeedGbps = gbps;
                peerValid = xdom.peerUuidValid;
                updateLanePanelProps();
                if (!xdomPanelPublished && xdom.peerUuidValid && xdom.peerPropsComplete) publishPeerXDomainPanel();
                setPanelPowerState(true);
                if (pathsEnabled && tbip.peerLoggedIn && tbip.localLoggedIn) ensureNetIfAndLink(true);
                if (usb4Net) usb4Net->setLinkSpeedGbps(lastBondSpeedGbps);
                __atomic_store_n(&linkActive, true, __ATOMIC_RELEASE);
                lastUnplugSeen = xdom.rxUnplugCount;
                lastPlugSeen = xdom.rxPlugCount;
                hotplugProtectUntilNs = monotonicNs() + 5000000000ULL;
                healthBadStreak = 0u;
                reconnectFailStreak = 0u;
                lastHealthCheckNs = monotonicNs();
                hotplugReconnects++;
                boot.step = "link-up";
                IOLog("[x1e-usb4-hp] p%u re-attached XDomain OK mode=%s speed=%uG hp=%u/%u peerPanel=%d\n",
                      targetPort, negotiatedModeLabel, lastBondSpeedGbps, hotplugDisconnects, hotplugReconnects, xdomPanelPublished ? 1 : 0);
            } else {
                const bool dsOk = attachDownstreamDevice();
                if (dsOk) {
                    __atomic_store_n(&linkActive, true, __ATOMIC_RELEASE);
                    lastUnplugSeen = xdom.rxUnplugCount;
                    lastPlugSeen = xdom.rxPlugCount;
                    hotplugProtectUntilNs = monotonicNs() + 5000000000ULL;
                    healthBadStreak = 0u;
                    reconnectFailStreak = 0u;
                    lastHealthCheckNs = monotonicNs();
                    hotplugReconnects++;
                    boot.step = "ds-ready";
                    IOLog("[x1e-usb4-hp] p%u re-attached Device OK mode=%s speed=%uG hp=%u/%u pcie=%d nvme=%d\n",
                          targetPort, negotiatedModeLabel, lastBondSpeedGbps, hotplugDisconnects, hotplugReconnects,
                          pcieTunnelActive ? 1 : 0, nvmeBlock ? 1 : 0);
                } else {
                    reconnectFailStreak++;
                    const uint32_t shift = (reconnectFailStreak > 1u) ? ((reconnectFailStreak - 1u < 4u) ? (reconnectFailStreak - 1u) : 4u) : 0u;
                    uint64_t backoffMs = 1500ULL << shift;
                    if (backoffMs > 20000ULL) backoffMs = 20000ULL;
                    if (panSvid == 0x8087u && dropTbt3Link()) backoffMs = 300ULL;
                    reconnectCooldownUntilNs = monotonicNs() + backoffMs * 1000000ULL;
                    IOLog("[x1e-usb4-hp] p%u re-attach downstream enum failed (streak=%u), retry in %llu ms\n",
                          targetPort, reconnectFailStreak, static_cast<unsigned long long>(backoffMs));
                }
            }
        } else {
            reconnectFailStreak++;
            const uint32_t shift = (reconnectFailStreak > 1u) ? ((reconnectFailStreak - 1u < 4u) ? (reconnectFailStreak - 1u) : 4u) : 0u;
            uint64_t backoffMs = 1500ULL << shift;
            if (backoffMs > 20000ULL) backoffMs = 20000ULL;
            reconnectCooldownUntilNs = monotonicNs() + backoffMs * 1000000ULL;
            IOLog("[x1e-usb4-hp] p%u re-attach attempt did not reach CL0 (streak=%u), retry in %llu ms\n",
                  targetPort, reconnectFailStreak, static_cast<unsigned long long>(backoffMs));
        }
    }

    int32_t simulateHotplugBounce()
    {
        if (!treeValid || !ctl || !ctl->isStarted()) return -1;
        hotplugMonitorEnabled = true;
        __atomic_store_n(&hpUnplugSimulated, true, __ATOMIC_RELEASE);
        __atomic_store_n(&keepaliveWakeHint, 1u, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&keepaliveSleeping, __ATOMIC_ACQUIRE) != 0u)
            thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&keepaliveWakeHint)));
        startKeepaliveThread();
        IOLog("[x1e-usb4-hp] simulated hotplug bounce armed\n");
        return 0;
    }

    static uint32_t ringSpiForPort(uint32_t port)
    {
        return (port == 0u) ? 472u : ((port == 1u) ? 605u : 429u);
    }

    static bool isSystemSleeping()
    {
        auto *sh = x1ePlatformShared();
        return sh && __atomic_load_n(&sh->systemSleeping, __ATOMIC_ACQUIRE) != 0u;
    }

    static IOReturn userClientConfigRead(void *ctx, uint64_t route, uint32_t port, uint32_t space,
                                         uint32_t offset, uint64_t userBuf, uint32_t lengthDw)
    {
        auto *self = static_cast<R1Context *>(ctx);
        const bool routeOk = (route == 0ULL) ||
                             (route == 2ULL && __atomic_load_n(&self->downstreamActive, __ATOMIC_ACQUIRE));
        if (!self || !routeOk || isSystemSleeping() || port >= 64u || offset >= 8192u ||
            lengthDw == 0u || lengthDw > 16u || offset + lengthDw > 8192u)
            return kIOReturnBadArgument;
        if (!self->treeValid || !__atomic_load_n(&self->linkActive, __ATOMIC_ACQUIRE) || !self->ctl || !self->ctl->isStarted())
            return kIOReturnNotReady;
        uint32_t tmp[16] = {};
        bool ok = false;
        if (self->ringLock) IOLockLock(self->ringLock);
        if (self->ctl && self->ctl->isStarted()) {
            ok = self->ctl->readConfig(ConfigRead{route, uint16_t(offset), uint8_t(lengthDw),
                                                  uint8_t(port), 0u, Space(space)}, tmp, 100000u);
        }
        if (self->ringLock) IOLockUnlock(self->ringLock);
        if (!ok) return kIOReturnNotReady;
        // IOThunderboltLib/SPThunderboltReporter 期望大端 wire order（调用方执行 rev w8, w8）
        for (uint32_t i = 0u; i < lengthDw; ++i)
            tmp[i] = __builtin_bswap32(tmp[i]);
        return copyout(tmp, static_cast<user_addr_t>(userBuf), size_t(lengthDw) * 4u) == 0
                   ? kIOReturnSuccess : kIOReturnVMError;
    }

    static IOReturn userClientFindCap(void *ctx, uint64_t route, uint32_t port, uint32_t space,
                                      uint32_t capMask, uint32_t capVal, uint64_t *outOff)
    {
        auto *self = static_cast<R1Context *>(ctx);
        if (!self || !outOff || isSystemSleeping() || capMask == 0u) return kIOReturnBadArgument;
        const bool isDs = (route == 2ULL && __atomic_load_n(&self->downstreamActive, __ATOMIC_ACQUIRE));
        if (route != 0ULL && !isDs) return kIOReturnBadArgument;
        if (space != uint32_t(Space::Adapter) || port >= 64u || !self->treeValid ||
            !__atomic_load_n(&self->linkActive, __ATOMIC_ACQUIRE) || !self->ctl || !self->ctl->isStarted())
            return kIOReturnNotFound;
        const uint8_t maxAdp = isDs ? self->devRouter.maxAdapter : self->tree.root.maxAdapter;
        if (port == 0u || port > maxAdp) return kIOReturnNotFound;
        // 快速缓存命中：Lane Adapter 的 USB4/Lane capability 偏移零锁、零 NHI 往返直接返回
        if (!isDs && (port == 2u || port == 3u) && capMask == 0xFF00u && capVal == 0x0100u && self->tree.lanes[port].capOff >= 9u) {
            *outOff = self->tree.lanes[port].capOff;
            return kIOReturnSuccess;
        }
        uint8_t cur = isDs ? self->devRouter.adapters[port].firstCap
                           : self->tree.root.adapters[port].firstCapability;
        uint32_t found = 0u;
        bool ok = false;
        if (self->ringLock) IOLockLock(self->ringLock);
        if (self->ctl && self->ctl->isStarted()) {
            uint32_t visited[8] = {};
            for (unsigned step = 0u; step < 32u && cur >= 9u && cur != 255u; ++step) {
                const uint32_t bit = 1u << (cur & 31u);
                if (visited[cur >> 5] & bit) break;
                visited[cur >> 5] |= bit;
                uint32_t hdr = 0u;
                if (!self->ctl->readConfig(ConfigRead{route, cur, 1u, uint8_t(port), 0u, Space::Adapter}, &hdr, 100000u))
                    break;
                const uint8_t id = uint8_t((hdr >> 8) & 0xFFu);
                if ((hdr & capMask) == capVal) {
                    found = cur;
                    ok = true;
                    break;
                }
                if (id == 0u || id == 255u) break;
                cur = uint8_t(hdr & 0xFFu);
            }
        }
        if (self->ringLock) IOLockUnlock(self->ringLock);
        if (!ok) return kIOReturnNotFound;
        *outOff = found;
        return kIOReturnSuccess;
    }

    static void nhiIrqHandler(void *arg)
    {
        auto *self = static_cast<R1Context *>(arg);
        if (isSystemSleeping() || !self->routerOnline()) return;
        const uint32_t pending = self->bus.nhiRd(kNhiIrqPending);
        if (pending != 0u) {
            self->bus.nhiWr(kNhiIrqAck, pending); // W1C 立即清除电平避免重入风暴
            __atomic_store_n(&self->irqConsecEmpty, 0u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&self->irqCount, 1ULL, __ATOMIC_RELAXED);
        } else {
            __atomic_add_fetch(&self->irqEmpty, 1u, __ATOMIC_RELAXED);
            if (__atomic_add_fetch(&self->irqConsecEmpty, 1u, __ATOMIC_RELAXED) >= 1000u) {
                self->bus.nhiWr(kNhiIrqMask, 0xFFFFFFFFu);
                __atomic_store_n(&self->irqStormFallback, true, __ATOMIC_RELEASE);
            }
        }
        const uint64_t nowNs = monotonicNs();
        const uint64_t winStart = __atomic_load_n(&self->irqWinStartNs, __ATOMIC_RELAXED);
        if (winStart == 0ULL || nowNs - winStart >= 100000000ULL) {
            __atomic_store_n(&self->irqWinStartNs, nowNs, __ATOMIC_RELAXED);
            __atomic_store_n(&self->irqWinCount, 1u, __ATOMIC_RELAXED);
        } else if (__atomic_add_fetch(&self->irqWinCount, 1u, __ATOMIC_RELAXED) >= 50000u) {
            self->bus.nhiWr(kNhiIrqMask, 0xFFFFFFFFu);
            __atomic_store_n(&self->irqStormFallback, true, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&self->keepaliveWakeHint, 1u, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&self->keepaliveSleeping, __ATOMIC_ACQUIRE) != 0u)
            thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&self->keepaliveWakeHint)));
    }

    void enableRing1RxIrq()
    {
        if (!wantIrq || __atomic_load_n(&irqStormFallback, __ATOMIC_ACQUIRE)) return;
        if (!__atomic_load_n(&irqAttached, __ATOMIC_ACQUIRE)) {
            irqSpi = ringSpiForPort(targetPort);
            bus.nhiWr(kNhiIrqMask, 0xFFFFFFFFu);
            bus.nhiWr(kNhiIrqAck, 0xFFFFFFFFu);
            const IOReturn rc = armcpu_spi_attach(32u + irqSpi, false, nhiIrqHandler, this, &irqReadback, &irqRouter);
            if (rc == kIOReturnSuccess) {
                __atomic_store_n(&irqAttached, true, __ATOMIC_RELEASE);
                IOLog("[x1e-usb4-irq] attached GIC SPI=%u INTID=%u rb=%#x router=%#llx\n",
                      irqSpi, 32u + irqSpi, irqReadback, static_cast<unsigned long long>(irqRouter));
            } else {
                IOLog("[x1e-usb4-irq] WARN attach GIC SPI=%u failed rc=%#x, staying in poll mode\n", irqSpi, rc);
                return;
            }
        }
        bus.nhiWr(kNhiIrqAck, 0xFFFFFFFFu);
        bus.nhiWr(kNhiIrqEnable, kNhiIrqRx1Bit);
    }

    bool routerOnline()
    {
        return bus.rtr.va && bus.gcc.va && routerReachable(bus, targetPort);
    }

    void disableAllNhiIrq()
    {
        if (!routerOnline()) return;
        bus.nhiWr(kNhiIrqMask, 0xFFFFFFFFu);
        bus.nhiWr(kNhiIrqAck, 0xFFFFFFFFu);
    }

    int32_t rebindCreditsHotplug(uint8_t txCr, uint8_t rxCr)
    {
        if (txCr == 0u || txCr > 64u || rxCr == 0u || rxCr > 64u) return -2;
        desiredTxCredits = txCr;
        desiredRxCredits = rxCr;
        IOLog("[x1e-usb4-r6] rebind credits target=%u/%u via hotplug bounce\n", unsigned(txCr), unsigned(rxCr));
        return simulateHotplugBounce();
    }

    // ctrl=15/16：关闭 / 打开 ThunderboltIP E2E，经热插拔反弹重新宣告 prtcstns 后生效。
    // 仅用于 X1E NHI 不回 credit（TX 卡死）时的排障对照；关闭 E2E 会重新暴露对端 dart-acio panic 风险。
    int32_t setTbIpE2e(bool on)
    {
        tbipE2eAllowed = on;
        xdom.localPrtcstns = on ? kTbNetLocalPrtcstnsE2E : kTbNetPrtcMatchFragsId;
        IOLog("[x1e-usb4-r6] TBIP E2E %s (prtcstns=%#x) via hotplug bounce\n", on ? "on" : "off", xdom.localPrtcstns);
        return simulateHotplugBounce();
    }

    // ctrl=19/20：TX 分片 payload 切到 2032 B / 恢复 1514 B，立即生效（不需要热插拔）。
    int32_t setTxFragPayload(uint16_t payload)
    {
        if (payload != kTbIpTxFragPayload && payload != kTbIpTxFragPayloadLarge) return -2;
        ensureLock();
        if (txRingLock) IOLockLock(txRingLock);
        txFragPayload = payload;
        if (txRingLock) IOLockUnlock(txRingLock);
        IOLog("[x1e-usb4-r6] TX fragment payload -> %u B (frame %u B)\n",
              unsigned(payload), unsigned((12u + payload + 3u) & ~3u));
        return 0;
    }

    // ctrl=17/18：热插拔重连时优先 Gen2 / Gen3（经一次热插拔反弹生效）。
    // 用于判断 Yoga->Mac 方向的残余丢包是否来自 Gen3 (20 Gb/s/lane) 信号完整性 / TX 均衡。
    int32_t setHotplugPreferGen3(bool on)
    {
        hotplugPreferGen3 = on;
        IOLog("[x1e-usb4-hp] hotplug link speed preference -> %s via hotplug bounce\n", on ? "gen3" : "gen2");
        return simulateHotplugBounce();
    }

    // 独立协议栈注入线程（与 NHI Ring 1 收割线程彻底解耦，双核并行）
    static void rxDeliverEntry(void *arg, wait_result_t)
    {
        auto *self = static_cast<R1Context *>(arg);
        __atomic_store_n(&self->rxDeliverExited, 0u, __ATOMIC_RELEASE);
        IOLog("[x1e-usb4-r6] p%u rxDeliver thread started\n", self->targetPort);
        uint32_t idleStreak = x1e_usb4_rx::kBurstSpinLimit; // Start sleep-ready; only spin after real RX frames
        const uint8_t *ptrs[32]{};
        uint32_t lens[32]{};
        while (__atomic_load_n(&self->rxDeliverRun, __ATOMIC_ACQUIRE)) {
            const bool pausedOrDetached =
                __atomic_load_n(&self->rxDeliverPause, __ATOMIC_ACQUIRE) || !self->rxQueue || !self->usb4Net;
            if (pausedOrDetached) {
                const auto act = x1e_usb4_rx::nextWait(false, false, false, true, idleStreak);
                idleStreak = act.nextIdleStreak;
                if (self->rxQueue) {
                    assert_wait_timeout(reinterpret_cast<event_t>(self->rxQueue), THREAD_UNINT,
                                        act.sleepMs, NSEC_PER_MSEC);
                    __atomic_store_n(&self->rxDeliverSleeping, 1u, __ATOMIC_SEQ_CST);
                    __atomic_thread_fence(__ATOMIC_SEQ_CST);
                    if (!__atomic_load_n(&self->rxDeliverRun, __ATOMIC_ACQUIRE) ||
                        (!__atomic_load_n(&self->rxDeliverPause, __ATOMIC_ACQUIRE) && self->usb4Net)) {
                        __atomic_store_n(&self->rxDeliverSleeping, 0u, __ATOMIC_RELEASE);
                        clear_wait(current_thread(), THREAD_AWAKENED);
                    } else {
                        thread_block(THREAD_CONTINUE_NULL);
                        __atomic_store_n(&self->rxDeliverSleeping, 0u, __ATOMIC_RELEASE);
                    }
                } else {
                    IOSleep(act.sleepMs);
                }
                continue;
            }
            __atomic_store_n(&self->rxDeliverActive, 1u, __ATOMIC_RELEASE);
            unsigned did = 0u;
            if (!__atomic_load_n(&self->rxDeliverPause, __ATOMIC_ACQUIRE)) {
                unsigned c = 0u;
                const uint32_t baseCons = __atomic_load_n(&self->rxQueue->small.cons, __ATOMIC_RELAXED);
                const uint32_t prodNow = __atomic_load_n(&self->rxQueue->small.prod, __ATOMIC_ACQUIRE);
                while (c < 32u && (baseCons + c) != prodNow) {
                    const uint32_t idx = (baseCons + c) & (RxDeliveryRing::kSmallCap - 1u);
                    ptrs[c] = self->rxQueue->small.slots[idx].data;
                    lens[c] = self->rxQueue->small.slots[idx].len;
                    c++;
                }
                if (c > 0u) {
                    self->usb4Net->deliverRxFramePtrBatch(ptrs, lens, c);
                    __atomic_store_n(&self->rxQueue->small.cons, baseCons + c, __ATOMIC_RELEASE);
                    self->netRxDelivered += c;
                    did += c;
                }
                unsigned bcnt = 0u;
                const uint32_t bCons = __atomic_load_n(&self->rxQueue->big.cons, __ATOMIC_RELAXED);
                const uint32_t bProd = __atomic_load_n(&self->rxQueue->big.prod, __ATOMIC_ACQUIRE);
                while (bcnt < 16u && (bCons + bcnt) != bProd) {
                    const uint32_t idx = (bCons + bcnt) & (RxDeliveryRing::kBigCap - 1u);
                    ptrs[bcnt] = self->rxQueue->big.slots[idx].data;
                    lens[bcnt] = self->rxQueue->big.slots[idx].len;
                    bcnt++;
                }
                if (bcnt > 0u) {
                    self->usb4Net->deliverRxFramePtrBatch(ptrs, lens, bcnt);
                    __atomic_store_n(&self->rxQueue->big.cons, bCons + bcnt, __ATOMIC_RELEASE);
                    self->netRxDelivered += bcnt;
                    did += bcnt;
                }
            }
            __atomic_store_n(&self->rxDeliverActive, 0u, __ATOMIC_RELEASE);
            const bool queueNonEmpty = !self->rxQueue->small.isEmpty() || !self->rxQueue->big.isEmpty();
            const bool linkUp = __atomic_load_n(&self->linkActive, __ATOMIC_RELAXED);
            const auto act = x1e_usb4_rx::nextWait(did > 0u, queueNonEmpty, linkUp, false, idleStreak);
            idleStreak = act.nextIdleStreak;
            if (act.spinUs > 0u) {
                IODelay(act.spinUs);
            } else if (act.sleepMs > 0u) {
                assert_wait_timeout(reinterpret_cast<event_t>(self->rxQueue), THREAD_UNINT,
                                    act.sleepMs, NSEC_PER_MSEC);
                __atomic_store_n(&self->rxDeliverSleeping, 1u, __ATOMIC_SEQ_CST);
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                if (!self->rxQueue->small.isEmpty() || !self->rxQueue->big.isEmpty() ||
                    __atomic_load_n(&self->rxDeliverPause, __ATOMIC_ACQUIRE) ||
                    !__atomic_load_n(&self->rxDeliverRun, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&self->rxDeliverSleeping, 0u, __ATOMIC_RELEASE);
                    clear_wait(current_thread(), THREAD_AWAKENED);
                } else {
                    thread_block(THREAD_CONTINUE_NULL);
                    __atomic_store_n(&self->rxDeliverSleeping, 0u, __ATOMIC_RELEASE);
                }
            }
        }
        IOLog("[x1e-usb4-r6] p%u rxDeliver thread stopped\n", self->targetPort);
        __atomic_store_n(&self->rxDeliverExited, 1u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
    }

    static void keepaliveEntry(void *arg, wait_result_t)
    {
        auto *self = static_cast<R1Context *>(arg);
        IOLog("[x1e-usb4-r6] p%u keepalive thread started\n", self->targetPort);
        unsigned idleStreak = 0u;
        unsigned dataOnlyStreak = 0u;
        while (__atomic_load_n(&self->keepaliveRun, __ATOMIC_ACQUIRE)) {
            if (isSystemSleeping()) {
                if (self->linkActive) {
                    IOLog("[x1e-usb4-pm] system entering sleep, detaching link gracefully\n");
                    self->handleHotplugDetach();
                }
                while (__atomic_load_n(&self->keepaliveRun, __ATOMIC_ACQUIRE) && isSystemSleeping())
                    IOSleep(200u);
                if (__atomic_load_n(&self->keepaliveRun, __ATOMIC_ACQUIRE)) {
                    IOLog("[x1e-usb4-pm] system woke up, waiting 1s before resuming USB4 monitor\n");
                    IOSleep(1000u);
                    self->reconnectCooldownUntilNs = monotonicNs();
                }
                continue;
            }
            if (!self->linkActive && self->hotplugMonitorEnabled) {
                // A retry programs the retimer and MCU. Serialize it with shutdown and manual reset.
                if (self->portLock && IOLockTryLock(self->portLock)) {
                    if (self->retimerRetry || monotonicNs() >= self->reconnectCooldownUntilNs) {
                        self->attemptHotplugReconnect();
                        self->retimerRetry = false;
                    }
                    IOLockUnlock(self->portLock);
                }
                if (!self->linkActive) IOSleep(100u);
                continue;
            }
            if (__atomic_load_n(&self->hpUnplugSimulated, __ATOMIC_ACQUIRE)) {
                self->handleHotplugDetach();
                continue;
            }

            unsigned activity = 0u;
            bool linkReady = false;
            bool panelRefresh = false;
            bool doPeerPub = false;
            bool doPeerUnpub = false;
            uint32_t speedGbps = 10u;
            if (self->ringLock) IOLockLock(self->ringLock);
            if (self->ctl && self->ctl->isStarted()) {
                // Ring 1 数据活跃时优先纯排空数据环，避免每轮都去扫控制环 Ring 0
                if (self->dataRing && self->dataRing->isStarted() && dataOnlyStreak < 64u) {
                    const unsigned dataN = self->pumpDataRingOnlyLocked(512u);
                    if (dataN > 0u) {
                        activity = dataN;
                        dataOnlyStreak++;
                    } else {
                        dataOnlyStreak = 0u;
                        activity = self->pumpEventsLocked(0u);
                    }
                } else {
                    dataOnlyStreak = 0u;
                    activity = self->pumpEventsLocked(0u);
                }
                linkReady = self->pathsEnabled && self->tbip.peerLoggedIn && self->tbip.localLoggedIn;
                if (self->needPanelRefresh) {
                    panelRefresh = true;
                    speedGbps = self->lastBondSpeedGbps;
                    self->needPanelRefresh = false;
                }
                if (self->peerPanelDirty) {
                    doPeerPub = true;
                    self->peerPanelDirty = false;
                }
                if (self->needPeerUnpublish) {
                    doPeerUnpub = true;
                    self->needPeerUnpublish = false;
                }
            }
            if (self->ringLock) IOLockUnlock(self->ringLock);

            // 务必在释放 ringLock 后再更新 IORegistry / 网卡状态，避免同步回包自死锁
            // Run 26 防抖：收到 PDF=5 unplug 绝不盲目拆链！避开 5s 保护期并复核 LaneStatus!=CL0 || PAN mux==0
            if (self->hotplugMonitorEnabled && self->xdom.rxUnplugCount > self->lastUnplugSeen) {
                const uint64_t nowNs = monotonicNs();
                const uint32_t seenU = self->xdom.rxUnplugCount;
                uint32_t pWord = 0u, pExt = 0u;
                const bool panOk = self->queryPanPort(self->targetPort, pWord, pExt);
                const bool panGone = panOk && (x1e_typec_dp::unpackPort(pWord).mux != 4u);
                if (nowNs < self->hotplugProtectUntilNs && !panGone) {
                    self->lastUnplugSeen = seenU;
                    self->spuriousUnplugIgnored++;
                    if (self->spuriousUnplugIgnored <= 8u)
                        IOLog("[x1e-usb4-hp] ignored delayed PDF=5 unplug during 5s protect window (#%u)\n", self->spuriousUnplugIgnored);
                } else {
                    bool laneDown = false;
                    if (self->ringLock) IOLockLock(self->ringLock);
                    if (self->ctl && self->ctl->isStarted()) {
                        const uint8_t off0 = self->resolveLaneCapOff(2u);
                        uint32_t tmpCs[2] = {};
                        if (self->ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, tmpCs, 50000u))
                            laneDown = (LaneStatus(tmpCs[1]).state != 2u);
                    }
                    if (self->ringLock) IOLockUnlock(self->ringLock);
                    if (panGone || laneDown) {
                        IOLog("[x1e-usb4-hp] p%u verified unplug (panGone=%d laneDown=%d), detaching\n",
                              self->targetPort, panGone ? 1 : 0, laneDown ? 1 : 0);
                        self->handleHotplugDetach();
                        continue;
                    }
                    self->lastUnplugSeen = seenU;
                    self->spuriousUnplugIgnored++;
                    if (self->spuriousUnplugIgnored <= 8u)
                        IOLog("[x1e-usb4-hp] ignored spurious PDF=5 unplug while CL0 intact (#%u)\n", self->spuriousUnplugIgnored);
                }
            }
            if (doPeerUnpub) self->unpublishPeerXDomainPanel();
            if (panelRefresh) {
                self->updateLanePanelProps();
                if (self->usb4Net) self->usb4Net->setLinkSpeedGbps(speedGbps);
            }
            if (doPeerPub) self->publishPeerXDomainPanel();
            if (linkReady) self->ensureNetIfAndLink(true);

            // 每 400ms 检查一次物理端口在位与 CL0 健康度，快速感知硬件拔线（不被偶发数据帧推迟）
            if (self->hotplugMonitorEnabled && __atomic_load_n(&self->linkActive, __ATOMIC_ACQUIRE)) {
                const uint64_t now = monotonicNs();
                if (now >= self->lastHealthCheckNs + 400000000ULL) {
                    self->lastHealthCheckNs = now;
                    uint32_t pWord = 0u, pExt = 0u;
                    const bool panOk = self->queryPanPort(self->targetPort, pWord, pExt);
                    const bool panGone = panOk && (x1e_typec_dp::unpackPort(pWord).mux != 4u);
                    bool laneDown = false;
                    if (self->ringLock) IOLockLock(self->ringLock);
                    if (self->ctl && self->ctl->isStarted()) {
                        const uint8_t off0 = self->resolveLaneCapOff(2u);
                        uint32_t tmpCs[2] = {};
                        if (self->ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, tmpCs, 50000u)) {
                            laneDown = (LaneStatus(tmpCs[1]).state != 2u);
                        }
                    }
                    if (self->ringLock) IOLockUnlock(self->ringLock);
                    if (panGone && laneDown) {
                        IOLog("[x1e-usb4-hp] p%u hardware disconnect confirmed (panGone=1 laneDown=1), detaching\n",
                              self->targetPort);
                        self->handleHotplugDetach();
                        continue;
                    }
                    if (panGone || laneDown) self->healthBadStreak++;
                    else self->healthBadStreak = 0u;
                    if (self->healthBadStreak >= 2u) {
                        IOLog("[x1e-usb4-hp] p%u hardware disconnect detected (panGone=%d laneDown=%d)\n",
                              self->targetPort, panGone ? 1 : 0, laneDown ? 1 : 0);
                        self->handleHotplugDetach();
                        continue;
                    }
                }
            }

            if (activity > 0u) {
                idleStreak = 0u;
            } else {
                if (__atomic_exchange_n(&self->keepaliveWakeHint, 0u, __ATOMIC_ACQ_REL) != 0u) {
                    idleStreak = 0u;
                    continue;
                }
                if (idleStreak < 200u) {
                    // 刚活跃完 400us 内使用 2us 短轮询退避，覆盖雷电往返 RTT
                    idleStreak++;
                    IODelay(2u);
                } else if (idleStreak < 300u) {
                    // 接下来约 1ms 使用 10us 过渡轮询
                    idleStreak++;
                    IODelay(10u);
                } else {
                    if (idleStreak < 340u) idleStreak++;
                    if (__atomic_load_n(&self->irqAttached, __ATOMIC_ACQUIRE) &&
                        !__atomic_load_n(&self->irqStormFallback, __ATOMIC_ACQUIRE) &&
                        self->dataRing && self->dataRing->isStarted()) {
                        assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&self->keepaliveWakeHint)),
                                            THREAD_UNINT, 20u, NSEC_PER_MSEC);
                        __atomic_store_n(&self->keepaliveSleeping, 1u, __ATOMIC_SEQ_CST);
                        __atomic_thread_fence(__ATOMIC_SEQ_CST);
                        if (__atomic_load_n(&self->keepaliveWakeHint, __ATOMIC_ACQUIRE) != 0u ||
                            !__atomic_load_n(&self->keepaliveRun, __ATOMIC_ACQUIRE) ||
                            __atomic_load_n(&self->hpUnplugSimulated, __ATOMIC_ACQUIRE)) {
                            __atomic_store_n(&self->keepaliveSleeping, 0u, __ATOMIC_RELEASE);
                            clear_wait(current_thread(), THREAD_AWAKENED);
                        } else {
                            thread_block(THREAD_CONTINUE_NULL);
                            __atomic_store_n(&self->keepaliveSleeping, 0u, __ATOMIC_RELEASE);
                        }
                        if (__atomic_exchange_n(&self->keepaliveWakeHint, 0u, __ATOMIC_ACQ_REL) != 0u)
                            idleStreak = 0u;
                    } else {
                        IOSleep(1u); // 未挂中断或风暴回退时维持 1ms 轮询
                    }
                }
            }
        }
        IOLog("[x1e-usb4-r6] keepalive thread stopped\n");
        thread_terminate(current_thread());
    }

    void startKeepaliveThread()
    {
        ensureLock();
        (void)ensureRxQueue();
        if (!__atomic_load_n(&rxDeliverRun, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&rxDeliverRun, true, __ATOMIC_RELEASE);
            thread_t rth = nullptr;
            if (kernel_thread_start(rxDeliverEntry, this, &rth) == KERN_SUCCESS) {
                char nm[32];
                snprintf(nm, sizeof(nm), "x1e-usb4-p%u-rx", targetPort);
                thread_set_thread_name(rth, nm);
                rxDeliverThread = rth;
            } else {
                __atomic_store_n(&rxDeliverRun, false, __ATOMIC_RELEASE);
                IOLog("[x1e-usb4-r6] p%u rxDeliver kernel_thread_start failed\n", targetPort);
            }
        }
        if (__atomic_load_n(&keepaliveRun, __ATOMIC_ACQUIRE)) return;
        __atomic_store_n(&keepaliveRun, true, __ATOMIC_RELEASE);
        thread_t th = nullptr;
        const kern_return_t kr = kernel_thread_start(keepaliveEntry, this, &th);
        if (kr == KERN_SUCCESS) {
            char nm[32];
            snprintf(nm, sizeof(nm), "x1e-usb4-p%u-ka", targetPort);
            thread_set_thread_name(th, nm);
            keepaliveThread = th;
        } else {
            __atomic_store_n(&keepaliveRun, false, __ATOMIC_RELEASE);
            IOLog("[x1e-usb4-r6] p%u kernel_thread_start failed kr=%d\n", targetPort, kr);
        }
    }

    void stopKeepaliveThread()
    {
        const bool hadKeep = __atomic_load_n(&keepaliveRun, __ATOMIC_ACQUIRE);
        const bool hadRx = __atomic_load_n(&rxDeliverRun, __ATOMIC_ACQUIRE);
        if (hadKeep) {
            __atomic_store_n(&keepaliveRun, false, __ATOMIC_RELEASE);
            __atomic_store_n(&keepaliveWakeHint, 1u, __ATOMIC_SEQ_CST);
            thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&keepaliveWakeHint)));
        }
        if (hadRx) {
            __atomic_store_n(&rxDeliverRun, false, __ATOMIC_RELEASE);
            if (rxQueue) thread_wakeup(reinterpret_cast<event_t>(rxQueue));
        }
        if (hadKeep || hadRx) IOSleep(20u);
        for (unsigned i = 0u; i < 100u && __atomic_load_n(&rxDeliverExited, __ATOMIC_ACQUIRE) == 0u; ++i)
            IOSleep(1u);
        if (keepaliveThread) {
            thread_deallocate(keepaliveThread);
            keepaliveThread = nullptr;
        }
        if (rxDeliverThread) {
            thread_deallocate(rxDeliverThread);
            rxDeliverThread = nullptr;
        }
    }

    void clearTrace()
    {
        traceBuf[0] = '\0';
    }

    void appendTrace(const char *msg)
    {
        if (!msg || !msg[0]) return;
        const size_t cur = strlen(traceBuf);
        if (cur + 2u >= sizeof(traceBuf)) return;
        if (cur > 0u) snprintf(traceBuf + cur, sizeof(traceBuf) - cur, ";%s", msg);
        else snprintf(traceBuf, sizeof(traceBuf), "%s", msg);
    }

    // 从 DarwinBoot GpuAddon 获取并验证 40,816 B uC 固件，拷贝到私有缓冲
    uint8_t *copyVerifiedFirmware(size_t &outLen)
    {
        outLen = 0;
        IORegistryEntry *node = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
        if (!node) return nullptr;
        OSData *data = OSDynamicCast(OSData, node->getProperty("GpuAddon"));
        uint64_t range[2] = {};
        if (data && data->getLength() == sizeof(range))
            memcpy(range, data->getBytesNoCopy(), sizeof(range));
        node->release();
        if (!range[0] || !range[1] || range[1] < 24u || range[1] > (64u << 20)) return nullptr;
        auto *md = IOMemoryDescriptor::withPhysicalAddress(range[0], range[1], kIODirectionIn);
        if (!md) return nullptr;
        auto *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
        md->release();
        if (!map || !map->getVirtualAddress() || map->getLength() != range[1]) {
            if (map) map->release();
            return nullptr;
        }
        const uint8_t *p = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
        const size_t n = size_t(range[1]);
        uint8_t *result = nullptr;
        if (!memcmp(p, "NGPUADD2X1EW", 12) && fwLong(p + 16) == n) {
            const uint32_t count = fwWord(p + 12);
            static constexpr char targetName[48] = "x1e-usb4-uc.bin";
            if (count <= 16u && 24u + 64u * count <= n) {
                for (uint32_t i = 0; i < count; ++i) {
                    const uint8_t *e = p + 24u + i * 64u;
                    const uint64_t off = fwLong(e + 48u), sz = fwLong(e + 56u);
                    if (!memcmp(e, targetName, sizeof(targetName)) && sz == 40816u && off <= n && sz <= n - off) {
                        result = static_cast<uint8_t *>(IOMalloc(40816u));
                        if (result) {
                            memcpy(result, p + off, 40816u);
                            outLen = 40816u;
                        }
                        break;
                    }
                }
            }
        }
        map->release();
        return result;
    }

    uint32_t readSocSerial()
    {
        using namespace x1e_adsp_survey;
        auto *md = IOMemoryDescriptor::withPhysicalAddress(kSmemPhys, kSmemSize, kIODirectionIn);
        if (!md) return 0;
        auto *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
        md->release();
        if (!map || !map->getVirtualAddress() || map->getLength() != kSmemSize) {
            if (map) map->release();
            return 0;
        }
        auto *words = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress());
        auto rd = [words](uint32_t off) {
            return ((off & 3u) || off >= kSmemSize) ? 0xFFFFFFFFu : words[off / 4u];
        };
        uint32_t first = 0, second = 0;
        const char *e1 = x1e_usb4::readSocSerial(rd, first);
        __asm__ volatile("dsb sy" ::: "memory");
        const char *e2 = x1e_usb4::readSocSerial(rd, second);
        map->release();
        return (!e1 && !e2 && first && first == second) ? first : 0u;
    }

    void unpublishPeerXDomainPanel()
    {
        if (tbXdomSvc) {
            tbXdomSvc->terminate();
            tbXdomSvc->release();
            tbXdomSvc = nullptr;
        }
        if (tbXdomLink) {
            tbXdomLink->terminate();
            tbXdomLink->release();
            tbXdomLink = nullptr;
        }
        xdomPanelPublished = false;
        for (unsigned p = 2u; p <= 3u; ++p) {
            if (!tbPorts[p]) continue;
            tbPorts[p]->setProperty("Current Link Speed", 0ULL, 32);
            tbPorts[p]->setProperty("Current Link Width", 0ULL, 32);
            tbPorts[p]->setProperty("Link State", 7ULL, 32);
        }
    }

    // 务必在释放 ringLock 后调用：将实读到的对端 XDomain 主机与服务挂到 IOThunderboltPort@2 下
    void publishPeerXDomainPanel()
    {
        if (!tbPorts[2] || !xdom.peerUuidValid || !xdom.peerPropsComplete || !xdom.peerInfo.valid)
            return;
        if (xdomPanelPublished) unpublishPeerXDomainPanel();

        auto *link = new IOThunderboltXDomainLink;
        if (!link || !link->init() || !link->attach(tbPorts[2])) {
            if (link) link->release();
            return;
        }
        char peerUuidStr[40] = {};
        formatLocalDomainUuid(xdom.peerUuid, peerUuidStr);
        link->setName("IOThunderboltXDomainLink");
        link->setProperty("Vendor ID", uint64_t(xdom.peerInfo.vendorId), 32);
        link->setProperty("Device ID", uint64_t(xdom.peerInfo.deviceId), 32);
        link->setProperty("Device Model Revision", uint64_t(xdom.peerInfo.deviceRev), 32);
        if (xdom.peerInfo.vendorName[0])
            link->setProperty("Vendor Name", xdom.peerInfo.vendorName);
        if (xdom.peerInfo.deviceName[0])
            link->setProperty("Device Name", xdom.peerInfo.deviceName);
        link->setProperty("Domain UUID", peerUuidStr);
        link->setProperty("Route String", 2ULL, 64);
        link->registerService();
        tbXdomLink = link;

        if (xdom.peerInfo.hasNetService) {
            auto *svc = new IOThunderboltXDomainService;
            if (svc && svc->init() && svc->attach(tbXdomLink)) {
                char svcUuidStr[40] = {};
                formatLocalDomainUuid(xdom.peerInfo.netSvcUuid, svcUuidStr);
                svc->setName("IOThunderboltXDomainService");
                svc->setProperty("Service Key", "network");
                // "network" little-endian 64-bit value, matching Apple IOThunderboltXDomainService
                static constexpr uint64_t kNetworkServiceKeyValue = 0x006B726F7774656EULL;
                svc->setProperty("Service Key Value", kNetworkServiceKeyValue, 64);
                svc->setProperty("Protocol Settings", 0ULL, 32);
                svc->setProperty("Protocol ID", uint64_t(xdom.peerInfo.netProtoId), 32);
                svc->setProperty("Protocol Version", uint64_t(xdom.peerInfo.netProtoVer), 32);
                svc->setProperty("Protocol Revision", uint64_t(xdom.peerInfo.netProtoRev), 32);
                svc->setProperty("Service UUID", svcUuidStr);
                svc->registerService();
                tbXdomSvc = svc;
            } else if (svc) {
                svc->release();
            }
        }
        xdomPanelPublished = true;
        updateLanePanelProps();
        IOLog("[x1e-usb4-panel] published XDomainLink vendor=%s(%#x) dev=%s(%#x) netSvc=%d\n",
              xdom.peerInfo.vendorName, xdom.peerInfo.vendorId,
              xdom.peerInfo.deviceName, xdom.peerInfo.deviceId,
              xdom.peerInfo.hasNetService ? 1 : 0);
    }

    void formatPanelDomain(char out[40]) const
    {
        // Keep the panel's v4 placeholder until the host router supplies its identity.
        static constexpr uint32_t placeholder[4] = {0u, 0x00400000u, 0x80u, 0u};
        const auto &id = xdom.localUuid;
        const bool ready = id[0] || id[1] || id[2] || id[3];
        formatLocalDomainUuid(ready ? id : placeholder, out);
    }

    void unpublishDownstreamPanel()
    {
        for (unsigned i = 0u; i < 64u; ++i) {
            if (devTbPorts[i]) {
                devTbPorts[i]->terminate();
                devTbPorts[i]->release();
                devTbPorts[i] = nullptr;
            }
        }
        if (devTbSwitch) {
            devTbSwitch->terminate();
            devTbSwitch->release();
            devTbSwitch = nullptr;
        }
        if (devUpPort) {
            devUpPort->terminate();
            devUpPort->release();
            devUpPort = nullptr;
        }
        devPanelPublished = false;
        for (unsigned p = 2u; p <= 3u; ++p) {
            if (!tbPorts[p]) continue;
            tbPorts[p]->setProperty("Current Link Speed", 0ULL, 32);
            tbPorts[p]->setProperty("Current Link Width", 0ULL, 32);
            tbPorts[p]->setProperty("Link State", 7ULL, 32);
        }
    }

    // 在释放 ringLock 后调用：将下游 Device Router 挂到 Host IOThunderboltPort@2 下，严格对齐真 Mac 与 check_panel.py --require-device
    void publishDownstreamPanel()
    {
        if (!tbPorts[2] || !devRouterValid || devRouter.uid == 0ULL) return;
        if (devPanelPublished) unpublishDownstreamPanel();

        // SPThunderboltReporter 遍历 Host IOThunderboltPort@2 下期待 Upstream IOThunderboltPort -> 子 IOThunderboltSwitchUSB4
        auto *upPort = new IOThunderboltPort;
        if (!upPort || !upPort->init() || !upPort->attach(tbPorts[2])) {
            if (upPort) upPort->release();
            return;
        }
        const uint8_t upNum = devRouter.upstreamPort;
        char upLoc[8];
        snprintf(upLoc, sizeof(upLoc), "%u", unsigned(upNum));
        upPort->setLocation(upLoc);
        upPort->setProperty("Adapter Type", 1ULL, 32);
        upPort->setProperty("Port Number", uint64_t(upNum), 32);
        upPort->setProperty("Description", "Thunderbolt Port");
        upPort->setProperty("Vendor ID", uint64_t(devRouter.vendor), 32);
        upPort->setProperty("Device ID", uint64_t(devRouter.device), 32);
        upPort->setProperty("Revision ID", uint64_t(devRouter.revision), 32);
        upPort->setProperty("Thunderbolt Version", uint64_t(devRouter.usb4Version ? devRouter.usb4Version : 32u), 32);
        if (devRouter.upLane1 != 0u) {
            upPort->setProperty("Lane", 1ULL, 32);
            upPort->setProperty("Dual-Link Port", uint64_t(devRouter.upLane1), 32);
            upPort->setProperty("Dual-Link Port RID", 0ULL, 32);
            upPort->setProperty("Link Bandwidth", uint64_t(devLinkSpeedGbps > 0u ? devLinkSpeedGbps * 10u : 400u), 32);
        }
        if (upNum < 64u) {
            const auto &ua = devRouter.adapters[upNum];
            upPort->setProperty("Max In Hop ID", uint64_t(ua.maxInHop), 32);
            upPort->setProperty("Max Out Hop ID", uint64_t(ua.maxOutHop), 32);
            if (ua.laneCs0 != 0u) {
                const LaneStatus ls(ua.laneCs1);
                upPort->setProperty("Supported Link Speed", uint64_t((ua.laneCs0 >> 16) & 15u), 32);
                upPort->setProperty("Supported Link Width", uint64_t((ua.laneCs0 >> 20) & 3u), 32);
                upPort->setProperty("Current Link Speed", uint64_t(ls.speed), 32);
                upPort->setProperty("Current Link Width", uint64_t(ls.width), 32);
                upPort->setProperty("Target Link Speed", uint64_t(ua.laneCs1 & 15u), 32);
                upPort->setProperty("Target Link Width", uint64_t((ua.laneCs1 >> 4) & 3u), 32);
                upPort->setProperty("Link State", uint64_t(ls.state), 32);
            }
        }
        upPort->registerService();
        devUpPort = upPort;

        auto *sw = new IOThunderboltSwitchUSB4;
        if (!sw || !sw->init() || !sw->attach(devUpPort)) {
            if (sw) sw->release();
            devUpPort->terminate();
            devUpPort->release();
            devUpPort = nullptr;
            return;
        }
        char domainUuidStr[40];
        formatPanelDomain(domainUuidStr);
        sw->setName("IOThunderboltSwitchUSB4");
        sw->setProperty("UID", devRouter.uid, 64);
        sw->setProperty("Route String", devRouter.route, 64);
        sw->setProperty("Domain UUID", domainUuidStr);
        if (devRouter.dromValid && devRouter.drom.hasProductDesc) {
            // 对齐真 MacBook IOThunderboltSwitchUSB4：不设字符串 "Firmware Version"，提供 16B "Product Description" 与 ROM/EEPROM 整数属性
            sw->setProperty("Device Model Revision", uint64_t(devRouter.drom.modelRev), 32);
            sw->setProperty("ROM Version", uint64_t(devRouter.drom.romVer), 32);
            sw->setProperty("EEPROM Revision", uint64_t(devRouter.drom.eepromRev), 32);
            if (OSData *pdData = OSData::withBytes(devRouter.drom.productDesc, sizeof(devRouter.drom.productDesc))) {
                sw->setProperty("Product Description", pdData);
                pdData->release();
            }
        } else {
            sw->setProperty("Firmware Version", "USB4");
            sw->setProperty("Device Model Revision", uint64_t(devRouter.revision), 32);
        }
        if (devRouter.dromValid && devRouter.dromRawLen > 0u) {
            if (OSData *dromData = OSData::withBytes(devRouter.dromRaw, devRouter.dromRawLen)) {
                sw->setProperty("DROM", dromData);
                dromData->release();
            }
        }
        sw->setProperty("Depth", 1ULL, 32);
        sw->setProperty("Router ID", devRouter.route & 0xFULL, 32);
        sw->setProperty("Vendor ID", uint64_t(devRouter.vendor), 32);
        sw->setProperty("Device ID", uint64_t(devRouter.device), 32);
        sw->setProperty("Revision ID", uint64_t(devRouter.revision), 32);
        sw->setProperty("Device Vendor ID", uint64_t(devRouter.vendor), 32);
        sw->setProperty("Device Model ID", uint64_t(devRouter.device), 32);
        sw->setProperty("Vendor Name", devRouter.vendorName);
        sw->setProperty("Device Name", devRouter.deviceName);
        sw->setProperty("Device Vendor Name", devRouter.vendorName);
        sw->setProperty("Device Model Name", devRouter.deviceName);
        sw->setProperty("Upstream Port Number", uint64_t(devRouter.upstreamPort), 32);
        sw->setProperty("Max Port Number", uint64_t(devRouter.maxAdapter), 32);
        sw->setProperty("Thunderbolt Version", uint64_t(devRouter.usb4Version ? devRouter.usb4Version : 32u), 32);
        applyPanelPm(sw, true);
        sw->registerService();
        devTbSwitch = sw;

        for (unsigned p = 1u; p <= devRouter.maxAdapter && p < 64u; ++p) {
            const auto &a = devRouter.adapters[p];
            if (a.type == kAdpTypeInactive || p == devRouter.upstreamPort) continue;
            auto *po = new IOThunderboltPort;
            if (!po || !po->init() || !po->attach(sw)) {
                if (po) po->release();
                continue;
            }
            char loc[8];
            snprintf(loc, sizeof(loc), "%u", p);
            po->setLocation(loc);
            po->setProperty("Adapter Type", uint64_t(a.type), 32);
            po->setProperty("Port Number", uint64_t(p), 32);
            po->setProperty("Vendor ID", uint64_t(devRouter.vendor), 32);
            po->setProperty("Device ID", uint64_t(devRouter.device), 32);
            po->setProperty("Revision ID", uint64_t(devRouter.revision), 32);
            po->setProperty("Thunderbolt Version", uint64_t(devRouter.usb4Version ? devRouter.usb4Version : 32u), 32);
            po->setProperty("Max In Hop ID", uint64_t(a.maxInHop), 32);
            po->setProperty("Max Out Hop ID", uint64_t(a.maxOutHop), 32);
            if (a.type == kAdpTypeLane && a.laneCs0 != 0u) {
                const LaneStatus ls(a.laneCs1);
                po->setProperty("Supported Link Speed", uint64_t((a.laneCs0 >> 16) & 15u), 32);
                po->setProperty("Supported Link Width", uint64_t((a.laneCs0 >> 20) & 3u), 32);
                po->setProperty("Current Link Speed", uint64_t(ls.speed), 32);
                po->setProperty("Current Link Width", uint64_t(ls.width), 32);
                po->setProperty("Target Link Speed", uint64_t(a.laneCs1 & 15u), 32);
                po->setProperty("Target Link Width", uint64_t((a.laneCs1 >> 4) & 3u), 32);
                po->setProperty("Link State", uint64_t(ls.state), 32);
                po->setProperty("Description", "Thunderbolt Port");
                if (p == devRouter.upLane1) {
                    po->setProperty("Lane", 2ULL, 32);
                    po->setProperty("Dual-Link Port", uint64_t(devRouter.upLane0), 32);
                    po->setProperty("Dual-Link Port RID", 0ULL, 32);
                    po->setProperty("Link Bandwidth", 0ULL, 32);
                }
            } else if (a.type == kAdpTypePcieUp) {
                po->setProperty("Description", "PCIe Adapter");
            } else if (a.type == kAdpTypeUsb3Up) {
                po->setProperty("Description", "USB Adapter");
            }
            po->registerService();
            devTbPorts[p] = po;
        }
        devPanelPublished = true;
        updateLanePanelProps();
        IOLog("[x1e-usb4-panel] p%u published downstream Switch route=%#llx %s / %s (%04x:%04x) %uG\n",
              targetPort, static_cast<unsigned long long>(devRouter.route),
              devRouter.vendorName, devRouter.deviceName,
              devRouter.vendor, devRouter.device, devLinkSpeedGbps);
    }

    uint8_t resolveHostPcieCapOff(uint8_t port)
    {
        if (hostPcieCapOff >= 9u) return hostPcieCapOff;
        if (!ctl || !ctl->isStarted() || port == 0u || port > tree.root.maxAdapter) return 0u;
        hostPcieCapOff = findAdapterCapability(*ctl, 0ULL, port, tree.root.adapters[port].firstCapability, kAdpCapPcie, 100000u);
        return hostPcieCapOff;
    }

    // 枚举下游 Device Router + 40G Bonding + DROM + 雷电树 + PCIe 隧道 + NVMe 块设备（绝不在持有 ringLock 时调用）
    bool attachDownstreamDevice()
    {
        if (!ctl || !ctl->isStarted() || !treeValid) return false;
        const uint8_t off0 = resolveLaneCapOff(2u);
        const uint8_t off1 = resolveLaneCapOff(3u);

        bool enumOk = false;
        if (ringLock) IOLockLock(ringLock);
        enumOk = enumerateDownstreamRouter(*ctl, 2ULL, devRouter, 200000u);
        if (ringLock) IOLockUnlock(ringLock);
        if (!enumOk) {
            const NhiRing0Stats &st = ctl->stats();
            IOLog("[x1e-usb4-ds] p%u enumerate route=2 failed step=%s cs0..6=%08x %08x %08x %08x %08x %08x %08x to=%u err=%u\n",
                  targetPort, devRouter.step, devRouter.rawCs[0], devRouter.rawCs[1], devRouter.rawCs[2], devRouter.rawCs[3],
                  devRouter.rawCs[4], devRouter.rawCs[5], devRouter.rawCs[6],
                  st.timeouts, st.errors);
            snprintf(devSummary, sizeof(devSummary), "enum-fail:%s", devRouter.step);
            return false;
        }
        devRouterValid = true;
        IOLog("[x1e-usb4-ds] p%u found route=2 vid=%04x:%04x ver=%#x cmuv=%#x depth=%u up=%u/%u pcieUp=%u(cap=%#x) usb3Up=%u maxAdp=%u cs5=%#x cs6=%#x\n",
              targetPort, devRouter.vendor, devRouter.device, unsigned(devRouter.usb4Version),
              unsigned(devRouter.cmUsb4Version), unsigned(devRouter.depth),
              unsigned(devRouter.upLane0), unsigned(devRouter.upLane1),
              unsigned(devRouter.pcieUpPort), unsigned(devRouter.pcieUpCap),
              unsigned(devRouter.usb3UpPort), unsigned(devRouter.maxAdapter),
              devRouter.rawCs[5], devRouter.rawCs[6]);

        // USB4 Router 必须显式置位 ROUTER_CS_5.PTO | CV 并等待 CS_6.CR 就绪，防止硬盘盒看门狗 10s 后退回 USB3
        if (devRouter.usb4()) {
            bool ptoCvOk = false;
            if (ringLock) IOLockLock(ringLock);
            ptoCvOk = writeDownstreamUsb4PtoCv(*ctl, devRouter, 200000u);
            if (ringLock) IOLockUnlock(ringLock);
            bool crOk = false;
            if (ptoCvOk) {
                for (unsigned attempt = 0u; attempt < 25u; ++attempt) {
                    if (ringLock) IOLockLock(ringLock);
                    crOk = pollDownstreamUsb4ConfigReady(*ctl, devRouter, 100000u);
                    if (ringLock) IOLockUnlock(ringLock);
                    if (crOk) break;
                    IOSleep(20u);
                }
            }
            IOLog("[x1e-usb4-ds] p%u usb4-cfg pto/cv=%d cr=%d cs5=%#x cs6=%#x\n",
                  targetPort, ptoCvOk ? 1 : 0, crOk ? 1 : 0, devRouter.rawCs[5], devRouter.rawCs[6]);
        }

        // 尝试 Dual-Lane Bonding 冲 40 Gb/s（失败不阻断）
        if (ringLock) IOLockLock(ringLock);
        uint32_t h0Cs1 = 0u, h1Cs1 = 0u;
        const bool bonded = bondDownstreamDualLane(
            *ctl, 2u, off0, 3u, off1, devRouter,
            [](uint32_t ms) { IOSleep(ms); }, h0Cs1, h1Cs1, 100000u);
        (void)ctl->readConfig(ConfigRead{0ULL, off0, 2u, 2u, 0u, Space::Adapter}, lane0Cs, 100000u);
        (void)ctl->readConfig(ConfigRead{0ULL, off1, 2u, 3u, 0u, Space::Adapter}, lane1Cs, 100000u);
        readPortCs18_19();
        if (ringLock) IOLockUnlock(ringLock);

        const uint32_t gbps = calcNegotiatedSpeedGbps(lane0Cs[1]);
        if (gbps > 0u) lastBondSpeedGbps = gbps;
        devLinkSpeedGbps = (devRouter.linkSpeedGbps > lastBondSpeedGbps) ? devRouter.linkSpeedGbps : lastBondSpeedGbps;
        IOLog("[x1e-usb4-ds] p%u bonding=%d speed=%uG l0=%08x/%08x l1=%08x/%08x\n",
              targetPort, bonded ? 1 : 0, devLinkSpeedGbps, lane0Cs[0], lane0Cs[1], lane1Cs[0], lane1Cs[1]);

        // 读取下游 DROM 获取真实厂商/型号
        if (ringLock) IOLockLock(ringLock);
        const bool dromOk = readDownstreamDrom(*ctl, devRouter, [](uint32_t ms) { IOSleep(ms); }, 150000u);
        if (ringLock) IOLockUnlock(ringLock);
        IOLog("[x1e-usb4-ds] p%u drom ok=%d step=%s op=%#x len=%u rom=%#x eep=%#x mrev=%#x vendor=\"%s\" model=\"%s\"\n",
              targetPort, dromOk ? 1 : 0, devRouter.dromFailStep, devRouter.dromLastOp,
              unsigned(devRouter.dromRawLen),
              unsigned(devRouter.drom.romVer), unsigned(devRouter.drom.eepromRev),
              unsigned(devRouter.drom.modelRev),
              devRouter.vendorName, devRouter.deviceName);

        // 先挂出下游雷电树面板（释放 ringLock 状态下安全操作 IORegistry）
        __atomic_store_n(&downstreamActive, true, __ATOMIC_RELEASE);
        __atomic_store_n(&linkActive, true, __ATOMIC_RELEASE);
        setPanelPowerState(true);
        publishDownstreamPanel();

        // 若下游支持 PCIe Tunneling，编程 4 跳 Path 并启动 X1E Tunnel PCIe 根复合体
        uint8_t hostPciePort = 0u;
        for (uint8_t p = 1u; p <= tree.root.maxAdapter && p < 64u; ++p) {
            if (tree.root.adapters[p].type == kAdpTypePcieDown) { hostPciePort = p; break; }
        }
        if (hostPciePort != 0u && devRouter.pcieUpPort != 0u && devRouter.pcieUpCap >= 9u) {
            uint32_t hPcieCs4 = 0u, hLaneCs4 = 0u;
            uint8_t hPcieCap = 0u;
            bool pathOk = false;
            if (ringLock) IOLockLock(ringLock);
            hPcieCap = resolveHostPcieCapOff(hostPciePort);
            (void)ctl->readConfig(ConfigRead{0ULL, 4u, 1u, hostPciePort, 0u, Space::Adapter}, &hPcieCs4, 100000u);
            (void)ctl->readConfig(ConfigRead{0ULL, 4u, 1u, 2u, 0u, Space::Adapter}, &hLaneCs4, 100000u);
            const uint16_t hPcieTot = uint16_t((hPcieCs4 >> 20) & 0x3FFu);
            const uint16_t hPcieNfc = uint16_t(hPcieCs4 & 0x3FFu);
            const uint16_t hLaneTot = uint16_t((hLaneCs4 >> 20) & 0x3FFu);
            const uint16_t hLaneNfc = uint16_t(hLaneCs4 & 0x3FFu);
            pathOk = enablePcieTunnelPaths(*ctl, hostPciePort, hPcieCap, 2u,
                                           hPcieTot, hPcieNfc, hLaneTot, hLaneNfc,
                                           devRouter, &pciePathFailStep, 200000u);
            if (ringLock) IOLockUnlock(ringLock);
            IOLog("[x1e-usb4-ds] p%u PCIe path ok=%d step=%s hPcie=%u(cap=%#x buf=%u/%u) hLane=%u/%u dPcie=%u/%u dLane=%u/%u\n",
                  targetPort, pathOk ? 1 : 0, pciePathFailStep,
                  unsigned(hostPciePort), unsigned(hPcieCap), unsigned(hPcieTot), unsigned(hPcieNfc),
                  unsigned(hLaneTot), unsigned(hLaneNfc),
                  unsigned(devRouter.adapters[devRouter.pcieUpPort].totalBuffers),
                  unsigned(devRouter.adapters[devRouter.pcieUpPort].nfcBuffers),
                  unsigned(devRouter.adapters[devRouter.upLane0].totalBuffers),
                  unsigned(devRouter.adapters[devRouter.upLane0].nfcBuffers));

            if (pathOk) {
                pcieTunnelActive = true;
                if (autoPcieBringup) {
                    (void)attachPcieAndNvme();
                } else {
                    IOLog("[x1e-usb4-ds] p%u PCIe path ready; autoPcieBringup=0 (run ctrl=%u for clk-probe, %u for pcie+nvme)\n",
                          targetPort, 310u + targetPort, 320u + targetPort);
                }
            }
        } else {
            IOLog("[x1e-usb4-ds] p%u downstream has no PCIe Up adapter (pcieUp=%u cap=%#x usb3Up=%u)\n",
                  targetPort, unsigned(devRouter.pcieUpPort), unsigned(devRouter.pcieUpCap), unsigned(devRouter.usb3UpPort));
        }

        snprintf(devSummary, sizeof(devSummary), "%s/%s(%04x:%04x) %uG pcie=%s(%d) nvme=%s",
                 devRouter.vendorName, devRouter.deviceName, devRouter.vendor, devRouter.device,
                 devLinkSpeedGbps, pcieTunnel.diag.step, pcieTunnel.diag.err,
                 nvmeBlock ? nvmeBlock->fProduct : "-");
        updateLastR3Snapshot();
        return true;
    }

    void updateLastR3Snapshot()
    {
        snprintf(lastR3Snapshot, sizeof(lastR3Snapshot),
                 "vid=%04x:%04x %s/%s %uG bond=%d cr=%d path=%s pcie=%s(%d,lt=%#x,ls=%#x,d=%u) nvme=%s(%02x:%02x.%u,b0=%#llx,G%ux%u)",
                 devRouter.vendor, devRouter.device,
                 devRouter.vendorName[0] ? devRouter.vendorName : "-",
                 devRouter.deviceName[0] ? devRouter.deviceName : "-",
                 devLinkSpeedGbps, devRouter.bonded ? 1 : 0, devRouter.configReady ? 1 : 0,
                 pciePathFailStep, pcieTunnel.diag.step, pcieTunnel.diag.err,
                 pcieTunnel.diag.ltssm, pcieTunnel.diag.rootLnkSta, pcieTunnel.diag.scanDevices,
                 nvmeBlock ? nvmeBlock->fProduct : "-",
                 pcieTunnel.diag.nvme.bus, pcieTunnel.diag.nvme.dev, pcieTunnel.diag.nvme.fn,
                 static_cast<unsigned long long>(pcieTunnel.diag.nvme.bar0Phys),
                 unsigned(pcieTunnel.diag.nvme.pcieLinkSpeed), unsigned(pcieTunnel.diag.nvme.pcieLinkWidth));
    }

    // 仅探测 Tunnel PCIe 时钟/GDSC/rtr 0x82000，绝不触碰 DBI/PARF（ctrl=310+p）
    int32_t probePcieClocks()
    {
        if (!bus.gcc.va || !bus.rtr.va) {
            if (!bus.mapAll()) return -10;
        }
        const bool ok = pcieTunnel.probeClocksOnly(bus, targetPort);
        updateLastR3Snapshot();
        return ok ? 0 : pcieTunnel.diag.err;
    }

    // 单步诊断 ctrl=401..427（411..417 对应 Port 1）
    int32_t nvmeFeatureCmd(uint32_t which)
    {
        if (!nvmeBlock) return -19;
        int rc = -22;
        if (which == 0u) rc = nvmeBlock->queryFeatures();
        else if (which == 1u) rc = nvmeBlock->setVolatileWriteCache(true);
        else if (which >= 10u && which <= 17u) // 10..13 写 / 14..17 读：1、2、4、16 MiB
            rc = nvmeBlock->setMaxXferMiB(which < 14u, (which & 3u) == 1u ? 16u : (which & 3u) == 2u ? 1u : (which & 3u) == 3u ? 2u : 4u);
        else if (which >= 100u) rc = nvmeBlock->setMaxCmdKiB(which - 100u);
        updateLastR3Snapshot();
        return rc;
    }

    // 仅调试：不通知存储层，直接断物理链路（tunnelOnly=false）或只断 PCIe 隧道路径（true），复现真实掉线的先后顺序
    int32_t abruptDrop(bool tunnelOnly)
    {
        if (!nvmeBlock || !ctl || !ctl->isStarted()) return -19;
        ensureLock();
        IOLog("[x1e-usb4-hp] p%u DEBUG abrupt drop tunnelOnly=%d\n", targetPort, tunnelOnly ? 1 : 0);
        IOSleep(300u); // 让日志先落盘
        if (ringLock) IOLockLock(ringLock);
        int32_t rc = 0;
        if (tunnelOnly) {
            uint8_t hostPciePort = 0u;
            for (uint8_t p = 1u; p <= tree.root.maxAdapter && p < 64u; ++p)
                if (tree.root.adapters[p].type == kAdpTypePcieDown) { hostPciePort = p; break; }
            disablePcieTunnelPaths(*ctl, hostPciePort, hostPcieCapOff, 2u, devRouter, false, 100000u);
        } else {
            rc = r1McuDisconnect(bus, boot);
        }
        if (ringLock) IOLockUnlock(ringLock);
        IOLog("[x1e-usb4-hp] p%u DEBUG abrupt drop done rc=%d\n", targetPort, rc);
        return rc;
    }

    int32_t setNvmeHmb(bool enable, uint32_t capMiB = 128u)
    {
        if (!nvmeBlock) return -19;
        const int rc = nvmeBlock->setHmb(enable, capMiB);
        updateLastR3Snapshot();
        return rc;
    }

    int32_t setNvmeMrrs(uint8_t mrrsCode)
    {
        if (!pcieTunnel.setNvmeMrrs(mrrsCode)) return -16;
        updateLastR3Snapshot();
        return 0;
    }

    int32_t runPcieStep(uint32_t step)
    {
        if (!bus.gcc.va || !bus.rtr.va) {
            if (!bus.mapAll()) return -10;
        }
        bool ok = false;
        if (step == 1u) ok = pcieTunnel.probeClocksOnly(bus, targetPort);
        else if (step == 2u) ok = pcieTunnel.stepMapAndReadParf(bus, targetPort);
        else if (step == 3u) ok = pcieTunnel.stepMapAndReadDbi(bus, targetPort);
        else if (step == 4u) ok = pcieTunnel.stepRcMode(bus, targetPort);
        else if (step == 5u) ok = pcieTunnel.stepParfDbiSetup(bus, targetPort);
        else if (step == 6u) ok = pcieTunnel.stepTrainAndScan(bus, targetPort);
        else if (step == 7u) {
            if (!pcieTunnel.diag.nvme.found) {
                updateLastR3Snapshot();
                return -14;
            }
            if (!nvmeBlock) {
                const auto &ne = pcieTunnel.diag.nvme;
                auto *blk = new X1EUsb4NvmeBlock;
                if (blk) {
                    blk->fBar0Phys = ne.bar0Phys;
                    blk->fBar0Size = uint32_t(ne.bar0Size);
                    IOService *blkParent = devTbSwitch ? static_cast<IOService *>(devTbSwitch)
                                                       : (svcParent ? svcParent : static_cast<IOService *>(tbCtrl));
                    if (blk->init(nullptr) && blk->attach(blkParent) && blk->start(blkParent)) {
                        nvmeBlock = blk;
                        ok = true;
                        IOLog("[x1e-usb4-ds] p%u NVMe block attached (step7): \"%s\"\n", targetPort, blk->fProduct);
                    } else {
                        blk->detach(blkParent);
                        blk->release();
                    }
                }
            } else {
                ok = true;
            }
        } else {
            return -15;
        }
        updateLastR3Snapshot();
        return ok ? 0 : (pcieTunnel.diag.err ? pcieTunnel.diag.err : -13);
    }

    // 启动 X1E Tunnel PCIe 根复合体并扫描挂载 X1EUsb4NvmeBlock（ctrl=320+p 或 autoPcieBringup=true）
    int32_t attachPcieAndNvme()
    {
        if (!pcieTunnelActive) {
            IOLog("[x1e-usb4-ds] p%u attachPcieAndNvme refused: PCIe tunnel path not active\n", targetPort);
            return -11;
        }
        if (nvmeBlock) return 0;
        IOSleep(30u);
        // Only a failed scan of the known P0/P1 ASM246x chain asks for this guard.
        // PAN generation catches an unplug/replug in the same orientation.
        uint64_t cableGen = 0;
        const uint32_t asmPort = targetPort;
        auto sameAsmCable = [this, asmPort, &cableGen]() {
            if (asmPort > 1u || targetPort != asmPort ||
                devRouter.vendor != 0x174cu || devRouter.device != 0x2463u ||
                !portClaimed || !treeValid || !devRouterValid || !pcieTunnelActive || nvmeBlock ||
                !__atomic_load_n(&linkActive, __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&downstreamActive, __ATOMIC_ACQUIRE) || !panWord) {
                IOLog("[x1e-usb4-pcie] ASM refused state claim=%d tree=%d router=%d path=%d link=%d ds=%d pan=%#x\n",
                      portClaimed, treeValid, devRouterValid, pcieTunnelActive, linkActive, downstreamActive, panWord);
                return false;
            }
            const auto pan = x1e_typec_dp::unpackPort(panWord);
            if (!pan.valid || pan.mux != 4u || !sameUsb4Cable()) {
                IOLog("[x1e-usb4-pcie] ASM cable unavailable pan=%#x ext=%#x\n", panWord, panExt);
                return false;
            }
            OSDictionary *match = IOService::serviceMatching("AppleParavirtDisplay");
            if (!match) { IOLog("[x1e-usb4-pcie] ASM no match\n"); return false; }
            IOService *disp = IOService::copyMatchingService(match);
            match->release();
            if (!disp) { IOLog("[x1e-usb4-pcie] ASM no provider\n"); return false; }
            x1e_typec::PanSnapshot snap{};
            const auto kr = disp->callPlatformFunction("X1ETypecPanSnapshotV1", false,
                                                       reinterpret_cast<void *>(uintptr_t(asmPort)),
                                                       &snap, nullptr, nullptr);
            disp->release();
            if (kr != kIOReturnSuccess || !snap.valid || snap.port != asmPort || !snap.generation || snap.open ||
                snap.mux != 4u || snap.orientation != pan.orientation || snap.svid != pan.svid ||
                snap.ext != panExt || (cableGen && snap.generation != cableGen)) {
                IOLog("[x1e-usb4-pcie] ASM PAN rejected p%u got=%u kr=%#x gen=%llu/%llu valid=%u mux=%u ext=%#x\n",
                      asmPort, unsigned(snap.port), unsigned(kr), (unsigned long long)snap.generation, (unsigned long long)cableGen,
                      unsigned(snap.valid), unsigned(snap.mux), unsigned(snap.ext));
                return false;
            }
            if (!cableGen) cableGen = snap.generation;
            return true;
        };
        if (pcieTunnel.bringUpAndScan(bus, targetPort, sameAsmCable) && pcieTunnel.diag.nvme.found) {
            const auto &ne = pcieTunnel.diag.nvme;
            auto *blk = new X1EUsb4NvmeBlock;
            if (blk) {
                blk->fBar0Phys = ne.bar0Phys;
                blk->fBar0Size = uint32_t(ne.bar0Size);
                IOService *blkParent = devTbSwitch ? static_cast<IOService *>(devTbSwitch)
                                                   : (svcParent ? svcParent : static_cast<IOService *>(tbCtrl));
                if (blk->init(nullptr) && blk->attach(blkParent) && blk->start(blkParent)) {
                    nvmeBlock = blk;
                    IOLog("[x1e-usb4-ds] p%u NVMe block attached: \"%s\" %llu MiB (Gen%u x%u)\n",
                          targetPort, blk->fProduct, (blk->fBlocks * blk->fBlockSize) >> 20,
                          unsigned(ne.pcieLinkSpeed), unsigned(ne.pcieLinkWidth));
                } else {
                    blk->detach(blkParent);
                    blk->release();
                    IOLog("[x1e-usb4-ds] p%u NVMe block init/start failed\n", targetPort);
                    return -12;
                }
            }
        } else {
            IOLog("[x1e-usb4-ds] p%u PCIe tunnel failed step=%s err=%d ltssm=%#x\n",
                  targetPort, pcieTunnel.diag.step, pcieTunnel.diag.err, pcieTunnel.diag.ltssm);
            snprintf(devSummary, sizeof(devSummary), "%s/%s(%04x:%04x) %uG pcie=%s(%d) nvme=-",
                     devRouter.vendorName, devRouter.deviceName, devRouter.vendor, devRouter.device,
                     devLinkSpeedGbps, pcieTunnel.diag.step, pcieTunnel.diag.err);
            updateLastR3Snapshot();
            return pcieTunnel.diag.err ? pcieTunnel.diag.err : -13;
        }
        snprintf(devSummary, sizeof(devSummary), "%s/%s(%04x:%04x) %uG pcie=%s(%d) nvme=%s",
                 devRouter.vendorName, devRouter.deviceName, devRouter.vendor, devRouter.device,
                 devLinkSpeedGbps, pcieTunnel.diag.step, pcieTunnel.diag.err,
                 nvmeBlock ? nvmeBlock->fProduct : "-");
        updateLastR3Snapshot();
        return 0;
    }

    // 安全拆解下游 NVMe + PCIe 隧道 + 雷电树面板（绝不在持有 ringLock 时调用）
    void detachDownstreamDevice(bool devicePresent)
    {
        __atomic_store_n(&downstreamActive, false, __ATOMIC_RELEASE);
        if (nvmeBlock) {
            if (devicePresent) (void)nvmeBlock->setHmb(false); // 盘还在：先让它交还 HMB 再拆
            // 顺序很重要：同步 terminate 要等文件系统卸载（APFS 有脏数据时实测 3.3 s）。先停 MMIO 并复位 PCIe
            // 控制器，丢弃堵在已断隧道上的事务，再等存储层；否则这几秒里控制器一直占着共用总线
            const uint64_t t0 = monotonicNs();
            const bool quiet = nvmeBlock->quiesceMmio();
            if (quiet && pcieTunnel.isActive()) pcieTunnel.teardown(bus);
            const uint64_t t1 = monotonicNs();
            nvmeBlock->terminate(kIOServiceSynchronous);
            nvmeBlock->release();
            nvmeBlock = nullptr;
            IOLog("[x1e-usb4-hp] p%u storage detached: quiet=%d pcie-reset=%llums terminate=%llums\n", targetPort, quiet ? 1 : 0,
                  (unsigned long long)((t1 - t0) / 1000000ULL), (unsigned long long)((monotonicNs() - t1) / 1000000ULL));
        }
        if (pcieTunnel.isActive()) {
            pcieTunnel.teardown(bus);
        }
        if (pcieTunnelActive && ctl && ctl->isStarted()) {
            uint8_t hostPciePort = 0u;
            for (uint8_t p = 1u; p <= tree.root.maxAdapter && p < 64u; ++p) {
                if (tree.root.adapters[p].type == kAdpTypePcieDown) { hostPciePort = p; break; }
            }
            if (ringLock) IOLockLock(ringLock);
            disablePcieTunnelPaths(*ctl, hostPciePort, hostPcieCapOff, 2u, devRouter, devicePresent, 100000u);
            if (ringLock) IOLockUnlock(ringLock);
        }
        pcieTunnelActive = false;
        if (devPanelPublished) unpublishDownstreamPanel();
        devRouterValid = false;
        devRouter = {};
        devLinkSpeedGbps = 0u;
        snprintf(devSummary, sizeof(devSummary), "-");
    }

    void unpublishPanel(bool devicePresent = true)
    {
        detachDownstreamDevice(devicePresent);
        unpublishPeerXDomainPanel();
        for (unsigned i = 0; i < 64u; ++i) {
            if (tbPorts[i]) {
                tbPorts[i]->terminate();
                tbPorts[i]->release();
                tbPorts[i] = nullptr;
            }
        }
        if (tbSwitch) { tbSwitch->terminate(); tbSwitch->release(); tbSwitch = nullptr; }
        if (tbLocal)  { tbLocal->terminate();  tbLocal->release();  tbLocal = nullptr; }
        if (tbCtrl) {
            __atomic_store_n(&tbCtrl->fR1Ctx, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
            tbCtrl->terminate();
            tbCtrl->release();
            tbCtrl = nullptr;
        }
    }

    static void applyPanelPm(IOService *svc, bool powered)
    {
        if (!svc) return;
        if (OSDictionary *pm = OSDictionary::withCapacity(4)) {
            auto addPm = [pm](const char *k, uint64_t v) {
                if (OSNumber *n = OSNumber::withNumber(v, 32)) {
                    pm->setObject(k, n);
                    n->release();
                }
            };
            if (powered) {
                addPm("CurrentPowerState", 2ULL);
                addPm("CapabilityFlags", 2ULL);
            } else {
                addPm("CurrentPowerState", 0ULL);
                addPm("CapabilityFlags", 0ULL);
                addPm("DesiredPowerState", 2ULL);
            }
            addPm("MaxPowerState", 2ULL);
            addPm("DriverPowerState", 2ULL);
            svc->setProperty("IOPowerManagement", pm);
            pm->release();
        }
    }

    void setPanelPowerState(bool powered)
    {
        applyPanelPm(tbCtrl, powered);
        applyPanelPm(tbSwitch, powered);
    }

    void publishIdlePanel(IOService *parent, uint32_t serial)
    {
        if (!parent || !serial || targetPort > 2u || treeValid) return;
        const uint64_t uid = (0x05C6ULL << 48) | (uint64_t(serial) << 4) | uint64_t(targetPort & 0xFu);
        IdleTree idle{};
        idle.root.uid = uid;
        idle.root.vendor = 0x05C6u;
        idle.root.device = 0x0938u;
        idle.root.revision = 1u;
        idle.root.usb4Version = 0x20u;
        idle.root.upstream = 1u;
        idle.root.maxAdapter = 7u;
        idle.root.adapters[1] = { 2u, 2u, 2u, 0u, false };          // Host Interface
        idle.root.adapters[2] = { 1u, 15u, 15u, 0x13u, false };     // Lane 0
        idle.root.adapters[3] = { 1u, 15u, 15u, 0x13u, false };     // Lane 1
        idle.root.adapters[4] = { 0x100101u, 0u, 0u, 0u, false };   // PCIe
        idle.root.adapters[5] = { 0x200101u, 0u, 0u, 0u, false };   // USB3
        idle.root.adapters[6] = { 0x0E0101u, 0u, 0u, 0u, false };   // DP0
        idle.root.adapters[7] = { 0x0E0101u, 0u, 0u, 0u, false };   // DP1
        idle.lanes[2] = { 0x003C0117u, 0x5C14001Cu, 0x13u };        // 40G/x2 cap, state=7 (Disabled)
        idle.lanes[3] = { 0x003C0100u, 0x5C14001Cu, 0x13u };
        tree = idle;
        xdom.init(uid, 0x05C6u, 0x0938u);
        deriveLocalMacFromUid(uid, localMac);
        publishPanelInternal(parent, false);
        IOLog("[x1e-usb4-panel] p%u published idle TB tree UID=%#llx socket=%u (zero HW touch)\n",
              targetPort, static_cast<unsigned long long>(uid), targetPort + 1u);
    }

    void publishPanelInternal(IOService *parent, bool powered)
    {
        if (!parent || !tree.root.uid) return;
        unpublishPanel();

        auto putNum = [](IOService *svc, const char *k, uint64_t v, unsigned bits) -> bool {
            return svc->setProperty(k, v, bits);
        };

        tbCtrl = new IOThunderboltController;
        if (!tbCtrl || !tbCtrl->init() || !tbCtrl->attach(parent)) {
            if (tbCtrl) { tbCtrl->release(); tbCtrl = nullptr; }
            return;
        }
        char ctrlLoc[8];
        snprintf(ctrlLoc, sizeof(ctrlLoc), "%u", targetPort);
        tbCtrl->setName("IOThunderboltControllerUSB4");
        tbCtrl->setLocation(ctrlLoc);
        tbCtrl->fConfigReadFn = userClientConfigRead;
        tbCtrl->fFindCapFn = userClientFindCap;
        __atomic_store_n(&tbCtrl->fR1Ctx, static_cast<void *>(this), __ATOMIC_RELEASE);
        tbCtrl->setProperty("Generation", 1ULL, 32);
        tbCtrl->setProperty("User Client Version", 6ULL, 32);
        tbCtrl->setProperty("IOUserClientClass", "IOThunderboltFamilyUserClient");
        if (OSDictionary *plugDict = OSDictionary::withCapacity(1)) {
            if (OSString *plugPath = OSString::withCString("IOThunderboltFamily.kext/Contents/PlugIns/IOThunderboltLib.plugin")) {
                plugDict->setObject("3A0F596B-5D02-41D3-99D4-E27D4F218A54", plugPath);
                tbCtrl->setProperty("IOCFPlugInTypes", plugDict);
                plugPath->release();
            }
            plugDict->release();
        }
        tbCtrl->setProperty("Using Bus Power", kOSBooleanFalse);
        tbCtrl->setProperty("TMU Mode", 0ULL, 32);
        tbCtrl->setProperty("Vendor Name", "Qualcomm");
        tbCtrl->setProperty("Device Name", "Yoga Slim 7x USB4 Host Router");
        applyPanelPm(tbCtrl, powered);
        tbCtrl->registerService();

        char domainUuidStr[40];
        formatPanelDomain(domainUuidStr);

        tbLocal = new IOThunderboltLocalNode;
        if (tbLocal && tbLocal->init() && tbLocal->attach(tbCtrl)) {
            tbLocal->setProperty("Domain UUID", domainUuidStr);
            tbLocal->registerService();
        }

        // 按 MacBook Pro 实测的 IORegistry 层级：
        // IOThunderboltController -> IOThunderboltPort(Host Interface, upstream) -> IOThunderboltSwitchUSB4 -> 子 IOThunderboltPort
        const unsigned up = tree.root.upstream;
        IOService *switchParent = tbCtrl;
        if (up >= 1u && up <= tree.root.maxAdapter && up < 64u && tree.root.adapters[up].type == 2u) {
            auto *hiPort = new IOThunderboltPort;
            if (hiPort && hiPort->init() && hiPort->attach(tbCtrl)) {
                char loc[8];
                snprintf(loc, sizeof(loc), "%u", up);
                hiPort->setLocation(loc);
                fillRootProperties(tree, up, [&](const char *k, uint64_t v, unsigned bits) {
                    return putNum(hiPort, k, v, bits);
                });
                hiPort->setProperty("Description", "Thunderbolt Native Host Interface Adapter");
                hiPort->setProperty("Thunderbolt Version", 32ULL, 32);
                hiPort->setProperty("Vendor ID", uint64_t(tree.root.vendor), 32);
                hiPort->setProperty("Device ID", uint64_t(tree.root.device), 32);
                hiPort->setProperty("Revision ID", uint64_t(tree.root.revision), 32);
                hiPort->registerService();
                tbPorts[up] = hiPort;
                switchParent = hiPort;
            } else if (hiPort) {
                hiPort->release();
            }
        }

        tbSwitch = new IOThunderboltSwitchUSB4;
        if (!tbSwitch || !tbSwitch->init() || !tbSwitch->attach(switchParent)) {
            if (tbSwitch) { tbSwitch->release(); tbSwitch = nullptr; }
            return;
        }
        fillRootProperties(tree, 0u, [&](const char *k, uint64_t v, unsigned bits) {
            return putNum(tbSwitch, k, v, bits);
        });
        const uint64_t routerRid = tree.root.uid & 0xFULL;
        tbSwitch->setProperty("Router ID", routerRid, 32);
        tbSwitch->setProperty("Thunderbolt Version", 32ULL, 32);
        tbSwitch->setProperty("Device Vendor Name", "Qualcomm");
        tbSwitch->setProperty("Device Model Name", "X1E80100 USB4 Host Router");
        tbSwitch->setProperty("Device Vendor ID", uint64_t(tree.root.vendor), 32);
        tbSwitch->setProperty("Device Model ID", uint64_t(tree.root.device), 32);
        tbSwitch->setProperty("Device Model Revision", uint64_t(tree.root.revision), 32);
        tbSwitch->setProperty("Firmware Version", "X1E80100-USB4-uC");
        tbSwitch->setProperty("Domain UUID", domainUuidStr);
        tbSwitch->setProperty("Min Required TMU Mode", 0ULL, 32);
        applyPanelPm(tbSwitch, powered);
        tbSwitch->registerService();

        char socketIdStr[8];
        snprintf(socketIdStr, sizeof(socketIdStr), "%u", targetPort + 1u);
        for (unsigned p = 1u; p <= tree.root.maxAdapter && p < 64u; ++p) {
            if (p == up || !tree.root.adapters[p].type) continue;
            auto *portObj = new IOThunderboltPort;
            if (!portObj || !portObj->init() || !portObj->attach(tbSwitch)) {
                if (portObj) portObj->release();
                continue;
            }
            char loc[8];
            snprintf(loc, sizeof(loc), "%u", p);
            portObj->setLocation(loc);
            fillRootProperties(tree, p, [&](const char *k, uint64_t v, unsigned bits) {
                return putNum(portObj, k, v, bits);
            });
            if (tree.root.adapters[p].type == 1u) {
                const uint32_t ls = tree.lanes[p].cs0 ? LaneStatus(tree.lanes[p].cs1).state : 7u;
                portObj->setProperty("Socket ID", socketIdStr);
                portObj->setProperty("Supported Link Modes", 0ULL, 32);
                portObj->setProperty("Link Bandwidth", uint64_t(p == 2u ? 400u : 0u), 32);
                portObj->setProperty("CLx State", 0ULL, 32);
                if (p == 2u || p == 3u) {
                    portObj->setProperty("Lane", uint64_t(p == 2u ? 1u : 2u), 32);
                    portObj->setProperty("Dual-Link Port", uint64_t(p == 2u ? 3u : 2u), 32);
                    portObj->setProperty("Dual-Link Port RID", routerRid, 32);
                }
                portObj->setProperty("Vendor ID", uint64_t(tree.root.vendor), 32);
                portObj->setProperty("Device ID", uint64_t(tree.root.device), 32);
                portObj->setProperty("Revision ID", uint64_t(tree.root.revision), 32);
                portObj->setProperty("Thunderbolt Version", 32ULL, 32);
                portObj->setProperty("Link State", uint64_t(ls), 32);
                portObj->setProperty("Description", "Thunderbolt Port");
            }
            portObj->registerService();
            tbPorts[p] = portObj;
        }
        IOLog("[x1e-usb4-r1] p%u published IOThunderboltController/Port@%u/Switch/Ports (vendor=%#x dev=%#x maxAdp=%u socket=%s pwr=%d)\n",
              targetPort, up, tree.root.vendor, tree.root.device, tree.root.maxAdapter, socketIdStr, powered ? 1 : 0);
    }

    void publishPanel(IOService *parent, bool powered = false)
    {
        if (!parent || !treeValid) return;
        // 若待机态雷电树已存在，原地平滑刷新属性与电源状态，避免系统信息闪断或销毁 UserClient
        if (tbCtrl && tbSwitch && tbPorts[2] && tbPorts[3]) {
            char domainUuidStr[40];
            formatPanelDomain(domainUuidStr);
            const uint64_t routerRid = tree.root.uid & 0xFULL;
            fillRootProperties(tree, 0u, [&](const char *k, uint64_t v, unsigned bits) {
                return tbSwitch->setProperty(k, v, bits);
            });
            tbSwitch->setProperty("Router ID", routerRid, 32);
            tbSwitch->setProperty("Domain UUID", domainUuidStr);
            if (tbLocal) tbLocal->setProperty("Domain UUID", domainUuidStr);
            char socketIdStr[8];
            snprintf(socketIdStr, sizeof(socketIdStr), "%u", targetPort + 1u);
            for (unsigned p = 2u; p <= 3u; ++p) {
                if (!tbPorts[p]) continue;
                fillRootProperties(tree, p, [&](const char *k, uint64_t v, unsigned bits) {
                    return tbPorts[p]->setProperty(k, v, bits);
                });
                tbPorts[p]->setProperty("Socket ID", socketIdStr);
                tbPorts[p]->setProperty("Dual-Link Port RID", routerRid, 32);
                const uint32_t ls = tree.lanes[p].cs0 ? LaneStatus(tree.lanes[p].cs1).state : 7u;
                tbPorts[p]->setProperty("Link State", uint64_t(ls), 32);
            }
            setPanelPowerState(powered);
            IOLog("[x1e-usb4-r1] p%u upgraded idle TB tree in-place (RID=%llu socket=%s pwr=%d)\n",
                  targetPort, static_cast<unsigned long long>(routerRid), socketIdStr, powered ? 1 : 0);
            return;
        }
        publishPanelInternal(parent, powered);
    }

    int32_t startAndEnumerate(IOService *parent)
    {
        const PortRuntimeCfg *cfg = portRuntimeCfg(targetPort);
        if (!cfg) { boot.step = "bad-port"; boot.err = -4; return -4; }
        bus.targetPort = targetPort;
        // 先确认显示驱动没有占用该口，再碰任何硬件
        if (!claimPort(true)) { boot.step = "port-busy"; boot.err = kPortBusyError; return kPortBusyError; }
        if (!bus.mapAll()) { boot.step = "map-failed"; boot.err = -100; return -100; }

        size_t fwLen = 0;
        uint8_t *fw = copyVerifiedFirmware(fwLen);
        if (!fw) { boot.step = "fw-missing"; boot.err = -103; return -103; }
        const uint32_t serial = readSocSerial();
        auto hashFn = [](const uint8_t *bytes, size_t sz, uint8_t *out) {
            SHA256_CTX ctx;
            SHA256_Init(&ctx);
            SHA256_Update(&ctx, bytes, sz);
            SHA256_Final(out, &ctx);
        };
        uint32_t initPanW = 0u, initPanE = 0u;
        const bool initPanOk = queryPanPort(targetPort, initPanW, initPanE);
        const bool initTbt3 = initPanOk && panIsTbt3(initPanW);
        const bool initRev = initPanOk && (x1e_typec_dp::unpackPort(initPanW).mux != 0u) &&
                             (x1e_typec_dp::unpackPort(initPanW).orientation != 0u);

        // 全局串行化 APPS SMMU slot/CB 分配与共享时钟/路由/RPMh 冷启初始化
        if (hwInitLock) IOLockLock(hwInitLock);
        const bool smmuOk = bus.setupSmmuForSid(cfg->smmuSid);
        if (!smmuOk) {
            if (hwInitLock) IOLockUnlock(hwInitLock);
            IOFree(fw, fwLen);
            boot.step = "smmu-failed"; boot.err = -101; return -101;
        }
        if (!bus.allocDmaPool()) {
            if (hwInitLock) IOLockUnlock(hwInitLock);
            IOFree(fw, fwLen);
            boot.step = "dma-alloc-failed"; boot.err = -102; return -102;
        }
        const int32_t rc = r1ColdStartPort(bus, targetPort, fw, fwLen, hashFn, serial, initRev, boot, desiredRxEq, initTbt3);
        if (hwInitLock) IOLockUnlock(hwInitLock);
        IOFree(fw, fwLen);
        IOLog("[x1e-usb4-r1] coldStart rc=%d step=%s rev=%d tbt3=%d rxEq=%#x rpmh=%#x gdscr=%#x cfg=%#x caps=%#x phyMode=%#x clamp=%#x pcs=%#x phyAux=%#x phyComAux=%#x serdesCmn=%#x cReady=%#x comAfter=%#x pipe=%#x/%#x/%#x/%#x bcr=%#x/%#x mcuSt=%#x mcuCtl=%#x shared=%#x preset=%#x/%#x\n",
              rc, boot.step, boot.phyReverse ? 1 : 0, boot.phyTbt3 ? 1 : 0, unsigned(boot.rxEqUsed), boot.rpmhVoteMask, boot.gdscr, boot.cfgGdscr, boot.hostCaps, boot.phyMode, boot.phyClamp,
              boot.phyPcsStatus, boot.phyAuxCbcr, boot.phyComAuxCbcr, boot.phySerdesCmn,
              boot.phySerdesCReady, boot.phyComModeAfter,
              boot.phyPipeDiag[0], boot.phyPipeDiag[1], boot.phyPipeDiag[2], boot.phyPipeDiag[3],
              boot.phyBcrDiag[0], boot.phyBcrDiag[1],
              boot.mcuStatus, boot.mcuCtrl, boot.sharedOff, boot.presetCmd, boot.presetMbox);
        if (rc != 0) {
            bus.pollSmmuFaults();
            return rc;
        }

        if (!ctl) ctl = new NhiControlChannel<R1KernelBus>(bus);
        const int32_t nhiRc = ctl->start();
        if (nhiRc != 0) {
            boot.step = "nhi-start";
            boot.err = -110 + nhiRc;
            IOLog("[x1e-usb4-r1] NHI start failed rc=%d\n", nhiRc);
            return boot.err;
        }

        // 先试读一次 Router CS0..CS8 原始数据并打印（便于排错）
        ConfigRead req{ 0, 0, 9, 0, 0, Space::Router };
        bzero(lastCs, sizeof(lastCs));
        const bool ok = ctl->readConfig(req, lastCs, 500000u);
        if (ok) {
            lastReadOk++;
            IOLog("[x1e-usb4-r1] Router CS0..8: %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                  lastCs[0], lastCs[1], lastCs[2], lastCs[3], lastCs[4],
                  lastCs[5], lastCs[6], lastCs[7], lastCs[8]);
        } else {
            lastReadFail++;
            bus.pollSmmuFaults();
            IOLog("[x1e-usb4-r1] Router CS0..8 read FAILED (tx=%u rx=%u to=%u err=%u irq=%#x fsr=%#x gfsr=%#x)\n",
                  ctl->stats().txCount, ctl->stats().rxCount, ctl->stats().timeouts,
                  ctl->stats().errors, ctl->stats().irqPendingLast, bus.smmuFsr, bus.smmuGfsr);
            boot.step = "nhi-read-cs";
            boot.err = -120;
            return -120;
        }

        auto reader = [&](const ConfigRead &r, uint32_t *out) {
            return ctl->readConfig(r, out, 500000u);
        };
        treeValid = captureIdleTree(reader, tree);
        if (!treeValid) {
            // 退一步尝试单次 discoverRoot，并补读 Lane 能力
            RootInfo root{};
            if (discoverRoot(reader, root)) {
                tree = {};
                tree.root = root;
                for (uint8_t p = 1u; p <= root.maxAdapter && p < 64u; ++p) {
                    if (root.adapters[p].type == 1u)
                        (void)readIdleLane(reader, p, root.adapters[p].firstCapability, tree.lanes[p], false);
                }
                treeValid = true;
                IOLog("[x1e-usb4-r1] discoverRoot OK (vendor=%#x dev=%#x maxAdp=%u upstream=%u rev=%u ver=%#x)\n",
                      root.vendor, root.device, root.maxAdapter, root.upstream, root.revision, root.usb4Version);
            }
        }
        bus.pollSmmuFaults();
        if (treeValid) {
            xdom.init(tree.root.uid, tree.root.vendor, tree.root.device);
            publishPanel(parent, false);
            boot.step = "enumerated";
            boot.err = 0;
            return 0;
        }
        boot.step = "enum-failed";
        boot.err = -121;
        return -121;
    }

    int32_t stressTest(uint32_t count = 10000u)
    {
        if (!ctl || !ctl->isStarted()) return -1;
        uint64_t t0 = 0, t1 = 0;
        clock_get_uptime(&t0);
        uint32_t okCount = 0, failCount = 0;
        uint32_t buf[9] = {};
        const ConfigRead req{ 0, 0, 9, 0, 0, Space::Router };
        for (uint32_t i = 0; i < count; ++i) {
            if (ctl->readConfig(req, buf, 100000u)) okCount++;
            else failCount++;
        }
        clock_get_uptime(&t1);
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(t1 - t0, &ns);
        stressReads = okCount;
        stressErrors = failCount;
        stressMs = uint32_t(ns / 1000000ULL);
        bus.pollSmmuFaults();
        IOLog("[x1e-usb4-r1] stress %u/%u ok fail=%u time=%ums fsr=%#x gfsr=%#x\n",
              okCount, count, failCount, stressMs, bus.smmuFsr, bus.smmuGfsr);
        return failCount == 0 ? 0 : -122;
    }

    static constexpr int32_t kPortBusyError = -130;

    // 口的归属由显示驱动统一登记。持有期间 DP 不会选中它；DP 正在使用时申请失败，稍后重试。
    bool claimPort(bool take)
    {
        if (portClaimed == take) return true;
        OSDictionary *match = IOService::serviceMatching("AppleParavirtDisplay");
        IOService *disp = match ? IOService::copyMatchingService(match) : nullptr;
        if (match) match->release();
        if (!disp) return false;
        bool usedForDp = false;
        const IOReturn kr = disp->callPlatformFunction(
            "X1EUsb4PortClaimV1", false,
            reinterpret_cast<void *>(uintptr_t(targetPort)),
            reinterpret_cast<void *>(uintptr_t(take ? 1u : 0u)), take ? &usedForDp : nullptr, nullptr);
        disp->release();
        if (kr != kIOReturnSuccess) return false;
        portClaimed = take;
        if (usedForDp && targetPort == 1u) dpRetimerPending = true;
        return true;
    }

    bool dockTraffic() const
    {
        return __atomic_load_n(&linkActive, __ATOMIC_ACQUIRE) || __atomic_load_n(&downstreamActive, __ATOMIC_ACQUIRE) ||
               devRouterValid || pcieTunnelActive || pcieTunnel.isActive() || nvmeBlock ||
               peerValid || pathsEnabled || tbipE2eActive || tbipPathsPending;
    }

    void switchRetimerToUsb4(uint8_t ori, bool activeRetimer)
    {
        ps8830Rc = ps8830SwitchToUsb4(bus, ori, activeRetimer, panIsTbt3(panWord), psBefore, psTarget, psAfter);
    }

    // The PHY takes its Thunderbolt 3 or USB4 values when it is powered up, so a port in standby has to start again for the other kind.
    // The monitor runs on a thread that shutdown() waits for, so only the auto worker may do that.
    bool needsOtherPhyMode(uint32_t word) const
    {
        const auto port = x1e_typec_dp::unpackPort(word);
        return treeValid && port.valid && port.mux == 4u && panIsTbt3(word) != boot.phyTbt3 && !dockTraffic();
    }

    bool retimerIdle()
    {
        return !isSystemSleeping() && portClaimed && treeValid && ctl && ctl->isStarted() &&
               !__atomic_load_n(&linkActive, __ATOMIC_ACQUIRE) && !__atomic_load_n(&downstreamActive, __ATOMIC_ACQUIRE) &&
               !devRouterValid && !pcieTunnelActive && !nvmeBlock && !peerValid && !pathsEnabled &&
               !xdom.rxUuidReq && !xdom.rxUuidResp && !xdom.peerUuidValid;
    }

    bool canResetStalledRetimer()
    {
        if (!retimerIdle() || !hotplugMonitorEnabled || !__atomic_load_n(&keepaliveRun, __ATOMIC_ACQUIRE)) return false;
        // Limit the experiment to the failed initial negotiation seen on Port 1 (lane 0 CS1 = 0x5c18001c).
        if (strcmp(boot.step, "connect-wait") != 0 || LaneStatus(lane0Cs[1]).state != 7u) return false;
        uint32_t word = 0, ext = 0;
        if (!queryPanPort(targetPort, word, ext)) return false;
        const auto current = x1e_typec_dp::unpackPort(word);
        return current.valid && current.mux == 4u;
    }

    bool sameUsb4Cable()
    {
        if (isSystemSleeping() || !routerOnline()) return false;
        if (!panWord) return true; // Manual connect without a PAN sample.
        uint32_t word = 0, ext = 0;
        return queryPanPort(targetPort, word, ext) && word == panWord && ext == panExt;
    }

    // Both negotiation loops retry Gen3 once. Only pulse on a fresh CLd sample
    // after DP, under portLock, when that retry has already disconnected the MCU.
    bool prepareLinkRetry(bool retryGen3, bool confirmedCld, uint8_t ori, bool activeRetimer)
    {
        // Check before disconnect as well as before the pulse. A peer can respond
        // after the last lane sample, including during a cross-domain handshake.
        if (dpRetimerPending && !retimerIdle()) return false;
        if (!sameUsb4Cable() || r1McuDisconnect(bus, boot) != 0 || !sameUsb4Cable()) return false;
        if (retryGen3) {
            if (ps8830Rc == 0 && retimerIdle() &&
                takeDpRetimerReset(dpRetimerPending, targetPort, panWord, confirmedCld)) {
                RetimerPinSample pin{};
                const int result = retimerPin(bus, targetPort, boot, RetimerPinOp::ResetDisconnected, pin,
                                              [this] { return retimerIdle() && sameUsb4Cable(); });
                IOLog("[x1e-usb4-r2] p%u DP to USB4 reset rc=%d l0=%#x cfg=%#x before=%#x low=%#x released=%#x\n",
                      targetPort, result, lane0Cs[1], pin.cfg, pin.before, pin.low, pin.released);
                if (result != kLabOk) return false;
                ++dpRetimerResets;
                if (!sameUsb4Cable()) return false;
            }
            ps8830Rc = ps8830SwitchToUsb4(bus, ori, activeRetimer, panIsTbt3(panWord), psBefore, psTarget, psAfter, true);
            if (ps8830Rc != 0) return false;
        }
        IOSleep(300u);
        return sameUsb4Cable();
    }

    bool queryPanPort(uint32_t portIdx, uint32_t &outWord, uint32_t &outExt)
    {
        outWord = 0u;
        outExt = 0u;
        OSDictionary *match = IOService::serviceMatching("AppleParavirtDisplay");
        if (!match) return false;
        IOService *disp = IOService::copyMatchingService(match);
        match->release();
        if (!disp) return false;
        const IOReturn kr = disp->callPlatformFunction(
            "X1EUsb4PanPortV1", false,
            reinterpret_cast<void *>(uintptr_t(portIdx)),
            &outWord, &outExt, nullptr);
        disp->release();
        return kr == kIOReturnSuccess;
    }

    void updateLanePanelProps()
    {
        for (unsigned p = 2u; p <= 3u; ++p) {
            if (!tbPorts[p]) continue;
            const uint32_t *cs = (p == 2u) ? lane0Cs : lane1Cs;
            if (!cs[0]) continue;
            const LaneStatus ls(cs[1]);
            tbPorts[p]->setProperty("Link State", uint64_t(ls.state), 32);
            tbPorts[p]->setProperty("Current Link Speed", uint64_t(ls.speed), 32);
            tbPorts[p]->setProperty("Current Link Width", uint64_t(ls.width), 32);
            tbPorts[p]->setProperty("Target Link Speed", uint64_t(cs[1] & 15u), 32);
            tbPorts[p]->setProperty("Target Link Width", uint64_t((cs[1] >> 4) & 3u), 32);
            tbPorts[p]->setProperty("Supported Link Speed", 12ULL, 32);
            tbPorts[p]->setProperty("Supported Link Width", 2ULL, 32);
            tbPorts[p]->setProperty("Link Bandwidth",
                                    p == 2u ? uint64_t(lastBondSpeedGbps > 0u ? lastBondSpeedGbps * 10u : 400u) : 0ULL,
                                    32);
        }
    }

    void sampleMcuDiag()
    {
        if (!bus.rtr.va || !routerReachable(bus, targetPort)) return;
        // 绝不读取只写寄存器 kRouterMcuIrqAck (0x22018)
        mcuIrqReg[0] = 0u;
        mcuIrqReg[1] = bus.rtrRd(kRouterMcuIrqEnable);
        if (boot.mcuRunning && (boot.sharedOff & 3u) == 0u && boot.sharedOff <= 0xEFF0u) {
            for (unsigned i = 0; i < 4u; ++i)
                mcuSharedHdr[i] = bus.rtrRd(kRouterMcuRamBase + boot.sharedOff + i * 4u);
        }
    }

    uint8_t resolveLaneCapOff(uint8_t port)
    {
        if (port >= 64u) return 0x13u;
        if (tree.lanes[port].capOff >= 9u) return tree.lanes[port].capOff;
        auto reader = [&](const ConfigRead &r, uint32_t *out) {
            return ctl->readConfig(r, out, 100000u);
        };
        LaneInfo found{};
        if (readIdleLane(reader, port, tree.root.adapters[port].firstCapability, found, false) && found.capOff >= 9u) {
            tree.lanes[port].capOff = found.capOff;
            return found.capOff;
        }
        return 0x13u;
    }

    uint8_t resolveUsb4PortCapOff(uint8_t port)
    {
        if (port >= 64u || !ctl || !ctl->isStarted()) return 0u;
        if (port == 2u && usb4PortCapOff != 0u) return usb4PortCapOff;
        uint8_t cur = tree.root.adapters[port].firstCapability;
        for (unsigned hop = 0u; hop < 16u && cur >= 9u; ++hop) {
            uint32_t hdr = 0u;
            if (!ctl->readConfig(ConfigRead{0ULL, cur, 1u, port, 0u, Space::Adapter}, &hdr, 100000u))
                break;
            const uint8_t capId = uint8_t((hdr >> 8) & 0xFFu);
            if (capId == 6u) {
                if (port == 2u) usb4PortCapOff = cur;
                return cur;
            }
            const uint8_t next = uint8_t(hdr & 0xFFu);
            if (next == 0u || next == cur) break;
            cur = next;
        }
        return 0u;
    }

    void readPortCs18_19()
    {
        const uint8_t off = resolveUsb4PortCapOff(2u);
        if (off == 0u) return;
        uint32_t tmp[2] = {};
        if (ctl->readConfig(ConfigRead{0ULL, uint16_t(off + 18u), 2u, 2u, 0u, Space::Adapter}, tmp, 100000u)) {
            portCs18 = tmp[0];
            portCs19 = tmp[1];
            IOLog("[x1e-usb4-r2] USB4 PORT_CS cap=%#x cs18=%#x(BE=%u RE2=%u RE3=%u RD=%u) cs19=%#x(RS2=%u RS3=%u PC=%u PID=%u)\n",
                  unsigned(off), portCs18,
                  (portCs18 >> 8) & 1u, (portCs18 >> 11) & 1u, (portCs18 >> 12) & 1u, (portCs18 >> 13) & 1u,
                  portCs19,
                  (portCs19 >> 1) & 1u, (portCs19 >> 2) & 1u, (portCs19 >> 3) & 1u, (portCs19 >> 4) & 1u);
        }
    }

    void flushPanelAndNetUnlocked(bool panelRefresh, uint32_t speedGbps, bool doPeerPub, bool doPeerUnpub, bool linkReady)
    {
        if (doPeerUnpub) unpublishPeerXDomainPanel();
        if (panelRefresh) {
            updateLanePanelProps();
            if (usb4Net) usb4Net->setLinkSpeedGbps(speedGbps);
        }
        if (doPeerPub) {
            publishPeerXDomainPanel();
            setPanelPowerState(true);
        }
        if (linkReady) ensureNetIfAndLink(true);
    }

    template <class StopPred>
    void pumpEventsSliced(uint32_t maxDurationMs, StopPred shouldStop)
    {
        ensureLock();
        const uint64_t startNs = monotonicNs();
        const uint64_t endNs = startNs + uint64_t(maxDurationMs) * 1000000ULL;
        unsigned sliceIdx = 0u;
        while (true) {
            bool panelRefresh = false;
            bool doPeerPub = false;
            bool doPeerUnpub = false;
            bool linkReady = false;
            uint32_t speedGbps = lastBondSpeedGbps;
            if (ringLock) IOLockLock(ringLock);
            (void)pumpEventsLocked(20u);
            if (needPanelRefresh) {
                panelRefresh = true;
                speedGbps = lastBondSpeedGbps;
                needPanelRefresh = false;
            }
            if (peerPanelDirty) {
                doPeerPub = true;
                peerPanelDirty = false;
            }
            if (needPeerUnpublish) {
                doPeerUnpub = true;
                needPeerUnpublish = false;
            }
            linkReady = pathsEnabled && tbip.peerLoggedIn && tbip.localLoggedIn;
            if (ringLock) IOLockUnlock(ringLock);

            flushPanelAndNetUnlocked(panelRefresh, speedGbps, doPeerPub, doPeerUnpub, linkReady);
            sliceIdx++;
            if (shouldStop(sliceIdx)) break;
            if (hotplugMonitorEnabled && isSystemSleeping()) break;
            if (monotonicNs() >= endNs) break;
        }
    }

    void pumpEvents(uint32_t durationMs)
    {
        pumpEventsSliced(durationMs, [](unsigned) { return false; });
    }

    void pumpEventsWaitCl0(uint32_t maxMs)
    {
        const uint8_t off0 = resolveLaneCapOff(2u);
        pumpEventsSliced(maxMs, [&](unsigned sliceIdx) {
            if (xdom.rxUuidReq > 0u) return true;
            if ((sliceIdx % 5u) == 0u) {
                if (ringLock) IOLockLock(ringLock);
                if (ctl && ctl->isStarted())
                    (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
                if (ringLock) IOLockUnlock(ringLock);
                if (LaneStatus(lane0Cs[1]).state == 2u) return true;
                uint32_t pW = 0u, pE = 0u;
                if (queryPanPort(targetPort, pW, pE) && x1e_typec_dp::unpackPort(pW).mux != 4u)
                    return true;
            }
            return false;
        });
    }

    void pumpEventsUntilReady(uint32_t maxMs)
    {
        uint64_t readySinceNs = 0ULL;
        pumpEventsSliced(maxMs, [&](unsigned sliceIdx) {
            const bool allReady = xdomPanelPublished && (bondWriteOk >= 2u) &&
                                  pathsEnabled && tbip.peerLoggedIn && tbip.localLoggedIn;
            if (allReady) {
                const uint64_t now = monotonicNs();
                if (readySinceNs == 0ULL) readySinceNs = now;
                else if (now >= readySinceNs + 200000000ULL) return true;
            }
            if ((sliceIdx % 20u) == 0u) {
                uint32_t pW = 0u, pE = 0u;
                if (queryPanPort(targetPort, pW, pE) && x1e_typec_dp::unpackPort(pW).mux != 4u)
                    return true;
            }
            return false;
        });
    }

    // 建立 XDomain DMA Path 并启动 Ring 1（调用方持 ringLock）。
    // E2E 是否启用取决于对端属性里的 prtcstns：对端（macOS）读到本端宣告 E2E 后会让其 TX Ring 等本端回授 credit，
    // 所以本端必须在读完对端属性后再决定 E2E；Login 先到时由 pumpEventsLocked 暂缓（tbipPathsPending），最多等 5 s；
    // 实测 Mac 常不应答第一次 PropReadReq（它正忙着读本端属性），暂缓期间属性读取重试间隔缩到 500 ms。
    void setupTbIpPathsLocked()
    {
        tbipPathsPending = false;
        const uint8_t peerHop = uint8_t(tbip.peerTxHopId);
        (void)ctl->readConfig(ConfigRead{0ULL, 4u, 1u, 1u, 0u, Space::Adapter}, &adp1Cs4, 100000u);
        (void)ctl->readConfig(ConfigRead{0ULL, 4u, 1u, 2u, 0u, Space::Adapter}, &adp2Cs4, 100000u);
        (void)ctl->readConfig(ConfigRead{0ULL, 5u, 1u, 1u, 0u, Space::Adapter}, &adp1Cs5, 100000u);
        (void)ctl->readConfig(ConfigRead{0ULL, 5u, 1u, 2u, 0u, Space::Adapter}, &adp2Cs5, 100000u);
        txPathCredits = computeSafeDmaPathCredits(adp1Cs4, 2u, desiredTxCredits);
        rxPathCredits = computeSafeDmaPathCredits(adp2Cs4, 4u, desiredRxCredits);
        // 仅当双方都宣告 E2E 时启用（与 Linux tbnet "Only enable full E2E if the other end supports it" 同策略）
        const uint32_t peerPrtc = xdom.peerInfo.netProtoSettings;
        const bool wantE2e = tbipE2eAllowed && (xdom.localPrtcstns & kTbNetPrtcE2E) &&
                             (peerPrtc & kTbNetPrtcE2E);
        // 先启动 Ring 1 并装填 RX 描述符，再打开 DMA 路径（对齐 Linux ff7cd07f3064：
        // macOS 一见路径就发包，路径先于 Ring 打开会让首批帧落到未就绪的 Ring）
        int32_t r1Rc = -999;
        if (dataRing) r1Rc = dataRing->start(wantE2e, uint8_t(kTbIpLocalHostHopId));
        bool pOk = false;
        if (r1Rc == 0) {
            pOk = setupXDomainDataPaths(*ctl, 1u, 2u, uint8_t(kTbIpLocalHostHopId),
                                        uint8_t(kTbIpLocalHopId), peerHop,
                                        txPathCs0, rxPathCs0, &pathFailStep,
                                        txPathCredits, rxPathCredits);
            if (!pOk) dataRing->stop();
        } else {
            pathFailStep = "ring1";
        }
        pathsEnabled = pOk && (r1Rc == 0);
        tbipE2eActive = pathsEnabled && wantE2e;
        if (pathsEnabled) enableRing1RxIrq();
        const auto &nst = ctl->stats();
        IOLog("[x1e-usb4-r6] paths ok=%d step=%s hostHop=%u laneHop=%u peerHop=%u cs4=%#x/%#x cr=%u/%u cs5=%#x/%#x txCs0=%#x rxCs0=%#x ring1Rc=%d e2e=%d(peer=%#x local=%#x allow=%d) errPdf=%u:%08x/%08x\n",
              pOk ? 1 : 0, pathFailStep, unsigned(kTbIpLocalHostHopId), unsigned(kTbIpLocalHopId),
              unsigned(peerHop), adp1Cs4, adp2Cs4, unsigned(txPathCredits), unsigned(rxPathCredits),
              adp1Cs5, adp2Cs5, txPathCs0, rxPathCs0, r1Rc,
              tbipE2eActive ? 1 : 0, peerPrtc, xdom.localPrtcstns, tbipE2eAllowed ? 1 : 0,
              nst.lastErrPdf, nst.lastErrWords[2], nst.lastErrWords[3]);
    }

    void sendLocalTbIpLoginIfReadyLocked()
    {
        if (pathsEnabled && !localLoginSent && tbip.peerLoggedIn) {
            uint16_t lrLen = 0u;
            if (buildTbIpLoginRequest(2ULL, 1u, xdom.localUuid, tbip.peerUuid,
                                      tbip.localCmdSeq++, kTbIpLocalHopId, txScratch, lrLen) &&
                ctl->sendRawPacket(7u, txScratch, lrLen)) {
                localLoginSent = true;
                localLoginLastTxNs = monotonicNs();
                localLoginRetries = 0u;
                IOLog("[x1e-usb4-r6] p%u TBIP TX LoginReq len=%u hop=%u\n", targetPort, lrLen, unsigned(kTbIpLocalHopId));
            }
        }
    }

    unsigned pumpEventsLocked(uint32_t durationMs)
    {
        if (!ctl || !ctl->isStarted()) return 0u;
        unsigned totalActivity = 0u;
        const uint8_t off0 = resolveLaneCapOff(2u);
        const uint8_t off1 = resolveLaneCapOff(3u);
        const uint32_t sliceMs = 20u;
        const uint32_t iters = (durationMs == 0u) ? 1u : (durationMs + sliceMs - 1u) / sliceMs;
        for (uint32_t it = 0; it < iters; ++it) {
            const unsigned n = ctl->drainEvents(evBuf, 16u, (durationMs == 0u) ? 0u : sliceMs * 1000u);
            totalActivity += n;
            for (unsigned i = 0; i < n; ++i) {
                uint8_t outPdf = 0u;
                uint16_t outLen = 0u;
                uint8_t reqWidth = 0u;
                const uint8_t rxPdf = evBuf[i].pdf;
                const uint16_t rxLen = evBuf[i].len;
                const uint32_t rxP0   = (rxLen >= 16u) ? readBE(evBuf[i].data + 12u) : 0u;
                const uint32_t rxType = (rxLen >= 32u) ? readBE(evBuf[i].data + 28u) : 0u;
                const uint32_t rxW8   = (rxLen >= 36u) ? readBE(evBuf[i].data + 32u) : 0u;
                const uint32_t rxW9   = (rxLen >= 40u) ? readBE(evBuf[i].data + 36u) : 0u;

                // 优先处理 ThunderboltIP (USB4NET) PDF=7 控制帧
                if (rxPdf == 7u && rxLen >= 28u && rxP0 == kNetProtoUuid[0]) {
                    const uint32_t ipType = (rxLen >= 64u) ? readBE(evBuf[i].data + 60u) : 0xFFFFFFFFu;
                    const uint32_t ipCmd  = (rxLen >= 68u) ? readBE(evBuf[i].data + 64u) : 0u;
                    const uint32_t ipW17  = (rxLen >= 72u) ? readBE(evBuf[i].data + 68u) : 0u;
                    const uint32_t ipW18  = (rxLen >= 76u) ? readBE(evBuf[i].data + 72u) : 0u;
                    if (tbip.rxLogin < 8u || ipType != kTbIpLogin) {
                        IOLog("[x1e-usb4-r6] TBIP RX pdf=7 len=%u type=%u cmd=%#x w17=%#x w18=%#x\n",
                              rxLen, ipType, ipCmd, ipW17, ipW18);
                    }
                    bool needPaths = false;
                    const bool wasLocalIn = tbip.localLoggedIn;
                    const bool needIpTx = tbip.handlePacket(
                        rxPdf, evBuf[i].data, rxLen, xdom.localUuid, localMac,
                        outPdf, txScratch, outLen, needPaths);
                    if (!wasLocalIn && tbip.localLoggedIn) {
                        IOLog("[x1e-usb4-r6] TBIP LOCAL LOGGED IN\n");
                    }
                    if (needPaths && !pathsEnabled) {
                        if (tbipE2eAllowed && !xdom.peerPropsComplete) {
                            if (!tbipPathsPending) {
                                tbipPathsPending = true;
                                tbipPathsPendingSinceNs = monotonicNs();
                                IOLog("[x1e-usb4-r6] paths deferred: peer props %u/%u not complete yet (e2e allowed)\n",
                                      unsigned(xdom.peerPropsHave), unsigned(xdom.peerPropTotal));
                            }
                        } else {
                            setupTbIpPathsLocked();
                        }
                    }
                    if (needIpTx && outLen >= 12u && outLen <= sizeof(txScratch)) {
                        (void)ctl->sendRawPacket(outPdf, txScratch, outLen);
                        IOLog("[x1e-usb4-r6] TBIP TX pdf=%u len=%u type=%u\n",
                              outPdf, outLen, outLen >= 64u ? readBE(txScratch + 60u) : 0u);
                    }
                    sendLocalTbIpLoginIfReadyLocked();
                    continue;
                }

                const bool needTx = xdom.handlePacket(
                    rxPdf, evBuf[i].data, rxLen,
                    outPdf, txScratch, outLen, reqWidth);
                // 若收到非 Discovery 协议帧（例如 ThunderboltIP Login），完整记录关键字段
                if (rxPdf == 6u && rxLen >= 68u && rxP0 != xdom.activeProtoUuid[0]) {
                    IOLog("[x1e-usb4-r2] XDom SVC pdf=6 len=%u proto=%08x/%08x/%08x/%08x type=%08x rid=%08x rev=%08x hop=%08x\n",
                          rxLen, rxP0,
                          readBE(evBuf[i].data + 16u), readBE(evBuf[i].data + 20u), readBE(evBuf[i].data + 24u),
                          readBE(evBuf[i].data + 60u), readBE(evBuf[i].data + 64u),
                          rxLen >= 72u ? readBE(evBuf[i].data + 68u) : 0u,
                          rxLen >= 76u ? readBE(evBuf[i].data + 72u) : 0u);
                }
                // 阶段 1：收到对端 x2 请求（reqWidth >= 2）时，先在发送 type=18 应答前设置双 Lane Target Link Width = 3 (0x0030)，暂不置位 LB
                if (reqWidth >= 2u && bondWriteOk == 0u) {
                    uint32_t l0 = 0u, l1 = 0u;
                    const bool ok0 = ctl->readConfig(ConfigRead{0, uint16_t(off0 + 1u), 1, 2, 0, Space::Adapter}, &l0, 100000u);
                    const bool ok1 = ctl->readConfig(ConfigRead{0, uint16_t(off1 + 1u), 1, 3, 0, Space::Adapter}, &l1, 100000u);
                    if (ok0 && ok1) {
                        const uint32_t w0 = (l0 & ~0x0030u) | 0x0030u;
                        const uint32_t w1 = (l1 & ~0x0030u) | 0x0030u;
                        const bool wr0 = ctl->writeConfig(0ULL, Space::Adapter, 2u, uint16_t(off0 + 1u), &w0, 1u, 100000u);
                        const bool wr1 = ctl->writeConfig(0ULL, Space::Adapter, 3u, uint16_t(off1 + 1u), &w1, 1u, 100000u);
                        if (wr0 && wr1) {
                            uint64_t upNow = 0ULL;
                            clock_get_uptime(&upNow);
                            absolutetime_to_nanoseconds(upNow, &bondArmTimeNs);
                            bondWriteOk = 1u;
                            IOLog("[x1e-usb4-r2] XDom target dual width set reqW=%u l0=%#x->%#x l1=%#x->%#x\n",
                                  unsigned(reqWidth), l0, w0, l1, w1);
                        } else {
                            IOLog("[x1e-usb4-r2] XDom target dual width write failed wr0=%d wr1=%d\n",
                                  wr0 ? 1 : 0, wr1 ? 1 : 0);
                        }
                    } else {
                        IOLog("[x1e-usb4-r2] XDom target dual width read failed ok0=%d ok1=%d\n",
                              ok0 ? 1 : 0, ok1 ? 1 : 0);
                    }
                }
                if (needTx && outLen >= 12u && outLen <= sizeof(txScratch)) {
                    (void)ctl->sendRawPacket(outPdf, txScratch, outLen);
                    if (rxPdf == 6u) {
                        IOLog("[x1e-usb4-r2] XDom RX pdf=6 len=%u type=%u w8=%08x w9=%08x -> TX pdf=%u len=%u\n",
                              rxLen, rxType, rxW8, rxW9, outPdf, outLen);
                    }
                } else if (rxPdf == 6u || rxPdf == 7u) {
                    IOLog("[x1e-usb4-r2] XDom RX pdf=%u len=%u type=%u w8=%08x w9=%08x\n",
                          rxPdf, rxLen, rxType, rxW8, rxW9);
                }
                // 完成 UUID 应答或获知对端 UUID 后，主动发一次 Properties Changed Notification
                if (!propChangedSent && (xdom.rxUuidReq > 0u || xdom.peerUuidValid)) {
                    uint16_t pcLen = 0u;
                    if (xdom.buildPropChangedNotification(2ULL, 2u, txScratch, pcLen) &&
                        ctl->sendRawPacket(6u, txScratch, pcLen)) {
                        propChangedSent = true;
                        IOLog("[x1e-usb4-r2] XDom TX PropChanged len=%u\n", pcLen);
                    }
                }
                // 收到对端 UUID 后自动发一次 Properties Read Request (offset=0)，并在未收齐时继续分片读取
                if (xdom.peerUuidValid && !peerPropReqSent) {
                    uint16_t prLen = 0u;
                    propReadSeq = 1u;
                    lastPropReqNextOff = 0u;
                    propReadRetries = 0u;
                    if (xdom.buildPropReadRequest(2ULL, propReadSeq, 0u, txScratch, prLen) &&
                        ctl->sendRawPacket(6u, txScratch, prLen)) {
                        peerPropReqSent = true;
                        propReadLastTxNs = monotonicNs();
                        IOLog("[x1e-usb4-r2] XDom TX PropReadReq off=0 len=%u\n", prLen);
                    }
                } else if (xdom.peerUuidValid && !xdom.peerPropsComplete &&
                           xdom.peerPropTotal > 0u && xdom.peerPropTotal <= 256u &&
                           xdom.peerPropsHave > lastPropReqNextOff &&
                           xdom.peerPropsHave < xdom.peerPropTotal) {
                    uint16_t prLen = 0u;
                    const uint16_t nextOff = xdom.peerPropsHave;
                    if (xdom.buildPropReadRequest(2ULL, uint8_t((++propReadSeq) & 3u), nextOff, txScratch, prLen) &&
                        ctl->sendRawPacket(6u, txScratch, prLen)) {
                        lastPropReqNextOff = nextOff;
                        propReadLastTxNs = monotonicNs();
                        propReadRetries = 0u;
                        IOLog("[x1e-usb4-r2] XDom TX PropReadReq off=%u/%u len=%u\n",
                              unsigned(nextOff), xdom.peerPropTotal, prLen);
                    }
                }
                if (xdom.peerPropsComplete && !xdomPanelPublished && !peerPanelDirty) {
                    peerPanelDirty = true;
                    needPanelRefresh = true;
                }
            }

            if (tbipPathsPending && !pathsEnabled) {
                const uint64_t nowNs = monotonicNs();
                const bool timedOut = nowNs >= tbipPathsPendingSinceNs &&
                                      (nowNs - tbipPathsPendingSinceNs) >= kTbIpPathsDeferMaxNs;
                if (xdom.peerPropsComplete || timedOut) {
                    IOLog("[x1e-usb4-r6] deferred paths resume: propsComplete=%d timedOut=%d waited=%llums\n",
                          xdom.peerPropsComplete ? 1 : 0, timedOut ? 1 : 0,
                          (unsigned long long)((nowNs - tbipPathsPendingSinceNs) / 1000000ULL));
                    setupTbIpPathsLocked();
                    sendLocalTbIpLoginIfReadyLocked();
                }
            }
            // Run 30: 若 PropReadReq 发出后 2s 未收齐对端属性，自动重发当前分片（最多 3 次）
            if (xdom.peerUuidValid && peerPropReqSent && !xdom.peerPropsComplete &&
                propReadRetries < (tbipPathsPending ? 8u : 3u)) {
                const uint64_t nowNs = monotonicNs();
                const uint64_t retryNs = tbipPathsPending ? 500000000ULL : 2000000000ULL;
                if (nowNs >= propReadLastTxNs && (nowNs - propReadLastTxNs) >= retryNs) {
                    const uint16_t retryOff = (xdom.peerPropTotal > 0u && xdom.peerPropsHave < xdom.peerPropTotal)
                                                  ? xdom.peerPropsHave : 0u;
                    uint16_t prLen = 0u;
                    if (xdom.buildPropReadRequest(2ULL, uint8_t((++propReadSeq) & 3u), retryOff, txScratch, prLen) &&
                        ctl->sendRawPacket(6u, txScratch, prLen)) {
                        lastPropReqNextOff = retryOff;
                        propReadLastTxNs = nowNs;
                        propReadRetries++;
                        IOLog("[x1e-usb4-r2] XDom retry TX PropReadReq off=%u attempt=%u len=%u\n",
                              unsigned(retryOff), unsigned(propReadRetries), prLen);
                    }
                }
            }

            // Run 34: 若 TBIP LoginReq 发出后 1.5s 仍未收到对端 LoginResp，自动重试（最多 5 次）
            if (pathsEnabled && tbip.peerLoggedIn && !tbip.localLoggedIn && localLoginSent && localLoginRetries < 5u) {
                const uint64_t nowNs = monotonicNs();
                if (nowNs >= localLoginLastTxNs && (nowNs - localLoginLastTxNs) >= 1500000000ULL) {
                    uint16_t lrLen = 0u;
                    if (buildTbIpLoginRequest(2ULL, 1u, xdom.localUuid, tbip.peerUuid,
                                              tbip.localCmdSeq++, kTbIpLocalHopId, txScratch, lrLen) &&
                        ctl->sendRawPacket(7u, txScratch, lrLen)) {
                        localLoginLastTxNs = nowNs;
                        localLoginRetries++;
                        IOLog("[x1e-usb4-r6] p%u TBIP retry TX LoginReq %u/5\n", targetPort, unsigned(localLoginRetries));
                    }
                }
            }

            // Run 28: 主动 XDomain Lane Bonding（当对端 UUID > 本地 UUID 时按 USB4 规范由我方主动发 type=15 -> 17 -> 18 -> 双 Lane TLW=3 -> 50ms 后 LB）
            if (xdom.peerUuidValid && bondWriteOk == 0u && activeBondStage < 3u) {
                uint64_t upNow = 0ULL, nowNs = 0ULL;
                clock_get_uptime(&upNow);
                absolutetime_to_nanoseconds(upNow, &nowNs);
                if (activeBondStage == 0u) {
                    if (activeBondReadyNs == 0ULL) {
                        activeBondReadyNs = nowNs;
                    } else if (nowNs >= activeBondReadyNs && (nowNs - activeBondReadyNs) >= 500000000ULL) {
                        (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
                        (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
                        const uint32_t st0 = (lane0Cs[1] >> 26) & 0xFu;
                        const uint32_t st1 = (lane1Cs[1] >> 26) & 0xFu;
                        const uint32_t curW = (lane0Cs[1] >> 20) & 0x3Fu;
                        const uint32_t supW = (lane0Cs[0] >> 20) & 0x3Fu;
                        if (st0 == 2u && st1 == 2u && curW == 1u && supW >= 2u) {
                            uint16_t lsLen = 0u;
                            if (xdom.buildLinkStatRequest(2ULL, uint8_t((++propReadSeq) & 3u), txScratch, lsLen) &&
                                ctl->sendRawPacket(6u, txScratch, lsLen)) {
                                activeBondStage = 1u;
                                activeBondTxNs = nowNs;
                                IOLog("[x1e-usb4-r2] XDom active bond TX LinkStatReq (type=15) l0=%08x/%08x l1=%08x/%08x try=%u\n",
                                      lane0Cs[0], lane0Cs[1], lane1Cs[0], lane1Cs[1], unsigned(activeBondRetries + 1u));
                            }
                        } else if (curW >= 2u) {
                            activeBondStage = 3u;
                        }
                    }
                } else if (activeBondStage == 1u && xdom.rxLinkStatResp > 0u) {
                    if (xdom.peerLinkStatStatus == 0u && xdom.peerSlw >= 2u) {
                        uint16_t lcLen = 0u;
                        if (xdom.buildLinkChgRequest(2ULL, uint8_t((++propReadSeq) & 3u), 3u, txScratch, lcLen) &&
                            ctl->sendRawPacket(6u, txScratch, lcLen)) {
                            activeBondStage = 2u;
                            activeBondTxNs = nowNs;
                            IOLog("[x1e-usb4-r2] XDom active bond TX LinkChgReq (type=17, tlw=3) peerSlw=%u peerTlw=%u\n",
                                  unsigned(xdom.peerSlw), unsigned(xdom.peerTlw));
                        } else {
                            activeBondStage = 3u;
                        }
                    } else {
                        activeBondStage = 3u;
                        IOLog("[x1e-usb4-r2] XDom active bond aborted at type=16 status=%#x peerSlw=%u\n",
                              xdom.peerLinkStatStatus, unsigned(xdom.peerSlw));
                    }
                } else if (activeBondStage == 1u && nowNs >= activeBondTxNs && (nowNs - activeBondTxNs) >= 2000000000ULL) {
                    if (activeBondRetries < 3u) {
                        activeBondRetries++;
                        activeBondStage = 0u;
                        activeBondReadyNs = nowNs;
                        IOLog("[x1e-usb4-r2] XDom active bond type=15 timeout, retry %u/3\n", unsigned(activeBondRetries));
                    } else {
                        activeBondStage = 3u;
                        IOLog("[x1e-usb4-r2] XDom active bond type=15 timeout, giving up\n");
                    }
                } else if (activeBondStage == 2u && xdom.rxLinkChgResp > 0u) {
                    if (xdom.peerLinkChgStatus == 0u) {
                        uint32_t l0 = 0u, l1 = 0u;
                        const bool ok0 = ctl->readConfig(ConfigRead{0, uint16_t(off0 + 1u), 1, 2, 0, Space::Adapter}, &l0, 100000u);
                        const bool ok1 = ctl->readConfig(ConfigRead{0, uint16_t(off1 + 1u), 1, 3, 0, Space::Adapter}, &l1, 100000u);
                        if (ok0 && ok1) {
                            const uint32_t w0 = (l0 & ~0x0030u) | 0x0030u;
                            const uint32_t w1 = (l1 & ~0x0030u) | 0x0030u;
                            const bool wr0 = ctl->writeConfig(0ULL, Space::Adapter, 2u, uint16_t(off0 + 1u), &w0, 1u, 100000u);
                            const bool wr1 = ctl->writeConfig(0ULL, Space::Adapter, 3u, uint16_t(off1 + 1u), &w1, 1u, 100000u);
                            if (wr0 && wr1) {
                                bondWriteOk = 1u;
                                bondArmTimeNs = nowNs;
                                xdom.currentTlw = 3u;
                                activeBondStage = 3u;
                                IOLog("[x1e-usb4-r2] XDom active bond type=18 OK, armed dual width l0=%#x->%#x l1=%#x->%#x\n",
                                      l0, w0, l1, w1);
                            } else {
                                activeBondStage = 3u;
                                IOLog("[x1e-usb4-r2] XDom active bond dual width write failed wr0=%d wr1=%d\n",
                                      wr0 ? 1 : 0, wr1 ? 1 : 0);
                            }
                        } else {
                            activeBondStage = 3u;
                            IOLog("[x1e-usb4-r2] XDom active bond dual width read failed ok0=%d ok1=%d\n",
                                  ok0 ? 1 : 0, ok1 ? 1 : 0);
                        }
                    } else {
                        activeBondStage = 3u;
                        IOLog("[x1e-usb4-r2] XDom active bond aborted at type=18 status=%#x\n",
                              xdom.peerLinkChgStatus);
                    }
                } else if (activeBondStage == 2u && nowNs >= activeBondTxNs && (nowNs - activeBondTxNs) >= 2000000000ULL) {
                    if (activeBondRetries < 3u) {
                        activeBondRetries++;
                        activeBondStage = 0u;
                        activeBondReadyNs = nowNs;
                        IOLog("[x1e-usb4-r2] XDom active bond type=17 timeout, retry %u/3\n", unsigned(activeBondRetries));
                    } else {
                        activeBondStage = 3u;
                        IOLog("[x1e-usb4-r2] XDom active bond type=17 timeout, giving up\n");
                    }
                }
            }

            // 阶段 2：设置双 Lane TargetWidth=3 后满 50ms，回读确认是否已由对端完成 Bonding；未进 x2 且仍在 CL0 则补写 Lane 0 LB (0x8000)
            if (bondWriteOk == 1u) {
                uint64_t upNow = 0ULL, nowNs = 0ULL;
                clock_get_uptime(&upNow);
                absolutetime_to_nanoseconds(upNow, &nowNs);
                if (nowNs >= bondArmTimeNs && (nowNs - bondArmTimeNs) >= 50000000ULL) {
                    (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
                    (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
                    uint32_t curW   = (lane0Cs[1] >> 20) & 0x3Fu;
                    uint32_t curSpd = (lane0Cs[1] >> 16) & 0xFu;
                    uint32_t curSt  = (lane0Cs[1] >> 26) & 0xFu;
                    if (curW == 2u) {
                        bondWriteOk = 2u;
                        bondTrainWaits = 0u;
                        lastBondSpeedGbps = (curSpd == 4u) ? 40u : 20u;
                        readPortCs18_19();
                        needPanelRefresh = true;
                        uint32_t adp2Cs4After = 0u;
                        (void)ctl->readConfig(ConfigRead{0ULL, 4u, 1u, 2u, 0u, Space::Adapter}, &adp2Cs4After, 100000u);
                        IOLog("[x1e-usb4-r2] XDom lane bond confirmed by peer l0=%08x/%08x l1=%08x/%08x w=%u spd=%u st=%u adp2Cs4=%#x\n",
                              lane0Cs[0], lane0Cs[1], lane1Cs[0], lane1Cs[1], curW, curSpd, curSt, adp2Cs4After);
                    } else if (curSt == 2u) {
                        const uint32_t w1 = (lane1Cs[1] & ~0x0030u) | 0x0030u;
                        (void)ctl->writeConfig(0ULL, Space::Adapter, 3u, uint16_t(off1 + 1u), &w1, 1u, 100000u);
                        const uint32_t wval = (lane0Cs[1] & ~0x0030u) | 0x0030u | 0x8000u; // CAP_LANE_TARGET_DUAL | CAP_LANE_BONDING
                        if (ctl->writeConfig(0ULL, Space::Adapter, 2u, uint16_t(off0 + 1u), &wval, 1u, 100000u)) {
                            IOSleep(50u);
                            (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
                            (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
                            curW   = (lane0Cs[1] >> 20) & 0x3Fu;
                            curSpd = (lane0Cs[1] >> 16) & 0xFu;
                            curSt  = (lane0Cs[1] >> 26) & 0xFu;
                            if (curW == 2u) {
                                bondWriteOk = 2u;
                                bondTrainWaits = 0u;
                                lastBondSpeedGbps = (curSpd == 4u) ? 40u : 20u;
                                readPortCs18_19();
                            } else if (activeBondRetries < 2u) {
                                activeBondRetries++;
                                bondWriteOk = 0u;
                                bondTrainWaits = 0u;
                                activeBondStage = 0u;
                                activeBondReadyNs = nowNs + 1500000000ULL;
                                IOLog("[x1e-usb4-r2] XDom lane bond LB rb still w=%u st=%u, scheduling retry %u/2\n",
                                      curW, curSt, unsigned(activeBondRetries));
                            } else {
                                bondWriteOk = 3u;
                            }
                            needPanelRefresh = true;
                            IOLog("[x1e-usb4-r2] XDom lane bond LB written wval=%#x rb l0=%08x/%08x l1=%08x/%08x w=%u spd=%u st=%u\n",
                                  wval, lane0Cs[0], lane0Cs[1], lane1Cs[0], lane1Cs[1], curW, curSpd, curSt);
                        } else {
                            bondWriteOk = 3u;
                            IOLog("[x1e-usb4-r2] XDom lane bond LB write failed wval=%#x\n", wval);
                        }
                    } else if ((curSt == 1u || curSt == 0u) && bondTrainWaits < 20u) {
                        bondTrainWaits++;
                        bondArmTimeNs = nowNs;
                    } else if (activeBondRetries < 2u) {
                        activeBondRetries++;
                        bondWriteOk = 0u;
                        bondTrainWaits = 0u;
                        activeBondStage = 0u;
                        activeBondReadyNs = nowNs + 1500000000ULL;
                        IOLog("[x1e-usb4-r2] XDom lane bond wait CL0 timed out (st=%u waits=%u), scheduling retry %u/2\n",
                              curSt, unsigned(bondTrainWaits), unsigned(activeBondRetries));
                    } else {
                        bondWriteOk = 3u;
                        IOLog("[x1e-usb4-r2] XDom lane bond skipped (not CL0) l0=%08x/%08x l1=%08x/%08x w=%u spd=%u st=%u\n",
                              lane0Cs[0], lane0Cs[1], lane1Cs[0], lane1Cs[1], curW, curSpd, curSt);
                    }
                }
            }

            // 轮询 NHI Ring 1 Frame Mode 收到的以太网帧
            totalActivity += pumpDataRingOnlyLocked(512u);
        }
        return totalActivity;
    }

    void refreshLaneAndPeer(uint32_t drainMs)
    {
        if (!ctl || !ctl->isStarted()) return;
        ensureLock();
        if (ringLock) IOLockLock(ringLock);
        const uint8_t off0 = resolveLaneCapOff(2u);
        const uint8_t off1 = resolveLaneCapOff(3u);
        (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
        (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
        readPortCs18_19();
        sampleMcuDiag();
        pumpEventsLocked(drainMs);
        if (ringLock) IOLockUnlock(ringLock);
        // XDomain 对端是另一台 Host Router，严禁对其发 PDF=1 Config Read
        peerValid = xdom.peerUuidValid;
        updateLanePanelProps();
    }

    bool tryMcuSpeed(uint8_t ori, bool gen3, bool activeRetimer, uint32_t waitMs)
    {
        const int32_t crc = r1McuConnect(bus, ori, gen3, activeRetimer, boot);
        sampleMcuDiag();
        IOLog("[x1e-usb4-r2] MCU connect gen3=%d cmd=%#x mbox=%#x rc=%d irqEn=%#x sh=%08x %08x %08x %08x\n",
              gen3 ? 1 : 0, boot.connectCmd, boot.connectMbox, crc, mcuIrqReg[1],
              mcuSharedHdr[0], mcuSharedHdr[1], mcuSharedHdr[2], mcuSharedHdr[3]);
        if (crc != 0) return false;
        const uint32_t steps = (waitMs + 100u - 1u) / 100u;
        for (uint32_t i = 0; i < steps; ++i) {
            refreshLaneAndPeer(100u);
            if (LaneStatus(lane0Cs[1]).state == 2u) return true;
        }
        return false;
    }

    // A Thunderbolt 3 link that is up but leads nowhere. True if the next try will use another speed: the enclosure trained at
    // 20 Gb/s per lane and then did not answer (measured), at 10 Gb/s it does.
    bool dropTbt3Link()
    {
        const bool stepDown = !tbt3NoGen3 && (boot.connectCmd & (1u << 13)) && strncmp(devRouter.step, "read-cs", 8) == 0;
        if (stepDown) tbt3NoGen3 = true;
        if (ringLock) IOLockLock(ringLock);
        const int32_t rc = r1McuDisconnect(bus, boot);
        if (ringLock) IOLockUnlock(ringLock);
        IOLog("[x1e-usb4-hp] p%u Thunderbolt 3 link dropped after %s, rc=%d gen3=%u\n", targetPort, devRouter.step, rc, !tbt3NoGen3);
        return stepDown;
    }

    void monitorPendingConnection()
    {
        __atomic_store_n(&linkActive, false, __ATOMIC_RELEASE);
        unpublishPeerXDomainPanel();
        setPanelPowerState(false);
        boot.step = "connect-wait";
        boot.err = 0;
        hotplugMonitorEnabled = true;
        reconnectCooldownUntilNs = monotonicNs() + 1000000000ULL;
        startKeepaliveThread();
        IOLog("[x1e-usb4-hp] p%u initial connect failed, hotplug monitor armed for retry\n", targetPort);
    }

    int32_t connectLink(IOService *parent, bool forceGen2 = false, bool preferGen3 = false)
    {
        // Manual connect commands share this entry point with the auto worker.
        if (__atomic_load_n(&linkActive, __ATOMIC_ACQUIRE) || __atomic_load_n(&downstreamActive, __ATOMIC_ACQUIRE) ||
            nvmeBlock || pcieTunnelActive) return kPortBusyError;
        if (!treeValid) {
            const int32_t rc = startAndEnumerate(parent);
            if (rc != 0) return rc;
        }
        svcParent = parent;
        xdom.init(tree.root.uid, tree.root.vendor, tree.root.device);
        tbip.reset();
        deriveLocalMacFromUid(tree.root.uid, localMac);
        pathsEnabled = false;
        tbipE2eActive = false;
        tbipPathsPending = false;
        localLoginSent = false;
        localLoginLastTxNs = 0ULL;
        localLoginRetries = 0u;
        txPathCs0 = 0u;
        rxPathCs0 = 0u;
        adp1Cs4 = 0u;
        adp2Cs4 = 0u;
        txPathCredits = desiredTxCredits;
        rxPathCredits = desiredRxCredits;
        dataRxEth = 0u;
        dataRxMulti = 0u;
        dataRxTrunc = 0u;
        rxQueueFull = 0u;
        pauseAndResetRxQueue();
        reasmOk = 0u;
        reasmDrop = 0u;
        netTxTso = 0u;
        netTxMultiFrags = 0u;
        needPanelRefresh = false;
        lastBondSpeedGbps = 10u;
        lastEthType = 0u;
        (void)ensureRxQueue();
        if (!bus.allocDataDmaPool()) {
            IOLog("[x1e-usb4-r6] WARN: allocDataDmaPool failed\n");
        } else if (!dataRing) {
            dataRing = new NhiDataRing<R1KernelBus>(bus);
        }
        stopKeepaliveThread();
        peerValid = false;
        peerPropReqSent = false;
        propChangedSent = false;
        propReadLastTxNs = 0ULL;
        propReadRetries = 0u;
        bondWriteOk = 0u;
        bondArmTimeNs = 0ULL;
        activeBondReadyNs = 0ULL;
        activeBondTxNs = 0ULL;
        activeBondStage = 0u;
        activeBondRetries = 0u;
        bondTrainWaits = 0u;
        clearTrace();

        // 1. 读取实时 PAN（失败仅告警，仍按 orientation=0 继续尝试）
        uint8_t ori = 0u;
        bool activeRetimer = false;
        if (queryPanPort(targetPort, panWord, panExt)) {
            const auto p = x1e_typec_dp::unpackPort(panWord);
            if (p.valid && (p.mux == 2u || p.mux == 3u)) {
                monitorPendingConnection();
                return 0;
            }
            ori = p.orientation;
            activeRetimer = ((panExt >> 3) & 1u) != 0u;
            IOLog("[x1e-usb4-r2] PAN port=%u word=%#x ext=%#x ori=%u mux=%u svid=%#x\n",
                  targetPort, panWord, panExt, p.orientation, p.mux, p.svid);
        } else {
            IOLog("[x1e-usb4-r2] PAN query port=%u not ready, fallback ori=0\n", targetPort);
        }

        // 2. PS8830 切到 USB4 模式（Port 2 = GENI I2C2 @ 0x00B84000, addr 0x08）
        if (!sameUsb4Cable() || needsOtherPhyMode(panWord)) {
            monitorPendingConnection();
            return 0;
        }
        switchRetimerToUsb4(ori, activeRetimer);
        IOLog("[x1e-usb4-r2] PS8830 rc=%d before=%02x.%02x.%02x target=%02x.%02x.%02x after=%02x.%02x.%02x\n",
              ps8830Rc, psBefore[0], psBefore[1], psBefore[2],
              psTarget[0], psTarget[1], psTarget[2], psAfter[0], psAfter[1], psAfter[2]);

        if (ps8830Rc != 0 || !sameUsb4Cable()) {
            monitorPendingConnection();
            return 0;
        }
        // 3. 置位 Host Router CS3 Topology ID Valid (BIT31)
        const uint32_t cs3Val = 0x80000000u;
        uint32_t cs3Rb = 0u;
        ensureLock();
        if (ringLock) IOLockLock(ringLock);
        if (ctl->writeConfig(0ULL, Space::Router, 0u, 3u, &cs3Val, 1u, 200000u) &&
            ctl->readConfig(ConfigRead{0ULL, 3u, 1u, 0u, 0u, Space::Router}, &cs3Rb, 200000u)) {
            cs3Valid = (cs3Rb & 0x80000000u) != 0u;
            lastCs[3] = cs3Rb;
        }
        if (ringLock) IOLockUnlock(ringLock);
        IOLog("[x1e-usb4-r2] CS3 write rb=%#x valid=%d\n", cs3Rb, cs3Valid ? 1 : 0);

        // 4. forceGen2 (ctrl=5)：纯只读建链观测模式（不发任何 TX 包、不写 Bonding、每 200ms 逐帧 IOLog 打点）
        if (forceGen2) {
            const int32_t crc = r1McuConnect(bus, ori, false, activeRetimer, boot);
            sampleMcuDiag();
            IOLog("[x1e-usb4-trace] ctrl5-connect cmd=%#x mbox=%#x rc=%d irqEn=%#x sh=%08x %08x %08x %08x\n",
                  boot.connectCmd, boot.connectMbox, crc, mcuIrqReg[1],
                  mcuSharedHdr[0], mcuSharedHdr[1], mcuSharedHdr[2], mcuSharedHdr[3]);
            if (crc != 0) {
                bus.pollSmmuFaults();
                boot.step = "mcu-connect-failed";
                boot.err = -130 + crc;
                return boot.err;
            }
            const uint8_t off0 = resolveLaneCapOff(2u);
            const uint8_t off1 = resolveLaneCapOff(3u);
            bool sawCl0 = false;
            for (unsigned step = 0; step < 15u; ++step) {
                IOSleep(200u);
                (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
                (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
                (void)ctl->drainEvents(evBuf, 16u, 0u); // 只排空记录，绝不发送任何应答
                sampleMcuDiag();
                bus.pollSmmuFaults();
                const auto stNow = ctl->stats();
                if (LaneStatus(lane0Cs[1]).state == 2u) sawCl0 = true;
                IOLog("[x1e-usb4-trace] step=%u l0=%08x/%08x l1=%08x/%08x rx=%u hp=%u xdr=%u fsr=%#x gfsr=%#x sh=%08x\n",
                      step, lane0Cs[0], lane0Cs[1], lane1Cs[0], lane1Cs[1],
                      stNow.rxCount, stNow.rxHotplug, stNow.rxXdomainReq,
                      bus.smmuFsr, bus.smmuGfsr, mcuSharedHdr[1]);
            }
            updateLanePanelProps();
            boot.step = sawCl0 ? "link-up-ro" : "connect-wait-ro";
            boot.err = 0;
            return 0;
        }

        // 5. Run 24: 雷电 2 / 3 / 4 多协议多速率自动协商（按 PAN SVID 规划顺序，优先 Gen3 40G，自动降级 20G / TBT3 / TBT2）
        const uint16_t panSvid = x1e_typec_dp::unpackPort(panWord).svid;
        LinkNegotiationStep plan[5] = {};
        tbt3NoGen3 = false;
        const unsigned nSteps = buildNegotiationPlan(panSvid, preferGen3, plan);
        const uint8_t off0 = resolveLaneCapOff(2u);
        const uint8_t off1 = resolveLaneCapOff(3u);
        char entry[96];
        bool sawLink = false;
        bool confirmedCld = false;
        int32_t lastCrc = 0;
        for (unsigned s = 0u; s < nSteps; ++s) {
            if (s > 0u) {
                IOLog("[x1e-usb4-r2] auto-neg step %u (%s) still CLd (l0=%#x), trying %s\n",
                      s, plan[s - 1u].label, lane0Cs[1], plan[s].label);
                if (!prepareLinkRetry(plan[s - 1u].gen3 && plan[s].gen3, confirmedCld, ori, activeRetimer)) {
                    monitorPendingConnection();
                    return 0;
                }
            }
            lastCrc = r1McuConnectMode(bus, plan[s].mode, ori, plan[s].gen3, activeRetimer, boot);
            sampleMcuDiag();
            IOLog("[x1e-usb4-r2] auto-neg step=%u/%u label=%s cmd=%#x mbox=%#x rc=%d irqEn=%#x sh=%08x %08x %08x\n",
                  s + 1u, nSteps, plan[s].label, boot.connectCmd, boot.connectMbox, lastCrc, mcuIrqReg[1],
                  mcuSharedHdr[0], mcuSharedHdr[1], mcuSharedHdr[2]);
            if (lastCrc != 0) continue;
            pumpEventsWaitCl0(plan[s].waitMs);
            if (ringLock) IOLockLock(ringLock);
            const bool readOk = ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
            if (ringLock) IOLockUnlock(ringLock);
            confirmedCld = s == 0u && readOk && LaneStatus(lane0Cs[1]).state == 7u;
            if ((readOk && LaneStatus(lane0Cs[1]).state == 2u) || xdom.rxUuidReq > 0u) {
                dpRetimerPending = false;
                negotiatedModeLabel = plan[s].label;
                sawLink = true;
                break;
            }
            uint32_t chkPan = 0u, chkExt = 0u;
            if (queryPanPort(targetPort, chkPan, chkExt) && x1e_typec_dp::unpackPort(chkPan).mux != 4u)
                break;
        }
        if (!sawLink && lastCrc != 0) {
            snprintf(entry, sizeof(entry), "o=%u,c=%#x/%#x,m=%s", unsigned(ori), boot.connectCmd, boot.connectMbox, negotiatedModeLabel);
            appendTrace(entry);
            bus.pollSmmuFaults();
            boot.step = "mcu-connect-failed";
            boot.err = -130 + lastCrc;
            return boot.err;
        }
        if (ringLock) IOLockLock(ringLock);
        uint16_t reqLen = 0u;
        if (xdom.buildUuidRequest(2ULL, 0u, txScratch, reqLen)) {
            (void)ctl->sendRawPacket(6u, txScratch, reqLen);
            IOLog("[x1e-usb4-r2] auto-neg TX UuidReq mode=%s len=%u\n", negotiatedModeLabel, reqLen);
        }
        if (ringLock) IOLockUnlock(ringLock);
        // 先等待 800ms 判断对端是 XDomain 主机还是下游 USB4/雷电 Device Router
        pumpEventsUntilReady(800u);
        bool isXDomainPeer = (xdom.rxUuidReq > 0u || xdom.rxUuidResp > 0u || xdom.peerUuidValid);
        if (isXDomainPeer) {
            pumpEventsUntilReady(5200u);
        }

        if (ringLock) IOLockLock(ringLock);
        bool laneRead = ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
        (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
        readPortCs18_19();
        if (ringLock) IOLockUnlock(ringLock);
        if (laneRead && tryOneShotGen3Upgrade(ori, activeRetimer, panSvid, preferGen3)) {
            if (ringLock) IOLockLock(ringLock);
            reqLen = 0u;
            if (xdom.buildUuidRequest(2ULL, 0u, txScratch, reqLen)) {
                (void)ctl->sendRawPacket(6u, txScratch, reqLen);
                IOLog("[x1e-usb4-r2] auto-neg-up TX UuidReq mode=%s len=%u\n", negotiatedModeLabel, reqLen);
            }
            if (ringLock) IOLockUnlock(ringLock);
            pumpEventsUntilReady(800u);
            isXDomainPeer = (xdom.rxUuidReq > 0u || xdom.rxUuidResp > 0u || xdom.peerUuidValid);
            if (isXDomainPeer) pumpEventsUntilReady(5200u);
            if (ringLock) IOLockLock(ringLock);
            laneRead = ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
            (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
            readPortCs18_19();
            if (ringLock) IOLockUnlock(ringLock);
        }
        snprintf(entry, sizeof(entry), "o=%u,c=%#x/%#x,m=%s", unsigned(ori), boot.connectCmd, boot.connectMbox, negotiatedModeLabel);
        appendTrace(entry);
        sampleMcuDiag();
        peerValid = xdom.peerUuidValid;
        updateLanePanelProps();
        if (isXDomainPeer && !xdomPanelPublished && xdom.peerUuidValid && xdom.peerPropsComplete)
            publishPeerXDomainPanel();
        bus.pollSmmuFaults();
        const bool up = laneRead && LaneStatus(lane0Cs[1]).state == 2u;
        snprintf(entry, sizeof(entry), "l0=%x,p=%u,ur=%u,pr=%u",
                 lane0Cs[1], xdom.peerPropTotal, xdom.rxUuidReq, xdom.rxPropReq);
        appendTrace(entry);
        bus.regPicture(targetPort, "negotiated", true);
        IOLog("[x1e-usb4-trace] auto-neg-done up=%d xd=%d mode=%s l0=%08x/%08x rx=%u hpAck=%u txXd=%u uReq=%u pReq=%u pChg=%u lsReq=%u lcReq=%u uRsp=%u pRsp=%u pProps=%u/%u pPanel=%d fsr=%#x gfsr=%#x\n",
              up ? 1 : 0, isXDomainPeer ? 1 : 0, negotiatedModeLabel, lane0Cs[0], lane0Cs[1],
              ctl->stats().rxCount, ctl->stats().txHpAck, ctl->stats().txXdomain,
              xdom.rxUuidReq, xdom.rxPropReq, xdom.rxPropChanged, xdom.rxLinkStatReq,
              xdom.rxLinkChgReq, xdom.rxUuidResp, xdom.rxPropResp,
              unsigned(xdom.peerPropsHave), xdom.peerPropTotal,
              xdomPanelPublished ? 1 : 0, bus.smmuFsr, bus.smmuGfsr);
        if (xdom.firstReqLen > 0u) {
            IOLog("[x1e-usb4-r2] first PDF=6 len=%u w=%08x %08x %08x %08x %08x %08x %08x %08x\n",
                  xdom.firstReqLen,
                  xdom.firstReqWords[0], xdom.firstReqWords[1], xdom.firstReqWords[2], xdom.firstReqWords[3],
                  xdom.firstReqWords[4], xdom.firstReqWords[5], xdom.firstReqWords[6], xdom.firstReqWords[7]);
        }
        if (up) {
            dpRetimerPending = false;
            if (!isXDomainPeer) {
                const bool attached = attachDownstreamDevice();
                const bool silent = !xdom.rxUuidReq && !xdom.rxUuidResp && !xdom.peerUuidValid;
                if (!attached && silent && panSvid == 0x8087u) {
                    (void)dropTbt3Link();
                    monitorPendingConnection();
                    return 0;
                }
            } else {
                const uint32_t gbps = calcNegotiatedSpeedGbps(lane0Cs[1]);
                if (gbps > 0u) lastBondSpeedGbps = gbps;
                setPanelPowerState(true);
                updateLanePanelProps();
                if (pathsEnabled && tbip.peerLoggedIn && tbip.localLoggedIn)
                    ensureNetIfAndLink(true);
                if (usb4Net) usb4Net->setLinkSpeedGbps(lastBondSpeedGbps);
            }
            __atomic_store_n(&linkActive, true, __ATOMIC_RELEASE);
            hotplugMonitorEnabled = true;
            lastUnplugSeen = xdom.rxUnplugCount;
            lastPlugSeen = xdom.rxPlugCount;
            hotplugProtectUntilNs = monotonicNs() + 5000000000ULL;
            healthBadStreak = 0u;
            lastHealthCheckNs = monotonicNs();
            boot.step = "link-up";
            boot.err = 0;
            startKeepaliveThread();
        } else {
            // Run 34: 首插未进 CL0 也必须启动热插拔守护线程，杜绝该口永久变砖
            monitorPendingConnection();
        }
        return 0;
    }

    // ctrl=8：冷启首次直接下发 0x0501（不经 ctrl=6），且接下来 8 秒完全不做任何 NHI 环/Config 读写
    int32_t connectProbeMinimal(IOService *parent)
    {
        if (!treeValid) {
            const int32_t rc = startAndEnumerate(parent);
            if (rc != 0) return rc;
        }
        clearTrace();
        xdom.init(tree.root.uid, tree.root.vendor, tree.root.device);
        tbip.reset();
        deriveLocalMacFromUid(tree.root.uid, localMac);
        pathsEnabled = false;
        tbipE2eActive = false;
        tbipPathsPending = false;
        localLoginSent = false;
        localLoginLastTxNs = 0ULL;
        localLoginRetries = 0u;
        txPathCs0 = 0u;
        rxPathCs0 = 0u;
        adp1Cs4 = 0u;
        adp2Cs4 = 0u;
        txPathCredits = desiredTxCredits;
        rxPathCredits = desiredRxCredits;
        dataRxEth = 0u;
        dataRxMulti = 0u;
        dataRxTrunc = 0u;
        rxQueueFull = 0u;
        pauseAndResetRxQueue();
        reasmOk = 0u;
        reasmDrop = 0u;
        netTxTso = 0u;
        netTxMultiFrags = 0u;
        needPanelRefresh = false;
        lastBondSpeedGbps = 10u;
        lastEthType = 0u;
        (void)ensureRxQueue();
        if (!bus.allocDataDmaPool()) {
            IOLog("[x1e-usb4-r6] WARN: allocDataDmaPool failed\n");
        } else if (!dataRing) {
            dataRing = new NhiDataRing<R1KernelBus>(bus);
        }
        stopKeepaliveThread();
        peerValid = false;
        peerPropReqSent = false;
        propChangedSent = false;
        propReadLastTxNs = 0ULL;
        propReadRetries = 0u;
        bondWriteOk = 0u;
        bondArmTimeNs = 0ULL;
        activeBondReadyNs = 0ULL;
        activeBondTxNs = 0ULL;
        activeBondStage = 0u;
        activeBondRetries = 0u;
        bondTrainWaits = 0u;
        clearTrace();

        uint8_t ori = 0u;
        bool activeRetimer = false;
        if (queryPanPort(targetPort, panWord, panExt)) {
            const auto p = x1e_typec_dp::unpackPort(panWord);
            ori = p.orientation;
            activeRetimer = ((panExt >> 3) & 1u) != 0u;
            IOLog("[x1e-usb4-min] PAN port=%u word=%#x ext=%#x ori=%u mux=%u svid=%#x\n",
                  targetPort, panWord, panExt, p.orientation, p.mux, p.svid);
        } else {
            IOLog("[x1e-usb4-min] PAN query port=%u not ready, fallback ori=0\n", targetPort);
        }

        switchRetimerToUsb4(ori, activeRetimer);
        IOLog("[x1e-usb4-min] PS8830 rc=%d before=%02x.%02x.%02x target=%02x.%02x.%02x after=%02x.%02x.%02x\n",
              ps8830Rc, psBefore[0], psBefore[1], psBefore[2],
              psTarget[0], psTarget[1], psTarget[2], psAfter[0], psAfter[1], psAfter[2]);

        if (!cs3Valid) {
            const uint32_t cs3Val = 0x80000000u;
            uint32_t cs3Rb = 0u;
            if (ctl->writeConfig(0ULL, Space::Router, 0u, 3u, &cs3Val, 1u, 200000u) &&
                ctl->readConfig(ConfigRead{0ULL, 3u, 1u, 0u, 0u, Space::Router}, &cs3Rb, 200000u)) {
                cs3Valid = (cs3Rb & 0x80000000u) != 0u;
                lastCs[3] = cs3Rb;
            }
            IOLog("[x1e-usb4-min] CS3 write rb=%#x valid=%d\n", cs3Rb, cs3Valid ? 1 : 0);
        }

        const int32_t crc = r1McuConnect(bus, ori, false, activeRetimer, boot);
        sampleMcuDiag();
        char entry[96];
        snprintf(entry, sizeof(entry), "o=%u,c=%#x/%#x", unsigned(ori), boot.connectCmd, boot.connectMbox);
        appendTrace(entry);
        IOLog("[x1e-usb4-min] connect cmd=%#x mbox=%#x rc=%d irqEn=%#x sh=%08x %08x %08x %08x\n",
              boot.connectCmd, boot.connectMbox, crc, mcuIrqReg[1],
              mcuSharedHdr[0], mcuSharedHdr[1], mcuSharedHdr[2], mcuSharedHdr[3]);
        if (crc != 0) {
            bus.pollSmmuFaults();
            boot.step = "min-connect-failed";
            boot.err = -140 + crc;
            return boot.err;
        }

        // 严格 8 秒零 NHI Config / Ring 读写：只读状态寄存器与中断 pending（0x37804 在 X1E 未实现，不读）
        for (unsigned s = 0; s < 8u; ++s) {
            IOSleep(1000u);
            sampleMcuDiag();
            bus.pollSmmuFaults();
            const uint32_t isr0 = bus.nhiRd(kNhiIrqPending);
            snprintf(entry, sizeof(entry), "s%u:sh=%x,i=%x,f=%x",
                     s + 1u, mcuSharedHdr[1], isr0, bus.smmuFsr & kSmmuFaultMask);
            appendTrace(entry);
            IOLog("[x1e-usb4-min] t=%us sh=%08x/%08x isr=%#x irqEn=%#x fsr=%#x gfsr=%#x\n",
                  s + 1u, mcuSharedHdr[0], mcuSharedHdr[1], isr0, mcuIrqReg[1],
                  bus.smmuFsr, bus.smmuGfsr);
        }

        // 先用 pumpEvents 处理 8s 内已到达的 Hotplug/XDomain 请求包，避免后续 readConfig 将其丢弃
        pumpEvents(1500u);

        const uint8_t off0 = resolveLaneCapOff(2u);
        const uint8_t off1 = resolveLaneCapOff(3u);
        (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
        (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
        snprintf(entry, sizeof(entry), "l0=%x", lane0Cs[1]);
        appendTrace(entry);
        peerValid = xdom.peerUuidValid;
        updateLanePanelProps();
        boot.step = (LaneStatus(lane0Cs[1]).state == 2u) ? "min-cl0" : "min-wait";
        boot.err = 0;
        return 0;
    }

    // ctrl=7：单独运行 XDomain 双向发现事件泵（Hotplug ACK + UUID/Properties 交互）
    int32_t runXDomainPump(uint32_t durationMs = 6000u)
    {
        if (!ctl || !ctl->isStarted()) return -1;
        if (treeValid && xdom.props.count == 0u)
            xdom.init(tree.root.uid, tree.root.vendor, tree.root.device);
        ensureLock();
        if (ringLock) IOLockLock(ringLock);
        uint16_t reqLen = 0u;
        if (xdom.buildUuidRequest(2ULL, 0u, txScratch, reqLen))
            (void)ctl->sendRawPacket(6u, txScratch, reqLen);
        if (xdom.peerUuidValid && xdom.peerPropTotal == 0u) {
            uint16_t prLen = 0u;
            if (xdom.buildPropReadRequest(2ULL, 1u, 0u, txScratch, prLen) &&
                ctl->sendRawPacket(6u, txScratch, prLen)) {
                peerPropReqSent = true;
                IOLog("[x1e-usb4-r2] ctrl7 retry TX PropReadReq len=%u\n", prLen);
            }
        }
        if (!propChangedSent && xdom.rxUuidReq > 0u) {
            uint16_t pcLen = 0u;
            if (xdom.buildPropChangedNotification(2ULL, 2u, txScratch, pcLen) &&
                ctl->sendRawPacket(6u, txScratch, pcLen)) {
                propChangedSent = true;
                IOLog("[x1e-usb4-r2] ctrl7 retry TX PropChanged len=%u\n", pcLen);
            }
        }
        pumpEventsLocked(durationMs);
        const uint8_t off0 = resolveLaneCapOff(2u);
        const uint8_t off1 = resolveLaneCapOff(3u);
        (void)ctl->readConfig(ConfigRead{0, off0, 2, 2, 0, Space::Adapter}, lane0Cs, 100000u);
        (void)ctl->readConfig(ConfigRead{0, off1, 2, 3, 0, Space::Adapter}, lane1Cs, 100000u);
        readPortCs18_19();
        sampleMcuDiag();
        if (ringLock) IOLockUnlock(ringLock);
        peerValid = xdom.peerUuidValid;
        updateLanePanelProps();
        bus.pollSmmuFaults();
        IOLog("[x1e-usb4-trace] ctrl7-done rx=%u hpAck=%u txXd=%u uReq=%u pReq=%u pChg=%u lsReq=%u lcReq=%u uRsp=%u pRsp=%u pProps=%u pReqOff=%u pSamp=%08x %08x %08x %08x fsr=%#x gfsr=%#x\n",
              ctl->stats().rxCount, ctl->stats().txHpAck, ctl->stats().txXdomain,
              xdom.rxUuidReq, xdom.rxPropReq, xdom.rxPropChanged, xdom.rxLinkStatReq,
              xdom.rxLinkChgReq, xdom.rxUuidResp, xdom.rxPropResp, xdom.peerPropTotal,
              unsigned(xdom.lastPropReqOff),
              xdom.peerPropSample[0], xdom.peerPropSample[1], xdom.peerPropSample[2], xdom.peerPropSample[3],
              bus.smmuFsr, bus.smmuGfsr);
        if (xdom.firstReqLen > 0u) {
            IOLog("[x1e-usb4-r2] first PDF=6 len=%u w=%08x %08x %08x %08x %08x %08x %08x %08x\n",
                  xdom.firstReqLen,
                  xdom.firstReqWords[0], xdom.firstReqWords[1], xdom.firstReqWords[2], xdom.firstReqWords[3],
                  xdom.firstReqWords[4], xdom.firstReqWords[5], xdom.firstReqWords[6], xdom.firstReqWords[7]);
        }
        return 0;
    }

    int32_t disconnectLink()
    {
        hotplugMonitorEnabled = false;
        if (usb4Net) usb4Net->setLinkUp(false);
        IOSleep(20u);
        ensureLock();
        if (ringLock) IOLockLock(ringLock);
        if (tbip.peerLoggedIn && ctl && ctl->isStarted()) {
            uint16_t loLen = 0u;
            if (buildTbIpLogoutRequest(2ULL, 1u, xdom.localUuid, tbip.peerUuid,
                                       tbip.localCmdSeq++, txScratch, loLen)) {
                (void)ctl->sendRawPacket(7u, txScratch, loLen);
                IOLog("[x1e-usb4-r2] sent graceful TBIP LogoutReq len=%u\n", loLen);
            }
        }
        if (ringLock) IOLockUnlock(ringLock);
        IOSleep(40u);
        stopKeepaliveThread();
        if (txRingLock) IOLockLock(txRingLock);
        disableAllNhiIrq();
        if (dataRing && dataRing->isStarted()) dataRing->stop();
        if (txRingLock) IOLockUnlock(txRingLock);
        pauseAndResetRxQueue();
        detachDownstreamDevice(true);
        unpublishPeerXDomainPanel();
        setPanelPowerState(false);
        __atomic_store_n(&linkActive, false, __ATOMIC_RELEASE);
        pathsEnabled = false;
        tbipE2eActive = false;
        tbipPathsPending = false;
        localLoginSent = false;
        localLoginLastTxNs = 0ULL;
        localLoginRetries = 0u;
        bondWriteOk = 0u;
        bondArmTimeNs = 0ULL;
        activeBondReadyNs = 0ULL;
        activeBondTxNs = 0ULL;
        activeBondStage = 0u;
        activeBondRetries = 0u;
        bondTrainWaits = 0u;
        propReadLastTxNs = 0ULL;
        propReadRetries = 0u;
        tbip.reset();
        const int32_t rc = r1McuDisconnect(bus, boot);
        refreshLaneAndPeer(100u);
        bus.pollSmmuFaults();
        boot.step = (rc == 0) ? "disconnected" : "disconnect-failed";
        boot.err = rc;
        IOLog("[x1e-usb4-r2] MCU disconnect rc=%d mbox=%#x irqEn=%#x\n",
              rc, bus.rtr.va && routerReachable(bus, targetPort) ? bus.rtrRd(kRouterMcuCommand) : 0xFFFFFFFFu, mcuIrqReg[1]);
        return rc;
    }

    int32_t pollLink()
    {
        if (!ctl || !ctl->isStarted()) return -1;
        refreshLaneAndPeer(1000u);
        bus.pollSmmuFaults();
        return 0;
    }

    void shutdown()
    {
        stopKeepaliveThread();
        hotplugMonitorEnabled = false;
        retimerRetry = false;
        if (usb4Net) usb4Net->setLinkUp(false);
        ensureLock();
        if (txRingLock) IOLockLock(txRingLock);
        disableAllNhiIrq();
        if (dataRing) dataRing->stop(routerOnline());
        if (txRingLock) IOLockUnlock(txRingLock);
        pauseAndResetRxQueue();
        if (rxQueue) {
            IOFree(rxQueue, sizeof(RxDeliveryRing));
            rxQueue = nullptr;
        }
        __atomic_store_n(&linkActive, false, __ATOMIC_RELEASE);
        pathsEnabled = false;
        tbipE2eActive = false;
        tbipPathsPending = false;
        localLoginSent = false;
        localLoginLastTxNs = 0ULL;
        localLoginRetries = 0u;
        // A failed start can leave the control channel marked started even after
        // loss of the system clock. Disarm it before tearing down tunnel paths.
        const bool accessible = routerOnline();
        if (!accessible && ctl) ctl->stop(false);
        unpublishPanel(accessible);
        treeValid = false;
        if (boot.connected && routerOnline()) (void)r1McuDisconnect(bus, boot);
        if (ctl) ctl->stop(routerOnline());
        const uint32_t offMode = __atomic_load_n(&gUsb4OffMode, __ATOMIC_ACQUIRE);
        r1PowerOffPort(bus, targetPort, boot, offMode);
        peerValid = false;
        cs3Valid = false;
        bus.pollSmmuFaults();
        if (!claimPort(false)) IOLog("[x1e-usb4-r1] port=%u could not be returned to the display driver\n", targetPort);
        IOLog("[x1e-usb4-r1] shutdown port=%u mode=%#x done fsr=%#x gfsr=%#x phyBack=%d com=%#x typec=%#x\n", targetPort, offMode,
              bus.smmuFsr, bus.smmuGfsr, boot.restored,
              boot.restored < 0 ? 0u : bus.phyRd(kQmpComOff + kComPhyModeCtrl),
              boot.restored < 0 ? 0u : bus.phyRd(kQmpComOff + kComTypecCtrl));
    }

    void format(char *buf, size_t cap) const
    {
        const NhiRing0Stats st = ctl ? ctl->stats() : NhiRing0Stats{};
        char netName[16] = "-";
        if (usb4Net) usb4Net->interfaceName(netName, sizeof(netName));
        int pos = snprintf(buf, cap,
                 "r1 port=%u step=%s err=%d powered=%d phyOn=%d mcu=%d preset=%d conn=%d offMode=%#x dpResets=%u\n"
                 "r1 gdscr=%#x cfg=%#x caps=%#x pcs=%#x phyErr=%d rpmh=%#x mcuSt=%#x sh=%#x\n"
                 "r1 mCfg=%#x tCfg=%#x gpll=%#x sAxi=%#x bcm=%#x/%#x nc=%d\n"
                 "r1 presetCmd=%#x mbox=%#x connCmd=%#x/%#x irqEn=%#x\n"
                 "r1 smmu ready=%d slot=%u cb=%u fsr=%#x fault=%#x gfsr=%#x\n"
                 "r1 nhi tx=%u rx=%u hpAck=%u txXd=%u hp=%u xdr=%u xdp=%u to=%u err=%u tree=%d v=%#x d=%#x\n"
                 "r1 cs0..3=%08x %08x %08x %08x cs7..8=%08x %08x stress=%u/%u/%ums\n"
                 "r2 pan=%#x/%#x ps=%d(%02x.%02x.%02x>%02x.%02x.%02x) cs3=%d bond=%u\n"
                 "r2 l0=%08x/%08x l1=%08x/%08x cap=%u/%u shHdr=%08x %08x %08x\n"
                 "r2 xdom uReq=%u pReq=%u pChg=%u lsReq=%u lcReq=%u uRsp=%u pRsp=%u unk=%u crcE=%u\n"
                 "r2 peer=%d uuid=%08x-%08x-%08x-%08x pProps=%u pSamp=%08x %08x %08x %08x\n"
                 "r2 freq=%u:%08x %08x %08x %08x %08x %08x %08x %08x\n"
                 "r6 ip(in=%d/%d rxL=%u rxLR=%u rxSt=%u hop=%u path=%d:%s cs4=%#x/%#x cr=%u/%u cs5=%#x/%#x pErr=%u:%#x mac=%02x:%02x:%02x:%02x:%02x:%02x pMac=%02x:%02x:%02x:%02x:%02x:%02x)\n"
                 "r6 ring1(on=%d tx=%u rx=%u eth=%u et=%#x err=%u ovf=%u txFull=%u multi=%u trunc=%u descNc=%d bufNc=%d) net=%s(up=%d tx=%u/%u rx=%u csOk=%u)\n"
                 "r2 trace=%s\n",
                 targetPort, boot.step, boot.err, boot.powered ? 1 : 0, boot.phyOn ? 1 : 0,
                 boot.mcuRunning ? 1 : 0, boot.presetAcked ? 1 : 0, boot.connected ? 1 : 0,
                 __atomic_load_n(&gUsb4OffMode, __ATOMIC_ACQUIRE), dpRetimerResets,
                 boot.gdscr, boot.cfgGdscr, boot.hostCaps, boot.phyPcsStatus, boot.phyErr,
                 boot.rpmhVoteMask, boot.mcuStatus, boot.sharedOff,
                 boot.masterCfg, boot.tmuCfg, boot.gpllDiag, boot.usbSouthAxiCbcr,
                 bus.bcmFoundMask, bus.bcmVotedMask, bus.dmaNonCacheable ? 1 : 0,
                 boot.presetCmd, boot.presetMbox, boot.connectCmd, boot.connectMbox, mcuIrqReg[1],
                 bus.smmuReady ? 1 : 0, bus.smmuSlot, bus.smmuBank, bus.smmuFsr, bus.smmuFsr & kSmmuFaultMask, bus.smmuGfsr,
                 st.txCount, st.rxCount, st.txHpAck, st.txXdomain, st.rxHotplug, st.rxXdomainReq, st.rxXdomainResp,
                 st.timeouts, st.errors, treeValid ? 1 : 0, tree.root.vendor, tree.root.device,
                 lastCs[0], lastCs[1], lastCs[2], lastCs[3], lastCs[7], lastCs[8],
                 stressReads, stressErrors, stressMs,
                 panWord, panExt, ps8830Rc,
                 psBefore[0], psBefore[1], psBefore[2],
                 psAfter[0], psAfter[1], psAfter[2],
                 cs3Valid ? 1 : 0, bondWriteOk,
                 lane0Cs[0], lane0Cs[1], lane1Cs[0], lane1Cs[1],
                 unsigned(tree.lanes[2].capOff), unsigned(tree.lanes[3].capOff),
                 mcuSharedHdr[0], mcuSharedHdr[1], mcuSharedHdr[2],
                 xdom.rxUuidReq, xdom.rxPropReq, xdom.rxPropChanged, xdom.rxLinkStatReq,
                 xdom.rxLinkChgReq, xdom.rxUuidResp, xdom.rxPropResp, xdom.rxUnknown, xdom.rxCrcErr,
                 peerValid ? 1 : 0,
                 xdom.peerUuid[0], xdom.peerUuid[1], xdom.peerUuid[2], xdom.peerUuid[3],
                 xdom.peerPropTotal,
                 xdom.peerPropSample[0], xdom.peerPropSample[1], xdom.peerPropSample[2], xdom.peerPropSample[3],
                 xdom.firstReqLen,
                 xdom.firstReqWords[0], xdom.firstReqWords[1], xdom.firstReqWords[2], xdom.firstReqWords[3],
                 xdom.firstReqWords[4], xdom.firstReqWords[5], xdom.firstReqWords[6], xdom.firstReqWords[7],
                 tbip.peerLoggedIn ? 1 : 0, tbip.localLoggedIn ? 1 : 0,
                 tbip.rxLogin, tbip.rxLoginResp, tbip.rxStatus, tbip.peerTxHopId,
                 pathsEnabled ? 1 : 0, pathFailStep, adp1Cs4, adp2Cs4, unsigned(txPathCredits), unsigned(rxPathCredits),
                 adp1Cs5, adp2Cs5, st.lastErrPdf, st.lastErrWords[2],
                 localMac[0], localMac[1], localMac[2], localMac[3], localMac[4], localMac[5],
                 tbip.peerMac[0], tbip.peerMac[1], tbip.peerMac[2], tbip.peerMac[3], tbip.peerMac[4], tbip.peerMac[5],
                 (dataRing && dataRing->isStarted()) ? 1 : 0,
                 dataRing ? dataRing->stats().txPkts : 0u,
                 dataRing ? dataRing->stats().rxPkts : 0u,
                 dataRxEth, lastEthType,
                 dataRing ? dataRing->stats().rxDrops : 0u,
                 dataRing ? dataRing->stats().rxOverrun : 0u,
                 dataRing ? dataRing->stats().txFull : 0u,
                 dataRxMulti, dataRxTrunc,
                 bus.dataDescNonCacheable ? 1 : 0, bus.dataBufNonCacheable ? 1 : 0,
                 netName, (usb4Net && usb4Net->isLinkUp()) ? 1 : 0,
                 netTxOk, netTxDrop, netRxDelivered, usb4Net ? usb4Net->rxCsumTagged() : 0u,
                 traceBuf[0] ? traceBuf : "-");
        if (treeValid && pos > 0 && size_t(pos) < cap) {
            pos += snprintf(buf + pos, cap - size_t(pos), "r1 adps=");
            for (unsigned p = 1u; p <= tree.root.maxAdapter && p < 64u && size_t(pos) < cap; ++p) {
                const AdapterInfo &a = tree.root.adapters[p];
                if (a.type == 1u)
                    pos += snprintf(buf + pos, cap - size_t(pos), "%u:%#x(l=%x/%x) ", p, a.type, tree.lanes[p].cs0, tree.lanes[p].cs1);
                else
                    pos += snprintf(buf + pos, cap - size_t(pos), "%u:%#x ", p, a.type);
            }
            if (size_t(pos) < cap) pos += snprintf(buf + pos, cap - size_t(pos), "\n");
        }
        if (size_t(pos) < cap && (devRouterValid || devSummary[0] != '\0' || pcieTunnel.diag.err != 0 || nvmeBlock != nullptr || lastR3Snapshot[0] != '-')) {
            pos += snprintf(buf + pos, cap - size_t(pos),
                            "r3 ds=%d cr=%d sum=%s vid=%04x:%04x %s/%s %uG bond=%d pcie(path=%s step=%s err=%d ltssm=%#x lnkSta=%#x f48=%#x clkHalt=%#x devs=%u mps=%uB mrrs=%uB) nvme(%s bdf=%02x:%02x.%u bar0=%#llx link=G%ux%u q=%ux%u mdts=%u maxB=%u r=%llu/%lluM w=%llu/%lluM zc=%llu bc=%llu hmb=%u/%uKiB sc=%d minds=%u maxd=%u feat=ps:%#x,vwc:%#x/%u,apst:%#x,nq:%#x tm=%llu/%llu/%llu/%llu gap=%llu/%llu)\nlastR3=%s\n",
                            devRouterValid ? 1 : 0, devRouter.configReady ? 1 : 0,
                            devSummary[0] ? devSummary : "-",
                            devRouter.vendor, devRouter.device,
                            devRouter.vendorName, devRouter.deviceName, devLinkSpeedGbps, devRouter.bonded ? 1 : 0,
                            pciePathFailStep, pcieTunnel.diag.step, pcieTunnel.diag.err,
                            pcieTunnel.diag.ltssm, pcieTunnel.diag.rootLnkSta, pcieTunnel.diag.rootF48,
                            pcieTunnel.diag.clkHaltMask, pcieTunnel.diag.scanDevices,
                            128u << (pcieTunnel.diag.tunedMpsCode & 7u),
                            128u << (pcieTunnel.diag.tunedMrrsCode & 7u),
                            nvmeBlock ? nvmeBlock->fProduct : "-",
                            pcieTunnel.diag.nvme.bus, pcieTunnel.diag.nvme.dev, pcieTunnel.diag.nvme.fn,
                            static_cast<unsigned long long>(pcieTunnel.diag.nvme.bar0Phys),
                            unsigned(pcieTunnel.diag.nvme.pcieLinkSpeed), unsigned(pcieTunnel.diag.nvme.pcieLinkWidth),
                            nvmeBlock ? nvmeBlock->fNumQueues : 0u,
                            nvmeBlock ? nvmeBlock->fIoEntries : 0u,
                            nvmeBlock ? unsigned(nvmeBlock->fMdts) : 0u,
                            nvmeBlock ? nvmeBlock->fMaxCmdBlks : 0u,
                            nvmeBlock ? static_cast<unsigned long long>(nvmeBlock->fReadOps) : 0ULL,
                            nvmeBlock ? static_cast<unsigned long long>(nvmeBlock->fReadBytes >> 20) : 0ULL,
                            nvmeBlock ? static_cast<unsigned long long>(nvmeBlock->fWriteOps) : 0ULL,
                            nvmeBlock ? static_cast<unsigned long long>(nvmeBlock->fWriteBytes >> 20) : 0ULL,
                            nvmeBlock ? static_cast<unsigned long long>(nvmeBlock->fZeroCopyOps) : 0ULL,
                            nvmeBlock ? static_cast<unsigned long long>(nvmeBlock->fBounceOps) : 0ULL,
                            nvmeBlock ? unsigned(nvmeBlock->fHmbEnabled) : 0u,
                            nvmeBlock ? (nvmeBlock->fHmbEnabled ? nvmeBlock->fHmbPages * 4u : nvmeBlock->fHmpre * 4u) : 0u,
                            nvmeBlock ? int(nvmeBlock->fHmbLastSc) : 0,
                            nvmeBlock ? nvmeBlock->fHmminds : 0u,
                            nvmeBlock ? unsigned(nvmeBlock->fHmmaxd) : 0u,
                            nvmeBlock ? nvmeBlock->fFeat[0] : 0u,
                            nvmeBlock ? nvmeBlock->fFeat[1] : 0u,
                            nvmeBlock ? unsigned(nvmeBlock->fVwcPresent) : 0u,
                            nvmeBlock ? nvmeBlock->fFeat[2] : 0u,
                            nvmeBlock ? nvmeBlock->fFeat[3] : 0u,
                            nvmeBlock ? (unsigned long long)nvmeBlock->fTmN : 0ULL,
                            nvmeBlock ? (unsigned long long)(nvmeBlock->fTmPrepNs / 1000ULL) : 0ULL,
                            nvmeBlock ? (unsigned long long)(nvmeBlock->fTmDevNs / 1000ULL) : 0ULL,
                            nvmeBlock ? (unsigned long long)(nvmeBlock->fTmCplNs / 1000ULL) : 0ULL,
                            nvmeBlock ? (unsigned long long)nvmeBlock->fTmGapN : 0ULL,
                            nvmeBlock ? (unsigned long long)(nvmeBlock->fTmGapNs / 1000ULL) : 0ULL,
                            lastR3Snapshot);
            if (size_t(pos) < cap && pcieTunnel.diag.nodeCount > 0u) {
                pos += snprintf(buf + pos, cap - size_t(pos), "r3 pciePipe=%#x->%#x pcieCaps=",
                                pcieTunnel.diag.pipeRcgPre, pcieTunnel.diag.pipeRcgPost);
                for (uint8_t i = 0u; i < pcieTunnel.diag.nodeCount && size_t(pos) < cap; ++i) {
                    const auto &nd = pcieTunnel.diag.nodes[i];
                    pos += snprintf(buf + pos, cap - size_t(pos),
                                    "%02x:%02x.%u(c=%#x,dc=%#x,ctl=%#x->%#x) ",
                                    nd.bus, nd.dev, nd.fn, unsigned(nd.cap), nd.devCap,
                                    unsigned(nd.preCtl), unsigned(nd.postCtl));
                }
                if (size_t(pos) < cap) pos += snprintf(buf + pos, cap - size_t(pos), "\n");
            }
        }
    }

    int formatLiveR6(char *buf, size_t cap) const
    {
        char netName[16] = "-";
        if (usb4Net) usb4Net->interfaceName(netName, sizeof(netName));
        const NhiDataRingStats ds = dataRing ? dataRing->stats() : NhiDataRingStats{};
        return snprintf(buf, cap,
                        "r6 p%u live mode=%s l0=%08x spd=%uG cr=%u/%u qFull=%u peerPanel=%d ds=%d hp=%u/%u irq=%d/%llu(e=%u,fb=%d) pcs=%#x/%#x eq=%#x rev=%d pVen=%s pDev=%s net=%s(up=%d tx=%u/%u rx=%u csOk=%u tso=%u/%u) ring1(on=%d tx=%u rx=%u eth=%u drop=%u crc=%u ovf=%u txFull=%u multi=%u reasm=%u/%u trunc=%u e2e=%d) frag=%u\n",
                        targetPort,
                        negotiatedModeLabel, lane0Cs[1], lastBondSpeedGbps,
                        unsigned(txPathCredits), unsigned(rxPathCredits), rxQueueFull,
                        xdomPanelPublished ? 1 : 0, devPanelPublished ? 1 : 0, hotplugDisconnects, hotplugReconnects,
                        __atomic_load_n(&irqAttached, __ATOMIC_ACQUIRE) ? 1 : 0,
                        static_cast<unsigned long long>(__atomic_load_n(&irqCount, __ATOMIC_RELAXED)),
                        __atomic_load_n(&irqEmpty, __ATOMIC_RELAXED),
                        __atomic_load_n(&irqStormFallback, __ATOMIC_ACQUIRE) ? 1 : 0,
                        portCs18, portCs19, unsigned(boot.rxEqUsed), boot.phyReverse ? 1 : 0,
                        xdom.peerInfo.vendorName[0] ? xdom.peerInfo.vendorName : "-",
                        xdom.peerInfo.deviceName[0] ? xdom.peerInfo.deviceName : "-",
                        netName, (usb4Net && usb4Net->isLinkUp()) ? 1 : 0,
                        netTxOk, netTxDrop, netRxDelivered, usb4Net ? usb4Net->rxCsumTagged() : 0u, netTxTso, netTxMultiFrags,
                        (dataRing && dataRing->isStarted()) ? 1 : 0,
                        ds.txPkts, ds.rxPkts, dataRxEth, ds.rxDrops, ds.rxCrcErr, ds.rxOverrun, ds.txFull,
                        dataRxMulti, reasmOk, reasmDrop, dataRxTrunc,
                        (dataRing && dataRing->e2eEnabled()) ? 1 : 0, unsigned(txFragPayload));
    }
};

} // namespace x1e_usb4_r1
