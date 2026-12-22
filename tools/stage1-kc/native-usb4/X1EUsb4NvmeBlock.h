/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4NvmeBlock.h: 高性能、4 队列并行真异步、单锁快路径、可热插拔、零拷贝 PRP 外置雷电/USB4 NVMe 块设备驱动。
 * 基于 NVMe Base Specification 与 Apple IOStorageFamily 头文件净室实现。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

static constexpr uint32_t kTbNvmeMaxQueues     = 4u; // SN570 提供 16 对；2026-12-21 实测 8 对与 4 对吞吐相同
static constexpr uint32_t kTbNvmeIoEntriesPerQ = 128u;
static constexpr uint32_t kTbNvmeMaxSlots      = 64u;
static constexpr uint32_t kTbNvmeMaxReqs       = 64u;
static constexpr uint32_t kTbNvmeMaxReqCmds    = 32u; // 16 MiB 请求按 512 KiB 拆时为 32 条
static constexpr uint64_t kTbNvmeMaxXferBytes  = 16ULL << 20; // 上报给 IOBlockStorageDriver 的单请求上限
static constexpr uint32_t kTbNvmeReadXferMiB   = 2u;
static constexpr uint32_t kTbNvmeWriteXferMiB  = 1u;

// 纯函数：计算单命令最大传输块数（供宿主机单测复用）
inline uint32_t calcNvmeMaxCmdBlks(uint8_t mdts, uint32_t capMpsMinBytes, uint64_t blockSize,
                                   uint32_t maxPrpPages = 256u)
{
    if (blockSize == 0u || maxPrpPages == 0u) return 1u;
    uint64_t maxBytes = uint64_t(maxPrpPages) * 4096ULL;
    if (mdts != 0u && mdts < 20u) {
        const uint64_t mdtsBytes = (capMpsMinBytes > 0u ? uint64_t(capMpsMinBytes) : 4096ULL) << mdts;
        if (mdtsBytes < maxBytes) maxBytes = mdtsBytes;
    }
    if (maxBytes < blockSize) return 1u;
    return uint32_t(maxBytes / blockSize);
}

// 纯函数：给定首尾物理页，计算 PRP 页面数量
inline uint32_t calcNvmePrpPageCount(uint64_t firstPagePa, uint64_t byteLen, uint32_t pageOff)
{
    (void)firstPagePa;
    if (byteLen == 0u) return 0u;
    return uint32_t((uint64_t(pageOff) + byteLen + 4095ULL) / 4096ULL);
}

// 纯 C++17 O(1) 槽位与请求池（带防重复释放位图，供宿主机 ASan/UBSan 单测）
struct NvmeSlotPool {
    uint32_t maxSlots = 0u;
    uint32_t maxReqs = 0u;
    uint32_t freeSlotTop = 0u;
    uint32_t freeReqTop = 0u;
    uint16_t freeSlots[kTbNvmeMaxSlots] = {};
    uint16_t freeReqs[kTbNvmeMaxReqs] = {};
    uint8_t  slotUsed[kTbNvmeMaxSlots] = {};
    uint8_t  reqUsed[kTbNvmeMaxReqs] = {};

    void init(uint32_t nSlots, uint32_t nReqs)
    {
        maxSlots = (nSlots > kTbNvmeMaxSlots) ? kTbNvmeMaxSlots : nSlots;
        maxReqs  = (nReqs  > kTbNvmeMaxReqs)  ? kTbNvmeMaxReqs  : nReqs;
        freeSlotTop = maxSlots;
        freeReqTop = maxReqs;
        for (uint32_t i = 0u; i < maxSlots; ++i) {
            freeSlots[i] = uint16_t(maxSlots - 1u - i);
            slotUsed[i] = 0u;
        }
        for (uint32_t i = 0u; i < maxReqs; ++i) {
            freeReqs[i] = uint16_t(maxReqs - 1u - i);
            reqUsed[i] = 0u;
        }
    }

    uint32_t availableSlots() const { return freeSlotTop; }
    uint32_t availableReqs()  const { return freeReqTop; }
    uint32_t inFlightSlots()  const { return maxSlots - freeSlotTop; }

    int allocSlot()
    {
        if (freeSlotTop == 0u) return -1;
        const uint16_t id = freeSlots[--freeSlotTop];
        slotUsed[id] = 1u;
        return int(id);
    }

    bool freeSlot(int id)
    {
        if (id < 0 || uint32_t(id) >= maxSlots || slotUsed[id] == 0u) return false;
        slotUsed[id] = 0u;
        freeSlots[freeSlotTop++] = uint16_t(id);
        return true;
    }

    int allocReq()
    {
        if (freeReqTop == 0u) return -1;
        const uint16_t id = freeReqs[--freeReqTop];
        reqUsed[id] = 1u;
        return int(id);
    }

    bool freeReq(int id)
    {
        if (id < 0 || uint32_t(id) >= maxReqs || reqUsed[id] == 0u) return false;
        reqUsed[id] = 0u;
        freeReqs[freeReqTop++] = uint16_t(id);
        return true;
    }
};

#ifdef X1E_USB4_KERNEL

#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include "../native-display/X1EPlatformShared.h" // x1eNoteStorageIo：告诉 gov=3 调频器有存储 I/O
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>

extern "C" {
void thread_set_thread_name(thread_t th, const char *name);
}

namespace x1e_usb4_r1 {

static constexpr uint32_t kTbNvmeCap  = 0x00u;
static constexpr uint32_t kTbNvmeCc   = 0x14u;
static constexpr uint32_t kTbNvmeCsts = 0x1Cu;
static constexpr uint32_t kTbNvmeAqa  = 0x24u;
static constexpr uint32_t kTbNvmeAsq  = 0x28u;
static constexpr uint32_t kTbNvmeAcq  = 0x30u;
static constexpr uint32_t kTbNvmeCstsRdy = 1u;
static constexpr uint32_t kTbNvmeCstsCfs = 2u;

static constexpr uint32_t kTbNvmeAdminEntries = 16u;
static constexpr uint32_t kTbNvmeMaxPrpPages  = 256u;  // 256 * 4 KiB = 1 MiB / 命令
static constexpr uint32_t kTbNvmePageSize     = 4096u;
static constexpr uint32_t kTbNvmeBounceBytes  = 1024u * 1024u; // 1 MiB 回退缓冲

struct TbNvmeSqe {
    uint32_t cdw0;
    uint32_t nsid;
    uint32_t cdw2, cdw3;
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
static_assert(sizeof(TbNvmeSqe) == 64u, "TbNvmeSqe");

struct TbNvmeCqe {
    uint32_t dw0, dw1;
    uint16_t sqhd, sqid;
    uint16_t cid, status;
};
static_assert(sizeof(TbNvmeCqe) == 16u, "TbNvmeCqe");

struct TbNvmeDma {
    IOBufferMemoryDescriptor *md = nullptr;
    uint8_t *va = nullptr;
    uint64_t pa = 0ULL;
    IOByteCount size = 0u;

    bool alloc(IOByteCount bytes)
    {
        md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
            bytes, 0x0000FFFFFFFFF000ULL);
        if (!md) return false;
        va = static_cast<uint8_t *>(md->getBytesNoCopy());
        IOByteCount segLen = 0u;
        pa = md->getPhysicalSegment(0u, &segLen, kIOMemoryMapperNone);
        if (!va || !pa || segLen < bytes) {
            release();
            return false;
        }
        size = bytes;
        bzero(va, bytes);
        IOFlushProcessorCache(kernel_task, reinterpret_cast<IOVirtualAddress>(va), bytes);
        return true;
    }

    void release()
    {
        if (md) { md->release(); md = nullptr; }
        va = nullptr;
        pa = 0ULL;
        size = 0u;
    }
};

// NVMe Host Memory Buffer（按 NVMe 1.4 规范 §5.21.1.13 Set Features FID 0x0D 与 Identify Controller
// HMPRE/HMMIN/HMMINDS/HMMAXD 字段自写）。SN570 等 DRAM-less 盘靠 HMB 缓存 FTL 映射表。
// 全局只分配一次、永不释放：盘可能在我们确认关闭 HMB 之前仍在 DMA，释放后复用会写坏内存。
// 每次挂载 initController() 先 CC.EN=0 复位控制器（规范要求复位即关闭 HMB），之后可安全复用。
static constexpr uint32_t kTbNvmeHmbMaxChunks  = 256u; // 一页描述符表 = 256 x 16 B
static constexpr uint32_t kTbNvmeHmbChunkBytes = 2u * 1024u * 1024u;
struct TbNvmeHmbPool {
    TbNvmeDma chunks[kTbNvmeHmbMaxChunks];
    TbNvmeDma desc;
    uint32_t nChunks = 0u;
    volatile uint32_t owner = 0u; // 0 = 空闲；非 0 = 某个盘实例持有
};
inline TbNvmeHmbPool gTbNvmeHmb;

struct TbNvmeQueue {
    TbNvmeDma sq{}, cq{};
    uint32_t entries = 0u;
    uint32_t tail = 0u;
    uint32_t head = 0u;
    uint16_t phase = 1u;
    uint16_t qid = 0u;
    uint16_t nextCid = 1u;

    void release()
    {
        sq.release();
        cq.release();
    }
};

inline void tbNvmeTrimStr(char *dst, size_t cap, const uint8_t *src, size_t n)
{
    while (n > 0u && (src[n - 1u] == ' ' || src[n - 1u] == 0u)) --n;
    if (n >= cap) n = cap - 1u;
    for (size_t i = 0u; i < n; ++i)
        dst[i] = (src[i] >= 0x20u && src[i] < 0x7Fu) ? char(src[i]) : '?';
    dst[n] = '\0';
}

inline void tbNvmeCleanCache(const void *ptr, size_t len)
{
    const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63u);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + len + 63u) & ~uintptr_t(63u);
    for (uintptr_t p = start; p < end; p += 64u)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

inline void tbNvmeInvCache(const void *ptr, size_t len)
{
    const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63u);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + len + 63u) & ~uintptr_t(63u);
    for (uintptr_t p = start; p < end; p += 64u)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

inline uint64_t tbNvmeNowNs()
{
    uint64_t up = 0ULL, ns = 0ULL;
    clock_get_uptime(&up);
    absolutetime_to_nanoseconds(up, &ns);
    return ns;
}

// 多命令请求逐个时间戳环（ns，clock_get_uptime 域，与用户态 mach_absolute_time 同源），
// 用来和用户态 pread 前后时间戳对齐，拆分单流请求之间的间隙。只读诊断，不影响 I/O。
struct TbNvmeTmRec {
    uint64_t entry;   // 进入 doAsyncReadWrite
    uint64_t prep;    // buffer->prepare() 返回
    uint64_t db;      // 第一次敲门铃（设备开始工作）
    uint64_t done;    // 收到最后一条 CQE
    uint64_t cb0;     // buffer->complete() 前
    uint64_t cb1;     // IOStorage::complete() 前
    uint64_t end;     // IOStorage::complete() 返回
    uint32_t bytes;
    uint32_t cmds;
};
static constexpr uint32_t kTbNvmeTmRing = 64u;
// 首次写 "reset" 时由 sysctl 分配（不放静态 __DATA：KC 里 native kext 的数据段空隙有限），分配后永不释放
inline TbNvmeTmRec *volatile gTbNvmeTmRing = nullptr;
inline volatile uint32_t gTbNvmeTmIdx = 0u;
// 1 = 第一条命令的 PRP 一建好就先敲门铃，其余命令边建边批量提交（与准备工作重叠）；0 = 全部建好再一次提交
inline volatile uint32_t gTbNvmeEarlySubmit = 1u;

} // namespace x1e_usb4_r1

class X1EUsb4NvmeBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(X1EUsb4NvmeBlock)

public:
    uint64_t fBar0Phys = 0ULL;
    uint32_t fBar0Size = 0x4000u;
    volatile uint8_t fDisconnected = 0u;
    mutable volatile uint32_t fMmioUsers = 0u;
    volatile uint8_t fEjected = 0u;
    volatile uint64_t fReadOps = 0ULL;
    volatile uint64_t fWriteOps = 0ULL;
    volatile uint64_t fReadBytes = 0ULL;
    volatile uint64_t fWriteBytes = 0ULL;
    volatile uint64_t fZeroCopyOps = 0ULL;
    volatile uint64_t fBounceOps = 0ULL;
    uint64_t fBlocks = 0ULL;
    uint64_t fBlockSize = 512ULL;
    uint32_t fMaxCmdBlks = 256u;   // 当前每条命令上限（可运行时调小，见 setMaxCmdKiB）
    uint32_t fMaxCmdBlksHw = 256u; // MDTS/PRP 决定的硬上限
    uint32_t fNumQueues = 0u;
    uint32_t fIoEntries = 0u;
    uint32_t fMaxSlotsPerQ = 0u;
    uint8_t  fMdts = 0u;
    uint32_t fHmpre = 0u;   // Identify HMPRE（4 KiB 单位）
    uint32_t fHmmin = 0u;   // Identify HMMIN（4 KiB 单位）
    uint32_t fHmminds = 0u; // Identify HMMINDS（4 KiB 单位，0 = 不限）
    uint16_t fHmmaxd = 0u;  // Identify HMMAXD（0 = 不限）
    volatile uint8_t fHmbEnabled = 0u;
    bool     fHmbOwner = false;
    uint32_t fHmbPages = 0u;
    int32_t  fHmbLastSc = 0;
    bool     fCoherentIoQueues = true; // X1E PCI0/1/2 IORT COHACC Override=1
    char fVendor[24] = "USB4";
    char fProduct[48] = "Thunderbolt NVMe SSD";
    char fRevision[16] = "1.0";

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    void markDisconnected();
    bool quiesceMmio(); // 断连并等所有 MMIO / 收割线程退出；返回 true 后可安全复位 PCIe 控制器
    int setHmb(bool enable, uint32_t capMiB = 128u);
    // 运行时调每条 NVMe 命令的大小（KiB，不超过 MDTS），单流时用更多、更小的命令换 SSD 内部并行度
    int setMaxCmdKiB(uint32_t kib)
    {
        if (kib == 0u || fBlockSize == 0u) return -22;
        uint64_t blks = (uint64_t(kib) * 1024ULL) / fBlockSize;
        if (blks == 0u) blks = 1u;
        if (blks > fMaxCmdBlksHw) blks = fMaxCmdBlksHw;
        // 一个最大请求拆出的命令数不能超过 kTbNvmeMaxReqCmds（否则整请求落到 bounce 慢路径）
        const uint64_t minBlks = (kTbNvmeMaxXferBytes / fBlockSize + kTbNvmeMaxReqCmds - 1u) / kTbNvmeMaxReqCmds;
        if (blks < minBlks) blks = minBlks;
        __atomic_store_n(&fMaxCmdBlks, uint32_t(blks), __ATOMIC_RELEASE);
        IOLog("[x1e-usb4-nvme] max cmd size -> %llu KiB\n", (unsigned long long)(blks * fBlockSize / 1024u));
        return 0;
    }
    // 上报给上层的单请求上限，读写分开；文件系统在挂载时读取，改后需重新挂载才生效。
    // 小上限让 XNU cluster 直写把一次 write() 拆成多个异步请求，钉页 / 解钉页与盘传输重叠；
    // 大上限让不重叠的裸设备读（physio 逐片同步）少留片间间隙。
    int setMaxXferMiB(bool write, uint32_t mib)
    {
        if (fBlockSize == 0u) return -22;
        uint64_t xfer = uint64_t(kTbNvmeMaxReqCmds) * uint64_t(fMaxCmdBlksHw) * fBlockSize;
        if (xfer > kTbNvmeMaxXferBytes) xfer = kTbNvmeMaxXferBytes;
        if (xfer > (uint64_t(mib) << 20)) xfer = uint64_t(mib) << 20;
        if (xfer < (1ULL << 20)) xfer = 1ULL << 20;
        setProperty(write ? kIOMaximumBlockCountWriteKey : kIOMaximumBlockCountReadKey, xfer / fBlockSize, 64);
        setProperty(write ? kIOMaximumByteCountWriteKey : kIOMaximumByteCountReadKey, xfer, 64);
        setProperty(write ? kIOMaximumSegmentCountWriteKey : kIOMaximumSegmentCountReadKey, xfer / 4096ULL, 64);
        setProperty(write ? kIOMaximumSegmentByteCountWriteKey : kIOMaximumSegmentByteCountReadKey, xfer, 64);
        return 0;
    }
    // 只读查询 Get Features：FID 0x02 电源状态、0x06 易失写缓存、0x0C APST、0x07 队列数；结果存 fFeat[]
    int queryFeatures();
    int setVolatileWriteCache(bool enable);
    // 多命令请求计时（ns 累加），用于拆分单流间隙：prep=入口→门铃，dev=门铃→最后一条 CQE，cpl=回调耗时，gap=上个请求回调结束→下个请求进入
    volatile uint64_t fTmN = 0ULL, fTmPrepNs = 0ULL, fTmDevNs = 0ULL, fTmCplNs = 0ULL, fTmGapNs = 0ULL, fTmGapN = 0ULL;
    volatile uint64_t fTmLastEndNs = 0ULL;
    uint32_t fFeat[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint8_t  fVwcPresent = 0u; // Identify VWC bit0

    bool isDisconnected() const
    {
        return __atomic_load_n(&fDisconnected, __ATOMIC_ACQUIRE) != 0u;
    }

    IOReturn doEjectMedia() override;
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 max) const override
    {
        if (capacities && max > 0u) capacities[0] = fBlocks * fBlockSize;
        return 1u;
    }
    char *getVendorString() override { return fVendor; }
    char *getProductString() override { return fProduct; }
    char *getRevisionString() override { return fRevision; }
    char *getAdditionalDeviceInfoString() override { return fInfo; }
    IOReturn reportBlockSize(UInt64 *size) override { *size = fBlockSize; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *ejectable) override { *ejectable = true; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *block) override
    {
        *block = (fBlocks > 0u) ? (fBlocks - 1ULL) : 0ULL;
        return kIOReturnSuccess;
    }
    IOReturn reportMediaState(bool *present, bool *changed) override
    {
        const bool alive = !isDisconnected() && (__atomic_load_n(&fEjected, __ATOMIC_ACQUIRE) == 0u);
        *present = alive;
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *removable) override { *removable = true; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *protect) override { *protect = false; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = true; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnSuccess; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

private:
    struct AsyncReq {
        IOMemoryDescriptor *buffer = nullptr;
        IOStorageCompletion completion{};
        IOByteCount totalBytes = 0u;
        uint32_t remainingCmds = 0u;
        uint32_t totalCmds = 0u;
        IOReturn firstErr = kIOReturnSuccess;
        bool write = false;
        bool inUse = false;
        uint64_t t0Ns = 0ULL;   // 进入 doAsyncReadWrite
        uint64_t tDbNs = 0ULL;  // 第一次敲门铃
        uint64_t tPrepNs = 0ULL; // buffer->prepare() 返回
    };

    struct CmdSlot {
        int16_t reqIdx = -1;
        bool inFlight = false;
        bool isSync = false;
        volatile uint8_t syncDone = 0u;
        int32_t syncStatus = 0;
        uint64_t submitNs = 0ULL;
    };

    struct DoneItem {
        IOMemoryDescriptor *buffer = nullptr;
        IOStorageCompletion completion{};
        IOReturn status = kIOReturnSuccess;
        IOByteCount actualBytes = 0u;
        uint32_t cmdCount = 0u;
        bool write = false;
        uint64_t t0Ns = 0ULL, tDbNs = 0ULL, tDoneNs = 0ULL, tPrepNs = 0ULL;
    };

    struct IoQueueCtx {
        X1EUsb4NvmeBlock *owner = nullptr;
        uint32_t qIdx = 0u;
        x1e_usb4_r1::TbNvmeQueue hw{};
        x1e_usb4_r1::TbNvmeDma prpPool{};
        IOLock *lock = nullptr;
        NvmeSlotPool pool{};
        AsyncReq reqs[kTbNvmeMaxReqs]{};
        CmdSlot slots[kTbNvmeMaxSlots]{};
        volatile uint32_t inFlight = 0u;
        uint32_t slotWaiters = 0u;
        volatile uint8_t reaperRun = 0u;
        volatile uint8_t reaperExited = 1u;
        volatile uint8_t reaperSleeping = 0u;
        uint32_t wakeEvent = 0u;
        uint32_t slotWaitEvent = 0u;
        uint32_t syncWaitEvent = 0u;
    };

    IOMemoryDescriptor *fBarMd = nullptr;
    IOMemoryMap *fBarMap = nullptr;
    volatile uint8_t *fBarVa = nullptr;
    uint32_t fDstrd = 0u;
    uint32_t fTimeoutMs = 5000u;
    uint32_t fNsid = 1u;
    x1e_usb4_r1::TbNvmeQueue fAdmin{};
    x1e_usb4_r1::TbNvmeDma fBounce{};
    IoQueueCtx *fQueues = nullptr; // 堆分配 kTbNvmeMaxQueues 个独立队列上下文
    IOLock *fBounceLock = nullptr;
    IOLock *fAdminLock = nullptr; // 运行时 Admin 命令（HMB 开关）与初始化串行
    volatile uint32_t fNextQueue = 0u;
    bool fUseZeroCopy = true;
    char fInfo[4] = "";

    static inline void wakeReaper(IoQueueCtx &q)
    {
        if (__atomic_load_n(&q.reaperSleeping, __ATOMIC_ACQUIRE) != 0u)
            thread_wakeup(reinterpret_cast<event_t>(&q.wakeEvent));
    }

    // MMIO 门：先登记再查断连标志（均 seq_cst），与 quiesceMmio() 的“先置断连再等登记归零”配对，
    // 保证 PCIe 控制器复位之后不会再有任何线程碰 BAR
    struct MmioGate {
        const X1EUsb4NvmeBlock *o;
        bool ok;
        explicit MmioGate(const X1EUsb4NvmeBlock *self) : o(self)
        {
            __atomic_add_fetch(&o->fMmioUsers, 1u, __ATOMIC_SEQ_CST);
            ok = o->fBarVa && __atomic_load_n(&o->fDisconnected, __ATOMIC_SEQ_CST) == 0u;
        }
        ~MmioGate() { __atomic_sub_fetch(&o->fMmioUsers, 1u, __ATOMIC_SEQ_CST); }
    };
    uint32_t r32(uint32_t off) const
    {
        const MmioGate g(this);
        if (!g.ok) return 0xFFFFFFFFu;
        const uint32_t v = *reinterpret_cast<volatile uint32_t *>(fBarVa + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    uint64_t r64(uint32_t off) const
    {
        return uint64_t(r32(off)) | (uint64_t(r32(off + 4u)) << 32);
    }
    void w32(uint32_t off, uint32_t v) const
    {
        const MmioGate g(this);
        if (!g.ok) return;
        __asm__ volatile("dsb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(fBarVa + off) = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    // 高速 Doorbell 写：ARM64 Device-nGnRnE 映射保证 MMIO 保序，无需写后 dsb sy 全局停顿
    void w32Db(uint32_t off, uint32_t v) const
    {
        const MmioGate g(this);
        if (!g.ok) return;
        __asm__ volatile("dsb oshst" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(fBarVa + off) = v;
    }
    void w64(uint32_t off, uint64_t v) const
    {
        w32(off, uint32_t(v & 0xFFFFFFFFULL));
        w32(off + 4u, uint32_t(v >> 32));
    }
    uint32_t dbOff(uint16_t qid, bool cq) const
    {
        return 0x1000u + (2u * qid + (cq ? 1u : 0u)) * (4u << fDstrd);
    }

    bool waitReady(bool ready)
    {
        for (uint32_t ms = 0u; ms <= fTimeoutMs; ++ms) {
            if (isDisconnected()) return false;
            const uint32_t csts = r32(x1e_usb4_r1::kTbNvmeCsts);
            if (csts == 0xFFFFFFFFu || (csts & x1e_usb4_r1::kTbNvmeCstsCfs) != 0u) return false;
            if (((csts & x1e_usb4_r1::kTbNvmeCstsRdy) != 0u) == ready) return true;
            IODelay(1000u);
        }
        return false;
    }

    int submitAdmin(x1e_usb4_r1::TbNvmeSqe cmd, uint32_t *dw0Out = nullptr)
    {
        using namespace x1e_usb4_r1;
        if (isDisconnected()) return -1;
        const uint16_t cid = fAdmin.nextCid++;
        cmd.cdw0 |= (uint32_t(cid) << 16);
        auto *sq = reinterpret_cast<TbNvmeSqe *>(fAdmin.sq.va);
        sq[fAdmin.tail] = cmd;
        tbNvmeCleanCache(&sq[fAdmin.tail], sizeof(TbNvmeSqe));
        fAdmin.tail = (fAdmin.tail + 1u) % fAdmin.entries;
        w32(dbOff(fAdmin.qid, false), fAdmin.tail);

        auto *cq = reinterpret_cast<volatile TbNvmeCqe *>(fAdmin.cq.va);
        for (uint32_t us = 0u; us < 5000000u; ) {
            if (isDisconnected()) return -1;
            tbNvmeInvCache(const_cast<TbNvmeCqe *>(&cq[fAdmin.head]), sizeof(TbNvmeCqe));
            const uint16_t st = cq[fAdmin.head].status;
            if ((st & 1u) == fAdmin.phase) {
                if (dw0Out) *dw0Out = cq[fAdmin.head].dw0;
                fAdmin.head = (fAdmin.head + 1u) % fAdmin.entries;
                if (fAdmin.head == 0u) fAdmin.phase ^= 1u;
                w32(dbOff(fAdmin.qid, true), fAdmin.head);
                return (st >> 1) & 0x7FFFu;
            }
            const uint32_t step = (us < 200u) ? 1u : 10u;
            IODelay(step);
            us += step;
            if ((us & 0x3FFFu) == 0u && r32(kTbNvmeCsts) == 0xFFFFFFFFu) return -1;
        }
        return -2;
    }

    int submitSyncIo(IoQueueCtx &q, x1e_usb4_r1::TbNvmeSqe cmd)
    {
        using namespace x1e_usb4_r1;
        if (isDisconnected() || !q.lock) return -1;
        int slot = -1;
        IOLockLock(q.lock);
        while (!isDisconnected() && q.pool.availableSlots() == 0u) {
            q.slotWaiters++;
            uint64_t deadline = 0ULL;
            clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
            (void)IOLockSleepDeadline(q.lock, &q.slotWaitEvent, deadline, THREAD_UNINT);
            q.slotWaiters--;
        }
        if (isDisconnected() || (slot = q.pool.allocSlot()) < 0) {
            IOLockUnlock(q.lock);
            return -1;
        }
        q.slots[slot].reqIdx = -1;
        q.slots[slot].inFlight = true;
        q.slots[slot].isSync = true;
        q.slots[slot].syncDone = 0u;
        q.slots[slot].syncStatus = -1;
        q.slots[slot].submitNs = tbNvmeNowNs();

        cmd.cdw0 = (cmd.cdw0 & 0x0000FFFFu) | (uint32_t(slot) << 16);
        auto *sq = reinterpret_cast<TbNvmeSqe *>(q.hw.sq.va);
        sq[q.hw.tail] = cmd;
        if (!fCoherentIoQueues) tbNvmeCleanCache(&sq[q.hw.tail], sizeof(TbNvmeSqe));
        q.hw.tail = (q.hw.tail + 1u) % q.hw.entries;
        __atomic_add_fetch(&q.inFlight, 1u, __ATOMIC_RELEASE);
        w32Db(dbOff(q.hw.qid, false), q.hw.tail);
        IOLockUnlock(q.lock);
        wakeReaper(q);

        IOLockLock(q.lock);
        while (!q.slots[slot].syncDone && !isDisconnected()) {
            uint64_t deadline = 0ULL;
            clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
            (void)IOLockSleepDeadline(q.lock, &q.syncWaitEvent, deadline, THREAD_UNINT);
        }
        const int st = q.slots[slot].syncDone ? q.slots[slot].syncStatus : -1;
        q.slots[slot].isSync = false;
        q.slots[slot].syncDone = 0u;
        (void)q.pool.freeSlot(slot);
        if (q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
        IOLockUnlock(q.lock);
        return st;
    }

    static void cqReaperEntry(void *arg, wait_result_t)
    {
        auto *q = static_cast<IoQueueCtx *>(arg);
        char tname[24];
        snprintf(tname, sizeof(tname), "x1e-usb4-nvme-cq%u", q->qIdx);
        thread_set_thread_name(current_thread(), tname);
        q->owner->cqReaperLoop(*q);
        __atomic_store_n(&q->reaperExited, 1u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
    }

    void completeDoneBatch(const DoneItem *items, uint32_t count)
    {
        for (uint32_t i = 0u; i < count; ++i) {
            const DoneItem &it = items[i];
            if (it.status == kIOReturnSuccess) {
                if (it.write) {
                    __atomic_add_fetch(&fWriteOps, 1ULL, __ATOMIC_RELAXED);
                    __atomic_add_fetch(&fWriteBytes, it.actualBytes, __ATOMIC_RELAXED);
                } else {
                    __atomic_add_fetch(&fReadOps, 1ULL, __ATOMIC_RELAXED);
                    __atomic_add_fetch(&fReadBytes, it.actualBytes, __ATOMIC_RELAXED);
                }
                if (it.cmdCount > 0u)
                    __atomic_add_fetch(&fZeroCopyOps, it.cmdCount, __ATOMIC_RELAXED);
            }
            const uint64_t cb0 = x1e_usb4_r1::tbNvmeNowNs();
            if (it.buffer) {
                it.buffer->complete();
                it.buffer->release();
            }
            const uint64_t cb1 = x1e_usb4_r1::tbNvmeNowNs();
            IOStorageCompletion c = it.completion;
            IOStorage::complete(&c, it.status, (it.status == kIOReturnSuccess) ? it.actualBytes : 0u);
            if (it.cmdCount >= 2u && it.t0Ns != 0ULL && it.tDbNs >= it.t0Ns && it.tDoneNs >= it.tDbNs) {
                const uint64_t end = x1e_usb4_r1::tbNvmeNowNs();
                if (x1e_usb4_r1::TbNvmeTmRec *ring = __atomic_load_n(&x1e_usb4_r1::gTbNvmeTmRing, __ATOMIC_ACQUIRE)) {
                    const uint32_t ri = __atomic_fetch_add(&x1e_usb4_r1::gTbNvmeTmIdx, 1u, __ATOMIC_RELAXED) % x1e_usb4_r1::kTbNvmeTmRing;
                    ring[ri] = x1e_usb4_r1::TbNvmeTmRec{ it.t0Ns, it.tPrepNs, it.tDbNs, it.tDoneNs, cb0, cb1, end,
                                                                               uint32_t(it.actualBytes), it.cmdCount };
                }
                __atomic_add_fetch(&fTmN, 1ULL, __ATOMIC_RELAXED);
                __atomic_add_fetch(&fTmPrepNs, it.tDbNs - it.t0Ns, __ATOMIC_RELAXED);
                __atomic_add_fetch(&fTmDevNs, it.tDoneNs - it.tDbNs, __ATOMIC_RELAXED);
                __atomic_add_fetch(&fTmCplNs, end - it.tDoneNs, __ATOMIC_RELAXED);
                __atomic_store_n(&fTmLastEndNs, end, __ATOMIC_RELEASE);
            }
        }
    }

    void drainQueueInFlight(IoQueueCtx &q)
    {
        DoneItem done[kTbNvmeMaxReqs];
        uint32_t nDone = 0u;
        IOLockLock(q.lock);
        for (uint32_t s = 0u; s < q.pool.maxSlots; ++s) {
            if (!q.slots[s].inFlight) continue;
            q.slots[s].inFlight = false;
            if (q.slots[s].isSync) {
                q.slots[s].syncStatus = -1;
                q.slots[s].syncDone = 1u;
            } else {
                const int16_t ri = q.slots[s].reqIdx;
                q.slots[s].reqIdx = -1;
                (void)q.pool.freeSlot(int(s));
                if (ri >= 0 && uint32_t(ri) < kTbNvmeMaxReqs && q.reqs[ri].inUse) {
                    AsyncReq &r = q.reqs[ri];
                    r.firstErr = kIOReturnNotAttached;
                    if (r.remainingCmds > 0u) r.remainingCmds--;
                    if (r.remainingCmds == 0u && nDone < kTbNvmeMaxReqs) {
                        done[nDone++] = DoneItem{ r.buffer, r.completion, kIOReturnNotAttached, 0u, 0u, r.write };
                        r.buffer = nullptr;
                        r.inUse = false;
                        (void)q.pool.freeReq(int(ri));
                    }
                }
            }
        }
        __atomic_store_n(&q.inFlight, 0u, __ATOMIC_RELEASE);
        if (q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
        IOLockWakeup(q.lock, &q.syncWaitEvent, false);
        IOLockUnlock(q.lock);
        if (nDone > 0u) completeDoneBatch(done, nDone);
    }

    void cqReaperLoop(IoQueueCtx &q)
    {
        using namespace x1e_usb4_r1;
        auto *cq = reinterpret_cast<volatile TbNvmeCqe *>(q.hw.cq.va);
        TbNvmeCqe batch[64];
        DoneItem done[64];
        uint32_t idleSpins = 0u;
        uint32_t busySpins = 0u;
        uint64_t lastHealthNs = tbNvmeNowNs();

        while (__atomic_load_n(&q.reaperRun, __ATOMIC_ACQUIRE) != 0u && !isDisconnected()) {
            uint32_t reaped = 0u;
            while (reaped < 64u) {
                volatile TbNvmeCqe *e = &cq[q.hw.head];
                if (!fCoherentIoQueues) tbNvmeInvCache(const_cast<TbNvmeCqe *>(e), sizeof(TbNvmeCqe));
                const uint16_t st = __atomic_load_n(&e->status, __ATOMIC_ACQUIRE);
                if ((st & 1u) != q.hw.phase) break;
                if (fCoherentIoQueues) __asm__ volatile("dmb ishld" ::: "memory");
                TbNvmeCqe cqe{};
                cqe.cid = e->cid;
                cqe.status = st;
                batch[reaped++] = cqe;
                q.hw.head = (q.hw.head + 1u) % q.hw.entries;
                if (q.hw.head == 0u) q.hw.phase ^= 1u;
            }

            if (reaped > 0u) {
                w32Db(dbOff(q.hw.qid, true), q.hw.head);
                uint32_t nDone = 0u;
                bool wakeSlot = false;
                bool wakeSync = false;

                IOLockLock(q.lock);
                for (uint32_t i = 0u; i < reaped; ++i) {
                    const uint16_t cid = batch[i].cid;
                    const int sc = (batch[i].status >> 1) & 0x7FFFu;
                    if (cid >= q.pool.maxSlots || !q.slots[cid].inFlight) continue;
                    CmdSlot &sl = q.slots[cid];
                    sl.inFlight = false;
                    __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_RELEASE);
                    if (sl.isSync) {
                        sl.syncStatus = sc;
                        sl.syncDone = 1u;
                        wakeSync = true;
                    } else {
                        const int16_t ri = sl.reqIdx;
                        sl.reqIdx = -1;
                        (void)q.pool.freeSlot(int(cid));
                        wakeSlot = true;
                        if (ri >= 0 && uint32_t(ri) < kTbNvmeMaxReqs && q.reqs[ri].inUse) {
                            AsyncReq &r = q.reqs[ri];
                            if (sc != 0 && r.firstErr == kIOReturnSuccess)
                                r.firstErr = kIOReturnIOError;
                            if (r.remainingCmds > 0u) r.remainingCmds--;
                            if (r.remainingCmds == 0u) {
                                done[nDone++] = DoneItem{ r.buffer, r.completion, r.firstErr, r.totalBytes, r.totalCmds, r.write, r.t0Ns, r.tDbNs, x1e_usb4_r1::tbNvmeNowNs(), r.tPrepNs };
                                r.buffer = nullptr;
                                r.inUse = false;
                                (void)q.pool.freeReq(int(ri));
                            }
                        }
                    }
                }
                if (wakeSlot && q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
                if (wakeSync) IOLockWakeup(q.lock, &q.syncWaitEvent, false);
                IOLockUnlock(q.lock);

                if (nDone > 0u) completeDoneBatch(done, nDone);
                busySpins = 0u;
                idleSpins = 0u;
                continue;
            }

            if (__atomic_load_n(&q.inFlight, __ATOMIC_ACQUIRE) > 0u) {
                idleSpins = 0u;
                busySpins++;
                if (busySpins < 8000u) {
                    __asm__ volatile("yield" ::: "memory");
                } else if (busySpins < 10000u) {
                    IODelay(1u);
                } else {
                    IOSleep(1u);
                    const uint64_t nowNs = tbNvmeNowNs();
                    if (nowNs - lastHealthNs >= 50000000ULL) {
                        lastHealthNs = nowNs;
                        if (r32(kTbNvmeCsts) == 0xFFFFFFFFu) {
                            IOLog("[x1e-usb4-nvme] q%u CSTS=0xFFFFFFFF during I/O, marking disconnected\n", q.hw.qid);
                            markDisconnected();
                            break;
                        }
                        bool timedOut = false;
                        IOLockLock(q.lock);
                        // 时间必须在持锁后取：先取时间再等锁（中间还隔着一次经隧道的 CSTS MMIO 读）时，
                        // 别的线程可能刚提交命令，submitNs > nowNs，无符号相减下溢成“超时”（2026-12-21 early-submit 4T 实测误判）
                        const uint64_t chkNs = tbNvmeNowNs();
                        int toSlot = -1;
                        uint64_t toAgeNs = 0ULL;
                        for (uint32_t s = 0u; s < q.pool.maxSlots; ++s) {
                            if (q.slots[s].inFlight && chkNs > q.slots[s].submitNs &&
                                (chkNs - q.slots[s].submitNs >= 5000000000ULL)) {
                                timedOut = true;
                                toSlot = int(s);
                                toAgeNs = chkNs - q.slots[s].submitNs;
                                break;
                            }
                        }
                        if (timedOut) {
                            volatile TbNvmeCqe *he = &cq[q.hw.head];
                            if (!fCoherentIoQueues) tbNvmeInvCache(const_cast<TbNvmeCqe *>(he), sizeof(TbNvmeCqe));
                            IOLog("[x1e-usb4-nvme] q%u timeout slot=%d age=%llums req=%d sync=%d inflight=%u sqtail=%u cqhead=%u phase=%u cqe@head st=%#x cid=%u\n",
                                  q.hw.qid, toSlot, (unsigned long long)(toAgeNs / 1000000ULL), int(q.slots[toSlot].reqIdx),
                                  q.slots[toSlot].isSync ? 1 : 0, __atomic_load_n(&q.inFlight, __ATOMIC_RELAXED),
                                  q.hw.tail, q.hw.head, q.hw.phase, unsigned(he->status), unsigned(he->cid));
                        }
                        IOLockUnlock(q.lock);
                        if (timedOut) {
                            IOLog("[x1e-usb4-nvme] q%u command timeout >=5s, marking disconnected\n", q.hw.qid);
                            markDisconnected();
                            break;
                        }
                    }
                }
            } else {
                busySpins = 0u;
                if (++idleSpins < 400u) {
                    __asm__ volatile("yield" ::: "memory");
                } else {
                    assert_wait_timeout(reinterpret_cast<event_t>(&q.wakeEvent), THREAD_UNINT, 50u, NSEC_PER_MSEC);
                    __atomic_store_n(&q.reaperSleeping, 1u, __ATOMIC_SEQ_CST);
                    __atomic_thread_fence(__ATOMIC_SEQ_CST);
                    if (__atomic_load_n(&q.inFlight, __ATOMIC_ACQUIRE) > 0u ||
                        __atomic_load_n(&q.reaperRun, __ATOMIC_ACQUIRE) == 0u ||
                        isDisconnected()) {
                        __atomic_store_n(&q.reaperSleeping, 0u, __ATOMIC_RELEASE);
                        clear_wait(current_thread(), THREAD_AWAKENED);
                        idleSpins = 0u;
                    } else {
                        thread_block(THREAD_CONTINUE_NULL);
                        __atomic_store_n(&q.reaperSleeping, 0u, __ATOMIC_RELEASE);
                        idleSpins = 0u;
                    }
                }
            }
        }
        drainQueueInFlight(q);
    }

    bool initController()
    {
        using namespace x1e_usb4_r1;
        if (!fBar0Phys || fBar0Size < 0x2000u) return false;
        fBarMd = IOMemoryDescriptor::withPhysicalAddress(fBar0Phys, fBar0Size, kIODirectionInOut);
        if (!fBarMd) return false;
        fBarMap = fBarMd->createMappingInTask(kernel_task, 0, IOOptionBits(kIOMapAnywhere) | IOOptionBits(kIOMapInhibitCache));
        if (!fBarMap || !fBarMap->getVirtualAddress()) return false;
        fBarVa = reinterpret_cast<volatile uint8_t *>(fBarMap->getVirtualAddress());

        const uint64_t cap = r64(kTbNvmeCap);
        if (cap == 0xFFFFFFFFFFFFFFFFULL || cap == 0ULL) return false;
        fDstrd = uint32_t((cap >> 32) & 0xFu);
        fTimeoutMs = uint32_t((cap >> 24) & 0xFFu) * 500u;
        if (fTimeoutMs < 1000u) fTimeoutMs = 1000u;
        if (fTimeoutMs > 15000u) fTimeoutMs = 15000u;
        const uint32_t mqes = uint32_t(cap & 0xFFFFu) + 1u;
        const uint32_t mpsMin = uint32_t((cap >> 48) & 0xFu);
        if (mpsMin != 0u || mqes < 16u) return false;

        fIoEntries = (mqes < kTbNvmeIoEntriesPerQ) ? mqes : kTbNvmeIoEntriesPerQ;
        fMaxSlotsPerQ = (fIoEntries > 1u) ? (fIoEntries - 1u) : 1u;
        if (fMaxSlotsPerQ > kTbNvmeMaxSlots) fMaxSlotsPerQ = kTbNvmeMaxSlots;

        if (!fAdmin.sq.alloc(kTbNvmePageSize) || !fAdmin.cq.alloc(kTbNvmePageSize) ||
            !fBounce.alloc(kTbNvmeBounceBytes)) {
            return false;
        }
        TbNvmeDma ident{};
        if (!ident.alloc(kTbNvmePageSize)) return false;

        w32(kTbNvmeCc, r32(kTbNvmeCc) & ~1u);
        if (!waitReady(false)) { ident.release(); return false; }

        fAdmin.entries = kTbNvmeAdminEntries;
        fAdmin.qid = 0u;
        w32(kTbNvmeAqa, ((kTbNvmeAdminEntries - 1u) << 16) | (kTbNvmeAdminEntries - 1u));
        w64(kTbNvmeAsq, fAdmin.sq.pa);
        w64(kTbNvmeAcq, fAdmin.cq.pa);
        w32(kTbNvmeCc, (4u << 20) | (6u << 16) | 1u);
        if (!waitReady(true)) { ident.release(); return false; }

        TbNvmeSqe c{};
        c.cdw0 = 0x06u;
        c.prp1 = ident.pa;
        c.cdw10 = 1u;
        if (submitAdmin(c) != 0) { ident.release(); return false; }
        tbNvmeInvCache(ident.va, kTbNvmePageSize);
        tbNvmeTrimStr(fProduct, sizeof(fProduct), ident.va + 24u, 40u);
        tbNvmeTrimStr(fRevision, sizeof(fRevision), ident.va + 64u, 8u);
        fMdts = ident.va[77u];
        fVwcPresent = ident.va[525u] & 1u; // Identify Controller VWC (byte 525) bit0
        fHmpre   = OSReadLittleInt32(ident.va, 272u);
        fHmmin   = OSReadLittleInt32(ident.va, 276u);
        fHmminds = OSReadLittleInt32(ident.va, 332u); // HMMINDS bytes 335:332
        fHmmaxd  = OSReadLittleInt16(ident.va, 336u); // HMMAXD bytes 337:336
        size_t vlen = 0u;
        while (vlen + 1u < sizeof(fVendor) && fProduct[vlen] && fProduct[vlen] != ' ') {
            fVendor[vlen] = fProduct[vlen];
            ++vlen;
        }
        if (vlen > 0u) fVendor[vlen] = '\0';

        bzero(ident.va, kTbNvmePageSize);
        tbNvmeCleanCache(ident.va, kTbNvmePageSize);
        c = {};
        c.cdw0 = 0x06u;
        c.nsid = fNsid;
        c.prp1 = ident.pa;
        c.cdw10 = 0u;
        if (submitAdmin(c) != 0) { ident.release(); return false; }
        tbNvmeInvCache(ident.va, kTbNvmePageSize);
        fBlocks = OSReadLittleInt64(ident.va, 0u);
        const unsigned flbas = ident.va[26u] & 0xFu;
        const unsigned lbads = ident.va[128u + 4u * flbas + 2u];
        fBlockSize = 1ULL << lbads;
        ident.release();
        if (fBlocks == 0ULL || fBlockSize < 512ULL || fBlockSize > 4096ULL) return false;

        fMaxCmdBlksHw = calcNvmeMaxCmdBlks(fMdts, 4096u, fBlockSize, kTbNvmeMaxPrpPages);
        fMaxCmdBlks = fMaxCmdBlksHw;

        // 请求最多 kTbNvmeMaxQueues 对 I/O SQ/CQ
        uint32_t qdw0 = 0u;
        c = {};
        c.cdw0 = 0x09u;
        c.cdw10 = 0x07u;
        c.cdw11 = ((kTbNvmeMaxQueues - 1u) << 16) | (kTbNvmeMaxQueues - 1u);
        if (submitAdmin(c, &qdw0) == 0) {
            const uint32_t nsqa = (qdw0 & 0xFFFFu) + 1u;
            const uint32_t ncqa = ((qdw0 >> 16) & 0xFFFFu) + 1u;
            uint32_t avail = (nsqa < ncqa) ? nsqa : ncqa;
            if (avail > kTbNvmeMaxQueues) avail = kTbNvmeMaxQueues;
            fNumQueues = (avail >= 1u) ? avail : 1u;
        } else {
            fNumQueues = 1u;
        }

        uint32_t created = 0u;
        for (uint32_t qi = 0u; qi < fNumQueues; ++qi) {
            IoQueueCtx &q = fQueues[qi];
            q.owner = this;
            q.qIdx = qi;
            q.lock = IOLockAlloc();
            q.hw.entries = fIoEntries;
            q.hw.qid = uint16_t(qi + 1u);
            q.hw.phase = 1u;
            if (!q.lock ||
                !q.hw.sq.alloc(fIoEntries * sizeof(TbNvmeSqe)) ||
                !q.hw.cq.alloc(fIoEntries * sizeof(TbNvmeCqe)) ||
                !q.prpPool.alloc(fMaxSlotsPerQ * kTbNvmePageSize)) {
                break;
            }
            c = {};
            c.cdw0 = 0x05u;
            c.prp1 = q.hw.cq.pa;
            c.cdw10 = ((fIoEntries - 1u) << 16) | uint32_t(q.hw.qid);
            c.cdw11 = 1u; // Physically Contiguous, IEN=0
            if (submitAdmin(c) != 0) break;
            c = {};
            c.cdw0 = 0x01u;
            c.prp1 = q.hw.sq.pa;
            c.cdw10 = ((fIoEntries - 1u) << 16) | uint32_t(q.hw.qid);
            c.cdw11 = (uint32_t(q.hw.qid) << 16) | 1u;
            if (submitAdmin(c) != 0) break;

            q.pool.init(fMaxSlotsPerQ, kTbNvmeMaxReqs);
            created++;
        }
        if (created == 0u) return false;
        fNumQueues = created;

        IOLog("[x1e-usb4-nvme] async multi-q ready \"%s\" fw \"%s\" %llu x %llu B q=%ux%u slots=%u/q mdts=%u maxBlks=%u coh=%d\n",
              fProduct, fRevision, fBlocks, fBlockSize,
              fNumQueues, fIoEntries, fMaxSlotsPerQ, unsigned(fMdts), fMaxCmdBlks, fCoherentIoQueues ? 1 : 0);
        IOLog("[x1e-usb4-nvme] HMB caps hmpre=%u hmmin=%u hmminds=%u hmmaxd=%u (4 KiB units)\n",
              fHmpre, fHmmin, fHmminds, unsigned(fHmmaxd));
        return true;
    }

    int rwBounceLocked(bool write, uint64_t lba, uint32_t nblks)
    {
        using namespace x1e_usb4_r1;
        IoQueueCtx &q = fQueues[0];
        const uint32_t bytes = nblks * uint32_t(fBlockSize);
        const uint32_t pages = (bytes + kTbNvmePageSize - 1u) / kTbNvmePageSize;
        if (write && !fCoherentIoQueues) tbNvmeCleanCache(fBounce.va, bytes);

        TbNvmeSqe c{};
        c.cdw0 = write ? 0x01u : 0x02u;
        c.nsid = fNsid;
        c.prp1 = fBounce.pa;
        c.cdw10 = uint32_t(lba & 0xFFFFFFFFULL);
        c.cdw11 = uint32_t(lba >> 32);
        c.cdw12 = nblks - 1u;
        if (pages == 2u) {
            c.prp2 = fBounce.pa + kTbNvmePageSize;
        } else if (pages > 2u) {
            IOLockLock(q.lock);
            while (!isDisconnected() && q.pool.availableSlots() == 0u) {
                q.slotWaiters++;
                uint64_t deadline = 0ULL;
                clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
                (void)IOLockSleepDeadline(q.lock, &q.slotWaitEvent, deadline, THREAD_UNINT);
                q.slotWaiters--;
            }
            const int tmpSlot = isDisconnected() ? -1 : q.pool.allocSlot();
            if (tmpSlot < 0) {
                IOLockUnlock(q.lock);
                return -1;
            }
            auto *prp = reinterpret_cast<uint64_t *>(q.prpPool.va + size_t(tmpSlot) * kTbNvmePageSize);
            for (uint32_t i = 1u; i < pages; ++i)
                prp[i - 1u] = fBounce.pa + uint64_t(i) * kTbNvmePageSize;
            if (!fCoherentIoQueues) tbNvmeCleanCache(prp, (pages - 1u) * sizeof(uint64_t));
            c.prp2 = q.prpPool.pa + uint64_t(tmpSlot) * kTbNvmePageSize;

            q.slots[tmpSlot].reqIdx = -1;
            q.slots[tmpSlot].inFlight = true;
            q.slots[tmpSlot].isSync = true;
            q.slots[tmpSlot].syncDone = 0u;
            q.slots[tmpSlot].syncStatus = -1;
            q.slots[tmpSlot].submitNs = tbNvmeNowNs();

            c.cdw0 |= (uint32_t(tmpSlot) << 16);
            auto *sq = reinterpret_cast<TbNvmeSqe *>(q.hw.sq.va);
            sq[q.hw.tail] = c;
            if (!fCoherentIoQueues) tbNvmeCleanCache(&sq[q.hw.tail], sizeof(TbNvmeSqe));
            q.hw.tail = (q.hw.tail + 1u) % q.hw.entries;
            __atomic_add_fetch(&q.inFlight, 1u, __ATOMIC_RELEASE);
            w32Db(dbOff(q.hw.qid, false), q.hw.tail);
            IOLockUnlock(q.lock);
            wakeReaper(q);

            IOLockLock(q.lock);
            while (!q.slots[tmpSlot].syncDone && !isDisconnected()) {
                uint64_t deadline = 0ULL;
                clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
                (void)IOLockSleepDeadline(q.lock, &q.syncWaitEvent, deadline, THREAD_UNINT);
            }
            const int st = q.slots[tmpSlot].syncDone ? q.slots[tmpSlot].syncStatus : -1;
            q.slots[tmpSlot].isSync = false;
            q.slots[tmpSlot].syncDone = 0u;
            (void)q.pool.freeSlot(tmpSlot);
            if (q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
            IOLockUnlock(q.lock);
            if (st == 0 && !write && !fCoherentIoQueues) tbNvmeInvCache(fBounce.va, bytes);
            return st;
        }
        const int st = submitSyncIo(q, c);
        if (st == 0 && !write && !fCoherentIoQueues) tbNvmeInvCache(fBounce.va, bytes);
        return st;
    }

    static bool buildPrpList(IOMemoryDescriptor *buffer, IOByteCount offset, IOByteCount need,
                             uint64_t *prpOut, uint32_t &prpCountOut)
    {
        using namespace x1e_usb4_r1;
        uint32_t prpCount = 0u;
        while (need > 0u) {
            IOByteCount segLen = 0u;
            const addr64_t segPa = buffer->getPhysicalSegment(offset, &segLen, kIOMemoryMapperNone);
            if (segPa == 0ULL || segLen == 0u || (segPa & 0xFFFF000000000000ULL) != 0ULL) return false;
            if (prpCount > 0u && (segPa & 0xFFFULL) != 0ULL) return false;
            if (prpCount == 0u && (segPa & 0xFFFULL) != 0ULL && need > (kTbNvmePageSize - (segPa & 0xFFFULL)))
                return false;
            const IOByteCount take = (segLen < need) ? segLen : need;
            if (take < need && (((segPa + take) & 0xFFFULL) != 0ULL)) return false;
            addr64_t curPa = segPa;
            IOByteCount left = take;
            while (left > 0u) {
                if (prpCount >= kTbNvmeMaxPrpPages) return false;
                prpOut[prpCount++] = uint64_t(curPa);
                const IOByteCount step = (left < kTbNvmePageSize) ? left : kTbNvmePageSize;
                curPa += step;
                left -= step;
            }
            offset += take;
            need -= take;
        }
        prpCountOut = prpCount;
        return prpCount > 0u;
    }
};

OSDefineMetaClassAndStructors(X1EUsb4NvmeBlock, IOBlockStorageDevice)

inline void X1EUsb4NvmeBlock::markDisconnected()
{
    __atomic_store_n(&fDisconnected, 1u, __ATOMIC_SEQ_CST);
    if (!fQueues) return;
    for (uint32_t qi = 0u; qi < fNumQueues; ++qi) {
        IoQueueCtx &q = fQueues[qi];
        __atomic_store_n(&q.reaperRun, 0u, __ATOMIC_RELEASE);
        wakeReaper(q);
        if (q.lock) {
            IOLockLock(q.lock);
            IOLockWakeup(q.lock, &q.slotWaitEvent, false);
            IOLockWakeup(q.lock, &q.syncWaitEvent, false);
            IOLockUnlock(q.lock);
        }
    }
}

inline bool X1EUsb4NvmeBlock::quiesceMmio()
{
    markDisconnected();
    for (unsigned i = 0u; i < 500u; ++i) {
        bool busy = __atomic_load_n(&fMmioUsers, __ATOMIC_SEQ_CST) != 0u;
        for (uint32_t qi = 0u; fQueues && qi < fNumQueues; ++qi)
            busy |= __atomic_load_n(&fQueues[qi].reaperExited, __ATOMIC_ACQUIRE) == 0u;
        if (!busy) {
            __asm__ volatile("dsb sy" ::: "memory");
            return true;
        }
        IOSleep(1u);
    }
    return __atomic_load_n(&fMmioUsers, __ATOMIC_SEQ_CST) == 0u;
}

inline bool X1EUsb4NvmeBlock::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider)) return false;
    fBounceLock = IOLockAlloc();
    fAdminLock = IOLockAlloc();
    if (!fAdminLock) return false;
    fQueues = static_cast<IoQueueCtx *>(IOMalloc(kTbNvmeMaxQueues * sizeof(IoQueueCtx)));
    if (!fBounceLock || !fQueues) return false;
    bzero(fQueues, kTbNvmeMaxQueues * sizeof(IoQueueCtx));
    for (uint32_t qi = 0u; qi < kTbNvmeMaxQueues; ++qi) fQueues[qi].reaperExited = 1u;

    if (!initController()) {
        IOLog("[x1e-usb4-nvme] initController failed (bar0=%#llx)\n",
              static_cast<unsigned long long>(fBar0Phys));
        return false;
    }

    for (uint32_t qi = 0u; qi < fNumQueues; ++qi) {
        IoQueueCtx &q = fQueues[qi];
        __atomic_store_n(&q.reaperRun, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&q.reaperExited, 0u, __ATOMIC_RELEASE);
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(cqReaperEntry, &q, &th) != KERN_SUCCESS || th == THREAD_NULL) {
            __atomic_store_n(&q.reaperRun, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&q.reaperExited, 1u, __ATOMIC_RELEASE);
            markDisconnected();
            for (uint32_t j = 0u; j < qi; ++j) {
                for (unsigned t = 0u; t < 200u && __atomic_load_n(&fQueues[j].reaperExited, __ATOMIC_ACQUIRE) == 0u; ++t)
                    IOSleep(5u);
            }
            return false;
        }
        thread_deallocate(th);
    }

    if (OSDictionary *proto = OSDictionary::withCapacity(3)) {
        if (OSString *s = OSString::withCString("PCI-Express")) {
            proto->setObject(kIOPropertyPhysicalInterconnectTypeKey, s);
            s->release();
        }
        if (OSString *s = OSString::withCString(kIOPropertyExternalKey)) {
            proto->setObject(kIOPropertyPhysicalInterconnectLocationKey, s);
            s->release();
        }
        setProperty(kIOPropertyProtocolCharacteristicsKey, proto);
        proto->release();
    }
    if (OSDictionary *dev = OSDictionary::withCapacity(5)) {
        if (OSString *s = OSString::withCString(fProduct)) {
            dev->setObject(kIOPropertyProductNameKey, s);
            s->release();
        }
        if (OSString *s = OSString::withCString(fVendor)) {
            dev->setObject(kIOPropertyVendorNameKey, s);
            s->release();
        }
        if (OSString *s = OSString::withCString(fRevision)) {
            dev->setObject(kIOPropertyProductRevisionLevelKey, s);
            s->release();
        }
        if (OSString *s = OSString::withCString(kIOPropertyMediumTypeSolidStateKey)) {
            dev->setObject(kIOPropertyMediumTypeKey, s);
            s->release();
        }
        setProperty(kIOPropertyDeviceCharacteristicsKey, dev);
        dev->release();
    }
    setMaxXferMiB(false, kTbNvmeReadXferMiB);
    setMaxXferMiB(true, kTbNvmeWriteXferMiB);
    setProperty(kIOMaximumSegmentAddressableBitCountKey, 48ULL, 32);
    setProperty("IOUnit", 1ULL, 32);
    registerService();
    return true;
}

inline void X1EUsb4NvmeBlock::stop(IOService *provider)
{
    markDisconnected();
    if (fQueues) {
        for (uint32_t qi = 0u; qi < fNumQueues; ++qi) {
            for (unsigned i = 0u; i < 400u && __atomic_load_n(&fQueues[qi].reaperExited, __ATOMIC_ACQUIRE) == 0u; ++i)
                IOSleep(5u);
        }
    }
    if (fBounceLock) {
        IOLockLock(fBounceLock);
        IOLockUnlock(fBounceLock);
    }
    IOBlockStorageDevice::stop(provider);
}

inline void X1EUsb4NvmeBlock::free()
{
    if (fHmbOwner) {
        if (__atomic_load_n(&fHmbEnabled, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_store_n(&x1e_usb4_r1::gTbNvmeHmb.owner, 0u, __ATOMIC_RELEASE);
        } else {
            // 未能确认关闭：池保持占用（永不复用、永不释放），宁可失去 HMB 也不让盘写到别人的内存
            IOLog("[x1e-usb4-nvme] HMB still enabled at free; pool stays reserved\n");
        }
        fHmbOwner = false;
    }
    if (fAdminLock) { IOLockFree(fAdminLock); fAdminLock = nullptr; }
    if (fQueues) {
        for (uint32_t qi = 0u; qi < kTbNvmeMaxQueues; ++qi) {
            fQueues[qi].prpPool.release();
            fQueues[qi].hw.release();
            if (fQueues[qi].lock) { IOLockFree(fQueues[qi].lock); fQueues[qi].lock = nullptr; }
        }
        IOFree(fQueues, kTbNvmeMaxQueues * sizeof(IoQueueCtx));
        fQueues = nullptr;
    }
    fBounce.release();
    fAdmin.release();
    if (fBarMap) { fBarMap->release(); fBarMap = nullptr; }
    if (fBarMd)  { fBarMd->release();  fBarMd = nullptr; }
    fBarVa = nullptr;
    if (fBounceLock) { IOLockFree(fBounceLock); fBounceLock = nullptr; }
    IOBlockStorageDevice::free();
}

inline int X1EUsb4NvmeBlock::queryFeatures()
{
    using namespace x1e_usb4_r1;
    if (isDisconnected() || !fAdminLock) return -6;
    static const uint8_t kFids[4] = { 0x02u, 0x06u, 0x0Cu, 0x07u };
    IOLockLock(fAdminLock);
    int rc = 0;
    for (unsigned i = 0u; i < 4u; ++i) {
        TbNvmeSqe c{};
        c.cdw0 = 0x0Au;          // Get Features
        c.cdw10 = kFids[i];      // SEL=0（当前值）
        uint32_t dw0 = 0u;
        const int sc = submitAdmin(c, &dw0);
        fFeat[i] = (sc == 0) ? dw0 : (0xEE000000u | uint32_t(sc & 0xFFFF));
        if (sc != 0) rc = -5;
    }
    IOLog("[x1e-usb4-nvme] features ps=%#x vwc=%#x(present=%u) apst=%#x nq=%#x\n",
          fFeat[0], fFeat[1], unsigned(fVwcPresent), fFeat[2], fFeat[3]);
    IOLockUnlock(fAdminLock);
    return rc;
}

inline int X1EUsb4NvmeBlock::setVolatileWriteCache(bool enable)
{
    using namespace x1e_usb4_r1;
    if (isDisconnected() || !fAdminLock) return -6;
    if (!fVwcPresent) return -45;
    IOLockLock(fAdminLock);
    TbNvmeSqe c{};
    c.cdw0 = 0x09u;              // Set Features
    c.cdw10 = 0x06u;             // Volatile Write Cache
    c.cdw11 = enable ? 1u : 0u;
    const int sc = submitAdmin(c);
    IOLockUnlock(fAdminLock);
    (void)queryFeatures();
    return sc == 0 ? 0 : -5;
}

inline int X1EUsb4NvmeBlock::setHmb(bool enable, uint32_t capMiB)
{
    using namespace x1e_usb4_r1;
    if (isDisconnected() || !fAdminLock) return -6;
    IOLockLock(fAdminLock);
    int rc = 0;
    TbNvmeHmbPool &pool = gTbNvmeHmb;
    if (!enable) {
        if (__atomic_load_n(&fHmbEnabled, __ATOMIC_ACQUIRE) != 0u) {
            TbNvmeSqe c{};
            c.cdw0 = 0x09u;
            c.cdw10 = 0x0Du;
            c.cdw11 = 0u; // EHM=0
            const int sc = submitAdmin(c);
            fHmbLastSc = sc;
            if (sc == 0) {
                __atomic_store_n(&fHmbEnabled, 0u, __ATOMIC_RELEASE);
                IOLog("[x1e-usb4-nvme] HMB disabled\n");
            } else {
                rc = -5;
            }
        }
        IOLockUnlock(fAdminLock);
        return rc;
    }
    if (fHmpre == 0u) { IOLockUnlock(fAdminLock); return -45; } // 盘不支持 HMB
    // 目标大小：min(HMPRE, capMiB)。已启用且大小不同 → 先关掉（盘确认交还后才允许重分配）
    uint64_t want = uint64_t(fHmpre) * 4096ULL;
    if (capMiB == 0u || capMiB > 1024u) capMiB = 128u;
    if (want > uint64_t(capMiB) << 20) want = uint64_t(capMiB) << 20;
    if (__atomic_load_n(&fHmbEnabled, __ATOMIC_ACQUIRE) != 0u) {
        if (uint64_t(fHmbPages) * 4096ULL == want) { IOLockUnlock(fAdminLock); return 0; }
        TbNvmeSqe off{};
        off.cdw0 = 0x09u;
        off.cdw10 = 0x0Du;
        off.cdw11 = 0u;
        const int sc0 = submitAdmin(off);
        fHmbLastSc = sc0;
        if (sc0 != 0) { IOLockUnlock(fAdminLock); return -5; }
        __atomic_store_n(&fHmbEnabled, 0u, __ATOMIC_RELEASE);
    }
    if (!fHmbOwner) {
        uint32_t expect = 0u;
        if (!__atomic_compare_exchange_n(&pool.owner, &expect, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOLockUnlock(fAdminLock);
            return -16; // 另一块盘正在用
        }
        fHmbOwner = true;
    }
    uint32_t maxEntries = kTbNvmeHmbMaxChunks;
    if (fHmmaxd != 0u && fHmmaxd < maxEntries) maxEntries = fHmmaxd;
    uint32_t chunkBytes = kTbNvmeHmbChunkBytes;
    while (uint64_t(chunkBytes) * maxEntries < want && chunkBytes < (64u << 20)) chunkBytes <<= 1;
    if (uint64_t(fHmminds) * 4096ULL > chunkBytes) chunkBytes = fHmminds * 4096u;
    uint64_t poolBytes = 0ULL;
    for (uint32_t i = 0u; i < pool.nChunks; ++i) poolBytes += pool.chunks[i].size;
    if (pool.nChunks != 0u && poolBytes != want) {
        // 本实例持有且 HMB 已确认关闭（上面保证），可以安全释放旧块重分配
        for (uint32_t i = 0u; i < pool.nChunks; ++i) pool.chunks[i].release();
        pool.nChunks = 0u;
    }
    if (pool.nChunks == 0u) {
        uint32_t n = 0u;
        if (!pool.desc.md && !pool.desc.alloc(kTbNvmePageSize)) { IOLockUnlock(fAdminLock); return -12; }
        // 大块物理连续内存可能分配失败：逐级减半，直到不小于 HMMINDS（2026-12-21 实测 2 MiB 块可分配）
        const uint64_t minChunk = (fHmminds > 1u) ? uint64_t(fHmminds) * 4096ULL : 4096ULL;
        uint64_t got = 0ULL;
        uint32_t cur = chunkBytes;
        (void)n;
        while (got < want && pool.nChunks < maxEntries) {
            uint32_t sz = cur;
            if (uint64_t(sz) > want - got) sz = uint32_t(((want - got) + 4095ULL) & ~4095ULL); // 最后一块裁到正好 want
            if (sz < minChunk) sz = uint32_t(minChunk);
            if (pool.chunks[pool.nChunks].alloc(sz)) {
                got += sz;
                pool.nChunks++;
                continue;
            }
            IOLog("[x1e-usb4-nvme] HMB chunk alloc %u KiB failed (have %u)\n", cur / 1024u, pool.nChunks);
            if (uint64_t(cur / 2u) < minChunk || cur <= 4096u) break;
            cur /= 2u;
        }
        auto *d = reinterpret_cast<uint8_t *>(pool.desc.va);
        for (uint32_t i = 0u; i < pool.nChunks; ++i) {
            OSWriteLittleInt64(d, i * 16u, pool.chunks[i].pa);
            OSWriteLittleInt32(d, i * 16u + 8u, uint32_t(pool.chunks[i].size / 4096u));
            OSWriteLittleInt32(d, i * 16u + 12u, 0u);
        }
        tbNvmeCleanCache(d, kTbNvmePageSize);
    }
    uint32_t pages = 0u;
    for (uint32_t i = 0u; i < pool.nChunks; ++i) pages += uint32_t(pool.chunks[i].size / 4096u);
    if (pages == 0u || pages < fHmmin) {
        IOLog("[x1e-usb4-nvme] HMB pool too small pages=%u hmmin=%u hmminds=%u hmmaxd=%u chunk=%u\n",
              pages, fHmmin, fHmminds, unsigned(fHmmaxd), chunkBytes);
        IOLockUnlock(fAdminLock);
        return -12;
    }
    TbNvmeSqe c{};
    c.cdw0 = 0x09u;
    c.cdw10 = 0x0Du;
    c.cdw11 = 1u;                          // EHM=1，MR=0（内存内容不保留）
    c.cdw12 = pages;                       // HSIZE，单位 = CC.MPS 页（4 KiB）
    c.cdw13 = uint32_t(pool.desc.pa);      // HMDLLA（16 B 对齐）
    c.cdw14 = uint32_t(pool.desc.pa >> 32);
    c.cdw15 = pool.nChunks;                // HMDLEC
    const int sc = submitAdmin(c);
    fHmbLastSc = sc;
    if (sc == 0) {
        fHmbPages = pages;
        __atomic_store_n(&fHmbEnabled, 1u, __ATOMIC_RELEASE);
        IOLog("[x1e-usb4-nvme] HMB enabled %u KiB in %u chunks (first %u KiB, last %u KiB; hmpre=%u hmmin=%u)\n",
              pages * 4u, pool.nChunks, unsigned(pool.chunks[0].size / 1024u),
              unsigned(pool.chunks[pool.nChunks - 1u].size / 1024u), fHmpre, fHmmin);
    } else {
        rc = -5;
        IOLog("[x1e-usb4-nvme] HMB enable failed sc=%#x\n", unsigned(sc));
    }
    IOLockUnlock(fAdminLock);
    return rc;
}

inline IOReturn X1EUsb4NvmeBlock::doEjectMedia()
{
    if (!isDisconnected() && fQueues && fNumQueues > 0u &&
        __atomic_load_n(&fQueues[0].reaperExited, __ATOMIC_ACQUIRE) == 0u) {
        x1e_usb4_r1::TbNvmeSqe fl{};
        fl.cdw0 = 0x00u;
        fl.nsid = fNsid;
        (void)submitSyncIo(fQueues[0], fl);
    }
    __atomic_store_n(&fEjected, 1u, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

inline IOReturn X1EUsb4NvmeBlock::doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions)
{
    if (isDisconnected()) return kIOReturnNotAttached;
    if (!fQueues || fNumQueues == 0u || __atomic_load_n(&fQueues[0].reaperExited, __ATOMIC_ACQUIRE) != 0u)
        return kIOReturnNotReady;
    x1e_usb4_r1::TbNvmeSqe fl{};
    fl.cdw0 = 0x00u;
    fl.nsid = fNsid;
    const int st = submitSyncIo(fQueues[0], fl);
    if (isDisconnected()) return kIOReturnNotAttached;
    return (st == 0) ? kIOReturnSuccess : kIOReturnIOError;
}

inline IOReturn X1EUsb4NvmeBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                                                   IOStorageAttributes *, IOStorageCompletion *completion)
{
    using namespace x1e_usb4_r1;
    const uint64_t tEntryNs = tbNvmeNowNs();
    {
        const uint64_t lastEnd = __atomic_load_n(&fTmLastEndNs, __ATOMIC_ACQUIRE);
        if (lastEnd != 0ULL && tEntryNs > lastEnd && tEntryNs - lastEnd < 10000000ULL && nblks * fBlockSize >= (1ULL << 20)) {
            __atomic_add_fetch(&fTmGapNs, tEntryNs - lastEnd, __ATOMIC_RELAXED);
            __atomic_add_fetch(&fTmGapN, 1ULL, __ATOMIC_RELAXED);
        }
    }
    if (isDisconnected()) {
        IOStorage::complete(completion, kIOReturnNotAttached, 0u);
        return kIOReturnSuccess;
    }
    x1eNoteStorageIo(); // 单流 I/O 线程多数时间阻塞，按利用率调频看不到它；这里给调频器一个直接信号
    if (!buffer || nblks == 0u || block >= fBlocks || nblks > fBlocks - block) {
        IOStorage::complete(completion, kIOReturnBadArgument, 0u);
        return kIOReturnSuccess;
    }

    const bool write = (buffer->getDirection() == kIODirectionOut);
    const IOByteCount totalBytes = IOByteCount(nblks * fBlockSize);
    IOReturn prepStatus = buffer->prepare();
    if (prepStatus != kIOReturnSuccess) {
        IOStorage::complete(completion, prepStatus, 0u);
        return kIOReturnSuccess;
    }
    const uint64_t tPrepNs = tbNvmeNowNs();

    const uint32_t maxCmdBlks = __atomic_load_n(&fMaxCmdBlks, __ATOMIC_ACQUIRE); // 一个请求内只读一次
    const uint64_t numCmds64 = (nblks + maxCmdBlks - 1ULL) / maxCmdBlks;
    if (fUseZeroCopy && fNumQueues > 0u && fMaxSlotsPerQ >= 4u) {
        // Sticky-Q0 溢流路由：单流锁定 Q0 避免跨核抖动，高并发自动分散到 4 条独立队列
        uint32_t qi = 0u;
        if (fNumQueues > 1u && __atomic_load_n(&fQueues[0].inFlight, __ATOMIC_RELAXED) >= 2u) {
            qi = __atomic_fetch_add(&fNextQueue, 1u, __ATOMIC_RELAXED) % fNumQueues;
        }
        IoQueueCtx &q = fQueues[qi];

        // 极速单锁快路径：覆盖所有 4K 随机与 <=512 KiB 读写
        if (numCmds64 == 1ULL) {
            uint64_t prpScratch[kTbNvmeMaxPrpPages];
            uint32_t prpCount = 0u;
            if (buildPrpList(buffer, 0u, totalBytes, prpScratch, prpCount)) {
                const uint64_t nowNs = tbNvmeNowNs();
                IOLockLock(q.lock);
                while (!isDisconnected() &&
                       (q.pool.availableReqs() == 0u || q.pool.availableSlots() == 0u)) {
                    q.slotWaiters++;
                    uint64_t deadline = 0ULL;
                    clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
                    (void)IOLockSleepDeadline(q.lock, &q.slotWaitEvent, deadline, THREAD_UNINT);
                    q.slotWaiters--;
                }
                if (isDisconnected()) {
                    IOLockUnlock(q.lock);
                    buffer->complete();
                    IOStorage::complete(completion, kIOReturnNotAttached, 0u);
                    return kIOReturnSuccess;
                }
                const int reqIdx = q.pool.allocReq();
                const int slotId = q.pool.allocSlot();
                buffer->retain();
                AsyncReq &r = q.reqs[reqIdx];
                r.buffer = buffer;
                r.completion = completion ? *completion : IOStorageCompletion{};
                r.totalBytes = totalBytes;
                r.remainingCmds = 1u;
                r.totalCmds = 1u;
                r.firstErr = kIOReturnSuccess;
                r.write = write;
                r.inUse = true;
                r.t0Ns = 0ULL;
                r.tDbNs = 0ULL;

                TbNvmeSqe sqe{};
                sqe.cdw0 = (write ? 0x01u : 0x02u) | (uint32_t(slotId) << 16);
                sqe.nsid = fNsid;
                sqe.prp1 = prpScratch[0];
                if (prpCount == 2u) {
                    sqe.prp2 = prpScratch[1];
                } else if (prpCount > 2u) {
                    uint64_t *slotPrp = reinterpret_cast<uint64_t *>(q.prpPool.va + size_t(slotId) * kTbNvmePageSize);
                    for (uint32_t pi = 1u; pi < prpCount; ++pi)
                        slotPrp[pi - 1u] = prpScratch[pi];
                    if (!fCoherentIoQueues) tbNvmeCleanCache(slotPrp, (prpCount - 1u) * sizeof(uint64_t));
                    sqe.prp2 = q.prpPool.pa + uint64_t(slotId) * kTbNvmePageSize;
                }
                sqe.cdw10 = uint32_t(block & 0xFFFFFFFFULL);
                sqe.cdw11 = uint32_t(block >> 32);
                sqe.cdw12 = uint32_t(nblks - 1ULL);

                q.slots[slotId].reqIdx = int16_t(reqIdx);
                q.slots[slotId].inFlight = true;
                q.slots[slotId].isSync = false;
                q.slots[slotId].submitNs = nowNs;

                auto *sq = reinterpret_cast<TbNvmeSqe *>(q.hw.sq.va);
                sq[q.hw.tail] = sqe;
                if (!fCoherentIoQueues) tbNvmeCleanCache(&sq[q.hw.tail], sizeof(TbNvmeSqe));
                q.hw.tail = (q.hw.tail + 1u) % q.hw.entries;
                __atomic_add_fetch(&q.inFlight, 1u, __ATOMIC_RELEASE);
                w32Db(dbOff(q.hw.qid, false), q.hw.tail);
                IOLockUnlock(q.lock);
                wakeReaper(q);
                return kIOReturnSuccess;
            }
        } else if (numCmds64 <= kTbNvmeMaxReqCmds && numCmds64 <= fMaxSlotsPerQ) {
            const uint32_t numCmds = uint32_t(numCmds64);
            int slotIds[kTbNvmeMaxReqCmds];
            for (uint32_t k = 0u; k < numCmds; ++k) slotIds[k] = -1;

            IOLockLock(q.lock);
            while (!isDisconnected() &&
                   (q.pool.availableReqs() == 0u || q.pool.availableSlots() < numCmds)) {
                q.slotWaiters++;
                uint64_t deadline = 0ULL;
                clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
                (void)IOLockSleepDeadline(q.lock, &q.slotWaitEvent, deadline, THREAD_UNINT);
                q.slotWaiters--;
            }
            if (isDisconnected()) {
                IOLockUnlock(q.lock);
                buffer->complete();
                IOStorage::complete(completion, kIOReturnNotAttached, 0u);
                return kIOReturnSuccess;
            }
            const int reqIdx = q.pool.allocReq();
            bool allocOk = (reqIdx >= 0);
            for (uint32_t k = 0u; allocOk && k < numCmds; ++k) {
                slotIds[k] = q.pool.allocSlot();
                if (slotIds[k] < 0) allocOk = false;
            }
            if (!allocOk) {
                for (uint32_t k = 0u; k < numCmds; ++k) if (slotIds[k] >= 0) (void)q.pool.freeSlot(slotIds[k]);
                if (reqIdx >= 0) (void)q.pool.freeReq(reqIdx);
                IOLockUnlock(q.lock);
            } else {
                buffer->retain();
                AsyncReq &r = q.reqs[reqIdx];
                r.buffer = buffer;
                r.completion = completion ? *completion : IOStorageCompletion{};
                r.totalBytes = totalBytes;
                r.remainingCmds = numCmds;
                r.totalCmds = numCmds;
                r.firstErr = kIOReturnSuccess;
                r.write = write;
                r.inUse = true;
                r.t0Ns = 0ULL;
                r.tDbNs = 0ULL;
                r.tPrepNs = tPrepNs;
                IOLockUnlock(q.lock);

                // 把 sqes[from, to) 写进 SQ 并登记槽位；调用方持 q.lock，负责 inFlight 与门铃
                TbNvmeSqe sqes[kTbNvmeMaxReqCmds];
                auto pushCmds = [&](uint32_t from, uint32_t to, uint64_t nowNs) {
                    auto *sq = reinterpret_cast<TbNvmeSqe *>(q.hw.sq.va);
                    for (uint32_t k = from; k < to; ++k) {
                        const int s = slotIds[k];
                        q.slots[s].reqIdx = int16_t(reqIdx);
                        q.slots[s].inFlight = true;
                        q.slots[s].isSync = false;
                        q.slots[s].submitNs = nowNs;
                        sq[q.hw.tail] = sqes[k];
                        if (!fCoherentIoQueues) tbNvmeCleanCache(&sq[q.hw.tail], sizeof(TbNvmeSqe));
                        q.hw.tail = (q.hw.tail + 1u) % q.hw.entries;
                    }
                };

                const bool early = (__atomic_load_n(&gTbNvmeEarlySubmit, __ATOMIC_RELAXED) != 0u);
                uint32_t submitted = 0u; // 已敲过门铃的命令数（early 模式下第一条先发）
                bool gone = false;       // 提交途中发现设备已断开
                uint64_t prpScratch[kTbNvmeMaxPrpPages];
                bool alignedOk = true;
                IOByteCount done = 0u;
                UInt64 curLba = block;
                UInt64 rem = nblks;

                for (uint32_t k = 0u; k < numCmds && alignedOk; ++k) {
                    const uint32_t cmdBlks = (rem < maxCmdBlks) ? uint32_t(rem) : maxCmdBlks;
                    const uint32_t cmdBytes = cmdBlks * uint32_t(fBlockSize);
                    uint32_t prpCount = 0u;
                    if (!buildPrpList(buffer, done, cmdBytes, prpScratch, prpCount)) {
                        alignedOk = false;
                        break;
                    }
                    TbNvmeSqe &sqe = sqes[k];
                    sqe = {};
                    sqe.cdw0 = (write ? 0x01u : 0x02u) | (uint32_t(slotIds[k]) << 16);
                    sqe.nsid = fNsid;
                    sqe.prp1 = prpScratch[0];
                    if (prpCount == 2u) {
                        sqe.prp2 = prpScratch[1];
                    } else if (prpCount > 2u) {
                        uint64_t *slotPrp = reinterpret_cast<uint64_t *>(q.prpPool.va + size_t(slotIds[k]) * kTbNvmePageSize);
                        for (uint32_t pi = 1u; pi < prpCount; ++pi)
                            slotPrp[pi - 1u] = prpScratch[pi];
                        if (!fCoherentIoQueues) tbNvmeCleanCache(slotPrp, (prpCount - 1u) * sizeof(uint64_t));
                        sqe.prp2 = q.prpPool.pa + uint64_t(slotIds[k]) * kTbNvmePageSize;
                    }
                    sqe.cdw10 = uint32_t(curLba & 0xFFFFFFFFULL);
                    sqe.cdw11 = uint32_t(curLba >> 32);
                    sqe.cdw12 = cmdBlks - 1u;
                    curLba += cmdBlks;
                    rem -= cmdBlks;
                    done += cmdBytes;

                    if (early && k == 0u) {
                        // 第一条命令先发：设备在我们构建其余 PRP 的同时就开始传输。
                        // remainingCmds 仍为 numCmds，所以这条完成时不会提前完成整个请求。
                        IOLockLock(q.lock);
                        if (isDisconnected()) {
                            IOLockUnlock(q.lock);
                            gone = true;
                            break;
                        }
                        pushCmds(0u, 1u, tbNvmeNowNs());
                        q.reqs[reqIdx].t0Ns = tEntryNs;
                        q.reqs[reqIdx].tDbNs = tbNvmeNowNs();
                        __atomic_add_fetch(&q.inFlight, 1u, __ATOMIC_RELEASE);
                        w32Db(dbOff(q.hw.qid, false), q.hw.tail);
                        IOLockUnlock(q.lock);
                        wakeReaper(q);
                        submitted = 1u;
                    }
                }

                if (alignedOk && !gone) {
                    IOLockLock(q.lock);
                    if (!isDisconnected()) {
                        pushCmds(submitted, numCmds, tbNvmeNowNs());
                        if (submitted == 0u) {
                            q.reqs[reqIdx].t0Ns = tEntryNs;
                            q.reqs[reqIdx].tDbNs = tbNvmeNowNs();
                        }
                        __atomic_add_fetch(&q.inFlight, numCmds - submitted, __ATOMIC_RELEASE);
                        w32Db(dbOff(q.hw.qid, false), q.hw.tail);
                        IOLockUnlock(q.lock);
                        wakeReaper(q);
                        return kIOReturnSuccess;
                    }
                    IOLockUnlock(q.lock);
                    gone = true;
                }

                // 失败收尾：PRP 构建失败（回退 bounce）或设备断开（报 NotAttached）
                IOLockLock(q.lock);
                for (uint32_t k = submitted; k < numCmds; ++k) (void)q.pool.freeSlot(slotIds[k]);
                AsyncReq &rr = q.reqs[reqIdx];
                const uint32_t unsubmitted = numCmds - submitted;
                if (submitted > 0u && !gone) {
                    // 已发出的命令还在写这块缓冲区：等它们完成（收割线程释放其槽位并递减 remainingCmds）再回退
                    while (rr.remainingCmds > unsubmitted && !isDisconnected()) {
                        q.slotWaiters++;
                        uint64_t deadline = 0ULL;
                        clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
                        (void)IOLockSleepDeadline(q.lock, &q.slotWaitEvent, deadline, THREAD_UNINT);
                        q.slotWaiters--;
                    }
                    if (rr.remainingCmds > unsubmitted) gone = true;
                }
                if (submitted > 0u && gone) {
                    rr.firstErr = kIOReturnNotAttached;
                    rr.remainingCmds -= unsubmitted;
                    rr.totalCmds = submitted;
                    if (rr.remainingCmds != 0u) {
                        // 已发出的命令仍在途，由收割线程或 drainQueueInFlight 以 NotAttached 完成本请求
                        if (q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
                        IOLockUnlock(q.lock);
                        return kIOReturnSuccess;
                    }
                }
                rr.buffer = nullptr;
                rr.inUse = false;
                (void)q.pool.freeReq(reqIdx);
                if (q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
                IOLockUnlock(q.lock);
                if (gone) {
                    buffer->complete();
                    buffer->release();
                    IOStorage::complete(completion, kIOReturnNotAttached, 0u);
                    return kIOReturnSuccess;
                }
                buffer->release();
            }
        }
    }

    // Bounce 回退路径
    IOReturn status = kIOReturnSuccess;
    IOByteCount done = 0u;
    UInt64 curLba = block;
    UInt64 rem = nblks;
    const uint32_t maxBounceBlks = uint32_t(kTbNvmeBounceBytes / fBlockSize);
    const uint32_t bCap = (maxBounceBlks < fMaxCmdBlks) ? maxBounceBlks : fMaxCmdBlks;
    IOLockLock(fBounceLock);
    while (rem > 0u && !isDisconnected()) {
        const uint32_t chunk = (rem < bCap) ? uint32_t(rem) : bCap;
        const IOByteCount bytes = IOByteCount(chunk * fBlockSize);
        if (write && buffer->readBytes(done, fBounce.va, bytes) != bytes) {
            status = kIOReturnIOError;
            break;
        }
        const int st = rwBounceLocked(write, curLba, chunk);
        if (st != 0) {
            status = isDisconnected() ? kIOReturnNotAttached : kIOReturnIOError;
            break;
        }
        if (!write && buffer->writeBytes(done, fBounce.va, bytes) != bytes) {
            status = kIOReturnIOError;
            break;
        }
        __atomic_add_fetch(&fBounceOps, 1ULL, __ATOMIC_RELAXED);
        curLba += chunk;
        rem -= chunk;
        done += bytes;
    }
    IOLockUnlock(fBounceLock);
    buffer->complete();
    if (status == kIOReturnSuccess) {
        if (write) {
            __atomic_add_fetch(&fWriteOps, 1ULL, __ATOMIC_RELAXED);
            __atomic_add_fetch(&fWriteBytes, totalBytes, __ATOMIC_RELAXED);
        } else {
            __atomic_add_fetch(&fReadOps, 1ULL, __ATOMIC_RELAXED);
            __atomic_add_fetch(&fReadBytes, totalBytes, __ATOMIC_RELAXED);
        }
    }
    IOStorage::complete(completion, status, (status == kIOReturnSuccess) ? totalBytes : done);
    return kIOReturnSuccess;
}

#endif // X1E_USB4_KERNEL
